/**
 * Tests for RenderingContext: render tree instantiation, hit testing, and bounds queries.
 */

#include "donner/svg/renderer/RenderingContext.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/PackagedResource.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/ComputedClipPathsComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"
#include "donner/svg/graph/RecursionGuard.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/tests/ComputedStyleSnapshot.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/TextTier.h"
#include "embed_resources/PublicSansFont.h"

using testing::ElementsAre;
using testing::Eq;
using testing::Gt;
using testing::Lt;
using testing::NotNull;
using testing::Optional;

namespace donner::svg::components {

namespace {

/// Write \p text to the stderr file descriptor unbuffered, for death-test output matching.
void WriteStderr(std::string_view text) {
  (void)write(STDERR_FILENO, text.data(), text.size());
}

/**
 * Install an application resource session whose provider has no resources, reporting a setup
 * failure on stderr.
 *
 * @param providerQueries Incremented on each provider query, if not null.
 * @return True if the session was installed.
 */
bool InstallUnavailablePackagedResources(int* providerQueries) {
  if (SetPackagedResourceSession(std::make_shared<PackagedResourceSession>(
          [providerQueries](const PackagedResource&) -> ResourceBytes {
            if (providerQueries != nullptr) {
              ++*providerQueries;
            }
            return {};
          }))) {
    return true;
  }
  WriteStderr("setup failed: the resource session is not replaceable\n");
  return false;
}

/**
 * Format the shape-only resource test's observations with a fixed precision.
 *
 * @param rectWidth Width of the `ch`-sized rect.
 * @param warnings Number of preparation warnings.
 * @param providerQueries Number of resource provider queries.
 */
std::string FormatShapeOnlyReport(double rectWidth, size_t warnings, int providerQueries) {
  std::array<char, 128> report{};
  std::snprintf(report.data(), report.size(),
                "[/prepare] rect width: %.1f, warnings: %zu, provider queries: %d", rectWidth,
                warnings, providerQueries);
  return report.data();
}

}  // namespace

class RenderingContextTest : public ::testing::Test {
protected:
  SVGDocument ParseSVG(std::string_view input) {
    ParseWarningSink parseSink;
    auto maybeResult = parser::SVGParser::ParseSVG(input, parseSink);
    EXPECT_THAT(maybeResult, NoParseError());
    return std::move(maybeResult).result();
  }

  /**
   * Find the render-tree instance of the shadow entity instantiated for \p lightHandle (the
   * element in the document tree that a `<use>` shadow instance mirrors). Expects exactly one
   * shadow instance; returns nullptr if none exists.
   */
  static const RenderingInstanceComponent* findShadowInstance(Registry& registry,
                                                              EntityHandle lightHandle) {
    const RenderingInstanceComponent* result = nullptr;
    for (auto view = registry.view<RenderingInstanceComponent>(); auto entity : view) {
      const auto& instance = view.get<RenderingInstanceComponent>(entity);
      if (instance.dataEntity == lightHandle.entity() && entity != lightHandle.entity()) {
        EXPECT_THAT(result, testing::IsNull())
            << "Multiple shadow instances found for the same light entity";
        result = &instance;
      }
    }

    return result;
  }

  ParseWarningSink warningSink_;
};

// --- instantiateRenderTree ---

TEST_F(RenderingContextTest, InstantiateRenderTreeBasic) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="10" y="10" width="80" height="80" fill="red"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
}

TEST_F(RenderingContextTest, ResolvedFillPaintNamesTheIdOfItsServer) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <linearGradient id="a b"><stop stop-color="red"/></linearGradient>
      <linearGradient id="a%20b"><stop stop-color="lime"/></linearGradient>
      <rect width="80" height="80" fill="url(#a%2520b)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
  EXPECT_THAT(document.querySelector("rect")->resolvedFillPaint(),
              Optional(Eq(PaintServer(
                  PaintServer::ElementReference(Reference("#a%2520b"), std::nullopt)))));
}

/// With text built in, `ch` measurement asks for the fallback font once; the recorded miss is
/// final.
const char* ExpectedShapeOnlyReport() {
  return IsTextBuiltIn()
             ? "\\[prepare\\]\\[/prepare\\] rect width: 10\\.0, warnings: 0, provider queries: 1$"
             : "\\[prepare\\]\\[/prepare\\] rect width: 10\\.0, warnings: 0, provider queries: 0$";
}

TEST_F(RenderingContextTest, ShapeOnlyDocumentNeedsNoPackagedFallbackFont) {
  // A re-executed child has no borrowed resource views, so it can install its own session. Any
  // diagnostic printed between the two markers breaks the expected adjacent text.
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        int providerQueries = 0;
        if (!InstallUnavailablePackagedResources(&providerQueries)) {
          std::_Exit(3);
        }
        auto document = ParseSVG(R"(
          <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
            <rect id="r" width="2ch" height="10" font-size="10"/>
            <rect x="20" width="10" height="10"/>
            <circle cx="50" cy="50" r="5"/>
          </svg>
        )");

        WriteStderr("[prepare]");
        RenderingContext ctx(document.registry());
        ctx.instantiateRenderTree(false, warningSink_);
        ctx.instantiateRenderTree(false, warningSink_);
        // Without a font to measure, `ch` is 0.5em per CSS Values.
        const auto* path =
            document.querySelector("#r").value().entityHandle().try_get<ComputedPathComponent>();
        WriteStderr(FormatShapeOnlyReport(path ? path->spline.bounds().width() : -1.0,
                                          warningSink_.warnings().size(), providerQueries));
        std::_Exit(0);
      },
      testing::ExitedWithCode(0), ExpectedShapeOnlyReport());
}

TEST_F(RenderingContextTest, TextDocumentReportsMissingFallbackFontOnce) {
  constexpr std::string_view kTextSvg = R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100"><text y="20">Hi</text></svg>
  )";
  if (!IsTextBuiltIn()) {
    GTEST_SKIP() << "Text is disabled in this renderer variant";
  }

  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        if (!InstallUnavailablePackagedResources(nullptr)) {
          std::_Exit(3);
        }
        auto document = ParseSVG(kTextSvg);
        ParseWarningSink warnings;
        RenderingContext ctx(document.registry());
        ctx.instantiateRenderTree(false, warnings);
        ctx.instantiateRenderTree(false, warnings);

        std::string report = "[warnings]";
        for (const ParseDiagnostic& warning : warnings.warnings()) {
          report += " " + std::string(warning.reason) + ";";
        }
        WriteStderr(report);
        std::_Exit(0);
      },
      testing::ExitedWithCode(0),
      "\\[warnings\\] Packaged fallback font \\(Public Sans\\) is unavailable; text that matches "
      "no @font-face, provider or system font is not rendered;$");
}

TEST_F(RenderingContextTest, InstantiateRenderTreeVerbose) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect width="50" height="50" fill="blue"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(true, warningSink_);
}

TEST_F(RenderingContextTest, InstantiateRenderTreeWarnings) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect width="50" height="50" fill="red"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
}

TEST_F(RenderingContextTest, InstantiateRenderTreeMultipleShapes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <rect x="10" y="10" width="40" height="40" fill="red"/>
      <circle cx="100" cy="100" r="30" fill="blue"/>
      <ellipse cx="160" cy="50" rx="20" ry="30" fill="green"/>
      <line x1="0" y1="0" x2="200" y2="200" stroke="black"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
}

TEST_F(RenderingContextTest, DefsUseBranchesExpandOnlyWhenReferencedByPresentedContent) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <rect id="shape" width="10" height="10" fill="red"/>
        <use id="linked" href="#shape"/>
        <use id="directUnused" href="#shape"/>
        <g><use id="wrappedUnused" href="#shape"/></g>
      </defs>
      <use href="#linked"/>
    </svg>
  )svg");

  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  const auto* budget = document.registry().ctx().find<ShadowTreeResourceBudget>();
  ASSERT_THAT(budget, NotNull());
  EXPECT_THAT(budget->instances(), Eq(1u))
      << "Definition-only uses must not consume the presentation shadow budget";
  EXPECT_THAT(budget->generatedEntities(), Eq(2u));
  EXPECT_THAT(
      findShadowInstance(document.registry(), document.querySelector("#shape")->entityHandle()),
      NotNull())
      << "The visible use must still instantiate the nested definition";
}

// --- Hit testing ---

TEST_F(RenderingContextTest, FindIntersectingHitsRect) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="10" y="10" width="80" height="80" fill="red"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  Entity hit = ctx.findIntersecting(Vector2d(50, 50));
  EXPECT_TRUE(hit != entt::null);
}

TEST_F(RenderingContextTest, FindIntersectingMissesEmptyArea) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="50" y="50" width="40" height="40" fill="red"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  Entity hit = ctx.findIntersecting(Vector2d(5, 5));
  EXPECT_TRUE(hit == entt::null);
}

TEST_F(RenderingContextTest, FindAllIntersecting) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="0" y="0" width="100" height="100" fill="red"/>
      <rect x="25" y="25" width="50" height="50" fill="blue"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  std::vector<Entity> hits = ctx.findAllIntersecting(Vector2d(50, 50));
  EXPECT_THAT(hits.size(), Gt(0u));
}

TEST_F(RenderingContextTest, TextPathHitTestUsesTransformedGlyphBounds) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g transform="translate(50 40)">
        <g transform="scale(2)">
          <path id="p" d="M 0 0 L 20 0" transform="matrix(0 2 -3 0 0 0)"
                transform-origin="10px 0" fill="none" stroke="gray"/>
        </g>
      </g>
      <g transform="translate(10 5)">
        <text id="t" transform="translate(5 15)" font-family="Noto Sans" font-size="12">
          <textPath href="#p" startOffset="25%">AB</textPath>
        </text>
      </g>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  Registry& registry = document.registry();
  if (!registry.ctx().contains<TextEngine>()) {
    GTEST_SKIP() << "Text is disabled in this renderer variant";
  }

  const EntityHandle textHandle = document.querySelector("#t")->unsafeEntityHandle();
  const EntityHandle pathHandle = document.querySelector("#p")->unsafeEntityHandle();
  const Box2d localInkBounds = registry.ctx().get<TextEngine>().computedInkBounds(textHandle);
  ASSERT_FALSE(localInkBounds.isEmpty());

  EXPECT_THAT(ctx.getWorldBounds(pathHandle.entity()),
              Optional(BoxEq(Vector2Near(70.0, 0.0), Vector2Near(70.0, 80.0))));

  const Vector2d localCenter = (localInkBounds.topLeft + localInkBounds.bottomRight) * 0.5;
  const Vector2d worldCenter =
      LayoutSystem().getEntityFromWorldTransform(textHandle).transformPosition(localCenter);
  EXPECT_THAT(worldCenter.x, testing::AllOf(Gt(20.0), Lt(40.0)));
  EXPECT_THAT(ctx.findIntersecting(worldCenter), Eq(textHandle.entity()));
}

// --- World bounds ---

TEST_F(RenderingContextTest, GetWorldBoundsRect) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="10" y="20" width="30" height="40" fill="red"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  auto bounds = ctx.getWorldBounds(element->unsafeEntityHandle().entity());
  ASSERT_TRUE(bounds.has_value());
  EXPECT_NEAR(bounds->topLeft.x, 10.0, 1.0);
  EXPECT_NEAR(bounds->topLeft.y, 20.0, 1.0);
  EXPECT_NEAR(bounds->bottomRight.x, 40.0, 1.0);
  EXPECT_NEAR(bounds->bottomRight.y, 60.0, 1.0);
}

TEST_F(RenderingContextTest, GetWorldBoundsInvalidEntity) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100"/>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  auto bounds = ctx.getWorldBounds(entt::null);
  EXPECT_FALSE(bounds.has_value());
}

// --- Font identity across style recomputes ---

/// Every style recompute re-announces the document's `@font-face` set to the font manager. That
/// must not change which entity a text run's font resolves to: downstream caches (rendered glyph
/// outlines, backend face objects) are keyed on that entity, so a new identity on every unrelated
/// mutation throws all of them away and reloads the same bytes onto a fresh entity, which also
/// charges the aggregate font budget again.
TEST_F(RenderingContextTest, RepeatedRecomputeKeepsResolvedFontIdentityAndBudget) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" x="10" y="120" font-family="TestFont" font-size="24" fill="black">Hello</text>
    </svg>
  )svg");

  Registry& registry = document.registry();

  // Supply the document font through the resource manager, already resolved to bytes. That is the
  // shape the render pass re-announces to the font layer on every recompute; the stylesheet-driven
  // path that produces those bytes is covered separately below.
  css::FontFace face;
  face.familyName = RcString("TestFont");
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.trusted = true;
  source.payload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
  face.sources.push_back(std::move(source));
  registry.ctx().get<ResourceManagerContext>().addFontFaces(
      std::span<const css::FontFace>(&face, 1));

  RenderingContext ctx(registry);
  ctx.instantiateRenderTree(false, warningSink_);

  if (!registry.ctx().contains<FontManager>()) {
    GTEST_SKIP() << "Text is disabled in this renderer variant";
  }

  FontManager& fontManager = registry.ctx().get<FontManager>();
  const FontHandle resolved = fontManager.findFont("TestFont");
  ASSERT_TRUE(static_cast<bool>(resolved));
  ASSERT_NE(resolved, fontManager.fallbackFont())
      << "The document font never resolved, so this test would only be watching the fallback.";
  const size_t loadedFonts = fontManager.numLoadedFonts();
  const size_t loadedBytes = fontManager.loadedFontBytes();

  auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  for (int step = 0; step < 8; ++step) {
    text->setAttribute("x", std::to_string(10 + step));
    ctx.instantiateRenderTree(false, warningSink_);

    EXPECT_EQ(fontManager.findFont("TestFont"), resolved)
        << "The font entity changed on an unrelated mutation, at step " << step;
    EXPECT_EQ(fontManager.numLoadedFonts(), loadedFonts)
        << "A recompute loaded a duplicate font, at step " << step;
    EXPECT_EQ(fontManager.loadedFontBytes(), loadedBytes)
        << "A recompute charged duplicate font bytes, at step " << step;
  }
}

/// The same invariant on the path a real document takes: an `@font-face` rule in a `<style>` block
/// whose `src` has to be fetched and turned into bytes. Every recompute re-announces that rule, so
/// nothing along the chain may treat the re-announcement as a new declaration: re-registering it
/// would re-fetch the source, wrap the bytes in a fresh buffer, and hand the font layer an identity
/// it has never seen, discarding everything cached against the old one.
TEST_F(RenderingContextTest, RepeatedRecomputeKeepsStylesheetFontIdentityAndBudget) {
  const std::string fontUrl =
      "data:font/otf;base64," + EncodeBase64Data(embedded::kPublicSansMediumOtf);
  const std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
           <style>@font-face { font-family: TestFont; src: url()" +
      fontUrl +
      R"(); }</style>
           <text id="t" x="10" y="120" font-family="TestFont" font-size="24">Hello</text>
         </svg>)";

  auto document = ParseSVG(source);
  Registry& registry = document.registry();

  RenderingContext ctx(registry);
  ctx.instantiateRenderTree(false, warningSink_);

  if (!registry.ctx().contains<FontManager>()) {
    GTEST_SKIP() << "Text is disabled in this renderer variant";
  }

  const auto& resourceManager = registry.ctx().get<ResourceManagerContext>();
  ASSERT_EQ(resourceManager.fontFaces().size(), 1u);

  FontManager& fontManager = registry.ctx().get<FontManager>();
  const FontHandle resolved = fontManager.findFont("TestFont");
  ASSERT_TRUE(static_cast<bool>(resolved));
  ASSERT_NE(resolved, fontManager.fallbackFont())
      << "The stylesheet font never resolved, so this test would only be watching the fallback.";
  const size_t loadedFonts = fontManager.numLoadedFonts();
  const size_t loadedBytes = fontManager.loadedFontBytes();

  auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  for (int step = 0; step < 8; ++step) {
    text->setAttribute("x", std::to_string(10 + step));
    ctx.instantiateRenderTree(false, warningSink_);

    EXPECT_EQ(resourceManager.fontFaces().size(), 1u)
        << "The stylesheet's rule was registered again, at step " << step;
    EXPECT_EQ(fontManager.findFont("TestFont"), resolved)
        << "The font entity changed on an unrelated mutation, at step " << step;
    EXPECT_EQ(fontManager.numLoadedFonts(), loadedFonts)
        << "A recompute loaded a duplicate font, at step " << step;
    EXPECT_EQ(fontManager.loadedFontBytes(), loadedBytes)
        << "A recompute charged duplicate font bytes, at step " << step;
  }
}

// --- Invalidation ---

TEST_F(RenderingContextTest, InvalidateAndReinstantiate) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="10" y="10" width="80" height="80" fill="red"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
  ctx.invalidateRenderTree();
  ctx.instantiateRenderTree(false, warningSink_);
}

