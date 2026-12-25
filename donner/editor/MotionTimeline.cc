#define IMGUI_DEFINE_MATH_OPERATORS
#include <algorithm>
#include <cmath>
#include <locale>
#include <map>
#include <sstream>

#include "donner/base/BezierUtils.h"
#include "donner/base/StringUtils.h"
#include "donner/editor/EditorShell.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/LockState.h"
#include "donner/editor/MotionAuthoring.h"
#include "donner/svg/SVGAnimateElement.h"
#include "donner/svg/SVGAnimateTransformElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/graph/Reference.h"

namespace donner::editor {
namespace {

constexpr int kFrameRate = kMotionFrameRate;
constexpr int kLastFrame = kMotionLastFrame;
using Curve = std::array<double, 4>;
constexpr Curve kHold = kMotionEaseHold;
constexpr Curve kLinear = kMotionEaseLinear;
constexpr Curve kSmooth = kMotionEaseSmooth;
constexpr Curve kEaseIn = kMotionEaseIn;
constexpr Curve kEaseOut = kMotionEaseOut;

const char* CurveName(const Curve& curve) {
  return MotionCurveName(curve);
}

using Pose = MotionPose;
using Keys = std::map<int, Pose>;

void WriteTrackKeys(EditorApp& app, const MotionLayer& layer, const Keys& keys) {
  WriteMotionTrackKeys(app, layer, keys);
}

std::vector<MotionLayer> CollectLayers(svg::SVGDocument& doc,
                                       const std::optional<svg::SVGElement>& selected) {
  return CollectMotionLayers(doc, selected);
}

bool Hit(const char* id, float x, float y, float w, float h) {
  ImGui::SetCursorScreenPos({x, y});
  return ImGui::InvisibleButton(id, {std::max(1.0f, w), std::max(1.0f, h)},
                                ImGuiButtonFlags_EnableNav);
}

void Caption(float x, float y, std::string_view text, ImU32 color) {
  ImGui::GetWindowDrawList()->AddText({x, y}, color, text.data(), text.data() + text.size());
}

enum class Control { Previous, Play, Pause, Next, Close };

void DrawTransportGlyph(ImDrawList* draw, Control control, ImVec2 center, ImU32 ink) {
  if (control == Control::Close) {
    draw->AddLine({center.x - 5.0f, center.y - 5.0f}, {center.x + 5.0f, center.y + 5.0f}, ink,
                  1.5f);
    draw->AddLine({center.x + 5.0f, center.y - 5.0f}, {center.x - 5.0f, center.y + 5.0f}, ink,
                  1.5f);
  } else if (control == Control::Pause) {
    for (float offset : {-4.0f, 1.0f}) {
      draw->AddRectFilled({center.x + offset, center.y - 7.0f},
                          {center.x + offset + 3.0f, center.y + 7.0f}, ink);
    }
  } else {
    const float sign = control == Control::Previous ? -1.0f : 1.0f;
    draw->AddTriangleFilled({center.x - 4.0f * sign, center.y - 7.0f},
                            {center.x - 4.0f * sign, center.y + 7.0f},
                            {center.x + 6.0f * sign, center.y}, ink);
    if (control != Control::Play) {
      draw->AddLine({center.x + 8.0f * sign, center.y - 7.0f},
                    {center.x + 8.0f * sign, center.y + 7.0f}, ink, 1.5f);
    }
  }
}

bool Transport(Control control, const char* label, float x, float y) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const bool pressed = Hit(label, x, y, 32.0f, 28.0f);
  const bool primary = control == Control::Play || control == Control::Pause;
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
  const ImU32 ink = primary ? theme.accentInk : (hot ? theme.textPrimary : theme.textMuted);
  if (primary || hot) {
    draw->AddRectFilled(
        {x, y}, {x + 32.0f, y + 28.0f},
        primary ? (hot ? theme.accentHover : theme.accentDefault) : theme.surfaceHover, 5.0f);
  }
  DrawTransportGlyph(draw, control, {x + 16.0f, y + 14.0f}, ink);
  if (hot) {
    ImGui::SetTooltip("%s", label);
  }
  return pressed;
}

void Diamond(float x, float y, float radius, ImU32 color) {
  ImGui::GetWindowDrawList()->AddQuadFilled({x, y - radius}, {x + radius, y}, {x, y + radius},
                                            {x - radius, y}, color);
}

enum class KeyAction { SetKey, DeleteKey, ApplyEase };

void DrawKeyActionGlyph(ImDrawList* draw, KeyAction action, ImVec2 center, ImU32 ink) {
  if (action == KeyAction::SetKey) {
    Diamond(center.x - 2.0f, center.y, 6.0f, ink);
    draw->AddLine({center.x + 4.0f, center.y + 4.0f}, {center.x + 10.0f, center.y + 4.0f}, ink,
                  1.6f);
    draw->AddLine({center.x + 7.0f, center.y + 1.0f}, {center.x + 7.0f, center.y + 7.0f}, ink,
                  1.6f);
    return;
  }
  if (action == KeyAction::DeleteKey) {
    const float cx = center.x - 2.0f;
    draw->AddQuad({cx, center.y - 5.5f}, {cx + 5.5f, center.y}, {cx, center.y + 5.5f},
                  {cx - 5.5f, center.y}, ink, 1.5f);
    draw->AddLine({center.x + 4.0f, center.y + 4.0f}, {center.x + 10.0f, center.y + 4.0f}, ink,
                  1.6f);
    return;
  }
  draw->AddLine({center.x - 7.0f, center.y}, {center.x - 2.0f, center.y + 5.0f}, ink, 2.0f);
  draw->AddLine({center.x - 2.0f, center.y + 5.0f}, {center.x + 7.0f, center.y - 6.0f}, ink, 2.0f);
}

bool KeyActionButton(KeyAction action, float x, float y, float width, bool emphasize = false) {
  const char* label =
      action == KeyAction::SetKey
          ? "Set key (F6)"
          : (action == KeyAction::DeleteKey ? "Delete keyframe (Delete)" : "Apply ease");
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const bool pressed = Hit(label, x, y, width, 28.0f);
  const bool hot = ImGui::IsItemHovered();
  const bool isDelete = action == KeyAction::DeleteKey;
  const ImU32 bg = isDelete ? (hot ? WithAlpha(theme.destructive, 56) : theme.surfaceRaised)
                            : (hot ? theme.accentHover : theme.accentDefault);
  const ImU32 ink = isDelete ? (hot ? theme.destructive : theme.textPrimary) : theme.accentInk;
  draw->AddRectFilled({x, y}, {x + width, y + 28.0f}, bg, 5.0f);
  if (emphasize) {
    draw->AddRect({x, y}, {x + width, y + 28.0f}, theme.textPrimary, 5.0f, 0, 1.5f);
  }
  DrawKeyActionGlyph(draw, action, {x + width * 0.5f, y + 14.0f}, ink);
  if (hot || ImGui::IsItemFocused()) {
    ImGui::SetTooltip("%s", label);
  }
  return pressed;
}

void DrawLoopToggle(float x, float y, bool& loop) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  if (Hit("Loop playback", x, y, 32.0f, 28.0f)) {
    loop = !loop;
  }
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
  if (loop || hot) {
    draw->AddRectFilled({x, y}, {x + 32.0f, y + 28.0f},
                        loop ? WithAlpha(theme.accentDefault, 36) : theme.surfaceHover, 5.0f);
  }
  const ImU32 ink = loop ? theme.accentDefault : (hot ? theme.textPrimary : theme.textMuted);
  draw->AddLine({x + 9.0f, y + 10.0f}, {x + 21.0f, y + 10.0f}, ink, 1.6f);
  draw->AddLine({x + 9.0f, y + 10.0f}, {x + 9.0f, y + 14.0f}, ink, 1.6f);
  draw->AddTriangleFilled({x + 20.0f, y + 7.0f}, {x + 25.0f, y + 10.0f}, {x + 20.0f, y + 13.0f},
                          ink);
  draw->AddLine({x + 11.0f, y + 18.0f}, {x + 23.0f, y + 18.0f}, ink, 1.6f);
  draw->AddLine({x + 23.0f, y + 14.0f}, {x + 23.0f, y + 18.0f}, ink, 1.6f);
  draw->AddTriangleFilled({x + 12.0f, y + 15.0f}, {x + 7.0f, y + 18.0f}, {x + 12.0f, y + 21.0f},
                          ink);
  if (hot) {
    ImGui::SetTooltip("%s", loop ? "Loop playback (on)" : "Loop playback (off)");
  }
}

