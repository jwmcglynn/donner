#include "donner/gpu/CommandEncoder.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/gpu/CheckedArithmetic.h"

namespace donner::gpu {

namespace {

/// Builds a \ref GpuError with the given category and message.
GpuError Err(GpuErrorType type, std::string message) {
  return GpuError{type, std::move(message)};
}

std::string_view TextureFormatName(TextureFormat value) {
  switch (value) {
    case TextureFormat::RGBA8Unorm: return "RGBA8Unorm";
    case TextureFormat::BGRA8Unorm: return "BGRA8Unorm";
    case TextureFormat::R8Unorm: return "R8Unorm";
    case TextureFormat::RGBA32Float: return "RGBA32Float";
  }
  return "Unknown";
}

std::string_view IndexFormatName(IndexFormat value) {
  switch (value) {
    case IndexFormat::Uint16: return "Uint16";
    case IndexFormat::Uint32: return "Uint32";
  }
  return "Unknown";
}

std::string_view PrimitiveTopologyName(PrimitiveTopology value) {
  switch (value) {
    case PrimitiveTopology::TriangleList: return "TriangleList";
    case PrimitiveTopology::TriangleStrip: return "TriangleStrip";
  }
  return "Unknown";
}

/// Validates one vertex or instance element range against its bound buffer.
/// @param operation Recording operation named in an error. @param rangeKind Element kind.
/// @param first First element. @param count Number of elements. @param strideBytes Element stride.
/// @param slot Vertex-buffer slot. @param bytesAvailable Bytes available from its bound offset.
std::optional<GpuError> ValidateVertexBufferRange(std::string_view operation,
                                                  std::string_view rangeKind, uint64_t first,
                                                  uint64_t count, uint64_t strideBytes, size_t slot,
                                                  uint64_t bytesAvailable) {
  const std::optional<uint64_t> lastElement = CheckedAdd(first, count);
  const std::optional<uint64_t> bytesNeeded =
      lastElement ? CheckedMul(*lastElement, strideBytes) : std::nullopt;
  if (bytesNeeded && *bytesNeeded <= bytesAvailable) {
    return std::nullopt;
  }
  return Err(GpuErrorType::OutOfBounds,
             std::format("{}: {} range [{}, {}) with strideBytes {} overflows the "
                         "vertex buffer bound at slot {} ({} bytes available)",
                         operation, rangeKind, first, lastElement ? *lastElement : 0, strideBytes,
                         slot, bytesAvailable));
}

}  // namespace

#define DONNER_GPU_ENCODER_ENTRY() \
  const auto exclusiveUseScope = device_->enterExclusiveUse("CommandEncoder", __func__)

Status RenderPassEncoder::setPipeline(const RenderPipeline& pipeline) {
  return encoder_->passSetPipeline(pipeline);
}

Status RenderPassEncoder::setBindGroup(uint32_t index, const BindGroup& bindGroup) {
  return encoder_->passSetBindGroup(index, bindGroup);
}

Status RenderPassEncoder::setVertexBuffer(uint32_t slot, const Buffer& buffer,
                                          uint64_t offsetBytes) {
  return encoder_->passSetVertexBuffer(slot, buffer, offsetBytes);
}

Status RenderPassEncoder::setIndexBuffer(const Buffer& buffer, IndexFormat format,
                                         uint64_t offsetBytes) {
  return encoder_->passSetIndexBuffer(buffer, format, offsetBytes);
}

Status RenderPassEncoder::setScissorRect(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
  return encoder_->passSetScissorRect(x, y, width, height);
}

Status RenderPassEncoder::setViewport(float x, float y, float width, float height, float minDepth,
                                      float maxDepth) {
  return encoder_->passSetViewport(x, y, width, height, minDepth, maxDepth);
}

Status RenderPassEncoder::draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                               uint32_t firstInstance) {
  return encoder_->passDraw(vertexCount, instanceCount, firstVertex, firstInstance);
}

Status RenderPassEncoder::drawIndexed(uint32_t indexCount, uint32_t instanceCount,
                                      uint32_t firstIndex, int32_t baseVertex,
                                      uint32_t firstInstance) {
  return encoder_->passDrawIndexed(indexCount, instanceCount, firstIndex, baseVertex,
                                   firstInstance);
}

Status RenderPassEncoder::end() {
  return encoder_->passEnd();
}

Status ComputePassEncoder::setPipeline(const ComputePipeline& pipeline) {
  return encoder_->computePassSetPipeline(pipeline);
}

Status ComputePassEncoder::setBindGroup(uint32_t index, const BindGroup& bindGroup) {
  return encoder_->passSetBindGroup(index, bindGroup);
}

Status ComputePassEncoder::dispatchWorkgroups(uint32_t workgroupCountX, uint32_t workgroupCountY,
                                              uint32_t workgroupCountZ) {
  return encoder_->computePassDispatch(workgroupCountX, workgroupCountY, workgroupCountZ);
}

Status ComputePassEncoder::end() {
  return encoder_->computePassEnd();
}

Status CommandEncoder::fail(GpuError&& error) {
  if (!firstError_) {
    firstError_ = std::move(error);
  }
  return *firstError_;
}

std::optional<GpuError> CommandEncoder::checkRecordable(PassKind requiredPass) {
  if (firstError_) {
    return *firstError_;
  }
  if (finished_) {
    return Err(GpuErrorType::InvalidState, "encoder already finished");
  }
  if (requiredPass != PassKind::None && activePass_ != requiredPass) {
    return Err(GpuErrorType::InvalidState,
               std::format("no {} pass is active",
                           requiredPass == PassKind::Render ? "render" : "compute"));
  }
  return std::nullopt;
}

