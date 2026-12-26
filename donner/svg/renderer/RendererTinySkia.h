#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "donner/base/EcsRegistry_fwd.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/RendererOptions.h"
#include "donner/svg/renderer/RetainedSpans.h"
#include "tiny_skia/LinearPathBudget.h"
#include "tiny_skia/Mask.h"
#include "tiny_skia/Paint.h"
#include "tiny_skia/Pixmap.h"
#include "tiny_skia/SpanCapture.h"
#include "tiny_skia/Stroke.h"

namespace donner::svg {

class FontManager;
class FontHandle;
class FontVariationSettings;
class SVGDocument;
class TextEngine;
struct TextRun;

/**
 * Per-frame counts of the conversions \ref RendererTinySkia caches.
 *
 * Reset at every \ref RendererTinySkia::beginFrame, so a read after a frame
 * reports that frame's work alone. Both count only the conversion sites the
 * caches cover, not every conversion the backend performs. Both are zero on a
 * settled frame of an unchanged document, because every cached shape and image
 * is served from its per-entity cache; that invariant is what keeps the caches
 * from silently regressing into per-draw conversions, so it is pinned by a test.
 */
struct RendererTinySkiaFrameCounters {
  /// `donner::Path` -> `tiny_skia::Path` conversions performed at the shape-draw call sites the
  /// path cache covers: cache misses plus shape draws that carry no source entity to cache on.
  /// Conversions the cache does not reach are not counted, so this is not a total for the frame;
  /// clip-path shapes and text glyph and decoration outlines convert outside it.
  uint64_t pathConversions = 0;

  /// Straight-alpha -> premultiplied image conversions performed for `<image>` draws, the only
  /// site the image cache covers. Layer and bitmap composites premultiply their own payloads
  /// outside the cache and are not counted.
  /// @see pathConversions
  uint64_t imagePremultiplies = 0;

  /// Vector-outline or bitmap materializations attempted for text glyphs in this frame.
  uint64_t textGlyphMaterializations = 0;

  /// Strokes the CPU stroker ran under the stroke output limit in this frame. Strokes skipped
  /// because the draw budget was already rejected are not counted.
  uint64_t limitedStrokes = 0;
};

struct TransformedShadowGraphs;

/**
 * Rendering backend using tiny-skia-cpp.
 *
 * This backend provides a lightweight software rasterizer implementation of
 * \ref RendererInterface and is the default renderer. It renders shapes,
 * images, gradients, patterns, clips, masks, isolated layers, filters, and
 * text; filters and text are compiled in when the build enables them, which it
 * does by default.
 */
class RendererTinySkia : public RendererInterface {
public:
  /**
   * Creates the tiny-skia renderer.
   *
   * @param verbose If true, emit diagnostic logging for unsupported features.
   */
  explicit RendererTinySkia(bool verbose = false);

  /**
   * Creates the tiny-skia renderer. A backend constructed directly uses only the scheduler it is
   * given: with a null \ref RendererOptions::scheduler it prepares serially, and it never creates
   * the default scheduler. \ref Renderer is the entry point that defaults to it.
   *
   * @param options Verbosity and scheduler. The Geode device is ignored.
   */
  explicit RendererTinySkia(const RendererOptions& options);

  /// Destructor.
  ~RendererTinySkia();

  /// Move constructor.
  RendererTinySkia(RendererTinySkia&&) noexcept;
  /// Move assignment operator.
  RendererTinySkia& operator=(RendererTinySkia&&) noexcept;
  RendererTinySkia(const RendererTinySkia&) = delete;
  RendererTinySkia& operator=(const RendererTinySkia&) = delete;

  /**
   * Draws the SVG document using the renderer.
   *
   * @param document The SVG document to render.
   */
  void draw(SVGDocument& document) override;

  /**
   * Draws the SVG document and reports the warnings found while preparing it.
   *
   * @param document The SVG document to render.
   * @param warningSink Receives preparation warnings instead of stderr.
   */
  void draw(SVGDocument& document, ParseWarningSink& warningSink) override;

  void beginFrameResourceScope() override;
  void endFrameResourceScope() override;

  /**
   * Begins a render pass for the given viewport.
   *
   * @param viewport The viewport dimensions for the render pass.
   */
  void beginFrame(const RenderViewport& viewport) override;

  /// Completes the current render pass.
  void endFrame() override;

  /**
   * Sets the absolute transform, replacing the current matrix.
   *
   * @param transform The transform to apply.
   */
  void setTransform(const Transform2d& transform) override;

