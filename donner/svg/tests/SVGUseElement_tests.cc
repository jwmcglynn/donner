#include "donner/svg/SVGUseElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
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

}  // namespace donner::svg
