#include "donner/editor/RenderWorker.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <limits>
#include <utility>

#if DONNER_THREADING_ENABLED
#include <thread>
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#include <emscripten/threading.h>

#include "donner/gpu/browser/BrowserGpuOwner.h"
#include "donner/gpu/browser/EmscriptenBrowserBridge.h"
#endif

#include "donner/base/AsyncifySuspendProbe.h"
#include "donner/base/FatalAbort.h"
#include "donner/base/MemoryAttribution.h"
#include "donner/base/Utils.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/editor/OverlayRenderer.h"
#include "donner/editor/SerialRenderer.h"
#ifndef __EMSCRIPTEN__
#include "donner/editor/TextToOutlines.h"
#endif
#include "donner/editor/TracyWrapper.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/internal/PresentedRootViewport.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/resources/FontCatalogTypes.h"

namespace donner::editor {

#ifdef __EMSCRIPTEN__
// clang-format off
EM_JS(void, InitializeRasterTaskYield, (), {
  if (globalThis['__donnerRasterTaskYield']) abort('raster task yield already initialized');
  const channel = new MessageChannel();
  const state = { channel, resume: null, closed: false };
  channel.port1.onmessage = () => {
    if (state.closed) return;
    const resume = state.resume;
    state.resume = null;
    if (resume) resume();
  };
  globalThis['__donnerRasterTaskYield'] = state;
  globalThis['__donnerRasterWorker'] = true;
});

EM_ASYNC_JS(void, YieldRasterTask, (), {
  const state = globalThis['__donnerRasterTaskYield'];
  if (!state || state.closed || state.resume) abort('invalid overlapping raster task yield');
  await new Promise((resolve) => {
    state.resume = resolve;
    state.channel.port2.postMessage(0);
  });
});

// Opt-in, bounded test trace: the document time of each render request, recorded after this
// worker takes document access. A test that holds this worker's task yields knows from it exactly
// which animation sample the newest rasterized frame shows. A full trace is marked, never stale.
EM_JS(void, TraceRasterDocumentTime, (double seconds), {
  const trace = globalThis['__donnerRasterRenderTrace'];
  if (!Array.isArray(trace)) return;
  if (trace.length < 256) {
    trace.push(seconds);
  } else {
    trace['overflow'] = true;
  }
});

EM_JS(void, CloseRasterTaskYield, (), {
  const state = globalThis['__donnerRasterTaskYield'];
  if (!state || state.resume) abort('raster task yield closed while pending');
  state.closed = true;
  state.channel.port1.onmessage = null;
  state.channel.port1.close();
  state.channel.port2.close();
  delete globalThis['__donnerRasterTaskYield'];
  delete globalThis['__donnerRasterWorker'];
});
// clang-format on

namespace {
/// Own one browser task channel for this raster worker's lifetime.
struct RasterTaskYieldScope {
  RasterTaskYieldScope() { InitializeRasterTaskYield(); }
  ~RasterTaskYieldScope() { CloseRasterTaskYield(); }
};
}  // namespace
#endif

SampleThumbnailRenderOutcome ClassifyTemporaryFontResources(
    std::span<const svg::FontFaceDependency> dependencies,
    svg::FontResourcePreflight::Status status) {
  switch (status) {
    case svg::FontResourcePreflight::Status::ResourceLimit:
      return SampleThumbnailRenderOutcome::ResourceLimit;
    case svg::FontResourcePreflight::Status::Ready:
    case svg::FontResourcePreflight::Status::PendingFonts: break;
    default: return SampleThumbnailRenderOutcome::RenderError;
  }
  if (std::any_of(dependencies.begin(), dependencies.end(), [](const auto& face) {
        return face.waitReason == svg::FontFaceWaitReason::RetainedBudget;
      })) {
    return SampleThumbnailRenderOutcome::ResourceLimit;
  }
  if (std::any_of(dependencies.begin(), dependencies.end(),
                  [](const auto& face) { return face.state == svg::FontFaceLoadState::Failed; })) {
    return SampleThumbnailRenderOutcome::RenderError;
  }
  if (std::any_of(dependencies.begin(), dependencies.end(),
                  [](const auto& face) { return face.state != svg::FontFaceLoadState::Loaded; })) {
    return SampleThumbnailRenderOutcome::FontsPending;
  }
  return SampleThumbnailRenderOutcome::Rendered;
}

namespace {

double ElapsedMsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
      .count();
}

std::vector<svg::FontFaceDependency> UnresolvedFontDependencies(const svg::SVGDocument& document) {
  if (!document.hasUnresolvedFontResources()) {
    return {};
  }
  return document.renderedFontDependencies();
}

RenderResult::CompositedPreview BuildFullCanvasCompositedPreview(
    const Box2d& documentViewBox, const svg::RendererBitmap& bitmap,
    std::shared_ptr<const svg::RendererTextureSnapshot> textureSnapshot, std::uint64_t generation,
    Entity entity, svg::compositor::InteractionHint interactionKind,
    const EditorRasterViewport& rasterViewport,
    std::optional<RenderRequest::DragPreview> representedDragPreview) {
  RenderResult::CompositedTile tile;
  tile.kind = RenderResult::CompositedTile::Kind::Segment;
  tile.id = "full-canvas";
  tile.generation = generation;
  tile.bitmap = textureSnapshot == nullptr ? bitmap : svg::RendererBitmap{};
  tile.textureSnapshot = std::move(textureSnapshot);
  tile.canvasOffsetDoc = rasterViewport.documentRect.topLeft - documentViewBox.topLeft;
  const Vector2i payloadDims =
      !bitmap.empty() ? bitmap.dimensions
                      : (tile.textureSnapshot != nullptr ? tile.textureSnapshot->dimensions()
                                                         : Vector2i::Zero());
  tile.bitmapDimsPx = payloadDims;
  tile.rasterCanvasSize = rasterViewport.outputSizePx;
  if (rasterViewport.documentRect.width() > 0.0 && rasterViewport.documentRect.height() > 0.0) {
    tile.bitmapDimsDoc = rasterViewport.documentRect.size();
  } else {
    tile.bitmapDimsDoc =
        Vector2d(static_cast<double>(payloadDims.x), static_cast<double>(payloadDims.y));
  }

  return RenderResult::CompositedPreview{
      .tiles = {std::move(tile)},
      .entity = entity,
      .interactionKind = interactionKind,
      .representedDragPreview = std::move(representedDragPreview),
  };
}

}  // namespace

namespace {

/// Returns the presented root viewBox when it has a positive size, or a fallback box covering
/// \p fallbackSizePx when absent or zero-sized.
Box2d UsableDocumentViewBox(const svg::SVGDocument& document, const Vector2i& fallbackSizePx) {
  if (const std::optional<Box2d> viewBox = svg::internal::PresentedRootViewBox(document);
      viewBox && !viewBox->isEmpty()) {
    return *viewBox;
  }
  return Box2d::FromXYWH(0.0, 0.0, static_cast<double>(fallbackSizePx.x),
                         static_cast<double>(fallbackSizePx.y));
}

EditorRasterViewport EffectiveRasterViewportForRequest(svg::SVGDocument& document,
                                                       const EditorRasterViewport& requested) {
  if (requested.outputSizePx.x > 0 && requested.outputSizePx.y > 0 &&
      requested.semanticCanvasSizePx.x > 0 && requested.semanticCanvasSizePx.y > 0) {
    return requested;
  }

  EditorRasterViewport fallback;
  fallback.outputSizePx = document.canvasSize();
  fallback.semanticCanvasSizePx = fallback.outputSizePx;
  fallback.documentRect = UsableDocumentViewBox(document, fallback.outputSizePx);
  fallback.outputFromDocument = document.canvasFromDocumentTransform();
  return fallback;
}

bool ContainsEntity(const std::vector<Entity>& entities, Entity entity) {
  return std::ranges::find(entities, entity) != entities.end();
}

void AppendUniqueEntity(std::vector<Entity>* entities, Entity entity) {
  if (entity != entt::null && !ContainsEntity(*entities, entity)) {
    entities->push_back(entity);
  }
}

std::vector<Entity> DragPreviewEntities(const RenderRequest::DragPreview& preview) {
  std::vector<Entity> entities;
  entities.reserve(1u + preview.extraEntities.size());
  AppendUniqueEntity(&entities, preview.entity);
  for (Entity entity : preview.extraEntities) {
    AppendUniqueEntity(&entities, entity);
  }
  return entities;
}

struct RenderedPresentationCapture {
  std::shared_ptr<const CapturedPresentation> geometry;
  std::vector<svg::FontFaceDependency> fonts;
};

RenderedPresentationCapture CapturePresentationForRequest(const RenderRequest& request,
                                                          svg::SVGDocument& requestDocument,
                                                          const std::vector<Entity>& promoted,
                                                          bool independent) {
  RenderedPresentationCapture captured;
  std::vector<Entity> trackedObjects = request.trackedPresentationObjects;
  trackedObjects.insert(trackedObjects.end(), promoted.begin(), promoted.end());
  const std::vector<Entity> independentlyMovable = independent ? promoted : std::vector<Entity>();
  captured.geometry = CapturedPresentation::Capture(
      requestDocument,
      PresentationIdentity{.captureId = request.captureId,
                           .documentGeneration = request.documentGeneration,
                           .version = request.version,
                           .geometryRevision = request.geometryRevision,
                           .fontResourceRevision = request.fontResourceRevision,
                           .presentationEpoch = request.presentationEpoch},
      request.selectedElements, trackedObjects, independentlyMovable, request.sourceHoverElements,
      request.lockedFlash, std::nullopt, request.textEditing, request.capturePointerTargets);
  captured.fonts = UnresolvedFontDependencies(requestDocument);
  return captured;
}

void NotifyDocumentCapturedForTesting(const RenderRequest& request) {
  if (request.afterDocumentCaptureForTesting) {
    request.afterDocumentCaptureForTesting();
  }
}

std::vector<Entity> DesiredCompositorEntities(const RenderRequest& request) {
  if (request.dragPreview.has_value()) {
    return DragPreviewEntities(*request.dragPreview);
  }

  std::vector<Entity> entities;
  AppendUniqueEntity(&entities, request.selectedEntity);
  return entities;
}

bool SameEntityList(const std::vector<Entity>& lhs, const std::vector<Entity>& rhs) {
  return lhs == rhs;
}

bool WaitForSampleThumbnailDelay(const svg::compositor::CancellationToken& cancellation,
                                 std::chrono::milliseconds delay) {
#if DONNER_THREADING_ENABLED
  const auto deadline = std::chrono::steady_clock::now() + delay;
  while (!cancellation.isCancelled()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return true;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    std::this_thread::sleep_for(std::min(remaining, std::chrono::milliseconds(1)));
  }
  return false;
#else
  (void)delay;
  return !cancellation.isCancelled();
#endif
}

std::optional<svg::SVGDocument> PrepareSampleThumbnailDocument(
    const SampleThumbnailRenderRequest& request, svg::RendererInterface& renderer,
    const svg::compositor::CancellationToken& cancellation, std::chrono::milliseconds delay,
    SampleThumbnailRenderResult& result) {
  if (request.dimensions.x <= 0 || request.dimensions.y <= 0) {
    return std::nullopt;
  }
  if (delay.count() > 0 && !WaitForSampleThumbnailDelay(cancellation, delay)) {
    result.outcome = SampleThumbnailRenderOutcome::Cancelled;
    return std::nullopt;
  }
  if (cancellation.isCancelled()) {
    result.outcome = SampleThumbnailRenderOutcome::Cancelled;
    return std::nullopt;
  }

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const auto parseStart = std::chrono::steady_clock::now();
  auto parsed = svg::parser::SVGParser::ParseSVG(request.source, warnings);
  result.stageTimings.parseMs = ElapsedMsSince(parseStart);
  if (parsed.hasError()) {
    result.outcome = SampleThumbnailRenderOutcome::ParseError;
    return std::nullopt;
  }
  if (cancellation.isCancelled()) {
    result.outcome = SampleThumbnailRenderOutcome::Cancelled;
    return std::nullopt;
  }

  svg::SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(request.dimensions.x, request.dimensions.y);
  svg::RenderViewport viewport;
  viewport.size = Vector2d(request.dimensions.x, request.dimensions.y);
  viewport.devicePixelRatio = 1.0;
  svg::RendererDriver driver(renderer);
  svg::RendererDriver::InterruptibleDrawTimings drawTimings;
  const bool completed = driver.drawInterruptibly(
      document, viewport, Transform2d(), [&cancellation] { return cancellation.isCancelled(); },
      &drawTimings);
  result.stageTimings.prepareMs = drawTimings.prepareMs;
  result.stageTimings.drawMs = drawTimings.drawMs;
  if (!completed || cancellation.isCancelled()) {
    result.outcome = SampleThumbnailRenderOutcome::Cancelled;
    return std::nullopt;
  }
  return document;
}

bool CaptureSampleThumbnailPayload(const SampleThumbnailRenderRequest& request,
                                   svg::RendererInterface& renderer,
                                   const svg::compositor::CancellationToken& cancellation,
                                   SampleThumbnailRenderResult& result) {
  const auto snapshotStart = std::chrono::steady_clock::now();
  if (request.requireTextureSnapshot && !renderer.supportsTextureSnapshotCompositing()) {
    result.outcome = SampleThumbnailRenderOutcome::RendererUnavailable;
    return false;
  }
  if (request.requireTextureSnapshot) {
    result.textureSnapshot = renderer.takeTextureSnapshot();
    if (result.textureSnapshot == nullptr) {
      result.outcome = SampleThumbnailRenderOutcome::RendererUnavailable;
      return false;
    }
    if (request.captureTextureSnapshotForTesting) {
      result.bitmap = result.textureSnapshot->takeSnapshotInterruptibly(
          [&cancellation] { return cancellation.isCancelled(); });
    }
  } else {
    result.bitmap =
        renderer.takeSnapshotInterruptibly([&cancellation] { return cancellation.isCancelled(); });
  }
  result.stageTimings.snapshotMs = ElapsedMsSince(snapshotStart);
  if (!cancellation.isCancelled()) {
    return true;
  }
  result.bitmap = {};
  result.textureSnapshot.reset();
  result.outcome = SampleThumbnailRenderOutcome::Cancelled;
  return false;
}

#ifndef __EMSCRIPTEN__
std::string BuildOutlinedFontPreview(svg::SVGDocument& document) {
  const auto text = document.querySelector("text");
  if (!text) {
    return {};
  }
  ConvertTextToOutlinesResult outlines = convertTextToOutlines(document, *text);
  if (!outlines.ok || !outlines.outlineGroup || outlines.outlinePaths.empty()) {
    return {};
  }
  const auto parent = text->parentElement();
  if (!parent) {
    return {};
  }
  const auto inserted = document.insertElement(*parent, *outlines.outlineGroup, *text);
  if (inserted.diagnostic) {
    return {};
  }
  for (auto& path : outlines.outlinePaths) {
    if (document.insertElement(*outlines.outlineGroup, path).diagnostic) {
      return {};
    }
  }
  if (document.removeElement(*text).diagnostic) {
    return {};
  }
  return std::string(document.source());
}
#endif

SampleThumbnailRenderResult RenderSampleThumbnail(
    SampleThumbnailRenderRequest request, svg::RendererInterface& renderer,
    const svg::compositor::CancellationToken& cancellation, std::chrono::milliseconds delay) {
  SampleThumbnailRenderResult result{
      .kind = request.kind,
      .key = request.key,
      .taskGeneration = request.taskGeneration,
      .fontWakeRevision = request.fontWakeRevision,
      .outcome = SampleThumbnailRenderOutcome::RenderError,
  };
  // A preview's font loads run on the shared worker; a foreground render's cancellation must be
  // able to end them as well as the drawing between them.
  const svg::ScopedFontLoadInterruption interruptFontLoads(
      [&cancellation] { return cancellation.isCancelled(); });
  std::optional<svg::SVGDocument> document =
      PrepareSampleThumbnailDocument(request, renderer, cancellation, delay, result);
  if (!document.has_value()) {
    return result;
  }

  result.fontWakeRevision = request.fontWakeRevision;
  result.fontResourceRevision = document->fontResourceRevision();
  auto fontResources = document->renderedFontResources();
  result.fontDependencies = std::move(fontResources.dependencies);
  result.outcome = ClassifyTemporaryFontResources(result.fontDependencies, fontResources.status);
  if (result.outcome != SampleThumbnailRenderOutcome::Rendered) {
    return result;
  }

  if (!CaptureSampleThumbnailPayload(request, renderer, cancellation, result)) {
    return result;
  }
  if (!result.bitmap.empty() || result.textureSnapshot != nullptr) {
    result.outcome = SampleThumbnailRenderOutcome::Rendered;
#ifndef __EMSCRIPTEN__
    if (request.kind == AuxiliaryPreviewKind::FontFamily) {
      result.outlinedSvg = BuildOutlinedFontPreview(*document);
    }
#endif
    if (cancellation.isCancelled()) {
      // A font load interrupted during outline conversion falls back to another face.
      result.bitmap = {};
      result.textureSnapshot.reset();
      result.outlinedSvg.clear();
      result.outcome = SampleThumbnailRenderOutcome::Cancelled;
    }
  }
  return result;
}

/// Complete preview tiles are sufficient unless the request also consumes the main frame.
bool CanSkipPreviewMainCompose(bool hasPreview, bool promotionComplete, bool hasDesiredEntities,
                               bool captureCpuSnapshot, bool overviewInfillOnly) {
  return hasPreview && promotionComplete && hasDesiredEntities && !captureCpuSnapshot &&
         !overviewInfillOnly;
}

/// Whether tiles present every desired entity: a promoted layer covers each, or the one entity is
/// dragged inside its owning tiles, which has no layer to cover it.
bool TilesCoverDesiredEntities(const svg::compositor::CompositorController& compositor,
                               const std::vector<Entity>& interactionLayerRoots,
                               const std::vector<Entity>& desiredEntities) {
  return desiredEntities.empty() ||
         compositor.interactionLayersCover(interactionLayerRoots, desiredEntities) ||
         compositor.owningTilesDragCovers(desiredEntities);
}

/// The interaction phase that a preview for @p request represents.
svg::compositor::InteractionHint InteractionKindForRequest(const RenderRequest& request) {
  return request.dragPreview.has_value() ? request.dragPreview->interactionKind
                                         : svg::compositor::InteractionHint::Selection;
}

/// False for the tile of a layer with nothing to draw on the current raster, which has no size.
bool HasPixelsOnRaster(const svg::compositor::CompositorTile& tile) {
  return tile.bitmapDims.x > 0 && tile.bitmapDims.y > 0;
}

bool CanPublishCompositorTiles(const svg::compositor::CompositorController* compositor) {
  // An earlier tile can succeed before a later allocation fails. Keep the prior presentation
  // until every nonempty paint-order slot has a tile payload from the current raster.
  return compositor != nullptr &&
         compositor->lastRenderFrameStats().textureAllocationFailureCount == 0 &&
         compositor->hasCompletePaintOrderTilePayloads();
}

class ScopedFrameResourceScope {
public:
  explicit ScopedFrameResourceScope(svg::RendererInterface& renderer) : renderer_(renderer) {
    renderer_.beginFrameResourceScope();
  }

