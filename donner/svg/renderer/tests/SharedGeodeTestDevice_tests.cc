/// @file
/// Tests for the Geode test backend's shared device: the test that loses it reports the loss, the
/// next render gets a new device and correct pixels, and replacements stop at the per-process cap;
/// and for the frame stall bound, which is never shorter than the production bound.

#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/GtestTimeoutBudget.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#ifdef DONNER_GEODE_BACKEND_AVAILABLE
#include "donner/svg/renderer/geode/GeodeGpuWait.h"
#include "donner/svg/renderer/geode/tests/SharedGeodeTestDevice.h"
#endif

namespace donner::svg {
namespace {

#ifdef DONNER_GEODE_BACKEND_AVAILABLE

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;
using testing::Eq;
using testing::IsFalse;
using testing::IsTrue;
using testing::Ne;

constexpr std::string_view kScene = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
    <rect width="16" height="16" fill="white"/>
    <rect x="4" y="4" width="8" height="8" fill="#c03020"/>
  </svg>)svg";

SVGDocument Scene() {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kScene, warnings);
  EXPECT_THAT(parsed.hasError(), IsFalse());
  return std::move(parsed.result());
}

/// Each test starts with replacements available and a working shared device, and leaves the
/// process that way, so the order of the tests does not matter.
class SharedGeodeTestDeviceTest : public testing::Test {
protected:
  void SetUp() override { ResetSharedGeodeTestDeviceReplacementsForTesting(); }

  void TearDown() override {
    ResetSharedGeodeTestDeviceReplacementsForTesting();
    SVGDocument document = Scene();
    EXPECT_THAT(RenderDocumentWithBackend(document, RendererBackend::Geode).empty(), IsFalse())
        << "the next test must find a working shared device";
  }
};

TEST_F(SharedGeodeTestDeviceTest, TheLosingWaitReportsTheLossAndTheNextRenderGetsANewDevice) {
  SVGDocument document = Scene();
  const RendererBitmap before = RenderDocumentWithBackend(document, RendererBackend::Geode);
  ASSERT_THAT(before.empty(), IsFalse());

  // A renderer over the shared device keeps that device alive, so its address cannot be reused
  // by the replacement.
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(RendererBackend::Geode);
  const void* lostDevice = SharedGeodeTestDeviceForTesting();
  ASSERT_THAT(lostDevice, Ne(nullptr));
  MarkSharedGeodeTestDeviceLostForTesting();
  renderer->draw(document);
  RendererBitmap lostFrame;
  EXPECT_NONFATAL_FAILURE(lostFrame = SnapshotActiveFrame(*renderer),
                          "the shared Geode test device is lost");
  EXPECT_THAT(lostFrame.empty(), IsTrue());

  const RendererBitmap after = RenderDocumentWithBackend(document, RendererBackend::Geode);
  EXPECT_THAT(SharedGeodeTestDeviceForTesting(), Ne(lostDevice));
  EXPECT_THAT(SharedGeodeTestDeviceReplacementsForTesting(), Eq(1));
  ASSERT_THAT(after.empty(), IsFalse());
  CompareBitmapToBitmap(after, before, "shared_geode_device_after_replacement",
                        PixelmatchIdentityParams());
}

TEST_F(SharedGeodeTestDeviceTest, ReplacementsStopAtTheCapAndLaterRendersFail) {
  SVGDocument document = Scene();
  const RendererBitmap before = RenderDocumentWithBackend(document, RendererBackend::Geode);
  ASSERT_THAT(before.empty(), IsFalse());

  for (int i = 0; i < kMaxSharedGeodeTestDeviceReplacements; ++i) {
    SCOPED_TRACE(i);
    MarkSharedGeodeTestDeviceLostForTesting();
    const RendererBitmap replaced = RenderDocumentWithBackend(document, RendererBackend::Geode);
    EXPECT_THAT(SharedGeodeTestDeviceReplacementsForTesting(), Eq(i + 1));
    ASSERT_THAT(replaced.empty(), IsFalse());
    CompareBitmapToBitmap(replaced, before, "shared_geode_device_within_cap",
                          PixelmatchIdentityParams());
  }

  // One loss past the cap: the lost device is kept, every later render reports the loss and
  // returns no pixels, and the cap is announced once.
  MarkSharedGeodeTestDeviceLostForTesting();
  const void* keptDevice = SharedGeodeTestDeviceForTesting();
  testing::internal::CaptureStderr();
  for (int i = 0; i < 2; ++i) {
    SCOPED_TRACE(i);
    RendererBitmap frame;
    EXPECT_NONFATAL_FAILURE(frame = RenderDocumentWithBackend(document, RendererBackend::Geode),
                            "the shared Geode test device is lost");
    EXPECT_THAT(frame.empty(), IsTrue());
  }
  const std::string log = testing::internal::GetCapturedStderr();
  EXPECT_THAT(SharedGeodeTestDeviceForTesting(), Eq(keptDevice));
  EXPECT_THAT(SharedGeodeTestDeviceReplacementsForTesting(),
              Eq(kMaxSharedGeodeTestDeviceReplacements));
  const std::string capMessage = "the shared Geode test device was lost after";
  const size_t first = log.find(capMessage);
  EXPECT_THAT(first, Ne(std::string::npos)) << log;
  EXPECT_THAT(log.find(capMessage, first + 1), Eq(std::string::npos))
      << "the cap is reported once:\n"
      << log;
}

