/// @file
/// Document loading, saving, export, dialogs, session recording, and sample picker for EditorShell.

#define IMGUI_DEFINE_MATH_OPERATORS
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

#include "donner/editor/EditorShell.h"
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
using namespace internal;

namespace {
SamplePickerThumbnail PresentSampleThumbnail(const GlTextureCache::ThumbnailTextureView& texture,
                                             Vector2i dimensions) {
  return SamplePickerThumbnail{
      .texture = texture.texture,
      .uvBottomRight = texture.uvBottomRight,
      .aspectRatio = dimensions.y > 0
                         ? static_cast<float>(dimensions.x) / static_cast<float>(dimensions.y)
                         : 1.0f,
  };
}

}  // namespace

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
  // INVARIANT: Cancel obsolete work on the click frame so the next UI frame can acquire the DOM
  // at the worker's next traversal cancellation point.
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
  // INVARIANT: Cancel obsolete work on the click frame so the selected sample can acquire the DOM
  // at the worker's next traversal cancellation point.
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
  // INVARIANT: Detach the installed draw callback before releasing its old presentation resources.
  window_.setWgpuDirectRenderCallback({});
#endif
  // INVARIANT: A previous render can still publish after releasing the DOM. Drop its result
  // so it cannot cover the replacement.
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
  // INVARIANT: Detach the installed draw callback before releasing its old presentation resources.
  window_.setWgpuDirectRenderCallback({});
#endif
  // INVARIANT: A previous render can still publish after releasing the DOM. Drop its result
  // so it cannot cover the replacement.
  renderCoordinator_.renderWorker().cancelInFlight();
  std::string error;
  const auto sampleSource = sample->source.lease();
  if (tryLoadSource(sampleSource.text(), std::nullopt, &error)) {
    activeSampleId_ = sampleId;
    // INVARIANT: Arm the test barrier after cancellation so it can hold only the new sample's
    // result.
    RenderWorker::armRequestedCompletionBarrierForTesting();
#ifdef __EMSCRIPTEN__
    PublishActiveSampleId(activeSampleId_.c_str());
#endif
    samplePresentationPending_ = true;
    showSamplePicker_ = true;
    // INVARIANT: The sample click follows layout. Its first raster must wait for the next layout
    // to fit the new viewBox.
    requestRenderAtEndOfFrame_ = false;
  } else {
    showSamplePicker_ = true;
    std::fprintf(stderr, "[editor] failed to load built-in sample %s: %s\n", sampleId.c_str(),
                 error.c_str());
  }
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
  // INVARIANT: Clear sample identity when the file obtains a backing path so the picker and
  // published active sample cannot display its old catalog identity.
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
  const Vector2d paneOrigin = viewport.paneOrigin;
  const Vector2d paneSize = viewport.paneSize;
  const Recti renderPaneRect(Vector2i(static_cast<int>(std::lround(paneOrigin.x)),
                                      static_cast<int>(std::lround(paneOrigin.y))),
                             Vector2i(static_cast<int>(std::lround(paneOrigin.x + paneSize.x)),
                                      static_cast<int>(std::lround(paneOrigin.y + paneSize.y))));

  ViewportExportOptions options;
  options.transparentBackground = true;
  options.includeSelectionOverlay = saveTarget_ == SaveTarget::ViewportWithOverlay;

  // INVARIANT: Snapshot selection chrome at export so the exported viewport reflects the current
  // selection instead of the previous frame's overlay.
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

