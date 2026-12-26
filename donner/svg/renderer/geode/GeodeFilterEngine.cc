#include "donner/svg/renderer/geode/GeodeFilterEngine.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <iostream>
#include <iterator>
#include <limits>
#include <mutex>
#include <numbers>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/SmallVector.h"
#include "donner/base/Utils.h"
#include "donner/base/VectorMap.h"
#include "donner/base/VectorSet.h"
#include "donner/gpu/CommandEncoder.h"
#include "donner/gpu/shader/CompiledShader.h"
#include "donner/gpu/shader/LinkedProjection.h"
#include "donner/gpu/shader/programs/ColorSpaceConvert.h"
#include "donner/gpu/shader/programs/ComponentTransfer.h"
#include "donner/gpu/shader/programs/Composite.h"
#include "donner/gpu/shader/programs/ConvolveMatrix.h"
#include "donner/gpu/shader/programs/DiffuseLighting.h"
#include "donner/gpu/shader/programs/DisplacementMap.h"
#include "donner/gpu/shader/programs/DropShadow.h"
#include "donner/gpu/shader/programs/FilterBlend.h"
#include "donner/gpu/shader/programs/FilterColorMatrix.h"
#include "donner/gpu/shader/programs/FilterImage.h"
#include "donner/gpu/shader/programs/FilterResolve.h"
#include "donner/gpu/shader/programs/Flood.h"
#include "donner/gpu/shader/programs/GaussianBlur.h"
#include "donner/gpu/shader/programs/LightingParams.h"
#include "donner/gpu/shader/programs/Merge.h"
#include "donner/gpu/shader/programs/Morphology.h"
#include "donner/gpu/shader/programs/Offset.h"
#include "donner/gpu/shader/programs/SpecularLighting.h"
#include "donner/gpu/shader/programs/SubregionClip.h"
#include "donner/gpu/shader/programs/Tile.h"
#include "donner/gpu/shader/programs/Turbulence.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/renderer/FilterRegionContext.h"
#include "donner/svg/renderer/ImageSampling.h"
#include "donner/svg/renderer/PixelFormatUtils.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/GeodeGpuContext.h"
#include "donner/svg/renderer/geode/GeodeShaderSelection.h"

namespace donner::geode {

/**
 * Engine-scoped GPU state that filter executions reuse across frames: parameter scratch blocks,
 * and the texture views and bind groups filter passes bind.
 *
 * Parameter slots are bump-allocated from fixed-size blocks in recording order, and the cursor
 * rewinds at each frame boundary, so an unchanged frame gives every pass the slot it had the frame
 * before. Each block mirrors the bytes uploaded to it, and an upload whose bytes already sit in its
 * slot is skipped. New blocks never depend on a previous arena's size, so admission bounds remain
 * valid when other filters consume slots before execution.
 *
 * Views are keyed by the identity (slot and generation) of the texture they view, and bind groups
 * by their whole descriptor: the layout and every bound view, buffer, offset, and size. A lookup
 * returns only an object built from exactly the live resources the caller is binding; a texture
 * destroyed and replaced in the same runtime slot carries a new generation and misses. Entries no
 * execution used since the previous frame boundary are destroyed at the next one, the point at
 * which every frame that recorded against them has submitted.
 */
struct FilterResourceCache {
  std::mutex mutex;

  struct RuntimeParameterSlot {
    const gpu::Buffer* buffer = nullptr;
    uint64_t offset = 0;
    /// Index of the block holding the slot.
    size_t block = 0;
  };

  struct RuntimeBlock {
    gpu::Buffer buffer;
    uint64_t size = 0;
    /// The bytes successfully uploaded to \ref buffer, at their offsets.
    std::vector<uint8_t> uploaded;
    /// Per slot-aligned offset, how many bytes from there on \ref buffer is known to hold as they
    /// appear in \ref uploaded.
    std::vector<uint64_t> knownBytesAt;
  };

  RuntimeParameterSlot acquireRuntimeParameterSlot(GeodeDevice& device, size_t size) {
    std::lock_guard<std::mutex> lock(mutex);
    const uint64_t aligned = align(size);
    if (runtimeIndex < runtime.size() && aligned > runtime[runtimeIndex].size - runtimeCursor) {
      ++runtimeIndex;
      runtimeCursor = 0;
    }
    if (runtimeIndex == runtime.size()) {
      const uint64_t bytes = std::max(aligned, svg::components::kGpuFilterParameterBlockBytes);
      gpu::Result<gpu::Buffer> buffer = device.runtimeDevice().createBuffer(gpu::BufferDescriptor{
          "FilterRuntimeParameterScratch", bytes,
          gpu::BufferUsage::Uniform | gpu::BufferUsage::Storage | gpu::BufferUsage::CopyDst});
      if (!buffer.hasResult()) {
        return {};
      }
      runtime.push_back({std::move(buffer).result(), bytes, std::vector<uint8_t>(bytes),
                         std::vector<uint64_t>(bytes / kUniformOffsetAlignment, 0)});
      retainedBytes += bytes;
    }
    RuntimeParameterSlot result{&runtime[runtimeIndex].buffer, runtimeCursor, runtimeIndex};
    runtimeCursor += aligned;
    return result;
  }

  /// Uploads \p data into \p slot unless the slot already holds exactly these bytes. False when
  /// the upload fails, after which the block's contents count as unknown.
  /// @param device Device owning the block. @param slot Slot to fill. @param data Bytes to hold.
  bool writeRuntimeParameters(GeodeDevice& device, const RuntimeParameterSlot& slot,
                              std::span<const uint8_t> data) {
    std::lock_guard<std::mutex> lock(mutex);
    RuntimeBlock& block = runtime[slot.block];
    uint64_t& known = block.knownBytesAt[slot.offset / kUniformOffsetAlignment];
    const auto held = block.uploaded.begin() + static_cast<std::ptrdiff_t>(slot.offset);
    if (known >= data.size() && std::equal(data.begin(), data.end(), held)) {
      return true;
    }
    if (device.runtimeDevice().writeBuffer(block.buffer, slot.offset, data).hasError()) {
      // A failed write may have changed any of the range, which other slots' bytes overlap.
      std::fill(block.knownBytesAt.begin(), block.knownBytesAt.end(), 0);
      return false;
    }
    std::copy(data.begin(), data.end(), held);
    known = std::max<uint64_t>(known, data.size());
    return true;
  }

  /// A view of \p texture, cached across frames under the texture's identity. Null when the
  /// runtime refuses it.
  /// @param device Device owning \p texture. @param texture Live texture to view.
  /// @param label Debug label used when the view is created; a hit keeps its original label.
  const gpu::TextureView* view(GeodeDevice& device, const gpu::Texture& texture, RcString label) {
    std::lock_guard<std::mutex> lock(mutex);
    const uint64_t key = IdentityWord(texture.slotIndex(), texture.generation());
    if (auto* it = views_.find(key); it != views_.end()) {
      it->second.lastUsedFrame = frame_;
      return it->second.view.get();
    }
    gpu::Result<gpu::TextureView> created = device.runtimeDevice().createTextureView(
        texture, gpu::TextureViewDescriptor{std::move(label)});
    if (!created.hasResult()) {
      return nullptr;
    }
    auto [it, inserted] = views_.tryEmplace(
        key, CachedView{std::make_unique<gpu::TextureView>(std::move(created).result()), frame_});
    return it->second.view.get();
  }

  /// A bind group over \p entries, cached across frames under its whole descriptor. Null when the
  /// runtime refuses it.
  /// @param device Device to create through. @param layout Layout the entries must match.
  /// @param entries Bound resources. @param label Debug label used when the group is created.
  const gpu::BindGroup* bindGroup(GeodeDevice& device, const gpu::BindGroupLayout& layout,
                                  std::vector<gpu::BindGroupEntry> entries, RcString label) {
    std::lock_guard<std::mutex> lock(mutex);
    lookupKey_.clear();
    lookupKey_.push_back(IdentityWord(layout.slotIndex(), layout.generation()));
    for (const gpu::BindGroupEntry& entry : entries) {
      AppendEntryWords(entry, lookupKey_);
    }
    if (auto* it = bindGroups_.find(lookupKey_); it != bindGroups_.end()) {
      it->second.lastUsedFrame = frame_;
      return it->second.group.get();
    }
    gpu::Result<gpu::BindGroup> created = device.runtimeDevice().createBindGroup(
        gpu::BindGroupDescriptor{std::move(label), layout, std::move(entries)});
    if (!created.hasResult()) {
      return nullptr;
    }
    // No count here: the runtime counts the bind group it creates.
    auto [it, inserted] = bindGroups_.tryEmplace(
        lookupKey_,
        CachedBindGroup{std::make_unique<gpu::BindGroup>(std::move(created).result()), frame_});
    return it->second.group.get();
  }

  /// Rewinds the parameter cursor and destroys every view and bind group no execution used since
  /// the previous call. Callers invoke it only when no frame that recorded filter work is still
  /// unsubmitted.
  void beginFrame() {
    std::lock_guard<std::mutex> lock(mutex);
    runtimeIndex = 0;
    runtimeCursor = 0;
    views_.eraseIf([&](const auto& entry) { return entry.second.lastUsedFrame != frame_; });
    VectorSet<uint64_t> liveViews;
    liveViews.reserve(views_.size());
    for (const auto& [unusedKey, cached] : views_) {
      (void)unusedKey;
      liveViews.insert(IdentityWord(cached.view->slotIndex(), cached.view->generation()));
    }
    // A group naming a view that was just destroyed could never validate again.
    bindGroups_.eraseIf([&](const auto& entry) {
      return entry.second.lastUsedFrame != frame_ || !NamesOnlyViewsIn(entry.first, liveViews);
    });
    ++frame_;
  }

  /// Drop the cached view of \p texture, if any, and every cached bind group that names that view.
  /// Bind groups are destroyed before the view itself so no group outlives a view it binds.
  /// @param texture Runtime identity of the texture about to be destroyed.
  void forgetTexture(const gpu::ResourceIdentity& texture) {
    std::lock_guard<std::mutex> lock(mutex);
    const uint64_t key = IdentityWord(texture.slotIndex, texture.generation);
    auto* it = views_.find(key);
    if (it == views_.end()) {
      return;
    }
    const uint64_t viewId =
        IdentityWord(it->second.view->slotIndex(), it->second.view->generation());
    bindGroups_.eraseIf([&](const auto& entry) { return NamesView(entry.first, viewId); });
    views_.eraseUnsorted(it);
  }

  /// Views and bind groups currently cached.
  std::pair<size_t, size_t> cachedBindingCounts() {
    std::lock_guard<std::mutex> lock(mutex);
    return {views_.size(), bindGroups_.size()};
  }

  uint64_t retainedBytes = 0;

private:
  enum class EntryKind : uint64_t { Buffer = 1, TextureView = 2, Sampler = 3 };

  struct CachedView {
    std::unique_ptr<gpu::TextureView> view;
    uint64_t lastUsedFrame = 0;
  };

  struct CachedBindGroup {
    std::unique_ptr<gpu::BindGroup> group;
    uint64_t lastUsedFrame = 0;
  };

  static uint64_t IdentityWord(uint32_t slotIndex, uint32_t generation) {
    return (uint64_t{slotIndex} << 32) | generation;
  }

  /// Appends a tag word (binding and kind) and the resource's identity, plus range for a buffer.
  static void AppendEntryWords(const gpu::BindGroupEntry& entry, std::vector<uint64_t>& key) {
    const auto tag = [&](EntryKind kind) {
      return (uint64_t{entry.binding} << 8) | static_cast<uint64_t>(kind);
    };
    if (const auto* buffer = std::get_if<gpu::BufferBinding>(&entry.resource)) {
      key.insert(key.end(), {tag(EntryKind::Buffer),
                             IdentityWord(buffer->buffer.slotIndex(), buffer->buffer.generation()),
                             buffer->offsetBytes, buffer->sizeBytes});
    } else if (const auto* view = std::get_if<gpu::TextureViewBinding>(&entry.resource)) {
      key.insert(key.end(), {tag(EntryKind::TextureView),
                             IdentityWord(view->view.slotIndex(), view->view.generation())});
    } else {
      const auto& sampler = std::get<gpu::SamplerBinding>(entry.resource).sampler;
      key.insert(key.end(), {tag(EntryKind::Sampler),
                             IdentityWord(sampler.slotIndex(), sampler.generation())});
    }
  }

  /// True when \p key binds \p viewId.
  static bool NamesView(const std::vector<uint64_t>& key, uint64_t viewId) {
    // Word 0 is the layout; then each entry is a tag, an identity, and a buffer's range.
    for (size_t index = 1; index < key.size();) {
      const auto kind = static_cast<EntryKind>(key[index] & 0xff);
      if (kind == EntryKind::TextureView && key[index + 1] == viewId) {
        return true;
      }
      index += kind == EntryKind::Buffer ? 4 : 2;
    }
    return false;
  }

  /// True when every view \p key binds is in \p liveViews.
  static bool NamesOnlyViewsIn(const std::vector<uint64_t>& key,
                               const VectorSet<uint64_t>& liveViews) {
    // Word 0 is the layout; then each entry is a tag, an identity, and a buffer's range.
    for (size_t index = 1; index < key.size();) {
      const auto kind = static_cast<EntryKind>(key[index] & 0xff);
      if (kind == EntryKind::TextureView && !liveViews.contains(key[index + 1])) {
        return false;
      }
      index += kind == EntryKind::Buffer ? 4 : 2;
    }
    return true;
  }

  static uint64_t align(size_t size) {
    // Every parameter payload is bounded below one block by the graph and primitive limits.
    UTILS_RELEASE_ASSERT(size <= svg::components::kGpuFilterParameterBlockBytes / 2);
    return (static_cast<uint64_t>(size) + kUniformOffsetAlignment - 1u) &
           ~(kUniformOffsetAlignment - 1u);
  }

  std::deque<RuntimeBlock> runtime;
  size_t runtimeIndex = 0;
  uint64_t runtimeCursor = 0;
  /// Frame boundaries passed so far; entries record the last one they were used after.
  uint64_t frame_ = 0;
  VectorMap<uint64_t, CachedView> views_;
  VectorMap<std::vector<uint64_t>, CachedBindGroup> bindGroups_;
  /// Reused for every lookup, so a hit allocates nothing.
  std::vector<uint64_t> lookupKey_;
};

struct FilterResourceArena {
  FilterResourceArena(GeodeDevice& device, FilterTextureAllocator& textureAllocator,
                      FilterResourceCache& resourceCache,
                      const std::function<void(size_t)>& chunkSubmittedHook,
                      FrameCommandBufferSink* frameSink)
      : device_(device),
        textureAllocator_(textureAllocator),
        resourceCache_(resourceCache),
        chunkSubmittedHook_(chunkSubmittedHook),
        frameSink_(frameSink) {}
  ~FilterResourceArena() {
    for (auto& owned : textures_) {
      // A detached output left its record behind with a null handle; the caller owns it now.
      if (owned.texture.isValid()) {
        if (executionFailed_ && (submissionUncertain_ || forceRetain_ || framePendingChunks_ != 0 ||
                                 completedQueueChunks_ != queueSubmittedChunks_)) {
          textureAllocator_.retainTextureWithoutCompletionProof(std::move(owned.texture),
                                                                owned.desc);
        } else {
          textureAllocator_.releaseFilterTextureAtFrameEnd(std::move(owned.texture), owned.desc);
        }
      }
    }
  }

  FilterResourceArena(const FilterResourceArena&) = delete;
  FilterResourceArena& operator=(const FilterResourceArena&) = delete;

  /// Borrowed sources carry sRGB. A produced value records the space its primitive evaluated in.
  bool isLinearRgb(FilterTexture texture) const {
    return std::any_of(colorValues_.begin(), colorValues_.end(),
                       [&](const auto& value) { return value.linear == texture; });
  }

  void markLinearRgb(FilterTexture texture, bool linear) {
    if (linear && !isLinearRgb(texture)) {
      colorValues_.push_back({{}, texture});
    }
  }

  /// Reuses the requested representation when an earlier edge already converted this value.
  FilterTexture convertedTexture(FilterTexture input, bool linear) const {
    if (isLinearRgb(input) == linear) {
      return input;
    }
    for (const auto& value : colorValues_) {
      if (value.srgb == input || value.linear == input) {
        return linear ? value.linear : value.srgb;
      }
    }
    return {};
  }

  void rememberConversion(FilterTexture input, FilterTexture output, bool linear) {
    for (auto& value : colorValues_) {
      if (value.srgb == input || value.linear == input) {
        (linear ? value.linear : value.srgb) = output;
        return;
      }
    }
    colorValues_.push_back(linear ? ColorValue{input, output} : ColorValue{output, input});
  }

  /// Makes dead intermediates available after a whole node has finished recording.
  /// Both color representations of every retained logical value stay live.
  void retainValues(std::span<const FilterTexture> values) {
    UTILS_RELEASE_ASSERT_MSG(!detached_, "filter arena retained values after detaching its output");
    const auto live = [&](FilterTexture texture) {
      return texture && std::find(values.begin(), values.end(), texture) != values.end();
    };
    for (OwnedTexture& owned : textures_) {
      const FilterTexture texture{&owned.texture, &owned.desc};
      const bool representationIsLive =
          std::any_of(colorValues_.begin(), colorValues_.end(), [&](const ColorValue& value) {
            return (value.srgb == texture || value.linear == texture) &&
                   (live(value.srgb) || live(value.linear));
          });
      // Queue uploads can precede earlier reads that are recorded but not yet submitted.
      owned.available = !gpu::HasAllFlags(owned.desc.usage, gpu::TextureUsage::CopyDst) &&
                        !live(texture) && !representationIsLive;
    }
  }

  /// Takes a filter intermediate from the renderer's pool, owned by this arena until the frame
  /// ends. Empty when the pool refuses the allocation.
  ///
  /// The returned value names storage this arena keeps for its whole lifetime, so a caller may
  /// hold it across further allocations.
  /// @param desc Descriptor the intermediate is allocated with.
  FilterTexture createRuntimeTexture(const gpu::TextureDescriptor& desc) {
    UTILS_RELEASE_ASSERT_MSG(!detached_,
                             "filter arena allocated a texture after detaching its output");
    for (OwnedTexture& owned : textures_) {
      if (owned.available && owned.desc.size == desc.size && owned.desc.format == desc.format &&
          owned.desc.usage == desc.usage && owned.desc.sampleCount == desc.sampleCount) {
        const FilterTexture texture{&owned.texture, &owned.desc};
        // The physical allocation now carries a new logical value.
        std::erase_if(colorValues_, [&](const ColorValue& value) {
          return value.srgb == texture || value.linear == texture;
        });
        owned.available = false;
        return texture;
      }
    }
    gpu::Texture texture = textureAllocator_.acquireFilterTexture(desc);
    if (!texture.isValid()) {
      return {};
    }

    textureBytes +=
        uint64_t{desc.size.width} * desc.size.height * gpu::TextureFormatBytesPerTexel(desc.format);
    textures_.push_back({std::move(texture), desc});
    return FilterTexture{&textures_.back().texture, &textures_.back().desc};
  }

  /// Hands the execution's result to the caller, which becomes responsible for releasing it.
  ///
  /// The record stays in place holding a null handle rather than being erased, because every
  /// other value of this execution points into the same storage.
  /// Nothing may allocate or retain through this arena afterwards: the moved-from record is
  /// still in the table, and marking it available would hand the caller's own output out again.
  /// \ref createRuntimeTexture and \ref retainValues assert that.
  /// @param value Arena-allocated value to hand over; must not be a borrowed texture.
  /// @param outDesc Receives the descriptor the texture must be released with.
  gpu::Texture detachTexture(FilterTexture value, gpu::TextureDescriptor* outDesc) {
    detached_ = true;
    for (OwnedTexture& owned : textures_) {
      if (&owned.texture == value.texture) {
        *outDesc = owned.desc;
        owned.available = false;
        return std::move(owned.texture);
      }
    }
    return {};
  }

  /// A whole-texture view of \p texture from the engine's cache, which keeps it at least until
  /// the frame recording it has submitted. Null when the runtime refuses it.
  /// @param texture Live runtime texture. @param label Debug label for a newly created view; a
  ///   cached view keeps the label it was created with, which only names a pass in diagnostics.
  const gpu::TextureView* createRuntimeTextureView(const gpu::Texture& texture, RcString label) {
    return resourceCache_.view(device_, texture, std::move(label));
  }

  /// A parameter slot holding \p data for uniform or read-only storage binding. Null buffer when
  /// the scratch cannot be grown or the upload fails.
  ///
  /// Every pass shares the engine's scratch blocks: a buffer per pass would put an allocation on
  /// every filter primitive of every frame. An unchanged slot is not uploaded again.
  /// @param data Bytes to upload.
  FilterResourceCache::RuntimeParameterSlot writeRuntimeParameterSlot(
      std::span<const uint8_t> data) {
    const FilterResourceCache::RuntimeParameterSlot slot =
        resourceCache_.acquireRuntimeParameterSlot(device_, data.size());
    if (slot.buffer == nullptr || !resourceCache_.writeRuntimeParameters(device_, slot, data)) {
      return {};
    }
    return slot;
  }

  /// A bind group over \p entries from the engine's cache, which keeps it at least until the
  /// frame recording it has submitted. Null when the runtime refuses it.
  /// @param layout Layout the entries must match. @param entries Bound resources.
  /// @param label Debug label for a newly created bind group.
  const gpu::BindGroup* createRuntimeBindGroup(const gpu::BindGroupLayout& layout,
                                               std::vector<gpu::BindGroupEntry> entries,
                                               RcString label) {
    return resourceCache_.bindGroup(device_, layout, std::move(entries), std::move(label));
  }

  /// Records one compute dispatch into this execution's runtime-owned command encoder.
  ///
  /// @param label Debug label for the pass.
  /// @param pipeline Compute pipeline to dispatch.
  /// @param bindGroup Bind group for group 0.
  /// @param workgroupsX Workgroup count along x. @param workgroupsY Workgroup count along y.
  [[nodiscard]] bool dispatchComputePass(RcString label, const gpu::ComputePipeline& pipeline,
                                         const gpu::BindGroup& bindGroup, uint32_t workgroupsX,
                                         uint32_t workgroupsY) {
    gpu::CommandEncoder* commands = commandEncoder();
    if (commands == nullptr) {
      return false;
    }

    gpu::Result<gpu::ComputePassEncoder*> pass =
        commands->beginComputePass(gpu::ComputePassDescriptor{std::move(label)});
    if (!pass.hasResult()) {
      return false;
    }
    gpu::ComputePassEncoder& computePass = *pass.result();
    if (computePass.setPipeline(pipeline).hasError() ||
        computePass.setBindGroup(0, bindGroup).hasError() ||
        computePass.dispatchWorkgroups(workgroupsX, workgroupsY, 1).hasError() ||
        computePass.end().hasError()) {
      return false;
    }

    return true;
  }

  /// Copies through the runtime into the execution's command encoder.
  bool copyTexture(FilterTexture source, FilterTexture destination, gpu::Extent2d size,
                   gpu::Origin2d sourceOrigin, gpu::Origin2d destinationOrigin) {
    if (!source || !destination) {
      return false;
    }
    gpu::CommandEncoder* commands = commandEncoder();
    return commands != nullptr && !commands
                                       ->copyTextureToTexture(*source.texture, *destination.texture,
                                                              size, sourceOrigin, destinationOrigin)
                                       .hasError();
  }

  /// Records a clear of \p value to transparent black through the runtime, in order with the
  /// filter passes around it. False when the runtime refuses any step.
  /// @param value Render-attachment-capable value to clear.
  [[nodiscard]] bool clearTexture(FilterTexture value) {
    const gpu::TextureView* view =
        createRuntimeTextureView(*value.texture, RcString("FilterTransparentClearPass"));
    if (view == nullptr) {
      return false;
    }
    gpu::CommandEncoder* commands = commandEncoder();
    if (commands == nullptr) {
      return false;
    }
    gpu::Result<gpu::RenderPassEncoder*> pass = commands->beginRenderPass(gpu::RenderPassDescriptor{
        RcString("FilterTransparentClearPass"),
        {gpu::RenderPassColorAttachment{*view, gpu::LoadOp::Clear, gpu::StoreOp::Store, {}}}});
    if (!pass.hasResult() || pass.result()->end().hasError()) {
      return false;
    }
    return true;
  }

  /// A rewritten tile source is a new logical value even though its storage is unchanged.
  void resetLogicalValues() {
    colorValues_.clear();
    retainValues({});
  }

