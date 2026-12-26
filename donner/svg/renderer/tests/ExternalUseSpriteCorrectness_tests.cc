/// @file
/// CPU-invariant counters for an animated external-use sprite: the sprite sheet is restyled only
/// when an occurrence's inputs change, never on frames that only move the `<use>`.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStopElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/AttachedIdLookup.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/renderer/tests/ExternalUseSpriteScene.h"

namespace donner::svg::tests {
namespace {

/// Counts constructions of \p Component in a document.
template <typename Component>
class ConstructionCounter {
public:
  explicit ConstructionCounter(SVGDocument document) : document_(std::move(document)) {
    document_.registry()
        .template on_construct<Component>()
        .template connect<&ConstructionCounter::onConstruct>(*this);
  }

  ~ConstructionCounter() {
    document_.registry()
        .template on_construct<Component>()
        .template disconnect<&ConstructionCounter::onConstruct>(*this);
  }

  ConstructionCounter(const ConstructionCounter&) = delete;
  ConstructionCounter& operator=(const ConstructionCounter&) = delete;

  std::size_t constructions() const { return constructions_; }

private:
  void onConstruct(Registry&, Entity) { ++constructions_; }

  SVGDocument document_;
  std::size_t constructions_ = 0;
};

/// Counts element restyles in a document: each restyle constructs a computed style.
class RestyleCounter : public ConstructionCounter<components::ComputedStyleComponent> {
public:
  using ConstructionCounter::ConstructionCounter;

  std::size_t restyles() const { return constructions(); }
};

/// Counts rendering-instance builds in a document: each render-tree rebuild constructs them anew.
using InstanceBuildCounter = ConstructionCounter<components::RenderingInstanceComponent>;

/// Renders a self-contained document, recording a test failure if it does not parse.
RendererBitmap RenderStandalone(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << parsed.error();
    return {};
  }
  Renderer renderer;
  renderer.draw(parsed.result());
  return renderer.takeSnapshot();
}

SVGDocument SpriteSheet(const ExternalUseSpriteScene& scene) {
  return SVGDocument::CreateFromHandle(*scene.host.resource);
}

SVGDocument SpriteSheetOf(const ExternalUseDocument& host) {
  return SVGDocument::CreateFromHandle(*host.resource);
}

TEST(ExternalUseSpriteCorrectnessTest, MovingTheUseDoesNotRestyleTheSpriteSheet) {
  std::optional<ExternalUseSpriteScene> scene = MakeExternalUseSpriteScene(SpriteKind::Vector);
  ASSERT_THAT(scene, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(scene->host.document);
  ASSERT_THAT(*scene->host.resource, testing::NotNull());

  RestyleCounter counter(SpriteSheet(*scene));
  for (int frame = 1; frame <= 8; ++frame) {
    MoveExternalUseSprite(*scene, frame);
    renderer.draw(scene->host.document);
  }
  EXPECT_EQ(counter.restyles(), 0u);
}

TEST(ExternalUseSpriteCorrectnessTest, ReturningToDrawnSpritesDoesNotRestyleTheSpriteSheet) {
  std::optional<ExternalUseSpriteScene> scene = MakeExternalUseSpriteScene(SpriteKind::Vector);
  ASSERT_THAT(scene, testing::Optional(testing::_));
  Renderer renderer;
  for (int sprite = 0; sprite < kSpriteSheetSpriteCount; ++sprite) {
    SetExternalUseSprite(*scene, sprite);
    renderer.draw(scene->host.document);
  }

  RestyleCounter counter(SpriteSheet(*scene));
  for (int sprite = 0; sprite < kSpriteSheetSpriteCount; ++sprite) {
    SetExternalUseSprite(*scene, sprite);
    MoveExternalUseSprite(*scene, sprite);
    renderer.draw(scene->host.document);
  }
  EXPECT_EQ(counter.restyles(), 0u);
}

TEST(ExternalUseSpriteCorrectnessTest, AnimatedFramesMatchAFreshRenderOfTheSameState) {
  constexpr int kFrames = 3 * kFramesPerSpriteChange + 1;
  std::optional<ExternalUseSpriteScene> animated = MakeExternalUseSpriteScene(SpriteKind::Vector);
  ASSERT_THAT(animated, testing::Optional(testing::_));
  Renderer animatedRenderer;
  for (int frame = 0; frame < kFrames; ++frame) {
    AdvanceExternalUseSpriteFrame(*animated, frame);
    animatedRenderer.draw(animated->host.document);
  }

  std::optional<ExternalUseSpriteScene> fresh = MakeExternalUseSpriteScene(SpriteKind::Vector);
  ASSERT_THAT(fresh, testing::Optional(testing::_));
  MoveExternalUseSprite(*fresh, kFrames - 1);
  SetExternalUseSprite(*fresh, (kFrames - 1) / kFramesPerSpriteChange);
  Renderer freshRenderer;
  freshRenderer.draw(fresh->host.document);

  editor::tests::CompareBitmapToBitmap(animatedRenderer.takeSnapshot(),
                                       freshRenderer.takeSnapshot(), "external-use-sprite-animated",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(ExternalUseSpriteCorrectnessTest, HostStyleChangeRestylesTheRetainedTarget) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use id="tile-use" href="sprites.svg#tile" fill="red"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);

  host->document.querySelector("#tile-use")->setStyle("fill: blue");
  const RendererBitmap expected = RenderStandalone(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="blue"/>
      </svg>)svg");
  for (int frame = 0; frame < 2; ++frame) {
    renderer.draw(host->document);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                         "external-use-host-style-change-" + std::to_string(frame),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(ExternalUseSpriteCorrectnessTest, TargetMutationRestylesEveryRetainedTarget) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#a" fill="red"/>
        <use href="sprites.svg#b" x="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="a" width="8" height="8"/>
        <rect id="b" width="8" height="8"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);

  SVGDocument resource = SVGDocument::CreateFromHandle(*host->resource);
  resource.querySelector("#b")->setAttribute(xml::XMLQualifiedNameRef("fill-opacity"), "0.5");
  renderer.draw(host->document);

  const RendererBitmap expected = RenderStandalone(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="red"/>
        <rect x="8" width="8" height="8" fill="blue" fill-opacity="0.5"/>
      </svg>)svg");
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                       "external-use-target-mutation",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(ExternalUseSpriteCorrectnessTest, EvictedTargetsInheritHostStyleWhenDrawnAgain) {
  constexpr int kTargets = 40;
  std::string resource = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">)svg";
  for (int target = 0; target < kTargets; ++target) {
    resource += "<rect id=\"t" + std::to_string(target) + "\" width=\"8\" height=\"8\"/>";
  }
  resource += "</svg>";
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use id="tile-use" href="sprites.svg#t0" fill="red"/>
      </svg>)svg",
      std::move(resource));
  ASSERT_THAT(host, testing::Optional(testing::_));
  SVGUseElement use = host->document.querySelector("#tile-use")->cast<SVGUseElement>();
  Renderer renderer;
  for (int target = 0; target < kTargets; ++target) {
    use.setHref(RcString("sprites.svg#t" + std::to_string(target)));
    renderer.draw(host->document);
  }
  use.setHref(RcString("sprites.svg#t0"));
  renderer.draw(host->document);

  const RendererBitmap expected = RenderStandalone(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="red"/>
      </svg>)svg");
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                       "external-use-evicted-target",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(ExternalUseSpriteCorrectnessTest, EvictingADescendantForgetsItsRetainedAncestorsInputs) {
  // Drawing the child and then the group retains both, the child without inputs. The fillers then
  // take the remaining 30 of the 32 retention slots, and the last one evicts the least recently
  // drawn entry, the child, while the group stays retained.
  constexpr int kFillers = 31;
  std::string resource = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <g id="group"><rect id="child" width="8" height="8"/></g>)svg";
  for (int filler = 0; filler < kFillers; ++filler) {
    resource += "<rect id=\"t" + std::to_string(filler) + "\" width=\"8\" height=\"8\"/>";
  }
  resource += "</svg>";
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use id="tile-use" href="sprites.svg#child" fill="red"/>
      </svg>)svg",
      std::move(resource));
  ASSERT_THAT(host, testing::Optional(testing::_));
  SVGUseElement use = host->document.querySelector("#tile-use")->cast<SVGUseElement>();
  Renderer renderer;
  renderer.draw(host->document);
  use.setHref(RcString("sprites.svg#group"));
  renderer.draw(host->document);
  for (int filler = 0; filler + 1 < kFillers; ++filler) {
    use.setHref(RcString("sprites.svg#t" + std::to_string(filler)));
    renderer.draw(host->document);
  }
  {
    RestyleCounter counter(SpriteSheetOf(*host));
    use.setHref(RcString("sprites.svg#t" + std::to_string(kFillers - 1)));
    renderer.draw(host->document);
    EXPECT_EQ(counter.restyles(), 2u) << "the last filler and the child it evicts";
  }
  {
    RestyleCounter counter(SpriteSheetOf(*host));
    use.setHref(RcString("sprites.svg#group"));
    renderer.draw(host->document);
    // The eviction forgets the inputs of the overlapping group, so the group and its child restyle
    // once more. The pixels do not depend on that restyle: the evicted child was restyled by
    // inheriting from the group, which is still styled for its occurrence.
    EXPECT_EQ(counter.restyles(), 2u) << "the group's restyle after its child's eviction";
  }

  const RendererBitmap expected = RenderStandalone(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="red"/>
      </svg>)svg");
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                       "external-use-evicted-descendant",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Draws \p document \p frames times, comparing every frame with \p expected rendered standalone.
void ExpectFrames(SVGDocument& document, Renderer& renderer, int frames, std::string_view expected,
                  const std::string& label) {
  const RendererBitmap want = RenderStandalone(expected);
  for (int frame = 0; frame < frames; ++frame) {
    renderer.draw(document);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), want,
                                         label + "-" + std::to_string(frame),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(ExternalUseRetentionTest, FeImageFragmentInheritsTheCurrentOccurrencePaint) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use id="left" href="sprites.svg#tile" fill="red"/>
        <use href="sprites.svg#tile" x="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <g id="tile">
          <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="8" height="8">
            <feImage href="#source"/>
          </filter>
          <rect id="source" width="8" height="8"/>
          <rect width="8" height="8" fill="white"/>
          <rect width="8" height="8" fill="black" filter="url(#f)"/>
        </g>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  // Cover the original shape so only the filter can supply the inherited paint.
  Renderer renderer;
  ExpectFrames(host->document, renderer, 2, R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
      <rect width="8" height="8" fill="red"/>
      <rect x="8" width="8" height="8" fill="blue"/>
    </svg>)svg",
               "feimage-inherited-paints");
  auto left = host->document.querySelector("#left");
  ASSERT_THAT(left, testing::Optional(testing::_));
  left->setStyle("fill: green");
  ExpectFrames(host->document, renderer, 2, R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
      <rect width="8" height="8" fill="green"/>
      <rect x="8" width="8" height="8" fill="blue"/>
    </svg>)svg",
               "feimage-edited-inherited-paint");
}

TEST(ExternalUseRetentionTest, CrossSubtreeGradientKeepsDocumentStyle) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#b" color="red"/>
        <use href="sprites.svg#a" x="8" color="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <g id="b">
          <linearGradient id="g"><stop offset="0" stop-color="currentColor"/><stop offset="1" stop-color="currentColor"/></linearGradient>
          <rect width="8" height="8" fill="url(#g)"/>
        </g>
        <rect id="a" width="8" height="8" fill="url(#g)"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <linearGradient id="r"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="red"/></linearGradient>
        <linearGradient id="k"><stop offset="0" stop-color="black"/><stop offset="1" stop-color="black"/></linearGradient>
        <rect width="8" height="8" fill="url(#r)"/>
        <rect x="8" width="8" height="8" fill="url(#k)"/>
      </svg>)svg",
               "cross-subtree-gradient");
}

TEST(ExternalUseRetentionTest, OutOfDrawComputedStyleOnRetainedRoot) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="sprites.svg#a" fill="red"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="a" width="8" height="8"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);
  SVGDocument resource = SVGDocument::CreateFromHandle(*host->resource);
  resource.querySelector("#a")->setAttribute(xml::XMLQualifiedNameRef("fill-opacity"), "1");
  (void)resource.querySelector("#a")->getComputedStyle();
  ExpectFrames(host->document, renderer, 2,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="red"/>
      </svg>)svg",
               "out-of-draw-computed-style");
}

TEST(ExternalUseRetentionTest, OutOfDrawComputedStyleObservesHostStyle) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="sprites.svg#a" fill="red"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="a" width="8" height="8"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  SVGDocument resource = SVGDocument::CreateFromHandle(*host->resource);
  const PropertyRegistry& style = resource.querySelector("#a")->getComputedStyle();
  EXPECT_THAT(style.fill.get().value(),
              testing::Eq(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 0xFF))))))
      << "target document's own computed style leaks the host occurrence";
}

