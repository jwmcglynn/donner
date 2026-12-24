#include "donner/editor/MotionAuthoring.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "donner/base/BezierUtils.h"
#include "donner/base/MathUtils.h"
#include "donner/base/StringUtils.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/LockState.h"
#include "donner/editor/MotionKinematics.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGAnimateElement.h"
#include "donner/svg/SVGAnimateTransformElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/graph/Reference.h"

namespace donner::editor {
namespace {

constexpr std::string_view kChannelAttr = "data-donner-motion";
constexpr std::string_view kPositionChannel = "position";
constexpr std::string_view kRotationChannel = "rotation";
constexpr std::string_view kDrawingChannel = "drawing";
constexpr std::string_view kIkBendAttr = "data-donner-ik-bend";
constexpr double kBackgroundCoverageThreshold = 0.85;
constexpr double kMinSegmentOverlapFraction = 0.15;

using Curve = std::array<double, 4>;
using Pose = MotionPose;
using Keys = std::map<int, Pose>;

std::string Attribute(const svg::SVGElement& element, std::string_view name) {
  const auto value = element.getAttribute(name);
  return value ? value->str() : std::string();
}

std::optional<svg::SVGElement> FindMotionTrack(const svg::SVGElement& target) {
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
  const int frame = static_cast<int>(std::round(t * kMotionLastFrame));
  if (std::abs(t * kMotionLastFrame - static_cast<float>(frame)) > 0.001f) {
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
  if (points.size() < 2u || points.size() > kMotionLastFrame + 1u ||
      offsets.size() != points.size() || eases.size() + 1u != points.size()) {
    return std::nullopt;
  }
  Keys keys;
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (!ReadTransformKey(keys, offsets[i], points[i], rotation,
                          i < eases.size() ? eases[i] : std::string_view())) {
      return std::nullopt;
    }
  }
  if (!keys.contains(0) || !keys.contains(kMotionLastFrame)) {
    return std::nullopt;
  }
  return keys;
}

std::optional<Keys> DecodeDrawingKeys(const std::string& values, const std::string& times) {
  const auto refs = StringUtils::Split(values, ';');
  const auto offsets = StringUtils::Split(times, ';');
  if (refs.empty() || refs.size() > kMotionLastFrame + 1u || offsets.size() != refs.size()) {
    return std::nullopt;
  }
  Keys keys;
  for (std::size_t i = 0; i < refs.size(); ++i) {
    const auto frame = KeyFrame(offsets[i]);
    const std::string ref = svg::Reference(RcString(refs[i])).url().str();
    if (!frame || ref.empty() || ref.front() != '#' ||
        (!keys.empty() && keys.rbegin()->first >= *frame)) {
      return std::nullopt;
    }
    Pose pose;
    pose.ref = ref;
    pose.ease = kMotionEaseHold;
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
  return target.type() == svg::ElementType::Use ? MotionChannelKind::Drawing
                                                : MotionChannelKind::Position;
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
  const std::string url = svg::Reference(RcString(href)).url().str();
  return url.starts_with('#') ? url : std::string();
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
          drawings.push_back(svg::Reference::UrlForId(child->id()).str());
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

bool IsAuthoredMotionTrackElement(const svg::SVGElement& element) {
  return (element.type() == svg::ElementType::AnimateTransform ||
          element.type() == svg::ElementType::Animate) &&
         element.getAttribute(kChannelAttr).has_value();
}

MotionLayer SnapshotLayerWithDrawings(const svg::SVGElement& target,
                                      const std::vector<std::string>& drawings) {
  MotionLayer row = SnapshotMotionLayer(target);
  if (row.isDrawing()) {
    row.availableDrawings = drawings;
  }
  return row;
}

/// \p url as an item of a `values` list, which `;` separates. The encoded URL names the same
/// element.
std::string DrawingListItem(std::string_view url) {
  std::string item;
  item.reserve(url.size());
  for (const char c : url) {
    if (c == ';') {
      item += "%3B";
    } else {
      item += c;
    }
  }
  return item;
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
    values << DrawingListItem(pose.ref);
    times << static_cast<double>(frame) / kMotionLastFrame;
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
    times << static_cast<double>(frame) / kMotionLastFrame;
    if (frame != kMotionLastFrame) {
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

std::string FormatPair(double x, double y) {
  std::ostringstream stream;
  stream.imbue(std::locale::classic());
  stream << std::fixed << std::setprecision(2) << x << ' ' << y;
  return stream.str();
}

std::string FormatTranslate(double x, double y) {
  return "translate(" + FormatPair(x, y) + ")";
}

bool ParseVectorPair(std::string_view text, Vector2d* out) {
  std::istringstream stream{std::string(text)};
  stream.imbue(std::locale::classic());
  double x = 0.0;
  double y = 0.0;
  if (!(stream >> x >> y) || !std::isfinite(x) || !std::isfinite(y)) {
    return false;
  }
  *out = Vector2d(x, y);
  return true;
}

bool IsBoneElement(const svg::SVGElement& element) {
  if (element.getAttribute("data-donner-bone-end").has_value()) {
    return true;
  }
  const auto track = FindMotionTrack(element);
  return track && Attribute(*track, kChannelAttr) == kRotationChannel;
}

bool ContainsBoneSubtree(const svg::SVGElement& element) {
  if (IsBoneElement(element)) {
    return true;
  }
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    if (ContainsBoneSubtree(*child)) {
      return true;
    }
  }
  return false;
}

bool IsAncestorOf(const svg::SVGElement& candidateAncestor, const svg::SVGElement& node) {
  for (std::optional<svg::SVGElement> current = node; current; current = current->parentElement()) {
    if (*current == candidateAncestor) {
      return true;
    }
  }
  return false;
}

std::optional<svg::SVGElement> FindInnerOffsetGroup(const svg::SVGElement& bone) {
  for (auto child = bone.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == svg::ElementType::G) {
      return *child;
    }
  }
  return std::nullopt;
}

void CollectExistingIds(const svg::SVGElement& element, std::unordered_set<std::string>& ids) {
  if (!element.id().empty()) {
    ids.insert(element.id().str());
  }
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    CollectExistingIds(*child, ids);
  }
}

std::string AllocateBoneId(const svg::SVGElement& root) {
  std::unordered_set<std::string> existingIds;
  CollectExistingIds(root, existingIds);
  for (int index = 1; index < 10000; ++index) {
    std::string candidate = "Bone" + std::to_string(index);
    if (!existingIds.contains(candidate)) {
      return candidate;
    }
  }
  return "BoneNew";
}

bool SegmentIntersectsBox(const Vector2d& a, const Vector2d& b, const Box2d& box) {
  double tMin = 0.0;
  double tMax = 1.0;
  const Vector2d delta = b - a;
  const double origins[2] = {a.x, a.y};
  const double dirs[2] = {delta.x, delta.y};
  const double mins[2] = {box.topLeft.x, box.topLeft.y};
  const double maxs[2] = {box.bottomRight.x, box.bottomRight.y};
  for (int axis = 0; axis < 2; ++axis) {
    if (std::abs(dirs[axis]) < 1e-9) {
      if (origins[axis] < mins[axis] || origins[axis] > maxs[axis]) {
        return false;
      }
      continue;
    }
    double t1 = (mins[axis] - origins[axis]) / dirs[axis];
    double t2 = (maxs[axis] - origins[axis]) / dirs[axis];
    if (t1 > t2) {
      std::swap(t1, t2);
    }
    tMin = std::max(tMin, t1);
    tMax = std::min(tMax, t2);
    if (tMin > tMax) {
      return false;
    }
  }
  return (tMax - tMin) >= kMinSegmentOverlapFraction;
}

std::unordered_map<Entity, Box2d> CollectDirectChildWorldBounds(
    const svg::DonnerController::HitTestSnapshot& snapshot,
    const svg::SVGElement& searchContainer) {
  std::unordered_map<Entity, Box2d> boundsByChild;
  snapshot.visitTargetBounds([&](const svg::SVGElement& element, const Box2d& box) {
    for (std::optional<svg::SVGElement> current = element; current;
         current = current->parentElement()) {
      if (current->parentElement() == searchContainer) {
        const Entity entity = current->entityHandle().entity();
        if (auto it = boundsByChild.find(entity); it != boundsByChild.end()) {
          it->second.addBox(box);
        } else {
          boundsByChild.emplace(entity, box);
        }
        break;
      }
    }
  });
  return boundsByChild;
}

double ComputeCanvasArea(const svg::SVGSVGElement& rootSvg) {
  if (const auto viewBox = rootSvg.viewBox()) {
    const Vector2d size = viewBox->size();
    return std::max(0.0, size.x * size.y);
  }
  return 0.0;
}

bool IsAutoBindCandidate(const svg::SVGElement& child, const std::optional<Box2d>& bounds,
                         double canvasArea) {
  if (!child.isa<svg::SVGGraphicsElement>() || child.type() == svg::ElementType::Defs ||
      IsLocked(child) || ContainsBoneSubtree(child) || !bounds) {
    return false;
  }
  if (canvasArea > 0.0 &&
      bounds->size().x * bounds->size().y >= canvasArea * kBackgroundCoverageThreshold) {
    return false;
  }
  return true;
}

std::optional<Transform2d> DocumentFromContainer(const svg::SVGElement& container) {
  if (container.type() == svg::ElementType::SVG) {
    return Transform2d();
  }
  if (!container.isa<svg::SVGGraphicsElement>()) {
    return std::nullopt;
  }
  const Transform2d documentFromContainer =
      container.cast<svg::SVGGraphicsElement>().elementFromWorld();
  const double det = documentFromContainer.determinant();
  if (!std::isfinite(det) || std::abs(det) < 1e-10) {
    return std::nullopt;
  }
  return documentFromContainer;
}

svg::SVGAnimateTransformElement CreateBoneRotationTrack(svg::SVGDocument& doc) {
  auto track = svg::SVGAnimateTransformElement::Create(doc);
  track.setAttribute(kChannelAttr, kRotationChannel);
  track.setAttribute("attributeName", "transform");
  track.setAttribute("type", "rotate");
  track.setAttribute("additive", "sum");
  track.setAttribute("dur", "2s");
  track.setAttribute("calcMode", "spline");
  track.setAttribute("fill", "freeze");
  track.setAttribute("values", "0;0");
  track.setAttribute("keyTimes", "0;1");
  track.setAttribute("keySplines", "0.333333 0 0.666667 1");
  return track;
}

bool AreFinitePoints(const Vector2d& a, const Vector2d& b) {
  return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(b.x) && std::isfinite(b.y);
}

std::vector<svg::SVGElement> FilterExplicitBindTargets(std::span<const svg::SVGElement> targets,
                                                       const svg::SVGElement& parentContainer) {
  std::vector<svg::SVGElement> result;
  for (const auto& elem : targets) {
    if (elem.isa<svg::SVGGraphicsElement>() && !IsLocked(elem) &&
        !IsAncestorOf(elem, parentContainer) && !ContainsBoneSubtree(elem)) {
      result.push_back(elem);
    }
  }
  return result;
}

std::vector<svg::SVGElement> CollectSegmentBindTargets(
    const svg::DonnerController::HitTestSnapshot& snapshot, const svg::SVGElement& searchContainer,
    const svg::SVGElement& parentContainer, const Vector2d& startDoc, const Vector2d& endDoc,
    double canvasArea) {
  const auto boundsByChild = CollectDirectChildWorldBounds(snapshot, searchContainer);
  std::vector<svg::SVGElement> result;
  for (auto child = searchContainer.firstChild(); child; child = child->nextSibling()) {
    const auto it = boundsByChild.find(child->entityHandle().entity());
    const std::optional<Box2d> bounds =
        it != boundsByChild.end() ? std::optional<Box2d>(it->second) : std::nullopt;
    if (!IsAutoBindCandidate(*child, bounds, canvasArea) || IsAncestorOf(*child, parentContainer)) {
      continue;
    }
    if (SegmentIntersectsBox(startDoc, endDoc, *bounds)) {
      result.push_back(*child);
    }
  }
  return result;
}

std::vector<BoneJointInfo> BuildBoneChainToTip(const std::vector<BoneJointInfo>& allBones,
                                               const svg::SVGElement& tipBone) {
  std::unordered_map<Entity, const BoneJointInfo*> byEntity;
  for (const auto& bone : allBones) {
    byEntity.emplace(bone.element.entityHandle().entity(), &bone);
  }
  std::vector<BoneJointInfo> reversed;
  for (std::optional<svg::SVGElement> cur = tipBone; cur; cur = cur->parentElement()) {
    if (const auto it = byEntity.find(cur->entityHandle().entity()); it != byEntity.end()) {
      reversed.push_back(*it->second);
    }
  }
  std::reverse(reversed.begin(), reversed.end());
  return reversed;
}

}  // namespace

const char* MotionCurveName(const std::array<double, 4>& curve) {
  if (curve == kMotionEaseHold) {
    return "Hold";
  }
  if (curve == kMotionEaseSmooth) {
    return "Smooth";
  }
  if (curve == kMotionEaseLinear) {
    return "Linear";
  }
  if (curve == kMotionEaseIn) {
    return "Ease in";
  }
  if (curve == kMotionEaseOut) {
    return "Ease out";
  }
  return "Custom";
}

std::optional<std::array<double, 4>> ParseMotionCurvePreset(std::string_view name) {
  if (name == "hold" || name == "Hold") {
    return kMotionEaseHold;
  }
  if (name == "linear" || name == "Linear") {
    return kMotionEaseLinear;
  }
  if (name == "smooth" || name == "Smooth") {
    return kMotionEaseSmooth;
  }
  if (name == "ease_in" || name == "Ease in") {
    return kMotionEaseIn;
  }
  if (name == "ease_out" || name == "Ease out") {
    return kMotionEaseOut;
  }
  return std::nullopt;
}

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
  if (prev->second.ease == kMotionEaseHold) {
    t = 0.0;
  } else {
    t = SampleTimingBezier(t, prev->second.ease);
  }
  return {std::lerp(prev->second.x, next->second.x, static_cast<float>(t)),
          std::lerp(prev->second.y, next->second.y, static_cast<float>(t)), prev->second.ease,
          prev->second.ref};
}

MotionLayer SnapshotMotionLayer(const svg::SVGElement& target) {
  const auto track = FindMotionTrack(target);
  const MotionChannelKind channel = ChannelForElement(target, track);
  std::optional<Keys> keys;
  if (track) {
    keys = ReadKeys(*track, channel);
  } else if (channel == MotionChannelKind::Drawing) {
    const std::string ref = DefaultDrawingRef(target);
    if (!ref.empty()) {
      Pose rest;
      rest.ref = ref;
      rest.ease = kMotionEaseHold;
      keys = Keys{{0, std::move(rest)}};
    }
  } else {
    keys = Keys{{0, Pose{}}, {kMotionLastFrame, Pose{}}};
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

std::vector<MotionLayer> CollectMotionLayers(svg::SVGDocument& doc,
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
      if (parent && FindMotionTrack(*parent) == current) {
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

void WriteMotionTrackKeys(EditorApp& app, const MotionLayer& layer,
                          const std::map<int, MotionPose>& keys) {
  const auto track = FindMotionTrack(layer.target);
  if (layer.isDrawing()) {
    WriteDrawingTrackKeys(app, layer.target, track, keys);
  } else {
    WriteTransformTrackKeys(app, layer.target, track, layer.channel, keys);
  }
}

std::vector<BoneJointInfo> CollectBoneJoints(svg::SVGDocument& doc) {
  const auto layers = CollectMotionLayers(doc, std::nullopt);
  std::vector<BoneJointInfo> bones;
  for (const auto& layer : layers) {
    if (!layer.isRotation() || !layer.target.isa<svg::SVGGraphicsElement>()) {
      continue;
    }
    const Transform2d documentFromBone =
        layer.target.cast<svg::SVGGraphicsElement>().elementFromWorld();
    Vector2d boneEndLocal(24.0, 0.0);
    if (const auto endAttr = layer.target.getAttribute("data-donner-bone-end")) {
      (void)ParseVectorPair(*endAttr, &boneEndLocal);
    }
    bones.push_back(BoneJointInfo{
        .element = layer.target,
        .id = layer.name,
        .parentBoneId = {},
        .originDoc = documentFromBone.transformPosition(Vector2d::Zero()),
        .tipDoc = documentFromBone.transformPosition(boneEndLocal),
        .boneEndLocal = boneEndLocal,
        .ikBendSign = layer.ikBendSign,
        .locked = layer.locked,
    });
  }
  for (auto& bone : bones) {
    for (auto p = bone.element.parentElement(); p; p = p->parentElement()) {
      const auto it = std::find_if(bones.begin(), bones.end(),
                                   [&](const auto& other) { return other.element == *p; });
      if (it != bones.end()) {
        bone.parentBoneId = it->id;
        break;
      }
    }
  }
  return bones;
}

namespace {

std::vector<svg::SVGElement> ResolveRigBindTargets(
    svg::SVGDocument& doc, const svg::SVGElement& searchContainer,
    const svg::SVGElement& parentContainer, const Vector2d& startDoc, const Vector2d& endDoc,
    std::span<const svg::SVGElement> explicitBindTargets) {
  std::vector<svg::SVGElement> boundTargets =
      FilterExplicitBindTargets(explicitBindTargets, parentContainer);
  if (boundTargets.empty() && explicitBindTargets.empty()) {
    const auto snapshot = svg::DonnerController(doc).captureHitTest();
    boundTargets = CollectSegmentBindTargets(*snapshot, searchContainer, parentContainer, startDoc,
                                             endDoc, ComputeCanvasArea(doc.svgElement()));
  }
  return boundTargets;
}

bool IsEligibleBoneBindElement(const svg::SVGElement& elem, const svg::SVGElement& bone) {
  return elem.isa<svg::SVGGraphicsElement>() && !IsLocked(elem) && !IsAncestorOf(elem, bone) &&
         !IsAncestorOf(bone, elem) && !ContainsBoneSubtree(elem);
}

void SetOptionalError(std::string* error, std::string_view message) {
  if (error != nullptr) {
    *error = std::string(message);
  }
}

void QueueBoneRigMutations(EditorApp& app, svg::SVGDocument& doc,
                           const svg::SVGElement& parentContainer,
                           const std::optional<svg::SVGElement>& referenceBefore,
                           const Vector2d& startLocal, const Vector2d& deltaLocal,
                           const std::vector<svg::SVGElement>& boundTargets,
                           CreateBoneRigResult* result) {
  const std::string boneId = AllocateBoneId(doc.svgElement());
  auto outerGroup = svg::SVGGElement::Create(doc);
  outerGroup.setAttribute("transform", FormatTranslate(startLocal.x, startLocal.y));
  auto boneGroup = svg::SVGGElement::Create(doc);
  boneGroup.setAttribute("id", boneId);
  boneGroup.setAttribute("data-donner-bone-end", FormatPair(deltaLocal.x, deltaLocal.y));
  auto track = CreateBoneRotationTrack(doc);
  auto innerOffsetGroup = svg::SVGGElement::Create(doc);
  innerOffsetGroup.setAttribute("transform", FormatTranslate(-startLocal.x, -startLocal.y));

  app.recordDocumentSourceUndoOnNextFlush("Create bone", parentContainer, std::string(doc.source()),
                                          false);
  app.applyMutation(
      EditorCommand::InsertElementCommand(parentContainer, outerGroup, referenceBefore));
  app.applyMutation(EditorCommand::InsertElementCommand(outerGroup, boneGroup));
  app.applyMutation(EditorCommand::InsertElementCommand(boneGroup, track));
  app.applyMutation(EditorCommand::InsertElementCommand(boneGroup, innerOffsetGroup));
  for (const auto& elem : boundTargets) {
    app.applyMutation(EditorCommand::InsertElementCommand(innerOffsetGroup, elem));
    result->boundElementIds.push_back(elem.id().empty() ? elem.tagName().name.str()
                                                        : elem.id().str());
  }
  result->ok = true;
  result->boneId = boneId;
  result->boneElement = boneGroup;
}

}  // namespace

CreateBoneRigResult CreateBoneRig(EditorApp& app, const Vector2d& startDoc, const Vector2d& endDoc,
                                  const std::optional<svg::SVGElement>& parentBone,
                                  std::span<const svg::SVGElement> explicitBindTargets,
                                  const std::optional<svg::SVGElement>& editingScope) {
  CreateBoneRigResult result;
  if (!app.hasDocument() || !AreFinitePoints(startDoc, endDoc)) {
    result.error = "Document unavailable or bone coordinates are non-finite";
    return result;
  }
  auto& doc = app.document().document();
  const svg::SVGElement parentContainer =
      parentBone ? FindInnerOffsetGroup(*parentBone).value_or(*parentBone)
                 : editingScope.value_or(svg::SVGElement(doc.svgElement()));
  const auto documentFromContainer = DocumentFromContainer(parentContainer);
  if (IsLocked(parentContainer) || !documentFromContainer) {
    result.error = "Bone parent container is locked or has a singular transform";
    return result;
  }
  const Transform2d containerFromDocument = documentFromContainer->inverse();
  const Vector2d startLocal = containerFromDocument.transformPosition(startDoc);
  const Vector2d deltaLocal = containerFromDocument.transformPosition(endDoc) - startLocal;
  if (!AreFinitePoints(startLocal, deltaLocal) || deltaLocal.length() < 1e-4) {
    result.error = "Bone length is too small or non-finite";
    return result;
  }

  const svg::SVGElement searchContainer = editingScope.value_or(svg::SVGElement(doc.svgElement()));
  const std::vector<svg::SVGElement> boundTargets = ResolveRigBindTargets(
      doc, searchContainer, parentContainer, startDoc, endDoc, explicitBindTargets);
  std::optional<svg::SVGElement> referenceBefore;
  if (!boundTargets.empty() && boundTargets.front().parentElement() == parentContainer) {
    referenceBefore = boundTargets.front();
  }
  QueueBoneRigMutations(app, doc, parentContainer, referenceBefore, startLocal, deltaLocal,
                        boundTargets, &result);
  return result;
}

bool BindElementsToBone(EditorApp& app, const svg::SVGElement& bone,
                        std::span<const svg::SVGElement> elements, std::string* error) {
  if (!app.hasDocument() || IsLocked(bone)) {
    SetOptionalError(error, "Bone is locked or no document is loaded");
    return false;
  }
  const auto innerOffsetGroup = FindInnerOffsetGroup(bone);
  if (!innerOffsetGroup) {
    SetOptionalError(error, "Target element does not have a bone offset group");
    return false;
  }
  std::vector<svg::SVGElement> toBind;
  for (const auto& elem : elements) {
    if (IsEligibleBoneBindElement(elem, bone)) {
      toBind.push_back(elem);
    }
  }
  if (toBind.empty()) {
    SetOptionalError(error, "No unlocked non-bone graphics elements eligible to bind");
    return false;
  }
  auto& doc = app.document().document();
  app.recordDocumentSourceUndoOnNextFlush("Bind artwork to bone", bone, std::string(doc.source()),
                                          false);
  for (const auto& elem : toBind) {
    app.applyMutation(EditorCommand::InsertElementCommand(*innerOffsetGroup, elem));
  }
  return true;
}

SolveIkPoseResult SolveAndCommitIkPose(EditorApp& app, const svg::SVGElement& tipBone,
                                       const Vector2d& goalDoc, int frame) {
  SolveIkPoseResult result;
  if (!app.hasDocument() || !std::isfinite(goalDoc.x) || !std::isfinite(goalDoc.y)) {
    result.error = "Document unavailable or IK goal is non-finite";
    return result;
  }
  auto& doc = app.document().document();
  const int clampedFrame = std::clamp(frame, 0, kMotionLastFrame);
  doc.setTime(static_cast<double>(clampedFrame) / static_cast<double>(kMotionFrameRate));

  const auto allBones = CollectBoneJoints(doc);
  const auto chain = BuildBoneChainToTip(allBones, tipBone);
  if (chain.empty()) {
    result.error = "Target element is not a rotational bone joint";
    return result;
  }
  std::vector<Vector2d> joints;
  joints.reserve(chain.size() + 1u);
  for (const auto& bone : chain) {
    if (bone.locked) {
      result.error = "Bone in IK chain is locked: " + bone.id;
      return result;
    }
    joints.push_back(bone.originDoc);
  }
  joints.push_back(chain.back().tipDoc);

  const std::vector<double> deltaDegrees = SolveChainIk(joints, goalDoc, chain.back().ikBendSign);
  if (deltaDegrees.size() != chain.size()) {
    result.error = "IK solver failed to converge for bone chain";
    return result;
  }

  app.recordDocumentSourceUndoOnNextFlush("Pose IK chain", tipBone, std::string(doc.source()),
                                          false);
  for (std::size_t i = 0; i < chain.size(); ++i) {
    const MotionLayer layer = SnapshotMotionLayer(chain[i].element);
    if (!layer.keys) {
      continue;
    }
    auto keys = *layer.keys;
    MotionPose pose = SampleMotionPose(keys, clampedFrame);
    pose.x += static_cast<float>(deltaDegrees[i]);
    keys[clampedFrame] = pose;
    WriteMotionTrackKeys(app, layer, keys);
    result.boneAnglesDeg.emplace_back(chain[i].id, static_cast<double>(pose.x));
  }
  result.ok = true;
  result.achievedTipDoc = goalDoc;
  return result;
}

}  // namespace donner::editor
