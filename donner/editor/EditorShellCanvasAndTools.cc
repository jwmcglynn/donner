/// @file
/// Tool palette, eyedropper, canvas pointer/drag interaction, editing focus, and scrollbars for
/// EditorShell.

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

}  // namespace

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
      // INVARIANT: While style is invalidated, use the same toolbar snapshot for input as for
      // drawing. Otherwise a second click can fall through the visible bar.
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
    // INVARIANT: A read guard cannot recompute styles. Keep the prior toolbar snapshot until the
    // renderer supplies the missing style.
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

  // INVARIANT: Keep previews outside the font atlas; modifying it after upload invalidates its
  // texture.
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

  // INVARIANT: Finish all conversions before editing the authored tree to avoid partial conversion.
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

  // INVARIANT: Insert a detached replacement under one structural budget check before removing
  // its source text. A failed insertion must leave the source element intact.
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

  app_.recordDocumentSourceUndoOnNextFlush("Convert text to outlines", document.svgElement(),
                                           sourceBefore);
  app_.selectReplacementsAfterNextFlush(std::move(selectionReplacements));
}

void EditorShell::requestRenderForAcceptedSourceEdit(std::uint64_t documentVersionBeforeTextSync) {
  // INVARIANT: Direct source edits bypass the queued mutation flush and need their own render
  // request. The error of a refused change says nothing about the edits before it.
  if (app_.document().currentFrameVersion() != documentVersionBeforeTextSync &&
      (!app_.document().lastParseError().has_value() ||
       documentSyncController_.hasRefusedSourceText())) {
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
  // INVARIANT: Use edit-remapped diagnostic ranges for clicks and highlights. The controller's
  // ranges belong to the old parse revision after a source edit.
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
  const double top = std::max(pane.topLeft.y + kCanvasFitMarginPx,
                              palette.bottomRight.y + kCanvasFitToolPaletteGapPx);
  Vector2d bottomRight = pane.bottomRight - Vector2d(kCanvasFitMarginPx, kCanvasFitMarginPx);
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
    // INVARIANT: Reuse the captured element identity while the worker can rebuild the registry.
    // Resolving its anchor would read registry state concurrently.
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

void EditorShell::finishPenDraftBeforeEditingFocusChange() {
  if (penTool_.finishDraft(app_)) {
    flushQueuedMutationAndRefreshOverlay();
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
  // INVARIANT: Reuse paint snapshots during gestures and Preview to avoid worker-owned DOM reads.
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
    // INVARIANT: Queued edits make the current paint classification stale.
    std::string sourceBefore(app_.document().document().source());
    if (app_.setStylePropertyOnSelection(fill ? "fill" : "stroke", "none")) {
      app_.recordDocumentSourceUndoOnNextFlush(std::move(label), app_.selectedElements().front(),
                                               std::move(sourceBefore),
                                               /*preserveSelection=*/true);
      flushQueuedMutationAndRefreshOverlay();
    }
    return true;
  }
  // INVARIANT: The paint editor checks for pins and remaining users before deleting a gradient.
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
  // INVARIANT: Worker busy state gates mutation, so it must not flicker persistent toolbar chrome.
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
    // INVARIANT: Closing mid-gesture must finish the open undo gesture.
    if (paintPopup_.continuousEditOpen() || paintPopup_.continuousEditDropped() ||
        paintPopup_.draggingStop()) {
      endPaintPopupGestures();
    }
    // INVARIANT: Deferred edits belong to this popup and must not replay when it reopens.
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
    // INVARIANT: Preserve contrast with the tool glyph by using a translucent selection fill.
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
  // INVARIANT: Preserve both SVG icon tones for contrast on every button background.
  return [this](std::uint64_t stableId, const EmbeddedSvgIconRaster& raster) -> ToolbarIconTexture {
    const RegisteredEmbeddedIcon icon =
        RegisterEmbeddedIconRaster(toolbarIconTextures_, stableId, raster);
    registerSessionUiTexture(stableId, icon.texture);
    return ToolbarIconTexture{
        .texture = icon.texture,
        .uvTopLeft = icon.uvTopLeft,
        .uvBottomRight = icon.uvBottomRight,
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
  const double pixelsPerDocUnit = pendingClick.modifiers.pixelsPerDocUnit;
  return !pendingClick.modifiers.doubleClick &&
         !selectTool_.clickHitsCurrentSelection(app_, pendingClick.documentPoint,
                                                pixelsPerDocUnit) &&
         !selectTool_.clickHitsImmediatelySelectableElement(app_, pendingClick.documentPoint,
                                                            pixelsPerDocUnit);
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
    // INVARIANT: A held drag of selected artwork keeps priority over broader later-painted bounds.
    // An un-moved click still reaches normal hit testing.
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
    // INVARIANT: The text tool has already flushed this released gesture, so its presentation
    // needs a direct refresh instead of waiting for queued mutations.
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
      // INVARIANT: Early hit testing can select a background element before a marquee starts.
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

void EditorShell::updateRenderPaneTextPointer(bool spaceHeld) {
  const auto screenToDocument = [this](const ImVec2& screenPoint) -> Vector2d {
    return interactionController_.viewport().screenToDocument(
        Vector2d(screenPoint.x, screenPoint.y));
  };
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

  if (textToolActive && textTool_.isDraggingBox()) {
    renderCoordinator_.setTextEditingChrome(std::nullopt);
    renderCoordinator_.setTextBoxDragPreview(
        TextBoxDragPreviewFromTool(textTool_.dragPreviewChrome()));
  } else if (textToolActive && textTool_.isEditing()) {
    if (const auto textChrome = textTool_.editingChrome(app_); textChrome.has_value()) {
      // INVARIANT: Caret blink and point-frame fade use timed overlay wakes without a content
      // render.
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

namespace {

ImVec2 ToImVec(const Vector2d& point) {
  return ImVec2(static_cast<float>(point.x), static_cast<float>(point.y));
}

Box2d ScreenBox(const ViewportState& viewport, const Box2d& box) {
  return Box2d(viewport.documentToScreen(box.topLeft), viewport.documentToScreen(box.bottomRight));
}

}  // namespace

namespace internal {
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

}  // namespace internal

namespace {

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
  // INVARIANT: Fill the complement of the union so overlap does not dim highlighted instances.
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
  const auto hits = app_.xrayHits(point, pointerHitTestScale());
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
    // INVARIANT: Keep the press buffered. Worker completion wakes document access.
    return true;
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
  // INVARIANT: Combine selection with stationary geometry from the same presented frame.
  // Reading live group geometry can race the renderer and mix frame versions.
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
  if (back && exitEditingScope()) {
    window_.wakeEventLoop();
  }
}

bool EditorShell::exitEditingScope() {
  if (!app_.editingScope().has_value()) {
    return false;
  }
  finishPenDraftBeforeEditingFocusChange();
  return app_.exitGroupEdit();
}

bool EditorShell::renderCanvasZoomMenu(const Box2d& controlRect) {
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
    // INVARIANT: Schedule the menu's closing frame even when no further input wakes the host.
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
    return;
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

}  // namespace donner::editor
