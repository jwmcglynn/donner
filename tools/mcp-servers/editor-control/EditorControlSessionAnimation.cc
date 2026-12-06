/// @file
/// Compact `animate` MCP tool: inspect/seek SMIL tracks, author keyframes &
/// cubic-Bezier curves, rig portable pivot-wrapped bones, bind artwork, and
/// solve 2-bone analytic / N-bone FABRIK IK poses.

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/editor/MotionAuthoring.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "nlohmann/json.hpp"
#include "tools/mcp-servers/editor-control/EditorControlSessionInternal.h"

namespace donner::editor::mcp {
namespace {

using nlohmann::json;

const char* ChannelName(MotionChannelKind kind) {
  switch (kind) {
    case MotionChannelKind::Position: return "position";
    case MotionChannelKind::Rotation: return "rotation";
    case MotionChannelKind::Drawing: return "drawing";
  }
  return "position";
}

json SerializeMotionLayer(const MotionLayer& layer, int currentFrame) {
  json keysJson = json::array();
  if (layer.keys.has_value()) {
    for (const auto& [frame, pose] : *layer.keys) {
      json entry{{"frame", frame}, {"curve", MotionCurveName(pose.ease)}};
      if (layer.isDrawing()) {
        entry["drawing_ref"] = pose.ref;
      } else if (layer.isRotation()) {
        entry["angle_deg"] = pose.x;
      } else {
        entry["x"] = pose.x;
        entry["y"] = pose.y;
      }
      keysJson.push_back(std::move(entry));
    }
  }

  json sampled = nullptr;
  if (layer.keys.has_value()) {
    const MotionPose pose = SampleMotionPose(*layer.keys, currentFrame);
    if (layer.isDrawing()) {
      sampled = json{{"drawing_ref", pose.ref}};
    } else if (layer.isRotation()) {
      sampled = json{{"angle_deg", pose.x}};
    } else {
      sampled = json{{"x", pose.x}, {"y", pose.y}};
    }
  }

  return json{
      {"id", std::string(layer.target.id())},
      {"name", layer.name},
      {"channel", ChannelName(layer.channel)},
      {"authored", layer.authored},
      {"locked", layer.locked},
      {"ik_bend_sign", layer.ikBendSign},
      {"sampled_pose", std::move(sampled)},
      {"keyframes", std::move(keysJson)},
      {"available_drawings", layer.availableDrawings},
  };
}

json SerializeBoneJoints(const std::vector<BoneJointInfo>& bones) {
  json out = json::array();
  for (const BoneJointInfo& bone : bones) {
    out.push_back(json{
        {"id", bone.id},
        {"parent_bone_id", bone.parentBoneId},
        {"origin", VectorToJson(bone.originDoc)},
        {"tip", VectorToJson(bone.tipDoc)},
        {"length", bone.originDoc.distance(bone.tipDoc)},
        {"ik_bend_sign", bone.ikBendSign},
        {"locked", bone.locked},
    });
  }
  return out;
}

bool ParseCurveArray(const json& arr, std::array<double, 4>* out, std::string* error) {
  if (arr.size() != 4u) {
    *error = "curve array must contain 4 numbers in [0, 1]";
    return false;
  }
  for (std::size_t i = 0; i < 4u; ++i) {
    if (!arr[i].is_number()) {
      *error = "curve array must contain 4 numbers in [0, 1]";
      return false;
    }
    const double v = arr[i].get<double>();
    if (!std::isfinite(v) || v < 0.0 || v > 1.0) {
      *error = "curve control points must be finite numbers in [0, 1]";
      return false;
    }
    (*out)[i] = v;
  }
  return true;
}

bool ParseCurveArgument(const json& arguments, std::optional<std::array<double, 4>>* out,
                        std::string* error) {
  const auto it = arguments.find("curve");
  if (it == arguments.end() || it->is_null()) {
    out->reset();
    return true;
  }
  if (it->is_string()) {
    *out = ParseMotionCurvePreset(it->get<std::string>());
    if (!out->has_value()) {
      *error = "unknown curve preset (expected hold, linear, smooth, ease_in, ease_out)";
      return false;
    }
    return true;
  }
  if (it->is_array()) {
    std::array<double, 4> values{};
    if (!ParseCurveArray(*it, &values, error)) {
      return false;
    }
    *out = values;
    return true;
  }
  *error = "curve must be a preset string or a 4-number cubic-bezier array";
  return false;
}

bool ResolveFrame(const json& arguments, double currentTimeSeconds, int* frameOut,
                  std::string* error) {
  if (arguments.contains("frame") && !arguments["frame"].is_null()) {
    if (!ReadOptionalInt(arguments, "frame", 0, frameOut, error)) {
      return false;
    }
  } else if (arguments.contains("time_seconds") && !arguments["time_seconds"].is_null()) {
    double seconds = 0.0;
    if (!ReadOptionalDouble(arguments, "time_seconds", 0.0, &seconds, error)) {
      return false;
    }
    *frameOut = static_cast<int>(std::round(seconds * kMotionFrameRate));
  } else {
    *frameOut = static_cast<int>(std::round(currentTimeSeconds * kMotionFrameRate));
  }
  if (*frameOut < 0 || *frameOut > kMotionLastFrame) {
    *error = "frame must be within [0, 48]";
    return false;
  }
  return true;
}

void ApplyChannelOverride(const json& arguments, MotionLayer* layer) {
  if (!arguments.contains("channel") || !arguments["channel"].is_string()) {
    return;
  }
  const std::string ch = arguments["channel"].get<std::string>();
  if (ch == "position") {
    layer->channel = MotionChannelKind::Position;
  } else if (ch == "rotation") {
    layer->channel = MotionChannelKind::Rotation;
  } else if (ch == "drawing") {
    layer->channel = MotionChannelKind::Drawing;
  }
}

bool ReadPoseValueForChannel(const json& arguments, const MotionLayer& layer, MotionPose* pose,
                             std::string* error) {
  if (layer.isDrawing()) {
    std::string drawingRef;
    if (!ReadRequiredString(arguments, "drawing_ref", &drawingRef, error) || drawingRef.empty() ||
        drawingRef.front() != '#') {
      *error = "drawing keyframe requires drawing_ref starting with '#'";
      return false;
    }
    pose->ref = drawingRef;
    pose->ease = kMotionEaseHold;
    return true;
  }
  if (layer.isRotation()) {
    double angleDeg = pose->x;
    if (!ReadOptionalDouble(arguments, "angle_deg", pose->x, &angleDeg, error)) {
      return false;
    }
    pose->x = static_cast<float>(angleDeg);
    return true;
  }
  double x = pose->x;
  double y = pose->y;
  if (!ReadOptionalDouble(arguments, "x", pose->x, &x, error) ||
      !ReadOptionalDouble(arguments, "y", pose->y, &y, error)) {
    return false;
  }
  pose->x = static_cast<float>(x);
  pose->y = static_cast<float>(y);
  return true;
}

bool ResolveSelectorList(
    const json& arguments, std::string_view key,
    const std::function<std::optional<svg::SVGElement>(std::string_view)>& queryFn,
    std::vector<svg::SVGElement>* out, std::string* error) {
  const auto it = arguments.find(std::string(key));
  if (it == arguments.end() || !it->is_array()) {
    return true;
  }
  for (const json& sel : *it) {
    if (!sel.is_string()) {
      *error = std::string(key) + " entries must be strings";
      return false;
    }
    const auto found = queryFn(sel.get<std::string>());
    if (!found) {
      *error = std::string(key) + " matched no element: " + sel.get<std::string>();
      return false;
    }
    out->push_back(*found);
  }
  return true;
}

json SerializeLayersAtFrame(svg::SVGDocument& document,
                            const std::optional<svg::SVGElement>& selected, int currentFrame) {
  json layersJson = json::array();
  for (const MotionLayer& layer : CollectMotionLayers(document, selected)) {
    layersJson.push_back(SerializeMotionLayer(layer, currentFrame));
  }
  return layersJson;
}

bool ParseSeekSeconds(const json& arguments, double* secondsOut, std::string* error) {
  if (arguments.contains("time_seconds") && !arguments["time_seconds"].is_null()) {
    if (!ReadOptionalDouble(arguments, "time_seconds", 0.0, secondsOut, error)) {
      return false;
    }
  } else if (arguments.contains("frame") && !arguments["frame"].is_null()) {
    int frame = 0;
    if (!ReadOptionalInt(arguments, "frame", 0, &frame, error)) {
      return false;
    }
    *secondsOut = static_cast<double>(frame) / kMotionFrameRate;
  } else {
    *error = "seek requires time_seconds or frame";
    return false;
  }
  if (!std::isfinite(*secondsOut) || *secondsOut < 0.0 || *secondsOut > 60.0) {
    *error = "time_seconds must be within [0, 60]";
    return false;
  }
  return true;
}

bool ReadRigBoneEndpoints(const json& arguments, Vector2d* startOut, Vector2d* endOut,
                          std::string* error) {
  const bool hasAll = arguments.contains("start_x") && arguments.contains("start_y") &&
                      arguments.contains("end_x") && arguments.contains("end_y");
  if (!hasAll) {
    *error = "rig_bone requires start_x, start_y, end_x, end_y";
    return false;
  }
  return ReadOptionalDouble(arguments, "start_x", 0.0, &startOut->x, error) &&
         ReadOptionalDouble(arguments, "start_y", 0.0, &startOut->y, error) &&
         ReadOptionalDouble(arguments, "end_x", 0.0, &endOut->x, error) &&
         ReadOptionalDouble(arguments, "end_y", 0.0, &endOut->y, error);
}

struct AnimateContext {
  EditorApp& app;
  double& currentTimeSeconds;
  const std::string& currentSourceText;
  std::function<std::optional<svg::SVGElement>(std::string_view)> query;
  std::function<void()> syncSource;
  std::function<json()> sourceState;
};

ToolCallResult HandleAnimateInspect(AnimateContext& ctx) {
  svg::SVGDocument& document = ctx.app.document().document();
  const int frame = std::clamp(
      static_cast<int>(std::round(ctx.currentTimeSeconds * kMotionFrameRate)), 0, kMotionLastFrame);
  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"current_time_seconds", ctx.currentTimeSeconds},
      {"current_frame", frame},
      {"frame_rate", kMotionFrameRate},
      {"last_frame", kMotionLastFrame},
      {"layers", SerializeLayersAtFrame(document, ctx.app.selectedElement(), frame)},
      {"bones", SerializeBoneJoints(CollectBoneJoints(document))},
  };
  return out;
}

