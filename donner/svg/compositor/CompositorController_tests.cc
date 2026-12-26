#include "donner/svg/compositor/CompositorController.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/compositor/ComputedLayerAssignmentComponent.h"
#include "donner/svg/internal/TransientTransform.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/tests/MockRendererInterface.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

using ::testing::_;
using ::testing::AllOf;
using ::testing::AtLeast;
using ::testing::Contains;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Ge;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::Ne;
using ::testing::NiceMock;
using ::testing::SizeIs;

namespace donner::svg::compositor {

void PrintTo(StaticSpanMode mode, std::ostream* os) {
  switch (mode) {
    case StaticSpanMode::CachedTile: *os << "CachedTile"; return;
    case StaticSpanMode::Immediate: *os << "Immediate"; return;
  }
  *os << "StaticSpanMode(" << static_cast<int>(mode) << ")";
}

void PrintTo(const CompositorController::StaticSpanPlan& plan, std::ostream* os) {
  *os << "StaticSpanPlan{slotIndex=" << plan.slotIndex
      << ", mode=" << testing::PrintToString(plan.mode) << ", visible=" << plan.visible
      << ", expensive=" << plan.hasExpensiveEffect << ", drawOps=" << plan.estimatedDrawOps
      << ", pathVerbs=" << plan.estimatedPathVerbs
      << ", retainedBytes=" << plan.estimatedRetainedBytes
      << ", estimatedRasterizeMs=" << plan.estimatedRasterizeMs
      << ", measuredRasterizeMs=" << plan.measuredRasterizeMs
      << ", immediateBudgetMs=" << plan.immediateBudgetMs
      << ", staticImmediate=" << plan.staticHeuristicImmediate
      << ", dynamicImmediate=" << plan.dynamicHeuristicImmediate
      << ", demotedDynamicImmediate=" << plan.demotedDynamicImmediate
      << ", label=" << testing::PrintToString(plan.spanRangeLabel) << "}";
}

namespace {

using MockRendererInterface = tests::MockRendererInterface;
using StaticSpanPlan = CompositorController::StaticSpanPlan;

MATCHER(EstimatedRedrawCostNoMoreThanCacheOverhead, "") {
  *result_listener << "estimatedRedrawCost=" << arg.estimatedRedrawCost
                   << ", estimatedCacheOverheadCost=" << arg.estimatedCacheOverheadCost;
  return arg.estimatedRedrawCost <= arg.estimatedCacheOverheadCost;
}

MATCHER(EstimatedRasterizeWithinImmediateBudget, "") {
  *result_listener << "estimatedRasterizeMs=" << arg.estimatedRasterizeMs
                   << ", immediateBudgetMs=" << arg.immediateBudgetMs;
  return arg.estimatedRasterizeMs <= arg.immediateBudgetMs;
}

MATCHER(MeasuredRasterizeExceedsImmediateBudget, "") {
  *result_listener << "measuredRasterizeMs=" << arg.measuredRasterizeMs
                   << ", immediateBudgetMs=" << arg.immediateBudgetMs;
  return arg.measuredRasterizeMs > arg.immediateBudgetMs;
}

template <typename... Matchers>
auto StaticSpanPlanAtSlot(size_t slotIndex, Matchers... matchers) {
  return ::testing::AllOf(::testing::Field("slotIndex", &StaticSpanPlan::slotIndex, slotIndex),
                          matchers...);
}

class FakeTextureSnapshot : public RendererTextureSnapshot {
public:
  explicit FakeTextureSnapshot(Vector2i dimensions) : dimensions_(dimensions) {}

  [[nodiscard]] RendererTextureSnapshotBackend backend() const override {
    return RendererTextureSnapshotBackend::Geode;
  }
  [[nodiscard]] Vector2i dimensions() const override { return dimensions_; }
  [[nodiscard]] AlphaType alphaType() const override { return AlphaType::Premultiplied; }

private:
  Vector2i dimensions_;
};

class StyleAdmissionResourceLoader : public ResourceLoaderInterface {
public:
  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    if (url != "external.svg" && url != "tile.svg") {
      return ResourceLoaderError::NotFound;
    }
    static constexpr std::string_view kExternalDocument =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"2\" height=\"2\">"
        "<use href=\"tile.svg#tile\" fill=\"blue\"/></svg>";
    static constexpr std::string_view kTileDocument =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"2\" height=\"2\">"
        "<rect id=\"tile\" width=\"2\" height=\"2\"/></svg>";
    const std::string_view source = url == "external.svg" ? kExternalDocument : kTileDocument;
    return std::vector<uint8_t>(source.begin(), source.end());
  }
};

SVGDocument MakeStyleAdmissionDocument() {
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="2">
    <defs><filter id="f" x="0" y="0" width="1" height="1">
      <feImage href="external.svg"/>
    </filter></defs>)svg";
  for (int group = 0; group < 3; ++group) {
    source += "<g id='group" + std::to_string(group) + "' opacity='0.5'>";
    for (int i = 0; i < 16; ++i) {
      source += "<rect x='" + std::to_string((group * 16 + i) * 2) +
                "' width='2' height='2' filter='url(#f)'/>";
    }
    source += "</g>";
  }
  source += "</svg>";
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<StyleAdmissionResourceLoader>();
  settings.svgParseCallback = [](const std::vector<uint8_t>& bytes,
                                 ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    SVGDocument::Settings nested;
    nested.resourceLoader = std::make_unique<StyleAdmissionResourceLoader>();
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

std::unique_ptr<NiceMock<MockRendererInterface>> MakeStyleAdmissionRenderer(int& blueDraws) {
  auto renderer = std::make_unique<NiceMock<MockRendererInterface>>();
  ON_CALL(*renderer, takeSnapshot()).WillByDefault(MockRendererInterface::makeDummyBitmap);
  ON_CALL(*renderer, createOffscreenInstance()).WillByDefault([&blueDraws]() {
    return MakeStyleAdmissionRenderer(blueDraws);
  });
  auto currentPaintIsBlue = std::make_shared<bool>(false);
  ON_CALL(*renderer, setPaint(_)).WillByDefault([currentPaintIsBlue](const PaintParams& paint) {
    const auto* solid = std::get_if<PaintServer::Solid>(&paint.fill);
    *currentPaintIsBlue =
        solid && solid->color.resolve(css::RGBA(0, 0, 0, 255), 1.0f) == css::RGBA(0, 0, 255, 255);
  });
  ON_CALL(*renderer, drawPath(_, _))
      .WillByDefault([currentPaintIsBlue, &blueDraws](const PathShape&, const StrokeParams&) {
        if (*currentPaintIsBlue) {
          ++blueDraws;
        }
      });
  return renderer;
}

class CompositorStyleAdmissionTest : public testing::TestWithParam<bool> {};

TEST_P(CompositorStyleAdmissionTest, DirtyTilesAndSegmentsShareFrameAllowance) {
  SVGDocument document = MakeStyleAdmissionDocument();
  int blueDraws = 0;
  auto renderer = MakeStyleAdmissionRenderer(blueDraws);
  components::StyleResourceBudget::Limits limits;
  limits.ruleElementMatches = 32;
  auto work = std::make_shared<components::StyleResourceBudget>(limits);
  CompositorConfig config;
  config.complexityBucketing = false;
  config.mandatoryHintScope = MandatoryHintScope::FilterOnly;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, *renderer, config, work);
  for (int group = 0; group < 3; ++group) {
    if (GetParam() || group == 1) {
      auto element = document.querySelector("#group" + std::to_string(group));
      ASSERT_TRUE(element.has_value());
      ASSERT_TRUE(compositor.promoteEntity(element->unsafeEntityHandle().entity()));
    }
  }
  compositor.renderFrame(RenderViewport{Vector2i(96, 2)});
  EXPECT_GE(compositor.lastRenderFrameStats().cachedTileCount, 3);
  EXPECT_GT(blueDraws, 0) << "actual nested external-use traversal must be reached";
  EXPECT_LE(blueDraws, 32) << "each admitted external-use scope charges at least one entity";
  EXPECT_TRUE(work->rejected());

  blueDraws = 0;
  compositor.renderFrame(RenderViewport{Vector2i(192, 4)});
  EXPECT_GE(compositor.lastRenderFrameStats().cachedTileCount, 3);
  EXPECT_GT(blueDraws, 0) << "a new owner frame must replenish the exhausted allowance";
  EXPECT_LE(blueDraws, 32);
  EXPECT_TRUE(work->rejected());
}

TEST(CompositorStyleWarmupTest, DeferredWarmupHasOneIndependentAllowance) {
  SVGDocument document = MakeStyleAdmissionDocument();
  int blueDrawCommands = 0;
  auto renderer = MakeStyleAdmissionRenderer(blueDrawCommands);
  components::StyleResourceBudget::Limits limits;
  limits.ruleElementMatches = 32;
  auto work = std::make_shared<components::StyleResourceBudget>(limits);
  CompositorConfig config;
  config.complexityBucketing = false;
  config.mandatoryHintScope = MandatoryHintScope::FilterOnly;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  config.deferFirstFrameWarmup = true;
  CompositorController compositor(document, *renderer, config, work);

  compositor.renderFrame(RenderViewport{Vector2i(96, 2)});
  ASSERT_TRUE(compositor.hasPendingFirstFrameWarmup());
  EXPECT_GT(blueDrawCommands, 0) << "the flat first draw must traverse external uses";
  EXPECT_LE(blueDrawCommands, 32);
  EXPECT_TRUE(work->rejected());
  const bool rejectedBeforeCancellation = work->rejected();

  blueDrawCommands = 0;
  CancellationToken cancelled;
  cancelled.cancel();
  EXPECT_FALSE(compositor.warmPendingFirstFrameCaches(cancelled));
  EXPECT_EQ(blueDrawCommands, 0);
  EXPECT_EQ(work->rejected(), rejectedBeforeCancellation)
      << "early cancellation must not begin another work invocation";
  ASSERT_TRUE(compositor.hasPendingFirstFrameWarmup());

  CancellationToken active;
  EXPECT_TRUE(compositor.warmPendingFirstFrameCaches(active));
  EXPECT_GT(blueDrawCommands, 0)
      << "the deferred invocation must replenish the prior flat draw's allowance";
  EXPECT_LE(blueDrawCommands, 32);
  EXPECT_TRUE(work->rejected());
  EXPECT_FALSE(compositor.hasPendingFirstFrameWarmup());
}

INSTANTIATE_TEST_SUITE_P(RasterPaths, CompositorStyleAdmissionTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "PromotedLayers" : "LayersAndStaticSegments";
                         });

}  // namespace

class CompositorControllerTest : public ::testing::Test {
protected:
  SVGDocument makeDocument(std::string_view svg, Vector2i size = kTestSvgDefaultSize) {
    return instantiateSubtree(svg, parser::SVGParser::Options(), size);
  }

  void configureMockForCaching(
      std::chrono::milliseconds snapshotDelay = std::chrono::milliseconds(0)) {
    const auto makeBitmap = [snapshotDelay]() {
      if (snapshotDelay.count() > 0) {
        std::this_thread::sleep_for(snapshotDelay);
      }
      return MockRendererInterface::makeDummyBitmap();
    };
    ON_CALL(renderer_, takeSnapshot()).WillByDefault(makeBitmap);
    ON_CALL(renderer_, createOffscreenInstance()).WillByDefault([makeBitmap]() {
      auto offscreen = std::make_unique<NiceMock<MockRendererInterface>>();
      ON_CALL(*offscreen, takeSnapshot()).WillByDefault(makeBitmap);
      ON_CALL(*offscreen, createOffscreenInstance()).WillByDefault([]() { return nullptr; });
      return offscreen;
    });
  }

  void configureMockForTextureCaching() {
    ON_CALL(renderer_, requiresTextureSnapshotPresentation())
        .WillByDefault(::testing::Return(true));
    ON_CALL(renderer_, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(true));
    ON_CALL(renderer_, createOffscreenInstance()).WillByDefault([]() {
      auto offscreen = std::make_unique<NiceMock<MockRendererInterface>>();
      ON_CALL(*offscreen, requiresTextureSnapshotPresentation())
          .WillByDefault(::testing::Return(true));
      ON_CALL(*offscreen, takeTextureSnapshot()).WillByDefault([]() {
        return std::make_shared<FakeTextureSnapshot>(Vector2i(32, 32));
      });
      ON_CALL(*offscreen, createOffscreenInstance()).WillByDefault([]() { return nullptr; });
      return offscreen;
    });
  }

  NiceMock<MockRendererInterface> renderer_;
};

TEST_F(CompositorControllerTest, ConstructsWithDocumentAndRenderer) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="10" height="10" fill="red" />
  )svg");

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.layerCount(), 0u);
  EXPECT_EQ(compositor.totalBitmapMemory(), 0u);
}

TEST_F(CompositorControllerTest, GeometryDebugForcesFlatRootPresentation) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorConfig config;
  config.deferFirstFrameWarmup = true;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  ASSERT_EQ(compositor.layerCount(), 1u);

  ON_CALL(renderer_, debugGeometryOverlay()).WillByDefault(::testing::Return(true));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto state = compositor.snapshotState();
  EXPECT_EQ(state.activeHintsCount, 0u);
  EXPECT_EQ(state.layerCount, 0u);
  EXPECT_FALSE(state.splitPathActive);
  EXPECT_FALSE(compositor.hasPendingFirstFrameWarmup());
  EXPECT_TRUE(compositor.snapshotTilesForUpload().empty())
      << "Geometry debug frames must be presented from the flat root target";
}

TEST_F(CompositorControllerTest, GeometryDebugFlatRenderStopsBeforeTraversalWhenCancelled) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="10" height="10" fill="red" />
  )svg");
  ON_CALL(renderer_, debugGeometryOverlay()).WillByDefault(::testing::Return(true));
  CompositorController compositor(document, renderer_);

  CancellationToken token;
  token.cancel();
  EXPECT_CALL(renderer_, beginFrame(_)).Times(0);
  EXPECT_FALSE(compositor.renderFrame(RenderViewport{kTestSvgDefaultSize}, token));
  EXPECT_FALSE(compositor.hasPendingFirstFrameWarmup());
}

TEST_F(CompositorControllerTest, GeometryDebugOverlayClearsPendingIdEdits) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  document.querySelector("#target")->setId("renamed");
  const auto& renderState = document.unsafeRegistry().ctx().get<components::RenderTreeState>();
  ASSERT_TRUE(renderState.hasChangedIds());

  ON_CALL(renderer_, debugGeometryOverlay()).WillByDefault(::testing::Return(true));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_FALSE(renderState.hasChangedIds())
      << "debugGeometryOverlay() early return must clear pending id edits";
  EXPECT_TRUE(renderState.changedIds.empty());
  EXPECT_TRUE(renderState.changedIdEntities.empty());
}

TEST_F(CompositorControllerTest, ConcurrentFlatDrawCancelsBetweenEntitiesAndRedraws) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="10" height="10" fill="red"/>
    <rect x="12" width="10" height="10" fill="blue"/>
    <rect x="24" width="10" height="10" fill="green"/>
  )svg");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  DocumentWriteAccess access = document.writeAccess();
  CompositorConfig config;
  config.complexityBucketing = false;
  config.deferFirstFrameWarmup = true;
  CompositorController compositor(document, renderer_, config);
  CancellationToken token;
  EXPECT_CALL(renderer_, drawPath(_, _)).Times(1).WillOnce([&](const auto&, const auto&) {
    token.cancel();
  });
  EXPECT_FALSE(compositor.renderFrame(RenderViewport{kTestSvgDefaultSize}, token));
  EXPECT_FALSE(compositor.hasPendingFirstFrameWarmup());
  testing::Mock::VerifyAndClearExpectations(&renderer_);

  token.reset();
  EXPECT_CALL(renderer_, drawPath(_, _)).Times(3);
  EXPECT_TRUE(compositor.renderFrame(RenderViewport{kTestSvgDefaultSize}, token));
  EXPECT_TRUE(compositor.hasPendingFirstFrameWarmup());
}

TEST_F(CompositorControllerTest, ConcurrentLastLayerRemovalPreservesLiveTextIdentity) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="blur"><feGaussianBlur stdDeviation="1"/></filter></defs>
    <g id="group" filter="url(#blur)"><rect width="10" height="10"/></g>
    <text id="label" x="0" y="20">Retained</text>
  )svg");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  DocumentWriteAccess access = document.writeAccess();
  auto group = document.querySelector("#group");
  const auto label = document.querySelector("#label");
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(label.has_value());
  CompositorConfig config;
  config.complexityBucketing = false;
  config.deferFirstFrameWarmup = true;
  CompositorController compositor(document, renderer_, config);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_EQ(compositor.layerCount(), 1u);
  group->setAttribute("filter", "none");
  document.setTime(0.5);
  EXPECT_CALL(
      renderer_,
      drawText(_, _, Field(&TextParams::textRootEntity, label->unsafeEntityHandle().entity())))
      .Times(1);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_EQ(compositor.layerCount(), 0u);
  EXPECT_FALSE(compositor.hasPendingFirstFrameWarmup())
      << "The post-prepare empty-layer branch does not rediscover layers";
}

TEST_F(CompositorControllerTest, PromoteEntitySucceeds) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_TRUE(compositor.promoteEntity(entity));
  EXPECT_TRUE(compositor.isPromoted(entity));
  EXPECT_EQ(compositor.layerCount(), 1u);
}

TEST_F(CompositorControllerTest, PromoteSameEntityTwiceSucceeds) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_TRUE(compositor.promoteEntity(entity));
  EXPECT_TRUE(compositor.promoteEntity(entity));  // Idempotent.
  EXPECT_EQ(compositor.layerCount(), 1u);
}

TEST_F(CompositorControllerTest, PromoteSameEntityWithInteractionGateDisabledStaysExplicit) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorConfig config;
  config.autoPromoteInteractions = false;
  CompositorController compositor(document, renderer_, config);

  EXPECT_TRUE(compositor.promoteEntity(entity, InteractionHint::Selection));
  EXPECT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));
  EXPECT_TRUE(compositor.isPromoted(entity));
  EXPECT_EQ(compositor.layerCount(), 1u);
}