  /**
   * Pushes a relative transform.
   *
   * @param transform The transform to compose with the current matrix.
   */
  void pushTransform(const Transform2d& transform) override;

  /// Pops the most recent transform.
  void popTransform() override;

  /**
   * Pushes a clip rect or clip path.
   *
   * @param clip The resolved clip to apply.
   */
  void pushClip(const ResolvedClip& clip) override;

  /// Pops the most recent clip.
  void popClip() override;

  /**
   * Pushes an isolated compositing layer.
   *
   * @param opacity Group opacity applied when the layer is composited back.
   * @param blendMode Mix-blend-mode applied when the layer is composited back.
   */
  void pushIsolatedLayer(double opacity, MixBlendMode blendMode) override;

  /// Pops the most recent isolated layer.
  void popIsolatedLayer() override;

  /**
   * Pushes a filter layer.
   *
   * @param filterGraph The filter graph to apply when the layer is popped.
   * @param filterRegion Optional filter region bounds in user space.
   */
  void pushFilterLayer(const components::FilterGraph& filterGraph,
                       const std::optional<Box2d>& filterRegion) override;

  /// Pops the most recent filter layer.
  void popFilterLayer() override;

  /**
   * Begins mask rendering.
   *
   * @param maskBounds Optional mask bounds clip.
   */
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

  /// Switches from mask rendering to masked content rendering.
  void transitionMaskToContent() override;

  /// Pops the current mask and composites the masked content.
  void popMask() override;
  void pushMaskCompositeLayer(MaskCompositeMode mode) override;
  void popMaskCompositeLayer() override;

  /**
   * Begins pattern tile recording.
   *
   * @param tileRect Tile bounds in pattern space.
   * @param targetFromPattern Transform from pattern tile space to target space.
   * @return True when recording started. False rejects an unsafe tile before allocation.
   */
  [[nodiscard]] bool beginPatternTile(const Box2d& tileRect,
                                      const Transform2d& targetFromPattern) override;

  /// See \ref RendererInterface::beginPatternWindow.
  [[nodiscard]] bool beginPatternWindow(const Box2d& windowRect,
                                        const Transform2d& targetFromWindow,
                                        const Vector2i& rasterSize) override;

  /**
   * Ends pattern recording and stores the resulting pattern paint.
   *
   * @param forStroke If true, store as stroke paint, otherwise fill paint.
   * @param spanSlot Text span pattern slot to store it in, or nullopt for the element's paint.
   */
  void endPatternTile(bool forStroke, std::optional<std::uint64_t> spanSlot) override;

  /**
   * Sets the active paint parameters for subsequent draw calls.
   *
   * @param paint The resolved paint state.
   */
  void setPaint(const PaintParams& paint) override;

  /**
   * Draws an arbitrary path.
   *
   * @param path The path to draw.
   * @param stroke Stroke configuration for the path.
   */
  void drawPath(const PathShape& path, const StrokeParams& stroke) override;

  /**
   * Draws an axis-aligned rectangle.
   *
   * @param rect The rectangle bounds.
   * @param stroke Stroke configuration for the rectangle.
   */
  void drawRect(const Box2d& rect, const StrokeParams& stroke) override;

  /**
   * Draws an ellipse.
   *
   * @param bounds The ellipse bounds.
   * @param stroke Stroke configuration for the ellipse.
   */
  void drawEllipse(const Box2d& bounds, const StrokeParams& stroke) override;

  /**
   * Draws an image resource.
   *
   * @param image The image resource to draw.
   * @param params Image placement parameters.
   */
  void drawImage(const ImageResource& image, const ImageParams& params) override;

  /**
   * Zero-copy compose blit for premultiplied CPU bitmaps.
   *
   * tiny-skia consumes premultiplied RGBA natively, so a tightly-packed
   * premultiplied \ref RendererBitmap is drawn through a borrowed `PixmapView`
   * with no pixel-buffer conversion or copy. Padded and non-premultiplied
   * bitmaps are packed into draw scratch before creating the view.
   *
   * @param bitmap The bitmap to draw.
   * @param params Image placement parameters.
   */
  void drawBitmap(const RendererBitmap& bitmap, const ImageParams& params) override;

  /**
   * Draws shaped text.
   *
   * @param registry ECS registry used for resolving paint references.
   * @param text The shaped text runs.
   * @param params Text styling parameters.
   */
  void drawText(Registry& registry, const components::ComputedTextComponent& text,
                const TextParams& params) override;

