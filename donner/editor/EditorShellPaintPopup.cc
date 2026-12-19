/// @file
/// The fill and stroke popup of the toolbar paint widget: the paint type row, the solid color
/// picker, the gradient ramp with its stops and options, and read-only paint. Edits go through
/// `PaintPopupController`, which drives the paint editing operations.

#define IMGUI_DEFINE_MATH_OPERATORS
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "donner/editor/EditorShell.h"
#include "donner/editor/EditorShellInternal.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/ToolbarIconSet.h"

namespace donner::editor {
namespace {

using internal::kGradientRampHeight;
using internal::kGradientRampWidth;
using internal::kGradientStopBandHeight;
using internal::kPaintTypeButtonSize;
using internal::ToolbarPaintSlotState;
using internal::ToolbarPaintState;

/// One button of the paint type row.
struct PaintTypeButton {
  ToolbarIcon icon;     ///< Button icon.
  PaintKind kind;       ///< Paint type it selects.
  const char* id;       ///< ImGui id.
  const char* tooltip;  ///< Hover text.
};

constexpr std::array<PaintTypeButton, 4> kPaintTypeButtons = {{
    {ToolbarIcon::PaintNone, PaintKind::None, "##paint_type_none", "None (/)"},
    {ToolbarIcon::PaintSolid, PaintKind::Solid, "##paint_type_solid", "Solid color"},
    {ToolbarIcon::PaintLinear, PaintKind::LinearGradient, "##paint_type_linear", "Linear gradient"},
    {ToolbarIcon::PaintRadial, PaintKind::RadialGradient, "##paint_type_radial", "Radial gradient"},
}};

constexpr std::array<const char*, 3> kSpreadMethodNames = {"Pad", "Reflect", "Repeat"};

/// Half width of a stop marker, in logical pixels; a press this close to a marker grabs it.
constexpr float kStopMarkerHalfWidth = 5.0f;

/// Most popup edits kept while the renderer owns the document. A busy period lasts a few frames,
/// so overflow is refused instead of silently discarding a distinct value.
constexpr std::size_t kMaxDeferredPaintPopupEdits = 16;
/// Popup notice for edits the popup could not apply.
constexpr const char* kPaintEditsNotAppliedNotice =
    "Some edits were not applied while the canvas was busy. Try again.";

/// Generation of the loaded document, or 0 with none.
std::uint64_t LoadedDocumentGeneration(const EditorApp& app) {
  return app.hasDocument() ? app.document().documentGeneration() : 0;
}

PaintProperty PropertyFor(bool fill) {
  return fill ? PaintProperty::Fill : PaintProperty::Stroke;
}

ImU32 OpaqueColor(const css::RGBA& color) {
  return IM_COL32(color.r, color.g, color.b, 255);
}

/// The stop whose marker is nearest to @p x, if one is within grabbing distance.
std::optional<std::size_t> StopMarkerAt(std::span<const GradientStopDescription> stops,
                                        float rampLeft, float x) {
  std::optional<std::size_t> nearest;
  float nearestDistance = kStopMarkerHalfWidth + 1.0f;
  for (std::size_t index = 0; index < stops.size(); ++index) {
    const float markerX = rampLeft + static_cast<float>(stops[index].offset) * kGradientRampWidth;
    const float distance = std::abs(markerX - x);
    // Ties go to the later stop, which is drawn on top.
    if (distance <= nearestDistance) {
      nearest = index;
      nearestDistance = distance;
    }
  }
  return nearest;
}

/// Key of a ramp preview: its SVG source at its raster size.
std::uint64_t RampPreviewKey(std::string_view source, const Vector2i& dimensions) {
  const std::uint64_t sourceHash = std::hash<std::string_view>{}(source);
  return sourceHash ^ (static_cast<std::uint64_t>(dimensions.x) << 40) ^
         (static_cast<std::uint64_t>(dimensions.y) << 20);
}

/// Paint type the popup shows: the selection's, or for new elements none or solid.
PaintKind ShownPaintKind(bool hasSelection, PaintKind selectionKind, bool slotIsNone) {
  if (hasSelection) {
    return selectionKind;
  }
  return slotIsNone ? PaintKind::None : PaintKind::Solid;
}

/// Draw one paint type button, lit when it names the shown paint type.
/// @return True when the button was pressed.
bool DrawPaintTypeButton(const PaintTypeButton& button, bool enabled, bool lit, const char* tooltip,
                         const ToolbarIconTextureProvider& icons) {
  const EditorTheme& theme = EditorTheme::Active();
  ImGui::BeginDisabled(!enabled);
  if (lit) {
    ImVec4 fill = ImGui::ColorConvertU32ToFloat4(theme.accentDefault);
    fill.w = theme.selectionFillAlpha;
    ImGui::PushStyleColor(ImGuiCol_Button, fill);
  }
  const bool pressed = ImGui::Button(button.id, ImVec2(kPaintTypeButtonSize, kPaintTypeButtonSize));
  DrawToolbarIcon(button.icon, ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                  enabled ? theme.textPrimary : theme.textDisabled, icons);
  if (lit) {
    ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                        theme.accentDefault, theme.radiusControl, 0, 1.5f);
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
    ImGui::SetTooltip("%s", tooltip);
  }
  ImGui::EndDisabled();
  return pressed;
}

/// Whether the pointer moved this frame.
bool PointerMoved() {
  const ImVec2 delta = ImGui::GetIO().MouseDelta;
  return delta.x != 0.0f || delta.y != 0.0f;
}

/// Whether @p mouseY is far enough above or below @p ramp to remove the dragged stop on release.
bool DetachedFromRamp(float mouseY, const Box2d& ramp) {
  return mouseY > ramp.bottomRight.y + kGradientStopDetachDistance ||
         mouseY < ramp.topLeft.y - kGradientStopDetachDistance;
}

}  // namespace