ToolCallResult HandleAnimateSeek(AnimateContext& ctx, const json& arguments) {
  std::string error;
  double seconds = 0.0;
  if (!ParseSeekSeconds(arguments, &seconds, &error)) {
    return MakeErrorResult(error);
  }
  (void)ctx.app.document().setAnimationTime(seconds);
  ctx.currentTimeSeconds = seconds;
  return HandleAnimateInspect(ctx);
}

ToolCallResult HandleAnimateSetKeyframe(AnimateContext& ctx, const json& arguments) {
  std::string error;
  std::string selector;
  int frame = 0;
  if (!ReadRequiredString(arguments, "selector", &selector, &error) ||
      !ResolveFrame(arguments, ctx.currentTimeSeconds, &frame, &error)) {
    return MakeErrorResult(error);
  }
  const auto target = ctx.query(selector);
  if (!target) {
    return MakeErrorResult("selector matched no element: " + selector);
  }
  MotionLayer layer = SnapshotMotionLayer(*target);
  if (layer.locked) {
    return MakeErrorResult("target motion layer is locked");
  }
  ApplyChannelOverride(arguments, &layer);
  std::map<int, MotionPose> keys = layer.keys.value_or(
      std::map<int, MotionPose>{{0, MotionPose{}}, {kMotionLastFrame, MotionPose{}}});
  MotionPose pose = SampleMotionPose(keys, frame);
  std::optional<std::array<double, 4>> curve;
  if (!ReadPoseValueForChannel(arguments, layer, &pose, &error) ||
      !ParseCurveArgument(arguments, &curve, &error)) {
    return MakeErrorResult(error);
  }
  if (curve.has_value()) {
    pose.ease = *curve;
  }
  keys[frame] = pose;
  if (!layer.isDrawing()) {
    keys.try_emplace(0, MotionPose{});
    keys.try_emplace(kMotionLastFrame, keys.rbegin()->second);
  }
  ctx.app.recordDocumentSourceUndoOnNextFlush("Set keyframe", *target, ctx.currentSourceText,
                                              false);
  WriteMotionTrackKeys(ctx.app, layer, keys);
  ctx.app.flushFrame();
  ctx.syncSource();
  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"selector", selector},
      {"frame", frame},
      {"layer", SerializeMotionLayer(SnapshotMotionLayer(*target), frame)},
      {"source", ctx.sourceState()},
  };
  return out;
}