  /**
   * Captures a CPU-readable snapshot of the current frame.
   *
   * @return A snapshot of the rendered frame.
   */
  [[nodiscard]] RendererBitmap takeSnapshot() const override;

  /// Captures a CPU-readable snapshot preserving TinySkia's native premultiplied alpha bytes.
  [[nodiscard]] RendererBitmap takePremultipliedSnapshot() const override;
  [[nodiscard]] std::unique_ptr<RendererInterface> createOffscreenInstance() const override;
  void injectFilterLocalRasterAllocationFailureForTesting() override {
    failNextLocalFilterRasterAllocationForTesting_ = true;
  }

  [[nodiscard]] RendererResourceStats resourceStats() const override;
  [[nodiscard]] RendererFilterPreparationBudget* filterPreparationBudget() override;
  [[nodiscard]] RendererCssMaskRasterWorkBudget* cssMaskRasterWorkBudget() override;
  void setMaximumGlyphs(std::size_t maximumGlyphs) override;
  [[nodiscard]] std::size_t maximumGlyphs() const override;

  /// Reduce the polygon intersection allowance for boundary tests.
  void setPolygonIntersectionLimitForTesting(std::size_t maximum) {
    polygonBudget_->limitChecks(maximum);
  }

  /// Returns the polygon work shared by fills, masks and offscreen instances in this frame.
  const tiny_skia::LinearPathBudget& polygonBudgetForTesting() const { return *polygonBudget_; }

  /// Reduce generated-dash work for a boundary test.
  void setDashWorkBudgetForTesting(std::size_t maximumWorkUnits);
  /// Tightens the most outline points one stroke expansion may emit, for a test; this never raises
  /// the limit.
  void setStrokeOutputPointLimitForTesting(std::size_t maximumPoints);
  /// Tightens the stroke outline points one frame may emit, for a test; this never raises it.
  void setFrameStrokeOutputPointLimitForTesting(std::size_t maximumPoints);
  /// Tightens the curve-measurement steps the dashes of one frame may take, for a test; this never
  /// raises it.
  void setFrameDashMeasureStepLimitForTesting(std::size_t maximumSteps);
  /// Reduce materialized gradient stops for a boundary test.
  void setGradientStopBudgetForTesting(std::size_t maximumStops);

  void replaceSurfaceBudgetLimitsForTesting(RendererSurfaceBudget::Limits limits) override {
    surfaceBudget_->replaceLimitsWithinDefaultsForTesting(limits);
  }
  /// Reduce decoded-outline and path-copy ceilings for a boundary test.
  void setTextMaterializationBudgetForTesting(RendererTextMaterializationBudget::Cost limits);

  /**
   * Saves the last rendered frame to a PNG file.
   *
   * @param filename The output PNG filename.
   * @return True if the file was written.
   */
  bool save(const char* filename);

  /// Enables or disables anti-aliasing.
  void setAntialias(bool antialias) { antialias_ = antialias; }

  /// Returns whether anti-aliasing is enabled.
  [[nodiscard]] bool antialias() const { return antialias_; }

  /**
   * Enables or disables retained rasterization.
   *
   * When enabled, each shape's coverage is recorded the first time it is rasterized and
   * replayed on later frames for as long as every input that coverage depended on is
   * unchanged, which turns a redraw of an unchanged document into blits. Output is
   * byte-identical either way; the cost is the memory the recordings occupy, bounded by
   * \ref setRetainedSpanBudgetBytes.
   *
   * Off by default, because a renderer that draws each document once pays the recording cost
   * with nothing to replay it onto.
   *
   * @param enabled Whether to retain and replay per-shape coverage.
   */
  void setRetainedSpansEnabled(bool enabled) { retainedSpansEnabled_ = enabled; }

  /// Returns whether retained rasterization is enabled.
  [[nodiscard]] bool retainedSpansEnabled() const { return retainedSpansEnabled_; }

  /**
   * Sets the per-document ceiling on retained coverage.
   *
   * Exceeding it evicts the coldest shapes; a working set that does not fit at all turns
   * retention off for that document. @see RetainedSpanDocumentState.
   *
   * @param bytes Ceiling in bytes.
   */
  void setRetainedSpanBudgetBytes(std::size_t bytes) { retainedSpanBudgetBytes_ = bytes; }

  /// Returns what retained rasterization did during the most recent frame.
  [[nodiscard]] const RetainedSpanStats& retainedSpanStats() const { return retainedSpanStats_; }

  /// Returns the rendered width in pixels.
  int width() const override;