  ~ScopedFrameResourceScope() { renderer_.endFrameResourceScope(); }

  ScopedFrameResourceScope(const ScopedFrameResourceScope&) = delete;
  ScopedFrameResourceScope& operator=(const ScopedFrameResourceScope&) = delete;

private:
  svg::RendererInterface& renderer_;
};

// Captures the full-canvas texture for a result and counts an allocation failure.
void CaptureFullCanvasTextureForResult(svg::RendererInterface& renderer,
                                       std::shared_ptr<const svg::RendererTextureSnapshot>& texture,
                                       int& allocationFailureCount) {
  if (CaptureFullCanvasTextureSnapshot(renderer, texture)) {
    ++allocationFailureCount;
  }
}

void CaptureFrameSnapshotsForResult(svg::RendererInterface& renderer,
                                    const PresentationSnapshotPlan& plan,
                                    svg::RendererBitmap& bitmap,
                                    std::shared_ptr<const svg::RendererTextureSnapshot>& texture,
                                    RenderResult::WorkerTimingBreakdown& timing,
                                    const std::function<bool()>& shouldCancel) {
  if (shouldCancel && shouldCancel()) {
    return;
  }
  // Texture export detaches the target, so explicit CPU capture goes first.
  if (plan.captureCpuSnapshot) {
    ZoneScopedN("Renderer::takeSnapshot");
    bitmap = renderer.takeSnapshotInterruptibly(shouldCancel);
  }
  if (plan.captureTextureSnapshot && !(shouldCancel && shouldCancel())) {
    CaptureFullCanvasTextureForResult(renderer, texture,
                                      timing.fullCanvasTextureAllocationFailureCount);
  }
}

void ApplyReadbackTimingStats(RenderResult::WorkerTimingBreakdown& timing,
                              const svg::RendererReadbackStats& compositor,
                              const svg::RendererReadbackStats& handoff,
                              const svg::RendererReadbackStats& finalSnapshot) {
  timing.compositorReadbackCount = compositor.count;
  timing.tileHandoffReadbackCount = handoff.count;
  timing.finalSnapshotReadbackCount = finalSnapshot.count;
  timing.readbackCount = compositor.count + handoff.count + finalSnapshot.count;
  timing.readbackPollIterations =
      compositor.pollIterations + handoff.pollIterations + finalSnapshot.pollIterations;
  timing.usedTimedWaitAny =
      compositor.usedTimedWaitAny || handoff.usedTimedWaitAny || finalSnapshot.usedTimedWaitAny;
  timing.deviceLost = compositor.deviceLost || handoff.deviceLost || finalSnapshot.deviceLost;
  const svg::RendererReadbackStats* timeout = &compositor;
  if (handoff.timedOutWaitSite != svg::GpuWaitTimeoutSite::None) {
    timeout = &handoff;
  }
  if (finalSnapshot.timedOutWaitSite != svg::GpuWaitTimeoutSite::None) {
    timeout = &finalSnapshot;
  }
  timing.timedOutWaitSite = timeout->timedOutWaitSite;
  timing.timedOutWaitMs = timeout->timedOutWaitMs;
}

bool CanUseFullCanvasPresentation(bool hasCompositor, bool overviewInfillOnly,
                                  bool geometryDebugOverlay) {
  return !hasCompositor || overviewInfillOnly || geometryDebugOverlay;
}

/// Whether a frame without a complete tile set may present one full-canvas frame instead. A flat
/// overview may, and so may the compositor's main frame when it holds the whole document: a flat
/// draw of it from this frame, or a compose whose only slots without tiles are ones the surface
/// budget refused on their own and the compose drew directly.
bool FullCanvasPresentationAllowed(const svg::compositor::CompositorController* compositor,
                                   bool hasCompositedPreview, bool overviewInfillOnly,
                                   bool geometryDebugOverlay) {
  if (CanUseFullCanvasPresentation(compositor != nullptr, overviewInfillOnly,
                                   geometryDebugOverlay)) {
    return true;
  }
  return !hasCompositedPreview && compositor->composedFrameStandsInForTiles();
}

/// The controller's lifetime fast-path counters, or zeros when composited rendering is Off.
svg::compositor::CompositorController::FastPathCounters FastPathCountersOf(
    const std::unique_ptr<svg::compositor::CompositorController>& compositor) {
  return compositor != nullptr ? compositor->fastPathCountersForTesting()
                               : svg::compositor::CompositorController::FastPathCounters{};
}

/// Field-wise increase of one controller's lifetime fast-path counters between two snapshots.
svg::compositor::CompositorController::FastPathCounters FastPathCountersDelta(
    const svg::compositor::CompositorController::FastPathCounters& before,
    const svg::compositor::CompositorController::FastPathCounters& after) {
  return svg::compositor::CompositorController::FastPathCounters{
      .fastPathFrames = after.fastPathFrames - before.fastPathFrames,
      .slowPathFramesWithDirty = after.slowPathFramesWithDirty - before.slowPathFramesWithDirty,
      .noDirtyFrames = after.noDirtyFrames - before.noDirtyFrames,
      .segmentResyncRebuilds = after.segmentResyncRebuilds - before.segmentResyncRebuilds,
      .paintOrderSnapshots = after.paintOrderSnapshots - before.paintOrderSnapshots,
  };
}

#ifdef __EMSCRIPTEN__
/// Record the browser GPU owner dispatch activity between two totals snapshots. The request and
/// wait-slice counts are unsigned 32-bit counters that wrap, so modular subtraction stays correct
/// across one wrap. The blocked time saturates instead of wrapping, so once saturated its
/// difference reads zero.
void ApplyGpuOwnerDispatchDelta(RenderResult::WorkerTimingBreakdown& timing,
                                const gpu::browser::BrowserGpuOwnerDispatchTotals& before,
                                const gpu::browser::BrowserGpuOwnerDispatchTotals& after) {
  timing.gpuOwnerDispatchCount = static_cast<int>(after.requested - before.requested);
  timing.gpuOwnerWaitSliceTimeouts =
      static_cast<int>(after.waitSliceTimeouts - before.waitSliceTimeouts);
  timing.gpuOwnerDispatchWaitMs =
      static_cast<double>(after.dispatchWaitUs - before.dispatchWaitUs) / 1000.0;
  const auto countDelta = [](std::uint32_t from, std::uint32_t to) {
    return static_cast<int>(to - from);
  };
  const auto msDelta = [](std::uint32_t fromUs, std::uint32_t toUs) {
    return static_cast<double>(toUs - fromUs) / 1000.0;
  };
  auto& detail = timing.gpuOwnerDispatch;
  static_assert(std::tuple_size_v<decltype(detail.requestedByKind)> ==
                gpu::browser::kBrowserGpuOperationKindCount);
  static_assert(std::tuple_size_v<decltype(detail.startLatencyBuckets)> ==
                std::tuple_size_v<decltype(before.startLatencyBuckets)>);
  detail.requestedByWorker =
      countDelta(before.requestedByCallingThread, after.requestedByCallingThread);
  for (std::size_t kind = 0; kind < detail.requestedByKind.size(); ++kind) {
    detail.requestedByKind[kind] =
        countDelta(before.requestedByKind[kind], after.requestedByKind[kind]);
  }
  detail.deliveryMs = msDelta(before.deliveryUs, after.deliveryUs);
  detail.ownerQueueMs = msDelta(before.ownerQueueUs, after.ownerQueueUs);
  detail.executeMs = msDelta(before.executeUs, after.executeUs);
  detail.completionWakeMs = msDelta(before.completionWakeUs, after.completionWakeUs);
  for (std::size_t bucket = 0; bucket < detail.startLatencyBuckets.size(); ++bucket) {
    detail.startLatencyBuckets[bucket] =
        countDelta(before.startLatencyBuckets[bucket], after.startLatencyBuckets[bucket]);
  }
  detail.canvasFrameActiveMs = msDelta(before.canvasFrameActiveUs, after.canvasFrameActiveUs);
  detail.canvasFrames = countDelta(before.canvasFrames, after.canvasFrames);
  detail.receivedDuringCanvasFrame =
      countDelta(before.receivedDuringCanvasFrame, after.receivedDuringCanvasFrame);
}
#endif

}  // namespace

svg::compositor::CompositorController::RenderFrameStats CombineIterationRenderFrameStats(
    const std::optional<svg::compositor::CompositorController::RenderFrameStats>& earlierRender,
    const svg::compositor::CompositorController::RenderFrameStats& lastRender) {
  svg::compositor::CompositorController::RenderFrameStats combined = lastRender;
  if (!earlierRender.has_value()) {
    return combined;
  }
  const auto& earlier = *earlierRender;
  combined.firstFrameDrawMs += earlier.firstFrameDrawMs;
  combined.firstFramePlanningMs += earlier.firstFramePlanningMs;
  combined.firstFrameWarmupMs += earlier.firstFrameWarmupMs;
  combined.immediateRasterizeMs += earlier.immediateRasterizeMs;
  combined.cachedRasterizeMs += earlier.cachedRasterizeMs;
  combined.mainComposeMs += earlier.mainComposeMs;
  combined.mainComposeCount += earlier.mainComposeCount;
  combined.immediateTileCount += earlier.immediateTileCount;
  combined.cachedTileCount += earlier.cachedTileCount;
  combined.damagePatchTileCount += earlier.damagePatchTileCount;
  combined.damagePatchGeometryDraws += earlier.damagePatchGeometryDraws;
  combined.maskedChildComposeTileCount += earlier.maskedChildComposeTileCount;
  combined.offscreenCreateCount += earlier.offscreenCreateCount;
  combined.offscreenRecycleCount += earlier.offscreenRecycleCount;
  combined.textureAllocationFailureCount += earlier.textureAllocationFailureCount;
  combined.composePayloadRefusalCount += earlier.composePayloadRefusalCount;
  return combined;
}

const char* InteractionPromotionResultName(const InteractionPromotionOutcome& outcome) {
  using Code = svg::compositor::CompositorController::PromoteResult::Code;
  if (!outcome.result.has_value()) {
    return "None";
  }
  switch (*outcome.result) {
    case Code::PromotedLayer: return "PromotedLayer";
    case Code::OwningTilesRequired: return "OwningTilesRequired";
    case Code::InvalidEntity: return "InvalidEntity";
    case Code::LayerLimit: return "LayerLimit";
    case Code::MemoryLimit: return "MemoryLimit";
    case Code::DescendantPromoted: return "DescendantPromoted";
  }
  return "Unknown";
}

std::ostream& operator<<(std::ostream& stream, const InteractionPromotionOutcome& outcome) {
  return stream << "InteractionPromotionOutcome{requested=" << outcome.requested
                << ", entity=" << static_cast<std::uint32_t>(outcome.entity)
                << ", result=" << InteractionPromotionResultName(outcome)
                << ", retainedBitmapBytes=" << outcome.retainedBitmapBytes
                << ", memoryBudgetBytes=" << outcome.memoryBudgetBytes << "}";
}

bool CanPresentTilePayload(bool requiresTexturePresentation, const svg::RendererBitmap& bitmap,
                           const std::shared_ptr<const svg::RendererTextureSnapshot>& texture,
                           const std::function<bool()>& shouldCancel) {
  if (shouldCancel && shouldCancel()) {
    return false;
  }
  return requiresTexturePresentation ? bitmap.empty() : texture == nullptr;
}

bool CaptureFullCanvasTextureSnapshot(
    svg::RendererInterface& renderer,
    std::shared_ptr<const svg::RendererTextureSnapshot>& texture) {
  ZoneScopedN("Renderer::takeTextureSnapshot");
  texture = renderer.takeTextureSnapshot();
  return texture == nullptr;
}

bool CompositorTilesPaintNothing(std::span<const svg::compositor::CompositorTile> tiles) {
  return std::ranges::none_of(tiles, HasPixelsOnRaster);
}

