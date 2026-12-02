#pragma once
/// @file
/// \c donner::gpu::CommandEncoder, \c donner::gpu::RenderPassEncoder, and
/// \c donner::gpu::ComputePassEncoder - fail-closed command recording.

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "donner/base/SmallVector.h"
#include "donner/gpu/Commands.h"
#include "donner/gpu/Device.h"
#include "donner/gpu/GpuLimits.h"
#include "donner/gpu/GpuResult.h"

namespace donner::gpu {

class CommandEncoder;

/// Which kind of pass a \ref donner::gpu::CommandEncoder "CommandEncoder" currently has open.
enum class PassKind : uint8_t {
  None,     //!< No pass is active; copies and pass begins are allowed.
  Render,   //!< A render pass is active.
  Compute,  //!< A compute pass is active.
};

/**
 * Encodes commands inside an active render pass. Obtained from
 * \ref CommandEncoder::beginRenderPass; owned by the encoder and valid until the encoder is
 * destroyed (operations after \ref end fail with \ref GpuErrorType::InvalidState).
 */
class RenderPassEncoder {
public:
  RenderPassEncoder(const RenderPassEncoder&) = delete;
  RenderPassEncoder& operator=(const RenderPassEncoder&) = delete;
  RenderPassEncoder(RenderPassEncoder&&) = delete;
  RenderPassEncoder& operator=(RenderPassEncoder&&) = delete;

  /**
   * Sets the active render pipeline.
   *
   * @param pipeline Pipeline to bind; must be a live handle of the encoder's device.
   */
  Status setPipeline(const RenderPipeline& pipeline);

  /**
   * Binds \p bindGroup at \p index. Compatibility with the active pipeline's layout is checked
   * at \ref draw time, so bind groups may be set before the pipeline.
   *
   * @param index Bind group index; must be below \ref kMaxBindGroups.
   * @param bindGroup Bind group to bind; must be a live handle of the encoder's device.
   */
  Status setBindGroup(uint32_t index, const BindGroup& bindGroup);

  /**
   * Binds \p buffer as the vertex buffer for \p slot.
   *
   * @param slot Vertex buffer slot; must be below \ref kMaxVertexBuffers.
   * @param buffer Buffer to bind; needs \ref BufferUsage::Vertex.
   * @param offsetBytes Byte offset of the first element; must be within the buffer.
   */
  Status setVertexBuffer(uint32_t slot, const Buffer& buffer, uint64_t offsetBytes = 0);

  /**
   * Binds \p buffer as the index buffer for subsequent \ref drawIndexed calls. The bound range
   * runs from \p offsetBytes to the end of the buffer; binding exactly at the end is allowed and
   * yields an empty range. Rebinding replaces the format and range for later draws only, and the
   * binding does not survive \ref end.
   *
   * Fails closed with \ref GpuErrorType::Unsupported when the device cannot honor the full
   * unsigned range of \p format (see `Device::supportsFullIndexRange`), so a 32-bit index that a
   * driver would silently truncate is refused before any GPU work is recorded.
   *
   * @param buffer Buffer to bind; needs \ref BufferUsage::Index and must be a live handle of the
   *   encoder's device.
   * @param format Width of each index.
   * @param offsetBytes Byte offset of the first index; must be a multiple of the index width and
   *   within the buffer.
   */
  Status setIndexBuffer(const Buffer& buffer, IndexFormat format, uint64_t offsetBytes = 0);

  /**
   * Sets the scissor rectangle. The rectangle must fit inside the pass attachment extent.
   *
   * @param x Left edge in pixels.
   * @param y Top edge in pixels.
   * @param width Width in pixels.
   * @param height Height in pixels.
   */
  Status setScissorRect(uint32_t x, uint32_t y, uint32_t width, uint32_t height);