TEST_F(SharedGeodeTestDeviceTest, HelperConfiguresBudgetsAndReplacesLostDevice) {
  geode::SharedGeodeTestDevice holder;
  const std::shared_ptr<geode::GeodeDevice> first = holder.acquire();
  ASSERT_THAT(first, Ne(nullptr));
  EXPECT_GE(first->defaultQueueIdleStallBound(), geode::kDefaultGpuWaitTimeout);
  EXPECT_GE(first->snapshotReadbackBudgetForTesting(), geode::kReadbackMapTimeout);
  EXPECT_GE(first->snapshotReadbackBudgetForTesting(), first->defaultQueueIdleStallBound());
  EXPECT_EQ(holder.acquire(), first);

  first->markDeviceLost("test-injected loss 1");
  const std::shared_ptr<geode::GeodeDevice> second = holder.acquire();
  ASSERT_THAT(second, Ne(nullptr));
  EXPECT_NE(second, first);
  EXPECT_FALSE(second->isDeviceLost());
  EXPECT_EQ(holder.replacementsForTesting(), 1);

  second->markDeviceLost("test-injected loss 2");
  const std::shared_ptr<geode::GeodeDevice> third = holder.acquire();
  ASSERT_THAT(third, Ne(nullptr));
  EXPECT_NE(third, second);
  EXPECT_FALSE(third->isDeviceLost());
  EXPECT_EQ(holder.replacementsForTesting(), geode::kMaxSharedGeodeTestDeviceReplacements);

  // Past the cap: the lost device is kept rather than recreating again.
  third->markDeviceLost("test-injected loss past cap");
  const std::shared_ptr<geode::GeodeDevice> kept = holder.acquire();
  EXPECT_EQ(kept, third);
  EXPECT_TRUE(kept->isDeviceLost());
  EXPECT_EQ(holder.replacementsForTesting(), geode::kMaxSharedGeodeTestDeviceReplacements);

  holder.reset();
}

using std::chrono::milliseconds;
using std::chrono::seconds;

milliseconds StallBound(std::optional<milliseconds> testTimeout, milliseconds perCaseBudget,
                        milliseconds elapsed) {
  return TestFrameStallBoundFor(TestFrameStallInputs{
      .testTimeout = testTimeout, .perCaseBudget = perCaseBudget, .elapsed = elapsed});
}

TEST(TestFrameStallBoundTest, IsNeverShorterThanTheProductionBoundAndStaysWithinItsCaps) {
  const milliseconds production = geode::kDefaultGpuWaitTimeout;
  const std::optional<milliseconds> timeouts[] = {
      std::nullopt, seconds(1),  seconds(4),  seconds(8),   seconds(9),
      seconds(10),  seconds(12), seconds(60), seconds(300), seconds(900)};
  const milliseconds budgets[] = {seconds(1),  seconds(4),  seconds(8),   seconds(9),
                                  seconds(10), seconds(60), seconds(300), seconds(3600)};
  int checked = 0;
  for (const std::optional<milliseconds> timeout : timeouts) {
    for (const milliseconds budget : budgets) {
      const milliseconds end = timeout.value_or(seconds(120)) + seconds(5);
      for (milliseconds elapsed{0}; elapsed <= end; elapsed += milliseconds(250)) {
        SCOPED_TRACE(testing::Message()
                     << "timeout=" << (timeout ? timeout->count() : -1)
                     << "ms budget=" << budget.count() << "ms elapsed=" << elapsed.count() << "ms");
        const milliseconds bound = StallBound(timeout, budget, elapsed);
        ASSERT_GE(bound, production);
        const milliseconds cap =
            std::max(production, std::min(budget / 2, timeout.value_or(budget) / 2));
        ASSERT_LE(bound, cap);
        if (timeout) {
          const milliseconds beforeDeadline =
              *timeout - tests::WatchdogMargin(*timeout) - elapsed - kTestFrameStallReportMargin;
          if (beforeDeadline >= production) {
            ASSERT_LE(bound, beforeDeadline) << "the stall is reported before the watchdog fires";
          } else {
            ASSERT_EQ(bound, production) << "near the deadline the production bound applies";
          }
        }
        ++checked;
      }
    }
  }
  EXPECT_GT(checked, 10000);
}