  FilterExecutionMemory memory() const { return {textureBytes, 0}; }

  void markExecutionFailed() {
    executionFailed_ = true;
    if (submissionUncertain_ || forceRetain_ || framePendingChunks_ != 0 ||
        queueSubmittedChunks_ == completedQueueChunks_ || device_.isDeviceLost()) {
      return;
    }
#ifdef __EMSCRIPTEN__
    // The browser backend does not wait for the queue here: a queue wait there hands this
    // thread's event loop to the browser from inside filter execution. Declaring the device lost
    // instead guarantees that no later work relies on this arena's backing.
    device_.markDeviceLost("failed browser filter execution has unproven accepted work");
#else
    if (device_.waitForQueueIdle() == GpuWaitResult::Complete) {
      completedQueueChunks_ = queueSubmittedChunks_;
    }
#endif
  }

  /// Maximum compute/render passes one command buffer may hold before the arena closes it at a
  /// chunk boundary. Command buffers must not grow without bound. For example, an feMorphology
  /// with a 24,998-device-pixel radius decomposes into 1,614 passes, and wgpu-native v24's Metal
  /// completion path has been observed to stall on a single command buffer of that size.
  ///
  /// Every chunk becomes a command buffer of its own, ordered after the chunk before it - inside
  /// the frame's one submission when a frame is collecting them, and as its own submission
  /// otherwise - so passes recorded after a chunk closes still execute after that chunk.
  static constexpr size_t kMaxPassesPerCommandBuffer = 64;

  /// Returns the runtime encoder for the next pass, closing the chunk that reached the bound.
  gpu::CommandEncoder* commandEncoder() {
    if (passesInOpenChunk_ >= kMaxPassesPerCommandBuffer && !closeCommandBuffer()) {
      return nullptr;
    }
    if (!commandEncoder_) {
      gpu::Result<std::unique_ptr<gpu::CommandEncoder>> created =
          device_.runtimeDevice().createCommandEncoder();
      if (!created.hasResult()) {
        return nullptr;
      }
      commandEncoder_ = std::move(created).result();
    }
    ++passesInOpenChunk_;
    return commandEncoder_.get();
  }

  /// Hands the closed chunk to the frame collecting them, or submits it when there is none.
  /// @param commands Finished chunk; consumed.
  bool acceptClosedChunk(gpu::CommandBuffer&& commands) {
    if (frameSink_ != nullptr) {
      if (!frameSink_->appendFrameCommandBuffer(std::move(commands))) {
        forceRetain_ = true;
        if (!frameSink_->frameUploadRefused()) {
          device_.markDeviceLost("filter command buffer could not join the frame");
        }
        return false;
      }
      ++framePendingChunks_;
      ++acceptedChunks_;
      if (chunkSubmittedHook_) {
        chunkSubmittedHook_(acceptedChunks_);
      }
      return !device_.isDeviceLost();
    }

    gpu::Result<uint64_t> submitted = device_.runtimeDevice().submit(std::move(commands));
    if (!submitted.hasResult()) {
      forceRetain_ = true;
      device_.markDeviceLost("filter command buffer submission failed");
      return false;
    }
    ++queueSubmittedChunks_;
    ++acceptedChunks_;
    if (chunkSubmittedHook_) {
      chunkSubmittedHook_(acceptedChunks_);
    }
    if (device_.isDeviceLost()) {
      return false;
    }
    // Without a frame collecting them, a chunk boundary is a cross-submit edge inside one filter
    // graph: pass N writes a storage texture in the submitted buffer while pass N+1 samples it
    // from the next submission. On hardware Vulkan (and conservatively on external devices whose
    // underlying backend could not be positively identified as non-Vulkan), the automatic
    // cross-submit storage-write to sampled-read barrier can race the async queue and produce
    // nondeterministic large-area filter corruption, so force the submitted work to complete
    // before recording continues.
    //
    // A chunk that joined a frame takes no wait here: it is one buffer of the frame's submission,
    // and the barrier the sampling buffer records is what orders it against the writing one. A
    // frame that has to split across submissions takes the same wait at the point it splits.
    //
    // The wait is bounded: a timeout declares device loss and fails this execution, so no output
    // or accepted-work backing can be detached or returned to a reusable pool.
    if (device_.requiresChunkBoundaryFilterSync()) {
      if (device_.waitForQueueIdle() != GpuWaitResult::Complete) {
        return false;
      }
      completedQueueChunks_ = queueSubmittedChunks_;
    }
    return true;
  }

  /// Closes this execution's open chunk, if any, and hands it on.
  bool closeCommandBuffer() {
    if (!commandEncoder_) {
      return true;
    }
    // Read before the chunk closes: passes in a chunk that is dropped rather than accepted never
    // reach a command buffer, so they must not be left counted against the bound.
    passesInOpenChunk_ = 0;
    gpu::Result<gpu::CommandBuffer> commands = commandEncoder_->finish();
    commandEncoder_.reset();
    if (!commands.hasResult()) {
      submissionUncertain_ = true;
      device_.markDeviceLost("filter command buffer could not be finished safely");
      return false;
    }
    return acceptClosedChunk(std::move(commands).result());
  }

private:
  struct OwnedTexture {
    gpu::Texture texture;
    gpu::TextureDescriptor desc;
    bool available = false;
  };