TEST(ExternalUseRetentionTest, RetainedOccurrenceKeepsTheHostStyleItWasStyledWith) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use id="tile-use" href="sprites.svg#a" fill="red"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="a" width="8" height="8"/>
      </svg>)svg",
      /*disableStyleCache=*/true);
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);
  auto useElement = host->document.querySelector("#tile-use");
  ASSERT_THAT(useElement, testing::Optional(testing::_));
  EntityHandle use = useElement->entityHandle();
  const auto* useStyle = use.try_get<components::ComputedStyleComponent>();
  ASSERT_THAT(useStyle, testing::NotNull());
  const std::weak_ptr<const components::ComputedStyle> hostStyle = useStyle->style;
  // The cache is disabled so it cannot keep the host record alive for the occurrence.

  // A restyle of the host drops its computed style; the retained occurrence was styled under that
  // record and must keep it, with the values it had, until the occurrence is styled again.
  use.remove<components::ComputedStyleComponent>();
  const std::shared_ptr<const components::ComputedStyle> retained = hostStyle.lock();
  ASSERT_THAT(retained, testing::NotNull())
      << "the retained occurrence does not own the host style";
  EXPECT_THAT(
      retained->properties.fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))))));

  useElement->setStyle("fill: blue");
  const RendererBitmap expected = RenderStandalone(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="blue"/>
      </svg>)svg");
  for (int frame = 0; frame < 2; ++frame) {
    renderer.draw(host->document);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                         "retained-host-style-change-" + std::to_string(frame),
                                         editor::tests::PixelmatchIdentityParams());
  }
  EXPECT_THAT(
      retained->properties.fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))))));
}

TEST(ExternalUseRetentionTest, SameTargetTwoStylesOneFrame) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#a" fill="red"/>
        <use href="sprites.svg#a" x="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="a" width="8" height="8"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="red"/><rect x="8" width="8" height="8" fill="blue"/>
      </svg>)svg",
               "same-target-two-styles");
}

/// Full rebuilds of the sprite sheet of \p host so far.
std::uint64_t FullRebuilds(const ExternalUseDocument& host) {
  SVGDocument sheet = SpriteSheetOf(host);
  return sheet.unsafeRegistry().ctx().get<components::RenderTreeState>().counters.fullRebuilds;
}

/// Elements visited so far to find out whether a symbol keeps its layout in another size.
std::uint64_t SizeIndependenceVisits(const ExternalUseDocument& host) {
  return SpriteSheetOf(host)
      .unsafeRegistry()
      .ctx()
      .get<components::RenderTreeState>()
      .counters.sizeIndependenceVisits;
}

/// Compares \p frames frames of \p host with \p expected, without a tolerance, and expects no full
/// rebuild of the sprite sheet after the first of them.
void ExpectSettledFrames(ExternalUseDocument& host, Renderer& renderer, int frames,
                         const std::string& expected, std::string_view label) {
  const RendererBitmap expectedBitmap = RenderStandalone(expected);
  std::uint64_t rebuilds = 0;
  for (int frame = 0; frame < frames; ++frame) {
    renderer.draw(host.document);
    const std::string frameLabel = std::string(label) + "-" + std::to_string(frame);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expectedBitmap, frameLabel,
                                         editor::tests::PixelmatchIdentityParams());
    if (frame > 0) {
      EXPECT_THAT(FullRebuilds(host), testing::Eq(rebuilds)) << frameLabel;
    }
    rebuilds = FullRebuilds(host);
  }
}

/// The content of a `<symbol>` without a `viewBox`, or that of its instances.
struct SymbolContent {
  std::string_view label;    ///< Refers to a string literal.
  std::string_view content;  ///< Refers to a string literal.
};

std::string DocumentOf64(std::string_view content) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg" +
         std::string(content) + "</svg>";
}

/// A file with `#s`, which holds \p content, and with \p defs.
std::string SheetOfOneSymbol(std::string_view content, std::string_view attributes = "",
                             std::string_view defs = "") {
  return DocumentOf64(std::string(defs) + "<symbol id=\"s\" " + std::string(attributes) + ">" +
                      std::string(content) + "</symbol>");
}

/// Four uses of one symbol, in two alternating sizes. They share one fill, because another one
/// restyles the symbol.
constexpr std::string_view kUsesInTwoSizes = R"svg(
    <use href="sprites.svg#s" width="16" height="16" fill="red"/>
    <use href="sprites.svg#s" x="16" width="8" height="8" fill="red"/>
    <use href="sprites.svg#s" x="32" width="16" height="16" fill="red"/>
    <use href="sprites.svg#s" x="48" width="8" height="8" fill="red"/>)svg";

/// What \ref kUsesInTwoSizes draws, without any `<use>`.
std::string InstancesInTwoSizes(std::string_view content, std::string_view defs = "") {
  const auto instance = [&](std::string_view attributes) {
    return "<svg " + std::string(attributes) + ">" + std::string(content) + "</svg>";
  };
  return DocumentOf64(std::string(defs) + instance(R"(width="16" height="16" fill="red")") +
                      instance(R"(x="16" width="8" height="8" fill="red")") +
                      instance(R"(x="32" width="16" height="16" fill="red")") +
                      instance(R"(x="48" width="8" height="8" fill="red")"));
}

// A symbol clips its content to the size of each `<use>`, also when it keeps one layout for all.
TEST(ExternalUseRetentionTest, SymbolInAbsoluteLengthsIsClippedToEachSize) {
  const SymbolContent cases[] = {
      {"clipped", R"svg(<rect width="16" height="8" fill="red"/>
          <rect x="16" width="8" height="8" fill="red"/>
          <rect x="32" width="16" height="8" fill="red"/>
          <rect x="48" width="8" height="8" fill="red"/>)svg"},
      {"visible", R"svg(<rect width="16" height="12" fill="red"/>
          <rect x="16" width="16" height="12" fill="red"/>
          <rect x="32" width="16" height="12" fill="red"/>
          <rect x="48" width="16" height="12" fill="red"/>)svg"},
  };
  for (const auto& [label, expected] : cases) {
    const bool visible = label == "visible";
    std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
        DocumentOf64(R"svg(<use href="sprites.svg#s" width="16" height="8" fill="red"/>
          <use href="sprites.svg#s" x="16" width="8" height="8" fill="red"/>
          <use href="sprites.svg#s" x="32" width="16" height="8" fill="red"/>
          <use href="sprites.svg#s" x="48" width="8" height="8" fill="red"/>)svg"),
        SheetOfOneSymbol(R"svg(<rect width="16" height="12"/>)svg",
                         visible ? R"(overflow="visible")" : ""));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    ExpectSettledFrames(*host, renderer, 3, DocumentOf64(expected), label);
  }
}

TEST(ExternalUseRetentionTest, SymbolInAbsoluteLengthsKeepsOneLayoutForAllSizes) {
  constexpr SymbolContent kCases[] = {
      {"rect", R"svg(<rect x="1" y="2" width="5" height="4"/>)svg"},
      {"rounded-rect", R"svg(<rect width="7" height="6" rx="2" ry="1"/>)svg"},
      {"circle", R"svg(<circle cx="4" cy="4" r="3"/>)svg"},
      {"ellipse", R"svg(<ellipse cx="4" cy="4" rx="3" ry="2"/>)svg"},
      {"line", R"svg(<line x1="1" y1="1" x2="6" y2="7" stroke="black" stroke-width="2"/>)svg"},
      {"path", R"svg(<path d="M1 1H12V6H1Z"/>)svg"},
      {"polygon", R"svg(<polygon points="1,1 7,1 4,7"/>)svg"},
      {"polyline", R"svg(<polyline points="1,1 7,1 4,7" fill="none" stroke="black"/>)svg"},
      {"units", R"svg(<rect x="1px" width="1mm" height="4pt"/>)svg"},
      {"dashes", R"svg(<path d="M0 4H12" stroke="black" stroke-width="2"
          stroke-dasharray="2 1" stroke-dashoffset="1"/>)svg"},
      {"group", R"svg(<g opacity="0.5"><g fill="green"><rect width="6" height="6"/></g>
          <circle cx="6" cy="6" r="2"/></g>)svg"},
      {"transform", R"svg(<rect width="4" height="4" transform="translate(2 1) scale(0.5)"/>)svg"},
      {"transform-origin", R"svg(<rect width="6" height="6" transform="scale(0.5)"
          transform-origin="4px 2px"/>)svg"},
      {"group-transform",
       R"svg(<g transform="translate(2 1)"><rect width="4" height="4"/></g>)svg"},
      {"descriptions", R"svg(<title>A <a>b</a></title><desc>C</desc>
          <g><title>D</title><rect width="6" height="6"><desc>E</desc></rect></g>
          <metadata><rect id="m" width="50%" height="50%"/><use href="#m"/></metadata>)svg"},
  };
  for (const auto& [label, content] : kCases) {
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(DocumentOf64(kUsesInTwoSizes), SheetOfOneSymbol(content));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    ExpectSettledFrames(*host, renderer, 3, InstancesInTwoSizes(content), label);
  }
}