TEST_F(RenderingContextTest, RebuildSnapshotsNestedShadowHostsBeforeTeardown) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <rect id="leaf" width="10" height="10"/>
        <g id="nested"><use id="inner" href="#leaf"/></g>
      </defs>
      <use id="outer" href="#nested"/>
      <use id="unrelated" href="#leaf" x="20"/>
    </svg>)svg");
  auto& registry = document.registry();
  const Entity leaf = document.querySelector("#leaf")->unsafeEntityHandle().entity();
  const Entity inner = document.querySelector("#inner")->unsafeEntityHandle().entity();
  const Entity nested = document.querySelector("#nested")->unsafeEntityHandle().entity();
  const Entity outer = document.querySelector("#outer")->unsafeEntityHandle().entity();
  const Entity unrelated = document.querySelector("#unrelated")->unsafeEntityHandle().entity();
  RenderingContext context(registry);
  context.instantiateRenderTree(false, warningSink_);

  const size_t expectedRebuiltCount = registry.view<ShadowEntityComponent>().size();
  Entity nestedHost = entt::null;
  for (const Entity entity : registry.view<ShadowEntityComponent>()) {
    if (registry.get<ShadowEntityComponent>(entity).lightEntity == inner) {
      nestedHost = entity;
      break;
    }
  }
  ASSERT_NE(nestedHost, static_cast<Entity>(entt::null));
  ASSERT_FALSE(registry.all_of<ComputedShadowTreeComponent>(nestedHost));

  auto outerComputed = std::move(registry.get<ComputedShadowTreeComponent>(outer));
  registry.remove<ComputedShadowTreeComponent>(outer);
  const Entity nestedGenerated = registry.create();
  registry.emplace<donner::components::TreeComponent>(nestedGenerated,
                                                      xml::XMLQualifiedNameRef("rect"));
  registry.get<donner::components::TreeComponent>(nestedHost)
      .appendChild(registry, nestedGenerated);
  registry.emplace<ShadowEntityComponent>(nestedGenerated, ShadowEntityComponent{leaf});
  auto& nestedComputed = registry.emplace<ComputedShadowTreeComponent>(nestedHost);
  nestedComputed.mainBranch =
      ComputedShadowTreeComponent::BranchStorage{ShadowBranchType::Main, leaf, {nestedGenerated}};
  registry.emplace<ComputedShadowTreeComponent>(outer, std::move(outerComputed));
  ASSERT_TRUE(registry.all_of<ComputedShadowTreeComponent>(nestedHost));
  ASSERT_TRUE(registry.all_of<ComputedShadowTreeComponent>(outer));

  std::vector<Entity> firstGeneration;
  for (const Entity entity : registry.view<ShadowEntityComponent>()) {
    firstGeneration.push_back(entity);
  }
  ASSERT_THAT(firstGeneration, testing::SizeIs(testing::Gt(2u)));

  context.invalidateRenderTree();
  context.instantiateRenderTree(false, warningSink_);

  for (const Entity entity : firstGeneration) {
    EXPECT_FALSE(registry.valid(entity));
  }
  EXPECT_TRUE(registry.valid(leaf));
  EXPECT_TRUE(registry.valid(inner));
  EXPECT_TRUE(registry.valid(nested));
  EXPECT_TRUE(registry.valid(outer));
  EXPECT_TRUE(registry.valid(unrelated));
  EXPECT_EQ(registry.view<ShadowEntityComponent>().size(), expectedRebuiltCount);
}

TEST_F(RenderingContextTest, InstantiateRenderTreeClearsFullRebuildState) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="10" y="10" width="80" height="80" fill="red"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.invalidateRenderTree();
  ctx.instantiateRenderTree(false, warningSink_);

  const auto* renderState = document.registry().ctx().find<RenderTreeState>();
  ASSERT_THAT(renderState, NotNull());
  EXPECT_FALSE(renderState->needsFullRebuild);
  EXPECT_FALSE(renderState->needsFullStyleRecompute);
  EXPECT_TRUE(renderState->hasBeenBuilt);
}

// --- Complex documents ---

TEST_F(RenderingContextTest, GroupedElements) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <g transform="translate(50, 50)">
        <rect id="r" x="0" y="0" width="50" height="50" fill="red"/>
      </g>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  auto bounds = ctx.getWorldBounds(document.querySelector("#r")->unsafeEntityHandle().entity());
  ASSERT_TRUE(bounds.has_value());
  EXPECT_NEAR(bounds->topLeft.x, 50.0, 1.0);
  EXPECT_NEAR(bounds->topLeft.y, 50.0, 1.0);
}

TEST_F(RenderingContextTest, NestedClipOverflowClearsStoredGeometry) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <defs>
        <clipPath id="inner" transform="scale(1e200)"><rect width="1" height="1"/></clipPath>
        <clipPath id="outer">
          <rect width="1" height="1" transform="scale(1e200)" clip-path="url(#inner)"/>
        </clipPath>
      </defs>
      <rect id="target" width="32" height="16" clip-path="url(#outer)"/>
    </svg>
  )svg");
  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);
  const auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const auto* clips = target->entityHandle().try_get<ComputedClipPathsComponent>();
  ASSERT_THAT(clips, NotNull());
  const auto flattened = clips->flattenedClipPaths();
  EXPECT_THAT(flattened, testing::SizeIs(0));
  for (const auto& shape : flattened) {
    EXPECT_THAT(shape.parentFromEntity.data,
                testing::Each(testing::Truly([](double value) { return std::isfinite(value); })));
  }
}

TEST_F(RenderingContextTest, GradientAndClipPath) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <linearGradient id="g">
          <stop offset="0" stop-color="red"/>
          <stop offset="1" stop-color="blue"/>
        </linearGradient>
        <clipPath id="cp">
          <rect width="50" height="50"/>
        </clipPath>
      </defs>
      <rect width="100" height="100" fill="url(#g)" clip-path="url(#cp)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
}

TEST_F(RenderingContextTest, UseInsideDefinitionClipPathStillClipsPresentedShape) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <rect id="clipShape" width="25" height="25"/>
        <clipPath id="clip"><use href="#clipShape"/></clipPath>
      </defs>
      <rect id="target" width="100" height="100" clip-path="url(#clip)"/>
    </svg>
  )svg");

  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  const auto* clipPaths =
      document.querySelector("#target")->entityHandle().try_get<ComputedClipPathsComponent>();
  ASSERT_THAT(clipPaths, NotNull());
  EXPECT_THAT(clipPaths->flattenedClipPaths(), testing::SizeIs(1));
}

TEST_F(RenderingContextTest, NestedClipPathChainUsesLinearRecursionGuardWork) {
  auto makeChainSvg = [](std::size_t depth, bool clipOnElement) {
    std::string svg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg";
    svg += R"svg(<clipPath id="c0"><rect width="64" height="64"/></clipPath>)svg";
    for (std::size_t i = 1; i < depth; ++i) {
      if (clipOnElement) {
        svg += "<clipPath id=\"c" + std::to_string(i) + "\" clip-path=\"url(#c" +
               std::to_string(i - 1) + ")\"><rect width=\"64\" height=\"64\"/></clipPath>";
      } else {
        svg += "<clipPath id=\"c" + std::to_string(i) +
               "\"><rect width=\"64\" height=\"64\" clip-path=\"url(#c" + std::to_string(i - 1) +
               ")\"/></clipPath>";
      }
    }
    svg +=
        "</defs><rect id=\"target\" width=\"64\" height=\"64\" fill=\"green\" clip-path=\"url(#c" +
        std::to_string(depth - 1) + ")\"/></svg>";
    return svg;
  };

  for (const bool clipOnElement : {true, false}) {
    for (const std::size_t depth : {std::size_t{8}, std::size_t{32}, std::size_t{64}}) {
      SCOPED_TRACE(testing::Message() << "clipOnElement=" << clipOnElement << " depth=" << depth);
      auto document = ParseSVG(makeChainSvg(depth, clipOnElement));
      RecursionGuard::ScopedStatsForTesting stats;
      RenderingContext context(document.registry());
      context.instantiateRenderTree(false, warningSink_);

      const auto target = document.querySelector("#target");
      ASSERT_THAT(target, testing::Optional(testing::_));
      const auto* clips = target->entityHandle().try_get<ComputedClipPathsComponent>();
      ASSERT_THAT(clips, NotNull());
      const std::size_t expectedPaths = clipOnElement ? (2 * depth - 1) : depth;
      EXPECT_EQ(clips->flattenedCount(), expectedPaths);
      EXPECT_EQ(stats.stats().copiedEntries, 0u);
      EXPECT_EQ(stats.stats().addCount, depth);
      EXPECT_EQ(stats.stats().removeCount, depth - 1);
    }
  }
}

TEST_F(RenderingContextTest, OverBudgetAcyclicClipPathChainFailsClosedWithoutCrashing) {
  auto makeChainSvg = [](std::size_t depth, bool clipOnElement) {
    std::string svg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg";
    svg += R"svg(<clipPath id="c0"><rect width="64" height="64"/></clipPath>)svg";
    for (std::size_t i = 1; i < depth; ++i) {
      if (clipOnElement) {
        svg += "<clipPath id=\"c" + std::to_string(i) + "\" clip-path=\"url(#c" +
               std::to_string(i - 1) + ")\"><rect width=\"64\" height=\"64\"/></clipPath>";
      } else {
        svg += "<clipPath id=\"c" + std::to_string(i) +
               "\"><rect width=\"64\" height=\"64\" clip-path=\"url(#c" + std::to_string(i - 1) +
               ")\"/></clipPath>";
      }
    }
    svg +=
        "</defs><rect id=\"target\" width=\"64\" height=\"64\" fill=\"green\" clip-path=\"url(#c" +
        std::to_string(depth - 1) + ")\"/></svg>";
    return svg;
  };

  for (const bool clipOnElement : {true, false}) {
    for (const std::size_t depth : {std::size_t{65}, std::size_t{256}}) {
      SCOPED_TRACE(testing::Message() << "clipOnElement=" << clipOnElement << " depth=" << depth);
      auto document = ParseSVG(makeChainSvg(depth, clipOnElement));
      RenderingContext context(document.registry());
      context.instantiateRenderTree(false, warningSink_);

      const auto target = document.querySelector("#target");
      ASSERT_THAT(target, testing::Optional(testing::_));
      const auto* clips = target->entityHandle().try_get<ComputedClipPathsComponent>();
      ASSERT_THAT(clips, NotNull());
      EXPECT_THAT(clips->flattenedClipPaths(), testing::IsEmpty());
    }
  }
}

TEST_F(RenderingContextTest, NestedClipPathCycleBreaksWithoutInfiniteRecursion) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <defs>
        <clipPath id="c1" clip-path="url(#c2)">
          <rect x="0" y="0" width="48" height="64"/>
        </clipPath>
        <clipPath id="c2" clip-path="url(#c1)">
          <rect x="16" y="0" width="48" height="64"/>
        </clipPath>
      </defs>
      <rect id="target" width="64" height="64" fill="green" clip-path="url(#c1)"/>
    </svg>
  )svg");

  RecursionGuard::ScopedStatsForTesting stats;
  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const auto* clips = target->entityHandle().try_get<ComputedClipPathsComponent>();
  ASSERT_THAT(clips, NotNull());
  EXPECT_THAT(clips->flattenedClipPaths(), testing::Not(testing::IsEmpty()));
  EXPECT_EQ(stats.stats().copiedEntries, 0u);
  EXPECT_EQ(stats.stats().addCount, 3u);
  EXPECT_EQ(stats.stats().removeCount, 2u);
}

TEST_F(RenderingContextTest, NestedClipPathDiamondDagVisitsSharedBranchForBothSiblings) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <defs>
        <clipPath id="shared">
          <rect x="0" y="4" width="32" height="8"/>
        </clipPath>
        <clipPath id="outer">
          <rect x="2" y="0" width="6" height="16" clip-path="url(#shared)"/>
          <rect x="20" y="0" width="6" height="16" clip-path="url(#shared)"/>
        </clipPath>
      </defs>
      <rect id="target" width="32" height="16" fill="green" clip-path="url(#outer)"/>
    </svg>
  )svg");

  RecursionGuard::ScopedStatsForTesting stats;
  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const auto* clips = target->entityHandle().try_get<ComputedClipPathsComponent>();
  ASSERT_THAT(clips, NotNull());
  // Both sibling rects visit #shared (2 shared shapes + 2 sibling shapes).
  EXPECT_EQ(clips->flattenedCount(), 4u);
  EXPECT_EQ(stats.stats().copiedEntries, 0u);
  EXPECT_EQ(stats.stats().addCount, 3u);
  EXPECT_EQ(stats.stats().removeCount, 2u);
}

/// Total dynamic bytes retained by every computed clip path in \p registry, counting a path
/// shared between records once.
std::uint64_t RetainedClipGeometryBytes(Registry& registry) {
  std::set<const Path*> counted;
  std::uint64_t bytes = 0;
  for (const auto [entity, clips] : registry.view<ComputedClipPathsComponent>().each()) {
    clips.forEachClipPath([&](const ComputedClipPathsComponent::ClipPath& clip) {
      if (counted.insert(clip.path.get()).second) {
        bytes += clip.path->retainedBytes().value_or(0);
      }
    });
  }
  return bytes;
}

/// Number of resolved clip shapes in \p registry whose path has \p commands commands.
std::size_t ClipRecordsWithCommandCount(Registry& registry, std::size_t commands) {
  std::size_t records = 0;
  for (const auto [entity, clips] : registry.view<ComputedClipPathsComponent>().each()) {
    clips.forEachClipPath([&](const ComputedClipPathsComponent::ClipPath& clip) {
      records += clip.path->commands().size() == commands ? 1 : 0;
    });
  }
  return records;
}

/// A `d` attribute value with \p segments unit line segments.
std::string LongClipPathData(std::size_t segments) {
  std::string data = "M0 0";
  for (std::size_t i = 0; i < segments; ++i) {
    data += "h1";
  }
  return data;
}

TEST_F(RenderingContextTest, SharedLargeClipPathRetentionIsBoundedAcrossClippedElements) {
  std::string svg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg";
  svg += "<clipPath id=\"big\"><path d=\"" + LongClipPathData(20000) + "\"/></clipPath></defs>";
  for (int i = 0; i < 400; ++i) {
    svg += R"svg(<rect width="64" height="64" clip-path="url(#big)"/>)svg";
  }
  svg += "</svg>";

  auto document = ParseSVG(svg);
  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  EXPECT_LE(RetainedClipGeometryBytes(document.registry()), 64ull * 1024 * 1024);
  // Every element keeps its clip: the geometry is stored once and referenced 400 times.
  const auto source = document.querySelector("#big path");
  ASSERT_TRUE(source.has_value());
  const auto* sourcePath = source->entityHandle().try_get<ComputedPathComponent>();
  ASSERT_THAT(sourcePath, NotNull());
  EXPECT_EQ(ClipRecordsWithCommandCount(document.registry(), sourcePath->spline.commands().size()),
            400u);
  EXPECT_LE(RetainedClipGeometryBytes(document.registry()),
            2 * sourcePath->spline.retainedBytes().value_or(0));
}

TEST_F(RenderingContextTest, NestedClipPathFanOutRetentionIsBoundedForOneElement) {
  std::string svg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg";
  svg += "<clipPath id=\"big\"><path d=\"" + LongClipPathData(20000) + "\"/></clipPath>";
  svg += "<clipPath id=\"outer\">";
  for (int i = 0; i < 400; ++i) {
    svg += R"svg(<rect width="64" height="64" clip-path="url(#big)"/>)svg";
  }
  svg +=
      R"svg(</clipPath></defs><rect id="target" width="64" height="64" clip-path="url(#outer)"/>)svg";
  svg += "</svg>";

  auto document = ParseSVG(svg);
  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  EXPECT_LE(RetainedClipGeometryBytes(document.registry()), 64ull * 1024 * 1024);
  // The element keeps its clip: one record per nested reference, all sharing one stored path.
  const auto source = document.querySelector("#big path");
  ASSERT_TRUE(source.has_value());
  const auto* sourcePath = source->entityHandle().try_get<ComputedPathComponent>();
  ASSERT_THAT(sourcePath, NotNull());
  EXPECT_EQ(ClipRecordsWithCommandCount(document.registry(), sourcePath->spline.commands().size()),
            400u);
}

TEST_F(RenderingContextTest, ClipUseInstancesWithOwnFontSizeKeepTheirOwnGeometry) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" font-size="16">
      <defs>
        <clipPath id="lightFirst">
          <rect id="r" width="2em" height="2em"/>
          <use href="#r" font-size="40"/>
        </clipPath>
        <clipPath id="useFirst">
          <use href="#r" font-size="40"/>
          <use href="#r" font-size="10"/>
        </clipPath>
        <clipPath id="otherUse"><use href="#r" font-size="20"/></clipPath>
      </defs>
      <rect id="a" width="200" height="200" clip-path="url(#lightFirst)"/>
      <rect id="b" width="200" height="200" clip-path="url(#useFirst)"/>
      <rect id="c" width="200" height="200" clip-path="url(#otherUse)"/>
    </svg>
  )svg");
  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  const auto widthsOf = [&](std::string_view selector) {
    std::vector<double> widths;
    const auto* clip =
        document.querySelector(selector)->entityHandle().try_get<ComputedClipPathsComponent>();
    EXPECT_THAT(clip, NotNull());
    if (clip) {
      for (const auto& record : clip->flattenedClipPaths()) {
        widths.push_back(record.path->bounds().width());
      }
    }
    return widths;
  };
  EXPECT_THAT(widthsOf("#a"),
              ElementsAre(testing::DoubleNear(32.0, 1e-9), testing::DoubleNear(80.0, 1e-9)));
  EXPECT_THAT(widthsOf("#b"),
              ElementsAre(testing::DoubleNear(80.0, 1e-9), testing::DoubleNear(20.0, 1e-9)));
  EXPECT_THAT(widthsOf("#c"), ElementsAre(testing::DoubleNear(40.0, 1e-9)));
}

TEST_F(RenderingContextTest, ClearingTheRenderTreeReleasesSharedClipGeometry) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <defs><clipPath id="clip"><path id="shape" d="M0 0h8v8z"/></clipPath></defs>
      <rect id="a" width="64" height="64" clip-path="url(#clip)"/>
      <rect id="b" width="64" height="64" clip-path="url(#clip)"/>
    </svg>
  )svg");
  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  const auto clipOf = [&](std::string_view selector) {
    return document.querySelector(selector)->entityHandle().try_get<ComputedClipPathsComponent>();
  };
  ASSERT_THAT(clipOf("#a"), NotNull());
  ASSERT_THAT(clipOf("#b"), NotNull());
  const auto flattenedA = clipOf("#a")->flattenedClipPaths();
  const auto flattenedB = clipOf("#b")->flattenedClipPaths();
  ASSERT_THAT(flattenedA, testing::SizeIs(1));
  ASSERT_THAT(flattenedB, testing::SizeIs(1));
  EXPECT_EQ(flattenedA.front().path, flattenedB.front().path);
  EXPECT_EQ(clipOf("#a")->sharedList, clipOf("#b")->sharedList);
  EXPECT_EQ(document.registry().view<SharedClipGeometryComponent>().size(), 1u);
  EXPECT_EQ(document.registry().view<SharedClipPathsComponent>().size(), 1u);

  context.invalidateRenderTree();
  EXPECT_EQ(document.registry().view<SharedClipGeometryComponent>().size(), 0u);
  EXPECT_EQ(document.registry().view<SharedClipPathsComponent>().size(), 0u);
}

