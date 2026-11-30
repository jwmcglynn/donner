/// @file
/// `<foreignObject>` reserves a rectangle but paints no content of its own: its children are never
/// rendered, its rectangle is its object bounding box, and a missing, zero or negative size
/// disables it. Each case renders a document with a `foreignObject` and compares it with an
/// equivalent document that states the expected result with ordinary SVG.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVG.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"

namespace donner::svg {
namespace {

constexpr int kSize = 16;

SVGDocument Parse(std::string_view body) {
  const std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" +
                             std::string(body) + "</svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError()) << parsed.error();
  return std::move(parsed.result());
}

/// The rendered frame of \p body with tightly packed rows.
RendererBitmap Render(std::string_view body) {
  SVGDocument document = Parse(body);
  Renderer renderer;
  renderer.draw(document);
  RendererBitmap snapshot = renderer.takeSnapshot();
  EXPECT_THAT(snapshot.dimensions, testing::Eq(Vector2i(kSize, kSize)));

  const size_t tightRowBytes = static_cast<size_t>(snapshot.dimensions.x) * 4;
  if (snapshot.rowBytes == tightRowBytes) {
    return snapshot;
  }
  RendererBitmap tight;
  tight.dimensions = snapshot.dimensions;
  tight.rowBytes = tightRowBytes;
  tight.alphaType = snapshot.alphaType;
  tight.pixels.resize(tightRowBytes * static_cast<size_t>(snapshot.dimensions.y));
  for (int y = 0; y < snapshot.dimensions.y; ++y) {
    std::copy_n(snapshot.pixels.begin() + static_cast<std::ptrdiff_t>(y * snapshot.rowBytes),
                tightRowBytes,
                tight.pixels.begin() + static_cast<std::ptrdiff_t>(y * tightRowBytes));
  }
  return tight;
}

/// Renders \p actualBody and \p expectedBody and requires identical pixels.
void ExpectSameRendering(std::string_view actualBody, std::string_view expectedBody,
                         std::string_view label) {
  editor::tests::CompareBitmapToBitmap(Render(actualBody), Render(expectedBody), label,
                                       editor::tests::PixelmatchIdentityParams());
}

constexpr std::string_view kBackdrop = "<rect width='16' height='16' fill='#3070c0'/>";

/// A flood over a fixed user-space region, which renders only when the filtered element itself
/// renders: an element that is disabled draws nothing, filter included.
constexpr std::string_view kUserSpaceFlood =
    "<filter id='flood' filterUnits='userSpaceOnUse' x='2' y='2' width='12' height='12'>"
    "<feFlood flood-color='#20c040'/></filter>";

TEST(ForeignObjectTests, ContentIsNotRendered) {
  ExpectSameRendering(
      std::string(kBackdrop) +
          "<foreignObject x='2' y='2' width='12' height='12' opacity='0.5'"
          " transform='rotate(10 8 8)'>"
          "<p xmlns='http://www.w3.org/1999/xhtml' style='background: red'>Text</p>"
          "<rect width='16' height='16' fill='red'/>"
          "<svg width='16' height='16'><rect width='16' height='16' fill='red'/></svg>"
          "</foreignObject>",
      kBackdrop, "foreign_object_content_not_rendered");
}

TEST(ForeignObjectTests, RectangleIsObjectBoundingBox) {
  // The default filter region is the element's object bounding box grown by 10% on each side.
  constexpr std::string_view kBoxFlood =
      "<filter id='box'><feFlood flood-color='#20c040'/></filter>";
  ExpectSameRendering(std::string(kBackdrop) + std::string(kBoxFlood) +
                          "<foreignObject x='4' y='3' width='8' height='6' filter='url(#box)'/>",
                      std::string(kBackdrop) + std::string(kBoxFlood) +
                          "<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#box)'/>",
                      "foreign_object_bounding_box");
}

TEST(ForeignObjectTests, CssGeometryProperties) {
  constexpr std::string_view kBoxFlood =
      "<filter id='box'><feFlood flood-color='#20c040'/></filter>";
  ExpectSameRendering(std::string(kBackdrop) + std::string(kBoxFlood) +
                          "<style>#fo { x: 4px; y: 3px; width: 8px; height: 6px; }</style>"
                          "<foreignObject id='fo' filter='url(#box)'/>",
                      std::string(kBackdrop) + std::string(kBoxFlood) +
                          "<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#box)'/>",
                      "foreign_object_css_geometry");
}

TEST(ForeignObjectTests, PositiveSizeRenders) {
  // Control for the disabled cases below: with a positive size the user-space flood is drawn.
  const RendererBitmap actual =
      Render(std::string(kBackdrop) + std::string(kUserSpaceFlood) +
             "<foreignObject width='1' height='1' filter='url(#flood)'/>");
  const RendererBitmap expected =
      Render(std::string(kBackdrop) + std::string(kUserSpaceFlood) +
             "<rect width='1' height='1' fill='none' filter='url(#flood)'/>");
  ASSERT_THAT(test::PixelAt(expected, 8, 8), test::RgbaEq(0x20, 0xc0, 0x40, 0xff));
  editor::tests::CompareBitmapToBitmap(actual, expected, "foreign_object_positive_size",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, MissingZeroOrNegativeSizeDisablesRendering) {
  for (const std::string_view geometry :
       {"", "width='8'", "height='8'", "width='0' height='8'", "width='8' height='0'",
        "width='-8' height='8'", "width='8' height='-8'"}) {
    SCOPED_TRACE(geometry);
    ExpectSameRendering(std::string(kBackdrop) + std::string(kUserSpaceFlood) + "<foreignObject " +
                            std::string(geometry) + " filter='url(#flood)'/>",
                        kBackdrop, "foreign_object_disabled");
  }
}

TEST(ForeignObjectTests, IsAnEligibleSwitchChild) {
  ExpectSameRendering(std::string(kBackdrop) +
                          "<switch><foreignObject width='8' height='8'/>"
                          "<rect width='16' height='16' fill='red'/></switch>",
                      kBackdrop, "foreign_object_switch_selected");
}

TEST(ForeignObjectTests, SwitchFallsBackPastUnsupportedExtension) {
  ExpectSameRendering(
      std::string(kBackdrop) +
          "<switch><foreignObject width='8' height='8'"
          " requiredExtensions='http://www.w3.org/1999/xhtml'/>"
          "<rect x='4' y='4' width='8' height='8' fill='#20c040'/></switch>",
      std::string(kBackdrop) + "<rect x='4' y='4' width='8' height='8' fill='#20c040'/>",
      "foreign_object_switch_fallback");
}

}  // namespace
}  // namespace donner::svg
