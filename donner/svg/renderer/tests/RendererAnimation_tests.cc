#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGClipPathElement.h"
#include "donner/svg/SVGFEGaussianBlurElement.h"
#include "donner/svg/SVGFEOffsetElement.h"
#include "donner/svg/SVGFilterElement.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGLineElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGMarkerElement.h"
#include "donner/svg/SVGMaskElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGPolylineElement.h"
#include "donner/svg/SVGRadialGradientElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGStopElement.h"
#include "donner/svg/SVGSymbolElement.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGTextPathElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/SVGViewElement.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/SymbolComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/LinearGradientComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/paint/RadialGradientComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/PolyComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/AnimationPresentation.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/tests/ParserTestUtils.h"

/// @file
/// Time-sampled golden render checks for the initial SMIL animation subset. Each test renders a
/// small SVG at fixed document times and compares the result against a hand-verifiable ASCII golden
/// (black fill renders as '@', background as '.'). Covers before/mid/after phases, freeze vs remove
/// fill, remove revert across time samples of one live document, transform animation, and
/// repeatCount.

namespace donner::svg {
namespace {

/// A 2x2 image in one color.
constexpr std::string_view kTinyPngDataUrl =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR42mP4z8DwH4QZYAwAR8oH+"
    "Rq28akAAAAASUVORK5CYII=";

/// An animated element, and one without animation that is drawn the same at \ref time.
struct AnimatedAutoCase {
  std::string name;
  std::string animated;
  std::string expected;
  double time = 1.0;

  friend std::ostream& operator<<(std::ostream& os, const AnimatedAutoCase& item) {
    return os << item.name;
  }
};

class RendererAnimatedAuto : public testing::TestWithParam<AnimatedAutoCase> {};

std::string AnimatedAutoCaseName(const testing::TestParamInfo<AnimatedAutoCase>& info) {
  return info.param.name;
}

/// Parse an animated fragment through the default parser on a 16x16 canvas.
SVGDocument parseAnimated(std::string_view fragment) {
  parser::SVGParser::Options options;
  return instantiateSubtree(fragment, options, Vector2i(16, 16));
}

/// A `<set>` of \p attributeName to \p value on the parent element for the first two seconds.
std::string SetTo(std::string_view attributeName, std::string_view value) {
  return "<set attributeName='" + std::string(attributeName) + "' to='" + std::string(value) +
         "' dur='2s'/>";
}

/// The component \p T of the element \p id, or an empty one if the element does not have it.
template <typename T>
T ElementComponent(SVGDocument& document, std::string_view id) {
  const T* component = document.querySelector("#" + std::string(id))->entityHandle().try_get<T>();
  return component ? *component : T{};
}

/// \p keyword between two CSS comments.
std::string WithComments(std::string_view keyword) {
  return "/* a */ " + std::string(keyword) + "/**/";
}

/// \p keyword with its first letter written as a CSS escape.
std::string WithEscape(std::string_view keyword) {
  std::ostringstream result;
  result << '\\' << std::hex << static_cast<int>(keyword.front()) << ' ' << keyword.substr(1);
  return result.str();
}

}  // namespace

TEST(RendererAnimation, AnimatedKeywordsAcceptCssTokens) {
  using namespace components;
  for (const auto spell : {&WithComments, &WithEscape}) {
    SCOPED_TRACE(spell("userSpaceOnUse"));
    const auto set = [&](std::string_view name, std::string_view keyword) {
      return SetTo(name, spell(keyword));
    };
    auto document = parseAnimated(
        "<linearGradient id='gradient'>" + set("gradientUnits", "userSpaceOnUse") +
        set("spreadMethod", "reflect") + "</linearGradient><pattern id='pattern'>" +
        set("patternUnits", "userSpaceOnUse") + set("patternContentUnits", "objectBoundingBox") +
        "</pattern><mask id='mask'>" + set("maskUnits", "userSpaceOnUse") +
        set("maskContentUnits", "objectBoundingBox") + "</mask><filter id='filter'>" +
        set("filterUnits", "userSpaceOnUse") + set("primitiveUnits", "objectBoundingBox") +
        "</filter><clipPath id='clip'>" + set("clipPathUnits", "objectBoundingBox") +
        "</clipPath><marker id='marker'>" + set("markerUnits", "userSpaceOnUse") +
        set("orient", "auto-start-reverse") + "</marker><path id='path' d='M0 9H16'/>" +
        "<text id='text'>" + set("lengthAdjust", "spacingAndGlyphs") +
        "a<textPath id='textPath' href='#path'>" + set("side", "right") + set("method", "stretch") +
        set("spacing", "auto") + "b</textPath></text>");
    document.setTime(1);
    (void)RendererTestUtils::renderToAsciiImage(document);

    const auto gradient = ElementComponent<AnimatedGradientComponent>(document, "gradient");
    EXPECT_THAT(gradient.gradientUnits, testing::Optional(GradientUnits::UserSpaceOnUse));
    EXPECT_THAT(gradient.spreadMethod, testing::Optional(GradientSpreadMethod::Reflect));
    const auto pattern = ElementComponent<AnimatedPatternComponent>(document, "pattern");
    EXPECT_THAT(pattern.patternUnits, testing::Optional(PatternUnits::UserSpaceOnUse));
    EXPECT_THAT(pattern.patternContentUnits,
                testing::Optional(PatternContentUnits::ObjectBoundingBox));
    const auto mask = ElementComponent<AnimatedMaskComponent>(document, "mask");
    EXPECT_THAT(mask.maskUnits, testing::Optional(MaskUnits::UserSpaceOnUse));
    EXPECT_THAT(mask.maskContentUnits, testing::Optional(MaskContentUnits::ObjectBoundingBox));
    const auto filter = ElementComponent<AnimatedFilterComponent>(document, "filter");
    EXPECT_THAT(filter.filterUnits, testing::Optional(FilterUnits::UserSpaceOnUse));
    EXPECT_THAT(filter.primitiveUnits, testing::Optional(PrimitiveUnits::ObjectBoundingBox));
    EXPECT_EQ(ElementComponent<AnimatedClipPathComponent>(document, "clip").clipPathUnits,
              ClipPathUnits::ObjectBoundingBox);
    const auto marker = ElementComponent<AnimatedMarkerComponent>(document, "marker");
    EXPECT_THAT(marker.markerUnits, testing::Optional(MarkerUnits::UserSpaceOnUse));
    EXPECT_THAT(marker.orient, testing::Optional(MarkerOrient::AutoStartReverse()));
    EXPECT_THAT(ElementComponent<AnimatedTextComponent>(document, "text").lengthAdjust,
                testing::Optional(LengthAdjust::SpacingAndGlyphs));
    const auto textPath = ElementComponent<TextPathComponent>(document, "textPath");
    EXPECT_EQ(textPath.side, TextPathSide::Right);
    EXPECT_EQ(textPath.method, TextPathMethod::Stretch);
    EXPECT_EQ(textPath.spacing, TextPathSpacing::Auto);
  }
}

TEST(RendererAnimation, AnimatedNumbersAcceptMathFunctions) {
  using namespace components;
  using testing::Field;
  using testing::Pointee;
  auto document = parseAnimated(
      "<linearGradient><stop id='stop'>" + SetTo("offset", "calc(20% + 30%)") +
      "</stop></linearGradient><path id='path' d='M0 9H16'>" +
      SetTo("pathLength", "/**/calc(10 + 20)") + "</path><path id='negative' d='M0 9H16'>" +
      SetTo("pathLength", "-1") + "</path><polygon id='polygon' points='0 0'>" +
      SetTo("points", "0 0 calc(4 + 4) 0 8 8") + "</polygon><symbol id='symbol'>" +
      SetTo("viewBox", "0 0 calc(4 + 4) 9") + "</symbol>");
  document.setTime(1);
  (void)RendererTestUtils::renderToAsciiImage(document);
  const auto element = [&](std::string_view id) {
    return document.querySelector("#" + std::string(id))->entityHandle();
  };

  EXPECT_THAT(element("stop").try_get<AnimatedStopComponent>(),
              Pointee(Field(&AnimatedStopComponent::offset, testing::FloatEq(0.5f))));
  const auto* pathStyle = element("path").try_get<ComputedStyleComponent>();
  ASSERT_NE(pathStyle, nullptr);
  ASSERT_NE(pathStyle->properties(), nullptr);
  EXPECT_THAT(pathStyle->properties()->pathLength.get(),
              testing::Optional(LengthIs(30.0, Lengthd::Unit::Px)));
  const auto* negativeStyle = element("negative").try_get<ComputedStyleComponent>();
  ASSERT_NE(negativeStyle, nullptr);
  ASSERT_NE(negativeStyle->properties(), nullptr);
  EXPECT_THAT(negativeStyle->properties()->pathLength.get(), testing::Eq(std::nullopt));
  EXPECT_THAT(element("polygon").try_get<AnimatedPolyComponent>(),
              Pointee(Field(&AnimatedPolyComponent::points,
                            testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0), Vector2d(8, 8)))));
  EXPECT_THAT(element("symbol").try_get<AnimatedViewBoxComponent>(),
              Pointee(Field(&AnimatedViewBoxComponent::viewBox, Box2d({0, 0}, {8, 9}))));
}

/// An animated attribute that the element itself does not have, and markup that draws the same. The
/// members refer to string literals.
struct MissingAttributeCase {
  std::string_view name;      ///< Test name.
  std::string_view animated;  ///< Element with the id `e` and its animation.
  std::string_view expected;  ///< Markup without an animation.
  /// Attribute that `e` has at first and that is removed while the animation runs.
  std::string_view removed = {};
};

/// Print the name in test output.
void PrintTo(const MissingAttributeCase& test, std::ostream* os) {
  *os << test.name;
}

class AnimatedMissingAttribute : public testing::TestWithParam<MissingAttributeCase> {};

/// @test An animation applies to an attribute that is missing or gets removed.
TEST_P(AnimatedMissingAttribute, DrawsLikeTheAttribute) {
  const MissingAttributeCase& test = GetParam();
  auto document = parseAnimated(test.animated);
  if (!test.removed.empty()) {
    document.setTime(0.5);
    (void)RenderDocumentWithActiveBackend(document);
    document.querySelector("#e")->removeAttribute(test.removed);
  }
  document.setTime(1);
  auto expected = parseAnimated(test.expected);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                       RenderDocumentWithActiveBackend(expected), test.name,
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(
    RendererAnimation, AnimatedMissingAttribute,
    testing::Values(
        MissingAttributeCase{
            "PolygonSet",
            "<polygon id='e'><set attributeName='points' to='1 1 9 1 9 9'/></polygon>",
            "<polygon points='1 1 9 1 9 9'/>"},
        MissingAttributeCase{
            "PolygonAnimate",
            "<polygon id='e'><animate attributeName='points' dur='2s' from='1 1 7 1 7 7' to='1 1 "
            "11 1 11 11'/></polygon>",
            "<polygon points='1 1 9 1 9 9'/>"},
        MissingAttributeCase{
            "PolygonRemoved",
            "<polygon id='e' points='0 0 4 0 4 4'><set attributeName='points' to='1 1 9 1 9 "
            "9'/></polygon>",
            "<polygon points='1 1 9 1 9 9'/>", "points"},
        MissingAttributeCase{
            "PolylineSet",
            "<polyline id='e' fill='none' stroke='red'><set attributeName='points' to='1 1 9 1 9 "
            "9'/></polyline>",
            "<polyline fill='none' stroke='red' points='1 1 9 1 9 9'/>"},
        MissingAttributeCase{
            "PolylineAnimate",
            "<polyline id='e' fill='none' stroke='red'><animate attributeName='points' dur='2s' "
            "values='1 1 7 1 7 7;1 1 11 1 11 11'/></polyline>",
            "<polyline fill='none' stroke='red' points='1 1 9 1 9 9'/>"},
        MissingAttributeCase{
            "LineSet",
            "<line id='e' stroke='red' stroke-width='4'><set attributeName='x2' to='9'/><set "
            "attributeName='y1' to='4'/><set attributeName='y2' to='4'/></line>",
            "<line stroke='red' stroke-width='4' x2='9' y1='4' y2='4'/>"},
        MissingAttributeCase{"PathSet",
                             "<path id='e'><set attributeName='d' to='M1 1H9V9Z'/></path>",
                             "<path d='M1 1H9V9Z'/>"},
        MissingAttributeCase{
            "PathRemoved",
            "<path id='e' d='M0 0H4V4Z'><set attributeName='d' to='M1 1H9V9Z'/></path>",
            "<path d='M1 1H9V9Z'/>", "d"},
        MissingAttributeCase{"UseSet",
                             "<defs><rect id='r' width='8' height='8'/></defs><use id='e'><set "
                             "attributeName='href' to='#r'/></use>",
                             "<rect width='8' height='8'/>"},
        MissingAttributeCase{
            "UseRemoved",
            "<defs><rect id='r' width='8' height='8'/></defs><use id='e' href='#none'><set "
            "attributeName='href' to='#r'/></use>",
            "<rect width='8' height='8'/>", "href"},
        MissingAttributeCase{
            "ImageSet",
            "<image id='e' width='8' height='8'><set attributeName='href' "
            "to='data:image/svg+xml,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 width=%228%22 "
            "height=%228%22%3E%3Crect width=%228%22 height=%228%22/%3E%3C/svg%3E'/></image>",
            "<rect width='8' height='8'/>"},
        MissingAttributeCase{
            "SvgViewBoxSet",
            "<svg id='e' width='16' height='16'><set attributeName='viewBox' to='0 0 8 8'/><rect "
            "width='4' height='4'/></svg>",
            "<rect width='8' height='8'/>"},
        MissingAttributeCase{
            "SvgViewBoxRemoved",
            "<svg id='e' width='16' height='16' viewBox='0 0 32 32'><set attributeName='viewBox' "
            "to='0 0 8 8'/><rect width='4' height='4'/></svg>",
            "<rect width='8' height='8'/>", "viewBox"},
        MissingAttributeCase{
            "SymbolViewBoxSet",
            "<symbol id='e'><set attributeName='viewBox' to='0 0 8 8'/><rect width='4' "
            "height='4'/></symbol><use href='#e' width='16' height='16'/>",
            "<rect width='8' height='8'/>"}),
    [](const testing::TestParamInfo<MissingAttributeCase>& info) {
      return std::string(info.param.name);
    });

/// An animation of an attribute that a shape does not have, and how the animation ends.
struct EndedAnimationCase {
  std::string_view name;       ///< Test name.
  std::string_view shape;      ///< Name of the element.
  std::string_view attribute;  ///< Animated attribute.
  std::string_view value;      ///< Animated value.
  bool removeElement = false;  ///< Whether the `<set>` is removed while it runs.
};

/// Print the name in test output.
void PrintTo(const EndedAnimationCase& test, std::ostream* os) {
  *os << test.name;
}

class EndedAnimationOfMissingAttribute : public testing::TestWithParam<EndedAnimationCase> {
protected:
  /// The shape beside a rectangle in a group, with \p attributes and \p content.
  static SVGDocument Shape(const std::string& attributes, const std::string& content) {
    const std::string shape(GetParam().shape);
    return parseAnimated("<g id='group'><" + shape +
                         " id='shape' stroke='red' stroke-width='4' stroke-linecap='square' " +
                         attributes + ">" + content + "</" + shape +
                         "><rect x='4' y='5' width='6' height='7' fill='blue'/></g>");
  }

  /// The computed points or end points of the shape.
  static std::vector<Vector2d> ComputedPoints(SVGDocument& document) {
    const SVGElement shape = document.querySelector("#shape").value();
    if (shape.isa<SVGPolygonElement>()) {
      return shape.cast<SVGPolygonElement>().computedPoints();
    }
    if (shape.isa<SVGPolylineElement>()) {
      return shape.cast<SVGPolylineElement>().computedPoints();
    }
    const auto line = shape.cast<SVGLineElement>();
    return {Vector2d(line.computedX1().value, line.computedY1().value),
            Vector2d(line.computedX2().value, line.computedY2().value)};
  }

  /// Expects the picture, the box of the group and the computed geometry of \p expected.
  static void ExpectLike(SVGDocument& document, SVGDocument& expected, std::string_view phase) {
    SCOPED_TRACE(phase);
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                         RenderDocumentWithActiveBackend(expected), phase,
                                         editor::tests::PixelmatchIdentityParams());
    const auto box = [](SVGDocument& source) {
      return source.querySelector("#group")->cast<SVGGraphicsElement>().getBBox();
    };
    const auto spline = [](SVGDocument& source) {
      return source.querySelector("#shape")->cast<SVGGeometryElement>().computedSpline();
    };
    EXPECT_THAT(box(document), testing::Eq(box(expected)));
    EXPECT_THAT(spline(document), testing::Eq(spline(expected)));
    EXPECT_THAT(ComputedPoints(document), testing::ElementsAreArray(ComputedPoints(expected)));
  }
};

