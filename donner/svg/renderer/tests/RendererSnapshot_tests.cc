#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/renderer/PlacedTextGeometry.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/tests/MockRendererInterface.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/OpenTypeSvgGlyph.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"
#include "embed_resources/PublicSansFont.h"
#include "embed_resources/RobotoFont.h"

using ::testing::_;
using ::testing::AtLeast;

namespace donner::svg {
namespace {

using MockRendererInterface = tests::MockRendererInterface;

SVGDocument MakeDocument(std::string_view svg, Vector2i size = kTestSvgDefaultSize) {
  return instantiateSubtree(svg, parser::SVGParser::Options(), size);
}

std::optional<css::RGBA> SolidFillColor(const PaintParams& paint) {
  const auto* solid = std::get_if<PaintServer::Solid>(&paint.fill);
  if (solid == nullptr) {
    return std::nullopt;
  }

  return solid->color.resolve(paint.currentColor, paint.fillOpacity);
}

const components::PaintResolvedReference* PaintReference(
    const components::ResolvedPaintServer& paint) {
  return std::get_if<components::PaintResolvedReference>(&paint);
}

TEST(RendererSnapshotTests, ReplayingCapturedSnapshotIgnoresLaterDomMutations) {
  SVGDocument document = MakeDocument(R"svg(
    <rect x="1" y="2" width="8" height="6" fill="red" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  ASSERT_GT(snapshot.commandCount(), 0u);
  EXPECT_GE(snapshot.estimatedCommandStorageBytes(), snapshot.commandCount());

  std::optional<SVGElement> maybeRect = document.querySelector("rect");
  ASSERT_TRUE(maybeRect.has_value());
  maybeRect->setAttribute("fill", "blue");

  std::vector<css::RGBA> replayedFills;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).WillRepeatedly([&](const PaintParams& paint) {
    if (std::optional<css::RGBA> color = SolidFillColor(paint)) {
      replayedFills.push_back(*color);
    }
  });
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  driver.draw(snapshot);

  ASSERT_FALSE(replayedFills.empty());
  EXPECT_EQ(replayedFills.back(), css::RGBA(255, 0, 0, 255));
}

TEST(RendererSnapshotTests, LaterSnapshotObservesLaterDomRevision) {
  SVGDocument document = MakeDocument(R"svg(
    <rect x="1" y="2" width="8" height="6" fill="red" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot initialSnapshot = driver.captureRenderSnapshot(document);

  std::optional<SVGElement> maybeRect = document.querySelector("rect");
  ASSERT_TRUE(maybeRect.has_value());
  maybeRect->setAttribute("fill", "blue");

  RenderSnapshot laterSnapshot = driver.captureRenderSnapshot(document);
  EXPECT_GT(laterSnapshot.sourceRevision(), initialSnapshot.sourceRevision());

  std::vector<css::RGBA> replayedFills;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).WillRepeatedly([&](const PaintParams& paint) {
    if (std::optional<css::RGBA> color = SolidFillColor(paint)) {
      replayedFills.push_back(*color);
    }
  });
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  driver.draw(laterSnapshot);

  ASSERT_FALSE(replayedFills.empty());
  EXPECT_EQ(replayedFills.back(), css::RGBA(0, 0, 255, 255));
}

TEST(RendererSnapshotTests, ReplayingSnapshotPreservesMaskType) {
  SVGDocument document = MakeDocument(R"svg(
    <defs>
      <mask id="alpha" style="mask-type: alpha">
        <rect width="8" height="8" fill="black" />
      </mask>
    </defs>
    <rect width="8" height="8" fill="green" mask="url(#alpha)" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);
  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);

  EXPECT_CALL(renderer, pushMask(_, MaskType::Alpha)).Times(1);

  driver.draw(snapshot);
}

TEST(RendererSnapshotTests, ReplayingSnapshotPreservesMaskColorInterpolation) {
  SVGDocument document = MakeDocument(R"svg(
    <defs color-interpolation="linearRGB">
      <mask id="linear"><rect width="8" height="8" fill="#808080" /></mask>
    </defs>
    <rect width="8" height="8" fill="green" mask="url(#linear)" />
  )svg");
  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);
  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_CALL(renderer, pushMask(_, MaskType::Luminance, ColorInterpolation::LinearRGB)).Times(1);
  driver.draw(snapshot);
}

