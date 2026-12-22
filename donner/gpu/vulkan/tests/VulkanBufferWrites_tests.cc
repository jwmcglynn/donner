/// @file
/// Host writes cannot change bytes an earlier Vulkan submission still needs.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "donner/base/tests/StallGuard.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/gpu/CommandEncoder.h"
#include "donner/gpu/shader/ModuleInterface.h"
#include "donner/gpu/shader/SpirvEmitter.h"
#include "donner/gpu/shader/programs/ErrorLatch.h"
#include "donner/gpu/tests/GpuTestUtils.h"
#include "donner/gpu/vulkan/VulkanDevice.h"
#include "donner/gpu/vulkan/VulkanLoader.h"
#include "donner/gpu/vulkan/tests/NativeQueueGate.h"

namespace donner::gpu::vulkan {
namespace {

using tests::NativeQueueGate;

shader::ShaderResult<shader::IrModule> BuildUniformReadModule() {
  using namespace shader;
  programs::ErrorLatch e;
  ModuleBuilder builder;
  const IrType params = e(IrType::Struct("Params", {{"color", IrType::Vec4f()}}));
  e.ok(builder.addUniformBuffer(0, 0, "params", params));
  e.ok(builder.addWriteOnlyStorageTexture2d(0, 1, "outputTexture",
                                            StorageTextureFormat::Rgba8Unorm));
  auto function = builder.createComputeEntryPoint("cs", {}, {1, 1, 1});
  if (function.hasError()) {
    return std::move(function).error();
  }
  FunctionBuilder entry = std::move(function).result();
  e.ok(entry.textureStore(e(entry.ref("outputTexture")),
                          e(ConstructVector(IrType::Vec2i(), {LiteralI32(0)})),
                          e(Member(e(entry.ref("params")), "color"))));
  e.ok(entry.finish());
  if (e.error) {
    return *e.error;
  }
  return builder.build();
}

template <typename T>
std::span<const uint8_t> AsBytes(const T& value) {
  return {reinterpret_cast<const uint8_t*>(&value), sizeof(value)};
}

constexpr std::array<float, 4> kRed{1, 0, 0, 1};
constexpr std::array<float, 4> kBlue{0, 0, 1, 1};

class VulkanBufferWritesTests : public testing::Test {
protected:
  void SetUp() override {
    device_ = VulkanDevice::CreateWithTimelineSemaphoreForTest();
    if (!device_) {
      // DONNER_REQUIRE_VULKAN asserts that a baseline Vulkan 1.1 device exists, which is what the
      // sibling targets need. This one additionally needs VK_KHR_timeline_semaphore to hold a
      // submission open, and that extension is optional on a conforming 1.1 driver, so a device
      // that runs every other Vulkan target may legitimately not offer it. Distinguish the two:
      // no baseline device on a required runner is a failure, the missing extension is a skip.
      const char* required = std::getenv("DONNER_REQUIRE_VULKAN");
      const bool requireVulkan = required != nullptr && std::string_view(required) == "1";
      if (requireVulkan && VulkanDevice::Create() == nullptr) {
        FAIL() << "DONNER_REQUIRE_VULKAN=1 but no Vulkan 1.1 device could be created";
      }
      GTEST_SKIP() << "Vulkan device does not support the test-only VK_KHR_timeline_semaphore "
                      "extension this deterministic ordering regression needs";
    }
    auto ir = BuildUniformReadModule();
    ASSERT_FALSE(ir.hasError()) << ir.error();
    auto spirv = shader::EmitSpirv(ir.result());
    ASSERT_FALSE(spirv.hasError()) << spirv.error();
    module_ =
        GetResultOrFail(device_->createShaderModule({"uniform read",
                                                     {},
                                                     ShaderSourceKind::Spirv,
                                                     std::move(spirv).result(),
                                                     shader::ComputeEntryPointsOf(ir.result())}));
    groupLayout_ = GetResultOrFail(device_->createBindGroupLayout(
        {"uniform read",
         {{0, ShaderStage::Compute, BindingType::UniformBuffer},
          {1, ShaderStage::Compute, BindingType::WriteOnlyStorageTexture2d}}}));
    layout_ = GetResultOrFail(device_->createPipelineLayout({"uniform read", {groupLayout_}}));
    pipeline_ = GetResultOrFail(
        device_->createComputePipeline({"uniform read", layout_, {module_, "cs"}, {1, 1, 1}}));
    input_ = GetResultOrFail(device_->createBuffer(
        {"params", sizeof(kRed), BufferUsage::Uniform | BufferUsage::CopyDst}));
    ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kRed)), IsOk());
    output_ = GetResultOrFail(
        device_->createTexture({"output",
                                {1, 1},
                                TextureFormat::RGBA8Unorm,
                                TextureUsage::StorageBinding | TextureUsage::CopySrc}));
    view_ = GetResultOrFail(device_->createTextureView(output_, {}));
    readback_ = GetResultOrFail(
        device_->createBuffer({"readback", 256, BufferUsage::CopyDst | BufferUsage::MapRead}));
  }

  void TearDown() override {
    if (!device_) {
      return;
    }
    if (expectDeviceLoss_) {
      EXPECT_THAT(device_->lastErrorForTest(), testing::HasSubstr("VK_ERROR_DEVICE_LOST"));
    } else {
      EXPECT_THAT(device_->lastErrorForTest(), testing::IsEmpty());
    }
  }

  uint64_t submitRead(const Buffer& input) {
    const BindGroup group = GetResultOrFail(device_->createBindGroup(
        {"uniform read",
         groupLayout_,
         {{0, BufferBinding{input, 0, sizeof(kRed)}}, {1, TextureViewBinding{view_}}}}));
    auto encoder = GetResultOrFail(device_->createCommandEncoder());
    if (!encoder) {
      return 0;
    }
    auto passResult = encoder->beginComputePass({});
    EXPECT_THAT(passResult, HasResult());
    if (passResult.hasError()) {
      return 0;
    }
    ComputePassEncoder* pass = passResult.result();
    EXPECT_THAT(pass->setPipeline(pipeline_), IsOk());
    EXPECT_THAT(pass->setBindGroup(0, group), IsOk());
    EXPECT_THAT(pass->dispatchWorkgroups(1), IsOk());
    EXPECT_THAT(pass->end(), IsOk());
    EXPECT_THAT(encoder->copyTextureToBuffer({output_}, readback_, {0, 256, 1}, {1, 1}), IsOk());
    return GetResultOrFail(device_->submit(GetResultOrFail(encoder->finish())));
  }

  uint64_t submitEmpty() {
    auto encoder = GetResultOrFail(device_->createCommandEncoder());
    if (!encoder) {
      return 0;
    }
    return GetResultOrFail(device_->submit(GetResultOrFail(encoder->finish())));
  }

  void expectPixel(const std::array<uint8_t, 4>& expected) {
    auto data = device_->readBackBuffer(readback_);
    ASSERT_THAT(data, HasResult());
    ASSERT_GE(data.result().size(), 4u);
    data.result().resize(4);
    const svg::RendererBitmap actual{
        .dimensions = {1, 1}, .pixels = std::move(data).result(), .rowBytes = 4};
    const svg::RendererBitmap reference{
        .dimensions = {1, 1},
        .pixels = std::vector<uint8_t>(expected.begin(), expected.end()),
        .rowBytes = 4};
    editor::tests::CompareBitmapToBitmap(actual, reference, "vulkan_buffer_write",
                                         editor::tests::PixelmatchIdentityParams());
  }

  bool expectDeviceLoss_ = false;
  std::unique_ptr<VulkanDevice> device_;
  ShaderModule module_;
  BindGroupLayout groupLayout_;
  PipelineLayout layout_;
  ComputePipeline pipeline_;
  Buffer input_;
  Texture output_;
  TextureView view_;
  Buffer readback_;
};

