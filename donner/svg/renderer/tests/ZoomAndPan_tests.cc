/// @file
/// The zoom and pan of a document render like the same transform written on its root.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Vector2.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;

/// A document of \p size with \p rootTransform on its root, whose nested viewport, filter, pattern
/// and non-scaling stroke all depend on the resolution of the canvas.
///
/// The transform of a root `svg` is relative to the center of the canvas by default, and the zoom
/// to its origin, so the document sets `transform-origin` to compare them.
SVGDocument Parse(std::string_view rootTransform, const Vector2i& size = Vector2i(48, 32)) {
  const std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" + std::to_string(size.x) +
      "\" height=\"" + std::to_string(size.y) +
      "\" viewBox=\"0 0 24 16\" style=\"transform-origin: 0 0\" transform=\"" +
      std::string(rootTransform) + R"svg(">
        <filter id="f"><feGaussianBlur stdDeviation="0.5"/></filter>
        <pattern id="p" width="3" height="3" patternUnits="userSpaceOnUse">
          <circle cx="1.5" cy="1.5" r="1" fill="purple"/>
        </pattern>
        <rect x="2" y="2" width="8" height="6" fill="blue"/>
        <circle id="disc" cx="16" cy="5" r="3" fill="green" filter="url(#f)"/>
        <svg x="3" y="9" width="8" height="5" viewBox="0 0 4 4">
          <path d="M 0 0 L 9 4" stroke="red"/>
        </svg>
        <rect x="13" y="9" width="8" height="5" fill="url(#p)" stroke="black"
              vector-effect="non-scaling-stroke"/>
      </svg>)svg";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, NoParseError());
  return std::move(parsed).result();
}

RendererBitmap Draw(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// All views refer to string literals.
struct ZoomCase {
  std::string_view label;
  double scale;
  Vector2d translate;
  std::string_view rootTransform;  //!< The same transform, for a root that has none of its own.
};

const ZoomCase kZooms[] = {
    {"zoom_in", 2.0, Vector2d(), "scale(2)"},
    {"zoom_out", 0.5, Vector2d(), "scale(0.5)"},
    {"pan", 1.0, Vector2d(7, -5), "translate(7 -5)"},
    {"zoom_and_pan", 1.5, Vector2d(-10, 6), "translate(-10 6) scale(1.5)"},
    {"mirror", -1.0, Vector2d(30, 20), "translate(30 20) scale(-1)"},
    {"hidden", 0.0, Vector2d(5, 5), "scale(0)"},
};

TEST(ZoomAndPanTests, RendersLikeTheSameRootTransform) {
  for (const ZoomCase& zoom : kZooms) {
    SCOPED_TRACE(zoom.label);
    SVGDocument document = Parse("");
    Renderer renderer;
    renderer.draw(document);
    const RendererBitmap before = renderer.takeSnapshot();

    document.svgElement().setCurrentScale(zoom.scale);
    document.svgElement().setCurrentTranslate(zoom.translate);
    renderer.draw(document);
    const RendererBitmap zoomed = renderer.takeSnapshot();
    SVGDocument expected = Parse(zoom.rootTransform);
    CompareBitmapToBitmap(zoomed, Draw(expected), zoom.label, PixelmatchIdentityParams());

    auto anyDifference = PixelmatchIdentityParams();
    anyDifference.maxMismatchedPixels = std::numeric_limits<int>::max();
    int changedPixels = 0;
    CompareBitmapToBitmap(zoomed, before, std::string(zoom.label) + "_changes", anyDifference,
                          &changedPixels);
    EXPECT_GT(changedPixels, 0);

    document.svgElement().setCurrentScale(1.0);
    document.svgElement().setCurrentTranslate(Vector2d());
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), before, std::string(zoom.label) + "_reset",
                          PixelmatchIdentityParams());
  }
}

/// Zoom and pan apply after the root's own transform.
TEST(ZoomAndPanTests, AppliesOutsideTheRootTransform) {
  SVGDocument document = Parse("translate(4 2) scale(0.75)");
  document.svgElement().setCurrentScale(1.5);
  document.svgElement().setCurrentTranslate(Vector2d(-6, 3));
  SVGDocument expected = Parse("translate(-6 3) scale(1.5) translate(4 2) scale(0.75)");
  CompareBitmapToBitmap(Draw(document), Draw(expected), "zoom_with_root_transform",
                        PixelmatchIdentityParams());
}