// Content that depends on the size, or that is not known to be independent of it.
TEST(ExternalUseRetentionTest, SymbolInOtherLengthsFollowsEachSize) {
  constexpr std::string_view kDefs = R"svg(<defs>
      <linearGradient id="gradient"><stop stop-color="red"/>
        <stop offset="1" stop-color="blue"/></linearGradient>
      <clipPath id="clip"><rect width="4" height="4"/></clipPath>
      <mask id="mask"><rect width="4" height="4" fill="white"/></mask>
      <marker id="marker" markerWidth="2" markerHeight="2"><rect width="2" height="2"/></marker>
      <filter id="filter"><feOffset dx="1"/></filter>
      <rect id="half" width="50%" height="50%"/></defs>)svg";
  constexpr SymbolContent kCases[] = {
      {"rect", R"svg(<rect x="25%" y="25%" width="50%" height="50%"/>)svg"},
      {"rounded-rect", R"svg(<rect width="7" height="6" rx="10%"/>)svg"},
      {"circle", R"svg(<circle cx="50%" cy="50%" r="25%"/>)svg"},
      {"ellipse", R"svg(<ellipse cx="50%" cy="50%" rx="25%" ry="50%"/>)svg"},
      {"line", R"svg(<line x2="100%" y2="100%" stroke="black"/>)svg"},
      {"math", R"svg(<rect width="calc(50% + 1px)" height="4"/>)svg"},
      {"em", R"svg(<rect font-size="8px" width="0.5em" height="4"/>)svg"},
      {"viewport-units", R"svg(<rect width="10vw" height="4"/>)svg"},
      {"stroke-width", R"svg(<path d="M0 4H8" stroke="black" stroke-width="25%"/>)svg"},
      {"dash-array", R"svg(<path d="M0 4H16" stroke="black" stroke-dasharray="25%"/>)svg"},
      {"dash-offset", R"svg(<path d="M0 4H16" stroke="black" stroke-dasharray="4"
          stroke-dashoffset="25%"/>)svg"},
      {"inherited-stroke-width", R"svg(<g stroke-width="25%"><path d="M0 4H8" stroke="black"/>
          </g>)svg"},
      {"style-width", R"svg(<rect style="width: 50%" height="4"/>)svg"},
      {"variable", R"svg(<rect style="--w: 50%" width="var(--w)" height="4"/>)svg"},
      {"style-transform", R"svg(<rect style="transform: translate(50%, 0)" width="4" height="4"/>
          )svg"},
      {"transform-origin", R"svg(<rect transform="scale(0.5)" transform-origin="50% 50%"
          width="8" height="8"/>)svg"},
      {"in-group", R"svg(<g><rect width="2" height="2"/><rect width="50%" height="4"/></g>)svg"},
      {"nested-svg", R"svg(<svg width="50%" height="50%"><rect width="50%" height="8"/></svg>)svg"},
      {"default-size", R"svg(<svg><rect width="50%" height="50%"/></svg>)svg"},
      {"use", R"svg(<use href="#half"/>)svg"},
      {"gradient", R"svg(<rect width="8" height="4" fill="url(#gradient)"/>)svg"},
      {"clip-path", R"svg(<rect width="8" height="8" clip-path="url(#clip)"/>)svg"},
      {"mask", R"svg(<rect width="8" height="8" mask="url(#mask)"/>)svg"},
      {"marker", R"svg(<path d="M1 1L5 5" stroke="black" marker-end="url(#marker)"/>)svg"},
      {"filter", R"svg(<rect width="4" height="4" filter="url(#filter)"/>)svg"},
      {"text", R"svg(<text x="25%" y="8" font-size="8">A</text>)svg"},
  };
  for (const auto& [label, content] : kCases) {
    std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
        DocumentOf64(kUsesInTwoSizes), SheetOfOneSymbol(content, "", kDefs));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    ExpectFrames(host->document, renderer, 3, InstancesInTwoSizes(content, kDefs),
                 "size-dependent-" + std::string(label));
  }
}

// Shapes can have no geometry attributes at all, in a file with or without other such shapes.
TEST(ExternalUseRetentionTest, SymbolWithShapesWithoutGeometryAttributes) {
  struct Case {
    std::string_view shape;  ///< Refers to a string literal.
    std::string_view other;  ///< Refers to a string literal. The same type, with attributes.
    bool keepsLayout;
  };
  constexpr Case kCases[] = {
      {"<rect/>", R"(<rect width="50%" height="2"/>)", true},
      {R"(<circle fill="red"/>)", R"(<circle r="50%"/>)", true},
      {"<ellipse/>", R"(<ellipse rx="50%" ry="2"/>)", true},
      {R"(<line stroke="black"/>)", R"(<line x2="50%" stroke="black"/>)", true},
      {R"(<rect style="width:5px;height:5px"/>)", R"(<rect width="50%" height="2"/>)", false},
  };
  for (const Case& testCase : kCases) {
    // The paths show that the rest of the symbol is drawn too.
    const std::string content =
        std::string(testCase.shape) + R"svg(<path d="M8 0H12V8H8Z"/><path d="M0 6H4V8H0Z"/>)svg";
    for (const bool withOther : {false, true}) {
      const std::string defs =
          withOther ? "<defs>" + std::string(testCase.other) + "</defs>" : std::string();
      SCOPED_TRACE(std::string(testCase.shape) + (withOther ? " with another" : ""));
      std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
          DocumentOf64(kUsesInTwoSizes), SheetOfOneSymbol(content, "", defs));
      ASSERT_THAT(host, testing::Optional(testing::_));
      Renderer renderer;
      if (testCase.keepsLayout) {
        ExpectSettledFrames(*host, renderer, 3, InstancesInTwoSizes(content), "bare-shape");
      } else {
        ExpectFrames(host->document, renderer, 3, InstancesInTwoSizes(content), "bare-shape");
      }
    }
  }
}

// Values that depend on the size can also come from the symbol itself or from the host, and other
// symbols of the file can be drawn in between.
TEST(ExternalUseRetentionTest, SymbolFollowsValuesFromAroundItsContent) {
  struct Case {
    std::string_view label;     ///< Refers to a string literal.
    std::string_view uses;      ///< Refers to a string literal.
    std::string_view symbols;   ///< Refers to a string literal.
    std::string_view expected;  ///< Refers to a string literal.
  };
  constexpr Case kCases[] = {
      {"position-of-the-symbol", kUsesInTwoSizes,
       R"svg(<symbol id="s" x="25%" y="12.5%"><rect width="4" height="8"/></symbol>)svg",
       R"svg(<rect x="16" y="8" width="4" height="8" fill="red"/>
         <rect x="32" y="8" width="4" height="8" fill="red"/>
         <rect x="48" y="8" width="4" height="8" fill="red"/>)svg"},
      {"stroke-width-of-the-symbol",
       R"svg(<use href="sprites.svg#s" width="16" height="16"/>
         <use href="sprites.svg#s" x="16" width="8" height="8"/>)svg",
       R"svg(<symbol id="s" stroke="blue" stroke-width="50%"><path d="M0 4H4"/></symbol>)svg",
       R"svg(<rect width="4" height="8" fill="blue"/>
         <rect x="16" y="2" width="4" height="4" fill="blue"/>)svg"},
      {"stroke-width-of-the-host",
       R"svg(<g stroke="blue" stroke-width="50%">
         <use href="sprites.svg#s" width="16" height="16"/>
         <use href="sprites.svg#s" x="16" width="8" height="8"/></g>)svg",
       R"svg(<symbol id="s"><path d="M0 4H4"/></symbol>)svg",
       R"svg(<rect width="4" height="8" fill="blue"/>
         <rect x="16" y="2" width="4" height="4" fill="blue"/>)svg"},
      {"two-symbols",
       R"svg(<use href="sprites.svg#s" width="16" height="16" fill="red"/>
         <use href="sprites.svg#t" x="16" width="8" height="8" fill="red"/>
         <use href="sprites.svg#s" x="32" width="8" height="8" fill="red"/>
         <use href="sprites.svg#t" x="48" width="16" height="16" fill="red"/>)svg",
       R"svg(<symbol id="s"><rect width="4" height="8"/></symbol>
         <symbol id="t"><rect width="50%" height="8"/></symbol>)svg",
       R"svg(<rect width="4" height="8" fill="red"/><rect x="16" width="4" height="8" fill="red"/>
         <rect x="32" width="4" height="8" fill="red"/>
         <rect x="48" width="8" height="8" fill="red"/>)svg"},
  };
  for (const Case& testCase : kCases) {
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(DocumentOf64(testCase.uses), DocumentOf64(testCase.symbols));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    ExpectFrames(host->document, renderer, 3, DocumentOf64(testCase.expected),
                 "around-the-content-" + std::string(testCase.label));
  }
}

// The content can start or stop to depend on the size between frames.
TEST(ExternalUseRetentionTest, SymbolFollowsEachSizeAfterItsContentChanges) {
  constexpr std::string_view kAbsolute = R"svg(<rect width="4" height="8"/>)svg";
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      DocumentOf64(kUsesInTwoSizes), SheetOfOneSymbol(kAbsolute, "", "<style></style>"));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectSettledFrames(*host, renderer, 3, InstancesInTwoSizes(kAbsolute), "absolute");

  SVGDocument sheet = SpriteSheetOf(*host);
  SVGElement rect = sheet.querySelector("rect").value();
  rect.setAttribute(xml::XMLQualifiedNameRef("width"), "50%");
  ExpectFrames(host->document, renderer, 3,
               InstancesInTwoSizes(R"svg(<rect width="50%" height="8"/>)svg"), "to-percentage");

  rect.setAttribute(xml::XMLQualifiedNameRef("width"), "4");
  ExpectSettledFrames(*host, renderer, 3, InstancesInTwoSizes(kAbsolute), "back-to-absolute");

  sheet.querySelector("style").value().cast<SVGStyleElement>().setContents("rect { width: 25% }");
  ExpectFrames(host->document, renderer, 3,
               InstancesInTwoSizes(R"svg(<rect width="25%" height="8"/>)svg"), "stylesheet");
}

// Another size costs at most one visit of each element of the symbol, not of the file.
TEST(ExternalUseRetentionTest, SizeCheckVisitsEachElementOfTheSymbolAtMostOnce) {
  struct Case {
    std::string_view label;  ///< Refers to a string literal.
    std::string_view first;  ///< Refers to a string literal.
    std::string_view last;   ///< Refers to a string literal.
    std::uint64_t visitsPerFrame;
    std::uint64_t rebuildsPerFrame;
  };
  constexpr std::string_view kAbsolute = R"svg(<rect width="4" height="8"/>)svg";
  constexpr std::string_view kPercentage = R"svg(<rect width="50%" height="8"/>)svg";
  constexpr int kShapes = 50;
  // The symbol and its shapes. One layout serves both sizes, so only the uses in the other size are
  // checked, two of four. Without that, each use finds the layout of the one before it.
  constexpr std::uint64_t kElements = kShapes + 1;
  constexpr Case kCases[] = {
      {"absolute", kAbsolute, kAbsolute, 2 * kElements, 0},
      // The check starts with the last element and stops at the first dependent one it finds.
      {"first-dependent", kPercentage, kAbsolute, 4 * kElements, 4},
      {"last-dependent", kAbsolute, kPercentage, 4 * 2, 4},
  };
  for (const Case& testCase : kCases) {
    std::string content(testCase.first);
    for (int i = 0; i < kShapes - 2; ++i) {
      content += kAbsolute;
    }
    content += testCase.last;
    // Other elements of the file are not visited.
    std::string others = "<defs>";
    for (int i = 0; i < kShapes; ++i) {
      others += kAbsolute;
    }
    others += "</defs>";
    std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
        DocumentOf64(kUsesInTwoSizes), SheetOfOneSymbol(content, "", others));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    renderer.draw(host->document);
    const auto counters = [&]() {
      return SpriteSheetOf(*host)
          .unsafeRegistry()
          .ctx()
          .get<components::RenderTreeState>()
          .counters;
    };
    for (int frame = 1; frame < 3; ++frame) {
      const auto before = counters();
      renderer.draw(host->document);
      const auto after = counters();
      EXPECT_THAT(after.sizeIndependenceVisits - before.sizeIndependenceVisits,
                  testing::Eq(testCase.visitsPerFrame))
          << testCase.label << " frame " << frame;
      EXPECT_THAT(after.fullRebuilds - before.fullRebuilds, testing::Eq(testCase.rebuildsPerFrame))
          << testCase.label << " frame " << frame;
    }
  }
}

// Titles and metadata draw nothing, so the check passes over what they hold.
TEST(ExternalUseRetentionTest, SizeCheckPassesOverTheContentOfDescriptions) {
  for (const int children : {1, 100}) {
    std::string content = "<title>";
    for (int i = 0; i < children; ++i) {
      content += "A long title <a>with elements</a> ";
    }
    content += "</title><metadata>";
    for (int i = 0; i < children; ++i) {
      content += R"svg(<rect width="50%" height="8"/>)svg";
    }
    content += R"svg(</metadata><rect width="4" height="8"/>)svg";
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(DocumentOf64(kUsesInTwoSizes), SheetOfOneSymbol(content));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    renderer.draw(host->document);
    const std::uint64_t before = SizeIndependenceVisits(*host);
    renderer.draw(host->document);
    // The symbol, title, metadata and rect, for the two uses in the other size.
    EXPECT_THAT(SizeIndependenceVisits(*host) - before, testing::Eq(2u * 4u))
        << children << " children";
  }
}

// A draw that keeps the layout can still rebuild the file, to find warnings that an earlier draw
// could not report. That does not lay out the symbol in another size, so a later change of its
// content has to.
TEST(ExternalUseRetentionTest, SymbolFollowsItsSizeAfterAWarningRebuiltTheFile) {
  struct Case {
    std::string_view label;      ///< Refers to a string literal.
    int size;                    ///< Width and height of the `<use>` when the content changes.
    std::string_view attribute;  ///< Refers to a string literal.
    std::string_view value;      ///< Refers to a string literal.
    std::string_view expected;   ///< Refers to a string literal.
  };
  constexpr Case kCases[] = {
      {"percentage", 8, "width", "50%", R"svg(<rect width="4" height="8" fill="red"/>)svg"},
      {"transform", 8, "transform", "scale(0.5)",
       R"svg(<rect x="2" y="2" width="3" height="4" fill="red"/>)svg"},
      {"percentage-in-first-size", 16, "width", "50%",
       R"svg(<rect width="8" height="8" fill="red"/>)svg"},
      {"transform-in-first-size", 16, "transform", "scale(0.5)",
       R"svg(<rect x="4" y="4" width="3" height="4" fill="red"/>)svg"},
  };
  for (const Case& testCase : kCases) {
    std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
        DocumentOf64(
            R"svg(<use id="u" href="sprites.svg#s" width="16" height="16" fill="red"/>)svg"),
        DocumentOf64(R"svg(<use href="#missing"/><symbol id="s">
            <rect width="8" height="8" transform-origin="50% 50%"/></symbol>)svg"));
    ASSERT_THAT(host, testing::Optional(testing::_));
    const auto resize = [&](int size) {
      SVGElement use = host->document.querySelector("#u").value();
      use.setAttribute(xml::XMLQualifiedNameRef("width"), std::to_string(size));
      use.setAttribute(xml::XMLQualifiedNameRef("height"), std::to_string(size));
    };
    Renderer renderer;
    renderer.draw(host->document);
    SVGElement rect = SpriteSheetOf(*host).querySelector("rect").value();
    rect.setAttribute(xml::XMLQualifiedNameRef("width"), "6");
    renderer.draw(host->document);

    resize(8);
    const std::uint64_t before = FullRebuilds(*host);
    ParseWarningSink warnings;
    renderer.draw(host->document, warnings);
    ASSERT_THAT(FullRebuilds(*host) - before, testing::Eq(1u)) << testCase.label;
    ExpectFrames(host->document, renderer, 2,
                 DocumentOf64(R"svg(<rect width="6" height="8" fill="red"/>)svg"),
                 "after-warning-" + std::string(testCase.label));

    resize(testCase.size);
    rect.setAttribute(xml::XMLQualifiedNameRef(testCase.attribute), testCase.value);
    ExpectFrames(host->document, renderer, 2, DocumentOf64(testCase.expected),
                 "changed-after-warning-" + std::string(testCase.label));
  }
}

// Files with animations are laid out again for each size. The files that a `<use>` references are
// static, so the authored values show at any time.
TEST(ExternalUseRetentionTest, SymbolInAFileWithAnimationIsLaidOutForEachSize) {
  constexpr std::string_view kStatic = R"svg(<rect width="4" height="8"/>)svg";
  const SymbolContent cases[] = {
      {"in-the-symbol", R"svg(<rect width="4" height="8">
          <animate attributeName="width" from="4" to="100%" dur="4s"/></rect>)svg"},
      {"elsewhere", kStatic},
  };
  for (const auto& [label, content] : cases) {
    const std::string_view defs = label == "elsewhere" ? R"svg(<rect width="4" height="8">
          <animate attributeName="width" from="4" to="100%" dur="4s"/></rect>)svg"
                                                       : "";
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(DocumentOf64(kUsesInTwoSizes), SheetOfOneSymbol(content, "", defs));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    renderer.draw(host->document);
    for (int second = 0; second < 4; ++second) {
      host->document.setTime(second);
      SpriteSheetOf(*host).setTime(second);
      const std::uint64_t before = FullRebuilds(*host);
      ExpectFrames(host->document, renderer, 1, InstancesInTwoSizes(kStatic),
                   "animation-" + std::string(label) + "-" + std::to_string(second));
      EXPECT_THAT(FullRebuilds(*host) - before, testing::Ge(4u)) << label << " at " << second;
    }
  }
}

// Symbols whose layout is not kept between frames are laid out again: more of them than the file
// retains, a symbol that holds a `<use>`, and one that is used in several sizes.
TEST(ExternalUseRetentionTest, SymbolsWithoutViewBoxDrawCorrectlyWhenLaidOutAgain) {
  struct Case {
    std::string label;
    std::string uses;
    std::string expected;
  };
  std::string symbols = R"svg(<defs><rect id="half" width="50%" height="100%"/></defs>
      <symbol id="nested"><use href="#half"/></symbol>
      <symbol id="absolute"><rect width="2" height="8"/></symbol>)svg";
  Case manySymbols{.label = "more-symbols-than-retained", .uses = "", .expected = ""};
  constexpr int kSymbols = 40;  // The file retains 32.
  for (int i = 0; i < kSymbols; ++i) {
    const std::string id = std::to_string(i);
    const int width = i % 2 == 0 ? 8 : 4;
    const std::string position = " x=\"" + std::to_string((i % 8) * 8) + "\" y=\"" +
                                 std::to_string((i / 8) * 8) + "\" height=\"8\" fill=\"red\"";
    symbols += "<symbol id=\"s" + id + "\"><rect width=\"50%\" height=\"100%\"/></symbol>";
    manySymbols.uses += "<use href=\"sprites.svg#s" + id + "\"" + position + " width=\"" +
                        std::to_string(width) + "\"/>";
    manySymbols.expected += "<rect" + position + " width=\"" + std::to_string(width / 2) + "\"/>";
  }
  const Case cases[] = {
      manySymbols,
      {"nested-use-among-symbols",
       R"svg(<use href="sprites.svg#s0" width="4" height="8" fill="red"/>
         <use href="sprites.svg#nested" x="8" width="8" height="8" fill="blue"/>
         <use href="sprites.svg#s1" x="16" width="8" height="8" fill="red"/>)svg",
       R"svg(<rect width="2" height="8" fill="red"/>
         <rect x="8" width="4" height="8" fill="blue"/>
         <rect x="16" width="4" height="8" fill="red"/>)svg"},
      {"alternating-sizes",
       R"svg(<use href="sprites.svg#s0" width="8" height="8" fill="red"/>
         <use href="sprites.svg#s0" x="8" width="4" height="8" fill="red"/>
         <use href="sprites.svg#s0" x="16" width="8" height="8" fill="red"/>
         <use href="sprites.svg#s1" x="24" width="8" height="8" fill="blue"/>
         <use href="sprites.svg#s0" x="32" width="4" height="8" fill="red"/>
         <use href="sprites.svg#absolute" x="40" width="8" height="8" fill="blue"/>
         <use href="sprites.svg#absolute" x="48" width="4" height="8" fill="blue"/>)svg",
       R"svg(<rect width="4" height="8" fill="red"/>
         <rect x="8" width="2" height="8" fill="red"/>
         <rect x="16" width="4" height="8" fill="red"/>
         <rect x="24" width="4" height="8" fill="blue"/>
         <rect x="32" width="2" height="8" fill="red"/>
         <rect x="40" width="2" height="8" fill="blue"/>
         <rect x="48" width="2" height="8" fill="blue"/>)svg"},
  };
  const auto document = [](const std::string& content) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg" + content +
           "</svg>";
  };
  for (const Case& testCase : cases) {
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(document(testCase.uses), document(symbols));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    ExpectFrames(host->document, renderer, 3, document(testCase.expected), testCase.label);
  }
}