/// @test After the animation, the shape is again like one that never had the attribute.
TEST_P(EndedAnimationOfMissingAttribute, LeavesNothingBehind) {
  const EndedAnimationCase& test = GetParam();
  const std::string attribute(test.attribute);
  const std::string value(test.value);
  auto document = Shape("", "<set id='set' attributeName='" + attribute + "' to='" + value +
                                "' begin='1s' dur='1s'/>");
  auto without = Shape("", "");
  auto with = Shape(attribute + "='" + value + "'", "");

  document.setTime(0.5);
  ExpectLike(document, without, "before");
  document.setTime(1.5);
  ExpectLike(document, with, "during");
  if (test.removeElement) {
    document.querySelector("#set")->remove();
  } else {
    document.setTime(2.5);
  }
  ExpectLike(document, without, "after");
}

INSTANTIATE_TEST_SUITE_P(
    RendererAnimation, EndedAnimationOfMissingAttribute,
    testing::Values(
        EndedAnimationCase{"PolygonEnds", "polygon", "points", "1 1 14 1 14 9"},
        EndedAnimationCase{"PolygonSetRemoved", "polygon", "points", "1 1 14 1 14 9", true},
        EndedAnimationCase{"PolylineEnds", "polyline", "points", "1 1 14 1 14 9"},
        EndedAnimationCase{"PolylineSetRemoved", "polyline", "points", "1 1 14 1 14 9", true},
        EndedAnimationCase{"LineEnds", "line", "x2", "14"},
        EndedAnimationCase{"LineSetRemoved", "line", "x2", "14", true}),
    [](const testing::TestParamInfo<EndedAnimationCase>& info) {
      return std::string(info.param.name);
    });

/// @test Shapes without points draw nothing, not even a marker or a cap, and cause no warning.
TEST(RendererAnimation, ShapesWithoutPointsDrawNothing) {
  constexpr std::string_view kMarker =
      "<marker id='m' markerUnits='userSpaceOnUse' overflow='visible'>"
      "<rect width='8' height='8'/></marker>";
  constexpr std::string_view kStyle =
      " stroke='red' stroke-width='8' stroke-linecap='square' marker='url(#m)'/>";
  auto emptyDocument = parseAnimated("<g/>");
  const RendererBitmap empty = RenderDocumentWithActiveBackend(emptyDocument);
  for (std::string_view shape : {"<polygon", "<polyline", "<polygon points=''"}) {
    auto document = parseAnimated(std::string(kMarker) + std::string(shape) + std::string(kStyle));
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document), empty, shape,
                                         editor::tests::PixelmatchIdentityParams());
    ParseWarningSink warnings;
    RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
    EXPECT_THAT(warnings.warnings(), testing::IsEmpty()) << shape;
  }
}

/// @test A `<line>` without coordinates is a zero-length line at the origin. Square caps extend it
/// to a square.
TEST(RendererAnimation, LineWithoutCoordinatesDrawsItsCaps) {
  auto document = parseAnimated(
      "<g transform='translate(8 8)'><line stroke='red' stroke-width='8' "
      "stroke-linecap='square'/><line stroke='blue' stroke-width='8'/></g>");
  auto expected = parseAnimated("<rect x='4' y='4' width='8' height='8' fill='red'/>");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                       RenderDocumentWithActiveBackend(expected), "line caps",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimation, AnimatedLengthsAcceptCssTokens) {
  using namespace components;
  auto document = parseAnimated(
      "<linearGradient id='linear'>" + SetTo("x1", "/**/1") + SetTo("x2", "9\\px/**/") +
      SetTo("y1", "1/**/2") + SetTo("y2", "calc(3px + 5px)") + "<stop id='stop'>" +
      SetTo("offset", "/**/50%/**/") + "</stop></linearGradient><radialGradient id='radial'>" +
      SetTo("r", "7/* a */") + "</radialGradient><pattern id='pattern'>" + SetTo("width", "/**/6") +
      "</pattern><mask id='mask'>" + SetTo("x", "5/**/") + "</mask><symbol id='symbol'>" +
      SetTo("refX", "4/**/") + "</symbol>");
  document.setTime(1);
  (void)RendererTestUtils::renderToAsciiImage(document);

  const auto linear = ElementComponent<AnimatedLinearGradientComponent>(document, "linear");
  EXPECT_THAT(linear.x1, testing::Optional(LengthIs(1.0, Lengthd::Unit::None)));
  EXPECT_THAT(linear.x2, testing::Optional(LengthIs(9.0, Lengthd::Unit::Px)));
  EXPECT_THAT(linear.y1, testing::Eq(std::nullopt)) << "Two lengths are not one value";
  EXPECT_THAT(linear.y2, testing::Optional(LengthIs(8.0, Lengthd::Unit::Px)));
  EXPECT_THAT(ElementComponent<AnimatedStopComponent>(document, "stop").offset,
              testing::FloatEq(0.5f));
  EXPECT_THAT(ElementComponent<AnimatedRadialGradientComponent>(document, "radial").r,
              testing::Optional(LengthIs(7.0, Lengthd::Unit::None)));
  EXPECT_THAT(ElementComponent<AnimatedPatternComponent>(document, "pattern").width,
              testing::Optional(LengthIs(6.0, Lengthd::Unit::None)));
  EXPECT_THAT(ElementComponent<AnimatedMaskComponent>(document, "mask").x,
              testing::Optional(LengthIs(5.0, Lengthd::Unit::None)));
  EXPECT_THAT(ElementComponent<AnimatedSymbolComponent>(document, "symbol").refX,
              testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
}

TEST(RendererAnimation, AnimatedFilterValuesAcceptCssTokens) {
  using namespace components;
  using testing::ElementsAre;
  using testing::Optional;
  for (const auto spell : {&WithComments, &WithEscape}) {
    SCOPED_TRACE(spell("wrap"));
    const auto set = [&](std::string_view name, std::string_view keyword) {
      return SetTo(name, spell(keyword));
    };
    auto document =
        parseAnimated("<filter><feGaussianBlur id='blur'>" + set("edgeMode", "wrap") +
                      "</feGaussianBlur><feColorMatrix id='matrix'>" + set("type", "saturate") +
                      "</feColorMatrix><feComposite id='composite'>" + set("operator", "xor") +
                      "</feComposite><feBlend id='blend'>" + set("mode", "screen") +
                      "</feBlend><feConvolveMatrix id='convolve'>" + set("preserveAlpha", "true") +
                      "</feConvolveMatrix><feTurbulence id='turbulence'>" +
                      set("stitchTiles", "stitch") + "</feTurbulence><feDisplacementMap id='map'>" +
                      set("xChannelSelector", "G") + "</feDisplacementMap></filter>");
    document.setTime(1);
    (void)RendererTestUtils::renderToAsciiImage(document);

    EXPECT_THAT(ElementComponent<AnimatedFEGaussianBlurComponent>(document, "blur").edgeMode,
                Optional(FilterEdgeMode::Wrap));
    EXPECT_THAT(ElementComponent<AnimatedFEColorMatrixComponent>(document, "matrix").type,
                Optional(ColorMatrixType::Saturate));
    EXPECT_THAT(ElementComponent<AnimatedFECompositeComponent>(document, "composite").op,
                Optional(CompositeOperator::Xor));
    EXPECT_THAT(ElementComponent<AnimatedFEBlendComponent>(document, "blend").mode,
                Optional(MixBlendMode::Screen));
    EXPECT_THAT(
        ElementComponent<AnimatedFEConvolveMatrixComponent>(document, "convolve").preserveAlpha,
        Optional(true));
    EXPECT_THAT(ElementComponent<AnimatedFETurbulenceComponent>(document, "turbulence").stitchTiles,
                Optional(true));
    EXPECT_THAT(
        ElementComponent<AnimatedFEDisplacementMapComponent>(document, "map").xChannelSelector,
        Optional(FEDisplacementMapComponent::Channel::G));
  }

  auto document = parseAnimated(
      "<filter><feGaussianBlur id='blur'>" + SetTo("stdDeviation", "/**/1/**/2/**/") +
      "</feGaussianBlur><feOffset id='offset'>" + SetTo("dx", "/**/3") + SetTo("dy", "4/**/5") +
      "</feOffset><feColorMatrix id='matrix'>" + SetTo("values", "/**/6/* 1 */7/* open") +
      "</feColorMatrix><feMorphology id='morphology'>" + SetTo("radius", "8/**/ 9") +
      "</feMorphology><feTurbulence id='turbulence'>" + SetTo("numOctaves", "/**/3/**/") +
      "</feTurbulence></filter>");
  document.setTime(1);
  (void)RendererTestUtils::renderToAsciiImage(document);

  EXPECT_THAT(ElementComponent<AnimatedFEGaussianBlurComponent>(document, "blur").stdDeviation,
              Optional(Vector2d(1, 2)));
  const auto offset = ElementComponent<AnimatedFEOffsetComponent>(document, "offset");
  EXPECT_THAT(offset.dx, Optional(3.0));
  EXPECT_THAT(offset.dy, testing::Eq(std::nullopt)) << "Two numbers are not one value";
  EXPECT_THAT(ElementComponent<AnimatedFEColorMatrixComponent>(document, "matrix").values,
              Optional(ElementsAre(6.0, 7.0)));
  EXPECT_THAT(ElementComponent<AnimatedFEMorphologyComponent>(document, "morphology").radius,
              Optional(Vector2d(8, 9)));
  EXPECT_THAT(ElementComponent<AnimatedFETurbulenceComponent>(document, "turbulence").numOctaves,
              Optional(3));
}

/// @test The last value of an animation is passed on as it was written, so its reader must skip the
/// comments that the attribute accepts.
TEST(RendererAnimation, LastAnimatedNumberAcceptsComments) {
  using namespace components;
  using testing::Optional;
  for (const std::string_view last : {"/**/3", "3/**/", "3 /**/ "}) {
    SCOPED_TRACE(last);
    const auto animate = [&](std::string_view name) {
      return "<animate attributeName='" + std::string(name) + "' values='0;" + std::string(last) +
             "' dur='10s' fill='freeze'/>";
    };
    auto document = parseAnimated(
        "<path id='path' pathLength='7' stroke='black' stroke-width='4' stroke-dasharray='1' "
        "d='M1 8H15'>" +
        animate("pathLength") + "</path><filter><feOffset id='offset' dx='7'>" + animate("dx") +
        "</feOffset><feGaussianBlur id='blur' stdDeviation='7'>" + animate("stdDeviation") +
        "</feGaussianBlur></filter>");
    for (const auto& [time, expected] : {std::pair{5.0, 1.5}, std::pair{10.0, 3.0}}) {
      SCOPED_TRACE(time);
      document.setTime(time);
      (void)RendererTestUtils::renderToAsciiImage(document);
      const auto& pathStyle = ElementComponent<ComputedStyleComponent>(document, "path");
      ASSERT_NE(pathStyle.properties(), nullptr);
      EXPECT_THAT(pathStyle.properties()->pathLength.get(),
                  Optional(LengthIs(expected, Lengthd::Unit::Px)));
      EXPECT_THAT(ElementComponent<AnimatedFEOffsetComponent>(document, "offset").dx,
                  Optional(expected));
      EXPECT_THAT(ElementComponent<AnimatedFEGaussianBlurComponent>(document, "blur").stdDeviation,
                  Optional(Vector2d(expected, expected)));
    }
  }
}

/// @test The same text written in the attribute gives the same number.
TEST(RendererAnimation, AuthoredNumberAcceptsComments) {
  using namespace components;
  for (const std::string_view value : {"/**/3", "3/**/", "3 /**/ "}) {
    SCOPED_TRACE(value);
    const std::string quoted = "='" + std::string(value) + "'";
    auto document = parseAnimated(
        "<path id='path' d='M1 8H15' pathLength" + quoted + "/><filter><feOffset id='offset' dx" +
        quoted + "/><feGaussianBlur id='blur' stdDeviation" + quoted + "/></filter>");
    EXPECT_THAT(ElementComponent<PathLengthComponent>(document, "path").value, testing::Eq(3.0));
    EXPECT_THAT(ElementComponent<FEOffsetComponent>(document, "offset").dx, testing::Eq(3.0));
    const auto blur = ElementComponent<FEGaussianBlurComponent>(document, "blur");
    EXPECT_THAT((std::pair{blur.stdDeviationX, blur.stdDeviationY}), testing::Pair(3.0, 3.0));
  }
}

TEST(RendererAnimation, AnimatedLengthsAcceptEscapesInUnits) {
  using namespace components;
  for (const std::string& animation : {
           SetTo("NAME", "5\\px"),
           std::string("<animate attributeName='NAME' from='1\\px' to='/**/9\\70 x' dur='2s'/>"),
       }) {
    SCOPED_TRACE(animation);
    const auto animate = [&](std::string_view name) {
      std::string result = animation;
      return result.replace(result.find("NAME"), 4, name);
    };
    auto document = parseAnimated("<linearGradient id='linear'>" + animate("x2") +
                                  "</linearGradient><pattern id='pattern'>" + animate("width") +
                                  "</pattern><mask id='mask'>" + animate("x") +
                                  "</mask><filter id='filter'>" + animate("y") +
                                  "</filter><symbol id='symbol'>" + animate("refX") + "</symbol>");
    document.setTime(1);
    (void)RendererTestUtils::renderToAsciiImage(document);

    const auto fivePixels = testing::Optional(LengthIs(5.0, Lengthd::Unit::Px));
    EXPECT_THAT(ElementComponent<AnimatedLinearGradientComponent>(document, "linear").x2,
                fivePixels);
    EXPECT_THAT(ElementComponent<AnimatedPatternComponent>(document, "pattern").width, fivePixels);
    EXPECT_THAT(ElementComponent<AnimatedMaskComponent>(document, "mask").x, fivePixels);
    EXPECT_THAT(ElementComponent<AnimatedFilterComponent>(document, "filter").y, fivePixels);
    EXPECT_THAT(ElementComponent<AnimatedSymbolComponent>(document, "symbol").refX, fivePixels);
  }
}

TEST(RendererAnimation, AnimatedTextListsAcceptEscapesInUnits) {
  const auto draw = [](std::string_view attributes, const std::string& animations) {
    auto document = parseAnimated("<text y='12' font-size='10' " + std::string(attributes) + ">" +
                                  animations + "ll</text>");
    document.setTime(1);
    return RendererTestUtils::renderToAsciiImage(document).generated;
  };
  const std::string expected = draw("x='2px 9px' dy='-2px'", "");
  EXPECT_THAT(draw("x='0'", ""), testing::Ne(expected));
  EXPECT_THAT(draw("x='0'", SetTo("x", "2\\px,9\\px") + SetTo("dy", "-2\\px")),
              testing::Eq(expected));
}

TEST(RendererAnimation, AnimatedReferencePointKeywordsAcceptCssTokens) {
  using namespace components;
  for (const auto spell : {&WithComments, &WithEscape}) {
    SCOPED_TRACE(spell("center"));
    auto document = parseAnimated("<symbol id='a'>" + SetTo("refX", spell("center")) +
                                  SetTo("refY", spell("bottom")) + "</symbol><symbol id='b'>" +
                                  SetTo("refX", spell("right")) + SetTo("refY", spell("top")) +
                                  "</symbol><symbol id='c'>" + SetTo("refX", spell("left")) +
                                  SetTo("refY", spell("left")) + "</symbol>");
    document.setTime(1);
    (void)RendererTestUtils::renderToAsciiImage(document);

    const auto percent = [](double value) {
      return testing::Optional(LengthIs(value, Lengthd::Unit::Percent));
    };
    const auto a = ElementComponent<AnimatedSymbolComponent>(document, "a");
    EXPECT_THAT(a.refX, percent(50));
    EXPECT_THAT(a.refY, percent(100));
    const auto b = ElementComponent<AnimatedSymbolComponent>(document, "b");
    EXPECT_THAT(b.refX, percent(100));
    EXPECT_THAT(b.refY, percent(0));
    const auto c = ElementComponent<AnimatedSymbolComponent>(document, "c");
    EXPECT_THAT(c.refX, percent(0));
    EXPECT_THAT(c.refY, testing::Eq(std::nullopt)) << "refY has no keyword left";
  }
}

TEST(RendererAnimation, NumbersOutOfRangeAreIgnoredAsInTheAttribute) {
  using namespace components;
  using Numbers = std::vector<double>;
  const std::string animated =
      "<linearGradient><stop id='stop' offset='0.25'>$</stop>"
      "</linearGradient><filter><feGaussianBlur id='blur' "
      "stdDeviation='3'>%</feGaussianBlur><feComponentTransfer>"
      "<feFuncR id='func' type='table' tableValues='1 0'>&</feFuncR>"
      "</feComponentTransfer></filter>";
  const auto parse = [&](const std::string& animation) {
    std::string source = animated;
    for (const auto& [mark, name] : {std::pair{'$', "offset"}, std::pair{'%', "stdDeviation"},
                                     std::pair{'&', "tableValues"}}) {
      source.replace(source.find(mark), 1,
                     animation + " attributeName='" + name + "' dur='10s' fill='freeze'/>");
    }
    return parseAnimated(source);
  };

  for (const std::string animation :
       {"<animate values='0;1e400'", "<animate values='1e400;0'", "<animate values='0;1e400;1'",
        "<animate values='0;-1e400'", "<animate from='0' to='1e400'", "<animate by='1e400'",
        "<animate values='0 0;1 1e400'", "<set to='1e400'"}) {
    SCOPED_TRACE(animation);
    auto document = parse(animation);
    for (const double time : {0.0, 2.0, 5.0, 9.0, 10.0, 20.0}) {
      SCOPED_TRACE(time);
      document.setTime(time);
      (void)RendererTestUtils::renderToAsciiImage(document);
      EXPECT_FALSE(document.querySelector("#stop")->entityHandle().all_of<AnimatedStopComponent>());
      EXPECT_THAT(ElementComponent<AnimatedFEGaussianBlurComponent>(document, "blur").stdDeviation,
                  testing::Eq(std::nullopt));
      EXPECT_THAT(ElementComponent<AnimatedFEFuncComponent>(document, "func").tableValues,
                  testing::Eq(std::nullopt));
    }
  }

  auto inRange = parse("<animate values='0;1e308'");
  inRange.setTime(20);
  (void)RendererTestUtils::renderToAsciiImage(inRange);
  EXPECT_EQ(ElementComponent<AnimatedStopComponent>(inRange, "stop").offset, 1.0f);
  EXPECT_THAT(ElementComponent<AnimatedFEGaussianBlurComponent>(inRange, "blur").stdDeviation,
              testing::Optional(Vector2d(1e308, 1e308)));
  EXPECT_THAT(ElementComponent<AnimatedFEFuncComponent>(inRange, "func").tableValues,
              testing::Optional(Numbers{1e308}));

  auto authored = parseAnimated(
      "<linearGradient><stop id='stop' offset='1e400'/></linearGradient><filter>"
      "<feGaussianBlur id='blur' stdDeviation='1e400'/><feComponentTransfer><feFuncR id='func' "
      "type='table' tableValues='0 1e400'/></feComponentTransfer></filter>");
  EXPECT_EQ(ElementComponent<StopComponent>(authored, "stop").properties.offset, 0.0f);
  const auto blur = ElementComponent<FEGaussianBlurComponent>(authored, "blur");
  EXPECT_THAT(Vector2d(blur.stdDeviationX, blur.stdDeviationY), testing::Eq(Vector2d()));
  EXPECT_THAT(authored.querySelector("#func")->entityHandle().get<FEFuncComponent>().tableValues,
              testing::IsEmpty());
}

TEST(RendererAnimation, LengthsOutOfRangeAreClampedAsInTheAttribute) {
  using namespace components;
  constexpr double kMax = std::numeric_limits<double>::max();
  const auto largest = testing::Optional(LengthIs(kMax, Lengthd::Unit::None));
  const auto x2At = [](SVGDocument& document, double time) {
    document.setTime(time);
    (void)RendererTestUtils::renderToAsciiImage(document);
    return ElementComponent<AnimatedLinearGradientComponent>(document, "a").x2;
  };
  const auto parse = [](const std::string& animation) {
    return parseAnimated("<linearGradient id='a' x2='7'>" + animation +
                         " attributeName='x2' dur='10s' fill='freeze'/></linearGradient>"
                         "<rect width='16' height='16' fill='url(#a)'/>");
  };

  auto animated = parse("<animate values='0;1e400'");
  EXPECT_THAT(x2At(animated, 0), testing::Optional(LengthIs(0, Lengthd::Unit::None)));
  EXPECT_THAT(x2At(animated, 5),
              testing::Optional(LengthIs(testing::DoubleEq(kMax / 2), Lengthd::Unit::None)));
  EXPECT_THAT(x2At(animated, 10), largest);
  EXPECT_THAT(x2At(animated, 20), largest);
  auto set = parse("<set to='1e400'");
  EXPECT_THAT(x2At(set, 5), largest);
  EXPECT_THAT(x2At(set, 20), largest);

  auto authored = parseAnimated(
      "<linearGradient id='a' x2='1e400'/><rect width='16' height='16' fill='url(#a)'/>"
      "<svg id='b' width='1e400' height='9'><rect width='9' height='9'/></svg>");
  (void)RendererTestUtils::renderToAsciiImage(authored);
  EXPECT_THAT(authored.querySelector("#a")->cast<SVGLinearGradientElement>().x2(), largest);
  EXPECT_THAT(authored.querySelector("#b")->cast<SVGSVGElement>().width(), largest);
}

TEST(RendererAnimation, MotionRetainsSmallOffsetsOnLargeCoordinates) {
  auto document = parseAnimated(
      "<rect width='4' height='4' transform='translate(-1000000000000)'>"
      "<animateMotion path='M1000000000002 0H1000000000010' dur='2s' fill='freeze'/>"
      "</rect>");
  for (const auto& [time, x] :
       {std::pair{0.0, 2}, std::pair{1.0, 6}, std::pair{3.0, 10}, std::pair{0.5, 4}}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    auto expected = parseAnimated("<rect x='" + std::to_string(x) + "' width='4' height='4'/>");
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                         RenderDocumentWithActiveBackend(expected),
                                         "motion-coordinate-precision-" + std::to_string(time),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimation, GeometryGrowFreeze) {
  // <animate> on rect width from 4 to 12 over 2s, frozen after.
  SVGDocument document = parseAnimated(R"(
    <rect x="0" y="0" width="4" height="16" fill="black">
      <animate attributeName="width" from="4" to="12" begin="0s" dur="2s" fill="freeze" />
    </rect>
  )");

  // t=0 (before/start): width = 4.
  document.setTime(0.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));

  // t=1 (mid, 50%): width = 8.
  document.setTime(1.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    )"));

  // t=3 (after, frozen): width = 12.
  document.setTime(3.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    )"));
}

TEST(RendererAnimation, GeometryRemoveReverts) {
  // Default fill="remove": after the active interval the width reverts to its base (4). Rendering
  // the same live document at t=1 (active) then t=3 (after) exercises the base-component
  // backup/restore path.
  SVGDocument document = parseAnimated(R"(
    <rect x="0" y="0" width="4" height="16" fill="black">
      <animate attributeName="width" from="4" to="12" begin="0s" dur="2s" />
    </rect>
  )");

  // t=1 (active, 50%): width = 8.
  document.setTime(1.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    )"));

  // t=3 (after, remove): reverts to base width = 4.
  document.setTime(3.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));
}