TEST_F(RenderingContextTest, SharedClipPathRetainsRecordsProportionalToElementsPlusChildren) {
  constexpr std::size_t kElements = 100;
  constexpr std::size_t kChildren = 100;
  std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg";
  svg += R"svg(<defs><clipPath id="clip">)svg";
  for (std::size_t i = 0; i < kChildren; ++i) {
    svg += R"svg(<rect width="1" height="1"/>)svg";
  }
  svg += R"svg(</clipPath></defs>)svg";
  for (std::size_t i = 0; i < kElements; ++i) {
    svg += R"svg(<rect width="64" height="64" clip-path="url(#clip)"/>)svg";
  }
  svg += "</svg>";

  auto document = ParseSVG(svg);
  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  EXPECT_EQ(document.registry().view<ComputedClipPathsComponent>().size(), kElements);
  const std::size_t records = ComputedClipPathsComponent::retainedRecordCount(document.registry());
  RecordProperty("records", std::to_string(records));
  EXPECT_THAT(records, testing::Le(4 * (kElements + kChildren)));
}

TEST_F(RenderingContextTest, NestedClipPathDagRetainsRecordsWithoutMultiplyingAcrossVisits) {
  {
    constexpr std::size_t kLeafChildren = 100;
    constexpr std::size_t kOuterChildrenEach = 40;
    constexpr std::size_t kElementsPerOuter = 50;
    std::string svg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg";
    svg += R"svg(<clipPath id="sharedLeaf">)svg";
    for (std::size_t i = 0; i < kLeafChildren; ++i) {
      svg += R"svg(<rect width="2" height="2"/>)svg";
    }
    svg += R"svg(</clipPath><clipPath id="outerA">)svg";
    for (std::size_t i = 0; i < kOuterChildrenEach; ++i) {
      svg += R"svg(<rect width="8" height="8" clip-path="url(#sharedLeaf)"/>)svg";
    }
    svg += R"svg(</clipPath><clipPath id="outerB">)svg";
    for (std::size_t i = 0; i < kOuterChildrenEach; ++i) {
      svg += R"svg(<rect width="12" height="12" clip-path="url(#sharedLeaf)"/>)svg";
    }
    svg += R"svg(</clipPath></defs>)svg";
    for (std::size_t i = 0; i < kElementsPerOuter; ++i) {
      svg += R"svg(<rect width="64" height="64" clip-path="url(#outerA)"/>)svg";
      svg += R"svg(<rect width="64" height="64" clip-path="url(#outerB)"/>)svg";
    }
    svg += "</svg>";

    auto document = ParseSVG(svg);
    RenderingContext context(document.registry());
    context.instantiateRenderTree(false, warningSink_);

    constexpr std::size_t kTotalElements = 2 * kElementsPerOuter;
    constexpr std::size_t kTotalClipChildren = kLeafChildren + 2 * kOuterChildrenEach;
    EXPECT_EQ(document.registry().view<ComputedClipPathsComponent>().size(), kTotalElements);
    EXPECT_THAT(ComputedClipPathsComponent::retainedRecordCount(document.registry()),
                testing::Le(4 * (kTotalElements + kTotalClipChildren)));
  }

  {
    constexpr std::size_t kBaseChildren = 100;
    constexpr std::size_t kDiamondLevels = 10;
    constexpr std::size_t kReferencingElements = 10;
    std::string svg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg";
    svg += R"svg(<clipPath id="d0">)svg";
    for (std::size_t i = 0; i < kBaseChildren; ++i) {
      svg += R"svg(<rect width="4" height="4"/>)svg";
    }
    svg += R"svg(</clipPath>)svg";
    for (std::size_t level = 1; level <= kDiamondLevels; ++level) {
      const std::string prev = "d" + std::to_string(level - 1);
      svg += "<clipPath id=\"d" + std::to_string(level) + "\">";
      svg += "<rect x=\"0\" width=\"32\" height=\"64\" clip-path=\"url(#" + prev + ")\"/>";
      svg += "<rect x=\"32\" width=\"32\" height=\"64\" clip-path=\"url(#" + prev + ")\"/>";
      svg += "</clipPath>";
    }
    svg += "</defs>";
    const std::string topId = "d" + std::to_string(kDiamondLevels);
    for (std::size_t i = 0; i < kReferencingElements; ++i) {
      svg += "<rect width=\"64\" height=\"64\" clip-path=\"url(#" + topId + ")\"/>";
    }
    svg += "</svg>";

    auto document = ParseSVG(svg);
    RenderingContext context(document.registry());
    context.instantiateRenderTree(false, warningSink_);

    constexpr std::size_t kTotalClipChildren = kBaseChildren + 2 * kDiamondLevels;
    EXPECT_EQ(document.registry().view<ComputedClipPathsComponent>().size(), kReferencingElements);
    EXPECT_THAT(ComputedClipPathsComponent::retainedRecordCount(document.registry()),
                testing::Le(4 * (kReferencingElements + kTotalClipChildren)));
  }
}

TEST_F(RenderingContextTest, SharedClipPathPreservesDepthBoundsRegardlessOfElementOrder) {
  const auto makeDocumentWithOrder = [](bool deepFirst) {
    constexpr std::size_t kTotalLevels = 65;
    std::string svg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg";
    svg += R"svg(<clipPath id="c0"><rect width="64" height="64"/></clipPath>)svg";
    for (std::size_t i = 1; i < kTotalLevels; ++i) {
      svg += "<clipPath id=\"c" + std::to_string(i) +
             "\"><rect width=\"64\" height=\"64\" clip-path=\"url(#c" + std::to_string(i - 1) +
             ")\"/></clipPath>";
    }
    svg += "</defs>";
    const std::string shallow =
        R"svg(<rect id="shallow" width="64" height="64" clip-path="url(#c62)"/>)svg";
    const std::string deep =
        R"svg(<rect id="deep" width="64" height="64" clip-path="url(#c64)"/>)svg";
    svg += deepFirst ? (deep + shallow) : (shallow + deep);
    svg += "</svg>";
    return svg;
  };

  for (const bool deepFirst : {false, true}) {
    SCOPED_TRACE(testing::Message() << "deepFirst=" << deepFirst);
    auto document = ParseSVG(makeDocumentWithOrder(deepFirst));
    RenderingContext context(document.registry());
    context.instantiateRenderTree(false, warningSink_);

    const auto* shallowClip =
        document.querySelector("#shallow")->entityHandle().try_get<ComputedClipPathsComponent>();
    const auto* deepClip =
        document.querySelector("#deep")->entityHandle().try_get<ComputedClipPathsComponent>();
    ASSERT_THAT(shallowClip, NotNull());
    ASSERT_THAT(deepClip, NotNull());
    EXPECT_EQ(shallowClip->flattenedCount(), 63u);
    EXPECT_THAT(deepClip->flattenedClipPaths(), testing::IsEmpty());
  }
}

TEST_F(RenderingContextTest, TemplateGradientInsideDefsRetainsInheritedStops) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <linearGradient id="base">
          <stop offset="0" stop-color="red"/>
          <stop offset="1" stop-color="blue"/>
        </linearGradient>
        <linearGradient id="child" href="#base"/>
      </defs>
      <rect width="100" height="100" fill="url(#child)"/>
    </svg>
  )svg");

  RenderingContext context(document.registry());
  context.instantiateRenderTree(false, warningSink_);

  const auto* gradient =
      document.querySelector("#child")->entityHandle().try_get<ComputedGradientComponent>();
  ASSERT_THAT(gradient, NotNull());
  EXPECT_THAT(gradient->stops, testing::SizeIs(2));
}

TEST_F(RenderingContextTest, UseElement) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <rect id="template" width="20" height="20" fill="green"/>
      </defs>
      <use href="#template" x="50" y="50"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
}

TEST_F(RenderingContextTest, DirtyUseRebuildRecomputesShadowTreeStyles) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <rect id="template" width="20" height="20" fill="green"/>
      </defs>
      <use id="u" href="#template" x="50" y="50"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  auto useElement = document.querySelector("#u");
  ASSERT_TRUE(useElement.has_value());
  useElement->setAttribute("transform", "translate(10 0)");

  ctx.instantiateRenderTree(false, warningSink_);

  for (auto view =
           document.registry().view<donner::components::TreeComponent, ComputedStyleComponent>();
       auto entity : view) {
    const auto& computedStyle = view.get<ComputedStyleComponent>(entity);
    EXPECT_THAT(computedStyle.properties(), NotNull())
        << "entity " << int(entt::to_integral(entity))
        << " kept an uncomputed style after dirty shadow-tree rebuild";
  }
}

// --- <use> referencing an inline <svg> (resvg structure/use/xlink-to-svg-element-*) ---

/**
 * `<use>` of an inline `<svg>` with `width`/`height` on the use element: the use's size overrides
 * the referenced svg's, the svg's own `x`/`y` offset the instance viewport, and the viewport
 * clips (UA style `overflow: hidden`). Mirrors resvg `structure/use/xlink-to-svg-element-with-
 * rect.svg`.
 */
TEST_F(RenderingContextTest, UseOfInlineSvgOverridesSizeAndClips) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <svg id="inner" x="40" y="40" width="80" height="80">
          <circle cx="100" cy="100" r="120" fill="green"/>
        </svg>
      </defs>
      <use href="#inner" width="100" height="150"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const RenderingInstanceComponent* instance =
      findShadowInstance(document.registry(), document.querySelector("#inner")->entityHandle());
  ASSERT_THAT(instance, NotNull());

  // The clip is stored in entity-local viewport space; the driver applies the instance transform.
  ASSERT_THAT(instance->clipRect, Optional(Box2d::FromXYWH(0.0, 0.0, 100.0, 150.0)));
  EXPECT_THAT(instance->worldFromEntityTransform,
              TransformEq(Transform2d::Translate({40.0, 40.0})));
  EXPECT_THAT(instance->worldFromEntityTransform.transformBox(*instance->clipRect),
              BoxEq(Vector2d(40.0, 40.0), Vector2d(140.0, 190.0)));
}

/**
 * `<use>` of an inline `<svg viewBox="...">`: the instance viewport takes the use's size and the
 * viewBox maps into it with preserveAspectRatio (xMidYMid meet). Mirrors resvg
 * `structure/use/xlink-to-svg-element-with-viewBox.svg`.
 */
TEST_F(RenderingContextTest, UseOfInlineSvgWithViewBoxScalesContent) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <svg id="inner" viewBox="0 0 200 200">
          <circle cx="100" cy="100" r="80" fill="green"/>
        </svg>
      </defs>
      <use href="#inner" width="100" height="150"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const RenderingInstanceComponent* instance =
      findShadowInstance(document.registry(), document.querySelector("#inner")->entityHandle());
  ASSERT_THAT(instance, NotNull());

  ASSERT_THAT(instance->clipRect, Optional(Box2d(Vector2d(0.0, -50.0), Vector2d(200.0, 250.0))));

  // viewBox 200x200 into 100x150 with xMidYMid meet: scale 0.5, centered vertically (+25 on y).
  EXPECT_THAT(instance->worldFromEntityTransform,
              TransformEq(Transform2d::Scale({0.5, 0.5}) * Transform2d::Translate({0.0, 25.0})));
  EXPECT_THAT(instance->worldFromEntityTransform.transformBox(*instance->clipRect),
              BoxEq(Vector2d(0.0, 0.0), Vector2d(100.0, 150.0)));
}

/**
 * `<use>` of an inline `<svg>` with no size of its own: the use's width/height define the clip
 * viewport and content renders unscaled. Mirrors resvg
 * `structure/use/xlink-to-svg-element-with-width-height-on-use.svg`.
 */
TEST_F(RenderingContextTest, UseOfInlineSvgSizeFromUseOnly) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <svg id="inner">
          <circle cx="100" cy="100" r="80" fill="green"/>
        </svg>
      </defs>
      <use href="#inner" width="100" height="150"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const RenderingInstanceComponent* instance =
      findShadowInstance(document.registry(), document.querySelector("#inner")->entityHandle());
  ASSERT_THAT(instance, NotNull());

  EXPECT_THAT(instance->clipRect, Optional(Box2d(Vector2d(0.0, 0.0), Vector2d(100.0, 150.0))));
  EXPECT_THAT(instance->worldFromEntityTransform, TransformEq(Transform2d()));
}

/**
 * Nested `<use>` chain: `use1 -> use2 -> <svg>`. The inner use's `height` overrides the svg's,
 * while the outer use's `width` has no effect (its target is a `<use>`, which does not establish
 * a viewport). Mirrors resvg
 * `structure/use/nested-xlink-to-svg-element-with-rect-and-size.svg`.
 */
TEST_F(RenderingContextTest, NestedUseOfUseOfInlineSvgIgnoresOuterUseSize) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <svg id="inner" x="40" y="40" width="80" height="80">
          <circle cx="100" cy="100" r="120" fill="green"/>
        </svg>
        <use id="use2" href="#inner" height="100"/>
      </defs>
      <use id="use1" href="#use2" width="200"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const RenderingInstanceComponent* instance =
      findShadowInstance(document.registry(), document.querySelector("#inner")->entityHandle());
  ASSERT_THAT(instance, NotNull());

  // Width stays 80 (from the svg), height 100 (from use2); use1's width="200" is ignored.
  ASSERT_THAT(instance->clipRect, Optional(Box2d::FromXYWH(0.0, 0.0, 80.0, 100.0)));
  EXPECT_THAT(instance->worldFromEntityTransform,
              TransformEq(Transform2d::Translate({40.0, 40.0})));
  EXPECT_THAT(instance->worldFromEntityTransform.transformBox(*instance->clipRect),
              BoxEq(Vector2d(40.0, 40.0), Vector2d(120.0, 140.0)));
}

/**
 * A descendant selector must keep matching through shadow-entity parents. Regression test:
 * ShadowedElementAdapter::parentElement() looked up ElementTypeComponent on the raw tree entity,
 * so a shadow entity whose parent was also a shadow entity appeared parentless (matching `:root`
 * and breaking descendant combinators; the UA rule `svg:not(:root) { overflow: hidden }` also
 * failed to clip nested `<use>` -> `<svg>` viewports).
 */
TEST_F(RenderingContextTest, ShadowTreeDescendantSelectorMatchesThroughShadowParents) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <style>g rect { fill: rgb(1, 2, 3); }</style>
      <defs>
        <g id="template"><rect id="r" width="10" height="10"/></g>
      </defs>
      <use href="#template"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  // The shadow rect's parent is the shadow <g>: the `g rect` selector only matches if ancestor
  // traversal resolves shadow entities to their light data entities.
  const RenderingInstanceComponent* instance =
      findShadowInstance(document.registry(), document.querySelector("#r")->entityHandle());
  ASSERT_THAT(instance, NotNull());

  const auto& style = instance->styleHandle(document.registry()).get<ComputedStyleComponent>();
  ASSERT_THAT(style.properties(), NotNull());
  EXPECT_EQ(style.properties()->fill.get().value(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(1, 2, 3, 0xFF)))));
}

TEST_F(RenderingContextTest, FilterElement) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="blur">
          <feGaussianBlur stdDeviation="5"/>
        </filter>
      </defs>
      <rect width="80" height="80" fill="red" filter="url(#blur)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
}

