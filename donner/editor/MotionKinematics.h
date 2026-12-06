#pragma once
/// @file
///
/// Pure geometry and inverse-kinematics helpers for editor skeletal authoring.
/// Kept independent of ImGui and ECS state so both stage rendering and unit
/// tests share one deterministic implementation.

#include <array>
#include <span>
#include <vector>

#include "donner/base/Vector2.h"

namespace donner::editor {

/// Screen-space geometry for a single tapered skeleton bone silhouette
/// (rounded start bulb, tangent taper neck, and circular end bulb), plus its
/// expanded outer halo for high-contrast rendering over arbitrary artwork.
struct LegacyBoneScreenGeometry {
  /// Concentric layer (outer border or inner fill) of a bone silhouette.
  struct Layer {
    Vector2d startCenter = Vector2d::Zero();
    double startRadius = 0.0;
    Vector2d endCenter = Vector2d::Zero();
    double endRadius = 0.0;
    /// True when the bone is long enough to connect the bulbs with a tapered shaft.
    bool hasShaft = false;
    /// Four-vertex convex quad `[startArcNeg, startArcPos, endNeckPos, endNeckNeg]`.
    std::array<Vector2d, 4> shaftQuad = {};
  };

  Layer outerBorder;  ///< Expanded white outer halo layer.
  Layer innerFill;    ///< Colored inner bone silhouette layer.
};

/// Build screen-space silhouette layers for a bone from @p startScreen to @p endScreen.
LegacyBoneScreenGeometry BuildLegacyBoneGeometry(const Vector2d& startScreen,
                                                 const Vector2d& endScreen, double scale = 1.0);

/// Analytic two-bone inverse-kinematics result.
struct TwoBoneIkSolution {
  double upperLocalDeltaDegrees = 0.0;  ///< Additive rotation for the root bone, in degrees.
  double lowerLocalDeltaDegrees = 0.0;  ///< Additive rotation for the child bone, in degrees.
  Vector2d solvedJointPosition = Vector2d::Zero();  ///< Resulting intermediate joint position.
  Vector2d solvedTipPosition = Vector2d::Zero();    ///< Resulting end-effector position.
};

/// Solve analytic two-bone IK for a parent-child limb in rest coordinates.
///
/// @param rootPos Fixed root pivot position.
/// @param restJointPos Intermediate joint position at rest (zero rotation).
/// @param restTipPos End-effector tip position at rest (zero rotation).
/// @param targetGoalPos Desired end-effector position.
/// @param preferredBendSign `+1` or `-1` to force elbow bend side, or `0` to infer from the rest
///   pose (defaulting to `+1` when the rest pose is collinear).
TwoBoneIkSolution SolveTwoBoneIk(const Vector2d& rootPos, const Vector2d& restJointPos,
                                 const Vector2d& restTipPos, const Vector2d& targetGoalPos,
                                 int preferredBendSign = 0);

/// Solve hierarchical local rotation deltas (in degrees) for an N-bone chain (`restJointPositions`
/// has `N + 1` points from pinned root `[0]` to rest end-effector `[N]`).
///
/// Uses exact aim for 1 bone, analytic two-bone IK for 2 bones, and bounded deterministic FABRIK
/// for 3 or more bones.
std::vector<double> SolveChainIk(std::span<const Vector2d> restJointPositions,
                                 const Vector2d& targetGoalPos, int preferredBendSign = 0);

}  // namespace donner::editor