TEST(RendererAnimation, TransformTranslateFreeze) {
  // <animateTransform> translate from 0 to 8 over 2s, frozen after. A 4-wide bar slides right.
  SVGDocument document = parseAnimated(R"(
    <rect x="0" y="0" width="4" height="16" fill="black">
      <animateTransform attributeName="transform" type="translate"
                        from="0 0" to="8 0" begin="0s" dur="2s" fill="freeze" />
    </rect>
  )");

  // t=0: translate(0) -> columns 0-3.
  document.setTime(0.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));

  // t=1 (mid): translate(4) -> columns 4-7.
  document.setTime(1.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    )"));

  // t=3 (after, frozen): translate(8) -> columns 8-11.
  document.setTime(3.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    )"));
}

TEST(RendererAnimation, RepeatCount) {
  // width 0->16 over 2s, repeated twice. The frame at t=0.5 (iteration 0, 25%) and t=2.5
  // (iteration 1, 25%) must be identical (width = 4), demonstrating the repeat.
  SVGDocument document = parseAnimated(R"(
    <rect x="0" y="0" width="0" height="16" fill="black">
      <animate attributeName="width" from="0" to="16" begin="0s" dur="2s"
               repeatCount="2" fill="freeze" />
    </rect>
  )");

  // t=0.5: iteration 0, 25% -> width = 4.
  document.setTime(0.5);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));

  // t=2.5: iteration 1, 25% -> width = 4 again (repeat).
  document.setTime(2.5);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));

  // t=5: after active duration (4s), frozen at final width = 16.
  document.setTime(5.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    )"));
}

TEST(RendererAnimation, AnimatedGroupFillIsInheritedAndReverts) {
  auto document = parseAnimated(R"svg(
    <g fill="white"><set attributeName="fill" to="black" begin="1s" dur="1s"/>
      <rect width="16" height="16"/></g>)svg");
  document.setTime(1.5);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith(std::string(16, '@')));
  document.setTime(3);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith(std::string(16, '.')));
}

TEST(RendererAnimation, AnimatedOpacityOverridesStyleButRespectsImportant) {
  auto document = parseAnimated(R"svg(
    <rect width="16" height="16" fill="black" style="opacity:1">
      <animate attributeName="opacity" from="0" to="0" dur="2s"/>
    </rect>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith(std::string(16, '.')));
  auto important = parseAnimated(R"svg(
    <rect width="16" height="16" fill="black" style="opacity:1!important">
      <animate attributeName="opacity" from="0" to="0" dur="2s"/>
    </rect>)svg");
  important.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(important).generated,
              testing::StartsWith(std::string(16, '@')));
}

TEST(RendererAnimation, AuthoredGeometryChangeSurvivesAnimationRemoval) {
  auto document = parseAnimated(R"svg(
    <rect id="r" width="4" height="16" fill="black">
      <animate attributeName="width" from="4" to="8" dur="1s"/>
    </rect>)svg");
  document.setTime(0.5);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@.........."));
  auto rect = document.querySelector("#r");
  ASSERT_THAT(rect, testing::Ne(std::nullopt));
  rect->setAttribute("width", "12");
  document.setTime(2);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@@@@@...."));
}

TEST(RendererAnimation, PolygonPointAnimationRendersAndReverts) {
  auto document = parseAnimated(R"svg(
    <polygon points="0 0 4 0 4 16 0 16" fill="black">
      <animate attributeName="points" from="0 0 4 0 4 16 0 16" to="0 0 12 0 12 16 0 16" dur="2s"/>
    </polygon>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@........"));
  document.setTime(3);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@............"));
}

TEST(RendererAnimation, AnimatedPointsAcceptComments) {
  auto document = parseAnimated(R"svg(
    <polygon points="0 0 4 0 4 16 0 16" fill="black">
      <set attributeName="points" to="0/**/0 8 0 8 16 0 16/**/" dur="2s"/>
    </polygon>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@........"));
}

TEST(RendererAnimation, AnimatedViewBoxAcceptsComments) {
  auto document = parseAnimated(R"svg(
    <svg width="16" height="16" viewBox="0 0 16 16" preserveAspectRatio="none">
      <set attributeName="viewBox" to="/**/0 0/**/32 16/**/" dur="2s"/>
      <rect width="16" height="16" fill="black"/>
    </svg>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@........"));
}

TEST(RendererAnimation, AnimatedPreserveAspectRatioAcceptsComments) {
  auto document = parseAnimated(R"svg(
    <svg width="16" height="16" viewBox="0 0 8 16">
      <set attributeName="preserveAspectRatio" to="none/**/" dur="2s"/>
      <rect width="8" height="16" fill="black"/>
    </svg>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@@@@@@@@@"));
}

TEST(RendererAnimation, SecureStaticDoesNotEvaluateAnimation) {
  parser::SVGParser::Options options;
  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureStatic;
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
      <rect width="16" height="16" fill="black"><set attributeName="fill" to="white"/></rect>
    </svg>)svg",
                                            warnings, options, std::move(settings));
  ASSERT_THAT(parsed, NoParseError());
  parsed.result().setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(parsed.result()).generated,
              testing::StartsWith(std::string(16, '@')));
  EXPECT_THAT(parsed.result().animationEvents(-1, 2).events, testing::IsEmpty());
}

TEST(RendererAnimation, LinearRgbColorInterpolationUsesLinearLight) {
  auto document = parseAnimated(R"svg(
    <rect width="16" height="16" color-interpolation="linearRGB">
      <animate attributeName="fill" from="black" to="white" dur="2s"/>
    </rect>)svg");
  document.setTime(1);
  const auto bitmap = RenderDocumentWithActiveBackend(document);
  EXPECT_THAT(test::PixelAt(bitmap, 8, 8), test::Rgba(188, 188, 188, 255));
}

TEST(RendererAnimation, ToOnlyGeometryUsesStylesheetUnderlyingValue) {
  auto document = parseAnimated(R"svg(
    <style>rect { width: 4px; }</style>
    <rect width="2" height="16" fill="black">
      <animate attributeName="width" to="12" dur="2s"/>
    </rect>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@........"));
}

TEST(RendererAnimation, FilterOffsetAnimationRendersAndRestores) {
  auto document = parseAnimated(R"svg(
    <defs><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <feOffset dx="0"><animate attributeName="dx" from="0" to="8" dur="2s"/></feOffset>
    </filter></defs><rect width="4" height="16" fill="black" filter="url(#f)"/>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("....@@@@........"));
  document.setTime(3);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@............"));
}

TEST(RendererAnimation, GradientGeometryMatchesIndependentStaticGradient) {
  auto document = parseAnimated(R"svg(
    <defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="8">
      <animate attributeName="x2" from="8" to="24" dur="2s"/>
      <stop stop-color="black"/><stop offset="1" stop-color="white"/>
    </linearGradient></defs><rect width="16" height="16" fill="url(#g)"/>)svg");
  auto expected = parseAnimated(R"svg(
    <defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="16">
      <stop stop-color="black"/><stop offset="1" stop-color="white"/>
    </linearGradient></defs><rect width="16" height="16" fill="url(#g)"/>)svg");
  document.setTime(1);
  EXPECT_EQ(RendererTestUtils::renderToAsciiImage(document).generated,
            RendererTestUtils::renderToAsciiImage(expected).generated);
}

TEST(RendererAnimation, AnimatedViewBoxMatchesIndependentStaticViewport) {
  auto document = parseAnimated(R"svg(
    <svg width="16" height="16" viewBox="0 0 16 16" preserveAspectRatio="none">
      <animate attributeName="viewBox" from="0 0 16 16" to="0 0 32 16" dur="1s" fill="freeze"/>
      <rect width="16" height="16" fill="black"/>
    </svg>)svg");
  document.setTime(2);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@........"));
}

TEST(RendererAnimation, AuthoredShapeEditsDuringPlaybackSurviveRemoval) {
  struct Case {
    std::string_view fragment;
    std::string_view attribute;
    std::string_view replacement;
    std::string_view expected;
    std::string_view removed;
  };
  const Case cases[] = {
      {R"(<path id="s" d="M0 0H4V16H0Z"><set attributeName="d" to="M0 0H8V16H0Z" dur="1s"/></path>)",
       "d", "M0 0H12V16H0Z", "@@@@@@@@@@@@....", "................"},
      {R"(<polygon id="s" points="0 0 4 0 4 16 0 16"><set attributeName="points" to="0 0 8 0 8 16 0 16" dur="1s"/></polygon>)",
       "points", "0 0 12 0 12 16 0 16", "@@@@@@@@@@@@....", "................"},
      {R"(<line id="s" x2="4" y1="1" y2="1" stroke="black" stroke-width="2"><set attributeName="x2" to="8" dur="1s"/></line>)",
       "x2", "12", "@@@@@@@@@@@@....", "................"},
      {R"svg(<rect id="s" width="4" height="16" transform="translate(4)"><set attributeName="transform" to="translate(8)" dur="1s"/></rect>)svg",
       "transform", "translate(12)", "............@@@@", "@@@@............"}};
  for (const auto& item : cases) {
    for (bool remove : {false, true}) {
      SCOPED_TRACE(testing::Message() << item.attribute << " remove=" << remove);
      auto document = parseAnimated(item.fragment);
      document.setTime(0.5);
      (void)RendererTestUtils::renderToAsciiImage(document);
      auto element = document.querySelector("#s").value();
      if (remove) {
        element.removeAttribute(item.attribute);
      } else {
        element.setAttribute(item.attribute, item.replacement);
      }
      document.setTime(2);
      EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
                  testing::StartsWith(std::string(remove ? item.removed : item.expected)));
    }
  }
}

TEST(RendererAnimation, TypedLineEditDuringPlaybackSurvivesRemoval) {
  auto document = parseAnimated(R"(
    <line id="s" x2="4" y1="1" y2="1" stroke="black" stroke-width="2">
      <set attributeName="x2" to="8" dur="1s"/></line>)");
  document.setTime(0.5);
  (void)RendererTestUtils::renderToAsciiImage(document);
  document.querySelector("#s")->cast<SVGLineElement>().setX2(Lengthd(12));
  document.setTime(2);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@@@@@...."));
}

TEST(RendererAnimation, TypedFilterEditDuringPlaybackSurvivesRemoval) {
  auto document = parseAnimated(R"svg(
    <defs><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <feOffset id="s" dx="0"><set attributeName="dx" to="4" dur="1s"/></feOffset>
    </filter></defs><rect width="4" height="16" fill="black" filter="url(#f)"/>)svg");
  document.setTime(0.5);
  (void)RendererTestUtils::renderToAsciiImage(document);
  document.querySelector("#s")->cast<SVGFEOffsetElement>().setOffset(12, 0);
  document.setTime(2);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("............@@@@"));
}