/// A zoom that overflows the matrix is not an error, and draws nothing.
TEST(ZoomAndPanTests, OverflowingZoomDrawsNothing) {
  SVGDocument document = Parse("");
  document.svgElement().setCurrentScale(std::numeric_limits<double>::max());
  SVGDocument expected = Parse("scale(0)");
  CompareBitmapToBitmap(Draw(document), Draw(expected), "zoom_overflow",
                        PixelmatchIdentityParams());
}

/// The root clips its overflow to the viewport, which only its own `transform` moves.
TEST(ZoomAndPanTests, RootOverflowClipStaysInPlace) {
  const auto parse = [](std::string_view attributes, std::string_view rect) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"48\" height=\"32\" " +
            std::string(attributes) + "><rect " + std::string(rect) + " fill=\"blue\"/></svg>",
        warnings);
    EXPECT_THAT(parsed, NoParseError());
    return std::move(parsed).result();
  };
  constexpr std::string_view kLargeRect = "x=\"-200\" y=\"-200\" width=\"600\" height=\"600\"";

  SVGDocument document = parse("overflow=\"hidden\"", kLargeRect);
  document.svgElement().setCurrentScale(0.5);
  document.svgElement().setCurrentTranslate(Vector2d(5, 5));
  SVGDocument expected = parse("", "width=\"48\" height=\"32\"");
  CompareBitmapToBitmap(Draw(document), Draw(expected), "zoom_overflow_clip",
                        PixelmatchIdentityParams());

  SVGDocument moved = parse("overflow=\"hidden\" transform=\"translate(8 4)\"", kLargeRect);
  moved.svgElement().setCurrentScale(0.5);
  SVGDocument expectedMoved = parse("", "x=\"8\" y=\"4\" width=\"40\" height=\"28\"");
  CompareBitmapToBitmap(Draw(moved), Draw(expectedMoved), "zoom_overflow_clip_root_transform",
                        PixelmatchIdentityParams());
}

/// A compositor that has already drawn one frame of a document, with its filtered element promoted.
struct Composited {
  explicit Composited(SVGDocument source) : document(std::move(source)) {
    render();
    // A filtered layer is retained between frames, unlike simple shapes, which are always redrawn.
    const std::optional<SVGElement> discElement = document.querySelector("#disc");
    if (!discElement) {
      ADD_FAILURE() << "The document has no #disc";
      return;
    }
    const Entity disc = discElement->entityHandle().entity();
    compositor.promoteEntity(disc);
    render();
    EXPECT_THAT(compositor::FallbackReasonToString(compositor.fallbackReasonsOf(disc)),
                testing::HasSubstr("Filter"));
  }

  void render() { compositor.renderFrame(RenderViewport{.size = Vector2d(document.canvasSize())}); }

  SVGDocument document;
  Renderer renderer;
  compositor::CompositorController compositor{document, renderer};
};

/// Zooming redraws the layers that a compositor retains, so the frame is the one that a new
/// compositor draws for the same root transform.
TEST(ZoomAndPanTests, CompositedFramesFollow) {
  Composited zoomed(Parse(""));
  for (const ZoomCase& zoom : kZooms) {
    SCOPED_TRACE(zoom.label);
    zoomed.document.svgElement().setCurrentScale(zoom.scale);
    zoomed.document.svgElement().setCurrentTranslate(zoom.translate);
    zoomed.render();
    Composited expected(Parse(zoom.rootTransform));
    CompareBitmapToBitmap(zoomed.renderer.takeSnapshot(), expected.renderer.takeSnapshot(),
                          std::string(zoom.label) + "_composited", PixelmatchIdentityParams());
  }
}

/// Composited frames also equal a direct render. The canvas is small because the software renderer
/// rounds nearly full coverage up only on surfaces over 32 pixels wide or 1024 pixels in total, so
/// on a larger canvas a small tile can differ from the direct render, with or without a zoom.
TEST(ZoomAndPanTests, CompositedFramesMatchDirectRender) {
  const Vector2i kSmallCanvas(24, 16);
  Composited zoomed(Parse("", kSmallCanvas));
  for (const ZoomCase& zoom : kZooms) {
    SCOPED_TRACE(zoom.label);
    zoomed.document.svgElement().setCurrentScale(zoom.scale);
    zoomed.document.svgElement().setCurrentTranslate(zoom.translate);
    zoomed.render();
    SVGDocument expected = Parse(zoom.rootTransform, kSmallCanvas);
    CompareBitmapToBitmap(zoomed.renderer.takeSnapshot(), Draw(expected),
                          std::string(zoom.label) + "_composited_direct",
                          PixelmatchIdentityParams());
  }
}

}  // namespace
}  // namespace donner::svg
