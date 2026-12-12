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
#ifndef __EMSCRIPTEN__
#include "donner/editor/repro/ReplayResourceBudget.h"
#include "donner/editor/repro/ReproFile.h"
#include "donner/editor/repro/ReproRecorder.h"
#endif
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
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

std::vector<Box2d> ComposeEditingFocusBounds(std::span<const std::optional<Box2d>> stationary,
                                             std::span<const Box2d> selection) {
  std::vector<Box2d> result;
  const std::size_t count = std::min(stationary.size(), selection.size());
  result.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    result.push_back(stationary[i] ? Box2d::Union(*stationary[i], selection[i]) : selection[i]);
  }
  return result;
}

std::optional<Box2d> FocusedUseHandleBounds(std::span<const Box2d> idleSelectionBounds,
                                            std::span<const Box2d> projectedOccurrenceBounds) {
  if (!projectedOccurrenceBounds.empty()) {
    return projectedOccurrenceBounds.front();
  }
  return idleSelectionBounds.empty()
             ? std::nullopt
             : std::make_optional(CombinedSelectionBounds(idleSelectionBounds));
}

namespace {

double AnimationPreviewClockSeconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

thread_local std::string gIsolatedReplayClipboard;

bool CanAttemptSelectedRedrag(bool selectToolActive, bool cacheMatchesSelection,
                              const MouseModifiers& modifiers,
                              SelectionTransformHandleIntent handleIntent) {
  return selectToolActive && cacheMatchesSelection && !modifiers.shift && !modifiers.doubleClick &&
         handleIntent.kind == SelectionTransformHandleKind::None;
}

bool IsOccludedSelectedBoundsPress(const Vector2d& documentPoint,
                                   std::span<const Box2d> selectionBoundsDoc,
                                   std::span<const Box2d> occludingBoundsDoc,
                                   double pixelsPerDocUnit, bool redragEligible) {
  if (!redragEligible || selectionBoundsDoc.size() != 1u) {
    return false;
  }
  const double hitSlopDoc = pixelsPerDocUnit > 0.0 ? 2.0 / pixelsPerDocUnit : 0.0;
  if (!selectionBoundsDoc.front().inflatedBy(hitSlopDoc).contains(documentPoint)) {
    return false;
  }
  return std::ranges::any_of(occludingBoundsDoc,
                             [&](const Box2d& bounds) { return bounds.contains(documentPoint); });
}

const char* GetIsolatedReplayClipboard(ImGuiContext*) {
  return gIsolatedReplayClipboard.c_str();
}

void SetIsolatedReplayClipboard(ImGuiContext*, const char* text) {
  gIsolatedReplayClipboard = text != nullptr ? text : "";
}

void SetCanvasZoomShortcuts(MenuBarActions& actions, bool legacy, bool pressedZero,
                            bool pressedOne) {
  actions.zoomToFit = pressedZero && !legacy;
  actions.actualSize = legacy ? pressedZero : pressedOne;
}

bool ShouldRequestFileAction(bool allowed, bool requested) {
  return allowed && requested;
}

bool ShouldRequestOpenShortcut(bool allowed, bool anyPopupOpen, bool command, bool shift,
                               bool keyPressed) {
  return allowed && !anyPopupOpen && command && !shift && keyPressed;
}

bool ShouldRequestSaveShortcut(bool allowed, bool anyPopupOpen, bool command, bool keyPressed) {
  return allowed && !anyPopupOpen && command && keyPressed;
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

bool BrowserOverlayControlEnabledForTesting() {
  // clang-format off
  return MAIN_THREAD_EM_ASM_INT({
           return new URLSearchParams(window.location.search).get('testControl') == 'overlay';
         }) != 0;
  // clang-format on
}

bool BrowserEyedropperControlEnabledForTesting() {
  // clang-format off
  static const bool enabled = MAIN_THREAD_EM_ASM_INT({
                                return new URLSearchParams(window.location.search)
                                           .get('testControl') == 'eyedropper';
                              }) != 0;
  // clang-format on
  return enabled;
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
  // Published every frame, so the post must not wait for the main thread: the main thread may
  // itself be waiting on this canvas-owning pthread (a canvas snapshot). The strings are
  // malloc-allocated copies that the main thread frees after reading.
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
  // Fire-and-forget like PublishEyedropperTestState: published every frame by the canvas owner.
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

// The app runs on a pthread in the browser build, where `window` and
// `document` do not exist; every publish below proxies to the browser main
// thread. Fire-and-forget: none of these are read back by the app.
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

void PublishSampleThumbnailStats(int requested, int started, int completed, int rendered, int ready,
                                 int pending, int active, int resultReady,
                                 int foregroundHandoffWaits, int firstAttemptCompleted,
                                 int offscreenRendererConstructionStarts,
                                 int offscreenRendererConstructionBlocked, int drained,
                                 int readbackCount, int fontPreviewObligations) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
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
        for (let published = Number(previous['ready'] || 0); published < $4; ++published) {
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
          'ready' : $4,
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
      requested, started, completed, rendered, ready, pending, active, resultReady,
      foregroundHandoffWaits, firstAttemptCompleted, offscreenRendererConstructionStarts,
      offscreenRendererConstructionBlocked, drained, readbackCount, fontPreviewObligations);
  // clang-format on
}

void PublishInteractionStats(int selectedCount, int pendingClick, int workerBusy, int dragging,
                             int dragHasVisualChange, double pointerX, double pointerY,
                             int eyedropperArmed, int eyedropperReady, int eyedropperUnavailable,
                             bool renderRequestPending, bool viewportSettlePending) {
  // `pointerX`/`pointerY` is the pointer position this frame's input processing
  // actually used, in page CSS pixels. A DOM mouse move reaches the app thread
  // through the proxying queue, so under load a press can be dispatched before
  // its aiming move has been applied and is then hit-tested at the previous
  // pointer position. Publishing the applied position lets a browser probe
  // hold its press until the editor has the pointer where the press will land.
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

/**
 * Publish the render pane's screen geometry and the presented document's place
 * inside it.
 *
 * The browser suites need this because the single-canvas presenter left them
 * with no DOM handle on either one: the canvas is the whole window, so its box
 * describes the editor, not the pane and not the document. Without this a
 * pixel probe cannot tell the document's pixels from the surrounding editor
 * chrome, and a suite that samples the whole canvas measures the chrome - which
 * is exactly how a pinch-parity check came to compare two carousel layouts.
 *
 * Both rectangles are in the same CSS-pixel screen space the page's own pointer
 * coordinates use, so a test can map a document coordinate onto the viewport
 * with `documentX + documentWidth * (x / viewBoxWidth)`.
 */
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

// Accumulate this frame's UI-phase costs into the main-loop probe published by `main.cc`. The
// perf lane divides each total by `renderedFrames` to attribute the per-frame UI cost to the
// stage that owns it, which is how the immediate-mode submission cost of the sidebars and the
// render pane is separated from the non-UI phases of `runFrame`.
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

#endif

namespace internal {

bool DeferSourceFocusWhileAwaitingEdits(TextEditor& textEditor, bool focusEnabled) {
  if (!focusEnabled) {
    textEditor.clearFocusPartition();
  }
  return focusEnabled;
}

constexpr float kMinSourcePaneWidth = 240.0f;
constexpr float kMaxSourcePaneWidth = 900.0f;
constexpr float kSourcePaneSplitterThickness = 6.0f;
constexpr float kSourcePaneRevealHandleWidth = 32.0f;
constexpr float kSourcePaneCollapseThreshold = kMinSourcePaneWidth;
constexpr float kKeyboardZoomStep = 1.5f;
constexpr float kMinRightPaneWidth = 220.0f;
constexpr float kMaxRightPaneWidth = 900.0f;
/// Blank document created by File > New and the sample picker's "New SVG".
constexpr std::string_view kNewDocumentSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400" viewBox="0 0 640 400"/>)";
#ifdef __EMSCRIPTEN__
// emscripten-glfw normalizes every DOM_DELTA_PIXEL wheel at 100 px per scroll
// unit, where desktop GLFW scales precise trackpad deltas at 10 px per unit.
// This keeps pan 1:1 with finger travel on both; it also moves macOS mouse
// wheel pan from 4 px to 40 px per notch, which matches native browser scroll.
constexpr double kTrackpadPanPixelsPerScrollUnit = 100.0;
#else
constexpr double kTrackpadPanPixelsPerScrollUnit = 10.0;
#endif
// `kWheelZoomStep` intentionally has no definition here: it is shared policy
// owned by `donner/editor/PinchZoomPolicy.h` (enclosing `donner::editor`
// namespace) so the desktop pinch monitor, the browser pinch bridge, and this
// shell can never drift apart. Unqualified uses below resolve to it.
constexpr char kXrayPopup[] = "Objects under pointer##xray";
constexpr double kXrayHoldSeconds = 0.35;
constexpr ImU32 kXrayGreen = IM_COL32(83, 249, 147, 255);
constexpr double kXrayDragThresholdScreenPx = 2.0;
constexpr double kSelectMarqueeHoldDelaySeconds = 0.20;
constexpr int kMaxSaveSyncFlushPasses = 4;
constexpr float kSelectionSizeChipPaddingX = 6.0f;
constexpr float kSelectionSizeChipPaddingY = 3.0f;
constexpr float kSelectionSizeChipRadius = 5.0f;

std::string PaintServerForDiagnostics(const svg::PaintServer& paint) {
  std::ostringstream stream;
  stream << paint;
  return stream.str();
}

constexpr float kSelectionSizeChipGapFromAabb = 4.0f;
constexpr float kSelectionSizeChipMinFontSize = 13.0f;
constexpr float kSelectionSizeChipFontStepDown = 2.0f;
constexpr double kRadiansToDegrees = 180.0 / 3.14159265358979323846;
constexpr float kReferenceChipPaddingX = 8.0f;
constexpr float kReferenceChipPaddingY = 5.0f;
constexpr float kReferenceChipRadius = 6.0f;
constexpr float kReferenceChipGapFromAabb = 30.0f;
constexpr float kReferenceChipMinFontSize = 15.0f;
constexpr float kToolPalettePaintWidgetHeight = 44.0f;
constexpr float kToolPaletteGap = 4.0f;
constexpr float kToolPalettePadding = 8.0f;
constexpr float kToolPalettePaintWidgetWidth = 120.0f;
constexpr float kToolPaletteTopInset = 12.0f;
constexpr float kCanvasZoomPaddingX = 8.0f;
constexpr float kCanvasZoomPaddingY = 4.0f;
constexpr float kCanvasZoomInset = 12.0f;
/// Space kept between a fitted document and the canvas edges, in logical pixels.
constexpr double kCanvasFitMarginPx = 40.0;
/// Space kept between a fitted document and the floating tool palette, in logical pixels.
constexpr double kCanvasFitToolPaletteGapPx = 16.0;
/// ImGui popup identifier for the canvas zoom control's menu.
constexpr const char* kCanvasZoomMenuId = "##canvas_zoom_menu";
constexpr std::string_view kRenderPaneContextMenuName = "Render Context Menu";

// Non-ASCII chrome glyphs, from `kEditorSymbolCodepoints` so the atlas can
// never drift from what the chrome draws. ImGui wants ascending ranges
// terminated by a zero.
constexpr ImWchar kEditorSymbolGlyphRanges[] = {
    static_cast<ImWchar>(kEditorSymbolCodepoints[0]),
    static_cast<ImWchar>(kEditorSymbolCodepoints[0]),
    static_cast<ImWchar>(kEditorSymbolCodepoints[1]),
    static_cast<ImWchar>(kEditorSymbolCodepoints[1]),
    0,
};
static_assert(kEditorSymbolCodepoints.size() == 2u,
              "kEditorSymbolGlyphRanges enumerates the symbol codepoints by hand");
static_assert(kEditorSymbolCodepoints[0] < kEditorSymbolCodepoints[1],
              "ImGui glyph ranges must be ascending");

constexpr ImWchar kEditorGlyphRanges[] = {
    0x0020,
    0x00ff,  // Basic Latin + Latin Supplement.
    kEditorSymbolGlyphRanges[0],
    kEditorSymbolGlyphRanges[1],
    kEditorSymbolGlyphRanges[2],
    kEditorSymbolGlyphRanges[3],
    0,
};

constexpr int kFontPreviewWidth = 196;
constexpr int kFontPreviewHeight = 24;

std::string EscapeXmlText(std::string_view text) {
  std::string escaped;
  escaped.reserve(text.size());
  for (char c : text) {
    switch (c) {
      case '&': escaped += "&amp;"; break;
      case '<': escaped += "&lt;"; break;
      case '>': escaped += "&gt;"; break;
      case '"': escaped += "&quot;"; break;
      case '\'': escaped += "&apos;"; break;
      default: escaped.push_back(c); break;
    }
  }
  return escaped;
}

std::string FontPreviewSvg(std::string_view family) {
  const std::string escaped = EscapeXmlText(family);
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 196 24\">"
         "<text x=\"1\" y=\"18\" font-family=\"" +
         escaped + "\" font-size=\"16\" fill=\"#fff\">" + escaped + "</text></svg>";
}

std::uint64_t FontPreviewKey(std::string_view family) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : family) {
    hash ^= static_cast<unsigned char>(StringUtils::ToLowerAscii(static_cast<char>(c)));
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::string PersistentFontIdentity(const svg::FontFaceAvailability& availability) {
  if (availability.contentId.empty()) {
    return {};
  }
  return availability.contentId + ":" + std::to_string(availability.contentGeneration);
}

bool ResourceDiagnosticsEnabled() {
  return std::getenv("DONNER_EDITOR_RESOURCE_LOG") != nullptr;
}

bool FrameMissTelemetryEnabled() {
  const char* value = std::getenv("DONNER_EDITOR_FRAME_MISS_LOG");
  if (value == nullptr) {
    return ResourceDiagnosticsEnabled();
  }

  const std::string_view valueView(value);
  return valueView != "0" && valueView != "false";
}

bool FrameMissTelemetryTargetIsStderr(std::string_view target) {
  return target.empty() || target == "1" || target == "true" || target == "stderr";
}

std::uint64_t MegabytesRoundedUp(std::uint64_t bytes) {
  constexpr std::uint64_t kBytesPerMiB = 1024u * 1024u;
  return (bytes + kBytesPerMiB - 1u) / kBytesPerMiB;
}

FrameMemorySample MemorySampleFromPresentationResources(
    const PresentationResourceStats& resources) {
  return FrameMemorySample{
      .activeTileBytes = resources.activeTileBytes,
      .overviewTileBytes = resources.overviewTileBytes,
      .retiredBytes = resources.pendingRetiredBytes + resources.agedRetiredBytes,
      .totalTrackedBytes = resources.totalTrackedBytes,
      .peakTrackedBytes = resources.peakTrackedBytes,
      .wgpuLifetimeTextureCreates = resources.wgpuLifetimeTextureCreates,
      .wgpuLifetimeBufferCreates = resources.wgpuLifetimeBufferCreates,
  };
}

FrameMissResourceTelemetry FrameMissTelemetryFromPresentationResources(
    const PresentationResourceStats& resources) {
  return FrameMissResourceTelemetry{
      .activeTileBytes = resources.activeTileBytes,
      .overviewTileBytes = resources.overviewTileBytes,
      .retiredBytes = resources.pendingRetiredBytes + resources.agedRetiredBytes,
      .totalTrackedBytes = resources.totalTrackedBytes,
      .peakTrackedBytes = resources.peakTrackedBytes,
      .wgpuLifetimeTextureCreates = resources.wgpuLifetimeTextureCreates,
      .wgpuLifetimeBufferCreates = resources.wgpuLifetimeBufferCreates,
  };
}

PenCursorHint PenCursorHintForIntent(PenHoverIntent intent) {
  switch (intent) {
    case PenHoverIntent::ClosePath: return PenCursorHint::Close;
    case PenHoverIntent::InsertAnchor: return PenCursorHint::Add;
    case PenHoverIntent::DragAnchor:
    case PenHoverIntent::PlaceAnchor: break;
  }
  return PenCursorHint::Base;
}

ImGuiMouseCursor CursorForTransformHandleIntent(const SelectionTransformHandleIntent& intent) {
  if (intent.kind == SelectionTransformHandleKind::Rotate) {
    return ImGuiMouseCursor_ResizeAll;
  }

  if (intent.kind != SelectionTransformHandleKind::Resize) {
    return ImGuiMouseCursor_Arrow;
  }

  switch (intent.corner) {
    case SelectionTransformCorner::TopLeft:
    case SelectionTransformCorner::BottomRight: return ImGuiMouseCursor_ResizeNWSE;
    case SelectionTransformCorner::TopRight:
    case SelectionTransformCorner::BottomLeft: return ImGuiMouseCursor_ResizeNESW;
  }
  return ImGuiMouseCursor_ResizeAll;
}

void SetImGuiOsCursorManagementEnabled(bool enabled) {
  ImGuiIO& io = ImGui::GetIO();
  if (enabled) {
    io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
  } else {
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
  }
}

bool ContainsScreenPoint(const Box2d& rect, const ImVec2& point) {
  return point.x >= rect.topLeft.x && point.x <= rect.bottomRight.x && point.y >= rect.topLeft.y &&
         point.y <= rect.bottomRight.y;
}

std::optional<Box2d> TextFormatBarScreenRect(const ImVec2& paneOrigin, const ImVec2& contentRegion,
                                             const Box2d& toolPaletteRect, bool visible,
                                             float barHeight) {
  if (!visible) {
    return std::nullopt;
  }

  constexpr float kHorizontalInset = 8.0f;
  const float maxWidth = std::max(0.0f, contentRegion.x - 2.0f * kHorizontalInset);
  const float barWidth = std::min(TextFormatBarPresenter::PreferredWidth(), maxWidth);
  if (barWidth <= 0.0f || barHeight <= 0.0f) {
    return std::nullopt;
  }

  const float idealX =
      static_cast<float>((toolPaletteRect.topLeft.x + toolPaletteRect.bottomRight.x) * 0.5) -
      barWidth * 0.5f;
  const float minX = paneOrigin.x + kHorizontalInset;
  const float maxX = paneOrigin.x + contentRegion.x - kHorizontalInset - barWidth;
  const float barX = std::clamp(idealX, minX, std::max(minX, maxX));
  const float barY = static_cast<float>(toolPaletteRect.bottomRight.y) + 8.0f;
  return Box2d::FromXYWH(barX, barY, barWidth, barHeight);
}

std::string CompactElementId(const svg::SVGElement& element) {
  std::string name = element.id().str();
  if (name.size() > 40) {
    std::size_t limit = 40;
    while ((static_cast<unsigned char>(name[limit]) & 0xc0) == 0x80) {
      --limit;
    }
    name.resize(limit);
    name += "...";
  }
  return name;
}

IsolationTrail EditingScopeTrail(const EditorApp& app) {
  if (!app.editingScope()) {
    return {};
  }
  const auto& scope = *app.editingScope();
  auto name = CompactElementId(scope);
  if (app.editingUseDefinition()) {
    const auto instance = CompactElementId(*app.focusedUse());
    return {instance.empty() ? "Instance" : "Instance " + instance,
            name.empty() ? "Definition" : "Definition " + name};
  }
  const auto parent = scope.parentElement();
  std::string context = parent ? CompactElementId(*parent) : "";
  if (context.empty()) {
    context = parent && parent->tryType() == svg::ElementType::G ? "Group" : "Artwork";
  }
  return {std::move(context), name.empty() ? "Group" : std::move(name)};
}

std::optional<Box2d> EditingScopeBreadcrumbScreenRect(const ImVec2& paneOrigin,
                                                      const Box2d& toolPaletteRect,
                                                      const IsolationTrail& trail,
                                                      double paneWidth) {
  if (trail.subject.empty()) {
    return std::nullopt;
  }
  const float labelsWidth =
      ImGui::CalcTextSize(trail.context.c_str()).x + ImGui::CalcTextSize(trail.subject.c_str()).x;
  const float width =
      std::min(labelsWidth + 82.0f, std::max(1.0f, static_cast<float>(paneWidth) - 24.0f));
  const float height = ImGui::GetFrameHeight() + 6.0f;
  const float x = paneOrigin.x + 12.0f;
  float y = paneOrigin.y + kToolPaletteTopInset;
  if (x + width + 8.0f > toolPaletteRect.topLeft.x) {
    y = static_cast<float>(toolPaletteRect.bottomRight.y) + 8.0f;
  }
  return Box2d::FromXYWH(x, y, width, height);
}

bool CanvasChromeCapturesInput(const ImVec2& point, const std::optional<Box2d>& referenceChipRect,
                               const Box2d& toolPaletteRect,
                               const std::optional<Box2d>& textFormatBarRect,
                               const std::optional<Box2d>& editingScopeBreadcrumbRect,
                               const Box2d& canvasZoomControlRect,
                               const std::optional<Box2d>& compactPanelRect) {
  return (referenceChipRect.has_value() && ContainsScreenPoint(*referenceChipRect, point)) ||
         ContainsScreenPoint(toolPaletteRect, point) ||
         (textFormatBarRect.has_value() && ContainsScreenPoint(*textFormatBarRect, point)) ||
         (editingScopeBreadcrumbRect.has_value() &&
          ContainsScreenPoint(*editingScopeBreadcrumbRect, point)) ||
         ContainsScreenPoint(canvasZoomControlRect, point) ||
         (compactPanelRect.has_value() && ContainsScreenPoint(*compactPanelRect, point));
}

bool CanvasScrollbarsCaptureInput(bool scrollbarsVisible, const ViewportState& viewport,
                                  const Vector2d& screenPoint) noexcept {
  return scrollbarsVisible && CanvasScrollbarsContain(viewport, screenPoint);
}

bool GroupOperationCanDispatch(bool rendererBusy,
                               const GroupOperationAvailability& availability) noexcept {
  return !rendererBusy && availability.canApply;
}

bool PendingDocumentReplacementCanProcess(bool hasPendingRequest, bool documentWriteAvailable,
                                          bool hasPendingMutations) noexcept {
  return hasPendingRequest && documentWriteAvailable && !hasPendingMutations;
}

bool ShouldRefreshSidebarSnapshots(bool rendererBusy, bool interactionActive,
                                   bool previewsPaused) noexcept {
  return !rendererBusy && !interactionActive && !previewsPaused;
}

bool SidebarSnapshotRefreshPendingAfterPass(std::size_t deferredThumbnailCount) noexcept {
  return deferredThumbnailCount > 0u;
}

bool SamplePickerActionsNeedFollowupFrame(bool dismiss, bool openFile, bool newDocument) noexcept {
  return dismiss || openFile || newDocument;
}

bool ShouldAdvanceSampleThumbnails(bool showSamplePicker, bool samplePresentationPending) noexcept {
  return showSamplePicker && !samplePresentationPending;
}

DeferredRenderAction DeferredRenderActionForState(bool hasDocument, bool penDragFlushed,
                                                  bool rendererBusy) noexcept {
  if (!hasDocument) {
    return DeferredRenderAction::ClearRequest;
  }
  if (penDragFlushed) {
    return DeferredRenderAction::WakeForPenDrag;
  }
  if (!rendererBusy) {
    return DeferredRenderAction::SubmitRender;
  }
  return DeferredRenderAction::WaitForRendererCompletion;
}

// Build the "<name> (<key>)" tooltip string for a tool button from the tool table, so the
// tooltip and the keyboard shortcut handler can never disagree about which key activates the tool.
std::string ToolTooltipText(ToolId tool) {
  const ToolDescriptor& descriptor = DescriptorForTool(tool);
  return std::string(descriptor.displayName) + " (" + descriptor.shortcut + ")";
}

/// The ImGui key for a tool shortcut, which `ToolDescriptor.h` limits to A to Z and the keys in
/// `kToolShortcutPunctuation`.
ImGuiKey ToolShortcutKey(char shortcut) {
  return shortcut == '\\' ? ImGuiKey_Backslash
                          : static_cast<ImGuiKey>(ImGuiKey_A + (shortcut - 'A'));
}

float ColorChannelToFloat(std::uint8_t value) {
  return static_cast<float>(value) / 255.0f;
}

ImVec4 ColorToImVec4(const css::RGBA& color) {
  return ImVec4(ColorChannelToFloat(color.r), ColorChannelToFloat(color.g),
                ColorChannelToFloat(color.b), ColorChannelToFloat(color.a));
}

css::RGBA ColorFromPicker(const float color[4]) {
  const auto channel = [](float value) {
    return static_cast<std::uint8_t>(
        std::clamp(static_cast<int>(std::lround(value * 255.0f)), 0, 255));
  };
  return css::RGBA(channel(color[0]), channel(color[1]), channel(color[2]), channel(color[3]));
}

std::string ColorToSvgAttribute(const css::RGBA& color) {
  return color.toHexString();
}

std::optional<css::RGBA> ParseColorAttribute(std::string_view value) {
  const std::optional<css::Color> color = ParseAuthoredColor(value);
  if (!color.has_value()) {
    return std::nullopt;
  }
  return color->isCurrentColor() ? css::RGBA::RGB(0, 0, 0) : color->asRGBA();
}

css::RGBA CurrentColorForElement(const svg::SVGElement& element) {
  const css::Color color = element.getComputedStyle().color.get().value();
  return color.isCurrentColor() ? css::RGBA::RGB(0, 0, 0) : color.asRGBA();
}

css::RGBA PaintServerFallbackColor() {
  return css::RGBA::RGB(74, 89, 112);
}

ToolbarPaintSlotState ToolbarPaintSlotStateForActiveAttribute(std::string_view value) {
  ToolbarPaintSlotState state;
  if (value == "none") {
    return state;
  }

  state.isNone = false;
  const std::optional<css::RGBA> parsedColor = ParseColorAttribute(value);
  state.color = parsedColor.value_or(PaintServerFallbackColor());
  state.isCustom = !parsedColor.has_value();
  if (state.isCustom) {
    state.customLabel = std::string(value);
  }
  return state;
}

std::optional<SourceByteRange> ResolveReferenceSourceRange(svg::SVGDocument& document,
                                                           std::string_view source,
                                                           const svg::Reference& reference) {
  if (reference.isExternal()) {
    return std::nullopt;
  }

  return document.withReadAccess(
      [source, &reference](svg::DocumentReadAccess& access) -> std::optional<SourceByteRange> {
        const std::optional<svg::ResolvedReference> resolved = reference.resolve(access.registry());
        if (!resolved.has_value() || !resolved->valid()) {
          return std::nullopt;
        }

        return EntitySourceByteRange(resolved->handle, source);
      });
}

ToolbarPaintReferenceState ToolbarPaintReferenceStateFor(svg::SVGDocument* document,
                                                         std::optional<std::string_view> source,
                                                         const svg::Reference& reference) {
  ToolbarPaintReferenceState state;
  state.href = std::string(std::string_view(reference.href));
  state.external = reference.isExternal();

  if (document != nullptr && source.has_value() && !state.external) {
    state.sourceRange = ResolveReferenceSourceRange(*document, *source, reference);
  }

  return state;
}

ToolbarPaintSlotState ToolbarPaintSlotStateForPaintServer(const svg::PaintServer& paint,
                                                          const css::RGBA& currentColor,
                                                          svg::SVGDocument* document,
                                                          std::optional<std::string_view> source) {
  ToolbarPaintSlotState state;
  state.color = PaintServerFallbackColor();

  if (paint.is<svg::PaintServer::None>()) {
    state.isNone = true;
    return state;
  }

  if (paint.is<svg::PaintServer::Solid>()) {
    state.isNone = false;
    state.color = paint.get<svg::PaintServer::Solid>().color.resolve(currentColor, 1.0f);
    return state;
  }

  if (paint.is<svg::PaintServer::ElementReference>()) {
    const auto& ref = paint.get<svg::PaintServer::ElementReference>();
    state.isNone = false;
    state.isCustom = true;
    state.reference = ToolbarPaintReferenceStateFor(document, source, ref.reference);
    state.reference->fallback = ref.fallback;
    if (ref.fallback.has_value()) {
      state.color = ref.fallback->resolve(currentColor, 1.0f);
    }
    return state;
  }

  state.isNone = false;
  state.isCustom = true;
  state.customLabel = paint.is<svg::PaintServer::ContextFill>() ? "context-fill" : "context-stroke";
  return state;
}

ToolbarPaintSlotState ToolbarPaintSlotStateForElement(const svg::SVGElement& element,
                                                      std::string_view attrName,
                                                      svg::SVGDocument* document,
                                                      std::optional<std::string_view> source) {
  const auto& style = element.getComputedStyle();
  const svg::PaintServer paint =
      attrName == "fill" ? style.fill.get().value() : style.stroke.get().value();
  ToolbarPaintSlotState state =
      ToolbarPaintSlotStateForPaintServer(paint, CurrentColorForElement(element), document, source);

  if (state.isCustom || !state.isNone) {
    return state;
  }

  const std::optional<RcString> attribute =
      element.withReadAccess([&element, attrName](svg::DocumentReadAccess&, EntityHandle) {
        return element.getAttribute(xml::XMLQualifiedNameRef(attrName));
      });
  if (attribute.has_value() && std::string_view(*attribute) != "none") {
    state = ToolbarPaintSlotStateForActiveAttribute(std::string_view(*attribute));
  }
  return state;
}

ToolbarPaintState ToolbarPaintStateForActivePaint(const ActivePaintStyle& paintStyle) {
  ToolbarPaintState state;
  state.fill = ToolbarPaintSlotStateForActiveAttribute(paintStyle.fill);
  state.stroke = ToolbarPaintSlotStateForActiveAttribute(paintStyle.stroke);
  return state;
}

void OverridePaintStateFromElement(ToolbarPaintState* state, const svg::SVGElement& element,
                                   svg::SVGDocument* document,
                                   std::optional<std::string_view> source) {
  state->fill = ToolbarPaintSlotStateForElement(element, "fill", document, source);
  state->stroke = ToolbarPaintSlotStateForElement(element, "stroke", document, source);
}

ToolbarPaintState ToolbarPaintStateForApp(EditorApp& app, std::optional<std::string_view> source) {
  ToolbarPaintState state = ToolbarPaintStateForActivePaint(app.activePaintStyle());
  if (app.hasSelection()) {
    OverridePaintStateFromElement(&state, app.selectedElements().front(),
                                  app.hasDocument() ? &app.document().document() : nullptr, source);
  }
  return state;
}

std::string PaintChipLabel(std::string_view prefix, const ToolbarPaintSlotState& state) {
  std::string value = state.reference.has_value() ? state.reference->href : state.customLabel;
  if (value.empty()) {
    value = "custom";
  }
  constexpr std::size_t kMaxValueLength = 12;
  if (value.size() > kMaxValueLength) {
    value = value.substr(0, kMaxValueLength - 3) + "...";
  }
  return std::string(prefix) + " " + value;
}

std::string SelectionSizeChipLabel(const Box2d& screenBounds) {
  const int width = std::max(0, static_cast<int>(std::lround(std::abs(screenBounds.width()))));
  const int height = std::max(0, static_cast<int>(std::lround(std::abs(screenBounds.height()))));
  return std::to_string(width) + " x " + std::to_string(height);
}

std::string SelectionPositionChipLabel(const Box2d& documentBounds) {
  const int x = static_cast<int>(std::lround(documentBounds.topLeft.x));
  const int y = static_cast<int>(std::lround(documentBounds.topLeft.y));
  return "(" + std::to_string(x) + ", " + std::to_string(y) + ")";
}

std::string SelectionAngleChipLabel(const Transform2d& documentFromStartDocument) {
  double degrees =
      std::atan2(documentFromStartDocument.data[1], documentFromStartDocument.data[0]) *
      kRadiansToDegrees;
  while (degrees <= -180.0) {
    degrees += 360.0;
  }
  while (degrees > 180.0) {
    degrees -= 360.0;
  }
  return std::to_string(static_cast<int>(std::lround(degrees))) + " deg";
}

float SelectionSizeChipFontSize() {
  return std::max(kSelectionSizeChipMinFontSize,
                  ImGui::GetFontSize() - kSelectionSizeChipFontStepDown);
}

ImFont* SelectionSizeChipFont(ImFont* uiFontBold) {
  return uiFontBold != nullptr ? uiFontBold : ImGui::GetFont();
}

ImVec2 SelectionSizeChipTextSize(std::string_view label, ImFont* font) {
  return font->CalcTextSizeA(SelectionSizeChipFontSize(), FLT_MAX, -1.0f, label.data(),
                             label.data() + label.size());
}

Box2d TransformDocumentBox(const Box2d& box, const Transform2d& documentFromBoundsDocument) {
  const std::array<Vector2d, 4> corners{
      box.topLeft,
      Vector2d(box.bottomRight.x, box.topLeft.y),
      box.bottomRight,
      Vector2d(box.topLeft.x, box.bottomRight.y),
  };

  Box2d transformed = Box2d::CreateEmpty(documentFromBoundsDocument.transformPosition(corners[0]));
  for (const Vector2d& corner : corners) {
    transformed.addPoint(documentFromBoundsDocument.transformPosition(corner));
  }
  return transformed;
}

float ClampSourcePaneWidthForWindow(float requestedWidth, float windowWidth) {
  const float sourcePaneUpperBound = std::max(
      0.0f, std::min(kMaxSourcePaneWidth, windowWidth - kMinRightPaneWidth - kMinRightPaneWidth));
  const float sourcePaneLowerBound = std::min(kMinSourcePaneWidth, sourcePaneUpperBound);
  return std::clamp(requestedWidth, sourcePaneLowerBound, sourcePaneUpperBound);
}

std::string ReferenceHighlightChipLabel(const ReferenceHighlightSummary& summary) {
  std::vector<std::string> parts;
  if (!summary.referencedElements.empty()) {
    parts.push_back("-> " + std::to_string(summary.referencedElements.size()));
  }
  if (!summary.referencingElements.empty()) {
    parts.push_back("<- " + std::to_string(summary.referencingElements.size()));
  }

  std::string label;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i != 0) {
      label += "  ";
    }
    label += parts[i];
  }
  return label;
}

float ReferenceHighlightChipFontSize() {
  return std::max(kReferenceChipMinFontSize, ImGui::GetFontSize());
}

ImVec2 ReferenceHighlightChipTextSize(std::string_view label) {
  ImFont* font = ImGui::GetFont();
  return font->CalcTextSizeA(ReferenceHighlightChipFontSize(), FLT_MAX, -1.0f, label.data(),
                             label.data() + label.size());
}

void AddUniqueElements(std::vector<svg::SVGElement>* target,
                       std::span<const svg::SVGElement> elements) {
  for (const svg::SVGElement& element : elements) {
    if (std::ranges::find(*target, element) == target->end()) {
      target->push_back(element);
    }
  }
}

bool ContainsElement(std::span<const svg::SVGElement> elements, const svg::SVGElement& element) {
  return std::ranges::find(elements, element) != elements.end();
}

std::string ElementContextMenuLabel(const svg::SVGElement& element) {
  return element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
    const std::string tagName(element.tagName().name);
    std::string label = "<";
    label.append(tagName);
    label.push_back('>');

    const RcString id = element.id();
    const std::string_view idSv = id;
    if (!idSv.empty()) {
      label.push_back(' ');
      label.push_back('#');
      label.append(idSv.data(), idSv.size());
    }

    return label;
  });
}

std::optional<std::string> LoadFile(const std::string& filename) {
  std::ifstream file(filename, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }

  file.seekg(0, std::ios::end);
  const std::streamsize length = file.tellg();
  if (length < 0 ||
      static_cast<uint64_t>(length) > svg::parser::SVGParser::kDefaultMaximumInputSize) {
    return std::nullopt;
  }

  std::string result(static_cast<size_t>(length), '\0');
  file.seekg(0, std::ios::beg);
  file.read(result.data(), length);
  if (file.bad() || file.gcount() != length) {
    return std::nullopt;
  }
  return result;
}

std::string InitialDocumentSyncSource(const EditorShellOptions& options) {
  if (options.initialSource.has_value()) {
    return *options.initialSource;
  }
  return LoadFile(options.svgPath).value_or("");
}

std::string CanonicalizeForTextEditor(std::string_view source) {
  std::string result(source);
  if (!result.empty() && result.back() == '\n') {
    result.pop_back();
  }
  return result;
}

std::size_t FirstSourceContentOffset(std::string_view source, std::size_t lineStart) {
  std::size_t offset = std::min(lineStart, source.size());
  while (offset < source.size() && source[offset] != '\n' && source[offset] != '\r' &&
         StringUtils::IsAsciiWhitespace(source[offset])) {
    ++offset;
  }
  return offset;
}

Box2d ResolveDocumentViewBoxWithAccess(svg::SVGDocument& document) {
  std::optional<Box2d> viewBox;
  std::optional<Lengthd> rootWidth;
  std::optional<Lengthd> rootHeight;
  const svg::SVGSVGElement svgElement = document.svgElement();
  viewBox = svgElement.viewBox();
  rootWidth = svgElement.width();
  rootHeight = svgElement.height();
  if (viewBox.has_value()) {
    return *viewBox;
  }
  // No viewBox attribute: per SVG semantics the implied document coordinate
  // system is `0 0 width height` from the root's intrinsic size attributes.
  // This must NOT read `document.canvasSize()` first: the editor commits
  // zoom/DPR-scaled raster canvas sizes into the document
  // (RenderCoordinator's setCanvasSize), and reading the committed canvas
  // back as the viewBox inflates it by the device pixel ratio on every
  // commit until it hits the max-canvas clamp. That runaway viewBox forces
  // viewport-bounded rasters at 100%, keeps the canvas commit oscillating,
  // and pins the presented raster at a stale zoom (the zoom/scroll
  // "popiness" and wrong-scale rendering on viewBox-less documents such as
  // z0rly_test6.svg).
  if (rootWidth.has_value() && rootHeight.has_value() && rootWidth->isAbsoluteSize() &&
      rootHeight->isAbsoluteSize()) {
    const Box2d zeroViewBox(Vector2d::Zero(), Vector2d::Zero());
    const double width = rootWidth->toPixels(zeroViewBox, FontMetrics());
    const double height = rootHeight->toPixels(zeroViewBox, FontMetrics());
    if (width > 0.0 && height > 0.0) {
      return Box2d::FromXYWH(0.0, 0.0, width, height);
    }
  }
  // Last resort (no viewBox, no usable absolute width/height): the canvas
  // size. This can reflect a previously committed raster canvas, but there is
  // no better intrinsic geometry left to derive.
  const Vector2i intrinsic = document.canvasSize();
  if (intrinsic.x > 0 && intrinsic.y > 0) {
    return Box2d::FromXYWH(0.0, 0.0, static_cast<double>(intrinsic.x),
                           static_cast<double>(intrinsic.y));
  }
  return Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0);
}

Box2d ResolveDocumentViewBox(svg::SVGDocument& document) {
  svg::DocumentReadAccess access = document.readAccess();
  return ResolveDocumentViewBoxWithAccess(document);
}

std::optional<Box2d> ResolveDocumentViewBoxForFrame(svg::SVGDocument& document, bool rendererBusy) {
  if (rendererBusy) {
    // The viewport already owns the last complete document epoch. Returning nullopt tells
    // updatePaneLayout to preserve it instead of blocking the UI thread on the worker's write
    // guard. The next idle frame refreshes it from the live document.
    return std::nullopt;
  }
  return ResolveDocumentViewBox(document);
}

}  // namespace internal

using namespace internal;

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

/// Device whose runtime state is owned by the presentation thread.
std::shared_ptr<geode::GeodeDevice> UiGeodeDevice(gui::EditorWindow& window) {
#ifdef DONNER_EDITOR_WGPU
  return window.geodeFramebufferDevice();
#else
  return window.geodeDevice();
#endif
}

void ConfigureNativeGpuIdleMaintenance(RenderWorker& worker,
                                       std::shared_ptr<geode::GeodeDevice> context) {
#if defined(DONNER_EDITOR_WGPU) && !defined(__EMSCRIPTEN__)
  if (!context) {
    return;
  }
  worker.setIdleMaintenance([context] { context->pollIdle(); },
                            [context] { return context->hasIdleWork(); });
  context->setIdleWakeCallback([target = &worker] { target->requestIdleMaintenance(); });
#else
  (void)worker;
  (void)context;
#endif
}

/// Rasterize every embedded UI icon in one batched pass before the first frame.
///
/// Each icon used to be rasterized lazily at its first draw, and each
/// rasterization ends in a GPU-to-CPU readback. In a browser that readback is an
/// asynchronous buffer mapping resolved from the frame loop, so the first frame
/// paid several of them back to back and stalled for hundreds of milliseconds.
/// Batching them collapses the set into a single readback taken before the UI
/// starts drawing; the per-icon calls then hit the prewarmed cache.
void PrewarmEditorIcons() {
  std::vector<EmbeddedSvgIconRequest> requests;
  for (const auto& group : {ToolbarIconPrewarmRequests(), DisclosureChevronPrewarmRequests(),
                            LayersPanelIconPrewarmRequests(), SidebarIconPrewarmRequests()}) {
    requests.insert(requests.end(), group.begin(), group.end());
  }
  PrewarmEmbeddedSvgIcons(requests);
}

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
  // Embedded UI icons are rasterized on the UI thread. Borrow this existing
  // UI-only renderer so icon startup creates neither another renderer nor a
  // headless WebGPU device. The matching destructor reset runs before the
  // unique_ptr is released.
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
    // A window outlives its shells and can host one after another, in tests and
    // document-replacement workflows. Re-adding fonts after the WGPU backend
    // has uploaded the atlas clears its texture id, leaving the next draw with
    // a null texture view. Reuse the window-owned context-local pointers
    // without changing the fonts' ImGui debug names.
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
      // C++ renderer state stays on its worker; browser GPU primitives dispatch to the app owner.
      // Retained tiles remain GPU resident and share resource identities through that owner.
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
  // One presenter owns where document pixels land for the whole session.
  documentPresenter_ =
      std::make_unique<DocumentPresenter>([this](std::shared_ptr<const FramePresentation> frame) {
        installFramePresentation(std::move(frame));
      });
  renderCoordinator_.renderWorker().setCompositorDiagnosticsEnabled(false);
#ifdef __EMSCRIPTEN__
  gBrowserOverlayStateRequest.store(0, std::memory_order_release);
  gBrowserOverlayControlEnabled.store(BrowserOverlayControlEnabledForTesting(),
                                      std::memory_order_release);
  // The eyedropper switch is read every frame and caches its first answer. Take that answer here,
  // before the first frame: the query waits for the main thread, and a frame-time wait can
  // deadlock against a canvas snapshot that waits for this thread.
  (void)BrowserEyedropperControlEnabledForTesting();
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
    // Keep the shell alive so the user can still edit/fix the file from the source pane.
  }
  assignInitialFilePathIfAllowed();
  // Route the clean baseline through `textEditor_.getText()` so it matches
  // what `syncDirtyFromSource` will later compare against. `TextBuffer`
  // canonicalizes line endings (e.g. drops a trailing `\n`), so comparing
  // against the raw file bytes would leave the dirty flag latched on.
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
  // Cursors are rasterized here, on the UI thread, so they use the UI thread's framebuffer device
  // like the embedded icons above. The primary device belongs to the render worker.
  if (!rotateCursorSet_.initialize(window_.rawHandle(), UiGeodeDevice(window_))) {
    std::fprintf(stderr, "[editor] custom rotate cursor unavailable; using fallback cursor\n");
  }

  // On-demand render loop: the main thread sleeps in `window.waitEvents()` between user inputs, so
  // the worker nudges it when a result finishes. Capture the constructor's externally-owned window
  // directly, not `this`: EditorWindow is required to outlive EditorShell, and shutdown detaches
  // then joins this callback before shell member teardown begins.
  gui::EditorWindow* const wakeWindow = &window_;
  renderCoordinator_.renderWorker().setWakeCallback([wakeWindow]() {
    wakeWindow->wakeEventLoop();
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
    whole_app_worker::RequestFrame();
#endif
  });
  ConfigureNativeGpuIdleMaintenance(renderCoordinator_.renderWorker(), window_.geodeDevice());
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
  // UI GPU setup may suspend this owner in browser calls. Admit the raster thread only after
  // that setup and its wake callback are ready, so the worker's device requests can progress.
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
  // Background work runs one family at a time only when the foreground renderer is idle.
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

  // Sample-picker thumbnails refused by an initializing worker runtime: poll
  // back soon enough that the carousel fills in without a visible gap, slowly
  // enough that a still-initializing runtime is not spun on.
  if (sampleThumbnailRetryPending_) {
    constexpr float kSampleThumbnailRetryWakeSeconds = 0.05f;
    includeWake(kSampleThumbnailRetryWakeSeconds);
  }
  if (pendingNativeSavePath_.has_value()) {
    // Worker/font completion posts its own wake; this bounded poll catches a missed wake
    // without running the entire editor frame ten times a second while a save is waiting.
    includeWake(0.25f);
  }
  if (hasPendingMutationIdleWake()) {
    includeWake(0.0f);
  }
  includeWake(nextSessionRecordingWake());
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
  // Caret blink: wake at the next visibility flip while a text session is
  // editing. The flip only re-pushes the caret chrome and recaptures the
  // overlay snapshot; it never schedules a content render.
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
  // The worker borrows both the window wake target and FontCatalog. Detach/cancel/join it while
  // those dependencies are still alive, before clearing the process-wide provider or allowing
  // reverse-order member destruction to begin.
  renderCoordinator_.renderWorker().shutdown();
  // Detach our font catalog from the global default before it is destroyed.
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
        // Concatenate direct text plus per-line <tspan> children so multi-line
        // sessions read back as one string. Already inside withReadAccess, so
        // read the children directly.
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
    // Box creation and frame resize are local previews. The frame is pushed
    // into overlay chrome later this frame; no DOM flush or rewrap is needed.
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
    // Same wake obligation as the live-pointer release: a busy renderer defers
    // the flush to the idle-frame mutation sweep, which only runs if the loop
    // keeps ticking.
    window_.wakeEventLoop();
  }
  refreshSelectionAfterPointerInput();
}

void EditorShell::updateReplayToolPreview(const EditorShellDocumentReplayInput& input) {
  // Tool hover preview for document-space input (replay and thin-client paths;
  // the live editor computes the same thing from the ImGui pointer in
  // renderRenderPane, which this later-queued input overrides).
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
  // Text-editing chrome for document-space input, mirroring the live-pointer
  // update in renderRenderPane.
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

bool EditorShell::tryOpenPath(std::string_view path, std::string* error) {
  if (!options_.allowFileSystemActions) {
    *error = "File operations are disabled for this session.";
    return false;
  }
  cancelPendingSampleLoad();
  auto contents = LoadFile(std::string(path));
  if (!contents.has_value()) {
    *error = "Could not open file.";
    return false;
  }
  return tryLoadSource(*contents, std::string(path), error);
}

bool EditorShell::tryLoadSource(std::string_view source, std::optional<std::string> path,
                                std::string* error) {
  if (!app_.loadFromString(source)) {
    *error = "Failed to parse SVG.";
    return false;
  }

  stopSessionRecording(std::chrono::steady_clock::now());
  ++documentSessionId_;
  cancelSampleThumbnailGeneration();
  welcomePlaceholderActive_ = false;
  samplePresentationPending_ = false;
  showSamplePicker_ = false;
  textEditor_.setText(std::string(source));
  textEditor_.resetTextChanged();
  const std::string canonicalSource = textEditor_.getText();
  if (path.has_value()) {
    app_.setCurrentFilePath(std::move(*path));
    activeSampleId_.clear();
  } else {
    app_.clearCurrentFilePath();
  }
  resetPresentationForLoadedDocument(canonicalSource);
  viewportInitialized_ = false;
  requestRenderAtEndOfFrame_ = true;
  return true;
}

void EditorShell::requestNewDocument() {
  pendingNewDocument_ = true;
  pendingSampleLoadNeedsConfirmation_ = false;
  pendingSampleLoadDiscardConfirmed_ = false;
  pendingSampleLoadId_.clear();
  // The blank document supersedes the current document frame. Start cancellation in the click
  // frame so the next UI frame can claim the DOM as soon as SVG traversal reaches a safe point.
  cancelSampleThumbnailGeneration();
  renderCoordinator_.renderWorker().cancelInFlight();
  window_.wakeEventLoop();
}

void EditorShell::queuePendingSampleLoad(std::string sampleId) {
  pendingSampleLoadId_ = std::move(sampleId);
  sampleLoadError_.clear();
  pendingNewDocument_ = false;
  pendingSampleLoadNeedsConfirmation_ = false;
  pendingSampleLoadDiscardConfirmed_ = false;
  // The selected sample supersedes the current document frame. Start cancellation in the click
  // frame so the next UI frame can claim the DOM as soon as SVG traversal reaches a safe point.
  cancelSampleThumbnailGeneration();
  renderCoordinator_.renderWorker().cancelInFlight();
}

void EditorShell::cancelPendingSampleLoad() {
  pendingSampleLoadId_.clear();
  pendingNewDocument_ = false;
  pendingSampleLoadNeedsConfirmation_ = false;
  pendingSampleLoadDiscardConfirmed_ = false;
}

void EditorShell::confirmPendingSampleLoadDiscard() {
  if (pendingSampleLoadId_.empty() && !pendingNewDocument_) {
    return;
  }
  pendingSampleLoadNeedsConfirmation_ = false;
  pendingSampleLoadDiscardConfirmed_ = true;
  window_.wakeEventLoop();
}

bool EditorShell::pendingSampleResourceReady() {
  const EditorSample* requestedSample = FindEditorSample(pendingSampleLoadId_);
  if (!requestedSample || requestedSample->source.request()) {
    return true;
  }
  if (requestedSample->source.resource.failed()) {
    std::fprintf(stderr, "[editor] built-in sample unavailable: %s\n",
                 pendingSampleLoadId_.c_str());
    cancelPendingSampleLoad();
#ifdef __EMSCRIPTEN__
    sampleLoadError_ =
        "This sample could not be loaded. Check your connection and reopen the editor to try "
        "again.";
#else
    sampleLoadError_ = "This sample is unavailable. Reinstall the complete application package.";
#endif
    showSamplePicker_ = true;
  }
  return false;
}

void EditorShell::createPendingNewDocument() {
  pendingNewDocument_ = false;
  pendingSampleLoadNeedsConfirmation_ = false;
  pendingSampleLoadDiscardConfirmed_ = false;
#ifdef DONNER_EDITOR_WGPU
  // The previous frame's direct callback has run, but remains installed until the next
  // render-pane submission. Detach it before releasing presentation resources for the old
  // document.
  window_.setWgpuDirectRenderCallback({});
#endif
  // If the previous render is packaging a result after releasing the DOM, ensure that result is
  // dropped instead of landing over the replacement document.
  renderCoordinator_.renderWorker().cancelInFlight();
  std::string error;
  if (tryLoadSource(kNewDocumentSvg, std::nullopt, &error)) {
    activeSampleId_.clear();
#ifdef __EMSCRIPTEN__
    PublishActiveSampleId("");
#endif
    welcomePlaceholderActive_ = false;
    showSamplePicker_ = false;
    requestRenderAtEndOfFrame_ = true;
  } else {
    std::fprintf(stderr, "[editor] failed to create new document: %s\n", error.c_str());
  }
}

void EditorShell::applyPendingSampleDocument() {
  const std::string sampleId = std::exchange(pendingSampleLoadId_, {});
  pendingSampleLoadNeedsConfirmation_ = false;
  pendingSampleLoadDiscardConfirmed_ = false;
  const EditorSample* sample = FindEditorSample(sampleId);
  if (sample == nullptr) {
    showSamplePicker_ = true;
    return;
  }

#ifdef DONNER_EDITOR_WGPU
  // The previous frame's direct callback has run, but remains installed until the next render-pane
  // submission. Detach it before releasing presentation resources for the old document.
  window_.setWgpuDirectRenderCallback({});
#endif
  // If the previous render is packaging a result after releasing the DOM, ensure that result is
  // dropped instead of landing over the replacement document.
  renderCoordinator_.renderWorker().cancelInFlight();
  std::string error;
  const auto sampleSource = sample->source.lease();
  if (tryLoadSource(sampleSource.text(), std::nullopt, &error)) {
    activeSampleId_ = sampleId;
    // Test-only: a completion barrier a test requested holds only this sample's renders. The
    // previous document's render was cancelled above, so it cannot be the one held.
    RenderWorker::armRequestedCompletionBarrierForTesting();
#ifdef __EMSCRIPTEN__
    PublishActiveSampleId(activeSampleId_.c_str());
#endif
    samplePresentationPending_ = true;
    showSamplePicker_ = true;
    // The picker click runs after the render pane has already laid out this frame. Defer the first
    // sample request until the next frame has fitted the new intrinsic viewBox.
    requestRenderAtEndOfFrame_ = false;
  } else {
    showSamplePicker_ = true;
    std::fprintf(stderr, "[editor] failed to load built-in sample %s: %s\n", sampleId.c_str(),
                 error.c_str());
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

bool EditorShell::tryApplyGroupOperation(bool ungroup) {
  const bool rendererBusy = renderCoordinator_.renderWorker().isBusy();
  const GroupOperationAvailability availability =
      rendererBusy
          ? GroupOperationAvailability{.reason = "Renderer busy"}
          : (ungroup ? app_.ungroupSelectionAvailability() : app_.groupSelectionAvailability());
  if (!internal::GroupOperationCanDispatch(rendererBusy, availability)) {
    return false;
  }

  const bool queued = ungroup ? app_.ungroupSelection() : app_.groupSelection();
  if (queued) {
    flushQueuedMutationAndRefreshOverlay();
  }
  return queued;
}

void EditorShell::resetPresentationForLoadedDocument(std::string_view canonicalSource) {
  xray_ = {};
  selectTool_.resetForLoadedDocument();
  cancelToolGestures();
  resetFileDialogInput();
  animationPreview_ = false;
  clearMotionTimeline();
  animationResetPending_ = false;
  renderCoordinator_.setPointerTargetCaptureEnabled(false);
  resetPreviewPointer();
  cancelEyedropper(true);
  cancelSampleThumbnailGeneration();
#if !DONNER_THREADING_ENABLED
  pendingStyleSourceAnnotations_.reset();
#endif
  foregroundPresentationObligation_.reset();
#ifdef DONNER_EDITOR_WGPU
  window_.clearLastFullyPresentedDocumentFrame();
#endif
  documentSyncController_.resetForLoadedDocument(std::string(canonicalSource));
  app_.setCleanSourceText(canonicalSource);
  lastHighlightedSelection_.clear();
  lastTreeSelection_.reset();
  textEditor_.clearFocusPartition();
  deferredSourceFocusScroll_.reset();
  sourceFocusSourceVersion_ = 0;
  sourceFocusSelectionLine_.reset();
  lastPostedScreenPoint_.reset();
  preserveSourceEditFocusCursor_ = false;
  sourceSelectionOriginatedInText_ = false;
  sourceFocusOriginatedInStyle_ = false;
  referenceHighlightActive_ = false;
  referenceHighlightChipHovered_ = false;
  referenceHighlightSummary_ = ReferenceHighlightSummary{};
  lastReferenceHighlightSelection_.clear();
  renderContextMenuDocumentPoint_.reset();
  renderContextMenuHitElement_.reset();
  renderContextMenuOpenRequested_ = false;
  treeSelectionOriginatedInTree_ = false;
  treeviewPendingScroll_ = false;
  renderCoordinator_.resetForLoadedDocument(app_.document().documentGeneration());
  textures_.resetComposited();
  installFramePresentation(nullptr);
  renderCoordinator_.refreshSelectionBoundsCache(app_);
  cachedCanvasHasSelectableElements_ = false;
  cachedSelectionIsAllText_ = false;
  dialogPresenter_.clearOpenFileError();
  dialogPresenter_.clearSaveFileError();
}

bool EditorShell::synchronizeSourceBeforeSave(std::string* error, bool* retryWhenReady) {
  documentSyncController_.handleTextEdits(app_, textEditor_, /*deltaSeconds=*/1.0f);

  if (renderCoordinator_.renderWorker().isBusy()) {
    if (retryWhenReady != nullptr) {
      *retryWhenReady = true;
    }
    *error = "Cannot save while the renderer is applying pending edits.";
    return false;
  }

  documentSyncController_.applyPendingWritebacks(app_, selectTool_, textEditor_);

  for (int pass = 0; pass < kMaxSaveSyncFlushPasses; ++pass) {
    if (!app_.flushFrame()) {
      break;
    }
    renderCoordinator_.refreshSelectionBoundsCache(app_);
    documentSyncController_.applyPendingWritebacks(app_, selectTool_, textEditor_);
    documentSyncController_.handleTextEdits(app_, textEditor_, /*deltaSeconds=*/1.0f);
  }

  if (!app_.document().queue().empty()) {
    if (retryWhenReady != nullptr) {
      *retryWhenReady = true;
    }
    *error = "Cannot save while document edits are still pending.";
    return false;
  }

  return true;
}

bool EditorShell::trySavePath(std::string_view path, std::string* error, bool* retryWhenReady) {
  if (retryWhenReady != nullptr) {
    *retryWhenReady = false;
  }
  if (!options_.allowFileSystemActions) {
    *error = "File operations are disabled for this session.";
    return false;
  }
  if (path.empty()) {
    *error = "Choose a file path.";
    return false;
  }
  if (!app_.hasDocument()) {
    *error = "No SVG document is loaded.";
    return false;
  }
  if (!synchronizeSourceBeforeSave(error, retryWhenReady)) {
    return false;
  }
  if (!app_.document().document().hasSourceStore()) {
    *error = "The current document has no XML source store.";
    return false;
  }

  const DocumentSaveResult result = SaveSourceToPath(std::filesystem::path(std::string(path)),
                                                     app_.document().document().source());
  if (!result.ok()) {
    *error = result.message;
    return false;
  }

  app_.setCurrentFilePath(std::string(path));
  // The document now has a real backing path; drop any sample identity so the
  // picker highlight and published active-sample id do not go stale.
  activeSampleId_.clear();
  app_.setCleanSourceText(textEditor_.getText());
  documentSyncController_.resetForLoadedDocument(textEditor_.getText());
  dialogPresenter_.clearSaveFileError();
  updateWindowTitle();
  return true;
}

void EditorShell::requestSaveAs(std::string error) {
  if (!options_.allowFileSystemActions ||
      (BrowserFileDialog::available() && (browserDialogs_.pending() || browserSavePending_))) {
    return;
  }
  pendingNativeSavePath_.reset();
  saveTarget_ = SaveTarget::Document;
  dialogPresenter_.requestSaveFile(app_.currentFilePath(), std::move(error));
}

void EditorShell::requestExportViewportSvg(bool includeOverlay, std::string error) {
  if (!options_.allowFileSystemActions ||
      (BrowserFileDialog::available() && (browserDialogs_.pending() || browserSavePending_))) {
    return;
  }
  pendingNativeSavePath_.reset();
  saveTarget_ = includeOverlay ? SaveTarget::ViewportWithOverlay : SaveTarget::Viewport;
  // Default export filename: "<stem>_viewport.svg" beside the source document,
  // or "untitled_viewport.svg" for documents with no path.
  std::string defaultPath;
  if (app_.currentFilePath().has_value()) {
    const std::filesystem::path sourcePath(*app_.currentFilePath());
    std::filesystem::path exportPath = sourcePath;
    exportPath.replace_filename(sourcePath.stem().string() + "_viewport.svg");
    defaultPath = exportPath.string();
  } else {
    defaultPath = "untitled_viewport.svg";
  }
  dialogPresenter_.requestSaveFile(std::make_optional(defaultPath), std::move(error));
}

std::optional<std::string> EditorShell::prepareViewportExportSource(std::string* error,
                                                                    bool* retryWhenReady) {
  if (retryWhenReady != nullptr) {
    *retryWhenReady = false;
  }
  if (!options_.allowFileSystemActions) {
    *error = "File operations are disabled for this session.";
    return std::nullopt;
  }
  if (!app_.hasDocument()) {
    *error = "No document is open to export.";
    return std::nullopt;
  }
  if (!synchronizeSourceBeforeSave(error, retryWhenReady)) {
    return std::nullopt;
  }

  if (saveTarget_ == SaveTarget::ViewportWithOverlay &&
      !requireCatalogFontsForElement(app_.document().document().svgElement(), error,
                                     retryWhenReady)) {
    return std::nullopt;
  }

  const ViewportState& viewport = interactionController_.viewport();
  // The render pane content rect in screen (CSS) pixels, derived from the
  // viewport's pane origin/size. ViewportState is the sole crop/scale source.
  const Vector2d paneOrigin = viewport.paneOrigin;
  const Vector2d paneSize = viewport.paneSize;
  const Recti renderPaneRect(Vector2i(static_cast<int>(std::lround(paneOrigin.x)),
                                      static_cast<int>(std::lround(paneOrigin.y))),
                             Vector2i(static_cast<int>(std::lround(paneOrigin.x + paneSize.x)),
                                      static_cast<int>(std::lround(paneOrigin.y + paneSize.y))));

  ViewportExportOptions options;
  options.transparentBackground = true;
  options.includeSelectionOverlay = saveTarget_ == SaveTarget::ViewportWithOverlay;

  // Capture the overlay snapshot at export time so the serialized chrome samples
  // the same selection state the editor currently displays - it cannot be a
  // frame behind. Mirrors how `OverlayRenderer::drawChrome(renderer, editor)`
  // derives the transform + selection for the live chrome.
  std::optional<SelectionChromeSnapshot> overlaySnapshot;
  if (saveTarget_ == SaveTarget::ViewportWithOverlay) {
    const Transform2d canvasFromDocument = app_.document().document().canvasFromDocumentTransform();
    overlaySnapshot = OverlayRenderer::captureChromeSnapshot(
        app_.selectedElements(), /*marqueeRectDoc=*/std::nullopt, canvasFromDocument, std::nullopt,
        std::span<const svg::SVGElement>(), std::nullopt, selectionChromeDetailForActiveTool());
  }

  Result<std::string, std::string> exportResult =
      ExportViewportAsSvg(app_.document().document(), viewport, renderPaneRect, options,
                          overlaySnapshot.has_value() ? &*overlaySnapshot : nullptr);
  if (!exportResult.ok()) {
    *error = exportResult.error;
    return std::nullopt;
  }

  return std::move(exportResult.value);
}

bool EditorShell::trySaveDialogPath(std::string_view path, std::string* error,
                                    bool* retryWhenReady) {
  if (saveTarget_ == SaveTarget::Document) {
    return trySavePath(path, error, retryWhenReady);
  }
  const bool isSession = saveTarget_ == SaveTarget::Session;
  const std::optional<std::string> source =
      isSession ? std::make_optional(sessionRecording_.toSvg(sessionRecordingEnd_))
                : prepareViewportExportSource(error, retryWhenReady);
  if (!source) {
    return false;
  }
  if (source->empty()) {
    *error = "The recording contains no captured frames.";
    return false;
  }
  const DocumentSaveResult saveResult =
      SaveSourceToPath(std::filesystem::path(std::string(path)), *source);
  if (!saveResult.ok()) {
    *error = saveResult.message;
    return false;
  }

  if (isSession) {
    sessionRecording_ = {};
  }
  dialogPresenter_.clearSaveFileError();
  saveTarget_ = SaveTarget::Document;
  return true;
}

bool EditorShell::supportsSessionRecordingControls() const {
  return options_.allowFileSystemActions;
}

bool EditorShell::canStartSessionRecording() const {
  return supportsSessionRecordingControls() && app_.hasDocument() && !animationPreview_ &&
         !showSamplePicker_ && !samplePresentationPending_ && !pendingNativeSavePath_ &&
         !dialogPresenter_.saveFileModalRequested() && !browserDialogs_.pending() &&
         !browserSavePending_;
}

std::optional<SessionSvgRecording::Pointer> EditorShell::installedSessionCursor() {
  const auto identity = CurrentNativeCursorIdentity();
  if (!identity) {
    return std::nullopt;
  }
  const auto key = std::make_pair(identity, window_.displayScale());
  if (auto found = nativeCursorCache_.find(key); found != nativeCursorCache_.end()) {
    return found->second;
  }
  const auto cursor = ReadCurrentNativeCursorArtwork(key.second);
  if (!cursor) {
    return std::nullopt;
  }
  const std::string id = std::format("platform-cursor-{}", nativeCursorCache_.size());
  sessionRecording_.appendUiDefinition(
      std::format("<g id=\"{}\" transform=\"scale({} {})\">{}</g>", id, cursor->width / 32,
                  cursor->height / 32, MakeSessionSvgAsset(id + "-shape", cursor->svg)));
  SessionSvgRecording::Pointer pointer{{}, Vector2d(cursor->hotspotX, cursor->hotspotY), id};
  nativeCursorCache_.emplace(key, pointer);
  return pointer;
}

void EditorShell::startSessionRecording() {
  if (sessionRecordingStart_ || !canStartSessionRecording()) {
    return;
  }
  if (SessionSvgRecording::CaptureRegion(interactionController_.viewport(), {}).isEmpty()) {
    sessionRecordingNotice_ = "Bring the SVG into view before recording.";
    return;
  }

  std::filesystem::path path(app_.currentFilePath().value_or("untitled.svg"));
  path.replace_filename(path.stem().string() + "_session.svg");
  sessionRecordingPath_ = path.string();
  sessionRecording_ = {};
  std::string definitions;
  for (const ToolbarIcon icon : kToolbarIcons) {
    const ResourceLease source = ToolbarIconSvg(icon);
    definitions +=
        MakeSessionSvgAsset(std::format("session-tool-{}", static_cast<int>(icon)), source.text());
  }
  for (const auto kind : kEditorCursors) {
    for (const auto corner :
         {SelectionTransformCorner::TopLeft, SelectionTransformCorner::TopRight,
          SelectionTransformCorner::BottomLeft, SelectionTransformCorner::BottomRight}) {
      definitions += MakeSessionSvgAsset(std::format("cursor-{}-{}", int(kind), int(corner)),
                                         EditorCursorSvg({kind, corner}));
      if (!CursorUsesCorner(kind)) {
        break;
      }
    }
  }
#ifdef DONNER_EDITOR_WGPU
  constexpr double cell = geode::kTransparencyCheckerboardCellLogicalPx;
  const auto shade = [](const auto& c) {
    return css::RGBA(std::lround(c[0] * 255), std::lround(c[1] * 255), std::lround(c[2] * 255), 255)
        .toHexString();
  };
  definitions += std::format(
      R"svg(<pattern id="session-checkerboard" patternUnits="userSpaceOnUse" width="{0}" height="{0}"><rect width="{0}" height="{0}" fill="{1}"/><path fill="{2}" d="M0 0h{3}v{3}H0z M{3} {3}h{3}v{3}H{3}z"/></pattern>)svg",
      cell * 2, shade(geode::kTransparencyCheckerboardDarkColor),
      shade(geode::kTransparencyCheckerboardLightColor), cell);
#endif
  nativeCursorCache_.clear();
  sessionRecording_.setUiDefinitions(std::move(definitions));
  sessionUiTextures_.clear();
  sessionSavedTexturedLines_ = ImGui::GetStyle().AntiAliasedLinesUseTex;
  ImGui::GetStyle().AntiAliasedLinesUseTex = false;
  sessionRecordingStart_ = std::chrono::steady_clock::now();
  nextSessionCapture_ = *sessionRecordingStart_;
  updateWindowTitle();
}

void EditorShell::stopSessionRecording(std::chrono::steady_clock::time_point now) {
  sessionCountdownEnd_.reset();
  sessionStopRequested_ = false;
  if (!sessionRecordingStart_) {
    return;
  }
  sessionRecordingEnd_ =
      std::min(std::chrono::duration_cast<SessionSvgRecording::Time>(now - *sessionRecordingStart_),
               SessionSvgRecording::kDurationLimit);
  ImGui::GetStyle().AntiAliasedLinesUseTex = sessionSavedTexturedLines_;
  sessionRecordingStart_.reset();
  sessionArtwork_.reset();
  sessionArtworkCapture_.clear();
  sessionUiCache_ = {};
  sessionTrailingCapture_ = false;
  sessionArtworkPoses_.clear();
  sessionControlsSvg_.clear();
  updateWindowTitle();
}

void EditorShell::requestExportSessionRecording() {
  stopSessionRecording(std::chrono::steady_clock::now());
  if (pendingNativeSavePath_ || browserDialogs_.pending() || browserSavePending_) {
    return;
  }
  if (sessionRecording_.empty()) {
    sessionRecordingNotice_ = "No editor frames were captured. Try zooming out.";
    return;
  }
  saveTarget_ = SaveTarget::Session;
  dialogPresenter_.requestSaveFile(sessionRecordingPath_);
  window_.wakeEventLoop();
}

std::optional<SessionSvgRecording::Pointer> EditorShell::captureSessionPointer(
    const Box2d& region) {
  const ImGuiIO& io = ImGui::GetIO();
  const Vector2d mouse(io.MousePos.x, io.MousePos.y);
  if (!ImGui::IsMousePosValid() || !region.contains(mouse)) {
    return std::nullopt;
  }
  const auto active = rotateCursorSet_.activeCursor();
  if (!active || active->kind == EditorCursor::Text) {
    if (auto pointer = installedSessionCursor()) {
      pointer->position = mouse;
      return pointer;
    }
  }
  const auto cursor = active.value_or(EditorCursorVariant{
      ImGui::GetMouseCursor() == ImGuiMouseCursor_TextInput ? EditorCursor::Text
                                                            : EditorCursor::Select});
  const auto hotspot = HotspotForCursor(cursor.kind);
  return SessionSvgRecording::Pointer{
      mouse, Vector2d(hotspot.x, hotspot.y),
      std::format("cursor-{}-{}", int(cursor.kind), int(cursor.corner))};
}

namespace {
std::string ToolbarRecordingIconId(ToolbarIcon icon) {
  return std::format("session-tool-{}", static_cast<int>(icon));
}

}  // namespace

void EditorShell::registerSessionUiTexture(std::uint64_t stableId, ImTextureID texture) {
  if (!sessionRecordingStart_) {
    return;
  }
  for (const auto icon : kToolbarIcons) {
    if (ToolbarIconTextureKey(icon) == stableId) {
      sessionUiTextures_[texture] = ToolbarRecordingIconId(icon);
    }
  }
}

bool EditorShell::sessionUiCaptureDue() const {
  return sessionRecordingStart_ && std::chrono::steady_clock::now() >= nextSessionCapture_;
}

void EditorShell::captureCanvasControls(unsigned firstIndex) {
  if (!sessionUiCaptureDue()) {
    return;
  }
  const auto region = SessionSvgRecording::CaptureRegion(interactionController_.viewport(),
                                                         sessionRecording_.region());
  sessionControlsSvg_ =
      sessionUiCache_.capture(*ImGui::GetWindowDrawList(), firstIndex, region, sessionUiTextures_);
}

bool EditorShell::sessionArtworkMatches(std::uint64_t version, const Box2d& bounds,
                                        std::span<const PresentationPose> poses) const {
  const auto samePose = [](const PresentationPose& first, const PresentationPose& second) {
    return first.entity == second.entity && first.documentFromElement == second.documentFromElement;
  };
  return sessionArtwork_ && version == sessionArtworkVersion_ && bounds == sessionArtworkBounds_ &&
         std::ranges::equal(poses, sessionArtworkPoses_, samePose);
}

std::shared_ptr<const std::string> EditorShell::sessionArtworkFor(const FramePresentation& frame) {
  AsyncSVGDocument& document = app_.document();
  const PresentationIdentity identity = frame.selectionIdentity();
  if (identity.documentGeneration != document.documentGeneration() ||
      identity.geometryRevision != document.nonTransformRevision()) {
    return nullptr;
  }
  const Box2d& bounds = frame.viewport().documentViewBox;
  const auto& poses = frame.poses();
  const auto& replacement = frame.replacementPaint();
  const auto* livePath =
      replacement && replacement->livePathPreview ? &*replacement->livePathPreview : nullptr;
  const std::uint64_t version = document.currentFrameVersion();
  if (livePath == nullptr && sessionArtworkMatches(version, bounds, poses)) {
    return sessionArtwork_;
  }

  const svg::SVGDocument& svg = document.document();
  const auto access = svg.tryWriteAccess();
  if (!access) {
    return nullptr;
  }
  std::string markup =
      sessionArtworkCapture_.capture(svg, bounds, poses, livePath, document.nonTransformRevision());
  if (markup.empty()) {
    return nullptr;
  }
  auto artwork = std::make_shared<const std::string>(std::move(markup));
  if (livePath == nullptr) {
    sessionArtwork_ = artwork;
    sessionArtworkVersion_ = version;
    sessionArtworkBounds_ = bounds;
    sessionArtworkPoses_ = poses;
  }
  return artwork;
}

void EditorShell::appendSessionVectorFrame(SessionSvgRecording::Time elapsed,
                                           const FramePresentation& frame) {
  const ViewportState& viewport = frame.viewport();
  const Box2d region = SessionSvgRecording::CaptureRegion(viewport, sessionRecording_.region());
  if (region.isEmpty()) {
    sessionRecording_.appendFrame(elapsed, {});
    return;
  }
  const auto artwork = sessionArtworkFor(frame);
  if (!artwork) {
    return;
  }
  const Vector2d origin = viewport.documentToScreen(Vector2d::Zero());
  SelectionChromeSnapshot chrome = frame.chrome();
  chrome.canvasFromDoc =
      frame.framebufferFromDocument(Vector2d(viewport.devicePixelRatio, viewport.devicePixelRatio));
  std::string overlay =
      std::format("<g transform=\"translate({} {}) scale({})\">{}</g>", origin.x, origin.y,
                  viewport.zoom, OverlayRenderer::serializeChrome(chrome));
  for (const ImGuiWindow* popup : ImGui::GetCurrentContext()->Windows) {
    if (popup->Active && !popup->Hidden &&
        (popup->Flags & (ImGuiWindowFlags_Popup | ImGuiWindowFlags_Tooltip)) != 0) {
      sessionControlsSvg_ +=
          CaptureSessionUiShapes(*popup->DrawList, 0, region, sessionUiTextures_);
    }
  }
  const SessionSvgRecording::Sample sample{
      .region = region,
      .artworkScreenRect = viewport.imageScreenRect(),
      .artwork = artwork,
      .chrome = std::move(overlay),
      .controls = std::move(sessionControlsSvg_),
      .pointer = captureSessionPointer(region),
#ifdef DONNER_EDITOR_WGPU
      .checkerboard = true,
#endif
  };
  if (!sessionRecording_.appendFrame(elapsed, std::move(sample))) {
    stopSessionRecording(std::chrono::steady_clock::now());
    sessionRecordingNotice_ = sessionRecording_.empty()
                                  ? "The SVG is too large to record."
                                  : "Recording stopped at its storage limit. Export the recording.";
    window_.wakeEventLoop();
  }
}

void EditorShell::requestSessionFrame() {
  if (!sessionRecordingStart_) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const auto elapsed =
      std::chrono::duration_cast<SessionSvgRecording::Time>(now - *sessionRecordingStart_);
  if (elapsed >= SessionSvgRecording::kDurationLimit) {
    stopSessionRecording(now);
    sessionRecordingNotice_ = sessionRecording_.empty()
                                  ? "No vector frames were captured."
                                  : "Recording complete. Export the recording.";
    window_.wakeEventLoop();
    return;
  }
  if (now < nextSessionCapture_) {
    sessionTrailingCapture_ = true;
    return;
  }
  sessionTrailingCapture_ = false;
  nextSessionCapture_ = now + SessionSvgRecording::kFrameInterval;
  const auto frame = renderCoordinator_.framePresentation();
  if (frame && app_.hasDocument() && !showSamplePicker_ && !samplePresentationPending_ &&
      !contentOnlyCaptureThisFrame_) {
    appendSessionVectorFrame(elapsed, *frame);
  }
}

namespace {
template <typename DrawIcon>
bool RenderToolbarIconButton(const char* id, float targetSize, const char* tooltip, bool enabled,
                             bool selected, DrawIcon drawIcon) {
  const EditorTheme& theme = EditorTheme::Active();
  if (selected) {
    ImVec4 selectedFill = ImGui::ColorConvertU32ToFloat4(theme.accentDefault);
    selectedFill.w = theme.selectionFillAlpha;
    ImGui::PushStyleColor(ImGuiCol_Button, selectedFill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, selectedFill);
  }
  ImGui::BeginDisabled(!enabled);
  const bool clicked = ImGui::Button(id, ImVec2(targetSize, targetSize));
  const ImVec2 itemMin = ImGui::GetItemRectMin();
  const ImVec2 itemMax = ImGui::GetItemRectMax();
  const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::EndDisabled();
  drawIcon(itemMin, itemMax,
           enabled ? (selected ? theme.accentDefault : theme.textPrimary) : theme.textDisabled);
  if (selected) {
    ImGui::GetWindowDrawList()->AddRect(itemMin, itemMax, theme.accentDefault, theme.radiusControl,
                                        0, 1.5f);
  }
  if (hovered) {
    ImGui::SetTooltip("%s", tooltip);
  }
  if (selected) {
    ImGui::PopStyleColor(2);
  }
  return enabled && clicked;
}

enum class TransportIcon { Play, Pause, Record, Stop, Save, Close };

bool TransportButton(const char* id, TransportIcon icon, const char* tooltip, bool enabled = true) {
  return RenderToolbarIconButton(
      id, 32.0f, tooltip, enabled, false, [=](ImVec2 min, ImVec2 max, ImU32 color) {
        const ImVec2 c((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
        const auto pt = [&](float x, float y) { return ImVec2(c.x + x, c.y + y); };
        auto* draw = ImGui::GetWindowDrawList();
        switch (icon) {
          case TransportIcon::Play:
            draw->AddTriangleFilled(pt(-4, -6), pt(6, 0), pt(-4, 6), color);
            break;
          case TransportIcon::Pause:
            draw->AddRectFilled(pt(-5, -6), pt(-1, 6), color, 1);
            draw->AddRectFilled(pt(1, -6), pt(5, 6), color, 1);
            break;
          case TransportIcon::Record: draw->AddCircle(c, 6, color, 0, 2); break;
          case TransportIcon::Stop: draw->AddRectFilled(pt(-5, -5), pt(5, 5), color, 1); break;
          case TransportIcon::Close:
            draw->AddLine(pt(-5, -5), pt(5, 5), color, 2);
            draw->AddLine(pt(-5, 5), pt(5, -5), color, 2);
            break;
          case TransportIcon::Save:
            draw->AddLine(pt(0, -7), pt(0, 2), color, 2);
            draw->AddPolyline(std::array{pt(-4, -1), pt(0, 3), pt(4, -1)}.data(), 3, color, 0, 2);
            draw->AddPolyline(std::array{pt(-6, 3), pt(-6, 6), pt(6, 6), pt(6, 3)}.data(), 4, color,
                              0, 2);
            break;
        }
      });
}

constexpr float kSessionRecordingToolbarHeight = 54.0f;
}  // namespace

std::optional<float> EditorShell::nextSessionRecordingWake() const {
  if (sessionRecordingStart_) {
    const auto now = std::chrono::steady_clock::now();
    const auto nextSecond =
        *sessionRecordingStart_ +
        std::chrono::floor<std::chrono::seconds>(now - *sessionRecordingStart_) +
        std::chrono::seconds(1);
    const auto wakeAt =
        sessionTrailingCapture_ ? std::min(nextSessionCapture_, nextSecond) : nextSecond;
    return std::chrono::duration<float>(wakeAt - now).count();
  }
  return std::nullopt;
}

std::optional<float> EditorShell::nextSessionCountdownWake() const {
  if (!sessionCountdownEnd_) {
    return std::nullopt;
  }
  const auto remaining = *sessionCountdownEnd_ - std::chrono::steady_clock::now();
  const auto digit = std::chrono::ceil<std::chrono::seconds>(remaining);
  if (digit.count() <= 0) {
    return 0.0f;
  }
  return std::chrono::duration<float>(remaining - (digit - std::chrono::seconds(1))).count();
}

void EditorShell::advanceSessionCountdown() {
  if (!sessionCountdownEnd_) {
    return;
  }
  if (!canStartSessionRecording()) {
    sessionCountdownEnd_.reset();
    return;
  }
  if (std::chrono::steady_clock::now() >= *sessionCountdownEnd_) {
    sessionCountdownEnd_.reset();
    startSessionRecording();
  }
}

bool EditorShell::takeSessionEscape() {
  if ((!sessionCountdownEnd_ && !sessionRecordingStart_) ||
      !ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    return false;
  }
  ImGui::SetKeyOwner(ImGuiKey_Escape, ImHashStr("DonnerRecordingEscape"),
                     ImGuiInputFlags_LockThisFrame);
  sessionStopRequested_ = sessionRecordingStart_.has_value();
  sessionCountdownEnd_.reset();
  window_.wakeEventLoop();
  return true;
}

void EditorShell::renderSessionRecordingToolbar(float menuBottom) {
  if (!sessionRecordingToolbarOpen_) {
    return;
  }
  const EditorTheme& theme = EditorTheme::Active();
  const auto& viewport = interactionController_.viewport();
  const auto visible = SessionSvgRecording::CaptureRegion(viewport, std::nullopt);
  const auto corner = visible.isEmpty() ? viewport.paneOrigin : visible.topLeft;
  const float top =
      std::max(menuBottom, static_cast<float>(corner.y) - kSessionRecordingToolbarHeight);
  ImGui::SetNextWindowPos(ImVec2(static_cast<float>(corner.x), top + 6.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 5.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, theme.radiusContainer);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, theme.surfaceRaised);
  ImGui::PushStyleColor(ImGuiCol_Border, theme.borderStrong);
  constexpr ImGuiWindowFlags kToolbarFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
      ImGuiWindowFlags_NoScrollbar;
  ImGui::Begin("##session_recording_toolbar", nullptr, kToolbarFlags);
  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar(3);

  if (std::exchange(sessionStopRequested_, false)) {
    requestExportSessionRecording();
  }
  advanceSessionCountdown();
  renderSessionRecordingControls();
  ImGui::End();
}

void EditorShell::renderSessionRecordingControls() {
  if (sessionCountdownEnd_) {
    const auto remaining = *sessionCountdownEnd_ - std::chrono::steady_clock::now();
    const int digit = std::clamp(
        static_cast<int>(std::chrono::ceil<std::chrono::seconds>(remaining).count()), 1, 3);
    if (TransportButton("##cancel_countdown", TransportIcon::Stop, "Cancel countdown")) {
      sessionCountdownEnd_.reset();
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%d", digit);
  } else if (sessionRecordingStart_) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::steady_clock::now() - *sessionRecordingStart_)
                             .count();
    if (TransportButton("##stop_recording", TransportIcon::Stop,
                        "Stop recording and save SVG (Esc)")) {
      requestExportSessionRecording();
    }
    ImGui::SameLine();
    ImGui::Dummy({12, 32});
    ImGui::GetWindowDrawList()->AddCircleFilled(ImGui::GetItemRectMin() + ImVec2(6, 16), 5,
                                                EditorTheme::Active().destructive);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%02d:%02d", static_cast<int>(elapsed / 60), static_cast<int>(elapsed % 60));
  } else {
    if (TransportButton("##record_session", TransportIcon::Record,
                        "Start recording after a three-second countdown",
                        canStartSessionRecording())) {
      sessionCountdownEnd_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
      window_.wakeEventLoop();
    }
    if (!sessionRecording_.empty()) {
      ImGui::SameLine();
      if (TransportButton("##save_recording", TransportIcon::Save, "Save recorded SVG")) {
        requestExportSessionRecording();
      }
    }
  }
  ImGui::SameLine();
  if (TransportButton("##close_recording", TransportIcon::Close,
                      sessionRecordingStart_ ? "Stop recording and close toolbar"
                                             : "Close recording toolbar")) {
    stopSessionRecording(std::chrono::steady_clock::now());
    sessionRecordingToolbarOpen_ = false;
    window_.wakeEventLoop();
  }
}

void EditorShell::renderSessionRecordingNotice() {
  if (!sessionRecordingNotice_.empty()) {
    ImGui::OpenPopup("Session Recording");
  }
  if (ImGui::BeginPopupModal("Session Recording", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::TextUnformatted(sessionRecordingNotice_.c_str());
    const bool exportRecording =
        !sessionRecording_.empty() && ImGui::Button("Export Animated SVG...");
    if (!sessionRecording_.empty()) {
      ImGui::SameLine();
    }
    if (ImGui::Button("OK") || exportRecording) {
      ImGui::CloseCurrentPopup();
      sessionRecordingNotice_.clear();
      if (exportRecording) {
        requestExportSessionRecording();
      }
    }
    ImGui::EndPopup();
  }
}

void EditorShell::queueNativeSaveSelection(std::string path) {
  dialogPresenter_.consumeSaveFileModalRequest();
  pendingNativeSavePath_ = std::move(path);
  pendingNativeSaveDocumentGeneration_ =
      app_.hasDocument() ? app_.document().documentGeneration() : 0;
  pendingNativeSaveDeadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  window_.wakeEventLoop();
}

EditorShell::NativeSaveOutcome EditorShell::tryPendingNativeSave(std::string* error) {
  error->clear();
  if (!pendingNativeSavePath_.has_value()) {
    *error = "No native save path was selected.";
    return NativeSaveOutcome::Failed;
  }
  if (std::chrono::steady_clock::now() >= pendingNativeSaveDeadline_) {
    pendingNativeSavePath_.reset();
    saveTarget_ = SaveTarget::Document;
    *error = "Saving timed out while rendering or fonts were being prepared. Try again.";
    return NativeSaveOutcome::Failed;
  }
  if (saveTarget_ != SaveTarget::Session &&
      (!app_.hasDocument() ||
       app_.document().documentGeneration() != pendingNativeSaveDocumentGeneration_)) {
    pendingNativeSavePath_.reset();
    saveTarget_ = SaveTarget::Document;
    *error = "The document changed after choosing a save location. Choose a location again.";
    return NativeSaveOutcome::Failed;
  }

  bool retryWhenReady = false;
  const bool saved = trySaveDialogPath(*pendingNativeSavePath_, error, &retryWhenReady);
  if (saved) {
    pendingNativeSavePath_.reset();
    return NativeSaveOutcome::Saved;
  }
  if (retryWhenReady) {
    pendingNativeSaveDocumentGeneration_ = app_.document().documentGeneration();
    return NativeSaveOutcome::Deferred;
  }

  pendingNativeSavePath_.reset();
  saveTarget_ = SaveTarget::Document;
  return NativeSaveOutcome::Failed;
}

void EditorShell::servicePendingNativeSave() {
  if (!pendingNativeSavePath_.has_value()) {
    return;
  }
  std::string error;
  if (tryPendingNativeSave(&error) == NativeSaveOutcome::Failed) {
    nativeDialogs_.showSaveError(window_.rawHandle(), error);
    resetFileDialogInput();
  }
}

void EditorShell::requestSave() {
  if (!options_.allowFileSystemActions ||
      (BrowserFileDialog::available() && (browserDialogs_.pending() || browserSavePending_))) {
    return;
  }
  if (BrowserFileDialog::available()) {
    saveTarget_ = SaveTarget::Document;
    requestBrowserSave(false);
    return;
  }
  pendingNativeSavePath_.reset();
  saveTarget_ = SaveTarget::Document;
  if (!app_.currentFilePath().has_value()) {
    requestSaveAs();
    return;
  }

  std::string error;
  if (!trySavePath(*app_.currentFilePath(), &error)) {
    requestSaveAs(std::move(error));
  }
}

void EditorShell::requestRevert() {
  if (!app_.hasDocument() || !app_.isDirty() || app_.cleanSourceText().empty()) {
    return;
  }

  cancelPendingSampleLoad();

  const std::string source(app_.cleanSourceText());
  if (!app_.revertToCleanSource()) {
    return;
  }

  textEditor_.setText(source);
  textEditor_.resetTextChanged();
  resetPresentationForLoadedDocument(textEditor_.getText());
  updateWindowTitle();
  window_.wakeEventLoop();
}

void EditorShell::requestBrowserSave(bool saveAs) {
  if (browserDialogs_.pending() || browserSavePending_ ||
      (saveTarget_ != SaveTarget::Session && !app_.hasDocument())) {
    return;
  }
  browserSaveSessionId_ = documentSessionId_;
  const std::string suggested = dialogPresenter_.saveFileModalRequested()
                                    ? dialogPresenter_.pendingSaveFilePath()
                                    : app_.currentFilePath().value_or("untitled.svg");
  dialogPresenter_.consumeSaveFileModalRequest();
  browserDialogs_.chooseSaveTarget(suggested, saveAs || !app_.currentFilePath().has_value(),
                                   saveTarget_ == SaveTarget::Document);
}

void EditorShell::consumeBrowserFileResult(BrowserFileDialog::Result result) {
  if (result.operation != BrowserFileDialog::Operation::Write) {
    resetFileDialogInput();
  }
  if (result.status != BrowserFileDialog::Status::Success &&
      result.status != BrowserFileDialog::Status::Downloaded) {
    browserSavePending_ = false;
    browserSavedSource_.reset();
    saveTarget_ = SaveTarget::Document;
    if (result.status == BrowserFileDialog::Status::Failed) {
      BrowserFileDialog::reportError(result.error.empty() ? "The file operation failed."
                                                          : result.error);
    }
    return;
  }
  if (result.operation == BrowserFileDialog::Operation::Open) {
    std::string error;
    cancelPendingSampleLoad();
    const bool accepted = tryLoadSource(result.source, result.name, &error);
    browserDialogs_.acceptOpen(accepted);
    if (!accepted) {
      BrowserFileDialog::reportError(error);
    }
    updateWindowTitle();
  } else if (result.operation == BrowserFileDialog::Operation::ChooseSaveTarget ||
             result.operation == BrowserFileDialog::Operation::ChooseExportTarget) {
    browserSavePending_ = true;
    browserSaveDeadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  } else {
    finishBrowserSave(result);
  }
}

void EditorShell::finishBrowserSave(const BrowserFileDialog::Result& result) {
  if (result.status == BrowserFileDialog::Status::Success && browserSavedSource_ &&
      app_.hasDocument() && documentSessionId_ == browserSaveSessionId_ &&
      saveTarget_ == SaveTarget::Document) {
    const std::string currentSource = textEditor_.getText();
    app_.setCurrentFilePath(result.name);
    app_.setCleanSourceText(CanonicalizeForTextEditor(*browserSavedSource_));
    app_.syncDirtyFromSource(currentSource);
    if (app_.document().hasPendingMutations() || app_.document().hasUnmirroredSourceDeltas() ||
        documentSyncController_.hasPendingWritebacks() ||
        app_.document().currentFrameVersion() != browserSavedFrameVersion_) {
      app_.markDirty();
    }
    activeSampleId_.clear();
    updateWindowTitle();
  }
  if (saveTarget_ == SaveTarget::Session) {
    sessionRecording_ = {};
  }
  browserSavedSource_.reset();
  saveTarget_ = SaveTarget::Document;
}

std::optional<std::string> EditorShell::prepareBrowserSaveSource(std::string* error, bool* retry) {
  if (saveTarget_ != SaveTarget::Session &&
      (!app_.hasDocument() || documentSessionId_ != browserSaveSessionId_)) {
    *error = "The document changed after choosing a save location. Save again.";
    return std::nullopt;
  }
  if (std::chrono::steady_clock::now() >= browserSaveDeadline_) {
    *error = "Saving timed out while preparing the document. Try again.";
    return std::nullopt;
  }
  if (saveTarget_ == SaveTarget::Session) {
    return sessionRecording_.toSvg(sessionRecordingEnd_);
  }
  if (saveTarget_ != SaveTarget::Document) {
    return prepareViewportExportSource(error, retry);
  }
  if (synchronizeSourceBeforeSave(error, retry)) {
    return std::string(app_.document().document().source());
  }
  return std::nullopt;
}

void EditorShell::servicePendingBrowserSave() {
  if (!browserSavePending_) {
    return;
  }
  std::string error;
  bool retry = false;
  const std::optional<std::string> source = prepareBrowserSaveSource(&error, &retry);
  if (retry) {
    if (!renderCoordinator_.renderWorker().isBusyWithIdleWake()) {
      window_.wakeEventLoop();
    }
    return;
  }
  browserSavePending_ = false;
  if (source) {
    if (saveTarget_ == SaveTarget::Document) {
      browserSavedSource_ = *source;
      browserSavedFrameVersion_ = app_.document().currentFrameVersion();
    }
    if (browserDialogs_.write(*source)) {
      return;
    }
  } else {
    BrowserFileDialog::reportError(error);
  }
  browserSavedSource_.reset();
  saveTarget_ = SaveTarget::Document;
}

bool EditorShell::serviceBrowserDialogs() {
  if (!BrowserFileDialog::available()) {
    return false;
  }
  if (auto result = browserDialogs_.takeResult()) {
    consumeBrowserFileResult(std::move(*result));
  }
  servicePendingBrowserSave();
  if (browserDialogs_.pending() || browserSavePending_) {
    return true;
  }
  if (dialogPresenter_.openFileModalRequested()) {
    dialogPresenter_.consumeOpenFileModalRequest();
    saveTarget_ = SaveTarget::Document;
    browserDialogs_.open();
  } else if (dialogPresenter_.saveFileModalRequested()) {
    requestBrowserSave(true);
  }
  return true;
}

void EditorShell::resetFileDialogInput() {
  // The dialog swallowed the button release, so finish a tool drag as a release would.
  if (Tool* tool = dragTool()) {
    toolDragReplayDriven_ = false;
    lastToolDragInput_.reset();
    if (tool->finishDraft(app_)) {
      flushQueuedMutationAndRefreshOverlay();
    }
  }
  if (selectTool_.isDragging()) {
    selectTool_.onMouseUp(app_, Vector2d::Zero());
  }
  selectTool_.cancelMarquee();
  interactionController_.clearPendingClick();
  pendingSelectClickStartSeconds_.reset();
  std::ignore = interactionController_.updatePanState(false, false, false, false, ImVec2());
  inputBridge_.clear();
  ImGuiIO& io = ImGui::GetIO();
  io.ClearEventsQueue();
  io.ClearInputKeys();
  io.ClearInputMouse();
  io.MouseDelta = ImVec2();
  for (int button = 0; button < IM_ARRAYSIZE(io.MouseDown); ++button) {
    io.MouseClicked[button] = false;
    io.MouseReleased[button] = false;
    io.MouseDoubleClicked[button] = false;
    io.MouseClickedCount[button] = 0;
    io.MouseClickedLastCount[button] = 0;
    io.MouseClickedTime[button] = -DBL_MAX;
    io.MouseDragMaxDistanceSqr[button] = 0.0f;
  }
  if (window_.rawHandle() != nullptr) {
    double x = 0.0;
    double y = 0.0;
    glfwGetCursorPos(window_.rawHandle(), &x, &y);

#ifndef __EMSCRIPTEN__
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
      int windowX = 0;
      int windowY = 0;
      glfwGetWindowPos(window_.rawHandle(), &windowX, &windowY);
      x += windowX;
      y += windowY;
    }
#endif
    io.AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
  }
}

void EditorShell::serviceNativeDialogs() {
  if (discardDisabledFileDialogRequests()) {
    return;
  }
  if (serviceBrowserDialogs()) {
    return;
  }
  if (!nativeDialogs_.available()) {
    return;  // Remaining platforms use the in-editor open/save modal.
  }

  if (dialogPresenter_.openFileModalRequested()) {
    pendingNativeSavePath_.reset();
    saveTarget_ = SaveTarget::Document;
  } else {
    servicePendingNativeSave();
  }

  if (dialogPresenter_.openFileModalRequested()) {
    dialogPresenter_.consumeOpenFileModalRequest();
    const std::optional<std::string> chosen =
        nativeDialogs_.openFile(window_.rawHandle(), app_.currentFilePath());
    resetFileDialogInput();
    if (chosen.has_value()) {
      std::string error;
      if (!tryOpenPath(*chosen, &error)) {
        // Surface the failure through the in-editor modal, pre-filled so the
        // user can retry or correct the path.
        dialogPresenter_.requestOpenFile(std::make_optional(*chosen));
        dialogPresenter_.setOpenFileError(std::move(error));
      }
    }
    window_.wakeEventLoop();
  }

  if (dialogPresenter_.saveFileModalRequested()) {
    const std::string suggested = dialogPresenter_.pendingSaveFilePath();
    dialogPresenter_.consumeSaveFileModalRequest();
    const std::optional<std::string> suggestedOpt =
        suggested.empty() ? std::nullopt : std::make_optional(suggested);
    const std::optional<std::string> chosen =
        nativeDialogs_.saveFile(window_.rawHandle(), suggestedOpt);
    resetFileDialogInput();
    if (chosen.has_value()) {
      queueNativeSaveSelection(*chosen);
      servicePendingNativeSave();
    } else {
      saveTarget_ = SaveTarget::Document;
    }
    window_.wakeEventLoop();
  }
}

bool EditorShell::discardDisabledFileDialogRequests() {
  if (options_.allowFileSystemActions) {
    return false;
  }
  if (dialogPresenter_.openFileModalRequested()) {
    dialogPresenter_.consumeOpenFileModalRequest();
  }
  if (dialogPresenter_.saveFileModalRequested()) {
    dialogPresenter_.consumeSaveFileModalRequest();
  }
  return true;
}

void EditorShell::updateWindowTitle() {
  std::optional<std::string> documentName;
  if (!app_.currentFilePath().has_value() && !activeSampleId_.empty()) {
    if (const EditorSample* sample = FindEditorSample(activeSampleId_)) {
      documentName = std::string(sample->title) + " Sample";
    }
  }
  const WindowChromeState chromeState{.filePath = app_.currentFilePath(),
                                      .documentName = std::move(documentName),
                                      .edited = app_.isDirty()};

  // On platforms with native title-bar chrome (macOS) the edited "dot" and
  // proxy icon are shown by the OS, so keep them out of the title text.
  const bool nativeChrome = NativeWindowChromeAvailable();
  std::string title = ComposeWindowTitle(chromeState, /*showEditedDotInText=*/!nativeChrome);
  if (sessionRecordingStart_) {
    title += " (Recording)";
  }
  if (title != lastWindowTitle_) {
    window_.setTitle(title);
    lastWindowTitle_ = std::move(title);
  }

  ApplyNativeWindowChrome(window_.rawHandle(), chromeState);
}

void EditorShell::requestHistoryAction(HistoryAction action) {
  pendingHistoryActions_.push_back(action);
  applyPendingHistoryActions();
  if (!pendingHistoryActions_.empty()) {
    window_.wakeEventLoop();
  }
}

void EditorShell::applyPendingHistoryActions() {
  if (pendingHistoryActions_.empty() || renderCoordinator_.renderWorker().isBusy()) {
    return;
  }
  // A finished draft whose flush waited for the renderer lands, with its undo step, before undo.
  if (app_.document().hasPendingMutations()) {
    flushQueuedMutationAndRefreshOverlay();
  }

  bool applied = false;
  while (!pendingHistoryActions_.empty()) {
    const HistoryAction action = pendingHistoryActions_.front();
    pendingHistoryActions_.pop_front();
    // Applied, not requested, is when a draft matters: one can start while a request waits for
    // the renderer.
    applied = app_.applyHistoryAction(action == HistoryAction::Undo, toolDraftLive(), [this] {
      finishToolDraftsExcept(std::nullopt);
    }) || applied;
  }
  if (applied) {
    requestRenderAtEndOfFrame_ = true;
  }
}

void EditorShell::applyMenuHistoryActions(const MenuBarActions& menuActions,
                                          bool sourcePaneFocused) {
  if (menuActions.undo) {
    if (sourcePaneFocused) {
      textEditor_.undo();
    } else {
      requestHistoryAction(HistoryAction::Undo);
    }
  }
  if (menuActions.redo) {
    if (sourcePaneFocused) {
      textEditor_.redo();
    } else {
      requestHistoryAction(HistoryAction::Redo);
    }
  }
}

void EditorShell::applySessionRecordingToolbarAction(const MenuBarActions& menuActions) {
  if (menuActions.openSessionRecording) {
    openSessionRecordingToolbar();
  }
}

void EditorShell::openSessionRecordingToolbar() {
  sessionRecordingToolbarOpen_ = true;
  window_.wakeEventLoop();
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
    // Same canonical canvas Select-All path as the Cmd+A shortcut.
    selectAllCanvasElements();
  }
  if (menuActions.deselectAll) {
    // Source/XML pane focused: collapse the text selection to the caret, mirroring the
    // focus-aware Cmd+Shift+A shortcut.
    textEditor_.clearSelection();
  }
  if (menuActions.deselectAllCanvas) {
    // Same canonical clear path as the Cmd+Shift+A shortcut and Escape.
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
    // Push the new mode to the worker and post a render; the worker tears
    // down or reconstructs the compositor at the start of that iteration.
    renderCoordinator_.renderWorker().setCompositedRenderingMode(compositedRenderingMode_);
    // Reconstruction restarts compositor tile generations, so a refreshed
    // tile can arrive carrying an id+generation the texture cache has already
    // seen with different pixels. Drop uploaded textures the same way a
    // document load does.
    textures_.resetComposited();
    renderCoordinator_.requestPresentationRefresh();
    requestRenderAtEndOfFrame_ = true;
  }
  applyOverlayStateChanges(compositorTileOverlayBeforeMenu, geometryDebugOverlayBeforeMenu);
  // DockSpace layout controls: toggle the lock or request a rebuild of the
  // default layout. renderDockSpaceHost consumes the reset request next frame.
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

void EditorShell::applyOverlayStateChanges(bool compositorTileOverlayBefore,
                                           bool geometryDebugOverlayBefore) {
  if (geometryDebugOverlay_ != geometryDebugOverlayBefore) {
    // Push the new overlay state to the worker and post a render. Geometry
    // debug uses a flat full-document pass while enabled; disabling it resets
    // that state and restores normal retained selection promotion.
    renderCoordinator_.renderWorker().setGeometryDebugOverlayEnabled(geometryDebugOverlay_);
    // A composited tile's uploaded texture is keyed on the document frame version, on the
    // assumption that identical version plus identical dimensions means identical pixels. This
    // toggle breaks that assumption: it repaints the same document version with a renderer-side
    // wireframe pass, so the refreshed full-canvas tile arrives with an identity the cache has
    // already seen and the stale pre-toggle texture keeps being presented. Drop the uploaded
    // textures the same way a document load does, so the next render's pixels are the ones that
    // reach the canvas.
    textures_.resetComposited();
    renderCoordinator_.requestPresentationRefresh();
    requestRenderAtEndOfFrame_ = true;
  }
  if (compositorTileOverlay_ && compositorTileOverlay_ != compositorTileOverlayBefore) {
    // The first direct-surface frame can land before deferred compositor cache warmup. Request one
    // metadata-publishing frame so the UI-side overlay has tile geometry to draw.
    renderCoordinator_.requestPresentationRefresh();
    requestRenderAtEndOfFrame_ = true;
  }
  if (compositorTileOverlay_ != compositorTileOverlayBefore ||
      geometryDebugOverlay_ != geometryDebugOverlayBefore) {
    window_.wakeEventLoop();
  }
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

void EditorShell::handleFileShortcuts(bool anyPopupOpen, bool cmd, bool shift) {
  if (anyPopupOpen || !cmd) {
    return;
  }

  if (!shift && ImGui::IsKeyPressed(ImGuiKey_N, /*repeat=*/false)) {
    cancelSampleThumbnailGeneration();
    cancelPendingSampleLoad();
    requestNewDocument();
  }

  if (ShouldRequestOpenShortcut(options_.allowFileSystemActions, anyPopupOpen, cmd, shift,
                                ImGui::IsKeyPressed(ImGuiKey_O, /*repeat=*/false))) {
    dialogPresenter_.requestOpenFile(app_.currentFilePath());
  }

  if (!shift && ImGui::IsKeyPressed(ImGuiKey_Q, /*repeat=*/false)) {
    glfwSetWindowShouldClose(window_.rawHandle(), GLFW_TRUE);
  }

  if (ShouldRequestSaveShortcut(options_.allowFileSystemActions, anyPopupOpen, cmd,
                                ImGui::IsKeyPressed(ImGuiKey_S, /*repeat=*/false))) {
    if (shift) {
      requestSaveAs();
    } else {
      requestSave();
    }
  }
}

void EditorShell::applyZoomActions(const MenuBarActions& actions) {
  if (actions.zoomIn) {
    if (interactionController_.applyZoom(kKeyboardZoomStep,
                                         interactionController_.viewport().paneCenter())) {
      requestRenderAtEndOfFrame_ = true;
    }
  }
  if (actions.zoomOut) {
    if (interactionController_.applyZoom(1.0 / kKeyboardZoomStep,
                                         interactionController_.viewport().paneCenter())) {
      requestRenderAtEndOfFrame_ = true;
    }
  }
  if (actions.zoomToFit) {
    // Fitting needs the render pane's content region, which is only known once the pane lays out;
    // the geometry seeded before shortcuts run still includes the pane's window padding.
    zoomToFitPending_ = true;
    requestRenderAtEndOfFrame_ = true;
    window_.wakeEventLoop();
  }
  if (actions.actualSize) {
    if (interactionController_.resetToActualSize()) {
      requestRenderAtEndOfFrame_ = true;
    }
  }
  applySourceFontSizeActions(actions);
}

void EditorShell::applySourceFontSizeActions(const MenuBarActions& actions) {
  if (actions.increaseSourceFontSize) {
    sourceFontSizePercent_ = std::min(sourceFontSizePercent_ + 10, 300);
  }
  if (actions.decreaseSourceFontSize) {
    sourceFontSizePercent_ = std::max(sourceFontSizePercent_ - 10, 50);
  }
  if (actions.resetSourceFontSize) {
    sourceFontSizePercent_ = 100;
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

  // An in-canvas text editing session captures the keyboard: typing, caret
  // movement, style toggles, and Escape all act on the session, and no
  // global shortcut may fire underneath it (Backspace would otherwise
  // delete the text element being edited). An active ImGui text widget
  // (e.g. the inspector's font fields) keeps its own keyboard focus.
  if (activeTool_ == ToolId::Text && textTool_.isEditing() && !anyPopupOpen && !sourcePaneFocused &&
      !ImGui::GetIO().WantTextInput) {
    handleTextEditingKeyboard();
    return;
  }

  handleFileShortcuts(anyPopupOpen, cmd, shift);

  // Active inspector fields own editing shortcuts, including select-all, clipboard, and undo.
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
    // Cmd+0 fits and Cmd+1 shows actual size, as in Illustrator. In the source pane Cmd+0 resets
    // the font size instead.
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

  // Paint-order (z-order) shortcuts on the selected element: Cmd+] forward,
  // Cmd+[ backward, Cmd+Shift+] to front, Cmd+Shift+[ to back. The reorder is a
  // DOM move; the structured-editing reflection rewrites the source, and the
  // main-loop flush records the undo entry.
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
    // Escape commits the in-canvas text session (an empty session deletes the
    // element) and returns to Select.
    if (textTool_.commit(app_)) {
      refreshAfterToolDrivenFlush();
    }
    activeTool_ = ToolId::Select;
    return;
  }

  if (!anyPopupOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false)) {
    if (app_.editingScope().has_value() && app_.exitGroupEdit()) {
      window_.wakeEventLoop();
    } else if (app_.hasSelection()) {
      app_.clearSelection();
    }
  }

  // Cmd+A ("Select All") is focus-aware. When the source pane owns keyboard focus it selects all
  // text in the XML editor; otherwise it selects every selectable canvas element via the same
  // setSelection() path normal canvas selection uses (so the canvas highlight, source-pane sync,
  // and overlay all update together). The absence of Shift keeps both branches distinct from the
  // Cmd+Shift+A "Deselect All" chord below.
  const bool pressedA = ImGui::IsKeyPressed(ImGuiKey_A, /*repeat=*/false);
  if (CanSelectAllFromSourcePaneShortcut(pressedA, cmd, shift, anyPopupOpen, sourcePaneFocused)) {
    textEditor_.selectAll();
  } else if (CanSelectAllFromCanvasShortcut(
                 pressedA, cmd, shift, anyPopupOpen, sourcePaneFocused,
                 /*canvasHasSelectableElements=*/cachedCanvasHasSelectableElements_)) {
    selectAllCanvasElements();
  }

  // Cmd+Shift+A ("Deselect All") is focus-aware too. When the source pane owns keyboard focus it
  // collapses the text selection to the caret; otherwise it clears the canvas selection through the
  // same canonical clear path Escape uses (clearSelection() == setSelection(nullopt)) so the canvas
  // highlight, source-pane sync, and overlay all update together. The Shift requirement keeps both
  // branches distinct from a plain Cmd+A.
  if (CanDeselectAllFromSourcePaneShortcut(pressedA, cmd, shift, anyPopupOpen, sourcePaneFocused)) {
    textEditor_.clearSelection();
  } else if (CanDeselectAllFromCanvasShortcut(pressedA, cmd, shift, app_.hasSelection(),
                                              anyPopupOpen, sourcePaneFocused)) {
    app_.clearSelection();
  }

  // Shape clipboard shortcuts route through the canvas selection only when the
  // source pane is not focused - the text editor owns Cmd+X/C/V while it has
  // keyboard focus. Cmd+F is Paste in Front (exact-position duplication).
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

bool EditorShell::handleSelectionTextFormatShortcuts(bool cmd, bool shift, bool anyPopupOpen,
                                                     bool sourcePaneFocused) {
  if (!isSelectionToolActive() || sourcePaneFocused || anyPopupOpen || !cmd || shift) {
    return false;
  }
  const std::vector<svg::SVGElement>& selection = app_.selectedElements();
  if (selection.size() != 1u || selection.front().type() != svg::ElementType::Text) {
    return false;
  }
  FormatBarActions actions;
  actions.toggleBold = ImGui::IsKeyPressed(ImGuiKey_B, /*repeat=*/false);
  actions.toggleItalic = ImGui::IsKeyPressed(ImGuiKey_I, /*repeat=*/false);
  actions.toggleUnderline = ImGui::IsKeyPressed(ImGuiKey_U, /*repeat=*/false);
  if (!actions.toggleBold && !actions.toggleItalic && !actions.toggleUnderline) {
    return false;
  }
  FormatBarState state;
  ReadTextFormatState(selection.front(), &state);
  applyFormatBarActions(state, actions);
  return true;
}

void EditorShell::handleHistoryShortcuts(bool pressedZ, bool cmd, bool shift,
                                         bool sourcePaneFocused) {
  if (sourcePaneFocused) {
    return;
  }
  if (pressedZ && cmd && !shift) {
    requestHistoryAction(HistoryAction::Undo);
  } else if (pressedZ && cmd && shift) {
    requestHistoryAction(HistoryAction::Redo);
  }
}

bool EditorShell::canvasHasSelectableElements() {
  if (!app_.hasDocument()) {
    return false;
  }
  return !app_.selectableElements().empty();
}

void EditorShell::selectAllCanvasElements() {
  if (!app_.hasDocument()) {
    return;
  }
  // Route through the same setSelection() path normal selection uses so the canvas highlight,
  // source-pane sync, and overlay all update together. The selectable set is the canonical
  // marquee/Select-All set (every selectable geometry element in the document).
  selectTool_.setDirectSelection(activeTool_ == ToolId::DirectSelect);
  std::vector<svg::SVGElement> targets;
  for (const auto& element : app_.selectableElements()) {
    const auto target = selectTool_.selectionTarget(app_, element);
    if (std::find(targets.begin(), targets.end(), target) == targets.end()) {
      targets.push_back(target);
    }
  }
  app_.setSelection(std::move(targets));
}

void EditorShell::copySelectedShapesToClipboard() {
  if (!app_.hasDocument() || !app_.hasSelection() || shapeClipboard_ == nullptr) {
    return;
  }
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(app_.document().document(), app_.selectedElements());
  if (!payload.has_value()) {
    return;
  }
  shapeClipboard_->setText(payload->toClipboardText());
}

void EditorShell::cutSelectedShapesToClipboard() {
  if (!app_.hasDocument() || shapeClipboard_ == nullptr) {
    return;
  }
  // A draft in progress finishes first, so the cut takes the finished element and the draft does
  // not write it back.
  finishToolDraftsExcept(std::nullopt);
  if (!app_.hasSelection()) {
    return;
  }
  // Copy first; only delete if the copy captured something serializable so a
  // failed copy never silently destroys the selection.
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(app_.document().document(), app_.selectedElements());
  if (!payload.has_value()) {
    return;
  }
  shapeClipboard_->setText(payload->toClipboardText());
  // `deleteSelectionWithUndo` records its own single source-level undo entry and
  // clears the selection, which is exactly the Cut contract (Copy + Delete as
  // one undoable step from the user's perspective).
  std::ignore = app_.deleteSelectionWithUndo();
}

void EditorShell::pasteShapesFromClipboard(bool inFront) {
  if (!app_.hasDocument() || shapeClipboard_ == nullptr) {
    return;
  }
  const std::string clipboardText = shapeClipboard_->getText();
  std::optional<ShapeClipboardPayload> payload = ShapeClipboardPayload::parse(clipboardText);
  if (!payload.has_value()) {
    return;
  }

  svg::SVGDocument& document = app_.document().document();
  if (!document.hasSourceStore()) {
    return;
  }

  // A single selected group/svg is the preferred default-paste parent.
  std::optional<svg::SVGElement> selectedGroup;
  if (!inFront && app_.selectedElements().size() == 1u) {
    const svg::SVGElement& only = app_.selectedElements().front();
    const xml::XMLQualifiedName tag = only.tagName();
    if (tag.name == "g" || tag.name == "svg") {
      selectedGroup = only;
    }
  }

  const std::string sourceBefore(document.source());
  app_.recordDocumentSourceUndoOnNextFlush("Paste shapes", document.svgElement(), sourceBefore);
  app_.applyMutation(
      EditorCommand::PasteShapesCommand(std::move(*payload), inFront, std::move(selectedGroup)));
}

bool EditorShell::selectionIsAllText() const {
  if (!app_.hasSelection()) {
    return false;
  }
  for (const svg::SVGElement& element : app_.selectedElements()) {
    if (element.tagName().name != svg::SVGTextElement::Tag) {
      return false;
    }
  }
  return true;
}

bool EditorShell::formatBarShouldShow() const {
  const std::vector<svg::SVGElement>& selection = app_.selectedElements();
  bool hasSingleTextSelection = false;
  if (selection.size() == 1u && app_.hasDocument()) {
    const bool snapshotShowsBar =
        formatBarSnapshotSelection_ == selection.front() && formatBarSelectionSnapshot_.visible;
    if (auto access = app_.document().document().tryReadAccess(); access.has_value()) {
      // Match refreshFormatBarSnapshot: the bar shows once the text has a
      // computed style, and keeps showing its snapshot while an edit has
      // dropped that style until the next render, so the region the bar
      // reserves for input is always the region it draws.
      hasSingleTextSelection =
          selection.front().type() == svg::ElementType::Text &&
          (selection.front().computedStyleIfPresent() != nullptr || snapshotShowsBar);
    } else {
      hasSingleTextSelection = snapshotShowsBar;
    }
  }
  const bool textEditingActive = activeTool_ == ToolId::Text && textTool_.isEditing();
  return FormatBarShouldShow(hasSingleTextSelection, textEditingActive);
}

void EditorShell::refreshFormatBarSnapshot(const std::optional<svg::SVGElement>& singleSelection) {
  if (!singleSelection.has_value() || !app_.hasDocument()) {
    formatBarSnapshotSelection_ = singleSelection;
    formatBarSelectionSnapshot_ = {};
  } else if (auto access = app_.document().document().tryReadAccess(); access.has_value()) {
    // Read the style the renderer already computed: computing it here would
    // need write access, which this read scope cannot provide. Until a
    // just-selected text has a computed style, keep the previous snapshot.
    const bool isText = singleSelection->type() == svg::ElementType::Text;
    const svg::PropertyRegistry* style =
        isText ? singleSelection->computedStyleIfPresent() : nullptr;
    if (!isText || style != nullptr) {
      formatBarSnapshotSelection_ = singleSelection;
      formatBarSelectionSnapshot_ = {};
      formatBarSelectionSnapshot_.visible = isText;
      if (style != nullptr) {
        ReadTextFormatState(*style, &formatBarSelectionSnapshot_);
      }
    }
  }
}

FormatBarState EditorShell::computeFormatBarState() {
  const std::vector<svg::SVGElement>& selection = app_.selectedElements();
  const std::optional<svg::SVGElement> singleSelection =
      selection.size() == 1u ? std::optional<svg::SVGElement>(selection.front()) : std::nullopt;
  refreshFormatBarSnapshot(singleSelection);

  FormatBarState state = singleSelection == formatBarSnapshotSelection_
                             ? formatBarSelectionSnapshot_
                             : FormatBarState{};
  const bool textEditingActive = activeTool_ == ToolId::Text && textTool_.isEditing();
  state.visible = FormatBarShouldShow(state.visible, textEditingActive);
  if (!state.visible) {
    return state;
  }
  if (textTool_.isEditing()) {
    const TextTool::ActiveStyle activeStyle = textTool_.activeStyle();
    state.bold = activeStyle.bold;
    state.italic = activeStyle.italic;
    state.underline = activeStyle.underline;
  }

  // Preview bitmaps are generated by the low-priority render worker and kept
  // outside ImGui's atlas so the atlas stays unchanged after backend upload.
  state.boldToggleFont = uiFontBold_;
  state.families = BuildFormatBarFamilies(
      fontCatalog().families(),
      [&](const svg::FontFamilyInfo& info) { return fontPreviewForFamily(info.family); });
  updateFormatBarFamilyAvailability(state);
  return state;
}

void EditorShell::updateFormatBarFamilyAvailability(FormatBarState& state) {
  for (auto& family : state.families) {
    family.availability = fontCatalog_.availability(family.name, {}).state;
    if (const auto cached = fontPreviewBitmaps_.find(family.name);
        cached != fontPreviewBitmaps_.end() && !cached->second) {
      family.previewFailed = true;
    }
    if (const auto waiting = waitingFontPreviews_.find(family.name);
        waiting != waitingFontPreviews_.end() &&
        std::ranges::any_of(waiting->second.dependencies, [](const auto& dependency) {
          return dependency.state == svg::FontFaceLoadState::Failed &&
                 dependency.availability.state != svg::FontAssetState::Failed;
        })) {
      family.previewFailed = true;
    }
  }
}

namespace {

bool HasSelectionFormattingAction(const FormatBarActions& actions) {
  return actions.setFontFamily || actions.setFontSize || actions.toggleBold ||
         actions.toggleItalic || actions.toggleUnderline;
}

}  // namespace

void EditorShell::applyFormatBarActions(const FormatBarState& state,
                                        const FormatBarActions& actions) {
  for (const auto& family : actions.retryFontFamilies) {
    retryCatalogFont(family);
  }
  if (!app_.document().hasDocument()) {
    return;
  }
  const bool editing = activeTool_ == ToolId::Text && textTool_.isEditing();

  // Bold/Italic/Underline during an active editing session route to the
  // TextTool style toggles (they add/remove the attribute and flush). Family
  // and size, plus the selection-only B/I/U path, route to the attribute-write
  // seam shared with the Text inspector.
  bool changed = editing && applyTextEditingFormatToggles(actions);

  std::optional<std::string> sourceBeforeSelectionEdit;
  if (!editing && HasSelectionFormattingAction(actions)) {
    sourceBeforeSelectionEdit = std::string(app_.document().document().source());
  }
  const bool selectionChanged =
      ApplyFormatBarActionsToSelection(actions, state, /*routeTogglesToSelection=*/!editing, app_);
  if (selectionChanged && sourceBeforeSelectionEdit.has_value()) {
    app_.recordDocumentSourceUndoOnNextFlush(
        "Format selected text", app_.document().document().svgElement(), *sourceBeforeSelectionEdit,
        /*preserveSelection=*/true);
  }
  changed = selectionChanged || changed;

  if (changed) {
    flushQueuedMutationAndRefreshOverlay();
  }
}

bool EditorShell::applyTextEditingFormatToggles(const FormatBarActions& actions) {
  bool changed = false;
  if (actions.toggleBold) {
    textTool_.toggleBold(app_);
    changed = true;
  }
  if (actions.toggleItalic) {
    textTool_.toggleItalic(app_);
    changed = true;
  }
  if (actions.toggleUnderline) {
    textTool_.toggleUnderline(app_);
    changed = true;
  }
  return changed;
}

bool EditorShell::requireCatalogFontsForSelection() {
  if (!renderCoordinator_.renderWorker().isFontResourceAdoptionSafe()) {
    lastConvertTextError_ = "Fonts or rendering are still being prepared. Try outlining again.";
    return false;
  }
  bool fontsReady = true;
  for (const auto& element : app_.selectedElements()) {
    std::string error;
    if (!requireCatalogFontsForElement(element, &error)) {
      if (fontsReady) {
        lastConvertTextError_ = std::move(error);
      }
      fontsReady = false;
    }
  }
  return fontsReady;
}

void EditorShell::convertSelectedTextToOutlines() {
  if (!app_.hasDocument() || !selectionIsAllText()) {
    return;
  }

  svg::SVGDocument& document = app_.document().document();
  if (!document.hasSourceStore()) {
    return;
  }
  if (!requireCatalogFontsForSelection()) {
    return;
  }
  const std::string sourceBefore(document.source());

  const auto selectedElements = app_.selectedElements();
  auto batch = convertTextsToOutlines(document, selectedElements);
  if (!batch.ok) {
    lastConvertTextError_ = std::move(batch.error);
    return;
  }

  // Build every conversion before applying authored-tree mutations.
  struct PlannedConversion {
    svg::SVGElement text;
    svg::SVGElement parent;
    svg::SVGElement group;
    std::vector<svg::SVGElement> paths;
  };
  std::vector<PlannedConversion> planned;
  size_t conversionIndex = 0;
  for (const svg::SVGElement& element : selectedElements) {
    const std::optional<svg::SVGElement> parent = element.parentElement();
    if (!parent.has_value()) {
      lastConvertTextError_ = "Convert to outlines failed: <text> element has no parent.";
      return;
    }
    ConvertTextToOutlinesResult& result = batch.conversions[conversionIndex++];
    planned.push_back(PlannedConversion{
        .text = element,
        .parent = *parent,
        .group = *result.outlineGroup,
        .paths = std::move(result.outlinePaths),
    });
  }

  // Build each replacement subtree while it is detached. The queued replace
  // inserts the entire group under one structural budget check and deletes
  // the source <text> only after that insertion succeeds. Successful edits
  // emit source deltas and preserve unrelated entity identity; an exceptional
  // failed rollback may reparse the original source as a fail-safe.
  std::vector<EditorCommand::ElementReplacement> commandReplacements;
  std::vector<std::pair<svg::SVGElement, svg::SVGElement>> selectionReplacements;
  commandReplacements.reserve(planned.size());
  selectionReplacements.reserve(planned.size());
  for (PlannedConversion& plan : planned) {
    for (svg::SVGElement& path : plan.paths) {
      plan.group.appendChild(path);
    }
    commandReplacements.push_back(EditorCommand::ElementReplacement{
        .parent = plan.parent, .original = plan.text, .replacement = plan.group});
    selectionReplacements.emplace_back(plan.text, plan.group);
  }
  app_.applyMutation(EditorCommand::ReplaceElementsCommand(std::move(commandReplacements)));

  // Record one undo entry spanning the whole conversion once the queued edits
  // flush, mirroring the deferred source-edit undo used by the pen and text
  // authoring sessions.
  app_.recordDocumentSourceUndoOnNextFlush("Convert text to outlines", document.svgElement(),
                                           sourceBefore);
  app_.selectReplacementsAfterNextFlush(std::move(selectionReplacements));
}

void EditorShell::requestRenderForAcceptedSourceEdit(std::uint64_t documentVersionBeforeTextSync) {
  // Incremental source edits update the DOM directly, bypassing the queued flush render request.
  if (app_.document().currentFrameVersion() != documentVersionBeforeTextSync &&
      !app_.document().lastParseError().has_value()) {
    requestRenderAtEndOfFrame_ |= !showSamplePicker_ || samplePresentationPending_;
  }
}

void EditorShell::renderStructuredCssContextMenu() {
  const auto offset = textEditor_.getByteOffsetAtCoordinates(textEditor_.getCursorPosition());
  const auto target = FindStructuredCssTarget(app_, textEditor_.getText(), offset);
  if (!target || !ImGui::BeginMenu("CSS")) {
    return;
  }

  renderStructuredCssActions(*target);
  ImGui::EndMenu();
}

void EditorShell::renderStructuredCssInspector() {
  if (ImGui::Button("CSS source")) {
    ImGui::OpenPopup("##inspectorCssSource");
  }
  if (!ImGui::BeginPopup("##inspectorCssSource")) {
    return;
  }
  const auto offset = textEditor_.getByteOffsetAtCoordinates(textEditor_.getCursorPosition());
  if (const auto target = FindStructuredCssTarget(app_, textEditor_.getText(), offset)) {
    renderStructuredCssActions(*target);
  } else {
    ImGui::TextDisabled("Place the source cursor on a CSS rule or declaration.");
  }
  ImGui::EndPopup();
}

void EditorShell::renderStructuredCssMoveActions(const StructuredCssTarget& target) {
  ImGui::Separator();
  if (ImGui::MenuItem("Mark CSS item to move")) {
    markedCssMoveSource_ = target;
  }
  if (!markedCssMoveSource_) {
    return;
  }
  const auto documentVersion = app_.document().currentFrameVersion();
  const std::string source = textEditor_.getText();
  const auto move = [&](const char* caption, bool after) {
    const bool enabled = CanMoveStructuredCss(app_, source, *markedCssMoveSource_, target, after);
    return ImGui::MenuItem(caption, nullptr, false, enabled) &&
           MoveStructuredCss(app_, documentSyncController_, textEditor_, *markedCssMoveSource_,
                             target, after);
  };
  if (move("Move marked item before", false) || move("Move marked item after", true)) {
    markedCssMoveSource_.reset();
    requestRenderForAcceptedSourceEdit(documentVersion);
    window_.wakeEventLoop();
  }
}

void EditorShell::renderStructuredCssActions(const StructuredCssTarget& target) {
  const auto select = [&](const char* label, std::optional<SourceByteRange> range) {
    if (ImGui::MenuItem(label, nullptr, false, range.has_value()) && range) {
      setSourcePaneVisible(true);
      textEditor_.selectAndFocus(textEditor_.getCoordinatesAtByteOffset(range->start),
                                 textEditor_.getCoordinatesAtByteOffset(range->end));
    }
  };
  const auto edit = [&](const char* label, StructuredCssOperation operation,
                        std::string_view replacement, bool enabled = true) {
    if (ImGui::MenuItem(label, nullptr, false, enabled)) {
      const auto before = app_.document().currentFrameVersion();
      if (ApplyStructuredCssEdit(app_, documentSyncController_, textEditor_, target, operation,
                                 replacement)) {
        requestRenderForAcceptedSourceEdit(before);
        window_.wakeEventLoop();
      }
    }
  };
  if (!target.inlineStyle) {
    select("Select rule", target.rule);
    select("Edit selector", target.selector);
    edit("Add rule after", StructuredCssOperation::InsertRule, "selector { }");
    edit("Remove rule", StructuredCssOperation::RemoveRule, {});
    ImGui::Separator();
  }
  select("Select declaration", target.declaration);
  select("Edit property name", target.name);
  select("Edit value", target.value);
  edit("Add !important", StructuredCssOperation::AddImportant, {},
       target.value.has_value() && !target.priority);
  edit("Remove !important", StructuredCssOperation::RemoveImportant, {},
       target.priority.has_value());
  edit("Add declaration", StructuredCssOperation::InsertDeclaration, "fill: currentColor;",
       CanInsertStructuredCssDeclaration(app_, textEditor_.getText(), target));
  edit("Remove declaration", StructuredCssOperation::RemoveDeclaration, {},
       target.declaration.has_value());
  renderStructuredCssMoveActions(target);
}

void EditorShell::renderSourceDiagnosticsPanel(float diagnosticsHeight) {
  const auto& diagnostics = textEditor_.sourceDiagnostics();
  const auto sourceHoveredDiagnostic = textEditor_.hoveredSourceDiagnosticId();
  if (diagnosticsHeight > 0.0f) {
    const SourceDiagnosticsPanelAction diagnosticsAction =
        sourceDiagnosticsPanel_.render(diagnostics, sourceHoveredDiagnostic, diagnosticsHeight);
    textEditor_.setActiveSourceDiagnosticId(diagnosticsAction.hoveredId.has_value()
                                                ? diagnosticsAction.hoveredId
                                                : sourceHoveredDiagnostic);
    if (diagnosticsAction.activatedId.has_value()) {
      if (const SourceDiagnostic* diagnostic =
              FindSourceDiagnostic(diagnostics, *diagnosticsAction.activatedId)) {
        textEditor_.selectAndFocus(textEditor_.getCoordinatesAtByteOffset(diagnostic->range.start),
                                   textEditor_.getCoordinatesAtByteOffset(diagnostic->range.end));
        textEditor_.flashSourceRange(diagnostic->range);
      }
    }
  } else {
    textEditor_.setActiveSourceDiagnosticId(std::nullopt);
  }
}

void EditorShell::renderSourcePane(float paneOriginX, float paneOriginY, float paneHeight,
                                   float paneWidth, ImFont* codeFont) {
  constexpr ImGuiWindowFlags kPaneFlags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar;
  ImGui::SetNextWindowPos(ImVec2(paneOriginX, paneOriginY), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(paneWidth, paneHeight), ImGuiCond_Always);
  ImGui::Begin("Source", nullptr, kPaneFlags);
  // TextEditor owns the canonical, edit-remapped diagnostic ranges used for both inline
  // highlighting and panel activation. The controller snapshot remains parse-revision evidence.
  const auto& diagnostics = textEditor_.sourceDiagnostics();
  const float availableHeight = ImGui::GetContentRegionAvail().y;
  const float diagnosticsHeight = diagnostics.empty()
                                      ? 0.0f
                                      : std::min(std::clamp(paneHeight * 0.30f, 118.0f, 220.0f),
                                                 std::max(0.0f, availableHeight - 80.0f));
  ImGui::SetWindowFontScale(static_cast<float>(sourceFontSizePercent_) / 100.0f);
  ImGui::PushFont(codeFont);
  textEditor_.setSourceFocusModeContextMenu(sourceFocusMode_);
  updateSourceStyleDecorations();
  textEditor_.render("##source", ImVec2(0.0f, diagnosticsHeight > 0.0f ? -diagnosticsHeight : 0.0f),
                     /*showBorder=*/false, [this] { renderStructuredCssContextMenu(); });
  updateSourceStructuralDrag();
  applySourceStyleDecorationChipClick();
  if (textEditor_.takeSourceFocusModeContextMenuToggleRequest()) {
    toggleSourceFocusMode();
  }
  if (!sourceStructuralDragElement_.has_value() && !sourceCssDragTarget_) {
    syncSelectionFromSourceCursorIfNeeded();
  }
  ImGui::PopFont();
  ImGui::SetWindowFontScale(1.0f);
  renderSourceDiagnosticsPanel(diagnosticsHeight);
  const bool sourceEditShouldPreserveCursor =
      textEditor_.isTextChanged() && sourceFocusMode_ && textEditor_.isCursorInsideFocusRange();
  if (textEditor_.isTextChanged()) {
    preserveSourceEditFocusCursor_ = sourceEditShouldPreserveCursor;
  }
  const std::vector<svg::SVGElement> selectionBeforeTextSync = app_.selectedElements();
  const std::uint64_t documentVersionBeforeTextSync = app_.document().currentFrameVersion();
  documentSyncController_.handleTextEdits(app_, textEditor_, ImGui::GetIO().DeltaTime);
  requestRenderForAcceptedSourceEdit(documentVersionBeforeTextSync);
  if (sourceEditShouldPreserveCursor && app_.selectedElements() != selectionBeforeTextSync) {
    sourceSelectionOriginatedInText_ = true;
  }
  updateSourceHoverPreview();
  ImGui::End();
}

Box2d EditorShell::toolPaletteScreenRect(const ImVec2& paneOrigin,
                                         const ImVec2& contentRegion) const {
  constexpr float kButtonCount = static_cast<float>(kToolbarTools.size());
  const float buttonSize = adaptiveUiLayout_.toolButtonSize;
  const float paintWidth =
      adaptiveUiLayout_.showPaintControls ? kToolPalettePaintWidgetWidth : 0.0f;
  const float gapCount = adaptiveUiLayout_.showPaintControls ? kButtonCount : kButtonCount - 1.0f;
  const float width = kToolPalettePadding * 2.0f + buttonSize * kButtonCount + paintWidth +
                      kToolPaletteGap * gapCount;
  const float height =
      kToolPalettePadding * 2.0f + (adaptiveUiLayout_.showPaintControls
                                        ? std::max(buttonSize, kToolPalettePaintWidgetHeight)
                                        : buttonSize);
  float visibleContentWidth = contentRegion.x;
  if (const std::optional<Box2d> panelRect = compactPanelScreenRect();
      panelRect.has_value() && adaptiveUiLayout_.panelPlacement == CompactPanelPlacement::Right) {
    visibleContentWidth =
        std::min(visibleContentWidth,
                 std::max(0.0f, static_cast<float>(panelRect->topLeft.x) - paneOrigin.x));
  }
  const float x = paneOrigin.x + std::max(0.0f, (visibleContentWidth - width) * 0.5f);
  const float y = paneOrigin.y + kToolPaletteTopInset;
  return Box2d::FromXYWH(x, y, width, height);
}

std::optional<Box2d> EditorShell::compactPanelScreenRect() const {
  if (!adaptiveUiLayout_.compactTouch() || !compactPanelVisible_) {
    return std::nullopt;
  }
  return Box2d::FromXYWH(adaptiveUiLayout_.panelX, adaptiveUiLayout_.panelY,
                         adaptiveUiLayout_.panelWidth, adaptiveUiLayout_.panelHeight);
}

Box2d EditorShell::canvasFitScreenRect() const {
  const ViewportState& viewport = interactionController_.viewport();
  const Box2d pane(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize);
  const Box2d palette = toolPaletteScreenRect(
      ImVec2(static_cast<float>(viewport.paneOrigin.x), static_cast<float>(viewport.paneOrigin.y)),
      ImVec2(static_cast<float>(viewport.paneSize.x), static_cast<float>(viewport.paneSize.y)));
  // Keep the fitted artboard clear of the palette floating over the top of the canvas.
  const double top = std::max(pane.topLeft.y + kCanvasFitMarginPx,
                              palette.bottomRight.y + kCanvasFitToolPaletteGapPx);
  Vector2d bottomRight = pane.bottomRight - Vector2d(kCanvasFitMarginPx, kCanvasFitMarginPx);
  // The compact touch layout's floating panel covers the right or bottom edge of the canvas.
  if (const std::optional<Box2d> panel = compactPanelScreenRect()) {
    if (adaptiveUiLayout_.panelPlacement == CompactPanelPlacement::Right) {
      bottomRight.x = std::min(bottomRight.x, panel->topLeft.x - kCanvasFitMarginPx);
    } else {
      bottomRight.y = std::min(bottomRight.y, panel->topLeft.y - kCanvasFitMarginPx);
    }
  }
  const Box2d fit(Vector2d(pane.topLeft.x + kCanvasFitMarginPx, top), bottomRight);
  return fit.width() > 0.0 && fit.height() > 0.0 ? fit : pane;
}

Box2d EditorShell::canvasZoomControlScreenRect() const {
  const ViewportState& viewport = interactionController_.viewport();
  char label[16];
  std::snprintf(label, sizeof(label), "%.0f%%", viewport.zoom * 100.0);
  const ImVec2 textSize = ImGui::CalcTextSize(label);
  const float width = std::max(textSize.x + kCanvasZoomPaddingX * 2.0f,
                               adaptiveUiLayout_.compactTouch() ? 44.0f : 0.0f);
  const float height = std::max(textSize.y + kCanvasZoomPaddingY * 2.0f,
                                adaptiveUiLayout_.compactTouch() ? 44.0f : 0.0f);
  const float x = static_cast<float>(viewport.paneOrigin.x) + kCanvasZoomInset;
  const float scrollbarInset =
      adaptiveUiLayout_.showCanvasScrollbars ? static_cast<float>(kCanvasScrollbarRailPx) : 0.0f;
  const float y = static_cast<float>(viewport.paneOrigin.y + viewport.paneSize.y) - height -
                  scrollbarInset - kCanvasZoomInset;
  return Box2d::FromXYWH(x, y, width, height);
}

std::optional<Entity> EditorShell::toolbarPaintSelectionIdentity(
    bool rendererBusy, const svg::SVGDocumentHandle& currentPaintDocument) {
  if (app_.selectedElements().empty()) {
    return std::nullopt;
  }

  if (rendererBusy) {
    // The render worker may be traversing or rebuilding the shared registry. Reuse the stable
    // identity captured before handoff instead of resolving an ElementAnchor against that registry
    // from the UI thread.
    return toolbarPaintSnapshotDocument_ == currentPaintDocument ? toolbarPaintSnapshotSelection_
                                                                 : std::nullopt;
  }

  ++toolbarLiveSelectionIdentityReadsForTesting_;
  return app_.selectedElements().front().entity();
}

void EditorShell::setActivePaintTarget(PaintTarget target) {
  if (activePaintTarget_ == target) {
    return;
  }
  if (activeTool_ == ToolId::Eyedropper) {
    cancelEyedropper(true);
  }
  activePaintTarget_ = target;
  window_.wakeEventLoop();
}

void EditorShell::handlePaintSwatchClicked(PaintTarget target, bool canOpenPopup) {
  if (activePaintTarget_ != target) {
    setActivePaintTarget(target);
    return;
  }
  if (canOpenPopup) {
    ImGui::OpenPopup(target == PaintTarget::Fill ? "##fill_color_picker" : "##stroke_color_picker");
  }
}

bool EditorShell::canArmEyedropper() const {
  return app_.hasDocument() && !canvasInteractionActive() && !selectTool_.isMarqueeing() &&
         !interactionController_.panning();
}

bool EditorShell::armEyedropper(PaintTarget target) {
  if (!canArmEyedropper()) {
    return false;
  }
  if (activeTool_ == ToolId::Eyedropper) {
    if (eyedropperTarget_ == target) {
      return true;
    }
    cancelEyedropper(true);
  }
  setActivePaintTarget(target);
  if (penTool_.commitOpenPath(app_)) {
    flushQueuedMutationAndRefreshOverlay();
  }
  if (textTool_.commit(app_)) {
    refreshAfterToolDrivenFlush();
  }
  previousEyedropperTool_ = activeTool_;
  eyedropperTarget_ = target;
  eyedropperDocumentGeneration_ = app_.document().documentGeneration();
  eyedropperSelection_ = app_.selectedElements();
  interactionController_.clearPendingClick();
  activeTool_ = ToolId::Eyedropper;
  renderCoordinator_.setDocumentPixelCaptureEnabled(true);
  requestRenderAtEndOfFrame_ = true;
  window_.wakeEventLoop();
  return true;
}

void EditorShell::cancelEyedropper(bool restorePreviousTool) {
  if (activeTool_ != ToolId::Eyedropper) {
    return;
  }
  renderCoordinator_.setDocumentPixelCaptureEnabled(false);
  eyedropperSelection_.clear();
  activeTool_ = restorePreviousTool ? previousEyedropperTool_ : ToolId::Select;
  window_.wakeEventLoop();
}

bool EditorShell::handleEyedropperEscape(bool anyPopupOpen) {
  if (!anyPopupOpen && activeTool_ == ToolId::Eyedropper &&
      ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false)) {
    cancelEyedropper(true);
    return true;
  }
  return false;
}

void EditorShell::commitTextToolIfNeeded() {
  if (textTool_.commit(app_)) {
    refreshAfterToolDrivenFlush();
  }
}

bool EditorShell::isSelectionToolActive() const {
  return DescriptorForTool(activeTool_).slot == ToolbarSlot::Selection;
}

Tool* EditorShell::toolObject(ToolId tool) const {
  return toolObjects_[static_cast<std::size_t>(tool)];
}

bool EditorShell::dispatchToolKey(ToolKey key) {
  Tool* const tool = toolObject(activeTool_);
  const ToolKeyResult result =
      tool != nullptr ? tool->onKeyDown(app_, key) : ToolKeyResult::Ignored;
  if (result == ToolKeyResult::HandledWithMutation) {
    flushQueuedMutationAndRefreshOverlay();
  }
  return result != ToolKeyResult::Ignored;
}

bool EditorShell::toolSessionOwnsKeyboard() const {
  const Tool* const tool = toolObject(activeTool_);
  return tool != nullptr && tool->ownsKeyboard();
}

bool EditorShell::toolSessionOwnedKeyboardThisFrame() const {
  return toolSessionKeyboardFrame_ == ImGui::GetFrameCount() || toolSessionOwnsKeyboard();
}

void EditorShell::endLiveToolSession() {
  finishToolDraftsExcept(std::nullopt);
  commitTextToolIfNeeded();
}

void EditorShell::finishToolDraftsExcept(std::optional<ToolId> keep) {
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    Tool* const tool = toolObject(descriptor.id);
    if (descriptor.id != keep && tool != nullptr && tool->finishDraft(app_)) {
      flushQueuedMutationAndRefreshOverlay();
    }
  }
}

void EditorShell::cancelToolGestures() {
  for (Tool* tool : toolObjects_) {
    if (tool != nullptr) {
      tool->cancel();
    }
  }
}

void EditorShell::handleToolShortcuts(bool sourcePaneFocused, bool anyPopupOpen, bool commandDown) {
  // Single-key tool shortcuts fire only without Option or Command held.
  if (sourcePaneFocused || anyPopupOpen || commandDown || ImGui::GetIO().KeyAlt) {
    return;
  }
  handlePaintShortcuts();
  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    if (ImGui::IsKeyPressed(ToolShortcutKey(descriptor.shortcut), /*repeat=*/false)) {
      activateTool(descriptor.id);
      return;
    }
  }
  if (activeTool_ == ToolId::Bone && ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false)) {
    if (boneRigDraft_) {
      clearBoneRigDraft();
    } else {
      activateTool(ToolId::Select);
    }
  }
}

void EditorShell::activateTool(ToolId tool) {
  if (tool == ToolId::Eyedropper) {
    armEyedropper(activePaintTarget_);
    return;
  }
  finishToolDraftsExcept(tool);
  if (tool != ToolId::Text) {
    commitTextToolIfNeeded();
  }
  if (tool != ToolId::Bone) {
    clearBoneRigDraft();
  }
  cancelEyedropper(false);
  activeTool_ = tool;
  // The tool's palette slot shows it from now on, however it was chosen.
  slotTools_[static_cast<std::size_t>(DescriptorForTool(tool).slot)] = tool;
  selectTool_.setDirectSelection(tool == ToolId::DirectSelect);
  if (tool == ToolId::Bone && canToggleMotionTimeline()) {
    if (!motionTimelineOpen_) {
      openMotionTimeline();
    }
    showMotionRig_ = true;
    seekMotionFrame(0);
  }
}

void EditorShell::cancelEyedropperForSessionChange() {
  if (activeTool_ == ToolId::Eyedropper &&
      (!app_.hasDocument() ||
       app_.document().documentGeneration() != eyedropperDocumentGeneration_ ||
       app_.selectedElements() != eyedropperSelection_ || ImGui::GetIO().AppFocusLost)) {
    cancelEyedropper(true);
  }
}

void EditorShell::handleRenderPaneRightClick(bool canvasHovered, const Vector2d& documentPoint) {
  if (activeTool_ == ToolId::Eyedropper) {
    cancelEyedropper(true);
  } else if (canvasHovered) {
    openRenderPaneContextMenu(documentPoint);
  }
}

void EditorShell::handleEyedropperCanvasClick(bool toolEligible, bool spaceHeld,
                                              bool overCanvasScrollbar) {
  if (!ImGui::IsMouseClicked(ImGuiMouseButton_Left) || spaceHeld ||
      interactionController_.panning() || overCanvasScrollbar) {
    return;
  }
  const Vector2d pointer(ImGui::GetMousePos().x, ImGui::GetMousePos().y);
  const ViewportState& viewport = interactionController_.viewport();
  const DocumentPixelCapture* capture = renderCoordinator_.documentPixelCaptureFor(app_, viewport);
  const EditorRasterViewport raster =
      capture != nullptr ? capture->identity.rasterViewport : viewport.rasterViewport();
  const std::optional<Vector2i> pixel = DocumentPixelIndexAtScreenPoint(viewport, raster, pointer);
  if (!toolEligible || !pixel.has_value()) {
    cancelEyedropper(true);
    return;
  }
  if (capture != nullptr && !renderCoordinator_.renderWorker().isBusy()) {
    if (const std::optional<css::RGBA> sampled = ReadDocumentPixel(capture->bitmap, *pixel)) {
      applyPaintColor(eyedropperTarget_, *sampled, /*recordUndo=*/true);
      cancelEyedropper(true);
    }
  }
}

void EditorShell::setEyedropperCursorIfEligible(bool toolEligible) {
  if (activeTool_ == ToolId::Eyedropper && toolEligible) {
    rotateCursorSet_.clearIfActive();
    SetImGuiOsCursorManagementEnabled(true);
    ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
  }
}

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

void EditorShell::applyPaintColor(PaintTarget target, const css::RGBA& color, bool recordUndo) {
  const std::string svgColor = ColorToSvgAttribute(color);
  const std::string_view property = target == PaintTarget::Fill ? "fill" : "stroke";
  if (target == PaintTarget::Fill) {
    app_.setActiveFill(svgColor);
  } else {
    app_.setActiveStroke(svgColor);
  }
  if (toolbarPaintSnapshot_ != nullptr) {
    ToolbarPaintSlotState& slot =
        target == PaintTarget::Fill ? toolbarPaintSnapshot_->fill : toolbarPaintSnapshot_->stroke;
    slot = ToolbarPaintSlotStateForActiveAttribute(svgColor);
  }
  if (app_.hasSelection()) {
    const std::string sourceBefore =
        recordUndo ? std::string(app_.document().document().source()) : std::string();
    if (app_.setStylePropertyOnSelection(property, svgColor)) {
      if (recordUndo) {
        app_.recordDocumentSourceUndoOnNextFlush("Sample document color",
                                                 app_.selectedElements().front(), sourceBefore,
                                                 /*preserveSelection=*/true);
      }
      flushQueuedMutationAndRefreshOverlay();
      return;
    }
  }
  window_.wakeEventLoop();
}

namespace {

void DrawEyedropperPixelGrid(ImDrawList* drawList, const svg::RendererBitmap& bitmap,
                             const Vector2i& center, float left, float top) {
  constexpr int kCells = 11;
  constexpr float kCellSize = 10.0f;
  constexpr float kPadding = 8.0f;
  for (int y = 0; y < kCells; ++y) {
    for (int x = 0; x < kCells; ++x) {
      const float x0 = left + kPadding + x * kCellSize;
      const float y0 = top + kPadding + y * kCellSize;
      const ImVec2 cellMin(x0, y0);
      const ImVec2 cellMax(x0 + kCellSize, y0 + kCellSize);
      drawList->AddRectFilled(
          cellMin, cellMax,
          (x + y) % 2 == 0 ? IM_COL32(212, 214, 218, 255) : IM_COL32(132, 136, 142, 255));
      const Vector2i source(center.x + x - kCells / 2, center.y + y - kCells / 2);
      if (const std::optional<css::RGBA> pixel = ReadDocumentPixel(bitmap, source)) {
        drawList->AddRectFilled(cellMin, cellMax, IM_COL32(pixel->r, pixel->g, pixel->b, pixel->a));
      } else {
        drawList->AddLine(cellMin, cellMax, IM_COL32(62, 65, 72, 220));
      }
    }
  }
  const float centerX = left + kPadding + (kCells / 2) * kCellSize;
  const float centerY = top + kPadding + (kCells / 2) * kCellSize;
  drawList->AddRect(ImVec2(centerX, centerY), ImVec2(centerX + kCellSize, centerY + kCellSize),
                    IM_COL32(255, 255, 255, 255), 0.0f, 0, 2.0f);
  drawList->AddLine(ImVec2(centerX + kCellSize * 0.5f, centerY - 3.0f),
                    ImVec2(centerX + kCellSize * 0.5f, centerY + kCellSize + 3.0f),
                    IM_COL32(0, 0, 0, 255));
  drawList->AddLine(ImVec2(centerX - 3.0f, centerY + kCellSize * 0.5f),
                    ImVec2(centerX + kCellSize + 3.0f, centerY + kCellSize * 0.5f),
                    IM_COL32(0, 0, 0, 255));
}

}  // namespace

void EditorShell::renderEyedropperLoupe(const Vector2d& pointerScreen, const Box2d& paneRect) {
  if (activeTool_ != ToolId::Eyedropper || !paneRect.contains(pointerScreen)) {
    return;
  }
  constexpr int kCells = 11;
  constexpr float kCellSize = 10.0f;
  constexpr float kPadding = 8.0f;
  constexpr float kLabelHeight = 38.0f;
  const float width = kCells * kCellSize + 2.0f * kPadding;
  const float height = kCells * kCellSize + 2.0f * kPadding + kLabelHeight;
  const float left = std::clamp(static_cast<float>(pointerScreen.x) + 18.0f,
                                static_cast<float>(paneRect.topLeft.x),
                                std::max(static_cast<float>(paneRect.topLeft.x),
                                         static_cast<float>(paneRect.bottomRight.x) - width));
  const float top = std::clamp(static_cast<float>(pointerScreen.y) + 18.0f,
                               static_cast<float>(paneRect.topLeft.y),
                               std::max(static_cast<float>(paneRect.topLeft.y),
                                        static_cast<float>(paneRect.bottomRight.y) - height));
  ImDrawList* drawList = ImGui::GetForegroundDrawList();
  const unsigned firstLoupeIndex = drawList->IdxBuffer.Size;
  drawList->PushClipRect(
      ImVec2(static_cast<float>(paneRect.topLeft.x), static_cast<float>(paneRect.topLeft.y)),
      ImVec2(static_cast<float>(paneRect.bottomRight.x),
             static_cast<float>(paneRect.bottomRight.y)),
      true);
  drawList->AddRectFilled(ImVec2(left, top), ImVec2(left + width, top + height),
                          IM_COL32(26, 29, 34, 246), 5.0f);
  drawList->AddRect(ImVec2(left, top), ImVec2(left + width, top + height),
                    IM_COL32(230, 235, 240, 240), 5.0f);

  const DocumentPixelCapture* capture =
      renderCoordinator_.documentPixelCaptureFor(app_, interactionController_.viewport());
  const std::optional<Vector2i> center =
      capture != nullptr
          ? DocumentPixelIndexAtScreenPoint(interactionController_.viewport(),
                                            capture->identity.rasterViewport, pointerScreen)
          : std::nullopt;
  std::string label =
      renderCoordinator_.documentPixelCaptureUnavailable() ? "Unavailable" : "Pending";
  std::string alphaLabel;
  if (capture != nullptr && center.has_value()) {
    if (const std::optional<css::RGBA> sampled = ReadDocumentPixel(capture->bitmap, *center)) {
      label = sampled->toHexString();
      alphaLabel = "Alpha " + std::to_string(sampled->a) + "/255";
    }
    DrawEyedropperPixelGrid(drawList, capture->bitmap, *center, left, top);
  } else if (capture != nullptr) {
    label = "Outside document";
  }
  drawList->AddText(ImVec2(left + kPadding, top + kPadding + kCells * kCellSize + 4.0f),
                    IM_COL32(255, 255, 255, 255), label.c_str());
  if (!alphaLabel.empty()) {
    drawList->AddText(
        ImVec2(left + kPadding, top + kPadding + kCells * kCellSize + 4.0f + ImGui::GetFontSize()),
        IM_COL32(230, 235, 240, 255), alphaLabel.c_str());
  }
  drawList->PopClipRect();
  if (sessionUiCaptureDue()) {
    const auto crop = SessionSvgRecording::CaptureRegion(interactionController_.viewport(),
                                                         sessionRecording_.region());
    sessionControlsSvg_ +=
        CaptureSessionUiShapes(*drawList, firstLoupeIndex, crop, sessionUiTextures_);
  }
}

ToolbarPaintState EditorShell::toolbarPaintStateForFrame(bool rendererBusy, bool authoringSuspended,
                                                         bool* canEditPaint) {
  svg::SVGDocumentHandle currentPaintDocument;
  std::optional<Entity> currentPaintSelection;
  if (app_.hasDocument()) {
    currentPaintDocument = app_.document().document().handle();
    currentPaintSelection = toolbarPaintSelectionIdentity(rendererBusy, currentPaintDocument);
  }
  const bool paintSnapshotMatchesSelection =
      toolbarPaintSnapshot_ != nullptr && toolbarPaintSnapshotDocument_ == currentPaintDocument &&
      toolbarPaintSnapshotSelection_ == currentPaintSelection;
  const FillStrokeWidgetInteractionState interactionState = ResolveFillStrokeWidgetInteractionState(
      app_.hasDocument(), rendererBusy, authoringSuspended, paintSnapshotMatchesSelection);
  *canEditPaint = interactionState.canEdit;
  std::string editorSource;
  std::string documentSource;
  std::optional<std::string_view> sourceForRanges;
  if (*canEditPaint) {
    editorSource = textEditor_.getText();
    documentSource = CanonicalizeForTextEditor(app_.document().document().source());
    if (editorSource == documentSource) {
      sourceForRanges = std::string_view(editorSource);
    }
  }
  // Keep paint snapshots stable throughout gestures and Preview, without reading worker-owned DOM.
  if (interactionState.refreshPaintSnapshot) {
    ToolbarPaintState paintState = ToolbarPaintStateForApp(app_, sourceForRanges);
    toolbarPaintSnapshot_ = std::make_unique<ToolbarPaintState>(paintState);
    toolbarPaintSnapshotDocument_ = std::move(currentPaintDocument);
    toolbarPaintSnapshotSelection_ = currentPaintSelection;
    return paintState;
  }
  return paintSnapshotMatchesSelection ? *toolbarPaintSnapshot_
                                       : ToolbarPaintStateForActivePaint(app_.activePaintStyle());
}

void EditorShell::swapToolbarPaint(const ToolbarPaintState& paintState, bool canEditPaint) {
  if (!canEditPaint) {
    return;
  }
  if (app_.hasSelection()) {
    const std::string fillStr = SvgPaintStringForSlot(paintState.fill);
    const std::string strokeStr = SvgPaintStringForSlot(paintState.stroke);
    app_.setActiveFill(strokeStr);
    app_.setActiveStroke(fillStr);
    if (toolbarPaintSnapshot_ != nullptr) {
      std::swap(toolbarPaintSnapshot_->fill, toolbarPaintSnapshot_->stroke);
    }
    const std::string sourceBefore(app_.document().document().source());
    const std::pair<std::string_view, std::string_view> paints[] = {{"fill", strokeStr},
                                                                    {"stroke", fillStr}};
    if (app_.setStylePropertiesOnSelection(paints)) {
      app_.recordDocumentSourceUndoOnNextFlush("Swap fill and stroke",
                                               app_.selectedElements().front(), sourceBefore);
      flushQueuedMutationAndRefreshOverlay();
    } else {
      window_.wakeEventLoop();
    }
    return;
  }
  const ActivePaintStyle current = app_.activePaintStyle();
  app_.setActiveFill(current.stroke);
  app_.setActiveStroke(current.fill);
  window_.wakeEventLoop();
}

void EditorShell::setActivePaintNone() {
  const bool fillIsActive = activePaintTarget_ == PaintTarget::Fill;
  if (app_.hasSelection() && !clearSelectionPaint(fillIsActive)) {
    window_.wakeEventLoop();
    return;
  }
  if (fillIsActive) {
    app_.setActiveFill("none");
  } else {
    app_.setActiveStroke("none");
  }
  if (toolbarPaintSnapshot_ != nullptr) {
    ToolbarPaintSlotState& slot =
        fillIsActive ? toolbarPaintSnapshot_->fill : toolbarPaintSnapshot_->stroke;
    slot = ToolbarPaintSlotStateForActiveAttribute("none");
  }
  window_.wakeEventLoop();
}

bool EditorShell::clearSelectionPaint(bool fill) {
  std::string label = fill ? "Set fill to none" : "Set stroke to none";
  if (app_.document().hasPendingMutations()) {
    // Queued edits are not applied yet, so the paint cannot be classified; set the style directly.
    std::string sourceBefore(app_.document().document().source());
    if (app_.setStylePropertyOnSelection(fill ? "fill" : "stroke", "none")) {
      app_.recordDocumentSourceUndoOnNextFlush(std::move(label), app_.selectedElements().front(),
                                               std::move(sourceBefore),
                                               /*preserveSelection=*/true);
      flushQueuedMutationAndRefreshOverlay();
    }
    return true;
  }
  // Through the paint editing module, so a gradient that loses its last user is removed.
  app_.beginUndoGesture(std::move(label));
  const PaintEditResult result =
      SetPaintType(app_, fill ? PaintProperty::Fill : PaintProperty::Stroke, PaintKind::None);
  app_.endUndoGesture();
  if (result == PaintEditResult::Applied) {
    flushQueuedMutationAndRefreshOverlay();
  }
  return result == PaintEditResult::Applied || result == PaintEditResult::NoChange;
}

void EditorShell::revealToolbarPaintChipSource(const ToolbarPaintSlotState& slot) {
  if (slot.reference.has_value() && slot.reference->sourceRange.has_value()) {
    revealSourceRange(*slot.reference->sourceRange);
  }
}

void EditorShell::handleFillStrokeWidgetClick(FillStrokeWidgetRegion region,
                                              const ToolbarPaintState& paintState,
                                              bool canEditPaint) {
  switch (region) {
    case FillStrokeWidgetRegion::Swap: swapToolbarPaint(paintState, canEditPaint); break;
    case FillStrokeWidgetRegion::SetNone:
      if (canEditPaint) {
        setActivePaintNone();
      }
      break;
    case FillStrokeWidgetRegion::FillChip:
    case FillStrokeWidgetRegion::StrokeChip:
      if (canEditPaint) {
        revealToolbarPaintChipSource(
            region == FillStrokeWidgetRegion::FillChip ? paintState.fill : paintState.stroke);
      }
      break;
    case FillStrokeWidgetRegion::StrokeSwatch:
      handlePaintSwatchClicked(PaintTarget::Stroke, canEditPaint);
      break;
    case FillStrokeWidgetRegion::FillSwatch:
      handlePaintSwatchClicked(PaintTarget::Fill, canEditPaint);
      break;
    case FillStrokeWidgetRegion::None: break;
  }
}

void EditorShell::showToolbarPaintChipTooltip(bool isFill, const ToolbarPaintSlotState& slot) {
  const char* name = isFill ? "Fill" : "Stroke";
  if (slot.reference.has_value() && slot.reference->sourceRange.has_value()) {
    ImGui::SetTooltip("%s paint server %s. Click to show source.", name,
                      slot.reference->href.c_str());
  } else if (slot.reference.has_value() && slot.reference->external) {
    ImGui::SetTooltip("%s uses external paint server %s.", name, slot.reference->href.c_str());
  } else if (slot.reference.has_value()) {
    ImGui::SetTooltip("%s uses unresolved paint server %s.", name, slot.reference->href.c_str());
  } else {
    ImGui::SetTooltip("%s uses custom paint %s.", name, slot.customLabel.c_str());
  }
}

void EditorShell::showPaintSwatchTooltip(PaintTarget target, bool canSelectPaint,
                                         bool canEditPaint) {
  const bool fill = target == PaintTarget::Fill;
  const char* tooltip = !canSelectPaint ? "Open an SVG document"
                        : activePaintTarget_ != target
                            ? (fill ? "Activate Fill" : "Activate Stroke")
                        : canEditPaint ? (fill ? "Fill color" : "Stroke color")
                                       : (fill ? "Fill selected" : "Stroke selected");
  ImGui::SetTooltip("%s", tooltip);
}

void EditorShell::showFillStrokeWidgetTooltip(FillStrokeWidgetRegion region,
                                              const ToolbarPaintState& paintState,
                                              bool canSelectPaint, bool canEditPaint) {
  if (animationPreview_) {
    ImGui::SetTooltip("Switch to Edit to change paint");
    return;
  }
  switch (region) {
    case FillStrokeWidgetRegion::Swap: ImGui::SetTooltip("Swap fill and stroke (Shift+X)"); break;
    case FillStrokeWidgetRegion::SetNone:
      ImGui::SetTooltip("Set active %s to none (/)",
                        activePaintTarget_ == PaintTarget::Fill ? "fill" : "stroke");
      break;
    case FillStrokeWidgetRegion::FillChip:
      showToolbarPaintChipTooltip(true, paintState.fill);
      break;
    case FillStrokeWidgetRegion::StrokeChip:
      showToolbarPaintChipTooltip(false, paintState.stroke);
      break;
    case FillStrokeWidgetRegion::StrokeSwatch:
      showPaintSwatchTooltip(PaintTarget::Stroke, canSelectPaint, canEditPaint);
      break;
    case FillStrokeWidgetRegion::FillSwatch:
      showPaintSwatchTooltip(PaintTarget::Fill, canSelectPaint, canEditPaint);
      break;
    case FillStrokeWidgetRegion::None:
      ImGui::SetTooltip("%s", canSelectPaint ? "Fill / stroke" : "Open an SVG document");
      break;
  }
}

bool EditorShell::paintAuthoringSuspended() const {
  return canvasInteractionActive() || selectTool_.isMarqueeing() || animationPreview_;
}

ToolbarPaintState EditorShell::currentToolbarPaintState(bool* canEditPaint) {
  return toolbarPaintStateForFrame(renderCoordinator_.renderWorker().isBusy(),
                                   paintAuthoringSuspended(), canEditPaint);
}

void EditorShell::renderFillStrokeToolbarWidget() {
  bool canEditPaint = false;
  const ToolbarPaintState paintState = currentToolbarPaintState(&canEditPaint);
  const bool canSelectPaint = app_.hasDocument() && !paintAuthoringSuspended();
  ImGui::BeginDisabled(!canSelectPaint);
  ImGui::InvisibleButton("##fill_stroke_widget",
                         ImVec2(kToolPalettePaintWidgetWidth, kToolPalettePaintWidgetHeight));
  const ImVec2 min = ImGui::GetItemRectMin();
  const ImVec2 max = ImGui::GetItemRectMax();
  const ImVec2 mouse = ImGui::GetMousePos();
  const FillStrokeWidgetLayout layout = ComputeFillStrokeWidgetLayout(min, max);
  const bool fillIsActive = activePaintTarget_ == PaintTarget::Fill;
  // Worker availability gates mutation, not the brightness of persistent toolbar chrome.
  DrawFillStrokeWidget(ImGui::GetWindowDrawList(), layout, paintState, fillIsActive,
                       canSelectPaint);

  const FillStrokeWidgetRegion region = HitTestFillStrokeWidget(
      layout, mouse, paintState.fill.isCustom, paintState.stroke.isCustom, fillIsActive);

  if (canSelectPaint && ImGui::IsItemClicked()) {
    handleFillStrokeWidgetClick(region, paintState, canEditPaint);
  }
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
    showFillStrokeWidgetTooltip(region, paintState, canSelectPaint, canEditPaint);
  }
  ImGui::EndDisabled();

  paintPopupCanEdit_ = canEditPaint;
  runDeferredPaintPopupEdits();
  const bool fillPopupOpen = renderToolbarPaintPopup(PaintTarget::Fill, paintState.fill);
  const bool strokePopupOpen = renderToolbarPaintPopup(PaintTarget::Stroke, paintState.stroke);
  if (!fillPopupOpen && !strokePopupOpen) {
    // A popup closed mid-gesture, for example by Escape, still records its single undo entry.
    if (paintPopup_.continuousEditOpen() || paintPopup_.continuousEditDropped() ||
        paintPopup_.draggingStop()) {
      endPaintPopupGestures();
    }
    // Edits still waiting for the renderer were made in the closed popup, so they lapse with it.
    deferredPaintPopupEdits_.clear();
    paintPopupNotice_.clear();
    paintPopupReadKey_.reset();
  }
}

void EditorShell::renderSlotFlyout(const ToolbarSlotDescriptor& slot, bool pressed,
                                   const ToolbarIconTextureProvider& icons) {
  const std::string popup(slot.flyoutPopup);
  const ImVec2 lo = ImGui::GetItemRectMin();
  const ImVec2 hi = ImGui::GetItemRectMax();
  const ImVec2 mouse = ImGui::GetMousePos();
  const bool corner = mouse.x >= hi.x - 12 && mouse.y >= hi.y - 12;
  constexpr float kHoldSeconds = 0.35f;
  const bool holding = ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
  const float remaining = kHoldSeconds - ImGui::GetIO().MouseDownDuration[0];
  if (holding && remaining > 0.0f) {
    selectionFlyoutWakeSeconds_ = remaining;
  }
  const bool held = holding && remaining <= 0.0f;
  ImGui::GetWindowDrawList()->AddTriangleFilled(
      ImVec2(hi.x - 9, hi.y - 4), ImVec2(hi.x - 4, hi.y - 9), ImVec2(hi.x - 4, hi.y - 4),
      EditorTheme::Active().textMuted);
  const bool slotActive = DescriptorForTool(activeTool_).slot == slot.slot;
  if (held || (pressed && (corner || slotActive))) {
    ImGui::OpenPopup(popup.c_str());
  } else if (pressed) {
    activateTool(slotTools_[static_cast<std::size_t>(slot.slot)]);
  }
  renderSlotFlyoutPopup(slot, ImVec2(lo.x, hi.y + 4.0f), icons);
}

void EditorShell::renderSlotFlyoutPopup(const ToolbarSlotDescriptor& slot, ImVec2 position,
                                        const ToolbarIconTextureProvider& icons) {
  ImGui::SetNextWindowPos(position, ImGuiCond_Appearing);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6, 6));
  if (ImGui::BeginPopup(std::string(slot.flyoutPopup).c_str())) {
    const auto& theme = EditorTheme::Active();
    const ToolId shown = slotTools_[static_cast<std::size_t>(slot.slot)];
    for (const ToolDescriptor& tool : kToolDescriptors) {
      if (tool.slot != slot.slot) {
        continue;
      }
      const ImVec2 start = ImGui::GetCursorScreenPos();
      const float height = adaptiveUiLayout_.toolButtonSize;
      const std::string label(tool.displayName);
      const std::string id = "##" + label;
      const bool choose =
          ImGui::Selectable(id.c_str(), shown == tool.id, 0, ImVec2(196.0f, height));
      DrawToolbarIcon(tool.icon, start, ImVec2(start.x + height, start.y + height),
                      theme.textPrimary, icons);
      ImDrawList* draw = ImGui::GetWindowDrawList();
      const float textY = start.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
      draw->AddText(ImVec2(start.x + height + 4, textY), theme.textPrimary, label.c_str());
      draw->AddText(ImVec2(start.x + 180, textY), theme.textMuted,
                    std::string(1, tool.shortcut).c_str());
      if (choose) {
        activateTool(tool.id);
      }
    }
    ImGui::EndPopup();
  }
  ImGui::PopStyleVar();
}

bool EditorShell::renderToolButton(ToolId tool, const ToolbarSlotDescriptor& slot,
                                   const ToolbarIconTextureProvider& icons) {
  const EditorTheme& theme = EditorTheme::Active();
  const ToolDescriptor& descriptor = DescriptorForTool(tool);
  const bool selected = activeTool_ == tool;
  if (selected) {
    // Selected tool reads as accent-at-22%-fill (not a solid accent fill) so
    // the tool-icon mask stays legible; an accent stroke is added below.
    ImVec4 fill = ImGui::ColorConvertU32ToFloat4(theme.accentDefault);
    fill.w = theme.selectionFillAlpha;
    ImVec4 fillActive = fill;
    fillActive.w = theme.selectionFillAlpha + 0.12f;
    ImGui::PushStyleColor(ImGuiCol_Button, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, fillActive);
  }
  const bool pressed =
      ImGui::Button(std::string(slot.buttonId).c_str(),
                    ImVec2(adaptiveUiLayout_.toolButtonSize, adaptiveUiLayout_.toolButtonSize));
  // The icon preserves its authored black core and white halo. The selected
  // tool gets an accent stroke on top, routed through the theme.
  DrawToolbarIcon(descriptor.icon, ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                  theme.textPrimary, icons);
  if (selected) {
    ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                        theme.accentDefault, theme.radiusControl, 0, 1.5f);
  }
  if (ImGui::IsItemHovered()) {
    const std::string tooltip = ToolTooltipText(tool) + std::string(descriptor.tooltipHint);
    ImGui::SetTooltip("%s", tooltip.c_str());
  }
  if (selected) {
    ImGui::PopStyleColor(3);
  }
  return pressed;
}

void EditorShell::renderToolbarSlot(const ToolbarSlotDescriptor& slot,
                                    const ToolbarIconTextureProvider& icons) {
  ToolId& shown = slotTools_[static_cast<std::size_t>(slot.slot)];
  if (DescriptorForTool(activeTool_).slot == slot.slot) {
    shown = activeTool_;
  }
  const bool pressed = renderToolButton(shown, slot, icons);
  if (SlotHasFlyout(slot.slot)) {
    renderSlotFlyout(slot, pressed, icons);
  } else if (pressed) {
    activateTool(shown);
  }
}

ToolbarIconTextureProvider EditorShell::toolbarIconTextureProvider() {
  // Toolbar icons are Donner-rendered two-tone SVGs (art/*_icon.svg), uploaded once to a
  // persistent texture cache. Their black core and white halo match the OS cursors and stay
  // legible on every button state.
  return [this](std::uint64_t stableId, const svg::RendererBitmap& bitmap) -> ToolbarIconTexture {
    const GlTextureCache::ThumbnailTextureView uploaded =
        toolbarIconTextures_.uploadThumbnail(stableId, bitmap);
    registerSessionUiTexture(stableId, uploaded.texture);
    return ToolbarIconTexture{
        .texture = uploaded.texture,
        .uvBottomRight = uploaded.uvBottomRight,
    };
  };
}

void EditorShell::renderToolPalette(const ImVec2& paneOrigin, const ImVec2& contentRegion) {
  const Box2d rect = toolPaletteScreenRect(paneOrigin, contentRegion);
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  const EditorTheme& theme = EditorTheme::Active();
  drawList->AddRectFilled(
      ImVec2(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y) + 2.0f),
      ImVec2(static_cast<float>(rect.bottomRight.x), static_cast<float>(rect.bottomRight.y) + 2.0f),
      WithAlpha(theme.surfaceCanvas, 180), theme.radiusContainer);
  drawList->AddRectFilled(
      ImVec2(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y)),
      ImVec2(static_cast<float>(rect.bottomRight.x), static_cast<float>(rect.bottomRight.y)),
      WithAlpha(theme.surfaceOverlay, 246), theme.radiusContainer);
  drawList->AddRect(
      ImVec2(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y)),
      ImVec2(static_cast<float>(rect.bottomRight.x), static_cast<float>(rect.bottomRight.y)),
      WithAlpha(theme.borderStrong, 220), theme.radiusContainer);

  const float paletteCenterY =
      (static_cast<float>(rect.topLeft.y) + static_cast<float>(rect.bottomRight.y)) * 0.5f;
  ImGui::SetCursorScreenPos(ImVec2(static_cast<float>(rect.topLeft.x) + kToolPalettePadding,
                                   paletteCenterY - adaptiveUiLayout_.toolButtonSize * 0.5f));
  ImGui::PushID("tool_palette");
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme.radiusControl);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));

  const ToolbarIconTextureProvider toolbarIconProvider = toolbarIconTextureProvider();

  for (const ToolbarSlotDescriptor& slot : kToolbarSlots) {
    if (slot.slot != kToolbarSlots.front().slot) {
      ImGui::SameLine(0.0f, kToolPaletteGap);
    }
    renderToolbarSlot(slot, toolbarIconProvider);
  }
  if (adaptiveUiLayout_.showPaintControls) {
    ImGui::SameLine(0.0f, kToolPaletteGap);
    const ImVec2 paintCursor = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(
        ImVec2(paintCursor.x, paletteCenterY - kToolPalettePaintWidgetHeight * 0.5f));
    renderFillStrokeToolbarWidget();
  }

  ImGui::PopStyleVar(2);
  ImGui::PopID();
}

bool EditorShell::setActiveGestureCursor(
    const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview) {
  if (!activeGesturePreview.has_value()) {
    return false;
  }
  const SelectTool::ActiveGestureKind kind = activeGesturePreview->kind;
  const bool applied = kind == SelectTool::ActiveGestureKind::Rotate
                           ? rotateCursorSet_.setRotateCursor(activeGesturePreview->corner)
                       : kind == SelectTool::ActiveGestureKind::Resize
                           ? rotateCursorSet_.setScaleCursor(activeGesturePreview->corner)
                           : false;
  if (kind != SelectTool::ActiveGestureKind::Rotate &&
      kind != SelectTool::ActiveGestureKind::Resize) {
    return false;
  }

  if (applied) {
    SetImGuiOsCursorManagementEnabled(false);
  } else {
    rotateCursorSet_.clearIfActive();
    SetImGuiOsCursorManagementEnabled(true);
    ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
  }
  return true;
}

SelectionTransformHandleIntent EditorShell::cachedSelectionHandleIntentAt(
    const Vector2d& documentPoint, bool includeRotate, double pointerHitTestPixelsPerDocUnit) {
  const auto& boundsCache = renderCoordinator_.selectionBoundsCache();
  if (boundsCache.lastSelection != app_.selectedElements()) {
    return SelectionTransformHandleIntent{};
  }
  const std::vector<Box2d>& boundsDoc = !boundsCache.displayedBoundsDoc.empty()
                                            ? boundsCache.displayedBoundsDoc
                                            : boundsCache.pendingBoundsDoc;
  return HitTestSelectionTransformHandles(boundsDoc, documentPoint, pointerHitTestPixelsPerDocUnit,
                                          includeRotate);
}

void EditorShell::applyTextFrameCursor(const SelectionTransformHandleIntent& textFrameIntent) {
  if (textFrameIntent.kind == SelectionTransformHandleKind::Rotate &&
      rotateCursorSet_.setRotateCursor(textFrameIntent.corner)) {
    SetImGuiOsCursorManagementEnabled(false);
  } else if (textFrameIntent.kind == SelectionTransformHandleKind::None &&
             rotateCursorSet_.setCursor(
                 DescriptorForTool(activeTool_).defaultCursor.value_or(EditorCursor::Text))) {
    SetImGuiOsCursorManagementEnabled(false);
  } else {
    rotateCursorSet_.clearIfActive();
    SetImGuiOsCursorManagementEnabled(true);
    ImGui::SetMouseCursor(textFrameIntent.kind != SelectionTransformHandleKind::None
                              ? CursorForTransformHandleIntent(textFrameIntent)
                              : ImGuiMouseCursor_TextInput);
  }
}

SelectionTransformHandleIntent EditorShell::updateRenderPaneToolCursor(
    bool rotateCursorLocked, bool toolEligible, bool showPanCursor, bool selectToolActive,
    bool penToolActive, bool textToolActive, double pointerHitTestPixelsPerDocUnit) {
  const auto screenToDocument = [this](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };

  SelectionTransformHandleIntent hoverTransformIntent;
  if (penToolActive && !rotateCursorLocked && toolEligible) {
    // Contextual pen cursor: whatever the click under the pointer would
    // actually do. Grabbing an existing anchor or control point is a different
    // gesture from placing a new point, so it gets the anchor-point cursor
    // rather than a nib.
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
      // Custom cursors over the selection handles: rotate glyph on a rotate
      // handle, scale glyph on a resize handle; fall back to ImGui's built-in
      // cursor only if the custom one can't be applied.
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
      // Custom arrow (no tail) over empty canvas in the select tool.
      SetImGuiOsCursorManagementEnabled(false);
    } else {
      rotateCursorSet_.clearIfActive();
      SetImGuiOsCursorManagementEnabled(true);
    }
  } else if (textToolActive && !rotateCursorLocked && toolEligible) {
    // Text-tool cursor feedback: resize/rotate cursors over the session
    // frame's handles (held through an active frame gesture), and the
    // I-beam everywhere else on the canvas.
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

void EditorShell::refreshPendingClickSelectionBounds(bool documentWriteAvailable) {
  if (documentWriteAvailable &&
      renderCoordinator_.selectionBoundsCache().lastSelection != app_.selectedElements()) {
    renderCoordinator_.refreshSelectionBoundsCache(app_);
  }
}

bool EditorShell::bufferedClickCanStartMarquee(bool selectToolActive,
                                               const SelectionTransformHandleIntent& handle) {
  if (!selectToolActive || handle.kind != SelectionTransformHandleKind::None) {
    return false;
  }
  const auto& pendingClick = *interactionController_.pendingClick();
  return !pendingClick.modifiers.doubleClick &&
         !selectTool_.clickHitsCurrentSelection(app_, pendingClick.documentPoint) &&
         !selectTool_.clickHitsImmediatelySelectableElement(app_, pendingClick.documentPoint);
}

EditorShell::BufferedClickIntent EditorShell::prepareBufferedClickIntent(
    bool selectToolActive, double pointerHitTestPixelsPerDocUnit) {
  const auto& pendingClick = *interactionController_.pendingClick();
  const auto& boundsCache = renderCoordinator_.selectionBoundsCache();
  const bool cacheMatchesSelection = boundsCache.lastSelection == app_.selectedElements();
  const std::vector<Box2d>& redragBoundsDoc = !boundsCache.displayedBoundsDoc.empty()
                                                  ? boundsCache.displayedBoundsDoc
                                                  : boundsCache.pendingBoundsDoc;
  const std::vector<Box2d>& redragOccludingBoundsDoc =
      !boundsCache.displayedOccludingBoundsDoc.empty() ? boundsCache.displayedOccludingBoundsDoc
                                                       : boundsCache.pendingOccludingBoundsDoc;
  const SelectionTransformHandleIntent pendingHandleIntent =
      cacheMatchesSelection
          ? cachedSelectionHandleIntentAt(pendingClick.documentPoint,
                                          /*includeRotate=*/!pendingClick.modifiers.shift,
                                          pointerHitTestPixelsPerDocUnit)
          : SelectionTransformHandleIntent{};
  const bool redragEligible = CanAttemptSelectedRedrag(selectToolActive, cacheMatchesSelection,
                                                       pendingClick.modifiers, pendingHandleIntent);
  const bool leftMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
  const bool selectDragIntent = pendingClick.releasedDragPoint.has_value() ||
                                ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f);
  const bool occludedSelectedPress = IsOccludedSelectedBoundsPress(
      pendingClick.documentPoint, redragBoundsDoc, redragOccludingBoundsDoc,
      pointerHitTestPixelsPerDocUnit, redragEligible);
  return {pendingHandleIntent, redragEligible, leftMouseDown, selectDragIntent,
          occludedSelectedPress};
}

bool EditorShell::tryBufferedSelectionRedrag(const BufferedClickIntent& intent,
                                             bool documentWriteAvailable) {
  const auto& pendingClick = *interactionController_.pendingClick();
  const auto& boundsCache = renderCoordinator_.selectionBoundsCache();
  const auto& redragBoundsDoc = !boundsCache.displayedBoundsDoc.empty()
                                    ? boundsCache.displayedBoundsDoc
                                    : boundsCache.pendingBoundsDoc;
  const auto& redragOccludingBoundsDoc = !boundsCache.displayedOccludingBoundsDoc.empty()
                                             ? boundsCache.displayedOccludingBoundsDoc
                                             : boundsCache.pendingOccludingBoundsDoc;
  if (!intent.leftMouseDown && !pendingClick.releasedDragPoint) {
    return false;
  }
  bool tookFastRedrag =
      documentWriteAvailable && intent.redragEligible &&
      selectTool_.tryStartRedragOnSelected(app_, pendingClick.documentPoint, pendingClick.modifiers,
                                           redragBoundsDoc, redragOccludingBoundsDoc);
  if (!tookFastRedrag && intent.selectDragIntent && documentWriteAvailable &&
      intent.redragEligible) {
    // Once the held pointer actually moves, give the current selection priority over broad
    // later-painted AABBs. A click without movement reaches idle hit-testing below instead.
    tookFastRedrag = selectTool_.tryStartRedragOnSelected(app_, pendingClick.documentPoint,
                                                          pendingClick.modifiers, redragBoundsDoc,
                                                          std::span<const Box2d>());
  }
  return tookFastRedrag;
}

void EditorShell::finishReleasedSelectionDrag(const PendingClick& click) {
  const auto end = click.releasedDragPoint.value_or(click.documentPoint);
  if (click.releasedDragPoint) {
    selectTool_.onMouseMove(app_, end, /*buttonHeld=*/true, click.modifiers);
  }
  selectTool_.onMouseUp(app_, end);
  if (click.releasedDragPoint) {
    std::ignore = flushQueuedMutationAndRefreshOverlay();
  }
}

void EditorShell::dispatchBufferedToolPress(bool selectToolActive, bool penToolActive,
                                            bool textToolActive, bool leftMouseDown) {
  const auto& pendingClick = *interactionController_.pendingClick();
  lastPostedScreenPoint_.reset();
  bool queuedMutationForNextFrame = false;
  if (selectToolActive) {
    if (tryBeginTextEditingFromSelectDoubleClick(pendingClick.documentPoint,
                                                 pendingClick.modifiers)) {
      if (!leftMouseDown) {
        textTool_.onMouseUp(app_, pendingClick.documentPoint);
      }
    } else {
      selectTool_.onMouseDown(app_, pendingClick.documentPoint, pendingClick.modifiers);
      if (!leftMouseDown) {
        finishReleasedSelectionDrag(pendingClick);
      }
    }
  } else if (penToolActive) {
    settleDocumentBeforeDrawing();
    penTool_.onMouseDown(app_, pendingClick.documentPoint, pendingClick.modifiers);
    flashRefusedPenInsertion(pendingClick.modifiers);
    if (!leftMouseDown && penTool_.isDraggingAnchor()) {
      penTool_.onMouseUp(app_, pendingClick.documentPoint);
    }
    queuedMutationForNextFrame = true;
  } else if (textToolActive) {
    dispatchBufferedTextPress(pendingClick, leftMouseDown);
  } else if (Tool* tool = genericPointerTool()) {
    dispatchGenericToolPress(*tool, pendingClick, leftMouseDown);
    queuedMutationForNextFrame = true;
  }
  if (queuedMutationForNextFrame) {
    flushQueuedMutationAndRefreshOverlay();
  } else {
    renderCoordinator_.refreshSelectionBoundsCache(app_);
    requestRenderAtEndOfFrame_ = true;
    renderCoordinator_.requestSelectionGeometryRefresh();
  }
  interactionController_.clearPendingClick();
}

void EditorShell::dispatchBufferedTextPress(const PendingClick& click, bool leftMouseDown) {
  textTool_.onMouseDown(app_, click.documentPoint, click.modifiers);
  if (!leftMouseDown) {
    // Click already released: finish the gesture (double-click opens
    // a point-text session; a plain click on empty canvas is a
    // no-op). The tool flushes internally, so refresh the
    // presentation directly instead of through the queued-flush helper.
    textTool_.onMouseUp(app_, click.documentPoint);
    refreshAfterToolDrivenFlush();
  }
}

void EditorShell::dispatchIdleBufferedClick(bool selectToolActive, bool penToolActive,
                                            bool textToolActive,
                                            const BufferedClickIntent& intent) {
  const auto& pendingClick = *interactionController_.pendingClick();
  const bool leftMouseDown = intent.leftMouseDown;
  const bool selectDragIntent = intent.selectDragIntent;
  const bool selectHoldElapsed =
      pendingSelectClickStartSeconds_.has_value() &&
      ImGui::GetTime() - *pendingSelectClickStartSeconds_ >= kSelectMarqueeHoldDelaySeconds;
  const bool pendingClickCanStartMarquee =
      bufferedClickCanStartMarquee(selectToolActive, intent.handle);
  switch (PendingClickIdleActionForState(leftMouseDown, pendingClickCanStartMarquee,
                                         selectHoldElapsed, selectDragIntent)) {
    case PendingClickIdleAction::BeginMarquee:
      lastPostedScreenPoint_.reset();
      selectTool_.beginMarquee(app_, pendingClick.documentPoint, pendingClick.modifiers.shift);
      renderCoordinator_.refreshSelectionBoundsCache(app_);
      requestRenderAtEndOfFrame_ = true;
      renderCoordinator_.requestSelectionGeometryRefresh();
      interactionController_.clearPendingClick();
      break;

    case PendingClickIdleAction::WaitForMarqueeIntent:
      // Keep the click buffered until mouse-up selects, pointer movement starts marquee, or
      // the hold delay above starts marquee. This prevents full-canvas/background elements
      // from being selected just because the user is preparing a marquee drag.
      break;

    case PendingClickIdleAction::DispatchSlowPath: {
      dispatchBufferedToolPress(selectToolActive, penToolActive, textToolActive, leftMouseDown);
      break;
    }
  }
}

void EditorShell::captureReleasedBufferedDrag() {
  const bool drawingTool = genericPointerTool() != nullptr;
  const auto& pending = interactionController_.pendingClick();
  if ((!isSelectionToolActive() && !drawingTool) || !pending.has_value() ||
      !ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
    return;
  }
  const ImVec2 drag = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 2.0f);
  if (drag.x != 0.0f || drag.y != 0.0f) {
    const ImVec2 position = ImGui::GetMousePos();
    // A drawing tool reads Shift and Option at the end of its drag, as they are at the release.
    std::optional<MouseModifiers> modifiers;
    if (drawingTool) {
      modifiers = currentPointerModifiers(pending->modifiers.pixelsPerDocUnit);
    }
    interactionController_.finishPendingDrag(
        interactionController_.viewport().screenToDocument(Vector2d(position.x, position.y)),
        modifiers);
  }
}

void EditorShell::completeBufferedSelectionRedrag(bool leftMouseDown) {
  if (!leftMouseDown) {
    finishReleasedSelectionDrag(*interactionController_.pendingClick());
    requestRenderAtEndOfFrame_ = true;
  }
  lastPostedScreenPoint_.reset();
  interactionController_.clearPendingClick();
  pendingClickFollowupAfterIdle_ = true;
  renderCoordinator_.requestSelectionGeometryRefresh();
}

void EditorShell::dispatchBufferedRenderPaneClick(bool selectToolActive, bool penToolActive,
                                                  bool textToolActive,
                                                  double pointerHitTestPixelsPerDocUnit) {
  if (!interactionController_.pendingClick().has_value()) {
    return;
  }
  if (penToolActive && penTool_.hasDeferredRelease()) {
    return;
  }
  std::optional<svg::DocumentWriteAccess> pendingClickDocumentAccess =
      app_.hasDocument() ? app_.document().document().tryWriteAccess() : std::nullopt;
  const bool documentWriteAvailable = pendingClickDocumentAccess.has_value();
  refreshPendingClickSelectionBounds(documentWriteAvailable);
  const BufferedClickIntent intent =
      prepareBufferedClickIntent(selectToolActive, pointerHitTestPixelsPerDocUnit);
  if (intent.occludedSelectedPress && intent.leftMouseDown && !intent.selectDragIntent) {
    return;
  }
  const bool tookFastRedrag = tryBufferedSelectionRedrag(intent, documentWriteAvailable);
  switch (PendingClickBusyActionForState(tookFastRedrag, !documentWriteAvailable)) {
    case PendingClickBusyAction::CompleteFastRedrag:
      completeBufferedSelectionRedrag(intent.leftMouseDown);
      break;
    case PendingClickBusyAction::RunIdleClickPath:
      dispatchIdleBufferedClick(selectToolActive, penToolActive, textToolActive, intent);
      break;
    case PendingClickBusyAction::CancelBusyRender:
      renderCoordinator_.renderWorker().cancelInFlight();
      break;
  }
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
      // Local drag state is UI-thread owned and feeds composited presentation directly, so keep it
      // moving while the render worker is busy. DOM writes are queued and coalesced until the
      // worker releases the document.
      if (ShouldPostDragMove<ImVec2>(currentScreen, lastPostedScreenPoint_,
                                     /*pendingFrameInFlight=*/false)) {
        selectTool_.onMouseMove(app_, screenToDocument(currentScreen), /*buttonHeld=*/true,
                                modifiers);
        lastPostedScreenPoint_ = currentScreen;
        flushInteractiveDragMutationAndRequestRender();
      }
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
      // Commit the release coordinates before freezing the settling pose and undo snapshot.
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
          // The release's flush could not run this frame because the renderer was
          // mid-render. Keep requesting frames so the idle-frame mutation sweep
          // picks the release up when the worker completes; without the wake the
          // demand-driven loop parks with the release un-rendered until the next
          // input arrives.
          window_.wakeEventLoop();
        }
      } else if (!renderCoordinator_.renderWorker().isBusy()) {
        renderCoordinator_.refreshSelectionBoundsCache(app_);
        renderCoordinator_.requestSelectionGeometryRefresh();
      }
    }
  }
}

void EditorShell::updateRenderPaneTextPointer(bool spaceHeld) {
  const auto screenToDocument = [this](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };
  // Text-tool live pointer path: the pending-click buffer delivers the
  // mousedown (starting the box drag or a frame handle gesture), but the
  // drag extension and the release come from the live ImGui pointer, exactly
  // like the pen tool's anchor drag below.
  if (activeTool_ == ToolId::Text &&
      (textTool_.isDraggingBox() || textTool_.isAdjustingFrame() || textTool_.isSelectingText())) {
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left) && !spaceHeld) {
      const bool rotatingFrame = textTool_.isRotatingFrame();
      const bool selectingText = textTool_.isSelectingText();
      textTool_.onMouseMove(app_, screenToDocument(ImGui::GetMousePos()), /*buttonHeld=*/true);
      if (rotatingFrame) {
        refreshAfterToolDrivenFlush();
      } else if (!selectingText) {
        window_.wakeEventLoop();
      }
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
      const bool selectingText = textTool_.isSelectingText();
      textTool_.onMouseUp(app_, screenToDocument(ImGui::GetMousePos()));
      if (!selectingText) {
        refreshAfterToolDrivenFlush();
      }
    }
  }
}

void EditorShell::movePenPointer(const Vector2d& documentPoint, MouseModifiers modifiers) {
  penTool_.onMouseMove(app_, documentPoint, true, modifiers,
                       renderCoordinator_.renderWorker().isBusy());
  if (app_.document().hasPendingMutations() && flushQueuedMutationAndRefreshOverlay()) {
    penDragFlushedThisFrame_ = true;
  }
}

void EditorShell::releasePenPointer(const Vector2d& documentPoint) {
  if (renderCoordinator_.renderWorker().isBusy()) {
    penTool_.deferMouseUp(app_, documentPoint);
  } else {
    penTool_.onMouseUp(app_, documentPoint);
  }
  flushQueuedMutationAndRefreshOverlay();
}

void EditorShell::updateToolHoverPreview(bool spaceHeld, double pointerHitTestPixelsPerDocUnit) {
  // Hover preview of the active tool while the button is up, for example the pen's rubber-band
  // segment and close-path target.
  std::optional<ToolPreview> preview;
  const Tool* tool = toolObject(activeTool_);
  if (tool != nullptr && !spaceHeld && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
    const MouseModifiers hoverModifiers = currentPointerModifiers(pointerHitTestPixelsPerDocUnit);
    const Vector2d hoverDocPoint = interactionController_.viewport().screenToDocument(
        Vector2d(ImGui::GetMousePos().x, ImGui::GetMousePos().y));
    preview = tool->preview(hoverDocPoint, hoverModifiers);
  }
  if (preview.has_value()) {
    renderCoordinator_.setPenHoverChrome(std::move(preview->path), preview->targetPoint);
  } else {
    renderCoordinator_.setPenHoverChrome(std::nullopt, std::nullopt);
  }
}

void EditorShell::updateRenderPanePenPointer(bool penToolActive, bool spaceHeld,
                                             double pointerHitTestPixelsPerDocUnit) {
  const auto screenToDocument = [this](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };
  if (penToolActive && penTool_.isDraggingAnchor()) {
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left) && !spaceHeld) {
      movePenPointer(screenToDocument(ImGui::GetMousePos()),
                     currentPointerModifiers(pointerHitTestPixelsPerDocUnit));
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
      releasePenPointer(screenToDocument(ImGui::GetMousePos()));
    }
  }

  updateToolHoverPreview(spaceHeld, pointerHitTestPixelsPerDocUnit);
}

MouseModifiers EditorShell::currentPointerModifiers(double pointerHitTestPixelsPerDocUnit) {
  const ImGuiIO& io = ImGui::GetIO();
  MouseModifiers modifiers;
  modifiers.shift = io.KeyShift;
  modifiers.option = io.KeyAlt;
  modifiers.command = io.KeyCtrl || io.KeySuper;
  modifiers.pixelsPerDocUnit = pointerHitTestPixelsPerDocUnit;
  return modifiers;
}

Tool* EditorShell::genericPointerTool() const {
  Tool* const tool = toolObject(activeTool_);
  const bool dedicated = tool == &selectTool_ || tool == &penTool_ || tool == &textTool_;
  return dedicated ? nullptr : tool;
}

Tool* EditorShell::dragTool() const {
  Tool* const tool = genericPointerTool();
  return tool != nullptr && tool->hasActiveDrag() ? tool : nullptr;
}

bool EditorShell::spacePansCanvas() const {
  return ImGui::IsKeyDown(ImGuiKey_Space) && dragTool() == nullptr;
}

void EditorShell::dispatchGenericToolPress(Tool& tool, const PendingClick& click,
                                           bool leftMouseDown) {
  lastToolDragInput_.reset();
  toolDragReplayDriven_ = false;
  settleDocumentBeforeDrawing();
  tool.onMouseDown(app_, click.documentPoint, click.modifiers);
  flashRefusedInsertion(tool.hasActiveDrag());
  if (!leftMouseDown && tool.hasActiveDrag()) {
    // The button went up before the press was delivered: replay the drag to where it ended.
    const Vector2d end = click.releasedDragPoint.value_or(click.documentPoint);
    if (click.releasedDragPoint.has_value()) {
      tool.onMouseDrag(app_, end, click.releasedModifiers.value_or(click.modifiers));
    }
    tool.onMouseUp(app_, end);
  }
}

void EditorShell::flashRefusedInsertion(bool toolStarted) {
  const bool drawingTool =
      activeTool_ == ToolId::Pen || DescriptorForTool(activeTool_).slot == ToolbarSlot::Shape;
  if (toolStarted || !drawingTool || !app_.hasDocument() || app_.insertionTarget().has_value()) {
    return;
  }
  selectTool_.requestLockedRejectionFlash(app_.insertionContainer());
  window_.wakeEventLoop();
}

void EditorShell::settleDocumentBeforeDrawing() {
  // The gesture goes first, finished with the popup work it still waits on, so neither the text
  // edit nor the drawing merges into it.
  finishPaintPopupGesturesBeforeDrawing();
  app_.recordOpenUndoGestureBeforeDrawing();
  if (!textEditor_.isTextChanged() && !documentSyncController_.hasPendingSourceTextSync()) {
    return;
  }
  // Dispatch the text now, as a save does, and apply it before the drawing tool captures the
  // document: otherwise its undo step would start from the source before the text edit, and the
  // edit's reparse would end the drawing at its first write.
  documentSyncController_.handleTextEdits(app_, textEditor_, /*deltaSeconds=*/1.0f);
  if (!flushQueuedMutationAndRefreshOverlay() && app_.document().hasPendingMutations()) {
    // The renderer holds the document; wait for it, as finishing a draft does.
    (void)app_.flushFrame();
    documentSyncController_.applyPendingWritebacks(app_, selectTool_, textEditor_);
  }
}

void EditorShell::flashRefusedPenInsertion(const MouseModifiers& modifiers) {
  // A Cmd press only edits points, so it never asks for a new path.
  flashRefusedInsertion(penTool_.isDrafting() || modifiers.command);
}

bool EditorShell::toolDraftLive() const {
  return dragTool() != nullptr || penTool_.isDrafting();
}

bool EditorShell::canvasInteractionActive() const {
  return selectTool_.isDragging() || penTool_.isDraggingAnchor() || textTool_.isDraggingBox() ||
         textTool_.isAdjustingFrame() || dragTool() != nullptr;
}

void EditorShell::dragGenericTool(Tool& tool, const Vector2d& documentPoint,
                                  const MouseModifiers& modifiers) {
  tool.onMouseDrag(app_, documentPoint, modifiers);
  const std::pair<Vector2d, MouseModifiers> input(documentPoint, modifiers);
  const bool inputChanged = lastToolDragInput_ != input;
  lastToolDragInput_ = input;
  if (app_.document().hasPendingMutations()) {
    flushQueuedMutationAndRefreshOverlay();
  } else if (inputChanged) {
    // The live preview follows the tool's geometry even while the renderer holds the document.
    requestRenderAtEndOfFrame_ = true;
  }
}

void EditorShell::releaseGenericTool(Tool& tool, const Vector2d& documentPoint,
                                     const MouseModifiers& modifiers) {
  toolDragReplayDriven_ = false;
  lastToolDragInput_.reset();
  // The release frame's modifiers and pointer apply to the drag's end: releasing Shift with the
  // button must not keep the square the previous frame drew.
  tool.onMouseDrag(app_, documentPoint, modifiers);
  tool.onMouseUp(app_, documentPoint);
  lastPostedScreenPoint_.reset();
  flushQueuedMutationAndRefreshOverlay();
}

void EditorShell::updateRenderPaneToolDrag(double pointerHitTestPixelsPerDocUnit) {
  Tool* const tool = dragTool();
  if (tool == nullptr) {
    return;
  }
  const Vector2d documentPoint = interactionController_.viewport().screenToDocument(
      Vector2d(ImGui::GetMousePos().x, ImGui::GetMousePos().y));
  // A replayed drag drives the tool with document-space input while the live button stays up.
  // Otherwise a button that is up ends the drag, even when its release event never arrived.
  MouseModifiers modifiers = currentPointerModifiers(pointerHitTestPixelsPerDocUnit);
  modifiers.space = ImGui::IsKeyDown(ImGuiKey_Space);
  if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
    dragGenericTool(*tool, documentPoint, modifiers);
  } else if (!toolDragReplayDriven_) {
    releaseGenericTool(*tool, documentPoint, modifiers);
  }
}

void EditorShell::applyToolHoverCursor(bool rotateCursorLocked, bool toolEligible,
                                       double pointerHitTestPixelsPerDocUnit) {
  const Tool* const tool = genericPointerTool();
  if (tool == nullptr || rotateCursorLocked || !(toolEligible || tool->hasActiveDrag())) {
    return;
  }
  const Vector2d documentPoint = interactionController_.viewport().screenToDocument(
      Vector2d(ImGui::GetMousePos().x, ImGui::GetMousePos().y));
  const std::optional<EditorCursor> cursor = tool->hoverCursor(
      app_, documentPoint, currentPointerModifiers(pointerHitTestPixelsPerDocUnit));
  if (cursor.has_value() && rotateCursorSet_.setCursor(*cursor)) {
    SetImGuiOsCursorManagementEnabled(false);
  } else {
    rotateCursorSet_.clearIfActive();
    SetImGuiOsCursorManagementEnabled(true);
    ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
  }
}

void EditorShell::updateRenderPaneTextChrome(bool textToolActive) {
#ifndef __EMSCRIPTEN__
  if (textChromeMeasurementBlockedForReplay_) {
    return;
  }
#endif
  measureRenderPaneTextChrome(textToolActive);
}

void EditorShell::measureRenderPaneTextChrome(bool textToolActive) {
  const auto screenToDocument = [this](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };
  if (textToolActive && textTool_.isEditing() &&
      (ImGui::GetIO().MouseDelta.x != 0.0f || ImGui::GetIO().MouseDelta.y != 0.0f)) {
    textTool_.notifyPointerMoved(screenToDocument(ImGui::GetMousePos()));
  }

  // Text-editing chrome: caret + box frame while a session is active, or the
  // live rectangle while a text box is being dragged out.
  if (textToolActive && textTool_.isDraggingBox()) {
    renderCoordinator_.setTextEditingChrome(std::nullopt);
    renderCoordinator_.setTextBoxDragPreview(
        TextBoxDragPreviewFromTool(textTool_.dragPreviewChrome()));
  } else if (textToolActive && textTool_.isEditing()) {
    if (const auto textChrome = textTool_.editingChrome(app_); textChrome.has_value()) {
      // Caret blink and point-frame fade redraw through timed overlay wakes;
      // neither animation schedules a content render.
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
  } else {
    renderCoordinator_.setTextEditingChrome(std::nullopt);
    renderCoordinator_.setTextBoxDragPreview(std::nullopt);
  }
}

void EditorShell::applyInitialAndPendingViewport(bool renderPaneSizeStable) {
  if (!viewportInitialized_ && interactionController_.viewport().paneSize.x > 0.0 &&
      interactionController_.viewport().paneSize.y > 0.0 && app_.hasDocument()) {
    std::ignore = options_.fitLargeDocumentsOnOpen
                      ? interactionController_.resetToInitialView(canvasFitScreenRect())
                      : interactionController_.resetToActualSize();
    if (renderPaneSizeStable) {
      viewportInitialized_ = true;
    } else {
      window_.wakeEventLoop();
    }
  }
  if (std::exchange(zoomToFitPending_, false) && app_.hasDocument()) {
    if (interactionController_.zoomToFit(canvasFitScreenRect())) {
      requestRenderAtEndOfFrame_ = true;
    }
  }
}

void EditorShell::renderRenderPane(ImGuiWindowFlags paneFlags) {
  // The render pane is docked into the DockSpace central node (see
  // renderDockSpaceHost); the DockSpace owns its position and size, so we no
  // longer place it manually. The window's content region below still drives the
  // authoritative viewport pane layout.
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

  // The canvas is docked into the DockSpace central node, so ImGui owns the pane rectangle and
  // reports transient values while a layout change propagates. Fit-to-actual-size must not latch
  // on a transient rectangle: it would fit the document to the wrong pane, render against that
  // fit, and present the result before the pane settles.
  //
  // `RenderPaneViewportLatchReady` holds the policy (and its argument for why it is timing-robust)
  // as pure layout code. Everything it needs beyond ImGui's own report is geometry the shell
  // computed for itself in `renderDockSpaceHost` earlier this frame.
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
  // The sample picker is a full-pane ImGui window. On the first event-driven frame after it closes,
  // ImGui's hovered-window cache still names that previous-frame window even though the matching
  // document surface is already visible. Use the authoritative pane geometry for canvas input and
  // explicitly exclude every real overlap instead of dropping that first click.
  const bool paneHovered = paneRect.contains(Vector2d(mousePosition.x, mousePosition.y));
  const bool canvasHovered =
      paneHovered && !canvasChromeHovered && !showSamplePicker_ && !popupCapturingInput;

  const bool spaceHeld = spacePansCanvas();
  const bool middleDown = ImGui::IsMouseDown(ImGuiMouseButton_Middle);
  // Hold the matching custom cursor for the whole rotate/scale drag, not just
  // while hovering the handle, so it doesn't flicker back to the arrow as the
  // pointer leaves the handle mid-gesture.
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
  // Publish the canvas scroll-capture rect for the raw GLFW scroll callback:
  // wheel events inside the render pane are consumed by the canvas (pan/zoom)
  // and must not also reach ImGui window scrolling, or scrolling the canvas
  // drags the surrounding UI along. Popups/modals re-enable UI scrolling.
  inputBridge_.setCanvasScrollCaptureRect(modalCapturingInput ? std::nullopt
                                                              : std::make_optional(paneRect));
  const ScrollConsumptionResult scrollResult = interactionController_.consumeScrollEvents(
      inputBridge_.events(), paneRect, modalCapturingInput, kWheelZoomStep,
      kTrackpadPanPixelsPerScrollUnit);
  // Any viewport change needs a fresh worker epoch, not just zoom: on the
  // browser the presented document only moves when an epoch lands, so a pan
  // that never requests one is invisible forever (the canvas scrollbar pan
  // paths below already follow this contract).
  if (scrollResult.zoomChanged || scrollResult.viewportChanged || panMoved) {
    requestRenderAtEndOfFrame_ = true;
  }

  const auto screenToDocument = [&](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };
  // Keep handles visually crisp while making their invisible hit regions more
  // forgiving under touch. The tools express hit sizes in screen pixels by
  // dividing by this scale, so halving it doubles only interaction tolerance.
  const double pointerHitTestPixelsPerDocUnit =
      interactionController_.viewport().pixelsPerDocUnit() /
      (adaptiveUiLayout_.compactTouch() ? 2.0 : 1.0);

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
  // Double-click while drafting commits the in-progress open path (no trailing
  // Z) as one undoable command, matching Enter. Checked before the click is
  // buffered so the double-click doesn't also place a stray anchor.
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

  // After-idle follow-up for the fast-path click. This reads the
  // live registry, so it must wait for the worker to land. Keep the
  // follow-up to cache refresh only: posting a render here would run
  // before this same frame's drag move is applied, leaving the overlay
  // one interaction step behind the composited pixels during re-drag.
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

void EditorShell::recordPresentationIdentity(const FramePresentation* frame) {
#ifdef DONNER_EDITOR_WGPU
  const PresentationInputIdentity inputIdentity =
      renderCoordinator_.inputIdentityForPresentedFrame(frame);
  window_.setPresentationFrameIdentity(
      frame != nullptr ? frame->frameId() : 0, frame != nullptr ? frame->identity().captureId : 0,
      frame != nullptr ? frame->identity().documentGeneration : 0,
      frame != nullptr ? frame->identity().version : 0, inputIdentity.pointerPosition.x,
      inputIdentity.pointerPosition.y, inputIdentity.mouseDown,
      renderCoordinator_.frameRepresentsCurrentIntent(),
      frame != nullptr ? frame->viewport().zoom : 0.0);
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
  // INVARIANT: Active drag/edit gestures defer sidebar refreshes until release, so waking here
  // would spin idle redraws; pointer release wakes on its own input frame before renderSidebars().
  // Preserve the refresh obligation across a renderer-busy frame or a trickled mouse transition.
  // This is bounded: the flag is cleared by the first idle refresh. A busy renderer wakes the loop
  // when its gate opens; requesting a frame instead would redraw every frame of the render and, in
  // the browser, hold the GPU owner thread that the render is waiting on.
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
  std::size_t ready = 0u;
  for (const std::optional<svg::RendererBitmap>& bitmap : sampleThumbnailBitmaps_) {
    ready += bitmap.has_value() ? 1u : 0u;
  }
  const SampleThumbnailRenderStats stats =
      renderCoordinator_.renderWorker().sampleThumbnailRenderStats();
  PublishSampleThumbnailStats(
      static_cast<int>(stats.requested), static_cast<int>(stats.started),
      static_cast<int>(stats.completed), static_cast<int>(stats.rendered), static_cast<int>(ready),
      stats.pending ? 1 : 0, stats.active ? 1 : 0, stats.resultReady ? 1 : 0,
      static_cast<int>(stats.foregroundHandoffWaits), stats.firstAttemptCompleted ? 1 : 0,
      static_cast<int>(stats.offscreenRendererConstructionStarts),
      stats.offscreenRendererConstructionBlocked ? 1 : 0, sampleThumbnailLaneDrained(stats) ? 1 : 0,
      static_cast<int>(stats.readbackCount),
      static_cast<int>(pendingFontPreviews_.size() + waitingFontPreviews_.size()));
#endif
}

// The picker has nothing left to ask the worker for: every sample it shows has a finished
// thumbnail attempt, and no attempt is queued, running, or waiting to be polled. The counters
// alone cannot say this. Between two attempts the lane reads idle for part of a frame (the result
// is polled before the same frame requests the next sample), and a thumbnail set aside for a font
// load is idle until its retry. A newly visible sample or a later font identity change reopens it.
bool EditorShell::sampleThumbnailLaneDrained(const SampleThumbnailRenderStats& stats) const {
  if (!showSamplePicker_ || visibleSamplePreviewIndices_.empty() || sampleThumbnailInFlightIndex_ ||
      stats.pending || stats.active || stats.resultReady) {
    return false;
  }
  return std::ranges::all_of(visibleSamplePreviewIndices_, [this](std::size_t index) {
    return finishedSamplePreviewIndices_.contains(index) && !waitingSamplePreviews_.contains(index);
  });
}

void EditorShell::requestCatalogFonts(std::span<const svg::FontFaceDependency> dependencies,
                                      int priority, bool explicitRetry) {
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
  const auto store = fontCatalog_.encodedStore();
  if (!store || catalogFontSession_ == 0) {
    return;
  }
  for (const auto& dependency : dependencies) {
    const auto& id = dependency.availability.contentId;
    if (id.empty() || dependency.state == svg::FontFaceLoadState::Loaded) {
      continue;
    }
    if (explicitRetry) {
      if (store->retry(id)) {
        explicitFontRetries_.insert(id);
      }
    }
    store->queue(id);
    if (const auto token = store->beginFetch(id)) {
      const bool retry = explicitFontRetries_.erase(id);
      whole_app_worker::RequestCatalogFont(catalogFontSession_, id, token, priority, retry);
    }
  }
#else
  (void)dependencies;
  (void)priority;
  (void)explicitRetry;
#endif
}

namespace {

struct FontOutputPreflightFailure {
  const char* message;
  bool retryWhenReady;
  bool requestRender;
};

std::optional<FontOutputPreflightFailure> ClassifyFontOutputPreflight(
    svg::FontResourcePreflight::Status status) {
  using Status = svg::FontResourcePreflight::Status;
  switch (status) {
    case Status::InvalidTarget:
      return FontOutputPreflightFailure{"The output target is no longer in this document.", false,
                                        false};
    case Status::ResourceLimit:
      return FontOutputPreflightFailure{"The document exceeds its font resource limit.", false,
                                        false};
    case Status::NeedsRender:
      return FontOutputPreflightFailure{
          "Rendering is still being prepared. Try again when it finishes.", true, true};
    default: return std::nullopt;
  }
}

void MarkFontOutputRetry(bool* retryWhenReady, bool shouldRetry) {
  if (retryWhenReady != nullptr && shouldRetry) {
    *retryWhenReady = true;
  }
}

}  // namespace

bool EditorShell::requireCatalogFontsForElement(const svg::SVGElement& element, std::string* error,
                                                bool* retryWhenReady) {
  if (!renderCoordinator_.renderWorker().isFontResourceAdoptionSafe()) {
    MarkFontOutputRetry(retryWhenReady, true);
    *error = "Rendering is still being prepared. Try again when it finishes.";
    return false;
  }
  const auto preflight = app_.document().document().preflightFontResourcesForElement(element);
  const auto& dependencies = preflight.dependencies;
  rememberOutputFontDemand(dependencies);
  requestCatalogFonts(dependencies, 0);
  if (const auto failure = ClassifyFontOutputPreflight(preflight.status)) {
    *error = failure->message;
    MarkFontOutputRetry(retryWhenReady, failure->retryWhenReady);
    if (failure->requestRender) {
      requestRenderAtEndOfFrame_ = true;
    }
    window_.wakeEventLoop();
    return false;
  }
  for (const auto& dependency : dependencies) {
    if (dependency.availability.contentId.empty() ||
        dependency.state == svg::FontFaceLoadState::Loaded) {
      continue;
    }
    *error = dependency.state == svg::FontFaceLoadState::Failed
                 ? "Font unavailable: " + dependency.family + ". Retry the font, then try again."
                 : "Loading font: " + dependency.family + ". Try again when it finishes.";
    MarkFontOutputRetry(retryWhenReady, dependency.state != svg::FontFaceLoadState::Failed);
    window_.wakeEventLoop();
    return false;
  }
  return preflight.status == svg::FontResourcePreflight::Status::Ready;
}

void EditorShell::retryCatalogFont(std::string_view family) {
  const svg::FontFaceDependency dependency{.family = std::string(family),
                                           .availability = fontCatalog_.availability(family, {})};
  rememberOutputFontDemand(std::span(&dependency, 1));
  requestCatalogFonts(std::span(&dependency, 1), 0, true);
  fontPreviewBitmaps_.erase(std::string(family));
  fontPreviewIdentities_.erase(std::string(family));
  window_.wakeEventLoop();
}

void EditorShell::rememberOutputFontDemand(std::span<const svg::FontFaceDependency> dependencies) {
  if (!app_.hasDocument()) {
    return;
  }
  const auto& document = app_.document();
  const auto authoredVersion = document.currentFrameVersion() - document.fontResourceRevision();
  if (outputFontDocumentGeneration_ != document.documentGeneration() ||
      outputFontSourceVersion_ != document.document().sourceVersion() ||
      outputFontAuthoredFrameVersion_ != authoredVersion) {
    outputFontDemand_.clear();
    explicitFontRetries_.clear();
  }
  outputFontDocumentGeneration_ = document.documentGeneration();
  outputFontSourceVersion_ = document.document().sourceVersion();
  outputFontAuthoredFrameVersion_ = authoredVersion;
  for (const auto& dependency : dependencies) {
    const auto& id = dependency.availability.contentId;
    if (!id.empty() && dependency.state != svg::FontFaceLoadState::Loaded &&
        std::ranges::any_of(svg::CatalogFontAssets(),
                            [&](const auto& asset) { return asset.contentId == id; })) {
      outputFontDemand_.insertOrAssign(id, dependency);
    }
  }
}

void EditorShell::drainOutputFontDemand() {
  if (!app_.hasDocument()) {
    outputFontDemand_.clear();
    explicitFontRetries_.clear();
    return;
  }
  const auto& document = app_.document();
  // Resource adoption increments both counters; an authored mutation changes their difference.
  if (outputFontDocumentGeneration_ != document.documentGeneration() ||
      outputFontSourceVersion_ != document.document().sourceVersion() ||
      outputFontAuthoredFrameVersion_ !=
          document.currentFrameVersion() - document.fontResourceRevision()) {
    outputFontDemand_.clear();
    explicitFontRetries_.clear();
    return;
  }
  const auto store = fontCatalog_.encodedStore();
  if (!store) {
    return;
  }
  outputFontDemand_.eraseIf([&](const auto& entry) {
    const auto state = store->availability(entry.first).state;
    if (state == svg::FontAssetState::Ready || state == svg::FontAssetState::Failed) {
      explicitFontRetries_.erase(entry.first);
      return true;
    }
    requestCatalogFonts(std::span(&entry.second, 1), 0);
    return false;
  });
}

void EditorShell::adoptCatalogFontResources() {
  const auto store = fontCatalog_.encodedStore();
  if (!store || !renderCoordinator_.renderWorker().isFontResourceAdoptionSafe()) {
    return;
  }
  store->adoptReadyAssets();
  // DOM changes may free a consumer's retained-font budget without a transport wake.
  if (app_.hasDocument() && app_.document().refreshFontResources()) {
    requestRenderAtEndOfFrame_ = !showSamplePicker_ || samplePresentationPending_;
    window_.wakeEventLoop();
  }
  drainOutputFontDemand();
  if (app_.hasDocument() && (!showSamplePicker_ || samplePresentationPending_)) {
    if (app_.document().document().hasUnresolvedFontResources()) {
      requestCatalogFonts(app_.document().document().renderedFontDependencies(), 0);
      for (const auto& element : app_.selectedElements()) {
        const auto preflight = app_.document().document().preflightFontResourcesForElement(element);
        requestCatalogFonts(preflight.dependencies, 0);
      }
    }
  }
}

void EditorShell::pollAuxiliaryPreviewResult() {
  if (auto result = renderCoordinator_.renderWorker().pollSampleThumbnailResult()) {
    handleAuxiliaryPreviewResult(std::move(*result));
    publishSampleThumbnailStats();
  }
}

void EditorShell::handleAuxiliaryPreviewResult(SampleThumbnailRenderResult result) {
  if (result.taskGeneration != previewTaskGeneration_) {
    return;
  }
  const auto fontOutcome = ClassifyTemporaryFontResources(
      result.fontDependencies, svg::FontResourcePreflight::Status::Ready);
  const bool pending = (result.outcome == SampleThumbnailRenderOutcome::FontsPending ||
                        result.outcome == SampleThumbnailRenderOutcome::Rendered) &&
                       fontOutcome == SampleThumbnailRenderOutcome::FontsPending;
  const bool rendered = result.outcome == SampleThumbnailRenderOutcome::Rendered &&
                        fontOutcome == SampleThumbnailRenderOutcome::Rendered &&
                        !result.bitmap.empty();
  if (result.kind == AuxiliaryPreviewKind::GradientRamp) {
    handleGradientRampResult(std::move(result), rendered);
  } else if (result.kind == AuxiliaryPreviewKind::FontFamily) {
    handleFontPreviewResult(std::move(result), pending, rendered);
  } else {
    handleSamplePreviewResult(std::move(result), pending, rendered);
  }
}

void EditorShell::persistFontPreview(const std::string& family,
                                     std::string_view outlinedSvg) const {
#ifdef __EMSCRIPTEN__
  (void)family;
  (void)outlinedSvg;
#else
  if (!fontPreviewCache_ || outlinedSvg.empty()) {
    return;
  }
  const auto identityIt = fontPreviewIdentities_.find(family);
  const auto bitmapIt = fontPreviewBitmaps_.find(family);
  if (identityIt == fontPreviewIdentities_.end() || bitmapIt == fontPreviewBitmaps_.end() ||
      !bitmapIt->second.has_value()) {
    return;
  }
  const auto& dependencies = identityIt->second.dependencies;
  if (dependencies.size() != 1) {
    return;
  }
  const svg::FontFaceAvailability current =
      fontCatalog_.availability(family, svg::FontFaceRequest{});
  const auto& dependency = dependencies.front();
  if (FontPreviewKey(dependency.family) != FontPreviewKey(family) ||
      dependency.request != svg::FontFaceRequest{} ||
      dependency.availability.contentId != current.contentId ||
      dependency.availability.contentGeneration != current.contentGeneration) {
    return;
  }
  fontPreviewCache_->store(family, PersistentFontIdentity(current), outlinedSvg, *bitmapIt->second);
#endif
}

void EditorShell::handleFontPreviewResult(SampleThumbnailRenderResult result, bool pending,
                                          bool rendered) {
  if (!fontPreviewInFlight_ || result.key != FontPreviewKey(*fontPreviewInFlight_)) {
    return;
  }
  const std::string family = std::move(*fontPreviewInFlight_);
  fontPreviewInFlight_.reset();
  if (pending) {
    waitingFontPreviews_.insertOrAssign(
        family, PendingPreviewFonts{.dependencies = std::move(result.fontDependencies),
                                    .wakeRevision = result.fontWakeRevision,
                                    .taskGeneration = result.taskGeneration});
  } else if (rendered) {
    fontPreviewBitmaps_.insertOrAssign(family, std::move(result.bitmap));
    fontPreviewIdentities_.insertOrAssign(
        family, PreviewFontIdentity{.resourceRevision = result.fontResourceRevision,
                                    .dependencies = std::move(result.fontDependencies)});
    persistFontPreview(family, result.outlinedSvg);
    std::erase(fontPreviewOrder_, family);
    fontPreviewOrder_.push_back(family);
    trimFontPreviewMemory();
  } else if (result.outcome != SampleThumbnailRenderOutcome::Cancelled) {
    fontPreviewBitmaps_.insertOrAssign(family, std::nullopt);
    std::erase(fontPreviewOrder_, family);
    fontPreviewOrder_.push_back(family);
    trimFontPreviewMemory();
  }
}

void EditorShell::handleSamplePreviewResult(SampleThumbnailRenderResult result, bool pending,
                                            bool rendered) {
  const auto index = static_cast<std::size_t>(result.key);
  if (sampleThumbnailInFlightIndex_ != index) {
    return;
  }
  sampleThumbnailInFlightIndex_.reset();
  if (!showSamplePicker_ || !visibleSamplePreviewIndices_.contains(index)) {
    return;
  }
  if (pending) {
    waitingSamplePreviews_.insertOrAssign(
        index, PendingPreviewFonts{.dependencies = std::move(result.fontDependencies),
                                   .wakeRevision = result.fontWakeRevision,
                                   .taskGeneration = result.taskGeneration});
  } else if (result.outcome != SampleThumbnailRenderOutcome::Cancelled) {
    finishedSamplePreviewIndices_.insert(index);
    if (rendered && index < sampleThumbnailBitmaps_.size()) {
      sampleThumbnailBitmaps_[index] = std::move(result.bitmap);
      samplePreviewIdentities_.insertOrAssign(
          index, PreviewFontIdentity{.resourceRevision = result.fontResourceRevision,
                                     .dependencies = std::move(result.fontDependencies)});
    }
  }
  while (finishedSamplePreviewIndices_.contains(sampleThumbnailGenerationCursor_)) {
    ++sampleThumbnailGenerationCursor_;
  }
}

void EditorShell::retryPendingFontPreviews() {
  const auto store = fontCatalog_.encodedStore();
  if (!store) {
    return;
  }
  const auto wakeRevision = store->wakeRevision();
  const auto mayRetry = [&](const PendingPreviewFonts& task) {
    if (task.wakeRevision == wakeRevision) {
      return false;
    }
    return std::ranges::any_of(task.dependencies, [&](const auto& dependency) {
      if (dependency.state == svg::FontFaceLoadState::WaitingForAdmission) {
        return true;
      }
      if (dependency.state != svg::FontFaceLoadState::WaitingForBytes) {
        return false;
      }
      const auto current = fontCatalog_.availability(dependency.family, dependency.request);
      return current != dependency.availability && (current.state == svg::FontAssetState::Ready ||
                                                    current.state == svg::FontAssetState::Failed);
    });
  };
  for (auto it = waitingFontPreviews_.begin(); it != waitingFontPreviews_.end();) {
    requestCatalogFonts(it->second.dependencies, 1);
    if (mayRetry(it->second)) {
      pendingFontPreviews_.push_back(it->first);
      it = waitingFontPreviews_.eraseUnsorted(it);
    } else {
      ++it;
    }
  }
  for (auto it = waitingSamplePreviews_.begin(); it != waitingSamplePreviews_.end();) {
    requestCatalogFonts(it->second.dependencies, 1);
    if (mayRetry(it->second)) {
      it = waitingSamplePreviews_.eraseUnsorted(it);
    } else {
      ++it;
    }
  }
}

void EditorShell::invalidateChangedFontPreviews() {
  const auto identityChanged = [&](const PreviewFontIdentity& identity) {
    return std::ranges::any_of(identity.dependencies, [&](const auto& dependency) {
      const auto current = fontCatalog_.availability(dependency.family, dependency.request);
      return current.contentId != dependency.availability.contentId ||
             current.contentGeneration != dependency.availability.contentGeneration;
    });
  };
  fontPreviewIdentities_.eraseIf([&](const auto& entry) {
    if (!identityChanged(entry.second)) {
      return false;
    }
    fontPreviewBitmaps_.erase(entry.first);
    if (std::ranges::find(pendingFontPreviews_, entry.first) == pendingFontPreviews_.end() &&
        fontPreviewInFlight_ != entry.first) {
      pendingFontPreviews_.push_back(entry.first);
    }
    return true;
  });
  samplePreviewIdentities_.eraseIf([&](const auto& entry) {
    if (!identityChanged(entry.second)) {
      return false;
    }
    sampleThumbnailBitmaps_[entry.first].reset();
    finishedSamplePreviewIndices_.erase(entry.first);
    sampleThumbnailGenerationCursor_ = std::min(sampleThumbnailGenerationCursor_, entry.first);
    return true;
  });
}

void EditorShell::updateVisiblePreviewTasks() {
  invalidateChangedFontPreviews();
  waitingSamplePreviews_.eraseIf([&](const auto& entry) {
    return !showSamplePicker_ || !visibleSamplePreviewIndices_.contains(entry.first);
  });
  if (sampleThumbnailInFlightIndex_ &&
      (!showSamplePicker_ ||
       !visibleSamplePreviewIndices_.contains(*sampleThumbnailInFlightIndex_))) {
    renderCoordinator_.renderWorker().cancelSampleThumbnailWork();
    ++previewTaskGeneration_;
    fontPreviewInFlight_.reset();
    gradientRampInFlight_.reset();
    sampleThumbnailInFlightIndex_.reset();
    sampleThumbnailRetryPending_ = false;
    // The stable waiting tasks have no worker result outstanding and remain current.
    for (auto& [family, task] : waitingFontPreviews_) {
      task.taskGeneration = previewTaskGeneration_;
    }
    for (auto& [index, task] : waitingSamplePreviews_) {
      task.taskGeneration = previewTaskGeneration_;
    }
  }
  retryPendingFontPreviews();
}

void EditorShell::suspendAuxiliaryPreviewGeneration() {
  renderCoordinator_.renderWorker().cancelSampleThumbnailWork();
  if (fontPreviewInFlight_) {
    std::string family = std::move(*fontPreviewInFlight_);
    fontPreviewInFlight_.reset();
    std::erase(pendingFontPreviews_, family);
    pendingFontPreviews_.push_front(std::move(family));
  }
  gradientRampInFlight_.reset();
  sampleThumbnailInFlightIndex_.reset();
  sampleThumbnailRetryPending_ = false;
  publishSampleThumbnailStats();
}

bool EditorShell::auxiliaryPreviewWorkPaused() const {
  return animationPreview_ || (editingMotionTimeline() && !motionPaused_) || animationResetPending_;
}

void EditorShell::advanceVisiblePreviews() {
  if (auxiliaryPreviewWorkPaused()) {
    return;
  }
  if (internal::ShouldAdvanceSampleThumbnails(showSamplePicker_, samplePresentationPending_)) {
    ensureSampleThumbnails();
  } else if (!showSamplePicker_) {
    advanceFontPreviewGeneration();
  }
}

std::optional<std::size_t> EditorShell::nextEligibleSampleThumbnail(std::size_t sampleCount) const {
  for (std::size_t index = 0; index < sampleCount; ++index) {
    if (visibleSamplePreviewIndices_.contains(index) &&
        !finishedSamplePreviewIndices_.contains(index) && !waitingSamplePreviews_.contains(index)) {
      return index;
    }
  }
  return std::nullopt;
}

void EditorShell::ensureSampleThumbnails() {
  const std::span<const EditorSample> samples = GetEditorSampleCatalog();
  if (sampleThumbnailBitmaps_.empty()) {
    sampleThumbnailBitmaps_.resize(samples.size());
  }
  pollAuxiliaryPreviewResult();
  if (!samplePickerHasPresentedFrame_) {
    samplePickerHasPresentedFrame_ = true;
    window_.wakeEventLoop();
    publishSampleThumbnailStats();
    return;
  }
  auto& renderWorker = renderCoordinator_.renderWorker();
  if (sampleThumbnailInFlightIndex_ || fontPreviewInFlight_ || renderWorker.isBusy()) {
    sampleThumbnailRetryPending_ = false;
    publishSampleThumbnailStats();
    return;
  }
  const auto next = nextEligibleSampleThumbnail(samples.size());
  if (!next) {
    sampleThumbnailRetryPending_ = false;
    publishSampleThumbnailStats();
    return;
  }
  if (!samples[*next].source.request()) {
    if (samples[*next].source.resource.failed()) {
      finishedSamplePreviewIndices_.insert(*next);
    }
    return;
  }
  const auto store = fontCatalog_.encodedStore();
  const auto sourceLease = samples[*next].source.lease();
  SampleThumbnailRenderRequest request{
      .key = *next,
      .taskGeneration = previewTaskGeneration_,
      .fontWakeRevision = store ? store->wakeRevision() : 0,
      .source = std::string(sourceLease.text()),
      .dimensions = Vector2i(192, 120),
  };
#ifndef __EMSCRIPTEN__
  request.nativeRenderer = &renderCoordinator_.renderer();
#endif
  sampleThumbnailRetryPending_ = !renderWorker.requestSampleThumbnail(std::move(request));
  if (!sampleThumbnailRetryPending_) {
    sampleThumbnailInFlightIndex_ = *next;
  }
  publishSampleThumbnailStats();
}

void EditorShell::cancelSampleThumbnailGeneration() {
  renderCoordinator_.renderWorker().cancelSampleThumbnailWork();
  ++previewTaskGeneration_;
  sampleThumbnailInFlightIndex_.reset();
  sampleThumbnailRetryPending_ = false;
  fontPreviewInFlight_.reset();
  gradientRampInFlight_.reset();
  pendingFontPreviews_.clear();
  waitingFontPreviews_.clear();
  waitingSamplePreviews_.clear();
  visibleFontPreviewFamilies_.clear();
  visibleSamplePreviewIndices_.clear();
  for (const auto& family : backgroundFontPreviewFamilies_) {
    if (!fontPreviewBitmaps_.contains(family)) {
      pendingFontPreviews_.push_back(family);
    }
  }
  publishSampleThumbnailStats();
}

void EditorShell::requestFontPreviews(const std::vector<std::string>& families) {
  bool queued = false;
  for (auto it = families.rbegin(); it != families.rend(); ++it) {
    const std::string& family = *it;
    if (!fontCatalog_.hasFamily(family) || fontPreviewBitmaps_.contains(family) ||
        waitingFontPreviews_.contains(family) || fontPreviewInFlight_ == family) {
      continue;
    }
    std::erase(pendingFontPreviews_, family);
    pendingFontPreviews_.push_front(family);
    queued = true;
  }
  if (queued) {
    window_.wakeEventLoop();
    publishSampleThumbnailStats();
  }
}

void EditorShell::advanceFontPreviewGeneration() {
  pollAuxiliaryPreviewResult();
  retryPendingFontPreviews();
  auto& renderWorker = renderCoordinator_.renderWorker();
  if (fontPreviewInFlight_ || sampleThumbnailInFlightIndex_ || pendingFontPreviews_.empty() ||
      renderWorker.isBusy()) {
    sampleThumbnailRetryPending_ = false;
    return;
  }
  const double displayScale = window_.displayScale();
  const Vector2i dimensions(
      std::max(1, static_cast<int>(std::ceil(kFontPreviewWidth * displayScale))),
      std::max(1, static_cast<int>(std::ceil(kFontPreviewHeight * displayScale))));
#ifndef __EMSCRIPTEN__
  if (fontPreviewCache_) {
    const std::string& pendingFamily = pendingFontPreviews_.front();
    const svg::FontFaceAvailability availability =
        fontCatalog_.availability(pendingFamily, svg::FontFaceRequest{});
    if (auto bitmap = fontPreviewCache_->load(pendingFamily, PersistentFontIdentity(availability),
                                              dimensions)) {
      const std::string family = std::move(pendingFontPreviews_.front());
      pendingFontPreviews_.pop_front();
      fontPreviewBitmaps_.insertOrAssign(family, std::move(*bitmap));
      fontPreviewIdentities_.insertOrAssign(
          family, PreviewFontIdentity{.dependencies = {svg::FontFaceDependency{
                                          .family = family,
                                          .request = {},
                                          .availability = availability,
                                          .state = svg::FontFaceLoadState::Loaded}}});
      std::erase(fontPreviewOrder_, family);
      fontPreviewOrder_.push_back(family);
      trimFontPreviewMemory();
      window_.wakeEventLoop();
      publishSampleThumbnailStats();
      return;
    }
  }
#endif
  if (!foregroundPresentationAcknowledged()) {
    requestForegroundPresentationWake();
    return;
  }
  std::string family = std::move(pendingFontPreviews_.front());
  pendingFontPreviews_.pop_front();
  const auto store = fontCatalog_.encodedStore();
  SampleThumbnailRenderRequest request{
      .kind = AuxiliaryPreviewKind::FontFamily,
      .key = FontPreviewKey(family),
      .taskGeneration = previewTaskGeneration_,
      .fontWakeRevision = store ? store->wakeRevision() : 0,
      .source = FontPreviewSvg(family),
      .dimensions = dimensions,
  };
#ifndef __EMSCRIPTEN__
  request.nativeRenderer = &renderCoordinator_.renderer();
#endif
  if (renderWorker.requestSampleThumbnail(std::move(request))) {
    fontPreviewInFlight_ = std::move(family);
    sampleThumbnailRetryPending_ = false;
  } else {
    pendingFontPreviews_.push_front(std::move(family));
    sampleThumbnailRetryPending_ = true;
  }
  publishSampleThumbnailStats();
}

void EditorShell::trimFontPreviewMemory() {
  constexpr std::size_t kMaxResidentPreviews = 256;
  bool changed = false;
  std::size_t protectedCount = 0;
  while (fontPreviewBitmaps_.size() > kMaxResidentPreviews && !fontPreviewOrder_.empty()) {
    const std::string family = std::move(fontPreviewOrder_.front());
    fontPreviewOrder_.pop_front();
    if (!fontPreviewBitmaps_.contains(family)) {
      continue;
    }
    if (visibleFontPreviewFamilies_.contains(family)) {
      fontPreviewOrder_.push_back(family);
      if (++protectedCount < fontPreviewOrder_.size()) {
        continue;
      }
      fontPreviewOrder_.pop_back();
    }
    protectedCount = 0;
    fontPreviewBitmaps_.erase(family);
    fontPreviewIdentities_.erase(family);
    changed = true;
  }
  if (changed) {
    std::vector<std::uint64_t> keys;
    keys.reserve(fontPreviewBitmaps_.size());
    for (const auto& [family, bitmap] : fontPreviewBitmaps_) {
      keys.push_back(FontPreviewKey(family));
    }
    fontPreviewTextures_.retainThumbnailsOnly(keys);
  }
}

FormatBarFontPreview EditorShell::fontPreviewForFamily(std::string_view family) {
  const auto it = fontPreviewBitmaps_.find(std::string(family));
  if (it == fontPreviewBitmaps_.end() || !it->second.has_value()) {
    return {};
  }
  const Vector2i dimensions(
      std::max(1, static_cast<int>(std::ceil(kFontPreviewWidth * window_.displayScale()))),
      std::max(1, static_cast<int>(std::ceil(kFontPreviewHeight * window_.displayScale()))));
  if (it->second->dimensions != dimensions) {
    fontPreviewIdentities_.erase(it->first);
    fontPreviewBitmaps_.eraseUnsorted(it);
    return {};
  }
  const GlTextureCache::ThumbnailTextureView uploaded =
      fontPreviewTextures_.uploadThumbnail(FontPreviewKey(family), *it->second);
  return FormatBarFontPreview{
      .texture = static_cast<std::uint64_t>(uploaded.texture),
      .uvMaxX = static_cast<float>(uploaded.uvBottomRight.x),
      .uvMaxY = static_cast<float>(uploaded.uvBottomRight.y),
      .width = static_cast<float>(kFontPreviewWidth),
      .height = static_cast<float>(kFontPreviewHeight),
  };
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
  const SamplePickerThumbnailProvider thumbnailProvider =
      [this](const EditorSample&, std::size_t index) -> SamplePickerThumbnail {
    if (index >= sampleThumbnailBitmaps_.size() || !sampleThumbnailBitmaps_[index].has_value()) {
      return {};
    }
    constexpr std::uint64_t kSampleThumbnailKeyBase = 0x53414d5000000000ULL;
    const GlTextureCache::ThumbnailTextureView uploaded = sampleThumbnailTextures_.uploadThumbnail(
        kSampleThumbnailKeyBase + index, *sampleThumbnailBitmaps_[index]);
    return SamplePickerThumbnail{
        .texture = uploaded.texture,
        .uvBottomRight = uploaded.uvBottomRight,
        .aspectRatio = static_cast<float>(sampleThumbnailBitmaps_[index]->dimensions.x) /
                       static_cast<float>(sampleThumbnailBitmaps_[index]->dimensions.y),
    };
  };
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
    // These actions mutate state after the picker has already drawn this frame.
    // Explicitly present the replacement document/modal even if no further DOM
    // input arrives to wake the event-driven browser loop.
    window_.wakeEventLoop();
  }
  (void)samplePickerController_.applyExternalActions(actions);
  if (actions.loadSample) {
    queuePendingSampleLoad(actions.sampleId);
    // Start a clean, idle replacement after this frame's document UI work has already finished.
    processPendingSampleLoad();
    window_.wakeEventLoop();
  }
}

namespace {

ImVec2 ToImVec(const Vector2d& point) {
  return ImVec2(static_cast<float>(point.x), static_cast<float>(point.y));
}

Box2d ScreenBox(const ViewportState& viewport, const Box2d& box) {
  return Box2d(viewport.documentToScreen(box.topLeft), viewport.documentToScreen(box.bottomRight));
}

Box2d PlaceDragChip(Box2d placement, const std::optional<Box2d>& focusChip) {
  if (focusChip &&
      ImRect(ToImVec(placement.topLeft), ToImVec(placement.bottomRight))
          .Overlaps(ImRect(ToImVec(focusChip->topLeft), ToImVec(focusChip->bottomRight)))) {
    const double offset =
        focusChip->topLeft.y - placement.bottomRight.y - kSelectionSizeChipGapFromAabb;
    placement.topLeft.y += offset;
    placement.bottomRight.y += offset;
  }
  return placement;
}

bool FrameHasCurrentChipSelection(const FramePresentation& frame, const EditorApp& app) {
  if (!app.hasDocument() ||
      frame.identity().documentGeneration != app.document().documentGeneration() ||
      !frame.hasSelectionGeometry() || frame.poses().size() != app.selectedElements().size()) {
    return false;
  }
  return std::ranges::equal(app.selectedElements(), frame.poses(),
                            [](const svg::SVGElement& element, const PresentationPose& pose) {
                              return pose.entity == element.entity();
                            });
}

std::vector<Box2d> VisibleFocusHoles(std::span<const Box2d> boxes, const ViewportState& viewport,
                                     const Box2d& artboard) {
  std::vector<Box2d> result;
  for (const Box2d& docBox : boxes) {
    const Box2d screen = ScreenBox(viewport, docBox).inflatedBy(3.0);
    const Vector2d topLeft(std::max(screen.topLeft.x, artboard.topLeft.x),
                           std::max(screen.topLeft.y, artboard.topLeft.y));
    const Vector2d bottomRight(std::min(screen.bottomRight.x, artboard.bottomRight.x),
                               std::min(screen.bottomRight.y, artboard.bottomRight.y));
    if (topLeft.x < bottomRight.x && topLeft.y < bottomRight.y) {
      result.emplace_back(topLeft, bottomRight);
    }
    if (result.size() == 128) {
      break;
    }
  }
  return result;
}

bool FocusChromeReadyForFrame(const std::optional<Box2d>& projected, bool projectedUse,
                              std::uint64_t capturedVersion, const FramePresentation& frame,
                              std::span<const Box2d> bounds) {
  return (projected || projectedUse || capturedVersion == frame.identity().version) &&
         !bounds.empty() && frame.documentClipRect().has_value();
}

std::vector<Box2d> EffectiveFocusBounds(const std::optional<Box2d>& projected,
                                        std::vector<Box2d> projectedUse,
                                        std::span<const Box2d> cached) {
  if (projected) {
    return {*projected};
  }
  return projectedUse.empty() ? std::vector<Box2d>(cached.begin(), cached.end())
                              : std::move(projectedUse);
}

std::optional<Box2d> ProjectedSelectionSnapshotBounds(const SelectionChromeSnapshot& source,
                                                      const Transform2d& documentFromSource) {
  const SelectionChromeSnapshot projected =
      OverlayRenderer::projectSelectionSnapshot(source, documentFromSource);
  std::optional<Box2d> result;
  const auto merge = [&](const Box2d& bounds) {
    result = result ? std::make_optional(Box2d::Union(*result, bounds)) : bounds;
  };
  for (const Box2d& bounds : projected.aabbsDoc) {
    merge(bounds);
  }
  for (const SelectionChromeSnapshot::PathItem& path : projected.paths) {
    if (!path.pathDoc.empty()) {
      merge(path.pathDoc.bounds());
    }
  }
  return result;
}

std::vector<Box2d> ProjectOccurrenceSelectionBounds(
    const FramePresentation& frame, std::span<const Transform2d> instanceFromSource) {
  std::vector<Box2d> result;
  result.reserve(instanceFromSource.size());
  for (const Transform2d& transform : instanceFromSource) {
    const auto bounds = ProjectedSelectionSnapshotBounds(frame.chrome(), transform);
    if (!bounds) {
      return {};
    }
    result.push_back(*bounds);
  }
  return result;
}

void DrawFocusScrimRow(ImDrawList& draw, const Box2d& artboard, std::span<const Box2d> holes,
                       double top, double bottom, ImU32 color) {
  double x = artboard.topLeft.x;
  for (const Box2d& hole : holes) {
    if (hole.topLeft.y > top || hole.bottomRight.y <= top) {
      continue;
    }
    if (hole.topLeft.x > x) {
      draw.AddRectFilled(ToImVec(Vector2d(x, top)), ToImVec(Vector2d(hole.topLeft.x, bottom)),
                         color);
    }
    x = std::max(x, hole.bottomRight.x);
  }
  if (x < artboard.bottomRight.x) {
    draw.AddRectFilled(ToImVec(Vector2d(x, top)), ToImVec(Vector2d(artboard.bottomRight.x, bottom)),
                       color);
  }
}

void DrawFocusScrim(ImDrawList& draw, const Box2d& artboard, std::vector<Box2d> holes,
                    ImU32 color) {
  std::vector<double> edges{artboard.topLeft.y, artboard.bottomRight.y};
  for (const Box2d& hole : holes) {
    edges.push_back(hole.topLeft.y);
    edges.push_back(hole.bottomRight.y);
  }
  std::sort(edges.begin(), edges.end());
  edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
  std::ranges::sort(holes, {}, [](const Box2d& box) { return box.topLeft.x; });
  // Each strip fills the complement of the union, so overlapping instances stay bright.
  for (std::size_t i = 1; i < edges.size(); ++i) {
    DrawFocusScrimRow(draw, artboard, holes, edges[i - 1], edges[i], color);
  }
}

Path XrayOutline(const EditorApp& app, svg::SVGElement element) {
  Transform2d intoInstance = app.focusedInstanceFromSource();
  if (const auto focused = app.focusedUse()) {
    return SnapshotXrayOutlineForOccurrence(focused->cast<svg::SVGGraphicsElement>(), element,
                                            intoInstance);
  }
  if (const auto use = element.tryCast<svg::SVGUseElement>()) {
    return SnapshotXrayOutlineForUse(*use).transformed(intoInstance);
  }
  const auto chrome = OverlayRenderer::captureChromeSnapshot(
      {}, std::nullopt, {}, std::nullopt, std::span<const svg::SVGElement>(&element, 1));
  PathBuilder outline;
  for (const auto& item : chrome.hoverPaths) {
    outline.addPath(item.pathDoc);
  }
  if (chrome.hoverPaths.empty()) {
    for (const auto& box : chrome.hoverAabbsDoc) {
      outline.addRect(box);
    }
  }
  return outline.build().transformed(intoInstance);
}

void StrokeXrayOutline(ImDrawList& draw, const ViewportState& viewport, const Path& path,
                       ImU32 color, float width) {
  const auto screen = [&](const Vector2d& point) {
    return ToImVec(viewport.documentToScreen(point));
  };
  path.forEach([&](Path::Verb verb, std::span<const Vector2d> points) {
    switch (verb) {
      case Path::Verb::MoveTo:
        draw.PathStroke(color, 0, width);
        draw.PathLineTo(screen(points[0]));
        break;
      case Path::Verb::LineTo: draw.PathLineTo(screen(points[0])); break;
      case Path::Verb::QuadTo:
        draw.PathBezierQuadraticCurveTo(screen(points[0]), screen(points[1]));
        break;
      case Path::Verb::CurveTo:
        draw.PathBezierCubicCurveTo(screen(points[0]), screen(points[1]), screen(points[2]));
        break;
      case Path::Verb::ClosePath: draw.PathStroke(color, ImDrawFlags_Closed, width); break;
    }
  });
  draw.PathStroke(color, 0, width);
}
}  // namespace

void EditorShell::handleCanvasPick(bool eligible, const Vector2d& point, double pixelsPerDocUnit) {
  captureReleasedBufferedDrag();
  const bool xrayEligible = activeTool_ == ToolId::DirectSelect && eligible;
  const auto& pending = interactionController_.pendingClick();
  updateXrayHover(xrayEligible, pending ? pending->documentPoint : point);
  if (!handleXrayPress(xrayEligible, point, pixelsPerDocUnit)) {
    dispatchBufferedRenderPaneClick(isSelectionToolActive(), activeTool_ == ToolId::Pen,
                                    activeTool_ == ToolId::Text, pixelsPerDocUnit);
  }
  renderXrayMenu();
}

bool EditorShell::xraySceneMatches() const {
  const auto& document = app_.document();
  return xray_.version == document.currentFrameVersion() &&
         xray_.generation == document.documentGeneration() && xray_.scope == app_.editingScope() &&
         xray_.instance == app_.focusedUse();
}

void EditorShell::updateXrayHover(bool eligible, const Vector2d& point) {
  if (activeTool_ != ToolId::DirectSelect || !app_.hasDocument() || animationPreview_) {
    xray_ = {};
    return;
  }
  const bool sameScene = xraySceneMatches();
  if (ImGui::IsPopupOpen(kXrayPopup) && sameScene) {
    return;
  }
  if (!eligible || selectTool_.isDragging() || selectTool_.isMarqueeing()) {
    xray_ = {};
    return;
  }
  if (sameScene && xray_.point == point) {
    return;
  }
  refreshXrayCandidates(point, sameScene);
}

void EditorShell::refreshXrayCandidates(const Vector2d& point, bool sameScene) {
  const auto& document = app_.document();
  const auto access = app_.document().document().tryWriteAccess();
  if (!access) {
    xray_ = {};
    return;
  }
  const auto hits = app_.xrayHits(point);
  if (!sameScene ||
      !std::ranges::equal(hits, xray_.candidates, {}, std::identity{}, &XrayCandidate::element)) {
    xray_.candidates.clear();
    for (const auto& hit : hits) {
      xray_.candidates.push_back({hit, ElementContextMenuLabel(hit), XrayOutline(app_, hit)});
    }
  }
  xray_.point = point;
  xray_.version = document.currentFrameVersion();
  xray_.generation = document.documentGeneration();
  xray_.scope = app_.editingScope();
  xray_.instance = app_.focusedUse();
  xrayEmphasis_ = 0;
}

void EditorShell::chooseXrayHit(std::size_t index, bool additive) {
  const svg::SVGElement element = xray_.candidates[index].element;
  if (additive) {
    app_.toggleInSelection(element);
  } else {
    app_.setSelection(element);
  }
  renderCoordinator_.requestSelectionGeometryRefresh();
  requestRenderAtEndOfFrame_ = true;
}

bool EditorShell::handleXrayPress(bool eligible, const Vector2d& currentPoint,
                                  double pixelsPerDocUnit) {
  const auto& pending = interactionController_.pendingClick();
  if (!eligible || !pending || pending->modifiers.doubleClick || pending->releasedDragPoint ||
      ImGui::IsMouseDragging(ImGuiMouseButton_Left, kXrayDragThresholdScreenPx)) {
    return false;
  }
  if (internal::XrayPointerMoved(pending->documentPoint, currentPoint, pixelsPerDocUnit)) {
    return false;
  }
  if (!xray_.point) {
    return true;  // The worker will wake the UI when document access becomes available.
  }
  if (xray_.candidates.empty()) {
    return false;
  }
  if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
    chooseXrayHit(0, pending->modifiers.shift);
  } else {
    const float remaining =
        static_cast<float>(kXrayHoldSeconds - ImGui::GetIO().MouseDownDuration[0]);
    if (remaining > 0.0f) {
      selectionFlyoutWakeSeconds_ = remaining;
      return true;
    }
    xrayAdditive_ = pending->modifiers.shift;
    ImGui::OpenPopup(kXrayPopup);
  }
  interactionController_.clearPendingClick();
  return true;
}

void EditorShell::renderXrayMenu() {
  if (!ImGui::IsPopupOpen(kXrayPopup)) {
    return;
  }
  ImGui::SetNextWindowSizeConstraints(ImVec2(190, 0), ImVec2(360, 260));
  if (!ImGui::BeginPopup(kXrayPopup)) {
    return;
  }
  if (xray_.candidates.empty()) {
    ImGui::CloseCurrentPopup();
  }
  ImGui::TextDisabled("Objects under pointer");
  ImGui::Separator();
  xrayEmphasis_ = 0;
  for (std::size_t i = 0; i < xray_.candidates.size(); ++i) {
    ImGui::PushID(static_cast<int>(i));
    const auto& candidate = xray_.candidates[i];
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float height = ImGui::GetFrameHeight();
    const float width =
        std::clamp(ImGui::CalcTextSize(candidate.label.c_str()).x + 24.0f, 174.0f, 340.0f);
    const bool chosen =
        ImGui::Selectable("##object", ContainsElement(app_.selectedElements(), candidate.element),
                          ImGuiSelectableFlags_SpanAvailWidth, ImVec2(width, height));
    const auto& theme = EditorTheme::Active();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddCircleFilled(ImVec2(start.x + 7, start.y + height * 0.5f), 3,
                          i == 0 ? kXrayGreen : WithAlpha(kXrayGreen, 110));
    draw->AddText(ImVec2(start.x + 19, start.y + (height - ImGui::GetTextLineHeight()) * 0.5f),
                  theme.textPrimary, candidate.label.c_str());
    if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) {
      xrayEmphasis_ = i;
    }
    if (chosen) {
      chooseXrayHit(i, xrayAdditive_ || ImGui::GetIO().KeyShift);
    }
    ImGui::PopID();
  }
  ImGui::EndPopup();
}

bool EditorShell::xrayPresentationMatches(const PresentationIdentity& identity) const {
  return identity.documentGeneration == xray_.generation && identity.version == xray_.version;
}

void EditorShell::drawXrayOutlines(const FramePresentation* frame) const {
  if (frame == nullptr || xray_.candidates.empty() || selectTool_.isDragging() ||
      selectTool_.isMarqueeing() || !xrayPresentationMatches(frame->identity())) {
    return;
  }
  const auto& viewport = frame->viewport();
  const auto artboard = viewport.imageScreenRect();
  auto& draw = *ImGui::GetWindowDrawList();
  draw.PushClipRect(ToImVec(artboard.topLeft), ToImVec(artboard.bottomRight), true);
  for (std::size_t i = xray_.candidates.size(); i-- > 0;) {
    if (i != xrayEmphasis_) {
      StrokeXrayOutline(draw, viewport, xray_.candidates[i].outline, WithAlpha(kXrayGreen, 120),
                        1.5f);
    }
  }
  StrokeXrayOutline(draw, viewport, xray_.candidates[xrayEmphasis_].outline, kXrayGreen, 2);
  draw.PopClipRect();
}

void EditorShell::renderUseSelectionBadge(const FramePresentation& frame) {
  if (app_.selectedElements().size() != 1 || frame.selectionBounds().size() != 1 ||
      !frame.hasSelectionGeometry()) {
    return;
  }
  const auto& selected = app_.selectedElements().front();
  if (const auto access = app_.document().document().tryReadAccess()) {
    useBadgeSelection_ =
        selected.tryType() == svg::ElementType::Use ? std::make_optional(selected) : std::nullopt;
  }
  if (useBadgeSelection_ != selected) {
    return;
  }
  const auto& theme = EditorTheme::Active();
  const Box2d bounds = ScreenBox(frame.viewport(), frame.selectionBounds().front());
  const ImVec2 size = ImGui::CalcTextSize("Use instance");
  const Box2d& pane = frame.paneClipRect();
  const Vector2d origin(std::clamp(bounds.topLeft.x, pane.topLeft.x,
                                   std::max(pane.topLeft.x, pane.bottomRight.x - size.x - 14.0)),
                        std::min(bounds.bottomRight.y + 7.0, pane.bottomRight.y - size.y - 6.0));
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(ToImVec(origin), ToImVec(origin + Vector2d(size.x + 14, size.y + 6)),
                      WithAlpha(theme.surfaceOverlay, 248), theme.radiusControl);
  draw->AddText(ToImVec(origin + Vector2d(7, 3)), theme.textPrimary, "Use instance");
}

std::optional<Box2d> EditorShell::projectFocusedGroupBounds(const FramePresentation& frame) const {
  if (!selectTool_.isDragging() || focusChromeScope_ != app_.editingScope() || app_.focusedUse() ||
      focusChromeBounds_.empty() ||
      focusChromeGeometryRevision_ != frame.identity().geometryRevision ||
      focusChromeSelection_ != app_.selectedElements() ||
      !FrameHasCurrentChipSelection(frame, app_) || frame.selectionBounds().empty()) {
    return std::nullopt;
  }
  // Project the already captured stationary geometry with the selection of this presented frame.
  // Reading live group geometry here would both contend with the renderer and mix frame versions.
  Box2d bounds = CombinedSelectionBounds(frame.selectionBounds());
  if (focusChromeStationaryBounds_) {
    bounds.addBox(*focusChromeStationaryBounds_);
  }
  return bounds;
}

std::vector<Box2d> EditorShell::projectFocusedUseBounds(const FramePresentation& frame) {
  if (!selectTool_.isDragging() || !app_.focusedUse() ||
      focusChromeSelection_ != app_.selectedElements()) {
    focusChromePresentedSelectionBounds_.clear();
    return {};
  }
  focusChromePresentedSelectionBounds_ =
      ProjectOccurrenceSelectionBounds(frame, focusChromeInstanceTransforms_);
  return ComposeEditingFocusBounds(focusChromeStationaryOccurrenceBounds_,
                                   focusChromePresentedSelectionBounds_);
}

void EditorShell::refreshEditingFocusChrome(const FramePresentation& frame) {
  const auto& scope = app_.editingScope();
  const auto& use = app_.focusedUse();
  const bool changed = focusChromeScope_ != scope || focusChromeUse_ != use;
  if (changed) {
    focusChromeBounds_.clear();
    focusChromeSelectionBounds_.clear();
    focusChromeStationaryBounds_.reset();
    focusChromeInstanceTransforms_.clear();
    focusChromeStationaryOccurrenceBounds_.clear();
    focusChromePresentedSelectionBounds_.clear();
  }
  const auto version = frame.identity().version;
  if (!changed && focusChromeVersion_ == version &&
      focusChromeSelection_ == app_.selectedElements()) {
    return;
  }
  const auto access = app_.document().document().tryWriteAccess();
  if (!access || app_.document().currentFrameVersion() != version) {
    return;
  }
  captureEditingFocusChrome(frame);
}

void EditorShell::captureEditingFocusChrome(const FramePresentation& frame) {
  const auto& scope = app_.editingScope();
  const auto& use = app_.focusedUse();
  focusChromeBounds_ = app_.editingFocusBounds();
  focusChromeScope_ = scope;
  focusChromeUse_ = use;
  focusChromeVersion_ = frame.identity().version;
  focusChromeSelection_ = app_.selectedElements();
  focusChromeGeometryRevision_ = frame.identity().geometryRevision;
  focusChromeStationaryBounds_ = !use && !focusChromeSelection_.empty()
                                     ? SnapshotStationaryScopeBounds(*scope, focusChromeSelection_)
                                     : std::nullopt;
  const bool definition = app_.editingUseDefinition();
  const auto& focusElement = definition ? *use : *scope;
  focusChromeLabel_ = definition ? "<use>" : "<g>";
  if (const auto id = CompactElementId(focusElement); !id.empty()) {
    focusChromeLabel_ += " #" + id;
  }
  focusChromeSelectionBounds_ =
      use ? SnapshotSelectionWorldBoundsForUse(focusChromeSelection_,
                                               use->cast<svg::SVGGraphicsElement>(),
                                               app_.focusedInstanceFromSource())
          : std::vector<Box2d>{};
  focusChromeInstanceTransforms_ = app_.editingFocusInstanceTransforms();
  focusChromeStationaryOccurrenceBounds_.clear();
  focusChromePresentedSelectionBounds_.clear();
  if (use) {
    focusChromeStationaryOccurrenceBounds_ = SnapshotStationaryScopeBoundsForUse(
        *scope, focusChromeSelection_, use->cast<svg::SVGGraphicsElement>());
  }
}

void EditorShell::renderFocusedUseSelection(const ViewportState& viewport) {
  const std::span<const Box2d> selectionBounds =
      focusChromePresentedSelectionBounds_.empty()
          ? std::span<const Box2d>(focusChromeSelectionBounds_)
          : std::span<const Box2d>(focusChromePresentedSelectionBounds_);
  if (selectionBounds.empty() || focusChromeSelection_ != app_.selectedElements()) {
    return;
  }
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImU32 accent = EditorTheme::Active().accentDefault;
  for (const Box2d& bounds : selectionBounds) {
    const Box2d box = ScreenBox(viewport, bounds);
    draw->AddRect(ToImVec(box.topLeft), ToImVec(box.bottomRight), accent);
  }
  const std::optional<Box2d> active =
      FocusedUseHandleBounds(focusChromeSelectionBounds_, focusChromePresentedSelectionBounds_);
  if (!active) {
    return;
  }
  for (const Vector2d& corner : TransformedBoxCorners(*active, Transform2d())) {
    const Vector2d center = viewport.documentToScreen(corner);
    draw->AddRectFilled(ToImVec(center - Vector2d(3, 3)), ToImVec(center + Vector2d(3, 3)), accent);
  }
}

Box2d EditorShell::renderFocusChip(const Box2d& outline) {
  const auto textSize =
      SelectionSizeChipTextSize(focusChromeLabel_, SelectionSizeChipFont(uiFontBold_));
  const Vector2d size(textSize.x + 2.0 * kSelectionSizeChipPaddingX,
                      textSize.y + 2.0 * kSelectionSizeChipPaddingY);
  const Vector2d origin(outline.topLeft.x,
                        outline.topLeft.y - kSelectionSizeChipGapFromAabb - size.y);
  const Box2d rect(origin, origin + size);
  drawCanvasChip(rect, focusChromeLabel_);
  return rect;
}

std::optional<Box2d> EditorShell::renderCanvasEditingFocus(const FramePresentation* frame) {
  if (!frame || animationPreview_) {
    return std::nullopt;
  }
  if (!app_.editingScope()) {
    focusChromeBounds_.clear();
    focusChromeScope_.reset();
    focusChromeUse_.reset();
    focusChromeSelection_.clear();
    renderUseSelectionBadge(*frame);
    return std::nullopt;
  }
  const auto projected = projectFocusedGroupBounds(*frame);
  const std::vector<Box2d> projectedUseBounds = projectFocusedUseBounds(*frame);
  if (!projected) {
    refreshEditingFocusChrome(*frame);
  }
  const std::vector<Box2d> bounds =
      EffectiveFocusBounds(projected, projectedUseBounds, focusChromeBounds_);
  if (!FocusChromeReadyForFrame(projected, !projectedUseBounds.empty(), focusChromeVersion_, *frame,
                                bounds)) {
    return std::nullopt;
  }

  const auto& viewport = frame->viewport();
  const Box2d& artboard = *frame->documentClipRect();
  const auto& theme = EditorTheme::Active();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->PushClipRect(ToImVec(artboard.topLeft), ToImVec(artboard.bottomRight), true);
  DrawFocusScrim(*draw, artboard, VisibleFocusHoles(bounds, viewport, artboard),
                 theme.isolationScrim);
  for (std::size_t i = 0; i < bounds.size(); ++i) {
    const Box2d box = ScreenBox(viewport, bounds[i]).inflatedBy(3.0);
    const bool primary = i == 0;
    draw->AddRect(ToImVec(box.topLeft), ToImVec(box.bottomRight),
                  primary ? theme.isolationOutline : WithAlpha(theme.isolationOutline, 155),
                  theme.radiusControl, 0, primary ? 2.0f : 1.0f);
  }
  renderFocusedUseSelection(viewport);
  draw->PopClipRect();
  return renderFocusChip(ScreenBox(viewport, bounds.front()).inflatedBy(3.0));
}

namespace {

void DrawIsolationTrail(const Box2d& rect, const IsolationTrail& trail, bool hovered) {
  const auto& theme = EditorTheme::Active();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 lo = ToImVec(rect.topLeft);
  const ImVec2 hi = ToImVec(rect.bottomRight);
  const float mid = (lo.y + hi.y) * 0.5f;
  const float textY = mid - ImGui::GetTextLineHeight() * 0.5f;
  draw->PushClipRect(lo, hi, true);
  draw->AddRectFilled(lo, hi, theme.surfaceOverlay, theme.radiusControl);
  draw->AddRect(lo, hi, theme.borderStrong, theme.radiusControl);
  if (hovered) {
    draw->AddRectFilled(lo, ImVec2(lo.x + 31, hi.y), theme.surfaceHover, theme.radiusControl);
  }
  const ImVec2 arrow[]{ImVec2(lo.x + 18, mid - 5), ImVec2(lo.x + 13, mid),
                       ImVec2(lo.x + 18, mid + 5)};
  draw->AddPolyline(arrow, 3, theme.textPrimary, 0, 1.5f);
  draw->AddLine(ImVec2(lo.x + 32, lo.y + 5), ImVec2(lo.x + 32, hi.y - 5), theme.borderStrong);
  const float start = lo.x + 42;
  float icon = start + 4;
  const float contextWidth = ImGui::CalcTextSize(trail.context.c_str()).x;
  if (contextWidth + ImGui::CalcTextSize(trail.subject.c_str()).x + 81 <= rect.width()) {
    draw->AddText(ImVec2(start, textY), theme.textMuted, trail.context.c_str());
    const float next = start + contextWidth + 8;
    const ImVec2 separator[]{ImVec2(next, mid - 3), ImVec2(next + 3, mid), ImVec2(next, mid + 3)};
    draw->AddPolyline(separator, 3, theme.textMuted, 0, 1.0f);
    icon = next + 14;
  }
  const ImVec2 diamond[]{ImVec2(icon, mid - 4), ImVec2(icon + 4, mid), ImVec2(icon, mid + 4),
                         ImVec2(icon - 4, mid)};
  draw->AddConvexPolyFilled(diamond, 4, theme.isolationOutline);
  draw->AddText(ImVec2(icon + 10, textY), theme.textPrimary, trail.subject.c_str());
  draw->PopClipRect();
}

}  // namespace

const IsolationTrail& EditorShell::isolationTrail() {
  const auto& scope = app_.editingScope();
  const auto& instance = app_.focusedUse();
  if (trailScope_ != scope || trailInstance_ != instance) {
    trailScope_ = scope;
    trailInstance_ = instance;
    cachedTrail_ = {};
  }
  if (!scope) {
    return cachedTrail_;
  }
  const auto& doc = app_.document().document();
  if (const auto access = doc.tryReadAccess()) {
    const auto version = doc.sourceVersion();
    if (cachedTrail_.subject.empty() || trailSourceVersion_ != version) {
      cachedTrail_ = EditingScopeTrail(app_);
      trailSourceVersion_ = version;
    }
  }
  return cachedTrail_;
}

void EditorShell::renderEditingScopeBreadcrumb() {
  if (!app_.editingScope()) {
    return;
  }
  const auto& trail = isolationTrail();
  const auto& viewport = interactionController_.viewport();
  const ImVec2 origin = ToImVec(viewport.paneOrigin);
  const auto rect = EditingScopeBreadcrumbScreenRect(
      origin, toolPaletteScreenRect(origin, ToImVec(viewport.paneSize)), trail,
      viewport.paneSize.x);
  if (!rect) {
    return;
  }
  ImGui::SetCursorScreenPos(ToImVec(rect->topLeft));
  const bool back =
      ImGui::InvisibleButton("###exit_group_edit",
                             ImVec2(std::min(32.0f, static_cast<float>(rect->width())),
                                    static_cast<float>(rect->height())),
                             ImGuiButtonFlags_EnableNav);
  DrawIsolationTrail(*rect, trail, ImGui::IsItemHovered() || ImGui::IsItemFocused());
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Back one isolation level (Esc)");
  }
  if (back && app_.exitGroupEdit()) {
    window_.wakeEventLoop();
  }
}

bool EditorShell::renderCanvasZoomMenu(const Box2d& controlRect) {
  // Open upward from the control, which sits in the canvas's bottom-left corner.
  ImGui::SetNextWindowPos(ImVec2(static_cast<float>(controlRect.topLeft.x),
                                 static_cast<float>(controlRect.topLeft.y) - 4.0f),
                          ImGuiCond_Always, ImVec2(0.0f, 1.0f));
  if (!ImGui::BeginPopup(kCanvasZoomMenuId)) {
    return false;
  }
  MenuBarActions actions;
  actions.zoomIn = ImGui::MenuItem("Zoom In", "Cmd+=");
  actions.zoomOut = ImGui::MenuItem("Zoom Out", "Cmd+-");
  ImGui::Separator();
  actions.zoomToFit = ImGui::MenuItem("Zoom to Fit", "Cmd+0");
  actions.actualSize = ImGui::MenuItem("Actual Size", "Cmd+1");
  ImGui::EndPopup();
  if (actions.zoomIn || actions.zoomOut || actions.zoomToFit || actions.actualSize) {
    applyZoomActions(actions);
    // The chosen item closes the menu on the next frame; an idle event-driven loop must run it.
    window_.wakeEventLoop();
  }
  return true;
}

void EditorShell::activateCanvasZoomControl() {
  if (options_.useLegacyCanvasZoomControls) {
    MenuBarActions actions;
    actions.actualSize = true;
    applyZoomActions(actions);
  } else {
    ImGui::OpenPopup(kCanvasZoomMenuId);
  }
}

void EditorShell::renderCanvasZoomControl() {
  const Box2d rect = canvasZoomControlScreenRect();
  const ImVec2 min(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y));
  const ImVec2 max(static_cast<float>(rect.bottomRight.x), static_cast<float>(rect.bottomRight.y));
  ImGui::SetCursorScreenPos(min);
  ImGui::InvisibleButton("##canvas_zoom_control", max - min);
  const bool hovered = ImGui::IsItemHovered();
  if (ImGui::IsItemClicked() && !ImGui::IsPopupOpen(kCanvasZoomMenuId)) {
    activateCanvasZoomControl();
  }
  const bool menuOpen = renderCanvasZoomMenu(rect);
  if (hovered && !menuOpen) {
    ImGui::SetTooltip(options_.useLegacyCanvasZoomControls ? "Reset to actual size"
                                                           : "Zoom options");
  }

  const EditorTheme& theme = EditorTheme::Active();
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  const bool highlighted = hovered || menuOpen;
  drawList->AddRectFilled(min, max,
                          WithAlpha(highlighted ? theme.surfaceHover : theme.surfaceOverlay, 238),
                          theme.radiusControl);
  drawList->AddRect(min, max, highlighted ? theme.accentDefault : theme.borderStrong,
                    theme.radiusControl, 0, 1.0f);
  char label[16];
  std::snprintf(label, sizeof(label), "%.0f%%", interactionController_.viewport().zoom * 100.0);
  const ImVec2 textSize = ImGui::CalcTextSize(label);
  drawList->AddText(ImVec2(min.x + (max.x - min.x - textSize.x) * 0.5f,
                           min.y + (max.y - min.y - textSize.y) * 0.5f),
                    theme.textPrimary, label);
  renderCanvasTimelineControl();
}

namespace {

/// Width of the canvas notice shown when a document could not be loaded, in logical pixels.
constexpr float kLoadFailureNoticeWidth = 360.0f;
/// Smallest canvas width the notice is drawn in, in logical pixels.
constexpr float kLoadFailureNoticeMinWidth = 200.0f;
/// Smallest canvas height the notice is drawn in, in logical pixels.
constexpr double kLoadFailureNoticeMinHeight = 160.0;

/// First error among \p diagnostics, or null when there is none.
const SourceDiagnostic* FirstSourceError(std::span<const SourceDiagnostic> diagnostics) {
  const auto it =
      std::ranges::find(diagnostics, DiagnosticSeverity::Error, &SourceDiagnostic::severity);
  return it == diagnostics.end() ? nullptr : &*it;
}

}  // namespace

void EditorShell::renderDocumentLoadFailureNotice() {
  loadFailureRevealButtonRect_.reset();
  const std::optional<ParseDiagnostic>& parseError = app_.document().lastParseError();
  if (showSamplePicker_ || app_.hasDocument() || !parseError.has_value()) {
    return;
  }
  const ViewportState& viewport = interactionController_.viewport();
  const EditorTheme& theme = EditorTheme::Active();
  const float width =
      std::min(kLoadFailureNoticeWidth, static_cast<float>(viewport.paneSize.x) - theme.space8);
  if (width < kLoadFailureNoticeMinWidth || viewport.paneSize.y < kLoadFailureNoticeMinHeight) {
    return;
  }
  const SourceDiagnostic* sourceError = FirstSourceError(textEditor_.sourceDiagnostics());
  const internal::DocumentLoadFailureNotice notice = internal::DocumentLoadFailureNoticeFor(
      std::string_view(parseError->reason),
      sourceError != nullptr ? std::optional(sourceError->line) : std::nullopt);

  const Vector2d paneCenter = viewport.paneCenter();
  ImGui::SetNextWindowPos(
      ImVec2(static_cast<float>(paneCenter.x), static_cast<float>(paneCenter.y)), ImGuiCond_Always,
      ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSizeConstraints(
      ImVec2(width, 0.0f), ImVec2(width, static_cast<float>(viewport.paneSize.y) - theme.space8));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(theme.space6, theme.space6));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, theme.radiusContainer);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(theme.space2, theme.space2));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(theme.surfaceOverlay));
  ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(theme.borderStrong));
  constexpr ImGuiWindowFlags kNoticeFlags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
      ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoFocusOnAppearing |
      ImGuiWindowFlags_AlwaysAutoResize;
  if (ImGui::Begin("###canvas_load_failure", nullptr, kNoticeFlags)) {
    renderDocumentLoadFailureNoticeContents(notice);
  }
  ImGui::End();
  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar(4);
}

void EditorShell::renderDocumentLoadFailureNoticeContents(
    const internal::DocumentLoadFailureNotice& notice) {
  const EditorTheme& theme = EditorTheme::Active();
  ImGui::PushTextWrapPos(0.0f);
  // An amber rule marks the notice as a warning without an icon font dependency.
  const ImVec2 ruleStart = ImGui::GetCursorScreenPos();
  ImGui::GetWindowDrawList()->AddRectFilled(
      ruleStart, ImVec2(ruleStart.x + 32.0f, ruleStart.y + 3.0f), theme.warning, 1.5f);
  ImGui::Dummy(ImVec2(0.0f, 3.0f + theme.space1));
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme.textPrimary));
  if (uiFontBold_ != nullptr) {
    ImGui::PushFont(uiFontBold_);
  }
  ImGui::TextUnformatted(notice.title.c_str());
  if (uiFontBold_ != nullptr) {
    ImGui::PopFont();
  }
  ImGui::PopStyleColor();
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme.textMuted));
  ImGui::TextUnformatted(notice.detail.c_str());
  ImGui::PopStyleColor();
  ImGui::PopTextWrapPos();
  // The compact touch layout has no source pane to show.
  if (adaptiveUiLayout_.compactTouch()) {
    return;
  }
  ImGui::Dummy(ImVec2(0.0f, theme.space1));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme.radiusControl);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(theme.space3, theme.space2));
  ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(theme.accentDefault));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(theme.accentHover));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(theme.accentActive));
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme.accentInk));
  if (ImGui::Button("Show in Source")) {
    revealLoadFailureInSource();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Open the source pane at the problem");
  }
  loadFailureRevealButtonRect_ =
      Box2d(Vector2d(ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y),
            Vector2d(ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y));
  ImGui::PopStyleColor(4);
  ImGui::PopStyleVar(2);
}

void EditorShell::revealLoadFailureInSource() {
  if (const SourceDiagnostic* error = FirstSourceError(textEditor_.sourceDiagnostics())) {
    revealSourceRange(error->range);
  } else {
    setSourcePaneVisible(true);
  }
}

void EditorShell::renderTextToolHint() {
  if (activeTool_ != ToolId::Text) {
    return;
  }
  const std::string_view label = internal::TextToolHintLabel(
      textTool_.isEditing(), textTool_.isDraggingBox(), adaptiveUiLayout_.compactTouch());
  if (label.empty()) {
    return;
  }

  // Bottom-center of the render pane, above the canvas scrollbar rail.
  const ViewportState& viewport = interactionController_.viewport();
  const ImVec2 textSize = ImGui::GetFont()->CalcTextSizeA(
      ImGui::GetFontSize(), FLT_MAX, 0.0f, label.data(), label.data() + label.size());
  const float width = textSize.x + 2.0f * kReferenceChipPaddingX;
  const float height = textSize.y + 2.0f * kReferenceChipPaddingY;
  const float paneCenterX = static_cast<float>(viewport.paneOrigin.x + viewport.paneSize.x * 0.5);
  const float x = paneCenterX - width * 0.5f;
  const float y =
      static_cast<float>(viewport.paneOrigin.y + viewport.paneSize.y) - height -
      (adaptiveUiLayout_.showCanvasScrollbars ? static_cast<float>(kCanvasScrollbarRailPx) : 0.0f) -
      10.0f;
  if (width > static_cast<float>(viewport.paneSize.x) || y < viewport.paneOrigin.y) {
    return;  // Pane too small for the hint.
  }

  ImDrawList* drawList = ImGui::GetWindowDrawList();
  drawList->AddRectFilled(ImVec2(x, y), ImVec2(x + width, y + height),
                          WithAlpha(EditorTheme::Active().surfaceOverlay, 235),
                          kReferenceChipRadius);
  drawList->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                    ImVec2(x + kReferenceChipPaddingX, y + kReferenceChipPaddingY),
                    WithAlpha(EditorTheme::Active().textPrimary, 220), label.data(),
                    label.data() + label.size());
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
  // Canvas scrollbars are custom ImDrawList chrome (not ImGui scrollbars), so
  // they read the theme's surface ramp directly, keeping the prior translucency
  // so canvas content shows faintly through the rail.
  const EditorTheme& theme = EditorTheme::Active();
  const float kThumbRounding = theme.radiusControl;
  const ImU32 kRailColor = WithAlpha(theme.surfaceSunken, 150);
  const ImU32 kThumbColor = WithAlpha(theme.surfaceHover, 200);
  const ImU32 kThumbActiveColor = WithAlpha(theme.surfaceActive, 230);
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  const Vector2d paneOrigin = viewport.paneOrigin;
  const Vector2d paneSize = viewport.paneSize;

  // Scrollbars represent the DOCUMENT extent relative to the viewport and
  // pan the canvas when dragged - they never window-scroll the pane (which
  // would move the overlay chrome instead of the document).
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

namespace {

/// Opt-in, bounded numeric trace: epoch milliseconds, phase, event, target, sample time, changed.
/// Capture phase carries target presence only; dispatch phase resolves its id under write access.
/// Phase three records later timeline samples only after a click changes animation state.
void TracePreviewAdvance([[maybe_unused]] int outcome, [[maybe_unused]] bool eventFrame = false) {
#ifdef __EMSCRIPTEN__
  // clang-format off
  EM_ASM({
    const counts = globalThis['__donnerPreviewAdvanceCounts'];
    if (Array.isArray(counts) && counts.length === 9) ++counts[$0 + Number($1)];
  }, outcome, eventFrame);
  // clang-format on
#endif
}

void TracePreviewPointer([[maybe_unused]] int phase, [[maybe_unused]] int event,
                         [[maybe_unused]] uint32_t targetId, [[maybe_unused]] double sampleTime,
                         [[maybe_unused]] bool changed = false) {
#ifdef __EMSCRIPTEN__
  // clang-format off
  EM_ASM({
    const trace = globalThis['__donnerPreviewPointerTrace'];
    if (Array.isArray(trace) && trace.length < 128) {
      if ($0 === 2 && $1 === 0 && $4) trace['clickArmed'] = true;
      if ($0 !== 3 || trace['clickArmed']) {
        trace.push([Date.now(), $0, $1, $2, $3, Boolean($4)]);
      }
    }
  }, phase, event, targetId, sampleTime, changed);
  // clang-format on
#endif
}

/// Test-only opt-in. The browser pulse probes set `__donnerFramePacedPreviewClock` in the worker
/// that runs this shell, so each admitted sample advances preview time one 60 Hz tick instead of
/// following the wall clock, and a slow host frame cannot carry the timeline past the window they
/// observe. Input still dispatches at the wall-clock time. Like the other preview trace hooks it
/// is a worker global that no product code sets; native builds never take this path.
bool FramePacedPreviewClockRequested() {
#ifdef __EMSCRIPTEN__
  // clang-format off
  return EM_ASM_INT({ return globalThis['__donnerFramePacedPreviewClock'] === true ? 1 : 0; }) != 0;
  // clang-format on
#else
  return false;
#endif
}

}  // namespace

void EditorShell::rebasePreviewClock(double nowSeconds, double seconds) {
  // Half a tick of margin keeps the wall clock on `seconds` once frame pacing ends.
  animationPreviewStartSeconds_ = nowSeconds - seconds - 0.5 / 60.0;
}

void EditorShell::resetPreviewPointer() {
  pendingPreviewWebUrl_.reset();
  previewPointerInput_ = {};
  previewPointerEdges_.clear();
  previewHoveredElement_.reset();
  previewHoveredPath_.clear();
  previewHoveredInstancePath_.clear();
  previewPressedElement_.reset();
  previewPressedInstancePath_.clear();
  previewPreviousPointerPosition_.reset();
  previewPressedDoubleClick_ = false;
  previewPointerOverflow_ = false;
}

void EditorShell::capturePreviewPointer(bool canvasHovered, bool spaceHeld, bool overScrollbar) {
  if (!animationPreview_) {
    return;
  }
  const bool eligible = canvasHovered && !spaceHeld && !overScrollbar &&
                        !interactionController_.panning() && !ImGui::GetIO().AppFocusLost;
  const ImVec2 position = ImGui::GetMousePos();
  previewPointerInput_ = {
      .point = eligible ? std::make_optional(Vector2d(position.x, position.y)) : std::nullopt,
      .pressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left),
      .released = ImGui::IsMouseReleased(ImGuiMouseButton_Left),
      .doubleClick = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left),
  };
  const auto frame = renderCoordinator_.framePresentation();
  if (frame && previewPointerInput_.point) {
    if (auto hit = frame->pointerEventTargetAt(*previewPointerInput_.point)) {
      previewPointerInput_.target = std::move(hit->element);
      previewPointerInput_.instancePath = std::move(hit->instancePath);
    }
    previewPointerInput_.documentGeneration = frame->identity().documentGeneration;
  } else {
    previewPointerInput_.documentGeneration = app_.document().documentGeneration();
  }
  if (ImGui::GetIO().AppFocusLost) {
    previewPointerEdges_.clear();
    previewPointerOverflow_ = true;
  }
  queuePreviewPointerEdge();
}

void EditorShell::queuePreviewPointerEdge() {
  if ((!previewPointerInput_.pressed && !previewPointerInput_.released) ||
      previewPointerOverflow_) {
    return;
  }
  constexpr std::size_t kMaximumQueuedPointerEdges = 32;
  if (previewPointerEdges_.size() == kMaximumQueuedPointerEdges) {
    previewPointerEdges_.clear();
    previewPointerOverflow_ = true;
    return;
  }
  previewPointerEdges_.push_back(previewPointerInput_);
  TracePreviewPointer(
      1, (previewPointerInput_.pressed ? 1 : 0) | (previewPointerInput_.released ? 2 : 0),
      previewPointerInput_.target.has_value() ? 1u : 0u, animationPreviewLastTime_);
}

namespace {

std::vector<svg::SVGElement> PreviewElementAncestry(std::optional<svg::SVGElement> element) {
  std::vector<svg::SVGElement> path;
  while (element && path.size() < 128) {
    path.push_back(*element);
    element = element->parentElement();
  }
  if (element) {
    path.clear();
  }
  return path;
}

}  // namespace

void EditorShell::collectPreviewHoverEvents(const std::optional<svg::SVGElement>& target,
                                            std::vector<PreviewMouseDispatch>& events,
                                            const std::vector<svg::SVGElement>& instancePath) {
  if (target == previewHoveredElement_ && instancePath == previewHoveredInstancePath_) {
    return;
  }
  auto previous = previewHoveredPath_;
  auto next = PreviewElementAncestry(target);
  next.insert(next.begin(), instancePath.begin(), instancePath.end());
  previewHoveredPath_ = next;
  while (!previous.empty() && !next.empty() && previous.back() == next.back()) {
    previous.pop_back();
    next.pop_back();
  }
  if (previewHoveredElement_) {
    events.push_back(
        {svg::EventType::MouseOut, *previewHoveredElement_, previewHoveredInstancePath_});
  }
  for (const auto& element : previous) {
    events.push_back({svg::EventType::MouseLeave, element});
  }
  if (target) {
    events.push_back({svg::EventType::MouseOver, *target, instancePath});
  }
  for (auto it = next.rbegin(); it != next.rend(); ++it) {
    events.push_back({svg::EventType::MouseEnter, *it});
  }
  previewHoveredElement_ = target;
  previewHoveredInstancePath_ = instancePath;
}

void EditorShell::collectPreviewButtonEvents(const PreviewPointerInput& input,
                                             const std::optional<svg::SVGElement>& target,
                                             std::vector<PreviewMouseDispatch>& events) {
  if (input.pressed) {
    previewPressedElement_ = target;
    previewPressedInstancePath_ = input.instancePath;
    previewPressedDoubleClick_ = input.doubleClick;
    if (target) {
      events.push_back({svg::EventType::MouseDown, *target, input.instancePath});
    }
  }
  if (!input.released) {
    return;
  }
  const auto releasedTarget = target ? target : previewPressedElement_;
  if (releasedTarget) {
    events.push_back({svg::EventType::MouseUp, *releasedTarget,
                      target ? input.instancePath : previewPressedInstancePath_});
  }
  if (target && target == previewPressedElement_ &&
      input.instancePath == previewPressedInstancePath_) {
    events.push_back({svg::EventType::Click, *target, input.instancePath});
    if (previewPressedDoubleClick_) {
      events.push_back({svg::EventType::DblClick, *target, input.instancePath});
    }
  }
  previewPressedElement_.reset();
  previewPressedInstancePath_.clear();
  previewPressedDoubleClick_ = false;
}

void EditorShell::collectPreviewPointerEvents(const PreviewPointerInput& input,
                                              std::vector<PreviewMouseDispatch>& events) {
  if (input.documentGeneration != app_.document().documentGeneration()) {
    return;
  }
  const auto& target = input.target;
  collectPreviewHoverEvents(target, events, input.instancePath);
  if (target && input.point != previewPreviousPointerPosition_) {
    events.push_back({svg::EventType::MouseMove, *target, input.instancePath});
  }
  previewPreviousPointerPosition_ = input.point;
  collectPreviewButtonEvents(input, target, events);
}

void EditorShell::collectPreviewCancellationEvents(std::vector<PreviewMouseDispatch>& events) {
  if (previewPointerOverflow_) {
    if (previewPressedElement_) {
      events.push_back(
          {svg::EventType::MouseUp, *previewPressedElement_, previewPressedInstancePath_});
    }
    previewPressedElement_.reset();
    previewPressedInstancePath_.clear();
    previewPointerOverflow_ = false;
  }
}

std::optional<std::vector<EditorShell::PreviewMouseDispatch>>
EditorShell::collectQueuedPreviewPointerEvents() {
  std::vector<PreviewMouseDispatch> events;
  collectPreviewCancellationEvents(events);
  for (const auto& input : previewPointerEdges_) {
    collectPreviewPointerEvents(input, events);
    if (events.size() > 256) {
      resetPreviewPointer();
      return std::nullopt;
    }
  }
  PreviewPointerInput hoverOnly = previewPointerInput_;
  hoverOnly.pressed = hoverOnly.released = hoverOnly.doubleClick = false;
  collectPreviewPointerEvents(hoverOnly, events);
  if (events.size() > 256) {
    resetPreviewPointer();
    return std::nullopt;
  }
  return events;
}

bool EditorShell::canApplyPreviewPointerInput() const {
  return animationPreview_ && !animationResetPending_ && animationFramePresented() &&
         !renderCoordinator_.renderWorker().isBusy() &&
         animationPreviewDocumentGeneration_ == app_.document().documentGeneration();
}

bool EditorShell::hasPreviewPointerChanges() const {
  return !previewPointerEdges_.empty() || previewPointerOverflow_ ||
         previewPointerInput_.target != previewHoveredElement_ ||
         previewPointerInput_.instancePath != previewHoveredInstancePath_ ||
         previewPointerInput_.point != previewPreviousPointerPosition_;
}

void EditorShell::applyPreviewPointerInput(double nowSeconds) {
  if (!canApplyPreviewPointerInput() || !hasPreviewPointerChanges()) {
    return;
  }
  const auto seconds = animationPreviewTimeAt(nowSeconds);
  if (!seconds) {
    return;
  }
  const auto access = app_.document().document().tryWriteAccess();
  if (!access) {
    return;
  }
  // Retain interaction state and queued edges until the dispatch clock is admitted.
  auto previousState = std::make_tuple(previewHoveredElement_, previewHoveredPath_,
                                       previewHoveredInstancePath_, previewPressedElement_,
                                       previewPressedInstancePath_, previewPreviousPointerPosition_,
                                       previewPressedDoubleClick_, previewPointerOverflow_);
  const auto events = collectQueuedPreviewPointerEvents();
  if (!events) {
    return;
  }
  if (!events->empty() && !applyAnimationPreviewTime(*seconds)) {
    std::tie(previewHoveredElement_, previewHoveredPath_, previewHoveredInstancePath_,
             previewPressedElement_, previewPressedInstancePath_, previewPreviousPointerPosition_,
             previewPressedDoubleClick_, previewPointerOverflow_) = std::move(previousState);
    return;
  }
  previewPointerEdges_.clear();
  // Targets came from the displayed frame. Updating time must not re-hit-test their positions.
  for (const auto& event : *events) {
    dispatchPreviewMouseEvent(event);
  }
}

void EditorShell::dispatchPreviewMouseEvent(const PreviewMouseDispatch& event) {
  const bool changed =
      app_.document().dispatchMouseEvent(event.type, event.target, event.instancePath);
  requestRenderAtEndOfFrame_ |= changed;
  TracePreviewPointer(2, static_cast<int>(event.type), entt::to_integral(event.target.entity()),
                      app_.document().document().currentTime(), changed);
  if (event.type != svg::EventType::Click) {
    return;
  }
  if (const auto target = event.target.tryCast<svg::SVGGraphicsElement>()) {
    if (const auto link = svg::DonnerController::LinkForTarget(*target, event.instancePath)) {
      followPreviewLink(link->href);
    }
  }
}

void EditorShell::followPreviewLink(const RcString& href) {
  if (IsPreviewWebUrl(href)) {
    pendingPreviewWebUrl_ = href;
    return;
  }
  const auto target = app_.document().document().resolveFragment(href);
  if (!target) {
    return;
  }
  const auto bounds = SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(&*target, 1));
  if (!bounds.empty()) {
    auto& viewport = interactionController_.viewport();
    const Vector2d center = (bounds.front().topLeft + bounds.front().bottomRight) * 0.5;
    viewport.panBy(viewport.paneOrigin + viewport.paneSize * 0.5 -
                   viewport.documentToScreen(center));
    requestRenderAtEndOfFrame_ = true;
  }
}

void EditorShell::stopSessionRecordingForPreview(bool enabled) {
  if (enabled) {
    stopSessionRecording(std::chrono::steady_clock::now());
  }
}

void EditorShell::setAnimationPreview(bool enabled) {
  if (enabled == animationPreview_) {
    return;
  }
  if (enabled && (!app_.hasDocument() || showSamplePicker_ || selectTool_.isDragging() ||
                  penTool_.isDrafting() || interactionController_.pendingClick().has_value())) {
    return;
  }
  commitTextToolIfNeeded();
  cancelEyedropper(true);
  resetPreviewPointer();
  stopSessionRecordingForPreview(enabled);
  previewPaused_ = false;
  previewDragging_ = false;
  pendingPreviewSeek_.reset();
  previewRange_.reset();
  previewSchedule_ = {};
  animationPreview_ = enabled;
  motionRecording_ = false;
  motionSeek_.reset();
  if (!enabled && motionTimelineOpen_) {
    seekMotionFrame(motionFrame_);
  }
  if (enabled) {
    suspendAuxiliaryPreviewGeneration();
  }
  renderCoordinator_.setPointerTargetCaptureEnabled(enabled);
  animationResetPending_ = true;
  animationPreviewStartSeconds_ = AnimationPreviewClockSeconds();
  animationPreviewLastTime_ = -1.0;
  animationPreviewDocumentGeneration_ = app_.document().documentGeneration();
  window_.wakeEventLoop();
}

void EditorShell::restartPreviewClock(double nowSeconds) {
  if (!app_.document().restartAnimations()) {
    TracePreviewAdvance(8);
    return;
  }
  TracePreviewAdvance(1);
  animationResetPending_ = false;
  animationPreviewStartSeconds_ = nowSeconds;
  animationPreviewLastTime_ = 0.0;
  requestRenderAtEndOfFrame_ = true;
}

bool EditorShell::holdPreviewTransport(double nowSeconds) {
  if (!previewRange_) {
    previewRange_ = app_.document().previewRange();
  }
  return servicePreviewSeek(nowSeconds) || previewPaused_ || previewDragging_;
}

bool EditorShell::holdMotionPlayhead(double nowSeconds) {
  if (!editingMotionTimeline()) {
    return false;
  }
  if (motionSeek_) {
    if (applyAnimationPreviewTime(*motionSeek_)) {
      rebasePreviewClock(nowSeconds, *motionSeek_);
      motionSeek_.reset();
    }
    return true;
  }
  return motionPaused_;
}

bool EditorShell::resetAnimationClockIfStale() {
  if (!app_.hasDocument() ||
      app_.document().documentGeneration() != animationPreviewDocumentGeneration_) {
    animationPreview_ = false;
    resetMotionDocument();
    animationResetPending_ = false;
    renderCoordinator_.setPointerTargetCaptureEnabled(false);
    resetPreviewPointer();
    return true;
  }
  if (showSamplePicker_) {
    closeMotionTimeline();
    setAnimationPreview(false);
  }
  return !animationClockActive() && !animationResetPending_;
}

void EditorShell::advanceAnimationPreview(double nowSeconds, EditorFrameKind frameKind) {
  if (resetAnimationClockIfStale() || renderCoordinator_.renderWorker().isBusy()) {
    TracePreviewAdvance(0);
    return;
  }
  if (animationResetPending_) {
    restartPreviewClock(nowSeconds);
    return;
  }
  if ((animationPreview_ && holdPreviewTransport(nowSeconds)) || holdMotionPlayhead(nowSeconds)) {
    return;
  }
  if (frameKind == EditorFrameKind::Event || !animationFramePresented()) {
    TracePreviewAdvance(2, frameKind == EditorFrameKind::Event);
    return;
  }
  tickAnimationPreview(nowSeconds);
}

namespace {

float RoundUpWakeSeconds(double delta) {
  float wake = static_cast<float>(std::max(0.0, delta));
  if (static_cast<double>(wake) < delta) {
    wake = std::nextafter(wake, std::numeric_limits<float>::infinity());
  }
  return wake;
}

std::optional<float> UnpresentedAnimationWakeSeconds(bool viewportInitialized,
                                                     bool retryBackoffActive,
                                                     bool hasQueuedRender) {
  if (!viewportInitialized || retryBackoffActive) {
    return std::nullopt;
  }
  if (hasQueuedRender) {
    return 0.0f;
  }
#ifdef __EMSCRIPTEN__
  return 0.0f;
#else
  return 1.0f / 60.0f;
#endif
}

float ContinuousAnimationWakeSeconds(double previewStartSeconds, double currentTime) {
#ifdef __EMSCRIPTEN__
  (void)previewStartSeconds;
  (void)currentTime;
  // Browser scheduled callbacks already follow rAF; a second deadline can discard ready ticks.
  return 0.0f;
#else
  const double elapsed = std::max(0.0, AnimationPreviewClockSeconds() - previewStartSeconds);
  const double base = std::max(elapsed, currentTime);
  const double delta = (std::floor(base * 60.0) + 1.0) / 60.0 - elapsed;
  return RoundUpWakeSeconds(delta);
#endif
}

}  // namespace

std::optional<float> EditorShell::discreteAnimationWakeSeconds(double nextBoundary) const {
  const double now = AnimationPreviewClockSeconds();
  if (!std::isfinite(now) || !std::isfinite(animationPreviewStartSeconds_) ||
      !std::isfinite(nextBoundary)) {
    return std::nullopt;
  }
  const double elapsed = std::max(0.0, now - animationPreviewStartSeconds_);
  if (elapsed >= nextBoundary) {
    return 0.0f;
  }
  constexpr double kMaxIdleWakeSeconds = 3600.0;
  const double delta = nextBoundary - elapsed;
  if (delta >= kMaxIdleWakeSeconds) {
    return static_cast<float>(kMaxIdleWakeSeconds);
  }
  return RoundUpWakeSeconds(delta);
}

AsyncSVGDocument::AnimationFrameSchedule EditorShell::previewFrameSchedule() {
  const auto version = app_.document().currentFrameVersion();
  if (!previewSchedule_.available || previewScheduleVersion_ != version) {
    previewSchedule_ = app_.document().nextAnimationFrameSchedule();
    previewScheduleVersion_ = version;
  }
  return previewSchedule_;
}

std::optional<float> EditorShell::nextActiveAnimationWakeSeconds() {
  if (!animationFramePresented()) {
    return UnpresentedAnimationWakeSeconds(
        viewportInitialized_, renderCoordinator_.nextNothingToPresentRetryWakeSeconds().has_value(),
        requestRenderAtEndOfFrame_ || app_.document().hasPendingMutations());
  }
  if (animationPreview_ && (previewPaused_ || previewDragging_)) {
    return std::nullopt;
  }
  return nextPlayingWakeSeconds();
}

std::optional<float> EditorShell::nextAnimationPreviewWakeSeconds() {
  if (!app_.hasDocument() || (!animationClockActive() && !animationResetPending_) ||
      renderCoordinator_.renderWorker().isBusyWithIdleWake()) {
    return std::nullopt;
  }
  if (animationResetPending_ || motionSeek_ || pendingPreviewSeek_) {
    return 0.0f;
  }
  if (editingMotionTimeline() && motionPaused_) {
    return std::nullopt;
  }
  return nextActiveAnimationWakeSeconds();
}

std::optional<float> EditorShell::nextPlayingWakeSeconds() {
  const auto schedule = previewFrameSchedule();
  if (!schedule.available) {
#ifdef __EMSCRIPTEN__
    return 0.0f;
#else
    return 1.0f / 60.0f;
#endif
  }
  if (!schedule.nextFrameTime.has_value()) {
    if (!motionLoopPlaying()) {
      return std::nullopt;
    }
    return animationPreviewLastTime_ >= 2.0 ? std::optional(0.0f)
                                            : discreteAnimationWakeSeconds(2.0);
  }
  if (*schedule.nextFrameTime > schedule.currentTime) {
    auto wake = discreteAnimationWakeSeconds(*schedule.nextFrameTime);
    // Update the transport clock during a held frame without sampling or repainting the SVG.
    if (wake && previewRange_ && previewRange_->duration > 0 &&
        AnimationPreviewClockSeconds() >= animationPreviewStartSeconds_) {
      return std::min(*wake, 0.1f);
    }
    return wake;
  }
  return ContinuousAnimationWakeSeconds(animationPreviewStartSeconds_, schedule.currentTime);
}

void EditorShell::tickAnimationPreview(double nowSeconds) {
  const double elapsed = nowSeconds - animationPreviewStartSeconds_;
  const bool loopBoundaryReached =
      animationPreviewLastTime_ >= 2.0 || (std::isfinite(elapsed) && elapsed >= 2.0);
  if (motionLoopPlaying() && loopBoundaryReached) {
    rebasePreviewClock(nowSeconds, 0.0);
    applyAnimationPreviewTime(0.0);
    motionFrame_ = 0;
    return;
  }
  const auto schedule = previewFrameSchedule();
  if (!schedule.available || !schedule.nextFrameTime.has_value()) {
    TracePreviewAdvance(schedule.available ? 4 : 7);
    return;
  }
  if (FramePacedPreviewClockRequested()) {
    const double lastTick = std::round(std::max(0.0, animationPreviewLastTime_) * 60.0);
    double seconds = (lastTick + 1.0) / 60.0;
    if (motionLoopPlaying() && seconds >= 2.0) {
      seconds = 0.0;
      motionFrame_ = 0;
    }
    rebasePreviewClock(nowSeconds, seconds);
    applyAnimationPreviewTime(seconds);
    return;
  }
  tickScheduledAnimationPreview(nowSeconds, schedule);
}

void EditorShell::tickScheduledAnimationPreview(
    double nowSeconds, const AsyncSVGDocument::AnimationFrameSchedule& schedule) {
  if (!std::isfinite(nowSeconds) || !std::isfinite(animationPreviewStartSeconds_)) {
    TracePreviewAdvance(5);
    return;
  }
  const double elapsed = std::max(0.0, nowSeconds - animationPreviewStartSeconds_);
  if (!std::isfinite(elapsed)) {
    TracePreviewAdvance(5);
    return;
  }
  if (*schedule.nextFrameTime > schedule.currentTime) {
    if (elapsed < *schedule.nextFrameTime) {
      TracePreviewAdvance(4);
      return;
    }
    applyAnimationPreviewTime(elapsed);
    return;
  }
  const auto seconds = animationPreviewTimeAt(nowSeconds);
  if (!seconds || *seconds == animationPreviewLastTime_) {
    TracePreviewAdvance(seconds ? 4 : 5);
    return;
  }
  applyAnimationPreviewTime(*seconds);
}

std::optional<double> EditorShell::animationPreviewTimeAt(double nowSeconds) const {
  if (!std::isfinite(nowSeconds) || !std::isfinite(animationPreviewStartSeconds_)) {
    return std::nullopt;
  }
  if (previewPaused_ || previewDragging_) {
    return std::max(0.0, animationPreviewLastTime_);
  }
  const double ticks = std::max(0.0, nowSeconds - animationPreviewStartSeconds_) * 60.0;
  if (!std::isfinite(ticks)) {
    return std::nullopt;
  }
  const double quantized = std::floor(ticks) / 60.0;
  return animationPreviewLastTime_ > quantized ? std::optional(animationPreviewLastTime_)
                                               : std::optional(quantized);
}

bool EditorShell::applyAnimationPreviewTime(double seconds) {
  if (app_.document().setAnimationTime(seconds)) {
    requestRenderAtEndOfFrame_ = true;
  } else {
    const auto access = app_.document().document().tryReadAccess();
    if (!access.has_value() || app_.document().document().currentTime() != seconds) {
      TracePreviewAdvance(7);
      return false;
    }
  }
  TracePreviewAdvance(6);
  animationPreviewLastTime_ = seconds;
  animationResetPending_ = false;
  TracePreviewPointer(3, 0, 0, seconds);
  return true;
}

bool EditorShell::animationFramePresented() const {
  const auto frame = renderCoordinator_.framePresentation();
  return frame != nullptr && !app_.document().hasPendingMutations() &&
         frame->identity().documentGeneration == app_.document().documentGeneration() &&
         frame->identity().version == app_.document().currentFrameVersion();
}

Box2d EditorShell::animationPreviewControlScreenRect() const {
  return animationPreviewControlRect_;
}

bool EditorShell::servicePreviewSeek(double now) {
  if (!pendingPreviewSeek_) {
    return false;
  }
  const double seconds = *pendingPreviewSeek_;
  if (applyAnimationPreviewTime(seconds)) {
    animationPreviewStartSeconds_ = now - seconds;
    pendingPreviewSeek_.reset();
  }
  return true;
}

void EditorShell::togglePreviewPlayback(double now) {
  if (!previewPaused_) {
    pendingPreviewSeek_ = std::max(0.0, now - animationPreviewStartSeconds_);
    if (previewRange_ && previewRange_->duration > 0 && !previewRange_->loops) {
      pendingPreviewSeek_ = std::min(*pendingPreviewSeek_, previewRange_->duration);
    }
  }
  if (previewPaused_ && previewRange_ && !previewRange_->loops && previewRange_->duration > 0 &&
      animationPreviewLastTime_ >= previewRange_->duration) {
    pendingPreviewSeek_ = 0;
  }
  previewPaused_ = !previewPaused_;
  animationPreviewStartSeconds_ =
      now - pendingPreviewSeek_.value_or(std::max(0.0, animationPreviewLastTime_));
  window_.wakeEventLoop();
}

namespace {
std::string PreviewTimeLabel(double seconds) {
  return std::format("{:.0f}:{:02}.{}", std::floor(seconds / 60),
                     static_cast<int>(std::fmod(seconds, 60)),
                     static_cast<int>(std::fmod(seconds, 1) * 10));
}

bool PreviewTimeSlider(double& seconds, double limit, float width) {
  const EditorTheme& theme = EditorTheme::Active();
  const double zero = 0;
  ImGui::SetNextItemWidth(width);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.0f);
  const bool changed = ImGui::SliderScalar(
      "##preview_playhead", ImGuiDataType_Double, &seconds, &zero, &limit, "",
      ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat | ImGuiSliderFlags_NoInput);
  ImGui::PopStyleVar();
  const ImVec2 pos = ImGui::GetItemRectMin();
  const float mid = pos.y + ImGui::GetFrameHeight() * 0.5f;
  const float inset = 2 + ImGui::GetStyle().GrabMinSize * 0.5f;
  const float left = pos.x + inset, right = pos.x + width - inset;
  const float x = std::lerp(left, right, static_cast<float>(seconds / limit));
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddLine({left, mid}, {right, mid}, theme.borderStrong, 4);
  draw->AddLine({left, mid}, {x, mid}, theme.accentDefault, 4);
  draw->AddCircleFilled({x, mid}, ImGui::IsItemActive() ? 6.5f : 5.5f, theme.textPrimary);
  return changed;
}
}  // namespace

void EditorShell::renderPreviewTransport() {
  if (!animationPreview_ || contentOnlyCaptureThisFrame_ || showSamplePicker_) {
    return;
  }
  const auto& viewport = interactionController_.viewport();
  const float width = static_cast<float>(std::min(520.0, viewport.paneSize.x - 16));
  if (width < 120) {
    return;
  }
  const auto center =
      viewport.paneOrigin + Vector2d(viewport.paneSize.x * 0.5, viewport.paneSize.y);
  const auto& theme = EditorTheme::Active();
  ImGui::SetNextWindowPos(ImVec2(center.x, center.y - 12), ImGuiCond_Always, ImVec2(0.5f, 1));
  ImGui::SetNextWindowSize(ImVec2(width, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12, 7});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, WithAlpha(theme.surfaceRaised, 245));
  ImGui::Begin("##preview_transport", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoFocusOnAppearing);
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(2);
  const double now = AnimationPreviewClockSeconds();
  if (TransportButton("##preview_play", previewPaused_ ? TransportIcon::Play : TransportIcon::Pause,
                      previewPaused_ ? "Play" : "Pause")) {
    togglePreviewPlayback(now);
  }
  ImGui::SameLine();
  renderPreviewPlayhead(now, width >= 260);
  ImGui::End();
}

double EditorShell::displayedPreviewTime(double now) const {
  const bool held = previewPaused_ || previewDragging_ || !previewSchedule_.nextFrameTime;
  return pendingPreviewSeek_.value_or(
      std::max(0.0, held ? animationPreviewLastTime_ : now - animationPreviewStartSeconds_));
}

void EditorShell::renderPreviewPlayhead(double now, bool showTimes) {
  const auto [extent, loop] = previewRange_.value_or(AsyncSVGDocument::PreviewRange{});
  double time = displayedPreviewTime(now);
  if (loop) {
    time = std::fmod(time, extent);
  }
  const double limit = extent > 0 ? extent : std::max(10.0, std::ceil(time));
  time = std::min(time, limit);
  auto label = PreviewTimeLabel(time) + " / " + PreviewTimeLabel(limit);
  const float reserve =
      showTimes ? ImGui::CalcTextSize(label.c_str()).x + ImGui::GetStyle().ItemSpacing.x : 0;
  if (PreviewTimeSlider(time, limit, std::max(28.0f, ImGui::GetContentRegionAvail().x - reserve))) {
    pendingPreviewSeek_ = loop && time == limit ? std::nextafter(limit, 0.0) : time;
    resetPreviewPointer();
    window_.wakeEventLoop();
  }
  if (ImGui::IsItemDeactivated()) {
    animationPreviewStartSeconds_ = now - time;
  }
  previewDragging_ = ImGui::IsItemActive();
  if (showTimes) {
    ImGui::SameLine();
    ImGui::TextUnformatted(label.c_str());
  }
}

void EditorShell::renderAnimationModePanel() {
  if (contentOnlyCaptureThisFrame_ || showSamplePicker_ || !app_.hasDocument()) {
    animationPreviewControlRect_ = {};
    return;
  }
  const bool compact = adaptiveUiLayout_.compactTouch();
  if (compact) {
    const ViewportState& viewport = interactionController_.viewport();
    const Box2d palette = toolPaletteScreenRect(
        ImVec2(static_cast<float>(viewport.paneOrigin.x),
               static_cast<float>(viewport.paneOrigin.y)),
        ImVec2(static_cast<float>(viewport.paneSize.x), static_cast<float>(viewport.paneSize.y)));
    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(viewport.paneOrigin.x + viewport.paneSize.x) - 204.0f,
               static_cast<float>(palette.bottomRight.y) + 12.0f));
    ImGui::SetNextWindowSize(ImVec2(200.0f, 40.0f));
  } else {
    ImGui::SetNextWindowSize(ImVec2(200.0f, 40.0f), ImGuiCond_FirstUseEver);
  }
  const ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
      (previousFrameWasContentOnlyCapture_ ? ImGuiWindowFlags_NoFocusOnAppearing : 0) |
      (compact ? ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings : 0);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 4.0f));
  const bool visible =
      ImGui::Begin(compact ? "##animation_mode_panel" : kAnimationModeWindowName, nullptr, flags);
  ImGui::PopStyleVar();
  if (!visible) {
    animationPreviewControlRect_ = {};
    ImGui::End();
    return;
  }
  const ImVec2 cursor = ImGui::GetCursorScreenPos();
  const float availWidth = std::max(0.0f, ImGui::GetContentRegionAvail().x);
  const float width = std::min(184.0f, availWidth);
  if (width < 2.0f) {
    animationPreviewControlRect_ = {};
    ImGui::End();
    return;
  }
  const float x = cursor.x + (availWidth - width) * 0.5f;
  const float y = ImGui::GetWindowPos().y + (ImGui::GetWindowSize().y - 32.0f) * 0.5f;
  animationPreviewControlRect_ = Box2d::FromXYWH(x, y, width, 32.0f);
  renderAnimationPreviewControl();
  ImGui::End();
}

namespace {

ImU32 AnimationModeSegmentBackground(const EditorTheme& theme, bool selected, bool hovered,
                                     bool active) {
  if (selected) {
    return active ? theme.accentActive : hovered ? theme.accentHover : theme.accentDefault;
  }
  return active ? theme.surfaceCanvas : hovered ? theme.surfaceHover : theme.surfaceOverlay;
}

}  // namespace

void EditorShell::renderAnimationModeSegment(bool preview, const ImVec2& position, float width) {
  if (width <= 0.0f) {
    return;
  }
  const EditorTheme& theme = EditorTheme::Active();
  const char* label = preview ? "Preview" : "Edit";
  ImGui::SetCursorScreenPos(position);
  if (ImGui::InvisibleButton(label, ImVec2(width, 32.0f), ImGuiButtonFlags_EnableNav)) {
    setAnimationPreview(preview);
  }
  const bool selected = animationPreview_ == preview;
  const bool hovered = ImGui::IsItemHovered();
  const ImVec2 min = ImGui::GetItemRectMin();
  const ImVec2 max = ImGui::GetItemRectMax();
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  drawList->AddRectFilled(
      min, max, AnimationModeSegmentBackground(theme, selected, hovered, ImGui::IsItemActive()),
      theme.radiusControl, preview ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersLeft);
  const ImVec2 textSize = ImGui::CalcTextSize(label);
  drawList->AddText(
      ImVec2(min.x + (width - textSize.x) * 0.5f, min.y + (32.0f - textSize.y) * 0.5f),
      selected ? theme.accentInk : theme.textPrimary, label);
  ImGui::RenderNavCursor(ImRect(min, max), ImGui::GetItemID());
  if (hovered) {
    ImGui::SetTooltip(preview ? "Play SVG animations from the beginning" : "Stop and edit the SVG");
  }
}

void EditorShell::renderAnimationPreviewControl() {
  const Box2d rect = animationPreviewControlScreenRect();
  const EditorTheme& theme = EditorTheme::Active();
  const float segmentWidth = static_cast<float>(rect.width()) * 0.5f;
  if (segmentWidth <= 0.0f || rect.height() <= 0.0) {
    return;
  }
  ImGui::PushID("animation_mode");
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
  renderAnimationModeSegment(
      false, ImVec2(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y)),
      segmentWidth);
  renderAnimationModeSegment(
      true,
      ImVec2(static_cast<float>(rect.topLeft.x) + segmentWidth, static_cast<float>(rect.topLeft.y)),
      segmentWidth);
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  const float dividerX = static_cast<float>(rect.topLeft.x) + segmentWidth;
  drawList->AddLine(ImVec2(dividerX, static_cast<float>(rect.topLeft.y) + 6.0f),
                    ImVec2(dividerX, static_cast<float>(rect.bottomRight.y) - 6.0f),
                    theme.borderStrong);
  drawList->AddRect(
      ImVec2(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y)),
      ImVec2(static_cast<float>(rect.bottomRight.x), static_cast<float>(rect.bottomRight.y)),
      theme.borderStrong, theme.radiusControl);
  ImGui::PopStyleVar();
  ImGui::PopID();
}

void EditorShell::renderCompactRecordingButton(float targetSize, float gap) {
  if (!supportsSessionRecordingControls()) {
    return;
  }
  ImGui::SameLine(0.0f, gap);
  if (RenderToolbarIconButton("##compact_recording", targetSize, "Session Recording", true,
                              sessionRecordingToolbarOpen_,
                              [](ImVec2 min, ImVec2 max, ImU32 color) {
                                const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
                                ImDrawList* draw = ImGui::GetWindowDrawList();
                                draw->AddCircle(center, 7.0f, color, 0, 2.0f);
                                draw->AddCircleFilled(center, 3.0f, color);
                              })) {
    openSessionRecordingToolbar();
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

namespace {
bool PreviewPresentationCurrent(bool documentVersionCurrent, bool foregroundAcknowledged) {
  return documentVersionCurrent && foregroundAcknowledged;
}
}  // namespace

void EditorShell::renderSidebars() {
  // The right-column panels are dockable windows owned by the DockSpace (see
  // renderDockSpaceHost); their position, size, and tab bars are managed by
  // docking, so we no longer place them with SetNextWindowPos/Size. NoCollapse
  // keeps the docked tab from adding a collapse arrow; scrollbars stay enabled
  // so long panel content scrolls within its own node.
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

  // Refresh the sidebar snapshot only when the render worker is idle -
  // during render the worker thread may be mutating registry state the
  // snapshot walk would read. The snapshot persists across the busy window
  // so the panes keep showing their last-known content instead of flashing
  // to "(rendering...)" placeholders.
  const bool rendererBusy = renderCoordinator_.renderWorker().isBusy();
  const bool interactionActive = canvasInteractionActive() || textTool_.isSelectingText();
  if (!showSamplePicker_ && ShouldRefreshSidebarSnapshots(rendererBusy, interactionActive,
                                                          auxiliaryPreviewWorkPaused())) {
    sidebarPresenter_.refreshSnapshot(app_);
    // Compact sheets use deterministic fill swatches. Avoiding per-row raster
    // rendering and texture uploads keeps the touch panel responsive and also
    // avoids backend-specific thumbnail presentation differences in Wasm.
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
    // A transient SwatchesOnly pass means the canvas presentation is catching
    // up; it is not evidence that the incremental thumbnail queue completed.
    // Preserve the existing obligation so Firefox timing cannot render the
    // first row, clear the queue signal, and leave every later row black.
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

  // The user-facing Layers panel replaces the old XML tree view in this
  // sidebar window. `SidebarPresenter` is still the
  // Inspector backend below (`renderInspector`), and its `renderTreeView` /
  // tests remain; it is simply no longer the user-facing outline.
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
  // Donner renders each row's preview to a bitmap during refreshSnapshot; here
  // we only upload that bitmap to a GL/WGPU texture and hand the handle back so
  // ImGui can blit it via ImGui::Image. ImGui never draws the vector artwork.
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
                                 const svg::RendererBitmap& bitmap) -> LayersPanel::IconTexture {
    liveThumbnailKeys.push_back(stableId);
    const GlTextureCache::ThumbnailTextureView uploaded =
        thumbnailTextures_.uploadThumbnail(stableId, bitmap);
    return LayersPanel::IconTexture{
        .texture = uploaded.texture,
        .uvBottomRight = uploaded.uvBottomRight,
    };
  };
  const SidebarPresenter::IconTextureProvider sidebarIconTextureProvider =
      [this, &liveThumbnailKeys](
          std::uint64_t stableId,
          const svg::RendererBitmap& bitmap) -> SidebarPresenter::IconTexture {
    liveThumbnailKeys.push_back(stableId);
    const GlTextureCache::ThumbnailTextureView uploaded =
        thumbnailTextures_.uploadThumbnail(stableId, bitmap);
    return SidebarPresenter::IconTexture{
        .texture = uploaded.texture,
        .uvBottomRight = uploaded.uvBottomRight,
    };
  };
  // Feed the current locked-rejection flash into the Layers panel so the rejected
  // (locked) element's row flashes red in sync with the canvas outline flash. The
  // flash was already ticked earlier this frame (see runFrame's
  // tickLockedRejectionFlash), and the shell keeps the event loop awake while it
  // fades, so the row fade animates for free. `std::nullopt` clears it.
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
  // A footer or menu Delete during a live text edit or pen draft ends the session here, after the
  // panel's rows are drawn, and then deletes.
  std::ignore = layersPanel_.finishDeferredDelete(app_);
  // Feed the Layers-panel hover into the shared source-hover preview so the
  // canvas (and source pane) highlight the hovered element, the same way
  // hovering a source-pane token does.
  layersPanelHoverElement_ = layersPanel_.hoveredElement();
  updateSourceHoverPreview();
  // A Layers edit refused because of a lock flashes the element the same way a locked canvas click
  // does; the flash feeds back into the panel row next frame.
  layersPanel_.forwardLockedRejectionRequest(
      [this](const svg::SVGElement& element) { selectTool_.requestLockedRejectionFlash(element); });
  if (layersPanel_.consumeSelectionChanged()) {
    // Reuse the existing tree-origin selection-sync plumbing so a Layers-row
    // selection change is reflected in the canvas and source panes the same way
    // the old tree view's selection was.
    preserveSourceEditFocusCursor_ = false;
    treeSelectionOriginatedInTree_ = true;
    treeviewPendingScroll_ = false;
  }
  // A Layers-panel show/hide, lock, rename, reorder, or z-order click queues a
  // DOM mutation. Flush it and refresh the overlay the same way the Inspector
  // panels do (above) - otherwise the queued mutation never reaches the worker
  // and the canvas keeps presenting the pre-mutation frame (the hidden-layer
  // "ghost").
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
  // Text-property inspector: shown only when the selection is exactly one
  // `<text>` element. Content/style edits route through the mutation seam.
  const bool textInspectorQueuedMutation =
      textInspectorPanel_.render(liveAppForClicks, ImGui::GetTime(), &fontCatalog_);
  ImGui::End();
  if (inspectorQueuedMutation || textInspectorQueuedMutation) {
    flushQueuedMutationAndRefreshOverlay();
  }
  // Release Layers/Inspector preview textures whose rows/icons are no longer
  // visible so the GPU texture set does not grow across refreshes.
  for (const LayerTreeRow& row : layersPanel_.rows()) {
    liveThumbnailKeys.push_back(row.stableId);
  }
  thumbnailTextures_.retainThumbnailsOnly(liveThumbnailKeys);

  // The Compositor Debug Info panel is a developer diagnostics view, hidden
  // unless toggled on from the View menu. It is docked in the inspector area
  // (the bottom of the right column) by default; the dock splitters stay
  // resizable so the pane can be made taller and the right column wider.
  if (!showCompositorDebugPanel_) {
    return;
  }

  ImGui::Begin(kCompositorDebugWindowName, nullptr, kDockedPaneFlags);
  renderLayerPanelContents();
  ImGui::End();
}

void EditorShell::renderLayerPanelContents() {
  const auto compositeTiles = renderCoordinator_.renderWorker().compositorCompositeTiles();
  const auto compositorState = renderCoordinator_.renderWorker().compositorState();
  const auto workerCompositorEntity = renderCoordinator_.renderWorker().workerCompositorEntity();
  const auto& viewport = interactionController_.viewport();
  const Vector2i viewportDesiredCanvas = viewport.desiredCanvasSize();
  // `SVGDocument::canvasSize()` walks the registry (ComputedAbsoluteTransform /
  // SizedElement / ViewBox) - racy against the worker's
  // `prepareDocumentForRendering` which rebuilds those components in place.
  // When the worker is busy we have to read the cached value the worker
  // stamped at the end of its last completed render; reading live trips a
  // SIGSEGV inside `LayoutSystem::calculateCanvasScaledDocumentSize` when
  // the entt sparse-set page is mid-rebuild.
  const bool workerBusy = renderCoordinator_.renderWorker().isBusy();
  const Vector2i documentCanvas = (!workerBusy && app_.hasDocument())
                                      ? app_.document().document().canvasSize()
                                      : renderCoordinator_.renderWorker().lastDocumentCanvasSize();
  const auto fastPath = renderCoordinator_.renderWorker().compositorFastPathCountersForTesting();
  const auto renderStats = renderCoordinator_.renderWorker().compositorRenderFrameStats();
  const PresentationCoverageDiagnostics coverageDiagnostics = textures_.coverageDiagnostics();
  compositorDebugPanel_.render(compositeTiles, compositorState, workerCompositorEntity,
                               viewport.zoom, viewport.devicePixelRatio, viewportDesiredCanvas,
                               documentCanvas, coverageDiagnostics, fastPath, renderStats);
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
  // The host is a fixed, chromeless container that only carries the DockSpace.
  // NoBringToFrontOnFocus keeps it behind any floating (torn-off) panel; its own
  // NoDocking stops it being dragged into the DockSpace.
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
      ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollbar |
      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground;
  ImGui::Begin("##editor_dock_host", nullptr, kHostFlags);
  ImGui::PopStyleVar(2);

  // Decide whether to (re)build the default layout. On the first frame a valid
  // node loaded from the persisted .ini is adopted as-is (persistence); a
  // missing/corrupt ini leaves no node, so we fall back to the default layout.
  // A reset request or a change to the docked-panel set always rebuilds.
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
        // Consume the request now, but force the preserved desktop tree to be
        // rebuilt when desktop mode is next active.
        dockLayoutBuilt_ = false;
        dockLayoutResetRequested_ = false;
      }
    }
  }

  if (sidebarSetChanged && !needBuild) {
    // Compact mode temporarily docks Render into its canvas-only root. On the
    // way back, restore it to the still-intact desktop central node without
    // rebuilding or otherwise disturbing customized desktop panel nodes.
    if (const ImGuiDockNode* centralNode = ImGui::DockBuilderGetCentralNode(dockspaceId)) {
      ImGui::DockBuilderDockWindow(kRenderPaneWindowName, centralNode->ID);
    }
  }
  dockSidebarsIncludedInLayout_ = sidebarsIncluded;
  EnsureAnimationModeDock(dockspaceId, 40.0f);

  ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), EditorDockSpaceFlags(dockLayoutLocked_));
  // Record the central node's rect alongside the host rect the shell just laid out. Comparing the
  // two is how `RenderPaneViewportLatchReady` tells a settled render pane from a rectangle ImGui
  // is still propagating, without waiting to see the same value twice.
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

bool EditorShell::highlightSelectionSourceIfNeeded() {
  if (sourceStructuralDragElement_.has_value()) {
    textEditor_.clearFocusPartition();
    return false;
  }

  const bool preserveSourceEditCursor =
      preserveSourceEditFocusCursor_ && sourceFocusMode_ && textEditor_.isCursorInsideFocusRange();
  if (app_.editingScope() != lastHighlightedEditingScope_) {
    lastHighlightedEditingScope_ = app_.editingScope();
    highlightChangedSelectionSource(/*preserveSourceEditCursor=*/false);
    return true;
  }
  if (app_.selectedElements() != lastHighlightedSelection_) {
    highlightChangedSelectionSource(preserveSourceEditCursor);
    return true;
  }

  if (applyDeferredSourceFocusIfReady()) {
    return true;
  }

  if (refreshSourceFocusAfterDocumentEdit(preserveSourceEditCursor)) {
    return true;
  }

  if (preserveSourceEditFocusCursor_ &&
      (!sourceFocusMode_ || !textEditor_.isCursorInsideFocusRange())) {
    preserveSourceEditFocusCursor_ = false;
  }

  return false;
}

void EditorShell::highlightChangedSelectionSource(bool preserveSourceEditCursor) {
  const auto& selectionNow = app_.selectedElements();
  referenceHighlightActive_ = false;
  referenceHighlightChipHovered_ = false;
  referenceHighlightSummary_ = ReferenceHighlightSummary{};
  lastReferenceHighlightSelection_.clear();
  if (sourceSelectionOriginatedInText_ || preserveSourceEditCursor) {
    if (!sourceFocusOriginatedInStyle_) {
      updateSourceFocusView(/*scrollToSelection=*/false);
    }
    sourceSelectionOriginatedInText_ = false;
    preserveSourceEditFocusCursor_ = false;
  } else if (!selectionNow.empty() || app_.editingScope()) {
    updateSourceFocusView(/*scrollToSelection=*/true);
  } else {
    deferredSourceFocusScroll_.reset();
    textEditor_.clearFocusPartition();
  }
  lastHighlightedSelection_ = selectionNow;
}

bool EditorShell::applyDeferredSourceFocusIfReady() {
  if (!deferredSourceFocusScroll_.has_value() || sourcePaneAwaitsDocumentEdits()) {
    return false;
  }

  updateSourceFocusView(*deferredSourceFocusScroll_);
  return true;
}

bool EditorShell::refreshSourceFocusAfterDocumentEdit(bool preserveSourceEditCursor) {
  if (!app_.hasDocument() || sourceFocusOriginatedInStyle_ ||
      app_.document().document().sourceVersion() == sourceFocusSourceVersion_ ||
      sourcePaneTextAheadOfDocument() ||
      textEditor_.getText() != CanonicalizeForTextEditor(app_.document().document().source())) {
    return false;
  }

  if (app_.selectedElements().empty()) {
    sourceFocusSourceVersion_ = app_.document().document().sourceVersion();
    return false;
  }

  // Follow the selection to its new lines when the edit moved it. Typing inside the focus range, or
  // an edit that leaves the selection in place, keeps the user's caret and scroll position.
  const bool selectionMoved = selectedElementSourceLine() != sourceFocusSelectionLine_;
  updateSourceFocusView(/*scrollToSelection=*/selectionMoved && !preserveSourceEditCursor);
  return true;
}

bool EditorShell::sourcePaneTextAheadOfDocument() const {
  return textEditor_.isTextChanged() || documentSyncController_.hasPendingSourceTextSync() ||
         sourcePaneAwaitsDocumentEdits();
}

std::optional<int> EditorShell::selectedElementSourceLine() const {
  const std::optional<svg::SVGElement> selected = app_.selectedElement();
  if (!selected.has_value()) {
    return std::nullopt;
  }
  const std::optional<SourceByteRange> range =
      ElementSourceByteRange(*selected, textEditor_.getText());
  if (!range.has_value()) {
    return std::nullopt;
  }
  return textEditor_.getCoordinatesAtByteOffset(range->start).line;
}

std::optional<StyleFocus> EditorShell::styleFocusAtSourceOffset(std::size_t sourceOffset) const {
  std::optional<StyleFocus> styleFocus = ComputeStyleFocusAtSourceOffset(
      app_.document().document(), sourceOffset, app_.selectedElements());
  if (!styleFocus.has_value() && sourceOffset > 0) {
    styleFocus = ComputeStyleFocusAtSourceOffset(app_.document().document(), sourceOffset - 1,
                                                 app_.selectedElements());
  }

  return styleFocus;
}

std::vector<svg::SVGElement> EditorShell::sourceHoverElements() const {
  if (!app_.hasDocument() || textEditor_.isTextChanged() || app_.document().hasPendingMutations()) {
    return {};
  }

  const std::optional<Coordinates> hoverPosition = textEditor_.hoveredTextPosition();
  if (!hoverPosition.has_value()) {
    return {};
  }

  const std::string documentSource = CanonicalizeForTextEditor(app_.document().document().source());
  const std::string editorSource = textEditor_.getText();
  if (editorSource != documentSource) {
    return {};
  }

  const std::size_t hoverOffset = textEditor_.getByteOffsetAtCoordinates(*hoverPosition);
  if (std::optional<StyleFocus> styleFocus = styleFocusAtSourceOffset(hoverOffset)) {
    return ExcludeDocumentRootSourceHoverElement(
        ExcludeSelectedSourceHoverElements(std::move(styleFocus->impactedElements),
                                           app_.selectedElements()),
        app_.document().document());
  }

  std::optional<svg::SVGElement> element =
      FindElementNearSourceOffset(app_.document().document(), editorSource, hoverOffset);
  if (!element.has_value()) {
    return {};
  }

  return ExcludeDocumentRootSourceHoverElement(
      ExcludeSelectedSourceHoverElements({*element}, app_.selectedElements()),
      app_.document().document());
}

std::vector<SourceByteRange> EditorShell::sourceHoverRangesForElements(
    const std::vector<svg::SVGElement>& elements) const {
  if (elements.empty() || !app_.hasDocument() || textEditor_.isTextChanged()) {
    return {};
  }

  const std::string documentSource = CanonicalizeForTextEditor(app_.document().document().source());
  if (textEditor_.getText() != documentSource) {
    return {};
  }

  std::vector<SourceByteRange> ranges;
  ranges.reserve(elements.size());
  for (const svg::SVGElement& element : elements) {
    if (std::optional<SourceByteRange> range = ElementSourceByteRange(element, documentSource)) {
      ranges.push_back(*range);
    }
  }
  return ranges;
}

std::vector<svg::SVGElement> EditorShell::referenceHighlightElements() const {
  std::vector<svg::SVGElement> elements;
  if (!referenceHighlightActive_ && !referenceHighlightChipHovered_) {
    return elements;
  }

  elements.reserve(referenceHighlightSummary_.totalCount());
  AddUniqueElements(&elements, referenceHighlightSummary_.referencedElements);
  AddUniqueElements(&elements, referenceHighlightSummary_.referencingElements);
  return elements;
}

std::vector<svg::SVGElement> EditorShell::combinedSourcePreviewElements() const {
  std::vector<svg::SVGElement> elements = sourceHoverElements();
  AddUniqueElements(&elements, referenceHighlightElements());
  if (sourceStructuralDragElement_.has_value()) {
    const std::array<svg::SVGElement, 1> dragged{*sourceStructuralDragElement_};
    AddUniqueElements(&elements, dragged);
  }
  if (sourceStructuralMoveTarget_.has_value()) {
    const std::array<svg::SVGElement, 1> target{*sourceStructuralMoveTarget_};
    AddUniqueElements(&elements, target);
  }
  if (layersPanelHoverElement_.has_value()) {
    const std::array<svg::SVGElement, 1> hovered{*layersPanelHoverElement_};
    AddUniqueElements(&elements, hovered);
  }
  return elements;
}

void EditorShell::updateCssSourceStructuralDrag(std::string_view source) {
  const auto from = *sourceCssDragTarget_;
  const auto fromRange = from.declaration.value_or(from.rule);
  auto drop = textEditor_.takeSourceGutterDropTarget();
  const auto position = drop ? drop : textEditor_.sourceGutterDragTarget();
  if (!position) {
    return;
  }
  const std::size_t lineStart =
      textEditor_.getByteOffsetAtCoordinates(Coordinates{position->line, 0});
  const auto offset = FirstSourceContentOffset(source, lineStart);
  const auto target = FindStructuredCssTarget(app_, source, offset);
  const bool after = offset > fromRange.start;
  const bool valid = target && CanMoveStructuredCss(app_, source, from, *target, after);
  auto insertion = offset;
  if (target) {
    const auto range = target->declaration.value_or(target->rule);
    insertion = after ? range.end : range.start;
  }
  textEditor_.setSourceStructuralMoveDecoration(TextEditor::SourceStructuralMoveDecoration{
      .elementRange = fromRange,
      .insertionOffset = insertion,
      .valid = valid,
      .message = valid ? "Move CSS item" : "Drop by a compatible CSS item",
  });
  if (drop) {
    if (valid) {
      const auto before = app_.document().currentFrameVersion();
      const bool moved =
          MoveStructuredCss(app_, documentSyncController_, textEditor_, from, *target, after);
      if (moved) {
        requestRenderForAcceptedSourceEdit(before);
      }
    }
    clearSourceStructuralDrag();
    window_.wakeEventLoop();
  }
}

void EditorShell::clearSourceStructuralDrag() {
  sourceCssDragTarget_.reset();
  sourceStructuralDragElement_.reset();
  sourceStructuralMoveTarget_.reset();
  sourceStructuralMovePlan_.reset();
  textEditor_.setSourceStructuralMoveDecoration(std::nullopt);
  if (sourceFocusModeBeforeStructuralDrag_.has_value()) {
    sourceFocusMode_ = *sourceFocusModeBeforeStructuralDrag_;
    sourceFocusModeBeforeStructuralDrag_.reset();
    if (sourceFocusMode_ && app_.hasDocument() && !app_.document().hasPendingMutations()) {
      updateSourceFocusView(/*scrollToSelection=*/false);
    }
  }
}

void EditorShell::beginSourceStructuralDrag(std::string_view source, int startedLine) {
  clearSourceStructuralDrag();
  sourceFocusModeBeforeStructuralDrag_ = sourceFocusMode_;
  sourceFocusMode_ = false;
  textEditor_.clearFocusPartition();
  if (!app_.hasDocument() || textEditor_.isTextChanged() || app_.document().hasPendingMutations()) {
    clearSourceStructuralDrag();
    textEditor_.cancelSourceGutterDrag();
    return;
  }
  const std::string documentSource = CanonicalizeForTextEditor(app_.document().document().source());
  if (source != documentSource) {
    clearSourceStructuralDrag();
    textEditor_.cancelSourceGutterDrag();
    return;
  }
  const std::size_t lineStart = textEditor_.getByteOffsetAtCoordinates(Coordinates{startedLine, 0});
  sourceCssDragTarget_ =
      FindStructuredCssTarget(app_, source, FirstSourceContentOffset(source, lineStart));
  if (sourceCssDragTarget_) {
    return;
  }
  sourceStructuralDragElement_ = FindElementNearSourceOffset(
      app_.document().document(), source, FirstSourceContentOffset(source, lineStart));
  if (!sourceStructuralDragElement_.has_value() ||
      *sourceStructuralDragElement_ == app_.document().document().svgElement()) {
    clearSourceStructuralDrag();
    textEditor_.cancelSourceGutterDrag();
    return;
  }
}

void EditorShell::evaluateXmlSourceStructuralDragTarget(std::string_view source,
                                                        const Coordinates& dragTarget) {
  if (!sourceStructuralDragElement_.has_value()) {
    return;
  }
  const std::size_t targetOffset =
      textEditor_.getByteOffsetAtCoordinates(Coordinates{dragTarget.line, 0});
  sourceStructuralMoveTarget_ = FindElementNearSourceOffset(
      app_.document().document(), source, FirstSourceContentOffset(source, targetOffset));
  sourceStructuralMovePlan_.reset();

  SourceStructuralMoveEvaluation evaluation;
  if (sourceStructuralMoveTarget_.has_value() &&
      sourceStructuralMoveTarget_->parentElement().has_value()) {
    evaluation = BuildSourceStructuralMovePlan(app_, source, *sourceStructuralDragElement_,
                                               *sourceStructuralMoveTarget_->parentElement(),
                                               sourceStructuralMoveTarget_);
  } else {
    evaluation.status = SourceStructuralMoveStatus::InvalidReference;
  }
  sourceStructuralMovePlan_ = std::move(evaluation.plan);

  SourceByteRange draggedRange;
  if (sourceStructuralMovePlan_.has_value()) {
    draggedRange = sourceStructuralMovePlan_->elementRange;
  } else if (const std::optional<SourceByteRange> range =
                 ElementSourceByteRange(*sourceStructuralDragElement_, source)) {
    draggedRange = *range;
  }
  std::size_t insertionOffset = targetOffset;
  if (sourceStructuralMovePlan_.has_value()) {
    insertionOffset = sourceStructuralMovePlan_->insertionOffset;
  } else if (sourceStructuralMoveTarget_.has_value()) {
    if (const std::optional<SourceByteRange> range =
            ElementSourceByteRange(*sourceStructuralMoveTarget_, source)) {
      insertionOffset = range->start;
    }
  }
  textEditor_.setSourceStructuralMoveDecoration(TextEditor::SourceStructuralMoveDecoration{
      .elementRange = draggedRange,
      .insertionOffset = insertionOffset,
      .valid = evaluation.status == SourceStructuralMoveStatus::Ready,
      .message = std::string(SourceStructuralMoveStatusMessage(evaluation.status)),
  });
}

void EditorShell::updateSourceStructuralDrag() {
  if (textEditor_.takeSourceGutterDragCancelled()) {
    clearSourceStructuralDrag();
  }

  const std::string source = textEditor_.getText();
  if (const auto startedLine = textEditor_.takeSourceGutterDragStartedLine()) {
    beginSourceStructuralDrag(source, *startedLine);
  }
  if (sourceCssDragTarget_) {
    updateCssSourceStructuralDrag(source);
    return;
  }
  if (const std::optional<Coordinates> dragTarget = textEditor_.sourceGutterDragTarget()) {
    evaluateXmlSourceStructuralDragTarget(source, *dragTarget);
  }

  if (const std::optional<Coordinates> dropTarget = textEditor_.takeSourceGutterDropTarget()) {
    // Re-evaluate from the release coordinate: the pointer can move and release between drag
    // frames.
    evaluateXmlSourceStructuralDragTarget(source, *dropTarget);
    if (sourceStructuralMovePlan_.has_value() &&
        CommitSourceStructuralMove(app_, *sourceStructuralMovePlan_, source) ==
            SourceStructuralMoveStatus::Ready) {
      app_.setSelection(sourceStructuralDragElement_);
    }
    clearSourceStructuralDrag();
    window_.wakeEventLoop();
  }
}

void EditorShell::updateSourceHoverPreview() {
  if (renderCoordinator_.renderWorker().isBusy()) {
    const bool overlayChanged = renderCoordinator_.setSourceHoverElements({});
    const bool sourceChanged = textEditor_.clearHoverSourceRanges();
    if (overlayChanged || sourceChanged) {
      window_.wakeEventLoop();
    }
    return;
  }

  const std::vector<svg::SVGElement> hoverElements = combinedSourcePreviewElements();
  const bool overlayChanged = renderCoordinator_.setSourceHoverElements(hoverElements);
  const bool sourceChanged =
      textEditor_.setHoverSourceRanges(sourceHoverRangesForElements(hoverElements));
  if (overlayChanged || sourceChanged) {
    window_.wakeEventLoop();
  }
}

void EditorShell::refreshReferenceHighlightSummaryIfNeeded() {
  const std::vector<svg::SVGElement>& selection = app_.selectedElements();
  if (selection == lastReferenceHighlightSelection_) {
    return;
  }

  referenceHighlightActive_ = false;
  referenceHighlightChipHovered_ = false;
  referenceHighlightSummary_ = ReferenceHighlightSummary{};
  if (!app_.hasDocument() || selection.empty()) {
    lastReferenceHighlightSelection_ = selection;
    return;
  }

  // The renderer wakes the loop when its gate opens. Requesting a frame here instead would redraw
  // every frame of a press-started render and, in the browser, hold the GPU owner thread the render
  // needs.
  if (renderCoordinator_.renderWorker().isBusyWithIdleWake()) {
    return;
  }

  lastReferenceHighlightSelection_ = selection;
  referenceHighlightSummary_ = ComputeReferenceHighlightSummary(
      app_.document().document(), std::span<const svg::SVGElement>(selection));
}

void EditorShell::applyReferenceHighlightPreview() {
  if (renderCoordinator_.renderWorker().isBusy()) {
    window_.wakeEventLoop();
    return;
  }

  const std::vector<svg::SVGElement> previewElements = combinedSourcePreviewElements();
  const bool overlayChanged = renderCoordinator_.setSourceHoverElements(previewElements);
  const bool sourceChanged =
      textEditor_.setHoverSourceRanges(sourceHoverRangesForElements(previewElements));
  if (overlayChanged) {
    renderCoordinator_.requestSelectionGeometryRefresh();
  }
  if (overlayChanged || sourceChanged) {
    window_.wakeEventLoop();
  }
}

void EditorShell::setReferenceHighlightChipHovered(bool hovered) {
  if (referenceHighlightChipHovered_ == hovered) {
    return;
  }

  referenceHighlightChipHovered_ = hovered;
  applyReferenceHighlightPreview();
}

std::optional<EditorShell::SelectionChipBounds> EditorShell::selectionChipBounds(
    const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview) const {
  const auto frame = renderCoordinator_.framePresentation();
  if (frame == nullptr || !FrameHasCurrentChipSelection(*frame, app_) ||
      frame->selectionBounds().empty()) {
    return std::nullopt;
  }
  const Box2d documentBounds = CombinedSelectionBounds(frame->selectionBounds());
  const ViewportState& viewport = frame->viewport();
  const Box2d screenBounds = viewport.documentToScreen(documentBounds);
  if (screenBounds.isEmpty()) {
    return std::nullopt;
  }
  Vector2d anchorDoc = documentBounds.topLeft;
  if (activeGesturePreview.has_value() &&
      activeGesturePreview->kind == SelectTool::ActiveGestureKind::Rotate &&
      frame->chrome().orientedBoundsDoc.has_value()) {
    anchorDoc = frame->chrome().orientedBoundsDoc->cornersDoc.front();
  }
  return SelectionChipBounds{
      .documentBounds = documentBounds,
      .screenBounds = screenBounds,
      .chipAnchorScreen = viewport.documentToScreen(anchorDoc),
      .imageScreenRect = viewport.imageScreenRect(),
  };
}

std::optional<Box2d> EditorShell::selectionSizeChipScreenRect(std::string_view label,
                                                              const Vector2d& chipAnchorScreen,
                                                              const Box2d& imageRect) const {
  if (label.empty()) {
    return std::nullopt;
  }

  const ImVec2 textSize = SelectionSizeChipTextSize(label, SelectionSizeChipFont(uiFontBold_));
  const double width = static_cast<double>(textSize.x + 2.0f * kSelectionSizeChipPaddingX);
  const double height = static_cast<double>(textSize.y + 2.0f * kSelectionSizeChipPaddingY);
  const double maxX = std::max(imageRect.topLeft.x, imageRect.bottomRight.x - width);
  const double x = std::clamp(chipAnchorScreen.x, imageRect.topLeft.x, maxX);
  double y = chipAnchorScreen.y - height - kSelectionSizeChipGapFromAabb;
  if (y < imageRect.topLeft.y) {
    y = chipAnchorScreen.y + kSelectionSizeChipGapFromAabb;
  }
  const double maxY = std::max(imageRect.topLeft.y, imageRect.bottomRight.y - height);
  y = std::clamp(y, imageRect.topLeft.y, maxY);
  return Box2d::FromXYWH(x, y, width, height);
}

void EditorShell::renderSelectionSizeChip(
    const SelectionTransformHandleIntent& hoverTransformIntent,
    const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview,
    const std::optional<Box2d>& focusChip) {
  const bool hoverResizeHandle = !activeGesturePreview.has_value() &&
                                 hoverTransformIntent.kind == SelectionTransformHandleKind::Resize;
  if (!activeGesturePreview.has_value() && !hoverResizeHandle) {
    return;
  }

  const std::optional<SelectionChipBounds> bounds = selectionChipBounds(activeGesturePreview);
  if (!bounds.has_value()) {
    return;
  }

  std::string label;
  if (!activeGesturePreview.has_value() ||
      activeGesturePreview->kind == SelectTool::ActiveGestureKind::Resize) {
    label = SelectionSizeChipLabel(bounds->screenBounds);
  } else if (activeGesturePreview->kind == SelectTool::ActiveGestureKind::Rotate) {
    const auto drag = selectTool_.activeDragPreview();
    const auto represented =
        drag.has_value() ? ResolvePresentationTransform(
                               drag->startPoses, renderCoordinator_.framePresentation()->poses())
                         : std::nullopt;
    if (!represented.has_value()) {
      return;
    }
    label = SelectionAngleChipLabel(*represented);
  } else {
    label = SelectionPositionChipLabel(bounds->documentBounds);
  }

  const std::optional<Box2d> rect =
      selectionSizeChipScreenRect(label, bounds->chipAnchorScreen, bounds->imageScreenRect);
  if (!rect.has_value()) {
    return;
  }

  drawCanvasChip(PlaceDragChip(*rect, focusChip), label);
}

void EditorShell::drawCanvasChip(const Box2d& rect, std::string_view label) {
  ImFont* chipFont = SelectionSizeChipFont(uiFontBold_);
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  drawList->AddRectFilled(
      ImVec2(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y)),
      ImVec2(static_cast<float>(rect.bottomRight.x), static_cast<float>(rect.bottomRight.y)),
      EditorTheme::Active().surfaceOverlay, kSelectionSizeChipRadius);
  drawList->AddText(chipFont, SelectionSizeChipFontSize(),
                    ImVec2(static_cast<float>(rect.topLeft.x) + kSelectionSizeChipPaddingX,
                           static_cast<float>(rect.topLeft.y) + kSelectionSizeChipPaddingY),
                    EditorTheme::Active().textPrimary, label.data(), label.data() + label.size());
}

std::optional<Box2d> EditorShell::referenceHighlightChipScreenRect(std::string_view label) const {
  if (label.empty() || referenceHighlightSummary_.totalCount() <= 1 ||
      renderCoordinator_.selectionBoundsCache().lastSelection != app_.selectedElements() ||
      renderCoordinator_.selectionBoundsCache().displayedBoundsDoc.empty()) {
    return std::nullopt;
  }

  const Box2d selectionBounds =
      CombinedSelectionBounds(renderCoordinator_.selectionBoundsCache().displayedBoundsDoc);
  const Vector2d topLeft =
      interactionController_.viewport().documentToScreen(selectionBounds.topLeft);
  const Box2d imageRect = interactionController_.viewport().imageScreenRect();
  const ImVec2 textSize = ReferenceHighlightChipTextSize(label);
  const double width = static_cast<double>(textSize.x + 2.0f * kReferenceChipPaddingX);
  const double height = static_cast<double>(textSize.y + 2.0f * kReferenceChipPaddingY);
  const double maxX = std::max(imageRect.topLeft.x, imageRect.bottomRight.x - width);
  const double x = std::clamp(topLeft.x, imageRect.topLeft.x, maxX);
  double y = topLeft.y - height - kReferenceChipGapFromAabb;
  if (y < imageRect.topLeft.y) {
    y = topLeft.y + kReferenceChipGapFromAabb;
  }
  const double maxY = std::max(imageRect.topLeft.y, imageRect.bottomRight.y - height);
  y = std::clamp(y, imageRect.topLeft.y, maxY);
  return Box2d::FromXYWH(x, y, width, height);
}

void EditorShell::renderReferenceHighlightChip() {
  if (selectTool_.activeTransformBoundsPreview().has_value()) {
    setReferenceHighlightChipHovered(false);
    return;
  }

  refreshReferenceHighlightSummaryIfNeeded();
  const std::string label = ReferenceHighlightChipLabel(referenceHighlightSummary_);
  const std::optional<Box2d> rect = referenceHighlightChipScreenRect(label);
  if (!rect.has_value()) {
    setReferenceHighlightChipHovered(false);
    return;
  }

  const ImVec2 mouse = ImGui::GetMousePos();
  const bool hovered = ContainsScreenPoint(*rect, mouse);
  setReferenceHighlightChipHovered(hovered);
  if (hovered) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left, /*repeat=*/false)) {
      referenceHighlightActive_ = !referenceHighlightActive_;
      applyReferenceHighlightPreview();
    }
  }

  ImDrawList* drawList = ImGui::GetWindowDrawList();
  const EditorTheme& theme = EditorTheme::Active();
  const ImU32 bg = referenceHighlightActive_ ? WithAlpha(theme.surfaceActive, 245)
                   : hovered                 ? WithAlpha(theme.surfaceHover, 245)
                                             : WithAlpha(theme.surfaceOverlay, 235);
  drawList->AddRectFilled(
      ImVec2(static_cast<float>(rect->topLeft.x), static_cast<float>(rect->topLeft.y)),
      ImVec2(static_cast<float>(rect->bottomRight.x), static_cast<float>(rect->bottomRight.y)), bg,
      kReferenceChipRadius);
  drawList->AddText(ImGui::GetFont(), ReferenceHighlightChipFontSize(),
                    ImVec2(static_cast<float>(rect->topLeft.x) + kReferenceChipPaddingX,
                           static_cast<float>(rect->topLeft.y) + kReferenceChipPaddingY),
                    theme.textPrimary, label.c_str(), label.c_str() + label.size());
}

SelectionChromeDetail EditorShell::selectionChromeDetailForActiveTool() const {
  if (activeTool_ == ToolId::Text && textTool_.isEditing()) {
    // The caret, range highlights, and oriented session frame are attached separately.
    return SelectionChromeDetail::EditingChromeOnly;
  }
  if (app_.focusedUse()) {
    return SelectionChromeDetail::Hidden;
  }
  if (activeTool_ == ToolId::Pen) {
    return SelectionChromeDetail::PathOutlinesOnly;
  }
  return SelectionChromeDetail::Full;
}

bool EditorShell::tryBeginTextEditingFromSelectDoubleClick(const Vector2d& documentPoint,
                                                           MouseModifiers modifiers) {
  if (!isSelectionToolActive() || !modifiers.doubleClick || !app_.hasDocument()) {
    return false;
  }
  const std::optional<svg::SVGGraphicsElement> hit = app_.hitTest(documentPoint);
  if (!hit.has_value() || IsLocked(*hit) || selectTool_.selectionTarget(app_, *hit) != *hit) {
    return false;
  }
  const bool hitText = hit->withReadAccess(
      [&hit](svg::DocumentReadAccess&, EntityHandle) { return hit->isa<svg::SVGTextElement>(); });
  if (!hitText) {
    return false;
  }

  activeTool_ = ToolId::Text;
  textTool_.onMouseDown(app_, documentPoint, modifiers);
  return textTool_.isEditing();
}

void EditorShell::updateToolLivePreviewTarget() {
  const Tool* const tool = toolObject(activeTool_);
  std::optional<svg::SVGElement> target;
  if (app_.hasDocument() && tool != nullptr && app_.selectedElements().size() == 1u) {
    const svg::SVGElement& selected = app_.selectedElements().front();
    if (tool->drawsLivePreview()) {
      target = selected;
      livePreviewTool_ = activeTool_;
    } else if (livePreviewTool_ == activeTool_ &&
               renderCoordinator_.penLivePreviewElement() ==
                   std::optional<svg::SVGElement>(selected) &&
               app_.document().currentFrameVersion() >
                   renderCoordinator_.displayedDocVersionForDiagnostics()) {
      // The session just ended (a pen close-path, commit or point-edit release, or a shape
      // release). Keep the live preview + tile suppression until the async raster of the final
      // geometry lands, so the committed element never snaps back to its pre-commit pixels for a
      // frame.
      target = selected;
    }
  }
  renderCoordinator_.setPenLivePreviewGeometry(target.has_value() ? tool->livePreviewGeometry(app_)
                                                                  : nullptr);
  renderCoordinator_.setPenLivePreviewElement(std::move(target));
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
    // Other Cmd shortcuts are swallowed while editing.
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

void EditorShell::refreshAfterTextTypingFlush() {
  // The text mutation is already flushed by TextTool. Keep this input frame
  // focused on presentation: source deltas and selection bounds are consumed
  // at the start of the next frame, while the caret/session frame comes from
  // TextTool's local editing state immediately.
  renderCoordinator_.invalidatePresentationAfterDocumentFlush(app_,
                                                              app_.document().lastFlushResult());
  updateToolLivePreviewTarget();
  renderCoordinator_.requestSelectionGeometryRefresh();
  requestRenderAtEndOfFrame_ = true;
  window_.wakeEventLoop();
}

void EditorShell::refreshAfterToolDrivenFlush() {
  // TextTool flushes internally (its wrap measurement needs the flushed DOM),
  // so the usual flush helper's early-return would skip presentation
  // invalidation. Re-run the post-flush refresh unconditionally.
  app_.flushFrame();
  renderCoordinator_.invalidatePresentationAfterDocumentFlush(app_,
                                                              app_.document().lastFlushResult());
  applyPendingWritebacksWhenRendererIdle(renderCoordinator_.renderWorker().isBusy());
  renderCoordinator_.refreshSelectionBoundsCache(app_);
  updateToolLivePreviewTarget();
  renderCoordinator_.requestSelectionGeometryRefresh();
  requestRenderAtEndOfFrame_ = true;
  window_.wakeEventLoop();
}

bool EditorShell::flushQueuedMutationAndRefreshOverlay() {
  if (renderCoordinator_.renderWorker().isBusy()) {
    window_.wakeEventLoop();
    return false;
  }

  if (!app_.flushFrame()) {
    window_.wakeEventLoop();
    return false;
  }

  renderCoordinator_.invalidatePresentationAfterDocumentFlush(app_,
                                                              app_.document().lastFlushResult());
  documentSyncController_.applyPendingWritebacks(app_, selectTool_, textEditor_);
  renderCoordinator_.refreshSelectionBoundsCache(app_);
  updateToolLivePreviewTarget();
  // Any pen-tool flush is live geometry the chrome must track immediately -
  // not just active anchor drags. Close-path clicks and deferred clicks
  // processed after mouse-release flush without isDraggingAnchor(), and gating
  // them on the displayed doc version left the overlay one gesture behind
  // until the async render landed.
  const Tool* const activeTool = toolObject(activeTool_);
  const bool allowLivePenOverlay =
      activeTool_ == ToolId::Pen || (activeTool != nullptr && activeTool->drawsLivePreview());
  if (allowLivePenOverlay || app_.document().currentFrameVersion() <=
                                 renderCoordinator_.displayedDocVersionForDiagnostics()) {
    renderCoordinator_.requestSelectionGeometryRefresh();
  }
  requestRenderAtEndOfFrame_ = true;
  window_.wakeEventLoop();
  return true;
}

void EditorShell::applyPendingWritebacksWhenRendererIdle(bool rendererBusy) {
  if (rendererBusy) {
    // The writebacks remain queued in the app/tool/controller until this helper reaches an idle
    // frame. RenderWorker's completion callback wakes the event loop for that transition; waking
    // here would recursively schedule every busy frame and defeat the completion-driven wait.
    return;
  }

  documentSyncController_.applyPendingWritebacks(app_, selectTool_, textEditor_);
}

bool EditorShell::flushInteractiveDragMutationAndRequestRender() {
  const bool hasPendingMutation = app_.hasDocument() && app_.document().hasPendingMutations();
  if (!hasPendingMutation) {
    return false;
  }

  // A queued render already owns this DOM version, even before it acquires the document lock.
  if (renderCoordinator_.renderWorker().isBusy()) {
    window_.wakeEventLoop();
    return false;
  }

  std::optional<svg::DocumentWriteAccess> documentAccess =
      app_.document().document().tryWriteAccess();
  if (!documentAccess.has_value()) {
    window_.wakeEventLoop();
    return false;
  }

  if (!app_.flushFrame()) {
    return false;
  }
  documentAccess.reset();

  // Transform-only drag flushes remain represented by the promoted tile/direct-surface request.
  // Preserve the cached presentation just as the start-of-frame drag flush path does.
  renderCoordinator_.invalidatePresentationAfterDocumentFlush(app_,
                                                              app_.document().lastFlushResult());
  // A direct worker surface and the ImGui chrome are separate browser layers.
  // Let the normal presentation pass bind chrome to the last completed worker
  // epoch instead of capturing live resize geometry ahead of its pixels here.
  renderCoordinator_.requestSelectionGeometryRefresh();
  const bool posted = renderCoordinator_.maybeRequestRender(
      app_, selectTool_, interactionController_.viewport(), &textures_,
      /*supersedeInFlight=*/false, selectionChromeDetailForActiveTool(),
      isSelectionToolActive() && interactionController_.pendingClick().has_value());
  requestRenderAtEndOfFrame_ = !posted;
  window_.wakeEventLoop();
  return true;
}

void EditorShell::openRenderPaneContextMenu(const Vector2d& documentPoint) {
  renderContextMenuDocumentPoint_ = documentPoint;
  renderContextMenuHitElement_.reset();

  if (app_.hasDocument() && !renderCoordinator_.renderWorker().isBusy()) {
    if (std::optional<svg::SVGGraphicsElement> hit = app_.hitTest(documentPoint)) {
      renderContextMenuHitElement_ = *hit;
    }
  }

  renderContextMenuOpenRequested_ = true;
  window_.wakeEventLoop();
}

bool EditorShell::beginRenderPaneContextMenu() {
  if (animationPreview_) {
    return false;
  }
  if (renderContextMenuOpenRequested_) {
    ImGui::OpenPopup(kRenderPaneContextMenuName.data());
    renderContextMenuOpenRequested_ = false;
  }
  return ImGui::BeginPopup(kRenderPaneContextMenuName.data());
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

  // Arrange (paint/z-order). Acts on the right-clicked element, or on the single
  // selection when the menu was opened over empty canvas. Reuses the shared
  // DOM-level reorderSelectedElement engine - the same path as the Cmd+[ / Cmd+]
  // shortcuts - so the move is undoable and reflected back into the source.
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

  // Convert Text to Outlines: acts on the right-clicked <text>, or on the
  // current all-text selection when the menu opened over empty canvas.
  // Reuses the same DOM-level conversion as the menu-bar action.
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

std::optional<StyleFocus> EditorShell::styleFocusAtSourceCursor() {
  if (!app_.hasDocument() || textEditor_.isTextChanged() || app_.document().hasPendingMutations()) {
    return std::nullopt;
  }
  const std::string documentSource = CanonicalizeForTextEditor(app_.document().document().source());
  if (textEditor_.getText() != documentSource) {
    return std::nullopt;
  }

  const std::size_t cursorOffset =
      textEditor_.getByteOffsetAtCoordinates(textEditor_.getCursorPosition());
  return styleFocusAtSourceOffset(cursorOffset);
}

void EditorShell::applyStyleFocus(StyleFocus styleFocus) {
  deferredSourceFocusScroll_.reset();
  applySourcePartition(std::move(styleFocus.partition));
  sourceFocusOriginatedInStyle_ = true;
  sourceSelectionOriginatedInText_ = false;
  if (styleFocus.reverseReferenceExpansionSuppressed) {
    return;
  }
  if (app_.selectedElements() != styleFocus.impactedElements) {
    app_.setSelection(std::move(styleFocus.impactedElements));
    sourceSelectionOriginatedInText_ = app_.selectedElements() != lastHighlightedSelection_;
  }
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

void EditorShell::applySourcePartition(FocusPartition partition) {
  if (!sourceFocusMode_) {
    partition.fullColor.clear();
    partition.dimmed.clear();
    partition.hidden.clear();
  }

  textEditor_.setSourceFocusPartition(std::move(partition));
}

bool EditorShell::sourcePaneAwaitsDocumentEdits() const {
  return app_.hasDocument() &&
         (app_.document().hasPendingMutations() || app_.document().hasUnmirroredSourceDeltas());
}

void EditorShell::updateSourceFocusView(bool scrollToSelection) {
  sourceFocusOriginatedInStyle_ = false;
  deferredSourceFocusScroll_.reset();
  if (!app_.hasDocument() || (app_.selectedElements().empty() && !app_.editingScope())) {
    textEditor_.clearFocusPartition();
    return;
  }

  if (sourcePaneAwaitsDocumentEdits()) {
    // Enabled focus keeps the partition, which tracks the pane's own text, while an insertion
    // or edit awaits source writeback in an idle frame. Wait until the pane catches
    // up; highlightSelectionSourceIfNeeded() then computes focus against matching lines.
    if (DeferSourceFocusWhileAwaitingEdits(textEditor_, sourceFocusMode_)) {
      deferredSourceFocusScroll_ = scrollToSelection;
    }
    return;
  }

  std::vector<svg::SVGElement> focusElements = app_.selectedElements();
  if (app_.editingScope()) {
    AddUniqueElements(&focusElements, std::span<const svg::SVGElement>(&*app_.editingScope(), 1));
  }
  if (app_.focusedUse()) {
    AddUniqueElements(&focusElements, std::span<const svg::SVGElement>(&*app_.focusedUse(), 1));
  }
  sourceFocusSourceVersion_ = app_.document().document().sourceVersion();
  sourceFocusSelectionLine_ = selectedElementSourceLine();
  applySourcePartition(ComputeFocusPartition(app_.document().document(), focusElements));
  const svg::SVGElement& selected =
      app_.selectedElement() ? focusElements.front() : *app_.editingScope();
  if (scrollToSelection) {
    std::ignore = HighlightElementSource(textEditor_, selected);
  }
}

void EditorShell::clearSourceStyleDecorations(bool pending) {
  styleSourceContributions_.clear();
  styleSourceDecorationsValid_ = false;
  styleSourceDecorationDocumentGeneration_ = 0;
  styleSourceDecorationSourceVersion_ = 0;
  if (pending && app_.hasDocument() && !textEditor_.isTextChanged()) {
    textEditor_.beginSourceStyleDecorationRefresh(app_.document().documentGeneration(),
                                                  app_.document().nonTransformRevision());
  } else {
    std::ignore = textEditor_.clearSourceStyleDecorations();
  }
}

bool EditorShell::ensureStyleSourceAnnotationsReady(const std::string& documentSource,
                                                    std::uint64_t documentGeneration,
                                                    std::uint64_t sourceVersion) {
#if DONNER_THREADING_ENABLED
  if (!styleSourceAnnotationsFuture_.valid()) {
    styleSourceAnnotationPendingDocumentGeneration_ = documentGeneration;
    styleSourceAnnotationPendingSourceVersion_ = sourceVersion;
    styleSourceAnnotationsFuture_ =
        std::async(std::launch::async, [source = documentSource]() mutable {
          return ComputeDetachedStyleSourceAnnotations(std::move(source));
        });
    window_.wakeEventLoop();
    return false;
  }
  if (styleSourceAnnotationsFuture_.wait_for(std::chrono::seconds(0)) !=
      std::future_status::ready) {
    window_.wakeEventLoop();
    return false;
  }
  return true;
#else
  if (!pendingStyleSourceAnnotations_.has_value() ||
      styleSourceAnnotationPendingDocumentGeneration_ != documentGeneration ||
      styleSourceAnnotationPendingSourceVersion_ != sourceVersion) {
    styleSourceAnnotationPendingDocumentGeneration_ = documentGeneration;
    styleSourceAnnotationPendingSourceVersion_ = sourceVersion;
    pendingStyleSourceAnnotations_ = ComputeDetachedStyleSourceAnnotations(documentSource);
  }
  return true;
#endif
}

DetachedStyleSourceAnnotations EditorShell::takeReadyStyleSourceAnnotations() {
#if DONNER_THREADING_ENABLED
  return styleSourceAnnotationsFuture_.get();
#else
  UTILS_RELEASE_ASSERT(pendingStyleSourceAnnotations_.has_value());
  DetachedStyleSourceAnnotations detached = std::move(*pendingStyleSourceAnnotations_);
  pendingStyleSourceAnnotations_.reset();
  return detached;
#endif
}

void EditorShell::updateSourceStyleDecorations() {
  if (!app_.hasDocument() || textEditor_.isTextChanged() || app_.document().hasPendingMutations()) {
    clearSourceStyleDecorations(true);
    return;
  }

  const std::uint64_t documentGeneration = app_.document().documentGeneration();
  const std::uint64_t sourceVersion = app_.document().document().sourceVersion();
  if (styleSourceDecorationsValid_ &&
      styleSourceDecorationDocumentGeneration_ == documentGeneration &&
      styleSourceDecorationSourceVersion_ == sourceVersion) {
    return;
  }

  const std::string documentSource = CanonicalizeForTextEditor(app_.document().document().source());
  if (documentSource.empty() || textEditor_.getText() != documentSource) {
    clearSourceStyleDecorations(false);
    return;
  }

  // Never leave ranges and clickable chips from an older source revision in
  // the editor while its replacement annotations are being computed.
  clearSourceStyleDecorations(true);

  if (!ensureStyleSourceAnnotationsReady(documentSource, documentGeneration, sourceVersion)) {
    return;
  }
  adoptReadySourceStyleAnnotations();
}

void EditorShell::adoptReadySourceStyleAnnotations() {
  // The browser GPU owner must not wait for a renderer holding document write access.
  const auto documentAccess = app_.document().document().tryReadAccess();
  if (!documentAccess.has_value()) {
    if (!renderCoordinator_.renderWorker().isBusyWithIdleWake()) {
      window_.wakeEventLoop();
    }
    return;
  }

  const std::uint64_t documentGeneration = app_.document().documentGeneration();
  const std::uint64_t sourceVersion = app_.document().document().sourceVersion();
  DetachedStyleSourceAnnotations detached = takeReadyStyleSourceAnnotations();
  if (styleSourceAnnotationPendingDocumentGeneration_ != documentGeneration ||
      styleSourceAnnotationPendingSourceVersion_ != sourceVersion) {
    clearSourceStyleDecorations(true);
    window_.wakeEventLoop();
    return;
  }

  const std::vector<std::optional<svg::SVGElement>> resolvedElements =
      resolveAttributeWritebackTargets(app_.document().document(), detached.elementTargets);

  styleSourceContributions_.clear();
  styleSourceContributions_.reserve(detached.contributions.size());
  for (DetachedStyleSourceContribution& detachedContribution : detached.contributions) {
    StyleSourceContribution& contribution = detachedContribution.contribution;
    contribution.matchedElements.reserve(detachedContribution.matchedElementTargetIndices.size());
    for (const std::size_t targetIndex : detachedContribution.matchedElementTargetIndices) {
      if (targetIndex < resolvedElements.size() && resolvedElements[targetIndex].has_value()) {
        contribution.matchedElements.push_back(*resolvedElements[targetIndex]);
      }
    }
    styleSourceContributions_.push_back(std::move(contribution));
  }

  std::vector<TextEditor::SourceStyleDecoration> decorations;
  decorations.reserve(styleSourceContributions_.size());
  for (const StyleSourceContribution& contribution : styleSourceContributions_) {
    decorations.push_back(TextEditor::SourceStyleDecoration{
        .id = contribution.id,
        .range = contribution.sourceRange,
        .chipRange = contribution.chipRange,
        .ineffective = !contribution.effective,
        .showChip = contribution.showChip,
        .chipCount = contribution.matchedElementCount,
        .showOverflowMarker = contribution.showOverflowMarker,
        .chipKind = contribution.kind == StyleContributionKind::ReferenceResourceElement
                        ? TextEditor::SourceStyleChipKind::ReferenceCount
                        : TextEditor::SourceStyleChipKind::SelectorMatchCount,
        .tooltip = contribution.tooltip,
        .chipTooltip = contribution.chipTooltip,
        .overflowTooltip = contribution.overflowTooltip,
    });
  }

  std::ignore = textEditor_.setSourceStyleDecorations(std::move(decorations));
  styleSourceDecorationsValid_ = true;
  styleSourceDecorationDocumentGeneration_ = documentGeneration;
  styleSourceDecorationSourceVersion_ = sourceVersion;
}

void EditorShell::applySourceStyleDecorationChipClick() {
  const std::optional<std::size_t> clickedId = textEditor_.takeClickedSourceStyleChipId();
  if (!clickedId.has_value()) {
    return;
  }

  auto contributionIter =
      std::find_if(styleSourceContributions_.begin(), styleSourceContributions_.end(),
                   [clickedId](const StyleSourceContribution& contribution) {
                     return contribution.id == *clickedId;
                   });
  if (contributionIter == styleSourceContributions_.end()) {
    return;
  }
  if (contributionIter->showOverflowMarker) {
    return;
  }

  app_.setSelection(contributionIter->matchedElements);
  sourceSelectionOriginatedInText_ = true;
  sourceFocusOriginatedInStyle_ = false;
  referenceHighlightActive_ = false;
  referenceHighlightChipHovered_ = false;
  referenceHighlightSummary_ = ReferenceHighlightSummary{};
  lastReferenceHighlightSelection_.clear();
  updateSourceFocusView(/*scrollToSelection=*/false);

  if (!renderCoordinator_.renderWorker().isBusy()) {
    renderCoordinator_.refreshSelectionBoundsCache(app_);
    renderCoordinator_.requestSelectionGeometryRefresh();
  }

  window_.wakeEventLoop();
}

void EditorShell::setSourceFocusMode(bool enabled) {
  sourceFocusMode_ = enabled;
  if (sourceFocusOriginatedInStyle_) {
    if (std::optional<StyleFocus> styleFocus = styleFocusAtSourceCursor()) {
      applyStyleFocus(std::move(*styleFocus));
      window_.wakeEventLoop();
      return;
    }
  }
  updateSourceFocusView(/*scrollToSelection=*/true);
  window_.wakeEventLoop();
}

void EditorShell::toggleSourceFocusMode() {
  setSourceFocusMode(!sourceFocusMode_);
}

void EditorShell::setSourcePaneVisible(bool visible) {
  if (sourcePaneVisible_ == visible) {
    return;
  }

  sourcePaneVisible_ = visible;
  if (!sourcePaneVisible_) {
    std::ignore = textEditor_.clearHoverSourceRanges();
    if (renderCoordinator_.setSourceHoverElements({}) &&
        !renderCoordinator_.renderWorker().isBusy()) {
      renderCoordinator_.requestSelectionGeometryRefresh();
    }
  }
  window_.wakeEventLoop();
}

void EditorShell::revealSourceRange(SourceByteRange byteRange) {
  setSourcePaneVisible(true);
  if (HighlightSourceByteRange(textEditor_, byteRange)) {
    textEditor_.flashSourceRange(byteRange);
  }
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

  // Snapshot before any widget consumes input events. ImGui's IO
  // state for the frame has been populated by
  // `ImGui_ImplGlfw_NewFrame` (called in `window_.beginFrame()`
  // upstream of `runFrame`); nothing below has touched it yet.
  //
  // The viewport snapshot is the OUTCOME of any previous frame's
  // viewport mutation (pinch-zoom, keyboard zoom, pan). Capturing
  // it every frame is what lets `RnrReplayTest`'s
  // `ApplyRecordedViewport` reconstruct zoom changes during
  // playback, even for gestures (macOS trackpad pinch via
  // `PinchEventMonitor`) that bypass ImGui's input boundary and
  // therefore aren't visible to the recorder as discrete events.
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

  // Desktop and browser native pickers consume their requests before the fallback modal.
  serviceNativeDialogs();
  dialogPresenter_.render(
      [this](std::string_view path, std::string* error) { return tryOpenPath(path, error); },
      [this](std::string_view path, std::string* error) { return trySaveDialogPath(path, error); });
  renderSessionRecordingNotice();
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
    // A renderer-setting flip makes speculative warmup and any in-flight frame stale. Cancel it
    // so its completion wake can submit the forced refresh without blocking the UI on the live
    // document guard.
    renderCoordinator_.renderWorker().cancelInFlight();
  }
  switch (internal::DeferredRenderActionForState(
      app_.hasDocument(), penDragFlushedThisFrame_,
      renderCoordinator_.renderWorker().isBusyOrHasUnpolledResultWithIdleWake())) {
    case internal::DeferredRenderAction::ClearRequest: requestRenderAtEndOfFrame_ = false; break;
    case internal::DeferredRenderAction::WakeForPenDrag:
      // An actively-moving pen drag flushed new path geometry this frame. The
      // live preview already presents that geometry, so skip the async render
      // request: keeping the worker idle guarantees the next drag frame's
      // flush is never blocked behind a busy render (the source of pen-drag
      // frame stutter). The request flag stays set and fires on the first
      // frame the pointer pauses; wake the loop so that frame happens even
      // without further input.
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
      // RenderWorker's completion callback wakes the host. Posting another
      // wake here would spin the Wasm main thread at requestAnimationFrame
      // cadence for the entire worker render.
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
  // Feed the app thread's half of the byte attribution (see
  // `donner/base/MemoryAttribution.h`); the render thread publishes the
  // compositor's half from `RenderWorker::workerLoop`. The frame publisher
  // reads both and is the only writer of the page-visible stats object.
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
    // Only CPU-resident rows are measured in bytes; asking a GPU-resident row for its pixels
    // would read the texture back just to weigh it.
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
    // Accepting the worker surface can happen on a frame where the renderer still appears busy or
    // ImGui is still trickling the picker click. Keep requesting frames until renderSidebars()
    // consumes the explicit refresh obligation on an idle frame.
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
      // UI mutations can be queued while the render worker is busy. When they flush here, the
      // DOM/source panes already reflect the edit, so request a matching document render instead of
      // continuing to present stale composited textures. The welcome document is only a source/UI
      // placeholder, though: rendering it races the selected sample's first correctly fitted
      // surface and can expose the placeholder viewport between the picker and the sample.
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

  // Submit the DockSpace host that owns the canvas (central node) and the
  // right-column dockable panels, (re)building and locking the layout as needed.
  // This replaces the former manual pixel splitters and the homegrown Compositor
  // Debug float.
  renderDockSpaceHost(dockHostX, paneOriginY, dockHostWidth, paneHeight);

  // Pre-seed the viewport pane layout from the canvas central node so global
  // shortcuts (zoom-to-cursor, etc.) see the right geometry this frame;
  // renderRenderPane re-runs updatePaneLayout authoritatively from the docked
  // window's content region below.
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
  gradientRampTextures_.advancePresentationFrame();
  compositorDebugPanel_.advancePresentationFrame();
  pollAuxiliaryPreviewResult();
#ifndef __EMSCRIPTEN__
  snapshotReproFrame();
#endif
  const float frameDeltaMs = window_.lastWallClockDeltaSeconds() * 1000.0f;
  interactionController_.noteFrameDelta(frameDeltaMs);

  // Fading chrome is frame intent; it does not need another DOM geometry capture.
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
  // The canvas pane must never window-scroll: an ImGui scrollbar here would
  // scroll the in-pane overlay chrome (toolbar, perf HUD) away from the
  // canvas. Canvas scrolling is the emulated document-extent scrollbars +
  // wheel panning instead.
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
  // The left source/render splitter stays manual (its collapse/reveal behavior is
  // out of scope for docking); the right-column splitters and the Compositor
  // Debug float are now owned by the DockSpace submitted above.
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
    // The limit counts elements, non-whitespace text runs, and comments.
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

PendingClickBusyAction PendingClickBusyActionForState(bool tookFastRedrag,
                                                      bool documentWriteUnavailable) {
  if (tookFastRedrag) {
    return PendingClickBusyAction::CompleteFastRedrag;
  }

  if (documentWriteUnavailable) {
    return PendingClickBusyAction::CancelBusyRender;
  }

  return PendingClickBusyAction::RunIdleClickPath;
}

PendingClickIdleAction PendingClickIdleActionForState(bool leftMouseDown,
                                                      bool pendingClickCanStartMarquee,
                                                      bool selectHoldElapsed,
                                                      bool selectDragIntent) {
  if (!pendingClickCanStartMarquee || !leftMouseDown) {
    return PendingClickIdleAction::DispatchSlowPath;
  }

  if (selectHoldElapsed || selectDragIntent) {
    return PendingClickIdleAction::BeginMarquee;
  }

  return PendingClickIdleAction::WaitForMarqueeIntent;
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
