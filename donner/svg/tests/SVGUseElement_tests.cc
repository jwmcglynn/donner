#include "donner/svg/SVGUseElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::AllOf;
using testing::Eq;
using testing::Ne;
using testing::Optional;

namespace donner::svg {
namespace {

auto XEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("x", &SVGUseElement::x, LengthIs(valueMatcher, unitMatcher));
}

auto YEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("y", &SVGUseElement::y, LengthIs(valueMatcher, unitMatcher));
}

auto WidthEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("width", &SVGUseElement::width,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

auto HeightEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("height", &SVGUseElement::height,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

auto WidthIsAuto() {
  return testing::Property("width", &SVGUseElement::width, Eq(std::nullopt));
}

auto HeightIsAuto() {
  return testing::Property("height", &SVGUseElement::height, Eq(std::nullopt));
}

auto HrefEq(auto matcher) {
  return testing::Property("href", &SVGUseElement::href, matcher);
}

MATCHER_P(UseHas, matchers, "") {
  return testing::ExplainMatchResult(matchers, arg.element, result_listener);
}

/// Test that a <use> element has the expected default values.
TEST(SVGUseElementTests, Defaults) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGUseElement>(  //
                  "<use />"),
              UseHas(AllOf(XEq(0.0, Lengthd::Unit::None),  //
                           YEq(0.0, Lengthd::Unit::None),  //
                           WidthIsAuto(),                  //
                           HeightIsAuto(),                 //
                           HrefEq(RcString()))));
}

/// Test parsing a <use> element with href and position attributes.
TEST(SVGUseElementTests, ParseWithHref) {
  auto doc = instantiateSubtree(R"(
    <svg>
      <defs>
        <circle id="myCircle" cx="10" cy="10" r="5" />
      </defs>
      <use href="#myCircle" x="20" y="30" />
    </svg>
  )");

  auto maybeUse = doc.querySelector("use");
  ASSERT_THAT(maybeUse, Ne(std::nullopt));
  auto use = maybeUse->cast<SVGUseElement>();

  EXPECT_THAT(use.href(), Eq(RcString("#myCircle")));
  EXPECT_THAT(use.x(), LengthIs(20.0, Lengthd::Unit::None));
  EXPECT_THAT(use.y(), LengthIs(30.0, Lengthd::Unit::None));
  EXPECT_THAT(use.width(), Eq(std::nullopt));
  EXPECT_THAT(use.height(), Eq(std::nullopt));
}

/// Test parsing a <use> element that references a <rect>.
TEST(SVGUseElementTests, HrefToRect) {
  auto doc = instantiateSubtree(R"(
    <svg>
      <defs>
        <rect id="myRect" x="0" y="0" width="50" height="30" />
      </defs>
      <use href="#myRect" x="10" y="15" />
    </svg>
  )");

  auto use = doc.querySelector("use")->cast<SVGUseElement>();
  EXPECT_THAT(use.href(), Eq(RcString("#myRect")));
  EXPECT_THAT(use.x(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(use.y(), LengthIs(15.0, Lengthd::Unit::None));
}

/// Test parsing a <use> element that references a <circle>.
TEST(SVGUseElementTests, HrefToCircle) {
  auto doc = instantiateSubtree(R"(
    <svg>
      <defs>
        <circle id="c1" cx="5" cy="5" r="3" />
      </defs>
      <use href="#c1" />
    </svg>
  )");

  auto use = doc.querySelector("use")->cast<SVGUseElement>();
  EXPECT_THAT(use.href(), Eq(RcString("#c1")));
  EXPECT_THAT(use.x(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(use.y(), LengthIs(0.0, Lengthd::Unit::None));
}

/// Test the legacy xlink:href attribute.
TEST(SVGUseElementTests, XlinkHref) {
  auto doc = instantiateSubtree(R"(
    <svg xmlns:xlink="http://www.w3.org/1999/xlink">
      <defs>
        <rect id="r1" width="10" height="10" />
      </defs>
      <use xlink:href="#r1" x="5" y="5" />
    </svg>
  )");

  auto use = doc.querySelector("use")->cast<SVGUseElement>();
  EXPECT_THAT(use.href(), Eq(RcString("#r1")));
}

/// Test setting href programmatically.
TEST(SVGUseElementTests, SetHref) {
  auto fragment = instantiateSubtreeElementAs<SVGUseElement>("<use />");

  EXPECT_THAT(fragment->href(), Eq(RcString()));

  fragment->setHref(RcString("#newTarget"));
  EXPECT_THAT(fragment->href(), Eq(RcString("#newTarget")));

  fragment->setHref(RcString("#anotherTarget"));
  EXPECT_THAT(fragment->href(), Eq(RcString("#anotherTarget")));
}

constexpr std::string_view kTwoTargets =
    R"(<defs><rect id="a" width="1" height="1"/><rect id="b" width="1" height="1"/></defs>)";

/// Parse a document whose only `<use>` element carries \p useAttributes, and return that use.
SVGUseElement ParseUse(SVGDocument& document, std::string_view useAttributes) {
  document = instantiateSubtree(std::string(R"(<svg xmlns:xlink="http://www.w3.org/1999/xlink">)") +
                                std::string(kTwoTargets) + "<use " + std::string(useAttributes) +
                                "/></svg>");
  return document.querySelector("use")->cast<SVGUseElement>();
}

/// SVG 2: `href` takes precedence over `xlink:href`, whichever comes first in the source.
TEST(SVGUseElementTests, HrefWinsOverXlinkHrefInEitherOrder) {
  SVGDocument document;
  EXPECT_THAT(ParseUse(document, R"(href="#a" xlink:href="#b")"), HrefEq(RcString("#a")));
  EXPECT_THAT(ParseUse(document, R"(xlink:href="#b" href="#a")"), HrefEq(RcString("#a")));
}

TEST(SVGUseElementTests, RemovingHrefFallsBackToXlinkHref) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, R"(href="#a" xlink:href="#b")");
  use.removeAttribute(xml::XMLQualifiedNameRef("href"));
  EXPECT_THAT(use, HrefEq(RcString("#b")));
  use.removeAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
  EXPECT_THAT(use, HrefEq(RcString()));
}

TEST(SVGUseElementTests, SettingXlinkHrefKeepsHrefTarget) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, R"(href="#a")");
  use.setAttribute(xml::XMLQualifiedNameRef("xlink", "href"), "#b");
  EXPECT_THAT(use, HrefEq(RcString("#a")));
  use.setAttribute(xml::XMLQualifiedNameRef("href"), "#b");
  EXPECT_THAT(use, HrefEq(RcString("#b")));
}

/// `setHref` writes the `href` attribute, so a later attribute mutation keeps its target.
TEST(SVGUseElementTests, SetHrefUpdatesAttributeForLaterMutations) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, R"(href="#a")");
  use.setHref(RcString("#b"));
  EXPECT_THAT(use.getAttribute(xml::XMLQualifiedNameRef("href")), Optional(RcString("#b")));

  use.removeAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
  EXPECT_THAT(use, HrefEq(RcString("#b")));

  use.setHref(RcString());
  EXPECT_THAT(use.getAttribute(xml::XMLQualifiedNameRef("href")), Optional(RcString()));
  EXPECT_THAT(use, HrefEq(RcString()));
}

/// `setHref("")` stores an empty `href`, which wins over `xlink:href` and leaves no reference.
TEST(SVGUseElementTests, SetEmptyHrefOverridesXlinkHref) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, R"(href="#a" xlink:href="#b")");
  use.setHref(RcString());
  EXPECT_THAT(use.getAttribute(xml::XMLQualifiedNameRef("href")), Optional(RcString()));
  EXPECT_THAT(use, HrefEq(RcString()));
  EXPECT_THAT(use.entityHandle().all_of<components::ShadowTreeComponent>(), testing::IsFalse());
}

/// Like the other typed setters, `setHref` changes the DOM without editing the source text.
TEST(SVGUseElementTests, SetHrefLeavesSourceTextUnchanged) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, R"(href="#a")");
  const std::string source(document.source());
  use.setHref(RcString("#b"));
  EXPECT_THAT(use, HrefEq(RcString("#b")));
  EXPECT_EQ(document.source(), source);
}

/// An attribute that `setHref` added to the DOM can then be edited through the attribute API, which
/// brings the source text back in step.
TEST(SVGUseElementTests, SetAttributeReplacesHrefFromSetHref) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, "");
  use.setHref(RcString("#a"));
  use.setAttribute("href", "#b");
  EXPECT_THAT(use, HrefEq(RcString("#b")));
  EXPECT_THAT(use.getAttribute("href"), Optional(RcString("#b")));
  EXPECT_THAT(document.source(), testing::HasSubstr("href=\"#b\""));
}

TEST(SVGUseElementTests, RemoveAttributeRemovesHrefFromSetHref) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, R"(xlink:href="#b")");
  const std::string source(document.source());
  use.setHref(RcString("#a"));
  use.removeAttribute("href");
  EXPECT_THAT(use, HrefEq(RcString("#b")));
  EXPECT_THAT(use.getAttribute("href"), Eq(std::nullopt));
  EXPECT_EQ(document.source(), source);
}

/// `xlink:href` is a different attribute from the `href` that `setHref` writes.
TEST(SVGUseElementTests, SetXlinkHrefAfterSetHref) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, "");
  use.setHref(RcString("#a"));
  const xml::XMLQualifiedNameRef xlinkHref("xlink", "href");
  use.setAttribute(xlinkHref, "#b");
  EXPECT_THAT(use, HrefEq(RcString("#a")));
  EXPECT_THAT(document.source(), testing::HasSubstr("xlink:href=\"#b\""));
  use.removeAttribute("href");
  EXPECT_THAT(use, HrefEq(RcString("#b")));
}

