/// @file
/// Percentages after the viewport that they refer to changed. Each case draws a document, edits
/// it, and compares the next frame with a new document in the edited state.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "donner/base/FileOffset.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGTextContentElement.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

#define SVG_NS "xmlns=\"http://www.w3.org/2000/svg\""
#define HALF_RECT "<rect width=\"50%\" height=\"50%\"/>"
#define ROOT(content) "<svg " SVG_NS " width=\"64\" height=\"64\">" content "</svg>"
#define NESTED(attributes) ROOT("<svg id=\"n\" " attributes ">" HALF_RECT "</svg>")
#define EM_SVG(attributes) \
  "<svg id=\"n\" width=\"4em\" height=\"4em\" " attributes ">" HALF_RECT "</svg>"
#define EM_IN_GROUP(attributes) ROOT("<g id=\"g\" " attributes ">" EM_SVG("") "</g>")
#define EM_WITH_SHEET(size) \
  ROOT("<style>.c { font-size: " size "px }</style><g class=\"c\">" EM_SVG("") "</g>")
#define REM_SVG(size)                                            \
  "<svg " SVG_NS " width=\"64\" height=\"64\" font-size=\"" size \
  "\"><svg width=\"4rem\" height=\"4rem\">" HALF_RECT "</svg></svg>"
#define TWO_SVGS(first, second)                          \
  ROOT("<svg id=\"a\" width=\"16\" height=\"16\">" first \
       "</svg><svg id=\"b\" width=\"48\" height=\"48\">" second "</svg>")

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

/// Replaces the first \p needle in the source text of \p document.
void EditSource(SVGDocument& document, std::string_view needle, std::string_view replacement) {
  const std::size_t start = document.source().find(needle);
  ASSERT_NE(start, std::string_view::npos) << needle;
  const xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + needle.size())},
      .replacement = replacement,
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.scope, testing::Ne(xml::ReparseScope::Document));
}

/// One edit of a drawn document. The views refer to string literals.
struct ViewportEdit {
  std::string_view name;       ///< Test name, a string literal.
  std::string_view before;     ///< Source of the document that is drawn and edited, a literal.
  void (*edit)(SVGDocument&);  ///< The edit.
  std::string_view after;      ///< Source of a new document in the edited state, a literal.

  friend std::ostream& operator<<(std::ostream& os, const ViewportEdit& edit) {
    return os << edit.name;
  }
};

std::string EditName(const testing::TestParamInfo<ViewportEdit>& info) {
  return std::string(info.param.name);
}

class SvgViewportEditTest : public testing::TestWithParam<ViewportEdit> {};