void CommandEncoder::resetPassBindings() {
  currentPipeline_.reset();
  boundVertexBuffers_.fill(std::nullopt);
  boundIndexBuffer_.reset();
  boundBindGroups_.fill(std::nullopt);
  passAttachmentTextures_.clear();
}

Status CommandEncoder::validateBoundBindGroups(std::string_view operation) {
  // Called once per draw and per dispatch, on the path the Geode renderer runs through, so the
  // collectors are encoder-owned and reused rather than allocated here. They are cleared, not
  // shrunk, and they accumulate across every bound group, so a pass allocates at most once for
  // the largest total those groups reach.
  sampledTextureScratch_.clear();
  storageTextureScratch_.clear();
  for (uint32_t index = 0; index < currentPipeline_->bindGroupLayoutIds.size(); ++index) {
    auto group = validateBoundBindGroup(index, operation);
    if (group.hasError()) {
      return fail(std::move(group).error());
    }
    device_->collectBoundTextures(group.result().group->descriptor,
                                  group.result().layout->descriptor.entries, sampledTextureScratch_,
                                  storageTextureScratch_);
  }
  for (const auto& sampled : sampledTextureScratch_) {
    for (const auto& storage : storageTextureScratch_) {
      if (sampled.textureIdentity == storage.textureIdentity) {
        return fail(Err(
            GpuErrorType::UsageMismatch,
            std::format("{}: active bind groups use one texture as both a sampled "
                        "binding ({}) and a storage-write binding ({}) (texture slot "
                        "{}, generation {})",
                        operation, sampled.binding, storage.binding,
                        sampled.textureIdentity.slotIndex, sampled.textureIdentity.generation)));
      }
    }
  }
  return validateBoundBufferRanges(operation);
}

Status CommandEncoder::validateBoundBufferRanges(std::string_view operation) {
  for (const auto& requirement : currentPipeline_->bufferRequirements) {
    // Engaged: createRenderPipeline and createComputePipeline bound requirement.group against
    // the pipeline layout's group count, and validateBoundBindGroups has already returned an
    // error for any group in that range that is unbound, so this optional cannot be empty here.
    const ResourceIdentity identity = boundBindGroups_[requirement.group]->identity;
    const auto* group = device_->bindGroups_.find(identity.slotIndex, identity.generation);
    if (group == nullptr) {
      return fail(Err(GpuErrorType::InvalidHandle,
                      "Buffer range validation references a destroyed bind group"));
    }
    const auto entry =
        std::ranges::find(group->descriptor.entries, requirement.binding, &BindGroupEntry::binding);
    const BufferBinding* buffer = entry != group->descriptor.entries.end()
                                      ? std::get_if<BufferBinding>(&entry->resource)
                                      : nullptr;
    if (buffer == nullptr || buffer->sizeBytes < requirement.minSizeBytes) {
      return fail(Err(
          GpuErrorType::InvalidDescriptor,
          std::format(
              "{}: group {} binding {} requires at least {} buffer bytes; declared range has {}",
              operation, requirement.group, requirement.binding, requirement.minSizeBytes,
              buffer ? buffer->sizeBytes : 0)));
    }
  }
  return OkStatus();
}

Result<CommandEncoder::ResolvedBindGroup> CommandEncoder::validateBoundBindGroup(
    uint32_t index, std::string_view operation) {
  if (!boundBindGroups_[index]) {
    return Err(GpuErrorType::InvalidState,
               std::format("{}: the pipeline layout requires a bind group at index {} but none "
                           "is bound",
                           operation, index));
  }
  const BoundBindGroup& bound = *boundBindGroups_[index];
  if (bound.layoutIdentity != currentPipeline_->bindGroupLayoutIds[index]) {
    return Err(GpuErrorType::InvalidState,
               std::format("{}: the bind group at index {} was created against a different "
                           "layout than the pipeline expects",
                           operation, index));
  }
  const auto* group =
      device_->bindGroups_.find(bound.identity.slotIndex, bound.identity.generation);
  const auto* layout = device_->bindGroupLayouts_.find(bound.layoutIdentity.slotIndex,
                                                       bound.layoutIdentity.generation);
  if (group == nullptr || layout == nullptr) {
    return Err(GpuErrorType::InvalidHandle,
               std::format("{}: the bind group at index {} or its layout was destroyed", operation,
                           index));
  }
  for (const BindGroupEntry& entry : group->descriptor.entries) {
    if (Status status = revalidateBindGroupEntry(entry, operation, AttachmentAliasPolicy::Reject);
        status.hasError()) {
      return std::move(status).error();
    }
  }
  return ResolvedBindGroup{group, layout};
}