// Percentages in a symbol without a `viewBox` refer to the size of its `<use>`. The file keeps the
// layout of each symbol between frames, up to the number of subtrees it retains.
TEST(ExternalUseRetentionTest, SymbolsWithoutViewBoxKeepTheirLayoutBetweenFrames) {
  constexpr int kSymbolsInFile = 40;
  std::string symbols;
  for (int i = 0; i < kSymbolsInFile; ++i) {
    symbols +=
        "<symbol id=\"s" + std::to_string(i) + "\"><rect width=\"50%\" height=\"100%\"/></symbol>";
  }
  const auto document = [](const std::string& content) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg" + content +
           "</svg>";
  };
  for (const int used : {2, 10, 32}) {
    // The uses have two sizes, and the first one changes its size after some frames.
    const auto render = [&](int firstWidth, bool expected) {
      std::string content;
      for (int i = 0; i < used; ++i) {
        const int width = i == 0 ? firstWidth : (i % 2 == 0 ? 8 : 4);
        const std::string position = " x=\"" + std::to_string((i % 8) * 8) + "\" y=\"" +
                                     std::to_string((i / 8) * 8) + "\" height=\"8\" fill=\"red\"";
        content += expected ? "<rect" + position + " width=\"" + std::to_string(width / 2) + "\"/>"
                            : "<use id=\"u" + std::to_string(i) + "\" href=\"sprites.svg#s" +
                                  std::to_string(i) + "\"" + position + " width=\"" +
                                  std::to_string(width) + "\"/>";
      }
      return document(content);
    };
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(render(8, /*expected=*/false), document(symbols));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    const std::string label = "settled-symbols-" + std::to_string(used);
    ExpectSettledFrames(*host, renderer, 3, render(8, /*expected=*/true), label);

    host->document.querySelector("#u0")->setAttribute(xml::XMLQualifiedNameRef("width"), "4");
    ExpectSettledFrames(*host, renderer, 3, render(4, /*expected=*/true), label + "-resized");

    // A new size of the file itself lays out all of it again.
    SpriteSheetOf(*host).svgElement().setAttribute(xml::XMLQualifiedNameRef("width"), "48");
    ExpectSettledFrames(*host, renderer, 3, render(4, /*expected=*/true), label + "-other-file");
  }
}

/// A change of the sprite sheet between two draws. All members refer to string literals.
struct SheetEdit {
  std::string_view label;
  std::string_view selector;
  std::string_view attribute;
  std::string_view before;            ///< Empty if the attribute is added.
  std::string_view after;             ///< Empty if the attribute is removed.
  std::string_view aspectRatio = "";  ///< `preserveAspectRatio` that is set too, if not empty.
};

/// When the sheet is edited, relative to the change of the size of the `<use>`.
enum class EditTime { WithResize, DrawnBeforeResize, AfterDrawnResize };

/// Returns a sheet whose element `#s`, of type \p element, holds content that depends on its size.
/// The attributes of \p edit have the values from before it, or from \p after it.
std::string SheetWithEdit(std::string_view element, const SheetEdit& edit, bool after) {
  const auto attributes = [&](std::string_view selector) {
    if (edit.selector != selector) {
      return std::string();
    }
    const std::string_view value = after ? edit.after : edit.before;
    std::string result;
    if (!value.empty()) {
      result += " " + std::string(edit.attribute) + "=\"" + std::string(value) + "\"";
    }
    if (after && !edit.aspectRatio.empty()) {
      result += " preserveAspectRatio=\"" + std::string(edit.aspectRatio) + "\"";
    }
    return result;
  };
  const std::string tag(element);
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" id=\"sheet\" height=\"64\"" +
         std::string(edit.selector == "#sheet" && edit.attribute == "width" ? ""
                                                                            : " width=\"64\"") +
         attributes("#sheet") + "><style>.blue { fill: blue }</style><g id=\"ancestor\"" +
         attributes("#ancestor") + "><" + tag + " id=\"s\"" + attributes("#s") +
         "><g id=\"group\"" + attributes("#group") + R"svg(><rect id="rect" height="4" y="1")svg" +
         (edit.attribute == "width" && edit.selector == "#rect" ? "" : R"( width="50%")") +
         attributes("#rect") + R"svg(/></g><circle cx="75%" cy="75%" r="1"/>
        <rect y="6" width="0.25rem" height="1"/>
        <svg x="50%" width="50%" height="50%"><rect width="50%" height="100%"/></svg></)svg" +
         tag + R"svg(></g><symbol id="other"><rect width="50%" height="50%"/></symbol></svg>)svg";
}

/// Returns a host that draws `#s` with \p size as its \p sizeAttribute, and `#other` too if
/// \p withOther is set.
std::string HostOfSheet(std::string_view sizeAttribute, int size, bool withOther) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <use id="u" href="sprites.svg#s" )svg" +
         std::string(sizeAttribute == "width" ? R"(height="8" )" : "") +
         std::string(sizeAttribute) + "=\"" + std::to_string(size) + "\"/>" +
         (withOther ? R"(<use href="sprites.svg#other" x="16" width="12" height="16"/>)" : "") +
         "</svg>";
}

/// Applies \p edit to \p sheet.
void ApplySheetEdit(SVGDocument sheet, const SheetEdit& edit) {
  // The query finds only descendants of the root.
  std::optional<SVGElement> element = edit.selector == "#sheet"
                                          ? std::optional<SVGElement>(sheet.svgElement())
                                          : sheet.querySelector(edit.selector);
  ASSERT_THAT(element, testing::Optional(testing::_)) << edit.label;
  if (edit.after.empty()) {
    element->removeAttribute(xml::XMLQualifiedNameRef(edit.attribute));
  } else {
    element->setAttribute(xml::XMLQualifiedNameRef(edit.attribute), edit.after);
  }
  if (!edit.aspectRatio.empty()) {
    element->setAttribute(xml::XMLQualifiedNameRef("preserveAspectRatio"), edit.aspectRatio);
  }
}

/// Draws \p size of `#s` from a new document, after \p edit, and expects it to show something.
RendererBitmap DrawNewSheet(std::string_view element, std::string_view sizeAttribute,
                            const SheetEdit& edit, int size, bool withOther) {
  std::optional<ExternalUseDocument> fresh = MakeExternalUseDocument(
      HostOfSheet(sizeAttribute, size, withOther), SheetWithEdit(element, edit, /*after=*/true));
  if (!fresh) {
    return {};
  }
  Renderer renderer;
  renderer.draw(fresh->document);
  RendererBitmap bitmap = renderer.takeSnapshot();
  EXPECT_TRUE(std::any_of(bitmap.pixels.begin(), bitmap.pixels.end(),
                          [](std::uint8_t value) { return value != 0; }))
      << edit.label << " draws nothing at " << size;
  return bitmap;
}

/// A size of a `<use>`, and what a new document with that size draws after an edit.
struct SheetPicture {
  int size;
  RendererBitmap bitmap;
};

/// Changes \p sizeAttribute of a `<use>` of an \p element from \p from to \p to and applies \p edit
/// at \p time, and expects the picture of a new document in the same state.
void ExpectEditedSheetMatchesNewDocument(std::string_view element, std::string_view sizeAttribute,
                                         const SheetEdit& edit, EditTime time,
                                         const SheetPicture& from, const SheetPicture& to,
                                         bool withOther) {
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(HostOfSheet(sizeAttribute, from.size, withOther),
                              SheetWithEdit(element, edit, /*after=*/false));
  ASSERT_THAT(host, testing::Optional(testing::_));
  const std::string label = "edited-" + std::string(element) + "-" + std::string(edit.label) +
                            "-time" + std::to_string(static_cast<int>(time)) + "-from-" +
                            std::to_string(from.size) + (withOther ? "-with-other" : "-alone");
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);

  if (time != EditTime::AfterDrawnResize) {
    ApplySheetEdit(SpriteSheetOf(*host), edit);
  }
  if (time == EditTime::DrawnBeforeResize) {
    renderer.draw(host->document);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), from.bitmap,
                                         label + "-before-resize",
                                         editor::tests::PixelmatchIdentityParams());
  }
  host->document.querySelector("#u")->setAttribute(xml::XMLQualifiedNameRef(sizeAttribute),
                                                   std::to_string(to.size));
  if (time == EditTime::AfterDrawnResize) {
    renderer.draw(host->document);
    ApplySheetEdit(SpriteSheetOf(*host), edit);
  }

  for (int frame = 0; frame < 2; ++frame) {
    renderer.draw(host->document);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), to.bitmap,
                                         label + "-" + std::to_string(frame),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// Runs \ref ExpectEditedSheetMatchesNewDocument for growing and shrinking uses at every time.
