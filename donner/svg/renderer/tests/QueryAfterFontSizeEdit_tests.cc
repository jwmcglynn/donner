/// @file
/// Geometry that is read after a font size changed and before the next draw. Each case draws a
/// document, changes the font size around an element with lengths in `em`, and compares the answer,
/// and then the next frame, with a new document in the changed state.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "donner/base/Box.h"
#include "donner/base/FileOffset.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/Vector2.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::svg {
namespace {

SVGDocument Parse(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError()) << parsed.error();
  return std::move(parsed.result());
}

RendererBitmap Draw(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

SVGElement Get(SVGDocument& document, std::string_view selector) {
  return document.querySelector(selector).value();
}

/// Where the font size is set on the group around the content.
enum class Source { Attribute, StyleAttribute, StyleSheet };

/// A document whose group with \p content has the font size \p size, set by \p source.
std::string Document(Source source, int size, std::string_view content) {
  const std::string px = std::to_string(size) + "px";
  std::string sheet;
  std::string attribute;
  switch (source) {
    case Source::Attribute: attribute = "font-size=\"" + px + "\""; break;
    case Source::StyleAttribute: attribute = "style=\"font-size: " + px + "\""; break;
    case Source::StyleSheet: sheet = "<style>g { font-size: " + px + " }</style>"; break;
  }
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" "
         "width=\"64\" height=\"64\">" +
         sheet + "<g " + attribute + ">" + std::string(content) + "</g></svg>";
}

/// Changes the font size of the group in a `Document(source, 10, ...)` to 4px.
void ChangeFontSize(SVGDocument& document, Source source) {
  switch (source) {
    case Source::Attribute: Get(document, "g").setAttribute("font-size", "4px"); break;
    case Source::StyleAttribute: Get(document, "g").setAttribute("style", "font-size: 4px"); break;
    case Source::StyleSheet: {
      constexpr std::string_view kOld = "10px";
      const std::size_t start = document.source().find(kOld);
      ASSERT_NE(start, std::string_view::npos);
      const xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
          .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + kOld.size())},
          .replacement = "4px",
          .sourceVersion = document.sourceVersion(),
      });
      EXPECT_TRUE(result.applied);
      break;
    }
  }
}

/// Content of the group. The views refer to string literals.
struct Content {
  std::string_view name;    ///< Test name, a string literal.
  std::string_view markup;  ///< Markup with one element of class `t`, a string literal.

  friend std::ostream& operator<<(std::ostream& os, const Content& content) {
    return os << content.name;
  }
};

/// Every layout query of a graphics element, printed.
std::string Answers(SVGDocument& document) {
  const auto element = Get(document, ".t").cast<SVGGraphicsElement>();
  std::string result;
  result += "getCTM " + testing::PrintToString(element.getCTM());
  result += "\ngetScreenCTM " + testing::PrintToString(element.getScreenCTM());
  result += "\ntransform " + testing::PrintToString(element.transform());
  result += "\nelementFromWorld " + testing::PrintToString(element.elementFromWorld());
  result += "\ncomputedStrokeWidth " + testing::PrintToString(element.computedStrokeWidth());
  return result;
}

class QueryAfterFontSizeEditTest : public testing::TestWithParam<std::tuple<Content, Source>> {
protected:
  static std::string_view Markup() { return std::get<Content>(GetParam()).markup; }
  static Source EditedSource() { return std::get<Source>(GetParam()); }

  /// Names the images of a failed comparison, a different name for each test.
  static std::string Label() {
    std::string name = testing::UnitTest::GetInstance()->current_test_info()->name();
    std::ranges::replace(name, '/', '_');
    return "query_after_font_size_edit_" + name;
  }
};

TEST_P(QueryAfterFontSizeEditTest, AnswersLikeANewDocument) {
  SVGDocument document = Parse(Document(EditedSource(), 10, Markup()));
  std::ignore = Draw(document);
  ChangeFontSize(document, EditedSource());
  SVGDocument expected = Parse(Document(EditedSource(), 4, Markup()));
  EXPECT_THAT(Answers(document), testing::Eq(Answers(expected)));
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), Label(),
                                       editor::tests::PixelmatchIdentityParams());
}

/// The queries cache what they compute, also after the frame.
TEST_P(QueryAfterFontSizeEditTest, AnswersLikeANewDocumentAfterAnotherQuery) {
  SVGDocument document = Parse(Document(EditedSource(), 10, Markup()));
  std::ignore = Draw(document);
  std::ignore = Answers(document);
  ChangeFontSize(document, EditedSource());
  SVGDocument expected = Parse(Document(EditedSource(), 4, Markup()));
  EXPECT_THAT(Answers(document), testing::Eq(Answers(expected)));
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), Label(),
                                       editor::tests::PixelmatchIdentityParams());
}

/// An edit that keeps the render tree comes first in the same frame.
TEST_P(QueryAfterFontSizeEditTest, AnswersLikeANewDocumentAfterAnotherEdit) {
  SVGDocument document = Parse(Document(EditedSource(), 10, Markup()));
  std::ignore = Draw(document);
  Get(document, ".t").setAttribute("fill", "blue");
  std::ignore = Answers(document);
  ChangeFontSize(document, EditedSource());
  Get(document, ".t").removeAttribute("fill");
  SVGDocument expected = Parse(Document(EditedSource(), 4, Markup()));
  EXPECT_THAT(Answers(document), testing::Eq(Answers(expected)));
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), Label(),
                                       editor::tests::PixelmatchIdentityParams());
}

