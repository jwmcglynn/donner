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
#include "donner/svg/SVGAnimateTransformElement.h"
#include "donner/svg/SVGSVGElement.h"

namespace donner::editor {
namespace {

constexpr int kFrameRate = 24;
constexpr int kLastFrame = 48;
constexpr std::string_view kChannelAttr = "data-donner-motion";
constexpr std::string_view kPositionChannel = "position";
using Curve = std::array<double, 4>;
constexpr Curve kLinear{0.0, 0.0, 1.0, 1.0};
constexpr Curve kSmooth{0.333333, 0.0, 0.666667, 1.0};
constexpr Curve kEaseIn{0.42, 0.0, 1.0, 1.0};
constexpr Curve kEaseOut{0.0, 0.0, 0.58, 1.0};

const char* CurveName(const Curve& curve) {
  if (curve == kSmooth) {
    return "Smooth";
  }
  if (curve == kLinear) {
    return "Linear";
  }
  if (curve == kEaseIn) {
    return "Ease in";
  }
  if (curve == kEaseOut) {
    return "Ease out";
  }
  return "Custom";
}

using Pose = MotionPose;
using Keys = std::map<int, Pose>;

std::string Attribute(const svg::SVGElement& element, std::string_view name) {
  const auto value = element.getAttribute(name);
  return value ? value->str() : std::string();
}

std::optional<svg::SVGElement> MotionTrack(const svg::SVGElement& target) {
  for (auto child = target.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == svg::ElementType::AnimateTransform &&
        child->getAttribute(kChannelAttr).has_value()) {
      return child;
    }
  }
  return std::nullopt;
}

bool ReadNumber(std::istringstream& input, float& number) {
  return (input >> number) && std::isfinite(number);
}

bool AtEnd(std::istringstream& input) {
  input >> std::ws;
  return input.eof();
}

bool IsSupportedPositionTrack(const svg::SVGElement& track) {
  if (Attribute(track, kChannelAttr) != kPositionChannel) {
    return false;
  }
  for (const auto& [name, expected] : {std::pair{"dur", "2s"},
                                       {"calcMode", "spline"},
                                       {"additive", "sum"},
                                       {"fill", "freeze"},
                                       {"attributeName", "transform"},
                                       {"type", "translate"}}) {
    if (Attribute(track, name) != expected) {
      return false;
    }
  }
  for (const auto* name :
       {"begin", "end", "repeatCount", "repeatDur", "href", "from", "to", "by", "min", "max"}) {
    if (track.getAttribute(name)) {
      return false;
    }
  }
  return !track.getAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
}

std::optional<int> KeyFrame(std::string_view text) {
  std::istringstream input{std::string(text)};
  input.imbue(std::locale::classic());
  float t = 0.0f;
  if (!ReadNumber(input, t) || !AtEnd(input) || t < 0.0f || t > 1.0f) {
    return std::nullopt;
  }
  const int frame = static_cast<int>(std::round(t * kLastFrame));
  if (std::abs(t * kLastFrame - frame) > 0.001f) {
    return std::nullopt;
  }
  return frame;
}

bool ReadPose(std::string_view value, Pose& pose) {
  std::istringstream point{std::string(value)};
  point.imbue(std::locale::classic());
  return ReadNumber(point, pose.x) && ReadNumber(point, pose.y) && AtEnd(point);
}

bool ReadCurve(std::string_view text, Curve& curve) {
  std::istringstream input{std::string(text)};
  input.imbue(std::locale::classic());
  for (double& v : curve) {
    if (!(input >> v) || !std::isfinite(v) || v < 0.0 || v > 1.0) {
      return false;
    }
  }
  return AtEnd(input);
}

bool ReadKey(Keys& keys, std::string_view time, std::string_view value, std::string_view ease) {
  const auto frame = KeyFrame(time);
  if (!frame || (!keys.empty() && keys.rbegin()->first >= *frame)) {
    return false;
  }
  Pose pose;
  if (!ReadPose(value, pose) || (!ease.empty() && !ReadCurve(ease, pose.ease))) {
    return false;
  }
  keys.emplace(*frame, pose);
  return true;
}

std::optional<Keys> DecodeKeys(const std::string& values, const std::string& times,
                               const std::string& splines) {
  const auto points = StringUtils::Split(values, ';');
  const auto offsets = StringUtils::Split(times, ';');
  const auto eases = StringUtils::Split(splines, ';');
  if (points.size() < 2 || points.size() > kLastFrame + 1 || offsets.size() != points.size() ||
      eases.size() + 1 != points.size()) {
    return std::nullopt;
  }
  Keys keys;
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (!ReadKey(keys, offsets[i], points[i], i < eases.size() ? eases[i] : std::string_view())) {
      return std::nullopt;
    }
  }
  if (!keys.contains(0) || !keys.contains(kLastFrame)) {
    return std::nullopt;
  }
  return keys;
}