TEST(RendererSnapshotTests, ReplayingSnapshotPreservesMaskCompositeLayers) {
  SVGDocument document = MakeDocument(R"svg(
    <defs>
      <mask id="left" maskUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
        <rect x="0" y="0" width="12" height="16" fill="white" />
      </mask>
      <mask id="right" maskUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
        <rect x="4" y="0" width="12" height="16" fill="white" />
      </mask>
    </defs>
    <rect width="16" height="16" fill="green" style="mask: url(#left) exclude, url(#right)" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);
  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);

  {
    ::testing::InSequence seq;
    EXPECT_CALL(renderer, pushMaskCompositeLayer(MaskCompositeMode::Add)).Times(1);
    EXPECT_CALL(renderer, popMaskCompositeLayer()).Times(1);
    EXPECT_CALL(renderer, pushMaskCompositeLayer(MaskCompositeMode::Exclude)).Times(1);
    EXPECT_CALL(renderer, popMaskCompositeLayer()).Times(1);
  }

  driver.draw(snapshot);
}

TEST(RendererSnapshotTests, ConcurrentDomMutationsCanCompleteWhileSnapshotReplays) {
  SVGDocument document = MakeDocument(R"svg(
    <rect x="1" y="2" width="8" height="6" fill="red" />
  )svg");
  std::optional<SVGElement> maybeRect = document.querySelector("rect");
  ASSERT_TRUE(maybeRect.has_value());
  SVGRectElement rect = maybeRect->cast<SVGRectElement>();
  SVGSVGElement root = document.svgElement();

  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  std::promise<void> replayStarted;
  std::promise<void> releaseReplay;
  std::shared_future<void> releaseReplayFuture = releaseReplay.get_future().share();
  std::atomic<bool> replayCallbackHadWriteAccess = false;

  EXPECT_CALL(renderer, beginFrame(_)).WillOnce([&](const RenderViewport&) {
    replayCallbackHadWriteAccess.store(document.handle()->currentThreadHasWriteAccess(),
                                       std::memory_order_relaxed);
    replayStarted.set_value();
    releaseReplayFuture.wait();
  });
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  std::future<void> renderFinished =
      std::async(std::launch::async, [&]() { driver.draw(document); });

  ASSERT_EQ(replayStarted.get_future().wait_for(std::chrono::seconds(2)),
            std::future_status::ready);

  std::future<void> mutationFinished = std::async(std::launch::async, [&]() {
    rect.setX(Lengthd(42, Lengthd::Unit::None));
    SVGRectElement appended = SVGRectElement::Create(document);
    root.appendChild(appended);
    appended.remove();
  });

  EXPECT_EQ(mutationFinished.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  releaseReplay.set_value();
  EXPECT_EQ(renderFinished.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_FALSE(replayCallbackHadWriteAccess.load(std::memory_order_relaxed));
  rect.withReadAccess([rect](DocumentReadAccess&, EntityHandle) mutable {
    EXPECT_EQ(rect.x(), Lengthd(42, Lengthd::Unit::None));
  });
}

TEST(RendererSnapshotTests, GradientPaintReferencesAreSnapshotOwned) {
  SVGDocument document = MakeDocument(R"svg(
    <defs>
      <linearGradient id="g" x1="0" y1="0" x2="1" y2="0">
        <stop offset="0" stop-color="red" />
        <stop offset="1" stop-color="red" />
      </linearGradient>
    </defs>
    <rect x="1" y="2" width="8" height="6" fill="url(#g) blue" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::optional<SVGElement> maybeGradient = document.querySelector("linearGradient");
  ASSERT_TRUE(maybeGradient.has_value());
  maybeGradient->remove();
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::vector<components::PaintResolvedReference> replayedFillRefs;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).WillRepeatedly([&](const PaintParams& paint) {
    if (const auto* ref = PaintReference(paint.fill)) {
      replayedFillRefs.push_back(*ref);
    }
  });
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  driver.draw(snapshot);

  ASSERT_FALSE(replayedFillRefs.empty());
  const components::PaintResolvedReference& ref = replayedFillRefs.back();
  EXPECT_NE(ref.reference.handle.registry(), &document.registry());

  const auto* gradient = ref.reference.handle.try_get<components::ComputedGradientComponent>();
  ASSERT_NE(gradient, nullptr);
  ASSERT_FALSE(gradient->stops.empty());
  EXPECT_EQ(gradient->stops.front().color.resolve(css::RGBA(0, 0, 0, 255),
                                                  gradient->stops.front().opacity),
            css::RGBA(255, 0, 0, 255));
}

TEST(RendererSnapshotTests, PatternPaintReferencesAreSnapshotOwned) {
  SVGDocument document = MakeDocument(R"svg(
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" width="4" height="4">
        <rect width="4" height="4" fill="red" />
      </pattern>
    </defs>
    <rect x="1" y="2" width="8" height="6" fill="url(#p) green" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::optional<SVGElement> maybePattern = document.querySelector("pattern");
  ASSERT_TRUE(maybePattern.has_value());
  maybePattern->remove();
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::vector<components::PaintResolvedReference> replayedPatternRefs;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).WillRepeatedly([&](const PaintParams& paint) {
    if (const auto* ref = PaintReference(paint.fill);
        ref != nullptr &&
        ref->reference.handle.try_get<components::ComputedPatternComponent>() != nullptr) {
      replayedPatternRefs.push_back(*ref);
    }
  });
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  driver.draw(snapshot);

  ASSERT_FALSE(replayedPatternRefs.empty());
  const components::PaintResolvedReference& ref = replayedPatternRefs.back();
  EXPECT_NE(ref.reference.handle.registry(), &document.registry());
  EXPECT_NE(ref.reference.handle.try_get<components::ComputedPatternComponent>(), nullptr);
}

TEST(RendererSnapshotTests, RejectedPatternTileSkipsRecordedContentAndEndCommand) {
  SVGDocument document = MakeDocument(R"svg(
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" width="4" height="4">
        <rect width="4" height="4" fill="red" />
      </pattern>
    </defs>
    <rect width="8" height="8" fill="url(#p)" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);
  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, beginPatternTile(_, _)).WillOnce(::testing::Return(false));
  EXPECT_CALL(renderer, endPatternTile(_, _)).Times(0);
  EXPECT_CALL(renderer, drawPath(_, _)).Times(1);

  driver.draw(snapshot);
}

// A snapshot replays off the document thread, so no recorded command may hold a handle into the
// live registry. `ImageParams` carries one at capture time (backends key a converted-pixel cache
// off it), so the recorder has to clear it, and the reference audit has to look at it - an audit
// that skipped `DrawImageCommand` would report zero for a snapshot that does hold a live handle.
// No other case in this file draws an `<image>`, so this is the only coverage of either.
TEST(RendererSnapshotTests, ImageSourceEntityIsClearedBeforeReplay) {
  // A 2x2 solid red PNG as a data URI, so the image loads with no external resources.
  SVGDocument document = MakeDocument(R"svg(
    <image id="i" x="0" y="0" width="8" height="8"
           href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAEElEQVR4nGP4z8AARAwQCgAf7gP9i18U1AAAAABJRU5ErkJggg==" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::optional<SVGElement> maybeImage = document.querySelector("image");
  ASSERT_TRUE(maybeImage.has_value());
  maybeImage->remove();
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::vector<ImageParams> replayedImageParams;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, drawImage(_, _))
      .WillRepeatedly([&](const ImageResource&, const ImageParams& params) {
        replayedImageParams.push_back(params);
      });

  driver.draw(snapshot);

  ASSERT_FALSE(replayedImageParams.empty());
  EXPECT_FALSE(static_cast<bool>(replayedImageParams.back().sourceEntity))
      << "a replayed drawImage must not carry a handle into the live document registry";
}

TEST(RendererSnapshotTests, ClipSourceEntityIsClearedBeforeReplay) {
  SVGDocument document = MakeDocument(R"svg(
    <clipPath id="c"><circle cx="8" cy="8" r="6"/></clipPath>
    <rect width="16" height="16" fill="red" clip-path="url(#c)"/>
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_THAT(snapshot.liveRegistryReferenceCountForTesting(document.registry()), testing::Eq(0u))
      << "a recorded clip must not keep a handle into the live document registry";

  std::vector<ResolvedClip> replayedClips;
  EXPECT_CALL(renderer, pushClip(_)).WillRepeatedly([&](const ResolvedClip& clip) {
    replayedClips.push_back(clip);
  });
  driver.draw(snapshot);

  ASSERT_THAT(replayedClips, testing::SizeIs(1));
  EXPECT_THAT(replayedClips.front().clipPaths, testing::SizeIs(1))
      << "Premise: the replayed clip carries its path";
  EXPECT_THAT(replayedClips.front().sourceEntity.entity(), testing::Eq(Entity(entt::null)))
      << "a replayed pushClip must not carry a handle into the live document registry";
}

TEST(RendererSnapshotTests, DecorationCopyRefusalDropsOnlyDecorations) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  using components::DocumentResourceFamilyBudget;
  using components::TextDecorationData;
  using components::TextDecorationOrigin;
  DocumentResourceFamilyBudget::Limits limits;
  limits.geometryBytes = sizeof(TextDecorationData) + sizeof(TextDecorationOrigin);
  auto family = std::make_shared<DocumentResourceFamilyBudget>(limits);
  std::array<TextDecorationOrigin, 1> origins{};
  origins[0].lines = TextDecoration::Underline;
  components::ComputedTextComponent text;
  text.spans.emplace_back();
  text.spans.back().text = "X";
  text.spans.back().end = 1;
  text.spans.back().textDecoration = TextDecoration::Underline;
  text.spans.back().decorations = TextDecorationData::Create(family, origins);
  ASSERT_THAT(text.spans.back().decorations, testing::NotNull());
  ::testing::NiceMock<MockRendererInterface> renderer;
  RenderSnapshot snapshot;
  RenderSnapshotRecorder recorder(snapshot, renderer, RenderSnapshot::kMaximumCapturedFontBytes, 0);
  Registry source;
  recorder.drawText(source, text, TextParams{});
  EXPECT_FALSE(family->securityStats().rejected);
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillOnce([](Registry&, const components::ComputedTextComponent& replay, const TextParams&) {
        ASSERT_EQ(replay.spans.size(), 1u);
        EXPECT_EQ(replay.spans[0].textDecoration, TextDecoration::None);
        EXPECT_THAT(replay.spans[0].decorations, testing::IsNull());
        EXPECT_EQ(replay.spans[0].end, 1u);
      });
  RendererDriver driver(renderer);
  driver.draw(snapshot);
  text.spans.clear();
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::Geometry), 0u);
}

