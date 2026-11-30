/// @file
/// `<foreignObject>` reserves a rectangle but paints no content of its own: its children are never
/// rendered, its rectangle is its object bounding box, and a missing, zero or negative size leaves
/// that rectangle empty. Each case renders a document with a `foreignObject` and compares it with
/// an equivalent document that states the expected result with ordinary SVG.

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

/// A flood over the default filter region: the object bounding box of the filtered group, grown by
/// 10% on each side. The group paints nothing else, so the flood shows the box its children give
/// it, and nothing when that box is empty.
constexpr std::string_view kBoxFlood = "<filter id='box'><feFlood flood-color='#20c040'/></filter>";

/// Renders \p child inside a group filtered with \ref kBoxFlood, over the backdrop.
RendererBitmap RenderInBoxFloodGroup(std::string_view child) {
  return Render(std::string(kBackdrop) + std::string(kBoxFlood) + "<g filter='url(#box)'>" +
                std::string(child) + "</g>");
}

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
  const RendererBitmap expected =
      RenderInBoxFloodGroup("<rect x='4' y='3' width='8' height='6' fill='none'/>");
  ASSERT_THAT(test::PixelAt(expected, 8, 6), test::RgbaEq(0x20, 0xc0, 0x40, 0xff));
  editor::tests::CompareBitmapToBitmap(
      RenderInBoxFloodGroup("<foreignObject x='4' y='3' width='8' height='6'/>"), expected,
      "foreign_object_bounding_box", editor::tests::PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, CssGeometryProperties) {
  editor::tests::CompareBitmapToBitmap(
      RenderInBoxFloodGroup("<style>#fo { x: 4px; y: 3px; width: 8px; height: 6px; }</style>"
                            "<foreignObject id='fo'/>"),
      RenderInBoxFloodGroup("<rect x='4' y='3' width='8' height='6' fill='none'/>"),
      "foreign_object_css_geometry", editor::tests::PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, TransformOriginIsTheViewBox) {
  // `transform-box` defaults to `view-box`, so the scale pivots on the user-space origin, not on the
  // rectangle's corner.
  editor::tests::CompareBitmapToBitmap(
      RenderInBoxFloodGroup(
          "<foreignObject x='2' y='2' width='4' height='3' style='transform: scale(2)'/>"),
      RenderInBoxFloodGroup(
          "<rect x='2' y='2' width='4' height='3' fill='none' style='transform: scale(2)'/>"),
      "foreign_object_transform_origin", editor::tests::PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, MissingZeroOrNegativeSizeIsEmpty) {
  // A missing size is `auto`, which is zero for foreignObject, and a negative size is invalid and
  // also `auto`. The box stays empty, so the group draws no flood.
  for (const std::string_view geometry :
       {"", "width='8'", "height='8'", "width='0' height='8'", "width='8' height='0'",
        "width='-8' height='8'", "width='8' height='-8'"}) {
    SCOPED_TRACE(geometry);
    editor::tests::CompareBitmapToBitmap(
        RenderInBoxFloodGroup("<foreignObject x='4' y='4' " + std::string(geometry) + "/>"),
        Render(kBackdrop), "foreign_object_empty", editor::tests::PixelmatchIdentityParams());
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