  /// Returns the rendered height in pixels.
  int height() const override;

  /// Conversions performed during the most recent frame.
  /// @see RendererTinySkiaFrameCounters
  [[nodiscard]] const RendererTinySkiaFrameCounters& frameCounters() const {
    return frameCounters_;
  }

private:
  /// Begins a pattern tile or window, with \p rasterSize for a window.
  bool beginPatternRaster(const Box2d& rect, const Transform2d& targetFromPattern,
                          const std::optional<Vector2i>& rasterSize);
  struct DashedPathWorkBudget;

  /// Shared body of both \ref draw overloads; a null @p warningSink keeps the verbose-only default.
  void drawDocument(SVGDocument& document, ParseWarningSink* warningSink);

  struct PatternPaintState {
    tiny_skia::Pixmap pixmap;
    Transform2d targetFromPattern;
    bool boundToPaint = false;
    Entity boundPatternEntity = entt::null;
  };

  /// Pattern tiles staged for the text spans of the next text draw that paint with their own
  /// pattern, keyed by span pattern slot.
  struct SpanPatternTiles {
    std::unordered_map<std::uint64_t, PatternPaintState> fill;    ///< Tiles of span fills.
    std::unordered_map<std::uint64_t, PatternPaintState> stroke;  ///< Tiles of span strokes.
  };

  enum class SurfaceKind {
    IsolatedLayer,
    FilterLayer,
    MaskCapture,
    MaskContent,
    MaskCompositeLayer,
    PatternTile,
  };

  struct ClipMask {
    tiny_skia::Mask coverage;
    /// Present only while coverage represents a single device-space rectangle.
    std::optional<Box2d> deviceRect;
  };

  struct SurfaceFrame {
    SurfaceKind kind;
    tiny_skia::Pixmap pixmap;
    bool allocationRejected = false;
    std::optional<tiny_skia::Pixmap> fillPaintPixmap;
    std::optional<tiny_skia::Pixmap> strokePaintPixmap;
    /// BackgroundImage input of a filter layer, in the layer's raster coordinates.
    std::optional<tiny_skia::Pixmap> backdropPixmap;
    double opacity = 1.0;
    MixBlendMode blendMode = MixBlendMode::Normal;
    MaskCompositeMode maskCompositeMode = MaskCompositeMode::Add;
    components::FilterGraph filterGraph;
    components::FilterExecutionBudget::Reservation filterReservation;
    std::optional<Box2d> filterRegion;
    Transform2d deviceFromFilter;
    Transform2d captureFromParent;
    bool capturedLocally = false;
    bool localRasterRequiredForBudget = false;
    bool localRasterReserved = false;  ///< Whether admission budgeted the transformed local raster.
    int filterBufferOffsetX = 0;
    int filterBufferOffsetY = 0;
    std::optional<Box2d> maskBounds;
    Transform2d maskBoundsTransform;
    MaskType maskType = MaskType::Luminance;
    ColorInterpolation maskColorInterpolation = ColorInterpolation::SRGB;
    std::optional<tiny_skia::Mask> maskAlpha;
    Transform2d targetFromPattern;
    Transform2d patternRasterFromTile;
    Transform2d savedTransform;
    std::vector<Transform2d> savedTransformStack;
    std::optional<ClipMask> savedClipMask;
    std::vector<std::optional<ClipMask>> savedClipStack;
    std::vector<bool> savedClipRestoreStack;
    /// Pattern paints pending at `beginPatternTile` time, saved so tile-content draws don't
    /// consume the outer element's pattern shaders (e.g. a `context-fill` pattern shared between
    /// several consumers re-rendering the same tile subtree). Restored by `endPatternTile`.
    std::optional<PatternPaintState> savedPatternFillPaint;
    /// @see savedPatternFillPaint
    std::optional<PatternPaintState> savedPatternStrokePaint;
    /// @see savedPatternFillPaint
    SpanPatternTiles savedSpanPatternTiles;
    /// Clip identity saved alongside `savedClipMask`, so the identity and the mask it names
    /// are restored together.
    std::uint64_t savedClipEpoch = 0;
    /// @see savedClipEpoch
    std::vector<std::uint64_t> savedClipEpochStack;
  };

  void restoreMaskClipAndApplyCoverage(SurfaceFrame& frame);

  struct FilterAdmission {
    int width = 0;
    int height = 0;
    int bufferOffsetX = 0;
    int bufferOffsetY = 0;
    bool usesFillPaint = false;
    bool usesStrokePaint = false;
    bool readsBackdrop = false;
    bool localRasterRequired = false;
    bool localRasterReserved = false;
    components::FilterExecutionBudget::Reservation reservation;
  };

