#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/EditorShell.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#if DONNER_THREADING_ENABLED
#include <future>
#endif
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#include <malloc.h>

#include "donner/editor/wasm/EditorTaskScheduler.h"
#endif

#include "GLFW/glfw3.h"
#include "donner/base/MemoryAttribution.h"
#include "donner/base/RcString.h"
#include "donner/base/StringUtils.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/CssSourceSyntax.h"
#include "donner/editor/DisclosureChevron.h"
#include "donner/editor/DocumentPresentationCompositor.h"
#include "donner/editor/DocumentSave.h"
#include "donner/editor/DragCoalesce.h"
#include "donner/editor/EditorDockLayout.h"
#include "donner/editor/EditorFrameScheduling.h"
#include "donner/editor/EditorParseOptions.h"
#include "donner/editor/EditorSampleCatalog.h"
#include "donner/editor/EditorShellInternal.h"
#include "donner/editor/EditorShellPresentation.h"
#include "donner/editor/EditorSymbolGlyphs.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/ExternalUrlLauncher.h"
#include "donner/editor/FillStrokeWidget.h"
#include "donner/editor/FocusView.h"
#include "donner/editor/FrameMissTelemetry.h"
#include "donner/editor/ImGuiClipboard.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/KeyboardShortcutPolicy.h"
#include "donner/editor/LockState.h"
#include "donner/editor/NativeWindowChrome.h"
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
#include "donner/editor/NativeMenuMac.h"
#endif
#include "donner/editor/PinchZoomPolicy.h"
#include "donner/editor/SelectionTransformHandles.h"
#include "donner/editor/SerialRenderer.h"
#include "donner/editor/SessionUiShapes.h"
#include "donner/editor/ShapeClipboardCommands.h"
#include "donner/editor/ShapeClipboardPayload.h"
#include "donner/editor/SourceSelection.h"
#include "donner/editor/SourceSync.h"
#include "donner/editor/StyleSourceAnnotations.h"
#include "donner/editor/TextToOutlines.h"
#include "donner/editor/ToolbarIconSet.h"
#include "donner/editor/TracyWrapper.h"
#include "donner/editor/UndoTimeline.h"
#include "donner/editor/ViewportSvgExport.h"
#include "donner/editor/WholeAppWorkerBridge.h"
#include "donner/editor/XmlAutocomplete.h"
#include "donner/editor/gui/EditorWindow.h"
#ifdef DONNER_EDITOR_WGPU
#include "donner/editor/gui/UiTextureRegistration.h"
#endif
#ifndef __EMSCRIPTEN__
#include "donner/editor/repro/ReplayResourceBudget.h"
#include "donner/editor/repro/ReproFile.h"
#include "donner/editor/repro/ReproRecorder.h"
#endif
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/internal/PresentedRootViewport.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/renderer/RendererInterface.h"
#ifdef DONNER_EDITOR_WGPU
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeCheckerboardPipeline.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#endif
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/resources/FontManager.h"
#include "embed_resources/FiraCodeFont.h"
#include "embed_resources/RobotoFont.h"

namespace donner::editor {
namespace {
thread_local std::string gIsolatedReplayClipboard;

const char* GetIsolatedReplayClipboard(ImGuiContext*) {
  return gIsolatedReplayClipboard.c_str();
}

void SetIsolatedReplayClipboard(ImGuiContext*, const char* text) {
  gIsolatedReplayClipboard = text != nullptr ? text : "";
}

}  // namespace

#ifdef __EMSCRIPTEN__
namespace {

std::atomic<int> gBrowserOverlayStateRequest{0};
std::atomic<bool> gBrowserOverlayControlEnabled{false};
constexpr std::size_t kEyedropperTestFieldMaxBytes = 512u;

}  // namespace

extern "C" EMSCRIPTEN_KEEPALIVE int donner_set_overlay_state(int key, int enabled) {
  if (!gBrowserOverlayControlEnabled.load(std::memory_order_acquire) || (key != 0 && key != 1) ||
      (enabled != 0 && enabled != 1)) {
    return 0;
  }

  const int request = 1 + key * 2 + enabled;
  gBrowserOverlayStateRequest.store(request, std::memory_order_release);
  return 1;
}

int SampleThumbnailRendererCreationRequestForTesting() {
  // clang-format off
  return MAIN_THREAD_EM_ASM_INT({
    const raw =
        new URLSearchParams(window.location.search).get('sampleThumbnailRendererCreationRequest');
    const value = Number(raw || 0);
    return Number.isFinite(value) ? Math.max(0, Math.min(64, Math.floor(value))) : 0;
  });
  // clang-format on
}

int SampleThumbnailRendererCreationDelayMsForTesting() {
  // clang-format off
  return MAIN_THREAD_EM_ASM_INT({
    const raw =
        new URLSearchParams(window.location.search).get('sampleThumbnailRendererCreationDelayMs');
    const value = Number(raw || 0);
    return Number.isFinite(value) ? Math.max(0, Math.min(5000, Math.floor(value))) : 0;
  });
  // clang-format on
}

/// The page's `testControl` query parameter. The order matches the names in
/// \ref BrowserTestControlForTesting.
enum class BrowserTestControl : int { None = 0, Overlay, Eyedropper, DrawnPositions };

BrowserTestControl BrowserTestControlForTesting() {
  // clang-format off
  static const int control = MAIN_THREAD_EM_ASM_INT({
    const name = new URLSearchParams(window.location.search).get('testControl');
    return (['overlay', 'eyedropper', 'drawn-positions'].indexOf(name) + 1);
  });
  // clang-format on
  return static_cast<BrowserTestControl>(control);
}

bool BrowserOverlayControlEnabledForTesting() {
  return BrowserTestControlForTesting() == BrowserTestControl::Overlay;
}

bool BrowserEyedropperControlEnabledForTesting() {
  return BrowserTestControlForTesting() == BrowserTestControl::Eyedropper;
}

/// Where \p frame draws the dragged layer, in document units, or nothing outside a drag.
std::optional<Vector2d> DrawnDragPositionDoc(const FramePresentation* frame) {
  if (frame == nullptr) {
    return std::nullopt;
  }
  const auto& tiles = frame->tiles();
  const auto target = std::ranges::find_if(
      tiles, [](const GlTextureCache::TileView& tile) { return tile.isDragTarget; });
  if (target == tiles.end()) {
    return std::nullopt;
  }
  return target->documentFromCachedDocument.transformPosition(target->canvasOffsetDoc);
}

struct EyedropperSelectedTestFields {
  std::string id;
  std::string style;
  std::string text;
};

EyedropperSelectedTestFields ReadEyedropperSelectedTestFields(const svg::SVGElement& selected) {
  EyedropperSelectedTestFields fields;
  selected.withReadAccess([&](svg::DocumentReadAccess&, EntityHandle) {
    fields.id =
        std::string(std::string_view(selected.id()).substr(0, kEyedropperTestFieldMaxBytes));
    if (const std::optional<RcString> style = selected.getAttribute("style")) {
      fields.style = std::string(std::string_view(*style).substr(0, kEyedropperTestFieldMaxBytes));
    }
    if (selected.type() == svg::ElementType::Text) {
      const RcString content = selected.cast<svg::SVGTextElement>().textContent();
      fields.text = std::string(std::string_view(content).substr(0, kEyedropperTestFieldMaxBytes));
      for (std::optional<svg::SVGElement> child = selected.firstChild(); child.has_value();
           child = child->nextSibling()) {
        if (child->type() == svg::ElementType::TSpan) {
          const std::size_t remaining = kEyedropperTestFieldMaxBytes - fields.text.size();
          if (remaining == 0u) {
            break;
          }
          const RcString childText = child->cast<svg::SVGTSpanElement>().textContent();
          fields.text += std::string(std::string_view(childText).substr(0, remaining));
        }
      }
    }
  });
  return fields;
}

void PublishEyedropperTestState(std::string_view activeFill, std::string_view activeStroke,
                                std::string_view selectedStyle, std::string_view selectedText,
                                bool strokeActive, bool sourcePaneFocused,
                                bool sourceSelectionActive, std::size_t undoEntryCount,
                                std::size_t sourceBufferByteLength,
                                std::size_t sourceSelectionByteLength,
                                std::size_t sourceDiagnosticCount, bool textSyncWakePending,
                                double documentGeneration, std::string_view selectedId) {
  // INVARIANT: A synchronous publish can deadlock against a canvas readback waiting on this thread.
  // The async callback owns and frees the bounded copies because the source strings may expire
  // first.
  const auto copy = [](std::string_view value) {
    return value.empty()
               ? strdup("")
               : strndup(value.data(), std::min(value.size(), kEyedropperTestFieldMaxBytes));
  };
  char* fill = copy(activeFill);
  char* stroke = copy(activeStroke);
  char* style = copy(selectedStyle);
  char* text = copy(selectedText);
  char* id = copy(selectedId);
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        try {
          window['__donnerEyedropperTestState'] = ({
            'activeFill' : UTF8ToString($0),
            'activeStroke' : UTF8ToString($1),
            'selectedStyle' : UTF8ToString($2),
            'selectedText' : UTF8ToString($3),
            'activePaintTarget' : $4 ? 'stroke' : 'fill',
            'sourcePaneFocused' : !!$5,
            'sourceSelectionActive' : !!$6,
            'undoEntryCount' : Number($7),
            'sourceBufferByteLength' : Number($8),
            'sourceSelectionByteLength' : Number($9),
            'sourceDiagnosticCount' : Number($10),
            'textSyncWakePending' : !!$11,
            'documentGeneration' : Number($12),
            'selectedId' : UTF8ToString($13),
          });
        } finally {
          _free($0);
          _free($1);
          _free($2);
          _free($3);
          _free($13);
        }
      },
      fill, stroke, style, text, strokeActive,
      sourcePaneFocused, sourceSelectionActive, undoEntryCount,
      sourceBufferByteLength, sourceSelectionByteLength, sourceDiagnosticCount,
      textSyncWakePending, documentGeneration, id);
  // clang-format on
}

void PublishEyedropperShortcutProbe(bool wantTextInput, bool popupOpen, bool sourcePaneFocused,
                                    bool textToolActive, bool textEditing, bool eyedropperActive,
                                    bool iDown, bool iPressed, bool escapeDown, bool escapePressed,
                                    bool canArm, bool appFocusLost, bool mouseLeftClicked,
                                    bool mouseLeftDown) {
  // INVARIANT: A synchronous publish can deadlock against a canvas readback waiting on this thread.
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const previous = window['__donnerEyedropperShortcutProbe'] || {};
        const gate = ({
          'wantTextInput' : !!$0,
          'popupOpen' : !!$1,
          'sourcePaneFocused' : !!$2,
          'textToolActive' : !!$3,
          'textEditing' : !!$4,
          'eyedropperActive' : !!$5,
          'iDown' : !!$6,
          'iPressed' : !!$7,
          'escapeDown' : !!$8,
          'escapePressed' : !!$9,
          'canArm' : !!$10,
          'appFocusLost' : !!$11,
          'mouseLeftClicked' : !!$12,
          'mouseLeftDown' : !!$13,
          'domActiveElementId' : String((document.activeElement && document.activeElement.id) || "").slice(0, 64),
          'domActiveElementTag' : String((document.activeElement && document.activeElement.tagName) || "").slice(0, 32),
          'frameNumber' : Number(window['__donnerMainLoopRenderedFrames'] || 0),
        });
        previous['current'] = gate;
        if (gate['iPressed']) {
          previous['iPressCount'] = Number(previous['iPressCount'] || 0) + 1;
          previous['lastIPress'] = gate;
        }
        if (gate['escapePressed']) {
          previous['escapePressCount'] = Number(previous['escapePressCount'] || 0) + 1;
          previous['lastEscapePress'] = gate;
        }
        window['__donnerEyedropperShortcutProbe'] = previous;
      },
      wantTextInput, popupOpen, sourcePaneFocused, textToolActive, textEditing,
      eyedropperActive, iDown, iPressed, escapeDown, escapePressed, canArm,
      appFocusLost, mouseLeftClicked, mouseLeftDown);
  // clang-format on
}

// INVARIANT: Page DOM access belongs to the browser main thread. The canvas-owning pthread
// publishes asynchronously so a simultaneous canvas readback cannot deadlock it.
namespace internal {

void PublishActiveSampleId(const char* sampleId) {
  // clang-format off: EM_JS and EM_ASM bodies are JavaScript, which clang-format rewrites
  // as C++ - it has already split a `===` into `== =` elsewhere in the editor, a SyntaxError
  // the browser reports only once that arm is built.
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const id = UTF8ToString($0);
        const canvas = document.getElementById('canvas');
        if (canvas) {
          canvas.setAttribute('data-active-sample-id', id);
        }

        window['__donnerActiveSampleStats'] = ({
          'sampleId' : id,
          'activatedAtMs' : performance.now(),
        });
      },
      sampleId);
  // clang-format on
}

}  // namespace internal

constexpr std::uint64_t kSampleThumbnailCardCountRadix = 4096u;

std::uint64_t PackSampleThumbnailCardCounts(std::size_t ready, std::size_t visible,
                                            std::size_t registrationPending,
                                            std::size_t registrationFailed) {
  const auto bounded = [](std::size_t value) {
    return std::min<std::uint64_t>(value, kSampleThumbnailCardCountRadix - 1u);
  };
  return bounded(ready) + kSampleThumbnailCardCountRadix * bounded(visible) +
         kSampleThumbnailCardCountRadix * kSampleThumbnailCardCountRadix *
             bounded(registrationPending) +
         kSampleThumbnailCardCountRadix * kSampleThumbnailCardCountRadix *
             kSampleThumbnailCardCountRadix * bounded(registrationFailed);
}

void PublishSampleThumbnailStats(int requested, int started, int completed, int rendered,
                                 double cardCounts, int pending, int active, int resultReady,
                                 int foregroundHandoffWaits, int firstAttemptCompleted,
                                 int offscreenRendererConstructionStarts,
                                 int offscreenRendererConstructionBlocked, int drained,
                                 int readbackCount, int fontPreviewObligations) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const cardCountRadix = 4096;
        const cardCount = (field) => Math.floor($4 / (cardCountRadix ** field)) % cardCountRadix;
        const ready = cardCount(0);
        const frame = Number(window['__donnerMainLoopRenderedFrames'] || 0) + 1;
        const previous = window['__donnerSampleThumbnailStats'] || ({
                           'carouselFrame' : frame,
                           'firstRequestFrame' : 0,
                           'ready' : 0,
                           'publicationFrames' : ([]),
                         });
        const publicationFrames = Array.isArray(previous['publicationFrames'])
                                      ? previous['publicationFrames'].slice()
                                      : ([]);
        for (let published = Number(previous['ready'] || 0); published < ready; ++published) {
          publicationFrames.push(frame);
        }
        window['__donnerSampleThumbnailStats'] = ({
          'carouselFrame' : Number(previous['carouselFrame'] || frame),
          'firstRequestFrame' : Number(previous['firstRequestFrame'] || ($0 > 0 ? frame : 0)),
          'publishedAtMs' : performance.now(),
          'publicationGeneration' : Number(previous['publicationGeneration'] || 0) + 1,
          'requested' : $0,
          'started' : $1,
          'completed' : $2,
          'rendered' : $3,
          'ready' : ready,
          'visible' : cardCount(1),
          'registrationPending' : cardCount(2),
          'registrationFailed' : cardCount(3),
          'publicationFrames' : publicationFrames,
          'pending' : Boolean($5),
          'active' : Boolean($6),
          'resultReady' : Boolean($7),
          'foregroundHandoffWaits' : $8,
          'firstAttemptCompleted' : Boolean($9),
          'offscreenRendererConstructionStarts' : $10,
          'offscreenRendererConstructionBlocked' : Boolean($11),
          'drained' : Boolean($12),
          'explicitPreviewReadbackTotal' : $13,
          'fontPreviewObligations' : $14,
        });
      },
      requested, started, completed, rendered, cardCounts, pending, active, resultReady,
      foregroundHandoffWaits, firstAttemptCompleted, offscreenRendererConstructionStarts,
      offscreenRendererConstructionBlocked, drained, readbackCount, fontPreviewObligations);
  // clang-format on
}

void PublishInteractionStats(int selectedCount, int pendingClick, int workerBusy, int dragging,
                             int dragHasVisualChange, double pointerX, double pointerY,
                             int eyedropperArmed, int eyedropperReady, int eyedropperUnavailable,
                             bool renderRequestPending, bool viewportSettlePending) {
  // INVARIANT: Publish the applied pointer in CSS pixels. A probe that observes only the DOM
  // move may click before its queued coordinates reach the app thread and hit an old position.
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerInteractionStats'] = ({
          'selectedCount' : $0,
          'pendingClick' : !!$1,
          'workerBusy' : !!$2,
          'dragging' : !!$3,
          moved : !!$4,
          'pointerX' : $5,
          'pointerY' : $6,
          'eyedropperArmed' : !!$7,
          'eyedropperReady' : !!$8,
          'eyedropperUnavailable' : !!$9,
          'renderRequestPending' : !!$10,
          'viewportSettlePending' : !!$11,
        });
      },
      selectedCount, pendingClick, workerBusy, dragging, dragHasVisualChange, pointerX, pointerY,
      eyedropperArmed, eyedropperReady, eyedropperUnavailable, renderRequestPending, viewportSettlePending);
  // clang-format on
}

/// Publish bounded provenance for the immutable frame selected by the UI.
void PublishOverlayStats(int compositorTileOverlay, int geometryDebugOverlay,
                         int selectionChromeSnapshotPresent, double currentDocVersion,
                         double displayedDocVersion, double frameId, double captureId,
                         double documentRevision, int followsPointer, int overviewRaster,
                         double rasterX, double rasterY, double rasterWidth, double rasterHeight,
                         int rasterOutputWidth, int rasterOutputHeight) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerOverlayStats'] = ({
          'compositorTileOverlay' : !!$0,
          'geometryDebugOverlay' : !!$1,
          'selectionChromeSnapshotPresent' : !!$2,
          'currentDocVersion' : $3,
          'displayedDocVersion' : $4,
          'frameId' : $5,
          'captureId' : $6,
          'documentRevision' : $7,
          'followsPointer' : !!$8,
          'overviewRaster' : !!$9,
          'rasterX' : $10,
          'rasterY' : $11,
          'rasterWidth' : $12,
          'rasterHeight' : $13,
          'rasterOutputWidth' : $14,
          'rasterOutputHeight' : $15,
        });
      },
      compositorTileOverlay, geometryDebugOverlay, selectionChromeSnapshotPresent,
      currentDocVersion, displayedDocVersion, frameId, captureId, documentRevision, followsPointer, overviewRaster,
      rasterX, rasterY, rasterWidth, rasterHeight, rasterOutputWidth, rasterOutputHeight);
  // clang-format on
}

void PublishFrameOverlayStats(int tileOverlay, int debugOverlay, int chromePresent,
                              double documentVersion, double displayedVersion,
                              const FramePresentation* presentation) {
  const Box2d raster = presentation != nullptr ? presentation->rasterDocumentRect() : Box2d();
  const Vector2i size =
      presentation != nullptr ? presentation->rasterOutputSizePx() : Vector2i::Zero();
  PublishOverlayStats(
      tileOverlay, debugOverlay, chromePresent, documentVersion, displayedVersion,
      presentation != nullptr ? static_cast<double>(presentation->frameId()) : 0.0,
      presentation != nullptr ? static_cast<double>(presentation->identity().captureId) : 0.0,
      presentation != nullptr ? static_cast<double>(presentation->identity().documentRevision)
                              : 0.0,
      presentation != nullptr && presentation->followsPointer(),
      presentation != nullptr && presentation->usesOverviewRaster(), raster.topLeft.x,
      raster.topLeft.y, raster.size().x, raster.size().y, size.x, size.y);
}

/// Publish pane and presented-document rectangles in page CSS pixels. Browser probes
/// need both rectangles because the canvas element also covers editor chrome.
void PublishViewportStats(double paneX, double paneY, double paneWidth, double paneHeight,
                          double documentX, double documentY, double documentWidth,
                          double documentHeight, double zoom, double documentCanvasCommits,
                          double overviewInfillRenders) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerViewportStats'] = ({
          'paneX' : $0,
          'paneY' : $1,
          'paneWidth' : $2,
          'paneHeight' : $3,
          'documentX' : $4,
          'documentY' : $5,
          'documentWidth' : $6,
          'documentHeight' : $7,
          'zoom' : $8,
          'documentCanvasCommits' : $9,
          'overviewInfillRenders' : $10,
        });
      },
      paneX, paneY, paneWidth, paneHeight, documentX, documentY, documentWidth, documentHeight,
      zoom, documentCanvasCommits, overviewInfillRenders);
  // clang-format on
}

void PublishPendingUnderlayDrawStats(int checkerboardDrawCount, int overviewTileDrawCount,
                                     int activeTileDrawCount, double directTotalMs) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const sequence = Number(window['__donnerUnderlayDrawSequence'] || 0) + 1;
        window['__donnerUnderlayDrawSequence'] = sequence;
        window['__donnerPendingUnderlayDrawStats'] = ({
          'sequence' : sequence,
          'checkerboardDraws' : $0,
          'overviewTileDraws' : $1,
          'activeTileDraws' : $2,
          'directTotalMs' : $3,
        });
      },
      checkerboardDrawCount, overviewTileDrawCount, activeTileDrawCount, directTotalMs);
  // clang-format on
}

void PublishLayerThumbnailStats(double rowCount, double renderedCount, double reusedCount,
                                double deferredCount, double skippedForCanvasInvalidationCount,
                                double snapshotRebuildCount, double bitmapCount, double bitmapBytes,
                                double textureSnapshotCount, double textureCount,
                                double refreshPasses, double renderAttempts, bool previewPaused) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerLayerThumbnailStats'] = ({
          'rowCount' : $0,
          'renderedCount' : $1,
          'reusedCount' : $2,
          'deferredCount' : $3,
          'skippedForCanvasInvalidationCount' : $4,
          'snapshotRebuildCount' : $5,
          'bitmapCount' : $6,
          'bitmapBytes' : $7,
          'textureSnapshotCount' : $8,
          'textureCount' : $9,
          'refreshPasses' : $10,
          'renderAttempts' : $11,
          'previewPaused' : !!$12,
        });
      },
      rowCount, renderedCount, reusedCount, deferredCount, skippedForCanvasInvalidationCount,
      snapshotRebuildCount, bitmapCount, bitmapBytes, textureSnapshotCount, textureCount,
      refreshPasses, renderAttempts, previewPaused);
  // clang-format on
}

// INVARIANT: Attribute work to the UI stage that performs it. The performance probe divides
// these cumulative costs by its rendered-frame count.
void AccumulateFrameLoopPhaseCost(double layoutMs, double menusDialogsMs, double sourcePaneMs,
                                  double renderPaneMs, double sidebarsMs, double splittersMs,
                                  double nonUiMs, double imguiRenderMs, double imguiDrawMs) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const stats = window['__donnerFrameLoopStats'];
        if (!stats) {
          return;
        }

        let totals = stats['phaseTotalsMs'];
        if (!totals) {
          totals = ({
            'layout' : 0,
            'menusDialogs' : 0,
            'sourcePane' : 0,
            'renderPane' : 0,
            'sidebars' : 0,
            'splitters' : 0,
            'nonUi' : 0,
            'imguiRender' : 0,
            'imguiDraw' : 0,
          });
          stats['phaseTotalsMs'] = totals;
        }
        totals['layout'] += $0;
        totals['menusDialogs'] += $1;
        totals['sourcePane'] += $2;
        totals['renderPane'] += $3;
        totals['sidebars'] += $4;
        totals['splitters'] += $5;
        totals['nonUi'] += $6;
        totals['imguiRender'] += $7;
        totals['imguiDraw'] += $8;
      },
      layoutMs, menusDialogsMs, sourcePaneMs, renderPaneMs, sidebarsMs, splittersMs, nonUiMs,
      imguiRenderMs, imguiDrawMs);
  // clang-format on
}

void PublishPresentationResourceStats(double totalTrackedBytes, double peakTrackedBytes,
                                      double documentCompositeBytes, double pendingRetiredBytes,
                                      double agedRetiredBytes, double activeTileTextures,
                                      double overviewTileTextures, double pendingRetiredTextures,
                                      double agedRetiredTextures, double retiredFrameCount,
                                      double lifetimeTextureCreates, double lifetimeBufferCreates) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerPresentationResourceStats'] = ({
          'totalTrackedBytes' : $0,
          'peakTrackedBytes' : $1,
          'documentCompositeBytes' : $2,
          'pendingRetiredBytes' : $3,
          'agedRetiredBytes' : $4,
          'activeTileTextures' : $5,
          'overviewTileTextures' : $6,
          'pendingRetiredTextures' : $7,
          'agedRetiredTextures' : $8,
          'retiredFrameCount' : $9,
          'lifetimeTextureCreates' : $10,
          'lifetimeBufferCreates' : $11,
        });
      },
      totalTrackedBytes, peakTrackedBytes, documentCompositeBytes, pendingRetiredBytes,
      agedRetiredBytes, activeTileTextures, overviewTileTextures, pendingRetiredTextures,
      agedRetiredTextures, retiredFrameCount, lifetimeTextureCreates, lifetimeBufferCreates);
  // clang-format on
}

void PublishEmbeddedIconFirstPresentationStats(int readbackCount, int cacheEntries, int gpuAtlases,
                                               double gpuBytes) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerEmbeddedIconFirstPresentationStats'] = ({
          'readbackCount' : $0,
          'cacheEntries' : $1,
          'gpuAtlases' : $2,
          'gpuBytes' : $3,
        });
      },
      readbackCount, cacheEntries, gpuAtlases, gpuBytes);
  // clang-format on
}

#endif

using namespace internal;

namespace internal {
/// Convert the text tool's drag-to-create preview into the overlay
/// snapshot's pushed-state form.
std::optional<SelectionChromeSnapshot::TextBoxDragPreview> TextBoxDragPreviewFromTool(
    const std::optional<TextTool::DragPreviewChrome>& preview) {
  if (!preview.has_value()) {
    return std::nullopt;
  }
  return SelectionChromeSnapshot::TextBoxDragPreview{
      .boxDoc = preview->boxDoc,
      .baselineStartDoc = preview->baselineStartDoc,
      .baselineEndDoc = preview->baselineEndDoc,
      .ibeamTopDoc = preview->ibeamTopDoc,
      .ibeamBottomDoc = preview->ibeamBottomDoc,
  };
}
}  // namespace internal