void DrawAutoKey(float x, float y, bool& recording) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  if (Hit("Record pose keys", x, y, 32.0f, 28.0f)) {
    recording = !recording;
  }
  const ImVec2 center{x + 16.0f, y + 14.0f};
  if (recording) {
    draw->AddRectFilled({x, y}, {x + 32.0f, y + 28.0f}, WithAlpha(theme.destructive, 36), 5.0f);
    draw->AddCircleFilled(center, 7.0f, theme.destructive);
  } else {
    draw->AddCircle(center, 7.0f, theme.textMuted, 0, 2.0f);
  }
  if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) {
    ImGui::SetTooltip("%s", recording ? "Stop auto-keying pose edits" : "Auto-key pose edits");
  }
}

void DrawRigToggle(float x, float y, bool& showRig) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  if (Hit("Toggle skeleton overlay", x, y, 32.0f, 28.0f)) {
    showRig = !showRig;
  }
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
  if (showRig || hot) {
    draw->AddRectFilled({x, y}, {x + 32.0f, y + 28.0f},
                        showRig ? WithAlpha(theme.accentDefault, 36) : theme.surfaceHover, 5.0f);
  }
  const ImU32 ink = showRig ? theme.accentDefault : theme.textMuted;
  const ImVec2 a{x + 9.0f, y + 20.0f};
  const ImVec2 b{x + 23.0f, y + 8.0f};
  draw->AddLine(a, b, ink, 2.5f);
  draw->AddCircleFilled(a, 3.5f, ink);
  draw->AddCircleFilled(b, 2.5f, ink);
  if (hot) {
    ImGui::SetTooltip("%s", showRig ? "Hide rig overlay" : "Show rig overlay");
  }
}

void DrawCurvePresets(Curve& curve, float left, float strip) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  int index = 0;
  for (const auto& preset : {kHold, kLinear, kEaseIn, kEaseOut, kSmooth}) {
    const float x = left + 50.0f * static_cast<float>(index++);
    const char* name = CurveName(preset);
    if (Hit(name, x, strip, 44.0f, 24.0f)) {
      curve = preset;
    }
    const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    if (hot) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    draw->AddRectFilled({x, strip}, {x + 44.0f, strip + 24.0f},
                        preset == curve ? theme.surfaceActive : theme.surfaceRaised, 4.0f);
    const ImVec2 start{x + 9.0f, strip + 18.0f};
    const ImVec2 end{x + 35.0f, strip + 5.0f};
    const ImU32 ink = preset == curve ? theme.accentHover : theme.textMuted;
    if (preset == kHold) {
      draw->AddLine(start, {end.x, start.y}, ink, 2.0f);
      draw->AddLine({end.x, start.y}, end, ink, 2.0f);
    } else {
      const auto point = [&](std::size_t i) {
        return ImVec2(start.x + 26.0f * static_cast<float>(preset[i]),
                      start.y - 13.0f * static_cast<float>(preset[i + 1]));
      };
      draw->AddBezierCubic(start, point(0), point(2), end, ink, 2.0f);
    }
    if (hot) {
      ImGui::SetTooltip("%s", name);
    }
  }
}

void DrawCurveHeader(const Curve& curve, float left, float width) {
  const auto& theme = EditorTheme::Active();
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  ImGui::TextUnformatted("Outgoing ease");
  char summary[40];
  std::snprintf(summary, sizeof(summary), "(%.2f, %.2f, %.2f, %.2f)", curve[0], curve[1], curve[2],
                curve[3]);
  const float textWidth = ImGui::CalcTextSize(summary).x;
  Caption(left + width - textWidth, pos.y, summary, theme.textMuted);
}

bool EditCurve(Curve& curve) {
  const auto& theme = EditorTheme::Active();
  constexpr float kWidth = 244.0f;
  constexpr float kHeight = 112.0f;
  constexpr float kPad = 12.0f;
  const float left = ImGui::GetCursorScreenPos().x;
  DrawCurveHeader(curve, left, kWidth);
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const auto plot = [&](double x, double y) {
    return ImVec2(origin.x + kPad + (kWidth - 2.0f * kPad) * static_cast<float>(x),
                  origin.y + kHeight - kPad - (kHeight - 2.0f * kPad) * static_cast<float>(y));
  };
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(origin, {origin.x + kWidth, origin.y + kHeight}, theme.surfaceSunken, 5.0f);
  for (int i = 0; i <= 4; ++i) {
    const double v = static_cast<double>(i) / 4.0;
    draw->AddLine(plot(v, 0.0), plot(v, 1.0), theme.borderSubtle);
    draw->AddLine(plot(0.0, v), plot(1.0, v), theme.borderSubtle);
  }
  const ImVec2 a = plot(0.0, 0.0);
  const ImVec2 b = plot(1.0, 1.0);
  for (const int i : {0, 2}) {
    const ImVec2 knob = plot(curve[i], curve[i + 1]);
    Hit(i == 0 ? "Outgoing handle" : "Incoming handle", knob.x - 8.0f, knob.y - 8.0f, 16.0f, 16.0f);
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(0, 0.0f)) {
      const ImVec2 mouse = ImGui::GetMousePos();
      curve[i] = std::clamp((mouse.x - a.x) / (b.x - a.x), 0.0f, 1.0f);
      curve[i + 1] = std::clamp((mouse.y - a.y) / (b.y - a.y), 0.0f, 1.0f);
    }
    const ImVec2 at = plot(curve[i], curve[i + 1]);
    draw->AddLine(i == 0 ? a : b, at, theme.textMuted);
    draw->AddCircleFilled(at, 4.5f, theme.textPrimary);
  }
  draw->AddBezierCubic(a, plot(curve[0], curve[1]), plot(curve[2], curve[3]), b,
                       theme.accentDefault, 2.5f);
  const float strip = origin.y + kHeight + 8.0f;
  DrawCurvePresets(curve, origin.x, strip);
  if (Transport(Control::Close, "Cancel easing", origin.x + kWidth - 80.0f, strip + 32.0f)) {
    ImGui::CloseCurrentPopup();
  }
  if (KeyActionButton(KeyAction::ApplyEase, origin.x + kWidth - 40.0f, strip + 32.0f, 40.0f)) {
    ImGui::CloseCurrentPopup();
    return true;
  }
  return false;
}

}  // namespace

struct MotionSheetGeometry {
  float width;
  float gutter;
  float rulerY;
  float bottom;

  float first() const { return gutter + 12.0f; }
  float last() const { return width - 16.0f; }
  float x(int frame) const {
    return first() + (last() - first()) * static_cast<float>(frame) / kLastFrame;
  }
  int at(float px) const {
    return std::clamp(static_cast<int>(std::round((px - first()) * kLastFrame /
                                                  std::max(1.0f, last() - first()))),
                      0, kLastFrame);
  }
};

namespace {

void DrawRuler(const MotionSheetGeometry& geometry, int frame) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled({0.0f, geometry.rulerY}, {geometry.width, geometry.rulerY + 28.0f},
                      theme.surfaceRaised);
  Caption(16.0f, geometry.rulerY + 6.0f, "Tracks", theme.textMuted);
  const int major = geometry.width < 640.0f ? 12 : 6;
  for (int f = 0; f <= kLastFrame; ++f) {
    const float x = geometry.x(f);
    const bool label = f % major == 0;
    if ((f / major) % 2 == 0 && label && f < kLastFrame) {
      draw->AddRectFilled({x, geometry.rulerY + 28.0f},
                          {geometry.x(std::min(kLastFrame, f + major)), geometry.bottom},
                          theme.surfaceBase);
    }
    draw->AddLine({x, geometry.rulerY + (label ? 19.0f : 24.0f)}, {x, geometry.rulerY + 28.0f},
                  label ? theme.borderStrong : theme.borderSubtle);
    if (label && std::abs(f - frame) > 1) {
      Caption(x - 4.0f, geometry.rulerY + 2.0f, std::to_string(f + 1), theme.textMuted);
    }
  }
}

void DrawPlayhead(const MotionSheetGeometry& geometry, int frame) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const float x = geometry.x(frame);
  const float y = geometry.rulerY;
  draw->AddLine({x, y + 17.0f}, {x, geometry.bottom}, theme.accentDefault, 1.5f);
  draw->AddRectFilled({x - 11.0f, y + 1.0f}, {x + 11.0f, y + 17.0f}, theme.accentDefault, 3.0f);
  draw->AddTriangleFilled({x - 5.0f, y + 16.0f}, {x + 5.0f, y + 16.0f}, {x, y + 21.0f},
                          theme.accentDefault);
  const std::string label = std::to_string(frame + 1);
  Caption(x - ImGui::CalcTextSize(label.c_str()).x * 0.5f, y, label, theme.accentInk);
}