PresentationSnapshotPlan ChoosePresentationSnapshotPlan(bool hasCompositedPreview,
                                                        bool fullCanvasPresentationAllowed,
                                                        bool requiresTextureSnapshotPresentation,
                                                        bool captureCpuSnapshot) {
  if (!hasCompositedPreview && !fullCanvasPresentationAllowed) {
    // Nothing may be presented in place of the missing tiles, and the frame the renderer holds is
    // either an earlier one (drag frames skip the main compose) or composed from those same
    // missing tiles, so it is not a faithful capture either.
    return PresentationSnapshotPlan{};
  }

  if (requiresTextureSnapshotPresentation) {
    return PresentationSnapshotPlan{
        .captureCpuSnapshot = captureCpuSnapshot,
        .captureTextureSnapshot = !hasCompositedPreview,
    };
  }

  // Without a composited preview the CPU bitmap *is* the presented frame, so it is always read
  // back. When a preview covers the frame the readback is pure overhead for presentation, but
  // `captureCpuSnapshot` callers (replay harnesses, goldens, thumbnail and diagnostic captures)
  // consume `RenderResult::bitmap` directly and must still receive one.
  return PresentationSnapshotPlan{
      .captureCpuSnapshot = captureCpuSnapshot || !hasCompositedPreview,
  };
}

namespace {
RenderThreadMode ResolveRenderThreadMode(const RenderWorkerOptions& options) {
#if !DONNER_THREADING_ENABLED
  UTILS_RELEASE_ASSERT_MSG(!options.mode.has_value() || *options.mode == RenderThreadMode::Inline,
                           "Dedicated RenderWorker requires threading enabled");
  return RenderThreadMode::Inline;
#elif defined(__EMSCRIPTEN_PTHREADS__)
  UTILS_RELEASE_ASSERT_MSG(
      !options.mode.has_value() || *options.mode == RenderThreadMode::Dedicated,
      "Editor Wasm RenderWorker does not support Inline mode");
  return RenderThreadMode::Dedicated;
#else
  if (options.mode.has_value()) {
    return *options.mode;
  }
  if (options.scheduler != nullptr && options.scheduler->threadingDisabledByConfiguration()) {
    return RenderThreadMode::Inline;
  }
  return RenderThreadMode::Dedicated;
#endif
}
}  // namespace

RenderWorker::RenderWorker(RenderWorkerOptions options)
    : mode_(ResolveRenderThreadMode(options))
#if DONNER_THREADING_ENABLED
      ,
      scheduler_(options.scheduler)
#endif
{
  if (mode_ == RenderThreadMode::Dedicated &&
      options.startMode == RenderWorkerStartMode::Immediate) {
    start();
  }
}

void RenderWorker::start() {
  if (mode_ == RenderThreadMode::Inline) {
    return;
  }
#if DONNER_THREADING_ENABLED
  std::lock_guard<donner::Mutex> lock(mutex_);
  if (std::holds_alternative<ShutdownState>(workerState_)) {
    return;
  }
  if (thread_.joinable()) {
    return;
  }
  workerExited_.store(false, std::memory_order_release);
  thread_ = std::thread([this] {
    SetFatalAbortThreadRole("render-worker");
    workerLoop();
#ifdef __EMSCRIPTEN__
    // Send held calls while the owner still services this thread: once it sees the worker exited
    // it may block joining it, and a round trip from the thread's exit would then never return.
    gpu::browser::FlushBrowserDeferredCallsOnThisThread();
#endif
    workerExited_.store(true, std::memory_order_release);
  });
#endif
}

RenderWorker::~RenderWorker() {
  shutdown();
}

void RenderWorker::shutdown() {
  bool initiatedShutdown = false;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    // Detach first so no later worker completion can copy a callback into its local wake slot. A
    // callback copied before this lock is still safe: the join below waits for it to return while
    // the owner and its window remain alive.
    wakeCallback_ = {};
    if (std::holds_alternative<ShutdownState>(workerState_)) {
      return;
    }
    pendingSampleThumbnail_.reset();
    sampleThumbnailResult_.reset();
    if (sampleThumbnailActive_) {
      recordSampleThumbnailCancelRequested();
    }
    cancelSampleThumbnail_.cancel();
    pendingCompositorWarmup_ = false;
    cancelCompositorWarmup_.cancel();
    cancelRender_.cancel();
    workerState_ = ShutdownState{};
    initiatedShutdown = true;
  }
  if (initiatedShutdown) {
    notifyAll();
  }
#if DONNER_THREADING_ENABLED
  if (thread_.joinable()) {
#ifdef __EMSCRIPTEN__
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM({
      window['__donnerRasterShutdownRequests'] = (window['__donnerRasterShutdownRequests'] || 0) + 1;
    });
    // clang-format on
    // The app owns GPU promises used by explicit worker captures and device initialization.
    const double deadlineMs = emscripten_get_now() + 30000.0;
    while (!workerExited_.load(std::memory_order_acquire)) {
      UTILS_RELEASE_ASSERT(emscripten_get_now() < deadlineMs);
      const ScopedSuspendPoint suspend(SuspendKind::Startup);
      emscripten_sleep(1);
    }
#endif
    thread_.join();
  }
#endif
  if (mode_ == RenderThreadMode::Inline) {
    sampleThumbnailRenderer_.reset();
    sampleThumbnailRendererRoot_ = nullptr;
  }
}

void RenderWorker::setIdleMaintenance(std::function<void()> poll, std::function<bool()> hasWork) {
  {
    std::lock_guard lock(mutex_);
    idlePoll_ = std::move(poll);
    idleHasWork_ = std::move(hasWork);
  }
  requestIdleMaintenance();
}

void RenderWorker::setIdleWarmup(std::function<bool()> step) {
  {
    std::lock_guard lock(mutex_);
    idleWarmupStep_ = std::move(step);
  }
  requestIdleMaintenance();
}

void RenderWorker::requestIdleMaintenance() {
  // A retirement may happen while the renderer mutex is held (for example while replacing a
  // staged document). Do not take that mutex from the mailbox callback.
  idleWakeRequested_.store(true, std::memory_order_release);
  notifyOne();
}

void RenderWorker::noteGpuWaitOutcome(const svg::RendererReadbackStats& readbackStats) {
  if (!readbackStats.deviceLost) {
    return;
  }

  std::lock_guard<donner::Mutex> lock(mutex_);
  if (gpuWaitFailure_.deviceLost &&
      gpuWaitFailure_.timedOutWaitSite == readbackStats.timedOutWaitSite &&
      gpuWaitFailure_.timedOutWaitMs == readbackStats.timedOutWaitMs) {
    // Device loss is sticky, so every later frame re-reports it. Leave the
    // generation alone for a repeat so a reader publishes each distinct
    // failure once instead of on every poll.
    return;
  }
  gpuWaitFailure_.deviceLost = true;
  gpuWaitFailure_.timedOutWaitSite = readbackStats.timedOutWaitSite;
  gpuWaitFailure_.timedOutWaitMs = readbackStats.timedOutWaitMs;
  ++gpuWaitFailure_.generation;
}

void RenderWorker::notePublishedCompositedPreview(
    const std::optional<RenderResult::CompositedPreview>& compositedPreview) {
  if (!compositedPreview.has_value() || !compositedPreview->valid()) {
    return;
  }

  // A full-canvas fallback replaces the split tile set in `GlTextureCache`,
  // so future split previews must resend pixels before switching back to
  // metadata-only updates.
  if (compositedPreview->tiles.size() == 1u &&
      compositedPreview->tiles.front().id == "full-canvas") {
    publishedCompositedTiles_.clear();
    return;
  }

  std::unordered_map<std::string, PublishedCompositedTile> nextPublished;
  nextPublished.reserve(compositedPreview->tiles.size());
  for (const RenderResult::CompositedTile& tile : compositedPreview->tiles) {
    if (!tile.bitmap.empty() || tile.textureSnapshot != nullptr) {
      const Vector2i bitmapDims =
          !tile.bitmap.empty() ? tile.bitmap.dimensions : tile.textureSnapshot->dimensions();
      nextPublished[tile.id] = PublishedCompositedTile{
          .kind = tile.kind,
          .generation = tile.generation,
          .bitmapDims = bitmapDims,
          .rasterCanvasSize = tile.rasterCanvasSize,
      };
    } else if (const auto it = publishedCompositedTiles_.find(tile.id);
               it != publishedCompositedTiles_.end()) {
      nextPublished[tile.id] = it->second;
    }
  }
  publishedCompositedTiles_ = std::move(nextPublished);
}

bool RenderWorker::workerStateBusy(const WorkerState& state) {
  return std::holds_alternative<RenderingState>(state) ||
         std::holds_alternative<CancellingState>(state) || std::holds_alternative<DoneState>(state);
}

bool RenderWorker::workerStateRenderInFlight(const WorkerState& state) {
  return std::holds_alternative<RenderingState>(state) ||
         std::holds_alternative<CancellingState>(state);
}

bool RenderWorker::isBusy() const {
  if (mode_ == RenderThreadMode::Inline) {
    return false;
  }
  std::lock_guard<donner::Mutex> lock(mutex_);
  return workerStateBusy(workerState_) || pendingCompositorWarmup_ || compositorWarmupActive_;
}

bool RenderWorker::isBusyWithIdleWake() {
  if (mode_ == RenderThreadMode::Inline) {
    return false;
  }
  std::lock_guard<donner::Mutex> lock(mutex_);
  const bool warmupBusy = pendingCompositorWarmup_ || compositorWarmupActive_;
  if (warmupBusy) {
    // Warmup completion wakes only registered callers; render states wake on their own.
    compositorWarmupReleaseWakePending_ = true;
  }
  return warmupBusy || workerStateBusy(workerState_);
}

bool RenderWorker::hasUnpolledResult() const {
  std::lock_guard<donner::Mutex> lock(mutex_);
  return std::holds_alternative<DoneState>(workerState_);
}

bool RenderWorker::isBusyOrHasUnpolledResult() const {
  if (mode_ == RenderThreadMode::Inline) {
    return hasUnpolledResult();
  }
  return isBusy();
}

bool RenderWorker::isBusyOrHasUnpolledResultWithIdleWake() {
  if (mode_ == RenderThreadMode::Inline) {
    return hasUnpolledResult();
  }
  return isBusyWithIdleWake();
}

bool RenderWorker::isFontResourceAdoptionSafe() const {
  std::lock_guard<donner::Mutex> lock(mutex_);
  return !workerStateBusy(workerState_) && !pendingCompositorWarmup_ && !compositorWarmupActive_ &&
         !pendingSampleThumbnail_ && !sampleThumbnailActive_ && !sampleThumbnailResult_ &&
         !sampleThumbnailRendererCreationActive_;
}

bool RenderWorker::hasRenderInFlightForTesting() const {
  if (mode_ == RenderThreadMode::Inline) {
    return false;
  }
  std::lock_guard<donner::Mutex> lock(mutex_);
  return workerStateRenderInFlight(workerState_) || pendingCompositorWarmup_ ||
         compositorWarmupActive_;
}

bool RenderWorker::hasPendingRenderForTesting() const {
  std::lock_guard<donner::Mutex> lock(mutex_);
  const auto* rendering = std::get_if<RenderingState>(&workerState_);
  return rendering != nullptr && rendering->pendingRequest.has_value();
}

bool RenderWorker::waitUntilNoRenderInFlightForTesting(
    std::chrono::steady_clock::time_point deadline) {
  if (mode_ == RenderThreadMode::Inline) {
    return true;
  }
#if DONNER_THREADING_ENABLED
  std::unique_lock<donner::Mutex> lock(mutex_);
  return cv_.wait_until(lock, deadline, [this] {
    return !workerStateRenderInFlight(workerState_) && !pendingCompositorWarmup_ &&
           !compositorWarmupActive_;
  });
#else
  (void)deadline;
  return true;
#endif
}

void RenderWorker::setReplayRenderDelayForTesting(std::chrono::milliseconds delay) {
  const std::chrono::milliseconds clampedDelay = std::max(delay, std::chrono::milliseconds(0));
  replayRenderDelayMsForTesting_.store(clampedDelay.count(), std::memory_order_release);
}

bool RenderWorker::runReplayRenderDelay() {
  if (mode_ == RenderThreadMode::Inline) {
    return true;
  }
#if DONNER_THREADING_ENABLED
  const std::chrono::milliseconds replayDelay(
      replayRenderDelayMsForTesting_.load(std::memory_order_acquire));
  if (replayDelay.count() <= 0) {
    return true;
  }
  const auto delayDeadline = std::chrono::steady_clock::now() + replayDelay;
  const bool ignoreCancellation =
      replayRenderDelayIgnoresCancellationForTesting_.load(std::memory_order_acquire);
  while (ignoreCancellation || !cancelRender_.isCancelled()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= delayDeadline) {
      break;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(delayDeadline - now);
    std::this_thread::sleep_for(std::min(remaining, std::chrono::milliseconds(1)));
  }
  return !cancelRender_.isCancelled();
#else
  return true;
#endif
}

void RenderWorker::setReplayDocumentAccessBlockedForTesting(bool blocked) {
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    replayDocumentAccessBlockedForTesting_.store(blocked, std::memory_order_release);
  }
  notifyAll();
}

void RenderWorker::setReplayResultHoldFramesForTesting(int frameCount) {
  std::lock_guard<donner::Mutex> lock(mutex_);
  replayResultHoldFramesForTesting_ = std::max(frameCount, 0);
}

void RenderWorker::releaseReplayResultHoldForTesting() {
  std::function<void()> wake;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    replayResultHoldFramesForTesting_ = 0;
    if (auto* done = std::get_if<DoneState>(&workerState_)) {
      done->presentationHoldPollsRemaining = 0;
      wake = wakeCallback_;
    }
  }
  if (wake) {
    wake();
  }
}

namespace {
std::atomic<RenderWorker::CompletionBarrier> g_completionBarrierForTesting{
    RenderWorker::CompletionBarrier::Off};
}  // namespace

RenderWorker::CompletionBarrier RenderWorker::requestCompletionBarrierForTesting() {
  CompletionBarrier previous = CompletionBarrier::Off;
  g_completionBarrierForTesting.compare_exchange_strong(previous, CompletionBarrier::Requested);
  return previous;
}

void RenderWorker::armRequestedCompletionBarrierForTesting() {
  CompletionBarrier expected = CompletionBarrier::Requested;
  g_completionBarrierForTesting.compare_exchange_strong(expected, CompletionBarrier::Armed);
}

RenderWorker::CompletionBarrier RenderWorker::releaseCompletionBarrierForTesting() {
  return g_completionBarrierForTesting.exchange(CompletionBarrier::Off);
}

RenderWorker::CompletionBarrier RenderWorker::completionBarrierForTesting() {
  return g_completionBarrierForTesting.load();
}

void RenderWorker::waitAtCompletionBarrierForTesting() {
  if (mode_ == RenderThreadMode::Inline) {
    return;
  }
#if DONNER_THREADING_ENABLED
  if (g_completionBarrierForTesting.load(std::memory_order_relaxed) != CompletionBarrier::Armed) {
    return;
  }
  std::unique_lock<donner::Mutex> lock(mutex_);
  // Only a render that will publish a result waits. A cancelled, superseded or shut-down render
  // publishes nothing, so holding it would only delay the work that replaces it.
  const auto publishesResult = [this] {
    const auto* rendering = std::get_if<RenderingState>(&workerState_);
    return rendering != nullptr && !rendering->pendingRequest.has_value();
  };
  CompletionBarrier armed = CompletionBarrier::Armed;
  if (!publishesResult() ||
      !g_completionBarrierForTesting.compare_exchange_strong(armed, CompletionBarrier::Holding)) {
    return;
  }
  // The release is a global store that cannot notify `cv_`, so it is polled.
  while (g_completionBarrierForTesting.load() == CompletionBarrier::Holding && publishesResult()) {
    cv_.wait_for(lock, std::chrono::milliseconds(1));
  }
  // A render that stopped publishing leaves the barrier armed for the render that replaces it.
  CompletionBarrier holding = CompletionBarrier::Holding;
  g_completionBarrierForTesting.compare_exchange_strong(holding, CompletionBarrier::Armed);
#endif
}