namespace internal {

bool TransportButton(const char* id, TransportIcon icon, const char* tooltip, bool enabled) {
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

}  // namespace internal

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

std::optional<float> EditorShell::nextPasteErrorWake() const {
  if (app_.pasteError().empty()) {
    return std::nullopt;
  }
  // The message waits while another popup is open, and is drawn from its second frame on.
  const bool canOpen = !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
  return canOpen || pasteErrorAppearing_ ? std::optional(0.0f) : std::nullopt;
}

void EditorShell::renderPasteError() {
  constexpr const char* kPasteErrorPopup = "Paste Failed";
  constexpr float kPasteErrorTextWidth = 360.0f;
  // Opening a popup closes the one that is open, so wait for other dialogs.
  if (!app_.pasteError().empty() && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
    ImGui::OpenPopup(kPasteErrorPopup);
  }
  ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImGui::GetMainViewport()->WorkSize);
  pasteErrorAppearing_ = false;
  if (!ImGui::BeginPopupModal(kPasteErrorPopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    return;
  }
  pasteErrorAppearing_ = ImGui::IsWindowAppearing();
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + kPasteErrorTextWidth);
  ImGui::TextUnformatted(app_.pasteError().c_str());
  if (app_.canUndo()) {
    ImGui::TextUnformatted(
        "If you cut these shapes from this document, Undo can bring them back, after any later "
        "edits.");
  }
  ImGui::PopTextWrapPos();
  const bool confirmed = ImGui::Button("OK");
  ImGui::SetItemDefaultFocus();
  if (confirmed || app_.pasteError().empty()) {
    app_.clearPasteError();
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndPopup();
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
    // INVARIANT: Leave the request queued for the in-editor fallback modal.
    return;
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

  // INVARIANT: Native title bars own the dirty marker and proxy icon. Duplicating them in the
  // title string misrepresents the platform's document state.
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
  // INVARIANT: Compare the difference between counters to distinguish authored edits from
  // resource adoption, which increments both.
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
  // INVARIANT: Retest the retained-font budget after DOM edits because they can free capacity
  // without any resource transport wake.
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
                        (!result.bitmap.empty() || result.textureSnapshot != nullptr);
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
      sampleThumbnailTextureSnapshots_[index] = std::move(result.textureSnapshot);
      sampleThumbnailReady_[index] = false;
      // The card draws before this poll, so the payload waits for the next frame's registration.
      sampleThumbnailRegistrationPending_[index] = true;
      sampleThumbnailRegistrationFailed_[index] = false;
      samplePreviewIdentities_.insertOrAssign(
          index, PreviewFontIdentity{.resourceRevision = result.fontResourceRevision,
                                     .dependencies = std::move(result.fontDependencies)});
    } else if (index < sampleThumbnailRegistrationFailed_.size()) {
      sampleThumbnailRegistrationPending_[index] = false;
      sampleThumbnailRegistrationFailed_[index] = true;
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
    sampleThumbnailTextureSnapshots_[entry.first].reset();
    sampleThumbnailViews_[entry.first] = {};
    sampleThumbnailReady_[entry.first] = false;
    sampleThumbnailRegistrationPending_[entry.first] = false;
    sampleThumbnailRegistrationFailed_[entry.first] = false;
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
    if (window_.inputEventsConsumedThisFrame()) {
      // INVARIANT: An input frame submits no sample preview but leaves submitted work running (a
      // foreground render preempts it); the retry wake brings a quiet frame once input stops.
      sampleThumbnailRetryPending_ = !sampleThumbnailLaneDrained(SampleThumbnailRenderStats{});
      return;
    }
    ensureSampleThumbnails();
  } else if (!showSamplePicker_) {
    advanceFontPreviewGeneration();
  }
}