Result<RenderPassEncoder*> CommandEncoder::beginRenderPass(const RenderPassDescriptor& descriptor) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::None)) {
    return fail(std::move(*error)).error();
  }
  if (activePass_ != PassKind::None) {
    return fail(Err(GpuErrorType::InvalidState, "beginRenderPass: a pass is already active"))
        .error();
  }
  if (descriptor.colorAttachments.empty()) {
    return fail(Err(GpuErrorType::InvalidDescriptor,
                    "RenderPassDescriptor.colorAttachments is empty"))
        .error();
  }
  if (descriptor.colorAttachments.size() > kMaxColorAttachments) {
    return fail(Err(GpuErrorType::LimitExceeded,
                    std::format("RenderPassDescriptor has {} color attachments, exceeding "
                                "kMaxColorAttachments {}",
                                descriptor.colorAttachments.size(), kMaxColorAttachments)))
        .error();
  }

  Extent2d passExtent;
  std::vector<TextureFormat> attachmentFormats;
  attachmentFormats.reserve(descriptor.colorAttachments.size());
  std::vector<ResourceIdentity> seenTextures;
  seenTextures.reserve(descriptor.colorAttachments.size());
  for (size_t i = 0; i < descriptor.colorAttachments.size(); ++i) {
    const RenderPassColorAttachment& attachment = descriptor.colorAttachments[i];
    auto viewRecord =
        device_->resolve(device_->textureViews_, attachment.view, TextureViewTag::kName);
    if (viewRecord.hasError()) {
      return fail(std::move(viewRecord).error()).error();
    }

    const ResourceIdentity textureIdentity = viewRecord.result()->textureIdentity;
    for (const ResourceIdentity& seenTexture : seenTextures) {
      if (seenTexture == textureIdentity) {
        return fail(Err(GpuErrorType::InvalidDescriptor,
                        std::format(
                            "beginRenderPass: attachment {} texture viewed by \"{}\" appears in "
                            "multiple color attachments of the same pass",
                            i, viewRecord.result()->descriptor.label.str())))
            .error();
      }
    }
    seenTextures.push_back(textureIdentity);

    if (!IsKnownEnumValue(attachment.loadOp)) {
      return fail(Err(GpuErrorType::InvalidDescriptor,
                      std::format("beginRenderPass: attachment {} has an unknown loadOp value {}",
                                  i, static_cast<uint32_t>(attachment.loadOp))))
          .error();
    }
    if (!IsKnownEnumValue(attachment.storeOp)) {
      return fail(Err(GpuErrorType::InvalidDescriptor,
                      std::format("beginRenderPass: attachment {} has an unknown storeOp value {}",
                                  i, static_cast<uint32_t>(attachment.storeOp))))
          .error();
    }

    // Re-resolve the viewed texture so a view of a destroyed (or slot-reused) texture fails
    // closed here instead of aliasing another texture.
    auto viewedTexture = device_->resolveViewedTexture(*viewRecord.result());
    if (viewedTexture.hasError()) {
      return fail(std::move(viewedTexture).error()).error();
    }
    const TextureDescriptor& textureDescriptor = viewedTexture.result()->descriptor;
    attachmentFormats.push_back(textureDescriptor.format);

    if (!HasAllFlags(textureDescriptor.usage, TextureUsage::RenderAttachment)) {
      return fail(Err(GpuErrorType::UsageMismatch,
                      std::format("beginRenderPass: attachment {} view \"{}\" lacks the "
                                  "RenderAttachment usage",
                                  i, viewRecord.result()->descriptor.label.str())))
          .error();
    }
    for (double channel : attachment.clearColor) {
      if (!std::isfinite(channel)) {
        return fail(Err(GpuErrorType::InvalidDescriptor,
                        std::format("beginRenderPass: attachment {} clearColor is not finite", i)))
            .error();
      }
    }
    if (i == 0) {
      passExtent = textureDescriptor.size;
    } else if (!(textureDescriptor.size == passExtent)) {
      return fail(Err(GpuErrorType::InvalidDescriptor,
                      std::format("beginRenderPass: attachment {} extent {}x{} differs from "
                                  "attachment 0 extent {}x{}",
                                  i, textureDescriptor.size.width, textureDescriptor.size.height,
                                  passExtent.width, passExtent.height)))
          .error();
    }
  }

  activePass_ = PassKind::Render;
  passExtent_ = passExtent;
  passAttachmentFormats_ = std::move(attachmentFormats);
  resetPassBindings();
  passAttachmentTextures_ = std::move(seenTextures);
  commands_.push_back(BeginRenderPassCommand{descriptor});
  return &passEncoder_;
}

Status CommandEncoder::passSetPipeline(const RenderPipeline& pipeline) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Render)) {
    return fail(std::move(*error));
  }
  auto record = device_->resolve(device_->renderPipelines_, pipeline, RenderPipelineTag::kName);
  if (record.hasError()) {
    return fail(std::move(record).error());
  }

  // The pipeline's color targets must match the active pass's attachments in count and
  // per-index format. InvalidState (not UsageMismatch) by convention: like the draw-time bind
  // group / pipeline layout check, this is an incompatibility between a valid object and the
  // encoder's current state, whereas UsageMismatch is reserved for resources missing a usage
  // flag.
  const std::vector<ColorTargetState>& targets = record.result()->descriptor.fragment.targets;
  if (targets.size() != passAttachmentFormats_.size()) {
    return fail(
        Err(GpuErrorType::InvalidState,
            std::format("setPipeline: pipeline declares {} color targets but the pass has {} "
                        "attachments",
                        targets.size(), passAttachmentFormats_.size())));
  }
  for (size_t i = 0; i < targets.size(); ++i) {
    if (targets[i].format != passAttachmentFormats_[i]) {
      return fail(Err(GpuErrorType::InvalidState,
                      std::format("setPipeline: color target {} format does not match the pass "
                                  "attachment format ({} vs {})",
                                  i, TextureFormatName(targets[i].format),
                                  TextureFormatName(passAttachmentFormats_[i]))));
    }
  }

  currentPipeline_ =
      BoundPipeline{record.result()->descriptor.vertex.buffers, record.result()->bindGroupLayoutIds,
                    record.result()->descriptor.topology};
  currentPipeline_->bufferRequirements.assign(record.result()->bufferRequirements.begin(),
                                              record.result()->bufferRequirements.end());
  commands_.push_back(
      SetPipelineCommand{ResourceIdentity{pipeline.slotIndex(), pipeline.generation()}});
  return OkStatus();
}