std::optional<int> ActiveSpanStartFrame(const Keys& keys, int frame) {
  if (keys.empty()) {
    return std::nullopt;
  }
  const auto upper = keys.upper_bound(frame);
  if (upper == keys.begin()) {
    return std::nullopt;
  }
  return std::prev(upper)->first;
}

std::optional<int> ActiveEaseKeyFrame(const MotionLayer& layer, int frame) {
  if (layer.isDrawing() || !layer.authored || !layer.keys || frame >= kLastFrame) {
    return std::nullopt;
  }
  return ActiveSpanStartFrame(*layer.keys, frame);
}

bool CanEditKeyBoundary(const MotionLayer& layer, int frame) {
  return layer.isDrawing() ? frame > 0 : (frame > 0 && frame < kLastFrame);
}

bool CanDeleteMotionKey(const MotionLayer& layer, int frame) {
  return layer.authored && !layer.locked && layer.keys && layer.keys->contains(frame) &&
         layer.keys->size() > 1u && CanEditKeyBoundary(layer, frame);
}

std::optional<int> NearestKeyAtCursor(const MotionSheetGeometry& geometry, const Keys& keys,
                                      float mouseX) {
  std::optional<int> best;
  float bestDistance = 6.5f;
  for (const auto& [f, pose] : keys) {
    const float distance = std::abs(geometry.x(f) - mouseX);
    if (distance <= bestDistance) {
      bestDistance = distance;
      best = f;
    }
  }
  return best;
}

std::string_view ShortCelLabel(std::string_view ref) {
  if (ref.starts_with("#")) {
    ref.remove_prefix(1);
  }
  if (ref.starts_with("sprite-")) {
    ref.remove_prefix(7);
  } else if (ref.starts_with("cel-")) {
    ref.remove_prefix(4);
  }
  return ref;
}

void DrawMotionTransformSpans(const MotionSheetGeometry& geometry, const Keys& keys, bool active,
                              float y, int frame) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  for (auto it = keys.begin(); it != keys.end(); ++it) {
    const auto next = std::next(it);
    if (next == keys.end()) {
      break;
    }
    const float x0 = geometry.x(it->first);
    const float x1 = geometry.x(next->first);
    const bool spanActive = active && it->first <= frame && frame < next->first;
    if (it->second.ease == kHold) {
      const ImU32 lineColor =
          WithAlpha(theme.accentDefault, spanActive ? 220 : (active ? 150 : 90));
      draw->AddLine({x0, y + 19.0f}, {x1, y + 19.0f}, lineColor, 2.0f);
      draw->AddLine({x1, y + 19.0f}, {x1, y + 11.0f}, lineColor, 1.5f);
    } else {
      const ImU32 fill = WithAlpha(theme.accentDefault, spanActive ? 92 : (active ? 54 : 24));
      draw->AddRectFilled({x0, y + 9.0f}, {x1, y + 21.0f}, fill, 3.0f);
    }
  }
}

void DrawMotionDrawingSpans(const MotionSheetGeometry& geometry, const Keys& keys, bool active,
                            float y, int frame) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  for (auto it = keys.begin(); it != keys.end(); ++it) {
    const auto next = std::next(it);
    const int endFrame = next == keys.end() ? kLastFrame : next->first;
    const float x0 = geometry.x(it->first);
    const float x1 = geometry.x(endFrame);
    const bool spanActive =
        active && it->first <= frame && (next == keys.end() || frame < next->first);
    const ImU32 fill = spanActive ? WithAlpha(theme.accentDefault, 60) : theme.surfaceRaised;
    draw->AddRectFilled({x0 + 1.0f, y + 5.0f}, {std::max(x0 + 3.0f, x1 - 1.0f), y + 25.0f}, fill,
                        3.0f);
    draw->AddRect({x0 + 1.0f, y + 5.0f}, {std::max(x0 + 3.0f, x1 - 1.0f), y + 25.0f},
                  spanActive ? theme.accentDefault : theme.borderStrong, 3.0f);
    const std::string_view label = ShortCelLabel(it->second.ref);
    if (!label.empty() && x1 - x0 >= 30.0f) {
      draw->PushClipRect({x0 + 7.0f, y + 5.0f}, {x1 - 4.0f, y + 25.0f}, true);
      Caption(x0 + 8.0f, y + 8.0f, label, spanActive ? theme.textPrimary : theme.textMuted);
      draw->PopClipRect();
    }
  }
}

void DrawSingleKeyDiamond(ImDrawList* draw, float cx, float y, bool ghost, bool atPlayhead,
                          bool isActiveSpanStart, ImU32 keyColor) {
  const auto& theme = EditorTheme::Active();
  if (ghost) {
    draw->AddQuad({cx, y + 10.0f}, {cx + 5.0f, y + 15.0f}, {cx, y + 20.0f}, {cx - 5.0f, y + 15.0f},
                  theme.textMuted, 1.4f);
    return;
  }
  const float radius = atPlayhead ? 6.0f : (isActiveSpanStart ? 5.0f : 4.0f);
  Diamond(cx, y + 15.0f, radius, isActiveSpanStart ? theme.accentHover : keyColor);
}

void DrawMotionKeyDiamonds(const MotionSheetGeometry& geometry, const MotionLayer& row, bool active,
                           float y, int frame, const std::optional<MotionKeyDragState>& drag) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const ImU32 keyColor = active ? theme.accentDefault : theme.textMuted;
  const std::optional<int> activeSpan =
      active ? ActiveSpanStartFrame(*row.keys, frame) : std::nullopt;
  const bool draggingRow = drag && drag->target == row.target && drag->moved;
  for (const auto& [f, pose] : *row.keys) {
    const bool ghost = draggingRow && f == drag->originalFrame;
    const bool isActiveSpanStart = activeSpan.has_value() && f == *activeSpan;
    DrawSingleKeyDiamond(draw, geometry.x(f), y, ghost, f == frame && active, isActiveSpanStart,
                         keyColor);
  }
  if (draggingRow) {
    Diamond(geometry.x(drag->previewFrame), y + 15.0f, 6.0f, theme.accentHover);
  }
}

void DrawMotionRow(const MotionSheetGeometry& geometry, const MotionLayer& row, bool active,
                   bool hover, float y, int frame, const std::optional<MotionKeyDragState>& drag) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const float width = geometry.width;
  if (active || hover) {
    draw->AddRectFilled(
        {0.0f, y}, {width, y + 30.0f},
        active ? WithAlpha(theme.accentDefault, 24) : WithAlpha(theme.surfaceHover, 150));
  }
  if (active) {
    draw->AddRectFilled({0.0f, y}, {3.0f, y + 30.0f}, theme.accentDefault);
  }
  const ImU32 keyColor = active ? theme.accentDefault : theme.textMuted;
  Diamond(16.0f, y + 15.0f, 3.0f, keyColor);
  draw->PushClipRect({25.0f, y}, {geometry.gutter - 4.0f, y + 30.0f}, true);
  Caption(28.0f, y + 7.0f, row.name, theme.textPrimary);
  draw->PopClipRect();
  if (row.keys) {
    if (row.isDrawing()) {
      DrawMotionDrawingSpans(geometry, *row.keys, active, y, frame);
    } else {
      DrawMotionTransformSpans(geometry, *row.keys, active, y, frame);
    }
    DrawMotionKeyDiamonds(geometry, row, active, y, frame, drag);
  }
  draw->AddLine({0.0f, y + 30.0f}, {width, y + 30.0f}, theme.borderSubtle);
}

bool DrawAxisInput(const char* axis, float& value, float& x, float fieldY, float width) {
  auto* draw = ImGui::GetWindowDrawList();
  const auto& theme = EditorTheme::Active();
  draw->AddRectFilled({x, fieldY}, {x + width, fieldY + 28.0f}, theme.surfaceRaised, 4.0f);
  Caption(x + 6.0f, fieldY + 6.0f, axis, theme.textMuted);
  const float labelOffset = std::max(19.0f, ImGui::CalcTextSize(axis).x + 12.0f);
  ImGui::SetCursorScreenPos({x + labelOffset, fieldY + 2.0f});
  ImGui::SetNextItemWidth(std::max(28.0f, width - labelOffset - 2.0f));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, theme.surfaceRaised);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {3.0f, 4.0f});
  ImGui::PushID(axis);
  ImGui::InputFloat("##pose", &value, 0.0f, 0.0f, "%.1f", ImGuiInputTextFlags_AutoSelectAll);
  const bool finished = ImGui::IsItemDeactivatedAfterEdit();
  ImGui::PopID();
  ImGui::PopStyleVar();
  ImGui::PopStyleColor();
  x += width + 5.0f;
  return finished;
}