  /**
   * Sets the viewport. All values must be finite, with positive extent and
   * `0 <= minDepth <= maxDepth <= 1`.
   *
   * @param x Left edge in pixels.
   * @param y Top edge in pixels.
   * @param width Width in pixels.
   * @param height Height in pixels.
   * @param minDepth Minimum depth of the viewport range.
   * @param maxDepth Maximum depth of the viewport range.
   */
  Status setViewport(float x, float y, float width, float height, float minDepth, float maxDepth);

  /**
   * Records a draw. Fails closed unless a pipeline is set, every vertex buffer slot the pipeline
   * declares is bound with enough bytes for the drawn range (checked arithmetic), and every bind
   * group index the pipeline layout declares holds a bind group created against the same layout.
   *
   * @param vertexCount Number of vertices.
   * @param instanceCount Number of instances.
   * @param firstVertex First vertex index.
   * @param firstInstance First instance index.
   */
  Status draw(uint32_t vertexCount, uint32_t instanceCount = 1, uint32_t firstVertex = 0,
              uint32_t firstInstance = 0);

  /**
   * Records an indexed draw. For each of the \p indexCount indices starting at \p firstIndex in
   * the bound index range, vertex-stepped attributes fetch element `baseVertex + index value` and
   * instance-stepped attributes fetch element `firstInstance + instance`; the vertex stage sees
   * the same sums as `vertex_index` and `instance_index`.
   *
   * Fails closed unless a \ref PrimitiveTopology::TriangleList pipeline is set (strips would
   * need primitive-restart semantics the backends do not share, so they are refused with
   * \ref GpuErrorType::Unsupported), an index buffer is bound, the index range
   * `(firstIndex + indexCount) * indexWidth` fits the bound range (checked 64-bit arithmetic),
   * every declared vertex slot is bound, every instance-stepped slot covers
   * `firstInstance + instanceCount` elements, and every bind group index the pipeline layout
   * declares holds a group created against that layout.
   *
   * Vertex-stepped ranges are NOT validated here: the element reached is `baseVertex + index
   * value`, and index values live in GPU memory. Keeping every `baseVertex + value` inside the
   * bound vertex buffers is the caller's responsibility; what an out-of-range vertex fetch
   * returns, and whether the backend reports it, is backend-dependent and outside this contract.
   *
   * A zero \p indexCount or \p instanceCount is recorded like `draw` records zero counts; the
   * range checks still apply and backends issue no native draw for it.
   *
   * @param indexCount Number of indices read.
   * @param instanceCount Number of instances.
   * @param firstIndex First index read, relative to the bound offset.
   * @param baseVertex Signed value added to every index value before the vertex fetch.
   * @param firstInstance First instance index.
   */
  Status drawIndexed(uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0,
                     int32_t baseVertex = 0, uint32_t firstInstance = 0);

  /// Ends the render pass. Further pass operations fail with
  /// \ref GpuErrorType::InvalidState until a new pass begins.
  Status end();

private:
  friend class CommandEncoder;

  /// Constructs the pass encoder owned by \p encoder.
  /// @param encoder Owning command encoder.
  explicit RenderPassEncoder(CommandEncoder& encoder) : encoder_(&encoder) {}

  CommandEncoder* encoder_;
};

/**
 * Encodes commands inside an active compute pass. Obtained from
 * \ref CommandEncoder::beginComputePass; owned by the encoder and valid until the encoder is
 * destroyed (operations after \ref end fail with \ref GpuErrorType::InvalidState).
 */
class ComputePassEncoder {
public:
  ComputePassEncoder(const ComputePassEncoder&) = delete;
  ComputePassEncoder& operator=(const ComputePassEncoder&) = delete;
  ComputePassEncoder(ComputePassEncoder&&) = delete;
  ComputePassEncoder& operator=(ComputePassEncoder&&) = delete;

  /**
   * Sets the active compute pipeline.
   *
   * @param pipeline Pipeline to bind; must be a live handle of the encoder's device.
   */
  Status setPipeline(const ComputePipeline& pipeline);