#ifdef __EMSCRIPTEN__
/// Browser-test access to the completion barrier. @param command 0 reads the state, 1 requests the
/// barrier and 2 releases it. @return The state before the command, as a number.
extern "C" EMSCRIPTEN_KEEPALIVE std::uint32_t donner_render_completion_barrier_for_testing(
    int command) {
  const RenderWorker::CompletionBarrier previous =
      command == 1   ? RenderWorker::requestCompletionBarrierForTesting()
      : command == 2 ? RenderWorker::releaseCompletionBarrierForTesting()
                     : RenderWorker::completionBarrierForTesting();
  return static_cast<std::uint32_t>(previous);
}
#endif

RenderRequest RenderWorker::stageRenderRequestLocked(const RenderRequest& request) {
  RenderRequest stagedRequest = request;
  stagedRequest.queuedAt = std::chrono::steady_clock::now();
  UTILS_RELEASE_ASSERT(nextCaptureId_ != std::numeric_limits<std::uint64_t>::max());
  stagedRequest.captureId = nextCaptureId_++;
  if (!request.structuralRemap.empty()) {
    retainedStructuralRemaps_[request.documentGeneration] = request.structuralRemap;
  } else if (const auto it = retainedStructuralRemaps_.find(request.documentGeneration);
             it != retainedStructuralRemaps_.end()) {
    stagedRequest.structuralRemap = it->second;
  }
  return stagedRequest;
}

void RenderWorker::requestRenderInline(const RenderRequest& request) {
  std::optional<RenderRequest> inlineRequest;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (std::holds_alternative<ShutdownState>(workerState_)) {
      return;
    }
    RenderRequest stagedRequest = stageRenderRequestLocked(request);
    pendingCompositorWarmup_ = false;
    cancelRender_.reset();
    workerState_ = RenderingState{};
    inlineRequest.emplace(std::move(stagedRequest));
  }
  RenderResult::WorkerTimingBreakdown workerTiming;
  runForegroundIteration(*inlineRequest, inlineRequest->lease.renderer(), workerTiming);
}

void RenderWorker::requestRender(const RenderRequest& request) {
  if (mode_ == RenderThreadMode::Inline) {
    requestRenderInline(request);
    return;
  }

  bool signalCancel = false;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (std::holds_alternative<ShutdownState>(workerState_)) {
      return;
    }
    RenderRequest stagedRequest = stageRenderRequestLocked(request);
    svg::SVGDocument& stagedDocument = stagedRequest.lease.document();
    if (stagedDocument.threadingMode() != svg::ThreadingMode::ConcurrentDom) {
      stagedDocument.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
    }

    pendingCompositorWarmup_ = false;
    if (compositorWarmupActive_) {
      cancelCompositorWarmup_.cancel();
    }

    if (auto* rendering = std::get_if<RenderingState>(&workerState_)) {
      rendering->pendingRequest.emplace(std::move(stagedRequest));
      signalCancel = true;
    } else {
      RenderingState nextRendering;
      nextRendering.pendingRequest.emplace(std::move(stagedRequest));
      signalCancel = std::holds_alternative<CancellingState>(workerState_);
      workerState_ = std::move(nextRendering);
    }
    if (signalCancel) {
      cancelRender_.cancel();
    }
    if (sampleThumbnailActive_) {
      recordSampleThumbnailCancelRequested();
      if (sampleThumbnailRendererCreationActive_) {
        cancelSampleThumbnailAfterRendererCreation_ = true;
        if (!foregroundHandoffCountedForRendererCreation_) {
          foregroundHandoffCountedForRendererCreation_ = true;
          ++sampleThumbnailCounters_.foregroundHandoffWaits;
        }
      } else {
        cancelSampleThumbnail_.cancel();
      }
    }
  }
  notifyOne();
}

void RenderWorker::cancelInFlight() {
  if (mode_ == RenderThreadMode::Inline) {
    return;
  }
  bool signalCancel = false;
  std::function<void()> wakeAfterSettledCancellation;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    pendingCompositorWarmup_ = false;
    if (compositorWarmupActive_) {
      // Cancellation-token sampling is not an acknowledgment. The worker may have completed its
      // final poll while it still owns DocumentWriteAccess, so remember the waiter until the
      // active flag and guard are released together below.
      compositorWarmupReleaseWakePending_ = true;
      cancelCompositorWarmup_.cancel();
    }
    if (std::holds_alternative<RenderingState>(workerState_)) {
      // Worker is mid-renderFrame. Transition to `Cancelling` (not
      // `Idle`) so the editor's `!isBusy()` gates keep gating registry reads
      // until the worker actually observes the cancel and bails.
      workerState_ = CancellingState{};
      cancelRender_.cancel();
      signalCancel = true;
    } else if (std::holds_alternative<DoneState>(workerState_)) {
      // Worker raced to completion before we got here. The result
      // is already staged, but the user-input event that triggered this cancel
      // supersedes it. Drop the result and transition to Idle directly.
      workerState_ = IdleState{};
    }

    // `isBusy()` and `cancelInFlight()` cannot form an atomic check-then-act pair. If the worker
    // released its guard between those calls, cancellation is already settled and the deferred
    // input still needs a retry frame. Active render/cancellation states provide their own later
    // completion wake; an active compositor warmup uses the durable waiter above.
    const bool cancellationSettled =
        !compositorWarmupActive_ && (std::holds_alternative<IdleState>(workerState_) ||
                                     std::holds_alternative<DoneState>(workerState_));
    if (cancellationSettled) {
      wakeAfterSettledCancellation = wakeCallback_;
    }
  }
  if (signalCancel) {
    // Notify in case the worker was still in `cv_.wait` when we
    // landed - its updated predicate also wakes on `Cancelling`.
    notifyOne();
  }
  if (wakeAfterSettledCancellation) {
    wakeAfterSettledCancellation();
  }
}

void RenderWorker::runIdlePollSlice() {
  std::function<void()> idlePoll;
  std::function<bool()> idleHasWork;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (std::holds_alternative<ShutdownState>(workerState_)) {
      return;
    }
    idlePoll = idlePoll_;
    idleHasWork = idleHasWork_;
    idleWakeRequested_.store(false, std::memory_order_release);
  }
  if (idlePoll && (!idleHasWork || idleHasWork())) {
    idlePoll();
  }
}

void RenderWorker::runIdleWarmupSlice() {
  bool runWarmup = false;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (std::holds_alternative<IdleState>(workerState_) && pendingCompositorWarmup_) {
      pendingCompositorWarmup_ = false;
      cancelCompositorWarmup_.reset();
      warmupPausedByBudget_ = false;
      compositorWarmupActive_ = true;
      runWarmup = true;
    }
  }
  if (runWarmup) {
    runCompositorWarmupIteration();
  }
}

void RenderWorker::runIdleThumbnailSlice() {
  std::optional<SampleThumbnailRenderRequest> sampleThumbnailStorage;
  bool delayCreation = false;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (std::holds_alternative<IdleState>(workerState_) && pendingSampleThumbnail_.has_value() &&
        !cancelSampleThumbnail_.isCancelled()) {
      sampleThumbnailStorage.emplace(std::move(*pendingSampleThumbnail_));
      pendingSampleThumbnail_.reset();
      cancelSampleThumbnail_.reset();
      sampleThumbnailCancelRequestedNs_.store(0, std::memory_order_release);
      sampleThumbnailActive_ = true;
      discardActiveSampleThumbnailResult_ = false;
      cancelSampleThumbnailAfterRendererCreation_ = false;
      foregroundHandoffCountedForRendererCreation_ = false;
      delayCreation = prepareSampleThumbnailRendererForRequest(
          sampleThumbnailRenderer_, sampleThumbnailRendererRoot_,
          sampleThumbnailStorage->nativeRenderer);
      ++sampleThumbnailCounters_.started;
    }
  }
  if (sampleThumbnailStorage.has_value()) {
    runSampleThumbnailIteration(std::move(*sampleThumbnailStorage), nullptr, delayCreation);
  }
}

void RenderWorker::runIdleWork(std::chrono::milliseconds budget) {
  if (mode_ != RenderThreadMode::Inline || budget <= std::chrono::milliseconds::zero()) {
    return;
  }
  const auto deadline = std::chrono::steady_clock::now() + budget;
  inlineIdleDeadline_ = deadline;
  struct ScopedDeadlineClear {
    std::optional<std::chrono::steady_clock::time_point>& slot;
    ~ScopedDeadlineClear() { slot.reset(); }
  } deadlineGuard{inlineIdleDeadline_};

  runIdlePollSlice();
  if (std::chrono::steady_clock::now() >= deadline) {
    return;
  }
  runIdleWarmupSlice();
  if (std::chrono::steady_clock::now() >= deadline) {
    return;
  }
  runIdleThumbnailSlice();
}

std::optional<RenderResult> RenderWorker::pollResult() {
  std::unique_lock<donner::Mutex> lock(mutex_);
  if (auto* done = std::get_if<DoneState>(&workerState_)) {
    if (done->presentationHoldPollsRemaining > 0) {
      --done->presentationHoldPollsRemaining;
      replayResultHoldPollCount_.fetch_add(1, std::memory_order_release);
      const std::function<void()> wake = wakeCallback_;
      lock.unlock();
      // Wasm's expensive main-frame gate is event-driven even though its lightweight scheduler
      // runs every rAF. Request the next UI frame explicitly; otherwise the staged surface could
      // remain behind the prior epoch until another input event arrives.
      if (wake) {
        wake();
      }
      return std::nullopt;
    }

    RenderResult result = std::move(done->result);
#ifdef __EMSCRIPTEN__
    // clang-format off
    result.workerTiming.polledAtEpochMs =
        EM_ASM_DOUBLE({ return performance.timeOrigin + performance.now(); });
    // clang-format on
#endif
    const HandoffTimings handoff =
        ComputeHandoffTimings(result.workerCompletedAt, std::chrono::steady_clock::now());
    result.workerTiming.pollDelayMs = handoff.pollDelayMs;
    result.workerTiming.wakeToPollMs = handoff.wakeToPollMs;
    if (!result.overviewInfillOnly) {
      notePublishedCompositedPreview(result.compositedPreview);
    }
    workerState_ = IdleState{};
    if (compositor_ != nullptr && compositor_->hasPendingFirstFrameWarmup()) {
      pendingCompositorWarmup_ = true;
    }
    const bool scheduleLowPriorityWork =
        pendingCompositorWarmup_ || pendingSampleThumbnail_.has_value();
    lock.unlock();
    notifyAll();
    if (scheduleLowPriorityWork) {
      notifyOne();
    }
    return result;
  }
  return std::nullopt;
}

void RenderWorker::discardUnpresentedResult(const RenderResult& result) {
  std::lock_guard<donner::Mutex> lock(mutex_);
  UTILS_RELEASE_ASSERT(!workerStateRenderInFlight(workerState_));
  if (result.overviewInfillOnly || !result.compositedPreview.has_value()) {
    return;
  }
  for (const RenderResult::CompositedTile& tile : result.compositedPreview->tiles) {
    if (!tile.bitmap.empty() || tile.textureSnapshot != nullptr) {
      publishedCompositedTiles_.erase(tile.id);
    }
  }
}

void RenderWorker::noteOverviewPresentedAsActive(const RenderResult& result) {
  std::lock_guard<donner::Mutex> lock(mutex_);
  UTILS_RELEASE_ASSERT(!workerStateRenderInFlight(workerState_));
  UTILS_RELEASE_ASSERT(result.overviewInfillOnly && result.compositedPreview.has_value() &&
                       result.compositedPreview->valid());
  notePublishedCompositedPreview(result.compositedPreview);
}

bool RenderWorker::requestSampleThumbnail(SampleThumbnailRenderRequest request) {
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (std::holds_alternative<ShutdownState>(workerState_) ||
        pendingSampleThumbnail_.has_value() || sampleThumbnailActive_ ||
        sampleThumbnailResult_.has_value()) {
      return false;
    }
    pendingSampleThumbnail_.emplace(std::move(request));
    ++sampleThumbnailCounters_.requested;
  }
  notifyOne();
  return true;
}

std::optional<SampleThumbnailRenderResult> RenderWorker::pollSampleThumbnailResult() {
  std::lock_guard<donner::Mutex> lock(mutex_);
  if (!sampleThumbnailResult_.has_value()) {
    return std::nullopt;
  }
  std::optional<SampleThumbnailRenderResult> result = std::move(sampleThumbnailResult_);
  sampleThumbnailResult_.reset();
  return result;
}

void RenderWorker::cancelSampleThumbnailWork() {
  std::lock_guard<donner::Mutex> lock(mutex_);
  if (pendingSampleThumbnail_.has_value()) {
    pendingSampleThumbnail_.reset();
    ++sampleThumbnailCounters_.completed;
    ++sampleThumbnailCounters_.cancelled;
  }
  sampleThumbnailResult_.reset();
  if (sampleThumbnailActive_) {
    discardActiveSampleThumbnailResult_ = true;
    recordSampleThumbnailCancelRequested();
    if (sampleThumbnailRendererCreationActive_) {
      cancelSampleThumbnailAfterRendererCreation_ = true;
    } else {
      cancelSampleThumbnail_.cancel();
    }
  }
}

SampleThumbnailRenderStats RenderWorker::sampleThumbnailRenderStats() const {
  std::lock_guard<donner::Mutex> lock(mutex_);
  SampleThumbnailRenderStats stats = sampleThumbnailCounters_;
  stats.pending = pendingSampleThumbnail_.has_value();
  stats.active = sampleThumbnailActive_;
  stats.resultReady = sampleThumbnailResult_.has_value();
  return stats;
}

void RenderWorker::setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds delay) {
  const std::chrono::milliseconds clamped = std::max(delay, std::chrono::milliseconds(0));
  sampleThumbnailRenderDelayMsForTesting_.store(clamped.count(), std::memory_order_release);
}

void RenderWorker::setWakeCallback(std::function<void()> callback) {
  std::lock_guard<donner::Mutex> lock(mutex_);
  if (std::holds_alternative<ShutdownState>(workerState_)) {
    return;
  }
  wakeCallback_ = std::move(callback);
}

void RenderWorker::setSampleThumbnailRendererCreationPlanForTesting(
    int requestNumber, std::chrono::milliseconds delay) {
  constexpr int kMaximumRequestNumber = 64;
  constexpr std::chrono::milliseconds kMaximumDelay(5000);
  sampleThumbnailRendererCreationRequestForTesting_.store(
      std::clamp(requestNumber, 0, kMaximumRequestNumber), std::memory_order_release);
  sampleThumbnailRendererCreationDelayMsForTesting_.store(
      std::clamp(delay, std::chrono::milliseconds(0), kMaximumDelay).count(),
      std::memory_order_release);
}

