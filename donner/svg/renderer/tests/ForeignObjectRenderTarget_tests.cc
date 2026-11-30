/// @file
/// A frame bound to a `<foreignObject>` with SVGForeignObjectElement::setRenderTarget is drawn
/// stretched over the element's rectangle, under the element's transform and effects. Each pixel
/// case renders a document with a bound frame and compares it with an expected bitmap composed
/// independently: the rendered backdrop with the frame's pixels written in at integer device
/// offsets, at 1:1 scale or at an integer scale with nearest-neighbor sampling.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/components/resources/RenderTargetComponent.h"
#include "donner/svg/renderer/RenderSnapshot.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
#include "donner/svg/renderer/geode/GeodeResourceBudget.h"
#endif

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;
using testing::Eq;
using testing::IsFalse;
using testing::IsTrue;
using testing::Ne;

using Rgba = std::array<std::uint8_t, 4>;

constexpr std::string_view kBackdrop = "<rect width='16' height='16' fill='#3070c0'/>";

/// The 16x16 source of a document drawing \p body over the backdrop.
std::string Source(std::string_view body) {
  return "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" +
         std::string(kBackdrop) + std::string(body) + "</svg>";
}

/// Parses \p source. A parse error fails the test and returns no document.
std::optional<SVGDocument> ParseSource(std::string_view source) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Parse error: " << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