TEST(RendererSnapshotTests, TextRootGlyphSelectionIsSharedOnlyWithinAFontDomain) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Two group draws of one text root share its SVG glyph selection when recorded. Replay shares a
  // rebuilt selection between them only when their faces were captured into a font domain;
  // without one, each draw replays in a temporary registry of its own.
  const auto replayedSelectors = [](std::size_t maximumCapturedFontBytes) {
    ::testing::NiceMock<MockRendererInterface> renderer;
    RenderSnapshot snapshot;
    {
      RenderSnapshotRecorder recorder(snapshot, renderer, maximumCapturedFontBytes);
      Registry source;
      components::ComputedTextComponent text;
      TextParams params;
      params.svgGlyphSelector = std::make_shared<OpenTypeSvgGlyphSelector>();
      recorder.drawText(source, text, params);
      recorder.drawText(source, text, params);
    }
    std::vector<std::shared_ptr<OpenTypeSvgGlyphSelector>> selectors;
    EXPECT_CALL(renderer, drawText(_, _, _))
        .Times(2)
        .WillRepeatedly(
            [&](Registry&, const components::ComputedTextComponent&, const TextParams& params) {
              selectors.push_back(params.svgGlyphSelector);
            });
    RendererDriver driver(renderer);
    driver.draw(snapshot);
    return selectors;
  };

  const auto captured = replayedSelectors(RenderSnapshot::kMaximumCapturedFontBytes);
  ASSERT_THAT(captured, testing::SizeIs(2));
  EXPECT_THAT(captured[0], testing::NotNull());
  EXPECT_THAT(captured[1], testing::Eq(captured[0]));

  const auto refused = replayedSelectors(0);
  ASSERT_THAT(refused, testing::SizeIs(2));
  EXPECT_THAT(refused[0], testing::IsNull());
  EXPECT_THAT(refused[1], testing::IsNull());
}

