#include "donner/svg/SVGForeignObjectElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererImage.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::AllOf;
using testing::ElementsAre;
using testing::Eq;
using testing::IsEmpty;
using testing::Ne;
using testing::Optional;

namespace donner::svg {
namespace {

auto XEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("x", &SVGForeignObjectElement::x, LengthIs(valueMatcher, unitMatcher));
}

auto YEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("y", &SVGForeignObjectElement::y, LengthIs(valueMatcher, unitMatcher));
}

auto WidthEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("width", &SVGForeignObjectElement::width,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

auto HeightEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("height", &SVGForeignObjectElement::height,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

auto WidthIsAuto() {
  return testing::Property("width", &SVGForeignObjectElement::width, Eq(std::nullopt));
}

auto HeightIsAuto() {
  return testing::Property("height", &SVGForeignObjectElement::height, Eq(std::nullopt));
}

MATCHER_P(ForeignObjectHas, matchers,
          "parsed foreignObject element that " +
              testing::DescribeMatcher<SVGForeignObjectElement>(matchers, negation)) {
  return testing::ExplainMatchResult(matchers, arg.element, result_listener);
}

/// Element types of the direct children of \p element, in document order.
std::vector<ElementType> ChildTypes(const SVGElement& element) {
  std::vector<ElementType> types;
  for (std::optional<SVGElement> child = element.firstChild(); child;
       child = child->nextSibling()) {
    types.push_back(child->type());
  }
  return types;
}

TEST(SVGForeignObjectElementTests, CreateAndCast) {
  auto element = instantiateSubtreeElementAs<SVGForeignObjectElement>("<foreignObject />");

  EXPECT_THAT(element->type(), Eq(ElementType::ForeignObject));
  EXPECT_THAT(element->tagName(), Eq(xml::XMLQualifiedNameRef("foreignObject")));
  EXPECT_THAT(element->tryCast<SVGGraphicsElement>(), Ne(std::nullopt));
  EXPECT_THAT(element->tryCast<SVGForeignObjectElement>(), Ne(std::nullopt));
}

TEST(SVGForeignObjectElementTests, Defaults) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGForeignObjectElement>("<foreignObject />"),
              ForeignObjectHas(AllOf(XEq(0.0, Lengthd::Unit::None),  //
                                     YEq(0.0, Lengthd::Unit::None),  //
                                     WidthIsAuto(),                  //
                                     HeightIsAuto())));
}

TEST(SVGForeignObjectElementTests, ParseAttributes) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGForeignObjectElement>(
                  R"(<foreignObject x="10" y="20" width="100" height="50" />)"),
              ForeignObjectHas(AllOf(XEq(10.0, Lengthd::Unit::None),       //
                                     YEq(20.0, Lengthd::Unit::None),       //
                                     WidthEq(100.0, Lengthd::Unit::None),  //
                                     HeightEq(50.0, Lengthd::Unit::None))));
}

TEST(SVGForeignObjectElementTests, ParseUnitsAndPercentages) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGForeignObjectElement>(
                  R"(<foreignObject x="5px" y="2em" width="50%" height="1cm" />)"),
              ForeignObjectHas(AllOf(XEq(5.0, Lengthd::Unit::Px),            //
                                     YEq(2.0, Lengthd::Unit::Em),            //
                                     WidthEq(50.0, Lengthd::Unit::Percent),  //
                                     HeightEq(1.0, Lengthd::Unit::Cm))));
}

TEST(SVGForeignObjectElementTests, Setters) {
  auto element = instantiateSubtreeElementAs<SVGForeignObjectElement>(
      R"(<foreignObject x="1" y="2" width="3" height="4" />)");

  element->setX(Lengthd(10.0, Lengthd::Unit::Px));
  element->setY(Lengthd(20.0, Lengthd::Unit::Percent));
  element->setWidth(Lengthd(30.0, Lengthd::Unit::None));
  element->setHeight(std::nullopt);

  EXPECT_THAT(element, ForeignObjectHas(AllOf(XEq(10.0, Lengthd::Unit::Px),        //
                                              YEq(20.0, Lengthd::Unit::Percent),   //
                                              WidthEq(30.0, Lengthd::Unit::None),  //
                                              HeightIsAuto())));
}

TEST(SVGForeignObjectElementTests, CreateViaDocument) {
  SVGDocument document;
  SVGForeignObjectElement element = SVGForeignObjectElement::Create(document);

  EXPECT_THAT(element.type(), Eq(ElementType::ForeignObject));
  EXPECT_THAT(element.width(), Eq(std::nullopt));

  element.setWidth(Lengthd(100.0, Lengthd::Unit::None));
  element.setHeight(Lengthd(50.0, Lengthd::Unit::None));
  EXPECT_THAT(element.width(), Optional(LengthIs(100.0, Lengthd::Unit::None)));
  EXPECT_THAT(element.height(), Optional(LengthIs(50.0, Lengthd::Unit::None)));
}

