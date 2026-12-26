#pragma once
/// @file
/// Geode GPU implementation of \ref donner::svg::RendererInterface.
///
/// Geode uses native Metal on macOS, native Vulkan on Linux and the browser GPU runtime in
/// WebAssembly, with the Slug algorithm for resolution-independent vector rasterization. It can
/// create a headless device or render over a selected shared GPU root.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Transform.h"
#include "donner/base/Utils.h"
#include "donner/gpu/Descriptors.h"
#include "donner/gpu/Handles.h"
#include "donner/gpu/TextureExport.h"
#include "donner/svg/renderer/GeodeHostTexture.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/geode/GeodeCounters.h"
#include "donner/svg/renderer/geode/GeodeGpuWait.h"

namespace donner::geode {
class GeodeDevice;
class GeodePipeline;
class GeoEncoder;
}  // namespace donner::geode

namespace donner::svg {

class SVGDocument;

/**
 * GPU runtime texture snapshot exported by \ref RendererGeode.
 *
 * The snapshot keeps the backing \ref geode::GeodeDevice and texture alive so
 * editor presentation code can sample the texture after the renderer has moved
 * on to a later frame.
 *
 * The snapshot is also the single owner for host-uploaded CPU bitmaps that
 * presentation code wants to draw through Geode. Those uploads keep an
 * oversized backing allocation so a resized payload can reuse the texture, so
 * \ref dimensions() reports the valid content extent rather than the
 * allocation, and \ref alphaType() reports the uploaded pixel format.
 */
class RendererGeodeTextureSnapshot final : public RendererTextureSnapshot {
public:
  /// Constructs an empty snapshot, naming nothing.
  RendererGeodeTextureSnapshot() = default;

  /**
   * Takes over a target the runtime allocated, so the snapshot keeps it alive after the renderer
   * has let go of it.
   *
   * Failure returns an empty snapshot (`isValid() == false`) and leaves the caller's handle
   * unchanged. Validation uses the owning device and the texture's actual backing descriptor.
   * External registrations are rejected because they do not own their backing allocation.
   *
   * @param device Device the texture belongs to.
   * @param texture Runtime texture handle, consumed only after validation succeeds.
   * @param dimensions Texture dimensions in pixels.
   * @param format Texel format.
   * @param alphaType Alpha interpretation of the stored pixels.
   */
  static RendererGeodeTextureSnapshot AdoptRuntimeTexture(
      std::shared_ptr<geode::GeodeDevice> device, gpu::Texture&& texture, Vector2i dimensions,
      gpu::TextureFormat format, AlphaType alphaType);

  ~RendererGeodeTextureSnapshot() override;

  RendererGeodeTextureSnapshot(const RendererGeodeTextureSnapshot&) = delete;
  RendererGeodeTextureSnapshot& operator=(const RendererGeodeTextureSnapshot&) = delete;

  /// Construct by moving another instance's state.
  /// @param other Source object.
  RendererGeodeTextureSnapshot(RendererGeodeTextureSnapshot&& other) noexcept;

  /// Replace this object's state by moving another instance.
  /// @param other Source object.
  /// @return This object after the move.
  RendererGeodeTextureSnapshot& operator=(RendererGeodeTextureSnapshot&& other) noexcept;

  [[nodiscard]] RendererTextureSnapshotBackend backend() const override {
    return RendererTextureSnapshotBackend::Geode;
  }
  /// Whether the snapshot names valid content in a backing allocation.
  [[nodiscard]] bool isValid() const;
  /// Runtime identity of the texture this snapshot names, or null when it names nothing.
  /// The returned handle borrows this snapshot's lifetime and must never be consumed.
  [[nodiscard]] const gpu::Texture* runtimeTexture() const UTILS_LIFETIME_BOUND;
  /// The export another context registers this snapshot's texture through, taken on the
  /// producer's thread when the snapshot was adopted, or null when the snapshot only borrows a
  /// producer's frame target or its backend cannot share textures. Registering it never touches
  /// the producing device, so a consumer on any thread may use it.
  [[nodiscard]] const gpu::TextureExport* textureExport() const UTILS_LIFETIME_BOUND;
  /// Identity of the runtime device the named texture belongs to, or zero when this snapshot
  /// names nothing.
  [[nodiscard]] uint64_t deviceId() const;
  /// Actual allocation extent; content may use a smaller prefix.
  [[nodiscard]] Vector2i allocationDimensions() const { return allocationDimensions_; }
  /// Runtime format, if the backend format has a supported runtime representation.
  [[nodiscard]] std::optional<gpu::TextureFormat> runtimeFormat() const { return runtimeFormat_; }
  /// Takes the owning device's name for this snapshot's texture out of the snapshot, so a test can
  /// present a snapshot that no longer names what its backend handles point at. The caller becomes
  /// the owner of the returned handle and keeps the texture alive.
  [[nodiscard]] gpu::Texture takeRuntimeRegistrationForTesting();
  /// Valid content extent in device pixels, anchored at the texture origin. Sampling and
  /// readback are confined to this region even when the backing texture is larger.
  [[nodiscard]] Vector2i dimensions() const override { return dimensions_; }
  [[nodiscard]] AlphaType alphaType() const override { return alphaType_; }
  [[nodiscard]] RendererBitmap takeSnapshot() const override;