  /**
   * Binds \p bindGroup at \p index. Compatibility with the active pipeline's layout is checked
   * at \ref dispatchWorkgroups time, so bind groups may be set before the pipeline.
   *
   * @param index Bind group index; must be below \ref kMaxBindGroups.
   * @param bindGroup Bind group to bind; must be a live handle of the encoder's device.
   */
  Status setBindGroup(uint32_t index, const BindGroup& bindGroup);

  /**
   * Records a dispatch. Fails closed unless a pipeline is set, every bind group index the
   * pipeline layout declares holds a bind group created against the same layout, and every
   * workgroup count is nonzero and within \ref kMaxComputeWorkgroupsPerDimension.
   *
   * @param workgroupCountX Workgroups along X.
   * @param workgroupCountY Workgroups along Y.
   * @param workgroupCountZ Workgroups along Z.
   */
  Status dispatchWorkgroups(uint32_t workgroupCountX, uint32_t workgroupCountY = 1,
                            uint32_t workgroupCountZ = 1);

  /// Ends the compute pass. Further pass operations fail with
  /// \ref GpuErrorType::InvalidState until a new pass begins.
  Status end();

private:
  friend class CommandEncoder;

  /// Constructs the pass encoder owned by \p encoder.
  /// @param encoder Owning command encoder.
  explicit ComputePassEncoder(CommandEncoder& encoder) : encoder_(&encoder) {}

  CommandEncoder* encoder_;
};

/**
 * Records and validates GPU commands for one command buffer.
 *
 * The encoder is a fail-closed state machine: every operation validates handle liveness, device
 * identity, usage flags, bounds, and pass state before recording. The first error latches and
 * poisons the encoder - every subsequent operation, including \ref finish, returns that first
 * error - so a failure cannot be silently skipped and the root cause is always the reported
 * error. Obtain encoders via `Device::createCommandEncoder`; the encoder must not outlive its
 * device.
 *
 * Commands record full (slot, generation) resource identities, and `Device::submit` re-validates
 * every one, so destroying a resource between recording and submission fails closed at submit.
 */
class CommandEncoder {
public:
  CommandEncoder(const CommandEncoder&) = delete;
  CommandEncoder& operator=(const CommandEncoder&) = delete;
  CommandEncoder(CommandEncoder&&) = delete;
  CommandEncoder& operator=(CommandEncoder&&) = delete;
  /// Destructor. Discards recorded commands unless \ref finish transferred them.
  ~CommandEncoder() = default;

  /**
   * Begins a render pass and returns its pass encoder. Fails with
   * \ref GpuErrorType::InvalidState if a pass is already active. Attachment views must be live,
   * share one extent, and their textures need \ref TextureUsage::RenderAttachment.
   *
   * The returned pointer is owned by this encoder and remains valid until the encoder is
   * destroyed.
   *
   * @param descriptor Validated render pass descriptor.
   */
  Result<RenderPassEncoder*> beginRenderPass(const RenderPassDescriptor& descriptor);

  /**
   * Begins a compute pass and returns its pass encoder. Fails with
   * \ref GpuErrorType::InvalidState if a pass is already active.
   *
   * The returned pointer is owned by this encoder and remains valid until the encoder is
   * destroyed.
   *
   * @param descriptor Validated compute pass descriptor.
   */
  Result<ComputePassEncoder*> beginComputePass(const ComputePassDescriptor& descriptor);

  /**
   * Records a texture-to-buffer copy (readback staging). Not allowed inside a render pass.
   * \p destinationLayout must be 256-aligned and cover \p copySize, \p copySize must fit in the
   * source texture, and the described rows must fit in \p destination (checked arithmetic).
   *
   * @param source Source texture; needs \ref TextureUsage::CopySrc.
   * @param destination Destination buffer; needs \ref BufferUsage::CopyDst.
   * @param destinationLayout Row layout in the destination buffer.
   * @param copySize Copy extent in texels.
   */
  Status copyTextureToBuffer(const TexelCopyTextureInfo& source, const Buffer& destination,
                             const TexelCopyBufferLayout& destinationLayout,
                             const Extent2d& copySize);

