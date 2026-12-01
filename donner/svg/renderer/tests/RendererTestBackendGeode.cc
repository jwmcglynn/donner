#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string_view>

#include "donner/base/tests/GtestTimeoutBudget.h"
#include "donner/gpu/DeviceLost.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/GeodeGpuWait.h"
#include "donner/svg/renderer/geode/GeodeNativeRoot.h"
#ifdef DONNER_GEODE_WGPU_REFERENCE
#include "donner/svg/renderer/geode/GeodeWgpuAdapterDevice.h"
#endif
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/text/TextTier.h"

namespace donner::svg {

namespace {

struct SharedGeodeBackendState {
  std::shared_ptr<geode::GeodeDevice> device;
  std::unique_ptr<RendererGeode> renderer;
  /// Lost devices replaced so far in this process.
  int replacements = 0;
  /// Whether the message that replacements stopped has been printed.
  bool capReported = false;
};

SharedGeodeBackendState& SharedTestBackendState() {
  static SharedGeodeBackendState state;
  return state;
}

/**
 * Drops the shared device and renderer once the device is lost, at most
 * \ref kMaxSharedGeodeTestDeviceReplacements times per process. A lost device stays lost, so
 * keeping it would fail every later test in the process with an empty snapshot; the test that lost
 * it has already failed, and the next one gets a new device.
 *
 * The cap exists because the device is shared to avoid many device creations in one process (see
 * \ref SharedTestDevice). A defect that loses the device in every case would otherwise create a
 * device per case; past the cap the lost device is kept, so later cases fail fast instead.
 *
 * Called only where a render or a renderer starts, never while a caller still holds the shared
 * renderer.
 */
void ReplaceLostSharedDevice(SharedGeodeBackendState& state) {
  if (!state.device || !state.device->isDeviceLost()) {
    return;
  }
  if (state.replacements >= kMaxSharedGeodeTestDeviceReplacements) {
    if (!state.capReported) {
      state.capReported = true;
      std::fprintf(stderr,
                   "[donner] the shared Geode test device was lost after %d replacements; keeping "
                   "the lost device, so later Geode cases in this process fail\n",
                   kMaxSharedGeodeTestDeviceReplacements);
    }
    return;
  }
  ++state.replacements;
  state.renderer.reset();
  state.device.reset();
}

/// Returns a process-wide shared GeodeDevice, created on first access and again after a loss (see
/// \ref ReplaceLostSharedDevice).
///
/// Sharing a single device across all test-constructed renderers avoids the
/// Mesa llvmpipe (and Intel ANV) hang caused by accumulating hundreds of
/// WebGPU device creations in a single process - the driver state doesn't
/// reclaim cleanly and the process eventually deadlocks. Replacements after a
/// loss are capped for the same reason.
std::shared_ptr<geode::GeodeDevice> SharedTestDevice() {
  SharedGeodeBackendState& state = SharedTestBackendState();
  if (!state.device) {
#ifdef DONNER_GEODE_WGPU_REFERENCE
    // The Linux comparison renders the production context and renderer through the wgpu
    // reference's runtime devices.
    auto d = geode::CreateWgpuReferenceContext();
#else
    auto d = geode::GeodeDevice::CreateHeadless();
#endif
    // Wrap the unique_ptr in a shared_ptr for lifetime sharing.
    state.device = std::shared_ptr<geode::GeodeDevice>(std::move(d));
  }

  return state.device;
}

bool GeodeSupportsFeature(RendererBackendFeature feature) {
  switch (feature) {
    // FilterEffects reports `true`: Geode renders filter effects through
    // `GeodeFilterEngine`, so the resvg_test_suite `filters/*` categories,
    // gated by `requireFeature(FilterEffects)`, run and compare on Geode.
    //
    // Text follows the build's text tier, as on TinySkia. `RendererGeode::drawText` fills each
    // glyph outline with exact coverage, while the resvg references sample coverage on four
    // sub-scanlines per pixel and place each horizontal edge on a quarter-pixel boundary; rows
    // where that difference alone exceeds the pixel budget opt into
    // `withGeodeQuarterPixelEdgeCoverage()` in resvg_test_suite.cc.
    case RendererBackendFeature::FilterEffects: return true;
    case RendererBackendFeature::Text: return IsTextBuiltIn();
    case RendererBackendFeature::TextFull: return IsFullTextBuiltIn();
    case RendererBackendFeature::AsciiSnapshot: return true;
  }

  return false;
}

std::unique_ptr<RendererInterface> GeodeCreateInstance(bool verbose) {
  ReplaceLostSharedDevice(SharedTestBackendState());
  // Callers that want a renderer they own get a fresh one. Now that
  // `GeodeDevice` owns the expensive pipelines (issue #575), this is
  // ~free: the per-instance allocations are just small ECS-side
  // bookkeeping and a handful of wgpu::Texture handles.
  return std::make_unique<RendererGeode>(SharedTestDevice(), verbose);
}

/// Returns a process-wide shared `RendererGeode`. Created on first call,
/// reused for every subsequent render. Sharing eliminates the per-test
/// `RendererGeode` allocation churn that would otherwise accumulate
/// ~2 textures + ~8 buffers per test in wgpu-native's internal tracking -
/// enough to trip the driver's `maxMemoryAllocationCount` on Mesa lavapipe /
/// llvmpipe after a few hundred tests (issue #575). `beginFrame()` fully
/// resets per-frame state, so a shared renderer behaves identically to a
/// fresh one as long as each `draw()` call is self-contained (no carried
/// layer / clip / filter stack), which the image-comparison fixture
/// guarantees. The gtest environment below destroys this renderer before
/// LeakSanitizer performs its process-exit leak check.
RendererGeode& SharedTestRenderer(bool verbose = false) {
  SharedGeodeBackendState& state = SharedTestBackendState();
  ReplaceLostSharedDevice(state);
  if (!state.renderer) {
    state.renderer = std::make_unique<RendererGeode>(SharedTestDevice(), verbose);
  }

  return *state.renderer;
}

void ResetSharedTestBackendState() {
  SharedGeodeBackendState& state = SharedTestBackendState();
  state.renderer.reset();
  state.device.reset();
}

/// \p value as a whole number of seconds from the environment, or null when unset or malformed.
std::optional<std::chrono::milliseconds> SecondsFromEnvironment(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr ? tests::ParsePositiveSeconds(value) : std::nullopt;
}

class GeodeBackendEnvironment : public ::testing::Environment {
public:
  void SetUp() override {
    const char* required = std::getenv("DONNER_REQUIRE_WGPU_REFERENCE");
    if (required == nullptr || std::string_view(required) != "1") {
      return;
    }
    std::shared_ptr<geode::GeodeDevice> device = SharedTestDevice();
    if (device == nullptr) {
      FAIL() << "the resvg wgpu reference could not create its GPU device";
    }
#ifdef DONNER_GEODE_WGPU_REFERENCE
    const geode::GpuBackendKind kind = device->physicalDeviceOwner()->root().capabilities().backend;
    if (kind != geode::GpuBackendKind::External) {
      FAIL() << "the resvg wgpu reference renders through " << geode::GpuBackendKindName(kind)
             << " instead of the wgpu reference's external runtime devices";
    }
#else
    FAIL() << "DONNER_REQUIRE_WGPU_REFERENCE is set, but this binary does not link the wgpu "
              "reference";
#endif

    size_t geodeCases = 0;
    size_t tinyCases = 0;
    const testing::UnitTest* tests = testing::UnitTest::GetInstance();
    for (int suiteIndex = 0; suiteIndex < tests->total_test_suite_count(); ++suiteIndex) {
      const testing::TestSuite* suite = tests->GetTestSuite(suiteIndex);
      for (int caseIndex = 0; caseIndex < suite->total_test_count(); ++caseIndex) {
        const std::string_view name = suite->GetTestInfo(caseIndex)->name();
        geodeCases += name.ends_with("_GeodeGolden") ? 1u : 0u;
        tinyCases += name.ends_with("_TinyGolden") ? 1u : 0u;
      }
    }
    // Registered cases include disabled cases; a corpus change needs explicit review.
    constexpr size_t kReviewedGeodeGoldenCases = 1731;
    if (geodeCases != kReviewedGeodeGoldenCases || tinyCases != geodeCases) {
      FAIL() << "resvg wgpu reference case census changed: GeodeGolden=" << geodeCases
             << ", TinyGolden=" << tinyCases << ", reviewed=" << kReviewedGeodeGoldenCases;
    }
  }