  /**
   * Captures a CPU-readable copy of this texture, as \ref takeSnapshot does, but gives up when
   * \p shouldCancel returns true. It is polled while the capture waits for the device's readback
   * context and while that context waits for the copy and its mapping, as \ref
   * RendererGeode::takeSnapshotInterruptibly polls it. Creating the readback context, the first
   * time a device captures, is not interrupted.
   *
   * @param shouldCancel Polled on the capturing thread; empty never cancels.
   * @return CPU-readable bitmap, or an empty bitmap when the capture failed or was cancelled.
   */
  [[nodiscard]] RendererBitmap takeSnapshotInterruptibly(
      const std::function<bool()>& shouldCancel) const override;

  /**
   * Re-point the snapshot at a different content extent inside the same backing texture.
   *
   * Uploaders that keep an oversized allocation alive across re-uploads call this after
   * writing a payload whose dimensions changed. The new extent must fit within the
   * backing texture.
   *
   * @param dimensions Valid content dimensions in device pixels.
   * @return True if accepted; an invalid extent leaves the previous content unchanged.
   */
  bool setDimensions(Vector2i dimensions);

private:
  friend class RendererGeode;

  friend geode::HostTextureFrame geode::WrapHostTexture(geode::GeodeDevice& device,
                                                        gpu::Texture texture, Vector2i dimensions,
                                                        std::function<void()> onRetired);

  /**
   * Construct a snapshot that samples a texture a host lent through \ref geode::WrapHostTexture.
   * It owns no device and never reads the texture back; when it is destroyed the loan is released
   * to its device's retirement.
   * @param loan The lent texture. @param dimensions Valid content extent in device pixels.
   * @param allocation Extent of the texture. @param sampleable Whether the texture passed the
   *   device, format and usage checks; a snapshot that did not paints nothing.
   */
  static RendererGeodeTextureSnapshot LendHostTexture(std::shared_ptr<geode::HostTextureLoan> loan,
                                                      Vector2i dimensions, Vector2i allocation,
                                                      bool sampleable);

  /// Construct a frame-local view that does not retain or release the texture backing.
  /// The renderer destroys this view before replacing, detaching, or releasing its target.
  /// @param owner Device that owns \p runtimeTexture. @param runtimeTexture Texture to name.
  /// @param dimensions Valid content extent in device pixels.
  static RendererGeodeTextureSnapshot BorrowCurrentFrame(const gpu::Device& owner,
                                                         const gpu::Texture& runtimeTexture,
                                                         Vector2i dimensions);

  void destroyOwnedBacking() noexcept;
  [[nodiscard]] bool canSampleWith(const geode::GeodeDevice& device) const;

  struct Backing;
  struct ReadbackControl;
  static RendererBitmap readTexture(std::shared_ptr<geode::GeodeDevice> device,
                                    const gpu::TextureExport& exported, Vector2i dimensions,
                                    AlphaType alphaType, const std::function<bool()>& shouldCancel,
                                    std::shared_ptr<Backing> backing = {});
  /// Waits, in slices the capture's cancellation and deadline can stop, until the producer work
  /// \p source follows has completed. False when the capture ends first or a device is lost.
  /// @param context Capture context. @param source Registration of the captured texture.
  /// @param control The capture's cancellation, deadline and outcome.
  static bool waitForCaptureSource(geode::GeodeDevice& context, const gpu::Texture& source,
                                   ReadbackControl& control);
  static RendererBitmap readTextureWithContext(geode::GeodeDevice& context,
                                               const gpu::TextureExport& exported,
                                               Vector2i dimensions,
                                               const gpu::TextureDescriptor& descriptor,
                                               AlphaType alphaType, ReadbackControl& control);
  static RendererBitmap readTextureGpu(geode::GeodeDevice& context, const gpu::Texture& texture,
                                       uint32_t width, uint32_t height, ReadbackControl& control);
  static RendererBitmap readTextureCpu(geode::GeodeDevice& context, const gpu::Texture& texture,
                                       uint32_t width, uint32_t height, gpu::TextureFormat format,
                                       AlphaType alphaType, ReadbackControl& control);
  static RendererBitmap readMappedTexture(geode::GeodeDevice& context, gpu::BufferMapping& mapping,
                                          uint32_t width, uint32_t height,
                                          gpu::TextureFormat format, AlphaType alphaType,
                                          ReadbackControl& control);
  std::shared_ptr<geode::GeodeDevice> device_;
  /// Shared with consuming frames until their recorded draws have been submitted.
  std::shared_ptr<Backing> backing_;
  gpu::Texture borrowedGpuTexture_;  //!< Identity-only handle; never owns the renderer target.
  Vector2i allocationDimensions_ = Vector2i::Zero();
  std::optional<gpu::TextureFormat> runtimeFormat_;
  Vector2i dimensions_ = Vector2i::Zero();
  AlphaType alphaType_ = AlphaType::Premultiplied;
};

/**
 * Per-frame performance instrumentation for RendererGeode.
 *
 * Returned by `RendererGeode::lastFrameTimings()`. Each field reports the
 * cost of the most recent `beginFrame` to `endFrame` window. Counters are the
 * durable CI signal. GPU timestamps are not captured yet, so the GPU-timestamp
 * fields are always zero.
 *
 * `GeodePerf_tests.cc` pins the steady-state ceilings these drive toward.
 */
struct FrameTimings {
  /// Counters for resource creation and command submission in the last
  /// frame. Available regardless of timestamp support.
  geode::GeodeCounters counters;