bool EditorShell::renderToolbarPaintPopup(PaintTarget target, const ToolbarPaintSlotState& slot) {
  if (!ImGui::BeginPopup(target == PaintTarget::Fill ? "##fill_color_picker"
                                                     : "##stroke_color_picker")) {
    return false;
  }
  refreshPaintPopup(target);
  paintPopup_.releaseDroppedControl(ImGui::GetActiveID());
  renderPaintTypeRow(target, slot);
  const PaintKind kind = ShownPaintKind(app_.hasSelection(), paintPopup_.kind(), slot.isNone);
  switch (kind) {
    case PaintKind::None:
    case PaintKind::Solid: renderSolidPaintPicker(target, slot); break;
    case PaintKind::LinearGradient:
    case PaintKind::RadialGradient:
      if (!paintPopup_.gradientEditable()) {
        // The selected objects show different gradients, which share no stops.
        ImGui::TextDisabled("Mixed");
        break;
      }
      renderGradientRamp();
      renderGradientStopControls();
      renderGradientOptions();
      break;
    case PaintKind::Mixed: ImGui::TextDisabled("Mixed"); break;
    case PaintKind::ReadOnly: renderReadOnlyPaint(); break;
  }
  if (!paintPopupNotice_.empty()) {
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + kGradientRampWidth);
    ImGui::TextUnformatted(paintPopupNotice_.c_str());
    ImGui::PopTextWrapPos();
  }
  ImGui::EndPopup();
  return true;
}

void EditorShell::refreshPaintPopup(PaintTarget target) {
  PaintPopupReadKey key{.selection = app_.selectedElements(), .target = target};
  if (app_.hasDocument()) {
    key.documentGeneration = app_.document().documentGeneration();
    key.frameVersion = app_.document().currentFrameVersion();
  }
  // While the renderer owns the document, keep the last read; the next idle frame re-reads.
  if (paintPopupReadKey_ == key || !paintPopupCanReadDocument()) {
    return;
  }
  paintPopup_.refresh(app_, PropertyFor(target == PaintTarget::Fill));
  paintPopupReadKey_ = std::move(key);
}

