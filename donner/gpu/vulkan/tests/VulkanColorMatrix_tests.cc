/// @file
/// The Vulkan compute test: runs the color-matrix kernel emitted from the shader IR
/// through donner::gpu::vulkan::VulkanDevice and compares the destination texels byte-for-byte
/// against the same result computed on the host.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/tests/StallGuard.h"
#include "donner/gpu/CommandEncoder.h"
#include "donner/gpu/shader/ModuleInterface.h"
#include "donner/gpu/shader/SpirvEmitter.h"
#include "donner/gpu/shader/programs/ColorMatrix.h"
#include "donner/gpu/shader/programs/ColorSpaceConvert.h"
#include "donner/gpu/shader/programs/ComponentTransfer.h"
#include "donner/gpu/shader/programs/Composite.h"
#include "donner/gpu/shader/programs/DiffuseLighting.h"
#include "donner/gpu/shader/programs/DisplacementMap.h"
#include "donner/gpu/shader/programs/DropShadow.h"
#include "donner/gpu/shader/programs/FilterColorMatrix.h"
#include "donner/gpu/shader/programs/FilterImage.h"
#include "donner/gpu/shader/programs/Flood.h"
#include "donner/gpu/shader/programs/GaussianBlur.h"
#include "donner/gpu/shader/programs/Merge.h"
#include "donner/gpu/shader/programs/Morphology.h"
#include "donner/gpu/shader/programs/SnapshotUnpremultiply.h"
#include "donner/gpu/shader/programs/SpecularLighting.h"
#include "donner/gpu/shader/programs/SubregionClip.h"
#include "donner/gpu/shader/programs/Tile.h"
#include "donner/gpu/shader/programs/Turbulence.h"
#include "donner/gpu/shader/tests/CompiledColorSpaceConvert.h"
#include "donner/gpu/shader/tests/CompiledComponentTransfer.h"
#include "donner/gpu/shader/tests/CompiledComposite.h"
#include "donner/gpu/shader/tests/CompiledConvolve.h"
#include "donner/gpu/shader/tests/CompiledDiffuseLighting.h"
#include "donner/gpu/shader/tests/CompiledDisplacementMap.h"
#include "donner/gpu/shader/tests/CompiledDropShadow.h"
#include "donner/gpu/shader/tests/CompiledFilterBlend.h"
#include "donner/gpu/shader/tests/CompiledFilterColorMatrix.h"
#include "donner/gpu/shader/tests/CompiledFilterImage.h"
#include "donner/gpu/shader/tests/CompiledFilterResolve.h"
#include "donner/gpu/shader/tests/CompiledFlood.h"
#include "donner/gpu/shader/tests/CompiledGaussian.h"
#include "donner/gpu/shader/tests/CompiledImageBlit.h"
#include "donner/gpu/shader/tests/CompiledMerge.h"
#include "donner/gpu/shader/tests/CompiledMorphology.h"
#include "donner/gpu/shader/tests/CompiledOffset.h"
#include "donner/gpu/shader/tests/CompiledSlugFill.h"
#include "donner/gpu/shader/tests/CompiledSlugGradient.h"
#include "donner/gpu/shader/tests/CompiledSnapshotUnpremultiply.h"
#include "donner/gpu/shader/tests/CompiledSpecularLighting.h"
#include "donner/gpu/shader/tests/CompiledSubregionClip.h"
#include "donner/gpu/shader/tests/CompiledTile.h"
#include "donner/gpu/shader/tests/CompiledTurbulence.h"
#include "donner/gpu/shader/tests/FloatStorageModule.h"
#include "donner/gpu/tests/BlurScene.h"
#include "donner/gpu/tests/ColorMatrixScene.h"
#include "donner/gpu/tests/ColorSpaceConvertScene.h"
#include "donner/gpu/tests/ComponentTransferScene.h"
#include "donner/gpu/tests/CompositeScene.h"
#include "donner/gpu/tests/ConvolveMatrixScene.h"
#include "donner/gpu/tests/DisplacementMapScene.h"
#include "donner/gpu/tests/DropShadowScene.h"
#include "donner/gpu/tests/FilterBlendScene.h"
#include "donner/gpu/tests/FilterColorMatrixScene.h"
#include "donner/gpu/tests/FilterImageScene.h"
#include "donner/gpu/tests/FilterResolveScene.h"
#include "donner/gpu/tests/FlatInterfaceScene.h"
#include "donner/gpu/tests/FloatTextureScene.h"
#include "donner/gpu/tests/FloodScene.h"
#include "donner/gpu/tests/ImageBlitScene.h"
#include "donner/gpu/tests/LightingScene.h"
#include "donner/gpu/tests/MergeScene.h"
#include "donner/gpu/tests/MorphologyScene.h"
#include "donner/gpu/tests/OffsetScene.h"
#include "donner/gpu/tests/SlugFillScene.h"
#include "donner/gpu/tests/SlugGradientScene.h"
#include "donner/gpu/tests/SlugMaskScene.h"
#include "donner/gpu/tests/SnapshotUnpremultiplyScene.h"
#include "donner/gpu/tests/SubregionClipScene.h"
#include "donner/gpu/tests/TileScene.h"
#include "donner/gpu/tests/TurbulenceScene.h"
#include "donner/gpu/vulkan/VulkanDevice.h"
#include "donner/gpu/vulkan/VulkanResourceState.h"

namespace donner::gpu::vulkan::tests {
namespace {

using gpu::tests::ColorMatrixBias;
using gpu::tests::ColorMatrixExpectedTexel;
using gpu::tests::ColorMatrixInputTexels;
using gpu::tests::ColorMatrixParams;
using gpu::tests::ColorMatrixUniforms;
using gpu::tests::ColorMatrixWorkgroupCount;
using gpu::tests::kColorMatrixBytesPerRow;
using gpu::tests::kColorMatrixHeight;
using gpu::tests::kColorMatrixWidth;
using shader::programs::ColorMatrixBinding;
using shader::programs::kColorMatrixWorkgroupSize;

/// Binding index of \p binding as the runtime takes it.
uint32_t BindingIndex(ColorMatrixBinding binding) {
  return static_cast<uint32_t>(binding);
}

/// Bytes of \p value as a span, for queue writes of a host struct.
template <typename T>
std::span<const uint8_t> AsBytes(const T& value) {
  return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&value), sizeof(T));
}

/// Shorthand for the backend's tracked-layout enum.
using TrackedLayout = VulkanDevice::TrackedTextureLayout;

/// The program's four-entry bind group layout: sampled input, write-only rgba8unorm storage
/// output, uniform matrix rows, and a read-only storage bias buffer.
std::vector<BindGroupLayoutEntry> ColorMatrixLayoutEntries() {
  return {
      {BindingIndex(ColorMatrixBinding::InputTexture), ShaderStage::Compute,
       BindingType::SampledTexture2dFloat},
      {BindingIndex(ColorMatrixBinding::OutputTexture), ShaderStage::Compute,
       BindingType::WriteOnlyStorageTexture2d, TextureFormat::RGBA8Unorm},
      {BindingIndex(ColorMatrixBinding::Params), ShaderStage::Compute, BindingType::UniformBuffer},
      {BindingIndex(ColorMatrixBinding::Bias), ShaderStage::Compute,
       BindingType::ReadOnlyStorageBuffer}};
}

/// Entries binding one set of resources to \ref ColorMatrixLayoutEntries.
/// @param inputView Sampled source view. @param outputView Storage destination view.
/// @param paramsBuffer Uniform matrix rows. @param biasBuffer Storage bias vectors.
/// @param biasBytes Byte size of \p biasBuffer.
std::vector<BindGroupEntry> ColorMatrixBindGroupEntries(const TextureView& inputView,
                                                        const TextureView& outputView,
                                                        const Buffer& paramsBuffer,
                                                        const Buffer& biasBuffer,
                                                        uint64_t biasBytes) {
  return {
      BindGroupEntry{BindingIndex(ColorMatrixBinding::InputTexture), TextureViewBinding{inputView}},
      BindGroupEntry{BindingIndex(ColorMatrixBinding::OutputTexture),
                     TextureViewBinding{outputView}},
      BindGroupEntry{BindingIndex(ColorMatrixBinding::Params),
                     BufferBinding{paramsBuffer, 0, sizeof(ColorMatrixParams)}},
      BindGroupEntry{BindingIndex(ColorMatrixBinding::Bias),
                     BufferBinding{biasBuffer, 0, biasBytes}}};
}

