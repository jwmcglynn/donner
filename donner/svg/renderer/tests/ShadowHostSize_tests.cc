/// @file
/// An element keeps its authored `width` and `height` when it hosts shadow trees for its own
/// effects, such as the content of a `mask` applied to it. Only a `<use>` whose shadow tree copies
/// a non-viewport element ignores them. Each pixel case compares a directly masked element with
/// the same element masked through a parent group, which a user space mask makes equivalent.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVG.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;
using testing::Eq;
using testing::IsTrue;
using testing::NotNull;

/// User space masks: `m` keeps everything left of x = 8 in the masked element's user space, and
/// `all` keeps everything.
constexpr std::string_view kMask =
    "<mask id='m' maskUnits='userSpaceOnUse' x='0' y='0' width='16' height='16'>"
    "<rect width='8' height='16' fill='white'/></mask>"
    "<mask id='all' maskUnits='userSpaceOnUse' x='-100' y='-100' width='200' height='200'>"
    "<rect x='-100' y='-100' width='200' height='200' fill='white'/></mask>";

/// A 3x2 PNG.
constexpr std::string_view kPng =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAACddGYaAAAAI0lEQVR42mP438Dwn2HB/"
    "wMaJwIaGE5oLPj//z+DAwMDw38Ari8MarxRuBEAAAAASUVORK5CYII=";

