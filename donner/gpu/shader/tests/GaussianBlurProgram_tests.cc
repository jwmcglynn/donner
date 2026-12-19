/// @file
/// Gaussian blur frozen-artifact metadata and projection tests.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <string>
#include <string_view>
#include <utility>

#include "donner/gpu/shader/programs/GaussianBlur.h"
#include "donner/gpu/shader/tests/CompiledGaussian.h"

namespace donner::gpu::shader {
namespace {

TEST(GaussianBlurProgramTests, FreezesAllProjectionsAndDerivedMetadata) {
  const CompiledShaderView& shader = tests::GaussianBlurAllProjections();

  EXPECT_FALSE(shader.wgsl.empty());
  EXPECT_FALSE(shader.msl.empty());
  EXPECT_FALSE(shader.spirv.empty());
  EXPECT_EQ(shader.entryPoints.front().name.view(), "cs_main");
  EXPECT_EQ(shader.entryPoints.front().workgroupSize, (std::array<uint32_t, 3>{8, 8, 1}));
  ASSERT_NE(shader.resource("inputTexture"), nullptr);
  ASSERT_NE(shader.resource("outputTexture"), nullptr);
  ASSERT_NE(shader.resource("params"), nullptr);
  EXPECT_EQ(shader.resource("inputTexture")->binding, 0u);
  EXPECT_EQ(shader.resource("outputTexture")->binding, 1u);
  EXPECT_EQ(shader.resource("params")->binding, 2u);
  EXPECT_TRUE(shader.matchesMember("params", "stdDeviation", 0, 4, ShaderScalarType::F32));
  EXPECT_TRUE(shader.matchesMember("params", "clipMin", 24, 8, ShaderScalarType::I32, 2));
  EXPECT_TRUE(shader.matchesMember("params", "pad", 44, 4, ShaderScalarType::U32));
  EXPECT_NE(shader.wgsl.find("fn sampleEdge"), std::string_view::npos);
  for (const auto& [name, value] : std::array<std::pair<std::string_view, uint32_t>, 2>{{
           {"kEdgeTransparent", programs::kGaussianBlurEdgeTransparent},
           {"kEdgeDuplicate", programs::kGaussianBlurEdgeDuplicate},
       }}) {
    EXPECT_THAT(std::string(shader.wgsl),
                testing::HasSubstr("const " + std::string(name) +
                                   ": u32 = " + std::to_string(value) + "u;"))
        << "the WGSL constant must mirror the host constant";
  }
  EXPECT_NE(shader.msl.find("donner_msl_texture_load"), std::string_view::npos);
  EXPECT_EQ(shader.spirv.front(), 0x07230203u);
}

TEST(GaussianBlurProgramTests, FreezesRunningSumLineProjection) {
  const CompiledShaderView& shader = programs::GaussianBlurLineShader();
  const CompiledShaderView& allProjections = tests::GaussianBlurLineAllProjections();
  ASSERT_THAT(shader.entryPoints, testing::SizeIs(1u));
  EXPECT_THAT(shader.entryPoints.front().name.view(), testing::Eq("cs_main"));
  EXPECT_THAT(shader.entryPoints.front().workgroupSize,
              testing::Eq((std::array<uint32_t, 3>{1, 1, 1})));
  const std::string wgsl(shader.wgsl);
  EXPECT_THAT(wgsl, testing::HasSubstr("const kLineScale: f32 = 16320f;"));
  EXPECT_THAT(wgsl, testing::HasSubstr("cascadeSum = advanceSum(cascadeSum, leftSecondSum, "
                                       "rightSecondSum);"));
  EXPECT_THAT(wgsl, testing::HasSubstr("let low = (((value.low + radix) + (entering & mask)) - "
                                       "(leaving & mask));"));
  EXPECT_THAT(wgsl, testing::HasSubstr("(low >> bits)"));
  EXPECT_THAT(wgsl, testing::HasSubstr("return WideSum((low & mask), high);"));
  EXPECT_THAT(wgsl, testing::HasSubstr("leftSecondSum = ((leftSecondSum - leftLeavingFirstSum) + "
                                       "leftEnteringFirstSum);"));
  EXPECT_THAT(wgsl, testing::HasSubstr("sum = ((sum - fixedSample"));
  EXPECT_THAT(wgsl, testing::Not(testing::HasSubstr("array<vec4<f32>")));
  EXPECT_THAT(wgsl, testing::Not(testing::HasSubstr("array<vec4<u32>")));
  for (const auto& [name, value] : std::array<std::pair<std::string_view, uint32_t>, 2>{{
           {"kKernelBox", programs::kGaussianBlurKernelBox},
           {"kKernelBoxCascade", programs::kGaussianBlurKernelBoxCascade},
       }}) {
    EXPECT_THAT(std::string(shader.wgsl),
                testing::HasSubstr("const " + std::string(name) +
                                   ": u32 = " + std::to_string(value) + "u;"));
  }
  EXPECT_THAT(std::string(shader.wgsl),
              testing::HasSubstr("const kMaximumBoxWindow: u32 = " +
                                 std::to_string(programs::kGaussianBlurMaximumBoxWindow) + "u;"));
  EXPECT_THAT(programs::kGaussianBlurRunningSumMinimumWindow, testing::Eq(15u));
  EXPECT_THAT(shader.msl.empty(), testing::IsTrue());
  EXPECT_THAT(shader.spirv.empty(), testing::IsTrue());
  EXPECT_THAT(allProjections.wgsl, testing::Eq(shader.wgsl));
  EXPECT_THAT(allProjections.msl.empty(), testing::IsFalse());
  ASSERT_THAT(allProjections.spirv, testing::Not(testing::IsEmpty()));
  EXPECT_THAT(allProjections.spirv.front(), testing::Eq(0x07230203u));
}

}  // namespace
}  // namespace donner::gpu::shader
