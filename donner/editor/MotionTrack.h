#pragma once
/// @file

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Transform.h"
#include "donner/svg/SVGElement.h"

namespace donner::editor {

/// Kind of authored motion channel on a timeline layer.
enum class MotionChannelKind : std::uint8_t {
  Position,  ///< Additive translation track (`data-donner-motion="position"`).
  Rotation,  ///< Additive joint rotation track (`data-donner-motion="rotation"`).
  Drawing,   ///< Discrete cel/drawing swap track (`data-donner-motion="drawing"`).
};

/// An authored keyframe value (translation, rotation degrees, or drawing href) with outgoing ease.
struct MotionPose {
  float x = 0.0f;
  float y = 0.0f;
  std::array<double, 4> ease{0.333333, 0.0, 0.666667, 1.0};
  std::string ref;  ///< Target fragment reference for `MotionChannelKind::Drawing` (e.g. `#cel1`).
};

/// Display snapshot of an editable motion track kept while the render worker owns the document.
struct MotionLayer {
  svg::SVGElement target;
  std::string name;
  std::optional<std::map<int, MotionPose>> keys;
  MotionChannelKind channel = MotionChannelKind::Position;
  std::vector<std::string> availableDrawings;
  int ikBendSign = 0;  ///< `+1` positive bend, `-1` negative bend, `0` infer from rest pose.
  bool locked = false;
  bool authored = false;

  /// True when this layer drives a skeletal rotation joint.
  bool isRotation() const { return channel == MotionChannelKind::Rotation; }
  /// True when this layer drives discrete drawing/cel swaps.
  bool isDrawing() const { return channel == MotionChannelKind::Drawing; }
};

/// Sample the editable pose in local SVG coordinates at @p frame on the 24 fps grid.
/// @param keys Authored keyframe map keyed by frame index in `[0, 48]`.
/// @param frame Frame index to sample.
/// @return Evaluated pose at @p frame.
MotionPose SampleMotionPose(const std::map<int, MotionPose>& keys, int frame);

/// Read the authored motion channel for a stage or timeline target.
/// @param target Target SVG element.
/// @return Snapshot of the target's editable motion layer.
MotionLayer SnapshotMotionLayer(const svg::SVGElement& target);

/// Stage-space geometry of an editable motion channel at the presented pose.
struct MotionHandle {
  svg::SVGElement target;
  Entity entity = entt::null;
  Transform2d capturedDocumentFromElement;
  std::optional<Box2d> bounds;
  Vector2d tip = Vector2d::Zero();
  MotionChannelKind channel = MotionChannelKind::Position;
  int ikBendSign = 0;
  std::vector<svg::SVGElement> ancestors;

  /// True when this handle represents a rotational bone joint.
  bool isRotation() const { return channel == MotionChannelKind::Rotation; }
};

/// One bone participating in an active multi-bone inverse-kinematics drag gesture.
struct MotionIkChainEntry {
  MotionHandle handle;
  MotionLayer layer;
  MotionPose startPose;
  MotionPose currentPose;
  Transform2d documentFromCapturedDocument;
};

/// A stage drag gesture retains its starting pose until the author commits or cancels the key.
struct MotionStageGesture {
  MotionHandle handle;
  MotionPose start;
  MotionPose value;
  Vector2d press;
  Transform2d initialDocumentFromCapturedDocument;
  Transform2d documentFromCapturedDocument;
  std::uint64_t generation = 0;
  std::uint64_t sourceVersion = 0;
  bool held = true;
  bool moved = false;
  bool isIk = false;
  std::vector<MotionIkChainEntry> ikChain;
  std::vector<Vector2d> ikRestJoints;
  int ikBendSign = 0;
};

/// In-progress interactive bone creation drag on the stage.
struct BoneRigDraft {
  Vector2d startDoc = Vector2d::Zero();
  Vector2d endDoc = Vector2d::Zero();
  std::optional<svg::SVGElement> parentBone;
  bool active = false;
};

/// In-progress horizontal drag retiming an intermediate keyframe on the dope sheet.
struct MotionKeyDragState {
  svg::SVGElement target;
  int originalFrame = -1;
  int previewFrame = -1;
  bool moved = false;
};

/// One explicit key edit (or atomic multi-bone IK batch) retained while the render worker runs.
struct PendingMotionKey {
  MotionLayer layer;
  MotionPose pose;
  std::vector<std::pair<MotionLayer, MotionPose>> batchUpdates;
  std::optional<std::map<int, MotionPose>> replacementKeys;
  std::optional<int> seekFrameAfterApply;
  int frame = 0;
  std::uint64_t generation = 0;
  std::uint64_t sourceVersion = 0;
};

}  // namespace donner::editor