TEST_F(CompositorControllerTest, PromoteRootAfterSourceElementBecomesTextUsesCurrentTree) {
  SVGDocument document = makeDocument(R"svg(
  <rect id="first" width="10" height="10"/>
  <ellipse id="last" cx="20" cy="20" rx="5" ry="5"/>
)svg");
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(RenderViewport{Vector2i(100, 100)});
  const std::string source(document.source());
  const std::size_t offset = source.find("  <ellipse");
  ASSERT_THAT(offset, testing::Ne(std::string::npos));
  const auto edit = document.applySourceEdit(xml::XMLEditIntent{
      .range =
          SourceRange{FileOffset::Offset(offset), FileOffset::Offset(source.find("\n", offset))},
      .replacement = "x",
      .sourceVersion = document.sourceVersion()});
  ASSERT_THAT(edit.applied, testing::IsTrue());
  ASSERT_THAT(edit.diagnostic, testing::Eq(std::nullopt));
  ASSERT_THAT(document.querySelector("#last"), testing::Eq(std::nullopt));
  const Entity root = document.svgElement().unsafeEntityHandle().entity();
  EXPECT_THAT(compositor.promoteEntity(root).owningTilesRequired(), testing::IsTrue());
  compositor.renderFrame(RenderViewport{Vector2i(100, 100)});
  EXPECT_THAT(compositor.promoteEntity(root).promotedLayer(), testing::IsTrue());
  compositor.renderFrame(RenderViewport{Vector2i(100, 100)});
  EXPECT_THAT(document.querySelector("#first"), testing::Optional(testing::_));
}

TEST_F(CompositorControllerTest, PromoteInvalidEntityFails) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="10" height="10" fill="red" />
  )svg");

  CompositorController compositor(document, renderer_);
  const auto result = compositor.promoteEntity(entt::null);
  EXPECT_EQ(result, CompositorController::PromoteResult::InvalidEntity);
  EXPECT_FALSE(result.promotedLayer());
  EXPECT_FALSE(result.owningTilesRequired());
  EXPECT_EQ(compositor.layerCount(), 0u);
  EXPECT_FALSE(compositor.isPromoted(entt::null));
  EXPECT_TRUE(compositor.layerComposeOffset(entt::null).isIdentity());
  EXPECT_EQ(compositor.fallbackReasonsOf(entt::null), FallbackReason::None);
  EXPECT_TRUE(compositor.layerBitmapOf(entt::null).empty());
  EXPECT_EQ(compositor.layerCanvasOffsetOf(entt::null), Vector2d::Zero());

  const auto state = compositor.snapshotState();
  EXPECT_EQ(state.lastPromoteRefusalReason,
            CompositorController::PromoteRefusalReason::InvalidEntity);
  EXPECT_TRUE(state.lastPromoteRefusalEntity == entt::null);
}

TEST_F(CompositorControllerTest, PromoteLiveNonElementFails) {
  SVGDocument document = makeDocument(R"svg(<rect width="10" height="10"/>)svg");
  const Entity nonElement = document.registry().create();
  CompositorController compositor(document, renderer_);
  EXPECT_THAT(compositor.promoteEntity(nonElement),
              testing::Eq(CompositorController::PromoteResult::InvalidEntity));
  EXPECT_THAT(compositor.layerCount(), testing::Eq(0u));
}

TEST_F(CompositorControllerTest, DemoteRemovesLayer) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_TRUE(compositor.promoteEntity(entity));
  EXPECT_EQ(compositor.layerCount(), 1u);

  compositor.demoteEntity(entity);
  // Demote is queued; layer + hint linger until the hysteresis
  // window expires. Flush immediately so we can assert the
  // committed-demote state here.
  compositor.flushPendingDemotionsForTesting();
  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_EQ(compositor.layerCount(), 0u);
}

// Layer-set hysteresis. `demoteEntity` queues the
// demotion for `kDemotionHysteresisFrames` and only fires after the
// counter expires. A `promoteEntity` for the same entity inside the
// window cancels the queued demotion and reuses the cached layer
// (no `resyncSegmentsToLayerSet` rebuild).
TEST_F(CompositorControllerTest, M9DemoteIsLazyWithinHysteresisWindow) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  ASSERT_EQ(compositor.layerCount(), 1u);

  compositor.demoteEntity(entity);
  // The hysteresis hasn't expired - the layer + hint linger so the
  // editor's GL textures stay live and a re-promote can short-circuit.
  EXPECT_EQ(compositor.layerCount(), 1u);
  EXPECT_TRUE(compositor.isPromoted(entity));
}

TEST_F(CompositorControllerTest, RetainedCpuBitmapsCountAgainstTheHeapBitmapBudget) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="first" width="10" height="10" fill="red" />
    <rect id="second" x="20" width="10" height="10" fill="blue" />
  )svg");

  configureMockForCaching();
  auto first = document.querySelector("#first");
  auto second = document.querySelector("#second");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());

  CompositorConfig config;
  config.heapBitmapBudgetBytes = 1u;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(
      compositor.promoteEntity(first->unsafeEntityHandle().entity(), InteractionHint::Selection));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const CompositorController::BitmapMemoryBreakdown retained = compositor.bitmapMemoryBreakdown();
  ASSERT_GT(retained.segmentBitmapBytes + retained.layerBitmapBytes, 0u);
  ASSERT_LT(compositor.totalBitmapMemory(), EffectiveCompositorMemoryBudget());
  EXPECT_EQ(
      compositor.promoteEntity(second->unsafeEntityHandle().entity(), InteractionHint::Selection),
      CompositorController::PromoteResult::MemoryLimit)
      << "Retained CPU bitmaps at the heap bitmap budget must refuse a new promotion";
}

TEST_F(CompositorControllerTest, M9RepromoteSameEntityCancelsPendingDemote) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::Selection));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_EQ(compositor.layerCount(), 1u);
  const uint64_t generationAfterFirstRender =
      compositor.snapshotLayerInspectorRows().front().generation;

  // Demote → re-promote with a different kind, mirroring the editor's
  // selection → drag transition. With the hysteresis fast path the layer is
  // preserved and its cached bitmap reused (generation does NOT
  // bump).
  compositor.demoteEntity(entity);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));
  ASSERT_TRUE(compositor.isPromoted(entity));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const uint64_t generationAfterRepromote =
      compositor.snapshotLayerInspectorRows().front().generation;
  EXPECT_EQ(generationAfterRepromote, generationAfterFirstRender)
      << "M9 fast path should reuse the cached bitmap - re-rasterizing on every "
         "click-deselect-click is exactly the work the hysteresis prevents.";
}

TEST_F(CompositorControllerTest, M9DemoteFiresAfterHysteresisExpires) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  ASSERT_EQ(compositor.layerCount(), 1u);

  compositor.demoteEntity(entity);
  EXPECT_EQ(compositor.layerCount(), 1u);

  // Render `kDemotionHysteresisFrames` frames - each call ages the
  // counter by one. The last call should expire the queue and run
  // the deferred resolver/reconcile that actually drops the layer.
  for (uint32_t i = 0; i < CompositorController::kDemotionHysteresisFrames + 1; ++i) {
    compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  }

  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_EQ(compositor.layerCount(), 0u);
}

// Pending-demote entries must NOT make
// `hasSplitStaticLayers()` return false during the hysteresis window.
// `skipMainCompose` gates on `hasSplitStaticLayers()`; if it returns
// false, `composeLayers` runs every fast-path drag frame, doing 2N+1
// canvas-scale bitmap blits per render. Operator observation on a
// selection-change drag at high zoom: "fast path counter increments
// but framerate stays low, scales worse with zoom".
TEST_F(CompositorControllerTest, M9PendingDemoteKeepsHasSplitStaticLayersTrue) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" y="0" width="10" height="10" fill="red" />
    <rect id="b" x="20" y="0" width="10" height="10" fill="blue" />
  )svg");

  configureMockForCaching();
  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  const Entity entityA = a->unsafeEntityHandle().entity();
  const Entity entityB = b->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entityA));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_TRUE(compositor.hasSplitStaticLayers())
      << "Sanity: single live promote should engage split-static-layers.";

  compositor.demoteEntity(entityA);
  ASSERT_TRUE(compositor.promoteEntity(entityB));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  // The live drag-target is B; A is pending-demote. Without this fix,
  // activeHints_.size() == 2 made hasSplitStaticLayers() return false
  // for the whole hysteresis window, disabling `skipMainCompose`.
  EXPECT_TRUE(compositor.hasSplitStaticLayers())
      << "Pending-demote A must not mask the live promote B from "
         "hasSplitStaticLayers() - would otherwise force composeLayers "
         "to run every fast-path drag frame.";
}

TEST_F(CompositorControllerTest, TileOnlySelectionSkipsMainComposeAfterViewportChange) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="64" height="64" fill="white" />
    <rect id="selected" x="20" y="20" width="24" height="24" fill="red" />
  )svg",
                                      Vector2i(64, 64));
  configureMockForCaching();
  auto selected = document.querySelector("#selected");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  const Entity entity = selected->unsafeEntityHandle().entity();
  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::Selection));
  compositor.setSkipMainComposeDuringSplit(true);
  EXPECT_CALL(renderer_, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer_, endFrame()).Times(1);
  compositor.renderFrame(RenderViewport{Vector2d(64.0, 64.0)});
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(&renderer_));
  ASSERT_TRUE(compositor.hasSplitStaticLayers());

  EXPECT_CALL(renderer_, beginFrame(_)).Times(0);
  EXPECT_CALL(renderer_, endFrame()).Times(0);
  compositor.renderFrame(RenderViewport{Vector2d(96.0, 96.0)});
  EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 0);
}

TEST_F(CompositorControllerTest, PixelIdentityVerificationRequiresMainComposeForTileOnlySelection) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="64" height="64" fill="white" />
    <rect id="selected" x="20" y="20" width="24" height="24" fill="red" />
  )svg",
                                      Vector2i(64, 64));
  configureMockForCaching();
  auto selected = document.querySelector("#selected");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  CompositorConfig config;
  config.verifyPixelIdentity = true;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(selected->unsafeEntityHandle().entity(),
                                       InteractionHint::Selection));
  compositor.setSkipMainComposeDuringSplit(true);
  compositor.renderFrame(RenderViewport{Vector2d(64.0, 64.0)});
  compositor.renderFrame(RenderViewport{Vector2d(96.0, 96.0)});
  EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 1);
}

/// Document with a masked group, whose child `#target` drags inside the group's tile, and plain
/// siblings `#other` and `#other2`.
constexpr std::string_view kOwningTilesDragSvg = R"svg(
    <defs>
      <mask id="m"><rect width="64" height="64" fill="white" /></mask>
    </defs>
    <rect width="64" height="64" fill="white" />
    <g mask="url(#m)">
      <rect x="4" y="4" width="40" height="40" fill="blue" />
      <rect id="target" x="8" y="8" width="16" height="16" fill="red" />
    </g>
    <rect id="other" x="48" y="48" width="8" height="8" fill="green" />
    <rect id="other2" x="48" y="4" width="8" height="8" fill="purple" />
  )svg";

/// Starts an owning-tiles drag of `#target` with tile-only presentation requested, and renders
/// one held move so the next frame's main compose depends only on what the test does next.
void StartOwningTilesDrag(CompositorController& compositor, SVGDocument& document,
                          const RenderViewport& viewport) {
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const Entity entity = target->unsafeEntityHandle().entity();
  compositor.setSkipMainComposeDuringSplit(true);
  compositor.renderFrame(viewport);
  ASSERT_EQ(compositor.promoteEntity(entity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
  compositor.renderFrame(viewport);
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  ASSERT_EQ(compositor.promoteEntity(entity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  ASSERT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 0)
      << "premise: a held owning-tiles move is presented from tiles alone";
}

TEST_F(CompositorControllerTest, OwningTilesDragComposesWhenItsTileSetIsIncomplete) {
  SVGDocument document = makeDocument(kOwningTilesDragSvg, Vector2i(64, 64));
  auto failSnapshots = std::make_shared<bool>(false);
  const auto makeBitmap = [failSnapshots]() {
    return *failSnapshots ? RendererBitmap{} : MockRendererInterface::makeDummyBitmap();
  };
  ON_CALL(renderer_, takeSnapshot()).WillByDefault(makeBitmap);
  ON_CALL(renderer_, createOffscreenInstance()).WillByDefault([makeBitmap]() {
    auto offscreen = std::make_unique<NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, takeSnapshot()).WillByDefault(makeBitmap);
    ON_CALL(*offscreen, createOffscreenInstance()).WillByDefault([]() { return nullptr; });
    return offscreen;
  });
  const RenderViewport viewport{Vector2d(64.0, 64.0)};
  CompositorController compositor(document, renderer_);
  StartOwningTilesDrag(compositor, document, viewport);
  if (testing::Test::HasFatalFailure()) {
    return;
  }

  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  *failSnapshots = true;
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8.0, 0.0)));
  const Entity entity = target->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(entity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
  compositor.renderFrame(viewport);
  ASSERT_FALSE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 1)
      << "tiles that cannot present the frame must not stand in for the composed one";
}

TEST_F(CompositorControllerTest, SelectionRefusedBeforeClassificationEndsOwningTilesDrag) {
  SVGDocument document = makeDocument(kOwningTilesDragSvg, Vector2i(64, 64));
  configureMockForCaching();
  const RenderViewport viewport{Vector2d(64.0, 64.0)};
  CompositorController compositor(document, renderer_);
  StartOwningTilesDrag(compositor, document, viewport);
  if (testing::Test::HasFatalFailure()) {
    return;
  }

  // The pending style write refuses the request before it is classified.
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  target->setAttribute("fill", "green");
  ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::OwningTilesRequired);
  EXPECT_FALSE(compositor.owningTilesDragCovers({targetEntity}))
      << "the selection request ends the drag before its refusal";
  compositor.renderFrame(viewport);
  EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 1)
      << "the first frame after the drag composes the main frame";
}

TEST_F(CompositorControllerTest, DragOfAnotherEntityEndsOwningTilesDrag) {
  SVGDocument document = makeDocument(kOwningTilesDragSvg, Vector2i(64, 64));
  configureMockForCaching();
  const RenderViewport viewport{Vector2d(64.0, 64.0)};
  CompositorController compositor(document, renderer_);
  StartOwningTilesDrag(compositor, document, viewport);
  if (testing::Test::HasFatalFailure()) {
    return;
  }

  // The other entity's request is refused before it is classified, so no layer of its own
  // provides a split, and the earlier drag's target must not keep the frame tile-only.
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  auto other = document.querySelector("#other");
  ASSERT_THAT(other, testing::Optional(testing::_));
  other->setAttribute("fill", "orange");
  ASSERT_FALSE(
      compositor.promoteEntity(other->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag)
          .promotedLayer());
  EXPECT_FALSE(compositor.owningTilesDragCovers({targetEntity}))
      << "an active drag of another entity ends the drag before its refusal";
  compositor.renderFrame(viewport);
  EXPECT_FALSE(compositor.hasSplitStaticLayers());
  EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 1);
}

TEST_F(CompositorControllerTest, SelectionAfterOwningTilesDragComposesWithoutASplit) {
  SVGDocument document = makeDocument(kOwningTilesDragSvg, Vector2i(64, 64));
  configureMockForCaching();
  const RenderViewport viewport{Vector2d(64.0, 64.0)};
  CompositorController compositor(document, renderer_);
  StartOwningTilesDrag(compositor, document, viewport);
  if (testing::Test::HasFatalFailure()) {
    return;
  }

  // A selection of other entities leaves the earlier drag's target in place, but no active drag
  // continues it, so only a split may keep the frame tile-only, and two layers are not a split.
  for (const std::string_view id : {"#other", "#other2"}) {
    auto element = document.querySelector(id);
    ASSERT_THAT(element, testing::Optional(testing::_)) << id;
    ASSERT_TRUE(
        compositor.promoteEntity(element->unsafeEntityHandle().entity(), InteractionHint::Selection)
            .promotedLayer())
        << id;
  }
  compositor.renderFrame(viewport);
  ASSERT_FALSE(compositor.hasSplitStaticLayers());
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 1)
      << "a frame with no held drag and no split composes the main frame";
}

TEST_F(CompositorControllerTest, PixelIdentityVerificationRequiresMainComposeForOwningTilesDrag) {
  SVGDocument document = makeDocument(kOwningTilesDragSvg, Vector2i(64, 64));
  configureMockForCaching();
  const RenderViewport viewport{Vector2d(64.0, 64.0)};
  CompositorConfig config;
  config.verifyPixelIdentity = true;
  CompositorController compositor(document, renderer_, config);
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const Entity entity = target->unsafeEntityHandle().entity();
  compositor.setSkipMainComposeDuringSplit(true);
  compositor.renderFrame(viewport);
  ASSERT_EQ(compositor.promoteEntity(entity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
  compositor.renderFrame(viewport);
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  ASSERT_EQ(compositor.promoteEntity(entity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
  compositor.renderFrame(viewport);
  EXPECT_EQ(compositor.lastRenderFrameStats().mainComposeCount, 1);
}

TEST_F(CompositorControllerTest, TextureBackedFlatComposeTranslatesReusedImmediateDragLayer) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="100" height="100" fill="white" />
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");

  configureMockForTextureCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();
  const RenderViewport viewport{kTestSvgDefaultSize};

  CompositorConfig config;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));
  compositor.renderFrame(viewport);
  const auto warmTiles =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
  const auto targetTile = std::ranges::find(warmTiles, entity, &CompositorTile::layerEntity);
  ASSERT_NE(targetTile, warmTiles.end());
  ASSERT_TRUE(targetTile->immediate);

  // An immediate drag layer reuses its retained payload while the DOM translation changes. The
  // flat direct-surface compose must therefore blit that payload with canvasFromBitmap instead of
  // direct-drawing the range as if the cached transform were still identity.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(5.0, 0.0)));
  EXPECT_CALL(renderer_,
              drawTextureSnapshot(::testing::_, ::testing::_, ::testing::_, ::testing::_))
      .Times(2);
  compositor.renderFrame(viewport);
}

// Pending-demote entries must NOT keep
// the live drag-target tile from being flagged `isDragTarget`. Before
// this fix, the `activeHints_.size() == 1` check in `renderFrame`'s
// `splitStaticLayersEntity_` setter saw `{old-pending-demote, new-
// drag-target}.size() == 2` during the hysteresis window and fell to
// `entt::null` - the worker's tile snapshot stopped emitting a
// dragTranslationDoc for the live target, and the editor blitted the
// content at the pre-drag position while the overlay (driven by the
// live DOM) moved with the cursor. Symptom: ~5-7s of "content stays
// put while overlay tracks the cursor" until the hysteresis expires.
TEST_F(CompositorControllerTest, M9PendingDemoteDoesNotMaskLiveDragTarget) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" y="0" width="10" height="10" fill="red" />
    <rect id="b" x="20" y="0" width="10" height="10" fill="blue" />
  )svg");

  configureMockForCaching();
  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  const Entity entityA = a->unsafeEntityHandle().entity();
  const Entity entityB = b->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entityA));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  // Editor switches drag-target: demote A (queued by hysteresis), promote B.
  // activeHints_ now contains both A (pending) and B (live).
  compositor.demoteEntity(entityA);
  ASSERT_TRUE(compositor.promoteEntity(entityB));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  // The live drag-target tile (B) must be flagged `isDragTarget` so
  // the worker's `dragTranslationDoc` extraction propagates B's
  // `canvasFromBitmap` translation into the editor blit. Without
  // this guard the `activeHints_.size() == 1` check would
  // count 2 hints and fall back to `entt::null` for the duration of
  // the hysteresis window.
  const auto tiles = compositor.snapshotTilesForUpload();
  bool sawLiveDragTarget = false;
  for (const auto& tile : tiles) {
    if (tile.layerEntity == entityB) {
      EXPECT_TRUE(tile.isDragTarget) << "live drag-target tile must be flagged isDragTarget";
      sawLiveDragTarget = true;
    } else if (tile.layerEntity == entityA) {
      EXPECT_FALSE(tile.isDragTarget) << "pending-demote tile must NOT be flagged isDragTarget";
    }
  }
  EXPECT_TRUE(sawLiveDragTarget);
}