TEST_F(RenderingContextTest, DisplayNoneNotIntersectable) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="0" y="0" width="100" height="100" fill="red" style="display: none"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  Entity hit = ctx.findIntersecting(Vector2d(50, 50));
  EXPECT_TRUE(hit == entt::null);
}

TEST_F(RenderingContextTest, RectIntersection) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <rect x="50" y="50" width="100" height="100" fill="blue"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  std::vector<Entity> hits = ctx.findIntersectingRect(Box2d(Vector2d(60, 60), Vector2d(80, 80)));
  EXPECT_THAT(hits.size(), Gt(0u));
}

TEST_F(RenderingContextTest, MaskElement) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <mask id="m">
          <rect width="50" height="50" fill="white"/>
        </mask>
      </defs>
      <rect width="100" height="100" fill="red" mask="url(#m)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
}

TEST_F(RenderingContextTest, PointerEventsBoundingBoxHitsWithoutPaint) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="10" y="10" width="80" height="80"
            fill="none" stroke="none" pointer-events="bounding-box"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  const Entity rectEntity = document.querySelector("#r")->unsafeEntityHandle().entity();
  EXPECT_EQ(ctx.findIntersecting(Vector2d(50, 50)), rectEntity);
}

TEST_F(RenderingContextTest, PointerEventsAutoUsesVisiblePaintedSemantics) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="painted" x="10" y="10" width="35" height="80" fill="red"
            pointer-events="auto"/>
      <rect x="55" y="10" width="35" height="80" fill="none" stroke="none"
            pointer-events="auto"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  const Entity paintedEntity = document.querySelector("#painted")->unsafeEntityHandle().entity();
  EXPECT_EQ(ctx.findIntersecting(Vector2d(25, 50)), paintedEntity);
  EXPECT_TRUE(ctx.findIntersecting(Vector2d(75, 50)) == entt::null);
}

TEST_F(RenderingContextTest, PointerEventsVisibleFillHitsTransparentFill) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="10" y="10" width="80" height="80"
            fill="red" fill-opacity="0" stroke="none" pointer-events="visibleFill"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  const Entity rectEntity = document.querySelector("#r")->unsafeEntityHandle().entity();
  EXPECT_EQ(ctx.findIntersecting(Vector2d(50, 50)), rectEntity);
}

TEST_F(RenderingContextTest, PointerEventsPaintedRequiresVisiblePaint) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="10" y="10" width="80" height="80"
            fill="none" stroke="none" pointer-events="painted"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  EXPECT_TRUE(ctx.findIntersecting(Vector2d(50, 50)) == entt::null);
}

TEST_F(RenderingContextTest, PointerEventsVisibleStrokeRequiresVisibility) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="10" y="10" width="80" height="80"
            fill="none" stroke="black" stroke-width="20"
            visibility="hidden" pointer-events="visibleStroke"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  EXPECT_TRUE(ctx.findIntersecting(Vector2d(15, 50)) == entt::null);
}

TEST_F(RenderingContextTest, PointerEventsStrokeHitsHiddenStrokeGeometry) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="10" y="10" width="80" height="80"
            fill="none" stroke="black" stroke-width="20"
            visibility="hidden" pointer-events="stroke"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  const Entity rectEntity = document.querySelector("#r")->unsafeEntityHandle().entity();
  EXPECT_EQ(ctx.findIntersecting(Vector2d(15, 50)), rectEntity);
  EXPECT_TRUE(ctx.findIntersecting(Vector2d(50, 50)) == entt::null);
}

TEST_F(RenderingContextTest, StrokeHitAreaEndsAtThePaintedEdge) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <circle id="circle" cx="32" cy="32" r="1" fill="none" stroke="black" stroke-width="40"
              stroke-linejoin="round"/>
      <line id="line" x1="70" y1="20" x2="110" y2="20" stroke="black" stroke-width="10"/>
      <path id="curve" d="M 130 20 Q 160 80 190 20" fill="none" stroke="black" stroke-width="10"/>
      <line id="scaled" x1="35" y1="40" x2="55" y2="40" stroke="black" stroke-width="5"
            transform="scale(2)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  const auto entity = [&](std::string_view selector) {
    return document.querySelector(selector)->unsafeEntityHandle().entity();
  };
  EXPECT_THAT(ctx.findIntersecting(Vector2d(51.9, 32)), Eq(entity("#circle")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(53.1, 32)), Eq(Entity(entt::null)));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(57, 32)), Eq(Entity(entt::null)));

  EXPECT_THAT(ctx.findIntersecting(Vector2d(90, 24.9)), Eq(entity("#line")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(90, 25.1)), Eq(Entity(entt::null)));

  // The curve's lowest point is (160, 50).
  EXPECT_THAT(ctx.findIntersecting(Vector2d(160, 54.8)), Eq(entity("#curve")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(160, 55.2)), Eq(Entity(entt::null)));

  EXPECT_THAT(ctx.findIntersecting(Vector2d(90, 84.9)), Eq(entity("#scaled")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(90, 85.1)), Eq(Entity(entt::null)));
}

TEST_F(RenderingContextTest, StrokeHitAreaFollowsCapsAndJoins) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <rect id="miter" x="20" y="20" width="60" height="60" fill="none" stroke="black"
            stroke-width="20"/>
      <rect id="round" x="120" y="20" width="60" height="60" fill="none" stroke="black"
            stroke-width="20" stroke-linejoin="round"/>
      <line id="butt" x1="40" y1="50" x2="60" y2="50" stroke="black" stroke-width="10"/>
      <line id="square" x1="140" y1="50" x2="160" y2="50" stroke="black" stroke-width="10"
            stroke-linecap="square"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  const auto entity = [&](std::string_view selector) {
    return document.querySelector(selector)->unsafeEntityHandle().entity();
  };
  // The outer corner is painted only by the miter join.
  EXPECT_THAT(ctx.findIntersecting(Vector2d(10.5, 10.5)), Eq(entity("#miter")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(110.5, 10.5)), Eq(Entity(entt::null)));

  EXPECT_THAT(ctx.findIntersecting(Vector2d(59, 50)), Eq(entity("#butt")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(61, 50)), Eq(Entity(entt::null)));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(164.5, 54.5)), Eq(entity("#square")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(165.5, 50)), Eq(Entity(entt::null)));
}

TEST_F(RenderingContextTest, StrokeHitAreaOfWideStrokeOnSmallCircle) {
  for (const double strokeWidth : {20.0, 40.0}) {
    SCOPED_TRACE(strokeWidth);
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
        <circle id="c" cx="32" cy="32" r="1" fill="none" stroke="black" stroke-width=")svg" +
                             std::to_string(strokeWidth) + R"svg("/>
      </svg>
    )svg");
    RenderingContext ctx(document.registry());
    const Entity circle = document.querySelector("#c")->unsafeEntityHandle().entity();
    const double radius = 1.0 + strokeWidth / 2.0;
    for (const Vector2d& diagonal :
         {Vector2d(1, 1), Vector2d(1, -1), Vector2d(-1, 1), Vector2d(-1, -1)}) {
      SCOPED_TRACE(testing::PrintToString(diagonal));
      const Vector2d center(32, 32);
      const Vector2d direction = diagonal.normalize();
      EXPECT_THAT(ctx.findIntersecting(center + direction * (radius - 0.2)), Eq(circle));
      EXPECT_THAT(ctx.findIntersecting(center + direction * (radius + 0.2)),
                  Eq(Entity(entt::null)));
      EXPECT_THAT(ctx.findIntersecting(center + diagonal * 10.0),
                  Eq(strokeWidth == 40.0 ? circle : Entity(entt::null)));
    }
  }
}

TEST_F(RenderingContextTest, StrokeHitAreaOfGentleCurveReachesThePaintedEdge) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <path id="p" d="M 0 0 C 25 30 75 30 100 0" fill="none" stroke="black" stroke-width="20"
            stroke-miterlimit="2"/>
    </svg>
  )svg");
  RenderingContext ctx(document.registry());
  const Entity curve = document.querySelector("#p")->unsafeEntityHandle().entity();
  // The curve's lowest point is (50, 22.5).
  EXPECT_THAT(ctx.findIntersecting(Vector2d(50, 32.4)), Eq(curve));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(50, 32.6)), Eq(Entity(entt::null)));
}

TEST_F(RenderingContextTest, StrokeHitAreaIsNotCutByTheShapeBounds) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 200">
      <line id="scaled" x1="30" y1="20" x2="60" y2="20" stroke="black" stroke-width="10"
            transform="scale(4)"/>
      <path id="miter" d="M 20 80 L 36 20 L 52 80" fill="none" stroke="black" stroke-width="10"/>
    </svg>
  )svg");
  RenderingContext ctx(document.registry());
  const auto entity = [&](std::string_view selector) {
    return document.querySelector(selector)->unsafeEntityHandle().entity();
  };
  EXPECT_THAT(ctx.findIntersecting(Vector2d(180, 99.5)), Eq(entity("#scaled")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(180, 100.5)), Eq(Entity(entt::null)));

  // The miter tip is at y = 0.59.
  EXPECT_THAT(ctx.findIntersecting(Vector2d(36, 5)), Eq(entity("#miter")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(36, 0.4)), Eq(Entity(entt::null)));
}

TEST_F(RenderingContextTest, StrokeHitAreaOfLongPathKeepsItsJoinsAndCaps) {
  // A comb of teeth above y = 100, closed through y = 180, and its open copy 200 units below.
  std::string comb = "M 10 10";
  for (int i = 1; i < 5000; ++i) {
    comb += " L " + std::to_string(10 + i * 0.036) + (i % 2 == 1 ? " 100" : " 90");
  }
  comb += " L 190 180 L 10 180";
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 400" fill="none" stroke="black"
         stroke-width="10">
      <path id="closed" d=")svg" +
                           comb + R"svg( Z"/>
      <path id="open" transform="translate(0 200)" d=")svg" +
                           comb + R"svg("/>
    </svg>
  )svg");
  RenderingContext ctx(document.registry());
  const Entity closed = document.querySelector("#closed")->unsafeEntityHandle().entity();
  const Entity open = document.querySelector("#open")->unsafeEntityHandle().entity();
  const Entity none = entt::null;
  // Mitered corners.
  EXPECT_THAT(ctx.findIntersecting(Vector2d(194.5, 184.5)), Eq(closed));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(5.5, 184.5)), Eq(closed));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(194.5, 384.5)), Eq(open));
  // The open copy ends in a butt cap at (10, 380) and has no line along x = 10.
  EXPECT_THAT(ctx.findIntersecting(Vector2d(10.5, 384.5)), Eq(open));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(9.5, 384.5)), Eq(none));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(6, 150)), Eq(closed));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(6, 350)), Eq(none));
}

TEST_F(RenderingContextTest, StrokeHitAreaOfZeroLengthSubpathsIsTheirCaps) {
  for (const std::string_view data :
       {"M 50 50 Z", "M 50 50 L 50 50", "M 20 20 Z M 50 50 Z", "M 0 0 L 5 0 M 50 50 Z"}) {
    const auto hitsAt = [&](std::string_view cap, const Vector2d& point) {
      auto document = ParseSVG(R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100" fill="none" stroke="black"
             stroke-width="20">)svg" +
                               ("<path d=\"" + std::string(data) + "\" stroke-linecap=\"" +
                                std::string(cap) + "\"/></svg>"));
      return RenderingContext(document.registry()).findIntersecting(point) != entt::null;
    };
    SCOPED_TRACE(data);
    const Vector2d corner(59, 59);
    const Vector2d side(59, 50);
    const Vector2d outside(61, 50);
    EXPECT_THAT(hitsAt("square", corner), testing::IsTrue());
    EXPECT_THAT(hitsAt("square", outside), testing::IsFalse());
    EXPECT_THAT(hitsAt("round", side), testing::IsTrue());
    EXPECT_THAT(hitsAt("round", corner), testing::IsFalse());
    EXPECT_THAT(hitsAt("butt", Vector2d(50, 50)), testing::IsFalse());
  }
}

/// The hit area of a fill ends at its edge, also when a transform scales it up.
TEST_F(RenderingContextTest, FillHitAreaEndsAtItsEdgeAtAnyScale) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 800 400">
      <path id="notch" d="M 1 1 H 3 V 2 H 2 V 3 H 1 Z" transform="scale(100)"/>
      <path id="thin" d="M 4 1 L 6 3 L 6.02 3 L 4.02 1 Z" transform="scale(100)"/>
      <path id="small" d="M 700 100 H 720 V 110 H 710 V 120 H 700 Z"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  const auto entity = [&](std::string_view selector) {
    return document.querySelector(selector)->unsafeEntityHandle().entity();
  };
  const Entity none = entt::null;
  EXPECT_THAT(ctx.findIntersecting(Vector2d(250, 199.9)), Eq(entity("#notch")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(250, 200)), Eq(entity("#notch"))) << "on the edge";
  EXPECT_THAT(ctx.findIntersecting(Vector2d(200, 200)), Eq(entity("#notch"))) << "on the corner";
  EXPECT_THAT(ctx.findIntersecting(Vector2d(250, 200.1)), Eq(none));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(250, 205)), Eq(none));

  // This fill is 2 wide along the x-axis.
  EXPECT_THAT(ctx.findIntersecting(Vector2d(501, 200)), Eq(entity("#thin")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(500, 200)), Eq(entity("#thin"))) << "on the edge";
  EXPECT_THAT(ctx.findIntersecting(Vector2d(499, 200)), Eq(none));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(503, 200)), Eq(none));

  EXPECT_THAT(ctx.findIntersecting(Vector2d(715, 109.95)), Eq(entity("#small")));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(715, 110.05)), Eq(none));
}

/// The hit area also ends at the edge if a transform scales a long path up in one direction only.
TEST_F(RenderingContextTest, FillHitAreaEndsAtItsEdgeUnderUnevenScale) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <path id="notch" d="M 0 0 H 10000 V 0.5 H 5000 V 1 H 0 Z" transform="scale(0.01 100)"/>
      <path id="flat" d="M 0 0 H 10000 V 0.5 H 5000 V 1 H 0 Z" transform="translate(0 150) scale(0.01 0)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  const Entity notch = document.querySelector("#notch")->unsafeEntityHandle().entity();
  EXPECT_THAT(ctx.findIntersecting(Vector2d(75, 49.9)), Eq(notch));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(75, 50)), Eq(notch)) << "on the edge";
  EXPECT_THAT(ctx.findIntersecting(Vector2d(75, 50.1)), Eq(Entity(entt::null)));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(75, 55)), Eq(Entity(entt::null)));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(50.1, 75)), Eq(Entity(entt::null)));

  // A transform without an inverse leaves no area to hit.
  EXPECT_THAT(ctx.findIntersecting(Vector2d(25, 150)), Eq(Entity(entt::null)));
}

/// A line has no area to fill, so without a stroke not even its center is hit.
TEST_F(RenderingContextTest, FillWithoutAreaIsNotHit) {
  for (const std::string_view shape :
       {R"(<line x1="1" y1="1" x2="3" y2="3"/>)", R"(<line x1="1" y1="2" x2="3" y2="2"/>)",
        R"(<path d="M 1 1 L 3 3 L 1 1 Z"/>)", R"(<polyline points="1,1 2,2 3,3"/>)",
        R"(<path d="M 1 1 Q 2 2 3 3"/>)", R"(<path d="M 2 2 Z"/>)"}) {
    for (const std::string_view scale : {"1", "100"}) {
      SCOPED_TRACE(std::string(shape) + " scale " + std::string(scale));
      auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">)"
                               R"(<g transform="scale()" +
                               std::string(scale) + ")\">" + std::string(shape) + "</g></svg>");
      RenderingContext ctx(document.registry());
      const double factor = scale == "1" ? 1.0 : 100.0;
      EXPECT_THAT(ctx.findIntersecting(Vector2d(2, 2) * factor), Eq(Entity(entt::null)));
      EXPECT_THAT(ctx.findIntersecting(Vector2d(2, 2.05) * factor), Eq(Entity(entt::null)));
    }
  }
}

/// A line next to an area does not hide it, and where contours cancel each other there is none.
TEST_F(RenderingContextTest, FillHitOnAnEdgeNeedsAreaBesideIt) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <path id="spike" d="M 10 10 H 30 V 30 H 60 H 30 V 50 H 10 Z"/>
      <path id="canceled" fill-rule="evenodd" d="M 110 10 H 150 V 50 H 110 Z M 110 10 H 150 V 50 H 110 Z"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  const Entity spike = document.querySelector("#spike")->unsafeEntityHandle().entity();
  EXPECT_THAT(ctx.findIntersecting(Vector2d(30, 20)), Eq(spike));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(30, 30)), Eq(spike));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(45, 30)), Eq(Entity(entt::null)));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(130, 30)), Eq(Entity(entt::null)));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(130, 10)), Eq(Entity(entt::null)));
}