void ExpectEditsMatchNewDocuments(std::string_view element, std::string_view sizeAttribute,
                                  std::span<const SheetEdit> edits) {
  constexpr EditTime kTimes[] = {EditTime::WithResize, EditTime::DrawnBeforeResize,
                                 EditTime::AfterDrawnResize};
  for (const SheetEdit& edit : edits) {
    for (const bool withOther : {false, true}) {
      const auto draw = [&](int size) {
        return SheetPicture{size, DrawNewSheet(element, sizeAttribute, edit, size, withOther)};
      };
      const SheetPicture large = draw(16);
      const SheetPicture small = draw(8);
      for (const EditTime time : std::span(kTimes).first(withOther ? 1 : std::size(kTimes))) {
        ExpectEditedSheetMatchesNewDocument(element, sizeAttribute, edit, time, large, small,
                                            withOther);
        ExpectEditedSheetMatchesNewDocument(element, sizeAttribute, edit, time, small, large,
                                            withOther);
      }
    }
  }
}

// An external symbol follows the size of its `<use>` also when the sprite sheet is edited around
// the change of the size, on the symbol itself or on an element in it.
TEST(ExternalUseRetentionTest, EditedSymbolFollowsTheSizeOfItsUse) {
  constexpr SheetEdit kEdits[] = {
      {"fill", "#s", "fill", "", "blue"},
      {"class", "#s", "class", "", "blue"},
      {"style", "#s", "style", "", "fill: blue"},
      {"transform", "#s", "transform", "", "translate(0 2)"},
      {"overflow", "#s", "overflow", "", "visible"},
      {"aspect-ratio", "#s", "preserveAspectRatio", "", "none"},
      {"group-fill", "#group", "fill", "", "blue"},
      {"group-transform", "#group", "transform", "", "translate(1 2)"},
      {"child-class", "#rect", "class", "", "blue"},
      {"child-width", "#rect", "width", "50%", "25%"},
      {"child-transform", "#rect", "transform", "", "translate(1 2)"},
  };
  ExpectEditsMatchNewDocuments("symbol", "width", kEdits);
}

TEST(ExternalUseRetentionTest, SymbolFollowsAnEditOfItsViewBox) {
  constexpr SheetEdit kEdits[] = {
      {"view-box-added", "#s", "viewBox", "", "0 0 8 16"},
      {"view-box-removed", "#s", "viewBox", "0 0 8 16", ""},
      {"view-box-changed", "#s", "viewBox", "0 0 8 16", "0 0 4 8"},
      {"view-box-invalid", "#s", "viewBox", "", "0 0 8"},
      {"view-box-becomes-invalid", "#s", "viewBox", "0 0 8 16", "0 0 8"},
      {"view-box-added-with-aspect-ratio", "#s", "viewBox", "", "0 0 8 16", "none"},
      {"view-box-removed-with-aspect-ratio", "#s", "viewBox", "0 0 8 16", "", "none"},
      {"view-box-changed-with-aspect-ratio", "#s", "viewBox", "0 0 8 16", "0 0 4 8", "none"},
  };
  ExpectEditsMatchNewDocuments("symbol", "width", kEdits);
}

// A referenced `<svg>` also has a size of its own, for what the `<use>` does not set.
TEST(ExternalUseRetentionTest, EditedSvgFollowsItsSizeAndThatOfItsUse) {
  constexpr SheetEdit kEdits[] = {
      {"fill", "#s", "fill", "", "blue"},
      {"overflow", "#s", "overflow", "", "visible"},
      {"width-added", "#s", "width", "", "12"},
      {"width-changed", "#s", "width", "12", "6"},
      {"width-percentage", "#s", "width", "12", "25%"},
      {"width-style", "#s", "style", "width: 12px", "width: 6px"},
      {"view-box-added", "#s", "viewBox", "", "0 0 8 16"},
      {"view-box-changed-with-aspect-ratio", "#s", "viewBox", "0 0 8 16", "0 0 4 8", "none"},
  };
  ExpectEditsMatchNewDocuments("svg", "height", kEdits);
  constexpr SheetEdit kHeightEdits[] = {{"height-changed", "#s", "height", "12", "6"}};
  ExpectEditsMatchNewDocuments("svg", "width", kHeightEdits);
}

// Lengths can also refer to elements around the referenced one: `rem` to the font of the root, and
// percentages in a `<g>` to the size of the sheet.
TEST(ExternalUseRetentionTest, ReferencedElementFollowsEditsAroundIt) {
  constexpr SheetEdit kEdits[] = {
      {"ancestor-fill", "#ancestor", "fill", "", "blue"},
      {"ancestor-transform", "#ancestor", "transform", "", "translate(1 2)"},
      {"sheet-font-size", "#sheet", "font-size", "", "32px"},
      {"sheet-view-box", "#sheet", "viewBox", "", "0 0 16 16"},
  };
  ExpectEditsMatchNewDocuments("symbol", "width", kEdits);
  ExpectEditsMatchNewDocuments("svg", "height", kEdits);
  ExpectEditsMatchNewDocuments("g", "width", kEdits);
  constexpr SheetEdit kWidthEdits[] = {{"sheet-width", "#sheet", "width", "64", "16"}};
  ExpectEditsMatchNewDocuments("symbol", "width", kWidthEdits);
  ExpectEditsMatchNewDocuments("svg", "height", kWidthEdits);
}

// A `<use>` without a fragment draws the whole file in its own size, one of its root in the size of
// the `<use>`. Both show the same element.
TEST(ExternalUseRetentionTest, WholeFileAndItsRootEachFollowTheirOwnSize) {
  struct Case {
    std::string_view label;   ///< Refers to a string literal.
    std::vector<int> widths;  ///< Of a `<use>` of the root, or 0 for one of the whole file.
  };
  const Case kCases[] = {
      {"file-then-root", {0, 16}},
      {"root-then-file", {16, 0}},
      {"root-file-root", {16, 0, 8}},
  };
  const auto document = [](std::string_view attributes, const std::string& content) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"64\" height=\"64\"" +
           std::string(attributes) + ">" + content + "</svg>";
  };
  for (const Case& testCase : kCases) {
    std::string uses;
    std::string expected;
    for (std::size_t i = 0; i < testCase.widths.size(); ++i) {
      const int width = testCase.widths[i];
      const std::string y = std::to_string(i * 16);
      const std::string size = std::to_string(width);
      uses += width == 0 ? "<use href=\"sprites.svg\" y=\"" + y + "\"/>"
                         : "<use href=\"sprites.svg#sheet\" y=\"" + y + "\" width=\"" + size +
                               "\" height=\"" + size + "\"/>";
      expected += "<rect y=\"" + y + "\" width=\"" + std::to_string(width == 0 ? 32 : width / 2) +
                  "\" height=\"4\"/>";
    }
    std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
        document("", uses), document(R"( id="sheet")", R"(<rect width="50%" height="4"/>)"));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    ExpectFrames(host->document, renderer, 2, document("", expected), std::string(testCase.label));
  }
}

// The layout of a symbol does not depend on which one of the file is being drawn.
TEST(ExternalUseRetentionTest, PercentagesReferToTheViewBoxOfEachSymbol) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#a" width="8" height="8" fill="red"/>
        <use href="sprites.svg#b" x="8" width="8" height="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <symbol id="a" viewBox="0 0 4 4"><rect width="50%" height="100%"/></symbol>
        <symbol id="b" viewBox="0 0 4 4"><rect width="50%" height="100%"/></symbol>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="4" height="8" fill="red"/><rect x="8" width="4" height="8" fill="blue"/>
      </svg>)svg",
               "percentages-in-two-symbols");
}

// Without a `viewBox`, percentages in a symbol refer to the size of the instance, in every frame.
TEST(ExternalUseRetentionTest, PercentagesReferToTheInstanceInEveryFrame) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#a" width="8" height="8" fill="red"/>
        <use href="sprites.svg#b" x="8" width="8" height="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <symbol id="a"><rect width="50%" height="100%"/></symbol>
        <symbol id="b" viewBox="0 0 4 4"><rect width="4" height="4"/></symbol>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="4" height="8" fill="red"/><rect x="8" width="8" height="8" fill="blue"/>
      </svg>)svg",
               "percentages-of-the-instance");
}

TEST(ExternalUseRetentionTest, OverlappingSubtrees) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#p" fill="red"/>
        <use href="sprites.svg#c" x="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <g id="p"><rect id="c" width="8" height="8"/></g>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="red"/><rect x="8" width="8" height="8" fill="blue"/>
      </svg>)svg",
               "overlapping");
}

// A descendant's rem lengths resolve against the sheet root's own font size, the 12px initial
// value here, not one an earlier occurrence of the root inherited from its host.
TEST(ExternalUseRetentionTest, DescendantAfterRootOccurrenceResolvesRemAgainstSheetRoot) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="64">
        <use href="sprites.svg#sheet" font-size="8"/>
        <use href="sprites.svg#child" x="64"/>
      </svg>)svg",
      R"svg(<svg id="sheet" xmlns="http://www.w3.org/2000/svg" width="64" height="64">
        <rect id="child" width="64" height="64" fill="blue" clip-path="inset(1rem) fill-box"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="64">
        <rect width="64" height="64" fill="blue" clip-path="inset(8px) fill-box"/>
        <g transform="translate(64 0)">
          <rect width="64" height="64" fill="blue" clip-path="inset(12px) fill-box"/>
        </g>
      </svg>)svg",
               "descendant-after-root-rem");
}

TEST(ExternalUseRetentionTest, ImageInterleavedWithUse) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <use href="sprites.svg#a" fill="red"/>
        <image href="sprites.svg" x="8" width="8" height="8"/>
        <use href="sprites.svg#a" x="16" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="a" width="8" height="8" fill-opacity="0.5"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <rect width="8" height="8" fill="red" fill-opacity="0.5"/>
        <rect x="8" width="8" height="8" fill="black" fill-opacity="0.5"/>
        <rect x="16" width="8" height="8" fill="blue" fill-opacity="0.5"/>
      </svg>)svg",
               "image-interleaved");
}

TEST(ExternalUseRetentionTest, ContextFillFollowsHost) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use id="u" href="sprites.svg#a" fill="red"/>
        <use href="sprites.svg#a" x="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <g id="a"><rect width="8" height="8" fill="context-fill"/></g>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 2,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="red"/><rect x="8" width="8" height="8" fill="blue"/>
      </svg>)svg",
               "context-fill");
  host->document.querySelector("#u")->setStyle("fill: lime");
  ExpectFrames(host->document, renderer, 2,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="lime"/><rect x="8" width="8" height="8" fill="blue"/>
      </svg>)svg",
               "context-fill-changed");
}

TEST(ExternalUseRetentionTest, ReadsAfterHostDestructionSeeOnlyTheTargetDocument) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <linearGradient id="g"><stop stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient>
        <use href="sprites.svg#a" fill="url(#g)"/>
        <use href="sprites.svg#b" x="8" fill="url(#g)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="a" width="8" height="8"/>
        <rect id="b" width="8" height="8" fill="context-fill"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);

  SVGDocument resource = SVGDocument::CreateFromHandle(*host->resource);
  host->document = SVGDocument();

  for (const char* id : {"#a", "#b"}) {
    SCOPED_TRACE(id);
    const SVGElement element = *resource.querySelector(id);
    EXPECT_THAT(element.resolvedFillPaint(), testing::Eq(std::nullopt));
  }
  EXPECT_THAT(
      resource.querySelector("#a")->getComputedStyle().fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 0xFF))))));
  editor::tests::CompareBitmapToBitmap(
      [&] {
        Renderer standalone;
        standalone.draw(resource);
        return standalone.takeSnapshot();
      }(),
      RenderStandalone(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8"/>
      </svg>)svg"),
      "external-use-after-host-destruction", editor::tests::PixelmatchIdentityParams());
}

/// Sprite b: a gradient whose stops take the host color, and a rect painted with it.
constexpr std::string_view kGradB = R"svg(<g id="b">
  <linearGradient id="g"><stop offset="0" stop-color="currentColor"/><stop offset="1" stop-color="currentColor"/></linearGradient>
  <rect width="8" height="8" fill="url(#g)"/>
</g>)svg";

/// A sheet holding sprite b followed by \p rest.
std::string Sheet(std::string_view rest) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">)svg") +
         std::string(kGradB) + std::string(rest) + "</svg>";
}

constexpr std::string_view kCrossSubtreeHost =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
  <use href="sprites.svg#b" color="red"/>
  <use href="sprites.svg#a" x="8" color="blue"/>
</svg>)svg";