namespace {

template <typename Eligible>
std::optional<std::size_t> ReadySampleThumbnail(std::span<const EditorSample> samples,
                                                EditorSamplePreviewWork work,
                                                const Eligible& eligible,
                                                VectorSet<std::size_t>& finished,
                                                std::vector<bool>& failed) {
  for (std::size_t index = 0; index < samples.size(); ++index) {
    if (!eligible(index) || samples[index].previewWork != work) {
      continue;
    }
    if (samples[index].source.resource.failed()) {
      finished.insert(index);
      if (index < failed.size()) {
        failed[index] = true;
      }
    } else if (samples[index].source.resource.ready()) {
      return index;
    }
  }
  return std::nullopt;
}

struct SampleThumbnailResourceAdmission {
  bool requested = false;
  std::optional<std::size_t> ready;
};

template <typename Eligible>
SampleThumbnailResourceAdmission RequestOneSampleThumbnail(std::span<const EditorSample> samples,
                                                           EditorSamplePreviewWork work,
                                                           const Eligible& eligible,
                                                           VectorSet<std::size_t>& requested) {
  for (std::size_t index = 0; index < samples.size(); ++index) {
    if (!eligible(index) || samples[index].previewWork != work || requested.contains(index)) {
      continue;
    }
    requested.insert(index);
    return {true, samples[index].source.request() ? std::optional(index) : std::nullopt};
  }
  return {};
}

}  // namespace

std::optional<std::size_t> EditorShell::nextEligibleSampleThumbnail(
    std::span<const EditorSample> samples) {
  sampleThumbnailRetryPending_ = false;
  const auto eligible = [&](std::size_t index) {
    return visibleSamplePreviewIndices_.contains(index) &&
           !finishedSamplePreviewIndices_.contains(index) &&
           !waitingSamplePreviews_.contains(index);
  };
  if (const auto ordinary =
          ReadySampleThumbnail(samples, EditorSamplePreviewWork::Ordinary, eligible,
                               finishedSamplePreviewIndices_, sampleThumbnailRegistrationFailed_)) {
    return ordinary;
  }
  const SampleThumbnailResourceAdmission ordinary = RequestOneSampleThumbnail(
      samples, EditorSamplePreviewWork::Ordinary, eligible, sampleThumbnailSourceRequests_);
  if (ordinary.requested) {
    sampleThumbnailRetryPending_ = !ordinary.ready.has_value();
    return ordinary.ready;
  }
  if (const auto filtered =
          ReadySampleThumbnail(samples, EditorSamplePreviewWork::FilterHeavy, eligible,
                               finishedSamplePreviewIndices_, sampleThumbnailRegistrationFailed_)) {
    return filtered;
  }
  const SampleThumbnailResourceAdmission filtered = RequestOneSampleThumbnail(
      samples, EditorSamplePreviewWork::FilterHeavy, eligible, sampleThumbnailSourceRequests_);
  sampleThumbnailRetryPending_ = filtered.requested && !filtered.ready.has_value();
  return filtered.ready;
}

void EditorShell::initializeSampleThumbnailSlots(std::size_t sampleCount) {
  if (!sampleThumbnailBitmaps_.empty()) {
    return;
  }
  sampleThumbnailBitmaps_.resize(sampleCount);
  sampleThumbnailTextureSnapshots_.resize(sampleCount);
  sampleThumbnailViews_.resize(sampleCount);
  sampleThumbnailReady_.resize(sampleCount);
  sampleThumbnailRegistrationPending_.resize(sampleCount);
  sampleThumbnailRegistrationFailed_.resize(sampleCount);
}

bool EditorShell::sampleThumbnailPresentationPending() {
#ifdef DONNER_EDITOR_WGPU
  if (sampleThumbnailPresentationAdmission_.has_value()) {
    if (window_.completedPresentationAdmissionSequence() < *sampleThumbnailPresentationAdmission_) {
      // The admission wake brings the next frame; a timer would only spin while frames stall.
      sampleThumbnailRetryPending_ = false;
      return true;
    }
    sampleThumbnailPresentationAdmission_.reset();
  }
#endif
  const bool registrationPending =
      std::ranges::any_of(visibleSamplePreviewIndices_, [this](std::size_t index) {
        return index < sampleThumbnailRegistrationPending_.size() &&
               sampleThumbnailRegistrationPending_[index];
      });
  sampleThumbnailRetryPending_ |= registrationPending;
  return registrationPending;
}