TEST(RendererSnapshotTests, DecorationMetadataReplaysConcurrentlyWithoutSourceBudget) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto sourceFamily = std::make_shared<components::DocumentResourceFamilyBudget>();
  RenderSnapshot snapshot;
  {
    std::array<components::TextDecorationOrigin, 1> origins{};
    origins[0].lines = TextDecoration::Underline;
    components::ComputedTextComponent text;
    text.spans.emplace_back();
    text.spans.back().textDecoration = TextDecoration::Underline;
    text.spans.back().decorations = components::TextDecorationData::Create(sourceFamily, origins);
    ::testing::NiceMock<MockRendererInterface> renderer;
    RenderSnapshotRecorder recorder(snapshot, renderer);
    Registry source;
    recorder.drawText(source, text, TextParams{});
  }
  EXPECT_EQ(sourceFamily->retainedBytes(components::DocumentResourceFamilyBudget::Kind::Geometry),
            0u);
  const auto replay = [&snapshot]() {
    ::testing::NiceMock<MockRendererInterface> renderer;
    std::size_t count = 0;
    EXPECT_CALL(renderer, drawText(_, _, _))
        .WillOnce([&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
          ASSERT_THAT(text.spans[0].decorations, testing::NotNull());
          count = text.spans[0].decorations->origins().size();
        });
    snapshot.replay(renderer);
    return count;
  };
  auto first = std::async(std::launch::async, replay);
  auto second = std::async(std::launch::async, replay);
  EXPECT_EQ(first.get(), 1u);
  EXPECT_EQ(second.get(), 1u);
  EXPECT_FALSE(sourceFamily->securityStats().rejected);
}

