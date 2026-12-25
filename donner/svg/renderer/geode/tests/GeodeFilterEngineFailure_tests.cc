/// @file
/// A filter engine whose programs the runtime refuses, built before the frame and by the first
/// filter inside it.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <ostream>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Vector2.h"
#include "donner/css/Color.h"
#include "donner/gpu/Device.h"
#include "donner/gpu/DeviceLost.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/StrokeParams.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/GeodeFilterEngine.h"
#include "donner/svg/renderer/geode/GeodeNativeRoot.h"
#include "donner/svg/renderer/geode/GeodeRuntimeDeviceSource.h"

namespace donner::geode {
namespace {

/// What reached a \ref RefusingComputeDevice, kept by the test because the context owns the device.
struct DeviceLog {
  size_t refusedComputePipelines = 0;
  /// Command kinds of every submitted command buffer, in order.
  std::vector<std::vector<size_t>> submitted;
};

/// Accepts every operation except creating a compute pipeline, and completes work at once.
class RefusingComputeDevice final : public gpu::Device {
public:
  explicit RefusingComputeDevice(std::shared_ptr<DeviceLog> log) : log_(std::move(log)) {}

  gpu::ShaderSourceKind shaderSourceKind() const override { return gpu::ShaderSourceKind::Wgsl; }
  uint64_t completedSerial() const override { return lastSubmittedSerial(); }

protected:
  gpu::Status onCreateShaderModule(uint32_t, const gpu::ShaderModuleDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreateBuffer(uint32_t, const gpu::BufferDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreateTexture(uint32_t, const gpu::TextureDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreateTextureView(uint32_t, uint32_t, const gpu::TextureViewDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreateSampler(uint32_t, const gpu::SamplerDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreateBindGroupLayout(uint32_t, const gpu::BindGroupLayoutDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreateBindGroup(uint32_t, const gpu::BindGroupDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreatePipelineLayout(uint32_t, const gpu::PipelineLayoutDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreateRenderPipeline(uint32_t, const gpu::RenderPipelineDescriptor&) override {
    return gpu::OkStatus();
  }
  gpu::Status onCreateComputePipeline(uint32_t, const gpu::ComputePipelineDescriptor&) override {
    ++log_->refusedComputePipelines;
    return gpu::GpuError{gpu::GpuErrorType::InvalidState, "injected compute pipeline refusal"};
  }
  void onDestroyResource(std::string_view, uint32_t) override {}
  gpu::Status onWriteBuffer(uint32_t, uint64_t, std::span<const uint8_t>) override {
    return gpu::OkStatus();
  }
  gpu::Status onWriteTexture(uint32_t, std::span<const uint8_t>, const gpu::TexelCopyBufferLayout&,
                             const gpu::Extent2d&, const gpu::Origin2d&) override {
    return gpu::OkStatus();
  }
  gpu::Status onSubmit(uint64_t, std::span<const gpu::SubmittedCommandBuffer> buffers) override {
    for (const gpu::SubmittedCommandBuffer& buffer : buffers) {
      std::vector<size_t>& kinds = log_->submitted.emplace_back();
      for (const auto& command : buffer.commands) {
        kinds.push_back(command.index());
      }
    }
    return gpu::OkStatus();
  }

private:
  std::shared_ptr<DeviceLog> log_;
};

class RefusingComputeSource final : public GeodeRuntimeDeviceSource {
public:
  explicit RefusingComputeSource(std::shared_ptr<DeviceLog> log) : log_(std::move(log)) {}

  std::unique_ptr<gpu::Device> openRuntimeDevice() override {
    return std::make_unique<RefusingComputeDevice>(log_);
  }

private:
  std::shared_ptr<DeviceLog> log_;
};

enum class EngineBuild { BeforeTheFrame, ByTheFirstFilter };

/// How a frame with one filter, a frame without one, and another frame with the filter ended.
struct Outcome {
  bool lostAfterFilterFrame = false;
  bool lostAfterPlainFrame = false;
  bool lostAfterSecondFilterFrame = false;
  uint64_t filterExecutions = 0;
  uint64_t secondFilterExecutions = 0;
  bool filterBudgetRejected = false;
  size_t refusedComputePipelines = 0;
  size_t refusedAfterSecondFilterFrame = 0;
  std::vector<std::vector<size_t>> submitted;

  bool operator==(const Outcome&) const = default;

  friend std::ostream& operator<<(std::ostream& os, const Outcome& outcome) {
    return os << "lost " << outcome.lostAfterFilterFrame << "/" << outcome.lostAfterPlainFrame
              << "/" << outcome.lostAfterSecondFilterFrame << ", executions "
              << outcome.filterExecutions << "/" << outcome.secondFilterExecutions << ", rejected "
              << outcome.filterBudgetRejected << ", refused " << outcome.refusedComputePipelines
              << "/" << outcome.refusedAfterSecondFilterFrame << ", submitted "
              << testing::PrintToString(outcome.submitted);
  }
};

Outcome DrawWithRefusedPrograms(EngineBuild build) {
  Outcome outcome;
  const auto log = std::make_shared<DeviceLog>();
  const std::shared_ptr<GeodeDevice> device = GeodeDevice::CreateOverSelectedRoot(
      AdoptRuntimeDeviceSource(std::make_shared<RefusingComputeSource>(log),
                               GeodeGpuRootCapabilities{},
                               std::make_shared<gpu::DeviceLostState>()),
      gpu::TextureFormat::RGBA8Unorm);
  EXPECT_THAT(device, testing::NotNull());
  if (!device) {
    return outcome;
  }
  if (build == EngineBuild::BeforeTheFrame) {
    (void)device->filterEngine();
  }

  svg::RendererGeode renderer(device);
  svg::RenderViewport viewport;
  viewport.size = Vector2d(64, 64);
  viewport.devicePixelRatio = 1.0;
  svg::PaintParams paint;
  paint.fill = svg::PaintServer::Solid{css::Color(css::RGBA(200, 40, 40, 255))};
  svg::components::FilterGraph graph;
  graph.nodes.push_back(
      svg::components::FilterNode{.primitive = svg::components::filter_primitive::GaussianBlur{
                                      .stdDeviationX = 3, .stdDeviationY = 3}});

  const auto drawFilterFrame = [&](bool engineExists) {
    renderer.beginFrame(viewport);
    renderer.setPaint(paint);
    renderer.drawRect(Box2d({0, 0}, {8, 8}), svg::StrokeParams{});
    EXPECT_EQ(device->filterEngineIfBuilt() != nullptr, engineExists)
        << "Premise: whether the filter must build the engine inside the frame";
    renderer.pushFilterLayer(graph, Box2d({0, 0}, {64, 64}));
    renderer.setPaint(paint);
    renderer.drawRect(Box2d({16, 16}, {48, 48}), svg::StrokeParams{});
    renderer.popFilterLayer();
    EXPECT_NE(device->filterEngineIfBuilt(), nullptr);
    renderer.drawRect(Box2d({50, 50}, {60, 60}), svg::StrokeParams{});
    renderer.endFrame();
  };
  drawFilterFrame(build == EngineBuild::BeforeTheFrame);
  outcome.lostAfterFilterFrame = renderer.deviceLost();
  outcome.filterExecutions = renderer.resourceStats().filterExecutions;
  outcome.filterBudgetRejected = renderer.resourceStats().filterBudgetRejected;

  renderer.beginFrame(viewport);
  renderer.setPaint(paint);
  renderer.drawRect(Box2d({16, 16}, {48, 48}), svg::StrokeParams{});
  renderer.endFrame();
  outcome.lostAfterPlainFrame = renderer.deviceLost();
  outcome.refusedComputePipelines = log->refusedComputePipelines;

  drawFilterFrame(true);
  outcome.lostAfterSecondFilterFrame = renderer.deviceLost();
  outcome.secondFilterExecutions = renderer.resourceStats().filterExecutions;
  outcome.refusedAfterSecondFilterFrame = log->refusedComputePipelines;
  outcome.submitted = log->submitted;
  return outcome;
}

/// The runtime can refuse the filter programs in the middle of the frame that first needs them. The
/// frame must then end exactly as it does when the engine was already there without its programs:
/// the same commands reach the queue, and the device's state is the same afterwards. A later filter
/// finds the same engine and does not ask the runtime for the refused programs again.
TEST(GeodeFilterEngineFailure, RefusedProgramsEndTheFrameAlikeWheneverTheEngineIsBuilt) {
  const Outcome early = DrawWithRefusedPrograms(EngineBuild::BeforeTheFrame);
  const Outcome midFrame = DrawWithRefusedPrograms(EngineBuild::ByTheFirstFilter);

  ASSERT_THAT(early.refusedComputePipelines, testing::Gt(0u));
  EXPECT_THAT(early.submitted, testing::Not(testing::IsEmpty()));
  EXPECT_EQ(midFrame, early);
  EXPECT_EQ(midFrame.secondFilterExecutions, midFrame.filterExecutions)
      << "Premise: the second filter must get as far as the first";
  EXPECT_EQ(midFrame.refusedAfterSecondFilterFrame, midFrame.refusedComputePipelines)
      << "the second filter must not build a program again";
}

}  // namespace
}  // namespace donner::geode