bool RenderWorker::prepareSampleThumbnailRendererForRequest(
    std::unique_ptr<svg::RendererInterface>& renderer, svg::RendererInterface*& rendererRoot,
    svg::RendererInterface* requestedRoot) {
  const int nextRequest = static_cast<int>(sampleThumbnailCounters_.started + 1);
  const int recreateRequest =
      sampleThumbnailRendererCreationRequestForTesting_.load(std::memory_order_acquire);
  const bool forceRecreate = recreateRequest > 0 && nextRequest == recreateRequest;
  if (forceRecreate) {
    renderer.reset();
    rendererRoot = nullptr;
  }
  sampleThumbnailRendererCreationActive_ = renderer == nullptr || rendererRoot != requestedRoot;
  return forceRecreate;
}

void RenderWorker::delaySampleThumbnailRendererCreationForTesting(bool shouldDelay,
                                                                  int constructionStart) const {
  if (!shouldDelay) {
    return;
  }
  const auto delay = std::chrono::milliseconds(
      sampleThumbnailRendererCreationDelayMsForTesting_.load(std::memory_order_acquire));
  if (delay.count() <= 0) {
    return;
  }
#ifdef __EMSCRIPTEN__
  // Posted without waiting: this worker may hold work the canvas owner is waiting for while the
  // main thread waits on the canvas owner for a snapshot. Posts from one thread keep their order.
  // clang-format off: the MAIN_THREAD_ASYNC_EM_ASM bodies here are JavaScript, not C++.
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerSampleThumbnailRendererCreationBlocked'] = ({
          'blocked' : true,
          'constructionStarts' : $0,
        });
      },
      constructionStart);
  // clang-format on
#endif
#if DONNER_THREADING_ENABLED
  std::this_thread::sleep_for(delay);
#endif
#ifdef __EMSCRIPTEN__
  // clang-format off: the MAIN_THREAD_ASYNC_EM_ASM body here is JavaScript, not C++.
  MAIN_THREAD_ASYNC_EM_ASM(
      { window['__donnerSampleThumbnailRendererCreationBlocked']['blocked'] = false; });
  // clang-format on
#endif
}

void RenderWorker::finishSampleThumbnailRendererCreation() {
  bool cancelAfterRendererCreation = false;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (sampleThumbnailRendererCreationActive_) {
      sampleThumbnailRendererCreationActive_ = false;
      sampleThumbnailCounters_.firstAttemptCompleted = true;
      cancelAfterRendererCreation = cancelSampleThumbnailAfterRendererCreation_;
      cancelSampleThumbnailAfterRendererCreation_ = false;
      foregroundHandoffCountedForRendererCreation_ = false;
    }
  }
  if (cancelAfterRendererCreation) {
    cancelSampleThumbnail_.cancel();
  }
}

void RenderWorker::recordSampleThumbnailCancelRequested() {
  std::int64_t expected = 0;
  const std::int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
  const std::int64_t stampedNs = nowNs > 0 ? nowNs : 1;
  sampleThumbnailCancelRequestedNs_.compare_exchange_strong(expected, stampedNs,
                                                            std::memory_order_acq_rel);
}

double RenderWorker::sampleThumbnailCancelLatencyMs() const {
  const std::int64_t requestedNs =
      sampleThumbnailCancelRequestedNs_.load(std::memory_order_acquire);
  if (requestedNs == 0) {
    return 0.0;
  }
  const std::int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
  return std::max(0.0, static_cast<double>(nowNs - requestedNs) / 1e6);
}

#if DONNER_THREADING_ENABLED
namespace {
bool NeedsTimedIdleWake(bool hasOwnerPoll) {
#ifdef __EMSCRIPTEN__
  (void)hasOwnerPoll;
  return true;
#else
  return hasOwnerPoll;
#endif
}
}  // namespace

void RenderWorker::runIdleWarmupStep() {
  std::function<bool()> step;
  {
    std::lock_guard lock(mutex_);
    const bool workWaits = std::holds_alternative<RenderingState>(workerState_) ||
                           std::holds_alternative<CancellingState>(workerState_) ||
                           std::holds_alternative<ShutdownState>(workerState_) ||
                           (std::holds_alternative<IdleState>(workerState_) &&
                            (pendingCompositorWarmup_ || pendingSampleThumbnail_.has_value()));
    if (!idleWarmupStep_ || !renderedOnce_ || workWaits) {
      return;
    }
    step = idleWarmupStep_;
  }
  if (step()) {
    // Return to the worker loop at once for the next step instead of sleeping.
    idleWakeRequested_.store(true, std::memory_order_release);
    return;
  }
  // Release what the finished step holds outside the lock.
  std::function<bool()> finished;
  std::lock_guard lock(mutex_);
  finished.swap(idleWarmupStep_);
}

bool RenderWorker::waitForRenderOrIdleMaintenance(std::unique_lock<donner::Mutex>& lock,
                                                  RenderResult::WorkerTimingBreakdown& timing) {
  const auto elapsedMs = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };
  std::function<void()> idlePoll;
  std::function<bool()> idleHasWork;
  {
    std::lock_guard stateLock(mutex_);
    idlePoll = idlePoll_;
    idleHasWork = idleHasWork_;
    idleWakeRequested_.store(false, std::memory_order_release);
  }
#ifdef __EMSCRIPTEN__
  // Yield a real browser task outside locks without the timer clamp on repeated setTimeout calls.
  const auto yieldStart = std::chrono::steady_clock::now();
  YieldRasterTask();
  timing.idleYieldMs = elapsedMs(yieldStart);
#endif
  if (idlePoll) {
    const auto callbackStart = std::chrono::steady_clock::now();
    idlePoll();
    timing.idleCallbackMs = elapsedMs(callbackStart);
  }
  runIdleWarmupStep();
  const bool pollWhileIdle = idleHasWork && idleHasWork();
  const auto lockStart = std::chrono::steady_clock::now();
  lock.lock();
  timing.idleLockMs = elapsedMs(lockStart);
  const auto ready = [this] {
    return std::holds_alternative<RenderingState>(workerState_) ||
           std::holds_alternative<CancellingState>(workerState_) ||
           std::holds_alternative<ShutdownState>(workerState_) ||
           (std::holds_alternative<IdleState>(workerState_) &&
            (pendingCompositorWarmup_ || pendingSampleThumbnail_.has_value()));
  };
  const auto wakeRequested = [this, &ready] {
    return ready() || idleWakeRequested_.load(std::memory_order_acquire);
  };
  const auto waitStart = std::chrono::steady_clock::now();
  if (pollWhileIdle) {
    cv_.wait_for(lock, std::chrono::milliseconds(100), wakeRequested);
  } else if (NeedsTimedIdleWake(static_cast<bool>(idlePoll))) {
    // A sparse wake services owner callbacks and a mailbox notification racing the lock handoff
    // without requesting another document or UI frame.
    cv_.wait_for(lock, std::chrono::seconds(1), wakeRequested);
  } else {
    cv_.wait(lock, wakeRequested);
  }
  timing.idleWaitMs = elapsedMs(waitStart);
  return ready();
}

bool RenderWorker::finishCancelledBeforeRender(std::unique_lock<donner::Mutex>& lock) {
  if (!std::holds_alternative<CancellingState>(workerState_)) {
    return false;
  }
  std::function<void()> wake = wakeCallback_;
  workerState_ = IdleState{};
  lock.unlock();
  notifyAll();
  if (wake) {
    wake();
  }
  return true;
}

void RenderWorker::waitForReplayDocumentAccess(std::unique_lock<donner::Mutex>& lock) {
  cv_.wait(lock, [this] {
    return !replayDocumentAccessBlockedForTesting_.load(std::memory_order_acquire) ||
           !std::holds_alternative<RenderingState>(workerState_);
  });
}
#endif

namespace {
enum class RasterWorkPhase {
  IdleMaintenance,
  WarmupAccess,
  Warmup,
  Thumbnail,
  RenderSetup,
  DocumentAccess,
  Rendering,
  Publishing
};

void PublishRasterWorkPhase(RasterWorkPhase phase) {
#ifdef __EMSCRIPTEN__
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM({
    const phases = (['idle-maintenance', 'warmup-document-access', 'warmup', 'thumbnail',
                    'render-setup', 'render-document-access', 'rendering', 'publishing']);
    const state = ({'phase': phases[$0], 'publishedAtMs': performance.now()});
    window['__donnerRasterWorkState'] = state;
    const history = window['__donnerRasterWorkPhases'] || (window['__donnerRasterWorkPhases'] = []);
    history.push(state);
    if (history.length > 256) history.shift();
  }, static_cast<int>(phase));
  // clang-format on
#else
  (void)phase;
#endif
}

void PublishSampleThumbnailStageTimings(const SampleThumbnailStageTimings& timings,
                                        SampleThumbnailRenderOutcome outcome, bool cancelled) {
#ifdef __EMSCRIPTEN__
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM({
    window['__donnerSampleThumbnailStageTimings'] = ({
      'offscreenAcquireMs': $0,
      'parseMs': $1,
      'prepareMs': $2,
      'drawMs': $3,
      'snapshotMs': $4,
      'cancelLatencyMs': $5,
      'outcome': $6,
      'cancelled': $7 !== 0,
      'publishedAtMs': performance.now()
    });
  }, timings.offscreenAcquireMs, timings.parseMs, timings.prepareMs, timings.drawMs,
     timings.snapshotMs, timings.cancelLatencyMs, static_cast<int>(outcome), cancelled ? 1 : 0);
  // clang-format on
#else
  (void)timings;
  (void)outcome;
  (void)cancelled;
#endif
}
}  // namespace

namespace {

double QueueWaitMs(std::chrono::steady_clock::time_point queuedAt,
                   std::chrono::steady_clock::time_point dequeuedAt) {
  if (queuedAt.time_since_epoch().count() == 0) {
    return 0.0;
  }
  return std::chrono::duration<double, std::milli>(dequeuedAt - queuedAt).count();
}

svg::compositor::InteractionHint DesiredInteractionKind(const RenderRequest& request) {
  return request.dragPreview.has_value() ? request.dragPreview->interactionKind
                                         : svg::compositor::InteractionHint::Selection;
}

bool IsActiveDragRequest(const RenderRequest& request) {
  return request.dragPreview.has_value() &&
         request.dragPreview->interactionKind == svg::compositor::InteractionHint::ActiveDrag;
}

std::string OutputTileId(const svg::compositor::CompositorTile& tile) {
  return std::to_string(tile.tileId);
}

RenderResult::CompositedTile::Kind OutputTileKind(const svg::compositor::CompositorTile& tile) {
  using OutKind = RenderResult::CompositedTile::Kind;
  if (tile.layerEntity != entt::null) {
    return OutKind::Layer;
  }
  return tile.immediate ? OutKind::Immediate : OutKind::Segment;
}

svg::compositor::CompositorTileBitmapPayload SelectTileBitmapPayload(
    bool canReuseNonDragTextures, bool metadataReuseRequest, bool activeDragTileNeedsPayload,
    bool hasImmediateTile) {
  using svg::compositor::CompositorTileBitmapPayload;
  if (!canReuseNonDragTextures) {
    return CompositorTileBitmapPayload::All;
  }
  if (metadataReuseRequest && activeDragTileNeedsPayload) {
    return CompositorTileBitmapPayload::DragTargetOnly;
  }
  if (metadataReuseRequest) {
    return CompositorTileBitmapPayload::MetadataOnly;
  }
  if (hasImmediateTile) {
    return CompositorTileBitmapPayload::ImmediateOnly;
  }
  return activeDragTileNeedsPayload ? CompositorTileBitmapPayload::DragTargetOnly
                                    : CompositorTileBitmapPayload::MetadataOnly;
}

void RecordIterationMemoryAttribution(
    const svg::compositor::CompositorController* compositor,
    const std::optional<RenderResult::CompositedPreview>& compositedPreview,
    const svg::RendererBitmap& bitmap,
    const std::shared_ptr<const svg::RendererTextureSnapshot>& fullCanvasTexture) {
  const auto breakdown = compositor != nullptr
                             ? compositor->bitmapMemoryBreakdown()
                             : svg::compositor::CompositorController::BitmapMemoryBreakdown{};
  SetRetainedBytes(MemoryCategory::CompositorSegmentBitmaps, breakdown.segmentBitmapBytes);
  SetRetainedBytes(MemoryCategory::CompositorSegmentTextures, breakdown.segmentTextureBytes);
  SetRetainedBytes(MemoryCategory::CompositorLayerBitmaps, breakdown.layerBitmapBytes);
  SetRetainedBytes(MemoryCategory::CompositorLayerTextures, breakdown.layerTextureBytes);
  SetEntryCount(MemoryCategory::CompositorSegmentBitmaps, breakdown.segmentCount);
  SetEntryCount(MemoryCategory::CompositorLayerBitmaps, breakdown.layerCount);

  std::uint64_t previewTileBytes = 0;
  std::uint64_t previewTileCount = 0;
  if (compositedPreview.has_value()) {
    for (const RenderResult::CompositedTile& tile : compositedPreview->tiles) {
      previewTileBytes += tile.bitmap.pixels.size();
      if (tile.textureSnapshot != nullptr) {
        const Vector2i dims = tile.textureSnapshot->dimensions();
        previewTileBytes +=
            static_cast<std::uint64_t>(dims.x) * static_cast<std::uint64_t>(dims.y) * 4u;
      }
      ++previewTileCount;
    }
  }
  SetRetainedBytes(MemoryCategory::RenderResultTiles, previewTileBytes);
  SetEntryCount(MemoryCategory::RenderResultTiles, previewTileCount);
  AddTransientBytes(MemoryCategory::RenderResultTiles, previewTileBytes);

  std::uint64_t snapshotBytes = bitmap.pixels.size();
  if (fullCanvasTexture != nullptr) {
    const Vector2i dims = fullCanvasTexture->dimensions();
    snapshotBytes += static_cast<std::uint64_t>(dims.x) * static_cast<std::uint64_t>(dims.y) * 4u;
  }
  SetRetainedBytes(MemoryCategory::WorkerFrameSnapshot, snapshotBytes);
  AddTransientBytes(MemoryCategory::WorkerFrameSnapshot, snapshotBytes);
}

void UpdateSampleThumbnailOutcomeCounters(SampleThumbnailRenderStats& counters,
                                          SampleThumbnailRenderOutcome outcome) {
  if (outcome == SampleThumbnailRenderOutcome::Rendered) {
    ++counters.rendered;
  } else if (outcome == SampleThumbnailRenderOutcome::Cancelled) {
    ++counters.cancelled;
  }
}

}  // namespace

void RenderWorker::runCompositorWarmupIteration() {
  // Re-check cancellation before the first renderer dereference.
  if (compositor_ != nullptr && compositorDocument_.has_value() &&
      !cancelCompositorWarmup_.isCancelled()) {
    svg::SVGDocument& warmupDocument = *compositorDocument_;
    std::optional<svg::DocumentWriteAccess> documentAccess;
    PublishRasterWorkPhase(RasterWorkPhase::WarmupAccess);
    documentAccess.emplace(warmupDocument.writeAccess());
    PublishRasterWorkPhase(RasterWorkPhase::Warmup);
    (void)compositor_->warmPendingFirstFrameCaches(cancelCompositorWarmup_);
  }

  std::function<void()> wake;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    compositorWarmupActive_ = false;
    const bool stopped = std::holds_alternative<ShutdownState>(workerState_);
    if (!stopped && warmupPausedByBudget_ && compositor_ != nullptr &&
        compositor_->hasPendingFirstFrameWarmup()) {
      pendingCompositorWarmup_ = true;
    }
    warmupPausedByBudget_ = false;
    const bool releaseWakePending = std::exchange(compositorWarmupReleaseWakePending_, false);
    if (releaseWakePending && !stopped) {
      wake = wakeCallback_;
    }
  }
  notifyAll();
  if (wake) {
    wake();
  }
}