/// Parses a 16x16 document around \p body.
std::optional<SVGDocument> Parse(std::string_view body) {
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
      "<rect width='16' height='16' fill='#3070c0'/>" +
      std::string(kMask) + std::string(body) + "</svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Parse error: " << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

/// The rendered frame of \p body, or an empty bitmap after a parse error.
RendererBitmap Render(std::string_view body) {
  std::optional<SVGDocument> document = Parse(body);
  if (!document) {
    return {};
  }
  Renderer renderer;
  renderer.draw(*document);
  return renderer.takeSnapshot();
}

/// Parses a document of \p width by \p height around \p body.
std::optional<SVGDocument> ParseCanvas(int width, int height, std::string_view body) {
  const std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='" +
                             std::to_string(width) + "' height='" + std::to_string(height) +
                             "'><rect width='100%' height='100%' fill='#3070c0'/>" +
                             std::string(body) + "</svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Parse error: " << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

/// The rendered frame of \p body on a \p width by \p height canvas.
RendererBitmap RenderCanvas(int width, int height, std::string_view body) {
  std::optional<SVGDocument> document = ParseCanvas(width, height, body);
  if (!document) {
    return {};
  }
  Renderer renderer;
  renderer.draw(*document);
  return renderer.takeSnapshot();
}

/// \p element masked directly, compared with \p element masked through a parent group.
void ExpectDirectMaskMatchesGroupMask(std::string_view element, std::string_view label) {
  const std::string open(element.substr(0, element.find(' ')));
  const std::string rest(element.substr(element.find(' ')));
  CompareBitmapToBitmap(Render(open + " mask='url(#m)'" + rest),
                        Render("<g mask='url(#m)'>" + std::string(element) + "</g>"), label,
                        PixelmatchIdentityParams());
}

TEST(ShadowHostSizeTests, DirectlyMaskedImageKeepsItsSize) {
  ExpectDirectMaskMatchesGroupMask(
      "<image x='2' y='3' width='12' height='8' "
      "preserveAspectRatio='none' image-rendering='pixelated' href='" +
          std::string(kPng) + "'/>",
      "masked_image_size");
}

TEST(ShadowHostSizeTests, DirectlyMaskedNestedSvgKeepsItsSize) {
  // A mask that keeps everything leaves the nested viewport exactly as it is unmasked.
  constexpr std::string_view kContent =
      " x='2' y='3' width='12' height='8' viewBox='0 0 4 4' preserveAspectRatio='none'>"
      "<rect width='4' height='4' fill='green'/><rect width='2' height='2' fill='orange'/></svg>";
  CompareBitmapToBitmap(Render("<svg mask='url(#all)'" + std::string(kContent)),
                        Render("<svg" + std::string(kContent)), "masked_nested_svg_size",
                        PixelmatchIdentityParams());
}

// A `<use>` translates its own user space by its `x` and `y`, so mask `m` keeps x < 10 in the
// document here.

TEST(ShadowHostSizeTests, UseSizesAReferencedSymbol) {
  CompareBitmapToBitmap(
      Render("<symbol id='s' viewBox='0 0 4 4'><rect width='4' height='4' fill='green'/></symbol>"
             "<use href='#s' x='2' y='2' width='8' height='8' mask='url(#m)'/>"),
      Render("<rect x='2' y='2' width='8' height='8' fill='green'/>"), "use_symbol_size",
      PixelmatchIdentityParams());
}

TEST(ShadowHostSizeTests, UseSizesAReferencedSvg) {
  CompareBitmapToBitmap(
      Render("<defs><svg id='s' viewBox='0 0 4 4'><rect width='4' height='4' fill='green'/></svg>"
             "</defs><use href='#s' x='2' y='2' width='8' height='8' mask='url(#m)'/>"),
      Render("<rect x='2' y='2' width='8' height='8' fill='green'/>"), "use_svg_size",
      PixelmatchIdentityParams());
}

TEST(ShadowHostSizeTests, UseIgnoresSizeForANonViewportElement) {
  CompareBitmapToBitmap(Render("<defs><rect id='r' width='12' height='6' fill='green'/></defs>"
                               "<use href='#r' x='2' y='2' width='1' height='1' mask='url(#m)'/>"),
                        Render("<rect x='2' y='2' width='8' height='6' fill='green'/>"),
                        "use_rect_size", PixelmatchIdentityParams());
}

TEST(ShadowHostSizeTests, UseWithMissingTargetKeepsItsAuthoredSize) {
  // With no target there is no copy to size, so the `<use>` keeps its own authored size, which
  // it ignored before when the mask content was its only shadow tree. It still draws nothing.
  std::optional<SVGDocument> document =
      Parse("<use id='u' href='#missing' x='2' y='2' width='5' height='4' mask='url(#m)'/>");
  ASSERT_THAT(document.has_value(), IsTrue());
  Renderer renderer;
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Render(""), "use_missing_target",
                        PixelmatchIdentityParams());
  const auto* sized = document->querySelector("#u")
                          ->entityHandle()
                          .try_get<components::ComputedSizedElementComponent>();
  ASSERT_THAT(sized, NotNull());
  EXPECT_THAT(sized->bounds, Eq(Box2d(Vector2d(2, 2), Vector2d(7, 6))));
}

TEST(ShadowHostSizeTests, ImageWithoutPixelsFilterMatchesEmptyRect) {
  constexpr std::string_view kFilter =
      "<defs><filter id='box'><feFlood flood-color='#20c040'/></filter></defs>";
  const RendererBitmap expected =
      Render(std::string(kFilter) +
             "<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#box)'/>");

  for (const auto& [label, attrs] : std::array<std::pair<std::string_view, std::string_view>, 3>{{
           {"image_no_href_filter", ""},
           {"image_empty_href_filter", " href=''"},
           {"image_missing_href_filter", " href='missing.png'"},
       }}) {
    SCOPED_TRACE(label);
    CompareBitmapToBitmap(Render(std::string(kFilter) + "<image x='4' y='3' width='8' height='6'" +
                                 std::string(attrs) + " filter='url(#box)'/>"),
                          expected, label, PixelmatchIdentityParams());
  }
}

TEST(ShadowHostSizeTests, ImageWithoutPixelsFilterAndMaskMatchesEmptyRect) {
  constexpr std::string_view kDefs =
      "<defs>"
      "<filter id='box'><feFlood flood-color='#20c040'/></filter>"
      "<filter id='imgFilter'><feImage href='#swatch'/></filter>"
      "<rect id='swatch' x='0' y='0' width='16' height='16' fill='#e06020'/>"
      "<mask id='half' maskContentUnits='objectBoundingBox'>"
      "<rect width='.5' height='1' fill='white'/></mask>"
      "<clipPath id='clip' clipPathUnits='objectBoundingBox'>"
      "<rect width='.5' height='1'/></clipPath>"
      "</defs>";

  struct Case {
    std::string_view label;
    std::string_view effects;
  };
  const std::array<Case, 4> cases = {{
      {"image_no_pixels_flood_obb_mask", "filter='url(#box)' mask='url(#half)'"},
      {"image_no_pixels_flood_userspace_mask", "filter='url(#box)' mask='url(#m)'"},
      {"image_no_pixels_feimage_obb_mask", "filter='url(#imgFilter)' mask='url(#half)'"},
      {"image_no_pixels_flood_obb_clip", "filter='url(#box)' clip-path='url(#clip)'"},
  }};

  for (const Case& testCase : cases) {
    const RendererBitmap expected =
        Render(std::string(kDefs) + "<rect x='4' y='3' width='8' height='6' fill='none' " +
               std::string(testCase.effects) + "/>");
    for (const auto& [suffix, hrefAttr] :
         std::array<std::pair<std::string_view, std::string_view>, 2>{{
             {"_no_href", ""},
             {"_missing_href", " href='missing.png'"},
         }}) {
      const std::string label = std::string(testCase.label) + std::string(suffix);
      SCOPED_TRACE(label);
      CompareBitmapToBitmap(
          Render(std::string(kDefs) + "<image x='4' y='3' width='8' height='6'" +
                 std::string(hrefAttr) + " " + std::string(testCase.effects) + "/>"),
          expected, label, PixelmatchIdentityParams());
    }
  }
}

TEST(ShadowHostSizeTests, SymbolPercentImageSizedByUseViewport) {
  // An <image width="100%" height="100%"> inside a <symbol> instantiated by
  // <use width="150" height="100"> resolves its percentages against the 150x100 viewport
  // established by <use>, not the outer 200x200 <svg> viewport.
  const std::string imageAttrs =
      " width='100%' height='100%' image-rendering='pixelated' href='" + std::string(kPng) + "'";
  const std::string expectedAttrs =
      " x='25' y='50' width='150' height='100' image-rendering='pixelated' href='" +
      std::string(kPng) + "'";
  CompareBitmapToBitmap(RenderCanvas(200, 200,
                                     "<symbol id='s'><image" + imageAttrs +
                                         "/></symbol>"
                                         "<use href='#s' x='25' y='50' width='150' height='100'/>"),
                        RenderCanvas(200, 200, "<image" + expectedAttrs + "/>"),
                        "symbol_percent_image_use_viewport", PixelmatchIdentityParams());
}

TEST(ShadowHostSizeTests, SymbolPercentRectSizedByUseViewport) {
  CompareBitmapToBitmap(
      RenderCanvas(200, 200,
                   "<symbol id='s'><rect width='100%' height='100%' fill='green'/></symbol>"
                   "<use href='#s' x='25' y='50' width='150' height='100'/>"),
      RenderCanvas(200, 200, "<rect x='25' y='50' width='150' height='100' fill='green'/>"),
      "symbol_percent_rect_use_viewport", PixelmatchIdentityParams());
}

TEST(ShadowHostSizeTests, SymbolPercentContentTwoUsesDifferentSizes) {
  // Two <use> instances of the same <symbol> at different sizes must each size the symbol's
  // percentage-based <image> and <rect> children against their own <use> viewport.
  const std::string symbolContent =
      "<image width='100%' height='100%' preserveAspectRatio='none' image-rendering='pixelated' "
      "href='" +
      std::string(kPng) + "'/><rect width='50%' height='50%' fill='orange'/>";
  const std::string viaUse = "<symbol id='s'>" + symbolContent +
                             "</symbol>"
                             "<use href='#s' x='10' y='10' width='150' height='100'/>"
                             "<use href='#s' x='10' y='130' width='60' height='40'/>";
  const std::string direct =
      "<image x='10' y='10' width='150' height='100' preserveAspectRatio='none' "
      "image-rendering='pixelated' href='" +
      std::string(kPng) +
      "'/><rect x='10' y='10' width='75' height='50' fill='orange'/>"
      "<image x='10' y='130' width='60' height='40' preserveAspectRatio='none' "
      "image-rendering='pixelated' href='" +
      std::string(kPng) + "'/><rect x='10' y='130' width='30' height='20' fill='orange'/>";
  CompareBitmapToBitmap(RenderCanvas(200, 200, viaUse), RenderCanvas(200, 200, direct),
                        "symbol_percent_two_uses", PixelmatchIdentityParams());
}

TEST(ShadowHostSizeTests, FeImageReferencingSymbolWithoutViewBoxDoesNotRecurse) {
  // An offscreen <feImage href="#s"/> shadow root has no TreeComponent parent and no
  // ComputedShadowSizedElementComponent. Computing its size and viewBox must fall back to the
  // document viewport without recursing infinitely.
  const RendererBitmap rendered = Render(
      "<defs>"
      "<symbol id='s'><rect width='50%' height='50%' fill='green'/></symbol>"
      "<filter id='f' filterUnits='userSpaceOnUse' x='0' y='0' width='16' height='16'>"
      "<feImage href='#s' x='0' y='0' width='16' height='16'/>"
      "</filter>"
      "</defs>"
      "<rect width='16' height='16' filter='url(#f)'/>");
  EXPECT_EQ(rendered.dimensions, Vector2i(16, 16));
}

}  // namespace
}  // namespace donner::svg