TEST_F(CompositorControllerTest, M9FlushPendingDemotionsForTestingFiresImmediately) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  compositor.demoteEntity(entity);
  ASSERT_EQ(compositor.layerCount(), 1u);

  compositor.flushPendingDemotionsForTesting();
  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_EQ(compositor.layerCount(), 0u);
}

TEST_F(CompositorControllerTest, DemoteNonPromotedEntityIsNoOp) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  compositor.demoteEntity(entity);  // No-op, should not crash.
  EXPECT_EQ(compositor.layerCount(), 0u);
}

TEST_F(CompositorControllerTest, DemoteDetachedPromotedEntityClearsInteractionHint) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  ASSERT_TRUE(compositor.isPromoted(entity));

  target->remove();
  compositor.demoteEntity(entity);

  EXPECT_FALSE(compositor.isPromoted(entity));
  const auto state = compositor.snapshotState();
  EXPECT_EQ(state.activeHintsCount, 0u);
  EXPECT_TRUE(state.splitStaticLayersEntity == entt::null);
}

TEST_F(CompositorControllerTest, ComputedLayerAssignmentAttachedOnPromote) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();
  Registry& registry = document.registry();

  CompositorController compositor(document, renderer_);
  EXPECT_FALSE(registry.all_of<ComputedLayerAssignmentComponent>(entity));

  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);
  EXPECT_TRUE(registry.all_of<ComputedLayerAssignmentComponent>(entity));
  EXPECT_NE(registry.get<ComputedLayerAssignmentComponent>(entity).layerId, 0u);

  compositor.demoteEntity(entity);
  // Flush the hysteresis queue so the assignment teardown
  // happens before we check.
  compositor.flushPendingDemotionsForTesting();
  EXPECT_FALSE(registry.all_of<ComputedLayerAssignmentComponent>(entity));
}

TEST_F(CompositorControllerTest, LayerLimitEnforced) {
  // Create a document with many elements.
  std::string svgContent;
  for (int i = 0; i < kMaxCompositorLayers + 5; ++i) {
    svgContent += "<rect id=\"r" + std::to_string(i) + "\" x=\"" + std::to_string(i) +
                  "\" width=\"1\" "
                  "height=\"1\" fill=\"red\" />\n";
  }

  SVGDocument document = makeDocument(svgContent, Vector2i(200, 200));
  CompositorController compositor(document, renderer_);

  // Promote up to the limit.
  for (int i = 0; i < kMaxCompositorLayers; ++i) {
    auto elem = document.querySelector("#r" + std::to_string(i));
    ASSERT_TRUE(elem.has_value()) << "Element r" << i << " not found";
    EXPECT_TRUE(compositor.promoteEntity(elem->unsafeEntityHandle().entity()))
        << "Failed to promote element " << i;
  }

  EXPECT_EQ(compositor.layerCount(), static_cast<size_t>(kMaxCompositorLayers));

  // Next promotion should fail.
  auto extra = document.querySelector("#r" + std::to_string(kMaxCompositorLayers));
  ASSERT_TRUE(extra.has_value());
  EXPECT_FALSE(compositor.promoteEntity(extra->unsafeEntityHandle().entity()));
}

TEST_F(CompositorControllerTest, PromoteMultipleEntities) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" width="10" height="10" fill="red" />
    <rect id="b" x="20" width="10" height="10" fill="blue" />
  )svg");

  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());

  CompositorController compositor(document, renderer_);
  EXPECT_TRUE(compositor.promoteEntity(a->unsafeEntityHandle().entity()));
  EXPECT_TRUE(compositor.promoteEntity(b->unsafeEntityHandle().entity()));
  EXPECT_EQ(compositor.layerCount(), 2u);

  EXPECT_TRUE(compositor.isPromoted(a->unsafeEntityHandle().entity()));
  EXPECT_TRUE(compositor.isPromoted(b->unsafeEntityHandle().entity()));
}

TEST_F(CompositorControllerTest, LayerComposeOffsetTracksDomTranslationDelta) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  configureMockForCaching();
  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);

  // First frame: bitmap is stamped against the DOM's identity transform.
  RenderViewport viewport;
  viewport.size = Vector2d(100, 100);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);

  // Mutate the DOM - the compositor's fast path detects the pure-translation
  // delta and should report it via `layerComposeOffset()`.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(5.0, 10.0));
  compositor.renderFrame(viewport);

  const Transform2d result = compositor.layerComposeOffset(entity);
  EXPECT_TRUE(result.isTranslation());
  EXPECT_NEAR(result.translation().x, 5.0, 1e-10);
  EXPECT_NEAR(result.translation().y, 10.0, 1e-10);
}

TEST_F(CompositorControllerTest, LayerComposeOffsetOfNonPromotedReturnsIdentity) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  const Transform2d result = compositor.layerComposeOffset(target->unsafeEntityHandle().entity());
  EXPECT_TRUE(result.isIdentity());
}

TEST_F(CompositorControllerTest, RenderFrameCallsRendererDraw) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="10" height="10" fill="red" />
  )svg");

  // The skeleton renderFrame delegates to RendererDriver::draw, which calls the renderer methods.
  EXPECT_CALL(renderer_, beginFrame(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer_, endFrame()).Times(AtLeast(1));

  CompositorController compositor(document, renderer_);

  RenderViewport viewport;
  viewport.size = Vector2d(16, 16);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
}

TEST_F(CompositorControllerTest, SinglePromotedLayerBuildsSplitStaticLayers) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="under" x="0" y="0" width="10" height="10" fill="blue" />
    <rect id="target" x="20" y="0" width="10" height="10" fill="red" />
    <rect id="over" x="40" y="0" width="10" height="10" fill="green" />
  )svg");

  configureMockForCaching();

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  RenderViewport viewport;
  viewport.size = Vector2d(64, 64);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);

  // `hasSplitStaticLayers` reports the
  // editor-promoted single-drag-target state, no bg/fg flatten step
  // exists. Assert the layer's bitmap is non-empty (the editor reads
  // it directly via `snapshotTilesForUpload`).
  EXPECT_TRUE(compositor.hasSplitStaticLayers());
  EXPECT_FALSE(compositor.layerBitmapOf(entity).empty());
}

TEST_F(CompositorControllerTest, MultiplePromotedLayersDoNotBuildSplitStaticLayers) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" y="0" width="10" height="10" fill="blue" />
    <rect id="b" x="20" y="0" width="10" height="10" fill="red" />
    <rect id="c" x="40" y="0" width="10" height="10" fill="green" />
  )svg");

  configureMockForCaching();

  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(a->unsafeEntityHandle().entity()));
  ASSERT_TRUE(compositor.promoteEntity(b->unsafeEntityHandle().entity()));

  RenderViewport viewport;
  viewport.size = Vector2d(64, 64);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);

  EXPECT_FALSE(compositor.hasSplitStaticLayers());
}

TEST_F(CompositorControllerTest, MoveConstructor) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);
  EXPECT_EQ(compositor.layerCount(), 1u);

  CompositorController moved(std::move(compositor));
  EXPECT_EQ(moved.layerCount(), 1u);
  EXPECT_TRUE(moved.isPromoted(entity));
}

TEST_F(CompositorControllerTest, SimpleFillNoFallback) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  // Must prepare document to populate RenderingInstanceComponent.
  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);
  EXPECT_EQ(compositor.fallbackReasonsOf(entity), FallbackReason::None);
}

TEST_F(CompositorControllerTest, FilterTriggersFallback) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="blur"><feGaussianBlur stdDeviation="5" /></filter>
    </defs>
    <rect id="target" width="10" height="10" fill="red" filter="url(#blur)" />
  )svg");

  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);
  EXPECT_NE(compositor.fallbackReasonsOf(entity) & FallbackReason::Filter, FallbackReason::None);
}

TEST_F(CompositorControllerTest, ClipPathTriggersFallback) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <clipPath id="cp"><rect width="5" height="5" /></clipPath>
    </defs>
    <rect id="target" width="10" height="10" fill="red" clip-path="url(#cp)" />
  )svg");

  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);
  EXPECT_NE(compositor.fallbackReasonsOf(entity) & FallbackReason::ClipPath, FallbackReason::None);
}

TEST_F(CompositorControllerTest, MaskTriggersFallback) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <mask id="m"><rect width="10" height="10" fill="white" /></mask>
    </defs>
    <rect id="target" width="10" height="10" fill="red" mask="url(#m)" />
  )svg");

  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);
  EXPECT_NE(compositor.fallbackReasonsOf(entity) & FallbackReason::Mask, FallbackReason::None);
}

TEST_F(CompositorControllerTest, OpacityTriggersFallback) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" opacity="0.5" />
  )svg");

  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);
  EXPECT_NE(compositor.fallbackReasonsOf(entity) & FallbackReason::IsolatedLayer,
            FallbackReason::None);
}

// A fresh controller must not trust stale rendering instances in an already-built document.
TEST_F(CompositorControllerTest, PromoteAfterAttributeMutationWaitsForPreparedStyles) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" opacity="0.5" />
  )svg");

  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const Entity entity = target->unsafeEntityHandle().entity();
  target->setAttribute("opacity", "0.4");

  CompositorController compositor(document, renderer_);
  EXPECT_THAT(compositor.promoteEntity(entity).code,
              testing::Eq(CompositorController::PromoteResult::OwningTilesRequired));
  RenderViewport viewport;
  viewport.size = Vector2d(20, 20);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  ASSERT_THAT(compositor.promoteEntity(entity).code,
              testing::Eq(CompositorController::PromoteResult::PromotedLayer));
  compositor.renderFrame(viewport);
  EXPECT_EQ(compositor.fallbackReasonsOf(entity) & FallbackReason::BlendMode, FallbackReason::None);
  EXPECT_NE(compositor.fallbackReasonsOf(entity) & FallbackReason::IsolatedLayer,
            FallbackReason::None);
}

TEST_F(CompositorControllerTest, GradientFillTriggersFallback) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <linearGradient id="g">
        <stop offset="0" stop-color="red" />
        <stop offset="1" stop-color="blue" />
      </linearGradient>
    </defs>
    <rect id="target" width="10" height="10" fill="url(#g)" />
  )svg");

  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.promoteEntity(entity), CompositorController::PromoteResult::PromotedLayer);
  EXPECT_NE(compositor.fallbackReasonsOf(entity) & FallbackReason::ExternalPaint,
            FallbackReason::None);
}

TEST_F(CompositorControllerTest, FallbackReasonsOfUnpromotedEntity) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_EQ(compositor.fallbackReasonsOf(entity), FallbackReason::None);
}

TEST_F(CompositorControllerTest, PromoteDescendantUnderRawCompositingAncestorUsesOwningTiles) {
  const auto expectOwningTiles = [this](std::string_view svg) {
    SVGDocument document = makeDocument(svg);
    auto target = document.querySelector("#target");
    ASSERT_TRUE(target.has_value());
    const Entity entity = target->unsafeEntityHandle().entity();

    CompositorController compositor(document, renderer_);
    const auto result = compositor.promoteEntity(entity);

    EXPECT_EQ(result, CompositorController::PromoteResult::OwningTilesRequired);
    EXPECT_TRUE(result.owningTilesRequired());
    EXPECT_FALSE(result.promotedLayer());
    EXPECT_FALSE(compositor.isPromoted(entity));
    EXPECT_EQ(compositor.layerCount(), 0u);
    EXPECT_EQ(compositor.snapshotState().lastPromoteRefusalReason,
              CompositorController::PromoteRefusalReason::None);
  };

  expectOwningTiles(R"svg(
    <defs>
      <filter id="blur"><feGaussianBlur stdDeviation="2" /></filter>
    </defs>
    <g filter="url(#blur)">
      <rect id="target" width="10" height="10" fill="red" />
    </g>
  )svg");
  expectOwningTiles(R"svg(
    <defs>
      <clipPath id="cp"><rect width="5" height="5" /></clipPath>
    </defs>
    <g clip-path="url(#cp)">
      <rect id="target" width="10" height="10" fill="red" />
    </g>
  )svg");
  expectOwningTiles(R"svg(
    <defs>
      <mask id="m"><rect width="10" height="10" fill="white" /></mask>
    </defs>
    <g mask="url(#m)">
      <rect id="target" width="10" height="10" fill="red" />
    </g>
  )svg");
}

TEST_F(CompositorControllerTest, PromoteDescendantUnderPreparedIsolatedAncestorUsesOwningTiles) {
  SVGDocument document = makeDocument(R"svg(
    <g id="ancestor" opacity="0.5">
      <rect id="target" width="10" height="10" fill="red" />
    </g>
  )svg");

  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  const auto result = compositor.promoteEntity(entity);

  EXPECT_EQ(result, CompositorController::PromoteResult::OwningTilesRequired);
  EXPECT_TRUE(result.owningTilesRequired());
  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_EQ(compositor.layerCount(), 0u);
}

TEST_F(CompositorControllerTest, PromoteParentTemporarilyOwnsAlreadyPromotedDescendant) {
  SVGDocument document = makeDocument(R"svg(
    <g id="parent">
      <rect id="child" width="10" height="10" fill="red" opacity="0.5" />
    </g>
  )svg");

  configureMockForCaching();
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  auto parent = document.querySelector("#parent");
  auto child = document.querySelector("#child");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  const Entity parentEntity = parent->unsafeEntityHandle().entity();
  const Entity childEntity = child->unsafeEntityHandle().entity();
  ASSERT_NE(compositor.findLayerForTest(childEntity), nullptr)
      << "Sanity check: the opacity child should be mandatorily promoted first.";

  const auto result = compositor.promoteEntity(parentEntity);

  EXPECT_EQ(result, CompositorController::PromoteResult::PromotedLayer);
  EXPECT_TRUE(compositor.isPromoted(parentEntity));
  EXPECT_EQ(compositor.findLayerForTest(childEntity), nullptr)
      << "The child still renders inside the parent's bitmap, so its separate layer must pause";
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  compositor.demoteEntity(parentEntity);
  EXPECT_FALSE(compositor.isPromoted(parentEntity));
  EXPECT_NE(compositor.findLayerForTest(childEntity), nullptr)
      << "Mandatory child layers resume immediately when the selected parent is released";
}

TEST_F(CompositorControllerTest, BackdropBlendInsideParentKeepsOwningTiles) {
  SVGDocument document = makeDocument(R"svg(
    <g id="parent">
      <rect id="child" width="10" height="10" fill="red" opacity="0.5" />
      <rect x="4" width="10" height="10" fill="blue" style="mix-blend-mode:multiply" />
    </g>
  )svg");
  configureMockForCaching();
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto parent = document.querySelector("#parent");
  const auto child = document.querySelector("#child");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  const Entity childEntity = child->unsafeEntityHandle().entity();
  ASSERT_NE(compositor.findLayerForTest(childEntity), nullptr);

  EXPECT_EQ(compositor.promoteEntity(parent->unsafeEntityHandle().entity()),
            CompositorController::PromoteResult::DescendantPromoted);
  EXPECT_NE(compositor.findLayerForTest(childEntity), nullptr);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
}

TEST_F(CompositorControllerTest, ResetAllLayersClearsPromotedEntities) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="under" width="10" height="10" fill="blue" />
    <rect id="target" width="10" height="10" fill="red" />
    <rect id="over" width="10" height="10" fill="green" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  configureMockForCaching();

  EXPECT_TRUE(compositor.promoteEntity(entity));
  EXPECT_EQ(compositor.layerCount(), 1u);
  EXPECT_TRUE(compositor.isPromoted(entity));

  // Render to populate bitmaps.
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_GT(compositor.totalBitmapMemory(), 0u);

  // Reset should clear everything.
  compositor.resetAllLayers();
  EXPECT_EQ(compositor.layerCount(), 0u);
  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_EQ(compositor.totalBitmapMemory(), 0u);
}

TEST_F(CompositorControllerTest, ResetAllLayersClearsComputedLayerAssignment) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  EXPECT_TRUE(compositor.promoteEntity(entity));

  // Verify component was added.
  EXPECT_TRUE(document.registry().all_of<ComputedLayerAssignmentComponent>(entity));
  EXPECT_NE(document.registry().get<ComputedLayerAssignmentComponent>(entity).layerId, 0u);

  compositor.resetAllLayers();

  // Verify component was removed.
  EXPECT_FALSE(document.registry().all_of<ComputedLayerAssignmentComponent>(entity));
}

TEST_F(CompositorControllerTest, SnapshotLayerInspectorRowsIsEmptyBeforePromotion) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="10" height="10" fill="red" />
  )svg");

  CompositorController compositor(document, renderer_);
  EXPECT_TRUE(compositor.snapshotLayerInspectorRows().empty());
}

TEST_F(CompositorControllerTest, SnapshotLayerInspectorRowsEmitsRowPerLayerWithBitmapDims) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" y="0" width="10" height="10" fill="blue" />
    <rect id="b" x="20" y="0" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  const Entity entityA = a->unsafeEntityHandle().entity();
  const Entity entityB = b->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entityA));
  ASSERT_TRUE(compositor.promoteEntity(entityB));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto rows = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rows.size(), 2u);

  // Every row must point at one of the promoted entities; every row must
  // have a populated bitmap (the mock renderer's dummy bitmap) and a
  // non-zero rasterize count after the first renderFrame.
  std::vector<Entity> entitiesInRows;
  for (const auto& row : rows) {
    EXPECT_TRUE(row.hasValidBitmap);
    EXPECT_NE(row.bitmapSize, Vector2i::Zero());
    EXPECT_GE(row.rasterizeCount, 1u);
    EXPECT_GE(row.generation, 1u);
    entitiesInRows.push_back(row.entity);
  }
  EXPECT_THAT(entitiesInRows, ::testing::UnorderedElementsAre(entityA, entityB));
}

TEST_F(CompositorControllerTest, SnapshotLayerInspectorRowsTracksRasterizeCountAcrossFrames) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="0" y="0" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  // First frame: layer must rasterize exactly once.
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto rowsAfterFirst = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterFirst.size(), 1u);
  EXPECT_EQ(rowsAfterFirst.front().rasterizeCount, 1u);

  // A pure-translation drag goes through the fast path - bitmap is reused,
  // rasterize count does NOT advance.
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(5.0, 0.0));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto rowsAfterTranslate = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterTranslate.size(), 1u);
  EXPECT_EQ(rowsAfterTranslate.front().rasterizeCount, 1u)
      << "Pure-translation drag must reuse the cached bitmap rather than re-rasterize.";
}