#if defined(__EMSCRIPTEN__)
std::unique_ptr<svg::RendererInterface> RenderWorker::createEmscriptenSampleThumbnailRenderer(
    svg::RendererInterface& effectiveRoot, svg::RendererInterface* workerRoot,
    bool delaySampleThumbnailRendererCreation) {
  if (workerRoot != nullptr) {
    workerRoot->setOffscreenCreationHookForTesting([this, delaySampleThumbnailRendererCreation] {
      int constructionStart = 0;
      {
        std::lock_guard<donner::Mutex> lock(mutex_);
        constructionStart =
            static_cast<int>(++sampleThumbnailCounters_.offscreenRendererConstructionStarts);
        sampleThumbnailCounters_.offscreenRendererConstructionBlocked =
            delaySampleThumbnailRendererCreation;
      }
      delaySampleThumbnailRendererCreationForTesting(delaySampleThumbnailRendererCreation,
                                                     constructionStart);
      {
        std::lock_guard<donner::Mutex> lock(mutex_);
        sampleThumbnailCounters_.offscreenRendererConstructionBlocked = false;
      }
    });
  }
  std::unique_ptr<svg::RendererInterface> created = effectiveRoot.createOffscreenInstance();
  if (workerRoot != nullptr) {
    workerRoot->setOffscreenCreationHookForTesting({});
  }
  return created;
}
#endif

svg::RendererInterface* RenderWorker::acquireSampleThumbnailOffscreenRenderer(
    const SampleThumbnailRenderRequest& request, svg::RendererInterface* workerRoot,
    bool delaySampleThumbnailRendererCreation) {
#if defined(__EMSCRIPTEN__)
  svg::RendererInterface* effectiveRoot =
      workerRoot != nullptr ? workerRoot : request.nativeRenderer;
  if (effectiveRoot == nullptr) {
    return nullptr;
  }
  if (sampleThumbnailRenderer_ == nullptr || sampleThumbnailRendererRoot_ != effectiveRoot) {
    sampleThumbnailRenderer_ = createEmscriptenSampleThumbnailRenderer(
        *effectiveRoot, workerRoot, delaySampleThumbnailRendererCreation);
    sampleThumbnailRendererRoot_ = effectiveRoot;
    if (sampleThumbnailRenderer_ != nullptr) {
      std::lock_guard<donner::Mutex> lock(mutex_);
      ++sampleThumbnailCounters_.offscreenRendererCreations;
    }
  }
  return sampleThumbnailRenderer_.get();
#else
  (void)workerRoot;
  (void)delaySampleThumbnailRendererCreation;
  svg::RendererInterface* requestedRoot = request.nativeRenderer;
  if (requestedRoot == nullptr) {
    return nullptr;
  }
  if (sampleThumbnailRenderer_ == nullptr || sampleThumbnailRendererRoot_ != requestedRoot) {
    sampleThumbnailRenderer_ = requestedRoot->createOffscreenInstance();
    sampleThumbnailRendererRoot_ = requestedRoot;
    if (sampleThumbnailRenderer_ != nullptr) {
      std::lock_guard<donner::Mutex> lock(mutex_);
      ++sampleThumbnailCounters_.offscreenRendererCreations;
    }
  }
  return sampleThumbnailRenderer_.get();
#endif
}

void RenderWorker::publishSampleThumbnailResult(
    SampleThumbnailRenderResult result, const svg::RendererReadbackStats& previewReadbackStats) {
  std::function<void()> wake;
  bool notifyStateChange = false;
  SampleThumbnailStageTimings publishedTimings = result.stageTimings;
  SampleThumbnailRenderOutcome publishedOutcome = result.outcome;
  bool publishedCancelled = result.outcome == SampleThumbnailRenderOutcome::Cancelled;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    sampleThumbnailActive_ = false;
    sampleThumbnailCounters_.readbackCount += previewReadbackStats.count;
    const bool cancelled = discardActiveSampleThumbnailResult_ ||
                           result.outcome == SampleThumbnailRenderOutcome::Cancelled;
    if (cancelled) {
      result.stageTimings.cancelLatencyMs = sampleThumbnailCancelLatencyMs();
    } else {
      result.stageTimings.cancelLatencyMs = 0.0;
    }
    publishedTimings = result.stageTimings;
    publishedCancelled = cancelled;
    sampleThumbnailCounters_.lastStageTimings = result.stageTimings;
    if (!std::holds_alternative<ShutdownState>(workerState_)) {
      ++sampleThumbnailCounters_.completed;
      if (discardActiveSampleThumbnailResult_) {
        ++sampleThumbnailCounters_.cancelled;
      } else {
        UpdateSampleThumbnailOutcomeCounters(sampleThumbnailCounters_, result.outcome);
        sampleThumbnailResult_.emplace(std::move(result));
      }
      discardActiveSampleThumbnailResult_ = false;
      wake = wakeCallback_;
      notifyStateChange = true;
    }
  }
  PublishSampleThumbnailStageTimings(publishedTimings, publishedOutcome, publishedCancelled);
  if (notifyStateChange) {
    notifyAll();
  }
  if (wake) {
    wake();
  }
}

void RenderWorker::runSampleThumbnailIteration(SampleThumbnailRenderRequest request,
                                               svg::RendererInterface* workerRoot,
                                               bool delaySampleThumbnailRendererCreation) {
  PublishRasterWorkPhase(RasterWorkPhase::Thumbnail);
  const auto offscreenAcquireStart = std::chrono::steady_clock::now();
  svg::RendererInterface* offscreenRenderer = acquireSampleThumbnailOffscreenRenderer(
      request, workerRoot, delaySampleThumbnailRendererCreation);
  finishSampleThumbnailRendererCreation();
  const double offscreenAcquireMs = ElapsedMsSince(offscreenAcquireStart);

  SampleThumbnailRenderResult result;
  svg::RendererReadbackStats previewReadbackStats;
  if (offscreenRenderer == nullptr) {
    result.kind = request.kind;
    result.key = request.key;
    result.taskGeneration = request.taskGeneration;
    result.fontWakeRevision = request.fontWakeRevision;
    result.outcome = SampleThumbnailRenderOutcome::RendererUnavailable;
  } else {
    const std::chrono::milliseconds delay(
        sampleThumbnailRenderDelayMsForTesting_.load(std::memory_order_acquire));
    const ScopedFrameResourceScope resourceScope(*sampleThumbnailRendererRoot_);
    (void)offscreenRenderer->consumeReadbackStats();
    result = RenderSampleThumbnail(std::move(request), *offscreenRenderer, cancelSampleThumbnail_,
                                   delay);
    if (cancelSampleThumbnail_.isCancelled()) {
      result.bitmap = {};
      result.textureSnapshot.reset();
      result.outcome = SampleThumbnailRenderOutcome::Cancelled;
    }
    previewReadbackStats = offscreenRenderer->consumeReadbackStats();
  }
  result.stageTimings.offscreenAcquireMs = offscreenAcquireMs;
  publishSampleThumbnailResult(std::move(result), previewReadbackStats);
}

void RenderWorker::resetCompositorForOffMode() {
  compositor_.reset();
  compositorDocument_.reset();
  compositorRenderer_ = nullptr;
  compositorEntity_ = entt::null;
  compositorEntities_.clear();
  compositorInteractionKind_ = svg::compositor::InteractionHint::Selection;
  publishedCompositedTiles_.clear();
  std::lock_guard<donner::Mutex> lock(mutex_);
  retainedStructuralRemaps_.clear();
}

void RenderWorker::reconstructCompositorForRequest(const RenderRequest& request,
                                                   svg::SVGDocument& requestDocument,
                                                   svg::Renderer& requestRenderer,
                                                   CompositedRenderingMode renderMode) {
  svg::compositor::CompositorConfig compositorConfig;
  if (renderMode == CompositedRenderingMode::FilterOnly) {
    compositorConfig.mandatoryHintScope = svg::compositor::MandatoryHintScope::FilterOnly;
    compositorConfig.autoPromoteAnimations = false;
    compositorConfig.complexityBucketing = false;
  }
  compositorConfig.deferFirstFrameWarmup = false;
  if (mode_ == RenderThreadMode::Inline) {
    compositorConfig.yieldBetweenTiles = [this] {
      const ScopedSuspendPoint suspend(SuspendKind::TileYield);
      if (compositorWarmupActive_ && inlineIdleDeadline_.has_value() &&
          std::chrono::steady_clock::now() >= *inlineIdleDeadline_) {
        warmupPausedByBudget_ = true;
        cancelCompositorWarmup_.cancel();
      }
    };
  }
  compositor_.reset();
  compositorDocument_.emplace(requestDocument);
  compositor_ = std::make_unique<svg::compositor::CompositorController>(
      *compositorDocument_, requestRenderer, compositorConfig);
  compositorRenderer_ = &requestRenderer;
  compositorEntity_ = entt::null;
  compositorEntities_.clear();
  compositorInteractionKind_ = svg::compositor::InteractionHint::Selection;
  compositorDocumentGeneration_ = request.documentGeneration;
  publishedCompositedTiles_.clear();
  compositorReconstructCount_.fetch_add(1, std::memory_order_release);
  std::lock_guard<donner::Mutex> lock(mutex_);
  retainedStructuralRemaps_.erase(request.documentGeneration);
}

void RenderWorker::handleDocumentSwapForRequest(const RenderRequest& request,
                                                svg::SVGDocument& requestDocument) {
  assert(compositorDocument_.has_value());
  *compositorDocument_ = requestDocument;
  bool remapped = !request.structuralRemap.empty() &&
                  compositor_->remapAfterStructuralReplace(request.structuralRemap);
  if (remapped && compositorEntity_ != entt::null) {
    const auto it = request.structuralRemap.find(compositorEntity_);
    if (it != request.structuralRemap.end()) {
      compositorEntity_ = it->second;
      std::vector<Entity> remappedEntities;
      remappedEntities.reserve(compositorEntities_.size());
      for (Entity entity : compositorEntities_) {
        if (const auto entityIt = request.structuralRemap.find(entity);
            entityIt != request.structuralRemap.end()) {
          AppendUniqueEntity(&remappedEntities, entityIt->second);
        }
      }
      compositorEntities_ = std::move(remappedEntities);
    } else {
      compositorEntity_ = entt::null;
      remapped = false;
    }
  }
  if (!remapped) {
    compositor_->resetAllLayers(/*documentReplaced=*/true);
    compositorEntity_ = entt::null;
    compositorEntities_.clear();
    compositorInteractionKind_ = svg::compositor::InteractionHint::Selection;
    compositorResetCount_.fetch_add(1, std::memory_order_release);
  }
  publishedCompositedTiles_.clear();
  compositorDocumentGeneration_ = request.documentGeneration;
  std::lock_guard<donner::Mutex> lock(mutex_);
  retainedStructuralRemaps_.erase(request.documentGeneration);
}

void RenderWorker::syncCompositorForRequest(const RenderRequest& request,
                                            svg::SVGDocument& requestDocument,
                                            svg::Renderer& requestRenderer) {
  const CompositedRenderingMode renderMode =
      compositedRenderingMode_.load(std::memory_order_acquire);
  const bool renderModeChanged = renderMode != appliedCompositedRenderingMode_;
  appliedCompositedRenderingMode_ = renderMode;
  if (renderMode == CompositedRenderingMode::Off && compositor_ != nullptr) {
    resetCompositorForOffMode();
  }
  if (renderMode != CompositedRenderingMode::Off &&
      (!compositor_ || compositorRenderer_ != &requestRenderer || renderModeChanged)) {
    reconstructCompositorForRequest(request, requestDocument, requestRenderer, renderMode);
    return;
  }
  const bool documentSwapDetected =
      compositor_ != nullptr &&
      (request.documentGeneration != compositorDocumentGeneration_ ||
       (compositorDocument_.has_value() &&
        compositorDocument_->handle().get() != requestDocument.handle().get()));
  if (documentSwapDetected) {
    handleDocumentSwapForRequest(request, requestDocument);
  }
}

bool RenderWorker::applyGeometryDebugOverlayForRequest(svg::Renderer& requestRenderer) {
  const bool geometryDebugOverlayRequested = geometryDebugOverlay_.load(std::memory_order_acquire);
  requestRenderer.setDebugGeometryOverlay(geometryDebugOverlayRequested);
  const bool geometryDebugOverlay = requestRenderer.debugGeometryOverlay();
  if (geometryDebugOverlay != appliedGeometryDebugOverlay_) {
    appliedGeometryDebugOverlay_ = geometryDebugOverlay;
    if (compositor_ != nullptr) {
      compositor_->resetAllLayers();
      compositorResetCount_.fetch_add(1, std::memory_order_release);
    }
    compositorEntity_ = entt::null;
    compositorEntities_.clear();
    compositorInteractionKind_ = svg::compositor::InteractionHint::Selection;
    publishedCompositedTiles_.clear();
  }
  return geometryDebugOverlay;
}

void RenderWorker::demoteRemovedEntities(const std::vector<Entity>& desiredEntities) {
  for (Entity oldEntity : compositorEntities_) {
    if (!ContainsEntity(desiredEntities, oldEntity)) {
      compositor_->demoteEntity(oldEntity);
    }
  }
  compositorEntities_.clear();
  compositorEntity_ = entt::null;
  compositorInteractionKind_ = svg::compositor::InteractionHint::Selection;
}

void RenderWorker::promoteDesiredEntities(const std::vector<Entity>& desiredEntities,
                                          svg::compositor::InteractionHint desiredKind,
                                          InteractionPromotionOutcome& interactionPromotion) {
  for (Entity entity : desiredEntities) {
    interactionPromotion = InteractionPromotionOutcome{
        .requested = true,
        .entity = entity,
        .retainedBitmapBytes = compositor_->totalBitmapMemory(),
        .memoryBudgetBytes = compositor_->retainedMemoryBudgetBytes(),
    };
    const auto promoteResult = compositor_->promoteEntity(entity, desiredKind);
    interactionPromotion.result = promoteResult.code;
    if (promoteResult.promotedLayer()) {
      AppendUniqueEntity(&compositorEntities_, entity);
      if (compositorEntity_ == entt::null) {
        compositorEntity_ = entity;
      }
      compositorInteractionKind_ = desiredKind;
    }
  }
  if (compositorEntities_.empty()) {
    compositorEntity_ = entt::null;
  }
}

void RenderWorker::syncPromotionsForRequest(const RenderRequest& request,
                                            const std::vector<Entity>& desiredEntities,
                                            svg::compositor::InteractionHint desiredKind,
                                            InteractionPromotionOutcome& interactionPromotion) {
  if (compositor_ == nullptr) {
    return;
  }
  const bool entityChanged = !SameEntityList(compositorEntities_, desiredEntities);
  const bool kindUpgrade =
      !desiredEntities.empty() &&
      compositorInteractionKind_ == svg::compositor::InteractionHint::Selection &&
      desiredKind == svg::compositor::InteractionHint::ActiveDrag;
  if (entityChanged) {
    demoteRemovedEntities(desiredEntities);
  }
  if (entityChanged || kindUpgrade) {
    promoteDesiredEntities(desiredEntities, desiredKind, interactionPromotion);
  }
  if (request.dragPreview.has_value() && request.dragPreview->forceLayerRasterization) {
    for (Entity entity : DragPreviewEntities(*request.dragPreview)) {
      compositor_->markPromotedLayerDirty(entity);
    }
  }
  compositor_->setTightBoundedSegmentsEnabled(
      tightBoundedSegments_.load(std::memory_order_acquire));
  compositor_->setSkipMainComposeDuringSplit(CanSkipPreviewMainCompose(
      request.dragPreview.has_value(),
      TilesCoverDesiredEntities(*compositor_, compositorEntities_, desiredEntities),
      !desiredEntities.empty(), request.captureCpuSnapshot, request.overviewInfillOnly));
}

