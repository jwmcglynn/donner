/// @file
/// Typed geometry setters of rect, circle, ellipse, line, polygon and polyline, called after the
/// document was drawn.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGEllipseElement.h"
#include "donner/svg/SVGLineElement.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGPolylineElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::svg {
namespace {

using components::DirtyFlagsComponent;

/// A typed setter that changes the geometry of a shape, and the markup with the same final value.
/// The string views refer to string literals, which live as long as the program.
struct ShapeSetterCase {
  std::string_view name;    ///< Test name.
  std::string_view before;  ///< Shape element in the first drawing.
  std::string_view after;   ///< Shape element with the value that \ref set sets.
  void (*set)(SVGElement);  ///< Calls the setter.
};

/// Names the case in test output instead of dumping its bytes.
void PrintTo(const ShapeSetterCase& testCase, std::ostream* os) {
  *os << testCase.name;
}

constexpr std::string_view kRectShape = "<rect x='8' y='8' width='24' height='32'/>";
constexpr std::string_view kCircleShape = "<circle cx='24' cy='24' r='12'/>";
constexpr std::string_view kEllipseShape = "<ellipse cx='24' cy='24' rx='16' ry='8'/>";
constexpr std::string_view kLineShape = "<line x1='8' y1='8' x2='40' y2='24' stroke='black'/>";

constexpr ShapeSetterCase kShapeSetterCases[] = {
    {"RectX", kRectShape, "<rect x='20' y='8' width='24' height='32'/>",
     [](SVGElement shape) { shape.cast<SVGRectElement>().setX(Lengthd(20)); }},
    {"RectY", kRectShape, "<rect x='8' y='20' width='24' height='32'/>",
     [](SVGElement shape) { shape.cast<SVGRectElement>().setY(Lengthd(20)); }},
    {"RectWidth", kRectShape, "<rect x='8' y='8' width='48' height='32'/>",
     [](SVGElement shape) { shape.cast<SVGRectElement>().setWidth(Lengthd(48)); }},
    {"RectHeight", kRectShape, "<rect x='8' y='8' width='24' height='48'/>",
     [](SVGElement shape) { shape.cast<SVGRectElement>().setHeight(Lengthd(48)); }},
    {"RectRx", kRectShape, "<rect x='8' y='8' width='24' height='32' rx='8'/>",
     [](SVGElement shape) { shape.cast<SVGRectElement>().setRx(Lengthd(8)); }},
    {"RectRy", kRectShape, "<rect x='8' y='8' width='24' height='32' ry='8'/>",
     [](SVGElement shape) { shape.cast<SVGRectElement>().setRy(Lengthd(8)); }},
    {"CircleCx", kCircleShape, "<circle cx='40' cy='24' r='12'/>",
     [](SVGElement shape) { shape.cast<SVGCircleElement>().setCx(Lengthd(40)); }},
    {"CircleCy", kCircleShape, "<circle cx='24' cy='40' r='12'/>",
     [](SVGElement shape) { shape.cast<SVGCircleElement>().setCy(Lengthd(40)); }},
    {"CircleR", kCircleShape, "<circle cx='24' cy='24' r='20'/>",
     [](SVGElement shape) { shape.cast<SVGCircleElement>().setR(Lengthd(20)); }},
    {"EllipseCx", kEllipseShape, "<ellipse cx='40' cy='24' rx='16' ry='8'/>",
     [](SVGElement shape) { shape.cast<SVGEllipseElement>().setCx(Lengthd(40)); }},
    {"EllipseCy", kEllipseShape, "<ellipse cx='24' cy='40' rx='16' ry='8'/>",
     [](SVGElement shape) { shape.cast<SVGEllipseElement>().setCy(Lengthd(40)); }},
    {"EllipseRx", kEllipseShape, "<ellipse cx='24' cy='24' rx='20' ry='8'/>",
     [](SVGElement shape) { shape.cast<SVGEllipseElement>().setRx(Lengthd(20)); }},
    {"EllipseRy", kEllipseShape, "<ellipse cx='24' cy='24' rx='16' ry='20'/>",
     [](SVGElement shape) { shape.cast<SVGEllipseElement>().setRy(Lengthd(20)); }},
    {"LineX1", kLineShape, "<line x1='24' y1='8' x2='40' y2='24' stroke='black'/>",
     [](SVGElement shape) { shape.cast<SVGLineElement>().setX1(Lengthd(24)); }},
    {"LineY1", kLineShape, "<line x1='8' y1='40' x2='40' y2='24' stroke='black'/>",
     [](SVGElement shape) { shape.cast<SVGLineElement>().setY1(Lengthd(40)); }},
    {"LineX2", kLineShape, "<line x1='8' y1='8' x2='56' y2='24' stroke='black'/>",
     [](SVGElement shape) { shape.cast<SVGLineElement>().setX2(Lengthd(56)); }},
    {"LineY2", kLineShape, "<line x1='8' y1='8' x2='40' y2='56' stroke='black'/>",
     [](SVGElement shape) { shape.cast<SVGLineElement>().setY2(Lengthd(56)); }},
    {"PolygonPoints", "<polygon points='8,8 40,8 40,40'/>", "<polygon points='8,8 56,8 56,56'/>",
     [](SVGElement shape) {
       shape.cast<SVGPolygonElement>().setPoints({{8, 8}, {56, 8}, {56, 56}});
     }},
    {"PolylinePoints", "<polyline points='8,8 40,8 40,40'/>", "<polyline points='8,8 56,8 56,56'/>",
     [](SVGElement shape) {
       shape.cast<SVGPolylineElement>().setPoints({{8, 8}, {56, 8}, {56, 56}});
     }},
};

class ShapeSetterTests : public testing::TestWithParam<ShapeSetterCase> {
protected:
  static SVGDocument Parse(std::string_view shape) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='64'>" + std::string(shape) +
            "</svg>",
        warnings);
    EXPECT_THAT(parsed, NoParseError());
    return std::move(parsed).result();
  }

  static RendererBitmap Render(SVGDocument& document) {
    Renderer renderer;
    renderer.draw(document);
    return renderer.takeSnapshot();
  }
};