  /// GPU render-pass duration in nanoseconds. Zero if timestamps are
  /// disabled or unsupported by the driver. Reserved for future work -
  /// currently always zero.
  uint64_t renderPassNs = 0;

  /// Total GPU work duration in nanoseconds (end of beginFrame's first
  /// submit to completion of endFrame's final submit). Zero if timestamps
  /// are disabled or unsupported. Reserved for future work - currently
  /// always zero.
  uint64_t totalGpuNs = 0;
};

/**
 * Retained-memory instrumentation for RendererGeode's transient texture pool.
 *
 * Counts include only free textures available for cross-frame reuse, not textures currently in
 * use by an active frame or the renderer's primary target.
 */
struct RendererGeodeTexturePoolStats {
  /// Number of reusable textures currently retained by the pool.
  std::size_t textureCount = 0;

  /// Number of non-empty exact-size texture buckets.
  std::size_t bucketCount = 0;

  /// Estimated GPU bytes retained by reusable textures.
  uint64_t bytes = 0;

  /// Current upper bound for retained bytes. It follows the largest recent frame's working set,
  /// between a 64 MiB floor and \ref maximumBudgetBytes.
  uint64_t budgetBytes = 0;

  /// Most the budget can grow to: 256 MiB native, 96 MiB in WebAssembly builds.
  uint64_t maximumBudgetBytes = 0;
};

/// How much \ref RendererGeode::trimTexturePool frees.
enum class RendererGeodeTexturePoolTrim : uint8_t {
  /// Apply only the idle decay: if no frame began recently, return to the floor budget.
  IdleOnly,
  /// Forget the recent working set and keep at most the 64 MiB floor of free textures.
  ToFloor,
  /// Drop every free texture.
  All,
};

/**
 * Geode rendering backend - GPU-native via the Slug algorithm.
 *
 * `RendererGeode` implements `RendererInterface` by translating draw calls
 * into the lower-level `donner::geode::GeoEncoder` API.
 *
 * ## Construction modes
 *
 * | Mode | Constructor | Device ownership |
 * |------|-------------|-----------------|
 * | Headless | `RendererGeode(verbose)` | Geode leases an exclusive pooled device |
 * | Shared | `RendererGeode(shared_ptr<GeodeDevice>)` | Caller shares ownership |
 *
 * In all modes, Geode creates its own offscreen render target each frame
 * unless a host-owned target is set via `setTargetTexture()`.
 *
 * ## Embedded rendering
 *
 * Host applications select a native Geode root for their platform surface, create a context with
 * `GeodeDevice::CreateOverSelectedRoot()`, and may create sibling contexts with
 * `CreateOverPhysicalDeviceOwner()`. `setTargetTexture()` renders into a runtime texture owned by
 * that context, including an acquired native surface frame. Draw with `draw()` or the
 * `beginFrame()`/`endFrame()` lifecycle as usual.
 *
 * If `GeodeDevice::CreateHeadless()` fails (no GPU available), all draw
 * operations become no-ops and `takeSnapshot()` returns an empty bitmap.
 */
class RendererGeode : public RendererInterface {
public:
  /**
   * Construct the renderer. Acquires an exclusive lease on a pooled headless `GeodeDevice`; if
   * device creation fails, the renderer enters a "no-op" state and all subsequent draw calls do
   * nothing. Pooling avoids repeated physical-device creation and keeps the device's pipelines warm
   * for sequential renderer instances, while concurrently live renderers receive independent
   * devices. Callers that intentionally share a device should use the explicit-device constructor.
   *
   * @param verbose If true, emit warnings to stderr for unsupported features
   *   the first time they are encountered.
   */
  explicit RendererGeode(bool verbose = false);