TEST_P(SvgViewportEditTest, DrawsLikeANewDocument) {
  const ViewportEdit& param = GetParam();
  SVGDocument document = Parse(param.before);
  std::ignore = Draw(document);
  const SVGElement rect = Get(document, "rect");

  param.edit(document);
  const RendererBitmap actual = Draw(document);

  SVGDocument expected = Parse(param.after);
  editor::tests::CompareBitmapToBitmap(actual, Draw(expected),
                                       "viewport_edit_" + std::string(param.name),
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(document.querySelector("rect"), testing::Optional(testing::Eq(rect)))
      << "the document was parsed again";
}

constexpr std::string_view kRoot = ROOT(HALF_RECT);
constexpr std::string_view kRootNoWidth = "<svg " SVG_NS " height=\"64\">" HALF_RECT "</svg>";
constexpr std::string_view kRootNoHeight = "<svg " SVG_NS " width=\"64\">" HALF_RECT "</svg>";
constexpr std::string_view kRootWidth16 =
    "<svg " SVG_NS " width=\"16\" height=\"64\">" HALF_RECT "</svg>";
constexpr std::string_view kRootHeight16 =
    "<svg " SVG_NS " width=\"64\" height=\"16\">" HALF_RECT "</svg>";

INSTANTIATE_TEST_SUITE_P(
    RootSize, SvgViewportEditTest,
    testing::Values(
        ViewportEdit{"SetWidth", kRoot,
                     [](SVGDocument& d) { d.svgElement().setAttribute("width", "16"); },
                     kRootWidth16},
        ViewportEdit{"SetWidthInSource", kRoot,
                     [](SVGDocument& d) { EditSource(d, "width=\"64\"", "width=\"16\""); },
                     kRootWidth16},
        ViewportEdit{"AddWidth", kRootNoWidth,
                     [](SVGDocument& d) { d.svgElement().setAttribute("width", "16"); },
                     kRootWidth16},
        ViewportEdit{"AddWidthInSource", kRootNoWidth,
                     [](SVGDocument& d) { EditSource(d, " height", " width=\"16\" height"); },
                     kRootWidth16},
        ViewportEdit{"RemoveWidth", kRoot,
                     [](SVGDocument& d) { d.svgElement().removeAttribute("width"); }, kRootNoWidth},
        ViewportEdit{"RemoveWidthInSource", kRoot,
                     [](SVGDocument& d) { EditSource(d, " width=\"64\"", ""); }, kRootNoWidth},
        ViewportEdit{"SetHeight", kRoot,
                     [](SVGDocument& d) { d.svgElement().setAttribute("height", "16"); },
                     kRootHeight16},
        ViewportEdit{"SetHeightInSource", kRoot,
                     [](SVGDocument& d) { EditSource(d, "height=\"64\"", "height=\"16\""); },
                     kRootHeight16},
        ViewportEdit{"AddHeight", kRootNoHeight,
                     [](SVGDocument& d) { d.svgElement().setAttribute("height", "16"); },
                     kRootHeight16},
        ViewportEdit{
            "AddHeightInSource", kRootNoHeight,
            [](SVGDocument& d) { EditSource(d, " width=\"64\"", " width=\"64\" height=\"16\""); },
            kRootHeight16},
        ViewportEdit{"RemoveHeight", kRoot,
                     [](SVGDocument& d) { d.svgElement().removeAttribute("height"); },
                     kRootNoHeight},
        ViewportEdit{"RemoveHeightInSource", kRoot,
                     [](SVGDocument& d) { EditSource(d, " height=\"64\"", ""); }, kRootNoHeight}),
    EditName);

INSTANTIATE_TEST_SUITE_P(
    NestedSize, SvgViewportEditTest,
    testing::Values(
        ViewportEdit{"ShrinkWidth", NESTED("width=\"40\" height=\"40\""),
                     [](SVGDocument& d) { Get(d, "#n").setAttribute("width", "16"); },
                     NESTED("width=\"16\" height=\"40\"")},
        ViewportEdit{"GrowWidth", NESTED("width=\"16\" height=\"40\""),
                     [](SVGDocument& d) { Get(d, "#n").setAttribute("width", "40"); },
                     NESTED("width=\"40\" height=\"40\"")},
        ViewportEdit{"ShrinkHeight", NESTED("width=\"40\" height=\"40\""),
                     [](SVGDocument& d) { Get(d, "#n").setAttribute("height", "16"); },
                     NESTED("width=\"40\" height=\"16\"")},
        ViewportEdit{"RemoveWidth", NESTED("width=\"40\" height=\"40\""),
                     [](SVGDocument& d) { Get(d, "#n").removeAttribute("width"); },
                     NESTED("height=\"40\"")},
        ViewportEdit{
            "SizeInPercentOfTheRoot", NESTED("width=\"50%\" height=\"50%\""),
            [](SVGDocument& d) { d.svgElement().setAttribute("width", "32"); },
            "<svg " SVG_NS
            " width=\"32\" height=\"64\"><svg id=\"n\" width=\"50%\" height=\"50%\">" HALF_RECT
            "</svg></svg>"}),
    EditName);

INSTANTIATE_TEST_SUITE_P(
    FontSize, SvgViewportEditTest,
    testing::Values(
        ViewportEdit{"OfTheSvg", ROOT(EM_SVG("font-size=\"10\"")),
                     [](SVGDocument& d) { Get(d, "#n").setAttribute("font-size", "4"); },
                     ROOT(EM_SVG("font-size=\"4\""))},
        ViewportEdit{"OfAGroupAroundIt", EM_IN_GROUP("font-size=\"10\""),
                     [](SVGDocument& d) { Get(d, "#g").setAttribute("font-size", "4"); },
                     EM_IN_GROUP("font-size=\"4\"")},
        ViewportEdit{"OfAGroupInAStyleAttribute", EM_IN_GROUP("style=\"font-size: 10px\""),
                     [](SVGDocument& d) { Get(d, "#g").setAttribute("style", "font-size: 4px"); },
                     EM_IN_GROUP("style=\"font-size: 4px\"")},
        ViewportEdit{"InAStyleSheet", EM_WITH_SHEET("10"),
                     [](SVGDocument& d) { EditSource(d, "10px", "4px"); }, EM_WITH_SHEET("4")},
        ViewportEdit{"OfTheRootWithRem", REM_SVG("10"),
                     [](SVGDocument& d) { d.svgElement().setAttribute("font-size", "4"); },
                     REM_SVG("4")}),
    EditName);

INSTANTIATE_TEST_SUITE_P(
    Move, SvgViewportEditTest,
    testing::Values(
        ViewportEdit{"AppendChild", TWO_SVGS(HALF_RECT, ""),
                     [](SVGDocument& d) { Get(d, "#b").appendChild(Get(d, "rect")); },
                     TWO_SVGS("", HALF_RECT)},
        ViewportEdit{"AppendChildOfAGroup", TWO_SVGS("<g>" HALF_RECT "</g>", ""),
                     [](SVGDocument& d) { Get(d, "#b").appendChild(Get(d, "g")); },
                     TWO_SVGS("", "<g>" HALF_RECT "</g>")},
        ViewportEdit{"AppendChildToTheRoot", TWO_SVGS(HALF_RECT, ""),
                     [](SVGDocument& d) { d.svgElement().appendChild(Get(d, "rect")); }, kRoot},
        ViewportEdit{
            "InsertBefore", TWO_SVGS(HALF_RECT, "<g id=\"r\"/>"),
            [](SVGDocument& d) { Get(d, "#b").insertBefore(Get(d, "rect"), Get(d, "#r")); },
            TWO_SVGS("", HALF_RECT)},
        ViewportEdit{
            "ReplaceChild", TWO_SVGS(HALF_RECT, "<circle id=\"r\" r=\"50%\"/>"),
            [](SVGDocument& d) { Get(d, "#b").replaceChild(Get(d, "rect"), Get(d, "#r")); },
            TWO_SVGS("", HALF_RECT)},
        ViewportEdit{"RemoveAndInsert", TWO_SVGS(HALF_RECT, ""),
                     [](SVGDocument& d) {
                       SVGElement rect = Get(d, "rect");
                       rect.remove();
                       Get(d, "#b").appendChild(rect);
                     },
                     TWO_SVGS("", HALF_RECT)},
        ViewportEdit{"RemoveDrawAndInsert", TWO_SVGS(HALF_RECT, ""),
                     [](SVGDocument& d) {
                       SVGElement rect = Get(d, "rect");
                       rect.remove();
                       std::ignore = Draw(d);
                       Get(d, "#b").appendChild(rect);
                     },
                     TWO_SVGS("", HALF_RECT)}),
    EditName);

/// Content with percentages, drawn in a nested `<svg>`. The views refer to string literals.
struct ViewportContent {
  std::string_view name;    ///< Test name, a string literal.
  std::string_view markup;  ///< Content of the nested `<svg>`, a string literal.

  friend std::ostream& operator<<(std::ostream& os, const ViewportContent& content) {
    return os << content.name;
  }
};

/// A nested `<svg>` with the given \p width around \p content.
std::string WithContent(std::string_view width, std::string_view content) {
  return "<svg " SVG_NS " width=\"64\" height=\"64\"><svg id=\"n\" width=\"" + std::string(width) +
         "\" height=\"40\">" + std::string(content) + "</svg></svg>";
}

class SvgViewportContentTest : public testing::TestWithParam<ViewportContent> {};

TEST_P(SvgViewportContentTest, FollowsTheNewSize) {
  SVGDocument document = Parse(WithContent("40", GetParam().markup));
  document.setTime(2.0);
  std::ignore = Draw(document);
  Get(document, "#n").setAttribute("width", "16");
  SVGDocument expected = Parse(WithContent("16", GetParam().markup));
  expected.setTime(2.0);
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected),
                                       "viewport_content_" + std::string(GetParam().name),
                                       editor::tests::PixelmatchIdentityParams());
}