/// With a tolerance, as in the editor, a very thin fill is hit from a little further away. This
/// never exceeds the tolerance.
TEST_F(RenderingContextTest, StrokeToleranceAlsoFindsThinFills) {
  const Path line = PathBuilder().moveTo({1, 1}).lineTo({3, 3}).build();
  for (const double scale : {1.0, 100.0}) {
    SCOPED_TRACE(scale);
    RenderingContext::HitGeometry geometry;
    geometry.testFill = true;
    geometry.documentBounds = Box2d({0, 0}, {400, 400});
    geometry.entityFromDocumentTransform = Transform2d::Scale(1.0 / scale);
    const auto hits = [&](double distance, double tolerance) {
      const double offset = distance * std::sqrt(0.5);
      StrokeHitBudget budget;
      return geometry.contains(Vector2d(2 * scale + offset, 2 * scale - offset), &line, tolerance,
                               budget);
    };
    const double reach = std::min(2.0, 0.1 * scale);
    EXPECT_THAT(hits(0.0, 0.0), testing::IsFalse());
    EXPECT_THAT(hits(0.0, 2.0), testing::IsTrue());
    EXPECT_THAT(hits(0.9 * reach, 2.0), testing::IsTrue());
    EXPECT_THAT(hits(1.1 * reach, 2.0), testing::IsFalse());
  }
}

TEST_F(RenderingContextTest, StrokeHitAgreesWithTinyRectangleQuery) {
  struct TestCase {
    std::string shape;
    Vector2d inside;
    Vector2d outside;
  };
  const TestCase kCases[] = {
      // A wide stroke.
      {R"svg(<path d="M 60 100 H 140" stroke-width="60"/>)svg", {100, 129.5}, {100, 130.5}},
      // A long miter, whose tip is at y = 39.75, and the same corner beveled at its limit.
      {R"svg(<path d="M 90 190 L 100 90 L 110 190" stroke-width="10" stroke-miterlimit="20"/>)svg",
       {100, 42},
       {100, 39}},
      {R"svg(<path d="M 90 190 L 100 90 L 110 190" stroke-width="10" stroke-miterlimit="4"/>)svg",
       {100, 90},
       {100, 85}},
      // Subpaths without length.
      {R"svg(<path d="M 100 100 L 100 100" stroke-width="60" stroke-linecap="square"/>)svg",
       {129.5, 129.5},
       {130.5, 100}},
      {R"svg(<path d="M 100 100 L 100 100" stroke-width="60" stroke-linecap="round"/>)svg",
       {129, 100},
       {129, 129}},
      {R"svg(<path d="M 100 100 Z" stroke-width="60" stroke-linecap="square"/>)svg",
       {129.5, 129.5},
       {130.5, 100}},
      {R"svg(<path d="M 100 100 Z" stroke-width="60" stroke-linecap="round"/>)svg",
       {129, 100},
       {129, 129}},
      // Strokes that a transform scales.
      {R"svg(<path d="M 6 10 H 14" stroke-width="4" transform="scale(10)"/>)svg",
       {100, 119.5},
       {100, 120.5}},
      {R"svg(<path d="M 2 2 L 2 2" stroke-width="1.2" stroke-linecap="round" transform="scale(50)"/>)svg",
       {129, 100},
       {131, 100}},
  };
  for (const TestCase& testCase : kCases) {
    SCOPED_TRACE(testCase.shape);
    auto document = ParseSVG(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" fill="none" stroke="black">)" +
        testCase.shape + "</svg>");
    RenderingContext ctx(document.registry());
    const Entity path = document.querySelector("path")->unsafeEntityHandle().entity();
    const auto rectangleHits = [&](const Vector2d& point) {
      StrokeHitBudget budget = StrokeHitBudget::ForRectQuery();
      return ctx.matchesRect(path, Box2d(point, point + Vector2d(1e-3, 1e-3)), Transform2d(),
                             RectMatch::Intersects, budget);
    };
    EXPECT_THAT(ctx.findIntersecting(testCase.inside), Eq(path));
    EXPECT_THAT(rectangleHits(testCase.inside), testing::IsTrue());
    EXPECT_THAT(ctx.findIntersecting(testCase.outside), Eq(Entity(entt::null)));
    EXPECT_THAT(rectangleHits(testCase.outside), testing::IsFalse());
  }
}

/// The stroke is hit in the gaps of a dash pattern too, on a line and on a subpath of one point.
TEST_F(RenderingContextTest, StrokeHitIgnoresDashes) {
  for (const std::string_view shape :
       {R"(<path d="M 50 50 Z" stroke-dasharray="1 1" stroke-dashoffset="1.5"/>)",
        R"(<path d="M 50 50 H 80" stroke-dasharray="1 50" stroke-dashoffset="2"/>)",
        R"(<path d="M 10 50 L 20 50" stroke-dasharray="1 100" stroke-dashoffset="50"/>)"}) {
    SCOPED_TRACE(shape);
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100" fill="none" stroke="black"
           stroke-width="20" stroke-linecap="square">)svg" +
                             std::string(shape) + "</svg>");
    RenderingContext ctx(document.registry());
    const Entity path = document.querySelector("path")->unsafeEntityHandle().entity();
    const bool isShortLine = shape.find("M 10 50") != std::string_view::npos;
    const Vector2d inside = isShortLine ? Vector2d(15, 50) : Vector2d(41, 41);
    const Vector2d outside = isShortLine ? Vector2d(15, 65) : Vector2d(39, 50);
    EXPECT_THAT(ctx.findIntersecting(inside), Eq(path));
    EXPECT_THAT(ctx.findIntersecting(outside), Eq(Entity(entt::null)));
    StrokeHitBudget budget = StrokeHitBudget::ForRectQuery();
    EXPECT_THAT(ctx.matchesRect(path, Box2d(inside, inside + Vector2d(1e-3, 1e-3)), Transform2d(),
                                RectMatch::Intersects, budget),
                testing::IsTrue());
  }
}

/// A positive-length degenerate segment whose valid empty outline has no ink does not fall back to
/// segment bounds or exhaust the shared rectangle-query budget for subsequent elements.
TEST_F(RenderingContextTest, ValidEmptyStrokeOutlineDoesNotFallbackOrSpendMaxBudget) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100" fill="none" stroke="black"
         stroke-width="10" stroke-linecap="butt">
      <path id="degenerate" d="M 10 50 L 10.00000000001 50"/>
      <path id="diagonal" d="M 30 30 L 70 70"/>
    </svg>
  )svg");
  RenderingContext ctx(document.registry());
  const Entity degenerate = document.querySelector("#degenerate")->unsafeEntityHandle().entity();
  const Entity diagonal = document.querySelector("#diagonal")->unsafeEntityHandle().entity();

  StrokeHitBudget budget = StrokeHitBudget::ForRectQuery();
  EXPECT_THAT(ctx.matchesRect(degenerate, Box2d({9, 49}, {11, 51}), Transform2d(),
                              RectMatch::Intersects, budget),
              testing::IsFalse());
  EXPECT_THAT(budget.spent(), testing::IsFalse());
  // Corner (30, 70) lies inside the diagonal's segment bbox, but outside its exact stroke outline.
  EXPECT_THAT(ctx.matchesRect(diagonal, Box2d({29, 69}, {31, 71}), Transform2d(),
                              RectMatch::Intersects, budget),
              testing::IsFalse());
}

TEST_F(RenderingContextTest, PointerEventsHitUnpaintedStrokeUnlessPaintIsRequired) {
  const auto hitsAt = [this](std::string_view pointerEvents, const Vector2d& point) {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
        <rect x="20" y="20" width="60" height="60" fill="none" stroke="none" stroke-width="20"
              pointer-events=")svg" +
                             std::string(pointerEvents) + R"svg("/>
      </svg>
    )svg");
    return RenderingContext(document.registry()).findIntersecting(point) != entt::null;
  };
  const Vector2d stroke(11, 50);
  const Vector2d outside(9, 50);
  for (const std::string_view keyword : {"visibleStroke", "visible", "stroke", "all"}) {
    SCOPED_TRACE(keyword);
    EXPECT_THAT(hitsAt(keyword, stroke), testing::IsTrue());
    EXPECT_THAT(hitsAt(keyword, outside), testing::IsFalse());
    EXPECT_THAT(hitsAt(keyword, Vector2d(50, 50)),
                Eq(keyword == std::string_view("visible") || keyword == std::string_view("all")));
  }
  for (const std::string_view keyword : {"auto", "visiblePainted", "painted"}) {
    SCOPED_TRACE(keyword);
    EXPECT_THAT(hitsAt(keyword, stroke), testing::IsFalse());
  }
}

TEST_F(RenderingContextTest, StrokeToleranceDoesNotExtendTheFill) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <rect id="r" x="1" y="1" width="1" height="1" transform="scale(100)"/>
    </svg>
  )svg");
  RenderingContext ctx(document.registry());
  const Entity rect = document.querySelector("#r")->unsafeEntityHandle().entity();
  EXPECT_THAT(ctx.findIntersecting(Vector2d(101, 150), HitTestMode::EditorSelection, 8.0),
              Eq(rect));
  EXPECT_THAT(ctx.findIntersecting(Vector2d(95, 150), HitTestMode::EditorSelection, 8.0),
              Eq(Entity(entt::null)));
}

TEST_F(RenderingContextTest, InvalidStrokeToleranceCountsAsZero) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <line id="l" x1="10" y1="50" x2="90" y2="50" stroke="black" stroke-width="10"/>
    </svg>
  )svg");
  RenderingContext ctx(document.registry());
  const Entity line = document.querySelector("#l")->unsafeEntityHandle().entity();
  EXPECT_THAT(ctx.findIntersecting(Vector2d(50, 56), HitTestMode::EditorSelection, 2.0), Eq(line));
  for (const double tolerance :
       {-2.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
    SCOPED_TRACE(tolerance);
    EXPECT_THAT(ctx.findIntersecting(Vector2d(50, 54), HitTestMode::EditorSelection, tolerance),
                Eq(line));
    EXPECT_THAT(ctx.findIntersecting(Vector2d(50, 56), HitTestMode::EditorSelection, tolerance),
                Eq(Entity(entt::null)));
  }
}

TEST_F(RenderingContextTest, StrokeToleranceIsADistanceInTheDocument) {
  struct TestCase {
    std::string line;
    std::vector<Vector2d> hits;    // 1.9 units outside the painted stroke.
    std::vector<Vector2d> misses;  // 2.1 units outside it.
  };
  const TestCase kCases[] = {
      // Paints x from 100 to 300 and y from 45 to 55.
      {R"svg(x1="1" y1="50" x2="3" y2="50" stroke-width="10" transform="scale(100 1)")svg",
       {{200, 43.1}, {200, 56.9}, {98.1, 50}, {301.9, 50}},
       {{200, 42.9}, {200, 57.1}, {97.9, 50}, {302.1, 50}}},
      // The same area, mirrored.
      {R"svg(x1="1" y1="50" x2="3" y2="50" stroke-width="10" transform="matrix(-100 0 0 1 400 0)")svg",
       {{200, 43.1}, {200, 56.9}, {98.1, 50}, {301.9, 50}},
       {{200, 42.9}, {200, 57.1}, {97.9, 50}, {302.1, 50}}},
      // Paints y from 100 to 200, and x - y from 95 to 105.
      {R"svg(x1="100" y1="100" x2="100" y2="200" stroke-width="10" transform="skewX(45)")svg",
       {{256.343, 148.657}, {243.657, 151.343}, {300, 201.9}},
       {{256.485, 148.515}, {243.515, 151.485}, {300, 202.1}}},
      // Paints x from 196 to 204 and y from 100 to 200.
      {R"svg(x1="25" y1="-50" x2="50" y2="-50" stroke-width="2" transform="rotate(90) scale(4)")svg",
       {{205.9, 150}, {194.1, 150}, {200, 201.9}},
       {{206.1, 150}, {193.9, 150}, {200, 202.1}}},
  };
  for (const TestCase& testCase : kCases) {
    SCOPED_TRACE(testCase.line);
    auto document = ParseSVG(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400"><line id="l" fill="none" stroke="black" )svg" +
        testCase.line + "/></svg>");
    RenderingContext ctx(document.registry());
    const Entity line = document.querySelector("#l")->unsafeEntityHandle().entity();
    for (const Vector2d& point : testCase.hits) {
      SCOPED_TRACE(point);
      EXPECT_THAT(ctx.findIntersecting(point, HitTestMode::EditorSelection, 2.0), Eq(line));
      EXPECT_THAT(ctx.findIntersecting(point, HitTestMode::EditorSelection),
                  Eq(Entity(entt::null)));
    }
    for (const Vector2d& point : testCase.misses) {
      SCOPED_TRACE(point);
      EXPECT_THAT(ctx.findIntersecting(point, HitTestMode::EditorSelection, 2.0),
                  Eq(Entity(entt::null)));
    }
  }
}

/// Returns the record of \p entity, or null.
const RenderingContext::HitRecord* FindRecord(
    const std::optional<std::vector<RenderingContext::HitRecord>>& records, Entity entity) {
  if (!records) {
    return nullptr;
  }
  const auto it = std::ranges::find(*records, entity, &RenderingContext::HitRecord::entity);
  return it != records->end() ? &*it : nullptr;
}

TEST_F(RenderingContextTest, StrokeHitOfFarPointDoesNotLookAtThePath) {
  std::string zigzag = "M 100 100";
  for (int i = 1; i <= 5000; ++i) {
    zigzag += " L " + std::to_string(100 + i * 0.02) + (i % 2 == 1 ? " 200" : " 100");
  }
  for (const std::string_view transform : {"scale(1)", "scale(3)", "scale(0.01 2)", "skewX(45)",
                                           "matrix(-2 0 0 2 0 0)", "rotate(30) scale(1 -4)"}) {
    SCOPED_TRACE(transform);
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
        <path id="p" fill="none" stroke="black" stroke-width="4" d=")svg" +
                             zigzag + R"svg(" transform=")svg" + std::string(transform) +
                             R"svg("/>
      </svg>
    )svg");
    RenderingContext ctx(document.registry());
    const auto records = ctx.captureHitGeometry();
    const RenderingContext::HitRecord* found =
        FindRecord(records, document.querySelector("#p")->unsafeEntityHandle().entity());
    ASSERT_THAT(found, NotNull());
    const RenderingContext::HitRecord& record = *found;
    const Transform2d documentFromEntity = record.geometry.entityFromDocumentTransform.inverse();

    // The path is 100 units wide and high. The miter limit of 4 lets the stroke reach 10 units.
    for (const Vector2d& farPoint : {Vector2d(150, 0), Vector2d(150, 300), Vector2d(0, 150),
                                     Vector2d(500, 150), Vector2d(0, 0), Vector2d(500, 300)}) {
      SCOPED_TRACE(farPoint);
      const Vector2d point = documentFromEntity.transformPosition(farPoint);
      for (const double tolerance : {0.0, 0.5}) {
        SCOPED_TRACE(tolerance);
        StrokeHitBudget budget;
        EXPECT_THAT(record.geometry.contains(point, &record.path, tolerance, budget),
                    testing::IsFalse());
        EXPECT_THAT(budget.visitedCommands(), Eq(0u));
      }
    }

    StrokeHitBudget budget;
    EXPECT_THAT(record.geometry.contains(documentFromEntity.transformPosition({150, 150}),
                                         &record.path, 0.0, budget),
                testing::IsTrue());
    EXPECT_THAT(budget.visitedCommands(), Eq(record.path.commands().size()));
  }
}

TEST_F(RenderingContextTest, StrokeHitReachesPastThePathBounds) {
  struct TestCase {
    std::string shape;
    Vector2d hit;   // In the space of the shape, outside the bounds of its path.
    Vector2d miss;  // The same.
    double tolerance;
  };
  const TestCase kCases[] = {
      // The path ends at y = 90, and its miter tip is at y = 39.75.
      {R"svg(d="M 90 190 L 100 90 L 110 190" stroke-miterlimit="20")svg", {100, 42}, {100, 39}, 0},
      // The stroke ends at y = 55, and the tolerance of 2 units at y = 57.
      {R"svg(d="M 10 50 H 90")svg", {50, 56.9}, {50, 57.1}, 2},
      // The end of a butt cap.
      {R"svg(d="M 50 10 V 90")svg", {50, 91.9}, {50, 92.1}, 2},
  };
  // None of these changes a distance along y, or the distance from a horizontal edge.
  for (const std::string_view transform :
       {"scale(1)", "scale(-1 1)", "scale(20 1)", "skewX(45)", "matrix(-1 0 1 1 0 0)"}) {
    SCOPED_TRACE(transform);
    for (const TestCase& testCase : kCases) {
      SCOPED_TRACE(testCase.shape);
      auto document = ParseSVG(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400"><path id="p" fill="none" stroke="black" stroke-width="10" )svg" +
          testCase.shape + " transform=\"" + std::string(transform) + "\"/></svg>");
      RenderingContext ctx(document.registry());
      const auto records = ctx.captureHitGeometry();
      const RenderingContext::HitRecord* found =
          FindRecord(records, document.querySelector("#p")->unsafeEntityHandle().entity());
      ASSERT_THAT(found, NotNull());
      const RenderingContext::HitRecord& record = *found;
      const auto hits = [&](const Vector2d& point) {
        StrokeHitBudget budget;
        return record.geometry.contains(
            record.geometry.entityFromDocumentTransform.inverse().transformPosition(point),
            &record.path, testCase.tolerance, budget);
      };
      EXPECT_THAT(hits(testCase.hit), testing::IsTrue());
      EXPECT_THAT(hits(testCase.miss), testing::IsFalse());
    }
  }
}