ToolCallResult HandleAnimateRigBone(AnimateContext& ctx, const json& arguments) {
  std::string error;
  Vector2d startDoc;
  Vector2d endDoc;
  if (!ReadRigBoneEndpoints(arguments, &startDoc, &endDoc, &error)) {
    return MakeErrorResult(error);
  }
  std::optional<svg::SVGElement> parentBone;
  if (arguments.contains("parent_bone") && arguments["parent_bone"].is_string()) {
    parentBone = ctx.query(arguments["parent_bone"].get<std::string>());
    if (!parentBone) {
      return MakeErrorResult("parent_bone selector matched no element");
    }
  }
  std::vector<svg::SVGElement> explicitBind;
  if (!ResolveSelectorList(arguments, "bind_selectors", ctx.query, &explicitBind, &error)) {
    return MakeErrorResult(error);
  }
  const CreateBoneRigResult created =
      CreateBoneRig(ctx.app, startDoc, endDoc, parentBone, explicitBind, ctx.app.editingScope());
  if (!created.ok) {
    return MakeErrorResult(created.error);
  }
  ctx.app.flushFrame();
  ctx.syncSource();
  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"bone_id", created.boneId},
      {"bound_element_ids", created.boundElementIds},
      {"bones", SerializeBoneJoints(CollectBoneJoints(ctx.app.document().document()))},
      {"source", ctx.sourceState()},
  };
  return out;
}

