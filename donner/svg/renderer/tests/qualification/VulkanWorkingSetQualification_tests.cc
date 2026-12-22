/// @file
/// Explicit manual reproduction for a long overlapped native Vulkan splash workload.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Vector2.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/gpu/vulkan/VulkanDevice.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/tests/SharedGeodeTestDevice.h"
#include "donner/svg/renderer/tests/qualification/WorkingSetDrainVerdict.h"

namespace donner::svg::tests {
namespace {

using testing::Eq;

constexpr std::string_view kQualificationOptIn = "I_UNDERSTAND_THIS_CAN_RESET_THE_SELECTED_GPU";

bool ExactEnvironmentValue(const char* name, std::string_view expected) {
  const char* value = std::getenv(name);
  return value != nullptr && std::string_view(value) == expected;
}

std::optional<std::string_view> QualificationPreconditionFailure() {
  if (!ExactEnvironmentValue("DONNER_RUN_VULKAN_WORKING_SET_QUALIFICATION", kQualificationOptIn)) {
    return "missing exact destructive-workload opt-in";
  }
  if (!ExactEnvironmentValue("DONNER_GPU_BACKEND", "vulkan")) {
    return "native Vulkan backend was not explicitly selected";
  }
  if (!ExactEnvironmentValue("DONNER_REQUIRE_HARDWARE_GPU", "1")) {
    return "hardware-only adapter selection was not explicitly required";
  }
  return std::nullopt;
}

std::string ReadRunfile(std::string_view path) {
  std::ifstream input(Runfiles::instance().Rlocation(std::string(path)));
  std::ostringstream contents;
  contents << input.rdbuf();
  return contents.str();
}

std::string SplashZoom8Source(std::string splash) {
  constexpr std::string_view kNaturalViewBox = R"(viewBox="0 0 892 512")";
  const std::size_t offset = splash.find(kNaturalViewBox);
  if (offset == std::string::npos) {
    return {};
  }
  splash.replace(offset, kNaturalViewBox.size(), R"(viewBox="379.25 318 111.5 64")");
  return splash;
}

std::optional<SVGDocument> ParseSplash() {
  const std::string source = SplashZoom8Source(ReadRunfile("donner_splash.svg"));
  if (source.empty()) {
    return std::nullopt;
  }
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    return std::nullopt;
  }
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(1784, 1024);
  return document;
}

WorkingSetDrainObservation DrainObservation(RendererGeode& renderer, geode::GeodeDevice& device,
                                            std::uint64_t phaseStartSerial,
                                            std::uint64_t phaseEndSerial) {
  const RendererBitmap snapshot = renderer.takeSnapshot();
  const std::uint64_t submitted = device.runtimeDevice().lastSubmittedSerial();
  const geode::GpuWaitResult waited = device.waitForQueueIdle();
  const auto& vulkan = static_cast<const gpu::vulkan::VulkanDevice&>(device.runtimeDevice());
  const std::string backendError = vulkan.lastErrorForTest();
  const std::uint64_t completed = device.runtimeDevice().completedSerial();
  return WorkingSetDrainObservation{
      .snapshotSucceeded = !snapshot.empty(),
      .wait = waited,
      .phaseStartSerial = phaseStartSerial,
      .phaseEndSerial = phaseEndSerial,
      .submittedSerial = submitted,
      .completedSerial = completed,
      .rendererLost = renderer.deviceLost(),
      .deviceLost = device.isDeviceLost(),
      .backendError = backendError,
      .postCleanupProgress = vulkan.queueProgressDiagnosticForTest(),
  };
}

void ExpectHealthyDrain(const WorkingSetDrainObservation& observation, std::string_view phase,
                        int frame) {
  std::cout << "DONNER_VULKAN_WORKING_SET phase=" << phase << " frame=" << frame
            << " phase_start=" << observation.phaseStartSerial
            << " phase_end=" << observation.phaseEndSerial
            << " submitted=" << observation.submittedSerial
            << " completed=" << observation.completedSerial << " backend_error=["
            << observation.backendError << "] post_cleanup=[" << observation.postCleanupProgress
            << "]\n";
  EXPECT_THAT(EvaluateWorkingSetDrain(observation), Eq(WorkingSetDrainVerdict::Healthy))
      << "phase=" << phase << " frame=" << frame << " snapshot=" << observation.snapshotSucceeded
      << " wait=" << observation.wait << " phase_start=" << observation.phaseStartSerial
      << " phase_end=" << observation.phaseEndSerial << " submitted=" << observation.submittedSerial
      << " completed=" << observation.completedSerial
      << " renderer_lost=" << observation.rendererLost << " device_lost=" << observation.deviceLost
      << " backend_error=[" << observation.backendError << "] post_cleanup=["
      << observation.postCleanupProgress << "]";
}

TEST(VulkanWorkingSetQualificationTest, SplashZoom8Dpr2OverlappedThenSerialized) {
  const std::optional<std::string_view> preconditionFailure = QualificationPreconditionFailure();
  ASSERT_THAT(preconditionFailure, Eq(std::nullopt))
      << preconditionFailure.value_or("qualification precondition failed");

  std::shared_ptr<geode::GeodeDevice> device = geode::CreateTestGeodeDevice();
  ASSERT_THAT(device, testing::NotNull());
  ASSERT_THAT(device->isVulkan(), testing::IsTrue());
  std::optional<SVGDocument> document = ParseSplash();
  ASSERT_THAT(document, testing::Optional(testing::_));
  RendererGeode renderer(device);

  const std::uint64_t overlappedStart = device->runtimeDevice().lastSubmittedSerial();
  for (int frame = 0; frame < 64; ++frame) {
    renderer.draw(*document);
    ASSERT_THAT(renderer.deviceLost(), testing::IsFalse()) << "overlapped frame=" << frame;
    ASSERT_THAT(device->isDeviceLost(), testing::IsFalse()) << "overlapped frame=" << frame;
  }
  const std::uint64_t overlappedEnd = device->runtimeDevice().lastSubmittedSerial();
  const WorkingSetDrainObservation overlapped =
      DrainObservation(renderer, *device, overlappedStart, overlappedEnd);
  ASSERT_NO_FATAL_FAILURE(ExpectHealthyDrain(overlapped, "overlapped", 64));
  ASSERT_THAT(EvaluateWorkingSetDrain(overlapped), Eq(WorkingSetDrainVerdict::Healthy));

  for (int frame = 64; frame < 80; ++frame) {
    const std::uint64_t serializedStart = device->runtimeDevice().lastSubmittedSerial();
    renderer.draw(*document);
    const std::uint64_t serializedEnd = device->runtimeDevice().lastSubmittedSerial();
    const WorkingSetDrainObservation serialized =
        DrainObservation(renderer, *device, serializedStart, serializedEnd);
    ASSERT_NO_FATAL_FAILURE(ExpectHealthyDrain(serialized, "serialized", frame));
    ASSERT_THAT(EvaluateWorkingSetDrain(serialized), Eq(WorkingSetDrainVerdict::Healthy));
  }
}

}  // namespace
}  // namespace donner::svg::tests