void EditorShell::renderPaintTypeRow(PaintTarget target, const ToolbarPaintSlotState& slot) {
  const bool hasSelection = app_.hasSelection();
  const PaintKind shown = ShownPaintKind(hasSelection, paintPopup_.kind(), slot.isNone);
  const ToolbarIconTextureProvider icons = toolbarIconTextureProvider();
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
  for (const PaintTypeButton& button : kPaintTypeButtons) {
    if (&button != &kPaintTypeButtons.front()) {
      ImGui::SameLine();
    }
    // Gradients need an object to span; new elements take only solid paint.
    const bool gradient =
        button.kind == PaintKind::LinearGradient || button.kind == PaintKind::RadialGradient;
    const bool enabled = shown != PaintKind::ReadOnly && (hasSelection || !gradient);
    const bool lit = shown == button.kind;
    const char* tooltip =
        enabled || !gradient ? button.tooltip : "Select an object to use a gradient";
    if (DrawPaintTypeButton(button, enabled, lit, tooltip, icons) && !lit) {
      runPaintPopupEdit([this, target, kind = button.kind] { applyPaintType(target, kind); });
    }
  }
  ImGui::PopStyleVar();
}

void EditorShell::applyPaintType(PaintTarget target, PaintKind kind) {
  if (kind == PaintKind::None) {
    setActivePaintNone();
    paintPopupReadKey_.reset();
    return;
  }
  if (!app_.hasSelection()) {
    // New elements take the swatch color, or black when the paint was none.
    const css::RGBA color = toolbarPaintSnapshot_ != nullptr
                                ? (target == PaintTarget::Fill ? toolbarPaintSnapshot_->fill
                                                               : toolbarPaintSnapshot_->stroke)
                                      .color
                                : css::RGBA::RGB(0, 0, 0);
    applyPaintColor(target, color, /*recordUndo=*/false);
    return;
  }
  if (paintPopup_.setPaintType(app_, kind) == PaintEditResult::Applied) {
    flushPaintPopupEdit();
  }
}

void EditorShell::renderSolidPaintPicker(PaintTarget target, const ToolbarPaintSlotState& slot) {
  const bool fill = target == PaintTarget::Fill;
  if (ImGui::Button(fill ? "Pick from document##fill" : "Pick from document##stroke")) {
    ImGui::CloseCurrentPopup();
    armEyedropper(target);
  }
  float pickerColor[4] = {
      internal::ColorChannelToFloat(slot.color.r),
      internal::ColorChannelToFloat(slot.color.g),
      internal::ColorChannelToFloat(slot.color.b),
      internal::ColorChannelToFloat(slot.color.a),
  };
  constexpr ImGuiColorEditFlags kFlags = ImGuiColorEditFlags_AlphaBar |
                                         ImGuiColorEditFlags_AlphaPreviewHalf |
                                         ImGuiColorEditFlags_NoSidePreview;
  const bool changed =
      ImGui::ColorPicker4(fill ? "##fill_picker" : "##stroke_picker", pickerColor, kFlags);
  const css::RGBA color = internal::ColorFromPicker(pickerColor);
  continuousPaintEdit(
      fill ? "Change fill color" : "Change stroke color", changed, [this, target, color] {
        // An edit queued before this one may have given the selection a gradient.
        const PaintKind kind = paintPopup_.kind();
        if (!app_.hasSelection() || kind == PaintKind::Solid || kind == PaintKind::None) {
          applyPaintColor(target, color, /*recordUndo=*/false);
        }
      });
}

void EditorShell::requestGradientRampPreview(const GradientDescription& gradient) {
  const double scale = window_.displayScale();
  const Vector2i dimensions(std::max(1, static_cast<int>(std::ceil(kGradientRampWidth * scale))),
                            std::max(1, static_cast<int>(std::ceil(kGradientRampHeight * scale))));
  std::string source =
      GradientRampPreviewSvg(gradient.stops, Vector2d(kGradientRampWidth, kGradientRampHeight));
  const std::uint64_t key = RampPreviewKey(source, dimensions);
  const bool current = gradientRampPreview_.has_value() && gradientRampPreview_->key == key;
  if (current || gradientRampInFlight_.has_value() || gradientRampFailedKey_ == key) {
    return;
  }
  auto& renderWorker = renderCoordinator_.renderWorker();
  SampleThumbnailRenderRequest request{
      .kind = AuxiliaryPreviewKind::GradientRamp,
      .key = key,
      .taskGeneration = previewTaskGeneration_,
      .source = std::move(source),
      .dimensions = dimensions,
  };
#ifndef __EMSCRIPTEN__
  request.nativeRenderer = &renderCoordinator_.renderer();
#endif
  if (!renderWorker.isBusy() && renderWorker.requestSampleThumbnail(std::move(request))) {
    gradientRampInFlight_ = key;
  }
  // Wake until the preview lands, or to retry while the lane is occupied.
  window_.wakeEventLoop();
}