  GeodeDevice& device_;
  FilterTextureAllocator& textureAllocator_;
  FilterResourceCache& resourceCache_;
  std::unique_ptr<gpu::CommandEncoder> commandEncoder_;
  const std::function<void(size_t)>& chunkSubmittedHook_;
  /// Frame collecting this execution's command buffers, or null when it submits its own.
  FrameCommandBufferSink* frameSink_ = nullptr;
  /// Chunks handed to \ref frameSink_, which the frame has not submitted yet.
  size_t framePendingChunks_ = 0;
  size_t queueSubmittedChunks_ = 0;
  size_t completedQueueChunks_ = 0;
  /// Chunks this execution closed and had accepted, however they were accepted.
  size_t acceptedChunks_ = 0;
  /// Passes in this execution's open chunk, none of which have reached a command buffer yet.
  size_t passesInOpenChunk_ = 0;
  bool executionFailed_ = false;
  bool submissionUncertain_ = false;
  bool forceRetain_ = false;
  /// A deque rather than a vector: the accessors above hand out references into it, and a vector
  /// would move them on growth.
  std::deque<OwnedTexture> textures_;
  uint64_t textureBytes = 0;
  /// Set once the output has been handed to the caller; see \ref detachTexture.
  bool detached_ = false;
  struct ColorValue {
    FilterTexture srgb;
    FilterTexture linear;
  };
  std::vector<ColorValue> colorValues_;
};

namespace {

double boundedTurbulenceFrequency(double value) {
  if (!std::isfinite(value)) {
    return 0.0;
  }
  return std::clamp(value, -svg::components::kMaximumFilterTurbulenceFrequency,
                    svg::components::kMaximumFilterTurbulenceFrequency);
}

double boundedTurbulenceSeed(double value) {
  if (!std::isfinite(value)) {
    return 0.0;
  }
  return std::clamp(value, -svg::components::kMaximumFilterTurbulenceSeed,
                    svg::components::kMaximumFilterTurbulenceSeed);
}

int32_t boundedRoundedInt32(double value, int32_t minimum, int32_t maximum) {
  if (std::isnan(value)) {
    return 0;
  }
  if (value <= static_cast<double>(minimum)) {
    return minimum;
  }
  if (value >= static_cast<double>(maximum)) {
    return maximum;
  }
  return static_cast<int32_t>(std::round(value));
}

int32_t boundedFloorInt32(double value, int32_t minimum, int32_t maximum) {
  if (std::isnan(value)) {
    return minimum;
  }
  if (value <= static_cast<double>(minimum)) {
    return minimum;
  }
  if (value >= static_cast<double>(maximum)) {
    return maximum;
  }
  return static_cast<int32_t>(std::floor(value));
}

int32_t boundedCeilInt32(double value, int32_t minimum, int32_t maximum) {
  if (std::isnan(value)) {
    return minimum;
  }
  if (value <= static_cast<double>(minimum)) {
    return minimum;
  }
  if (value >= static_cast<double>(maximum)) {
    return maximum;
  }
  return static_cast<int32_t>(std::ceil(value));
}

using OffsetParams = gpu::shader::programs::OffsetParams;

using FilterColorMatrixParams = gpu::shader::programs::FilterColorMatrixParams;
using FloodParams = gpu::shader::programs::FloodParams;
using CompositeParams = gpu::shader::programs::CompositeParams;

/// Encodes the SVG operator using the shader program's shared values.
/// @param op SVG compositing operator.
gpu::shader::programs::CompositeOperator ShaderCompositeOperator(
    svg::components::filter_primitive::Composite::Operator op) {
  using Op = svg::components::filter_primitive::Composite::Operator;
  using ShaderOp = gpu::shader::programs::CompositeOperator;
  switch (op) {
    case Op::Over: return ShaderOp::Over;
    case Op::In: return ShaderOp::In;
    case Op::Out: return ShaderOp::Out;
    case Op::Atop: return ShaderOp::Atop;
    case Op::Xor: return ShaderOp::Xor;
    case Op::Lighter: return ShaderOp::Lighter;
    case Op::Arithmetic: return ShaderOp::Arithmetic;
  }
  return ShaderOp::Over;
}

using BlendParams = gpu::shader::programs::FilterBlendParams;

using MorphologyParams = gpu::shader::programs::MorphologyParams;

using TurbulenceParams = gpu::shader::programs::TurbulenceParams;
using TurbulenceTables = gpu::shader::programs::TurbulenceTables;
constexpr int kTurbBLen = gpu::shader::programs::kTurbulenceBaseTableSize;
constexpr int kTurbBLenPlus2 = kTurbBLen + 2;
constexpr int kTurbTableSize = gpu::shader::programs::kTurbulenceTableSize;

// Park-Miller LCG constants matching tiny-skia/resvg.
constexpr long kRandM = 2147483647;  // 2^31 - 1  // NOLINT
constexpr long kRandA = 16807;       // NOLINT
constexpr long kRandQ = 127773;      // NOLINT
constexpr long kRandR = 2836;        // NOLINT

/// Park-Miller LCG step (Schrage's method to avoid overflow).
long turbulenceRandom(long seed) {                                    // NOLINT
  long result = kRandA * (seed % kRandQ) - kRandR * (seed / kRandQ);  // NOLINT
  if (result <= 0) {
    result += kRandM;
  }
  return result;
}

/// sRGB → linearRGB transfer for a single channel in [0,1] (matches tiny-skia's
/// `srgbToLinearChannel`). Used to convert lighting-color uniforms into linear
/// space when a lighting primitive resolves to `color-interpolation-filters:
/// linearRGB`.
float srgbToLinearChannel(float c) {
  if (c <= 0.04045f) {
    return c / 12.92f;
  }
  return std::pow((c + 0.055f) / 1.055f, 2.4f);
}

/**
 * Premultiplied sRGB flood color in [0, 1]. Authored flood colors enter both renderers as
 * premultiplied bytes, so feFlood and feDropShadow quantize identically.
 *
 * @param floodColor The resolved `flood-color`.
 * @param floodOpacity The resolved `flood-opacity`.
 */
std::array<float, 4> PremultipliedFloodColor(const css::Color& floodColor, double floodOpacity) {
  const css::RGBA rgba = floodColor.asRGBA();
  const double alpha = (rgba.a / 255.0) * std::clamp(floodOpacity, 0.0, 1.0);
  return {static_cast<float>(std::round(rgba.r * alpha)) / 255.0f,
          static_cast<float>(std::round(rgba.g * alpha)) / 255.0f,
          static_cast<float>(std::round(rgba.b * alpha)) / 255.0f,
          static_cast<float>(std::round(255.0 * alpha)) / 255.0f};
}

/// Generate permutation + gradient tables from seed, matching tiny-skia exactly.
void generateTurbulenceTables(double seedVal, TurbulenceTables& tables) {
  // Seed clamping matching resvg.
  seedVal = boundedTurbulenceSeed(seedVal);
  long seed;  // NOLINT
  if (seedVal <= 0) {
    seed = -(static_cast<long>(seedVal)) % (kRandM - 1) + 1;  // NOLINT
  } else if (seedVal > kRandM - 1) {
    seed = kRandM - 1;
  } else {
    seed = static_cast<long>(seedVal);  // NOLINT
  }

  // Temporary double-precision gradient storage during generation.
  double gradient[4][kTurbTableSize][2] = {};

  // Generate gradient tables for all 4 channels.
  for (int ch = 0; ch < 4; ch++) {
    for (int k = 0; k < kTurbBLen; k++) {
      if (ch == 0) {
        tables.lattice[k] = k;
      }

      seed = turbulenceRandom(seed);
      gradient[ch][k][0] =
          static_cast<double>((seed % (kTurbBLen + kTurbBLen)) - kTurbBLen) / kTurbBLen;
      seed = turbulenceRandom(seed);
      gradient[ch][k][1] =
          static_cast<double>((seed % (kTurbBLen + kTurbBLen)) - kTurbBLen) / kTurbBLen;

      // Normalize to unit length.
      const double mag = std::sqrt(gradient[ch][k][0] * gradient[ch][k][0] +
                                   gradient[ch][k][1] * gradient[ch][k][1]);
      if (mag > 1e-10) {
        gradient[ch][k][0] /= mag;
        gradient[ch][k][1] /= mag;
      }
    }
  }

  // Fisher-Yates shuffle of the lattice selector.
  for (int i = kTurbBLen - 1; i > 0; i--) {
    seed = turbulenceRandom(seed);
    const int target = static_cast<int>(seed % kTurbBLen);
    std::swap(tables.lattice[i], tables.lattice[target]);
  }

  // Duplicate entries for wrapping.
  for (int i = 0; i < kTurbBLenPlus2; i++) {
    tables.lattice[kTurbBLen + i] = tables.lattice[i];
    for (int ch = 0; ch < 4; ch++) {
      gradient[ch][kTurbBLen + i][0] = gradient[ch][i][0];
      gradient[ch][kTurbBLen + i][1] = gradient[ch][i][1];
    }
  }

  // Convert to float SOA layout matching WGSL struct.
  for (int ch = 0; ch < 4; ch++) {
    for (int idx = 0; idx < kTurbTableSize; idx++) {
      tables.gradX[ch * kTurbTableSize + idx] = static_cast<float>(gradient[ch][idx][0]);
      tables.gradY[ch * kTurbTableSize + idx] = static_cast<float>(gradient[ch][idx][1]);
    }
  }
}

TurbulenceParams makeTurbulenceParams(
    const Box2d& stitchTileRect, Vector2d deviceOrigin,
    const svg::components::filter_primitive::Turbulence& primitive,
    const Transform2d& deviceFromFilter, double baseFrequencyX, double baseFrequencyY,
    double seed) {
  const auto stitchSetup = gpu::shader::programs::ComputeTurbulenceStitchSetup(
      baseFrequencyX, baseFrequencyY, primitive.stitchTiles, stitchTileRect.topLeft.x,
      stitchTileRect.topLeft.y, stitchTileRect.width(), stitchTileRect.height());
  TurbulenceParams params{};
  params.baseFreqX = static_cast<float>(stitchSetup.freqX);
  params.baseFreqY = static_cast<float>(stitchSetup.freqY);
  params.numOctaves = std::clamp(primitive.numOctaves, 0, 24);
  params.seed = boundedRoundedInt32(seed, std::numeric_limits<int32_t>::min(),
                                    std::numeric_limits<int32_t>::max());
  params.stitchTiles = primitive.stitchTiles ? 1u : 0u;
  params.typeFlag =
      primitive.type == svg::components::filter_primitive::Turbulence::Type::Turbulence ? 1u : 0u;
  params.stitchWidth = stitchSetup.stitchWidth;
  params.stitchHeight = stitchSetup.stitchHeight;
  params.deviceOriginX = static_cast<int32_t>(deviceOrigin.x);
  params.deviceOriginY = static_cast<int32_t>(deviceOrigin.y);
  params.stitchWrapX = stitchSetup.stitchWrapX;
  params.stitchWrapY = stitchSetup.stitchWrapY;

  static constexpr double kMaximumTransformCoefficient = 1.0e6;
  const auto boundedCoefficient = [](double value) -> float {
    if (!std::isfinite(value)) {
      return 0.0f;
    }
    return static_cast<float>(
        std::clamp(value, -kMaximumTransformCoefficient, kMaximumTransformCoefficient));
  };

  const double determinant = deviceFromFilter.determinant();
  if (!std::isfinite(determinant) || NearZero(determinant, 1e-12)) {
    params.filterFromDeviceA = 1.0f;
    params.filterFromDeviceD = 1.0f;
  } else {
    const Transform2d filterFromDevice = deviceFromFilter.inverse();
    const bool allFinite =
        std::all_of(std::begin(filterFromDevice.data), std::end(filterFromDevice.data),
                    [](double value) { return std::isfinite(value); });
    if (!allFinite) {
      params.filterFromDeviceA = 1.0f;
      params.filterFromDeviceD = 1.0f;
    } else {
      params.filterFromDeviceA = boundedCoefficient(filterFromDevice.data[0]);
      params.filterFromDeviceB = boundedCoefficient(filterFromDevice.data[2]);
      params.filterFromDeviceC = boundedCoefficient(filterFromDevice.data[1]);
      params.filterFromDeviceD = boundedCoefficient(filterFromDevice.data[3]);
      params.filterFromDeviceE = boundedCoefficient(filterFromDevice.data[4]);
      params.filterFromDeviceF = boundedCoefficient(filterFromDevice.data[5]);
    }
  }
  return params;
}

using DisplacementParams = gpu::shader::programs::DisplacementMapParams;
using DropShadowParams = gpu::shader::programs::DropShadowParams;
/// Row-major 2x3 transform: src = M * (dst_pixel + 0.5, 1).
using ImageParams = gpu::shader::programs::FilterImageParams;

/// The feImage shader's `samplingMode` for \p kernel.
uint32_t ImageSamplingMode(svg::ImageSamplingKernel kernel) {
  switch (kernel) {
    case svg::ImageSamplingKernel::MitchellCubic: return 0u;
    case svg::ImageSamplingKernel::Nearest: return 1u;
    case svg::ImageSamplingKernel::PixelatedSmooth: return 2u;
    case svg::ImageSamplingKernel::Bilinear: return 3u;
  }
  return 0u;
}

using TileParams = gpu::shader::programs::TileParams;
/// The inverse transform that maps a pixel center back to user space, then the user-space
/// rectangle to keep; shared with the resolve program.
using SubregionClipParams = gpu::shader::programs::SubregionClipParams;
using ColorSpaceConvertParams = gpu::shader::programs::ColorSpaceConvertParams;

/// Map a FilterGraph EdgeMode to the shader's uint.
uint32_t toShaderEdgeMode(svg::components::filter_primitive::GaussianBlur::EdgeMode mode) {
  using EM = svg::components::filter_primitive::GaussianBlur::EdgeMode;
  switch (mode) {
    case EM::None: return gpu::shader::programs::kGaussianBlurEdgeTransparent;
    case EM::Duplicate: return gpu::shader::programs::kGaussianBlurEdgeDuplicate;
    case EM::Wrap: return gpu::shader::programs::kGaussianBlurEdgeWrap;
  }
  return gpu::shader::programs::kGaussianBlurEdgeTransparent;
}

/// Create a texture usable as both a compute output (storage) and a
/// subsequent compute / render input (texture binding).
FilterTexture createIntermediateTexture(FilterResourceArena& arena, uint32_t width, uint32_t height,
                                        const char* label) {
  return arena.createRuntimeTexture(gpu::TextureDescriptor{
      RcString(label), gpu::Extent2d{width, height}, gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
}

/// Create and explicitly clear an intermediate texture to transparent black.
///
/// Newly-created WebGPU textures read as zero, but a pooled texture retains its previous contents.
/// Filter primitives that short-circuit to transparent output must therefore record a clear before
/// returning the texture.
FilterTexture createTransparentIntermediateTexture(FilterResourceArena& arena, uint32_t width,
                                                   uint32_t height, const char* label) {
  const FilterTexture texture = arena.createRuntimeTexture(gpu::TextureDescriptor{
      RcString(label), gpu::Extent2d{width, height}, gpu::TextureFormat::RGBA8Unorm,
      gpu::TextureUsage::Sampled | gpu::TextureUsage::StorageBinding | gpu::TextureUsage::CopySrc |
          gpu::TextureUsage::RenderAttachment});
  if (!texture || !arena.clearTexture(texture)) {
    return {};
  }
  return texture;
}

/// Builds a compute pipeline from a complete generated \p descriptor and \p layoutEntries.
/// Returns a program whose handles are all null when the descriptor does not contain exactly one
/// compute entry point or any build step fails, so a caller checks the pipeline once instead of
/// each step.
///
/// @param runtime Device to create through.
/// @param descriptor Build-generated source and interface metadata.
/// @param layoutEntries Bind group 0 entries, matching what the program declares.
RuntimeComputeProgram CreateRuntimeComputeProgram(
    gpu::Device& runtime, const gpu::ShaderModuleDescriptor& descriptor,
    std::vector<gpu::BindGroupLayoutEntry> layoutEntries) {
  if (descriptor.computeEntryPoints.size() != 1) {
    return {};
  }
  const RcString& name = descriptor.label;
  const gpu::ComputeEntryPointInfo& entryPoint = descriptor.computeEntryPoints.front();
  gpu::Result<gpu::ShaderModule> shaderModule = runtime.createShaderModule(descriptor);
  if (!shaderModule.hasResult()) {
    return {};
  }
  gpu::Result<gpu::BindGroupLayout> bindGroupLayout = runtime.createBindGroupLayout(
      gpu::BindGroupLayoutDescriptor{RcString(name), std::move(layoutEntries)});
  if (!bindGroupLayout.hasResult()) {
    return {};
  }
  gpu::Result<gpu::PipelineLayout> pipelineLayout = runtime.createPipelineLayout(
      gpu::PipelineLayoutDescriptor{RcString(name), {bindGroupLayout.result()}});
  if (!pipelineLayout.hasResult()) {
    return {};
  }
  gpu::Result<gpu::ComputePipeline> pipeline =
      runtime.createComputePipeline(gpu::ComputePipelineDescriptor{
          RcString(name), pipelineLayout.result(),
          gpu::ComputeState{shaderModule.result(), entryPoint.name}, entryPoint.workgroupSize});
  if (!pipeline.hasResult()) {
    return {};
  }

  RuntimeComputeProgram program;
  program.shaderModule = std::move(shaderModule).result();
  program.bindGroupLayout = std::move(bindGroupLayout).result();
  program.pipelineLayout = std::move(pipelineLayout).result();
  program.pipeline = std::move(pipeline).result();
  program.workgroupSize = entryPoint.workgroupSize;
  return program;
}

/// True when \p shader exposes exactly one two-dimensional compute entry point.
/// @param shader Static compiled shader interface.
bool HasSingleComputeEntry(const gpu::shader::CompiledShaderView& shader) {
  const auto& shape = shader.entryPoints.empty() ? std::array<uint32_t, 3>{0, 0, 0}
                                                 : shader.entryPoints.front().workgroupSize;
  return shader.entryPoints.size() == 1 &&
         shader.entryPoints.front().stage == gpu::ShaderStage::Compute && shape[0] > 0 &&
         shape[1] > 0 && shape[2] == 1;
}

/// Creates an output/parameter program with no sampled input, such as feFlood.
/// @param runtime Device receiving the selected precompiled projection.
/// @param linked The family's linked artifact. @param label Diagnostic program label.
RuntimeComputeProgram CreateReflectedOutputProgram(gpu::Device& runtime,
                                                   const gpu::shader::CompiledShaderView& linked,
                                                   std::string_view label) {
  const gpu::shader::CompiledShaderView& shader = SelectShaderProjection(runtime, linked);
  const auto* output = shader.resource("outputTexture");
  const auto* params = shader.resource("params");
  if (!output || !params) {
    return {};
  }
  RuntimeComputeProgram result = CreateReflectedProgram(runtime, linked, label);
  result.inputOutputParameterBindings = {UINT32_MAX, output->binding, params->binding};
  return result;
}

/// Creates a source/output/parameter program using its compiled resource interface.
/// @param runtime Device receiving the selected precompiled projection.
/// @param linked The family's linked artifact. @param label Diagnostic program label.
/// @param inputName Authored name of the single sampled input.
RuntimeComputeProgram CreateReflectedFilterProgram(gpu::Device& runtime,
                                                   const gpu::shader::CompiledShaderView& linked,
                                                   std::string_view label,
                                                   std::string_view inputName = "inputTexture") {
  const gpu::shader::CompiledShaderView& shader = SelectShaderProjection(runtime, linked);
  const auto* input = shader.resource(inputName);
  const auto* output = shader.resource("outputTexture");
  const auto* params = shader.resource("params");
  if (!input || !output || !params) {
    return {};
  }
  RuntimeComputeProgram result = CreateReflectedProgram(runtime, linked, label);
  result.inputOutputParameterBindings = {input->binding, output->binding, params->binding};
  if (const auto* table = shader.resource("transferTable")) {
    if (table->type != gpu::BindingType::ReadOnlyStorageBuffer) {
      return {};
    }
    result.transferTableBinding = table->binding;
  }
  if (const auto* coefficients = shader.resource("coefficients")) {
    if (coefficients->type != gpu::BindingType::ReadOnlyStorageBuffer ||
        coefficients->runtimeArrayStrideBytes == 0) {
      return {};
    }
    result.coefficientsBinding = coefficients->binding;
  }
  return result;
}

/// Authored resource names of a two-input program, in bind order.
struct TwoInputNames {
  std::string_view source;                    //!< First sampled input.
  std::string_view backdrop;                  //!< Second sampled input.
  std::string_view output = "outputTexture";  //!< Storage destination.
  std::string_view params = "params";         //!< Parameter block, or empty for none.
};

/// Creates a two-input program using its reflected resources and compute interface.
/// @param runtime Device receiving the selected precompiled projection.
/// @param linked The family's linked artifact. @param label Diagnostic program label.
/// @param names Authored resource names to resolve.
RuntimeComputeProgram CreateReflectedTwoInputProgram(gpu::Device& runtime,
                                                     const gpu::shader::CompiledShaderView& linked,
                                                     std::string_view label, TwoInputNames names) {
  const gpu::shader::CompiledShaderView& shader = SelectShaderProjection(runtime, linked);
  const auto* source = shader.resource(names.source);
  const auto* backdrop = shader.resource(names.backdrop);
  const auto* output = shader.resource(names.output);
  const auto* params = names.params.empty() ? nullptr : shader.resource(names.params);
  if (!source || !backdrop || !output || (!names.params.empty() && !params)) {
    return {};
  }
  RuntimeComputeProgram result = CreateReflectedProgram(runtime, linked, label);
  result.twoInputBindings = {source->binding, backdrop->binding, output->binding,
                             params ? params->binding : UINT32_MAX};
  return result;
}

/// The bytes of \p value, for a parameter-buffer upload of a host struct.
/// @param value Host-side block; the returned span aliases it and must not outlive it.
template <typename T>
std::span<const uint8_t> UniformBytes(const T& value UTILS_LIFETIME_BOUND) {
  return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&value), sizeof(T));
}

/// Records one source-to-destination compute dispatch with a parameter block, through the runtime.
/// Returns false without recording anything when the pipeline was never built or any resource the
/// pass needs is refused.
///
/// @param arena Frame arena owning the resources and the encoder.
/// @param program Pipeline and layout to dispatch, built from the matching program.
/// @param input Source texture, borrowed. @param output Destination texture, borrowed.
/// @param uniforms Parameter block to upload. @param label Debug label stem for the pass.
/// @param transferTable Optional read-only storage table bound at its reflected slot.
/// @param destinationExtent Optional dispatch extent; defaults to the source dimensions.
/// @param coefficients Runtime-sized array payload, uploaded beside the parameter block and bound
/// at the program's reflected `coefficients` slot; required exactly when the program has one.
[[nodiscard]] bool dispatchRuntimeInputOutputParameters(
    FilterResourceArena& arena, const RuntimeComputeProgram& program, FilterTexture input,
    FilterTexture output, std::span<const uint8_t> uniforms, const char* label,
    const gpu::Buffer* transferTable = nullptr,
    std::optional<gpu::Extent2d> destinationExtent = std::nullopt,
    std::span<const uint8_t> coefficients = {}) {
  if (!program.pipeline.isValid()) {
    return false;
  }

  if ((transferTable != nullptr) != program.transferTableBinding.has_value() ||
      coefficients.empty() == program.coefficientsBinding.has_value()) {
    return false;
  }

  if (!input || !output) {
    return false;
  }
  const gpu::TextureView* sourceView =
      arena.createRuntimeTextureView(*input.texture, RcString(label));
  const gpu::TextureView* destinationView =
      arena.createRuntimeTextureView(*output.texture, RcString(label));
  const FilterResourceCache::RuntimeParameterSlot uniformSlot =
      arena.writeRuntimeParameterSlot(uniforms);
  if (sourceView == nullptr || destinationView == nullptr || uniformSlot.buffer == nullptr) {
    return false;
  }

  const auto bindings = program.inputOutputParameterBindings;
  std::vector<gpu::BindGroupEntry> entries;
  entries.reserve(5);
  entries.push_back({bindings[0], gpu::TextureViewBinding{*sourceView}});
  entries.push_back({bindings[1], gpu::TextureViewBinding{*destinationView}});
  entries.push_back(
      {bindings[2], gpu::BufferBinding{*uniformSlot.buffer, uniformSlot.offset, uniforms.size()}});
  if (transferTable != nullptr) {
    entries.push_back({*program.transferTableBinding,
                       gpu::BufferBinding{*transferTable, 0,
                                          sizeof(gpu::shader::programs::ColorTransferSamples())}});
  }
  if (!coefficients.empty()) {
    const FilterResourceCache::RuntimeParameterSlot coefficientSlot =
        arena.writeRuntimeParameterSlot(coefficients);
    if (coefficientSlot.buffer == nullptr) {
      return false;
    }
    entries.push_back(
        {*program.coefficientsBinding,
         gpu::BufferBinding{*coefficientSlot.buffer, coefficientSlot.offset, coefficients.size()}});
  }
  const gpu::BindGroup* bindGroup =
      arena.createRuntimeBindGroup(program.bindGroupLayout, std::move(entries), RcString(label));
  if (bindGroup == nullptr) {
    return false;
  }

  const gpu::Extent2d extent =
      destinationExtent.value_or(gpu::Extent2d{.width = input.width(), .height = input.height()});
  const gpu::WorkgroupSize shape = program.workgroupSize;
  return arena.dispatchComputePass(RcString(label), program.pipeline, *bindGroup,
                                   (extent.width + shape.x - 1) / shape.x,
                                   (extent.height + shape.y - 1) / shape.y);
}

/// Records a two-input pass, with an optional uniform block, through the runtime.
/// @param arena Frame resources and encoder. @param program Pipeline and matching layout.
/// @param source Source texture. @param destination Backdrop texture. @param output Result texture.
/// @param extent Output dimensions. @param uniforms Optional parameters, bound at the reflected
/// slot.
/// @param label Debug label.
[[nodiscard]] bool dispatchRuntimeTwoInput(FilterResourceArena& arena,
                                           const RuntimeComputeProgram& program,
                                           FilterTexture source, FilterTexture destination,
                                           FilterTexture output, gpu::Extent2d extent,
                                           std::span<const uint8_t> uniforms, const char* label) {
  if (!program.pipeline.isValid() || !source || !destination || !output) {
    return false;
  }
  const gpu::TextureView* sourceView =
      arena.createRuntimeTextureView(*source.texture, RcString(label));
  const gpu::TextureView* destinationView =
      arena.createRuntimeTextureView(*destination.texture, RcString(label));
  const gpu::TextureView* outputView =
      arena.createRuntimeTextureView(*output.texture, RcString(label));
  if (sourceView == nullptr || destinationView == nullptr || outputView == nullptr) {
    return false;
  }
  const auto bindings = program.twoInputBindings;
  std::vector<gpu::BindGroupEntry> entries{{bindings[0], gpu::TextureViewBinding{*sourceView}},
                                           {bindings[1], gpu::TextureViewBinding{*destinationView}},
                                           {bindings[2], gpu::TextureViewBinding{*outputView}}};
  if (!uniforms.empty()) {
    if (bindings[3] == UINT32_MAX) {
      return false;
    }
    const FilterResourceCache::RuntimeParameterSlot slot =
        arena.writeRuntimeParameterSlot(uniforms);
    if (slot.buffer == nullptr) {
      return false;
    }
    entries.push_back(
        {bindings[3], gpu::BufferBinding{*slot.buffer, slot.offset, uniforms.size()}});
  }
  const gpu::BindGroup* bindGroup =
      arena.createRuntimeBindGroup(program.bindGroupLayout, std::move(entries), RcString(label));
  const gpu::WorkgroupSize shape = program.workgroupSize;
  return bindGroup != nullptr &&
         arena.dispatchComputePass(RcString(label), program.pipeline, *bindGroup,
                                   (extent.width + shape.x - 1) / shape.x,
                                   (extent.height + shape.y - 1) / shape.y);
}

/// Pointer to \p value's texture, or null when it is absent.
const FilterTexture* OptionalTexture(const std::optional<FilterTexture>& value) {
  return value ? &*value : nullptr;
}

/// Textures the standard filter inputs resolve to; an absent derived input reads the source.
struct StandardInputTextures {
  FilterTexture sourceGraphic;                   //!< SourceGraphic.
  const FilterTexture* sourceAlpha = nullptr;    //!< SourceAlpha, when prepared.
  const FilterTexture* backdrop = nullptr;       //!< BackgroundImage, when prepared.
  const FilterTexture* backdropAlpha = nullptr;  //!< BackgroundAlpha, when prepared.
  const FilterTexture* fillPaint = nullptr;      //!< FillPaint, when prepared.
  const FilterTexture* strokePaint = nullptr;    //!< StrokePaint, when prepared.
};

/// Resolve a standard input keyword to a texture.
FilterTexture resolveStandardInput(svg::components::FilterStandardInput input,
                                   const StandardInputTextures& textures) {
  using svg::components::FilterStandardInput;
  const FilterTexture* prepared = nullptr;
  switch (input) {
    case FilterStandardInput::SourceGraphic: break;
    case FilterStandardInput::SourceAlpha: prepared = textures.sourceAlpha; break;
    case FilterStandardInput::BackgroundImage: prepared = textures.backdrop; break;
    case FilterStandardInput::BackgroundAlpha: prepared = textures.backdropAlpha; break;
    case FilterStandardInput::FillPaint: prepared = textures.fillPaint; break;
    case FilterStandardInput::StrokePaint: prepared = textures.strokePaint; break;
  }
  return prepared != nullptr ? *prepared : textures.sourceGraphic;
}

/// Resolve an input that names no earlier primitive's result to a texture: a standard input, or
/// the previous result for the implicit input and for a name no earlier primitive produces.
FilterTexture resolveUnnamedInput(const svg::components::FilterInput& input,
                                  FilterTexture currentBuffer,
                                  const StandardInputTextures& standard) {
  if (const auto* stdIn = std::get_if<svg::components::FilterStandardInput>(&input.value)) {
    return resolveStandardInput(*stdIn, standard);
  }
  return currentBuffer;
}

bool graphUsesStandardInput(const svg::components::FilterGraph& filterGraph,
                            svg::components::FilterStandardInput input) {
  for (const svg::components::FilterNode& node : filterGraph.nodes) {
    for (const svg::components::FilterInput& nodeInput : node.inputs) {
      const auto* standardInput =
          std::get_if<svg::components::FilterStandardInput>(&nodeInput.value);
      if (standardInput != nullptr && *standardInput == input) {
        return true;
      }
    }
  }

  return false;
}

/// Returns true if the matrix represents an identity transform
/// (diagonal ones, zero offsets). Used to short-circuit the shader dispatch
/// and avoid the unpremultiply/premultiply round-trip precision loss that
/// tiny-skia also avoids (FilterGraph.cpp:462).
bool isIdentityColorMatrix(const FilterColorMatrixParams& params) {
  // clang-format off
  return params.col0[0] == 1.0f && params.col0[1] == 0.0f && params.col0[2] == 0.0f && params.col0[3] == 0.0f
      && params.col1[0] == 0.0f && params.col1[1] == 1.0f && params.col1[2] == 0.0f && params.col1[3] == 0.0f
      && params.col2[0] == 0.0f && params.col2[1] == 0.0f && params.col2[2] == 1.0f && params.col2[3] == 0.0f
      && params.col3[0] == 0.0f && params.col3[1] == 0.0f && params.col3[2] == 0.0f && params.col3[3] == 1.0f
      && params.col4[0] == 0.0f && params.col4[1] == 0.0f && params.col4[2] == 0.0f && params.col4[3] == 0.0f;
  // clang-format on
}

/// Build the 4x5 color matrix from feColorMatrix parameters.
/// All type variants are pre-computed here so the shader only needs a
/// single generic matrix multiply.
FilterColorMatrixParams buildColorMatrix(
    const svg::components::filter_primitive::ColorMatrix& primitive) {
  FilterColorMatrixParams params{};

  auto setIdentity = [&]() {
    // Identity: R'=R, G'=G, B'=B, A'=A, offsets=0.
    params.col0[0] = 1.0f;  // R' from R
    params.col1[1] = 1.0f;  // G' from G
    params.col2[2] = 1.0f;  // B' from B
    params.col3[3] = 1.0f;  // A' from A
  };

  using Type = svg::components::filter_primitive::ColorMatrix::Type;

  switch (primitive.type) {
    case Type::Matrix: {
      if (primitive.values.size() == 20) {
        // Row-major 4x5 → column-major 5×4.
        for (int row = 0; row < 4; ++row) {
          params.col0[row] = static_cast<float>(primitive.values[row * 5 + 0]);
          params.col1[row] = static_cast<float>(primitive.values[row * 5 + 1]);
          params.col2[row] = static_cast<float>(primitive.values[row * 5 + 2]);
          params.col3[row] = static_cast<float>(primitive.values[row * 5 + 3]);
          params.col4[row] = static_cast<float>(primitive.values[row * 5 + 4]);
        }
      } else {
        setIdentity();
      }
      break;
    }

    case Type::Saturate: {
      if (primitive.values.size() > 1) {
        setIdentity();
        break;
      }
      const float s = primitive.values.empty() ? 1.0f : static_cast<float>(primitive.values[0]);
      // SVG spec saturate matrix:
      //   | 0.213+0.787s  0.715-0.715s  0.072-0.072s  0  0 |
      //   | 0.213-0.213s  0.715+0.285s  0.072-0.072s  0  0 |
      //   | 0.213-0.213s  0.715-0.715s  0.072+0.928s  0  0 |
      //   | 0             0             0              1  0 |
      params.col0[0] = 0.213f + 0.787f * s;
      params.col0[1] = 0.213f - 0.213f * s;
      params.col0[2] = 0.213f - 0.213f * s;
      params.col0[3] = 0.0f;
      params.col1[0] = 0.715f - 0.715f * s;
      params.col1[1] = 0.715f + 0.285f * s;
      params.col1[2] = 0.715f - 0.715f * s;
      params.col1[3] = 0.0f;
      params.col2[0] = 0.072f - 0.072f * s;
      params.col2[1] = 0.072f - 0.072f * s;
      params.col2[2] = 0.072f + 0.928f * s;
      params.col2[3] = 0.0f;
      params.col3[3] = 1.0f;
      break;
    }

    case Type::HueRotate: {
      if (primitive.values.size() > 1) {
        setIdentity();
        break;
      }
      const double angleDeg = primitive.values.empty() ? 0.0 : primitive.values[0];
      const double rad = angleDeg * std::numbers::pi / 180.0;
      const float c = static_cast<float>(std::cos(rad));
      const float s = static_cast<float>(std::sin(rad));
      // SVG spec hueRotate matrix (from the spec table).
      params.col0[0] = 0.213f + 0.787f * c - 0.213f * s;
      params.col0[1] = 0.213f - 0.213f * c + 0.143f * s;
      params.col0[2] = 0.213f - 0.213f * c - 0.787f * s;
      params.col0[3] = 0.0f;
      params.col1[0] = 0.715f - 0.715f * c - 0.715f * s;
      params.col1[1] = 0.715f + 0.285f * c + 0.140f * s;
      params.col1[2] = 0.715f - 0.715f * c + 0.715f * s;
      params.col1[3] = 0.0f;
      params.col2[0] = 0.072f - 0.072f * c + 0.928f * s;
      params.col2[1] = 0.072f - 0.072f * c - 0.283f * s;
      params.col2[2] = 0.072f + 0.928f * c + 0.072f * s;
      params.col2[3] = 0.0f;
      params.col3[3] = 1.0f;
      break;
    }

    case Type::LuminanceToAlpha: {
      // R'=0, G'=0, B'=0, A'= 0.2126*R + 0.7152*G + 0.0722*B.
      params.col0[3] = 0.2126f;
      params.col1[3] = 0.7152f;
      params.col2[3] = 0.0722f;
      break;
    }
  }

  return params;
}

/// Map a ConvolveMatrix EdgeMode to the shader's uint.
uint32_t toConvolveEdgeMode(svg::components::filter_primitive::ConvolveMatrix::EdgeMode mode) {
  using EM = svg::components::filter_primitive::ConvolveMatrix::EdgeMode;
  switch (mode) {
    case EM::Duplicate: return 0;
    case EM::Wrap: return 1;
    case EM::None: return 2;
  }
  return 0;
}

constexpr size_t kComponentTransferHeaderWords =
    gpu::shader::programs::kComponentTransferHeaderWords;
using ComponentTransferData = SmallVector<float, kComponentTransferHeaderWords + 1>;

/// Encodes four 32-byte function records followed by their unquantized table values.
/// Integer fields are exact f32 values: uint8_t kinds, counts <= 1024, and offsets <= 4096.
std::optional<ComponentTransferData> BuildComponentTransferData(
    const svg::components::filter_primitive::ComponentTransfer& primitive) {
  using Func = svg::components::filter_primitive::ComponentTransfer::Func;
  const std::array<const Func*, 4> functions{&primitive.funcR, &primitive.funcG, &primitive.funcB,
                                             &primitive.funcA};
  size_t tableCount = 0;
  for (const Func* function : functions) {
    if (function->tableValues.size() > svg::components::kMaximumFilterTableValues) {
      return std::nullopt;
    }
    tableCount += function->tableValues.size();
  }
  ComponentTransferData result;
  // The runtime storage array requires one element even when no channel uses a table.
  result.resize(kComponentTransferHeaderWords + std::max<size_t>(tableCount, 1));
  float* word = result.data();
  uint32_t offset = 0;
  for (const Func* function : functions) {
    *word++ = static_cast<float>(function->type);
    *word++ = static_cast<float>(offset);
    *word++ = static_cast<float>(function->tableValues.size());
    for (double coefficient : {function->slope, function->intercept, function->amplitude,
                               function->exponent, function->offset}) {
      *word++ = static_cast<float>(coefficient);
    }
    offset += static_cast<uint32_t>(function->tableValues.size());
  }
  for (const Func* function : functions) {
    for (double value : function->tableValues) {
      *word++ = static_cast<float>(value);
    }
  }
  return result;
}

}  // namespace

RuntimeComputeProgram CreateReflectedProgram(gpu::Device& runtime,
                                             const gpu::shader::CompiledShaderView& linked,
                                             std::string_view label) {
  const gpu::shader::CompiledShaderView& shader = SelectShaderProjection(runtime, linked);
  if (!HasSingleComputeEntry(shader)) {
    return {};
  }
  return CreateRuntimeComputeProgram(
      runtime, gpu::shader::MakeShaderDescriptor(shader, runtime.shaderSourceKind(), label),
      gpu::shader::MakeBindingLayout(shader));
}

GeodeFilterEngine::GeodeFilterEngine(GeodeDevice& device, bool verbose)
    : GeodeFilterEngine(device, verbose, ProgramsBuiltLater{}) {
  while (buildNextProgram()) {}
}

GeodeFilterEngine::GeodeFilterEngine(GeodeDevice& device, bool verbose, ProgramsBuiltLater)
    : device_(device), verbose_(verbose), resourceCache_(std::make_unique<FilterResourceCache>()) {}

bool GeodeFilterEngine::buildNextProgram() {
  // Every program is built from its precompiled artifact; binding slots and workgroup shapes
  // come from reflection, so a shader edit that changes them cannot desynchronize the host.
  using Step = void (*)(GeodeFilterEngine&, gpu::Device&);
  static constexpr Step kSteps[] = {
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.blurProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(GaussianBlur), "GaussianBlur");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.blurLineProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(GaussianBlurLine), "GaussianBlurLine");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.offsetProgram_ =
            CreateReflectedFilterProgram(runtime, DONNER_LINKED_SHADER_ARTIFACT(Offset), "Offset");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.colorMatrixProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(FilterColorMatrix), "FilterColorMatrix");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.floodProgram_ =
            CreateReflectedOutputProgram(runtime, DONNER_LINKED_SHADER_ARTIFACT(Flood), "Flood");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.mergeProgram_ = CreateReflectedTwoInputProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(Merge), "Merge",
            {"sourceTexture", "destinationTexture", "outputTexture", ""});
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.compositeProgram_ =
            CreateReflectedTwoInputProgram(runtime, DONNER_LINKED_SHADER_ARTIFACT(Composite),
                                           "Composite", {"sourceTexture", "destinationTexture"});
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.blendProgram_ =
            CreateReflectedTwoInputProgram(runtime, DONNER_LINKED_SHADER_ARTIFACT(FilterBlend),
                                           "FilterBlend", {"in1_tex", "in2_tex", "output_tex"});
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.morphologyProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(Morphology), "Morphology");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.componentTransferProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(ComponentTransfer), "ComponentTransfer");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.convolveMatrixProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(ConvolveMatrix), "ConvolveMatrix");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.turbulenceProgram_ = CreateReflectedProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(Turbulence), "Turbulence");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.displacementMapProgram_ =
            CreateReflectedTwoInputProgram(runtime, DONNER_LINKED_SHADER_ARTIFACT(DisplacementMap),
                                           "DisplacementMap", {"sourceTexture", "mapTexture"});
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.diffuseLightingProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(DiffuseLighting), "DiffuseLighting");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.specularLightingProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(SpecularLighting), "SpecularLighting");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.dropShadowProgram_ =
            CreateReflectedTwoInputProgram(runtime, DONNER_LINKED_SHADER_ARTIFACT(DropShadow),
                                           "DropShadow", {"sourceTexture", "blurredTexture"});
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.imageProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(FilterImage), "FilterImage", "imageTexture");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.tileProgram_ =
            CreateReflectedFilterProgram(runtime, DONNER_LINKED_SHADER_ARTIFACT(Tile), "Tile");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.subregionClipProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(SubregionClip), "SubregionClip");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.filterResolveProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(FilterResolve), "FilterResolve");
      },
      [](GeodeFilterEngine& self, gpu::Device& runtime) {
        self.colorSpaceConvertProgram_ = CreateReflectedFilterProgram(
            runtime, DONNER_LINKED_SHADER_ARTIFACT(ColorSpaceConvert), "ColorSpaceConvert");
      },
      [](GeodeFilterEngine& self, gpu::Device&) { self.createColorTransferTable(); },
  };
  if (nextProgram_ == std::size(kSteps)) {
    return false;
  }
  kSteps[nextProgram_++](*this, device_.runtimeDevice());
  return nextProgram_ < std::size(kSteps);
}

void GeodeFilterEngine::createColorTransferTable() {
  // The transfer table is immutable process data shared by resolve and color-space conversion.
  {
    const auto& samples = gpu::shader::programs::ColorTransferSamples();
    static_assert(sizeof(samples) ==
                  gpu::shader::programs::kFilterResolveTransferCount * sizeof(float));
    auto table = device_.runtimeDevice().createBuffer(
        {"FilterColorTransferTable", sizeof(samples),
         gpu::BufferUsage::Storage | gpu::BufferUsage::CopyDst});
    if (table.hasResult()) {
      colorTransferTable_ = std::move(table).result();
      if (device_.runtimeDevice()
              .writeBuffer(colorTransferTable_, 0, UniformBytes(samples))
              .hasError()) {
        colorTransferTable_ = {};
      }
    }
  }
}

GeodeFilterEngine::~GeodeFilterEngine() = default;

void GeodeFilterEngine::beginFrame() {
  if (resourceCache_) {
    resourceCache_->beginFrame();
  }
}

void GeodeFilterEngine::forgetTexture(const gpu::ResourceIdentity& texture) {
  if (resourceCache_) {
    resourceCache_->forgetTexture(texture);
  }
}