  /**
   * Construct the renderer with an externally-owned `GeodeDevice`.
   *
   * The caller retains shared ownership of the device; it must outlive every
   * frame rendered through this renderer. This overload avoids opening a GPU
   * device per renderer, which is important in test fixtures that construct
   * thousands of short-lived renderers - Mesa llvmpipe (and some Intel ANV
   * configurations) accumulate driver state across device creations and
   * eventually deadlock.
   *
   * @param device Shared device. A null device leaves the renderer in the no-op state, where draw
   *   calls do nothing.
   * @param verbose If true, emit warnings for unsupported features.
   */
  explicit RendererGeode(std::shared_ptr<geode::GeodeDevice> device, bool verbose = false);

  ~RendererGeode() override;

  RendererGeode(const RendererGeode&) = delete;
  RendererGeode& operator=(const RendererGeode&) = delete;
  /// Move constructor.
  RendererGeode(RendererGeode&&) noexcept;
  /// Move assignment operator.
  RendererGeode& operator=(RendererGeode&&) noexcept;

  // --- Embedded rendering ---

  /**
   * Set a texture this renderer's device already names as the render target for subsequent
   * frames.
   *
   * When a target texture is set, `beginFrame()` renders into it instead of
   * allocating an internal offscreen target. The texture must:
   * - Have `gpu::TextureUsage::RenderAttachment` set.
   * - Match the texture format configured on the `GeodeDevice` (default:
   *   `RGBA8Unorm`).
   * - Be at least as large as the viewport (in device pixels).
   *
   * A readable owned target can be captured through `CopySrc` or the supported sampled GPU path.
   * A borrowed surface frame returns an empty bitmap: the native runtime refuses its export
   * because the capture queue could read it after presentation recycles the frame.
   *
   * Only the identity is kept, so the caller retains ownership and the texture must remain live
   * from `beginFrame()` through `endFrame()`. A host that holds its target as a backend texture
   * registers it with the device first; this renderer never sees a backend handle. Call
   * `clearTargetTexture()` to revert to internal offscreen targets.
   *
   * @param texture Live target texture of this renderer's device.
   */
  void setTargetTexture(const gpu::Texture& texture);

  /// Clear a previously set target texture, reverting to internal offscreen
  /// targets allocated per-frame by `beginFrame()`.
  void clearTargetTexture();

  /**
   * Preserve the host-owned target contents when the next frame begins.
   *
   * This is for embedded append passes: the host has already rendered into the
   * target texture, and Geode should draw additional renderer primitives on top
   * instead of clearing the texture.
   *
   * @param preserve True to use `LoadOp::Load` for the first render pass.
   */
  void setPreserveTargetOnBeginFrame(bool preserve) override;

  /// Enable analytic edge anti-aliasing. Disabled mode emits binary
  /// pixel-center coverage for deterministic ASCII snapshot tests.
  /// @param antialias True to retain analytic edge coverage.
  void setAntialias(bool antialias);

  // --- RendererInterface ---

  void draw(SVGDocument& document) override;

  /**
   * Draws the SVG document and reports the warnings found while preparing it.
   *
   * @param document The SVG document to render.
   * @param warningSink Receives preparation warnings instead of stderr.
   */
  void draw(SVGDocument& document, ParseWarningSink& warningSink) override;

  [[nodiscard]] int width() const override;
  [[nodiscard]] int height() const override;

  void beginFrameResourceScope() override;
  void endFrameResourceScope() override;
  /// A new frame retires any layer, filter, or mask scope left open by an unfinished frame.
  void beginFrame(const RenderViewport& viewport) override;
  /// Open layer, filter, and mask scopes are dropped without compositing their offscreen content.
  void endFrame() override;

  void setTransform(const Transform2d& transform) override;
  void pushTransform(const Transform2d& transform) override;
  void popTransform() override;

  /// An unmatched push on the active or pattern-restored stack is a caller error repaired at the
  /// frame boundary, so its clip state does not carry into a later frame.
  void pushClip(const ResolvedClip& clip) override;
  void popClip() override;

  void pushIsolatedLayer(double opacity, MixBlendMode blendMode) override;
  void popIsolatedLayer() override;

  void pushFilterLayer(const components::FilterGraph& filterGraph,
                       const std::optional<Box2d>& filterRegion) override;
  void popFilterLayer() override;