class VulkanColorMatrixTest : public testing::Test {
protected:
  void SetUp() override {
    device_ = VulkanDevice::Create();
    if (!device_) {
      // CI sets DONNER_REQUIRE_VULKAN=1 (see BUILD.bazel) so a missing driver is a red test
      // instead of a silent skip; local runs without a Vulkan runtime still skip.
      const char* requireVulkan = std::getenv("DONNER_REQUIRE_VULKAN");
      if (requireVulkan != nullptr && std::string_view(requireVulkan) == "1") {
        FAIL() << "DONNER_REQUIRE_VULKAN=1 is set but no Vulkan 1.1 device is available; the "
                  "native Vulkan gate must not be skipped on this runner";
      }
      GTEST_SKIP() << "No Vulkan 1.1 device available";
    }
  }

  void TearDown() override {
    if (device_) {
      EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
    }
  }

  /// Unwraps an RHI result, failing the test on error.
  template <typename T>
  T unwrap(Result<T>&& result, const char* what) {
    if (result.hasError()) {
      ADD_FAILURE() << what << " failed: " << result.error();
    }
    return std::move(result).result();
  }

  std::unique_ptr<VulkanDevice> device_;
};

TEST_F(VulkanColorMatrixTest, FloatTextureDispatchPreservesSubBytePrecision) {
  const auto module = shader::BuildFloatStorageModule();
  ASSERT_FALSE(module.hasError()) << module.error();
  const auto emitted = shader::EmitSpirv(module.result());
  ASSERT_FALSE(emitted.hasError()) << emitted.error();
  const auto bindings = shader::BufferBindingsOf(module.result());
  ASSERT_FALSE(bindings.hasError()) << bindings.error();
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      ShaderModuleDescriptor{"float",
                             {},
                             ShaderSourceKind::Spirv,
                             emitted.result(),
                             shader::ComputeEntryPointsOf(module.result()),
                             bindings.result()},
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

class VulkanFilterImageTest : public VulkanColorMatrixTest,
                              public testing::WithParamInterface<uint32_t> {};

TEST_P(VulkanFilterImageTest, NativeArtifactMatchesIndependentReference) {
  const shader::CompiledShaderView& shader = shader::programs::FilterImageNativeShader();
  ASSERT_THAT(shader.spirv, testing::Not(testing::IsEmpty()));
  for (size_t sceneIndex = 0; sceneIndex < 3; ++sceneIndex) {
    SCOPED_TRACE(testing::Message() << "sceneIndex=" << sceneIndex);
    gpu::tests::CheckFilterImageStorage(
        *device_, shader, [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
        GetParam(), sceneIndex);
  }
}

INSTANTIATE_TEST_SUITE_P(CubicNearestPixelatedAndBilinear, VulkanFilterImageTest,
                         testing::Values(0u, 1u, 2u, 3u));

TEST_F(VulkanColorMatrixTest, VectorCeilAndExpRunThroughNativeCompiler) {
  const auto module = shader::BuildVectorCeilExpModule();
  ASSERT_FALSE(module.hasError()) << module.error();
  const auto emitted = shader::EmitSpirv(module.result());
  ASSERT_FALSE(emitted.hasError()) << emitted.error();
  const auto bindings = shader::BufferBindingsOf(module.result());
  ASSERT_FALSE(bindings.hasError()) << bindings.error();
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      ShaderModuleDescriptor{"float",
                             {},
                             ShaderSourceKind::Spirv,
                             emitted.result(),
                             shader::ComputeEntryPointsOf(module.result()),
                             bindings.result()},
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      {-0.5f, 0.5f, 0.0f, 1.0f}, {0.0f, 1.0f, 16.0f, 43.0f});
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, TileWrapsAndPreservesFloatStorage) {
  gpu::tests::CheckTileStorage(
      *device_, shader::programs::TileNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, DropShadowUsesSharedInputsAndResamplesHalfOffsets) {
  gpu::tests::CheckDropShadowStorage(
      *device_, shader::programs::DropShadowNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, DisplacementUsesNativeArtifactAndIndependentPixelOracle) {
  gpu::tests::CheckDisplacementMapStorage(
      *device_, shader::programs::DisplacementMapNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, GaussianAndBoxBlurPreservePixelsAndFoldedClip) {
  const shader::CompiledShaderView& gaussian = shader::programs::GaussianBlurNativeShader();
  const ShaderModuleDescriptor descriptor =
      shader::MakeShaderDescriptor(gaussian, ShaderSourceKind::Spirv, "GaussianBlur");
  for (uint32_t axis : {0u, 1u}) {
    for (uint32_t kind : {0u, 1u, 2u}) {
      for (uint32_t edgeMode : {0u, 1u, 2u}) {
        SCOPED_TRACE(testing::Message()
                     << "axis=" << axis << " kind=" << kind << " edge=" << edgeMode);
        gpu::tests::CheckBlurStorage(
            *device_, descriptor,
            [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
            kind == 0 ? 0.5f : 0.0f, kind == 1 ? 1u : 0u, axis, edgeMode, &gaussian);
      }
    }
    SCOPED_TRACE(testing::Message() << "axis=" << axis << " cascade");
    gpu::tests::CheckBlurStorage(
        *device_, descriptor,
        [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, 2.0f,
        shader::programs::kGaussianBlurKernelBoxCascade, axis,
        shader::programs::kGaussianBlurEdgeTransparent, &gaussian);
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, GaussianBlurUsesReflectedBindingAndWorkgroupMetadata) {
  const shader::CompiledShaderView& gaussian = shader::tests::GaussianBlurMutatedAllProjections();
  ASSERT_NE(gaussian.resource("params"), nullptr);
  EXPECT_EQ(gaussian.resource("params")->binding, 7u);
  ASSERT_THAT(gaussian.entryPoints, testing::SizeIs(1));
  EXPECT_EQ(gaussian.entryPoints.front().stage, ShaderStage::Compute);
  EXPECT_EQ(gaussian.entryPoints.front().workgroupSize, (std::array<uint32_t, 3>{4, 2, 1}));

  gpu::tests::CheckBlurStorage(
      *device_,
      shader::MakeShaderDescriptor(gaussian, ShaderSourceKind::Spirv, "GaussianBlurMutated"),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, 0.5f, 0u, 0u, 1u,
      &gaussian);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, MorphologyPreservesErosionDilationAndFloatStorage) {
  for (bool erode : {false, true}) {
    gpu::tests::CheckMorphologyStorage(
        *device_, shader::programs::MorphologyNativeShader(),
        [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, erode);
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, ComponentTransferCoversFunctionsAndPackedTableBoundaries) {
  gpu::tests::CheckComponentTransferStorage(
      *device_, shader::programs::ComponentTransferNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, TileUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckTileStorage(*device_, shader::tests::TileMutatedAllProjections(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, DropShadowUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckDropShadowStorage(
      *device_, shader::tests::DropShadowMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, DisplacementMapUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckDisplacementMapStorage(
      *device_, shader::tests::DisplacementMapMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, MorphologyUsesReflectedBindingsAndWorkgroup) {
  for (bool erode : {false, true}) {
    gpu::tests::CheckMorphologyStorage(
        *device_, shader::tests::MorphologyMutatedAllProjections(),
        [this](const Buffer& b) { return device_->readBackBuffer(b); }, erode);
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, ComponentTransferUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckComponentTransferStorage(
      *device_, shader::tests::ComponentTransferMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterImageUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckFilterImageStorage(
      *device_, shader::tests::FilterImageMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, 1u, 0);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, DiffuseLightingUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckLightingStorage(
      *device_, shader::tests::DiffuseLightingMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, false, 2);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FloodFillsEveryTexelOfAnUnalignedExtent) {
  gpu::tests::CheckFlood(*device_, shader::programs::FloodNativeShader(),
                         [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FloodUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckFlood(*device_, shader::tests::FloodMutatedAllProjections(),
                         [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, MergeSourceOverPreservesPremultipliedCoverage) {
  gpu::tests::CheckMerge(*device_, shader::programs::MergeNativeShader(),
                         [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, MergeUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckMerge(*device_, shader::tests::MergeMutatedAllProjections(),
                         [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeOver) {
  gpu::tests::CheckComposite(
      *device_, shader::programs::CompositeNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::Over);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeIn) {
  gpu::tests::CheckComposite(
      *device_, shader::programs::CompositeNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::In);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeOut) {
  gpu::tests::CheckComposite(
      *device_, shader::programs::CompositeNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::Out);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeAtop) {
  gpu::tests::CheckComposite(
      *device_, shader::programs::CompositeNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::Atop);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeXor) {
  gpu::tests::CheckComposite(
      *device_, shader::programs::CompositeNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::Xor);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeLighter) {
  gpu::tests::CheckComposite(
      *device_, shader::programs::CompositeNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::Lighter);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeArithmetic) {
  gpu::tests::CheckComposite(
      *device_, shader::programs::CompositeNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::Arithmetic);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeUnknownOperator) {
  gpu::tests::CheckComposite(
      *device_, shader::programs::CompositeNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::UnknownOperator);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, CompositeUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckComposite(
      *device_, shader::tests::CompositeMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::composite_scene::Case::Arithmetic);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterColorMatrixIdentity) {
  gpu::tests::CheckFilterColorMatrix(
      *device_, shader::programs::FilterColorMatrixNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::filter_color_matrix_scene::Case::Identity);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterColorMatrixSaturate) {
  gpu::tests::CheckFilterColorMatrix(
      *device_, shader::programs::FilterColorMatrixNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::filter_color_matrix_scene::Case::Saturate);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterColorMatrixHueRotate) {
  gpu::tests::CheckFilterColorMatrix(
      *device_, shader::programs::FilterColorMatrixNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::filter_color_matrix_scene::Case::HueRotate);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterColorMatrixLuminanceToAlpha) {
  gpu::tests::CheckFilterColorMatrix(
      *device_, shader::programs::FilterColorMatrixNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::filter_color_matrix_scene::Case::LuminanceToAlpha);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterColorMatrixOffsetOnly) {
  gpu::tests::CheckFilterColorMatrix(
      *device_, shader::programs::FilterColorMatrixNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::filter_color_matrix_scene::Case::OffsetOnly);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterColorMatrixZeroAlphaOffset) {
  gpu::tests::CheckFilterColorMatrix(
      *device_, shader::programs::FilterColorMatrixNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::filter_color_matrix_scene::Case::ZeroAlphaOffset);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterColorMatrixClamped) {
  gpu::tests::CheckFilterColorMatrix(
      *device_, shader::programs::FilterColorMatrixNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::filter_color_matrix_scene::Case::Clamped);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterColorMatrixUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckFilterColorMatrix(
      *device_, shader::tests::FilterColorMatrixMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::filter_color_matrix_scene::Case::Saturate);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, SubregionClipIdentity) {
  gpu::tests::CheckSubregionClip(
      *device_, shader::programs::SubregionClipNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::subregion_clip_scene::Case::Identity);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, SubregionClipScaled) {
  gpu::tests::CheckSubregionClip(
      *device_, shader::programs::SubregionClipNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::subregion_clip_scene::Case::Scaled);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, SubregionClipRotated) {
  gpu::tests::CheckSubregionClip(
      *device_, shader::programs::SubregionClipNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::subregion_clip_scene::Case::Rotated);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, SubregionClipEmpty) {
  gpu::tests::CheckSubregionClip(
      *device_, shader::programs::SubregionClipNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::subregion_clip_scene::Case::Empty);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, SubregionClipUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckSubregionClip(
      *device_, shader::tests::SubregionClipMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::subregion_clip_scene::Case::Scaled);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, SnapshotUnpremultiplyRoundsHalfUpLikeTheHostPath) {
  gpu::tests::CheckSnapshotUnpremultiply(
      *device_, shader::programs::SnapshotUnpremultiplyNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, SnapshotUnpremultiplyUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckSnapshotUnpremultiply(
      *device_, shader::tests::SnapshotUnpremultiplyMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, WgslShiftsKeepWgslSemantics) {
  // WGSL shifts an i32 right arithmetically, a u32 right logically, and by a runtime amount of 35
  // modulo 32; a lowering that differs on any of these changes a lane.
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::ShiftOperatorsAllProjections(),
                                   device_->shaderSourceKind(), "shift operators"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, {-12.0f, 3.0f, 35.0f, 5.0f},
      {-4.0f, 268435456.0f, -48.0f, 119.0f});
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, ColorSpaceConvertSrgbToLinear) {
  gpu::tests::CheckColorSpaceConvert(
      *device_, shader::programs::ColorSpaceConvertNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, true);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, ColorSpaceConvertLinearToSrgb) {
  gpu::tests::CheckColorSpaceConvert(
      *device_, shader::programs::ColorSpaceConvertNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, false);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, ColorSpaceConvertUsesReflectedBindingsAndWorkgroup) {
  gpu::tests::CheckColorSpaceConvert(
      *device_, shader::tests::ColorSpaceConvertMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, true);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, ImageBlitNearest) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Nearest});
}
// The anchored bilinear mapping samples the same pixels as a bilinear reference under a sub-pixel
// translation, a rotation and a non-uniform scale.
TEST_F(VulkanColorMatrixTest, ImageBlitAnchoredMatchesBilinearReference) {
  using gpu::tests::image_blit_scene::Case;
  for (const Case kind : {Case::AnchoredTranslate, Case::AnchoredRotate, Case::AnchoredScale}) {
    SCOPED_TRACE(static_cast<int>(kind));
    gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {kind});
  }
}
TEST_F(VulkanColorMatrixTest, ImageBlitLinear) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Linear});
}
TEST_F(VulkanColorMatrixTest, ImageBlitPixelated) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Pixelated});
}
TEST_F(VulkanColorMatrixTest, ImageBlitCubic) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Cubic});
}
TEST_F(VulkanColorMatrixTest, ImageBlitCubicTranslucent) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::CubicTranslucent});
}
TEST_F(VulkanColorMatrixTest, ImageBlitNearestCropped) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::NearestCropped});
}
TEST_F(VulkanColorMatrixTest, ImageBlitCropped) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Cropped});
}
TEST_F(VulkanColorMatrixTest, ImageBlitStraight) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Straight});
}
TEST_F(VulkanColorMatrixTest, ImageBlitPremultiplied) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Premultiplied});
}
TEST_F(VulkanColorMatrixTest, ImageBlitLuminanceMask) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::LuminanceMask});
}
TEST_F(VulkanColorMatrixTest, ImageBlitAlphaMask) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::AlphaMask});
}
TEST_F(VulkanColorMatrixTest, ImageBlitMaskBounds) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::MaskBounds});
}
TEST_F(VulkanColorMatrixTest, ImageBlitPathClip) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::PathClip});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend0) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 0u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend1) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 1u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend2) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 2u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend3) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 3u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend4) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 4u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend5) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 5u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend6) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 6u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend7) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 7u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend8) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 8u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend9) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 9u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend10) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 10u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend11) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 11u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend12) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 12u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend13) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 13u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend14) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 14u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitBlend15) {
  gpu::tests::CheckImageBlit(*device_, shader::programs::ImageBlitNativeShader(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Blend, 15u});
}
TEST_F(VulkanColorMatrixTest, ImageBlitMutated) {
  gpu::tests::CheckImageBlit(*device_, shader::tests::ImageBlitMutatedAllProjections(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Linear});
}
TEST_F(VulkanColorMatrixTest, ImageBlitExplicitLevel) {
  gpu::tests::CheckImageBlit(*device_, shader::tests::ImageBlitExplicitLevelAllProjections(),
                             [this](const Buffer& b) { return device_->readBackBuffer(b); },
                             {gpu::tests::image_blit_scene::Case::Linear});
}
TEST_F(VulkanColorMatrixTest, WgslArraySwitch) {
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::ArraySwitchAllProjections(),
                                   device_->shaderSourceKind(), "ArraySwitch"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, {0, 1, 2, -1},
      {17, 9, 11, 15});
}
TEST_F(VulkanColorMatrixTest, WgslLoopSwitch) {
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::LoopSwitchAllProjections(),
                                   device_->shaderSourceKind(), "LoopSwitch"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, {0.125f, 0.25f, 0.5f, 0.75f},
      {23.125f, 23.25f, 23.5f, 23.75f});
}
TEST_F(VulkanColorMatrixTest, WgslStructConstruction) {
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::StructConstructionAllProjections(),
                                   device_->shaderSourceKind(), "structure construction"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, {0.125f, 0.25f, 0.5f, 0.75f},
      {0.125f, 0.25f, 0.5f, 0.75f});
}