TEST_F(RenderingContextTest, StrokeHitWithoutFiniteReachLooksAtThePath) {
  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  const Path path = PathBuilder().moveTo({20, 20}).lineTo({80, 20}).build();
  RenderingContext::HitGeometry geometry;
  geometry.testStroke = true;
  geometry.stroke.width = 10.0;
  geometry.pathBounds = path.bounds();
  const Vector2d farPoint(500, 500);
  const auto visitedCommands = [&](const RenderingContext::HitGeometry& testGeometry) {
    StrokeHitBudget budget;
    EXPECT_THAT(testGeometry.contains(farPoint, &path, 0.0, budget), testing::IsFalse());
    return budget.visitedCommands();
  };
  EXPECT_THAT(visitedCommands(geometry), Eq(0u));

  RenderingContext::HitGeometry infiniteMiter = geometry;
  infiniteMiter.stroke.miterLimit = kInfinity;
  EXPECT_THAT(visitedCommands(infiniteMiter), Eq(path.commands().size()));

  RenderingContext::HitGeometry unknownBounds = geometry;
  unknownBounds.pathBounds = Box2d({kNaN, kNaN}, {kNaN, kNaN});
  EXPECT_THAT(visitedCommands(unknownBounds), Eq(path.commands().size()));
}

TEST_F(RenderingContextTest, StrokeToleranceNeedsAnInvertibleTransform) {
  const Path path = PathBuilder().moveTo({20, 20}).lineTo({80, 20}).build();
  RenderingContext::HitGeometry geometry;
  geometry.testStroke = true;
  geometry.stroke.width = 10.0;
  for (const double scale : {0.0, 1e-200, 1e200, std::numeric_limits<double>::infinity(),
                             std::numeric_limits<double>::quiet_NaN()}) {
    SCOPED_TRACE(scale);
    geometry.entityFromDocumentTransform = Transform2d::Scale(scale, scale);
    StrokeHitBudget budget;
    EXPECT_THAT(geometry.contains(Vector2d(1, 1), &path, 2.0, budget), testing::IsFalse());
  }
}

TEST_F(RenderingContextTest, StrokeToleranceChargesTheBudgetAndKeepsOneMethod) {
  const Path path = PathBuilder().moveTo({20, 20}).lineTo({80, 20}).build();
  RenderingContext::HitGeometry geometry;
  geometry.testStroke = true;
  geometry.stroke.width = 10.0;

  // The first outline spends the budget. The test with the tolerance still uses an outline, which
  // ends at the butt cap.
  StrokeHitBudget budget(path.commands().size());
  EXPECT_THAT(geometry.contains(Vector2d(83, 20), &path, 2.0, budget), testing::IsFalse());
  EXPECT_THAT(budget.spent(), testing::IsTrue());

  // After that, only the distance to the line counts.
  EXPECT_THAT(geometry.contains(Vector2d(83, 20), &path, 2.0, budget), testing::IsTrue());
  EXPECT_THAT(geometry.contains(Vector2d(50, 13.1), &path, 2.0, budget), testing::IsTrue());
  EXPECT_THAT(geometry.contains(Vector2d(50, 12.9), &path, 2.0, budget), testing::IsFalse());

  // The document draws x at a hundredth, so the tolerance alone reaches the line and is charged.
  // The bounds keep the test without a tolerance from charging anything.
  geometry.entityFromDocumentTransform = Transform2d::Scale(100, 1);
  geometry.pathBounds = path.bounds();
  StrokeHitBudget unevenBudget(path.commands().size());
  EXPECT_THAT(geometry.contains(Vector2d(0.5, 55), &path, 2.0, unevenBudget), testing::IsFalse());
  EXPECT_THAT(unevenBudget.spent(), testing::IsTrue());
}

TEST_F(RenderingContextTest, StrokeHitUsesDistanceOnceItsBudgetIsSpent) {
  const Path path = PathBuilder().moveTo({20, 80}).lineTo({20, 20}).lineTo({80, 20}).build();
  RenderingContext::HitGeometry geometry;
  geometry.testStroke = true;
  geometry.stroke.width = 10.0;
  const Vector2d edge(50, 15.5);
  const Vector2d outside(50, 14.5);
  const Vector2d miterCorner(15.5, 15.5);

  StrokeHitBudget budget(path.commands().size());
  EXPECT_THAT(geometry.contains(miterCorner, &path, 0.0, budget), testing::IsTrue());
  EXPECT_THAT(budget.spent(), testing::IsTrue());

  EXPECT_THAT(geometry.contains(miterCorner, &path, 0.0, budget), testing::IsFalse());
  EXPECT_THAT(geometry.contains(edge, &path, 0.0, budget), testing::IsTrue());
  EXPECT_THAT(geometry.contains(outside, &path, 0.0, budget), testing::IsFalse());

  // The middle of this curve is at (50, 50).
  const Path curve = PathBuilder().moveTo({20, 80}).quadTo({50, 20}, {80, 80}).build();
  EXPECT_THAT(geometry.contains(Vector2d(50, 45.5), &curve, 0.0, budget), testing::IsTrue());
  EXPECT_THAT(geometry.contains(Vector2d(50, 44.5), &curve, 0.0, budget), testing::IsFalse());
}

/// The budget counts every outline that is built.
TEST_F(RenderingContextTest, StrokeHitCountsEveryAttempt) {
  PathBuilder builder;
  for (int i = 0; i < 4000; ++i) {
    builder.addCircle({100 + i * 0.001, 100}, 0.1);
  }
  const Path path = builder.build();
  RenderingContext::HitGeometry geometry;
  geometry.testStroke = true;
  geometry.stroke = StrokeStyle{.width = 40.0, .join = LineJoin::Bevel};

  // The coarser outline alone fits in the budget.
  bool usedCoarserOutline = false;
  const Path outline = path.strokeToFill(geometry.stroke, 0.04, &usedCoarserOutline);
  ASSERT_THAT(usedCoarserOutline, testing::IsTrue());
  ASSERT_THAT(path.commands().size() + outline.points().size(),
              testing::Lt(StrokeHitBudget::kMaximumPoints));

  StrokeHitBudget budget;
  EXPECT_THAT(geometry.contains(Vector2d(102, 115), &path, 0.0, budget), testing::IsTrue());
  EXPECT_THAT(budget.spent(), testing::IsTrue());
}

/// The tests of one rectangle query share a budget. Once it is spent, a stroke is matched by the
/// bounds of its path segments, widened by half the stroke width.
TEST_F(RenderingContextTest, RectangleQueryUsesSegmentBoundsOnceItsBudgetIsSpent) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <path d="M 20 20 L 50 80 H 90" fill="none" stroke="black" stroke-width="10"/>
    </svg>
  )svg");
  RenderingContext ctx(document.registry());
  const Entity path = document.querySelector("path")->unsafeEntityHandle().entity();
  ctx.findIntersecting(Vector2d(0, 0));  // Prepares the render tree.
  const auto matches = [&](const Box2d& rect, RectMatch match, StrokeHitBudget& budget) {
    return ctx.matchesRect(path, rect, Transform2d(), match, budget);
  };
  const Box2d onTheStroke({70, 75.5}, {71, 76});
  const Box2d besideTheDiagonal({45, 25}, {46, 26});  // Inside its bounds.
  const Box2d outsideBothSegments({60, 40}, {80, 60});
  const Box2d around({10, 10}, {96, 90});
  const Box2d tight({15.2, 17}, {91, 86});  // Encloses the stroke, but not the widened bounds.

  StrokeHitBudget full = StrokeHitBudget::ForRectQuery();
  EXPECT_THAT(matches(onTheStroke, RectMatch::Intersects, full), testing::IsTrue());
  EXPECT_THAT(matches(besideTheDiagonal, RectMatch::Intersects, full), testing::IsFalse());
  EXPECT_THAT(matches(outsideBothSegments, RectMatch::Intersects, full), testing::IsFalse());
  EXPECT_THAT(matches(around, RectMatch::Encloses, full), testing::IsTrue());
  EXPECT_THAT(matches(tight, RectMatch::Encloses, full), testing::IsTrue());
  EXPECT_THAT(full.spent(), testing::IsFalse());

  // The path has three commands, and its outline spends the rest.
  StrokeHitBudget small(4);
  EXPECT_THAT(matches(besideTheDiagonal, RectMatch::Intersects, small), testing::IsFalse());
  EXPECT_THAT(small.spent(), testing::IsTrue());
  EXPECT_THAT(matches(besideTheDiagonal, RectMatch::Intersects, small), testing::IsTrue());
  EXPECT_THAT(matches(onTheStroke, RectMatch::Intersects, small), testing::IsTrue());
  EXPECT_THAT(matches(outsideBothSegments, RectMatch::Intersects, small), testing::IsFalse());
  EXPECT_THAT(matches(around, RectMatch::Encloses, small), testing::IsTrue());
  EXPECT_THAT(matches(tight, RectMatch::Encloses, small), testing::IsFalse());

  // A path that is too long for the budget gets no outline at all, and is not charged.
  StrokeHitBudget tooSmall(2);
  EXPECT_THAT(matches(besideTheDiagonal, RectMatch::Intersects, tooSmall), testing::IsTrue());
  EXPECT_THAT(tooSmall.spent(), testing::IsFalse());
}

/// A path that turns at every one of its \p segments lines, between y = 100 and y = 200.
Path ZigzagPath(int segments) {
  PathBuilder builder;
  builder.moveTo({100, 100});
  for (int i = 1; i <= segments; ++i) {
    builder.lineTo({100.0 + 100.0 * i / segments, i % 2 == 1 ? 200.0 : 100.0});
  }
  return builder.build();
}

/// The hit geometry of a \p path with a 10 units wide stroke.
RenderingContext::HitGeometry StrokeGeometryOf(const Path& path) {
  RenderingContext::HitGeometry geometry;
  geometry.testStroke = true;
  geometry.stroke.width = 10.0;
  geometry.pathBounds = path.bounds();
  return geometry;
}

TEST_F(RenderingContextTest, StrokeHitReachIgnoresTheMiterLimitOfOtherJoins) {
  const Path path = ZigzagPath(5000);
  RenderingContext::HitGeometry geometry = StrokeGeometryOf(path);
  for (const double miterLimit : {4.0, 1e308, std::numeric_limits<double>::max()}) {
    SCOPED_TRACE(miterLimit);
    geometry.stroke.miterLimit = miterLimit;
    for (const LineJoin join : {LineJoin::Bevel, LineJoin::Round}) {
      SCOPED_TRACE(static_cast<int>(join));
      geometry.stroke.join = join;
      // The stroke ends 5 units from the path, and the tolerance 2 units further.
      for (const Vector2d& farPoint : {Vector2d(150, 92), Vector2d(150, 208), Vector2d(92, 150),
                                       Vector2d(208, 150), Vector2d(1e9, 150)}) {
        SCOPED_TRACE(farPoint);
        StrokeHitBudget budget;
        EXPECT_THAT(geometry.contains(farPoint, &path, 2.0, budget), testing::IsFalse());
        EXPECT_THAT(budget.visitedCommands(), Eq(0u));
      }
    }
  }
}

TEST_F(RenderingContextTest, StrokeHitReachesTheCornersOfSquareCaps) {
  const Path path = PathBuilder().moveTo({20, 20}).lineTo({80, 80}).build();
  RenderingContext::HitGeometry geometry = StrokeGeometryOf(path);
  geometry.stroke.join = LineJoin::Bevel;
  geometry.stroke.cap = LineCap::Square;
  // The end of the stroke has a corner at (87.07, 80).
  StrokeHitBudget budget;
  EXPECT_THAT(geometry.contains(Vector2d(86.9, 80), &path, 0.0, budget), testing::IsTrue());
  EXPECT_THAT(geometry.contains(Vector2d(87.2, 80), &path, 0.0, budget), testing::IsFalse());
}

TEST_F(RenderingContextTest, StrokeHitReachesMiterTipsWithHugeMiterLimits) {
  // The tip is at y = 90 - 5 / sin(atan(0.01)) = -410.02.
  const Path path = PathBuilder().moveTo({99, 190}).lineTo({100, 90}).lineTo({101, 190}).build();
  RenderingContext::HitGeometry geometry = StrokeGeometryOf(path);
  for (const double miterLimit : {101.0, 1e308, std::numeric_limits<double>::max(),
                                  std::numeric_limits<double>::infinity()}) {
    SCOPED_TRACE(miterLimit);
    geometry.stroke.miterLimit = miterLimit;
    StrokeHitBudget budget;
    EXPECT_THAT(geometry.contains(Vector2d(100, -400), &path, 0.0, budget), testing::IsTrue());
    EXPECT_THAT(geometry.contains(Vector2d(100, -411), &path, 0.0, budget), testing::IsFalse());
  }
}

TEST_F(RenderingContextTest, StrokeHitChargesThePathsThatAHugeMiterLimitReaches) {
  const Path path = ZigzagPath(5000);
  RenderingContext::HitGeometry geometry = StrokeGeometryOf(path);
  geometry.stroke.miterLimit = 1e308;
  constexpr std::size_t kBudget = 20000;
  StrokeHitBudget budget(kBudget);
  for (int i = 0; i < 100; ++i) {
    EXPECT_THAT(geometry.contains(Vector2d(1e9, 150), &path, 2.0, budget), testing::IsFalse());
  }
  // The path that crosses the limit is still looked at, once for each of the two distances.
  EXPECT_THAT(budget.visitedCommands(), testing::Le(kBudget + 2 * path.commands().size()));
}

TEST_F(RenderingContextTest, StrokeHitOfPathOverItsBudgetUsesDistance) {
  // More diagonals than are copied at once, whose bounds contain every point below, and then a
  // line, a curve and a closed shape.
  PathBuilder builder;
  builder.moveTo({0, 0});
  for (int i = 0; i < 40000; ++i) {
    builder.lineTo(i % 2 == 0 ? Vector2d(100, 100) : Vector2d(0, 0));
  }
  builder.moveTo({70, 20}).lineTo({90, 20});
  builder.moveTo({10, 60}).quadTo({20, 100}, {30, 60});
  builder.moveTo({60, 5}).lineTo({80, 5}).lineTo({80, 1}).lineTo({60, 1}).closePath();
  const Path path = builder.build();
  RenderingContext::HitGeometry geometry = StrokeGeometryOf(path);
  geometry.stroke.width = 2.0;
  geometry.stroke.join = LineJoin::Bevel;

  struct TestCase {
    Vector2d point;
    bool hit;
    bool hitWithTolerance;  //!< With a tolerance of 1 unit.
  };
  const TestCase kCases[] = {
      {{50, 50}, true, true},     // On the diagonals.
      {{80, 20.9}, true, true},   // On the line.
      {{80, 21.9}, false, true},  // Next to it.
      {{90.9, 20}, true, true},   // Past its butt cap, which the distance does not know.
      {{20, 80.9}, true, true},   // On the curve.
      {{20, 81.9}, false, true},  // Next to it.
      {{59.1, 3}, true, true},    // On the closing line.
      {{58.1, 3}, false, true},   // Next to it.
      {{80, 40}, false, false},   // Not near the path, but inside the bounds of the diagonals.
  };
  for (const TestCase& testCase : kCases) {
    SCOPED_TRACE(testCase.point);
    StrokeHitBudget budget(path.commands().size() - 1);
    EXPECT_THAT(geometry.contains(testCase.point, &path, 0.0, budget), Eq(testCase.hit));
    EXPECT_THAT(geometry.contains(testCase.point, &path, 1.0, budget),
                Eq(testCase.hitWithTolerance));
  }
}

TEST_F(RenderingContextTest, StrokeHitByDistanceMeasuresTheToleranceInTheDocument) {
  // The document draws the path mirrored and at a hundredth of its length, from x = 3 to x = 1.
  const Path path = PathBuilder().moveTo({100, 50}).lineTo({300, 50}).build();
  RenderingContext::HitGeometry geometry = StrokeGeometryOf(path);
  geometry.entityFromDocumentTransform.data[0] = -100.0;
  geometry.entityFromDocumentTransform.data[4] = 400.0;
  const auto hits = [&](const Vector2d& point) {
    StrokeHitBudget budget(0);
    return geometry.contains(point, &path, 2.0, budget);
  };
  // Half the stroke width is 0.05 units there, and the tolerance adds 2.
  EXPECT_THAT(hits({5.04, 50}), testing::IsTrue());
  EXPECT_THAT(hits({5.06, 50}), testing::IsFalse());
  EXPECT_THAT(hits({-1.04, 50}), testing::IsTrue());
  EXPECT_THAT(hits({-1.06, 50}), testing::IsFalse());
}

TEST_F(RenderingContextTest, StrokeHitDoesNotLookAtThePathForInvalidPoints) {
  const Path path = ZigzagPath(10);
  RenderingContext::HitGeometry geometry = StrokeGeometryOf(path);
  // The inverse of a transform that scales by zero.
  geometry.entityFromDocumentTransform = Transform2d::Scale(0.0, 0.0).inverse();
  // Charging the path once would spend the second budget.
  for (const std::size_t points :
       {std::size_t(0), path.commands().size(), StrokeHitBudget::kMaximumPoints}) {
    SCOPED_TRACE(points);
    StrokeHitBudget budget(points);
    EXPECT_THAT(geometry.contains(Vector2d(150, 150), &path, 2.0, budget), testing::IsFalse());
    EXPECT_THAT(budget.visitedCommands(), Eq(0u));
    EXPECT_THAT(budget.spent(), Eq(points == 0));
  }
}

