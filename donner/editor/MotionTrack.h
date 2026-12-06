#pragma once
/// @file

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Transform.h"
#include "donner/svg/SVGElement.h"

namespace donner::editor {

/// An additive local-space translation offset with an outgoing cubic timing curve.
struct MotionPose {
  float x = 0.0f;
  float y = 0.0f;
  std::array<double, 4> ease{0.333333, 0.0, 0.666667, 1.0};
};

/// Display snapshot of an editable position track kept while the render worker owns the document.
struct MotionLayer {
  svg::SVGElement target;
  std::string name;
  std::optional<std::map<int, MotionPose>> keys;
  bool locked = false;
  bool authored = false;
};

/// Sample the editable position pose in local SVG coordinates at @p frame on the 24 fps grid.
/// @param keys Authored keyframe map keyed by frame index in `[0, 48]`.
/// @param frame Frame index to sample.
/// @return Evaluated pose at @p frame.
MotionPose SampleMotionPose(const std::map<int, MotionPose>& keys, int frame);

/// Read the authored position motion channel for a stage or timeline target.
/// @param target Target SVG element.
/// @return Snapshot of the target's editable motion layer.
MotionLayer SnapshotMotionLayer(const svg::SVGElement& target);

/// Stage-space geometry of an editable position channel at the presented pose.
struct MotionHandle {
  svg::SVGElement target;
  Entity entity = entt::null;
  Transform2d capturedDocumentFromElement;
  std::optional<Box2d> bounds;
  std::vector<svg::SVGElement> ancestors;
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
};

/// One explicit key edit retained when the rendering worker holds document access.
struct PendingMotionKey {
  MotionLayer layer;
  MotionPose pose;
  int frame = 0;
  std::uint64_t generation = 0;
  std::uint64_t sourceVersion = 0;
};

}  // namespace donner::editor