TEST(RendererAnimation, GeometryRestorationStorageSharesTheOutputBudget) {
  for (bool path : {false, true}) {
    SCOPED_TRACE(path);
    auto document = parseAnimated(
        path
            ? R"(<path id="s" d="M0 0L4 4"><set attributeName="d" to="M0 0L8 8" dur="2s"/></path>)"
            : R"(<polygon id="s" points="0 0 4 0 4 4"><set attributeName="points" to="0 0 8 0 8 8" dur="2s"/></polygon>)");
    auto handle = document.querySelector("#s")->entityHandle();
    components::AnimationSystem().advance(document.registry(), 1);
    components::AnimationResourceBudget smallGeometry;
    ASSERT_THAT(smallGeometry.reserveOutput(smallGeometry.kMaximumOutputBytes - 65536),
                testing::IsTrue());
    EXPECT_THAT(components::ReserveAnimationGeometryBackups(document.registry(), smallGeometry),
                testing::IsTrue());
    if (path) {
      PathBuilder spline;
      spline.moveTo({0, 0});
      for (int i = 0; i < 5000; ++i) {
        spline.lineTo({double(i), 0});
      }
      handle.get<components::PathComponent>().splineOverride = spline.build();
    } else {
      handle.get<components::PolyComponent>().points.resize(5000);
    }
    components::AnimationResourceBudget largeGeometry;
    ASSERT_THAT(largeGeometry.reserveOutput(largeGeometry.kMaximumOutputBytes - 65536),
                testing::IsTrue());
    EXPECT_THAT(components::ReserveAnimationGeometryBackups(document.registry(), largeGeometry),
                testing::IsFalse());
    EXPECT_THAT(largeGeometry.rejected(), testing::IsTrue());
  }
}

TEST(RendererAnimation, TypedEditsEqualToPresentationBecomeNewBaseValues) {
  auto document = parseAnimated(R"svg(
    <line id="line" x2="4"><set attributeName="x2" to="8" dur="1s"/></line>
    <polygon id="poly" points="0 0 4 0 4 4"><set attributeName="points" to="0 0 8 0 8 8" dur="1s"/></polygon>
    <filter><feOffset id="offset" dx="0"><set attributeName="dx" to="4" dur="1s"/></feOffset></filter>)svg");
  document.setTime(0.5);
  (void)RendererTestUtils::renderToAsciiImage(document);
  auto line = document.querySelector("#line")->cast<SVGLineElement>();
  auto poly = document.querySelector("#poly")->cast<SVGPolygonElement>();
  auto offset = document.querySelector("#offset")->cast<SVGFEOffsetElement>();
  line.setX2(Lengthd(8));
  poly.setPoints({{0, 0}, {8, 0}, {8, 8}});
  offset.setOffset(4, 0);
  document.setTime(2);
  (void)RendererTestUtils::renderToAsciiImage(document);
  EXPECT_THAT(line.x2(), testing::Eq(Lengthd(8)));
  EXPECT_THAT(poly.points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0), Vector2d(8, 8)));
  EXPECT_EQ(offset.dx(), 4);
}

TEST(RendererAnimation, SetNoneClearsStrokeDashesAndRestoresAfterSeeking) {
  auto document = parseAnimated(R"svg(
    <line id="line" x2="16" y1="8" y2="8" stroke="black" stroke-width="4"
          stroke-dasharray="4 4">
      <set attributeName="stroke-dasharray" to="none" begin="1s" dur="1s"/>
    </line>)svg");
  const std::string source(document.source());
  document.setTime(0);
  const auto dashed = RendererTestUtils::renderToAsciiImage(document).generated;
  EXPECT_THAT(dashed, testing::HasSubstr("@@@@....@@@@...."));
  document.setTime(1.5);
  const auto solid = RendererTestUtils::renderToAsciiImage(document).generated;
  EXPECT_THAT(solid, testing::HasSubstr("@@@@@@@@@@@@@@@@"));
  EXPECT_NE(solid, dashed);
  for (double time : {2.0, 0.5}) {
    document.setTime(time);
    EXPECT_EQ(RendererTestUtils::renderToAsciiImage(document).generated, dashed);
  }
  EXPECT_EQ(document.source(), source);
}

TEST(RendererAnimation, FractionalDurationFreezeRetainsEndpointAcrossSeeks) {
  auto document = parseAnimated(R"svg(
    <rect id="target" width="4" height="16">
      <animate attributeName="x" from="0" to="8" begin="0.1s" dur="0.3s" fill="freeze"/>
    </rect>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  document.setTime(0.25);
  (void)RendererTestUtils::renderToAsciiImage(document);
  EXPECT_NEAR(target->cast<SVGRectElement>().computedX().value, 4, 1e-12);
  for (double time : {0.4, 0.9, 100.0}) {
    document.setTime(time);
    EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
                testing::StartsWith("........@@@@...."));
  }
  document.setTime(0.25);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("....@@@@........"));
  document.setTime(0.4);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("........@@@@...."));
}

TEST(RendererAnimation, FractionalExplicitEndFreezesMidIterationAcrossSeeks) {
  auto document = parseAnimated(R"svg(
    <rect id="target" width="4" height="16">
      <animate attributeName="x" from="0" to="8" begin="0.1s" dur="0.3s" end="0.25s"
               fill="freeze"/>
    </rect>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  for (double time : {0.25, 1.0, 0.25}) {
    document.setTime(time);
    EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
                testing::StartsWith("....@@@@........"));
    EXPECT_NEAR(target->cast<SVGRectElement>().computedX().value, 4, 1e-12);
  }
}

TEST(RendererAnimation, TinyExplicitEndDoesNotCompleteAnIteration) {
  auto document = parseAnimated(R"svg(
    <rect id="target" width="4" height="16">
      <animate attributeName="x" from="0" to="8" dur="1s" end="0.0000000000000001s"
               fill="freeze"/>
    </rect>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  for (double time : {0.0000000000000001, 1.0}) {
    document.setTime(time);
    (void)RendererTestUtils::renderToAsciiImage(document);
    EXPECT_NEAR(target->cast<SVGRectElement>().computedX().value, 0, 1e-12);
  }
}

TEST(RendererAnimation, FractionalRepeatedAccumulationRetainsEveryCompletedIteration) {
  auto document = parseAnimated(R"svg(
    <rect id="target" x="2" width="2" height="16">
      <animate attributeName="x" by="4" begin="0.2s" dur="0.1s" repeatCount="3"
               additive="sum" accumulate="sum" fill="freeze"/>
    </rect>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  for (const auto& [time, x] : {std::pair{0.45, 12.0}, std::pair{0.5, 14.0}, std::pair{1.0, 14.0},
                                std::pair{0.45, 12.0}, std::pair{0.5, 14.0}}) {
    document.setTime(time);
    (void)RendererTestUtils::renderToAsciiImage(document);
    EXPECT_NEAR(target->cast<SVGRectElement>().computedX().value, x, 1e-12);
  }
}

TEST(RendererAnimation, RejectedPropertyProbePreservesAnimatedAppearance) {
  auto document = parseAnimated(
      R"(<rect id="r" width="4" height="16"><set attributeName="width" to="8" dur="2s"/></rect>)");
  document.setTime(1);
  const auto before = RendererTestUtils::renderToAsciiImage(document).generated;
  auto rect = document.querySelector("#r").value();
  EXPECT_THAT(rect.trySetPresentationAttribute("unknown-property", "12"), NoParseError());
  EXPECT_THAT(rect.trySetPresentationAttribute("fill", "this-is-not-a-valid-color").hasError(),
              testing::IsTrue());
  EXPECT_EQ(RendererTestUtils::renderToAsciiImage(document).generated, before);
}

TEST(RendererAnimation, AuthoredGeometryGettersPreserveBaseValuesAcrossAnimation) {
  auto document = parseAnimated(R"svg(
    <defs>
      <symbol id="symbol" x="1"><set attributeName="x" to="5" dur="2s"/></symbol>
    </defs>
    <polyline id="polyline" points="0,0 4,0">
      <set attributeName="points" to="0,0 8,0" dur="2s"/>
    </polyline>
    <polygon id="polygon" points="0,0 4,0 4,4">
      <set attributeName="points" to="0,0 8,0 8,8" dur="2s"/>
    </polygon>
    <use id="use" href="#rect" x="1"><set attributeName="x" to="5" dur="2s"/></use>
    <image id="image" width="1"><set attributeName="width" to="5" dur="2s"/></image>
    <foreignObject id="fo" height="1"><set attributeName="height" to="5" dur="2s"/></foreignObject>
    <svg id="svg" y="1"><set attributeName="y" to="5" dur="2s"/></svg>
    <path id="path" d="M0 0H4"><set attributeName="d" to="M0 0H8" dur="2s"/></path>
    <line id="line" x2="1"><set attributeName="x2" to="5" dur="2s"/></line>
    <rect id="rect" x="1" width="2" height="2"><set attributeName="x" to="5" dur="2s"/></rect>
  )svg");

  const auto symbol = document.querySelector("#symbol")->cast<SVGSymbolElement>();
  const auto polyline = document.querySelector("#polyline")->cast<SVGPolylineElement>();
  const auto polygon = document.querySelector("#polygon")->cast<SVGPolygonElement>();
  const auto use = document.querySelector("#use")->cast<SVGUseElement>();
  const auto image = document.querySelector("#image")->cast<SVGImageElement>();
  const auto foreignObject = document.querySelector("#fo")->cast<SVGForeignObjectElement>();
  const auto nestedSvg = document.querySelector("#svg")->cast<SVGSVGElement>();
  const auto path = document.querySelector("#path")->cast<SVGPathElement>();
  const auto line = document.querySelector("#line")->cast<SVGLineElement>();
  const auto rect = document.querySelector("#rect")->cast<SVGRectElement>();

  const auto expectAuthoredBaseValues = [&](std::string_view phase) {
    SCOPED_TRACE(phase);
    EXPECT_THAT(polyline.points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(4, 0)));
    EXPECT_THAT(polygon.points(),
                testing::ElementsAre(Vector2d(0, 0), Vector2d(4, 0), Vector2d(4, 4)));
    EXPECT_THAT(use.x(), LengthIs(1.0, Lengthd::Unit::None));
    EXPECT_THAT(image.width(), testing::Optional(LengthIs(1.0, Lengthd::Unit::None)));
    EXPECT_THAT(foreignObject.height(), testing::Optional(LengthIs(1.0, Lengthd::Unit::None)));
    EXPECT_THAT(nestedSvg.y(), LengthIs(1.0, Lengthd::Unit::None));
    EXPECT_THAT(symbol.x(), LengthIs(1.0, Lengthd::Unit::None));
    EXPECT_THAT(path.d(), testing::Eq(RcString("M0 0H4")));
    EXPECT_THAT(line.x2(), LengthIs(1.0, Lengthd::Unit::None));
    EXPECT_THAT(rect.x(), LengthIs(1.0, Lengthd::Unit::None));
  };

  const auto expectComputedValues = [&](std::string_view phase, double length, double endpoint) {
    SCOPED_TRACE(phase);
    EXPECT_THAT(polyline.computedPoints(),
                testing::ElementsAre(Vector2d(0, 0), Vector2d(endpoint, 0)));
    EXPECT_THAT(
        polygon.computedPoints(),
        testing::ElementsAre(Vector2d(0, 0), Vector2d(endpoint, 0), Vector2d(endpoint, endpoint)));
    EXPECT_THAT(use.computedX(), LengthIs(length, Lengthd::Unit::None));
    EXPECT_THAT(image.computedWidth(), testing::Optional(LengthIs(length, Lengthd::Unit::None)));
    EXPECT_THAT(foreignObject.computedHeight(),
                testing::Optional(LengthIs(length, Lengthd::Unit::None)));
    EXPECT_THAT(nestedSvg.computedY(), LengthIs(length, Lengthd::Unit::None));
    const std::optional<Path> spline = path.computedSpline();
    ASSERT_THAT(spline, testing::Ne(std::nullopt));
    EXPECT_THAT(spline->points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(endpoint, 0)));
    EXPECT_THAT(line.computedX2(), LengthIs(length, Lengthd::Unit::None));
    EXPECT_THAT(rect.computedX(), LengthIs(length, Lengthd::Unit::None));
  };

  expectAuthoredBaseValues("before first render");
  expectComputedValues("before first render", 1.0, 4.0);

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  document.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  expectAuthoredBaseValues("after render at t=1s");
  expectComputedValues("after render at t=1s", 5.0, 8.0);

  document.setTime(3.0);
  expectAuthoredBaseValues("after setTime(3) before next render");
  expectComputedValues("after setTime(3) before next render", 5.0, 8.0);

  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  expectAuthoredBaseValues("after render at t=3s");
  expectComputedValues("after render at t=3s", 1.0, 4.0);
}

TEST(RendererAnimation, SetSplineBasePreservesEmptyAuthoredPathDataDuringAnimation) {
  auto document = parseAnimated(R"svg(
    <path id="path" d="M0 0H2">
      <set attributeName="d" to="M0 0H8" dur="2s"/>
    </path>)svg");
  auto path = document.querySelector("#path")->cast<SVGPathElement>();
  path.setSpline(PathBuilder().moveTo({0, 0}).lineTo({4, 0}).build());

  EXPECT_THAT(path.d(), testing::Eq(RcString("")));
  ASSERT_THAT(path.computedSpline(), testing::Ne(std::nullopt));
  EXPECT_THAT(path.computedSpline()->points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(4, 0)));

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  document.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(path.d(), testing::Eq(RcString("")));
  ASSERT_THAT(path.computedSpline(), testing::Ne(std::nullopt));
  EXPECT_THAT(path.computedSpline()->points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0)));

  document.setTime(3.0);
  EXPECT_THAT(path.d(), testing::Eq(RcString("")));
  ASSERT_THAT(path.computedSpline(), testing::Ne(std::nullopt));
  EXPECT_THAT(path.computedSpline()->points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0)));

  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(path.d(), testing::Eq(RcString("")));
  ASSERT_THAT(path.computedSpline(), testing::Ne(std::nullopt));
  EXPECT_THAT(path.computedSpline()->points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(4, 0)));
}