  void TearDown() override {
    ResetSharedTestBackendState();
#ifdef DONNER_GEODE_WGPU_REFERENCE
    // A headless context selects a native backend, so one created anywhere in this binary would
    // compare that backend's pixels instead of the reference's.
    EXPECT_EQ(geode::GeodeDevice::headlessCreationCountForTesting(), 0)
        << "a native headless Geode context was created in the wgpu reference comparison";
#endif
  }
};

[[maybe_unused]] const ::testing::Environment* const geodeBackendEnvironment =
    ::testing::AddGlobalTestEnvironment(new GeodeBackendEnvironment);

/// The stall bound for this process now: `TEST_TIMEOUT` and the per-case budget from the
/// environment (see \ref TestFrameStallBoundFor), and the time since the test run started.
///
/// The per-case budget is read as the watchdog reads it, except for its
/// `--donner_test_timeout_seconds` flag: the watchdog's `main()` removes that flag from `argv`
/// before any test runs and does not publish it, and no test target sets it (only the watchdog's
/// own script tests do). `DONNER_TEST_TIMEOUT_SECONDS`, else the default, is what every target
/// uses.
std::chrono::milliseconds TestFrameStallBound() {
  using std::chrono::milliseconds;
  // gtest records when the run started, after `main()` entry, so this reads slightly less than the
  // watchdog's elapsed time; the reporting margin covers the difference.
  const auto started = std::chrono::system_clock::time_point(
      milliseconds(testing::UnitTest::GetInstance()->start_timestamp()));
  const auto elapsed = std::chrono::duration_cast<milliseconds>(
      std::max(std::chrono::system_clock::now() - started, std::chrono::system_clock::duration{}));
  return TestFrameStallBoundFor(
      TestFrameStallInputs{.testTimeout = SecondsFromEnvironment("TEST_TIMEOUT"),
                           .perCaseBudget = SecondsFromEnvironment("DONNER_TEST_TIMEOUT_SECONDS")
                                                .value_or(tests::kDefaultPerCaseBudget),
                           .elapsed = elapsed});
}

/// Adds a test failure when \p wait shows that \p device is lost, naming the bounded wait that
/// declared it if one did. The cause itself is logged once as `[gpu] Device declared lost: ...`.
void ReportSharedDeviceLoss(const geode::GeodeDevice& device, geode::GpuWaitResult wait) {
  if (wait == geode::GpuWaitResult::Complete) {
    return;
  }
  const gpu::DeviceLossSnapshot loss = gpu::ReadDeviceLossSnapshot(*device.lostState());
  if (wait == geode::GpuWaitResult::TimedOut) {
    ADD_FAILURE() << "the frame's GPU work stopped making progress before it finished (no "
                  << "submission completed for " << loss.timedOutElapsedMs << " ms)";
    return;
  }
  constexpr std::string_view kCause =
      "; the cause is logged above as \"[gpu] Device declared lost\"";
  if (loss.timedOutSite == gpu::DeviceLostWaitSite::None) {
    ADD_FAILURE() << "the shared Geode test device is lost, declared lost without a timed-out wait"
                  << kCause;
  } else {
    ADD_FAILURE() << "the shared Geode test device is lost, declared by a " << loss.timedOutSite
                  << " wait that gave up after " << loss.timedOutElapsedMs << " ms" << kCause;
  }
}

/// Wait for a frame drawn with this backend's shared test device before taking its snapshot.
///
/// The snapshot's deadline is a latency budget that also counts the time spent waiting for the
/// frame's own GPU work. A heavy frame on a slow or busy software rasterizer can take longer than
/// that budget while it is still making progress, and the snapshot would then come back empty even
/// though nothing is wrong. Waiting for the submitted work first, bounded only by lack of progress
/// for \ref TestFrameStallBound, leaves the snapshot budget for the readback itself; a device that
/// really stops is still reported.
void WaitForSubmittedTestFrame() {
  const auto device = SharedTestDevice();
  ASSERT_NE(device, nullptr);
  ReportSharedDeviceLoss(*device, device->waitForQueueIdle(TestFrameStallBound()));
}

RendererBitmap GeodeRender(SVGDocument& document, bool verbose) {
  RendererGeode& renderer = SharedTestRenderer(verbose);
  renderer.setAntialias(true);
  renderer.draw(document);
  WaitForSubmittedTestFrame();
  return renderer.takeSnapshot();
}

RendererBitmap GeodeRenderForAscii(SVGDocument& document) {
  RendererGeode& renderer = SharedTestRenderer();
  renderer.setAntialias(false);
  renderer.draw(document);
  WaitForSubmittedTestFrame();
  return renderer.takeSnapshot();
}

}  // namespace

std::chrono::milliseconds TestFrameStallBoundFor(const TestFrameStallInputs& inputs) {
  using std::chrono::milliseconds;
  milliseconds bound = inputs.perCaseBudget / 2;
  if (inputs.testTimeout) {
    bound = std::min(bound, *inputs.testTimeout / 2);
  }
  bound = std::max(bound, geode::kDefaultGpuWaitTimeout);
  if (inputs.testTimeout) {
    // Applied only while it leaves at least the production bound. Nearer the deadline the
    // production bound applies: a shorter wait would declare a slow frame lost, and the watchdog
    // names the case if the run reaches its deadline.
    const milliseconds deadline = *inputs.testTimeout - tests::WatchdogMargin(*inputs.testTimeout);
    const milliseconds beforeDeadline = deadline - inputs.elapsed - kTestFrameStallReportMargin;
    bound = beforeDeadline >= geode::kDefaultGpuWaitTimeout ? std::min(bound, beforeDeadline)
                                                            : geode::kDefaultGpuWaitTimeout;
  }
  return bound;
}

void MarkSharedGeodeTestDeviceLostForTesting() {
  SharedTestDevice()->markDeviceLost("test-injected loss of the shared Geode test device");
}

const void* SharedGeodeTestDeviceForTesting() {
  return SharedTestBackendState().device.get();
}

int SharedGeodeTestDeviceReplacementsForTesting() {
  return SharedTestBackendState().replacements;
}

void ResetSharedGeodeTestDeviceReplacementsForTesting() {
  SharedGeodeBackendState& state = SharedTestBackendState();
  state.replacements = 0;
  state.capReported = false;
}

void RegisterGeodeBackend() {
  RegisterBackendOps(RendererBackend::Geode,
                     BackendOps{
                         .render = &GeodeRender,
                         .renderForAscii = &GeodeRenderForAscii,
                         .supportsFeature = &GeodeSupportsFeature,
                         .createInstance = &GeodeCreateInstance,
                         .waitForSubmittedFrame = &WaitForSubmittedTestFrame,
                     });
}

}  // namespace donner::svg