TEST_F(CompositorControllerTest, TextureOnlyDragReusesPayloadWithoutRasterize) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="0" y="0" width="10" height="10" fill="red" />
  )svg");

  configureMockForTextureCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_TRUE(compositor.hasSplitStaticLayers())
      << "Texture-backed drag layers must count as cached split layers.";
  const auto rowsAfterFirst = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterFirst.size(), 1u);
  ASSERT_TRUE(rowsAfterFirst.front().hasValidBitmap);
  const uint64_t generationAfterFirst = rowsAfterFirst.front().generation;
  const uint32_t rasterizeCountAfterFirst = rowsAfterFirst.front().rasterizeCount;

  const auto inspectorTiles = compositor.snapshotCompositeTiles();
  auto layerTile = std::find_if(inspectorTiles.begin(), inspectorTiles.end(), [](const auto& tile) {
    return tile.kind == CompositorController::CompositeTileSnapshot::Kind::Layer;
  });
  ASSERT_NE(layerTile, inspectorTiles.end());
  EXPECT_TRUE(layerTile->hasValidBitmap);
  EXPECT_EQ(layerTile->bitmapDims, Vector2i(32, 32));
  EXPECT_NE(layerTile->textureSnapshot, nullptr)
      << "Geode layer diagnostics should keep the GPU texture snapshot so the layer panel can "
         "render a thumbnail without CPU readback.";
  EXPECT_TRUE(layerTile->thumbnailPixels.empty())
      << "Texture-backed diagnostics should not synthesize a CPU thumbnail.";

  const auto countersBeforeDrag = compositor.fastPathCountersForTesting();
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(5.0, 0.0));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto rowsAfterDrag = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterDrag.size(), 1u);
  EXPECT_EQ(rowsAfterDrag.front().generation, generationAfterFirst)
      << "Pure-translation drag must not mint a new texture generation.";
  EXPECT_EQ(rowsAfterDrag.front().rasterizeCount, rasterizeCountAfterFirst)
      << "Pure-translation drag must reuse the cached texture rather than re-rasterize.";

  const auto countersAfterDrag = compositor.fastPathCountersForTesting();
  EXPECT_EQ(countersAfterDrag.fastPathFrames, countersBeforeDrag.fastPathFrames + 1u);
  EXPECT_EQ(countersAfterDrag.slowPathFramesWithDirty, countersBeforeDrag.slowPathFramesWithDirty);
}

TEST_F(CompositorControllerTest, TextureBackedStaticSegmentsExposeDimensionsWithoutCpuBitmap) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <pattern id="p" x="0" y="0" width="4" height="4" patternUnits="userSpaceOnUse">
        <rect width="4" height="4" fill="blue" />
      </pattern>
    </defs>
    <rect id="patterned" x="2" y="2" width="8" height="8" fill="url(#p)" />
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
  )svg");

  configureMockForTextureCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto segmentRows = compositor.snapshotSegmentInspectorRows();
  const auto segmentRowIt = std::find_if(segmentRows.begin(), segmentRows.end(),
                                         [](const auto& row) { return row.hasValidBitmap; });
  ASSERT_NE(segmentRowIt, segmentRows.end());
  EXPECT_EQ(segmentRowIt->bitmapSize, Vector2i(32, 32));

  const auto allTiles = compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  const auto segmentTileIt = std::find_if(allTiles.begin(), allTiles.end(), [](const auto& tile) {
    return tile.layerEntity == entt::null && tile.textureSnapshot != nullptr;
  });
  ASSERT_NE(segmentTileIt, allTiles.end());
  EXPECT_TRUE(segmentTileIt->bitmap.empty());
  EXPECT_EQ(segmentTileIt->bitmapDims, Vector2i(32, 32));

  const auto metadataOnly =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
  const auto metadataSegmentIt =
      std::find_if(metadataOnly.begin(), metadataOnly.end(), [](const auto& tile) {
        return tile.layerEntity == entt::null && tile.bitmapDims == Vector2i(32, 32);
      });
  ASSERT_NE(metadataSegmentIt, metadataOnly.end());
  EXPECT_TRUE(metadataSegmentIt->bitmap.empty());
  EXPECT_EQ(metadataSegmentIt->textureSnapshot, nullptr);

  const auto inspectorTiles = compositor.snapshotCompositeTiles();
  const auto inspectorSegmentIt =
      std::find_if(inspectorTiles.begin(), inspectorTiles.end(), [](const auto& tile) {
        return tile.kind == CompositorController::CompositeTileSnapshot::Kind::Segment &&
               tile.textureSnapshot != nullptr;
      });
  ASSERT_NE(inspectorSegmentIt, inspectorTiles.end());
  EXPECT_TRUE(inspectorSegmentIt->hasValidBitmap);
  EXPECT_TRUE(inspectorSegmentIt->thumbnailPixels.empty());
  EXPECT_EQ(inspectorSegmentIt->bitmapDims, Vector2i(32, 32));
}

TEST_F(CompositorControllerTest, MandatoryChildDisplacesOverlappingParentInteractionLayer) {
  SVGDocument document = makeDocument(R"svg(
    <g id="Blue_center_burst">
      <ellipse id="burst_child" cx="45" cy="30" rx="18" ry="21" fill="blue" opacity="0.75" />
    </g>
  )svg");

  configureMockForTextureCaching();
  auto target = document.querySelector("#Blue_center_burst");
  auto child = document.querySelector("#burst_child");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(child.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();
  const Entity childEntity = child->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto rowsAfterFirst = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterFirst.size(), 1u)
      << "The mandatory child and selected parent must not remain as overlapping layers";
  const auto rowAfterFirst =
      std::find_if(rowsAfterFirst.begin(), rowsAfterFirst.end(),
                   [entity](const auto& row) { return row.entity == entity; });
  const auto childRowAfterFirst =
      std::find_if(rowsAfterFirst.begin(), rowsAfterFirst.end(),
                   [childEntity](const auto& row) { return row.entity == childEntity; });
  EXPECT_EQ(rowAfterFirst, rowsAfterFirst.end());
  ASSERT_NE(childRowAfterFirst, rowsAfterFirst.end());
  ASSERT_TRUE(childRowAfterFirst->hasValidBitmap);
  const uint64_t childGenerationAfterFirst = childRowAfterFirst->generation;
  const uint32_t childRasterizeCountAfterFirst = childRowAfterFirst->rasterizeCount;
  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_NE(compositor.findLayerForTest(childEntity), nullptr);

  svg::internal::SetTransientElementTransform(*target, Transform2d::Translate(7.0, 11.0));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto rowsAfterDrag = compositor.snapshotLayerInspectorRows();
  const auto childRowAfterDrag =
      std::find_if(rowsAfterDrag.begin(), rowsAfterDrag.end(),
                   [childEntity](const auto& row) { return row.entity == childEntity; });
  ASSERT_NE(childRowAfterDrag, rowsAfterDrag.end());
  EXPECT_EQ(childRowAfterDrag->generation, childGenerationAfterFirst)
      << "Dropping the overlapping parent layer must not throw away the mandatory child's cached "
         "texture during a parent translation";
  EXPECT_EQ(childRowAfterDrag->rasterizeCount, childRasterizeCountAfterFirst);
  const auto* childLayer = compositor.findLayerForTest(childEntity);
  ASSERT_NE(childLayer, nullptr);
  ASSERT_TRUE(childLayer->canvasFromBitmap().isTranslation());
  EXPECT_NEAR(childLayer->canvasFromBitmap().translation().x, 7.0, 1e-10);
  EXPECT_NEAR(childLayer->canvasFromBitmap().translation().y, 11.0, 1e-10);
}

TEST_F(CompositorControllerTest, SnapshotLayerInspectorRowsEmitsThumbnailWithMaxSideClamp) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="0" y="0" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto rows = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rows.size(), 1u);
  const auto& row = rows.front();
  ASSERT_TRUE(row.hasValidBitmap);

  // Thumbnail must be non-empty, longer side clamped to `kLayerThumbnailMaxSide`,
  // and the RGBA8 byte buffer must match the dimensions.
  EXPECT_GT(row.thumbnailDims.x, 0);
  EXPECT_GT(row.thumbnailDims.y, 0);
  EXPECT_LE(std::max(row.thumbnailDims.x, row.thumbnailDims.y),
            CompositorController::kLayerThumbnailMaxSide);
  EXPECT_EQ(row.thumbnailPixels.size(), static_cast<size_t>(row.thumbnailDims.x) *
                                            static_cast<size_t>(row.thumbnailDims.y) * 4u);
}

TEST_F(CompositorControllerTest, SnapshotSegmentInspectorRowsEmitsOneRowPerSlot) {
  // With N promoted layers there should be N+1 segment slots (pre-first,
  // between-each-pair, post-last). Each populated slot reports
  // dimensions, generation, and a wall-clock for the most recent
  // rasterize.
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" y="0" width="10" height="10" fill="blue" />
    <rect id="b" x="20" y="0" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto a = document.querySelector("#a");
  ASSERT_TRUE(a.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(a->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto rows = compositor.snapshotSegmentInspectorRows();
  // One promoted layer → two segment slots (pre-layer + post-layer).
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_THAT(
      rows,
      ::testing::ElementsAre(
          ::testing::Field("slotIndex", &CompositorController::SegmentInspectorRow::slotIndex, 0u),
          ::testing::Field("slotIndex", &CompositorController::SegmentInspectorRow::slotIndex,
                           1u)));
  for (const auto& row : rows) {
    if (row.hasValidBitmap) {
      EXPECT_NE(row.bitmapSize, Vector2i::Zero());
      EXPECT_GT(row.generation, 0u);
    }
  }
}

TEST_F(CompositorControllerTest, CheapStaticSpanPlanChoosesImmediate) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
    <rect id="cheap" x="2" y="2" width="8" height="8" fill="blue" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto plans = compositor.snapshotStaticSpanPlansForTesting();
  EXPECT_THAT(
      plans,
      ::testing::ElementsAre(
          _, StaticSpanPlanAtSlot(
                 1u, ::testing::Field("mode", &StaticSpanPlan::mode, StaticSpanMode::Immediate),
                 ::testing::Field("visible", &StaticSpanPlan::visible, true),
                 ::testing::Field("hasExpensiveEffect", &StaticSpanPlan::hasExpensiveEffect, false),
                 ::testing::Field("estimatedDrawOps", &StaticSpanPlan::estimatedDrawOps, 1),
                 ::testing::Field("estimatedPathVerbs", &StaticSpanPlan::estimatedPathVerbs,
                                  ::testing::Gt(0)),
                 ::testing::Field("estimatedRetainedBytes", &StaticSpanPlan::estimatedRetainedBytes,
                                  ::testing::Gt(0u)),
                 EstimatedRedrawCostNoMoreThanCacheOverhead(),
                 ::testing::Field("staticHeuristicImmediate",
                                  &StaticSpanPlan::staticHeuristicImmediate, true),
                 ::testing::Field("dynamicHeuristicImmediate",
                                  &StaticSpanPlan::dynamicHeuristicImmediate, false),
                 ::testing::Field("spanRangeLabel", &StaticSpanPlan::spanRangeLabel,
                                  HasSubstr("rect#cheap")))));

  const auto immediateTiles =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::ImmediateOnly);
  const auto immediateTileIt =
      std::find_if(immediateTiles.begin(), immediateTiles.end(),
                   [](const CompositorTile& tile) { return tile.immediate; });
  ASSERT_NE(immediateTileIt, immediateTiles.end());
  EXPECT_FALSE(immediateTileIt->bitmap.empty());

  const auto inspectorTiles = compositor.snapshotCompositeTiles();
  const auto inspectorTileIt =
      std::find_if(inspectorTiles.begin(), inspectorTiles.end(), [](const auto& tile) {
        return tile.kind == CompositorController::CompositeTileSnapshot::Kind::Segment &&
               tile.immediate;
      });
  ASSERT_NE(inspectorTileIt, inspectorTiles.end());
  EXPECT_TRUE(inspectorTileIt->staticHeuristicImmediate);
  EXPECT_FALSE(inspectorTileIt->dynamicHeuristicImmediate);
  EXPECT_THAT(inspectorTileIt->spanRangeLabel, HasSubstr("rect#cheap"));
}

TEST_F(CompositorControllerTest, HighOverheadBackendCanCacheOtherwiseImmediateStaticSpans) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
    <rect id="cheap" x="2" y="2" width="8" height="8" fill="blue" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorConfig config;
  config.immediateStaticSpans = false;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto plans = compositor.snapshotStaticSpanPlansForTesting();
  EXPECT_THAT(plans, ::testing::Each(::testing::Field("mode", &StaticSpanPlan::mode,
                                                      StaticSpanMode::CachedTile)));
  const auto countersAfterWarmup = compositor.fastPathCountersForTesting();

  configureMockForCaching();
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto stats = compositor.lastRenderFrameStats();
  EXPECT_EQ(stats.immediateTileCount, 0)
      << "Cached static spans must not rerasterize on a stable follow-up frame";
  EXPECT_EQ(stats.cachedTileCount, 0)
      << "Stable cached static spans must reuse their existing payload";
  const auto countersAfterStableFrame = compositor.fastPathCountersForTesting();
  EXPECT_EQ(countersAfterStableFrame.segmentResyncRebuilds,
            countersAfterWarmup.segmentResyncRebuilds)
      << "An unchanged layer topology must not rebuild every parallel segment vector";
  EXPECT_EQ(countersAfterStableFrame.paintOrderSnapshots, countersAfterWarmup.paintOrderSnapshots)
      << "A frame with no dirty static segments must not walk the full paint order";
}

TEST_F(CompositorControllerTest, ImmediateStaticSpanComposesDirectlyIntoCurrentFrame) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
    <rect id="cheap" x="2" y="2" width="8" height="8" fill="blue" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  EXPECT_CALL(renderer_, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer_, endFrame()).Times(1);
  EXPECT_CALL(renderer_, drawPath(_, _)).Times(AtLeast(1));

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto plans = compositor.snapshotStaticSpanPlansForTesting();
  EXPECT_THAT(plans, ::testing::ElementsAre(
                         _, StaticSpanPlanAtSlot(1u, ::testing::Field("mode", &StaticSpanPlan::mode,
                                                                      StaticSpanMode::Immediate))));
}

TEST_F(CompositorControllerTest, SmallGradientStaticSpanPlanCanChooseImmediate) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <linearGradient id="g" x1="0" y1="0" x2="8" y2="0" gradientUnits="userSpaceOnUse">
        <stop offset="0" stop-color="blue" />
        <stop offset="1" stop-color="white" />
      </linearGradient>
    </defs>
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
    <rect id="gradient" x="2" y="2" width="8" height="8" fill="url(#g)" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto plans = compositor.snapshotStaticSpanPlansForTesting();
  // A gradient fill is not hard-blocked from immediate: its per-pixel cost is
  // folded into the rasterize estimate as an area term. This 8x8 gradient covers
  // a tiny area, so the estimate stays well under budget and it goes immediate -
  // a large gradient (e.g. a full-width cloud band) would estimate over budget
  // and stay cached instead.
  EXPECT_THAT(
      plans,
      ::testing::ElementsAre(
          _,
          StaticSpanPlanAtSlot(
              1u, ::testing::Field("visible", &StaticSpanPlan::visible, true),
              ::testing::Field("hasExpensiveEffect", &StaticSpanPlan::hasExpensiveEffect, false),
              ::testing::Field("estimatedUsesAreaCostlyPaint",
                               &StaticSpanPlan::estimatedUsesAreaCostlyPaint, true),
              ::testing::Field("estimatedDrawOps", &StaticSpanPlan::estimatedDrawOps, 1),
              EstimatedRasterizeWithinImmediateBudget(),
              ::testing::AnyOf(::testing::Field("staticHeuristicImmediate",
                                                &StaticSpanPlan::staticHeuristicImmediate, true),
                               ::testing::Field("dynamicHeuristicImmediate",
                                                &StaticSpanPlan::dynamicHeuristicImmediate, true)),
              ::testing::Field("mode", &StaticSpanPlan::mode, StaticSpanMode::Immediate),
              ::testing::Field("spanRangeLabel", &StaticSpanPlan::spanRangeLabel,
                               HasSubstr("rect#gradient")))))
      << "Gradient fills are direct path paints; the area-aware estimate decides immediate vs "
         "cached.";
}

TEST_F(CompositorControllerTest, StaticImmediateHeuristicDoesNotDemoteAfterSlowMeasurement) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
    <rect id="cheap" x="2" y="2" width="8" height="8" fill="blue" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  compositor.setStaticSpanRasterizeElapsedMsForTesting(5.0);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto plans = compositor.snapshotStaticSpanPlansForTesting();
  EXPECT_THAT(
      plans,
      ::testing::ElementsAre(
          _, StaticSpanPlanAtSlot(
                 1u,
                 ::testing::Field("staticHeuristicImmediate",
                                  &StaticSpanPlan::staticHeuristicImmediate, true),
                 MeasuredRasterizeExceedsImmediateBudget(),
                 ::testing::Field("mode", &StaticSpanPlan::mode, StaticSpanMode::Immediate))))
      << "Slow measured timing must not demote the static cheapness heuristic.";
}

TEST_F(CompositorControllerTest, CheapStaticSpanExpandsToImmediateByEstimate) {
  SVGDocument document = makeDocument(
      R"svg(
        <rect id="target" x="300" y="0" width="10" height="10" fill="red" />
        <rect id="medium" x="20" y="20" width="80" height="80" fill="blue" />
      )svg",
      Vector2i(512, 512));

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  compositor.setStaticSpanRasterizeElapsedMsForTesting(0.5);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{Vector2i(512, 512)});

  const auto plans = compositor.snapshotStaticSpanPlansForTesting();
  // The medium solid rect is too large for the cache-vs-redraw `staticHeuristic`,
  // but its geometry (one draw, a handful of verbs) estimates well under the
  // immediate budget, so the deterministic estimate expands it to immediate.
  EXPECT_THAT(
      plans,
      ::testing::ElementsAre(
          _, StaticSpanPlanAtSlot(
                 1u,
                 ::testing::Field("staticHeuristicImmediate",
                                  &StaticSpanPlan::staticHeuristicImmediate, false),
                 EstimatedRasterizeWithinImmediateBudget(),
                 ::testing::Field("dynamicHeuristicImmediate",
                                  &StaticSpanPlan::dynamicHeuristicImmediate, true),
                 ::testing::Field("mode", &StaticSpanPlan::mode, StaticSpanMode::Immediate))));

  const auto stats = compositor.lastRenderFrameStats();
  EXPECT_GE(stats.immediateTileCount, 1);
  EXPECT_GE(stats.cachedTileCount, 1);
}