TEST_F(VulkanBufferWritesTests, InFlightWriteQueuesCopiedBytesBeforeNextSubmission) {
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  const uint64_t firstSerial = submitRead(input_);
  ASSERT_NE(firstSerial, 0u);
  ASSERT_LT(device_->completedSerial(), firstSerial);
  Buffer firstReadback = std::move(readback_);
  std::array<float, 4> payload = kBlue;
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(payload)), IsOk());
  payload = kRed;
  readback_ = GetResultOrFail(
      device_->createBuffer({"second readback", 256, BufferUsage::CopyDst | BufferUsage::MapRead}));
  const uint64_t secondSerial = submitRead(input_);
  ASSERT_GT(secondSerial, firstSerial);
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(secondSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  expectPixel({0, 0, 255, 255});
  readback_ = std::move(firstReadback);
  expectPixel({255, 0, 0, 255});
}

TEST_F(VulkanBufferWritesTests, WritesAfterUploadOnlySubmissionStayOrdered) {
  NativeQueueGate readerGate(device_->nativeContextForTest());
  readerGate.start();
  ASSERT_THAT(readerGate.submitted(), testing::IsTrue());
  const uint64_t readerSerial = submitRead(input_);
  NativeQueueGate uploadGate(device_->nativeContextForTest());
  uploadGate.start();
  ASSERT_THAT(uploadGate.submitted(), testing::IsTrue());
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  const uint64_t uploadSerial = submitEmpty();
  ASSERT_EQ(readerGate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(readerSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  ASSERT_LT(device_->completedSerial(), uploadSerial);

  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kRed)), IsOk());
  const uint64_t nextReaderSerial = submitRead(input_);
  ASSERT_EQ(uploadGate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(nextReaderSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  expectPixel({255, 0, 0, 255});
}

TEST_F(VulkanBufferWritesTests, ReadbackWaitsForUploadOnlySubmission) {
  NativeQueueGate readerGate(device_->nativeContextForTest());
  readerGate.start();
  ASSERT_THAT(readerGate.submitted(), testing::IsTrue());
  const uint64_t readerSerial = submitRead(input_);
  NativeQueueGate uploadGate(device_->nativeContextForTest());
  uploadGate.start();
  ASSERT_THAT(uploadGate.submitted(), testing::IsTrue());
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  const uint64_t uploadSerial = submitEmpty();
  ASSERT_EQ(readerGate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(readerSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  ASSERT_LT(device_->completedSerial(), uploadSerial);

  EXPECT_THAT(device_->readBackBuffer(input_), IsGpuError(GpuErrorType::InvalidState));
  ASSERT_EQ(uploadGate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(uploadSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  const auto bytes = device_->readBackBuffer(input_);
  ASSERT_THAT(bytes, HasResult());
  EXPECT_THAT(bytes.result(), testing::ElementsAreArray(AsBytes(kBlue)));
}

TEST_F(VulkanBufferWritesTests, RetiringBufferDiscardsUnsentWrites) {
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  const uint64_t serial = submitRead(input_);
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  ASSERT_THAT(device_->destroyBuffer(std::move(input_)), IsOk());
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingWrites, 0u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingBytes, 0u);
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(serial, donner::tests::kHangGuardSeconds), testing::IsTrue());
  device_->poll();
  ASSERT_GT(submitEmpty(), serial);
  expectPixel({255, 0, 0, 255});
}

TEST_F(VulkanBufferWritesTests, UploadOnlyDestinationSurvivesSlotRecycling) {
  NativeQueueGate readerGate(device_->nativeContextForTest());
  readerGate.start();
  ASSERT_THAT(readerGate.submitted(), testing::IsTrue());
  const uint64_t readerSerial = submitRead(input_);
  NativeQueueGate uploadGate(device_->nativeContextForTest());
  uploadGate.start();
  ASSERT_THAT(uploadGate.submitted(), testing::IsTrue());
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  const uint64_t uploadSerial = submitEmpty();
  ASSERT_EQ(readerGate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(readerSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  ASSERT_LT(device_->completedSerial(), uploadSerial);

  const uint32_t oldSlot = input_.slotIndex();
  ASSERT_THAT(device_->destroyBuffer(std::move(input_)), IsOk());
  EXPECT_EQ(device_->bufferWriteStatsForTest().retainedDestinations, 1u);
  input_ = GetResultOrFail(device_->createBuffer(
      {"replacement", sizeof(kRed), BufferUsage::Uniform | BufferUsage::CopyDst}));
  ASSERT_EQ(input_.slotIndex(), oldSlot);
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kRed)), IsOk());
  const uint64_t nextReaderSerial = submitRead(input_);
  ASSERT_EQ(uploadGate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(nextReaderSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  EXPECT_EQ(device_->bufferWriteStatsForTest().retainedDestinations, 0u);
  expectPixel({255, 0, 0, 255});
}

TEST_F(VulkanBufferWritesTests, OverlappingWritesPreserveOrderWhenBudgetRefusesAnotherWrite) {
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  ASSERT_NE(submitRead(input_), 0u);
  device_->setBufferWriteByteBudgetForTest(24);
  const std::array<float, 2> redGreen{1, 1};
  const float zero = 0;
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(redGreen)), IsOk());
  EXPECT_THAT(device_->writeBuffer(input_, 4, AsBytes(zero)),
              IsGpuError(GpuErrorType::LimitExceeded));
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingWrites, 2u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingBytes, 24u);
  const uint64_t serial = submitRead(input_);
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingBytes, 0u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().inFlightBytes, 24u);
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(serial, donner::tests::kHangGuardSeconds), testing::IsTrue());
  EXPECT_EQ(device_->bufferWriteStatsForTest().inFlightBytes, 0u);
  expectPixel({255, 255, 255, 255});
}