GeodeFilterEngine::CachedBindingCounts GeodeFilterEngine::cachedBindingCountsForTesting() const {
  const auto [views, bindGroups] = resourceCache_->cachedBindingCounts();
  return CachedBindingCounts{views, bindGroups};
}

namespace {}  // namespace

using FilterExecutionCoordinates = svg::FilterRegionContext;

namespace fp = svg::components::filter_primitive;

/// Values and coordinates retained while one filter graph executes.
struct FilterGraphExecution {
  FilterGraphExecution(GeodeFilterEngine& engine, const svg::components::FilterGraph& graph,
                       FilterTexture sourceGraphic, const Box2d& filterRegion,
                       const Transform2d& deviceFromFilter,
                       FilterTextureAllocator& textureAllocator,
                       svg::components::FilterExecutionBudget* executionBudget,
                       std::optional<FilterTilePlan> admittedPlan,
                       FrameCommandBufferSink* frameSink,
                       std::optional<FilterTexture> backdropSource,
                       std::optional<FilterTexture> fillPaintSource,
                       std::optional<FilterTexture> strokePaintSource,
                       const Box2d* outputClipRegion, FilterImageTextureSource* imageTextures)
      : engine(engine),
        graph(graph),
        imageTextures(imageTextures),
        sourceGraphic(sourceGraphic),
        backdropSource(backdropSource),
        fillPaintSource(fillPaintSource),
        strokePaintSource(strokePaintSource),
        executionBudget(executionBudget),
        admittedPlan(admittedPlan),
        arena(engine.device_, textureAllocator, *engine.resourceCache_,
              engine.chunkSubmittedHookForTesting_, frameSink),
        coordinates(graph, Vector2i(sourceGraphic.width(), sourceGraphic.height()), filterRegion,
                    deviceFromFilter),
        outputRegion(outputClipRegion ? *outputClipRegion : filterRegion),
        currentBuffer(sourceGraphic),
        axisAligned(NearZero(deviceFromFilter.data[1], 1e-6) &&
                    NearZero(deviceFromFilter.data[2], 1e-6)) {}

  FilterTexture run();
  FilterTexture runNodes();
  FilterTexture runTiled(const FilterTilePlan& plan);
  bool prepareStandardInputs();
  bool prepareBackdrop();
  bool preparePaintInput(svg::components::FilterStandardInput input,
                         const std::optional<FilterTexture>& source,
                         std::optional<FilterTexture>& prepared, const char* fallbackLabel);
  bool preparePaintInputs();

  /// A full texture and the tile buffer one tile of it is copied into.
  template <typename Texture>
  struct TileCopyOf {
    Texture full;  //!< Texture the tile is read from.
    Texture tile;  //!< Buffer the tile is copied into.
  };
  using TileCopy = TileCopyOf<FilterTexture>;
  using OptionalTileCopy = TileCopyOf<std::optional<FilterTexture>>;
  bool createOptionalTileBuffer(const FilterTilePlan& plan, const char* label,
                                const std::optional<FilterTexture>& full,
                                std::optional<FilterTexture>& tile);
  bool createTileBuffers(const FilterTilePlan& plan, FilterTexture fullSource,
                         const std::optional<FilterTexture>& fullBackdrop,
                         const std::optional<FilterTexture>& fullFillPaint,
                         const std::optional<FilterTexture>& fullStrokePaint,
                         FilterTexture& tileInput, std::optional<FilterTexture>& tileBackdrop,
                         std::optional<FilterTexture>& tileFillPaint,
                         std::optional<FilterTexture>& tileStrokePaint);
  bool loadTile(const FilterTilePlan& plan, gpu::Origin2d origin, TileCopy source,
                OptionalTileCopy backdropCopy, OptionalTileCopy fillPaintCopy,
                OptionalTileCopy strokePaintCopy);
  /// Texture for input slot \p slot of the node at \p nodeIndex.
  FilterTexture inputFor(size_t nodeIndex, size_t slot) const;
  /// Clears \p input outside \p region. A \p transformed clip keeps pixels whose centers map
  /// inside \p region; otherwise it keeps every device pixel \p region touches, the extent of a
  /// primitive subregion.
  FilterTexture clip(FilterTexture input, const Box2d& region, bool transformed,
                     bool resolve = false);
  /// Clears the graph's \p output outside the filter region and resolves it to RGBA8. The region
  /// keeps pixels whose centers lie inside it under every transform.
  FilterTexture clipOutputToFilterRegion(FilterTexture output);
  void record(const svg::components::FilterNode& node, const Box2d& subregion, FilterTexture output,
              size_t nodeIndex);
  void indexNamedResults();
  void retainLiveValues(size_t nodeIndex);

  /// Marks a node index that no primitive refers to.
  static constexpr uint32_t kNoNode = std::numeric_limits<uint32_t>::max();

  GeodeFilterEngine& engine;
  const svg::components::FilterGraph& graph;
  /// Resolves `feImage` rasters held as GPU textures, or null when the caller holds none.
  FilterImageTextureSource* imageTextures;
  FilterTexture sourceGraphic;
  /// Unclipped BackgroundImage input for the current tile, when the caller supplied one.
  std::optional<FilterTexture> backdropSource;
  /// FillPaint input for the current tile, when the caller supplied one.
  std::optional<FilterTexture> fillPaintSource;
  /// StrokePaint input for the current tile, when the caller supplied one.
  std::optional<FilterTexture> strokePaintSource;
  Vector2d tileOrigin = Vector2d::Zero();
  /// Size of the whole raster the graph runs over, which a tile is part of.
  gpu::Extent2d rasterExtent;
  svg::components::FilterExecutionBudget* executionBudget;
  std::optional<FilterTilePlan> admittedPlan;
  FilterResourceArena arena;
  FilterExecutionCoordinates coordinates;
  Box2d outputRegion;  ///< Final crop, after all primitive stages.
  FilterTexture currentBuffer;
  std::optional<FilterTexture> sourceAlpha;
  std::optional<FilterTexture> backdrop;       //!< BackgroundImage, clipped to the filter region.
  std::optional<FilterTexture> backdropAlpha;  //!< BackgroundAlpha derived from \ref backdrop.
  std::optional<FilterTexture> fillPaint;      //!< FillPaint, clipped to the filter region.
  std::optional<FilterTexture> strokePaint;    //!< StrokePaint, clipped to the filter region.
  /// For every input of every node, in graph order, the index of the latest earlier node whose
  /// result the input names, or \ref kNoNode when it names none. Filled by \ref indexNamedResults
  /// once the graph is admitted, so a lookup during execution compares no names.
  SmallVector<uint32_t, svg::components::kMaximumFilterGraphNodes * 2> inputProducers;
  /// Offset of each node's first entry in \ref inputProducers, plus one entry past the last node.
  SmallVector<uint32_t, svg::components::kMaximumFilterGraphNodes + 1> firstInput;
  /// Index of the last node that reads each node's result, or \ref kNoNode when none does.
  SmallVector<uint32_t, svg::components::kMaximumFilterGraphNodes> lastReader;
  /// Output of each node, by node index, while a later node still reads it.
  SmallVector<FilterTexture, svg::components::kMaximumFilterGraphNodes> namedOutputs;
  bool axisAligned;
  uint64_t executedTiles = 0;
  uint64_t admittedWorkUnits = 0;
};

/// The primitive visitor owns node-local conversion and clip decisions.
struct FilterNodeExecution {
  FilterNodeExecution(FilterGraphExecution& execution, size_t nodeIndex)
      : execution(execution),
        nodeIndex(nodeIndex),
        node(execution.graph.nodes[nodeIndex]),
        engine(execution.engine),
        arena(execution.arena),
        coordinates(execution.coordinates),
        input(execution.inputFor(nodeIndex, 0)),
        regionSample(coordinates.sampleNodeSubregion(node)),
        subregion(regionSample.bounds),
        linearRgb(
            node.colorInterpolationFilters.value_or(execution.graph.colorInterpolationFilters) !=
            svg::ColorInterpolationFilters::SRGB),
        outputLinear(linearRgb) {}

  FilterTexture run();
  FilterTexture toNodeSpace(FilterTexture texture);
  bool convertBinaryInputs(FilterTexture& second);
  std::optional<Box2d> blurClip(double sx, double sy) const;
  FilterTexture apply(const fp::GaussianBlur& primitive);
  FilterTexture apply(const fp::Offset& primitive);
  FilterTexture apply(const fp::ColorMatrix& primitive);
  FilterTexture apply(const fp::Flood& primitive);
  FilterTexture apply(const fp::Merge& primitive);
  FilterTexture apply(const fp::Composite& primitive);
  FilterTexture apply(const fp::Blend& primitive);
  FilterTexture apply(const fp::Morphology& primitive);
  FilterTexture apply(const fp::ComponentTransfer& primitive);
  FilterTexture apply(const fp::ConvolveMatrix& primitive);
  FilterTexture apply(const fp::Turbulence& primitive);
  FilterTexture apply(const fp::DisplacementMap& primitive);
  FilterTexture apply(const fp::DiffuseLighting& primitive);
  FilterTexture apply(const fp::SpecularLighting& primitive);
  FilterTexture apply(const fp::DropShadow& primitive);
  FilterTexture apply(const fp::Image& primitive);
  FilterTexture apply(const fp::Tile& primitive);

  FilterGraphExecution& execution;
  size_t nodeIndex;  ///< Position of \ref node in the graph.
  const svg::components::FilterNode& node;
  GeodeFilterEngine& engine;
  FilterResourceArena& arena;
  FilterExecutionCoordinates& coordinates;
  FilterTexture input;
  svg::FilterRegionSample regionSample;
  Box2d subregion;
  bool linearRgb;
  bool outputLinear;
  bool clipMergedIntoBlur = false;
  bool finalResolve = false;
};

namespace {

bool CanTileFilter(const svg::components::FilterGraph& graph, uint32_t width, uint32_t height,
                   const Transform2d& transform) {
  return !graph.empty() && width && height && width <= 4096 && height <= 4096 &&
         NearZero(transform.data[1], 1e-6) && NearZero(transform.data[2], 1e-6);
}

/// One pass of a 3-pass box-blur approximation of a Gaussian.
/// Mirrors tiny-skia's `computeBoxPasses` (third_party/tiny-skia-cpp/src/
/// tiny_skia/filter/GaussianBlur.cpp) so the Geode and software backends
/// match in pixel coverage and effective sigma.
struct BoxPass {
  int32_t left;
  int32_t right;
};

struct BoxBlurPlan {
  std::array<BoxPass, 3> passes{};
  int numPasses = 0;
};

BoxBlurPlan computeBoxPasses(double sigma) {
  // Same window-size formula as tiny-skia: window = round(sigma * 3*sqrt(2π)/4).
  constexpr double kMaxSigma = svg::components::kMaximumFilterPixelRadius;
  if (!std::isfinite(sigma) || sigma > kMaxSigma) {
    sigma = kMaxSigma;
  }
  const double kWindowScale = 3.0 * std::sqrt(2.0 * std::numbers::pi_v<double>) / 4.0;
  const int window = std::max(1, static_cast<int>(std::floor(sigma * kWindowScale + 0.5)));

  BoxBlurPlan plan;
  if (window <= 1) {
    return plan;
  }

  if ((window & 1) != 0) {
    const int radius = window / 2;
    for (int i = 0; i < 3; ++i) {
      plan.passes[i] = {radius, radius};
    }
    plan.numPasses = 3;
  } else {
    const int half = window / 2;
    plan.passes[0] = {half, half - 1};
    plan.passes[1] = {half - 1, half};
    plan.passes[2] = {half, half};
    plan.numPasses = 3;
  }
  return plan;
}

/// Conservative sampling support of one graph in device pixels.
struct FilterSamplingHalo {
  Vector2d scale;
  Vector2d bounds;
  Transform2d transform;
  bool objectBounds = false;
  Vector2d halo = Vector2d::Zero();

  double deviation(double value, double bound, double pixelScale) const {
    return value >= 0 ? svg::BoundedPositiveFilterPixels(
                            svg::FilterLengthInPixels(value, bound, pixelScale, objectBounds))
                      : 0;
  }

  static double blur(double deviation) {
    if (!(deviation > 0)) {
      return 0;
    }
    const BoxBlurPlan boxes = deviation >= 2.0 ? computeBoxPasses(deviation) : BoxBlurPlan{};
    if (boxes.numPasses != 0) {
      int left = 0;
      int right = 0;
      for (int index = 0; index < boxes.numPasses; ++index) {
        left += boxes.passes[index].left;
        right += boxes.passes[index].right;
      }
      return std::max(left, right);
    }
    return std::min(std::ceil(3.0f * static_cast<float>(deviation)), 127.0f);
  }

  bool add(const fp::GaussianBlur& value) {
    if (value.edgeMode == fp::GaussianBlur::EdgeMode::Wrap) {
      return false;
    }
    halo += Vector2d(blur(deviation(value.stdDeviationX, bounds.x, scale.x)),
                     blur(deviation(value.stdDeviationY, bounds.y, scale.y)));
    return true;
  }

  bool add(const fp::Morphology& value) {
    if (value.radiusX < 0 || value.radiusY < 0) {
      return true;
    }
    halo += Vector2d(std::ceil(deviation(value.radiusX, bounds.x, scale.x)),
                     std::ceil(deviation(value.radiusY, bounds.y, scale.y)));
    return true;
  }

  bool add(const fp::Offset& value) {
    const Vector2d offset =
        svg::FilterOffsetInPixels({value.dx, value.dy}, bounds, objectBounds, transform);
    halo += Vector2d(std::ceil(std::abs(svg::BoundedFilterOffsetPixels(offset.x))),
                     std::ceil(std::abs(svg::BoundedFilterOffsetPixels(offset.y))));
    return true;
  }

  bool add(const fp::DropShadow& value) {
    add(fp::Offset{value.dx, value.dy});
    halo += Vector2d(blur(deviation(value.stdDeviationX, bounds.x, scale.x)),
                     blur(deviation(value.stdDeviationY, bounds.y, scale.y)));
    return true;
  }

  /// A displaced pixel reads its input around its position plus `M * (channels - 0.5)`, and the
  /// program clamps each map channel to [0, 1], so the per-axis displacement is at most
  /// `0.5 * (|xx| + |xy|)` in X and `0.5 * (|yx| + |yy|)` in Y. The program's matrix entries are
  /// these same values rounded to `f32`, which cannot pass the next whole pixel. It reads
  /// bilinearly at the rounded-down position and the pixel after it, which carries weight only
  /// when the position is not whole, so no weighted read passes the position rounded up.
  bool add(const fp::DisplacementMap& value) {
    const svg::DisplacementScaleMatrix matrix =
        svg::DisplacementScaleInPixels(value.scale, bounds, objectBounds, transform);
    halo += Vector2d(std::ceil(0.5 * (std::abs(matrix.xx) + std::abs(matrix.xy))),
                     std::ceil(0.5 * (std::abs(matrix.yx) + std::abs(matrix.yy))));
    return true;
  }

  /// Noise depends only on the pixel's own position, which a tile carries.
  bool add(const fp::Turbulence&) { return true; }

  /// The surface normal reads the 3 x 3 neighborhood of each pixel.
  bool add(const fp::DiffuseLighting&) {
    halo += Vector2d(1.0, 1.0);
    return true;
  }

  /// The surface normal reads the 3 x 3 neighborhood of each pixel.
  bool add(const fp::SpecularLighting&) {
    halo += Vector2d(1.0, 1.0);
    return true;
  }

  bool add(const fp::ConvolveMatrix& value) {
    if (value.edgeMode == fp::ConvolveMatrix::EdgeMode::Wrap || value.orderX <= 0 ||
        value.orderY <= 0 || value.orderX > svg::components::kMaximumFilterConvolveOrder ||
        value.orderY > svg::components::kMaximumFilterConvolveOrder) {
      return false;
    }
    halo += Vector2d(value.orderX, value.orderY);
    return true;
  }

  template <typename T>
  bool add(const T&) {
    return std::is_same_v<T, fp::Flood> || std::is_same_v<T, fp::ColorMatrix> ||
           std::is_same_v<T, fp::ComponentTransfer> || std::is_same_v<T, fp::Blend> ||
           std::is_same_v<T, fp::Composite> || std::is_same_v<T, fp::Merge>;
  }
};

std::optional<Vector2d> ComputeFilterSamplingHalo(const svg::components::FilterGraph& graph,
                                                  const Transform2d& transform) {
  const double scaleX = svg::FilterDeviceScaleX(transform);
  const double scaleY = svg::FilterDeviceScaleY(transform, scaleX);
  const Vector2d bounds =
      graph.elementBoundingBox ? graph.elementBoundingBox->size() : Vector2d(1.0, 1.0);
  FilterSamplingHalo support{Vector2d(scaleX, scaleY), bounds, transform,
                             graph.primitiveUnits == svg::PrimitiveUnits::ObjectBoundingBox};
  for (const auto& node : graph.nodes) {
    if (!std::visit([&](const auto& primitive) { return support.add(primitive); },
                    node.primitive) ||
        !std::isfinite(support.halo.x) || !std::isfinite(support.halo.y)) {
      return std::nullopt;
    }
  }
  return support.halo;
}

FilterTilePlan FitFilterTiles(FilterTilePlan plan, Vector2d halo, gpu::Extent2d maximumExtent) {
  const uint32_t tileWidth = std::min(plan.width, maximumExtent.width);
  const uint32_t tileHeight = std::min(plan.height, maximumExtent.height);
  if ((tileWidth < plan.width && halo.x * 2 >= tileWidth) ||
      (tileHeight < plan.height && halo.y * 2 >= tileHeight)) {
    return plan;
  }
  plan.tileWidth = tileWidth;
  plan.tileHeight = tileHeight;
  plan.coreWidth =
      tileWidth == plan.width ? plan.width : tileWidth - 2 * static_cast<uint32_t>(halo.x);
  plan.coreHeight =
      tileHeight == plan.height ? plan.height : tileHeight - 2 * static_cast<uint32_t>(halo.y);
  plan.tiles = uint64_t{(plan.width + plan.coreWidth - 1) / plan.coreWidth} *
               ((plan.height + plan.coreHeight - 1) / plan.coreHeight);
  return plan;
}

bool FilterPlanFits(const svg::components::FilterGraph& graph, const FilterTilePlan& plan,
                    uint64_t retainedBufferBytes, Vector2d pixelScale, uint64_t& bytes) {
  using namespace svg::components;
  uint64_t work = 0;
  if (!FilterGraphExecutionCost(
          graph, plan.workPixels(), FilterMemoryModel::GpuAllNodes, work, bytes, plan.pixels(),
          plan.tiles, pixelScale,
          Vector2i(static_cast<int>(plan.tileWidth), static_cast<int>(plan.tileHeight)))) {
    return false;
  }
  bytes +=
      plan.additionalTextureBytes() + uint64_t{plan.width} * plan.height * 4 + retainedBufferBytes;
  return bytes <= kMaximumFilterFrameBytes;
}

/// Whether \p graph generates noise or reads a displaced or lit neighborhood, which tiles only when
/// its untiled execution does not fit, so such a graph keeps its untiled pixels wherever they fit.
bool TilesOnlyPastUntiledLimits(const svg::components::FilterGraph& graph) {
  return std::any_of(graph.nodes.begin(), graph.nodes.end(), [](const auto& node) {
    return std::holds_alternative<fp::Turbulence>(node.primitive) ||
           std::holds_alternative<fp::DisplacementMap>(node.primitive) ||
           std::holds_alternative<fp::DiffuseLighting>(node.primitive) ||
           std::holds_alternative<fp::SpecularLighting>(node.primitive);
  });
}

/// If the preferred square cannot fit, minimize repeated halo work among admitted strips and
/// squares, breaking ties by peak bytes. A smaller working texture can otherwise repeat almost
/// all its pixels when a large blur leaves a very narrow core. Return \p full if no tile fits.
FilterTilePlan ChooseLargerFilterTiles(const svg::components::FilterGraph& graph,
                                       const FilterTilePlan& full, Vector2d halo,
                                       uint32_t preferredExtent, uint64_t retainedBufferBytes,
                                       Vector2d pixelScale) {
  FilterTilePlan best = full;
  uint64_t bestPixels = UINT64_MAX;
  uint64_t bestBytes = UINT64_MAX;
  uint64_t bytes = 0;
  for (uint32_t extent = preferredExtent; extent < std::max(full.width, full.height);
       extent += 128) {
    const std::array<gpu::Extent2d, 3> extents{
        {{extent, full.height}, {full.width, extent}, {extent, extent}}};
    for (const auto& size : extents) {
      const auto candidate = FitFilterTiles(full, halo, size);
      if (candidate.tiles > 1 &&
          FilterPlanFits(graph, candidate, retainedBufferBytes, pixelScale, bytes) &&
          (candidate.workPixels() < bestPixels ||
           (candidate.workPixels() == bestPixels && bytes < bestBytes))) {
        bestPixels = candidate.workPixels();
        best = candidate;
        bestBytes = bytes;
      }
    }
  }
  return best;
}

FilterTilePlan ChooseFilterTiles(const svg::components::FilterGraph& graph, FilterTilePlan full,
                                 Vector2d halo, uint32_t preferredExtent, bool adaptive,
                                 uint64_t retainedBufferBytes, bool preferTiles,
                                 Vector2d pixelScale) {
  uint64_t bytes = 0;
  if (adaptive && !preferTiles && TilesOnlyPastUntiledLimits(graph) &&
      FilterPlanFits(graph, full, retainedBufferBytes, pixelScale, bytes)) {
    return full;
  }
  const auto preferred = FitFilterTiles(full, halo, {preferredExtent, preferredExtent});
  if (preferred.tileWidth <= preferredExtent && preferred.tileHeight <= preferredExtent &&
      FilterPlanFits(graph, preferred, retainedBufferBytes, pixelScale, bytes)) {
    return preferred;
  }
  return adaptive ? ChooseLargerFilterTiles(graph, full, halo, preferredExtent, retainedBufferBytes,
                                            pixelScale)
                  : full;
}

bool ValidFilterPlanAxis(uint32_t size, uint32_t tile, uint32_t core) {
  return size > 0 && tile > 0 && core > 0 && tile <= size && core <= tile;
}

bool WellFormedFilterPlan(const FilterTilePlan& plan, uint32_t width, uint32_t height) {
  if (plan.width != width || plan.height != height ||
      !ValidFilterPlanAxis(width, plan.tileWidth, plan.coreWidth) ||
      !ValidFilterPlanAxis(height, plan.tileHeight, plan.coreHeight) ||
      uint64_t{width} * height > svg::components::kMaximumFilterSurfacePixels) {
    return false;
  }
  const uint64_t columns = (uint64_t{width} + plan.coreWidth - 1) / plan.coreWidth;
  const uint64_t rows = (uint64_t{height} + plan.coreHeight - 1) / plan.coreHeight;
  return plan.tiles == columns * rows;
}

bool FilterPlanAxisSupportsHalo(uint32_t size, uint32_t tile, uint32_t core, double halo) {
  return tile == size || uint64_t{core} + 2 * static_cast<uint64_t>(std::ceil(halo)) <= tile;
}

bool AdmittedFilterPlanFitsSource(const svg::components::FilterGraph& graph,
                                  const FilterTilePlan& plan, uint32_t width, uint32_t height,
                                  const Transform2d& transform) {
  if (!WellFormedFilterPlan(plan, width, height)) {
    return false;
  }
  if (plan.tiles == 1) {
    return true;
  }
  if (!CanTileFilter(graph, width, height, transform)) {
    return false;
  }
  const auto halo = ComputeFilterSamplingHalo(graph, transform);
  return halo && FilterPlanAxisSupportsHalo(width, plan.tileWidth, plan.coreWidth, halo->x) &&
         FilterPlanAxisSupportsHalo(height, plan.tileHeight, plan.coreHeight, halo->y);
}

}  // namespace

FilterTilePlan GeodeFilterEngine::executionPlan(const svg::components::FilterGraph& graph,
                                                uint32_t width, uint32_t height,
                                                const Transform2d& deviceFromFilter,
                                                bool preferTiles) const {
  const FilterTilePlan plan{width, height, width, height, width, height, 1};
  if (!CanTileFilter(graph, width, height, deviceFromFilter)) {
    return plan;
  }
  const auto halo = ComputeFilterSamplingHalo(graph, deviceFromFilter);
  const Vector2d pixelScale = svg::FilterDeviceScale(deviceFromFilter);
  return halo ? ChooseFilterTiles(graph, plan, *halo, preferredTileExtent_, adaptiveTiles_,
                                  retainedBufferBytes(), preferTiles, pixelScale)
              : plan;
}

