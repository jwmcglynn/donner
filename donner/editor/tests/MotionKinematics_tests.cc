#include "donner/editor/MotionKinematics.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>

#include "donner/base/MathUtils.h"
#include "donner/base/Transform.h"

namespace donner::editor {
namespace {

using testing::DoubleNear;
using testing::SizeIs;

Vector2d ForwardKinematicsTip(std::span<const Vector2d> restJoints,
                              std::span<const double> localDeltasDeg) {
  constexpr double kDegToRad = MathConstants<double>::kPi / 180.0;
  Vector2d current = restJoints.front();
  double cumulativeRad = 0.0;
  for (std::size_t i = 0; i < localDeltasDeg.size(); ++i) {
    cumulativeRad += localDeltasDeg[i] * kDegToRad;
    const Vector2d restSeg = restJoints[i + 1u] - restJoints[i];
    current += Transform2d::Rotate(cumulativeRad).transformVector(restSeg);
  }
  return current;
}

TEST(MotionKinematicsTest, LegacyBoneGeometryProducesTaperedShaftAndOuterBorder) {
  const LegacyBoneScreenGeometry geom =
      BuildLegacyBoneGeometry(Vector2d(10.0, 20.0), Vector2d(90.0, 20.0), 1.0);
  EXPECT_TRUE(geom.innerFill.hasShaft);
  EXPECT_TRUE(geom.outerBorder.hasShaft);
  EXPECT_GT(geom.outerBorder.startRadius, geom.innerFill.startRadius);
  EXPECT_GT(geom.outerBorder.endRadius, geom.innerFill.endRadius);
  EXPECT_THAT(geom.innerFill.startCenter.x, DoubleNear(10.0, 1e-6));
  EXPECT_THAT(geom.innerFill.endCenter.x, DoubleNear(90.0, 1e-6));
  // Shaft tapers from wider start arc to narrower neck at the end bulb.
  const double startWidth = geom.innerFill.shaftQuad[0].distance(geom.innerFill.shaftQuad[1]);
  const double endWidth = geom.innerFill.shaftQuad[2].distance(geom.innerFill.shaftQuad[3]);
  EXPECT_GT(startWidth, endWidth);
}

TEST(MotionKinematicsTest, LegacyBoneGeometryOmitsShaftForShortBone) {
  const LegacyBoneScreenGeometry geom =
      BuildLegacyBoneGeometry(Vector2d(10.0, 20.0), Vector2d(12.0, 20.0), 1.0);
  EXPECT_FALSE(geom.innerFill.hasShaft);
  EXPECT_FALSE(geom.outerBorder.hasShaft);
}

TEST(MotionKinematicsTest, TwoBoneIkReachesTargetAndComposesHierarchically) {
  const Vector2d root(98.0, 124.0);
  const Vector2d restElbow(73.0, 132.0);
  const Vector2d restWrist(52.0, 118.0);
  const Vector2d goal(72.0, 90.0);

  const TwoBoneIkSolution solution = SolveTwoBoneIk(root, restElbow, restWrist, goal, +1);
  EXPECT_THAT(solution.solvedTipPosition.x, DoubleNear(goal.x, 1e-3));
  EXPECT_THAT(solution.solvedTipPosition.y, DoubleNear(goal.y, 1e-3));

  // Verify segment lengths are preserved exactly.
  EXPECT_THAT(root.distance(solution.solvedJointPosition),
              DoubleNear(root.distance(restElbow), 1e-4));
  EXPECT_THAT(solution.solvedJointPosition.distance(solution.solvedTipPosition),
              DoubleNear(restElbow.distance(restWrist), 1e-4));

  // Verify hierarchical parent + child local rotation deltas reproduce the exact tip.
  const std::array<Vector2d, 3> rest = {root, restElbow, restWrist};
  const std::array<double, 2> deltas = {solution.upperLocalDeltaDegrees,
                                        solution.lowerLocalDeltaDegrees};
  const Vector2d fkTip = ForwardKinematicsTip(rest, deltas);
  EXPECT_THAT(fkTip.x, DoubleNear(goal.x, 1e-3));
  EXPECT_THAT(fkTip.y, DoubleNear(goal.y, 1e-3));
}

TEST(MotionKinematicsTest, TwoBoneIkClampsUnreachableGoalAlongGoalRay) {
  const Vector2d root(0.0, 0.0);
  const Vector2d restElbow(30.0, 0.0);
  const Vector2d restWrist(50.0, 0.0);
  const Vector2d farGoal(0.0, 200.0);

  const TwoBoneIkSolution solution = SolveTwoBoneIk(root, restElbow, restWrist, farGoal, +1);
  EXPECT_THAT(solution.solvedTipPosition.x, DoubleNear(0.0, 1e-3));
  EXPECT_THAT(solution.solvedTipPosition.y, DoubleNear(50.0, 1e-3));
}

TEST(MotionKinematicsTest, ThreeBoneChainIkUsesDeterministicFabrik) {
  const std::array<Vector2d, 4> rest = {Vector2d(0.0, 0.0), Vector2d(30.0, 0.0),
                                        Vector2d(60.0, 0.0), Vector2d(80.0, 10.0)};
  const Vector2d goal(45.0, 45.0);

  const std::vector<double> deltas = SolveChainIk(rest, goal);
  ASSERT_THAT(deltas, SizeIs(3u));
  const Vector2d fkTip = ForwardKinematicsTip(rest, deltas);
  EXPECT_THAT(fkTip.x, DoubleNear(goal.x, 1e-2));
  EXPECT_THAT(fkTip.y, DoubleNear(goal.y, 1e-2));
}

}  // namespace
}  // namespace donner::editor