void EditorShell::handleGradientRampResult(SampleThumbnailRenderResult result, bool rendered) {
  if (gradientRampInFlight_ != result.key) {
    return;
  }
  gradientRampInFlight_.reset();
  if (rendered) {
    gradientRampPreview_ =
        GradientRampPreview{.key = result.key, .bitmap = std::move(result.bitmap)};
  } else {
    // The same source fails the same way, so it is not requested again.
    gradientRampFailedKey_ = result.key;
  }
  window_.wakeEventLoop();
}

void EditorShell::renderGradientRamp() {
  const EditorTheme& theme = EditorTheme::Active();
  const GradientDescription& gradient = *paintPopup_.gradient();
  requestGradientRampPreview(gradient);
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const ImVec2 rampMax(origin.x + kGradientRampWidth, origin.y + kGradientRampHeight);
  const ImVec2 bandMax(rampMax.x, rampMax.y + kGradientStopBandHeight);
  ImGui::InvisibleButton("##gradient_ramp",
                         ImVec2(kGradientRampWidth, kGradientRampHeight + kGradientStopBandHeight));
  paintRampRect_ = Box2d(Vector2d(origin.x, origin.y), Vector2d(bandMax.x, bandMax.y));
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  if (gradientRampPreview_.has_value()) {
    // Until the preview of the current stops lands, the last one stands in for it. Older textures
    // are released here, before this frame draws, never after a draw list refers to them.
    gradientRampTextures_.retainThumbnailsOnly({gradientRampPreview_->key});
    const GlTextureCache::ThumbnailTextureView uploaded = gradientRampTextures_.uploadThumbnail(
        gradientRampPreview_->key, gradientRampPreview_->bitmap);
    drawList->AddImage(uploaded.texture, origin, rampMax, ImVec2(0.0f, 0.0f),
                       ImVec2(static_cast<float>(uploaded.uvBottomRight.x),
                              static_cast<float>(uploaded.uvBottomRight.y)));
  } else {
    drawList->AddRectFilled(origin, rampMax, theme.surfaceSunken);
  }
  drawList->AddRect(origin, rampMax, theme.borderStrong);
  const std::optional<std::size_t> selected = paintPopup_.selectedStop();
  for (std::size_t index = 0; index < gradient.stops.size(); ++index) {
    const float x =
        origin.x + static_cast<float>(gradient.stops[index].offset) * kGradientRampWidth;
    const ImVec2 markerMin(x - kStopMarkerHalfWidth, rampMax.y + 2.0f);
    const ImVec2 markerMax(x + kStopMarkerHalfWidth, bandMax.y);
    const bool isSelected = selected == index;
    const bool leaving = isSelected && paintPopup_.dragDetached();
    drawList->AddRectFilled(markerMin, markerMax, OpaqueColor(gradient.stops[index].color));
    drawList->AddRect(markerMin, markerMax,
                      leaving      ? theme.textDisabled
                      : isSelected ? theme.accentDefault
                                   : theme.textPrimary,
                      0.0f, 0, isSelected ? 2.0f : 1.0f);
  }
  handleGradientRampPointer(paintPopup_.gradientEditable());
}

void EditorShell::handleGradientRampPointer(bool editable) {
  if (!editable) {
    return;
  }
  const ImVec2 mouse = ImGui::GetMousePos();
  const float left = static_cast<float>(paintRampRect_.topLeft.x);
  const double offset = std::clamp((mouse.x - left) / kGradientRampWidth, 0.0f, 1.0f);
  if (ImGui::IsItemActivated()) {
    paintRampStopDragIntended_ =
        paintPopup_.gradient().has_value() &&
        StopMarkerAt(paintPopup_.gradient()->stops, left, mouse.x).has_value();
    runPaintPopupEdit([this, offset, x = mouse.x] { pressGradientRamp(offset, x); });
    return;
  }
  if (paintRampStopDragIntended_ && ImGui::IsItemActive() && PointerMoved()) {
    runPaintPopupEdit(
        [this, offset, detached = DetachedFromRamp(mouse.y, paintRampRect_)] {
          const PaintEditResult result = paintPopup_.dragStop(app_, offset, detached);
          notePaintPopupEditRefusal(result);
          if (result == PaintEditResult::Applied) {
            flushPaintPopupEdit();
          }
        },
        ImGui::GetItemID());
  }
  // A press deferred while the renderer was busy may not have started the drag yet; ending
  // after it still closes the drag it starts.
  if (ImGui::IsItemDeactivated()) {
    paintRampStopDragIntended_ = false;
    endPaintPopupGestures();
  }
}