FilterTilePlan GeodeFilterEngine::preferOnePass(const svg::components::FilterGraph& graph,
                                                const FilterTilePlan& plan,
                                                const Transform2d& deviceFromFilter) const {
  if (plan.tiles <= 1 ||
      (plan.tileWidth <= preferredTileExtent_ && plan.tileHeight <= preferredTileExtent_)) {
    return plan;
  }
  const FilterTilePlan onePass{plan.width, plan.height, plan.width, plan.height,
                               plan.width, plan.height, 1};
  const Vector2d pixelScale = svg::FilterDeviceScale(deviceFromFilter);
  uint64_t planBytes = 0;
  uint64_t onePassBytes = 0;
  const bool fits = FilterPlanFits(graph, plan, retainedBufferBytes(), pixelScale, planBytes) &&
                    FilterPlanFits(graph, onePass, retainedBufferBytes(), pixelScale, onePassBytes);
  return fits && onePassBytes <= planBytes ? onePass : plan;
}

void GeodeFilterEngine::setMaximumTileExtentForTesting(uint32_t extent) {
  if (extent == 0) {
    preferredTileExtent_ = 512;
    adaptiveTiles_ = true;
    return;
  }
  UTILS_RELEASE_ASSERT(extent >= 16 && extent <= 512);
  preferredTileExtent_ = extent;
  adaptiveTiles_ = false;
}

void GeodeFilterEngine::setChunkSubmittedHookForTesting(std::function<void(size_t)> hook) {
  chunkSubmittedHookForTesting_ = std::move(hook);
}

bool GeodeFilterEngine::recordPassesForTesting(size_t passCount,
                                               FilterTextureAllocator& textureAllocator,
                                               FrameCommandBufferSink* frameSink) {
  FilterResourceArena arena(device_, textureAllocator, *resourceCache_,
                            chunkSubmittedHookForTesting_, frameSink);
  const FilterTexture texture = arena.createRuntimeTexture(
      gpu::TextureDescriptor{"FilterPassCountTest",
                             {1, 1},
                             gpu::TextureFormat::RGBA8Unorm,
                             gpu::TextureUsage::RenderAttachment | gpu::TextureUsage::Sampled});
  if (!texture) {
    return false;
  }
  for (size_t pass = 0; pass != passCount; ++pass) {
    if (!arena.clearTexture(texture)) {
      arena.markExecutionFailed();
      return false;
    }
  }
  if (!arena.closeCommandBuffer()) {
    arena.markExecutionFailed();
    return false;
  }
  return true;
}

uint64_t GeodeFilterEngine::retainedBufferBytes() const {
  std::lock_guard<std::mutex> lock(resourceCache_->mutex);
  return resourceCache_->retainedBytes +
         (colorTransferTable_.isValid() ? svg::components::kGpuFilterTransferTableBytes : 0);
}

FilterExecutionResult GeodeFilterEngine::execute(
    const svg::components::FilterGraph& graph, const gpu::Texture& sourceGraphic,
    const gpu::TextureDescriptor& sourceGraphicDesc, const Box2d& filterRegion,
    const Transform2d& deviceFromFilter, FilterTextureAllocator& textureAllocator,
    svg::components::FilterExecutionBudget* executionBudget,
    std::optional<FilterTilePlan> admittedPlan, FrameCommandBufferSink* frameSink,
    const gpu::Texture* backdrop, const gpu::TextureDescriptor* backdropDesc,
    const Box2d* outputClipRegion, FilterImageTextureSource* imageTextures,
    FilterAuxiliaryInputs auxiliaryInputs) {
  // Loss is terminal for this runtime. Refuse before the graph can allocate textures or record
  // another chunk, which also bounds backing retained by an earlier uncertain execution.
  if (device_.isDeviceLost()) {
    return {};
  }
  // Borrowed for the call: the caller owns the source graphic and its descriptor, and both
  // outlive the execution.
  const FilterTexture source{&sourceGraphic, &sourceGraphicDesc};
  const auto matchSourceExtent =
      [&](const gpu::Texture* texture,
          const gpu::TextureDescriptor* desc) -> std::optional<FilterTexture> {
    if (texture != nullptr && desc != nullptr && texture->isValid() &&
        desc->size.width == sourceGraphicDesc.size.width &&
        desc->size.height == sourceGraphicDesc.size.height) {
      return FilterTexture{texture, desc};
    }
    return std::nullopt;
  };
  // An auxiliary input that does not share the source's extent cannot be placed in its raster.
  const std::optional<FilterTexture> backdropSource = matchSourceExtent(backdrop, backdropDesc);
  const std::optional<FilterTexture> fillPaintSource =
      matchSourceExtent(auxiliaryInputs.fillPaint, auxiliaryInputs.fillPaintDesc);
  const std::optional<FilterTexture> strokePaintSource =
      matchSourceExtent(auxiliaryInputs.strokePaint, auxiliaryInputs.strokePaintDesc);
  FilterGraphExecution execution(*this, graph, source, filterRegion, deviceFromFilter,
                                 textureAllocator, executionBudget, admittedPlan, frameSink,
                                 backdropSource, fillPaintSource, strokePaintSource,
                                 outputClipRegion, imageTextures);
  const FilterTexture output = execution.run();
  lastExecutionMemory_ = execution.arena.memory();
  lastExecutionMemory_.persistentBuffers = retainedBufferBytes();
  lastExecutionMemory_.tileExecutions = execution.executedTiles;
  lastExecutionMemory_.workUnits = execution.admittedWorkUnits;

  FilterExecutionResult result;
  if (!output) {
    execution.arena.markExecutionFailed();
    return result;
  }
  if (!execution.arena.closeCommandBuffer()) {
    execution.arena.markExecutionFailed();
    return result;
  }
  if (output == source) {
    result.kind = FilterExecutionResult::Kind::SourceGraphic;
    return result;
  }
  // Detaching before the arena unwinds is what hands the caller the output instead of releasing
  // it with the intermediates around it.
  result.texture = execution.arena.detachTexture(output, &result.desc);
  if (result.texture.isValid()) {
    result.kind = FilterExecutionResult::Kind::Output;
  }
  return result;
}

FilterTexture FilterGraphExecution::inputFor(size_t nodeIndex, size_t slot) const {
  const svg::components::FilterNode& node = graph.nodes[nodeIndex];
  if (slot < node.inputs.size()) {
    const uint32_t producer = inputProducers[firstInput[nodeIndex] + slot];
    if (producer != kNoNode) {
      return namedOutputs[producer];
    }
  }
  const StandardInputTextures standard{sourceGraphic,
                                       OptionalTexture(sourceAlpha),
                                       OptionalTexture(backdrop),
                                       OptionalTexture(backdropAlpha),
                                       OptionalTexture(fillPaint),
                                       OptionalTexture(strokePaint)};
  return resolveUnnamedInput(svg::FilterInputOrDefault(node, slot), currentBuffer, standard);
}

FilterTexture FilterGraphExecution::clip(FilterTexture input, const Box2d& region, bool transformed,
                                         bool resolve) {
  if (!(region.width() > 0.0) || !(region.height() > 0.0)) {
    return engine.applySubregionClip(arena, input, Transform2d(), 0.0, 0.0, 0.0, 0.0, resolve);
  }
  if (transformed) {
    return engine.applySubregionClip(arena, input, coordinates.filterFromDevice, region.topLeft.x,
                                     region.topLeft.y, region.bottomRight.x, region.bottomRight.y,
                                     resolve);
  }
  const Box2d pixelAABB = coordinates.deviceFromFilter.transformBox(region);
  if (!(pixelAABB.width() > 0.0) || !(pixelAABB.height() > 0.0)) {
    return engine.applySubregionClip(arena, input, Transform2d(), 0.0, 0.0, 0.0, 0.0, resolve);
  }
  return engine.applySubregionClip(arena, input, Transform2d(),
                                   std::floor(pixelAABB.topLeft.x) - tileOrigin.x,
                                   std::floor(pixelAABB.topLeft.y) - tileOrigin.y,
                                   std::ceil(pixelAABB.bottomRight.x) - tileOrigin.x,
                                   std::ceil(pixelAABB.bottomRight.y) - tileOrigin.y, resolve);
}

FilterTexture FilterGraphExecution::clipOutputToFilterRegion(FilterTexture output) {
  if (!(outputRegion.width() > 0.0) || !(outputRegion.height() > 0.0)) {
    return engine.applySubregionClip(arena, output, Transform2d(), 0.0, 0.0, 0.0, 0.0,
                                     /*resolve=*/true);
  }
  if (!axisAligned) {
    return clip(output, outputRegion, /*transformed=*/true, /*resolve=*/true);
  }
  // Whole-pixel bounds make the shader's pixel-center test keep exactly the centered pixels.
  const Box2d pixelAABB = coordinates.deviceFromFilter.transformBox(outputRegion);
  return engine.applySubregionClip(
      arena, output, Transform2d(),
      svg::FirstPixelCenterAtOrBeyond(pixelAABB.topLeft.x) - tileOrigin.x,
      svg::FirstPixelCenterAtOrBeyond(pixelAABB.topLeft.y) - tileOrigin.y,
      svg::FirstPixelCenterAtOrBeyond(pixelAABB.bottomRight.x) - tileOrigin.x,
      svg::FirstPixelCenterAtOrBeyond(pixelAABB.bottomRight.y) - tileOrigin.y, /*resolve=*/true);
}

void FilterGraphExecution::indexNamedResults() {
  // A named input reads the latest earlier node with that result name. Admission bounds the graph
  // to kMaximumFilterGraphNodes nodes, so the backward search costs at most that many name
  // comparisons per input, once per execution. Only a graph with more inputs than the inline
  // capacity of inputProducers moves that table to the heap.
  const size_t nodeCount = graph.nodes.size();
  inputProducers.clear();
  firstInput.clear();
  lastReader.clear();
  lastReader.resize(nodeCount);
  for (uint32_t& reader : lastReader) {
    reader = kNoNode;
  }
  for (size_t reader = 0; reader < nodeCount; ++reader) {
    firstInput.push_back(static_cast<uint32_t>(inputProducers.size()));
    for (const svg::components::FilterInput& input : graph.nodes[reader].inputs) {
      uint32_t producer = kNoNode;
      if (const auto* named = std::get_if<svg::components::FilterInput::Named>(&input.value)) {
        for (size_t candidate = reader; candidate-- > 0;) {
          if (graph.nodes[candidate].result == named->name) {
            producer = static_cast<uint32_t>(candidate);
            lastReader[candidate] = static_cast<uint32_t>(reader);
            break;
          }
        }
      }
      inputProducers.push_back(producer);
    }
  }
  firstInput.push_back(static_cast<uint32_t>(inputProducers.size()));
  namedOutputs.clear();
  namedOutputs.resize(nodeCount);
}

void FilterGraphExecution::retainLiveValues(size_t nodeIndex) {
  for (size_t producer = 0; producer < namedOutputs.size(); ++producer) {
    if (lastReader[producer] == kNoNode || lastReader[producer] <= nodeIndex) {
      namedOutputs[producer] = {};
    }
  }
  SmallVector<FilterTexture, 8> live{sourceGraphic, currentBuffer};
  if (sourceAlpha) {
    live.push_back(*sourceAlpha);
  }
  for (const auto* value : {&backdropSource, &backdrop, &backdropAlpha, &fillPaintSource,
                            &strokePaintSource, &fillPaint, &strokePaint}) {
    if (*value) {
      live.push_back(**value);
    }
  }
  for (const FilterTexture& texture : namedOutputs) {
    if (texture) {
      live.push_back(texture);
    }
  }
  arena.retainValues(std::span<const FilterTexture>(live.data(), live.size()));
}

void FilterGraphExecution::record(const svg::components::FilterNode& node, const Box2d& subregion,
                                  FilterTexture output, size_t nodeIndex) {
  coordinates.recordSubregion(node, subregion);
  if (lastReader[nodeIndex] != kNoNode) {
    namedOutputs[nodeIndex] = output;
  }
  currentBuffer = output;
  retainLiveValues(nodeIndex);
}

FilterTexture FilterGraphExecution::run() {
  using namespace svg::components;
  FilterTilePlan plan =
      admittedPlan ? *admittedPlan
                   : engine.executionPlan(graph, sourceGraphic.width(), sourceGraphic.height(),
                                          coordinates.deviceFromFilter);
  if (admittedPlan &&
      !AdmittedFilterPlanFitsSource(graph, plan, sourceGraphic.width(), sourceGraphic.height(),
                                    coordinates.deviceFromFilter)) {
    return {};
  }
  if (plan.tiles > 1 && !gpu::HasAllFlags(sourceGraphic.usage(), gpu::TextureUsage::CopySrc)) {
    if (admittedPlan) {
      return {};
    }
    plan = {plan.width, plan.height, plan.width, plan.height, plan.width, plan.height, 1};
  }
  FilterExecutionBudget localBudget;
  FilterExecutionBudget& budget = executionBudget ? *executionBudget : localBudget;
  const uint64_t workBefore = budget.workUnits();
  auto reservation = budget.reserve(
      graph, plan.workPixels(), FilterMemoryModel::GpuAllNodes, plan.additionalTextureBytes(),
      engine.retainedBufferBytes(), plan.pixels(), plan.tiles, /*gpuSurfaces=*/0,
      svg::FilterDeviceScale(coordinates.deviceFromFilter),
      Vector2i(static_cast<int>(plan.tileWidth), static_cast<int>(plan.tileHeight)));
  if (!reservation) {
    return admittedPlan ? FilterTexture{} : sourceGraphic;
  }
  admittedWorkUnits = budget.workUnits() - workBefore;
  rasterExtent = {plan.width, plan.height};
  indexNamedResults();
  const FilterTexture result = plan.tiles > 1 ? runTiled(plan) : runNodes();
  budget.release(*reservation);
  return result;
}

FilterTexture FilterGraphExecution::runTiled(const FilterTilePlan& plan) {
  const FilterTexture fullSource = sourceGraphic;
  const FilterTexture output = arena.createRuntimeTexture(
      {"FilterTiledOutput",
       {plan.width, plan.height},
       gpu::TextureFormat::RGBA8Unorm,
       gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc | gpu::TextureUsage::CopyDst});
  if (!output) {
    return {};
  }
  // Backdrop and paint inputs are tiled alongside the source graphic.
  const std::optional<FilterTexture> fullBackdrop = backdropSource;
  const std::optional<FilterTexture> fullFillPaint = fillPaintSource;
  const std::optional<FilterTexture> fullStrokePaint = strokePaintSource;
  FilterTexture tileInput;
  std::optional<FilterTexture> tileBackdrop;
  std::optional<FilterTexture> tileFillPaint;
  std::optional<FilterTexture> tileStrokePaint;
  if (!createTileBuffers(plan, fullSource, fullBackdrop, fullFillPaint, fullStrokePaint, tileInput,
                         tileBackdrop, tileFillPaint, tileStrokePaint)) {
    return {};
  }
  const uint32_t haloX = (plan.tileWidth - plan.coreWidth) / 2;
  const uint32_t haloY = (plan.tileHeight - plan.coreHeight) / 2;
  for (uint32_t y = 0; y < plan.height; y += plan.coreHeight) {
    for (uint32_t x = 0; x < plan.width; x += plan.coreWidth) {
      const uint32_t originX = std::min(x > haloX ? x - haloX : 0, plan.width - plan.tileWidth);
      const uint32_t originY = std::min(y > haloY ? y - haloY : 0, plan.height - plan.tileHeight);
      if (!loadTile(plan, {originX, originY}, {fullSource, tileInput}, {fullBackdrop, tileBackdrop},
                    {fullFillPaint, tileFillPaint}, {fullStrokePaint, tileStrokePaint})) {
        return {};
      }
      arena.resetLogicalValues();
      sourceGraphic = currentBuffer = tileInput;
      sourceAlpha.reset();
      backdropSource = tileBackdrop;
      fillPaintSource = tileFillPaint;
      strokePaintSource = tileStrokePaint;
      for (FilterTexture& texture : namedOutputs) {
        texture = {};
      }
      coordinates.resetSubregionHistory(coordinates.filterRegion);
      tileOrigin = Vector2d(originX, originY);
      const FilterTexture result = runNodes();
      if (!result || !arena.copyTexture(result, output,
                                        {std::min(plan.coreWidth, plan.width - x),
                                         std::min(plan.coreHeight, plan.height - y)},
                                        {x - originX, y - originY}, {x, y})) {
        return {};
      }
    }
  }
  return output;
}

bool FilterGraphExecution::createOptionalTileBuffer(const FilterTilePlan& plan, const char* label,
                                                    const std::optional<FilterTexture>& full,
                                                    std::optional<FilterTexture>& tile) {
  if (!full) {
    return true;
  }
  tile = arena.createRuntimeTexture({label,
                                     {plan.tileWidth, plan.tileHeight},
                                     full->format(),
                                     gpu::TextureUsage::Sampled | gpu::TextureUsage::CopyDst});
  return static_cast<bool>(*tile);
}

/// Creates the tile buffers a tiled execution copies the source, backdrop, and paint inputs into.
/// A copy requires one format on both sides, so each buffer takes its full texture's format: an
/// embedder surface can be BGRA.
bool FilterGraphExecution::createTileBuffers(const FilterTilePlan& plan, FilterTexture fullSource,
                                             const std::optional<FilterTexture>& fullBackdrop,
                                             const std::optional<FilterTexture>& fullFillPaint,
                                             const std::optional<FilterTexture>& fullStrokePaint,
                                             FilterTexture& tileInput,
                                             std::optional<FilterTexture>& tileBackdrop,
                                             std::optional<FilterTexture>& tileFillPaint,
                                             std::optional<FilterTexture>& tileStrokePaint) {
  tileInput = arena.createRuntimeTexture({"FilterTileInput",
                                          {plan.tileWidth, plan.tileHeight},
                                          fullSource.format(),
                                          gpu::TextureUsage::Sampled | gpu::TextureUsage::CopyDst});
  return tileInput &&
         createOptionalTileBuffer(plan, "FilterTileBackdrop", fullBackdrop, tileBackdrop) &&
         createOptionalTileBuffer(plan, "FilterTileFillPaint", fullFillPaint, tileFillPaint) &&
         createOptionalTileBuffer(plan, "FilterTileStrokePaint", fullStrokePaint, tileStrokePaint);
}

/// Copies one tile of the source, backdrop, and paint inputs from \p origin into the tile buffers.
bool FilterGraphExecution::loadTile(const FilterTilePlan& plan, gpu::Origin2d origin,
                                    TileCopy source, OptionalTileCopy backdropCopy,
                                    OptionalTileCopy fillPaintCopy,
                                    OptionalTileCopy strokePaintCopy) {
  const gpu::Extent2d extent{plan.tileWidth, plan.tileHeight};
  if (!arena.copyTexture(source.full, source.tile, extent, origin, {})) {
    return false;
  }
  for (const OptionalTileCopy& copy : {backdropCopy, fillPaintCopy, strokePaintCopy}) {
    if (copy.full && !arena.copyTexture(*copy.full, *copy.tile, extent, origin, {})) {
      return false;
    }
  }
  return true;
}

bool FilterGraphExecution::preparePaintInput(svg::components::FilterStandardInput input,
                                             const std::optional<FilterTexture>& source,
                                             std::optional<FilterTexture>& prepared,
                                             const char* fallbackLabel) {
  prepared.reset();
  if (!graphUsesStandardInput(graph, input)) {
    return true;
  }
  prepared = source ? clip(*source, coordinates.filterRegion, !axisAligned)
                    : createTransparentIntermediateTexture(arena, sourceGraphic.width(),
                                                           sourceGraphic.height(), fallbackLabel);
  return static_cast<bool>(*prepared);
}

bool FilterGraphExecution::preparePaintInputs() {
  using svg::components::FilterStandardInput;
  return preparePaintInput(FilterStandardInput::FillPaint, fillPaintSource, fillPaint,
                           "FilterTransparentFillPaint") &&
         preparePaintInput(FilterStandardInput::StrokePaint, strokePaintSource, strokePaint,
                           "FilterTransparentStrokePaint");
}

/// Clips the current tile's backdrop to the filter region and derives its alpha, when the graph
/// reads them. Without a supplied backdrop both inputs are transparent black.
bool FilterGraphExecution::prepareBackdrop() {
  using namespace svg::components;
  backdrop.reset();
  backdropAlpha.reset();
  const bool readsAlpha = graphUsesStandardInput(graph, FilterStandardInput::BackgroundAlpha);
  if (!readsAlpha && !graphUsesStandardInput(graph, FilterStandardInput::BackgroundImage)) {
    return true;
  }
  backdrop = backdropSource ? clip(*backdropSource, coordinates.filterRegion, !axisAligned)
                            : createTransparentIntermediateTexture(arena, sourceGraphic.width(),
                                                                   sourceGraphic.height(),
                                                                   "FilterTransparentBackdrop");
  if (!*backdrop) {
    return false;
  }
  if (readsAlpha) {
    backdropAlpha = engine.applySourceAlpha(arena, *backdrop);
    return static_cast<bool>(*backdropAlpha);
  }
  return true;
}

bool FilterGraphExecution::prepareStandardInputs() {
  using svg::components::FilterStandardInput;
  if (graphUsesStandardInput(graph, FilterStandardInput::SourceAlpha)) {
    sourceAlpha = engine.applySourceAlpha(arena, sourceGraphic);
    if (!*sourceAlpha) {
      return false;
    }
  }
  return prepareBackdrop() && preparePaintInputs();
}

FilterTexture FilterGraphExecution::runNodes() {
  using namespace svg::components;
  ++executedTiles;
  if (!prepareStandardInputs()) {
    return {};
  }
  for (size_t index = 0; index < graph.nodes.size(); ++index) {
    const FilterNode& node = graph.nodes[index];
    FilterNodeExecution primitive(*this, index);
    primitive.finalResolve = index + 1 == graph.nodes.size() &&
                             std::holds_alternative<fp::DropShadow>(node.primitive) &&
                             axisAligned && primitive.subregion == coordinates.filterRegion;
    const FilterTexture output = primitive.run();
    if (!output) {
      return {};
    }
    record(node, primitive.subregion, output, index);
    if (primitive.finalResolve) {
      return clipOutputToFilterRegion(currentBuffer);
    }
  }
  const FilterTexture srgb =
      engine.applyColorSpaceConversion(arena, currentBuffer, /*srgbToLinear=*/false);
  return srgb ? clipOutputToFilterRegion(srgb) : FilterTexture();
}

FilterTexture FilterNodeExecution::run() {
  if (!input) {
    return {};
  }
  FilterTexture output =
      std::visit([this](const auto& primitive) { return apply(primitive); }, node.primitive);
  if (!output) {
    return {};
  }
  if (!clipMergedIntoBlur && !finalResolve) {
    const bool explicitSubregion =
        node.hasExplicitRegion() || regionSample.animatedRegion.has_value();
    output = execution.clip(output, subregion, explicitSubregion && !execution.axisAligned);
  }
  if (output) {
    arena.markLinearRgb(output, outputLinear);
  }
  return output;
}

FilterTexture FilterNodeExecution::toNodeSpace(FilterTexture texture) {
  return engine.applyColorSpaceConversion(arena, texture, linearRgb);
}

bool FilterNodeExecution::convertBinaryInputs(FilterTexture& second) {
  second = execution.inputFor(nodeIndex, 1);
  input = toNodeSpace(input);
  if (!input) {
    return false;
  }
  second = toNodeSpace(second);
  return static_cast<bool>(second);
}

std::optional<Box2d> FilterNodeExecution::blurClip(double sx, double sy) const {
  if (!execution.axisAligned || (sx <= 0.0 && sy <= 0.0) || !(subregion.width() > 0.0) ||
      !(subregion.height() > 0.0)) {
    return std::nullopt;
  }
  const Box2d pixels = coordinates.deviceFromFilter.transformBox(subregion);
  const Box2d rounded(Vector2d(std::floor(pixels.topLeft.x) - execution.tileOrigin.x,
                               std::floor(pixels.topLeft.y) - execution.tileOrigin.y),
                      Vector2d(std::ceil(pixels.bottomRight.x) - execution.tileOrigin.x,
                               std::ceil(pixels.bottomRight.y) - execution.tileOrigin.y));
  const std::array<double, 4> corners{rounded.topLeft.x, rounded.topLeft.y, rounded.bottomRight.x,
                                      rounded.bottomRight.y};
  // The folded clip uses i32 uniforms; extreme and NaN corners retain the separate float clip.
  if (!std::all_of(corners.begin(), corners.end(), [](double value) {
        return value >= double{std::numeric_limits<int32_t>::min()} &&
               value <= double{std::numeric_limits<int32_t>::max()};
      })) {
    return std::nullopt;
  }
  return rounded;
}