TEST(RendererAnimation, AnimatedSizedGeometryRespectsImportantStylesAndTypedMutations) {
  auto normalStyle = parseAnimated(R"svg(
    <defs><rect id="r" width="4" height="16" fill="black"/></defs>
    <use id="u" href="#r" x="1" style="x: 3px">
      <set attributeName="x" to="8" dur="2s"/>
    </use>)svg");
  auto normalUse = normalStyle.querySelector("#u")->cast<SVGUseElement>();
  normalStyle.setTime(1.0);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(normalStyle).generated,
              testing::StartsWith("........@@@@...."));
  EXPECT_THAT(normalUse.x(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(normalUse.computedX(), LengthIs(8.0, Lengthd::Unit::None));

  normalUse.setX(Lengthd(12.0));
  EXPECT_THAT(normalUse.x(), LengthIs(12.0, Lengthd::Unit::None));
  EXPECT_THAT(normalUse.computedX(), LengthIs(12.0, Lengthd::Unit::None));
  normalStyle.setTime(3.0);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(normalStyle).generated,
              testing::StartsWith("............@@@@"));
  EXPECT_THAT(normalUse.x(), LengthIs(12.0, Lengthd::Unit::None));
  EXPECT_THAT(normalUse.computedX(), LengthIs(12.0, Lengthd::Unit::None));

  auto importantStyle = parseAnimated(R"svg(
    <defs><rect id="r" width="4" height="16" fill="black"/></defs>
    <use id="u" href="#r" x="1" style="x: 4px !important">
      <set attributeName="x" to="8" dur="2s"/>
    </use>)svg");
  const auto importantUse = importantStyle.querySelector("#u")->cast<SVGUseElement>();
  importantStyle.setTime(1.0);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(importantStyle).generated,
              testing::StartsWith("....@@@@........"));
  EXPECT_THAT(importantUse.x(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(importantUse.computedX(), LengthIs(4.0, Lengthd::Unit::Px));

  ParseWarningSink rootWarnings = ParseWarningSink::Disabled();
  auto rootAnimatedResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="10" style="font-size: 8px">
      <set attributeName="width" to="4em" dur="2s"/>
    </svg>)svg",
                                                        rootWarnings);
  ASSERT_THAT(rootAnimatedResult, NoParseError());
  SVGDocument rootAnimated = std::move(rootAnimatedResult).result();
  rootAnimated.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(rootAnimated, /*verbose=*/false, rootWarnings);
  EXPECT_THAT(rootAnimated.svgElement().width(),
              testing::Optional(LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_THAT(rootAnimated.svgElement().computedWidth(),
              testing::Optional(LengthIs(4.0, Lengthd::Unit::Em)));
  rootAnimated.registry()
      .remove<components::ComputedStyleComponent, components::ComputedSizedElementComponent>(
          rootAnimated.svgElement().entityHandle().entity());
  EXPECT_EQ(rootAnimated.canvasSize(), Vector2i(32, 10));
  EXPECT_THAT(rootAnimated.svgElement().width(),
              testing::Optional(LengthIs(20.0, Lengthd::Unit::None)));
}

namespace {

constexpr PreserveAspectRatio kMinMeetAspectRatio{PreserveAspectRatio::Align::XMinYMin,
                                                  PreserveAspectRatio::MeetOrSlice::Meet};

void ExpectAuthoredPaintGetters(SVGDocument& document) {
  const auto pattern = document.querySelector("#pat")->cast<SVGPatternElement>();
  EXPECT_THAT(pattern.x(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(pattern.y(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_THAT(pattern.width(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(pattern.height(), testing::Optional(LengthIs(5.0, Lengthd::Unit::None)));
  EXPECT_EQ(pattern.patternUnits(), PatternUnits::UserSpaceOnUse);
  EXPECT_EQ(pattern.patternContentUnits(), PatternContentUnits::ObjectBoundingBox);
  EXPECT_THAT(pattern.viewBox(), testing::Optional(testing::Eq(Box2d::FromXYWH(0, 0, 10, 10))));
  EXPECT_THAT(pattern.preserveAspectRatio(), testing::Eq(kMinMeetAspectRatio));

  const auto mask = document.querySelector("#msk")->cast<SVGMaskElement>();
  EXPECT_THAT(mask.x(), testing::Optional(LengthIs(1.0, Lengthd::Unit::None)));
  EXPECT_THAT(mask.y(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));
  EXPECT_THAT(mask.width(), testing::Optional(LengthIs(12.0, Lengthd::Unit::None)));
  EXPECT_THAT(mask.height(), testing::Optional(LengthIs(14.0, Lengthd::Unit::None)));
  EXPECT_EQ(mask.maskUnits(), MaskUnits::UserSpaceOnUse);
  EXPECT_EQ(mask.maskContentUnits(), MaskContentUnits::ObjectBoundingBox);

  const auto linear = document.querySelector("#lg")->cast<SVGLinearGradientElement>();
  EXPECT_THAT(linear.x1(), testing::Optional(LengthIs(10.0, Lengthd::Unit::Percent)));
  EXPECT_THAT(linear.y1(), testing::Optional(LengthIs(20.0, Lengthd::Unit::Percent)));
  EXPECT_THAT(linear.x2(), testing::Optional(LengthIs(80.0, Lengthd::Unit::Percent)));
  EXPECT_THAT(linear.y2(), testing::Optional(LengthIs(90.0, Lengthd::Unit::Percent)));
  EXPECT_EQ(linear.gradientUnits(), GradientUnits::ObjectBoundingBox);
  EXPECT_EQ(linear.spreadMethod(), GradientSpreadMethod::Pad);

  const auto stop = document.querySelector("#stp")->cast<SVGStopElement>();
  EXPECT_FLOAT_EQ(stop.offset(), 0.25f);

  const auto radial = document.querySelector("#rg")->cast<SVGRadialGradientElement>();
  EXPECT_THAT(radial.cx(), testing::Optional(LengthIs(40.0, Lengthd::Unit::Percent)));
  EXPECT_THAT(radial.cy(), testing::Optional(LengthIs(45.0, Lengthd::Unit::Percent)));
  EXPECT_THAT(radial.r(), testing::Optional(LengthIs(50.0, Lengthd::Unit::Percent)));
  EXPECT_THAT(radial.fx(), testing::Optional(LengthIs(30.0, Lengthd::Unit::Percent)));
  EXPECT_THAT(radial.fy(), testing::Optional(LengthIs(35.0, Lengthd::Unit::Percent)));
  EXPECT_THAT(radial.fr(), testing::Optional(LengthIs(5.0, Lengthd::Unit::Percent)));
  EXPECT_EQ(radial.gradientUnits(), GradientUnits::ObjectBoundingBox);
  EXPECT_EQ(radial.spreadMethod(), GradientSpreadMethod::Pad);
}

void ExpectAuthoredFilterGetters(SVGDocument& document) {
  const auto filter = document.querySelector("#flt")->cast<SVGFilterElement>();
  EXPECT_THAT(filter.x(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(filter.y(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_THAT(filter.width(), LengthIs(12.0, Lengthd::Unit::None));
  EXPECT_THAT(filter.height(), LengthIs(14.0, Lengthd::Unit::None));
  EXPECT_EQ(filter.filterUnits(), FilterUnits::UserSpaceOnUse);
  EXPECT_EQ(filter.primitiveUnits(), PrimitiveUnits::ObjectBoundingBox);

  const auto feOffset = document.querySelector("#feoff")->cast<SVGFEOffsetElement>();
  EXPECT_THAT(feOffset.x(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(feOffset.y(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_THAT(feOffset.width(), LengthIs(8.0, Lengthd::Unit::None));
  EXPECT_THAT(feOffset.height(), LengthIs(9.0, Lengthd::Unit::None));
  EXPECT_THAT(feOffset.result(), testing::Optional(testing::Eq(RcString("baseOff"))));
  EXPECT_DOUBLE_EQ(feOffset.dx(), 1.0);
  EXPECT_DOUBLE_EQ(feOffset.dy(), 2.0);

  const auto feBlur = document.querySelector("#feblur")->cast<SVGFEGaussianBlurElement>();
  EXPECT_THAT(feBlur.result(), testing::Optional(testing::Eq(RcString("baseBlur"))));
  EXPECT_DOUBLE_EQ(feBlur.stdDeviationX(), 1.0);
  EXPECT_DOUBLE_EQ(feBlur.stdDeviationY(), 2.0);
}

void ExpectAuthoredViewportAndMarkerGetters(SVGDocument& document) {
  const auto symbol = document.querySelector("#sym")->cast<SVGSymbolElement>();
  EXPECT_THAT(symbol.refX(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol.refY(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_THAT(symbol.viewBox(), testing::Optional(testing::Eq(Box2d::FromXYWH(0, 0, 10, 10))));
  EXPECT_THAT(symbol.preserveAspectRatio(), testing::Eq(kMinMeetAspectRatio));

  const auto marker = document.querySelector("#mrk")->cast<SVGMarkerElement>();
  EXPECT_THAT(marker.markerWidth(), LengthIs(4.0, Lengthd::Unit::None));
  EXPECT_THAT(marker.markerHeight(), LengthIs(5.0, Lengthd::Unit::None));
  EXPECT_THAT(marker.refX(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(marker.refY(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_EQ(marker.markerUnits(), MarkerUnits::StrokeWidth);
  EXPECT_THAT(marker.orient(), testing::Eq(MarkerOrient::Auto()));
  EXPECT_THAT(marker.viewBox(), testing::Optional(testing::Eq(Box2d::FromXYWH(0, 0, 8, 8))));
  EXPECT_THAT(marker.preserveAspectRatio(), testing::Eq(kMinMeetAspectRatio));

  const auto clipPath = document.querySelector("#clp")->cast<SVGClipPathElement>();
  EXPECT_EQ(clipPath.clipPathUnits(), ClipPathUnits::UserSpaceOnUse);

  const auto view = document.querySelector("#vw")->cast<SVGViewElement>();
  EXPECT_THAT(view.viewBox(), testing::Optional(testing::Eq(Box2d::FromXYWH(0, 0, 10, 10))));
  EXPECT_THAT(view.preserveAspectRatio(), testing::Eq(kMinMeetAspectRatio));

  const auto image = document.querySelector("#img")->cast<SVGImageElement>();
  EXPECT_THAT(image.preserveAspectRatio(), testing::Eq(kMinMeetAspectRatio));

  const auto nestedSvg = document.querySelector("#subsvg")->cast<SVGSVGElement>();
  EXPECT_THAT(nestedSvg.viewBox(), testing::Optional(testing::Eq(Box2d::FromXYWH(0, 0, 8, 8))));
  EXPECT_THAT(nestedSvg.preserveAspectRatio(), testing::Eq(kMinMeetAspectRatio));
}

void ExpectAuthoredTextAndGeometryGetters(SVGDocument& document) {
  const auto path = document.querySelector("#pth")->cast<SVGPathElement>();
  EXPECT_THAT(path.pathLength(), testing::Optional(testing::DoubleEq(120.0)));

  const auto text = document.querySelector("#txt")->cast<SVGTextElement>();
  EXPECT_THAT(text.x(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));
  EXPECT_THAT(text.xList(), testing::ElementsAre(LengthIs(2.0, Lengthd::Unit::None),
                                                 LengthIs(6.0, Lengthd::Unit::None)));
  EXPECT_THAT(text.y(), testing::Optional(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_THAT(text.yList(), testing::ElementsAre(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_THAT(text.dx(), testing::Optional(LengthIs(1.0, Lengthd::Unit::None)));
  EXPECT_THAT(text.dxList(), testing::ElementsAre(LengthIs(1.0, Lengthd::Unit::None)));
  EXPECT_THAT(text.dy(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));
  EXPECT_THAT(text.dyList(), testing::ElementsAre(LengthIs(2.0, Lengthd::Unit::None)));
  EXPECT_THAT(text.rotate(), testing::Optional(testing::DoubleEq(15.0)));
  EXPECT_THAT(text.rotateList(), testing::ElementsAre(testing::DoubleEq(15.0)));
  EXPECT_THAT(text.textLength(), testing::Optional(LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_EQ(text.lengthAdjust(), LengthAdjust::Spacing);

  const auto tspan = document.querySelector("#tsp")->cast<SVGTSpanElement>();
  EXPECT_THAT(tspan.dx(), testing::Optional(LengthIs(3.0, Lengthd::Unit::None)));
  EXPECT_THAT(tspan.textLength(), testing::Optional(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_EQ(tspan.lengthAdjust(), LengthAdjust::Spacing);

  const auto textPath = document.querySelector("#tp")->cast<SVGTextPathElement>();
  EXPECT_THAT(textPath.startOffset(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));
}

void ExpectAllAuthoredAnimationAttributeGetters(SVGDocument& document, std::string_view phase) {
  SCOPED_TRACE(phase);
  ExpectAuthoredPaintGetters(document);
  ExpectAuthoredFilterGetters(document);
  ExpectAuthoredViewportAndMarkerGetters(document);
  ExpectAuthoredTextAndGeometryGetters(document);
}

}  // namespace

TEST(RendererAnimation, AuthoredAnimationAttributeGettersPreserveBaseValuesAcrossRenders) {
  auto document = parseAnimated(R"svg(
    <defs>
      <pattern id="pat" x="1" y="2" width="4" height="5" patternUnits="userSpaceOnUse"
               patternContentUnits="objectBoundingBox" viewBox="0 0 10 10"
               preserveAspectRatio="xMinYMin meet">
        <rect width="4" height="4" fill="black"/>
        <set attributeName="x" to="6" dur="2s"/>
        <set attributeName="y" to="7" dur="2s"/>
        <set attributeName="width" to="8" dur="2s"/>
        <set attributeName="height" to="9" dur="2s"/>
        <set attributeName="patternUnits" to="objectBoundingBox" dur="2s"/>
        <set attributeName="patternContentUnits" to="userSpaceOnUse" dur="2s"/>
        <set attributeName="viewBox" to="0 0 20 20" dur="2s"/>
        <set attributeName="preserveAspectRatio" to="none" dur="2s"/>
      </pattern>
      <mask id="msk" x="1" y="2" width="12" height="14" maskUnits="userSpaceOnUse"
            maskContentUnits="objectBoundingBox">
        <rect width="1" height="1" fill="white"/>
        <set attributeName="x" to="3" dur="2s"/>
        <set attributeName="y" to="4" dur="2s"/>
        <set attributeName="width" to="8" dur="2s"/>
        <set attributeName="height" to="10" dur="2s"/>
        <set attributeName="maskUnits" to="objectBoundingBox" dur="2s"/>
        <set attributeName="maskContentUnits" to="userSpaceOnUse" dur="2s"/>
      </mask>
      <filter id="flt" x="1" y="2" width="12" height="14" filterUnits="userSpaceOnUse"
              primitiveUnits="objectBoundingBox">
        <set attributeName="x" to="3" dur="2s"/>
        <set attributeName="y" to="4" dur="2s"/>
        <set attributeName="width" to="8" dur="2s"/>
        <set attributeName="height" to="10" dur="2s"/>
        <set attributeName="filterUnits" to="objectBoundingBox" dur="2s"/>
        <set attributeName="primitiveUnits" to="userSpaceOnUse" dur="2s"/>
        <feOffset id="feoff" x="1" y="2" width="8" height="9" dx="1" dy="2" result="baseOff">
          <set attributeName="x" to="3" dur="2s"/>
          <set attributeName="y" to="4" dur="2s"/>
          <set attributeName="width" to="10" dur="2s"/>
          <set attributeName="height" to="11" dur="2s"/>
          <set attributeName="dx" to="5" dur="2s"/>
          <set attributeName="dy" to="6" dur="2s"/>
          <set attributeName="result" to="animOff" dur="2s"/>
        </feOffset>
        <feGaussianBlur id="feblur" stdDeviation="1 2" result="baseBlur">
          <set attributeName="stdDeviation" to="4 5" dur="2s"/>
          <set attributeName="result" to="animBlur" dur="2s"/>
        </feGaussianBlur>
      </filter>
      <linearGradient id="lg" x1="10%" y1="20%" x2="80%" y2="90%"
                      gradientUnits="objectBoundingBox" spreadMethod="pad">
        <set attributeName="x1" to="0%" dur="2s"/>
        <set attributeName="y1" to="0%" dur="2s"/>
        <set attributeName="x2" to="100%" dur="2s"/>
        <set attributeName="y2" to="100%" dur="2s"/>
        <set attributeName="gradientUnits" to="userSpaceOnUse" dur="2s"/>
        <set attributeName="spreadMethod" to="reflect" dur="2s"/>
        <stop id="stp" offset="25%" stop-color="black">
          <set attributeName="offset" to="75%" dur="2s"/>
        </stop>
      </linearGradient>
      <radialGradient id="rg" cx="40%" cy="45%" r="50%" fx="30%" fy="35%" fr="5%"
                      gradientUnits="objectBoundingBox" spreadMethod="pad">
        <set attributeName="cx" to="60%" dur="2s"/>
        <set attributeName="cy" to="65%" dur="2s"/>
        <set attributeName="r" to="70%" dur="2s"/>
        <set attributeName="fx" to="20%" dur="2s"/>
        <set attributeName="fy" to="25%" dur="2s"/>
        <set attributeName="fr" to="15%" dur="2s"/>
        <set attributeName="gradientUnits" to="userSpaceOnUse" dur="2s"/>
        <set attributeName="spreadMethod" to="repeat" dur="2s"/>
        <stop offset="0%" stop-color="black"/>
      </radialGradient>
      <symbol id="sym" refX="1" refY="2" viewBox="0 0 10 10"
              preserveAspectRatio="xMinYMin meet">
        <rect width="4" height="4" fill="black"/>
        <set attributeName="refX" to="5" dur="2s"/>
        <set attributeName="refY" to="6" dur="2s"/>
        <set attributeName="viewBox" to="0 0 20 20" dur="2s"/>
        <set attributeName="preserveAspectRatio" to="none" dur="2s"/>
      </symbol>
      <marker id="mrk" markerWidth="4" markerHeight="5" refX="1" refY="2"
              markerUnits="strokeWidth" orient="auto" viewBox="0 0 8 8"
              preserveAspectRatio="xMinYMin meet">
        <rect width="2" height="2" fill="black"/>
        <set attributeName="markerWidth" to="8" dur="2s"/>
        <set attributeName="markerHeight" to="9" dur="2s"/>
        <set attributeName="refX" to="3" dur="2s"/>
        <set attributeName="refY" to="4" dur="2s"/>
        <set attributeName="markerUnits" to="userSpaceOnUse" dur="2s"/>
        <set attributeName="orient" to="90deg" dur="2s"/>
        <set attributeName="viewBox" to="0 0 16 16" dur="2s"/>
        <set attributeName="preserveAspectRatio" to="none" dur="2s"/>
      </marker>
      <clipPath id="clp" clipPathUnits="userSpaceOnUse">
        <rect width="1" height="1"/>
        <set attributeName="clipPathUnits" to="objectBoundingBox" dur="2s"/>
      </clipPath>
    </defs>
    <view id="vw" viewBox="0 0 10 10" preserveAspectRatio="xMinYMin meet">
      <set attributeName="viewBox" to="0 0 20 20" dur="2s"/>
      <set attributeName="preserveAspectRatio" to="none" dur="2s"/>
    </view>
    <image id="img" width="8" height="8" preserveAspectRatio="xMinYMin meet">
      <set attributeName="preserveAspectRatio" to="none" dur="2s"/>
    </image>
    <svg id="subsvg" width="8" height="8" viewBox="0 0 8 8"
         preserveAspectRatio="xMinYMin meet">
      <rect width="4" height="4" fill="url(#pat)"/>
      <set attributeName="viewBox" to="0 0 4 4" dur="2s"/>
      <set attributeName="preserveAspectRatio" to="none" dur="2s"/>
    </svg>
    <path id="pth" d="M0 4H12" stroke="url(#lg)" pathLength="120" marker-end="url(#mrk)"
          clip-path="url(#clp)" mask="url(#msk)">
      <set attributeName="pathLength" to="60" dur="2s"/>
    </path>
    <rect width="4" height="4" fill="url(#rg)" filter="url(#flt)"/>
    <use href="#sym" width="4" height="4"/>
    <text id="txt" x="2 6" y="10" dx="1" dy="2" rotate="15" textLength="20"
          lengthAdjust="spacing">AB<set attributeName="x" to="4 12" dur="2s"/><set
          attributeName="y" to="14" dur="2s"/><set attributeName="dx" to="2" dur="2s"/><set
          attributeName="dy" to="3" dur="2s"/><set attributeName="rotate" to="45" dur="2s"/><set
          attributeName="textLength" to="40" dur="2s"/><set attributeName="lengthAdjust"
          to="spacingAndGlyphs" dur="2s"/><tspan id="tsp" dx="3" textLength="10"
          lengthAdjust="spacing">C<set attributeName="dx" to="6" dur="2s"/><set
          attributeName="textLength" to="18" dur="2s"/><set attributeName="lengthAdjust"
          to="spacingAndGlyphs" dur="2s"/></tspan></text>
    <text><textPath id="tp" href="#pth" startOffset="2">D<set attributeName="startOffset"
          to="8" dur="2s"/></textPath></text>
  )svg");

  ExpectAllAuthoredAnimationAttributeGetters(document, "before first render");

  document.setTime(1.0);
  (void)RenderDocumentWithActiveBackend(document);
  ExpectAllAuthoredAnimationAttributeGetters(document, "after active render at t=1s");

  document.setTime(3.0);
  ExpectAllAuthoredAnimationAttributeGetters(document, "after setTime(3s) before next render");

  (void)RenderDocumentWithActiveBackend(document);
  ExpectAllAuthoredAnimationAttributeGetters(document, "after render past interval at t=3s");
}

namespace {

void VerifyAnimatedViewportSymbolAndPathLength() {
  auto viewportDoc = parseAnimated(R"svg(
    <svg id="vp" width="16" height="8" viewBox="0 0 16 8" preserveAspectRatio="xMinYMin meet">
      <rect id="child" x="2" y="2" width="4" height="4" fill="black"/>
      <set attributeName="viewBox" to="0 0 8 8" dur="2s"/>
      <set attributeName="preserveAspectRatio" to="none" dur="2s"/>
    </svg>)svg");
  const auto vp = viewportDoc.querySelector("#vp")->cast<SVGSVGElement>();
  const auto child = viewportDoc.querySelector("#child")->cast<SVGRectElement>();

  viewportDoc.setTime(1.0);
  auto expectedStretched =
      parseAnimated(R"svg(<rect x="4" y="2" width="8" height="4" fill="black"/>)svg");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(viewportDoc),
                                       RenderDocumentWithActiveBackend(expectedStretched),
                                       "animated-viewbox-par-active",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(vp.viewBox(), testing::Optional(testing::Eq(Box2d::FromXYWH(0, 0, 16, 8))));
  EXPECT_THAT(vp.preserveAspectRatio(), testing::Eq(kMinMeetAspectRatio));
  EXPECT_THAT(child.elementFromWorld().transformPosition(Vector2d(2.0, 2.0)),
              testing::Eq(Vector2d(4.0, 2.0)));

  auto symbolDoc = parseAnimated(R"svg(
    <defs>
      <symbol id="sym" viewBox="0 0 8 8" refX="0" refY="0">
        <rect x="4" y="4" width="4" height="4" fill="black"/>
        <set attributeName="refX" to="4" dur="2s"/>
        <set attributeName="refY" to="4" dur="2s"/>
      </symbol>
    </defs>
    <use href="#sym" x="2" y="2" width="8" height="8"/>)svg");
  const auto sym = symbolDoc.querySelector("#sym")->cast<SVGSymbolElement>();
  symbolDoc.setTime(1.0);
  auto expectedSymbol =
      parseAnimated(R"svg(<rect x="2" y="2" width="4" height="4" fill="black"/>)svg");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(symbolDoc), RenderDocumentWithActiveBackend(expectedSymbol),
      "animated-symbol-refxy-active", editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(sym.refX(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(sym.refY(), LengthIs(0.0, Lengthd::Unit::None));

  auto pathDoc = parseAnimated(R"svg(
    <path id="p" d="M0 8H16" stroke="black" stroke-width="4" stroke-dasharray="4 4"
          pathLength="16">
      <set attributeName="pathLength" to="8" dur="2s"/>
    </path>)svg");
  const auto path = pathDoc.querySelector("#p")->cast<SVGPathElement>();
  pathDoc.setTime(1.0);
  auto expectedDash =
      parseAnimated(R"svg(<rect x="0" y="6" width="8" height="4" fill="black"/>)svg");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(pathDoc), RenderDocumentWithActiveBackend(expectedDash),
      "animated-pathlength-active", editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(path.pathLength(), testing::Optional(testing::DoubleEq(16.0)));
  EXPECT_DOUBLE_EQ(path.computedPathLength(), 16.0);
  EXPECT_THAT(path.getPointAtLength(10.0), testing::Optional(testing::Eq(Vector2d(10.0, 8.0))));
  EXPECT_TRUE(path.isPointInStroke(Vector2d(6.0, 8.0)));
  EXPECT_FALSE(path.isPointInStroke(Vector2d(10.0, 8.0)));
}

void VerifyAnimatedPaintMaskClipAndMarker() {
  auto patternDoc = parseAnimated(R"svg(
    <defs>
      <pattern id="pat" x="0" y="0" width="16" height="16" patternUnits="userSpaceOnUse">
        <rect x="0" y="0" width="4" height="16" fill="black"/>
        <set attributeName="x" to="6" dur="2s"/>
      </pattern>
    </defs>
    <rect width="16" height="16" fill="url(#pat)"/>)svg");
  const auto pattern = patternDoc.querySelector("#pat")->cast<SVGPatternElement>();
  patternDoc.setTime(1.0);
  auto expectedPattern =
      parseAnimated(R"svg(<rect x="6" y="0" width="4" height="16" fill="black"/>)svg");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(patternDoc), RenderDocumentWithActiveBackend(expectedPattern),
      "animated-pattern-x-active", editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(pattern.x(), LengthIs(0.0, Lengthd::Unit::None));

  auto gradientDoc = parseAnimated(R"svg(
    <defs>
      <linearGradient id="lg" x1="0" y1="0" x2="4" y2="0" gradientUnits="userSpaceOnUse">
        <set attributeName="x1" to="4" dur="2s"/>
        <set attributeName="x2" to="12" dur="2s"/>
        <stop id="s0" offset="0" stop-color="white"/>
        <stop id="s1" offset="0.25" stop-color="black">
          <set attributeName="offset" to="0.75" dur="2s"/>
        </stop>
      </linearGradient>
      <radialGradient id="rg" cx="4" cy="4" r="2" gradientUnits="userSpaceOnUse">
        <set attributeName="cx" to="10" dur="2s"/>
        <set attributeName="cy" to="10" dur="2s"/>
        <set attributeName="r" to="6" dur="2s"/>
        <stop offset="0" stop-color="black"/>
        <stop offset="1" stop-color="white"/>
      </radialGradient>
    </defs>
    <rect x="0" y="0" width="16" height="8" fill="url(#lg)"/>
    <rect x="0" y="8" width="16" height="8" fill="url(#rg)"/>)svg");
  const auto linear = gradientDoc.querySelector("#lg")->cast<SVGLinearGradientElement>();
  const auto radial = gradientDoc.querySelector("#rg")->cast<SVGRadialGradientElement>();
  const auto stop = gradientDoc.querySelector("#s1")->cast<SVGStopElement>();
  gradientDoc.setTime(1.0);
  auto expectedGradient = parseAnimated(R"svg(
    <defs>
      <linearGradient id="lg" x1="4" y1="0" x2="12" y2="0" gradientUnits="userSpaceOnUse">
        <stop offset="0" stop-color="white"/>
        <stop offset="0.75" stop-color="black"/>
      </linearGradient>
      <radialGradient id="rg" cx="10" cy="10" r="6" gradientUnits="userSpaceOnUse">
        <stop offset="0" stop-color="black"/>
        <stop offset="1" stop-color="white"/>
      </radialGradient>
    </defs>
    <rect x="0" y="0" width="16" height="8" fill="url(#lg)"/>
    <rect x="0" y="8" width="16" height="8" fill="url(#rg)"/>)svg");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(gradientDoc),
                                       RenderDocumentWithActiveBackend(expectedGradient),
                                       "animated-gradients-active",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(linear.x1(), testing::Optional(LengthIs(0.0, Lengthd::Unit::None)));
  EXPECT_THAT(linear.x2(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(radial.cx(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(radial.cy(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(radial.r(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));
  EXPECT_FLOAT_EQ(stop.offset(), 0.25f);

  auto maskClipMarkerDoc = parseAnimated(R"svg(
    <defs>
      <mask id="msk" x="0" y="0" width="4" height="16" maskUnits="userSpaceOnUse"
            maskContentUnits="userSpaceOnUse">
        <rect width="16" height="16" fill="white"/>
        <set attributeName="width" to="12" dur="2s"/>
      </mask>
      <clipPath id="clp" clipPathUnits="userSpaceOnUse">
        <rect x="0" y="0" width="1" height="1"/>
        <set attributeName="clipPathUnits" to="objectBoundingBox" dur="2s"/>
      </clipPath>
      <marker id="mrk" markerUnits="userSpaceOnUse" markerWidth="2" markerHeight="2"
              refX="0" refY="0" orient="0deg">
        <rect width="4" height="4" fill="black"/>
        <set attributeName="markerWidth" to="4" dur="2s"/>
        <set attributeName="markerHeight" to="4" dur="2s"/>
      </marker>
    </defs>
    <rect id="masked" width="16" height="16" fill="black" mask="url(#msk)"
          clip-path="url(#clp)"/>
    <path id="marked" d="M2 2H6" marker-end="url(#mrk)"/>)svg");
  const auto mask = maskClipMarkerDoc.querySelector("#msk")->cast<SVGMaskElement>();
  const auto clipPath = maskClipMarkerDoc.querySelector("#clp")->cast<SVGClipPathElement>();
  const auto marker = maskClipMarkerDoc.querySelector("#mrk")->cast<SVGMarkerElement>();
  const auto marked = maskClipMarkerDoc.querySelector("#marked")->cast<SVGPathElement>();
  maskClipMarkerDoc.setTime(1.0);
  auto expectedMaskClipMarker = parseAnimated(R"svg(
    <rect x="0" y="0" width="12" height="16" fill="black"/>)svg");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(maskClipMarkerDoc),
                                       RenderDocumentWithActiveBackend(expectedMaskClipMarker),
                                       "animated-mask-clip-marker-active",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(mask.width(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_EQ(clipPath.clipPathUnits(), ClipPathUnits::UserSpaceOnUse);
  EXPECT_THAT(marker.markerWidth(), LengthIs(2.0, Lengthd::Unit::None));
  const Box2d markedBBox =
      marked.getBBox({.fill = true, .stroke = false, .markers = true, .clipped = false});
  EXPECT_THAT(markedBBox, testing::Eq(Box2d(Vector2d(2.0, 2.0), Vector2d(10.0, 6.0))));
  EXPECT_THAT(marker.markerWidth(), LengthIs(2.0, Lengthd::Unit::None));
}

void VerifyAnimatedFilterAndTextIfSupported() {
  if (ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    auto filterDoc = parseAnimated(R"svg(
      <defs>
        <filter id="flt" x="0" y="0" width="4" height="16" filterUnits="userSpaceOnUse">
          <set attributeName="width" to="16" dur="2s"/>
          <feOffset id="off" dx="0" dy="0">
            <set attributeName="dx" to="6" dur="2s"/>
          </feOffset>
        </filter>
      </defs>
      <rect x="0" y="0" width="6" height="16" fill="black" filter="url(#flt)"/>)svg");
    const auto filter = filterDoc.querySelector("#flt")->cast<SVGFilterElement>();
    const auto feOffset = filterDoc.querySelector("#off")->cast<SVGFEOffsetElement>();
    filterDoc.setTime(1.0);
    auto expectedFilter =
        parseAnimated(R"svg(<rect x="6" y="0" width="6" height="16" fill="black"/>)svg");
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(filterDoc), RenderDocumentWithActiveBackend(expectedFilter),
        "animated-filter-offset-active", editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(filter.width(), LengthIs(4.0, Lengthd::Unit::None));
    EXPECT_DOUBLE_EQ(feOffset.dx(), 0.0);
  }

  if (ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    auto textDoc = parseAnimated(R"svg(
      <defs><path id="guide" d="M0 10H32"/></defs>
      <text id="txt" x="2" y="12" rotate="10" textLength="20">AB<set attributeName="x" to="6" dur="2s"/><set attributeName="rotate" to="45" dur="2s"/><set attributeName="textLength" to="40" dur="2s"/></text>
      <text><textPath id="tp" href="#guide" startOffset="2">C<set attributeName="startOffset" to="10" dur="2s"/></textPath></text>)svg");
    const auto text = textDoc.querySelector("#txt")->cast<SVGTextElement>();
    const auto textPath = textDoc.querySelector("#tp")->cast<SVGTextPathElement>();
    textDoc.setTime(1.0);
    auto expectedTextDoc = parseAnimated(R"svg(
      <defs><path id="guide" d="M0 10H32"/></defs>
      <text x="6" y="12" rotate="45" textLength="40">AB</text>
      <text><textPath href="#guide" startOffset="10">C</textPath></text>)svg");
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(textDoc), RenderDocumentWithActiveBackend(expectedTextDoc),
        "animated-text-and-textpath-active", editor::tests::PixelmatchIdentityParams());
    EXPECT_NEAR(ValueOrTestFailure(text.getStartPositionOfChar(0)).x, 6.0, 1e-3);
    EXPECT_GT(ValueOrTestFailure(text.getStartPositionOfChar(1)).x, 30.0);
    EXPECT_NEAR(ValueOrTestFailure(text.getRotationOfChar(0)), 45.0, 1e-3);
    EXPECT_GT(ValueOrTestFailure(textPath.getStartPositionOfChar(0)).x, 9.0);
    EXPECT_THAT(text.x(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));
    EXPECT_THAT(text.rotate(), testing::Optional(testing::DoubleEq(10.0)));
    EXPECT_THAT(text.textLength(), testing::Optional(LengthIs(20.0, Lengthd::Unit::None)));
    EXPECT_THAT(textPath.startOffset(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));
  }
}

}  // namespace

TEST(RendererAnimation, AnimatedAttributesDriveRenderingAndQueriesWhilePreservingAuthoredGetters) {
  VerifyAnimatedViewportSymbolAndPathLength();
  VerifyAnimatedPaintMaskClipAndMarker();
  VerifyAnimatedFilterAndTextIfSupported();
}

TEST(RendererAnimation, MutationsDuringActiveAttributeAnimationUpdateAuthoredBaseCleanly) {
  auto document = parseAnimated(R"svg(
    <defs>
      <pattern id="pat" x="0" y="0" width="16" height="16" patternUnits="userSpaceOnUse">
        <rect x="0" y="0" width="4" height="16" fill="black"/>
        <set attributeName="x" to="4" dur="2s"/>
      </pattern>
      <linearGradient id="lg" x1="2" x2="12" gradientUnits="userSpaceOnUse">
        <set attributeName="x1" to="0" dur="2s"/>
        <set attributeName="x2" to="16" dur="2s"/>
        <stop offset="0" stop-color="black"/>
      </linearGradient>
    </defs>
    <svg id="vp" width="16" height="16" viewBox="0 0 8 8">
      <rect width="16" height="16" fill="url(#pat)"/>
      <set attributeName="viewBox" to="0 0 4 4" dur="2s"/>
    </svg>
    <path id="pth" d="M0 2H16" stroke="url(#lg)" stroke-width="2" pathLength="100">
      <set attributeName="pathLength" to="50" dur="2s"/>
    </path>)svg");

  auto pattern = document.querySelector("#pat")->cast<SVGPatternElement>();
  auto linear = document.querySelector("#lg")->cast<SVGLinearGradientElement>();
  auto vp = document.querySelector("#vp")->cast<SVGSVGElement>();
  auto path = document.querySelector("#pth")->cast<SVGPathElement>();

  document.setTime(1.0);
  (void)RenderDocumentWithActiveBackend(document);
  EXPECT_THAT(pattern.x(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(linear.x1(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));
  EXPECT_THAT(linear.x2(), testing::Optional(LengthIs(12.0, Lengthd::Unit::None)));
  EXPECT_THAT(vp.viewBox(), testing::Optional(testing::Eq(Box2d::FromXYWH(0, 0, 8, 8))));
  EXPECT_THAT(path.pathLength(), testing::Optional(testing::DoubleEq(100.0)));

  pattern.setX(Lengthd(10.0));
  linear.setAttribute("x1", "4");
  linear.setX2(Lengthd(14.0));
  vp.removeAttribute("viewBox");
  path.removeAttribute("pathLength");

  EXPECT_THAT(pattern.x(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(linear.x1(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(linear.x2(), testing::Optional(LengthIs(14.0, Lengthd::Unit::None)));
  EXPECT_THAT(vp.viewBox(), testing::Eq(std::nullopt));
  EXPECT_THAT(path.pathLength(), testing::Eq(std::nullopt));

  document.setTime(3.0);
  auto expectedAfter = parseAnimated(R"svg(
    <rect x="10" y="0" width="4" height="16" fill="black"/>
    <path d="M0 2H16" stroke="black" stroke-width="2"/>)svg");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expectedAfter),
      "mutated-authored-base-after-animation", editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(pattern.x(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(linear.x1(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(linear.x2(), testing::Optional(LengthIs(14.0, Lengthd::Unit::None)));
  EXPECT_THAT(vp.viewBox(), testing::Eq(std::nullopt));
  EXPECT_THAT(path.pathLength(), testing::Eq(std::nullopt));
}

TEST(RendererAnimation, TextPathPositionAnimationKeepsAuthoredValueAndAcceptsEdits) {
  // Text on a path ignores x, so an animation of it changes nothing, including the getter.
  auto document = parseAnimated(R"svg(
    <defs><path id="guide" d="M0 10H32"/></defs>
    <text><textPath id="tp" href="#guide" x="2">C<set attributeName="x" to="9"
          dur="2s"/></textPath></text>)svg");
  auto textPath = document.querySelector("#tp")->cast<SVGTextPathElement>();

  document.setTime(1.0);
  (void)RenderDocumentWithActiveBackend(document);
  EXPECT_THAT(textPath.x(), testing::Optional(LengthIs(2.0, Lengthd::Unit::None)));

  textPath.setAttribute("x", "5");
  EXPECT_THAT(textPath.x(), testing::Optional(LengthIs(5.0, Lengthd::Unit::None)));
  textPath.removeAttribute("x");
  EXPECT_THAT(textPath.x(), testing::Eq(std::nullopt));

  document.setTime(3.0);
  (void)RenderDocumentWithActiveBackend(document);
  EXPECT_THAT(textPath.x(), testing::Eq(std::nullopt));
}

TEST(RendererAnimation, AnimatedNestedSvgAndUseWidthIgnoreCssSizingIncludingImportant) {
  auto doc = parseAnimated(R"svg(
    <defs>
      <symbol id="sym" viewBox="0 0 4 4" preserveAspectRatio="none">
        <rect width="4" height="4" fill="black"/>
      </symbol>
    </defs>
    <svg id="nested" y="0" width="4" height="4" style="width: 16px !important">
      <animate attributeName="width" to="12" dur="2s"/>
      <rect width="100%" height="100%" fill="black"/>
    </svg>
    <use id="u" href="#sym" y="8" width="4" height="4" style="width: 16px !important">
      <set attributeName="width" to="10" dur="2s"/>
    </use>)svg");

  doc.setTime(1.0);
  const auto nested = doc.querySelector("#nested")->cast<SVGSVGElement>();
  const auto use = doc.querySelector("#u")->cast<SVGUseElement>();
  const AsciiImage rendered = RendererTestUtils::renderToAsciiImage(doc);
  EXPECT_THAT(nested.width(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(nested.computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(use.width(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(use.computedWidth(), testing::Optional(LengthIs(10.0, Lengthd::Unit::None)));

  const AsciiImage expected = RendererTestUtils::renderToAsciiImage(R"svg(
    <rect x="0" y="0" width="8" height="4" fill="black"/>
    <rect x="0" y="8" width="10" height="4" fill="black"/>)svg");
  EXPECT_THAT(rendered.generated, testing::Eq(expected.generated));

  ParseWarningSink rootWarnings = ParseWarningSink::Disabled();
  auto rootImportantResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="10"
         style="width: 40px !important">
      <set attributeName="width" to="12" dur="2s"/>
    </svg>)svg",
                                                         rootWarnings);
  ASSERT_THAT(rootImportantResult, NoParseError());
  SVGDocument rootImportant = std::move(rootImportantResult).result();
  rootImportant.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(rootImportant, /*verbose=*/false, rootWarnings);
  EXPECT_THAT(rootImportant.svgElement().computedWidth(),
              testing::Optional(LengthIs(40.0, Lengthd::Unit::Px)));
  EXPECT_THAT(rootImportant.canvasSize(), Vector2Eq(40, 10));
}

TEST(RendererAnimationTests, SymbolCssTransformBaseWorksWhileFilterPrimitiveIgnoresCssSizing) {
  SVGDocument symbolDoc = instantiateSubtree(R"svg(
    <defs>
      <symbol id="sym" style="transform: matrix(1, 0, 0, 1, 4, 0)">
        <animateTransform attributeName="transform" type="translate" by="4 0" dur="2s"/>
      </symbol>
    </defs>)svg");
  symbolDoc.setTime(1.0);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(symbolDoc, /*verbose=*/false, warnings);
  const auto symbol = symbolDoc.querySelector("#sym");
  ASSERT_THAT(symbol, testing::Optional(testing::_));
  EXPECT_THAT(symbol->cast<SVGSymbolElement>().transform(),
              TransformEq(Transform2d::Translate({6.0, 0.0})));

  SVGDocument floodWithCss = instantiateSubtree(R"svg(
    <defs>
      <filter id="f" filterUnits="userSpaceOnUse" primitiveUnits="userSpaceOnUse"
              x="0" y="0" width="16" height="16">
        <feFlood flood-color="black" style="x: 8px !important; width: 4px !important">
          <animate attributeName="width" to="12" dur="2s"/>
        </feFlood>
      </filter>
    </defs>
    <rect width="16" height="16" filter="url(#f)"/>)svg");
  SVGDocument floodBaseline = instantiateSubtree(R"svg(
    <defs>
      <filter id="f" filterUnits="userSpaceOnUse" primitiveUnits="userSpaceOnUse"
              x="0" y="0" width="16" height="16">
        <feFlood flood-color="black">
          <animate attributeName="width" to="12" dur="2s"/>
        </feFlood>
      </filter>
    </defs>
    <rect width="16" height="16" filter="url(#f)"/>)svg");
  floodWithCss.setTime(1.0);
  floodBaseline.setTime(1.0);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(floodWithCss).generated,
              testing::Eq(RendererTestUtils::renderToAsciiImage(floodBaseline).generated));
}

/// Interpolation starts from the XML `var()` value of an attribute that CSS may not set.
TEST(RendererAnimation, SizedElementAnimationBaseUsesXmlVariableAttributes) {
  auto doc = parseAnimated(R"svg(
    <g style="--w: 4">
      <svg id="nested" width="var(--w)" height="4">
        <animate attributeName="width" to="12" dur="2s"/>
      </svg>
      <use id="use" height="4">
        <animate attributeName="width" to="12" dur="2s"/>
      </use>
    </g>)svg");
  EXPECT_THAT(doc.querySelector("#use")->trySetPresentationAttribute("width", "var(--w)"),
              ParseResultIs(true));
  doc.setTime(1.0);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(doc, /*verbose=*/false, warnings);
  EXPECT_THAT(doc.querySelector("#nested")->cast<SVGSVGElement>().computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(doc.querySelector("#use")->cast<SVGUseElement>().computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
}

TEST(RendererAnimation, SymbolAnimationBaseUsesXmlVariableAttributes) {
  auto doc = parseAnimated(R"svg(
    <symbol id="symbol" height="4" style="--w: 4">
      <animate attributeName="x" to="12" dur="2s"/>
      <animate attributeName="width" to="12" dur="2s"/>
    </symbol>)svg");
  EXPECT_THAT(doc.querySelector("#symbol")->trySetPresentationAttribute("x", "var(--w)"),
              ParseResultIs(true));
  EXPECT_THAT(doc.querySelector("#symbol")->trySetPresentationAttribute("width", "var(--w)"),
              ParseResultIs(true));
  doc.setTime(1.0);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(doc, /*verbose=*/false, warnings);
  const EntityHandle symbol = doc.querySelector("#symbol")->entityHandle();
  const auto presented =
      components::PresentedSizedElementProperties(*symbol.registry(), symbol.entity());
  EXPECT_THAT(presented.x.get(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(presented.width.get(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
}

TEST(RendererAnimation, SizedElementAnimationBaseKeepsXmlVariableUnderIgnoredCss) {
  auto doc = parseAnimated(R"svg(
    <style>use { width: 16px !important }</style>
    <g style="--w: 4">
      <svg id="nested" width="var(--w)" height="4" style="width: 16px !important">
        <animate attributeName="width" to="12" dur="2s"/>
      </svg>
      <use id="use" height="4">
        <animate attributeName="width" to="12" dur="2s"/>
      </use>
    </g>)svg");
  EXPECT_THAT(doc.querySelector("#use")->trySetPresentationAttribute("width", "var(--w)"),
              ParseResultIs(true));
  doc.setTime(1.0);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(doc, /*verbose=*/false, warnings);
  EXPECT_THAT(doc.querySelector("#nested")->cast<SVGSVGElement>().computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(doc.querySelector("#use")->cast<SVGUseElement>().computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
}

/// An animated size replaces the `var()` value it starts from in the `<use>` instance's viewport.
TEST(RendererAnimation, UseInstanceViewportAnimatesFromXmlVariable) {
  auto doc = parseAnimated(R"svg(
    <symbol id="symbol"><rect width="100%" height="100%"/></symbol>
    <use id="use" href="#symbol" width="var(--w)" height="4" style="--w: 4">
      <animate attributeName="width" to="12" dur="2s"/>
    </use>)svg");
  const auto width = [&doc](double time) {
    doc.setTime(time);
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    RendererUtils::prepareDocumentForRendering(doc, /*verbose=*/false, warnings);
    return doc.querySelector("#use")->cast<SVGUseElement>().getBBox().width();
  };
  EXPECT_THAT(width(0.0), testing::DoubleNear(4.0, 1e-9));
  EXPECT_THAT(width(1.0), testing::DoubleNear(8.0, 1e-9));
  EXPECT_THAT(width(3.0), testing::DoubleNear(4.0, 1e-9));
}

/// `auto` is a value of `width`, `height`, `rx` and `ry`. SVG 2 has no value between `auto` and a
/// length, so an animation between them is discrete.
TEST_P(RendererAnimatedAuto, DrawsLikeTheAttribute) {
  const AnimatedAutoCase& item = GetParam();
  auto document = parseAnimated(item.animated);
  document.setTime(item.time);
  auto expected = parseAnimated(item.expected);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                       RenderDocumentWithActiveBackend(expected), item.name,
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(
    Set, RendererAnimatedAuto,
    testing::Values(
        AnimatedAutoCase{"RectWidth",
                         "<rect width='4' height='9'><set attributeName='width' to='auto'/></rect>",
                         ""},
        AnimatedAutoCase{
            "RectHeight",
            "<rect width='4' height='9'><set attributeName='height' to='auto'/></rect>", ""},
        AnimatedAutoCase{"RectAfterTheEnd",
                         "<rect width='4' height='9'>"
                         "<set attributeName='width' to='auto' dur='2s'/></rect>",
                         "<rect width='4' height='9'/>", 3.0},
        AnimatedAutoCase{"RectImportantStyle",
                         "<rect height='9' style='width: 4px !important'>"
                         "<set attributeName='width' to='auto'/></rect>",
                         "<rect width='4' height='9'/>"},
        AnimatedAutoCase{"RectInUse",
                         "<defs><rect id='r' width='4' height='9'>"
                         "<set attributeName='width' to='auto'/></rect></defs><use href='#r'/>",
                         ""},
        AnimatedAutoCase{"RectOtherSpelling",
                         "<rect width='4' height='9'><set attributeName='width' to=' AUTO '/>"
                         "</rect>",
                         ""},
        AnimatedAutoCase{"UseWidth",
                         "<symbol id='s' width='8' height='6'><rect width='16' height='16'/>"
                         "</symbol><use href='#s' width='4' height='4'>"
                         "<set attributeName='width' to='auto'/></use>",
                         "<rect width='8' height='4'/>"},
        AnimatedAutoCase{"UseHeight",
                         "<symbol id='s' width='8' height='6'><rect width='16' height='16'/>"
                         "</symbol><use href='#s' width='4' height='4'>"
                         "<set attributeName='height' to=' AUTO '/></use>",
                         "<rect width='4' height='6'/>"},
        AnimatedAutoCase{"SvgWidth",
                         "<svg width='4' height='4'><set attributeName='width' to='auto'/>"
                         "<rect width='100%' height='100%'/></svg>",
                         "<rect width='16' height='4'/>"},
        AnimatedAutoCase{"SvgHeight",
                         "<svg width='4' height='4'><set attributeName='height' to='auto'/>"
                         "<rect width='100%' height='100%'/></svg>",
                         "<rect width='4' height='16'/>"},
        AnimatedAutoCase{"SvgAfterTheEnd",
                         "<svg width='4' height='4'>"
                         "<set attributeName='width' to='auto' dur='2s'/>"
                         "<rect width='100%' height='100%'/></svg>",
                         "<rect width='4' height='4'/>", 3.0},
        AnimatedAutoCase{"ImageWidth",
                         "<image width='8' height='4' href='" + std::string(kTinyPngDataUrl) +
                             "'><set attributeName='width' to='auto'/></image>",
                         "<image height='4' href='" + std::string(kTinyPngDataUrl) + "'/>"},
        AnimatedAutoCase{"ImageHeight",
                         "<image width='4' height='8' href='" + std::string(kTinyPngDataUrl) +
                             "'><set attributeName='height' to='auto'/></image>",
                         "<image width='4' href='" + std::string(kTinyPngDataUrl) + "'/>"},
        AnimatedAutoCase{"RectRx",
                         "<rect width='16' height='16' rx='1' ry='8'>"
                         "<set attributeName='rx' to='auto'/></rect>",
                         "<rect width='16' height='16' rx='8' ry='8'/>"},
        AnimatedAutoCase{"RectRy",
                         "<rect width='16' height='16' rx='8' ry='1'>"
                         "<set attributeName='ry' to='auto'/></rect>",
                         "<rect width='16' height='16' rx='8' ry='8'/>"},
        AnimatedAutoCase{"RectRxFollowsAnimatedRy",
                         "<rect width='16' height='16' rx='1' ry='2'>"
                         "<set attributeName='rx' to='auto'/><set attributeName='ry' to='8'/>"
                         "</rect>",
                         "<rect width='16' height='16' rx='8' ry='8'/>"},
        AnimatedAutoCase{"RectBothRadii",
                         "<rect width='16' height='16' rx='8' ry='8'>"
                         "<set attributeName='rx' to='auto'/><set attributeName='ry' to='auto'/>"
                         "</rect>",
                         "<rect width='16' height='16'/>"},
        AnimatedAutoCase{"EllipseRx",
                         "<ellipse cx='8' cy='8' rx='2' ry='6'>"
                         "<set attributeName='rx' to='auto'/></ellipse>",
                         "<ellipse cx='8' cy='8' rx='6' ry='6'/>"},
        AnimatedAutoCase{"EllipseRy",
                         "<ellipse cx='8' cy='8' rx='6' ry='2'>"
                         "<set attributeName='ry' to='auto'/></ellipse>",
                         "<ellipse cx='8' cy='8' rx='6' ry='6'/>"},
        AnimatedAutoCase{"InvalidForRectX",
                         "<rect x='3' width='4' height='9'><set attributeName='x' to='auto'/>"
                         "</rect>",
                         "<rect x='3' width='4' height='9'/>"},
        AnimatedAutoCase{"InvalidForSvgX",
                         "<svg x='3' width='4' height='4'><set attributeName='x' to='auto'/>"
                         "<rect width='100%' height='100%'/></svg>",
                         "<rect x='3' width='4' height='4'/>"},
        AnimatedAutoCase{"InvalidForCircleR",
                         "<circle cx='8' cy='8' r='4'><set attributeName='r' to='auto'/></circle>",
                         "<circle cx='8' cy='8' r='4'/>"}),
    AnimatedAutoCaseName);

INSTANTIATE_TEST_SUITE_P(
    Animate, RendererAnimatedAuto,
    testing::Values(
        AnimatedAutoCase{"RectListFirst",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' values='8;auto;4' dur='6s'/></rect>",
                         "<rect width='8' height='9'/>", 1.0},
        AnimatedAutoCase{"RectListSecond",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' values='8;auto;4' dur='6s'/></rect>",
                         "", 3.0},
        AnimatedAutoCase{"RectListThird",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' values='8;auto;4' dur='6s'/></rect>",
                         "<rect width='4' height='9'/>", 5.0},
        AnimatedAutoCase{"SvgListFirst",
                         "<svg width='2' height='4'>"
                         "<animate attributeName='width' values='8;auto;4' dur='6s'/>"
                         "<rect width='100%' height='100%'/></svg>",
                         "<rect width='8' height='4'/>", 1.0},
        AnimatedAutoCase{"SvgListSecond",
                         "<svg width='2' height='4'>"
                         "<animate attributeName='width' values='8;auto;4' dur='6s'/>"
                         "<rect width='100%' height='100%'/></svg>",
                         "<rect width='16' height='4'/>", 3.0},
        AnimatedAutoCase{"RectFromLengthFirstHalf",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' from='8' to='auto' dur='4s'/></rect>",
                         "<rect width='8' height='9'/>", 1.0},
        AnimatedAutoCase{"RectFromLengthSecondHalf",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' from='8' to='auto' dur='4s'/></rect>",
                         "", 3.0},
        AnimatedAutoCase{"RectFromAutoFirstHalf",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' from='auto' to='8' dur='4s'/></rect>",
                         "", 1.0},
        AnimatedAutoCase{"RectFromAutoSecondHalf",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' from='auto' to='8' dur='4s'/></rect>",
                         "<rect width='8' height='9'/>", 3.0},
        // A discrete `to` animation shows the underlying value for the first half.
        AnimatedAutoCase{"RectToAutoFirstHalf",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' to='auto' dur='4s'/></rect>",
                         "<rect width='2' height='9'/>", 1.0},
        AnimatedAutoCase{"RectToAutoSecondHalf",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' to='auto' dur='4s'/></rect>",
                         "", 3.0},
        AnimatedAutoCase{"SvgToLengthFromAutoFirstHalf",
                         "<svg width='auto' height='4'><rect width='100%' height='100%'/>"
                         "<animate attributeName='width' to='8' dur='4s'/></svg>",
                         "<rect width='16' height='4'/>", 1.0},
        AnimatedAutoCase{"SvgToLengthFromAutoSecondHalf",
                         "<svg width='auto' height='4'><rect width='100%' height='100%'/>"
                         "<animate attributeName='width' to='8' dur='4s'/></svg>",
                         "<rect width='8' height='4'/>", 3.0},
        AnimatedAutoCase{"RectByAutoIsInvalid",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' from='8' by='auto' dur='4s'/></rect>",
                         "<rect width='2' height='9'/>", 1.0},
        AnimatedAutoCase{"RectAdditiveAutoReplaces",
                         "<rect width='2' height='9'><animate attributeName='width' "
                         "values='8;auto' additive='sum' dur='4s'/></rect>",
                         "", 3.0},
        AnimatedAutoCase{"RectAccumulatesLengthOnly",
                         "<rect width='2' height='9'><animate attributeName='width' "
                         "values='auto;4' accumulate='sum' dur='4s' repeatCount='2'/></rect>",
                         "<rect width='8' height='9'/>", 7.0},
        AnimatedAutoCase{"RectByAboveAuto",
                         "<rect width='2' height='9'><set attributeName='width' to='auto'/>"
                         "<animate attributeName='width' by='8' dur='2s'/></rect>",
                         "<rect width='4' height='9'/>", 1.0},
        AnimatedAutoCase{"RectAutoAboveLength",
                         "<rect width='2' height='9'>"
                         "<animate attributeName='width' by='8' dur='2s'/>"
                         "<set attributeName='width' to='auto'/></rect>",
                         "", 1.0},
        // The radius starts from the 4 that `auto` stands for.
        AnimatedAutoCase{"RadiusByAboveAuto",
                         "<rect width='16' height='16' rx='1' ry='4'>"
                         "<set attributeName='rx' to='auto'/>"
                         "<animate attributeName='rx' by='4' dur='2s'/></rect>",
                         "<rect width='16' height='16' rx='6' ry='4'/>", 1.0}),
    AnimatedAutoCaseName);

/// The computed size is `auto` too, on the elements where it depends on something else.
TEST(RendererAnimation, ComputedSizeFollowsAnimatedAuto) {
  auto document = parseAnimated(R"svg(
    <svg id="svg" width="4" height="4"><set attributeName="width" to="auto" dur="2s"/></svg>
    <use id="use" width="4" height="4"><set attributeName="width" to="auto" dur="2s"/></use>
    <image id="image" width="4" height="4"><set attributeName="width" to="auto" dur="2s"/></image>
    <foreignObject id="object" width="4" height="4">
      <set attributeName="width" to="auto" dur="2s"/>
    </foreignObject>)svg");
  const auto widths = [&] {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
    return std::vector<std::optional<Lengthd>>{
        document.querySelector("#svg")->cast<SVGSVGElement>().computedWidth(),
        document.querySelector("#use")->cast<SVGUseElement>().computedWidth(),
        document.querySelector("#image")->cast<SVGImageElement>().computedWidth(),
        document.querySelector("#object")->cast<SVGForeignObjectElement>().computedWidth()};
  };
  document.setTime(1.0);
  EXPECT_THAT(widths(), testing::Each(testing::Eq(std::nullopt)));
  document.setTime(3.0);
  EXPECT_THAT(widths(), testing::Each(testing::Optional(LengthIs(4.0, Lengthd::Unit::None))));
}

/// The animated position and size accept what the attributes accept: comments, escapes in a unit,
/// and nothing after the value.
TEST(RendererAnimation, AnimatedSizeUsesTheAttributeSyntax) {
  const auto animate = [](std::string_view element, std::string_view value) {
    std::string source = "<" + std::string(element) + " id='a' x='4' y='4' width='4' height='4'>";
    for (const std::string_view name : {"x", "y", "width", "height"}) {
      source += "<set attributeName='" + std::string(name) + "' to='" + std::string(value) + "'/>";
    }
    return parseAnimated(source + "</" + std::string(element) + ">");
  };
  const auto lengths = [](SVGDocument document) {
    document.setTime(1.0);
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
    const auto read = [](auto element) {
      return std::vector<std::optional<Lengthd>>{element.computedX(), element.computedY(),
                                                 element.computedWidth(), element.computedHeight()};
    };
    const SVGElement element = document.querySelector("#a").value();
    if (element.isa<SVGSVGElement>()) {
      return read(element.cast<SVGSVGElement>());
    }
    return element.isa<SVGUseElement>() ? read(element.cast<SVGUseElement>())
                                        : read(element.cast<SVGImageElement>());
  };
  for (const std::string_view element : {"svg", "use", "image"}) {
    SCOPED_TRACE(element);
    EXPECT_THAT(lengths(animate(element, R"(9\mm)")),
                testing::Each(testing::Optional(LengthIs(9.0, Lengthd::Unit::Mm))));
    EXPECT_THAT(lengths(animate(element, "/**/9")),
                testing::Each(testing::Optional(LengthIs(9.0, Lengthd::Unit::None))));
    EXPECT_THAT(lengths(animate(element, "9 foo")),
                testing::Each(testing::Optional(LengthIs(4.0, Lengthd::Unit::None))));
  }
}

/// A root size of `auto` fills the canvas.
TEST(RendererAnimation, RootSizeFollowsAnimatedAuto) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="10">
      <set attributeName="width" to="auto" dur="2s"/>
    </svg>)svg",
                                            warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();
  document.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(document.svgElement().computedWidth(), testing::Eq(std::nullopt));
  document.setTime(3.0);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(document.svgElement().computedWidth(),
              testing::Optional(LengthIs(20.0, Lengthd::Unit::None)));
}

/// An element whose \p attribute is animated from \p base, and the static value that draws the
/// same.
struct AnimatedRangeCase {
  std::string open;          ///< Element up to the animated attribute.
  std::string attribute;     ///< Animated attribute.
  std::string base;          ///< Value without animation.
  std::string expected;      ///< Static value that the animation draws like at its end.
  std::string animation;     ///< Attributes of the `animate` element.
  std::string content = "";  ///< Other children of the element.
  std::string after = "";    ///< Markup after the element.
};

/// \ref AnimatedRangeCase::expected applies when all layers are combined. A value from an offset is
/// brought into the range of the property; an invalid literal is not.
/// See https://www.w3.org/TR/css-values-4/#combining-range.
TEST(RendererAnimation, CombinedValueIsClampedToTheRangeOfTheProperty) {
  const std::string line = "<path d='M2 8H14' stroke='black' fill='none' ";
  const std::string bend = "<path d='M3 13L8 5L13 13' stroke='black' stroke-width='3' fill='none' ";
  const std::string rect = "<rect width='12' height='12' ry='5' ";
  const std::string ellipse = "<ellipse cx='8' cy='8' rx='6' ";
  const std::string image =
      "<image height='4' preserveAspectRatio='none' href='" + std::string(kTinyPngDataUrl) + "' ";
  const std::string gradient =
      "<radialGradient id='g' gradientUnits='userSpaceOnUse' cx='8' cy='8' ";
  const std::string stops = "<stop stop-color='white'/><stop offset='1' stop-color='gray'/>";
  const std::string gradientUser = "<rect width='16' height='16' fill='url(#g)'/>";
  const std::string marker = "<marker id='m' markerUnits='userSpaceOnUse' ";
  const std::string markerContent = "<rect width='2' height='2'/>";
  const std::string markerUser = "<path d='M4 4H12' stroke='none' marker-start='url(#m)'/>";
  const AnimatedRangeCase cases[] = {
      {line, "stroke-width", "4", "0", "by='-10'"},
      {line, "stroke-width", "4", "0", "from='4' by='-10'"},
      {line, "stroke-width", "4", "0", "values='-10;-10' additive='sum'"},
      {line, "stroke-width", "4", "4", "from='4' to='-10'"},
      {bend, "stroke-miterlimit", "4", "0", "by='-10'"},
      {line + "stroke-width='4' ", "stroke-dasharray", "4 2", "0 3", "by='-10 1'"},
      {rect, "rx", "5", "0", "by='-10'"},
      {rect, "rx", "5", "-10", "from='5' to='-10'"},
      {ellipse, "ry", "3", "0", "by='-10'"},
      {"<circle cx='8' cy='8' ", "r", "5", "0", "by='-10'"},
      {"<rect height='4' ", "width", "9", "0", "by='-20'"},
      {image, "width", "9", "0", "by='-20'"},
      {"<rect width='4' height='4' ", "x", "8", "-2", "by='-10'"},
      {line, "stroke-width", "4", "0", "values='4;-3' accumulate='sum' repeatCount='2'"},
      {gradient, "r", "7", "0", "by='-10'", stops, gradientUser},
      {gradient + "r='7' ", "fr", "3", "0", "by='-10'", stops, gradientUser},
      {marker, "markerWidth", "2", "0", "by='-10'", markerContent, markerUser},
      {marker, "markerHeight", "2", "0", "by='-10'", markerContent, markerUser},
  };
  const auto draw = [](const AnimatedRangeCase& item, const std::string& value,
                       const std::string& children) {
    const std::string tag = item.open.substr(1, item.open.find(' ') - 1);
    SVGDocument document = parseAnimated(item.open + item.attribute + "='" + value + "'>" +
                                         children + item.content + "</" + tag + ">" + item.after);
    document.setTime(2.0);
    return RenderDocumentWithActiveBackend(document);
  };
  const auto animate = [](const AnimatedRangeCase& item, const std::string& attributes) {
    return "<animate attributeName='" + item.attribute + "' dur='1s' fill='freeze' " + attributes +
           "/>";
  };
  auto countChangedPixels = editor::tests::PixelmatchIdentityParams();
  countChangedPixels.maxMismatchedPixels = std::numeric_limits<int>::max();
  for (const AnimatedRangeCase& item : cases) {
    SCOPED_TRACE(item.open + item.attribute + " " + item.animation);
    editor::tests::CompareBitmapToBitmap(
        draw(item, item.base, animate(item, item.animation)), draw(item, item.expected, ""),
        "animated-range-" + item.attribute, editor::tests::PixelmatchIdentityParams());
    if (item.expected == "0") {
      int changedPixels = 0;
      editor::tests::CompareBitmapToBitmap(draw(item, item.base, ""), draw(item, item.expected, ""),
                                           "animated-range-base-" + item.attribute,
                                           countChangedPixels, &changedPixels);
      EXPECT_THAT(changedPixels, testing::Gt(0)) << "the value without animation draws differently";
    }
  }
  SVGDocument lastStop = parseAnimated("<rect width='16' height='16' fill='gray'/>");
  editor::tests::CompareBitmapToBitmap(
      draw({gradient, "r", "7", "", "", stops, gradientUser}, "7",
           "<animate attributeName='r' by='-10' dur='1s' fill='freeze'/>"),
      RenderDocumentWithActiveBackend(lastStop), "animated-range-last-stop",
      editor::tests::PixelmatchIdentityParams());
  // A higher layer adds to the unclamped value.
  for (const AnimatedRangeCase& item : {cases[0], cases[6], cases[8], cases[11]}) {
    SCOPED_TRACE(item.attribute + " in two layers");
    const std::string sum = std::to_string(std::stoi(item.base) - 2);
    editor::tests::CompareBitmapToBitmap(
        draw(item, item.base, animate(item, "by='-20'") + animate(item, "by='18'")),
        draw(item, sum, ""), "animated-range-layers-" + item.attribute,
        editor::tests::PixelmatchIdentityParams());
  }
  // Halfway between a layer below zero and its own value, a `to` animation can be below zero too.
  for (const AnimatedRangeCase& item : cases) {
    if (!item.animation.starts_with("by=") || item.attribute == "x" ||
        item.attribute == "stroke-dasharray") {
      continue;
    }
    for (const std::string_view upper :
         {"begin='1s' dur='2s'", "begin='1s' dur='2s' end='2s' fill='freeze'"}) {
      SCOPED_TRACE(item.open + item.attribute + " below a to animation with " + std::string(upper));
      const std::string to = "<animate attributeName='" + item.attribute + "' to='" + item.base +
                             "' " + std::string(upper) + "/>";
      editor::tests::CompareBitmapToBitmap(
          draw(item, item.base, animate(item, "by='-40'") + to), draw(item, "0", ""),
          "animated-range-to-" + item.attribute, editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// \see CombinedValueIsClampedToTheRangeOfTheProperty
TEST(RendererAnimation, CombinedFontSizeIsClampedToZero) {
  const auto draw = [](std::string_view animations) {
    SVGDocument document = parseAnimated("<g font-size='14'>" + std::string(animations) +
                                         "<rect width='1em' height='4'/></g>");
    document.setTime(2.0);
    return RendererTestUtils::renderToAsciiImage(document).generated;
  };
  const std::string empty = RendererTestUtils::renderToAsciiImage("").generated;
  const std::string by = "<animate attributeName='font-size' by='-40' dur='1s' fill='freeze'/>";
  EXPECT_THAT(draw(""), testing::Ne(empty));
  EXPECT_THAT(draw(by), testing::Eq(empty));
  const std::string to = "<animate attributeName='font-size' to='14' begin='1s' dur='2s'/>";
  EXPECT_THAT(draw(by + to), testing::Eq(empty));
  // Halfway from 14 - 40 to 14 is -6, and the last layer adds 10.
  SVGDocument four = parseAnimated("<rect width='4' height='4'/>");
  EXPECT_THAT(
      draw(by + to +
           "<animate attributeName='font-size' by='10' begin='1s' dur='1s' fill='freeze'/>"),
      testing::Eq(RendererTestUtils::renderToAsciiImage(four).generated));
}

}  // namespace donner::svg