TEST(SVGForeignObjectElementTests, ChildrenAreRetained) {
  auto element = instantiateSubtreeElementAs<SVGForeignObjectElement>(
      R"(<foreignObject width="10" height="10">)"
      R"(<p xmlns="http://www.w3.org/1999/xhtml">Text</p>)"
      R"(<rect width="4" height="4"/>)"
      R"(</foreignObject>)");

  EXPECT_THAT(ChildTypes(element.element), ElementsAre(ElementType::Unknown, ElementType::Rect));
  ASSERT_THAT(element->firstChild(), Ne(std::nullopt));
  EXPECT_THAT(element->firstChild()->tagName(), Eq(xml::XMLQualifiedNameRef("p")));
}

TEST(SVGForeignObjectElementTests, ForeignContentDoesNotWarn) {
  ParseWarningSink warnings;
  auto result =
      parser::SVGParser::ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg">)"
                                  R"(<foreignObject width="10" height="10">)"
                                  R"(<div xmlns="http://www.w3.org/1999/xhtml"><p>Text</p></div>)"
                                  R"(</foreignObject></svg>)",
                                  warnings);
  ASSERT_THAT(result, NoParseError());

  std::vector<std::string> messages;
  for (const ParseDiagnostic& warning : warnings.warnings()) {
    messages.emplace_back(warning.reason);
  }
  EXPECT_THAT(messages, IsEmpty());
}

TEST(SVGForeignObjectElementTests, ForeignContentOutsideForeignObjectStillWarns) {
  ParseWarningSink warnings;
  auto result =
      parser::SVGParser::ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg">)"
                                  R"(<g><div xmlns="http://www.w3.org/1999/xhtml"/></g></svg>)",
                                  warnings);
  ASSERT_THAT(result, NoParseError());

  std::vector<std::string> messages;
  for (const ParseDiagnostic& warning : warnings.warnings()) {
    messages.emplace_back(warning.reason);
  }
  EXPECT_THAT(messages,
              ElementsAre(testing::HasSubstr("Retaining element <div> with an unsupported "
                                             "namespace")));
}

TEST(SVGForeignObjectElementTests, WithoutContentOnlyBoundingBoxHitTestingHits) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
           <foreignObject id="painted" x="10" y="10" width="20" height="10"/>
           <foreignObject id="box" x="10" y="30" width="20" height="10"
                          pointer-events="bounding-box"/>
         </svg>)",
      warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  auto box = document.querySelector("#box")->cast<SVGForeignObjectElement>();
  DonnerController controller(document);
  EXPECT_THAT(controller.findIntersecting(Vector2d(15, 15)), Eq(std::nullopt))
      << "an element that paints nothing is not hit by the default pointer-events";
  EXPECT_THAT(controller.findIntersecting(Vector2d(15, 35)), Optional(Eq(box)))
      << "pointer-events: bounding-box hits its rectangle";
  EXPECT_THAT(controller.findIntersecting(Vector2d(35, 35)), Eq(std::nullopt));
}

/// A 2x2 opaque white straight-alpha frame.
RendererImage WhiteFrame() {
  RendererBitmap bitmap;
  bitmap.dimensions = Vector2i(2, 2);
  bitmap.rowBytes = 8;
  bitmap.alphaType = AlphaType::Unpremultiplied;
  bitmap.pixels.assign(16, 255);
  return RendererImage(std::move(bitmap));
}

TEST(SVGForeignObjectElementTests, RenderTargetBinding) {
  SVGDocument document;
  auto element = SVGForeignObjectElement::Create(document);
  EXPECT_THAT(element.hasRenderTarget(), Eq(false));
  EXPECT_THAT(element.setRenderTarget(WhiteFrame()), Eq(true));
  EXPECT_THAT(element.hasRenderTarget(), Eq(true));
  element.clearRenderTarget();
  EXPECT_THAT(element.hasRenderTarget(), Eq(false));
}

TEST(SVGForeignObjectElementTests, HitTestingUsesRectangleOnceAFrameIsBound) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
           <foreignObject id="fo" x="10" y="10" width="20" height="10"/>
           <foreignObject id="ignored" x="40" y="40" width="20" height="10"
                          pointer-events="none"/>
         </svg>)",
      warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  auto element = document.querySelector("#fo")->cast<SVGForeignObjectElement>();
  auto ignored = document.querySelector("#ignored")->cast<SVGForeignObjectElement>();
  DonnerController controller(document);
  EXPECT_THAT(controller.findIntersecting(Vector2d(15, 15)), Eq(std::nullopt))
      << "an element without content is not hit";

  ASSERT_THAT(element.setRenderTarget(WhiteFrame()), Eq(true));
  ASSERT_THAT(ignored.setRenderTarget(WhiteFrame()), Eq(true));
  EXPECT_THAT(controller.findIntersecting(Vector2d(15, 15)), Optional(Eq(element)));
  EXPECT_THAT(controller.findIntersecting(Vector2d(29, 19)), Optional(Eq(element)));
  EXPECT_THAT(controller.findIntersecting(Vector2d(31, 15)), Eq(std::nullopt));
  EXPECT_THAT(controller.findIntersecting(Vector2d(45, 45)), Eq(std::nullopt))
      << "pointer-events: none still opts out";

  element.clearRenderTarget();
  EXPECT_THAT(controller.findIntersecting(Vector2d(15, 15)), Eq(std::nullopt));
}

}  // namespace