/// The expected host rendering: b in the host color, then \p aBody with \p defs in the sheet's
/// own style.
std::string Expected(std::string_view defs, std::string_view aBody) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
  <linearGradient id="r"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="red"/></linearGradient>
  <linearGradient id="g"><stop offset="0" stop-color="black"/><stop offset="1" stop-color="black"/></linearGradient>
  <rect width="8" height="8" fill="url(#r)"/>)svg") +
         std::string(defs) + "<g transform=\"translate(8 0)\">" + std::string(aBody) + "</g></svg>";
}

TEST(ExternalUseRetentionTest, PatternContentReadsGradientInOtherSubtree) {
  constexpr std::string_view kDefs =
      R"svg(<pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse"><rect width="8" height="8" fill="url(#g)"/></pattern>)svg";
  constexpr std::string_view kA = R"svg(<rect id="a" width="8" height="8" fill="url(#p)"/>)svg";
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kCrossSubtreeHost, Sheet(std::string(kDefs) + std::string(kA)));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               Expected(kDefs, R"svg(<rect width="8" height="8" fill="url(#p)"/>)svg"),
               "pattern-content");
}

TEST(ExternalUseRetentionTest, MarkerContentReadsGradientInOtherSubtree) {
  constexpr std::string_view kDefs =
      R"svg(<marker id="m" markerWidth="8" markerHeight="8" refX="0" refY="0" markerUnits="userSpaceOnUse" overflow="visible"><rect width="8" height="8" fill="url(#g)"/></marker>)svg";
  constexpr std::string_view kA =
      R"svg(<path id="a" d="M0,0 L1,0" stroke="none" marker-start="url(#m)"/>)svg";
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kCrossSubtreeHost, Sheet(std::string(kDefs) + std::string(kA)));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(
      host->document, renderer, 3,
      Expected(kDefs, R"svg(<path d="M0,0 L1,0" stroke="none" marker-start="url(#m)"/>)svg"),
      "marker-content");
}

TEST(ExternalUseRetentionTest, MaskContentReadsGradientInOtherSubtree) {
  constexpr std::string_view kDefs =
      R"svg(<mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="8" height="8"><rect width="8" height="8" fill="white"/><rect width="4" height="8" fill="url(#g)"/></mask>)svg";
  constexpr std::string_view kA =
      R"svg(<rect id="a" width="8" height="8" fill="green" mask="url(#k)"/>)svg";
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kCrossSubtreeHost, Sheet(std::string(kDefs) + std::string(kA)));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               Expected(kDefs, R"svg(<rect width="8" height="8" fill="green" mask="url(#k)"/>)svg"),
               "mask-content");
}

TEST(ExternalUseRetentionTest, TextMetricsAfterDrawUseDocumentStyle) {
  constexpr std::string_view kSheet =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="50">
    <g id="a"><text id="t" y="20">Hello world</text></g></svg>)svg";
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="50">
        <use href="sprites.svg#a" font-size="40"/></svg>)svg",
      std::string(kSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);
  SVGDocument resource = SVGDocument::CreateFromHandle(*host->resource);
  const double afterDraw =
      resource.querySelector("#t")->cast<SVGTextElement>().getComputedTextLength();

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto standalone = parser::SVGParser::ParseSVG(kSheet, warnings);
  ASSERT_FALSE(standalone.hasError());
  const double own =
      standalone.result().querySelector("#t")->cast<SVGTextElement>().getComputedTextLength();
  EXPECT_GT(own, 0.0);
  EXPECT_DOUBLE_EQ(afterDraw, own)
      << "text metrics on the target document reflect the host font-size";
}

TEST(ExternalUseRetentionTest, LayoutAndGeometryReadsAfterDrawUseDocumentStyle) {
  constexpr std::string_view kSheet =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="50">
    <g id="a"><rect id="r" style="width: 2em; height: 8px; transform: translateX(1em)"/></g></svg>)svg";
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="50">
        <use href="sprites.svg#a" font-size="40"/></svg>)svg",
      std::string(kSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);
  SVGDocument resource = SVGDocument::CreateFromHandle(*host->resource);
  const SVGRectElement afterDraw = resource.querySelector("#r")->cast<SVGRectElement>();

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto standalone = parser::SVGParser::ParseSVG(kSheet, warnings);
  ASSERT_FALSE(standalone.hasError());
  const SVGRectElement own = standalone.result().querySelector("#r")->cast<SVGRectElement>();

  EXPECT_THAT(afterDraw.elementFromWorld(), testing::Eq(own.elementFromWorld()));
  EXPECT_THAT(afterDraw.transform(), testing::Eq(own.transform()));
  EXPECT_THAT(afterDraw.worldBounds(), testing::Eq(own.worldBounds()));
  EXPECT_THAT(afterDraw.computedWidth(), testing::Eq(own.computedWidth()));
}

TEST(ExternalUseRetentionTest, StylesheetRuleReadsGradientInOtherSubtree) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#b" color="red"/>
        <use href="sprites.svg#a" x="8" color="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <style>#a { fill: url(#g) }</style>
        <g id="b">
          <linearGradient id="g"><stop offset="0" stop-color="currentColor"/><stop offset="1" stop-color="currentColor"/></linearGradient>
          <rect width="8" height="8" fill="url(#g)"/>
        </g>
        <rect id="a" width="8" height="8"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  const RendererBitmap want = RenderStandalone(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <linearGradient id="r"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="red"/></linearGradient>
        <linearGradient id="k"><stop offset="0" stop-color="black"/><stop offset="1" stop-color="black"/></linearGradient>
        <rect width="8" height="8" fill="url(#r)"/>
        <rect x="8" width="8" height="8" fill="url(#k)"/>
      </svg>)svg");
  for (int frame = 0; frame < 3; ++frame) {
    renderer.draw(host->document);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), want,
                                         "stylesheet-rule-" + std::to_string(frame),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(ExternalUseRetentionTest, StopColorAfterDrawUsesDocumentStyle) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="sprites.svg#a" color="red"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <g id="a">
          <linearGradient id="g"><stop id="s" offset="0" stop-color="currentColor"/><stop offset="1" stop-color="currentColor"/></linearGradient>
          <rect width="8" height="8" fill="url(#g)"/>
        </g>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);
  SVGDocument resource = SVGDocument::CreateFromHandle(*host->resource);
  const css::Color color = resource.querySelector("#s")->cast<SVGStopElement>().computedStopColor();
  EXPECT_THAT(color, testing::Eq(css::Color(css::RGBA(0, 0, 0, 0xFF))))
      << "stop color reflects the host color";
}

TEST(ExternalUseRetentionTest, SymbolAtTwoSizesWithOnePaintKeepsEachViewport) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#sym" width="8" height="8"/>
        <use href="sprites.svg#sym" x="8" width="4" height="4"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <symbol id="sym" viewBox="0 0 4 4"><rect width="4" height="4" fill="blue"/></symbol>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="blue"/><rect x="8" width="4" height="4" fill="blue"/>
      </svg>)svg",
               "symbol-two-sizes");
}

TEST(ExternalUseRetentionTest, RetainedTargetWithUseInsideDefsKeepsItsExpansion) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#t"/>
        <use href="sprites.svg#b" x="8"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><g id="t">
          <defs><rect id="r" width="8" height="8" fill="blue"/></defs><use href="#r"/>
        </g></defs>
        <rect id="b" width="8" height="8" fill="red"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="blue"/><rect x="8" width="8" height="8" fill="red"/>
      </svg>)svg",
               "use-inside-defs");
}

TEST(ExternalUseRetentionTest, UseTargetRootSurvivesInstanceOnlyRebuilds) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#t"/>
        <use href="sprites.svg#b" x="8"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><rect id="r" width="8" height="8" fill="blue"/></defs>
        <use id="t" href="#r"/>
        <rect id="b" width="8" height="8" fill="red"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ExpectFrames(host->document, renderer, 3,
               R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="blue"/><rect x="8" width="8" height="8" fill="red"/>
      </svg>)svg",
               "use-target-root");
}

/// Restyles of \p sheet over eight frames that only move one of two uses drawing different targets,
/// after two warm-up frames.
std::size_t CountRestylesWhileMovingOneOfTwoTargets(std::string sheet) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use id="u0" href="sprites.svg#s0" fill="red"/>
        <use href="sprites.svg#s1" x="8" fill="blue"/>
      </svg>)svg",
      std::move(sheet));
  if (!host) {
    return 0;
  }
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);
  RestyleCounter counter(SVGDocument::CreateFromHandle(*host->resource));
  SVGGraphicsElement use = host->document.querySelector("#u0")->cast<SVGGraphicsElement>();
  for (int frame = 1; frame <= 8; ++frame) {
    use.setTransform(Transform2d::Translate(Vector2d(frame * 1.0, 0)));
    renderer.draw(host->document);
  }
  return counter.restyles();
}

// A still scene that repeats one icon does not build its instances again, also when the uses are in
// two viewports, unless the transform of the icon refers to viewports of different sizes.
TEST(ExternalUseSpriteCorrectnessTest, StillIconsKeepTheirInstances) {
  /// All views refer to string literals.
  struct Case {
    std::string_view description;
    std::string_view uses;   ///< The `<use>` elements, and what is around them.
    std::size_t transforms;  ///< Absolute transforms computed in four frames.
    std::size_t instances;   ///< Instances built in four frames.
  };
  constexpr Case kCases[] = {
      {"one icon", R"svg(<use href="sprites.svg#s0"/><use href="sprites.svg#s0" x="8"/>)svg", 0, 0},
      {"two icons", R"svg(<use href="sprites.svg#s0"/><use href="sprites.svg#s1" x="8"/>)svg", 20,
       20},
      {"one icon without percentages in two viewports",
       R"svg(<use href="sprites.svg#s0"/>
         <svg x="8" width="8" height="4"><use href="sprites.svg#s0"/></svg>)svg",
       0, 0},
      {"one icon with percentages in two viewports of one size",
       R"svg(<svg width="8" height="8"><use href="sprites.svg#s1"/></svg>
         <svg x="8" width="8" height="8"><use href="sprites.svg#s1"/></svg>)svg",
       0, 0},
      {"one <svg> with a transform in two viewports of one size",
       R"svg(<svg width="8" height="8"><use href="sprites.svg#s2"/></svg>
         <svg x="8" width="8" height="8"><use href="sprites.svg#s2"/></svg>)svg",
       0, 0},
  };
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.description);
    std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">)svg" +
            std::string(testCase.uses) + "</svg>",
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
          <g id="s0" transform="translate(2 2)"><circle r="2"/><circle cx="2" r="1"/></g>
          <g id="s1" transform="scale(.5)" transform-origin="50% 50%"><circle r="2"/></g>
          <svg id="s2" width="8" height="8" transform="scale(.5)"><circle r="2"/></svg>
        </svg>)svg");
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    renderer.draw(host->document);
    renderer.draw(host->document);
    const ConstructionCounter<components::ComputedAbsoluteTransformComponent> transforms(
        SpriteSheetOf(*host));
    const InstanceBuildCounter instances(SpriteSheetOf(*host));
    for (int frame = 0; frame < 4; ++frame) {
      renderer.draw(host->document);
    }
    EXPECT_THAT(transforms.constructions(), testing::Eq(testCase.transforms));
    EXPECT_THAT(instances.constructions(), testing::Eq(testCase.instances));
  }
}

TEST(ExternalUseSpriteCorrectnessTest, AlternatingTargetsWithInnerUsesDoNotRestyle) {
  EXPECT_EQ(CountRestylesWhileMovingOneOfTwoTargets(
                R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <g id="s0"><defs><circle id="c0" r="2"/></defs><use href="#c0" x="2" y="2"/></g>
    <g id="s1"><defs><circle id="c1" r="2"/></defs><use href="#c1" x="4" y="4"/></g></svg>)svg"),
            0u);
}

TEST(ExternalUseSpriteCorrectnessTest, AlternatingTargetsWithDormantDefinitionUseDoNotRestyle) {
  EXPECT_EQ(CountRestylesWhileMovingOneOfTwoTargets(
                R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <g id="s0"><defs><circle id="c0" r="2"/><use id="d0" href="#c0"/></defs>
      <use href="#c0" x="2" y="2"/></g>
    <g id="s1"><defs><circle id="c1" r="2"/></defs><use href="#c1" x="4" y="4"/></g></svg>)svg"),
            0u);
}

TEST(ExternalUseSpriteCorrectnessTest, AlternatingTargetsWithCyclicUsesDoNotRestyle) {
  EXPECT_EQ(CountRestylesWhileMovingOneOfTwoTargets(
                R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <g id="s0"><use id="a0" href="#b0"/><use id="b0" href="#a0"/><circle r="2"/></g>
    <g id="s1"><defs><circle id="c1" r="2"/></defs><use href="#c1" x="4" y="4"/></g></svg>)svg"),
            0u);
}