std::optional<Keys> ReadKeys(const svg::SVGElement& track) {
  if (!IsSupportedPositionTrack(track)) {
    return std::nullopt;
  }
  return DecodeKeys(Attribute(track, "values"), Attribute(track, "keyTimes"),
                    Attribute(track, "keySplines"));
}

bool IsLocked(const svg::SVGElement& element) {
  for (std::optional<svg::SVGElement> current = element; current;
       current = current->parentElement()) {
    if (Attribute(*current, "data-donner-locked") == "true") {
      return true;
    }
  }
  return false;
}

void WriteKeys(EditorApp& app, const svg::SVGElement& target, std::optional<svg::SVGElement> track,
               const Keys& keys) {
  auto& document = app.document().document();
  std::ostringstream values;
  std::ostringstream times;
  std::ostringstream eases;
  values.imbue(std::locale::classic());
  times.imbue(std::locale::classic());
  eases.imbue(std::locale::classic());
  values.precision(9);
  eases.precision(9);
  times.precision(9);
  for (const auto& [frame, pose] : keys) {
    if (frame != 0) {
      values << ';';
      times << ';';
    }
    values << pose.x << ' ' << pose.y;
    times << static_cast<double>(frame) / kLastFrame;
    if (frame != kLastFrame) {
      if (frame != 0) {
        eases << ';';
      }
      eases << pose.ease[0] << ' ' << pose.ease[1] << ' ' << pose.ease[2] << ' ' << pose.ease[3];
    }
  }
  app.recordDocumentSourceUndoOnNextFlush("Edit motion keys", target,
                                          std::string(document.source()), true);
  const bool create = !track;
  if (create) {
    track = svg::SVGAnimateTransformElement::Create(document);
    track->setAttribute(kChannelAttr, kPositionChannel);
    track->setAttribute("attributeName", "transform");
    track->setAttribute("type", "translate");
    track->setAttribute("additive", "sum");
    track->setAttribute("dur", "2s");
    track->setAttribute("calcMode", "spline");
    track->setAttribute("fill", "freeze");
  }
  for (const auto& [name, value] : {std::pair{"values", values.str()},
                                    {"keyTimes", times.str()},
                                    {"keySplines", eases.str()}}) {
    if (create) {
      track->setAttribute(name, value);
    } else {
      app.applyMutation(EditorCommand::SetAttributeCommand(*track, name, value));
    }
  }
  if (create) {
    app.applyMutation(EditorCommand::InsertElementCommand(target, *track));
  }
}