  /// Last clip mask seen at one clip-stack depth, and the identity assigned to it.
  ///
  /// A clip mask is rebuilt every frame, so object identity says nothing about whether the clip
  /// changed. Comparing the rebuilt mask against the one this depth held last time turns that
  /// into an integer a shape can carry in its retained key, and within one renderer equal
  /// identities do mean the masks compared byte-equal, because an identity is only ever issued
  /// for one comparison chain and no two depths share one.
  ///
  /// Identities are renderer-local, so two renderers drawing one document number their clips
  /// independently and a shape retained by one can meet the other's numbering. Nothing rests on
  /// that: a replay is handed the clip mask in effect at replay time, exactly as a fresh draw
  /// would be, and the recorded coverage does not depend on the mask at all, because scan
  /// conversion clips to the surface and the mask reaches the blitter as per-blit pipeline
  /// state. The key is there to keep clip changes conservative, not to make them correct.
  struct ClipEpochSlot {
    std::optional<ClipMask> mask;
    std::uint64_t epoch = 0;
  };

  /// Clip depths past this one take a fresh identity per draw instead of a remembered mask, so
  /// a document cannot decide how many full-surface masks a renderer holds. Deeper clips are
  /// rare, and a shape under one rasterizes rather than replaying.
  static constexpr std::size_t kMaxRetainedClipDepth = 8;

  /// Retained storage and accounting for the shape being drawn, or empty when the draw is not
  /// retainable.
  struct RetainedTarget {
    RetainedSpansComponent* entry = nullptr;
    RetainedSpanDocumentState* state = nullptr;

    explicit operator bool() const { return entry != nullptr; }
  };

