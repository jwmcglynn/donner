#pragma once
/// @file

#include <memory>
#include <span>
#include <vector>

#include "donner/base/ThreadingConfig.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/RendererOptions.h"

namespace donner::svg {

/**
 * Placement of one document inside a shared atlas render target.
 *
 * @see RenderDocumentsToAtlasImage
 */
struct AtlasDocumentPlacement {
  /// Document to rasterize. Must outlive the atlas call; null entries are skipped.
  ///
  /// Outliving the call is a hard requirement, not a lifetime convenience. A
  /// GPU backend keeps each document's resident geometry and bind groups in
  /// state owned by that document and consumes them when the frame is
  /// submitted, so a document released before this call returns frees buffers
  /// the recorded draws still reference and its tile comes back blank. Callers
  /// bounding peak memory must therefore shrink the batch, not shorten a
  /// document's lifetime inside one.
  SVGDocument* document = nullptr;
  /// Top-left corner of this document's tile, in atlas device pixels.
  Vector2i originPx = Vector2i::Zero();
};

/**
 * Rasterize several documents into one render target and retain the backend-native result.
 *
 * Snapshot-capable backends return a GPU texture. Software backends return CPU pixels. A backend
 * that advertises snapshot compositing but refuses the snapshot returns an empty image rather than
 * falling back to a readback.
 *
 * @param renderer Backend instance used for the atlas pass.
 * @param placements Documents and their atlas origins. Tiles must not overlap.
 * @param atlasSizePx Atlas dimensions in device pixels.
 * @return Backend-native atlas image, or an empty image when capture is refused.
 */
[[nodiscard]] RendererImage RenderDocumentsToAtlasImage(
    RendererInterface& renderer, std::span<const AtlasDocumentPlacement> placements,
    Vector2i atlasSizePx);

/**
 * Rasterize several documents into one render target and read it back once.
 *
 * Each document is drawn at its own atlas origin inside a single
 * `beginFrame`/`endFrame` window, so the whole set costs exactly one
 * GPU-to-CPU readback instead of one per document. Where a readback is a round
 * trip through an asynchronous buffer mapping - WebGPU in a browser - that
 * difference dominates: N serialized readback latencies collapse into one.
 *
 * Every tile renders as it would standalone: each document is prepared and
 * traversed through the same driver path, translated by its origin. Slicing the
 * returned atlas therefore yields per-document bitmaps identical to rendering
 * each document on its own.
 *
 * Peak memory scales with the batch, because every document has to stay alive
 * until the frame is submitted. That cost is not small - fourteen editor icons
 * in one batch measured a 101.5 MB Wasm boot heap high-water against under
 * 32 MB in small batches - so a caller with many documents should split them
 * across several calls and trade a few readbacks for the headroom.
 *
 * @param renderer Backend instance used for the atlas pass.
 * @param placements Documents and their atlas origins. Tiles must not overlap.
 * @param atlasSizePx Atlas dimensions in device pixels, large enough to contain
 *   every placed tile.
 * @return The atlas bitmap, or an empty bitmap when nothing could be rendered.
 */
[[nodiscard]] RendererBitmap RenderDocumentsToAtlasBitmap(
    RendererInterface& renderer, std::span<const AtlasDocumentPlacement> placements,
    Vector2i atlasSizePx);

/**
 * Backend-agnostic renderer that resolves to the active build backend (tiny-skia by default, or
 * Geode).
 *
 * Typical usage:
 * ```cpp
 * Renderer renderer;
 * renderer.draw(document);
 * renderer.save("output.png");
 * ```
 *
 * A renderer prepares frames on the default task scheduler unless its \ref RendererOptions name
 * another scheduler or ask for serial rendering. It is still synchronous: `draw()` returns when the
 * frame is complete, and a renderer is used from one thread at a time.
 *
 * The `draw()` method handles the full rendering pipeline internally: computing styles, building
 * the render tree, and rasterizing. For frame-based rendering (e.g., in a viewer), use
 * `beginFrame()` / `endFrame()` directly via the \ref RendererInterface API.
 */
class Renderer : public RendererInterface {
public:
  /**
   * Creates a renderer for the active backend.
   *
   * @param options Verbosity, the Geode device, and the scheduler for frame preparation. The
   *   default options prepare frames on `tasks::DefaultTaskScheduler()`; see \ref RendererOptions.
   */
  [[gnu::always_inline]] explicit Renderer(const RendererOptions& options = {})
      : Renderer(options,
                 options.threading == RendererThreading::Scheduled && options.scheduler == nullptr
                     ? DefaultPreparationScheduler()
                     : GivenPreparationScheduler(options)) {}

  /// Destructor.
  ~Renderer() override;

  /// Move constructor.
  Renderer(Renderer&&) noexcept;

  /// Move assignment operator.
  Renderer& operator=(Renderer&&) noexcept;

  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;