float PoseFieldWidth(bool isRotation, bool compact) {
  if (isRotation) {
    return compact ? 64.0f : 96.0f;
  }
  return compact ? 53.0f : 82.0f;
}

bool RenderBindArtworkButton(float fieldY, float& x) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const ImVec2 bindPos{x + 6.0f, fieldY};
  const bool clicked = Hit("Bind selection", bindPos.x, bindPos.y, 96.0f, 28.0f);
  draw->AddRectFilled(bindPos, {bindPos.x + 96.0f, bindPos.y + 28.0f}, theme.surfaceRaised, 4.0f);
  Caption(bindPos.x + 8.0f, bindPos.y + 6.0f, "Bind artwork", theme.textPrimary);
  x += 108.0f;
  return clicked;
}

bool ShouldRecordPose(bool armed, bool finished, const Keys& keys, int frame,
                      const float (&offset)[2]) {
  if (!armed || !finished) {
    return false;
  }
  const Pose pose = SampleMotionPose(keys, frame);
  return pose.x != offset[0] || pose.y != offset[1];
}

void DrawMotionFrameStatus(float width, float cursorX, float head, int motionFrame, bool boneTool,
                           bool loopEnabled) {
  const auto& theme = EditorTheme::Active();
  if (width > 460.0f) {
    Caption(cursorX, head + 5.0f, "Frame " + std::to_string(motionFrame + 1), theme.textPrimary);
    cursorX += 80.0f;
  }
  if (width > 580.0f) {
    Caption(cursorX, head + 5.0f, "24 fps", theme.textMuted);
    cursorX += 56.0f;
  }
  if (width > 740.0f && boneTool) {
    Caption(cursorX, head + 5.0f, "Drag on canvas to add bones", theme.textMuted);
  } else if (width > 700.0f && !loopEnabled) {
    Caption(cursorX, head + 5.0f, "One-shot", theme.textMuted);
  }
}

std::optional<MotionPose> RenderDrawingCelCombo(const MotionLayer& layer, int motionFrame,
                                                float fieldY, bool compact, float& x) {
  const auto& theme = EditorTheme::Active();
  if (!compact) {
    Caption(x, fieldY + 6.0f, "Drawing", theme.textMuted);
    x += 66.0f;
  }
  const Pose current = SampleMotionPose(*layer.keys, motionFrame);
  ImGui::SetCursorScreenPos({x, fieldY + 2.0f});
  ImGui::SetNextItemWidth(compact ? 120.0f : 170.0f);
  std::optional<MotionPose> selectedPose;
  if (ImGui::BeginCombo("##drawing_cel", current.ref.c_str())) {
    const RcString currentId = svg::Reference(RcString(current.ref)).sameDocumentId();
    for (const std::string& candidate : layer.availableDrawings) {
      const bool selected =
          !currentId.empty() && svg::Reference(RcString(candidate)).sameDocumentId() == currentId;
      if (ImGui::Selectable(candidate.c_str(), selected)) {
        Pose nextPose = current;
        nextPose.ref = candidate;
        selectedPose = std::move(nextPose);
      }
    }
    ImGui::EndCombo();
  }
  x += compact ? 128.0f : 178.0f;
  return selectedPose;
}

void ApplyPendingMotionUpdates(EditorApp& app, const PendingMotionKey& edit) {
  if (edit.replacementKeys) {
    WriteTrackKeys(app, edit.layer, *edit.replacementKeys);
    return;
  }
  if (!edit.batchUpdates.empty()) {
    for (const auto& [layer, pose] : edit.batchUpdates) {
      if (!layer.keys) {
        continue;
      }
      auto keys = *layer.keys;
      keys[edit.frame] = pose;
      WriteTrackKeys(app, layer, keys);
    }
    return;
  }
  if (edit.layer.keys) {
    auto keys = *edit.layer.keys;
    keys[edit.frame] = edit.pose;
    WriteTrackKeys(app, edit.layer, keys);
  }
}

std::vector<std::pair<MotionLayer, MotionPose>> CollectActiveIkBatch(
    const std::optional<MotionStageGesture>& gesture) {
  if (!gesture || !gesture->isIk || gesture->ikChain.empty()) {
    return {};
  }
  std::vector<std::pair<MotionLayer, MotionPose>> batch;
  batch.reserve(gesture->ikChain.size());
  for (const auto& entry : gesture->ikChain) {
    batch.emplace_back(entry.layer, entry.currentPose);
  }
  return batch;
}

bool RenderUnavailableMotionNotice(const MotionLayer* active, float fieldY) {
  if (!active) {
    return true;
  }
  if (!active->keys || active->locked) {
    Caption(16.0f, fieldY + 6.0f, active->locked ? "Layer locked" : "Unsupported motion track",
            EditorTheme::Active().textMuted);
    return true;
  }
  return false;
}

void DrawAnimateSelectionDiamond(ImVec2 lo, ImVec2 hi, bool selected) {
  const auto& theme = EditorTheme::Active();
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
  auto* draw = ImGui::GetWindowDrawList();
  if (hot || selected) {
    draw->AddRectFilled(lo, hi, selected ? WithAlpha(theme.accentDefault, 42) : theme.surfaceHover,
                        4.0f);
  }
  const ImVec2 center = (lo + hi) * 0.5f;
  const ImU32 ink = selected || hot ? theme.accentDefault : theme.textMuted;
  if (selected) {
    Diamond(center.x, center.y, 5.0f, ink);
  } else {
    draw->AddQuad({center.x, center.y - 5.0f}, {center.x + 5.0f, center.y},
                  {center.x, center.y + 5.0f}, {center.x - 5.0f, center.y}, ink, 1.6f);
  }
  if (hot) {
    ImGui::SetTooltip("%s", selected ? "Finish posing this object" : "Animate this object");
  }
}

}  // namespace

bool EditorShell::hasMotionSkeleton() const {
  return std::any_of(motionLayers_.begin(), motionLayers_.end(),
                     [](const MotionLayer& layer) { return layer.isRotation(); });
}

void EditorShell::seekMotionFrame(int frame) {
  clearMotionGesture();
  motionFrame_ = std::clamp(frame, 0, kLastFrame);
  motionPaused_ = true;
  motionSeek_ = static_cast<double>(motionFrame_) / static_cast<double>(kFrameRate);
  window_.wakeEventLoop();
}

bool EditorShell::canToggleMotionTimeline() const {
  return !animationPreview_ && app_.hasDocument() && !showSamplePicker_;
}

void EditorShell::toggleMotionTimeline() {
  if (!canToggleMotionTimeline()) {
    return;
  }
  if (motionTimelineOpen_) {
    closeMotionTimeline();
  } else {
    openMotionTimeline();
  }
}

void DrawCanvasTimelinePill(ImVec2 min, ImVec2 max, bool animated, bool hovered) {
  const EditorTheme& theme = EditorTheme::Active();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImU32 bg = WithAlpha(hovered ? theme.surfaceHover : theme.surfaceOverlay, 238);
  draw->AddRectFilled(min, max, bg, theme.radiusControl);
  draw->AddRect(min, max, hovered ? theme.accentDefault : theme.borderStrong, theme.radiusControl,
                0, 1.0f);
  const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
  const ImU32 ink = animated ? theme.accentDefault : theme.textPrimary;
  draw->AddLine({center.x - 7.0f, center.y - 3.5f}, {center.x + 7.0f, center.y - 3.5f}, ink, 1.5f);
  draw->AddLine({center.x - 7.0f, center.y + 3.5f}, {center.x + 7.0f, center.y + 3.5f}, ink, 1.5f);
  Diamond(center.x - 2.5f, center.y - 3.5f, 2.5f, ink);
  Diamond(center.x + 3.0f, center.y + 3.5f, 2.5f, ink);
  if (animated) {
    draw->AddCircleFilled({max.x - 4.5f, min.y + 4.5f}, 2.5f, theme.accentDefault);
  }
}

bool EditorShell::hasAuthoredMotionTracks() const {
  if (!app_.hasDocument()) {
    return false;
  }
  const auto generation = app_.document().documentGeneration();
  const auto version = app_.document().currentFrameVersion();
  if (generation == motionAuthoredProbeGeneration_ && version == motionAuthoredProbeVersion_) {
    return hasAuthoredMotionTracksCache_;
  }
  auto& doc = const_cast<AsyncSVGDocument&>(app_.document()).document();
  if (auto access = doc.tryReadAccess()) {
    const auto layers = CollectLayers(doc, std::nullopt);
    hasAuthoredMotionTracksCache_ = std::any_of(
        layers.begin(), layers.end(), [](const MotionLayer& layer) { return layer.authored; });
    motionAuthoredProbeGeneration_ = generation;
    motionAuthoredProbeVersion_ = version;
  }
  return hasAuthoredMotionTracksCache_;
}