/// A full restyle without a size change draws the same frame again.
TEST_P(SvgViewportContentTest, StaysTheSameAfterARestyle) {
  SVGDocument document = Parse(WithContent("40", GetParam().markup));
  document.setTime(2.0);
  const RendererBitmap first = Draw(document);
  for (const std::string_view value : {"a", "b"}) {
    document.svgElement().setAttribute("class", value);
    editor::tests::CompareBitmapToBitmap(
        Draw(document), first,
        "viewport_restyle_" + std::string(GetParam().name) + "_" + std::string(value),
        editor::tests::PixelmatchIdentityParams());
  }
}

INSTANTIATE_TEST_SUITE_P(
    Content, SvgViewportContentTest,
    testing::Values(
        ViewportContent{"Circle", R"svg(<circle cx="50%" cy="50%" r="20%"/>)svg"},
        ViewportContent{"StrokeWidth",
                        R"svg(<path d="M0 20H40" stroke="black" stroke-width="30%"/>)svg"},
        ViewportContent{
            "Gradient",
            R"svg(<linearGradient id="p" gradientUnits="userSpaceOnUse" x2="100%"><stop stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient><rect width="40" height="40" fill="url(#p)"/>)svg"},
        ViewportContent{
            "Pattern",
            R"svg(<pattern id="p" patternUnits="userSpaceOnUse" width="50%" height="50%"><rect width="25%" height="25%"/></pattern><rect width="40" height="40" fill="url(#p)"/>)svg"},
        ViewportContent{
            "Marker",
            R"svg(<marker id="p" markerUnits="userSpaceOnUse" markerWidth="50%" markerHeight="50%"><rect width="50%" height="50%"/></marker><path d="M5 5H9" marker-start="url(#p)"/>)svg"},
        ViewportContent{
            "Mask",
            R"svg(<mask id="p" maskUnits="userSpaceOnUse" x="0" y="0" width="50%" height="50%"><rect width="40" height="40" fill="white"/></mask><rect width="40" height="40" mask="url(#p)"/>)svg"},
        ViewportContent{
            "ClipPath",
            R"svg(<clipPath id="p"><rect width="50%" height="50%"/></clipPath><rect width="40" height="40" clip-path="url(#p)"/>)svg"},
        ViewportContent{
            "Filter",
            R"svg(<filter id="p" filterUnits="userSpaceOnUse" x="0" y="0" width="50%" height="50%"><feFlood flood-color="green"/></filter><rect width="40" height="40" filter="url(#p)"/>)svg"},
        ViewportContent{
            "Use",
            R"svg(<defs><rect id="p" width="50%" height="50%"/></defs><use href="#p" x="10%"/>)svg"},
        ViewportContent{
            "UseOfASymbol",
            R"svg(<symbol id="p"><rect width="50%" height="50%"/></symbol><use href="#p" width="50%" height="50%"/>)svg"},
        ViewportContent{
            "UseOfAUse",
            R"svg(<symbol id="p"><rect width="50%" height="50%"/></symbol><g id="q"><use href="#p" width="50%"/></g><use href="#q" y="20"/>)svg"},
        ViewportContent{
            "AnimatedViewBox",
            R"svg(<svg viewBox="0 0 10 10"><animate attributeName="viewBox" to="0 0 20 20" dur="1s" fill="freeze"/><rect width="50%" height="50%"/></svg>)svg"},
        ViewportContent{
            "NestedImageDocument",
            R"svg(<image width="50%" height="50%" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg'%3E%3Crect width='50%25' height='50%25'/%3E%3C/svg%3E"/>)svg"},
        ViewportContent{
            "TransformOrigin",
            R"svg(<rect width="10" height="10" style="transform-origin: 50% 50%; transform: rotate(180deg)"/>)svg"}),
    [](const testing::TestParamInfo<ViewportContent>& info) {
      return std::string(info.param.name);
    });

/// The canvas size is the viewport of a root without a size of its own.
TEST(SvgViewportCanvasTest, FollowsTheCanvasSize) {
  constexpr std::string_view kSource = "<svg " SVG_NS ">" HALF_RECT "</svg>";
  SVGDocument document = Parse(kSource);
  document.setCanvasSize(64, 64);
  std::ignore = Draw(document);
  document.setCanvasSize(32, 48);
  SVGDocument expected = Parse(kSource);
  expected.setCanvasSize(32, 48);
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), "viewport_canvas_size",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Which element has a layer of its own in the compositor. The view refers to a string literal.
class SvgViewportCompositorTest : public testing::TestWithParam<std::string_view> {};

/// Draws \p document with the compositor, with a layer for \p layer, before and after \p width is
/// set on the nested `<svg>`.
RendererBitmap Composite(SVGDocument& document, std::string_view layer,
                         std::optional<std::string_view> width) {
  const RenderViewport viewport{Vector2d(64, 64), 1.0};
  Renderer renderer;
  compositor::CompositorController compositor(document, renderer);
  compositor.renderFrame(viewport);
  std::ignore = compositor.promoteEntity(Get(document, layer).unsafeEntityHandle().entity());
  compositor.renderFrame(viewport);
  if (width) {
    Get(document, "#n").setAttribute("width", *width);
    compositor.renderFrame(viewport);
  }
  return renderer.takeSnapshot();
}

TEST_P(SvgViewportCompositorTest, LayersFollowTheNewSize) {
  constexpr std::string_view kContent =
      R"svg(<g id="inside"><rect width="50%" height="50%" fill="red"/></g><circle id="beside" cx="50%" cy="50%" r="8"/>)svg";
  const auto source = [&](std::string_view width) {
    std::string result = WithContent(width, kContent);
    return result.insert(result.rfind("</svg>"),
                         R"(<rect id="above" x="20" y="2" width="9" height="9" fill="blue"/>)");
  };
  SVGDocument document = Parse(source("40"));
  SVGDocument expected = Parse(source("16"));
  const RendererBitmap actual = Composite(document, GetParam(), "16");
  editor::tests::CompareBitmapToBitmap(actual, Composite(expected, GetParam(), std::nullopt),
                                       "viewport_compositor_" + std::string(GetParam().substr(1)),
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(Layers, SvgViewportCompositorTest,
                         testing::Values("#n", "#inside", "#beside", "#above"),
                         [](const testing::TestParamInfo<std::string_view>& info) {
                           return std::string(info.param.substr(1));
                         });

/// Text that a query measures before the draw that is compared.
class SvgViewportTextTest : public testing::TestWithParam<ViewportContent> {
protected:
  void SetUp() override { DONNER_SKIP_UNLESS_TEXT_BUILT_IN(); }
};

TEST_P(SvgViewportTextTest, MeasuredTextFollowsTheNewSize) {
  SVGDocument document = Parse(WithContent("40", GetParam().markup));
  std::ignore = Draw(document);
  std::ignore = Get(document, "text").cast<SVGGraphicsElement>().getBBox();
  Get(document, "#n").setAttribute("width", "30");
  const RendererBitmap actual = Draw(document);
  SVGDocument expected = Parse(WithContent("30", GetParam().markup));
  editor::tests::CompareBitmapToBitmap(actual, Draw(expected),
                                       "viewport_text_" + std::string(GetParam().name),
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(Get(document, "text").cast<SVGGraphicsElement>().getBBox(),
              testing::Eq(Get(expected, "text").cast<SVGGraphicsElement>().getBBox()));
}

/// A query between the edit and the draw must not keep a layout for the old size.
TEST_P(SvgViewportTextTest, TextMeasuredAfterTheEditFollowsTheNewSize) {
  SVGDocument document = Parse(WithContent("40", GetParam().markup));
  std::ignore = Draw(document);
  Get(document, "#n").setAttribute("width", "30");
  const Box2d box = Get(document, "text").cast<SVGGraphicsElement>().getBBox();
  const RendererBitmap actual = Draw(document);
  SVGDocument expected = Parse(WithContent("30", GetParam().markup));
  editor::tests::CompareBitmapToBitmap(actual, Draw(expected),
                                       "viewport_text_query_" + std::string(GetParam().name),
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(box, testing::Eq(Get(expected, "text").cast<SVGGraphicsElement>().getBBox()));
}

INSTANTIATE_TEST_SUITE_P(
    Text, SvgViewportTextTest,
    testing::Values(
        ViewportContent{"Position", R"svg(<text x="50%" y="20" font-size="10">ab</text>)svg"},
        ViewportContent{"TextLength",
                        R"svg(<text y="20" font-size="10" textLength="90%">ab</text>)svg"},
        ViewportContent{
            "TextPath",
            R"svg(<rect id="p" x="10%" y="15" width="50%" height="9" fill="none"/><text font-size="10"><textPath href="#p">ab</textPath></text>)svg"}),
    [](const testing::TestParamInfo<ViewportContent>& info) {
      return std::string(info.param.name);
    });

/// Text in the root on a path in a nested `<svg>` with the given \p width.
std::string WithPathInAnotherViewport(std::string_view width) {
  std::string result =
      WithContent(width, R"(<rect id="p" x="50%" y="15" width="30" height="9" fill="none"/>)");
  return result.insert(result.rfind("</svg>"),
                       R"(<text font-size="10"><textPath href="#p">ab</textPath></text>)");
}

TEST(SvgViewportTextPathTest, FollowsAPathInAnotherViewport) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = Parse(WithPathInAnotherViewport("40"));
  std::ignore = Draw(document);
  std::ignore = Get(document, "text").cast<SVGGraphicsElement>().getBBox();
  Get(document, "#n").setAttribute("width", "16");
  SVGDocument expected = Parse(WithPathInAnotherViewport("16"));
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), "viewport_text_path",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Drawing a clip path caches the layout of the text in it, without a query.
TEST(SvgViewportClipTextTest, FollowsTheNewSize) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view kContent =
      R"svg(<clipPath id="p"><text x="50%" y="20">ab</text></clipPath><rect width="40" height="40" clip-path="url(#p)"/>)svg";
  SVGDocument document = Parse(WithContent("40", kContent));
  std::ignore = Draw(document);
  Get(document, "#n").setAttribute("width", "30");
  SVGDocument expected = Parse(WithContent("30", kContent));
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), "viewport_clip_text",
                                       editor::tests::PixelmatchIdentityParams());
}

/// When the text is measured, which caches its layout.
struct Measured {
  bool before;  ///< Before the size changes.
  bool after;   ///< Between the change and the draw.
};

/// `setWidth` changes the size without restyling the document, so a query does not restyle either.
class SvgViewportTypedSetterTest : public testing::TestWithParam<Measured> {
protected:
  void SetUp() override { DONNER_SKIP_UNLESS_TEXT_BUILT_IN(); }

  /// Draws \p document, sets the width of `#n` to 16 and measures the text when GetParam() says.
  static void DrawAndSetWidth(SVGDocument& document) {
    const auto text = Get(document, "text").cast<SVGTextContentElement>();
    std::ignore = Draw(document);
    if (GetParam().before) {
      std::ignore = text.getComputedTextLength();
    }
    Get(document, "#n").cast<SVGSVGElement>().setWidth(Lengthd(16));
    if (GetParam().after) {
      std::ignore = text.getComputedTextLength();
    }
  }
};

TEST_P(SvgViewportTypedSetterTest, TextFollowsTheNewSize) {
  constexpr std::string_view kText = R"(<text x="50%" y="20" font-size="10">ab</text>)";
  SVGDocument document = Parse(WithContent("40", kText));
  DrawAndSetWidth(document);
  SVGDocument expected = Parse(WithContent("16", kText));
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), "viewport_typed_setter_text",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(SvgViewportTypedSetterTest, TextFollowsAPathInAnotherViewport) {
  SVGDocument document = Parse(WithPathInAnotherViewport("40"));
  DrawAndSetWidth(document);
  SVGDocument expected = Parse(WithPathInAnotherViewport("16"));
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected),
                                       "viewport_typed_setter_text_path",
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(Queries, SvgViewportTypedSetterTest,
                         testing::Values(Measured{true, false}, Measured{false, true},
                                         Measured{true, true}),
                         [](const testing::TestParamInfo<Measured>& info) {
                           return std::string(info.param.before ? "Before" : "") +
                                  (info.param.after ? "After" : "");
                         });

/// `vw` refers to the size of the document, also in a nested `<svg>` that keeps its size.
TEST(SvgViewportTextUnitTest, MeasuredTextFollowsTheDocumentWidth) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = Parse(WithContent("40", R"(<text x="50vw" y="20">ab</text>)"));
  std::ignore = Draw(document);
  std::ignore = Get(document, "text").cast<SVGGraphicsElement>().getBBox();
  document.svgElement().setAttribute("width", "32");
  SVGDocument expected = Parse("<svg " SVG_NS
                               " width=\"32\" height=\"64\"><svg id=\"n\" width=\"40\" "
                               "height=\"40\"><text x=\"50vw\" y=\"20\">ab</text></svg></svg>");
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), "viewport_vw_text",
                                       editor::tests::PixelmatchIdentityParams());
}

/// `vh` refers to the canvas or to the size of the document on it. Both can change while the
/// `viewBox`, and so the viewport of the text, stays the same.
SVGDocument OnCanvas(std::string_view height, std::string_view text, int canvasHeight) {
  SVGDocument document = Parse("<svg " SVG_NS " width=\"64\" height=\"" + std::string(height) +
                               "\" viewBox=\"0 0 64 64\">" + std::string(text) + "</svg>");
  document.setCanvasSize(100, canvasHeight);
  return document;
}

TEST(SvgViewportTextUnitTest, MeasuredTextFollowsTheCanvasHeight) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view kText = R"(<text y="20vh">ab</text>)";
  SVGDocument document = OnCanvas("64", kText, 100);
  std::ignore = Draw(document);
  std::ignore = Get(document, "text").cast<SVGGraphicsElement>().getBBox();
  document.setCanvasSize(100, 200);
  SVGDocument expected = OnCanvas("64", kText, 200);
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), "viewport_vh_canvas_text",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SvgViewportTextUnitTest, MeasuredTextFollowsTheRootHeightOnACanvas) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view kText = R"(<text y="30" font-size="20vh">ab</text>)";
  SVGDocument document = OnCanvas("32", kText, 100);
  std::ignore = Draw(document);
  std::ignore = Get(document, "text").cast<SVGGraphicsElement>().getBBox();
  document.svgElement().setAttribute("height", "64");
  SVGDocument expected = OnCanvas("64", kText, 100);
  editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected), "viewport_vh_root_text",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Geometry that is read after the edit and before the next draw.
class SvgViewportQueryTest : public testing::TestWithParam<ViewportEdit> {};

TEST_P(SvgViewportQueryTest, BoundingBoxIsThatOfANewDocument) {
  SVGDocument document = Parse(GetParam().before);
  std::ignore = Draw(document);
  GetParam().edit(document);
  SVGDocument expected = Parse(GetParam().after);
  EXPECT_THAT(Get(document, "rect").cast<SVGGraphicsElement>().getBBox(),
              testing::Eq(Get(expected, "rect").cast<SVGGraphicsElement>().getBBox()));
}

class SvgViewportMatrixTest : public SvgViewportQueryTest {};

/// The rect gets a transform in percent of its viewport, so that its matrix depends on it.
TEST_P(SvgViewportMatrixTest, MatrixIsThatOfANewDocument) {
  constexpr std::string_view kTransform = "transform: translate(50%, 50%)";
  SVGDocument document = Parse(GetParam().before);
  Get(document, "rect").setAttribute("style", kTransform);
  std::ignore = Draw(document);
  GetParam().edit(document);
  SVGDocument expected = Parse(GetParam().after);
  Get(expected, "rect").setAttribute("style", kTransform);

  const auto matrix = [](SVGDocument& from) {
    return testing::PrintToString(Get(from, "rect").cast<SVGGraphicsElement>().getCTM());
  };
  EXPECT_THAT(matrix(document), testing::Eq(matrix(expected)));
}

INSTANTIATE_TEST_SUITE_P(
    FontSize, SvgViewportQueryTest,
    testing::Values(
        ViewportEdit{"FontSizeOfAGroup", EM_IN_GROUP("font-size=\"10\""),
                     [](SVGDocument& d) { Get(d, "#g").setAttribute("font-size", "4"); },
                     EM_IN_GROUP("font-size=\"4\"")},
        ViewportEdit{"FontSizeInAStyleSheet", EM_WITH_SHEET("10"),
                     [](SVGDocument& d) { EditSource(d, "10px", "4px"); }, EM_WITH_SHEET("4")}),
    EditName);

const auto kSizeEdits = testing::Values(
    ViewportEdit{"RootWidth", kRoot,
                 [](SVGDocument& d) { d.svgElement().setAttribute("width", "16"); }, kRootWidth16},
    ViewportEdit{"NestedWidth", NESTED("width=\"40\" height=\"40\""),
                 [](SVGDocument& d) { Get(d, "#n").setAttribute("width", "16"); },
                 NESTED("width=\"16\" height=\"40\"")},
    ViewportEdit{"AppendChild", TWO_SVGS(HALF_RECT, ""),
                 [](SVGDocument& d) { Get(d, "#b").appendChild(Get(d, "rect")); },
                 TWO_SVGS("", HALF_RECT)});

INSTANTIATE_TEST_SUITE_P(Edits, SvgViewportQueryTest, kSizeEdits, EditName);
INSTANTIATE_TEST_SUITE_P(Edits, SvgViewportMatrixTest, kSizeEdits, EditName);

}  // namespace
}  // namespace donner::svg