  void pushMask(const std::optional<Box2d>& maskBounds) override {
    pushMask(maskBounds, MaskType::Luminance);
  }
  void pushMask(const std::optional<Box2d>& maskBounds, MaskType maskType) override;
  /// Begins a mask using the specified color space for luminance conversion.
  /// @param maskBounds Optional mask region in local coordinates.
  /// @param maskType Coverage mode.
  /// @param colorInterpolation Luminance color space; auto chooses sRGB.
  void pushMask(const std::optional<Box2d>& maskBounds, MaskType maskType,
                ColorInterpolation colorInterpolation) override;
  void transitionMaskToContent() override;
  void popMask() override;
  void pushMaskCompositeLayer(MaskCompositeMode mode) override;
  void popMaskCompositeLayer() override;

  [[nodiscard]] bool beginPatternTile(const Box2d& tileRect,
                                      const Transform2d& targetFromPattern) override;

  /// See \ref RendererInterface::beginPatternWindow.
  [[nodiscard]] bool beginPatternWindow(const Box2d& windowRect,
                                        const Transform2d& targetFromWindow,
                                        const Vector2i& rasterSize) override;
  void endPatternTile(bool forStroke, std::optional<std::uint64_t> spanSlot) override;

  void setPaint(const PaintParams& paint) override;

  void drawPath(const PathShape& path, const StrokeParams& stroke) override;
  void drawRect(const Box2d& rect, const StrokeParams& stroke) override;
  void drawEllipse(const Box2d& bounds, const StrokeParams& stroke) override;

  void drawImage(const ImageResource& image, const ImageParams& params) override;
  bool drawTextureSnapshot(const RendererTextureSnapshot& texture, const Box2d& targetRect,
                           double opacity = 1.0, bool pixelated = false) override;
  void drawText(Registry& registry, const components::ComputedTextComponent& text,
                const TextParams& params) override;

  [[nodiscard]] RendererFilterPreparationBudget* filterPreparationBudget() override;
  [[nodiscard]] RendererCssMaskRasterWorkBudget* cssMaskRasterWorkBudget() override;
  [[nodiscard]] std::unique_ptr<RendererInterface> createOffscreenInstance() const override;

  /// Install a zero-default hook entered after the new renderer owns its device.
  void setOffscreenCreationHookForTesting(std::function<void()> hook) override;

  /// Number of filter-budget command-buffer chunks submitted by this renderer family.
  [[nodiscard]] std::uint64_t filterBudgetChunksForTesting() const override;

  [[nodiscard]] RendererBitmap takeSnapshot() const override;
  [[nodiscard]] RendererBitmap takeSnapshotInterruptibly(
      const std::function<bool()>& shouldCancel) const override;

  [[nodiscard]] RendererReadbackStats consumeReadbackStats() override;
  [[nodiscard]] RendererReadbackStats peekReadbackStats() const override;

  /**
   * True once the GPU device backing this renderer has been declared lost,
   * either by a driver-reported GPU device loss or by a bounded
   * GPU wait exceeding its deadline (for example a snapshot readback map that
   * never completed). The condition is sticky.
   *
   * Once lost: draw calls may produce no usable output, and snapshots return
   * empty bitmaps promptly instead of waiting out the readback deadline.
   * Destroying this renderer and its `GeodeDevice` skips the context's
   * queue-idle waits; a Vulkan runtime device still waits, bounded by queue
   * progress, to prove its submissions complete before it frees native objects,
   * and retains them until process exit when it cannot. Callers should treat a
   * lost device as fatal for this renderer instance: destroy it and recreate
   * the renderer before resuming GPU rendering.
   */
  [[nodiscard]] bool deviceLost() const;

  /**
   * Wait, bounded by lack of progress, until the GPU has finished all the work this renderer's
   * device has submitted, such as the frames completed by `endFrame()`.
   *
   * This is the device's own queue-idle wait, exposed so an embedder or benchmark can time work to
   * GPU completion without a snapshot. It reads back no pixels and presents nothing. The wait
   * gives up only when the outstanding work makes no progress for \p stallBound, so a long but
   * advancing backlog on a slow device is waited out. Giving up is treated as a hung device: the
   * device is declared lost, exactly as an internal queue-idle wait would declare it, and
   * `deviceLost()` reports true afterwards. Renderers sharing this device through the shared-device
   * constructor observe the same loss. A renderer without a device has submitted nothing and
   * completes at once.
   *
   * Call it on the thread that drives this renderer, like the other `RendererGeode` methods. Work
   * recorded in a frame that is still open has not been submitted and is not waited for.
   *
   * @param stallBound Longest the outstanding work may go without progress before the wait gives
   *   up; defaults to the shared bound for GPU waits.
   * @return `Complete` once the submitted work has finished (or there was none), `TimedOut` when
   *   it stopped progressing or the backend failed before finishing (the device is now lost), or
   *   `DeviceLost` when the device was already lost and no wait was performed, or a loss was
   *   declared while the wait was running.
   */
  [[nodiscard]] geode::GpuWaitResult waitForSubmittedWork();
  [[nodiscard]] geode::GpuWaitResult waitForSubmittedWork(std::chrono::milliseconds stallBound);