std::optional<Box2d> EditorShell::canvasTimelineControlScreenRect() const {
  if (options_.useLegacyCanvasZoomControls || !canToggleMotionTimeline() || motionTimelineOpen_) {
    return std::nullopt;
  }
  if (!motionTimelineDismissed_ && !hasAuthoredMotionTracks()) {
    return std::nullopt;
  }
  const Box2d zoomRect = canvasZoomControlScreenRect();
  const double height = zoomRect.height();
  const double width = std::max(32.0, height);
  return Box2d::FromXYWH(zoomRect.bottomRight.x + 6.0, zoomRect.topLeft.y, width, height);
}

void EditorShell::renderCanvasTimelineControl() {
  const std::optional<Box2d> rect = canvasTimelineControlScreenRect();
  if (!rect) {
    return;
  }
  const ImVec2 min(static_cast<float>(rect->topLeft.x), static_cast<float>(rect->topLeft.y));
  const ImVec2 max(static_cast<float>(rect->bottomRight.x),
                   static_cast<float>(rect->bottomRight.y));
  ImGui::SetCursorScreenPos(min);
  const bool clicked = ImGui::InvisibleButton("##canvas_timeline_control", max - min);
  const bool hovered = ImGui::IsItemHovered();
  const bool animated = hasAuthoredMotionTracks();
  if (hovered) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::SetTooltip("%s", animated ? "Show timeline (animated)" : "Show timeline");
  }
  DrawCanvasTimelinePill(min, max, animated, hovered);
  if (clicked) {
    openMotionTimeline();
    window_.wakeEventLoop();
  }
}

void EditorShell::clearMotionTimeline() {
  clearMotionGesture();
  motionHandles_.clear();
  pendingMotionKey_.reset();
  motionKeyDrag_.reset();
  motionHits_.reset();
  motionHandleTarget_.reset();
  motionTimelineOpen_ = false;
  motionTimelineFocused_ = false;
  motionPoseActive_ = false;
  motionSelectionToSync_ = false;
  motionRecording_ = false;
  motionPaused_ = false;
  motionTarget_.reset();
  motionCanvasSelection_.reset();
  motionLayers_.clear();
  motionSeek_.reset();
  motionEditNotice_.clear();
}

void EditorShell::closeMotionTimeline() {
  if (!motionTimelineOpen_) {
    return;
  }
  clearMotionTimeline();
  motionTimelineDismissed_ = true;
  animationResetPending_ = true;
  window_.wakeEventLoop();
}

void EditorShell::resetMotionDocument() {
  const bool resume = editingMotionTimeline() && app_.hasDocument() && !showSamplePicker_;
  const bool posing = posingMotionTarget();
  const int frame = motionFrame_;
  clearMotionTimeline();
  motionTimelineDismissed_ = false;
  if (resume) {
    openMotionTimeline();
    if (posing && motionTarget_) {
      selectMotionTarget(*motionTarget_);
    }
    seekMotionFrame(frame);
  }
}

void EditorShell::openMotionTimeline() {
  if (!canToggleMotionTimeline() || motionTimelineOpen_) {
    return;
  }
  motionTimelineOpen_ = true;
  motionTimelineDismissed_ = false;
  motionTracksDirty_ = true;
  motionCanvasSelection_ = app_.selectedElement();
  motionTarget_ = motionCanvasSelection_;
  motionDraftFrame_ = -1;
  const auto& doc = app_.document().document();
  const auto access = doc.tryReadAccess();
  const double seconds = access ? doc.currentTime() : std::max(0.0, animationPreviewLastTime_);
  motionFrame_ = static_cast<int>(std::round(std::clamp(seconds, 0.0, 2.0) * kFrameRate));
  motionPaused_ = true;
  animationPreviewDocumentGeneration_ = app_.document().documentGeneration();
  window_.wakeEventLoop();
}

void EditorShell::beginMotionDock(float width, float top, float height) {
  const auto size = window_.windowSize();
  const auto& theme = EditorTheme::Active();
  const ImGuiWindowFlags fixed =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
      (previousFrameWasContentOnlyCapture_ ? ImGuiWindowFlags_NoFocusOnAppearing : 0);
  ImGui::SetNextWindowPos({0.0f, top});
  ImGui::SetNextWindowSize({width, height});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::Begin("##motion_dock_host", nullptr, fixed | ImGuiWindowFlags_NoDocking);
  const ImGuiID dock = ImGui::GetID("BottomTimeline");
  ImGui::DockSpace(dock, {width, height},
                   static_cast<ImGuiDockNodeFlags>(ImGuiDockNodeFlags_NoTabBar) |
                       ImGuiDockNodeFlags_NoUndocking | ImGuiDockNodeFlags_NoDockingSplit |
                       ImGuiDockNodeFlags_NoDockingOverMe);
  ImGui::End();
  ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
  ImGui::Begin("Motion timeline", nullptr, fixed);
  ImGui::PopStyleVar(2);
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled({0.0f, top}, {width, static_cast<float>(size.y)}, theme.surfaceSunken);
  Hit("Resize timeline", 0.0f, top, width, 5.0f);
  if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
  }
  if (ImGui::IsItemActive()) {
    motionDockHeight_ = std::clamp(height - ImGui::GetIO().MouseDelta.y, 148.0f,
                                   std::max(148.0f, static_cast<float>(size.y) * 0.46f));
  }
  draw->AddLine({0.0f, top + 1.0f}, {width, top + 1.0f}, theme.borderStrong);
  draw->AddRectFilled({width * 0.5f - 18.0f, top + 2.0f}, {width * 0.5f + 18.0f, top + 4.0f},
                      theme.borderStrong, 2.0f);
}

const MotionLayer* EditorShell::activeMotionLayer() {
  syncMotionSelection();
  auto& doc = app_.document().document();
  if (auto access = doc.tryReadAccess(); access && !app_.document().hasPendingMutations()) {
    const auto version = doc.sourceVersion();
    discardStaleMotionGesture(version);
    if (app_.selectedElement() != motionCanvasSelection_) {
      leaveMotionTarget();
      motionCanvasSelection_ = app_.selectedElement();
      motionTarget_ = motionCanvasSelection_;
      motionTracksDirty_ = true;
    }
    if (motionTracksDirty_ || version != motionSourceVersion_) {
      motionLayers_ = CollectLayers(doc, motionTarget_);
      const auto match = std::find_if(motionLayers_.begin(), motionLayers_.end(),
                                      [&](const auto& row) { return row.target == motionTarget_; });
      if (match == motionLayers_.end()) {
        leaveMotionTarget();
        motionTarget_ =
            motionLayers_.empty() ? std::nullopt : std::optional(motionLayers_.front().target);
      }
      motionDraftFrame_ = -1;
      motionSourceVersion_ = version;
      motionTracksDirty_ = false;
    }
  }
  for (const auto& row : motionLayers_) {
    if (row.target == motionTarget_) {
      return &row;
    }
  }
  return nullptr;
}

void EditorShell::stepMotionKey(const MotionLayer* active, bool forward) {
  if (!active || !active->keys) {
    return;
  }
  const auto& keys = *active->keys;
  if (forward) {
    const auto next = keys.upper_bound(motionFrame_);
    seekMotionFrame(next == keys.end() ? kLastFrame : next->first);
  } else {
    const auto prev = keys.lower_bound(motionFrame_);
    seekMotionFrame(prev == keys.begin() ? 0 : std::prev(prev)->first);
  }
}

void EditorShell::toggleMotionPlayback() {
  if (motionPaused_) {
    seekMotionFrame(motionFrame_ == kLastFrame ? 0 : motionFrame_);
    motionPaused_ = false;
    motionRecording_ = false;
  } else {
    seekMotionFrame(motionFrame_);
  }
}

void EditorShell::renderMotionRecordControl(const MotionLayer* active, float x, float y) {
  const bool available =
      posingMotionTarget() && active && active->keys && !active->locked && motionPaused_;
  ImGui::BeginDisabled(!available);
  DrawAutoKey(x, y, motionRecording_);
  ImGui::EndDisabled();
}

