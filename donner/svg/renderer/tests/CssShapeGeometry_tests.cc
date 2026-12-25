/// @file
/// A `rect`, `circle` or `ellipse` that takes its geometry only from CSS, with no geometry
/// attribute, renders like one with the same geometry in attributes, both when parsed and when the
/// style is set at runtime.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg {
namespace {

using testing::Optional;

/// Renders a document that has the content \p body.
RendererBitmap RenderBody(std::string_view body) {
  SVGDocument document = instantiateSubtree(body);
  return RenderDocumentWithActiveBackend(document);
}

/// A shape, with its geometry written as CSS declarations and as attributes.
struct Shape {
  const char* tag;           //!< Element name.
  const char* declarations;  //!< Geometry as CSS declarations.
  const char* attributes;    //!< The same geometry as attributes.
};

constexpr Shape kShapes[] = {
    {"rect", "x: 3px; y: 4px; width: 9px; height: 7px", "x='3' y='4' width='9' height='7'"},
    {"circle", "cx: 7px; cy: 8px; r: 5px", "cx='7' cy='8' r='5'"},
    {"ellipse", "cx: 7px; cy: 8px; rx: 6px; ry: 4px", "cx='7' cy='8' rx='6' ry='4'"},
};

/// The element \p tag with \p attributes, filled blue.
std::string Element(std::string_view tag, std::string_view attributes) {
  return "<" + std::string(tag) + " id='s' fill='blue' " + std::string(attributes) + "/>";
}

/// A document as authored, and the document authored with geometry attributes.
struct GeometryCase {
  std::string name;      //!< Test name suffix and comparison label.
  std::string body;      //!< Document content as authored.
  std::string expected;  //!< The same content with geometry attributes.
};

void PrintTo(const GeometryCase& value, std::ostream* os) {
  *os << value.name;
}

std::vector<GeometryCase> GeometryCases() {
  std::vector<GeometryCase> cases;
  for (const Shape& shape : kShapes) {
    const std::string tag = shape.tag;
    const std::string rule = "<style>" + tag + " { " + shape.declarations + " }</style>";
    const std::string expected = Element(tag, shape.attributes);
    cases.push_back({tag + "_StyleSheet", rule + Element(tag, ""), expected});
    cases.push_back({tag + "_StyleAttribute",
                     Element(tag, "style='" + std::string(shape.declarations) + "'"), expected});
    cases.push_back({tag + "_Use",
                     rule + "<defs>" + Element(tag, "") + "</defs><use href='#s' x='1'/>",
                     "<defs>" + expected + "</defs><use href='#s' x='1'/>"});
    cases.push_back({tag + "_ClipPath",
                     rule + "<clipPath id='c'>" + Element(tag, "") +
                         "</clipPath><path d='M0 0H16V16H0Z' clip-path='url(#c)'/>",
                     "<clipPath id='c'>" + expected +
                         "</clipPath><path d='M0 0H16V16H0Z' clip-path='url(#c)'/>"});
  }

  cases.push_back({"rect_Percentage",
                   Element("rect", "style='x: 25%; y: 12.5%; width: 50%; height: 75%'"),
                   Element("rect", "x='25%' y='12.5%' width='50%' height='75%'")});
  cases.push_back({"circle_Percentage", Element("circle", "style='cx: 50%; cy: 50%; r: 25%'"),
                   Element("circle", "cx='50%' cy='50%' r='25%'")});
  cases.push_back({"rect_ViewportUnits", Element("rect", "style='width: 50vw; height: 25vh'"),
                   Element("rect", "width='50vw' height='25vh'")});
  cases.push_back({"rect_CornerRadius",
                   Element("rect", "style='width: 12px; height: 12px; rx: 4px'"),
                   Element("rect", "width='12' height='12' rx='4'")});
  cases.push_back({"rect_VariableInStyle",
                   Element("rect", "style='--l: 9px; width: var(--l); height: var(--l)'"),
                   Element("rect", "width='9' height='9'")});
  cases.push_back(
      {"rect_VariableInAttributes",
       "<style>rect { --l: 9px }</style>" + Element("rect", "width='var(--l)' height='var(--l)'"),
       Element("rect", "width='9' height='9'")});
  cases.push_back({"rect_VariableFallbackInAttributes",
                   Element("rect", "width='var(--l,9px)' height='var(--l,9px)'"),
                   Element("rect", "width='9' height='9'")});
  return cases;
}

class CssShapeGeometryTest : public testing::TestWithParam<GeometryCase> {};

TEST_P(CssShapeGeometryTest, RendersLikeAttributes) {
  const GeometryCase& item = GetParam();
  editor::tests::CompareBitmapToBitmap(RenderBody(item.body), RenderBody(item.expected), item.name,
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(Values, CssShapeGeometryTest, testing::ValuesIn(GeometryCases()),
                         [](const testing::TestParamInfo<GeometryCase>& info) {
                           return info.param.name;
                         });

class CssShapeGeometryEditTest : public testing::TestWithParam<Shape> {};

// A shape without geometry draws nothing. It appears when a style gives it a size after the first
// render, and disappears when the style is removed.
TEST_P(CssShapeGeometryEditTest, StyleEditShowsAndHidesTheShape) {
  const Shape& shape = GetParam();
  const std::string tag = shape.tag;
  SVGDocument document = instantiateSubtree(Element(tag, ""));
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document), RenderBody(""),
                                       tag + "_NoGeometry",
                                       editor::tests::PixelmatchIdentityParams());

  std::optional<SVGElement> element = document.querySelector("#s");
  ASSERT_THAT(element, Optional(testing::_));
  element->setAttribute("style", shape.declarations);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderBody(Element(tag, shape.attributes)),
      tag + "_StyleSet", editor::tests::PixelmatchIdentityParams());

  element->removeAttribute("style");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document), RenderBody(""),
                                       tag + "_StyleRemoved",
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(Edits, CssShapeGeometryEditTest, testing::ValuesIn(kShapes),
                         [](const testing::TestParamInfo<Shape>& info) {
                           return std::string(info.param.tag);
                         });

// An element built through the API, which never parses an attribute, also takes its size from CSS.
TEST(CssShapeGeometryApiTest, CreatedElementTakesSizeFromStyle) {
  SVGDocument document = instantiateSubtree("");
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setAttribute("style", "width: 9px; height: 7px; fill: blue");
  document.svgElement().appendChild(rect);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                       RenderBody(Element("rect", "width='9' height='7'")),
                                       "CreatedElement", editor::tests::PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::svg