void EditorShell::pressGradientRamp(double offset, float mouseX) {
  // An edit queued before this press may have replaced the gradient the ramp showed.
  if (!paintPopup_.gradientEditable() || !paintPopup_.gradient().has_value()) {
    return;
  }
  const std::optional<std::size_t> marker = StopMarkerAt(
      paintPopup_.gradient()->stops, static_cast<float>(paintRampRect_.topLeft.x), mouseX);
  if (marker.has_value()) {
    paintPopup_.beginStopDrag(app_, *marker);
  } else if (paintPopup_.addStop(app_, offset) == PaintEditResult::Applied) {
    flushPaintPopupEdit();
  }
}

void EditorShell::renderGradientStopControls() {
  const std::optional<std::size_t> selected = paintPopup_.selectedStop();
  if (!paintPopup_.gradientEditable() || !selected.has_value()) {
    ImGui::TextDisabled("Click the ramp to add a stop; drag a stop off to remove it.");
    return;
  }
  const GradientStopDescription stop = paintPopup_.gradient()->stops[*selected];
  float color[3] = {internal::ColorChannelToFloat(stop.color.r),
                    internal::ColorChannelToFloat(stop.color.g),
                    internal::ColorChannelToFloat(stop.color.b)};
  ImGui::SetNextItemWidth(kGradientRampWidth * 0.75f);
  const bool colorChanged =
      ImGui::ColorPicker3("##stop_color", color,
                          ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoAlpha |
                              ImGuiColorEditFlags_DisplayHex);
  const float rgba[4] = {color[0], color[1], color[2], 1.0f};
  continuousPaintEdit("Change stop color", colorChanged,
                      [this, stop, stopColor = internal::ColorFromPicker(rgba)] {
                        notePaintPopupEditRefusal(paintPopup_.setStopColor(app_, stop, stopColor));
                        flushPaintPopupEdit();
                      });
  float opacity = static_cast<float>(stop.opacity * 100.0);
  ImGui::SetNextItemWidth(kGradientRampWidth * 0.6f);
  const bool opacityChanged = ImGui::SliderFloat("Opacity##stop", &opacity, 0.0f, 100.0f, "%.0f%%");
  continuousPaintEdit("Change stop opacity", opacityChanged, [this, stop, opacity] {
    notePaintPopupEditRefusal(paintPopup_.setStopOpacity(app_, stop, opacity / 100.0));
    flushPaintPopupEdit();
  });
  float position = static_cast<float>(stop.offset * 100.0);
  ImGui::SetNextItemWidth(kGradientRampWidth * 0.6f);
  const bool positionChanged =
      ImGui::DragFloat("Position##stop", &position, 0.5f, 0.0f, 100.0f, "%.1f%%");
  continuousPaintEdit(kMoveGradientStopLabel, positionChanged, [this, stop, position] {
    notePaintPopupEditRefusal(paintPopup_.setStopOffset(app_, stop, position / 100.0));
    flushPaintPopupEdit();
  });
}