TEST_F(VulkanBufferWritesTests, IdenticalRangeReplacementMovesAfterOverlappingWrites) {
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  ASSERT_NE(submitRead(input_), 0u);
  device_->setBufferWriteByteBudgetForTest(20);
  const float one = 1;
  constexpr std::array<float, 4> kGreen{0, 1, 0, 1};
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(one)), IsOk());
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kGreen)), IsOk());
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingWrites, 2u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingBytes, 20u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().stagingAllocations, 0u);
  const uint64_t serial = submitRead(input_);
  EXPECT_EQ(device_->bufferWriteStatsForTest().stagingAllocations, 1u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().submittedBatches, 1u);
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(serial, donner::tests::kHangGuardSeconds), testing::IsTrue());
  expectPixel({0, 255, 0, 255});
}

TEST_F(VulkanBufferWritesTests, PendingAndInFlightWritesShareOneBudget) {
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  ASSERT_NE(submitRead(input_), 0u);
  device_->setBufferWriteByteBudgetForTest(16);
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  const uint64_t serial = submitEmpty();
  EXPECT_EQ(device_->bufferWriteStatsForTest().inFlightBytes, 16u);
  EXPECT_THAT(device_->writeBuffer(input_, 0, AsBytes(kRed)),
              IsGpuError(GpuErrorType::LimitExceeded));
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingWrites, 0u);
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(serial, donner::tests::kHangGuardSeconds), testing::IsTrue());
  EXPECT_EQ(device_->bufferWriteStatsForTest().inFlightBytes, 0u);
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kRed)), IsOk());
}