void EditorShell::renderMotionTransport(float width, float top, const MotionLayer* active) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const float head = top + 10.0f;
  if (uiFontBold_) {
    ImGui::PushFont(uiFontBold_);
  }
  Caption(16.0f, head + 5.0f, "Timeline", theme.textPrimary);
  if (uiFontBold_) {
    ImGui::PopFont();
  }
  const float transport = width < 520.0f ? 89.0f : 154.0f;
  draw->AddLine({transport - 10.0f, head + 5.0f}, {transport - 10.0f, head + 23.0f},
                theme.borderStrong);
  if (Transport(Control::Previous, "Previous key", transport, head)) {
    stepMotionKey(active, false);
  }
  if (Transport(motionPaused_ ? Control::Play : Control::Pause, motionPaused_ ? "Play" : "Pause",
                transport + 34.0f, head)) {
    toggleMotionPlayback();
  }
  if (Transport(Control::Next, "Next key", transport + 68.0f, head)) {
    stepMotionKey(active, true);
  }
  renderMotionRecordControl(active, transport + 102.0f, head);
  DrawLoopToggle(transport + 136.0f, head, motionLoop_);
  float cursorX = transport + 176.0f;
  if (hasMotionSkeleton()) {
    DrawRigToggle(cursorX, head, showMotionRig_);
    cursorX += 38.0f;
  }
  DrawMotionFrameStatus(width, cursorX, head, motionFrame_, activeTool_ == ToolId::Bone,
                        motionLoop_);
}

void EditorShell::beginMotionRowPress(const MotionLayer& row, bool active,
                                      const MotionSheetGeometry& geometry, float mouseX) {
  if (!active && !row.locked && row.keys) {
    selectMotionTarget(row.target);
    motionDraftFrame_ = -1;
    motionEditNotice_.clear();
  }
  if (mouseX < geometry.gutter) {
    return;
  }
  const std::optional<int> snapped =
      row.keys ? NearestKeyAtCursor(geometry, *row.keys, mouseX) : std::nullopt;
  seekMotionFrame(snapped.value_or(geometry.at(mouseX)));
  if (snapped && CanDeleteMotionKey(row, *snapped)) {
    motionKeyDrag_ = MotionKeyDragState{row.target, *snapped, *snapped, false};
  }
}

bool EditorShell::updateMotionKeyDrag(const MotionLayer& row, const MotionSheetGeometry& geometry,
                                      float mouseX) {
  if (!motionKeyDrag_ || motionKeyDrag_->target != row.target) {
    return false;
  }
  const int maxFrame = row.isDrawing() ? kLastFrame : kLastFrame - 1;
  const int nextFrame = std::clamp(geometry.at(mouseX), 1, maxFrame);
  motionKeyDrag_->previewFrame = nextFrame;
  motionKeyDrag_->moved |= nextFrame != motionKeyDrag_->originalFrame;
  ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
  return true;
}

void EditorShell::finishMotionKeyDrag(const MotionLayer& row) {
  if (!motionKeyDrag_ || motionKeyDrag_->target != row.target) {
    return;
  }
  const MotionKeyDragState finished = *motionKeyDrag_;
  motionKeyDrag_.reset();
  if (!finished.moved || !row.keys || !row.keys->contains(finished.originalFrame)) {
    return;
  }
  auto keys = *row.keys;
  MotionPose movedPose = keys.at(finished.originalFrame);
  keys.erase(finished.originalFrame);
  keys[finished.previewFrame] = std::move(movedPose);
  commitMotionKeys(row, std::move(keys), finished.previewFrame);
}

void UpdateMotionRowHoverCursor(const MotionLayer& row, const MotionSheetGeometry& geometry,
                                float mouseX) {
  if (ImGui::IsItemHovered() && mouseX >= geometry.gutter && row.keys && !row.locked &&
      NearestKeyAtCursor(geometry, *row.keys, mouseX)) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  }
}

void EditorShell::handleMotionRowPress(const MotionLayer& row, bool active,
                                       const MotionSheetGeometry& geometry) {
  const float mouseX = ImGui::GetMousePos().x;
  UpdateMotionRowHoverCursor(row, geometry, mouseX);
  if (ImGui::IsItemActivated()) {
    beginMotionRowPress(row, active, geometry, mouseX);
  } else if (ImGui::IsItemActive()) {
    if (!updateMotionKeyDrag(row, geometry, mouseX) && ImGui::IsMouseDragging(0) &&
        mouseX >= geometry.gutter) {
      seekMotionFrame(geometry.at(mouseX));
    }
  } else if (ImGui::IsItemDeactivated()) {
    finishMotionKeyDrag(row);
  }
}

void EditorShell::renderMotionLayer(std::size_t index, const MotionSheetGeometry& geometry) {
  const float width = geometry.width;
  const auto& row = motionLayers_[index];
  const bool active = posingMotionTarget() && row.target == motionTarget_;
  const float y = ImGui::GetCursorScreenPos().y;
  ImGui::PushID(static_cast<int>(index));
  Hit("Layer", 0.0f, y, width - 12.0f, 31.0f);
  const bool hover = ImGui::IsItemHovered();
  handleMotionRowPress(row, active, geometry);
  DrawMotionRow(geometry, row, active, hover, y, motionFrame_, motionKeyDrag_);
  if (active && motionGesture_ && motionGesture_->moved && !motionGesture_->held &&
      !pendingMotionKey_) {
    const float x = geometry.x(motionFrame_);
    auto* draw = ImGui::GetWindowDrawList();
    Diamond(x, y + 15.0f, 6.0f, EditorTheme::Active().surfaceCanvas);
    draw->AddQuad({x, y + 9.0f}, {x + 6.0f, y + 15.0f}, {x, y + 21.0f}, {x - 6.0f, y + 15.0f},
                  EditorTheme::Active().accentDefault, 2.0f);
  }
  ImGui::PopID();
  ImGui::SetCursorScreenPos({0.0f, y + 32.0f});
}

void EditorShell::renderMotionSheet(const MotionSheetGeometry& geometry) {
  const float width = geometry.width;
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  DrawRuler(geometry, motionFrame_);
  Hit("Scrub frames", geometry.gutter, geometry.rulerY, width - geometry.gutter, 28.0f);
  if (ImGui::IsItemActive()) {
    seekMotionFrame(geometry.at(ImGui::GetMousePos().x));
  }
  const float rowsTop = geometry.rulerY + 28.0f;
  const float sheetHeight = std::max(1.0f, geometry.bottom - rowsTop);
  ImGui::SetCursorScreenPos({0.0f, rowsTop});
  ImGui::BeginChild("Tracks", {width, sheetHeight}, ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground);
  auto* rows = ImGui::GetWindowDrawList();
  for (std::size_t i = 0; i < motionLayers_.size(); ++i) {
    renderMotionLayer(i, geometry);
  }
  if (motionLayers_.empty()) {
    Caption(16.0f, rowsTop + 7.0f,
            motionTracksDirty_
                ? "Loading tracks..."
                : "Select artwork and use the diamond beside Transform to animate it.",
            theme.textMuted);
  }
  rows->AddLine({geometry.x(motionFrame_), rowsTop}, {geometry.x(motionFrame_), geometry.bottom},
                theme.accentDefault, 1.5f);
  ImGui::Dummy({1.0f, 1.0f});
  ImGui::EndChild();
  draw->AddLine({geometry.gutter, geometry.rulerY}, {geometry.gutter, geometry.bottom},
                theme.borderStrong);
  DrawPlayhead(geometry, motionFrame_);
}

bool EditorShell::stageSetKeyShortcut() const {
  return motionPaused_ &&
         (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) || motionGesture_) &&
         !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F6, false);
}

void EditorShell::discardStaleMotionGesture(std::uint64_t version) {
  if (motionGesture_ && motionGesture_->sourceVersion != version) {
    clearMotionGesture();
  }
}

bool RenderRevertDraftButton(float fieldY, float& x) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const ImVec2 pos{x + 4.0f, fieldY};
  const bool revert = Hit("Revert draft pose", pos.x, pos.y, 58.0f, 28.0f);
  const bool hot = ImGui::IsItemHovered();
  draw->AddRectFilled(pos, {pos.x + 58.0f, pos.y + 28.0f},
                      hot ? theme.surfaceHover : theme.surfaceRaised, 4.0f);
  draw->AddRect(pos, {pos.x + 58.0f, pos.y + 28.0f}, theme.warning, 4.0f);
  Caption(pos.x + 10.0f, pos.y + 6.0f, "Revert", theme.textPrimary);
  if (hot) {
    ImGui::SetTooltip("Discard uncommitted stage pose");
  }
  x += 68.0f;
  return revert;
}