  /**
   * Records a texture-to-texture copy of a \p copySize rectangle, read from \p sourceOrigin and
   * written at \p destinationOrigin. Both origins default to texel (0, 0), which is the
   * whole-rect copy convention this operation had before sub-rectangle copies existed, so an
   * existing call keeps its meaning.
   *
   * Not allowed inside a pass. Both textures must be live handles of this device and share one
   * \ref TextureFormat, \p source needs \ref TextureUsage::CopySrc, \p destination needs
   * \ref TextureUsage::CopyDst, \p copySize must be nonzero, and each origin plus \p copySize
   * must fit inside its texture's extent.
   *
   * @param source Source texture; needs \ref TextureUsage::CopySrc.
   * @param destination Destination texture; needs \ref TextureUsage::CopyDst.
   * @param copySize Copy extent in texels.
   * @param sourceOrigin Top-left texel of the source rectangle.
   * @param destinationOrigin Top-left texel of the destination rectangle.
   */
  Status copyTextureToTexture(const Texture& source, const Texture& destination,
                              const Extent2d& copySize, const Origin2d& sourceOrigin = {},
                              const Origin2d& destinationOrigin = {});

  /**
   * Finishes recording and registers the command buffer with the device. Fails with the first
   * recorded error if any operation failed, or with \ref GpuErrorType::InvalidState if a pass is
   * still active or the encoder already finished.
   */
  Result<CommandBuffer> finish();

  /// Number of commands recorded so far; zero until the first operation records one, and frozen
  /// once \ref finish has transferred them. A caller that splits its work across command buffers
  /// reads it to tell an encoder with nothing in it from one worth finishing.
  size_t recordedCommandCount() const {
    const auto exclusiveUseScope = device_->enterExclusiveUse("CommandEncoder", __func__);
    return commands_.size();
  }

private:
  friend class Device;
  friend class RenderPassEncoder;
  friend class ComputePassEncoder;

  /// Constructs an encoder recording against \p device.
  /// @param device Owning device; must outlive the encoder.
  explicit CommandEncoder(Device& device)
      : device_(&device), passEncoder_(*this), computePassEncoder_(*this) {}

  /// Draw-time validation state for the active pipeline.
  struct BoundPipeline {
    std::vector<VertexBufferLayout> vertexBuffers;                 //!< Declared vertex layouts.
    std::vector<ResourceIdentity> bindGroupLayoutIds;              //!< Required group layouts.
    PrimitiveTopology topology = PrimitiveTopology::TriangleList;  //!< Declared topology.

    /// Inline range requirements retained when a pipeline is selected. Sized for one group's
    /// worth of bindings, which covers every pipeline this runtime accepts today; a pipeline
    /// that declared bindings across more groups spills to the heap once at setPipeline rather
    /// than carrying kMaxBindGroups * kMaxBindings inline in every encoder.
    SmallVector<Device::PipelineBufferRequirement, kMaxBindings> bufferRequirements;
  };
  /// Draw-time validation state for one bound vertex buffer slot.
  struct BoundVertexBuffer {
    uint32_t bufferSlot = 0;      //!< Buffer slot index.
    uint64_t bytesAvailable = 0;  //!< Bytes from the bound offset to the end of the buffer.
  };
  /// Draw-time validation state for the bound index buffer.
  struct BoundIndexBuffer {
    IndexFormat format = IndexFormat::Uint16;  //!< Width of each index.
    uint64_t bytesAvailable = 0;  //!< Bytes from the bound offset to the end of the buffer.
  };
  /// Draw-time validation state for one bound bind group index.
  struct BoundBindGroup {
    ResourceIdentity identity;        //!< Bound group slot and generation.
    ResourceIdentity layoutIdentity;  //!< Layout the group was created against.
  };

  /// Latches \p error (first error wins, poisoning the encoder) and returns the latched error.
  /// @param error Error to latch.
  Status fail(GpuError&& error);

