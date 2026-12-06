#pragma once
/// @file
///
/// Headless DOM authoring helpers for SMIL motion tracks, lossless bone rigs,
/// and skeletal inverse-kinematics posing. Shared by the interactive editor UI
/// (`MotionTimeline.cc`, `MotionRigging.cc`) and the headless editor-control
/// MCP server (`EditorControlSessionAnimation.cc`).

#include <array>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/MotionTrack.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGElement.h"

namespace donner::editor {

/// Standard timeline grid rate (frames per second) and final frame index (2 seconds).
inline constexpr int kMotionFrameRate = 24;
inline constexpr int kMotionLastFrame = 48;

/// Built-in outgoing cubic-Bezier easing curves.
inline constexpr std::array<double, 4> kMotionEaseHold{1.0, 0.0, 1.0, 0.0};
inline constexpr std::array<double, 4> kMotionEaseLinear{0.0, 0.0, 1.0, 1.0};
inline constexpr std::array<double, 4> kMotionEaseSmooth{0.333333, 0.0, 0.666667, 1.0};
inline constexpr std::array<double, 4> kMotionEaseIn{0.42, 0.0, 1.0, 1.0};
inline constexpr std::array<double, 4> kMotionEaseOut{0.0, 0.0, 0.58, 1.0};

/// Return the display name for @p curve ("Hold", "Linear", "Smooth", "Ease in", "Ease out", or
/// "Custom").
const char* MotionCurveName(const std::array<double, 4>& curve);

/// Parse a named curve preset ("hold", "linear", "smooth", "ease_in", "ease_out").
std::optional<std::array<double, 4>> ParseMotionCurvePreset(std::string_view name);

/// Collect all authored motion layers in @p doc, optionally prepending @p selected if attached.
std::vector<MotionLayer> CollectMotionLayers(svg::SVGDocument& doc,
                                             const std::optional<svg::SVGElement>& selected);

/// Write @p keys onto @p layer's DOM track via `EditorApp::applyMutation`.
void WriteMotionTrackKeys(EditorApp& app, const MotionLayer& layer,
                          const std::map<int, MotionPose>& keys);

/// Headless snapshot of one rotational bone joint in document space.
struct BoneJointInfo {
  svg::SVGElement element;
  std::string id;
  std::string parentBoneId;
  Vector2d originDoc = Vector2d::Zero();
  Vector2d tipDoc = Vector2d::Zero();
  Vector2d boneEndLocal = Vector2d::Zero();
  int ikBendSign = 0;
  bool locked = false;
};

/// Inspect all rotational bone joints currently present in @p doc.
std::vector<BoneJointInfo> CollectBoneJoints(svg::SVGDocument& doc);

/// Result of creating a lossless pivot-wrapped bone rig on the document.
struct CreateBoneRigResult {
  bool ok = false;
  std::string boneId;
  std::optional<svg::SVGGElement> boneElement;
  std::vector<std::string> boundElementIds;
  std::string error;
};

/// Construct a portable pivot-wrapped `<g>` bone rig on @p app from @p startDoc to @p endDoc.
///
/// If @p explicitBindTargets is non-empty, binds those unlocked non-bone elements; otherwise
/// auto-binds unlocked sibling elements whose bounds overlap at least 15% of the bone segment
/// (excluding full-canvas backgrounds). Records one Undo entry on next flush.
CreateBoneRigResult CreateBoneRig(
    EditorApp& app, const Vector2d& startDoc, const Vector2d& endDoc,
    const std::optional<svg::SVGElement>& parentBone,
    std::span<const svg::SVGElement> explicitBindTargets,
    const std::optional<svg::SVGElement>& editingScope = std::nullopt);

/// Bind @p elements into @p bone's inner counter-translate group as one Undo entry.
bool BindElementsToBone(EditorApp& app, const svg::SVGElement& bone,
                        std::span<const svg::SVGElement> elements, std::string* error = nullptr);

/// Result of solving and committing a multi-bone IK pose at a target frame.
struct SolveIkPoseResult {
  bool ok = false;
  std::vector<std::pair<std::string, double>> boneAnglesDeg;
  Vector2d achievedTipDoc = Vector2d::Zero();
  std::string error;
};

/// Solve 2-bone analytic IK or N-bone FABRIK for @p tipBone toward @p goalDoc and commit atomic
/// rotation keyframes at @p frame across the chain as one Undo entry.
SolveIkPoseResult SolveAndCommitIkPose(EditorApp& app, const svg::SVGElement& tipBone,
                                       const Vector2d& goalDoc, int frame);

}  // namespace donner::editor