/// An empty `href` still takes precedence over `xlink:href`, leaving no reference.
TEST(SVGUseElementTests, EmptyHrefOverridesXlinkHref) {
  SVGDocument document;
  for (const std::string_view attributes :
       {R"(href="" xlink:href="#b")", R"(xlink:href="#b" href="")"}) {
    SCOPED_TRACE(attributes);
    SVGUseElement use = ParseUse(document, attributes);
    EXPECT_THAT(use, HrefEq(RcString()));
    EXPECT_THAT(use.entityHandle().all_of<components::ShadowTreeComponent>(), testing::IsFalse());
  }
}

/// An empty href removes the reference, so rendering reports no unresolved target.
TEST(SVGUseElementTests, SetEmptyHrefRemovesReference) {
  SVGDocument document;
  SVGUseElement use = ParseUse(document, R"(href="#a")");
  ASSERT_THAT(use.entityHandle().all_of<components::ShadowTreeComponent>(), testing::IsTrue());

  use.setHref(RcString());
  EXPECT_THAT(use, HrefEq(RcString()));
  EXPECT_THAT(use.entityHandle().all_of<components::ShadowTreeComponent>(), testing::IsFalse());

  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
}

/// Test that `<use>` is a graphics element, as in SVG 2, with an authored transform.
TEST(SVGUseElementTests, IsAGraphicsElementWithTransform) {
  auto fragment = instantiateSubtreeElementAs<SVGUseElement>("<use transform=\"translate(5 7)\"/>");
  const std::optional<SVGGraphicsElement> graphics = fragment->tryCast<SVGGraphicsElement>();
  ASSERT_THAT(graphics, Ne(std::nullopt));
  EXPECT_THAT(graphics->transform(), TransformEq(Transform2d::Translate(5.0, 7.0)));
}

/// Test setting x and y programmatically.
TEST(SVGUseElementTests, SetXY) {
  auto fragment = instantiateSubtreeElementAs<SVGUseElement>(R"(<use x="10" y="20" />)");

  EXPECT_THAT(fragment->x(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->y(), LengthIs(20.0, Lengthd::Unit::None));

  fragment->setX(Lengthd(50.0, Lengthd::Unit::Px));
  fragment->setY(Lengthd(60.0, Lengthd::Unit::Em));

  EXPECT_THAT(fragment->x(), LengthIs(50.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->y(), LengthIs(60.0, Lengthd::Unit::Em));
}

/// Test setting width and height programmatically.
TEST(SVGUseElementTests, SetWidthHeight) {
  auto fragment = instantiateSubtreeElementAs<SVGUseElement>("<use />");

  // Defaults are auto (nullopt).
  EXPECT_THAT(fragment->width(), Eq(std::nullopt));
  EXPECT_THAT(fragment->height(), Eq(std::nullopt));

  // Set explicit values.
  fragment->setWidth(Lengthd(100.0, Lengthd::Unit::Px));
  fragment->setHeight(Lengthd(200.0, Lengthd::Unit::Percent));

  ASSERT_THAT(fragment->width(), Ne(std::nullopt));
  ASSERT_THAT(fragment->height(), Ne(std::nullopt));
  EXPECT_THAT(*fragment->width(), LengthIs(100.0, Lengthd::Unit::Px));
  EXPECT_THAT(*fragment->height(), LengthIs(200.0, Lengthd::Unit::Percent));

  // Reset to auto.
  fragment->setWidth(std::nullopt);
  fragment->setHeight(std::nullopt);

  EXPECT_THAT(fragment->width(), Eq(std::nullopt));
  EXPECT_THAT(fragment->height(), Eq(std::nullopt));
}

/// Test parsing width and height with different units.
TEST(SVGUseElementTests, WidthHeightUnits) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGUseElement>(  //
                  R"(<use width="100px" height="50em" />)"),
              UseHas(AllOf(WidthEq(100.0, Lengthd::Unit::Px),  //
                           HeightEq(50.0, Lengthd::Unit::Em))));

  EXPECT_THAT(instantiateSubtreeElementAs<SVGUseElement>(  //
                  R"(<use width="75%" height="25pt" />)"),
              UseHas(AllOf(WidthEq(75.0, Lengthd::Unit::Percent),  //
                           HeightEq(25.0, Lengthd::Unit::Pt))));
}

/// Test parsing x and y with different units.
TEST(SVGUseElementTests, XYUnits) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGUseElement>(  //
                  R"(<use x="10px" y="20em" />)"),
              UseHas(AllOf(XEq(10.0, Lengthd::Unit::Px),  //
                           YEq(20.0, Lengthd::Unit::Em))));
}