/// Computed geometry applies stylesheet geometry properties over the attributes.
TEST(SVGForeignObjectElementTests, ComputedGeometryAppliesCss) {
  SVGDocument document = instantiateSubtree(R"(
    <style>#f { y: 2px; width: 7px }</style>
    <foreignObject id="f" x="1" y="9" width="3" height="4" />)");
  const auto element = document.querySelector("#f")->cast<SVGForeignObjectElement>();
  EXPECT_THAT(element.computedX(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(element.computedY(), LengthIs(2.0, Lengthd::Unit::Px));
  EXPECT_THAT(element.computedWidth(), Optional(LengthIs(7.0, Lengthd::Unit::Px)));
  EXPECT_THAT(element.computedHeight(), Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(element.y(), LengthIs(9.0, Lengthd::Unit::None));
  EXPECT_THAT(element.width(), Optional(LengthIs(3.0, Lengthd::Unit::None)));
}

/// CSS `width: auto` and `height: auto` on `foreignObject` resolve to `auto` (`std::nullopt`),
/// collapsing that dimension to zero in layout so bounding-box hit-testing does not match.
TEST(SVGForeignObjectElementTests, CssAutoMatchesInitialAndZerosHitTestBox) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <style>
        foreignObject { width: 20px; }
        #sheetAuto { width: AUTO; }
      </style>
      <foreignObject id="inlineAuto" x="10" y="10" width="10" height="12"
                     style="width: auto" pointer-events="bounding-box" />
      <foreignObject id="sheetAuto" x="10" y="30" height="12"
                     pointer-events="bounding-box" />
    </svg>)svg",
                                            warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();

  const auto inlineAuto = document.querySelector("#inlineAuto")->cast<SVGForeignObjectElement>();
  EXPECT_THAT(inlineAuto.width(), Optional(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_THAT(inlineAuto.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(inlineAuto.computedHeight(), Optional(LengthIs(12.0, Lengthd::Unit::None)));

  const auto sheetAuto = document.querySelector("#sheetAuto")->cast<SVGForeignObjectElement>();
  EXPECT_THAT(sheetAuto.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(sheetAuto.computedHeight(), Optional(LengthIs(12.0, Lengthd::Unit::None)));

  DonnerController controller(document);
  EXPECT_THAT(controller.findIntersecting(Vector2d(15, 15)), Eq(std::nullopt));
  EXPECT_THAT(controller.findIntersecting(Vector2d(15, 35)), Eq(std::nullopt));
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
}

/// XML `width="auto"` and `height="auto"` are valid on `<foreignObject>`, in markup and in live
/// edits.
TEST(SVGForeignObjectElementTests, XmlWidthAndHeightAcceptAuto) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
        <foreignObject width="auto" height="AUTO" />
      </svg>)svg",
      warnings);
  ASSERT_THAT(parsed, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());

  auto valid = instantiateSubtreeElementAs<SVGForeignObjectElement>(
      R"(<foreignObject width="50" height="60" />)");
  EXPECT_THAT(valid->trySetPresentationAttribute("width", "auto"), ParseResultIs(true));
  valid->setAttribute("height", "AUTO");
  EXPECT_THAT(valid->width(), Eq(std::nullopt));
  EXPECT_THAT(valid->height(), Eq(std::nullopt));
  EXPECT_THAT(valid->computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(valid->computedHeight(), Eq(std::nullopt));
}

/// CSS Values 4 section 10.12: a negative `calc()` size is clamped to zero, in CSS as in an
/// attribute.
TEST(SVGForeignObjectElementTests, NegativeCalcSizeIsZero) {
  const auto isZero = Optional(testing::Field("value", &Lengthd::value, 0.0));
  for (const std::string_view attributes : {
           R"svg(style="width: calc(-5px); height: calc(5px - 10px)")svg",
           R"svg(width="calc(-5px)" height="calc(5px - 10px)")svg",
       }) {
    SCOPED_TRACE(attributes);
    auto element = instantiateSubtreeElementAs<SVGForeignObjectElement>(
        "<foreignObject " + std::string(attributes) + " />");
    EXPECT_THAT(element->computedWidth(), isZero);
    EXPECT_THAT(element->computedHeight(), isZero);
  }
}

}  // namespace donner::svg
