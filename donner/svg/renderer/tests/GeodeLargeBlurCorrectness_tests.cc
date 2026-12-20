/// @file
/// Deterministic work-accounting controls for the Geode large-blur benchmark.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include "donner/svg/components/filter/FilterGraph.h"

namespace donner::svg::components {
namespace {

constexpr std::uint64_t kRegionPixels = 256u * 256u;
constexpr std::array<int, 6> kSigmas = {2, 4, 8, 16, 24, 41};

FilterGraph BlurGraph(double sigmaX, double sigmaY) {
  FilterGraph graph;
  graph.colorInterpolationFilters = ColorInterpolationFilters::SRGB;
  FilterNode node;
  node.primitive = filter_primitive::GaussianBlur{
      .stdDeviationX = sigmaX,
      .stdDeviationY = sigmaY,
      .edgeMode = filter_primitive::GaussianBlur::EdgeMode::None,
  };
  graph.nodes.push_back(std::move(node));
  return graph;
}

FilterGraph BlurGraph(double sigma) {
  return BlurGraph(sigma, sigma);
}

FilterGraph ComposedBlurGraph(double sigma, bool blurFirst) {
  FilterGraph graph = BlurGraph(sigma);
  FilterNode offset;
  offset.primitive = filter_primitive::Offset{.dx = 1.0};
  if (blurFirst) {
    graph.nodes.push_back(std::move(offset));
  } else {
    graph.nodes.insert(graph.nodes.begin(), std::move(offset));
  }
  return graph;
}

TEST(GeodeLargeBlurCorrectnessTest, FixedRegionWorkTracksRunningSumCost) {
  const auto measureGraph = [](const FilterGraph& graph, std::uint64_t pixels,
                               std::optional<Vector2i> dimensions) {
    std::uint64_t work = 0;
    std::uint64_t bytes = 0;
    EXPECT_THAT(FilterGraphExecutionCost(graph, pixels, FilterMemoryModel::GpuAllNodes, work, bytes,
                                         UINT64_MAX, 1, std::nullopt, dimensions),
                testing::IsTrue());
    EXPECT_THAT(bytes, testing::Gt(0u));
    return work;
  };
  const auto measure = [&](double sigma, std::optional<Vector2i> dimensions) {
    return measureGraph(BlurGraph(sigma), kRegionPixels, dimensions);
  };

  const std::uint64_t fixedRegionWork = measure(kSigmas.front(), Vector2i(256, 256));
  for (const int sigma : kSigmas) {
    SCOPED_TRACE(testing::Message() << "sigma=" << sigma);
    EXPECT_THAT(measure(sigma, Vector2i(256, 256)), testing::Eq(fixedRegionWork));
  }
  EXPECT_THAT(GpuBlurAxisLineLoads(41.0, /*transparentEdge=*/true, 256), testing::Eq(2296u));
  EXPECT_THAT(measure(0.0, Vector2i(256, 256)), testing::Lt(fixedRegionWork));
  EXPECT_THAT(measure(-5.0, Vector2i(256, 256)), testing::Eq(measure(0.0, Vector2i(256, 256))));
  EXPECT_THAT(measure(std::numeric_limits<double>::quiet_NaN(), Vector2i(256, 256)),
              testing::Eq(measure(0.0, Vector2i(256, 256))));
  EXPECT_THAT(measure(41.0, std::nullopt), testing::Gt(measure(4.0, std::nullopt)))
      << "unknown raster dimensions retain the conservative tap bound";
  for (const bool blurFirst : {false, true}) {
    SCOPED_TRACE(blurFirst ? "blur feeds a later primitive" : "blur ends a composed graph");
    const FilterGraph composed = ComposedBlurGraph(41.0, blurFirst);
    const auto cost = measureGraph(composed, kRegionPixels, Vector2i(256, 256));
    EXPECT_THAT(cost, testing::Eq(measureGraph(ComposedBlurGraph(16.0, blurFirst), kRegionPixels,
                                               Vector2i(256, 256))));
    EXPECT_THAT(cost, testing::Lt(measureGraph(composed, kRegionPixels, std::nullopt)))
        << "dimension-aware sums also bound blur work inside a composed graph";
  }

  // A transfer on either side can make fixed-point rounding observable. The graph must
  // budget the direct shader even when the raster dimensions are known.
  for (const bool blurFirst : {false, true}) {
    FilterGraph graph = ComposedBlurGraph(41.0, blurFirst);
    graph.nodes[blurFirst ? 1 : 0].primitive = filter_primitive::ComponentTransfer{};
    EXPECT_THAT(measureGraph(graph, kRegionPixels, Vector2i(256, 256)),
                testing::Eq(measureGraph(graph, kRegionPixels, std::nullopt)));
    graph.nodes[blurFirst ? 0 : 1].primitive =
        filter_primitive::DropShadow{.stdDeviationX = 41.0, .stdDeviationY = 41.0};
    EXPECT_THAT(measureGraph(graph, kRegionPixels, Vector2i(256, 256)),
                testing::Eq(measureGraph(graph, kRegionPixels, std::nullopt)));
  }

  const std::uint64_t narrowHorizontal = measureGraph(BlurGraph(41.0, 0.0), 256, Vector2i(1, 256));
  const std::uint64_t narrowVertical = measureGraph(BlurGraph(0.0, 41.0), 256, Vector2i(1, 256));
  EXPECT_THAT(narrowHorizontal, testing::Gt(narrowVertical));
  EXPECT_THAT(narrowVertical * kRegionPixels, testing::Eq(fixedRegionWork * 256u));
}

}  // namespace
}  // namespace donner::svg::components