bool RenderWorker::executeRenderPass(
    const svg::RenderViewport& viewport, const Transform2d& surfaceFromCanvas,
    svg::Renderer& requestRenderer, svg::SVGDocument& requestDocument,
    const std::vector<Entity>& desiredEntities, svg::compositor::InteractionHint desiredKind,
    InteractionPromotionOutcome& interactionPromotion, int& compositorRenderCount,
    std::optional<svg::compositor::CompositorController::RenderFrameStats>& earlierRenderStats) {
  const ScopedHeapDelta renderFrameHeapDelta(MemoryStage::WorkerRenderFrame);
  if (compositor_ == nullptr) {
    svg::RendererDriver directDriver(requestRenderer);
    return directDriver.drawInterruptibly(requestDocument, viewport, surfaceFromCanvas,
                                          [this]() { return cancelRender_.isCancelled(); });
  }

  const auto syncWorkerPromotions = [this]() {
    std::erase_if(compositorEntities_,
                  [this](Entity entity) { return !compositor_->isPromoted(entity); });
    compositorEntity_ = compositorEntities_.empty() ? entt::null : compositorEntities_.front();
    if (compositorEntity_ == entt::null) {
      compositorInteractionKind_ = svg::compositor::InteractionHint::Selection;
    }
  };
  bool renderCompleted = compositor_->renderFrame(viewport, cancelRender_, surfaceFromCanvas);
  ++compositorRenderCount;
  if (!renderCompleted) {
    return false;
  }

  syncWorkerPromotions();
  bool promotionAddedAfterPrepare = false;
  for (Entity entity : desiredEntities) {
    if (compositor_->isPromoted(entity)) {
      continue;
    }
    interactionPromotion = InteractionPromotionOutcome{
        .requested = true,
        .entity = entity,
        .retainedBitmapBytes = compositor_->totalBitmapMemory(),
        .memoryBudgetBytes = compositor_->retainedMemoryBudgetBytes(),
    };
    const auto promoteResult = compositor_->promoteEntity(entity, desiredKind);
    interactionPromotion.result = promoteResult.code;
    if (promoteResult.promotedLayer()) {
      AppendUniqueEntity(&compositorEntities_, entity);
      promotionAddedAfterPrepare = true;
    }
  }
  if (promotionAddedAfterPrepare) {
    compositorEntity_ = compositorEntities_.front();
    compositorInteractionKind_ = desiredKind;
    earlierRenderStats = compositor_->lastRenderFrameStats();
    ++compositorRenderCount;
    renderCompleted = compositor_->renderFrame(viewport, cancelRender_, surfaceFromCanvas);
    if (renderCompleted) {
      syncWorkerPromotions();
    }
  }
  return renderCompleted;
}

bool RenderWorker::publishedTextureMatches(const std::string& tileId,
                                           RenderResult::CompositedTile::Kind kind,
                                           std::uint64_t generation, const Vector2i& bitmapDims,
                                           const Vector2i& outputCanvasSize) const {
  const auto it = publishedCompositedTiles_.find(tileId);
  return it != publishedCompositedTiles_.end() && it->second.kind == kind &&
         it->second.generation == generation && it->second.bitmapDims == bitmapDims &&
         it->second.rasterCanvasSize == outputCanvasSize;
}

namespace {
struct TileReuseScanState {
  bool canReuseNonDragTextures = false;
  std::size_t activeDragTilesAvailable = 0u;
  bool activeDragTileNeedsPayload = false;
  bool hasImmediateTile = false;
};

bool InspectTileForPayloadReuse(const svg::compositor::CompositorTile& ct, bool matches,
                                bool metadataReuseRequest, bool activeDragRequest,
                                bool currentActiveDragLayer, TileReuseScanState& state) {
  if (currentActiveDragLayer) {
    ++state.activeDragTilesAvailable;
  }
  if (OutputTileKind(ct) == RenderResult::CompositedTile::Kind::Immediate) {
    state.hasImmediateTile = true;
    if (metadataReuseRequest && !matches) {
      state.canReuseNonDragTextures = false;
      return false;
    }
    return true;
  }
  if (currentActiveDragLayer) {
    state.activeDragTileNeedsPayload = !matches;
    return true;
  }
  if (!(ct.isDragTarget && activeDragRequest) && !matches) {
    state.canReuseNonDragTextures = false;
    return false;
  }
  return true;
}
}  // namespace

svg::compositor::CompositorTileBitmapPayload RenderWorker::chooseCompositedPreviewPayload(
    const std::vector<svg::compositor::CompositorTile>& compositorTiles,
    const std::vector<Entity>& dragPreviewEntities, const Vector2i& outputCanvasSize,
    bool activeDragRequest) const {
  const bool metadataReuseRequest =
      activeDragRequest ||
      compositorInteractionKind_ == svg::compositor::InteractionHint::ActiveDrag;
  TileReuseScanState state{.canReuseNonDragTextures = !publishedCompositedTiles_.empty()};
  for (const auto& ct : compositorTiles) {
    if (!HasPixelsOnRaster(ct)) {
      continue;
    }
    const bool matches = publishedTextureMatches(OutputTileId(ct), OutputTileKind(ct),
                                                 ct.generation, ct.bitmapDims, outputCanvasSize);
    const bool currentActiveDragLayer =
        activeDragRequest && ContainsEntity(dragPreviewEntities, ct.layerEntity);
    if (!InspectTileForPayloadReuse(ct, matches, metadataReuseRequest, activeDragRequest,
                                    currentActiveDragLayer, state)) {
      break;
    }
  }
  if (activeDragRequest && state.activeDragTilesAvailable < dragPreviewEntities.size()) {
    state.canReuseNonDragTextures = false;
  }
  return SelectTileBitmapPayload(state.canReuseNonDragTextures, metadataReuseRequest,
                                 state.activeDragTileNeedsPayload, state.hasImmediateTile);
}

std::optional<RenderResult::CompositedTile> RenderWorker::buildCompositedPreviewTile(
    svg::compositor::CompositorTile& ct, const EditorRasterViewport& rasterViewport,
    const Transform2d& documentFromOutput, const Box2d& documentViewBox,
    const Vector2i& outputCanvasSize, svg::Renderer& requestRenderer, bool& cancelled) {
  if (!HasPixelsOnRaster(ct)) {
    return std::nullopt;
  }
  const std::string tileId = OutputTileId(ct);
  const auto kind = OutputTileKind(ct);
  const bool hasPayload = !ct.bitmap.empty() || ct.textureSnapshot != nullptr;
  const bool metadataOnly =
      publishedTextureMatches(tileId, kind, ct.generation, ct.bitmapDims, outputCanvasSize);
  if (!metadataOnly && !hasPayload) {
    return std::nullopt;
  }
  RenderResult::CompositedTile tile;
  tile.kind = kind;
  tile.id = tileId;
  tile.layerEntity = ct.layerEntity;
  tile.generation = ct.generation;
  tile.bitmapDimsPx = ct.bitmapDims;
  tile.rasterCanvasSize = outputCanvasSize;
  tile.canvasOffsetDoc =
      documentFromOutput.transformPosition(ct.canvasOffsetPx) - documentViewBox.topLeft;
  tile.bitmapDimsDoc = documentFromOutput.transformVector(
      Vector2d(static_cast<double>(ct.bitmapDims.x), static_cast<double>(ct.bitmapDims.y)));
  if (ct.layerEntity != entt::null) {
    tile.documentFromCachedDocument =
        rasterViewport.outputFromDocument * ct.canvasFromBitmap * documentFromOutput;
    tile.dragTranslationDoc = tile.documentFromCachedDocument.translation();
  }
  tile.isDragTarget = ct.isDragTarget;
  tile.opacity = ct.opacity;
  if (!metadataOnly) {
    tile.bitmap = std::move(ct.bitmap);
    tile.textureSnapshot = std::move(ct.textureSnapshot);
    if (!CanPresentTilePayload(requestRenderer.requiresTextureSnapshotPresentation(), tile.bitmap,
                               tile.textureSnapshot,
                               [this]() { return cancelRender_.isCancelled(); })) {
      cancelled = true;
      return std::nullopt;
    }
  }
  return tile;
}

std::optional<RenderResult::CompositedPreview> RenderWorker::buildCompositedPreviewForRequest(
    const RenderRequest& request, const EditorRasterViewport& rasterViewport,
    const Box2d& documentViewBox, const Vector2i& outputCanvasSize, bool activeDragRequest,
    bool desiredPromotionCoverageComplete, svg::Renderer& requestRenderer) {
  if (!CanPublishCompositorTiles(compositor_.get()) ||
      !compositor_->hasCompleteTileSetForPresentation()) {
    return std::nullopt;
  }
  const std::vector<Entity> dragPreviewEntities = request.dragPreview.has_value()
                                                      ? DragPreviewEntities(*request.dragPreview)
                                                      : std::vector<Entity>();
  using svg::compositor::CompositorTileBitmapPayload;
  auto compositorTiles =
      compositor_->snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
  const CompositorTileBitmapPayload payload = chooseCompositedPreviewPayload(
      compositorTiles, dragPreviewEntities, outputCanvasSize, activeDragRequest);
  if (payload != CompositorTileBitmapPayload::MetadataOnly) {
    compositorTiles = compositor_->snapshotTilesForUpload(payload);
  }
  const Transform2d documentFromOutput = rasterViewport.outputFromDocument.inverse();
  std::vector<RenderResult::CompositedTile> previewTiles;
  previewTiles.reserve(compositorTiles.size());
  for (auto& ct : compositorTiles) {
    bool cancelled = false;
    std::optional<RenderResult::CompositedTile> tile =
        buildCompositedPreviewTile(ct, rasterViewport, documentFromOutput, documentViewBox,
                                   outputCanvasSize, requestRenderer, cancelled);
    if (cancelled) {
      return std::nullopt;
    }
    if (tile.has_value()) {
      previewTiles.push_back(std::move(*tile));
    }
  }
  // The set is complete here, so a set that paints nothing is a correct empty frame. Tiles that all
  // lost their payload are a failed one.
  const bool completeWithoutTiles = CompositorTilesPaintNothing(compositorTiles);
  if (previewTiles.empty() && !completeWithoutTiles) {
    return std::nullopt;
  }
  return RenderResult::CompositedPreview{
      .tiles = std::move(previewTiles),
      .entity = desiredPromotionCoverageComplete ? compositorEntity_ : entt::null,
      .interactionKind = InteractionKindForRequest(request),
      .representedDragPreview = request.dragPreview,
      .completeWithoutTiles = completeWithoutTiles,
  };
}

void RenderWorker::finalizePresentationOutput(
    const RenderRequest& request, const EditorRasterViewport& rasterViewport,
    const Box2d& documentViewBox, bool geometryDebugOverlay, svg::Renderer& requestRenderer,
    const svg::RendererReadbackStats& compositorReadbackStats,
    const svg::RendererReadbackStats& handoffReadbackStats,
    std::optional<RenderResult::CompositedPreview>& compositedPreview, svg::RendererBitmap& bitmap,
    RenderResult::WorkerTimingBreakdown& workerTiming) {
  (void)request.selection;
  std::shared_ptr<const svg::RendererTextureSnapshot> fullCanvasTexture;
  const bool fullCanvasPresentationAllowed =
      FullCanvasPresentationAllowed(compositor_.get(), compositedPreview.has_value(),
                                    request.overviewInfillOnly, geometryDebugOverlay);
  const PresentationSnapshotPlan snapshotPlan = ChoosePresentationSnapshotPlan(
      compositedPreview.has_value(), fullCanvasPresentationAllowed,
      requestRenderer.requiresTextureSnapshotPresentation(), request.captureCpuSnapshot);
  {
    const auto finalSnapshotStart = std::chrono::steady_clock::now();
    const ScopedHeapDelta finalSnapshotHeapDelta(MemoryStage::WorkerFinalSnapshot);
    CaptureFrameSnapshotsForResult(requestRenderer, snapshotPlan, bitmap, fullCanvasTexture,
                                   workerTiming, [this]() { return cancelRender_.isCancelled(); });
    workerTiming.finalSnapshotMs = ElapsedMsSince(finalSnapshotStart);
  }
  const svg::RendererReadbackStats finalReadbackStats = requestRenderer.consumeReadbackStats();
  ApplyReadbackTimingStats(workerTiming, compositorReadbackStats, handoffReadbackStats,
                           finalReadbackStats);
  noteGpuWaitOutcome(finalReadbackStats);

  const bool hasFullCanvasPresentation = requestRenderer.requiresTextureSnapshotPresentation()
                                             ? fullCanvasTexture != nullptr
                                             : !bitmap.empty();
  if (!compositedPreview.has_value() && hasFullCanvasPresentation) {
    UTILS_RELEASE_ASSERT_MSG(
        fullCanvasPresentationAllowed,
        "A non-Off editor render produced no compositor tiles. Refusing monolithic full-canvas "
        "presentation.");
    const Entity previewEntity = compositor_ != nullptr ? compositorEntity_ : entt::null;
    const svg::compositor::InteractionHint interactionKind = InteractionKindForRequest(request);
    UTILS_RELEASE_ASSERT_MSG(
        fullCanvasPayloadGeneration_ != std::numeric_limits<std::uint64_t>::max(),
        "Full-canvas payload generation exhausted; refusing to alias a fresh raster payload.");
    compositedPreview = BuildFullCanvasCompositedPreview(
        documentViewBox, bitmap, std::move(fullCanvasTexture), ++fullCanvasPayloadGeneration_,
        previewEntity, interactionKind, rasterViewport, request.dragPreview);
    if (geometryDebugOverlay) {
      compositedPreview->tiles.front().kind = RenderResult::CompositedTile::Kind::Immediate;
      compositedPreview->tiles.front().id = "geometry-debug-flat";
    }
  }
  workerTiming.nothingToPresent = !compositedPreview.has_value();
  RecordIterationMemoryAttribution(compositor_.get(), compositedPreview, bitmap, fullCanvasTexture);
}