TEST_F(RenderingContextTest, FarPathsDoNotUseTheBudgetOfFindAllIntersecting) {
  // The outline of the path in front has more points than one hit test may build.
  std::string zigzag = "M 0 300";
  for (int i = 0; i < 25000; ++i) {
    zigzag += "l.01 9l.01-9";
  }
  for (const std::string_view join : {"bevel", "round"}) {
    SCOPED_TRACE(join);
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 600 600" fill="none" stroke="black"
           stroke-width="10">
        <path id="back" d="M 20 80 V 20 H 80"/>
        <path stroke-miterlimit="1e308" stroke-linejoin=")svg" +
                             std::string(join) + "\" d=\"" + zigzag + "\"/></svg>");
    RenderingContext ctx(document.registry());
    const Entity back = document.querySelector("#back")->unsafeEntityHandle().entity();
    const Vector2d miterCorner(15.5, 15.5);
    EXPECT_THAT(ctx.findAllIntersecting(miterCorner), testing::ElementsAre(back));
  }
}

TEST_F(RenderingContextTest, FindIntersectingRectReturnsFrontToBackOrder) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="back" x="0" y="0" width="100" height="100" fill="red"/>
      <rect id="front" x="25" y="25" width="50" height="50" fill="blue"/>
      <rect id="outside" x="80" y="80" width="10" height="10" fill="green"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  const Entity backEntity = document.querySelector("#back")->unsafeEntityHandle().entity();
  const Entity frontEntity = document.querySelector("#front")->unsafeEntityHandle().entity();

  const std::vector<Entity> hits = ctx.findIntersectingRect(Box2d::FromXYWH(30, 30, 10, 10));
  ASSERT_THAT(hits.size(), Gt(1u));
  EXPECT_EQ(hits.front(), frontEntity);
  EXPECT_THAT(hits, testing::Contains(backEntity));
}

TEST_F(RenderingContextTest, RecursiveMarkerKeepsNestedSubtreeOutsideParentRenderRange) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <marker id="a" markerWidth="6" markerHeight="6" refX="1" refY="3" orient="auto">
          <use href="#recursive-path" transform="matrix(-1 0 0 1 6 0)"/>
        </marker>
        <marker id="b" markerWidth="6" markerHeight="6" refX="5" refY="3" orient="auto">
          <use href="#recursive-path"/>
        </marker>
        <path id="recursive-path" d="M 1 1 5 3 1 5" fill="none" stroke="blue"
              marker-start="url(#a)" marker-end="url(#b)"/>
      </defs>
      <path id="host" d="M 10 10 L 190 190" fill="none" stroke="green" stroke-width="5"
            marker-start="url(#a)" marker-end="url(#b)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  Registry& registry = document.registry();
  const Entity hostEntity = document.querySelector("#host")->unsafeEntityHandle().entity();
  const auto& hostInstance = registry.get<RenderingInstanceComponent>(hostEntity);
  ASSERT_TRUE(hostInstance.markerStart.has_value());
  ASSERT_TRUE(hostInstance.markerStart->subtreeInfo.has_value());

  const SubtreeInfo& rootInfo = *hostInstance.markerStart->subtreeInfo;
  const int rootFirstOrder =
      registry.get<RenderingInstanceComponent>(rootInfo.firstRenderedEntity).drawOrder;
  const int rootLastOrder =
      registry.get<RenderingInstanceComponent>(rootInfo.lastRenderedEntity).drawOrder;

  const RenderingInstanceComponent* nestedPath = nullptr;
  for (const Entity entity : registry.view<RenderingInstanceComponent>()) {
    const auto& candidate = registry.get<RenderingInstanceComponent>(entity);
    const auto* id = registry.try_get<IdComponent>(candidate.dataEntity);
    if (id && id->id() == "recursive-path" && candidate.drawOrder >= rootFirstOrder &&
        candidate.drawOrder <= rootLastOrder && candidate.markerEnd.has_value()) {
      nestedPath = &candidate;
      break;
    }
  }

  ASSERT_THAT(nestedPath, NotNull());
  ASSERT_TRUE(nestedPath->markerEnd->subtreeInfo.has_value());
  const int nestedLastOrder =
      registry
          .get<RenderingInstanceComponent>(nestedPath->markerEnd->subtreeInfo->lastRenderedEntity)
          .drawOrder;
  // Nested markers are rendered through their referencing path, not as part of the parent's direct
  // range. Renderer cleanup must still skip their separate inline ranges after drawing the parent.
  EXPECT_GT(nestedLastOrder, rootLastOrder);
}

// --- full restyle ---

namespace {

/// A document whose styles depend on SMIL animation: an animated fill and geometry on a shape drawn
/// through `<use>`, a `<use>` whose target is animated, and an animated inherited color.
std::string AnimatedRestyleDocument(std::string_view shapeClass) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 16">
      <style>.a { stroke: green } .b { stroke: purple; stroke-width: 2px }</style>
      <defs>
        <rect id="shape" class=")svg" +
         std::string(shapeClass) + R"svg(" width="8" height="8" fill="red">
          <animate attributeName="fill" from="red" to="blue" dur="2s"/>
          <animate attributeName="x" from="0" to="4" dur="2s"/>
        </rect>
        <circle id="dot" class="a" r="4"/>
        <circle id="ring" class="a" r="4" fill="none"/>
      </defs>
      <g id="group" color="black">
        <set attributeName="color" to="red"/>
        <use id="instance" href="#shape"/>
        <use id="retargeted" href="#dot" x="16"><set attributeName="href" to="#ring"/></use>
        <rect id="local" y="8" width="8" height="8" fill="currentColor"/>
      </g>
    </svg>)svg";
}

}  // namespace

TEST_F(RenderingContextTest, AnimatedDocumentFullRestyleMatchesFirstFrame) {
  // A class edit restyles the whole document. After its frame, every computed style, animated or
  // not and in the document or a shadow tree, must equal what a document parsed with the edit
  // already applied computes on its first frame at the same time.
  auto edited = ParseSVG(AnimatedRestyleDocument("a"));
  edited.setTime(1);
  RenderingContext editedContext(edited.registry());
  editedContext.instantiateRenderTree(false, warningSink_);
  edited.querySelector("#shape")->setClassName("b");
  editedContext.instantiateRenderTree(false, warningSink_);

  auto reference = ParseSVG(AnimatedRestyleDocument("b"));
  reference.setTime(1);
  RenderingContext referenceContext(reference.registry());
  referenceContext.instantiateRenderTree(false, warningSink_);

  EXPECT_THAT(PositionedStyles(edited), testing::ElementsAreArray(PositionedStyles(reference)));

  // The comparison is not vacuous: the edited frame applied both the new class and the animation.
  const PropertyRegistry& shape = edited.querySelector("#shape")->getComputedStyle();
  EXPECT_THAT(shape.stroke.get(),
              Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(128, 0, 128, 0xFF))))));
  EXPECT_THAT(shape.fill.get(), Optional(testing::Ne(PaintServer(
                                    PaintServer::Solid(css::Color(css::RGBA(0xFF, 0, 0, 0xFF)))))));
  EXPECT_THAT(edited.querySelector("#local")->getComputedStyle().color.get(),
              Optional(css::Color(css::RGBA(0xFF, 0, 0, 0xFF))));
}

TEST_F(RenderingContextTest, FullRestyleRecomputesElementsTheEditDidNotTouch) {
  // A class edit invalidates only the edited element's own style; the full restyle it requests
  // must still recompute the rest, here a child inheriting the class's fill and a sibling selected
  // through it.
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
      <style>.a { fill: red } .b { fill: blue } .b + rect { stroke: green }</style>
      <g id="group" class="a"><rect id="child" width="8" height="8"/></g>
      <rect id="sibling" x="8" width="8" height="8"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
  document.querySelector("#group")->setClassName("b");
  ctx.instantiateRenderTree(false, warningSink_);

  EXPECT_THAT(document.querySelector("#child")->getComputedStyle().fill.get(),
              Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF))))));
  EXPECT_THAT(document.querySelector("#sibling")->getComputedStyle().stroke.get(),
              Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0x80, 0, 0xFF))))));
}

TEST_F(RenderingContextTest, PartialRebuildRestylesOnlyDirtyEntities) {
  // An `opacity` write marks only its element dirty. With retained updates off the frame takes the
  // full rebuild, but without a full restyle it must keep every other computed style: one element
  // is cascaded, testing only its candidates (the `*:not(svg)` user agent rule and `rect`), which
  // both match with one declaration each, its local declarations are copied once into its new
  // record on a cache miss for the newly specified opacity, and nothing is discarded.
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
      <style>rect { fill: blue }</style>
      <rect id="edited" width="8" height="8"/>
      <circle cx="12" cy="12" r="4"/>
    </svg>
  )svg");
  Registry& registry = document.registry();
  registry.ctx().emplace<RenderTreeState>().retainedUpdatesEnabled = false;

  RenderingContext ctx(registry);
  ctx.instantiateRenderTree(false, warningSink_);
  const StyleCascadeCounters styleBefore = registry.ctx().get<StyleCascadeMetrics>().counters;
  const RenderTreeState::Counters rebuildsBefore = registry.ctx().get<RenderTreeState>().counters;

  document.querySelector("#edited")->setAttribute("opacity", "0.5");
  ctx.instantiateRenderTree(false, warningSink_);

  EXPECT_EQ(registry.ctx().get<RenderTreeState>().counters.fullRebuilds,
            rebuildsBefore.fullRebuilds + 1);
  EXPECT_THAT(registry.ctx().get<StyleCascadeMetrics>().counters - styleBefore,
              Eq(StyleCascadeCounters{.elementsCascaded = 1,
                                      .rulesTested = 2,
                                      .rulesMatched = 2,
                                      .declarationsApplied = 2,
                                      .fullClears = 0,
                                      .budgetRejections = 0,
                                      .registryCopies = 1,
                                      .matchedPropertiesCacheMisses = 1}));
}

TEST_F(RenderingContextTest, FullRestyleMatchesUseHostWithoutItsShadowTree) {
  // A `<use>` shadow tree is not part of the host's children for selector matching, so `:empty`
  // and `:has()` must match the same way on the first frame and after an edit restyles the whole
  // document, even though the shadow root is attached under the host while the frame is built.
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
      <style>
        use { fill: blue }
        use:empty { fill: green }
        g:has(rect) { stroke: red }
      </style>
      <defs><rect id="shape" width="8" height="8"/></defs>
      <g id="group"><use id="instance" href="#shape"/></g>
      <circle id="other" r="1"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
  const std::vector<PositionedStyle> firstFrame = PositionedStyles(document);

  document.querySelector("#other")->setClassName("edited");
  ctx.instantiateRenderTree(false, warningSink_);

  EXPECT_THAT(PositionedStyles(document), testing::ElementsAreArray(firstFrame));
  const PaintServer green(PaintServer::Solid(css::Color(css::RGBA(0, 0x80, 0, 0xFF))));
  EXPECT_THAT(document.querySelector("#instance")->getComputedStyle().fill.get(), Optional(green));
  EXPECT_THAT(document.querySelector("#group")->getComputedStyle().stroke.get(),
              Optional(PaintServer(PaintServer::None())));
}

TEST_F(RenderingContextTest, RetainedUpdateMatchesUseHostWithoutItsShadowTree) {
  // Selectors on document elements must not see a `<use>` shadow tree, which is attached under
  // its host while a frame is built: not through `:has()`, structural pseudo-classes or sibling
  // combinators (the `title` rules see the host's document child next to the attached shadow
  // root). A retained update restyles with the shadow tree attached, so it must match exactly as
  // the first frame and a full rebuild do.
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
      <style>
        g:has(rect) { stroke: red }
        g:has(> use > rect) { stroke-width: 3 }
        use:has(rect) { fill: red }
        use:empty { fill: green }
        title:last-child { stroke: red }
        title:only-child { stroke-width: 3 }
        title:nth-last-child(1) { stroke-opacity: 0.5 }
        title:has(~ rect) { fill: red }
        title:has(+ *) { fill-opacity: 0.5 }
      </style>
      <defs><rect id="shape" width="8" height="8"/></defs>
      <g id="group"><use id="instance" href="#shape"><title id="label">x</title></use></g>
    </svg>
  )svg";
  auto document = ParseSVG(kSource);

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);
  const auto& counters = document.registry().ctx().get<RenderTreeState>().counters;
  const auto fullRebuilds = counters.fullRebuilds;
  const auto retainedUpdates = counters.retainedUpdates;

  // An opacity write restyles the group and its subtree, including the host and its document
  // child, through the retained update.
  document.querySelector("#group")->setAttribute("opacity", "0.5");
  ctx.instantiateRenderTree(false, warningSink_);
  ASSERT_EQ(counters.fullRebuilds, fullRebuilds);
  ASSERT_GT(counters.retainedUpdates, retainedUpdates);

  const auto none = PaintServer(PaintServer::None());
  EXPECT_THAT(document.querySelector("#group")->getComputedStyle().stroke.get(), Optional(none));

  // Every style is what the first frame of the document authored with the edit computes.
  auto authored = ParseSVG(std::string(kSource).replace(std::string(kSource).find("id=\"group\""),
                                                        10, "id=\"group\" opacity=\"0.5\""));
  RenderingContext authoredCtx(authored.registry());
  authoredCtx.instantiateRenderTree(false, warningSink_);
  EXPECT_THAT(PositionedStyles(document), testing::ElementsAreArray(PositionedStyles(authored)));

  // A class edit takes the full rebuild, which must agree.
  document.querySelector("#group")->setClassName("edited");
  ctx.instantiateRenderTree(false, warningSink_);
  ASSERT_GT(counters.fullRebuilds, fullRebuilds);
  EXPECT_THAT(PositionedStyles(document), testing::ElementsAreArray(PositionedStyles(authored)));
}

/// Matches a computed style whose properties set by the selectors of
/// `ShadowTreeSelectorsMatchWithinTheirOwnTree` equal those of \p expected, naming each mismatch.
testing::Matcher<const PropertyRegistry&> SelectorStyledLike(const PropertyRegistry& expected) {
  using testing::AllOf;
  using testing::ResultOf;
  return AllOf(
      ResultOf(
          "fill", [](const PropertyRegistry& p) { return p.fill.get(); }, Eq(expected.fill.get())),
      ResultOf(
          "stroke", [](const PropertyRegistry& p) { return p.stroke.get(); },
          Eq(expected.stroke.get())),
      ResultOf(
          "stroke-width", [](const PropertyRegistry& p) { return p.strokeWidth.get(); },
          Eq(expected.strokeWidth.get())),
      ResultOf(
          "opacity", [](const PropertyRegistry& p) { return p.opacity.get(); },
          Eq(expected.opacity.get())),
      ResultOf(
          "stroke-opacity", [](const PropertyRegistry& p) { return p.strokeOpacity.get(); },
          Eq(expected.strokeOpacity.get())),
      ResultOf(
          "fill-opacity", [](const PropertyRegistry& p) { return p.fillOpacity.get(); },
          Eq(expected.fillOpacity.get())));
}

TEST_F(RenderingContextTest, ShadowTreeSelectorsMatchWithinTheirOwnTree) {
  // Inside a `<use>` shadow tree, structural pseudo-classes, sibling combinators and `:has()`
  // match among the cloned elements as they do among the elements they clone, except the instance
  // root, the clone of the referenced element, which is the only element of its tree: the host's
  // own children are not its siblings. Here the referenced `<g>` is also an only child, so its
  // clone matches as it does.
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
      <style>
        rect:first-child { fill: green }
        .a + .b { stroke: green }
        rect:nth-child(2) { stroke-width: 3 }
        g:has(> .b) { opacity: 0.5 }
        g:only-child { stroke-opacity: 0.5 }
        g:first-child { fill-opacity: 0.5 }
      </style>
      <defs><g id="template"><rect class="a" width="2" height="2"/><rect class="b" width="2" height="2"/></g></defs>
      <use id="instance" href="#template"><title>x</title></use>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  // Each clone computes what the element it clones computes, apart from inheritance from the
  // host, which these properties do not depend on.
  Registry& registry = document.registry();
  int clones = 0;
  for (const auto& [entity, shadow] : registry.view<components::ShadowEntityComponent>().each()) {
    const auto* cloneStyle = registry.try_get<components::ComputedStyleComponent>(entity);
    const auto* lightStyle =
        registry.try_get<components::ComputedStyleComponent>(shadow.lightEntity);
    ASSERT_NE(cloneStyle, nullptr);
    ASSERT_NE(lightStyle, nullptr);
    EXPECT_THAT(*cloneStyle->properties(), SelectorStyledLike(*lightStyle->properties()))
        << "clone of " << registry.get<donner::components::TreeComponent>(entity).tagName();
    ++clones;
  }
  EXPECT_EQ(clones, 3);
}