TEST(RendererSnapshotTests, PreparedTextRunsUseFontsFromReplayRegistry) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);
  RenderSnapshot snapshot;
  {
    SVGDocument document = MakeDocument(R"svg(
      <defs><clipPath id="clip"><rect width="200" height="200"/></clipPath></defs>
      <text x="10" y="60" font-family="sans-serif" font-size="48"
            text-decoration="underline" style="text-decoration-thickness:4px">A<tspan clip-path="url(#clip)"
            style="text-decoration:underline;text-decoration-thickness:2px">B</tspan>C</text>
    )svg");
    snapshot = driver.captureRenderSnapshot(document);
    EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);
  }

  std::size_t drawCount = 0;
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly([&](Registry& registry, const components::ComputedTextComponent& text,
                          const TextParams& params) {
        ++drawCount;
        ASSERT_THAT(params.preparedTextDraw, testing::NotNull());
        const auto& fonts = registry.ctx().get<FontManager>();
        for (const TextRun& run : params.preparedTextDraw->runs) {
          if (!run.glyphs.empty()) {
            EXPECT_THAT(fonts.fontData(run.font), testing::Not(testing::IsEmpty()));
          }
        }
        for (const auto& span : text.spans) {
          if (span.decorations) {
            for (const auto& origin : span.decorations->origins()) {
              if (origin.font) {
                EXPECT_THAT(fonts.fontData(origin.font->font), testing::Not(testing::IsEmpty()));
              }
            }
          }
        }
      });

  driver.draw(snapshot);
  EXPECT_GE(drawCount, 2u);
}

