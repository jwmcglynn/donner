#include "donner/svg/renderer/geode/tests/SharedGeodeTestDevice.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

#include "donner/base/tests/GtestTimeoutBudget.h"
#include "donner/svg/renderer/geode/GeodeGpuWait.h"

namespace donner::geode {

namespace {

/// Returns \p name parsed as a positive whole number of seconds from the environment, or null when
/// unset or malformed.
std::optional<std::chrono::milliseconds> SecondsFromEnvironment(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr ? tests::ParsePositiveSeconds(value) : std::nullopt;
}

SharedGeodeTestDevice& DefaultSharedGeodeTestDevice() {
  static SharedGeodeTestDevice holder;
  return holder;
}

/// Releases the process-wide shared headless device before LeakSanitizer runs its exit check.
class SharedGeodeTestDeviceEnvironment final : public ::testing::Environment {
public:
  void TearDown() override { DefaultSharedGeodeTestDevice().reset(); }
};

[[maybe_unused]] const ::testing::Environment* const kSharedGeodeTestDeviceEnvironment =
    ::testing::AddGlobalTestEnvironment(new SharedGeodeTestDeviceEnvironment);

}  // namespace

std::chrono::milliseconds TestFrameStallBoundFor(const TestFrameStallInputs& inputs) {
  using std::chrono::milliseconds;
  milliseconds bound = inputs.perCaseBudget / 2;
  if (inputs.testTimeout) {
    bound = std::min(bound, *inputs.testTimeout / 2);
  }
  bound = std::max(bound, kDefaultGpuWaitTimeout);
  if (inputs.testTimeout) {
    // Applied only while it leaves at least the production bound. Nearer the deadline the
    // production bound applies: a shorter wait would declare a slow frame lost, and the watchdog
    // names the case if the run reaches its deadline.
    const milliseconds deadline = *inputs.testTimeout - tests::WatchdogMargin(*inputs.testTimeout);
    const milliseconds beforeDeadline = deadline - inputs.elapsed - kTestFrameStallReportMargin;
    bound = beforeDeadline >= kDefaultGpuWaitTimeout ? std::min(bound, beforeDeadline)
                                                     : kDefaultGpuWaitTimeout;
  }
  return bound;
}

std::chrono::milliseconds TestFrameStallBound() {
  using std::chrono::milliseconds;
  const testing::UnitTest* unitTest = testing::UnitTest::GetInstance();
  milliseconds elapsed{0};
  if (unitTest != nullptr && unitTest->start_timestamp() > 0) {
    const auto started =
        std::chrono::system_clock::time_point(milliseconds(unitTest->start_timestamp()));
    elapsed = std::chrono::duration_cast<milliseconds>(std::max(
        std::chrono::system_clock::now() - started, std::chrono::system_clock::duration{}));
  }
  return TestFrameStallBoundFor(
      TestFrameStallInputs{.testTimeout = SecondsFromEnvironment("TEST_TIMEOUT"),
                           .perCaseBudget = SecondsFromEnvironment("DONNER_TEST_TIMEOUT_SECONDS")
                                                .value_or(tests::kDefaultPerCaseBudget),
                           .elapsed = elapsed});
}

void ConfigureTestGeodeDeviceBudgets(GeodeDevice& device) {
  const std::chrono::milliseconds stallBound = TestFrameStallBound();
  device.setDefaultQueueIdleStallBoundForTesting(stallBound);
  device.setSnapshotReadbackBudgetForTesting(std::max(kReadbackMapTimeout, stallBound));
}

std::unique_ptr<GeodeDevice> WithTestBudgets(std::unique_ptr<GeodeDevice> device) {
  if (device != nullptr) {
    ConfigureTestGeodeDeviceBudgets(*device);
  }
  return device;
}

std::unique_ptr<GeodeDevice> CreateTestGeodeDevice(gpu::TextureFormat textureFormat) {
  return WithTestBudgets(GeodeDevice::CreateHeadless(textureFormat));
}

SharedGeodeTestDevice::SharedGeodeTestDevice()
    : SharedGeodeTestDevice([] { return GeodeDevice::CreateHeadless(); }) {}

SharedGeodeTestDevice::SharedGeodeTestDevice(Factory factory) : factory_(std::move(factory)) {}

bool SharedGeodeTestDevice::replaceIfLost() {
  if (!device_ || !device_->isDeviceLost()) {
    return false;
  }
  if (replacements_ >= kMaxSharedGeodeTestDeviceReplacements) {
    if (!capReported_) {
      capReported_ = true;
      std::fprintf(stderr,
                   "[donner] the shared Geode test device was lost after %d replacements; keeping "
                   "the lost device, so later Geode cases in this process fail\n",
                   kMaxSharedGeodeTestDeviceReplacements);
    }
    return false;
  }
  ++replacements_;
  device_.reset();
  return true;
}

std::shared_ptr<GeodeDevice> SharedGeodeTestDevice::acquire() {
  replaceIfLost();
  if (!device_ && factory_) {
    device_ = std::shared_ptr<GeodeDevice>(factory_());
  }
  if (device_ && !device_->isDeviceLost()) {
    ConfigureTestGeodeDeviceBudgets(*device_);
  }
  return device_;
}

std::shared_ptr<GeodeDevice> SharedGeodeTestDevice::current() {
  if (!device_ && factory_) {
    device_ = std::shared_ptr<GeodeDevice>(factory_());
    if (device_ && !device_->isDeviceLost()) {
      ConfigureTestGeodeDeviceBudgets(*device_);
    }
  }
  return device_;
}

void SharedGeodeTestDevice::reset() {
  device_.reset();
}

void SharedGeodeTestDevice::resetReplacementsForTesting() {
  replacements_ = 0;
  capReported_ = false;
}

std::shared_ptr<GeodeDevice> AcquireSharedGeodeTestDevice() {
  return DefaultSharedGeodeTestDevice().acquire();
}

}  // namespace donner::geode