// Pins the cost of drawing a sheet's root and one of its descendants on every frame. Each draw of
// the descendant restores the root, which is styled for its own occurrence, so the sheet's three
// elements restyle twice per frame: for the root's occurrence, and again when the descendant's
// draw restores the root. Eight moved frames measure 8 x (3 + 3) = 48 restyles. Keeping the root
// styled for its occurrence would cost 8 x (3 + 1) = 32, but the descendant would then resolve rem
// lengths against the root's occurrence font size.
TEST(ExternalUseSpriteCorrectnessTest, RootAndDescendantDrawnEveryFrameRestyleTheSheetTwice) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use id="root-use" href="sprites.svg#sheet" fill="red"/>
        <use href="sprites.svg#child" x="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg id="sheet" xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="child" width="8" height="8"/><rect id="other" width="4" height="4"/>
      </svg>)svg");
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);
  RestyleCounter counter(SVGDocument::CreateFromHandle(*host->resource));
  SVGGraphicsElement use = host->document.querySelector("#root-use")->cast<SVGGraphicsElement>();
  for (int frame = 1; frame <= 8; ++frame) {
    use.setTransform(Transform2d::Translate(Vector2d(frame * 1.0, 0)));
    renderer.draw(host->document);
  }
  EXPECT_EQ(counter.restyles(), 48u);
}

/// A sheet whose stylesheet gives an element of the target an invalid fill, which only computing
/// that element's style reports.
constexpr std::string_view kStyleWarningSheet =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <style>.bad { fill: nonsense(1) }</style>
        <g id="a"><rect class="bad" width="8" height="8"/><rect id="other" width="4" height="4"/></g>
      </svg>)svg";

constexpr std::string_view kStyleWarningHost =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use id="u" href="sprites.svg#a"/>
      </svg>)svg";

std::vector<std::string> WarningReasons(const ParseWarningSink& sink) {
  std::vector<std::string> reasons;
  for (const ParseDiagnostic& warning : sink.warnings()) {
    reasons.emplace_back(warning.reason.str());
  }
  return reasons;
}

/// Warnings the first draw of a freshly loaded \p hostSource reports to a collecting sink.
std::vector<std::string> FirstCollectingDrawWarnings(std::string_view hostSource,
                                                     std::string_view sheet) {
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(hostSource, std::string(sheet));
  if (!host) {
    return {};
  }
  Renderer renderer;
  ParseWarningSink warnings;
  renderer.draw(host->document, warnings);
  return WarningReasons(warnings);
}

/// How a draw that does not collect warnings is made.
enum class SinklessDraw {
  NoSink,        //!< `Renderer::draw` without a sink.
  DisabledSink,  //!< `Renderer::draw` with `ParseWarningSink::Disabled()`.
};

void DrawWithoutCollecting(Renderer& renderer, SVGDocument& document, SinklessDraw draw) {
  if (draw == SinklessDraw::NoSink) {
    renderer.draw(document);
  } else {
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    renderer.draw(document, disabled);
  }
}

/// Expects a draw that collects no warnings, then a collecting draw, to report what the first
/// collecting draw of a fresh document reports.
void ExpectLaterSinkReceivesFirstDrawWarnings(std::string_view hostSource, std::string_view sheet) {
  const std::vector<std::string> expected = FirstCollectingDrawWarnings(hostSource, sheet);
  ASSERT_THAT(expected, testing::Not(testing::IsEmpty()));
  for (const SinklessDraw draw : {SinklessDraw::NoSink, SinklessDraw::DisabledSink}) {
    SCOPED_TRACE(draw == SinklessDraw::NoSink ? "no sink" : "disabled sink");
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(hostSource, std::string(sheet));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    DrawWithoutCollecting(renderer, host->document, draw);
    ParseWarningSink later;
    renderer.draw(host->document, later);
    EXPECT_THAT(WarningReasons(later), testing::UnorderedElementsAreArray(expected));
  }
}

TEST(ExternalUseWarningReplayTest, StyleComputationWarningReachesALaterSink) {
  ExpectLaterSinkReceivesFirstDrawWarnings(kStyleWarningHost, kStyleWarningSheet);
}

/// A host whose `<use>` inherits a marker from the host document, which the sheet refuses.
constexpr std::string_view kMarkerHost =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs><marker id="m" markerUnits="userSpaceOnUse" markerWidth="6" markerHeight="6"
          refX="3" refY="3"><rect width="6" height="6" fill="blue"/></marker></defs>
        <use id="u" href="sprites.svg#path" fill="none" stroke="black" marker-start="url(#m)"/>
      </svg>)svg";
constexpr std::string_view kMarkerSheet =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <path id="path" d="M4,4 L12,4"/>
      </svg>)svg";
constexpr std::string_view kHostRefusal =
    "External-use inherited cross-document URL resource is unsupported";

TEST(ExternalUseWarningReplayTest, InheritedResourceRefusalReachesALaterSink) {
  EXPECT_THAT(
      FirstCollectingDrawWarnings(kMarkerHost, kMarkerSheet),
      testing::IsSupersetOf({std::string("External-use inherited URL resources are unsupported"),
                             std::string(kHostRefusal)}));
  ExpectLaterSinkReceivesFirstDrawWarnings(kMarkerHost, kMarkerSheet);
}

// The host reports the refusal once per collecting draw, as it does when every draw collects.
TEST(ExternalUseWarningReplayTest, HostRefusalReachesACollectingDrawOnce) {
  constexpr std::string_view kHost =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs><marker id="m" markerUnits="userSpaceOnUse" markerWidth="6" markerHeight="6"
          refX="3" refY="3"><rect width="6" height="6" fill="blue"/></marker></defs>
        <use href="sprites.svg#path" fill="none" stroke="black" marker-start="url(#m)"/>
        <use href="sprites.svg#path" fill="none" stroke="blue" marker-start="url(#m)"/>
      </svg>)svg";
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kHost, std::string(kMarkerSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  ParseWarningSink later;
  renderer.draw(host->document, later);
  EXPECT_THAT(WarningReasons(later), testing::Contains(std::string(kHostRefusal)).Times(1));
}

TEST(ExternalUseWarningReplayTest, HostMutationDropsTheHostRefusal) {
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kMarkerHost, std::string(kMarkerSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  host->document.querySelector("#u")->removeAttribute(xml::XMLQualifiedNameRef("marker-start"));
  ParseWarningSink later;
  renderer.draw(host->document, later);
  EXPECT_THAT(WarningReasons(later), testing::Not(testing::Contains(std::string(kHostRefusal))));
}

/// Restyles and rendering-instance builds of a sheet over a sequence of frames.
struct SheetCost {
  std::size_t restyles = 0;
  std::size_t instanceBuilds = 0;

  bool operator==(const SheetCost&) const = default;

  friend std::ostream& operator<<(std::ostream& os, const SheetCost& cost) {
    return os << "{restyles=" << cost.restyles << ", instanceBuilds=" << cost.instanceBuilds << "}";
  }
};

/// How a frame mutates the sheet of \ref kStyleWarningSheet before it is drawn.
enum class SheetMutation {
  OtherTransform,    //!< Moves the element without a warning.
  WarningTransform,  //!< Moves the element whose style warns.
  WarningStyle,      //!< Restyles the element whose style warns, which finds its warning again.
};

void MutateSheet(SVGDocument sheet, SheetMutation mutation, int frame) {
  const std::string_view selector = mutation == SheetMutation::OtherTransform ? "#other" : ".bad";
  SVGElement element = *sheet.querySelector(selector);
  if (mutation == SheetMutation::WarningStyle) {
    element.setAttribute(xml::XMLQualifiedNameRef("fill-opacity"), frame % 2 == 0 ? "0.5" : "0.6");
  } else {
    element.cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(frame + 1.0, 0)));
  }
}

/**
 * Cost of six frames that each mutate the sheet and then draw, after two warm-up draws.
 *
 * @param hostSource Host document drawing \ref kStyleWarningSheet.
 * @param firstDrawCollects Whether the first warm-up draw delivers the sheet's warning.
 * @param framesCollect Whether the warm-up draw after it and every measured frame collect.
 * @param mutation How each frame mutates the sheet.
 */
SheetCost MutatedFramesCost(std::string_view hostSource, bool firstDrawCollects, bool framesCollect,
                            SheetMutation mutation) {
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(hostSource, std::string(kStyleWarningSheet));
  if (!host) {
    ADD_FAILURE() << "host did not parse";
    return {};
  }
  Renderer renderer;
  const auto draw = [&](bool collect) {
    ParseWarningSink warnings = collect ? ParseWarningSink() : ParseWarningSink::Disabled();
    renderer.draw(host->document, warnings);
  };
  draw(firstDrawCollects);
  draw(framesCollect);
  RestyleCounter restyles(SpriteSheetOf(*host));
  InstanceBuildCounter instanceBuilds(SpriteSheetOf(*host));
  for (int frame = 0; frame < 6; ++frame) {
    MutateSheet(SpriteSheetOf(*host), mutation, frame);
    draw(framesCollect);
  }
  return {.restyles = restyles.restyles(), .instanceBuilds = instanceBuilds.constructions()};
}

// Mutating a sheet whose warning is held, or was delivered, costs a sinkless draw only what the
// mutation dirtied, the same as a collecting draw: dropping a held warning never restyles the
// sheet. Two uses of the target with different fills restyle it, and find its warning, on every
// draw.
TEST(ExternalUseWarningReplayTest, SinklessDrawsOfAMutatedSheetCostOnlyTheMutation) {
  constexpr std::string_view kRestyledEveryDraw =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="sprites.svg#a" fill="red"/><use href="sprites.svg#a" x="8" fill="blue"/>
      </svg>)svg";
  for (const std::string_view hostSource : {kStyleWarningHost, kRestyledEveryDraw}) {
    for (const SheetMutation mutation :
         {SheetMutation::OtherTransform, SheetMutation::WarningTransform,
          SheetMutation::WarningStyle}) {
      const SheetCost collecting = MutatedFramesCost(hostSource, true, true, mutation);
      for (const bool delivered : {false, true}) {
        SCOPED_TRACE(testing::Message()
                     << (hostSource == kStyleWarningHost ? "one use" : "two fills") << ", mutation "
                     << static_cast<int>(mutation)
                     << (delivered ? ", delivered" : ", never delivered"));
        EXPECT_EQ(MutatedFramesCost(hostSource, delivered, false, mutation), collecting);
      }
    }
  }
  EXPECT_EQ(
      MutatedFramesCost(kStyleWarningHost, true, true, SheetMutation::OtherTransform).restyles, 0u)
      << "a transform restyles nothing";
}

// The packaged fallback font warning is reported once per document, which its marker records.
// When a mutation drops held warnings, possibly that report among them, the marker is removed so
// the report is made again; a sheet whose held warnings were not dropped keeps it.
TEST(ExternalUseWarningReplayTest, DroppingHeldWarningsLetsTheFallbackFontReportRepeat) {
  for (const bool mutate : {false, true}) {
    SCOPED_TRACE(mutate ? "mutated" : "not mutated");
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(kStyleWarningHost, std::string(kStyleWarningSheet));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    renderer.draw(host->document);
    SVGDocument sheet = SpriteSheetOf(*host);
    sheet.registry().ctx().insert_or_assign(components::MissingFallbackFontReported{});
    if (mutate) {
      MutateSheet(sheet, SheetMutation::OtherTransform, 0);
    }
    renderer.draw(host->document);
    EXPECT_EQ(sheet.registry().ctx().contains<components::MissingFallbackFontReported>(), !mutate);
  }
}