/// Device whose runtime state is owned by the presentation thread.
std::shared_ptr<geode::GeodeDevice> UiGeodeDevice(gui::EditorWindow& window) {
#ifdef DONNER_EDITOR_WGPU
  return window.geodeFramebufferDevice();
#else
  return window.geodeDevice();
#endif
}

void ConfigureNativeGpuIdleMaintenance(RenderWorker& worker,
                                       std::shared_ptr<geode::GeodeDevice> context,
                                       bool warmFilterPrograms) {
#if defined(DONNER_EDITOR_WGPU) && !defined(__EMSCRIPTEN__)
  if (!context) {
    return;
  }
  worker.setIdleMaintenance([context] { context->pollIdle(); },
                            [context] { return context->hasIdleWork(); });
  context->setIdleWakeCallback([target = &worker] { target->requestIdleMaintenance(); });
  if (warmFilterPrograms) {
    worker.setIdleWarmup([context] { return context->buildFilterEngineStep(); });
  }
#else
  (void)worker;
  (void)context;
  (void)warmFilterPrograms;
#endif
}

/// Warm the icon cache before the first UI frame. GPU backends retain shared atlas snapshots;
/// software backends retain sliced bitmaps.
void PrewarmEditorIcons() {
  std::vector<EmbeddedSvgIconRequest> requests;
  for (const auto& group : {ToolbarIconPrewarmRequests(), DisclosureChevronPrewarmRequests(),
                            LayersPanelIconPrewarmRequests(), SidebarIconPrewarmRequests()}) {
    requests.insert(requests.end(), group.begin(), group.end());
  }
  PrewarmEmbeddedSvgIcons(requests);
}

namespace internal {
RegisteredEmbeddedIcon RegisterEmbeddedIconRaster(GlTextureCache& cache, std::uint64_t stableId,
                                                  const EmbeddedSvgIconRaster& raster) {
  if (raster.textureSnapshot != nullptr) {
    const GlTextureCache::ThumbnailTextureView retained =
        cache.retainThumbnailTextureSnapshot(stableId, raster.textureSnapshot, raster.tintableMask);
    return {retained.texture, raster.uvTopLeft(), raster.uvBottomRight()};
  }
  const GlTextureCache::ThumbnailTextureView uploaded =
      cache.uploadThumbnail(stableId, raster.bitmap);
  return {uploaded.texture, Vector2d::Zero(), uploaded.uvBottomRight};
}
}  // namespace internal

void EditorShell::installCatalogFonts() {
  svg::FontManager::SetDefaultFontProvider(&fontCatalog_);
  if (const auto store = fontCatalog_.encodedStore()) {
    catalogFontWakeTarget_ = std::make_shared<CatalogFontWakeTarget>();
    catalogFontWakeTarget_->window = &window_;
    store->setWakeCallback([weakTarget = std::weak_ptr(catalogFontWakeTarget_)] {
      if (const auto target = weakTarget.lock()) {
        std::lock_guard lock(target->mutex);
        if (target->window) {
          target->window->wakeEventLoop();
        }
      }
    });
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
    catalogFontSession_ = whole_app_worker::InstallCatalogFonts(store);
#endif
  }
}

void EditorShell::initializePresentationRenderers() {
#ifdef DONNER_EDITOR_WGPU
  const std::shared_ptr<geode::GeodeDevice> framebufferDevice = UiGeodeDevice(window_);
  if (framebufferDevice == nullptr) {
    return;
  }
  directCheckerboardRenderer_ =
      std::make_unique<FramebufferCheckerboardRenderer>(framebufferDevice);
  directDocumentRenderer_ = std::make_unique<svg::RendererGeode>(framebufferDevice);
  directOverlayRenderer_ = std::make_unique<svg::RendererGeode>(framebufferDevice);
  // INVARIANT: Reuse the UI-owned renderer so prewarming does not open a headless device.
  // The destructor clears the borrowed renderer before its owner releases it.
  ConfigureEmbeddedSvgIconRenderer(*directOverlayRenderer_);
#else
  documentPresentationCompositor_ = std::make_unique<DocumentPresentationCompositor>();
#endif
}

void EditorShell::initializeFontPreviewCache() {
#ifndef __EMSCRIPTEN__
  if (!options_.fontPreviewCachePath.empty() && !options_.editorBuildInfo.empty()) {
    fontPreviewCache_ =
        std::make_unique<FontPreviewCache>(options_.fontPreviewCachePath, options_.editorBuildInfo);
  }
#endif
}

void EditorShell::queueBackgroundFontPreviews() {
  for (const auto& family : fontCatalog_.families()) {
    backgroundFontPreviewFamilies_.push_back(family.family);
    pendingFontPreviews_.push_back(family.family);
  }
  if (!pendingFontPreviews_.empty()) {
    window_.wakeEventLoop();
  }
}

void EditorShell::configureSourceAutocomplete() {
  textEditor_.setAutocompleteProvider([this](const TextEditor::AutocompleteRequest& request)
                                          -> std::optional<TextEditor::AutocompleteResponse> {
    XmlAutocompleteContext context =
        DetectXmlAutocompleteContext(request.source, request.cursorOffset);
    if (context.kind == XmlAutocompleteContextKind::Unknown) {
      return std::nullopt;
    }

    XmlAutocompleteSelectorCatalog selectorCatalog;
    if (context.kind == XmlAutocompleteContextKind::CssSelector && app_.hasDocument()) {
      if (auto access = app_.document().document().tryReadAccess(); access.has_value()) {
        std::vector<svg::SVGElement> pending{app_.document().document().svgElement()};
        while (!pending.empty() && !selectorCatalog.full()) {
          const svg::SVGElement element = pending.back();
          pending.pop_back();
          const RcString className = element.className();
          selectorCatalog.addClassList(className);
          const RcString id = element.id();
          selectorCatalog.addId(id);
          for (auto child = element.firstChild(); child; child = child->nextSibling()) {
            pending.push_back(*child);
          }
        }
        selectorCatalog.finish();
      }
    }
    std::vector<std::string> customPropertyNames;
    if (context.kind == XmlAutocompleteContextKind::CssDeclarationName ||
        context.kind == XmlAutocompleteContextKind::CssVariableName) {
      customPropertyNames = CollectDeclaredCustomPropertyNames(request.source);
    }

    TextEditor::AutocompleteResponse response;
    response.replaceStartOffset = context.replaceStartOffset;
    response.replaceEndOffset = context.replaceEndOffset;
    const XmlAutocompleteData data{
        .classNames = selectorCatalog.classNames(),
        .ids = selectorCatalog.ids(),
        .customPropertyNames = customPropertyNames,
    };
    for (const XmlAutocompleteSuggestion& suggestion :
         BuildXmlAutocompleteSuggestions(context, data)) {
      response.suggestions.push_back(TextEditor::AutocompleteSuggestion{
          .displayText = RcString(suggestion.displayText),
          .insertText = RcString(suggestion.insertText),
      });
    }
    return response;
  });
}

void EditorShell::configureEditorFonts() {
  ImGuiIO& io = ImGui::GetIO();
  const gui::EditorWindowFonts& existingFonts = window_.editorFonts();
  if (existingFonts.complete()) {
    // INVARIANT: Reuse window-owned fonts across shells. Rebuilding an uploaded ImGui font atlas
    // can leave the next WGPU draw with a null texture view.
    uiFontBold_ = existingFonts.uiBold;
    codeFont_ = existingFonts.code;
  } else {
    const ResourceLease regular(embedded::kRobotoRegularTtf);
    const ResourceLease bold(embedded::kRobotoBoldTtf);
    const ResourceLease code(embedded::kFiraCodeRegularTtf);
    ImFontConfig fontCfg;
    fontCfg.FontDataOwnedByAtlas = false;
    const double displayScale = window_.displayScale();
    ImFont* uiFontRegular = io.Fonts->AddFontFromMemoryTTF(
        const_cast<unsigned char*>(regular.data()), static_cast<int>(regular.size()),
        static_cast<float>(15.0 * displayScale), &fontCfg, kEditorGlyphRanges);
    uiFontBold_ = io.Fonts->AddFontFromMemoryTTF(
        const_cast<unsigned char*>(bold.data()), static_cast<int>(bold.size()),
        static_cast<float>(15.0 * displayScale), &fontCfg, kEditorGlyphRanges);
    codeFont_ = io.Fonts->AddFontFromMemoryTTF(
        const_cast<unsigned char*>(code.data()), static_cast<int>(code.size()),
        static_cast<float>(14.0 * displayScale), &fontCfg, kEditorGlyphRanges);
    ImFontConfig codeSymbolFontCfg = fontCfg;
    codeSymbolFontCfg.MergeMode = true;
    std::ignore = io.Fonts->AddFontFromMemoryTTF(
        const_cast<unsigned char*>(regular.data()), static_cast<int>(regular.size()),
        static_cast<float>(14.0 * displayScale), &codeSymbolFontCfg, kEditorSymbolGlyphRanges);
    window_.setEditorFonts({
        .resourceLeases = {regular, bold, code},
        .uiRegular = uiFontRegular,
        .uiBold = uiFontBold_,
        .code = codeFont_,
    });
  }
  io.FontDefault = window_.editorFonts().uiRegular;
}

EditorShell::WindowClaim::WindowClaim(gui::EditorWindow& host) : window(host) {
  window.attachShell();
}

EditorShell::WindowClaim::~WindowClaim() {
  window.detachShell();
}

EditorShell::EditorShell(gui::EditorWindow& window, EditorShellOptions options)
    : window_(window),
      windowClaim_(window),
      options_(std::move(options)),
      app_(),
      selectTool_(),
      penTool_(),
      textEditor_(),
      textures_(UiGeodeDevice(window)),
      thumbnailTextures_(UiGeodeDevice(window)),
      sampleThumbnailTextures_(UiGeodeDevice(window)),
      fontPreviewTextures_(UiGeodeDevice(window)),
      toolbarIconTextures_(UiGeodeDevice(window)),
      gradientRampTextures_(UiGeodeDevice(window)),
      layerThumbnailRenderer_(CreateSerialRenderer(UiGeodeDevice(window))),
      fontCatalog_(),
#ifdef __EMSCRIPTEN__
      taskScheduler_(wasm::EditorWasmTaskSchedulerOptions()),
#endif
#if defined(DONNER_EDITOR_WHOLE_APP_WORKER) && defined(__EMSCRIPTEN__)
      // INVARIANT: Dispatch browser GPU resource operations to the canvas owner. Retained tiles
      // stay resident on its device while renderer state stays on the worker.
      renderCoordinator_(nullptr, &taskScheduler_),
#elif defined(DONNER_EDITOR_WHOLE_APP_WORKER)
      renderCoordinator_(nullptr),
#elif defined(__EMSCRIPTEN__)
      renderCoordinator_(window.geodeDevice(), &taskScheduler_),
#else
      renderCoordinator_(window.geodeDevice()),
#endif
      rotateCursorSet_(),
      documentSyncController_(InitialDocumentSyncSource(options_)),
      interactionController_(),
      inputBridge_(window_, kWheelZoomStep),
      compositorDebugPanel_(UiGeodeDevice(window),
                            {.allowFileSystemActions = options_.allowFileSystemActions,
                             .fixedOutputPath = options_.diagnosticTelemetryOutputPath}),
      dialogPresenter_(options_.editorNoticeText, options_.editorBuildInfo),
      browserDialogs_([this] { window_.wakeEventLoop(); }) {
#ifdef __EMSCRIPTEN__
  const bool workerStartedBeforeUiSetup =
      renderCoordinator_.renderWorker().workerStartedForTesting();
#endif
#ifdef DONNER_EDITOR_WGPU
  window_.clearLastFullyPresentedDocumentFrame();
#endif
  configureClipboardCapability();
  layersPanel_.setToolSessionHooks({.isLive = [this] { return toolSessionOwnsKeyboard(); },
                                    .end = [this] { endLiveToolSession(); }});
  documentPresenter_ =
      std::make_unique<DocumentPresenter>([this](std::shared_ptr<const FramePresentation> frame) {
        installFramePresentation(std::move(frame));
      });
  renderCoordinator_.renderWorker().setCompositorDiagnosticsEnabled(false);
#ifdef __EMSCRIPTEN__
  gBrowserOverlayStateRequest.store(0, std::memory_order_release);
  gBrowserOverlayControlEnabled.store(BrowserOverlayControlEnabledForTesting(),
                                      std::memory_order_release);
  // INVARIANT: The call above caches the test control before the first frame. Its synchronous page
  // query can deadlock against a canvas snapshot waiting on the owner thread.
  renderCoordinator_.renderWorker().setSampleThumbnailRendererCreationPlanForTesting(
      SampleThumbnailRendererCreationRequestForTesting(),
      std::chrono::milliseconds(SampleThumbnailRendererCreationDelayMsForTesting()));
#endif
  installCatalogFonts();
  initializeFontPreviewCache();
  std::optional<std::string> initialSource = options_.initialSource;
  if (!initialSource.has_value() && !options_.svgPath.empty()) {
    initialSource = LoadFile(options_.svgPath);
  }
  if (!initialSource.has_value()) {
    return;
  }

  textEditor_.setSvgLanguageDefinition();
  textEditor_.setText(*initialSource);
  textEditor_.resetTextChanged();
  textEditor_.setActiveAutocomplete(true);
  shapeClipboard_ = std::make_unique<ImGuiClipboard>();
  configureSourceAutocomplete();
  configureEditorFonts();
  if (!app_.loadFromString(*initialSource)) {
    // INVARIANT: Keep the shell available after a load failure so the source pane can repair the
    // file.
  }
  assignInitialFilePathIfAllowed();
  // INVARIANT: Compare the canonicalized TextBuffer contents. Raw file line endings otherwise
  // make a newly opened file appear edited.
  app_.setCleanSourceText(textEditor_.getText());
  renderCoordinator_.refreshSelectionBoundsCache(app_);
  if (app_.hasDocument()) {
    svg::SVGDocument& document = app_.document().document();
    documentViewBoxCacheDocument_ = document.handle();
    documentViewBoxCache_ = ResolveDocumentViewBox(document);
  }
  textures_.initialize();
  initializePresentationRenderers();
  PrewarmEditorIcons();
#if defined(DONNER_EDITOR_WGPU) && !defined(__EMSCRIPTEN__)
  if (options_.prepareFilterPrograms) {
    (void)UiGeodeDevice(window_)->filterEngine();
  }
  // Native OS cursor objects require CPU pixels. Keep the standard platform cursor through the
  // first completed document presentation, then perform the one explicit cursor-atlas readback.
  nativeCursorInitializationPending_ = window_.rawHandle() != nullptr;
#else
  // INVARIANT: Rasterize UI cursors on the framebuffer device. The worker owns the primary device.
  if (!rotateCursorSet_.initialize(window_.rawHandle(), UiGeodeDevice(window_))) {
    std::fprintf(stderr, "[editor] custom rotate cursor unavailable; using fallback cursor\n");
  }
#endif

  // INVARIANT: The sleeping host relies on a worker-result wake. The externally owned window
  // outlives this shell and its callback is detached and joined before shell members tear down.
  gui::EditorWindow* const wakeWindow = &window_;
  renderCoordinator_.renderWorker().setWakeCallback([wakeWindow]() {
    wakeWindow->wakeEventLoop();
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
    whole_app_worker::RequestFrame();
#endif
  });
  ConfigureNativeGpuIdleMaintenance(renderCoordinator_.renderWorker(), window_.geodeDevice(),
                                    options_.prepareFilterPrograms);
#ifndef __EMSCRIPTEN__
  if (options_.reproOutputPath.has_value()) {
    repro::ReproRecorderOptions recorderOptions;
    recorderOptions.outputPath = *options_.reproOutputPath;
    recorderOptions.svgPath = options_.svgPath;
    recorderOptions.svgSource = *initialSource;
    const auto winSize = window_.windowSize();
    recorderOptions.windowWidth = winSize.x;
    recorderOptions.windowHeight = winSize.y;
    recorderOptions.displayScale = window_.displayScale();
    reproRecorder_ = std::make_unique<repro::ReproRecorder>(std::move(recorderOptions));
    std::fprintf(stderr, "[repro] recording UI inputs to %s\n", options_.reproOutputPath->c_str());
  }
#endif

  showSamplePicker_ = options_.showWelcome;
  welcomePlaceholderActive_ = options_.showWelcome;
  valid_ = true;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  nativeMenu_ = std::make_unique<NativeMenuMac>();
  if (!nativeMenu_->install()) {
    nativeMenu_.reset();
  }
#endif
  // INVARIANT: Finish browser owner setup before starting the worker, whose device requests
  // require that owner to make progress.
#ifdef __EMSCRIPTEN__
  const bool workerStartedBeforeExplicitStart =
      renderCoordinator_.renderWorker().workerStartedForTesting();
#endif
  renderCoordinator_.renderWorker().start();
#ifdef __EMSCRIPTEN__
  // clang-format off: this startup receipt records actual constructor and explicit-start state.
  MAIN_THREAD_ASYNC_EM_ASM({
    window['__donnerRenderWorkerStartup'] = ({
      'beforeUiSetup': Boolean($0),
      'beforeExplicitStart': Boolean($1),
      'afterExplicitStart': Boolean($2),
    });
  }, workerStartedBeforeUiSetup, workerStartedBeforeExplicitStart,
     renderCoordinator_.renderWorker().workerStartedForTesting());
  const struct mallinfo heapAtStartup = mallinfo();
  const auto nonNegativeBytes = [](int value) -> double {
    return value > 0 ? static_cast<double>(static_cast<std::size_t>(value)) : 0.0;
  };
  MAIN_THREAD_ASYNC_EM_ASM({
    window['__donnerTaskSchedulerStartup'] = ({
      'requestedWorkers': $0,
      'workerCount': $1,
      'mallocLiveBytes': $2,
      'mallocArenaBytes': $3,
    });
  }, static_cast<int>(wasm::kEditorWasmSchedulerWorkers),
     static_cast<int>(taskScheduler_.workerCount()),
     nonNegativeBytes(heapAtStartup.uordblks),
     nonNegativeBytes(heapAtStartup.arena) + nonNegativeBytes(heapAtStartup.hblkhd));
  // clang-format on
#endif
  // INVARIANT: Foreground renders take priority and background jobs share one worker lane.
  queueBackgroundFontPreviews();
}

std::optional<float> EditorShell::nextViewportRenderWakeSeconds() {
  const auto captureWake = renderCoordinator_.nextPixelCaptureCanvasCommitWakeSeconds();
  std::optional<float> settleWake;
  if (app_.hasDocument() && viewportInitialized_ &&
      (!showSamplePicker_ || samplePresentationPending_)) {
    settleWake = renderCoordinator_.nextViewportSettleWakeSeconds();
  }
  if (!captureWake.has_value()) {
    return settleWake;
  }
  if (!settleWake.has_value()) {
    return captureWake;
  }
  return std::min(*captureWake, *settleWake);
}

namespace {

constexpr float kKeyRepeatWakePaddingSeconds = 0.001f;

bool IsPureModifierKey(ImGuiKey key) {
  return key >= ImGuiKey_LeftCtrl && key <= ImGuiKey_RightSuper;
}

std::optional<float> KeyRepeatWakeForDuration(float downDuration, float repeatDelay,
                                              float repeatRate) {
  if (downDuration < repeatDelay) {
    return (repeatDelay - downDuration) + kKeyRepeatWakePaddingSeconds;
  }
  if (!(repeatRate > 0.0f)) {
    return std::nullopt;
  }
  const float elapsedSinceDelay = downDuration - repeatDelay;
  const float remainder = std::fmod(elapsedSinceDelay, repeatRate);
  return (repeatRate - remainder) + kKeyRepeatWakePaddingSeconds;
}

}  // namespace

std::optional<float> EditorShell::nextKeyRepeatWakeSeconds() const {
  if (ImGui::GetCurrentContext() == nullptr) {
    return std::nullopt;
  }
  const ImGuiIO& io = ImGui::GetIO();
  if (!(io.KeyRepeatDelay > 0.0f)) {
    return std::nullopt;
  }
  std::optional<float> earliestWake;
  for (int rawKey = ImGuiKey_Tab; rawKey <= ImGuiKey_KeypadEqual; ++rawKey) {
    const auto key = static_cast<ImGuiKey>(rawKey);
    if (IsPureModifierKey(key)) {
      continue;
    }
    const ImGuiKeyData& keyData = io.KeysData[rawKey - ImGuiKey_KeysData_OFFSET];
    if (!keyData.Down || keyData.DownDuration < 0.0f) {
      continue;
    }
    if (const std::optional<float> wake =
            KeyRepeatWakeForDuration(keyData.DownDuration, io.KeyRepeatDelay, io.KeyRepeatRate)) {
      earliestWake = earliestWake.has_value() ? std::min(*earliestWake, *wake) : *wake;
    }
  }
  return earliestWake;
}

std::optional<float> EditorShell::nextIdleWakeSeconds() {
  std::optional<float> result;
  const auto includeWake = [&result](std::optional<float> wakeSeconds) {
    if (!wakeSeconds.has_value()) {
      return;
    }

    const float clampedWakeSeconds = std::max(0.0f, *wakeSeconds);
    result = result.has_value() ? std::min(*result, clampedWakeSeconds) : clampedWakeSeconds;
  };

  // INVARIANT: Bounded retry for picker work with no other wake.
  if (sampleThumbnailRetryPending_) {
    constexpr float kSampleThumbnailRetryWakeSeconds = 0.05f;
    includeWake(kSampleThumbnailRetryWakeSeconds);
  }
  if (pendingNativeSavePath_.has_value()) {
    // INVARIANT: Bound missed-wake recovery without polling full frames while a save waits.
    includeWake(0.25f);
  }
  if (hasPendingMutationIdleWake()) {
    includeWake(0.0f);
  }
  includeWake(nextSessionRecordingWake());
  includeWake(nextPasteErrorWake());
  includeWake(nextSessionCountdownWake());
  includeWake(selectionFlyoutWakeSeconds_);
  includeWake(nextAnimationPreviewWakeSeconds());
  includeWake(documentSyncController_.nextTextSyncWakeSeconds());
  includeWake(nextViewportRenderWakeSeconds());
  includeWake(renderCoordinator_.nextNothingToPresentRetryWakeSeconds());
  includeWake(textEditor_.nextFlashWakeSeconds());
  includeWake(textEditor_.nextRopeAnimationWakeSeconds());
  const bool sourcePaneTargetVisible = !adaptiveUiLayout_.compactTouch() && sourcePaneVisible_;
  if (sourcePaneRevealProgress_ != (sourcePaneTargetVisible ? 1.0f : 0.0f)) {
    includeWake(1.0f / 60.0f);
  }
  // INVARIANT: Blink wakes update local chrome only. A content render would put typing and
  // selection behind unnecessary worker activity.
  if (activeTool_ == ToolId::Text) {
    includeWake(textTool_.nextCaretBlinkWakeSeconds());
    includeWake(textTool_.nextPointFrameFadeWakeSeconds());
  }
  includeWake(nextKeyRepeatWakeSeconds());
  return result;
}

EditorShell::~EditorShell() {
  if (sessionRecordingStart_) {
    ImGui::GetStyle().AntiAliasedLinesUseTex = sessionSavedTexturedLines_;
  }
#if defined(DONNER_EDITOR_WGPU) && !defined(__EMSCRIPTEN__)
  if (const std::shared_ptr<geode::GeodeDevice> context = window_.geodeDevice()) {
    context->setIdleWakeCallback({});
  }
#endif
#ifdef __EMSCRIPTEN__
  gBrowserOverlayControlEnabled.store(false, std::memory_order_release);
  gBrowserOverlayStateRequest.store(0, std::memory_order_release);
#endif
  if (catalogFontWakeTarget_) {
    std::lock_guard lock(catalogFontWakeTarget_->mutex);
    catalogFontWakeTarget_->window = nullptr;
  }
  if (const auto store = fontCatalog_.encodedStore()) {
    store->setWakeCallback({});
  }
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
  whole_app_worker::UninstallCatalogFonts(catalogFontSession_);
#endif
#ifdef DONNER_EDITOR_WGPU
  if (directOverlayRenderer_ != nullptr) {
    ResetEmbeddedSvgIconRenderer(*directOverlayRenderer_);
  }
#endif
  // INVARIANT: Join the worker while its borrowed window and FontCatalog are still alive.
  renderCoordinator_.renderWorker().shutdown();
  if (svg::FontManager::DefaultFontProvider() == &fontCatalog_) {
    svg::FontManager::SetDefaultFontProvider(nullptr);
  }
#ifdef DONNER_EDITOR_WGPU
  window_.setWgpuDirectRenderCallback({});
#endif
#ifndef __EMSCRIPTEN__
  if (reproRecorder_) {
    if (!reproRecorder_->flush()) {
      std::fprintf(stderr, "[repro] flush failed - recording lost\n");
    }
  }
#endif
}

void EditorShell::configureClipboardCapability() {
  if (!options_.allowHostClipboardAccess) {
    gIsolatedReplayClipboard.clear();
    ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
    platformIo.Platform_GetClipboardTextFn = GetIsolatedReplayClipboard;
    platformIo.Platform_SetClipboardTextFn = SetIsolatedReplayClipboard;
  }
}

void EditorShell::assignInitialFilePathIfAllowed() {
  if (!options_.allowFileSystemActions) {
    return;
  }
  if (options_.initialPath.has_value()) {
    app_.setCurrentFilePath(*options_.initialPath);
  } else if (!options_.svgPath.empty()) {
    app_.setCurrentFilePath(options_.svgPath);
  }
}

#ifndef __EMSCRIPTEN__
void EditorShell::overrideViewportForReplay(const ViewportState& viewport) {
  pendingViewportReplayOverride_ = viewport;
}

void EditorShell::queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput input) {
  pendingDocumentSpaceReplayInput_ = std::move(input);
}

void EditorShell::queueScrollEventForReplayForTesting(RenderPaneScrollEvent event) {
  inputBridge_.events().push_back(event);
}