  /**
   * Enable or disable GPU timestamp capture. No-op today; reserved for
   * future work. When wired up, this
   * will drive the `renderPassNs` / `totalGpuNs` fields of
   * `lastFrameTimings()`. Counters (the primary regression signal) are
   * always on regardless of this flag.
   *
   * @param enabled Whether to capture GPU timestamps; currently ignored.
   */
  void enableTimestamps(bool enabled);

  /**
   * Enable or disable the Geode geometry debug overlay.
   *
   * When enabled, an observer on every path-capable `GeoEncoder` records at
   * the four actual Slug GPU submission paths (gradient, mask, resident fill,
   * and transient/instanced fill). For each instance it reconstructs the
   * submitted convex-fan triangles from `EncodedPath::boundingVertices`,
   * including the shader's dynamic pixel dilation, transform fallbacks, and all submitted
   * transforms. Text, strokes, clips, masks, and instanced paths are therefore included.
   * Pattern-tile resource internals are deliberately excluded; the consuming
   * pattern fill's path submission is captured instead.
   *
   * `endFrame()` draws the collected one-device-pixel opaque-magenta edges in
   * one final root-target pass. Normal document pixels between edges remain
   * unchanged, and later SVG paint, filters, masks, or opacity cannot cover or
   * distort the wireframe. Resource and compositor offscreen instances do not
   * inherit the flag.
   *
   * Default off. The focused regression verifies that explicitly-off output
   * is byte-identical to the default-off renderer. No sink or capture storage
   * is installed; the only hot-path cost is one null-sink branch at each
   * actual Slug submission. Normal batching and `<use>` instancing remain
   * enabled in debug mode; the observer expands submitted instances for the
   * wireframe and the final overlay contributes one additional draw call.
   */
  void setDebugGeometryOverlay(bool enabled) override;

  /// Whether the geometry debug overlay is enabled.
  [[nodiscard]] bool debugGeometryOverlay() const override;

  /// Sets the glyph cap; see \ref RendererInterface::setMaximumGlyphs. It also caps each
  /// document's resident glyph outlines.
  void setMaximumGlyphs(std::size_t maximumGlyphs) override;

  /// The glyph cap set by \ref setMaximumGlyphs.
  [[nodiscard]] std::size_t maximumGlyphs() const override;

  /**
   * Returns per-frame instrumentation for the most recently completed
   * `beginFrame`→`endFrame` window. Valid after the first `endFrame()`;
   * before then all fields are zero.
   */
  [[nodiscard]] FrameTimings lastFrameTimings() const;

  /// Returns retained-memory instrumentation for the transient texture pool.
  [[nodiscard]] RendererGeodeTexturePoolStats texturePoolStats() const;

  /**
   * Free pooled textures that no frame is using, in the texture pool this renderer shares with
   * every renderer on its device.
   *
   * The pool keeps free textures up to a budget that follows the largest recent frame's working
   * set, so a frame of many filtered elements reuses last frame's surfaces. An embedder whose
   * rendering pauses should call this to give that memory back: `ToFloor` when rendering goes
   * idle, and `All` when the app is backgrounded or hidden (for example on a browser
   * `visibilitychange` to hidden) or the platform reports memory pressure. A device that renders
   * nothing for two seconds also returns to the floor at its next frame or trim.
   *
   * @param level How much to free.
   */
  void trimTexturePool(RendererGeodeTexturePoolTrim level);

  /// Replace the clock the texture pool's idle decay reads, for a test.
  void setTexturePoolClockForTesting(std::function<std::chrono::steady_clock::time_point()> clock);

  /// Deterministic work counts from the transient texture pool's eviction loop, for tests.
  struct TexturePoolEvictionWork {
    uint64_t evictions = 0;       //!< Pooled textures evicted to fit a limit.
    uint64_t bucketScans = 0;     //!< Bucket inspections performed while choosing victims.
    size_t totalBucketCount = 0;  //!< Total buckets currently tracked (including empty ones).
  };

  /// Deterministic eviction work counts for this renderer's texture pool, for tests.
  [[nodiscard]] TexturePoolEvictionWork texturePoolEvictionWorkForTesting() const;

  /// Reset the texture pool's eviction work counters, for tests.
  void resetTexturePoolEvictionWorkForTesting();