Status CommandEncoder::passSetBindGroup(uint32_t index, const BindGroup& bindGroup) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::None)) {
    return fail(std::move(*error));
  }
  if (activePass_ == PassKind::None) {
    return fail(Err(GpuErrorType::InvalidState, "setBindGroup: no pass is active"));
  }
  if (index >= kMaxBindGroups) {
    return fail(Err(
        GpuErrorType::LimitExceeded,
        std::format("setBindGroup: index {} exceeds kMaxBindGroups {}", index, kMaxBindGroups)));
  }
  auto record = device_->resolve(device_->bindGroups_, bindGroup, BindGroupTag::kName);
  if (record.hasError()) {
    return fail(std::move(record).error());
  }

  // Re-resolve everything the group references: the layout it was created against (backends
  // read it at encode time) plus every entry buffer, texture view (and its texture), and
  // sampler. A dependency destroyed after createBindGroup - including slot reuse - must fail
  // closed here instead of reaching a backend.
  const Device::BindGroupLayoutRecord* layoutRecord = device_->bindGroupLayouts_.find(
      record.result()->layoutIdentity.slotIndex, record.result()->layoutIdentity.generation);
  if (layoutRecord == nullptr) {
    return fail(Err(GpuErrorType::InvalidHandle,
                    std::format("setBindGroup: bind group \"{}\" is stale; the layout it was "
                                "created against was destroyed (layout slot {})",
                                record.result()->descriptor.label.str(),
                                record.result()->layoutIdentity.slotIndex)));
  }
  for (const BindGroupEntry& entry : record.result()->descriptor.entries) {
    // Binding a group is not using it. A group bound at an index the eventual pipeline layout
    // does not declare, or replaced before the draw, never reaches the backend, so rejecting an
    // attachment alias here would fail sequences that are harmless. The draw and dispatch path
    // applies the check to exactly the groups the active pipeline uses.
    const Status entryStatus =
        revalidateBindGroupEntry(entry, "setBindGroup", AttachmentAliasPolicy::Ignore);
    if (entryStatus.hasError()) {
      return entryStatus;
    }
  }

  boundBindGroups_[index] = BoundBindGroup{{bindGroup.slotIndex(), bindGroup.generation()},
                                           record.result()->layoutIdentity};
  commands_.push_back(
      SetBindGroupCommand{index, ResourceIdentity{bindGroup.slotIndex(), bindGroup.generation()}});
  return OkStatus();
}

Status CommandEncoder::revalidateBindGroupEntry(const BindGroupEntry& entry,
                                                std::string_view operation,
                                                AttachmentAliasPolicy attachmentAlias) {
  if (const BufferBinding* bufferBinding = std::get_if<BufferBinding>(&entry.resource)) {
    auto bufferRecord =
        device_->resolve(device_->buffers_, bufferBinding->buffer, BufferTag::kName);
    if (bufferRecord.hasError()) {
      return fail(std::move(bufferRecord).error());
    }
  } else if (const TextureViewBinding* viewBinding =
                 std::get_if<TextureViewBinding>(&entry.resource)) {
    auto viewRecord =
        device_->resolve(device_->textureViews_, viewBinding->view, TextureViewTag::kName);
    if (viewRecord.hasError()) {
      return fail(std::move(viewRecord).error());
    }
    auto viewedTexture = device_->resolveViewedTexture(*viewRecord.result());
    if (viewedTexture.hasError()) {
      return fail(std::move(viewedTexture).error());
    }
    if (attachmentAlias == AttachmentAliasPolicy::Reject &&
        std::ranges::find(passAttachmentTextures_, viewRecord.result()->textureIdentity) !=
            passAttachmentTextures_.end()) {
      return fail(
          Err(GpuErrorType::UsageMismatch,
              std::format("{}: a texture binding aliases an active color attachment", operation)));
    }
  } else if (const SamplerBinding* samplerBinding = std::get_if<SamplerBinding>(&entry.resource)) {
    auto samplerRecord =
        device_->resolve(device_->samplers_, samplerBinding->sampler, SamplerTag::kName);
    if (samplerRecord.hasError()) {
      return fail(std::move(samplerRecord).error());
    }
  }
  return OkStatus();
}