std::vector<MotionLayer> CollectLayers(svg::SVGDocument& doc,
                                       const std::optional<svg::SVGElement>& selected) {
  std::vector<MotionLayer> layers;
  std::vector<svg::SVGElement> stack{doc.svgElement()};
  bool selectionAttached = false;
  while (!stack.empty()) {
    auto current = stack.back();
    stack.pop_back();
    selectionAttached |= current == selected;
    if (current.type() == svg::ElementType::AnimateTransform &&
        current.getAttribute(kChannelAttr)) {
      const auto parent = current.parentElement();
      if (parent && MotionTrack(*parent) == current) {
        layers.push_back(SnapshotMotionLayer(*parent));
      }
    }
    for (auto child = current.lastChild(); child; child = child->previousSibling()) {
      stack.push_back(*child);
    }
  }
  if (selectionAttached && std::none_of(layers.begin(), layers.end(),
                                        [&](const auto& row) { return row.target == *selected; })) {
    layers.insert(layers.begin(), SnapshotMotionLayer(*selected));
  }
  return layers;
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
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
  if (hot) {
    draw->AddRectFilled({x, y}, {x + 32.0f, y + 28.0f}, theme.surfaceHover, 5.0f);
  }
  const ImU32 ink = hot ? theme.textPrimary : theme.textMuted;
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

enum class KeyAction { SetKey, ApplyEase };

bool KeyActionButton(KeyAction action, float x, float y, float width) {
  const char* label = action == KeyAction::SetKey ? "Set key (F6)" : "Apply ease";
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const bool pressed = Hit(label, x, y, width, 28.0f);
  const bool hot = ImGui::IsItemHovered();
  draw->AddRectFilled({x, y}, {x + width, y + 28.0f}, hot ? theme.accentHover : theme.accentDefault,
                      5.0f);
  const ImVec2 center{x + width * 0.5f, y + 14.0f};
  if (action == KeyAction::SetKey) {
    Diamond(center.x - 2.0f, center.y, 6.0f, theme.accentInk);
    draw->AddLine({center.x + 4.0f, center.y + 4.0f}, {center.x + 10.0f, center.y + 4.0f},
                  theme.accentInk, 1.6f);
    draw->AddLine({center.x + 7.0f, center.y + 1.0f}, {center.x + 7.0f, center.y + 7.0f},
                  theme.accentInk, 1.6f);
  } else {
    draw->AddLine({center.x - 7.0f, center.y}, {center.x - 2.0f, center.y + 5.0f}, theme.accentInk,
                  2.0f);
    draw->AddLine({center.x - 2.0f, center.y + 5.0f}, {center.x + 7.0f, center.y - 6.0f},
                  theme.accentInk, 2.0f);
  }
  if (hot || ImGui::IsItemFocused()) {
    ImGui::SetTooltip("%s", label);
  }
  return pressed;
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

void DrawCurvePresets(Curve& curve, float left, float strip) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  int index = 0;
  for (const auto& preset : {kLinear, kEaseIn, kEaseOut, kSmooth}) {
    const float x = left + 58.0f * static_cast<float>(index++);
    const char* name = CurveName(preset);
    if (Hit(name, x, strip, 54.0f, 24.0f)) {
      curve = preset;
    }
    draw->AddRectFilled({x, strip}, {x + 54.0f, strip + 24.0f},
                        preset == curve ? theme.surfaceActive : theme.surfaceRaised, 4.0f);
    const ImVec2 start{x + 12.0f, strip + 18.0f};
    const ImVec2 end{x + 42.0f, strip + 5.0f};
    const auto point = [&](std::size_t i) {
      return ImVec2(start.x + 30.0f * static_cast<float>(preset[i]),
                    start.y - 13.0f * static_cast<float>(preset[i + 1]));
    };
    draw->AddBezierCubic(start, point(0), point(2), end,
                         preset == curve ? theme.accentHover : theme.textMuted, 2.0f);
    if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) {
      ImGui::SetTooltip("%s", name);
    }
  }
}

