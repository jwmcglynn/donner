#pragma once
/// @file

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/editor/FrameCostBreakdown.h"
#include "donner/editor/FramePresentation.h"
#include "donner/editor/GlTextureCache.h"
#include "donner/editor/LayerInspectorDiagnostics.h"
#include "donner/editor/RenderWorker.h"
#include "donner/editor/SelectTool.h"

namespace donner::editor::repro {

/// Worker scheduling mode for deterministic GL replay tests.
///
/// Both deterministic modes also run the render coordinator's scheduling windows (canvas-commit
/// throttle, raster settle, retry pacing) on recorded frame time instead of the steady clock. That
/// clock reads each frame's `timestampSeconds`, so a synthesized multi-frame replay must advance
/// it.
enum class GlRnrReplayWorkerScheduling {
  Realtime,          //!< Preserve normal wall-clock worker scheduling.
  DrainEachFrame,    //!< Wait for active worker renders before each frame poll.
  HoldFramesBehind,  //!< Hold completed results for a fixed number of frame polls.
};

/// Output crop mode for GL framebuffer replay captures.
enum class GlRnrReplayCropMode {
  Full,            //!< Capture the entire editor framebuffer.
  RenderPane,      //!< Capture the render-pane rectangle.
  DocumentCanvas,  //!< Capture the visible document canvas clipped to the render pane.
};

/// Options for replaying an `.rnr` file through the real OpenGL editor shell.
struct GlRnrReplayOptions {
  /// Path to the `.rnr` recording.
  std::filesystem::path rnrPath;
  /// Optional SVG path override. When empty, the SVG path is resolved from the `.rnr` metadata.
  std::optional<std::filesystem::path> svgPathOverride;
  /// Directory where captured PNGs will be written.
  std::filesystem::path outputDir = "/tmp";
  /// Explicit frame indices to capture.
  std::set<std::uint64_t> captureFrames;
  /// Capture the frame containing the Nth left mouse-down.
  std::optional<int> captureLeftMouseDownOrdinal;
  /// Stop replay after this frame index.
  std::optional<std::uint64_t> maxFrame;
  /// Crop applied before writing captured PNGs.
  GlRnrReplayCropMode cropMode = GlRnrReplayCropMode::Full;
  /// Pace replay by recorded timestamps.
  bool pace = true;
  /// Replay-only worker scheduling control.
  GlRnrReplayWorkerScheduling workerScheduling = GlRnrReplayWorkerScheduling::Realtime;
  /// Number of frame polls to hold each completed worker result in HoldFramesBehind mode.
  int holdFramesBehind = 0;
  /// Replay-only fixed render delay injected into the async worker.
  int workerRenderDelayMsForTesting = 0;
  /// First frame to hold queued workers before document acquisition, or -1 to disable.
  int workerDocumentAccessHoldStartFrame = -1;
  /// Frame to release the document-acquisition hold and drain the submitted render.
  int workerDocumentAccessHoldEndFrame = -1;
  /// First frame without UI text measurements, or -1 to disable fault injection.
  int textChromeMeasurementHoldStartFrame = -1;
  /// Resume measurements here, draining workers before this and subsequent frames.
  int textChromeMeasurementHoldEndFrame = -1;
  /// Drive canvas tool input from recorded document coordinates instead of GUI screen hit-testing.
  bool driveDocumentSpaceInput = false;
  /// Set the source pane's animation target visible before the first frame.
  ///
  /// Frame zero captures the beginning of the slide-in transition.
  bool sourcePaneVisible = false;
  /// Start with the sample picker open, matching a fresh editor launch.
  bool showWelcome = false;
  /// Render without compositor tiles for an independent pixel reference capture.
  bool compositedOff = false;
  /// Suppress non-document render-pane chrome when writing captures.
  bool contentOnlyCapture = false;
  /// Read retained GPU textures back to count diagnostic pixels. Expensive and disabled unless a
  /// diagnostics consumer explicitly requests it.
  bool collectTexturePixelStats = false;
  /// Show the native editor window while replaying.
  bool visible = false;
};

/// One PNG written by \ref RunGlRnrReplay.
struct GlRnrReplayCapture {
  /// Repro frame index captured.
  std::uint64_t frameIndex = 0;
  /// Human-readable capture reason.
  std::string reason;
  /// Absolute path to the written PNG.
  std::filesystem::path path;
  /// Document source observed when this frame was captured, if a document was loaded.
  std::optional<std::string> documentSource;
};

/// Per-frame texture tile diagnostics captured during GL replay.
struct GlRnrReplayTileDiagnostics {
  /// Object owning this independently rasterized layer.
  Entity layerEntity = entt::null;
  /// Stable texture-cache tile id.
  std::string id;
  /// Segment/layer tile kind.
  RenderResult::CompositedTile::Kind kind = RenderResult::CompositedTile::Kind::Segment;
  /// Raster payload generation.
  std::uint64_t generation = 0;
  /// Texture dimensions in pixels.
  Vector2i bitmapDimsPx = Vector2i::Zero();
  /// Raster canvas size that produced the texture payload.
  Vector2i rasterCanvasSize = Vector2i::Zero();
  /// Tile origin in document/canvas coordinates.
  Vector2d canvasOffsetDoc = Vector2d::Zero();
  /// Tile dimensions in document/canvas units.
  Vector2d bitmapDimsDoc = Vector2d::Zero();
  /// Drag translation represented by the presented tile.
  Vector2d dragTranslationDoc = Vector2d::Zero();
  /// Effective drag translation used by the render-pane presenter this frame.
  Vector2d presentedDragTranslationDoc = Vector2d::Zero();
  /// Affine transform represented by the presented tile.
  Transform2d documentFromCachedDocument = Transform2d();
  /// Effective affine transform used by the render-pane presenter this frame.
  Transform2d presentedDocumentFromCachedDocument = Transform2d();
  /// Backend texture/view handle, represented as an integer for diagnostics.
  std::uint64_t textureHandle = 0;
  /// Number of green pixels found in an explicitly collected retained-texture readback.
  int textureGreenPixels = 0;
  /// Number of nontransparent pixels found in an explicitly collected retained-texture readback.
  int textureNonTransparentPixels = 0;
  /// True when a renderer texture snapshot was available for pixel diagnostics.
  bool hasTextureSnapshot = false;
  /// True when the tile reused an existing texture with metadata-only geometry.
  bool metadataOnly = false;
  /// True when this tile represents the active drag target.
  bool isDragTarget = false;
};

/// Per-frame diagnostics captured during GL replay.
struct GlRnrReplayFrameDiagnostics {
  /// One Layers-panel row thumbnail exposed to replay diagnostics.
  struct RowThumbnail {
    /// Visible row label.
    std::string displayName;
    /// Stable row id used for thumbnail texture cache keys.
    std::uint64_t stableId = 0;
    /// Cached thumbnail bitmap dimensions, or zero when the row has no raster thumbnail.
    Vector2i bitmapDimsPx = Vector2i::Zero();
  };