Status CommandEncoder::passSetVertexBuffer(uint32_t slot, const Buffer& buffer,
                                           uint64_t offsetBytes) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Render)) {
    return fail(std::move(*error));
  }
  if (slot >= kMaxVertexBuffers) {
    return fail(Err(GpuErrorType::LimitExceeded,
                    std::format("setVertexBuffer: slot {} exceeds kMaxVertexBuffers {}", slot,
                                kMaxVertexBuffers)));
  }
  auto record = device_->resolve(device_->buffers_, buffer, BufferTag::kName);
  if (record.hasError()) {
    return fail(std::move(record).error());
  }
  if (!HasAllFlags(record.result()->descriptor.usage, BufferUsage::Vertex)) {
    return fail(Err(GpuErrorType::UsageMismatch,
                    std::format("setVertexBuffer: buffer \"{}\" lacks the Vertex usage",
                                record.result()->descriptor.label.str())));
  }
  if (offsetBytes > record.result()->descriptor.byteSize) {
    return fail(Err(GpuErrorType::OutOfBounds,
                    std::format("setVertexBuffer: offsetBytes {} exceeds buffer \"{}\" size {}",
                                offsetBytes, record.result()->descriptor.label.str(),
                                record.result()->descriptor.byteSize)));
  }

  boundVertexBuffers_[slot] =
      BoundVertexBuffer{buffer.slotIndex(), record.result()->descriptor.byteSize - offsetBytes};
  commands_.push_back(SetVertexBufferCommand{
      slot, ResourceIdentity{buffer.slotIndex(), buffer.generation()}, offsetBytes});
  return OkStatus();
}

Status CommandEncoder::passSetIndexBuffer(const Buffer& buffer, IndexFormat format,
                                          uint64_t offsetBytes) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Render)) {
    return fail(std::move(*error));
  }
  auto record = device_->resolve(device_->buffers_, buffer, BufferTag::kName);
  if (record.hasError()) {
    return fail(std::move(record).error());
  }
  if (!HasAllFlags(record.result()->descriptor.usage, BufferUsage::Index)) {
    return fail(Err(GpuErrorType::UsageMismatch,
                    std::format("setIndexBuffer: buffer \"{}\" lacks the Index usage",
                                record.result()->descriptor.label.str())));
  }
  if (!IsKnownEnumValue(format)) {
    return fail(
        Err(GpuErrorType::InvalidDescriptor,
            std::format("setIndexBuffer: unknown index format {}", static_cast<uint32_t>(format))));
  }
  if (!device_->supportsFullIndexRange(format)) {
    return fail(Err(GpuErrorType::Unsupported,
                    std::format("setIndexBuffer: this device cannot honor the full {} index range",
                                IndexFormatName(format))));
  }
  const uint32_t indexBytes = IndexFormatByteSize(format);
  if (offsetBytes % indexBytes != 0) {
    return fail(Err(GpuErrorType::InvalidDescriptor,
                    std::format("setIndexBuffer: offsetBytes {} is not a multiple of the {}-byte "
                                "index width",
                                offsetBytes, indexBytes)));
  }
  if (offsetBytes > record.result()->descriptor.byteSize) {
    return fail(Err(GpuErrorType::OutOfBounds,
                    std::format("setIndexBuffer: offsetBytes {} exceeds buffer \"{}\" size {}",
                                offsetBytes, record.result()->descriptor.label.str(),
                                record.result()->descriptor.byteSize)));
  }

  boundIndexBuffer_ = BoundIndexBuffer{format, record.result()->descriptor.byteSize - offsetBytes};
  commands_.push_back(SetIndexBufferCommand{
      ResourceIdentity{buffer.slotIndex(), buffer.generation()}, format, offsetBytes});
  return OkStatus();
}

Status CommandEncoder::passSetScissorRect(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Render)) {
    return fail(std::move(*error));
  }
  const std::optional<uint64_t> right = CheckedAdd(x, width);
  const std::optional<uint64_t> bottom = CheckedAdd(y, height);
  if (!right || *right > passExtent_.width || !bottom || *bottom > passExtent_.height) {
    return fail(Err(GpuErrorType::OutOfBounds,
                    std::format("setScissorRect: rect x={} y={} width={} height={} exceeds pass "
                                "extent {}x{}",
                                x, y, width, height, passExtent_.width, passExtent_.height)));
  }

  commands_.push_back(SetScissorRectCommand{x, y, width, height});
  return OkStatus();
}

Status CommandEncoder::passSetViewport(float x, float y, float width, float height, float minDepth,
                                       float maxDepth) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Render)) {
    return fail(std::move(*error));
  }
  const bool allFinite = std::isfinite(x) && std::isfinite(y) && std::isfinite(width) &&
                         std::isfinite(height) && std::isfinite(minDepth) &&
                         std::isfinite(maxDepth);
  if (!allFinite || width <= 0 || height <= 0 || minDepth < 0 || maxDepth > 1 ||
      minDepth > maxDepth) {
    return fail(Err(GpuErrorType::InvalidDescriptor,
                    std::format("setViewport: invalid viewport x={} y={} width={} height={} "
                                "minDepth={} maxDepth={}",
                                x, y, width, height, minDepth, maxDepth)));
  }

  commands_.push_back(SetViewportCommand{x, y, width, height, minDepth, maxDepth});
  return OkStatus();
}

Status CommandEncoder::passDraw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                                uint32_t firstInstance) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Render)) {
    return fail(std::move(*error));
  }
  if (!currentPipeline_) {
    return fail(Err(GpuErrorType::InvalidState, "draw: no pipeline is set"));
  }
  if (Status slots = validateVertexSlots("draw", firstVertex, vertexCount, firstInstance,
                                         instanceCount, /*checkVertexSlots=*/true);
      slots.hasError()) {
    return slots;
  }
  if (Status bindGroupStatus = validateBoundBindGroups("draw"); bindGroupStatus.hasError()) {
    return bindGroupStatus;
  }

  commands_.push_back(DrawCommand{vertexCount, instanceCount, firstVertex, firstInstance});
  return OkStatus();
}