void EditorShell::renderGradientOptions() {
  if (ImGui::Button("Reverse##gradient")) {
    runPaintPopupEdit([this] {
      if (paintPopup_.reverse(app_) == PaintEditResult::Applied) {
        flushPaintPopupEdit();
      }
    });
  }
  if (const std::optional<double> angle = paintPopup_.linearAngleDegrees()) {
    ImGui::SameLine();
    float degrees = static_cast<float>(*angle);
    ImGui::SetNextItemWidth(kGradientRampWidth * 0.4f);
    const bool changed =
        ImGui::DragFloat("Angle##gradient", &degrees, 1.0f, -180.0f, 180.0f, "%.0f deg");
    continuousPaintEdit("Change gradient angle", changed, [this, degrees] {
      (void)paintPopup_.setLinearAngle(app_, degrees);
      flushPaintPopupEdit();
    });
  }
  if (!ImGui::TreeNode("Options##gradient")) {
    return;
  }
  const GradientDescription& gradient = *paintPopup_.gradient();
  int spread = static_cast<int>(gradient.spreadMethod);
  ImGui::SetNextItemWidth(kGradientRampWidth * 0.5f);
  if (ImGui::Combo("Spread##gradient", &spread, kSpreadMethodNames.data(),
                   static_cast<int>(kSpreadMethodNames.size()))) {
    runPaintPopupEdit([this, spreadMethod = static_cast<svg::GradientSpreadMethod>(spread)] {
      if (paintPopup_.setSpreadMethod(app_, spreadMethod) == PaintEditResult::Applied) {
        flushPaintPopupEdit();
      }
    });
  }
  if (gradient.radialGeometry.has_value()) {
    renderRadialFocalControls(*gradient.radialGeometry);
  }
  ImGui::TreePop();
}

void EditorShell::renderRadialFocalControls(const RadialGradientGeometry& geometry) {
  bool hasFocal = geometry.focal.has_value();
  if (ImGui::Checkbox("Focal point##gradient", &hasFocal)) {
    runPaintPopupEdit([this, hasFocal] {
      // Read the center when the edit runs: an edit queued before it may have moved it.
      const std::optional<GradientDescription>& gradient = paintPopup_.gradient();
      if (!gradient.has_value() || !gradient->radialGeometry.has_value()) {
        return;
      }
      const std::optional<Vector2d> focal =
          hasFocal ? std::optional<Vector2d>(gradient->radialGeometry->center) : std::nullopt;
      if (paintPopup_.setRadialFocalPoint(app_, focal) == PaintEditResult::Applied) {
        flushPaintPopupEdit();
      }
    });
  }
  if (!geometry.focal.has_value()) {
    return;
  }
  float focal[2] = {static_cast<float>(geometry.focal->x), static_cast<float>(geometry.focal->y)};
  ImGui::SetNextItemWidth(kGradientRampWidth * 0.6f);
  const bool changed = ImGui::DragFloat2("Focus##gradient", focal, 0.01f);
  continuousPaintEdit("Move focal point", changed, [this, point = Vector2d(focal[0], focal[1])] {
    (void)paintPopup_.setRadialFocalPoint(app_, point);
    flushPaintPopupEdit();
  });
}

void EditorShell::renderReadOnlyPaint() {
  const TargetPaint& paint = paintPopup_.description().paint;
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + kGradientRampWidth);
  ImGui::TextUnformatted(std::string(PaintReadOnlyReasonText(paint.readOnlyReason.value_or(
                                         PaintReadOnlyReason::UnsupportedPaint)))
                             .c_str());
  ImGui::PopTextWrapPos();
  if (paintPopup_.gradient().has_value()) {
    renderGradientRamp();
  }
  switch (paintPopup_.readOnlyAction()) {
    case PaintReadOnlyAction::EditDefinition:
      if (ImGui::Button("Edit Definition##paint") && editPaintDefinition()) {
        ImGui::CloseCurrentPopup();
        window_.wakeEventLoop();
      }
      break;
    case PaintReadOnlyAction::MakeLocalCopy:
      if (ImGui::Button("Make Local Copy##paint")) {
        runPaintPopupEdit([this] {
          if (paintPopup_.makeLocalCopy(app_) == PaintEditResult::Applied) {
            flushPaintPopupEdit();
          }
        });
      }
      break;
    case PaintReadOnlyAction::None: break;
  }
}

bool EditorShell::editPaintDefinition() {
  if (paintPopup_.readOnlyAction() != PaintReadOnlyAction::EditDefinition || app_.focusedUse()) {
    return false;
  }
  finishPenDraftBeforeEditingFocusChange();
  return paintPopup_.editDefinition(app_);
}