TEST_F(RenderingContextTest, ShadowTreeRootIsTheOnlyElementOfItsTree) {
  // A `<use>` instance root is the only element child of its tree for selector purposes: index 1
  // of 1, first and last of its type, whatever its host's own children; and the host's children
  // never count it. The same holds for a nested instance root and on every path.
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
      <style>
        g:nth-child(1) { opacity: 0.5 }
        g:nth-child(2) { opacity: 0.1 }
        g:nth-last-child(1) { flood-color: green }
        g:nth-last-child(2) { flood-color: red }
        g:nth-of-type(1) { stop-color: green }
        g:nth-of-type(2) { stop-color: red }
        g:nth-last-of-type(1) { lighting-color: green }
        g:nth-last-of-type(2) { lighting-color: red }
        g:nth-child(1 of .t) { text-decoration-color: green }
        g:nth-last-child(1 of .z) { text-decoration-color: red }
        desc:nth-child(1) { stroke-width: 2 }
        title:nth-child(2) { stroke-width: 3 }
        title:nth-last-child(1) { stroke-opacity: 0.5 }
        desc:nth-last-of-type(1) { fill-opacity: 0.5 }
        #other-restyle { fill: blue }
      </style>
      <defs>
        <rect id="unused" width="1" height="1"/>
        <g id="inner" class="t"><rect width="1" height="1"/></g>
        <g id="outer" class="t"><rect width="1" height="1"/><use href="#inner"/></g>
      </defs>
      <g id="parent"><use id="host" href="#outer"><desc id="d"/><title id="n"/></use></g>
      <circle id="other" r="1"/>
    </svg>
  )svg";
  auto document = ParseSVG(kSource);
  Registry& registry = document.registry();
  const Entity inner = document.querySelector("#inner")->entityHandle().entity();
  const Entity outer = document.querySelector("#outer")->entityHandle().entity();

  const auto expectRootRule = [&](std::string_view path) {
    SCOPED_TRACE(path);
    int roots = 0;
    for (const auto& [entity, shadow] : registry.view<components::ShadowEntityComponent>().each()) {
      if (!registry.all_of<components::ShadowTreeRootComponent>(entity) ||
          (shadow.lightEntity != inner && shadow.lightEntity != outer)) {
        continue;
      }
      ++roots;
      const PropertyRegistry& root =
          *registry.get<components::ComputedStyleComponent>(entity).properties();
      // Non-inherited properties, so a match cannot come from the host's ancestors.
      const css::Color green(css::RGBA(0, 0x80, 0, 0xFF));
      EXPECT_THAT(root.opacity.get(), Optional(0.5));
      EXPECT_THAT(root.floodColor.get(), Optional(green));
      EXPECT_THAT(root.stopColor.get(), Optional(green));
      EXPECT_THAT(root.lightingColor.get(), Optional(green));
      EXPECT_THAT(root.textDecorationColor.get(), Optional(green));
    }
    // The main instance root (a clone of `#outer`) and the nested one (a clone of `#inner`).
    EXPECT_EQ(roots, 2);

    // The host's own children keep their places among themselves: `<desc>` first, `<title>`
    // second and last.
    const auto styleOf = [&](const char* id) -> const PropertyRegistry& {
      const auto& tree = registry.get<donner::components::TreeComponent>(
          document.querySelector("#host")->entityHandle().entity());
      for (Entity child = tree.firstChild(); child != entt::null;
           child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
        if (const auto* idComponent = registry.try_get<components::IdComponent>(child);
            idComponent != nullptr && idComponent->id() == id) {
          return *registry.get<components::ComputedStyleComponent>(child).properties();
        }
      }
      ADD_FAILURE() << "no host child " << id;
      static const PropertyRegistry kEmpty;
      return kEmpty;
    };
    EXPECT_THAT(styleOf("d").strokeWidth.get(), Optional(Lengthd(2, Lengthd::Unit::None)));
    EXPECT_THAT(styleOf("d").fillOpacity.get(), Optional(0.5));
    EXPECT_THAT(styleOf("n").strokeWidth.get(), Optional(Lengthd(3, Lengthd::Unit::None)));
    EXPECT_THAT(styleOf("n").strokeOpacity.get(), Optional(0.5));
  };

  RenderingContext ctx(registry);
  ctx.instantiateRenderTree(false, warningSink_);
  expectRootRule("first frame");

  const auto& counters = registry.ctx().get<RenderTreeState>().counters;
  auto other = document.querySelector("#other");
  ASSERT_THAT(other, Optional(testing::_));
  const auto fullRebuilds = counters.fullRebuilds;
  const auto classUpdates = counters.retainedUpdates;
  other->setClassName("edited");
  ctx.instantiateRenderTree(false, warningSink_);
  EXPECT_EQ(counters.fullRebuilds, fullRebuilds);
  EXPECT_EQ(counters.retainedUpdates, classUpdates + 1);
  expectRootRule("retained class edit");

  // An ID edit still restyles the document and rebuilds its shadow instances.
  other->setId("other-restyle");
  ctx.instantiateRenderTree(false, warningSink_);
  ASSERT_EQ(counters.fullRebuilds, fullRebuilds + 1);
  EXPECT_THAT(other->getComputedStyle().fill.get(),
              Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA::RGB(0, 0, 255))))));
  expectRootRule("full restyle");

  const auto retainedUpdates = counters.retainedUpdates;
  document.querySelector("#parent")->setAttribute("opacity", "0.5");
  ctx.instantiateRenderTree(false, warningSink_);
  ASSERT_GT(counters.retainedUpdates, retainedUpdates);
  expectRootRule("retained update");
}

TEST_F(RenderingContextTest, PatternOffscreenShadowRootStructuralPseudoClasses) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
      <style>
        pattern:root { opacity: 0.1; }
        pattern:nth-child(1) { opacity: 0.5; }
        pattern:nth-child(2) { opacity: 0.2; }
        pattern:nth-last-child(1) { flood-color: green; }
        pattern:nth-last-child(2) { flood-color: red; }
        pattern:nth-of-type(1) { stop-color: green; }
        pattern:nth-of-type(2) { stop-color: red; }
        pattern:nth-last-of-type(1) { lighting-color: green; }
        pattern:nth-last-of-type(2) { lighting-color: red; }
        pattern:first-child:last-child:only-child:first-of-type:last-of-type:only-of-type {
          text-decoration-color: green;
        }
        defs pattern { stroke: red; }
      </style>
      <defs>
        <rect id="unused" width="1" height="1"/>
        <pattern id="pat" width="4" height="4" patternUnits="userSpaceOnUse">
          <rect width="4" height="4" fill="blue"/>
        </pattern>
      </defs>
      <rect width="16" height="16" fill="url(#pat)"/>
    </svg>
  )svg";

  auto document = ParseSVG(kSource);
  Registry& registry = document.registry();
  const Entity pat = document.querySelector("#pat")->entityHandle().entity();

  RenderingContext ctx(registry);
  ctx.instantiateRenderTree(false, warningSink_);

  int roots = 0;
  for (const auto& [entity, shadow] : registry.view<components::ShadowEntityComponent>().each()) {
    if (!registry.all_of<components::ShadowTreeRootComponent>(entity) ||
        shadow.lightEntity != pat) {
      continue;
    }
    ++roots;
    const PropertyRegistry& root =
        *registry.get<components::ComputedStyleComponent>(entity).properties();
    const css::Color green(css::RGBA(0, 0x80, 0, 0xFF));
    EXPECT_THAT(root.opacity.get(), Optional(0.5));
    EXPECT_THAT(root.floodColor.get(), Optional(green));
    EXPECT_THAT(root.stopColor.get(), Optional(green));
    EXPECT_THAT(root.lightingColor.get(), Optional(green));
    EXPECT_THAT(root.textDecorationColor.get(), Optional(green));
    EXPECT_EQ(root.stroke.get(), PaintServer(PaintServer::None()));
  }
  EXPECT_EQ(roots, 1);
}

// --- context-fill / context-stroke resolution ---

/// Matches a ResolvedPaintServer holding a solid color equal to @p expectedColor.
MATCHER_P(IsSolidPaint, expectedColor, "is solid paint " + testing::PrintToString(expectedColor)) {
  const auto* solid = std::get_if<PaintServer::Solid>(&arg);
  if (!solid) {
    *result_listener << "which is not a solid paint (variant index " << arg.index() << ")";
    return false;
  }
  if (solid->color != expectedColor) {
    *result_listener << "whose color is " << solid->color;
    return false;
  }
  return true;
}

/// Matches a ResolvedPaintServer holding PaintServer::None.
MATCHER(IsNoPaint, "is no paint") {
  if (!std::holds_alternative<PaintServer::None>(arg)) {
    *result_listener << "which holds variant index " << arg.index();
    return false;
  }
  return true;
}

/// Matches a ResolvedPaintServer holding a PaintResolvedReference whose contextRemap matches
/// @p remapMatcher.
MATCHER_P(IsPaintReferenceWithRemap, remapMatcher, "is a paint reference with a context remap") {
  const auto* ref = std::get_if<PaintResolvedReference>(&arg);
  if (!ref) {
    *result_listener << "which is not a paint reference (variant index " << arg.index() << ")";
    return false;
  }
  if (!ref->contextRemap.has_value()) {
    *result_listener << "which has no context remap";
    return false;
  }
  return testing::ExplainMatchResult(remapMatcher, *ref->contextRemap, result_listener);
}

/// Matches a PaintContextRemap field-by-field: bounds, entityFromContextTransform,
/// resolveAtDrawTime, seededFromStroke.
MATCHER_P4(RemapIs, boundsMatcher, entityFromContextMatcher, resolveAtDrawTimeValue,
           seededFromStrokeValue, "") {
  bool matched = true;
  if (!testing::ExplainMatchResult(boundsMatcher, arg.contextBounds, result_listener)) {
    *result_listener << " (contextBounds " << arg.contextBounds << ") ";
    matched = false;
  }
  if (!testing::ExplainMatchResult(entityFromContextMatcher, arg.entityFromContextTransform,
                                   result_listener)) {
    *result_listener << " (entityFromContextTransform " << arg.entityFromContextTransform << ") ";
    matched = false;
  }
  if (arg.resolveAtDrawTime != resolveAtDrawTimeValue) {
    *result_listener << " (resolveAtDrawTime is " << arg.resolveAtDrawTime << ") ";
    matched = false;
  }
  if (arg.seededFromStroke != seededFromStrokeValue) {
    *result_listener << " (seededFromStroke is " << arg.seededFromStroke << ") ";
    matched = false;
  }
  return matched;
}

class RenderingContextContextPaintTest : public RenderingContextTest {
protected:
  /// Find the rendering instance whose data entity carries the given id. Prefers shadow
  /// instances (content instantiated through <use> or markers) over the light instance.
  const RenderingInstanceComponent* findInstanceByDataId(Registry& registry, std::string_view id) {
    const RenderingInstanceComponent* result = nullptr;
    for (const Entity entity : registry.view<RenderingInstanceComponent>()) {
      const auto& instance = registry.get<RenderingInstanceComponent>(entity);
      const auto* idComponent = registry.try_get<IdComponent>(instance.dataEntity);
      if (idComponent && idComponent->id() == id) {
        if (result == nullptr || instance.isShadow(registry)) {
          result = &instance;
        }
      }
    }
    return result;
  }
};

TEST_F(RenderingContextContextPaintTest, UseContextSolidPaintsSwapFillAndStroke) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <path id="consumer" fill="context-stroke" stroke="context-fill" d="M 10 10 H 90 V 90 Z"/>
      </defs>
      <use href="#consumer" fill="blue" stroke="green"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const auto* instance = findInstanceByDataId(document.registry(), "consumer");
  ASSERT_THAT(instance, NotNull());
  EXPECT_THAT(instance->resolvedFill, IsSolidPaint(css::Color(css::RGBA(0, 0x80, 0, 0xFF))));
  EXPECT_THAT(instance->resolvedStroke, IsSolidPaint(css::Color(css::RGBA(0, 0, 0xFF, 0xFF))));
}

TEST_F(RenderingContextContextPaintTest, ContextPaintWithoutContextElementResolvesToNone) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <rect id="consumer" x="10" y="10" width="80" height="80"
            fill="context-fill" stroke="context-stroke"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const auto* instance = findInstanceByDataId(document.registry(), "consumer");
  ASSERT_THAT(instance, NotNull());
  EXPECT_THAT(instance->resolvedFill, IsNoPaint());
  EXPECT_THAT(instance->resolvedStroke, IsNoPaint());
}

TEST_F(RenderingContextContextPaintTest, UseContextGradientCarriesRemapWithContextBounds) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <linearGradient id="lg">
        <stop offset="0" stop-color="white"/>
        <stop offset="1" stop-color="green"/>
      </linearGradient>
      <defs>
        <g id="g1">
          <rect id="consumer" x="50" y="50" width="100" height="100" fill="context-fill"/>
          <rect x="30" y="40" width="20" height="20" fill="context-fill"/>
        </g>
      </defs>
      <use href="#g1" fill="url(#lg)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const auto* instance = findInstanceByDataId(document.registry(), "consumer");
  ASSERT_THAT(instance, NotNull());

  // The context bounding box is the union of the <use> content in the use's space, and the
  // consumer shares the use's coordinate space (no transforms), so the remap transform is
  // identity and is fully determined at instantiation time.
  EXPECT_THAT(instance->resolvedFill,
              IsPaintReferenceWithRemap(RemapIs(
                  BoxEq(Vector2Eq(30.0, 40.0), Vector2Eq(150.0, 150.0)), TransformIsIdentity(),
                  /*resolveAtDrawTimeValue=*/false, /*seededFromStrokeValue=*/false)));
}

TEST_F(RenderingContextContextPaintTest, UseContextGradientRemapAccountsForConsumerTransform) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <linearGradient id="lg">
        <stop offset="0" stop-color="white"/>
        <stop offset="1" stop-color="green"/>
      </linearGradient>
      <defs>
        <g id="g1" transform="translate(10 20)">
          <rect id="consumer" x="50" y="50" width="100" height="100" fill="context-fill"/>
        </g>
      </defs>
      <use href="#g1" fill="url(#lg)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const auto* instance = findInstanceByDataId(document.registry(), "consumer");
  ASSERT_THAT(instance, NotNull());

  // The consumer sits inside a translate(10 20) group; the paint is evaluated in the use
  // element's space, so the remap maps use space -> consumer local space: translate(-10, -20).
  EXPECT_THAT(instance->resolvedFill,
              IsPaintReferenceWithRemap(
                  RemapIs(testing::_, TransformEq(Transform2d::Translate(Vector2d(-10.0, -20.0))),
                          /*resolveAtDrawTimeValue=*/false, /*seededFromStrokeValue=*/false)));
}

TEST_F(RenderingContextContextPaintTest, MarkerContextPaintsResolveAtDrawTime) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <linearGradient id="lg">
        <stop offset="0" stop-color="white"/>
        <stop offset="1" stop-color="green"/>
      </linearGradient>
      <marker id="m1" refX="10" refY="10" markerWidth="20" markerHeight="20">
        <path id="consumer" d="M 10 0 16 20 H 4 Z" fill="context-fill" stroke="context-stroke"/>
      </marker>
      <path id="host" fill="url(#lg)" stroke="green" d="M 20 30 L 180 30 L 100 170 Z"
            marker-start="url(#m1)"/>
    </svg>
  )svg");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  const auto* instance = findInstanceByDataId(document.registry(), "consumer");
  ASSERT_THAT(instance, NotNull());

  // A gradient inherited into marker content is evaluated against the referencing shape's
  // bounding box, with the concrete transform substituted per marker placement at draw time.
  EXPECT_THAT(instance->resolvedFill,
              IsPaintReferenceWithRemap(
                  RemapIs(BoxEq(Vector2Eq(20.0, 30.0), Vector2Eq(180.0, 170.0)), testing::_,
                          /*resolveAtDrawTimeValue=*/true, /*seededFromStrokeValue=*/false)));

  // Solid context paints pass through unchanged.
  EXPECT_THAT(instance->resolvedStroke, IsSolidPaint(css::Color(css::RGBA(0, 0x80, 0, 0xFF))));
}

TEST_F(RenderingContextContextPaintTest, NestedUseTakesInnermostContext) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <path id="consumer" stroke="context-fill" fill="context-stroke"
              d="M 10 10 H 90 V 90 Z"/>
      </defs>
      <use id="use2" href="#consumer" stroke="green" fill="blue"/>
      <use id="use1" href="#use2" stroke="red" fill="yellow"/>
    </svg>
  )");

  RenderingContext ctx(document.registry());
  ctx.instantiateRenderTree(false, warningSink_);

  // Every instance of the consumer (one per <use>) takes its paints from the *innermost*
  // referencing <use> (use2): the context element is the element referencing the shadow tree
  // the consumer was instantiated into.
  int matched = 0;
  Registry& registry = document.registry();
  for (const Entity entity : registry.view<RenderingInstanceComponent>()) {
    const auto& instance = registry.get<RenderingInstanceComponent>(entity);
    const auto* idComponent = registry.try_get<IdComponent>(instance.dataEntity);
    if (!idComponent || idComponent->id() != "consumer" || !instance.isShadow(registry)) {
      continue;
    }

    ++matched;
    EXPECT_THAT(instance.resolvedFill, IsSolidPaint(css::Color(css::RGBA(0, 0x80, 0, 0xFF))));
    EXPECT_THAT(instance.resolvedStroke, IsSolidPaint(css::Color(css::RGBA(0, 0, 0xFF, 0xFF))));
  }
  EXPECT_EQ(matched, 2);
}

}  // namespace donner::svg::components