TEST_F(VulkanColorMatrixTest, WgslPointerStruct) {
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::PointerStructAllProjections(),
                                   device_->shaderSourceKind(), "PointerStruct"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, {0.125f, 0.25f, 0.5f, 0.75f},
      {2.125f, 3.25f, 5.5f, 7.75f});
}

TEST_F(VulkanColorMatrixTest, WgslLoopWhile) {
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::LoopWhileAllProjections(),
                                   device_->shaderSourceKind(), "LoopWhile"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, {0.125f, 0.25f, 0.5f, 0.75f},
      {0.875f, 1.5f, 2.75f, 4.0f});
}

TEST_F(VulkanColorMatrixTest, WgslVectorMix) {
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::VectorMixAllProjections(),
                                   device_->shaderSourceKind(), "VectorMix"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, {0.125f, 0.25f, 0.5f, 0.75f},
      {2.3125f, 2.5f, 2.5f, 2.25f});
}

TEST_F(VulkanColorMatrixTest, TurbulencePreservesSeedsOctavesTransformsAndStitching) {
  gpu::tests::CheckTurbulenceStorage(
      *device_, shader::programs::TurbulenceNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, TurbulenceUsesReflectedBindingsAndWorkgroups) {
  gpu::tests::CheckTurbulenceStorage(
      *device_, shader::tests::TurbulenceMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); });
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, WgslEightArgumentCallsPreserveOperandOrder) {
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::EightArgumentCallAllProjections(),
                                   device_->shaderSourceKind(), "eight arguments"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, {0.125f, 0.25f, 0.5f, 0.75f},
      {114.125f, 114.125f, 114.125f, 114.125f});
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, WgslLightingMathPreservesVectorLanes) {
  // Quantization isolates lane/opcode correctness from backend transcendental approximation.
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::LightingMathAllProjections(),
                                   device_->shaderSourceKind(), "lighting vector math"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      {0.125f, 0.25f, 0.625f, 0.875f}, {1.6875f, 1.75f, 2.8125f, 4.9375f});
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, SpecularLightingUsesReflectedBindingAndWorkgroup) {
  gpu::tests::CheckLightingStorage(
      *device_, shader::tests::SpecularLightingMutatedAllProjections(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, true, 2);
}

TEST_F(VulkanColorMatrixTest, SpecularLightingDefinesZeroToZeroAsOne) {
  const auto& shader = shader::programs::SpecularLightingNativeShader();
  auto params = gpu::tests::lighting_detail::MakeParams(true, 1);
  params.surfaceScale = 0;
  params.lightX = 2;
  params.lightY = 2;
  params.lightZ = -2;
  params.specularExponent = 0;
  gpu::tests::CheckLightingStorage(
      *device_, shader, [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      true, 1, &params);
}

TEST_F(VulkanColorMatrixTest, LightingArtifactsPreserveAllLightSourcesAndFloatStorage) {
  for (bool specular : {false, true}) {
    const shader::CompiledShaderView& shader =
        specular ? shader::programs::SpecularLightingNativeShader()
                 : shader::programs::DiffuseLightingNativeShader();
    for (uint32_t lightType : {0u, 1u, 2u}) {
      SCOPED_TRACE(testing::Message() << "specular=" << specular << " light=" << lightType);
      gpu::tests::CheckLightingStorage(
          *device_, shader,
          [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, specular,
          lightType);
    }
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, FilterResolveClipsTransfersAndQuantizes) {
  for (bool convert : {false, true}) {
    gpu::tests::CheckFilterResolveStorage(
        *device_, shader::programs::FilterResolveNativeShader(),
        [this](const Buffer& b) { return device_->readBackBuffer(b); }, convert);
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, FilterResolveUsesReflectedTableBindingAndWorkgroups) {
  gpu::tests::CheckFilterResolveStorage(
      *device_, shader::tests::FilterResolveMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, true);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, OffsetResamplesFractionalShiftsAndTransparentEdges) {
  const auto& shader = shader::programs::OffsetNativeShader();
  const std::array<std::array<double, 2>, 12> shifts{
      {{0, 0},
       {2, -3},
       {0.6, -2.3},
       {-1.7, 0.35},
       {0.5f, -0.5f},
       {-0.5f, 0.5f},
       {2.5f, -2.5f},
       {3.5f, -3.5f},
       {4096, 0},
       {0, -4096},
       {std::nextafter(0.5f, 0.0f), std::nextafter(-0.5f, 0.0f)},
       {std::nextafter(0.5f, 1.0f), std::nextafter(-0.5f, -1.0f)}}};
  for (const auto& shift : shifts) {
    gpu::tests::CheckOffsetStorage(
        *device_, shader, [this](const Buffer& b) { return device_->readBackBuffer(b); }, shift[0],
        shift[1]);
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, OffsetUsesChangedBindingAndWorkgroupShape) {
  gpu::tests::CheckOffsetStorage(
      *device_, shader::tests::OffsetMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, 0.5f, -0.5f);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}
TEST_F(VulkanColorMatrixTest, WgslFloorAndSignPreserveVectorLanes) {
  const std::array<float, 4> values{-1.5f, -0.0f, 0.25f, 1.5f};
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::FloorAllProjections(),
                                   device_->shaderSourceKind(), "floor"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, values,
      {-2.0f, 0.0f, 0.0f, 1.0f});
  gpu::tests::CheckFloatTextureStorage(
      *device_,
      shader::MakeShaderDescriptor(shader::tests::SignAllProjections(), device_->shaderSourceKind(),
                                   "sign"),
      [this](const Buffer& b) { return device_->readBackBuffer(b); }, values,
      {-1.0f, 0.0f, 1.0f, 1.0f});
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, ConvolveMatrixPreservesSvgSamplingAndAlphaSemantics) {
  const shader::CompiledShaderView& convolve = shader::programs::ConvolveMatrixNativeShader();
  const ShaderModuleDescriptor descriptor =
      shader::MakeShaderDescriptor(convolve, ShaderSourceKind::Spirv, "ConvolveMatrix");
  for (uint32_t edgeMode : {0u, 1u, 2u}) {
    for (bool preserveAlpha : {false, true}) {
      SCOPED_TRACE(testing::Message()
                   << "edgeMode=" << edgeMode << " preserveAlpha=" << preserveAlpha);
      gpu::tests::CheckConvolveMatrixStorage(
          *device_, descriptor,
          [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, edgeMode,
          preserveAlpha, gpu::tests::convolve_matrix_scene::ArrayIndexMode::Authored, &convolve);
    }
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, ConvolveMatrixBiasMatchesLiteralSvgResults) {
  const shader::CompiledShaderView& convolve = shader::programs::ConvolveMatrixNativeShader();
  const ShaderModuleDescriptor descriptor =
      shader::MakeShaderDescriptor(convolve, ShaderSourceKind::Spirv, "ConvolveMatrix");
  for (const auto& testCase : gpu::tests::convolve_matrix_scene::kBiasCases) {
    SCOPED_TRACE(testCase.name);
    gpu::tests::CheckConvolveMatrixStorage(
        *device_, descriptor,
        [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, 0u,
        testCase.preserveAlpha, gpu::tests::convolve_matrix_scene::ArrayIndexMode::Authored,
        &convolve, &testCase);
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, ConvolveMatrixUsesReflectedBindingAndWorkgroupMetadata) {
  const shader::CompiledShaderView& convolve = shader::tests::ConvolveMatrixMutatedAllProjections();
  ASSERT_NE(convolve.resource("params"), nullptr);
  EXPECT_EQ(convolve.resource("params")->binding, 7u);
  ASSERT_THAT(convolve.entryPoints, testing::SizeIs(1));
  EXPECT_EQ(convolve.entryPoints.front().stage, ShaderStage::Compute);
  EXPECT_EQ(convolve.entryPoints.front().workgroupSize, (std::array<uint32_t, 3>{4, 2, 1}));
  gpu::tests::CheckConvolveMatrixStorage(
      *device_,
      shader::MakeShaderDescriptor(convolve, ShaderSourceKind::Spirv, "ConvolveMatrixMutated"),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, 1u, true,
      gpu::tests::convolve_matrix_scene::ArrayIndexMode::Authored, &convolve);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, ConvolveMatrixClampsHighAndLowStorageIndices) {
  for (const auto [convolve, mode] :
       {std::pair{&shader::tests::ConvolveMatrixHighIndexAllProjections(),
                  gpu::tests::convolve_matrix_scene::ArrayIndexMode::High},
        std::pair{&shader::tests::ConvolveMatrixLowIndexAllProjections(),
                  gpu::tests::convolve_matrix_scene::ArrayIndexMode::Low}}) {
    gpu::tests::CheckConvolveMatrixStorage(
        *device_,
        shader::MakeShaderDescriptor(*convolve, ShaderSourceKind::Spirv, "ConvolveMatrixIndex"),
        [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); }, 1u, true, mode,
        convolve);
  }
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

/// A compute pass must transition every texture it binds into the layout that pass's descriptors
/// declare, exactly as a render pass does. The destination texture here is created and then
/// touched by nothing else before the dispatch, so its layout is whatever the compute pass
/// itself established: if the pass records no transition it stays UNDEFINED while the descriptor
/// declares GENERAL, which is invalid use.
///
/// The assertion reads the backend's tracked layout rather than pixels because a permissive
/// driver executes the invalid case anyway and produces the right texels, and because the
/// Khronos validation layer, which reports this class directly, is not present on every host
/// that runs this test. The backend enables that layer automatically wherever the loader
/// enumerates it.
TEST_F(VulkanColorMatrixTest, ComputePassTransitionsAFreshStorageTextureToGeneral) {
  shader::ShaderResult<shader::IrModule> irModule = shader::programs::BuildColorMatrixModule();
  ASSERT_FALSE(irModule.hasError()) << irModule.error();
  shader::ShaderResult<std::vector<uint32_t>> spirv = shader::EmitSpirv(irModule.result());
  ASSERT_FALSE(spirv.hasError()) << spirv.error();

  // The entry point declaration comes from the IR the SPIR-V was emitted from, so the size
  // the runtime dispatches with cannot drift from the size compiled into the kernel.
  ShaderModule shaderModule =
      unwrap(device_->createShaderModule(ShaderModuleDescriptor{
                 "colorMatrix", "", ShaderSourceKind::Spirv, std::move(spirv).result(),
                 shader::ComputeEntryPointsOf(irModule.result())}),
             "createShaderModule");
  BindGroupLayout bindGroupLayout = unwrap(device_->createBindGroupLayout(BindGroupLayoutDescriptor{
                                               "colorMatrixBGL", ColorMatrixLayoutEntries()}),
                                           "createBindGroupLayout");
  PipelineLayout pipelineLayout = unwrap(
      device_->createPipelineLayout(PipelineLayoutDescriptor{"colorMatrixPL", {bindGroupLayout}}),
      "createPipelineLayout");
  ComputePipeline pipeline =
      unwrap(device_->createComputePipeline(ComputePipelineDescriptor{
                 "colorMatrix", pipelineLayout, ComputeState{shaderModule, "cs_main"},
                 WorkgroupSize{kColorMatrixWorkgroupSize, kColorMatrixWorkgroupSize, 1}}),
             "createComputePipeline");

  const Extent2d extent{kColorMatrixWidth, kColorMatrixHeight};
  Texture input = unwrap(
      device_->createTexture(TextureDescriptor{"input", extent, TextureFormat::RGBA8Unorm,
                                               TextureUsage::Sampled | TextureUsage::CopyDst}),
      "createTexture input");
  TextureView inputView = unwrap(
      device_->createTextureView(input, TextureViewDescriptor{"inputView"}), "createTextureView");

  // Deliberately untouched by any upload, copy, or earlier pass, so the compute pass is the only
  // thing that can have established its layout.
  Texture output = unwrap(device_->createTexture(TextureDescriptor{
                              "freshOutput", extent, TextureFormat::RGBA8Unorm,
                              TextureUsage::StorageBinding | TextureUsage::CopySrc}),
                          "createTexture output");
  TextureView outputView =
      unwrap(device_->createTextureView(output, TextureViewDescriptor{"freshOutputView"}),
             "createTextureView output");

  Result<TrackedLayout> beforeLayout = device_->trackedTextureLayoutForTest(output);
  ASSERT_FALSE(beforeLayout.hasError()) << beforeLayout.error();
  ASSERT_EQ(beforeLayout.result(), TrackedLayout::Undefined)
      << "the destination must start untransitioned for this test to mean anything";

  const ColorMatrixParams uniforms = ColorMatrixUniforms();
  Buffer paramsBuffer =
      unwrap(device_->createBuffer(BufferDescriptor{"params", sizeof(ColorMatrixParams),
                                                    BufferUsage::Uniform | BufferUsage::CopyDst}),
             "createBuffer params");
  ASSERT_FALSE(device_->writeBuffer(paramsBuffer, 0, AsBytes(uniforms)).hasError());
  const std::array<float, 8> bias = ColorMatrixBias();
  Buffer biasBuffer =
      unwrap(device_->createBuffer(BufferDescriptor{"bias", sizeof(bias),
                                                    BufferUsage::Storage | BufferUsage::CopyDst}),
             "createBuffer bias");
  ASSERT_FALSE(device_->writeBuffer(biasBuffer, 0, AsBytes(bias)).hasError());

  BindGroup bindGroup = unwrap(device_->createBindGroup(BindGroupDescriptor{
                                   "colorMatrixGroup", bindGroupLayout,
                                   ColorMatrixBindGroupEntries(inputView, outputView, paramsBuffer,
                                                               biasBuffer, sizeof(bias))}),
                               "createBindGroup");

  std::unique_ptr<CommandEncoder> encoder =
      unwrap(device_->createCommandEncoder(), "createCommandEncoder");
  Result<ComputePassEncoder*> passResult =
      encoder->beginComputePass(ComputePassDescriptor{"freshOutputPass"});
  ASSERT_FALSE(passResult.hasError()) << passResult.error();
  ComputePassEncoder* pass = passResult.result();
  ASSERT_FALSE(pass->setPipeline(pipeline).hasError());
  ASSERT_FALSE(pass->setBindGroup(0, bindGroup).hasError());
  ASSERT_FALSE(pass->dispatchWorkgroups(
                       ColorMatrixWorkgroupCount(kColorMatrixWidth, kColorMatrixWorkgroupSize),
                       ColorMatrixWorkgroupCount(kColorMatrixHeight, kColorMatrixWorkgroupSize), 1)
                   .hasError());
  ASSERT_FALSE(pass->end().hasError());

  Result<CommandBuffer> commands = encoder->finish();
  ASSERT_FALSE(commands.hasError()) << commands.error();
  Result<uint64_t> serial = device_->submit(std::move(commands).result());
  ASSERT_FALSE(serial.hasError()) << serial.error();
  ASSERT_TRUE(device_->waitForSerial(serial.result(), /*timeoutSeconds=*/60.0))
      << "Command buffer did not complete cleanly: " << device_->lastErrorForTest();
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());

  Result<TrackedLayout> afterLayout = device_->trackedTextureLayoutForTest(output);
  ASSERT_FALSE(afterLayout.hasError()) << afterLayout.error();
  EXPECT_EQ(afterLayout.result(), TrackedLayout::General)
      << "the compute pass bound this texture through a storage-texture descriptor, which "
         "declares GENERAL, so the pass must have transitioned it there";
}

/// Two groups share an intermediate texture as the first dispatch's output and the second's input.
class VulkanDispatchStateTest : public VulkanColorMatrixTest {
protected:
  void SetUp() override {
    VulkanColorMatrixTest::SetUp();
    if (HasFatalFailure() || IsSkipped()) {
      return;
    }
    device_->setImageBarrierRecordingForTest(true);

    shader::ShaderResult<shader::IrModule> module = shader::programs::BuildColorMatrixModule();
    ASSERT_FALSE(module.hasError()) << module.error();
    shader::ShaderResult<std::vector<uint32_t>> spirv = shader::EmitSpirv(module.result());
    ASSERT_FALSE(spirv.hasError()) << spirv.error();
    shaderModule_ = unwrap(device_->createShaderModule(ShaderModuleDescriptor{
                               "dispatch", "", ShaderSourceKind::Spirv, std::move(spirv).result(),
                               shader::ComputeEntryPointsOf(module.result())}),
                           "createShaderModule");
    groupLayout_ = unwrap(device_->createBindGroupLayout(
                              BindGroupLayoutDescriptor{"dispatch", ColorMatrixLayoutEntries()}),
                          "createBindGroupLayout");
    pipelineLayout_ =
        unwrap(device_->createPipelineLayout(PipelineLayoutDescriptor{"dispatch", {groupLayout_}}),
               "createPipelineLayout");
    pipeline_ = unwrap(device_->createComputePipeline(ComputePipelineDescriptor{
                           "dispatch", pipelineLayout_, ComputeState{shaderModule_, "cs_main"},
                           WorkgroupSize{kColorMatrixWorkgroupSize, kColorMatrixWorkgroupSize, 1}}),
                       "createComputePipeline");

    for (size_t i = 0; i < textures_.size(); ++i) {
      textures_[i] = unwrap(device_->createTexture(TextureDescriptor{
                                "dispatch",
                                {1, 1},
                                TextureFormat::RGBA8Unorm,
                                TextureUsage::Sampled | TextureUsage::StorageBinding}),
                            "createTexture");
      views_[i] = unwrap(device_->createTextureView(textures_[i], TextureViewDescriptor{}),
                         "createTextureView");
    }
    params_ = unwrap(device_->createBuffer(BufferDescriptor{"params", sizeof(ColorMatrixParams),
                                                            BufferUsage::Uniform}),
                     "createBuffer params");
    bias_ = unwrap(
        device_->createBuffer(BufferDescriptor{"bias", sizeof(float) * 8, BufferUsage::Storage}),
        "createBuffer bias");
    for (size_t i = 0; i < groups_.size(); ++i) {
      groups_[i] = unwrap(device_->createBindGroup(BindGroupDescriptor{
                              "dispatch", groupLayout_,
                              ColorMatrixBindGroupEntries(views_[i], views_[i + 1], params_, bias_,
                                                          sizeof(float) * 8)}),
                          "createBindGroup");
    }
    encoder_ = unwrap(device_->createCommandEncoder(), "createCommandEncoder");
    pass_ = unwrap(encoder_->beginComputePass(ComputePassDescriptor{}), "beginComputePass");
    ASSERT_FALSE(pass_->setPipeline(pipeline_).hasError());
  }

  void submitPass() {
    ASSERT_FALSE(pass_->end().hasError());
    Result<CommandBuffer> commands = encoder_->finish();
    ASSERT_FALSE(commands.hasError()) << commands.error();
    Result<uint64_t> serial = device_->submit(std::move(commands).result());
    ASSERT_FALSE(serial.hasError()) << serial.error();
    ASSERT_TRUE(device_->waitForSerial(serial.result(), donner::tests::kHangGuardSeconds))
        << device_->lastErrorForTest();
    EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
  }

  ShaderModule shaderModule_;
  BindGroupLayout groupLayout_;
  PipelineLayout pipelineLayout_;
  ComputePipeline pipeline_;
  std::array<Texture, 3> textures_;
  std::array<TextureView, 3> views_;
  Buffer params_;
  Buffer bias_;
  std::array<BindGroup, 2> groups_;
  std::unique_ptr<CommandEncoder> encoder_;
  ComputePassEncoder* pass_ = nullptr;
};

TEST_F(VulkanDispatchStateTest, StorageWriteThenSampleInOnePassUsesEachDispatchLayout) {
  ASSERT_FALSE(pass_->setBindGroup(0, groups_[0]).hasError());
  ASSERT_FALSE(pass_->dispatchWorkgroups(1).hasError());
  ASSERT_FALSE(pass_->setBindGroup(0, groups_[1]).hasError());
  ASSERT_FALSE(pass_->dispatchWorkgroups(1).hasError());
  submitPass();

  EXPECT_EQ(unwrap(device_->trackedTextureLayoutForTest(textures_[1]), "intermediate layout"),
            TrackedLayout::ShaderReadOnly);
}

TEST_F(VulkanDispatchStateTest, RepeatedDispatchWithoutRebindingOrdersStorageWrites) {
  ASSERT_FALSE(pass_->setBindGroup(0, groups_[0]).hasError());
  ASSERT_FALSE(pass_->dispatchWorkgroups(1).hasError());
  ASSERT_FALSE(pass_->dispatchWorkgroups(1).hasError());
  submitPass();

  using Barrier = VulkanDevice::RecordedImageBarrierForTest;
  EXPECT_THAT(
      device_->recordedImageBarriersForTest(),
      testing::Contains(testing::AllOf(
          testing::Field("textureSlot", &Barrier::textureSlot, textures_[1].slotIndex()),
          testing::Field("oldLayout", &Barrier::oldLayout, int32_t{VK_IMAGE_LAYOUT_GENERAL}),
          testing::Field("newLayout", &Barrier::newLayout, int32_t{VK_IMAGE_LAYOUT_GENERAL}),
          testing::Field("srcStage", &Barrier::srcStage,
                         uint32_t{VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT}),
          testing::Field("dstStage", &Barrier::dstStage,
                         uint32_t{VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT}),
          testing::Field("srcAccess", &Barrier::srcAccess, uint32_t{VK_ACCESS_SHADER_WRITE_BIT}),
          testing::Field("dstAccess", &Barrier::dstAccess, uint32_t{VK_ACCESS_SHADER_WRITE_BIT}))));
}

TEST_F(VulkanDispatchStateTest, AGroupReplacedBeforeDispatchDoesNotTransitionItsTextures) {
  ASSERT_FALSE(pass_->setBindGroup(0, groups_[0]).hasError());
  ASSERT_FALSE(pass_->setBindGroup(0, groups_[1]).hasError());
  ASSERT_FALSE(pass_->dispatchWorkgroups(1).hasError());
  submitPass();

  EXPECT_EQ(unwrap(device_->trackedTextureLayoutForTest(textures_[0]), "unused input layout"),
            TrackedLayout::Undefined);
}

TEST_F(VulkanColorMatrixTest, DispatchMatchesTheHostComputedResult) {
  shader::ShaderResult<shader::IrModule> irModule = shader::programs::BuildColorMatrixModule();
  ASSERT_FALSE(irModule.hasError()) << irModule.error();
  shader::ShaderResult<std::vector<uint32_t>> spirv = shader::EmitSpirv(irModule.result());
  ASSERT_FALSE(spirv.hasError()) << spirv.error();

  // The entry point declaration comes from the IR the SPIR-V was emitted from, so the size
  // the runtime dispatches with cannot drift from the size compiled into the kernel.
  ShaderModule shaderModule =
      unwrap(device_->createShaderModule(ShaderModuleDescriptor{
                 "colorMatrix", "", ShaderSourceKind::Spirv, std::move(spirv).result(),
                 shader::ComputeEntryPointsOf(irModule.result())}),
             "createShaderModule");

  BindGroupLayout bindGroupLayout = unwrap(device_->createBindGroupLayout(BindGroupLayoutDescriptor{
                                               "colorMatrixBGL", ColorMatrixLayoutEntries()}),
                                           "createBindGroupLayout");
  PipelineLayout pipelineLayout = unwrap(
      device_->createPipelineLayout(PipelineLayoutDescriptor{"colorMatrixPL", {bindGroupLayout}}),
      "createPipelineLayout");
  ComputePipeline pipeline =
      unwrap(device_->createComputePipeline(ComputePipelineDescriptor{
                 "colorMatrix", pipelineLayout, ComputeState{shaderModule, "cs_main"},
                 WorkgroupSize{kColorMatrixWorkgroupSize, kColorMatrixWorkgroupSize, 1}}),
             "createComputePipeline");

  // ----- Resources -----
  const Extent2d extent{kColorMatrixWidth, kColorMatrixHeight};
  Texture input = unwrap(
      device_->createTexture(TextureDescriptor{"input", extent, TextureFormat::RGBA8Unorm,
                                               TextureUsage::Sampled | TextureUsage::CopyDst}),
      "createTexture input");
  TextureView inputView = unwrap(
      device_->createTextureView(input, TextureViewDescriptor{"inputView"}), "createTextureView");
  Texture output = unwrap(device_->createTexture(TextureDescriptor{
                              "output", extent, TextureFormat::RGBA8Unorm,
                              TextureUsage::StorageBinding | TextureUsage::CopySrc}),
                          "createTexture output");
  TextureView outputView =
      unwrap(device_->createTextureView(output, TextureViewDescriptor{"outputView"}),
             "createTextureView output");

  // writeTexture requires a 256-aligned row pitch, so the input rows are repacked into a padded
  // staging buffer before upload.
  const std::vector<uint8_t> inputTexels = ColorMatrixInputTexels();
  std::vector<uint8_t> paddedInput(size_t{kColorMatrixBytesPerRow} * kColorMatrixHeight, 0);
  for (uint32_t y = 0; y < kColorMatrixHeight; ++y) {
    std::memcpy(paddedInput.data() + size_t{y} * kColorMatrixBytesPerRow,
                inputTexels.data() + size_t{y} * kColorMatrixWidth * 4u, kColorMatrixWidth * 4u);
  }
  ASSERT_FALSE(
      device_
          ->writeTexture(input, paddedInput,
                         TexelCopyBufferLayout{0, kColorMatrixBytesPerRow, kColorMatrixHeight},
                         extent)
          .hasError());

  const ColorMatrixParams uniforms = ColorMatrixUniforms();
  Buffer paramsBuffer =
      unwrap(device_->createBuffer(BufferDescriptor{"params", sizeof(ColorMatrixParams),
                                                    BufferUsage::Uniform | BufferUsage::CopyDst}),
             "createBuffer params");
  ASSERT_FALSE(device_->writeBuffer(paramsBuffer, 0, AsBytes(uniforms)).hasError());

  const std::array<float, 8> bias = ColorMatrixBias();
  Buffer biasBuffer =
      unwrap(device_->createBuffer(BufferDescriptor{"bias", sizeof(bias),
                                                    BufferUsage::Storage | BufferUsage::CopyDst}),
             "createBuffer bias");
  ASSERT_FALSE(device_->writeBuffer(biasBuffer, 0, AsBytes(bias)).hasError());

  Buffer readback = unwrap(device_->createBuffer(BufferDescriptor{
                               "readback", uint64_t{kColorMatrixBytesPerRow} * kColorMatrixHeight,
                               BufferUsage::CopyDst | BufferUsage::MapRead}),
                           "createBuffer readback");

  BindGroup bindGroup = unwrap(device_->createBindGroup(BindGroupDescriptor{
                                   "colorMatrixGroup", bindGroupLayout,
                                   ColorMatrixBindGroupEntries(inputView, outputView, paramsBuffer,
                                                               biasBuffer, sizeof(bias))}),
                               "createBindGroup");

  // ----- Dispatch and read back -----
  std::unique_ptr<CommandEncoder> encoder =
      unwrap(device_->createCommandEncoder(), "createCommandEncoder");
  Result<ComputePassEncoder*> passResult =
      encoder->beginComputePass(ComputePassDescriptor{"colorMatrixPass"});
  ASSERT_FALSE(passResult.hasError()) << passResult.error();
  ComputePassEncoder* pass = passResult.result();

  ASSERT_FALSE(pass->setPipeline(pipeline).hasError());
  ASSERT_FALSE(pass->setBindGroup(0, bindGroup).hasError());
  ASSERT_FALSE(pass->dispatchWorkgroups(
                       ColorMatrixWorkgroupCount(kColorMatrixWidth, kColorMatrixWorkgroupSize),
                       ColorMatrixWorkgroupCount(kColorMatrixHeight, kColorMatrixWorkgroupSize), 1)
                   .hasError());
  ASSERT_FALSE(pass->end().hasError());
  ASSERT_FALSE(encoder
                   ->copyTextureToBuffer(
                       TexelCopyTextureInfo{output}, readback,
                       TexelCopyBufferLayout{0, kColorMatrixBytesPerRow, kColorMatrixHeight},
                       extent)
                   .hasError());

  Result<CommandBuffer> commands = encoder->finish();
  ASSERT_FALSE(commands.hasError()) << commands.error();
  Result<uint64_t> serial = device_->submit(std::move(commands).result());
  ASSERT_FALSE(serial.hasError()) << serial.error();

  ASSERT_TRUE(device_->waitForSerial(serial.result(), /*timeoutSeconds=*/60.0))
      << "Command buffer did not complete cleanly: " << device_->lastErrorForTest();
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());

  Result<std::vector<uint8_t>> pixels = device_->readBackBuffer(readback);
  ASSERT_FALSE(pixels.hasError()) << pixels.error();

  // The arithmetic is exact in unorm8 (see ColorMatrixScene.h), so every texel must match the
  // host result byte-for-byte.
  for (uint32_t y = 0; y < kColorMatrixHeight; ++y) {
    for (uint32_t x = 0; x < kColorMatrixWidth; ++x) {
      const size_t offset = size_t{y} * kColorMatrixBytesPerRow + size_t{x} * 4u;
      const std::array<uint8_t, 4> actual = {
          pixels.result()[offset + 0], pixels.result()[offset + 1], pixels.result()[offset + 2],
          pixels.result()[offset + 3]};
      EXPECT_THAT(actual, testing::ElementsAreArray(ColorMatrixExpectedTexel(x, y)))
          << "texel (" << x << ", " << y << ")";
    }
  }
}

TEST_F(VulkanColorMatrixTest, SlugGradientLinear) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::Linear);
}
TEST_F(VulkanColorMatrixTest, SlugGradientBinary) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::Binary);
}
TEST_F(VulkanColorMatrixTest, SlugGradientReflect) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::Reflect);
}
TEST_F(VulkanColorMatrixTest, SlugGradientRepeat) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::Repeat);
}
TEST_F(VulkanColorMatrixTest, SlugGradientTransformed) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::Transformed);
}
TEST_F(VulkanColorMatrixTest, SlugGradientTransparentStops) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::TransparentStops);
}
TEST_F(VulkanColorMatrixTest, SlugGradientManyStops) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::ManyStops);
}
TEST_F(VulkanColorMatrixTest, SlugGradientRampStops) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::RampStops);
}
TEST_F(VulkanColorMatrixTest, SlugGradientWrappedRampStops) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::WrappedRampStops);
}
TEST_F(VulkanColorMatrixTest, SlugGradientEmptyStops) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::EmptyStops);
}
TEST_F(VulkanColorMatrixTest, SlugGradientSingleStop) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::SingleStop);
}
TEST_F(VulkanColorMatrixTest, SlugGradientRadial) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::Radial);
}
TEST_F(VulkanColorMatrixTest, SlugGradientFocal) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::Focal);
}
TEST_F(VulkanColorMatrixTest, SlugGradientFocalRadius) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::FocalRadius);
}
TEST_F(VulkanColorMatrixTest, SlugGradientRadialOutside) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::RadialOutside);
}
TEST_F(VulkanColorMatrixTest, SlugGradientRadialDegenerate) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::RadialDegenerate);
}
TEST_F(VulkanColorMatrixTest, SlugGradientZeroRadius) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::ZeroRadius);
}
TEST_F(VulkanColorMatrixTest, SlugGradientClipMask) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::ClipMask);
}
TEST_F(VulkanColorMatrixTest, SlugGradientClipPolygon) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::ClipPolygon);
}
TEST_F(VulkanColorMatrixTest, SlugGradientEvenOdd) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::EvenOdd);
}
TEST_F(VulkanColorMatrixTest, SlugGradientDeclaredRange) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::programs::SlugGradientNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::DeclaredRange);
}
TEST_F(VulkanColorMatrixTest, SlugGradientMutated) {
  gpu::tests::CheckSlugGradient(
      *device_, shader::tests::SlugGradientMutatedAllProjections(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_gradient_scene::Case::ManyStops);
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque0) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {0u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque1) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {1u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque2) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {2u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque3) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {3u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque4) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {4u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque5) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {5u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque6) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {6u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque7) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {7u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque8) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {8u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque9) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {9u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque10) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {10u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque11) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {11u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque12) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {12u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque13) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {13u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque14) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {14u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendOpaque15) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {15u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendPremultiplied0) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {0u, gpu::tests::filter_blend_scene::Case::Premultiplied});
}
TEST_F(VulkanColorMatrixTest, FilterBlendPremultiplied1) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {1u, gpu::tests::filter_blend_scene::Case::Premultiplied});
}
TEST_F(VulkanColorMatrixTest, FilterBlendPremultiplied2) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {2u, gpu::tests::filter_blend_scene::Case::Premultiplied});
}
TEST_F(VulkanColorMatrixTest, FilterBlendPremultiplied12) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {12u, gpu::tests::filter_blend_scene::Case::Premultiplied});
}
TEST_F(VulkanColorMatrixTest, FilterBlendPremultiplied13) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {13u, gpu::tests::filter_blend_scene::Case::Premultiplied});
}
TEST_F(VulkanColorMatrixTest, FilterBlendPremultiplied15) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {15u, gpu::tests::filter_blend_scene::Case::Premultiplied});
}
TEST_F(VulkanColorMatrixTest, FilterBlendTransparent0) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {0u, gpu::tests::filter_blend_scene::Case::Transparent});
}
TEST_F(VulkanColorMatrixTest, FilterBlendTransparent12) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {12u, gpu::tests::filter_blend_scene::Case::Transparent});
}
TEST_F(VulkanColorMatrixTest, FilterBlendBounds) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {2u, gpu::tests::filter_blend_scene::Case::Bounds});
}
TEST_F(VulkanColorMatrixTest, FilterBlendUnknownMode) {
  gpu::tests::CheckFilterBlend(*device_, shader::programs::FilterBlendNativeShader(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {42u, gpu::tests::filter_blend_scene::Case::Opaque});
}
TEST_F(VulkanColorMatrixTest, FilterBlendMutated) {
  gpu::tests::CheckFilterBlend(*device_, shader::tests::FilterBlendMutatedAllProjections(),
                               [this](const Buffer& b) { return device_->readBackBuffer(b); },
                               {12u, gpu::tests::filter_blend_scene::Case::Opaque});
}

TEST_F(VulkanColorMatrixTest, SlugFillAnalytic) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::Analytic);
}
TEST_F(VulkanColorMatrixTest, SlugFillBinary) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::Binary);
}
TEST_F(VulkanColorMatrixTest, SlugFillEvenOddBinary) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::EvenOdd);
}
TEST_F(VulkanColorMatrixTest, SlugFillClip) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::Clip);
}
TEST_F(VulkanColorMatrixTest, SlugFillClipRect) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::ClipRect);
}
TEST_F(VulkanColorMatrixTest, SlugFillPattern) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::Pattern);
}
TEST_F(VulkanColorMatrixTest, SlugFillBatched) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::Batched);
}
TEST_F(VulkanColorMatrixTest, SlugFillFirstInstance) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::FirstInstance);
}
TEST_F(VulkanColorMatrixTest, SlugFillOverlap) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::Overlap);
}
TEST_F(VulkanColorMatrixTest, SlugFillDeclaredRange) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::DeclaredRange);
}
TEST_F(VulkanColorMatrixTest, SlugFillLinearGradient) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::LinearGradient);
}
TEST_F(VulkanColorMatrixTest, SlugFillRadialGradient) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::RadialGradient);
}
TEST_F(VulkanColorMatrixTest, SlugFillAnalyticEvenOdd) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_fill_scene::Case::AnalyticEvenOdd);
}
TEST_F(VulkanColorMatrixTest, SlugFillBatchedPattern) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_fill_scene::Case::BatchedPattern);
}
TEST_F(VulkanColorMatrixTest, SlugFillBatchedClipRect) {
  gpu::tests::CheckSlugFill(
      *device_, shader::programs::SlugFillNativeShader(),
      [this](const Buffer& b) { return device_->readBackBuffer(b); },
      gpu::tests::slug_fill_scene::Case::BatchedClipRect);
}
TEST_F(VulkanColorMatrixTest, SlugFlatFirstVertexAndInstanceBase) {
  gpu::tests::CheckFlatInterface(*device_, shader::tests::SlugFlatInterfaceAllProjections(),
                                 [this](const Buffer& b) { return device_->readBackBuffer(b); });
}
TEST_F(VulkanColorMatrixTest, SlugFillMutatedInterface) {
  gpu::tests::CheckSlugFill(
      *device_, shader::tests::SlugFillMutatedAllProjections(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_fill_scene::Case::Analytic);
}

TEST_F(VulkanColorMatrixTest, SlugMaskAnalyticRectangle) {
  gpu::tests::CheckSlugMask(
      *device_, shader::programs::SlugMaskNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_mask_scene::Case::Analytic);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, SlugMaskBinaryRectangle) {
  gpu::tests::CheckSlugMask(
      *device_, shader::programs::SlugMaskNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_mask_scene::Case::Binary);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, SlugMaskNestedClipCoverage) {
  gpu::tests::CheckSlugMask(
      *device_, shader::programs::SlugMaskNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_mask_scene::Case::NestedClip);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, SlugMaskDoubleNonzeroWinding) {
  gpu::tests::CheckSlugMask(
      *device_, shader::programs::SlugMaskNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_mask_scene::Case::DoubleNonzero);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, SlugMaskDoubleEvenOddWinding) {
  gpu::tests::CheckSlugMask(
      *device_, shader::programs::SlugMaskNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_mask_scene::Case::DoubleEvenOdd);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

TEST_F(VulkanColorMatrixTest, SlugMaskStorageReadsRespectDeclaredRange) {
  gpu::tests::CheckSlugMask(
      *device_, shader::programs::SlugMaskNativeShader(),
      [this](const Buffer& buffer) { return device_->readBackBuffer(buffer); },
      gpu::tests::slug_mask_scene::Case::DeclaredRange);
  EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
}

}  // namespace
}  // namespace donner::gpu::vulkan::tests