TEST_F(VulkanBufferWritesTests, FailedSubmissionPreservesPendingWritesAndSerial) {
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  const uint64_t readerSerial = submitRead(input_);
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  device_->failNextSubmissionForTest();
  auto encoder = GetResultOrFail(device_->createCommandEncoder());
  ASSERT_NE(encoder, nullptr);
  EXPECT_THAT(device_->submit(GetResultOrFail(encoder->finish())),
              IsGpuError(GpuErrorType::InvalidState));
  EXPECT_EQ(device_->lastSubmittedSerial(), readerSerial);
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingWrites, 1u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingBytes, 16u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().inFlightBytes, 0u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().submittedBatches, 0u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().lostDeviceDrains, 0u);
  const uint64_t nextReaderSerial = submitRead(input_);
  EXPECT_EQ(nextReaderSerial, readerSerial + 1);
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingWrites, 0u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().stagingAllocations, 2u);
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(nextReaderSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  expectPixel({0, 0, 255, 255});
}

TEST_F(VulkanBufferWritesTests, DeviceLossDrainsAndRejectsIdleHostAccessAndSubmission) {
  const Buffer idle = GetResultOrFail(
      device_->createBuffer({"idle", sizeof(kRed), BufferUsage::CopyDst | BufferUsage::MapRead}));
  ASSERT_THAT(device_->writeBuffer(idle, 0, AsBytes(kRed)), IsOk());
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  const uint64_t serial = submitRead(input_);
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  ASSERT_EQ(device_->bufferWriteStatsForTest().pendingBytes, sizeof(kBlue));
  // The injected loss leaves the real device healthy, so its queue must be allowed to drain.
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  expectDeviceLoss_ = true;
  device_->failNextSubmissionForTest(/*deviceLost=*/true);
  auto encoder = GetResultOrFail(device_->createCommandEncoder());
  ASSERT_NE(encoder, nullptr);
  EXPECT_THAT(device_->submit(GetResultOrFail(encoder->finish())),
              IsGpuError(GpuErrorType::InvalidState));
  EXPECT_EQ(device_->lastSubmittedSerial(), serial);
  EXPECT_EQ(device_->bufferWriteStatsForTest().lostDeviceDrains, 1u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().inFlightBytes, 0u);
  EXPECT_THAT(device_->lastErrorForTest(), testing::HasSubstr("VK_ERROR_DEVICE_LOST"));
  EXPECT_THAT(device_->readBackBuffer(idle), IsGpuError(GpuErrorType::InvalidState));
  EXPECT_THAT(device_->writeBuffer(idle, 0, AsBytes(kBlue)),
              IsGpuError(GpuErrorType::InvalidState));

  auto nextEncoder = GetResultOrFail(device_->createCommandEncoder());
  ASSERT_NE(nextEncoder, nullptr);
  EXPECT_THAT(device_->submit(GetResultOrFail(nextEncoder->finish())),
              IsGpuError(GpuErrorType::DeviceLost));
  EXPECT_EQ(device_->lastSubmittedSerial(), serial);
}

