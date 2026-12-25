/**
 * Tests for the enumerations of filter element attributes. Each has one keyword table, for parsing
 * and for its ostream output operator.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/svg/core/ChannelSelector.h"
#include "donner/svg/core/ColorMatrixType.h"
#include "donner/svg/core/FilterEdgeMode.h"
#include "donner/svg/core/MorphologyOperator.h"
#include "donner/svg/core/TransferFunctionType.h"
#include "donner/svg/core/TurbulenceType.h"

namespace donner::svg {

/// @test Ostream output \c operator<< for all \ref ColorMatrixType values.
TEST(FilterEnumsTest, ColorMatrixTypeOstreamOutput) {
  EXPECT_THAT(ColorMatrixType::Matrix, ToStringIs("matrix"));
  EXPECT_THAT(ColorMatrixType::Saturate, ToStringIs("saturate"));
  EXPECT_THAT(ColorMatrixType::HueRotate, ToStringIs("hueRotate"));
  EXPECT_THAT(ColorMatrixType::LuminanceToAlpha, ToStringIs("luminanceToAlpha"));
}

/// @test Ostream output \c operator<< for all \ref FilterEdgeMode values.
TEST(FilterEnumsTest, FilterEdgeModeOstreamOutput) {
  EXPECT_THAT(FilterEdgeMode::None, ToStringIs("none"));
  EXPECT_THAT(FilterEdgeMode::Duplicate, ToStringIs("duplicate"));
  EXPECT_THAT(FilterEdgeMode::Wrap, ToStringIs("wrap"));
}

/// @test Ostream output \c operator<< for all \ref TransferFunctionType values.
TEST(FilterEnumsTest, TransferFunctionTypeOstreamOutput) {
  EXPECT_THAT(TransferFunctionType::Identity, ToStringIs("identity"));
  EXPECT_THAT(TransferFunctionType::Table, ToStringIs("table"));
  EXPECT_THAT(TransferFunctionType::Discrete, ToStringIs("discrete"));
  EXPECT_THAT(TransferFunctionType::Linear, ToStringIs("linear"));
  EXPECT_THAT(TransferFunctionType::Gamma, ToStringIs("gamma"));
}

/// @test Ostream output \c operator<< for all \ref MorphologyOperator values.
TEST(FilterEnumsTest, MorphologyOperatorOstreamOutput) {
  EXPECT_THAT(MorphologyOperator::Erode, ToStringIs("erode"));
  EXPECT_THAT(MorphologyOperator::Dilate, ToStringIs("dilate"));
}

/// @test Ostream output \c operator<< for all \ref TurbulenceType values.
TEST(FilterEnumsTest, TurbulenceTypeOstreamOutput) {
  EXPECT_THAT(TurbulenceType::FractalNoise, ToStringIs("fractalNoise"));
  EXPECT_THAT(TurbulenceType::Turbulence, ToStringIs("turbulence"));
}

/// @test Ostream output \c operator<< for all \ref ChannelSelector values.
TEST(FilterEnumsTest, ChannelSelectorOstreamOutput) {
  EXPECT_THAT(ChannelSelector::R, ToStringIs("R"));
  EXPECT_THAT(ChannelSelector::G, ToStringIs("G"));
  EXPECT_THAT(ChannelSelector::B, ToStringIs("B"));
  EXPECT_THAT(ChannelSelector::A, ToStringIs("A"));
}

/// @test Keywords parse to their value, and anything else to the initial value.
TEST(FilterEnumsTest, EnumFromKeyword) {
  const auto parse = [](std::string_view value) {
    return EnumFromKeyword(kColorMatrixTypeKeywords, value, ColorMatrixType::Saturate);
  };
  EXPECT_THAT(parse("matrix"), testing::Eq(ColorMatrixType::Matrix));
  EXPECT_THAT(parse("luminanceToAlpha"), testing::Eq(ColorMatrixType::LuminanceToAlpha));
  EXPECT_THAT(parse("Matrix"), testing::Eq(ColorMatrixType::Saturate));
  EXPECT_THAT(parse(" matrix"), testing::Eq(ColorMatrixType::Saturate));
  EXPECT_THAT(parse(""), testing::Eq(ColorMatrixType::Saturate));
}

}  // namespace donner::svg