  /// Copies the backdrop a filter layer reads into a pixmap with the layer's raster layout.
  /// @param filterGraph Graph whose \ref components::FilterGraph::backdropLayerSkip selects the
  ///   backdrop target. @param admission Admitted raster layout of the filter layer.
  [[nodiscard]] tiny_skia::Pixmap captureFilterBackdrop(const components::FilterGraph& filterGraph,
                                                        const FilterAdmission& admission) const;
  [[nodiscard]] tiny_skia::Pixmap& currentPixmap();
  [[nodiscard]] const tiny_skia::Pixmap& currentPixmap() const;
  [[nodiscard]] tiny_skia::MutablePixmapView currentPixmapView();
  /// Strokes \p path into the current surface within \ref frameStrokeLimits (see
  /// \ref strokeIntoWithinLimits).
  void strokeWithinLimits(const tiny_skia::Path& path, const tiny_skia::Paint& paint,
                          const tiny_skia::Stroke& stroke, const tiny_skia::Mask* mask);
  /// Strokes \p path into \p target within \ref frameStrokeLimits and charges what it took
  /// (\ref chargeStroke); a stroke past a limit draws nothing and rejects the draw budget, and
  /// nothing is stroked once the budget is rejected.
  void strokeIntoWithinLimits(tiny_skia::MutablePixmapView& target, const tiny_skia::Path& path,
                              const tiny_skia::Paint& paint, const tiny_skia::Stroke& stroke,
                              const tiny_skia::Mask* mask);
  /// \ref strokeIntoWithinLimits through \p capture, recording the runs it draws.
  /// @return Whether the stroke was captured.
  [[nodiscard]] bool captureStrokeWithinLimits(tiny_skia::SpanCapture& capture,
                                               tiny_skia::MutablePixmapView& target,
                                               const tiny_skia::Path& path,
                                               const tiny_skia::Paint& paint,
                                               const tiny_skia::Stroke& stroke,
                                               const tiny_skia::Mask* mask);
  /// The bounds of the next stroke: its dash measurement by what the frame's dash measurement
  /// budget has left, and its outline by \ref strokeOutputPointLimit_ and what the frame's stroke
  /// output has left.
  [[nodiscard]] tiny_skia::StrokeLimits frameStrokeLimits() const;
  /// Charges the measurement steps and outline points a stroke took under \p limits to the frame,
  /// or rejects the draw budget when it passed a limit or the frame has no room for it.
  bool chargeStroke(const tiny_skia::StrokeLimits& limits);
  void resetOwnedFrameBudgets();
  void prepareRetainedClipEpochBudget(int pixelWidth, int pixelHeight);
  [[nodiscard]] bool applyPathLengthAdjustment(const Path& path, StrokeParams& stroke);
  void drawPathFill(const PathShape& path, const std::function<const tiny_skia::Path&()>& tinyPath,
                    const RetainedTarget& retained);
  void drawRectFill(const Box2d& rect, const tiny_skia::Rect& tinyRect);
  [[nodiscard]] std::optional<tiny_skia::Rect> rectangularAaClip(
      const tiny_skia::Paint& paint) const;
  [[nodiscard]] std::optional<Box2d> intersectRectangularFill(const Box2d& bounds) const;
  [[nodiscard]] const tiny_skia::Mask* currentClipCoverage() const;
  [[nodiscard]] std::optional<tiny_skia::Mask> buildClipMask(const ResolvedClip& clip);
  /// Rasterize `FillPaint` and `StrokePaint` inputs across the filter region from the target
  /// element's resolved fill/stroke paint.
  void populateFilterPaintInputs(SurfaceFrame& frame, const FilterAdmission& admission);
  /// Standard filter inputs this stage must allocate.
  components::FilterStandardInputUsage filterCaptureInputs(
      const components::FilterGraph& graph) const;
  [[nodiscard]] std::optional<FilterAdmission> admitFilterLayer(
      const components::FilterGraph& filterGraph, const std::optional<Box2d>& filterRegion,
      const Transform2d& deviceFromFilter, int viewportWidth, int viewportHeight);
  bool initializeFilterSurface(SurfaceFrame& frame, const FilterAdmission& admission);
  bool assembleTransformedShadow(SurfaceFrame& frame, tiny_skia::Pixmap& localPixmap,
                                 const TransformedShadowGraphs& graphs,
                                 const Transform2d& localFromFilter, const Box2d& localFilterRegion,
                                 const Vector2d& paddedSize, const Transform2d& deviceFromLocal);
  void drawFilterCapture(const SurfaceFrame& frame);
  static bool filterLocalCapture(const SurfaceFrame& frame, tiny_skia::Pixmap& localPixmap,
                                 const Transform2d& localFromFilter,
                                 const Box2d& localFilterRegion);
  bool compositeTransformedFilter(SurfaceFrame& frame);
  void compositeDeviceFilter(SurfaceFrame& frame);
  tiny_skia::Pixmap extractFilterViewport(const SurfaceFrame& frame, int width, int height);
  bool admitTextGlyphBatch(const std::vector<TextRun>& runs, bool stroked);
  bool admitGlyphPredecode(const TextEngine& textEngine, const FontManager& fontManager,
                           FontHandle font, int glyphIndex, const FontVariationSettings& variations,
                           bool warped, bool& hasComplexity);
  bool admitPlacedGlyph(bool hasPredecodeComplexity, const Path& path);
  [[nodiscard]] std::optional<tiny_skia::Paint> makeFillPaint(const Box2d& bounds);
  [[nodiscard]] std::optional<tiny_skia::Paint> makeStrokePaint(const Box2d& bounds,
                                                                const StrokeParams& stroke);
  /**
   * The paint the glyphs of \p span fill with: the span's own solid, gradient or pattern fill, or
   * its fallback color, at the product of its `fill-opacity` and `opacity`; no paint when the
   * span's own fill is none; otherwise \p textFillPaint, the text element's fill.
   *
   * @param span The span being drawn.
   * @param textFillPaint The text element's fill paint.
   * @param textBounds The text element's bounding box, which a span's gradient maps against.
   * @param textFillColor The text element's resolved fill color.
   */
  /**
   * The staged pattern tile that \p span's own fill or stroke paints with: the tile in its span
   * pattern slot, or, when it has none, the text element's own pattern. Null when that tile was not
   * staged.
   *
   * @param span The span being drawn.
   * @param forStroke True for the span's stroke, false for its fill.
   */
  [[nodiscard]] const PatternPaintState* spanPatternTile(
      const components::ComputedTextComponent::TextSpan& span, bool forStroke) const;
  /**
   * The staged pattern tile that \p decoration's fill or stroke paints with: the tile in its
   * origin pattern slot, or the text element's own staged pattern when the origin matches it.
   *
   * @param decoration The decoration origin being painted.
   * @param forStroke True for the decoration's stroke, false for its fill.
   */
  [[nodiscard]] const PatternPaintState* decorationPatternTile(
      const components::TextDecorationOrigin& decoration, bool forStroke) const;
  /// Resolves the fill or stroke paint of \p decoration over a span of opacity \p spanOpacity.
  [[nodiscard]] std::optional<tiny_skia::Paint> resolveTextDecorationPaint(
      const components::TextDecorationOrigin& decoration, bool forStroke, double spanOpacity,
      const Box2d& textBounds);
  /// A paint sampling \p tile at \p opacity.
  [[nodiscard]] tiny_skia::Paint patternTilePaint(const PatternPaintState& tile,
                                                  float opacity) const;
  [[nodiscard]] std::optional<tiny_skia::Paint> resolveSpanFillPaint(
      const components::ComputedTextComponent::TextSpan& span,
      const std::optional<tiny_skia::Paint>& textFillPaint, const Box2d& textBounds,
      const css::Color& textFillColor);
  void drawImagePixmap(const tiny_skia::PixmapView& source, int sourceWidth, int sourceHeight,
                       const ImageParams& params);
  [[nodiscard]] tiny_skia::Pixmap createTransparentPixmap(int width, int height) const;
  /**
   * Builds the base paint for a pixmap composite into \p destination.
   *
   * @param destination Surface the composite writes to.
   * @param quality Sampling filter for the source pixmap.
   */
  [[nodiscard]] tiny_skia::PixmapPaint makePixmapPaint(const tiny_skia::Pixmap& destination,
                                                       tiny_skia::FilterQuality quality) const;
  void compositePixmapInto(tiny_skia::Pixmap& destination, const tiny_skia::Pixmap& pixmap,
                           double opacity, MixBlendMode blendMode = MixBlendMode::Normal);
  void compositePixmap(const tiny_skia::Pixmap& pixmap, double opacity,
                       MixBlendMode blendMode = MixBlendMode::Normal);
  void maybeWarnUnsupportedText();
  /// Returns retained storage for \p sourceEntity, or an empty target when this draw must
  /// rasterize.
  [[nodiscard]] RetainedTarget retainedTargetFor(const EntityHandle& sourceEntity);
  /// Returns the identity of the clip mask now in effect, assigning a new one if it changed.
  ///
  /// @param depth Position of this clip in the clip stack, outermost being zero.
  [[nodiscard]] std::uint64_t assignClipEpoch(std::size_t depth);