TEST_F(VulkanBufferWritesTests, TextureSubmissionLossDrainsAndRejectsLaterAccess) {
  const Texture texture =
      GetResultOrFail(device_->createTexture({"upload loss",
                                              {1, 1},
                                              TextureFormat::RGBA8Unorm,
                                              TextureUsage::CopyDst | TextureUsage::CopySrc}));
  const std::array<uint8_t, 256> bytes{};
  expectDeviceLoss_ = true;
  device_->failNextSubmissionForTest(/*deviceLost=*/true);
  EXPECT_THAT(device_->writeTexture(texture, bytes, {0, 256, 1}, {1, 1}),
              IsGpuError(GpuErrorType::InvalidState));
  EXPECT_EQ(device_->bufferWriteStatsForTest().lostDeviceDrains, 1u);
  EXPECT_EQ(device_->pendingTextureUploadCountForTest(), 0u);
  EXPECT_THAT(device_->lastErrorForTest(), testing::HasSubstr("VK_ERROR_DEVICE_LOST"));
  EXPECT_THAT(device_->readBackBuffer(input_), IsGpuError(GpuErrorType::InvalidState));
  EXPECT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)),
              IsGpuError(GpuErrorType::InvalidState));
  EXPECT_THAT(device_->writeTexture(texture, bytes, {0, 256, 1}, {1, 1}),
              IsGpuError(GpuErrorType::InvalidState));
  auto encoder = GetResultOrFail(device_->createCommandEncoder());
  ASSERT_NE(encoder, nullptr);
  EXPECT_THAT(device_->submit(GetResultOrFail(encoder->finish())),
              IsGpuError(GpuErrorType::DeviceLost));
  EXPECT_EQ(device_->lastSubmittedSerial(), 0u);
}

TEST_F(VulkanBufferWritesTests, UnalignedWriteTimesOutWithoutDiscardingPendingWrites) {
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  const uint64_t readerSerial = submitRead(input_);
  ASSERT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  const std::array<uint8_t, 1> zero{0};
  EXPECT_THAT(device_->writeBuffer(input_, 3, zero), IsGpuError(GpuErrorType::InvalidState));
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingWrites, 1u);
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(readerSerial, donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  expectPixel({255, 0, 0, 255});

  ASSERT_THAT(device_->writeBuffer(input_, 3, zero), IsOk());
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingWrites, 0u);
  EXPECT_EQ(device_->bufferWriteStatsForTest().pendingBytes, 0u);
  const uint64_t serial = submitRead(input_);
  ASSERT_THAT(device_->waitForSerial(serial, donner::tests::kHangGuardSeconds), testing::IsTrue());
  expectPixel({0, 0, 255, 255});
}

TEST_F(VulkanBufferWritesTests, FreshAndCompletedBuffersDoNotWaitForUnrelatedWork) {
  ASSERT_THAT(device_->waitForSerial(submitRead(input_), donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  const Buffer other = GetResultOrFail(
      device_->createBuffer({"other", sizeof(kRed), BufferUsage::Uniform | BufferUsage::CopyDst}));
  ASSERT_THAT(device_->writeBuffer(other, 0, AsBytes(kRed)), IsOk());
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  const uint64_t serial = submitRead(other);
  ASSERT_LT(device_->completedSerial(), serial);
  const Buffer fresh =
      GetResultOrFail(device_->createBuffer({"fresh", sizeof(kRed), BufferUsage::CopyDst}));
  EXPECT_THAT(device_->writeBuffer(input_, 0, AsBytes(kBlue)), IsOk());
  EXPECT_THAT(device_->writeBuffer(fresh, 0, AsBytes(kBlue)), IsOk());
  EXPECT_THAT(device_->writeBuffer(other, 0, {}), IsOk());
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(serial, donner::tests::kHangGuardSeconds), testing::IsTrue());
  expectPixel({255, 0, 0, 255});
}

TEST_F(VulkanBufferWritesTests, InFlightReadbackFailsUntilItsCopyCompletes) {
  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  const uint64_t serial = submitRead(input_);
  ASSERT_NE(serial, 0u);
  ASSERT_LT(device_->completedSerial(), serial);

  const auto read = device_->readBackBuffer(readback_);
  EXPECT_THAT(read, IsGpuError(GpuErrorType::InvalidState));
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(serial, donner::tests::kHangGuardSeconds), testing::IsTrue());
  expectPixel({255, 0, 0, 255});
}