TEST_F(CompositorControllerTest, DynamicImmediateSpanStaysImmediateDespiteSlowMeasuredRender) {
  SVGDocument document = makeDocument(
      R"svg(
        <rect id="target" x="300" y="0" width="10" height="10" fill="red" />
        <rect id="medium" x="20" y="20" width="80" height="80" fill="blue" />
      )svg",
      Vector2i(512, 512));

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  compositor.setStaticSpanRasterizeElapsedMsForTesting(0.5);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{Vector2i(512, 512)});

  {
    const auto plans = compositor.snapshotStaticSpanPlansForTesting();
    ASSERT_THAT(
        plans,
        ::testing::ElementsAre(
            _, StaticSpanPlanAtSlot(
                   1u,
                   ::testing::Field("staticHeuristicImmediate",
                                    &StaticSpanPlan::staticHeuristicImmediate, false),
                   ::testing::Field("dynamicHeuristicImmediate",
                                    &StaticSpanPlan::dynamicHeuristicImmediate, true),
                   ::testing::Field("mode", &StaticSpanPlan::mode, StaticSpanMode::Immediate))));
  }

  // A later frame whose *measured* render is far over budget must NOT demote the
  // span: the immediate decision is driven by the deterministic geometry estimate
  // (`EstimateStaticSpanRasterizeMs`), which is unchanged because the span's
  // geometry is unchanged. This is the whole point of removing the measured-time
  // path - presentation no longer flaps with how slow one render happened to be.
  configureMockForCaching();
  compositor.setStaticSpanRasterizeElapsedMsForTesting(5.0);
  compositor.renderFrame(RenderViewport{Vector2i(512, 512)});

  const auto plans = compositor.snapshotStaticSpanPlansForTesting();
  EXPECT_THAT(
      plans,
      ::testing::ElementsAre(
          _,
          StaticSpanPlanAtSlot(
              1u,
              ::testing::Field("staticHeuristicImmediate",
                               &StaticSpanPlan::staticHeuristicImmediate, false),
              ::testing::Field("dynamicHeuristicImmediate",
                               &StaticSpanPlan::dynamicHeuristicImmediate, true),
              ::testing::Field("demotedDynamicImmediate", &StaticSpanPlan::demotedDynamicImmediate,
                               false),
              MeasuredRasterizeExceedsImmediateBudget(), EstimatedRasterizeWithinImmediateBudget(),
              ::testing::Field("mode", &StaticSpanPlan::mode, StaticSpanMode::Immediate))))
      << "The mock injected a slow render, but the geometry estimate stays under budget so the "
         "decision is unchanged.";

  const auto stats = compositor.lastRenderFrameStats();
  EXPECT_GE(stats.immediateTileCount, 1);
  EXPECT_EQ(stats.cachedTileCount, 0);

  const auto inspectorTiles = compositor.snapshotCompositeTiles();
  const auto inspectorTileIt =
      std::find_if(inspectorTiles.begin(), inspectorTiles.end(), [](const auto& tile) {
        return tile.kind == CompositorController::CompositeTileSnapshot::Kind::Segment &&
               tile.dynamicHeuristicImmediate;
      });
  ASSERT_NE(inspectorTileIt, inspectorTiles.end());
  EXPECT_TRUE(inspectorTileIt->immediate);
  EXPECT_FALSE(inspectorTileIt->demotedDynamicImmediate);
  EXPECT_THAT(inspectorTileIt->spanRangeLabel, HasSubstr("rect#medium"));
}

TEST_F(CompositorControllerTest, PaintResourceStaticSpanPlanChoosesCachedTile) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <pattern id="p" x="0" y="0" width="4" height="4" patternUnits="userSpaceOnUse">
        <rect width="4" height="4" fill="blue" />
      </pattern>
    </defs>
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
    <rect id="patterned" x="2" y="2" width="8" height="8" fill="url(#p)" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto plans = compositor.snapshotStaticSpanPlansForTesting();
  EXPECT_THAT(
      plans,
      ::testing::ElementsAre(
          _, StaticSpanPlanAtSlot(
                 1u, ::testing::Field("mode", &StaticSpanPlan::mode, StaticSpanMode::CachedTile),
                 ::testing::Field("hasExpensiveEffect", &StaticSpanPlan::hasExpensiveEffect, true),
                 ::testing::Field("estimatedDrawOps", &StaticSpanPlan::estimatedDrawOps,
                                  ::testing::Ge(1)))));

  const auto inspectorTiles = compositor.snapshotCompositeTiles();
  const auto patternedTile =
      std::find_if(inspectorTiles.begin(), inspectorTiles.end(), [](const auto& tile) {
        return tile.kind == CompositorController::CompositeTileSnapshot::Kind::Segment &&
               tile.spanRangeLabel.find("#patterned") != std::string::npos;
      });
  ASSERT_NE(patternedTile, inspectorTiles.end());
  EXPECT_FALSE(patternedTile->immediate)
      << "Pattern paint must retain the expensive static segment even when the selected target "
         "itself qualifies for immediate presentation";
}

TEST_F(CompositorControllerTest, SnapshotTilesForUploadAppliesPayloadPolicies) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <pattern id="p" x="0" y="0" width="4" height="4" patternUnits="userSpaceOnUse">
        <rect width="4" height="4" fill="blue" />
      </pattern>
    </defs>
    <rect id="patterned" x="2" y="2" width="8" height="8" fill="url(#p)" />
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto allTiles = compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  const auto findTargetTile = [entity](const std::vector<CompositorTile>& tiles) {
    return std::find_if(tiles.begin(), tiles.end(), [entity](const CompositorTile& tile) {
      return tile.layerEntity == entity;
    });
  };
  const auto findCachedSegmentTile = [](const std::vector<CompositorTile>& tiles) {
    return std::find_if(tiles.begin(), tiles.end(), [](const CompositorTile& tile) {
      return tile.layerEntity == entt::null && !tile.immediate &&
             tile.bitmapDims != Vector2i::Zero();
    });
  };

  const auto allTarget = findTargetTile(allTiles);
  const auto allCachedSegment = findCachedSegmentTile(allTiles);
  ASSERT_NE(allTarget, allTiles.end());
  ASSERT_NE(allCachedSegment, allTiles.end());
  ASSERT_TRUE(allTarget->isDragTarget);
  ASSERT_FALSE(allTarget->bitmap.empty());
  ASSERT_FALSE(allCachedSegment->bitmap.empty());

  const auto dragOnly =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::DragTargetOnly);
  const auto dragOnlyTarget = findTargetTile(dragOnly);
  const auto dragOnlyCachedSegment = findCachedSegmentTile(dragOnly);
  ASSERT_NE(dragOnlyTarget, dragOnly.end());
  ASSERT_NE(dragOnlyCachedSegment, dragOnly.end());
  EXPECT_FALSE(dragOnlyTarget->bitmap.empty());
  EXPECT_TRUE(dragOnlyCachedSegment->bitmap.empty());
  EXPECT_NE(dragOnlyCachedSegment->bitmapDims, Vector2i::Zero());

  const auto immediateOnly =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::ImmediateOnly);
  const auto immediateOnlyCachedSegment = findCachedSegmentTile(immediateOnly);
  ASSERT_NE(immediateOnlyCachedSegment, immediateOnly.end());
  EXPECT_TRUE(immediateOnlyCachedSegment->bitmap.empty());
  EXPECT_NE(immediateOnlyCachedSegment->bitmapDims, Vector2i::Zero());

  const auto immediateAndDrag =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::ImmediateAndDragTargetOnly);
  const auto immediateAndDragTarget = findTargetTile(immediateAndDrag);
  const auto immediateAndDragCachedSegment = findCachedSegmentTile(immediateAndDrag);
  ASSERT_NE(immediateAndDragTarget, immediateAndDrag.end());
  ASSERT_NE(immediateAndDragCachedSegment, immediateAndDrag.end());
  EXPECT_FALSE(immediateAndDragTarget->bitmap.empty());
  EXPECT_TRUE(immediateAndDragCachedSegment->bitmap.empty());

  const auto metadataOnly =
      compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::MetadataOnly);
  ASSERT_EQ(metadataOnly.size(), allTiles.size());
  for (const CompositorTile& tile : metadataOnly) {
    EXPECT_TRUE(tile.bitmap.empty());
    EXPECT_EQ(tile.textureSnapshot, nullptr);
  }
}

TEST_F(CompositorControllerTest, SnapshotLayerInspectorRowsCanOmitThumbnails) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto rows =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_TRUE(rows.front().hasValidBitmap);
  EXPECT_NE(rows.front().bitmapSize, Vector2i::Zero());
  EXPECT_EQ(rows.front().thumbnailDims, Vector2i::Zero());
  EXPECT_TRUE(rows.front().thumbnailPixels.empty());
}

TEST_F(CompositorControllerTest, SetTightBoundedSegmentsEnabledMarksExistingSegmentsDirty) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <pattern id="p" x="0" y="0" width="4" height="4" patternUnits="userSpaceOnUse">
        <rect width="4" height="4" fill="blue" />
      </pattern>
    </defs>
    <rect id="target" x="40" y="0" width="10" height="10" fill="red" />
    <rect id="static" x="2" y="2" width="8" height="8" fill="url(#p)" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.tightBoundedSegmentsEnabled());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto rowsBeforeToggle = compositor.snapshotSegmentInspectorRows();
  ASSERT_FALSE(rowsBeforeToggle.empty());
  EXPECT_TRUE(std::none_of(rowsBeforeToggle.begin(), rowsBeforeToggle.end(),
                           [](const auto& row) { return row.dirty; }));

  compositor.setTightBoundedSegmentsEnabled(false);
  EXPECT_FALSE(compositor.tightBoundedSegmentsEnabled());

  const auto rowsAfterToggle = compositor.snapshotSegmentInspectorRows();
  ASSERT_EQ(rowsAfterToggle.size(), rowsBeforeToggle.size());
  EXPECT_TRUE(std::all_of(rowsAfterToggle.begin(), rowsAfterToggle.end(),
                          [](const auto& row) { return row.dirty; }));

  compositor.setTightBoundedSegmentsEnabled(false);
  const auto rowsAfterIdempotentToggle = compositor.snapshotSegmentInspectorRows();
  ASSERT_EQ(rowsAfterIdempotentToggle.size(), rowsAfterToggle.size());
  EXPECT_TRUE(std::all_of(rowsAfterIdempotentToggle.begin(), rowsAfterIdempotentToggle.end(),
                          [](const auto& row) { return row.dirty; }));
}

TEST_F(CompositorControllerTest, CancelledRenderLeavesDirtyLayerForNextFrame) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  CancellationToken token;
  token.cancel();
  EXPECT_FALSE(compositor.renderFrame(RenderViewport{kTestSvgDefaultSize}, token));

  {
    const auto rows = compositor.snapshotLayerInspectorRows();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_TRUE(rows.front().dirty);
    EXPECT_FALSE(rows.front().hasValidBitmap);
  }

  token.reset();
  EXPECT_TRUE(compositor.renderFrame(RenderViewport{kTestSvgDefaultSize}, token));

  const auto rows = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_FALSE(rows.front().dirty);
  EXPECT_TRUE(rows.front().hasValidBitmap);
}

TEST_F(CompositorControllerTest, IntrinsicSizeMandatoryFilterLayerHasNonZeroCanvasOffset) {
  // Mandatory-detected filter layers rasterize
  // into an offscreen sized to their tight canvas bounds (with 1px AA
  // padding), not the full viewport. The MockRenderer's takeSnapshot
  // returns a stub 1x1 bitmap regardless of viewport, so we can't
  // inspect dimensions directly - instead pin that `canvasOffset` is
  // non-zero (the rasterize went through the tight-bound path, which
  // is the architectural invariant we care about). The real-renderer
  // pixel correctness is covered by the `CompositorGolden_tests`.
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="f"><feGaussianBlur stdDeviation="2"/></filter>
    </defs>
    <rect width="200" height="100" fill="white"/>
    <g id="target" filter="url(#f)">
      <circle cx="40" cy="40" r="10" fill="red"/>
    </g>
  )svg",
                                      Vector2i(200, 100));

  configureMockForCaching();
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)});

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const auto* layer = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(layer, nullptr);
  ASSERT_TRUE(layer->hasValidBitmap());

  // The circle is centered at (40, 40), so the tight bound's top-left
  // should be in the upper-left quadrant of the canvas - well away
  // from origin.
  EXPECT_GT(layer->canvasOffset().x, 0.0)
      << "Expected tight-bound rasterize; canvasOffset.x = " << layer->canvasOffset().x;
  EXPECT_GT(layer->canvasOffset().y, 0.0)
      << "Expected tight-bound rasterize; canvasOffset.y = " << layer->canvasOffset().y;
}

TEST_F(CompositorControllerTest, EditorPromotedLayerAlsoUsesIntrinsicSize) {
  // Editor-promoted layers (drag target /
  // selection prewarm) go through the same tight-bound rasterize as
  // mandatory-detected layers. The editor reads the layer's
  // `canvasOffset` via `CompositedPreview` and blits the texture at
  // intrinsic dimensions instead of stretching to canvas.
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="50" y="30" width="20" height="20" fill="red"/>
  )svg",
                                      Vector2i(200, 100));

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)});

  const auto* layer = compositor.findLayerForTest(entity);
  ASSERT_NE(layer, nullptr);
  ASSERT_TRUE(layer->hasValidBitmap());

  // The rect spans canvas (50,30)..(70,50), so the tight-bound rasterize
  // sets a non-zero canvasOffset somewhere in the upper-left quadrant.
  EXPECT_GT(layer->canvasOffset().x, 0.0)
      << "Editor-promoted layers must use intrinsic size; canvasOffset.x = "
      << layer->canvasOffset().x;
  EXPECT_GT(layer->canvasOffset().y, 0.0);

  // `layerCanvasOffsetOf` is the editor's accessor for the same value
  // and must agree with `findLayerForTest`.
  EXPECT_EQ(compositor.layerCanvasOffsetOf(entity), layer->canvasOffset());
}

TEST_F(CompositorControllerTest, IntrinsicSizeLayerFastPathTranslationStillWorks) {
  // The fast-path delta math is independent of bitmap size. Verify
  // that a translation applied to an in-bounds mandatory-filter parent group
  // produces the expected `canvasFromBitmap` translation on top of
  // the layer's stable canvasOffset.
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="f"><feGaussianBlur stdDeviation="1"/></filter>
    </defs>
    <g id="target" filter="url(#f)">
      <rect x="20" y="20" width="20" height="20" fill="red"/>
    </g>
  )svg",
                                      Vector2i(200, 100));

  configureMockForCaching();
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)});

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  // Rasterize-time: canvasFromBitmap is identity, canvasOffset is the
  // bitmap's intrinsic position.
  const auto* layerBefore = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(layerBefore, nullptr);
  const Vector2d offsetAtRasterize = layerBefore->canvasOffset();
  EXPECT_GT(offsetAtRasterize.x, 0.0);
  EXPECT_GT(offsetAtRasterize.y, 0.0);

  // Translate the group by (5, 10) in DOM space.
  svg::internal::SetTransientElementTransform(*target, Transform2d::Translate(5.0, 10.0));
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)});

  const auto* layerAfter = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(layerAfter, nullptr);
  EXPECT_EQ(layerAfter->canvasOffset(), offsetAtRasterize)
      << "canvasOffset stays put - only canvasFromBitmap encodes the drag delta.";
  const Transform2d xform = layerAfter->canvasFromBitmap();
  EXPECT_TRUE(xform.isTranslation());
  EXPECT_NEAR(xform.translation().x, 5.0, 1e-10);
  EXPECT_NEAR(xform.translation().y, 10.0, 1e-10);
}

TEST_F(CompositorControllerTest, CanvasClippedMandatoryFilterLayerRerasterizesOnTranslation) {
  // A mandatory filter layer whose default -10% filter region starts clipped against the canvas
  // edge (at (0, 0)) must re-rasterize when translated inward rather than sliding the clipped tile.
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="f"><feGaussianBlur stdDeviation="1"/></filter>
    </defs>
    <g id="target" filter="url(#f)">
      <rect x="0" y="0" width="20" height="20" fill="red"/>
    </g>
  )svg",
                                      Vector2i(200, 100));

  configureMockForCaching();
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)});

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const auto* layerBefore = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(layerBefore, nullptr);
  EXPECT_EQ(layerBefore->canvasOffset(), Vector2d(0.0, 0.0));

  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(5.0, 10.0));
  compositor.renderFrame(RenderViewport{Vector2d(200, 100)});

  const auto* layerAfter = compositor.findLayerForTest(target->unsafeEntityHandle().entity());
  ASSERT_NE(layerAfter, nullptr);
  EXPECT_EQ(layerAfter->canvasOffset(), Vector2d(1.0, 6.0));
  EXPECT_EQ(layerAfter->canvasFromBitmap(), Transform2d());
}

TEST_F(CompositorControllerTest, MandatoryFilterLayerSurvivesCanvasResize) {
  // Regression for the detector-ordering bug surfaced by the layer
  // inspector: `RenderingContext::invalidateRenderTree()`
  // (called by `SVGDocument::setCanvasSize`) clears every
  // `RenderingInstanceComponent`. If `mandatoryDetector_.reconcile`
  // runs against that empty RIC view BEFORE
  // `prepareDocumentForRendering` rebuilds it, the detector scores
  // zero candidates and `reconcileLayers` drops the filter layer.
  // The next render frame must keep the filter group promoted.
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="f"><feGaussianBlur stdDeviation="2"/></filter>
    </defs>
    <g id="target" filter="url(#f)">
      <rect x="0" y="0" width="10" height="10" fill="red" />
    </g>
  )svg");

  configureMockForCaching();
  CompositorController compositor(document, renderer_);

  // First render: mandatory detector picks up the filter group.
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_FALSE(compositor.snapshotLayerInspectorRows().empty())
      << "Sanity check: mandatory filter detection should have promoted #target on first frame.";

  // Simulate a canvas resize - same code path as the editor's pinch-zoom
  // / window-resize path. `setCanvasSize` calls
  // `invalidateRenderTree()` which wipes every RIC.
  document.setCanvasSize(kTestSvgDefaultSize.x * 2, kTestSvgDefaultSize.y * 2);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize * 2});

  // The filter group must still be promoted after the resize-driven
  // render. Without the fix, the snapshot returns zero rows because
  // the detector ran before prepare and saw an empty RIC view.
  const auto rows = compositor.snapshotLayerInspectorRows();
  EXPECT_FALSE(rows.empty())
      << "Canvas resize dropped the mandatory filter layer (detector ran against empty RICs).";
  bool sawFilterAfterResize = false;
  for (const auto& row : rows) {
    if ((row.fallbackReasons & FallbackReason::Filter) != FallbackReason::None) {
      sawFilterAfterResize = true;
    }
  }
  EXPECT_TRUE(sawFilterAfterResize)
      << "Filter-bearing layer should still be promoted after canvas resize.";
}