repro::ReplaySemanticActionCost EditorShell::estimateReplayActionCostForTesting(
    const repro::ReproAction& action) const {
  const std::size_t documentSourceBytes =
      app_.hasDocument() ? app_.document().document().source().size() : 0;
  return repro::EstimateReplaySemanticActionCost(action, documentSourceBytes,
                                                 app_.selectedElements().size());
}

repro::ReplayInputFrameCost EditorShell::estimateReplayInputCostForTesting(
    const repro::ReproFrame& frame, std::size_t heldRepeatSourceRewriteUnits) const {
  const std::size_t documentSourceBytes =
      app_.hasDocument() ? app_.document().document().source().size() : 0;
  const std::size_t selectedElementCount = app_.selectedElements().size();
  const std::size_t potentialDocumentElementCount =
      app_.hasDocument() ? app_.document().document().elementCount() : 0;
  return repro::EstimateReplayInputFrameCost(frame, documentSourceBytes, selectedElementCount,
                                             potentialDocumentElementCount,
                                             heldRepeatSourceRewriteUnits);
}

void EditorShell::applyReplayActionForTesting(const repro::ReproAction& action) {
  switch (action.kind) {
    case repro::ReproAction::Kind::SetActiveTool:
      if (const std::optional<ToolId> tool = ToolIdForReplayName(action.tool)) {
        activateTool(*tool);
      }
      break;
    case repro::ReproAction::Kind::SetStyleProperty:
      if (action.propertyName == "fill") {
        app_.setActiveFill(action.propertyValue);
      } else if (action.propertyName == "stroke") {
        app_.setActiveStroke(action.propertyValue);
      } else if (action.propertyName == "stroke-width") {
        (void)app_.setActiveStrokeWidthFromText(action.propertyValue);
      }
      if (app_.setStylePropertyOnSelection(action.propertyName, action.propertyValue)) {
        flushQueuedMutationAndRefreshOverlay();
      } else {
        window_.wakeEventLoop();
      }
      break;
    case repro::ReproAction::Kind::CommitPenPath:
      if (penTool_.commitOpenPath(app_)) {
        flushQueuedMutationAndRefreshOverlay();
      }
      break;
  }
}
#endif

std::optional<std::string> EditorShell::selectedElementLabelForReadback() const {
  const std::optional<svg::SVGElement>& selected = app_.selectedElement();
  if (!selected.has_value()) {
    return std::nullopt;
  }

  return ElementContextMenuLabel(*selected);
}

std::optional<std::string> EditorShell::documentSourceForReadback() const {
  if (!app_.hasDocument() || !app_.document().document().hasSourceStore()) {
    return std::nullopt;
  }
  return std::string(app_.document().document().source());
}

LayerInspectorStatusReadback EditorShell::layerInspectorStatusForReadback() const {
  const auto& viewport = interactionController_.viewport();
  const Vector2i viewportDesiredCanvas = viewport.desiredCanvasSize();
  const bool workerBusy = renderCoordinator_.renderWorker().isBusy();
  const Vector2i documentCanvas = (!workerBusy && app_.hasDocument())
                                      ? app_.document().document().canvasSize()
                                      : renderCoordinator_.renderWorker().lastDocumentCanvasSize();
  const Vector2i compositorCanvas = renderCoordinator_.renderWorker().compositorState().canvasSize;
  const CanvasFreshness freshness =
      ClassifyCanvasFreshness(viewportDesiredCanvas, documentCanvas, compositorCanvas);
  FrameCostBreakdown frameCost = latestFrameCostForReadback_;
  const AsyncSVGDocument::FlushResult& lastFlush = app_.document().lastFlushResult();
  LayerInspectorStatusReadback readback{
      .canvasFreshness = freshness,
      .statusSuffix = std::string(CanvasFreshnessStatusSuffix(freshness)),
      .viewportDesiredCanvas = viewportDesiredCanvas,
      .documentCanvas = documentCanvas,
      .compositorCanvas = compositorCanvas,
      .metadataOnlyMissCount = textures_.metadataOnlyMissCount(),
      .duplicateLiveTextureCount = textures_.duplicateLiveTextureCount(),
      .documentFrameVersion = app_.document().currentFrameVersion(),
      .displayedDocVersion = renderCoordinator_.displayedDocVersionForDiagnostics(),
      .frameRepairFailure = renderCoordinator_.frameRepairFailureForDiagnostics(),
      .immediateOverlayDocumentVersion =
          renderCoordinator_.immediateOverlayDocumentVersionForDiagnostics(),
      .selectedCompositedEntity =
          renderCoordinator_.selectedCompositedEntityForDiagnostics(const_cast<EditorApp&>(app_)),
      .lastFlushAppliedCommands = lastFlush.appliedCommands,
      .lastFlushReplacedDocument = lastFlush.replacedDocument,
      .lastFlushRemovedElements = lastFlush.removedElements,
      .lastFlushCacheInvalidatedElements = lastFlush.cacheInvalidatedElements,
      .requestRenderAtEndOfFrame = requestRenderAtEndOfFrame_,
      .pendingSelectedLayerRasterizationEntity =
          renderCoordinator_.pendingSelectedLayerRasterizationEntityForDiagnostics(),
      .pendingSelectedLayerRasterizationVersion =
          renderCoordinator_.pendingSelectedLayerRasterizationVersionForDiagnostics(),
      .presentationResources = textures_.presentationResourceStats(),
      .presentationCoverage = textures_.coverageDiagnostics(),
      .overviewTileCount = textures_.overviewTiles().size(),
      .renderPaneScrollY = renderPaneScrollYForDiagnostics_,
      .renderPaneScrollMaxY = renderPaneScrollMaxYForDiagnostics_,
      .frameCost = frameCost,
  };
  const std::optional<SelectTool::ActiveDragPreview> liveActiveDragPreview =
      selectTool_.activeDragPreview();
  const std::optional<SelectTool::ActiveDragPreview> activeDragPreview =
      renderCoordinator_.compositedPresentation().activePreviewForPresentation(
          liveActiveDragPreview);
  const std::optional<SelectTool::ActiveDragPreview> displayedDragPreview =
      renderCoordinator_.compositedPresentation().presentationPreview(activeDragPreview);
  const auto frame = renderCoordinator_.framePresentation();
  if (frame != nullptr) {
    readback.presentationFrameId = frame->frameId();
    readback.presentationIdentity = frame->identity();
    readback.presentationFollowsPointer = frame->followsPointer();
    readback.presentedPoses = frame->poses();
  }
  if (const std::optional<svg::SVGElement>& selected = app_.selectedElement();
      selected.has_value()) {
    selected->withReadAccess([&readback, &selected](svg::DocumentReadAccess&, EntityHandle) {
      if (const std::optional<RcString> style = selected->getAttribute("style");
          style.has_value()) {
        readback.selectedStyleAttribute = std::string(std::string_view(*style));
      }
      if (const svg::PropertyRegistry* specifiedStyle = selected->specifiedStyle()) {
        if (const std::optional<svg::PaintServer> fill = specifiedStyle->fill.get();
            fill.has_value()) {
          readback.selectedLocalStyleFill = PaintServerForDiagnostics(*fill);
        }
      }
      if (const svg::PropertyRegistry* computedStyle = selected->computedStyleIfPresent()) {
        if (const std::optional<svg::PaintServer> fill = computedStyle->fill.get();
            fill.has_value()) {
          readback.selectedComputedFill = PaintServerForDiagnostics(*fill);
        }
      }
      if (const std::optional<svg::PaintServer> resolvedFill = selected->resolvedFillPaint();
          resolvedFill.has_value()) {
        readback.selectedRenderingInstanceFill = PaintServerForDiagnostics(*resolvedFill);
      }
      if (const std::optional<RcString> pathData = selected->getAttribute("d");
          pathData.has_value()) {
        readback.selectedPathDataAttribute = std::string(std::string_view(*pathData));
      }
      if (selected->type() == svg::ElementType::Text) {
        // INVARIANT: Read the direct text and per-line tspans together under the same document
        // guard.
        std::string textContent(selected->cast<svg::SVGTextElement>().textContent());
        for (std::optional<svg::SVGElement> child = selected->firstChild(); child.has_value();
             child = child->nextSibling()) {
          if (child->type() == svg::ElementType::TSpan) {
            textContent += std::string(child->cast<svg::SVGTSpanElement>().textContent());
          }
        }
        readback.selectedTextContent = textContent;
      }
    });
  }
  readback.activeDragPreview = activeDragPreview;
  readback.selectionDragging = selectTool_.isDragging();
  readback.displayedDragPreview = displayedDragPreview;
  const std::vector<GlTextureCache::TileView> noTiles;
  const auto& tiles = frame != nullptr ? frame->tiles() : noTiles;
  readback.tiles.reserve(tiles.size());
  for (const GlTextureCache::TileView& tile : tiles) {
    readback.tiles.push_back(LayerInspectorStatusReadback::Tile{
        .layerEntity = tile.layerEntity,
        .id = tile.id,
        .kind = tile.kind,
        .generation = tile.generation,
        .bitmapDimsPx = tile.bitmapDimsPx,
        .rasterCanvasSize = tile.rasterCanvasSize,
        .canvasOffsetDoc = tile.canvasOffsetDoc,
        .bitmapDimsDoc = tile.bitmapDimsDoc,
        .dragTranslationDoc = tile.dragTranslationDoc,
        .presentedDragTranslationDoc = tile.documentFromCachedDocument.translation(),
        .documentFromCachedDocument = tile.documentFromCachedDocument,
        .presentedDocumentFromCachedDocument = tile.documentFromCachedDocument,
        .textureHandle = static_cast<std::uint64_t>(tile.texture),
        .textureSnapshot = tile.textureSnapshot,
        .metadataOnly = tile.metadataOnly,
        .isDragTarget = tile.isDragTarget,
    });
  }
  readback.rowThumbnails.reserve(layersPanel_.rows().size());
  for (const LayerTreeRow& row : layersPanel_.rows()) {
    Vector2i bitmapDims = Vector2i::Zero();
    if (const svg::RendererImage* thumbnail = layersPanel_.rowThumbnail(row.stableId);
        thumbnail != nullptr) {
      bitmapDims = thumbnail->dimensions();
    }
    readback.rowThumbnails.push_back(LayerInspectorStatusReadback::RowThumbnail{
        .displayName = row.displayName,
        .stableId = row.stableId,
        .bitmapDimsPx = bitmapDims,
    });
  }
  const LayersPanel::ThumbnailRefreshStats& thumbnailStats = layersPanel_.thumbnailRefreshStats();
  readback.thumbnailRefreshStats = LayerInspectorStatusReadback::ThumbnailRefreshStats{
      .documentFrameVersion = thumbnailStats.documentFrameVersion,
      .rowCount = thumbnailStats.rowCount,
      .renderedCount = thumbnailStats.renderedCount,
      .reusedCount = thumbnailStats.reusedCount,
      .skippedForCanvasInvalidationCount = thumbnailStats.skippedForCanvasInvalidationCount,
      .renderMs = thumbnailStats.renderMs,
  };
  return readback;
}

void EditorShell::refreshSelectionAfterPointerInput() {
  renderCoordinator_.refreshSelectionBoundsCache(app_);
  requestRenderAtEndOfFrame_ = true;
  renderCoordinator_.requestSelectionGeometryRefresh();
}

bool EditorShell::replayTextPointerIsActive() const {
  return activeTool_ == ToolId::Text &&
         (textTool_.isDraggingBox() || textTool_.isAdjustingFrame() || textTool_.isSelectingText());
}

#ifndef __EMSCRIPTEN__
void EditorShell::applyReplayHitSelection(const EditorShellDocumentReplayInput& input) {
  if (input.hitElementId.has_value() && !input.hitElementId->empty()) {
    const std::optional<svg::SVGElement>& selected = app_.selectedElement();
    const bool selectionMatchesHit =
        selected.has_value() && selected->id() == input.hitElementId->c_str();
    if (!selectionMatchesHit) {
      if (std::optional<svg::SVGElement> element =
              app_.document().document().querySelector("#" + *input.hitElementId)) {
        app_.setSelection(*element);
        app_.flushFrame();
        renderCoordinator_.refreshSelectionBoundsCache(app_);
      }
    }
  }
}

void EditorShell::applyReplayPointerPress(const EditorShellDocumentReplayInput& input) {
  lastPostedScreenPoint_.reset();
  if (Tool* tool = genericPointerTool()) {
    lastToolDragInput_.reset();
    settleDocumentBeforeDrawing();
    tool->onMouseDown(app_, input.documentPoint, input.modifiers);
    toolDragReplayDriven_ = tool->hasActiveDrag();
    flashRefusedInsertion(tool->hasActiveDrag());
    flushQueuedMutationAndRefreshOverlay();
  } else if (activeTool_ == ToolId::Pen) {
    settleDocumentBeforeDrawing();
    penTool_.onMouseDown(app_, input.documentPoint, input.modifiers);
    flashRefusedPenInsertion(input.modifiers);
    flushQueuedMutationAndRefreshOverlay();
  } else if (activeTool_ == ToolId::Text) {
    textTool_.onMouseDown(app_, input.documentPoint, input.modifiers);
    flushQueuedMutationAndRefreshOverlay();
  } else if (!tryBeginTextEditingFromSelectDoubleClick(input.documentPoint, input.modifiers)) {
    selectTool_.onMouseDown(app_, input.documentPoint, input.modifiers);
    refreshSelectionAfterPointerInput();
  }
}

void EditorShell::applyReplayPointerMove(const EditorShellDocumentReplayInput& input) {
  if (!input.leftMouseDown) {
    return;
  }
  if (Tool* tool = dragTool()) {
    dragGenericTool(*tool, input.documentPoint, input.modifiers);
  } else if (activeTool_ == ToolId::Pen && penTool_.isDraggingAnchor()) {
    movePenPointer(input.documentPoint, input.modifiers);
  } else if (replayTextPointerIsActive()) {
    moveReplayTextPointer(input);
  } else if (selectTool_.isDragging() || selectTool_.isMarqueeing()) {
    selectTool_.onMouseMove(app_, input.documentPoint, /*buttonHeld=*/true, input.modifiers);
    if (!renderCoordinator_.renderWorker().isBusy()) {
      app_.flushFrame();
    }
    refreshSelectionAfterPointerInput();
  }
}

void EditorShell::moveReplayTextPointer(const EditorShellDocumentReplayInput& input) {
  const bool rotatingFrame = textTool_.isRotatingFrame();
  const bool selectingText = textTool_.isSelectingText();
  textTool_.onMouseMove(app_, input.documentPoint, /*buttonHeld=*/true);
  if (rotatingFrame) {
    refreshAfterToolDrivenFlush();
  } else if (!selectingText) {
    // INVARIANT: Keep the box gesture in local preview until release so its frames need no DOM
    // access.
    window_.wakeEventLoop();
  }
}

void EditorShell::applyReplayPointerRelease(const EditorShellDocumentReplayInput& input) {
  if (Tool* tool = dragTool()) {
    releaseGenericTool(*tool, input.documentPoint, input.modifiers);
    return;
  }
  if (activeTool_ == ToolId::Text &&
      (textTool_.isDraggingBox() || textTool_.isAdjustingFrame() || textTool_.isSelectingText())) {
    const bool selectingText = textTool_.isSelectingText();
    textTool_.onMouseUp(app_, input.documentPoint);
    if (!selectingText) {
      refreshAfterToolDrivenFlush();
    }
    return;
  }
  if (activeTool_ == ToolId::Pen) {
    if (renderCoordinator_.renderWorker().isBusy()) {
      penTool_.deferMouseUp(app_, input.documentPoint);
    } else {
      penTool_.onMouseUp(app_, input.documentPoint);
    }
    lastPostedScreenPoint_.reset();
    flushQueuedMutationAndRefreshOverlay();
    return;
  }

  releaseReplaySelectionPointer(input);
}

void EditorShell::releaseReplaySelectionPointer(const EditorShellDocumentReplayInput& input) {
  selectTool_.onMouseMove(app_, input.documentPoint, /*buttonHeld=*/true, input.modifiers);
  const auto previewBeforeRelease = selectTool_.activeDragPreview();
  const bool previewHadVisualChange = selectTool_.dragHasVisualChange();
  selectTool_.onMouseUp(app_, input.documentPoint);
  lastPostedScreenPoint_.reset();
  if (previewBeforeRelease.has_value() && previewHadVisualChange) {
    const std::uint64_t settleTargetVersion = PostReleaseSettleTargetVersion(
        app_.document().currentFrameVersion(), app_.document().hasPendingMutations());
    renderCoordinator_.compositedPresentation().beginSettling(previewBeforeRelease,
                                                              settleTargetVersion);
  }
  if (!renderCoordinator_.renderWorker().isBusy()) {
    app_.flushFrame();
  } else if (previewBeforeRelease.has_value() && previewHadVisualChange) {
    // INVARIANT: The idle-frame mutation sweep needs a wake when a busy worker defers release.
    window_.wakeEventLoop();
  }
  refreshSelectionAfterPointerInput();
}

void EditorShell::updateReplayToolPreview(const EditorShellDocumentReplayInput& input) {
  // INVARIANT: Replay input arrives after live-pointer hover processing and must override it.
  const Tool* tool = toolObject(activeTool_);
  if (tool == nullptr || input.leftMouseDown) {
    return;
  }
  if (std::optional<ToolPreview> preview = tool->preview(input.documentPoint, input.modifiers)) {
    renderCoordinator_.setPenHoverChrome(std::move(preview->path), preview->targetPoint);
  }
}

void EditorShell::updateReplayTextChrome() {
  if (textChromeMeasurementBlockedForReplay_) {
    return;
  }
  if (activeTool_ == ToolId::Text && textTool_.isDraggingBox()) {
    renderCoordinator_.setTextEditingChrome(std::nullopt);
    renderCoordinator_.setTextBoxDragPreview(
        TextBoxDragPreviewFromTool(textTool_.dragPreviewChrome()));
  } else if (activeTool_ == ToolId::Text && textTool_.isEditing()) {
    if (const auto textChrome = textTool_.editingChrome(app_); textChrome.has_value()) {
      renderCoordinator_.setTextEditingChrome(CapturedPresentation::TextEditing{
          .identity = textChrome->sourceIdentity,
          .canvasSize = textChrome->canvasSize,
          .subject = textChrome->subject,
          .caret = textTool_.caretBlinkVisible()
                       ? std::make_optional(SelectionChromeSnapshot::TextCaret{
                             textChrome->caretTopDoc, textChrome->caretBottomDoc})
                       : std::nullopt,
          .frame = textChrome->frameCornersDoc,
          .frameOpacity = textChrome->frameOpacity,
          .selection = textChrome->selectionQuadsDoc});
    }
    renderCoordinator_.setTextBoxDragPreview(std::nullopt);
  } else if (activeTool_ == ToolId::Text) {
    renderCoordinator_.setTextEditingChrome(std::nullopt);
    renderCoordinator_.setTextBoxDragPreview(std::nullopt);
  }
}

void EditorShell::applyPendingDocumentSpaceReplayInputForTesting() {
  if (!pendingDocumentSpaceReplayInput_.has_value()) {
    return;
  }
  EditorShellDocumentReplayInput input = std::move(*pendingDocumentSpaceReplayInput_);
  pendingDocumentSpaceReplayInput_.reset();
  if (!app_.hasDocument()) {
    return;
  }
  applyReplayHitSelection(input);
  if (input.leftMousePressed) {
    applyReplayPointerPress(input);
  } else {
    applyReplayPointerMove(input);
  }
  if (input.leftMouseReleased) {
    const bool endsToolRelease = activeTool_ == ToolId::Pen || dragTool() != nullptr ||
                                 (activeTool_ == ToolId::Text && replayTextPointerIsActive());
    applyReplayPointerRelease(input);
    if (endsToolRelease) {
      return;
    }
  }
  updateReplayToolPreview(input);
  updateReplayTextChrome();
}

#endif

void EditorShell::maybeLogResourceDiagnostics(const FrameCostBreakdown& frameCost) {
  if (!ResourceDiagnosticsEnabled()) {
    return;
  }

  ++resourceDiagnosticsFrame_;
  const PresentationResourceStats resources = textures_.presentationResourceStats();
  const bool firstFrame = resourceDiagnosticsFrame_ == 1;
  const bool periodic = resourceDiagnosticsFrame_ % 60 == 0;
  constexpr std::uint64_t kPeakLogStepBytes = 16u * 1024u * 1024u;
  const bool peakAdvanced =
      resources.peakTrackedBytes >= lastLoggedPresentationPeakBytes_ + kPeakLogStepBytes;
  if (!firstFrame && !periodic && !peakAdvanced) {
    return;
  }

  const std::uint64_t textureCreateDelta =
      resources.wgpuLifetimeTextureCreates - lastLoggedWgpuTextureCreates_;
  const std::uint64_t bufferCreateDelta =
      resources.wgpuLifetimeBufferCreates - lastLoggedWgpuBufferCreates_;
  lastLoggedWgpuTextureCreates_ = resources.wgpuLifetimeTextureCreates;
  lastLoggedWgpuBufferCreates_ = resources.wgpuLifetimeBufferCreates;
  lastLoggedPresentationPeakBytes_ =
      std::max(lastLoggedPresentationPeakBytes_, resources.peakTrackedBytes);
  std::cerr << "[DonnerResource] frame=" << resourceDiagnosticsFrame_
            << " tracked_mib=" << MegabytesRoundedUp(resources.totalTrackedBytes)
            << " peak_mib=" << MegabytesRoundedUp(resources.peakTrackedBytes)
            << " document_composite_mib=" << MegabytesRoundedUp(resources.documentCompositeBytes)
            << " active_tile_mib=" << MegabytesRoundedUp(resources.activeTileBytes)
            << " overview_tile_mib=" << MegabytesRoundedUp(resources.overviewTileBytes)
            << " retired_mib="
            << MegabytesRoundedUp(resources.pendingRetiredBytes + resources.agedRetiredBytes)
            << " active_tiles=" << resources.activeTileTextures
            << " overview_tiles=" << resources.overviewTileTextures << " retired_textures="
            << resources.pendingRetiredTextures + resources.agedRetiredTextures
            << " largest_allocation_px=" << resources.largestAllocationPx.x << "x"
            << resources.largestAllocationPx.y
            << " wgpu_texture_creates=" << resources.wgpuLifetimeTextureCreates
            << " wgpu_texture_creates_delta=" << textureCreateDelta
            << " wgpu_buffer_creates=" << resources.wgpuLifetimeBufferCreates
            << " wgpu_buffer_creates_delta=" << bufferCreateDelta
            << " overlay_upload_bytes=" << frameCost.overlay.payloadBytes
            << " tile_upload_bytes=" << frameCost.compositedUpload.payloadBytes << "\n";
}

void EditorShell::maybeLogFrameMissTelemetry(const FrameCostBreakdown& frameCost) {
  if (!FrameMissTelemetryEnabled()) {
    return;
  }

  const PresentationResourceStats resources = textures_.presentationResourceStats();
  const FrameMissTelemetryInput input{
      .frameIndex = frameTelemetryFrame_,
      .frameMs = interactionController_.frameHistory().latest(),
      .backendMs = interactionController_.frameHistory().latestBackend(),
      .frameCost = frameCost,
      .resources = FrameMissTelemetryFromPresentationResources(resources),
  };
  const std::string json = BuildFrameMissTelemetryJson(input);
  if (json.empty()) {
    return;
  }

  const char* targetValue = std::getenv("DONNER_EDITOR_FRAME_MISS_LOG");
  const std::string_view target =
      targetValue != nullptr ? std::string_view(targetValue) : std::string_view();
  if (targetValue != nullptr && !FrameMissTelemetryTargetIsStderr(target)) {
    std::ofstream output(std::string(target), std::ios::app);
    if (output.good()) {
      output << json;
      return;
    }

    if (!frameMissTelemetryWriteErrorLogged_) {
      std::cerr << "[DonnerFrameMiss] failed to open telemetry path: " << target << "\n";
      frameMissTelemetryWriteErrorLogged_ = true;
    }
  }

  std::cerr << "[DonnerFrameMiss] " << json;
}

#ifdef __EMSCRIPTEN__
void EditorShell::applyBrowserOverlayStateRequest() {
  if (!gBrowserOverlayControlEnabled.load(std::memory_order_acquire)) {
    gBrowserOverlayStateRequest.store(0, std::memory_order_release);
    return;
  }
  const int request = gBrowserOverlayStateRequest.exchange(0, std::memory_order_acq_rel);
  if (request == 0) {
    return;
  }

  const bool compositorTileOverlayBefore = compositorTileOverlay_;
  const bool geometryDebugOverlayBefore = geometryDebugOverlay_;
  switch (request) {
    case 1: compositorTileOverlay_ = false; break;
    case 2: compositorTileOverlay_ = true; break;
    case 3: geometryDebugOverlay_ = false; break;
    case 4: geometryDebugOverlay_ = true; break;
    default: return;
  }
  applyOverlayStateChanges(compositorTileOverlayBefore, geometryDebugOverlayBefore);
}
#endif

#ifdef __EMSCRIPTEN__
void EditorShell::publishEyedropperShortcutProbeIfEnabled(bool anyPopupOpen,
                                                          bool sourcePaneFocused) {
  if (!BrowserEyedropperControlEnabledForTesting()) {
    return;
  }
  const ImGuiIO& io = ImGui::GetIO();
  PublishEyedropperShortcutProbe(
      io.WantTextInput, anyPopupOpen, sourcePaneFocused, activeTool_ == ToolId::Text,
      textTool_.isEditing(), activeTool_ == ToolId::Eyedropper, ImGui::IsKeyDown(ImGuiKey_I),
      ImGui::IsKeyPressed(ImGuiKey_I, /*repeat=*/false), ImGui::IsKeyDown(ImGuiKey_Escape),
      ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false), canArmEyedropper(), io.AppFocusLost,
      ImGui::IsMouseClicked(ImGuiMouseButton_Left), ImGui::IsMouseDown(ImGuiMouseButton_Left));
}