  /// Layers-panel thumbnail refresh diagnostics.
  struct ThumbnailRefreshStats {
    /// Document frame version observed during the refresh.
    std::uint64_t documentFrameVersion = 0;
    /// Visible row count after refreshing the model.
    std::size_t rowCount = 0;
    /// Number of row thumbnails rasterized through Donner during this refresh.
    std::size_t renderedCount = 0;
    /// Number of cached row thumbnails reused during this refresh.
    std::size_t reusedCount = 0;
    /// Number of rows skipped because the canvas render tree had pending invalidation.
    std::size_t skippedForCanvasInvalidationCount = 0;
    /// Wall time spent in thumbnail rasterization work.
    double renderMs = 0.0;
  };

  /// Repro frame index.
  std::uint64_t frameIndex = 0;
  /// Canvas freshness classification used by the layer inspector.
  CanvasFreshness canvasFreshness = CanvasFreshness::Current;
  /// Status suffix rendered beside document canvas diagnostics.
  std::string statusSuffix;
  /// Canvas size implied by the current viewport.
  Vector2i viewportDesiredCanvas = Vector2i::Zero();
  /// Render-pane content size used to choose a full or viewport-bounded raster.
  Vector2d viewportPaneSize = Vector2d::Zero();
  /// Actual output surface size after viewport bounding.
  Vector2i rasterOutputSize = Vector2i::Zero();
  /// Canvas size committed to the document path used by the editor shell.
  Vector2i documentCanvas = Vector2i::Zero();
  /// Canvas size last rasterized by the compositor.
  Vector2i compositorCanvas = Vector2i::Zero();
  /// Metadata-only composited tiles skipped during the last upload.
  int metadataOnlyMissCount = 0;
  /// Duplicate live texture handles found across different tile ids.
  int duplicateLiveTextureCount = 0;
  /// Current live document frame version.
  std::uint64_t documentFrameVersion = 0;
  /// Last document frame version published to the presentation.
  std::uint64_t displayedDocVersion = 0;
  /// Missing presentation proof, including an unmeasured editing revision.
  FramePresentationFailure frameRepairFailure = FramePresentationFailure::None;
  /// Document version represented by the current immediate overlay snapshot, if any.
  std::optional<std::uint64_t> immediateOverlayDocumentVersion;
  /// Identity of the immutable frame shared by artwork and chrome.
  std::uint64_t presentationFrameId = 0;
  /// Raster and geometry provenance of that frame.
  PresentationIdentity presentationIdentity;
  /// Whether that frame applied pointer intent to independently movable captured pixels.
  bool presentationFollowsPointer = false;
  /// Absolute object poses that frame presents.
  std::vector<PresentationPose> presentedPoses;
  /// Selected entity eligible for composited presentation, or entt::null.
  Entity selectedCompositedEntity = entt::null;
  /// Whether the last document flush applied commands.
  bool lastFlushAppliedCommands = false;
  /// Whether the last document flush replaced the document.
  bool lastFlushReplacedDocument = false;
  /// Whether the last document flush removed any element.
  bool lastFlushRemovedElements = false;
  /// Entities whose cached composited pixels were invalidated by the last flush.
  std::vector<Entity> lastFlushCacheInvalidatedElements;
  /// True when the shell is carrying a render request into a later frame.
  bool requestRenderAtEndOfFrame = false;
  /// Selected entity whose promoted pixels are known stale, or entt::null.
  Entity pendingSelectedLayerRasterizationEntity = entt::null;
  /// Document version at which the selected-layer rasterization was requested.
  std::uint64_t pendingSelectedLayerRasterizationVersion = 0;
  /// Selected element's raw `style` attribute, if present.
  std::optional<std::string> selectedStyleAttribute;
  /// Selected element's parsed local style fill, if present.
  std::optional<std::string> selectedLocalStyleFill;
  /// Selected element's existing computed fill, if present.
  std::optional<std::string> selectedComputedFill;
  /// Selected element's renderer-instance resolved fill, if present.
  std::optional<std::string> selectedRenderingInstanceFill;
  /// Selected element's raw `d` attribute, if present.
  std::optional<std::string> selectedPathDataAttribute;
  /// Selected element's text content, if it is a `<text>` element.
  std::optional<std::string> selectedTextContent;
  /// Presentation-cache resource counters captured after the frame.
  PresentationResourceStats presentationResources;
  /// Presentation coverage (bounded raster + overview infill) after the frame.
  PresentationCoverageDiagnostics presentationCoverage;
  /// Number of retained overview tiles available as zoom/pan infill.
  std::size_t overviewTileCount = 0;
  /// Render-pane ImGui window scroll state (must stay zero; the canvas pane
  /// never window-scrolls).
  float renderPaneScrollY = 0.0f;
  float renderPaneScrollMaxY =
      0.0f;  //!< Maximum vertical render-pane scroll offset observed during replay.