void EditorShell::continuousPaintEdit(std::string_view label, bool changed,
                                      const std::function<void()>& apply) {
  const bool active = ImGui::IsItemActive() && app_.hasSelection();
  const ImGuiID control = ImGui::GetItemID();
  if (changed) {
    // The gesture opens with the first change it applies, so a deferred change carries it.
    runPaintPopupEdit(
        [this, label = std::string(label), apply, active, control] {
          if (active && !paintPopup_.beginContinuousEdit(app_, label, control)) {
            return;
          }
          apply();
        },
        control);
  } else if (active && paintPopupCanEdit_) {
    (void)paintPopup_.beginContinuousEdit(app_, std::string(label), control);
  }
  if (ImGui::IsItemDeactivated()) {
    endPaintPopupGestures();
  }
}

void EditorShell::runPaintPopupEdit(std::function<void()> edit, ImGuiID valueControl) {
  // An edit runs at once only with none waiting, so edits keep the order they were made in.
  if (paintPopupCanEdit_ && deferredPaintPopupEdits_.empty() && paintPopupReadyForDeferredEdit()) {
    edit();
    return;
  }
  DeferredPaintPopupEdit deferred{.edit = std::move(edit),
                                  .documentGeneration = LoadedDocumentGeneration(app_),
                                  .selection = app_.selectedElements(),
                                  .property = paintPopup_.property(),
                                  .valueControl = valueControl};
  if (valueControl != 0 && !deferredPaintPopupEdits_.empty() &&
      deferredPaintPopupEdits_.back().valueControl == valueControl) {
    deferredPaintPopupEdits_.back() = std::move(deferred);
  } else if (makeRoomForDeferredPaintPopupEdit()) {
    deferredPaintPopupEdits_.push_back(std::move(deferred));
  } else {
    paintPopupNotice_ = kPaintEditsNotAppliedNotice;
  }
  window_.wakeEventLoop();
}

bool EditorShell::makeRoomForDeferredPaintPopupEdit() {
  return deferredPaintPopupEdits_.size() < kMaxDeferredPaintPopupEdits;
}

void EditorShell::finishPaintPopupGesturesBeforeDrawing() {
  if (!paintPopupGestureEndDeferred_ && deferredPaintPopupEdits_.empty()) {
    return;
  }
  // The edits and gesture end still waiting for the renderer belong to the popup's gesture, such
  // as removing a stop dragged off the ramp. Run them now, waiting for the document as finishing
  // a draft does, so they land in the gesture before the drawing records it.
  forcePaintPopupEdits_ = true;
  runDeferredPaintPopupEdits();
  forcePaintPopupEdits_ = false;
  if (paintPopupGestureEndDeferred_ || !deferredPaintPopupEdits_.empty()) {
    // Writebacks kept queueing edits, so some of the work could not run. The press records the
    // gesture with what landed: leaving it open would merge the drawing into it and let its later
    // end edit the drawn shape. The rest is dropped, and the popup says so. The deferred end still
    // runs to close the popup's drag, which then finds its gesture recorded and edits nothing.
    deferredPaintPopupEdits_.clear();
    paintPopupNotice_ = kPaintEditsNotAppliedNotice;
  }
}

void EditorShell::runDeferredPaintPopupEdits() {
  if (!paintPopupCanEdit_ && !forcePaintPopupEdits_) {
    return;
  }
  std::vector<DeferredPaintPopupEdit> edits = std::exchange(deferredPaintPopupEdits_, {});
  for (auto deferred = edits.begin(); deferred != edits.end(); ++deferred) {
    if (!paintPopupReadyForDeferredEdit()) {
      // An earlier edit's flush met a busy renderer; the rest wait for the next idle frame.
      deferredPaintPopupEdits_.assign(std::make_move_iterator(deferred),
                                      std::make_move_iterator(edits.end()));
      window_.wakeEventLoop();
      return;
    }
    if (deferred->documentGeneration != LoadedDocumentGeneration(app_) ||
        deferred->selection != app_.selectedElements() ||
        deferred->property != paintPopup_.property()) {
      continue;
    }
    // Read the document first: it may have changed since the popup last could read it.
    refreshPaintPopup(deferred->property == PaintProperty::Fill ? PaintTarget::Fill
                                                                : PaintTarget::Stroke);
    deferred->edit();
  }
  if (std::exchange(paintPopupGestureEndDeferred_, false)) {
    endPaintPopupGestures();
  }
}