  /// Returns the poisoned/finished-state error common to all operations, if any.
  /// @param requiredPass Pass kind the operation needs open, or \ref PassKind::None when the
  ///   operation only requires a usable encoder.
  std::optional<GpuError> checkRecordable(PassKind requiredPass);

  /// Revalidates the bound groups at use time, shared by draw and dispatch. Verifies that every
  /// bind group index the bound pipeline layout declares holds a live group created against that
  /// layout, re-resolves every entry of those groups so a destroyed or recycled resource fails
  /// here rather than during backend encoding, and rejects one texture reached as both a sampled
  /// and a storage-write binding across the groups the active pipeline uses.
  ///
  /// Then validates that every buffer range the active pipeline declared a minimum size for is
  /// at least that large at the moment it is used.
  ///
  /// This runs per draw rather than only at setBindGroup because a resource can be destroyed
  /// between binding and use without changing any group's identity, which is the case the
  /// generation check exists to catch. It therefore cannot be cached across draws.
  /// @param operation Operation name for diagnostics, e.g. `"draw"`.
  Status validateBoundBindGroups(std::string_view operation);

  /// One bound group and the layout it was created against, both resolved and revalidated.
  struct ResolvedBindGroup {
    const Device::BindGroupRecord* group = nullptr;         //!< Live bind group record.
    const Device::BindGroupLayoutRecord* layout = nullptr;  //!< Layout it was created against.
  };

  /// Revalidates one required group for this draw or dispatch: the group and its layout are still
  /// live, the layout is the one the pipeline expects, and every entry still resolves. Returns
  /// both records so the caller does not look the layout up a second time. They remain live for
  /// the rest of the validation under the device's thread affinity.
  /// @param index Required group index. @param operation Operation name for diagnostics.
  Result<ResolvedBindGroup> validateBoundBindGroup(uint32_t index, std::string_view operation);

  /// Checks active declared buffer ranges after group and resource lifetime validation.
  /// @param operation Draw or dispatch name for the diagnostic.
  Status validateBoundBufferRanges(std::string_view operation);

  /// Resets the per-pass binding state a begin or end transitions through.
  void resetPassBindings();

  /// Whether a re-resolution also rejects a texture that aliases an active color attachment.
  /// Only an operation that uses the group applies the check; binding one does not.
  enum class AttachmentAliasPolicy {
    Ignore,  //!< Re-resolve only. Used when a group is bound.
    Reject,  //!< Also reject an alias with an active color attachment. Used at draw and dispatch.
  };

  /// Re-resolves the resource one bind group entry references, failing closed when it was
  /// destroyed after the group was created.
  /// @param entry Entry to re-resolve.
  /// @param operation Operation name for diagnostics, e.g. `"draw"` or `"setBindGroup"`.
  /// @param attachmentAlias Whether to also reject an active color-attachment alias.
  Status revalidateBindGroupEntry(const BindGroupEntry& entry, std::string_view operation,
                                  AttachmentAliasPolicy attachmentAlias);

  /// Validates that a texture-to-texture copy's operands are distinct, share a format, and carry
  /// the CopySrc / CopyDst usages.
  /// @param source Source texture handle.
  /// @param destination Destination texture handle.
  /// @param sourceDescriptor Descriptor the source was created with.
  /// @param destinationDescriptor Descriptor the destination was created with.
  Status validateCopyTexturePair(const Texture& source, const Texture& destination,
                                 const TextureDescriptor& sourceDescriptor,
                                 const TextureDescriptor& destinationDescriptor);

  /// Validates that a texture-to-texture copy's extent is non-degenerate and that each operand's
  /// origin-plus-extent rectangle fits inside that operand.
  /// @param copySize Copy extent in texels.
  /// @param sourceOrigin Top-left texel of the source rectangle.
  /// @param destinationOrigin Top-left texel of the destination rectangle.
  /// @param sourceDescriptor Descriptor the source was created with.
  /// @param destinationDescriptor Descriptor the destination was created with.
  Status validateCopyExtent(const Extent2d& copySize, const Origin2d& sourceOrigin,
                            const Origin2d& destinationOrigin,
                            const TextureDescriptor& sourceDescriptor,
                            const TextureDescriptor& destinationDescriptor);