  /**
   * Draws the SVG document using the active backend.
   *
   * @param document The SVG document to render.
   */
  void draw(SVGDocument& document) override;

  /**
   * Draws the SVG document using the active backend and reports the warnings found while
   * preparing it, such as unresolved references or the parse warnings of an SVG document loaded
   * for `<use href="other.svg#id">`.
   *
   * Without a sink, \ref draw(SVGDocument&) discards these warnings, or prints them to stderr when
   * the renderer was created in verbose mode.
   *
   * ```cpp
   * ParseWarningSink warnings;
   * renderer.draw(document, warnings);
   * for (const ParseDiagnostic& warning : warnings.warnings()) {
   *   std::cout << warning << "\n";
   * }
   * ```
   *
   * The consumer of a \ref ParseWarningSink::Streaming sink runs at the end of the draw, without
   * access to the document unless the caller has it.
   *
   * @param document The SVG document to render.
   * @param warningSink Receives preparation warnings.
   */
  void draw(SVGDocument& document, ParseWarningSink& warningSink) override;

  /**
   * Rasterize a single \ref SVGElement and its descendant subtree to an image
   * fitted into a target box.
   *
   * This renders just the given element + its descendants through an isolated
   * offscreen instance of this renderer, scaled and centered into @p sizePx with
   * a transparent background. The requested size is a maximum thumbnail extent:
   * the returned image dimensions are computed from the element's nonzero-
   * opacity painted geometry bounds and may be narrower or shorter than
   * @p sizePx. Layers whose visible bounds cover the root SVG viewBox fit the
   * canvas-visible bounds into the preview cell. The element's own paint and
   * transform are honored. The bounds are clipped to the root SVG viewBox when
   * present so thumbnails show the document-canvas-visible part of a layer;
   * other ancestor clips and opacity are intentionally ignored so the preview
   * shows the element's own artwork rather than how it happens to be clipped in
   * context.
   *
   * The document root is the exception: an image of the root element is an
   * image of the document, so when the root has a canvas background (CSS
   * `background-color` on the outermost `<svg>`), that background fills the
   * whole canvas and the image covers the canvas plus any painted geometry
   * beyond it. As in a full render, the background is painted inside the root's
   * own opacity, filter, clip-path and mask (CSS Compositing 1 section 8.3). Such an image is
   * returned even when the root has no painted content. Descendant elements never show the canvas
   * background.
   *
   * The element's owning document is prepared for rendering under write access
   * for this isolated draw, then its pending render invalidation state is
   * restored so previews do not consume dirty flags needed by another renderer.
   *
   * A GPU backend keeps the result in a sampleable texture and a software
   * backend returns pixels; \ref RendererImage hides the difference, reading the
   * texture back on demand for callers that need pixels.
   *
   * @param element Element whose subtree should be rasterized.
   * @param sizePx Maximum image dimensions in device pixels. Both axes must be
   *   positive; otherwise an empty image is returned.
   * @return The rendered image, with a transparent background except for the
   *   root's canvas background described above. Returns an empty
   *   \ref RendererImage when the element has no renderable geometry (and, for
   *   the root, no canvas background), when its painted bounds are not finite,
   *   or when the inputs are degenerate.
   */
  [[nodiscard]] RendererImage renderElement(SVGElement element, Vector2i sizePx);

  /**
   * Renders one image per element, like \ref renderElement, but prepares the document only once.
   * Use this for several elements of a document that may not be prepared for rendering yet.
   *
   * @param elements Elements whose subtrees should be rasterized. All must be in the same document.
   * @param sizePx Maximum dimensions of each image in device pixels.
   * @return The images, in the order of \p elements. An image is empty where \ref renderElement
   *   would return an empty image.
   */
  [[nodiscard]] std::vector<RendererImage> renderElements(std::span<const SVGElement> elements,
                                                          Vector2i sizePx);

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

  /// Preserve the current backend target for an append pass when supported.
  void setPreserveTargetOnBeginFrame(bool preserve) override;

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
  void pushMask(const std::optional<Box2d>& maskBounds) override;

  /// Begins mask rendering with an explicit luminance or alpha coverage mode.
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

  /// Begins an offscreen layer to be composited into the active mask buffer.
  void pushMaskCompositeLayer(MaskCompositeMode mode) override;

  /// Ends the active mask-composite layer and composites it into the active mask buffer.
  void popMaskCompositeLayer() override;

  /**
   * Begins pattern tile recording.
   *
   * @param tileRect Tile bounds in pattern space.
   * @param targetFromPattern Transform from pattern tile space to target space.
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
   * Draws a CPU-readable bitmap into the given target rectangle.
   *
   * @param bitmap The bitmap to draw.
   * @param params Image placement parameters.
   */
  void drawBitmap(const RendererBitmap& bitmap, const ImageParams& params) override;

