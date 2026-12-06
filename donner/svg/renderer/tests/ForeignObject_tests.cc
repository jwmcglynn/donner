/// @file
/// `<foreignObject>` reserves a rectangle but paints no content of its own: its children are never
/// rendered and never reach a bounding box, its rectangle is its object bounding box, and a
/// missing, zero or negative size leaves that rectangle empty. Each case renders a document with a
/// `foreignObject` and compares it with an equivalent document that states the expected result
/// with ordinary SVG, usually a `rect` with no fill in its place.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;

constexpr std::string_view kBackdrop = "<rect width='16' height='16' fill='#3070c0'/>";

/// A flood over the default filter region: the object bounding box of the filtered element,
/// grown by 10% on each side.
constexpr std::string_view kBoxFlood = "<filter id='box'><feFlood flood-color='#20c040'/></filter>";

/// Parses a 16x16 document around \p body, after the backdrop and \ref kBoxFlood. A parse error
/// fails the test and returns no document.
std::optional<SVGDocument> Parse(std::string_view body) {
  const std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" +
                             std::string(kBackdrop) + std::string(kBoxFlood) + std::string(body) +
                             "</svg>";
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

TEST(ForeignObjectTests, ContentIsNotRendered) {
  CompareBitmapToBitmap(
      Render("<foreignObject x='2' y='2' width='12' height='12' opacity='0.5'"
             " transform='rotate(10 8 8)'>"
             "<p xmlns='http://www.w3.org/1999/xhtml' style='background: red'>Text</p>"
             "<rect width='16' height='16' fill='red'/>"
             "<svg width='16' height='16'><rect width='16' height='16' fill='red'/></svg>"
             "</foreignObject>"),
      Render(""), "foreign_object_content_not_rendered", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, RectangleIsObjectBoundingBoxOfAncestor) {
  const RendererBitmap expected =
      Render("<g filter='url(#box)'><rect x='4' y='3' width='8' height='6' fill='none'/></g>");
  ASSERT_THAT(test::PixelAt(expected, 8, 6), test::RgbaEq(0x20, 0xc0, 0x40, 0xff));
  CompareBitmapToBitmap(
      Render("<g filter='url(#box)'><foreignObject x='4' y='3' width='8' height='6'/></g>"),
      expected, "foreign_object_ancestor_bounding_box", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, ChildrenDoNotReachAncestorBoundingBox) {
  // The child sits outside the rectangle; counting it would grow the group's box and the flood.
  CompareBitmapToBitmap(
      Render("<g filter='url(#box)'><foreignObject x='4' y='3' width='8' height='6'>"
             "<rect x='13' y='12' width='2' height='3'/></foreignObject></g>"),
      Render("<g filter='url(#box)'><rect x='4' y='3' width='8' height='6' fill='none'/></g>"),
      "foreign_object_children_not_in_bounding_box", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, CssGeometryProperties) {
  CompareBitmapToBitmap(
      Render("<style>#fo { x: 4px; y: 3px; width: 8px; height: 6px; }</style>"
             "<g filter='url(#box)'><foreignObject id='fo'/></g>"),
      Render("<g filter='url(#box)'><rect x='4' y='3' width='8' height='6' fill='none'/></g>"),
      "foreign_object_css_geometry", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, RuntimeGeometryEditsUpdateTheRectangle) {
  // Edits after a frame has been drawn, through the same renderer, reach the next frame.
  std::optional<SVGDocument> document =
      Parse("<g filter='url(#box)'><foreignObject id='fo' x='1' y='1' width='3' height='3'/></g>");
  ASSERT_TRUE(document.has_value());
  Renderer renderer;
  renderer.draw(*document);
  const RendererBitmap expected =
      Render("<g filter='url(#box)'><rect x='4' y='3' width='8' height='6' fill='none'/></g>");
  int beforeMismatches = 0;
  CompareBitmapToBitmap(renderer.takeSnapshot(), expected, "foreign_object_before_edit",
                        {.maxMismatchedPixels = 1 << 20}, &beforeMismatches);
  ASSERT_GT(beforeMismatches, 0) << "the edit must change the frame for this test to detect it";

  std::optional<SVGElement> element = document->querySelector("#fo");
  ASSERT_TRUE(element.has_value());
  element->setAttribute("x", "4");
  element->setAttribute("y", "3");
  element->setAttribute("width", "8");
  element->setAttribute("height", "6");
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), expected, "foreign_object_runtime_geometry_edit",
                        PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, TransformOriginIsTheViewBox) {
  // `transform-box` defaults to `view-box`, so the scale pivots on the user-space origin, not on
  // the rectangle's corner.
  CompareBitmapToBitmap(
      Render("<g filter='url(#box)'>"
             "<foreignObject x='2' y='2' width='4' height='3' style='transform: scale(2)'/></g>"),
      Render(
          "<g filter='url(#box)'>"
          "<rect x='2' y='2' width='4' height='3' fill='none' style='transform: scale(2)'/></g>"),
      "foreign_object_transform_origin", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, MissingZeroOrNegativeSizeIsEmpty) {
  // A missing size is `auto`, which is zero for foreignObject, and a negative size is invalid and
  // also `auto`. The box stays empty, so the group draws no flood.
  const RendererBitmap backdrop = Render("");
  const std::string_view geometries[] = {"",
                                         "width='8'",
                                         "height='8'",
                                         "width='0' height='8'",
                                         "width='8' height='0'",
                                         "width='-8' height='8'",
                                         "width='8' height='-8'"};
  for (size_t i = 0; i < std::size(geometries); ++i) {
    SCOPED_TRACE(geometries[i]);
    CompareBitmapToBitmap(Render("<g filter='url(#box)'><foreignObject x='4' y='4' " +
                                 std::string(geometries[i]) + "/></g>"),
                          backdrop, "foreign_object_empty_" + std::to_string(i),
                          PixelmatchIdentityParams());
  }
}

TEST(ForeignObjectTests, OwnFilterRunsWithNothingBound) {
  // A generating primitive paints its region even though the element has no content of its own.
  const RendererBitmap expected =
      Render("<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#box)'/>");
  ASSERT_THAT(test::PixelAt(expected, 8, 6), test::RgbaEq(0x20, 0xc0, 0x40, 0xff));
  CompareBitmapToBitmap(
      Render("<foreignObject x='4' y='3' width='8' height='6' filter='url(#box)'/>"), expected,
      "foreign_object_own_filter", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, OwnOpacityAppliesToFilterOutput) {
  CompareBitmapToBitmap(
      Render("<foreignObject x='4' y='3' width='8' height='6' filter='url(#box)' opacity='0.5'/>"),
      Render("<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#box)'"
             " opacity='0.5'/>"),
      "foreign_object_own_opacity", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, OwnClipPathUsesTheRectangle) {
  constexpr std::string_view kClip =
      "<clipPath id='clip' clipPathUnits='objectBoundingBox'><circle cx='.5' cy='.5' r='.4'/>"
      "</clipPath>";
  CompareBitmapToBitmap(
      Render(std::string(kClip) +
             "<foreignObject x='4' y='3' width='8' height='6' filter='url(#box)'"
             " clip-path='url(#clip)'/>"),
      Render(std::string(kClip) +
             "<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#box)'"
             " clip-path='url(#clip)'/>"),
      "foreign_object_own_clip_path", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, OwnMaskAppliesToFilterOutput) {
  // The mask applies to the filter output over the rectangle, as for an empty shape.
  constexpr std::string_view kHalf =
      "<defs>"
      "<mask id='half' maskContentUnits='objectBoundingBox'>"
      "<rect width='.5' height='1' fill='white'/></mask>"
      "<mask id='left' maskUnits='userSpaceOnUse' x='0' y='0' width='16' height='16'>"
      "<rect width='8' height='16' fill='white'/></mask>"
      "<filter id='imgFilter'><feImage href='#swatch'/></filter>"
      "<rect id='swatch' x='0' y='0' width='16' height='16' fill='#e06020'/>"
      "</defs>";
  const RendererBitmap expected =
      Render(std::string(kHalf) +
             "<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#box)' "
             "mask='url(#half)'/>");
  ASSERT_THAT(test::PixelAt(expected, 5, 5), test::RgbaEq(0x20, 0xc0, 0x40, 0xff));
  CompareBitmapToBitmap(Render(std::string(kHalf) +
                               "<foreignObject x='4' y='3' width='8' height='6' filter='url(#box)' "
                               "mask='url(#half)'/>"),
                        expected, "foreign_object_own_mask", PixelmatchIdentityParams());

  CompareBitmapToBitmap(
      Render(std::string(kHalf) +
             "<foreignObject x='4' y='3' width='8' height='6' filter='url(#imgFilter)' "
             "mask='url(#half)'/>"),
      Render(std::string(kHalf) +
             "<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#imgFilter)' "
             "mask='url(#half)'/>"),
      "foreign_object_feimage_obb_mask", PixelmatchIdentityParams());

  CompareBitmapToBitmap(
      Render(std::string(kHalf) +
             "<foreignObject x='4' y='3' width='8' height='6' filter='url(#box)' "
             "mask='url(#left)'/>"),
      Render(std::string(kHalf) +
             "<rect x='4' y='3' width='8' height='6' fill='none' filter='url(#box)' "
             "mask='url(#left)'/>"),
      "foreign_object_flood_userspace_mask", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, UseInstanceKeepsRectangleAndSkipsChildren) {
  CompareBitmapToBitmap(
      Render("<defs><foreignObject id='fo' x='4' y='3' width='8' height='6'>"
             "<rect width='16' height='16' fill='red'/></foreignObject></defs>"
             "<g filter='url(#box)'><use href='#fo' x='2' y='4'/></g>"),
      Render("<defs><rect id='r' x='4' y='3' width='8' height='6' fill='none'/></defs>"
             "<g filter='url(#box)'><use href='#r' x='2' y='4'/></g>"),
      "foreign_object_use_instance", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, GeometrySettersInvalidateLayout) {
  std::optional<SVGDocument> document =
      Parse("<g filter='url(#box)'><foreignObject id='fo' x='1' y='1' width='3' height='3'/></g>");
  ASSERT_THAT(document, testing::Ne(std::nullopt));
  Renderer renderer;
  renderer.draw(*document);
  CompareBitmapToBitmap(
      renderer.takeSnapshot(),
      Render("<g filter='url(#box)'><rect x='1' y='1' width='3' height='3' fill='none'/></g>"),
      "foreign_object_before_setters", PixelmatchIdentityParams());

  std::optional<SVGElement> element = document->querySelector("#fo");
  ASSERT_THAT(element, testing::Ne(std::nullopt));
  SVGForeignObjectElement foreign = element->cast<SVGForeignObjectElement>();
  foreign.setX(Lengthd(6, Lengthd::Unit::None));
  foreign.setY(Lengthd(5, Lengthd::Unit::None));
  foreign.setWidth(Lengthd(8, Lengthd::Unit::None));
  foreign.setHeight(Lengthd(6, Lengthd::Unit::None));
  renderer.draw(*document);
  CompareBitmapToBitmap(
      renderer.takeSnapshot(),
      Render("<g filter='url(#box)'><rect x='6' y='5' width='8' height='6' fill='none'/></g>"),
      "foreign_object_after_setters", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, IsAnEligibleSwitchChild) {
  CompareBitmapToBitmap(Render("<switch><foreignObject width='8' height='8'/>"
                               "<rect width='16' height='16' fill='red'/></switch>"),
                        Render(""), "foreign_object_switch_selected", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, SwitchFallsBackPastUnsupportedExtension) {
  CompareBitmapToBitmap(Render("<switch><foreignObject width='8' height='8'"
                               " requiredExtensions='http://www.w3.org/1999/xhtml'/>"
                               "<rect x='4' y='4' width='8' height='8' fill='#20c040'/></switch>"),
                        Render("<rect x='4' y='4' width='8' height='8' fill='#20c040'/>"),
                        "foreign_object_switch_fallback", PixelmatchIdentityParams());
}

TEST(ForeignObjectTests, SwitchSelectsElementWhoseExtensionTheHostDeclares) {
  // With the extension declared the switch selects the element, whose filter draws, and skips
  // the fallback.
  constexpr std::string_view kSwitch =
      "<switch><foreignObject x='4' y='3' width='8' height='6' filter='url(#box)'"
      " requiredExtensions='https://example.org/host-content'/>"
      "<rect width='16' height='16' fill='red'/></switch>";
  std::optional<SVGDocument> document = Parse(kSwitch);
  ASSERT_THAT(document.has_value(), testing::IsTrue());
  document->setSupportedExtensions({RcString("https://example.org/host-content")});
  Renderer renderer;
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(),
                        Render("<rect x='4' y='3' width='8' height='6' fill='none'"
                               " filter='url(#box)'/>"),
                        "foreign_object_switch_declared", PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::svg