TEST(RendererSnapshotTests, PreparedFontsFromDistinctSourceRegistriesKeepSeparateReplayDomains) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  ::testing::NiceMock<MockRendererInterface> renderer;
  RenderSnapshot snapshot;
  {
    Registry first;
    Registry second;
    auto& firstManager = first.ctx().emplace<FontManager>(first);
    auto& secondManager = second.ctx().emplace<FontManager>(second);
    const FontHandle firstFont =
        firstManager.loadFontData(embedded::kPublicSansMediumOtf, FontDataTrust::Trusted);
    const FontHandle secondFont =
        secondManager.loadFontData(embedded::kRobotoRegularTtf, FontDataTrust::Trusted);
    ASSERT_TRUE(static_cast<bool>(firstFont));
    ASSERT_TRUE(static_cast<bool>(secondFont));
    EXPECT_EQ(firstFont.entity(), secondFont.entity());

    RenderSnapshotRecorder recorder(snapshot, renderer);
    const components::ComputedTextComponent text;
    for (const auto [registry, font] :
         {std::pair<Registry*, FontHandle>{&first, firstFont}, {&second, secondFont}}) {
      auto prepared = std::make_shared<PreparedTextDraw>();
      TextRun run;
      run.font = font;
      run.glyphs.push_back(TextGlyph{.glyphIndex = 1});
      prepared->runs.push_back(std::move(run));
      TextParams params;
      params.preparedTextDraw = std::move(prepared);
      recorder.drawText(*registry, text, params);
    }
  }

  EXPECT_FALSE(snapshot.fontPayloadLimitExceeded());
  Registry* firstReplayRegistry = nullptr;
  std::size_t drawCount = 0;
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly([&](Registry& registry, const components::ComputedTextComponent&,
                          const TextParams& params) {
        ASSERT_TRUE(params.preparedTextDraw);
        ASSERT_EQ(params.preparedTextDraw->runs.size(), 1u);
        if (drawCount == 0) {
          firstReplayRegistry = &registry;
        } else {
          EXPECT_NE(&registry, firstReplayRegistry);
        }
        const auto& fonts = registry.ctx().get<FontManager>();
        const auto bytes = fonts.fontData(params.preparedTextDraw->runs.front().font);
        const std::vector<uint8_t> actual(bytes.begin(), bytes.end());
        if (drawCount == 0) {
          EXPECT_EQ(actual, std::vector<uint8_t>(embedded::kPublicSansMediumOtf.begin(),
                                                 embedded::kPublicSansMediumOtf.end()));
        } else {
          EXPECT_EQ(actual, std::vector<uint8_t>(embedded::kRobotoRegularTtf.begin(),
                                                 embedded::kRobotoRegularTtf.end()));
        }
        ++drawCount;
      });

  snapshot.replay(renderer);
  EXPECT_EQ(drawCount, 2u);
}

TEST(RendererSnapshotTests, PreparedFallbackGlyphFontsUseFontsFromReplayRegistry) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  ::testing::NiceMock<MockRendererInterface> renderer;
  RenderSnapshot snapshot;
  {
    Registry source;
    auto& manager = source.ctx().emplace<FontManager>(source);
    const FontHandle primary =
        manager.loadFontData(embedded::kPublicSansMediumOtf, FontDataTrust::Trusted);
    const FontHandle fallback =
        manager.loadFontData(embedded::kRobotoRegularTtf, FontDataTrust::Trusted);
    ASSERT_TRUE(static_cast<bool>(primary));
    ASSERT_TRUE(static_cast<bool>(fallback));

    RenderSnapshotRecorder recorder(snapshot, renderer);
    const components::ComputedTextComponent text;
    auto prepared = std::make_shared<PreparedTextDraw>();
    TextRun run;
    run.font = primary;
    run.glyphs.push_back(TextGlyph{.glyphIndex = 1});
    run.glyphs.push_back(TextGlyph{.glyphIndex = 2, .font = fallback});
    prepared->runs.push_back(std::move(run));
    TextParams params;
    params.preparedTextDraw = std::move(prepared);
    recorder.drawText(source, text, params);
  }

  using Bytes = std::vector<uint8_t>;
  std::vector<Bytes> glyphFaces;
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly([&](Registry& registry, const components::ComputedTextComponent&,
                          const TextParams& params) {
        ASSERT_TRUE(params.preparedTextDraw);
        const auto& fonts = registry.ctx().get<FontManager>();
        for (const TextRun& run : params.preparedTextDraw->runs) {
          for (const TextGlyph& glyph : run.glyphs) {
            const auto bytes = fonts.fontData(GlyphFont(run, glyph));
            glyphFaces.emplace_back(bytes.begin(), bytes.end());
          }
        }
      });

  snapshot.replay(renderer);
  EXPECT_THAT(
      glyphFaces,
      testing::ElementsAre(
          Bytes(embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end()),
          Bytes(embedded::kRobotoRegularTtf.begin(), embedded::kRobotoRegularTtf.end())));
}