/// Test that the use element can be cast to its type hierarchy.
TEST(SVGUseElementTests, Cast) {
  auto use = instantiateSubtreeElementAs<SVGUseElement>("<use />");

  EXPECT_THAT(use->tryCast<SVGElement>(), Ne(std::nullopt));
  EXPECT_THAT(use->tryCast<SVGUseElement>(), Ne(std::nullopt));
  // Ensure that an unrelated type does not match.
  EXPECT_THAT(use->tryCast<SVGCircleElement>(), Eq(std::nullopt));
  EXPECT_THAT(use->tryCast<SVGRectElement>(), Eq(std::nullopt));
}

/// Test that all attributes can be parsed together.
TEST(SVGUseElementTests, AllAttributes) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGUseElement>(  //
                  R"(<use href="#target" x="5" y="10" width="200" height="100" />)"),
              UseHas(AllOf(HrefEq(RcString("#target")),          //
                           XEq(5.0, Lengthd::Unit::None),        //
                           YEq(10.0, Lengthd::Unit::None),       //
                           WidthEq(200.0, Lengthd::Unit::None),  //
                           HeightEq(100.0, Lengthd::Unit::None))));
}

}  // namespace

/// Computed geometry applies the animation of the last render and CSS geometry properties.
TEST(SVGUseElementTests, ComputedGeometryAppliesAnimationAndCss) {
  SVGDocument document = instantiateSubtree(R"(
    <rect id="r" width="1" height="1" />
    <use id="u" href="#r" x="1" style="y: 6px">
      <animate attributeName="x" from="0" to="10" dur="2s" />
    </use>)");
  const auto use = document.querySelector("#u")->cast<SVGUseElement>();
  EXPECT_THAT(use.computedY(), LengthIs(6.0, Lengthd::Unit::Px));
  EXPECT_THAT(use.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(use.computedHeight(), Eq(std::nullopt));

  document.setTime(1);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(use.computedX(), LengthIs(testing::DoubleNear(5.0, 1e-12), Lengthd::Unit::None));
  EXPECT_THAT(use.computedY(), LengthIs(6.0, Lengthd::Unit::Px));

  document.setTime(3);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(use.computedX(), LengthIs(1.0, Lengthd::Unit::None));
}

/// CSS `width` and `height` declarations on `<use>` are ignored for computed getters, bounding-box
/// queries, and render culling, even when `style="width: 0px; height: 0px"` is specified without
/// XML `width` or `height` attributes.
TEST(SVGUseElementTests, CssWidthAndHeightIgnoredForComputedSizeBoundsAndRendering) {
  SVGDocument zeroCssDoc = instantiateSubtree(R"svg(
    <defs>
      <symbol id="sym" viewBox="0 0 6 4" preserveAspectRatio="none">
        <rect width="6" height="4" fill="black" />
      </symbol>
    </defs>
    <use id="uZero" href="#sym" x="1" y="2" style="width: 0px; height: 0px" />)svg");
  const auto uZero = zeroCssDoc.querySelector("#uZero")->cast<SVGUseElement>();
  EXPECT_THAT(uZero.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(uZero.computedHeight(), Eq(std::nullopt));
  EXPECT_THAT(uZero.getBBox(), BoxEq(Vector2d(1.0, 2.0), Vector2d(17.0, 18.0)));
  EXPECT_THAT(uZero.getBBox({.clipped = true}), BoxEq(Vector2d(1.0, 2.0), Vector2d(17.0, 18.0)));
  EXPECT_THAT(uZero.worldBounds(), Optional(BoxEq(Vector2d(1.0, 2.0), Vector2d(17.0, 18.0))));

  SVGDocument zeroBaselineDoc = instantiateSubtree(R"svg(
    <defs>
      <symbol id="sym" viewBox="0 0 6 4" preserveAspectRatio="none">
        <rect width="6" height="4" fill="black" />
      </symbol>
    </defs>
    <use id="uZero" href="#sym" x="1" y="2" />)svg");
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(zeroCssDoc).generated,
              Eq(RendererTestUtils::renderToAsciiImage(zeroBaselineDoc).generated));

  SVGDocument sizedDoc = instantiateSubtree(R"svg(
    <style>
      use { width: 14px !important; height: 12px !important; }
    </style>
    <defs>
      <symbol id="sym" viewBox="0 0 6 4">
        <rect width="6" height="4" fill="black" />
      </symbol>
    </defs>
    <use id="uCssOnly" href="#sym" style="y: 4px; width: 14px; height: 12px" />
    <use id="uAttrs" href="#sym" width="8" height="6" style="width: 14px; height: 12px" />)svg");
  const auto uCssOnly = sizedDoc.querySelector("#uCssOnly")->cast<SVGUseElement>();
  EXPECT_THAT(uCssOnly.computedY(), LengthIs(4.0, Lengthd::Unit::Px));
  EXPECT_THAT(uCssOnly.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(uCssOnly.computedHeight(), Eq(std::nullopt));

  const auto uAttrs = sizedDoc.querySelector("#uAttrs")->cast<SVGUseElement>();
  EXPECT_THAT(uAttrs.computedWidth(), Optional(LengthIs(8.0, Lengthd::Unit::None)));
  EXPECT_THAT(uAttrs.computedHeight(), Optional(LengthIs(6.0, Lengthd::Unit::None)));
}

/// XML `width` and `height` attributes that contain `var()` still size the element.
TEST(SVGUseElementTests, UseComputedSizeUsesXmlVariableAttributes) {
  SVGDocument document = instantiateSubtree(R"svg(
    <use id="target" style="--x: 3; --y: 4; --w: 20; --h: 10" />)svg");
  auto element = document.querySelector("#target")->cast<SVGUseElement>();
  for (const auto& [name, value] :
       {std::pair{"x", "var(--x)"}, std::pair{"y", "var(--y)"}, std::pair{"width", "var(--w)"},
        std::pair{"height", "var(--h)"}}) {
    EXPECT_THAT(element.trySetPresentationAttribute(name, value), ParseResultIs(true)) << name;
  }
  EXPECT_THAT(element.computedX(), LengthIs(3.0, Lengthd::Unit::None));
  EXPECT_THAT(element.computedY(), LengthIs(4.0, Lengthd::Unit::None));
  EXPECT_THAT(element.computedWidth(), Optional(LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_THAT(element.computedHeight(), Optional(LengthIs(10.0, Lengthd::Unit::None)));
}

/// Ignored CSS sizing does not replace an XML `var()` attribute, including after attribute edits.
TEST(SVGUseElementTests, UseIgnoredCssSizingKeepsXmlVariableAttributes) {
  SVGDocument document = instantiateSubtree(R"svg(
    <style>#target { x: 7px; height: 50px !important; }</style>
    <use id="target" style="--x: 3; --y: 4; --w: 20; --h: 10; width: 60px !important" />)svg");
  auto element = document.querySelector("#target")->cast<SVGUseElement>();
  for (const auto& [name, value] :
       {std::pair{"x", "var(--x)"}, std::pair{"y", "var(--y)"}, std::pair{"width", "var(--w)"},
        std::pair{"height", "var(--h)"}}) {
    EXPECT_THAT(element.trySetPresentationAttribute(name, value), ParseResultIs(true)) << name;
  }
  EXPECT_THAT(element.computedX(), LengthIs(7.0, Lengthd::Unit::Px));
  EXPECT_THAT(element.computedWidth(), Optional(LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_THAT(element.computedHeight(), Optional(LengthIs(10.0, Lengthd::Unit::None)));

  EXPECT_THAT(element.trySetPresentationAttribute("width", "var(--h)"), ParseResultIs(true));
  element.setAttribute("height", "30");
  EXPECT_THAT(element.computedWidth(), Optional(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_THAT(element.computedHeight(), Optional(LengthIs(30.0, Lengthd::Unit::None)));

  element.removeAttribute("width");
  element.removeAttribute("height");
  EXPECT_THAT(element.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(element.computedHeight(), Eq(std::nullopt));
}

namespace {

struct VariableInstanceCase {
  std::string_view description;
  std::string_view target;  ///< Markup containing the element with `id="target"`.
  std::string_view use;     ///< Markup containing the queried element with `id="use"`.
  Box2d expected;
};

constexpr std::string_view kFullSizeRect = R"svg(<rect width="100%" height="100%"/>)svg";

/// Parses a 200 x 100 document, expecting no warnings.
SVGDocument ParseVariableDocument(const std::string& content) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">)svg" + content +
          "</svg>",
      warnings);
  EXPECT_THAT(parsed, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  return std::move(parsed).result();
}

Box2d UseBox(SVGDocument& document) {
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  return document.querySelector("#use")->cast<SVGGraphicsElement>().getBBox();
}

std::string Symbol(std::string_view attributes) {
  return "<symbol id=\"target\" " + std::string(attributes) + ">" + std::string(kFullSizeRect) +
         "</symbol>";
}

std::string NestedSvg(std::string_view attributes) {
  return "<defs><svg id=\"target\" " + std::string(attributes) + ">" + std::string(kFullSizeRect) +
         "</svg></defs>";
}

}  // namespace

/// The viewport a `<use>` establishes honors `var()` in the size attributes of both elements.
TEST(SVGUseElementTests, InstanceViewportUsesXmlVariableAttributes) {
  const std::string svgSized =
      NestedSvg(R"svg(width="var(--w)" height="var(--h)" style="--w: 20; --h: 10")svg");
  const std::string svgSizedByUse = NestedSvg(R"svg(width="var(--w)" height="var(--h)")svg");
  const std::string symbolPlaced = Symbol(
      R"svg(x="var(--x)" y="var(--y)" width="var(--w)" height="var(--h)"
         style="--x: 3; --y: 4; --w: 20; --h: 10")svg");
  const std::string plainSymbol = Symbol("");
  const std::string sizedSymbol = Symbol(R"svg(width="30" height="15")svg");
  const std::string calcSymbol = Symbol(R"svg(width="calc(var(--w) * 2)" height="10")svg");
  const std::string fontSymbol = Symbol(R"svg(width="var(--w)" height="10" style="--w: 2em")svg");
  const VariableInstanceCase cases[] = {
      {"svg target", svgSized, R"svg(<use id="use" href="#target"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
      {"concrete use size overrides the target", svgSized,
       R"svg(<use id="use" href="#target" width="40"/>)svg", Box2d::FromXYWH(0, 0, 40, 10)},
      {"target inherits the variable from the use", svgSizedByUse,
       R"svg(<use id="use" href="#target" style="--w: 20; --h: 10"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
      {"target inherits the variable from an ancestor of the use", svgSizedByUse,
       R"svg(<g style="--w: 20; --h: 10"><use id="use" href="#target"/></g>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
      {"symbol target", symbolPlaced, R"svg(<use id="use" href="#target"/>)svg",
       Box2d::FromXYWH(3, 4, 20, 10)},
      {"calc()", calcSymbol, R"svg(<use id="use" href="#target" style="--w: 10"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
      {"font-relative length", fontSymbol, R"svg(<use id="use" href="#target" font-size="10"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
      {"use", plainSymbol,
       R"svg(<use id="use" href="#target" width="var(--w)" height="10" style="--w: 20"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
      {"use overrides the target", sizedSymbol,
       R"svg(<use id="use" href="#target" width="var(--w)" height="var(--h, 5)" style="--w: 20"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 5)},
      {"use ignores CSS sizing", sizedSymbol,
       R"svg(<use id="use" href="#target" width="var(--w)" style="--w: 20; width: 60px"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 15)},
      {"undefined variable on the use keeps the target size", sizedSymbol,
       R"svg(<use id="use" href="#target" width="var(--missing)"/>)svg",
       Box2d::FromXYWH(0, 0, 30, 15)},
      {"nested use takes the variable from its own occurrence", plainSymbol,
       R"svg(<defs><g id="inner"><use href="#target" width="var(--w)" height="10"/></g></defs>
          <use id="use" href="#inner" style="--w: 20"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
  };
  for (const VariableInstanceCase& testCase : cases) {
    SCOPED_TRACE(testCase.description);
    SVGDocument document =
        ParseVariableDocument(std::string(testCase.target) + std::string(testCase.use));
    EXPECT_THAT(UseBox(document), BoxEq(testCase.expected.topLeft, testCase.expected.bottomRight));
  }
}

TEST(SVGUseElementTests, InstanceViewportFollowsADisabledStylesheet) {
  SVGDocument document =
      ParseVariableDocument(R"svg(<style id="css">#use { --w: 20 }</style>)svg" +
                            Symbol(R"svg(width="7" height="10")svg") +
                            R"svg(<use id="use" href="#target" width="var(--w, 8)"/>)svg");
  SVGStyleElement css = document.querySelector("#css")->cast<SVGStyleElement>();
  EXPECT_THAT(UseBox(document), BoxEq(Vector2d(0, 0), Vector2d(20, 10)));
  css.setDisabled(true);
  EXPECT_THAT(UseBox(document), BoxEq(Vector2d(0, 0), Vector2d(8, 10)));
  css.setDisabled(false);
  EXPECT_THAT(UseBox(document), BoxEq(Vector2d(0, 0), Vector2d(20, 10)));
}

TEST(SVGUseElementTests, InstanceViewportFollowsVariableEdits) {
  SVGDocument document = ParseVariableDocument(
      Symbol(R"svg(width="var(--tw)" height="10")svg") +
      R"svg(<g id="group" style="--w: 20; --tw: 30"><use id="use" href="#target" width="8"/></g>)svg");
  SVGElement group = *document.querySelector("#group");
  SVGElement use = *document.querySelector("#use");
  SVGElement target = *document.querySelector("#target");
  const auto expectWidth = [&document](std::string_view step, double width) {
    EXPECT_THAT(UseBox(document), BoxEq(Vector2d(0, 0), Vector2d(width, 10))) << step;
  };

  expectWidth("concrete use width", 8);
  use.setAttribute("width", "var(--w)");
  expectWidth("use width becomes var()", 20);
  group.setAttribute("style", "--w: 25; --tw: 30");
  expectWidth("variable changes on an ancestor", 25);
  use.setAttribute("style", "--w: 12; --tw: 35");
  expectWidth("variable changes on the use", 12);
  use.setAttribute("width", "9");
  expectWidth("use width becomes concrete", 9);
  use.setAttribute("width", "var(--w)");
  use.removeAttribute("width");
  expectWidth("use width removed", 35);
  target.setAttribute("width", "14");
  expectWidth("target width becomes concrete", 14);
  target.setAttribute("width", "var(--w)");
  expectWidth("target width becomes var()", 12);
  target.removeAttribute("width");
  expectWidth("target width removed", 200);
}

/// Each instance of one symbol takes the variable from its own `<use>`.
TEST(SVGUseElementTests, InstancesOfOneSymbolUseTheirOwnVariables) {
  for (const std::string_view symbolWidth : {"", R"svg(width="var(--w)")svg"}) {
    SCOPED_TRACE(symbolWidth);
    const std::string useWidth = symbolWidth.empty() ? R"svg(width="var(--w)")svg" : "";
    SVGDocument document = ParseVariableDocument(
        Symbol(std::string(symbolWidth) + R"svg( height="10")svg") + R"svg(<use id="use" )svg" +
        useWidth + R"svg( href="#target" style="--w: 20"/><use id="other" )svg" + useWidth +
        R"svg( href="#target" style="--w: 35"/>)svg");
    EXPECT_THAT(UseBox(document), BoxEq(Vector2d(0, 0), Vector2d(20, 10)));
    EXPECT_THAT(document.querySelector("#other")->cast<SVGGraphicsElement>().getBBox(),
                BoxEq(Vector2d(0, 0), Vector2d(35, 10)));

    document.querySelector("#other")->setAttribute("style", "--w: 50");
    EXPECT_THAT(UseBox(document), BoxEq(Vector2d(0, 0), Vector2d(20, 10)));
    EXPECT_THAT(document.querySelector("#other")->cast<SVGGraphicsElement>().getBBox(),
                BoxEq(Vector2d(0, 0), Vector2d(50, 10)));
  }
}

/// A runtime edit gives the viewport, content scale and clip that parsing the edited source gives.
TEST(SVGUseElementTests, InstanceViewportVariableEditMatchesFreshParse) {
  struct Source {
    std::string css = ".small { --v: 10 } .large { --v: 20 }";
    std::string useClass = "small";
    std::string symbolX = "1";
    std::string symbolY = "2";

    std::string str() const {
      return "<style id=\"css\">" + css +
             R"svg(</style><symbol id="target" viewBox="0 0 2 2" preserveAspectRatio="none" x=")svg" +
             symbolX + R"svg(" y=")svg" + symbolY +
             R"svg("><rect id="content" x="1" width="9" height="1"/></symbol>
               <use id="use" href="#target" width="var(--v)" height="var(--v)" class=")svg" +
             useClass + R"svg("/>)svg";
    }
  };
  struct Case {
    std::string_view description;
    Source source;
    void (*edit)(SVGDocument& document);
    Box2d content;  ///< The content's box, whose origin and size follow the viewBox scale.
    Box2d clipped;  ///< The content's box clipped to the instance viewport.
  };
  const Case cases[] = {
      {"class",
       {.useClass = "large"},
       [](SVGDocument& document) {
         document.querySelector("#use")->setAttribute("class", "large");
       },
       Box2d::FromXYWH(11, 2, 90, 10),
       Box2d::FromXYWH(11, 2, 10, 10)},
      {"stylesheet",
       {.css = ".small { --v: 40 }"},
       [](SVGDocument& document) {
         document.querySelector("#css")->cast<SVGStyleElement>().setContents(".small { --v: 40 }");
       },
       Box2d::FromXYWH(21, 2, 180, 20),
       Box2d::FromXYWH(21, 2, 20, 20)},
      {"symbol x",
       {.symbolX = "var(--v)"},
       [](SVGDocument& document) {
         document.querySelector("#target")->setAttribute("x", "var(--v)");
       },
       Box2d::FromXYWH(15, 2, 45, 5),
       Box2d::FromXYWH(15, 2, 5, 5)},
      {"symbol y",
       {.symbolY = "var(--v)"},
       [](SVGDocument& document) {
         document.querySelector("#target")->setAttribute("y", "var(--v)");
       },
       Box2d::FromXYWH(6, 10, 45, 5),
       Box2d::FromXYWH(6, 10, 5, 5)},
  };
  const auto clippedBox = [](SVGDocument& document) {
    return document.querySelector("#use")->cast<SVGGraphicsElement>().getBBox({.clipped = true});
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.description);
    SVGDocument edited = ParseVariableDocument(Source().str());
    EXPECT_THAT(UseBox(edited), BoxEq(Vector2d(6, 2), Vector2d(51, 7)));
    EXPECT_THAT(clippedBox(edited), BoxEq(Vector2d(6, 2), Vector2d(11, 7)));
    testCase.edit(edited);

    SVGDocument fresh = ParseVariableDocument(testCase.source.str());
    for (SVGDocument* document : {&edited, &fresh}) {
      SCOPED_TRACE(document == &edited ? "edited" : "fresh");
      EXPECT_THAT(UseBox(*document), BoxEq(testCase.content.topLeft, testCase.content.bottomRight));
      EXPECT_THAT(clippedBox(*document),
                  BoxEq(testCase.clipped.topLeft, testCase.clipped.bottomRight));
    }
  }
}

/// A variable that resolves to something other than a valid length leaves the size `auto`.
TEST(SVGUseElementTests, InstanceViewportVariableValueKinds) {
  struct Case {
    std::string_view value;
    double width;  ///< The symbol's own width is 30 and its containing viewport is 200 wide.
  };
  constexpr Case kCases[] = {{"auto", 30}, {"25%", 50}, {"red", 30}, {"0", 0}};
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.value);
    const std::string style = "--w: " + std::string(testCase.value);
    const std::string symbol = Symbol(R"svg(width="30" height="10")svg");
    SVGDocument fresh = ParseVariableDocument(
        symbol + R"svg(<use id="use" href="#target" width="var(--w)" style=")svg" + style +
        R"svg("/>)svg");
    SVGDocument edited = ParseVariableDocument(
        symbol + R"svg(<use id="use" href="#target" width="var(--w)" style="--w: 12"/>)svg");
    EXPECT_THAT(UseBox(edited).width(), testing::DoubleNear(12, 1e-9));
    edited.querySelector("#use")->setAttribute("style", style);

    EXPECT_THAT(UseBox(fresh).width(), testing::DoubleNear(testCase.width, 1e-9));
    EXPECT_THAT(UseBox(edited).width(), testing::DoubleNear(testCase.width, 1e-9));
  }
}

/// The later of a typed setter and a `var()` attribute decides the size.
TEST(SVGUseElementTests, InstanceViewportTypedSetterAndVariableAttribute) {
  SVGDocument document =
      ParseVariableDocument(Symbol(R"svg(height="10")svg") +
                            R"svg(<use id="use" href="#target" width="8" style="--w: 20"/>)svg");
  SVGUseElement use = document.querySelector("#use")->cast<SVGUseElement>();
  const auto width = [&document] { return UseBox(document).width(); };

  use.setWidth(Lengthd(30));
  EXPECT_THAT(width(), testing::DoubleNear(30, 1e-9));
  use.setAttribute("width", "var(--w)");
  EXPECT_THAT(width(), testing::DoubleNear(20, 1e-9));
  use.setWidth(Lengthd(40));
  EXPECT_THAT(width(), testing::DoubleNear(40, 1e-9));
  use.setAttribute("style", "--w: 25");
  EXPECT_THAT(width(), testing::DoubleNear(40, 1e-9));
}

/// SVG 2 section 5.5: a negative `width` or `height` on a `<use>` is ignored, and zero disables
/// rendering. A negative `calc()` counts as zero.
TEST(SVGUseElementTests, NegativeUseSizeKeepsTheTargetSize) {
  const std::string symbol = Symbol(R"svg(width="30" height="10")svg");
  const std::string svg = NestedSvg(R"svg(width="30" height="10")svg");
  const VariableInstanceCase cases[] = {
      {"symbol, width", symbol, R"svg(<use id="use" href="#target" width="-5"/>)svg",
       Box2d::FromXYWH(0, 0, 30, 10)},
      {"symbol, height", symbol, R"svg(<use id="use" href="#target" height="-5"/>)svg",
       Box2d::FromXYWH(0, 0, 30, 10)},
      {"svg, percentages", svg, R"svg(<use id="use" href="#target" width="-5%" height="-1%"/>)svg",
       Box2d::FromXYWH(0, 0, 30, 10)},
      {"only the negative one is ignored", symbol,
       R"svg(<use id="use" href="#target" width="-5" height="20"/>)svg",
       Box2d::FromXYWH(0, 0, 30, 20)},
      {"variable", symbol,
       R"svg(<use id="use" href="#target" width="var(--w)" style="--w: -5"/>)svg",
       Box2d::FromXYWH(0, 0, 30, 10)},
  };
  for (const VariableInstanceCase& testCase : cases) {
    SCOPED_TRACE(testCase.description);
    SVGDocument document =
        ParseVariableDocument(std::string(testCase.target) + std::string(testCase.use));
    EXPECT_THAT(UseBox(document), BoxEq(testCase.expected.topLeft, testCase.expected.bottomRight));
  }

  // CSS Values 4 section 10.12: a negative math result is clamped to zero, not invalid.
  for (const std::string_view attributes : {
           R"svg(width="0")svg",
           R"svg(width="calc(-5px)")svg",
           R"svg(height="calc(5px - 10px)")svg",
           R"svg(width="var(--w)" style="--w: calc(-5px)")svg",
           R"svg(height="var(--h)" style="--h: calc(5px - 10px)")svg",
       }) {
    SCOPED_TRACE(attributes);
    SVGDocument zero = ParseVariableDocument(symbol + R"svg(<use id="use" href="#target" )svg" +
                                             std::string(attributes) + "/>");
    EXPECT_THAT(UseBox(zero).size(), Vector2Eq(0.0, 0.0));
  }

  SVGDocument position = ParseVariableDocument(
      symbol + R"svg(<use id="use" href="#target" x="calc(-5px)" y="calc(5px - 10px)"/>)svg");
  EXPECT_THAT(UseBox(position).size(), Vector2Eq(30.0, 10.0));
}

/// SVG 2 sections 5.5 and 7.6: an instance of a nested `<svg>` is placed by the CSS `x` and `y` of
/// the `<svg>`. They do not apply to `<symbol>`.
TEST(SVGUseElementTests, InstanceOfSvgFollowsCssPosition) {
  constexpr std::string_view kSize = R"svg(width="8" height="6" )svg";
  constexpr std::string_view kUse = R"svg(<use id="use" href="#target"/>)svg";
  const std::string sheet = "<style>#target { x: 16px; y: 4px }</style>";
  const std::string plain = sheet + NestedSvg(kSize);
  const std::string attributes = sheet + NestedSvg(std::string(kSize) + R"svg(x="40" y="9")svg");
  const std::string inlineStyle =
      NestedSvg(std::string(kSize) + R"svg(style="x: 16px; y: 4px")svg");
  const std::string onlyX = NestedSvg(std::string(kSize) + R"svg(y="9" style="x: 25%")svg");
  const std::string sized = NestedSvg(std::string(kSize) + R"svg(style="width: 50px; x: 2em")svg");
  const std::string symbol = sheet + Symbol(std::string(kSize) + R"svg(x="3" y="2")svg");
  const VariableInstanceCase cases[] = {
      {"stylesheet", plain, kUse, Box2d::FromXYWH(16, 4, 8, 6)},
      {"stylesheet over attributes", attributes, kUse, Box2d::FromXYWH(16, 4, 8, 6)},
      {"style attribute", inlineStyle, kUse, Box2d::FromXYWH(16, 4, 8, 6)},
      {"percentage and attribute", onlyX, kUse, Box2d::FromXYWH(50, 9, 8, 6)},
      {"CSS width is ignored, em follows the instance", sized,
       R"svg(<use id="use" href="#target" font-size="10"/>)svg", Box2d::FromXYWH(20, 0, 8, 6)},
      {"inside another instance", inlineStyle,
       R"svg(<defs><g id="inner"><use href="#target"/></g></defs><use id="use" href="#inner"/>)svg",
       Box2d::FromXYWH(16, 4, 8, 6)},
      {"symbol", symbol, kUse, Box2d::FromXYWH(3, 2, 8, 6)},
  };
  for (const VariableInstanceCase& testCase : cases) {
    SCOPED_TRACE(testCase.description);
    SVGDocument document =
        ParseVariableDocument(std::string(testCase.target) + std::string(testCase.use));
    EXPECT_THAT(UseBox(document), BoxEq(testCase.expected.topLeft, testCase.expected.bottomRight));
  }

  SVGDocument edited = ParseVariableDocument(inlineStyle + std::string(kUse));
  EXPECT_THAT(UseBox(edited), BoxEq(Vector2d(16, 4), Vector2d(24, 10)));
  edited.querySelector("#target")->setAttribute("style", "x: 30px");
  EXPECT_THAT(UseBox(edited), BoxEq(Vector2d(30, 0), Vector2d(38, 6)));
  edited.querySelector("#target")->removeAttribute("style");
  EXPECT_THAT(UseBox(edited), BoxEq(Vector2d(0, 0), Vector2d(8, 6)));
}

/// Font-relative sizes on a `<use>` refer to its own font, not to that of the referenced element.
/// Those on the referenced element refer to the font of the instance.
TEST(SVGUseElementTests, FontRelativeUseSizeFollowsTheFontOfTheUse) {
  const std::string symbol = Symbol(R"svg(font-size="20")svg");
  const std::string relativeSymbol = Symbol(R"svg(width="2em" height="1em")svg");
  constexpr std::string_view kNested =
      R"svg(<defs><g id="inner"><use href="#target" width="2em" height="1em"/></g></defs>
            <use id="use" href="#inner" font-size="10"/>)svg";
  const VariableInstanceCase cases[] = {
      {"own font", symbol,
       R"svg(<use id="use" href="#target" width="2em" height="1em" font-size="10"/>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
      {"inherited font", symbol,
       R"svg(<g font-size="10"><use id="use" href="#target" width="2em" height="1em"/></g>)svg",
       Box2d::FromXYWH(0, 0, 20, 10)},
      {"font of the outer instance", symbol, kNested, Box2d::FromXYWH(0, 0, 20, 10)},
      {"size of the target", relativeSymbol,
       R"svg(<use id="use" href="#target" font-size="10"/>)svg", Box2d::FromXYWH(0, 0, 20, 10)},
      {"negative calc() is clamped to zero", symbol,
       R"svg(<use id="use" href="#target" width="var(--w)" height="5"
                  style="--w: calc(1px - 2em)"/>)svg",
       Box2d::FromXYWH(0, 0, 0, 0)},
  };
  for (const VariableInstanceCase& testCase : cases) {
    SCOPED_TRACE(testCase.description);
    SVGDocument document =
        ParseVariableDocument(std::string(testCase.target) + std::string(testCase.use));
    EXPECT_THAT(UseBox(document), BoxEq(testCase.expected.topLeft, testCase.expected.bottomRight));
  }

  SVGDocument edited = ParseVariableDocument(symbol + std::string(kNested));
  EXPECT_THAT(UseBox(edited), BoxEq(Vector2d(0, 0), Vector2d(20, 10)));
  edited.querySelector("#use")->setAttribute("font-size", "15");
  EXPECT_THAT(UseBox(edited), BoxEq(Vector2d(0, 0), Vector2d(30, 15)));
}

TEST(SVGUseElementTests, InstanceReferenceMapsTheSourceToTheInstance) {
  SVGDocument document = instantiateSubtree(R"svg(
    <g transform="translate(5 6)"><rect id="source" transform="scale(2)" width="4" height="4"/></g>
    <use id="use" href="#source" x="30" y="40" transform="scale(3)"/>
  )svg");
  SVGUseElement use = document.querySelector("#use")->cast<SVGUseElement>();

  // Both sides end with the rect's own scale(2). The source's parent puts it at (5, 6); the use
  // puts it at 3 * (30, 40), so a source point p in document space lands at 3 * (p - (5, 6)) +
  // (90, 120).
  const auto reference = use.instanceReference();
  ASSERT_THAT(reference, Ne(std::nullopt));
  EXPECT_EQ(reference->source, document.querySelector("#source").value());
  EXPECT_THAT(reference->instanceFromSource, TransformIs(3.0, 0.0, 0.0, 3.0, 75.0, 102.0));

  // It follows edits of the use and of the reference.
  use.setX(Lengthd(0));
  use.setY(Lengthd(0));
  const auto moved = use.instanceReference();
  ASSERT_THAT(moved, Ne(std::nullopt));
  EXPECT_THAT(moved->instanceFromSource, TransformIs(3.0, 0.0, 0.0, 3.0, -15.0, -18.0));

  use.setHref("#missing");
  EXPECT_THAT(use.instanceReference(), Eq(std::nullopt));
}

TEST(SVGUseElementTests, InstanceReferenceIsEmptyWithoutAnInstance) {
  SVGDocument document = instantiateSubtree(R"svg(
    <rect id="source" width="4" height="4"/>
    <rect id="flat" transform="scale(0)" width="4" height="4"/>
    <use id="none"/>
    <use id="collapsed" href="#flat"/>
    <g id="cycle"><use id="recursive" href="#cycle"/></g>
  )svg");
  for (const std::string_view id : {"#none", "#collapsed", "#recursive"}) {
    SCOPED_TRACE(id);
    EXPECT_THAT(document.querySelector(id)->cast<SVGUseElement>().instanceReference(),
                Eq(std::nullopt));
  }
}

/// Whether the element outside the document was never inserted. Otherwise, it was removed.
class SVGUseElementOutsideDocumentTests : public testing::TestWithParam<bool> {};

TEST_P(SVGUseElementOutsideDocumentTests, IsMeasured) {
  SVGDocument document = instantiateSubtree(R"svg(
    <rect id="r" x="10" y="10" width="20" height="20" stroke="black" stroke-width="2"/>
    <use id="shared" href="#r" x="100"/>
    <pattern id="pattern" width="4" height="4"><rect width="2" height="2"/></pattern>
    <g id="g" transform="translate(1 2)">
      <use id="use" href="#r" x="5" fill="url(#pattern)" transform="rotate(90)"
           style="transform-box: fill-box; transform-origin: center"/>
      <path id="path" d="M0 0H10"/>
    </g>
  )svg");
  SVGElement group = document.querySelector("#g").value();
  SVGElement original = group;
  if (GetParam()) {
    group = original.cloneNode(/*deep=*/true);
  }
  original.remove();
  SVGUseElement use = group.querySelector("#use")->cast<SVGUseElement>();
  SVGPathElement path = group.querySelector("#path")->cast<SVGPathElement>();
  const std::vector<SVGElement> sources = {document.querySelector("#r").value()};

  const auto bounds = BoxEq(Vector2d(15, 11), Vector2d(37, 33));
  EXPECT_THAT(use.worldBounds(), Optional(bounds));
  EXPECT_THAT(use.elementFromWorld(), TransformIs(0.0, 1.0, -1.0, 0.0, 46.0, 2.0));
  const auto reference = use.instanceReference();
  ASSERT_THAT(reference, Ne(std::nullopt));
  EXPECT_THAT(reference->source, Eq(sources[0]));
  EXPECT_THAT(reference->instanceFromSource, TransformIs(0.0, 1.0, -1.0, 0.0, 46.0, 2.0));
  EXPECT_THAT(use.sharedInstanceWorldBounds(),
              testing::ElementsAre(BoxEq(Vector2d(109, 9), Vector2d(131, 31))));
  EXPECT_THAT(use.sharedInstanceTransforms(),
              testing::ElementsAre(TransformIs(1.0, 0.0, 0.0, 1.0, 100.0, 0.0)));

  DonnerController controller(document);
  EXPECT_THAT(controller.occurrenceWorldBounds(use, sources),
              testing::ElementsAre(Optional(bounds)));
  EXPECT_THAT(
      controller.sharedOccurrenceWorldBounds(use, sources),
      testing::ElementsAre(Optional(bounds), Optional(BoxEq(Vector2d(109, 9), Vector2d(131, 31)))));

  // The box of a parent depends on the instance, and with it the place of the parent's children.
  group.setAttribute("style", "transform-box: fill-box; transform-origin: right bottom");
  group.setAttribute("transform", "scale(2)");
  EXPECT_THAT(path.elementFromWorld(), TransformIs(2.0, 0.0, 0.0, 2.0, -35.0, -30.0));
}

INSTANTIATE_TEST_SUITE_P(, SVGUseElementOutsideDocumentTests, testing::Bool(),
                         [](const auto& info) { return info.param ? "NeverInserted" : "Removed"; });

TEST(SVGUseElementTests, IsDrawnRightAfterItsInsertion) {
  SVGDocument document = instantiateSubtree(R"(<rect id="r" width="4" height="4" fill="red"/>)");
  SVGUseElement use = SVGUseElement::Create(document);
  use.setHref("#r");
  use.setX(Lengthd(8));
  Renderer renderer;
  renderer.draw(document);

  document.svgElement().appendChild(use);
  renderer.draw(document);

  SVGDocument expected = instantiateSubtree(R"(
    <rect width="4" height="4" fill="red"/>
    <rect x="8" width="4" height="4" fill="red"/>
  )");
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRenderer.takeSnapshot(),
                                       "use_drawn_after_insertion",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGUseElementTests, InstanceGoesAwayAfterTheLastHandle) {
  SVGDocument document = instantiateSubtree(R"(
    <rect id="r" width="4" height="4" fill="red"/>
    <rect id="other" y="8" width="4" height="4"/>
  )");
  const auto copies = [&]() {
    return document.registry().view<components::ShadowEntityComponent>().size();
  };
  Renderer renderer;
  {
    SVGUseElement use = SVGUseElement::Create(document);
    use.setHref("#r");
    renderer.draw(document);
    EXPECT_THAT(copies(), Eq(1u));
  }

  // An update that keeps the instances of the last frame, and one that builds all of them again.
  document.querySelector("#other")->setAttribute("transform", "translate(8 0)");
  renderer.draw(document);
  document.querySelector("#r")->setAttribute("width", "6");
  renderer.draw(document);
  EXPECT_THAT(copies(), Eq(0u));

  SVGDocument expected = instantiateSubtree(R"(
    <rect width="6" height="4" fill="red"/>
    <rect x="8" y="8" width="4" height="4"/>
  )");
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRenderer.takeSnapshot(),
                                       "use_freed_after_drawing",
                                       editor::tests::PixelmatchIdentityParams());
}

}  // namespace donner::svg