/// A transform in `style` moves the element and its descendants. The parameter is the selector of
/// the edited element, a string literal.
class QueryAfterStyleTransformEditTest : public testing::TestWithParam<std::string_view> {};

TEST_P(QueryAfterStyleTransformEditTest, UsesTheNewTransform) {
  SVGDocument document = Parse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><g><rect width="10" height="10"/></g></svg>)svg");
  std::ignore = Draw(document);
  const auto rect = Get(document, "rect").cast<SVGGeometryElement>();
  std::ignore = rect.worldBounds();
  std::ignore = rect.elementFromWorld();
  Get(document, GetParam()).setAttribute("style", "transform: translate(50px, 0)");
  EXPECT_THAT(rect.worldBounds(), testing::Optional(Box2d({50, 0}, {60, 10})));
  EXPECT_THAT(rect.elementFromWorld().transformPosition({0, 0}), testing::Eq(Vector2d(50, 0)));
}

/// The stroke stays 8 pixels wide, so at scale 4 it reaches 1 unit out of the shape instead of 4.
TEST_P(QueryAfterStyleTransformEditTest, UsesTheNewScaleForANonScalingStroke) {
  SVGDocument document = Parse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><g><rect x="6" y="6" width="4" height="4" stroke="red" stroke-width="8" vector-effect="non-scaling-stroke"/></g></svg>)svg");
  std::ignore = Draw(document);
  const auto rect = Get(document, "rect").cast<SVGGeometryElement>();
  EXPECT_TRUE(rect.isPointInStroke({12, 8}));
  Get(document, GetParam()).setAttribute("style", "transform: scale(4)");
  EXPECT_FALSE(rect.isPointInStroke({12, 8}));
}

INSTANTIATE_TEST_SUITE_P(Elements, QueryAfterStyleTransformEditTest,
                         testing::Values(std::string_view("rect"), std::string_view("g")),
                         [](const auto& info) { return std::string(info.param); });

std::uint64_t FullRebuilds(const SVGDocument& document) {
  const DocumentReadAccess access = document.readAccess();
  return document.unsafeRegistry().ctx().get<components::RenderTreeState>().counters.fullRebuilds;
}

/// The cases with `<use>` and `<image>` test the edits that keep the render tree.
TEST(QueryAfterFontSizeEditRenderTreeTest, KeepsTheRenderTree) {
  SVGDocument document = Parse(
      Document(Source::Attribute, 10,
               R"svg(<g id="r"><image width="2em" height="2em"/></g><use x="1em" href="#r"/>)svg"));
  std::ignore = Draw(document);
  const std::uint64_t before = FullRebuilds(document);
  ChangeFontSize(document, Source::Attribute);
  std::ignore = Draw(document);
  EXPECT_THAT(FullRebuilds(document), testing::Eq(before));
}

std::string TestName(const testing::TestParamInfo<std::tuple<Content, Source>>& info) {
  constexpr std::string_view kSources[] = {"Attribute", "StyleAttribute", "StyleSheet"};
  return std::string(std::get<Content>(info.param).name) + "_" +
         std::string(kSources[static_cast<int>(std::get<Source>(info.param))]);
}

INSTANTIATE_TEST_SUITE_P(
    Lengths, QueryAfterFontSizeEditTest,
    testing::Combine(
        testing::Values(
            Content{
                "PercentInAnEmSvg",
                R"svg(<svg width="4em" height="4em"><rect class="t" width="50%" height="50%" stroke-width="50%" style="transform: translate(50%, 50%)"/></svg>)svg"},
            Content{
                "ViewBoxOfAnEmSvg",
                R"svg(<svg width="4em" height="4em" viewBox="0 0 10 10"><rect class="t" width="5" height="5"/></svg>)svg"},
            Content{
                "TransformInEm",
                R"svg(<rect class="t" width="9" height="9" stroke-width="1em" style="transform: translate(1em, 1em)"/>)svg"},
            Content{
                "ChildOfATransformInEm",
                R"svg(<g style="transform: translate(1em, 1em)"><rect class="t" width="9" height="9"/></g>)svg"},
            Content{
                "UsePositionInEm",
                R"svg(<defs><rect id="r" width="9" height="9"/></defs><use class="t" x="1em" y="1em" href="#r"/>)svg"},
            Content{
                "UsedImageSizeInEm",
                R"svg(<g id="r"><image width="2em" height="2em" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='9' height='9'%3E%3Crect width='9' height='9'/%3E%3C/svg%3E"/></g><use class="t" x="1em" y="1em" href="#r"/>)svg"},
            Content{
                "NestedUsePositionInEm",
                R"svg(<defs><rect id="r" width="9" height="9"/><g id="u"><use x="1em" y="1em" href="#r"/></g></defs><use class="t" x="1em" href="#u"/>)svg"},
            Content{
                "UsedImageWithAnotherFontSize",
                R"svg(<defs><g id="r"><image width="2em" height="2em" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='9' height='9'%3E%3Crect width='9' height='9'/%3E%3C/svg%3E"/></g></defs><use class="t" font-size="1.5em" href="#r"/>)svg"},
            Content{
                "ImageSizeInEm",
                R"svg(<image class="t" width="2em" height="2em" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='9' height='9'%3E%3Crect width='9' height='9'/%3E%3C/svg%3E"/>)svg"}),
        testing::Values(Source::Attribute, Source::StyleAttribute, Source::StyleSheet)),
    TestName);

}  // namespace
}  // namespace donner::svg
