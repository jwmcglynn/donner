/// @file
/// Compact top bar, sidebars, source pane sync/focus/decorations, canvas chips, and context menu
/// for EditorShell.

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

namespace {}  // namespace

void EditorShell::renderLayerPanelContents() {
  const auto compositeTiles = renderCoordinator_.renderWorker().compositorCompositeTiles();
  const auto compositorState = renderCoordinator_.renderWorker().compositorState();
  const auto workerCompositorEntity = renderCoordinator_.renderWorker().workerCompositorEntity();
  const auto& viewport = interactionController_.viewport();
  const Vector2i viewportDesiredCanvas = viewport.desiredCanvasSize();
  // INVARIANT: Use the last presented canvas size while the worker may rebuild layout components.
  // Reading canvasSize() during that rebuild can crash in the registry's sparse set.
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

  // INVARIANT: Move focus only when the selected range changes, keeping the caret and scroll
  // stable for ordinary typing within it.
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
    // INVARIANT: Sample the release coordinate because move and release can arrive between frames.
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

  // INVARIANT: Worker completion owns the wake. Waking every frame can starve the browser GPU
  // owner the render needs.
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
  const std::optional<svg::SVGGraphicsElement> hit =
      app_.hitTest(documentPoint, modifiers.pixelsPerDocUnit);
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
      // INVARIANT: Keep live preview and tile suppression until the final raster of the committed
      // pen path or shape arrives. Ending them earlier exposes pre-commit pixels for a frame.
      target = selected;
    }
  }
  renderCoordinator_.setPenLivePreviewGeometry(target.has_value() ? tool->livePreviewGeometry(app_)
                                                                  : nullptr);
  renderCoordinator_.setPenLivePreviewElement(std::move(target));
}

void EditorShell::refreshAfterTextTypingFlush() {
  // INVARIANT: TextTool has already flushed the mutation. Local editing state supplies immediate
  // chrome while the next frame consumes its source deltas and new selection bounds.
  renderCoordinator_.invalidatePresentationAfterDocumentFlush(app_,
                                                              app_.document().lastFlushResult());
  updateToolLivePreviewTarget();
  renderCoordinator_.requestSelectionGeometryRefresh();
  requestRenderAtEndOfFrame_ = true;
  window_.wakeEventLoop();
}

void EditorShell::refreshAfterToolDrivenFlush() {
  // INVARIANT: TextTool flushes internally to measure wrapping. The queued-flush helper would
  // skip invalidation when no mutations remain, so refresh presentation separately.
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
  // INVARIANT: Post-flush pen and shape chrome must follow the live geometry even after
  // close-path or release. Gating it on display version leaves it a gesture behind.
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
    // INVARIANT: Leave writebacks queued while busy. The completion wake allows the idle pass;
    // requesting another frame here would spin at display rate.
    return;
  }

  documentSyncController_.applyPendingWritebacks(app_, selectTool_, textEditor_);
}

bool EditorShell::flushInteractiveDragMutationAndRequestRender() {
  const bool hasPendingMutation = app_.hasDocument() && app_.document().hasPendingMutations();
  if (!hasPendingMutation) {
    return false;
  }

  // INVARIANT: A queued render owns this version even before it acquires the document lock.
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

  // INVARIANT: Preserve the promoted presentation during transform-only flushes so no stale
  // cached raster replaces the live drag.
  renderCoordinator_.invalidatePresentationAfterDocumentFlush(app_,
                                                              app_.document().lastFlushResult());
  // INVARIANT: Let the presentation pass bind browser chrome and pixels to a completed worker
  // epoch. Capturing live resize geometry now would put chrome ahead of the raster.
  renderCoordinator_.requestSelectionGeometryRefresh();
  const bool posted = renderCoordinator_.maybeRequestRender(
      app_, selectTool_, interactionController_.viewport(), &textures_,
      /*supersedeInFlight=*/false, selectionChromeDetailForActiveTool(),
      isSelectionToolActive() && interactionController_.pendingClick().has_value());
  requestRenderAtEndOfFrame_ = !posted;
  window_.wakeEventLoop();
  return true;
}

double EditorShell::pointerHitTestScale() const {
  // INVARIANT: Increase only the touch hit region. Changing the visual scale would enlarge
  // the same handles on touch displays.
  return interactionController_.viewport().pixelsPerDocUnit() /
         (adaptiveUiLayout_.compactTouch() ? 2.0 : 1.0);
}

void EditorShell::openRenderPaneContextMenu(const Vector2d& documentPoint) {
  renderContextMenuDocumentPoint_ = documentPoint;
  renderContextMenuHitElement_.reset();

  if (app_.hasDocument() && !renderCoordinator_.renderWorker().isBusy()) {
    if (std::optional<svg::SVGGraphicsElement> hit =
            app_.hitTest(documentPoint, pointerHitTestScale())) {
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
    // INVARIANT: Keep the focus partition aligned with the pane's current text until pending
    // writeback reaches it. Recomputing focus now can fold the wrong source lines.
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

  // INVARIANT: Clear old revision ranges and chips until their replacement is ready. Clicks must
  // not use offsets from a prior source version.
  clearSourceStyleDecorations(true);

  if (!ensureStyleSourceAnnotationsReady(documentSource, documentGeneration, sourceVersion)) {
    return;
  }
  adoptReadySourceStyleAnnotations();
}

void EditorShell::adoptReadySourceStyleAnnotations() {
  // INVARIANT: The browser GPU owner cannot wait on the render worker under document access.
  // The worker can need the owner for GPU progress.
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

}  // namespace donner::editor