  /// Latest editor rendering cost counters.
  FrameCostBreakdown frameCost;
  /// Active drag transform driving the presenter, if any.
  std::optional<SelectTool::ActiveDragPreview> activeDragPreview;
  /// Whether the Select tool still has a live pointer drag, independent of retained release poses.
  bool selectionDragging = false;

  /// Drag transform represented by the displayed cached content, if any.
  std::optional<SelectTool::ActiveDragPreview> displayedDragPreview;
  /// Replay worker scheduling mode used for this frame.
  GlRnrReplayWorkerScheduling replayWorkerScheduling = GlRnrReplayWorkerScheduling::Realtime;
  /// Replay-only worker render delay in milliseconds.
  int replayWorkerRenderDelayMsForTesting = 0;
  /// Configured number of frame polls to hold each completed worker result.
  int replayHoldFramesBehind = 0;
  /// Number of completed worker results intentionally withheld during this frame.
  std::uint64_t replayResultHoldPollsThisFrame = 0;
  /// True when replay scheduling intentionally withheld a completed worker result this frame.
  bool replayResultWithheld = false;
  /// Paint-order texture state currently visible to the presenter.
  std::vector<GlRnrReplayTileDiagnostics> tiles;
  /// Layers-panel row thumbnail bitmaps currently cached by the shell.
  std::vector<RowThumbnail> rowThumbnails;
  /// Layers-panel thumbnail refresh diagnostics.
  ThumbnailRefreshStats thumbnailRefreshStats;
};

/// Result of a GL replay run.
struct GlRnrReplayResult {
  /// Captures written during replay.
  std::vector<GlRnrReplayCapture> captures;
  /// Per-frame diagnostics gathered after each editor frame runs.
  std::vector<GlRnrReplayFrameDiagnostics> frameDiagnostics;
  /// Selection label after the last replayed frame.
  std::optional<std::string> finalSelectedElementLabel;
  /// Document source after the last replayed frame, for asserting that
  /// gesture writebacks durably reached the DOM + source (nullopt when no
  /// document was loaded).
  std::optional<std::string> finalDocumentSource;
  /// True when replay could not run because the host provides no usable GL
  /// context (a headless / GPU-less environment with no software-GL fallback,
  /// e.g. GitHub-hosted macOS). Callers should treat this as "skip" rather than
  /// "fail": it reflects a missing environment capability, not a code defect.
  bool glUnavailable = false;
};

/**
 * Parse a CLI/MCP crop-mode string.
 *
 * @param value String value such as `full`, `render-pane`, or `document-canvas`.
 */
[[nodiscard]] std::optional<GlRnrReplayCropMode> ParseGlRnrReplayCropMode(std::string_view value);

/**
 * File suffix for a crop mode.
 *
 * @param cropMode Output crop mode.
 */
[[nodiscard]] std::string_view GlRnrReplayCropModeSuffix(GlRnrReplayCropMode cropMode);

/**
 * Return the pixel scale between a captured framebuffer and ImGui's logical display.
 *
 * @param framebufferSize Captured framebuffer dimensions in physical pixels.
 * @param logicalDisplaySize ImGui display dimensions in logical pixels.
 * @return Per-axis framebuffer pixels per logical pixel, or (1, 1) for invalid dimensions.
 */
[[nodiscard]] Vector2d GlRnrReplayFramebufferFromLogicalScale(const Vector2i& framebufferSize,
                                                              const Vector2d& logicalDisplaySize);

/**
 * Replay an `.rnr` recording through `EditorShell`, capture the OpenGL
 * framebuffer, and write requested frames as PNGs.
 *
 * @param options Replay and capture options.
 * @param result Output capture list.
 * @param error Human-readable error on failure.
 */
[[nodiscard]] bool RunGlRnrReplay(const GlRnrReplayOptions& options, GlRnrReplayResult* result,
                                  std::string* error);

}  // namespace donner::editor::repro