// A draw that collects no warnings between collecting draws must not make the next collecting draw
// restyle or rebuild a retained sheet that nothing changed.
TEST(ExternalUseWarningReplayTest, TogglingTheSinkDoesNotRestyleOrRebuildTheSheet) {
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kStyleWarningHost, std::string(kStyleWarningSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ParseWarningSink first;
  renderer.draw(host->document, first);
  ASSERT_THAT(WarningReasons(first), testing::Not(testing::IsEmpty()));
  renderer.draw(host->document);

  RestyleCounter restyles(SpriteSheetOf(*host));
  InstanceBuildCounter instanceBuilds(SpriteSheetOf(*host));
  for (int frame = 0; frame < 8; ++frame) {
    if (frame % 2 == 0) {
      ParseWarningSink collecting;
      renderer.draw(host->document, collecting);
      EXPECT_THAT(WarningReasons(collecting), testing::IsEmpty()) << "frame " << frame;
    } else {
      DrawWithoutCollecting(renderer, host->document,
                            frame % 4 == 1 ? SinklessDraw::NoSink : SinklessDraw::DisabledSink);
    }
  }
  EXPECT_EQ(restyles.restyles(), 0u);
  EXPECT_EQ(instanceBuilds.constructions(), 0u);
}

TEST(ExternalUseWarningReplayTest, MutationDropsWarningsHeldFromBeforeIt) {
  for (const bool sinklessDrawAfterMutation : {false, true}) {
    SCOPED_TRACE(sinklessDrawAfterMutation ? "sinkless draw after the mutation"
                                           : "collecting draw right after the mutation");
    std::optional<ExternalUseDocument> host =
        MakeExternalUseDocument(kStyleWarningHost, std::string(kStyleWarningSheet));
    ASSERT_THAT(host, testing::Optional(testing::_));
    Renderer renderer;
    renderer.draw(host->document);
    SpriteSheetOf(*host).querySelector(".bad")->setAttribute(xml::XMLQualifiedNameRef("class"),
                                                             "good");
    if (sinklessDrawAfterMutation) {
      renderer.draw(host->document);
    }
    ParseWarningSink later;
    renderer.draw(host->document, later);
    EXPECT_THAT(WarningReasons(later), testing::IsEmpty());
  }
}

TEST(ExternalUseWarningReplayTest, UnrelatedMutationKeepsCurrentWarningsForALaterSink) {
  const std::vector<std::string> expected =
      FirstCollectingDrawWarnings(kStyleWarningHost, kStyleWarningSheet);
  ASSERT_THAT(expected, testing::Not(testing::IsEmpty()));
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kStyleWarningHost, std::string(kStyleWarningSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  // A transform change restyles nothing, so only a restyle the mutation forces finds the
  // stylesheet's warning again.
  SpriteSheetOf(*host).querySelector("#other")->cast<SVGGraphicsElement>().setTransform(
      Transform2d::Translate(Vector2d(1, 0)));
  ParseWarningSink later;
  renderer.draw(host->document, later);
  EXPECT_THAT(WarningReasons(later), testing::UnorderedElementsAreArray(expected));
}

// Two occurrences of one target with different fills restyle it for every draw, so each draw finds
// the same warnings again.
TEST(ExternalUseWarningReplayTest, CollectingSinkReceivesEachWarningOnce) {
  constexpr std::string_view kHost =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use id="u" href="sprites.svg#a" fill="red"/>
        <use href="sprites.svg#a" x="8" fill="blue"/>
      </svg>)svg";
  const std::vector<std::string> expected = FirstCollectingDrawWarnings(kHost, kStyleWarningSheet);
  ASSERT_THAT(expected, testing::Not(testing::IsEmpty()));
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kHost, std::string(kStyleWarningSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  SVGGraphicsElement use = host->document.querySelector("#u")->cast<SVGGraphicsElement>();
  std::vector<std::string> received;
  for (int frame = 0; frame < 4; ++frame) {
    use.setTransform(Transform2d::Translate(Vector2d(frame * 1.0, 0)));
    ParseWarningSink warnings;
    renderer.draw(host->document, warnings);
    const std::vector<std::string> reasons = WarningReasons(warnings);
    received.insert(received.end(), reasons.begin(), reasons.end());
  }
  EXPECT_THAT(received, testing::UnorderedElementsAreArray(expected));
}

TEST(ExternalUseWarningReplayTest, HeldWarningsKeepTheSinkLimit) {
  std::string sheet =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><g id="a">)svg";
  for (std::size_t i = 0; i <= ParseWarningSink::kMaximumWarnings; ++i) {
    sheet += "<use href=\"#missing" + std::to_string(i) + "\"/>";
  }
  sheet += "</g></svg>";
  std::optional<ExternalUseDocument> host = MakeExternalUseDocument(kStyleWarningHost, sheet);
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  ParseWarningSink later;
  renderer.draw(host->document, later);
  EXPECT_THAT(later.warnings(), testing::SizeIs(ParseWarningSink::kMaximumWarnings));
  EXPECT_TRUE(later.resourceLimitExceeded());
}

// A sheet whose warning is held keeps the retained update path while frames that collect nothing
// move one of its elements: dropping the held warning does not force a full rebuild.
TEST(ExternalUseWarningReplayTest, MovedSheetWithAHeldWarningKeepsRetainedUpdates) {
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kStyleWarningHost, std::string(kStyleWarningSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  renderer.draw(host->document);
  renderer.draw(host->document);
  SVGDocument sheet = SpriteSheetOf(*host);
  const auto counters = [&] {
    return sheet.registry().ctx().get<components::RenderTreeState>().counters;
  };
  const auto before = counters();
  constexpr int kFrames = 6;
  for (int frame = 0; frame < kFrames; ++frame) {
    MutateSheet(sheet, SheetMutation::OtherTransform, frame);
    renderer.draw(host->document);
  }
  using Counters = components::RenderTreeState::Counters;
  EXPECT_THAT(
      counters(),
      testing::AllOf(testing::Field("fullRebuilds", &Counters::fullRebuilds, before.fullRebuilds),
                     testing::Field("retainedUpdates", &Counters::retainedUpdates,
                                    before.retainedUpdates + kFrames)));
}

/// A sheet whose `#a` holds `#other` and one more unresolved use than a sink keeps warnings for.
std::string SheetPastTheSinkLimit() {
  std::string sheet = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">)svg"
                      R"svg(<g id="a"><rect id="other" width="4" height="4"/>)svg";
  for (std::size_t i = 0; i <= ParseWarningSink::kMaximumWarnings; ++i) {
    sheet += "<use href=\"#missing" + std::to_string(i) + "\"/>";
  }
  return sheet + "</g></svg>";
}

/// Insert an unresolved use the sheet's earlier warnings do not include as the first child of the
/// `#a` of \ref SheetPastTheSinkLimit.
void InsertNewUnresolvedUse(SVGDocument sprites) {
  SVGUseElement added = SVGUseElement::Create(sprites);
  added.setHref(RcString("#missing-new"));
  SVGElement group = *sprites.querySelector("#a");
  group.insertBefore(added, group.firstChild());
}

/// Insert an element without a warning into \p sprites and draw \p host without a sink, which
/// prepares the whole sheet and finds all its warnings again.
void FindWarningsAgainWithoutASink(Renderer& renderer, ExternalUseDocument& host) {
  SVGDocument sprites = SpriteSheetOf(host);
  sprites.querySelector("#a")->appendChild(SVGRectElement::Create(sprites));
  InstanceBuildCounter instanceBuilds(sprites);
  renderer.draw(host.document);
  EXPECT_THAT(instanceBuilds.constructions(), testing::Gt(0u)) << "The sheet was not prepared";
}

// Once a sheet over the sink limit has delivered its warnings and the truncation, finding them
// again holds nothing, so there are no held warnings for the next mutation to drop, which would
// restyle the sheet to find them once more.
TEST(ExternalUseWarningReplayTest, DeliveredTruncationIsNotHeldAgain) {
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kStyleWarningHost, SheetPastTheSinkLimit());
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ParseWarningSink first;
  renderer.draw(host->document, first);
  ASSERT_TRUE(first.resourceLimitExceeded());

  FindWarningsAgainWithoutASink(renderer, *host);
  RestyleCounter restyles(SpriteSheetOf(*host));
  MutateSheet(SpriteSheetOf(*host), SheetMutation::OtherTransform, 0);
  ParseWarningSink later;
  renderer.draw(host->document, later);
  EXPECT_EQ(restyles.restyles(), 0u);
  // Every warning a preparation can find again was already delivered.
  EXPECT_THAT(later.warnings(), testing::IsEmpty());
  // The moved sheet takes the retained update path, which prepares nothing, so the sink receives
  // no truncation either.
  EXPECT_FALSE(later.resourceLimitExceeded());
}

// A sheet that has delivered its warnings and the truncation, then finds a new warning without a
// sink, marks the next collecting sink truncated: that sink would drop the new warning, and must
// not look complete.
TEST(ExternalUseWarningReplayTest, NewWarningPastADeliveredTruncationMarksTheLaterSink) {
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kStyleWarningHost, SheetPastTheSinkLimit());
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ParseWarningSink first;
  renderer.draw(host->document, first);
  ASSERT_TRUE(first.resourceLimitExceeded());

  InsertNewUnresolvedUse(SpriteSheetOf(*host));
  renderer.draw(host->document);
  ParseWarningSink later;
  renderer.draw(host->document, later);
  EXPECT_TRUE(later.resourceLimitExceeded());
}

// A new warning that a delivered truncation dropped counts as delivered: a draw without a sink that
// finds it again does not hold it, so the next mutation has nothing to drop and does not restyle
// the sheet, and the next sink receives nothing.
TEST(ExternalUseWarningReplayTest, NewWarningDroppedByADeliveredTruncationIsNotHeldAgain) {
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(kStyleWarningHost, SheetPastTheSinkLimit());
  ASSERT_THAT(host, testing::Optional(testing::_));
  Renderer renderer;
  ParseWarningSink first;
  renderer.draw(host->document, first);
  ASSERT_TRUE(first.resourceLimitExceeded());

  // The draw with a sink finds the new warning itself, which records it as dropped. One found
  // before by a draw without a sink would be delivered as the truncation alone.
  SVGDocument sprites = SpriteSheetOf(*host);
  InsertNewUnresolvedUse(sprites);
  ParseWarningSink delivered;
  renderer.draw(host->document, delivered);
  ASSERT_TRUE(delivered.resourceLimitExceeded());

  FindWarningsAgainWithoutASink(renderer, *host);
  RestyleCounter restyles(sprites);
  MutateSheet(sprites, SheetMutation::OtherTransform, 0);
  ParseWarningSink later;
  renderer.draw(host->document, later);
  EXPECT_THAT(later.warnings(), testing::IsEmpty());
  EXPECT_FALSE(later.resourceLimitExceeded());
  EXPECT_EQ(restyles.restyles(), 0u);
}

// A still scene that draws an externally referenced <g> in viewports of the same size must not
// restyle or rebuild the external file on subsequent frames.
TEST(ExternalUseSpriteCorrectnessTest, ExternalUseGroupStillSceneDoesNotRePrepare) {
  constexpr std::string_view kSheet = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <g id="a"><rect width="50%" height="25%" fill="blue"/></g>
    </svg>
  )svg";
  constexpr std::string_view kHost = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <use href="sprites.svg#a"/>
      <svg y="32" width="64" height="64"><use href="sprites.svg#a"/></svg>
    </svg>
  )svg";
  std::optional<ExternalUseDocument> host =
      MakeExternalUseDocument(std::string(kHost), std::string(kSheet));
  ASSERT_THAT(host, testing::Optional(testing::_));

  Renderer renderer;
  renderer.draw(host->document);
  const RendererBitmap firstFrame = renderer.takeSnapshot();
  ASSERT_THAT(*host->resource, testing::NotNull());

  RestyleCounter restyles(SpriteSheetOf(*host));
  InstanceBuildCounter instanceBuilds(SpriteSheetOf(*host));
  renderer.draw(host->document);
  EXPECT_EQ(restyles.restyles(), 0u);
  EXPECT_EQ(instanceBuilds.constructions(), 0u);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), firstFrame,
                                       "ext_use_group_still_scene",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Expects the external document of \p host to have an element `#present` and none `#missing`.
void ExpectPresentAndMissingIds(const ExternalUseDocument& host) {
  ASSERT_THAT(*host.resource, testing::NotNull());
  Registry& registry = SpriteSheetOf(host).registry();
  EXPECT_THAT(components::FindAttachedEntityById(registry, "present"),
              testing::Ne(Entity(entt::null)));
  EXPECT_THAT(components::FindAttachedEntityById(registry, "missing"),
              testing::Eq(Entity(entt::null)));
}

// The ids of an external document are those of the loaded file, while its host stops and starts
// referring to it, and when it is loaded again for a new host.
TEST(ExternalDocumentIdLookupTest, IdsAreKnownWheneverTheDocumentIsLoaded) {
  constexpr std::string_view kSheet = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16"
      height="16"><rect id="present" width="8" height="8" fill="lime"/></svg>)svg";
  const RendererBitmap expected =
      RenderStandalone(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">)svg"
                       R"svg(<rect width="8" height="8" fill="lime"/></svg>)svg");
  for (const std::string_view reference : {"<use id=\"r\"", "<image id=\"r\""}) {
    const std::string host = R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">)" +
                             std::string(reference) +
                             R"( width="16" height="16" href="sprites.svg#present"/></svg>)";
    for (int load = 0; load < 2; ++load) {
      SCOPED_TRACE(testing::Message() << reference << " load " << load);
      std::optional<ExternalUseDocument> loaded =
          MakeExternalUseDocument(host, std::string(kSheet));
      ASSERT_THAT(loaded, testing::Optional(testing::_));
      SVGElement element = loaded->document.querySelector("#r").value();
      Renderer renderer;
      for (const std::string_view href : {"sprites.svg#present", "", "sprites.svg#present"}) {
        element.setAttribute("href", href);
        renderer.draw(loaded->document);
        ExpectPresentAndMissingIds(*loaded);
      }
      editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                           "external-document-loaded-again",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

}  // namespace
}  // namespace donner::svg::tests