  bool verbose_ = false;
  bool antialias_ = true;
  bool warnedUnsupportedText_ = false;
  RenderViewport viewport_;
  PaintParams paint_;

  /// Top-level frame buffer.
  ///
  /// Storage model: every pixmap this backend owns, `frame_` included, holds
  /// premultiplied RGBA8, matching tiny-skia's native format. No draw pays for
  /// a per-pixel unpremultiply on store, and no composite into `frame_` pays
  /// for a premultiply-blend-unpremultiply round trip. \ref takeSnapshot
  /// converts once, on the way out, and is the only place it happens. That
  /// is worth roughly a 1.9x median settled-frame speedup across the CPU
  /// benchmark scenes.
  ///
  /// The cost is precision at low alpha: premultiplying before the float-to-u8
  /// store quantizes RGB, so straight (17,17,17,6) stores as premultiplied
  /// (0,0,0,6) and unpremultiplying cannot recover the 17s. Heavily antialiased
  /// edges of dark shapes shift by a few units as a result, measured at no more
  /// than 4/255 once composited over an opaque background. A straight-alpha
  /// store cannot lose that, because it never multiplies before rounding.
  ///
  /// This backend used to ask tiny-skia to unpremultiply on store instead, and
  /// that stage lived only in the float raster pipeline, so it was quietly
  /// pinning root draws to that pipeline too. \ref makePixmapPaint keeps that
  /// pin for composites into this buffer, deliberately: dropping it as well let
  /// the 8-bit compose path land opaque pixels at alpha 250. Keeping it costs
  /// nothing measurable, so the speedup above comes from removing the
  /// conversion stages, not from the 8-bit pipeline.
  tiny_skia::Pixmap frame_;
  Transform2d deviceFromLocalTransform_;
  std::vector<Transform2d> deviceFromLocalTransformStack_;
  std::optional<ClipMask> currentClipMask_;
  std::vector<std::optional<ClipMask>> clipStack_;
  std::vector<bool> clipRestoreStack_;
  bool clipMaskAllocationRejected_ = false;
  tiny_skia::Pixmap rejectedPixmap_;
  std::vector<SurfaceFrame> surfaceStack_;
  std::vector<bool> filterLayerStack_;
  std::size_t rejectedFilterDepth_ = 0;
  /// Surface-stack depth beneath each open isolated, mask and filter layer, in push order. A
  /// filter stage that reads the backdrop skips the filtered element's own layers through it.
  std::vector<std::size_t> layerBackdropDepths_;
  std::shared_ptr<components::FilterExecutionBudget> filterExecutionBudget_ =
      std::make_shared<components::FilterExecutionBudget>();
  bool ownsFilterExecutionBudget_ = true;
  std::shared_ptr<RendererFilterPreparationBudget> filterPreparationBudget_ =
      std::make_shared<RendererFilterPreparationBudget>();
  bool ownsFilterPreparationBudget_ = true;
  std::shared_ptr<RendererCssMaskRasterWorkBudget> cssMaskRasterWorkBudget_ =
      std::make_shared<RendererCssMaskRasterWorkBudget>();
  bool ownsCssMaskRasterWorkBudget_ = true;
  std::shared_ptr<RendererDrawBudget> drawBudget_ = std::make_shared<RendererDrawBudget>();
  bool ownsDrawBudget_ = true;
  std::shared_ptr<RendererSurfaceBudget> surfaceBudget_ = std::make_shared<RendererSurfaceBudget>();
  bool ownsSurfaceBudget_ = true;
  std::shared_ptr<RendererTextMaterializationBudget> textMaterializationBudget_ =
      std::make_shared<RendererTextMaterializationBudget>();
  bool ownsTextMaterializationBudget_ = true;
  bool failNextLocalFilterRasterAllocationForTesting_ = false;
  std::size_t frameResourceScopeDepth_ = 0;
  std::shared_ptr<DashedPathWorkBudget> dashedPathWorkBudget_;
  std::shared_ptr<tiny_skia::LinearPathBudget> polygonBudget_ =
      std::make_shared<tiny_skia::LinearPathBudget>();
  /// Most outline points one stroke expansion may emit; a stroke past it rejects the draw budget.
  std::size_t strokeOutputPointLimit_ = Path::kMaximumStrokeOutputPoints;
  std::optional<PatternPaintState> patternFillPaint_;
  std::optional<PatternPaintState> patternStrokePaint_;
  SpanPatternTiles spanPatternTiles_;