ToolCallResult HandleAnimateBindArtwork(AnimateContext& ctx, const json& arguments) {
  std::string error;
  std::string boneSelector;
  if (!ReadRequiredString(arguments, "bone_selector", &boneSelector, &error)) {
    return MakeErrorResult(error);
  }
  const auto bone = ctx.query(boneSelector);
  if (!bone) {
    return MakeErrorResult("bone_selector matched no element: " + boneSelector);
  }
  std::vector<svg::SVGElement> targets;
  if (arguments.contains("bind_selectors")) {
    if (!ResolveSelectorList(arguments, "bind_selectors", ctx.query, &targets, &error)) {
      return MakeErrorResult(error);
    }
  } else {
    targets = ctx.app.selectedElements();
  }
  if (!BindElementsToBone(ctx.app, *bone, targets, &error)) {
    return MakeErrorResult(error.empty() ? "failed to bind artwork to bone" : error);
  }
  ctx.app.flushFrame();
  ctx.syncSource();
  ToolCallResult out;
  out.body = json{{"ok", true},
                  {"bone_id", std::string(bone->id())},
                  {"bound_count", targets.size()},
                  {"source", ctx.sourceState()}};
  return out;
}

ToolCallResult HandleAnimatePoseIk(AnimateContext& ctx, const json& arguments) {
  std::string error;
  std::string boneSelector;
  int frame = 0;
  double targetX = 0.0;
  double targetY = 0.0;
  if (!ReadRequiredString(arguments, "bone_selector", &boneSelector, &error) ||
      !ResolveFrame(arguments, ctx.currentTimeSeconds, &frame, &error) ||
      !arguments.contains("target_x") || !arguments.contains("target_y") ||
      !ReadOptionalDouble(arguments, "target_x", 0.0, &targetX, &error) ||
      !ReadOptionalDouble(arguments, "target_y", 0.0, &targetY, &error)) {
    return MakeErrorResult(error.empty() ? "pose_ik requires bone_selector, target_x, target_y"
                                         : error);
  }
  const auto bone = ctx.query(boneSelector);
  if (!bone) {
    return MakeErrorResult("bone_selector matched no element: " + boneSelector);
  }
  const SolveIkPoseResult solved =
      SolveAndCommitIkPose(ctx.app, *bone, Vector2d(targetX, targetY), frame);
  if (!solved.ok) {
    return MakeErrorResult(solved.error);
  }
  ctx.app.flushFrame();
  const double seconds = static_cast<double>(frame) / kMotionFrameRate;
  (void)ctx.app.document().setAnimationTime(seconds);
  ctx.currentTimeSeconds = seconds;
  ctx.syncSource();
  json anglesJson = json::object();
  for (const auto& [id, deg] : solved.boneAnglesDeg) {
    anglesJson[id] = deg;
  }
  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"frame", frame},
      {"time_seconds", seconds},
      {"bone_angles_deg", std::move(anglesJson)},
      {"achieved_tip", VectorToJson(solved.achievedTipDoc)},
      {"source", ctx.sourceState()},
  };
  return out;
}

}  // namespace

ToolCallResult EditorControlSession::animateTool(const json& arguments) {
  std::string error;
  std::string op;
  if (!ReadRequiredString(arguments, "op", &op, &error) || !ensureDocumentLoaded(&error)) {
    return MakeErrorResult(error);
  }
  (void)drainPendingWritebacks();
  if (!waitUntilIdle(&error)) {
    return MakeErrorResult(error);
  }

  AnimateContext ctx{
      .app = app_,
      .currentTimeSeconds = currentTimeSeconds_,
      .currentSourceText = currentSourceText_,
      .query = [this](std::string_view sel) { return querySelector(sel); },
      .syncSource = [this]() { syncSourceTextFromDocumentIfChanged(); },
      .sourceState = [this]() { return sourceStateJson(); },
  };
  if (op == "inspect") {
    return HandleAnimateInspect(ctx);
  }
  if (op == "seek") {
    return HandleAnimateSeek(ctx, arguments);
  }
  if (op == "set_keyframe") {
    return HandleAnimateSetKeyframe(ctx, arguments);
  }
  if (op == "rig_bone") {
    return HandleAnimateRigBone(ctx, arguments);
  }
  if (op == "bind_artwork") {
    return HandleAnimateBindArtwork(ctx, arguments);
  }
  if (op == "pose_ik") {
    return HandleAnimatePoseIk(ctx, arguments);
  }
  return MakeErrorResult("unknown animate op: " + op);
}

}  // namespace donner::editor::mcp