/// The rendered frame of \p document.
RendererBitmap RenderDocument(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// The rendered frame of \p body, or an empty bitmap after a parse error.
RendererBitmap Render(std::string_view body) {
  std::optional<SVGDocument> document = ParseSource(Source(body));
  return document ? RenderDocument(*document) : RendererBitmap{};
}

/// The `foreignObject` with id `fo` in \p document.
SVGForeignObjectElement ForeignObject(SVGDocument& document) {
  std::optional<SVGElement> element = document.querySelector("#fo");
  EXPECT_THAT(element.has_value(), IsTrue()) << "the document has no #fo element";
  return element->cast<SVGForeignObjectElement>();
}

/// An opaque pixel that differs at every position of a frame up to 5x5.
Rgba PatternPixel(int x, int y) {
  return {static_cast<std::uint8_t>(20 + 45 * x), static_cast<std::uint8_t>(30 + 40 * y), 200, 255};
}

/// A tightly packed straight-alpha frame of \p size with \ref PatternPixel at every position.
RendererBitmap PatternFrame(Vector2i size) {
  RendererBitmap frame;
  frame.dimensions = size;
  frame.rowBytes = static_cast<std::size_t>(size.x) * 4u;
  frame.alphaType = AlphaType::Unpremultiplied;
  frame.pixels.resize(frame.rowBytes * static_cast<std::size_t>(size.y));
  for (int y = 0; y < size.y; ++y) {
    for (int x = 0; x < size.x; ++x) {
      const Rgba pixel = PatternPixel(x, y);
      std::copy(pixel.begin(), pixel.end(),
                frame.pixels.begin() + static_cast<std::ptrdiff_t>(y * frame.rowBytes + x * 4));
    }
  }
  return frame;
}

/// A tightly packed straight-alpha frame of \p size filled with \p color.
RendererBitmap SolidFrame(Vector2i size, Rgba color) {
  RendererBitmap frame = PatternFrame(size);
  for (std::size_t offset = 0; offset < frame.pixels.size(); offset += 4) {
    std::copy(color.begin(), color.end(),
              frame.pixels.begin() + static_cast<std::ptrdiff_t>(offset));
  }
  return frame;
}

/// The straight-alpha pixel of \p bitmap at (x, y).
Rgba ReadPixel(const RendererBitmap& bitmap, int x, int y) {
  const std::size_t offset =
      static_cast<std::size_t>(y) * bitmap.rowBytes + static_cast<std::size_t>(x) * 4u;
  return {bitmap.pixels[offset], bitmap.pixels[offset + 1], bitmap.pixels[offset + 2],
          bitmap.pixels[offset + 3]};
}

/**
 * Builds an expected bitmap only, with no tolerance or acceptance logic: the comparison is always
 * CompareBitmapToBitmap with identity parameters. The compare library has no composition helper.
 *
 * \p backdrop with the opaque pixels of \p frame written in, each scaled to a \p scale block, with
 * the frame's top-left corner at \p offset. Transparent frame pixels leave the backdrop.
 */
RendererBitmap Composed(RendererBitmap backdrop, const RendererBitmap& frame, Vector2i offset,
                        Vector2i scale = Vector2i(1, 1)) {
  for (int y = 0; y < frame.dimensions.y * scale.y; ++y) {
    for (int x = 0; x < frame.dimensions.x * scale.x; ++x) {
      const Rgba pixel = ReadPixel(frame, x / scale.x, y / scale.y);
      if (pixel[3] == 0) {
        continue;
      }
      const std::size_t target = static_cast<std::size_t>(offset.y + y) * backdrop.rowBytes +
                                 static_cast<std::size_t>(offset.x + x) * 4u;
      std::copy(pixel.begin(), pixel.end(),
                backdrop.pixels.begin() + static_cast<std::ptrdiff_t>(target));
    }
  }
  return backdrop;
}

/// The 4x3 pattern frame drawn at (3, 5) on the backdrop.
constexpr std::string_view kElement = "<foreignObject id='fo' x='3' y='5' width='4' height='3'/>";
const Vector2i kFrameSize(4, 3);
const Vector2i kFrameOffset(3, 5);

/// Renders \p body with the pattern frame bound to its `#fo` element.
RendererBitmap RenderBound(std::string_view body, RendererBitmap frame = PatternFrame(kFrameSize)) {
  std::optional<SVGDocument> document = ParseSource(Source(body));
  if (!document) {
    return {};
  }
  EXPECT_THAT(ForeignObject(*document).setRenderTarget(RendererImage(std::move(frame))), IsTrue());
  return RenderDocument(*document);
}

TEST(ForeignObjectRenderTargetTests, DrawsBoundFrameInRectangle) {
  CompareBitmapToBitmap(RenderBound(kElement),
                        Composed(Render(""), PatternFrame(kFrameSize), kFrameOffset),
                        "foreign_object_frame_1to1", PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, DrawsUnderElementTransform) {
  CompareBitmapToBitmap(
      RenderBound("<g transform='translate(2 1)'><foreignObject id='fo' x='3' y='5' width='4' "
                  "height='3' transform='translate(5 2)'/></g>"),
      Composed(Render(""), PatternFrame(kFrameSize), kFrameOffset + Vector2i(7, 3)),
      "foreign_object_frame_transform", PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, FrameStretchesToFillRectangle) {
  // Nearest-neighbor sampling at integer scales makes the expected pixels exact; the scale differs
  // per axis because fill mapping does not keep the frame's aspect ratio.
  CompareBitmapToBitmap(
      RenderBound("<foreignObject id='fo' x='2' y='4' width='12' height='6' "
                  "image-rendering='pixelated'/>",
                  PatternFrame(Vector2i(4, 2))),
      Composed(Render(""), PatternFrame(Vector2i(4, 2)), Vector2i(2, 4), Vector2i(3, 3)),
      "foreign_object_frame_stretch", PixelmatchIdentityParams());
  CompareBitmapToBitmap(
      RenderBound("<foreignObject id='fo' x='1' y='1' width='8' height='3' "
                  "image-rendering='pixelated'/>",
                  PatternFrame(Vector2i(4, 3))),
      Composed(Render(""), PatternFrame(Vector2i(4, 3)), Vector2i(1, 1), Vector2i(2, 1)),
      "foreign_object_frame_fill_aspect", PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, PremultipliedPaddedFrameDrawsLikeStraightAlpha) {
  // The same pixels, premultiplied with one fully transparent pixel and four bytes of padding at
  // the end of every row.
  const RendererBitmap straight = [] {
    RendererBitmap frame = PatternFrame(kFrameSize);
    std::fill_n(frame.pixels.begin() + 4, 4, 0);
    return frame;
  }();
  RendererBitmap premultiplied;
  premultiplied.dimensions = kFrameSize;
  premultiplied.alphaType = AlphaType::Premultiplied;
  premultiplied.rowBytes = straight.rowBytes + 4u;
  premultiplied.pixels.assign(premultiplied.rowBytes * kFrameSize.y, 0xee);
  for (int y = 0; y < kFrameSize.y; ++y) {
    for (int x = 0; x < kFrameSize.x; ++x) {
      const Rgba pixel = ReadPixel(straight, x, y);
      for (int channel = 0; channel < 4; ++channel) {
        premultiplied.pixels[y * premultiplied.rowBytes + x * 4 + channel] =
            channel == 3 ? pixel[3] : static_cast<std::uint8_t>(pixel[channel] * pixel[3] / 255);
      }
    }
  }

  CompareBitmapToBitmap(RenderBound(kElement, std::move(premultiplied)),
                        Composed(Render(""), straight, kFrameOffset),
                        "foreign_object_frame_premultiplied", PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, RebindingDrawsTheNewFrame) {
  std::optional<SVGDocument> document = ParseSource(Source(kElement));
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = ForeignObject(*document);
  const RendererBitmap first = SolidFrame(kFrameSize, {200, 40, 40, 255});
  const RendererBitmap second = SolidFrame(kFrameSize, {40, 200, 40, 255});
  const RendererBitmap backdrop = Render("");

  // One renderer across the frames, so a conversion or texture it keeps would be reused.
  Renderer renderer;
  for (const RendererBitmap* frame : {&first, &second, &first}) {
    ASSERT_THAT(element.setRenderTarget(RendererImage(*frame)), IsTrue());
    renderer.draw(*document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), Composed(backdrop, *frame, kFrameOffset),
                          "foreign_object_frame_rebind", PixelmatchIdentityParams());
  }
}

TEST(ForeignObjectRenderTargetTests, ClearingTheFramePaintsNothing) {
  std::optional<SVGDocument> document = ParseSource(Source(kElement));
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = ForeignObject(*document);
  EXPECT_THAT(element.hasRenderTarget(), IsFalse());

  Renderer renderer;
  ASSERT_THAT(element.setRenderTarget(RendererImage(PatternFrame(kFrameSize))), IsTrue());
  EXPECT_THAT(element.hasRenderTarget(), IsTrue());
  renderer.draw(*document);
  element.clearRenderTarget();
  EXPECT_THAT(element.hasRenderTarget(), IsFalse());
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Render(""), "foreign_object_frame_cleared",
                        PixelmatchIdentityParams());

  // Binding an empty image clears the binding too.
  ASSERT_THAT(element.setRenderTarget(RendererImage(PatternFrame(kFrameSize))), IsTrue());
  EXPECT_THAT(element.setRenderTarget(RendererImage()), IsTrue());
  EXPECT_THAT(element.hasRenderTarget(), IsFalse());
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Render(""), "foreign_object_frame_empty_image",
                        PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, UseDrawsTheSameFrame) {
  const RendererBitmap frame = PatternFrame(kFrameSize);
  CompareBitmapToBitmap(
      RenderBound(std::string(kElement) + "<use href='#fo' x='6' y='-4'/>"),
      Composed(Composed(Render(""), frame, kFrameOffset), frame, kFrameOffset + Vector2i(6, -4)),
      "foreign_object_frame_use", PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, GroupOpacityAppliesToFrame) {
  const Rgba color{200, 40, 40, 255};
  CompareBitmapToBitmap(
      RenderBound("<g opacity='0.5'><foreignObject id='fo' x='3' y='5' width='4' height='3'/></g>",
                  SolidFrame(kFrameSize, color)),
      Render("<g opacity='0.5'><rect x='3' y='5' width='4' height='3' fill='rgb(200,40,40)'/></g>"),
      "foreign_object_frame_opacity", PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, ClipPathAndMaskApplyToFrame) {
  const RendererBitmap frame = PatternFrame(kFrameSize);
  RendererBitmap leftHalf = frame;
  for (int y = 0; y < kFrameSize.y; ++y) {
    std::fill_n(leftHalf.pixels.begin() + y * leftHalf.rowBytes + 8, 8, 0);
  }
  const RendererBitmap expected = Composed(Render(""), leftHalf, kFrameOffset);

  CompareBitmapToBitmap(
      RenderBound("<clipPath id='c' clipPathUnits='userSpaceOnUse'>"
                  "<rect x='0' y='0' width='5' height='16'/></clipPath>"
                  "<foreignObject id='fo' x='3' y='5' width='4' height='3' clip-path='url(#c)'/>"),
      expected, "foreign_object_frame_clip_path", PixelmatchIdentityParams());
  const RendererBitmap masked = RenderBound(
      "<mask id='m' maskUnits='userSpaceOnUse' x='0' y='0' width='16' height='16' "
      "style='mask-type: alpha'>"
      "<rect x='0' y='0' width='5' height='16' fill='white'/></mask>"
      "<foreignObject id='fo' x='3' y='5' width='4' height='3' mask='url(#m)'/>");
  const Rgba kept = PatternPixel(0, 0);
  EXPECT_THAT(test::PixelAt(masked, kFrameOffset.x, kFrameOffset.y),
              test::RgbaEq(kept[0], kept[1], kept[2], kept[3]));
  CompareBitmapToBitmap(masked, expected, "foreign_object_frame_mask", PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, OverflowClipDoesNotClipFilterOutput) {
  // The rectangle clips the frame's draw only: a filter that moves the frame outside the
  // rectangle still shows it there, whatever the overflow.
  constexpr std::string_view kShift =
      "<filter id='shift' x='-2' y='-2' width='5' height='5'><feOffset dx='5'/></filter>";
  const RendererBitmap frame = PatternFrame(kFrameSize);
  const RendererBitmap expected = Composed(Render(""), frame, kFrameOffset + Vector2i(5, 0));
  for (std::string_view overflow : {"visible", "hidden", "scroll"}) {
    SCOPED_TRACE(overflow);
    CompareBitmapToBitmap(
        RenderBound(std::string(kShift) +
                    "<foreignObject id='fo' x='3' y='5' width='4' height='3' filter='url(#shift)' "
                    "style='overflow: " +
                    std::string(overflow) + "'/>"),
        expected, "foreign_object_frame_overflow_filter", PixelmatchIdentityParams());
  }
}

TEST(ForeignObjectRenderTargetTests, OverflowClipFollowsElementTransform) {
  // The rectangle clip is in the element's own space, so under a transform it still covers the
  // whole frame.
  CompareBitmapToBitmap(
      RenderBound("<foreignObject id='fo' x='1' y='1' width='4' height='3' "
                  "image-rendering='pixelated' transform='translate(2 1) scale(2)' "
                  "style='overflow: hidden'/>"),
      Composed(Render(""), PatternFrame(kFrameSize), Vector2i(4, 3), Vector2i(2, 2)),
      "foreign_object_frame_overflow_transform", PixelmatchIdentityParams());
}

/// A GPU frame that records any attempt to read it back.
class CountingTexture : public RendererTextureSnapshot {
public:
  explicit CountingTexture(Vector2i dimensions) : dimensions_(dimensions) {}

  Vector2i dimensions() const override { return dimensions_; }
  AlphaType alphaType() const override { return AlphaType::Premultiplied; }
  RendererBitmap takeSnapshot() const override {
    readbacks.fetch_add(1);
    return {};
  }

  /// Readbacks attempted.
  mutable std::atomic<int> readbacks = 0;

private:
  Vector2i dimensions_;
};

TEST(ForeignObjectRenderTargetTests, TextureFramePaintsNothingAndIsCounted) {
  std::optional<SVGDocument> document = ParseSource(Source(kElement));
  ASSERT_THAT(document.has_value(), IsTrue());
  auto texture = std::make_shared<CountingTexture>(kFrameSize);
  ASSERT_THAT(ForeignObject(*document).setRenderTarget(RendererImage(texture)), IsTrue());
  EXPECT_THAT(ForeignObject(*document).hasRenderTarget(), IsTrue());

  CompareBitmapToBitmap(RenderDocument(*document), Render(""), "foreign_object_texture_frame",
                        PixelmatchIdentityParams());
  const auto& counters = document->registry().ctx().get<components::RenderTargetCounters>();
  EXPECT_THAT(counters.skippedTextureDraws, Eq(1u));
  EXPECT_THAT(texture->readbacks.load(), Eq(0)) << "a GPU frame must never be read back";
}

TEST(ForeignObjectRenderTargetTests, SourceAndReparsedDocumentCarryNoBinding) {
  const std::string source = Source(kElement);
  std::optional<SVGDocument> document = ParseSource(source);
  ASSERT_THAT(document.has_value(), IsTrue());
  const std::uint64_t sourceVersion = document->sourceVersion();
  const std::uint64_t revision = document->handle()->revision();

  ASSERT_THAT(ForeignObject(*document).setRenderTarget(RendererImage(PatternFrame(kFrameSize))),
              IsTrue());
  EXPECT_THAT(document->handle()->revision(), Ne(revision))
      << "binding is a document change that a render scheduler must see";
  EXPECT_THAT(document->sourceVersion(), Eq(sourceVersion));
  EXPECT_THAT(std::string(document->source()), Eq(source))
      << "a binding is never serialized into the source";

  std::optional<SVGDocument> reparsed = ParseSource(document->source());
  ASSERT_THAT(reparsed.has_value(), IsTrue());
  EXPECT_THAT(ForeignObject(*reparsed).hasRenderTarget(), IsFalse());
  CompareBitmapToBitmap(RenderDocument(*reparsed), Render(""), "foreign_object_reparsed",
                        PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, FrameNeverRendersInAnotherDocument) {
  std::optional<SVGDocument> bound = ParseSource(Source(kElement));
  std::optional<SVGDocument> other = ParseSource(Source(kElement));
  ASSERT_THAT(bound.has_value() && other.has_value(), IsTrue());
  ASSERT_THAT(ForeignObject(*bound).setRenderTarget(RendererImage(PatternFrame(kFrameSize))),
              IsTrue());

  EXPECT_THAT(ForeignObject(*other).hasRenderTarget(), IsFalse());
  CompareBitmapToBitmap(RenderDocument(*other), Render(""), "foreign_object_other_document",
                        PixelmatchIdentityParams());
}

TEST(ForeignObjectRenderTargetTests, DrawSamplesTheFrameBoundWhenItWasRecorded) {
  // Under concurrent DOM access the driver records a draw under document access and replays it
  // without holding access, so a host can bind a new frame in between. The replay must show the
  // frame bound when the draw was recorded, whole.
  std::optional<SVGDocument> document = ParseSource(Source(kElement));
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = ForeignObject(*document);
  const RendererBitmap recorded = SolidFrame(kFrameSize, {200, 40, 40, 255});
  const RendererBitmap bound = SolidFrame(kFrameSize, {40, 200, 40, 255});
  ASSERT_THAT(element.setRenderTarget(RendererImage(recorded)), IsTrue());
  document->setThreadingMode(ThreadingMode::ConcurrentDom);
  const RendererBitmap backdrop = Render("");

  Renderer renderer;
  RendererDriver driver(renderer);
  const RenderSnapshot snapshot = driver.captureRenderSnapshot(*document);
  ASSERT_THAT(element.setRenderTarget(RendererImage(bound)), IsTrue());
  driver.draw(snapshot);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Composed(backdrop, recorded, kFrameOffset),
                        "foreign_object_frame_recorded", PixelmatchIdentityParams());

  driver.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Composed(backdrop, bound, kFrameOffset),
                        "foreign_object_frame_next_draw", PixelmatchIdentityParams());
}

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
/// The resident texture bytes Geode charged to \p document.
std::uint64_t ResidentImageBytes(SVGDocument& document) {
  const auto* budget =
      document.registry().ctx().find<std::shared_ptr<geode::GeodeDocumentGeometryBudget>>();
  return budget != nullptr && *budget != nullptr ? (*budget)->imageBytes() : 0u;
}

TEST(ForeignObjectRenderTargetTests, GeodeUploadsEachBoundFrameOnce) {
  std::optional<SVGDocument> document = ParseSource(Source(kElement));
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = ForeignObject(*document);
  constexpr std::uint64_t kFrameBytes = 4u * 3u * 4u;

  Renderer renderer;
  ASSERT_THAT(element.setRenderTarget(RendererImage(PatternFrame(kFrameSize))), IsTrue());
  for (int draw = 0; draw < 3; ++draw) {
    renderer.draw(*document);
    EXPECT_THAT(ResidentImageBytes(*document), Eq(kFrameBytes))
        << "an unchanged frame keeps one texture across draws";
  }
  ASSERT_THAT(element.setRenderTarget(RendererImage(SolidFrame(kFrameSize, {1, 2, 3, 255}))),
              IsTrue());
  renderer.draw(*document);
  renderer.draw(*document);
  EXPECT_THAT(ResidentImageBytes(*document), Eq(kFrameBytes))
      << "a new frame replaces the texture instead of adding one";

  ASSERT_THAT(element.setRenderTarget(RendererImage(std::make_shared<CountingTexture>(kFrameSize))),
              IsTrue());
  renderer.draw(*document);
  renderer.draw(*document);
  EXPECT_THAT(ResidentImageBytes(*document), Eq(0u)) << "a GPU frame uploads nothing";
}
#endif

}  // namespace
}  // namespace donner::svg