TEST(RendererSnapshotTests, FontPayloadLimitRejectsLaterFontWithoutRetainingItsBytes) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  ::testing::NiceMock<MockRendererInterface> renderer;
  RenderSnapshot snapshot;
  {
    Registry source;
    auto& fonts = source.ctx().emplace<FontManager>(source);
    const FontHandle first =
        fonts.loadFontData(embedded::kPublicSansMediumOtf, FontDataTrust::Trusted);
    const FontHandle second =
        fonts.loadFontData(embedded::kRobotoRegularTtf, FontDataTrust::Trusted);
    ASSERT_TRUE(static_cast<bool>(first));
    ASSERT_TRUE(static_cast<bool>(second));

    // Admit the first face plus its bounded identity/payload metadata, but not the second face.
    RenderSnapshotRecorder recorder(snapshot, renderer,
                                    embedded::kPublicSansMediumOtf.size() + 4096);
    const components::ComputedTextComponent text;
    for (const FontHandle font : {first, second}) {
      auto prepared = std::make_shared<PreparedTextDraw>();
      TextRun run;
      run.font = font;
      run.glyphs.push_back(TextGlyph{.glyphIndex = 1});
      // A fallback glyph whose face exceeds the payload limit has no face on replay.
      run.glyphs.push_back(TextGlyph{.glyphIndex = 2, .font = second});
      prepared->runs.push_back(std::move(run));
      TextParams params;
      params.preparedTextDraw = std::move(prepared);
      recorder.drawText(source, text, params);
    }
  }

  EXPECT_TRUE(snapshot.fontPayloadLimitExceeded());
  std::size_t drawCount = 0;
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly([&](Registry& registry, const components::ComputedTextComponent&,
                          const TextParams& params) {
        ASSERT_TRUE(params.preparedTextDraw);
        ASSERT_EQ(params.preparedTextDraw->runs.size(), 1u);
        const auto& fonts = registry.ctx().get<FontManager>();
        const auto bytes = fonts.fontData(params.preparedTextDraw->runs.front().font);
        EXPECT_EQ(bytes.empty(), drawCount == 1);
        // The glyph whose face was not retained is skipped like `.notdef` instead of drawing its
        // glyph id in the run's face.
        std::vector<int> glyphIndices;
        for (const TextGlyph& glyph : params.preparedTextDraw->runs.front().glyphs) {
          glyphIndices.push_back(glyph.glyphIndex);
        }
        EXPECT_THAT(glyphIndices, testing::ElementsAre(1, 0));
        ++drawCount;
      });
  snapshot.replay(renderer);
  EXPECT_EQ(drawCount, 2u);
}

TEST(RendererSnapshotTests, FeImageFragmentReferencesAreClearedBeforeReplay) {
  SVGDocument document = MakeDocument(R"svg(
    <defs>
      <filter id="f">
        <feImage href="#source" />
      </filter>
      <rect id="source" x="0" y="0" width="2" height="2" fill="red" />
    </defs>
    <rect x="1" y="2" width="8" height="6" filter="url(#f)" fill="blue" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::vector<components::FilterGraph> replayedFilterGraphs;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillRepeatedly([&](const components::FilterGraph& filterGraph, const std::optional<Box2d>&) {
        replayedFilterGraphs.push_back(filterGraph);
      });
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  driver.draw(snapshot);

  ASSERT_FALSE(replayedFilterGraphs.empty());
  ASSERT_FALSE(replayedFilterGraphs.front().nodes.empty());
  const auto* image = std::get_if<components::filter_primitive::Image>(
      &replayedFilterGraphs.front().nodes.front().primitive);
  ASSERT_NE(image, nullptr);
  EXPECT_TRUE(image->fragmentId.empty());
  EXPECT_FALSE(image->svgSubDocument);
}

TEST(RendererSnapshotTests, TextPaintReferencesAreSnapshotOwned) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = MakeDocument(R"svg(
    <defs>
      <linearGradient id="g" x1="0" y1="0" x2="1" y2="0">
        <stop offset="0" stop-color="red" />
        <stop offset="1" stop-color="red" />
      </linearGradient>
    </defs>
    <text x="1" y="12" fill="url(#g) blue">Hello</text>
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::optional<SVGElement> maybeGradient = document.querySelector("linearGradient");
  ASSERT_TRUE(maybeGradient.has_value());
  maybeGradient->remove();
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::vector<components::PaintResolvedReference> replayedSpanFillRefs;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly([&](Registry& registry, const components::ComputedTextComponent& text,
                          const TextParams&) {
        EXPECT_NE(&registry, &document.registry());
        for (const auto& span : text.spans) {
          if (const auto* ref = PaintReference(span.resolvedFill)) {
            replayedSpanFillRefs.push_back(*ref);
          }
        }
      });

  driver.draw(snapshot);

  ASSERT_FALSE(replayedSpanFillRefs.empty());
  const components::PaintResolvedReference& ref = replayedSpanFillRefs.back();
  EXPECT_NE(ref.reference.handle.registry(), &document.registry());
  EXPECT_NE(ref.reference.handle.try_get<components::ComputedGradientComponent>(), nullptr);
}

TEST(RendererSnapshotTests, RepeatedUseInstancesShareSnapshotPathPayload) {
  SVGDocument document = MakeDocument(R"svg(
    <defs>
      <path id="shape" d="M 1 2 L 9 2 L 9 8 L 1 8 Z" />
    </defs>
    <use href="#shape" x="0" y="0" fill="red" />
    <use href="#shape" x="2" y="0" fill="green" />
    <use href="#shape" x="4" y="0" fill="blue" />
    <use href="#shape" x="6" y="0" fill="yellow" />
  )svg");

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver(renderer);

  RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_EQ(snapshot.liveRegistryReferenceCountForTesting(document.registry()), 0u);

  std::optional<SVGElement> maybeShape = document.querySelector("#shape");
  ASSERT_TRUE(maybeShape.has_value());
  maybeShape->remove();

  std::vector<const Path*> replayedPathPointers;
  std::vector<std::string> replayedPathData;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, drawPath(_, _))
      .WillRepeatedly([&](const PathShape& shape, const StrokeParams&) {
        ASSERT_NE(shape.path, nullptr);
        replayedPathPointers.push_back(shape.path);
        replayedPathData.push_back(std::string(shape.path->toSVGPathData()));
      });

  driver.draw(snapshot);

  ASSERT_EQ(replayedPathPointers.size(), 4u);
  for (std::size_t i = 1; i < replayedPathPointers.size(); ++i) {
    EXPECT_EQ(replayedPathPointers[i], replayedPathPointers.front());
    EXPECT_EQ(replayedPathData[i], replayedPathData.front());
  }
  EXPECT_EQ(replayedPathData.front(), "M 1 2 L 9 2 L 9 8 L 1 8 Z");
}

