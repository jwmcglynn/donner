#pragma once
/// @file
/// Shared headless GeodeDevice test helper with timeout-derived stall/readback budgets,
/// capped lost-device replacement, and GTest teardown cleanup.

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

#include "donner/svg/renderer/geode/GeodeDevice.h"

namespace donner::geode {

/// Inputs to \ref TestFrameStallBoundFor, passed explicitly so the derivation can be unit-tested
/// independently of process environment variables.
struct TestFrameStallInputs {
  /// Bazel's `TEST_TIMEOUT`, or null outside Bazel.
  std::optional<std::chrono::milliseconds> testTimeout;
  /// The per-case watchdog budget: `DONNER_TEST_TIMEOUT_SECONDS`, else its 60-second default.
  std::chrono::milliseconds perCaseBudget;
  /// Time since the test run started.
  std::chrono::milliseconds elapsed;
};

/// Time kept between the end of a frame stall wait and the watchdog deadline, so the stall is
/// reported before the watchdog fires.
inline constexpr std::chrono::milliseconds kTestFrameStallReportMargin = std::chrono::seconds(2);

/// How many times per process a shared Geode test device replaces itself after a loss.
/// Past this cap the lost device is kept, so a defect that loses the device in every case fails
/// fast instead of creating a device per case.
inline constexpr int kMaxSharedGeodeTestDeviceReplacements = 2;

/**
 * Computes how long a test's GPU work may go without completing a submission before declaring a
 * stall, floored at \ref kDefaultGpuWaitTimeout.
 *
 * - `max(kDefaultGpuWaitTimeout, min(testTimeout / 2, perCaseBudget / 2))`;
 * - then at most the time left before the watchdog's whole-run deadline (`testTimeout` less the
 *   watchdog margin, minus `elapsed` and \ref kTestFrameStallReportMargin), while that remains at
 *   least \ref kDefaultGpuWaitTimeout.
 *
 * @param inputs The test timeout, per-case budget, and elapsed time.
 */
std::chrono::milliseconds TestFrameStallBoundFor(const TestFrameStallInputs& inputs);

/// Computes the current process's test frame stall bound from `TEST_TIMEOUT`,
/// `DONNER_TEST_TIMEOUT_SECONDS`, and elapsed GTest wall time.
std::chrono::milliseconds TestFrameStallBound();

/// Configures a test `GeodeDevice`'s default queue-idle stall bound and snapshot readback budget
/// from \ref TestFrameStallBound().
/// @param device Device to configure.
void ConfigureTestGeodeDeviceBudgets(GeodeDevice& device);

/// Applies \ref ConfigureTestGeodeDeviceBudgets to a device a test created for itself, such as a
/// sibling context or a context over a selected root.
/// @param device Device to configure, or null when creation failed.
/// @return \p device.
std::unique_ptr<GeodeDevice> WithTestBudgets(std::unique_ptr<GeodeDevice> device);

/// Creates a headless device of the test's own, with the budgets a test needs on a loaded host.
/// Tests that do not need their own device use \ref AcquireSharedGeodeTestDevice. Tests of the
/// production bounds call \ref GeodeDevice::CreateHeadless.
/// @param textureFormat Render-target format.
/// @return The device, or null when this host has no usable GPU.
std::unique_ptr<GeodeDevice> CreateTestGeodeDevice(
    gpu::TextureFormat textureFormat = gpu::TextureFormat::RGBA8Unorm);

/**
 * Manages a shared `GeodeDevice` for tests:
 * - Creates the device lazily on first access and configures its test stall/readback budgets.
 * - Replaces a lost device (`isDeviceLost()`) up to \ref kMaxSharedGeodeTestDeviceReplacements
 *   times per holder; past the cap, keeps the lost device and logs the cap once so later tests
 *   fail fast.
 */
class SharedGeodeTestDevice {
public:
  using Factory = std::function<std::unique_ptr<GeodeDevice>()>;

  /// Constructs a holder using `GeodeDevice::CreateHeadless()` as its factory.
  SharedGeodeTestDevice();

  /// Constructs a holder using a custom factory (for example the wgpu reference context or a test
  /// double).
  /// @param factory Factory invoked when creating a new device.
  explicit SharedGeodeTestDevice(Factory factory);

  /// Returns a healthy shared device, creating one on first call or replacing a lost one (within
  /// \ref kMaxSharedGeodeTestDeviceReplacements). Refreshes test stall/readback budgets on each
  /// acquire.
  std::shared_ptr<GeodeDevice> acquire();

  /// Returns the currently cached device without replacing a lost one, creating one if none exists
  /// yet. Used by callers that need to inspect or report loss on the active device before the next
  /// test replaces it.
  std::shared_ptr<GeodeDevice> current();

  /// Drops the cached device if it is lost and replacements remain below
  /// \ref kMaxSharedGeodeTestDeviceReplacements.
  /// @return True when a lost device was dropped, so callers with dependent state (such as a
  ///   cached renderer) can drop it too.
  bool replaceIfLost();

  /// Drops the cached device without altering the replacement counter.
  void reset();

  /// Raw pointer to the currently cached device (for identity checks), or null.
  [[nodiscard]] const void* currentDeviceForTesting() const { return device_.get(); }

  /// Number of lost devices replaced so far.
  [[nodiscard]] int replacementsForTesting() const { return replacements_; }

  /// Resets the replacement counter and cap-reported flag (for tests exercising the cap).
  void resetReplacementsForTesting();

private:
  Factory factory_;
  std::shared_ptr<GeodeDevice> device_;
  int replacements_ = 0;
  bool capReported_ = false;
};

/// Returns the process-wide default shared headless `GeodeDevice` with timeout-derived stall and
/// readback budgets, capped lost-device replacement, and GTest global-environment teardown.
std::shared_ptr<GeodeDevice> AcquireSharedGeodeTestDevice();

}  // namespace donner::geode