bool EditCurve(Curve& curve) {
  const auto& theme = EditorTheme::Active();
  ImGui::TextUnformatted("Outgoing ease");
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  constexpr float kWidth = 228.0f;
  constexpr float kHeight = 110.0f;
  constexpr float kPad = 12.0f;
  const auto pointAt = [&](double x, double y) {
    return ImVec2(origin.x + kPad + (kWidth - 2.0f * kPad) * static_cast<float>(x),
                  origin.y + kHeight - kPad - (kHeight - 2.0f * kPad) * static_cast<float>(y));
  };
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(origin, {origin.x + kWidth, origin.y + kHeight}, theme.surfaceSunken, 5.0f);
  for (int i = 0; i <= 4; ++i) {
    const double v = static_cast<double>(i) / 4.0;
    draw->AddLine(pointAt(v, 0.0), pointAt(v, 1.0), theme.borderSubtle);
    draw->AddLine(pointAt(0.0, v), pointAt(1.0, v), theme.borderSubtle);
  }
  const ImVec2 a = pointAt(0.0, 0.0);
  const ImVec2 b = pointAt(1.0, 1.0);
  for (int i : {0, 2}) {
    const ImVec2 knob = pointAt(curve[i], curve[i + 1]);
    Hit(i == 0 ? "Outgoing handle" : "Incoming handle", knob.x - 8.0f, knob.y - 8.0f, 16.0f, 16.0f);
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(0, 0.0f)) {
      const ImVec2 mouse = ImGui::GetMousePos();
      curve[i] = std::clamp((mouse.x - a.x) / (b.x - a.x), 0.0f, 1.0f);
      curve[i + 1] = std::clamp((mouse.y - a.y) / (b.y - a.y), 0.0f, 1.0f);
    }
    const ImVec2 at = pointAt(curve[i], curve[i + 1]);
    draw->AddLine(i == 0 ? a : b, at, theme.textMuted);
    draw->AddCircleFilled(at, 4.0f, theme.textPrimary);
  }
  draw->AddBezierCubic(a, pointAt(curve[0], curve[1]), pointAt(curve[2], curve[3]), b,
                       theme.accentDefault, 2.5f);
  const float strip = origin.y + kHeight + 6.0f;
  DrawCurvePresets(curve, origin.x, strip);
  if (Transport(Control::Close, "Cancel easing", origin.x + kWidth - 80.0f, strip + 31.0f)) {
    ImGui::CloseCurrentPopup();
  }
  if (KeyActionButton(KeyAction::ApplyEase, origin.x + kWidth - 40.0f, strip + 31.0f, 40.0f)) {
    ImGui::CloseCurrentPopup();
    return true;
  }
  return false;
}