void EditorShell::publishEyedropperTestStateIfEnabled() {
  if (!BrowserEyedropperControlEnabledForTesting() || renderCoordinator_.renderWorker().isBusy()) {
    return;
  }
  EyedropperSelectedTestFields selectedFields;
  if (app_.hasSelection()) {
    selectedFields = ReadEyedropperSelectedTestFields(app_.selectedElements().front());
  }
  const bool sourcePaneFocused =
      !adaptiveUiLayout_.compactTouch() && sourcePaneVisible_ && textEditor_.isFocused();
  PublishEyedropperTestState(
      app_.activePaintStyle().fill, app_.activePaintStyle().stroke, selectedFields.style,
      selectedFields.text, activePaintTarget_ == PaintTarget::Stroke, sourcePaneFocused,
      sourcePaneFocused && textEditor_.hasSelection(), app_.undoTimeline().entryCount(),
      textEditor_.textByteLength(), textEditor_.selectionByteLength(),
      textEditor_.sourceDiagnostics().size(),
      documentSyncController_.nextTextSyncWakeSeconds().has_value(),
      app_.hasDocument() ? static_cast<double>(app_.document().documentGeneration()) : 0.0,
      selectedFields.id);
}
#endif

void EditorShell::initializeDeferredNativeCursors() {
#if defined(DONNER_EDITOR_WGPU) && !defined(__EMSCRIPTEN__)
  if (!nativeCursorInitializationPending_) {
    return;
  }
  if (!window_.lastFullyPresentedDocumentFrame().has_value()) {
    return;
  }
  if (!nativeCursorFirstPresentationObserved_) {
    nativeCursorFirstPresentationObserved_ = true;
    window_.wakeEventLoop();
    return;
  }
  nativeCursorInitializationPending_ = false;
  if (!rotateCursorSet_.initialize(window_.rawHandle(), UiGeodeDevice(window_))) {
    std::fprintf(stderr, "[editor] custom rotate cursor unavailable; using fallback cursor\n");
  }
#endif
}

void EditorShell::publishEmbeddedIconFirstPresentationStats() {
#ifdef __EMSCRIPTEN__
  if (embeddedIconFirstPresentationStatsPublished_ ||
      !window_.lastFullyPresentedDocumentFrame().has_value() || directOverlayRenderer_ == nullptr) {
    return;
  }
  const svg::RendererReadbackStats readbacks = directOverlayRenderer_->peekReadbackStats();
  const EmbeddedSvgIconCacheStats cache = GetEmbeddedSvgIconCacheStats();
  PublishEmbeddedIconFirstPresentationStats(readbacks.count, static_cast<int>(cache.entries),
                                            static_cast<int>(cache.gpuAtlases),
                                            static_cast<double>(cache.gpuBytes));
  embeddedIconFirstPresentationStatsPublished_ = true;
#endif
}

void EditorShell::recordPresentationIdentity(const FramePresentation* frame) {
#ifdef DONNER_EDITOR_WGPU
  const PresentationInputIdentity inputIdentity =
      renderCoordinator_.inputIdentityForPresentedFrame(frame);
  window_.setPresentationFrameIdentity(
      frame != nullptr ? frame->frameId() : 0, frame != nullptr ? frame->identity().captureId : 0,
      frame != nullptr ? frame->identity().documentGeneration : 0,
      frame != nullptr ? frame->identity().version : 0, inputIdentity.pointerPosition.x,
      inputIdentity.pointerPosition.y, inputIdentity.mouseDown, selectTool_.isDragging(),
      renderCoordinator_.frameRepresentsCurrentIntent(),
      frame != nullptr ? frame->viewport().zoom : 0.0);
#ifdef __EMSCRIPTEN__
  if (BrowserTestControlForTesting() == BrowserTestControl::DrawnPositions) {
    window_.recordDrawnDragPosition(DrawnDragPositionDoc(frame));
  }
#endif
#endif
}

bool EditorShell::foregroundPresentationAcknowledged() const {
#ifdef DONNER_EDITOR_WGPU
  if (!foregroundPresentationObligation_.has_value()) {
    return true;
  }
  return window_.lastFullyPresentedDocumentFrame() == foregroundPresentationObligation_;
#else
  return true;
#endif
}

void EditorShell::requestForegroundPresentationWake() {
#ifdef DONNER_EDITOR_WGPU
  if (foregroundPresentationObligation_.has_value()) {
    window_.requestWakeAfterPresentedDocument(*foregroundPresentationObligation_);
  }
#endif
}

void EditorShell::noteSidebarPreviewDemand(bool foregroundAcknowledged, bool compactSheet,
                                           bool thumbnailDemand, bool refreshPending,
                                           bool rendererWakeArmed) {
  const bool rasterDemand = !compactSheet && (thumbnailDemand || refreshPending);
  if (!foregroundAcknowledged && rasterDemand) {
    requestForegroundPresentationWake();
  } else if (!compactSheet && refreshPending && !rendererWakeArmed) {
    window_.wakeEventLoop();
  }
}

void EditorShell::keepOwedSidebarRefreshScheduled(bool rendererBusy, bool interactionActive,
                                                  bool compactSheet) {
  if (showSamplePicker_ || interactionActive || !sidebarSnapshotRefreshPending_ ||
      auxiliaryPreviewWorkPaused()) {
    return;
  }
  // INVARIANT: Retain the refresh obligation while interaction or rendering is active. Release
  // and worker completion already wake the loop; waking here spins and can starve the browser GPU
  // owner.
  const bool rendererWakeArmed =
      rendererBusy && renderCoordinator_.renderWorker().isBusyWithIdleWake();
  noteSidebarPreviewDemand(foregroundPresentationAcknowledged(), compactSheet,
                           layersPanel_.hasThumbnailRenderDemand(), sidebarSnapshotRefreshPending_,
                           rendererWakeArmed);
}

void EditorShell::installFramePresentation(std::shared_ptr<const FramePresentation> frame) {
  immediateChromePlanProduced_ = frame != nullptr && frame->chromeEnabled();
#ifdef DONNER_EDITOR_WGPU
  if (frame != nullptr) {
    foregroundPresentationObligation_ = gui::EditorWindow::PresentedDocumentFrameIdentity{
        .documentGeneration = frame->identity().documentGeneration,
        .frameVersion = frame->identity().version,
        .captureId = frame->identity().captureId};
  }
  recordPresentationIdentity(frame.get());
  if (frame == nullptr || directCheckerboardRenderer_ == nullptr ||
      directDocumentRenderer_ == nullptr || directOverlayRenderer_ == nullptr) {
    window_.setWgpuUnderlayRenderCallback({});
    window_.setWgpuDirectRenderCallback({});
    return;
  }
  window_.setWgpuUnderlayRenderCallback(
      [this, frame](const gui::EditorWindowWgpuRenderTarget& target) {
        if (directCheckerboardRenderer_ == nullptr || directDocumentRenderer_ == nullptr) {
          return;
        }
        lastDirectPresentationCost_ = DrawDocumentPresentationToFramebuffer(
            *directCheckerboardRenderer_, *directDocumentRenderer_, target, *frame);
#ifdef __EMSCRIPTEN__
        PublishPendingUnderlayDrawStats(lastDirectPresentationCost_.checkerboardDrawCount,
                                        lastDirectPresentationCost_.overviewTileDrawCount,
                                        lastDirectPresentationCost_.activeTileDrawCount,
                                        lastDirectPresentationCost_.totalMs);
#endif
      });
  if (!frame->chromeEnabled()) {
    window_.setWgpuDirectRenderCallback({});
    return;
  }
  window_.setWgpuDirectRenderCallback(
      [this, frame](const gui::EditorWindowWgpuRenderTarget& target) {
        if (directOverlayRenderer_ != nullptr) {
          lastImmediateChromeDrawMs_ =
              DrawImmediateChromeToFramebuffer(*directOverlayRenderer_, target, *frame);
        }
      });
#endif
}

void EditorShell::renderRenderPanePresentation(
    const ImVec2& contentRegion, const ImVec2& paneOriginImGui, const Box2d& paneRect,
    const Box2d& toolPaletteRect, const SelectionTransformHandleIntent& hoverTransformIntent,
    bool rotateCursorLocked, bool penToolActive, bool textToolActive) {
  if ((!showSamplePicker_ || samplePresentationPending_) &&
      !renderCoordinator_.renderWorker().isBusyOrHasUnpolledResult() && app_.hasDocument() &&
      viewportInitialized_) {
    requestRenderAtEndOfFrame_ = true;
  }

  const ViewportState& presentedDocumentViewport = interactionController_.viewport();
  const auto activeGesturePreview = selectTool_.activeGesturePreview();
  if (!setActiveGestureCursor(activeGesturePreview) && rotateCursorLocked) {
    rotateCursorSet_.clearIfActive();
    SetImGuiOsCursorManagementEnabled(true);
  }
  updateToolLivePreviewTarget();
#ifndef DONNER_EDITOR_WGPU
  DocumentCompositeTextureView documentComposite;
  const FramePresentationAdmission admit = [this,
                                            &documentComposite](const FramePresentation& next) {
    if (documentPresentationCompositor_ == nullptr) {
      return false;
    }
    documentComposite = documentPresentationCompositor_->compose(next);
    return documentComposite.texture != 0 || !next.documentClipRect().has_value();
  };
#else
  const FramePresentationAdmission admit;
#endif
  const ImGuiIO& io = ImGui::GetIO();
  const PresentationInputIdentity inputIdentity{
      .pointerPosition = Vector2d(io.MousePos.x, io.MousePos.y),
      .mouseDown = io.MouseDown[0],
  };
  const auto frame = showSamplePicker_ ? nullptr
                                       : renderCoordinator_.buildFramePresentation(
                                             app_, selectTool_, presentedDocumentViewport, paneRect,
                                             selectionChromeDetailForActiveTool(),
                                             showStandardCanvasChrome(), admit, inputIdentity);
  const auto chipGesturePreview = frame != nullptr ? activeGesturePreview : std::nullopt;
#ifndef DONNER_EDITOR_WGPU
  if (documentPresentationCompositor_ != nullptr && frame != nullptr) {
    if (documentComposite.texture == 0) {
      documentComposite = documentPresentationCompositor_->compose(*frame);
    }
  } else if (documentPresentationCompositor_ != nullptr) {
    documentPresentationCompositor_->reset();
  }
  textures_.setDocumentCompositeBytes(documentPresentationCompositor_ != nullptr
                                          ? documentPresentationCompositor_->retainedBytes()
                                          : 0u);
#else
  const DocumentCompositeTextureView documentComposite;
  textures_.setDocumentCompositeBytes(0u);
#endif
  const bool accepted = documentPresenter_->present(frame);
#ifdef DONNER_EDITOR_WGPU
  const bool documentPresentedDirectly = accepted && frame != nullptr;
#else
  (void)accepted;
  const bool documentPresentedDirectly = false;
#endif
  interactionController_.frameHistory().setLatestMemorySample(
      MemorySampleFromPresentationResources(textures_.presentationResourceStats()));
  RenderPanePresenterState paneState{
      .viewport = interactionController_.viewport(),
      .frameHistory = interactionController_.frameHistory(),
      .presentation = frame,
      .contentRegion = Vector2d(contentRegion.x, contentRegion.y),
      .documentPresentedDirectly = documentPresentedDirectly,
      .documentComposite = documentComposite,
      .compositorTileOverlay = !contentOnlyCaptureThisFrame_ && compositorTileOverlay_,
      .perfOverlayMode = contentOnlyCaptureThisFrame_ ? PerfOverlayMode::Off : perfOverlayMode_,
  };
  renderPanePresenter_.render(paneState);
  const unsigned firstUiIndex = ImGui::GetWindowDrawList()->IdxBuffer.Size;
  if (!contentOnlyCaptureThisFrame_) {
    const auto focusChip = renderCanvasEditingFocus(frame.get());
    drawXrayOutlines(frame.get());
    renderDocumentLoadFailureNotice();
    renderSelectionSizeChip(hoverTransformIntent, chipGesturePreview, focusChip);
    renderReferenceHighlightChip();
    renderTextToolHint();
    ImGui::BeginDisabled(animationPreview_);
    renderToolPalette(paneOriginImGui, contentRegion);
    ImGui::EndDisabled();
    renderEditingScopeBreadcrumb();
    const FormatBarState formatBarState = computeFormatBarState();
    const std::optional<Box2d> formatBarRect = TextFormatBarScreenRect(
        paneOriginImGui, contentRegion, toolPaletteRect,
        previewAllowsEditing(adaptiveUiLayout_.showTextFormatBar && formatBarState.visible),
        TextFormatBarPresenter::BarHeight());
    if (formatBarRect.has_value()) {
      const FormatBarActions actions =
          textFormatBarPresenter_.render(formatBarState,
                                         ImVec2(static_cast<float>(formatBarRect->topLeft.x),
                                                static_cast<float>(formatBarRect->topLeft.y)),
                                         static_cast<float>(formatBarRect->width()));
      applyFormatBarActions(formatBarState, actions);
      visibleFontPreviewFamilies_.insert(actions.visibleFontFamilies.begin(),
                                         actions.visibleFontFamilies.end());
      requestFontPreviews(actions.requestFontPreviews);
    }
    renderCanvasZoomControl();
    if (adaptiveUiLayout_.showCanvasScrollbars) {
      renderCanvasScrollbars();
    }
    renderRenderPaneContextMenu();
    captureCanvasControls(firstUiIndex);
  }
}

void EditorShell::publishSampleThumbnailStats() const {
#ifdef __EMSCRIPTEN__
  const auto countVisible = [&](const std::vector<bool>& state) {
    return static_cast<std::size_t>(std::ranges::count_if(
        visibleSamplePreviewIndices_,
        [&](std::size_t index) { return index < state.size() && state[index]; }));
  };
  const std::size_t ready = countVisible(sampleThumbnailReady_);
  const std::size_t registrationPending = countVisible(sampleThumbnailRegistrationPending_);
  const std::size_t registrationFailed = countVisible(sampleThumbnailRegistrationFailed_);
  const std::uint64_t cardCounts = PackSampleThumbnailCardCounts(
      ready, visibleSamplePreviewIndices_.size(), registrationPending, registrationFailed);
  const SampleThumbnailRenderStats stats =
      renderCoordinator_.renderWorker().sampleThumbnailRenderStats();
  PublishSampleThumbnailStats(
      static_cast<int>(stats.requested), static_cast<int>(stats.started),
      static_cast<int>(stats.completed), static_cast<int>(stats.rendered),
      static_cast<double>(cardCounts), stats.pending ? 1 : 0, stats.active ? 1 : 0,
      stats.resultReady ? 1 : 0, static_cast<int>(stats.foregroundHandoffWaits),
      stats.firstAttemptCompleted ? 1 : 0,
      static_cast<int>(stats.offscreenRendererConstructionStarts),
      stats.offscreenRendererConstructionBlocked ? 1 : 0, sampleThumbnailLaneDrained(stats) ? 1 : 0,
      static_cast<int>(stats.readbackCount),
      static_cast<int>(pendingFontPreviews_.size() + waitingFontPreviews_.size()));
#endif
}

// INVARIANT: A transient idle worker does not prove the carousel is done. Font retries and
// newly visible cards can still create work even between completed attempts.
bool EditorShell::sampleThumbnailLaneDrained(const SampleThumbnailRenderStats& stats) const {
  if (!showSamplePicker_ || visibleSamplePreviewIndices_.empty() || sampleThumbnailInFlightIndex_ ||
      stats.pending || stats.active || stats.resultReady) {
    return false;
  }
  return std::ranges::all_of(visibleSamplePreviewIndices_, [this](std::size_t index) {
    return index < sampleThumbnailReady_.size() &&
           (sampleThumbnailReady_[index] || sampleThumbnailRegistrationFailed_[index]) &&
           finishedSamplePreviewIndices_.contains(index) && !waitingSamplePreviews_.contains(index);
  });
}

namespace {

void SetCanvasZoomShortcuts(MenuBarActions& actions, bool legacy, bool pressedZero,
                            bool pressedOne) {
  actions.zoomToFit = pressedZero && !legacy;
  actions.actualSize = legacy ? pressedZero : pressedOne;
}

bool PreviewPresentationCurrent(bool documentVersionCurrent, bool foregroundAcknowledged) {
  return documentVersionCurrent && foregroundAcknowledged;
}

}  // namespace

SelectionTransformHandleIntent EditorShell::updateRenderPaneToolCursor(
    bool rotateCursorLocked, bool toolEligible, bool showPanCursor, bool selectToolActive,
    bool penToolActive, bool textToolActive, double pointerHitTestPixelsPerDocUnit) {
  const auto screenToDocument = [this](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };

  SelectionTransformHandleIntent hoverTransformIntent;
  if (penToolActive && !rotateCursorLocked && toolEligible) {
    const MouseModifiers hoverModifiers = currentPointerModifiers(pointerHitTestPixelsPerDocUnit);
    const PenHoverIntent penIntent =
        penTool_.hoverIntentAt(app_, screenToDocument(ImGui::GetMousePos()), hoverModifiers);

    bool appliedPenCursor = false;
    if (penIntent == PenHoverIntent::DragAnchor) {
      appliedPenCursor = rotateCursorSet_.setPathModifyCursor();
    } else {
      appliedPenCursor = rotateCursorSet_.setPenCursor(PenCursorHintForIntent(penIntent));
    }

    if (appliedPenCursor) {
      SetImGuiOsCursorManagementEnabled(false);
    } else {
      rotateCursorSet_.clearIfActive();
      SetImGuiOsCursorManagementEnabled(true);
      ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
    }
  } else if (selectToolActive && !rotateCursorLocked && toolEligible &&
             !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
    hoverTransformIntent = cachedSelectionHandleIntentAt(screenToDocument(ImGui::GetMousePos()),
                                                         /*includeRotate=*/!ImGui::GetIO().KeyShift,
                                                         pointerHitTestPixelsPerDocUnit);
    if (hoverTransformIntent.kind != SelectionTransformHandleKind::None) {
      const bool appliedCustomHandleCursor =
          hoverTransformIntent.kind == SelectionTransformHandleKind::Rotate
              ? rotateCursorSet_.setRotateCursor(hoverTransformIntent.corner)
          : hoverTransformIntent.kind == SelectionTransformHandleKind::Resize
              ? rotateCursorSet_.setScaleCursor(hoverTransformIntent.corner)
              : false;
      if (appliedCustomHandleCursor) {
        SetImGuiOsCursorManagementEnabled(false);
      } else {
        rotateCursorSet_.clearIfActive();
        SetImGuiOsCursorManagementEnabled(true);
        ImGui::SetMouseCursor(CursorForTransformHandleIntent(hoverTransformIntent));
      }
    } else if (rotateCursorSet_.setCursor(
                   DescriptorForTool(activeTool_).defaultCursor.value_or(EditorCursor::Select))) {
      SetImGuiOsCursorManagementEnabled(false);
    } else {
      rotateCursorSet_.clearIfActive();
      SetImGuiOsCursorManagementEnabled(true);
    }
  } else if (textToolActive && !rotateCursorLocked && toolEligible) {
    SelectionTransformHandleIntent textFrameIntent;
    if (textTool_.isAdjustingFrame()) {
      textFrameIntent.kind = textTool_.isRotatingFrame() ? SelectionTransformHandleKind::Rotate
                                                         : SelectionTransformHandleKind::Resize;
      textFrameIntent.corner = textTool_.frameCorner();
    } else if (textTool_.isEditing() && !ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
               !renderCoordinator_.renderWorker().isBusy()) {
      textFrameIntent = textTool_.frameHandleIntentAt(screenToDocument(ImGui::GetMousePos()),
                                                      pointerHitTestPixelsPerDocUnit,
                                                      /*includeRotate=*/!ImGui::GetIO().KeyShift);
    }
    applyTextFrameCursor(textFrameIntent);
  } else if (!rotateCursorLocked && !toolEligible && !showPanCursor) {
    rotateCursorSet_.clearIfActive();
    SetImGuiOsCursorManagementEnabled(true);
  }
  return hoverTransformIntent;
}

void EditorShell::updateRenderPaneSelectionDrag(bool spaceHeld,
                                                double pointerHitTestPixelsPerDocUnit) {
  const auto screenToDocument = [this](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };
  MouseModifiers modifiers;
  modifiers.shift = ImGui::GetIO().KeyShift;
  modifiers.option = ImGui::GetIO().KeyAlt;
  modifiers.pixelsPerDocUnit = pointerHitTestPixelsPerDocUnit;
  if (selectTool_.isDragging() || selectTool_.isMarqueeing()) {
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left) && !spaceHeld) {
      const ImVec2 currentScreen = ImGui::GetMousePos();
      // INVARIANT: Update composited drag feedback on the UI thread and queue DOM edits while the
      // render worker owns the document. Waiting for the worker would stall the pointer feedback.
      if (ShouldPostDragMove<ImVec2>(currentScreen, lastPostedScreenPoint_,
                                     /*pendingFrameInFlight=*/false)) {
        selectTool_.onMouseMove(app_, screenToDocument(currentScreen), /*buttonHeld=*/true,
                                modifiers);
        lastPostedScreenPoint_ = currentScreen;
        flushInteractiveDragMutationAndRequestRender();
      }
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
      // INVARIANT: The release coordinate can be newer than the last drag frame. Record it before
      // freezing the settling pose and undo snapshot.
      selectTool_.onMouseMove(app_, screenToDocument(ImGui::GetMousePos()), !spaceHeld, modifiers);
      const auto previewBeforeRelease = selectTool_.activeDragPreview();
      const bool previewHadVisualChange = selectTool_.dragHasVisualChange();
      selectTool_.onMouseUp(app_, screenToDocument(ImGui::GetMousePos()));
      lastPostedScreenPoint_.reset();
      if (previewBeforeRelease.has_value()) {
        if (previewHadVisualChange) {
          const std::uint64_t settleTargetVersion = PostReleaseSettleTargetVersion(
              app_.document().currentFrameVersion(), app_.document().hasPendingMutations());
          renderCoordinator_.compositedPresentation().beginSettling(previewBeforeRelease,
                                                                    settleTargetVersion);
        }
        if (!renderCoordinator_.renderWorker().isBusy() &&
            (app_.flushFrame() || previewHadVisualChange)) {
          renderCoordinator_.compositedPresentation().beginSettling(
              previewBeforeRelease, app_.document().currentFrameVersion());
          renderCoordinator_.refreshSelectionBoundsCache(app_);
          renderCoordinator_.requestSelectionGeometryRefresh();
        } else if (previewHadVisualChange) {
          // INVARIANT: If a busy renderer defers a release flush, keep a wake pending so an idle
          // frame can present the released geometry without further input.
          window_.wakeEventLoop();
        }
      } else if (!renderCoordinator_.renderWorker().isBusy()) {
        renderCoordinator_.refreshSelectionBoundsCache(app_);
        renderCoordinator_.requestSelectionGeometryRefresh();
      }
    }
  }
}