bool EditorShell::paintPopupReadyForDeferredEdit() {
  const auto pending = [this] {
    return app_.hasDocument() && app_.document().hasPendingMutations();
  };
  // Paint edits refuse to start over queued mutations, so apply an earlier edit's first.
  if (!forcePaintPopupEdits_) {
    if (pending()) {
      (void)flushQueuedMutationAndRefreshOverlay();
    }
  } else {
    // Wait for the document instead of an idle frame. Writebacks can queue further edits, so
    // drain a few rounds; only a writeback that keeps queueing more is left for the next frame.
    for (int round = 0; round < forcedPaintPopupFlushRounds_ && pending(); ++round) {
      if (!flushQueuedMutationAndRefreshOverlay() && pending()) {
        (void)app_.flushFrame();
        documentSyncController_.applyPendingWritebacks(app_, selectTool_, textEditor_);
      }
    }
  }
  return paintPopupCanReadDocument() && !pending();
}

bool EditorShell::paintPopupCanReadDocument() const {
  return forcePaintPopupEdits_ ||
         (paintPopupCanEdit_ && !renderCoordinator_.renderWorker().isBusy());
}

void EditorShell::endPaintPopupGestures() {
  // Under force, apply the last edit's mutations first: a gesture end may edit, and edits refuse
  // to start over queued ones.
  if (forcePaintPopupEdits_ ? !paintPopupReadyForDeferredEdit() : !paintPopupCanEdit_) {
    paintPopupGestureEndDeferred_ = true;
    window_.wakeEventLoop();
    return;
  }
  if (paintPopup_.draggingStop()) {
    (void)paintPopup_.endStopDrag(app_);
  }
  paintPopup_.endContinuousEdit(app_);
  flushPaintPopupEdit();
}

void EditorShell::flushPaintPopupEdit() {
  flushQueuedMutationAndRefreshOverlay();
  if (paintPopupReadKey_.has_value()) {
    const PaintTarget target = paintPopupReadKey_->target;
    paintPopupReadKey_.reset();
    refreshPaintPopup(target);
  }
}

void EditorShell::notePaintPopupEditRefusal(PaintEditResult result) {
  if (result == PaintEditResult::InvalidRequest || result == PaintEditResult::ReadOnly) {
    paintPopupNotice_ = "Some edits were not applied because the paint changed. Try again.";
  }
}

void EditorShell::handlePaintShortcuts() {
  if (!app_.hasDocument()) {
    return;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_X, /*repeat=*/false)) {
    switchOrSwapPaint(ImGui::GetIO().KeyShift);
    return;
  }
  const bool pressedDefault = ImGui::IsKeyPressed(ImGuiKey_D, /*repeat=*/false);
  const bool pressedNone = ImGui::IsKeyPressed(ImGuiKey_Slash, /*repeat=*/false);
  if (!pressedDefault && !pressedNone) {
    return;
  }
  bool canEditPaint = false;
  (void)currentToolbarPaintState(&canEditPaint);
  if (!canEditPaint) {
    return;
  }
  if (pressedNone) {
    setActivePaintNone();
  } else {
    restoreDefaultPaint();
  }
}

void EditorShell::switchOrSwapPaint(bool swap) {
  if (!swap) {
    setActivePaintTarget(activePaintTarget_ == PaintTarget::Fill ? PaintTarget::Stroke
                                                                 : PaintTarget::Fill);
    return;
  }
  bool canEditPaint = false;
  const ToolbarPaintState paintState = currentToolbarPaintState(&canEditPaint);
  swapToolbarPaint(paintState, canEditPaint);
}

void EditorShell::restoreDefaultPaint() {
  const PaintEditResult result =
      paintPopup_.applyDefaultPaint(app_, [this] { flushQueuedMutationAndRefreshOverlay(); });
  if (result == PaintEditResult::ReadOnly) {
    window_.wakeEventLoop();
    return;
  }
  if (toolbarPaintSnapshot_ != nullptr) {
    toolbarPaintSnapshot_->fill = internal::ToolbarPaintSlotStateForActiveAttribute("#ffffff");
    toolbarPaintSnapshot_->stroke = internal::ToolbarPaintSlotStateForActiveAttribute("#000000");
  }
  if (result != PaintEditResult::Applied) {
    window_.wakeEventLoop();
  }
  flushQueuedMutationAndRefreshOverlay();
}

}  // namespace donner::editor