TEST(RendererSnapshotTests, DistinctPathsAtReusedAddressDoNotAlias) {
  ::testing::NiceMock<MockRendererInterface> renderer;
  RenderSnapshot snapshot;
  {
    RenderSnapshotRecorder recorder(snapshot, renderer);
    Path localPath =
        PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).closePath().build();
    recorder.drawPath(PathShape{&localPath, FillRule::NonZero}, StrokeParams{});

    localPath = PathBuilder().moveTo({0, 0}).lineTo({20, 0}).lineTo({20, 20}).closePath().build();
    recorder.drawPath(PathShape{&localPath, FillRule::NonZero}, StrokeParams{});
  }

  std::vector<const Path*> replayedPathPointers;
  std::vector<std::string> replayedPathData;
  EXPECT_CALL(renderer, drawPath(_, _))
      .WillRepeatedly([&](const PathShape& shape, const StrokeParams&) {
        ASSERT_NE(shape.path, nullptr);
        replayedPathPointers.push_back(shape.path);
        replayedPathData.push_back(std::string(shape.path->toSVGPathData()));
      });

  snapshot.replay(renderer);

  ASSERT_EQ(replayedPathPointers.size(), 2u);
  EXPECT_NE(replayedPathPointers[0], replayedPathPointers[1]);
  EXPECT_EQ(replayedPathData[0], "M 0 0 L 10 0 L 10 10 Z");
  EXPECT_EQ(replayedPathData[1], "M 0 0 L 20 0 L 20 20 Z");
}

TEST(RendererSnapshotTests, CommandLimitExceededFailsClosedAndClearsRecordedCommands) {
  ::testing::NiceMock<MockRendererInterface> renderer;
  RenderSnapshot snapshot;
  {
    RenderSnapshotRecorder recorder(snapshot, renderer);
    recorder.setMaximumCommandCountForTesting(4u);
    for (int i = 0; i < 10; ++i) {
      recorder.drawRect(Box2d::FromXYWH(0.0, 0.0, 4.0, 4.0), StrokeParams{});
    }
  }

  EXPECT_TRUE(snapshot.commandLimitExceeded());
  EXPECT_EQ(snapshot.commandCount(), 0u);
  EXPECT_CALL(renderer, drawRect(_, _)).Times(0);
  snapshot.replay(renderer);
}

}  // namespace
}  // namespace donner::svg