void EditorShell::renderRenderPane(ImGuiWindowFlags paneFlags) {
  // INVARIANT: Use the docked window's content region for viewport geometry. The outer
  // DockSpace rectangle includes chrome and padding.
  ImGui::Begin(kRenderPaneWindowName, nullptr, paneFlags);

  renderPaneScrollYForDiagnostics_ = ImGui::GetScrollY();
  renderPaneScrollMaxYForDiagnostics_ = ImGui::GetScrollMaxY();
  const ImVec2 contentRegion = ImGui::GetContentRegionAvail();
  const ImVec2 paneOriginImGui = ImGui::GetCursorScreenPos();
  const std::optional<Box2d> documentViewBox =
      app_.hasDocument()
          ? ResolveDocumentViewBoxForFrame(app_.document().document(),
                                           renderCoordinator_.renderWorker().isBusy())
          : std::nullopt;
  interactionController_.updatePaneLayout(Vector2d(paneOriginImGui.x, paneOriginImGui.y),
                                          Vector2d(contentRegion.x, contentRegion.y),
                                          documentViewBox,
                                          /*preservePaneCenterDocumentPoint=*/true);
  interactionController_.updateDevicePixelRatio(window_.contentScale().x);
  cancelEyedropperForSessionChange();

#ifndef __EMSCRIPTEN__
  if (pendingViewportReplayOverride_.has_value()) {
    interactionController_.viewport() = *pendingViewportReplayOverride_;
    pendingViewportReplayOverride_.reset();
    viewportInitialized_ = true;
  }
#endif

  // INVARIANT: Latch fit only once the DockSpace geometry settles. Fitting against ImGui's
  // transient rectangle presents a frame at the wrong scale.
  const ImVec2 paneWindowOrigin = ImGui::GetWindowPos();
  const ImVec2 paneWindowSize = ImGui::GetWindowSize();
  const bool renderPaneSizeStable = RenderPaneViewportLatchReady(RenderPaneLatchInput{
      .paneWindow = LayoutRect{.x = paneWindowOrigin.x,
                               .y = paneWindowOrigin.y,
                               .width = paneWindowSize.x,
                               .height = paneWindowSize.y},
      .dockCentralNode = LayoutRect{.x = static_cast<float>(dockCentralNodeOrigin_.x),
                                    .y = static_cast<float>(dockCentralNodeOrigin_.y),
                                    .width = static_cast<float>(dockCentralNodeSize_.x),
                                    .height = static_cast<float>(dockCentralNodeSize_.y)},
      .dockHost = dockHostRect_,
      .previousDockHost = previousDockHostRect_,
      .paneContentWidth = contentRegion.x,
      .paneContentHeight = contentRegion.y,
      .previousPaneContentWidth = static_cast<float>(lastRenderPaneContentSize_.x),
      .previousPaneContentHeight = static_cast<float>(lastRenderPaneContentSize_.y),
      .sidebarColumnIncluded = !adaptiveUiLayout_.compactTouch(),
  });
  lastRenderPaneContentSize_ = Vector2d(contentRegion.x, contentRegion.y);
  applyInitialAndPendingViewport(renderPaneSizeStable);

  refreshReferenceHighlightSummaryIfNeeded();
  const std::string referenceChipLabel = ReferenceHighlightChipLabel(referenceHighlightSummary_);
  const bool hideReferenceChip = selectTool_.activeTransformBoundsPreview().has_value();
  const std::optional<Box2d> referenceChipRect =
      hideReferenceChip ? std::nullopt : referenceHighlightChipScreenRect(referenceChipLabel);
  const Box2d toolPaletteRect = toolPaletteScreenRect(paneOriginImGui, contentRegion);
  const std::optional<Box2d> textFormatBarRect =
      TextFormatBarScreenRect(paneOriginImGui, contentRegion, toolPaletteRect,
                              adaptiveUiLayout_.showTextFormatBar && formatBarShouldShow(),
                              TextFormatBarPresenter::BarHeight());
  const std::optional<Box2d> editingScopeBreadcrumbRect = EditingScopeBreadcrumbScreenRect(
      paneOriginImGui, toolPaletteRect, isolationTrail(), contentRegion.x);
  const Box2d canvasZoomControlRect = canvasZoomControlScreenRect();
  const std::optional<Box2d> compactPanelRect = compactPanelScreenRect();
  bool canvasChromeHovered = CanvasChromeCapturesInput(
      ImGui::GetMousePos(), referenceChipRect, toolPaletteRect, textFormatBarRect,
      editingScopeBreadcrumbRect, canvasZoomControlRect, compactPanelRect);
  canvasChromeHovered |= animationPreviewControlScreenRect().contains(
      Vector2d(ImGui::GetMousePos().x, ImGui::GetMousePos().y));

  const Box2d paneRect = Box2d::FromXYWH(interactionController_.viewport().paneOrigin.x,
                                         interactionController_.viewport().paneOrigin.y,
                                         interactionController_.viewport().paneSize.x,
                                         interactionController_.viewport().paneSize.y);
  ImGui::SetNextItemAllowOverlap();
  ImGui::InvisibleButton("##render_canvas", contentRegion,
                         ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
  const bool popupCapturingInput = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
  const ImVec2 mousePosition = ImGui::GetMousePos();
  // INVARIANT: Hit-test the current pane and overlays. The previous frame's hovered window
  // can still be the dismissed picker, which would swallow the first canvas click.
  const bool paneHovered = paneRect.contains(Vector2d(mousePosition.x, mousePosition.y));
  const bool canvasHovered =
      paneHovered && !canvasChromeHovered && !showSamplePicker_ && !popupCapturingInput;

  const bool spaceHeld = spacePansCanvas();
  const bool middleDown = ImGui::IsMouseDown(ImGuiMouseButton_Middle);
  // INVARIANT: Keep the gesture cursor after the pointer leaves the handle to prevent flicker.
  const auto activeGesturePreviewBeforeInput = selectTool_.activeGesturePreview();
  const bool rotateCursorLocked = setActiveGestureCursor(activeGesturePreviewBeforeInput);
  const bool panMoved = interactionController_.updatePanState(
      canvasHovered, spaceHeld, middleDown, ImGui::IsMouseDown(ImGuiMouseButton_Left),
      ImGui::GetMousePos());
  const bool showPanCursor =
      !rotateCursorLocked &&
      ShouldShowRenderPanePanCursor(canvasHovered, spaceHeld, interactionController_.panning());
  if (showPanCursor) {
    const PanCursorKind panCursorKind =
        interactionController_.panning() ? PanCursorKind::ClosedHand : PanCursorKind::OpenHand;
    if (rotateCursorSet_.setPanCursor(panCursorKind)) {
      SetImGuiOsCursorManagementEnabled(false);
    } else {
      SetImGuiOsCursorManagementEnabled(true);
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
  }

  const bool modalCapturingInput = showSamplePicker_ || canvasChromeHovered || popupCapturingInput;
  // INVARIANT: The canvas consumes wheel input inside its scroll rect. Forwarding it to ImGui
  // also scrolls editor chrome unless a popup or modal owns the input.
  inputBridge_.setCanvasScrollCaptureRect(modalCapturingInput ? std::nullopt
                                                              : std::make_optional(paneRect));
  const ScrollConsumptionResult scrollResult = interactionController_.consumeScrollEvents(
      inputBridge_.events(), paneRect, modalCapturingInput, kWheelZoomStep,
      kTrackpadPanPixelsPerScrollUnit);
  // INVARIANT: Request a worker epoch for both pans and zooms. A browser pan without one
  // never moves the presented pixels.
  if (scrollResult.zoomChanged || scrollResult.viewportChanged || panMoved) {
    requestRenderAtEndOfFrame_ = true;
  }

  const auto screenToDocument = [&](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };
  const double pointerHitTestPixelsPerDocUnit = pointerHitTestScale();

  if (ImGui::IsMouseClicked(ImGuiMouseButton_Right, /*repeat=*/false)) {
    handleRenderPaneRightClick(previewAllowsEditing(canvasHovered),
                               screenToDocument(ImGui::GetMousePos()));
  }

  const ImVec2 hoverMousePos = ImGui::GetMousePos();
  const bool overCanvasScrollbar = internal::CanvasScrollbarsCaptureInput(
      adaptiveUiLayout_.showCanvasScrollbars, interactionController_.viewport(),
      Vector2d(hoverMousePos.x, hoverMousePos.y));
  capturePreviewPointer(canvasHovered, spaceHeld, overCanvasScrollbar);
  const bool toolEligible = previewAllowsEditing(canvasHovered) &&
                            !interactionController_.panning() && !spaceHeld && !overCanvasScrollbar;
  const bool directSelection = activeTool_ == ToolId::DirectSelect;
  selectTool_.setDirectSelection(directSelection);
  const bool selectToolActive = isSelectionToolActive();
  const bool penToolActive = activeTool_ == ToolId::Pen;
  const bool textToolActive = activeTool_ == ToolId::Text;
  const bool eyedropperToolActive = activeTool_ == ToolId::Eyedropper;
  const SelectionTransformHandleIntent hoverTransformIntent =
      updateRenderPaneToolCursor(rotateCursorLocked, toolEligible, showPanCursor, selectToolActive,
                                 penToolActive, textToolActive, pointerHitTestPixelsPerDocUnit);
  applyToolHoverCursor(rotateCursorLocked, toolEligible, pointerHitTestPixelsPerDocUnit);
  setEyedropperCursorIfEligible(toolEligible);
  // INVARIANT: Consume the double-click before buffering it so committing an open path cannot
  // also place a stray anchor.
  const bool canvasPress = ordinaryCanvasPress(toolEligible, selectToolActive);
  if (eyedropperToolActive) {
    handleEyedropperCanvasClick(toolEligible, spaceHeld, overCanvasScrollbar);
  } else if (penToolActive && toolEligible && penTool_.isDrafting() &&
             ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
    penTool_.commitOpenPath(app_);
    flushQueuedMutationAndRefreshOverlay();
  } else if (canvasPress) {
    preserveSourceEditFocusCursor_ = false;
    MouseModifiers modifiers = currentPointerModifiers(pointerHitTestPixelsPerDocUnit);
    modifiers.doubleClick = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    interactionController_.bufferPendingClick(screenToDocument(ImGui::GetMousePos()), modifiers);
    pendingSelectClickStartSeconds_ = ImGui::GetTime();
  }

  handleCanvasPick(toolEligible, screenToDocument(hoverMousePos), pointerHitTestPixelsPerDocUnit);

  // INVARIANT: Refresh this cache after the worker releases the DOM. Requesting a raster here
  // would capture drag geometry before this frame's movement and put the overlay one step behind.
  if (pendingClickFollowupAfterIdle_ && !renderCoordinator_.renderWorker().isBusy()) {
    renderCoordinator_.refreshSelectionBoundsCache(app_);
    pendingClickFollowupAfterIdle_ = false;
  }

  updateRenderPaneSelectionDrag(spaceHeld, pointerHitTestPixelsPerDocUnit);

  if (!interactionController_.pendingClick().has_value()) {
    pendingSelectClickStartSeconds_.reset();
  }

  updateRenderPaneTextPointer(spaceHeld);

  updateRenderPanePenPointer(penToolActive, spaceHeld, pointerHitTestPixelsPerDocUnit);

  updateRenderPaneToolDrag(pointerHitTestPixelsPerDocUnit);

  updateRenderPaneTextChrome(textToolActive);

#ifndef __EMSCRIPTEN__
  applyPendingDocumentSpaceReplayInputForTesting();
#endif

  renderRenderPanePresentation(contentRegion, paneOriginImGui, paneRect, toolPaletteRect,
                               hoverTransformIntent, rotateCursorLocked, penToolActive,
                               textToolActive);
  drawMotionStageHandles();
  renderEyedropperLoupe(Vector2d(ImGui::GetMousePos().x, ImGui::GetMousePos().y), paneRect);
  ImGui::End();
}

void EditorShell::renderCanvasScrollbars() {
  if (!adaptiveUiLayout_.showCanvasScrollbars) {
    return;
  }
  const ViewportState& viewport = interactionController_.viewport();
  const CanvasScrollbars bars = ComputeCanvasScrollbars(viewport);
  if (!bars.horizontal.visible && !bars.vertical.visible) {
    return;
  }

  const float kRailThickness = static_cast<float>(kCanvasScrollbarRailPx);
  constexpr float kThumbPadding = 2.0f;
  const EditorTheme& theme = EditorTheme::Active();
  const float kThumbRounding = theme.radiusControl;
  const ImU32 kRailColor = WithAlpha(theme.surfaceSunken, 150);
  const ImU32 kThumbColor = WithAlpha(theme.surfaceHover, 200);
  const ImU32 kThumbActiveColor = WithAlpha(theme.surfaceActive, 230);
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  const Vector2d paneOrigin = viewport.paneOrigin;
  const Vector2d paneSize = viewport.paneSize;

  // INVARIANT: Scroll the document extent. Window scrolling would move the chrome instead.
  if (bars.horizontal.visible) {
    const float railTop = static_cast<float>(paneOrigin.y + paneSize.y) - kRailThickness;
    ImGui::SetCursorScreenPos(ImVec2(static_cast<float>(bars.horizontal.thumbStart), railTop));
    ImGui::InvisibleButton("##canvas_scroll_h",
                           ImVec2(static_cast<float>(bars.horizontal.thumbLength), kRailThickness));
    const bool active = ImGui::IsItemActive();
    if (active && ImGui::GetIO().MouseDelta.x != 0.0f) {
      interactionController_.viewport().panBy(Vector2d(
          -static_cast<double>(ImGui::GetIO().MouseDelta.x) * bars.horizontal.contentPerThumbPx,
          0.0));
      requestRenderAtEndOfFrame_ = true;
    }
    drawList->AddRectFilled(
        ImVec2(static_cast<float>(bars.horizontal.railStart), railTop),
        ImVec2(static_cast<float>(bars.horizontal.railStart + bars.horizontal.railLength),
               railTop + kRailThickness),
        kRailColor);
    drawList->AddRectFilled(
        ImVec2(static_cast<float>(bars.horizontal.thumbStart), railTop + kThumbPadding),
        ImVec2(static_cast<float>(bars.horizontal.thumbStart + bars.horizontal.thumbLength),
               railTop + kRailThickness - kThumbPadding),
        active ? kThumbActiveColor : kThumbColor, kThumbRounding);
  }
  if (bars.vertical.visible) {
    const float railLeft = static_cast<float>(paneOrigin.x + paneSize.x) - kRailThickness;
    ImGui::SetCursorScreenPos(ImVec2(railLeft, static_cast<float>(bars.vertical.thumbStart)));
    ImGui::InvisibleButton("##canvas_scroll_v",
                           ImVec2(kRailThickness, static_cast<float>(bars.vertical.thumbLength)));
    const bool active = ImGui::IsItemActive();
    if (active && ImGui::GetIO().MouseDelta.y != 0.0f) {
      interactionController_.viewport().panBy(Vector2d(
          0.0,
          -static_cast<double>(ImGui::GetIO().MouseDelta.y) * bars.vertical.contentPerThumbPx));
      requestRenderAtEndOfFrame_ = true;
    }
    drawList->AddRectFilled(
        ImVec2(railLeft, static_cast<float>(bars.vertical.railStart)),
        ImVec2(railLeft + kRailThickness,
               static_cast<float>(bars.vertical.railStart + bars.vertical.railLength)),
        kRailColor);
    drawList->AddRectFilled(
        ImVec2(railLeft + kThumbPadding, static_cast<float>(bars.vertical.thumbStart)),
        ImVec2(railLeft + kRailThickness - kThumbPadding,
               static_cast<float>(bars.vertical.thumbStart + bars.vertical.thumbLength)),
        active ? kThumbActiveColor : kThumbColor, kThumbRounding);
  }
}

void EditorShell::processPendingSampleLoad() {
  if (pendingSampleLoadId_.empty() && !pendingNewDocument_) {
    return;
  }
  if (!pendingSampleResourceReady()) {
    return;
  }

  const bool hasDocument = app_.hasDocument();
  std::optional<svg::DocumentWriteAccess> documentAccess =
      hasDocument ? app_.document().document().tryWriteAccess() : std::nullopt;
  const bool documentWriteAvailable = !hasDocument || documentAccess.has_value();
  if (!internal::PendingDocumentReplacementCanProcess(
          !pendingSampleLoadId_.empty() || pendingNewDocument_, documentWriteAvailable,
          app_.document().hasPendingMutations())) {
    return;
  }

  if (!pendingSampleLoadDiscardConfirmed_ && (app_.isDirty() || textEditor_.isTextChanged())) {
    pendingSampleLoadNeedsConfirmation_ = true;
    showSamplePicker_ = true;
    return;
  }

  if (pendingNewDocument_) {
    createPendingNewDocument();
    return;
  }
  applyPendingSampleDocument();
}

void EditorShell::renderSamplePicker(const ImVec2& paneOrigin, const ImVec2& contentRegion) {
  if (contentRegion.x <= 0.0f || contentRegion.y <= 0.0f) {
    return;
  }

  const EditorTheme& theme = EditorTheme::Active();
  ImGui::SetNextWindowPos(paneOrigin, ImGuiCond_Always);
  ImGui::SetNextWindowSize(contentRegion, ImGuiCond_Always);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(theme.surfaceCanvas));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 16.0f));
  constexpr ImGuiWindowFlags kWelcomeFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking;
  ImGui::Begin("##sample_picker_surface", nullptr, kWelcomeFlags);

  const float horizontalInset = contentRegion.x < kSamplePickerNarrowBreakpoint ? 0.0f : 32.0f;
  const float contentWidth = std::max(0.0f, std::min(920.0f, contentRegion.x - 32.0f));
  if (horizontalInset > 0.0f && contentWidth < contentRegion.x) {
    ImGui::SetCursorPosX(std::max(horizontalInset, (contentRegion.x - contentWidth) * 0.5f));
  }
  ImGui::SetCursorPosY(contentRegion.y < 560.0f ? 8.0f : 32.0f);
  ImGui::BeginChild("##sample_picker_content", ImVec2(contentWidth, 0.0f), ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings);
  // The presenter invokes this provider synchronously and never retains the borrowed shell.
  const SamplePickerThumbnailProvider thumbnailProvider =
      [this](const EditorSample&, std::size_t index) { return sampleThumbnailForCard(index); };
  const SamplePickerActions actions =
      samplePickerPresenter_.render(SamplePickerState{.visible = true,
                                                      .selectedSampleId = activeSampleId_,
                                                      .loading = !pendingSampleLoadId_.empty(),
                                                      .error = sampleLoadError_},
                                    thumbnailProvider);
  std::ranges::for_each(actions.visibleSampleIndices,
                        [this](std::size_t index) { visibleSamplePreviewIndices_.insert(index); });
  ImGui::EndChild();

  if (pendingSampleLoadNeedsConfirmation_) {
    if (!ImGui::IsPopupOpen("Discard changes?")) {
      ImGui::OpenPopup("Discard changes?");
    }
    if (ImGui::BeginPopupModal("Discard changes?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
      ImGui::TextUnformatted("This replaces the current document.");
      ImGui::Spacing();
      if (ImGui::Button("Cancel", ImVec2(112.0f, 40.0f))) {
        cancelPendingSampleLoad();
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
      const char* confirmLabel = pendingNewDocument_ ? "Discard & New" : "Discard & Load";
      if (ImGui::Button(confirmLabel, ImVec2(148.0f, 40.0f))) {
        confirmPendingSampleLoadDiscard();
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndPopup();
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor();

  if (actions.dismiss) {
    cancelSampleThumbnailGeneration();
    cancelPendingSampleLoad();
    if (welcomePlaceholderActive_) {
      queuePendingSampleLoad("donner-splash");
    } else {
      showSamplePicker_ = false;
    }
  }
  if (ShouldRequestFileAction(options_.allowFileSystemActions, actions.openFile)) {
    cancelSampleThumbnailGeneration();
    cancelPendingSampleLoad();
    if (!welcomePlaceholderActive_) {
      showSamplePicker_ = false;
    }
    dialogPresenter_.requestOpenFile(app_.currentFilePath());
  }
  if (actions.newDocument) {
    cancelSampleThumbnailGeneration();
    cancelPendingSampleLoad();
    requestNewDocument();
  }
  if (internal::SamplePickerActionsNeedFollowupFrame(actions.dismiss, actions.openFile,
                                                     actions.newDocument)) {
    // INVARIANT: The picker already drew this frame. Without a wake, the event-driven host can
    // leave a dismissed picker visible or delay the open-file modal or replacement document.
    window_.wakeEventLoop();
  }
  (void)samplePickerController_.applyExternalActions(actions);
  if (actions.loadSample) {
    queuePendingSampleLoad(actions.sampleId);
    // INVARIANT: Start a replacement only after this frame's other document UI has finished.
    processPendingSampleLoad();
    window_.wakeEventLoop();
  }
}

void EditorShell::applyMenuActions(const MenuBarActions& menuActions) {
  const bool sourcePaneFocused =
      !adaptiveUiLayout_.compactTouch() && sourcePaneVisible_ && textEditor_.isFocused();
  if (menuActions.openAbout) {
    dialogPresenter_.requestAbout();
  }
  if (menuActions.newFile) {
    cancelSampleThumbnailGeneration();
    cancelPendingSampleLoad();
    requestNewDocument();
  }
  if (ShouldRequestFileAction(options_.allowFileSystemActions, menuActions.openFile)) {
    cancelSampleThumbnailGeneration();
    cancelPendingSampleLoad();
    dialogPresenter_.requestOpenFile(app_.currentFilePath());
  }
  if (menuActions.openSamples) {
    showSamplePicker_ = true;
    window_.wakeEventLoop();
  }
  if (menuActions.saveFile) {
    requestSave();
  }
  if (menuActions.saveFileAs) {
    requestSaveAs();
  }
  if (menuActions.exportViewportSvg) {
    requestExportViewportSvg(/*includeOverlay=*/false);
  }
  if (menuActions.exportViewportSvgWithOverlay) {
    requestExportViewportSvg(/*includeOverlay=*/true);
  }
  applySessionRecordingToolbarAction(menuActions);
  if (menuActions.revertFile) {
    requestRevert();
  }
  if (menuActions.quit) {
    glfwSetWindowShouldClose(window_.rawHandle(), GLFW_TRUE);
  }
  applyMenuHistoryActions(menuActions, sourcePaneFocused);
  if (menuActions.cut) {
    if (sourcePaneFocused) {
      textEditor_.cut();
    } else {
      cutSelectedShapesToClipboard();
    }
  }
  if (menuActions.copy) {
    if (sourcePaneFocused) {
      textEditor_.copy();
    } else {
      copySelectedShapesToClipboard();
    }
  }
  if (menuActions.paste) {
    if (sourcePaneFocused) {
      textEditor_.paste();
    } else {
      pasteShapesFromClipboard(/*inFront=*/false);
    }
  }
  if (menuActions.pasteInFront) {
    pasteShapesFromClipboard(/*inFront=*/true);
  }
  if (menuActions.convertTextToOutlines) {
    convertSelectedTextToOutlines();
  }
  if (menuActions.group) {
    std::ignore = tryApplyGroupOperation(/*ungroup=*/false);
  }
  if (menuActions.ungroup) {
    std::ignore = tryApplyGroupOperation(/*ungroup=*/true);
  }
  if (menuActions.selectAll) {
    textEditor_.selectAll();
  }
  if (menuActions.selectAllCanvas) {
    selectAllCanvasElements();
  }
  if (menuActions.deselectAll) {
    textEditor_.clearSelection();
  }
  if (menuActions.deselectAllCanvas) {
    app_.clearSelection();
  }
  applyZoomActions(menuActions);
  applyWorkspacePanelActions(menuActions);
  const bool showCompositorDebugPanelBeforeMenu = showCompositorDebugPanel_;
  const bool compositorTileOverlayBeforeMenu = compositorTileOverlay_;
  const PerfOverlayMode perfOverlayModeBeforeMenu = perfOverlayMode_;
  const bool geometryDebugOverlayBeforeMenu = geometryDebugOverlay_;
  const CompositedRenderingMode compositedRenderingModeBeforeMenu = compositedRenderingMode_;
  ApplyViewMenuToggleActions(menuActions, &showCompositorDebugPanel_, &perfOverlayMode_,
                             &geometryDebugOverlay_, &compositorTileOverlay_,
                             &compositedRenderingMode_);
  if (compositedRenderingMode_ != compositedRenderingModeBeforeMenu) {
    renderCoordinator_.renderWorker().setCompositedRenderingMode(compositedRenderingMode_);
    // INVARIANT: Reconstruction can reuse a tile id and generation with different pixels. Drop
    // the previous uploads so the texture cache cannot present the stale tile.
    textures_.resetComposited();
    renderCoordinator_.requestPresentationRefresh();
    requestRenderAtEndOfFrame_ = true;
  }
  applyOverlayStateChanges(compositorTileOverlayBeforeMenu, geometryDebugOverlayBeforeMenu);
  if (menuActions.toggleLayoutLock) {
    dockLayoutLocked_ = !dockLayoutLocked_;
    window_.wakeEventLoop();
  }
  if (menuActions.resetLayout) {
    dockLayoutResetRequested_ = true;
    window_.wakeEventLoop();
  }
  if (showCompositorDebugPanel_ != showCompositorDebugPanelBeforeMenu ||
      compositorTileOverlay_ != compositorTileOverlayBeforeMenu ||
      perfOverlayMode_ != perfOverlayModeBeforeMenu ||
      geometryDebugOverlay_ != geometryDebugOverlayBeforeMenu) {
    if (showCompositorDebugPanel_ != showCompositorDebugPanelBeforeMenu) {
      renderCoordinator_.renderWorker().setCompositorDiagnosticsEnabled(showCompositorDebugPanel_);
      if (showCompositorDebugPanel_) {
        requestRenderAtEndOfFrame_ = true;
      }
    }
    window_.wakeEventLoop();
  }
}

void EditorShell::handleGlobalShortcuts() {
  const bool anyPopupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
  const bool cmd = ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper;
  const bool shift = ImGui::GetIO().KeyShift;
  const bool pressedZ = ImGui::IsKeyPressed(ImGuiKey_Z, /*repeat=*/false);
  const bool pressedEnter = ImGui::IsKeyPressed(ImGuiKey_Enter, /*repeat=*/false) ||
                            ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, /*repeat=*/false);
  const bool sourcePaneFocused =
      !adaptiveUiLayout_.compactTouch() && sourcePaneVisible_ && textEditor_.isFocused();
#ifdef __EMSCRIPTEN__
  publishEyedropperShortcutProbeIfEnabled(anyPopupOpen, sourcePaneFocused);
#endif

  // INVARIANT: In-canvas text editing consumes global editing shortcuts; otherwise Backspace
  // can delete the element being edited. An active ImGui text field retains its own focus.
  if (activeTool_ == ToolId::Text && textTool_.isEditing() && !anyPopupOpen && !sourcePaneFocused &&
      !ImGui::GetIO().WantTextInput) {
    handleTextEditingKeyboard();
    return;
  }

  handleFileShortcuts(anyPopupOpen, cmd, shift);

  if (ImGui::GetIO().WantTextInput && !sourcePaneFocused) {
    return;
  }

  handleHistoryShortcuts(pressedZ, cmd, shift, sourcePaneFocused);

  if (handleSelectionTextFormatShortcuts(cmd, shift, anyPopupOpen, sourcePaneFocused)) {
    return;
  }

  if (!anyPopupOpen && cmd) {
    MenuBarActions zoomActions;
    const bool increase = ImGui::IsKeyPressed(ImGuiKey_Equal, /*repeat=*/false) ||
                          ImGui::IsKeyPressed(ImGuiKey_KeypadAdd, /*repeat=*/false);
    const bool decrease = ImGui::IsKeyPressed(ImGuiKey_Minus, /*repeat=*/false) ||
                          ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract, /*repeat=*/false);
    const bool pressedZero = ImGui::IsKeyPressed(ImGuiKey_0, /*repeat=*/false);
    const bool pressedOne = ImGui::IsKeyPressed(ImGuiKey_1, /*repeat=*/false);
    if (sourcePaneFocused) {
      zoomActions.increaseSourceFontSize = increase;
      zoomActions.decreaseSourceFontSize = decrease;
      zoomActions.resetSourceFontSize = pressedZero;
    } else {
      zoomActions.zoomIn = increase;
      zoomActions.zoomOut = decrease;
      SetCanvasZoomShortcuts(zoomActions, options_.useLegacyCanvasZoomControls, pressedZero,
                             pressedOne);
    }
    applyZoomActions(zoomActions);
  }

  if (!sourcePaneFocused && !anyPopupOpen && cmd) {
    if (ImGui::IsKeyPressed(ImGuiKey_RightBracket, /*repeat=*/false)) {
      std::ignore = app_.reorderSelectedElement(shift ? EditorApp::ZOrder::BringToFront
                                                      : EditorApp::ZOrder::BringForward);
    } else if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket, /*repeat=*/false)) {
      std::ignore = app_.reorderSelectedElement(shift ? EditorApp::ZOrder::SendToBack
                                                      : EditorApp::ZOrder::SendBackward);
    }
  }

  if (CanToggleSourceFocusModeFromShortcut(pressedEnter, cmd, anyPopupOpen)) {
    toggleSourceFocusMode();
  }

  if (handleEyedropperEscape(anyPopupOpen)) {
    return;
  }

  handleToolShortcuts(sourcePaneFocused, anyPopupOpen, cmd);

  if (!anyPopupOpen && !cmd &&
      (ImGui::IsKeyPressed(ImGuiKey_Enter, /*repeat=*/false) ||
       ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, /*repeat=*/false)) &&
      dispatchToolKey(ToolKey::Enter)) {
    return;
  }

  if (!anyPopupOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false) &&
      dispatchToolKey(ToolKey::Escape)) {
    return;
  }

  if (!anyPopupOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false) &&
      activeTool_ == ToolId::Text) {
    if (textTool_.commit(app_)) {
      refreshAfterToolDrivenFlush();
    }
    activeTool_ = ToolId::Select;
    return;
  }

  if (!anyPopupOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false)) {
    if (app_.editingScope().has_value() && exitEditingScope()) {
      window_.wakeEventLoop();
    } else if (app_.hasSelection()) {
      app_.clearSelection();
    }
  }

  const bool pressedA = ImGui::IsKeyPressed(ImGuiKey_A, /*repeat=*/false);
  if (CanSelectAllFromSourcePaneShortcut(pressedA, cmd, shift, anyPopupOpen, sourcePaneFocused)) {
    textEditor_.selectAll();
  } else if (CanSelectAllFromCanvasShortcut(
                 pressedA, cmd, shift, anyPopupOpen, sourcePaneFocused,
                 /*canvasHasSelectableElements=*/cachedCanvasHasSelectableElements_)) {
    selectAllCanvasElements();
  }

  if (CanDeselectAllFromSourcePaneShortcut(pressedA, cmd, shift, anyPopupOpen, sourcePaneFocused)) {
    textEditor_.clearSelection();
  } else if (CanDeselectAllFromCanvasShortcut(pressedA, cmd, shift, app_.hasSelection(),
                                              anyPopupOpen, sourcePaneFocused)) {
    app_.clearSelection();
  }

  // INVARIANT: The source editor owns clipboard shortcuts while it has focus; routing them to
  // canvas selection could mutate artwork instead of source text.
  if (!sourcePaneFocused && !anyPopupOpen && cmd && !shift) {
    if (ImGui::IsKeyPressed(ImGuiKey_X, /*repeat=*/false)) {
      cutSelectedShapesToClipboard();
    } else if (ImGui::IsKeyPressed(ImGuiKey_C, /*repeat=*/false)) {
      copySelectedShapesToClipboard();
    } else if (ImGui::IsKeyPressed(ImGuiKey_V, /*repeat=*/false)) {
      pasteShapesFromClipboard(/*inFront=*/false);
    } else if (ImGui::IsKeyPressed(ImGuiKey_F, /*repeat=*/false)) {
      pasteShapesFromClipboard(/*inFront=*/true);
    }
  }
  if (!sourcePaneFocused && !anyPopupOpen && cmd &&
      ImGui::IsKeyPressed(ImGuiKey_G, /*repeat=*/false)) {
    std::ignore = tryApplyGroupOperation(/*ungroup=*/shift);
  }

  const bool deleteKey = ImGui::IsKeyPressed(ImGuiKey_Delete, /*repeat=*/false) ||
                         ImGui::IsKeyPressed(ImGuiKey_Backspace, /*repeat=*/false);
  if (deleteKey && !anyPopupOpen && !sourcePaneFocused && dispatchToolKey(ToolKey::Delete)) {
    return;
  }
  if (CanDeleteSelectedElementsFromShortcut(deleteKey, app_.hasSelection(), anyPopupOpen,
                                            sourcePaneFocused, layersPanel_.hasKeyboardFocus())) {
    std::ignore = app_.deleteSelectionWithUndo();
  }
}

