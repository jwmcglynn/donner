#include "donner/editor/MotionKinematics.h"

#include <algorithm>
#include <cmath>

#include "donner/base/MathUtils.h"

namespace donner::editor {
namespace {

constexpr double kBaseStartRadius = 7.0;
constexpr double kBaseEndRadius = 4.5;
constexpr double kBaseNeckRadius = 1.3;
constexpr double kBaseBorderWidth = 2.0;
constexpr double kRadiansToDegrees = 180.0 / MathConstants<double>::kPi;
constexpr int kMaxFabrikIterations = 16;
constexpr double kFabrikTolerance = 1e-3;

bool IsFinitePoint(const Vector2d& point) {
  return std::isfinite(point.x) && std::isfinite(point.y);
}

double NormalizeAngleRadians(double angle) {
  if (!std::isfinite(angle)) {
    return 0.0;
  }
  constexpr double kTwoPi = 2.0 * MathConstants<double>::kPi;
  return std::remainder(angle, kTwoPi);
}

LegacyBoneScreenGeometry::Layer BuildBoneLayer(const Vector2d& startScreen,
                                               const Vector2d& endScreen, double startRadius,
                                               double endRadius, double neckRadius) {
  LegacyBoneScreenGeometry::Layer layer;
  layer.startCenter = startScreen;
  layer.startRadius = startRadius;
  layer.endCenter = endScreen;
  layer.endRadius = endRadius;

  const double dist = startScreen.distance(endScreen);
  if (dist <= startRadius + 0.5) {
    return layer;
  }

  const double direction = std::atan2(endScreen.y - startScreen.y, endScreen.x - startScreen.x);
  const Vector2d perp(-std::sin(direction), std::cos(direction));
  const Vector2d endNeckPos = endScreen + perp * neckRadius;
  const Vector2d endNeckNeg = endScreen - perp * neckRadius;
  const double distToOffset = startScreen.distance(endNeckPos);
  if (distToOffset <= startRadius + 1e-6) {
    return layer;
  }

  const double startAngle = std::acos(std::clamp(startRadius / distToOffset, -1.0, 1.0));
  const double negAngle = direction - startAngle;
  const double posAngle = direction + startAngle;
  const Vector2d startArcNeg =
      startScreen + Vector2d(std::cos(negAngle), std::sin(negAngle)) * startRadius;
  const Vector2d startArcPos =
      startScreen + Vector2d(std::cos(posAngle), std::sin(posAngle)) * startRadius;

  layer.hasShaft = true;
  layer.shaftQuad = {startArcNeg, startArcPos, endNeckPos, endNeckNeg};
  return layer;
}

int ResolveBendSign(const Vector2d& upper, const Vector2d& lower, int preferredBendSign) {
  if (preferredBendSign != 0) {
    return preferredBendSign > 0 ? 1 : -1;
  }
  const double cross = upper.x * lower.y - upper.y * lower.x;
  return cross < -1e-6 ? -1 : 1;
}

std::vector<double> ChainDeltasFromPositions(std::span<const Vector2d> restJointPositions,
                                             std::span<const Vector2d> solvedPositions) {
  const std::size_t boneCount = restJointPositions.size() - 1u;
  std::vector<double> deltas(boneCount, 0.0);
  double cumulativeDelta = 0.0;
  for (std::size_t i = 0; i < boneCount; ++i) {
    const Vector2d restSeg = restJointPositions[i + 1u] - restJointPositions[i];
    const Vector2d solvedSeg = solvedPositions[i + 1u] - solvedPositions[i];
    if (restSeg.length() < 1e-9 || solvedSeg.length() < 1e-9) {
      continue;
    }
    const double restAngle = std::atan2(restSeg.y, restSeg.x);
    const double solvedAngle = std::atan2(solvedSeg.y, solvedSeg.x);
    const double localDelta = NormalizeAngleRadians(solvedAngle - (restAngle + cumulativeDelta));
    deltas[i] = localDelta * kRadiansToDegrees;
    cumulativeDelta += localDelta;
  }
  return deltas;
}

void RunFabrikPass(std::vector<Vector2d>& points, const std::vector<double>& lengths,
                   const Vector2d& rootPos, const Vector2d& targetGoalPos) {
  const std::size_t boneCount = lengths.size();
  points[boneCount] = targetGoalPos;
  for (std::size_t i = boneCount; i > 0u; --i) {
    const Vector2d dir = points[i - 1u] - points[i];
    const double dist = dir.length();
    points[i - 1u] =
        points[i] + (dist > 1e-9 ? dir * (lengths[i - 1u] / dist) : Vector2d(lengths[i - 1u], 0.0));
  }
  points[0] = rootPos;
  for (std::size_t i = 0; i < boneCount; ++i) {
    const Vector2d dir = points[i + 1u] - points[i];
    const double dist = dir.length();
    points[i + 1u] =
        points[i] + (dist > 1e-9 ? dir * (lengths[i] / dist) : Vector2d(lengths[i], 0.0));
  }
}

std::vector<double> SolveSingleBoneIk(const Vector2d& rootPos, const Vector2d& restTipPos,
                                      const Vector2d& targetGoalPos) {
  const Vector2d restSeg = restTipPos - rootPos;
  const Vector2d toGoal = targetGoalPos - rootPos;
  if (restSeg.length() < 1e-6 || toGoal.length() < 1e-6) {
    return {0.0};
  }
  const double delta =
      NormalizeAngleRadians(std::atan2(toGoal.y, toGoal.x) - std::atan2(restSeg.y, restSeg.x));
  return {delta * kRadiansToDegrees};
}

std::vector<double> SolveFabrikChainIk(std::span<const Vector2d> restJointPositions,
                                       const Vector2d& targetGoalPos) {
  const std::size_t boneCount = restJointPositions.size() - 1u;
  std::vector<double> lengths(boneCount, 0.0);
  double totalLength = 0.0;
  for (std::size_t i = 0; i < boneCount; ++i) {
    lengths[i] = restJointPositions[i].distance(restJointPositions[i + 1u]);
    totalLength += lengths[i];
  }
  std::vector<Vector2d> points(restJointPositions.begin(), restJointPositions.end());
  const Vector2d rootPos = restJointPositions[0];
  if (rootPos.distance(targetGoalPos) >= totalLength) {
    const Vector2d dir = targetGoalPos - rootPos;
    const double dist = dir.length();
    const Vector2d unit = dist > 1e-9 ? dir / dist : Vector2d(1.0, 0.0);
    for (std::size_t i = 0; i < boneCount; ++i) {
      points[i + 1u] = points[i] + unit * lengths[i];
    }
    return ChainDeltasFromPositions(restJointPositions, points);
  }
  for (int iter = 0; iter < kMaxFabrikIterations; ++iter) {
    RunFabrikPass(points, lengths, rootPos, targetGoalPos);
    if (points[boneCount].distance(targetGoalPos) <= kFabrikTolerance) {
      break;
    }
  }
  return ChainDeltasFromPositions(restJointPositions, points);
}

}  // namespace

LegacyBoneScreenGeometry BuildLegacyBoneGeometry(const Vector2d& startScreen,
                                                 const Vector2d& endScreen, double scale) {
  const double clampedScale = std::max(0.25, scale);
  const double startRadius = kBaseStartRadius * clampedScale;
  const double endRadius = kBaseEndRadius * clampedScale;
  const double neckRadius = kBaseNeckRadius * clampedScale;
  const double border = kBaseBorderWidth * clampedScale;

  LegacyBoneScreenGeometry geometry;
  geometry.outerBorder = BuildBoneLayer(startScreen, endScreen, startRadius + border,
                                        endRadius + border, neckRadius + border);
  geometry.innerFill = BuildBoneLayer(startScreen, endScreen, startRadius, endRadius, neckRadius);
  return geometry;
}

TwoBoneIkSolution SolveTwoBoneIk(const Vector2d& rootPos, const Vector2d& restJointPos,
                                 const Vector2d& restTipPos, const Vector2d& targetGoalPos,
                                 int preferredBendSign) {
  TwoBoneIkSolution result;
  if (!IsFinitePoint(rootPos) || !IsFinitePoint(restJointPos) || !IsFinitePoint(restTipPos) ||
      !IsFinitePoint(targetGoalPos)) {
    return result;
  }
  const Vector2d upper = restJointPos - rootPos;
  const Vector2d lower = restTipPos - restJointPos;
  const double len1 = upper.length();
  const double len2 = lower.length();
  result.solvedJointPosition = restJointPos;
  result.solvedTipPosition = restTipPos;
  if (len1 < 1e-6 || len2 < 1e-6) {
    return result;
  }

  const int bendSign = ResolveBendSign(upper, lower, preferredBendSign);
  const Vector2d toGoal = targetGoalPos - rootPos;
  const double goalDist = toGoal.length();
  const double minReach = std::abs(len1 - len2) + 1e-6;
  const double maxReach = len1 + len2;
  const double reach = std::clamp(goalDist, minReach, maxReach);
  const double restUpperAngle = std::atan2(upper.y, upper.x);
  const double restLowerAngle = std::atan2(lower.y, lower.x);
  const double goalAngle = goalDist > 1e-9 ? std::atan2(toGoal.y, toGoal.x) : restUpperAngle;

  const double cosAlpha =
      std::clamp((reach * reach + len1 * len1 - len2 * len2) / (2.0 * reach * len1), -1.0, 1.0);
  const double cosBeta =
      std::clamp((reach * reach - len1 * len1 - len2 * len2) / (2.0 * len1 * len2), -1.0, 1.0);
  const double upperWorldAngle = goalAngle - static_cast<double>(bendSign) * std::acos(cosAlpha);
  const double lowerWorldAngle =
      upperWorldAngle + static_cast<double>(bendSign) * std::acos(cosBeta);

  const double upperDeltaRad = NormalizeAngleRadians(upperWorldAngle - restUpperAngle);
  const double lowerDeltaRad =
      NormalizeAngleRadians(lowerWorldAngle - (restLowerAngle + upperDeltaRad));
  result.upperLocalDeltaDegrees = upperDeltaRad * kRadiansToDegrees;
  result.lowerLocalDeltaDegrees = lowerDeltaRad * kRadiansToDegrees;
  result.solvedJointPosition =
      rootPos + Vector2d(std::cos(upperWorldAngle), std::sin(upperWorldAngle)) * len1;
  result.solvedTipPosition = result.solvedJointPosition +
                             Vector2d(std::cos(lowerWorldAngle), std::sin(lowerWorldAngle)) * len2;
  return result;
}

std::vector<double> SolveChainIk(std::span<const Vector2d> restJointPositions,
                                 const Vector2d& targetGoalPos, int preferredBendSign) {
  if (restJointPositions.size() < 2u || !IsFinitePoint(targetGoalPos) ||
      !std::all_of(restJointPositions.begin(), restJointPositions.end(), IsFinitePoint)) {
    return {};
  }
  const std::size_t boneCount = restJointPositions.size() - 1u;
  if (boneCount == 1u) {
    return SolveSingleBoneIk(restJointPositions[0], restJointPositions[1], targetGoalPos);
  }
  if (boneCount == 2u) {
    const TwoBoneIkSolution solution =
        SolveTwoBoneIk(restJointPositions[0], restJointPositions[1], restJointPositions[2],
                       targetGoalPos, preferredBendSign);
    return {solution.upperLocalDeltaDegrees, solution.lowerLocalDeltaDegrees};
  }
  return SolveFabrikChainIk(restJointPositions, targetGoalPos);
}

}  // namespace donner::editor