Status CommandEncoder::passDrawIndexed(uint32_t indexCount, uint32_t instanceCount,
                                       uint32_t firstIndex, int32_t baseVertex,
                                       uint32_t firstInstance) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Render)) {
    return fail(std::move(*error));
  }
  if (!currentPipeline_) {
    return fail(Err(GpuErrorType::InvalidState, "drawIndexed: no pipeline is set"));
  }
  // Metal always restarts an indexed strip on the all-ones index, the Vulkan pipelines disable
  // restart, and the WebGPU adapter never declares a strip index format, so an indexed strip
  // would render differently per backend; refuse it rather than pick one behavior silently.
  if (currentPipeline_->topology != PrimitiveTopology::TriangleList) {
    return fail(Err(GpuErrorType::Unsupported,
                    std::format("drawIndexed: only TriangleList pipelines support indexed draws "
                                "(pipeline topology is {})",
                                PrimitiveTopologyName(currentPipeline_->topology))));
  }
  if (!boundIndexBuffer_) {
    return fail(Err(GpuErrorType::InvalidState, "drawIndexed: no index buffer is bound"));
  }
  const std::optional<uint64_t> lastIndex = CheckedAdd(firstIndex, indexCount);
  const std::optional<uint64_t> indexBytesNeeded =
      lastIndex ? CheckedMul(*lastIndex, IndexFormatByteSize(boundIndexBuffer_->format))
                : std::nullopt;
  if (!indexBytesNeeded || *indexBytesNeeded > boundIndexBuffer_->bytesAvailable) {
    return fail(Err(GpuErrorType::OutOfBounds,
                    std::format("drawIndexed: {} index range [{}, {}) overflows the bound index "
                                "buffer range ({} bytes available)",
                                IndexFormatName(boundIndexBuffer_->format), firstIndex,
                                lastIndex ? *lastIndex : 0, boundIndexBuffer_->bytesAvailable)));
  }
  if (Status slots = validateVertexSlots("drawIndexed", 0, 0, firstInstance, instanceCount,
                                         /*checkVertexSlots=*/false);
      slots.hasError()) {
    return slots;
  }
  if (Status bindGroupStatus = validateBoundBindGroups("drawIndexed"); bindGroupStatus.hasError()) {
    return bindGroupStatus;
  }

  commands_.push_back(
      DrawIndexedCommand{indexCount, instanceCount, firstIndex, baseVertex, firstInstance});
  return OkStatus();
}

Status CommandEncoder::validateVertexSlots(std::string_view operation, uint64_t firstVertex,
                                           uint64_t vertexCount, uint64_t firstInstance,
                                           uint64_t instanceCount, bool checkVertexSlots) {
  for (size_t slot = 0; slot < currentPipeline_->vertexBuffers.size(); ++slot) {
    const VertexBufferLayout& layout = currentPipeline_->vertexBuffers[slot];
    if (!boundVertexBuffers_[slot]) {
      return fail(Err(GpuErrorType::InvalidState,
                      std::format("{}: the pipeline requires a vertex buffer at slot {} but "
                                  "none is bound",
                                  operation, slot)));
    }
    const bool perVertex = layout.stepMode == VertexStepMode::Vertex;
    if (perVertex && !checkVertexSlots) {
      continue;
    }
    const uint64_t first = perVertex ? firstVertex : firstInstance;
    const uint64_t count = perVertex ? vertexCount : instanceCount;
    if (std::optional<GpuError> error = ValidateVertexBufferRange(
            operation, perVertex ? "vertex" : "instance", first, count, layout.strideBytes, slot,
            boundVertexBuffers_[slot]->bytesAvailable)) {
      return fail(std::move(*error));
    }
  }
  return OkStatus();
}

Status CommandEncoder::passEnd() {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Render)) {
    return fail(std::move(*error));
  }

  activePass_ = PassKind::None;
  resetPassBindings();
  commands_.push_back(EndRenderPassCommand{});
  return OkStatus();
}

Status CommandEncoder::copyTextureToBuffer(const TexelCopyTextureInfo& source,
                                           const Buffer& destination,
                                           const TexelCopyBufferLayout& destinationLayout,
                                           const Extent2d& copySize) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::None)) {
    return fail(std::move(*error));
  }
  if (activePass_ != PassKind::None) {
    return fail(Err(GpuErrorType::InvalidState, "copyTextureToBuffer: not allowed inside a pass"));
  }
  auto textureRecord = device_->resolve(device_->textures_, source.texture, TextureTag::kName);
  if (textureRecord.hasError()) {
    return fail(std::move(textureRecord).error());
  }
  auto bufferRecord = device_->resolve(device_->buffers_, destination, BufferTag::kName);
  if (bufferRecord.hasError()) {
    return fail(std::move(bufferRecord).error());
  }
  const TextureDescriptor& textureDescriptor = textureRecord.result()->descriptor;
  const BufferDescriptor& bufferDescriptor = bufferRecord.result()->descriptor;
  if (!HasAllFlags(textureDescriptor.usage, TextureUsage::CopySrc)) {
    return fail(Err(GpuErrorType::UsageMismatch,
                    std::format("copyTextureToBuffer: texture \"{}\" lacks the CopySrc usage",
                                textureDescriptor.label.str())));
  }
  if (!HasAllFlags(bufferDescriptor.usage, BufferUsage::CopyDst)) {
    return fail(Err(GpuErrorType::UsageMismatch,
                    std::format("copyTextureToBuffer: buffer \"{}\" lacks the CopyDst usage",
                                bufferDescriptor.label.str())));
  }
  if (copySize.width > textureDescriptor.size.width ||
      copySize.height > textureDescriptor.size.height) {
    return fail(
        Err(GpuErrorType::OutOfBounds,
            std::format("copyTextureToBuffer: copy size {}x{} exceeds texture \"{}\" size {}x{}",
                        copySize.width, copySize.height, textureDescriptor.label.str(),
                        textureDescriptor.size.width, textureDescriptor.size.height)));
  }
  Result<uint64_t> requiredEnd = ValidateTexelCopyInternal(
      destinationLayout, copySize, textureDescriptor.format, "copyTextureToBuffer");
  if (requiredEnd.hasError()) {
    return fail(std::move(requiredEnd).error());
  }
  if (requiredEnd.result() > bufferDescriptor.byteSize) {
    return fail(Err(GpuErrorType::OutOfBounds,
                    std::format("copyTextureToBuffer: layout requires {} bytes but buffer \"{}\" "
                                "has {} bytes",
                                requiredEnd.result(), bufferDescriptor.label.str(),
                                bufferDescriptor.byteSize)));
  }

  commands_.push_back(CopyTextureToBufferCommand{
      ResourceIdentity{source.texture.slotIndex(), source.texture.generation()},
      ResourceIdentity{destination.slotIndex(), destination.generation()}, destinationLayout,
      copySize});
  return OkStatus();
}

