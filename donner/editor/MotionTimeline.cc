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
#include "donner/svg/SVGAnimateElement.h"
#include "donner/svg/SVGAnimateTransformElement.h"
#include "donner/svg/SVGSVGElement.h"

namespace donner::editor {
namespace {

constexpr int kFrameRate = 24;
constexpr int kLastFrame = 48;
constexpr std::string_view kChannelAttr = "data-donner-motion";
constexpr std::string_view kPositionChannel = "position";
constexpr std::string_view kRotationChannel = "rotation";
constexpr std::string_view kDrawingChannel = "drawing";
constexpr std::string_view kIkBendAttr = "data-donner-ik-bend";

using Curve = std::array<double, 4>;
constexpr Curve kHold{1.0, 0.0, 1.0, 0.0};
constexpr Curve kLinear{0.0, 0.0, 1.0, 1.0};
constexpr Curve kSmooth{0.333333, 0.0, 0.666667, 1.0};
constexpr Curve kEaseIn{0.42, 0.0, 1.0, 1.0};
constexpr Curve kEaseOut{0.0, 0.0, 0.58, 1.0};

const char* CurveName(const Curve& curve) {
  if (curve == kHold) {
    return "Hold";
  }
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
    const bool isTransformTrack = child->type() == svg::ElementType::AnimateTransform;
    const bool isDrawingTrack = child->type() == svg::ElementType::Animate;
    if ((isTransformTrack || isDrawingTrack) && child->getAttribute(kChannelAttr).has_value()) {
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

bool HasDisallowedTimingAttrs(const svg::SVGElement& track) {
  for (const auto* name :
       {"begin", "end", "repeatCount", "repeatDur", "href", "from", "to", "by", "min", "max"}) {
    if (track.getAttribute(name)) {
      return true;
    }
  }
  return track.getAttribute(xml::XMLQualifiedNameRef("xlink", "href")).has_value();
}

bool IsSupportedTransformTrack(const svg::SVGElement& track, bool rotation) {
  for (const auto& [name, expected] : {std::pair{"dur", "2s"},
                                       {"calcMode", "spline"},
                                       {"additive", "sum"},
                                       {"fill", "freeze"},
                                       {"attributeName", "transform"},
                                       {"type", rotation ? "rotate" : "translate"}}) {
    if (Attribute(track, name) != expected) {
      return false;
    }
  }
  return !HasDisallowedTimingAttrs(track);
}

bool IsSupportedDrawingTrack(const svg::SVGElement& track) {
  for (const auto& [name, expected] : {std::pair{"dur", "2s"},
                                       {"calcMode", "discrete"},
                                       {"fill", "freeze"},
                                       {"attributeName", "href"}}) {
    if (Attribute(track, name) != expected) {
      return false;
    }
  }
  return !HasDisallowedTimingAttrs(track);
}

std::optional<int> KeyFrame(std::string_view text) {
  std::istringstream input{std::string(text)};
  input.imbue(std::locale::classic());
  float t = 0.0f;
  if (!ReadNumber(input, t) || !AtEnd(input) || t < 0.0f || t > 1.0f) {
    return std::nullopt;
  }
  const int frame = static_cast<int>(std::round(t * kLastFrame));
  if (std::abs(t * kLastFrame - static_cast<float>(frame)) > 0.001f) {
    return std::nullopt;
  }
  return frame;
}

bool ReadTransformPose(std::string_view value, bool rotation, Pose& pose) {
  std::istringstream point{std::string(value)};
  point.imbue(std::locale::classic());
  return ReadNumber(point, pose.x) && (rotation || ReadNumber(point, pose.y)) && AtEnd(point);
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

bool ReadTransformKey(Keys& keys, std::string_view time, std::string_view value, bool rotation,
                      std::string_view ease) {
  const auto frame = KeyFrame(time);
  if (!frame || (!keys.empty() && keys.rbegin()->first >= *frame)) {
    return false;
  }
  Pose pose;
  if (!ReadTransformPose(value, rotation, pose) || (!ease.empty() && !ReadCurve(ease, pose.ease))) {
    return false;
  }
  keys.emplace(*frame, std::move(pose));
  return true;
}

std::optional<Keys> DecodeTransformKeys(const std::string& values, const std::string& times,
                                        const std::string& splines, bool rotation) {
  const auto points = StringUtils::Split(values, ';');
  const auto offsets = StringUtils::Split(times, ';');
  const auto eases = StringUtils::Split(splines, ';');
  if (points.size() < 2u || points.size() > kLastFrame + 1u || offsets.size() != points.size() ||
      eases.size() + 1u != points.size()) {
    return std::nullopt;
  }
  Keys keys;
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (!ReadTransformKey(keys, offsets[i], points[i], rotation,
                          i < eases.size() ? eases[i] : std::string_view())) {
      return std::nullopt;
    }
  }
  if (!keys.contains(0) || !keys.contains(kLastFrame)) {
    return std::nullopt;
  }
  return keys;
}

std::optional<Keys> DecodeDrawingKeys(const std::string& values, const std::string& times) {
  const auto refs = StringUtils::Split(values, ';');
  const auto offsets = StringUtils::Split(times, ';');
  if (refs.empty() || refs.size() > kLastFrame + 1u || offsets.size() != refs.size()) {
    return std::nullopt;
  }
  Keys keys;
  for (std::size_t i = 0; i < refs.size(); ++i) {
    const auto frame = KeyFrame(offsets[i]);
    const std::string ref(refs[i]);
    if (!frame || ref.empty() || ref.front() != '#' ||
        (!keys.empty() && keys.rbegin()->first >= *frame)) {
      return std::nullopt;
    }
    Pose pose;
    pose.ref = ref;
    pose.ease = kHold;
    keys.emplace(*frame, std::move(pose));
  }
  if (!keys.contains(0)) {
    return std::nullopt;
  }
  return keys;
}

std::optional<Keys> ReadKeys(const svg::SVGElement& track, MotionChannelKind channel) {
  const std::string values = Attribute(track, "values");
  const std::string times = Attribute(track, "keyTimes");
  const std::string splines = Attribute(track, "keySplines");
  if (values.size() > 4096u || times.size() > 2048u || splines.size() > 4096u) {
    return std::nullopt;
  }
  if (channel == MotionChannelKind::Drawing) {
    return IsSupportedDrawingTrack(track) ? DecodeDrawingKeys(values, times) : std::nullopt;
  }
  const bool rotation = channel == MotionChannelKind::Rotation;
  return IsSupportedTransformTrack(track, rotation)
             ? DecodeTransformKeys(values, times, splines, rotation)
             : std::nullopt;
}

MotionChannelKind ChannelForElement(const svg::SVGElement& target,
                                    const std::optional<svg::SVGElement>& track) {
  if (track) {
    const std::string kind = Attribute(*track, kChannelAttr);
    if (kind == kRotationChannel) {
      return MotionChannelKind::Rotation;
    }
    if (kind == kDrawingChannel) {
      return MotionChannelKind::Drawing;
    }
    return MotionChannelKind::Position;
  }
  if (target.type() == svg::ElementType::Use) {
    return MotionChannelKind::Drawing;
  }
  return MotionChannelKind::Position;
}

int ReadIkBendSign(const svg::SVGElement& target) {
  const std::string bend = Attribute(target, kIkBendAttr);
  if (bend == "positive") {
    return 1;
  }
  if (bend == "negative") {
    return -1;
  }
  return 0;
}

std::string DefaultDrawingRef(const svg::SVGElement& target) {
  std::string href = Attribute(target, "href");
  if (href.empty()) {
    const auto xlink = target.getAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
    href = xlink ? xlink->str() : std::string();
  }
  return !href.empty() && href.front() == '#' ? href : std::string();
}

std::vector<std::string> CollectDefsDrawings(svg::SVGDocument& doc) {
  std::vector<std::string> drawings;
  std::vector<svg::SVGElement> stack{doc.svgElement()};
  while (!stack.empty()) {
    auto current = stack.back();
    stack.pop_back();
    if (current.type() == svg::ElementType::Defs) {
      for (auto child = current.firstChild(); child; child = child->nextSibling()) {
        if ((child->type() == svg::ElementType::G || child->type() == svg::ElementType::Symbol) &&
            !child->id().empty()) {
          drawings.push_back("#" + child->id().str());
        }
      }
      continue;
    }
    for (auto child = current.lastChild(); child; child = child->previousSibling()) {
      stack.push_back(*child);
    }
  }
  return drawings;
}

void WriteDrawingTrackKeys(EditorApp& app, const svg::SVGElement& target,
                           std::optional<svg::SVGElement> track, const Keys& keys) {
  auto& document = app.document().document();
  std::ostringstream values;
  std::ostringstream times;
  times.imbue(std::locale::classic());
  times.precision(9);
  bool first = true;
  for (const auto& [frame, pose] : keys) {
    if (!first) {
      values << ';';
      times << ';';
    }
    first = false;
    values << pose.ref;
    times << static_cast<double>(frame) / kLastFrame;
  }
  const bool create = !track;
  if (create) {
    track = svg::SVGAnimateElement::Create(document);
    track->setAttribute(kChannelAttr, kDrawingChannel);
    track->setAttribute("attributeName", "href");
    track->setAttribute("calcMode", "discrete");
    track->setAttribute("dur", "2s");
    track->setAttribute("fill", "freeze");
  }
  for (const auto& [name, value] :
       {std::pair{"values", values.str()}, std::pair{"keyTimes", times.str()}}) {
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

struct SerializedTransformTrack {
  std::string values;
  std::string keyTimes;
  std::string keySplines;
};

SerializedTransformTrack SerializeTransformKeys(const Keys& keys, bool rotation) {
  std::ostringstream values;
  std::ostringstream times;
  std::ostringstream eases;
  values.imbue(std::locale::classic());
  times.imbue(std::locale::classic());
  eases.imbue(std::locale::classic());
  values.precision(9);
  times.precision(9);
  eases.precision(9);
  for (const auto& [frame, pose] : keys) {
    if (frame != 0) {
      values << ';';
      times << ';';
    }
    values << pose.x;
    if (!rotation) {
      values << ' ' << pose.y;
    }
    times << static_cast<double>(frame) / kLastFrame;
    if (frame != kLastFrame) {
      if (frame != 0) {
        eases << ';';
      }
      eases << pose.ease[0] << ' ' << pose.ease[1] << ' ' << pose.ease[2] << ' ' << pose.ease[3];
    }
  }
  return {values.str(), times.str(), eases.str()};
}

void WriteTransformTrackKeys(EditorApp& app, const svg::SVGElement& target,
                             std::optional<svg::SVGElement> track, MotionChannelKind channel,
                             const Keys& keys) {
  auto& document = app.document().document();
  const bool rotation = channel == MotionChannelKind::Rotation;
  const SerializedTransformTrack serialized = SerializeTransformKeys(keys, rotation);
  const bool create = !track;
  if (create) {
    track = svg::SVGAnimateTransformElement::Create(document);
    track->setAttribute(kChannelAttr, rotation ? kRotationChannel : kPositionChannel);
    track->setAttribute("attributeName", "transform");
    track->setAttribute("type", rotation ? "rotate" : "translate");
    track->setAttribute("additive", "sum");
    track->setAttribute("dur", "2s");
    track->setAttribute("calcMode", "spline");
    track->setAttribute("fill", "freeze");
  }
  for (const auto& [name, value] :
       {std::pair{"values", serialized.values}, std::pair{"keyTimes", serialized.keyTimes},
        std::pair{"keySplines", serialized.keySplines}}) {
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

void WriteTrackKeys(EditorApp& app, const MotionLayer& layer, const Keys& keys) {
  const auto track = MotionTrack(layer.target);
  if (layer.isDrawing()) {
    WriteDrawingTrackKeys(app, layer.target, track, keys);
  } else {
    WriteTransformTrackKeys(app, layer.target, track, layer.channel, keys);
  }
}

MotionLayer SnapshotLayerWithDrawings(const svg::SVGElement& target,
                                      const std::vector<std::string>& drawings) {
  MotionLayer row = SnapshotMotionLayer(target);
  if (row.isDrawing()) {
    row.availableDrawings = drawings;
  }
  return row;
}

bool IsAuthoredMotionTrackElement(const svg::SVGElement& element) {
  return (element.type() == svg::ElementType::AnimateTransform ||
          element.type() == svg::ElementType::Animate) &&
         element.getAttribute(kChannelAttr).has_value();
}

std::vector<MotionLayer> CollectLayers(svg::SVGDocument& doc,
                                       const std::optional<svg::SVGElement>& selected) {
  const std::vector<std::string> drawings = CollectDefsDrawings(doc);
  std::vector<MotionLayer> layers;
  std::vector<svg::SVGElement> stack{doc.svgElement()};
  bool selectionAttached = false;
  while (!stack.empty()) {
    auto current = stack.back();
    stack.pop_back();
    selectionAttached |= current == selected;
    if (IsAuthoredMotionTrackElement(current)) {
      const auto parent = current.parentElement();
      if (parent && MotionTrack(*parent) == current) {
        layers.push_back(SnapshotLayerWithDrawings(*parent, drawings));
      }
    }
    for (auto child = current.lastChild(); child; child = child->previousSibling()) {
      stack.push_back(*child);
    }
  }
  if (selectionAttached && std::none_of(layers.begin(), layers.end(),
                                        [&](const auto& row) { return row.target == *selected; })) {
    layers.insert(layers.begin(), SnapshotLayerWithDrawings(*selected, drawings));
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
    const float x = left + 46.0f * static_cast<float>(index++);
    const char* name = CurveName(preset);
    if (Hit(name, x, strip, 42.0f, 24.0f)) {
      curve = preset;
    }
    draw->AddRectFilled({x, strip}, {x + 42.0f, strip + 24.0f},
                        preset == curve ? theme.surfaceActive : theme.surfaceRaised, 4.0f);
    const ImVec2 start{x + 8.0f, strip + 18.0f};
    const ImVec2 end{x + 34.0f, strip + 5.0f};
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
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(0, 0.0f)) {
      const ImVec2 mouse = ImGui::GetMousePos();
      curve[i] = std::clamp((mouse.x - a.x) / (b.x - a.x), 0.0f, 1.0f);
      curve[i + 1] = std::clamp((mouse.y - a.y) / (b.y - a.y), 0.0f, 1.0f);
    }
    const ImVec2 at = plot(curve[i], curve[i + 1]);
    draw->AddLine(i == 0 ? a : b, at, theme.textMuted);
    draw->AddCircleFilled(at, 4.0f, theme.textPrimary);
  }
  draw->AddBezierCubic(a, plot(curve[0], curve[1]), plot(curve[2], curve[3]), b,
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

void DrawMotionRow(const MotionSheetGeometry& geometry, const MotionLayer& row, bool active,
                   bool hover, float y, int frame) {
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
    draw->AddRectFilled({geometry.first(), y + 9.0f}, {geometry.last(), y + 21.0f},
                        WithAlpha(theme.accentDefault, active ? 62 : 24), 3.0f);
    for (const auto& [f, pose] : *row.keys) {
      Diamond(geometry.x(f), y + 15.0f, f == frame && active ? 6.0f : 4.0f, keyColor);
    }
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

bool EditableEase(const MotionLayer& layer, int frame) {
  return !layer.isDrawing() && layer.authored && layer.keys->contains(frame) && frame < kLastFrame;
}

void DrawMotionFrameStatus(float width, float cursorX, float head, int motionFrame) {
  const auto& theme = EditorTheme::Active();
  if (width > 440.0f) {
    Caption(cursorX, head + 5.0f, "Frame " + std::to_string(motionFrame + 1), theme.textPrimary);
    cursorX += 82.0f;
  }
  if (width > 560.0f) {
    Caption(cursorX, head + 5.0f, "24 fps", theme.textMuted);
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
    for (const std::string& candidate : layer.availableDrawings) {
      if (ImGui::Selectable(candidate.c_str(), candidate == current.ref)) {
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

MotionPose SampleMotionPose(const std::map<int, MotionPose>& keys, int frame) {
  const auto next = keys.lower_bound(frame);
  if (next != keys.end() && next->first == frame) {
    return next->second;
  }
  if (next == keys.begin()) {
    return next != keys.end() ? next->second : MotionPose{};
  }
  const auto prev = std::prev(next);
  if (next == keys.end() || !prev->second.ref.empty()) {
    return prev->second;
  }
  double t =
      static_cast<double>(frame - prev->first) / static_cast<double>(next->first - prev->first);
  if (prev->second.ease == kHold) {
    t = 0.0;
  } else {
    t = SampleTimingBezier(t, prev->second.ease);
  }
  return {std::lerp(prev->second.x, next->second.x, static_cast<float>(t)),
          std::lerp(prev->second.y, next->second.y, static_cast<float>(t)), prev->second.ease,
          prev->second.ref};
}

MotionLayer SnapshotMotionLayer(const svg::SVGElement& target) {
  const auto track = MotionTrack(target);
  const MotionChannelKind channel = ChannelForElement(target, track);
  std::optional<Keys> keys;
  if (track) {
    keys = ReadKeys(*track, channel);
  } else if (channel == MotionChannelKind::Drawing) {
    const std::string ref = DefaultDrawingRef(target);
    if (!ref.empty()) {
      Pose rest;
      rest.ref = ref;
      rest.ease = kHold;
      keys = Keys{{0, std::move(rest)}};
    }
  } else {
    keys = Keys{{0, Pose{}}, {kLastFrame, Pose{}}};
  }
  return MotionLayer{
      .target = target,
      .name = target.id().empty() ? target.tagName().name.str() : target.id().str(),
      .keys = std::move(keys),
      .channel = channel,
      .availableDrawings = {},
      .ikBendSign = ReadIkBendSign(target),
      .locked = IsLocked(target) || (track && IsLocked(*track)),
      .authored = track.has_value(),
  };
}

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
  const bool posing = posingMotionTarget();
  const int frame = motionFrame_;
  clearMotionTimeline();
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
  float cursorX = transport + 142.0f;
  if (hasMotionSkeleton()) {
    DrawRigToggle(cursorX, head, showMotionRig_);
    cursorX += 38.0f;
  }
  DrawMotionFrameStatus(width, cursorX, head, motionFrame_);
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
      KeyActionButton(KeyAction::SetKey, x + 4.0f, fieldY, 40.0f) || stageSetKeyShortcut();
  x += 82.0f;
  return apply ||
         ShouldRecordPose(motionRecording_, finishedEdit, *layer.keys, motionFrame_, motionOffset_);
}

bool EditorShell::renderMotionEase(const MotionLayer& layer, const MotionPose& pose, float width,
                                   float x, float fieldY) {
  if (layer.isDrawing()) {
    return false;
  }
  const bool compact = width < 640.0f;
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const bool canEase = EditableEase(layer, motionFrame_);
  const float easeX = compact ? x : std::max(x + 70.0f, width - 151.0f);
  if (!compact) {
    Caption(easeX - 52.0f, fieldY + 6.0f, "Tween", theme.textMuted);
  }
  bool applied = false;
  if (easeX + 88.0f <= width) {
    ImGui::BeginDisabled(!canEase);
    const float buttonWidth = compact ? 86.0f : 133.0f;
    if (Hit("Outgoing ease", easeX, fieldY, buttonWidth, 28.0f)) {
      motionCurveDraft_ = pose.ease;
      ImGui::OpenPopup("Tween curve");
    }
    const ImU32 ink = canEase ? theme.accentDefault : theme.textMuted;
    draw->AddRectFilled({easeX, fieldY}, {easeX + buttonWidth, fieldY + 28.0f}, theme.surfaceRaised,
                        4.0f);
    const ImVec2 a{easeX + 9.0f, fieldY + 20.0f};
    const ImVec2 b{easeX + 31.0f, fieldY + 7.0f};
    const auto point = [&](int i) {
      return ImVec2(a.x + (b.x - a.x) * static_cast<float>(pose.ease[i]),
                    a.y + (b.y - a.y) * static_cast<float>(pose.ease[i + 1]));
    };
    draw->AddBezierCubic(a, point(0), point(2), b, ink, 2.0f);
    Caption(easeX + 38.0f, fieldY + 6.0f, CurveName(pose.ease),
            canEase ? theme.textPrimary : theme.textMuted);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Change the outgoing tween");
    }
    ImGui::EndDisabled();
    ImGui::SetNextWindowPos(
        {std::clamp(easeX, 4.0f, std::max(4.0f, width - 264.0f)), fieldY - 8.0f},
        ImGuiCond_Appearing, {0.0f, 1.0f});
    ImGui::SetNextWindowSize({248.0f, 208.0f});
    if (ImGui::BeginPopup("Tween curve",
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
      applied = EditCurve(motionCurveDraft_);
      ImGui::EndPopup();
    }
  }
  return applied;
}

void EditorShell::commitMotionPose(const MotionLayer& layer, MotionPose pose, bool ease) {
  if (!layer.keys || layer.locked) {
    return;
  }
  if (!layer.isDrawing() &&
      (!std::isfinite(motionOffset_[0]) || !std::isfinite(motionOffset_[1]))) {
    return;
  }
  if (layer.isDrawing() && (pose.ref.empty() || pose.ref.front() != '#')) {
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
      .frame = motionFrame_,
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
  seekMotionFrame(motionFrame_);
}

void EditorShell::renderMotionBindAction(const MotionLayer& layer, float fieldY, float& x) {
  if (layer.isRotation() && canBindSelectionToBone(layer.target) &&
      RenderBindArtworkButton(fieldY, x)) {
    bindSelectionToBone(layer.target);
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
  bool apply = renderMotionPoseFields(*active, fieldY, compact, x);
  if (!compact) {
    renderMotionBindAction(*active, fieldY, x);
  }
  const bool ease = renderMotionEase(*active, pose, width, x, fieldY);
  ImGui::EndDisabled();
  if (ease) {
    commitMotionPose(*active, pose, true);
  } else if (apply && !active->isDrawing()) {
    if (auto batch = CollectActiveIkBatch(motionGesture_); !batch.empty()) {
      commitMotionBatch(std::move(batch));
    } else {
      commitMotionPose(*active, pose, false);
    }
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