bool DrawMotionEaseButton(float easeX, float fieldY, float buttonWidth, bool canEase,
                          const Curve& activeEase, std::optional<int> targetEaseFrame,
                          int motionFrame) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  ImGui::BeginDisabled(!canEase);
  const bool clicked = Hit("Outgoing ease", easeX, fieldY, buttonWidth, 28.0f);
  const ImU32 ink = canEase ? theme.accentDefault : theme.textMuted;
  draw->AddRectFilled({easeX, fieldY}, {easeX + buttonWidth, fieldY + 28.0f}, theme.surfaceRaised,
                      4.0f);
  const ImVec2 a{easeX + 9.0f, fieldY + 20.0f};
  const ImVec2 b{easeX + 31.0f, fieldY + 7.0f};
  const auto point = [&](int i) {
    return ImVec2(a.x + (b.x - a.x) * static_cast<float>(activeEase[i]),
                  a.y + (b.y - a.y) * static_cast<float>(activeEase[i + 1]));
  };
  draw->AddBezierCubic(a, point(0), point(2), b, ink, 2.0f);
  Caption(easeX + 38.0f, fieldY + 6.0f, CurveName(activeEase),
          canEase ? theme.textPrimary : theme.textMuted);
  if (ImGui::IsItemHovered()) {
    if (canEase && *targetEaseFrame != motionFrame) {
      ImGui::SetTooltip("Change outgoing tween from frame %d", *targetEaseFrame + 1);
    } else {
      ImGui::SetTooltip("Change the outgoing tween");
    }
  }
  ImGui::EndDisabled();
  return clicked;
}

bool IsValidMotionPoseInput(const MotionLayer& layer, const MotionPose& pose, bool ease,
                            const float (&offset)[2]) {
  if (!layer.keys || layer.locked) {
    return false;
  }
  if (!ease && !layer.isDrawing() && (!std::isfinite(offset[0]) || !std::isfinite(offset[1]))) {
    return false;
  }
  return !layer.isDrawing() || (!pose.ref.empty() && pose.ref.front() == '#');
}

bool EditorShell::hasUncommittedMotionDraft() const {
  return motionGesture_ && motionGesture_->moved && !motionGesture_->held && !motionRecording_ &&
         !pendingMotionKey_;
}

bool EditorShell::renderMotionPoseFields(const MotionLayer& layer, float fieldY, bool compact,
                                         float& x) {
  const auto& theme = EditorTheme::Active();
  if (layer.isDrawing()) {
    if (auto nextPose = RenderDrawingCelCombo(layer, motionFrame_, fieldY, compact, x)) {
      commitMotionPose(layer, std::move(*nextPose), false);
      return true;
    }
    return false;
  }

  if (!compact) {
    Caption(x, fieldY + 6.0f, layer.isRotation() ? "Rotation" : "Position", theme.textMuted);
    x += 72.0f;
  }
  const float fieldWidth = PoseFieldWidth(layer.isRotation(), compact);
  bool finishedEdit =
      DrawAxisInput(layer.isRotation() ? "deg" : "X", motionOffset_[0], x, fieldY, fieldWidth);
  if (!layer.isRotation()) {
    finishedEdit |= DrawAxisInput("Y", motionOffset_[1], x, fieldY, fieldWidth);
  }
  const bool apply =
      KeyActionButton(KeyAction::SetKey, x + 4.0f, fieldY, 40.0f, hasUncommittedMotionDraft()) ||
      stageSetKeyShortcut();
  x += 48.0f;
  return apply ||
         ShouldRecordPose(motionRecording_, finishedEdit, *layer.keys, motionFrame_, motionOffset_);
}

void EditorShell::renderMotionDraftActions(const MotionLayer& layer, float fieldY, bool compact,
                                           float& x) {
  const bool canDelete = CanDeleteMotionKey(layer, motionFrame_);
  ImGui::BeginDisabled(!canDelete);
  const bool deleteClicked = KeyActionButton(KeyAction::DeleteKey, x + 2.0f, fieldY, 36.0f);
  ImGui::EndDisabled();
  x += 44.0f;
  if (deleteClicked && layer.keys) {
    auto keys = *layer.keys;
    keys.erase(motionFrame_);
    commitMotionKeys(layer, std::move(keys));
  }
  if (!hasUncommittedMotionDraft() || compact) {
    return;
  }
  if (RenderRevertDraftButton(fieldY, x)) {
    seekMotionFrame(motionFrame_);
  }
}

bool EditorShell::renderMotionEase(const MotionLayer& layer, float width, float x, float fieldY,
                                   std::optional<int>& targetEaseFrame) {
  targetEaseFrame = ActiveEaseKeyFrame(layer, motionFrame_);
  if (layer.isDrawing()) {
    return false;
  }
  const bool compact = width < 640.0f;
  const bool canEase = targetEaseFrame.has_value();
  const Curve activeEase = canEase ? layer.keys->at(*targetEaseFrame).ease : kSmooth;
  const float easeX = compact ? x : std::max(x + 62.0f, width - 151.0f);
  if (!compact) {
    Caption(easeX - 52.0f, fieldY + 6.0f, "Tween", EditorTheme::Active().textMuted);
  }
  if (easeX + 88.0f > width) {
    return false;
  }
  const float buttonWidth = compact ? 86.0f : 133.0f;
  if (DrawMotionEaseButton(easeX, fieldY, buttonWidth, canEase, activeEase, targetEaseFrame,
                           motionFrame_)) {
    motionCurveDraft_ = activeEase;
    ImGui::OpenPopup("Tween curve");
  }
  ImGui::SetNextWindowPos({std::clamp(easeX, 4.0f, std::max(4.0f, width - 284.0f)), fieldY - 8.0f},
                          ImGuiCond_Appearing, {0.0f, 1.0f});
  ImGui::SetNextWindowSize({276.0f, 234.0f});
  bool applied = false;
  if (ImGui::BeginPopup("Tween curve",
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
    applied = EditCurve(motionCurveDraft_);
    ImGui::EndPopup();
  }
  return applied;
}

void EditorShell::commitMotionPose(const MotionLayer& layer, MotionPose pose, bool ease,
                                   std::optional<int> targetFrame) {
  if (!IsValidMotionPoseInput(layer, pose, ease, motionOffset_)) {
    return;
  }
  if (ease) {
    pose.ease = motionCurveDraft_;
  } else if (!layer.isDrawing()) {
    pose.x = motionOffset_[0];
    pose.y = motionOffset_[1];
  }
  pendingMotionKey_ = PendingMotionKey{
      .layer = layer,
      .pose = std::move(pose),
      .batchUpdates = {},
      .replacementKeys = std::nullopt,
      .seekFrameAfterApply = std::nullopt,
      .frame = targetFrame.value_or(motionFrame_),
      .generation = app_.document().documentGeneration(),
      .sourceVersion = motionSourceVersion_,
  };
  applyPendingMotionKey();
}

void EditorShell::commitMotionKeys(const MotionLayer& layer, std::map<int, MotionPose> keys,
                                   std::optional<int> seekFrameAfterApply) {
  if (!layer.keys || layer.locked || keys.empty()) {
    return;
  }
  pendingMotionKey_ = PendingMotionKey{
      .layer = layer,
      .pose = {},
      .batchUpdates = {},
      .replacementKeys = std::move(keys),
      .seekFrameAfterApply = seekFrameAfterApply,
      .frame = seekFrameAfterApply.value_or(motionFrame_),
      .generation = app_.document().documentGeneration(),
      .sourceVersion = motionSourceVersion_,
  };
  applyPendingMotionKey();
}

void EditorShell::commitMotionBatch(std::vector<std::pair<MotionLayer, MotionPose>> updates) {
  std::vector<std::pair<MotionLayer, MotionPose>> validUpdates;
  validUpdates.reserve(updates.size());
  for (auto& [layer, pose] : updates) {
    if (!layer.keys || layer.locked || !std::isfinite(pose.x) || !std::isfinite(pose.y)) {
      continue;
    }
    validUpdates.emplace_back(std::move(layer), std::move(pose));
  }
  if (validUpdates.empty()) {
    return;
  }
  pendingMotionKey_ = PendingMotionKey{
      .layer = validUpdates.back().first,
      .pose = validUpdates.back().second,
      .batchUpdates = std::move(validUpdates),
      .frame = motionFrame_,
      .generation = app_.document().documentGeneration(),
      .sourceVersion = motionSourceVersion_,
  };
  applyPendingMotionKey();
}

void EditorShell::applyPendingMotionKey() {
  if (!pendingMotionKey_) {
    return;
  }
  if (!app_.hasDocument() ||
      app_.document().documentGeneration() != pendingMotionKey_->generation) {
    pendingMotionKey_.reset();
    return;
  }
  auto& doc = app_.document().document();
  auto access = doc.tryWriteAccess();
  if (!access) {
    window_.wakeEventLoop();
    return;
  }
  auto edit = std::move(*pendingMotionKey_);
  pendingMotionKey_.reset();
  if (doc.sourceVersion() != edit.sourceVersion) {
    motionEditNotice_ = "Artwork changed. Select the pose again.";
    clearMotionGesture();
    return;
  }
  app_.recordDocumentSourceUndoOnNextFlush("Edit motion keys", edit.layer.target,
                                           std::string(doc.source()), true);
  ApplyPendingMotionUpdates(app_, edit);
  if (motionGesture_ && motionGesture_->moved) {
    const auto version = PostReleaseSettleTargetVersion(app_.document().currentFrameVersion(),
                                                        app_.document().hasPendingMutations());
    renderCoordinator_.compositedPresentation().beginSettling(selectTool_.activeDragPreview(),
                                                              version);
  }
  motionTracksDirty_ = true;
  motionEditNotice_.clear();
  seekMotionFrame(edit.seekFrameAfterApply.value_or(motionFrame_));
}

void EditorShell::renderMotionBindAction(const MotionLayer& layer, float fieldY, float& x) {
  if (layer.isRotation() && canBindSelectionToBone(layer.target) &&
      RenderBindArtworkButton(fieldY, x)) {
    bindSelectionToBone(layer.target);
  }
}

void EditorShell::commitMotionInspectorAction(const MotionLayer& active, const MotionPose& pose,
                                              bool apply, bool ease,
                                              std::optional<int> targetEaseFrame) {
  if (ease && targetEaseFrame && active.keys && active.keys->contains(*targetEaseFrame)) {
    commitMotionPose(active, active.keys->at(*targetEaseFrame), true, *targetEaseFrame);
    return;
  }
  if (!apply || active.isDrawing()) {
    return;
  }
  if (auto batch = CollectActiveIkBatch(motionGesture_); !batch.empty()) {
    commitMotionBatch(std::move(batch));
  } else {
    commitMotionPose(active, pose, false);
  }
}

void EditorShell::renderMotionInspector(const MotionLayer* active, float width, float bottom) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled({0.0f, bottom}, {width, bottom + 49.0f}, theme.surfaceBase);
  draw->AddLine({0.0f, bottom}, {width, bottom}, theme.borderStrong);
  const float fieldY = bottom + 10.0f;
  if (RenderUnavailableMotionNotice(active, fieldY)) {
    return;
  }
  const Pose pose = SampleMotionPose(*active->keys, motionFrame_);
  if (motionDraftFrame_ != motionFrame_) {
    motionOffset_[0] = pose.x;
    motionOffset_[1] = pose.y;
    motionDraftFrame_ = motionFrame_;
  }
  const bool compact = width < 640.0f;
  float x = compact ? 8.0f : 16.0f;
  ImGui::BeginDisabled(!motionPaused_);
  const bool apply = renderMotionPoseFields(*active, fieldY, compact, x);
  renderMotionDraftActions(*active, fieldY, compact, x);
  if (!compact) {
    renderMotionBindAction(*active, fieldY, x);
  }
  std::optional<int> targetEaseFrame;
  const bool ease = renderMotionEase(*active, width, x, fieldY, targetEaseFrame);
  ImGui::EndDisabled();
  commitMotionInspectorAction(*active, pose, apply, ease, targetEaseFrame);
  if (!compact && !motionEditNotice_.empty()) {
    Caption(x + 12.0f, fieldY + 6.0f, motionEditNotice_, theme.warning);
  }
}