Status CommandEncoder::validateCopyTexturePair(const Texture& source, const Texture& destination,
                                               const TextureDescriptor& sourceDescriptor,
                                               const TextureDescriptor& destinationDescriptor) {
  // Source and destination must be different textures. WebGPU allows one texture to be both
  // operands when the two rectangles do not overlap, but deciding that needs an overlap test on
  // the origins, and a copy whose rectangles do overlap is undefined rather than diagnosable.
  // Rejecting every same-texture copy keeps the operation decidable from the handles alone; a
  // caller that wants to move a region within one texture copies through a scratch texture.
  if (source.slotIndex() == destination.slotIndex() &&
      source.generation() == destination.generation()) {
    return fail(Err(GpuErrorType::InvalidDescriptor,
                    std::format("copyTextureToTexture: source and destination are the same "
                                "texture \"{}\"",
                                sourceDescriptor.label.str())));
  }
  if (sourceDescriptor.format != destinationDescriptor.format) {
    return fail(Err(GpuErrorType::InvalidDescriptor,
                    std::format("copyTextureToTexture: source \"{}\" and destination \"{}\" have "
                                "different formats ({} vs {})",
                                sourceDescriptor.label.str(), destinationDescriptor.label.str(),
                                TextureFormatName(sourceDescriptor.format),
                                TextureFormatName(destinationDescriptor.format))));
  }
  if (!HasAllFlags(sourceDescriptor.usage, TextureUsage::CopySrc)) {
    return fail(Err(GpuErrorType::UsageMismatch,
                    std::format("copyTextureToTexture: texture \"{}\" lacks the CopySrc usage",
                                sourceDescriptor.label.str())));
  }
  if (!HasAllFlags(destinationDescriptor.usage, TextureUsage::CopyDst)) {
    return fail(Err(GpuErrorType::UsageMismatch,
                    std::format("copyTextureToTexture: texture \"{}\" lacks the CopyDst usage",
                                destinationDescriptor.label.str())));
  }
  return OkStatus();
}

Status CommandEncoder::validateCopyRectFits(std::string_view role, const Origin2d& origin,
                                            const Extent2d& copySize,
                                            const TextureDescriptor& descriptor) {
  // The origin is caller-supplied, so the far edge is computed in 64 bits: a near-UINT32_MAX
  // origin plus a large extent wraps in 32-bit arithmetic and would compare as in-bounds.
  const std::optional<uint64_t> right = CheckedAdd(uint64_t{origin.x}, uint64_t{copySize.width});
  const std::optional<uint64_t> bottom = CheckedAdd(uint64_t{origin.y}, uint64_t{copySize.height});
  if (!right || !bottom || *right > descriptor.size.width || *bottom > descriptor.size.height) {
    return fail(
        Err(GpuErrorType::OutOfBounds,
            std::format("copyTextureToTexture: {} rectangle {}x{} at ({}, {}) does not fit "
                        "{} \"{}\" size {}x{}",
                        role, copySize.width, copySize.height, origin.x, origin.y, role,
                        descriptor.label.str(), descriptor.size.width, descriptor.size.height)));
  }
  return OkStatus();
}

Status CommandEncoder::validateCopyExtent(const Extent2d& copySize, const Origin2d& sourceOrigin,
                                          const Origin2d& destinationOrigin,
                                          const TextureDescriptor& sourceDescriptor,
                                          const TextureDescriptor& destinationDescriptor) {
  if (copySize.width == 0 || copySize.height == 0) {
    return fail(Err(GpuErrorType::InvalidDescriptor,
                    std::format("copyTextureToTexture: copy size {}x{} has a zero dimension",
                                copySize.width, copySize.height)));
  }
  const Status sourceStatus =
      validateCopyRectFits("source", sourceOrigin, copySize, sourceDescriptor);
  if (sourceStatus.hasError()) {
    return sourceStatus;
  }
  return validateCopyRectFits("destination", destinationOrigin, copySize, destinationDescriptor);
}