void RenderWorker::publishCompletedRender(
    const RenderRequest& request, const EditorRasterViewport& rasterViewport,
    const Vector2i& outputCanvasSize, bool activeDragRequest,
    std::chrono::steady_clock::time_point workerStart,
    std::shared_ptr<const CapturedPresentation> capturedPresentation,
    std::vector<svg::FontFaceDependency> fontDependencies, svg::RendererBitmap bitmap,
    std::optional<RenderResult::CompositedPreview> compositedPreview,
    const svg::compositor::CompositorController::FastPathCounters& fastPathCountersBeforeRender,
    int compositorRenderCount,
    const std::optional<svg::compositor::CompositorController::RenderFrameStats>&
        earlierRenderStats,
    const InteractionPromotionOutcome& interactionPromotion,
    RenderResult::WorkerTimingBreakdown& workerTiming) {
  std::function<void()> wake;
  bool notifyStateChange = false;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (auto* rendering = std::get_if<RenderingState>(&workerState_)) {
      if (!rendering->pendingRequest.has_value()) {
        DoneState done;
        done.result.capturedPresentation = std::move(capturedPresentation);
        done.result.bitmap = std::move(bitmap);
        done.result.compositedPreview = std::move(compositedPreview);
        done.result.rasterViewport = rasterViewport;
        done.result.viewport = request.viewport;
        done.result.overviewInfillOnly = request.overviewInfillOnly;
        done.result.presentationCoverageRepair = request.presentationCoverageRepair;
        done.result.presentationRepairReason = request.presentationRepairReason;
        done.result.version = request.version;
        done.result.cpuSnapshotRequestId = request.cpuSnapshotRequestId;
        done.result.documentGeneration = request.documentGeneration;
        done.result.fontResourceRevision = request.fontResourceRevision;
        done.result.fontDependencies = std::move(fontDependencies);
        done.presentationHoldPollsRemaining = replayResultHoldFramesForTesting_;
        lastFastPathCounters_ = FastPathCountersOf(compositor_);
        done.result.compositorFastPathDelta =
            FastPathCountersDelta(fastPathCountersBeforeRender, lastFastPathCounters_);
        lastCompositorRenderFrameStats_ =
            compositor_ != nullptr ? compositor_->lastRenderFrameStats()
                                   : svg::compositor::CompositorController::RenderFrameStats{};
        done.result.compositorRenderCount = compositorRenderCount;
        done.result.compositorFrameStats =
            CombineIterationRenderFrameStats(earlierRenderStats, lastCompositorRenderFrameStats_);
        done.result.interactionPromotion = interactionPromotion;
        if (compositorDiagnosticsEnabled_.load(std::memory_order_acquire)) {
          const auto diagnosticsStart = std::chrono::steady_clock::now();
          if (compositor_ != nullptr) {
            const auto thumbnailMode =
                activeDragRequest
                    ? svg::compositor::CompositorController::SnapshotThumbnails::Omit
                    : svg::compositor::CompositorController::SnapshotThumbnails::Include;
            lastLayerInspectorRows_ = compositor_->snapshotLayerInspectorRows(thumbnailMode);
            lastSegmentInspectorRows_ = compositor_->snapshotSegmentInspectorRows();
            lastCompositeTiles_ = compositor_->snapshotCompositeTiles(thumbnailMode);
            lastStateSnapshot_ = compositor_->snapshotState();
          } else {
            lastLayerInspectorRows_.clear();
            lastSegmentInspectorRows_.clear();
            lastCompositeTiles_.clear();
            lastStateSnapshot_ = {};
          }
          workerTiming.diagnosticsMs = ElapsedMsSince(diagnosticsStart);
        }
        lastWorkerCompositorEntity_ = compositorEntity_;
        lastDocumentCanvasSize_ = outputCanvasSize;
        const auto workerEnd = std::chrono::steady_clock::now();
        done.result.workerMs =
            std::chrono::duration<double, std::milli>(workerEnd - workerStart).count();
        done.result.workerTiming = workerTiming;
        done.result.workerCompletedAt = workerEnd;
        workerState_ = std::move(done);
        wake = wakeCallback_;
        notifyStateChange = true;
      }
    } else if (std::holds_alternative<CancellingState>(workerState_)) {
      workerState_ = IdleState{};
      wake = wakeCallback_;
      notifyStateChange = true;
    }
  }
  if (notifyStateChange) {
    notifyAll();
  }
  if (wake) {
    wake();
  }
}

void RenderWorker::finishCancelledForegroundIteration(svg::Renderer& requestRenderer) {
  noteGpuWaitOutcome(requestRenderer.consumeReadbackStats());
  cancelledRenderCount_.fetch_add(1, std::memory_order_release);
  std::function<void()> wake;
  bool notifyStateChange = false;
  {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (std::holds_alternative<CancellingState>(workerState_)) {
      workerState_ = IdleState{};
      wake = wakeCallback_;
      notifyStateChange = true;
    }
  }
  if (notifyStateChange) {
    notifyAll();
  }
  if (wake) {
    wake();
  }
}

void RenderWorker::runForegroundIteration(RenderRequest& request, svg::Renderer& requestRenderer,
                                          RenderResult::WorkerTimingBreakdown& workerTiming) {
  PublishRasterWorkPhase(RasterWorkPhase::RenderSetup);
  const auto workerDequeuedAt = std::chrono::steady_clock::now();
  workerTiming.queueWaitMs = QueueWaitMs(request.queuedAt, workerDequeuedAt);
  (void)requestRenderer.consumeReadbackStats();
  svg::SVGDocument& requestDocument = request.lease.document();

  ZoneScopedN("RenderWorker::workerIteration");
  const ScopedHeapDelta workerIterationHeapDelta(MemoryStage::WorkerOther);
  const auto workerStart = std::chrono::steady_clock::now();
#ifdef __EMSCRIPTEN__
  const gpu::browser::BrowserGpuOwnerDispatchTotals gpuOwnerDispatchesAtStart =
      gpu::browser::ReadBrowserGpuOwnerDispatchTotals();
#endif
  workerTiming.dequeueToStartMs =
      std::chrono::duration<double, std::milli>(workerStart - workerDequeuedAt).count();

  std::optional<svg::DocumentWriteAccess> documentAccess;
  PublishRasterWorkPhase(RasterWorkPhase::DocumentAccess);
  documentAccess.emplace(requestDocument.writeAccess());
  PublishRasterWorkPhase(RasterWorkPhase::Rendering);
#ifdef __EMSCRIPTEN__
  TraceRasterDocumentTime(requestDocument.currentTime());
#endif
  const auto documentLockAcquiredAt = std::chrono::steady_clock::now();
  const auto releaseDocumentAccess = [&]() {
    workerTiming.documentWriteLockMs = ElapsedMsSince(documentLockAcquiredAt);
    documentAccess.reset();
  };
  syncCompositorForRequest(request, requestDocument, requestRenderer);
  const bool geometryDebugOverlay = applyGeometryDebugOverlayForRequest(requestRenderer);

  InteractionPromotionOutcome interactionPromotion;
  const std::vector<Entity> desiredEntities = (geometryDebugOverlay || compositor_ == nullptr)
                                                  ? std::vector<Entity>()
                                                  : DesiredCompositorEntities(request);
  const svg::compositor::InteractionHint desiredKind = DesiredInteractionKind(request);
  syncPromotionsForRequest(request, desiredEntities, desiredKind, interactionPromotion);

  // Everything below reads the root viewport, which the animation at this time may change.
  if (!svg::internal::PrepareAnimatedRootViewport(
          requestDocument, [this]() { return cancelRender_.isCancelled(); },
          requestRenderer.preparationScheduler())) {
    releaseDocumentAccess();
    finishCancelledForegroundIteration(requestRenderer);
    return;
  }
  const EditorRasterViewport rasterViewport =
      EffectiveRasterViewportForRequest(requestDocument, request.rasterViewport);
  const Vector2i semanticCanvasSize = requestDocument.canvasSize();
  const Vector2i outputCanvasSize = rasterViewport.outputSizePx;
  const svg::RenderViewport viewport{
      .size = Vector2d(outputCanvasSize.x, outputCanvasSize.y),
      .devicePixelRatio = 1.0,
  };
  const Transform2d surfaceFromCanvas =
      requestDocument.canvasFromDocumentTransform().inverse() * rasterViewport.outputFromDocument;
  const bool activeDragRequest = IsActiveDragRequest(request);
  workerTiming.setupMs = ElapsedMsSince(workerStart);

  const svg::compositor::CompositorController::FastPathCounters fastPathCountersBeforeRender =
      FastPathCountersOf(compositor_);
  int compositorRenderCount = 0;
  std::optional<svg::compositor::CompositorController::RenderFrameStats> earlierRenderStats;
  bool renderCompleted = runReplayRenderDelay();
  if (renderCompleted) {
    ZoneScopedN("Compositor::renderFrame");
    const auto renderFrameStart = std::chrono::steady_clock::now();
    renderCompleted = executeRenderPass(
        viewport, surfaceFromCanvas, requestRenderer, requestDocument, desiredEntities, desiredKind,
        interactionPromotion, compositorRenderCount, earlierRenderStats);
    workerTiming.renderFrameMs = ElapsedMsSince(renderFrameStart);
  }
  if (!renderCompleted || cancelRender_.isCancelled()) {
    releaseDocumentAccess();
    finishCancelledForegroundIteration(requestRenderer);
    return;
  }
  const bool desiredPromotionCoverageComplete =
      compositor_ != nullptr && !desiredEntities.empty() &&
      compositor_->interactionLayersCover(compositorEntities_, desiredEntities);

  // Tile offsets are relative to the document origin that the capture records, so both read the
  // viewBox that this render presented.
  const Box2d documentViewBox = UsableDocumentViewBox(requestDocument, semanticCanvasSize);
  const auto captured = CapturePresentationForRequest(request, requestDocument, compositorEntities_,
                                                      desiredPromotionCoverageComplete);
  releaseDocumentAccess();
  NotifyDocumentCapturedForTesting(request);

  PublishRasterWorkPhase(RasterWorkPhase::Publishing);
  const svg::RendererReadbackStats compositorReadbackStats = requestRenderer.consumeReadbackStats();
  noteGpuWaitOutcome(compositorReadbackStats);

  std::optional<RenderResult::CompositedPreview> compositedPreview;
  {
    const auto buildPreviewStart = std::chrono::steady_clock::now();
    const ScopedHeapDelta buildPreviewHeapDelta(MemoryStage::WorkerBuildPreview);
    compositedPreview = buildCompositedPreviewForRequest(
        request, rasterViewport, documentViewBox, outputCanvasSize, activeDragRequest,
        desiredPromotionCoverageComplete, requestRenderer);
    if (withholdCompositorTilesForTesting_.load(std::memory_order_acquire)) {
      compositedPreview.reset();
    }
    workerTiming.buildPreviewMs = ElapsedMsSince(buildPreviewStart);
  }
  const svg::RendererReadbackStats handoffReadbackStats = requestRenderer.consumeReadbackStats();
  noteGpuWaitOutcome(handoffReadbackStats);

  svg::RendererBitmap bitmap;
  finalizePresentationOutput(request, rasterViewport, documentViewBox, geometryDebugOverlay,
                             requestRenderer, compositorReadbackStats, handoffReadbackStats,
                             compositedPreview, bitmap, workerTiming);
  waitAtCompletionBarrierForTesting();
#ifdef __EMSCRIPTEN__
  ApplyGpuOwnerDispatchDelta(workerTiming, gpuOwnerDispatchesAtStart,
                             gpu::browser::ReadBrowserGpuOwnerDispatchTotals());
#endif
  publishCompletedRender(
      request, rasterViewport, outputCanvasSize, activeDragRequest, workerStart, captured.geometry,
      captured.fonts, std::move(bitmap), std::move(compositedPreview), fastPathCountersBeforeRender,
      compositorRenderCount, earlierRenderStats, interactionPromotion, workerTiming);
}

#if DONNER_THREADING_ENABLED
namespace {

tasks::AdoptedThread AdoptSchedulerSlot(tasks::TaskScheduler* scheduler) {
  return scheduler != nullptr ? scheduler->adopt() : tasks::AdoptedThread{};
}

#if defined(__EMSCRIPTEN__)
svg::Renderer CreateEmscriptenWorkerRenderer(tasks::TaskScheduler* scheduler) {
  if (scheduler != nullptr) {
    return svg::Renderer(svg::RendererOptions{.scheduler = scheduler});
  }
  return CreateSerialRenderer();
}
#endif

}  // namespace

void RenderWorker::workerLoop() {
  const tasks::AdoptedThread adoptedSlot = AdoptSchedulerSlot(scheduler_);
  (void)adoptedSlot;
#if defined(__EMSCRIPTEN__)
  svg::Renderer workerRenderer = CreateEmscriptenWorkerRenderer(scheduler_);
  const RasterTaskYieldScope rasterTaskYield;
#endif
  struct ScopedThumbnailRendererCleanup {
    std::unique_ptr<svg::RendererInterface>& renderer;
    svg::RendererInterface*& root;
    ~ScopedThumbnailRendererCleanup() {
      renderer.reset();
      root = nullptr;
    }
  } thumbnailRendererCleanup{sampleThumbnailRenderer_, sampleThumbnailRendererRoot_};

  while (true) {
#ifdef __EMSCRIPTEN__
    gpu::browser::FlushBrowserDeferredCallsOnThisThread();
#endif
    PublishRasterWorkPhase(RasterWorkPhase::IdleMaintenance);
    RenderResult::WorkerTimingBreakdown workerTiming;
    std::optional<RenderRequest> requestStorage;
    std::optional<SampleThumbnailRenderRequest> sampleThumbnailStorage;
    bool runCompositorWarmup = false;
    bool delaySampleThumbnailRendererCreation = false;
    {
      std::unique_lock<donner::Mutex> lock(mutex_, std::defer_lock);
      if (!waitForRenderOrIdleMaintenance(lock, workerTiming)) {
        continue;
      }
      waitForReplayDocumentAccess(lock);
      if (std::holds_alternative<ShutdownState>(workerState_)) {
        return;
      }
      if (finishCancelledBeforeRender(lock)) {
        continue;
      }
      if (auto* rendering = std::get_if<RenderingState>(&workerState_)) {
        assert(rendering->pendingRequest.has_value() &&
               "Rendering worker state requires a pending request while waiting");
        requestStorage.emplace(std::move(*rendering->pendingRequest));
        rendering->pendingRequest.reset();
        cancelRender_.reset();
      } else {
        assert(std::holds_alternative<IdleState>(workerState_));
        if (pendingCompositorWarmup_) {
          pendingCompositorWarmup_ = false;
          cancelCompositorWarmup_.reset();
          compositorWarmupActive_ = true;
          runCompositorWarmup = true;
        } else {
          assert(pendingSampleThumbnail_.has_value());
          sampleThumbnailStorage.emplace(std::move(*pendingSampleThumbnail_));
          pendingSampleThumbnail_.reset();
          cancelSampleThumbnail_.reset();
          sampleThumbnailCancelRequestedNs_.store(0, std::memory_order_release);
          sampleThumbnailActive_ = true;
          discardActiveSampleThumbnailResult_ = false;
          cancelSampleThumbnailAfterRendererCreation_ = false;
          foregroundHandoffCountedForRendererCreation_ = false;
#if defined(__EMSCRIPTEN__)
          delaySampleThumbnailRendererCreation = prepareSampleThumbnailRendererForRequest(
              sampleThumbnailRenderer_, sampleThumbnailRendererRoot_, &workerRenderer);
#else
          delaySampleThumbnailRendererCreation = prepareSampleThumbnailRendererForRequest(
              sampleThumbnailRenderer_, sampleThumbnailRendererRoot_,
              sampleThumbnailStorage->nativeRenderer);
#endif
          ++sampleThumbnailCounters_.started;
        }
      }
    }

    if (runCompositorWarmup) {
      runCompositorWarmupIteration();
      continue;
    }
    if (sampleThumbnailStorage.has_value()) {
#if defined(__EMSCRIPTEN__)
      runSampleThumbnailIteration(std::move(*sampleThumbnailStorage), &workerRenderer,
                                  delaySampleThumbnailRendererCreation);
#else
      runSampleThumbnailIteration(std::move(*sampleThumbnailStorage), nullptr,
                                  delaySampleThumbnailRendererCreation);
#endif
      continue;
    }

    assert(requestStorage.has_value());
#if defined(__EMSCRIPTEN__)
    runForegroundIteration(*requestStorage, workerRenderer, workerTiming);
#else
    runForegroundIteration(*requestStorage, requestStorage->lease.renderer(), workerTiming);
#endif
    renderedOnce_ = true;
  }
}
#endif

}  // namespace donner::editor