TEST_F(CompositorControllerTest, DeferredFirstFrameWarmupDoesNotDelayPresentableDraw) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="f"><feGaussianBlur stdDeviation="2"/></filter>
    </defs>
    <g id="target" filter="url(#f)">
      <rect x="0" y="0" width="10" height="10" fill="red" />
    </g>
  )svg");

  configureMockForCaching(std::chrono::milliseconds(10));
  CompositorConfig config;
  config.deferFirstFrameWarmup = true;
  CompositorController compositor(document, renderer_, config);

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  EXPECT_EQ(compositor.lastRenderFrameStats().firstFrameWarmupMs, 0.0)
      << "A correct first-frame draw is already presentable; retained-cache warmup must not hold "
         "that frame behind offscreen work.";
  ASSERT_TRUE(compositor.hasPendingFirstFrameWarmup());

  CancellationToken cancellation;
  EXPECT_TRUE(compositor.warmPendingFirstFrameCaches(cancellation));
  EXPECT_FALSE(compositor.hasPendingFirstFrameWarmup());
  EXPECT_GT(compositor.lastRenderFrameStats().firstFrameWarmupMs, 0.0);
}

TEST_F(CompositorControllerTest, SnapshotLayerInspectorRowsFormatsFallbackReasons) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="f"><feGaussianBlur stdDeviation="2"/></filter>
    </defs>
    <g id="target" filter="url(#f)">
      <rect x="0" y="0" width="10" height="10" fill="red" />
    </g>
  )svg");

  configureMockForCaching();
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  CompositorController compositor(document, renderer_);
  // Filter-bearing entities are auto-promoted by MandatoryHintDetector;
  // drive a frame to let it run.
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto rows = compositor.snapshotLayerInspectorRows();
  ASSERT_FALSE(rows.empty());

  // At least one row should have the Filter fallback flag set, with the
  // string representation matching the FallbackReasonToString output.
  bool sawFilter = false;
  for (const auto& row : rows) {
    if ((row.fallbackReasons & FallbackReason::Filter) != FallbackReason::None) {
      sawFilter = true;
      EXPECT_NE(row.fallbackReasonsText.find("Filter"), std::string::npos)
          << "fallbackReasonsText='" << row.fallbackReasonsText << "'";
    }
  }
  EXPECT_TRUE(sawFilter);
}

TEST_F(CompositorControllerTest, ResetAllLayersAllowsRepromotion) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  configureMockForCaching();

  EXPECT_TRUE(compositor.promoteEntity(entity));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  compositor.resetAllLayers();
  EXPECT_EQ(compositor.layerCount(), 0u);

  // Re-promote after reset should work.
  EXPECT_TRUE(compositor.promoteEntity(entity));
  EXPECT_EQ(compositor.layerCount(), 1u);
  EXPECT_TRUE(compositor.isPromoted(entity));
}

TEST_F(CompositorControllerTest, BuildStructuralEntityRemapMapsEquivalentTrees) {
  SVGDocument oldDocument = makeDocument(R"svg(
    <g id="parent">
      <rect id="target" x="1" y="2" width="10" height="10" fill="red" />
      <circle cx="20" cy="20" r="5" />
    </g>
  )svg");
  SVGDocument newDocument = makeDocument(R"svg(
    <g id="parent">
      <rect id="target" x="3" y="4" width="20" height="20" fill="blue" />
      <circle cx="25" cy="25" r="6" />
    </g>
  )svg");

  auto oldParent = oldDocument.querySelector("#parent");
  auto oldTarget = oldDocument.querySelector("#target");
  auto newParent = newDocument.querySelector("#parent");
  auto newTarget = newDocument.querySelector("#target");
  ASSERT_TRUE(oldParent.has_value());
  ASSERT_TRUE(oldTarget.has_value());
  ASSERT_TRUE(newParent.has_value());
  ASSERT_TRUE(newTarget.has_value());

  const auto remap = BuildStructuralEntityRemap(oldDocument, newDocument);

  ASSERT_FALSE(remap.empty());
  EXPECT_EQ(remap.at(oldDocument.svgElement().unsafeEntityHandle().entity()),
            newDocument.svgElement().unsafeEntityHandle().entity());
  EXPECT_EQ(remap.at(oldParent->unsafeEntityHandle().entity()),
            newParent->unsafeEntityHandle().entity());
  EXPECT_EQ(remap.at(oldTarget->unsafeEntityHandle().entity()),
            newTarget->unsafeEntityHandle().entity());
}

TEST_F(CompositorControllerTest, BuildStructuralEntityRemapRejectsStructuralMismatches) {
  SVGDocument oldDocument = makeDocument(R"svg(
    <g id="parent">
      <rect id="target" width="10" height="10" fill="red" />
    </g>
  )svg");

  SVGDocument tagMismatch = makeDocument(R"svg(
    <g id="parent">
      <circle id="target" cx="5" cy="5" r="5" fill="red" />
    </g>
  )svg");
  SVGDocument idMismatch = makeDocument(R"svg(
    <g id="parent">
      <rect id="other" width="10" height="10" fill="red" />
    </g>
  )svg");
  SVGDocument childCountMismatch = makeDocument(R"svg(
    <g id="parent">
      <rect id="target" width="10" height="10" fill="red" />
      <rect id="extra" width="5" height="5" fill="blue" />
    </g>
  )svg");

  EXPECT_TRUE(BuildStructuralEntityRemap(oldDocument, tagMismatch).empty());
  EXPECT_TRUE(BuildStructuralEntityRemap(oldDocument, idMismatch).empty());
  EXPECT_TRUE(BuildStructuralEntityRemap(oldDocument, childCountMismatch).empty());
}

TEST_F(CompositorControllerTest, RemapAfterStructuralReplaceFailsWhenActiveHintIsMissing) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" width="10" height="10" fill="red" />
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity));

  EXPECT_FALSE(compositor.remapAfterStructuralReplace({}));

  compositor.resetAllLayers();
}

TEST_F(CompositorControllerTest, RemapAfterStructuralReplaceFailsWhenMandatoryLayerIsMissing) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="blur"><feGaussianBlur stdDeviation="2" /></filter>
    </defs>
    <g id="target" filter="url(#blur)">
      <rect width="10" height="10" fill="red" />
    </g>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  configureMockForCaching();
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_NE(compositor.findLayerForTest(entity), nullptr)
      << "test setup requires a mandatory filter layer";

  EXPECT_FALSE(compositor.remapAfterStructuralReplace({}));

  compositor.resetAllLayers();
}

TEST_F(CompositorControllerTest, RemapAfterStructuralReplaceFailsWhenLayerRangeIsPartial) {
  SVGDocument document = makeDocument(R"svg(
    <g id="group">
      <rect id="child" width="10" height="10" fill="red" />
    </g>
  )svg");

  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warningSink);

  auto group = document.querySelector("#group");
  ASSERT_TRUE(group.has_value());
  const Entity groupEntity = group->unsafeEntityHandle().entity();

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(groupEntity));
  const CompositorLayer* layer = compositor.findLayerForTest(groupEntity);
  ASSERT_NE(layer, nullptr);
  ASSERT_NE(layer->lastEntity(), groupEntity) << "test setup needs a widened group paint range";

  EXPECT_FALSE(compositor.remapAfterStructuralReplace({{groupEntity, groupEntity}}));

  compositor.resetAllLayers();
}

// Tile rasterization pools its offscreen renderer: the first acquisition of a
// compositor's lifetime constructs an instance and every later tile reuses
// it. The pre-pool behavior (one construct + teardown per tile) is what made
// multi-tile size-commit frames hitch on the browser backend - each teardown
// blocks on two GPU-idle device polls - so a regression here is a direct
// reintroduction of that hitch.
TEST_F(CompositorControllerTest, PooledOffscreenIsReusedAcrossTilesAndFrames) {
  configureMockForCaching();
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" width="20" height="20" fill="red" />
    <rect id="b" x="30" width="20" height="20" fill="green" />
    <rect id="c" x="60" width="20" height="20" fill="blue" />
  )svg");
  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(a->unsafeEntityHandle().entity()));
  ASSERT_TRUE(compositor.promoteEntity(b->unsafeEntityHandle().entity()));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto firstFrame = compositor.lastRenderFrameStats();
  EXPECT_EQ(firstFrame.offscreenCreateCount, 1)
      << "the first frame constructs exactly one offscreen instance (the support probe), "
         "then every tile reuses it";
  EXPECT_GE(firstFrame.offscreenRecycleCount, 2) << "later tiles must draw on the pooled instance";

  // A canvas size change invalidates every cached tile; the full re-rasterize
  // must still not construct a new offscreen instance.
  compositor.renderFrame(RenderViewport{Vector2i(kTestSvgDefaultSize.x / 2,  //
                                                 kTestSvgDefaultSize.y / 2)});
  const auto secondFrame = compositor.lastRenderFrameStats();
  EXPECT_EQ(secondFrame.offscreenCreateCount, 0)
      << "steady-state frames rasterize every tile on the pooled instance";
  EXPECT_GE(secondFrame.offscreenRecycleCount, 2);
}

// `CompositorConfig::yieldBetweenTiles` fires exactly once per rasterized
// tile, after that tile's timing stamp. The browser worker installs a bounded
// event-loop yield here because pooled offscreen renderers removed the
// per-tile teardown suspensions that used to (incidentally) service canvas
// size commits and WebGPU callbacks mid-pass.
TEST_F(CompositorControllerTest, YieldBetweenTilesFiresPerRasterizedTile) {
  configureMockForCaching();
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" width="20" height="20" fill="red" />
    <rect id="b" x="30" width="20" height="20" fill="green" />
  )svg");
  auto a = document.querySelector("#a");
  ASSERT_TRUE(a.has_value());

  int yieldCount = 0;
  CompositorConfig config;
  config.yieldBetweenTiles = [&yieldCount]() { ++yieldCount; };
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(a->unsafeEntityHandle().entity()));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto stats = compositor.lastRenderFrameStats();
  EXPECT_EQ(yieldCount, stats.immediateTileCount + stats.cachedTileCount)
      << "one yield per rasterized tile (empty segments neither rasterize nor yield)";
  EXPECT_GT(yieldCount, 0) << "test setup must rasterize at least one tile";

  // A clean frame rasterizes nothing and must not yield.
  const int yieldsAfterFirstFrame = yieldCount;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_EQ(yieldCount, yieldsAfterFirstFrame);
}

// A cancellation delivered AT the between-tiles safe point (exactly how the
// browser worker receives a superseding viewport request during the yield)
// stops the pass at the next tile boundary, keeps the cleanly-recycled pooled
// instance, and lets the following frame finish the remaining tiles without
// constructing a new offscreen renderer.
TEST_F(CompositorControllerTest, CancellationAtYieldSafePointPreservesPooledOffscreen) {
  configureMockForCaching();
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" width="20" height="20" fill="red" />
    <rect id="b" x="30" width="20" height="20" fill="green" />
    <rect id="c" x="60" width="20" height="20" fill="blue" />
  )svg");
  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());

  CancellationToken token;
  CompositorConfig config;
  config.yieldBetweenTiles = [&token]() { token.cancel(); };
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(a->unsafeEntityHandle().entity()));
  ASSERT_TRUE(compositor.promoteEntity(b->unsafeEntityHandle().entity()));

  EXPECT_FALSE(compositor.renderFrame(RenderViewport{kTestSvgDefaultSize}, token))
      << "the yield-delivered cancellation must stop the pass";
  const auto cancelledFrame = compositor.lastRenderFrameStats();
  EXPECT_LE(cancelledFrame.offscreenCreateCount, 1);

  // The interrupted pass recycled its last tile's instance before yielding;
  // the completion frame reuses it for every remaining tile.
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto completionFrame = compositor.lastRenderFrameStats();
  EXPECT_EQ(completionFrame.offscreenCreateCount, 0)
      << "a safe-point cancellation must not discard the pooled offscreen instance";
}

// A GPU texture allocation failure (surface budget exhaustion at large
// viewports, device loss, or driver OOM) must not abort the editor. The
// failed tile stays dirty and the next frame retries, so a 5892x3260 first
// frame that exceeds the per-frame budget makes incremental progress instead
// of crashing in `rasterizeLayer`.
TEST_F(CompositorControllerTest, NullTextureSnapshotLeavesLayerDirtyForRetry) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="100" height="100" fill="white" />
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  auto failTexture = std::make_shared<bool>(true);
  ON_CALL(renderer_, requiresTextureSnapshotPresentation()).WillByDefault(::testing::Return(true));
  ON_CALL(renderer_, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(true));
  ON_CALL(renderer_, createOffscreenInstance()).WillByDefault([failTexture]() {
    auto offscreen = std::make_unique<NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, requiresTextureSnapshotPresentation())
        .WillByDefault(::testing::Return(true));
    ON_CALL(*offscreen, takeTextureSnapshot()).WillByDefault([failTexture]() {
      if (*failTexture) {
        return std::shared_ptr<const RendererTextureSnapshot>{nullptr};
      }
      return std::shared_ptr<const RendererTextureSnapshot>(
          std::make_shared<FakeTextureSnapshot>(Vector2i(32, 32)));
    });
    ON_CALL(*offscreen, createOffscreenInstance()).WillByDefault([]() { return nullptr; });
    return offscreen;
  });

  CompositorConfig config;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  // First frame fails texture allocation but must not abort.
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto rowsAfterFailure = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterFailure.size(), 1u);
  EXPECT_FALSE(rowsAfterFailure.front().hasValidBitmap)
      << "failed allocation must leave the layer without a payload";
  EXPECT_TRUE(rowsAfterFailure.front().dirty) << "failed allocation must leave the layer dirty";
  EXPECT_FALSE(compositor.hasCompleteTileSetForPresentation());

  // Retry succeeds once allocation works again.
  *failTexture = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto rowsAfterRetry = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterRetry.size(), 1u);
  EXPECT_TRUE(rowsAfterRetry.front().hasValidBitmap);
  EXPECT_FALSE(rowsAfterRetry.front().dirty);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
}

// Segment allocation failures follow the same contract: the slot stays dirty
// and the next frame completes it, instead of aborting in
// `rasterizeDirtyStaticSegments`.
TEST_F(CompositorControllerTest, NullTextureSnapshotLeavesSegmentsDirtyForRetry) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="100" height="100" fill="white" />
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  auto failTexture = std::make_shared<bool>(true);
  ON_CALL(renderer_, requiresTextureSnapshotPresentation()).WillByDefault(::testing::Return(true));
  ON_CALL(renderer_, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(true));
  ON_CALL(renderer_, createOffscreenInstance()).WillByDefault([failTexture]() {
    auto offscreen = std::make_unique<NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, requiresTextureSnapshotPresentation())
        .WillByDefault(::testing::Return(true));
    ON_CALL(*offscreen, takeTextureSnapshot()).WillByDefault([failTexture]() {
      if (*failTexture) {
        return std::shared_ptr<const RendererTextureSnapshot>{nullptr};
      }
      return std::shared_ptr<const RendererTextureSnapshot>(
          std::make_shared<FakeTextureSnapshot>(Vector2i(32, 32)));
    });
    ON_CALL(*offscreen, createOffscreenInstance()).WillByDefault([]() { return nullptr; });
    return offscreen;
  });

  CompositorConfig config;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, renderer_, config);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto segmentsAfterFailure = compositor.snapshotSegmentInspectorRows();
  const bool anyDirtyAfterFailure =
      std::any_of(segmentsAfterFailure.begin(), segmentsAfterFailure.end(),
                  [](const auto& row) { return row.dirty; });
  EXPECT_TRUE(anyDirtyAfterFailure)
      << "failed allocation must leave at least one segment dirty for retry";
  EXPECT_FALSE(compositor.hasCompleteTileSetForPresentation());

  *failTexture = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto segmentsAfterRetry = compositor.snapshotSegmentInspectorRows();
  const bool anyDirtyAfterRetry = std::any_of(segmentsAfterRetry.begin(), segmentsAfterRetry.end(),
                                              [](const auto& row) { return row.dirty; });
  EXPECT_FALSE(anyDirtyAfterRetry) << "retry must complete all dirty segments";
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
}

// A null device (offscreen creation always fails) latches offscreen support
// off and falls back to flat presentation instead of aborting. The probe in
// `warmFirstFrameCaches` / `renderFrameImpl` retains this latch, so there is
// no per-frame retry; the test pins the graceful flat fallback.
TEST_F(CompositorControllerTest, NullOffscreenFallsBackToFlatWithoutCrash) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="0" y="0" width="10" height="10" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  ON_CALL(renderer_, requiresTextureSnapshotPresentation()).WillByDefault(::testing::Return(true));
  ON_CALL(renderer_, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(true));
  ON_CALL(renderer_, createOffscreenInstance()).WillByDefault([]() {
    return std::unique_ptr<RendererInterface>{nullptr};
  });

  CompositorController compositor(document, renderer_);
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  // Neither frame may abort; layers stay unrasterized under flat fallback.
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto rowsAfterFirst = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterFirst.size(), 1u);
  EXPECT_FALSE(rowsAfterFirst.front().hasValidBitmap);
  EXPECT_TRUE(rowsAfterFirst.front().dirty);

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto rowsAfterSecond = compositor.snapshotLayerInspectorRows();
  ASSERT_EQ(rowsAfterSecond.size(), 1u);
  EXPECT_FALSE(rowsAfterSecond.front().hasValidBitmap);
  EXPECT_TRUE(compositor.composedFrameStandsInForTiles())
      << "the flat frame of a renderer without offscreens is the whole document";
}

namespace {

// Shared knobs for offscreen mocks that model a GPU texture allocation
// failure under the per-frame surface budget.
struct TextureFailureState {
  bool failTexture = true;
  bool budgetRejected = false;
  int snapshotAttempts = 0;
  int failOnSnapshotAttempt = 0;
  /// Whether tiles are CPU bitmaps, which report a failed snapshot as an empty bitmap.
  bool cpuTiles = false;
};

// Offscreen renderer whose texture snapshot fails while the shared surface
// budget reports a rejection, counting every attempt so tests can assert
// how many tiles a frame tried to allocate.
class BudgetAwareOffscreen : public NiceMock<MockRendererInterface> {
public:
  explicit BudgetAwareOffscreen(std::shared_ptr<TextureFailureState> state)
      : state_(std::move(state)) {
    ON_CALL(*this, requiresTextureSnapshotPresentation())
        .WillByDefault(::testing::Return(!state_->cpuTiles));
    ON_CALL(*this, takeTextureSnapshot()).WillByDefault([this]() {
      ++state_->snapshotAttempts;
      if (state_->failTexture || state_->snapshotAttempts == state_->failOnSnapshotAttempt) {
        return std::shared_ptr<const RendererTextureSnapshot>{nullptr};
      }
      return std::shared_ptr<const RendererTextureSnapshot>(
          std::make_shared<FakeTextureSnapshot>(Vector2i(32, 32)));
    });
    ON_CALL(*this, takeSnapshot()).WillByDefault([this]() {
      ++state_->snapshotAttempts;
      if (state_->failTexture || state_->snapshotAttempts == state_->failOnSnapshotAttempt) {
        return RendererBitmap{};
      }
      return MockRendererInterface::makeDummyBitmap();
    });
    ON_CALL(*this, createOffscreenInstance()).WillByDefault([]() { return nullptr; });
  }

