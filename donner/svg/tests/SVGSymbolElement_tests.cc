#include "donner/svg/SVGSymbolElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::Eq;
using testing::Ne;

namespace donner::svg {

/**
 * @test that a `<symbol>` element can be created and safely cast to its base type.
 */
TEST(SVGSymbolElementTests, CreateAndCast) {
  auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>("<symbol />");

  // Verify that the symbol element can be cast to SVGGraphicsElement (its base class)
  EXPECT_THAT(symbol->tryCast<SVGGraphicsElement>(), Ne(std::nullopt));
  // And that casting to itself works.
  EXPECT_THAT(symbol->tryCast<SVGSymbolElement>(), Ne(std::nullopt));
}

TEST(SVGSymbolElementTests, Defaults) {
  auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>("<symbol />");

  EXPECT_THAT(symbol->viewBox(), testing::Eq(std::nullopt));
  EXPECT_THAT(symbol->preserveAspectRatio(),
              testing::Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMidYMid,
                                              PreserveAspectRatio::MeetOrSlice::Meet}));

  EXPECT_THAT(symbol->x(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol->y(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol->width(), testing::Eq(std::nullopt));
  EXPECT_THAT(symbol->height(), testing::Eq(std::nullopt));

  EXPECT_THAT(symbol->refX(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol->refY(), LengthIs(0.0, Lengthd::Unit::None));
}

TEST(SVGSymbolElementTests, ViewBoxAndPreserveAspectRatio) {
  auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(
      R"(<symbol viewBox="0 0 100 50" preserveAspectRatio="xMinYMin slice" />)");

  ASSERT_TRUE(symbol->viewBox());
  const auto box = *symbol->viewBox();
  EXPECT_DOUBLE_EQ(box.topLeft.x, 0.0);
  EXPECT_DOUBLE_EQ(box.topLeft.y, 0.0);
  EXPECT_DOUBLE_EQ(box.width(), 100.0);
  EXPECT_DOUBLE_EQ(box.height(), 50.0);

  EXPECT_THAT(symbol->preserveAspectRatio(),
              testing::Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMin,
                                              PreserveAspectRatio::MeetOrSlice::Slice}));
}

TEST(SVGSymbolElementTests, PositionAttributes) {
  auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol x="5" y="10" />)");

  EXPECT_THAT(symbol->x(), LengthIs(5.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol->y(), LengthIs(10.0, Lengthd::Unit::None));

  symbol->setX(Lengthd(3.0, Lengthd::Unit::None));
  symbol->setY(Lengthd(4.0, Lengthd::Unit::None));

  EXPECT_THAT(symbol->x(), LengthIs(3.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol->y(), LengthIs(4.0, Lengthd::Unit::None));
}

TEST(SVGSymbolElementTests, SizeAttributes) {
  auto symbol =
      instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol width="100" height="50" />)");

  ASSERT_TRUE(symbol->width());
  ASSERT_TRUE(symbol->height());
  EXPECT_THAT(*symbol->width(), LengthIs(100.0, Lengthd::Unit::None));
  EXPECT_THAT(*symbol->height(), LengthIs(50.0, Lengthd::Unit::None));

  symbol->setWidth(Lengthd(120.0, Lengthd::Unit::None));
  symbol->setHeight(Lengthd(60.0, Lengthd::Unit::None));

  ASSERT_TRUE(symbol->width());
  ASSERT_TRUE(symbol->height());
  EXPECT_THAT(*symbol->width(), LengthIs(120.0, Lengthd::Unit::None));
  EXPECT_THAT(*symbol->height(), LengthIs(60.0, Lengthd::Unit::None));
}

TEST(SVGSymbolElementTests, ReferencePointAttributes) {
  auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol refX="25" refY="30" />)");

  EXPECT_THAT(symbol->refX(), LengthIs(25.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol->refY(), LengthIs(30.0, Lengthd::Unit::None));

  symbol->setRefX(Lengthd(5.0, Lengthd::Unit::None));
  symbol->setRefY(Lengthd(6.0, Lengthd::Unit::None));

  EXPECT_THAT(symbol->refX(), LengthIs(5.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol->refY(), LengthIs(6.0, Lengthd::Unit::None));
}

TEST(SVGSymbolElementTests, ReferencePointLengthUnits) {
  // refX/refY accept length units, including percentages (which resolve against the symbol's
  // viewBox at layout time).
  auto symbol =
      instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol refX="5%" refY="10px" />)");

  EXPECT_THAT(symbol->refX(), LengthIs(5.0, Lengthd::Unit::Percent));
  EXPECT_THAT(symbol->refY(), LengthIs(10.0, Lengthd::Unit::Px));
}

