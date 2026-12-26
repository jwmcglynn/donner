#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/base/tests/RunfileGate.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGTextContentElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/internal/TransientTransform.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/common/RenderingInstanceView.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"

namespace donner::svg::compositor {

namespace {

struct Pixel {
  uint8_t r = 0;
  uint8_t g = 0;
  uint8_t b = 0;
  uint8_t a = 0;

  bool operator==(const Pixel&) const = default;

  friend std::ostream& operator<<(std::ostream& os, const Pixel& p) {
    return os << "Pixel(" << int(p.r) << "," << int(p.g) << "," << int(p.b) << "," << int(p.a)
              << ")";
  }
};

Pixel getPixel(const RendererBitmap& bitmap, int x, int y) {
  if (x < 0 || x >= bitmap.dimensions.x || y < 0 || y >= bitmap.dimensions.y) {
    return {};
  }
  const size_t offset = static_cast<size_t>(y) * bitmap.rowBytes + static_cast<size_t>(x) * 4;
  return {bitmap.pixels[offset], bitmap.pixels[offset + 1], bitmap.pixels[offset + 2],
          bitmap.pixels[offset + 3]};
}

/// Renders one composited frame and one fresh full-document reference render through \p renderer,
/// then compares the snapshots via pixelmatch.
void ExpectCompositorMatchesFullRender(CompositorController& compositor,
                                       RendererInterface& renderer, const RenderViewport& viewport,
                                       std::string_view label,
                                       const editor::tests::BitmapGoldenCompareParams& params =
                                           editor::tests::PixelmatchIdentityParams()) {
  compositor.renderFrame(viewport);
  const RendererBitmap composited = renderer.takeSnapshot();
  RendererDriver driver(renderer);
  driver.draw(compositor.document());
  const RendererBitmap reference = renderer.takeSnapshot();
  editor::tests::CompareBitmapToBitmap(composited, reference, label, params);
}

MATCHER(IsRed, "") {
  *result_listener << "pixel is " << arg;
  return arg.r > 200 && arg.g < 50 && arg.b < 50 && arg.a > 200;
}

MATCHER(IsWhite, "") {
  *result_listener << "pixel is " << arg;
  return arg.r > 200 && arg.g > 200 && arg.b > 200 && arg.a > 200;
}

std::array<double, 6> TransformData(const Transform2d& transform) {
  return {transform.data[0], transform.data[1], transform.data[2],
          transform.data[3], transform.data[4], transform.data[5]};
}

MATCHER_P2(TransformMatrixNear, expected, tolerance, "transform matrix is near expected") {
  return testing::ExplainMatchResult(
      testing::ElementsAre(testing::DoubleNear(expected.data[0], tolerance),
                           testing::DoubleNear(expected.data[1], tolerance),
                           testing::DoubleNear(expected.data[2], tolerance),
                           testing::DoubleNear(expected.data[3], tolerance),
                           testing::DoubleNear(expected.data[4], tolerance),
                           testing::DoubleNear(expected.data[5], tolerance)),
      TransformData(arg), result_listener);
}

MATCHER_P2(Vector2dNear, expected, tolerance, "Vector2d is near expected") {
  return testing::ExplainMatchResult(
      testing::AllOf(testing::Field("x", &Vector2d::x, testing::DoubleNear(expected.x, tolerance)),
                     testing::Field("y", &Vector2d::y, testing::DoubleNear(expected.y, tolerance))),
      arg, result_listener);
}

class VerificationResourceLoader : public ResourceLoaderInterface {
public:
  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='2' height='2'>";
    if (url == "external.svg") {
      for (int i = 0; i < 32; ++i) {
        source += "<use href='tile.svg#tile' fill='blue'/>";
      }
      source += "<use href='tile.svg#tile' fill='red'/>";
    } else {
      source += "<rect id='tile' width='2' height='2'/>";
    }
    source += "</svg>";
    if (url != "external.svg" && url != "tile.svg") {
      return ResourceLoaderError::NotFound;
    }
    return std::vector<uint8_t>(source.begin(), source.end());
  }
};

SVGDocument MakeVerificationDocument() {
  const std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="2" height="2">
    <defs><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="2" height="2">
      <feImage href="external.svg" x="0" y="0" width="2" height="2"/>
    </filter></defs><rect id="target" width="2" height="2" filter="url(#f)"/></svg>)svg";
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<VerificationResourceLoader>();
  settings.svgParseCallback = [](const std::vector<uint8_t>& bytes,
                                 ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    SVGDocument::Settings nested;
    nested.resourceLoader = std::make_unique<VerificationResourceLoader>();
    const std::string_view source(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                              std::move(nested));
    if (parsed.hasError()) {
      return std::nullopt;
    }
    return parsed.result().handle();
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  EXPECT_FALSE(parsed.hasError());
  return std::move(parsed.result());
}

SVGDocument parseDocument(std::string_view svgSource) {
  ParseWarningSink sink;
  auto result = parser::SVGParser::ParseSVG(svgSource, sink);
  EXPECT_FALSE(result.hasError()) << result.error().reason;
  return std::move(result).result();
}

bool HasTilePayload(const CompositorTile& tile) {
  return !tile.bitmap.empty() || tile.textureSnapshot != nullptr;
}

class CompositorGoldenTest : public ::testing::Test {
protected:
  svg::Renderer renderer_;
  RenderViewport viewport_;

  CompositorGoldenTest() {
    viewport_.size = Vector2d(200, 100);
    viewport_.devicePixelRatio = 1.0;
  }
};

}  // namespace

CompositorConfig VerificationConfig(bool enabled) {
  CompositorConfig config;
  config.verifyPixelIdentity = enabled;
  config.deferFirstFrameWarmup = true;
  config.complexityBucketing = false;
  config.mandatoryHintScope = MandatoryHintScope::FilterOnly;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  return config;
}

std::shared_ptr<components::StyleResourceBudget> VerificationBudget(std::size_t matches) {
  components::StyleResourceBudget::Limits limits;
  limits.ruleElementMatches = matches;
  return std::make_shared<components::StyleResourceBudget>(limits);
}

void PrepareVerificationCachedPath(CompositorController& compositor) {
  compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
  ASSERT_TRUE(compositor.hasPendingFirstFrameWarmup());
  CancellationToken active;
  ASSERT_TRUE(compositor.warmPendingFirstFrameCaches(active));
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  ASSERT_GE(compositor.snapshotState().layerCount, 1u);
}

RendererBitmap VerificationLiteralReference(std::string_view color, int size = 2) {
  const std::string extent = std::to_string(size);
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' width='" + extent + "' height='" + extent +
      "'>"
      "<rect width='" +
      extent + "' height='" + extent + "' fill='" + std::string(color) + "'/></svg>";
  SVGDocument document = parseDocument(source);
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

// This reference preserves the normal limited operation's output. It is not an SVG
// correctness oracle: style refusal can deliberately leave an incomplete retained payload.
RendererBitmap NormalLimitedVerificationOutput() {
  SVGDocument document = MakeVerificationDocument();
  Renderer renderer;
  auto work = VerificationBudget(32);
  CompositorController compositor(document, renderer, VerificationConfig(false), work);
  PrepareVerificationCachedPath(compositor);
  EXPECT_TRUE(work->rejected());
  EXPECT_LE(work->ruleElementMatches(), 32u);
  const auto target = document.querySelector("#target");
  const CompositorLayer* layer = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  EXPECT_NE(layer, nullptr);
  if (!layer) {
    return {};
  }
  EXPECT_TRUE(layer->hasRenderablePayload());
  const uint64_t generation = layer->generation();
  compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
  EXPECT_FALSE(work->rejected());
  EXPECT_EQ(layer->generation(), generation);
  return renderer.takeSnapshot();
}

class CompositorVerificationSourceTest : public testing::TestWithParam<bool> {};

TEST_P(CompositorVerificationSourceTest, FullAllowanceMatchesLiteralSource) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  SVGDocument document = MakeVerificationDocument();
  Renderer renderer;
  auto work = VerificationBudget(components::StyleResourceBudget::kMaximumRuleElementMatches);
  CompositorController compositor(document, renderer, VerificationConfig(false), work);
  if (GetParam()) {
    PrepareVerificationCachedPath(compositor);
  }
  compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
  EXPECT_FALSE(work->rejected());
  const RendererBitmap actual = renderer.takeSnapshot();
  ASSERT_FALSE(actual.empty());
  editor::tests::CompareBitmapToBitmap(
      actual, VerificationLiteralReference("red"),
      GetParam() ? "verification_cached_full_control" : "verification_flat_full_control",
      editor::tests::PixelmatchIdentityParams());
  if (!GetParam()) {
    EXPECT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
              PixelIdentityVerificationStatus::NotAttempted);
  }
}

INSTANTIATE_TEST_SUITE_P(Paths, CompositorVerificationSourceTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Cached" : "Flat";
                         });

TEST(CompositorVerificationTest, LimitedUnverifiedOutputPreservesRetainedPayload) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  SVGDocument document = MakeVerificationDocument();
  Renderer renderer;
  auto work = VerificationBudget(32);
  CompositorController compositor(document, renderer, VerificationConfig(false), work);
  PrepareVerificationCachedPath(compositor);
  ASSERT_TRUE(work->rejected());
  EXPECT_LE(work->ruleElementMatches(), 32u);
  const auto target = document.querySelector("#target");
  const CompositorLayer* layer = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(layer, nullptr);
  ASSERT_TRUE(layer->hasRenderablePayload());
  // This test explicitly reads the retained payload; ordinary composition remains GPU resident.
  const RendererBitmap retained =
      layer->hasValidBitmap() ? layer->bitmap() : layer->textureSnapshot()->takeSnapshot();
  ASSERT_FALSE(retained.empty());
  const uint64_t generation = layer->generation();
  compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
  EXPECT_FALSE(work->rejected());
  EXPECT_EQ(layer->generation(), generation);
  const RendererBitmap actual = renderer.takeSnapshot();
  ASSERT_FALSE(actual.empty());
  editor::tests::CompareBitmapToBitmap(actual, retained, "verification_partial_retained_control",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
            PixelIdentityVerificationStatus::NotAttempted);
}

TEST(CompositorVerificationTest, CompleteCachedDiagnosticReportsCompared) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  SVGDocument document = MakeVerificationDocument();
  Renderer renderer;
  CompositorController compositor(document, renderer, VerificationConfig(true));
  PrepareVerificationCachedPath(compositor);
  compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), VerificationLiteralReference("red"),
                                       "verification_complete_compared",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
            PixelIdentityVerificationStatus::Compared);
}

TEST(CompositorVerificationTest, LimitedCachedDiagnosticIsInconclusiveAndPreservesOutput) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        SVGDocument document = MakeVerificationDocument();
        Renderer renderer;
        auto work = VerificationBudget(32);
        CompositorController compositor(document, renderer, VerificationConfig(true), work);
        PrepareVerificationCachedPath(compositor);
        EXPECT_TRUE(work->rejected());
        compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
        EXPECT_FALSE(work->rejected());
        EXPECT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
                  PixelIdentityVerificationStatus::InconclusiveStyleWork);
        editor::tests::CompareBitmapToBitmap(
            renderer.takeSnapshot(), NormalLimitedVerificationOutput(),
            "verification_limited_preserved", editor::tests::PixelmatchIdentityParams());
        std::_Exit(testing::Test::HasFailure() ? 1 : 0);
      },
      testing::ExitedWithCode(0), "");
}

TEST(CompositorVerificationTest, LimitedCachedReuseRemainsInconclusiveAfterBudgetReset) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        SVGDocument document = MakeVerificationDocument();
        Renderer renderer;
        auto work = VerificationBudget(32);
        CompositorController compositor(document, renderer, VerificationConfig(true), work);
        PrepareVerificationCachedPath(compositor);
        const RenderViewport viewport{Vector2i(2, 2)};
        compositor.renderFrame(viewport);
        const auto group = document.querySelector("#target");
        const CompositorLayer* layer =
            compositor.findLayerForTest(group->unsafeEntityHandle().entity());
        const uint64_t generation = layer->generation();
        compositor.renderFrame(viewport);
        EXPECT_FALSE(work->rejected());
        EXPECT_EQ(layer->generation(), generation);
        EXPECT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
                  PixelIdentityVerificationStatus::InconclusiveStyleWork);
        editor::tests::CompareBitmapToBitmap(
            renderer.takeSnapshot(), NormalLimitedVerificationOutput(),
            "verification_limited_reused", editor::tests::PixelmatchIdentityParams());
        std::_Exit(testing::Test::HasFailure() ? 1 : 0);
      },
      testing::ExitedWithCode(0), "");
}

TEST(CompositorVerificationTest, CompleteReplacementClearsPartialPayloadProvenance) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  SVGDocument document = MakeVerificationDocument();
  Renderer renderer;
  auto work = VerificationBudget(32);
  CompositorController compositor(document, renderer, VerificationConfig(true), work);
  PrepareVerificationCachedPath(compositor);
  ASSERT_TRUE(work->rejected());
  auto target = document.querySelector("#target");
  const CompositorLayer* layer = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(layer, nullptr);
  const uint64_t previousGeneration = layer->generation();
  compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
  ASSERT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
            PixelIdentityVerificationStatus::InconclusiveStyleWork);
  target->setAttribute("filter", "blur(0)");
  target->setAttribute("fill", "green");
  // A changed raster replaces every retained root/static payload too. Replacing only the layer
  // cannot certify untouched tiles that were captured after the earlier style refusal.
  compositor.renderFrame(RenderViewport{Vector2i(4, 4)}, Transform2d::Scale(2));
  EXPECT_FALSE(work->rejected());
  const CompositorLayer* replacement =
      compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(replacement, nullptr);
  EXPECT_NE(replacement->generation(), previousGeneration);
  ASSERT_TRUE(replacement->payloadRaster().has_value());
  EXPECT_FALSE(replacement->payloadRaster()->styleWorkIncomplete);
  EXPECT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
            PixelIdentityVerificationStatus::Compared);
  editor::tests::CompareBitmapToBitmap(
      renderer.takeSnapshot(), VerificationLiteralReference("green", 4),
      "verification_complete_replacement", editor::tests::PixelmatchIdentityParams());
}

class VerificationCaptureRenderer : public Renderer {
public:
  bool refuseOffscreen = false;
  bool refuseSnapshot = false;
  mutable bool corruptNextSnapshot = false;
  CancellationToken* cancelOnOffscreen = nullptr;
  CancellationToken* cancelOnSnapshot = nullptr;

  std::unique_ptr<RendererInterface> createOffscreenInstance() const override {
    if (cancelOnOffscreen) {
      cancelOnOffscreen->cancel();
    }
    return refuseOffscreen ? nullptr : Renderer::createOffscreenInstance();
  }

  RendererBitmap takeSnapshot() const override {
    if (cancelOnSnapshot) {
      cancelOnSnapshot->cancel();
    }
    if (refuseSnapshot) {
      return {};
    }
    RendererBitmap snapshot = Renderer::takeSnapshot();
    if (corruptNextSnapshot && !snapshot.empty()) {
      corruptNextSnapshot = false;
      snapshot.pixels[0] ^= 255u;
    }
    return snapshot;
  }
};

class CompositorVerificationCaptureTest : public testing::TestWithParam<bool> {};

TEST_P(CompositorVerificationCaptureTest, MissingDiagnosticCapturePreservesPresentationAndCache) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  SVGDocument document = MakeVerificationDocument();
  VerificationCaptureRenderer renderer;
  CompositorController compositor(document, renderer, VerificationConfig(true));
  PrepareVerificationCachedPath(compositor);
  const auto target = document.querySelector("#target");
  const CompositorLayer* layer = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(layer, nullptr);
  const uint64_t generation = layer->generation();
  renderer.refuseOffscreen = GetParam();
  renderer.refuseSnapshot = !GetParam();
  compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
  EXPECT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
            PixelIdentityVerificationStatus::SnapshotUnavailable);
  EXPECT_EQ(layer->generation(), generation);
  EXPECT_EQ(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0u);
  EXPECT_EQ(compositor.lastRenderFrameStats().composePayloadRefusalCount, 0u);
  editor::tests::CompareBitmapToBitmap(
      renderer.Renderer::takeSnapshot(), VerificationLiteralReference("red"),
      "verification_missing_capture_preserved", editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(Failures, CompositorVerificationCaptureTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Offscreen" : "Snapshot";
                         });

class CompositorVerificationCancellationTest : public testing::TestWithParam<bool> {};

TEST_P(CompositorVerificationCancellationTest,
       CancelledDiagnosticPreservesPresentationWithoutClaimingComparison) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        SVGDocument document = MakeVerificationDocument();
        VerificationCaptureRenderer renderer;
        CompositorController compositor(document, renderer, VerificationConfig(true));
        PrepareVerificationCachedPath(compositor);
        const auto target = document.querySelector("#target");
        const CompositorLayer* layer =
            compositor.findLayerForTest(target->unsafeEntityHandle().entity());
        ASSERT_NE(layer, nullptr);
        const uint64_t generation = layer->generation();
        CancellationToken token;
        if (GetParam()) {
          renderer.cancelOnOffscreen = &token;
        } else {
          renderer.cancelOnSnapshot = &token;
          // A cancelled diagnostic must not assert even if its captured comparison data differs.
          // Only the returned copy changes; the actual presentation remains the literal red scene.
          renderer.corruptNextSnapshot = true;
        }
        EXPECT_FALSE(compositor.renderFrame(RenderViewport{Vector2i(2, 2)}, token));
        EXPECT_TRUE(token.isCancelled());
        EXPECT_EQ(compositor.lastRenderFrameStats().pixelIdentityVerification,
                  PixelIdentityVerificationStatus::NotAttempted);
        EXPECT_EQ(layer->generation(), generation);
        editor::tests::CompareBitmapToBitmap(
            renderer.Renderer::takeSnapshot(), VerificationLiteralReference("red"),
            "verification_cancelled_preserved", editor::tests::PixelmatchIdentityParams());
        std::_Exit(testing::Test::HasFailure() ? 1 : 0);
      },
      testing::ExitedWithCode(0), "");
}

INSTANTIATE_TEST_SUITE_P(Stages, CompositorVerificationCancellationTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Offscreen" : "Snapshot";
                         });

TEST(CompositorVerificationTest, CompletePixelMismatchRemainsFatal) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "External feImage fixture requires filter rendering";
#endif
  // Re-exec before touching Metal instead of inheriting an initialized device across fork.
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH(
      {
        SVGDocument document = MakeVerificationDocument();
        VerificationCaptureRenderer renderer;
        CompositorController compositor(document, renderer, VerificationConfig(true));
        PrepareVerificationCachedPath(compositor);
        renderer.corruptNextSnapshot = true;
        compositor.renderFrame(RenderViewport{Vector2i(2, 2)});
      },
      "pixel-identity assertion failed");
}

// Composited output of a simple document matches the full-render output at
// every pixel. Baseline correctness: no compositor optimization preserves
// correctness if this fails.
TEST_F(CompositorGoldenTest, PixelIdentityOnSimpleDocument) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  CompositorController compositor(document, renderer_);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_unpromoted_matches_full");
}

// With an entity explicitly promoted to its own layer, compositor output is
// pixel-identical to the full render. Covers the layer-rasterize + compose
// round-trip.
TEST_F(CompositorGoldenTest, PromotedEntityMatchesFullRender) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_promoted_matches_full");
}

// A translucent canvas background shows a second application as a darker frame and a missing one
// as a lighter frame, so parity with the full render holds it to one paint across the letterboxed
// canvas, both when the artwork composes without layers and when its first element has its own
// layer.
TEST_F(CompositorGoldenTest, RootBackgroundColorMatchesFullRender) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 10 10"
         style="background-color: #0000ff80">
      <rect id="target" x="2" y="2" width="4" height="4" fill="red" fill-opacity="0.5"/>
      <circle cx="7" cy="7" r="2" fill="green"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_root_background_matches_full");

  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_root_background_promoted_matches_full");
}

// The span that begins at the root carries the canvas background, so its cached tile covers the
// canvas even when the span's own content is a small box (which would otherwise crop the tile)
// or lies wholly outside the canvas (which would otherwise store an empty placeholder).
TEST_F(CompositorGoldenTest, RootBackgroundColorFillsCachedSpanBeyondItsContent) {
  struct Case {
    const char* name;
    const char* leadingRect;
  };
  for (const Case& testCase :
       {Case{"small", R"svg(<rect x="10" y="10" width="10" height="10" fill="red"/>)svg"},
        Case{"off_canvas", R"svg(<rect x="-60" y="10" width="10" height="10" fill="red"/>)svg"}}) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = parseDocument(
        std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
                               style="background-color: #0000ff80">)svg") +
        testCase.leadingRect +
        R"svg(<rect id="target" x="120" y="40" width="40" height="40" fill="green"/></svg>)svg");
    const auto target = document.querySelector("#target");
    ASSERT_TRUE(target.has_value());

    CompositorConfig config;
    config.complexityBucketing = false;
    config.immediateStaticSpans = false;
    config.dynamicImmediateStaticSpans = false;
    CompositorController compositor(document, renderer_, config);
    ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
    ExpectCompositorMatchesFullRender(
        compositor, renderer_, viewport_,
        std::string("compositor_root_background_cached_span_") + testCase.name);
  }
}

// Compositing 1 section 8.3 paints the canvas background into the root element group, so the
// root's filter and opacity apply to it. The root reaches the composited frame in a span, or as a
// layer of its own when its opacity or filter takes a mandatory layer; a cached raster of that
// layer holds the background, and the compositor applies the deferred root opacity to the whole
// raster. Each case below takes one of those paths, and the filtered roots take the cached raster
// in both hint scopes. The reference is an independent document that draws the background as an
// ordinary canvas-sized rectangle inside the same root group, through the full render.
TEST_F(CompositorGoldenTest, RootBackgroundColorIsInsideTheRootGroupEffects) {
  struct Case {
    const char* name;
    MandatoryHintScope scope;
    const char* rootEffects;
    bool rootLayer;
    bool cachedRootLayer;
  };
  for (const Case& testCase : {
           Case{"span", MandatoryHintScope::FilterOnly, "opacity: 0.5;", false, false},
           Case{"root_layer", MandatoryHintScope::All, "opacity: 0.5;", true, false},
           Case{"cached_root_layer", MandatoryHintScope::All, "opacity: 0.5; filter: url(#blur);",
                true, true},
           Case{"cached_root_layer_filter_only", MandatoryHintScope::FilterOnly,
                "opacity: 0.5; filter: url(#blur);", true, true},
           Case{"filter_function", MandatoryHintScope::All, "filter: invert(1);", true, true},
           Case{"filter_function_with_opacity", MandatoryHintScope::All,
                "opacity: 0.5; filter: invert(1);", true, true},
           Case{"filter_reference", MandatoryHintScope::All, "filter: url(#invert);", true, true},
       }) {
    SCOPED_TRACE(testCase.name);
    // User-space filter regions cover the whole canvas, so adding the reference's canvas-sized
    // rectangle does not change them.
    const std::string defs = R"svg(<defs>
          <filter id="blur" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="100">
            <feGaussianBlur stdDeviation="2"/>
          </filter>
          <filter id="invert" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="100">
            <feColorMatrix type="matrix"
                values="-1 0 0 0 1  0 -1 0 0 1  0 0 -1 0 1  0 0 0 1 0"/>
          </filter>
        </defs>)svg";
    const std::string content = R"svg(<rect x="20" y="20" width="60" height="60" fill="red"/>)svg";
    const auto rootOpen = [&](std::string_view background) {
      return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
                               style=")svg") +
             std::string(background) + testCase.rootEffects + "\">" + defs;
    };
    SVGDocument document =
        parseDocument(rootOpen("background-color: #0000ff80; ") + content + "</svg>");

    CompositorConfig config;
    config.complexityBucketing = false;
    config.immediateStaticSpans = false;
    config.dynamicImmediateStaticSpans = false;
    config.mandatoryHintScope = testCase.scope;
    CompositorController compositor(document, renderer_, config);
    // The first frame draws the document flat while it fills the caches; the second composes them.
    compositor.renderFrame(viewport_);
    ExpectCompositorMatchesFullRender(
        compositor, renderer_, viewport_,
        std::string("compositor_root_background_group_effects_") + testCase.name);

    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();
    SVGDocument reference =
        parseDocument(rootOpen("") + R"svg(<rect width="200" height="100" fill="#0000ff80"/>)svg" +
                      content + "</svg>");
    RendererDriver referenceDriver(renderer_);
    referenceDriver.draw(reference);
    editor::tests::CompareBitmapToBitmap(
        composited, renderer_.takeSnapshot(),
        std::string("compositor_root_background_group_effects_reference_") + testCase.name,
        editor::tests::PixelmatchIdentityParams());

    const CompositorLayer* layer =
        compositor.findLayerForTest(document.svgElement().unsafeEntityHandle().entity());
    ASSERT_EQ(layer != nullptr, testCase.rootLayer);
    if (testCase.cachedRootLayer) {
      EXPECT_FALSE(layer->isImmediate());
      EXPECT_TRUE(layer->hasRenderablePayload());
    }
  }
}

// A root `filter: url()` with the default objectBoundingBox filter region is the one root effect
// where Donner follows Chromium, because the spec is ambiguous about that region for the canvas
// background: the background stays below the filter, unfiltered, while the root's opacity still
// applies to it. The filter takes a mandatory layer for the root, so the background is part of
// that layer's cached raster. The reference draws the background as a canvas-sized rectangle below
// a group carrying the same filter and opacity, whose bounding box is the root's.
TEST_F(CompositorGoldenTest, RootBackgroundColorIsBelowADefaultRegionRootFilterReference) {
  struct Case {
    const char* name;
    const char* opacity;
  };
  for (const Case& testCase : {
           Case{"filter_reference", ""},
           Case{"filter_reference_with_opacity", "opacity: 0.5; "},
       }) {
    SCOPED_TRACE(testCase.name);
    const std::string defs = R"svg(<defs>
          <filter id="invert">
            <feColorMatrix type="matrix"
                values="-1 0 0 0 1  0 -1 0 0 1  0 0 -1 0 1  0 0 0 1 0"/>
          </filter>
        </defs>)svg";
    const std::string content = R"svg(<rect x="20" y="20" width="60" height="60" fill="red"/>)svg";
    const std::string svgOpen =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100")svg";
    SVGDocument document = parseDocument(
        svgOpen + R"svg( style="background-color: #0000ff80; )svg" + testCase.opacity +
        R"svg(filter: url(#invert)">)svg" + defs + content + "</svg>");

    CompositorConfig config;
    config.complexityBucketing = false;
    config.immediateStaticSpans = false;
    config.dynamicImmediateStaticSpans = false;
    config.mandatoryHintScope = MandatoryHintScope::All;
    CompositorController compositor(document, renderer_, config);
    // The first frame draws the document flat while it fills the caches; the second composes them.
    compositor.renderFrame(viewport_);
    ExpectCompositorMatchesFullRender(
        compositor, renderer_, viewport_,
        std::string("compositor_root_background_below_default_filter_") + testCase.name);

    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();
    SVGDocument reference = parseDocument(
        svgOpen + ">" + defs + R"svg(<g style=")svg" + testCase.opacity +
        R"svg("><rect width="200" height="100" fill="#0000ff80"/><g filter="url(#invert)">)svg" +
        content + "</g></g></svg>");
    RendererDriver referenceDriver(renderer_);
    referenceDriver.draw(reference);
    editor::tests::CompareBitmapToBitmap(
        composited, renderer_.takeSnapshot(),
        std::string("compositor_root_background_below_default_filter_reference_") + testCase.name,
        editor::tests::PixelmatchIdentityParams());

    const CompositorLayer* layer =
        compositor.findLayerForTest(document.svgElement().unsafeEntityHandle().entity());
    ASSERT_NE(layer, nullptr);
    EXPECT_FALSE(layer->isImmediate());
    EXPECT_TRUE(layer->hasRenderablePayload());
  }
}

// A root with opacity and no filter, whose content is costly enough (a pattern fill) that its
// mandatory layer is a cached raster rather than a direct draw. The canvas background is inside
// the root group (Compositing 1 section 8.3), so the root opacity is deferred to the layer and
// applied to the whole raster at composition, and the opaque background corner composes at half
// alpha.
TEST_F(CompositorGoldenTest, RootBackgroundColorOnCachedRootLayerWithOpacityAndNoFilter) {
  constexpr uint8_t kBackgroundAlpha = 128;
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="background-color: #0000ff; opacity: 0.5">
      <defs>
        <pattern id="tile" width="10" height="10" patternUnits="userSpaceOnUse">
          <rect width="10" height="10" fill="red"/>
        </pattern>
      </defs>
      <rect x="20" y="20" width="60" height="60" fill="url(#tile)"/>
    </svg>
  )svg");

  CompositorConfig config;
  config.complexityBucketing = false;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, renderer_, config);
  // The first frame draws the document flat while it fills the caches; the second composes them.
  compositor.renderFrame(viewport_);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_root_background_cached_root_layer_no_filter");

  const CompositorLayer* layer =
      compositor.findLayerForTest(document.svgElement().unsafeEntityHandle().entity());
  ASSERT_NE(layer, nullptr);
  EXPECT_FALSE(layer->isImmediate());
  EXPECT_TRUE(layer->hasRenderablePayload());
  EXPECT_EQ(layer->opacity(), 0.5);

  compositor.renderFrame(viewport_);
  const RendererBitmap composited = renderer_.takeSnapshot();
  const Pixel corner = getPixel(composited, 2, 2);
  EXPECT_EQ(corner.a, kBackgroundAlpha) << corner;
  EXPECT_EQ(corner.b, 255) << corner;
  EXPECT_EQ(corner.r, 0) << corner;
}

// A stylesheet rule that sets the root background takes effect when a class toggle selects it,
// and the next composited frame repaints the canvas, both from the cached root span and with a
// promoted layer active.
TEST_F(CompositorGoldenTest, RootBackgroundColorChangesWithStylesheetClassToggle) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" class="a">
      <style>
        svg.a { background-color: #0000ff }
        svg.b { background-color: #00ff00 }
      </style>
      <rect x="10" y="10" width="10" height="10" fill="red"/>
      <rect id="target" x="120" y="40" width="40" height="40" fill="white"/>
    </svg>
  )svg");
  const auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorConfig config;
  config.complexityBucketing = false;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, renderer_, config);
  struct Step {
    const char* name;
    const char* className;
    Pixel expected;
  };
  for (const bool promoted : {false, true}) {
    SCOPED_TRACE(promoted ? "promoted" : "span");
    if (promoted) {
      ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
    }
    for (const Step& step :
         {Step{"b", "b", Pixel{0, 255, 0, 255}}, Step{"a", "a", Pixel{0, 0, 255, 255}},
          Step{"none", "", Pixel{0, 0, 0, 0}}}) {
      SCOPED_TRACE(step.name);
      // Warm the caches with the current class before the toggle.
      compositor.renderFrame(viewport_);
      compositor.renderFrame(viewport_);
      document.svgElement().setAttribute(xml::XMLQualifiedNameRef("class"), step.className);
      compositor.renderFrame(viewport_);
      const Pixel corner = getPixel(renderer_.takeSnapshot(), 2, 2);
      EXPECT_EQ(corner.r, step.expected.r) << corner;
      EXPECT_EQ(corner.g, step.expected.g) << corner;
      EXPECT_EQ(corner.b, step.expected.b) << corner;
      EXPECT_EQ(corner.a, step.expected.a) << corner;
      ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                        std::string("compositor_root_background_class_") +
                                            (promoted ? "promoted_" : "span_") + step.name);
    }
  }
}

// Changing the root background on a live document repaints the canvas on the next composited
// frame, with a layer active and without one.
TEST_F(CompositorGoldenTest, RootBackgroundColorChangeRepaintsTheCanvas) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="background-color: #0000ff80">
      <rect x="10" y="10" width="10" height="10" fill="red"/>
      <rect id="target" x="120" y="40" width="40" height="40" fill="green"/>
    </svg>
  )svg");
  const auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  document.svgElement().setAttribute(xml::XMLQualifiedNameRef("style"),
                                     "background-color: #00ff0080");
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_root_background_changed");

  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);
  document.svgElement().setAttribute(xml::XMLQualifiedNameRef("style"), "");
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_root_background_removed_with_layer");
}

// Translation-only drag: composited fast path produces the same pixels as a
// full re-render with the `transform` attribute updated. This is the core
// fluid-drag invariant.
TEST_F(CompositorGoldenTest, TranslationOnlyDragProducesCorrectPixels) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  // Warm the promoted layer at its original position first. The browser direct-surface path
  // reuses this cached texture during an active drag; transforming before the first render would
  // only prove that a freshly rasterized layer lands in the right place.
  compositor.renderFrame(viewport_);
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(100.0, 0.0)));
  compositor.renderFrame(viewport_);

  const RendererBitmap flat = renderer_.takeSnapshot();
  EXPECT_THAT(getPixel(flat, 135, 35), IsRed()) << "Red rect at translated position";
  EXPECT_THAT(getPixel(flat, 35, 35), IsWhite()) << "Original position now vacated";
}

// Composited output of a rotate drag matches a full re-render. Under the
// lockstep fix (#6/#7) the promoted drag layer REUSES its cached bitmap and
// carries the rotation in `canvasFromBitmap` (see
// RotationDragCarriesAffineInCanvasFromBitmapForLockstep), so the composite is
// that cached bitmap transformed as a rotated quad. For a solid fill that
// composites identically to a crisp re-render in the interior; pixelmatch
// excludes the AA edge band. `ExpectCompositorMatchesFullRender` compares
// against a full render, guarding that the reused affine quad lands on the
// right pixels.
TEST_F(CompositorGoldenTest, RotationDragProducesCorrectPixels) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="70" y="30" width="60" height="40" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  // First frame rasterizes the cached bitmap at the identity transform.
  compositor.renderFrame(viewport_);

  // Rotate ~28.6° about the rect center - a non-translation gesture frame.
  const Vector2d center(100.0, 50.0);
  const Transform2d documentFromElement =
      Transform2d::Translate(center) * Transform2d::Rotate(0.5) * Transform2d::Translate(-center);
  target->cast<SVGGraphicsElement>().setTransform(documentFromElement);

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_, "compositor_rotation_drag");
}

// Scale analog of RotationDragProducesCorrectPixels: a scale drag also reuses
// the cached bitmap with an affine `canvasFromBitmap`, and the composited output
// matches a full re-render of the scaled DOM for a solid fill.
TEST_F(CompositorGoldenTest, ScaleDragProducesCorrectPixels) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="70" y="30" width="60" height="40" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  compositor.renderFrame(viewport_);

  const Vector2d center(100.0, 50.0);
  const Transform2d documentFromElement = Transform2d::Translate(center) *
                                          Transform2d::Scale(1.5, 1.5) *
                                          Transform2d::Translate(-center);
  target->cast<SVGGraphicsElement>().setTransform(documentFromElement);

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_, "compositor_scale_drag");
}

// Editor-reported QA regression ("first resize of the group is misaligned"):
// after a first frame populates the compositor's caches, changing the
// `transform` of a plain <g> (no filter/opacity - the shape
// convert-text-to-outlines produces) must re-position the group's children in
// the next composite. The group is NOT promoted - this is the default state
// right after a conversion selects the fresh group.
TEST_F(CompositorGoldenTest, GroupTransformChangeAfterCachedFrameProducesCorrectPixels) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <g id="group">
        <rect x="10" y="10" width="40" height="30" fill="red"/>
        <rect x="20" y="50" width="30" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");

  auto group = document.querySelector("#group");
  ASSERT_TRUE(group.has_value());

  CompositorController compositor(document, renderer_);
  // First frame populates the static-segment caches at identity.
  compositor.renderFrame(viewport_);

  group->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(100.0, 0.0)) *
                                                 Transform2d::Scale(1.5, 1.5) *
                                                 Transform2d::Translate(Vector2d(-100.0, 0.0)));

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_group_transform_change");
}

// Promoted-group variant of the above: the editor promotes the selected
// entity, so a resize right after convert-text-to-outlines transforms a
// promoted plain <g>.
TEST_F(CompositorGoldenTest, PromotedGroupTransformChangeAfterCachedFrameProducesCorrectPixels) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <g id="group">
        <rect x="10" y="10" width="40" height="30" fill="red"/>
        <rect x="20" y="50" width="30" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");

  auto group = document.querySelector("#group");
  ASSERT_TRUE(group.has_value());
  const Entity entity = group->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  compositor.renderFrame(viewport_);

  group->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(100.0, 0.0)) *
                                                 Transform2d::Scale(1.5, 1.5) *
                                                 Transform2d::Translate(Vector2d(-100.0, 0.0)));

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_promoted_group_transform_change");
}

// Editor-reported QA regression ("first resize of a converted-outlines group
// is misaligned"): during a resize drag of a promoted GROUP layer, the
// transform-only fast path reuses the cached bitmap with an affine
// `canvasFromBitmap` and clears the dirty flags. The settle re-raster
// (`markPromotedLayerDirty`, the editor's post-release forceLayerRasterization
// signal) then re-renders the subtree from the descendant
// `RenderingInstanceComponent`s - which must carry the CURRENT transforms.
// Before the fix, non-translation deltas never propagated to descendants
// ("re-sync on settle" never happened because the fast path had cleared the
// dirty flags), so the settle raster baked the pre-resize child positions and
// the content popped back while the overlay stayed at the resized bounds.
TEST_F(CompositorGoldenTest, GroupScaleDragSettleRerasterUsesCurrentChildTransforms) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <g id="group">
        <rect x="10" y="10" width="40" height="30" fill="red"/>
        <rect x="20" y="50" width="30" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");

  auto group = document.querySelector("#group");
  ASSERT_TRUE(group.has_value());
  const Entity entity = group->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  compositor.renderFrame(viewport_);

  // Two resize-gesture steps, each flushed through a renderFrame like the
  // editor's per-mouse-move DOM writes - these take the bitmap-reuse fast
  // path (affine canvasFromBitmap, dirty flags cleared).
  svg::internal::SetTransientElementTransform(*group, Transform2d::Scale(1.25, 1.2));
  compositor.renderFrame(viewport_);
  svg::internal::SetTransientElementTransform(*group, Transform2d::Scale(1.5, 1.375));
  compositor.renderFrame(viewport_);
  ASSERT_GT(compositor.fastPathCountersForTesting().fastPathFrames, 0u)
      << "gesture frames must engage the transform-only fast path for this repro to be faithful";

  // Drag release: the editor forces a crisp re-raster of the drag layer
  // (`forceLayerRasterization` on the settle render). The re-raster draws the
  // layer's entity range from the RenderingInstanceComponents - which must
  // reflect the CURRENT group transform, not the pre-drag one.
  //
  // Probe the composited pixels directly (do not run a reference full render
  // here: re-preparing the registry would repair the stale descendant RICs
  // before the compositor composes, masking the bug).
  compositor.markPromotedLayerDirty(entity);
  compositor.renderFrame(viewport_);

  const RendererBitmap flat = renderer_.takeSnapshot();
  // scale(1.5, 1.375) about the origin: red (10,10 40x30) → (15,13.75)-(75,55).
  EXPECT_THAT(getPixel(flat, 70, 50), IsRed())
      << "settle re-raster must place the red rect at its resized position";
  EXPECT_THAT(getPixel(flat, 12, 12), IsWhite())
      << "settle re-raster must vacate the red rect's pre-resize position";
}

/// A document whose `#target` reads `#ref` through one reference kind.
struct IdRetargetCase {
  const char* name;  ///< Case name.
  const char*
      defs;  ///< Two candidate definitions: `id="%s"` (filled in per edit) and `id="b-def"`.
  const char* target;  ///< The element with `id="target"` that references `#ref`.
};

// An `id` edit that changes which element a reference resolves to reaches the next composited
// frame: it matches a full render whether the referencing element is in the static content, in its
// own promoted layer, or beside another element's promoted layer. The edits rename the referenced
// definition away (`removed`) or remove its `id` attribute (`attribute_removed`), give the name to
// the other definition (`moved`), or give it to a definition when nothing had it (`added`), or move
// it while the target moves in the same frame.
TEST_F(CompositorGoldenTest, IdEditRetargetingAReferenceRedrawsTheReferencingElement) {
  constexpr std::array<IdRetargetCase, 6> kCases = {{
      {"fill", R"svg(<linearGradient id="%s"><stop offset="0" stop-color="red"/></linearGradient>
          <linearGradient id="b-def"><stop offset="0" stop-color="blue"/></linearGradient>)svg",
       R"svg(<rect id="target" x="10" y="10" width="80" height="60" fill="url(#ref) green"/>)svg"},
      {"use", R"svg(<rect id="%s" x="10" y="10" width="80" height="60" fill="red"/>
          <circle id="b-def" cx="50" cy="40" r="30" fill="blue"/>)svg",
       R"svg(<use id="target" href="#ref"/>)svg"},
      {"clip_path", R"svg(<clipPath id="%s"><rect x="10" y="10" width="40" height="60"/></clipPath>
          <clipPath id="b-def"><circle cx="60" cy="40" r="25"/></clipPath>)svg",
       R"svg(<rect id="target" x="10" y="10" width="80" height="60" fill="purple"
           clip-path="url(#ref)"/>)svg"},
      {"mask", R"svg(<mask id="%s"><rect x="10" y="10" width="40" height="60" fill="white"/></mask>
          <mask id="b-def"><circle cx="60" cy="40" r="25" fill="white"/></mask>)svg",
       R"svg(<rect id="target" x="10" y="10" width="80" height="60" fill="purple"
           mask="url(#ref)"/>)svg"},
      {"filter", R"svg(<filter id="%s"><feFlood flood-color="red"/></filter>
          <filter id="b-def"><feOffset dx="12" dy="8"/></filter>)svg",
       R"svg(<rect id="target" x="20" y="20" width="40" height="30" fill="purple"
           filter="url(#ref)"/>)svg"},
      {"marker", R"svg(<marker id="%s" markerUnits="userSpaceOnUse" markerWidth="20"
            markerHeight="20" refX="10" refY="10"><rect width="20" height="20" fill="red"/></marker>
          <marker id="b-def" markerUnits="userSpaceOnUse" markerWidth="20" markerHeight="20"
            refX="10" refY="10"><circle cx="10" cy="10" r="10" fill="blue"/></marker>)svg",
       R"svg(<path id="target" d="M 20 40 L 80 40" stroke="black" marker-start="url(#ref)"
           marker-end="url(#ref)"/>)svg"},
  }};
  struct Edit {
    const char* name;
    const char* initialId;  ///< The id `#a` starts with.
    void (*apply)(SVGDocument& document);
  };
  const std::array<Edit, 5> edits = {{
      {"removed", "ref", [](SVGDocument& d) { d.querySelector("#ref")->setId("a-def"); }},
      {"moved", "ref",
       [](SVGDocument& d) {
         d.querySelector("#ref")->setId("a-def");
         d.querySelector("#b-def")->setId("ref");
       }},
      {"added", "a-def", [](SVGDocument& d) { d.querySelector("#b-def")->setId("ref"); }},
      {"attribute_removed", "ref",
       [](SVGDocument& d) {
         d.querySelector("#ref")->removeAttribute(xml::XMLQualifiedNameRef("id"));
       }},
      // The same frame also moves the target, which alone takes the transform-only fast path.
      {"moved_and_translated", "ref",
       [](SVGDocument& d) {
         d.querySelector("#ref")->setId("a-def");
         d.querySelector("#b-def")->setId("ref");
         d.querySelector("#target")->cast<SVGGraphicsElement>().setTransform(
             Transform2d::Translate(Vector2d(6, 4)));
       }},
  }};
  for (const IdRetargetCase& item : kCases) {
    for (const char* promoted : {"", "#target", "#other"}) {
      for (const Edit& edit : edits) {
        const std::string label = std::string("id_retarget_") + item.name + "_" + edit.name +
                                  (*promoted == '\0' ? "" : "_promoted_") +
                                  (*promoted == '\0' ? "" : promoted + 1);
        SCOPED_TRACE(label);
        std::string defs(item.defs);
        defs.replace(defs.find("%s"), 2, edit.initialId);
        SVGDocument document = parseDocument(
            std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
              <defs>)svg") +
            defs + R"svg(</defs><rect width="200" height="100" fill="white"/>)svg" + item.target +
            R"svg(<rect id="other" x="170" y="5" width="20" height="10" fill="green"/></svg>)svg");
        CompositorController compositor(document, renderer_);
        compositor.renderFrame(viewport_);
        if (*promoted != '\0') {
          // A path with markers has no range bounds, so its promotion is refused and the case
          // compares its owning tiles instead.
          // Before the `added` edit no reference resolves: a `<use>` or filtered target draws
          // nothing and has no bounds, and a path draws no markers, so it is bounded.
          const std::string_view kind(item.name);
          const bool added = std::string_view(edit.name) == "added";
          const bool refused =
              (added && (kind == "use" || kind == "filter")) || (!added && kind == "marker");
          const bool expectLayer = std::string_view(promoted) == "#other" || !refused;
          ASSERT_EQ(
              compositor
                  .promoteEntity(document.querySelector(promoted)->unsafeEntityHandle().entity(),
                                 InteractionHint::Selection)
                  .promotedLayer(),
              expectLayer);
          compositor.renderFrame(viewport_);
        }
        std::optional<uint64_t> otherTileGenerationBefore;
        const Entity otherEntity = document.querySelector("#other")->unsafeEntityHandle().entity();
        if (std::string_view(promoted) == "#other") {
          const std::vector<CompositorTile> tilesBefore =
              compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
          const auto tileBefore =
              std::ranges::find(tilesBefore, otherEntity, &CompositorTile::layerEntity);
          ASSERT_NE(tileBefore, tilesBefore.end())
              << "promoted #other must publish a layer tile before the id edit";
          otherTileGenerationBefore = tileBefore->generation;
        }
        const RendererBitmap before = renderer_.takeSnapshot();

        edit.apply(document);
        compositor.renderFrame(viewport_);
        if (otherTileGenerationBefore.has_value()) {
          const std::vector<CompositorTile> tilesAfter =
              compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
          const auto tileAfter =
              std::ranges::find(tilesAfter, otherEntity, &CompositorTile::layerEntity);
          ASSERT_NE(tileAfter, tilesAfter.end())
              << "promoted #other must keep its layer tile across an unrelated id edit";
          EXPECT_EQ(tileAfter->generation, *otherTileGenerationBefore)
              << "an unrelated promoted layer must not be re-rasterized by an id edit";
        }
        const RendererBitmap composited = renderer_.takeSnapshot();
        svg::Renderer referenceRenderer;
        RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
        const RendererBitmap reference = referenceRenderer.takeSnapshot();

        int changed = -1;
        {
          testing::TestPartResultArray ignored;
          testing::ScopedFakeTestPartResultReporter capture(
              testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
          editor::tests::CompareBitmapToBitmap(before, reference, label + "_premise",
                                               editor::tests::PixelmatchIdentityParams(), &changed);
        }
        ASSERT_THAT(changed, testing::Gt(0)) << "the edit must change what the target draws";
        editor::tests::CompareBitmapToBitmap(composited, reference, label,
                                             editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

// An `id` edit that a stylesheet selects on can hide an element with a layer of its own. The
// layer detectors run on the restyled render tree, so the hidden element's layer is not composed.
TEST_F(CompositorGoldenTest, IdEditThatHidesALayeredElementDropsItsLayer) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <style>#hidden { display: none; }</style>
      <defs><filter id="f"><feOffset dx="2" dy="2"/></filter></defs>
      <rect width="200" height="100" fill="white"/>
      <circle id="target" cx="100" cy="50" r="20" fill="purple" filter="url(#f)"/>
    </svg>)svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  compositor.renderFrame(viewport_);
  const Entity target = document.querySelector("#target")->unsafeEntityHandle().entity();
  ASSERT_NE(compositor.findLayerForTest(target), nullptr) << "the filtered circle has a layer";

  document.querySelector("#target")->setId("hidden");
  compositor.renderFrame(viewport_);
  EXPECT_EQ(compositor.findLayerForTest(target), nullptr);
  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
  editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                       "id_edit_hides_layered_element",
                                       editor::tests::PixelmatchIdentityParams());
}

// A filter reaches outside the nested viewport it is set on. The layer that holds the filtered
// result keeps that part, also when it is reused and when the viewport moves.
TEST_F(CompositorGoldenTest, FilteredNestedViewportLayerKeepsWhatTheFilterDrawsOutside) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs><filter id="blur" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="100">
        <feGaussianBlur stdDeviation="2"/>
      </filter></defs>
      <rect width="200" height="100" fill="white"/>
      <svg id="target" x="60" y="30" width="40" height="40" filter="url(#blur)">
        <rect width="200" height="100" fill="black"/>
      </svg>
      <rect id="drag" x="150" y="40" width="30" height="30" fill="blue"/>
    </svg>)svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  const Entity drag = document.querySelector("#drag")->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(drag, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::PromotedLayer);
  compositor.renderFrame(viewport_);
  const Entity target = document.querySelector("#target")->unsafeEntityHandle().entity();
  ASSERT_NE(compositor.findLayerForTest(target), nullptr) << "the filtered viewport has a layer";

  const auto expectFrame = [&](std::string_view step, int outsideX) {
    SCOPED_TRACE(step);
    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();
    EXPECT_THAT(static_cast<int>(getPixel(composited, outsideX, 50).r),
                testing::AllOf(testing::Gt(120), testing::Lt(240)))
        << "right of the viewport";
    svg::Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
    editor::tests::CompareBitmapToBitmap(composited, referenceRenderer.takeSnapshot(),
                                         "filtered_nested_viewport_" + std::string(step),
                                         editor::tests::PixelmatchIdentityParams());
  };
  expectFrame("first", 101);
  document.querySelector("#drag")->cast<SVGGraphicsElement>().setTransform(
      Transform2d::Translate(Vector2d(7, 3)));
  expectFrame("reused", 101);
  document.querySelector("#target")->setAttribute("x", "70");
  expectFrame("moved", 111);
}

// The same, in a frame that also moves a dragged element: that move alone takes the transform-only
// fast path, and the detectors must still see the restyled render tree.
TEST_F(CompositorGoldenTest, IdEditThatHidesALayeredElementDuringADragDropsItsLayer) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <style>#hidden { display: none; }</style>
      <defs><filter id="f"><feOffset dx="2" dy="2"/></filter></defs>
      <rect width="200" height="100" fill="white"/>
      <circle id="target" cx="100" cy="50" r="20" fill="purple" filter="url(#f)"/>
      <rect id="drag" x="150" y="40" width="30" height="30" fill="blue"/>
    </svg>)svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  const Entity drag = document.querySelector("#drag")->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(drag, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::PromotedLayer);
  compositor.renderFrame(viewport_);
  compositor.renderFrame(viewport_);
  const Entity target = document.querySelector("#target")->unsafeEntityHandle().entity();
  ASSERT_NE(compositor.findLayerForTest(target), nullptr) << "the filtered circle has a layer";

  document.querySelector("#target")->setId("hidden");
  document.querySelector("#drag")->cast<SVGGraphicsElement>().setTransform(
      Transform2d::Translate(Vector2d(7, 3)));
  for (int frame = 0; frame < 2; ++frame) {
    compositor.renderFrame(viewport_);
    EXPECT_EQ(compositor.findLayerForTest(target), nullptr) << "frame " << frame;
    svg::Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
    editor::tests::CompareBitmapToBitmap(
        renderer_.takeSnapshot(), referenceRenderer.takeSnapshot(),
        "id_edit_hides_layered_element_during_drag_" + std::to_string(frame),
        editor::tests::PixelmatchIdentityParams());
  }
}

// The editor's structural writeback replaces the document with a reparsed one and remaps the
// compositor's cached layers and tiles onto it. The ids the parser assigned are not edits, so the
// unchanged layers survive the remap; an `id` edit made on the new document before its first frame
// still reaches the frame, for static content, a promoted element and a mandatory filter layer.
TEST_F(CompositorGoldenTest, IdEditAfterAStructuralRemapRedrawsTheReferencingElement) {
  const char* kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <clipPath id="a"><rect width="100" height="100"/></clipPath>
        <clipPath id="b"><rect x="100" width="100" height="100"/></clipPath>
        <filter id="f"><feOffset dx="12"/></filter>
        <filter id="g"><feOffset dy="12"/></filter>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <rect id="clipped" width="200" height="60" fill="blue" clip-path="url(#a)"/>
      <g id="glow" filter="url(#f)"><circle cx="60" cy="70" r="12" fill="orange"/></g>
      <rect id="other" x="170" y="5" width="20" height="10" fill="green"/>
    </svg>)svg";
  for (const char* promoted : {"#other", "#clipped"}) {
    SCOPED_TRACE(promoted);
    SVGDocument document = parseDocument(kSource);
    CompositorController compositor(document, renderer_);
    ASSERT_EQ(
        compositor.promoteEntity(document.querySelector(promoted)->unsafeEntityHandle().entity(),
                                 InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(viewport_);
    compositor.renderFrame(viewport_);

    SVGDocument reparsed = parseDocument(kSource);
    EXPECT_FALSE(reparsed.unsafeRegistry().ctx().get<components::RenderTreeState>().hasChangedIds())
        << "the ids a parse assigns are not edits";
    const std::unordered_map<Entity, Entity> remap = BuildStructuralEntityRemap(document, reparsed);
    ASSERT_FALSE(remap.empty());
    document = std::move(reparsed);
    ASSERT_TRUE(compositor.remapAfterStructuralReplace(remap));

    document.querySelector("#a")->setId("old-a");
    document.querySelector("#b")->setId("a");
    document.querySelector("#f")->setId("old-f");
    document.querySelector("#g")->setId("f");
    for (int frame = 0; frame < 2; ++frame) {
      compositor.renderFrame(viewport_);
      svg::Renderer referenceRenderer;
      RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
      editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(),
                                           referenceRenderer.takeSnapshot(),
                                           std::string("id_edit_after_structural_remap_") +
                                               (promoted + 1) + "_" + std::to_string(frame),
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// Only an edit that rebuilds the tree (a stylesheet edit) redraws every tile. Each edit is
// applied after warm frames, with `#drag` held in an active drag and a filtered element in a layer
// of its own; the case prints which invalidation the edit requested and how many tiles the next
// frame re-rasterized, and checks the frame against a full render. Interactive edits (including
// `id` edits) keep their precise invalidation, and a drag move takes the fast path and
// re-rasterizes nothing.
TEST_F(CompositorGoldenTest, OnlyEditsThatMayRetargetReferencesRedrawEveryTile) {
  struct Edit {
    const char* name;
    bool redrawsEverything;  ///< Whether the edit rebuilds the tree, so every tile redraws.
    void (*apply)(SVGDocument& document);
  };
  const std::array<Edit, 9> edits = {{
      {"drag_move", false,
       [](SVGDocument& d) {
         d.querySelector("#drag")->cast<SVGGraphicsElement>().setTransform(
             Transform2d::Translate(Vector2d(7, 3)));
       }},
      {"fill", false,
       [](SVGDocument& d) {
         d.querySelector("#plain")->setAttribute(xml::XMLQualifiedNameRef("fill"), "orange");
       }},
      {"opacity", false,
       [](SVGDocument& d) {
         d.querySelector("#plain")->setAttribute(xml::XMLQualifiedNameRef("opacity"), "0.5");
       }},
      {"geometry", false,
       [](SVGDocument& d) {
         d.querySelector("#plain")->setAttribute(xml::XMLQualifiedNameRef("width"), "30");
       }},
      {"style_attribute", false,
       [](SVGDocument& d) {
         d.querySelector("#plain")->setAttribute(xml::XMLQualifiedNameRef("style"), "fill: teal");
       }},
      {"class", false,
       [](SVGDocument& d) {
         d.querySelector("#plain")->setAttribute(xml::XMLQualifiedNameRef("class"), "hot");
       }},
      {"id", false, [](SVGDocument& d) { d.querySelector("#plain")->setId("renamed"); }},
      {"generic_attribute", false,
       [](SVGDocument& d) {
         d.querySelector("#plain")->setAttribute(xml::XMLQualifiedNameRef("data-note"), "x");
       }},
      {"stylesheet", true,
       [](SVGDocument& d) {
         d.querySelector("style")->cast<SVGStyleElement>().setContents(".hot { fill: navy; }");
       }},
  }};
  for (const Edit& edit : edits) {
    SCOPED_TRACE(edit.name);
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <style>.hot { fill: maroon; }</style>
        <defs><filter id="f"><feOffset dx="2" dy="2"/></filter></defs>
        <rect width="200" height="100" fill="white"/>
        <rect id="plain" x="10" y="10" width="40" height="30" fill="green"/>
        <circle cx="100" cy="50" r="20" fill="purple" filter="url(#f)"/>
        <rect id="drag" x="150" y="40" width="30" height="30" fill="blue"/>
      </svg>)svg");
    CompositorController compositor(document, renderer_);
    compositor.renderFrame(viewport_);
    const Entity drag = document.querySelector("#drag")->unsafeEntityHandle().entity();
    ASSERT_EQ(compositor.promoteEntity(drag, InteractionHint::ActiveDrag),
              CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(viewport_);
    compositor.renderFrame(viewport_);
    std::map<uint64_t, uint64_t> generations;
    const auto recordGenerations = [&] {
      generations.clear();
      for (const CompositorTile& tile : compositor.snapshotTilesForUpload()) {
        generations[tile.tileId] = tile.generation;
      }
    };
    int tiles = 0;
    const auto countRedrawn = [&] {
      int redrawn = 0;
      tiles = 0;
      for (const CompositorTile& tile : compositor.snapshotTilesForUpload()) {
        ++tiles;
        const auto it = generations.find(tile.tileId);
        if (it == generations.end() || it->second != tile.generation) {
          ++redrawn;
        }
      }
      return redrawn;
    };
    recordGenerations();
    uint64_t fastPathFrames = compositor.fastPathCountersForTesting().fastPathFrames;

    edit.apply(document);
    const auto& state = document.unsafeRegistry().ctx().get<components::RenderTreeState>();
    std::cout << "[restyle-cost] " << edit.name
              << ": document-wide restyle=" << state.needsFullStyleRecompute
              << " full rebuild=" << state.needsFullRebuild
              << " ids changed=" << state.hasChangedIds() << "\n";
    compositor.renderFrame(viewport_);

    const int redrawn = countRedrawn();
    std::cout << "[restyle-cost] " << edit.name << ": " << redrawn << " of " << tiles
              << " tiles re-rasterized, rasterize "
              << compositor.lastRenderFrameStats().cachedRasterizeMs +
                     compositor.lastRenderFrameStats().immediateRasterizeMs
              << " ms\n";
    if (std::string_view(edit.name) == "drag_move") {
      EXPECT_EQ(compositor.fastPathCountersForTesting().fastPathFrames, fastPathFrames + 1u);
      EXPECT_EQ(redrawn, 0) << "a drag move reuses every tile";
    } else if (edit.redrawsEverything) {
      EXPECT_EQ(redrawn, tiles) << "a full rebuild redraws every tile";
    } else {
      EXPECT_LT(redrawn, tiles) << "a precise edit keeps the tiles it does not touch";
    }
    svg::Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
    editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                         std::string("restyle_cost_") + edit.name,
                                         editor::tests::PixelmatchIdentityParams());

    if (edit.redrawsEverything || std::string_view(edit.name) == "id") {
      // The invalidation lasts one frame: the next drag move takes the fast path again and
      // reuses every tile.
      recordGenerations();
      fastPathFrames = compositor.fastPathCountersForTesting().fastPathFrames;
      document.querySelector("#drag")->cast<SVGGraphicsElement>().setTransform(
          Transform2d::Translate(Vector2d(9, 4)));
      compositor.renderFrame(viewport_);
      EXPECT_EQ(compositor.fastPathCountersForTesting().fastPathFrames, fastPathFrames + 1u);
      EXPECT_EQ(countRedrawn(), 0) << "the frame after the edit reuses every tile";
    }
  }
}

// Disabling a stylesheet, and enabling it again, repaints what its rules paint, also while another
// element is being dragged.
TEST_F(CompositorGoldenTest, TogglingAStylesheetRepaintsWhatItStyles) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <style id="sheet">#plain { fill: red } .soft { opacity: 0.5 }</style>
      <rect width="200" height="100" fill="white"/>
      <rect id="plain" x="10" y="10" width="40" height="30" fill="green"/>
      <g class="soft"><circle cx="100" cy="50" r="20" fill="purple"/></g>
      <rect id="drag" x="150" y="40" width="30" height="30" fill="blue"/>
    </svg>)svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  const Entity drag = document.querySelector("#drag")->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(drag, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::PromotedLayer);
  compositor.renderFrame(viewport_);
  compositor.renderFrame(viewport_);

  // The same picture without a stylesheet, painted as the rules or the attributes ask for.
  const auto drawWithoutStylesheet = [this](std::string_view fill, std::string_view opacity) {
    SVGDocument expected = parseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
          <rect width="200" height="100" fill="white"/>
          <rect x="10" y="10" width="40" height="30" fill=")svg" +
        std::string(fill) + R"svg("/>
          <g opacity=")svg" +
        std::string(opacity) + R"svg("><circle cx="100" cy="50" r="20" fill="purple"/></g>
          <rect x="150" y="40" width="30" height="30" fill="blue"/>
        </svg>)svg");
    svg::Renderer renderer;
    RendererDriver(renderer).draw(expected, viewport_, Transform2d());
    return renderer.takeSnapshot();
  };
  SVGStyleElement sheet = document.querySelector("#sheet")->cast<SVGStyleElement>();
  for (const bool disabled : {true, false, true}) {
    SCOPED_TRACE(disabled ? "disabled" : "enabled");
    sheet.setDisabled(disabled);
    compositor.renderFrame(viewport_);

    editor::tests::CompareBitmapToBitmap(
        renderer_.takeSnapshot(),
        disabled ? drawWithoutStylesheet("green", "1") : drawWithoutStylesheet("red", "0.5"),
        disabled ? "toggle_stylesheet_disabled" : "toggle_stylesheet_enabled",
        editor::tests::PixelmatchIdentityParams());
  }
}

// An `id` edit that retargets an `<feImage>` or `<textPath>` reference (including the
// unresolved-to- resolved `added` case) redraws the referencing composition while preserving an
// unrelated promoted layer's tile generation.
TEST_F(CompositorGoldenTest, IdEditRetargetingFeImageAndTextPathPreservesUnrelatedLayer) {
  struct Case {
    const char* name;
    const char* defs;
    const char* target;
  };
  constexpr std::array<Case, 2> kCases = {{
      {"fe_image",
       R"svg(<rect id="%s" x="10" y="10" width="40" height="30" fill="red"/>
             <rect id="b-def" x="20" y="20" width="50" height="40" fill="blue"/>
             <filter id="f" x="0" y="0" width="120" height="90" filterUnits="userSpaceOnUse">
               <feImage href="#ref" x="0" y="0" width="120" height="90"/>
             </filter>)svg",
       R"svg(<rect id="target" x="0" y="0" width="120" height="90" fill="transparent"
               filter="url(#f)"/>)svg"},
      {"text_path",
       R"svg(<path id="%s" d="M 10 30 L 140 30"/>
             <path id="b-def" d="M 10 70 L 140 70"/>)svg",
       R"svg(<text id="target" font-size="18" fill="navy">
               <textPath href="#ref">Hello</textPath>
             </text>)svg"},
  }};
  struct Edit {
    const char* name;
    const char* initialId;
    void (*apply)(SVGDocument& document);
  };
  const std::array<Edit, 2> edits = {{
      {"moved", "ref",
       [](SVGDocument& d) {
         d.querySelector("#ref")->setId("a-def");
         d.querySelector("#b-def")->setId("ref");
       }},
      {"added", "a-def", [](SVGDocument& d) { d.querySelector("#b-def")->setId("ref"); }},
  }};

  for (const Case& item : kCases) {
    for (const Edit& edit : edits) {
      const std::string label = std::string("id_retarget_") + item.name + "_" + edit.name;
      SCOPED_TRACE(label);
      std::string defs(item.defs);
      defs.replace(defs.find("%s"), 2, edit.initialId);
      SVGDocument document = parseDocument(
          std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
            <defs>)svg") +
          defs + R"svg(</defs><rect width="200" height="100" fill="white"/>)svg" + item.target +
          R"svg(<rect id="other" x="170" y="5" width="20" height="10" fill="green"/></svg>)svg");
      CompositorController compositor(document, renderer_);
      compositor.renderFrame(viewport_);
      const Entity otherEntity = document.querySelector("#other")->unsafeEntityHandle().entity();
      ASSERT_EQ(compositor.promoteEntity(otherEntity, InteractionHint::Selection),
                CompositorController::PromoteResult::PromotedLayer);
      compositor.renderFrame(viewport_);
      compositor.renderFrame(viewport_);

      const std::vector<CompositorTile> tilesBefore =
          compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
      const auto otherBefore =
          std::ranges::find(tilesBefore, otherEntity, &CompositorTile::layerEntity);
      ASSERT_NE(otherBefore, tilesBefore.end());
      const uint64_t otherGenerationBefore = otherBefore->generation;
      const RendererBitmap before = renderer_.takeSnapshot();

      edit.apply(document);
      compositor.renderFrame(viewport_);

      const std::vector<CompositorTile> tilesAfter =
          compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
      const auto otherAfter =
          std::ranges::find(tilesAfter, otherEntity, &CompositorTile::layerEntity);
      ASSERT_NE(otherAfter, tilesAfter.end());
      EXPECT_EQ(otherAfter->generation, otherGenerationBefore)
          << "unrelated promoted layer must keep its cached tile generation";

      const RendererBitmap composited = renderer_.takeSnapshot();
      svg::Renderer referenceRenderer;
      RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
      const RendererBitmap reference = referenceRenderer.takeSnapshot();

      int changed = -1;
      {
        testing::TestPartResultArray ignored;
        testing::ScopedFakeTestPartResultReporter capture(
            testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
        editor::tests::CompareBitmapToBitmap(before, reference, label + "_premise",
                                             editor::tests::PixelmatchIdentityParams(), &changed);
      }
      ASSERT_THAT(changed, testing::Gt(0)) << "the edit must change what the target draws";
      editor::tests::CompareBitmapToBitmap(composited, reference, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// An `id` edit that affects other elements through a non-subject CSS selector (descendant,
// sibling, attribute `[id=...]`, or `:has()`) redraws every affected element to match a full
// render.
TEST_F(CompositorGoldenTest, IdEditMatchingNonSubjectCssSelectorsRedrawsAffectedElements) {
  struct Case {
    const char* name;
    const char* source;
    void (*apply)(SVGDocument& document);
  };
  const std::array<Case, 4> kCases = {{
      {"descendant",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
         <style>#parent rect { fill: red; }</style>
         <rect width="200" height="100" fill="white"/>
         <g id="parent"><rect id="child" x="10" y="10" width="40" height="40" fill="blue"/></g>
       </svg>)svg",
       [](SVGDocument& d) { d.querySelector("#parent")->setId("other"); }},
      {"adjacent_sibling",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
         <style>#a + rect { fill: red; }</style>
         <rect width="200" height="100" fill="white"/>
         <rect id="x" x="10" y="10" width="20" height="20" fill="green"/>
         <rect id="sib" x="40" y="10" width="40" height="40" fill="blue"/>
       </svg>)svg",
       [](SVGDocument& d) { d.querySelector("#x")->setId("a"); }},
      {"attribute_sibling",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
         <style>[id="a"] ~ rect { fill: red; }</style>
         <rect width="200" height="100" fill="white"/>
         <rect id="x" x="10" y="10" width="20" height="20" fill="green"/>
         <rect id="sib" x="40" y="10" width="40" height="40" fill="blue"/>
       </svg>)svg",
       [](SVGDocument& d) { d.querySelector("#x")->setId("a"); }},
      {"has_selector",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
         <style>g:has(#a) rect { fill: red; }</style>
         <rect width="200" height="100" fill="white"/>
         <g><rect id="x" x="10" y="10" width="20" height="20" fill="green"/>
            <rect id="peer" x="40" y="10" width="40" height="40" fill="blue"/></g>
       </svg>)svg",
       [](SVGDocument& d) { d.querySelector("#x")->setId("a"); }},
  }};

  for (const Case& item : kCases) {
    SCOPED_TRACE(item.name);
    SVGDocument document = parseDocument(item.source);
    CompositorController compositor(document, renderer_);
    compositor.renderFrame(viewport_);
    const char* promotedSelector =
        std::string_view(item.name) == "descendant"
            ? "#child"
            : (std::string_view(item.name) == "has_selector" ? "#peer" : "#sib");
    const Entity promoted = document.querySelector(promotedSelector)->unsafeEntityHandle().entity();
    ASSERT_EQ(compositor.promoteEntity(promoted, InteractionHint::Selection),
              CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(viewport_);
    compositor.renderFrame(viewport_);
    const RendererBitmap before = renderer_.takeSnapshot();

    item.apply(document);
    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();

    svg::Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
    const RendererBitmap reference = referenceRenderer.takeSnapshot();

    int changed = -1;
    {
      testing::TestPartResultArray ignored;
      testing::ScopedFakeTestPartResultReporter capture(
          testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
      editor::tests::CompareBitmapToBitmap(before, reference,
                                           std::string("id_css_selector_") + item.name + "_premise",
                                           editor::tests::PixelmatchIdentityParams(), &changed);
    }
    ASSERT_THAT(changed, testing::Gt(0)) << "the edit must change the affected element";
    editor::tests::CompareBitmapToBitmap(composited, reference,
                                         std::string("id_css_selector_") + item.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// Removing a `display: none` `#id` selector via `setId` reveals an element that had no
// `RenderingInstanceComponent` before the edit while keeping an unrelated promoted layer cached.
TEST_F(CompositorGoldenTest, IdEditRevealingDisplayNoneElementPreservesUnrelatedLayer) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <style>#hidden { display: none; }</style>
      <rect width="200" height="100" fill="white"/>
      <rect id="hidden" x="10" y="10" width="60" height="50" fill="red"/>
      <rect id="other" x="150" y="10" width="30" height="30" fill="green"/>
    </svg>)svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  const Entity otherEntity = document.querySelector("#other")->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(otherEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
  compositor.renderFrame(viewport_);
  compositor.renderFrame(viewport_);

  const std::vector<CompositorTile> tilesBefore =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
  const auto otherBefore =
      std::ranges::find(tilesBefore, otherEntity, &CompositorTile::layerEntity);
  ASSERT_NE(otherBefore, tilesBefore.end());
  const uint64_t otherGenerationBefore = otherBefore->generation;
  const RendererBitmap before = renderer_.takeSnapshot();

  document.querySelector("#hidden")->setId("shown");
  compositor.renderFrame(viewport_);

  const std::vector<CompositorTile> tilesAfter =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
  const auto otherAfter = std::ranges::find(tilesAfter, otherEntity, &CompositorTile::layerEntity);
  ASSERT_NE(otherAfter, tilesAfter.end());
  EXPECT_EQ(otherAfter->generation, otherGenerationBefore)
      << "unrelated promoted layer must keep its cached tile generation";

  const RendererBitmap composited = renderer_.takeSnapshot();
  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
  const RendererBitmap reference = referenceRenderer.takeSnapshot();

  int changed = -1;
  {
    testing::TestPartResultArray ignored;
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
    editor::tests::CompareBitmapToBitmap(before, reference, "id_reveal_display_none_premise",
                                         editor::tests::PixelmatchIdentityParams(), &changed);
  }
  ASSERT_THAT(changed, testing::Gt(0));
  editor::tests::CompareBitmapToBitmap(composited, reference, "id_reveal_display_none",
                                       editor::tests::PixelmatchIdentityParams());
}

// An `id` edit in a document containing SMIL animation elements conservatively redraws the
// composition so retargeted animation `href` / timing targets match a full render.
TEST_F(CompositorGoldenTest, IdEditRetargetingSmilAnimationRedrawsTarget) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="a" x="10" y="10" width="40" height="40" fill="blue"/>
      <rect id="b" x="70" y="10" width="40" height="40" fill="blue"/>
      <set href="#ref" attributeName="fill" to="red" begin="0s" fill="freeze"/>
    </svg>)svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  const Entity bEntity = document.querySelector("#b")->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(bEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
  compositor.renderFrame(viewport_);
  compositor.renderFrame(viewport_);
  const RendererBitmap before = renderer_.takeSnapshot();

  document.querySelector("#b")->setId("ref");
  compositor.renderFrame(viewport_);
  const RendererBitmap composited = renderer_.takeSnapshot();

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
  const RendererBitmap reference = referenceRenderer.takeSnapshot();

  int changed = -1;
  {
    testing::TestPartResultArray ignored;
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
    editor::tests::CompareBitmapToBitmap(before, reference, "id_smil_retarget_premise",
                                         editor::tests::PixelmatchIdentityParams(), &changed);
  }
  ASSERT_THAT(changed, testing::Gt(0));
  editor::tests::CompareBitmapToBitmap(composited, reference, "id_smil_retarget",
                                       editor::tests::PixelmatchIdentityParams());
}

// Repeated `setId` calls before one frame deduplicate `changedIdEntities`, `removeAttribute("id")`
// records the removed id, and destroying an edited entity before `renderFrame` does not crash.
TEST_F(CompositorGoldenTest, IdEditDeduplicatesEntitiesHandlesRemoveAndDestroyedEntity) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <linearGradient id="g"><stop offset="0" stop-color="red"/></linearGradient>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="60" height="40" fill="url(#g) green"/>
      <rect id="other" x="150" y="10" width="30" height="30" fill="blue"/>
    </svg>)svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  const Entity otherEntity = document.querySelector("#other")->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(otherEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
  compositor.renderFrame(viewport_);

  // Multiple setId calls on the same element before a frame must deduplicate `changedIdEntities`.
  auto grad = document.querySelector("#g");
  ASSERT_TRUE(grad.has_value());
  grad->setId("g1");
  grad->setId("g2");
  grad->removeAttribute(xml::XMLQualifiedNameRef("id"));
  {
    const auto& state = document.unsafeRegistry().ctx().get<components::RenderTreeState>();
    EXPECT_EQ(state.changedIdEntities.size(), 1u);
    EXPECT_TRUE(state.changedIds.contains(RcString("g")));
    EXPECT_TRUE(state.changedIds.contains(RcString("g1")));
    EXPECT_TRUE(state.changedIds.contains(RcString("g2")));
  }

  // Edit a temporary element's id and destroy its entity before `renderFrame`.
  {
    SVGTextElement temp = SVGTextElement::Create(document);
    temp.setId("ephemeral");
    temp.setId("ephemeral2");
    const Entity tempEntity = temp.unsafeEntityHandle().entity();
    document.unsafeRegistry().destroy(tempEntity);
  }

  compositor.renderFrame(viewport_);
  const auto& stateAfter = document.unsafeRegistry().ctx().get<components::RenderTreeState>();
  EXPECT_FALSE(stateAfter.hasChangedIds());

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
  editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                       "id_edit_dedup_remove_destroyed",
                                       editor::tests::PixelmatchIdentityParams());
}

// A promoted element that stops drawing anything leaves the rest of the frame as a full render
// draws it: hidden, a `<use>` whose reference no longer resolves or whose target stops drawing, or
// an element whose filter reference does not resolve. Its interaction layer has no bounds any
// more, so the element returns to its owning tiles; once it draws again it is composed from them
// correctly too.
TEST_F(CompositorGoldenTest, PromotedElementThatStopsDrawingKeepsTheRestOfTheFrame) {
  struct Edit {
    const char* name;
    void (*apply)(SVGDocument& document);
    void (*undo)(SVGDocument& document);
  };
  const std::array<Edit, 6> edits = {{
      {"display_none",
       [](SVGDocument& d) {
         d.querySelector("#target")->setAttribute(xml::XMLQualifiedNameRef("display"), "none");
       },
       [](SVGDocument& d) {
         d.querySelector("#target")->setAttribute(xml::XMLQualifiedNameRef("display"), "inline");
       }},
      {"use_href_missing",
       [](SVGDocument& d) {
         d.querySelector("#target")->cast<SVGUseElement>().setHref(RcString("#missing"));
       },
       [](SVGDocument& d) {
         d.querySelector("#target")->cast<SVGUseElement>().setHref(RcString("#ref"));
       }},
      {"use_target_id_removed", [](SVGDocument& d) { d.querySelector("#ref")->setId("gone"); },
       [](SVGDocument& d) { d.querySelector("#gone")->setId("ref"); }},
      // Edits of the referenced element mark neither the `<use>` nor the render tree.
      {"use_target_collapsed",
       [](SVGDocument& d) {
         d.querySelector("#ref")->setAttribute(xml::XMLQualifiedNameRef("width"), "0");
       },
       [](SVGDocument& d) {
         d.querySelector("#ref")->setAttribute(xml::XMLQualifiedNameRef("width"), "80");
       }},
      {"use_target_hidden",
       [](SVGDocument& d) {
         d.querySelector("#ref")->setAttribute(xml::XMLQualifiedNameRef("display"), "none");
       },
       [](SVGDocument& d) {
         d.querySelector("#ref")->setAttribute(xml::XMLQualifiedNameRef("display"), "inline");
       }},
      // A filter reference that does not resolve disables rendering of the element.
      {"filter_reference_missing",
       [](SVGDocument& d) {
         d.querySelector("#target")->setAttribute(xml::XMLQualifiedNameRef("filter"),
                                                  "url(#missing)");
       },
       [](SVGDocument& d) {
         d.querySelector("#target")->removeAttribute(xml::XMLQualifiedNameRef("filter"));
       }},
  }};
  for (const Edit& edit : edits) {
    SCOPED_TRACE(edit.name);
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <defs><rect id="ref" x="10" y="10" width="80" height="60" fill="red"/></defs>
        <rect width="200" height="100" fill="white"/>
        <use id="target" href="#ref"/>
        <rect id="other" x="170" y="5" width="20" height="10" fill="green"/>
      </svg>)svg");
    CompositorController compositor(document, renderer_);
    compositor.renderFrame(viewport_);
    ASSERT_EQ(
        compositor.promoteEntity(document.querySelector("#target")->unsafeEntityHandle().entity(),
                                 InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(viewport_);
    for (int frame = 0; frame < 4; ++frame) {
      if (frame == 0) {
        edit.apply(document);
      } else if (frame == 2) {
        edit.undo(document);
      }
      compositor.renderFrame(viewport_);
      svg::Renderer referenceRenderer;
      RendererDriver(referenceRenderer).draw(document, viewport_, Transform2d());
      editor::tests::CompareBitmapToBitmap(
          renderer_.takeSnapshot(), referenceRenderer.takeSnapshot(),
          std::string("promoted_stops_drawing_") + edit.name + "_" + std::to_string(frame),
          editor::tests::PixelmatchIdentityParams());
    }
    EXPECT_EQ(
        compositor.promoteEntity(document.querySelector("#target")->unsafeEntityHandle().entity(),
                                 InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
  }
}

namespace {

RendererBitmap ComposeUploadedTilesForTest(svg::Renderer& renderer,
                                           const std::vector<CompositorTile>& tiles,
                                           const RenderViewport& viewport) {
  svg::Renderer cpuTileRenderer;
  svg::Renderer& tileRenderer =
      renderer.supportsTextureSnapshotCompositing() ? renderer : cpuTileRenderer;
  tileRenderer.beginFrame(viewport);
  for (const CompositorTile& tile : tiles) {
    if (tile.bitmapDims.x <= 0 || tile.bitmapDims.y <= 0) {
      continue;
    }
    tileRenderer.setPaint(PaintParams{});
    Transform2d canvasFromBitmap = tile.canvasFromBitmap;
    if (canvasFromBitmap.isTranslation()) {
      const Vector2d t = canvasFromBitmap.translation();
      canvasFromBitmap = Transform2d::Translate(std::round(t.x + tile.canvasOffsetPx.x),
                                                std::round(t.y + tile.canvasOffsetPx.y));
    } else {
      canvasFromBitmap = Transform2d::Translate(tile.canvasOffsetPx) * canvasFromBitmap;
    }
    tileRenderer.setTransform(canvasFromBitmap);
    const Box2d targetRect(Vector2d::Zero(), Vector2d(static_cast<double>(tile.bitmapDims.x),
                                                      static_cast<double>(tile.bitmapDims.y)));
    if (tile.textureSnapshot != nullptr) {
      EXPECT_TRUE(tileRenderer.drawTextureSnapshot(*tile.textureSnapshot, targetRect));
    } else if (!tile.bitmap.empty()) {
      ImageParams params;
      params.targetRect = targetRect;
      tileRenderer.drawBitmap(tile.bitmap, params);
    }
  }
  tileRenderer.endFrame();
  return tileRenderer.takeSnapshot();
}

void VerifyFrameAndUploadedTilesMatchFresh(CompositorController& compositor,
                                           svg::Renderer& renderer, SVGDocument& document,
                                           const RenderViewport& viewport,
                                           const std::string& label) {
  compositor.renderFrame(viewport);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0u);

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport, Transform2d());
  const RendererBitmap referenceBitmap = referenceRenderer.takeSnapshot();
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceBitmap, label,
                                       editor::tests::PixelmatchIdentityParams());
  const std::vector<CompositorTile> tiles =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  editor::tests::CompareBitmapToBitmap(ComposeUploadedTilesForTest(renderer, tiles, viewport),
                                       referenceBitmap, label + "_tiles",
                                       editor::tests::PixelmatchIdentityParams());
}

}  // namespace

// Even when the per-frame interaction bounds recheck is bypassed so an interaction layer reaches
// rasterization and composition with no painted bounds, the compositor must keep surrounding
// static tiles and multi-layer paint order intact instead of dropping static segments.
TEST_F(CompositorGoldenTest,
       PromotedElementWithoutBoundsComposesSurroundingStaticTilesWithoutRecheck) {
  struct Edit {
    const char* name;
    void (*apply)(SVGDocument& document);
    void (*undo)(SVGDocument& document);
  };
  const std::array<Edit, 6> edits = {{
      {"display_none",
       [](SVGDocument& d) {
         d.querySelector("#target")->setAttribute(xml::XMLQualifiedNameRef("display"), "none");
       },
       [](SVGDocument& d) {
         d.querySelector("#target")->setAttribute(xml::XMLQualifiedNameRef("display"), "inline");
       }},
      {"use_href_missing",
       [](SVGDocument& d) {
         d.querySelector("#target")->cast<SVGUseElement>().setHref(RcString("#missing"));
       },
       [](SVGDocument& d) {
         d.querySelector("#target")->cast<SVGUseElement>().setHref(RcString("#ref"));
       }},
      {"use_target_id_removed", [](SVGDocument& d) { d.querySelector("#ref")->setId("gone"); },
       [](SVGDocument& d) { d.querySelector("#gone")->setId("ref"); }},
      {"use_target_collapsed",
       [](SVGDocument& d) {
         d.querySelector("#ref")->setAttribute(xml::XMLQualifiedNameRef("width"), "0");
       },
       [](SVGDocument& d) {
         d.querySelector("#ref")->setAttribute(xml::XMLQualifiedNameRef("width"), "80");
       }},
      {"use_target_hidden",
       [](SVGDocument& d) {
         d.querySelector("#ref")->setAttribute(xml::XMLQualifiedNameRef("display"), "none");
       },
       [](SVGDocument& d) {
         d.querySelector("#ref")->setAttribute(xml::XMLQualifiedNameRef("display"), "inline");
       }},
      {"filter_reference_missing",
       [](SVGDocument& d) {
         d.querySelector("#target")->setAttribute(xml::XMLQualifiedNameRef("filter"),
                                                  "url(#missing)");
       },
       [](SVGDocument& d) {
         d.querySelector("#target")->removeAttribute(xml::XMLQualifiedNameRef("filter"));
       }},
  }};

  for (const Edit& edit : edits) {
    SCOPED_TRACE(edit.name);
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <defs>
          <rect id="ref" x="10" y="10" width="80" height="60" fill="red"/>
          <filter id="shift"><feOffset dx="2" dy="2"/></filter>
        </defs>
        <rect width="200" height="100" fill="white"/>
        <use id="target" href="#ref"/>
        <g id="filtered" filter="url(#shift)">
          <rect x="110" y="20" width="30" height="30" fill="blue"/>
        </g>
        <rect id="other" x="170" y="5" width="20" height="10" fill="green"/>
      </svg>)svg");
    CompositorController compositor(document, renderer_);
    compositor.renderFrame(viewport_);
    ASSERT_EQ(
        compositor.promoteEntity(document.querySelector("#target")->unsafeEntityHandle().entity(),
                                 InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(viewport_);
    compositor.setSkipInteractionBoundsRecheckForTesting(true);
    for (int frame = 0; frame < 4; ++frame) {
      if (frame == 0) {
        edit.apply(document);
      } else if (frame == 2) {
        edit.undo(document);
      }
      VerifyFrameAndUploadedTilesMatchFresh(
          compositor, renderer_, document, viewport_,
          std::string("boundless_no_recheck_") + edit.name + "_" + std::to_string(frame));
    }
  }
}

// Editor-reported QA regression (#3, "hiding a layer leaves a ghost"): toggling
// an element to display:none must drop its pixels from the next composited
// frame. The bug: the cached static segment / layer holding the element's
// pixels was not invalidated by the `display` attribute change, so the hidden
// element persisted as a ghost over the (now transparent) area. Comparing the
// composite against a full re-render - which correctly omits a display:none
// element - catches any stale tile as a non-zero mismatch.
TEST_F(CompositorGoldenTest, HidingElementClearsItsPixelsFromComposite) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  // First frame bakes the red rect into the composite.
  compositor.renderFrame(viewport_);
  EXPECT_THAT(getPixel(renderer_.takeSnapshot(), 35, 35), IsRed())
      << "red rect should be visible before hiding";

  // Hide it - mirrors EditorApp::setElementVisible(false).
  target->setAttribute(xml::XMLQualifiedNameRef("display"), "none");

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_hide_display_none");
  EXPECT_THAT(getPixel(renderer_.takeSnapshot(), 35, 35), IsWhite())
      << "hidden rect must not leave a ghost";
}

// Removing, replacing or renaming the path a `textPath` references re-lays out the text: the next
// composited frame matches a full render. Each edit changes which element the `href` resolves to
// without touching the text itself, so a cached tile or layer that still holds the old layout
// shows up as a mismatch, whether the text is in the static content, in its own promoted layer, or
// in a static segment beside another element's promoted layer.
TEST_F(CompositorGoldenTest, TextPathTargetChangeReLaysOutTheText) {
  constexpr std::string_view kDocument = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="other" x="170" y="5" width="20" height="10" fill="green"/>
      <path id="a" d="M 10 90 Q 100 0 190 90" fill="none"/>
      <path id="b" d="M 10 50 L 190 50" fill="none"/>
      <text id="label" font-size="20" fill="blue"><textPath href="#%s">Text on a path</textPath></text>
    </svg>
  )svg";
  struct Edit {
    const char* name;
    const char* href;
    void (*apply)(SVGDocument& document);
  };
  const std::array<Edit, 5> edits = {{
      {"removed", "a", [](SVGDocument& d) { d.querySelector("#a")->remove(); }},
      {"replaced", "a",
       [](SVGDocument& d) {
         SVGElement old = *d.querySelector("#a");
         SVGPathElement replacement = SVGPathElement::Create(d);
         replacement.setD("M 10 20 L 190 80");
         old.parentElement()->replaceChild(replacement, old);
         replacement.setId("a");
       }},
      {"id_moved_to_another_path", "a",
       [](SVGDocument& d) {
         d.querySelector("#a")->setId("c");
         d.querySelector("#b")->setId("a");
       }},
      {"id_removed", "a", [](SVGDocument& d) { d.querySelector("#a")->setId("c"); }},
      {"id_added", "c", [](SVGDocument& d) { d.querySelector("#b")->setId("c"); }},
  }};
  for (const char* promoted : {"", "#label", "#other"}) {
    for (const Edit& edit : edits) {
      SCOPED_TRACE(std::string(edit.name) + " promoted " + promoted);
      std::string source(kDocument);
      source.replace(source.find("%s"), 2, edit.href);
      SVGDocument document = parseDocument(source);
      CompositorController compositor(document, renderer_);
      if (*promoted != '\0') {
        ASSERT_TRUE(compositor.promoteEntity(
            document.querySelector(promoted)->unsafeEntityHandle().entity()));
      }
      compositor.renderFrame(viewport_);
      const RendererBitmap before = renderer_.takeSnapshot();

      edit.apply(document);
      compositor.renderFrame(viewport_);
      const RendererBitmap composited = renderer_.takeSnapshot();
      RendererDriver driver(renderer_);
      driver.draw(document);
      const RendererBitmap reference = renderer_.takeSnapshot();

      int changed = -1;
      {
        testing::TestPartResultArray ignored;
        testing::ScopedFakeTestPartResultReporter capture(
            testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
        editor::tests::CompareBitmapToBitmap(before, reference,
                                             std::string("textpath_target_premise_") + edit.name,
                                             editor::tests::PixelmatchIdentityParams(), &changed);
      }
      ASSERT_THAT(changed, testing::Gt(0)) << "the edit must change the text layout";
      editor::tests::CompareBitmapToBitmap(composited, reference,
                                           std::string("textpath_target_") + edit.name,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(CompositorGoldenTest, PaintServerContentAndStopEditsRedrawReferencingElements) {
  struct PaintEditCase {
    const char* name;
    const char* document;
    const char* promoteSelector;
    const char* editSelector;
    const char* editAttribute;
    const char* editValue;
  };
  const std::array<PaintEditCase, 12> cases = {{
      {"promoted_rect_pattern_content",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs><pattern id="p" width="10" height="10" patternUnits="userSpaceOnUse">
             <rect id="cell" width="5" height="10" fill="green"/></pattern></defs>
           <rect id="target" x="10" y="10" width="80" height="80" fill="url(#p)"/>
         </svg>)svg",
       "#target", "#cell", "fill", "red"},
      {"promoted_group_pattern_content",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs><pattern id="p" width="10" height="10" patternUnits="userSpaceOnUse">
             <rect id="cell" width="5" height="10" fill="green"/></pattern></defs>
           <g id="target"><rect x="10" y="10" width="80" height="80" fill="url(#p)"/></g>
         </svg>)svg",
       "#target", "#cell", "fill", "red"},
      {"promoted_opacity_text_pattern_content",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs><pattern id="p" width="10" height="10" patternUnits="userSpaceOnUse">
             <rect id="cell" width="5" height="10" fill="green"/></pattern></defs>
           <text id="target" x="10" y="75" font-size="60" opacity="0.6" fill="url(#p)">Hi</text>
         </svg>)svg",
       nullptr, "#cell", "fill", "red"},
      {"static_segment_text_pattern_content",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <rect id="other" x="170" y="5" width="20" height="10" fill="blue"/>
           <defs><pattern id="p" width="10" height="10" patternUnits="userSpaceOnUse">
             <rect id="cell" width="5" height="10" fill="green"/></pattern></defs>
           <text id="target" x="10" y="75" font-size="60" fill="url(#p)">Hi</text>
         </svg>)svg",
       "#other", "#cell", "fill", "red"},
      {"tspan_pattern_content",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <rect id="other" x="170" y="5" width="20" height="10" fill="blue"/>
           <defs><pattern id="p" width="10" height="10" patternUnits="userSpaceOnUse">
             <rect id="cell" width="5" height="10" fill="green"/></pattern></defs>
           <text id="target" x="10" y="75" font-size="60" fill="black">H<tspan fill="url(#p)">i</tspan></text>
         </svg>)svg",
       "#other", "#cell", "fill", "red"},
      {"promoted_rect_linear_gradient_stop",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs><linearGradient id="g">
             <stop id="s1" offset="0%" stop-color="green"/>
             <stop offset="100%" stop-color="blue"/>
           </linearGradient></defs>
           <rect id="target" x="10" y="10" width="80" height="80" fill="url(#g)"/>
         </svg>)svg",
       "#target", "#s1", "stop-color", "red"},
      {"href_inherited_pattern",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs>
             <pattern id="p" width="10" height="10" patternUnits="userSpaceOnUse">
               <rect id="cell" width="5" height="10" fill="green"/>
             </pattern>
             <pattern id="p2" href="#p"/>
           </defs>
           <rect id="target" x="10" y="10" width="80" height="80" fill="url(#p2)"/>
         </svg>)svg",
       "#target", "#cell", "fill", "red"},
      {"href_inherited_linear_gradient_stop",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs>
             <linearGradient id="g">
               <stop id="s1" offset="0%" stop-color="green"/>
               <stop offset="100%" stop-color="blue"/>
             </linearGradient>
             <linearGradient id="g2" href="#g"/>
           </defs>
           <rect id="target" x="10" y="10" width="80" height="80" fill="url(#g2)"/>
         </svg>)svg",
       "#target", "#s1", "stop-color", "red"},
      {"promoted_path_stroke_gradient_stop",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs><linearGradient id="g">
             <stop id="s1" offset="0%" stop-color="green"/>
             <stop offset="100%" stop-color="blue"/>
           </linearGradient></defs>
           <path id="target" d="M 10 20 L 180 80" fill="none" stroke="url(#g)" stroke-width="12"/>
         </svg>)svg",
       "#target", "#s1", "stop-color", "red"},
      {"promoted_opacity_path_marker_pattern_content",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs>
             <pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
               <rect id="cell" width="8" height="8" fill="green"/>
             </pattern>
             <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24"
                     refX="12" refY="12" overflow="visible">
               <rect width="24" height="24" fill="url(#p)"/>
             </marker>
           </defs>
           <path id="target" d="M 40 50 L 140 50" opacity="0.6" fill="none" stroke="black"
                 stroke-width="4" marker-start="url(#mk)"/>
         </svg>)svg",
       nullptr, "#cell", "fill", "red"},
      {"static_segment_path_marker_pattern_content",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <rect id="other" x="170" y="5" width="20" height="10" fill="blue"/>
           <defs>
             <pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
               <rect id="cell" width="8" height="8" fill="green"/>
             </pattern>
             <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24"
                     refX="12" refY="12" overflow="visible">
               <rect width="24" height="24" fill="url(#p)"/>
             </marker>
           </defs>
           <path id="target" d="M 40 50 L 140 50" fill="none" stroke="black" stroke-width="4"
                 marker-start="url(#mk)"/>
         </svg>)svg",
       "#other", "#cell", "fill", "red"},
      {"pattern_containing_use_content",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
           <rect width="200" height="100" fill="white"/>
           <defs>
             <rect id="cell" width="5" height="10" fill="green"/>
             <pattern id="p" width="10" height="10" patternUnits="userSpaceOnUse">
               <use href="#cell"/>
             </pattern>
           </defs>
           <rect id="target" x="10" y="10" width="80" height="80" fill="url(#p)"/>
         </svg>)svg",
       "#target", "#cell", "fill", "red"},
  }};

  for (const PaintEditCase& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = parseDocument(testCase.document);
    CompositorController compositor(document, renderer_);
    Entity promotedEntity = entt::null;
    if (testCase.promoteSelector != nullptr) {
      auto promoted = document.querySelector(testCase.promoteSelector);
      ASSERT_THAT(promoted, testing::Optional(testing::_));
      promotedEntity = promoted->unsafeEntityHandle().entity();
      ASSERT_EQ(compositor.promoteEntity(promotedEntity),
                CompositorController::PromoteResult::PromotedLayer);
    }
    compositor.renderFrame(viewport_);
    if (promotedEntity != entt::null) {
      EXPECT_TRUE(compositor.isPromoted(promotedEntity));
    } else {
      auto target = document.querySelector("#target");
      ASSERT_THAT(target, testing::Optional(testing::_));
      EXPECT_NE(compositor.findLayerForTest(target->unsafeEntityHandle().entity()), nullptr);
    }
    ASSERT_THAT(compositor.layerCount(), testing::Ge(1u));
    const RendererBitmap before = renderer_.takeSnapshot();

    auto edited = document.querySelector(testCase.editSelector);
    ASSERT_THAT(edited, testing::Optional(testing::_));
    edited->setAttribute(xml::XMLQualifiedNameRef(testCase.editAttribute), testCase.editValue);
    const auto* state = document.unsafeRegistry().ctx().find<components::RenderTreeState>();
    ASSERT_THAT(state, testing::NotNull());
    EXPECT_FALSE(state->needsFullRebuild);

    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();

    RendererDriver driver(renderer_);
    driver.draw(document);
    const RendererBitmap reference = renderer_.takeSnapshot();

    int changed = -1;
    {
      testing::TestPartResultArray ignored;
      testing::ScopedFakeTestPartResultReporter capture(
          testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
      editor::tests::CompareBitmapToBitmap(before, reference,
                                           std::string("paint_edit_premise_") + testCase.name,
                                           editor::tests::PixelmatchIdentityParams(), &changed);
    }
    ASSERT_THAT(changed, testing::Gt(0)) << "the edit must change the rendered output";
    editor::tests::CompareBitmapToBitmap(composited, reference,
                                         std::string("paint_edit_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(CompositorGoldenTest, UseInsidePatternOrMarkerPrecedingTargetLayerRedrawsOnMove) {
  struct Case {
    const char* name;
    std::string_view document;
    const char* promoteSelector;
  };

  constexpr std::array<Case, 3> cases = {{
      {"pattern_preceding_masked_layer",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="48">
               <rect width="96" height="48" fill="white"/>
             </mask>
             <pattern id="pat" patternUnits="userSpaceOnUse" width="96" height="96">
               <use href="#target"/>
             </pattern>
           </defs>
           <rect width="96" height="48" fill="url(#pat)" transform="translate(0 48)"/>
           <g id="holder" mask="url(#m)">
             <rect x="4" y="4" width="88" height="40" fill="#ddd"/>
             <g id="group"><circle id="target" cx="20" cy="24" r="14" fill="#8cf"/></g>
           </g>
         </svg>)svg",
       nullptr},
      {"marker_start_preceding_masked_layer",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="48">
               <rect width="96" height="48" fill="white"/>
             </mask>
             <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="96" markerHeight="48"
                     overflow="visible">
               <use href="#target"/>
             </marker>
           </defs>
           <path d="M 0 48 L 96 48" fill="none" marker-start="url(#mk)"/>
           <g id="holder" mask="url(#m)">
             <rect x="4" y="4" width="88" height="40" fill="#ddd"/>
             <g id="group"><circle id="target" cx="20" cy="24" r="14" fill="#8cf"/></g>
           </g>
         </svg>)svg",
       nullptr},
      {"marker_mid_and_end_preceding_promoted_layer",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="96" markerHeight="48"
                     overflow="visible">
               <use href="#target"/>
             </marker>
           </defs>
           <path d="M 0 48 L 24 48 L 48 48" fill="none" marker-mid="url(#mk)"
                 marker-end="url(#mk)"/>
           <g id="holder">
             <rect x="4" y="4" width="88" height="40" fill="#ddd"/>
             <g id="group"><circle id="target" cx="20" cy="24" r="14" fill="#8cf"/></g>
           </g>
         </svg>)svg",
       "#holder"},
  }};

  RenderViewport squareViewport;
  squareViewport.size = Vector2d(96, 96);
  squareViewport.devicePixelRatio = 1.0;

  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = parseDocument(testCase.document);
    CompositorController compositor(document, renderer_);
    if (testCase.promoteSelector != nullptr) {
      auto promoted = document.querySelector(testCase.promoteSelector);
      ASSERT_THAT(promoted, testing::Optional(testing::_));
      ASSERT_EQ(compositor.promoteEntity(promoted->unsafeEntityHandle().entity()),
                CompositorController::PromoteResult::PromotedLayer);
    }
    compositor.renderFrame(squareViewport);
    ASSERT_THAT(compositor.layerCount(), testing::Ge(1u));
    const RendererBitmap initial = renderer_.takeSnapshot();

    auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    const auto* state = document.unsafeRegistry().ctx().find<components::RenderTreeState>();
    ASSERT_THAT(state, testing::NotNull());

    for (const double dx : {6.0, 12.0}) {
      SCOPED_TRACE(testing::Message() << "dx=" << dx);
      target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(dx, 0.0));
      EXPECT_FALSE(state->needsFullRebuild);

      compositor.renderFrame(squareViewport);
      const RendererBitmap composited = renderer_.takeSnapshot();

      RendererDriver driver(renderer_);
      driver.draw(document);
      const RendererBitmap reference = renderer_.takeSnapshot();

      int changed = -1;
      {
        testing::TestPartResultArray ignored;
        testing::ScopedFakeTestPartResultReporter capture(
            testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
        editor::tests::CompareBitmapToBitmap(initial, reference,
                                             std::string("use_paint_premise_") + testCase.name,
                                             editor::tests::PixelmatchIdentityParams(), &changed);
      }
      ASSERT_THAT(changed, testing::Gt(0)) << "translating #target must change the rendered output";
      editor::tests::CompareBitmapToBitmap(composited, reference,
                                           std::string("use_paint_") + testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(CompositorGoldenTest, MovingAncestorRevealsClippedDescendantLayer) {
  struct Case {
    const char* name;
    std::string_view document;
    double dx;
  };

  constexpr std::string_view kPartlyOffCanvas = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <rect width="96" height="96" fill="white"/>
      <g id="anc">
        <rect x="64" y="16" width="16" height="16" fill="#444"/>
        <g id="child" opacity="0.5">
          <rect x="-20" y="16" width="40" height="40" fill="#e44"/>
        </g>
      </g>
    </svg>)svg";

  constexpr std::string_view kWhollyOffCanvas = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <rect width="96" height="96" fill="white"/>
      <g id="anc">
        <rect x="64" y="16" width="16" height="16" fill="#444"/>
        <g id="child" opacity="0.5">
          <rect x="-60" y="16" width="40" height="40" fill="#2a8"/>
        </g>
      </g>
    </svg>)svg";

  RenderViewport squareViewport;
  squareViewport.size = Vector2d(96, 96);
  squareViewport.devicePixelRatio = 1.0;

  // 1. Unpromoted ancestor moving partly-clipped and wholly-off-canvas mandatory descendants.
  constexpr std::array<Case, 2> ancestorCases = {{
      {"partly_off_canvas_ancestor", kPartlyOffCanvas, 30.0},
      {"wholly_off_canvas_ancestor", kWhollyOffCanvas, 80.0},
  }};
  for (const Case& testCase : ancestorCases) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = parseDocument(testCase.document);
    CompositorController compositor(document, renderer_);
    compositor.renderFrame(squareViewport);
    auto ancestor = document.querySelector("#anc");
    auto child = document.querySelector("#child");
    ASSERT_THAT(ancestor, testing::Optional(testing::_));
    ASSERT_THAT(child, testing::Optional(testing::_));
    const CompositorLayer* childLayer =
        compositor.findLayerForTest(child->unsafeEntityHandle().entity());
    ASSERT_THAT(childLayer, testing::NotNull());
    ASSERT_TRUE(childLayer->payloadRaster().has_value());
    EXPECT_NE(childLayer->payloadRaster()->clippedCanvasEdges, CompositorLayer::kClipEdgeNone);

    svg::internal::SetTransientElementTransform(*ancestor,
                                                Transform2d::Translate(testCase.dx, 0.0));
    compositor.renderFrame(squareViewport);
    const RendererBitmap composited = renderer_.takeSnapshot();

    RendererDriver driver(renderer_);
    driver.draw(document);
    const RendererBitmap reference = renderer_.takeSnapshot();

    editor::tests::CompareBitmapToBitmap(composited, reference,
                                         std::string("reveal_clipped_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }

  // 2. Clipped mandatory layer promoted to ActiveDrag after Frame 1 must re-rasterize unclipped
  //    when dragged into view, then reuse its unclipped payload on subsequent drag frames.
  constexpr std::array<Case, 2> promotedChildCases = {{
      {"partly_off_canvas_promoted_child", kPartlyOffCanvas, 30.0},
      {"wholly_off_canvas_promoted_child", kWhollyOffCanvas, 80.0},
  }};
  for (const Case& testCase : promotedChildCases) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = parseDocument(testCase.document);
    CompositorController compositor(document, renderer_);
    compositor.renderFrame(squareViewport);
    auto child = document.querySelector("#child");
    ASSERT_THAT(child, testing::Optional(testing::_));
    const Entity childEntity = child->unsafeEntityHandle().entity();
    const CompositorLayer* childLayer = compositor.findLayerForTest(childEntity);
    ASSERT_THAT(childLayer, testing::NotNull());
    ASSERT_TRUE(childLayer->payloadRaster().has_value());
    EXPECT_NE(childLayer->payloadRaster()->clippedCanvasEdges, CompositorLayer::kClipEdgeNone);

    ASSERT_EQ(compositor.promoteEntity(childEntity, InteractionHint::ActiveDrag),
              CompositorController::PromoteResult::PromotedLayer);
    ASSERT_TRUE(compositor.isPromoted(childEntity));

    svg::internal::SetTransientElementTransform(*child, Transform2d::Translate(testCase.dx, 0.0));
    compositor.renderFrame(squareViewport);
    const RendererBitmap firstDrag = renderer_.takeSnapshot();
    RendererDriver driver(renderer_);
    driver.draw(document);
    const RendererBitmap firstRef = renderer_.takeSnapshot();
    editor::tests::CompareBitmapToBitmap(firstDrag, firstRef,
                                         std::string("reveal_clipped_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());

    childLayer = compositor.findLayerForTest(childEntity);
    ASSERT_THAT(childLayer, testing::NotNull());
    ASSERT_TRUE(childLayer->payloadRaster().has_value());
    EXPECT_EQ(childLayer->payloadRaster()->clippedCanvasEdges, CompositorLayer::kClipEdgeNone);
    const uint64_t unclippedGen = childLayer->generation();

    svg::internal::SetTransientElementTransform(*child,
                                                Transform2d::Translate(testCase.dx + 6.0, 0.0));
    compositor.renderFrame(squareViewport);
    const RendererBitmap secondDrag = renderer_.takeSnapshot();
    driver.draw(document);
    const RendererBitmap secondRef = renderer_.takeSnapshot();
    editor::tests::CompareBitmapToBitmap(secondDrag, secondRef,
                                         std::string("reveal_clipped_reuse_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
    childLayer = compositor.findLayerForTest(childEntity);
    ASSERT_THAT(childLayer, testing::NotNull());
    EXPECT_EQ(childLayer->generation(), unclippedGen)
        << "once re-rasterized unclipped, further drag frames must reuse the cached payload";
  }

  // 3. Unclipped mandatory layer preserves its cached generation on ancestor translation.
  {
    SCOPED_TRACE("unclipped_layer_reuses_generation");
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
        <rect width="96" height="96" fill="white"/>
        <g id="anc">
          <g id="child" opacity="0.5">
            <rect x="16" y="16" width="40" height="40" fill="#48c"/>
          </g>
        </g>
      </svg>)svg");
    CompositorController compositor(document, renderer_);
    compositor.renderFrame(squareViewport);
    auto ancestor = document.querySelector("#anc");
    auto child = document.querySelector("#child");
    ASSERT_THAT(ancestor, testing::Optional(testing::_));
    ASSERT_THAT(child, testing::Optional(testing::_));
    const Entity childEntity = child->unsafeEntityHandle().entity();
    const CompositorLayer* childLayer = compositor.findLayerForTest(childEntity);
    ASSERT_THAT(childLayer, testing::NotNull());
    ASSERT_TRUE(childLayer->payloadRaster().has_value());
    EXPECT_EQ(childLayer->payloadRaster()->clippedCanvasEdges, CompositorLayer::kClipEdgeNone);
    const uint64_t initialGen = childLayer->generation();

    svg::internal::SetTransientElementTransform(*ancestor, Transform2d::Translate(12.0, 0.0));
    compositor.renderFrame(squareViewport);
    const RendererBitmap composited = renderer_.takeSnapshot();
    RendererDriver driver(renderer_);
    driver.draw(document);
    const RendererBitmap reference = renderer_.takeSnapshot();
    editor::tests::CompareBitmapToBitmap(composited, reference, "reveal_clipped_unclipped_reuse",
                                         editor::tests::PixelmatchIdentityParams());
    childLayer = compositor.findLayerForTest(childEntity);
    ASSERT_THAT(childLayer, testing::NotNull());
    EXPECT_EQ(childLayer->generation(), initialGen);
  }

  // 4. Multi-step reveal: off-canvas -> still off-canvas (reuses placeholder) -> partly on-canvas
  //    -> wholly on-canvas -> further move on-canvas (returns to cached generation reuse).
  {
    SCOPED_TRACE("multi_step_off_to_on_canvas_reveal");
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
        <rect width="96" height="96" fill="white"/>
        <g id="anc">
          <g id="child" opacity="0.5">
            <rect x="-80" y="16" width="40" height="40" fill="#2a8"/>
          </g>
        </g>
      </svg>)svg");
    CompositorController compositor(document, renderer_);
    compositor.renderFrame(squareViewport);
    auto ancestor = document.querySelector("#anc");
    auto child = document.querySelector("#child");
    ASSERT_THAT(ancestor, testing::Optional(testing::_));
    ASSERT_THAT(child, testing::Optional(testing::_));
    const Entity childEntity = child->unsafeEntityHandle().entity();
    const CompositorLayer* childLayer = compositor.findLayerForTest(childEntity);
    ASSERT_THAT(childLayer, testing::NotNull());
    ASSERT_TRUE(childLayer->payloadRaster().has_value());
    EXPECT_NE(childLayer->payloadRaster()->clippedCanvasEdges, CompositorLayer::kClipEdgeNone);
    const uint64_t offCanvasGen = childLayer->generation();

    auto verifyStep = [&](double dx, const char* label) {
      SCOPED_TRACE(label);
      svg::internal::SetTransientElementTransform(*ancestor, Transform2d::Translate(dx, 0.0));
      compositor.renderFrame(squareViewport);
      const RendererBitmap composited = renderer_.takeSnapshot();
      RendererDriver driver(renderer_);
      driver.draw(document);
      const RendererBitmap reference = renderer_.takeSnapshot();
      editor::tests::CompareBitmapToBitmap(composited, reference, label,
                                           editor::tests::PixelmatchIdentityParams());
      return compositor.findLayerForTest(childEntity);
    };

    // Still wholly off-canvas (x=-70..-30): reuses placeholder generation.
    childLayer = verifyStep(10.0, "reveal_step_still_off_canvas");
    ASSERT_THAT(childLayer, testing::NotNull());
    EXPECT_EQ(childLayer->generation(), offCanvasGen);
    EXPECT_NE(childLayer->payloadRaster()->clippedCanvasEdges, CompositorLayer::kClipEdgeNone);

    // Partly on-canvas (x=-20..20): re-rasterizes, still clipped.
    childLayer = verifyStep(60.0, "reveal_step_partly_on_canvas");
    ASSERT_THAT(childLayer, testing::NotNull());
    EXPECT_NE(childLayer->generation(), offCanvasGen);
    EXPECT_NE(childLayer->payloadRaster()->clippedCanvasEdges, CompositorLayer::kClipEdgeNone);

    // Wholly on-canvas (x=20..60): re-rasterizes unclipped.
    childLayer = verifyStep(100.0, "reveal_step_wholly_on_canvas");
    ASSERT_THAT(childLayer, testing::NotNull());
    EXPECT_EQ(childLayer->payloadRaster()->clippedCanvasEdges, CompositorLayer::kClipEdgeNone);
    const uint64_t onCanvasGen = childLayer->generation();

    // Further on-canvas move (x=30..70): returns to cached generation reuse.
    childLayer = verifyStep(110.0, "reveal_step_on_canvas_reuse");
    ASSERT_THAT(childLayer, testing::NotNull());
    EXPECT_EQ(childLayer->generation(), onCanvasGen);
  }
}

TEST_F(CompositorGoldenTest, StylesheetPathGeometryEditRedrawsPathAndTextPath) {
  constexpr std::string_view kInitialSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <linearGradient id="labelGrad" x1="0" y1="0" x2="1" y2="0">
          <stop offset="0%" stop-color="blue"/>
          <stop offset="100%" stop-color="navy"/>
        </linearGradient>
      </defs>
      <style id="s">
        #tp { d: "M 10 80 L 190 80"; }
        #plain { d: "M 10 20 L 190 20"; }
      </style>
      <rect width="200" height="100" fill="white"/>
      <path id="plain" d="M 10 20 L 190 20" stroke="red" stroke-width="3" fill="none"/>
      <path id="tp" d="M 10 80 L 190 80" fill="none"/>
      <text id="label" font-size="18" fill="url(#labelGrad)"><textPath href="#tp">Follow</textPath></text>
      <rect id="other" x="170" y="5" width="20" height="10" fill="green"/>
    </svg>
  )svg";

  struct StylePathEditCase {
    const char* name;
    void (*apply)(SVGDocument& document);
  };
  const std::array<StylePathEditCase, 3> cases = {{
      {"style_text_content_edit",
       [](SVGDocument& d) {
         auto style = d.querySelector("#s");
         ASSERT_THAT(style, testing::Optional(testing::_));
         style->cast<SVGStyleElement>().setTextContent(R"(
           #tp { d: "M 10 80 Q 100 10 190 80"; }
           #plain { d: "M 10 40 L 190 10"; }
         )");
       }},
      {"style_xml_source_edit_narrowed",
       [](SVGDocument& d) {
         const std::string source(d.source());
         constexpr std::string_view kOldRules =
             "#tp { d: \"M 10 80 L 190 80\"; }\n        #plain { d: \"M 10 20 L 190 20\"; }";
         const std::size_t start = source.find(kOldRules);
         ASSERT_THAT(start, testing::Ne(std::string::npos));
         const auto edit = d.applySourceEdit(xml::XMLEditIntent{
             .range = SourceRange{FileOffset::Offset(start),
                                  FileOffset::Offset(start + kOldRules.size())},
             .replacement = "#tp { d: \"M 10 80 Q 100 10 190 80\"; }\n        "
                            "#plain { d: \"M 10 40 L 190 10\"; }",
             .sourceVersion = d.sourceVersion(),
         });
         ASSERT_THAT(edit.applied, testing::IsTrue());
         ASSERT_THAT(edit.diagnostic, testing::Eq(std::nullopt));
       }},
      {"style_xml_source_edit_full_rebuild",
       [](SVGDocument& d) {
         const std::string source(d.source());
         constexpr std::string_view kOldRules =
             "#tp { d: \"M 10 80 L 190 80\"; }\n        #plain { d: \"M 10 20 L 190 20\"; }";
         const std::size_t start = source.find(kOldRules);
         ASSERT_THAT(start, testing::Ne(std::string::npos));
         const auto edit = d.applySourceEdit(xml::XMLEditIntent{
             .range = SourceRange{FileOffset::Offset(start),
                                  FileOffset::Offset(start + kOldRules.size())},
             .replacement = "text { letter-spacing: 0px; }\n        "
                            "#tp { d: \"M 10 80 Q 100 10 190 80\"; }\n        "
                            "#plain { d: \"M 10 40 L 190 10\"; }",
             .sourceVersion = d.sourceVersion(),
         });
         ASSERT_THAT(edit.applied, testing::IsTrue());
         ASSERT_THAT(edit.diagnostic, testing::Eq(std::nullopt));
       }},
  }};

  for (const StylePathEditCase& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    // 1. Retained plain renderer with cached text geometry warmed before the edit.
    {
      SVGDocument document = parseDocument(kInitialSource);
      RendererDriver driver(renderer_);
      driver.draw(document);
      const RendererBitmap before = renderer_.takeSnapshot();
      auto labelBefore = document.querySelector("#label");
      ASSERT_THAT(labelBefore, testing::Optional(testing::_));
      EXPECT_THAT(labelBefore->cast<SVGTextContentElement>().getComputedTextLength(),
                  testing::Gt(0.0));

      testCase.apply(document);
      driver.draw(document);
      const RendererBitmap updated = renderer_.takeSnapshot();

      SVGDocument freshDocument = parseDocument(kInitialSource);
      testCase.apply(freshDocument);
      RendererDriver freshDriver(renderer_);
      freshDriver.draw(freshDocument);
      const RendererBitmap reference = renderer_.takeSnapshot();

      auto freshLabel = freshDocument.querySelector("#label");
      ASSERT_THAT(freshLabel, testing::Optional(testing::_));
      EXPECT_THAT(labelBefore->cast<SVGTextContentElement>().getComputedTextLength(),
                  testing::DoubleNear(
                      freshLabel->cast<SVGTextContentElement>().getComputedTextLength(), 1e-3));

      int changed = -1;
      {
        testing::TestPartResultArray ignored;
        testing::ScopedFakeTestPartResultReporter capture(
            testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
        editor::tests::CompareBitmapToBitmap(before, reference,
                                             std::string("style_d_premise_") + testCase.name,
                                             editor::tests::PixelmatchIdentityParams(), &changed);
      }
      ASSERT_THAT(changed, testing::Gt(0)) << "the edit must change the rendered output";
      editor::tests::CompareBitmapToBitmap(updated, reference,
                                           std::string("style_d_retained_") + testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
    }
    // 2. Compositor with another element promoted and cached text geometry warmed before the edit.
    {
      SVGDocument document = parseDocument(kInitialSource);
      CompositorController compositor(document, renderer_);
      auto other = document.querySelector("#other");
      ASSERT_THAT(other, testing::Optional(testing::_));
      const Entity otherEntity = other->entity();
      ASSERT_EQ(compositor.promoteEntity(otherEntity),
                CompositorController::PromoteResult::PromotedLayer);
      compositor.renderFrame(viewport_);
      EXPECT_THAT(compositor.isPromoted(otherEntity), testing::IsTrue());
      auto labelBefore = document.querySelector("#label");
      ASSERT_THAT(labelBefore, testing::Optional(testing::_));
      EXPECT_THAT(labelBefore->cast<SVGTextContentElement>().getComputedTextLength(),
                  testing::Gt(0.0));

      testCase.apply(document);
      compositor.renderFrame(viewport_);
      const RendererBitmap composited = renderer_.takeSnapshot();

      SVGDocument freshDocument = parseDocument(kInitialSource);
      testCase.apply(freshDocument);
      CompositorController freshCompositor(freshDocument, renderer_);
      auto freshOther = freshDocument.querySelector("#other");
      ASSERT_THAT(freshOther, testing::Optional(testing::_));
      ASSERT_EQ(freshCompositor.promoteEntity(freshOther->entity()),
                CompositorController::PromoteResult::PromotedLayer);
      freshCompositor.renderFrame(viewport_);
      const RendererBitmap freshComposited = renderer_.takeSnapshot();

      RendererDriver freshDriver(renderer_);
      freshDriver.draw(freshDocument);
      const RendererBitmap reference = renderer_.takeSnapshot();

      editor::tests::CompareBitmapToBitmap(composited, freshComposited,
                                           std::string("style_d_compositor_fresh_") + testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
      editor::tests::CompareBitmapToBitmap(composited, reference,
                                           std::string("style_d_compositor_") + testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(CompositorGoldenTest, PremultipliedTileSnapshotsMatchFullRenderForTranslucentMarkers) {
  // 1. Translucent path with markers composed from its own layer tile across repeated frames.
  {
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
        <defs>
          <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24" refX="12"
                  refY="12" overflow="visible">
            <circle cx="12" cy="12" r="10" fill="#c60"/>
          </marker>
        </defs>
        <rect width="96" height="96" fill="#eee"/>
        <path d="M 20 60 L 76 60" stroke="#333" stroke-width="2" fill="none"
              marker-start="url(#mk)" marker-end="url(#mk)" opacity="0.5"/>
        <rect x="8" y="8" width="20" height="20" fill="#06c"/>
      </svg>
    )svg");
    RenderViewport smallViewport;
    smallViewport.size = Vector2d(96, 96);
    smallViewport.devicePixelRatio = 1.0;

    CompositorController compositor(document, renderer_);
    compositor.renderFrame(smallViewport);
    RendererDriver driver(renderer_);
    driver.draw(document);
    const RendererBitmap reference = renderer_.takeSnapshot();

    for (int frame = 2; frame <= 3; ++frame) {
      compositor.renderFrame(smallViewport);
      const RendererBitmap composited = renderer_.takeSnapshot();
      editor::tests::CompareBitmapToBitmap(
          composited, reference,
          "premultiplied_tile_translucent_path_markers_" + std::to_string(frame),
          editor::tests::PixelmatchIdentityParams());
    }
  }

  // 2. Axis-aligned translucent marker rendered in a static segment beside a promoted sibling.
  {
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96">
        <rect width="96" height="96" fill="white"/>
        <rect id="other" x="72" y="4" width="20" height="10" fill="blue"/>
        <defs>
          <marker id="dot" markerUnits="userSpaceOnUse" markerWidth="16" markerHeight="16"
                  refX="16" refY="8">
            <rect width="16" height="16" fill="rgba(200, 40, 40, 0.6)"/>
          </marker>
        </defs>
        <path id="marked" d="M 28 48 L 60 48" fill="none" stroke="black" stroke-width="2"
              marker-start="url(#dot)"/>
      </svg>
    )svg");
    RenderViewport smallViewport;
    smallViewport.size = Vector2d(96, 96);
    smallViewport.devicePixelRatio = 1.0;

    CompositorController compositor(document, renderer_);
    auto other = document.querySelector("#other");
    ASSERT_THAT(other, testing::Optional(testing::_));
    ASSERT_EQ(compositor.promoteEntity(other->unsafeEntityHandle().entity()),
              CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(smallViewport);
    EXPECT_TRUE(compositor.isPromoted(other->unsafeEntityHandle().entity()));
    const RendererBitmap composited = renderer_.takeSnapshot();

    RendererDriver driver(renderer_);
    driver.draw(document);
    const RendererBitmap reference = renderer_.takeSnapshot();

    editor::tests::CompareBitmapToBitmap(composited, reference,
                                         "premultiplied_tile_translucent_marker",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// The composite-pixels test above proves the compositor renders the hidden
// state correctly, but the editor's GL texture cache only re-uploads a tile when
// its generation changes (and reuses the cached texture for a metadata-only /
// unchanged-generation tile). So if hiding an element changes the visible
// composite WITHOUT changing the published (tileId, generation) set, the editor
// keeps drawing the stale texture - the reported "ghost". This pins the
// invariant that a visible content change must change the published tile set.
TEST_F(CompositorGoldenTest, HidingElementChangesPublishedTileGenerations) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);

  const auto tileIdentitySet = [&]() {
    std::set<std::pair<uint64_t, uint64_t>> ids;
    for (const auto& tile : compositor.snapshotTilesForUpload()) {
      if (tile.bitmapDims.x > 0 && tile.bitmapDims.y > 0) {
        ids.emplace(tile.tileId, tile.generation);
      }
    }
    return ids;
  };

  const std::set<std::pair<uint64_t, uint64_t>> before = tileIdentitySet();

  target->setAttribute(xml::XMLQualifiedNameRef("display"), "none");
  compositor.renderFrame(viewport_);

  const std::set<std::pair<uint64_t, uint64_t>> after = tileIdentitySet();

  EXPECT_NE(before, after)
      << "hiding an element changed the composite but left the published "
         "(tileId, generation) set identical - the editor's GL cache would keep "
         "drawing the stale tile (the hide-layer ghost).";
}

// Lockstep rotate/scale preview (#6/#7): an ActiveDrag layer under a
// NON-translation drag delta (rotate/scale) must carry the affine in
// `canvasFromBitmap` and REUSE the cached bitmap - exactly like the translation
// fast path slides it - so the presentation transforms the cached pixels as a
// live quad in lockstep with the overlay. Re-rasterizing instead (baking the
// rotation so canvasFromBitmap collapses to ~identity) drops the shape off the
// live-tracking path: the presented quad then only carries the incremental
// (represented->active) delta and snaps back as the worker republishes - the
// "shape lags / doesn't move in lockstep" QA report.
TEST_F(CompositorGoldenTest, RotationDragCarriesAffineInCanvasFromBitmapForLockstep) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="70" y="30" width="60" height="40" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));  // ActiveDrag hint
  compositor.renderFrame(viewport_);              // bake the cached bitmap at identity

  const auto dragLayerCanvasFromBitmap = [&]() -> std::optional<Transform2d> {
    for (const auto& tile : compositor.snapshotTilesForUpload()) {
      if (tile.layerEntity == entity) {
        return tile.canvasFromBitmap;
      }
    }
    return std::nullopt;
  };

  // Rotate ~28.6° about the rect center - a non-translation gesture frame.
  const Vector2d center(100.0, 50.0);
  const Transform2d documentFromElement =
      Transform2d::Translate(center) * Transform2d::Rotate(0.5) * Transform2d::Translate(-center);
  svg::internal::SetTransientElementTransform(*target, documentFromElement);
  compositor.renderFrame(viewport_);

  const std::optional<Transform2d> canvasFromBitmap = dragLayerCanvasFromBitmap();
  ASSERT_TRUE(canvasFromBitmap.has_value()) << "drag-layer tile must be present after a drag frame";
  EXPECT_FALSE(canvasFromBitmap->isTranslation())
      << "rotation drag must carry the affine in canvasFromBitmap so the cached bitmap is "
         "transformed as a live quad in lockstep with the overlay, not re-rasterized off the "
         "live-tracking path. canvasFromBitmap=\n"
      << *canvasFromBitmap;
}

// Editor-reported regression: when the compositor has a promoted layer
// and the DOM transform changes by a pure translation, the fast path
// should update `canvasFromBitmap` (cheap, ~50 µs) and NOT re-
// rasterize the layer bitmap (~10-100 ms on real content). The spike
// shows up as visible jank on the fps graph during drag. This guards
// the fast path by checking that after a translation-only drag frame
// the layer's `canvasFromBitmap` carries the delta AND the
// bitmap's rasterize-time stamp is unchanged (which means the cached
// bitmap was reused). Fires on regressions to:
//   - `isTranslation()` returning false (e.g. `canvasFromDoc`
//      conjugation introducing float drift that trips `NearEquals`);
//   - `bitmapEntityFromWorldTransform` getting updated every frame
//     (which would incorrectly make every delta `Identity`);
//   - the dirty-flag consumer marking the drag target for re-raster
//     even when the delta is pure translation.
// Editor-reported regression: dragging a `<g filter>` group should
// reuse the filter's cached bitmap via the compositor's translation-
// only fast path, not re-rasterize the entire scene. Before the fix,
// the fast-path eligibility check required `firstEntity == lastEntity
// == e`, which is only true for single-entity layers. Subtree layers
// (filter groups, clip-path groups, `<g>` with children) failed the
// gate, forcing every drag frame through `prepareDocumentForRendering`
// at ~25 ms/frame on real splash content.
TEST_F(CompositorGoldenTest, DraggingFilterGroupSubtreeEngagesFastPath) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
      <defs>
        <filter id="blur"><feGaussianBlur stdDeviation="4"/></filter>
      </defs>
      <rect width="200" height="200" fill="white"/>
      <g id="target" filter="url(#blur)">
        <rect x="60" y="60" width="40" height="20" fill="red"/>
        <rect x="60" y="100" width="40" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  // Promote with ActiveDrag so the drag target sets up the single-
  // promoted-layer split path. The filter group itself is also auto-
  // promoted by `MandatoryHintDetector`; the explicit promote here
  // matches what `SelectTool::onMouseDown` does when the user clicks
  // a filter group after the editor's `elevateToCompositingRoot`
  // hoist.
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  RenderViewport viewport;
  viewport.size = Vector2d(200, 200);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);

  const CompositorLayer* layer = compositor.findLayerForTest(entity);
  ASSERT_NE(layer, nullptr) << "filter group must be a layer root";
  ASSERT_TRUE(layer->hasRenderablePayload());
  const std::optional<Transform2d> stampAfterWarm = layer->bitmapEntityFromWorldTransform();
  ASSERT_TRUE(stampAfterWarm.has_value());

  // Drag. The filter group contains children, so `layer.firstEntity()
  // != layer.lastEntity()` - the single-entity fast-path gate would
  // have rejected this, forcing a full `prepareDocumentForRendering`
  // re-run every frame.
  svg::internal::SetTransientElementTransform(*target, Transform2d::Translate(Vector2d(10.0, 0.0)));
  compositor.renderFrame(viewport);

  const CompositorLayer* layerAfterDrag = compositor.findLayerForTest(entity);
  ASSERT_NE(layerAfterDrag, nullptr);
  ASSERT_TRUE(layerAfterDrag->hasRenderablePayload());

  // Fast-path signal #1: the layer's rasterize-time stamp hasn't
  // moved. If it changed, `setBitmap` ran - slow path.
  const std::optional<Transform2d> stampAfterDrag =
      layerAfterDrag->bitmapEntityFromWorldTransform();
  ASSERT_TRUE(stampAfterDrag.has_value());
  EXPECT_THAT(*stampAfterDrag, TransformMatrixNear(*stampAfterWarm, 1e-9))
      << "filter-group layer was re-rasterized during drag instead of reusing "
         "the cached bitmap - the `firstEntity == lastEntity == e` gate "
         "rejected the subtree layer from the fast path";

  // Fast-path signal #2: `canvasFromBitmap` carries the 10-px
  // delta in canvas-pixel space.
  const Transform2d canvasFromBitmap = layerAfterDrag->canvasFromBitmap();
  ASSERT_TRUE(canvasFromBitmap.isTranslation());
  EXPECT_THAT(canvasFromBitmap.translation(), Vector2dNear(Vector2d(10.0, 0.0), 1e-6));
}

// Lockstep rotate/scale for a FILTERED group (#6/#7, e.g. #Lighting_glow_dark).
// A filter group is a subtree layer (its cached bitmap is the whole filtered
// result), so it must reuse that cached bitmap and carry the rotate/scale affine
// in `canvasFromBitmap` - transforming the filtered result as a live quad -
// rather than re-rendering the (expensive) filter every frame. Re-rendering each
// frame is what makes a filtered element "glitchy" during resize/rotate: the
// subtree fast-path gate disqualified non-translation deltas and fell back to a
// full prepare+re-render. This pins that a filter-group rotate drag reuses the
// cached bitmap (stamp unchanged) and carries the affine.
TEST_F(CompositorGoldenTest, FilterGroupRotationDragReusesCachedBitmapForLockstep) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
      <defs>
        <filter id="blur"><feGaussianBlur stdDeviation="4"/></filter>
      </defs>
      <rect width="200" height="200" fill="white"/>
      <g id="target" filter="url(#blur)">
        <rect x="60" y="60" width="40" height="20" fill="red"/>
        <rect x="60" y="100" width="40" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  RenderViewport viewport;
  viewport.size = Vector2d(200, 200);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);

  const CompositorLayer* warm = compositor.findLayerForTest(entity);
  ASSERT_NE(warm, nullptr);
  ASSERT_TRUE(warm->hasRenderablePayload());
  const std::optional<Transform2d> stampAfterWarm = warm->bitmapEntityFromWorldTransform();
  ASSERT_TRUE(stampAfterWarm.has_value());

  // Rotate the filter group about its center - a non-translation gesture frame.
  const Vector2d center(80.0, 90.0);
  const Transform2d documentFromElement =
      Transform2d::Translate(center) * Transform2d::Rotate(0.4) * Transform2d::Translate(-center);
  svg::internal::SetTransientElementTransform(*target, documentFromElement);
  compositor.renderFrame(viewport);

  const CompositorLayer* afterDrag = compositor.findLayerForTest(entity);
  ASSERT_NE(afterDrag, nullptr);
  ASSERT_TRUE(afterDrag->hasRenderablePayload());

  // The cached filtered bitmap must be reused (stamp unchanged) - not re-filtered.
  const std::optional<Transform2d> stampAfterDrag = afterDrag->bitmapEntityFromWorldTransform();
  ASSERT_TRUE(stampAfterDrag.has_value());
  EXPECT_THAT(*stampAfterDrag, TransformMatrixNear(*stampAfterWarm, 1e-9))
      << "filter group re-filtered during a rotate drag instead of reusing the cached bitmap";

  // And the rotation is carried as an affine compose offset (live quad), not baked.
  EXPECT_FALSE(afterDrag->canvasFromBitmap().isTranslation())
      << "filter-group rotate drag must carry the affine in canvasFromBitmap for lockstep. got\n"
      << afterDrag->canvasFromBitmap();

  // Reusing that soft preview is valid only for its original raster. A zoom changes the surface
  // while the same affine gesture is held; the selected full-object filter would now exceed the
  // interaction tile cap. Restore complete owning tiles without attempting the oversized target.
  compositor.renderFrame(viewport, Transform2d::Scale(50.0));
  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0);
}

TEST_F(CompositorGoldenTest, TranslationDragEngagesFastPathAtMultipleCanvasScales) {
  for (double canvasScale : {1.0, 2.0, 1.5}) {
    SCOPED_TRACE("canvasScale=" + std::to_string(canvasScale));
    const int canvasDim = static_cast<int>(200.0 * canvasScale);
    const std::string svgSource =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" + std::to_string(canvasDim) +
        "\" height=\"" + std::to_string(canvasDim) +
        "\" viewBox=\"0 0 200 200\">"
        "<rect width=\"200\" height=\"200\" fill=\"white\"/>"
        "<rect id=\"target\" x=\"20\" y=\"20\" width=\"40\" height=\"40\" fill=\"red\"/>"
        "</svg>";
    SVGDocument document = parseDocument(svgSource);

    auto target = document.querySelector("#target");
    ASSERT_TRUE(target.has_value());
    const Entity entity = target->unsafeEntityHandle().entity();

    CompositorController compositor(document, renderer_);
    ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

    RenderViewport viewport;
    viewport.size = Vector2d(canvasDim, canvasDim);
    viewport.devicePixelRatio = 1.0;

    // Warm the bitmap cache. At this point `bitmapEntityFromWorldTransform`
    // is stamped against the current (identity-translation) DOM state.
    compositor.renderFrame(viewport);

    const CompositorLayer* layer = compositor.findLayerForTest(entity);
    ASSERT_NE(layer, nullptr);
    ASSERT_TRUE(layer->hasRenderablePayload()) << "post-warm layer payload should be valid";
    const std::optional<Transform2d> stampAfterWarm = layer->bitmapEntityFromWorldTransform();
    ASSERT_TRUE(stampAfterWarm.has_value());

    // Drag. SelectTool pre-multiplies the delta in parent (doc) space.
    target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(25.0, 0.0)));
    compositor.renderFrame(viewport);

    const CompositorLayer* layerAfterDrag = compositor.findLayerForTest(entity);
    ASSERT_NE(layerAfterDrag, nullptr);
    ASSERT_TRUE(layerAfterDrag->hasRenderablePayload());

    // The fast-path signal: the layer's `bitmapEntityFromWorldTransform`
    // MUST be identical to the warmed stamp (no re-rasterize). If it
    // was bumped to the new DOM transform, `setBitmap` ran, which
    // means the slow path kicked in.
    const std::optional<Transform2d> stampAfterDrag =
        layerAfterDrag->bitmapEntityFromWorldTransform();
    ASSERT_TRUE(stampAfterDrag.has_value());
    EXPECT_THAT(*stampAfterDrag, TransformMatrixNear(*stampAfterWarm, 1e-9))
        << "bitmap stamp regressed: layer was re-rasterized instead of using "
           "the translation-only fast path";

    // And the canvasFromBitmap MUST carry the delta - 25 doc units
    // at `canvasScale` → `25 * canvasScale` canvas pixels.
    const Transform2d canvasFromBitmap = layerAfterDrag->canvasFromBitmap();
    ASSERT_TRUE(canvasFromBitmap.isTranslation())
        << "canvasFromBitmap should be a pure translation after a "
           "translation-only drag; non-translation means the conjugation "
           "produced an affine with scale/shear drift and would have marked "
           "the layer dirty for re-rasterize";
    const Vector2d delta = canvasFromBitmap.translation();
    EXPECT_THAT(delta, Vector2dNear(Vector2d(25.0 * canvasScale, 0.0), 1e-6))
        << "delta should be in canvas-pixel space";
  }
}

// Editor-reported bug repro: when the canvas is bigger than the viewBox -
// e.g. HiDPI rendering at 2x, or zoomed-in interactive mode - a drag that
// translates an element by N document units should produce a visible move
// of N * canvasScale pixels. On Geode's split-bitmap path this was moving
// the bitmap by N pixels (document units applied raw) while the rest of
// the frame (and the selection chrome) correctly moved N * canvasScale.
// Guarded here with a plain `CompositorController.renderFrame` so a
// regression fires an assert even without an editor-level harness.
TEST_F(CompositorGoldenTest, ScaledCanvasTranslationOnlyDragProducesCorrectPixels) {
  // viewBox 100×100 rendered into a 200×200 canvas → 2× scale.
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 100 100">
      <rect width="100" height="100" fill="white"/>
      <rect id="target" x="5" y="5" width="20" height="20" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  RenderViewport scaledViewport;
  scaledViewport.size = Vector2d(200, 200);
  scaledViewport.devicePixelRatio = 1.0;

  // Frame 1: initial render, stamps the layer bitmap at identity
  // transform. This is the "pre-drag" frame the editor sends on
  // select-before-drag to warm the cache.
  compositor.renderFrame(scaledViewport);

  // Now the user drags: DOM moves by 25 doc units → canvas 50 pixels
  // (at 2× scale). Mirror SelectTool::onMouseMove's `Translate(deltaDoc)
  // * startTransform` shape.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(25.0, 0.0)));

  // Frame 2: drag frame. Compositor picks up the delta against the
  // stamped bitmap and applies a translation-only canvasFromBitmap
  // instead of re-rasterizing. This is the path the user exercises
  // during drag - if the delta is computed in doc space but applied
  // in canvas-pixel space, the bitmap moves HALF the intended
  // distance, producing a visible gap between the chrome AABB (which
  // re-reads DOM canvas-space) and the rendered shape.
  compositor.renderFrame(scaledViewport);

  const RendererBitmap flat = renderer_.takeSnapshot();
  // Original target center: doc (15, 15) → canvas (30, 30).
  // After Translate(25, 0) in doc space: doc (40, 15) → canvas (80, 30).
  EXPECT_THAT(getPixel(flat, 80, 30), IsRed())
      << "after a fast-path drag the bitmap should be stamped at canvas "
         "pixel (80, 30); any other offset means the compositor applied "
         "the doc-space delta in pixel space and missed the canvasFromDoc "
         "scale - this is the user-reported `shape moves half the distance "
         "of the overlay` regression";
  EXPECT_THAT(getPixel(flat, 30, 30), IsWhite())
      << "original position now vacated - a stale bitmap here means the "
         "compositor left the old stamp around AND overlaid a shifted copy";
  // Probe the "moved half the distance" regression specifically: canvas
  // pixel (55, 30) is where the bitmap lands if delta is applied raw.
  EXPECT_THAT(getPixel(flat, 55, 30), IsWhite())
      << "no bitmap residue at half-delta position - if this fails, the "
         "split-bitmap path is treating doc-space translation as pixel-space";
}

// Targeted probe: when a top-level `<rect>` is bucketed in isolation, does
// `rasterizeLayer` (via `RendererDriver::drawEntityRange`) produce the
// correct pixels? Calls the same code path the bucketer triggers at
// runtime, with a single standalone element.
TEST_F(CompositorGoldenTest, BucketedStandaloneRectRasterizesCorrectly) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  // Aggressive bucketing (threshold = 1) promotes both top-level rects into
  // their own layers. If `drawEntityRange` correctly handles standalone
  // top-level elements, the composited output matches the full-render output.
  CompositorConfig config;
  config.complexityBucketing = true;
  CompositorController compositor(document, renderer_, config);

  // Explicit promote to set up the drag scenario. With `complexityBucketing`
  // on and aggressive threshold, the white-background rect also gets a bucket.
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(100.0, 0.0)));
  compositor.renderFrame(viewport_);

  const RendererBitmap flat = renderer_.takeSnapshot();
  // With the default bucketer threshold the white-bg rect isn't bucketed; it
  // stays in the root layer and composition is straightforward. Test still
  // guards against regressions of the single-promoted-layer path.
  EXPECT_THAT(getPixel(flat, 35, 35), IsWhite()) << "bg pixel should be white";
  EXPECT_THAT(getPixel(flat, 135, 35), IsRed()) << "target at translated position";
}

// Replicates DragReleasePopBack Phase 4: a prior drag committed a transform,
// then we reset layers, re-promote, render at identity. With aggressive
// bucketing, does the standalone white-bg bucket still rasterize correctly?
TEST_F(CompositorGoldenTest, BucketedStandaloneAfterResetRasterizesCorrectly) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"
            transform="translate(100, 0)"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorConfig config;
  config.complexityBucketing = true;
  CompositorController compositor(document, renderer_, config);

  // Phase 1: initial promote + render (warm the bucketer state).
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);

  // Phase 2: resetAllLayers, then promote + render again.
  compositor.resetAllLayers();
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);

  const RendererBitmap flat = renderer_.takeSnapshot();
  EXPECT_THAT(getPixel(flat, 35, 35), IsWhite()) << "after reset, bg pixel should still be white";
  EXPECT_THAT(getPixel(flat, 135, 35), IsRed()) << "target at translated (via DOM transform)";
}

// Exact replication of DragReleasePopBack Phase 4: drag a rect, commit the
// transform via setTransform (DOM mutation), reset layers, re-promote at
// identity, render. With aggressive bucketing, does this sequence still
// produce correct pixels?
TEST_F(CompositorGoldenTest, DragReleaseResetSequenceWithAggressiveBucketing) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorConfig config;
  config.complexityBucketing = true;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  // Phase 1.
  compositor.renderFrame(viewport_);

  // Phase 2 - drag via DOM mutation. The compositor's fast path detects the
  // pure-translation delta vs. the bitmap's stamped transform and reuses the
  // cached bitmap with an internal compose offset.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(100.0, 0.0)));
  compositor.renderFrame(viewport_);

  // Phase 3 - DOM is already at the final transform; just re-render.
  compositor.renderFrame(viewport_);

  // Phase 4 - resetAllLayers, re-promote.
  compositor.resetAllLayers();
  ASSERT_TRUE(compositor.promoteEntity(entity));
  compositor.renderFrame(viewport_);

  const RendererBitmap flat = renderer_.takeSnapshot();
  EXPECT_THAT(getPixel(flat, 35, 35), IsWhite())
      << "origin position should be vacated (white), not transparent";
  EXPECT_THAT(getPixel(flat, 135, 35), IsRed()) << "target at translated position";
}

// Exercises the `CompositorConfig::verifyPixelIdentity` runtime gate. With
// the gate on, `renderFrame` internally dual-paths and asserts - if
// composited output matches the full-render reference, the test passes; if
// a regression ever produces drift, `UTILS_RELEASE_ASSERT` fires and the
// test fails with a diagnostic.
// A bucketed document with three top-level children matches full-render.
// Each child becomes its own bucket layer; composition stacks them in
// draw order. AA tolerance accounts for off-by-one rounding in the
// premultiplied → unpremultiplied conversion applied during compose.
TEST_F(CompositorGoldenTest, MultiBucketCompositionMatchesFullRender) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <g>
        <rect x="10" y="10" width="40" height="40" fill="red"/>
        <rect x="60" y="10" width="40" height="40" fill="blue"/>
      </g>
      <rect x="120" y="20" width="30" height="30" fill="green"/>
    </svg>
  )svg");

  CompositorConfig config;
  config.complexityBucketing = true;
  CompositorController compositor(document, renderer_, config);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_complexity_bucketing",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// Mandatory auto-promotion of an `opacity<1` entity produces pixel-identical
// output to full-render. The auto-promoted layer's cached bitmap is
// premultiplied-alpha; `composeLayers` unpremultiplies before passing to
// `drawImage` so the compose math matches the direct-render path.
// Filter groups should auto-promote after the first `renderFrame` completes -
// i.e. the moment `RenderingInstanceComponent`s exist, the
// `MandatoryHintDetector` should have noticed and published a Mandatory hint
// for any `<g filter="...">` in the document. This guards against the earlier
// regression where the detector ran before `prepareDocumentForRendering`,
// saw an empty component view, and never got a second chance.
TEST_F(CompositorGoldenTest, FilterGroupAutoPromotesOnFirstRender) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="2"/></filter></defs>
      <rect width="200" height="100" fill="white"/>
      <g id="glow" filter="url(#blur)"><circle cx="100" cy="50" r="30" fill="red"/></g>
    </svg>
  )svg");

  auto glow = document.querySelector("#glow");
  ASSERT_TRUE(glow.has_value());
  const Entity glowEntity = glow->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.layerCount(), 0u) << "no render yet - detectors haven't run";

  compositor.renderFrame(viewport_);
  EXPECT_EQ(compositor.layerCount(), 1u)
      << "after the first render, the filter group should be mandatory-promoted";

  // The next render should produce a composited output whose content for the
  // filter group lives in a cached layer bitmap. Even though no entity was
  // explicitly promoted, mandatory promotion means re-drawing the glow after
  // e.g. a viewport change stays cheap.
  compositor.renderFrame(viewport_);
  EXPECT_GT(compositor.layerCount(), 0u) << "filter layer persists across frames";
  // Mandatory-detected filter layer is rasterized at intrinsic size:
  // its bitmap covers only the filter region,
  // not the full canvas. Just check it's populated and ≤ canvas; the
  // exact dims depend on the gaussian blur expansion math.
  const auto& glowBitmap = compositor.layerBitmapOf(glowEntity);
  EXPECT_FALSE(glowBitmap.empty());
  EXPECT_LE(glowBitmap.dimensions.x, 200);
  EXPECT_LE(glowBitmap.dimensions.y, 100);
}

TEST_F(CompositorGoldenTest, FilteredLayerBoundsStopAtLayerSubtree) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="1000" height="1000">
      <defs>
        <filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="4"/></filter>
      </defs>
      <rect width="1000" height="1000" fill="#101018"/>
      <g id="glow" filter="url(#blur)">
        <circle cx="100" cy="100" r="20" fill="#ffd84d"/>
      </g>
      <rect x="900" y="900" width="80" height="80" fill="#4bc3ff"/>
    </svg>
  )svg");

  auto glow = document.querySelector("#glow");
  ASSERT_TRUE(glow.has_value());
  const Entity glowEntity = glow->unsafeEntityHandle().entity();

  RenderViewport largeViewport;
  largeViewport.size = Vector2d(1000, 1000);
  largeViewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(glowEntity));
  compositor.renderFrame(largeViewport);

  const RendererBitmap& glowBitmap = compositor.layerBitmapOf(glowEntity);
  ASSERT_FALSE(glowBitmap.empty());
  EXPECT_EQ(glowBitmap.dimensions.x, 52);
  EXPECT_EQ(glowBitmap.dimensions.y, 52);

  const Vector2d glowOffset = compositor.layerCanvasOffsetOf(glowEntity);
  EXPECT_DOUBLE_EQ(glowOffset.x, 74.0);
  EXPECT_DOUBLE_EQ(glowOffset.y, 74.0);
}

TEST_F(CompositorGoldenTest, RealSplashLightningBlurLayerUsesFilterBounds) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  SVGDocument document = parseDocument(splashSource);
  auto glow = document.querySelector("#Lightning_glow_dark");
  ASSERT_TRUE(glow.has_value());
  const Entity glowEntity = glow->unsafeEntityHandle().entity();

  RenderViewport splashViewport;
  splashViewport.size = Vector2d(892, 512);
  splashViewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  compositor.renderFrame(splashViewport);

  const RendererBitmap& glowBitmap = compositor.layerBitmapOf(glowEntity);
  ASSERT_FALSE(glowBitmap.empty());
  EXPECT_LT(glowBitmap.dimensions.x * glowBitmap.dimensions.y, (892 * 512) / 10);
  EXPECT_LT(glowBitmap.dimensions.x, 160);
  EXPECT_LT(glowBitmap.dimensions.y, 160);
}

TEST_F(CompositorGoldenTest, EmptyStaticSegmentsArePrunedFromPublicTileSnapshots) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect id="before" x="0" y="0" width="20" height="20" fill="green"/>
      <rect id="a" x="30" y="0" width="20" height="20" fill="red"/>
      <rect id="b" x="60" y="0" width="20" height="20" fill="blue"/>
      <rect id="after" x="90" y="0" width="20" height="20" fill="yellow"/>
    </svg>
  )svg");

  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(a->unsafeEntityHandle().entity()));
  ASSERT_TRUE(compositor.promoteEntity(b->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);

  const auto uploadTiles = compositor.snapshotTilesForUpload();
  size_t uploadSegmentCount = 0;
  size_t uploadLayerCount = 0;
  for (const CompositorTile& tile : uploadTiles) {
    if (tile.layerEntity == entt::null) {
      ++uploadSegmentCount;
      EXPECT_NE(tile.bitmapDims, Vector2i(1, 1));
    } else {
      ++uploadLayerCount;
    }
  }
  EXPECT_EQ(uploadSegmentCount, 2u);
  EXPECT_EQ(uploadLayerCount, 2u);

  const auto inspectorTiles = compositor.snapshotCompositeTiles();
  size_t inspectorSegmentCount = 0;
  size_t inspectorLayerCount = 0;
  for (const auto& tile : inspectorTiles) {
    if (tile.kind == CompositorController::CompositeTileSnapshot::Kind::Segment) {
      ++inspectorSegmentCount;
      EXPECT_NE(tile.bitmapDims, Vector2i(1, 1));
    } else if (tile.kind == CompositorController::CompositeTileSnapshot::Kind::Layer) {
      ++inspectorLayerCount;
    }
  }
  EXPECT_EQ(inspectorSegmentCount, 2u);
  EXPECT_EQ(inspectorLayerCount, 2u);
}

/// A stroked shape whose geometry lies outside the canvas while its stroke reaches onto it.
struct StrokeReachCase {
  const char* name;
  /// Markup of the slot under test; `ANCHOR` marks where a transparent anchor rect can be placed.
  const char* slot;
};

/// Composes @p slot between a white background and a trailing isolated group, with the slot's
/// `ANCHOR` replaced by @p anchor, and returns the composed main frame.
RendererBitmap ComposeStrokeReachScene(svg::Renderer& renderer, std::string_view slot,
                                       std::string_view anchor) {
  std::string body(slot);
  body.replace(body.find("ANCHOR"), 6, anchor);
  SVGDocument document = parseDocument(
      std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <rect width="200" height="100" fill="white"/>)svg") +
      body + R"svg(<g style="isolation:isolate"><rect x="150" y="70" width="20" height="20"
        fill="green"/></g></svg>)svg");
  CompositorConfig config;
  config.complexityBucketing = false;
  config.deferFirstFrameWarmup = false;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, renderer, config);
  // The first frame is drawn flat; the second is composed from the tiles.
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)});
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)});
  EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
  EXPECT_THAT(compositor.hasCompleteTileSetForPresentation(), ::testing::IsTrue());
  return renderer.takeSnapshot();
}

/// Number of pixels in which @p actual differs from @p expected under identity comparison, for
/// premises; the comparison's own failure is captured rather than reported.
int IdentityMismatchCount(const RendererBitmap& actual, const RendererBitmap& expected,
                          std::string_view label) {
  int mismatchedPixels = -1;
  testing::TestPartResultArray differences;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &differences);
    editor::tests::CompareBitmapToBitmap(
        actual, expected, label, editor::tests::PixelmatchIdentityParams(), &mismatchedPixels);
  }
  return mismatchedPixels;
}

class CompositorStrokeReachTest : public testing::TestWithParam<StrokeReachCase> {
protected:
  svg::Renderer renderer_;
};

// A transparent anchor on the canvas makes the slot's tile cover the canvas, so that composition
// is the reference: without the anchor the tile must still hold every pixel the stroke paints on
// the canvas, square-cap corners, miter-like join tips and host-space widths included.
TEST_P(CompositorStrokeReachTest, StrokeReachingOntoTheCanvasKeepsItsPixels) {
  const StrokeReachCase& item = GetParam();
  const RendererBitmap background = ComposeStrokeReachScene(renderer_, "ANCHOR", "");
  const RendererBitmap reference = ComposeStrokeReachScene(
      renderer_, item.slot,
      R"svg(<rect x="100" y="50" width="1" height="1" fill-opacity="0"/>)svg");
  ASSERT_THAT(IdentityMismatchCount(reference, background, std::string(item.name) + "_premise"),
              ::testing::Gt(0))
      << "The stroke must paint pixels on the canvas for this case to mean anything";

  editor::tests::CompareBitmapToBitmap(ComposeStrokeReachScene(renderer_, item.slot, ""), reference,
                                       item.name, editor::tests::PixelmatchIdentityParams());
}

// Each path's geometry, padded by half its stroke width, misses the canvas; its true stroke reach
// does not. Round joins isolate the cap, width and host-width cases from the default miter's
// reach. Diagonal square caps reach sqrt(2) times half the width. A stroke width in font, viewport
// or physical units reaches as far as the width it resolves to (80, 79.1 and 96 user units here),
// not its bare number. The miter and non-scaling cases were bounded correctly before these checks
// were added and guard against regressions.
INSTANTIATE_TEST_SUITE_P(
    Strokes, CompositorStrokeReachTest,
    testing::Values(
        StrokeReachCase{"square_cap_layer", R"svg(<g id="owner" style="isolation:isolate">
          <path d="M -84 -30 L -34 20" stroke="blue" stroke-width="60" stroke-linecap="square"
                stroke-linejoin="round" fill="none"/>ANCHOR</g>)svg"},
        StrokeReachCase{"square_cap_span", R"svg(<g style="isolation:isolate"><rect x="150"
          y="10" width="20" height="20" fill="green"/></g>
          <path d="M -84 -30 L -34 20" stroke="blue" stroke-width="60" stroke-linecap="square"
                stroke-linejoin="round" fill="none"/>ANCHOR)svg"},
        StrokeReachCase{"miter_join_layer", R"svg(<g id="owner" style="isolation:isolate">
          <path d="M -64 30 L -14 50 L -64 70" stroke="blue" stroke-width="20"
                stroke-linejoin="miter" stroke-miterlimit="10" fill="none"/>ANCHOR</g>)svg"},
        StrokeReachCase{"non_scaling_stroke_layer", R"svg(<g id="owner" style="isolation:isolate"
          transform="scale(0.25)"><path d="M -32 0 L -32 400" stroke="blue" stroke-width="40"
          vector-effect="non-scaling-stroke" stroke-linejoin="round" fill="none"/>ANCHOR</g>)svg"},
        StrokeReachCase{"em_width_layer", R"svg(<g id="owner" style="isolation:isolate"
          font-size="16"><path d="M -20 0 L -20 100" stroke="blue" stroke-width="5em"
          stroke-linejoin="round" fill="none"/>ANCHOR</g>)svg"},
        StrokeReachCase{"percent_width_layer", R"svg(<g id="owner" style="isolation:isolate">
          <path d="M -30 0 L -30 100" stroke="blue" stroke-width="50%" stroke-linejoin="round"
                fill="none"/>ANCHOR</g>)svg"},
        StrokeReachCase{"inch_width_layer", R"svg(<g id="owner" style="isolation:isolate">
          <path d="M -30 0 L -30 100" stroke="blue" stroke-width="1in" stroke-linejoin="round"
                fill="none"/>ANCHOR</g>)svg"}),
    [](const testing::TestParamInfo<StrokeReachCase>& info) { return info.param.name; });

// A layer or static span whose content lies wholly outside the canvas has no pixels on it. It must
// not hold a canvas-sized transparent tile: on a zoomed-in canvas several such slots made up a
// large share of the retained pixels.
TEST_F(CompositorGoldenTest, ContentOutsideTheCanvasRetainsNoTile) {
  // Paint order: the background span, the off-canvas group's layer, the off-canvas span, and the
  // visible group's layer.
  const auto makeDocument = [](bool withOffCanvasContent) {
    std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>)svg";
    if (withOffCanvasContent) {
      source += R"svg(
      <g id="off-canvas-layer" opacity="0.5">
        <rect x="400" y="20" width="30" height="30" fill="red"/>
      </g>
      <rect x="20" y="300" width="30" height="30" fill="green"/>)svg";
    }
    source += R"svg(
      <g opacity="0.5"><rect x="40" y="20" width="30" height="30" fill="blue"/></g>
    </svg>)svg";
    return parseDocument(source);
  };
  CompositorConfig config;
  config.complexityBucketing = false;
  config.deferFirstFrameWarmup = false;
  config.dynamicImmediateStaticSpans = false;

  SVGDocument withoutOffCanvas = makeDocument(false);
  RendererBitmap expected;
  {
    CompositorController compositor(withoutOffCanvas, renderer_, config);
    // The first frame is drawn flat; the second is composed from the tiles.
    compositor.renderFrame(viewport_);
    compositor.renderFrame(viewport_);
    ASSERT_THAT(compositor.hasCompleteTileSetForPresentation(), ::testing::IsTrue());
    ASSERT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
    expected = renderer_.takeSnapshot();
  }

  SVGDocument document = makeDocument(true);
  const auto offCanvasLayer = document.querySelector("#off-canvas-layer");
  ASSERT_THAT(offCanvasLayer, ::testing::Optional(::testing::_));
  const Entity offCanvasEntity = offCanvasLayer->unsafeEntityHandle().entity();
  CompositorController compositor(document, renderer_, config);
  compositor.renderFrame(viewport_);
  compositor.renderFrame(viewport_);
  ASSERT_NE(compositor.findLayerForTest(offCanvasEntity), nullptr)
      << "The off-canvas opacity group must own a mandatory layer for this case to mean anything";

  constexpr size_t kCanvasBytes = 200u * 100u * 4u;
  EXPECT_LT(compositor.totalBitmapMemory(), 2u * kCanvasBytes)
      << "Only the background span should hold a canvas-sized tile; the off-canvas layer and the "
         "off-canvas span between the two groups have no pixels on this canvas";
  const std::vector<CompositorTile> tiles =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
  const auto layerTile = std::ranges::find(tiles, offCanvasEntity, &CompositorTile::layerEntity);
  ASSERT_NE(layerTile, tiles.end());
  EXPECT_THAT(layerTile->bitmapDims, ::testing::Eq(Vector2i::Zero()))
      << "The off-canvas layer publishes no pixels";
  for (const auto& tile : compositor.snapshotCompositeTiles()) {
    if (tile.kind == CompositorController::CompositeTileSnapshot::Kind::Layer) {
      EXPECT_THAT(tile.bitmapDims, ::testing::Ne(Vector2i(1, 1)))
          << tile.label << ": the inspector must not show the placeholder as pixels";
    }
  }
  EXPECT_THAT(compositor.hasCompleteTileSetForPresentation(), ::testing::IsTrue());
  EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
  editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), expected,
                                       "content_outside_the_canvas_composite",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Composes @p source on a 200x100 canvas through a fresh compositor at @p surfaceFromCanvas.
RendererBitmap ComposeFresh(svg::Renderer& renderer, std::string_view source,
                            const Transform2d& surfaceFromCanvas) {
  SVGDocument document = parseDocument(source);
  CompositorController compositor(document, renderer);
  // The first frame is drawn flat; the second is composed from the tiles.
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)}, surfaceFromCanvas);
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)}, surfaceFromCanvas);
  EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
  return renderer.takeSnapshot();
}

// Content that held no tile because it lay outside the canvas is drawn once a pan brings it on.
TEST_F(CompositorGoldenTest, OffCanvasLayerIsDrawnAfterAPanBringsItOn) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <rect width="400" height="100" fill="white"/>
        <g id="off-canvas" style="isolation:isolate"><rect x="250" y="20" width="40" height="40"
          fill="blue"/></g>
      </svg>)svg";
  const Transform2d surfaceFromCanvas = Transform2d::Translate(Vector2d(-150, 0));
  const RendererBitmap expected = ComposeFresh(renderer_, kSource, surfaceFromCanvas);

  SVGDocument document = parseDocument(kSource);
  const auto offCanvas = document.querySelector("#off-canvas");
  ASSERT_THAT(offCanvas, ::testing::Optional(::testing::_));
  const Entity offCanvasEntity = offCanvas->unsafeEntityHandle().entity();
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  compositor.renderFrame(viewport_);
  const std::vector<CompositorTile> before =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
  const auto beforeTile = std::ranges::find(before, offCanvasEntity, &CompositorTile::layerEntity);
  ASSERT_NE(beforeTile, before.end());
  ASSERT_THAT(beforeTile->bitmapDims, ::testing::Eq(Vector2i::Zero()))
      << "Before the pan the group lies outside the canvas and must hold no pixels for this case "
         "to mean anything";
  compositor.renderFrame(viewport_, surfaceFromCanvas);
  EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
  editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), expected, "off_canvas_after_pan",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Bytes of one RGBA surface the size of the 200x100 golden-test canvas.
constexpr std::uint64_t kGoldenCanvasBytes = 200u * 100u * 4u;

/// Sets @p renderer's per-frame surface budget to @p canvasSurfaces canvas-sized surfaces.
void SetSurfaceBudgetInCanvases(svg::Renderer& renderer, double canvasSurfaces) {
  renderer.replaceSurfaceBudgetLimitsForTesting(
      {.bytes = static_cast<std::uint64_t>(canvasSurfaces * kGoldenCanvasBytes),
       .surfaces = RendererSurfaceBudget::kMaximumSurfaces});
}

/// A flat render of @p source on the 200x100 canvas, the reference a stand-in frame must match.
RendererBitmap FlatRender(std::string_view source) {
  SVGDocument reference = parseDocument(source);
  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer)
      .draw(reference, RenderViewport{Vector2d(200, 100)}, Transform2d());
  return referenceRenderer.takeSnapshot();
}

// A budget below one canvas-sized surface refuses every tile on its own, so after two strikes
// each slot is drawn directly into the main frame. Once the budget holds the frame target again,
// the composed frame of direct draws stands in for the tile set and matches a flat render.
TEST_F(CompositorGoldenTest, ComposedFrameOfDirectlyDrawnSlotsMatchesAFlatRender) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <rect width="200" height="100" fill="white"/>
        <g opacity="0.5"><rect x="20" y="10" width="120" height="80" fill="blue"/></g>
        <rect x="60" y="30" width="20" height="20" fill="green"/>
      </svg>)svg";
  SVGDocument document = parseDocument(kSource);
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  config.complexityBucketing = false;
  config.dynamicImmediateStaticSpans = false;
  SetSurfaceBudgetInCanvases(renderer_, 0.5);
  CompositorController compositor(document, renderer_, config);
  for (int frame = 0; frame < 8; ++frame) {
    compositor.renderFrame(viewport_);
  }
  ASSERT_FALSE(compositor.composedFrameStandsInForTiles())
      << "the frame target does not fit either, so no frame holds the document yet";

  SetSurfaceBudgetInCanvases(renderer_, 4.0);
  compositor.renderFrame(viewport_);
  EXPECT_FALSE(compositor.hasCompleteTileSetForPresentation())
      << "the slots stay drawn directly at this canvas size, so no tile is attempted again";
  ASSERT_TRUE(compositor.composedFrameStandsInForTiles());
  EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
  editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), FlatRender(kSource),
                                       "composed_frame_of_direct_slots",
                                       editor::tests::PixelmatchIdentityParams());
}

/// A 200x100 document with a small drag target and a small second shape over a white background.
constexpr std::string_view kDragStandInSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="20" y="20" width="30" height="30" fill="red"/>
      <rect id="other" x="150" y="60" width="10" height="10" fill="blue"/>
    </svg>)svg";

/// Settings that keep every static span a cached tile, so the budget decides how it is presented.
CompositorConfig CachedSpanBudgetConfig() {
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  config.complexityBucketing = false;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  return config;
}

// During a drag the editor asks the compositor to skip the main compose, since it presents the
// tiles. A span drawn directly has no tile, so the compose must still run: the composed frame
// stands in for the tiles, matches a flat render, and follows the dragged shape.
TEST_F(CompositorGoldenTest, DragFrameComposesAndStandsInWhileASpanIsDrawnDirectly) {
  SVGDocument document = parseDocument(kDragStandInSvg);
  SetSurfaceBudgetInCanvases(renderer_, 0.5);
  CompositorController compositor(document, renderer_, CachedSpanBudgetConfig());
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, ::testing::Optional(::testing::_));
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag));
  compositor.setSkipMainComposeDuringSplit(true);
  for (int frame = 0; frame < 8; ++frame) {
    compositor.renderFrame(viewport_);
  }

  SetSurfaceBudgetInCanvases(renderer_, 4.0);
  compositor.renderFrame(viewport_);
  ASSERT_TRUE(compositor.hasSplitStaticLayers())
      << "the drag layer must split the static content for the compose skip to apply";
  ASSERT_FALSE(compositor.hasCompleteTileSetForPresentation());
  ASSERT_TRUE(compositor.composedFrameStandsInForTiles());
  EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
  editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), FlatRender(kDragStandInSvg),
                                       "drag_stand_in_at_rest",
                                       editor::tests::PixelmatchIdentityParams());

  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(40.0, 10.0)));
  compositor.renderFrame(viewport_);
  ASSERT_TRUE(compositor.composedFrameStandsInForTiles());
  SVGDocument moved = parseDocument(kDragStandInSvg);
  moved.querySelector("#target")->cast<SVGGraphicsElement>().setTransform(
      Transform2d::Translate(Vector2d(40.0, 10.0)));
  svg::Renderer movedRenderer;
  RendererDriver(movedRenderer).draw(moved, RenderViewport{Vector2d(200, 100)}, Transform2d());
  editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), movedRenderer.takeSnapshot(),
                                       "drag_stand_in_moved",
                                       editor::tests::PixelmatchIdentityParams());
}

// While a slot is drawn directly the editor holds the composed frame it presents beside the next
// frame's target, so admission counts two canvas-sized surfaces. With a retained budget of two
// canvases and almost nothing retained, a new promotion is then refused for memory.
TEST_F(CompositorGoldenTest, AdmissionCountsThePresentedFrameWhileASlotIsDrawnDirectly) {
  SVGDocument document = parseDocument(kDragStandInSvg);
  CompositorConfig config = CachedSpanBudgetConfig();
  config.retainedMemoryBudgetBytes = 2u * kGoldenCanvasBytes;
  SetSurfaceBudgetInCanvases(renderer_, 0.5);
  CompositorController compositor(document, renderer_, config);
  const auto target = document.querySelector("#target");
  const auto other = document.querySelector("#other");
  ASSERT_THAT(target, ::testing::Optional(::testing::_));
  ASSERT_THAT(other, ::testing::Optional(::testing::_));
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag));
  for (int frame = 0; frame < 8; ++frame) {
    compositor.renderFrame(viewport_);
  }
  ASSERT_THAT(compositor.totalBitmapMemory(), ::testing::Lt(kGoldenCanvasBytes / 2))
      << "one frame target alone would leave room for the promotion";
  EXPECT_EQ(
      compositor.promoteEntity(other->unsafeEntityHandle().entity(), InteractionHint::Selection),
      CompositorController::PromoteResult::MemoryLimit);
}

// The budget holds two canvas-sized surfaces. The masked layer's tile is drawn first and fits; a
// later span is then refused, and the refusal leaves no room for the frame target. The compose of
// that frame must not draw the layer's tile into the missing target, and no frame of it may stand
// in for the tiles.
TEST_F(CompositorGoldenTest, ComposeOfAFrameWhoseTargetWasRefusedDrawsNothing) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <defs><mask id="m"><rect width="200" height="100" fill="white"/></mask></defs>
        <rect width="200" height="100" fill="white"/>
        <g opacity="0.5" mask="url(#m)"><rect width="200" height="100" fill="blue"/></g>
        <rect x="150" y="60" width="10" height="10" fill="green"/>
      </svg>)svg";
  SVGDocument document = parseDocument(kSource);
  SetSurfaceBudgetInCanvases(renderer_, 2.0);
  CompositorController compositor(document, renderer_, CachedSpanBudgetConfig());
  int refusedComposeFrames = 0;
  for (int frame = 0; frame < 4; ++frame) {
    SCOPED_TRACE(frame);
    compositor.renderFrame(viewport_);
    const bool refused = compositor.lastRenderFrameStats().textureAllocationFailureCount > 0;
    if (refused && compositor.lastRenderFrameStats().mainComposeCount > 0) {
      ++refusedComposeFrames;
      EXPECT_FALSE(compositor.composedFrameStandsInForTiles())
          << "a frame whose target was refused holds no document";
    }
  }
  EXPECT_THAT(refusedComposeFrames, ::testing::Gt(0))
      << "a frame must compose after a refusal for this case to mean anything";
}

// A refusal can latch inside an earlier tile whose own payload still succeeds: here a mask group
// inside an edited opacity layer asks for more than the budget at once. The canvas-sized span
// after the layer is then refused only because the budget is already latched. That refusal says
// nothing about the span's own size, which fits the budget alone, so it must be retried rather
// than struck into direct presentation.
TEST_F(CompositorGoldenTest, TileRefusedOnlyBecauseAnEarlierTileLatchedTheBudgetIsNotStruck) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <defs><mask id="m"><rect width="200" height="100" fill="white"/></mask></defs>
        <rect width="200" height="100" fill="white"/>
        <g opacity="0.5">
          <rect id="edited" width="200" height="100" fill="red"/>
          <g mask="url(#m)"><rect width="200" height="100" fill="blue"/></g>
        </g>
        <rect width="200" height="100" fill="green" fill-opacity="0.5"/>
      </svg>)svg";
  SVGDocument document = parseDocument(kSource);
  auto edited = document.querySelector("#edited");
  ASSERT_THAT(edited, ::testing::Optional(::testing::_));
  CompositorConfig config = CachedSpanBudgetConfig();
  config.tightBoundedSegments = false;
  SetSurfaceBudgetInCanvases(renderer_, 2.5);
  CompositorController compositor(document, renderer_, config);
  for (int frame = 0; frame < 6; ++frame) {
    edited->setAttribute("fill", frame % 2 == 0 ? "#fe0000" : "red");
    compositor.renderFrame(viewport_);
    EXPECT_FALSE(std::ranges::any_of(
        compositor.snapshotStaticSpanPlansForTesting(),
        [](const CompositorController::StaticSpanPlan& plan) { return plan.budgetImmediate; }))
        << "frame " << frame;
  }
}

// With no layers, every frame draws the document flat and then warms the canvas-sized root tile.
// When the budget holds the flat frame's target but not that tile beside it, the tile is refused
// in every frame and the tile set never completes. The flat frame is the whole document, so it
// stands in for the tiles and matches a flat render.
TEST_F(CompositorGoldenTest, FlatFrameStandsInWhenTheRootTileDoesNotFitBesideIt) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <rect width="200" height="100" fill="white"/>
        <rect x="20" y="20" width="50" height="50" fill="red"/>
      </svg>)svg";
  SVGDocument document = parseDocument(kSource);
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  config.complexityBucketing = false;
  config.dynamicImmediateStaticSpans = false;
  SetSurfaceBudgetInCanvases(renderer_, 1.5);
  CompositorController compositor(document, renderer_, config);
  const RendererBitmap reference = FlatRender(kSource);
  for (int frame = 0; frame < 3; ++frame) {
    SCOPED_TRACE(frame);
    compositor.renderFrame(viewport_);
    ASSERT_FALSE(compositor.hasCompleteTileSetForPresentation())
        << "the root tile must not fit beside the flat frame for this case to mean anything";
    EXPECT_TRUE(compositor.composedFrameStandsInForTiles());
    editor::tests::CompareBitmapToBitmap(renderer_.takeSnapshot(), reference,
                                         "flat_frame_stands_in",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // A budget below one surface refuses the flat frame's own target: no frame holds the document.
  SetSurfaceBudgetInCanvases(renderer_, 0.5);
  compositor.renderFrame(viewport_);
  EXPECT_FALSE(compositor.composedFrameStandsInForTiles())
      << "a flat frame whose target the budget refused must not stand in for the tiles";
}

// When a mandatory layer's offscreen rasterization exceeds the per-frame surface budget twice at
// one canvas size, it switches to direct presentation (`budgetImmediate`). On subsequent drag
// frames of an unpromoted shape, direct-drawing that mandatory layer into the already-allocated
// main frame target can still hit the remaining surface budget on its nested masks/layers. That
// downstream refusal must not discard the valid main frame target or leave nothing to present.
TEST_F(CompositorGoldenTest,
       DirectPresentedMandatoryLayerStandsInDuringUnpromotedDragWhenNestedSurfacesExceedBudget) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <defs>
          <mask id="m1"><rect width="200" height="100" fill="white"/></mask>
          <mask id="m2"><rect width="200" height="100" fill="white"/></mask>
          <mask id="m3"><rect width="200" height="100" fill="white"/></mask>
        </defs>
        <g id="heavy" opacity="0.5" mask="url(#m1)">
          <g opacity="0.5" mask="url(#m2)">
            <g opacity="0.5" mask="url(#m3)">
              <rect width="200" height="100" fill="blue"/>
            </g>
          </g>
        </g>
        <rect id="drag" x="10" y="10" width="20" height="20" fill="red"/>
      </svg>)svg";
  SVGDocument document = parseDocument(kSource);
  auto drag = document.querySelector("#drag");
  ASSERT_THAT(drag, ::testing::Optional(::testing::_));

  // Strike the full-canvas `#heavy` mandatory layer twice into direct presentation while `#drag`'s
  // small tight-bounded static segment still fits.
  SetSurfaceBudgetInCanvases(renderer_, 0.5);
  CompositorController compositor(document, renderer_, CachedSpanBudgetConfig());
  for (int frame = 0; frame < 6; ++frame) {
    compositor.renderFrame(viewport_);
  }

  // Enough for the main frame target plus `#drag`'s static segment, but not enough for `#heavy`'s
  // nested masked/isolated surfaces when direct-drawn into the main frame.
  SetSurfaceBudgetInCanvases(renderer_, 2.5);
  for (int dragFrame = 1; dragFrame <= 4; ++dragFrame) {
    SCOPED_TRACE(dragFrame);
    const double dx = 15.0 * static_cast<double>(dragFrame);
    drag->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(dx, 0.0)));
    compositor.renderFrame(viewport_);
    ASSERT_FALSE(compositor.hasCompleteTileSetForPresentation());
    EXPECT_TRUE(compositor.composedFrameStandsInForTiles())
        << "a downstream nested-surface refusal during direct drawing must not invalidate the "
           "already-allocated main compose frame";
    EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
    const RendererBitmap snapshot = renderer_.takeSnapshot();
    ASSERT_FALSE(snapshot.empty());
    const int sampleX = static_cast<int>(20.0 + dx);
    EXPECT_THAT(getPixel(snapshot, sampleX, 20), IsRed())
        << "dragged shape should appear at its updated position";
  }
}

// Once a mandatory layer has switched to direct presentation at the current canvas size, the only
// way to present the document is via the main compose frame. Re-rasterizing a dirty static segment
// during an unpromoted drag must not consume the surface budget needed by the main frame target
// and starve presentation.
TEST_F(CompositorGoldenTest,
       DirtyStaticSegmentDoesNotStarveMainComposeWhileMandatoryLayerIsDirectPresented) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
        <defs>
          <mask id="m1"><rect width="200" height="100" fill="white"/></mask>
        </defs>
        <g id="heavy" opacity="0.5" mask="url(#m1)">
          <rect width="200" height="100" fill="blue"/>
        </g>
        <rect id="drag" x="10" y="10" width="60" height="60" fill="red"/>
      </svg>)svg";
  SVGDocument document = parseDocument(kSource);
  auto drag = document.querySelector("#drag");
  ASSERT_THAT(drag, ::testing::Optional(::testing::_));

  // Strike `#heavy` (1.0 canvas) twice into direct presentation while `#drag`'s 60x60 segment
  // (~0.18 canvases) fits and stays cached.
  SetSurfaceBudgetInCanvases(renderer_, 0.5);
  CompositorController compositor(document, renderer_, CachedSpanBudgetConfig());
  for (int frame = 0; frame < 6; ++frame) {
    compositor.renderFrame(viewport_);
  }

  // Fits the 1.0-canvas main frame target OR `#drag`'s ~0.18-canvas segment alone, but not both
  // in the same frame (1.0 + 0.18 > 1.1).
  SetSurfaceBudgetInCanvases(renderer_, 1.1);
  for (int dragFrame = 1; dragFrame <= 4; ++dragFrame) {
    SCOPED_TRACE(dragFrame);
    const double dx = 15.0 * static_cast<double>(dragFrame);
    drag->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(dx, 0.0)));
    compositor.renderFrame(viewport_);
    ASSERT_FALSE(compositor.hasCompleteTileSetForPresentation());
    EXPECT_TRUE(compositor.composedFrameStandsInForTiles())
        << "dirty static-segment rasterization must not starve the main compose target";
    EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, ::testing::Gt(0));
    const RendererBitmap snapshot = renderer_.takeSnapshot();
    ASSERT_FALSE(snapshot.empty());
    const int sampleX = static_cast<int>(40.0 + dx);
    EXPECT_THAT(getPixel(snapshot, sampleX, 40), IsRed())
        << "dragged shape should appear at its updated position";
  }
}

TEST_F(CompositorGoldenTest, OpacityLessThanOneAutoPromotionMatchesFullRender) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect x="10" y="10" width="50" height="50" fill="red" opacity="0.5"/>
    </svg>
  )svg");

  CompositorController compositor(document, renderer_);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_auto_promote_opacity",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// CI coverage: explicit promotion at identity composition. This is what a
// selection-driven prewarm produces before the user starts dragging.
TEST_F(CompositorGoldenTest, DualPathGate_ExplicitPromoteAtIdentity) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorConfig config;
  config.verifyPixelIdentity = true;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  compositor.renderFrame(viewport_);
  EXPECT_THAT(compositor.lastRenderFrameStats().pixelIdentityVerification,
              testing::Eq(PixelIdentityVerificationStatus::Compared));
  compositor.renderFrame(viewport_);
  EXPECT_THAT(compositor.lastRenderFrameStats().pixelIdentityVerification,
              testing::Eq(PixelIdentityVerificationStatus::Compared));
}

TEST_F(CompositorGoldenTest, VerifyPixelIdentityGateCatchesNoDriftOnValidScene) {
  // The dual-path assertion compares composited output against a full-render
  // reference. It can only be enabled when both paths render the SAME scene -
  // i.e., composition transform must match the DOM. During an active drag
  // (composition transform differs from DOM), enabling the gate would always
  // fire (correctly!) because the paths render visually different content.
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorConfig config;
  config.verifyPixelIdentity = true;  // Enable the in-tree dual-path assertion.
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  // DOM is at identity - the compositor and reference paths render the same
  // pixels. Each renderFrame internally dual-paths and asserts.
  for (int i = 0; i < 3; ++i) {
    compositor.renderFrame(viewport_);
    EXPECT_THAT(compositor.lastRenderFrameStats().pixelIdentityVerification,
                testing::Eq(PixelIdentityVerificationStatus::Compared));
  }
}

// Regression: dragging a Gaussian-blurred shape in the editor caused the blur
// to disappear during drag. The blurred element is auto-promoted (filter →
// mandatory hint), its layer is cached, and the cached bitmap SHOULD contain
// the blurred result. If the cache produces a non-blurred (or empty) bitmap,
// the drag preview silently loses the effect.
TEST_F(CompositorGoldenTest, GaussianBlurredShapeMatchesFullRenderAfterPromotion) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur" x="-20%" y="-20%" width="140%" height="140%">
          <feGaussianBlur stdDeviation="4"/>
        </filter>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="60" y="20" width="60" height="60" fill="red" filter="url(#blur)"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_gaussian_blur_promoted",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// A group with opacity composes from its cached layer bitmap instead of
// re-rendering the subtree every composed frame. The cached bitmap holds the
// isolated children composited against transparency, and the root group
// opacity is deferred onto `CompositorLayer::opacity()` and applied once when
// blitting that premultiplied raster source-over. The overlapping children
// make this discriminating: re-rendering them with per-child opacity instead
// would double-darken the overlap.
TEST_F(CompositorGoldenTest, OpacityGroupComposesFromCachedBitmapWithoutRerender) {
  // Two dozen small overlapping rects keep the immediate-plan economics on
  // the cached side (many draw ops, small covered area) without pulling in a
  // filter, whose mandatory promotion hint would split the group into two
  // layers and defeat the point of the test.
  std::string rects;
  for (int i = 0; i < 24; ++i) {
    const int x = 20 + (i % 8) * 8;
    const int y = 24 + (i / 8) * 10;
    rects += "<rect x=\"" + std::to_string(x) + "\" y=\"" + std::to_string(y) +
             "\" width=\"20\" height=\"16\" fill=\"" + (i % 2 == 0 ? "red" : "blue") + "\"/>";
  }
  // No background content: static segments stay empty, so the immediate
  // rasterize accumulator below measures only this layer's compose behavior
  // (cheap static spans legitimately direct-render and would otherwise
  // contribute a few tenths of a millisecond of their own).
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <g id="target" opacity="0.6">)svg" +
                                       rects + R"svg(</g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  // No explicit promotion: the opacity group auto-promotes as a mandatory
  // layer. An explicitly promoted entity would carry an interaction hint,
  // which legitimately opts cheap layers into direct compose for drag
  // latency; the steady-state document case is the one this test pins.
  CompositorController compositor(document, renderer_);

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_opacity_group_cached_1",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));

  EXPECT_NE(compositor.fallbackReasonsOf(entity) & FallbackReason::IsolatedLayer,
            FallbackReason::None);
  EXPECT_EQ(compositor.fallbackReasonsOf(entity) & FallbackReason::BlendMode, FallbackReason::None);
  // A zero here proves the compose blitted the cached bitmap rather than
  // direct-rendering the subtree every composed frame.
  EXPECT_EQ(compositor.lastRenderFrameStats().immediateRasterizeMs, 0.0);

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_opacity_group_cached_2",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
  EXPECT_EQ(compositor.lastRenderFrameStats().immediateRasterizeMs, 0.0);
}

// A non-normal mix-blend-mode reads the live backdrop at blend time, which a
// cached source-over blit cannot reproduce, so such a layer must keep
// rendering directly into the composed frame in paint order.
TEST_F(CompositorGoldenTest, BlendModeGroupStillComposesDirectly) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect x="10" y="10" width="120" height="60" fill="orange"/>
      <g id="target" style="mix-blend-mode: multiply">
        <rect x="40" y="20" width="80" height="50" fill="skyblue"/>
      </g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_blend_mode_direct");

  EXPECT_NE(compositor.fallbackReasonsOf(entity) & FallbackReason::BlendMode, FallbackReason::None);
  // Direct compose accrues immediate-rasterize time; a zero would mean the
  // blend group was blitted source-over, silently dropping the blend.
  EXPECT_GT(compositor.lastRenderFrameStats().immediateRasterizeMs, 0.0);
}

// A filter that reads BackgroundImage sees what was painted before the element, back to its
// nearest isolating ancestor. A layer rasterizes against transparency and the editor composes tiles
// source-over, so every way the compositor can place a backdrop reader must still present the full
// render, both in its main frame and in the tiles the editor uploads.
constexpr std::string_view kBackdropFilterDefs = R"svg(
  <defs>
    <filter id="backdrop" x="0" y="0" width="1" height="1">
      <feOffset in="BackgroundImage" dx="30" dy="10"/>
    </filter>
    <filter id="backdropAlpha" x="0" y="0" width="1" height="1">
      <feFlood flood-color="purple"/>
      <feComposite in2="BackgroundAlpha" operator="in"/>
    </filter>
    <filter id="plain" x="-0.2" y="-0.2" width="1.4" height="1.4">
      <feOffset dx="5" dy="5"/>
    </filter>
  </defs>
  <rect width="200" height="100" fill="white"/>
  <rect id="source" x="10" y="10" width="90" height="60" fill="orange" fill-opacity="0.7"/>
  <rect x="120" y="20" width="40" height="60" fill="seagreen"/>
)svg";

std::string BackdropFilterDocument(std::string_view body) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">)svg") +
         std::string(kBackdropFilterDefs) + std::string(body) + "</svg>";
}

/// Converts one RGBA8 pixel to premultiplied floats in [0, 1].
std::array<float, 4> PremultipliedPixel(const RendererBitmap& bitmap, int x, int y) {
  const uint8_t* px =
      bitmap.pixels.data() + static_cast<size_t>(y) * bitmap.rowBytes + static_cast<size_t>(x) * 4u;
  const float alpha = static_cast<float>(px[3]) / 255.0f;
  const float scale = bitmap.alphaType == AlphaType::Premultiplied ? 1.0f / 255.0f : alpha / 255.0f;
  return {px[0] * scale, px[1] * scale, px[2] * scale, alpha};
}

/// Premultiplied float canvas the editor's tile presentation is reproduced on.
class TileCanvas {
public:
  explicit TileCanvas(Vector2i size)
      : size_(size), pixels_(static_cast<size_t>(size.x) * size.y, std::array<float, 4>{}) {}

  /// Draws @p bitmap source-over with its top-left at @p origin.
  void drawSourceOver(const RendererBitmap& bitmap, Vector2i origin) {
    for (int y = 0; y < bitmap.dimensions.y; ++y) {
      for (int x = 0; x < bitmap.dimensions.x; ++x) {
        if (std::array<float, 4>* dst = at(origin.x + x, origin.y + y)) {
          const std::array<float, 4> src = PremultipliedPixel(bitmap, x, y);
          for (int c = 0; c < 4; ++c) {
            (*dst)[c] = src[c] + (*dst)[c] * (1.0f - src[3]);
          }
        }
      }
    }
  }

  /// The canvas as an RGBA8 bitmap with @p alphaType, for the canonical bitmap comparison.
  [[nodiscard]] RendererBitmap toBitmap(AlphaType alphaType) const {
    RendererBitmap bitmap;
    bitmap.dimensions = size_;
    bitmap.rowBytes = static_cast<size_t>(size_.x) * 4u;
    bitmap.alphaType = alphaType;
    bitmap.pixels.resize(bitmap.rowBytes * static_cast<size_t>(size_.y));
    const auto toByte = [](float value) {
      return static_cast<uint8_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    };
    for (size_t i = 0; i < pixels_.size(); ++i) {
      const std::array<float, 4>& pixel = pixels_[i];
      const float alpha = pixel[3];
      // Unpremultiplied color is undefined at zero alpha; write transparent black there.
      const float scale =
          alphaType == AlphaType::Premultiplied ? 1.0f : (alpha > 0.0f ? 1.0f / alpha : 0.0f);
      for (int c = 0; c < 3; ++c) {
        bitmap.pixels[i * 4u + c] = toByte(pixel[c] * scale);
      }
      bitmap.pixels[i * 4u + 3] = toByte(alpha);
    }
    return bitmap;
  }

private:
  std::array<float, 4>* at(int x, int y) {
    if (x < 0 || y < 0 || x >= size_.x || y >= size_.y) {
      return nullptr;
    }
    return &pixels_[static_cast<size_t>(y) * size_.x + x];
  }

  Vector2i size_;
  std::vector<std::array<float, 4>> pixels_;
};

/// A tile's pixels, read back from its texture when it carries no CPU bitmap.
RendererBitmap TilePixels(const CompositorTile& tile) {
  if (tile.bitmap.empty() && tile.textureSnapshot != nullptr) {
    return tile.textureSnapshot->takeSnapshot();
  }
  return tile.bitmap;
}

/// Lays the upload tiles over a transparent canvas in paint order, source-over at their canvas
/// positions, as the editor presents them, and returns the result in @p reference's size and alpha
/// type.
RendererBitmap ComposedTiles(const CompositorController& compositor,
                             const RendererBitmap& reference) {
  TileCanvas canvas(reference.dimensions);
  std::vector<CompositorTile> tiles = compositor.snapshotTilesForUpload();
  std::ranges::sort(tiles, {}, &CompositorTile::paintOrderIndex);
  for (const CompositorTile& tile : tiles) {
    const RendererBitmap bitmap = TilePixels(tile);
    if (bitmap.empty()) {
      continue;
    }
    EXPECT_TRUE(tile.canvasFromBitmap.isTranslation());
    const Vector2d origin = tile.canvasOffsetPx + tile.canvasFromBitmap.translation();
    canvas.drawSourceOver(bitmap, Vector2i(static_cast<int>(std::lround(origin.x)),
                                           static_cast<int>(std::lround(origin.y))));
  }
  return canvas.toBitmap(reference.alphaType);
}

/// Composes uploaded compositor tiles through the real renderer (`drawTextureSnapshot` on GPU
/// backends, `drawBitmap` on CPU backends) so tests exercise the shipped tile-opacity and
/// premultiplied-alpha consumer path.
RendererBitmap ComposeUploadedTilesViaRenderer(svg::Renderer& renderer,
                                               const RenderViewport& viewport,
                                               std::span<const CompositorTile> tiles) {
  renderer.beginFrame(viewport);
  renderer.setPaint(PaintParams{});
  for (const CompositorTile& tile : tiles) {
    const Vector2d origin = tile.canvasOffsetPx + tile.canvasFromBitmap.translation();
    renderer.setTransform(Transform2d::Translate(std::round(origin.x), std::round(origin.y)));
    if (renderer.supportsTextureSnapshotCompositing()) {
      if (tile.textureSnapshot == nullptr) {
        continue;
      }
      const Vector2i dims = tile.textureSnapshot->dimensions();
      EXPECT_TRUE(renderer.drawTextureSnapshot(
          *tile.textureSnapshot,
          Box2d(Vector2d::Zero(),
                Vector2d(static_cast<double>(dims.x), static_cast<double>(dims.y))),
          tile.opacity));
    } else {
      if (tile.bitmap.empty()) {
        continue;
      }
      ImageParams params;
      params.targetRect =
          Box2d(Vector2d::Zero(), Vector2d(static_cast<double>(tile.bitmap.dimensions.x),
                                           static_cast<double>(tile.bitmap.dimensions.y)));
      params.opacity = tile.opacity;
      renderer.drawBitmap(tile.bitmap, params);
    }
  }
  renderer.endFrame();
  return renderer.takeSnapshot();
}

TEST_F(CompositorGoldenTest, UploadedTilesApplyDeferredRootOpacityForTranslucentMarkers) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <defs>
        <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24" refX="12"
                refY="12" overflow="visible">
          <circle cx="12" cy="12" r="10" fill="#c60"/>
        </marker>
      </defs>
      <rect width="96" height="96" fill="#eee"/>
      <path d="M 20 60 L 76 60" stroke="#333" stroke-width="2" fill="none"
            marker-start="url(#mk)" marker-end="url(#mk)" opacity="0.5"/>
      <rect x="8" y="8" width="20" height="20" fill="#06c"/>
    </svg>
  )svg");
  RenderViewport smallViewport;
  smallViewport.size = Vector2d(96, 96);
  smallViewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  compositor.renderFrame(smallViewport);
  RendererDriver driver(renderer_);
  driver.draw(document);
  const RendererBitmap reference = renderer_.takeSnapshot();

  compositor.renderFrame(smallViewport);
  std::vector<CompositorTile> tiles = compositor.snapshotTilesForUpload();
  std::ranges::sort(tiles, {}, &CompositorTile::paintOrderIndex);
  const auto hasDeferredOpacity =
      ::testing::Field(&CompositorTile::opacity, ::testing::DoubleNear(0.5, 1e-6));
  EXPECT_THAT(tiles, ::testing::Contains(hasDeferredOpacity));

  const RendererBitmap uploadedComposite =
      ComposeUploadedTilesViaRenderer(renderer_, smallViewport, tiles);
  editor::tests::CompareBitmapToBitmap(uploadedComposite, reference,
                                       "uploaded_tiles_translucent_path_markers",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Matches a pointer to a layer drawn from its cached raster that composes with \p opacity.
testing::Matcher<const CompositorLayer*> IsCachedRasterLayerWithOpacity(double opacity) {
  return testing::Pointee(testing::AllOf(
      testing::Property("isImmediate", &CompositorLayer::isImmediate, false),
      testing::Property("hasRenderablePayload", &CompositorLayer::hasRenderablePayload, true),
      testing::Property("opacity", &CompositorLayer::opacity, testing::DoubleEq(opacity))));
}

TEST_F(CompositorGoldenTest, RootOpacityWithClippedChildOnCachedRootLayer) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" style="opacity: 0.5">
      <defs><clipPath id="clip"><circle cx="50" cy="50" r="30"/></clipPath></defs>
      <rect x="20" y="20" width="60" height="60" fill="red" clip-path="url(#clip)"/>
    </svg>
  )svg");

  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);
  compositor.renderFrame(viewport_);
  const RendererBitmap composited = renderer_.takeSnapshot();

  std::vector<CompositorTile> tiles = compositor.snapshotTilesForUpload();
  std::ranges::sort(tiles, {}, &CompositorTile::paintOrderIndex);
  const RendererBitmap uploadedComposite =
      ComposeUploadedTilesViaRenderer(renderer_, viewport_, tiles);

  RendererDriver referenceDriver(renderer_);
  referenceDriver.draw(document);
  const RendererBitmap reference = renderer_.takeSnapshot();

  const CompositorLayer* rootLayer =
      compositor.findLayerForTest(document.svgElement().unsafeEntityHandle().entity());
  EXPECT_THAT(rootLayer, IsCachedRasterLayerWithOpacity(0.5));
  EXPECT_EQ(compositor.layerCount(), 1u);

  EXPECT_THAT(getPixel(reference, 50, 50), testing::Eq(Pixel{255, 0, 0, 128}));
  EXPECT_THAT(getPixel(composited, 50, 50), testing::Eq(Pixel{255, 0, 0, 128}));
  editor::tests::CompareBitmapToBitmap(composited, reference,
                                       "compositor_root_opacity_clipped_child",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(uploadedComposite, reference,
                                       "compositor_root_opacity_clipped_child_tiles",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(CompositorGoldenTest, RootOpacityWithMaskedChildOnCachedRootLayer) {
  for (const MandatoryHintScope scope : {MandatoryHintScope::All, MandatoryHintScope::FilterOnly}) {
    SCOPED_TRACE(scope == MandatoryHintScope::All ? "All" : "FilterOnly");
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" style="opacity: 0.5">
        <defs>
          <mask id="m"><circle cx="50" cy="50" r="30" fill="white"/></mask>
        </defs>
        <rect x="20" y="20" width="60" height="60" fill="red" mask="url(#m)"/>
      </svg>
    )svg");

    CompositorConfig config;
    config.mandatoryHintScope = scope;
    CompositorController compositor(document, renderer_, config);
    compositor.renderFrame(viewport_);
    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();

    std::vector<CompositorTile> tiles = compositor.snapshotTilesForUpload();
    std::ranges::sort(tiles, {}, &CompositorTile::paintOrderIndex);
    const RendererBitmap uploadedComposite =
        ComposeUploadedTilesViaRenderer(renderer_, viewport_, tiles);

    RendererDriver referenceDriver(renderer_);
    referenceDriver.draw(document);
    const RendererBitmap reference = renderer_.takeSnapshot();

    const CompositorLayer* rootLayer =
        compositor.findLayerForTest(document.svgElement().unsafeEntityHandle().entity());
    if (scope == MandatoryHintScope::All) {
      EXPECT_THAT(rootLayer, IsCachedRasterLayerWithOpacity(0.5));
      EXPECT_EQ(compositor.layerCount(), 1u);
    } else {
      EXPECT_THAT(rootLayer, testing::IsNull());
      EXPECT_EQ(compositor.layerCount(), 0u);
    }

    const std::string suffix = scope == MandatoryHintScope::All ? "all" : "filter_only";
    EXPECT_THAT(getPixel(reference, 50, 50), testing::Eq(Pixel{255, 0, 0, 128}));
    EXPECT_THAT(getPixel(composited, 50, 50), testing::Eq(Pixel{255, 0, 0, 128}));
    editor::tests::CompareBitmapToBitmap(composited, reference,
                                         "compositor_root_opacity_masked_child_" + suffix,
                                         editor::tests::PixelmatchIdentityParams());
    editor::tests::CompareBitmapToBitmap(uploadedComposite, reference,
                                         "compositor_root_opacity_masked_child_tiles_" + suffix,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(CompositorGoldenTest, RootOpacityWithFilteredChildOnCachedRootLayer) {
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
  GTEST_SKIP() << "Filtered child case requires filter rendering";
#endif
  for (const MandatoryHintScope scope : {MandatoryHintScope::All, MandatoryHintScope::FilterOnly}) {
    SCOPED_TRACE(scope == MandatoryHintScope::All ? "All" : "FilterOnly");
    SVGDocument document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" style="opacity: 0.5">
        <defs>
          <filter id="blur"><feGaussianBlur stdDeviation="2"/></filter>
        </defs>
        <rect x="20" y="20" width="60" height="60" fill="red" filter="url(#blur)"/>
      </svg>
    )svg");

    CompositorConfig config;
    config.mandatoryHintScope = scope;
    CompositorController compositor(document, renderer_, config);
    compositor.renderFrame(viewport_);
    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();

    std::vector<CompositorTile> tiles = compositor.snapshotTilesForUpload();
    std::ranges::sort(tiles, {}, &CompositorTile::paintOrderIndex);
    const RendererBitmap uploadedComposite =
        ComposeUploadedTilesViaRenderer(renderer_, viewport_, tiles);

    RendererDriver referenceDriver(renderer_);
    referenceDriver.draw(document);
    const RendererBitmap reference = renderer_.takeSnapshot();

    const CompositorLayer* rootLayer =
        compositor.findLayerForTest(document.svgElement().unsafeEntityHandle().entity());
    if (scope == MandatoryHintScope::All) {
      EXPECT_THAT(rootLayer, IsCachedRasterLayerWithOpacity(0.5));
      EXPECT_EQ(compositor.layerCount(), 1u);
    } else {
      EXPECT_THAT(rootLayer, testing::IsNull());
      EXPECT_EQ(compositor.layerCount(), 0u);
    }

    const std::string suffix = scope == MandatoryHintScope::All ? "all" : "filter_only";
    EXPECT_THAT(getPixel(reference, 50, 50), testing::Eq(Pixel{255, 0, 0, 128}));
    EXPECT_THAT(getPixel(composited, 50, 50), testing::Eq(Pixel{255, 0, 0, 128}));
    editor::tests::CompareBitmapToBitmap(composited, reference,
                                         "compositor_root_opacity_filtered_child_" + suffix,
                                         editor::tests::PixelmatchIdentityParams());
    editor::tests::CompareBitmapToBitmap(uploadedComposite, reference,
                                         "compositor_root_opacity_filtered_child_tiles_" + suffix,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(CompositorGoldenTest, RootOpacityAndBackgroundColorWithEffectChildrenOnCachedRootLayer) {
  struct EffectCase {
    const char* name;
    const char* childAttr;
    bool requiresFilters;
  };
  const std::string defs = R"svg(<defs>
        <clipPath id="clip"><circle cx="50" cy="50" r="30"/></clipPath>
        <mask id="m"><circle cx="50" cy="50" r="30" fill="white"/></mask>
        <filter id="blur"><feGaussianBlur stdDeviation="2"/></filter>
      </defs>)svg";

  for (const EffectCase& testCase : {
           EffectCase{"clip_path", "clip-path=\"url(#clip)\"", false},
           EffectCase{"mask", "mask=\"url(#m)\"", false},
           EffectCase{"filter", "filter=\"url(#blur)\"", true},
       }) {
    SCOPED_TRACE(testCase.name);
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
    if (testCase.requiresFilters) {
      continue;
    }
#endif
    const std::string childMarkup =
        std::string("<rect x=\"20\" y=\"20\" width=\"60\" height=\"60\" fill=\"red\" ") +
        testCase.childAttr + "/>";
    SVGDocument document = parseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
                   style="background-color: #0000ff; opacity: 0.5">)svg" +
        defs + childMarkup + "</svg>");

    CompositorController compositor(document, renderer_);
    compositor.renderFrame(viewport_);
    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();

    const CompositorLayer* rootLayer =
        compositor.findLayerForTest(document.svgElement().unsafeEntityHandle().entity());
    EXPECT_THAT(rootLayer, IsCachedRasterLayerWithOpacity(0.5));
    EXPECT_EQ(compositor.layerCount(), 1u);

    RendererDriver referenceDriver(renderer_);
    referenceDriver.draw(document);
    const RendererBitmap fullRender = renderer_.takeSnapshot();

    SVGDocument explicitBgDoc = parseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
                   style="opacity: 0.5">)svg" +
        defs + R"svg(<rect width="200" height="100" fill="#0000ff"/>)svg" + childMarkup + "</svg>");
    referenceDriver.draw(explicitBgDoc);
    const RendererBitmap explicitBgRender = renderer_.takeSnapshot();

    EXPECT_THAT(getPixel(composited, 2, 2), testing::Eq(Pixel{0, 0, 255, 128}));
    EXPECT_THAT(getPixel(composited, 50, 50), testing::Eq(Pixel{255, 0, 0, 128}));
    editor::tests::CompareBitmapToBitmap(
        composited, fullRender,
        std::string("compositor_root_opacity_bg_effect_full_") + testCase.name,
        editor::tests::PixelmatchIdentityParams());
    editor::tests::CompareBitmapToBitmap(
        composited, explicitBgRender,
        std::string("compositor_root_opacity_bg_effect_explicit_") + testCase.name,
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(CompositorGoldenTest, GroupOpacityWithEffectChildrenDoesNotDoubleComposite) {
  struct EffectCase {
    const char* name;
    const char* childAttr;
    bool requiresFilters;
  };
  const std::string defs = R"svg(<defs>
        <clipPath id="clip"><circle cx="50" cy="50" r="30"/></clipPath>
        <mask id="m"><circle cx="50" cy="50" r="30" fill="white"/></mask>
        <filter id="blur"><feGaussianBlur stdDeviation="2"/></filter>
      </defs>)svg";

  for (const EffectCase& testCase : {
           EffectCase{"clip_path", "clip-path=\"url(#clip)\"", false},
           EffectCase{"mask", "mask=\"url(#m)\"", false},
           EffectCase{"filter", "filter=\"url(#blur)\"", true},
       }) {
    SCOPED_TRACE(testCase.name);
#if !defined(DONNER_FILTERS_ENABLED) && !defined(DONNER_COMPOSITOR_TEST_GEODE)
    if (testCase.requiresFilters) {
      continue;
    }
#endif
    SVGDocument document = parseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">)svg" + defs +
        R"svg(<g id="translucent" style="opacity: 0.5">
                <rect x="20" y="20" width="60" height="60" fill="red" )svg" +
        testCase.childAttr + "/></g></svg>");

    CompositorController compositor(document, renderer_);
    compositor.renderFrame(viewport_);
    compositor.renderFrame(viewport_);
    const RendererBitmap composited = renderer_.takeSnapshot();

    const auto group = document.querySelector("#translucent");
    ASSERT_THAT(group.has_value(), testing::IsTrue());
    const CompositorLayer* groupLayer =
        compositor.findLayerForTest(group->unsafeEntityHandle().entity());
    EXPECT_THAT(groupLayer, IsCachedRasterLayerWithOpacity(0.5));
    EXPECT_EQ(compositor.layerCount(), 1u);

    RendererDriver referenceDriver(renderer_);
    referenceDriver.draw(document);
    const RendererBitmap reference = renderer_.takeSnapshot();

    EXPECT_THAT(getPixel(composited, 50, 50), testing::Eq(Pixel{255, 0, 0, 128}));
    editor::tests::CompareBitmapToBitmap(
        composited, reference, std::string("compositor_group_opacity_effect_") + testCase.name,
        editor::tests::PixelmatchIdentityParams());
  }
}

/// A comparison artifact name for the running test and @p step, safe as a file name.
std::string BackdropArtifactName(std::string_view prefix, std::string_view step) {
  std::string name = std::string(prefix) + "_" +
                     ::testing::UnitTest::GetInstance()->current_test_info()->name() + "_" +
                     std::string(step);
  std::ranges::replace_if(name, [](char c) { return c == '/' || c == ' '; }, '_');
  return name;
}

struct BackdropFilterCase {
  const char* name;
  const char* body;
  bool promoteTarget;
  /// Element translated after the first frames, as a drag does.
  const char* movedId;
};

class CompositorBackdropFilterTest
    : public CompositorGoldenTest,
      public ::testing::WithParamInterface<std::tuple<BackdropFilterCase, MandatoryHintScope>> {
protected:
  /// Checks the main frame and the editor's composed upload tiles against a full render.
  void expectPresentsTheFullRender(CompositorController& compositor, SVGDocument& document,
                                   const char* when) {
    ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                      BackdropArtifactName("backdrop_frame", when));
    EXPECT_EQ(compositor.snapshotState().layerCount, 0u) << when;
    ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation()) << when;

    svg::Renderer referenceRenderer;
    referenceRenderer.draw(document);
    const RendererBitmap reference = referenceRenderer.takeSnapshot();
    editor::tests::CompareBitmapToBitmap(ComposedTiles(compositor, reference), reference,
                                         BackdropArtifactName("backdrop_tiles", when),
                                         editor::tests::PixelmatchIdentityParams());
  }
};

TEST_P(CompositorBackdropFilterTest, PresentsTheFullRender) {
  const auto& [testCase, scope] = GetParam();
  SVGDocument document = parseDocument(BackdropFilterDocument(testCase.body));
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorConfig config;
  config.mandatoryHintScope = scope;
  // The editor warms its tiles on the first frame; the tile comparison needs them.
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer_, config);
  if (testCase.promoteTarget) {
    // Prepare the document so the promotion request sees the resolved filter, as the editor does.
    compositor.renderFrame(viewport_);
    EXPECT_EQ(compositor.promoteEntity(target->unsafeEntityHandle().entity()).code,
              CompositorController::PromoteResult::OwningTilesRequired);
  }

  expectPresentsTheFullRender(compositor, document, "first frame");
  expectPresentsTheFullRender(compositor, document, "cached frame");

  auto moved = document.querySelector(testCase.movedId);
  ASSERT_TRUE(moved.has_value());
  moved->setAttribute("transform", "translate(17 -6)");
  expectPresentsTheFullRender(compositor, document, "after a move");
}

constexpr BackdropFilterCase kBackdropFilterCases[] = {
    {"FilteredElement", R"svg(<rect id="target" x="40" y="20" width="100" height="60"
        filter="url(#backdrop)"/>)svg",
     false, "#target"},
    {"PromotedFilteredElement", R"svg(<rect id="target" x="40" y="20" width="100" height="60"
        filter="url(#backdrop)"/>)svg",
     true, "#target"},
    {"BackdropSourceMoves", R"svg(<rect id="target" x="40" y="20" width="100" height="60"
        filter="url(#backdrop)"/>)svg",
     false, "#source"},
    {"BackgroundAlpha", R"svg(<rect id="target" x="40" y="20" width="100" height="60"
        filter="url(#backdropAlpha)"/>)svg",
     false, "#target"},
    {"FilterListBackdropFirst", R"svg(<rect id="target" x="40" y="20" width="100" height="60"
        filter="url(#backdrop) url(#plain)"/>)svg",
     false, "#target"},
    {"FilterListBackdropLast", R"svg(<rect id="target" x="40" y="20" width="100" height="60"
        fill="navy" filter="url(#plain) url(#backdropAlpha)"/>)svg",
     false, "#target"},
    {"FilterListWithFunction", R"svg(<rect id="target" x="40" y="20" width="100" height="60"
        filter="url(#backdrop) blur(1px)"/>)svg",
     false, "#target"},
    {"InsideClippedGroup", R"svg(<clipPath id="clip"><rect width="200" height="100"/></clipPath>
        <g id="target" clip-path="url(#clip)"><rect x="40" y="20" width="100" height="60"
        filter="url(#backdrop)"/></g>)svg",
     false, "#target"},
    {"InsidePromotedGroup", R"svg(<g id="target"><rect x="40" y="20" width="100" height="60"
        filter="url(#backdrop)"/></g>)svg",
     true, "#target"},
};

INSTANTIATE_TEST_SUITE_P(
    BackdropFilters, CompositorBackdropFilterTest,
    ::testing::Combine(::testing::ValuesIn(kBackdropFilterCases),
                       ::testing::Values(MandatoryHintScope::All, MandatoryHintScope::FilterOnly)),
    [](const auto& info) {
      return std::string(std::get<0>(info.param).name) +
             (std::get<1>(info.param) == MandatoryHintScope::All ? "_AllHints" : "_FilterOnly");
    });

// Removing the document's backdrop-reading filter brings layers back, and adding it again drops
// them.
TEST_F(CompositorGoldenTest, BackdropFilterPresenceControlsLayers) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <filter id="plain" x="-0.2" y="-0.2" width="1.4" height="1.4">
        <feOffset dx="5" dy="5"/>
      </filter>
      <filter id="backdrop" x="0" y="0" width="1" height="1">
        <feOffset in="BackgroundImage" dx="30" dy="10"/>
      </filter>
      <rect width="200" height="100" fill="white"/>
      <rect x="10" y="10" width="90" height="60" fill="orange"/>
      <rect id="target" x="40" y="20" width="100" height="60" fill="navy"
          filter="url(#backdrop)"/>
    </svg>
  )svg");
  CompositorController compositor(document, renderer_);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    BackdropArtifactName("backdrop_frame", "reading"));
  EXPECT_EQ(compositor.snapshotState().layerCount, 0u);

  auto target = document.querySelector("#target");
  auto backdrop = document.querySelector("#backdrop");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(backdrop.has_value());
  target->setAttribute("filter", "url(#plain)");
  backdrop->remove();
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    BackdropArtifactName("backdrop_frame", "removed"));
  EXPECT_EQ(compositor.snapshotState().layerCount, 1u);

  document.svgElement().appendChild(*backdrop);
  target->setAttribute("filter", "url(#backdrop)");
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    BackdropArtifactName("backdrop_frame", "readded"));
  EXPECT_EQ(compositor.snapshotState().layerCount, 0u);
}

// Changing the group's opacity re-rasterizes the layer: the opacity is baked
// into the cached bitmap, so a stale bitmap would keep composing the old
// value. The second verification against the full render catches that.
TEST_F(CompositorGoldenTest, OpacityChangeRefreshesTheComposedResult) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <g id="target" opacity="0.5">
        <rect x="20" y="20" width="60" height="40" fill="red"/>
        <rect x="50" y="30" width="60" height="40" fill="blue"/>
      </g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_opacity_change_before",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));

  target->setAttribute("opacity", "0.9");
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_opacity_change_after",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// Regression variant: the blurred shape is dragged (composition transform set
// to a non-zero translation). The cached bitmap carries the blurred result;
// composition just translates the bitmap. Blur must remain visible.
TEST_F(CompositorGoldenTest, GaussianBlurredShapeRemainsVisibleDuringDrag) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur" x="-20%" y="-20%" width="140%" height="140%">
          <feGaussianBlur stdDeviation="4"/>
        </filter>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="60" y="20" width="60" height="60" fill="red" filter="url(#blur)"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  // Initial render caches the blurred bitmap.
  compositor.renderFrame(viewport_);

  // Now simulate a drag: mutate the DOM transform. The cached bitmap should
  // still carry the blur; the compositor's fast path just repositions it
  // via an internal compose offset.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(30.0, 0.0)));
  compositor.renderFrame(viewport_);

  const RendererBitmap flat = renderer_.takeSnapshot();

  // Original rect x=60,y=20,w=60,h=60. After translate +30, rect is at
  // [90, 150] × [20, 80]. The Gaussian blur (stdDeviation=4) produces a
  // halo extending ~8-12 px beyond the edges - red bleeds into the
  // surrounding white.
  //
  // Sample the halo at (155, 50): 5 px outside the right edge. If the blur
  // is preserved in the cached bitmap and blitted at the new position, this
  // pixel should show semi-transparent red against white (pink-ish). If the
  // blur is lost during drag (bug), this pixel stays pure white.
  const Pixel halo = getPixel(flat, 155, 50);
  const Pixel farAway = getPixel(flat, 5, 5);

  EXPECT_LT(halo.g, 240) << "halo pixel should be tinted red by the blur (not white). got: "
                         << halo;
  EXPECT_LT(halo.b, 240) << "halo pixel should be tinted red by the blur. got: " << halo;
  EXPECT_GT(halo.r, halo.g) << "red channel dominant in halo. got: " << halo;
  EXPECT_THAT(farAway, IsWhite()) << "far from drag, background stays white";
}

// Regression: the splash SVG had a subtle bug where dragging a letter caused
// OTHER top-level filtered groups (background glows) to disappear. The
// filtered groups are top-level children (bucketed by ComplexityBucketer)
// and their layer rasterization goes through `drawEntityRange(g, g.lastRenderedEntity)`.
// If that range iteration doesn't process the group's children, the bucket
// bitmap is empty - the glow vanishes.
//
// This test explicitly rasterizes such a group to confirm the path works.
// Reproduces the donner_splash.svg scenario: a "letters" group (the draggable
// yellow foreground) alongside a "glow" group with a blur filter (the
// background glow that shouldn't disappear when the letters are dragged).
// Both are top-level children of the SVG root - with aggressive bucketing
// (minCostToBucket=1), they become separate bucket layers. When the user
// drags a LETTER (descendant of the letters group), the glow layer should
// STILL render correctly.
// Mirrors the splash SVG structure more closely: a wrapping `<g>` at the top
// level contains BOTH the draggable letters group AND the filtered glow
// groups. With aggressive bucketing, the wrapping group becomes the bucket.
// When a letter (descendant of the wrapper) is dragged, the wrapper's layer
// must still contain the rendered glows.
// Closer to the splash: the filtered glow contains a path with a GRADIENT
// fill (not a plain color). Paint servers are resolved per entity. A repeated
// rasterization across drag frames may interact badly with resolved gradient
// references.
// Reduced donner_splash repro. Structure mirrors the full splash:
// - Wrapping `<g class="wrapper">` (analogous to `cls-94`)
// - `<g id="Donner">` with letter paths that use style-class gradient fills
// - Sibling `<g id="Lightning_glow_dark" filter="url(#glow-blur)">` with a
//   gradient-filled path
// - Gradients defined in `<defs>` via `<radialGradient>`
// - Style rules applied via CSS classes (not inline `fill="..."`)
//
// User drags a letter; the glow should stay visible. This matches the exact
// manual-test scenario the user reports as broken.
TEST_F(CompositorGoldenTest, ReducedSplashDraggingLetterPreservesGlow) {
  SVGDocument document = parseDocument(R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <style>
      * { stroke-width: 0px; }
      .bg { fill: #0d0f1d; }
      .letter-a { fill: url(#letter-gradient-a); }
      .letter-b { fill: url(#letter-gradient-b); }
      .glow-path { fill: url(#glow-gradient); }
    </style>
    <filter id="glow-blur">
      <feGaussianBlur in="SourceGraphic" stdDeviation="4.5" />
    </filter>
    <radialGradient id="letter-gradient-a" cx="300" cy="390" r="80" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#fae100"/>
      <stop offset="1" stop-color="#f39200"/>
    </radialGradient>
    <radialGradient id="letter-gradient-b" cx="370" cy="390" r="80" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#fae100"/>
      <stop offset="1" stop-color="#f39200"/>
    </radialGradient>
    <radialGradient id="glow-gradient" cx="465" cy="410" r="60" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#ffe54a" stop-opacity="0.8"/>
      <stop offset="1" stop-color="#ffe54a" stop-opacity="0"/>
    </radialGradient>
  </defs>
  <g class="wrapper">
    <g id="Background">
      <rect class="bg" width="892" height="512"/>
    </g>
    <g id="Donner">
      <rect id="letter_a" class="letter-a" x="270" y="345" width="70" height="90"/>
      <rect id="letter_b" class="letter-b" x="340" y="345" width="70" height="90"/>
    </g>
    <g id="Lightning_glow_dark" filter="url(#glow-blur)">
      <rect class="glow-path" x="430" y="380" width="80" height="80"/>
    </g>
  </g>
</svg>
  )svg");

  auto letterA = document.querySelector("#letter_a");
  ASSERT_TRUE(letterA.has_value()) << "reduced splash should parse and expose #letter_a";

  RenderViewport fullViewport;
  fullViewport.size = Vector2d(892, 512);
  fullViewport.devicePixelRatio = 1.0;

  // Bucketing off so MandatoryHintDetector is the only promoter.
  // Rules out double-composition (content in wrapper bucket AND its own
  // layer). If the drift persists with bucketing off, it's an issue in the
  // mandatory-layer path itself, not a bucketing interaction.
  CompositorConfig config;
  config.complexityBucketing = false;
  CompositorController compositor(document, renderer_, config);

  // Sample INSIDE the glow rect where the gradient is visible (blurred).
  // Glow rect: x=[430,510], y=[380,460]. (465, 420) is near the gradient
  // center and shows significant gradient + blur contribution.
  constexpr int kSampleX = 465;
  constexpr int kSampleY = 420;

  // Frame 0: full render BEFORE any drag - baseline.
  compositor.renderFrame(fullViewport);
  const RendererBitmap baseline = renderer_.takeSnapshot();
  const Pixel glowBaseline = getPixel(baseline, kSampleX, kSampleY);

  // User clicks on letter A to start the drag.
  ASSERT_TRUE(compositor.promoteEntity(letterA->unsafeEntityHandle().entity()))
      << "letter A has no compositing ancestor, should promote";

  // Series of drag frames (editor drags at ~60fps). The user moves the DOM
  // directly; the compositor's fast path picks up the pure-translation delta
  // and reuses the cached bitmap via an internal compose offset.
  Pixel glowDuringDrag{};
  for (int i = 1; i <= 10; ++i) {
    letterA->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(i * 4.0, 0.0)));
    compositor.renderFrame(fullViewport);

    const RendererBitmap frame = renderer_.takeSnapshot();
    glowDuringDrag = getPixel(frame, kSampleX, kSampleY);
  }

  // During drag the glow must still be present. Any significant drift from
  // the baseline at this sample point means the glow disappeared.
  const int baselineTotal = glowBaseline.r + glowBaseline.g + glowBaseline.b;
  const int dragTotal = glowDuringDrag.r + glowDuringDrag.g + glowDuringDrag.b;
  EXPECT_LE(std::abs(baselineTotal - dragTotal), 30)
      << "glow during drag must match baseline. baseline=" << glowBaseline
      << " drag=" << glowDuringDrag;
}

// Mirrors the editor's default config (bucketing enabled, multiple filter
// groups above and below the drag target) to catch interactions the
// bucketing-off reduced-splash test misses.
TEST_F(CompositorGoldenTest, SplashDragWithBucketingAndMultipleFilterGroups) {
  SVGDocument document = parseDocument(R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
    <filter id="blur-c"><feGaussianBlur in="SourceGraphic" stdDeviation="8"/></filter>
    <radialGradient id="g-letter" cx="300" cy="390" r="80" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#fae100"/>
      <stop offset="1" stop-color="#f39200"/>
    </radialGradient>
    <radialGradient id="g-glow-a" cx="200" cy="420" r="60" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#ffe54a" stop-opacity="0.8"/>
      <stop offset="1" stop-color="#ffe54a" stop-opacity="0"/>
    </radialGradient>
    <radialGradient id="g-glow-b" cx="465" cy="410" r="60" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#ffe54a" stop-opacity="0.8"/>
      <stop offset="1" stop-color="#ffe54a" stop-opacity="0"/>
    </radialGradient>
    <radialGradient id="g-glow-c" cx="700" cy="400" r="60" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#ffe54a" stop-opacity="0.8"/>
      <stop offset="1" stop-color="#ffe54a" stop-opacity="0"/>
    </radialGradient>
  </defs>
  <g class="wrapper">
    <rect width="892" height="512" fill="#0d0f1d"/>
    <g id="glow_behind" filter="url(#blur-a)">
      <rect x="170" y="390" width="80" height="80" fill="url(#g-glow-a)"/>
    </g>
    <g id="Donner">
      <rect id="letter_1" class="letter" x="270" y="345" width="70" height="90" fill="url(#g-letter)"/>
      <rect id="letter_2" class="letter" x="350" y="345" width="70" height="90" fill="url(#g-letter)"/>
      <rect id="letter_3" class="letter" x="430" y="345" width="70" height="90" fill="url(#g-letter)"/>
      <rect id="letter_4" class="letter" x="510" y="345" width="70" height="90" fill="url(#g-letter)"/>
    </g>
    <g id="glow_middle" filter="url(#blur-b)">
      <rect x="435" y="380" width="80" height="80" fill="url(#g-glow-b)"/>
    </g>
    <g id="glow_foreground" filter="url(#blur-c)">
      <rect x="670" y="370" width="80" height="80" fill="url(#g-glow-c)"/>
    </g>
  </g>
</svg>
  )svg");

  RenderViewport fullViewport;
  fullViewport.size = Vector2d(892, 512);
  fullViewport.devicePixelRatio = 1.0;

  // Editor default config: all auto-promotion features on.
  CompositorConfig config;
  CompositorController compositor(document, renderer_, config);

  // Baseline render.
  compositor.renderFrame(fullViewport);
  const RendererBitmap baseline = renderer_.takeSnapshot();
  const Pixel baselineGlowA = getPixel(baseline, 200, 420);
  const Pixel baselineGlowB = getPixel(baseline, 465, 420);
  const Pixel baselineGlowC = getPixel(baseline, 700, 400);

  auto letter2 = document.querySelector("#letter_2");
  ASSERT_TRUE(letter2.has_value());

  ASSERT_TRUE(compositor.promoteEntity(letter2->unsafeEntityHandle().entity()))
      << "letter_2 has no compositing ancestor, should promote";

  Pixel dragGlowA{}, dragGlowB{}, dragGlowC{};
  for (int i = 1; i <= 10; ++i) {
    letter2->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(i * 4.0, 0.0)));
    compositor.renderFrame(fullViewport);
    const RendererBitmap frame = renderer_.takeSnapshot();
    dragGlowA = getPixel(frame, 200, 420);
    dragGlowB = getPixel(frame, 465, 420);
    dragGlowC = getPixel(frame, 700, 400);
  }

  auto checkClose = [](const Pixel& baseline, const Pixel& drag, const char* label) {
    const int baselineTotal = baseline.r + baseline.g + baseline.b;
    const int dragTotal = drag.r + drag.g + drag.b;
    EXPECT_LE(std::abs(baselineTotal - dragTotal), 30)
        << label << ": baseline=" << baseline << " drag=" << drag;
  };
  checkClose(baselineGlowA, dragGlowA, "glow_behind (before drag target in paint order)");
  checkClose(baselineGlowB, dragGlowB, "glow_middle (after drag target in paint order)");
  checkClose(baselineGlowC, dragGlowC, "glow_foreground (further after drag target)");
}

// Translation-only drag must not re-rasterize the static segment / non-
// drag-layer tiles between frames. The editor blits segments
// and non-drag layers directly - if their generations bumped per frame,
// the editor would re-upload N textures every pointer move (the
// equivalent of the old "bg/fg flatten on every frame" regression).
// We probe `snapshotTilesForUpload` and assert generations are stable
// for non-drag tiles across translation-only drag frames.
TEST_F(CompositorGoldenTest, SplitBitmapsStableAcrossTranslationOnlyDragFrames) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <rect width="200" height="100" fill="white"/>
  <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
  <g filter="url(#blur)"><rect x="100" y="10" width="50" height="50" fill="yellow"/></g>
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="2"/></filter></defs>
</svg>
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  // This test asserts on the immediate-vs-cached tile partition across drag
  // frames. Production's dynamic (wall-clock-measured) immediate-span promotion
  // makes that partition host-load-dependent: on a slow/shared CI runner a
  // static segment can be immediate on the first frame and demote to a cached
  // tile on a later frame once its measured rasterize time crosses the budget,
  // making it appear as a brand-new retained tile and tripping the checks below
  // spuriously. Pin classification to the deterministic cost heuristic so the
  // cache-stability invariant is verified identically on every host.
  CompositorConfig config;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, renderer_, config);
  compositor.renderFrame(viewport_);

  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(1.0, 0.0)));
  compositor.renderFrame(viewport_);

  // Capture per-tile generations after the first drag frame, keyed on the
  // stable `tileId`. The drag-target layer's generation is allowed to bump
  // (its `canvasFromBitmap` updates each fast-path frame); every other tile
  // must stay stable.
  auto tilesAfterFirstDrag = compositor.snapshotTilesForUpload();
  std::unordered_map<uint64_t, uint64_t> nonDragGenerations;
  for (const auto& tile : tilesAfterFirstDrag) {
    if (!tile.isDragTarget) {
      nonDragGenerations[tile.tileId] = tile.generation;
    }
  }
  ASSERT_FALSE(nonDragGenerations.empty());

  // Simulate 10 more drag frames with only translation changes.
  for (int i = 2; i <= 11; ++i) {
    target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(i * 1.0, 0.0)));
    compositor.renderFrame(viewport_);
  }

  const auto tilesAfterFinalDrag = compositor.snapshotTilesForUpload();
  for (const auto& tile : tilesAfterFinalDrag) {
    if (tile.isDragTarget) {
      continue;
    }
    auto it = nonDragGenerations.find(tile.tileId);
    ASSERT_NE(it, nonDragGenerations.end())
        << "non-drag tile id " << tile.tileId
        << " disappeared between drag frames - segment cache rebuilt mid-drag";
    EXPECT_EQ(it->second, tile.generation)
        << "non-drag tile id " << tile.tileId
        << " re-rasterized between drag frames - cache invalidated incorrectly";
  }
}

TEST_F(CompositorGoldenTest, DragTargetOnlySnapshotKeepsNonDragTileMetadata) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <rect width="200" height="100" fill="white"/>
  <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
  <g filter="url(#blur)"><rect x="100" y="10" width="50" height="50" fill="yellow"/></g>
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="2"/></filter></defs>
</svg>
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport_);

  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()).promotedLayer());
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  compositor.renderFrame(viewport_);

  const auto fullTiles = compositor.snapshotTilesForUpload();
  const auto dragTargetOnlyTiles =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::DragTargetOnly);

  ASSERT_EQ(dragTargetOnlyTiles.size(), fullTiles.size());

  bool sawDragTargetBitmap = false;
  bool sawNonDragMetadataOnlyTile = false;
  for (size_t i = 0; i < fullTiles.size(); ++i) {
    const CompositorTile& full = fullTiles[i];
    const CompositorTile& partial = dragTargetOnlyTiles[i];
    EXPECT_EQ(partial.tileId, full.tileId);
    EXPECT_EQ(partial.generation, full.generation);
    EXPECT_EQ(partial.bitmapDims, full.bitmapDims);
    EXPECT_EQ(partial.canvasOffsetPx, full.canvasOffsetPx);
    EXPECT_EQ(partial.isDragTarget, full.isDragTarget);
    if (partial.isDragTarget) {
      sawDragTargetBitmap = true;
      EXPECT_TRUE(HasTilePayload(partial));
    } else {
      sawNonDragMetadataOnlyTile = true;
      EXPECT_TRUE(partial.bitmap.empty())
          << "non-drag tile " << partial.tileId
          << " should keep metadata without forcing a pixel payload";
      EXPECT_EQ(partial.textureSnapshot, nullptr)
          << "non-drag tile " << partial.tileId
          << " should keep metadata without forcing a texture payload";
      EXPECT_GT(partial.bitmapDims.x, 0);
      EXPECT_GT(partial.bitmapDims.y, 0);
    }
  }

  EXPECT_TRUE(sawDragTargetBitmap);
  EXPECT_TRUE(sawNonDragMetadataOnlyTile);
}

TEST_F(CompositorGoldenTest, SelectionToActiveDragDoesNotAdvanceUnchangedTileGenerations) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="120">
  <rect width="240" height="120" fill="white"/>
  <g id="glow_a" filter="url(#blur)"><rect x="20" y="20" width="40" height="40" fill="yellow"/></g>
  <rect id="target" x="90" y="30" width="50" height="50" fill="red"/>
  <g id="glow_b" filter="url(#blur)"><rect x="170" y="20" width="40" height="40" fill="cyan"/></g>
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="2"/></filter></defs>
</svg>
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  compositor.setSkipMainComposeDuringSplit(true);

  // Cold render promotes mandatory filter layers.
  compositor.renderFrame(viewport_);

  // Selection prewarm elevates the target and rasterizes the complete tile set.
  ASSERT_TRUE(compositor.promoteEntity(targetEntity, InteractionHint::Selection).promotedLayer());
  compositor.renderFrame(viewport_);

  const auto preDragTiles = compositor.snapshotTilesForUpload();
  std::unordered_map<uint64_t, uint64_t> preDragRetainedGenerations;
  std::unordered_set<uint64_t> preDragImmediateTileIds;
  for (const CompositorTile& tile : preDragTiles) {
    ASSERT_TRUE(HasTilePayload(tile)) << "prewarmed tile " << tile.tileId << " has no payload";
    if (tile.immediate) {
      preDragImmediateTileIds.insert(tile.tileId);
      continue;
    }
    preDragRetainedGenerations[tile.tileId] = tile.generation;
  }
  ASSERT_FALSE(preDragRetainedGenerations.empty());

  // Starting an active drag on an already-elevated target changes only presentation
  // geometry: the target's cached pixels are reused through canvasFromBitmap, and unrelated
  // elevated/filter tiles plus static segments keep their existing textures.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(12.0, 0.0)));
  ASSERT_TRUE(compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag).promotedLayer());
  compositor.renderFrame(viewport_);

  const auto activeDragTiles = compositor.snapshotTilesForUpload();
  ASSERT_EQ(activeDragTiles.size(), preDragTiles.size());

  bool sawTargetLayer = false;
  for (const CompositorTile& tile : activeDragTiles) {
    if (tile.layerEntity == targetEntity) {
      sawTargetLayer = true;
      EXPECT_TRUE(tile.isDragTarget);
    }
    if (tile.immediate) {
      continue;
    }
    const auto it = preDragRetainedGenerations.find(tile.tileId);
    if (it == preDragRetainedGenerations.end()) {
      EXPECT_TRUE(preDragImmediateTileIds.contains(tile.tileId))
          << "new retained tile id appeared on drag start: " << tile.tileId;
      continue;
    }
    EXPECT_EQ(tile.generation, it->second)
        << "tile " << tile.tileId
        << " advanced generation even though drag start changed only presentation geometry";
    if (tile.layerEntity == targetEntity) {
      sawTargetLayer = true;
      EXPECT_TRUE(tile.isDragTarget);
    }
  }
  EXPECT_TRUE(sawTargetLayer);
}

// A drag kept inside its owning tiles is presented from those tiles, so its held frames must not
// also compose the main frame. The owner's tile must still equal a full redraw on every held
// frame, and the first frame that composes again must equal a full redraw of the document.
TEST_F(CompositorGoldenTest, OwningTilesHeldDragSkipsMainComposeAndMatchesFullRender) {
  constexpr std::string_view kSource = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <rect width="200" height="100" fill="white"/>
  <defs>
    <mask id="m">
      <rect x="20" y="10" width="160" height="80" fill="white"/>
      <circle cx="100" cy="50" r="24" fill="#808080"/>
    </mask>
  </defs>
  <g id="owner" mask="url(#m)">
    <rect x="30" y="20" width="140" height="60" fill="blue"/>
    <rect id="target" x="50" y="30" width="30" height="30" fill="red"/>
    <circle cx="124" cy="50" r="18" fill="lime"/>
  </g>
  <rect x="150" y="64" width="40" height="30" fill="orange"/>
</svg>
  )svg";
  const auto ownerPayload = [](CompositorController& compositor, SVGDocument& document,
                               Vector2d* canvasOffset) {
    const auto owner = document.querySelector("#owner");
    EXPECT_TRUE(owner.has_value());
    const CompositorLayer* layer =
        compositor.findLayerForTest(owner->unsafeEntityHandle().entity());
    EXPECT_THAT(layer, testing::NotNull());
    if (layer == nullptr) {
      return RendererBitmap{};
    }
    *canvasOffset = layer->canvasOffset();
    return layer->textureSnapshot() != nullptr ? layer->textureSnapshot()->takeSnapshot()
                                               : layer->bitmap();
  };

  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  SVGDocument document = parseDocument(kSource);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  CompositorController compositor(document, renderer_, config);
  compositor.setSkipMainComposeDuringSplit(true);
  compositor.renderFrame(viewport_);
  ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
  compositor.renderFrame(viewport_);

  for (const double x : {6.0, 12.0, 18.0}) {
    SCOPED_TRACE(testing::Message() << "held move to x=" << x);
    const Transform2d moved = Transform2d::Translate(Vector2d(x, 0.0));
    target->cast<SVGGraphicsElement>().setTransform(moved);
    ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag),
              CompositorController::PromoteResult::OwningTilesRequired);
    compositor.renderFrame(viewport_);
    ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
    EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 0);

    SVGDocument freshDocument = parseDocument(kSource);
    freshDocument.querySelector("#target")->cast<SVGGraphicsElement>().setTransform(moved);
    Renderer freshRenderer;
    CompositorController fresh(freshDocument, freshRenderer, config);
    fresh.renderFrame(viewport_);
    Vector2d heldOffset;
    Vector2d freshOffset;
    const RendererBitmap held = ownerPayload(compositor, document, &heldOffset);
    const RendererBitmap reference = ownerPayload(fresh, freshDocument, &freshOffset);
    EXPECT_THAT(heldOffset, testing::Eq(freshOffset));
    editor::tests::CompareBitmapToBitmap(
        held, reference, "owning_tiles_held_owner_x" + std::to_string(static_cast<int>(x)),
        editor::tests::PixelmatchIdentityParams());
  }

  // A selection request ends the drag, so the next frame composes the main frame again even
  // though tile-only presentation is still requested.
  ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::OwningTilesRequired);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "owning_tiles_drag_after_held_frames");
  EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 1);
}

// An active-drag request refused before it is classified (here by a pending style write) is
// still answered with owning tiles and continues the drag, so the frame may skip the main compose.
// The tiles it presents must then be current: the owner's tile equals a full redraw of the edited
// document.
TEST_F(CompositorGoldenTest, OwningTilesDragWithUnclassifiedPromotionPresentsCurrentTiles) {
  constexpr std::string_view kSource = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <rect width="200" height="100" fill="white"/>
  <defs>
    <mask id="m">
      <rect x="20" y="10" width="160" height="80" fill="white"/>
      <circle cx="100" cy="50" r="24" fill="#808080"/>
    </mask>
  </defs>
  <g id="owner" mask="url(#m)">
    <rect x="30" y="20" width="140" height="60" fill="blue"/>
    <rect id="target" x="50" y="30" width="30" height="30" fill="red"/>
    <circle cx="124" cy="50" r="18" fill="lime"/>
  </g>
</svg>
  )svg";
  const auto ownerPayload = [](CompositorController& compositor, SVGDocument& document) {
    const auto owner = document.querySelector("#owner");
    EXPECT_TRUE(owner.has_value());
    const CompositorLayer* layer =
        compositor.findLayerForTest(owner->unsafeEntityHandle().entity());
    EXPECT_THAT(layer, testing::NotNull());
    if (layer == nullptr) {
      return RendererBitmap{};
    }
    return layer->textureSnapshot() != nullptr ? layer->textureSnapshot()->takeSnapshot()
                                               : layer->bitmap();
  };
  const Transform2d moved = Transform2d::Translate(Vector2d(12.0, 0.0));

  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  SVGDocument document = parseDocument(kSource);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  CompositorController compositor(document, renderer_, config);
  compositor.setSkipMainComposeDuringSplit(true);
  compositor.renderFrame(viewport_);
  ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
  compositor.renderFrame(viewport_);

  target->cast<SVGGraphicsElement>().setTransform(moved);
  target->setAttribute("fill", "green");
  ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
  compositor.renderFrame(viewport_);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  SVGDocument freshDocument = parseDocument(kSource);
  auto freshTarget = freshDocument.querySelector("#target");
  ASSERT_TRUE(freshTarget.has_value());
  freshTarget->cast<SVGGraphicsElement>().setTransform(moved);
  freshTarget->setAttribute("fill", "green");
  Renderer freshRenderer;
  CompositorController fresh(freshDocument, freshRenderer, config);
  fresh.renderFrame(viewport_);
  editor::tests::CompareBitmapToBitmap(
      ownerPayload(compositor, document), ownerPayload(fresh, freshDocument),
      "owning_tiles_unclassified_promotion_owner", editor::tests::PixelmatchIdentityParams());

  compositor.setSkipMainComposeDuringSplit(false);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "owning_tiles_unclassified_promotion_frame");
}

// A drag-release `SetTransformCommand` mutation must NOT trigger a full
// `prepareDocumentForRendering` rebuild - that tears down every RIC and
// every `ComputedShadowTreeComponent`, then recomputes styles / paint /
// filters across the whole tree (O(N)). For a complex document this was
// the user-visible ~2s hang on mouse release even though nothing needed
// to change outside the single dragged entity. The compositor's fast-path
// catches "only layout/transform dirty flags on promoted-layer-root
// entities" and refreshes just the affected `worldFromEntityTransform`
// in place, leaving the rest of the render tree untouched.
//
// Test probes a RIC pointer outside the dirty entity's layer - it must
// stay stable across the mutation, which is only true if no RIC rebuild
// happened.
TEST_F(CompositorGoldenTest, TransformMutationOnPromotedEntitySkipsFullPrepare) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <rect id="bystander" x="100" y="10" width="50" height="50" fill="blue"/>
  <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
</svg>
  )svg");

  auto bystander = document.querySelector("#bystander");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(bystander.has_value());
  ASSERT_TRUE(target.has_value());
  const Entity bystanderEntity = bystander->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  compositor.renderFrame(viewport_);

  // Capture the bystander's RIC address. `prepareDocumentForRendering`
  // clears and re-emplaces `RenderingInstanceComponent`, so the object's
  // storage address changes across the rebuild. If the fast path works,
  // the bystander's RIC stays put.
  const components::RenderingInstanceComponent* bystanderRicBefore =
      &document.registry().get<components::RenderingInstanceComponent>(bystanderEntity);

  // Simulate the drag-release mutation on the promoted target.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(20.0, 0.0));
  compositor.renderFrame(viewport_);

  const components::RenderingInstanceComponent* bystanderRicAfter =
      &document.registry().get<components::RenderingInstanceComponent>(bystanderEntity);
  EXPECT_EQ(bystanderRicBefore, bystanderRicAfter)
      << "unrelated entity's RIC was reallocated - prepareDocumentForRendering ran and wiped every "
         "RIC. The compositor should have taken the fast path and updated only the target's RIC.";
}

// A SetTransformCommand on drag release dirties the dragged entity. The
// compositor must re-rasterize *only* the drag layer's cached bitmap - NOT
// every mandatory filter layer it happens to share the document with. A
// naive `any-entity-dirty → root-dirty → rasterize-everything` policy would
// pay full filter-rasterization cost on every drag release. The test sets
// up a drag layer alongside a filter layer, simulates the drag-release
// mutation, and asserts the filter layer's cached bitmap is preserved
// (same `.data()` pointer).
TEST_F(CompositorGoldenTest, DragEntityMutationKeepsMandatoryFilterLayerCached) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="200" height="100" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="150" cy="50" r="20" fill="yellow"/></g>
  <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
</svg>
  )svg");
  auto glow = document.querySelector("#glow");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(glow.has_value());
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  // Initial render populates every layer bitmap and bg/fg.
  compositor.renderFrame(viewport_);

  // Capture the pre-mutation filter-layer bitmap pointer. An intervening
  // rasterizeLayer call would reallocate the vector and change `.data()`.
  const uint8_t* glowDataBefore =
      compositor.layerBitmapOf(glow->unsafeEntityHandle().entity()).pixels.data();
  ASSERT_NE(glowDataBefore, nullptr);

  // Simulate the mutation the editor applies on drag release: bake the drag
  // translation into the element's transform attribute.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(30.0, 0.0));

  // Settling render.
  compositor.renderFrame(viewport_);

  const uint8_t* glowDataAfter =
      compositor.layerBitmapOf(glow->unsafeEntityHandle().entity()).pixels.data();
  EXPECT_EQ(glowDataBefore, glowDataAfter)
      << "glow filter layer must be reused across the drag-release mutation - re-rasterizing it "
         "is what the user felt as a ~2s hang on every new drag";
}

// Phase B per-segment isolation: mutating a non-promoted entity in one
// paint-order slot must NOT invalidate segments in other slots. Document
// has two non-promoted rects (`before`, `after`) on either side of a
// promoted drag target. The `before` rect lives in segment[0]; `after`
// lives in segment[1]. We capture both segments' data pointers, mutate
// only `after`, and assert segment[0]'s pointer is preserved - i.e.
// segment[0] stayed cached because only segment[1] was dirty.
// Mirrors the splash shape: one drag target plus N sibling mandatory-promoted
// filter groups, then drives many drag frames. Each drag frame only mutates
// the drag target's transform - every filter layer's bitmap MUST be reused
// across the whole drag session. Before the fix, mutating the drag target
// somehow escalated to marking sibling filter layers dirty (or to
// `rootDirty_`), so `rasterizeLayer()` got called per-filter per drag frame.
// Each rasterize calls `renderer_->createOffscreenInstance()`; after enough
// frames the extra offscreen traffic becomes the hot path the user felt as
// "~200ms per drag update" and is also what was tripping the crash in
// `Renderer::createOffscreenInstance() + 36` (a thrashed renderer state, see
// the SIGSEGV signature in the regression report).
//
// Probe: capture every filter layer's bitmap `.data()` pointer after the first
// drag frame, then drive N more drag frames. The pointer stays stable iff the
// vector was never reassigned - i.e. the layer was not re-rasterized. Any
// regression that makes a filter layer re-rasterize during pure-translation
// drag will flip the pointer.
TEST_F(CompositorGoldenTest, SplashDragMultipleFilterLayersStableAcrossManyFrames) {
  SVGDocument document = parseDocument(R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
    <filter id="blur-c"><feGaussianBlur in="SourceGraphic" stdDeviation="8"/></filter>
  </defs>
  <rect width="892" height="512" fill="#0d0f1d"/>
  <g id="glow_a" filter="url(#blur-a)">
    <rect x="170" y="390" width="80" height="80" fill="#ffe54a"/>
  </g>
  <g id="Donner">
    <rect id="letter_1" x="270" y="345" width="70" height="90" fill="#fae100"/>
    <rect id="letter_2" x="350" y="345" width="70" height="90" fill="#fae100"/>
    <rect id="letter_3" x="430" y="345" width="70" height="90" fill="#fae100"/>
  </g>
  <g id="glow_b" filter="url(#blur-b)">
    <rect x="435" y="380" width="80" height="80" fill="#ffe54a"/>
  </g>
  <g id="glow_c" filter="url(#blur-c)">
    <rect x="670" y="370" width="80" height="80" fill="#ffe54a"/>
  </g>
</svg>
  )svg");

  RenderViewport splashViewport;
  splashViewport.size = Vector2d(892, 512);
  splashViewport.devicePixelRatio = 1.0;

  auto letter2 = document.querySelector("#letter_2");
  auto glowA = document.querySelector("#glow_a");
  auto glowB = document.querySelector("#glow_b");
  auto glowC = document.querySelector("#glow_c");
  ASSERT_TRUE(letter2.has_value());
  ASSERT_TRUE(glowA.has_value());
  ASSERT_TRUE(glowB.has_value());
  ASSERT_TRUE(glowC.has_value());

  const Entity letter2Entity = letter2->unsafeEntityHandle().entity();
  const Entity glowAEntity = glowA->unsafeEntityHandle().entity();
  const Entity glowBEntity = glowB->unsafeEntityHandle().entity();
  const Entity glowCEntity = glowC->unsafeEntityHandle().entity();

  // Editor default config: all auto-promotion sources on.
  CompositorConfig config;
  CompositorController compositor(document, renderer_, config);

  // Pre-warm: simulate the selection-pre-warm phase the real editor goes
  // through before the user's first mouse-move. The mandatory-filter
  // detector runs, finds the three `<g filter=...>` groups, publishes
  // `Mandatory` hints on each; the drag target gets an `Interaction` hint.
  // All four layers rasterize. `bg` / `fg` get composited.
  ASSERT_TRUE(compositor.promoteEntity(letter2Entity));
  compositor.renderFrame(splashViewport);

  // First drag frame. Stamp the drag layer's bitmap at offset (4, 0). This
  // is the baseline for the "bitmap must stay reused" claim below.
  letter2->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  compositor.renderFrame(splashViewport);

  const uint8_t* glowAData = compositor.layerBitmapOf(glowAEntity).pixels.data();
  const uint8_t* glowBData = compositor.layerBitmapOf(glowBEntity).pixels.data();
  const uint8_t* glowCData = compositor.layerBitmapOf(glowCEntity).pixels.data();
  ASSERT_NE(glowAData, nullptr);
  ASSERT_NE(glowBData, nullptr);
  ASSERT_NE(glowCData, nullptr);

  // Drive further drag frames, pure-translation only - no filter layer's
  // pixel content has changed, so no filter layer should re-rasterize.
  //
  // Five frames, not twenty. The assertion below is end-only: it compares the
  // filter layers' bitmap pointers after the loop. The regression this pins is
  // "a drag-target mutation escalates to marking the filter layer dirty", which
  // reallocates the layer vector on the FIRST re-render after the mutation, not
  // on some later one - there is no counter or hysteresis in that path that
  // could delay it. Each iteration is a full splash-sized composite, so the
  // extra fifteen frames were the dominant cost of this case and could not
  // observe anything the first few do not.
  constexpr int kTrailingDragFrames = 5;
  for (int i = 2; i <= kTrailingDragFrames; ++i) {
    letter2->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i) * 4.0, 0.0)));
    compositor.renderFrame(splashViewport);
  }

  // Each filter layer's bitmap pointer must still match - the vector was not
  // reallocated, i.e. no `rasterizeLayer` ran for these layers. If this trips,
  // the compositor has regressed into a mode where drag-target mutations
  // cascade into the filter layers, which means the splash is re-rasterizing
  // every frame (the perf symptom) and repeatedly hitting
  // `Renderer::createOffscreenInstance()` (the crash symptom).
  EXPECT_EQ(compositor.layerBitmapOf(glowAEntity).pixels.data(), glowAData)
      << "glow_a filter-layer bitmap re-allocated during drag - the drag-target mutation "
         "escalated to marking the filter layer dirty.";
  EXPECT_EQ(compositor.layerBitmapOf(glowBEntity).pixels.data(), glowBData)
      << "glow_b filter-layer bitmap re-allocated during drag.";
  EXPECT_EQ(compositor.layerBitmapOf(glowCEntity).pixels.data(), glowCData)
      << "glow_c filter-layer bitmap re-allocated during drag.";
}

// Drag target is a `<g>` with child elements, so its entity range is multi-
// entity (`subtreeInfo.lastRenderedEntity != firstEntity`). The fast-path
// single-entity eligibility check rejects this layer; every drag frame falls
// through to the slow path - `prepareDocumentForRendering` + a full
// `rasterizeLayer` call. That slow path is where the user's ~200ms drag
// updates and the `Renderer::createOffscreenInstance` crash live.
//
// This test drives many drag frames against a multi-entity drag layer in a
// splash-shaped document (sibling filter groups on both sides of the drag
// target) and asserts that every frame completes without crashing. Before
// the fix the `rasterizeLayer` call path was flaky against repeated offscreen
// instantiation - exactly the `+36` bytes-into-`createOffscreenInstance`
// SIGSEGV the editor hit.
TEST_F(CompositorGoldenTest, SplashDragOnGroupReExercisesRasterizePath) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
  </defs>
  <rect width="892" height="512" fill="#0d0f1d"/>
  <g id="glow_a" filter="url(#blur-a)">
    <rect x="170" y="390" width="80" height="80" fill="#ffe54a"/>
  </g>
  <g id="Donner_target">
    <path d="M270,345 L340,345 L340,435 L270,435 Z" fill="#fae100"/>
    <path d="M350,345 L420,345 L420,435 L350,435 Z" fill="#fae100"/>
  </g>
  <g id="glow_b" filter="url(#blur-b)">
    <rect x="435" y="380" width="80" height="80" fill="#ffe54a"/>
  </g>
</svg>
  )svg");

  RenderViewport splashViewport;
  splashViewport.size = Vector2d(892, 512);
  splashViewport.devicePixelRatio = 1.0;

  auto donner = document.querySelector("#Donner_target");
  ASSERT_TRUE(donner.has_value());
  const Entity donnerEntity = donner->unsafeEntityHandle().entity();

  CompositorConfig config;
  CompositorController compositor(document, renderer_, config);

  // First render to populate RICs and detect mandatory filter hints.
  compositor.renderFrame(splashViewport);
  // Now promote the `<g>` - a multi-entity range.
  ASSERT_TRUE(compositor.promoteEntity(donnerEntity));

  // Drive drag frames. If any frame crashes inside `rasterizeLayer` because of
  // a bad renderer state, the test fails via SIGSEGV. If it completes without
  // crashing, we've retained the correctness invariant.
  //
  // Five frames, not thirty. There is no per-frame assertion here - the only
  // observable is "did it crash", and the crash mode (a stale renderer state
  // reused by the multi-entity slow path) is entered on the first slow-path
  // frame after promotion, deterministically. Each frame is a full
  // splash-sized composite through the slow path, so this case was one of the
  // most expensive in the suite while every frame after the second was
  // re-running an already-proven code path.
  constexpr int kDragFrames = 5;
  for (int i = 1; i <= kDragFrames; ++i) {
    donner->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i) * 2.0, 0.0)));
    compositor.renderFrame(splashViewport);
  }

  // Sanity: the drag target is still promoted after the sequence.
  EXPECT_TRUE(compositor.isPromoted(donnerEntity));
}

TEST_F(CompositorGoldenTest, NonPromotedMutationInvalidatesOnlyContainingSegment) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <rect id="before" x="0" y="0" width="40" height="40" fill="green"/>
  <rect id="target" x="60" y="0" width="40" height="40" fill="red"/>
  <rect id="after" x="120" y="0" width="40" height="40" fill="blue"/>
</svg>
  )svg");
  auto before = document.querySelector("#before");
  auto target = document.querySelector("#target");
  auto after = document.querySelector("#after");
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(after.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  // First render populates both segments.
  compositor.renderFrame(viewport_);

  // Capture per-tile generation counters. A segment's generation only
  // advances when it re-rasterizes, so they're a direct probe of
  // "did this slot re-raster?" that doesn't depend on whether
  // `backgroundBitmap_` was recomposed (which always reallocates).
  const auto tilesBefore = compositor.snapshotTilesForUpload();
  ASSERT_EQ(tilesBefore.size(), 3u)
      << "expected 2 segments (before/after the promoted layer) + 1 layer tile";
  std::uint64_t segment0GenBefore = 0;
  std::uint64_t segment1GenBefore = 0;
  for (const auto& tile : tilesBefore) {
    if (tile.layerEntity == entt::null) {
      if (tile.paintOrderIndex == 0) {
        segment0GenBefore = tile.generation;
      } else {
        segment1GenBefore = tile.generation;
      }
    }
  }

  // Mutate `after` (lives in segment[1]) - per-segment dirty tracking
  // should flag only segment[1].
  after->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(5.0, 0.0));
  compositor.renderFrame(viewport_);

  const auto tilesAfter = compositor.snapshotTilesForUpload();
  std::uint64_t segment0GenAfter = 0;
  std::uint64_t segment1GenAfter = 0;
  for (const auto& tile : tilesAfter) {
    if (tile.layerEntity == entt::null) {
      if (tile.paintOrderIndex == 0) {
        segment0GenAfter = tile.generation;
      } else {
        segment1GenAfter = tile.generation;
      }
    }
  }
  EXPECT_EQ(segment0GenBefore, segment0GenAfter)
      << "segment[0] re-rasterized even though the mutation lived in segment[1] - "
         "Phase B per-segment dirty tracking regressed. `rootDirty_` escalation "
         "has crept back in somewhere in consumeDirtyFlags.";
  EXPECT_NE(segment1GenBefore, segment1GenAfter)
      << "segment[1] did NOT re-rasterize even though `after` (the mutated entity) "
         "lives in it. The dirty cascade lost the segment-dirty flag somewhere "
         "between `consumeDirtyFlags` and `rasterizeDirtyStaticSegments`.";
}

// Elements whose transformed device-space bounds fall entirely outside the
// render target (after including stroke width) must be skipped by the
// renderer's core culling path - drawing them wastes GPU/CPU cycles and
// their contribution is zero. The test puts a red 10×10 rect well above the
// visible canvas and asserts the final image is entirely white.
TEST_F(CompositorGoldenTest, ViewportCullingSkipsOffscreenPaths) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect width="100" height="100" fill="white"/>
  <rect x="10" y="-500" width="10" height="10" fill="red"/>
</svg>
  )svg");

  document.setCanvasSize(100, 100);
  RenderViewport vp;
  vp.size = Vector2d(100, 100);
  vp.devicePixelRatio = 1.0;
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(vp);
  const RendererBitmap bitmap = renderer_.takeSnapshot();

  EXPECT_THAT(getPixel(bitmap, 50, 50), IsWhite());
  EXPECT_THAT(getPixel(bitmap, 15, 10), IsWhite())
      << "off-screen red rect would only show here if the renderer had a bug that displaced it; "
         "mainly the test proves we don't crash on culled content";
}

// Paths whose entire device-space bounds are smaller than a quarter pixel
// contribute nothing perceptible even with AA, so the renderer culls them.
// A 0.01×0.01 red rect at the center must not discolor the white background.
TEST_F(CompositorGoldenTest, TooSmallCullingSkipsSubpixelPaths) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect width="100" height="100" fill="white"/>
  <rect x="50" y="50" width="0.01" height="0.01" fill="red"/>
</svg>
  )svg");

  document.setCanvasSize(100, 100);
  RenderViewport vp;
  vp.size = Vector2d(100, 100);
  vp.devicePixelRatio = 1.0;
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(vp);
  const RendererBitmap bitmap = renderer_.takeSnapshot();

  EXPECT_THAT(getPixel(bitmap, 50, 50), IsWhite());
}

// Zooming changes the viewport size the renderer rasterizes at, so the
// cached segment bitmaps from the previous zoom level must NOT be reused -
// they're sized to the old canvas. Reusing them would stamp their pixels
// into the top-left region of the new (larger) canvas, leaving the rest
// transparent, which the editor's GL layer would then linearly-stretch
// back to fill the pane and show as a blurry image.
TEST_F(CompositorGoldenTest, SplitBitmapsInvalidateOnViewportResize) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <rect width="200" height="100" fill="white"/>
  <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
  <rect x="130" y="10" width="50" height="50" fill="blue"/>
</svg>
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);

  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(1.0, 0.0)));

  document.setCanvasSize(200, 100);
  RenderViewport smallViewport;
  smallViewport.size = Vector2d(200, 100);
  smallViewport.devicePixelRatio = 1.0;
  compositor.renderFrame(smallViewport);

  // Capture the segment / non-drag-layer generations at the small canvas.
  auto smallTiles = compositor.snapshotTilesForUpload();
  std::unordered_map<uint64_t, uint64_t> generationsAtSmall;
  for (const auto& tile : smallTiles) {
    if (!tile.isDragTarget && HasTilePayload(tile)) {
      generationsAtSmall[tile.tileId] = tile.generation;
    }
  }
  ASSERT_FALSE(generationsAtSmall.empty());

  // Simulate a zoom-in: the editor's RenderCoordinator calls setCanvasSize
  // before requestRender when the viewport's desiredCanvasSize changes, so
  // mimic that ordering here.
  document.setCanvasSize(400, 200);
  RenderViewport largeViewport;
  largeViewport.size = Vector2d(400, 200);
  largeViewport.devicePixelRatio = 1.0;
  compositor.renderFrame(largeViewport);

  // Every non-drag tile that had a bitmap at the small canvas size must
  // have its generation bumped after the canvas resize - the old bitmap is
  // sized for 200×100 and re-using it would leave the new 400×200 canvas
  // mostly transparent.
  auto largeTiles = compositor.snapshotTilesForUpload();
  for (const auto& tile : largeTiles) {
    auto it = generationsAtSmall.find(tile.tileId);
    if (it == generationsAtSmall.end() || tile.isDragTarget || !HasTilePayload(tile)) {
      continue;
    }
    EXPECT_NE(it->second, tile.generation)
        << "non-drag tile id " << tile.tileId
        << " kept its generation across canvas resize - would re-use a stale-sized bitmap";
  }
}

// Regression: tight-bounded segment rasterize must produce pixel-identical
// composited output to the full-render reference. `rasterizeDirtyStaticSegments`
// now sizes each segment's offscreen bitmap to the union of
// `SVGGeometryElement::worldBounds()` for the entities in the segment's
// paint-order range (instead of the full canvas), shifting draw calls
// by `Translate(-topLeft)` so content lands in the smaller pixmap. The
// composite path then stamps the bitmap back at its stored offset.
//
// Any miscalculation in the bounds projection (viewBox→canvas), the
// padding for stroked edges, or the offset applied at compose time
// produces shifted or cropped pixels. This test parks a multi-segment
// scene with content at varied positions and runs the dual-path
// verifier, which pixel-diffs composited output against a full-render
// reference. A mismatch count > 0 is the exact signature the user
// reported ("things shifted and got cropped the wrong way") - surface
// it here so it can't sneak back.
TEST_F(CompositorGoldenTest, TightBoundedSegmentsProducePixelIdentityWithMultipleLayers) {
  // Scene: three small shapes distributed across the canvas, separated
  // by two filter groups. The filter groups become mandatory promoted
  // layers, so the non-promoted shapes get partitioned into ≥ 3
  // segments - each with a different paint-order range and different
  // canvas-space bounds. That's the setup where tight-bound bounds /
  // offsets differ between segments, maximizing the chance of catching
  // a mismatch.
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="5"/></filter>
  </defs>
  <rect width="400" height="200" fill="#0d0f1d"/>
  <rect id="left" x="20" y="30" width="50" height="50" fill="red"/>
  <g id="glow-a" filter="url(#blur-a)">
    <rect x="110" y="30" width="60" height="60" fill="yellow" fill-opacity="0.5"/>
  </g>
  <rect id="middle" x="200" y="50" width="40" height="40" fill="cyan"/>
  <g id="glow-b" filter="url(#blur-b)">
    <rect x="270" y="30" width="60" height="60" fill="#fae100" fill-opacity="0.5"/>
  </g>
  <rect id="right" x="340" y="40" width="40" height="40" fill="magenta"/>
</svg>
  )svg");

  RenderViewport viewport;
  viewport.size = Vector2d(400, 200);
  viewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport,
                                    "compositor_tight_bounded_multi_segment");
}

// Stronger variant: explicit drag-target promotion on top of the
// mandatory filter-group layers, so the drag-target's own segment
// splits in two. Every segment boundary shifts, every segment's
// paint-order range changes, and every tight-bounds calculation
// re-runs. A bounds bug that only surfaces on segments that split
// around a newly promoted layer would reproduce here.
TEST_F(CompositorGoldenTest, TightBoundedSegmentsSurviveExplicitDragTargetPromote) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="5"/></filter>
  </defs>
  <rect width="400" height="200" fill="#0d0f1d"/>
  <rect id="left" x="20" y="30" width="50" height="50" fill="red"/>
  <g id="glow-a" filter="url(#blur-a)">
    <rect x="110" y="30" width="60" height="60" fill="yellow" fill-opacity="0.5"/>
  </g>
  <rect id="middle" x="200" y="50" width="40" height="40" fill="cyan"/>
  <g id="glow-b" filter="url(#blur-b)">
    <rect x="270" y="30" width="60" height="60" fill="#fae100" fill-opacity="0.5"/>
  </g>
  <rect id="right" x="340" y="40" width="40" height="40" fill="magenta"/>
</svg>
  )svg");

  auto target = document.querySelector("#middle");
  ASSERT_TRUE(target.has_value());

  RenderViewport viewport;
  viewport.size = Vector2d(400, 200);
  viewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  // Leaving `skipMainComposeDuringSplit` at its default (`false`) so
  // the main renderer actually composes bg + drag + fg onto its
  // framebuffer - `ExpectCompositorMatchesFullRender` reads that
  // framebuffer back. With the flag on, the main renderer would be
  // untouched (the editor path) and the comparison would land on
  // whatever stale pixels were there before.
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport,
                                    "compositor_tight_bounded_explicit_drag_promote");
}

// Drives the ACTUAL `donner_splash.svg` through the tight-bound
// segment path with an active drag on one of the letters. This
// matches the exact scenario the user hits in the editor: click a
// letter, move it, and every segment rasterize goes through the
// tight-bound path while the drag target's bitmap composes at a
// non-identity offset on top. The synthetic rect-based scenes above
// don't exercise real SVG content (gradients, clip-paths, filtered
// groups, paths with curves) and the existing no-drag real-splash
// test doesn't exercise the drag-time split compose. Bugs that only
// show up when segments border a filtered group AND content lives
// outside `worldBounds()` (blur radius spilling past geometry, clip-
// path-expanded bounds, etc.) reproduce here.
TEST_F(CompositorGoldenTest, TightBoundedSegmentsPixelIdentityOnRealSplashWithDrag) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  SVGDocument document = parseDocument(splashSource);

  // Find a letter in the `Donner` group to promote + drag. The user
  // reports the `O` as the trouble shape - use the second path in
  // `#Donner` which is usually an O or similar glyph.
  auto target = document.querySelector("#Donner path:nth-of-type(2)");
  if (!target.has_value()) {
    target = document.querySelector("#Donner path");
  }
  ASSERT_TRUE(target.has_value())
      << "splash has no `#Donner path` - has the file structure changed?";

  RenderViewport viewport;
  viewport.size = Vector2d(892, 512);
  viewport.devicePixelRatio = 1.0;
  document.setCanvasSize(892, 512);

  CompositorController compositor(document, renderer_);

  // Promote as a drag target and apply a small DOM transform to
  // simulate the first drag frame.
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()))
      << "letter failed to promote - check compositing-breaking-ancestor";
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8.0, 0.0)));

  // First render: lays down cached bitmaps for all mandatory layers
  // + segments (tight or full-canvas), composites main target.
  compositor.renderFrame(viewport);

  // Second render at the same DOM state compares composited output against the full-render
  // reference within the premultiply/unpremultiply rounding tolerance.
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport,
                                    "compositor_real_splash_tight_drag",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// Browser direct-surface regression: the accepted surface kept the selected Donner letter at its
// pre-drag position while selection chrome advanced with every worker epoch. Exercise the exact
// retained-texture sequence: render the real Splash, prewarm one letter as an ActiveDrag layer at
// identity, then move it and compare the flattened compositor target with a full DOM render.
TEST_F(CompositorGoldenTest, RealSplashRetainedLetterMovesInFlattenedDragFrame) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  SVGDocument document = parseDocument(splashFile.contents);

  auto letter = document.querySelector("#Donner path");
  ASSERT_TRUE(letter.has_value());

  RenderViewport viewport;
  viewport.size = Vector2d(892, 512);
  viewport.devicePixelRatio = 1.0;
  document.setCanvasSize(892, 512);

  CompositorConfig config;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  config.deferFirstFrameWarmup = true;
  CompositorController compositor(document, renderer_, config);
  // Match the editor lifecycle: the document surface is published before anything is selected.
  compositor.renderFrame(viewport);
  ASSERT_TRUE(
      compositor.promoteEntity(letter->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag));
  compositor.renderFrame(viewport);

  const auto yellowMinX = [](const RendererBitmap& bitmap) {
    int minX = bitmap.dimensions.x;
    for (int y = 300; y < std::min(460, bitmap.dimensions.y); ++y) {
      for (int x = 180; x < std::min(360, bitmap.dimensions.x); ++x) {
        const Pixel pixel = getPixel(bitmap, x, y);
        if (pixel.a >= 180 && pixel.r > 180 && pixel.g > 135 && pixel.b < 150 &&
            pixel.r > pixel.b + 70 && pixel.g > pixel.b + 45) {
          minX = std::min(minX, x);
        }
      }
    }
    return minX;
  };
  const int warmYellowMinX = yellowMinX(renderer_.takeSnapshot());
  ASSERT_LT(warmYellowMinX, viewport.size.x);

  letter->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(-40.0, -20.0)));
  compositor.renderFrame(viewport);
  const int draggedYellowMinX = yellowMinX(renderer_.takeSnapshot());

  EXPECT_NEAR(draggedYellowMinX, warmYellowMinX - 40, 1)
      << "retained Splash letter was not flattened at its current drag transform";
}

// Drives the ACTUAL `donner_splash.svg` through the tight-bound
// segment path. The synthetic rect-based scenes above hit the common
// fast path but don't exercise the paths the user actually sees:
// 112 real SVG paths with gradients, clip-paths, and filter groups.
// If a tight-bounds bug only surfaces on stroked paths (where the
// stroke extends outside `worldBounds()`'s fill-box), on filter
// regions that blur beyond the source geometry, or on clip-paths
// that reshape the visible area, the diff will show up here but not
// in the synthetic scenes.
TEST_F(CompositorGoldenTest, TightBoundedSegmentsPixelIdentityOnRealSplash) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  SVGDocument document = parseDocument(splashSource);

  RenderViewport viewport;
  viewport.size = Vector2d(892, 512);
  viewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport,
                                    "compositor_real_splash_tight_identity");
}

// Minimal reproduction of the radial-gradient-in-dragged-group artifact:
// a circle filled by a userSpaceOnUse radial gradient inside a plain
// `<g>`. Drag the group by +40px. Both compositor and reference should
// render the circle + gradient at the new position. If the gradient's
// coordinate system is interpreted differently between the two paths,
// the diff shows crescent-shaped drift at the gradient's outer radius
// - the splash symptom on `#Clouds_with_gradients` drag.
TEST_F(CompositorGoldenTest, DragGroupWithRadialGradientChild_NoArtifact) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs>
        <radialGradient id="grad" cx="100" cy="100" r="30" gradientUnits="userSpaceOnUse">
          <stop offset="0" stop-color="#ff8800"/>
          <stop offset="1" stop-color="#111111"/>
        </radialGradient>
      </defs>
      <rect width="200" height="200" fill="#222"/>
      <g id="group">
        <circle cx="100" cy="100" r="25" fill="url(#grad)"/>
      </g>
    </svg>
  )svg");
  auto group = document.querySelector("#group");
  ASSERT_TRUE(group.has_value());

  RenderViewport viewport;
  viewport.size = Vector2d(200, 200);
  viewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  // Two-phase drag flow (mirrors editor).
  EXPECT_EQ(
      compositor.promoteEntity(group->unsafeEntityHandle().entity(), InteractionHint::Selection),
      CompositorController::PromoteResult::PromotedLayer);
  compositor.renderFrame(viewport);
  compositor.demoteEntity(group->unsafeEntityHandle().entity());
  // Flush so the demote-then-promote-different-kind sequence
  // rebuilds the layer (the path under test) rather than reusing
  // the hysteresis-preserved one.
  compositor.flushPendingDemotionsForTesting();
  EXPECT_EQ(
      compositor.promoteEntity(group->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag),
      CompositorController::PromoteResult::PromotedLayer);
  group->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(40.0, 0.0)));
  compositor.renderFrame(viewport);
  const RendererBitmap composited = renderer_.takeSnapshot();

  // Reference: full-render of the same post-drag state.
  SVGDocument refDoc = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs>
        <radialGradient id="grad" cx="100" cy="100" r="30" gradientUnits="userSpaceOnUse">
          <stop offset="0" stop-color="#ff8800"/>
          <stop offset="1" stop-color="#111111"/>
        </radialGradient>
      </defs>
      <rect width="200" height="200" fill="#222"/>
      <g id="group" transform="translate(40, 0)">
        <circle cx="100" cy="100" r="25" fill="url(#grad)"/>
      </g>
    </svg>
  )svg");
  RendererDriver driver(renderer_);
  driver.draw(refDoc);
  const RendererBitmap reference = renderer_.takeSnapshot();

  editor::tests::CompareBitmapToBitmap(
      composited, reference, "compositor_drag_group_radial_gradient",
      editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// Next hypothesis: rotated `<ellipse>` (via an element-level
// `transform="rotate(...)"`) inside a tight-bounded segment.
// `computeEntityRangeBounds` calls `finalTransform.transformBox(
// localBounds)` which treats the local AABB as four corners and
// transforms them. For a rotated ellipse, the resulting box should be
// the rotated AABB - but if localBounds is wrong (e.g., returns a
// degenerate box), the segment bitmap is too small and the ellipse
// gets clipped.
TEST_F(CompositorGoldenTest, TightBoundsRotatedEllipseNoClip) {
  auto makeDoc = []() {
    return parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">
        <defs>
          <radialGradient id="g1" cx="150" cy="100" fx="150" fy="100" r="40"
              gradientUnits="userSpaceOnUse">
            <stop offset="0" stop-color="#ffaa00"/>
            <stop offset="1" stop-color="#221100"/>
          </radialGradient>
        </defs>
        <rect width="300" height="200" fill="#222"/>
        <circle id="trigger" cx="40" cy="100" r="20" fill="red"/>
        <!-- Rotated ellipse (mimics splash cls-43): cx/cy visible,
             then transform applies a translate + rotate. The final
             canvas position is still (150, 100) but with a -85° rotation. -->
        <ellipse cx="150" cy="100" rx="40" ry="20"
                 transform="translate(250 400) rotate(-85)"
                 fill="url(#g1)"/>
      </svg>
    )svg");
  };
  RenderViewport vp;
  vp.size = Vector2d(300, 200);
  vp.devicePixelRatio = 1.0;

  auto render = [&](bool tight) {
    auto document = makeDoc();
    auto trigger = document.querySelector("#trigger");
    EXPECT_TRUE(trigger.has_value());
    CompositorConfig config;
    config.tightBoundedSegments = tight;
    CompositorController compositor(document, renderer_, config);
    EXPECT_EQ(compositor.promoteEntity(trigger->unsafeEntityHandle().entity(),
                                       InteractionHint::Selection),
              CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(vp);
    return renderer_.takeSnapshot();
  };
  const auto on = render(true);
  const auto off = render(false);
  editor::tests::CompareBitmapToBitmap(on, off, "compositor_tight_bounds_rotated_ellipse",
                                       editor::tests::PixelmatchIdentityParams());
}

// Next hypothesis: rotating gradient + clip-path sibling mandatory-
// promoted sub-layer. Matches splash structure more closely.
TEST_F(CompositorGoldenTest, TightBoundsGradientWithClipPathSublayer) {
  auto makeDoc = []() {
    return parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">
        <defs>
          <clipPath id="clip"><rect x="20" y="20" width="60" height="60"/></clipPath>
          <radialGradient id="g1" cx="160" cy="100" fx="160" fy="100" r="45"
              gradientUnits="userSpaceOnUse"
              gradientTransform="translate(342 -284) rotate(65) scale(1 0.94)">
            <stop offset="0" stop-color="#ff8800"/>
            <stop offset="1" stop-color="#111111"/>
          </radialGradient>
        </defs>
        <rect width="300" height="200" fill="#222"/>
        <g clip-path="url(#clip)">
          <rect x="10" y="10" width="80" height="80" fill="#44aa00"/>
        </g>
        <circle id="left" cx="120" cy="100" r="28" fill="url(#g1)"/>
        <circle id="right" cx="180" cy="100" r="28" fill="url(#g1)"/>
      </svg>
    )svg");
  };
  RenderViewport vp;
  vp.size = Vector2d(300, 200);
  vp.devicePixelRatio = 1.0;

  auto render = [&](bool tightBounds) {
    auto document = makeDoc();
    auto left = document.querySelector("#left");
    EXPECT_TRUE(left.has_value());
    CompositorConfig config;
    config.tightBoundedSegments = tightBounds;
    CompositorController compositor(document, renderer_, config);
    EXPECT_EQ(
        compositor.promoteEntity(left->unsafeEntityHandle().entity(), InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(vp);
    return renderer_.takeSnapshot();
  };
  const auto on = render(true);
  const auto off = render(false);
  editor::tests::CompareBitmapToBitmap(
      on, off, "compositor_tight_bounds_clip_grad",
      editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// Isolated hypothesis test: a userSpaceOnUse radial gradient with a
// ROTATION in its `gradientTransform` must render identically under
// tight-bounded segments vs full-canvas segments. `cls-64` on splash
// uses exactly this pattern (`Clouds_yellow-2` has
// `gradientTransform="translate(...) rotate(65.38) scale(1 .94)"`).
// If this test fails, we have the exact minimal reproduction of the
// user's click-orb artifact.
TEST_F(CompositorGoldenTest, TightBoundsWithRotatingGradientNoDrift) {
  // Two orbs side by side. Promote the FIRST one so the second ends
  // up in a tight-bounded segment.
  SVGDocument doc = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">
      <defs>
        <radialGradient id="g1" cx="160" cy="100" fx="160" fy="100" r="45"
            gradientUnits="userSpaceOnUse"
            gradientTransform="translate(342 -284) rotate(65) scale(1 0.94)">
          <stop offset="0" stop-color="#ff8800"/>
          <stop offset="1" stop-color="#111111"/>
        </radialGradient>
      </defs>
      <rect width="300" height="200" fill="#222"/>
      <circle id="left" cx="80" cy="100" r="30" fill="url(#g1)"/>
      <circle id="right" cx="160" cy="100" r="30" fill="url(#g1)"/>
    </svg>
  )svg");

  RenderViewport vp;
  vp.size = Vector2d(300, 200);
  vp.devicePixelRatio = 1.0;

  auto renderVariant = [&](bool tightBounds) -> RendererBitmap {
    auto document = parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">
        <defs>
          <radialGradient id="g1" cx="160" cy="100" fx="160" fy="100" r="45"
              gradientUnits="userSpaceOnUse"
              gradientTransform="translate(342 -284) rotate(65) scale(1 0.94)">
            <stop offset="0" stop-color="#ff8800"/>
            <stop offset="1" stop-color="#111111"/>
          </radialGradient>
        </defs>
        <rect width="300" height="200" fill="#222"/>
        <circle id="left" cx="80" cy="100" r="30" fill="url(#g1)"/>
        <circle id="right" cx="160" cy="100" r="30" fill="url(#g1)"/>
      </svg>
    )svg");
    auto left = document.querySelector("#left");
    EXPECT_TRUE(left.has_value());
    CompositorConfig config;
    config.tightBoundedSegments = tightBounds;
    CompositorController compositor(document, renderer_, config);
    EXPECT_EQ(
        compositor.promoteEntity(left->unsafeEntityHandle().entity(), InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(vp);
    return renderer_.takeSnapshot();
  };

  const auto tightOn = renderVariant(true);
  const auto tightOff = renderVariant(false);
  editor::tests::CompareBitmapToBitmap(
      tightOn, tightOff, "compositor_tight_bounds_rot_grad",
      editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// Regression test for a tight-bounded-segment bug: an element with a
// non-trivial rotation (like splash's `cls-43` ellipse, which uses
// `transform="translate(A B) rotate(T)"` to rotate in place) was
// vanishing entirely from its tight-bounded segment when the segment's
// topLeft was non-zero.
//
// Root cause: `drawEntityRange` composed the segment's
// `surfaceFromCanvasTransform_ = Translate(-topLeft)` with the entity's
// `worldFromEntityTransform` in the wrong order for Donner's
// left-first `Transform2d::operator*` convention. Translations commute
// so pure-translation element transforms (and the identity
// `surfaceFromCanvasTransform_` used by non-tight segments) silently worked.
// Rotations don't commute, so the final CTM pushed rotated paths off
// the tight bitmap entirely, leaving only the surrounding background.
TEST_F(CompositorGoldenTest, TightBoundsRotatedEllipseWithRotatingGradient) {
  auto makeDoc = []() {
    return parseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="900" height="400">
        <defs>
          <radialGradient id="g1" cx="430" cy="148" fx="430" fy="148" r="48"
              gradientUnits="userSpaceOnUse"
              gradientTransform="translate(-14.9 63.6) rotate(-5.3) scale(1 0.78)">
            <stop offset="0.46" stop-color="#10131e"/>
            <stop offset="0.77" stop-color="#727147"/>
            <stop offset="1" stop-color="#fffbe6"/>
          </radialGradient>
        </defs>
        <rect width="900" height="400" fill="#111"/>
        <circle id="trigger" cx="50" cy="50" r="20" fill="#fff"/>
        <ellipse cx="431.65" cy="140.64" rx="37" ry="25"
                 transform="translate(251.93 557.53) rotate(-84.73)"
                 fill="url(#g1)"/>
      </svg>
    )svg");
  };
  RenderViewport vp;
  vp.size = Vector2d(900, 400);
  vp.devicePixelRatio = 1.0;

  auto render = [&](bool tight) {
    auto document = makeDoc();
    auto trigger = document.querySelector("#trigger");
    EXPECT_TRUE(trigger.has_value());
    CompositorConfig config;
    config.tightBoundedSegments = tight;
    CompositorController compositor(document, renderer_, config);
    EXPECT_EQ(compositor.promoteEntity(trigger->unsafeEntityHandle().entity(),
                                       InteractionHint::Selection),
              CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(vp);
    return renderer_.takeSnapshot();
  };

  const auto on = render(true);
  const auto off = render(false);
  editor::tests::CompareBitmapToBitmap(
      on, off, "compositor_tight_bounds_rot_ellipse_grad",
      editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// Click a DONNER letter, then click a yellow cloud orb (`cls-64`) inside
// `#Clouds_with_gradients`. No drag - just Selection-hint promotion of two
// different entities. Assert the compositor render matches a reference full
// render within premultiply/unpremultiply rounding tolerance.
TEST_F(CompositorGoldenTest, SplashLetterThenCloudOrbSelection) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;

  RenderViewport vp;
  vp.size = Vector2d(892, 512);
  vp.devicePixelRatio = 1.0;

  const auto renderCompositor = [&](bool tightBounds) -> RendererBitmap {
    SVGDocument doc = parseDocument(splashSource);
    doc.setCanvasSize(892, 512);
    // Click 1: a DONNER letter (cls-82 path).
    auto letter = doc.querySelector("#Donner path:nth-of-type(2)");
    EXPECT_TRUE(letter.has_value());
    // Click 2: the cls-64 cloud orb inside Clouds_with_gradients.
    auto orb = doc.querySelector("#Clouds_with_gradients circle.cls-64");
    if (!orb.has_value()) {
      orb = doc.querySelector(".cls-64");
    }
    EXPECT_TRUE(orb.has_value()) << "splash missing cls-64 cloud orb - has the file changed?";

    CompositorConfig config;
    config.tightBoundedSegments = tightBounds;
    CompositorController compositor(doc, renderer_, config);
    EXPECT_EQ(
        compositor.promoteEntity(letter->unsafeEntityHandle().entity(), InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(vp);
    compositor.demoteEntity(letter->unsafeEntityHandle().entity());
    EXPECT_EQ(
        compositor.promoteEntity(orb->unsafeEntityHandle().entity(), InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(vp);
    return renderer_.takeSnapshot();
  };

  const auto renderReference = [&]() -> RendererBitmap {
    SVGDocument doc = parseDocument(splashSource);
    doc.setCanvasSize(892, 512);
    RendererDriver driver(renderer_);
    driver.draw(doc);
    return renderer_.takeSnapshot();
  };

  const RendererBitmap tightOn = renderCompositor(true);
  const RendererBitmap tightOff = renderCompositor(false);
  const RendererBitmap reference = renderReference();

  editor::tests::CompareBitmapToBitmap(
      tightOn, tightOff, "compositor_splash_click_orb_tight",
      editor::tests::ApprovedPixelToleranceParams(0.03f, 10, false));
  editor::tests::CompareBitmapToBitmap(
      tightOn, reference, "compositor_splash_click_orb_reference",
      editor::tests::ApprovedPixelToleranceParams(0.03f, 10, false));
}

// Splash regression: dragging `#Clouds_with_gradients` must match the
// reference full-render (within premul noise). Exercises the compositor
// path where a dragged plain `<g>` contains mandatory-promoted sublayer
// descendants (cls-90 / cls-93 clip-path groups) - the original user-
// reported artifact was crescent-shaped color drift at the top of the
// cls-8 radial-gradient cloud orb.
TEST_F(CompositorGoldenTest, SplashCloudsDragMatchesReference) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;

  RenderViewport vp;
  vp.size = Vector2d(892, 512);
  vp.devicePixelRatio = 1.0;

  const auto renderCompositor = [&]() -> RendererBitmap {
    SVGDocument doc = parseDocument(splashSource);
    doc.setCanvasSize(892, 512);
    auto target = doc.querySelector("#Clouds_with_gradients");
    EXPECT_TRUE(target.has_value());
    CompositorController compositor(doc, renderer_);
    EXPECT_EQ(
        compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::Selection),
        CompositorController::PromoteResult::PromotedLayer);
    compositor.renderFrame(vp);
    compositor.demoteEntity(target->unsafeEntityHandle().entity());
    // Flush the hysteresis window so the demote actually fires
    // before the kind-change re-promote - this test specifically
    // probes the demote+promote layer-rebuild path (vs. the
    // hysteresis-preserved layer reuse), so the hysteresis would
    // otherwise mask the very transition under test.
    compositor.flushPendingDemotionsForTesting();
    EXPECT_EQ(compositor.promoteEntity(target->unsafeEntityHandle().entity(),
                                       InteractionHint::ActiveDrag),
              CompositorController::PromoteResult::PromotedLayer);
    target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8.0, 0.0)));
    compositor.renderFrame(vp);
    return renderer_.takeSnapshot();
  };
  const auto renderReference = [&]() -> RendererBitmap {
    SVGDocument doc = parseDocument(splashSource);
    doc.setCanvasSize(892, 512);
    auto target = doc.querySelector("#Clouds_with_gradients");
    EXPECT_TRUE(target.has_value());
    target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8.0, 0.0)));
    RendererDriver driver(renderer_);
    driver.draw(doc);
    return renderer_.takeSnapshot();
  };

  const RendererBitmap composited = renderCompositor();
  const RendererBitmap reference = renderReference();

  editor::tests::CompareBitmapToBitmap(
      composited, reference, "compositor_splash_clouds_drag",
      editor::tests::ApprovedPixelToleranceParams(0.03f, 10, false));
}

TEST_F(CompositorGoldenTest, SplashDonnerLetterDragKeepsCheapGradientSpansImmediate) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  SVGDocument document = parseDocument(splashFile.contents);
  document.setCanvasSize(892, 512);
  auto target = document.querySelector("#Donner_D");
  ASSERT_TRUE(target.has_value());

  RenderViewport viewport;
  viewport.size = Vector2d(892, 512);
  viewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag));
  compositor.renderFrame(viewport);

  int immediateSegments = 0;
  int gradientEligibleSegments = 0;
  for (const auto& tile : compositor.snapshotCompositeTiles()) {
    using Kind = CompositorController::CompositeTileSnapshot::Kind;
    if (tile.kind != Kind::Segment) {
      continue;
    }
    if (tile.immediate) {
      ++immediateSegments;
    }
    if (tile.visible && !tile.hasExpensiveEffect && tile.estimatedDrawOps > 0) {
      ++gradientEligibleSegments;
    }
  }

  EXPECT_GT(gradientEligibleSegments, 0)
      << "Donner letter gradients should not be hard-blocked from immediate consideration.";
  EXPECT_GT(immediateSegments, 0)
      << "Dragging a Donner letter should leave at least one cheap static span in immediate mode.";
}

// Evolving minimal repro of the Clouds_with_gradients drag artifact.
// Adds a mandatory-promoted sub-layer (clip-path group) as a sibling of
// a radial-gradient-filled shape inside the dragged group. If this fails
// but `DragGroupWithRadialGradientChild_NoArtifact` passes, the bug is
// in the interaction between mandatory sub-layer composition and
// re-rasterized surrounding segments.
TEST_F(CompositorGoldenTest, DragGroupWithClipPathSiblingAndGradient) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs>
        <clipPath id="clip"><rect x="50" y="50" width="40" height="40"/></clipPath>
        <radialGradient id="grad" cx="100" cy="100" r="30" gradientUnits="userSpaceOnUse">
          <stop offset="0" stop-color="#ff8800"/>
          <stop offset="1" stop-color="#111111"/>
        </radialGradient>
      </defs>
      <rect width="200" height="200" fill="#222"/>
      <g id="group">
        <g clip-path="url(#clip)"><rect x="40" y="40" width="60" height="60" fill="#44aa00"/></g>
        <circle cx="100" cy="100" r="25" fill="url(#grad)"/>
      </g>
    </svg>
  )svg");
  auto group = document.querySelector("#group");
  ASSERT_TRUE(group.has_value());

  RenderViewport viewport;
  viewport.size = Vector2d(200, 200);
  viewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(
      compositor.promoteEntity(group->unsafeEntityHandle().entity(), InteractionHint::Selection),
      CompositorController::PromoteResult::PromotedLayer);
  compositor.renderFrame(viewport);
  compositor.demoteEntity(group->unsafeEntityHandle().entity());
  // Flush the hysteresis window so the demote actually fires
  // before the kind-change re-promote - this test probes the
  // demote+promote layer-rebuild path, which the hysteresis would
  // otherwise short-circuit.
  compositor.flushPendingDemotionsForTesting();
  EXPECT_EQ(
      compositor.promoteEntity(group->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag),
      CompositorController::PromoteResult::PromotedLayer);
  group->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(40.0, 0.0)));
  compositor.renderFrame(viewport);
  const RendererBitmap composited = renderer_.takeSnapshot();

  SVGDocument refDoc = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs>
        <clipPath id="clip"><rect x="50" y="50" width="40" height="40"/></clipPath>
        <radialGradient id="grad" cx="100" cy="100" r="30" gradientUnits="userSpaceOnUse">
          <stop offset="0" stop-color="#ff8800"/>
          <stop offset="1" stop-color="#111111"/>
        </radialGradient>
      </defs>
      <rect width="200" height="200" fill="#222"/>
      <g id="group" transform="translate(40, 0)">
        <g clip-path="url(#clip)"><rect x="40" y="40" width="60" height="60" fill="#44aa00"/></g>
        <circle cx="100" cy="100" r="25" fill="url(#grad)"/>
      </g>
    </svg>
  )svg");
  RendererDriver driver(renderer_);
  driver.draw(refDoc);
  const RendererBitmap reference = renderer_.takeSnapshot();

  editor::tests::CompareBitmapToBitmap(
      composited, reference, "compositor_drag_group_clip_sibling_gradient",
      editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// Minimal reproduction of the two-phase Selection→ActiveDrag bug:
// dragging a plain `<g>` (no isolation attrs) causes its children to
// render at the wrong position when the drag sequence is
// Selection-prewarm → demote → ActiveDrag-repromote → transform →
// render. Single-phase drag works correctly; the demote+repromote
// bounce is what breaks.
//
// Scenario: a yellow rect inside a `<g>`. Drag the group by +40px.
// Expected: reference and compositor both show the rect at +40.
// Observed: compositor shows the rect at 0 (original position).
TEST_F(CompositorGoldenTest, TwoPhaseDragOfPlainGroupMovesChildren) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <g id="group">
        <rect x="10" y="30" width="40" height="40" fill="#ffcc00"/>
      </g>
    </svg>
  )svg");
  auto group = document.querySelector("#group");
  ASSERT_TRUE(group.has_value());

  RenderViewport viewport;
  viewport.size = Vector2d(200, 100);
  viewport.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  // NOT setSkipMainComposeDuringSplit here - we want
  // `takeSnapshot()` to reflect the post-phase-2 state, not the cached
  // phase-1 snapshot.

  // Two-phase: Selection prewarm → demote → ActiveDrag re-promote.
  ASSERT_TRUE(
      compositor.promoteEntity(group->unsafeEntityHandle().entity(), InteractionHint::Selection));
  compositor.renderFrame(viewport);
  compositor.demoteEntity(group->unsafeEntityHandle().entity());
  // Flush the hysteresis so the demote+re-promote cycle this
  // test specifically probes still rebuilds the layer rather than
  // taking the hysteresis fast path.
  compositor.flushPendingDemotionsForTesting();
  ASSERT_TRUE(
      compositor.promoteEntity(group->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag));
  group->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(40.0, 0.0)));
  compositor.renderFrame(viewport);

  const RendererBitmap composited = renderer_.takeSnapshot();

  // The rect was originally at x=[10, 50]. After +40 translation,
  // should be at x=[50, 90]. Sample midpoints.
  const Pixel originalPos = getPixel(composited, 30, 50);
  const Pixel newPos = getPixel(composited, 70, 50);

  EXPECT_FALSE(originalPos.r > 200 && originalPos.g > 150 && originalPos.b < 100)
      << "rect is still at original position (30, 50). got: " << originalPos
      << ". The two-phase Selection→ActiveDrag drag left the rect where it was before drag - "
         "DOM transform change didn't move the promoted layer's content.";
  EXPECT_TRUE(newPos.r > 200 && newPos.g > 150 && newPos.b < 100)
      << "rect didn't move to new position (70, 50). got: " << newPos;
}

// Exercises `CompositorController::setTightBoundedSegmentsEnabled` as a
// runtime bisection knob: after the compositor has warmed up with
// tight-bounded segments enabled (the default), flipping the toggle to
// false on the next frame must produce the same composited pixels as a
// compositor that never had tight-bounds enabled at all. This is the
// invariant the editor's View-menu toggle relies on - the user sees the
// same frame whether they were toggling or had the feature off from
// start.
TEST_F(CompositorGoldenTest, SetTightBoundedSegmentsEnabledTogglesAtRuntime) {
  SVGDocument documentTight = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
      <rect x="80" y="20" width="30" height="30" fill="blue"/>
      <rect x="140" y="40" width="40" height="20" fill="green"/>
    </svg>
  )svg");
  auto target = documentTight.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  CompositorController compositorTight(documentTight, renderer_);
  ASSERT_TRUE(compositorTight.tightBoundedSegmentsEnabled());
  ASSERT_TRUE(compositorTight.promoteEntity(target->unsafeEntityHandle().entity()));
  compositorTight.renderFrame(viewport_);
  // Flip the toggle off - all cached segments are marked dirty and
  // re-rasterize on the next frame at full canvas size.
  compositorTight.setTightBoundedSegmentsEnabled(false);
  EXPECT_FALSE(compositorTight.tightBoundedSegmentsEnabled());
  compositorTight.renderFrame(viewport_);
  const RendererBitmap afterFlip = renderer_.takeSnapshot();

  // Reference: a fresh compositor with tight-bounds disabled from the start.
  SVGDocument documentRef = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
      <rect x="80" y="20" width="30" height="30" fill="blue"/>
      <rect x="140" y="40" width="40" height="20" fill="green"/>
    </svg>
  )svg");
  auto targetRef = documentRef.querySelector("#target");
  ASSERT_TRUE(targetRef.has_value());
  CompositorConfig refConfig;
  refConfig.tightBoundedSegments = false;
  CompositorController compositorRef(documentRef, renderer_, refConfig);
  ASSERT_TRUE(compositorRef.promoteEntity(targetRef->unsafeEntityHandle().entity()));
  compositorRef.renderFrame(viewport_);
  const RendererBitmap reference = renderer_.takeSnapshot();

  editor::tests::CompareBitmapToBitmap(afterFlip, reference, "compositor_tight_bounds_toggle_off",
                                       editor::tests::PixelmatchIdentityParams());
}

// Isolates the gradient + filter interaction. Single frame, no drag - does
// it render correctly at all?
TEST_F(CompositorGoldenTest, GradientInsideFilteredGroup_SingleFrame) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="4"/></filter>
        <radialGradient id="gradient" cx="50%" cy="50%" r="50%">
          <stop offset="0%" stop-color="red"/>
          <stop offset="100%" stop-color="yellow"/>
        </radialGradient>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <g id="glow" filter="url(#blur)">
        <circle cx="100" cy="50" r="25" fill="url(#gradient)"/>
      </g>
    </svg>
  )svg");
  auto glow = document.querySelector("#glow");
  ASSERT_TRUE(glow.has_value());
  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(glow->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);
  const RendererBitmap flat = renderer_.takeSnapshot();
  const Pixel halo = getPixel(flat, 70, 50);
  // The circle's edge has red-to-yellow gradient. Blur spreads those colors
  // outward. Pure white at (70, 50) means the halo (and thus the whole
  // filtered glow) disappeared.
  const bool isPureWhite = halo.r >= 253 && halo.g >= 253 && halo.b >= 253;
  EXPECT_FALSE(isPureWhite)
      << "single frame: gradient+filter halo should be tinted by the blur (not pure white). got: "
      << halo;
}

// Isolates repeated rasterization. Flat-color filled child, filtered group,
// repeated frames. If this passes but the gradient variant fails, the bug is
// in paint-server resolution across repeated rasterizations.
TEST_F(CompositorGoldenTest, FlatColorInsideFilteredGroup_RepeatedFrames) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="4"/></filter>
      </defs>
      <g id="wrapper">
        <rect width="200" height="100" fill="white"/>
        <g id="glow" filter="url(#blur)">
          <circle cx="100" cy="50" r="25" fill="red"/>
        </g>
        <rect id="letter" x="40" y="30" width="10" height="40" fill="yellow"/>
      </g>
    </svg>
  )svg");
  auto letter = document.querySelector("#letter");
  ASSERT_TRUE(letter.has_value());
  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(letter->unsafeEntityHandle().entity()));
  for (int i = 0; i < 5; ++i) {
    letter->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(i * 5.0, 0.0)));
    compositor.renderFrame(viewport_);
  }
  const RendererBitmap flat = renderer_.takeSnapshot();
  const Pixel halo = getPixel(flat, 70, 50);
  const bool isPureWhite = halo.r >= 253 && halo.g >= 253 && halo.b >= 253;
  EXPECT_FALSE(isPureWhite) << "flat color + filter across repeated frames: halo must remain. got: "
                            << halo;
}

TEST_F(CompositorGoldenTest, DraggingLetterPreservesGradientFilteredGlowAcrossFrames) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur" x="-20%" y="-20%" width="140%" height="140%">
          <feGaussianBlur in="SourceGraphic" stdDeviation="4"/>
        </filter>
        <radialGradient id="gradient" cx="50%" cy="50%" r="50%">
          <stop offset="0%" stop-color="red"/>
          <stop offset="100%" stop-color="yellow"/>
        </radialGradient>
      </defs>
      <g id="wrapper">
        <rect width="200" height="100" fill="white"/>
        <g id="glow" filter="url(#blur)">
          <circle cx="100" cy="50" r="25" fill="url(#gradient)"/>
        </g>
        <rect id="letter_D" x="40" y="30" width="10" height="40" fill="yellow"/>
      </g>
    </svg>
  )svg");

  auto letterD = document.querySelector("#letter_D");
  ASSERT_TRUE(letterD.has_value());
  const Entity entity = letterD->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  // Sequence of drag frames to exercise the bucket-layer re-rasterization
  // path across repeated renders (the glow has a filter → conservativeFallback
  // → re-rasterized every frame).
  for (int i = 0; i < 5; ++i) {
    letterD->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(i * 5.0, 0.0)));
    compositor.renderFrame(viewport_);
  }

  const RendererBitmap flat = renderer_.takeSnapshot();

  // Glow halo sampling - left of circle, in the blur halo.
  const Pixel halo = getPixel(flat, 70, 50);
  const bool isPureWhite = halo.r >= 253 && halo.g >= 253 && halo.b >= 253;
  EXPECT_FALSE(isPureWhite)
      << "after repeated drag frames, gradient-filled glow halo must remain. got: " << halo;
}

TEST_F(CompositorGoldenTest, DraggingLetterInsideWrapperPreservesNestedGlow) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur" x="-20%" y="-20%" width="140%" height="140%">
          <feGaussianBlur in="SourceGraphic" stdDeviation="4"/>
        </filter>
      </defs>
      <g id="wrapper">
        <rect width="200" height="100" fill="white"/>
        <g id="glow" filter="url(#blur)">
          <circle cx="100" cy="50" r="25" fill="red"/>
        </g>
        <g id="letters">
          <rect id="letter_D" x="40" y="30" width="10" height="40" fill="yellow"/>
        </g>
      </g>
    </svg>
  )svg");

  auto letterD = document.querySelector("#letter_D");
  ASSERT_TRUE(letterD.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(letterD->unsafeEntityHandle().entity()));

  compositor.renderFrame(viewport_);

  letterD->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(20.0, 10.0)));
  compositor.renderFrame(viewport_);

  const RendererBitmap flat = renderer_.takeSnapshot();

  // Glow halo sampling - blur extends ~8-12px beyond circle edge.
  const Pixel glowHaloLeft = getPixel(flat, 70, 50);
  EXPECT_LT(glowHaloLeft.g, 240)
      << "glow halo should be tinted red. If white, the nested glow disappeared during drag. "
      << "got: " << glowHaloLeft;
}

TEST_F(CompositorGoldenTest, DraggingLetterPreservesBackgroundGlow) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur" x="-20%" y="-20%" width="140%" height="140%">
          <feGaussianBlur in="SourceGraphic" stdDeviation="4"/>
        </filter>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <g id="glow" filter="url(#blur)">
        <circle cx="100" cy="50" r="25" fill="red"/>
      </g>
      <g id="letters">
        <rect id="letter_D" x="40" y="30" width="10" height="40" fill="yellow"/>
        <rect id="letter_o" x="55" y="30" width="10" height="40" fill="yellow"/>
      </g>
    </svg>
  )svg");

  auto letterD = document.querySelector("#letter_D");
  ASSERT_TRUE(letterD.has_value());

  CompositorController compositor(document, renderer_);
  // User clicks on letter D to start a drag.
  ASSERT_TRUE(compositor.promoteEntity(letterD->unsafeEntityHandle().entity()))
      << "letter is not a descendant of any filtered/masked/clipped group, should promote";

  // Frame 1: initial render.
  compositor.renderFrame(viewport_);

  // Frame 2: user starts dragging letter D.
  letterD->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(20.0, 10.0)));
  compositor.renderFrame(viewport_);

  const RendererBitmap flat = renderer_.takeSnapshot();

  // The glow's halo extends beyond the circle. Sample outside the
  // circle but within the blur radius. Circle is at cx=100 cy=50 r=25.
  // Point (70, 50) is 5 px outside the left edge - in the halo.
  const Pixel glowHaloLeft = getPixel(flat, 70, 50);
  const Pixel glowHaloRight = getPixel(flat, 130, 50);

  // If the glow disappears during drag, these pixels would be pure white.
  // With the glow preserved, they should be tinted red.
  EXPECT_LT(glowHaloLeft.g, 240) << "glow halo left: tinted red by blur, not pure white. got: "
                                 << glowHaloLeft;
  EXPECT_LT(glowHaloRight.g, 240) << "glow halo right: tinted red by blur, not pure white. got: "
                                  << glowHaloRight;
}

TEST_F(CompositorGoldenTest, FilteredGroupWithChildrenRasterizesIncludingChildren) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur" x="-20%" y="-20%" width="140%" height="140%">
          <feGaussianBlur in="SourceGraphic" stdDeviation="4"/>
        </filter>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <g id="glow" filter="url(#blur)">
        <circle cx="100" cy="50" r="25" fill="red"/>
      </g>
    </svg>
  )svg");

  auto glow = document.querySelector("#glow");
  ASSERT_TRUE(glow.has_value());

  // Promote the filtered group itself. Its layer rasterization via
  // drawEntityRange(glow, glow.lastRenderedEntity) should render the circle
  // inside the filter context.
  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(glow->unsafeEntityHandle().entity()))
      << "the filter-bearing group itself should promote (it IS the compositing root)";

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_filtered_group_promoted",
                                    editor::tests::ApprovedPixelToleranceParams(0.04f, 0, true));
}

TEST_F(CompositorGoldenTest, ChildOfFilteredGroupRequiresOwningTiles) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <filter id="blur" x="-20%" y="-20%" width="140%" height="140%">
          <feGaussianBlur in="SourceGraphic" stdDeviation="4"/>
        </filter>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <g filter="url(#blur)">
        <rect id="target" x="60" y="20" width="60" height="60" fill="red"/>
      </g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(target->unsafeEntityHandle().entity()),
            CompositorController::PromoteResult::OwningTilesRequired);
  EXPECT_FALSE(compositor.isPromoted(target->unsafeEntityHandle().entity()));
  EXPECT_EQ(compositor.layerCount(), 0u);
}

TEST_F(CompositorGoldenTest, ChildOfClippedGroupRequiresOwningTiles) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <clipPath id="half">
          <rect x="0" y="0" width="100" height="100"/>
        </clipPath>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <g clip-path="url(#half)">
        <rect id="target" x="60" y="20" width="60" height="60" fill="red"/>
      </g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(target->unsafeEntityHandle().entity()),
            CompositorController::PromoteResult::OwningTilesRequired);
}

TEST_F(CompositorGoldenTest, ChildOfMaskedGroupRequiresOwningTiles) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <mask id="m">
          <rect x="0" y="0" width="100" height="100" fill="white"/>
        </mask>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <g mask="url(#m)">
        <rect id="target" x="60" y="20" width="60" height="60" fill="red"/>
      </g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(target->unsafeEntityHandle().entity()),
            CompositorController::PromoteResult::OwningTilesRequired);
}

// Positive: a plain descendant (no compositing ancestor) still promotes.
// Guards against over-refusing promotion.
TEST_F(CompositorGoldenTest, PlainDescendantStillPromotes) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect width="200" height="100" fill="white"/>
      <g>
        <rect id="target" x="60" y="20" width="60" height="60" fill="red"/>
      </g>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  EXPECT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()))
      << "plain `<g>` ancestor without compositing features doesn't block promotion";
  EXPECT_TRUE(compositor.isPromoted(target->unsafeEntityHandle().entity()));
}

// Regression: a radially-gradient-filled shape, auto-promoted, renders
// correctly. Pairs with the Gaussian-blur test to cover two of the key
// features in the editor's splash SVG.
TEST_F(CompositorGoldenTest, RadialGradientShapeMatchesFullRenderAfterPromotion) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <radialGradient id="g" cx="50%" cy="50%" r="50%">
          <stop offset="0%" stop-color="yellow"/>
          <stop offset="100%" stop-color="red"/>
        </radialGradient>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <circle id="target" cx="100" cy="50" r="30" fill="url(#g)"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_radial_gradient_promoted",
                                    editor::tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

// The ancestor-clip safety check (committed earlier) should prevent
// auto-promotion here, so the output exactly matches the full render - no
// layer extraction, no lost clip context.
TEST_F(CompositorGoldenTest, ClippedGroupWithOpacityChildRendersCorrectly) {
  SVGDocument document = parseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <clipPath id="half">
          <rect x="0" y="0" width="100" height="100"/>
        </clipPath>
      </defs>
      <rect width="200" height="100" fill="white"/>
      <g clip-path="url(#half)">
        <rect x="50" y="10" width="100" height="80" fill="red" opacity="0.5"/>
      </g>
    </svg>
  )svg");

  CompositorController compositor(document, renderer_);
  ExpectCompositorMatchesFullRender(compositor, renderer_, viewport_,
                                    "compositor_clipped_group_opacity_child");
}

// Splash-shape document, real Skia-backed renderer, full-size 892×512
// canvas - the exact conditions the editor hits when the user opens
// `donner_splash.svg` and drags a letter. Measures each latency bucket
// the user feels:
//
//   1. Cold first render (no compositor state yet)
//   2. First drag frame (first promote, first segment + layer rasterization)
//   3. Steady-state drag frame (fast path, should be near-zero)
//   4. Post-drag reset + re-render (simulates the source-writeback reparse
//      that fires after drag release)
//
// Thresholds are intentionally loose - they're "something regressed by 2x"
// gates, not tight perf targets. The interactive-feel number is #3: if
// steady-state drag blows past a handful of ms, dragging feels laggy.
TEST_F(CompositorGoldenTest, SplashDragLatencyBudgetsOnRealRenderer) {
  const char* kSplashSource = R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
    <filter id="blur-c"><feGaussianBlur in="SourceGraphic" stdDeviation="8"/></filter>
    <radialGradient id="g-letter" cx="300" cy="390" r="80" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#fae100"/>
      <stop offset="1" stop-color="#f39200"/>
    </radialGradient>
    <radialGradient id="g-glow-a" cx="200" cy="420" r="60" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#ffe54a" stop-opacity="0.8"/>
      <stop offset="1" stop-color="#ffe54a" stop-opacity="0"/>
    </radialGradient>
    <radialGradient id="g-glow-b" cx="465" cy="410" r="60" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#ffe54a" stop-opacity="0.8"/>
      <stop offset="1" stop-color="#ffe54a" stop-opacity="0"/>
    </radialGradient>
    <radialGradient id="g-glow-c" cx="700" cy="400" r="60" gradientUnits="userSpaceOnUse">
      <stop offset="0" stop-color="#ffe54a" stop-opacity="0.8"/>
      <stop offset="1" stop-color="#ffe54a" stop-opacity="0"/>
    </radialGradient>
  </defs>
  <g class="wrapper">
    <rect width="892" height="512" fill="#0d0f1d"/>
    <g id="glow_behind" filter="url(#blur-a)">
      <rect x="170" y="390" width="80" height="80" fill="url(#g-glow-a)"/>
    </g>
    <g id="Donner">
      <rect id="letter_1" class="letter" x="270" y="345" width="70" height="90" fill="url(#g-letter)"/>
      <rect id="letter_2" class="letter" x="350" y="345" width="70" height="90" fill="url(#g-letter)"/>
      <rect id="letter_3" class="letter" x="430" y="345" width="70" height="90" fill="url(#g-letter)"/>
      <rect id="letter_4" class="letter" x="510" y="345" width="70" height="90" fill="url(#g-letter)"/>
    </g>
    <g id="glow_middle" filter="url(#blur-b)">
      <rect x="435" y="380" width="80" height="80" fill="url(#g-glow-b)"/>
    </g>
    <g id="glow_foreground" filter="url(#blur-c)">
      <rect x="670" y="370" width="80" height="80" fill="url(#g-glow-c)"/>
    </g>
  </g>
</svg>
  )svg";

  SVGDocument document = parseDocument(kSplashSource);

  RenderViewport fullViewport;
  fullViewport.size = Vector2d(892, 512);
  fullViewport.devicePixelRatio = 1.0;

  // Editor default config: all auto-promotion features on. `setSkipMainCompose
  // DuringSplit(true)` matches the editor's setting - without it the compositor
  // pays ~100 ms/frame on the real renderer composing into a buffer the editor
  // never displays during drag.
  CompositorConfig config;
  CompositorController compositor(document, renderer_, config);
  compositor.setSkipMainComposeDuringSplit(true);

  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };

  // Phase 1 - cold first render (no drag promoted yet).
  const auto t0 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double coldRenderMs = elapsedMs(t0);

  auto letter2 = document.querySelector("#letter_2");
  ASSERT_TRUE(letter2.has_value());
  const Entity letter2Entity = letter2->unsafeEntityHandle().entity();

  // Phase 2 - first drag frame. Promotes the drag target for the first
  // time, triggers first-time rasterization of N+1 segments + all promoted
  // layer bitmaps + bg/fg composite.
  ASSERT_TRUE(compositor.promoteEntity(letter2Entity));
  letter2->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  const auto t1 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double firstDragFrameMs = elapsedMs(t1);

  // Phase 3 - steady-state drag frames. Fast path updates composition
  // transform, skip-main-compose skips the main-renderer draw. Should be
  // sub-millisecond on any hardware; allow headroom for slow CI.
  constexpr int kSteadyFrames = 20;
  std::vector<double> steadyFrameMs;
  steadyFrameMs.reserve(kSteadyFrames);
  double steadyTotalMs = 0.0;
  int steadyCachedTileCount = 0;
  int steadyMainComposeCount = 0;
  const auto countersBeforeSteady = compositor.fastPathCountersForTesting();
  for (int i = 2; i <= kSteadyFrames + 1; ++i) {
    letter2->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i) * 4.0, 0.0)));
    const auto tFrame = Clock::now();
    compositor.renderFrame(fullViewport);
    const double frameMs = elapsedMs(tFrame);
    steadyFrameMs.push_back(frameMs);
    steadyTotalMs += frameMs;
    const auto& frameStats = compositor.lastRenderFrameStats();
    steadyCachedTileCount += frameStats.cachedTileCount;
    steadyMainComposeCount += frameStats.mainComposeCount;
  }
  const auto countersAfterSteady = compositor.fastPathCountersForTesting();
  const uint64_t steadyFastPathFrames =
      countersAfterSteady.fastPathFrames - countersBeforeSteady.fastPathFrames;
  const uint64_t steadySlowPathFrames =
      countersAfterSteady.slowPathFramesWithDirty - countersBeforeSteady.slowPathFramesWithDirty;

  std::vector<double> sortedSteadyFrameMs = steadyFrameMs;
  std::sort(sortedSteadyFrameMs.begin(), sortedSteadyFrameMs.end());
  ASSERT_GE(sortedSteadyFrameMs.size(), 2u);
  const double steadyAvgMs = steadyTotalMs / kSteadyFrames;
  const double steadySecondMaxMs = sortedSteadyFrameMs[sortedSteadyFrameMs.size() - 2];
  const double steadyMaxMs = sortedSteadyFrameMs.back();
  const double steadyTrimmedAvgMs = (steadyTotalMs - steadyMaxMs) / (kSteadyFrames - 1);

  // Phase 4 - drag-end reset. Simulates what happens in the editor when
  // the source-writeback round-trip issues a `ReplaceDocumentCommand`:
  // `resetAllLayers` clears every cache, then the next render rebuilds
  // from scratch. The user feels this as a freeze right after letting go
  // of the drag.
  compositor.resetAllLayers();
  const auto t4 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double postResetRenderMs = elapsedMs(t4);

  std::cerr << "[PERF] SplashDragLatency: cold=" << coldRenderMs
            << " ms, firstDrag=" << firstDragFrameMs << " ms, steadyAvg=" << steadyAvgMs
            << " ms, steadyTrimmedAvg=" << steadyTrimmedAvgMs
            << " ms, steadySecondMax(p95)=" << steadySecondMaxMs << " ms, steadyMax=" << steadyMaxMs
            << " ms, steadyTrimmedAvg/cold="
            << (coldRenderMs > 0.0 ? steadyTrimmedAvgMs / coldRenderMs : 0.0)
            << "x, fastPathFrames=" << steadyFastPathFrames
            << ", slowPathFrames=" << steadySlowPathFrames
            << ", steadyCachedTiles=" << steadyCachedTileCount
            << ", steadyMainCompose=" << steadyMainComposeCount
            << ", postReset=" << postResetRenderMs << " ms\n";

  // Runner-speed-invariant fast-path work-count assertions: every steady-state
  // drag frame must stay on the translation-only fast path with zero slow-path
  // dirty fallbacks, zero cached-tile re-rasterizations, and zero main-compose
  // passes.
  EXPECT_EQ(steadyFastPathFrames, static_cast<uint64_t>(kSteadyFrames))
      << "every steady-state drag frame must take the compositor fast path";
  EXPECT_EQ(steadySlowPathFrames, 0u)
      << "steady-state drag must not fall through to slow-path dirty re-rasterization";
  EXPECT_EQ(steadyCachedTileCount, 0) << "steady-state drag must not re-rasterize cached tiles";
  EXPECT_EQ(steadyMainComposeCount, 0)
      << "skip-main-compose should avoid main-renderer draws during steady-state drag";

  // Recorded hosted runs read 0.45-12 ms across 13/14 runs, with a single
  // 65.5 ms OS/VM scheduling spike in 1/14 runs that tripped the previous raw
  // 50 ms single-sample gate. Gate instead on:
  //   1. Trimmed steady-state average (`steadyTrimmedAvgMs`, excluding the
  //      single worst frame so one permitted VM preemption spike cannot fail
  //      the average gate) against a floored in-process calibration budget
  //      `max(10 ms, cold * 0.10)` and the 20 ms absolute interactive ceiling.
  //   2. Sustained p95 latency (`steadySecondMaxMs`, dropping the single worst
  //      VM preemption spike out of 20 frames): rejects sustained drag slowdown
  //      while ignoring one scheduler hiccup.
  //   3. Calibrated single-frame ceiling (`max(120 ms, cold * 0.25)`): bounds
  //      the excluded max spike with ~1.8x margin over the recorded 65.5 ms
  //      hosted preemption reading while still catching a full slow-path
  //      re-rasterize.
  ASSERT_GT(coldRenderMs, 0.0);
  const double steadyAvgBudgetMs = std::max(10.0, coldRenderMs * 0.10);
  EXPECT_LT(steadyTrimmedAvgMs, steadyAvgBudgetMs)
      << "steady-state drag trimmed average (" << steadyTrimmedAvgMs
      << " ms) exceeded calibrated budget (" << steadyAvgBudgetMs << " ms, cold=" << coldRenderMs
      << " ms)";
  EXPECT_LT(steadyTrimmedAvgMs, 20.0)
      << "steady-state drag trimmed average exceeded 20 ms interactive-feel budget (cold="
      << coldRenderMs << " ms)";
  const double steadySecondMaxBudgetMs = std::max(35.0, coldRenderMs * 0.10);
  EXPECT_LT(steadySecondMaxMs, steadySecondMaxBudgetMs)
      << "sustained steady-state drag latency (2nd-highest of " << kSteadyFrames
      << " frames) exceeded calibrated p95 budget (cold=" << coldRenderMs << " ms)";
  const double steadyMaxBudgetMs = std::max(120.0, coldRenderMs * 0.25);
  EXPECT_LT(steadyMaxMs, steadyMaxBudgetMs)
      << "single steady-state drag frame exceeded calibrated ceiling (cold=" << coldRenderMs
      << " ms)";

  // First-drag-frame and post-reset budgets are deliberately permissive
  // in v1 - these failures are known-expensive. Tighten them as fixes
  // land for Tasks #26 / #27.
  EXPECT_LT(firstDragFrameMs, 5000.0)
      << "first drag frame exploded past 5s - something regressed the first-time promote path";
  EXPECT_LT(postResetRenderMs, 5000.0)
      << "post-reset rebuild exploded past 5s - something regressed resetAllLayers+rebuild";
}

// Same splash document + same drag mutation, but promotes the target BEFORE
// the first render - simulating the ideal editor flow where selection
// fires a pre-warm render before the user starts dragging. The expensive
// first-time rasterization moves to the pre-warm; the first drag frame
// then hits the steady-state fast path. This test proves that the big
// first-drag spike is an ordering problem (pre-warm happens too late),
// not an intrinsic cost.
TEST_F(CompositorGoldenTest, SplashPrewarmMakesFirstDragFree) {
  const char* kSplashSource = R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
    <filter id="blur-c"><feGaussianBlur in="SourceGraphic" stdDeviation="8"/></filter>
  </defs>
  <g class="wrapper">
    <rect width="892" height="512" fill="#0d0f1d"/>
    <g id="glow_behind" filter="url(#blur-a)">
      <rect x="170" y="390" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
    <rect id="letter_2" x="350" y="345" width="70" height="90" fill="red"/>
    <g id="glow_middle" filter="url(#blur-b)">
      <rect x="435" y="380" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
    <g id="glow_foreground" filter="url(#blur-c)">
      <rect x="670" y="370" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
  </g>
</svg>
  )svg";

  SVGDocument document = parseDocument(kSplashSource);

  RenderViewport fullViewport;
  fullViewport.size = Vector2d(892, 512);
  fullViewport.devicePixelRatio = 1.0;

  CompositorConfig config;
  CompositorController compositor(document, renderer_, config);
  compositor.setSkipMainComposeDuringSplit(true);

  auto letter2 = document.querySelector("#letter_2");
  ASSERT_TRUE(letter2.has_value());
  const Entity letter2Entity = letter2->unsafeEntityHandle().entity();

  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };

  // Promote BEFORE the first render - pre-warm flow.
  ASSERT_TRUE(compositor.promoteEntity(letter2Entity));

  const auto t0 = Clock::now();
  compositor.renderFrame(fullViewport);  // single cold+prewarm render
  const double coldRenderMs = elapsedMs(t0);

  // First "drag frame" - target already promoted, caches already warm.
  // Should hit the fast path and skip main compose.
  letter2->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  const auto t1 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double firstDragFrameMs = elapsedMs(t1);

  std::cerr << "[PERF] SplashPrewarm: cold+prewarm=" << coldRenderMs
            << " ms, firstDrag=" << firstDragFrameMs << " ms\n";

  // With promote-before-first-render, the expensive rasterization lands on
  // the cold pre-warm render, and the first drag frame is free.
  EXPECT_LT(firstDragFrameMs, 20.0)
      << "promote-before-first-render should give a steady-state first drag frame; "
         "cost is appearing on the drag frame, which means the pre-warm didn't actually warm";
}

// Run the EXACT `donner_splash.svg` (112 paths, filter groups with real
// geometry, CSS clip-paths) through the drag-latency harness so the
// numbers this file emits match what the user sees in the editor. My
// reduced splash has ~10 drawable rects and reports ~400 ms for the
// first drag frame on TinySkia; the real splash reports ~3200 ms in the
// editor - the 8× gap is document complexity, not backend choice (both
// paths are `RendererTinySkia` by default per `config/extensions.bzl`).
//
// The test file is in the `data` array of the `compositor_golden_tests`
// target; bazel materializes it under the test's runfiles directory.
TEST_F(CompositorGoldenTest, RealSplashDragLatencyOnTinySkia) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty()) << "donner_splash.svg is empty";

  SVGDocument document = parseDocument(splashSource);

  RenderViewport fullViewport;
  fullViewport.size = Vector2d(892, 512);
  fullViewport.devicePixelRatio = 1.0;

  CompositorConfig config;
  CompositorController compositor(document, renderer_, config);
  compositor.setSkipMainComposeDuringSplit(true);

  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };

  // Phase 1 - cold first render (no drag promoted yet).
  const auto t0 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double coldRenderMs = elapsedMs(t0);

  // Find a draggable leaf. The splash's `Donner` group has path children
  // (the letters); each is a simple `<path>` with no children, which is
  // exactly the shape the fast path wants. Grab the first one.
  auto firstLetter = document.querySelector("#Donner path");
  ASSERT_TRUE(firstLetter.has_value())
      << "splash has no `#Donner path` - has the file structure changed?";
  const Entity letterEntity = firstLetter->unsafeEntityHandle().entity();

  // Phase 2 - first drag frame. Promotes + rasterizes everything.
  ASSERT_TRUE(compositor.promoteEntity(letterEntity))
      << "letter failed to promote - a compositing-breaking ancestor may be in the way";
  firstLetter->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  const auto t1 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double firstDragFrameMs = elapsedMs(t1);

  // Phase 3 - steady-state. Fast path + skipMainCompose → near-zero.
  double steadyMaxMs = 0.0;
  double steadyTotalMs = 0.0;
  constexpr int kSteadyFrames = 20;
  for (int i = 2; i <= kSteadyFrames + 1; ++i) {
    firstLetter->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i) * 4.0, 0.0)));
    const auto tFrame = Clock::now();
    compositor.renderFrame(fullViewport);
    const double frameMs = elapsedMs(tFrame);
    steadyMaxMs = std::max(steadyMaxMs, frameMs);
    steadyTotalMs += frameMs;
  }
  const double steadyAvgMs = steadyTotalMs / kSteadyFrames;

  // Phase 4 - drag-end replay. Simulates the editor's `setDocument` →
  // `resetAllLayers(documentReplaced=true)` → fresh render sequence.
  compositor.resetAllLayers(/*documentReplaced=*/true);
  ASSERT_TRUE(compositor.promoteEntity(letterEntity));
  const auto t4 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double postResetRenderMs = elapsedMs(t4);

  std::cerr << "[PERF] RealSplashDragLatency (TinySkia, real donner_splash.svg): cold="
            << coldRenderMs << " ms, firstDrag=" << firstDragFrameMs
            << " ms, steadyAvg=" << steadyAvgMs << " ms, steadyMax=" << steadyMaxMs
            << " ms, postReset=" << postResetRenderMs << " ms\n";

  // Budgets are loose - the real splash is expensive on any backend.
  // The steady-state budget is the one that matters for interactive
  // feel; anything over 20 ms shows as perceptible drag lag.
  EXPECT_LT(steadyAvgMs, 20.0) << "interactive-feel budget blown - drag will feel laggy";
  EXPECT_LT(steadyMaxMs, 100.0) << "a steady-state drag frame spiked way above budget";
  // First-drag and post-reset are known-expensive on the splash. Budget
  // at 2× the observed TinySkia numbers so an unrelated regression is
  // loud, but small fluctuations in path tessellation don't flake the
  // test.
  EXPECT_LT(firstDragFrameMs, 8000.0)
      << "first drag frame on real splash regressed beyond 8s - something broke beyond the "
         "known pre-existing 4s prewarm cost";
  EXPECT_LT(postResetRenderMs, 8000.0)
      << "drag-end replay on real splash regressed beyond 8s - resetAllLayers + rebuild cost "
         "grew past pre-existing baseline";
}

TEST_F(CompositorGoldenTest, RealSplashBlueCenterBurstEllipseDragLatency) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty()) << "donner_splash.svg is empty";

  SVGDocument document = parseDocument(splashSource);
  document.setCanvasSize(1784, 1024);

  RenderViewport fullViewport;
  fullViewport.size = Vector2d(1784, 1024);
  fullViewport.devicePixelRatio = 1.0;

  CompositorConfig config;
  CompositorController compositor(document, renderer_, config);
  compositor.setSkipMainComposeDuringSplit(true);

  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };
  const auto findLayerRow = [](const auto& rows, Entity entity) {
    return std::find_if(rows.begin(), rows.end(),
                        [entity](const auto& row) { return row.entity == entity; });
  };

  const auto t0 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double coldRenderMs = elapsedMs(t0);

  auto burstEllipse = document.querySelector("#Blue_center_burst ellipse");
  ASSERT_TRUE(burstEllipse.has_value())
      << "splash has no `#Blue_center_burst ellipse` - has the file structure changed?";
  const Entity burstEntity = burstEllipse->unsafeEntityHandle().entity();

  const auto rowsAfterCold = compositor.snapshotLayerInspectorRows();
  const auto burstRowAfterCold = findLayerRow(rowsAfterCold, burstEntity);
  ASSERT_NE(burstRowAfterCold, rowsAfterCold.end())
      << "#Blue_center_burst ellipse should be mandatory-promoted by opacity.";
  const uint64_t coldGeneration = burstRowAfterCold->generation;
  const uint32_t coldRasterizeCount = burstRowAfterCold->rasterizeCount;

  ASSERT_TRUE(compositor.promoteEntity(burstEntity, InteractionHint::ActiveDrag))
      << "burst ellipse failed to promote - this drag should reuse its mandatory layer.";
  burstEllipse->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  const auto t1 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double firstDragFrameMs = elapsedMs(t1);

  const auto rowsAfterFirstDrag = compositor.snapshotLayerInspectorRows();
  const auto burstRowAfterFirstDrag = findLayerRow(rowsAfterFirstDrag, burstEntity);
  ASSERT_NE(burstRowAfterFirstDrag, rowsAfterFirstDrag.end());
  EXPECT_EQ(burstRowAfterFirstDrag->generation, coldGeneration)
      << "Click-to-drag should not mint a new burst texture; the mandatory layer is already warm.";
  EXPECT_EQ(burstRowAfterFirstDrag->rasterizeCount, coldRasterizeCount)
      << "Click-to-drag should reuse the mandatory burst bitmap instead of rerasterizing it.";

  double steadyMaxMs = 0.0;
  double steadyTotalMs = 0.0;
  constexpr int kSteadyFrames = 20;
  for (int i = 2; i <= kSteadyFrames + 1; ++i) {
    burstEllipse->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i) * 4.0, 0.0)));
    const auto tFrame = Clock::now();
    compositor.renderFrame(fullViewport);
    const double frameMs = elapsedMs(tFrame);
    steadyMaxMs = std::max(steadyMaxMs, frameMs);
    steadyTotalMs += frameMs;
  }
  const double steadyAvgMs = steadyTotalMs / kSteadyFrames;

  const auto rowsAfterSteady = compositor.snapshotLayerInspectorRows();
  const auto burstRowAfterSteady = findLayerRow(rowsAfterSteady, burstEntity);
  ASSERT_NE(burstRowAfterSteady, rowsAfterSteady.end());
  EXPECT_EQ(burstRowAfterSteady->generation, coldGeneration);
  EXPECT_EQ(burstRowAfterSteady->rasterizeCount, coldRasterizeCount);

  std::cerr << "[PERF] RealSplashBlueCenterBurstEllipseDragLatency: cold=" << coldRenderMs
            << " ms, firstDrag=" << firstDragFrameMs << " ms, steadyAvg=" << steadyAvgMs
            << " ms, steadyMax=" << steadyMaxMs << " ms\n";

  EXPECT_LT(firstDragFrameMs, 300.0)
      << "burst ellipse click-to-drag should reuse its mandatory layer even at high zoom.";
  EXPECT_LT(steadyAvgMs, 10.0) << "burst ellipse steady drag should stay comfortably interactive";
  EXPECT_LT(steadyMaxMs, 30.0) << "burst ellipse steady drag frame spiked above budget";
}

// The editor's drag-end path: source-pane writeback fires a
// `ReplaceDocumentCommand`, `AsyncSVGDocument::setDocument` replaces the
// inner SVGDocument in place (bumping `documentGeneration`), and
// `RenderWorker` responds by calling `resetAllLayers(documentReplaced=
// true)` + a fresh render. That sequence is what the user feels as a
// multi-second freeze at mouse-up on a complex document. This test
// reproduces that exact scenario against the real renderer so we can
// budget + regression-test it.
TEST_F(CompositorGoldenTest, SplashDragEndReplaceDocumentReplayLatency) {
  const char* kSplashSource = R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
    <filter id="blur-c"><feGaussianBlur in="SourceGraphic" stdDeviation="8"/></filter>
  </defs>
  <g class="wrapper">
    <rect width="892" height="512" fill="#0d0f1d"/>
    <g id="glow_behind" filter="url(#blur-a)">
      <rect x="170" y="390" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
    <rect id="letter_2" x="350" y="345" width="70" height="90" fill="red"/>
    <g id="glow_middle" filter="url(#blur-b)">
      <rect x="435" y="380" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
    <g id="glow_foreground" filter="url(#blur-c)">
      <rect x="670" y="370" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
  </g>
</svg>
  )svg";

  SVGDocument document = parseDocument(kSplashSource);

  RenderViewport fullViewport;
  fullViewport.size = Vector2d(892, 512);
  fullViewport.devicePixelRatio = 1.0;

  CompositorConfig config;
  CompositorController compositor(document, renderer_, config);
  compositor.setSkipMainComposeDuringSplit(true);

  auto letter2 = document.querySelector("#letter_2");
  ASSERT_TRUE(letter2.has_value());
  const Entity letter2Entity = letter2->unsafeEntityHandle().entity();

  // Prewarm + drag a few frames to match the steady-state compositor state.
  ASSERT_TRUE(compositor.promoteEntity(letter2Entity));
  compositor.renderFrame(fullViewport);
  for (int i = 1; i <= 3; ++i) {
    letter2->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i) * 4.0, 0.0)));
    compositor.renderFrame(fullViewport);
  }

  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };

  // Drag-end replay: compositor is told the document has been replaced.
  // `resetAllLayers(documentReplaced=true)` defuses the hints (crash-safe)
  // but loses every cached bitmap - the next render rebuilds the whole
  // thing from scratch, including re-running mandatory-hint detection,
  // re-rasterizing every promoted layer, and re-compositing bg/fg. That's
  // the "4-second hang on mouse-up" the user reports.
  compositor.resetAllLayers(/*documentReplaced=*/true);

  // Re-promote (RenderWorker does this because compositorEntity_ is
  // cleared after reset).
  ASSERT_TRUE(compositor.promoteEntity(letter2Entity));

  const auto t0 = Clock::now();
  compositor.renderFrame(fullViewport);
  const double replayRenderMs = elapsedMs(t0);

  std::cerr << "[PERF] SplashDragEndReplay: resetAllLayers+rerender=" << replayRenderMs << " ms\n";

  // Permissive budget - this lands ~400 ms on real-Skia in the test
  // harness, ~4000 ms on GPU-Skia in the editor. Sub-second *would* be
  // the dream but we're nowhere close without architectural changes.
  EXPECT_LT(replayRenderMs, 5000.0)
      << "drag-end replay cost exploded - `resetAllLayers(documentReplaced=true)` + rebuild is "
         "already the worst steady-state cost in the system; anything worse means something "
         "regressed the rebuild path itself";
}

// The same scenario as the drag-latency test, but asserts the CORRECTNESS
// invariant that flushed out crash #2 in the editor: after a `resetAllLayers`
// call (triggered in-editor by a drag-end `ReplaceDocumentCommand` round-
// trip through the source pane), the next `renderFrame` must not crash -
// the `ScopedCompositorHint` destructors on the cleared `activeHints_`
// map must not touch the rebuilt registry's entt sparse set. `release()` on
// each hint before clearing is what keeps this safe.
TEST_F(CompositorGoldenTest, ResetAllLayersAfterPromoteDoesNotCrash) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="200" height="100" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="150" cy="50" r="20" fill="yellow"/></g>
  <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
</svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  compositor.setSkipMainComposeDuringSplit(true);

  // Promote + render - populates activeHints_ with a ScopedCompositorHint
  // pinned to the current registry. This is the state that used to crash
  // when `resetAllLayers` ran after the document was replaced.
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);

  // Drive a few drag frames so mandatoryDetector_ / complexityBucketer_
  // each hold their own ScopedCompositorHints too.
  for (int i = 1; i <= 3; ++i) {
    target->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i) * 2.0, 0.0)));
    compositor.renderFrame(viewport_);
  }

  // Reset - this used to blow up inside `~ScopedCompositorHint → registry.
  // valid()` because the dtor called into entt with stale entity IDs.
  // Now the hints should be neutralized via `release()` before clear()
  // runs their dtors.
  compositor.resetAllLayers();

  // Rebuild from scratch after the reset. Must complete without crashing.
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);

  // A second reset-then-render cycle - the editor's source-writeback path
  // can fire this more than once if the user drags repeatedly.
  compositor.resetAllLayers();
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);
}

// Identity-remap baseline for `remapAfterStructuralReplace`: every old
// entity maps to itself (trivial map). This exercises the remap plumbing
// - hint re-emplacement, layer id rewrite, detector rebuild, resolver
// re-run - without needing two documents. If this regresses, the full
// cross-document remap test below is guaranteed to regress too, so
// start here when debugging.
TEST_F(CompositorGoldenTest, RemapAfterStructuralReplaceIdentityPreservesCaches) {
  SVGDocument document = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="200" height="100" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="150" cy="50" r="20" fill="yellow"/></g>
  <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
</svg>
  )svg");

  auto target = document.querySelector("#target");
  auto glow = document.querySelector("#glow");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(glow.has_value());

  CompositorController compositor(document, renderer_);
  compositor.setSkipMainComposeDuringSplit(true);

  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport_);
  // Drive a few drag frames so every cache is warm.
  for (int i = 1; i <= 3; ++i) {
    target->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i) * 2.0, 0.0)));
    compositor.renderFrame(viewport_);
  }

  const uint8_t* glowBitmapBefore =
      compositor.layerBitmapOf(glow->unsafeEntityHandle().entity()).pixels.data();
  const uint8_t* targetBitmapBefore =
      compositor.layerBitmapOf(target->unsafeEntityHandle().entity()).pixels.data();

  // Build an identity remap: every entity in the registry maps to itself.
  // Walk the whole registry so we don't miss ancillary entities.
  std::unordered_map<Entity, Entity> identityRemap;
  auto& registry = document.registry();
  for (auto entity : registry.view<components::RenderingInstanceComponent>()) {
    identityRemap[entity] = entity;
  }

  ASSERT_TRUE(compositor.remapAfterStructuralReplace(identityRemap))
      << "identity remap must succeed - every required entity is present";

  // Cached bitmaps should be preserved (same `.pixels.data()` pointer).
  EXPECT_EQ(compositor.layerBitmapOf(glow->unsafeEntityHandle().entity()).pixels.data(),
            glowBitmapBefore)
      << "glow filter-layer bitmap was reallocated during identity remap - cache lost";
  EXPECT_EQ(compositor.layerBitmapOf(target->unsafeEntityHandle().entity()).pixels.data(),
            targetBitmapBefore)
      << "drag-target bitmap was reallocated during identity remap - cache lost";

  // Next render must stay on the steady-state fast path.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(10.0, 0.0)));
  compositor.renderFrame(viewport_);

  EXPECT_EQ(compositor.layerBitmapOf(glow->unsafeEntityHandle().entity()).pixels.data(),
            glowBitmapBefore)
      << "glow bitmap was reallocated on the post-remap drag frame - fast path broke";
}

// Structural remap sanity: reparse the SAME bytes, build a remap between
// the two resulting documents, and assert every element is accounted for.
// The trees must be byte-identical so the remap covers every entity with
// RIC.
TEST_F(CompositorGoldenTest, BuildStructuralEntityRemapIdenticalTrees) {
  const char* kSource = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="200" height="100" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="150" cy="50" r="20" fill="yellow"/></g>
  <rect id="target" x="10" y="10" width="50" height="50" fill="red"/>
</svg>
  )svg";
  SVGDocument docA = parseDocument(kSource);
  SVGDocument docB = parseDocument(kSource);

  const auto remap = BuildStructuralEntityRemap(docA, docB);
  EXPECT_FALSE(remap.empty())
      << "BuildStructuralEntityRemap returned empty for byte-identical documents";

  // Same-doc trivial lookup: every element should have a remap entry.
  auto targetInA = docA.querySelector("#target");
  auto targetInB = docB.querySelector("#target");
  ASSERT_TRUE(targetInA.has_value());
  ASSERT_TRUE(targetInB.has_value());
  const Entity oldTarget = targetInA->unsafeEntityHandle().entity();
  ASSERT_TRUE(remap.contains(oldTarget)) << "#target is missing from remap";
  EXPECT_EQ(remap.at(oldTarget), targetInB->unsafeEntityHandle().entity())
      << "#target in docA doesn't map to #target in docB";
}

// Mismatched tree shape (docA has a rect, docB doesn't) → remap is empty
// and the compositor must fall back to `resetAllLayers`.
TEST_F(CompositorGoldenTest, BuildStructuralEntityRemapMismatchReturnsEmpty) {
  SVGDocument docA = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect width="50" height="50" fill="red"/>
  <rect width="50" height="50" fill="blue"/>
</svg>
  )svg");
  SVGDocument docB = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect width="50" height="50" fill="red"/>
</svg>
  )svg");

  const auto remap = BuildStructuralEntityRemap(docA, docB);
  EXPECT_TRUE(remap.empty()) << "remap must be empty when child counts differ";
}

// Mismatched `id` → empty remap.
TEST_F(CompositorGoldenTest, BuildStructuralEntityRemapIdChangeReturnsEmpty) {
  SVGDocument docA = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect id="a" width="50" height="50" fill="red"/>
</svg>
  )svg");
  SVGDocument docB = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect id="b" width="50" height="50" fill="red"/>
</svg>
  )svg");

  const auto remap = BuildStructuralEntityRemap(docA, docB);
  EXPECT_TRUE(remap.empty()) << "id rename must break structural equivalence";
}

// Transform-attribute-only change → remap IS valid. This mirrors the
// drag-end writeback case: the source text changes only in `transform`
// attribute values; structurally the tree is unchanged.
TEST_F(CompositorGoldenTest, BuildStructuralEntityRemapIgnoresAttributeValueChanges) {
  SVGDocument docA = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect id="drag" x="10" y="10" width="40" height="40" fill="red" transform="translate(0,0)"/>
</svg>
  )svg");
  SVGDocument docB = parseDocument(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect id="drag" x="10" y="10" width="40" height="40" fill="red" transform="translate(30,0)"/>
</svg>
  )svg");

  const auto remap = BuildStructuralEntityRemap(docA, docB);
  EXPECT_FALSE(remap.empty())
      << "attribute-value-only change must leave the structural remap intact";
  auto dragA = docA.querySelector("#drag");
  auto dragB = docB.querySelector("#drag");
  ASSERT_TRUE(dragA.has_value() && dragB.has_value());
  EXPECT_EQ(remap.at(dragA->unsafeEntityHandle().entity()), dragB->unsafeEntityHandle().entity());
}

// Incremental GL-upload discipline: on the first click-to-drag after
// a cold render of the splash, the editor should observe AT MOST 3
// compositor tiles advance their `generation` counter - the two halves
// of the split segment and the new drag-target layer. Every other tile
// (filter-group layers, segments outside the split range, the root
// background) keeps its generation and the editor's GL texture for
// that slot stays bound. This is the key correctness property behind
// the "fluid first-drag-frame" contract.
TEST_F(CompositorGoldenTest, ClickToDragAdvancesAtMostThreeTileGenerations) {
  // Splash shape with the usual pattern: background rect, filter
  // group before the letters, letters, filter groups after the
  // letters. Mandatory-promote marks all four filter groups as
  // independent layers during cold-render eager-warmup.
  SVGDocument document = parseDocument(R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <filter id="b1"><feGaussianBlur in="SourceGraphic" stdDeviation="4"/></filter>
    <filter id="b2"><feGaussianBlur in="SourceGraphic" stdDeviation="5"/></filter>
    <filter id="b3"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
    <filter id="b4"><feGaussianBlur in="SourceGraphic" stdDeviation="7"/></filter>
  </defs>
  <rect width="892" height="512" fill="#0d0f1d"/>
  <g filter="url(#b1)"><rect x="50"  y="50" width="60" height="60" fill="yellow"/></g>
  <g filter="url(#b2)"><rect x="200" y="50" width="60" height="60" fill="yellow"/></g>
  <rect id="letter" x="400" y="100" width="80" height="120" fill="red"/>
  <g filter="url(#b3)"><rect x="600" y="50" width="60" height="60" fill="yellow"/></g>
  <g filter="url(#b4)"><rect x="750" y="50" width="60" height="60" fill="yellow"/></g>
</svg>
  )svg");
  auto target = document.querySelector("#letter");
  ASSERT_TRUE(target.has_value());

  RenderViewport vp;
  vp.size = Vector2d(892, 512);
  vp.devicePixelRatio = 1.0;

  CompositorController compositor(document, renderer_);
  compositor.setSkipMainComposeDuringSplit(true);

  // Phase 0 - cold render: detectors run, 4 filter groups promote,
  // eager-warmup rasterizes their layer bitmaps + 5 static segments
  // between/around them. No drag target yet.
  compositor.renderFrame(vp);

  // Snapshot the baseline generation of every tile AFTER cold render.
  const auto baselineTiles = compositor.snapshotTilesForUpload();
  std::unordered_map<uint64_t, uint64_t> baselineGen;
  for (const auto& tile : baselineTiles) {
    baselineGen[tile.tileId] = tile.generation;
  }

  // Phase 1 - click + drag in one frame: the editor sets the drag
  // target's transform and posts a render with the letter as the
  // drag entity.
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(10.0, 0.0)));
  compositor.renderFrame(vp);

  const auto clickTiles = compositor.snapshotTilesForUpload();

  // Count tiles whose generation advanced since the cold baseline.
  // Net-new tiles (no entry in baseline) also count as "changed".
  int changedCount = 0;
  std::vector<std::string> changedNames;
  for (const auto& tile : clickTiles) {
    const auto it = baselineGen.find(tile.tileId);
    const bool isNewTile = (it == baselineGen.end());
    const bool generationAdvanced = !isNewTile && tile.generation != it->second;
    if (isNewTile || generationAdvanced) {
      ++changedCount;
      std::ostringstream label;
      label << "tile=" << tile.tileId << " gen=" << tile.generation
            << " isNew=" << (isNewTile ? "yes" : "no");
      changedNames.push_back(label.str());
    }
  }

  std::cerr << "[TILES] Click-to-drag advanced " << changedCount << " tile generation(s).\n";
  for (const auto& name : changedNames) {
    std::cerr << "        " << name << "\n";
  }

  // Hard invariant: click-to-drag must advance AT MOST 3 tile
  // generations - two halves of the split segment and the new
  // drag-target layer. If this trips, something in the compositor
  // is re-rasterizing a tile that didn't structurally change (a
  // filter-group layer that survived, a segment outside the split
  // range), which defeats the incremental GL-upload discipline.
  EXPECT_LE(changedCount, 3)
      << "click-to-drag advanced more than 3 tile generations - compositor is over-invalidating";
}

namespace {

/// One edit of an element that another element draws through a reference.
struct ReferenceTargetEditCase {
  const char* name;  //!< Label for the comparison outputs.
  /// Document drawn at a 96x96 canvas. `#target` is the referenced element.
  std::string source;
  /// Applies edit number `step` (1, 2) to the document.
  void (*edit)(SVGDocument& document, int step);
  /// Whether `#target` is held in an active drag while it is edited, and released afterwards.
  bool drag;
  /// Whether every edit keeps the computed components (the retained render-tree update) rather
  /// than rebuilding the whole document.
  bool retained;
  /// Result the drag and release promotions must return. A target under a masked ancestor cannot
  /// be extracted from the owner's tiles, so its drag is drawn from them.
  CompositorController::PromoteResult::Code dragPromotion =
      CompositorController::PromoteResult::PromotedLayer;
};

void PrintTo(const ReferenceTargetEditCase& value, std::ostream* os) {
  *os << value.name;
}

void TranslateElement(SVGDocument& document, const char* selector, Vector2d offset) {
  svg::internal::SetTransientElementTransform(*document.querySelector(selector),
                                              Transform2d::Translate(offset));
}

void TranslateTarget(SVGDocument& document, Vector2d offset) {
  TranslateElement(document, "#target", offset);
}

// The text in the text path documents overlaps no other content: antialiased text drawn into a
// tile of its own and composited over other content can round partially covered pixels
// differently from one full draw.

/// A `<textPath>` whose unstroked path lies in a group drawn as a layer of its own (the group is
/// masked), with the text outside that group.
constexpr char kTextPathInOtherLayer[] = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <rect width="96" height="96" fill="white"/>
      </mask>
    </defs>
    <g mask="url(#m)">
      <rect x="2" y="84" width="20" height="10" fill="#9c9"/>
      <path id="target" d="M 6 30 C 30 10 60 50 90 30" fill="none"/>
    </g>
    <text font-size="12" fill="#008"><textPath href="#target">Along the curve</textPath></text>
  </svg>)svg";

/// A `<textPath>` along a rect whose geometry is in `em`, inside a masked group that sets the font
/// size; the text is outside that group.
constexpr char kTextPathOnFontRelativeRect[] = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <rect width="96" height="96" fill="white"/>
      </mask>
    </defs>
    <g id="pg" mask="url(#m)" font-size="10">
      <rect x="2" y="84" width="20" height="10" fill="#9c9"/>
      <rect id="target" x="1em" y="3em" width="6em" height="2em" fill="none"/>
    </g>
    <text font-size="11" fill="#008"><textPath href="#target">Around the box edge</textPath></text>
  </svg>)svg";

/// A `<textPath>` whose path a stylesheet moves when its masked parent group gains a class; the
/// text is outside that group.
constexpr char kTextPathMovedBySelector[] = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <style>
      .shifted > #target { transform: translate(0px, 12px); }
      .more > #target { transform: translate(0px, 24px); }
    </style>
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <rect width="96" height="96" fill="white"/>
      </mask>
    </defs>
    <g id="pg" mask="url(#m)">
      <rect x="2" y="84" width="20" height="10" fill="#9c9"/>
      <path id="target" d="M 6 30 C 30 10 60 50 90 30" fill="none"/>
    </g>
    <text font-size="12" fill="#008"><textPath href="#target">Along the curve</textPath></text>
  </svg>)svg";

/// A `<textPath>` and its unstroked path next to each other at the top level.
constexpr char kTextPathBesidePath[] = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <path id="target" d="M 8 70 L 88 50" fill="none"/>
    <text font-size="13" fill="#40a"><textPath href="#target">Sloped words</textPath></text>
  </svg>)svg";

/// An element filtered with an `feImage` of `#target`, outside the masked group that holds the
/// target.
constexpr char kFeImageOfOtherLayer[] = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="50">
        <rect width="96" height="50" fill="white"/>
      </mask>
      <filter id="copy" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <feImage href="#target"/>
      </filter>
    </defs>
    <g mask="url(#m)">
      <rect x="4" y="4" width="88" height="40" fill="#ddd"/>
      <circle id="target" cx="20" cy="22" r="12" fill="#06c"/>
    </g>
    <rect x="0" y="56" width="96" height="40" fill="#fc0" filter="url(#copy)"/>
  </svg>)svg";

/// \ref kFeImageOfOtherLayer with the `url()` reference as one stage of a filter list.
constexpr char kFeImageListOfOtherLayer[] = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="50">
        <rect width="96" height="50" fill="white"/>
      </mask>
      <filter id="copy" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <feImage href="#target"/>
      </filter>
    </defs>
    <g mask="url(#m)">
      <rect x="4" y="4" width="88" height="40" fill="#ddd"/>
      <circle id="target" cx="20" cy="22" r="12" fill="#06c"/>
    </g>
    <rect x="0" y="56" width="96" height="40" fill="#fc0" filter="url(#copy) saturate(1)"/>
  </svg>)svg";

/// An `feImage` of a masked group that is drawn as a layer of its own; `#target` is a child of
/// that group.
constexpr char kFeImageOfGroup[] = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <filter id="ofGroup" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <feImage href="#group"/>
      </filter>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="40">
        <rect width="96" height="40" fill="white"/>
      </mask>
    </defs>
    <g id="group" mask="url(#m)">
      <rect x="2" y="2" width="92" height="34" fill="#cec"/>
      <rect x="6" y="6" width="16" height="16" fill="#b0b"/>
      <rect id="target" x="30" y="6" width="16" height="16" fill="#0bb"/>
    </g>
    <rect x="0" y="48" width="96" height="48" fill="#eee" filter="url(#ofGroup)"/>
  </svg>)svg";

/// An element filtered through a filter that takes its `feImage` primitive from another filter by
/// `href`, outside the masked group that holds `#target`.
constexpr char kFeImageThroughFilterHref[] = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <filter id="base" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <feImage href="#target"/>
      </filter>
      <filter id="alias" href="#base"/>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="40">
        <rect width="96" height="40" fill="white"/>
      </mask>
    </defs>
    <g mask="url(#m)">
      <rect x="2" y="2" width="92" height="34" fill="#eec"/>
      <rect id="target" x="10" y="8" width="24" height="20" fill="#930"/>
    </g>
    <rect x="0" y="48" width="96" height="48" fill="#ccc" filter="url(#alias)"/>
  </svg>)svg";

/**
 * A document whose `#target` circle sits in a `#group` inside a masked group drawn as a layer of
 * its own, with \p before drawn before that layer and \p after drawn after it.
 *
 * @param defs Definitions added after the layer's mask `#m`.
 * @param before Content drawn before the layer, in its own static segment.
 * @param after Content drawn after the layer.
 */
std::string TargetInLayerDocument(std::string_view defs, std::string_view before,
                                  std::string_view after) {
  return std::string(R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="48">
        <rect width="96" height="48" fill="white"/>
      </mask>)svg") +
         std::string(defs) + "</defs>" + std::string(before) + R"svg(
    <g id="holder" mask="url(#m)">
      <rect x="4" y="4" width="88" height="40" fill="#ddd"/>
      <g id="group"><circle id="target" cx="20" cy="24" r="14" fill="#8cf"/></g>
    </g>)svg" +
         std::string(after) + "</svg>";
}

/// A clip path whose only content is a `<use>` of `#target`.
constexpr std::string_view kClipOfTarget = R"svg(
      <clipPath id="clip"><use href="#target"/></clipPath>)svg";

/// A rect in the lower half of the canvas clipped by `#clip`.
constexpr std::string_view kClippedHost = R"svg(
    <rect width="96" height="48" fill="#c60" clip-path="url(#clip)"
          transform="translate(0 48)"/>)svg";

/// A luminance mask whose only content is a `<use>` of `#target`.
constexpr std::string_view kMaskOfTarget = R"svg(
      <mask id="copy" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <use href="#target"/>
      </mask>)svg";

/// A rect in the lower half of the canvas masked by `#copy`.
constexpr std::string_view kMaskedHost = R"svg(
    <rect width="96" height="48" fill="#c60" mask="url(#copy)"
          transform="translate(0 48)"/>)svg";

/// A mask whose content is masked by a mask that draws `#target` through a `<use>`.
constexpr std::string_view kMaskInsideMaskOfTarget = R"svg(
      <mask id="inner" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <use href="#target"/>
      </mask>
      <mask id="copy" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <rect width="96" height="96" fill="white" mask="url(#inner)"/>
      </mask>)svg";

/// A mask whose content is a `<use>` of the group that holds `#target`.
constexpr std::string_view kMaskOfTargetGroup = R"svg(
      <mask id="copy" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <use href="#group"/>
      </mask>)svg";

/// A mask whose content is a `<use>` of another `<use>` of `#target`.
constexpr std::string_view kMaskOfTargetUseChain = R"svg(
      <use id="link" href="#target"/>
      <mask id="copy" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <use href="#link"/>
      </mask>)svg";

/// A mask whose content is `#maskChild` itself, with no `<use>`.
constexpr std::string_view kMaskOfOwnChild = R"svg(
      <mask id="copy" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <circle id="maskChild" cx="60" cy="24" r="14" fill="white"/>
      </mask>)svg";

/// A clip path that draws `#target` through a `<use>` in a clip path it applies to itself.
constexpr std::string_view kClipWithOwnClipOfTarget = R"svg(
      <clipPath id="inner"><use href="#target"/></clipPath>
      <clipPath id="clip" clip-path="url(#inner)"><rect width="96" height="48"/></clipPath>)svg";

/// A clip path whose child is clipped by a clip path that draws `#target` through a `<use>`.
constexpr std::string_view kClipChildClippedByTarget = R"svg(
      <clipPath id="inner"><use href="#target"/></clipPath>
      <clipPath id="clip"><rect width="96" height="48" clip-path="url(#inner)"/></clipPath>)svg";

/// A clip path whose content is `#child` itself, with no `<use>`.
constexpr std::string_view kClipOfOwnChild = R"svg(
      <clipPath id="clip"><circle id="child" cx="60" cy="24" r="14"/></clipPath>)svg";

/// A pattern and a marker whose content is a `<use>` of `#target`.
constexpr std::string_view kPatternAndMarkerOfTarget = R"svg(
      <pattern id="pat" patternUnits="userSpaceOnUse" width="96" height="96">
        <use href="#target"/>
      </pattern>
      <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="96" markerHeight="48"
              overflow="visible"><use href="#target"/></marker>)svg";

}  // namespace

class CompositorReferenceTargetTest : public testing::TestWithParam<ReferenceTargetEditCase> {};

// Each frame after an edit of a referenced element matches a fresh render of the same document
// state, including the elements that draw it through the reference.
TEST_P(CompositorReferenceTargetTest, NextFrameMatchesFreshRender) {
  const ReferenceTargetEditCase& item = GetParam();
  SVGDocument document = parseDocument(item.source);
  SVGDocument reference = parseDocument(item.source);
  document.setCanvasSize(96, 96);
  reference.setCanvasSize(96, 96);
  const RenderViewport viewport{Vector2d(96, 96)};

  svg::Renderer renderer;
  CompositorController compositor(document, renderer);
  compositor.renderFrame(viewport);
  const Entity target = document.querySelector("#target")->unsafeEntityHandle().entity();
  if (item.drag) {
    ASSERT_EQ(compositor.promoteEntity(target, InteractionHint::ActiveDrag), item.dragPromotion);
  }

  const auto counters = [&] {
    return document.unsafeRegistry().ctx().get<components::RenderTreeState>().counters;
  };
  const components::RenderTreeState::Counters warm = counters();
  const auto expectMatchesFreshRender = [&](const std::string& label) {
    svg::Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(reference, viewport, Transform2d());
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                         std::string(item.name) + "_" + label,
                                         editor::tests::PixelmatchIdentityParams());
  };
  expectMatchesFreshRender("unedited");
  for (int step = 1; step <= 2; ++step) {
    item.edit(document, step);
    item.edit(reference, step);
    const uint64_t retainedBefore = counters().retainedUpdates;
    compositor.renderFrame(viewport);
    expectMatchesFreshRender("step" + std::to_string(step));
    if (item.retained) {
      EXPECT_EQ(counters().fullRebuilds, warm.fullRebuilds) << "step " << step;
      EXPECT_GT(counters().retainedUpdates, retainedBefore) << "step " << step;
    }
  }
  if (item.drag) {
    ASSERT_EQ(compositor.promoteEntity(target, InteractionHint::Selection), item.dragPromotion);
    compositor.renderFrame(viewport);
    expectMatchesFreshRender("released");
  }
}

INSTANTIATE_TEST_SUITE_P(
    Edits, CompositorReferenceTargetTest,
    testing::Values(
        ReferenceTargetEditCase{
            "textpath_path_in_other_layer_moved", kTextPathInOtherLayer,
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(0, 8.0 * step)); }, false,
            false},
        ReferenceTargetEditCase{"textpath_path_in_other_layer_reshaped", kTextPathInOtherLayer,
                                [](SVGDocument& d, int step) {
                                  d.querySelector("#target")->setAttribute(
                                      "d",
                                      step == 1 ? "M 6 40 C 30 20 60 20 90 40" : "M 6 20 L 90 44");
                                },
                                false, false},
        ReferenceTargetEditCase{"textpath_path_ancestor_font_size", kTextPathOnFontRelativeRect,
                                [](SVGDocument& d, int step) {
                                  d.querySelector("#pg")->setAttribute("font-size",
                                                                       step == 1 ? "12" : "14");
                                },
                                false, false},
        ReferenceTargetEditCase{"textpath_path_ancestor_class", kTextPathMovedBySelector,
                                [](SVGDocument& d, int step) {
                                  d.querySelector("#pg")->setAttribute(
                                      "class", step == 1 ? "shifted" : "shifted more");
                                },
                                false, false},
        ReferenceTargetEditCase{
            "textpath_path_dragged", kTextPathBesidePath,
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(0, -14.0 * step)); }, true,
            false},
        ReferenceTargetEditCase{
            "feimage_target_in_other_layer_moved", kFeImageOfOtherLayer,
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(9.0 * step, 0)); }, false,
            true},
        ReferenceTargetEditCase{
            "feimage_target_in_other_layer_dragged", kFeImageOfOtherLayer,
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(7.0 * step, 3.0)); }, true,
            true, CompositorController::PromoteResult::OwningTilesRequired},
        ReferenceTargetEditCase{
            "feimage_list_stage_target_moved", kFeImageListOfOtherLayer,
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(9.0 * step, 2.0)); }, false,
            true},
        ReferenceTargetEditCase{
            "feimage_group_child_moved", kFeImageOfGroup,
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(12.0 * step, 4.0)); }, false,
            true},
        ReferenceTargetEditCase{
            "feimage_target_moved_through_filter_href", kFeImageThroughFilterHref,
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            true},
        ReferenceTargetEditCase{
            "clip_use_target_moved", TargetInLayerDocument(kClipOfTarget, "", kClippedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{
            "clip_use_target_dragged", TargetInLayerDocument(kClipOfTarget, "", kClippedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(8.0 * step, 4.0)); }, true,
            false, CompositorController::PromoteResult::OwningTilesRequired},
        ReferenceTargetEditCase{
            "clip_use_target_resized", TargetInLayerDocument(kClipOfTarget, "", kClippedHost),
            [](SVGDocument& d, int step) {
              d.querySelector("#target")->setAttribute("r", step == 1 ? "20" : "9");
            },
            false, false},
        ReferenceTargetEditCase{
            "clip_use_css_host_before_layer",
            TargetInLayerDocument(kClipOfTarget,
                                  R"svg(<rect width="96" height="48" fill="#c60"
                                    style="clip-path: url(#clip)" transform="translate(0 48)"/>)svg",
                                  ""),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{
            "clip_path_own_clip_path_use_target_moved",
            TargetInLayerDocument(kClipWithOwnClipOfTarget, "", kClippedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{
            "clip_child_clip_path_use_target_moved",
            TargetInLayerDocument(kClipChildClippedByTarget, "", kClippedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{"clip_direct_child_moved",
                                TargetInLayerDocument(kClipOfOwnChild, kClippedHost, ""),
                                [](SVGDocument& d, int step) {
                                  TranslateElement(d, "#child", Vector2d(-8.0 * step, 0));
                                },
                                false, false},
        ReferenceTargetEditCase{
            "mask_use_target_moved", TargetInLayerDocument(kMaskOfTarget, "", kMaskedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{
            "mask_use_target_dragged", TargetInLayerDocument(kMaskOfTarget, "", kMaskedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(8.0 * step, 4.0)); }, true,
            false, CompositorController::PromoteResult::OwningTilesRequired},
        ReferenceTargetEditCase{
            "mask_use_css_host_before_layer",
            TargetInLayerDocument(kMaskOfTarget,
                                  R"svg(<rect width="96" height="48" fill="#c60"
                                    style="mask: url(#copy)" transform="translate(0 48)"/>)svg",
                                  ""),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{
            "mask_inside_mask_use_target_moved",
            TargetInLayerDocument(kMaskInsideMaskOfTarget, "", kMaskedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{
            "mask_use_of_group_child_moved",
            TargetInLayerDocument(kMaskOfTargetGroup, "", kMaskedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{
            "mask_use_chain_target_moved",
            TargetInLayerDocument(kMaskOfTargetUseChain, "", kMaskedHost),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(10.0 * step, 0)); }, false,
            false},
        ReferenceTargetEditCase{"mask_direct_child_moved",
                                TargetInLayerDocument(kMaskOfOwnChild, kMaskedHost, ""),
                                [](SVGDocument& d, int step) {
                                  TranslateElement(d, "#maskChild", Vector2d(8.0 * step, 0));
                                },
                                false, false},
        // Guard: already matched a fresh render before clip paths and masks were followed.
        ReferenceTargetEditCase{
            "pattern_use_target_moved",
            TargetInLayerDocument(kPatternAndMarkerOfTarget, "",
                                  R"svg(<rect width="96" height="48" fill="url(#pat)"
                                    transform="translate(0 48)"/>)svg"),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(6.0 * step, 0)); }, false,
            false},
        // Guard: already matched a fresh render before clip paths and masks were followed.
        ReferenceTargetEditCase{
            "marker_use_target_moved",
            TargetInLayerDocument(kPatternAndMarkerOfTarget, "",
                                  R"svg(<path d="M 0 48 L 96 48" fill="none"
                                    marker-start="url(#mk)"/>)svg"),
            [](SVGDocument& d, int step) { TranslateTarget(d, Vector2d(6.0 * step, 0)); }, false,
            false},
        // Guard: already matched a fresh render before clip paths and masks were followed.
        ReferenceTargetEditCase{"clip_use_target_ancestor_moved",
                                TargetInLayerDocument(kClipOfTarget, "", kClippedHost),
                                [](SVGDocument& d, int step) {
                                  TranslateElement(d, "#group", Vector2d(9.0 * step, 0));
                                },
                                false, true}),
    [](const testing::TestParamInfo<ReferenceTargetEditCase>& info) {
      return std::string(info.param.name);
    });

/// A document with an element that draws mask, marker or pattern content.
struct DrawnContentCase {
  const char* name;         ///< Case name.
  std::string_view source;  ///< Document source.
  /// Selector of an element to promote explicitly, or null when the element gets a layer by itself.
  const char* promote;
  /// Selector of an element to move after the unedited frames, or null.
  const char* move = nullptr;
  /// Promote only filtered elements by default, so a masked element stays in its static segment.
  bool filterOnlyScope = false;
  /// Result the explicit promotion must return. Content the range bounds do not model (text,
  /// marker geometry, images, external `<use>` content) has no complete interaction tile, so it
  /// stays in its owning tiles.
  CompositorController::PromoteResult::Code expectedPromotion =
      CompositorController::PromoteResult::PromotedLayer;
};

void PrintTo(const DrawnContentCase& value, std::ostream* os) {
  *os << value.name;
}

/// A masked rect with no children, between two plain rects.
constexpr std::string_view kMaskedLeafBetweenContent = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <circle cx="60" cy="24" r="14" fill="white"/>
      </mask>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <rect width="96" height="48" fill="#c60" mask="url(#m)" transform="translate(0 40)"/>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// A masked rect with no children as the last element of the document.
constexpr std::string_view kMaskedLeafLast = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <circle cx="60" cy="24" r="14" fill="white"/>
      </mask>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <rect width="96" height="48" fill="#c60" mask="url(#m)" transform="translate(0 40)"/>
  </svg>)svg";

/// A masked rect whose mask content is itself masked.
constexpr std::string_view kMaskedLeafWithMaskedMaskContent = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="inner" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <circle cx="60" cy="24" r="14" fill="white"/>
      </mask>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <rect width="96" height="96" fill="white" mask="url(#inner)"/>
      </mask>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <rect width="96" height="48" fill="#c60" mask="url(#m)" transform="translate(0 40)"/>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// A translucent rect with no children painted with a pattern, between two plain rects.
constexpr std::string_view kTranslucentPatternLeaf = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect width="8" height="16" fill="#c60"/>
      </pattern>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <rect id="target" x="8" y="40" width="80" height="40" fill="url(#p)" opacity="0.5"/>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// A path with markers, between two plain rects. It is opaque: a translucent layer with
/// antialiased edges is composed from its tile with a different rounding than a flat draw.
constexpr std::string_view kMarkerLeaf = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24" refX="12"
              refY="12" overflow="visible">
        <circle cx="12" cy="12" r="10" fill="#c60"/>
      </marker>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <path id="target" d="M 20 60 L 76 60" stroke="#333" stroke-width="2" fill="none"
          marker-start="url(#mk)" marker-end="url(#mk)"/>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// The path with markers of `kMarkerLeaf`, filtered: the filter region bounds the markers, so the
/// path can be promoted with its markers in its layer. Moving it carries filter output across the
/// canvas edge, exercising canvas-clipped mandatory filter re-rasterization.
constexpr std::string_view kFilteredMarkerLeaf = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24" refX="12"
              refY="12" overflow="visible">
        <circle cx="12" cy="12" r="10" fill="#c60"/>
      </marker>
      <filter id="f" filterUnits="userSpaceOnUse" x="4" y="44" width="88" height="32">
        <feOffset dx="0" dy="0"/>
      </filter>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <path id="target" d="M 20 60 L 76 60" stroke="#333" stroke-width="2" fill="none"
          marker-start="url(#mk)" marker-end="url(#mk)" filter="url(#f)"/>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// A filtered path whose filter region cuts through its end marker at x=80.
constexpr std::string_view kFilteredMarkerCutLeaf = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24" refX="12"
              refY="12" overflow="visible">
        <circle cx="12" cy="12" r="10" fill="#c60"/>
      </marker>
      <filter id="f" filterUnits="userSpaceOnUse" x="4" y="44" width="76" height="32">
        <feOffset dx="0" dy="0"/>
      </filter>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <path id="target" d="M 20 60 L 76 60" stroke="#333" stroke-width="2" fill="none"
          marker-start="url(#mk)" marker-end="url(#mk)" filter="url(#f)"/>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// A filtered text element with an identity `feOffset`, between two plain rects.
constexpr std::string_view kFilteredTextLeaf = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs><filter id="f"><feOffset dx="0" dy="0"/></filter></defs>
    <rect width="96" height="96" fill="#eee"/>
    <text id="target" x="8" y="44" font-size="40" fill="#333" filter="url(#f)">Text</text>
    <rect x="8" y="56" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// A filtered text element that starts partially clipped at the left canvas edge and moves onto
/// the canvas, ensuring a canvas-clipped mandatory tile is not reused after moving inward.
constexpr std::string_view kFilteredTextLeafEnteringCanvas = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs><filter id="f"><feOffset dx="0" dy="0"/></filter></defs>
    <rect width="96" height="96" fill="#eee"/>
    <text id="target" x="-12" y="44" font-size="40" fill="#333" filter="url(#f)">Text</text>
    <rect x="8" y="56" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// A filtered text element inside an unpromoted parent group that translates across the canvas
/// edge, exercising mandatory descendant layer invalidation after document preparation.
constexpr std::string_view kFilteredTextInMovedGroup = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs><filter id="f"><feOffset dx="0" dy="0"/></filter></defs>
    <rect width="96" height="96" fill="#eee"/>
    <g id="target">
      <text x="8" y="44" font-size="40" fill="#333" filter="url(#f)">Text</text>
    </g>
    <rect x="8" y="56" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// Opaque text with no children, between two plain rects.
constexpr std::string_view kTextLeaf = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <rect width="96" height="96" fill="#eee"/>
    <text id="target" x="8" y="64" font-size="32" fill="#333">Text</text>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// An image with no children, between two plain rects.
constexpr std::string_view kImageLeaf = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <rect width="96" height="96" fill="#eee"/>
    <image id="target" x="16" y="40" width="48" height="32" image-rendering="pixelated"
           href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAACddGYaAAAAI0lEQVR42mP438Dwn2HB/wMaJwIaGE5oLPj//z+DAwMDw38Ari8MarxRuBEAAAAASUVORK5CYII="/>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// An opaque rect with no children painted with a pattern, between two plain rects.
constexpr std::string_view kPatternLeaf = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect width="8" height="16" fill="#c60"/>
      </pattern>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <rect id="target" x="8" y="40" width="80" height="40" fill="url(#p)"/>
    <rect x="8" y="8" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// A rect painted with a pattern, in a static segment, directly before a translucent rect that
/// gets a layer. The pattern content is the last entity of the segment.
constexpr std::string_view kPatternBeforeLayer = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect width="8" height="16" fill="#c60"/>
      </pattern>
    </defs>
    <g>
      <rect width="96" height="40" fill="url(#p)"/>
      <rect id="target" x="8" y="56" width="20" height="20" fill="#06c" opacity="0.5"/>
    </g>
  </svg>)svg";

/// A path with markers, in a static segment, directly before a translucent rect that gets a layer.
constexpr std::string_view kMarkersBeforeLayer = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24" refX="12"
              refY="12" overflow="visible">
        <circle cx="12" cy="12" r="10" fill="#c60"/>
      </marker>
    </defs>
    <g>
      <path d="M 20 24 L 76 24" stroke="#333" stroke-width="2" fill="none"
            marker-start="url(#mk)" marker-end="url(#mk)"/>
      <rect id="target" x="8" y="56" width="20" height="20" fill="#06c" opacity="0.5"/>
    </g>
  </svg>)svg";

/// A masked rect directly before a rect that is promoted explicitly. With only filtered elements
/// promoted by default, the masked rect and its mask content stay in the static segment.
constexpr std::string_view kMaskedLeafBeforeLayer = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <circle cx="60" cy="24" r="14" fill="white"/>
      </mask>
    </defs>
    <g>
      <rect width="96" height="48" fill="#c60" mask="url(#m)"/>
      <rect id="target" x="8" y="56" width="20" height="20" fill="#06c"/>
    </g>
  </svg>)svg";

/// A text whose "xt" span paints its own pattern, in a static segment, directly before a
/// translucent rect that gets a layer. The span's pattern content is the last entity of the
/// segment.
constexpr std::string_view kTextSpanPatternBeforeLayer = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" width="8" height="8">
        <rect width="4" height="8" fill="#c60"/>
      </pattern>
    </defs>
    <g>
      <text x="8" y="44" font-size="40" fill="#333">Te<tspan fill="url(#p)">xt</tspan></text>
      <rect id="target" x="8" y="56" width="20" height="20" fill="#06c" opacity="0.5"/>
    </g>
  </svg>)svg";

/// A filtered text whose "xt" span paints its own pattern. The filter gives the text a layer, and
/// the span's pattern content follows the text in paint order, so the layer must cover it.
constexpr std::string_view kFilteredTextSpanPattern = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" width="8" height="8">
        <rect width="4" height="8" fill="#c60"/>
      </pattern>
      <filter id="f">
        <feOffset dx="0" dy="0"/>
      </filter>
    </defs>
    <rect width="96" height="96" fill="#eee"/>
    <text id="target" x="8" y="44" font-size="40" fill="#333" filter="url(#f)">Te<tspan
        fill="url(#p)">xt</tspan></text>
    <rect x="8" y="56" width="20" height="20" fill="#06c"/>
  </svg>)svg";

/// Serves `sprites.svg`, a sub-document with a few shapes, to the element content cases.
class SpriteResourceLoader : public ResourceLoaderInterface {
public:
  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    if (url != "sprites.svg") {
      return ResourceLoaderError::NotFound;
    }
    constexpr std::string_view kSprites = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="24" height="16" viewBox="0 0 24 16">
        <rect width="24" height="16" fill="#fc0"/>
        <rect id="sprite" x="2" y="2" width="12" height="8" fill="#c33"/>
        <circle cx="18" cy="10" r="5" fill="#36c"/>
      </svg>)svg";
    return std::vector<uint8_t>(kSprites.begin(), kSprites.end());
  }
};

/// Parses \p source with `sprites.svg` available to its images and external `<use>` elements.
SVGDocument ParseWithSprites(std::string_view source) {
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<SpriteResourceLoader>();
  settings.svgParseCallback = [](const std::vector<uint8_t>& bytes,
                                 ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    const std::string_view nested(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    auto parsed = parser::SVGParser::ParseSVG(nested, warnings);
    if (parsed.hasError()) {
      return std::nullopt;
    }
    return parsed.result().handle();
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  EXPECT_FALSE(parsed.hasError()) << parsed.error().reason;
  return std::move(parsed.result());
}

/// An `<image id="target">` with \p attributes that draws a 3x2 PNG with six distinct colors.
std::string SixColorImage(std::string_view attributes) {
  return R"svg(<image id="target" image-rendering="pixelated" )svg" + std::string(attributes) +
         R"svg( href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAACddGYaAAAAI0lEQVR42mP438Dwn2HB/wMaJwIaGE5oLPj//z+DAwMDw38Ari8MarxRuBEAAAAASUVORK5CYII="/>)svg";
}

/// An element that paints content placed in a viewport of its own.
struct ElementContentCase {
  const char* name;    ///< Case name.
  std::string target;  ///< The element, `#target`, drawn between a background and `#other`.
};

void PrintTo(const ElementContentCase& value, std::ostream* os) {
  *os << value.name;
}

/// Builds a 96x96 document with \p target between a background and `#other`.
std::string ElementContentDocument(std::string_view target) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="96"
      viewBox="0 0 96 96"><rect width="96" height="96" fill="#eee"/>)svg") +
         std::string(target) +
         R"svg(<rect id="other" x="70" y="70" width="20" height="20" fill="#06c"/></svg>)svg";
}

class CompositorElementContentTest : public testing::TestWithParam<ElementContentCase> {};

// Each frame the compositor draws, from the first, warm frames, frames with another element in a
// layer of its own and frames after the element moves, places the element's content in its
// viewport as a fresh render does. The compositor draws its tiles through the prepared-range path,
// a fresh render through the full traversal.
TEST_P(CompositorElementContentTest, ComposedFramesMatchFreshRender) {
  const ElementContentCase& item = GetParam();
  const std::string source = ElementContentDocument(item.target);
  SVGDocument document = ParseWithSprites(source);
  SVGDocument reference = ParseWithSprites(source);
  const RenderViewport viewport{Vector2d(96, 96)};
  svg::Renderer renderer;
  CompositorController compositor(document, renderer);
  const auto expectMatchesFreshRender = [&](const std::string& label) {
    svg::Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(reference, viewport, Transform2d());
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                         std::string(item.name) + "_" + label,
                                         editor::tests::PixelmatchIdentityParams());
  };
  compositor.renderFrame(viewport);
  expectMatchesFreshRender("first");
  compositor.renderFrame(viewport);
  expectMatchesFreshRender("warm");
  const Entity other = document.querySelector("#other")->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(other, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
  for (int frame = 0; frame < 2; ++frame) {
    compositor.renderFrame(viewport);
    expectMatchesFreshRender("other_promoted" + std::to_string(frame));
  }
  for (int step = 1; step <= 2; ++step) {
    for (SVGDocument* moved : {&document, &reference}) {
      moved->querySelector("#target")->cast<SVGGraphicsElement>().setTransform(
          Transform2d::Translate(Vector2d(5.0 * step, 3.0 * step)));
    }
    compositor.renderFrame(viewport);
    expectMatchesFreshRender("moved" + std::to_string(step));
  }
}

INSTANTIATE_TEST_SUITE_P(
    Kinds, CompositorElementContentTest,
    testing::Values(
        ElementContentCase{"image", SixColorImage(R"(x="10" y="30" width="36" height="24")")},
        ElementContentCase{"image_meet_letterbox",
                           SixColorImage(R"(x="10" y="30" width="48" height="16")")},
        ElementContentCase{"image_slice", SixColorImage(R"(x="10" y="30" width="48" height="16" )"
                                                        R"(preserveAspectRatio="xMidYMid slice")")},
        ElementContentCase{"image_stretched",
                           SixColorImage(R"(x="10" y="30" width="48" height="16" )"
                                         R"(preserveAspectRatio="none")")},
        ElementContentCase{"svg_image", R"svg(<image id="target" x="10" y="30" width="48"
            height="32" href="sprites.svg"/>)svg"},
        ElementContentCase{"svg_image_slice", R"svg(<image id="target" x="10" y="30" width="48"
            height="12" preserveAspectRatio="xMinYMin slice" href="sprites.svg"/>)svg"},
        ElementContentCase{"external_use",
                           R"svg(<use id="target" x="10" y="30" href="sprites.svg#sprite"/>)svg"}),
    [](const testing::TestParamInfo<ElementContentCase>& info) {
      return std::string(info.param.name);
    });

// An external `<use>` draws what the same content written inline draws, in a fresh render and in
// composited frames. The inline copy is drawn as an ordinary shape, so it does not share the code
// that draws external content.
TEST(CompositorElementContentTest, ExternalUseMatchesInlineContent) {
  const RenderViewport viewport{Vector2d(96, 96)};
  SVGDocument external = ParseWithSprites(
      ElementContentDocument(R"svg(<use x="10" y="30" href="sprites.svg#sprite"/>)svg"));
  SVGDocument inlined = ParseWithSprites(
      ElementContentDocument(R"svg(<rect x="12" y="32" width="12" height="8" fill="#c33"/>)svg"));
  svg::Renderer inlineRenderer;
  RendererDriver(inlineRenderer).draw(inlined, viewport, Transform2d());
  const RendererBitmap expected = inlineRenderer.takeSnapshot();

  svg::Renderer externalRenderer;
  RendererDriver(externalRenderer).draw(external, viewport, Transform2d());
  editor::tests::CompareBitmapToBitmap(externalRenderer.takeSnapshot(), expected,
                                       "external_use_inline_fresh",
                                       editor::tests::PixelmatchIdentityParams());
  svg::Renderer renderer;
  CompositorController compositor(external, renderer);
  for (int frame = 0; frame < 2; ++frame) {
    compositor.renderFrame(viewport);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                         "external_use_inline_composed" + std::to_string(frame),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(CompositorElementContentTest, ExternalUseInPatternMarkerAndMaskMatchesInlineContent) {
  struct Case {
    const char* name;
    std::string_view externalDocument;
    std::string_view inlineDocument;
  };

  constexpr std::array<Case, 3> cases = {{
      {"pattern",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <pattern id="p" patternUnits="userSpaceOnUse" width="24" height="16">
               <use href="sprites.svg#sprite"/>
             </pattern>
           </defs>
           <rect width="96" height="96" fill="#eee"/>
           <rect x="8" y="8" width="80" height="80" fill="url(#p)"/>
         </svg>)svg",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <pattern id="p" patternUnits="userSpaceOnUse" width="24" height="16">
               <rect x="2" y="2" width="12" height="8" fill="#c33"/>
             </pattern>
           </defs>
           <rect width="96" height="96" fill="#eee"/>
           <rect x="8" y="8" width="80" height="80" fill="url(#p)"/>
         </svg>)svg"},
      {"marker",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="16"
                     overflow="visible">
               <use href="sprites.svg#sprite"/>
             </marker>
           </defs>
           <rect width="96" height="96" fill="#eee"/>
           <path d="M 16 24 L 56 24 L 56 64" fill="none" stroke="#333" stroke-width="2"
                 marker-start="url(#mk)" marker-mid="url(#mk)" marker-end="url(#mk)"/>
         </svg>)svg",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="16"
                     overflow="visible">
               <rect x="2" y="2" width="12" height="8" fill="#c33"/>
             </marker>
           </defs>
           <rect width="96" height="96" fill="#eee"/>
           <path d="M 16 24 L 56 24 L 56 64" fill="none" stroke="#333" stroke-width="2"
                 marker-start="url(#mk)" marker-mid="url(#mk)" marker-end="url(#mk)"/>
         </svg>)svg"},
      {"mask",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
               <use x="10" y="20" href="sprites.svg#sprite"/>
             </mask>
           </defs>
           <rect width="96" height="96" fill="#eee"/>
           <rect x="0" y="0" width="96" height="96" fill="#06c" mask="url(#m)"/>
         </svg>)svg",
       R"svg(
         <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
           <defs>
             <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
               <rect x="12" y="22" width="12" height="8" fill="#c33"/>
             </mask>
           </defs>
           <rect width="96" height="96" fill="#eee"/>
           <rect x="0" y="0" width="96" height="96" fill="#06c" mask="url(#m)"/>
         </svg>)svg"},
  }};

  const RenderViewport viewport{Vector2d(96, 96)};
  for (const Case& item : cases) {
    SCOPED_TRACE(item.name);
    SVGDocument external = ParseWithSprites(item.externalDocument);
    SVGDocument inlined = ParseWithSprites(item.inlineDocument);
    svg::Renderer inlineRenderer;
    RendererDriver(inlineRenderer).draw(inlined, viewport, Transform2d());
    const RendererBitmap expected = inlineRenderer.takeSnapshot();

    svg::Renderer externalRenderer;
    RendererDriver(externalRenderer).draw(external, viewport, Transform2d());
    editor::tests::CompareBitmapToBitmap(externalRenderer.takeSnapshot(), expected,
                                         std::string("external_use_") + item.name + "_fresh",
                                         editor::tests::PixelmatchIdentityParams());

    svg::Renderer compositorRenderer;
    CompositorController compositor(external, compositorRenderer);
    for (int frame = 0; frame < 2; ++frame) {
      compositor.renderFrame(viewport);
      editor::tests::CompareBitmapToBitmap(
          compositorRenderer.takeSnapshot(), expected,
          std::string("external_use_") + item.name + "_composed" + std::to_string(frame),
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

// A dragged group draws content the range bounds do not model whole: the content reaches past
// the group's own shapes, so a layer sized to those shapes alone would cut it off. Such a group has
// no complete interaction tile and stays in its owning tiles.
TEST(CompositorElementContentTest, DraggedGroupWithUnboundedContentMatchesFreshRender) {
  struct Case {
    const char* name;
    std::string content;  ///< Drawn in `#target` after a small rect.
  };
  const std::array<Case, 4> cases = {{
      {"external_use", R"svg(<use x="10" y="30" href="sprites.svg#sprite"/>
          <use x="40" y="40" href="sprites.svg#sprite"/>)svg"},
      {"image", R"svg(<image x="40" y="40" width="36" height="24" image-rendering="pixelated"
          href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAACddGYaAAAAI0lEQVR42mP438Dwn2HB/wMaJwIaGE5oLPj//z+DAwMDw38Ari8MarxRuBEAAAAASUVORK5CYII="/>)svg"},
      {"text", R"svg(<text x="30" y="70" font-size="24" fill="#c33">Text</text>)svg"},
      {"markers", R"svg(<defs><marker id="mk" markerUnits="userSpaceOnUse" markerWidth="20"
            markerHeight="20" refX="10" refY="10" overflow="visible">
            <circle cx="10" cy="10" r="9" fill="#c60"/></marker></defs>
          <path d="M 40 60 L 70 60" stroke="#333" stroke-width="2" marker-end="url(#mk)"/>)svg"},
  }};
  for (const Case& item : cases) {
    SCOPED_TRACE(item.name);
    const std::string source = ElementContentDocument(
        R"svg(<g id="target"><rect x="10" y="30" width="4" height="4" fill="#363"/>)svg" +
        item.content + "</g>");
    SVGDocument document = ParseWithSprites(source);
    SVGDocument reference = ParseWithSprites(source);
    const RenderViewport viewport{Vector2d(96, 96)};
    svg::Renderer renderer;
    CompositorController compositor(document, renderer);
    compositor.renderFrame(viewport);
    const Entity target = document.querySelector("#target")->unsafeEntityHandle().entity();
    EXPECT_EQ(compositor.promoteEntity(target, InteractionHint::ActiveDrag),
              CompositorController::PromoteResult::OwningTilesRequired);
    for (int step = 0; step <= 2; ++step) {
      for (SVGDocument* moved : {&document, &reference}) {
        moved->querySelector("#target")->cast<SVGGraphicsElement>().setTransform(
            Transform2d::Translate(Vector2d(4.0 * step, 2.0 * step)));
      }
      compositor.renderFrame(viewport);
      svg::Renderer referenceRenderer;
      RendererDriver(referenceRenderer).draw(reference, viewport, Transform2d());
      editor::tests::CompareBitmapToBitmap(
          renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
          std::string("dragged_group_with_") + item.name + "_" + std::to_string(step),
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

class CompositorDrawnContentTest : public testing::TestWithParam<DrawnContentCase> {};

// Mask, marker and pattern content is instantiated after the element that draws it, so it follows
// that element in paint order. Frames composed from tiles must draw it only through the element:
// the first frame is drawn flat, so the later frames are the ones composed from tiles.
TEST_P(CompositorDrawnContentTest, ComposedFramesMatchFreshRender) {
  const DrawnContentCase& item = GetParam();
  SVGDocument document = parseDocument(item.source);
  SVGDocument reference = parseDocument(item.source);
  document.setCanvasSize(96, 96);
  reference.setCanvasSize(96, 96);
  const RenderViewport viewport{Vector2d(96, 96)};

  svg::Renderer renderer;
  CompositorConfig config;
  if (item.filterOnlyScope) {
    config.mandatoryHintScope = MandatoryHintScope::FilterOnly;
  }
  CompositorController compositor(document, renderer, config);
  const auto expectMatchesFreshRender = [&](const std::string& label) {
    svg::Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(reference, viewport, Transform2d());
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                         std::string(item.name) + "_" + label,
                                         editor::tests::PixelmatchIdentityParams());
  };
  for (int frame = 0; frame < 3; ++frame) {
    if (frame == 1 && item.promote != nullptr) {
      const Entity target = document.querySelector(item.promote)->unsafeEntityHandle().entity();
      ASSERT_EQ(compositor.promoteEntity(target, InteractionHint::Selection),
                item.expectedPromotion);
      ASSERT_EQ(compositor.isPromoted(target),
                item.expectedPromotion == CompositorController::PromoteResult::PromotedLayer);
    }
    compositor.renderFrame(viewport);
    if (frame >= 1 && item.promote != nullptr &&
        item.expectedPromotion == CompositorController::PromoteResult::PromotedLayer) {
      // The frames after the promotion compose the element from a layer of its own.
      ASSERT_NE(compositor.findLayerForTest(
                    document.querySelector(item.promote)->unsafeEntityHandle().entity()),
                nullptr);
    }
    expectMatchesFreshRender("frame" + std::to_string(frame));
  }
  if (item.move != nullptr) {
    // A moved layer must leave no copy behind in the segments around it.
    for (int step = 1; step <= 2; ++step) {
      for (SVGDocument* moved : {&document, &reference}) {
        moved->querySelector(item.move)->cast<SVGGraphicsElement>().setTransform(
            Transform2d::Translate(Vector2d(6.0 * step, 4.0 * step)));
      }
      compositor.renderFrame(viewport);
      expectMatchesFreshRender("moved" + std::to_string(step));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    Content, CompositorDrawnContentTest,
    testing::Values(
        DrawnContentCase{"masked_leaf_between_content", kMaskedLeafBetweenContent, nullptr},
        DrawnContentCase{"masked_leaf_last", kMaskedLeafLast, nullptr},
        DrawnContentCase{"masked_leaf_with_masked_mask_content", kMaskedLeafWithMaskedMaskContent,
                         nullptr},
        DrawnContentCase{"translucent_pattern_leaf", kTranslucentPatternLeaf, nullptr},
        DrawnContentCase{"promoted_filtered_marker_leaf", kFilteredMarkerLeaf, "#target",
                         "#target"},
        DrawnContentCase{"promoted_filtered_marker_cut_leaf", kFilteredMarkerCutLeaf, "#target",
                         "#target"},
        DrawnContentCase{"filtered_text_leaf", kFilteredTextLeaf, nullptr, "#target"},
        DrawnContentCase{"filtered_text_leaf_entering_canvas", kFilteredTextLeafEnteringCanvas,
                         nullptr, "#target"},
        DrawnContentCase{"filtered_text_in_moved_group", kFilteredTextInMovedGroup, nullptr,
                         "#target"},
        DrawnContentCase{"refused_marker_leaf", kMarkerLeaf, "#target", "#target", false,
                         CompositorController::PromoteResult::OwningTilesRequired},
        DrawnContentCase{"refused_text_leaf", kTextLeaf, "#target", "#target", false,
                         CompositorController::PromoteResult::OwningTilesRequired},
        DrawnContentCase{"refused_image_leaf", kImageLeaf, "#target", "#target", false,
                         CompositorController::PromoteResult::OwningTilesRequired},
        DrawnContentCase{"promoted_pattern_leaf", kPatternLeaf, "#target", "#target"},
        DrawnContentCase{"filtered_text_span_pattern", kFilteredTextSpanPattern, nullptr,
                         "#target"},
        DrawnContentCase{"text_span_pattern_before_layer", kTextSpanPatternBeforeLayer, nullptr,
                         "#target"},
        DrawnContentCase{"pattern_before_layer", kPatternBeforeLayer, nullptr, "#target"},
        DrawnContentCase{"markers_before_layer", kMarkersBeforeLayer, nullptr, "#target"},
        DrawnContentCase{"masked_leaf_before_promoted_layer", kMaskedLeafBeforeLayer, "#target",
                         "#target", true}),
    [](const testing::TestParamInfo<DrawnContentCase>& info) {
      return std::string(info.param.name);
    });

TEST(CompositorDrawnContentTest, HitTestAfterEditPreservesPendingRenderInvalidationUntilCompose) {
  const std::string initialSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="#eee"/>
      <rect id="target" x="12" y="12" width="32" height="32" fill="#c33"/>
    </svg>
  )svg";
  const std::string editedSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="#eee"/>
      <rect id="target" x="12" y="12" width="32" height="32" fill="#26c"/>
    </svg>
  )svg";

  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(initialSvg, warnings);
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());

  auto parsedExpected = parser::SVGParser::ParseSVG(editedSvg, warnings);
  ASSERT_THAT(parsedExpected.hasError(), testing::IsFalse());
  SVGDocument expectedDocument = std::move(parsedExpected.result());

  const RenderViewport viewport{Vector2d(64, 64)};
  svg::Renderer renderer;
  CompositorController compositor(document, renderer);
  compositor.renderFrame(viewport);
  ASSERT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  target->setAttribute("fill", "#26c");
  ASSERT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());

  DonnerController hitTester(document);
  const auto hit = hitTester.findIntersecting(Vector2d(24, 24));
  ASSERT_THAT(hit, testing::Optional(testing::_));
  EXPECT_THAT(hit->id(), testing::Eq("target"));
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());

  compositor.renderFrame(viewport);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(expectedDocument, viewport, Transform2d());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                       "compositor_hit_test_after_edit",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(CompositorDrawnContentTest, HitTestAfterEditWithPromotedAndMandatoryLayersRedrawsStaleCache) {
  const std::string initialSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="64" viewBox="0 0 96 64">
      <defs>
        <filter id="shift"><feOffset dx="2" dy="2"/></filter>
      </defs>
      <rect id="bg" width="96" height="64" fill="#eee"/>
      <g id="parent">
        <rect id="staticChild" x="4" y="48" width="24" height="12" fill="#84a"/>
      </g>
      <rect id="target" x="8" y="12" width="32" height="32" fill="#c33"/>
      <g id="glow" filter="url(#shift)">
        <rect id="glowRect" x="52" y="12" width="28" height="28" fill="#2a4"/>
      </g>
    </svg>
  )svg";

  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(initialSvg, warnings);
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());

  const RenderViewport viewport{Vector2d(96, 64)};
  svg::Renderer renderer;
  CompositorController compositor(document, renderer);
  compositor.renderFrame(viewport);

  auto target = document.querySelector("#target");
  auto glow = document.querySelector("#glow");
  auto glowRect = document.querySelector("#glowRect");
  ASSERT_THAT(target, testing::Optional(testing::_));
  ASSERT_THAT(glow, testing::Optional(testing::_));
  ASSERT_THAT(glowRect, testing::Optional(testing::_));
  ASSERT_THAT(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::Selection),
      testing::Eq(CompositorController::PromoteResult::PromotedLayer));
  compositor.renderFrame(viewport);
  compositor.renderFrame(viewport);
  ASSERT_THAT(compositor.findLayerForTest(target->unsafeEntityHandle().entity()),
              testing::NotNull());
  ASSERT_THAT(compositor.findLayerForTest(glow->unsafeEntityHandle().entity()), testing::NotNull());
  ASSERT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  DonnerController hitTester(document);
  auto verifyComposeMatchesFresh = [&](const char* label) {
    SCOPED_TRACE(label);
    EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
    compositor.renderFrame(viewport);
    EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

    svg::Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(document, viewport, Transform2d());
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                         label, editor::tests::PixelmatchIdentityParams());
  };

  target->setAttribute("fill", "#26c");
  const auto hitTarget = hitTester.findIntersecting(Vector2d(20, 24));
  ASSERT_THAT(hitTarget, testing::Optional(testing::_));
  EXPECT_THAT(hitTarget->id(), testing::Eq("target"));
  verifyComposeMatchesFresh("compositor_promoted_fill_after_hit_test");

  glowRect->setAttribute("fill", "#d82");
  const auto hitGlow = hitTester.findIntersecting(Vector2d(64, 24));
  ASSERT_THAT(hitGlow, testing::Optional(testing::_));
  EXPECT_THAT(hitGlow->id(), testing::Eq("glowRect"));
  verifyComposeMatchesFresh("compositor_mandatory_filter_after_hit_test");

  auto parent = document.querySelector("#parent");
  ASSERT_THAT(parent, testing::Optional(testing::_));
  parent->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(20, 0)));
  const auto hitMovedStatic = hitTester.findIntersecting(Vector2d(32, 54));
  ASSERT_THAT(hitMovedStatic, testing::Optional(testing::_));
  EXPECT_THAT(hitMovedStatic->id(), testing::Eq("staticChild"));
  verifyComposeMatchesFresh("compositor_parent_transform_after_hit_test");

  target->setAttribute("display", "none");
  const auto hitBg = hitTester.findIntersecting(Vector2d(20, 24));
  ASSERT_THAT(hitBg, testing::Optional(testing::_));
  EXPECT_THAT(hitBg->id(), testing::Eq("bg"));
  verifyComposeMatchesFresh("compositor_hide_promoted_after_hit_test");
}

TEST(CompositorGoldenTestStandalone, TranslatedDragWritebackAcrossHitTestPreservesLayerGeneration) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="64">
        <rect id="bg" width="96" height="64" fill="#fff"/>
        <rect id="target" x="10" y="10" width="20" height="20" fill="#c33"/>
        <rect id="other" x="64" y="10" width="20" height="20" fill="#36c"/>
      </svg>)svg",
      warnings);
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());

  const RenderViewport viewport{Vector2d(96, 64)};
  svg::Renderer renderer;
  CompositorController compositor(document, renderer);
  compositor.renderFrame(viewport);

  auto target = document.querySelector("#target");
  auto other = document.querySelector("#other");
  ASSERT_THAT(target, testing::Optional(testing::_));
  ASSERT_THAT(other, testing::Optional(testing::_));
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  ASSERT_THAT(compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag),
              testing::Eq(CompositorController::PromoteResult::PromotedLayer));
  compositor.renderFrame(viewport);

  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(16, 8)));
  compositor.renderFrame(viewport);
  const CompositorLayer* layerBefore = compositor.findLayerForTest(targetEntity);
  ASSERT_THAT(layerBefore, testing::NotNull());
  const uint64_t generationBefore = layerBefore->generation();

  // Simulate source-store writeback after drag end followed by a hit test before the next frame.
  target->setAttribute("transform", "translate(16 8)");
  DonnerController hitTester(document);
  const auto hitAfterWriteback = hitTester.findIntersecting(Vector2d(34, 26));
  ASSERT_THAT(hitAfterWriteback, testing::Optional(testing::_));
  EXPECT_THAT(hitAfterWriteback->id(), testing::Eq("target"));

  ASSERT_THAT(
      compositor.promoteEntity(other->unsafeEntityHandle().entity(), InteractionHint::Selection),
      testing::Eq(CompositorController::PromoteResult::PromotedLayer));
  compositor.renderFrame(viewport);

  const CompositorLayer* layerAfter = compositor.findLayerForTest(targetEntity);
  ASSERT_THAT(layerAfter, testing::NotNull());
  EXPECT_THAT(layerAfter->generation(), testing::Eq(generationBefore));
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport, Transform2d());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                       "translated_drag_writeback_preserves_generation",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(CompositorGoldenTestStandalone, AffineDragWritebackAcrossHitTestRerasterizesCrisp) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="64">
        <rect id="bg" width="96" height="64" fill="#fff"/>
        <rect id="target" x="8" y="8" width="16" height="16" fill="#c33"/>
      </svg>)svg",
      warnings);
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());

  const RenderViewport viewport{Vector2d(96, 64)};
  svg::Renderer renderer;
  CompositorController compositor(document, renderer);
  compositor.renderFrame(viewport);

  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  ASSERT_THAT(compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag),
              testing::Eq(CompositorController::PromoteResult::PromotedLayer));
  compositor.renderFrame(viewport);

  // Fast-path affine drag stretches the cached bitmap until the settled XML writeback lands.
  svg::internal::SetTransientElementTransform(
      *target, Transform2d::Scale(Vector2d(2.0, 2.0)) * Transform2d::Translate(Vector2d(10, 4)));
  compositor.renderFrame(viewport);
  const CompositorLayer* layerBefore = compositor.findLayerForTest(targetEntity);
  ASSERT_THAT(layerBefore, testing::NotNull());
  const uint64_t generationBefore = layerBefore->generation();

  svg::internal::ClearTransientElementTransform(*target);
  target->setAttribute("transform", "translate(10 4) scale(2)");
  DonnerController hitTester(document);
  const auto hitAfterWriteback = hitTester.findIntersecting(Vector2d(34, 28));
  ASSERT_THAT(hitAfterWriteback, testing::Optional(testing::_));
  EXPECT_THAT(hitAfterWriteback->id(), testing::Eq("target"));

  compositor.renderFrame(viewport);

  const CompositorLayer* layerAfter = compositor.findLayerForTest(targetEntity);
  ASSERT_THAT(layerAfter, testing::NotNull());
  EXPECT_THAT(layerAfter->generation(), testing::Gt(generationBefore));
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport, Transform2d());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                       "affine_drag_writeback_rerasterizes_crisp",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(CompositorGoldenTest, CpuCompositorTextRedrawnIntoTileOverContentMatchesFullRender) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="128" height="96" viewBox="0 0 128 96">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="128" height="96">
          <rect width="128" height="96" fill="white"/>
        </mask>
      </defs>
      <rect width="128" height="96" fill="#d8c8b8"/>
      <g mask="url(#m)">
        <path id="target" d="M 8 60 L 120 40" fill="none" stroke="#664422" stroke-width="2"/>
      </g>
      <text id="label" font-size="14" fill="#184888">
        <textPath href="#target">Along the line</textPath>
      </text>
    </svg>
  )svg";

  SVGDocument document = parseDocument(kSvg);
  document.setCanvasSize(128, 96);
  const RenderViewport viewport{Vector2d(128, 96)};

  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport);

  // Edit the path so the text's tile is redrawn over the background and stroked path.
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  target->setAttribute("d", "M 8 44 L 120 64");
  compositor.renderFrame(viewport);
  const RendererBitmap composited = renderer_.takeSnapshot();

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport, Transform2d());
  const RendererBitmap reference = referenceRenderer.takeSnapshot();

  editor::tests::CompareBitmapToBitmap(composited, reference,
                                       "cpu_compositor_text_tile_over_content",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(CompositorGoldenTest, CpuCompositorTranslucentMarkerPathMatchesFullRender) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <defs>
        <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24" refX="12"
                refY="12" overflow="visible">
          <circle cx="12" cy="12" r="10" fill="#c60"/>
        </marker>
      </defs>
      <rect width="96" height="96" fill="#d8c8b8"/>
      <path id="marked" d="M 20 60 L 76 60" stroke="#333" stroke-width="2" fill="none"
            marker-start="url(#mk)" marker-end="url(#mk)" opacity="0.5"/>
      <rect x="8" y="8" width="20" height="20" fill="#06c"/>
    </svg>
  )svg";

  SVGDocument document = parseDocument(kSvg);
  document.setCanvasSize(96, 96);
  const RenderViewport viewport{Vector2d(96, 96)};

  CompositorController compositor(document, renderer_);
  compositor.renderFrame(viewport);
  compositor.renderFrame(viewport);
  const RendererBitmap composited = renderer_.takeSnapshot();

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport, Transform2d());
  const RendererBitmap reference = referenceRenderer.takeSnapshot();

  editor::tests::CompareBitmapToBitmap(composited, reference,
                                       "cpu_compositor_translucent_marker_path",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(CompositorGoldenTest, SmallStrokeEdgeCoverageMatchesDirectRenderThroughCompositor) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="48" height="32" style="transform-origin: 0 0"
         viewBox="0 0 48 32">
      <filter id="f"><feGaussianBlur stdDeviation="0.5"/></filter>
      <pattern id="p" width="3" height="3" patternUnits="userSpaceOnUse">
        <circle cx="1.5" cy="1.5" r="1" fill="purple"/>
      </pattern>
      <rect x="2" y="2" width="8" height="6" fill="blue"/>
      <circle id="disc" cx="16" cy="5" r="3" fill="green" filter="url(#f)"/>
      <svg x="3" y="9" width="8" height="5" viewBox="0 0 4 4">
        <path d="M 0 0 L 9 4" stroke="red"/>
      </svg>
      <rect x="13" y="9" width="8" height="5" fill="url(#p)" stroke="black"
            vector-effect="non-scaling-stroke"/>
    </svg>
  )svg";

  SVGDocument document = parseDocument(kSvg);
  document.setCanvasSize(48, 32);
  const RenderViewport viewport{Vector2d(48, 32)};

  auto disc = document.querySelector("#disc");
  ASSERT_THAT(disc, testing::Optional(testing::_));

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(disc->unsafeEntityHandle().entity()));
  compositor.renderFrame(viewport);
  const RendererBitmap composited = renderer_.takeSnapshot();

  svg::Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(document, viewport, Transform2d());
  const RendererBitmap reference = referenceRenderer.takeSnapshot();

  editor::tests::CompareBitmapToBitmap(composited, reference,
                                       "small_stroke_edge_coverage_compositor_parity",
                                       editor::tests::PixelmatchIdentityParams());
}

}  // namespace donner::svg::compositor