  RendererResourceStats resourceStats() const override {
    RendererResourceStats stats;
    stats.surfaceBudgetSupported = true;
    stats.surfaceBudgetRejected = state_->budgetRejected;
    return stats;
  }

private:
  std::shared_ptr<TextureFailureState> state_;
};

// Main renderer that requires texture presentation and counts CPU bitmap
// uploads, which the compose step must never issue in that mode.
class TextureModeMainRenderer : public NiceMock<MockRendererInterface> {
public:
  TextureModeMainRenderer() {
    ON_CALL(*this, requiresTextureSnapshotPresentation()).WillByDefault(::testing::Return(true));
    ON_CALL(*this, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(true));
  }

  void drawBitmap(const RendererBitmap& /*bitmap*/, const ImageParams& /*params*/) override {
    ++drawBitmapCalls;
  }

  int drawBitmapCalls = 0;
};

void ConfigureBudgetAwareOffscreens(MockRendererInterface& mainRenderer,
                                    std::shared_ptr<TextureFailureState> state) {
  ON_CALL(mainRenderer, requiresTextureSnapshotPresentation())
      .WillByDefault(::testing::Return(!state->cpuTiles));
  ON_CALL(mainRenderer, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(true));
  ON_CALL(mainRenderer, createOffscreenInstance()).WillByDefault([state]() {
    return std::make_unique<BudgetAwareOffscreen>(state);
  });
}

CompositorConfig CachedLayersOnlyConfig() {
  CompositorConfig config;
  config.immediateStaticSpans = false;
  config.dynamicImmediateStaticSpans = false;
  return config;
}

}  // namespace

namespace {

class GpuCompositionCpuHandoffRenderer : public NiceMock<MockRendererInterface> {
public:
  bool supportsTextureSnapshotCompositing() const override { return true; }

  void drawBitmap(const RendererBitmap&, const ImageParams&) override { ++bitmapUploads; }

  int bitmapUploads = 0;
};

}  // namespace

class CompositorGpuCompositionCpuHandoffTest : public CompositorControllerTest {
protected:
  void configureGpuOffscreens(bool failTexture = false) {
    ON_CALL(mainRenderer_, requiresTextureSnapshotPresentation())
        .WillByDefault(::testing::Return(false));
    ON_CALL(mainRenderer_, drawTextureSnapshot(_, _, _, _))
        .WillByDefault([this](const RendererTextureSnapshot&, const Box2d&, double, bool) {
          ++textureDraws_;
          return true;
        });
    ON_CALL(mainRenderer_, createOffscreenInstance()).WillByDefault([this, failTexture]() {
      auto offscreen = std::make_unique<GpuCompositionCpuHandoffRenderer>();
      ON_CALL(*offscreen, requiresTextureSnapshotPresentation())
          .WillByDefault(::testing::Return(false));
      EXPECT_CALL(*offscreen, takeSnapshot()).Times(0);
      ON_CALL(*offscreen, takeSnapshot()).WillByDefault([]() {
        return MockRendererInterface::makeDummyBitmap();
      });
      ON_CALL(*offscreen, takeTextureSnapshot()).WillByDefault([this, failTexture]() {
        ++textureCaptures_;
        return failTexture ? std::shared_ptr<const RendererTextureSnapshot>{}
                           : std::make_shared<FakeTextureSnapshot>(Vector2i(32, 32));
      });
      return offscreen;
    });
  }

  GpuCompositionCpuHandoffRenderer mainRenderer_;
  int textureCaptures_ = 0;
  int textureDraws_ = 0;
};

TEST_F(CompositorGpuCompositionCpuHandoffTest, ComposesGpuTilesWithoutReadbackOrUpload) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
    <rect x="50" y="10" width="20" height="20" fill="blue" />
  )svg");
  configureGpuOffscreens();
  CompositorController compositor(document, mainRenderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(
      compositor.promoteEntity(document.querySelector("#target")->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  EXPECT_THAT(textureCaptures_, Gt(0));
  EXPECT_THAT(textureDraws_, Gt(0));
  EXPECT_THAT(mainRenderer_.bitmapUploads, Eq(0));
  const auto tiles = compositor.snapshotTilesForUpload();
  ASSERT_THAT(tiles, ::testing::Not(::testing::IsEmpty()));
  EXPECT_THAT(tiles, Each(AllOf(Field(&CompositorTile::textureSnapshot, Ne(nullptr)),
                                Field(&CompositorTile::bitmap,
                                      ::testing::Property(&RendererBitmap::empty, true)))));
}

TEST_F(CompositorGpuCompositionCpuHandoffTest, FailedGpuCaptureDoesNotFallBackToReadback) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  configureGpuOffscreens(/*failTexture=*/true);
  CompositorController compositor(document, mainRenderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(
      compositor.promoteEntity(document.querySelector("#target")->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  EXPECT_THAT(textureCaptures_, Gt(0));
  EXPECT_THAT(mainRenderer_.bitmapUploads, Eq(0));
  EXPECT_FALSE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_THAT(compositor.lastRenderFrameStats().textureAllocationFailureCount, Gt(0));
}

TEST_F(CompositorGpuCompositionCpuHandoffTest, UnchangedImmediateSpanKeepsGpuPayload) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="5" y="25" width="10" height="10" fill="green" />
    <rect x="5" y="5" width="10" height="10" fill="red" />
    <rect x="25" y="5" width="10" height="10" fill="blue" />
  )svg");
  configureGpuOffscreens();
  CompositorConfig config;
  config.immediateStaticSpans = true;
  config.dynamicImmediateStaticSpans = false;
  CompositorController compositor(document, mainRenderer_, config);
  ASSERT_TRUE(
      compositor.promoteEntity(document.querySelector("#target")->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_THAT(compositor.snapshotStaticSpanPlansForTesting(),
              Contains(Field(&StaticSpanPlan::mode, StaticSpanMode::Immediate)));
  const int captures = textureCaptures_;
  const auto firstTiles = compositor.snapshotTilesForUpload();
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(textureCaptures_, Eq(captures));
  const auto secondTiles = compositor.snapshotTilesForUpload();
  ASSERT_THAT(secondTiles, SizeIs(firstTiles.size()));
  for (size_t index = 0; index < firstTiles.size(); ++index) {
    EXPECT_THAT(secondTiles[index].generation, Eq(firstTiles[index].generation));
    EXPECT_THAT(secondTiles[index].textureSnapshot, Eq(firstTiles[index].textureSnapshot));
  }
}

// On a backend whose tiles are CPU bitmaps, an offscreen that could not read its frame back (a
// failed or timed-out mapping, a lost device, a refused target) returns an empty snapshot. That is
// the same failure the texture path reports as a null snapshot, and it follows the same contract:
// the tile keeps no empty payload, stays dirty, and the next frame retries.
class CompositorControllerCpuSnapshotTest : public CompositorControllerTest {
protected:
  using LayerRow = CompositorController::LayerInspectorRow;
  using SegmentRow = CompositorController::SegmentInspectorRow;

  /// Installs CPU-bitmap offscreens whose snapshot is empty while `*failSnapshot` is true.
  void configureMockForCpuSnapshots(std::shared_ptr<bool> failSnapshot) {
    ON_CALL(renderer_, takeSnapshot()).WillByDefault([]() {
      return MockRendererInterface::makeDummyBitmap();
    });
    ON_CALL(renderer_, createOffscreenInstance()).WillByDefault([failSnapshot]() {
      auto offscreen = std::make_unique<NiceMock<MockRendererInterface>>();
      ON_CALL(*offscreen, takeSnapshot()).WillByDefault([failSnapshot]() {
        if (*failSnapshot) {
          return RendererBitmap{};
        }
        return MockRendererInterface::makeDummyBitmap();
      });
      ON_CALL(*offscreen, createOffscreenInstance()).WillByDefault([]() { return nullptr; });
      return offscreen;
    });
  }
};

TEST_F(CompositorControllerCpuSnapshotTest, EmptySnapshotLeavesLayerDirtyForRetry) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="100" height="100" fill="white" />
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  auto failSnapshot = std::make_shared<bool>(true);
  configureMockForCpuSnapshots(failSnapshot);
  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(
      compositor.snapshotLayerInspectorRows(),
      ElementsAre(AllOf(Field(&LayerRow::hasValidBitmap, false), Field(&LayerRow::dirty, true))))
      << "an empty snapshot must not become the layer's payload, and must leave the layer dirty so "
         "the next frame retries";

  *failSnapshot = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(
      compositor.snapshotLayerInspectorRows(),
      ElementsAre(AllOf(Field(&LayerRow::hasValidBitmap, true), Field(&LayerRow::dirty, false))));
}

TEST_F(CompositorControllerCpuSnapshotTest, EmptySnapshotKeepsTheLayersPreviousPayload) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="100" height="100" fill="white" />
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  auto failSnapshot = std::make_shared<bool>(false);
  configureMockForCpuSnapshots(failSnapshot);
  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto rowsAfterFirst = compositor.snapshotLayerInspectorRows();
  ASSERT_THAT(rowsAfterFirst, ElementsAre(Field(&LayerRow::hasValidBitmap, true)));
  const uint64_t generationAfterFirst = rowsAfterFirst.front().generation;

  // The layer is re-rasterized at the same canvas size, and this time the readback fails.
  *failSnapshot = true;
  compositor.markPromotedLayerDirty(entity);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.snapshotLayerInspectorRows(),
              ElementsAre(AllOf(Field(&LayerRow::hasValidBitmap, true),
                                Field(&LayerRow::generation, generationAfterFirst),
                                Field(&LayerRow::dirty, true))))
      << "a failed readback must keep the layer's last good payload, publish no new generation, "
         "and leave the layer dirty so the next frame retries";
}

TEST_F(CompositorControllerCpuSnapshotTest, EmptySnapshotLeavesSegmentsDirtyForRetry) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="100" height="100" fill="white" />
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();

  auto failSnapshot = std::make_shared<bool>(true);
  configureMockForCpuSnapshots(failSnapshot);
  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.snapshotSegmentInspectorRows(), Contains(Field(&SegmentRow::dirty, true)))
      << "an empty snapshot must leave its segment dirty so the next frame retries";

  *failSnapshot = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.snapshotSegmentInspectorRows(), Each(Field(&SegmentRow::dirty, false)))
      << "retry must complete all dirty segments";
}

TEST_F(CompositorControllerCpuSnapshotTest, EmptySnapshotKeepsASegmentsPreviousPayload) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="background" width="100" height="100" fill="white" />
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto background = document.querySelector("#background");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(background.has_value());
  ASSERT_TRUE(target.has_value());

  auto failSnapshot = std::make_shared<bool>(false);
  configureMockForCpuSnapshots(failSnapshot);
  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto segmentsAfterFirst = compositor.snapshotSegmentInspectorRows();
  ASSERT_THAT(segmentsAfterFirst, Contains(AllOf(Field(&SegmentRow::slotIndex, 0u),
                                                 Field(&SegmentRow::hasValidBitmap, true))));
  ASSERT_EQ(segmentsAfterFirst.front().slotIndex, 0u);
  const uint64_t generationAfterFirst = segmentsAfterFirst.front().generation;

  // The background below the layer changes, so its segment re-rasterizes at the same canvas size,
  // and this time the readback fails.
  *failSnapshot = true;
  background->setAttribute("fill", "blue");
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(
      compositor.snapshotSegmentInspectorRows(),
      Contains(AllOf(Field(&SegmentRow::slotIndex, 0u), Field(&SegmentRow::hasValidBitmap, true),
                     Field(&SegmentRow::generation, generationAfterFirst),
                     Field(&SegmentRow::dirty, true))))
      << "a failed readback must keep the segment's last good payload, publish no new generation, "
         "and leave the segment dirty so the next frame retries";
}

// The CPU form of the failures above: an empty snapshot destroys the offscreen and is counted.
TEST_F(CompositorControllerCpuSnapshotTest, EmptySnapshotDestroysTheOffscreenAndIsCounted) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->cpuTiles = true;
  ConfigureBudgetAwareOffscreens(renderer_, state);

  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.snapshotLayerInspectorRows(), ElementsAre(Field(&LayerRow::dirty, true)));
  EXPECT_THAT(compositor.lastRenderFrameStats().textureAllocationFailureCount, Ge(1));

  state->failTexture = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.snapshotLayerInspectorRows(),
              ElementsAre(Field(&LayerRow::hasValidBitmap, true)));
  EXPECT_THAT(compositor.lastRenderFrameStats().offscreenCreateCount, Eq(1))
      << "the offscreen whose readback failed must be destroyed rather than pooled for reuse";
}

// An empty snapshot the surface budget refused is a budget strike, as on the texture path: two at
// the same canvas size switch the tile to direct compose and stop further attempts.
TEST_F(CompositorControllerCpuSnapshotTest, PersistentBudgetRefusalFallsBackToDirectCompose) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="blur"><feGaussianBlur stdDeviation="1" /></filter></defs>
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" filter="url(#blur)" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->cpuTiles = true;
  state->budgetRejected = true;
  ConfigureBudgetAwareOffscreens(renderer_, state);
  int directDraws = 0;
  ON_CALL(renderer_, drawPath(_, _))
      .WillByDefault([&directDraws](const PathShape&, const StrokeParams&) { ++directDraws; });

  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  for (int frame = 0; frame < 4; ++frame) {
    compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  }
  const int attemptsAfterFallback = state->snapshotAttempts;
  EXPECT_THAT(attemptsAfterFallback, Eq(4));

  const int directDrawsBefore = directDraws;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(state->snapshotAttempts, Eq(attemptsAfterFallback))
      << "tiles refused twice must stop retrying at the same canvas size";
  EXPECT_THAT(directDraws, Gt(directDrawsBefore))
      << "the unfittable layer must be direct-drawn so its content stays visible";
}

// A readback that failed without a budget refusal (a timed-out mapping, a lost device) is no
// strike: the tile is retried every frame and caches its payload once a readback succeeds.
TEST_F(CompositorControllerCpuSnapshotTest, ReadbackFailureWithoutBudgetRefusalOnlyRetries) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->cpuTiles = true;
  ConfigureBudgetAwareOffscreens(renderer_, state);

  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  int attemptsBefore = 0;
  for (int frame = 0; frame < 3; ++frame) {
    compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
    EXPECT_THAT(state->snapshotAttempts, Gt(attemptsBefore))
        << "frame " << frame << " must retry the tile whose readback failed";
    attemptsBefore = state->snapshotAttempts;
  }

  state->failTexture = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(
      compositor.snapshotLayerInspectorRows(),
      ElementsAre(AllOf(Field(&LayerRow::hasValidBitmap, true), Field(&LayerRow::dirty, false))))
      << "a tile whose readbacks failed without a budget refusal keeps caching once one succeeds";
}

// An offscreen whose texture snapshot failed still owns its drawn target, so
// it is the half-drawn state the pool contract excludes: it must be destroyed,
// and the next rasterize must construct a fresh instance.
TEST_F(CompositorControllerTest, NullTextureSnapshotDestroysTheFailedOffscreen) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  ConfigureBudgetAwareOffscreens(renderer_, state);

  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_THAT(compositor.snapshotLayerInspectorRows(),
              ElementsAre(Field(&CompositorController::LayerInspectorRow::dirty, true)));

  state->failTexture = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.snapshotLayerInspectorRows(),
              ElementsAre(Field(&CompositorController::LayerInspectorRow::hasValidBitmap, true)));
  EXPECT_THAT(compositor.lastRenderFrameStats().offscreenCreateCount, Eq(1))
      << "the failed offscreen must be destroyed rather than pooled for reuse";
}

// Allocation failures are observable through frame statistics rather than
// process output: a per-frame count and a controller-lifetime total.
TEST_F(CompositorControllerTest, TextureAllocationFailuresAreCountedInFrameStats) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  ConfigureBudgetAwareOffscreens(renderer_, state);

  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.lastRenderFrameStats().textureAllocationFailureCount, Ge(1));
  const int totalAfterFailure = compositor.lastRenderFrameStats().textureAllocationFailureTotal;
  EXPECT_THAT(totalAfterFailure, Ge(1));

  state->failTexture = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.lastRenderFrameStats().textureAllocationFailureCount, Eq(0));
  EXPECT_THAT(compositor.lastRenderFrameStats().textureAllocationFailureTotal,
              Eq(totalAfterFailure));
}

// The surface budget is shared by every tile in a frame and latches its
// rejection until the next frame scope, so after one rejected allocation the
// remaining tiles cannot succeed this frame. The frame stops attempting them
// and the next frame completes every tile.
TEST_F(CompositorControllerTest, SurfaceBudgetRejectionStopsFurtherTileAttemptsInFrame) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="a" x="0" width="20" height="20" fill="red" />
    <rect id="b" x="30" width="20" height="20" fill="green" />
  )svg");
  auto a = document.querySelector("#a");
  auto b = document.querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->budgetRejected = true;
  ConfigureBudgetAwareOffscreens(renderer_, state);

  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(a->unsafeEntityHandle().entity()));
  ASSERT_TRUE(compositor.promoteEntity(b->unsafeEntityHandle().entity()));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(state->snapshotAttempts, Eq(1))
      << "a latched budget rejection must stop further allocation attempts in the frame";

  state->failTexture = false;
  state->budgetRejected = false;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.snapshotLayerInspectorRows(),
              ::testing::AllOf(
                  SizeIs(2), Each(Field(&CompositorController::LayerInspectorRow::dirty, false))));
  EXPECT_THAT(
      compositor.snapshotSegmentInspectorRows(),
      ::testing::AllOf(SizeIs(Ge(1u)),
                       Each(Field(&CompositorController::SegmentInspectorRow::dirty, false))));
}