TEST_P(ShapeSetterTests, SetterAfterADrawChangesTheNextDrawing) {
  SVGDocument document = Parse(GetParam().before);
  Render(document);
  const std::optional<SVGElement> shape = document.svgElement().firstChild();
  ASSERT_THAT(shape, testing::Optional(testing::_));

  GetParam().set(*shape);

  SVGDocument expected = Parse(GetParam().after);
  editor::tests::CompareBitmapToBitmap(Render(document), Render(expected), GetParam().name,
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(ShapeSetterTests, SetterAfterADrawMarksTheShape) {
  SVGDocument document = Parse(GetParam().before);
  Render(document);
  const std::optional<SVGElement> shape = document.svgElement().firstChild();
  ASSERT_THAT(shape, testing::Optional(testing::_));
  ASSERT_THAT(shape->entityHandle().try_get<DirtyFlagsComponent>(), testing::IsNull());

  GetParam().set(*shape);

  // The compositor reads these flags to find the layers that it has to draw again.
  const auto* dirty = shape->entityHandle().try_get<DirtyFlagsComponent>();
  ASSERT_THAT(dirty, testing::NotNull());
  EXPECT_TRUE(dirty->test(DirtyFlagsComponent::RenderInstance));
  EXPECT_TRUE(dirty->test(DirtyFlagsComponent::Shape | DirtyFlagsComponent::Style));
}

INSTANTIATE_TEST_SUITE_P(AllShapes, ShapeSetterTests, testing::ValuesIn(kShapeSetterCases),
                         [](const testing::TestParamInfo<ShapeSetterCase>& info) {
                           return std::string(info.param.name);
                         });

}  // namespace
}  // namespace donner::svg