  /// Staging buffer for image and bitmap payloads that have to be row-packed or premultiplied
  /// before tiny-skia can view them. Held across draws so a repeated compose reuses one
  /// allocation; only live for the duration of a single draw call, which never nests.
  ///
  /// Residency tradeoff: the buffer grows to the largest payload staged through it and is never
  /// shrunk, so one large bitmap draw leaves a payload-sized allocation resident for the
  /// renderer's lifetime. That is bounded by the largest single payload rather than by the
  /// number of draws, and it buys an acquire/release pair per converting draw; a caller that
  /// stages one outsized payload and then only small ones would need a shrink policy this
  /// buffer deliberately does not have.
  std::vector<std::uint8_t> pixelScratch_;

  /// @see frameCounters()
  RendererTinySkiaFrameCounters frameCounters_;

  /// Registry whose conversion-cache invalidation listeners this renderer has already verified
  /// during the current frame, so the check costs one context-store lookup per frame per
  /// document rather than one per draw. Cleared at each frame boundary, which bounds the
  /// comparison to a window in which no registry can be freed and reallocated at the same
  /// address. Never dereferenced.
  const Registry* cacheWiringCheckedRegistry_ = nullptr;

  bool retainedSpansEnabled_ = false;
  std::size_t retainedSpanBudgetBytes_ = RetainedSpanDocumentState::kDefaultBudgetBytes;
  RetainedSpanStats retainedSpanStats_;
  /// Counts this renderer's frames, which is only used to notice that a new frame started.
  std::uint64_t frameIndex_ = 0;
  /// Identity of the current frame within the document being drawn, taken from the document on
  /// the frame's first retainable draw. Zero until then, which no entry can match.
  std::uint64_t frameToken_ = 0;
  /// The value of `frameIndex_` `frameToken_` was taken for.
  std::uint64_t frameTokenIndex_ = 0;
  /// Identity of the clip mask now in effect, zero when there is none.
  std::uint64_t clipEpoch_ = 0;
  /// Next identity to issue. Starts at one so zero stays reserved for "no clip".
  std::uint64_t nextClipEpoch_ = 1;
  std::vector<std::uint64_t> clipEpochStack_;
  std::vector<ClipEpochSlot> clipEpochSlots_;
  bool clipEpochRetentionActive_ = false;
  /// Surface size the remembered clip masks were built against.
  tiny_skia::IntSize previousFrameSize_;
};

}  // namespace donner::svg