void EditorShell::renderFrameSidebars() {
  ImGui::BeginDisabled(animationPreview_);
  renderSidebars();
  ImGui::EndDisabled();
}

void EditorShell::renderAnimateSelectionAction() {
  if (!canToggleMotionTimeline() || app_.selectedElements().size() != 1u) {
    return;
  }
  const auto target = *app_.selectedElement();
  const bool selected = posingMotionTarget() && motionTarget_ == target;
  ImGui::SameLine();
  const float width = 28.0f;
  ImGui::SetCursorPosX(
      std::max(ImGui::GetCursorPosX(), ImGui::GetWindowContentRegionMax().x - width));
  const bool clicked = ImGui::InvisibleButton("Animate selection###animate_selection",
                                              {width, 22.0f}, ImGuiButtonFlags_EnableNav);
  const ImVec2 lo = ImGui::GetItemRectMin();
  const ImVec2 hi = ImGui::GetItemRectMax();
  motionActionRect_ = Box2d::FromXYWH(lo.x, lo.y, hi.x - lo.x, hi.y - lo.y);
  DrawAnimateSelectionDiamond(lo, hi, selected);
  if (clicked) {
    toggleSelectedMotionTarget(target, selected);
  }
}

void EditorShell::toggleSelectedMotionTarget(svg::SVGElement target, bool selected) {
  if (selected) {
    leaveMotionTarget();
    return;
  }
  openMotionTimeline();
  if (editingMotionTimeline()) {
    selectMotionTarget(target);
  }
}

int MotionFrameStepDelta(bool shift) {
  if (ImGui::IsKeyPressed(ImGuiKey_Comma, true) ||
      (!shift && ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true))) {
    return -1;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Period, true) ||
      (!shift && ImGui::IsKeyPressed(ImGuiKey_RightArrow, true))) {
    return 1;
  }
  return 0;
}

int MotionKeyStepDelta(bool shift) {
  if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false) ||
      (shift && ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false))) {
    return -1;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_RightBracket, false) ||
      (shift && ImGui::IsKeyPressed(ImGuiKey_RightArrow, false))) {
    return 1;
  }
  return 0;
}

bool TimelineShortcutsEligible() {
  return ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
         !ImGui::GetIO().WantTextInput && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
}

bool DeleteKeyShortcutPressed() {
  return ImGui::IsKeyPressed(ImGuiKey_Delete, false) ||
         ImGui::IsKeyPressed(ImGuiKey_Backspace, false);
}

bool EditorShell::handleMotionNavigationShortcut(const MotionLayer* active, bool shift) {
  if (const int frameDelta = MotionFrameStepDelta(shift); frameDelta != 0) {
    seekMotionFrame(motionFrame_ + frameDelta);
    return true;
  }
  if (const int keyDelta = MotionKeyStepDelta(shift); keyDelta != 0) {
    stepMotionKey(active, keyDelta > 0);
    return true;
  }
  return false;
}

bool EditorShell::consumeMotionTimelineDeleteShortcut() {
  if (!editingMotionTimeline() || !motionTimelineFocused_ || !DeleteKeyShortcutPressed()) {
    return false;
  }
  if (ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
    return false;
  }
  const MotionLayer* active = activeMotionLayer();
  if (motionPaused_ && active && CanDeleteMotionKey(*active, motionFrame_)) {
    auto keys = *active->keys;
    keys.erase(motionFrame_);
    commitMotionKeys(*active, std::move(keys));
  }
  return true;
}

void EditorShell::handleMotionTimelineShortcuts(const MotionLayer* active) {
  if (!TimelineShortcutsEligible()) {
    return;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Space, false) && !ImGui::IsMouseDown(0)) {
    toggleMotionPlayback();
    return;
  }
  (void)handleMotionNavigationShortcut(active, ImGui::GetIO().KeyShift);
}

void EditorShell::updateMotionTransportFrame() {
  if (!motionPaused_ && !motionSeek_) {
    motionFrame_ =
        static_cast<int>(std::round(std::clamp(animationPreviewLastTime_, 0.0, 2.0) * kFrameRate));
    if (animationPreviewLastTime_ >= 2.0) {
      if (motionLoop_) {
        motionFrame_ = 0;
        animationResetPending_ = true;
        window_.wakeEventLoop();
      } else {
        seekMotionFrame(kLastFrame);
      }
    }
  }
}

void EditorShell::renderMotionTimeline() {
  if (!editingMotionTimeline() || contentOnlyCaptureThisFrame_) {
    return;
  }
  if (!app_.hasDocument() ||
      app_.document().documentGeneration() != animationPreviewDocumentGeneration_) {
    return;
  }
  const auto size = window_.windowSize();
  const float width = static_cast<float>(size.x);
  const float top = motionDockTop_;
  const float height = static_cast<float>(size.y) - top;
  if (width < 180.0f || height < 64.0f) {
    return;
  }
  beginMotionDock(width, top, height);
  motionTimelineFocused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
  const MotionLayer* active = activeMotionLayer();
  updateMotionTransportFrame();
  handleMotionTimelineShortcuts(active);
  renderMotionTransport(width, top, active);
  const bool close = Transport(Control::Close, "Close timeline", width - 44.0f, top + 10.0f);
  const MotionSheetGeometry geometry{
      width, std::clamp(width * 0.20f, 108.0f, 220.0f), top + 46.0f,
      static_cast<float>(size.y) - (posingMotionTarget() ? 49.0f : 1.0f)};
  renderMotionSheet(geometry);
  if (posingMotionTarget()) {
    renderMotionInspector(activeMotionLayer(), width, geometry.bottom);
  }
  ImGui::End();
  if (close) {
    closeMotionTimeline();
  }
}

}  // namespace donner::editor
