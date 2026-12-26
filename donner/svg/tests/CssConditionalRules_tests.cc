/**
 * Document-level tests for `@media`, `@supports` and the `media` attribute of `<style>`: which
 * rules take part in the cascade, and what happens when the canvas size or a media attribute
 * changes.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"

using testing::Eq;
using testing::HasSubstr;
using testing::Optional;

namespace donner::svg {
namespace {

const css::RGBA kGreen(0, 0x80, 0, 0xFF);
const css::RGBA kRed(0xFF, 0, 0, 0xFF);

SVGDocument Parse(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  ParseResult<SVGDocument> parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, NoParseError());
  return std::move(parsed.result());
}

/// A 16x16 file with one rect that covers it, styled by the elements in \p styles.
std::string RectFile(std::string_view styles) {
  return "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" + std::string(styles) +
         "<rect id='r' width='16' height='16'/></svg>";
}

std::string RectFileWithCss(std::string_view css) {
  return RectFile("<style id='s'>" + std::string(css) + "</style>");
}

auto FillIs(css::RGBA color) {
  return Optional(PaintServer(PaintServer::Solid(css::Color(color))));
}

std::optional<PaintServer> Fill(SVGDocument& document) {
  return document.querySelector("#r")->getComputedStyle().fill.get();
}

RendererBitmap Render(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// Expect \p document to render exactly like \p expected, a file without conditional rules.
void ExpectRendersLike(SVGDocument& document, std::string_view expected, std::string_view label) {
  SVGDocument reference = Parse(expected);
  if (const Vector2i size = document.canvasSize(); size != reference.canvasSize()) {
    reference.setCanvasSize(size.x, size.y);
  }
  editor::tests::CompareBitmapToBitmap(Render(document), Render(reference), label,
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(CssConditionalRulesTests, MatchingRulesTakePartInTheCascadeInDocumentOrder) {
  for (const std::string_view css : {
           "rect { fill: red } @media screen { rect { fill: green } }",
           "@media screen { rect { fill: red } } rect { fill: green }",
           "rect { fill: green } @media print { rect { fill: red } }",
           "rect { fill: green } @media not (unknown-feature) { rect { fill: red } }",
           "rect { fill: red } @media not unknown { rect { fill: green } }",
           "#r { fill: green } @media screen { rect { fill: red } }",
           "rect { fill: red } @media screen { @media all { rect { fill: green } } }",
           "@layer b { rect { fill: green } } @media screen { @layer a { rect { fill: green } } }"
           "@layer b { rect { fill: red } }",
           "rect { fill: red } @supports (fill: red) { rect { fill: green } }",
           "rect { fill: red } @supports (FILL: red) { rect { fill: green } }",
           "rect { fill: green } @supports (fill: 10invalid) { rect { fill: red } }",
           "rect { fill: green } @supports (unknown: red) { rect { fill: red } }",
           "rect { fill: red } @supports not (unknown syntax) { rect { fill: green } }",
           "rect { fill: red } @supports (--custom: 1) { rect { fill: green } }",
           "rect { fill: red } @supports (fill: var(--x)) { rect { fill: green } }",
           "@media screen { rect { --c: green } } rect { fill: var(--c, red) }",
       }) {
    SCOPED_TRACE(css);
    SVGDocument document = Parse(RectFileWithCss(css));
    EXPECT_THAT(Fill(document), FillIs(kGreen));
  }
}

TEST(CssConditionalRulesTests, StyleMediaAttribute) {
  for (const std::string_view styles : {
           "<style>rect { fill: green }</style><style media='print'>rect { fill: red }</style>",
           "<style>rect { fill: red }</style><style media='screen'>rect { fill: green }</style>",
           "<style>rect { fill: red }</style><style media=''>rect { fill: green }</style>",
           "<style>rect { fill: green }</style>"
           "<style media='(max-width: 1px)'>rect { fill: red }</style>",
           "<style>rect { fill: green }</style>"
           "<style media='screen'>@media print { rect { fill: red } }</style>",
       }) {
    SCOPED_TRACE(styles);
    SVGDocument document = Parse(RectFile(styles));
    EXPECT_THAT(Fill(document), FillIs(kGreen));
  }
}

TEST(CssConditionalRulesTests, UnknownStyleMediaWarns) {
  const std::string source = RectFile("<style media='(unknown)'>rect { fill: red }</style>");
  ParseWarningSink warnings;
  EXPECT_THAT(parser::SVGParser::ParseSVG(source, warnings), NoParseError());
  ASSERT_THAT(warnings.warnings(), testing::SizeIs(1));
  EXPECT_THAT(std::string_view(warnings.warnings()[0].reason), HasSubstr("media query"));
  EXPECT_THAT(warnings.warnings()[0].range.start.offset, Optional(source.find("media=")));
}

TEST(CssConditionalRulesTests, EditingTheMediaAttributeRestyles) {
  for (const bool drawBetweenEdits : {false, true}) {
    SCOPED_TRACE(drawBetweenEdits);
    SVGDocument document = Parse(
        RectFile("<style>rect { fill: green }</style><style id='s'>rect { fill: red }</style>"));
    SVGElement style = *document.querySelector("#s");
    const auto expectFill = [&](css::RGBA color) {
      if (drawBetweenEdits) {
        ExpectRendersLike(
            document,
            RectFileWithCss(color == kRed ? "rect { fill: red }" : "rect { fill: green }"),
            "style_media_edit");
      }
      EXPECT_THAT(Fill(document), FillIs(color));
    };
    expectFill(kRed);
    style.setAttribute("media", "print");
    expectFill(kGreen);
    style.setAttribute("media", "screen");
    expectFill(kRed);
    style.setAttribute("media", "print");
    expectFill(kGreen);
    // Replacing the contents keeps the media attribute.
    style.cast<SVGStyleElement>().setContents("rect { fill: red; stroke: red }");
    expectFill(kGreen);
    style.removeAttribute("media");
    expectFill(kRed);
  }
}

/// Each condition keeps the sheet out of the cascade while the other one changes.
TEST(CssConditionalRulesTests, DisabledAndMediaBothKeepASheetFromApplying) {
  SVGDocument document = Parse(
      RectFile("<style>rect { fill: green }</style><style id='s'>rect { fill: red }</style>"));
  auto style = document.querySelector("#s")->cast<SVGStyleElement>();
  EXPECT_THAT(Fill(document), FillIs(kRed));

  style.setMedia("screen");
  style.setDisabled(true);
  EXPECT_THAT(Fill(document), FillIs(kGreen)) << "disabled, media matches";
  style.setMedia("print");
  EXPECT_THAT(Fill(document), FillIs(kGreen)) << "disabled, media does not match";
  style.setDisabled(false);
  EXPECT_THAT(Fill(document), FillIs(kGreen)) << "enabled, media does not match";
  document.setMediaSettings({.mediaType = css::MediaType::Print});
  EXPECT_THAT(Fill(document), FillIs(kRed)) << "enabled, media matches";
  style.setDisabled(true);
  EXPECT_THAT(Fill(document), FillIs(kGreen)) << "disabled, media matches the settings";
}

/// Disabling a new `<style>` creates its stylesheet, which must use the settings of the document.
TEST(CssConditionalRulesTests, StyleDisabledBeforeItsContentsUsesTheMediaSettings) {
  SVGDocument document = Parse(RectFileWithCss("rect { fill: green }"));
  document.setMediaSettings({.mediaType = css::MediaType::Print});
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setDisabled(true);
  document.svgElement().appendChild(style);
  style.setContents("@media print { rect { fill: red } }");
  style.setDisabled(false);
  EXPECT_THAT(Fill(document), FillIs(kRed));

  style.setDisabled(true);
  document.setMediaSettings({.mediaType = css::MediaType::Screen});
  style.setDisabled(false);
  EXPECT_THAT(Fill(document), FillIs(kGreen)) << "settings changed while disabled";
}

TEST(CssConditionalRulesTests, CreatedStyleElementUsesItsMediaAttribute) {
  SVGDocument document = Parse(RectFileWithCss("rect { fill: green }"));
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setAttribute("media", "(max-width: 100px)");
  document.svgElement().appendChild(style);
  style.setContents("rect { fill: red }");
  EXPECT_THAT(Fill(document), FillIs(kGreen));
  document.setCanvasSize(100, 100);
  EXPECT_THAT(Fill(document), FillIs(kRed));
}

TEST(CssConditionalRulesTests, MediaUsesTheCanvasSizeNotTheRootElementSize) {
  // The root element is 16 pixels wide, but a document without a canvas size has a 512x512
  // viewport.
  SVGDocument document =
      Parse(RectFileWithCss("rect { fill: red } @media (width: 512px) and (height: 512px) "
                            "{ rect { fill: green } }"));
  EXPECT_THAT(Fill(document), FillIs(kGreen));
  document.setCanvasSize(16, 16);
  EXPECT_THAT(Fill(document), FillIs(kRed));
  document.useAutomaticCanvasSize();
  EXPECT_THAT(Fill(document), FillIs(kGreen));
}

TEST(CssConditionalRulesTests, ResizingTheCanvasRestylesWithoutReparsing) {
  SVGDocument document = Parse(
      RectFileWithCss("rect { fill: red } @media (max-width: 50px) { rect { fill: green } }"));
  const SVGElement rect = *document.querySelector("#r");
  document.setCanvasSize(100, 100);
  ExpectRendersLike(document, RectFileWithCss("rect { fill: red }"), "canvas_wide");

  document.setCanvasSize(50, 50);
  ExpectRendersLike(document, RectFileWithCss("rect { fill: green }"), "canvas_narrow");
  // The elements are the ones parsed at first.
  EXPECT_THAT(document.querySelector("#r"), Optional(Eq(rect)));

  document.setCanvasSize(51, 51);
  ExpectRendersLike(document, RectFileWithCss("rect { fill: red }"), "canvas_wide_again");
}

TEST(CssConditionalRulesTests, MediaRuleCanSizeTheRootElement) {
  // The rule applies because of the canvas size, so changing the root size does not switch it off.
  // The canvas keeps the proportions of the root element, so it shows the size that is used.
  SVGDocument document = Parse(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16' viewBox='0 0 16 16'>"
      "<style>@media (min-width: 40px) { svg { height: 8px } }</style>"
      "<rect width='16' height='16' fill='green'/></svg>");
  document.setCanvasSize(40, 40);
  EXPECT_THAT(document.canvasSize(), testing::Eq(Vector2i(40, 20)));
  ExpectRendersLike(
      document,
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='8' viewBox='0 0 16 16'>"
      "<rect width='16' height='16' fill='green'/></svg>",
      "root_sized_by_media");
}

TEST(CssConditionalRulesTests, SwitchingRulesUpdatesUseShadowTrees) {
  constexpr std::string_view kStyled =
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'><style>"
      "@media (max-width: 50px) { #r { fill: green } g.wide #r { stroke: green } }</style>"
      "<defs><rect id='r' width='16' height='16' fill='red'/></defs>"
      "<use href='#r'/></svg>";
  const auto expected = [](std::string_view fill) {
    return "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
           "<rect width='16' height='16' fill='" +
           std::string(fill) + "'/></svg>";
  };
  SVGDocument document = Parse(kStyled);
  document.setCanvasSize(64, 64);
  ExpectRendersLike(document, expected("red"), "use_wide");
  document.setCanvasSize(32, 32);
  ExpectRendersLike(document, expected("green"), "use_narrow");
  document.setCanvasSize(64, 64);
  ExpectRendersLike(document, expected("red"), "use_wide_again");
}

TEST(CssConditionalRulesTests, AttributeEditsUseTheRulesThatApply) {
  // A class edit restyles only what the rule indexes say can change, so they must follow the media.
  SVGDocument document = Parse(
      RectFileWithCss("rect { fill: red } @media (max-width: 50px) { rect.on { fill: green } }"));
  SVGElement rect = *document.querySelector("#r");
  document.setCanvasSize(100, 100);
  std::ignore = Render(document);
  rect.setAttribute("class", "on");
  EXPECT_THAT(Fill(document), FillIs(kRed));
  std::ignore = Render(document);
  document.setCanvasSize(50, 50);
  EXPECT_THAT(Fill(document), FillIs(kGreen));
  std::ignore = Render(document);
  rect.setAttribute("class", "off");
  EXPECT_THAT(Fill(document), FillIs(kRed));
  std::ignore = Render(document);
  rect.setAttribute("class", "on");
  EXPECT_THAT(Fill(document), FillIs(kGreen));
}

TEST(CssConditionalRulesTests, EditingTextInsideAConditionalRuleRestyles) {
  SVGDocument document =
      Parse(RectFileWithCss("@media screen { rect { fill: red } } circle { fill: red }"));
  EXPECT_THAT(Fill(document), FillIs(kRed));
  document.querySelector("#s")->cast<SVGStyleElement>().setContents(
      "@media screen { rect { fill: green } } circle { fill: red }");
  EXPECT_THAT(Fill(document), FillIs(kGreen));
  document.querySelector("#s")->cast<SVGStyleElement>().setContents(
      "@media print { rect { fill: red } } rect { fill: green }");
  EXPECT_THAT(Fill(document), FillIs(kGreen));
}

TEST(CssConditionalRulesTests, SourceEditsKeepTheMediaAttribute) {
  SVGDocument document =
      Parse(RectFile("<style>rect { fill: green }</style>"
                     "<style media='print'>rect { fill: red }</style>"));
  const auto replaceInSource = [&](std::string_view needle, std::string_view replacement) {
    const std::size_t start = document.source().find(needle);
    ASSERT_NE(start, std::string_view::npos) << needle;
    const auto result = document.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + needle.size())},
        .replacement = replacement,
        .sourceVersion = document.sourceVersion(),
    });
    EXPECT_TRUE(result.applied);
  };
  EXPECT_THAT(Fill(document), FillIs(kGreen));

  replaceInSource("fill: red", "fill: blue");
  EXPECT_THAT(Fill(document), FillIs(kGreen));
  replaceInSource("print", "screen");
  EXPECT_THAT(Fill(document), FillIs(css::RGBA(0, 0, 0xFF, 0xFF)));
  replaceInSource("fill: blue", "fill: red");
  EXPECT_THAT(Fill(document), FillIs(kRed));
  replaceInSource("screen", "print");
  EXPECT_THAT(Fill(document), FillIs(kGreen));
}

/// Shows \p inner as images of two sizes, 16x16 and 32x32, side by side.
std::string TwoImagesFile(std::string_view inner) {
  const std::string uri = "data:image/svg+xml;base64," +
                          EncodeBase64Data(std::span(
                              reinterpret_cast<const std::uint8_t*>(inner.data()), inner.size()));
  return "<svg xmlns='http://www.w3.org/2000/svg' width='48' height='32'>"
         "<image width='16' height='16' href='" +
         uri + "'/><image x='16' width='32' height='32' href='" + uri + "'/></svg>";
}

TEST(CssConditionalRulesTests, ImageUsesItsOwnViewport) {
  SVGDocument document = Parse(TwoImagesFile(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 1 1'>"
      "<style>rect { fill: red } @media (width: 32px) { rect { fill: green } }</style>"
      "<rect width='1' height='1'/></svg>"));
  constexpr std::string_view kExpected =
      "<svg xmlns='http://www.w3.org/2000/svg' width='48' height='32'>"
      "<rect width='16' height='16' fill='red'/>"
      "<rect x='16' width='32' height='32' fill='green'/></svg>";
  ExpectRendersLike(document, kExpected, "image_viewport");
  // The second draw reuses the prepared documents.
  ExpectRendersLike(document, kExpected, "image_viewport_again");
}

TEST(CssConditionalRulesTests, RulesThatDoNotApplyAreReportedAsUnknown) {
  const auto hasUnknownRules = [](std::string_view styles) {
    SVGDocument document = Parse(RectFile(styles));
    return HasAuthorStyleRulesOutsideQueries(document);
  };
  EXPECT_FALSE(hasUnknownRules("<style>rect { fill: red }</style>"));
  EXPECT_FALSE(hasUnknownRules("<style>@media screen { rect { fill: red } }</style>"));
  EXPECT_TRUE(hasUnknownRules("<style>@media print { rect { fill: red } }</style>"));
  EXPECT_TRUE(hasUnknownRules("<style media='print'>rect { fill: red }</style>"));
}

}  // namespace
}  // namespace donner::svg