TEST(TestFrameStallBoundTest, KeepsTheProductionBoundWhereAShorterWaitWouldDeclareASlowFrameLost) {
  const milliseconds production = geode::kDefaultGpuWaitTimeout;
  // Six seconds left before the deadline of a 60-second test (55 s from `main()`): a frame 4.5 s
  // between submissions still passes.
  EXPECT_EQ(StallBound(seconds(60), seconds(60), seconds(49)), production);
  // A test timeout under 10 seconds.
  EXPECT_EQ(StallBound(seconds(8), seconds(60), seconds(0)), production);
  // A per-case budget under 10 seconds.
  EXPECT_EQ(StallBound(seconds(60), seconds(8), seconds(0)), production);
}

TEST(TestGeodeDeviceTest, OnlyDevicesMadeForTestsTakeTheTestBounds) {
  const std::unique_ptr<geode::GeodeDevice> production = geode::GeodeDevice::CreateHeadless();
  ASSERT_THAT(production, testing::NotNull());
  EXPECT_THAT(production->defaultQueueIdleStallBound(), Eq(geode::kDefaultGpuWaitTimeout));
  EXPECT_THAT(production->snapshotReadbackBudgetForTesting(), Eq(geode::kReadbackMapTimeout));

  // The bound for tests shrinks as the run nears its timeout, so the devices are compared with the
  // bound just before and just after them, not with a fixed number of seconds.
  const milliseconds before = geode::TestFrameStallBound();
  const std::unique_ptr<geode::GeodeDevice> device = geode::CreateTestGeodeDevice();
  ASSERT_THAT(device, testing::NotNull());
  const std::unique_ptr<geode::GeodeDevice> sibling =
      geode::WithTestBudgets(geode::GeodeDevice::CreateOverPhysicalDeviceOwner(
          device->physicalDeviceOwner(), device->textureFormat()));
  ASSERT_THAT(sibling, testing::NotNull());
  const milliseconds after = geode::TestFrameStallBound();
  for (const geode::GeodeDevice* configured : {device.get(), sibling.get()}) {
    const milliseconds stallBound = configured->defaultQueueIdleStallBound();
    EXPECT_THAT(stallBound, testing::AllOf(testing::Ge(after), testing::Le(before)));
    EXPECT_THAT(configured->snapshotReadbackBudgetForTesting(),
                Eq(std::max<milliseconds>(geode::kReadbackMapTimeout, stallBound)));
  }
  EXPECT_THAT(geode::WithTestBudgets(nullptr), testing::IsNull());
}

TEST(TestFrameStallBoundTest, WaitsLongerThanProductionWhereTheTestHasTime) {
  // Half the per-case default at the start of a small or a long test.
  EXPECT_EQ(StallBound(seconds(60), seconds(60), seconds(0)), seconds(30));
  EXPECT_EQ(StallBound(seconds(900), seconds(60), seconds(0)), seconds(30));
  // Outside Bazel, half the per-case budget.
  EXPECT_EQ(StallBound(std::nullopt, seconds(300), seconds(0)), seconds(150));
  // Late in a long shard: deadline 895 s, 880 s elapsed, 2 s margin.
  EXPECT_EQ(StallBound(seconds(900), seconds(300), seconds(880)), seconds(13));
}

#else

TEST(SharedGeodeTestDeviceTest, RequiresTheGeodeBackend) {
  GTEST_SKIP() << "Requires the Geode backend";
}

#endif

}  // namespace
}  // namespace donner::svg