  /// Draws a backend-owned texture snapshot when the active backend supports it.
  bool drawTextureSnapshot(const RendererTextureSnapshot& texture, const Box2d& targetRect,
                           double opacity = 1.0, bool pixelated = false) override;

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

  /// Captures a CPU-readable premultiplied snapshot when supported by the active backend.
  [[nodiscard]] RendererBitmap takePremultipliedSnapshot() const override;

  /// Forwards cancellation-aware CPU snapshot capture to the active backend.
  [[nodiscard]] RendererBitmap takeSnapshotInterruptibly(
      const std::function<bool()>& shouldCancel) const override;

  /// Consume readback diagnostics from the active backend.
  [[nodiscard]] RendererReadbackStats consumeReadbackStats() override;
  [[nodiscard]] RendererReadbackStats peekReadbackStats() const override;

  /// Captures a backend-owned GPU texture snapshot when the active backend supports it.
  [[nodiscard]] std::shared_ptr<const RendererTextureSnapshot> takeTextureSnapshot() override;

  /// Borrows the current backend-owned GPU texture for a synchronous presentation operation.
  [[nodiscard]] const RendererTextureSnapshot* borrowTextureSnapshot()
      UTILS_LIFETIME_BOUND override;

  /// Returns true when the active backend can compose offscreen texture snapshots on its device.
  [[nodiscard]] bool supportsTextureSnapshotCompositing() const override;

  /// Returns true when this backend requires direct texture presentation.
  [[nodiscard]] bool requiresTextureSnapshotPresentation() const override;

  /// Forwards bounded-resource diagnostics to the active backend.
  [[nodiscard]] RendererResourceStats resourceStats() const override;

  [[nodiscard]] RendererFilterPreparationBudget* filterPreparationBudget() override;
  [[nodiscard]] RendererCssMaskRasterWorkBudget* cssMaskRasterWorkBudget() override;

  /// Creates an offscreen renderer of the active backend type.
  [[nodiscard]] std::unique_ptr<RendererInterface> createOffscreenInstance() const override;

  /// Forwards the test-only in-constructor hook to the active backend.
  void setOffscreenCreationHookForTesting(std::function<void()> hook) override;

  /// Forwards the test-only surface budget limits to the active backend.
  void replaceSurfaceBudgetLimitsForTesting(RendererSurfaceBudget::Limits limits) override;

  /// Forwards filter-budget chunk diagnostics from the active backend.
  [[nodiscard]] std::uint64_t filterBudgetChunksForTesting() const override;

  /// Forwards \ref RendererInterface::setDebugGeometryOverlay to the
  /// active backend (no-op for backends without a debug overlay).
  void setDebugGeometryOverlay(bool enabled) override;

  /// Whether the active backend's geometry debug overlay is enabled.
  [[nodiscard]] bool debugGeometryOverlay() const override;

  /// Forwards \ref RendererInterface::setMaximumGlyphs to the active backend.
  void setMaximumGlyphs(std::size_t maximumGlyphs) override;

  /// The active backend's glyph cap.
  [[nodiscard]] std::size_t maximumGlyphs() const override;

  /**
   * Saves the last rendered frame to a PNG file.
   *
   * @param filename The output PNG filename.
   * @return True if the file was written.
   */
  bool save(const char* filename);

  /**
   * Returns the rendered width in pixels.
   *
   * @return The rendered width.
   */
  [[nodiscard]] int width() const override;

  /**
   * Returns the rendered height in pixels.
   *
   * @return The rendered height.
   */
  [[nodiscard]] int height() const override;

private:
  // The public constructor selects the scheduler in the caller, always inlined, so a caller whose
  // options are constant and select no scheduler (such as `RendererThreading::Serial`) links
  // neither the default scheduler nor the scheduled style pass. A size-optimized build would not
  // inline it otherwise, and the editor's WebAssembly module, whose renderers are serial, would
  // carry both. The options must reach this constructor at the call site: forwarding them through
  // `std::make_unique` or `std::optional::emplace` keeps both branches, so construct the renderer
  // there and move it. `//donner/editor/wasm:wasm_geode_package_size_tests` fails if the editor's
  // module links either.
  Renderer(const RendererOptions& options, StylePassScheduler preparationScheduler);

#if DONNER_THREADING_ENABLED
  /// The default scheduler.
  static StylePassScheduler DefaultPreparationScheduler();
#else
  /// With threading compiled out there is no default scheduler to prepare on.
  static StylePassScheduler DefaultPreparationScheduler() { return {}; }
#endif

  std::unique_ptr<RendererInterface> impl_;
  /// Isolated instance \ref renderElement draws element subtrees into, created on first use and
  /// reused so a per-row thumbnail batch does not rebuild backend state for every row.
  std::unique_ptr<RendererInterface> elementThumbnailRenderer_;
};

}  // namespace donner::svg