void EditorShell::renderCompactTopBar() {
  if (!adaptiveUiLayout_.compactTouch()) {
    return;
  }

  const Vector2i windowSize = window_.windowSize();
  const EditorTheme& theme = EditorTheme::Active();
  constexpr ImGuiWindowFlags kTopBarFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(static_cast<float>(windowSize.x), adaptiveUiLayout_.topBarHeight),
                           ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 4.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, theme.surfaceRaised);
  ImGui::Begin("##compact_top_bar", nullptr, kTopBarFlags);
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(2);

  const float targetSize = std::max(44.0f, adaptiveUiLayout_.toolButtonSize);
  constexpr float kButtonGap = 4.0f;
  const int buttonCount = 5 + static_cast<int>(supportsSessionRecordingControls());
  const float controlsWidth = targetSize * buttonCount + kButtonGap * (buttonCount - 1);
  const float controlsX = std::max(8.0f, static_cast<float>(windowSize.x) - controlsWidth - 8.0f);

  if (controlsX >= 84.0f) {
    const ImVec2 brandSize = ImGui::CalcTextSize("DONNER");
    ImGui::SetCursorPos(ImVec2(12.0f, (adaptiveUiLayout_.topBarHeight - brandSize.y) * 0.5f));
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(theme.textMuted), "DONNER");
  }

  enum class CompactIcon { Open, Undo, Redo, Layers, Inspector };
  const auto drawIcon = [&](CompactIcon icon, const ImVec2& min, const ImVec2& max, ImU32 color) {
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
    constexpr float kStroke = 2.0f;
    switch (icon) {
      case CompactIcon::Open:
        drawList->AddRect(ImVec2(center.x - 9.0f, center.y - 5.0f),
                          ImVec2(center.x + 9.0f, center.y + 8.0f), color, 2.0f, 0, kStroke);
        drawList->AddLine(ImVec2(center.x - 8.0f, center.y - 5.0f),
                          ImVec2(center.x - 4.0f, center.y - 9.0f), color, kStroke);
        drawList->AddLine(ImVec2(center.x - 4.0f, center.y - 9.0f),
                          ImVec2(center.x + 2.0f, center.y - 9.0f), color, kStroke);
        break;
      case CompactIcon::Undo:
      case CompactIcon::Redo: {
        const float direction = icon == CompactIcon::Undo ? -1.0f : 1.0f;
        const std::array<ImVec2, 5> points = {
            ImVec2(center.x + direction * 8.0f, center.y - 2.0f),
            ImVec2(center.x + direction * 3.0f, center.y - 7.0f),
            ImVec2(center.x - direction * 4.0f, center.y - 7.0f),
            ImVec2(center.x - direction * 8.0f, center.y - 2.0f),
            ImVec2(center.x - direction * 7.0f, center.y + 6.0f),
        };
        drawList->AddPolyline(points.data(), static_cast<int>(points.size()), color, 0, kStroke);
        drawList->AddLine(points.front(), ImVec2(points.front().x, points.front().y - 7.0f), color,
                          kStroke);
        drawList->AddLine(points.front(),
                          ImVec2(points.front().x - direction * 7.0f, points.front().y), color,
                          kStroke);
        break;
      }
      case CompactIcon::Layers:
        for (int row = -1; row <= 1; ++row) {
          const float y = center.y + static_cast<float>(row) * 6.0f;
          drawList->AddRect(ImVec2(center.x - 9.0f, y - 2.0f), ImVec2(center.x - 5.0f, y + 2.0f),
                            color, 1.0f, 0, kStroke);
          drawList->AddLine(ImVec2(center.x - 1.0f, y), ImVec2(center.x + 9.0f, y), color, kStroke);
        }
        break;
      case CompactIcon::Inspector: {
        constexpr std::array<float, 3> kKnobOffsets = {-4.0f, 5.0f, -1.0f};
        for (int row = 0; row < 3; ++row) {
          const float y = center.y - 6.0f + static_cast<float>(row) * 6.0f;
          drawList->AddLine(ImVec2(center.x - 9.0f, y), ImVec2(center.x + 9.0f, y), color, kStroke);
          drawList->AddCircleFilled(ImVec2(center.x + kKnobOffsets[row], y), 2.5f, color);
        }
        break;
      }
    }
  };
  const auto button = [&](const char* id, CompactIcon icon, const char* tooltip, bool enabled,
                          bool selected) {
    return RenderToolbarIconButton(
        id, targetSize, tooltip, enabled, selected,
        [&](ImVec2 min, ImVec2 max, ImU32 color) { drawIcon(icon, min, max, color); });
  };

  ImGui::SetCursorPos(ImVec2(controlsX, 4.0f));
  if (button("##compact_open", CompactIcon::Open, "Open or sample", true, false)) {
    pendingSampleLoadId_.clear();
    compactPanelVisible_ = false;
    showSamplePicker_ = true;
    window_.wakeEventLoop();
  }
  ImGui::SameLine(0.0f, kButtonGap);
  if (button("##compact_undo", CompactIcon::Undo, "Undo", previewAllowsEditing(app_.canUndo()),
             false)) {
    requestHistoryAction(HistoryAction::Undo);
  }
  ImGui::SameLine(0.0f, kButtonGap);
  if (button("##compact_redo", CompactIcon::Redo, "Redo", previewAllowsEditing(app_.canRedo()),
             false)) {
    requestHistoryAction(HistoryAction::Redo);
  }
  ImGui::SameLine(0.0f, kButtonGap);
  if (button("##compact_layers", CompactIcon::Layers, "Layers", true,
             compactPanelVisible_ && !compactInspectorSheet_)) {
    if (compactPanelVisible_ && !compactInspectorSheet_) {
      compactPanelVisible_ = false;
    } else {
      compactPanelVisible_ = true;
      compactInspectorSheet_ = false;
    }
  }
  ImGui::SameLine(0.0f, kButtonGap);
  if (button("##compact_inspector", CompactIcon::Inspector, "Inspector", true,
             compactPanelVisible_ && compactInspectorSheet_)) {
    if (compactPanelVisible_ && compactInspectorSheet_) {
      compactPanelVisible_ = false;
    } else {
      compactPanelVisible_ = true;
      compactInspectorSheet_ = true;
    }
  }
  renderCompactRecordingButton(targetSize, kButtonGap);
  ImGui::GetWindowDrawList()->AddLine(
      ImVec2(0.0f, adaptiveUiLayout_.topBarHeight - 1.0f),
      ImVec2(static_cast<float>(windowSize.x), adaptiveUiLayout_.topBarHeight - 1.0f),
      theme.borderSubtle);
  ImGui::End();
}

void EditorShell::renderSidebars() {
  const bool compactSheet = adaptiveUiLayout_.compactTouch() && compactPanelVisible_;
  if (adaptiveUiLayout_.compactTouch() && !compactSheet) {
    layersPanelHoverElement_.reset();
    updateSourceHoverPreview();
    return;
  }
  constexpr ImGuiWindowFlags kDockedPaneFlags = ImGuiWindowFlags_NoCollapse;
  if (compactSheet) {
    const Box2d sheetRect = *compactPanelScreenRect();
    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(sheetRect.topLeft.x), static_cast<float>(sheetRect.topLeft.y)),
        ImGuiCond_Always);
    ImGui::SetNextWindowSize(
        ImVec2(static_cast<float>(sheetRect.width()), static_cast<float>(sheetRect.height())),
        ImGuiCond_Always);
  }
  const auto& selectionBeforeTree = app_.selectedElement();
  if (selectionBeforeTree != lastTreeSelection_) {
    treeviewPendingScroll_ = selectionBeforeTree.has_value() && !treeSelectionOriginatedInTree_;
  }
  treeSelectionOriginatedInTree_ = false;

  // INVARIANT: Reuse the last sidebar snapshot while rendering. Walking the live document
  // could race registry updates on the render worker.
  const bool rendererBusy = renderCoordinator_.renderWorker().isBusy();
  const bool interactionActive = canvasInteractionActive() || textTool_.isSelectingText();
  if (!showSamplePicker_ && ShouldRefreshSidebarSnapshots(rendererBusy, interactionActive,
                                                          auxiliaryPreviewWorkPaused())) {
    sidebarPresenter_.refreshSnapshot(app_);
    // INVARIANT: Use swatches in compact sheets to keep per-row rasterization and texture uploads
    // off the touch panel's interaction path.
    const bool foregroundAcknowledged = foregroundPresentationAcknowledged();
    const bool presentationCurrent = PreviewPresentationCurrent(
        !app_.hasDocument() || renderCoordinator_.displayedDocVersionForDiagnostics() ==
                                   app_.document().currentFrameVersion(),
        foregroundAcknowledged);
    LayersPanel::ThumbnailRefreshMode thumbnailMode =
        compactSheet || !presentationCurrent ? LayersPanel::ThumbnailRefreshMode::SwatchesOnly
                                             : LayersPanel::ThumbnailRefreshMode::RenderIncremental;
    const bool thumbnailRefreshWasPending = sidebarSnapshotRefreshPending_;
    layersPanel_.refreshSnapshot(app_,
                                 thumbnailMode == LayersPanel::ThumbnailRefreshMode::SwatchesOnly
                                     ? nullptr
                                     : &layerThumbnailRenderer_,
                                 thumbnailMode, presentationCurrent);
    // INVARIANT: SwatchesOnly leaves the thumbnail queue pending. Clearing its refresh request
    // can leave subsequent rows without thumbnails while presentation catches up.
    sidebarSnapshotRefreshPending_ =
        thumbnailMode == LayersPanel::ThumbnailRefreshMode::SwatchesOnly
            ? thumbnailRefreshWasPending
            : internal::SidebarSnapshotRefreshPendingAfterPass(
                  layersPanel_.thumbnailRefreshStats().deferredCount);
    noteSidebarPreviewDemand(foregroundAcknowledged, compactSheet,
                             layersPanel_.hasThumbnailRenderDemand(),
                             sidebarSnapshotRefreshPending_, /*rendererWakeArmed=*/false);
  } else {
    keepOwedSidebarRefreshScheduled(rendererBusy, interactionActive, compactSheet);
  }
  EditorApp* liveAppForClicks = rendererBusy ? nullptr : &app_;

  const char* firstPanelWindowName = compactSheet ? "##compact_panel_sheet" : kLayersWindowName;
  const ImGuiWindowFlags firstPanelFlags =
      compactSheet ? kDockedPaneFlags | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoDocking
                   : kDockedPaneFlags;
  ImGui::Begin(firstPanelWindowName, nullptr, firstPanelFlags);
  if (compactSheet) {
    const EditorTheme& theme = EditorTheme::Active();
    const ImVec2 headerStart = ImGui::GetCursorScreenPos();
    const float headerWidth = ImGui::GetContentRegionAvail().x;
    const float headerHeight = std::max(44.0f, adaptiveUiLayout_.toolButtonSize);
    ImGui::SetCursorScreenPos(
        ImVec2(headerStart.x, headerStart.y + (headerHeight - ImGui::GetTextLineHeight()) * 0.5f));
    ImGui::TextUnformatted(compactInspectorSheet_ ? "Inspector" : "Layers");
    const ImVec2 closeMin(headerStart.x + std::max(0.0f, headerWidth - headerHeight),
                          headerStart.y);
    ImGui::SetCursorScreenPos(closeMin);
    if (ImGui::InvisibleButton("##compact_panel_close", ImVec2(headerHeight, headerHeight))) {
      compactPanelVisible_ = false;
    }
    const ImVec2 closeMax = ImGui::GetItemRectMax();
    const ImVec2 closeCenter((closeMin.x + closeMax.x) * 0.5f, (closeMin.y + closeMax.y) * 0.5f);
    const ImU32 closeColor = ImGui::IsItemHovered() ? theme.textPrimary : theme.textMuted;
    ImGui::GetWindowDrawList()->AddLine(ImVec2(closeCenter.x - 6.0f, closeCenter.y - 6.0f),
                                        ImVec2(closeCenter.x + 6.0f, closeCenter.y + 6.0f),
                                        closeColor, 2.0f);
    ImGui::GetWindowDrawList()->AddLine(ImVec2(closeCenter.x + 6.0f, closeCenter.y - 6.0f),
                                        ImVec2(closeCenter.x - 6.0f, closeCenter.y + 6.0f),
                                        closeColor, 2.0f);
    ImGui::SetCursorScreenPos(ImVec2(headerStart.x, headerStart.y + headerHeight));
    ImGui::Separator();
  }
  std::vector<std::uint64_t> liveThumbnailKeys;
  liveThumbnailKeys.reserve(layersPanel_.rows().size() + 4u);
  // INVARIANT: Upload the already-rasterized preview here. Drawing the SVG again in the UI
  // would duplicate raster work during the panel frame.
  const LayersPanel::ThumbnailTextureProvider thumbnailTextureProvider =
      [this](std::uint64_t stableId,
             const svg::RendererBitmap& bitmap) -> LayersPanel::ThumbnailTexture {
    const GlTextureCache::ThumbnailTextureView uploaded =
        thumbnailTextures_.uploadThumbnail(stableId, bitmap);
    return LayersPanel::ThumbnailTexture{
        .texture = uploaded.texture,
        .uvBottomRight = uploaded.uvBottomRight,
    };
  };
  const LayersPanel::ThumbnailTextureSnapshotProvider thumbnailTextureSnapshotProvider =
      [this](std::uint64_t stableId,
             const std::shared_ptr<const svg::RendererTextureSnapshot>& textureSnapshot)
      -> LayersPanel::ThumbnailTexture {
    const GlTextureCache::ThumbnailTextureView retained =
        thumbnailTextures_.retainThumbnailTextureSnapshot(stableId, textureSnapshot);
    return LayersPanel::ThumbnailTexture{
        .texture = retained.texture,
        .uvBottomRight = retained.uvBottomRight,
    };
  };
  const LayersPanel::IconTextureProvider layerIconTextureProvider =
      [this, &liveThumbnailKeys](std::uint64_t stableId,
                                 const EmbeddedSvgIconRaster& raster) -> LayersPanel::IconTexture {
    liveThumbnailKeys.push_back(stableId);
    const RegisteredEmbeddedIcon icon =
        RegisterEmbeddedIconRaster(thumbnailTextures_, stableId, raster);
    return LayersPanel::IconTexture{
        .texture = icon.texture,
        .uvTopLeft = icon.uvTopLeft,
        .uvBottomRight = icon.uvBottomRight,
    };
  };
  const SidebarPresenter::IconTextureProvider sidebarIconTextureProvider =
      [this, &liveThumbnailKeys](
          std::uint64_t stableId,
          const EmbeddedSvgIconRaster& raster) -> SidebarPresenter::IconTexture {
    liveThumbnailKeys.push_back(stableId);
    const RegisteredEmbeddedIcon icon =
        RegisterEmbeddedIconRaster(thumbnailTextures_, stableId, raster);
    return SidebarPresenter::IconTexture{
        .texture = icon.texture,
        .uvTopLeft = icon.uvTopLeft,
        .uvBottomRight = icon.uvBottomRight,
    };
  };
  if (const std::optional<SelectTool::LockedRejectionFlash> flash =
          selectTool_.lockedRejectionFlash();
      flash.has_value()) {
    layersPanel_.setLockedRejectionFlash(
        LayersLockedRejectionFlash{.element = flash->element, .intensity = flash->intensity});
  } else {
    layersPanel_.setLockedRejectionFlash(std::nullopt);
  }
  if (compactSheet && compactInspectorSheet_) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float touchPaddingY =
        std::max(style.FramePadding.y, (44.0f - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.x, touchPaddingY));
    const bool inspectorQueuedMutation = sidebarPresenter_.renderInspector(
        liveAppForClicks, interactionController_.viewport(), sidebarIconTextureProvider);
    const bool textInspectorQueuedMutation =
        textInspectorPanel_.render(liveAppForClicks, ImGui::GetTime(), &fontCatalog_);
    ImGui::PopStyleVar();
    ImGui::End();
    layersPanelHoverElement_.reset();
    updateSourceHoverPreview();
    if (inspectorQueuedMutation || textInspectorQueuedMutation) {
      flushQueuedMutationAndRefreshOverlay();
    }
    thumbnailTextures_.retainThumbnailsOnly(liveThumbnailKeys);
    lastTreeSelection_ = app_.selectedElement();
    return;
  }
  layersPanel_.setToolSessionOwnsKeyboard(toolSessionOwnedKeyboardThisFrame());
  layersPanel_.render(
      liveAppForClicks,
      compactSheet ? LayersPanel::ThumbnailTextureProvider{} : thumbnailTextureProvider,
      layerIconTextureProvider, compactSheet ? 44.0f : 0.0f,
      compactSheet ? LayersPanel::ThumbnailTextureSnapshotProvider{}
                   : thumbnailTextureSnapshotProvider);
  std::ignore = layersPanel_.finishDeferredDelete(app_);
  layersPanelHoverElement_ = layersPanel_.hoveredElement();
  updateSourceHoverPreview();
  layersPanel_.forwardLockedRejectionRequest(
      [this](const svg::SVGElement& element) { selectTool_.requestLockedRejectionFlash(element); });
  if (layersPanel_.consumeSelectionChanged()) {
    preserveSourceEditFocusCursor_ = false;
    treeSelectionOriginatedInTree_ = true;
    treeviewPendingScroll_ = false;
  }
  // INVARIANT: A Layers action must flush and refresh presentation, or the canvas keeps its
  // pre-edit pixels even after the panel reflects the change.
  if (layersPanel_.consumeQueuedMutation()) {
    flushQueuedMutationAndRefreshOverlay();
  }
  ImGui::End();
  lastTreeSelection_ = app_.selectedElement();

  if (compactSheet) {
    thumbnailTextures_.retainThumbnailsOnly(liveThumbnailKeys);
    return;
  }

  ImGui::Begin(kInspectorWindowName, nullptr, kDockedPaneFlags);
  const bool inspectorQueuedMutation = sidebarPresenter_.renderInspector(
      liveAppForClicks, interactionController_.viewport(), sidebarIconTextureProvider);
  const bool textInspectorQueuedMutation =
      textInspectorPanel_.render(liveAppForClicks, ImGui::GetTime(), &fontCatalog_);
  ImGui::End();
  if (inspectorQueuedMutation || textInspectorQueuedMutation) {
    flushQueuedMutationAndRefreshOverlay();
  }
  // INVARIANT: Retire hidden preview uploads so repeated panel refreshes do not retain their
  // textures.
  for (const LayerTreeRow& row : layersPanel_.rows()) {
    liveThumbnailKeys.push_back(row.stableId);
  }
  thumbnailTextures_.retainThumbnailsOnly(liveThumbnailKeys);

  if (!showCompositorDebugPanel_) {
    return;
  }

  ImGui::Begin(kCompositorDebugWindowName, nullptr, kDockedPaneFlags);
  renderLayerPanelContents();
  ImGui::End();
}

void EditorShell::renderSourcePaneSplitter(float windowWidth, float paneOriginY, float paneHeight,
                                           float sourcePaneEdgeX) {
  const EditorTheme& theme = EditorTheme::Active();
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  constexpr ImGuiWindowFlags kSplitterFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
  const bool renderedVisibleSplitter = sourcePaneRevealProgress_ > 0.0f && sourcePaneEdgeX > 0.0f;
  const bool sourcePaneSettledOpen = sourcePaneVisible_ && sourcePaneRevealProgress_ >= 1.0f;

  if (renderedVisibleSplitter) {
    const float splitterLeft = sourcePaneEdgeX - kSourcePaneSplitterThickness * 0.5f;
    ImGui::SetNextWindowPos(ImVec2(splitterLeft, paneOriginY), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(kSourcePaneSplitterThickness, paneHeight), ImGuiCond_Always);
    ImGui::Begin("##source_pane_splitter", nullptr, kSplitterFlags);
    ImGui::InvisibleButton("##source_pane_splitter_handle",
                           ImVec2(kSourcePaneSplitterThickness, paneHeight));
    if (sourcePaneSettledOpen && ImGui::IsItemActive()) {
      const float nextWidth = sourcePaneWidth_ + ImGui::GetIO().MouseDelta.x;
      if (nextWidth < kSourcePaneCollapseThreshold) {
        setSourcePaneVisible(false);
      } else {
        sourcePaneWidth_ = ClampSourcePaneWidthForWindow(nextWidth, windowWidth);
        window_.wakeEventLoop();
      }
    }
  } else {
    ImGui::SetNextWindowPos(ImVec2(0.0f, paneOriginY), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(kSourcePaneRevealHandleWidth, paneHeight), ImGuiCond_Always);
    ImGui::Begin("##source_pane_reveal_handle", nullptr, kSplitterFlags);
    ImGui::InvisibleButton("##source_pane_reveal_handle",
                           ImVec2(kSourcePaneRevealHandleWidth, paneHeight));
    if (ImGui::IsItemClicked()) {
      setSourcePaneVisible(true);
    }
    if (ImGui::IsItemActive()) {
      const float nextWidth = std::max(0.0f, ImGui::GetMousePos().x);
      if (nextWidth >= kSourcePaneCollapseThreshold) {
        sourcePaneWidth_ = ClampSourcePaneWidthForWindow(nextWidth, windowWidth);
        setSourcePaneVisible(true);
      }
    }
  }

  if (sourcePaneSettledOpen && (ImGui::IsItemHovered() || ImGui::IsItemActive())) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
  } else if (!renderedVisibleSplitter && ImGui::IsItemHovered()) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::SetTooltip("Show source");
  }

  const bool splitterActive = ImGui::IsItemActive();
  const bool splitterHovered = ImGui::IsItemHovered();
  const ImU32 color = ImGui::GetColorU32(splitterActive    ? ImGuiCol_SeparatorActive
                                         : splitterHovered ? ImGuiCol_SeparatorHovered
                                                           : ImGuiCol_Separator);
  const ImVec2 itemMin = ImGui::GetItemRectMin();
  const ImVec2 itemMax = ImGui::GetItemRectMax();
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  if (renderedVisibleSplitter) {
    drawList->AddRectFilled(itemMin, itemMax, color);
  } else {
    drawList->AddRectFilled(itemMin, itemMax,
                            splitterHovered ? theme.surfaceHover : theme.surfaceRaised);
    drawList->AddLine(ImVec2(itemMax.x - 1.0f, itemMin.y), ImVec2(itemMax.x - 1.0f, itemMax.y),
                      splitterHovered ? theme.accentDefault : theme.borderStrong);
    drawList->AddRectFilled(itemMin, ImVec2(itemMax.x, itemMin.y + 2.0f), theme.accentDefault);

    constexpr std::string_view kCodeGlyph = "<>";
    const ImVec2 glyphSize = ImGui::CalcTextSize(kCodeGlyph.data(), kCodeGlyph.data() + 2);
    drawList->AddText(ImVec2(itemMin.x + (kSourcePaneRevealHandleWidth - glyphSize.x) * 0.5f,
                             itemMin.y + theme.space3),
                      splitterHovered ? theme.textPrimary : theme.textMuted, kCodeGlyph.data(),
                      kCodeGlyph.data() + kCodeGlyph.size());
    const float lineX = itemMin.x + theme.space2;
    const float lineY = itemMin.y + 44.0f;
    drawList->AddLine(ImVec2(lineX, lineY), ImVec2(lineX + 16.0f, lineY), theme.textDisabled, 2.0f);
    drawList->AddLine(ImVec2(lineX, lineY + theme.space2),
                      ImVec2(lineX + 11.0f, lineY + theme.space2), theme.textDisabled, 2.0f);
    drawList->AddLine(ImVec2(lineX, lineY + theme.space4),
                      ImVec2(lineX + 18.0f, lineY + theme.space4), theme.textDisabled, 2.0f);
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
}