SampleThumbnailRenderRequest EditorShell::makeSampleThumbnailRequest(const EditorSample& sample,
                                                                     std::size_t index) {
  const auto store = fontCatalog_.encodedStore();
  const ResourceLease source = sample.source.lease();
  SampleThumbnailRenderRequest request{
      .key = index,
      .taskGeneration = previewTaskGeneration_,
      .fontWakeRevision = store ? store->wakeRevision() : 0,
      .source = std::string(source.text()),
      .dimensions = Vector2i(192, 120),
#ifdef DONNER_EDITOR_WGPU
      .requireTextureSnapshot = true,
      .captureTextureSnapshotForTesting = captureSampleThumbnailPixelsForTesting_,
#endif
  };
#ifndef __EMSCRIPTEN__
  request.nativeRenderer = &renderCoordinator_.renderer();
#endif
  return request;
}

void EditorShell::ensureSampleThumbnails() {
  const std::span<const EditorSample> samples = GetEditorSampleCatalog();
  initializeSampleThumbnailSlots(samples.size());
  pollAuxiliaryPreviewResult();
  if (sampleThumbnailPresentationPending()) {
    publishSampleThumbnailStats();
    return;
  }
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
#ifdef DONNER_EDITOR_WGPU
  if (!HasUiTextureRegistry()) {
    sampleThumbnailRetryPending_ = true;
    publishSampleThumbnailStats();
    return;
  }
#endif
  const auto next = nextEligibleSampleThumbnail(samples);
  if (!next) {
    publishSampleThumbnailStats();
    return;
  }
  SampleThumbnailRenderRequest request = makeSampleThumbnailRequest(samples[*next], *next);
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
  sampleThumbnailPresentationAdmission_.reset();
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

Vector2i EditorShell::sampleThumbnailDimensions(std::size_t index) const {
  if (sampleThumbnailTextureSnapshots_[index] != nullptr) {
    return sampleThumbnailTextureSnapshots_[index]->dimensions();
  }
  return sampleThumbnailBitmaps_[index].has_value() ? sampleThumbnailBitmaps_[index]->dimensions
                                                    : Vector2i::Zero();
}

SamplePickerThumbnail EditorShell::sampleThumbnailForCard(std::size_t index) {
  return sampleThumbnailForCard(index, sampleThumbnailRegistrationAvailableForCurrentFrame());
}

bool& EditorShell::sampleThumbnailRegistrationAvailableForCurrentFrame() {
  const int frame = ImGui::GetFrameCount();
  if (sampleThumbnailRegistrationFrame_ != frame) {
    sampleThumbnailRegistrationFrame_ = frame;
#ifdef DONNER_EDITOR_WGPU
    sampleThumbnailRegistrationAvailable_ =
        !sampleThumbnailPresentationAdmission_.has_value() ||
        window_.completedPresentationAdmissionSequence() >= *sampleThumbnailPresentationAdmission_;
#else
    sampleThumbnailRegistrationAvailable_ = true;
#endif
  }
  return sampleThumbnailRegistrationAvailable_;
}

bool EditorShell::sampleThumbnailIndexValid(std::size_t index) const {
  return index < sampleThumbnailBitmaps_.size() &&
         index < sampleThumbnailTextureSnapshots_.size() && index < sampleThumbnailViews_.size();
}

bool EditorShell::sampleThumbnailHasPayload(std::size_t index) const {
  return sampleThumbnailTextureSnapshots_[index] != nullptr ||
         sampleThumbnailBitmaps_[index].has_value();
}

bool EditorShell::sampleThumbnailRegistrationSettled(std::size_t index,
                                                     bool snapshotNeedsRegistration) const {
  return (sampleThumbnailReady_[index] || sampleThumbnailRegistrationFailed_[index]) &&
         !snapshotNeedsRegistration;
}

bool EditorShell::sampleThumbnailContentNeedsRegistration(std::size_t index,
                                                          bool snapshotNeedsRegistration) const {
  return snapshotNeedsRegistration ||
         (sampleThumbnailHasPayload(index) && !sampleThumbnailReady_[index] &&
          !sampleThumbnailRegistrationFailed_[index]);
}

void EditorShell::deferSampleThumbnailRegistration(std::size_t index) {
  sampleThumbnailViews_[index] = {};
  sampleThumbnailReady_[index] = false;
  sampleThumbnailRegistrationPending_[index] = true;
  sampleThumbnailRegistrationFailed_[index] = false;
}

void EditorShell::resetSampleThumbnailRegistration(std::size_t index) {
  sampleThumbnailViews_[index] = {};
  sampleThumbnailReady_[index] = false;
  sampleThumbnailRegistrationPending_[index] = false;
  sampleThumbnailRegistrationFailed_[index] = false;
}

GlTextureCache::ThumbnailTextureView EditorShell::registerSampleThumbnailContent(
    std::size_t index, std::uint64_t thumbnailKey) {
  if (sampleThumbnailTextureSnapshots_[index] != nullptr) {
    return sampleThumbnailTextures_.retainThumbnailTextureSnapshot(
        thumbnailKey, sampleThumbnailTextureSnapshots_[index]);
  }
  if (sampleThumbnailBitmaps_[index].has_value()) {
    return sampleThumbnailTextures_.uploadThumbnail(thumbnailKey, *sampleThumbnailBitmaps_[index]);
  }
  return {};
}

void EditorShell::applySampleThumbnailRegistration(
    std::size_t index, const GlTextureCache::ThumbnailTextureView& texture) {
  sampleThumbnailViews_[index] = texture;
  sampleThumbnailRegistrationPending_[index] = texture.registrationPending;
  sampleThumbnailRegistrationFailed_[index] = texture.registrationFailed;
  if (texture.contentAccepted) {
    sampleThumbnailReady_[index] = true;
    sampleThumbnailRegistrationPending_[index] = false;
#ifdef DONNER_EDITOR_WGPU
    // Only the GPU presentation path admits and completes submission fences.
    sampleThumbnailPresentationAdmission_ = window_.presentationAdmissionSequence() + 1u;
    window_.requestWakeAfterPresentationAdmission(*sampleThumbnailPresentationAdmission_);
#endif
  }
}

SamplePickerThumbnail EditorShell::sampleThumbnailForCard(std::size_t index,
                                                          bool& registrationAvailable) {
  if (!sampleThumbnailIndexValid(index)) {
    return {};
  }
  constexpr std::uint64_t kSampleThumbnailKeyBase = 0x53414d5000000000ULL;
  const std::uint64_t thumbnailKey = kSampleThumbnailKeyBase + index;
  const bool snapshotNeedsRegistration =
      sampleThumbnailTextures_.thumbnailTextureSnapshotNeedsRegistration(
          thumbnailKey, sampleThumbnailTextureSnapshots_[index]);
  const Vector2i dimensions = sampleThumbnailDimensions(index);
  if (sampleThumbnailRegistrationSettled(index, snapshotNeedsRegistration)) {
    return PresentSampleThumbnail(sampleThumbnailViews_[index], dimensions);
  }
  const bool contentNeedsRegistration =
      sampleThumbnailContentNeedsRegistration(index, snapshotNeedsRegistration);
  if (contentNeedsRegistration && !registrationAvailable) {
    deferSampleThumbnailRegistration(index);
    return {};
  }
  if (contentNeedsRegistration) {
    registrationAvailable = false;
  }
  if (snapshotNeedsRegistration) {
    resetSampleThumbnailRegistration(index);
  }

  const GlTextureCache::ThumbnailTextureView texture =
      registerSampleThumbnailContent(index, thumbnailKey);
  applySampleThumbnailRegistration(index, texture);
  return PresentSampleThumbnail(texture, dimensions);
}

}  // namespace donner::editor