  /**
   * Whether cross-entity ordered batching is compiled into this build.
   *
   * Batching collapses many draws into one, so any assertion about draw-call
   * counts or about the buffer traffic a batch's records replace has a
   * different right answer in each build state. Tests read this rather than
   * hard-coding one of them.
   */
  [[nodiscard]] static bool sceneBatchingEnabledForTesting();

  /**
   * The texture each isolated layer of the last frame was composited from, in the order the
   * layers were pushed; empty for a layer that was pushed but not composited. Lists only the layers
   * that hold a retained entry, at most \ref maxRetainedCompositesForTesting.
   */
  [[nodiscard]] std::vector<std::optional<gpu::ResourceIdentity>> layerCompositeTexturesForTesting()
      const;

  /// The texture each filter result composited in the last frame was drawn from, in draw order.
  /// Lists only the results that hold a retained entry.
  [[nodiscard]] std::vector<std::optional<gpu::ResourceIdentity>>
  filterOutputCompositeTexturesForTesting() const;

  /// The content texture each `<mask>` composited in the last frame was drawn from, in the order
  /// the masks were popped. Lists only the composites that hold a retained entry.
  [[nodiscard]] std::vector<std::optional<gpu::ResourceIdentity>> maskCompositeTexturesForTesting()
      const;

  /// Retained composite entries this renderer holds right now, per sequence.
  struct RetainedCompositeCounts {
    size_t layers = 0;         //!< Isolated-layer composite entries.
    size_t filterResults = 0;  //!< Filter-result composite entries.
    size_t images = 0;         //!< Blit entries of image textures kept across frames.
    size_t masks = 0;          //!< Composite entries of `<mask>` contents through their masks.
  };

  /// The retained composite entries this renderer holds, including any not yet dropped.
  [[nodiscard]] RetainedCompositeCounts retainedCompositeCountsForTesting() const;

  /// The retained composite entries that hold a texture view or a bind group, per sequence.
  [[nodiscard]] RetainedCompositeCounts retainedCompositeViewHoldersForTesting() const;

  /// The most retained entries one composite sequence keeps.
  [[nodiscard]] static size_t maxRetainedCompositesForTesting();

  /**
   * Shrink the glyph-residency budget so eviction can be exercised without
   * building a font-sized working set.
   *
   * @param maxEntries Distinct cached glyph outlines to keep; the glyph cap still applies.
   * @param maxRetainedBytes Summed entry, outline, and encode bytes to keep.
   */
  void setGlyphResidencyBudgetForTesting(size_t maxEntries, uint64_t maxRetainedBytes);

  /// Shrink the aggregate geometry budget for boundary tests.
  void setGeometryBudgetForTesting(std::size_t maximumDraws, std::size_t maximumItems,
                                   std::uint64_t maximumFrameBytes, std::uint64_t maximumCacheBytes,
                                   std::uint64_t maximumResidentBytes);

  /// Lower the path encoder's per-path item limit for boundary tests; never raises it.
  void setPathEncoderItemLimitForTesting(std::size_t maximumItems);

  /// Lower the persistent records one resident slot keeps for its second and later draws in a
  /// frame (4096) for boundary tests; never raises it.
  void setRepeatRecordLimitForTesting(std::size_t maximumRecords);

  /// Lower the outline points joined into one text stroke shape (65536) for tests; never raises it.
  void setTextStrokeGroupPointLimitForTesting(std::size_t maximumPoints);

  /// Lower the painted shapes one text element keeps per device (4096) for tests; never raises it.
  void setTextShapeLimitForTesting(std::size_t maximumShapes);

  /// Lower the gradient stops one frame may draw (the CPU renderer's per-frame cap) for boundary
  /// tests; never raises it.
  void setGradientStopBudgetForTesting(std::size_t maximumStops);

  /// Shrink the aggregate frame-surface budget for boundary tests.
  void setSurfaceBudgetForTesting(std::size_t maximumSurfaces, std::uint64_t maximumBytes);

  void replaceSurfaceBudgetLimitsForTesting(RendererSurfaceBudget::Limits limits) override;

  /// Shrink the aggregate text-materialization budget for boundary tests.
  void setTextMaterializationBudgetForTesting(RendererTextMaterializationBudget::Cost limits,
                                              std::size_t maximumGlyphOccurrences);

  /// Inject a sticky device loss so tests can verify renderer recovery and pooled-device disposal.
  /// Enable or disable reuse of filter textures within a frame, so a test can compare against
  /// textures that are each used once per frame.
  void setWithinFrameTextureReuseForTesting(bool enabled);

  void injectDeviceLossForTesting();

  /// Inject transformed-filter suspension and following encoder-restoration failure once.
  void injectFilterLocalRasterAllocationFailureForTesting() override;

  void injectFilterFrameSuspensionAndRestoreFailureForTesting();