void EditorShell::renderDockSpaceHost(float hostX, float hostY, float hostWidth, float hostHeight) {
  const bool sidebarsIncluded = !adaptiveUiLayout_.compactTouch();
  const ImGuiID dockspaceId = sidebarsIncluded ? EditorDockSpaceId() : EditorCompactDockSpaceId();

  ImGui::SetNextWindowPos(ImVec2(hostX, hostY), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(hostWidth, hostHeight), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  // INVARIANT: Keep the DockSpace host behind floating windows and outside its own docking tree.
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
      ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollbar |
      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground;
  ImGui::Begin("##editor_dock_host", nullptr, kHostFlags);
  ImGui::PopStyleVar(2);

  // INVARIANT: Preserve a valid saved docking tree unless a reset or panel-set change requires
  // a rebuild. Rebuilding at startup would discard the user's layout.
  const bool hasNode = ImGui::DockBuilderGetNode(dockspaceId) != nullptr;
  const bool compositorSetChanged =
      sidebarsIncluded && dockCompositorIncludedInLayout_ != showCompositorDebugPanel_;
  const bool sidebarSetChanged = dockSidebarsIncludedInLayout_ != sidebarsIncluded;
  const bool needBuild =
      sidebarsIncluded
          ? dockLayoutResetRequested_ || !dockLayoutBuilt_ || !hasNode || compositorSetChanged
          : dockLayoutResetRequested_ || !compactDockLayoutBuilt_ || !hasNode;
  if (needBuild) {
    const bool adoptPersisted = sidebarsIncluded && hasNode && !dockLayoutResetRequested_ &&
                                !dockLayoutBuilt_ && !compositorSetChanged;
    if (!adoptPersisted) {
      EditorDockLayoutParams params;
      params.size = ImVec2(hostWidth, hostHeight);
      params.rightColumnRatio =
          hostWidth > 0.0f ? std::clamp(rightPaneWidth_ / hostWidth, 0.15f, 0.5f) : 0.26f;
      params.includeCompositorDebug = showCompositorDebugPanel_;
      params.includeSidebars = sidebarsIncluded;
      BuildDefaultDockLayout(dockspaceId, params);
    }
    if (sidebarsIncluded) {
      dockLayoutBuilt_ = true;
      dockLayoutResetRequested_ = false;
      dockCompositorIncludedInLayout_ = showCompositorDebugPanel_;
    } else {
      compactDockLayoutBuilt_ = true;
      if (dockLayoutResetRequested_) {
        // INVARIANT: A reset requested in compact mode must also rebuild desktop layout when it
        // returns.
        dockLayoutBuilt_ = false;
        dockLayoutResetRequested_ = false;
      }
    }
  }

  if (sidebarSetChanged && !needBuild) {
    // INVARIANT: Reattach Render to the existing desktop tree after compact mode to preserve
    // custom panel positions.
    if (const ImGuiDockNode* centralNode = ImGui::DockBuilderGetCentralNode(dockspaceId)) {
      ImGui::DockBuilderDockWindow(kRenderPaneWindowName, centralNode->ID);
    }
  }
  dockSidebarsIncludedInLayout_ = sidebarsIncluded;
  EnsureAnimationModeDock(dockspaceId, 40.0f);

  ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), EditorDockSpaceFlags(dockLayoutLocked_));
  // INVARIANT: Compare the current host and central node to reject transient ImGui geometry
  // without requiring two identical frames.
  if (const ImGuiDockNode* centralNode = ImGui::DockBuilderGetCentralNode(dockspaceId)) {
    dockCentralNodeSize_ = Vector2d(centralNode->Size.x, centralNode->Size.y);
    dockCentralNodeOrigin_ = Vector2d(centralNode->Pos.x, centralNode->Pos.y);
  } else {
    dockCentralNodeSize_ = Vector2d::Zero();
    dockCentralNodeOrigin_ = Vector2d::Zero();
  }
  previousDockHostRect_ = dockHostRect_;
  dockHostRect_ = LayoutRect{.x = hostX, .y = hostY, .width = hostWidth, .height = hostHeight};
  ImGui::End();
}

void EditorShell::handleTextEditingKeyboard() {
  ImGuiIO& io = ImGui::GetIO();
  const bool cmd = io.KeyCtrl || io.KeySuper;
  bool edited = false;

  if (ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false)) {
    if (textTool_.commit(app_)) {
      refreshAfterToolDrivenFlush();
    }
    activeTool_ = ToolId::Select;
    return;
  }

  if (cmd) {
    if (ImGui::IsKeyPressed(ImGuiKey_A, /*repeat=*/false)) {
      textTool_.selectAll();
    } else if (ImGui::IsKeyPressed(ImGuiKey_B, /*repeat=*/false)) {
      textTool_.toggleBold(app_);
      edited = true;
    } else if (ImGui::IsKeyPressed(ImGuiKey_I, /*repeat=*/false)) {
      textTool_.toggleItalic(app_);
      edited = true;
    } else if (ImGui::IsKeyPressed(ImGuiKey_U, /*repeat=*/false)) {
      textTool_.toggleUnderline(app_);
      edited = true;
    }
    if (edited) {
      refreshAfterToolDrivenFlush();
    }
    return;
  }

  if (ImGui::IsKeyPressed(ImGuiKey_Enter, /*repeat=*/true) ||
      ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, /*repeat=*/true)) {
    textTool_.insertNewline(app_);
    edited = true;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Backspace, /*repeat=*/true)) {
    textTool_.backspace(app_);
    edited = true;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Delete, /*repeat=*/true)) {
    textTool_.deleteForward(app_);
    edited = true;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, /*repeat=*/true)) {
    textTool_.moveCaret(app_, TextTool::CaretMove::Left, io.KeyShift);
  }
  if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, /*repeat=*/true)) {
    textTool_.moveCaret(app_, TextTool::CaretMove::Right, io.KeyShift);
  }
  if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, /*repeat=*/true)) {
    textTool_.moveCaret(app_, TextTool::CaretMove::Up, io.KeyShift);
  }
  if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, /*repeat=*/true)) {
    textTool_.moveCaret(app_, TextTool::CaretMove::Down, io.KeyShift);
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Home, /*repeat=*/false)) {
    textTool_.moveCaret(app_, TextTool::CaretMove::LineStart, io.KeyShift);
  }
  if (ImGui::IsKeyPressed(ImGuiKey_End, /*repeat=*/false)) {
    textTool_.moveCaret(app_, TextTool::CaretMove::LineEnd, io.KeyShift);
  }

  std::u32string queuedCharacters;
  queuedCharacters.reserve(static_cast<std::size_t>(io.InputQueueCharacters.Size));
  for (int i = 0; i < io.InputQueueCharacters.Size; ++i) {
    const ImWchar character = io.InputQueueCharacters[i];
    queuedCharacters.push_back(static_cast<char32_t>(character));
  }
  if (!queuedCharacters.empty()) {
    textTool_.insertCodepoints(app_, queuedCharacters);
    edited = true;
  }
  io.InputQueueCharacters.resize(0);

  if (edited) {
    refreshAfterTextTypingFlush();
  }
}

void EditorShell::renderRenderPaneContextMenu() {
  if (!beginRenderPaneContextMenu()) {
    return;
  }

  bool selectionChanged = false;
  const bool rendererBusy = renderCoordinator_.renderWorker().isBusy();
  if (!app_.hasDocument()) {
    ImGui::BeginDisabled();
    ImGui::MenuItem("No document loaded");
    ImGui::EndDisabled();
  } else if (rendererBusy && !renderContextMenuHitElement_.has_value()) {
    ImGui::BeginDisabled();
    ImGui::MenuItem("Renderer busy");
    ImGui::EndDisabled();
  } else if (renderContextMenuHitElement_.has_value()) {
    const svg::SVGElement hitElement = *renderContextMenuHitElement_;
    const std::string label = ElementContextMenuLabel(hitElement);
    ImGui::TextUnformatted(label.c_str(), label.c_str() + label.size());
    ImGui::Separator();

    const bool alreadySelected =
        ContainsElement(std::span<const svg::SVGElement>(app_.selectedElements()), hitElement);
    if (ImGui::MenuItem("Add to Selection", nullptr, false, !alreadySelected)) {
      app_.addToSelection(hitElement);
      selectionChanged = true;
    }
  } else {
    ImGui::BeginDisabled();
    ImGui::MenuItem("No element under cursor");
    ImGui::EndDisabled();
  }

  ImGui::Separator();
  if (ImGui::MenuItem("Clear Selection", nullptr, false, app_.hasSelection())) {
    app_.clearSelection();
    selectionChanged = true;
  }
  if (ImGui::MenuItem("Delete Selection", nullptr, false, app_.hasSelection())) {
    selectionChanged = app_.deleteSelectionWithUndo();
  }
  const GroupOperationAvailability groupAvailability =
      rendererBusy ? GroupOperationAvailability{.reason = "Renderer busy"}
                   : app_.groupSelectionAvailability();
  if (ImGui::MenuItem("Group", "Cmd+G", false, groupAvailability.canApply)) {
    selectionChanged = tryApplyGroupOperation(/*ungroup=*/false);
  }
  const GroupOperationAvailability ungroupAvailability =
      rendererBusy ? GroupOperationAvailability{.reason = "Renderer busy"}
                   : app_.ungroupSelectionAvailability();
  if (ImGui::MenuItem("Ungroup", "Cmd+Shift+G", false, ungroupAvailability.canApply)) {
    selectionChanged = tryApplyGroupOperation(/*ungroup=*/true);
  }

  std::optional<svg::SVGElement> arrangeTarget;
  if (renderContextMenuHitElement_.has_value()) {
    arrangeTarget = *renderContextMenuHitElement_;
  } else if (app_.selectedElements().size() == 1u) {
    arrangeTarget = app_.selectedElements().front();
  }
  if (ImGui::BeginMenu("Arrange", arrangeTarget.has_value())) {
    const auto arrange = [&](EditorApp::ZOrder direction) {
      app_.setSelection(*arrangeTarget);
      selectionChanged = true;
      std::ignore = app_.reorderSelectedElement(direction);
    };
    if (ImGui::MenuItem("Bring to Front", "Cmd+Shift+]")) {
      arrange(EditorApp::ZOrder::BringToFront);
    }
    if (ImGui::MenuItem("Bring Forward", "Cmd+]")) {
      arrange(EditorApp::ZOrder::BringForward);
    }
    if (ImGui::MenuItem("Send Backward", "Cmd+[")) {
      arrange(EditorApp::ZOrder::SendBackward);
    }
    if (ImGui::MenuItem("Send to Back", "Cmd+Shift+[")) {
      arrange(EditorApp::ZOrder::SendToBack);
    }
    ImGui::EndMenu();
  }

  std::optional<svg::SVGElement> unbundleTarget;
  if (renderContextMenuHitElement_.has_value()) {
    unbundleTarget = *renderContextMenuHitElement_;
  }
  const PathOperationAvailability unbundleAvailability =
      app_.compoundPathUnbundleAvailability(unbundleTarget);
  if (ImGui::MenuItem("Unbundle Compound Path", nullptr, false, unbundleAvailability.canApply)) {
    selectionChanged = app_.unbundleCompoundPath(unbundleTarget);
  }

  std::optional<svg::SVGElement> convertTextTarget;
  if (renderContextMenuHitElement_.has_value()) {
    const svg::SVGElement hitElement = *renderContextMenuHitElement_;
    const bool hitIsText =
        hitElement.withReadAccess([&hitElement](svg::DocumentReadAccess&, EntityHandle) {
          return hitElement.tagName().name == svg::SVGTextElement::Tag;
        });
    if (hitIsText) {
      convertTextTarget = hitElement;
    }
  }
  if (ImGui::MenuItem("Convert Text to Outlines", nullptr, false,
                      convertTextTarget.has_value() || selectionIsAllText())) {
    if (convertTextTarget.has_value()) {
      app_.setSelection(*convertTextTarget);
    }
    convertSelectedTextToOutlines();
    selectionChanged = true;
  }
  if (referenceHighlightSummary_.totalCount() > 1) {
    if (ImGui::MenuItem("Highlight Refs", nullptr, referenceHighlightActive_)) {
      referenceHighlightActive_ = !referenceHighlightActive_;
      applyReferenceHighlightPreview();
    }
  }
  if (ImGui::MenuItem("Show Source", nullptr, sourcePaneVisible_)) {
    setSourcePaneVisible(!sourcePaneVisible_);
  }
  if (ImGui::MenuItem("Source Focus Mode", nullptr, sourceFocusMode_)) {
    toggleSourceFocusMode();
  }

  if (selectionChanged) {
    referenceHighlightActive_ = false;
    referenceHighlightChipHovered_ = false;
    referenceHighlightSummary_ = ReferenceHighlightSummary{};
    lastReferenceHighlightSelection_.clear();
    updateSourceHoverPreview();
  }

  if (selectionChanged && !rendererBusy) {
    renderCoordinator_.refreshSelectionBoundsCache(app_);
    renderCoordinator_.requestSelectionGeometryRefresh();
    window_.wakeEventLoop();
  }

  ImGui::EndPopup();
}

void EditorShell::syncSelectionFromSourceCursorIfNeeded() {
  const bool sourceCursorNavigationActive =
      textEditor_.isFocused() || textEditor_.didMouseChangeCursorPosition();
  if (!textEditor_.isCursorPositionChanged() || !sourceCursorNavigationActive ||
      !app_.hasDocument() || textEditor_.isTextChanged() || textEditor_.hasSelection()) {
    return;
  }

  const std::string documentSource = CanonicalizeForTextEditor(app_.document().document().source());
  if (textEditor_.getText() != documentSource) {
    return;
  }

  std::optional<StyleFocus> styleFocus = styleFocusAtSourceCursor();
  if (styleFocus.has_value()) {
    applyStyleFocus(std::move(*styleFocus));
    window_.wakeEventLoop();
    return;
  }

  if (sourceFocusOriginatedInStyle_ && textEditor_.isCursorInsideFocusRange()) {
    return;
  }

  std::optional<svg::SVGElement> element =
      FindElementAtSourceCursor(app_.document().document(), textEditor_);
  if (!element.has_value()) {
    return;
  }

  if (app_.selectedElements().size() == 1u && app_.selectedElements().front() == *element) {
    sourceSelectionOriginatedInText_ = false;
    if (sourceFocusOriginatedInStyle_) {
      updateSourceFocusView(/*scrollToSelection=*/false);
      window_.wakeEventLoop();
    }
    return;
  }

  app_.setSelection(*element);
  sourceSelectionOriginatedInText_ = app_.selectedElements() != lastHighlightedSelection_;
  updateSourceFocusView(/*scrollToSelection=*/false);
  window_.wakeEventLoop();
}

void EditorShell::prepareFrame() {
  const ScopedHeapDelta inputHeapDelta(MemoryStage::AppInput);
  pollAuxiliaryPreviewResult();
  publishSampleThumbnailStats();
}

#ifndef __EMSCRIPTEN__
void EditorShell::snapshotReproFrame() {
  if (!reproRecorder_) {
    return;
  }

  // INVARIANT: Capture before widgets consume input. Record the resolved viewport each frame
  // so replay reproduces gestures such as native pinch that bypass ImGui's input events.
  const ViewportState& vp = interactionController_.viewport();
  repro::FrameContext frameContext;
  frameContext.viewport = repro::ReproViewport{
      .paneOriginX = vp.paneOrigin.x,
      .paneOriginY = vp.paneOrigin.y,
      .paneSizeW = vp.paneSize.x,
      .paneSizeH = vp.paneSize.y,
      .devicePixelRatio = vp.devicePixelRatio,
      .zoom = vp.zoom,
      .panDocX = vp.panDocPoint.x,
      .panDocY = vp.panDocPoint.y,
      .panScreenX = vp.panScreenPoint.x,
      .panScreenY = vp.panScreenPoint.y,
      .viewBoxX = vp.documentViewBox.topLeft.x,
      .viewBoxY = vp.documentViewBox.topLeft.y,
      .viewBoxW = vp.documentViewBox.size().x,
      .viewBoxH = vp.documentViewBox.size().y,
  };
  frameContext.wallClockDeltaSeconds = window_.lastWallClockDeltaSeconds();
  reproRecorder_->snapshotFrame(frameContext);
}
#endif

namespace {

struct MenuHistoryAvailability {
  bool canUndo;
  bool canRedo;
  bool canRevert;
};

MenuHistoryAvailability MenuHistoryForFocus(const EditorApp& app, const TextEditor& source,
                                            bool sourcePaneFocused) {
  return {
      .canUndo = sourcePaneFocused ? source.canUndo() : app.canUndo(),
      .canRedo = sourcePaneFocused ? source.canRedo() : app.canRedo(),
      .canRevert = app.hasDocument() && app.isDirty() && !app.cleanSourceText().empty(),
  };
}

}  // namespace

bool EditorShell::previewAllowsEditing(bool allowed) const {
  return !animationPreview_ && allowed;
}

void EditorShell::applyPreviewMenuState(MenuBarState& state) const {
  if (!animationPreview_) {
    return;
  }
  state.sourcePaneFocused = false;
  state.textToolEditing = false;
  state.inspectorTextInputFocused = false;
  state.canRevert = false;
  state.canUndo = false;
  state.canRedo = false;
  state.hasShapeSelection = false;
  state.hasShapeClipboard = false;
  state.hasTextSelection = false;
  state.canGroup = false;
  state.canUngroup = false;
  state.hasSelectableElements = false;
}

MenuBarState EditorShell::buildMenuBarState(bool compactUi) {
  const bool rendererIdle = !renderCoordinator_.renderWorker().isBusy();
  const bool sourcePaneFocused = !compactUi && sourcePaneVisible_ && textEditor_.isFocused();
  const MenuHistoryAvailability history = MenuHistoryForFocus(app_, textEditor_, sourcePaneFocused);
  MenuBarState state{
      .sourcePaneFocused = sourcePaneFocused,
      .textToolEditing = !sourcePaneFocused && activeTool_ == ToolId::Text && textTool_.isEditing(),
      .inspectorTextInputFocused = !sourcePaneFocused && ImGui::GetIO().WantTextInput,
      .canSave = options_.allowFileSystemActions && app_.hasDocument(),
      .canOpenSessionRecording = supportsSessionRecordingControls(),
      .canRevert = history.canRevert,
      .canUndo = history.canUndo,
      .canRedo = history.canRedo,
      .sourceFocusMode = sourceFocusMode_,
      .hasShapeSelection = app_.hasSelection(),
      .hasShapeClipboard = shapeClipboard_ != nullptr && shapeClipboard_->hasText(),
      .hasTextSelection = cachedSelectionIsAllText_,
      .canGroup = rendererIdle && app_.groupSelectionAvailability().canApply,
      .canUngroup = rendererIdle && app_.ungroupSelectionAvailability().canApply,
      .hasSelectableElements = cachedCanvasHasSelectableElements_,
      .canToggleTimeline = canToggleMotionTimeline(),
      .timelineOpen = editingMotionTimeline(),
      .showCompositorDebugPanel = showCompositorDebugPanel_,
      .compositorTileOverlay = compositorTileOverlay_,
      .geometryDebugOverlay = geometryDebugOverlay_,
      .perfOverlayMode = perfOverlayMode_,
      .compositedRenderingMode = compositedRenderingMode_,
      .panelLayoutLocked = dockLayoutLocked_,
  };
  applyPreviewMenuState(state);
  return state;
}

void EditorShell::renderMenuBarAndDialogs(bool compactUi) {
#ifdef __EMSCRIPTEN__
  applyBrowserOverlayStateRequest();
#endif
  const MenuBarState menuState = buildMenuBarState(compactUi);
  MenuBarActions menuActions;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (nativeMenu_ != nullptr) {
    nativeMenu_->update(menuState);
  }
#endif
  if (compactUi) {
    renderCompactTopBar();
  } else {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
    if (nativeMenu_ == nullptr) {
      menuActions = menuBarPresenter_.render(menuState, uiFontBold_);
    }
#else
    menuActions = menuBarPresenter_.render(menuState, uiFontBold_);
#endif
  }
  applyMenuActions(menuActions);

  serviceNativeDialogs();
  dialogPresenter_.render(
      [this](std::string_view path, std::string* error) { return tryOpenPath(path, error); },
      [this](std::string_view path, std::string* error) { return trySaveDialogPath(path, error); });
  renderSessionRecordingNotice();
  renderPasteError();
}

bool EditorShell::hasPendingMutationIdleWake() {
  return (!showSamplePicker_ || samplePresentationPending_) && app_.hasDocument() &&
         app_.document().hasPendingMutations() &&
         !renderCoordinator_.renderWorker().isBusyOrHasUnpolledResultWithIdleWake();
}

void EditorShell::queueIdleRenderRefreshIfNeeded() {
  const std::optional<float> canvasCommitWake = nextViewportRenderWakeSeconds();
  if (canvasCommitWake.has_value() && *canvasCommitWake <= 0.0f) {
    requestRenderAtEndOfFrame_ = true;
  }
  if (app_.hasDocument() && viewportInitialized_ && needsIdleDocumentRenderRefresh() &&
      !renderCoordinator_.renderWorker().isBusyOrHasUnpolledResult()) {
    requestRenderAtEndOfFrame_ = true;
  }
}

bool EditorShell::needsIdleDocumentRenderRefresh() {
  if (renderCoordinator_.presentationRefreshPending()) {
    return true;
  }
  if (showSamplePicker_ && !samplePresentationPending_) {
    return false;
  }
  return hasPendingCoordinatorPresentationWork() ||
         renderCoordinator_.needsOverviewInfillForViewport(
             app_, interactionController_.viewport().rasterViewport(),
             selectTool_.activeDragPreview().has_value(), &textures_);
}

bool EditorShell::hasPendingCoordinatorPresentationWork() const {
  const Vector2d paneSize = interactionController_.viewport().paneSize;
  if (paneSize.x <= 0.0 || paneSize.y <= 0.0) {
    return false;
  }
  if (renderCoordinator_.presentationRefreshPending()) {
    return true;
  }
  return !selectTool_.isDragging() &&
         (renderCoordinator_.frameRepairPending() ||
          renderCoordinator_.compositedPresentation().isWaitingForFullRender());
}

bool EditorShell::interactionWorkerBusyForStats() const {
  return renderCoordinator_.renderWorker().isBusyOrHasUnpolledResult();
}

bool EditorShell::hasPendingRenderWorkForIdleStats() const {
  if (requestRenderAtEndOfFrame_) {
    return true;
  }
  if (!app_.hasDocument() || (showSamplePicker_ && !samplePresentationPending_)) {
    return false;
  }
  if (app_.document().hasPendingMutations() ||
      renderCoordinator_.nextNothingToPresentRetryWakeSeconds().has_value()) {
    return true;
  }
  return viewportInitialized_ && !deferredRenderDeclinedThisFrame_ &&
         hasPendingCoordinatorPresentationWork();
}

void EditorShell::applyDeferredRenderRequest() {
  deferredRenderDeclinedThisFrame_ = false;
  queueIdleRenderRefreshIfNeeded();
  if (!requestRenderAtEndOfFrame_) {
    return;
  }

  if (renderCoordinator_.presentationRefreshPending() &&
      renderCoordinator_.renderWorker().isBusy()) {
    // INVARIANT: A renderer-setting change makes an outstanding result stale. Cancel it so
    // completion can wake the forced refresh without blocking the UI on the document guard.
    renderCoordinator_.renderWorker().cancelInFlight();
  }
  switch (internal::DeferredRenderActionForState(
      app_.hasDocument(), penDragFlushedThisFrame_,
      renderCoordinator_.renderWorker().isBusyOrHasUnpolledResultWithIdleWake())) {
    case internal::DeferredRenderAction::ClearRequest: requestRenderAtEndOfFrame_ = false; break;
    case internal::DeferredRenderAction::WakeForPenDrag:
      // INVARIANT: Submitting after a pen drag flush can block the next drag update on the
      // render worker. Keep the request pending and wake the host so rendering resumes on
      // the first frame without a flush, even when the pointer stops sending input.
      window_.wakeEventLoop();
      break;
    case internal::DeferredRenderAction::SubmitRender: {
      const bool hadCoordinatorWork = hasPendingCoordinatorPresentationWork();
      deferredRenderDeclinedThisFrame_ =
          !renderCoordinator_.maybeRequestRender(
              app_, selectTool_, interactionController_.viewport(), &textures_,
              /*supersedeInFlight=*/false, selectionChromeDetailForActiveTool(),
              isSelectionToolActive() && interactionController_.pendingClick().has_value()) &&
          hadCoordinatorWork;
      requestRenderAtEndOfFrame_ = false;
      break;
    }
    case internal::DeferredRenderAction::WaitForRendererCompletion:
      // INVARIANT: The worker completion callback owns the wake. Waking here would spin
      // the Wasm app thread at requestAnimationFrame cadence throughout rendering.
      break;
  }
}