TEST_F(VulkanBufferWritesTests, IdleReadbacksDoNotWaitForUnrelatedWork) {
  ASSERT_THAT(device_->waitForSerial(submitRead(input_), donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  const Buffer completed = std::move(readback_);
  const auto expected = device_->readBackBuffer(completed);
  ASSERT_THAT(expected, HasResult());
  const Buffer fresh = GetResultOrFail(device_->createBuffer(
      {"idle readback", sizeof(kRed), BufferUsage::CopyDst | BufferUsage::MapRead}));
  ASSERT_THAT(device_->writeBuffer(fresh, 0, AsBytes(kRed)), IsOk());
  readback_ = GetResultOrFail(
      device_->createBuffer({"busy readback", 256, BufferUsage::CopyDst | BufferUsage::MapRead}));

  NativeQueueGate gate(device_->nativeContextForTest());
  gate.start();
  ASSERT_THAT(gate.submitted(), testing::IsTrue());
  const uint64_t serial = submitRead(input_);
  ASSERT_LT(device_->completedSerial(), serial);
  const auto completedRead = device_->readBackBuffer(completed);
  ASSERT_THAT(completedRead, HasResult());
  EXPECT_THAT(completedRead.result(), testing::ElementsAreArray(expected.result()));
  const auto freshRead = device_->readBackBuffer(fresh);
  ASSERT_THAT(freshRead, HasResult());
  EXPECT_THAT(freshRead.result(), testing::ElementsAreArray(AsBytes(kRed)));
  EXPECT_THAT(device_->readBackBuffer(Buffer{}), IsGpuError(GpuErrorType::InvalidHandle));
  ASSERT_EQ(gate.release(), VK_SUCCESS);
  ASSERT_THAT(device_->waitForSerial(serial, donner::tests::kHangGuardSeconds), testing::IsTrue());
}

TEST_F(VulkanBufferWritesTests, CompletedWritesReportHostCopyCost) {
  ASSERT_THAT(device_->waitForSerial(submitRead(input_), donner::tests::kHangGuardSeconds),
              testing::IsTrue());
  constexpr uint32_t kWrites = 20'000;
  for (uint32_t sample = 0; sample < 7; ++sample) {
    Status status = OkStatus();
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t index = 0; index < kWrites; ++index) {
      status = device_->writeBuffer(input_, 0, AsBytes(kBlue));
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_THAT(status, IsOk());
    std::fprintf(stderr, "completed_buffer_write count=%u ns=%.3f\n", kWrites,
                 std::chrono::duration<double, std::nano>(elapsed).count() / kWrites);
  }
}

// A runtime device is used from one thread at a time. A second thread that reaches a backend entry
// point while another thread is inside must abort there and name it; without the check the two
// threads corrupt the device's tables and the process fails much later, in the allocator, far from
// the cause.
TEST_F(VulkanBufferWritesTests, SecondThreadInsideTheDeviceAbortsAtItsEntryPoint) {
  if (!VulkanDevice::ChecksExclusiveUseForTest()) {
    GTEST_SKIP() << "the exclusive-use check is compiled into debug and sanitizer builds only";
  }
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH(
      {
        // The hook runs on this thread inside the submission, so the device is held while the
        // second thread polls it.
        device_->setBeforeQueueSubmitHookForTest(
            [this] { std::thread([this] { (void)device_->completedSerial(); }).join(); });
        (void)submitEmpty();
      },
      "VulkanDevice::completedSerial entered from a second thread");
}

// The same device handed from one thread to another, one at a time, is not a violation.
TEST_F(VulkanBufferWritesTests, DeviceUsedFromAnotherThreadInTurnIsAllowed) {
  const uint64_t first = submitEmpty();
  ASSERT_NE(first, 0u);
  uint64_t second = 0;
  std::thread([&] { second = submitEmpty(); }).join();
  ASSERT_GT(second, first);
  EXPECT_TRUE(device_->waitForSerial(second, donner::tests::kHangGuardSeconds));
}

}  // namespace
}  // namespace donner::gpu::vulkan
