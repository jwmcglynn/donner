/**
 * Tests for \ref donner::svg::TransformFunction.
 */

#include "donner/svg/core/TransformFunction.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/tests/BaseTestUtils.h"

using testing::Eq;
using testing::Ne;

namespace donner::svg {

using Type = TransformFunction::Type;

namespace {

Transform2d SkewedParentFromLocal() {
  Transform2d parentFromLocal;
  parentFromLocal.data[0] = 1.5;
  parentFromLocal.data[1] = 0.25;
  parentFromLocal.data[2] = -0.5;
  parentFromLocal.data[3] = 2.0;
  parentFromLocal.data[4] = 10.0;
  parentFromLocal.data[5] = -20.0;
  return parentFromLocal;
}

}  // namespace

TEST(TransformFunctionTest, Types) {
  EXPECT_EQ(TransformFunction::Matrix(SkewedParentFromLocal()).type(), Type::Matrix);
  EXPECT_EQ(TransformFunction::Translate({1, 2}).type(), Type::Translate);
  EXPECT_EQ(TransformFunction::Scale({1, 2}).type(), Type::Scale);
  EXPECT_EQ(TransformFunction::Rotate(30).type(), Type::Rotate);
  EXPECT_EQ(TransformFunction::SkewX(30).type(), Type::SkewX);
  EXPECT_EQ(TransformFunction::SkewY(30).type(), Type::SkewY);
}

/// Like `SVGTransform.angle`, only the functions that take an angle report one.
TEST(TransformFunctionTest, AngleAndCenter) {
  EXPECT_EQ(TransformFunction::Rotate(30, {10, 20}).angleDegrees(), 30.0);
  EXPECT_EQ(TransformFunction::SkewX(-15).angleDegrees(), -15.0);
  EXPECT_EQ(TransformFunction::SkewY(400).angleDegrees(), 400.0);
  EXPECT_EQ(TransformFunction::Translate({5, 6}).angleDegrees(), 0.0);
  EXPECT_EQ(TransformFunction::Scale({5, 6}).angleDegrees(), 0.0);
  EXPECT_EQ(TransformFunction::Matrix(SkewedParentFromLocal()).angleDegrees(), 0.0);

  EXPECT_THAT(TransformFunction::Rotate(30, {10, 20}).center(), Vector2Eq(10, 20));
  EXPECT_THAT(TransformFunction::Rotate(30).center(), Vector2Eq(0, 0));
  EXPECT_THAT(TransformFunction::Translate({5, 6}).center(), Vector2Eq(0, 0));
}

TEST(TransformFunctionTest, Transform) {
  EXPECT_THAT(TransformFunction::Matrix(SkewedParentFromLocal()).parentFromLocal(),
              TransformEq(SkewedParentFromLocal()));
  EXPECT_THAT(TransformFunction::Translate({5, 6}).parentFromLocal(),
              TransformIs(1, 0, 0, 1, 5, 6));
  EXPECT_THAT(TransformFunction::Scale({5, 6}).parentFromLocal(), TransformIs(5, 0, 0, 6, 0, 0));
  EXPECT_THAT(TransformFunction::Rotate(90).parentFromLocal(), TransformIs(0, 1, -1, 0, 0, 0));
  // A quarter turn around (10, 20) keeps that point in place.
  EXPECT_THAT(TransformFunction::Rotate(90, {10, 20}).parentFromLocal(),
              TransformIs(0, 1, -1, 0, 30, 10));
  EXPECT_THAT(TransformFunction::SkewX(45).parentFromLocal(), TransformIs(1, 0, 1, 1, 0, 0));
  EXPECT_THAT(TransformFunction::SkewY(45).parentFromLocal(), TransformIs(1, 1, 0, 1, 0, 0));
}

TEST(TransformFunctionTest, Consolidate) {
  EXPECT_THAT(TransformFunction::ConsolidatedParentFromLocal({}), TransformIsIdentity());

  // The last function applies to the content first: scale, then translate.
  const std::vector<TransformFunction> functions = {TransformFunction::Translate({10, 20}),
                                                    TransformFunction::Scale({2, 3})};
  EXPECT_THAT(TransformFunction::ConsolidatedParentFromLocal(functions),
              TransformIs(2, 0, 0, 3, 10, 20));
}

TEST(TransformFunctionTest, Serialize) {
  EXPECT_EQ(TransformFunction::Serialize({}), "");

  const std::vector<TransformFunction> functions = {
      TransformFunction::Matrix(SkewedParentFromLocal()),
      TransformFunction::Translate({5, 6}),
      TransformFunction::Scale({2, 0.5}),
      TransformFunction::Rotate(30, {10, 10}),
      TransformFunction::SkewX(-15),
      TransformFunction::SkewY(0.1),
  };
  EXPECT_EQ(TransformFunction::Serialize(functions),
            "matrix(1.5 0.25 -0.5 2 10 -20) translate(5 6) scale(2 0.5) rotate(30 10 10) "
            "skewX(-15) skewY(0.1)");
}

TEST(TransformFunctionTest, SerializeLeavesOutDefaults) {
  const std::vector<TransformFunction> functions = {
      TransformFunction::Translate({5, 0}), TransformFunction::Scale({2, 2}),
      TransformFunction::Rotate(30), TransformFunction::Rotate(30, {0, 5}),
      TransformFunction::Rotate(30, {5, 0})};
  EXPECT_EQ(TransformFunction::Serialize(functions),
            "translate(5) scale(2) rotate(30) rotate(30 0 5) rotate(30 5 0)");
}

/// \ref Vector2d compares with a tolerance, so a center close to the origin must not be dropped.
TEST(TransformFunctionTest, KeepsTinyCenter) {
  const TransformFunction function = TransformFunction::Rotate(180, {1e-17, 0});
  EXPECT_THAT(function, ToStringIs("rotate(180 1e-17 0)"));
  EXPECT_THAT(function.parentFromLocal().data[4], Eq(2e-17));
}

TEST(TransformFunctionTest, Equality) {
  EXPECT_THAT(TransformFunction::Rotate(30, {1, 2}), Eq(TransformFunction::Rotate(30, {1, 2})));
  EXPECT_THAT(TransformFunction::Rotate(30, {1, 2}), Ne(TransformFunction::Rotate(30, {1, 3})));
  EXPECT_THAT(TransformFunction::SkewX(30), Ne(TransformFunction::SkewY(30)));
  EXPECT_THAT(TransformFunction::Translate({1, 1}), Ne(TransformFunction::Scale({1, 1})));
}

}  // namespace donner::svg