void EditorShell::recordFrameTelemetry(
    const FrameCostBreakdown::MainFrame& mainFrameCost,
    const FrameCostBreakdown::DirectPresentation& directPresentationCost) {
  FrameCostBreakdown frameCost = renderCoordinator_.lastFrameCostBreakdown();
  const gui::EditorWindowFrameTiming& hostEndFrameTiming = window_.lastEndFrameTiming();
  frameCost.mainFrame = mainFrameCost;
  frameCost.hostFrame = FrameCostBreakdown::HostFrame{
      .beginFrameMs = window_.lastBeginFrameMs(),
      .previousEndFrameMs = hostEndFrameTiming.endFrameMs,
      .previousImguiRenderMs = hostEndFrameTiming.imguiRenderMs,
      .previousSurfaceAcquireMs = hostEndFrameTiming.surfaceAcquireMs,
      .previousUnderlayMs = hostEndFrameTiming.underlayMs,
      .previousImguiDrawMs = hostEndFrameTiming.imguiDrawMs,
      .previousDirectMs = hostEndFrameTiming.directMs,
      .previousReadbackMs = hostEndFrameTiming.readbackMs,
      .previousPresentMs = hostEndFrameTiming.presentMs,
      .previousImguiVertexCount = hostEndFrameTiming.imguiVertexCount,
  };
  frameCost.directPresentation = directPresentationCost;
  frameCost.overlay.drawMs = lastImmediateChromeDrawMs_;
  lastImmediateChromeDrawMs_ = 0.0;
  if (sourcePaneVisible_) {
    frameCost.sourceRopes = textEditor_.lastSourceRopeCost();
  }
  latestFrameCostForReadback_ = frameCost;
  interactionController_.frameHistory().setLatestFrameCost(frameCost);
  const PresentationResourceStats presentationResources = textures_.presentationResourceStats();
  interactionController_.frameHistory().setLatestMemorySample(
      MemorySampleFromPresentationResources(presentationResources));
  // INVARIANT: The app thread alone publishes page-visible stats, combining its memory
  // attribution with counters from the render thread.
  SetRetainedBytes(
      MemoryCategory::PresentationTiles,
      presentationResources.activeTileBytes + presentationResources.documentCompositeBytes);
  SetEntryCount(MemoryCategory::PresentationTiles,
                static_cast<std::uint64_t>(presentationResources.activeTileTextures));
  SetRetainedBytes(MemoryCategory::PresentationOverviewTiles,
                   presentationResources.overviewTileBytes);
  SetEntryCount(MemoryCategory::PresentationOverviewTiles,
                static_cast<std::uint64_t>(presentationResources.overviewTileTextures));
  SetRetainedBytes(MemoryCategory::PresentationRetired, presentationResources.pendingRetiredBytes +
                                                            presentationResources.agedRetiredBytes);
  SetEntryCount(MemoryCategory::PresentationRetired,
                static_cast<std::uint64_t>(presentationResources.pendingRetiredTextures +
                                           presentationResources.agedRetiredTextures));
  maybeLogFrameMissTelemetry(frameCost);
  maybeLogResourceDiagnostics(frameCost);
#ifdef __EMSCRIPTEN__
  const LayersPanel::ThumbnailRefreshStats& layerThumbnailStats =
      layersPanel_.thumbnailRefreshStats();
  std::size_t layerThumbnailBitmapCount = 0u;
  std::size_t layerThumbnailBitmapBytes = 0u;
  std::size_t layerThumbnailTextureSnapshotCount = 0u;
  for (const LayerTreeRow& row : layersPanel_.rows()) {
    const svg::RendererImage* thumbnail = layersPanel_.rowThumbnail(row.stableId);
    if (thumbnail == nullptr) {
      continue;
    }
    // INVARIANT: Measure CPU bitmap bytes without reading back GPU textures for telemetry.
    if (thumbnail->textureSnapshot() != nullptr) {
      ++layerThumbnailTextureSnapshotCount;
    } else {
      ++layerThumbnailBitmapCount;
      layerThumbnailBitmapBytes += thumbnail->bitmap().pixels.size();
    }
  }
  SetRetainedBytes(MemoryCategory::LayerThumbnails,
                   static_cast<std::uint64_t>(layerThumbnailBitmapBytes));
  SetEntryCount(MemoryCategory::LayerThumbnails,
                static_cast<std::uint64_t>(thumbnailTextures_.thumbnailTextureCount()));
  PublishLayerThumbnailStats(
      static_cast<double>(layerThumbnailStats.rowCount),
      static_cast<double>(layerThumbnailStats.renderedCount),
      static_cast<double>(layerThumbnailStats.reusedCount),
      static_cast<double>(layerThumbnailStats.deferredCount),
      static_cast<double>(layerThumbnailStats.skippedForCanvasInvalidationCount),
      static_cast<double>(layerThumbnailStats.snapshotRebuildCount),
      static_cast<double>(layerThumbnailBitmapCount),
      static_cast<double>(layerThumbnailBitmapBytes),
      static_cast<double>(layerThumbnailTextureSnapshotCount),
      static_cast<double>(thumbnailTextures_.thumbnailTextureCount()),
      static_cast<double>(layersPanel_.thumbnailRefreshCount()),
      static_cast<double>(layersPanel_.thumbnailRenderAttemptCount()),
      auxiliaryPreviewWorkPaused());
  PublishPresentationResourceStats(
      static_cast<double>(presentationResources.totalTrackedBytes),
      static_cast<double>(presentationResources.peakTrackedBytes),
      static_cast<double>(presentationResources.documentCompositeBytes),
      static_cast<double>(presentationResources.pendingRetiredBytes),
      static_cast<double>(presentationResources.agedRetiredBytes),
      static_cast<double>(presentationResources.activeTileTextures),
      static_cast<double>(presentationResources.overviewTileTextures),
      static_cast<double>(presentationResources.pendingRetiredTextures),
      static_cast<double>(presentationResources.agedRetiredTextures),
      static_cast<double>(presentationResources.retiredFrameCount),
      static_cast<double>(presentationResources.wgpuLifetimeTextureCreates),
      static_cast<double>(presentationResources.wgpuLifetimeBufferCreates));
  {
    const ImVec2 imguiMousePos = ImGui::GetIO().MousePos;
    const bool pointerValid = ImGui::IsMousePosValid(&imguiMousePos);
    PublishInteractionStats(
        static_cast<int>(app_.selectedElements().size()),
        interactionController_.pendingClick().has_value() ? 1 : 0,
        interactionWorkerBusyForStats() ? 1 : 0, selectTool_.isDragging() ? 1 : 0,
        selectTool_.dragHasVisualChange() ? 1 : 0,
        pointerValid ? static_cast<double>(imguiMousePos.x) : -1.0,
        pointerValid ? static_cast<double>(imguiMousePos.y) : -1.0,
        activeTool_ == ToolId::Eyedropper,
        renderCoordinator_.documentPixelCaptureFor(app_, interactionController_.viewport()) !=
            nullptr,
        renderCoordinator_.documentPixelCaptureUnavailable(), hasPendingRenderWorkForIdleStats(),
        renderCoordinator_.hasPendingViewportSettle());
  }
  publishEyedropperTestStateIfEnabled();
  {
    const ViewportState& viewport = interactionController_.viewport();
    const Box2d documentRect = viewport.imageScreenRect();
    const Vector2d documentSize = documentRect.size();
    PublishViewportStats(viewport.paneOrigin.x, viewport.paneOrigin.y, viewport.paneSize.x,
                         viewport.paneSize.y, documentRect.topLeft.x, documentRect.topLeft.y,
                         documentSize.x, documentSize.y, viewport.zoom,
                         static_cast<double>(renderCoordinator_.documentCanvasCommitTotal()),
                         static_cast<double>(renderCoordinator_.overviewInfillRenderTotal()));
    const auto presentation = renderCoordinator_.framePresentation();
    PublishFrameOverlayStats(
        compositorTileOverlay_, geometryDebugOverlay_,
        renderCoordinator_.immediateOverlaySnapshot().has_value(),
        app_.hasDocument() ? static_cast<double>(app_.document().currentFrameVersion()) : -1.0,
        static_cast<double>(renderCoordinator_.displayedDocVersionForDiagnostics()),
        presentation.get());
  }
  AccumulateFrameLoopPhaseCost(
      mainFrameCost.layoutMs, mainFrameCost.menusDialogsMs, mainFrameCost.sourcePaneMs,
      mainFrameCost.renderPaneMs, mainFrameCost.sidebarsMs, mainFrameCost.splittersMs,
      mainFrameCost.preparationMs + mainFrameCost.renderPollMs + mainFrameCost.documentFlushMs +
          mainFrameCost.overlayRefreshMs + mainFrameCost.documentSyncMs +
          mainFrameCost.shortcutsMs + mainFrameCost.endRenderRequestMs,
      frameCost.hostFrame.previousImguiRenderMs, frameCost.hostFrame.previousImguiDrawMs);
#endif
}

float EditorShell::menuBarHeightForFrame(bool compactUi) const {
  float height = compactUi ? adaptiveUiLayout_.topBarHeight : ImGui::GetFrameHeight();
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (!compactUi && nativeMenu_ != nullptr) {
    height = 0.0f;
  }
#endif
  return height;
}

void EditorShell::handleFrameShortcuts([[maybe_unused]] bool compactUi) {
  toolSessionKeyboardFrame_ = toolSessionOwnsKeyboard() ? ImGui::GetFrameCount() : -1;
  if (takeSessionEscape()) {
    return;
  }
  if (animationPreview_ && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
    setAnimationPreview(false);
  }
  bool nativeKeyEquivalentActivated = false;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (nativeMenu_ != nullptr) {
    const MenuBarState menuState = buildMenuBarState(compactUi);
    const NativeMenuMac::DrainResult activated = nativeMenu_->drain(menuState);
    nativeKeyEquivalentActivated = activated.hadKeyEquivalent;
    applyMenuActions(activated.actions);
  }
#endif
  if (!nativeKeyEquivalentActivated && !animationPreview_ &&
      !consumeMotionTimelineDeleteShortcut()) {
    handleGlobalShortcuts();
  }
}

void EditorShell::adoptPresentedSample() {
  if (samplePresentationPending_ && viewportInitialized_ && app_.hasDocument() &&
      renderCoordinator_.displayedDocVersionForDiagnostics() ==
          app_.document().currentFrameVersion()) {
    samplePresentationPending_ = false;
    showSamplePicker_ = false;
    sidebarSnapshotRefreshPending_ = true;
    // INVARIANT: Surface adoption may precede the idle frame that refreshes sidebars. Keep the
    // obligation after adoption so those panes cannot remain on the old sample.
    window_.wakeEventLoop();
  }
}

void EditorShell::flushIdleDocumentMutations() {
  if (!renderCoordinator_.renderWorker().isBusy()) {
    if (activeTool_ == ToolId::Pen) {
      penTool_.flushPendingDrag(app_);
    }
    if (app_.flushFrame()) {
      renderCoordinator_.invalidatePresentationAfterDocumentFlush(
          app_, app_.document().lastFlushResult());
      if (!selectTool_.isDragging()) {
        renderCoordinator_.refreshSelectionBoundsCache(app_);
      }
      // INVARIANT: Request matching pixels when queued UI edits flush. Exclude the welcome
      // placeholder, whose render can race the selected sample and expose the wrong viewport.
      requestRenderAtEndOfFrame_ = !showSamplePicker_ || samplePresentationPending_;
    }
  }
}

void EditorShell::refreshDocumentViewBoxCache() {
  if (!app_.hasDocument()) {
    documentViewBoxCacheDocument_.reset();
    documentViewBoxCache_.reset();
  } else {
    svg::SVGDocument& document = app_.document().document();
    const svg::SVGDocumentHandle documentHandle = document.handle();
    if (documentViewBoxCacheDocument_ != documentHandle) {
      documentViewBoxCacheDocument_ = documentHandle;
      documentViewBoxCache_.reset();
    }
    if (std::optional<Box2d> viewBox =
            ResolveDocumentViewBoxForFrame(document, renderCoordinator_.renderWorker().isBusy())) {
      documentViewBoxCache_ = *viewBox;
    }
  }
}

float EditorShell::motionTimelineDockHeight(float workspaceHeight) const {
  return editingMotionTimeline() && !contentOnlyCaptureThisFrame_
             ? std::min(motionDockHeight_, workspaceHeight * 0.47f)
             : 0.0f;
}

EditorShell::FramePaneLayout EditorShell::computeFramePaneLayout(const Vector2i& windowSize) {
#ifdef __EMSCRIPTEN__
  // clang-format off
  static const bool kPreferTouchInput =
      EM_ASM_INT({
        const hasTouchPoints = navigator.maxTouchPoints > 0;
        const hasCoarsePointer =
            window.matchMedia && window.matchMedia('(pointer: coarse)').matches;
        return hasTouchPoints || hasCoarsePointer ? 1 : 0;
      }) != 0;
  // clang-format on
#else
  constexpr bool kPreferTouchInput = false;
#endif
  adaptiveUiLayout_ = ComputeEditorAdaptiveUiLayout({
      .windowWidth = static_cast<float>(windowSize.x),
      .windowHeight = static_cast<float>(windowSize.y),
      .preferTouch = kPreferTouchInput,
  });
  const bool compactUi = adaptiveUiLayout_.compactTouch();
  sourcePaneRevealProgress_ = AdvanceSourcePaneRevealProgress(
      sourcePaneRevealProgress_, !compactUi && sourcePaneVisible_, ImGui::GetIO().DeltaTime);
  const float menuBarHeight = menuBarHeightForFrame(compactUi);
  const ViewportState& viewport = interactionController_.viewport();
  const float recordingToolbarHeight =
      sessionRecordingToolbarOpen_ && viewport.imageScreenRect().topLeft.y - viewport.paneOrigin.y <
                                          kSessionRecordingToolbarHeight
          ? kSessionRecordingToolbarHeight
          : 0.0f;
  const float paneOriginY = menuBarHeight + recordingToolbarHeight;
  const float workspaceHeight = std::max(0.0f, static_cast<float>(windowSize.y) - paneOriginY);
  const float paneHeight = workspaceHeight - motionTimelineDockHeight(workspaceHeight);
  motionDockTop_ = paneOriginY + paneHeight;
  const EditorMainPaneLayout mainPaneLayout = ComputeEditorMainPaneLayout({
      .windowWidth = static_cast<float>(windowSize.x),
      .sourcePaneVisible = !compactUi && sourcePaneVisible_,
      .sourcePaneWidth = sourcePaneWidth_,
      .sourcePaneRevealProgress = compactUi ? 0.0f : sourcePaneRevealProgress_,
      .minSourcePaneWidth = kMinSourcePaneWidth,
      .maxSourcePaneWidth = kMaxSourcePaneWidth,
      .sourcePaneRailWidth = compactUi ? 0.0f : kSourcePaneRevealHandleWidth,
      .rightPaneWidth = rightPaneWidth_,
      .rightPaneVisible = !compactUi,
      .minRightPaneWidth = kMinRightPaneWidth,
      .maxRightPaneWidth = kMaxRightPaneWidth,
      .minRenderPaneWidth = kMinRightPaneWidth,
  });
  if (!compactUi) {
    rightPaneWidth_ = mainPaneLayout.rightPaneWidth;
  }
  return {compactUi, paneOriginY, paneHeight, mainPaneLayout, recordingToolbarHeight};
}

void EditorShell::layoutDockViewport(const FramePaneLayout& layout, const Vector2i& windowSize) {
  const auto& mainPaneLayout = layout.panes;
  const bool compactUi = layout.compact;
  const float paneOriginY = layout.originY;
  const float paneHeight = layout.height;
  const float dockHostX = mainPaneLayout.renderPaneX;
  const float dockHostWidth = std::max(0.0f, static_cast<float>(windowSize.x) - dockHostX);

  renderDockSpaceHost(dockHostX, paneOriginY, dockHostWidth, paneHeight);

  // INVARIANT: Prime viewport geometry before global shortcuts that use pointer coordinates.
  // The render pane replaces this estimate with its actual content bounds later in the frame.
  Vector2d renderPaneOrigin(dockHostX, paneOriginY);
  Vector2d renderPaneSize(dockHostWidth, paneHeight);
  const ImGuiID activeDockspaceId = compactUi ? EditorCompactDockSpaceId() : EditorDockSpaceId();
  if (const ImGuiDockNode* centralNode = ImGui::DockBuilderGetCentralNode(activeDockspaceId)) {
    if (centralNode->Size.x > 0.0f && centralNode->Size.y > 0.0f) {
      renderPaneOrigin = Vector2d(centralNode->Pos.x, centralNode->Pos.y);
      renderPaneSize = Vector2d(centralNode->Size.x, centralNode->Size.y);
    }
  }
  const std::optional<Box2d> documentViewBox =
      app_.hasDocument()
          ? ResolveDocumentViewBoxForFrame(app_.document().document(),
                                           renderCoordinator_.renderWorker().isBusy())
          : std::nullopt;
  interactionController_.updatePaneLayout(renderPaneOrigin, renderPaneSize, documentViewBox,
                                          /*preservePaneCenterDocumentPoint=*/true);
}

void EditorShell::openRequestedMotionTimeline() {
  if (options_.showTimeline && app_.hasDocument() && !showSamplePicker_) {
    openMotionTimeline();
    options_.showTimeline = false;
  }
}

void EditorShell::applyWorkspacePanelActions(const MenuBarActions& menuActions) {
  if (menuActions.toggleTimeline) {
    toggleMotionTimeline();
  }
  if (menuActions.toggleSourceFocusMode) {
    toggleSourceFocusMode();
  }
}

void EditorShell::runFrame() {
  initializeDeferredNativeCursors();
  publishEmbeddedIconFirstPresentationStats();
  selectionFlyoutWakeSeconds_.reset();
  const EditorFrameKind frameKind = std::exchange(nextFrameKind_, EditorFrameKind::Scheduled);
  ZoneScopedN("EditorShell::runFrame");
  const ScopedHeapDelta uiFrameHeapDelta(MemoryStage::AppUiFrame);
  ++frameTelemetryFrame_;
  sessionControlsSvg_.clear();
  renderCoordinator_.beginFrameCostTracking();
  FrameCostBreakdown::MainFrame mainFrameCost;
  const FrameCostBreakdown::DirectPresentation directPresentationCost = lastDirectPresentationCost_;
  lastDirectPresentationCost_ = FrameCostBreakdown::DirectPresentation{};
  auto phaseStart = std::chrono::steady_clock::now();
  const auto markPhase = [&](double& destination) {
    const auto now = std::chrono::steady_clock::now();
    destination += std::chrono::duration<double, std::milli>(now - phaseStart).count();
    phaseStart = now;
  };
#ifndef __EMSCRIPTEN__
  contentOnlyCaptureThisFrame_ = contentOnlyCaptureForNextFrame_;
  contentOnlyCaptureForNextFrame_ = false;
#endif
  textures_.advancePresentationFrame();
  thumbnailTextures_.advancePresentationFrame();
  sampleThumbnailTextures_.advancePresentationFrame();
  gradientRampTextures_.advancePresentationFrame();
  compositorDebugPanel_.advancePresentationFrame();
  pollAuxiliaryPreviewResult();
#ifndef __EMSCRIPTEN__
  snapshotReproFrame();
#endif
  const float frameDeltaMs = window_.lastWallClockDeltaSeconds() * 1000.0f;
  interactionController_.noteFrameDelta(frameDeltaMs);

  // INVARIANT: Chrome fades do not need a new DOM geometry capture.
  selectTool_.tickLockedRejectionFlash(ImGui::GetIO().DeltaTime);
  const std::optional<SelectTool::LockedRejectionFlash> lockedRejectionFlash =
      selectTool_.lockedRejectionFlash();
  renderCoordinator_.setLockedRejectionFlash(lockedRejectionFlash);
  if (lockedRejectionFlash.has_value()) {
    window_.wakeEventLoop();
  }

  updateWindowTitle();
  markPhase(mainFrameCost.preparationMs);

  std::optional<std::uint64_t> admissionSequence;
  std::optional<std::uint64_t> producerGeneration;
#ifdef DONNER_EDITOR_WGPU
  admissionSequence = window_.presentationAdmissionSequence();
  producerGeneration = window_.presentationProducerGeneration();
#endif
  renderCoordinator_.pollRenderResult(app_, interactionController_.viewport(), textures_,
                                      &interactionController_.frameHistory(), admissionSequence,
                                      producerGeneration);
  applyPendingHistoryActions();
  adoptCatalogFontResources();
  adoptPresentedSample();
  markPhase(mainFrameCost.renderPollMs);

  applyPendingMotionKey();
  flushIdleDocumentMutations();
  processPendingSampleLoad();
  resetAnimationClockIfStale();
  const bool documentUiSnapshotRendererBusy = renderCoordinator_.renderWorker().isBusy();
  cachedCanvasHasSelectableElements_ = internal::ResolveCachedDocumentBoolForFrame(
      documentUiSnapshotRendererBusy, cachedCanvasHasSelectableElements_,
      [this] { return canvasHasSelectableElements(); });
  cachedSelectionIsAllText_ = internal::ResolveCachedDocumentBoolForFrame(
      documentUiSnapshotRendererBusy, cachedSelectionIsAllText_,
      [this] { return selectionIsAllText(); });
  markPhase(mainFrameCost.documentFlushMs);

  markPhase(mainFrameCost.overlayRefreshMs);

  documentSyncController_.syncParseErrorMarkers(app_, textEditor_);
  applyPendingWritebacksWhenRendererIdle(documentUiSnapshotRendererBusy);
  markPhase(mainFrameCost.documentSyncMs);

  refreshDocumentViewBoxCache();
  const Vector2i windowSize = window_.windowSize();
  lastFullFrameWindowSize_ = windowSize;
  openRequestedMotionTimeline();
  const FramePaneLayout frameLayout = computeFramePaneLayout(windowSize);
  const auto& mainPaneLayout = frameLayout.panes;
  const bool compactUi = frameLayout.compact;
  const float paneOriginY = frameLayout.originY;
  const float paneHeight = frameLayout.height;
  layoutDockViewport(frameLayout, windowSize);
  markPhase(mainFrameCost.layoutMs);

  handleFrameShortcuts(compactUi);
  markPhase(mainFrameCost.shortcutsMs);

  visibleFontPreviewFamilies_.clear();
  visibleSamplePreviewIndices_.clear();
  renderMenuBarAndDialogs(compactUi);
  markPhase(mainFrameCost.menusDialogsMs);

  std::ignore = highlightSelectionSourceIfNeeded();
  textEditor_.setHandleKeyboardInputs(!animationPreview_);
  textEditor_.setHandleMouseInputs(!animationPreview_);
  if (!compactUi && mainPaneLayout.sourcePaneWidth > 0.0f) {
    ImGui::BeginDisabled(animationPreview_);
    renderSourcePane(mainPaneLayout.sourcePaneX, paneOriginY, paneHeight,
                     mainPaneLayout.sourcePaneWidth, codeFont_);
    ImGui::EndDisabled();
  }
  markPhase(mainFrameCost.sourcePaneMs);
  // INVARIANT: Disable ImGui window scrolling so in-pane chrome stays fixed. Document zoom
  // and pan are driven by the canvas controls.
  renderRenderPane(ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBackground |
                   ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
  markPhase(mainFrameCost.renderPaneMs);
  renderAnimationModePanel();
  renderPreviewTransport();
  renderMotionTimeline();
  renderFrameSidebars();
  if (highlightSelectionSourceIfNeeded()) {
    window_.wakeEventLoop();
  }
  markPhase(mainFrameCost.sidebarsMs);
  if (!compactUi) {
    renderSourcePaneSplitter(static_cast<float>(windowSize.x), paneOriginY, paneHeight,
                             mainPaneLayout.renderPaneX);
  }
  if (!contentOnlyCaptureThisFrame_ && showSamplePicker_) {
    renderSamplePicker(ImVec2(0.0f, paneOriginY),
                       ImVec2(static_cast<float>(windowSize.x), paneHeight));
  }
  if (sessionRecordingToolbarOpen_) {
    renderSessionRecordingToolbar(paneOriginY - frameLayout.recordingToolbarHeight);
  }
  markPhase(mainFrameCost.splittersMs);
  requestSessionFrame();
  updateVisiblePreviewTasks();
  adoptCatalogFontResources();
  const double animationNow = AnimationPreviewClockSeconds();
  applyPreviewPointerInput(animationNow);
  if (const auto url = std::exchange(pendingPreviewWebUrl_, std::nullopt)) {
    std::ignore = LaunchPreviewWebUrl(*url);
  }
  advanceAnimationPreview(animationNow, frameKind);
  applyDeferredRenderRequest();
  advanceVisiblePreviews();
  renderCoordinator_.renderWorker().runIdleWork(std::chrono::milliseconds(4));
  penDragFlushedThisFrame_ = false;
  markPhase(mainFrameCost.endRenderRequestMs);
  recordFrameTelemetry(mainFrameCost, directPresentationCost);
#ifndef __EMSCRIPTEN__
  previousFrameWasContentOnlyCapture_ = contentOnlyCaptureThisFrame_;
  contentOnlyCaptureThisFrame_ = false;
#endif
}

namespace internal {

namespace {

/// Format \p value with thousands separators, e.g. "8,192".
std::string WithThousandsSeparators(std::size_t value) {
  std::string text = std::to_string(value);
  for (std::size_t i = text.size(); i > 3; i -= 3) {
    text.insert(i - 3, ",");
  }
  return text;
}

}  // namespace

DocumentLoadFailureNotice DocumentLoadFailureNoticeFor(std::string_view reason,
                                                       std::optional<std::size_t> line) {
  if (reason == "Maximum element count exceeded") {
    // INVARIANT: The notice must describe the parser's node limit, which also counts comments
    // and non-whitespace text runs.
    std::string detail = "The editor loads up to " +
                         WithThousandsSeparators(EditorParseOptions().maximumTreeNodes) +
                         " elements, text runs and comments";
    detail += line.has_value() ? ", and this file passes that limit at line " +
                                     WithThousandsSeparators(*line) + "."
                               : ".";
    return {.title = "This document is too large to open", .detail = std::move(detail)};
  }
  std::string detail(reason.empty() ? std::string_view("The SVG could not be parsed") : reason);
  if (line.has_value()) {
    detail += " on line " + WithThousandsSeparators(*line);
  }
  if (!detail.ends_with('.')) {
    detail += '.';
  }
  return {.title = "This document could not be opened", .detail = std::move(detail)};
}

std::string_view TextToolHintLabel(bool isEditing, bool isDraggingBox, bool touchPreferred) {
  if (isEditing || isDraggingBox) {
    return {};
  }
  return touchPreferred ? "Double-tap to place text. Drag to draw a text box."
                        : "Double-click to place text. Drag to draw a text box.";
}

bool XrayPointerMoved(const Vector2d& start, const Vector2d& current, double pixelsPerDocUnit) {
  if (pixelsPerDocUnit <= 0.0) {
    return current != start;
  }
  const double threshold = kXrayDragThresholdScreenPx / pixelsPerDocUnit;
  return (current - start).lengthSquared() >= threshold * threshold;
}

}  // namespace internal

}  // namespace donner::editor