  /// Refuse the next active encoder arena upload without touching the GPU buffer.
  void injectActiveArenaWriteFailureForTesting();

  /// Refuse the next transformed-filter resampling arena upload before filter execution.
  void injectTransformedResampleArenaWriteFailureForTesting();

  /// Fail one close of the frame's recorded draws, as a backend refusal would, leaving the frame
  /// with no encoder exactly as a real handover failure does.
  /// @param successfulCloses Closes to let through first, counting every close that reaches a
  ///   live frame encoder, including one whose encoder recorded nothing. A count higher than the
  ///   closes that follow stays armed rather than firing.
  void injectFrameEncoderCloseFailureForTesting(std::size_t successfulCloses = 0);

  /// Run one mid-frame filter-budget split now, without waiting for a budget to ask for one.
  /// @return False, always: the split reports whether the budget can begin a chunk after it, and
  ///   a budget that never rejected anything has nothing to begin. Read the renderer's state to
  ///   tell a split that failed from one that did its work.
  bool submitFilterBudgetChunkForTesting();

  /// Number of filter textures retained outside reusable pools after an uncertain failure.
  [[nodiscard]] size_t failedFilterTextureCountForTesting() const;

  /// Textures held after a recoverable refused upload until earlier GPU submissions complete.
  [[nodiscard]] size_t recoverableArenaTextureCountForTesting() const;

  /// Whether a drawing encoder remains active for the current frame.
  [[nodiscard]] bool hasActiveDrawingEncoderForTesting() const;

  /// Whether either one-shot transformed-filter failure remains pending.
  [[nodiscard]] bool filterFrameFailureInjectionPendingForTesting() const;

  /// Fail one scene preparation after the requested number of successful preparations.
  void injectScenePreparationFailureAfterForTesting(std::size_t successfulPreparations);

  /// Return aggregate resource-admission diagnostics for the current frame.
  [[nodiscard]] RendererResourceStats resourceStats() const override;

  /// Number of glyph outlines currently resident for `document`.
  [[nodiscard]] size_t residentGlyphCountForTesting(SVGDocument& document);

  /// Painted text shapes this renderer's device keeps for `document`, summed over its elements,
  /// and the cache bytes they charge.
  struct TextShapeResidency {
    size_t shapes = 0;          //!< Retained shapes.
    uint64_t chargedBytes = 0;  //!< Bytes charged to the document's cache budget for them.
  };

  /// Painted text shapes this renderer's device keeps for `document`; see \ref TextShapeResidency.
  [[nodiscard]] TextShapeResidency textShapeResidencyForTesting(SVGDocument& document);

  /// Number of pattern tile texture views this renderer keeps between frames.
  [[nodiscard]] size_t patternTileViewCountForTesting() const;

  /// Number of entities of \p document holding cached clip geometry.
  [[nodiscard]] size_t clipGeometryCacheCountForTesting(SVGDocument& document) const;

  /// Number of clip-mask texture views this renderer keeps between frames.
  [[nodiscard]] size_t clipMaskViewCountForTesting() const;

  /// Simple path clips proven disjoint from their active target in the current frame.
  [[nodiscard]] std::uint64_t simpleClipCullCountForTesting() const;

  /**
   * Captures the current resolved render target as a directly sampleable
   * GPU runtime texture.
   *
   * Only an internally-owned render target can be taken: this transfers its
   * ownership out of the renderer and detaches the current target so a
   * subsequent same-size frame cannot overwrite a texture still being sampled
   * by editor presentation. Returns null while a host target is set with
   * `setTargetTexture()`, and when there is no owned target to take.
   */
  [[nodiscard]] std::shared_ptr<const RendererTextureSnapshot> takeTextureSnapshot() override;

  /// Borrows the current render target until the next frame mutation.
  [[nodiscard]] const RendererTextureSnapshot* borrowTextureSnapshot()
      UTILS_LIFETIME_BOUND override;

  /// Geode composes offscreen snapshots on the same device without reading pixels back.
  [[nodiscard]] bool supportsTextureSnapshotCompositing() const override { return true; }

  /// GPU frames stay as texture snapshots. Browser clients share one GPU owner and queue.
  [[nodiscard]] bool requiresTextureSnapshotPresentation() const override { return true; }

private:
  /// Begins a pattern tile or window, with \p rasterSize for a window.
  bool beginPatternRaster(const Box2d& rect, const Transform2d& targetFromPattern,
                          const std::optional<Vector2i>& rasterSize);
  RendererGeode(std::shared_ptr<geode::GeodeDevice> device, bool verbose,
                std::function<void()> constructionHook);

  /// Shared body of both \ref draw overloads; a null @p warningSink keeps the verbose-only default.
  void drawDocument(SVGDocument& document, ParseWarningSink* warningSink);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace donner::svg