TEST(SVGSymbolElementTests, ReferencePointKeywords) {
  // Per SVG2, refX accepts left/center/right and refY accepts top/center/bottom, each mapping to a
  // percentage Lengthd: left/top → 0%, center → 50%, right/bottom → 100%.
  {
    auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol refX="left" />)");
    EXPECT_THAT(symbol->refX(), LengthIs(0.0, Lengthd::Unit::Percent));
  }
  {
    auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol refX="center" />)");
    EXPECT_THAT(symbol->refX(), LengthIs(50.0, Lengthd::Unit::Percent));
  }
  {
    auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol refX="right" />)");
    EXPECT_THAT(symbol->refX(), LengthIs(100.0, Lengthd::Unit::Percent));
  }
  {
    auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol refY="top" />)");
    EXPECT_THAT(symbol->refY(), LengthIs(0.0, Lengthd::Unit::Percent));
  }
  {
    auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol refY="center" />)");
    EXPECT_THAT(symbol->refY(), LengthIs(50.0, Lengthd::Unit::Percent));
  }
  {
    auto symbol = instantiateSubtreeElementAs<SVGSymbolElement>(R"(<symbol refY="bottom" />)");
    EXPECT_THAT(symbol->refY(), LengthIs(100.0, Lengthd::Unit::Percent));
  }
}

/**
 * @test A simple case, with _no attributes at all_.
 *
 * - \ref xml_symbol has no viewBox, no size -> auto (100 %)
 * - \ref xml_use has no x/y/size
 * - 4x4 rect draws 1:1 in the root coordinate space
 */
TEST(SVGSymbolElementViewportTests, Simple) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <symbol id="sq">
          <rect width="4" height="4" fill="black"/>
        </symbol>
      </defs>
      <use href="#sq"/>
    </svg>
  )-");

  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(doc).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ................
  )"));
}

/**
 * @test No viewBox -> **use-size only clips** (no scaling)
 *
 * - \ref xml_symbol width=4, height=4         (viewport 4×4)
 * - \ref xml_use width=8, height=8, x=4, y=4  (bigger clip)
 * - \ref xml_rect remains 4×4, appears at (4,4)
 */
TEST(SVGSymbolElementViewportTests, NoViewBox_UseExpandsViewport_NoScaling) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <symbol id="sq" width="4" height="4">
          <rect width="4" height="4" fill="black"/>
        </symbol>
      </defs>
      <use href="#sq" x="4" y="4" width="8" height="8"/>
    </svg>
  )-");

  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(doc).matches(R"(
    ................
    ................
    ................
    ................
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ................
  )"));
}

/**
 * @test width/height inherited from \ref xml_use (symbol = auto).
 * Symbol has a viewBox so content scales to fit 8×8.
 */
TEST(SVGSymbolElementViewportTests, UseProvidesSize_AutoSymbolSize) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <!-- 4×4 viewBox, but no explicit width/height on the symbol -->
        <symbol id="sq" viewBox="0 0 4 4">
          <rect width="4" height="4" fill="black"/>
        </symbol>
      </defs>
      <!-- <use> dictates an 8×8 viewport -->
      <use href="#sq" x="4" y="4" width="8" height="8"/>
    </svg>
  )-");

  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(doc).matches(R"(
    ................
    ................
    ................
    ................
    ....@@@@@@@@....
    ....@@@@@@@@....
    ....@@@@@@@@....
    ....@@@@@@@@....
    ....@@@@@@@@....
    ....@@@@@@@@....
    ....@@@@@@@@....
    ....@@@@@@@@....
    ................
    ................
    ................
    ................
  )"));
}

/**
 * @test width/height **on the symbol** (6×6) - \ref xml_use omits size so the instance keeps the
 * symbol's own viewport.
 */
TEST(SVGSymbolElementViewportTests, SymbolSizeNoUseSize) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <symbol id="sq" viewBox="0 0 6 6"
                width="6" height="6">
          <rect width="6" height="6" fill="black"/>
        </symbol>
      </defs>
      <!-- No width/height on <use>; the 6×6 viewport from
           the symbol is used as-is and placed at (5,5). -->
      <use href="#sq" x="5" y="5"/>
    </svg>
  )-");

  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(doc).matches(R"(
    ................
    ................
    ................
    ................
    ................
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    ................
    ................
    ................
    ................
    ................
  )"));
}

/**
 * @test \ref xml_use **overrides** the symbol's explicit viewport: symbol is 4×4, but use requests
 * 8×8 → content scales 2×
 */
TEST(SVGSymbolElementViewportTests, UseOverridesSymbolSize) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <symbol id="sq" viewBox="0 0 4 4"
                width="4" height="4">
          <rect width="4" height="4" fill="black"/>
        </symbol>
      </defs>
      <!-- Override to 8×8, placed at (2,2) -->
      <use href="#sq" x="2" y="2" width="8" height="8"/>
    </svg>
  )-");

  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(doc).matches(R"(
    ................
    ................
    ..@@@@@@@@......
    ..@@@@@@@@......
    ..@@@@@@@@......
    ..@@@@@@@@......
    ..@@@@@@@@......
    ..@@@@@@@@......
    ..@@@@@@@@......
    ..@@@@@@@@......
    ................
    ................
    ................
    ................
    ................
    ................
  )"));
}

/**
 * @test Adding x/y to the symbol and use elements should be additive.
 *
 * symbol (x=1,y=1) + use (x=5,y=6) final top-left = (6,7)
 */