Status CommandEncoder::copyTextureToTexture(const Texture& source, const Texture& destination,
                                            const Extent2d& copySize, const Origin2d& sourceOrigin,
                                            const Origin2d& destinationOrigin) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::None)) {
    return fail(std::move(*error));
  }
  if (activePass_ != PassKind::None) {
    return fail(Err(GpuErrorType::InvalidState, "copyTextureToTexture: not allowed inside a pass"));
  }
  auto sourceRecord = device_->resolve(device_->textures_, source, TextureTag::kName);
  if (sourceRecord.hasError()) {
    return fail(std::move(sourceRecord).error());
  }
  auto destinationRecord = device_->resolve(device_->textures_, destination, TextureTag::kName);
  if (destinationRecord.hasError()) {
    return fail(std::move(destinationRecord).error());
  }
  const TextureDescriptor& sourceDescriptor = sourceRecord.result()->descriptor;
  const TextureDescriptor& destinationDescriptor = destinationRecord.result()->descriptor;
  const Status pairStatus =
      validateCopyTexturePair(source, destination, sourceDescriptor, destinationDescriptor);
  if (pairStatus.hasError()) {
    return pairStatus;
  }
  const Status extentStatus = validateCopyExtent(copySize, sourceOrigin, destinationOrigin,
                                                 sourceDescriptor, destinationDescriptor);
  if (extentStatus.hasError()) {
    return extentStatus;
  }

  commands_.push_back(CopyTextureToTextureCommand{
      ResourceIdentity{source.slotIndex(), source.generation()},
      ResourceIdentity{destination.slotIndex(), destination.generation()}, copySize, sourceOrigin,
      destinationOrigin});
  return OkStatus();
}

Result<ComputePassEncoder*> CommandEncoder::beginComputePass(
    const ComputePassDescriptor& descriptor) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::None)) {
    return fail(std::move(*error)).error();
  }
  if (activePass_ != PassKind::None) {
    return fail(Err(GpuErrorType::InvalidState, "beginComputePass: a pass is already active"))
        .error();
  }

  activePass_ = PassKind::Compute;
  resetPassBindings();
  commands_.push_back(BeginComputePassCommand{descriptor});
  return &computePassEncoder_;
}

Status CommandEncoder::computePassSetPipeline(const ComputePipeline& pipeline) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Compute)) {
    return fail(std::move(*error));
  }
  auto record = device_->resolve(device_->computePipelines_, pipeline, ComputePipelineTag::kName);
  if (record.hasError()) {
    return fail(std::move(record).error());
  }

  currentPipeline_ = BoundPipeline{{}, record.result()->bindGroupLayoutIds};
  currentPipeline_->bufferRequirements.assign(record.result()->bufferRequirements.begin(),
                                              record.result()->bufferRequirements.end());
  commands_.push_back(
      SetComputePipelineCommand{ResourceIdentity{pipeline.slotIndex(), pipeline.generation()}});
  return OkStatus();
}

Status CommandEncoder::computePassDispatch(uint32_t workgroupCountX, uint32_t workgroupCountY,
                                           uint32_t workgroupCountZ) {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Compute)) {
    return fail(std::move(*error));
  }
  if (!currentPipeline_) {
    return fail(Err(GpuErrorType::InvalidState, "dispatchWorkgroups: no pipeline is set"));
  }
  // A zero count is rejected rather than treated as a no-op: Metal's threadgroup grid must be
  // non-degenerate, so accepting it here would diverge across backends.
  if (workgroupCountX == 0 || workgroupCountY == 0 || workgroupCountZ == 0) {
    return fail(Err(GpuErrorType::InvalidDescriptor,
                    std::format("dispatchWorkgroups: workgroup count {}x{}x{} has a zero "
                                "dimension",
                                workgroupCountX, workgroupCountY, workgroupCountZ)));
  }
  if (workgroupCountX > kMaxComputeWorkgroupsPerDimension ||
      workgroupCountY > kMaxComputeWorkgroupsPerDimension ||
      workgroupCountZ > kMaxComputeWorkgroupsPerDimension) {
    return fail(Err(GpuErrorType::LimitExceeded,
                    std::format("dispatchWorkgroups: workgroup count {}x{}x{} exceeds "
                                "kMaxComputeWorkgroupsPerDimension {}",
                                workgroupCountX, workgroupCountY, workgroupCountZ,
                                kMaxComputeWorkgroupsPerDimension)));
  }
  if (Status bindGroupStatus = validateBoundBindGroups("dispatchWorkgroups");
      bindGroupStatus.hasError()) {
    return bindGroupStatus;
  }

  commands_.push_back(DispatchWorkgroupsCommand{workgroupCountX, workgroupCountY, workgroupCountZ});
  return OkStatus();
}

Status CommandEncoder::computePassEnd() {
  DONNER_GPU_ENCODER_ENTRY();
  if (std::optional<GpuError> error = checkRecordable(PassKind::Compute)) {
    return fail(std::move(*error));
  }

  activePass_ = PassKind::None;
  resetPassBindings();
  commands_.push_back(EndComputePassCommand{});
  return OkStatus();
}

Result<CommandBuffer> CommandEncoder::finish() {
  DONNER_GPU_ENCODER_ENTRY();
  if (firstError_) {
    return *firstError_;
  }
  if (finished_) {
    return Err(GpuErrorType::InvalidState, "finish: encoder already finished");
  }
  if (activePass_ != PassKind::None) {
    return fail(Err(GpuErrorType::InvalidState, "finish: a pass is still active")).error();
  }

  finished_ = true;
  return device_->registerCommandBuffer(std::move(commands_));
}

}  // namespace donner::gpu