  /// Validates that one operand's origin-plus-extent rectangle fits inside its texture, reported
  /// against \p role so a diagnostic names which side of the copy was out of bounds.
  /// @param role Operand name for the diagnostic, "source" or "destination".
  /// @param origin Top-left texel of that operand's rectangle.
  /// @param copySize Copy extent in texels.
  /// @param descriptor Descriptor that operand was created with.
  Status validateCopyRectFits(std::string_view role, const Origin2d& origin,
                              const Extent2d& copySize, const TextureDescriptor& descriptor);

  // RenderPassEncoder forwards to these.
  Status passSetPipeline(const RenderPipeline& pipeline);
  Status passSetBindGroup(uint32_t index, const BindGroup& bindGroup);
  Status passSetVertexBuffer(uint32_t slot, const Buffer& buffer, uint64_t offsetBytes);
  Status passSetIndexBuffer(const Buffer& buffer, IndexFormat format, uint64_t offsetBytes);
  Status passSetScissorRect(uint32_t x, uint32_t y, uint32_t width, uint32_t height);
  Status passSetViewport(float x, float y, float width, float height, float minDepth,
                         float maxDepth);
  Status passDraw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                  uint32_t firstInstance);
  Status passDrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
                         int32_t baseVertex, uint32_t firstInstance);
  Status passEnd();

  /// Shared by draw and drawIndexed: every declared vertex slot is bound, and each slot whose
  /// range is knowable from the call alone covers `[first, first + count)` elements. For
  /// \p checkVertexSlots false only instance-stepped slots are ranged, because an indexed draw's
  /// vertex range depends on index values the host never reads.
  /// @param operation Operation name for diagnostics.
  /// @param firstVertex First vertex, used for vertex-stepped slots.
  /// @param vertexCount Vertex count, used for vertex-stepped slots.
  /// @param firstInstance First instance, used for instance-stepped slots.
  /// @param instanceCount Instance count, used for instance-stepped slots.
  /// @param checkVertexSlots Whether vertex-stepped slots are range-checked.
  Status validateVertexSlots(std::string_view operation, uint64_t firstVertex, uint64_t vertexCount,
                             uint64_t firstInstance, uint64_t instanceCount, bool checkVertexSlots);

  // ComputePassEncoder forwards to these.
  Status computePassSetPipeline(const ComputePipeline& pipeline);
  Status computePassDispatch(uint32_t workgroupCountX, uint32_t workgroupCountY,
                             uint32_t workgroupCountZ);
  Status computePassEnd();

  Device* device_;
  RenderPassEncoder passEncoder_;
  ComputePassEncoder computePassEncoder_;
  std::vector<Command> commands_;
  std::optional<GpuError> firstError_;
  PassKind activePass_ = PassKind::None;
  bool finished_ = false;

  Extent2d passExtent_;
  std::vector<TextureFormat> passAttachmentFormats_;
  std::vector<ResourceIdentity> passAttachmentTextures_;
  std::optional<BoundPipeline> currentPipeline_;
  std::array<std::optional<BoundVertexBuffer>, kMaxVertexBuffers> boundVertexBuffers_;
  std::optional<BoundIndexBuffer> boundIndexBuffer_;
  std::array<std::optional<BoundBindGroup>, kMaxBindGroups> boundBindGroups_;

  /// Reused across draws so the per-draw texture-role check does not allocate. Cleared at the
  /// start of every validation; capacity is retained for the rest of the encoder's life.
  SmallVector<Device::BoundTextureBinding, kMaxBindings> sampledTextureScratch_;
  SmallVector<Device::BoundTextureBinding, kMaxBindings> storageTextureScratch_;
};

}  // namespace donner::gpu
