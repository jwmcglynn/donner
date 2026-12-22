/// @file
/// Fixed-region Geode Gaussian-blur cost as standard deviation grows.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/tests/SharedGeodeTestDevice.h"

namespace donner::svg {
namespace {

constexpr int kRegionSize = 256;
constexpr int kWarmupFrames = 3;
constexpr int kMeasuredFrames = 9;
constexpr std::array<int, 6> kSigmas = {2, 4, 8, 16, 24, 41};

std::string BlurSource(int sigma) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256"
    viewBox="0 0 256 256">
    <defs><filter id="blur" x="0" y="0" width="256" height="256"
      filterUnits="userSpaceOnUse" color-interpolation-filters="sRGB">
      <feGaussianBlur stdDeviation=")svg" +
         std::to_string(sigma) +
         R"svg(" edgeMode="none"/>
    </filter></defs>
    <rect id="source" x="96" y="96" width="64" height="64" fill="#d04080"
      filter="url(#blur)"/>
  </svg>)svg";
}

struct WallclockStats {
  double medianMs = 0.0;
  double minimumMs = 0.0;
  double maximumMs = 0.0;
};

WallclockStats Summarize(std::vector<double> samples) {
  std::ranges::sort(samples);
  return WallclockStats{.medianMs = samples[samples.size() / 2],
                        .minimumMs = samples.front(),
                        .maximumMs = samples.back()};
}

TEST(GeodeLargeBlurWallclockTest, FixedRegionCostVsSigma) {
  std::shared_ptr<geode::GeodeDevice> device = geode::CreateTestGeodeDevice();
  ASSERT_THAT(device, testing::NotNull());
  RendererGeode renderer(device);
  (void)device->consumeReadbackStats();

  for (const int sigma : kSigmas) {
    SCOPED_TRACE(testing::Message() << "sigma=" << sigma);
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(BlurSource(sigma), warnings);
    ASSERT_THAT(parsed.hasError(), testing::IsFalse()) << parsed.error().reason;
    SVGDocument document = std::move(parsed.result());
    std::optional<SVGElement> source = document.querySelector("#source");
    ASSERT_THAT(source, testing::Ne(std::nullopt));

    std::vector<double> samples;
    samples.reserve(kMeasuredFrames);
    for (int frame = 0; frame < kWarmupFrames + kMeasuredFrames; ++frame) {
      source->setAttribute("fill", (frame & 1) != 0 ? "#d04080" : "#40a0d0");
      const auto start = std::chrono::steady_clock::now();
      renderer.draw(document);
      ASSERT_THAT(renderer.waitForSubmittedWork(), testing::Eq(geode::GpuWaitResult::Complete));
      const double elapsedMs =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
              .count();
      ASSERT_THAT(renderer.resourceStats().filterExecutions, testing::Eq(1u));
      ASSERT_THAT(renderer.resourceStats().surfacePeakBytes, testing::Gt(0u));
      ASSERT_THAT(device->consumeReadbackStats().count, testing::Eq(0))
          << "the timed blur path must remain GPU-resident";
      if (frame >= kWarmupFrames) {
        samples.push_back(elapsedMs);
      }
    }

    const WallclockStats stats = Summarize(std::move(samples));
    std::fprintf(stderr,
                 "[GeodeLargeBlur] region=%dx%d sigma=%d median=%.3fms min=%.3fms max=%.3fms\n",
                 kRegionSize, kRegionSize, sigma, stats.medianMs, stats.minimumMs, stats.maximumMs);
    RecordProperty("sigma_" + std::to_string(sigma) + "_median_ms", std::to_string(stats.medianMs));
  }
}

}  // namespace
}  // namespace donner::svg