TEST(SVGSymbolElementViewportTests, AdditiveXY) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <!-- 4×4 square anchored at (1,1) in the symbol itself -->
        <symbol id="sq" viewBox="0 0 4 4" x="1" y="1"
                width="4" height="4">
          <rect width="4" height="4" fill="black"/>
        </symbol>
      </defs>
      <!-- Additional offset (5,6) -->
      <use href="#sq" x="5" y="6"/>
    </svg>
  )-");

  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(doc).matches(R"(
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ......@@@@......
    ......@@@@......
    ......@@@@......
    ......@@@@......
    ................
    ................
    ................
    ................
    ................
  )"));
}

/// `auto` on a `use` keeps the size of the symbol, and `auto` on a symbol is 100% of the viewport.
TEST(SVGSymbolElementViewportTests, AutoSizeAttributes) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
      <symbol id="sized" width="8" height="6"><rect width="100%" height="100%"/></symbol>
      <symbol id="full" width="auto" height=" AUTO "><rect width="100%" height="100%"/></symbol>
      <use id="target" href="#sized" width="auto" height="auto"/>
    </svg>)svg",
                                            warnings);
  ASSERT_THAT(parsed, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  SVGDocument document = std::move(parsed).result();
  const SVGElement target = *document.querySelector("#target");
  const auto drawnBox = [&] {
    return document.querySelector("#target")->cast<SVGGraphicsElement>().getBBox();
  };
  EXPECT_THAT(drawnBox(), BoxEq(Vector2d(0, 0), Vector2d(8, 6)));

  EXPECT_THAT(document.setElementAttribute(target, "width", "4").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(drawnBox(), BoxEq(Vector2d(0, 0), Vector2d(4, 6)));
  EXPECT_THAT(document.setElementAttribute(target, "width", "auto").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(drawnBox(), BoxEq(Vector2d(0, 0), Vector2d(8, 6)));
  document.querySelector("#target")->removeAttribute("width");
  EXPECT_THAT(drawnBox(), BoxEq(Vector2d(0, 0), Vector2d(8, 6)));

  EXPECT_THAT(document.setElementAttribute(target, "href", "#full").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(drawnBox(), BoxEq(Vector2d(0, 0), Vector2d(16, 16)));
}

/**
 * @test when refX/refY are at their defaults (0,0), the symbol's origin should align exactly with
 * the &lt;use&gt; position (8,8); the square therefore spans x,y in [8,11].
 */
TEST(SVGSymbolElementRenderingTests, DefaultReferencePoint) {
  // clang-format off
  SVGDocument document = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <symbol id="square" viewBox="0 0 4 4"
                width="4" height="4"
                refX="0" refY="0">
          <rect width="4" height="4" fill="black"/>
        </symbol>
      </defs>
      <use href="#square" x="8" y="8" width="4" height="4"/>
    </svg>
  )-");
  // clang-format on

  const AsciiImage ascii = RendererTestUtils::renderToAsciiImage(document);
  EXPECT_TRUE(ascii.matches(R"(
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ................
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ................
    ................
    ................
    ................
  )"));
}

/**
 * @test With refX/refY = (2,2) the symbol's internal point (2,2) is aligned with (8,8); the square
 * therefore starts two units up/left, spanning [6,9].
 */
TEST(SVGSymbolElementRenderingTests, CustomReferencePoint) {
  SVGDocument document = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <symbol id="square" viewBox="0 0 6 6"
                width="6" height="6"
                refX="3" refY="3" style="overflow: visible">
          <rect width="6" height="6" fill="black"/>
        </symbol>
      </defs>
      <use href="#square" x="8" y="8" width="6" height="6"/>
    </svg>
  )-");

  const AsciiImage ascii = RendererTestUtils::renderToAsciiImage(document);
  EXPECT_TRUE(ascii.matches(R"(
    ................
    ................
    ................
    ................
    ................
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    ................
    ................
    ................
    ................
    ................
  )"));
}

/**
 * @test `refX="center" refY="center"` must resolve to 50% of the symbol's viewBox. With a
 * `0 0 6 6` viewBox that is (3,3), so this renders identically to the `refX="3" refY="3"` case in
 * CustomReferencePoint above: the 6x6 square is centered on the &lt;use&gt; position (8,8),
 * spanning [5,11]. This validates the percentage basis (keyword → viewBox extent), not just the
 * parse.
 */
TEST(SVGSymbolElementRenderingTests, KeywordCenterReferencePoint) {
  SVGDocument document = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <defs>
        <symbol id="square" viewBox="0 0 6 6"
                width="6" height="6"
                refX="center" refY="center" style="overflow: visible">
          <rect width="6" height="6" fill="black"/>
        </symbol>
      </defs>
      <use href="#square" x="8" y="8" width="6" height="6"/>
    </svg>
  )-");

  const AsciiImage ascii = RendererTestUtils::renderToAsciiImage(document);
  EXPECT_TRUE(ascii.matches(R"(
    ................
    ................
    ................
    ................
    ................
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    .....@@@@@@.....
    ................
    ................
    ................
    ................
    ................
  )"));
}

}  // namespace donner::svg