TEST_F(CompositorControllerTest, PaintOrderCompletenessRequiresBothLayerAndSegmentPayloads) {
  for (const int failingAttempt : {1, 2}) {
    SCOPED_TRACE(failingAttempt);
    SVGDocument document = makeDocument(R"svg(
      <defs><filter id="blur"><feGaussianBlur stdDeviation="0.2"/></filter></defs>
      <rect width="64" height="64" fill="white"/>
      <rect id="target" x="8" y="8" width="8" height="8" fill="red"
            filter="url(#blur)"/>
    )svg");
    auto target = document.querySelector("#target");
    ASSERT_TRUE(target.has_value());
    const Entity entity = target->unsafeEntityHandle().entity();
    auto state = std::make_shared<TextureFailureState>();
    state->failTexture = false;
    state->budgetRejected = failingAttempt == 2;
    state->failOnSnapshotAttempt = failingAttempt;
    NiceMock<MockRendererInterface> renderer;
    ConfigureBudgetAwareOffscreens(renderer, state);

    CompositorController compositor(document, renderer, CachedLayersOnlyConfig());
    ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));
    compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

    EXPECT_THAT(state->snapshotAttempts, Ge(2));
    const std::vector<CompositorTile> tiles = compositor.snapshotTilesForUpload();
    const auto layer = std::ranges::find(tiles, entity, &CompositorTile::layerEntity);
    ASSERT_NE(layer, tiles.end());
    const bool layerHasPayload = layer->bitmapDims.x > 0 && layer->bitmapDims.y > 0;
    const bool segmentHasPayload = std::ranges::any_of(tiles, [](const CompositorTile& tile) {
      return tile.layerEntity == entt::null && tile.bitmapDims.x > 0 && tile.bitmapDims.y > 0;
    });
    EXPECT_EQ(layerHasPayload, failingAttempt != 1);
    EXPECT_EQ(segmentHasPayload, failingAttempt != 2);
    EXPECT_FALSE(compositor.hasCompletePaintOrderTilePayloads());

    state->failOnSnapshotAttempt = 0;
    compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
    EXPECT_TRUE(compositor.hasCompletePaintOrderTilePayloads());
  }
}

// A tile rejected by two consecutive frames' fresh budgets at the same canvas
// size stops being retried every frame with its content missing: it is
// presented immediately (direct-drawn into the main frame) and no further
// allocations are attempted until the canvas size changes.
TEST_F(CompositorControllerTest, PersistentSurfaceBudgetRejectionFallsBackToDirectCompose) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="blur"><feGaussianBlur stdDeviation="1" /></filter></defs>
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" filter="url(#blur)" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->budgetRejected = true;
  ConfigureBudgetAwareOffscreens(renderer_, state);
  int directDraws = 0;
  ON_CALL(renderer_, drawPath(_, _))
      .WillByDefault([&directDraws](const PathShape&, const StrokeParams&) { ++directDraws; });

  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  // The layer is attempted once per frame; each rejection latches the frame's budget, so the
  // segment slots are attempted only after the layer stops (two more frames, one each).
  for (int frame = 0; frame < 4; ++frame) {
    compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  }
  const int attemptsAfterFallback = state->snapshotAttempts;
  EXPECT_THAT(attemptsAfterFallback, Eq(4));

  const int directDrawsBefore = directDraws;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(state->snapshotAttempts, Eq(attemptsAfterFallback))
      << "tiles rejected twice must stop retrying at the same canvas size";
  EXPECT_THAT(directDraws, Gt(directDrawsBefore))
      << "the unfittable layer must be direct-drawn so its content stays visible";

  // A smaller canvas may fit, so the budget fallback resets and retries.
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize / 2});
  EXPECT_THAT(state->snapshotAttempts, Gt(attemptsAfterFallback));
}

namespace {

/// Main renderer whose frame target the per-frame surface budget can refuse.
class FrameTargetBudgetRenderer : public NiceMock<MockRendererInterface> {
public:
  RendererResourceStats resourceStats() const override {
    RendererResourceStats stats;
    stats.surfaceBudgetSupported = true;
    stats.surfaceBudgetRejected = frameTargetRefused;
    return stats;
  }

  bool frameTargetRefused = false;
};

}  // namespace

// When the frame's budget refuses the frame target, the compose has no surface to draw into. It
// must draw neither the tiles nor any slot directly, and the frame does not stand in for them.
TEST_F(CompositorControllerTest, ComposeDrawsNothingIntoARefusedFrameTarget) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="100" height="100" fill="white" />
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, ::testing::Optional(_));
  auto state = std::make_shared<TextureFailureState>();
  state->failTexture = false;
  FrameTargetBudgetRenderer renderer;
  ConfigureBudgetAwareOffscreens(renderer, state);
  CompositorController compositor(document, renderer, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  renderer.frameTargetRefused = true;
  EXPECT_CALL(renderer, drawTextureSnapshot(_, _, _, _)).Times(0);
  EXPECT_CALL(renderer, drawImage(_, _)).Times(0);
  EXPECT_CALL(renderer, drawPath(_, _)).Times(0);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, Gt(0));
  EXPECT_FALSE(compositor.composedFrameStandsInForTiles());
}

// Once every slot without a tile is one the budget refused twice on its own and the compose draws
// directly, the composed frame is the whole document: the compositor reports that it stands in
// for the incomplete tile set. A frame whose target the budget refuses holds no document and does
// not stand in.
TEST_F(CompositorControllerTest, ComposedFrameStandsInForTilesPresentedDirectly) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="blur"><feGaussianBlur stdDeviation="1" /></filter></defs>
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" filter="url(#blur)" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->budgetRejected = true;
  FrameTargetBudgetRenderer renderer;
  ConfigureBudgetAwareOffscreens(renderer, state);
  int directDraws = 0;
  ON_CALL(renderer, drawPath(_, _))
      .WillByDefault([&directDraws](const PathShape&, const StrokeParams&) { ++directDraws; });

  CompositorController compositor(document, renderer, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  bool standsIn = false;
  for (int frame = 0; frame < 12 && !standsIn; ++frame) {
    compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
    EXPECT_FALSE(compositor.hasCompleteTileSetForPresentation()) << "frame " << frame;
    standsIn = compositor.composedFrameStandsInForTiles();
  }
  ASSERT_TRUE(standsIn) << "every slot is drawn directly, so the composed frame is the document";
  EXPECT_THAT(compositor.lastRenderFrameStats().mainComposeCount, Gt(0));

  const int directDrawsBefore = directDraws;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_TRUE(compositor.composedFrameStandsInForTiles());
  EXPECT_THAT(directDraws, Gt(directDrawsBefore))
      << "each frame draws the directly presented slots";

  renderer.frameTargetRefused = true;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_FALSE(compositor.composedFrameStandsInForTiles())
      << "a frame whose target the budget refused holds no document to present";
}

// A texture allocation failure that is not a budget rejection leaves the layer's
// presentation plan alone: an immediate layer stays immediate and is still
// direct-drawn while its retained payload is missing.
TEST_F(CompositorControllerTest, NonBudgetAllocationFailureKeepsImmediateLayerImmediate) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->failTexture = false;
  ConfigureBudgetAwareOffscreens(renderer_, state);
  int directDraws = 0;
  ON_CALL(renderer_, drawPath(_, _))
      .WillByDefault([&directDraws](const PathShape&, const StrokeParams&) { ++directDraws; });

  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const int directDrawsWhileImmediate = directDraws;
  ASSERT_THAT(directDrawsWhileImmediate, Gt(0)) << "an active-drag rect is presented immediately";

  state->failTexture = true;
  const int directDrawsBefore = directDraws;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(directDraws, Gt(directDrawsBefore))
      << "a non-budget allocation failure must not demote the layer from immediate";
}

// In texture-presentation mode a failed texture draw is not silently repaired
// by a CPU upload: the compose counts it and marks the layer dirty so the next
// frame re-rasterizes the tile.
TEST_F(CompositorControllerTest, ComposeTextureDrawFailureMarksLayerDirtyWithoutCpuFallback) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="blur"><feGaussianBlur stdDeviation="1" /></filter></defs>
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" filter="url(#blur)" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->failTexture = false;
  TextureModeMainRenderer mainRenderer;
  ConfigureBudgetAwareOffscreens(mainRenderer, state);

  CompositorController compositor(document, mainRenderer, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_THAT(compositor.snapshotLayerInspectorRows(),
              ElementsAre(Field(&CompositorController::LayerInspectorRow::hasValidBitmap, true)));
  const int attemptsAfterFirstFrame = state->snapshotAttempts;

  ON_CALL(mainRenderer, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(false));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(compositor.lastRenderFrameStats().composePayloadRefusalCount, Ge(1));
  EXPECT_THAT(mainRenderer.drawBitmapCalls, Eq(0));
  EXPECT_THAT(compositor.snapshotLayerInspectorRows(),
              ElementsAre(Field(&CompositorController::LayerInspectorRow::dirty, true)))
      << "a texture draw failure must schedule a re-rasterize";

  ON_CALL(mainRenderer, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(true));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(state->snapshotAttempts, Gt(attemptsAfterFirstFrame));
  EXPECT_THAT(compositor.snapshotLayerInspectorRows(),
              ElementsAre(Field(&CompositorController::LayerInspectorRow::dirty, false)));
}

// A declined texture draw earns one re-rasterize; if the fresh payload is declined too, the
// tile stops re-rasterizing rather than allocating a new texture every frame.
TEST_F(CompositorControllerTest, RepeatedComposeDeclineStopsReRasterizingAfterTwoStrikes) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="blur"><feGaussianBlur stdDeviation="1" /></filter></defs>
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" filter="url(#blur)" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  auto state = std::make_shared<TextureFailureState>();
  state->failTexture = false;
  TextureModeMainRenderer mainRenderer;
  ConfigureBudgetAwareOffscreens(mainRenderer, state);

  CompositorController compositor(document, mainRenderer, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  ON_CALL(mainRenderer, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(false));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});  // decline 1: marks dirty
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});  // re-raster, decline 2
  const int attemptsAfterTwoDeclines = state->snapshotAttempts;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(state->snapshotAttempts, Eq(attemptsAfterTwoDeclines))
      << "a payload declined twice must not be re-rasterized every frame";
  EXPECT_THAT(compositor.lastRenderFrameStats().composePayloadRefusalCount, Ge(1))
      << "the persistent decline stays observable";

  // A successful draw clears the strikes, so a later decline is retried again.
  ON_CALL(mainRenderer, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(true));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ON_CALL(mainRenderer, drawTextureSnapshot(_, _, _, _)).WillByDefault(::testing::Return(false));
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(state->snapshotAttempts, Gt(attemptsAfterTwoDeclines));
}

// A CPU bitmap payload has no place in texture-presentation mode; uploading
// it per frame is the presentation regression the mode exists to prevent.
// The compose refuses the payload and counts the refusal.
TEST_F(CompositorControllerTest, ComposeRefusesCpuBitmapPayloadInTextureMode) {
  SVGDocument document = makeDocument(R"svg(
    <rect id="target" x="10" y="10" width="20" height="20" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  TextureModeMainRenderer mainRenderer;
  ON_CALL(mainRenderer, createOffscreenInstance()).WillByDefault([]() {
    auto offscreen = std::make_unique<NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, requiresTextureSnapshotPresentation())
        .WillByDefault(::testing::Return(false));
    ON_CALL(*offscreen, takeSnapshot()).WillByDefault([]() {
      return MockRendererInterface::makeDummyBitmap();
    });
    ON_CALL(*offscreen, createOffscreenInstance()).WillByDefault([]() { return nullptr; });
    return offscreen;
  });

  CompositorController compositor(document, mainRenderer, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(target->unsafeEntityHandle().entity()));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  EXPECT_THAT(mainRenderer.drawBitmapCalls, Eq(0))
      << "texture-presentation mode must never upload a CPU bitmap payload";
  EXPECT_THAT(compositor.lastRenderFrameStats().composePayloadRefusalCount, Ge(1));
}

void PrintTo(const CompositorTile& tile, std::ostream* os) {
  *os << "CompositorTile{tileId=" << tile.tileId
      << ", layerEntity=" << entt::to_integral(tile.layerEntity)
      << ", generation=" << tile.generation << ", bitmapDims=" << tile.bitmapDims
      << ", isDragTarget=" << tile.isDragTarget << "}";
}

// A zoom or resize changes the raster every tile is drawn under, so every tile re-rasterizes. When
// those re-rasterizations are refused, a payload drawn for the previous raster is at the wrong
// scale or canvas: publishing it as a tile of the new raster would present it mis-sized. Covered
// for CPU bitmap tiles and texture tiles.
class CompositorControllerRasterChangeTest : public CompositorControllerTest,
                                             public ::testing::WithParamInterface<bool> {
protected:
  /// Installs offscreens whose snapshots fail while `state->failTexture` is true; CPU tiles when
  /// the test parameter is true, texture tiles otherwise.
  std::shared_ptr<TextureFailureState> installFailableOffscreens() {
    auto state = std::make_shared<TextureFailureState>();
    state->failTexture = false;
    state->cpuTiles = GetParam();
    ConfigureBudgetAwareOffscreens(renderer_, state);
    return state;
  }

  static RenderViewport ZoomedViewport() {
    RenderViewport viewport;
    viewport.size = Vector2d(kTestSvgDefaultSize.x * 2.0, kTestSvgDefaultSize.y * 2.0);
    return viewport;
  }
};

MATCHER(CarriesAPayload, "carries a payload") {
  return arg.bitmapDims.x > 0 && arg.bitmapDims.y > 0;
}

MATCHER(CarriesNoPayload, "carries no payload") {
  return arg.bitmapDims.x <= 0 || arg.bitmapDims.y <= 0;
}

TEST_P(CompositorControllerRasterChangeTest, RefusedRerasterizationPublishesNoTileOfTheNewRaster) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="16" height="16" fill="white" />
    <rect id="target" x="4" y="4" width="8" height="8" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();
  auto state = installFailableOffscreens();
  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const std::vector<CompositorTile> firstTiles = compositor.snapshotTilesForUpload();
  ASSERT_THAT(firstTiles,
              AllOf(Contains(AllOf(Field(&CompositorTile::layerEntity, entity), CarriesAPayload())),
                    Contains(AllOf(Field(&CompositorTile::layerEntity, Entity(entt::null)),
                                   CarriesAPayload()))))
      << "the first frame must publish the layer and the static segment";
  const auto firstLayer = std::ranges::find(firstTiles, entity, &CompositorTile::layerEntity);
  ASSERT_NE(firstLayer, firstTiles.end());
  const uint64_t firstGeneration = firstLayer->generation;

  // Zoom in: the canvas doubles and the surface scales by two, and every re-rasterization fails.
  state->failTexture = true;
  compositor.renderFrame(ZoomedViewport(), Transform2d::Scale(2.0));
  EXPECT_THAT(compositor.snapshotTilesForUpload(), Each(CarriesNoPayload()))
      << "a payload drawn for the previous raster must not be published as a tile of the new one";

  state->failTexture = false;
  compositor.renderFrame(ZoomedViewport(), Transform2d::Scale(2.0));
  EXPECT_THAT(compositor.snapshotTilesForUpload(),
              Contains(AllOf(Field(&CompositorTile::layerEntity, entity), CarriesAPayload(),
                             Field(&CompositorTile::generation, Ne(firstGeneration)))))
      << "once re-rasterization succeeds, the layer is published with a payload drawn at the new "
         "raster";
}

// In viewport-bounded rasterization a zoom keeps the output canvas size and changes only the
// canvas-to-surface scale. A payload drawn at the old scale is then at another raster although
// the canvas size matches.
TEST_P(CompositorControllerRasterChangeTest,
       RefusedRerasterizationAtTheSameCanvasSizePublishesNoTileOfTheNewScale) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="16" height="16" fill="white" />
    <rect id="target" x="4" y="4" width="8" height="8" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();
  auto state = installFailableOffscreens();
  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  ASSERT_THAT(compositor.snapshotTilesForUpload(),
              Contains(AllOf(Field(&CompositorTile::layerEntity, entity), CarriesAPayload())));

  state->failTexture = true;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize}, Transform2d::Scale(2.0));
  EXPECT_THAT(compositor.snapshotTilesForUpload(), Each(CarriesNoPayload()))
      << "a payload drawn at the previous scale must not be published at the new one";
}

// A translation-only change of the surface (a pan) moves every tile without changing its scale or
// canvas. A layer whose re-rasterization is refused then keeps its payload, placed by its compose
// offset, as before.
TEST_P(CompositorControllerRasterChangeTest, TranslationOnlyChangeKeepsTheLayerPayload) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="16" height="16" fill="white" />
    <rect id="target" x="4" y="4" width="8" height="8" fill="red" />
  )svg");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->unsafeEntityHandle().entity();
  auto state = installFailableOffscreens();
  CompositorController compositor(document, renderer_, CachedLayersOnlyConfig());
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));

  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  const auto firstTiles = compositor.snapshotTilesForUpload();
  const auto firstLayer =
      std::find_if(firstTiles.begin(), firstTiles.end(),
                   [entity](const CompositorTile& tile) { return tile.layerEntity == entity; });
  ASSERT_NE(firstLayer, firstTiles.end());

  state->failTexture = true;
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize}, Transform2d::Translate(3.0, 2.0));
  EXPECT_THAT(compositor.snapshotTilesForUpload(),
              Contains(AllOf(Field(&CompositorTile::layerEntity, entity), CarriesAPayload(),
                             Field(&CompositorTile::generation, firstLayer->generation))))
      << "a pan keeps the layer's payload when its re-rasterization is refused";
}

INSTANTIATE_TEST_SUITE_P(CpuAndTextureTiles, CompositorControllerRasterChangeTest,
                         ::testing::Bool(), [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "CpuTiles" : "TextureTiles";
                         });

TEST_F(CompositorControllerTest, SnapshotCompositeTilesPropagatesDeferredLayerOpacity) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="16" height="16" fill="white" />
    <g id="translucent" opacity="0.5">
      <rect x="2" y="2" width="8" height="8" fill="red" />
    </g>
    <rect x="12" y="2" width="4" height="4" fill="blue" />
  )svg");

  configureMockForCaching();
  CompositorController compositor(document, renderer_);
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});
  compositor.renderFrame(RenderViewport{kTestSvgDefaultSize});

  const auto inspectorTiles = compositor.snapshotCompositeTiles();
  ASSERT_FALSE(inspectorTiles.empty());

  bool sawTranslucentLayer = false;
  bool sawOpaqueSegment = false;
  for (const auto& tile : inspectorTiles) {
    if (tile.kind == CompositorController::CompositeTileSnapshot::Kind::Layer) {
      EXPECT_DOUBLE_EQ(tile.opacity, 0.5);
      sawTranslucentLayer = true;
    } else if (tile.kind == CompositorController::CompositeTileSnapshot::Kind::Segment) {
      EXPECT_DOUBLE_EQ(tile.opacity, 1.0);
      sawOpaqueSegment = true;
    }
  }
  EXPECT_TRUE(sawTranslucentLayer);
  EXPECT_TRUE(sawOpaqueSegment);
}

}  // namespace donner::svg::compositor
