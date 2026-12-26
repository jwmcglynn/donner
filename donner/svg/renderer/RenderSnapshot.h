#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "donner/svg/renderer/RendererInterface.h"

namespace donner::svg {

/**
 * Immutable command stream captured from a prepared SVG document.
 *
 * Snapshot capture may inspect the live ECS registry, but replay emits only the
 * recorded renderer commands. Resource references embedded in those commands
 * point at snapshot-owned storage so backend replay does not dereference the
 * live document registry.
 */
class RenderSnapshot {
public:
  /// Maximum copied encoded font bytes and conservative identity/payload storage per snapshot.
  static constexpr std::size_t kMaximumCapturedFontBytes = 128 * 1024 * 1024;

  /// Create an empty render snapshot.
  RenderSnapshot();

  /// Destructor.
  ~RenderSnapshot();

  /// Default per-snapshot bound for retained text-decoration metadata.
  static constexpr std::size_t kMaximumCapturedDecorationBytes = 64 * 1024 * 1024;

  /// Maximum distinct path payloads indexed for deduplication during snapshot capture.
  static constexpr std::size_t kMaximumDeduplicatedPaths = 4096;

  /// Maximum renderer commands retained in one captured snapshot.
  static constexpr std::size_t kMaximumCommandCount = 512 * 1024;

  /// Move constructor.
  RenderSnapshot(RenderSnapshot&& other) noexcept;

  /// Move assignment.
  RenderSnapshot& operator=(RenderSnapshot&& other) noexcept;

  RenderSnapshot(const RenderSnapshot& other) = delete;
  RenderSnapshot& operator=(const RenderSnapshot& other) = delete;

  /// Source document revision observed when this snapshot was captured.
  [[nodiscard]] std::uint64_t sourceRevision() const;

  /// Number of renderer commands stored in this snapshot.
  [[nodiscard]] std::size_t commandCount() const;

  /**
   * Estimated bytes used by the snapshot command stream.
   *
   * This counts the command vector allocation and snapshot implementation
   * object. It intentionally does not include nested allocations owned by
   * command payloads, such as paths, text spans, filter graphs, or paint-server
   * resource components.
   */
  [[nodiscard]] std::size_t estimatedCommandStorageBytes() const;

  /**
   * Count snapshot-owned command references that still point at \p registry.
   *
   * This is a test-only invariant helper: a captured snapshot should not retain
   * any \ref EntityHandle into the live document registry.
   *
   * @param registry Registry that must not be referenced by replay payloads.
   */
  [[nodiscard]] std::size_t liveRegistryReferenceCountForTesting(const Registry& registry) const;

  /// True when copied font bytes or identity/payload storage exceeded the capture budget.
  [[nodiscard]] bool fontPayloadLimitExceeded() const;

  /// True when the recorded command stream exceeded \ref kMaximumCommandCount and failed closed.
  [[nodiscard]] bool commandLimitExceeded() const;

  /**
   * Replay the captured command stream into \p renderer.
   *
   * @param renderer Backend receiving the recorded commands.
   */
  void replay(RendererInterface& renderer) const;

private:
  friend class RenderSnapshotRecorder;
  friend class RendererDriver;

  struct Impl;

  void setSourceRevision(std::uint64_t revision);

  std::unique_ptr<Impl> impl_;
};

/**
 * RendererInterface implementation that records commands into a
 * \ref RenderSnapshot.
 */
class RenderSnapshotRecorder final : public RendererInterface {
public:
  /**
   * Create a recorder.
   *
   * @param snapshot Snapshot receiving recorded commands.
   * @param offscreenFactory Backend used only for creating offscreen renderers
   *     while capture prepares filters, masks, and sub-documents.
   * @param maximumCapturedFontBytes Maximum cumulative copied font bytes and conservative
   *     identity/payload storage. Legacy shared `fontFaces` payloads are outside this bound.
   * @param maximumCapturedDecorationBytes Maximum retained text-decoration metadata bytes.
   */
  RenderSnapshotRecorder(
      RenderSnapshot& snapshot, RendererInterface& offscreenFactory,
      std::size_t maximumCapturedFontBytes = RenderSnapshot::kMaximumCapturedFontBytes,
      std::size_t maximumCapturedDecorationBytes = RenderSnapshot::kMaximumCapturedDecorationBytes);

  /// Destructor.
  ~RenderSnapshotRecorder() override;

  /// Override the maximum recorded command count for unit tests.
  /// @param maximumCommandCount Maximum commands accepted before failing closed.
  void setMaximumCommandCountForTesting(std::size_t maximumCommandCount);

  /**
   * The recorder is the backend a \ref RendererDriver records into; it never prepares or draws a
   * document itself, so neither draw overload records anything or produces warnings.
   */
  void draw(SVGDocument& document) override;
  /// See \ref draw(SVGDocument&): no preparation runs, so @p warningSink receives nothing.
  void draw(SVGDocument& document, ParseWarningSink& warningSink) override;
  [[nodiscard]] int width() const override;
  [[nodiscard]] int height() const override;
  void beginFrame(const RenderViewport& viewport) override;
  void endFrame() override;
  void setTransform(const Transform2d& transform) override;
  void pushTransform(const Transform2d& transform) override;
  void popTransform() override;
  void pushClip(const ResolvedClip& clip) override;
  void popClip() override;
  void pushIsolatedLayer(double opacity, MixBlendMode blendMode) override;
  void popIsolatedLayer() override;
  void pushFilterLayer(const components::FilterGraph& filterGraph,
                       const std::optional<Box2d>& filterRegion) override;
  void popFilterLayer() override;
  void pushMask(const std::optional<Box2d>& maskBounds) override;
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
  [[nodiscard]] bool beginPatternWindow(const Box2d& windowRect,
                                        const Transform2d& targetFromWindow,
                                        const Vector2i& rasterSize) override;
  void endPatternTile(bool forStroke, std::optional<std::uint64_t> spanSlot) override;
  void setPaint(const PaintParams& paint) override;
  void drawPath(const PathShape& path, const StrokeParams& stroke) override;
  void drawRect(const Box2d& rect, const StrokeParams& stroke) override;
  void drawEllipse(const Box2d& bounds, const StrokeParams& stroke) override;
  void drawImage(const ImageResource& image, const ImageParams& params) override;
  void drawText(Registry& registry, const components::ComputedTextComponent& text,
                const TextParams& params) override;
  [[nodiscard]] RendererBitmap takeSnapshot() const override;
  [[nodiscard]] RendererFilterPreparationBudget* filterPreparationBudget() override;
  [[nodiscard]] RendererCssMaskRasterWorkBudget* cssMaskRasterWorkBudget() override;
  [[nodiscard]] std::unique_ptr<RendererInterface> createOffscreenInstance() const override;

private:
  struct PathDeduplicator;

  RenderSnapshot& snapshot_;
  RendererInterface& offscreenFactory_;
  std::unique_ptr<PathDeduplicator> pathDeduplicator_;
};

}  // namespace donner::svg