FilterTexture FilterNodeExecution::apply(const fp::GaussianBlur& primitive) {
  const double sx =
      primitive.stdDeviationX >= 0
          ? svg::BoundedPositiveFilterPixels(coordinates.toPixelX(primitive.stdDeviationX))
          : 0.0;
  const double sy =
      primitive.stdDeviationY >= 0
          ? svg::BoundedPositiveFilterPixels(coordinates.toPixelY(primitive.stdDeviationY))
          : 0.0;
  const std::optional<Box2d> clip = blurClip(sx, sy);
  clipMergedIntoBlur = clip.has_value();
  return engine.applyGaussianBlur(
      arena, toNodeSpace(input), sx, sy, toShaderEdgeMode(primitive.edgeMode),
      svg::components::CanUseGpuBlurRunningSums(execution.graph, node), clip ? &*clip : nullptr);
}

FilterTexture FilterNodeExecution::apply(const fp::Offset& primitive) {
  const Vector2d offset = coordinates.toPixelOffset(primitive.dx, primitive.dy);
  fp::Offset scaled = primitive;
  scaled.dx = svg::BoundedFilterOffsetPixels(offset.x);
  scaled.dy = svg::BoundedFilterOffsetPixels(offset.y);
  // A whole-pixel shift only moves pixels, so it keeps its input's space. A fractional shift
  // blends neighboring colors, which happens in this primitive's color-interpolation-filters
  // space.
  if (scaled.dx == std::floor(scaled.dx) && scaled.dy == std::floor(scaled.dy)) {
    outputLinear = arena.isLinearRgb(input);
    return engine.applyOffset(arena, input, scaled);
  }
  return engine.applyOffset(arena, toNodeSpace(input), scaled);
}

FilterTexture FilterNodeExecution::apply(const fp::ColorMatrix& primitive) {
  if (isIdentityColorMatrix(buildColorMatrix(primitive))) {
    outputLinear = arena.isLinearRgb(input);
    return input;
  }
  return engine.applyColorMatrix(arena, toNodeSpace(input), primitive);
}

FilterTexture FilterNodeExecution::apply(const fp::Flood& primitive) {
  outputLinear = false;
  return engine.applyFlood(arena, input.width(), input.height(), primitive);
}

FilterTexture FilterNodeExecution::apply(const fp::Merge&) {
  // feMerge reads every child, so each resolves like any other primitive input. The graph bounds
  // the child count before execution.
  SmallVector<FilterTexture, 8> inputs;
  for (size_t index = 0; index < node.inputs.size(); ++index) {
    inputs.push_back(execution.inputFor(nodeIndex, index));
  }
  return engine.applyMerge(arena, std::span<const FilterTexture>(inputs.data(), inputs.size()),
                           execution.currentBuffer.width(), execution.currentBuffer.height(),
                           linearRgb);
}

FilterTexture FilterNodeExecution::apply(const fp::Composite& primitive) {
  FilterTexture second;
  return convertBinaryInputs(second) ? engine.applyComposite(arena, input, second, primitive)
                                     : FilterTexture();
}

FilterTexture FilterNodeExecution::apply(const fp::Blend& primitive) {
  FilterTexture second;
  return convertBinaryInputs(second) ? engine.applyBlend(arena, input, second, primitive)
                                     : FilterTexture();
}

FilterTexture FilterNodeExecution::apply(const fp::Morphology& primitive) {
  // Test signed SVG radii before toPixelX/Y turn them into magnitudes.
  if (primitive.radiusX < 0 || primitive.radiusY < 0 ||
      (primitive.radiusX == 0 && primitive.radiusY == 0)) {
    outputLinear = arena.isLinearRgb(input);
    return input;
  }
  const int rx = boundedRoundedInt32(coordinates.toPixelX(primitive.radiusX), 0,
                                     svg::components::kMaximumFilterPixelRadius);
  const int ry = boundedRoundedInt32(coordinates.toPixelY(primitive.radiusY), 0,
                                     svg::components::kMaximumFilterPixelRadius);
  return engine.applyMorphology(arena, toNodeSpace(input), primitive, rx, ry);
}

FilterTexture FilterNodeExecution::apply(const fp::ComponentTransfer& primitive) {
  return engine.applyComponentTransfer(arena, toNodeSpace(input), primitive);
}

FilterTexture FilterNodeExecution::apply(const fp::ConvolveMatrix& primitive) {
  std::optional<Box2d> wrapRegion;
  if (primitive.edgeMode == fp::ConvolveMatrix::EdgeMode::Wrap) {
    const Box2d inputRegion = coordinates.resolveInputSubregion(svg::FilterInputOrDefault(node, 0));
    const auto bounded = svg::IntersectFilterBoxes(inputRegion, coordinates.filterRegion);
    wrapRegion = bounded
                     ? coordinates.deviceFromFilter.transformBox(*bounded) - execution.tileOrigin
                     : Box2d::CreateEmpty(Vector2d::Zero());
  }
  Vector2d kernelStep(1.0, 1.0);
  if (primitive.kernelUnitLength.has_value() && primitive.kernelUnitLength->x > 0.0 &&
      primitive.kernelUnitLength->y > 0.0) {
    const double stepX = coordinates.toPixelX(primitive.kernelUnitLength->x);
    const double stepY = coordinates.toPixelY(primitive.kernelUnitLength->y);
    if (std::isfinite(stepX) && stepX > 0.0 && std::isfinite(stepY) && stepY > 0.0) {
      const double maxStep = static_cast<double>(svg::components::kMaximumFilterPixelOffset);
      kernelStep = Vector2d(std::min(stepX, maxStep), std::min(stepY, maxStep));
    }
  }
  return engine.applyConvolveMatrix(arena, toNodeSpace(input), primitive, wrapRegion, kernelStep);
}

FilterTexture FilterNodeExecution::apply(const fp::Turbulence& primitive) {
  const Box2d stitchTileRect =
      (subregion.width() > 0.0 && subregion.height() > 0.0)
          ? subregion
          : Box2d::FromXYWH(0.0, 0.0, static_cast<double>(execution.rasterExtent.width),
                            static_cast<double>(execution.rasterExtent.height));
  return engine.applyTurbulence(arena, input.width(), input.height(), primitive,
                                coordinates.deviceFromFilter, execution.tileOrigin, stitchTileRect);
}

FilterTexture FilterNodeExecution::apply(const fp::DisplacementMap& primitive) {
  const svg::DisplacementScaleMatrix matrix = svg::DisplacementScaleInPixels(
      primitive.scale, Vector2d(coordinates.boundingBoxWidth, coordinates.boundingBoxHeight),
      coordinates.isObjectBoundingBox, coordinates.deviceFromFilter);
  FilterTexture second;
  return convertBinaryInputs(second) ? engine.applyDisplacementMap(arena, input, second, primitive,
                                                                   matrix, execution.tileOrigin)
                                     : FilterTexture();
}

FilterTexture FilterNodeExecution::apply(const fp::DiffuseLighting& primitive) {
  const Box2d bounds = coordinates.resolveInputSubregion(svg::FilterInputOrDefault(node, 0));
  return engine.applyDiffuseLighting(arena, input, primitive, execution.graph,
                                     coordinates.deviceFromFilter, bounds, linearRgb,
                                     execution.tileOrigin);
}

FilterTexture FilterNodeExecution::apply(const fp::SpecularLighting& primitive) {
  const Box2d bounds = coordinates.resolveInputSubregion(svg::FilterInputOrDefault(node, 0));
  return engine.applySpecularLighting(arena, input, primitive, execution.graph,
                                      coordinates.deviceFromFilter, bounds, linearRgb,
                                      execution.tileOrigin);
}

FilterTexture FilterNodeExecution::apply(const fp::DropShadow& primitive) {
  const double sx =
      primitive.stdDeviationX >= 0
          ? svg::BoundedPositiveFilterPixels(coordinates.toPixelX(primitive.stdDeviationX))
          : 0.0;
  const double sy =
      primitive.stdDeviationY >= 0
          ? svg::BoundedPositiveFilterPixels(coordinates.toPixelY(primitive.stdDeviationY))
          : 0.0;
  const Vector2d offset = coordinates.toPixelOffset(primitive.dx, primitive.dy);
  return engine.applyDropShadow(arena, toNodeSpace(input), primitive, sx, sy,
                                svg::BoundedFilterOffsetPixels(offset.x),
                                svg::BoundedFilterOffsetPixels(offset.y),
                                svg::components::CanUseGpuBlurRunningSums(execution.graph, node));
}

FilterTexture FilterNodeExecution::apply(const fp::Image& primitive) {
  if (regionSample.animatedRegion) {
    outputLinear = false;
    return engine.applyImage(arena, primitive, input.width(), input.height(), execution.graph, node,
                             coordinates.deviceFromFilter, *regionSample.animatedRegion,
                             execution.imageTextures);
  }
  const bool isOBB = coordinates.isObjectBoundingBox;
  const double bboxW = coordinates.boundingBoxWidth;
  const double bboxH = coordinates.boundingBoxHeight;
  const double x = node.x ? coordinates.resolvePrimitivePosition(
                                *node.x, Lengthd::Extent::X, isOBB ? coordinates.boundingBoxX : 0.0,
                                bboxW, node.fontMetrics)
                          : coordinates.filterRegion.topLeft.x;
  const double y = node.y ? coordinates.resolvePrimitivePosition(
                                *node.y, Lengthd::Extent::Y, isOBB ? coordinates.boundingBoxY : 0.0,
                                bboxH, node.fontMetrics)
                          : coordinates.filterRegion.topLeft.y;
  const double width = node.width ? coordinates.resolvePrimitiveSize(
                                        *node.width, Lengthd::Extent::X, bboxW, node.fontMetrics)
                                  : coordinates.filterRegion.width();
  const double height = node.height ? coordinates.resolvePrimitiveSize(
                                          *node.height, Lengthd::Extent::Y, bboxH, node.fontMetrics)
                                    : coordinates.filterRegion.height();
  outputLinear = false;
  return engine.applyImage(arena, primitive, input.width(), input.height(), execution.graph, node,
                           coordinates.deviceFromFilter, Box2d::FromXYWH(x, y, width, height),
                           execution.imageTextures);
}

FilterTexture FilterNodeExecution::apply(const fp::Tile&) {
  const Box2d source = coordinates.resolveInputSubregion(svg::FilterInputOrDefault(node, 0));
  // transformBox normalizes inverted rectangles, so reject empty user-space bounds first.
  if (source.width() <= 0.0 || source.height() <= 0.0) {
    outputLinear = arena.isLinearRgb(input);
    return engine.applyTile(arena, input, 0, 0, 0, 0);
  }
  const Transform2d& deviceFromFilter = coordinates.deviceFromFilter;
  if (!NearZero(deviceFromFilter.data[1], 1e-6) || !NearZero(deviceFromFilter.data[2], 1e-6)) {
    // Transformed feTile performs bilinear blending, so evaluate in the node's
    // color-interpolation-filters space (matching fractional feOffset and the CPU backend).
    outputLinear = linearRgb;
    return engine.applyTransformedTile(arena, toNodeSpace(input), deviceFromFilter, source);
  }
  outputLinear = arena.isLinearRgb(input);
  // The tile is the block of whole pixels the input's subregion touches, so it repeats exactly the
  // pixels that subregion kept.
  const Box2d pixels = deviceFromFilter.transformBox(source);
  constexpr int32_t kMaximumExtent = svg::components::kMaximumFilterPixelOffset;
  const int32_t left = boundedFloorInt32(pixels.topLeft.x, -kMaximumExtent, kMaximumExtent);
  const int32_t top = boundedFloorInt32(pixels.topLeft.y, -kMaximumExtent, kMaximumExtent);
  const int32_t right = boundedCeilInt32(pixels.bottomRight.x, left, left + kMaximumExtent);
  const int32_t bottom = boundedCeilInt32(pixels.bottomRight.y, top, top + kMaximumExtent);
  return engine.applyTile(arena, input, left, top, right - left, bottom - top);
}

namespace {

static_assert(gpu::shader::programs::kGaussianBlurRunningSumMinimumWindow ==
              svg::components::kMinimumGpuRunningSumBoxWindow);

struct BlurDispatch {
  uint32_t axis = 0;
  float deviation = 0;
  std::optional<BoxPass> box;
  /// Nonzero for one pass that evaluates all three box passes of this window at once.
  int32_t cascadeWindow = 0;
};

struct BlurDispatchPlan {
  std::array<BlurDispatch, 6> passes{};
  size_t count = 0;
};

/// With transparent edges, every box pass after the first reads what the earlier passes spread
/// past the texture edge, so the three passes run as one cascade kernel that samples the input
/// directly. Other edge modes resolve the edge on each pass's input.
BlurDispatchPlan CreateBlurDispatchPlan(double stdDeviationX, double stdDeviationY,
                                        uint32_t edgeMode) {
  BlurDispatchPlan result;
  const std::array<double, 2> deviations{stdDeviationX, stdDeviationY};
  for (uint32_t axis = 0; axis < deviations.size(); ++axis) {
    const double deviation = deviations[axis];
    if (!(deviation > 0.0)) {
      continue;
    }
    const BoxBlurPlan boxes = deviation >= 2.0 ? computeBoxPasses(deviation) : BoxBlurPlan{};
    if (boxes.numPasses == 0) {
      result.passes[result.count++] =
          BlurDispatch{axis, static_cast<float>(deviation), std::nullopt};
    } else if (edgeMode == gpu::shader::programs::kGaussianBlurEdgeTransparent) {
      const BoxPass& first = boxes.passes[0];
      result.passes[result.count++] =
          BlurDispatch{axis, 0, std::nullopt, first.left + first.right + 1};
    } else {
      for (int i = 0; i < boxes.numPasses; ++i) {
        result.passes[result.count++] = BlurDispatch{axis, 0, boxes.passes[i]};
      }
    }
  }
  return result;
}

/// Return the validated width before choosing the pixel or running-sum dispatch.
std::optional<uint32_t> BoxBlurWindow(uint32_t kernelType, int32_t left, int32_t right) {
  using namespace gpu::shader::programs;
  if (kernelType == kGaussianBlurKernelBoxCascade) {
    if (left < 2 || left > static_cast<int32_t>(kGaussianBlurMaximumBoxWindow)) {
      return std::nullopt;
    }
    return static_cast<uint32_t>(left);
  }
  if (kernelType != kGaussianBlurKernelBox || left < 0 || right < 0) {
    return std::nullopt;
  }
  const uint64_t window = uint64_t{static_cast<uint32_t>(left)} + static_cast<uint32_t>(right) + 1;
  if (window > kGaussianBlurMaximumBoxWindow) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(window);
}

}  // namespace

FilterTexture GeodeFilterEngine::applyGaussianBlur(FilterResourceArena& arena, FilterTexture input,
                                                   double stdDeviationX, double stdDeviationY,
                                                   uint32_t edgeMode, bool allowRunningSum,
                                                   const Box2d* outputClip) {
  if (!input) {
    return {};
  }

  const uint32_t width = input.width();
  const uint32_t height = input.height();
  const BlurDispatchPlan plan = CreateBlurDispatchPlan(stdDeviationX, stdDeviationY, edgeMode);
  std::array<FilterTexture, 2> scratch{};
  FilterTexture current = input;
  for (size_t i = 0; i < plan.count; ++i) {
    FilterTexture& output = scratch[i % scratch.size()];
    if (!output) {
      output = createIntermediateTexture(arena, width, height, "GaussianBlurScratch");
    }
    const BlurDispatch& pass = plan.passes[i];
    const Box2d* clip = i + 1 == plan.count ? outputClip : nullptr;
    if (pass.cascadeWindow != 0) {
      current = runBoxBlurPass(
          arena, current, output, width, height, pass.cascadeWindow, 0, pass.axis, edgeMode, clip,
          gpu::shader::programs::kGaussianBlurKernelBoxCascade, allowRunningSum);
    } else if (pass.box) {
      current = runBoxBlurPass(arena, current, output, width, height, pass.box->left,
                               pass.box->right, pass.axis, edgeMode, clip,
                               gpu::shader::programs::kGaussianBlurKernelBox, allowRunningSum);
    } else {
      current = runBlurPass(arena, current, output, width, height, pass.deviation, pass.axis,
                            edgeMode, clip);
    }
    if (!current) {
      return {};
    }
  }
  return current;
}

