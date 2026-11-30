/// @file
/// Tests for the Geode test backend's shared device: the test that loses it reports the loss, the
/// next render gets a new device and correct pixels, and replacements stop at the per-process cap.

#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"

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

#else

TEST(SharedGeodeTestDeviceTest, RequiresTheGeodeBackend) {
  GTEST_SKIP() << "Requires the Geode backend";
}

#endif

}  // namespace
}  // namespace donner::svg