bool DrawAxisInput(const char* axis, float& value, float& x, float fieldY, float width) {
  auto* draw = ImGui::GetWindowDrawList();
  const auto& theme = EditorTheme::Active();
  draw->AddRectFilled({x, fieldY}, {x + width, fieldY + 28.0f}, theme.surfaceRaised, 4.0f);
  Caption(x + 8.0f, fieldY + 6.0f, axis, theme.textMuted);
  ImGui::SetCursorScreenPos({x + 22.0f, fieldY + 3.0f});
  ImGui::SetNextItemWidth(width - 28.0f);
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
  const std::string id = std::string("##motion_") + axis;
  ImGui::InputFloat(id.c_str(), &value, 0.0f, 0.0f, "%.1f");
  ImGui::PopStyleColor();
  const bool committed = ImGui::IsItemDeactivatedAfterEdit();
  x += width + 8.0f;
  return committed;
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

struct MotionSheetGeometry {
  float width = 0.0f;
  float gutter = 0.0f;
  float rulerY = 0.0f;
  float bottom = 0.0f;

  float first() const { return gutter + 12.0f; }
  float last() const { return std::max(first() + 1.0f, width - 16.0f); }
  float x(int frame) const {
    return first() +
           (last() - first()) * static_cast<float>(frame) / static_cast<float>(kLastFrame);
  }
  int at(float px) const {
    const float ratio = std::clamp((px - first()) / (last() - first()), 0.0f, 1.0f);
    return static_cast<int>(std::round(ratio * static_cast<float>(kLastFrame)));
  }
};

namespace {

void DrawRuler(const MotionSheetGeometry& geometry, int activeFrame) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled({0.0f, geometry.rulerY}, {geometry.width, geometry.rulerY + 28.0f},
                      theme.surfaceBase);
  draw->AddLine({0.0f, geometry.rulerY}, {geometry.width, geometry.rulerY}, theme.borderStrong);
  draw->AddLine({0.0f, geometry.rulerY + 28.0f}, {geometry.width, geometry.rulerY + 28.0f},
                theme.borderSubtle);
  Caption(16.0f, geometry.rulerY + 6.0f, "Tracks", theme.textMuted);
  for (int frame = 0; frame <= kLastFrame; ++frame) {
    const float x = geometry.x(frame);
    const bool major = frame % 12 == 0;
    const bool medium = frame % 6 == 0;
    const float tickTop = major ? 17.0f : (medium ? 20.0f : 23.0f);
    draw->AddLine({x, geometry.rulerY + tickTop}, {x, geometry.rulerY + 28.0f},
                  major ? theme.borderStrong : theme.borderSubtle);
    if (major && std::abs(frame - activeFrame) > 1) {
      Caption(x - 4.0f, geometry.rulerY + 2.0f, std::to_string(frame + 1), theme.textMuted);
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

void DrawMotionRow(const MotionSheetGeometry& geometry, const MotionLayer& row, bool active,
                   bool hover, float y, int frame) {
  const auto& theme = EditorTheme::Active();
  auto* rows = ImGui::GetWindowDrawList();
  const float width = geometry.width;
  if (active || hover) {
    rows->AddRectFilled(
        {0.0f, y}, {width, y + 30.0f},
        active ? WithAlpha(theme.accentDefault, 24) : WithAlpha(theme.surfaceHover, 150));
  }
  if (active) {
    rows->AddRectFilled({0.0f, y}, {3.0f, y + 30.0f}, theme.accentDefault);
  }
  const ImU32 keyColor = active ? theme.accentDefault : theme.textMuted;
  Diamond(16.0f, y + 15.0f, 3.0f, keyColor);
  rows->PushClipRect({25.0f, y}, {geometry.gutter - 4.0f, y + 30.0f}, true);
  Caption(28.0f, y + 7.0f, row.name, theme.textPrimary);
  rows->PopClipRect();
  if (row.keys) {
    rows->AddRectFilled({geometry.first(), y + 9.0f}, {geometry.last(), y + 21.0f},
                        WithAlpha(theme.accentDefault, active ? 62 : 24), 3.0f);
    for (const auto& [keyFrame, pose] : *row.keys) {
      Diamond(geometry.x(keyFrame), y + 15.0f, keyFrame == frame && active ? 6.0f : 4.0f, keyColor);
    }
  }
  rows->AddLine({0.0f, y + 30.0f}, {width, y + 30.0f}, theme.borderSubtle);
}

}  // namespace

MotionPose SampleMotionPose(const std::map<int, MotionPose>& keys, int frame) {
  if (keys.empty()) {
    return {};
  }
  const auto exact = keys.find(frame);
  if (exact != keys.end()) {
    return exact->second;
  }
  const auto next = keys.upper_bound(frame);
  if (next == keys.begin()) {
    return next->second;
  }
  if (next == keys.end()) {
    return std::prev(next)->second;
  }
  const auto prev = std::prev(next);
  const double local =
      static_cast<double>(frame - prev->first) / static_cast<double>(next->first - prev->first);
  const float t = static_cast<float>(SampleTimingBezier(local, prev->second.ease));
  Pose sampled = prev->second;
  sampled.x = prev->second.x + (next->second.x - prev->second.x) * t;
  sampled.y = prev->second.y + (next->second.y - prev->second.y) * t;
  return sampled;
}

MotionLayer SnapshotMotionLayer(const svg::SVGElement& target) {
  const auto track = MotionTrack(target);
  return {
      .target = target,
      .name = target.id().empty() ? target.tagName().name.str() : target.id().str(),
      .keys = track ? ReadKeys(*track) : std::optional<Keys>({{0, Pose{}}, {kLastFrame, Pose{}}}),
      .locked = IsLocked(target) || (track && IsLocked(*track)),
      .authored = track.has_value(),
  };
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

void EditorShell::clearMotionTimeline() {
  clearMotionGesture();
  motionHandles_.clear();
  pendingMotionKey_.reset();
  motionHits_.reset();
  motionHandleTarget_.reset();
  motionTimelineOpen_ = false;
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
  animationResetPending_ = true;
  window_.wakeEventLoop();
}

void EditorShell::resetMotionDocument() {
  const bool resume = editingMotionTimeline() && app_.hasDocument() && !showSamplePicker_;
  const int frame = motionFrame_;
  clearMotionTimeline();
  if (resume) {
    openMotionTimeline();
    seekMotionFrame(frame);
  }
}

void EditorShell::openMotionTimeline() {
  if (!canToggleMotionTimeline() || motionTimelineOpen_) {
    return;
  }
  motionTimelineOpen_ = true;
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
  const ImGuiWindowFlags fixed = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                 ImGuiWindowFlags_NoScrollWithMouse;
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
  if (!available) {
    motionRecording_ = false;
  }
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
  if (width > 400.0f) {
    Caption(transport + 146.0f, head + 5.0f, "Frame " + std::to_string(motionFrame_ + 1),
            theme.textPrimary);
  }
  if (width > 525.0f) {
    Caption(transport + 228.0f, head + 5.0f, "24 fps", theme.textMuted);
  }
}

void EditorShell::handleMotionRowPress(const MotionLayer& row, bool active,
                                       const MotionSheetGeometry& geometry) {
  if (ImGui::IsItemActivated() || (ImGui::IsItemActive() && ImGui::IsMouseDragging(0))) {
    if (!active && !row.locked && row.keys) {
      selectMotionTarget(row.target);
      motionDraftFrame_ = -1;
      motionEditNotice_.clear();
    }
    if (ImGui::GetMousePos().x >= geometry.gutter) {
      seekMotionFrame(geometry.at(ImGui::GetMousePos().x));
    }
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
  DrawMotionRow(geometry, row, active, hover, y, motionFrame_);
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

bool EditorShell::renderMotionPoseFields(const MotionLayer& /*layer*/, float fieldY, bool compact,
                                         float& x) {
  const float inputWidth = compact ? 74.0f : 92.0f;
  bool apply = DrawAxisInput("X", motionOffset_[0], x, fieldY, inputWidth);
  apply |= DrawAxisInput("Y", motionOffset_[1], x, fieldY, inputWidth);
  const bool setKey = KeyActionButton(KeyAction::SetKey, x, fieldY, compact ? 36.0f : 44.0f);
  x += (compact ? 36.0f : 44.0f) + 8.0f;
  return apply || setKey || stageSetKeyShortcut();
}

bool EditorShell::renderMotionEase(const MotionLayer& /*layer*/, const MotionPose& pose,
                                   float width, float x, float fieldY) {
  if (motionFrame_ >= kLastFrame || x + 92.0f > width) {
    return false;
  }
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const char* name = CurveName(pose.ease);
  const float buttonWidth = std::max(72.0f, ImGui::CalcTextSize(name).x + 20.0f);
  if (Hit("Edit outgoing ease", x, fieldY, buttonWidth, 28.0f)) {
    motionCurveDraft_ = pose.ease;
    ImGui::OpenPopup("##motion_ease_popup");
  }
  draw->AddRectFilled({x, fieldY}, {x + buttonWidth, fieldY + 28.0f},
                      ImGui::IsItemHovered() ? theme.surfaceHover : theme.surfaceRaised, 4.0f);
  Caption(x + 10.0f, fieldY + 6.0f, name, theme.textPrimary);
  bool applied = false;
  if (ImGui::BeginPopup("##motion_ease_popup")) {
    applied = EditCurve(motionCurveDraft_);
    ImGui::EndPopup();
  }
  return applied;
}

void EditorShell::commitMotionPose(const MotionLayer& layer, MotionPose pose, bool ease) {
  if (!layer.keys || layer.locked || !std::isfinite(motionOffset_[0]) ||
      !std::isfinite(motionOffset_[1])) {
    return;
  }
  pose.x = motionOffset_[0];
  pose.y = motionOffset_[1];
  if (ease) {
    pose.ease = motionCurveDraft_;
  }
  auto& doc = app_.document().document();
  if (auto access = doc.tryWriteAccess(); !access || renderCoordinator_.renderWorker().isBusy() ||
                                          app_.document().hasPendingMutations()) {
    pendingMotionKey_ = {
        .layer = layer,
        .pose = pose,
        .frame = motionFrame_,
        .generation = app_.document().documentGeneration(),
        .sourceVersion = doc.sourceVersion(),
    };
    window_.wakeEventLoop();
    return;
  }
  Keys updated = *layer.keys;
  updated[motionFrame_] = pose;
  WriteKeys(app_, layer.target, MotionTrack(layer.target), updated);
  if (selectTool_.activeDragPreview().has_value()) {
    const std::uint64_t nextVersion =
        app_.document().currentFrameVersion() + (app_.document().hasPendingMutations() ? 1u : 0u);
    renderCoordinator_.compositedPresentation().beginSettling(selectTool_.activeDragPreview(),
                                                              nextVersion);
  }
  motionTracksDirty_ = true;
  motionEditNotice_.clear();
  seekMotionFrame(motionFrame_);
}

void EditorShell::applyPendingMotionKey() {
  if (!pendingMotionKey_ || !app_.hasDocument()) {
    return;
  }
  const auto pending = *pendingMotionKey_;
  auto& doc = app_.document().document();
  if (app_.document().documentGeneration() != pending.generation ||
      doc.sourceVersion() != pending.sourceVersion) {
    pendingMotionKey_.reset();
    return;
  }
  if (renderCoordinator_.renderWorker().isBusy() || app_.document().hasPendingMutations()) {
    window_.wakeEventLoop();
    return;
  }
  pendingMotionKey_.reset();
  motionFrame_ = pending.frame;
  motionOffset_[0] = pending.pose.x;
  motionOffset_[1] = pending.pose.y;
  motionCurveDraft_ = pending.pose.ease;
  commitMotionPose(pending.layer, pending.pose, true);
}

void EditorShell::renderMotionInspector(const MotionLayer* active, float width, float bottom) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled({0.0f, bottom}, {width, bottom + 49.0f}, theme.surfaceBase);
  draw->AddLine({0.0f, bottom}, {width, bottom}, theme.borderStrong);
  const float fieldY = bottom + 10.0f;
  if (!active) {
    return;
  }
  if (!active->keys || active->locked) {
    Caption(16.0f, fieldY + 6.0f, active->locked ? "Layer locked" : "Unsupported motion track",
            theme.textMuted);
    return;
  }
  Pose pose = SampleMotionPose(*active->keys, motionFrame_);
  if (motionDraftFrame_ != motionFrame_) {
    motionOffset_[0] = pose.x;
    motionOffset_[1] = pose.y;
    motionDraftFrame_ = motionFrame_;
  }
  const bool compact = width < 640.0f;
  float x = compact ? 8.0f : 16.0f;
  ImGui::BeginDisabled(!motionPaused_);
  const bool apply = renderMotionPoseFields(*active, fieldY, compact, x);
  const bool ease = renderMotionEase(*active, pose, width, x, fieldY);
  ImGui::EndDisabled();
  if (apply || ease) {
    commitMotionPose(*active, pose, ease);
  }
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

void EditorShell::updateMotionTransportFrame() {
  if (!motionPaused_ && !motionSeek_) {
    motionFrame_ =
        static_cast<int>(std::round(std::clamp(animationPreviewLastTime_, 0.0, 2.0) * kFrameRate));
    if (animationPreviewLastTime_ >= 2.0) {
      seekMotionFrame(kLastFrame);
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
  const MotionLayer* active = activeMotionLayer();
  updateMotionTransportFrame();
  renderMotionTransport(width, top, active);
  const bool close = Transport(Control::Close, "Close timeline", width - 44.0f, top + 10.0f);
  const MotionSheetGeometry geometry{
      .width = width,
      .gutter = std::clamp(width * 0.20f, 108.0f, 220.0f),
      .rulerY = top + 46.0f,
      .bottom = static_cast<float>(size.y) - (posingMotionTarget() ? 49.0f : 1.0f),
  };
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