FilterTexture GeodeFilterEngine::runBlurPass(FilterResourceArena& arena, FilterTexture input,
                                             FilterTexture output, uint32_t width, uint32_t height,
                                             float stdDeviation, uint32_t axis, uint32_t edgeMode,
                                             const Box2d* clip) {
  if (!input || !output) {
    return {};
  }

  gpu::shader::programs::GaussianBlurParams params{};
  params.stdDeviation = stdDeviation;
  params.axis = axis;
  params.edgeMode = edgeMode;
  params.kernelType = gpu::shader::programs::kGaussianBlurKernelGaussian;
  params.boxLeft = 0;
  params.boxRight = 0;
  if (clip != nullptr) {
    // Corners arrive pre-rounded (floor/ceil), so the integer casts are exact.
    params.clipMin = {static_cast<int32_t>(clip->topLeft.x), static_cast<int32_t>(clip->topLeft.y)};
    params.clipMax = {static_cast<int32_t>(clip->bottomRight.x),
                      static_cast<int32_t>(clip->bottomRight.y)};
    params.clipActive = 1;
  }
  params.pad = 0;

  if (!dispatchRuntimeInputOutputParameters(arena, blurProgram_, input, output,
                                            UniformBytes(params), "GaussianBlurPass")) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::runBoxBlurPass(FilterResourceArena& arena, FilterTexture input,
                                                FilterTexture output, uint32_t width,
                                                uint32_t height, int32_t boxLeft, int32_t boxRight,
                                                uint32_t axis, uint32_t edgeMode, const Box2d* clip,
                                                uint32_t kernelType, bool allowRunningSum) {
  if (!input || !output) {
    return {};
  }

  gpu::shader::programs::GaussianBlurParams params{};
  params.stdDeviation = 0.0f;
  params.axis = axis;
  params.edgeMode = edgeMode;
  params.kernelType = kernelType;
  params.boxLeft = boxLeft;
  params.boxRight = boxRight;
  if (clip != nullptr) {
    params.clipMin = {static_cast<int32_t>(clip->topLeft.x), static_cast<int32_t>(clip->topLeft.y)};
    params.clipMax = {static_cast<int32_t>(clip->bottomRight.x),
                      static_cast<int32_t>(clip->bottomRight.y)};
    params.clipActive = 1;
  }
  params.pad = 0;

  const auto window = BoxBlurWindow(kernelType, boxLeft, boxRight);
  if (!window) {
    return {};
  }
  const bool useLineProgram =
      allowRunningSum && *window >= gpu::shader::programs::kGaussianBlurRunningSumMinimumWindow;
  const gpu::Extent2d lineExtent = axis == 0 ? gpu::Extent2d{1, height} : gpu::Extent2d{width, 1};
  const RuntimeComputeProgram& program = useLineProgram ? blurLineProgram_ : blurProgram_;
  const std::optional<gpu::Extent2d> dispatchExtent =
      useLineProgram ? std::optional(lineExtent) : std::nullopt;
  if (!dispatchRuntimeInputOutputParameters(arena, program, input, output, UniformBytes(params),
                                            useLineProgram ? "BoxBlurLinePass" : "BoxBlurPass",
                                            nullptr, dispatchExtent)) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applyOffset(
    FilterResourceArena& arena, FilterTexture input,
    const svg::components::filter_primitive::Offset& primitive) {
  if (!input) {
    return {};
  }

  // Zero offset → passthrough.
  if (primitive.dx == 0.0 && primitive.dy == 0.0) {
    return input;
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterOffsetOutput", gpu::Extent2d{input.width(), input.height()},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  const OffsetParams params = gpu::shader::programs::MakeOffsetParams(primitive.dx, primitive.dy);

  if (!dispatchRuntimeInputOutputParameters(arena, offsetProgram_, input, output,
                                            UniformBytes(params), "FilterOffsetPass")) {
    return {};
  }

  return output;
}

FilterTexture GeodeFilterEngine::applyColorMatrix(
    FilterResourceArena& arena, FilterTexture input,
    const svg::components::filter_primitive::ColorMatrix& primitive) {
  if (!input) {
    return {};
  }

  FilterColorMatrixParams params = buildColorMatrix(primitive);

  // Match tiny-skia's identity shortcut: skip the shader to avoid the
  // unpremultiply→multiply→premultiply round-trip that introduces precision
  // loss on semi-transparent pixels (e.g. gradient edges).
  if (isIdentityColorMatrix(params)) {
    return input;
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterColorMatrixOutput", gpu::Extent2d{input.width(), input.height()},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  if (!dispatchRuntimeInputOutputParameters(arena, colorMatrixProgram_, input, output,
                                            UniformBytes(params), "FilterColorMatrixPass")) {
    return {};
  }

  return output;
}

FilterTexture GeodeFilterEngine::applySourceAlpha(FilterResourceArena& arena, FilterTexture input) {
  if (!input) {
    return {};
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterSourceAlphaOutput", gpu::Extent2d{input.width(), input.height()},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  // SourceAlpha is the color matrix that keeps alpha and zeroes the colors, so it runs through the
  // same program rather than a second pipeline that would have to agree with it.
  FilterColorMatrixParams params{};
  params.col3[3] = 1.0f;

  if (!dispatchRuntimeInputOutputParameters(arena, colorMatrixProgram_, input, output,
                                            UniformBytes(params), "FilterSourceAlphaPass")) {
    return {};
  }

  return output;
}

FilterTexture GeodeFilterEngine::applyFlood(
    FilterResourceArena& arena, uint32_t width, uint32_t height,
    const svg::components::filter_primitive::Flood& primitive) {
  if (!floodProgram_.pipeline.isValid()) {
    return {};
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterFloodOutput", gpu::Extent2d{width, height}, gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  FloodParams params{};
  const std::array<float, 4> color =
      PremultipliedFloodColor(primitive.floodColor, primitive.floodOpacity);
  std::copy(color.begin(), color.end(), params.color);

  const gpu::TextureView* outputView =
      arena.createRuntimeTextureView(*output.texture, "FilterFloodOutputView");
  const FilterResourceCache::RuntimeParameterSlot uniforms =
      arena.writeRuntimeParameterSlot(UniformBytes(params));
  if (outputView == nullptr || uniforms.buffer == nullptr) {
    return {};
  }

  // Flood has no input texture - only output + uniform, at the slots resolved at construction.
  const auto bindings = floodProgram_.inputOutputParameterBindings;
  const gpu::BindGroup* bindGroup = arena.createRuntimeBindGroup(
      floodProgram_.bindGroupLayout,
      {gpu::BindGroupEntry{bindings[1], gpu::TextureViewBinding{*outputView}},
       gpu::BindGroupEntry{bindings[2], gpu::BufferBinding{*uniforms.buffer, uniforms.offset,
                                                           sizeof(FloodParams)}}},
      "FilterFloodBindGroup");
  if (bindGroup == nullptr) {
    return {};
  }

  const gpu::WorkgroupSize workgroup = floodProgram_.workgroupSize;
  if (!arena.dispatchComputePass("FilterFloodPass", floodProgram_.pipeline, *bindGroup,
                                 (width + workgroup.x - 1) / workgroup.x,
                                 (height + workgroup.y - 1) / workgroup.y)) {
    return {};
  }

  return output;
}

FilterTexture GeodeFilterEngine::applyMerge(FilterResourceArena& arena,
                                            std::span<const FilterTexture> inputs, uint32_t width,
                                            uint32_t height, bool linearRGB) {
  if (inputs.empty()) {
    svg::components::filter_primitive::Flood transparent;
    transparent.floodColor = css::Color(css::RGBA(0, 0, 0, 0));
    transparent.floodOpacity = 0.0;
    return applyFlood(arena, width, height, transparent);
  }

  const auto inWorkingSpace = [&](FilterTexture texture) {
    return applyColorSpaceConversion(arena, texture, linearRGB);
  };

  // Resolve first input as the initial accumulator.
  FilterTexture accumulator = inWorkingSpace(inputs[0]);

  if (!accumulator) {
    return {};
  }

  // Alpha-over composite each subsequent input on top.
  for (size_t i = 1; i < inputs.size(); ++i) {
    FilterTexture src = inWorkingSpace(inputs[i]);
    accumulator = runMergePass(arena, src, accumulator, width, height);
    if (!accumulator) {
      return {};
    }
  }

  return accumulator;
}

FilterTexture GeodeFilterEngine::runMergePass(FilterResourceArena& arena, FilterTexture src,
                                              FilterTexture dst, uint32_t width, uint32_t height) {
  if (!src || !dst) {
    return {};
  }
  const gpu::Extent2d extent{width, height};
  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterMergeOutput", extent, gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output || !dispatchRuntimeTwoInput(arena, mergeProgram_, src, dst, output, extent, {},
                                          "FilterMergePass")) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applyComposite(
    FilterResourceArena& arena, FilterTexture in1, FilterTexture in2,
    const svg::components::filter_primitive::Composite& primitive) {
  if (!in1 || !in2) {
    return {};
  }
  const gpu::Extent2d extent{in1.width(), in1.height()};
  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterCompositeOutput", extent, gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  CompositeParams params{};
  params.op = static_cast<uint32_t>(ShaderCompositeOperator(primitive.op));
  params.pad0 = 0;
  params.pad1 = 0;
  params.pad2 = 0;
  params.k1 = static_cast<float>(primitive.k1);
  params.k2 = static_cast<float>(primitive.k2);
  params.k3 = static_cast<float>(primitive.k3);
  params.k4 = static_cast<float>(primitive.k4);

  if (!dispatchRuntimeTwoInput(arena, compositeProgram_, in1, in2, output, extent,
                               UniformBytes(params), "FilterCompositePass")) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applyBlend(
    FilterResourceArena& arena, FilterTexture in1, FilterTexture in2,
    const svg::components::filter_primitive::Blend& primitive) {
  if (!in1 || !in2) {
    return {};
  }
  const gpu::Extent2d extent{in1.width(), in1.height()};
  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterBlendOutput", extent, gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }
  const BlendParams params{static_cast<uint32_t>(primitive.mode), 0, 0, 0};
  if (!dispatchRuntimeTwoInput(arena, blendProgram_, in1, in2, output, extent, UniformBytes(params),
                               "FilterBlendPass")) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applyMorphology(
    FilterResourceArena& arena, FilterTexture input,
    const svg::components::filter_primitive::Morphology& primitive, int pixelRadiusX,
    int pixelRadiusY) {
  if (!input) {
    return {};
  }

  const uint32_t width = input.width();
  const uint32_t height = input.height();
  constexpr int kMaximumRadiusPerPass = 31;
  const std::array<int, 2> radii{std::max(pixelRadiusX, 0), std::max(pixelRadiusY, 0)};
  constexpr const char* kLabels[] = {"FilterMorphologyPassX", "FilterMorphologyPassY"};
  std::array<FilterTexture, 2> scratch{};
  size_t scratchIndex = 0;
  FilterTexture current = input;
  for (uint32_t axis = 0; axis < radii.size(); ++axis) {
    int remaining = radii[axis];
    while (remaining > 0) {
      const int radius = std::min(remaining, kMaximumRadiusPerPass);
      FilterTexture& output = scratch[scratchIndex];
      if (!output) {
        output = arena.createRuntimeTexture(
            gpu::TextureDescriptor{"FilterMorphologyOutput",
                                   {width, height},
                                   gpu::TextureFormat::RGBA32Float,
                                   gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled |
                                       gpu::TextureUsage::CopySrc});
      }
      if (!output) {
        return {};
      }
      using Op = svg::components::filter_primitive::Morphology::Operator;
      MorphologyParams params{};
      params.radiusX = axis == 0 ? radius : 0;
      params.radiusY = axis == 1 ? radius : 0;
      params.op = primitive.op == Op::Dilate ? 1u : 0u;
      if (!dispatchRuntimeInputOutputParameters(arena, morphologyProgram_, current, output,
                                                UniformBytes(params), kLabels[axis])) {
        return {};
      }
      current = output;
      scratchIndex = (scratchIndex + 1) % scratch.size();
      remaining -= radius;
    }
  }
  return current;
}

FilterTexture GeodeFilterEngine::applyComponentTransfer(
    FilterResourceArena& arena, FilterTexture input,
    const svg::components::filter_primitive::ComponentTransfer& primitive) {
  if (!input) {
    return {};
  }

  const auto data = BuildComponentTransferData(primitive);
  if (!data) {
    return {};
  }
  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterComponentTransferOutput",
      {input.width(), input.height()},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }
  const std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(data->data()),
                                       data->size() * sizeof(float));
  if (!dispatchRuntimeInputOutputParameters(arena, componentTransferProgram_, input, output, bytes,
                                            "FilterComponentTransferPass")) {
    return {};
  }
  return output;
}

namespace {

// The largest admitted kernel must fit one runtime parameter slot, which the slot allocator
// release-asserts holds at most half a parameter block.
static_assert(svg::components::kMaximumFilterKernelValues * sizeof(float) <=
                  svg::components::kGpuFilterParameterBlockBytes / 2,
              "the largest convolution kernel must fit one runtime parameter slot");

/// Parameter block and row-major coefficients of one admitted convolution dispatch.
struct ConvolveMatrixDispatch {
  gpu::shader::programs::ConvolveMatrixParams params{};  //!< Fixed parameter block.
  std::vector<float> coefficients;                       //!< Exactly orderX * orderY kernel values.
};

/// Whether the orders and value count of \p primitive fit the filter graph's limits, which bound
/// every kernel the CPU backend renders, so both backends accept the same kernels.
bool ConvolveKernelAdmitted(const svg::components::filter_primitive::ConvolveMatrix& primitive) {
  using svg::components::kMaximumFilterConvolveOrder;
  return primitive.orderX > 0 && primitive.orderY > 0 &&
         primitive.orderX <= kMaximumFilterConvolveOrder &&
         primitive.orderY <= kMaximumFilterConvolveOrder &&
         primitive.kernelMatrix.size() == static_cast<size_t>(primitive.orderX) * primitive.orderY;
}

/// Whether \p target names a tap inside a kernel axis of \p order taps.
bool ConvolveTargetInside(int target, int order) {
  return target >= 0 && target < order;
}

/// The kernel at shader precision, or nullopt when a value is not finite there.
/// @param kernel Row-major kernel values.
std::optional<std::vector<float>> ConvolveCoefficients(const std::vector<double>& kernel) {
  std::vector<float> result;
  result.reserve(kernel.size());
  for (const double value : kernel) {
    const auto coefficient = static_cast<float>(value);
    if (!std::isfinite(coefficient)) {
      return std::nullopt;
    }
    result.push_back(coefficient);
  }
  return result;
}

/// Resolves the effective shader divisor, treating a specified 0 as unset per Filter Effects 1.
std::optional<float> ResolveConvolveDivisor(
    const svg::components::filter_primitive::ConvolveMatrix& primitive) {
  const double divisor =
      (primitive.divisor.has_value() && *primitive.divisor != 0.0)
          ? *primitive.divisor
          : svg::components::filter_primitive::ConvolveKernelDefaultDivisor(primitive.kernelMatrix);
  const float divisorF32 = static_cast<float>(divisor);
  if (!std::isfinite(divisorF32) || divisorF32 == 0.0f) {
    return std::nullopt;
  }
  return divisorF32;
}

/// Resolves one positive finite shader kernel step axis, defaulting non-positive inputs to 1.
std::optional<float> ResolveConvolveStepAxis(double axisStep) {
  const float value =
      (std::isfinite(axisStep) && axisStep > 0.0) ? static_cast<float>(axisStep) : 1.0f;
  if (!std::isfinite(value) || !(value > 0.0f)) {
    return std::nullopt;
  }
  return value;
}

/// Builds the dispatch of \p primitive, or nullopt when it is not admitted.
std::optional<ConvolveMatrixDispatch> BuildConvolveMatrixDispatch(
    const svg::components::filter_primitive::ConvolveMatrix& primitive, Vector2d kernelStep) {
  const int targetX = primitive.targetX.value_or(primitive.orderX / 2);
  const int targetY = primitive.targetY.value_or(primitive.orderY / 2);
  if (!ConvolveKernelAdmitted(primitive) || !ConvolveTargetInside(targetX, primitive.orderX) ||
      !ConvolveTargetInside(targetY, primitive.orderY)) {
    return std::nullopt;
  }

  const std::optional<float> divisorF32 = ResolveConvolveDivisor(primitive);
  const float biasF32 = static_cast<float>(primitive.bias);
  const std::optional<float> stepXF32 = ResolveConvolveStepAxis(kernelStep.x);
  const std::optional<float> stepYF32 = ResolveConvolveStepAxis(kernelStep.y);
  if (!divisorF32 || !std::isfinite(biasF32) || !stepXF32 || !stepYF32) {
    return std::nullopt;
  }
  std::optional<std::vector<float>> coefficients = ConvolveCoefficients(primitive.kernelMatrix);
  if (!coefficients.has_value()) {
    return std::nullopt;
  }

  ConvolveMatrixDispatch result;
  result.params.orderX = primitive.orderX;
  result.params.orderY = primitive.orderY;
  result.params.targetX = targetX;
  result.params.targetY = targetY;
  result.params.divisor = *divisorF32;
  result.params.bias = biasF32;
  result.params.edgeMode = toConvolveEdgeMode(primitive.edgeMode);
  result.params.preserveAlpha = static_cast<uint32_t>(primitive.preserveAlpha);
  result.params.kernelUnitLengthX = *stepXF32;
  result.params.kernelUnitLengthY = *stepYF32;
  result.coefficients = std::move(*coefficients);
  return result;
}

/// Round outward to the raster cells occupied by the logical input image.
void setConvolveWrapRegion(gpu::shader::programs::ConvolveMatrixParams& params, const Box2d& bounds,
                           uint32_t width, uint32_t height) {
  if (!(bounds.width() > 0 && bounds.height() > 0)) {
    params.wrapWidth = 0;
    params.wrapHeight = 0;
    return;
  }
  const double maxX = static_cast<double>(width);
  const double maxY = static_cast<double>(height);
  params.wrapLeft = static_cast<int32_t>(std::floor(std::clamp(bounds.topLeft.x, 0.0, maxX)));
  params.wrapTop = static_cast<int32_t>(std::floor(std::clamp(bounds.topLeft.y, 0.0, maxY)));
  const auto right = static_cast<int32_t>(std::ceil(std::clamp(bounds.bottomRight.x, 0.0, maxX)));
  const auto bottom = static_cast<int32_t>(std::ceil(std::clamp(bounds.bottomRight.y, 0.0, maxY)));
  params.wrapWidth = right - params.wrapLeft;
  params.wrapHeight = bottom - params.wrapTop;
}

}  // namespace

FilterTexture GeodeFilterEngine::applyConvolveMatrix(
    FilterResourceArena& arena, FilterTexture input,
    const svg::components::filter_primitive::ConvolveMatrix& primitive,
    const std::optional<Box2d>& wrapRegion, Vector2d kernelStep) {
  if (!input) {
    return {};
  }

  if (primitive.orderX > 0 && primitive.orderY > 0 &&
      primitive.kernelMatrix.size() !=
          static_cast<size_t>(primitive.orderX) * static_cast<size_t>(primitive.orderY)) {
    return input;
  }

  const uint32_t width = input.width();
  const uint32_t height = input.height();

  const int targetX = primitive.targetX.value_or(primitive.orderX / 2);
  const int targetY = primitive.targetY.value_or(primitive.orderY / 2);
  std::optional<ConvolveMatrixDispatch> dispatch =
      BuildConvolveMatrixDispatch(primitive, kernelStep);
  if (!dispatch.has_value()) {
    if (verbose_) {
      std::cerr << "GeodeFilterEngine: feConvolveMatrix invalid params (" << primitive.orderX << "×"
                << primitive.orderY << ", targetX=" << targetX << ", targetY=" << targetY
                << "); outputting transparent black\n";
    }
    // Return a transparent texture (matches CPU reference behavior).
    return createTransparentIntermediateTexture(arena, width, height,
                                                "FilterConvolveMatrixTransparent");
  }

  if (wrapRegion) {
    setConvolveWrapRegion(dispatch->params, *wrapRegion, width, height);
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterConvolveMatrixOutput", gpu::Extent2d{width, height}, gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }
  const std::span<const uint8_t> coefficients(
      reinterpret_cast<const uint8_t*>(dispatch->coefficients.data()),
      dispatch->coefficients.size() * sizeof(float));
  if (!dispatchRuntimeInputOutputParameters(
          arena, convolveMatrixProgram_, input, output, UniformBytes(dispatch->params),
          "FilterConvolveMatrixPass", nullptr, std::nullopt, coefficients)) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applyTurbulence(
    FilterResourceArena& arena, uint32_t width, uint32_t height,
    const svg::components::filter_primitive::Turbulence& primitive,
    const Transform2d& deviceFromFilter, Vector2d deviceOrigin, const Box2d& stitchTileRect) {
  const double baseFrequencyX = boundedTurbulenceFrequency(primitive.baseFrequencyX);
  const double baseFrequencyY = boundedTurbulenceFrequency(primitive.baseFrequencyY);
  const double seed = boundedTurbulenceSeed(primitive.seed);

  // Negative baseFrequency is invalid per SVG Filter Effects §15.20.3; produce transparent black
  // (matching resvg/tiny-skia behavior).
  if (baseFrequencyX < 0.0 || baseFrequencyY < 0.0) {
    return createTransparentIntermediateTexture(arena, width, height,
                                                "FilterTurbulenceTransparent");
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterTurbulenceOutput",
      {width, height},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  const TurbulenceParams params =
      makeTurbulenceParams(stitchTileRect, deviceOrigin, primitive, deviceFromFilter,
                           baseFrequencyX, baseFrequencyY, seed);

  // Generate permutation + gradient tables from the seed.
  TurbulenceTables tables{};
  generateTurbulenceTables(seed, tables);

  const auto bytesOf = [](const auto& value) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&value), sizeof(value));
  };
  const gpu::TextureView* outputView =
      arena.createRuntimeTextureView(*output.texture, "FilterTurbulenceOutputView");
  const FilterResourceCache::RuntimeParameterSlot paramsSlot =
      arena.writeRuntimeParameterSlot(bytesOf(params));
  const FilterResourceCache::RuntimeParameterSlot tablesSlot =
      arena.writeRuntimeParameterSlot(bytesOf(tables));
  if (outputView == nullptr || paramsSlot.buffer == nullptr || tablesSlot.buffer == nullptr) {
    return {};
  }
  const auto& shader = DONNER_LINKED_SHADER_ARTIFACT(Turbulence);
  const gpu::BindGroup* bindGroup = arena.createRuntimeBindGroup(
      turbulenceProgram_.bindGroupLayout,
      {{shader.resource("outputTexture")->binding, gpu::TextureViewBinding{*outputView}},
       {shader.resource("params")->binding,
        gpu::BufferBinding{*paramsSlot.buffer, paramsSlot.offset, sizeof(params)}},
       {shader.resource("tables")->binding,
        gpu::BufferBinding{*tablesSlot.buffer, tablesSlot.offset, sizeof(tables)}}},
      "FilterTurbulenceBindGroup");
  if (bindGroup == nullptr) {
    return {};
  }
  const auto workgroup = turbulenceProgram_.workgroupSize;
  if (!arena.dispatchComputePass("FilterTurbulencePass", turbulenceProgram_.pipeline, *bindGroup,
                                 (width + workgroup.x - 1) / workgroup.x,
                                 (height + workgroup.y - 1) / workgroup.y)) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applyDisplacementMap(
    FilterResourceArena& arena, FilterTexture in1, FilterTexture in2,
    const svg::components::filter_primitive::DisplacementMap& primitive,
    const svg::DisplacementScaleMatrix& pixelScale, Vector2d deviceOrigin) {
  if (!in1 || !in2) {
    return {};
  }

  const gpu::Extent2d extent{in1.width(), in1.height()};
  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterDisplacementMapOutput", extent, gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  using Channel = svg::components::filter_primitive::DisplacementMap::Channel;
  auto toIndex = [](Channel ch) -> uint32_t {
    switch (ch) {
      case Channel::R: return 0;
      case Channel::G: return 1;
      case Channel::B: return 2;
      case Channel::A: return 3;
    }
    return 3;
  };

  DisplacementParams params{};
  params.scaleXX = static_cast<float>(pixelScale.xx);
  params.scaleXY = static_cast<float>(pixelScale.xy);
  params.xChannel = toIndex(primitive.xChannelSelector);
  params.yChannel = toIndex(primitive.yChannelSelector);
  params.deviceOriginX = static_cast<int32_t>(deviceOrigin.x);
  params.deviceOriginY = static_cast<int32_t>(deviceOrigin.y);
  params.scaleYX = static_cast<float>(pixelScale.yx);
  params.scaleYY = static_cast<float>(pixelScale.yy);

  if (!dispatchRuntimeTwoInput(arena, displacementMapProgram_, in1, in2, output, extent,
                               UniformBytes(params), "FilterDisplacementMapPass")) {
    return {};
  }
  return output;
}

namespace {

/// Fill common light-source fields into the params struct fields starting at
/// the given pointers. This avoids duplicating the logic between diffuse and specular.
void fillLightParams(const svg::components::filter_primitive::LightSource& light,
                     const svg::components::FilterGraph& graph, const Transform2d& deviceFromFilter,
                     uint32_t* lightType, float* azimuthRad, float* elevationRad, float* lightX,
                     float* lightY, float* lightZ, float* userLightX, float* userLightY,
                     float* userLightZ, float* pointsAtX, float* pointsAtY, float* pointsAtZ,
                     float* userPointsAtX, float* userPointsAtY, float* userPointsAtZ,
                     float* spotExponent, float* coneAngleRad, uint32_t* hasConeAngle,
                     float* pixelToUser0, float* pixelToUser1, float* pixelToUser2,
                     float* pixelToUser3, float* pixelToUser4, float* pixelToUser5,
                     uint32_t* hasShear) {
  using LT = svg::components::filter_primitive::LightSource::Type;
  switch (light.type) {
    case LT::Distant: *lightType = 0; break;
    case LT::Point: *lightType = 1; break;
    case LT::Spot: *lightType = 2; break;
  }

  constexpr double kDegToRad = std::numbers::pi / 180.0;
  *azimuthRad = static_cast<float>(light.azimuth * kDegToRad);
  *elevationRad = static_cast<float>(light.elevation * kDegToRad);

  const bool isOBB = graph.primitiveUnits == svg::PrimitiveUnits::ObjectBoundingBox &&
                     graph.elementBoundingBox.has_value();
  const double bboxW = isOBB ? graph.elementBoundingBox->width() : 1.0;
  const double bboxH = isOBB ? graph.elementBoundingBox->height() : 1.0;
  const double bboxX = isOBB ? graph.elementBoundingBox->topLeft.x : 0.0;
  const double bboxY = isOBB ? graph.elementBoundingBox->topLeft.y : 0.0;

  double userX = light.x;
  double userY = light.y;
  double userZ = light.z;
  double userPointsAtXValue = light.pointsAtX;
  double userPointsAtYValue = light.pointsAtY;
  double userPointsAtZValue = light.pointsAtZ;
  if (isOBB) {
    userX = bboxX + light.x * bboxW;
    userY = bboxY + light.y * bboxH;
    userZ = light.z * bboxH;
    userPointsAtXValue = bboxX + light.pointsAtX * bboxW;
    userPointsAtYValue = bboxY + light.pointsAtY * bboxH;
    userPointsAtZValue = light.pointsAtZ * bboxH;
  }

  const Vector2d lightPixel = deviceFromFilter.transformPosition(Vector2d(userX, userY));
  const Vector2d pointsAtPixel =
      deviceFromFilter.transformPosition(Vector2d(userPointsAtXValue, userPointsAtYValue));
  const Vector2d sx = deviceFromFilter.transformPosition(Vector2d(1, 0)) -
                      deviceFromFilter.transformPosition(Vector2d(0, 0));
  const Vector2d sy = deviceFromFilter.transformPosition(Vector2d(0, 1)) -
                      deviceFromFilter.transformPosition(Vector2d(0, 0));
  const double pixelScale =
      std::sqrt((sx.x * sx.x + sx.y * sx.y + sy.x * sy.x + sy.y * sy.y) / 2.0);

  *lightX = static_cast<float>(lightPixel.x);
  *lightY = static_cast<float>(lightPixel.y);
  *lightZ = static_cast<float>(userZ * pixelScale);
  *userLightX = static_cast<float>(userX);
  *userLightY = static_cast<float>(userY);
  *userLightZ = static_cast<float>(userZ);
  *pointsAtX = static_cast<float>(pointsAtPixel.x);
  *pointsAtY = static_cast<float>(pointsAtPixel.y);
  *pointsAtZ = static_cast<float>(userPointsAtZValue * pixelScale);
  *userPointsAtX = static_cast<float>(userPointsAtXValue);
  *userPointsAtY = static_cast<float>(userPointsAtYValue);
  *userPointsAtZ = static_cast<float>(userPointsAtZValue);
  *spotExponent = static_cast<float>(light.spotExponent);
  *coneAngleRad = light.limitingConeAngle.has_value()
                      ? static_cast<float>(light.limitingConeAngle.value() * kDegToRad)
                      : 0.0f;
  *hasConeAngle = light.limitingConeAngle.has_value() ? 1u : 0u;

  const Transform2d inv = deviceFromFilter.inverse();
  *pixelToUser0 = static_cast<float>(inv.data[0]);
  *pixelToUser1 = static_cast<float>(inv.data[2]);
  *pixelToUser2 = static_cast<float>(inv.data[4]);
  *pixelToUser3 = static_cast<float>(inv.data[1]);
  *pixelToUser4 = static_cast<float>(inv.data[3]);
  *pixelToUser5 = static_cast<float>(inv.data[5]);

  const double a = deviceFromFilter.data[0];
  const double b = deviceFromFilter.data[1];
  const double c = deviceFromFilter.data[2];
  const double d = deviceFromFilter.data[3];
  const double dot = a * c + b * d;
  const double lenSq1 = a * a + b * b;
  const double lenSq2 = c * c + d * d;
  *hasShear = dot * dot > 0.0003 * lenSq1 * lenSq2 ? 1u : 0u;
}

}  // namespace

FilterTexture GeodeFilterEngine::applyDiffuseLighting(
    FilterResourceArena& arena, FilterTexture input,
    const svg::components::filter_primitive::DiffuseLighting& primitive,
    const svg::components::FilterGraph& graph, const Transform2d& deviceFromFilter,
    const Box2d& sampleSubregion, bool linearRGB, Vector2d deviceOrigin) {
  if (!input) {
    return {};
  }

  const uint32_t width = input.width();
  const uint32_t height = input.height();

  // Per Filter Effects §15.9, a lighting primitive with no child light source has
  // no defined light and produces transparent-black output. The CPU path matches
  // this (FilterGraphExecutor substitutes a default-constructed graph Image, which
  // tiny-skia renders as transparent). Skip the lighting dispatch entirely rather
  // than fabricating a head-on distant light (which would render a lit surface).
  if (!primitive.light.has_value()) {
    return createTransparentIntermediateTexture(arena, width, height,
                                                "FilterDiffuseLightingTransparent");
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterDiffuseLightingOutput",
      {width, height},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  gpu::shader::programs::LightingParams params{};
  params.surfaceScale = static_cast<float>(primitive.surfaceScale);
  params.lightingConstant = static_cast<float>(primitive.diffuseConstant);

  // feDiffuseLighting reads the input *alpha* as a height map (color-space-
  // independent) and modulates the light color. In linearRGB, tiny-skia converts
  // the light color sRGB→linear and the lit output linear→sRGB; match it.
  const css::RGBA rgba = primitive.lightingColor.asRGBA();
  params.lightR = static_cast<float>(rgba.r) / 255.0f;
  params.lightG = static_cast<float>(rgba.g) / 255.0f;
  params.lightB = static_cast<float>(rgba.b) / 255.0f;
  if (linearRGB) {
    params.lightR = srgbToLinearChannel(params.lightR);
    params.lightG = srgbToLinearChannel(params.lightG);
    params.lightB = srgbToLinearChannel(params.lightB);
  }

  fillLightParams(primitive.light.value(), graph, deviceFromFilter, &params.lightType,
                  &params.azimuthRad, &params.elevationRad, &params.lightX, &params.lightY,
                  &params.lightZ, &params.userLightX, &params.userLightY, &params.userLightZ,
                  &params.pointsAtX, &params.pointsAtY, &params.pointsAtZ, &params.userPointsAtX,
                  &params.userPointsAtY, &params.userPointsAtZ, &params.spotExponent,
                  &params.coneAngleRad, &params.hasConeAngle, &params.pixelToUser0,
                  &params.pixelToUser1, &params.pixelToUser2, &params.pixelToUser3,
                  &params.pixelToUser4, &params.pixelToUser5, &params.hasShear);

  // The light and pixel positions stay in the raster's pixels; the sample bounds index this
  // texture.
  params.deviceOriginX = static_cast<int32_t>(deviceOrigin.x);
  params.deviceOriginY = static_cast<int32_t>(deviceOrigin.y);
  const Box2d samplePixels = deviceFromFilter.transformBox(sampleSubregion) - deviceOrigin;
  params.sampleMinX = boundedFloorInt32(samplePixels.topLeft.x, 0, static_cast<int32_t>(width) - 1);
  params.sampleMinY =
      boundedFloorInt32(samplePixels.topLeft.y, 0, static_cast<int32_t>(height) - 1);
  params.sampleMaxX =
      boundedCeilInt32(samplePixels.bottomRight.x, 1, static_cast<int32_t>(width)) - 1;
  params.sampleMaxY =
      boundedCeilInt32(samplePixels.bottomRight.y, 1, static_cast<int32_t>(height)) - 1;

  if (!dispatchRuntimeInputOutputParameters(arena, diffuseLightingProgram_, input, output,
                                            UniformBytes(params), "FilterDiffuseLightingPass")) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applySpecularLighting(
    FilterResourceArena& arena, FilterTexture input,
    const svg::components::filter_primitive::SpecularLighting& primitive,
    const svg::components::FilterGraph& graph, const Transform2d& deviceFromFilter,
    const Box2d& sampleSubregion, bool linearRGB, Vector2d deviceOrigin) {
  if (!input) {
    return {};
  }

  const uint32_t width = input.width();
  const uint32_t height = input.height();

  // Per SVG spec, specularExponent must be in [1, 128]: values < 1 produce
  // transparent output, values > 128 clamp to 128 (matches tiny-skia). Without a
  // child light source there is no light, so the output is transparent black, as
  // for feDiffuseLighting and on the CPU path.
  if (primitive.specularExponent < 1.0 || !primitive.light.has_value()) {
    return createTransparentIntermediateTexture(arena, width, height,
                                                "FilterSpecularLightingTransparent");
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterSpecularLightingOutput",
      {width, height},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  gpu::shader::programs::LightingParams params{};
  params.surfaceScale = static_cast<float>(primitive.surfaceScale);
  params.lightingConstant = static_cast<float>(primitive.specularConstant);
  params.specularExponent = static_cast<float>(std::min(primitive.specularExponent, 128.0));

  // feSpecularLighting: in linearRGB tiny-skia converts the light color sRGB→
  // linear and the output linear→sRGB; match it. (Input alpha = height map.)
  const css::RGBA rgba = primitive.lightingColor.asRGBA();
  params.lightR = static_cast<float>(rgba.r) / 255.0f;
  params.lightG = static_cast<float>(rgba.g) / 255.0f;
  params.lightB = static_cast<float>(rgba.b) / 255.0f;
  if (linearRGB) {
    params.lightR = srgbToLinearChannel(params.lightR);
    params.lightG = srgbToLinearChannel(params.lightG);
    params.lightB = srgbToLinearChannel(params.lightB);
  }

  fillLightParams(primitive.light.value(), graph, deviceFromFilter, &params.lightType,
                  &params.azimuthRad, &params.elevationRad, &params.lightX, &params.lightY,
                  &params.lightZ, &params.userLightX, &params.userLightY, &params.userLightZ,
                  &params.pointsAtX, &params.pointsAtY, &params.pointsAtZ, &params.userPointsAtX,
                  &params.userPointsAtY, &params.userPointsAtZ, &params.spotExponent,
                  &params.coneAngleRad, &params.hasConeAngle, &params.pixelToUser0,
                  &params.pixelToUser1, &params.pixelToUser2, &params.pixelToUser3,
                  &params.pixelToUser4, &params.pixelToUser5, &params.hasShear);

  // The light and pixel positions stay in the raster's pixels; the sample bounds index this
  // texture.
  params.deviceOriginX = static_cast<int32_t>(deviceOrigin.x);
  params.deviceOriginY = static_cast<int32_t>(deviceOrigin.y);
  const Box2d samplePixels = deviceFromFilter.transformBox(sampleSubregion) - deviceOrigin;
  params.sampleMinX = boundedFloorInt32(samplePixels.topLeft.x, 0, static_cast<int32_t>(width) - 1);
  params.sampleMinY =
      boundedFloorInt32(samplePixels.topLeft.y, 0, static_cast<int32_t>(height) - 1);
  params.sampleMaxX =
      boundedCeilInt32(samplePixels.bottomRight.x, 1, static_cast<int32_t>(width)) - 1;
  params.sampleMaxY =
      boundedCeilInt32(samplePixels.bottomRight.y, 1, static_cast<int32_t>(height)) - 1;

  if (!dispatchRuntimeInputOutputParameters(arena, specularLightingProgram_, input, output,
                                            UniformBytes(params), "FilterSpecularLightingPass")) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applyDropShadow(
    FilterResourceArena& arena, FilterTexture input,
    const svg::components::filter_primitive::DropShadow& primitive, double pixelStdDevX,
    double pixelStdDevY, double pixelDx, double pixelDy, bool allowRunningSum) {
  if (!input) {
    return {};
  }

  const uint32_t width = input.width();
  const uint32_t height = input.height();

  // Blur the input first (if any deviation). The compose shader reads the
  // blurred texture's alpha at (coord - offset); blurring RGB at the same
  // time is free because we already have to walk the taps.
  FilterTexture blurred =
      applyGaussianBlur(arena, input, pixelStdDevX, pixelStdDevY,
                        gpu::shader::programs::kGaussianBlurEdgeTransparent, allowRunningSum);
  if (!blurred) {
    return {};
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterDropShadowOutput",
      {width, height},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  // The shader takes a straight color and premultiplies it, so unpremultiply the same quantized
  // flood that feFlood produces.
  const std::array<float, 4> flood =
      PremultipliedFloodColor(primitive.floodColor, primitive.floodOpacity);
  DropShadowParams params{};
  for (size_t channel = 0; channel < 3; ++channel) {
    const float straight = flood[3] > 0.0f ? flood[channel] / flood[3] : 0.0f;
    params.color[channel] = arena.isLinearRgb(input) ? srgbToLinearChannel(straight) : straight;
  }
  params.color[3] = flood[3];
  const gpu::shader::programs::OffsetParams shift =
      gpu::shader::programs::MakeOffsetParams(pixelDx, pixelDy);
  params.shiftX = shift.shiftX;
  params.shiftY = shift.shiftY;
  params.weightX = shift.weightX;
  params.weightY = shift.weightY;

  if (!dispatchRuntimeTwoInput(arena, dropShadowProgram_, input, blurred, output, {width, height},
                               UniformBytes(params), "FilterDropShadowPass")) {
    return {};
  }
  return output;
}

constexpr std::optional<uint32_t> FilterImageRowPitch(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0) {
    return std::nullopt;
  }
  const uint64_t rowBytes = uint64_t{width} * 4u;
  const uint64_t rowPitch = (rowBytes + 255u) & ~uint64_t{255u};
  if (rowPitch > std::numeric_limits<uint32_t>::max() ||
      rowPitch > std::numeric_limits<size_t>::max() / height) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(rowPitch);
}

static_assert(!FilterImageRowPitch(std::numeric_limits<int>::max(), 1).has_value());

std::optional<uint32_t> FilterImageUploadRowPitch(
    const svg::components::filter_primitive::Image& primitive, uint32_t maximumTextureDimension) {
  if (!primitive.imageData ||
      !svg::HasExactRgbaPayload(*primitive.imageData, primitive.imageWidth,
                                primitive.imageHeight) ||
      static_cast<uint32_t>(primitive.imageWidth) > maximumTextureDimension ||
      static_cast<uint32_t>(primitive.imageHeight) > maximumTextureDimension) {
    return std::nullopt;
  }
  return FilterImageRowPitch(static_cast<uint32_t>(primitive.imageWidth),
                             static_cast<uint32_t>(primitive.imageHeight));
}

/// Inverts \p deviceFromImage into shader sampling parameters, failing closed when the transform
/// is singular or a parameter is not representable as a finite float.
std::optional<ImageParams> ImageParamsFromTransform(
    const svg::components::filter_primitive::Image& primitive, const Transform2d& deviceFromImage) {
  const double determinant = deviceFromImage.determinant();
  if (!std::isfinite(determinant) || determinant == 0.0) {
    return std::nullopt;
  }
  const Transform2d imageFromDevice = deviceFromImage.inverse();
  const std::array<double, 8> imageValues = {
      imageFromDevice.data[0],
      imageFromDevice.data[2],
      imageFromDevice.data[4],
      imageFromDevice.data[1],
      imageFromDevice.data[3],
      imageFromDevice.data[5],
      std::hypot(deviceFromImage.data[0], deviceFromImage.data[1]),
      std::hypot(deviceFromImage.data[2], deviceFromImage.data[3])};
  if (!std::all_of(imageValues.begin(), imageValues.end(), [](double value) {
        return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max();
      })) {
    return std::nullopt;
  }

  ImageParams params{};
  params.m00 = static_cast<float>(imageValues[0]);
  params.m01 = static_cast<float>(imageValues[1]);
  params.m02 = static_cast<float>(imageValues[2]);
  params.m10 = static_cast<float>(imageValues[3]);
  params.m11 = static_cast<float>(imageValues[4]);
  params.m12 = static_cast<float>(imageValues[5]);
  params.samplingMode =
      ImageSamplingMode(svg::ImageSamplingKernelFor(primitive.imageRendering, deviceFromImage));
  params.pixelatedScaleX = static_cast<float>(imageValues[6]);
  params.pixelatedScaleY = static_cast<float>(imageValues[7]);
  return params;
}

std::optional<ImageParams> CreateFragmentImageParams(
    const svg::components::filter_primitive::Image& primitive,
    const svg::components::FilterGraph& graph, const Transform2d& deviceFromFilter,
    const Vector2d& origin) {
  if (!primitive.isFragmentReference) {
    return std::nullopt;
  }
  // Fragment raster pixels map to the referenced content's user space, the primitive origin
  // places that content in the filtered element's user space, and the filter transform maps it to
  // output pixels. This one transform covers translated, scaled and rotated filtered elements.
  return ImageParamsFromTransform(
      primitive, primitive.resolvedFragmentUserFromPixel(graph.userToPixelScale) *
                     Transform2d::Translate(origin.x, origin.y) * deviceFromFilter);
}

FilterTexture GeodeFilterEngine::renderTransparentImage(FilterResourceArena& arena,
                                                        FilterTexture output,
                                                        gpu::Extent2d destinationExtent) {
  const FilterTexture empty = arena.createRuntimeTexture(
      gpu::TextureDescriptor{"FilterImageEmptySource",
                             {1, 1},
                             gpu::TextureFormat::RGBA8Unorm,
                             gpu::TextureUsage::Sampled | gpu::TextureUsage::CopyDst});
  const std::array<uint8_t, 4> zero{};
  if (!empty ||
      device_.runtimeDevice().writeTexture(*empty.texture, zero, {0, 256, 1}, {1, 1}).hasError()) {
    return {};
  }

  ImageParams params{};
  params.m02 = -1000.0f;
  params.m12 = -1000.0f;
  if (!dispatchRuntimeInputOutputParameters(arena, imageProgram_, empty, output,
                                            UniformBytes(params), "FilterImageEmptyPass", nullptr,
                                            destinationExtent)) {
    return {};
  }
  return output;
}

namespace {

std::optional<ImageParams> CreateRasterFilterImageParams(
    const svg::components::filter_primitive::Image& primitive, const Transform2d& deviceFromFilter,
    const Box2d& placementRegionUser) {
  const std::array<double, 4> regionValues = {
      placementRegionUser.topLeft.x, placementRegionUser.topLeft.y, placementRegionUser.width(),
      placementRegionUser.height()};
  if (placementRegionUser.width() <= 0.0 || placementRegionUser.height() <= 0.0 ||
      !std::all_of(regionValues.begin(), regionValues.end(),
                   [](double value) { return std::isfinite(value); })) {
    return std::nullopt;
  }

  const Box2d imageBox = Box2d::FromXYWH(0.0, 0.0, primitive.imageWidth, primitive.imageHeight);
  const Transform2d filterFromImage =
      primitive.preserveAspectRatio.elementContentFromViewBoxTransform(placementRegionUser,
                                                                       imageBox);
  return ImageParamsFromTransform(primitive, filterFromImage * deviceFromFilter);
}

std::optional<ImageParams> CreateFilterImageParams(
    const svg::components::filter_primitive::Image& primitive,
    const svg::components::FilterGraph& graph, const Transform2d& deviceFromFilter,
    const Box2d& placementRegionUser) {
  if (primitive.isFragmentReference) {
    return CreateFragmentImageParams(primitive, graph, deviceFromFilter,
                                     placementRegionUser.topLeft);
  }
  return CreateRasterFilterImageParams(primitive, deviceFromFilter, placementRegionUser);
}

}  // namespace

GeodeFilterEngine::ImageSource GeodeFilterEngine::residentImageSource(
    const svg::components::filter_primitive::Image& primitive,
    FilterImageTextureSource* imageTextures, std::optional<gpu::TextureDescriptor>& desc) {
  const gpu::Texture* texture =
      imageTextures != nullptr ? imageTextures->imageTexture(primitive) : nullptr;
  if (texture == nullptr) {
    return {};
  }
  gpu::Result<gpu::TextureDescriptor> described =
      device_.runtimeDevice().textureDescriptor(*texture);
  if (described.hasError()) {
    return {};
  }
  // The image pass addresses the whole texture, so its extent must be the raster's.
  const gpu::TextureDescriptor& found = described.result();
  const bool eightBitRgba = found.format == gpu::TextureFormat::RGBA8Unorm ||
                            found.format == gpu::TextureFormat::BGRA8Unorm;
  const bool rasterExtent = found.size.width == static_cast<uint32_t>(primitive.imageWidth) &&
                            found.size.height == static_cast<uint32_t>(primitive.imageHeight);
  if (!eightBitRgba || !rasterExtent ||
      !gpu::HasAllFlags(found.usage, gpu::TextureUsage::Sampled)) {
    return {};
  }
  desc = std::move(described).result();
  return {FilterTexture{texture, &*desc}};
}

GeodeFilterEngine::ImageSource GeodeFilterEngine::uploadImageSource(
    FilterResourceArena& arena, const svg::components::filter_primitive::Image& primitive) {
  // Empty, malformed, degenerate, or device-oversized sources remain transparent.
  const std::optional<uint32_t> uploadRowPitch =
      FilterImageUploadRowPitch(primitive, device_.maxTextureDimension2D());
  if (!uploadRowPitch) {
    return {};
  }

  // Upload the image's straight-alpha RGBA pixels as a premultiplied
  // texture - Geode operates in premultiplied throughout the filter graph
  // (consistent with feFlood / feMerge).
  const uint32_t imgW = static_cast<uint32_t>(primitive.imageWidth);
  const uint32_t imgH = static_cast<uint32_t>(primitive.imageHeight);
  std::vector<uint8_t> premultiplied = svg::PremultiplyRgba(*primitive.imageData);
  const uint32_t rowBytes = imgW * 4u;
  if (*uploadRowPitch != rowBytes) {
    premultiplied.resize(size_t{*uploadRowPitch} * imgH);
    for (uint32_t row = imgH; row > 0; --row) {
      std::memmove(premultiplied.data() + size_t{row - 1} * *uploadRowPitch,
                   premultiplied.data() + size_t{row - 1} * rowBytes, rowBytes);
      std::fill_n(premultiplied.data() + size_t{row - 1} * *uploadRowPitch + rowBytes,
                  *uploadRowPitch - rowBytes, 0);
    }
  }

  const FilterTexture image = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterImageSource", gpu::Extent2d{imgW, imgH}, gpu::TextureFormat::RGBA8Unorm,
      gpu::TextureUsage::Sampled | gpu::TextureUsage::CopyDst});
  if (!image ||
      device_.runtimeDevice()
          .writeTexture(*image.texture, premultiplied, {0, *uploadRowPitch, imgH}, {imgW, imgH})
          .hasError()) {
    return {FilterTexture{}, /*failed=*/true};
  }
  return {image};
}

FilterTexture GeodeFilterEngine::applyImage(
    FilterResourceArena& arena, const svg::components::filter_primitive::Image& primitive,
    uint32_t width, uint32_t height, const svg::components::FilterGraph& graph,
    const svg::components::FilterNode& node, const Transform2d& deviceFromFilter,
    const Box2d& placementRegionUser, FilterImageTextureSource* imageTextures) {
  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterImageOutput",
      {width, height},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  const std::optional<ImageParams> params =
      CreateFilterImageParams(primitive, graph, deviceFromFilter, placementRegionUser);
  if (!params) {
    return renderTransparentImage(arena, output, {width, height});
  }
  // A raster rendered on the GPU is sampled where it was rendered: its texels are already
  // premultiplied, which is what CPU pixels become on upload.
  std::optional<gpu::TextureDescriptor> residentDesc;
  const ImageSource source = primitive.imageTexture != nullptr
                                 ? residentImageSource(primitive, imageTextures, residentDesc)
                                 : uploadImageSource(arena, primitive);
  if (source.failed) {
    return {};
  }
  if (!source.texture) {
    return renderTransparentImage(arena, output, {width, height});
  }

  if (!dispatchRuntimeInputOutputParameters(
          arena, imageProgram_, source.texture, output, UniformBytes(*params),
          primitive.isFragmentReference ? "FilterImageFragRefPass" : "FilterImagePass", nullptr,
          gpu::Extent2d{width, height})) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applyTile(FilterResourceArena& arena, FilterTexture input,
                                           int32_t srcX, int32_t srcY, int32_t srcW, int32_t srcH) {
  if (!input) {
    return {};
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterTileOutput", gpu::Extent2d{input.width(), input.height()},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }
  TileParams params{};
  params.srcX = srcX;
  params.srcY = srcY;
  params.srcW = srcW;
  params.srcH = srcH;
  if (!dispatchRuntimeInputOutputParameters(arena, tileProgram_, input, output,
                                            UniformBytes(params), "FilterTilePass")) {
    return {};
  }
  return output;
}

namespace {

bool AllTileParamFloatsFinite(const TileParams& p) {
  const std::array<float, 16> values = {p.invA,
                                        p.invB,
                                        p.invC,
                                        p.invD,
                                        p.invE,
                                        p.invF,
                                        p.stepXX,
                                        p.stepXY,
                                        p.stepYX,
                                        p.stepYY,
                                        p.userX0,
                                        p.userY0,
                                        p.userW,
                                        p.userH,
                                        p.userX0 + p.userW,
                                        p.userY0 + p.userH};
  return p.userW > 0.0f && p.userH > 0.0f &&
         std::ranges::all_of(values, [](float v) { return std::isfinite(v); });
}

TileParams BuildTransformedTileParams(const Transform2d& deviceFromFilter,
                                      const Box2d& sourceSubregion) {
  const double det = deviceFromFilter.determinant();
  if (!std::isfinite(det) || NearZero(det, 1e-12) || sourceSubregion.width() <= 0.0 ||
      sourceSubregion.height() <= 0.0) {
    return TileParams{};
  }
  const Transform2d filterFromDevice = deviceFromFilter.inverse();
  TileParams params{};
  params.invA = static_cast<float>(filterFromDevice.data[0]);
  params.invB = static_cast<float>(filterFromDevice.data[1]);
  params.invC = static_cast<float>(filterFromDevice.data[2]);
  params.invD = static_cast<float>(filterFromDevice.data[3]);
  params.invE = static_cast<float>(filterFromDevice.data[4]);
  params.invF = static_cast<float>(filterFromDevice.data[5]);
  params.stepXX = static_cast<float>(deviceFromFilter.data[0] * sourceSubregion.width());
  params.stepXY = static_cast<float>(deviceFromFilter.data[1] * sourceSubregion.width());
  params.stepYX = static_cast<float>(deviceFromFilter.data[2] * sourceSubregion.height());
  params.stepYY = static_cast<float>(deviceFromFilter.data[3] * sourceSubregion.height());
  params.userX0 = static_cast<float>(sourceSubregion.topLeft.x);
  params.userY0 = static_cast<float>(sourceSubregion.topLeft.y);
  params.userW = static_cast<float>(sourceSubregion.width());
  params.userH = static_cast<float>(sourceSubregion.height());
  if (!AllTileParamFloatsFinite(params)) {
    return TileParams{};
  }
  params.transformed = 1u;
  return params;
}

}  // namespace

FilterTexture GeodeFilterEngine::applyTransformedTile(FilterResourceArena& arena,
                                                      FilterTexture input,
                                                      const Transform2d& deviceFromFilter,
                                                      const Box2d& sourceSubregion) {
  if (!input) {
    return {};
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterTileOutput", gpu::Extent2d{input.width(), input.height()},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  const TileParams params = BuildTransformedTileParams(deviceFromFilter, sourceSubregion);
  if (!dispatchRuntimeInputOutputParameters(arena, tileProgram_, input, output,
                                            UniformBytes(params), "FilterTilePass")) {
    return {};
  }
  return output;
}

FilterTexture GeodeFilterEngine::applySubregionClip(FilterResourceArena& arena, FilterTexture input,
                                                    const Transform2d& filterFromDevice,
                                                    double usrX0, double usrY0, double usrX1,
                                                    double usrY1, bool resolve) {
  if (!input || (resolve && !colorTransferTable_.isValid())) {
    return {};
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterSubregionClipOutput", gpu::Extent2d{input.width(), input.height()},
      resolve ? gpu::TextureFormat::RGBA8Unorm : gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  SubregionClipParams params{};
  params.invA = static_cast<float>(filterFromDevice.data[0]);
  params.invB = static_cast<float>(filterFromDevice.data[1]);
  params.invC = static_cast<float>(filterFromDevice.data[2]);
  params.invD = static_cast<float>(filterFromDevice.data[3]);
  params.invE = static_cast<float>(filterFromDevice.data[4]);
  params.invF = static_cast<float>(filterFromDevice.data[5]);
  params.userX0 = static_cast<float>(usrX0);
  params.userY0 = static_cast<float>(usrY0);
  params.userX1 = static_cast<float>(usrX1);
  params.userY1 = static_cast<float>(usrY1);
  params.pad0 = resolve && arena.isLinearRgb(input) ? 1u : 0u;
  params.pad1 = 0;

  if (!dispatchRuntimeInputOutputParameters(
          arena, resolve ? filterResolveProgram_ : subregionClipProgram_, input, output,
          UniformBytes(params), "FilterSubregionClipPass",
          resolve ? &colorTransferTable_ : nullptr)) {
    return {};
  }

  return output;
}

FilterTexture GeodeFilterEngine::applyColorSpaceConversion(FilterResourceArena& arena,
                                                           FilterTexture input, bool srgbToLinear) {
  if (!input) {
    return {};
  }

  if (const FilterTexture converted = arena.convertedTexture(input, srgbToLinear)) {
    return converted;
  }

  const FilterTexture output = arena.createRuntimeTexture(gpu::TextureDescriptor{
      "FilterColorSpaceConvertOutput", gpu::Extent2d{input.width(), input.height()},
      gpu::TextureFormat::RGBA32Float,
      gpu::TextureUsage::StorageBinding | gpu::TextureUsage::Sampled | gpu::TextureUsage::CopySrc});
  if (!output) {
    return {};
  }

  ColorSpaceConvertParams params{};
  params.direction = srgbToLinear ? gpu::shader::programs::kColorSpaceConvertSrgbToLinear
                                  : gpu::shader::programs::kColorSpaceConvertLinearToSrgb;
  params.pad0 = 0;
  params.pad1 = 0;
  params.pad2 = 0;

  if (!colorTransferTable_.isValid() ||
      !dispatchRuntimeInputOutputParameters(arena, colorSpaceConvertProgram_, input, output,
                                            UniformBytes(params), "FilterColorSpaceConvertPass",
                                            &colorTransferTable_)) {
    return {};
  }

  const FilterTexture converted = output;
  arena.rememberConversion(input, converted, srgbToLinear);
  return converted;
}

}  // namespace donner::geode
