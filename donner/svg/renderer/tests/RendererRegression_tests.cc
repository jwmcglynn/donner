#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <source_location>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGFEOffsetElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/renderer/PixelFormatUtils.h"
#include "donner/svg/renderer/RenderSnapshot.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/renderer/RendererTinySkia.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/renderer/geode/GeodeNearestSampling.h"
#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"
#include "tiny_skia/Painter.h"
#include "tiny_skia/Pixmap.h"

namespace donner::svg {
namespace {

using test::ExpectSnapshotHasPixels;
using test::PixelAt;

using Params = ImageComparisonParams;

std::filesystem::path ResvgResourceRoot() {
  return Runfiles::instance().Rlocation("third_party/resvg-test-suite/");
}

/// A 2x2 solid red PNG as a data URI.
constexpr std::string_view kRedImageDataUri =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAEElEQVR4nGP4z8AARAwQCgAf7gP9i18U1AAAAABJRU5E"
    "rkJggg==";

/// A 2x2 solid blue PNG as a data URI. @see kRedImageDataUri
constexpr std::string_view kBlueImageDataUri =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAD0lEQVR4nGNgYPgPRmAKABf2A/1+6zfzAAAAAElFTkSu"
    "QmCC";

/// Parses a complete SVG document, failing the test on a parse error.
SVGDocument ParseSvg(std::string_view svg) {
  ParseWarningSink warnings;
  auto maybeResult = parser::SVGParser::ParseSVG(svg, warnings);
  if (maybeResult.hasError()) {
    ADD_FAILURE() << "SVG parse error: " << maybeResult.error();
    return SVGDocument();
  }
  return std::move(maybeResult.result());
}

/// Counts pixels with alpha above \p threshold in the given device row. An empty snapshot fails
/// the calling test instead of counting as a row with no opaque pixel.
int CountOpaqueInRow(const RendererBitmap& bitmap, int y, uint8_t threshold = 128,
                     std::source_location caller = std::source_location::current()) {
  if (!ExpectSnapshotHasPixels(bitmap, caller)) {
    return 0;
  }
  int count = 0;
  for (int x = 0; x < bitmap.dimensions.x; ++x) {
    if (PixelAt(bitmap, x, y, caller)[3] > threshold) {
      ++count;
    }
  }
  return count;
}

/// Counts pixels with alpha above \p threshold in the given device column. An empty snapshot fails
/// the calling test instead of counting as a column with no opaque pixel.
int CountOpaqueInColumn(const RendererBitmap& bitmap, int x, uint8_t threshold = 128,
                        std::source_location caller = std::source_location::current()) {
  if (!ExpectSnapshotHasPixels(bitmap, caller)) {
    return 0;
  }
  int count = 0;
  for (int y = 0; y < bitmap.dimensions.y; ++y) {
    if (PixelAt(bitmap, x, y, caller)[3] > threshold) {
      ++count;
    }
  }
  return count;
}

/// Length of the first run of pixels with alpha above \p threshold in device row \p y, at or after
/// \p startX. Leading transparent pixels are skipped; returns 0 when the row has no opaque pixel
/// at or after \p startX. An empty snapshot fails the calling test instead of measuring no run.
int FirstOpaqueRunLengthInRow(const RendererBitmap& bitmap, int y, int startX,
                              uint8_t threshold = 128,
                              std::source_location caller = std::source_location::current()) {
  if (!ExpectSnapshotHasPixels(bitmap, caller)) {
    return 0;
  }
  int length = 0;
  for (int x = startX; x < bitmap.dimensions.x; ++x) {
    if (PixelAt(bitmap, x, y, caller)[3] > threshold) {
      ++length;
    } else if (length > 0) {
      break;
    }
  }
  return length;
}

MATCHER_P2(IsWithin, expected, tolerance,
           "is within " + testing::PrintToString(tolerance) + " of " +
               testing::PrintToString(expected)) {
  return arg >= expected - tolerance && arg <= expected + tolerance;
}

/// Asserts a measured device extent, writing the bitmap that produced it as an undeclared output
/// when the measurement is off.
///
/// These measurements are geometric quantities pixelmatch cannot express (a stroke's device width,
/// a dash run length), so they are not bitmap comparisons - but a CI failure still has to ship the
/// image, which is what \ref WriteBitmapToTestOutputs is for.
///
/// A macro rather than a function so the failure names the asserting line rather than this one.
#define EXPECT_MEASURED_EXTENT(measured, expected, tolerance, bitmap, label, why) \
  EXPECT_THAT(measured, IsWithin(expected, tolerance))                            \
      << (why) << "; rendered bitmap: " << WriteBitmapToTestOutputs((bitmap), (label))

/// Markup for a single `vector-effect: non-scaling-stroke` path carrying \p transform, used to
/// compare a mutated document against a freshly parsed one.
std::string NonScalingStrokeMarkup(std::string_view transform) {
  return std::string(R"(<path id="p" d="M 10 10 L 10 26" fill="none" stroke="black")"
                     R"( stroke-width="12" vector-effect="non-scaling-stroke" transform=")") +
         std::string(transform) + R"(" />)";
}

/// A pattern-painted `non-scaling-stroke` under `scale(2, 1)` whose drawn stroke reaches device
/// columns 0..4 while its authored-width cull box ends at device x = -4. \p guardSubpath is
/// prepended to the path data; an off-canvas subpath there widens the cull box without drawing
/// anything inside the viewport, which isolates the culling decision.
std::string PatternEdgeStrokeSvg(std::string_view guardSubpath) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="60">
      <defs>
        <pattern id="pat" width="4" height="4" patternUnits="userSpaceOnUse">
          <rect width="4" height="4" fill="black"/>
        </pattern>
      </defs>
      <g transform="scale(2, 1)">
        <path d=")svg") +
         std::string(guardSubpath) +
         R"svg(M -12.5 5 L -12 55" fill="none" stroke="url(#pat)" stroke-width="40"
              vector-effect="non-scaling-stroke"/>
      </g>
    </svg>)svg";
}

/// A `non-scaling-stroke` sharp miter whose centerline bounds start at device x = 40, outside the
/// 28px canvas, but whose miter tip reaches device x = 17.6. @see PatternEdgeStrokeSvg for
/// \p guardSubpath.
std::string MiterTipStrokeSvg(std::string_view guardSubpath) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="28" height="60">
      <path d=")svg") +
         std::string(guardSubpath) +
         R"svg(M 100 0 L 40 30 L 100 60" fill="none" stroke="black" stroke-width="20"
            stroke-linejoin="miter" vector-effect="non-scaling-stroke"/>
    </svg>)svg";
}

/// A `non-scaling-stroke` diagonal whose square cap reaches into the viewport while its centerline
/// bounds, inflated by half the stroke width, sit entirely to the right of the canvas. The join is
/// round so the miter allowance cannot mask the cap's contribution. @see PatternEdgeStrokeSvg for
/// \p guardSubpath.
std::string SquareCapStrokeSvg(std::string_view guardSubpath) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="28" height="60">
      <path d=")svg") +
         std::string(guardSubpath) +
         R"svg(M 100 100 L 40 40" fill="none" stroke="black" stroke-width="20"
            stroke-linecap="square" stroke-linejoin="round"
            vector-effect="non-scaling-stroke"/>
    </svg>)svg";
}

/// One `vector-effect: non-scaling-stroke` shape drawn twice under different anisotropic CTMs,
/// either as two `<use>` copies of a single shape entity or as two independent copies of the same
/// markup. The two documents must render identically.
std::string TwoInstanceStrokeSvg(bool useShadowTrees) {
  constexpr std::string_view kShapeAttributes =
      R"svg(d="M 10 10 L 40 10 L 40 40" fill="none" stroke="black" stroke-width="8"
            vector-effect="non-scaling-stroke")svg";

  const std::string shapeAttributes(kShapeAttributes);
  const std::string instance =
      useShadowTrees ? R"svg(<use href="#shape"/>)svg"
                     : std::string(R"svg(<path )svg") + shapeAttributes + R"svg(/>)svg";
  const std::string defs = useShadowTrees ? std::string(R"svg(<defs><path id="shape" )svg") +
                                                shapeAttributes + R"svg(/></defs>)svg"
                                          : std::string();

  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="240">)svg") +
         defs + R"svg(<g transform="scale(2, 1)">)svg" + instance +
         R"svg(</g><g transform="translate(0, 60) scale(1, 3)">)svg" + instance +
         R"svg(</g></svg>)svg";
}

/// A `non-scaling-stroke` shape under `scale(2, 1)` with an opaque fill and a fully transparent
/// stroke, carrying \p paintOrder. The stroke contributes no pixels, so the two paint orders can
/// only differ in where the fill lands.
std::string PaintOrderFillPlacementSvg(std::string_view paintOrder) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80">
      <g transform="scale(2, 1)">
        <path d="M 10 10 L 50 10 L 50 60 L 10 60 Z" fill="green" stroke="rgba(0, 0, 0, 0)"
              stroke-width="12" vector-effect="non-scaling-stroke" style="paint-order: )svg") +
         std::string(paintOrder) + R"svg(" />
      </g>
    </svg>)svg";
}

/// A dashed `non-scaling-stroke` line with `pathLength`, mapped through \p viewBox into a fixed
/// 200x100 viewport. A viewBox of `0 0 100 50` is a uniform 2x scale; nudging its height makes the
/// same document anisotropic by one part in 5e8.
std::string PathLengthDashSvg(std::string_view viewBox) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         preserveAspectRatio="none" viewBox=")svg") +
         std::string(viewBox) + R"svg(">
      <path d="M 0 25 L 50 25" fill="none" stroke="black" stroke-width="4" pathLength="100"
            stroke-dasharray="20 20" vector-effect="non-scaling-stroke"/>
    </svg>)svg";
}

ImageComparisonParams GoldenParams() {
  Params params;
  params.enableGoldenUpdateFromEnv();
  return params;
}

/// Uses the existing pixelmatch assertion to reject a vacuous empty-bitmap identity result. An
/// empty render fails here, outside the captured comparison, because its failure there would read
/// as visible content.
void ExpectVisibleBitmap(const RendererBitmap& bitmap, std::string_view label,
                         std::source_location caller = std::source_location::current()) {
  if (!ExpectSnapshotHasPixels(bitmap, caller)) {
    return;
  }
  RendererBitmap empty = bitmap;
  std::fill(empty.pixels.begin(), empty.pixels.end(), 0);
  testing::TestPartResultArray differences;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &differences);
    ExpectBitmapsIdentical(bitmap, empty, label);
  }
  EXPECT_THAT(differences.size(), testing::Eq(1)) << "Expected visible rendered content";
}

/// A renderer that could not read its frame back returns an empty bitmap, which has no content to
/// be visible, to differ, or to count. Each guard this suite uses must reject one, because an
/// equivalence or extent test whose renders all came back empty would otherwise pass.
TEST(RendererRegressionHelpersTest, AnEmptyRenderIsNeitherVisibleNorDifferentNorCounted) {
  EXPECT_NONFATAL_FAILURE(CountOpaqueInRow(RendererBitmap{}, 0), "empty 0x0 snapshot");
  EXPECT_NONFATAL_FAILURE(CountOpaqueInColumn(RendererBitmap{}, 0), "empty 0x0 snapshot");
  EXPECT_NONFATAL_FAILURE(FirstOpaqueRunLengthInRow(RendererBitmap{}, 0, 0), "empty 0x0 snapshot");
  EXPECT_NONFATAL_FAILURE(ExpectVisibleBitmap(RendererBitmap{}, "visible"), "empty 0x0 snapshot");
  EXPECT_NONFATAL_FAILURE(ExpectBitmapsDiffer(RendererBitmap{}, RendererBitmap{}, "differ"),
                          "empty 0x0 snapshot");
}

/// Rejects vacuous fixtures with the canonical comparison against a transparent bitmap.
void AssertVisibleFixture(const RendererBitmap& bitmap, std::string_view label) {
  ASSERT_THAT(bitmap.empty(), testing::IsFalse());
  RendererBitmap empty = bitmap;
  std::fill(empty.pixels.begin(), empty.pixels.end(), 0);
  int visiblePixels = -1;
  testing::TestPartResultArray differences;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &differences);
    editor::tests::CompareBitmapToBitmap(bitmap, empty, label,
                                         editor::tests::PixelmatchIdentityParams(), &visiblePixels);
  }
  EXPECT_THAT(visiblePixels, testing::Gt(0));
}

/// Renders \p body at 200x200 with the hermetic test fonts and the configured backend.
RendererBitmap RenderTextOpacityCase(std::string_view body) {
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

RendererBitmap RenderImageOpacityCase(bool imageOpacity, bool groupOpacity) {
  std::string body = R"svg(<rect width="64" height="64" fill="white"/>)svg";
  if (groupOpacity) {
    body += R"svg(<g opacity="0.5">)svg";
  }
  body += R"svg(<image x="16" y="16" width="32" height="32")svg";
  if (imageOpacity) {
    body += R"svg( opacity="0.5")svg";
  }
  body += R"svg( href=")svg";
  body += kRedImageDataUri;
  body += R"svg("/>)svg";
  if (groupOpacity) {
    body += "</g>";
  }
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

class RendererRegressionTests : public ImageComparisonTestFixture {};

// Independent contract oracles for resvg cases whose historical labels or reference images
// do not establish the behavior of the supported syntax.
RendererBitmap RenderReferenceContract(std::string_view body) {
  SVGDocument document = instantiateSubtree(body, {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// A sample of a stroke's fully painted pixels is hit at the pixel centers, and of the unpainted
/// ones is not.
TEST_F(RendererRegressionTests, StrokeHitAreaMatchesThePaintedStroke) {
  for (
      const std::string_view shape : {
          R"svg(<circle cx="32" cy="32" r="16" stroke-width="12" stroke-linejoin="round"/>)svg",
          R"svg(<path d="M 4 10 C 18 34 46 34 60 10" stroke-width="12"/>)svg",
          R"svg(<path d="M 20 60 L 32 20 L 44 60" stroke-width="8"/>)svg",
          R"svg(<path d="M 14 14 H 50 V 50 Z" stroke-width="6"/>)svg",
          R"svg(<path d="M 14 14 Q 32 24 50 14 V 50 L 14 14" stroke-width="6"/>)svg",
          R"svg(<path d="M 20 60 L 32 20 L 44 60" stroke-width="8" stroke-miterlimit="2"/>)svg",
          R"svg(<line x1="3" y1="4" x2="9" y2="4" stroke-width="6" transform="scale(5)"/>)svg",
          R"svg(<path d="M 20 20 H 44 V 44" stroke-width="14" stroke-linecap="square"/>)svg",
          R"svg(<path d="M 20 20 H 44 V 44" stroke-width="14" stroke-linecap="round"/>)svg",
          R"svg(<ellipse cx="32" cy="32" rx="16" ry="0.5" stroke-width="24"/>)svg",
          R"svg(<ellipse cx="32" cy="32" rx="16" ry="0.5" stroke-width="24" stroke-linejoin="bevel"/>)svg",
          R"svg(<path d="M 32 32 L 32 32" stroke-width="30"/>)svg",
          R"svg(<path d="M 32 32 L 32 32" stroke-width="30" stroke-linecap="round"/>)svg",
          R"svg(<path d="M 32 32 L 32 32" stroke-width="30" stroke-linecap="square"/>)svg",
      }) {
    SCOPED_TRACE(shape);
    SVGDocument document =
        instantiateSubtree(R"svg(<g fill="none" stroke="black">)svg" + std::string(shape) + "</g>",
                           {}, Vector2i(64, 64));
    const RendererBitmap bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
    components::RenderingContext context(document.registry());
    std::vector<Vector2i> paintedMisses;
    std::vector<Vector2i> unpaintedHits;
    for (int y = 0; y < 64; y += 2) {
      for (int x = 0; x < 64; x += 2) {
        const int alpha = PixelAt(bitmap, x, y)[3];
        const bool hit = context.findIntersecting(Vector2d(x + 0.5, y + 0.5)) != entt::null;
        if (alpha == 255 && !hit) {
          paintedMisses.emplace_back(x, y);
        } else if (alpha == 0 && hit) {
          unpaintedHits.emplace_back(x, y);
        }
      }
    }
    EXPECT_THAT(paintedMisses, testing::IsEmpty());
    EXPECT_THAT(unpaintedHits, testing::IsEmpty());
  }
}

/// A closed subpath of one point gets the caps of a line without a length, and a lone moveto gets
/// nothing. The square cap has whole pixel edges, so it matches a rect.
TEST_F(RendererRegressionTests, ClosedPointHasCapsAndLoneMoveToHasNone) {
  const auto render = [](std::string_view d, std::string_view cap) {
    return RenderReferenceContract("<path d=\"" + std::string(d) +
                                   "\" stroke=\"green\" stroke-width=\"20\" stroke-linecap=\"" +
                                   std::string(cap) + "\"/>");
  };
  const RendererBitmap empty = RenderReferenceContract("");
  const RendererBitmap square =
      RenderReferenceContract(R"svg(<rect x="22" y="22" width="20" height="20" fill="green"/>)svg");
  const auto params = editor::tests::PixelmatchIdentityParams();

  editor::tests::CompareBitmapToBitmap(render("M32 32Z", "square"), square, "closed_point_square",
                                       params);
  editor::tests::CompareBitmapToBitmap(render("M32 32Z", "round"), render("M32 32L32 32", "round"),
                                       "closed_point_round", params);
  EXPECT_THAT(PixelAt(render("M32 32Z", "round"), 32, 32)[3], testing::Eq(255));
  editor::tests::CompareBitmapToBitmap(render("M32 32Z", "butt"), empty, "closed_point_butt",
                                       params);
  editor::tests::CompareBitmapToBitmap(render("M32 32", "square"), empty, "lone_moveto_square",
                                       params);
}

// A gap of the dash pattern that covers a point leaves it without caps, and a dash gives it caps.
TEST_F(RendererRegressionTests, DashedPointHasCapsOnlyInsideADash) {
  struct TestCase {
    std::string dashes;
    bool hasCaps;
  };
  // Ten percent is 6.4 units here.
  const std::vector<TestCase> testCases = {
      {R"(stroke-dasharray="1 1")", true},
      {R"(stroke-dasharray="1 1" stroke-dashoffset="1.5")", false},
      {R"(stroke-dasharray="10% 10%" stroke-dashoffset="3" pathLength="0")", true},
      {R"(stroke-dasharray="10% 10%" stroke-dashoffset="-3")", false},
      {R"(stroke-dasharray="1 1" stroke-dashoffset="10%")", true},
      {R"(stroke-dasharray="1 1" stroke-dashoffset="-10%")", false},
  };
  const RendererBitmap empty = RenderReferenceContract("");
  const RendererBitmap square =
      RenderReferenceContract(R"svg(<rect x="22" y="22" width="20" height="20" fill="green"/>)svg");
  for (const TestCase& testCase : testCases) {
    if (testCase.hasCaps && ActiveRendererBackend() != RendererBackend::Geode) {
      continue;  // The CPU rasterizer draws no dash on a contour without a length.
    }
    for (const std::string_view d : {"M32 32Z", "M32 32L32 32"}) {
      SCOPED_TRACE(testing::Message() << d << " " << testCase.dashes);
      const RendererBitmap actual = RenderReferenceContract(
          "<path d=\"" + std::string(d) + "\" " + testCase.dashes +
          " stroke=\"green\" stroke-width=\"20\" stroke-linecap=\"square\"/>");
      editor::tests::CompareBitmapToBitmap(
          actual, testCase.hasCaps ? square : empty,
          testCase.hasCaps ? "dashed_point_dash" : "dashed_point_gap",
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, PlusLighterClampsPremultipliedColorAndAlpha) {
  const RendererBitmap actual = RenderReferenceContract(R"svg(
      <rect width="64" height="64" fill="#c8140a"/>
      <rect width="64" height="64" fill="#64fa1e" style="mix-blend-mode: plus-lighter"/>)svg");
  const RendererBitmap expected =
      RenderReferenceContract(R"svg(<rect width="64" height="64" fill="#ffff28"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "plus_lighter_clamped_sum",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, PlusLighterAppliesGroupOpacityBeforeAddition) {
  const RendererBitmap actual = RenderReferenceContract(R"svg(
      <rect width="64" height="64" fill="#0a141e"/>
      <rect width="64" height="64" fill="#283c50" opacity="0.5"
            style="mix-blend-mode: plus-lighter"/>)svg");
  const RendererBitmap expected =
      RenderReferenceContract(R"svg(<rect width="64" height="64" fill="#1e3246"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "plus_lighter_group_opacity",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, PlusLighterAddsPremultipliedAlpha) {
  const RendererBitmap actual = RenderReferenceContract(R"svg(
      <rect width="64" height="64" fill="red" opacity="0.25"/>
      <rect width="64" height="64" fill="blue" opacity="0.25"
            style="mix-blend-mode: plus-lighter"/>)svg");
  const RendererBitmap expected =
      RenderReferenceContract(R"svg(<rect width="64" height="64" fill="#800080"
                                         opacity="0.5"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "plus_lighter_alpha_sum",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, PlusLighterAddsOnlyWithinItsIsolatedGroup) {
  // A non-isolated group passes the page backdrop through, so the sum is #400040. An isolated
  // group starts from transparent black: the sum is the source alone, which then covers the page.
  const RendererBitmap actual = RenderReferenceContract(R"svg(
      <rect width="64" height="64" fill="#400000"/>
      <g><rect width="32" height="64" fill="#000040" style="mix-blend-mode: plus-lighter"/></g>
      <g style="isolation: isolate">
        <rect x="32" width="32" height="64" fill="#000040" style="mix-blend-mode: plus-lighter"/>
      </g>)svg");
  const RendererBitmap expected = RenderReferenceContract(R"svg(
      <rect width="32" height="64" fill="#400040"/>
      <rect x="32" width="32" height="64" fill="#000040"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "plus_lighter_isolation",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, MixBlendModePreservesTranslucentBackdropOutsideSource) {
  // Multiplying red by red leaves red. The rest of the isolated layer is transparent, so
  // each uncovered pixel must retain the backdrop's original alpha.
  const RendererBitmap actual = RenderReferenceContract(R"svg(
      <rect width="64" height="64" fill="#ff000080"/>
      <rect width="16" height="64" fill="red" style="mix-blend-mode: multiply"/>)svg");
  const RendererBitmap expected = RenderReferenceContract(R"svg(
      <rect width="64" height="64" fill="#ff000080"/>
      <rect width="16" height="64" fill="red"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "mix_blend_translucent_backdrop",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FeBlendPlusLighterRemainsInvalidAndFallsBackToNormal) {
  const RendererBitmap actual = RenderReferenceContract(R"svg(
      <defs><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
        <feFlood flood-color="blue"/>
        <feBlend mode="plus-lighter" in2="SourceGraphic"/>
      </filter></defs>
      <rect width="64" height="64" fill="red" filter="url(#f)"/>)svg");
  const RendererBitmap expected =
      RenderReferenceContract(R"svg(<rect width="64" height="64" fill="blue"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "fe_blend_plus_lighter_invalid",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, RootBackgroundColorUsesCascadeAndPaintsBehindArtwork) {
  SVGDocument document = instantiateSubtree(R"svg(
      <style>svg { background-color: currentColor !important }</style>
      <rect width="16" height="16" fill="green"/>)svg",
                                            {}, Vector2i(64, 64));
  document.svgElement().setAttribute("style", "color: red; background-color: blue");
  const auto bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  EXPECT_THAT(PixelAt(bitmap, 8, 8), testing::ElementsAre(0, 128, 0, 255));
  EXPECT_THAT(PixelAt(bitmap, 48, 48), testing::ElementsAre(255, 0, 0, 255));
  const auto expected = RenderReferenceContract(R"svg(
      <rect width="64" height="64" fill="red"/>
      <rect width="16" height="16" fill="green"/>)svg");
  editor::tests::CompareBitmapToBitmap(bitmap, expected, "root_background_cascade",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, RootBackgroundColorFillsEmptyCanvasAndRespectsDisplayNone) {
  SVGDocument document = instantiateSubtree("", {}, Vector2i(64, 64));
  document.svgElement().setAttribute("style", "background-color: #0000ff80");
  const auto bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  EXPECT_THAT(PixelAt(bitmap, 3, 60), testing::ElementsAre(0, 0, 255, 128));
  // The authored alpha byte is exactly 128. A 50% fill would introduce a separate rounding
  // decision on the reference path.
  RendererBitmap expected;
  expected.dimensions = Vector2i(64, 64);
  expected.alphaType = AlphaType::Unpremultiplied;
  expected.rowBytes = 64u * 4u;
  expected.pixels.assign(64u * expected.rowBytes, 0u);
  for (size_t i = 0; i < expected.pixels.size(); i += 4) {
    expected.pixels[i + 2] = 255;
    expected.pixels[i + 3] = 128;
  }
  editor::tests::CompareBitmapToBitmap(bitmap, expected, "root_background_empty",
                                       editor::tests::PixelmatchIdentityParams());
  document.svgElement().setAttribute("style", "display: none; background-color: red");
  const auto hidden = RenderDocumentWithBackend(document, ActiveRendererBackend());
  EXPECT_THAT(PixelAt(hidden, 3, 60), testing::ElementsAre(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(hidden, RenderReferenceContract(""),
                                       "root_background_hidden",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, RootBackgroundColorCoversLetterboxedCanvasOutsideViewBox) {
  // The 2:1 viewBox maps to rows 16 to 48 of the 64x64 canvas; the canvas background is not
  // limited to that band or to the viewBox origin.
  SVGDocument document = instantiateSubtree(
      R"svg(<rect x="-8" y="-8" width="4" height="4" fill="green"/>)svg", {}, Vector2i(64, 64));
  document.svgElement().setAttribute("viewBox", "-10 -10 20 10");
  document.svgElement().setAttribute("style", "background-color: #0000ff80");
  const auto bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  EXPECT_THAT(PixelAt(bitmap, 3, 3), testing::ElementsAre(0, 0, 255, 128));
  EXPECT_THAT(PixelAt(bitmap, 60, 60), testing::ElementsAre(0, 0, 255, 128));

  SVGDocument expectedDocument = instantiateSubtree(R"svg(
      <rect x="-10" y="-15" width="20" height="20" fill="#0000ff80"/>
      <rect x="-8" y="-8" width="4" height="4" fill="green"/>)svg",
                                                    {}, Vector2i(64, 64));
  expectedDocument.svgElement().setAttribute("viewBox", "-10 -10 20 10");
  const auto expected = RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(bitmap, expected, "root_background_letterbox",
                                       editor::tests::PixelmatchIdentityParams());
}

// Compositing 1 section 8.3 paints the canvas background into the root element group, and the
// root's filter, clip-path, mask and opacity then apply to the group. Each case compares against
// an independent document that draws the background as an ordinary canvas-sized rectangle inside
// the same root group; user-space regions keep that rectangle from changing any effect region.
TEST_F(RendererRegressionTests, RootBackgroundColorIsInsideTheRootGroupEffects) {
  constexpr std::string_view kDefs = R"svg(<defs>
      <filter id="invert" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
        <feColorMatrix type="matrix" values="-1 0 0 0 1  0 -1 0 0 1  0 0 -1 0 1  0 0 0 1 0"/>
      </filter>
      <clipPath id="clip"><rect width="32" height="32"/></clipPath>
      <mask id="mask" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
        <rect width="32" height="32" fill="white"/>
      </mask>
    </defs>
    <rect width="16" height="16" fill="green"/>)svg";
  struct Case {
    const char* name;
    const char* effects;
    // Background pixel (48, 48) with the background inside the group, checked so a model change
    // cannot pass by matching an equally wrong reference. Alpha below 255 marks opacity.
    bool expectInverted;
    bool expectTransparent;
    bool expectTranslucent;
  };
  for (const Case& testCase : {
           Case{"opacity", "opacity: 0.5", false, false, true},
           Case{"filter_function", "filter: invert(1)", true, false, false},
           Case{"filter_function_with_opacity", "opacity: 0.5; filter: invert(1)", true, false,
                true},
           Case{"filter_reference", "filter: url(#invert)", true, false, false},
           Case{"filter_reference_with_opacity", "opacity: 0.5; filter: url(#invert)", true, false,
                true},
           Case{"clip_path", "clip-path: url(#clip)", false, true, false},
           Case{"mask", "mask: url(#mask)", false, true, false},
       }) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = instantiateSubtree(kDefs, {}, Vector2i(64, 64));
    document.svgElement().setAttribute(
        "style", std::string("background-color: #0000ff; ") + testCase.effects);
    const auto bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());

    const auto background = PixelAt(bitmap, 48, 48);
    if (testCase.expectTransparent) {
      EXPECT_THAT(background, testing::ElementsAre(0, 0, 0, 0));
    } else {
      EXPECT_EQ(background[0], testCase.expectInverted ? 255 : 0);
      EXPECT_EQ(background[1], testCase.expectInverted ? 255 : 0);
      EXPECT_EQ(background[2], testCase.expectInverted ? 0 : 255);
      if (testCase.expectTranslucent) {
        EXPECT_GT(background[3], 0);
        EXPECT_LT(background[3], 255);
      } else {
        EXPECT_EQ(background[3], 255);
      }
    }

    SVGDocument expectedDocument = instantiateSubtree(
        std::string(R"svg(<rect width="64" height="64" fill="#0000ff"/>)svg") + std::string(kDefs),
        {}, Vector2i(64, 64));
    expectedDocument.svgElement().setAttribute("style", testCase.effects);
    const auto expected = RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(
        bitmap, expected, std::string("root_background_group_effects_") + testCase.name,
        editor::tests::PixelmatchIdentityParams());
  }
}

// A root `filter: url()` whose filter region keeps the default objectBoundingBox units and extent
// is the one root effect where Compositing 1 section 8.3 is ambiguous for the canvas background:
// the region is a fraction of the root's object bounding box, and CSS Masking's mapping for an
// element with a layout box could instead read that box as the viewport. Donner follows Chromium
// there, which leaves the background unfiltered while the root's content is filtered; the
// background stays inside the root's opacity. The reference draws the background as a canvas-sized
// rectangle below a group that carries the same filter and opacity, whose bounding box is the
// root's.
TEST_F(RendererRegressionTests, RootBackgroundColorIsBelowADefaultRegionRootFilterReference) {
  constexpr std::string_view kDefs = R"svg(<defs>
        <filter id="invert">
          <feColorMatrix type="matrix" values="-1 0 0 0 1  0 -1 0 0 1  0 0 -1 0 1  0 0 0 1 0"/>
        </filter>
      </defs>)svg";
  constexpr std::string_view kContent =
      R"svg(<rect x="16" y="16" width="16" height="16" fill="green"/>)svg";
  struct Case {
    const char* name;
    const char* opacity;
    bool expectTranslucent;
  };
  for (const Case& testCase : {
           Case{"filter_reference", "", false},
           Case{"filter_reference_with_opacity", "opacity: 0.5; ", true},
       }) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document =
        instantiateSubtree(std::string(kDefs) + std::string(kContent), {}, Vector2i(64, 64));
    document.svgElement().setAttribute("style", std::string("background-color: #0000ff; ") +
                                                    testCase.opacity + "filter: url(#invert)");
    const auto bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
    // Outside the region (14.4 to 33.6), inside it beside the content, and far from it, the
    // background stays its unfiltered blue. The content itself is inverted.
    for (const auto& [x, y] : {std::pair{2, 2}, std::pair{15, 15}, std::pair{48, 48}}) {
      SCOPED_TRACE(testing::Message() << "pixel " << x << "," << y);
      const auto background = PixelAt(bitmap, x, y);
      EXPECT_EQ(background[0], 0);
      EXPECT_EQ(background[1], 0);
      EXPECT_EQ(background[2], 255);
      if (testCase.expectTranslucent) {
        EXPECT_GT(background[3], 0);
        EXPECT_LT(background[3], 255);
      } else {
        EXPECT_EQ(background[3], 255);
      }
    }
    const auto content = PixelAt(bitmap, 24, 24);
    EXPECT_EQ(content[0], 255);
    EXPECT_EQ(content[2], 255);

    SVGDocument expectedDocument = instantiateSubtree(
        std::string(kDefs) + R"svg(<g style=")svg" + testCase.opacity +
            R"svg("><rect width="64" height="64" fill="#0000ff"/><g filter="url(#invert)">)svg" +
            std::string(kContent) + "</g></g>",
        {}, Vector2i(64, 64));
    const auto expected = RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(
        bitmap, expected, std::string("root_background_below_default_filter_") + testCase.name,
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, RootSvgFilterUserSpaceFloodOnEmptyDocument) {
  SVGDocument document = instantiateSubtree(
      R"svg(<defs>
        <filter id="flood" filterUnits="userSpaceOnUse" x="10" y="10" width="40" height="40">
          <feFlood flood-color="#2e8b57"/>
        </filter>
      </defs>)svg",
      {}, Vector2i(64, 64));
  document.svgElement().setAttribute("filter", "url(#flood)");
  const auto actual = RenderDocumentWithBackend(document, ActiveRendererBackend());

  EXPECT_THAT(PixelAt(actual, 25, 25), testing::ElementsAre(46, 139, 87, 255));
  EXPECT_THAT(PixelAt(actual, 4, 4), testing::ElementsAre(0, 0, 0, 0));

  SVGDocument expectedDocument = instantiateSubtree(
      R"svg(<rect x="10" y="10" width="40" height="40" fill="#2e8b57"/>)svg", {}, Vector2i(64, 64));
  const auto expected = RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(actual, expected, "root_svg_filter_user_space_flood",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, RootSvgFilterFunctionAndReferenceFilterChildren) {
  {
    SVGDocument document = instantiateSubtree(
        R"svg(<rect x="8" y="8" width="48" height="48" fill="#00ff00"/>)svg", {}, Vector2i(64, 64));
    document.svgElement().setAttribute("style", "filter: invert(1)");
    const auto actual = RenderDocumentWithBackend(document, ActiveRendererBackend());

    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(255, 0, 255, 255));
    EXPECT_THAT(PixelAt(actual, 2, 2), testing::ElementsAre(0, 0, 0, 0));
  }
  {
    constexpr std::string_view kFilterDefs = R"svg(<defs>
        <filter id="blur">
          <feGaussianBlur stdDeviation="3"/>
        </filter>
      </defs>)svg";
    SVGDocument document = instantiateSubtree(
        std::string(kFilterDefs) +
            R"svg(<rect x="16" y="16" width="32" height="32" fill="#ff0000"/>)svg",
        {}, Vector2i(64, 64));
    document.svgElement().setAttribute("filter", "url(#blur)");
    const auto actual = RenderDocumentWithBackend(document, ActiveRendererBackend());

    SVGDocument expectedDocument = instantiateSubtree(
        std::string(kFilterDefs) +
            R"svg(<g filter="url(#blur)"><rect x="16" y="16" width="32" height="32" fill="#ff0000"/></g>)svg",
        {}, Vector2i(64, 64));
    const auto expected = RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(actual, expected, "root_svg_filter_blur_matches_group",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, BackdropFilterIsUnsupportedNonGoal) {
  constexpr std::string_view kWithBackdropFilter = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64" width="64" height="64">
      <rect width="64" height="64" fill="#0000ff"/>
      <rect x="16" y="16" width="32" height="32" fill="rgba(255, 255, 255, 0.5)"
            style="backdrop-filter: invert(1) blur(4px)"/>
    </svg>)svg";
  ParseWarningSink warningSink;
  auto parsed = parser::SVGParser::ParseSVG(kWithBackdropFilter, warningSink);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument withBackdropFilter = std::move(parsed.result());
  // Trigger style computation so unknown-property diagnostics on style attributes are recorded.
  const auto actual = RenderDocumentWithBackend(withBackdropFilter, ActiveRendererBackend());

  SVGDocument withoutBackdropFilter = instantiateSubtree(
      R"svg(<rect width="64" height="64" fill="#0000ff"/>
        <rect x="16" y="16" width="32" height="32" fill="rgba(255, 255, 255, 0.5)"/>)svg",
      {}, Vector2i(64, 64));
  const auto expected = RenderDocumentWithBackend(withoutBackdropFilter, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(actual, expected, "backdrop_filter_non_goal",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, ClipRuleOnReferencingElementIsIgnored) {
  constexpr std::string_view kClipDef = R"svg(<defs>
      <clipPath id="c">
        <path d="M 0 0 H 64 V 64 H 0 Z M 16 16 H 48 V 48 H 16 Z"/>
      </clipPath>
    </defs>)svg";

  SVGDocument expectedDoc = instantiateSubtree(
      std::string(kClipDef) +
          R"svg(<rect width="64" height="64" fill="#008000" clip-path="url(#c)"/>)svg",
      {}, Vector2i(64, 64));
  const auto expected = RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
  ASSERT_THAT(PixelAt(expected, 32, 32), testing::ElementsAre(0, 128, 0, 255));

  for (
      const auto& [name, content] : std::vector<std::pair<std::string, std::string>>{
          {"direct_attr",
           R"svg(<rect width="64" height="64" fill="#008000" clip-path="url(#c)" clip-rule="evenodd"/>)svg"},
          {"inherited_from_group",
           R"svg(<g clip-rule="evenodd"><rect width="64" height="64" fill="#008000" clip-path="url(#c)"/></g>)svg"},
      }) {
    SCOPED_TRACE(name);
    SVGDocument actualDoc =
        instantiateSubtree(std::string(kClipDef) + content, {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(actualDoc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 128, 0, 255));
    editor::tests::CompareBitmapToBitmap(actual, expected, "clip_rule_ignored_" + name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, ClipPathObjectBoundingBoxChildTransformAppliesBeforeBBoxMapping) {
  {
    SCOPED_TRACE("child_translate");
    SVGDocument actualDoc = instantiateSubtree(
        R"svg(<defs>
          <clipPath id="c" clipPathUnits="objectBoundingBox">
            <rect x="0" y="0" width="0.5" height="1" transform="translate(0.5 0)"/>
          </clipPath>
        </defs>
        <rect x="0" y="0" width="64" height="64" fill="#008000" clip-path="url(#c)"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(actualDoc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 16, 32), testing::ElementsAre(0, 0, 0, 0));
    EXPECT_THAT(PixelAt(actual, 48, 32), testing::ElementsAre(0, 128, 0, 255));

    SVGDocument expectedDoc =
        instantiateSubtree(R"svg(<rect x="32" y="0" width="32" height="64" fill="#008000"/>)svg",
                           {}, Vector2i(64, 64));
    const auto expected = RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(actual, expected, "clip_obb_child_translate",
                                         editor::tests::PixelmatchIdentityParams());
  }
  {
    SCOPED_TRACE("child_scale_with_nonzero_origin");
    SVGDocument actualDoc = instantiateSubtree(
        R"svg(<defs>
          <clipPath id="c" clipPathUnits="objectBoundingBox">
            <rect x="0" y="0" width="1" height="1" transform="scale(0.5)"/>
          </clipPath>
        </defs>
        <rect x="20" y="20" width="40" height="40" fill="#008000" clip-path="url(#c)"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(actualDoc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 15, 15), testing::ElementsAre(0, 0, 0, 0));
    EXPECT_THAT(PixelAt(actual, 30, 30), testing::ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(actual, 50, 50), testing::ElementsAre(0, 0, 0, 0));

    SVGDocument expectedDoc =
        instantiateSubtree(R"svg(<rect x="20" y="20" width="20" height="20" fill="#008000"/>)svg",
                           {}, Vector2i(64, 64));
    const auto expected = RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(actual, expected, "clip_obb_child_scale",
                                         editor::tests::PixelmatchIdentityParams());
  }
  {
    SCOPED_TRACE("clipPath_and_child_transforms");
    SVGDocument actualDoc = instantiateSubtree(
        R"svg(<defs>
          <clipPath id="c" clipPathUnits="objectBoundingBox" transform="translate(8 0)">
            <rect x="0" y="0" width="0.5" height="1" transform="translate(0.25 0)"/>
          </clipPath>
        </defs>
        <rect x="0" y="0" width="64" height="64" fill="#008000" clip-path="url(#c)"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(actualDoc, ActiveRendererBackend());
    // Child x in [0.25, 0.75] -> bbox [16, 48] -> clipPath translate(+8) -> [24, 56].
    EXPECT_THAT(PixelAt(actual, 20, 32), testing::ElementsAre(0, 0, 0, 0));
    EXPECT_THAT(PixelAt(actual, 40, 32), testing::ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(actual, 60, 32), testing::ElementsAre(0, 0, 0, 0));

    SVGDocument expectedDoc =
        instantiateSubtree(R"svg(<rect x="24" y="0" width="32" height="64" fill="#008000"/>)svg",
                           {}, Vector2i(64, 64));
    const auto expected = RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(actual, expected, "clip_obb_both_transforms",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, MaskElementIgnoresDisplayOpacityAndFilter) {
  constexpr std::string_view kFilterDef = R"svg(<defs>
      <filter id="blur"><feGaussianBlur stdDeviation="6"/></filter>
    </defs>)svg";

  SVGDocument expectedDoc = instantiateSubtree(
      std::string(kFilterDef) +
          R"svg(<mask id="m"><rect x="8" y="8" width="48" height="48" fill="white"/></mask>
          <rect width="64" height="64" fill="#008000" mask="url(#m)"/>)svg",
      {}, Vector2i(64, 64));
  const auto expected = RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
  ASSERT_THAT(PixelAt(expected, 32, 32), testing::ElementsAre(0, 128, 0, 255));
  ASSERT_THAT(PixelAt(expected, 2, 2), testing::ElementsAre(0, 0, 0, 0));

  for (const auto& [name, maskAttrs] : std::vector<std::pair<std::string, std::string>>{
           {"display_none", R"attr(display="none")attr"},
           {"opacity_half", R"attr(opacity="0.25")attr"},
           {"filter_blur", R"attr(filter="url(#blur)")attr"},
       }) {
    SCOPED_TRACE(name);
    SVGDocument actualDoc =
        instantiateSubtree(std::string(kFilterDef) + R"svg(<mask id="m" )svg" + maskAttrs +
                               R"svg(><rect x="8" y="8" width="48" height="48" fill="white"/></mask>
            <rect width="64" height="64" fill="#008000" mask="url(#m)"/>)svg",
                           {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(actualDoc, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(actual, expected, "mask_ignores_" + name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, ClipPathGeometryBoxAlone) {
  {
    SCOPED_TRACE("fill_box");
    SVGDocument actualDoc = instantiateSubtree(
        R"svg(<rect x="16" y="16" width="32" height="32" fill="#008000" stroke="#ff0000"
                    stroke-width="16" style="clip-path: fill-box"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(actualDoc, ActiveRendererBackend());
    // Outer half of stroke [8, 16) is clipped out; inner stroke [16, 24) and fill remain.
    EXPECT_THAT(PixelAt(actual, 12, 32), testing::ElementsAre(0, 0, 0, 0));
    EXPECT_THAT(PixelAt(actual, 20, 32), testing::ElementsAre(255, 0, 0, 255));
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 128, 0, 255));

    SVGDocument expectedDoc = instantiateSubtree(
        R"svg(<rect x="16" y="16" width="32" height="32" fill="#008000" stroke="#ff0000"
                    stroke-width="16" style="clip-path: inset(0) fill-box"/>)svg",
        {}, Vector2i(64, 64));
    const auto expected = RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(actual, expected, "clip_path_fill_box_alone",
                                         editor::tests::PixelmatchIdentityParams());
  }
  {
    SCOPED_TRACE("view_box");
    SVGDocument actualDoc = instantiateSubtree(
        R"svg(<svg x="16" y="16" width="32" height="32" viewBox="0 0 32 32" overflow="visible">
          <rect x="-8" y="-8" width="48" height="48" fill="#008000" style="clip-path: view-box"/>
        </svg>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(actualDoc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 12, 32), testing::ElementsAre(0, 0, 0, 0));
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(actual, 52, 32), testing::ElementsAre(0, 0, 0, 0));

    SVGDocument expectedDoc =
        instantiateSubtree(R"svg(<rect x="16" y="16" width="32" height="32" fill="#008000"/>)svg",
                           {}, Vector2i(64, 64));
    const auto expected = RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
    editor::tests::CompareBitmapToBitmap(actual, expected, "clip_path_view_box_alone",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, CssMaskImageAndModeLonghands) {
  // A black opaque shape inside `<mask>` has luminance 0 (hides element) but alpha 1 (shows it).
  constexpr std::string_view kMaskDef = R"svg(<defs>
      <mask id="m"><rect x="8" y="8" width="48" height="48" fill="black"/></mask>
    </defs>)svg";

  {
    SCOPED_TRACE("mask_image_and_mode_alpha");
    SVGDocument doc = instantiateSubtree(std::string(kMaskDef) +
                                             R"svg(<rect width="64" height="64" fill="#008000"
                        style="mask-image: url(#m); mask-mode: alpha"/>)svg",
                                         {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(actual, 2, 2), testing::ElementsAre(0, 0, 0, 0));
  }
  {
    SCOPED_TRACE("mask_shorthand_alpha");
    SVGDocument doc = instantiateSubtree(std::string(kMaskDef) +
                                             R"svg(<rect width="64" height="64" fill="#008000"
                        style="mask: url(#m) alpha"/>)svg",
                                         {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(actual, 2, 2), testing::ElementsAre(0, 0, 0, 0));
  }
  {
    SCOPED_TRACE("mask_mode_luminance_overrides_mask_type_alpha");
    SVGDocument doc = instantiateSubtree(
        R"svg(<defs>
          <mask id="m" mask-type="alpha">
            <rect x="8" y="8" width="48" height="48" fill="black"/>
          </mask>
        </defs>
        <rect width="64" height="64" fill="#008000"
              style="mask-image: url(#m); mask-mode: luminance"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 0, 0, 0));
  }
}

TEST_F(RendererRegressionTests, CssMaskMultipleLayersAndComposite) {
  // Left mask covers x=[0, 44), right mask covers x=[20, 64); overlap is [20, 44).
  constexpr std::string_view kMaskDefs = R"svg(<defs>
      <mask id="left" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
        <rect x="0" y="0" width="44" height="64" fill="white"/>
      </mask>
      <mask id="right" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
        <rect x="20" y="0" width="44" height="64" fill="white"/>
      </mask>
    </defs>)svg";

  struct Case {
    const char* name;
    const char* style;
    bool leftVisible;
    bool middleVisible;
    bool rightVisible;
  };
  for (const Case& c : {
           Case{"add", "mask-image: url(#left), url(#right); mask-composite: add", true, true,
                true},
           Case{"intersect", "mask: url(#left) intersect, url(#right)", false, true, false},
           Case{"subtract", "mask: url(#left) subtract, url(#right)", true, false, false},
           Case{"exclude", "mask: url(#left) exclude, url(#right)", true, false, true},
       }) {
    SCOPED_TRACE(c.name);
    SVGDocument doc = instantiateSubtree(
        std::string(kMaskDefs) + R"svg(<rect width="64" height="64" fill="#008000" style=")svg" +
            c.style + R"svg("/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    const auto expectedPixel = [](bool visible) -> std::array<std::uint8_t, 4> {
      return visible ? std::array<std::uint8_t, 4>{0, 128, 0, 255}
                     : std::array<std::uint8_t, 4>{0, 0, 0, 0};
    };
    EXPECT_THAT(PixelAt(actual, 10, 32), testing::ElementsAreArray(expectedPixel(c.leftVisible)));
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAreArray(expectedPixel(c.middleVisible)));
    EXPECT_THAT(PixelAt(actual, 54, 32), testing::ElementsAreArray(expectedPixel(c.rightVisible)));
  }
}

TEST_F(RendererRegressionTests, CssMaskLinearAndRadialGradients) {
  {
    SCOPED_TRACE("linear_gradient_alpha_default");
    SVGDocument doc = instantiateSubtree(
        R"svg(<rect width="64" height="64" fill="#008000"
                    style="mask-image: linear-gradient(to right, black 0%, black 49%, transparent 51%, transparent 100%)"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 16, 32), testing::ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(actual, 48, 32), testing::ElementsAre(0, 0, 0, 0));
  }
  {
    SCOPED_TRACE("linear_gradient_luminance_mode");
    SVGDocument doc = instantiateSubtree(
        R"svg(<rect width="64" height="64" fill="#008000"
                    style="mask-image: linear-gradient(to right, white 0%, white 49%, black 51%, black 100%); mask-mode: luminance"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 16, 32), testing::ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(actual, 48, 32), testing::ElementsAre(0, 0, 0, 0));
  }
  {
    SCOPED_TRACE("radial_gradient_circle");
    SVGDocument doc = instantiateSubtree(
        R"svg(<rect width="64" height="64" fill="#008000"
                    style="mask-image: radial-gradient(circle, white 0%, white 35%, transparent 36%)"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(actual, 2, 2), testing::ElementsAre(0, 0, 0, 0));
  }
  {
    SCOPED_TRACE("mask_size_position_no_repeat");
    SVGDocument doc = instantiateSubtree(
        R"svg(<rect width="64" height="64" fill="#008000"
                    style="mask-image: linear-gradient(white, white); mask-size: 32px 32px;
                           mask-repeat: no-repeat; mask-position: right bottom"/>)svg",
        {}, Vector2i(64, 64));
    const auto actual = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    EXPECT_THAT(PixelAt(actual, 16, 16), testing::ElementsAre(0, 0, 0, 0));
    EXPECT_THAT(PixelAt(actual, 48, 48), testing::ElementsAre(0, 128, 0, 255));
  }
}

// The Chromium reading above covers only the default objectBoundingBox region that browsers were
// measured on. A root filter with an explicit objectBoundingBox region, or a root mask with its
// default objectBoundingBox region, keeps the spec model: the background is inside the root group.
// The filter case shows the background filtered inside its region and removed outside it. The mask
// case shows the background is masked (it is not painted below the mask); its mask content matches
// the root's content, so it does not test the mask region itself. Each document holds only the
// resource it uses, so neither changes the root's bounding box (16 to 32).
TEST_F(RendererRegressionTests, RootBackgroundColorStaysInsideOtherObjectBoundingBoxRegions) {
  constexpr std::string_view kContent =
      R"svg(<rect x="16" y="16" width="16" height="16" fill="green"/>)svg";
  struct Case {
    const char* name;
    const char* defs;
    const char* effect;
  };
  for (const Case& testCase : {
           Case{"explicit_filter_region", R"svg(<defs>
                  <filter id="invert" x="-0.5" y="-0.5" width="2" height="2">
                    <feColorMatrix type="matrix"
                        values="-1 0 0 0 1  0 -1 0 0 1  0 0 -1 0 1  0 0 0 1 0"/>
                  </filter>
                </defs>)svg",
                "filter: url(#invert)"},
           Case{"default_mask_region", R"svg(<defs>
                  <mask id="mask"><rect x="16" y="16" width="16" height="16" fill="white"/></mask>
                </defs>)svg",
                "mask: url(#mask)"},
       }) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = instantiateSubtree(std::string(testCase.defs) + std::string(kContent),
                                              {}, Vector2i(64, 64));
    document.svgElement().setAttribute(
        "style", std::string("background-color: #0000ff; ") + testCase.effect);
    const auto bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
    if (std::string_view(testCase.name) == "explicit_filter_region") {
      // Inside the region (8 to 40) and beside the content, the background is inverted.
      EXPECT_THAT(PixelAt(bitmap, 10, 10), testing::ElementsAre(255, 255, 0, 255));
    } else {
      // The mask keeps only the content area, so the background beside it is masked away.
      EXPECT_THAT(PixelAt(bitmap, 10, 10), testing::ElementsAre(0, 0, 0, 0));
      EXPECT_THAT(PixelAt(bitmap, 20, 20), testing::ElementsAre(0, 128, 0, 255));
    }
    EXPECT_THAT(PixelAt(bitmap, 2, 2), testing::ElementsAre(0, 0, 0, 0));
    EXPECT_THAT(PixelAt(bitmap, 48, 48), testing::ElementsAre(0, 0, 0, 0));
  }
}

// A root whose conditional processing attributes evaluate to false is not rendered, like a root
// with `display: none`, so it generates no box and propagates no canvas background. Donner does not
// render a zero-size root either, so it paints no background. A root with `visibility: hidden`
// keeps its box, so its background still paints the canvas while its hidden content does not.
TEST_F(RendererRegressionTests, RootBackgroundColorFollowsWhetherTheRootIsRendered) {
  struct Case {
    const char* name;
    const char* attribute;
    const char* value;
    const char* content;
    bool expectBackground;
  };
  constexpr const char* kRect = R"svg(<rect width="16" height="16" fill="green"/>)svg";
  for (const Case& testCase : {
           Case{"system_language", "systemLanguage", "zz", kRect, false},
           Case{"required_extensions", "requiredExtensions", "https://example.com/unsupported",
                kRect, false},
           Case{"zero_width", "width", "0", kRect, false},
           Case{"visibility_hidden", "visibility", "hidden", kRect, true},
           Case{"visibility_hidden_empty", "visibility", "hidden", "", true},
       }) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = instantiateSubtree(testCase.content, {}, Vector2i(64, 64));
    document.svgElement().setAttribute("style", "background-color: #0000ff");
    document.svgElement().setAttribute(testCase.attribute, testCase.value);

    // A root that is not rendered leaves no entities to traverse. The whole-document draw then
    // paints nothing, while the interruptible draw (used by the compositor and editor) and the
    // in-frame draw (used by atlas tiles) have their own empty-document branches, so each entry
    // point is checked.
    std::vector<std::pair<std::string, RendererBitmap>> renders;
    renders.emplace_back("draw", RenderDocumentWithBackend(document, ActiveRendererBackend()));
    std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
    ASSERT_NE(renderer, nullptr);
    RendererDriver driver(*renderer);
    RenderViewport viewport;
    viewport.size = Vector2d(64, 64);
    viewport.devicePixelRatio = 1.0;
    ASSERT_TRUE(driver.drawInterruptibly(document, viewport, Transform2d(), [] { return false; }));
    renders.emplace_back("draw_interruptibly", renderer->takeSnapshot());
    {
      auto access = document.writeAccess();
      renderer->beginFrame(viewport);
      driver.drawDocumentIntoCurrentFrame(document, viewport, Transform2d());
      renderer->endFrame();
    }
    renders.emplace_back("draw_into_current_frame", renderer->takeSnapshot());

    SVGDocument expectedDocument = instantiateSubtree(
        testCase.expectBackground ? R"svg(<rect width="64" height="64" fill="#0000ff"/>)svg" : "",
        {}, Vector2i(64, 64));
    const RendererBitmap expectedBitmap =
        RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
    // (8, 8) is inside the green rect, which never paints: the root is either not rendered or
    // hidden. (48, 48) is canvas background only.
    const std::array<uint8_t, 4> expected = testCase.expectBackground
                                                ? std::array<uint8_t, 4>{0, 0, 255, 255}
                                                : std::array<uint8_t, 4>{0, 0, 0, 0};
    for (const auto& [entryPoint, bitmap] : renders) {
      SCOPED_TRACE(entryPoint);
      EXPECT_THAT(PixelAt(bitmap, 8, 8), testing::ElementsAreArray(expected));
      EXPECT_THAT(PixelAt(bitmap, 48, 48), testing::ElementsAreArray(expected));
      editor::tests::CompareBitmapToBitmap(
          bitmap, expectedBitmap,
          std::string("root_background_rendered_") + testCase.name + "_" + entryPoint,
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

class SingleSvgResourceLoader final : public ResourceLoaderInterface {
public:
  explicit SingleSvgResourceLoader(std::string_view svg) : bytes_(svg.begin(), svg.end()) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    if (url != "inner.svg") {
      return ResourceLoaderError::NotFound;
    }
    return bytes_;
  }

private:
  std::vector<uint8_t> bytes_;
};

std::string EncodePercentSvgDataUrl(std::string_view source) {
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string result = "data:image/svg+xml,";
  for (const unsigned char value : source) {
    result += '%';
    result += kHex[value >> 4];
    result += kHex[value & 15];
  }
  return result;
}

RendererBitmap RenderSvgWithInnerResource(std::string_view hostSvg,
                                          std::string_view innerSvg = {}) {
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<SingleSvgResourceLoader>(innerSvg);
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(hostSvg, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  if (parsed.hasError()) {
    ADD_FAILURE() << parsed.error();
    return RendererBitmap();
  }
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(64, 64);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

// An SVG document referenced by `<image>` paints its root `background-color` across its placed
// sub-document canvas rectangle, clipped to the `<image>` viewport, composited once over the host
// backdrop, and subject to ancestor and element opacity.
TEST_F(RendererRegressionTests, SvgImagePaintsReferencedRootBackgroundColor) {
  struct Case {
    const char* name;
    std::string innerSvg;
    std::string hostSvg;
    std::string expectedSvg;
  };
  const std::string offsetViewBoxInner =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16")svg"
      R"svg( viewBox="100 200 16 8" style="background-color: #0000ff80">)svg"
      R"svg(<rect x="104" y="202" width="8" height="4" fill="#00ff00"/></svg>)svg";
  const std::array<Case, 5> cases = {{
      {"external_no_viewbox_meet",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16")svg"
       R"svg( style="background-color: #0000ff80">)svg"
       R"svg(<rect x="4" y="4" width="8" height="8" fill="#ff0000"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<image x="8" y="8" width="48" height="48")svg"
       R"svg( preserveAspectRatio="xMidYMid meet" href="inner.svg"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<rect x="8" y="20" width="48" height="24" fill="#0000ff80"/>)svg"
       R"svg(<rect x="14" y="26" width="12" height="12" fill="#ff0000"/></svg>)svg"},
      {"data_url_offset_viewbox_slice", offsetViewBoxInner,
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<image x="16" y="16" width="32" height="32")svg"
       R"svg( preserveAspectRatio="xMinYMin slice" href=")svg" +
           EncodePercentSvgDataUrl(offsetViewBoxInner) + R"svg("/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<rect x="16" y="16" width="32" height="32" fill="#0000ff80"/>)svg"
       R"svg(<rect x="32" y="24" width="16" height="16" fill="#00ff00"/></svg>)svg"},
      {"letterboxed_inner_viewbox_par_none",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40")svg"
       R"svg( viewBox="-10 -10 20 10" style="background-color: #0000ff80">)svg"
       R"svg(<rect x="-10" y="-10" width="10" height="10" fill="#ff0000"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<image x="12" y="12" width="40" height="20")svg"
       R"svg( preserveAspectRatio="none" href="inner.svg"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<rect x="12" y="12" width="40" height="20" fill="#0000ff80"/>)svg"
       R"svg(<rect x="12" y="17" width="20" height="10" fill="#ff0000"/></svg>)svg"},
      {"group_and_image_opacity",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32")svg"
       R"svg( style="background-color: #0000ff">)svg"
       R"svg(<rect width="16" height="16" fill="#ff0000"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<g opacity="0.5"><image x="16" y="16" width="32" height="32")svg"
       R"svg( opacity="0.5" href="inner.svg"/></g></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<g opacity="0.5"><g opacity="0.5">)svg"
       R"svg(<rect x="16" y="16" width="32" height="32" fill="#0000ff"/>)svg"
       R"svg(<rect x="16" y="16" width="16" height="16" fill="#ff0000"/></g></g></svg>)svg"},
      {"unsized_subdocument",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" style="background-color: #0000ff80">)svg"
       R"svg(<rect width="50%" height="50%" fill="#ff0000"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<image x="10" y="14" width="40" height="20" href="inner.svg"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<rect x="10" y="14" width="40" height="20" fill="#0000ff80"/>)svg"
       R"svg(<rect x="10" y="14" width="20" height="10" fill="#ff0000"/></svg>)svg"},
  }};

  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const RendererBitmap actual = RenderSvgWithInnerResource(testCase.hostSvg, testCase.innerSvg);
    const RendererBitmap expected = RenderSvgWithInnerResource(testCase.expectedSvg);
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         std::string("svg_image_root_background_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// `<feImage>` referencing a whole SVG document paints that document's root `background-color`
// across its placed canvas rectangle inside the primitive subregion.
TEST_F(RendererRegressionTests, FeImagePaintsReferencedDocumentRootBackgroundColor) {
  struct Case {
    const char* name;
    std::string innerSvg;
    std::string hostSvg;
    std::string expectedSvg;
  };
  const std::string offsetViewBoxInner =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32")svg"
      R"svg( viewBox="100 200 16 16" style="background-color: #0000ff80">)svg"
      R"svg(<rect x="104" y="204" width="8" height="8" fill="#00ff00"/></svg>)svg";
  const std::array<Case, 2> cases = {{
      {"external_svg_meet_over_backdrop",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16")svg"
       R"svg( style="background-color: #0000ff80">)svg"
       R"svg(<rect x="4" y="4" width="8" height="8" fill="#ff0000"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg"
       R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64")svg"
       R"svg( color-interpolation-filters="sRGB">)svg"
       R"svg(<feImage href="inner.svg" x="8" y="8" width="48" height="48")svg"
       R"svg( preserveAspectRatio="xMidYMid meet" result="img"/>)svg"
       R"svg(<feComposite in="img" in2="SourceGraphic" operator="over"/></filter></defs>)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00" filter="url(#f)"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<rect x="8" y="20" width="48" height="24" fill="#0000ff80"/>)svg"
       R"svg(<rect x="14" y="26" width="12" height="12" fill="#ff0000"/></svg>)svg"},
      {"data_url_offset_viewbox", offsetViewBoxInner,
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg"
       R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64")svg"
       R"svg( color-interpolation-filters="sRGB">)svg"
       R"svg(<feImage href=")svg" +
           EncodePercentSvgDataUrl(offsetViewBoxInner) +
           R"svg(" x="16" y="16" width="32" height="32" result="img"/>)svg"
           R"svg(<feComposite in="img" in2="SourceGraphic" operator="over"/></filter></defs>)svg"
           R"svg(<rect width="64" height="64" fill="#ffff00" filter="url(#f)"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#ffff00"/>)svg"
       R"svg(<rect x="16" y="16" width="32" height="32" fill="#0000ff80"/>)svg"
       R"svg(<rect x="24" y="24" width="16" height="16" fill="#00ff00"/></svg>)svg"},
  }};

  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const RendererBitmap actual = RenderSvgWithInnerResource(testCase.hostSvg, testCase.innerSvg);
    const RendererBitmap expected = RenderSvgWithInnerResource(testCase.expectedSvg);
    editor::tests::CompareBitmapToBitmap(
        actual, expected, std::string("feimage_svg_root_background_") + testCase.name,
        editor::tests::PixelmatchIdentityParams());
  }
}

// Element references (external `<use>` and same-document `<feImage href="#..."/>`) render the
// referenced element subtree rather than an image canvas and ignore root `background-color`.
TEST_F(RendererRegressionTests, ExternalUseAndFeImageFragmentIgnoreRootBackgroundColor) {
  constexpr std::string_view kExternalSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="root" width="32" height="32")svg"
      R"svg( style="background-color: #ff0000">)svg"
      R"svg(<rect id="shape" width="12" height="12" fill="#00ff00"/></svg>)svg";
  struct Case {
    const char* name;
    std::string hostSvg;
    std::string expectedSvg;
  };
  const std::array<Case, 4> cases = {{
      {"external_use_root",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64")svg"
       R"svg( style="background-color: #0000ff"><use href="inner.svg#root"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#0000ff"/>)svg"
       R"svg(<rect width="12" height="12" fill="#00ff00"/></svg>)svg"},
      {"external_use_child",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64")svg"
       R"svg( style="background-color: #0000ff">)svg"
       R"svg(<use x="8" y="8" href="inner.svg#shape"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#0000ff"/>)svg"
       R"svg(<rect x="8" y="8" width="12" height="12" fill="#00ff00"/></svg>)svg"},
      {"feimage_same_document_fragment",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="root" width="64" height="64")svg"
       R"svg( style="background-color: #0000ff80"><defs>)svg"
       R"svg(<g id="piece"><rect width="12" height="12" fill="#00ff00"/></g>)svg"
       R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">)svg"
       R"svg(<feImage href="#piece" x="20" y="20" width="24" height="24"/></filter></defs>)svg"
       R"svg(<rect x="20" y="20" width="24" height="24" filter="url(#f)"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#0000ff80"/>)svg"
       R"svg(<rect x="20" y="20" width="12" height="12" fill="#00ff00"/></svg>)svg"},
      {"feimage_same_document_root_fragment",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="root" width="64" height="64")svg"
       R"svg( style="background-color: #0000ff80; isolation: isolate"><defs>)svg"
       R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">)svg"
       R"svg(<feImage href="#root" x="20" y="20" width="24" height="24"/></filter></defs>)svg"
       R"svg(<rect width="8" height="8" fill="#00ff00"/>)svg"
       R"svg(<rect x="20" y="20" width="24" height="24" filter="url(#f)"/></svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
       R"svg(<rect width="64" height="64" fill="#0000ff80"/>)svg"
       R"svg(<rect width="8" height="8" fill="#00ff00"/>)svg"
       R"svg(<rect x="20" y="20" width="8" height="8" fill="#00ff00"/></svg>)svg"},
  }};

  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const RendererBitmap actual = RenderSvgWithInnerResource(testCase.hostSvg, kExternalSvg);
    const RendererBitmap expected = RenderSvgWithInnerResource(testCase.expectedSvg);
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         std::string("non_image_root_background_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// Only the `background-color` longhand paints the canvas; the `background` shorthand is not
// supported, so a document that uses it renders no canvas background.
TEST_F(RendererRegressionTests, BackgroundShorthandDoesNotPaint) {
  SVGDocument document = instantiateSubtree("", {}, Vector2i(64, 64));
  document.svgElement().setAttribute("style", "background: blue");
  const auto bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  EXPECT_THAT(PixelAt(bitmap, 3, 60), testing::ElementsAre(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(bitmap, RenderReferenceContract(""),
                                       "root_background_shorthand_ignored",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, BackgroundColorPresentationAttributeDoesNotPaint) {
  SVGDocument document = instantiateSubtree("", {}, Vector2i(64, 64));
  document.svgElement().setAttribute("background-color", "red");
  const auto bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(bitmap, RenderReferenceContract(""),
                                       "root_background_attribute_ignored",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, NestedSvgBackgroundColorDoesNotPaintDocumentCanvas) {
  const auto bitmap = RenderReferenceContract(R"svg(
      <svg width="16" height="16" style="background-color: red"><circle r="2"/></svg>)svg");
  EXPECT_THAT(PixelAt(bitmap, 8, 8), testing::ElementsAre(0, 0, 0, 0));
  EXPECT_THAT(PixelAt(bitmap, 48, 48), testing::ElementsAre(0, 0, 0, 0));
  const auto expected = RenderReferenceContract(R"svg(
      <svg width="16" height="16"><circle r="2"/></svg>)svg");
  editor::tests::CompareBitmapToBitmap(bitmap, expected, "nested_background_ignored",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, GradientUrlResolvesDigitLeadingId) {
  const auto actual = RenderReferenceContract(R"svg(
      <defs><linearGradient id="0-1">
        <stop offset=".5" stop-color="red"/><stop offset=".5" stop-color="blue"/>
      </linearGradient></defs>
      <rect x="8" y="8" width="48" height="48" fill="url(#0-1)"/>)svg");
  const auto expected = RenderReferenceContract(R"svg(
      <rect x="8" y="8" width="24" height="48" fill="red"/>
      <rect x="32" y="8" width="24" height="48" fill="blue"/>)svg");
  EXPECT_THAT(PixelAt(actual, 16, 32), testing::ElementsAre(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(actual, 48, 32), testing::ElementsAre(0, 0, 255, 255));
  editor::tests::CompareBitmapToBitmap(actual, expected, "gradient_digit_leading_id",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, UseResolvesNumericAndCyrillicIds) {
  // Spell the Cyrillic ID as UTF-8 bytes independently of the C++ execution character set.
  const auto actual = RenderReferenceContract(
      "<defs>"
      "<rect id='1' width='24' height='16' fill='lime'/>"
      "<rect id='\xD1\x82\xD0\xB5\xD1\x81\xD1\x82' width='12' height='20' fill='blue'/>"
      "</defs>"
      "<use x='4' y='6' xlink:href='#1'/>"
      "<use x='40' y='32' xlink:href='#\xD1\x82\xD0\xB5\xD1\x81\xD1\x82'/>");
  const auto expected = RenderReferenceContract(R"svg(
      <rect x="4" y="6" width="24" height="16" fill="lime"/>
      <rect x="40" y="32" width="12" height="20" fill="blue"/>)svg");
  EXPECT_THAT(PixelAt(actual, 12, 14), testing::ElementsAre(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actual, 46, 42), testing::ElementsAre(0, 0, 255, 255));
  editor::tests::CompareBitmapToBitmap(actual, expected, "use_numeric_and_cyrillic_ids",
                                       editor::tests::PixelmatchIdentityParams());
}

// The first vertex of a closed subpath is oriented half way between the closing segment and the
// first one. The two are opposite here, so each marker fills one quarter of the square.
TEST_F(RendererRegressionTests, MarkerAtStartOfClosedSubpathBisectsClosingSegment) {
  const auto actual = RenderReferenceContract(R"svg(
      <marker id="m" markerWidth="64" markerHeight="32" markerUnits="userSpaceOnUse"
              orient="auto" refX="32" refY="32">
        <path d="M32,-5L69,32h-74z" fill="green"/>
      </marker>
      <g marker-start="url(#m)">
        <path d="M32,0v32z"/><path d="M64,32h-32z"/>
        <path d="M32,64v-32z"/><path d="M0,32h32z"/>
      </g>)svg");
  editor::tests::CompareBitmapToBitmap(
      actual, RenderReferenceContract(R"svg(<rect width="64" height="64" fill="green"/>)svg"),
      "marker_closed_subpath_direction", editor::tests::PixelmatchIdentityParams());
}

// A curve that ends at the start of its subpath has a vertex there before ClosePath, so marker-mid
// is drawn at both curve ends.
TEST_F(RendererRegressionTests, MarkerMidAtEndOfLastCurveOfClosedSubpath) {
  const auto actual = RenderReferenceContract(R"svg(
      <marker id="m" markerWidth="8" markerHeight="8" markerUnits="userSpaceOnUse"
              refX="4" refY="4">
        <rect width="8" height="8" fill="green"/>
      </marker>
      <path d="M30,10 C10,10 10,50 30,50 C50,50 50,10 30,10 Z" fill="none"
            marker-mid="url(#m)"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, RenderReferenceContract(R"svg(
          <rect x="26" y="46" width="8" height="8" fill="green"/>
          <rect x="26" y="6" width="8" height="8" fill="green"/>)svg"),
                                       "marker_mid_closed_curve",
                                       editor::tests::PixelmatchIdentityParams());
}

// Every moveto has a vertex, so the first one of the path has the start marker.
TEST_F(RendererRegressionTests, MarkersOfConsecutiveMoveTos) {
  const auto actual = RenderReferenceContract(R"svg(
      <marker id="start" markerWidth="8" markerHeight="8" markerUnits="userSpaceOnUse"
              refX="4" refY="4">
        <rect width="8" height="8" fill="blue"/>
      </marker>
      <marker id="mid" markerWidth="8" markerHeight="8" markerUnits="userSpaceOnUse"
              refX="4" refY="4">
        <rect width="8" height="8" fill="green"/>
      </marker>
      <path d="M10,10 M30,20 M10,40 L40,40" fill="none"
            marker-start="url(#start)" marker-mid="url(#mid)"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, RenderReferenceContract(R"svg(
          <rect x="6" y="6" width="8" height="8" fill="blue"/>
          <rect x="26" y="16" width="8" height="8" fill="green"/>
          <rect x="6" y="36" width="8" height="8" fill="green"/>)svg"),
                                       "marker_consecutive_movetos",
                                       editor::tests::PixelmatchIdentityParams());
}

// The point of a path of one moveto alone has a start and an end marker that point along the
// positive x-axis, like the paths next to it that have no length. A path without a valid moveto has
// none.
TEST_F(RendererRegressionTests, MarkersOfOneMoveToAlone) {
  const auto render = [](std::string_view shape) {
    return RenderReferenceContract(R"svg(
      <marker id="start" markerWidth="16" markerHeight="8" markerUnits="userSpaceOnUse"
              refY="4" orient="auto">
        <rect width="16" height="8" fill="blue"/>
      </marker>
      <marker id="mid" markerWidth="30" markerHeight="30" markerUnits="userSpaceOnUse"
              refX="15" refY="15">
        <rect width="30" height="30" fill="red"/>
      </marker>
      <marker id="end" markerWidth="8" markerHeight="4" markerUnits="userSpaceOnUse"
              refY="2" orient="auto">
        <rect width="8" height="4" fill="green"/>
      </marker>
      <g fill="none" marker-start="url(#start)" marker-mid="url(#mid)" marker-end="url(#end)">)svg" +
                                   std::string(shape) + "</g>");
  };
  const RendererBitmap both = RenderReferenceContract(R"svg(
      <rect x="20" y="16" width="16" height="8" fill="blue"/>
      <rect x="20" y="18" width="8" height="4" fill="green"/>)svg");
  const RendererBitmap none = RenderReferenceContract("");
  const auto params = editor::tests::PixelmatchIdentityParams();

  editor::tests::CompareBitmapToBitmap(render(R"(<path d="M20,20"/>)"), both, "marker_one_moveto",
                                       params);
  editor::tests::CompareBitmapToBitmap(render(R"(<polyline points="20,20"/>)"), both,
                                       "marker_one_point_polyline", params);
  editor::tests::CompareBitmapToBitmap(render(R"(<path d="M20,20 Z"/>)"), both,
                                       "marker_moveto_close", params);
  editor::tests::CompareBitmapToBitmap(render(R"(<path d="M20,20 L20,20"/>)"), both,
                                       "marker_zero_length_line", params);
  editor::tests::CompareBitmapToBitmap(render(R"(<path d=""/>)"), none, "marker_empty_path",
                                       params);
  editor::tests::CompareBitmapToBitmap(render(R"(<path d="L20,20"/>)"), none, "marker_invalid_path",
                                       params);
}

// A segment directly after a closepath adds no `marker-mid` at the point where the subpath closed.
// A moveto in between adds one. The markers are half transparent, so two of them are darker than
// one.
TEST_F(RendererRegressionTests, MarkersOfSegmentAfterClosePath) {
  const auto render = [](std::string_view d) {
    return RenderReferenceContract(R"svg(
      <marker id="m" markerWidth="8" markerHeight="8" markerUnits="userSpaceOnUse"
              refX="4" refY="4">
        <rect width="8" height="8" fill="green" fill-opacity="0.5"/>
      </marker>
      <path fill="none" marker-mid="url(#m)" d=")svg" +
                                   std::string(d) + "\"/>");
  };
  const std::string single = R"svg(<g fill="green" fill-opacity="0.5">
      <rect x="6" y="6" width="8" height="8"/>
      <rect x="46" y="6" width="8" height="8"/>
      <rect x="46" y="36" width="8" height="8"/>)svg";
  const RendererBitmap one = RenderReferenceContract(single + "</g>");
  const RendererBitmap two =
      RenderReferenceContract(single + R"svg(<rect x="6" y="6" width="8" height="8"/></g>)svg");
  const auto params = editor::tests::PixelmatchIdentityParams();

  editor::tests::CompareBitmapToBitmap(render("M10,10 H50 V40 Z L10,55"), one,
                                       "marker_line_after_close", params);
  editor::tests::CompareBitmapToBitmap(render("M10,10 H50 V40 Z C5,20 5,40 10,55"), one,
                                       "marker_curve_after_close", params);
  editor::tests::CompareBitmapToBitmap(render("M10,10 H50 V40 Z M10,10 L10,55"), two,
                                       "marker_moveto_after_close", params);
}

// The start of a rounded rect has a start and an end marker, but no `marker-mid`.
TEST_F(RendererRegressionTests, RoundedRectHasNoMarkerMidAtItsStart) {
  const auto actual = RenderReferenceContract(R"svg(
      <marker id="m" markerWidth="4" markerHeight="4" markerUnits="userSpaceOnUse"
              refX="2" refY="2">
        <rect width="4" height="4" fill="green"/>
      </marker>
      <rect x="10" y="10" width="40" height="40" rx="10" fill="none" marker-mid="url(#m)"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, RenderReferenceContract(R"svg(
          <rect x="38" y="8" width="4" height="4" fill="green"/>
          <rect x="48" y="18" width="4" height="4" fill="green"/>
          <rect x="48" y="38" width="4" height="4" fill="green"/>
          <rect x="38" y="48" width="4" height="4" fill="green"/>
          <rect x="18" y="48" width="4" height="4" fill="green"/>
          <rect x="8" y="38" width="4" height="4" fill="green"/>
          <rect x="8" y="18" width="4" height="4" fill="green"/>)svg"),
                                       "marker_rounded_rect",
                                       editor::tests::PixelmatchIdentityParams());
}

// SVG 2 section 13.7.4 establishes a marker's implicit overflow clip at its viewport, the
// markerWidth by markerHeight box, so `meet` keeps content in the letterbox and `slice` clips
// the viewBox content that falls outside the viewport.
TEST_F(RendererRegressionTests, MarkerOverflowClipsToItsViewportNotItsViewBox) {
  const auto meet = RenderReferenceContract(R"svg(
      <marker id="m" markerUnits="userSpaceOnUse" markerWidth="20" markerHeight="20"
              viewBox="0 0 20 10">
        <rect y="-5" width="20" height="20" fill="blue"/>
      </marker>
      <path d="M 20 20 L 40 20" fill="none" marker-start="url(#m)"/>)svg");
  const auto slice = RenderReferenceContract(R"svg(
      <marker id="m" markerUnits="userSpaceOnUse" markerWidth="20" markerHeight="20" refY="10"
              viewBox="0 0 20 40" preserveAspectRatio="xMidYMid slice">
        <rect width="20" height="40" fill="blue"/>
      </marker>
      <path d="M 20 20 L 40 20" fill="none" marker-start="url(#m)"/>)svg");
  EXPECT_THAT(PixelAt(meet, 30, 17), testing::ElementsAre(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(slice, 30, 44), testing::ElementsAre(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(
      meet,
      RenderReferenceContract(R"svg(<rect x="20" y="15" width="20" height="20" fill="blue"/>)svg"),
      "marker_meet_viewport_clip", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      slice,
      RenderReferenceContract(R"svg(<rect x="20" y="20" width="20" height="20" fill="blue"/>)svg"),
      "marker_slice_viewport_clip", editor::tests::PixelmatchIdentityParams());
}

// The viewport clip follows the viewBox alignment and origin, `preserveAspectRatio="none"`, and
// the marker's own rotation: it is the rotated viewport, not that viewport's bounding box.
TEST_F(RendererRegressionTests, MarkerOverflowClipFollowsAlignmentOriginAndRotation) {
  struct AxisAlignedCase {
    std::string_view label;
    std::string_view markerAttributes;
    std::string_view content;
    std::string_view expected;
  };
  for (const AxisAlignedCase& testCase : {
           AxisAlignedCase{"xMinYMin_meet", R"(viewBox="0 0 20 10" preserveAspectRatio="xMinYMin")",
                           R"(<rect y="-5" width="20" height="20" fill="blue"/>)",
                           R"(<rect x="20" y="20" width="20" height="15" fill="blue"/>)"},
           AxisAlignedCase{"viewBox_origin", R"(viewBox="10 10 20 10" refX="10" refY="10")",
                           R"(<rect x="10" width="20" height="40" fill="blue"/>)",
                           R"(<rect x="20" y="15" width="20" height="20" fill="blue"/>)"},
           AxisAlignedCase{"none", R"(viewBox="0 0 20 10" preserveAspectRatio="none")",
                           R"(<rect y="-5" width="20" height="20" fill="blue"/>)",
                           R"(<rect x="20" y="20" width="20" height="20" fill="blue"/>)"},
       }) {
    SCOPED_TRACE(testCase.label);
    const auto actual = RenderReferenceContract(
        std::string(R"svg(<marker id="m" markerUnits="userSpaceOnUse" markerWidth="20"
                            markerHeight="20" )svg") +
        std::string(testCase.markerAttributes) + ">" + std::string(testCase.content) +
        R"svg(</marker><path d="M 20 20 L 40 20" fill="none" marker-start="url(#m)"/>)svg");
    editor::tests::CompareBitmapToBitmap(actual, RenderReferenceContract(testCase.expected),
                                         testCase.label, editor::tests::PixelmatchIdentityParams());
  }

  // A 20 by 20 viewport centred on the vertex and turned 45 degrees: (44, 44) lies inside its
  // bounding box but outside the turned square.
  const auto rotated = RenderReferenceContract(R"svg(
      <marker id="m" markerUnits="userSpaceOnUse" markerWidth="20" markerHeight="20" refX="10"
              refY="10" orient="45">
        <rect x="-10" y="-10" width="40" height="40" fill="blue"/>
      </marker>
      <path d="M 32 32 L 50 32" fill="none" marker-start="url(#m)"/>)svg");
  EXPECT_THAT(PixelAt(rotated, 32, 32), testing::ElementsAre(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(rotated, 44, 44), testing::ElementsAre(0, 0, 0, 0));
  EXPECT_THAT(PixelAt(rotated, 20, 20), testing::ElementsAre(0, 0, 0, 0));
  // Inside the turned square but outside the unturned one (22 to 42), and the reverse.
  EXPECT_THAT(PixelAt(rotated, 32, 20), testing::ElementsAre(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(rotated, 23, 23), testing::ElementsAre(0, 0, 0, 0));
}

// A marker's clip inside a turned nested `svg` must keep the nested viewport's clip: (57, 44) lies
// inside the marker viewport and inside the bounding box of the turned nested viewport, but
// outside the nested viewport itself.
TEST_F(RendererRegressionTests, MarkerClipInsideTurnedNestedViewportKeepsTheViewportClip) {
  const auto actual = RenderReferenceContract(R"svg(
      <g transform="rotate(30 32 32)">
        <svg x="12" y="12" width="40" height="40">
          <marker id="m" markerUnits="userSpaceOnUse" markerWidth="60" markerHeight="60">
            <rect x="-20" y="-20" width="100" height="100" fill="blue"/>
          </marker>
          <path d="M 0 0 L 10 0" fill="none" marker-start="url(#m)"/>
        </svg>
      </g>)svg");
  EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual, 57, 44), testing::ElementsAre(0, 0, 0, 0));
}

/// Renders a marker whose content fills its viewport, at the start of \p path, inside a 40 by 40
/// nested `svg` turned 30 degrees about the centre of the 64 by 64 canvas.
RendererBitmap RenderMarkerInTurnedViewport(std::string_view markerAttributes,
                                            std::string_view path) {
  return RenderReferenceContract(std::string(R"svg(
      <g transform="rotate(30 32 32)">
        <svg x="12" y="12" width="40" height="40">
          <marker id="m" markerUnits="userSpaceOnUse" )svg") +
                                 std::string(markerAttributes) + R"svg(>
            <rect x="-20" y="-20" width="100" height="100" fill="blue"/>
          </marker>
          <path d=")svg" + std::string(path) +
                                 R"svg(" fill="none" marker-start="url(#m)"/>
        </svg>
      </g>)svg");
}

/// Renders \p body inside the 40 by 40 nested `svg` that RenderMarkerInTurnedViewport turns.
RendererBitmap RenderInTurnedViewport(std::string_view body) {
  return RenderReferenceContract(std::string(R"svg(
      <g transform="rotate(30 32 32)">
        <svg x="12" y="12" width="40" height="40">)svg") +
                                 std::string(body) + R"svg(</svg></g>)svg");
}

/// Expects each of \p filled to be exactly the blue fill and each of \p clear to be exactly
/// transparent. The tests pick these pixels at least 2.5 px from every clip edge, where Geode's
/// pixel-centre polygon test and the software renderer's coverage agree exactly.
void ExpectProbes(const RendererBitmap& actual, std::initializer_list<std::pair<int, int>> filled,
                  std::initializer_list<std::pair<int, int>> clear) {
  for (const auto& [x, y] : filled) {
    EXPECT_THAT(PixelAt(actual, x, y), testing::ElementsAre(0, 0, 255, 255))
        << "pixel (" << x << ", " << y << ")";
  }
  for (const auto& [x, y] : clear) {
    EXPECT_THAT(PixelAt(actual, x, y), testing::ElementsAre(0, 0, 0, 0))
        << "pixel (" << x << ", " << y << ")";
  }
}

// The marker viewport and the turned nested viewport each cut the content. When the two clips only
// partly overlap, or do not overlap, what draws is their intersection.
TEST_F(RendererRegressionTests, MarkerClipPartlyOutsideTurnedNestedViewportKeepsBothClips) {
  // Both clips turn by 30 degrees, so their intersection is the turned 30 by 40 rectangle
  // x = 10 to 40 in the nested viewport. (57, 44) is inside the marker viewport but outside it.
  const auto partial =
      RenderMarkerInTurnedViewport(R"(markerWidth="40" markerHeight="40")", "M 10 0 L 20 0");
  ExpectProbes(partial, {{40, 36}, {37, 32}, {36, 34}},
               {{57, 44}, {60, 28}, {56, 35}, {25, 8}, {17, 22}});
  // The same two clips as two nested viewports draw the same pixels: a nested `svg` at the marker
  // viewport's place, holding the marker's content in the same coordinates.
  editor::tests::CompareBitmapToBitmap(
      partial, RenderInTurnedViewport(R"svg(<svg x="10" y="0" width="40" height="40">
          <rect x="-20" y="-20" width="100" height="100" fill="blue"/></svg>)svg"),
      "marker_partial_overlap_as_viewports", editor::tests::PixelmatchIdentityParams());

  // The 10 by 10 marker viewport starting at x = 42 lies wholly outside the nested viewport.
  const auto disjoint =
      RenderMarkerInTurnedViewport(R"(markerWidth="10" markerHeight="10")", "M 42 0 L 50 0");
  editor::tests::CompareBitmapToBitmap(disjoint, RenderReferenceContract(""), "marker_disjoint",
                                       editor::tests::PixelmatchIdentityParams());
}

// A marker turned by `orient="45"` inside the viewport turned by 30 degrees: the two clips
// intersect in an octagon, which a renderer testing one four-edge polygon cannot carry. The
// nested viewport's clip must still hold: (12, 20) and (20, 51) are inside the marker viewport and
// outside the nested one. A renderer may fall back to the marker viewport's device-space bounds
// (x and y from 9.95 to 54.05 here), which over-covers the corners of the turned marker viewport
// inside the nested viewport, as before markers were clipped in their own space; those pixels are
// not checked. (26, 7) and (56, 26) are inside the nested viewport but outside those bounds, so
// the fallback still clips them.
TEST_F(RendererRegressionTests, MarkerClipOctagonIntersectionKeepsTheEnclosingClip) {
  const auto actual = RenderMarkerInTurnedViewport(
      R"(markerWidth="36" markerHeight="36" refX="18" refY="18" orient="45")", "M 20 20 L 30 20");
  EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual, 12, 20), testing::ElementsAre(0, 0, 0, 0));
  EXPECT_THAT(PixelAt(actual, 20, 51), testing::ElementsAre(0, 0, 0, 0));
  EXPECT_THAT(PixelAt(actual, 26, 7), testing::ElementsAre(0, 0, 0, 0));
  EXPECT_THAT(PixelAt(actual, 56, 26), testing::ElementsAre(0, 0, 0, 0));
}

// A nested `svg` partly outside a turned `svg`, turned with it, and a marker partly outside both:
// every stacked viewport is a polygon clip, and what draws is the intersection of all of them.
TEST_F(RendererRegressionTests, StackedTurnedViewportsDrawTheirIntersection) {
  // Intersection x = 10 to 40, y = 0 to 30 in the outer nested viewport.
  const auto twoViewports = RenderInTurnedViewport(R"svg(<svg x="10" y="-10" width="40" height="40">
          <rect x="-20" y="-20" width="100" height="100" fill="blue"/></svg>)svg");
  ExpectProbes(twoViewports, {{38, 30}, {39, 30}},
               {{57, 44}, {39, 5}, {53, 13}, {25, 8}, {21, 15}});

  // Intersection x = 10 to 40, y = 5 to 30.
  const auto threeClips = RenderInTurnedViewport(R"svg(
      <svg x="10" y="-10" width="40" height="40">
        <marker id="m" markerUnits="userSpaceOnUse" markerWidth="40" markerHeight="40">
          <rect x="-20" y="-20" width="100" height="100" fill="blue"/>
        </marker>
        <path d="M 0 15 L 5 15" fill="none" marker-start="url(#m)"/>
      </svg>)svg");
  ExpectProbes(threeClips, {{36, 31}, {39, 33}}, {{39, 5}, {46, 9}, {25, 8}, {21, 15}});
  editor::tests::CompareBitmapToBitmap(
      threeClips, RenderInTurnedViewport(R"svg(<svg x="10" y="-10" width="40" height="40">
          <svg x="0" y="15" width="40" height="40">
            <rect x="-20" y="-20" width="100" height="100" fill="blue"/></svg></svg>)svg"),
      "three_clips_as_viewports", editor::tests::PixelmatchIdentityParams());
}

// SVG 2 section 8.6: a viewBox with a zero width or height disables rendering of the element.
TEST_F(RendererRegressionTests, MarkerWithZeroSizeViewBoxDrawsNothing) {
  const auto expected =
      RenderReferenceContract(R"svg(<rect x="1" y="1" width="3" height="3" fill="lime"/>)svg");
  AssertVisibleFixture(expected, "marker_zero_viewbox_sibling_visible");
  for (std::string_view viewBox : {"0 0 0 10", "0 0 20 0"}) {
    SCOPED_TRACE(viewBox);
    editor::tests::CompareBitmapToBitmap(
        RenderReferenceContract(
            std::string(R"svg(<marker id="m" markerUnits="userSpaceOnUse" markerWidth="20"
                                markerHeight="20" viewBox=")svg") +
            std::string(viewBox) + R"svg(">
              <rect width="20" height="20" fill="blue"/>
            </marker>
            <path d="M 20 20 L 40 20" fill="none" marker-start="url(#m)"/>
            <rect x="1" y="1" width="3" height="3" fill="lime"/>)svg"),
        expected, "marker_zero_viewbox_draws_nothing", editor::tests::PixelmatchIdentityParams());
  }
}

/// Elements that a `viewBox` applies to.
struct ViewBoxHost {
  const char* name;
  /// 64x64 document that draws blue content through `#target`, with `$` in place of its viewBox.
  /// Like the other views here, always a string literal.
  std::string_view svg;
  /// Content of a 64x64 document that draws the same without a viewBox on `#target`.
  std::string_view unscaled;
  /// Content of a 64x64 document that draws the same with `viewBox="0 0 10 10"` on `#target`.
  std::string_view scaled;
};

constexpr ViewBoxHost kViewBoxHosts[] = {
    {"root", R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" id="target" $
                        style="background-color: yellow">
                     <rect width="10" height="10" fill="blue"/></svg>)svg",
     R"svg(<rect width="64" height="64" fill="yellow"/>
             <rect width="10" height="10" fill="blue"/>)svg",
     R"svg(<rect width="64" height="64" fill="blue"/>)svg"},
    {"nested_svg", R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                           <svg id="target" width="40" height="40" $>
                             <rect width="10" height="10" fill="blue"/>
                             <text y="8" font-size="8">x</text></svg></svg>)svg",
     R"svg(<rect width="10" height="10" fill="blue"/><text y="8" font-size="8">x</text>)svg",
     R"svg(<g transform="scale(4)"><rect width="10" height="10" fill="blue"/>
             <text y="8" font-size="8">x</text></g>)svg"},
    {"used_svg", R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                         <defs><svg id="target" width="40" height="40" $>
                           <rect width="10" height="10" fill="blue"/></svg></defs>
                         <use href="#target"/></svg>)svg",
     R"svg(<rect width="10" height="10" fill="blue"/>)svg",
     R"svg(<rect width="40" height="40" fill="blue"/>)svg"},
    {"symbol", R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                       <symbol id="target" $><rect width="10" height="10" fill="blue"/></symbol>
                       <use href="#target" width="40" height="40"/></svg>)svg",
     R"svg(<rect width="10" height="10" fill="blue"/>)svg",
     R"svg(<rect width="40" height="40" fill="blue"/>)svg"},
    {"pattern", R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                        <pattern id="target" patternUnits="userSpaceOnUse" width="40" height="40" $>
                          <rect width="10" height="10" fill="blue"/></pattern>
                        <rect width="64" height="64" fill="url(#target)"/></svg>)svg",
     R"svg(<path d="M0 0h10v10H0zM40 0h10v10H40zM0 40h10v10H0zM40 40h10v10H40z" fill="blue"/>)svg",
     R"svg(<rect width="64" height="64" fill="blue"/>)svg"},
    {"pattern_stroke",
     R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
             <pattern id="target" patternUnits="userSpaceOnUse" width="40" height="40" $>
               <rect width="10" height="10" fill="blue"/></pattern>
             <path d="M0 32H64" stroke-width="20" stroke="url(#target)"/></svg>)svg",
     R"svg(<path d="M0 40h10v2H0zM40 40h10v2H40z" fill="blue"/>)svg",
     R"svg(<rect y="22" width="64" height="20" fill="blue"/>)svg"},
    {"pattern_template",
     R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
             <pattern id="target" patternUnits="userSpaceOnUse" width="40" height="40" $>
               <rect width="10" height="10" fill="blue"/></pattern>
             <pattern id="derived" href="#target"/>
             <rect width="64" height="64" fill="url(#derived)"/></svg>)svg",
     R"svg(<path d="M0 0h10v10H0zM40 0h10v10H40zM0 40h10v10H0zM40 40h10v10H40z" fill="blue"/>)svg",
     R"svg(<rect width="64" height="64" fill="blue"/>)svg"},
    {"marker", R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                       <marker id="target" markerUnits="userSpaceOnUse" markerWidth="40"
                               markerHeight="40" $>
                         <rect width="10" height="10" fill="blue"/></marker>
                       <path d="M10 10H60" fill="none" marker-start="url(#target)"/></svg>)svg",
     R"svg(<rect x="10" y="10" width="10" height="10" fill="blue"/>)svg",
     R"svg(<rect x="10" y="10" width="40" height="40" fill="blue"/>)svg"},
};

/// \p host with \p attribute, such as `viewBox="0 0 10 10"`, on `#target`.
std::string WithViewBox(const ViewBoxHost& host, std::string_view attribute) {
  std::string result(host.svg);
  return result.replace(result.find('$'), 1, attribute);
}

/// A 64x64 document with \p content.
std::string Document64(std::string_view content) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg" +
         std::string(content) + "</svg>";
}

constexpr std::string_view kBlank64 =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"/>)svg";

// SVG 2 section 8.6: a viewBox with a zero width or height disables rendering of the element, and
// one with a negative size is invalid, so it is ignored.
TEST_F(RendererRegressionTests, ZeroSizeViewBoxDisablesRendering) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    const auto render = [&](std::string_view svg) {
      SVGDocument document = ParseSvg(svg);
      return RenderDocumentWithBackend(document, backend);
    };
    const RendererBitmap blank = render(kBlank64);
    for (const ViewBoxHost& host : kViewBoxHosts) {
      SCOPED_TRACE(host.name);
      const RendererBitmap unset = render(WithViewBox(host, ""));
      editor::tests::CompareBitmapToBitmap(unset, render(Document64(host.unscaled)),
                                           std::string(host.name) + "_without_view_box",
                                           editor::tests::PixelmatchIdentityParams());
      const RendererBitmap usable = render(WithViewBox(host, R"svg(viewBox="0 0 10 10")svg"));
      editor::tests::CompareBitmapToBitmap(usable, render(Document64(host.scaled)),
                                           std::string(host.name) + "_with_view_box",
                                           editor::tests::PixelmatchIdentityParams());
      for (std::string_view viewBox : {"0 0 0 10", "0 0 10 0", "5 5 0 0"}) {
        editor::tests::CompareBitmapToBitmap(
            render(WithViewBox(host, "viewBox=\"" + std::string(viewBox) + "\"")), blank,
            std::string(host.name) + "_zero_size_view_box",
            editor::tests::PixelmatchIdentityParams());
      }
      for (std::string_view viewBox : {"0 0 -10 10", "0 0 10 -10", "0 0 -10 0"}) {
        editor::tests::CompareBitmapToBitmap(
            render(WithViewBox(host, "viewBox=\"" + std::string(viewBox) + "\"")), unset,
            std::string(host.name) + "_negative_size_view_box",
            editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

TEST_F(RendererRegressionTests, PatternViewBoxOverridesTheZeroSizeOneOfItsTemplate) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    const auto render = [&](std::string_view templateViewBox) {
      SVGDocument document = ParseSvg(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                  <pattern id="base" patternUnits="userSpaceOnUse" width="40" height="40" )svg" +
          std::string(templateViewBox) +
          R"svg(><rect width="10" height="10" fill="blue"/></pattern>
                  <pattern id="derived" href="#base" viewBox="0 0 20 20"/>
                  <rect width="64" height="64" fill="url(#derived)"/></svg>)svg");
      return RenderDocumentWithBackend(document, backend);
    };
    const RendererBitmap expected = render("");
    AssertVisibleFixture(expected, "derived_view_box");
    editor::tests::CompareBitmapToBitmap(render(R"svg(viewBox="0 0 0 10")svg"), expected,
                                         "derived_view_box_over_zero_size_template",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, ZeroSizeViewBoxAppliesAndEndsAtRuntime) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    const auto render = [&](std::string_view svg) {
      SVGDocument document = ParseSvg(svg);
      return RenderDocumentWithBackend(document, backend);
    };
    const RendererBitmap blank = render(kBlank64);
    for (const ViewBoxHost& host : kViewBoxHosts) {
      SCOPED_TRACE(host.name);
      SVGDocument document = ParseSvg(WithViewBox(host, R"svg(viewBox="0 0 10 10")svg"));
      const RendererBitmap initial = RenderDocumentWithBackend(document, backend);
      editor::tests::CompareBitmapToBitmap(initial, render(Document64(host.scaled)),
                                           std::string(host.name) + "_initial",
                                           editor::tests::PixelmatchIdentityParams());

      // The search of a document does not match its root element.
      SVGElement target = document.querySelector("#target").value_or(document.svgElement());
      target.setAttribute("viewBox", "0 0 0 10");
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), blank,
                                           std::string(host.name) + "_set_zero",
                                           editor::tests::PixelmatchIdentityParams());
      target.setAttribute("viewBox", "0 0 10 10");
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), initial,
                                           std::string(host.name) + "_set_back",
                                           editor::tests::PixelmatchIdentityParams());
      target.setAttribute("viewBox", "0 0 10 -10");
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithBackend(document, backend), render(WithViewBox(host, "")),
          std::string(host.name) + "_set_negative", editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, AnimatedZeroSizeViewBoxDisablesRenderingWhileActive) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    SVGDocument blankDocument = ParseSvg(kBlank64);
    const RendererBitmap blank = RenderDocumentWithBackend(blankDocument, backend);
    for (const ViewBoxHost& host : kViewBoxHosts) {
      SCOPED_TRACE(host.name);
      std::string svg = WithViewBox(host, R"svg(viewBox="0 0 10 10")svg");
      const std::string authored = svg;
      svg.insert(svg.rfind("</svg>"),
                 R"svg(<set href="#target" attributeName="viewBox" to="0 0 10 0"
                            begin="1s" dur="1s"/>)svg");
      SVGDocument authoredDocument = ParseSvg(authored);
      const RendererBitmap visible = RenderDocumentWithBackend(authoredDocument, backend);
      SVGDocument scaledDocument = ParseSvg(Document64(host.scaled));
      const RendererBitmap scaled = RenderDocumentWithBackend(scaledDocument, backend);
      editor::tests::CompareBitmapToBitmap(visible, scaled, std::string(host.name) + "_authored",
                                           editor::tests::PixelmatchIdentityParams());

      SVGDocument document = ParseSvg(svg);
      for (const double time : {0.0, 1.5, 2.5}) {
        document.setTime(time);
        editor::tests::CompareBitmapToBitmap(
            RenderDocumentWithBackend(document, backend), time == 1.5 ? blank : visible,
            std::string(host.name) + "_animated_at_" + std::to_string(time),
            editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

TEST_F(RendererRegressionTests, ImageOfSvgWithZeroSizeViewBoxDrawsNothing) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    const auto render = [&](std::string_view viewBox) {
      SVGDocument document =
          ParseSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                           <image width="40" height="40" href="data:image/svg+xml,
                             &lt;svg xmlns='http://www.w3.org/2000/svg' viewBox=')svg" +
                   std::string(viewBox) +
                   R"svg(' style='background-color: yellow'>
                             &lt;rect width='10' height='10' fill='blue'/>&lt;/svg>"/></svg>)svg");
      return RenderDocumentWithBackend(document, backend);
    };
    AssertVisibleFixture(render("0 0 10 10"), "image_of_svg");
    SVGDocument blankDocument = ParseSvg(kBlank64);
    const RendererBitmap blank = RenderDocumentWithBackend(blankDocument, backend);
    for (std::string_view viewBox : {"0 0 0 10", "0 0 10 0"}) {
      editor::tests::CompareBitmapToBitmap(render(viewBox), blank, "image_of_zero_size_view_box",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, FeTurbulenceStitchTilesMatchesFilterEffectsReference) {
  // Independent implementation of the W3C Filter Effects Level 1 section 9.21 reference C code.
  struct ReferenceTurbulence {
    enum : int { kB = 0x100, kN = 0x1000 };
    int lattice[kB + kB + 2]{};
    double grad[4][kB + kB + 2][2]{};

    static int64_t nextRand(int64_t seed) {
      constexpr int64_t kM = 2147483647;
      constexpr int64_t kA = 16807;
      constexpr int64_t kQ = 127773;
      constexpr int64_t kR = 2836;
      const int64_t r = kA * (seed % kQ) - kR * (seed / kQ);
      return r <= 0 ? r + kM : r;
    }

    explicit ReferenceTurbulence(int64_t seed) {
      if (seed <= 0) {
        seed = -(seed % (2147483647LL - 1)) + 1;
      }
      for (int ch = 0; ch < 4; ++ch) {
        for (int k = 0; k < kB; ++k) {
          lattice[k] = k;
          seed = nextRand(seed);
          grad[ch][k][0] = static_cast<double>((seed % (kB + kB)) - kB) / static_cast<double>(kB);
          seed = nextRand(seed);
          grad[ch][k][1] = static_cast<double>((seed % (kB + kB)) - kB) / static_cast<double>(kB);
          const double s =
              std::sqrt(grad[ch][k][0] * grad[ch][k][0] + grad[ch][k][1] * grad[ch][k][1]);
          if (s > 1e-10) {
            grad[ch][k][0] /= s;
            grad[ch][k][1] /= s;
          }
        }
      }
      for (int i = kB - 1; i > 0; --i) {
        seed = nextRand(seed);
        std::swap(lattice[i], lattice[static_cast<int>(seed % kB)]);
      }
      for (int i = 0; i < kB + 2; ++i) {
        lattice[kB + i] = lattice[i];
        for (int ch = 0; ch < 4; ++ch) {
          grad[ch][kB + i][0] = grad[ch][i][0];
          grad[ch][kB + i][1] = grad[ch][i][1];
        }
      }
    }

    double noise2(int ch, double x, double y, int sw, int sh, int wx, int wy) const {
      const double tx = x + static_cast<double>(kN);
      int bx0 = static_cast<int>(std::floor(tx));
      int bx1 = bx0 + 1;
      const double rx0 = tx - bx0;
      const double rx1 = rx0 - 1.0;

      const double ty = y + static_cast<double>(kN);
      int by0 = static_cast<int>(std::floor(ty));
      int by1 = by0 + 1;
      const double ry0 = ty - by0;
      const double ry1 = ry0 - 1.0;

      if (bx0 >= wx) {
        bx0 -= sw;
      }
      if (bx1 >= wx) {
        bx1 -= sw;
      }
      if (by0 >= wy) {
        by0 -= sh;
      }
      if (by1 >= wy) {
        by1 -= sh;
      }
      bx0 &= 0xFF;
      bx1 &= 0xFF;
      by0 &= 0xFF;
      by1 &= 0xFF;

      const int i = lattice[bx0];
      const int j = lattice[bx1];
      const int b00 = lattice[i + by0];
      const int b10 = lattice[j + by0];
      const int b01 = lattice[i + by1];
      const int b11 = lattice[j + by1];

      const double sx = rx0 * rx0 * (3.0 - 2.0 * rx0);
      const double sy = ry0 * ry0 * (3.0 - 2.0 * ry0);
      const double u0 = grad[ch][b00][0] * rx0 + grad[ch][b00][1] * ry0;
      const double v0 = grad[ch][b10][0] * rx1 + grad[ch][b10][1] * ry0;
      const double a = u0 + sx * (v0 - u0);
      const double u1 = grad[ch][b01][0] * rx0 + grad[ch][b01][1] * ry1;
      const double v1 = grad[ch][b11][0] * rx1 + grad[ch][b11][1] * ry1;
      const double b = u1 + sx * (v1 - u1);
      return a + sy * (b - a);
    }

    std::array<uint8_t, 4> evalStitched(double x, double y, double baseFreqX, double baseFreqY,
                                        int octaves, double tileX, double tileY, double tileW,
                                        double tileH) const {
      const auto adjust = [](double f, double extent) {
        const double lo = std::floor(extent * f) / extent;
        const double hi = std::ceil(extent * f) / extent;
        return (lo > 0.0 && f / lo < hi / f) ? lo : hi;
      };
      double fx = adjust(baseFreqX, tileW);
      double fy = adjust(baseFreqY, tileH);
      int sw = static_cast<int>(tileW * fx + 0.5);
      int wx = static_cast<int>(std::floor(tileX * fx)) + kN + sw;
      int sh = static_cast<int>(tileH * fy + 0.5);
      int wy = static_cast<int>(std::floor(tileY * fy)) + kN + sh;

      double sum[4] = {0, 0, 0, 0};
      double ratio = 1.0;
      for (int oct = 0; oct < octaves; ++oct) {
        for (int ch = 0; ch < 4; ++ch) {
          sum[ch] += std::abs(noise2(ch, x * fx, y * fy, sw, sh, wx, wy)) / ratio;
        }
        fx *= 2.0;
        fy *= 2.0;
        ratio *= 2.0;
        sw *= 2;
        wx = 2 * wx - kN;
        sh *= 2;
        wy = 2 * wy - kN;
      }
      std::array<uint8_t, 4> rgba{};
      for (int ch = 0; ch < 4; ++ch) {
        const double clamped = std::clamp(sum[ch] * 255.0, 0.0, 255.0);
        rgba[ch] = static_cast<uint8_t>(clamped + 0.5);
      }
      return rgba;
    }
  };

  // Same geometry and frequency as filters/feTurbulence/stitchTiles=stitch.svg: rect at (50, 50)
  // size 100x100 gives default filter region (40, 40) size 120x120. With baseFrequency=0.03,
  // 120 * 0.03 = 3.6 adjusts to 4/120 = 1/30 and tile origin x=40 shifts wrapX by floor(40/30)=1.
  SVGDocument doc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
      <filter id="f" color-interpolation-filters="sRGB">
        <feTurbulence baseFrequency="0.03" numOctaves="3" seed="0" stitchTiles="stitch"/>
      </filter>
      <rect x="50" y="50" width="100" height="100" filter="url(#f)"/>
    </svg>
  )svg");

  const RendererBitmap rendered = RenderDocumentWithBackend(doc, ActiveRendererBackend());
  ASSERT_EQ(rendered.dimensions, Vector2i(200, 200));

  const ReferenceTurbulence ref(0);
  // Reference periodicity check: opposite tile edges (x=40 vs x=160, y=40 vs y=160) are identical.
  EXPECT_EQ(ref.evalStitched(40.0, 77.0, 0.03, 0.03, 3, 40.0, 40.0, 120.0, 120.0),
            ref.evalStitched(160.0, 77.0, 0.03, 0.03, 3, 40.0, 40.0, 120.0, 120.0));
  EXPECT_EQ(ref.evalStitched(83.0, 40.0, 0.03, 0.03, 3, 40.0, 40.0, 120.0, 120.0),
            ref.evalStitched(83.0, 160.0, 0.03, 0.03, 3, 40.0, 40.0, 120.0, 120.0));

  // Build the full 200x200 reference bitmap (straight alpha, matching takeSnapshot) and compare
  // the entire frame with CompareBitmapToBitmap so any divergence produces an inspectable diff PNG.
  RendererBitmap expected;
  expected.dimensions = Vector2i(200, 200);
  expected.rowBytes = 200u * 4u;
  expected.pixels.assign(200u * 200u * 4u, 0u);
  for (int py = 40; py < 160; ++py) {
    for (int px = 40; px < 160; ++px) {
      const std::array<uint8_t, 4> rgba =
          ref.evalStitched(static_cast<double>(px), static_cast<double>(py), 0.03, 0.03, 3, 40.0,
                           40.0, 120.0, 120.0);
      const size_t off = static_cast<size_t>(py) * expected.rowBytes + static_cast<size_t>(px) * 4u;
      expected.pixels[off + 0] = rgba[0];
      expected.pixels[off + 1] = rgba[1];
      expected.pixels[off + 2] = rgba[2];
      expected.pixels[off + 3] = rgba[3];
    }
  }
  // Allow +/-1 rounding between double-precision reference and f32/premultiplied render paths,
  // with zero mismatched pixels beyond that threshold.
  editor::tests::CompareBitmapToBitmap(rendered, expected, "fe_turbulence_stitch_tiles_reference",
                                       editor::tests::ApprovedPixelToleranceParams(0.02f, 0, true));

  // Left/right and top/bottom tile seams are continuous (adjacent pixels across the wrap boundary
  // differ smoothly rather than jumping discontinuously).
  for (int y = 50; y <= 140; y += 30) {
    const auto rightPx = PixelAt(rendered, 159, y);
    EXPECT_THAT(PixelAt(rendered, 40, y),
                test::Rgba(test::Near(rightPx[0], 16), test::Near(rightPx[1], 16),
                           test::Near(rightPx[2], 16), test::Near(rightPx[3], 16)))
        << "Horizontal tile seam discontinuity at y=" << y;
  }
  for (int x = 50; x <= 140; x += 30) {
    const auto bottomPx = PixelAt(rendered, x, 159);
    EXPECT_THAT(PixelAt(rendered, x, 40),
                test::Rgba(test::Near(bottomPx[0], 16), test::Near(bottomPx[1], 16),
                           test::Near(bottomPx[2], 16), test::Near(bottomPx[3], 16)))
        << "Vertical tile seam discontinuity at x=" << x;
  }
}

TEST_F(RendererRegressionTests, FeTurbulenceStitchTilesEdgeCasesAndRotated) {
  // baseFrequency=0 with stitchTiles="stitch" must match stitchTiles="noStitch".
  SVGDocument zeroFreqStitch = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <filter id="f" color-interpolation-filters="sRGB">
        <feTurbulence baseFrequency="0" numOctaves="2" seed="3" stitchTiles="stitch"/>
      </filter>
      <rect x="8" y="8" width="48" height="48" filter="url(#f)"/>
    </svg>
  )svg");
  SVGDocument zeroFreqNoStitch = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <filter id="f" color-interpolation-filters="sRGB">
        <feTurbulence baseFrequency="0" numOctaves="2" seed="3" stitchTiles="noStitch"/>
      </filter>
      <rect x="8" y="8" width="48" height="48" filter="url(#f)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(zeroFreqStitch, ActiveRendererBackend()),
      RenderDocumentWithBackend(zeroFreqNoStitch, ActiveRendererBackend()),
      "fe_turbulence_zero_freq_stitch_matches_no_stitch",
      editor::tests::PixelmatchIdentityParams());

  // High-octave + high-frequency stitching must not overflow or fail on either backend.
  SVGDocument highOctave = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32" viewBox="0 0 32 32">
      <filter id="f" color-interpolation-filters="sRGB">
        <feTurbulence baseFrequency="1024" numOctaves="16" seed="1" stitchTiles="stitch"/>
      </filter>
      <rect x="4" y="4" width="24" height="24" filter="url(#f)"/>
    </svg>
  )svg");
  const RendererBitmap highOctaveBitmap =
      RenderDocumentWithBackend(highOctave, ActiveRendererBackend());
  EXPECT_EQ(highOctaveBitmap.dimensions, Vector2i(32, 32));
  EXPECT_GT(test::CountNonTransparentPixels(highOctaveBitmap), 0u);

  // Rotated + scaled stitchTiles="stitch" uses user-space filterRegion on both CPU and Geode,
  // producing matching output across backends.
  constexpr std::string_view kRotatedSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="120" height="120" viewBox="0 0 120 120">
      <filter id="f" color-interpolation-filters="sRGB">
        <feTurbulence baseFrequency="0.05" numOctaves="2" seed="5" stitchTiles="stitch"/>
      </filter>
      <g transform="rotate(25 60 60) scale(1.2 0.8)">
        <rect x="25" y="25" width="70" height="70" filter="url(#f)"/>
      </g>
    </svg>
  )svg";
  SVGDocument rotated = ParseSvg(kRotatedSvg);
  const RendererBitmap rotatedBitmap = RenderDocumentWithBackend(rotated, ActiveRendererBackend());
  ASSERT_EQ(rotatedBitmap.dimensions, Vector2i(120, 120));
  if (ActiveRendererBackend() != RendererBackend::TinySkia) {
    SVGDocument rotatedCpu = ParseSvg(kRotatedSvg);
    editor::tests::CompareBitmapToBitmap(
        rotatedBitmap, RenderDocumentWithBackend(rotatedCpu, RendererBackend::TinySkia),
        "fe_turbulence_rotated_stitch_parity",
        editor::tests::ApprovedPixelToleranceParams(0.05f, 32, true));
  }
}

RendererBitmap RenderReferenceRadial(std::string_view attributes, bool singleStop = false) {
  return RenderReferenceContract(
      std::string(R"svg(<radialGradient id="g" )svg") + std::string(attributes) +
      (singleStop ? R"svg(><stop stop-color="blue"/>)svg"
                  : R"svg(><stop stop-color="red"/><stop offset="1" stop-color="blue"/>)svg") +
      R"svg(</radialGradient>
      <rect x="8" y="8" width="48" height="48" fill="url(#g)"/>
      <rect x="1" y="1" width="3" height="3" fill="lime"/>)svg");
}

TEST_F(RendererRegressionTests, ReferenceContractRadialNegativeRadiiDoNotPaint) {
  const auto expected =
      RenderReferenceContract(R"svg(<rect x="1" y="1" width="3" height="3" fill="lime"/>)svg");
  ExpectVisibleBitmap(expected, "radial_negative_sibling_visible");
  for (std::string_view attribute :
       {R"(r="-0.25")", R"(fr="-0.25")", R"(r="0" fr="-0.25")", R"(r="-1e-20")"}) {
    SCOPED_TRACE(attribute);
    ExpectBitmapsIdentical(RenderReferenceRadial(attribute), expected, "negative_radius_no_paint");
  }
  const auto zeroRadius = RenderReferenceRadial(R"(r="0")");
  ExpectBitmapsDiffer(zeroRadius, expected, "zero_radius_last_stop_control");
  EXPECT_THAT(PixelAt(zeroRadius, 32, 32), testing::ElementsAre(0, 0, 255, 255));
}

TEST_F(RendererRegressionTests, ReferenceContractRadialSingleStopNegativeRadiiDoNotPaint) {
  const auto expected =
      RenderReferenceContract(R"svg(<rect x="1" y="1" width="3" height="3" fill="lime"/>)svg");
  for (std::string_view attribute : {R"(r="-0.25")", R"(fr="-0.25")", R"(r="-1e-20")"}) {
    SCOPED_TRACE(attribute);
    ExpectBitmapsIdentical(RenderReferenceRadial(attribute, true), expected,
                           "single_stop_negative_radius_no_paint");
  }
  const auto valid = RenderReferenceRadial("", true);
  ExpectBitmapsDiffer(valid, expected, "single_stop_valid_control");
  EXPECT_THAT(PixelAt(valid, 32, 32), testing::ElementsAre(0, 0, 255, 255));
}

/// Builds a flat 64x64 unpremultiplied RGBA analytic reference bitmap filled with one color.
RendererBitmap MakeFlatAnalyticBitmap(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  constexpr int kSize = 64;
  RendererBitmap expected;
  expected.dimensions = Vector2i(kSize, kSize);
  expected.rowBytes = static_cast<std::size_t>(kSize) * 4u;
  expected.alphaType = AlphaType::Unpremultiplied;
  expected.pixels.reserve(expected.rowBytes * kSize);
  for (int i = 0; i < kSize * kSize; ++i) {
    expected.pixels.push_back(r);
    expected.pixels.push_back(g);
    expected.pixels.push_back(b);
    expected.pixels.push_back(a);
  }
  return expected;
}

// Per SVG 2 section 14.2.2.2, a linear gradient whose start and end points coincide paints the
// last stop's color and opacity for every spreadMethod (pad, reflect, repeat) on both renderers.
TEST_F(RendererRegressionTests, ZeroLengthLinearGradientPaintsLastStopForAllSpreadMethods) {
  const RendererBitmap expectedLastStop = MakeFlatAnalyticBitmap(0, 0, 255, 255);
  constexpr std::string_view kThreeStops = R"svg(<stop offset="0" stop-color="#ff0000"/>)svg"
                                           R"svg(<stop offset="0.5" stop-color="#00ff00"/>)svg"
                                           R"svg(<stop offset="1" stop-color="#0000ff"/>)svg";

  // Build an 18-stop ramp (> 16 inline stops) so Geode exercises its dedicated gradient stop-ramp
  // pipeline in addition to the batched fill gradient path.
  std::ostringstream manyStops;
  for (int i = 0; i < 17; ++i) {
    manyStops << R"svg(<stop offset=")svg" << (static_cast<double>(i) / 17.0)
              << R"svg(" stop-color="#ff0000"/>)svg";
  }
  manyStops << R"svg(<stop offset="1" stop-color="#0000ff"/>)svg";
  const std::string manyStopsStr = manyStops.str();

  for (std::string_view spreadMethod : {"pad", "reflect", "repeat"}) {
    SCOPED_TRACE(spreadMethod);
    // Coincident endpoints in objectBoundingBox units (batched <= 16 stops on Geode).
    {
      std::ostringstream body;
      body << R"svg(<linearGradient id="g" x1="0.5" y1="0.5" x2="0.5" y2="0.5" spreadMethod=")svg"
           << spreadMethod << R"svg(">)svg" << kThreeStops
           << R"svg(</linearGradient><rect width="64" height="64" fill="url(#g)"/>)svg";
      editor::tests::CompareBitmapToBitmap(RenderReferenceContract(body.str()), expectedLastStop,
                                           "zero_length_linear_obb",
                                           editor::tests::PixelmatchIdentityParams());
    }
    // Coincident endpoints in userSpaceOnUse units.
    {
      std::ostringstream body;
      body << R"svg(<linearGradient id="g" gradientUnits="userSpaceOnUse" )svg"
           << R"svg(x1="32" y1="32" x2="32" y2="32" spreadMethod=")svg" << spreadMethod
           << R"svg(">)svg" << kThreeStops
           << R"svg(</linearGradient><rect width="64" height="64" fill="url(#g)"/>)svg";
      editor::tests::CompareBitmapToBitmap(RenderReferenceContract(body.str()), expectedLastStop,
                                           "zero_length_linear_userspace",
                                           editor::tests::PixelmatchIdentityParams());
    }
    // Coincident endpoints with > 16 stops (dedicated gradient ramp shader on Geode).
    {
      std::ostringstream body;
      body << R"svg(<linearGradient id="g" x1="0.5" y1="0.5" x2="0.5" y2="0.5" spreadMethod=")svg"
           << spreadMethod << R"svg(">)svg" << manyStopsStr
           << R"svg(</linearGradient><rect width="64" height="64" fill="url(#g)"/>)svg";
      editor::tests::CompareBitmapToBitmap(RenderReferenceContract(body.str()), expectedLastStop,
                                           "zero_length_linear_many_stops",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }

  // Control: a non-degenerate linear gradient with the same stops is not flat blue.
  const auto control = RenderReferenceContract(
      R"svg(<linearGradient id="g" x1="0" y1="0" x2="1" y2="0">)svg"
      R"svg(<stop offset="0" stop-color="#ff0000"/>)svg"
      R"svg(<stop offset="0.5" stop-color="#00ff00"/>)svg"
      R"svg(<stop offset="1" stop-color="#0000ff"/>)svg"
      R"svg(</linearGradient><rect width="64" height="64" fill="url(#g)"/>)svg");
  ExpectBitmapsDiffer(control, expectedLastStop, "non_degenerate_linear_control");
  EXPECT_GT(PixelAt(control, 0, 32)[0], 240);
  EXPECT_LT(PixelAt(control, 0, 32)[2], 15);
  EXPECT_LT(PixelAt(control, 63, 32)[0], 15);
  EXPECT_GT(PixelAt(control, 63, 32)[2], 240);
}

TEST_F(RendererRegressionTests, ZeroLengthLinearGradientHonorsLastStopOpacityForAllSpreadMethods) {
  // Blue (#0000ff) at stop-opacity="0.4" (102/255) over opaque white (#ffffff) composites
  // exactly to (153, 153, 255, 255) with no rounding ambiguity across backends.
  const RendererBitmap expectedComposited = MakeFlatAnalyticBitmap(153, 153, 255, 255);
  for (std::string_view spreadMethod : {"pad", "reflect", "repeat"}) {
    SCOPED_TRACE(spreadMethod);
    std::ostringstream body;
    body << R"svg(<linearGradient id="g" x1="0.25" y1="0.75" x2="0.25" y2="0.75" spreadMethod=")svg"
         << spreadMethod << R"svg(">)svg"
         << R"svg(<stop offset="0" stop-color="#ff0000" stop-opacity="1"/>)svg"
         << R"svg(<stop offset="1" stop-color="#0000ff" stop-opacity="0.4"/>)svg"
         << R"svg(</linearGradient>)svg"
         << R"svg(<rect width="64" height="64" fill="#ffffff"/>)svg"
         << R"svg(<rect width="64" height="64" fill="url(#g)"/>)svg";
    editor::tests::CompareBitmapToBitmap(RenderReferenceContract(body.str()), expectedComposited,
                                         "zero_length_linear_last_stop_opacity",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// Fills the 64x64 canvas with a userSpaceOnUse radial gradient whose start circle is
/// (\p fx, 32, \p fr) and end circle (\p cx, 32, \p r), plus \p stops and \p spreadMethod.
RendererBitmap RenderUserSpaceRadial(double fx, double fr, double cx, double r,
                                     std::string_view spreadMethod, std::string_view stops) {
  std::ostringstream body;
  body.precision(17);
  body << R"svg(<radialGradient id="g" gradientUnits="userSpaceOnUse" fx=")svg" << fx
       << R"svg(" fy="32" fr=")svg" << fr << R"svg(" cx=")svg" << cx << R"svg(" cy="32" r=")svg"
       << r << R"svg(" spreadMethod=")svg" << spreadMethod << R"svg(">)svg" << stops
       << R"svg(</radialGradient><rect width="64" height="64" fill="url(#g)"/>)svg";
  return RenderReferenceContract(body.str());
}

// HTML canvas `createRadialGradient` (which SVG 2 `fr` follows) paints the circle at every
// interpolation parameter with a positive radius, so a start circle that contains the end circle
// covers the whole plane: t = (fr - distance) / (fr - r) for concentric circles. The expected image
// evaluates that formula at every pixel center, independently of either rasterizer.
TEST_F(RendererRegressionTests, RadialContainingStartCirclePaintsCanvasTwoPointGradient) {
  constexpr int kSize = 64;
  constexpr double kCenter = 32.0;
  constexpr double kStartRadius = 24.0;
  constexpr double kEndRadius = 8.0;
  const auto actual = RenderUserSpaceRadial(
      kCenter, kStartRadius, kCenter, kEndRadius, "pad",
      R"svg(<stop stop-color="red"/><stop offset="1" stop-color="blue"/>)svg");

  RendererBitmap expected;
  expected.dimensions = Vector2i(kSize, kSize);
  expected.rowBytes = static_cast<std::size_t>(kSize) * 4u;
  expected.alphaType = AlphaType::Unpremultiplied;
  expected.pixels.reserve(expected.rowBytes * kSize);
  for (int y = 0; y < kSize; ++y) {
    for (int x = 0; x < kSize; ++x) {
      const double distance = std::hypot(x + 0.5 - kCenter, y + 0.5 - kCenter);
      // Pad: the last stop inside the end circle, the first stop outside the start circle.
      const double t =
          std::clamp((kStartRadius - distance) / (kStartRadius - kEndRadius), 0.0, 1.0);
      expected.pixels.push_back(static_cast<uint8_t>(std::lround(255.0 * (1.0 - t))));
      expected.pixels.push_back(0);
      expected.pixels.push_back(static_cast<uint8_t>(std::lround(255.0 * t)));
      expected.pixels.push_back(255);
    }
  }
  editor::tests::CompareBitmapToBitmap(actual, expected, "radial_containing_start_circle_formula",
                                       editor::tests::PixelmatchIdentityParams());
}

// The circles that cover a point are nested when the start circle contains the end circle, so each
// point lies on exactly one circle of non-negative radius. Swapping the two circles and mirroring
// the stops (t -> 1 - t) therefore yields the same image through the well-established case where
// the start circle lies inside the end circle. Hard stops keep the image piecewise constant, and
// every color boundary (integer or half-integer t) is a circle with an integer center and radius,
// at least 0.5 in squared distance from any pixel center, so the comparison is exact.
TEST_F(RendererRegressionTests, RadialContainingStartCircleMatchesSwappedCircles) {
  constexpr std::string_view kStops =
      R"svg(<stop stop-color="red"/><stop offset="0.5" stop-color="red"/>)svg"
      R"svg(<stop offset="0.5" stop-color="blue"/><stop offset="1" stop-color="blue"/>)svg";
  constexpr std::string_view kMirroredStops =
      R"svg(<stop stop-color="blue"/><stop offset="0.5" stop-color="blue"/>)svg"
      R"svg(<stop offset="0.5" stop-color="red"/><stop offset="1" stop-color="red"/>)svg";
  // Start circle radius 24 at x = startX, end circle radius 8 at x = 32.
  for (double startX : {32.0, 36.0}) {
    for (std::string_view spreadMethod : {"pad", "reflect", "repeat"}) {
      SCOPED_TRACE(testing::Message() << "startX=" << startX << " spreadMethod=" << spreadMethod);
      const auto swapped = RenderUserSpaceRadial(32, 8, startX, 24, spreadMethod, kMirroredStops);
      AssertVisibleFixture(swapped, "radial_swapped_circles_visible");
      editor::tests::CompareBitmapToBitmap(
          RenderUserSpaceRadial(startX, 24, 32, 8, spreadMethod, kStops), swapped,
          "radial_containing_start_circle", editor::tests::PixelmatchIdentityParams());
    }
  }
}

// Pins current behavior, not a settled rule. The SVG 2 note and the canvas rule paint nothing for
// identical circles, but svgwg issue 648 and the WPT test radialgradient-fully-overlapping.svg
// expect the gradient drawn. Change this test together with the resvg fr=0.5 row once that is
// decided.
TEST_F(RendererRegressionTests, RadialCoincidentCirclesCurrentlyPaintNothing) {
  const auto expected =
      RenderReferenceContract(R"svg(<rect x="1" y="1" width="3" height="3" fill="lime"/>)svg");
  AssertVisibleFixture(expected, "radial_coincident_sibling_visible");
  editor::tests::CompareBitmapToBitmap(RenderReferenceRadial(R"(fr="0.5")"), expected,
                                       "radial_coincident_circles_no_paint",
                                       editor::tests::PixelmatchIdentityParams());
}

// Concentric circles whose radii differ by 2^-13 are coincident at tiny-skia's 2^-12 tolerance for
// concentric radii, so both backends must drop the draw alike. A radius difference of 0.5 is the
// visible control.
TEST_F(RendererRegressionTests, RadialNearlyCoincidentConcentricCirclesPaintNothingOnEveryBackend) {
  constexpr std::string_view kStops =
      R"svg(<stop stop-color="red"/><stop offset="1" stop-color="blue"/>)svg";
  AssertVisibleFixture(RenderUserSpaceRadial(32, 8, 32, 8.5, "pad", kStops),
                       "radial_concentric_control_visible");
  const auto actual = RenderUserSpaceRadial(32, 8, 32, 8.0 + 1.0 / 8192.0, "pad", kStops);
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  RendererBitmap transparent = actual;
  std::fill(transparent.pixels.begin(), transparent.pixels.end(), 0);
  editor::tests::CompareBitmapToBitmap(actual, transparent, "radial_nearly_coincident_no_paint",
                                       editor::tests::PixelmatchIdentityParams());
}

// A zero focal radius is an ordinary radial gradient however small the end circle is: tiny-skia
// treats a start radius within 2^-15 as a plain radial gradient, never as coincident circles. With
// end radii of 2^-13 and 2^-11, every pixel center lies outside the end circle, so pad fills the
// rect with the last stop.
TEST_F(RendererRegressionTests, RadialTinyEndCircleWithZeroFocalRadiusPadsToLastStop) {
  const auto expected =
      RenderReferenceContract(R"svg(<rect width="64" height="64" fill="blue"/>)svg");
  AssertVisibleFixture(expected, "radial_tiny_end_circle_expected_visible");
  for (double radius : {1.0 / 8192.0, 1.0 / 2048.0}) {
    SCOPED_TRACE(testing::Message() << "r=" << radius);
    editor::tests::CompareBitmapToBitmap(
        RenderUserSpaceRadial(
            32, 0, 32, radius, "pad",
            R"svg(<stop stop-color="red"/><stop offset="1" stop-color="blue"/>)svg"),
        expected, "radial_tiny_end_circle_last_stop", editor::tests::PixelmatchIdentityParams());
  }
}

// Internal tangency: the start circle (40, 32, 24) touches the end circle (32, 32, 16) at (16, 32).
// Every canvas circle passes through that point, so they cover only the half-plane x > 16; the
// canvas rule leaves x < 16 unpainted. Each point is on exactly one circle, so the swapped circles
// with mirrored stops give the same image (see RadialContainingStartCircleMatchesSwappedCircles).
TEST_F(RendererRegressionTests, RadialInternallyTangentCirclesPaintOneHalfPlane) {
  const auto ramp = RenderUserSpaceRadial(
      40, 24, 32, 16, "pad",
      R"svg(<stop stop-color="red"/><stop offset="1" stop-color="blue"/>)svg");
  EXPECT_THAT(PixelAt(ramp, 8, 32), testing::ElementsAre(0, 0, 0, 0));
  EXPECT_THAT(PixelAt(ramp, 2, 60), testing::ElementsAre(0, 0, 0, 0));
  // Inside the end circle, t = 1.97 pads to the last stop.
  EXPECT_THAT(PixelAt(ramp, 32, 32), testing::ElementsAre(0, 0, 255, 255));
  // Outside the start circle on the painted side, t = -0.77 pads to the first stop.
  EXPECT_THAT(PixelAt(ramp, 60, 5), testing::ElementsAre(255, 0, 0, 255));

  constexpr std::string_view kStops =
      R"svg(<stop stop-color="red"/><stop offset="0.5" stop-color="red"/>)svg"
      R"svg(<stop offset="0.5" stop-color="blue"/><stop offset="1" stop-color="blue"/>)svg";
  constexpr std::string_view kMirroredStops =
      R"svg(<stop stop-color="blue"/><stop offset="0.5" stop-color="blue"/>)svg"
      R"svg(<stop offset="0.5" stop-color="red"/><stop offset="1" stop-color="red"/>)svg";
  // Pad only: with reflect or repeat, the color bands crowd together near the tangent point.
  const auto swapped = RenderUserSpaceRadial(32, 16, 40, 24, "pad", kMirroredStops);
  AssertVisibleFixture(swapped, "radial_tangent_swapped_visible");
  editor::tests::CompareBitmapToBitmap(RenderUserSpaceRadial(40, 24, 32, 16, "pad", kStops),
                                       swapped, "radial_internally_tangent",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, ReferenceContractSingularRadialTransformDoesNotPaint) {
  const auto expected =
      RenderReferenceContract(R"svg(<rect x="1" y="1" width="3" height="3" fill="lime"/>)svg");
  ExpectBitmapsIdentical(RenderReferenceRadial(R"svg(gradientTransform="matrix(0 0 0 0 0 0)")svg"),
                         expected, "singular_radial_no_paint");
  ExpectBitmapsDiffer(RenderReferenceRadial(""), expected, "ordinary_radial_control");
}

TEST_F(RendererRegressionTests, ReferenceContractInvalidGradientUnitsUseInitialValue) {
  const auto expected = RenderReferenceRadial(R"(gradientUnits="objectBoundingBox")");
  ExpectVisibleBitmap(expected, "radial_default_units_visible");
  ExpectBitmapsIdentical(RenderReferenceRadial(R"(gradientUnits="invalid")"), expected,
                         "invalid_gradient_units_default");
}

TEST_F(RendererRegressionTests, ReferenceContractSpaceSeparatedRgbMatchesHex) {
  const auto actual = RenderReferenceContract(
      R"svg(<rect x="8" y="8" width="48" height="48" fill="rgb(17 133 49)"/>)svg");
  const auto expected =
      RenderReferenceContract(R"svg(<rect x="8" y="8" width="48" height="48" fill="#118531"/>)svg");
  ExpectVisibleBitmap(actual, "space_rgb_visible");
  ExpectBitmapsIdentical(actual, expected, "space_rgb_hex_identity");
}

TEST_F(RendererRegressionTests, ReferenceContractObsoleteIccPaintRejectsWholeDeclaration) {
  const auto actual = RenderReferenceContract(R"svg(
    <linearGradient id="g"><stop stop-color="red"/><stop offset="1" stop-color="blue"/>
    </linearGradient><g fill="lime"><rect x="8" y="8" width="48" height="48"
      style="fill: url(#g) red icc-color(profile, 0.2, 0.4, 0.1)"/></g>)svg");
  const auto expected =
      RenderReferenceContract(R"svg(<rect x="8" y="8" width="48" height="48" fill="lime"/>)svg");
  ExpectVisibleBitmap(actual, "obsolete_icc_inherited_visible");
  ExpectBitmapsIdentical(actual, expected, "obsolete_icc_declaration_rejected");
}

// SVG 2 has no `font` presentation attribute, so the attribute leaves the cascade unchanged.
TEST_F(RendererRegressionTests, ReferenceContractFontAttributeIsIgnored) {
  SVGDocument attribute = instantiateSubtree(R"svg(
    <text x="4" y="38" font-family="Noto Sans" font="bold italic 28px Noto Sans">Ab</text>)svg",
                                             {}, Vector2i(64, 64));
  SVGDocument plain = instantiateSubtree(R"svg(
    <text x="4" y="38" font-family="Noto Sans">Ab</text>)svg",
                                         {}, Vector2i(64, 64));
  RegisterFontsFromDirectoryForTesting(attribute, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(plain, ResvgResourceRoot() / "fonts");
  const auto actual = RenderDocumentWithBackend(attribute, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "font_attribute_visible");
  editor::tests::CompareBitmapToBitmap(
      actual, RenderDocumentWithBackend(plain, ActiveRendererBackend()), "font_attribute_ignored",
      editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FontVariationSettingsExplicitOverridesRegisteredProperties) {
  if (!IsTextBuiltIn()) {
    GTEST_SKIP() << "Requires built-in text support";
  }
  const auto render = [](std::string_view attributes) {
    SVGDocument document = instantiateSubtree(
        std::string(R"svg(<text x="100" y="56" text-anchor="middle" font-family="Roboto Flex"
                                font-size="40" )svg") +
            std::string(attributes) + R"svg(>Thin</text>)svg",
        {}, Vector2i(200, 80));
    RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts" / "case-scoped" /
                                                       "text" / "font-variation-settings");
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  const RendererBitmap actual = render(
      R"svg(font-weight="700" font-stretch="condensed" font-style="oblique"
            style="font-variation-settings: 'wght' 100, 'wdth' 100, 'slnt' 0")svg");
  const RendererBitmap expected = render(R"svg(style="font-variation-settings: 'wght' 100")svg");
  ExpectVisibleBitmap(actual, "font_variation_settings_explicit_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected,
                                       "font_variation_settings_explicit_overrides_registered",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FontVariationSettingsWidthAndOpticalSizingApplyToRenderedInk) {
  if (!IsTextBuiltIn()) {
    GTEST_SKIP() << "Requires built-in text support";
  }
  const auto makeDocument = [](std::string_view style, std::string_view word) {
    SVGDocument document = instantiateSubtree(
        std::string(R"svg(<text x="20" y="64" font-family="Roboto Flex" font-size="48"
                                style=")svg") +
            std::string(style) + R"svg(">)svg" + std::string(word) + "</text>",
        {}, Vector2i(240, 96));
    RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts" / "case-scoped" /
                                                       "text" / "font-variation-settings");
    return document;
  };
  const auto render = [&](std::string_view style, std::string_view word) {
    SVGDocument document = makeDocument(style, word);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  const auto textLength = [&](std::string_view style) {
    SVGDocument document = makeDocument(style, "Wide");
    return document.querySelector("text")->cast<SVGTextElement>().getComputedTextLength();
  };

  constexpr std::string_view kNarrow = "font-variation-settings: 'wdth' 25";
  constexpr std::string_view kWide = "font-variation-settings: 'wdth' 151";
  EXPECT_THAT(textLength(kNarrow), testing::Gt(20.0));
  EXPECT_THAT(textLength(kWide), testing::Gt(textLength(kNarrow) + 40.0));
  // One letter at a fixed start only changes when its outline does.
  ExpectBitmapsDiffer(render(kNarrow, "W"), render(kWide, "W"),
                      "font_variation_settings_width_changes_glyphs");

  const RendererBitmap autoOptical = render("font-optical-sizing: auto", "Display");
  const RendererBitmap explicitOptical =
      render("font-optical-sizing: none; font-variation-settings: 'opsz' 48", "Display");
  editor::tests::CompareBitmapToBitmap(autoOptical, explicitOptical,
                                       "font_optical_sizing_auto_matches_used_size",
                                       editor::tests::PixelmatchIdentityParams());
}

// SVG 2 keeps glyph-orientation-vertical="0" as an alias of text-orientation: upright. Latin
// letters in vertical text are otherwise set sideways, so that control must differ.
TEST_F(RendererRegressionTests, GlyphOrientationVerticalZeroDrawsUprightGlyphs) {
  const auto render = [](std::string_view orientation) {
    SVGDocument document = instantiateSubtree(
        std::string(R"svg(<text x="32" y="4" font-family="Noto Sans" font-size="20"
                                writing-mode="vertical-rl" )svg") +
            std::string(orientation) + R"svg(>Ab</text>)svg",
        {}, Vector2i(64, 64));
    RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  const auto alias = render(R"svg(glyph-orientation-vertical="0")svg");
  AssertVisibleFixture(alias, "glyph_orientation_vertical_zero_visible");
  editor::tests::CompareBitmapToBitmap(alias, render(R"svg(text-orientation="upright")svg"),
                                       "glyph_orientation_vertical_zero_upright",
                                       editor::tests::PixelmatchIdentityParams());

  // An empty or unreadable render leaves the count at -1, so it cannot pass as a difference.
  const auto sideways = render("");
  int sidewaysMismatchedPixels = -1;
  testing::TestPartResultArray sidewaysDifferences;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD,
        &sidewaysDifferences);
    editor::tests::CompareBitmapToBitmap(
        alias, sideways, "glyph_orientation_vertical_zero_not_sideways",
        editor::tests::PixelmatchIdentityParams(), &sidewaysMismatchedPixels);
  }
  std::ostringstream captured;
  for (int i = 0; i < sidewaysDifferences.size(); ++i) {
    captured << "\n" << sidewaysDifferences.GetTestPartResult(i).message();
  }
  EXPECT_THAT(sidewaysMismatchedPixels, testing::Gt(0))
      << "The alias must not draw like the default sideways Latin" << captured.str();
}

TEST_F(RendererRegressionTests, ReferenceContractStyleFontShorthandMatchesLonghands) {
  SVGDocument shorthand = instantiateSubtree(R"svg(
    <text x="4" y="38" style="font: bold italic 28px Noto Sans">Ab</text>)svg",
                                             {}, Vector2i(64, 64));
  SVGDocument expanded = instantiateSubtree(R"svg(
    <text x="4" y="38" font-style="italic" font-weight="bold" font-size="28"
          font-family="Noto Sans">Ab</text>)svg",
                                            {}, Vector2i(64, 64));
  RegisterFontsFromDirectoryForTesting(shorthand, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(expanded, ResvgResourceRoot() / "fonts");
  const auto actual = RenderDocumentWithBackend(shorthand, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "style_font_shorthand_visible");
  editor::tests::CompareBitmapToBitmap(
      actual, RenderDocumentWithBackend(expanded, ActiveRendererBackend()),
      "style_font_shorthand_longhands", editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, ReferenceContractUnsizedRootUsesCallerCanvasWithoutContentFit) {
  SVGDocument document = ParseSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect x="8" y="8" width="16" height="16" fill="lime"/></svg>)svg");
  EXPECT_EQ(document.canvasSize(), Vector2i(512, 512));
  document.setCanvasSize(64, 64);
  const auto actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
  const auto expected =
      RenderReferenceContract(R"svg(<rect x="8" y="8" width="16" height="16" fill="lime"/>)svg");
  ASSERT_EQ(actual.dimensions, Vector2i(64, 64));
  ExpectVisibleBitmap(actual, "unsized_root_visible");
  ExpectBitmapsIdentical(actual, expected, "unsized_root_caller_canvas");
  EXPECT_THAT(PixelAt(actual, 12, 12), testing::ElementsAre(0, 255, 0, 255));
  EXPECT_EQ(PixelAt(actual, 32, 32)[3], 0);
}

TEST_F(RendererRegressionTests, ReferenceContractUnlistedJoinsAreIgnored) {
  // The corner's miter ratio is about 2.6, so the initial miter join falls back to a bevel.
  const auto render = [](std::string_view groupAttributes, std::string_view pathAttributes) {
    return RenderReferenceContract(std::string("<g ") + std::string(groupAttributes) +
                                   R"svg(><path d="M12 52 Q12 8 48 12 Q24 32 36 52"
      fill="none" stroke="green" stroke-width="5" stroke-miterlimit="2" )svg" +
                                   std::string(pathAttributes) + "/></g>");
  };
  const RendererBitmap round = render(R"(stroke-linejoin="round")", "");
  const RendererBitmap initial = render("", "");
  ExpectVisibleBitmap(round, "unlisted_join_round_visible");
  ExpectVisibleBitmap(initial, "unlisted_join_initial_visible");

  for (const std::string join : {"arcs", "miter-clip"}) {
    SCOPED_TRACE(join);
    const std::string declaration = "stroke-linejoin: " + join;
    editor::tests::CompareBitmapToBitmap(
        render("", "style=\"stroke-linejoin: round; " + declaration + "\""), round,
        "unlisted_join_keeps_earlier_declaration_" + join,
        editor::tests::PixelmatchIdentityParams());
    editor::tests::CompareBitmapToBitmap(
        render(R"(stroke-linejoin="round")", "style=\"" + declaration + "\""), round,
        "unlisted_join_inherits_" + join, editor::tests::PixelmatchIdentityParams());
    editor::tests::CompareBitmapToBitmap(render("", "style=\"" + declaration + "\""), initial,
                                         "unlisted_join_uses_initial_miter_" + join,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

RendererBitmap RenderCssFilterContract(std::string_view filter, bool style = false) {
  const std::string attribute = style ? "style=\"filter: " : "filter=\"";
  SVGDocument document = instantiateSubtree(
      std::string(R"svg(<rect x="12" y="12" width="20" height="20" fill="seagreen"
                           color="blue" font-size="16" )svg") +
          attribute + std::string(filter) + R"svg("/>)svg",
      {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

TEST_F(RendererRegressionTests, CssFilterContractInvalidShadowStyleRejectsWholeChain) {
  const auto expected = RenderCssFilterContract("none");
  ExpectVisibleBitmap(expected, "invalid_shadow_plain_visible");
  for (std::string_view filter :
       {"invert(1) drop-shadow(4 5)", "invert(1) drop-shadow(4px 5px -2px)"}) {
    SCOPED_TRACE(filter);
    ExpectBitmapsIdentical(RenderCssFilterContract(filter, true), expected,
                           "invalid_shadow_style_ignored");
  }
  ExpectBitmapsIdentical(RenderCssFilterContract("drop-shadow(4 5 -2)"), expected,
                         "negative_shadow_presentation_ignored");
}

TEST_F(RendererRegressionTests, FeTileUnderRotationTilesFilterSpaceSubregion) {
  // Tile a 20x20 filter-space cell containing a 10x10 seagreen square across an 80x80 filter
  // region under rotate(30), and compare against the exact same 4x4 grid of rotated squares.
  SVGDocument actualDocument = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="160" height="160">
      <rect width="160" height="160" fill="#ffffff"/>
      <defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="80" height="80">
          <feFlood flood-color="#2e8b57" x="0" y="0" width="10" height="10" result="sq"/>
          <feComposite in="sq" in2="sq" operator="over" x="0" y="0" width="20" height="20"
                       result="cell"/>
          <feTile in="cell"/>
        </filter>
      </defs>
      <rect x="0" y="0" width="80" height="80" transform="translate(60, 10) rotate(30)"
            filter="url(#f)"/>
    </svg>
  )svg");

  std::string explicitRects;
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      explicitRects += "<rect x='" + std::to_string(col * 20) + "' y='" + std::to_string(row * 20) +
                       "' width='10' height='10' fill='#2e8b57'/>";
    }
  }
  SVGDocument expectedDocument = ParseSvg(
      "<svg xmlns='http://www.w3.org/2000/svg' width='160' height='160'>"
      "<rect width='160' height='160' fill='#ffffff'/>"
      "<g transform='translate(60, 10) rotate(30)'>" +
      explicitRects + "</g></svg>");

  const RendererBitmap actual = RenderDocumentWithBackend(actualDocument, ActiveRendererBackend());
  const RendererBitmap expected =
      RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
  ASSERT_EQ(actual.dimensions, Vector2i(160, 160));
  ASSERT_EQ(expected.dimensions, Vector2i(160, 160));

  // Verify every tiled square center is seagreen and every empty quadrant center is white.
  const Transform2d deviceFromFilter =
      Transform2d::Rotate(30.0 * MathConstants<double>::kDegToRad) * Transform2d::Translate(60, 10);
  auto checkFilterPoint = [&](Vector2d filterPt, uint8_t r, uint8_t g, uint8_t b,
                              const char* label) {
    const Vector2d dev = deviceFromFilter.transformPosition(filterPt);
    const int px = static_cast<int>(std::floor(dev.x));
    const int py = static_cast<int>(std::floor(dev.y));
    ASSERT_GE(px, 0);
    ASSERT_LT(px, actual.dimensions.x);
    ASSERT_GE(py, 0);
    ASSERT_LT(py, actual.dimensions.y);
    EXPECT_THAT(PixelAt(actual, px, py), testing::ElementsAre(r, g, b, 255)) << label;
  };
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      checkFilterPoint(Vector2d(col * 20 + 5.0, row * 20 + 5.0), 0x2e, 0x8b, 0x57, "filled tile");
      checkFilterPoint(Vector2d(col * 20 + 15.0, row * 20 + 15.0), 0xff, 0xff, 0xff, "empty gap");
    }
  }

  // Full-image comparison against the explicitly drawn grid. Perimeter pixels differ along the
  // rotated edges because feFlood is hard-clipped by pixel-center subregion testing while the
  // reference <rect> elements are antialiased.
  editor::tests::CompareBitmapToBitmap(actual, expected, "fe_tile_rotate30_grid",
                                       {.threshold = 0.2f, .maxMismatchedPixels = 250});

  // Direct CPU-vs-Geode parity check: both backends implement the same transformed tile math.
  const RendererBitmap cpuBitmap =
      RenderDocumentWithBackend(actualDocument, RendererBackend::TinySkia);
  editor::tests::CompareBitmapToBitmap(actual, cpuBitmap, "fe_tile_rotate30_cpu_geode_parity",
                                       {.threshold = 0.05f, .maxMismatchedPixels = 20});
}

TEST_F(RendererRegressionTests, FeTileUnderSkewAndRotationTilesFilterSpaceSubregion) {
  // Combine skewX(30) rotate(30) with feFlood -> feOffset -> feTile so feOffset inherits the
  // user-space subregion of feFlood and feTile repeats the transformed 20x20 cell.
  SVGDocument actualDocument = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <rect width="200" height="200" fill="#ffffff"/>
      <defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="80" height="80">
          <feFlood flood-color="#2e8b57" x="0" y="0" width="20" height="20"/>
          <feOffset dx="10" dy="10"/>
          <feTile/>
        </filter>
      </defs>
      <rect x="0" y="0" width="80" height="80"
            transform="translate(50, 20) skewX(30) rotate(30)" filter="url(#f)"/>
    </svg>
  )svg");

  std::string explicitRects;
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      explicitRects += "<rect x='" + std::to_string(col * 20 + 10) + "' y='" +
                       std::to_string(row * 20 + 10) + "' width='10' height='10' fill='#2e8b57'/>";
    }
  }
  SVGDocument expectedDocument = ParseSvg(
      "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='200'>"
      "<rect width='200' height='200' fill='#ffffff'/>"
      "<g transform='translate(50, 20) skewX(30) rotate(30)'>" +
      explicitRects + "</g></svg>");

  const RendererBitmap actual = RenderDocumentWithBackend(actualDocument, ActiveRendererBackend());
  const RendererBitmap expected =
      RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
  ASSERT_EQ(actual.dimensions, Vector2i(200, 200));
  ASSERT_EQ(expected.dimensions, Vector2i(200, 200));

  const Transform2d deviceFromFilter =
      Transform2d::Rotate(30.0 * MathConstants<double>::kDegToRad) *
      Transform2d::SkewX(30.0 * MathConstants<double>::kDegToRad) * Transform2d::Translate(50, 20);
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      const Vector2d filledDev =
          deviceFromFilter.transformPosition(Vector2d(col * 20 + 15.0, row * 20 + 15.0));
      const int fx = static_cast<int>(std::floor(filledDev.x));
      const int fy = static_cast<int>(std::floor(filledDev.y));
      ASSERT_GE(fx, 0);
      ASSERT_LT(fx, actual.dimensions.x);
      ASSERT_GE(fy, 0);
      ASSERT_LT(fy, actual.dimensions.y);
      EXPECT_THAT(PixelAt(actual, fx, fy), testing::ElementsAre(0x2e, 0x8b, 0x57, 255))
          << "Filled tile (" << col << ", " << row << ")";

      const Vector2d emptyDev =
          deviceFromFilter.transformPosition(Vector2d(col * 20 + 5.0, row * 20 + 5.0));
      const int ex = static_cast<int>(std::floor(emptyDev.x));
      const int ey = static_cast<int>(std::floor(emptyDev.y));
      ASSERT_GE(ex, 0);
      ASSERT_LT(ex, actual.dimensions.x);
      ASSERT_GE(ey, 0);
      ASSERT_LT(ey, actual.dimensions.y);
      EXPECT_THAT(PixelAt(actual, ex, ey), testing::ElementsAre(0xff, 0xff, 0xff, 255))
          << "Empty gap (" << col << ", " << row << ")";
    }
  }

  // Perimeter pixels differ along the sheared/rotated edges because feFlood is hard-clipped by
  // pixel-center subregion testing while the reference <rect> elements are antialiased.
  editor::tests::CompareBitmapToBitmap(actual, expected, "fe_tile_skew30_rotate30_grid",
                                       {.threshold = 0.2f, .maxMismatchedPixels = 300});

  const RendererBitmap cpuBitmap =
      RenderDocumentWithBackend(actualDocument, RendererBackend::TinySkia);
  editor::tests::CompareBitmapToBitmap(actual, cpuBitmap,
                                       "fe_tile_skew30_rotate30_cpu_geode_parity",
                                       {.threshold = 0.05f, .maxMismatchedPixels = 20});
}

TEST_F(RendererRegressionTests, FeTileUnderRotationWithNonZeroOriginAndReflection) {
  // Non-zero tile subregion origin (15, 25) under reflection + rotation (scale(-1, 1) rotate(30)).
  SVGDocument actualDocument = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="160" height="160">
      <rect width="160" height="160" fill="#ffffff"/>
      <defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="15" y="25" width="60" height="60">
          <feFlood flood-color="#2e8b57" x="15" y="25" width="10" height="10" result="sq"/>
          <feComposite in="sq" in2="sq" operator="over" x="15" y="25" width="20" height="20"
                       result="cell"/>
          <feTile in="cell"/>
        </filter>
      </defs>
      <rect x="15" y="25" width="60" height="60"
            transform="translate(120, 10) scale(-1, 1) rotate(30)" filter="url(#f)"/>
    </svg>
  )svg");

  const RendererBitmap actual = RenderDocumentWithBackend(actualDocument, ActiveRendererBackend());
  ASSERT_EQ(actual.dimensions, Vector2i(160, 160));

  const Transform2d deviceFromFilter =
      Transform2d::Rotate(30.0 * MathConstants<double>::kDegToRad) * Transform2d::Scale(-1.0, 1.0) *
      Transform2d::Translate(120, 10);
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 3; ++col) {
      const Vector2d filledDev = deviceFromFilter.transformPosition(
          Vector2d(15.0 + col * 20 + 5.0, 25.0 + row * 20 + 5.0));
      const int fx = static_cast<int>(std::floor(filledDev.x));
      const int fy = static_cast<int>(std::floor(filledDev.y));
      ASSERT_GE(fx, 0);
      ASSERT_LT(fx, actual.dimensions.x);
      ASSERT_GE(fy, 0);
      ASSERT_LT(fy, actual.dimensions.y);
      EXPECT_THAT(PixelAt(actual, fx, fy), testing::ElementsAre(0x2e, 0x8b, 0x57, 255))
          << "Filled reflected tile (" << col << ", " << row << ")";

      const Vector2d emptyDev = deviceFromFilter.transformPosition(
          Vector2d(15.0 + col * 20 + 15.0, 25.0 + row * 20 + 15.0));
      const int ex = static_cast<int>(std::floor(emptyDev.x));
      const int ey = static_cast<int>(std::floor(emptyDev.y));
      ASSERT_GE(ex, 0);
      ASSERT_LT(ex, actual.dimensions.x);
      ASSERT_GE(ey, 0);
      ASSERT_LT(ey, actual.dimensions.y);
      EXPECT_THAT(PixelAt(actual, ex, ey), testing::ElementsAre(0xff, 0xff, 0xff, 255))
          << "Empty reflected gap (" << col << ", " << row << ")";
    }
  }

  const RendererBitmap cpuBitmap =
      RenderDocumentWithBackend(actualDocument, RendererBackend::TinySkia);
  editor::tests::CompareBitmapToBitmap(actual, cpuBitmap,
                                       "fe_tile_nonzero_origin_reflection_cpu_geode_parity",
                                       {.threshold = 0.05f, .maxMismatchedPixels = 20});
}

TEST_F(RendererRegressionTests,
       FeTileWithDegenerateSubregionOrSingularTransformProducesTransparent) {
  // Zero-width tile subregion under rotation and singular transform must produce transparent
  // output without crashing or exhibiting undefined behavior.
  SVGDocument zeroWidthDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="32">
          <feFlood flood-color="#2e8b57" x="4" y="4" width="0" height="10" result="empty"/>
          <feTile in="empty"/>
        </filter>
      </defs>
      <rect width="32" height="32" transform="rotate(30)" filter="url(#f)"/>
    </svg>
  )svg");
  SVGDocument singularDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="32">
          <feFlood flood-color="#2e8b57" x="0" y="0" width="10" height="10" result="sq"/>
          <feTile in="sq"/>
        </filter>
      </defs>
      <rect width="32" height="32" transform="matrix(1 1 1 1 0 0)" filter="url(#f)"/>
    </svg>
  )svg");

  for (SVGDocument* doc : {&zeroWidthDoc, &singularDoc}) {
    const RendererBitmap bmp = RenderDocumentWithBackend(*doc, ActiveRendererBackend());
    ASSERT_EQ(bmp.dimensions, Vector2i(32, 32));
    for (int y = 0; y < 32; ++y) {
      for (int x = 0; x < 32; ++x) {
        ASSERT_THAT(PixelAt(bmp, x, y), testing::ElementsAre(0, 0, 0, 0));
      }
    }
  }
}

TEST_F(RendererRegressionTests, CssFilterContractShadowUnitsColorsAndDefaultMatch) {
  const auto expected = RenderCssFilterContract("drop-shadow(blue 12px 6px 3px)", true);
  ExpectBitmapsDiffer(expected, RenderCssFilterContract("none"), "shadow_visible_control");
  for (std::string_view filter :
       {"drop-shadow(blue 12 6 3)", "drop-shadow(12px 6px 3px blue)", "drop-shadow(12px 6px 3px)",
        "drop-shadow(blue 0.75em 0.375em 0.1875em)",
        "drop-shadow(blue 3.175mm 1.5875mm 0.79375mm)"}) {
    SCOPED_TRACE(filter);
    ExpectBitmapsIdentical(RenderCssFilterContract(filter), expected, "shadow_units_colors");
  }
}

TEST_F(RendererRegressionTests, CssFilterContractEmShadowUsesComputedNondefaultFontSize) {
  SVGDocument document = instantiateSubtree(R"svg(
    <rect x="12" y="12" width="20" height="20" fill="seagreen" font-size="64"
          filter="drop-shadow(blue 0.1875em 0.09375em 0.046875em)"/>)svg",
                                            {}, Vector2i(64, 64));
  ExpectBitmapsIdentical(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                         RenderCssFilterContract("drop-shadow(blue 12px 6px 3px)"),
                         "shadow_nondefault_font_size_units");
}

TEST_F(RendererRegressionTests, CssFilterContractShadowColorAlphaIsAppliedOnce) {
  const auto actual = RenderCssFilterContract("drop-shadow(rgba(0,0,255,0.5) 28px 0 0)", true);
  SVGDocument expectedDocument = instantiateSubtree(R"svg(
    <rect x="40" y="12" width="20" height="20" fill="rgba(0,0,255,0.5)"/>
    <rect x="12" y="12" width="20" height="20" fill="seagreen"/>)svg",
                                                    {}, Vector2i(64, 64));
  const auto expected = RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "translucent_shadow_visible");
  ExpectBitmapsIdentical(actual, expected, "shadow_color_alpha_once");
}

// Every identity form of feColorMatrix passes its input through unchanged, so the dark tones that
// a linearRGB round trip held in eight bits would collapse onto a few levels (sRGB 0, 13, 22,
// 28...) survive. The gradient spans those tones and a translucent edge, so the comparison sees
// both.
TEST_F(RendererRegressionTests, IdentityColorMatrixLeavesLinearRgbInputUnchanged) {
  constexpr std::string_view kGradient = R"svg(
    <linearGradient id="g"><stop offset="0" stop-color="#cc00cc"/>
      <stop offset=".5" stop-color="#400000"/><stop offset=".7" stop-color="black"/>
      <stop offset="1" stop-color="#0a0a3c" stop-opacity=".5"/></linearGradient>)svg";
  const auto render = [&](std::string_view primitive) {
    SVGDocument document = instantiateSubtree(
        std::string(kGradient) + R"svg(<filter id="f">)svg" + std::string(primitive) +
            R"svg(</filter><rect x="4" y="4" width="56.5" height="40" fill="url(#g)")svg" +
            (primitive.empty() ? std::string("/>") : std::string(R"svg( filter="url(#f)"/>)svg")),
        {}, Vector2i(64, 64));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  const auto unfiltered = render("");
  ExpectVisibleBitmap(unfiltered, "identity_color_matrix_source_visible");
  for (std::string_view primitive :
       {R"svg(<feColorMatrix/>)svg", R"svg(<feColorMatrix type="matrix" values=""/>)svg",
        R"svg(<feColorMatrix values="1 0 0 0 0 0 1 0 0 0 0 0 1 0 0 0 0 0 1 0"/>)svg",
        // A list with other than 20 values is invalid, so the matrix keeps its identity default.
        R"svg(<feColorMatrix values="2 0 0 0 0 0 2 0 0 0 0 0 2 0 0"/>)svg",
        R"svg(<feColorMatrix values="2 0 0 0 0 0 2 0 0 0 0 0 2 0 0 0 0 0 2 0 0 0 0 0 0"/>)svg",
        R"svg(<feColorMatrix type="saturate"/>)svg",
        R"svg(<feColorMatrix type="hueRotate"/>)svg"}) {
    SCOPED_TRACE(primitive);
    editor::tests::CompareBitmapToBitmap(render(primitive), unfiltered, "identity_color_matrix",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// feDisplacementMap's scale is in user units. A uniform red map (R = 1, G = 0) with scale 40
// samples the source 20 user units right and 20 up, so the rect at (50, 50) is drawn at (30, 70):
// the same pixels as an unfiltered rect there, at 1.5x and 3x viewBox scales (30 and 60 device
// pixels of displacement).
TEST_F(RendererRegressionTests, DisplacementMapScaleFollowsTheDeviceScale) {
  // The CPU renderer is checked explicitly as well, since it is the one that drew the source too
  // close before this was fixed.
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const int canvas : {300, 600}) {
      SCOPED_TRACE(testing::Message() << RendererBackendName(backend) << " " << canvas);
      const auto render = [&](std::string_view content) {
        SVGDocument document = ParseSvg(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width=")svg" +
            std::to_string(canvas) + R"svg(" height=")svg" + std::to_string(canvas) +
            R"svg(">)svg" + std::string(content) + "</svg>");
        document.setCanvasSize(canvas, canvas);
        return RenderDocumentWithBackend(document, backend);
      };
      const RendererBitmap moved =
          render(R"svg(<rect x="30" y="70" width="100" height="100" fill="seagreen"/>)svg");
      AssertVisibleFixture(moved, "displacement_expected_visible");
      {
        int unmovedPixels = -1;
        testing::TestPartResultArray differences;
        {
          testing::ScopedFakeTestPartResultReporter capture(
              testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD,
              &differences);
          editor::tests::CompareBitmapToBitmap(
              render(R"svg(<rect x="50" y="50" width="100" height="100" fill="seagreen"/>)svg"),
              moved, "displacement_premise", editor::tests::PixelmatchIdentityParams(),
              &unmovedPixels);
        }
        ASSERT_THAT(unmovedPixels, testing::Gt(0)) << "the displacement must move the rect";
      }
      for (std::string_view opacity : {"1", "0.5"}) {
        SCOPED_TRACE(opacity);
        editor::tests::CompareBitmapToBitmap(
            render(
                R"svg(<filter id="f" x="-0.5" y="-0.5" width="2" height="2")svg"
                R"svg( color-interpolation-filters="sRGB"><feFlood flood-color="red" flood-opacity=")svg" +
                std::string(opacity) +
                R"svg(" result="map"/><feDisplacementMap in="SourceGraphic" in2="map" scale="40")svg"
                R"svg( xChannelSelector="R" yChannelSelector="G"/></filter>)svg"
                R"svg(<rect x="50" y="50" width="100" height="100" fill="seagreen" filter="url(#f)"/>)svg"),
            moved, "displacement_matches_moved_rect", editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

TEST_F(RendererRegressionTests, DisplacementMapFollowsAnisotropicScaleAndRotation) {
  struct Case {
    std::string_view name;
    std::string_view filterAttrs;
    std::string_view displacementScale;
    std::string_view offsetAttrs;
    std::string_view body;
  };
  const std::array<Case, 4> cases = {{
      {
          "anisotropic_scale_4_1",
          R"svg(x="-1" y="-1" width="3" height="3")svg",
          "8",
          R"svg(dx="-4" dy="4")svg",
          R"svg(<g transform="scale(4 1)"><rect x="6" y="20" width="8" height="8" fill="seagreen" filter="url(#f)"/></g>)svg",
      },
      {
          "rotate_90",
          R"svg(x="-1" y="-1" width="3" height="3")svg",
          "8",
          R"svg(dx="-4" dy="4")svg",
          R"svg(<g transform="rotate(90 32 32)"><rect x="20" y="20" width="12" height="12" fill="seagreen" filter="url(#f)"/></g>)svg",
      },
      {
          "anisotropic_scale_and_rotate_30",
          R"svg(x="-1" y="-1" width="3" height="3")svg",
          "8",
          R"svg(dx="-4" dy="4")svg",
          R"svg(<g transform="rotate(30 64 32) scale(2 1)"><rect x="24" y="20" width="12" height="12" fill="seagreen" filter="url(#f)"/></g>)svg",
      },
      {
          "obb_anisotropic_bounds",
          R"svg(x="-1" y="-1" width="3" height="3" primitiveUnits="objectBoundingBox")svg",
          "0.5",
          R"svg(dx="-0.25" dy="0.25")svg",
          R"svg(<rect x="32" y="24" width="32" height="16" fill="seagreen" filter="url(#f)"/>)svg",
      },
  }};

  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const Case& testCase : cases) {
      SCOPED_TRACE(testing::Message() << RendererBackendName(backend) << " " << testCase.name);
      const auto render = [&](std::string_view filterPrimitives) {
        SVGDocument document = ParseSvg(
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"128\" height=\"64\">"
            "<filter id=\"f\" " +
            std::string(testCase.filterAttrs) + ">" + std::string(filterPrimitives) + "</filter>" +
            std::string(testCase.body) + "</svg>");
        return RenderDocumentWithBackend(document, backend);
      };

      const RendererBitmap expected =
          render("<feOffset " + std::string(testCase.offsetAttrs) + "/>");
      AssertVisibleFixture(expected,
                           "displacement_anisotropic_expected_" + std::string(testCase.name));
      const RendererBitmap actual = render(
          "<feFlood flood-color=\"red\" result=\"map\"/>"
          "<feDisplacementMap in=\"SourceGraphic\" in2=\"map\" scale=\"" +
          std::string(testCase.displacementScale) +
          "\" xChannelSelector=\"R\" yChannelSelector=\"G\"/>");

      editor::tests::CompareBitmapToBitmap(actual, expected,
                                           "displacement_" + std::string(testCase.name),
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, CssFilterContractColorAmountsMatchIndependentEndpoints) {
  for (const auto& [function, color] : std::array<std::pair<std::string_view, std::string_view>, 7>{
           {{"brightness", "black"},
            {"contrast", "rgb(128 128 128)"},
            {"grayscale", "seagreen"},
            {"invert", "seagreen"},
            {"opacity", "none"},
            {"sepia", "seagreen"},
            {"saturate", "rgb(115 115 115)"}}}) {
    SCOPED_TRACE(function);
    SVGDocument expectedDocument = instantiateSubtree(
        std::string(R"svg(<rect x="12" y="12" width="20" height="20" fill=")svg") +
            std::string(color) + R"svg("/>)svg",
        {}, Vector2i(64, 64));
    ExpectBitmapsIdentical(RenderCssFilterContract(std::string(function) + "(0)"),
                           RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend()),
                           "filter_zero_endpoint_" + std::string(function));
  }
}

TEST_F(RendererRegressionTests, CssFilterContractColorAmountSyntaxDefaultsAndInvalidValues) {
  const auto plain = RenderCssFilterContract("none");
  for (std::string_view function :
       {"brightness", "contrast", "grayscale", "invert", "opacity", "saturate", "sepia"}) {
    SCOPED_TRACE(function);
    const auto render = [function](std::string_view value) {
      return RenderCssFilterContract(std::string(function) + "(" + std::string(value) + ")");
    };
    ExpectBitmapsIdentical(render(""), render("1"), "filter_default_" + std::string(function));
    ExpectBitmapsIdentical(render("50%"), render("0.5"), "filter_percent_" + std::string(function));
    ExpectBitmapsIdentical(render("200%"), render("2"), "filter_two_" + std::string(function));
    ExpectBitmapsIdentical(render("-1"), plain, "filter_negative_" + std::string(function));
  }
  for (std::string_view function : {"grayscale", "invert", "opacity", "sepia"}) {
    ExpectBitmapsIdentical(RenderCssFilterContract(std::string(function) + "(2)"),
                           RenderCssFilterContract(std::string(function) + "(1)"),
                           "filter_clamp_" + std::string(function));
  }
}

// Offsets translate the image by their exact device vector: a fractional part leaves the same
// partial edge coverage as the shape drawn at that fractional position. Each case moves by a
// fraction along one axis only, so the shapes have no fractional corners and both backends
// rasterize the expected edges exactly.
TEST_F(RendererRegressionTests, CssFilterContractShadowFractionalOffsetsTranslateBySubpixels) {
  for (const auto& [filter, x, y] :
       std::array<std::tuple<std::string_view, std::string_view, std::string_view>, 2>{{
           {"drop-shadow(blue 12.5px 6px 0)", "24.5", "18"},
           {"drop-shadow(blue 12px 6.25px 0)", "24", "18.25"},
       }}) {
    SCOPED_TRACE(filter);
    SVGDocument expectedDocument = instantiateSubtree(
        std::string(R"svg(<rect x=")svg") + std::string(x) + R"svg(" y=")svg" + std::string(y) +
            R"svg(" width="20" height="20" fill="blue"/>
          <rect x="12" y="12" width="20" height="20" fill="seagreen"/>)svg",
        {}, Vector2i(64, 64));
    editor::tests::CompareBitmapToBitmap(
        RenderCssFilterContract(filter, true),
        RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend()),
        "shadow_subpixel_offset_contract", editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, FilterFractionalOffsetsTranslateBySubpixels) {
  const auto render = [](std::string_view svg) {
    SVGDocument document = instantiateSubtree(svg, {}, Vector2i(64, 64));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  // Saturated channels keep premultiplied values off rounding ties, so the filtered and the
  // rasterized partial coverage quantize alike.
  const std::string source = R"svg(<rect x="12" y="24" width="20" height="20" fill="lime")svg";
  for (const auto& [dx, dy, x, y] : std::array<
           std::tuple<std::string_view, std::string_view, std::string_view, std::string_view>, 2>{{
           {"12.5", "-6", "24.5", "18"},
           {"12", "-6.25", "24", "17.75"},
       }}) {
    SCOPED_TRACE(testing::Message() << "dx=" << dx << " dy=" << dy);
    const auto filtered = [&](std::string_view primitive) {
      return render(std::string(R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0"
                                              width="64" height="64">)svg") +
                    std::string(primitive) + "</filter>" + source + R"svg( filter="url(#f)"/>)svg");
    };
    const std::string shifted = std::string(R"svg(<rect x=")svg") + std::string(x) +
                                R"svg(" y=")svg" + std::string(y) +
                                R"svg(" width="20" height="20" fill=")svg";
    editor::tests::CompareBitmapToBitmap(
        filtered(std::string(R"svg(<feOffset dx=")svg") + std::string(dx) + R"svg(" dy=")svg" +
                 std::string(dy) + R"svg("/>)svg"),
        render(shifted + R"svg(lime"/>)svg"), "fe_offset_subpixel_translation",
        editor::tests::PixelmatchIdentityParams());
    editor::tests::CompareBitmapToBitmap(
        filtered(std::string(R"svg(<feDropShadow dx=")svg") + std::string(dx) + R"svg(" dy=")svg" +
                 std::string(dy) + R"svg(" stdDeviation="0" flood-color="blue"/>)svg"),
        render(shifted + R"svg(blue"/>)svg" + source + "/>"), "fe_drop_shadow_subpixel_translation",
        editor::tests::PixelmatchIdentityParams());
  }
}

/// Whether device pixel \p p, which covers `[p, p + 1)`, overlaps the continuous span `[lo, hi)`.
bool PixelTouchesSpan(int p, double lo, double hi) {
  return p + 1 > lo && p < hi;
}

/// Whether the center of device pixel \p p lies in the half-open continuous span `[lo, hi)`.
bool PixelCenterInSpan(int p, double lo, double hi) {
  return p + 0.5 >= lo && p + 0.5 < hi;
}

/// Whether device pixel \p p overlaps the device rectangle \p box.
bool PixelTouches(Vector2i p, const Box2d& box) {
  return PixelTouchesSpan(p.x, box.topLeft.x, box.bottomRight.x) &&
         PixelTouchesSpan(p.y, box.topLeft.y, box.bottomRight.y);
}

/// Whether the center of device pixel \p p lies inside the half-open device rectangle \p box.
bool PixelCenterIn(Vector2i p, const Box2d& box) {
  return PixelCenterInSpan(p.x, box.topLeft.x, box.bottomRight.x) &&
         PixelCenterInSpan(p.y, box.topLeft.y, box.bottomRight.y);
}

/// The half-open range of whole pixels along one axis that overlap `[lo, hi)`, found by testing
/// each pixel of `[0, limit)` rather than by rounding the edges.
std::pair<int, int> TouchedPixelRange(double lo, double hi, int limit) {
  int first = limit;
  int last = -1;
  for (int p = 0; p < limit; ++p) {
    if (PixelTouchesSpan(p, lo, hi)) {
      first = std::min(first, p);
      last = std::max(last, p);
    }
  }
  return {first, last + 1};
}

/// Opaque colors of the expected filter results.
enum class FlatColor { Transparent, Blue, Red };

/// A \p size bitmap holding the color \p colorAt returns for each device pixel.
RendererBitmap FlatColorBitmap(Vector2i size, const std::function<FlatColor(Vector2i)>& colorAt) {
  RendererBitmap bitmap;
  bitmap.dimensions = size;
  bitmap.rowBytes = static_cast<std::size_t>(size.x) * 4;
  bitmap.alphaType = AlphaType::Unpremultiplied;
  bitmap.pixels.assign(bitmap.rowBytes * size.y, 0);
  for (int y = 0; y < size.y; ++y) {
    for (int x = 0; x < size.x; ++x) {
      const FlatColor color = colorAt(Vector2i(x, y));
      if (color == FlatColor::Transparent) {
        continue;
      }
      uint8_t* pixel = bitmap.pixels.data() + y * bitmap.rowBytes + x * 4;
      pixel[0] = color == FlatColor::Red ? 255 : 0;
      pixel[2] = color == FlatColor::Blue ? 255 : 0;
      pixel[3] = 255;
    }
  }
  return bitmap;
}

/// One filter whose region or primitive subregion edges fall between device pixel centers.
struct FractionalEdgeCase {
  std::string label;       //!< Label for the comparison outputs.
  double scale = 1.0;      //!< Uniform user-to-device scale of the filtered element.
  Box2d region;            //!< Filter region, in user units.
  std::string primitives;  //!< Filter primitive markup.
  std::string source;      //!< Filtered element markup, open for the `filter` attribute.
  std::function<FlatColor(Vector2i)> expected;  //!< Expected color of each device pixel.
};

/// Formats \p value for an SVG attribute.
std::string SvgNumber(double value) {
  std::ostringstream out;
  out << value;
  return out.str();
}

/// `x`, `y`, `width` and `height` attributes for \p box.
std::string SvgBoxAttributes(const Box2d& box) {
  return " x=\"" + SvgNumber(box.topLeft.x) + "\" y=\"" + SvgNumber(box.topLeft.y) + "\" width=\"" +
         SvgNumber(box.width()) + "\" height=\"" + SvgNumber(box.height()) + "\"";
}

/// \p box scaled by \p scale, mapping user units to device pixels.
Box2d ScaledBox(const Box2d& box, double scale) {
  return Box2d(box.topLeft * scale, box.bottomRight * scale);
}

/// An feFlood with a fractional default subregion (the filter region), offset by whole device
/// pixels: the flood keeps every pixel the region touches, the offset keeps its input's subregion,
/// and the output keeps the pixels whose centers lie inside the region.
FractionalEdgeCase FloodOffsetCase(std::string label, double scale, const Box2d& region,
                                   Vector2i deviceShift) {
  const Box2d device = ScaledBox(region, scale);
  return {std::move(label),
          scale,
          region,
          R"svg(<feFlood flood-color="blue"/><feOffset dx=")svg" +
              SvgNumber(deviceShift.x / scale) + "\" dy=\"" + SvgNumber(deviceShift.y / scale) +
              "\"/>",
          R"svg(<rect x="-10" y="-10" width="100" height="100" fill="red")svg",
          [device, deviceShift](Vector2i p) {
            return PixelTouches(p - deviceShift, device) && PixelTouches(p, device) &&
                           PixelCenterIn(p, device)
                       ? FlatColor::Blue
                       : FlatColor::Transparent;
          }};
}

/// feTile of a fractional input subregion cut from a source whose blue part ends at the whole
/// device column \p sourceRight: the tile is the block of pixels the subregion touches.
FractionalEdgeCase TileCase(std::string label, double scale, const Box2d& subregion,
                            int sourceRight) {
  const Box2d device = ScaledBox(subregion, scale);
  const std::pair<int, int> columns = TouchedPixelRange(device.topLeft.x, device.bottomRight.x, 40);
  const std::pair<int, int> rows = TouchedPixelRange(device.topLeft.y, device.bottomRight.y, 40);
  const auto wrap = [](int p, int origin, int period) {
    return origin + ((p - origin) % period + period) % period;
  };
  return {std::move(label),
          scale,
          Box2d(Vector2d::Zero(), Vector2d(40, 40) / scale),
          "<feOffset" + SvgBoxAttributes(subregion) + R"svg( result="t"/><feTile in="t"/>)svg",
          R"svg(<rect x="0" y="0" width=")svg" + SvgNumber(sourceRight / scale) +
              R"svg(" height="100" fill="blue")svg",
          [columns, rows, wrap, sourceRight](Vector2i p) {
            return wrap(p.x, columns.first, columns.second - columns.first) < sourceRight &&
                           wrap(p.y, rows.first, rows.second - rows.first) < 40
                       ? FlatColor::Blue
                       : FlatColor::Transparent;
          }};
}

/// An feDropShadow ending the graph with its default subregion, the filter region: a red source
/// that ends at device column 20 over its blue shadow, offset by (1, -1). The source is cut to the
/// pixels the region touches, and the output keeps the pixels whose centers lie inside it.
FractionalEdgeCase DropShadowCase(std::string label, const Box2d& region) {
  const auto source = [region](Vector2i p) { return p.x < 20 && PixelTouches(p, region); };
  return {std::move(label),
          1.0,
          region,
          R"svg(<feDropShadow dx="1" dy="-1" stdDeviation="0" flood-color="blue"/>)svg",
          R"svg(<rect x="0" y="0" width="20" height="100" fill="red")svg",
          [region, source](Vector2i p) {
            if (!PixelTouches(p, region) || !PixelCenterIn(p, region)) {
              return FlatColor::Transparent;
            }
            if (source(p)) {
              return FlatColor::Red;
            }
            return source(p + Vector2i(-1, 1)) ? FlatColor::Blue : FlatColor::Transparent;
          }};
}

/// Filters whose region or primitive subregion edges fall between device pixel centers, including
/// at exactly half a pixel, at a negative origin, and under a scale that makes whole user edges
/// fractional. A primitive's result keeps every pixel its axis-aligned subregion touches, and the
/// filter's output keeps the pixels whose centers lie inside the filter region; the expected
/// images apply those two rules pixel by pixel. Geode builds also compare against the CPU renderer.
TEST_F(RendererRegressionTests, FilterRegionAndSubregionFractionalEdgesSelectDevicePixels) {
  constexpr Vector2i kSize(40, 40);
  std::vector<FractionalEdgeCase> cases;
  for (const double fraction : {0.25, 0.5, 0.75}) {
    const std::string suffix = std::to_string(static_cast<int>(fraction * 100));
    const Box2d region(Vector2d(4 + fraction, 6 + fraction),
                       Vector2d(30 + fraction, 28 + fraction));
    cases.push_back(FloodOffsetCase("filter_region_edges_" + suffix, 1.0, region, {1, -1}));

    const Box2d subregion(Vector2d(8 + fraction, 10 + fraction),
                          Vector2d(24 + fraction, 22 + fraction));
    cases.push_back(
        {"primitive_subregion_edges_" + suffix, 1.0, Box2d(Vector2d::Zero(), Vector2d(40, 40)),
         R"svg(<feFlood flood-color="blue")svg" + SvgBoxAttributes(subregion) +
             R"svg(/><feOffset dx="-2" dy="2"/>)svg",
         R"svg(<rect x="0" y="0" width="40" height="40" fill="red")svg", [subregion](Vector2i p) {
           return PixelTouches(p + Vector2i(2, -2), subregion) && PixelTouches(p, subregion)
                      ? FlatColor::Blue
                      : FlatColor::Transparent;
         }});

    cases.push_back(TileCase("tile_period_" + suffix, 1.0,
                             Box2d::FromXYWH(8 + fraction, 10 + fraction, 4, 4), 10));
    cases.push_back(DropShadowCase("drop_shadow_final_" + suffix, region));
  }
  cases.push_back(FloodOffsetCase("negative_region_origin", 1.0,
                                  Box2d(Vector2d(-0.75, -0.25), Vector2d(20.25, 20.75)), {1, 1}));
  // Device region (4.5, 7.5) to (27, 27) and a whole three-pixel device shift.
  cases.push_back(FloodOffsetCase("scaled_region_edges", 1.5,
                                  Box2d(Vector2d(3, 5), Vector2d(18, 18)), {3, -3}));
  // Device subregion (8.75, 10) to (13.125, 14.375), whose touched block is 6 pixels wide.
  cases.push_back(TileCase("scaled_tile_period", 2.5, Box2d::FromXYWH(3.5, 4, 1.75, 1.75), 10));

  const auto render = [&](RendererBackend backend, const FractionalEdgeCase& edgeCase) {
    const std::string svg = R"svg(<g transform="scale()svg" + SvgNumber(edgeCase.scale) +
                            R"svg()"><filter id="f" filterUnits="userSpaceOnUse")svg" +
                            SvgBoxAttributes(edgeCase.region) + ">" + edgeCase.primitives +
                            "</filter>" + edgeCase.source + R"svg( filter="url(#f)"/></g>)svg";
    SVGDocument document = instantiateSubtree(svg, {}, kSize);
    return RenderDocumentWithBackend(document, backend);
  };
  for (const FractionalEdgeCase& edgeCase : cases) {
    SCOPED_TRACE(edgeCase.label);
    editor::tests::CompareBitmapToBitmap(render(ActiveRendererBackend(), edgeCase),
                                         FlatColorBitmap(kSize, edgeCase.expected), edgeCase.label,
                                         editor::tests::PixelmatchIdentityParams());
    if (IsRendererBackendAvailable(RendererBackend::Geode) &&
        IsRendererBackendAvailable(RendererBackend::TinySkia)) {
      editor::tests::CompareBitmapToBitmap(
          render(RendererBackend::Geode, edgeCase), render(RendererBackend::TinySkia, edgeCase),
          edgeCase.label + "_geode_vs_tiny_skia", editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, CssFilterContractUrlChainsMatchEquivalentPrimitiveGraphs) {
  const auto render = [](std::string_view definitions, std::string_view filter) {
    SVGDocument document = instantiateSubtree(
        std::string(definitions) +
            R"svg(<rect x="12" y="12" width="20" height="20" fill="seagreen" filter=")svg" +
            std::string(filter) + R"svg("/>)svg",
        {}, Vector2i(64, 64));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  const std::string_view definitions = R"svg(
    <filter id="flood"><feFlood flood-color="blue"/></filter>
    <filter id="blur"><feGaussianBlur stdDeviation="1"/></filter>
    <filter id="combined"><feFlood flood-color="blue"/><feGaussianBlur stdDeviation="1"/></filter>
    <filter id="step"><feOffset dx="1"/></filter>
    <filter id="twice"><feOffset dx="2"/></filter>
  )svg";
  const auto expected = render(definitions, "url(#combined)");
  ExpectVisibleBitmap(expected, "url_chain_combined_visible");
  ExpectBitmapsIdentical(render(definitions, "url(#flood) url(#blur)"), expected,
                         "url_chain_implicit_previous_input");
  ExpectBitmapsIdentical(render(definitions, "url(#step) url(#step)"),
                         render(definitions, "url(#twice)"),
                         "repeated_url_implicit_previous_input");
}

// The flood fills a region 4px inside the canvas, nearer than the blur's box passes spread, so the
// canvas-edge render must equal the same filter rendered with room around it.
TEST_F(RendererRegressionTests, FilterBlurNearCanvasEdgeMatchesBlurWithRoom) {
  constexpr std::string_view kFilteredRect = R"svg(
    <filter id="f" filterUnits="userSpaceOnUse" x="4" y="4" width="56" height="56">
      <feFlood flood-color="seagreen"/><feGaussianBlur stdDeviation="6"/>
    </filter>
    <rect x="12" y="12" width="40" height="40" fill="red" filter="url(#f)"/>)svg";
  SVGDocument atEdge = instantiateSubtree(kFilteredRect, {}, Vector2i(64, 64));
  SVGDocument withRoom =
      instantiateSubtree(std::string(R"svg(<g transform="translate(32 32)">)svg") +
                             std::string(kFilteredRect) + "</g>",
                         {}, Vector2i(128, 128));
  const RendererBitmap actual = RenderDocumentWithBackend(atEdge, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "blur_canvas_edge_visible");
  editor::tests::CompareBitmapToBitmap(
      actual,
      editor::tests::CropBitmap(RenderDocumentWithBackend(withRoom, ActiveRendererBackend()),
                                Vector2i(32, 32), Vector2i(64, 64)),
      "blur_canvas_edge_spill", editor::tests::PixelmatchIdentityParams());
}

// The derived filter inherits the blur, y and height through href, and its own x cuts through the
// rect's left side while the inherited height cuts its bottom. The region clips the blur's input
// and result, so inside it the render must equal a blur of the rect's visible part rendered with
// room around it, and outside it nothing is drawn.
TEST_F(RendererRegressionTests, FilterHrefRegionClipMatchesClippedSourceBlurredWithRoom) {
  SVGDocument clippedByRegion = instantiateSubtree(R"svg(
    <filter id="base" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="40">
      <feGaussianBlur stdDeviation="3"/>
    </filter>
    <filter id="derived" x="20" width="44" href="#base"/>
    <filter id="unused" y="10" href="#derived"/>
    <rect x="4" y="16" width="48" height="32" fill="seagreen" filter="url(#derived)"/>)svg",
                                                   {}, Vector2i(64, 64));
  SVGDocument withRoom = instantiateSubtree(R"svg(
    <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
      <feGaussianBlur stdDeviation="3"/>
    </filter>
    <rect x="20" y="16" width="32" height="24" fill="seagreen" filter="url(#f)"/>)svg",
                                            {}, Vector2i(64, 64));
  const RendererBitmap actual = RenderDocumentWithBackend(clippedByRegion, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "href_region_clip_visible");

  const auto expectTransparent = [&actual](Vector2i origin, Vector2i size, std::string_view label) {
    const RendererBitmap outside = editor::tests::CropBitmap(actual, origin, size);
    RendererBitmap transparent = outside;
    std::fill(transparent.pixels.begin(), transparent.pixels.end(), 0);
    editor::tests::CompareBitmapToBitmap(outside, transparent, label,
                                         editor::tests::PixelmatchIdentityParams());
  };
  expectTransparent(Vector2i(0, 0), Vector2i(20, 64), "href_region_clip_outside_left");
  expectTransparent(Vector2i(20, 40), Vector2i(44, 24), "href_region_clip_outside_bottom");
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(actual, Vector2i(20, 0), Vector2i(44, 40)),
      editor::tests::CropBitmap(RenderDocumentWithBackend(withRoom, ActiveRendererBackend()),
                                Vector2i(20, 0), Vector2i(44, 40)),
      "href_region_clip_inside", editor::tests::PixelmatchIdentityParams());
}

/**
 * Renders \p content, inside a group transformed by \p transform, on a \p size canvas with the
 * hermetic defaults. The document defines filter `f` in user space over \p region
 * (`x y width height`) with \p primitives; content elements reference it as `url(#f)`.
 * Pass \p renderer to render on an existing instance.
 */
RendererBitmap RenderTransformedFilterScene(std::string_view region, std::string_view primitives,
                                            std::string_view transform, std::string_view content,
                                            Vector2i size, RendererInterface* renderer = nullptr) {
  std::istringstream regionValues{std::string(region)};
  std::string x, y, width, height;
  regionValues >> x >> y >> width >> height;
  const std::string body = "<filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"" + x + "\" y=\"" +
                           y + "\" width=\"" + width + "\" height=\"" + height + "\">" +
                           std::string(primitives) + "</filter><g transform=\"" +
                           std::string(transform) + "\">" + std::string(content) + "</g>";
  SVGDocument document = instantiateSubtree(body, {}, size);
  if (renderer) {
    renderer->draw(document);
    return renderer->takeSnapshot();
  }
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// A seagreen square and a thin black bar, each filtered by `f` when \p filtered.
std::string SquareAndBar(bool filtered) {
  const std::string filter = filtered ? R"svg( filter="url(#f)")svg" : "";
  return R"svg(<rect x="8" y="8" width="24" height="24" fill="seagreen")svg" + filter +
         R"svg(/><rect x="40" y="10.5" width="6" height="20.3")svg" + filter + "/>";
}

/// \ref SquareAndBar in `skewX(30)` at 96x48, filtered by \p primitives when they are not empty,
/// through a region holding the whole element.
RendererBitmap RenderSkewedSquareAndBar(std::string_view primitives) {
  return RenderTransformedFilterScene("-20 -20 140 160", primitives, "skewX(30)",
                                      SquareAndBar(!primitives.empty()), Vector2i(96, 48));
}

// A shadow merge draws SourceGraphic unblurred over its shadow. Under a skew that branch must not
// be resampled onto the filter-aligned raster and back: with the shadow 60 units below, off the
// canvas, the filtered render equals the element drawn without the filter.
TEST_F(RendererRegressionTests, SkewedShadowMergeKeepsSourceGraphicSharp) {
  const RendererBitmap plain = RenderSkewedSquareAndBar("");
  ExpectVisibleBitmap(plain, "skewed_shadow_plain_visible");
  editor::tests::CompareBitmapToBitmap(
      RenderSkewedSquareAndBar(
          R"svg(<feGaussianBlur in="SourceAlpha" stdDeviation="2 1"/><feOffset dy="60" result="s"/>
                <feMerge><feMergeNode in="s"/><feMergeNode in="SourceGraphic"/></feMerge>)svg"),
      plain, "skewed_shadow_merge_source", editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, SkewedDropShadowKeepsSourceGraphicSharp) {
  const RendererBitmap plain = RenderSkewedSquareAndBar("");
  ExpectVisibleBitmap(plain, "skewed_drop_shadow_plain_visible");
  editor::tests::CompareBitmapToBitmap(
      RenderSkewedSquareAndBar(R"svg(<feDropShadow dx="0" dy="60" stdDeviation="2 1"/>)svg"), plain,
      "skewed_drop_shadow_source", editor::tests::PixelmatchIdentityParams());
}

// Build the shadow from an independently device-rasterized silhouette. The separate blur-and-
// offset graph has no special shadow assembly, and the unfiltered foreground is drawn afterward.
RendererBitmap RenderDeviceCaptureBlurControl(const Transform2d& transform,
                                              const Vector2d& viewport, const Box2d& region,
                                              const Box2d& shape,
                                              const components::filter_primitive::Offset& offset,
                                              std::optional<css::RGBA> foreground = std::nullopt) {
  using namespace components;
  using namespace filter_primitive;
  auto renderer = CreateActiveRendererInstance();
  if (!renderer) {
    return {};
  }
  const auto fill = [](const css::RGBA& color) {
    return PaintParams{.fill = PaintServer::Solid{css::Color(color)}};
  };
  FilterGraph blur;
  blur.nodes = {FilterNode{.primitive = GaussianBlur{3, 2}}, FilterNode{.primitive = offset}};
  renderer->beginFrame(RenderViewport{.size = viewport});
  renderer->setTransform(transform);
  renderer->pushFilterLayer(blur, region);
  renderer->setPaint(fill(css::RGBA(0, 0, 0, 255)));
  renderer->drawRect(shape, StrokeParams{});
  renderer->popFilterLayer();
  if (foreground) {
    renderer->setTransform(transform);
    renderer->setPaint(fill(*foreground));
    renderer->drawRect(shape, StrokeParams{});
  }
  renderer->endFrame();
  return renderer->takeSnapshot();
}

TEST_F(RendererRegressionTests, TransformedShadowMatchesAnIndependentBlurAndSource) {
  constexpr std::string_view kShape =
      R"svg(<rect x="8" y="12" width="21" height="16" fill="seagreen")svg";
  struct Shadow {
    std::string_view name;
    std::string_view primitives;
  };
  const std::array shadows{
      Shadow{"drop shadow", R"svg(<feDropShadow dx="3" dy="27" stdDeviation="3 2"/>)svg"},
      Shadow{"shadow merge", R"svg(<feGaussianBlur in="SourceAlpha" stdDeviation="3 2"/>
          <feOffset dx="3" dy="27" result="s"/>
          <feMerge><feMergeNode in="s"/><feMergeNode in="SourceGraphic"/></feMerge>)svg"},
      Shadow{"flood masked by blurred alpha",
             R"svg(<feGaussianBlur in="SourceAlpha" stdDeviation="3 2"/>
                   <feOffset dx="3" dy="27" result="offset"/>
                   <feFlood flood-color="black"/>
                   <feComposite in2="offset" operator="in" result="shadow"/>
                   <feMerge><feMergeNode in="shadow"/><feMergeNode in="SourceGraphic"/></feMerge>)svg"},
  };
  constexpr double kDegrees = MathConstants<double>::kDegToRad;
  const std::array placements{
      std::pair{"translate(6 4) skewX(35)",
                Transform2d::SkewX(35 * kDegrees) * Transform2d::Translate(6, 4)},
      std::pair{"translate(28 4) rotate(22)",
                Transform2d::Rotate(22 * kDegrees) * Transform2d::Translate(28, 4)},
  };
  for (const auto& [transform, matrix] : placements) {
    SCOPED_TRACE(transform);
    const auto render = [&](std::string_view primitives, std::string_view content) {
      return RenderTransformedFilterScene("-28 -18 112 99", primitives, transform, content,
                                          Vector2i(112, 94));
    };
    const RendererBitmap expected = RenderDeviceCaptureBlurControl(
        matrix, Vector2d(112, 94), Box2d::FromXYWH(-28, -18, 112, 99),
        Box2d::FromXYWH(8, 12, 21, 16), components::filter_primitive::Offset{3, 27},
        css::RGBA(46, 139, 87, 255));
    ExpectVisibleBitmap(expected, "transformed_shadow_reference_visible");
    for (const Shadow& shadow : shadows) {
      SCOPED_TRACE(shadow.name);
      editor::tests::CompareBitmapToBitmap(
          render(shadow.primitives, std::string(kShape) + R"svg( filter="url(#f)"/>)svg"), expected,
          "transformed_shadow_and_sharp_source", editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, TransformedDropShadowKeepsBlurTailUntilOffset) {
  constexpr std::string_view kRegion = "10 10 50 40";
  constexpr std::string_view kSource =
      R"svg(<rect x="12" y="20" width="3" height="20" fill="seagreen")svg";
  const auto render = [](std::string_view region, std::string_view primitives,
                         std::string_view content) {
    return RenderTransformedFilterScene(region, primitives, "skewX(30)", content, Vector2i(96, 64));
  };
  constexpr std::string_view kBlurThenOffset =
      R"svg(<feGaussianBlur in="SourceAlpha" stdDeviation="3 2"/>
          <feOffset dx="10" dy="0" result="shadow"/>
          <feMerge><feMergeNode in="shadow"/><feMergeNode in="SourceGraphic"/></feMerge>)svg";
  const std::string content = std::string(kSource) + R"svg( filter="url(#f)"/>)svg";
  const RendererBitmap drop =
      render(kRegion, R"svg(<feDropShadow dx="10" dy="0" stdDeviation="3 2"/>)svg", content);
  const RendererBitmap authored = render(kRegion, kBlurThenOffset, content);
  // A wider blur region preserves the left tail independently of feDropShadow's internal padding.
  // Use the same linear-light merge on both sides. At (34, 32) the foreground reaches
  // 15 + 33 * tan(30 degrees) = 34.053, so the bottom corner includes a fraction of the source.
  const RendererBitmap expected = render("0 10 60 40", kBlurThenOffset, content);
  const RendererBitmap shadowOnly = RenderDeviceCaptureBlurControl(
      Transform2d::SkewX(30 * MathConstants<double>::kDegToRad), Vector2d(96, 64),
      Box2d::FromXYWH(0, 10, 60, 40), Box2d::FromXYWH(12, 20, 3, 20),
      components::filter_primitive::Offset{10, 0});
  // At (34, 30) only the shadow contributes. The narrow authored blur clips it before offset.
  EXPECT_THAT(PixelAt(expected, 34, 30), testing::ElementsAre(0, 0, 0, testing::Gt(0)));
  EXPECT_THAT(PixelAt(expected, 34, 30), testing::Eq(PixelAt(shadowOnly, 34, 30)));
  EXPECT_THAT(PixelAt(authored, 34, 30), testing::ElementsAre(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(drop, Vector2i(34, 28), Vector2i(6, 5)),
      editor::tests::CropBitmap(expected, Vector2i(34, 28), Vector2i(6, 5)),
      "explicit_drop_shadow_moves_padded_blur_inward", editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, TransformedShadowAllocationFailureUsesTheDeviceRaster) {
  constexpr std::string_view kDrop = R"svg(<feDropShadow dx="3" dy="27" stdDeviation="3 2"/>)svg";
  // An explicit primitive subregion equal to the filter region selects the device raster.
  constexpr std::string_view kDeviceDrop =
      R"svg(<feDropShadow dx="3" dy="27" stdDeviation="3 2" x="-28" y="-18" width="112" height="99"/>)svg";
  // Use one filter layer, since the injected allocation failure is consumed once.
  constexpr std::string_view kShape =
      R"svg(<rect x="8" y="12" width="21" height="16" fill="seagreen" filter="url(#f)"/>)svg";
  const auto render = [&](std::string_view primitives, RendererInterface* renderer = nullptr) {
    return RenderTransformedFilterScene("-28 -18 112 99", primitives, "translate(6 4) skewX(35)",
                                        kShape, Vector2i(112, 94), renderer);
  };
  const RendererBitmap device = render(kDeviceDrop);
  ExpectVisibleBitmap(device, "transformed_shadow_device_fallback_visible");
  auto renderer = CreateActiveRendererInstance();
  ASSERT_TRUE(renderer);
  renderer->injectFilterLocalRasterAllocationFailureForTesting();
  editor::tests::CompareBitmapToBitmap(render(kDrop, renderer.get()), device,
                                       "transformed_shadow_device_fallback",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(render(kDrop, renderer.get()), render(kDrop),
                                       "transformed_shadow_recovers_after_fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, TransformedShadowOverlapKeepsTheMergeColorSpace) {
  constexpr std::string_view kContent =
      R"svg(<rect x="8" y="8" width="48" height="48" fill="red" fill-opacity="0.5" filter="url(#f)"/>)svg";
  for (const std::string_view colorSpace : {"linearRGB", "sRGB"}) {
    SCOPED_TRACE(colorSpace);
    const std::string interpolation =
        " color-interpolation-filters=\"" + std::string(colorSpace) + "\"";
    const std::string drop =
        R"svg(<feDropShadow dx="3" dy="5" stdDeviation="3 2" flood-color="blue")svg" +
        interpolation + "/>";
    const std::string coloredMerge =
        R"svg(<feGaussianBlur in="SourceAlpha" stdDeviation="3 2"/>
              <feOffset dx="3" dy="5" result="offset"/>
              <feFlood flood-color="blue"/>
              <feComposite in2="offset" operator="in" result="shadow"/>
              <feMerge)svg" +
        interpolation +
        R"svg(><feMergeNode in="shadow"/><feMergeNode in="SourceGraphic"/></feMerge>)svg";
    const auto render = [&](std::string_view primitives, std::string_view transform) {
      return RenderTransformedFilterScene("-18 -18 130 110", primitives, transform, kContent,
                                          Vector2i(112, 96));
    };
    // Well inside both shapes, the blur's input is constant. The ordinary device graph
    // is therefore an independent reference for composition in the specified color space.
    const RendererBitmap expected =
        editor::tests::CropBitmap(render(drop, "translate(0)"), Vector2i(32, 32), Vector2i(4, 4));
    ExpectVisibleBitmap(expected, "shadow_overlap_reference_visible");
    for (const std::string_view primitives :
         {std::string_view(drop), std::string_view(coloredMerge)}) {
      const RendererBitmap actual = editor::tests::CropBitmap(
          render(primitives, "matrix(1 0 0.5 1 0 0)"), Vector2i(48, 32), Vector2i(4, 4));
      editor::tests::CompareBitmapToBitmap(actual, expected, "transformed_shadow_overlap",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// Under a skew a blur keeps its user-space shape by running on a raster aligned with the filter's
// axes. A blur read through a named result and a merge, or of SourceAlpha, must take the same path
// as the plain blur: merging one input reproduces it, and SourceAlpha of an opaque rect is the
// same rect in black.
TEST_F(RendererRegressionTests, SkewedBlurThroughMergeOrSourceAlphaMatchesThePlainBlur) {
  const auto render = [](std::string_view primitives, std::string_view fill) {
    return RenderTransformedFilterScene(
        "-40 0 140 64", primitives, "skewX(40)",
        R"svg(<rect x="8" y="16" width="24" height="32" fill=")svg" + std::string(fill) +
            R"svg(" filter="url(#f)"/>)svg",
        Vector2i(96, 64));
  };
  constexpr std::string_view kBlur = R"svg(<feGaussianBlur stdDeviation="3 1"/>)svg";
  constexpr std::string_view kBlurThroughMerge =
      R"svg(<feGaussianBlur stdDeviation="3 1" result="b"/>
            <feMerge><feMergeNode in="b"/></feMerge>)svg";
  const RendererBitmap plain = render(kBlur, "seagreen");
  ExpectVisibleBitmap(plain, "skewed_plain_blur_visible");
  editor::tests::CompareBitmapToBitmap(render(kBlurThroughMerge, "seagreen"), plain,
                                       "skewed_blur_through_merge",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      render(R"svg(<feGaussianBlur in="SourceAlpha" stdDeviation="3 1"/>)svg", "seagreen"),
      render(kBlur, "black"), "skewed_source_alpha_blur",
      editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, SkewedLinearBlurKeepsTheOpaqueColorTransition) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="500" height="500" viewBox="0 0 200 200">
      <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="200">
        <feGaussianBlur in="SourceGraphic" stdDeviation="1"
                        color-interpolation-filters="sRGB" result="bottom"/>
        <feGaussianBlur in="SourceGraphic" stdDeviation="1"/>
        <feOffset dx="40" dy="39.837168574084174" result="top"/>
        <feMerge><feMergeNode in="bottom"/><feMergeNode in="top"/></feMerge>
      </filter>
      <g transform="skewX(30) translate(-40)" filter="url(#f)">
        <rect x="40" y="40" width="40" height="40" fill="yellow"/>
        <rect x="60" y="60" width="40" height="40" fill="blue"/>
      </g>
    </svg>)svg");
  const RendererBitmap output = RenderDocumentWithBackend(document, ActiveRendererBackend());
  constexpr Vector2i kCropOrigin(306, 270);
  constexpr Vector2i kCropSize(3, 1);
  // Only the shifted blur contributes here. Its horizontal transition is the CDF of a unit
  // Gaussian centered at x = 60, and the two opaque colors sum to one in linear light.
  const auto encode = [](double value) {
    return static_cast<uint8_t>(std::lround(255.0 * (1.055 * std::pow(value, 1.0 / 2.4) - 0.055)));
  };
  RendererBitmap expected;
  expected.dimensions = kCropSize;
  expected.rowBytes = kCropSize.x * 4;
  for (int x = kCropOrigin.x; x < kCropOrigin.x + kCropSize.x; ++x) {
    const double filterX = (x + 0.5) / 2.5 - ((kCropOrigin.y + 0.5) / 2.5) * 0.5773502691896258;
    const double yellow = 0.5 * std::erfc((filterX - 60.0) / std::sqrt(2.0));
    const uint8_t encodedYellow = encode(yellow);
    expected.pixels.insert(expected.pixels.end(),
                           {encodedYellow, encodedYellow, encode(1.0 - yellow), 255});
  }
  // The continuous Gaussian and the discrete raster can differ by a rounding level.
  // Apply the normal perceptual threshold and require all pixels in the crop to pass.
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(output, kCropOrigin, kCropSize), expected,
      "skewed_linear_blur_color_transition",
      editor::tests::ApprovedPixelToleranceParams(0.02f, 0, /*includeAntiAliasing=*/true));
}

// When the filter-aligned raster would not fit the execution budget, both renderers draw the filter
// on the device raster rather than compositing an unfiltered source. The large region makes the
// local raster about 1500 x 1750 pixels, past the budget for eight named float results, while the
// device capture stays canvas sized. A trailing pass-through offset with an explicit subregion
// keeps the reference graph on the device raster.
TEST_F(RendererRegressionTests, SkewedFilterOverTheLocalRasterBudgetUsesTheDeviceRaster) {
  std::string blurs;
  std::string merge = "<feMerge>";
  for (int i = 0; i < 8; ++i) {
    blurs += "<feGaussianBlur stdDeviation=\"" + std::to_string(1 + i % 2) + "\" result=\"b" +
             std::to_string(i) + "\"/>";
    merge += "<feMergeNode in=\"b" + std::to_string(i) + "\"/>";
  }
  merge += "</feMerge>";
  constexpr std::string_view kRegion = "-700 -700 1500 1500";
  const auto render = [&](std::string_view tail) {
    return RenderTransformedFilterScene(kRegion, blurs + merge + std::string(tail), "skewX(30)",
                                        SquareAndBar(true), Vector2i(96, 48));
  };
  const RendererBitmap deviceRaster =
      render(R"svg(<feOffset dx="0" dy="0" x="-700" y="-700" width="1500" height="1500"/>)svg");
  ExpectVisibleBitmap(deviceRaster, "skewed_over_budget_device_raster_visible");
  editor::tests::CompareBitmapToBitmap(render(""), deviceRaster, "skewed_over_budget",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Group layers drawn inside an feOffset filter whose region starts above and left of the canvas:
/// an opacity group, a mix-blend-mode group and an isolation group over a backdrop, a mask, a clip
/// path, a nested filter, and a nested filter whose own region starts further out. The filter
/// captures into a raster that reaches past the canvas by the region's overhang, and each layer
/// must keep that raster's placement. Over a region that holds all of the content, an feOffset
/// renders the same image as translating the content by its shift, so each case is held to that
/// translation. The region's origin is whole, fractional, and scaled with a translation, and the
/// content reaches past every edge of the canvas, with small squares in the overhang and at the
/// far corner.
TEST_F(RendererRegressionTests, GroupLayersInsideNegativeOriginFilterRegionKeepTheirPlacement) {
  struct LayerCase {
    std::string_view label;
    std::string_view defs;
    /// Drawn inside the filtered group, before the group the case is about.
    std::string_view backdrop;
    std::string_view groupAttributes;
    /// The group's attributes in the translated form when they differ from `groupAttributes`: a
    /// nested offset filter renders there as the translation it amounts to.
    std::string_view translatedGroupAttributes;
    /// Attributes of the rect that covers the whole filter region.
    std::string_view coverAttributes;
  };
  constexpr std::string_view kBackdrop =
      R"svg(<rect x="-8" y="-8" width="80" height="40" fill="#e0c020"/>)svg";
  constexpr std::string_view kMask =
      R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="-8" y="-8" width="80" height="80"><rect x="-8" y="-8" width="80" height="80" fill="white"/><rect x="20" y="-8" width="8" height="80" fill="black"/></mask>)svg";
  constexpr std::string_view kClip =
      R"svg(<clipPath id="c"><rect x="-4" y="10" width="62" height="40"/></clipPath>)svg";
  constexpr std::array<LayerCase, 9> kCases = {{
      {.label = "opacity", .groupAttributes = R"svg(opacity="0.5")svg"},
      {.label = "blend",
       .backdrop = kBackdrop,
       .groupAttributes = R"svg(style="mix-blend-mode:multiply")svg"},
      {.label = "isolation",
       .backdrop = kBackdrop,
       .groupAttributes = R"svg(style="isolation:isolate" opacity="0.75")svg"},
      {.label = "mask", .defs = kMask, .groupAttributes = R"svg(mask="url(#m)")svg"},
      {.label = "clip_path", .defs = kClip, .groupAttributes = R"svg(clip-path="url(#c)")svg"},
      {.label = "clip_path_in_opacity_layer",
       .defs = kClip,
       .groupAttributes = R"svg(opacity="0.5" clip-path="url(#c)")svg"},
      {.label = "clip_path_in_mask",
       .defs =
           R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="-8" y="-8" width="80" height="80"><rect x="-8" y="-8" width="80" height="80" fill="white"/><rect x="20" y="-8" width="8" height="80" fill="black"/></mask><clipPath id="c"><rect x="-4" y="10" width="62" height="40"/></clipPath>)svg",
       .groupAttributes = R"svg(mask="url(#m)")svg",
       .coverAttributes = R"svg(clip-path="url(#c)")svg"},
      {.label = "nested_filter",
       .defs =
           R"svg(<filter id="fade" filterUnits="userSpaceOnUse" x="-8" y="-8" width="80" height="80"><feComponentTransfer><feFuncA type="linear" slope="0.5"/></feComponentTransfer></filter>)svg",
       .groupAttributes = R"svg(filter="url(#fade)")svg"},
      {.label = "nested_expanded_filter",
       .defs =
           R"svg(<filter id="drift" filterUnits="userSpaceOnUse" x="-16" y="-16" width="96" height="96"><feOffset dx="2" dy="2"/></filter>)svg",
       .groupAttributes = R"svg(filter="url(#drift)")svg",
       .translatedGroupAttributes = R"svg(transform="translate(2 2)")svg"},
  }};
  struct RegionCase {
    std::string_view label;
    /// Origin of the outer filter region, in user units.
    std::string_view x;
    std::string_view y;
    /// Transform of a group around the filtered content; empty for none.
    std::string_view transform;
  };
  constexpr std::array<RegionCase, 3> kRegions = {{
      {.label = "whole_origin", .x = "-8", .y = "-8"},
      {.label = "fractional_origin", .x = "-7.5", .y = "-7.25"},
      {.label = "scaled", .x = "-8", .y = "-8", .transform = "translate(-3 -5) scale(1.5)"},
  }};
  const auto render = [](const LayerCase& layerCase, const RegionCase& region,
                         std::string_view shiftedGroup, std::string_view groupAttributes) {
    std::string source = R"svg(<defs><filter id="shift" filterUnits="userSpaceOnUse" x=")svg";
    source += region.x;
    source += R"svg(" y=")svg";
    source += region.y;
    source += R"svg(" width="80" height="80"><feOffset dx="4" dy="4"/></filter>)svg";
    source += layerCase.defs;
    source += "</defs><g";
    if (!region.transform.empty()) {
      source += R"svg( transform=")svg";
      source += region.transform;
      source += R"svg(")svg";
    }
    source += ">";
    source += shiftedGroup;
    source += layerCase.backdrop;
    source += "<g ";
    source += groupAttributes;
    source += R"svg(><rect x="-8" y="-8" width="80" height="80" fill="#2050c0" )svg";
    source += layerCase.coverAttributes;
    source +=
        R"svg(/><rect x="-6" y="-6" width="10" height="10" fill="#20c040"/><rect x="54" y="54" width="10" height="10" fill="#c02020"/></g></g></g>)svg";
    SVGDocument document = instantiateSubtree(source, {}, Vector2i(64, 64));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  for (const RegionCase& region : kRegions) {
    for (const LayerCase& layerCase : kCases) {
      SCOPED_TRACE(testing::Message() << region.label << " " << layerCase.label);
      const std::string label = std::string("negative_origin_filter_") + std::string(region.label) +
                                "_" + std::string(layerCase.label);
      const std::string_view translatedGroupAttributes = layerCase.translatedGroupAttributes.empty()
                                                             ? layerCase.groupAttributes
                                                             : layerCase.translatedGroupAttributes;
      const RendererBitmap expected = render(
          layerCase, region, R"svg(<g transform="translate(4 4)">)svg", translatedGroupAttributes);
      ExpectVisibleBitmap(expected, label + "_visible");
      editor::tests::CompareBitmapToBitmap(
          render(layerCase, region, R"svg(<g filter="url(#shift)">)svg", layerCase.groupAttributes),
          expected, label, editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// A drop shadow whose offset carries its source toward or past the edge of the filter raster.
/// Shapes are pixel-aligned rectangles, which both backends rasterize to identical coverage.
struct EdgeDropShadowCase {
  std::string_view name;   //!< Label for the comparison outputs.
  std::string_view shape;  //!< Filtered shape markup, open for the `fill` and `filter` attributes.
  int dx;                  //!< Shadow offset along x, in user units.
  int dy;                  //!< Shadow offset along y, in user units.
};

constexpr std::array<EdgeDropShadowCase, 6> kEdgeDropShadowCases = {{
    {"past_right_edge", R"svg(<rect x="44" y="20" width="16" height="24")svg", 14, 0},
    {"past_left_edge", R"svg(<rect x="4" y="20" width="16" height="24")svg", -14, 0},
    {"past_bottom_edge", R"svg(<rect x="20" y="44" width="24" height="16")svg", 0, 14},
    {"past_top_edge", R"svg(<rect x="20" y="4" width="24" height="16")svg", 0, -14},
    // Blur spill beyond the left edge is carried back into view by the positive offset.
    {"into_view_from_left_edge", R"svg(<rect x="1" y="26" width="8" height="12")svg", 14, 0},
    {"past_top_right_corner", R"svg(<rect x="48" y="2" width="14" height="14")svg", 12, -12},
}};

/// Renders the case's shape filtered by \p primitives over a filter region that is exactly the
/// 64x64 canvas, so the filter raster edge is the canvas edge.
RendererBitmap RenderEdgeDropShadow(const EdgeDropShadowCase& shadowCase,
                                    std::string_view primitives, RendererBackend backend) {
  SVGDocument document = instantiateSubtree(
      std::string(R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64"
                               height="64">)svg") +
          std::string(primitives) + "</filter>" + std::string(shadowCase.shape) +
          R"svg( fill="seagreen" filter="url(#f)"/>)svg",
      {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, backend);
}

std::string EdgeDropShadowPrimitive(const EdgeDropShadowCase& shadowCase) {
  return "<feDropShadow dx=\"" + std::to_string(shadowCase.dx) + "\" dy=\"" +
         std::to_string(shadowCase.dy) +
         R"svg(" stdDeviation="3" flood-color="blue" flood-opacity="0.75"/>)svg";
}

/// The Filter Effects definition of feDropShadow as an explicit primitive chain: blur the alpha,
/// offset it, color it with the flood, and merge the source over it.
std::string EdgeDropShadowChain(const EdgeDropShadowCase& shadowCase) {
  return R"svg(<feGaussianBlur in="SourceAlpha" stdDeviation="3"/><feOffset dx=")svg" +
         std::to_string(shadowCase.dx) + "\" dy=\"" + std::to_string(shadowCase.dy) +
         R"svg(" result="offsetBlur"/><feFlood flood-color="blue" flood-opacity="0.75"/>
           <feComposite in2="offsetBlur" operator="in"/>
           <feMerge><feMergeNode/><feMergeNode in="SourceGraphic"/></feMerge>)svg";
}

TEST_F(RendererRegressionTests, DropShadowNearRasterEdgeMatchesBlurThenOffsetChain) {
  for (const EdgeDropShadowCase& shadowCase : kEdgeDropShadowCases) {
    SCOPED_TRACE(shadowCase.name);
    const RendererBitmap expected =
        RenderEdgeDropShadow(shadowCase, EdgeDropShadowChain(shadowCase), ActiveRendererBackend());
    AssertVisibleFixture(expected, "edge_drop_shadow_chain_" + std::string(shadowCase.name));
    editor::tests::CompareBitmapToBitmap(
        RenderEdgeDropShadow(shadowCase, EdgeDropShadowPrimitive(shadowCase),
                             ActiveRendererBackend()),
        expected, "edge_drop_shadow_" + std::string(shadowCase.name),
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, DropShadowNearRasterEdgeMatchesAcrossBackends) {
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  for (const EdgeDropShadowCase& shadowCase : kEdgeDropShadowCases) {
    SCOPED_TRACE(shadowCase.name);
    const std::string primitive = EdgeDropShadowPrimitive(shadowCase);
    editor::tests::CompareBitmapToBitmap(
        RenderEdgeDropShadow(shadowCase, primitive, RendererBackend::TinySkia),
        RenderEdgeDropShadow(shadowCase, primitive, RendererBackend::Geode),
        "edge_drop_shadow_cpu_vs_geode_" + std::string(shadowCase.name),
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, CssFilterContractMixedUrlGrayscaleUsesSrgb) {
  SVGDocument actualDocument = instantiateSubtree(R"svg(
    <filter id="identity"><feOffset/></filter>
    <rect x="12" y="12" width="20" height="20" fill="seagreen"
          filter="url(#identity) grayscale()"/>)svg",
                                                  {}, Vector2i(64, 64));
  // CSS grayscale uses encoded sRGB: .2126*46 + .7152*139 + .0722*87 = 115.4738.
  SVGDocument expectedDocument = instantiateSubtree(R"svg(
    <rect x="12" y="12" width="20" height="20" fill="rgb(115 115 115)"/>)svg",
                                                    {}, Vector2i(64, 64));
  const auto actual = RenderDocumentWithBackend(actualDocument, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "mixed_url_grayscale_visible");
  ExpectBitmapsIdentical(actual,
                         RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend()),
                         "mixed_url_grayscale_srgb");
}

// Filter primitive limit: a filter graph holds at most 32 primitives. A filter over the limit is a
// valid filter whose preparation fails closed, so the element it applies to is not rendered, while
// independent content still renders. It is never truncated to its first 32 primitives.

/// Filter `id` covering the whole 84x16 canvas, holding \p offsets one-pixel feOffset primitives
/// and then \p blurs feGaussianBlur primitives.
std::string PrimitiveLimitFilter(std::string_view id, std::size_t offsets, std::size_t blurs = 0) {
  std::string markup = std::string(R"svg(<filter id=")svg") + std::string(id) +
                       R"svg(" filterUnits="userSpaceOnUse" x="0" y="0" width="84" height="16"
                       color-interpolation-filters="sRGB">)svg";
  for (std::size_t i = 0; i < offsets; ++i) {
    markup += R"svg(<feOffset dx="1"/>)svg";
  }
  for (std::size_t i = 0; i < blurs; ++i) {
    markup += R"svg(<feGaussianBlur stdDeviation="1"/>)svg";
  }
  return markup + "</filter>";
}

/// Renders \p definitions, then a seagreen square at x=4 carrying \p filter, then an unfiltered
/// lime control square at x=72.
RendererBitmap RenderPrimitiveLimitCase(std::string_view definitions, std::string_view filter) {
  SVGDocument document = instantiateSubtree(
      std::string(definitions) +
          R"svg(<rect x="4" y="4" width="8" height="8" fill="seagreen" filter=")svg" +
          std::string(filter) + R"svg("/>
          <rect x="72" y="4" width="8" height="8" fill="lime"/>)svg",
      {}, Vector2i(84, 16));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// The unfiltered oracle: a square filled with \p fill at each of \p squareXs, and the lime control
/// square.
RendererBitmap RenderPrimitiveLimitOracle(std::initializer_list<std::string_view> squareXs,
                                          std::string_view fill = "seagreen") {
  std::string body;
  for (std::string_view squareX : squareXs) {
    body += std::string(R"svg(<rect x=")svg") + std::string(squareX) +
            R"svg(" y="4" width="8" height="8" fill=")svg" + std::string(fill) + R"svg("/>)svg";
  }
  SVGDocument document =
      instantiateSubtree(body + R"svg(<rect x="72" y="4" width="8" height="8" fill="lime"/>)svg",
                         {}, Vector2i(84, 16));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

TEST_F(RendererRegressionTests, FilterPrimitiveLimitAppliesEveryPrimitiveAtTheLimit) {
  const RendererBitmap shifted = RenderPrimitiveLimitOracle({"36"});
  AssertVisibleFixture(shifted, "primitive_limit_shifted_oracle");
  editor::tests::CompareBitmapToBitmap(
      RenderPrimitiveLimitCase(PrimitiveLimitFilter("f", 32), "url(#f)"), shifted,
      "primitive_limit_32_offsets", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      RenderPrimitiveLimitCase(PrimitiveLimitFilter("a", 16) + PrimitiveLimitFilter("b", 16),
                               "url(#a) url(#b)"),
      shifted, "primitive_limit_32_offsets_url_chain", editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FilterPrimitiveLimitRefusesElementOverTheLimit) {
  const RendererBitmap refused = RenderPrimitiveLimitOracle({});
  AssertVisibleFixture(refused, "primitive_limit_refused_oracle");
  struct Case {
    std::string_view name;
    std::string definitions;
    std::string_view filter;
  };
  const std::array<Case, 4> cases = {{
      {"offsets_32_blur_1", PrimitiveLimitFilter("f", 32, 1), "url(#f)"},
      {"offsets_33", PrimitiveLimitFilter("f", 33), "url(#f)"},
      {"offsets_4096", PrimitiveLimitFilter("f", 4096), "url(#f)"},
      {"url_chain_16_17", PrimitiveLimitFilter("a", 16) + PrimitiveLimitFilter("b", 17),
       "url(#a) url(#b)"},
  }};
  for (const Case& item : cases) {
    SCOPED_TRACE(item.name);
    editor::tests::CompareBitmapToBitmap(RenderPrimitiveLimitCase(item.definitions, item.filter),
                                         refused, "primitive_limit_" + std::string(item.name),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// \p count `opacity(1)` filter functions.
std::string IdentityFilterFunctions(std::size_t count) {
  std::string functions;
  for (std::size_t i = 0; i < count; ++i) {
    functions += i == 0 ? "opacity(1)" : " opacity(1)";
  }
  return functions;
}

TEST_F(RendererRegressionTests, FilterPrimitiveLimitAppliesToCssFilterFunctions) {
  const RendererBitmap unshifted = RenderPrimitiveLimitOracle({"4"});
  AssertVisibleFixture(unshifted, "primitive_limit_unshifted_oracle");
  editor::tests::CompareBitmapToBitmap(RenderPrimitiveLimitCase("", IdentityFilterFunctions(32)),
                                       unshifted, "primitive_limit_32_functions",
                                       editor::tests::PixelmatchIdentityParams());
  const RendererBitmap refused = RenderPrimitiveLimitOracle({});
  for (const std::size_t count : {std::size_t{33}, std::size_t{1024}}) {
    SCOPED_TRACE(count);
    editor::tests::CompareBitmapToBitmap(
        RenderPrimitiveLimitCase("", IdentityFilterFunctions(count)), refused,
        "primitive_limit_" + std::to_string(count) + "_functions",
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, FeImageDrawsTheLastElementsReferencedContent) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Requires filter effects";
  }
  const std::string head = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
    <mask id="n"><rect width="16" height="16" fill="white"/></mask>
    <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <rect width="16" height="16" fill="white" mask="url(#n)"/>
    </mask>
    <pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
      <rect width="16" height="16" fill="green"/>
    </pattern>
    <marker id="k" markerUnits="userSpaceOnUse" markerWidth="12" markerHeight="12">
      <rect width="12" height="12" fill="green"/>
    </marker>
    <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <feImage href="#source"/>
    </filter>)svg";
  const std::string host = R"svg(<rect width="16" height="16" filter="url(#f)"/>)svg";
  struct FeImageCase {
    std::string_view name;
    std::string_view shape;
    std::string_view expectedShape;
  };
  constexpr std::string_view kGreenSquare = R"svg(<path d="M0 0H12V12H0Z" fill="green"/>)svg";
  for (const FeImageCase& testCase : {
           FeImageCase{"plain", kGreenSquare, kGreenSquare},
           FeImageCase{"mask", R"svg(<path d="M0 0H12V12H0Z" fill="green" mask="url(#m)"/>)svg",
                       kGreenSquare},
           FeImageCase{"pattern_fill", R"svg(<path d="M0 0H12V12H0Z" fill="url(#p)"/>)svg",
                       kGreenSquare},
           FeImageCase{"pattern_stroke",
                       R"svg(<path d="M0 6H12" stroke="url(#p)" stroke-width="12"/>)svg",
                       kGreenSquare},
           FeImageCase{"marker", R"svg(<path d="M0 0H12" fill="none" marker-start="url(#k)"/>)svg",
                       kGreenSquare},
           // The stem of the letter covers the whole left half.
           FeImageCase{
               "text_tspan_pattern",
               R"svg(<text x="-9" y="50" font-size="100"><tspan fill="url(#p)">I</tspan>)svg"
               "</text>",
               R"svg(<text x="-9" y="50" font-size="100"><tspan fill="green">I</tspan>)svg"
               "</text>"},
       }) {
    SVGDocument expectedDocument =
        ParseSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">)svg" +
                 std::string(testCase.expectedShape) + "</svg>");
    const RendererBitmap expected =
        RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "feimage_last_element_expected_" + std::string(testCase.name));
    const std::string content = "<g id=\"source\">" + std::string(testCase.shape) + "</g>";
    // Content that the filter instantiates, and content that is in the render tree already.
    for (const std::string& body :
         {"<defs>" + content + "</defs>" + host, "<g opacity=\"0\">" + content + "</g>" + host}) {
      SCOPED_TRACE(body);
      SVGDocument document = ParseSvg(head + body + "</svg>");
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithBackend(document, ActiveRendererBackend()), expected,
          "feimage_last_element_" + std::string(testCase.name),
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, FeImageDrawsContentThatEarlierElementsUseToo) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Requires filter effects";
  }
  const std::string head = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
    <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <rect width="8" height="16" fill="white"/>
    </mask>
    <filter id="keep" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <feOffset/>
    </filter>
    <pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
      <rect width="16" height="16" fill="green"/>
    </pattern>
    <pattern id="q" patternUnits="userSpaceOnUse" width="16" height="16">
      <rect width="16" height="16" fill="green" filter="url(#keep)"/>
    </pattern>
    <marker id="k" markerUnits="userSpaceOnUse" markerWidth="12" markerHeight="12">
      <rect width="12" height="12" fill="green"/>
    </marker>
    <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <feImage href="#source"/>
    </filter>)svg";
  struct SharedFeImageCase {
    std::string_view name;
    std::string_view shape;
    std::string_view expectedWidth;
  };
  for (const SharedFeImageCase& testCase : {
           SharedFeImageCase{"plain", R"svg(<path d="M0 0H12V12H0Z" fill="green"/>)svg", "12"},
           SharedFeImageCase{"pattern", R"svg(<path d="M0 0H12V12H0Z" fill="url(#p)"/>)svg", "12"},
           SharedFeImageCase{"filtered_pattern",
                             R"svg(<path d="M0 0H12V12H0Z" fill="url(#q)"/>)svg", "12"},
           SharedFeImageCase{
               "marker", R"svg(<path d="M0 0H12" fill="none" marker-start="url(#k)"/>)svg", "12"},
           SharedFeImageCase{"mask",
                             R"svg(<path d="M0 0H12V12H0Z" fill="green" mask="url(#m)"/>)svg", "8"},
       }) {
    SVGDocument expectedDocument = ParseSvg(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16"><rect width=")svg" +
        std::string(testCase.expectedWidth) +
        R"svg(" height="12" fill="green"/><rect x="16" width=")svg" +
        std::string(testCase.expectedWidth) + R"svg(" height="12" fill="green"/></svg>)svg");
    const RendererBitmap expected =
        RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "feimage_shared_expected_" + std::string(testCase.name));
    // The left half uses the content first.
    for (const std::string_view first : {R"svg(<rect width="16" height="16" filter="url(#f)"/>)svg",
                                         R"svg(<use href="#source"/>)svg"}) {
      SCOPED_TRACE(std::string(testCase.name) + " after " + std::string(first));
      SVGDocument document = ParseSvg(
          head + "<defs><g id=\"source\">" + std::string(testCase.shape) + "</g></defs>" +
          std::string(first) +
          R"svg(<rect width="16" height="16" transform="translate(16 0)" filter="url(#f)"/></svg>)svg");
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithBackend(document, ActiveRendererBackend()), expected,
          "feimage_shared_" + std::string(testCase.name),
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, FeImageOfAGroupAroundItsHostTerminates) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Requires filter effects";
  }
  SVGDocument document = ParseSvg(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
        <pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
          <rect width="16" height="16" fill="green"/>
        </pattern>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
          <feImage href="#source"/>
        </filter>
        <g id="source">
          <path d="M0 0H12V12H0Z" fill="url(#p)"/>
          <rect width="16" height="16" transform="translate(16 0)" filter="url(#f)"/>
        </g>
      </svg>)svg");
  SVGDocument expectedDocument = ParseSvg(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
        <rect width="12" height="12" fill="green"/>
        <rect x="16" width="12" height="12" fill="green"/>
      </svg>)svg");
  const RendererBitmap expected =
      RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
  AssertVisibleFixture(expected, "feimage_group_around_host_expected");
  const RendererBitmap bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(bitmap, expected, "feimage_group_around_host",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, RangeDrawsContentThatEarlierElementsUseToo) {
  // A copy shares the content of its original. `nested` reaches the content of `p` only through its
  // own content.
  constexpr std::string_view kHead =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
    <pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
      <rect width="8" height="16" fill="green"/>
    </pattern>
    <pattern id="nested" patternUnits="userSpaceOnUse" width="16" height="16">
      <rect width="16" height="8" fill="url(#p)"/>
    </pattern>
    <marker id="k" markerUnits="userSpaceOnUse" markerWidth="12" markerHeight="12">
      <rect width="12" height="12" fill="green"/>
    </marker>
    <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <rect width="8" height="16" fill="white"/>
    </mask>)svg";
  const auto drawSecond = [&](const std::string& first, const std::string& second) {
    SVGDocument document = ParseSvg(std::string(kHead) + first + second + "</svg>");
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
    const Entity entity = document.querySelector("#second")->unsafeEntityHandle().entity();
    RenderViewport viewport;
    viewport.size = Vector2d(16, 16);
    const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
    RendererDriver(*renderer).drawEntityRange(document.registry(), entity, entity, viewport,
                                              Transform2d());
    return renderer->takeSnapshot();
  };
  for (const std::string_view shape : {
           R"svg(d="M0 0H12V12H0Z" fill="url(#p)"/>)svg",
           R"svg(d="M0 0H12V12H0Z" fill="url(#nested)"/>)svg",
           R"svg(d="M0 0H12" fill="none" marker-start="url(#k)"/>)svg",
           R"svg(d="M0 0H12V12H0Z" fill="green" mask="url(#m)"/>)svg",
       }) {
    SCOPED_TRACE(shape);
    const std::string second = "<path id=\"second\" " + std::string(shape);
    const RendererBitmap alone = drawSecond("", second);
    AssertVisibleFixture(alone, "range_shared_content_alone");
    editor::tests::CompareBitmapToBitmap(drawSecond("<use href=\"#second\"/>", second), alone,
                                         "range_shared_content",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, FeImageDrawsAGroupOfTheDocumentLikeOneInDefs) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Requires filter effects";
  }
  const std::string head = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
    <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <rect width="16" height="16" fill="white"/>
    </mask>
    <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <feImage href="#source"/>
    </filter>)svg";
  // The blue square covers what the document draws of the group and of the sibling after it.
  const std::string sibling = R"svg(<path d="M0 0H16V16H0Z" fill="red"/>)svg";
  const std::string host = R"svg(<rect width="16" height="16" fill="blue"/>
    <rect width="16" height="16" filter="url(#f)"/></svg>)svg";
  const auto draw = [&](const std::string& open, const std::string& source,
                        const std::string& close) {
    SVGDocument document = ParseSvg(head + open + source + sibling + close + host);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  for (const std::string_view shape :
       {R"svg(<path d="M0 0H12V12H0Z" fill="green"/>)svg",
        R"svg(<path d="M0 0H12V12H0Z" fill="green" mask="url(#m)"/>)svg"}) {
    for (const std::string_view attributes : {"", R"( opacity="0.5")"}) {
      const std::string source =
          "<g id=\"source\"" + std::string(attributes) + ">" + std::string(shape) + "</g>";
      SCOPED_TRACE(source);
      const RendererBitmap inDefs = draw("<defs>", source, "</defs>");
      SVGDocument blueDocument =
          ParseSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">)svg"
                   R"svg(<rect width="16" height="16" fill="blue"/></svg>)svg");
      const RendererBitmap solidBlue =
          RenderDocumentWithBackend(blueDocument, ActiveRendererBackend());
      constexpr editor::tests::BitmapGoldenCompareParams kCountDiffs{
          .threshold = 0.0f,
          .maxMismatchedPixels = std::numeric_limits<int>::max(),
          .includeAntiAliasing = true,
      };
      int changedFromBlue = 0;
      editor::tests::CompareBitmapToBitmap(inDefs, solidBlue, "feimage_group_over_blue",
                                           kCountDiffs, &changedFromBlue);
      // Only the 12x12 group shape covers the 16x16 blue background; the 16x16 red sibling does
      // not.
      EXPECT_EQ(changedFromBlue, 12 * 12);
      editor::tests::CompareBitmapToBitmap(draw("", source, ""), inDefs, "feimage_group",
                                           editor::tests::PixelmatchIdentityParams());
      editor::tests::CompareBitmapToBitmap(draw("<g opacity=\"0\">", source, "</g>"), inDefs,
                                           "feimage_group_in_transparent_group",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// Renders a host whose filter is an feImage of the seagreen square, which itself carries
/// `url(#inner)` defined by \p innerFilter, beside the lime control square.
RendererBitmap RenderPrimitiveLimitFeImageCase(const std::string& innerFilter) {
  SVGDocument document = instantiateSubtree(
      R"svg(<defs>
        <filter id="image" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="16"
                color-interpolation-filters="sRGB">
          <feImage href="#source"/>
        </filter>)svg" +
          innerFilter + R"svg(
        <rect id="source" x="4" y="4" width="8" height="8" fill="seagreen" filter="url(#inner)"/>
      </defs>
      <rect width="64" height="16" fill="red" filter="url(#image)"/>
      <rect x="72" y="4" width="8" height="8" fill="lime"/>)svg",
      {}, Vector2i(84, 16));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

// The at-limit oracle is the same feImage of the square under one 32-pixel feOffset, so the
// comparison isolates the primitive count from how feImage resamples filtered content.
TEST_F(RendererRegressionTests, FilterPrimitiveLimitAppliesInsideFeImageContent) {
  const RendererBitmap shifted = RenderPrimitiveLimitFeImageCase(
      R"svg(<filter id="inner" filterUnits="userSpaceOnUse" x="0" y="0" width="84" height="16"
          color-interpolation-filters="sRGB"><feOffset dx="32"/></filter>)svg");
  AssertVisibleFixture(shifted, "primitive_limit_fe_image_shifted_oracle");
  editor::tests::CompareBitmapToBitmap(
      RenderPrimitiveLimitFeImageCase(PrimitiveLimitFilter("inner", 32)), shifted,
      "primitive_limit_fe_image_32_offsets", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      RenderPrimitiveLimitFeImageCase(PrimitiveLimitFilter("inner", 4096)),
      RenderPrimitiveLimitOracle({}), "primitive_limit_fe_image_4096_offsets",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      RenderPrimitiveLimitFeImageCase(PrimitiveLimitFilter("inner", 32, 1)),
      RenderPrimitiveLimitOracle({}), "primitive_limit_fe_image_33_primitives",
      editor::tests::PixelmatchIdentityParams());
}

// Appending a 33rd primitive to a rendered filter refuses its element; removing it renders again.
TEST_F(RendererRegressionTests, FilterPrimitiveLimitFollowsDomMutation) {
  SVGDocument document = instantiateSubtree(
      PrimitiveLimitFilter("f", 32) +
          R"svg(<rect x="4" y="4" width="8" height="8" fill="seagreen" filter="url(#f)"/>
          <rect x="72" y="4" width="8" height="8" fill="lime"/>)svg",
      {}, Vector2i(84, 16));
  const RendererBitmap shifted = RenderPrimitiveLimitOracle({"36"});
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       shifted, "primitive_limit_mutation_before",
                                       editor::tests::PixelmatchIdentityParams());

  auto filter = document.querySelector("#f");
  ASSERT_TRUE(filter.has_value());
  SVGFEOffsetElement extra = SVGFEOffsetElement::Create(document);
  filter->appendChild(extra);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(document, ActiveRendererBackend()), RenderPrimitiveLimitOracle({}),
      "primitive_limit_mutation_appended", editor::tests::PixelmatchIdentityParams());

  filter->removeChild(extra);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       shifted, "primitive_limit_mutation_removed",
                                       editor::tests::PixelmatchIdentityParams());
}

// Per-primitive resource limits fail closed like the primitive limit: at the limit the primitive
// applies in full, and one over refuses the element instead of dropping or ignoring the excess.

/// Filter `f` covering the canvas: a 32-pixel feOffset with result `s`, then \p primitive.
std::string ShiftedPrimitiveFilter(std::string_view primitive) {
  return std::string(R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="84"
      height="16" color-interpolation-filters="sRGB"><feOffset dx="32" result="s"/>)svg") +
         std::string(primitive) + "</filter>";
}

/// Repeats \p item \p count times, separated by \p separator.
std::string RepeatJoined(std::string_view item, std::size_t count, std::string_view separator) {
  std::string result;
  for (std::size_t i = 0; i < count; ++i) {
    if (i != 0) {
      result += separator;
    }
    result += item;
  }
  return result;
}

TEST_F(RendererRegressionTests, FilterMergeInputLimit) {
  const auto merge = [](std::size_t shiftedInputs) {
    return ShiftedPrimitiveFilter(
        "<feMerge>" + RepeatJoined(R"svg(<feMergeNode in="s"/>)svg", shiftedInputs, "") +
        R"svg(<feMergeNode in="SourceGraphic"/></feMerge>)svg");
  };
  const RendererBitmap both = RenderPrimitiveLimitOracle({"4", "36"});
  AssertVisibleFixture(both, "merge_limit_both_oracle");
  editor::tests::CompareBitmapToBitmap(RenderPrimitiveLimitCase(merge(15), "url(#f)"), both,
                                       "merge_limit_16_inputs",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(RenderPrimitiveLimitCase(merge(16), "url(#f)"),
                                       RenderPrimitiveLimitOracle({}), "merge_limit_17_inputs",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FilterTransferTableLimit) {
  const auto transfer = [](std::size_t values) {
    return ShiftedPrimitiveFilter(
        R"svg(<feComponentTransfer in="SourceGraphic"><feFuncR type="table" tableValues=")svg" +
        RepeatJoined("0", values, " ") + R"svg("/></feComponentTransfer>)svg");
  };
  const RendererBitmap noRed = RenderPrimitiveLimitOracle({"4"}, "rgb(0 139 87)");
  AssertVisibleFixture(noRed, "transfer_limit_no_red_oracle");
  editor::tests::CompareBitmapToBitmap(RenderPrimitiveLimitCase(transfer(1024), "url(#f)"), noRed,
                                       "transfer_limit_1024_values",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(RenderPrimitiveLimitCase(transfer(1025), "url(#f)"),
                                       RenderPrimitiveLimitOracle({}), "transfer_limit_1025_values",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FilterConvolveKernelLimit) {
  // An identity kernel. The kernel is applied rotated 180 degrees, so the one sits at
  // order - 1 - floor(order / 2) on each axis to land on the default target.
  const auto convolve = [](std::string_view order, int columns, std::size_t values) {
    const auto flipped = static_cast<std::size_t>(columns - 1 - columns / 2);
    const std::size_t target = flipped * static_cast<std::size_t>(columns) + flipped;
    std::string kernel;
    for (std::size_t i = 0; i < values; ++i) {
      kernel += i == 0 ? "" : " ";
      kernel += i == target ? "1" : "0";
    }
    return ShiftedPrimitiveFilter(R"svg(<feConvolveMatrix order=")svg" + std::string(order) +
                                  R"svg(" kernelMatrix=")svg" + kernel + R"svg("/>)svg");
  };
  const RendererBitmap shifted = RenderPrimitiveLimitOracle({"36"});
  editor::tests::CompareBitmapToBitmap(
      RenderPrimitiveLimitCase(convolve("64", 64, 4096), "url(#f)"), shifted,
      "convolve_limit_order_64", editor::tests::PixelmatchIdentityParams());
  const RendererBitmap refused = RenderPrimitiveLimitOracle({});
  editor::tests::CompareBitmapToBitmap(
      RenderPrimitiveLimitCase(convolve("65", 65, 4225), "url(#f)"), refused,
      "convolve_limit_order_65", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      RenderPrimitiveLimitCase(convolve("64", 64, 4097), "url(#f)"), refused,
      "convolve_limit_4097_values", editor::tests::PixelmatchIdentityParams());
}

/// One nonzero value of a sparse convolution kernel.
struct KernelTap {
  std::size_t index;  //!< Row-major position in the kernel.
  int value;          //!< Small integer weight.
};

/// One feConvolveMatrix kernel larger than 5x5 and its remaining attributes.
struct LargeConvolveCase {
  std::string_view name;          //!< Trace and diff label.
  std::string_view order;         //!< `order` attribute value.
  std::size_t values;             //!< Kernel value count, orderX * orderY.
  std::array<KernelTap, 5> taps;  //!< Nonzero weights; unused entries have value 0.
  std::string_view attributes;    //!< Further feConvolveMatrix attributes.
};

/// The row-major kernel of \p testCase: zero except at its taps.
std::string SparseConvolveKernel(const LargeConvolveCase& testCase) {
  std::vector<int> kernel(testCase.values, 0);
  for (const KernelTap& tap : testCase.taps) {
    kernel.at(tap.index) += tap.value;
  }
  std::string text;
  for (std::size_t i = 0; i < kernel.size(); ++i) {
    text += (i == 0 ? "" : " ") + std::to_string(kernel[i]);
  }
  return text;
}

/// Renders opaque pixel-aligned squares over an opaque backdrop through \p testCase on
/// \p backend. The filter region is the canvas, so every edge mode reaches the raster edge.
RendererBitmap RenderLargeConvolve(const LargeConvolveCase& testCase, RendererBackend backend) {
  SVGDocument document = instantiateSubtree(
      std::string(R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64"
          height="64" color-interpolation-filters="sRGB"><feConvolveMatrix order=")svg") +
          std::string(testCase.order) + R"svg(" kernelMatrix=")svg" +
          SparseConvolveKernel(testCase) + "\" " + std::string(testCase.attributes) +
          R"svg(/></filter>
      <g filter="url(#f)">
        <rect width="64" height="64" fill="rgb(40 60 80)"/>
        <rect x="6" y="10" width="20" height="30" fill="seagreen"/>
        <rect x="18" y="4" width="30" height="16" fill="crimson"/>
        <rect x="34" y="28" width="24" height="30" fill="royalblue"/>
        <rect x="0" y="50" width="12" height="14" fill="gold"/>
      </g>)svg",
      {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, backend);
}

// Kernels with more than 25 values, square and not, under every edge mode and with offset and
// corner targets, divisors, bias and preserveAlpha, render identically on Geode and on the CPU
// backend. The GPU accumulates in f32 and the CPU in f64, so the cases are built to keep every
// exact result away from an 8-bit rounding boundary: the input is opaque with 8-bit channels,
// the kernels are sparse small integers, every divisor is odd and divides 255, and bias is a
// multiple of 1/255. Each exact output channel is then a multiple of 1/15 of an 8-bit step, never
// half way, and both accumulations round to the same byte. The kernels are asymmetric, so a
// transposed or unrotated kernel moves the result.
TEST_F(RendererRegressionTests, LargeConvolveKernelsMatchAcrossBackends) {
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  constexpr std::array<LargeConvolveCase, 8> kCases{{
      // Default divisor: the kernel sum, 5.
      {"order_6_defaults", "6", 36, {{{0, 1}, {7, 2}, {20, -1}, {29, 2}, {35, 1}}}, ""},
      {"row_of_26_none", "26 1", 26, {{{0, 1}, {3, 1}, {25, 1}}}, R"svg(edgeMode="none")svg"},
      {"order_7_offset_target_divisor_bias",
       "7",
       49,
       {{{2, 1}, {10, 2}, {40, -1}, {48, 1}}},
       R"svg(edgeMode="none" targetX="1" targetY="5" divisor="5" bias="0.2")svg"},
      {"order_9_wrap", "9", 81, {{{1, 2}, {13, -1}, {44, 1}, {70, 1}}}, R"svg(edgeMode="wrap")svg"},
      {"tall_3_by_9_preserve_alpha",
       "3 9",
       27,
       {{{0, 1}, {5, 1}, {14, 2}, {26, 1}}},
       R"svg(preserveAlpha="true" divisor="15")svg"},
      {"wide_9_by_3_corner_target_negative_bias",
       "9 3",
       27,
       {{{0, 1}, {4, 1}, {17, 1}, {26, 2}}},
       R"svg(edgeMode="none" targetX="8" targetY="0" bias="-0.2")svg"},
      {"wide_12_by_5_preserve_alpha_wrap_divisor",
       "12 5",
       60,
       {{{3, 2}, {11, 1}, {30, 4}, {47, -1}, {59, 2}}},
       R"svg(edgeMode="wrap" preserveAlpha="true" divisor="15")svg"},
      {"order_16_duplicate_bias",
       "16",
       256,
       {{{0, 1}, {37, 2}, {100, -2}, {200, 1}, {255, 1}}},
       R"svg(edgeMode="duplicate" bias="0.2")svg"},
  }};
  constexpr std::string_view kPreserveAlpha = R"svg(preserveAlpha="true")svg";
  for (const LargeConvolveCase& testCase : kCases) {
    SCOPED_TRACE(testCase.name);
    if (const std::size_t at = testCase.attributes.find(kPreserveAlpha);
        at != std::string_view::npos) {
      // Premise: the divisor differs from the kernel sum, so convolved alpha is not 1 and
      // preserveAlpha changes the result.
      std::string withoutFlag(testCase.attributes);
      withoutFlag.replace(at, kPreserveAlpha.size(), R"svg(preserveAlpha="false")svg");
      LargeConvolveCase convolvedAlpha = testCase;
      convolvedAlpha.attributes = withoutFlag;
      ExpectBitmapsDiffer(RenderLargeConvolve(testCase, RendererBackend::TinySkia),
                          RenderLargeConvolve(convolvedAlpha, RendererBackend::TinySkia),
                          "large_convolve_preserve_alpha_matters_" + std::string(testCase.name));
    }
    const RendererBitmap geode = RenderLargeConvolve(testCase, RendererBackend::Geode);
    // The defect rendered these kernels as transparent black on Geode only.
    AssertVisibleFixture(geode, "large_convolve_geode_" + std::string(testCase.name));
    editor::tests::CompareBitmapToBitmap(
        geode, RenderLargeConvolve(testCase, RendererBackend::TinySkia),
        "large_convolve_cpu_vs_geode_" + std::string(testCase.name),
        editor::tests::PixelmatchIdentityParams());
  }
}

// Removing an over-limit `order` restores the default 3x3 order, so the filter renders again.
TEST_F(RendererRegressionTests, FilterConvolveOrderRemovalClearsLimitRejection) {
  SVGDocument document = instantiateSubtree(
      ShiftedPrimitiveFilter(
          R"svg(<feConvolveMatrix id="k" order="65" kernelMatrix="0 0 0 0 1 0 0 0 0"/>)svg") +
          R"svg(<rect x="4" y="4" width="8" height="8" fill="seagreen" filter="url(#f)"/>
          <rect x="72" y="4" width="8" height="8" fill="lime"/>)svg",
      {}, Vector2i(84, 16));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(document, ActiveRendererBackend()), RenderPrimitiveLimitOracle({}),
      "convolve_order_removal_before", editor::tests::PixelmatchIdentityParams());

  auto convolve = document.querySelector("#k");
  ASSERT_TRUE(convolve.has_value());
  convolve->removeAttribute(xml::XMLQualifiedNameRef("order"));
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       RenderPrimitiveLimitOracle({"36"}),
                                       "convolve_order_removal_after",
                                       editor::tests::PixelmatchIdentityParams());
}

// A valid animated order replaces an over-limit base order while it runs, and the base order is
// rejected again once the animation ends.
TEST_F(RendererRegressionTests, FilterConvolveAnimatedOrderOverridesLimitRejection) {
  SVGDocument document = instantiateSubtree(
      ShiftedPrimitiveFilter(R"svg(<feConvolveMatrix order="65" kernelMatrix="1">
            <set attributeName="order" to="1" dur="1s"/></feConvolveMatrix>)svg") +
          R"svg(<rect x="4" y="4" width="8" height="8" fill="seagreen" filter="url(#f)"/>
          <rect x="72" y="4" width="8" height="8" fill="lime"/>)svg",
      {}, Vector2i(84, 16));
  document.setTime(0.5);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       RenderPrimitiveLimitOracle({"36"}),
                                       "convolve_animated_order_active",
                                       editor::tests::PixelmatchIdentityParams());
  document.setTime(2);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(document, ActiveRendererBackend()), RenderPrimitiveLimitOracle({}),
      "convolve_animated_order_ended", editor::tests::PixelmatchIdentityParams());
}

/// Filters that move the backdrop 32 units right. `pass` and `widePass` leave their input
/// unchanged, and `margin` moves the backdrop; `margin` and `widePass` have regions that reach past
/// the canvas's top-left corner, so their filter rasters carry an input margin.
constexpr std::string_view kBackdropFilters = R"svg(
  <filter id="bgAlpha" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
    <feOffset in="BackgroundAlpha" dx="32"/>
  </filter>
  <filter id="bgImage" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
    <feOffset in="BackgroundImage" dx="32"/>
  </filter>
  <filter id="pass" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
    <feOffset dx="0"/>
  </filter>
  <filter id="margin" filterUnits="userSpaceOnUse" x="-32" y="-32" width="128" height="128">
    <feOffset in="BackgroundImage" dx="32"/>
  </filter>
  <filter id="widePass" filterUnits="userSpaceOnUse" x="-32" y="-32" width="128" height="128">
    <feOffset dx="-8"/><feOffset dx="8"/>
  </filter>)svg";

/// Renders \p body after \ref kBackdropFilters on a 64x64 canvas with the configured backend.
///
/// Oracles draw the expected copy explicitly and keep the case's isolation group. Inside a group
/// the copy goes through `pass`, so a filter result composites over the group's earlier content
/// the same way in the case and its oracle.
RendererBitmap RenderBackdropCase(std::string_view body) {
  SVGDocument document =
      instantiateSubtree(std::string(kBackdropFilters) + std::string(body), {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

RendererBitmap RenderTinySkiaClipCase(std::string_view body, Vector2i viewport = Vector2i(64, 64)) {
  SVGDocument document = instantiateSubtree(body, {}, viewport);
  return RenderDocumentWithBackend(document, RendererBackend::TinySkia);
}

TEST_F(RendererRegressionTests, CoincidentClipAndFillEdgesHaveSingleCoverage) {
  const RendererBitmap expected =
      RenderTinySkiaClipCase(R"svg(<rect x="8" y="8.5" width="24" height="17" fill="black"/>)svg");
  const RendererBitmap clipPath = RenderTinySkiaClipCase(R"svg(
    <clipPath id="box"><rect x="8" y="8.5" width="24" height="17"/></clipPath>
    <g clip-path="url(#box)"><rect x="4" y="8.5" width="28" height="17"/></g>)svg");
  const RendererBitmap viewport = RenderTinySkiaClipCase(R"svg(
    <svg x="8" y="8.5" width="24" height="17" overflow="hidden">
      <rect width="24" height="17"/>
    </svg>)svg");
  EXPECT_THAT(PixelAt(expected, 16, 8), testing::ElementsAre(0, 0, 0, 128));
  editor::tests::CompareBitmapToBitmap(clipPath, expected, "coincident_clip_path",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(viewport, expected, "coincident_viewport_clip",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CoincidentRectangularClipKeepsFilledPathCoverage) {
  constexpr std::string_view kClip =
      R"svg(<clipPath id="c"><rect x="8.25" y="8.5" width="13" height="15"/></clipPath>)svg";
  struct Scene {
    std::string_view label;
    std::string_view clipped;
    std::string_view expected;
  };
  constexpr std::string_view kClippedTriangle =
      R"svg(<path d="M8.25 8.5 H21.25 V11.25 L14 18.5 L8.25 12.75 Z"/>)svg";
  const std::array scenes{
      Scene{"triangle_crosses_both_vertical_clip_edges",
            R"svg(<path d="M4 8.5 H24 L14 18.5 Z" clip-path="url(#c)"/>)svg", kClippedTriangle},
      Scene{"translated_triangle_crosses_clip",
            R"svg(<g clip-path="url(#c)">
                    <path d="M2 6.5 H22 L12 16.5 Z" transform="translate(2 2)"/>
                  </g>)svg",
            kClippedTriangle},
      Scene{"curved_fill_crosses_left_clip_edge",
            R"svg(<path d="M4 8.5 H20 V14.5 Q18 18.5 10 18.5 H4 Z" clip-path="url(#c)"/>)svg",
            R"svg(<path d="M8.25 8.5 H20 V14.5 Q18 18.5 10 18.5 H8.25 Z"/>)svg"},
      Scene{
          "even_odd_hole_keeps_its_winding",
          R"svg(<path fill-rule="evenodd" d="M4 8.5 H24 V18.5 H4 Z M12 10 H16 V16 H12 Z"
                        clip-path="url(#c)"/>)svg",
          R"svg(<path fill-rule="evenodd" d="M8.25 8.5 H21.25 V18.5 H8.25 Z M12 10 H16 V16 H12 Z"/>)svg"},
  };
  for (const Scene& scene : scenes) {
    SCOPED_TRACE(scene.label);
    editor::tests::CompareBitmapToBitmap(
        RenderTinySkiaClipCase(std::string(kClip) + std::string(scene.clipped)),
        RenderTinySkiaClipCase(scene.expected), scene.label,
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, FractionalClipKeepsShallowTriangleCoverage) {
  constexpr std::string_view kClip =
      R"svg(<clipPath id="c"><rect x="8.25" y="8.5" width="27.5" height="30.75"/></clipPath>)svg";
  // Line intersections with x=35.75 and y=39.25 give the visible polygon in both cases.
  constexpr std::string_view kIntersection =
      R"svg(<path d="M35.75 21.4270833333 L34 21.5 L32.2070707071 39.25 H35.75 Z"/>)svg";
  struct Scene {
    std::string_view label;
    std::string_view path;
    int height;
  };
  const std::array scenes{
      Scene{"shallow_triangle_fractional_clip",
            R"svg(<path d="M70 20 L34 21.5 L29 71 Z" clip-path="url(#c)"/>)svg", 64},
      Scene{"reversed_shallow_triangle_fractional_clip",
            R"svg(<path d="M29 71 L34 21.5 L70 20 Z" clip-path="url(#c)"/>)svg", 64},
      // Extend the left edge along the original line far below the same device clip.
      Scene{"tall_shallow_triangle_fractional_clip",
            R"svg(<path d="M70 20 L34 21.5 L-606 6357.5 Z" clip-path="url(#c)"/>)svg", 6400},
  };
  for (const Scene& scene : scenes) {
    SCOPED_TRACE(scene.label);
    const Vector2i viewport(64, scene.height);
    editor::tests::CompareBitmapToBitmap(
        RenderTinySkiaClipCase(std::string(kClip) + std::string(scene.path), viewport),
        RenderTinySkiaClipCase(kIntersection, viewport), scene.label,
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, RectangularAaClipFollowsTheRasterTile) {
  const auto render = [](std::string_view body) {
    SVGDocument document = instantiateSubtree(body, {}, Vector2i(8210, 32));
    return RenderDocumentWithBackend(document, RendererBackend::TinySkia);
  };
  const RendererBitmap actual = render(R"svg(
    <clipPath id="c"><rect x="8188.25" y="8.5" width="13" height="15"/></clipPath>
    <path d="M8184 8.5 H8204 L8194 18.5 Z" clip-path="url(#c)"/>)svg");
  const RendererBitmap expected = render(R"svg(
    <path d="M8188.25 8.5 H8201.25 V11.25 L8194 18.5 L8188.25 12.75 Z"/>)svg");
  ASSERT_THAT(actual.dimensions, testing::Eq(Vector2i(8210, 32)));
  EXPECT_THAT(PixelAt(expected, 8192, 8), testing::ElementsAre(0, 0, 0, 128));
  editor::tests::CompareBitmapToBitmap(actual, expected, "rectangular_clip_crosses_tile",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, RectangularViewportClipInsideOpacityLayerKeepsCoverage) {
  const RendererBitmap expected = RenderTinySkiaClipCase(R"svg(
    <g opacity="0.8"><rect x="8" y="8.5" width="24" height="17"/></g>)svg");
  const RendererBitmap viewport = RenderTinySkiaClipCase(R"svg(
    <g opacity="0.8"><svg x="8" y="8.5" width="24" height="17" overflow="hidden">
      <rect width="24" height="17"/>
    </svg></g>)svg");
  EXPECT_THAT(PixelAt(expected, 16, 8), testing::ElementsAre(0, 0, 0, 102));
  editor::tests::CompareBitmapToBitmap(viewport, expected, "coincident_clip_in_opacity_layer",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FractionalRectangularClipUsesGeometricIntersection) {
  struct Scene {
    std::string_view label;
    std::string_view clipped;
    std::string_view expected;
  };
  const std::array scenes{
      Scene{"partial",
            R"svg(<clipPath id="c"><rect x="8.25" y="7.75" width="11" height="5"/></clipPath>
                  <rect x="7.75" y="8.25" width="10.5" height="6" clip-path="url(#c)"/>)svg",
            R"svg(<rect x="8.25" y="8.25" width="10" height="4.5"/>)svg"},
      Scene{"disjoint_inside_one_pixel",
            R"svg(<clipPath id="c"><rect x="8.625" y="8" width="0.25" height="4"/></clipPath>
                  <rect x="8.125" y="8" width="0.25" height="4" clip-path="url(#c)"/>)svg",
            ""},
      Scene{"disjoint_path_inside_one_pixel",
            R"svg(<clipPath id="c"><rect x="8.625" y="8" width="0.25" height="4"/></clipPath>
                  <path d="M8.125 8 H8.375 V12 H8.125 Z" clip-path="url(#c)"/>)svg",
            ""},
      Scene{"object_bounding_box_under_reflection",
            R"svg(<clipPath id="c" clipPathUnits="objectBoundingBox">
                    <rect x="0.125" y="0.1875" width="0.5" height="0.5"/>
                  </clipPath>
                  <path d="M4.25 8.5 H36.25 V20.5 H4.25 Z" transform="matrix(-1 0 0 1 40.5 0)"
                        clip-path="url(#c)"/>)svg",
            R"svg(<path d="M16.25 10.75 H32.25 V16.75 H16.25 Z"/>)svg"},
      Scene{"crossed_nested_clips",
            R"svg(<clipPath id="a"><rect x="8.25" y="4" width="9.5" height="20"/></clipPath>
                  <clipPath id="b"><rect x="4" y="8.5" width="20" height="3"/></clipPath>
                  <g clip-path="url(#a)"><g clip-path="url(#b)">
                  <rect x="8.25" y="8.5" width="9.5" height="8"/>
                  </g></g>)svg",
            R"svg(<rect x="8.25" y="8.5" width="9.5" height="3"/>)svg"},
  };
  for (const Scene& scene : scenes) {
    SCOPED_TRACE(scene.label);
    editor::tests::CompareBitmapToBitmap(RenderTinySkiaClipCase(scene.clipped),
                                         RenderTinySkiaClipCase(scene.expected), scene.label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, NonRectangularClipsKeepTheirGeometry) {
  editor::tests::CompareBitmapToBitmap(RenderTinySkiaClipCase(R"svg(
        <clipPath id="c"><rect x="8" y="8" width="8" height="8" transform="rotate(30 12 12)"/></clipPath>
        <rect x="2" y="2" width="21" height="21" clip-path="url(#c)"/>)svg"),
                                       RenderTinySkiaClipCase(R"svg(
        <rect x="8" y="8" width="8" height="8" transform="rotate(30 12 12)"/>)svg"),
                                       "rotated_rect_clip",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(RenderTinySkiaClipCase(R"svg(
        <clipPath id="c"><rect x="8" y="8" width="4" height="8"/>
        <rect x="16" y="8" width="4" height="8"/></clipPath>
        <rect x="2" y="2" width="21" height="21" clip-path="url(#c)"/>)svg"),
                                       RenderTinySkiaClipCase(R"svg(
        <rect x="8" y="8" width="4" height="8"/>
        <rect x="16" y="8" width="4" height="8"/>)svg"),
                                       "compound_rect_clip",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, RectangularClipPreservesTheOriginalPaintCoordinates) {
  const RendererBitmap actual = RenderTinySkiaClipCase(R"svg(
    <linearGradient id="g"><stop stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient>
    <clipPath id="c"><rect x="8.25" y="7.75" width="12.5" height="10"/></clipPath>
    <rect x="4" y="8.5" width="24" height="7" fill="url(#g)" clip-path="url(#c)"/>)svg");
  const RendererBitmap expected = RenderTinySkiaClipCase(R"svg(
    <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="4" x2="28" y1="0" y2="0">
      <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
    </linearGradient>
    <rect x="8.25" y="8.5" width="12.5" height="7" fill="url(#g)"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "clipped_original_gradient_mapping",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests,
       SharedAndNestedClipPathsRenderIdenticallyAcrossUnitsTransformsAndGroups) {
  {
    const RendererBitmap actual = RenderReferenceContract(R"svg(
      <defs>
        <clipPath id="sharedObb" clipPathUnits="objectBoundingBox">
          <path d="M0 0 H1 V1 H0 Z M0.25 0.25 H0.75 V0.75 H0.25 Z" clip-rule="evenodd"/>
        </clipPath>
        <clipPath id="sharedUser">
          <rect x="4" y="30" width="12" height="24"/>
          <rect x="18" y="36" width="12" height="18"/>
        </clipPath>
      </defs>
      <rect x="4" y="4" width="24" height="16" fill="#00a86b" clip-path="url(#sharedObb)"/>
      <rect x="0" y="0" width="20" height="20" transform="translate(36 6) scale(1 2)"
            fill="#1d4ed8" clip-path="url(#sharedObb)"/>
      <g clip-path="url(#sharedUser)">
        <rect x="0" y="28" width="32" height="32" fill="#e11d48"/>
        <rect x="10" y="42" width="24" height="16" fill="#f59e0b"/>
      </g>
    )svg");
    const RendererBitmap expected = RenderReferenceContract(R"svg(
      <rect x="4" y="4" width="24" height="4" fill="#00a86b"/>
      <rect x="4" y="16" width="24" height="4" fill="#00a86b"/>
      <rect x="4" y="8" width="6" height="8" fill="#00a86b"/>
      <rect x="22" y="8" width="6" height="8" fill="#00a86b"/>
      <rect x="36" y="6" width="20" height="10" fill="#1d4ed8"/>
      <rect x="36" y="36" width="20" height="10" fill="#1d4ed8"/>
      <rect x="36" y="16" width="5" height="20" fill="#1d4ed8"/>
      <rect x="51" y="16" width="5" height="20" fill="#1d4ed8"/>
      <rect x="4" y="30" width="12" height="24" fill="#e11d48"/>
      <rect x="18" y="36" width="12" height="18" fill="#e11d48"/>
      <rect x="10" y="42" width="6" height="12" fill="#f59e0b"/>
      <rect x="18" y="42" width="12" height="12" fill="#f59e0b"/>
    )svg");
    ExpectVisibleBitmap(expected, "shared_obb_and_group_clip_expected_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected, "shared_obb_and_group_clip",
                                         editor::tests::PixelmatchIdentityParams());
  }

  {
    const RendererBitmap actual = RenderReferenceContract(R"svg(
      <defs>
        <clipPath id="gate">
          <rect x="8" y="8" width="48" height="48"/>
        </clipPath>
        <clipPath id="halfObb" clipPathUnits="objectBoundingBox">
          <rect x="0" y="0.5" width="1" height="0.5"/>
        </clipPath>
        <clipPath id="shiftedBand" transform="translate(4 0)">
          <rect x="0" y="0" width="20" height="64"/>
        </clipPath>
        <clipPath id="outer" clip-path="url(#gate)">
          <rect x="4" y="4" width="24" height="32" clip-path="url(#halfObb)"/>
          <rect x="0" y="0" width="32" height="52" transform="translate(28 6)"
                clip-path="url(#shiftedBand)"/>
        </clipPath>
      </defs>
      <rect x="0" y="0" width="64" height="28" fill="#0284c7" clip-path="url(#outer)"/>
      <rect x="0" y="28" width="64" height="36" fill="#16a34a" clip-path="url(#outer)"/>
    )svg");
    const RendererBitmap expected = RenderReferenceContract(R"svg(
      <rect x="8" y="20" width="20" height="8" fill="#0284c7"/>
      <rect x="32" y="8" width="20" height="20" fill="#0284c7"/>
      <rect x="8" y="28" width="20" height="8" fill="#16a34a"/>
      <rect x="32" y="28" width="20" height="28" fill="#16a34a"/>
    )svg");
    ExpectVisibleBitmap(expected, "nested_user_and_obb_group_clip_expected_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected, "nested_user_and_obb_group_clip",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TransparentFilteredSiblingPreservesOpaqueLayerPixels) {
  const RendererBitmap expected = RenderBackdropCase(R"svg(
    <rect width="57" height="40" fill="seagreen"/>)svg");
  const RendererBitmap actual = RenderBackdropCase(R"svg(
    <filter id="transparent" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
      <feFlood flood-opacity="0"/>
    </filter>
    <g style="isolation:isolate">
      <rect width="57" height="40" fill="seagreen"/>
      <rect width="64" height="64" filter="url(#transparent)"/>
    </g>)svg");
  EXPECT_THAT(PixelAt(actual, 25, 20), testing::ElementsAre(46, 139, 87, 255));
  editor::tests::CompareBitmapToBitmap(actual, expected, "transparent_filtered_sibling",
                                       editor::tests::PixelmatchIdentityParams());
}

// BackgroundAlpha is the alpha of what the enclosing isolation group painted before the filtered
// element. The blue square painted outside the group is not part of that backdrop, and the
// filtered element's own red square is replaced by the filter result.
TEST_F(RendererRegressionTests, FilterBackgroundAlphaReadsIsolationGroupBackdrop) {
  const RendererBitmap actual = RenderBackdropCase(R"svg(
    <rect x="4" y="40" width="12" height="12" fill="blue"/>
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="24" y="44" width="8" height="8" fill="red" filter="url(#bgAlpha)"/>
    </g>)svg");
  ExpectVisibleBitmap(actual, "background_alpha_visible");
  editor::tests::CompareBitmapToBitmap(actual, RenderBackdropCase(R"svg(
    <rect x="4" y="40" width="12" height="12" fill="blue"/>
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="36" y="4" width="16" height="16" fill="black" filter="url(#pass)"/>
    </g>)svg"),
                                       "background_alpha_isolation_group",
                                       editor::tests::PixelmatchIdentityParams());
}

// BackgroundAlpha is BackgroundImage with its colors zeroed, including where a blur spreads its
// edges into partial alpha.
TEST_F(RendererRegressionTests, FilterBackgroundAlphaMatchesBackgroundImageAlpha) {
  const auto render = [](std::string_view input, std::string_view toAlpha) {
    SVGDocument document = instantiateSubtree(
        std::string(R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64"
                                  height="64"><feOffset in=")svg") +
            std::string(input) + R"svg(" dx="28"/>)svg" + std::string(toAlpha) +
            R"svg(<feGaussianBlur stdDeviation="3"/></filter>
            <g style="isolation:isolate">
              <rect x="6" y="10" width="20" height="40" fill="seagreen"/>
              <rect x="40" y="40" width="8" height="8" fill="red" filter="url(#f)"/>
            </g>)svg",
        {}, Vector2i(64, 64));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  const RendererBitmap alpha = render("BackgroundAlpha", "");
  ExpectVisibleBitmap(alpha, "background_alpha_blur_visible");
  // The moved backdrop is opaque black well inside its blurred edges, so neither render is empty.
  EXPECT_THAT(PixelAt(alpha, 44, 30), testing::ElementsAre(0, 0, 0, 255));
  editor::tests::CompareBitmapToBitmap(
      alpha,
      render("BackgroundImage",
             R"svg(<feColorMatrix values="0 0 0 0 0  0 0 0 0 0  0 0 0 0 0  0 0 0 1 0"/>)svg"),
      "background_alpha_matches_image_alpha", editor::tests::PixelmatchIdentityParams());
}

// BackgroundImage is the same backdrop with its colors.
TEST_F(RendererRegressionTests, FilterBackgroundImageReadsIsolationGroupBackdrop) {
  const RendererBitmap actual = RenderBackdropCase(R"svg(
    <rect x="4" y="40" width="12" height="12" fill="blue"/>
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="24" y="44" width="8" height="8" fill="red" filter="url(#bgImage)"/>
    </g>)svg");
  ExpectVisibleBitmap(actual, "background_image_visible");
  editor::tests::CompareBitmapToBitmap(actual, RenderBackdropCase(R"svg(
    <rect x="4" y="40" width="12" height="12" fill="blue"/>
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="36" y="4" width="16" height="16" fill="seagreen" filter="url(#pass)"/>
    </g>)svg"),
                                       "background_image_isolation_group",
                                       editor::tests::PixelmatchIdentityParams());
}

// Without an isolating ancestor the backdrop is everything the root group painted before the
// filtered element, and nothing painted after it.
TEST_F(RendererRegressionTests, FilterBackgroundImageWithoutIsolationReadsEarlierRootContent) {
  const RendererBitmap actual = RenderBackdropCase(R"svg(
    <rect x="4" y="40" width="12" height="12" fill="blue"/>
    <g>
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="24" y="44" width="8" height="8" fill="red" filter="url(#bgImage)"/>
    </g>
    <rect x="4" y="24" width="8" height="8" fill="orange"/>)svg");
  ExpectVisibleBitmap(actual, "background_root_visible");
  editor::tests::CompareBitmapToBitmap(actual, RenderBackdropCase(R"svg(
    <rect x="4" y="40" width="12" height="12" fill="blue"/>
    <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
    <rect x="36" y="40" width="12" height="12" fill="blue"/>
    <rect x="36" y="4" width="16" height="16" fill="seagreen"/>
    <rect x="4" y="24" width="8" height="8" fill="orange"/>)svg"),
                                       "background_image_root_group",
                                       editor::tests::PixelmatchIdentityParams());
}

// The filtered element's own opacity group and later filter stages wrap the filter, but the
// backdrop is still the one beneath the element: neither of them starts a new, empty backdrop.
TEST_F(RendererRegressionTests, FilterBackgroundImageIgnoresElementOwnLayers) {
  const RendererBitmap actual = RenderBackdropCase(R"svg(
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="24" y="44" width="8" height="8" fill="red" opacity="0.5"
            filter="url(#bgImage) url(#pass)"/>
    </g>)svg");
  ExpectVisibleBitmap(actual, "background_own_layers_visible");
  editor::tests::CompareBitmapToBitmap(actual, RenderBackdropCase(R"svg(
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="36" y="4" width="16" height="16" fill="seagreen" opacity="0.5"
            filter="url(#pass)"/>
    </g>)svg"),
                                       "background_image_own_layers",
                                       editor::tests::PixelmatchIdentityParams());

  // An outer stage with an input margin moves its capture's contents; the inner stage's backdrop
  // must be placed past that margin as well as its own.
  const RendererBitmap wrapped = RenderBackdropCase(R"svg(
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="24" y="44" width="8" height="8" fill="red" filter="url(#bgImage) url(#widePass)"/>
    </g>)svg");
  ExpectVisibleBitmap(wrapped, "background_outer_margin_stage_visible");
  editor::tests::CompareBitmapToBitmap(wrapped, RenderBackdropCase(R"svg(
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="36" y="4" width="16" height="16" fill="seagreen"
            filter="url(#pass) url(#widePass)"/>
    </g>)svg"),
                                       "background_image_outer_margin_stage",
                                       editor::tests::PixelmatchIdentityParams());
}

// A filter region past the canvas's top-left corner gives the filter raster an input margin; the
// backdrop must be placed in that raster at the same offset as the source graphic.
TEST_F(RendererRegressionTests, FilterBackgroundImageWithInputMarginKeepsBackdropAligned) {
  const RendererBitmap actual = RenderBackdropCase(R"svg(
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="24" y="44" width="8" height="8" fill="red" filter="url(#margin)"/>
    </g>)svg");
  ExpectVisibleBitmap(actual, "background_margin_visible");
  editor::tests::CompareBitmapToBitmap(actual, RenderBackdropCase(R"svg(
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="36" y="4" width="16" height="16" fill="seagreen" filter="url(#pass)"/>
    </g>)svg"),
                                       "background_image_input_margin",
                                       editor::tests::PixelmatchIdentityParams());
}

// The filtered element's mask is one of its own layers, so the backdrop is still the group's.
TEST_F(RendererRegressionTests, FilterBackgroundImageUnderElementMaskReadsGroupBackdrop) {
  constexpr std::string_view kMask = R"svg(
    <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
      <rect width="64" height="64" fill="white"/>
    </mask>)svg";
  const RendererBitmap actual = RenderBackdropCase(std::string(kMask) + R"svg(
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="24" y="44" width="8" height="8" fill="red" mask="url(#m)" filter="url(#bgImage)"/>
    </g>)svg");
  ExpectVisibleBitmap(actual, "background_mask_visible");
  editor::tests::CompareBitmapToBitmap(actual, RenderBackdropCase(std::string(kMask) + R"svg(
    <g style="isolation:isolate">
      <rect x="4" y="4" width="16" height="16" fill="seagreen"/>
      <rect x="36" y="4" width="16" height="16" fill="seagreen" mask="url(#m)"
            filter="url(#pass)"/>
    </g>)svg"),
                                       "background_image_element_mask",
                                       editor::tests::PixelmatchIdentityParams());
}

// An ancestor filter is the isolation group: its capture holds the backdrop, moved by the input
// margin its region gives it past the canvas's top-left corner. The element's own opacity layer
// sits between that capture and the filter in the second case.
TEST_F(RendererRegressionTests, FilterBackgroundImageInsideAncestorFilterWithInputMargin) {
  constexpr std::string_view kAncestorFilter = R"svg(
    <filter id="wide" filterUnits="userSpaceOnUse" x="-32" y="-32" width="128" height="128">
      <feOffset dx="-8"/><feOffset dx="8"/>
    </filter>)svg";
  for (const std::string_view opacity : {"1", "0.5"}) {
    SCOPED_TRACE(opacity);
    const RendererBitmap actual = RenderBackdropCase(std::string(kAncestorFilter) + R"svg(
      <rect x="4" y="40" width="12" height="12" fill="blue"/>
      <g filter="url(#wide)">
        <rect x="12" y="4" width="16" height="16" fill="seagreen"/>
        <rect x="24" y="44" width="8" height="8" fill="red" filter="url(#bgImage)" opacity=")svg" +
                                                     std::string(opacity) + R"svg("/>
      </g>)svg");
    ExpectVisibleBitmap(actual, "background_ancestor_filter_visible");
    editor::tests::CompareBitmapToBitmap(actual,
                                         RenderBackdropCase(std::string(kAncestorFilter) + R"svg(
      <rect x="4" y="40" width="12" height="12" fill="blue"/>
      <g filter="url(#wide)">
        <rect x="12" y="4" width="16" height="16" fill="seagreen"/>
        <rect x="44" y="4" width="16" height="16" fill="seagreen" filter="url(#pass)" opacity=")svg" +
                                                            std::string(opacity) + R"svg("/>
      </g>)svg"),
                                         "background_image_ancestor_filter_" + std::string(opacity),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, UnitlessPresentationAttributeBlurUsesUserUnits) {
  const auto render = [](std::string_view filter) {
    const std::string markup =
        R"svg(<rect x="20" y="20" width="40" height="40" fill="seagreen" filter=")svg" +
        std::string(filter) + R"svg("/>)svg";
    SVGDocument document = instantiateSubtree(markup, {}, Vector2i(80, 80));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  const RendererBitmap unitless = render("blur(4)");
  const RendererBitmap px = render("blur(4px)");
  const RendererBitmap plain = render("none");

  ExpectVisibleBitmap(unitless, "unitless_blur_visible");
  ExpectBitmapsIdentical(unitless, px, "unitless_blur_matches_px");
  ExpectBitmapsDiffer(unitless, plain, "unitless_blur_changes_pixels");
  EXPECT_THAT(PixelAt(unitless, 16, 40)[3], testing::Gt(0));
  EXPECT_EQ(PixelAt(plain, 16, 40)[3], 0);
}

TEST_F(RendererRegressionTests, UnitlessStylesheetBlurIsIgnored) {
  SVGDocument styled = instantiateSubtree(
      R"svg(<style>rect { filter: blur(4); }</style>
             <rect x="20" y="20" width="40" height="40" fill="seagreen"/>)svg",
      {}, Vector2i(80, 80));
  SVGDocument plain =
      instantiateSubtree(R"svg(<rect x="20" y="20" width="40" height="40" fill="seagreen"/>)svg",
                         {}, Vector2i(80, 80));

  const RendererBitmap actual = RenderDocumentWithBackend(styled, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(plain, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "invalid_stylesheet_filter_visible");
  ExpectBitmapsIdentical(actual, expected, "invalid_stylesheet_filter_ignored");
  EXPECT_EQ(PixelAt(actual, 16, 40)[3], 0);
}

// An feImage that references an element renders that element in the user space of the filtered
// element, so the filtered element's transform also applies to the referenced content. The filter
// region starts at the user-space origin, so the referenced content is not offset by it. The red
// filtered content is fully replaced by the feImage result.
RendererBitmap RenderFeImageFragment(std::string_view hostTransform, std::string_view hostRect,
                                     std::string_view sourceRect) {
  const std::string markup =
      R"svg(<defs>
      <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="200">
        <feImage href="#src"/>
      </filter>
      <rect id="src" )svg" +
      std::string(sourceRect) + R"svg( fill="lime"/>
    </defs>
    <g transform=")svg" +
      std::string(hostTransform) + R"svg(" filter="url(#f)"><rect )svg" + std::string(hostRect) +
      R"svg( fill="red"/></g>)svg";
  SVGDocument document = instantiateSubtree(markup, {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

// The untransformed filtered element is the oracle: its referenced content already sits where the
// transformed case must place it, and both cases resample the fragment at whole-pixel offsets.
TEST_F(RendererRegressionTests, FeImageFragmentFollowsTranslatedFilteredElement) {
  const RendererBitmap expected =
      RenderFeImageFragment("translate(0 0)", R"svg(x="24" y="24" width="32" height="32")svg",
                            R"svg(x="32" y="32" width="16" height="16")svg");
  ExpectVisibleBitmap(expected, "fe_image_translated_expected_visible");
  EXPECT_THAT(PixelAt(expected, 40, 40), test::RgbaEq(0, 255, 0, 255));

  const RendererBitmap actual =
      RenderFeImageFragment("translate(24 24)", R"svg(width="32" height="32")svg",
                            R"svg(x="8" y="8" width="16" height="16")svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "fe_image_fragment_translated_host",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FeImageFragmentOutsideCanvasBeforeHostTransformIsVisible) {
  // Before the host transform, both the filtered content and the referenced content lie entirely
  // beyond the 64x64 canvas; the host transform brings the referenced content onto the canvas.
  const RendererBitmap expected =
      RenderFeImageFragment("translate(0 0)", R"svg(width="48" height="48")svg",
                            R"svg(x="8" y="8" width="16" height="16")svg");
  ExpectVisibleBitmap(expected, "fe_image_offcanvas_expected_visible");
  EXPECT_THAT(PixelAt(expected, 16, 16), test::RgbaEq(0, 255, 0, 255));

  const RendererBitmap actual =
      RenderFeImageFragment("translate(-96 -96)", R"svg(x="96" y="96" width="48" height="48")svg",
                            R"svg(x="104" y="104" width="16" height="16")svg");
  editor::tests::CompareBitmapToBitmap(actual, expected,
                                       "fe_image_fragment_offcanvas_before_host_transform",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FeImageFragmentFollowsScaledFilteredElement) {
  // translate(8 8) scale(2) maps the referenced 8x8 square to device pixels 8 through 24.
  const RendererBitmap actual =
      RenderFeImageFragment("translate(8 8) scale(2)", R"svg(width="16" height="16")svg",
                            R"svg(width="8" height="8")svg");
  ExpectVisibleBitmap(actual, "fe_image_scaled_visible");
  EXPECT_THAT(PixelAt(actual, 16, 16), test::RgbaEq(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actual, 12, 12), test::RgbaEq(0, 255, 0, 255));
  EXPECT_EQ(PixelAt(actual, 4, 4)[3], 0);
  EXPECT_EQ(PixelAt(actual, 40, 40)[3], 0);
}

RendererBitmap RenderFeImageCase(std::string_view markup, Vector2i canvasSize) {
  SVGDocument document = instantiateSubtree(markup, {}, canvasSize);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// Renders a complete document whose root sets its own size and viewBox.
RendererBitmap RenderFeImageDocument(std::string_view svg) {
  SVGDocument document = ParseSvg(svg);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

TEST_F(RendererRegressionTests, FeImageFragmentFollowsRotatedFilteredElement) {
  // rotate(180 32 32) maps the referenced square at user 8..24 to device pixels 40..56, through
  // the general (non-axis-aligned) fragment placement path.
  const RendererBitmap actual = RenderFeImageCase(
      R"svg(<defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="200">
          <feImage href="#src"/>
        </filter>
        <rect id="src" x="8" y="8" width="16" height="16" fill="lime"/>
      </defs>
      <g transform="rotate(180 32 32)" filter="url(#f)">
        <rect width="64" height="64" fill="red"/>
      </g>)svg",
      Vector2i(64, 64));
  ExpectVisibleBitmap(actual, "fe_image_rotated_visible");
  EXPECT_THAT(PixelAt(actual, 48, 48), test::RgbaEq(0, 255, 0, 255));
  EXPECT_EQ(PixelAt(actual, 16, 16)[3], 0);
  EXPECT_EQ(PixelAt(actual, 32, 32)[3], 0);
}

TEST_F(RendererRegressionTests, FeImageFragmentFollowsTranslatedFilteredElementUnderViewBoxOrigin) {
  const auto render = [](std::string_view hostTransform, std::string_view sourceXY) {
    return RenderFeImageDocument(
        std::string(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="10 10 64 64">
          <defs>
            <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="200">
              <feImage href="#src"/>
            </filter>
            <rect id="src" )svg") +
        std::string(sourceXY) + R"svg( width="16" height="16" fill="lime"/>
          </defs>
          <g transform=")svg" +
        std::string(hostTransform) +
        R"svg(" filter="url(#f)"><rect x="10" y="10" width="64" height="64" fill="red"/></g>
        </svg>)svg");
  };
  const RendererBitmap expected = render("translate(0 0)", R"svg(x="36" y="36")svg");
  ExpectVisibleBitmap(expected, "fe_image_viewbox_expected_visible");
  EXPECT_THAT(PixelAt(expected, 34, 34), test::RgbaEq(0, 255, 0, 255));
  editor::tests::CompareBitmapToBitmap(render("translate(8 8)", R"svg(x="28" y="28")svg"), expected,
                                       "fe_image_fragment_viewbox_origin",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FeImageFragmentUsesAnimatedSubregionSize) {
  // The static width is 10, but the animation holds it at 64, so the referenced square at x=24
  // is inside the feImage subregion while the animation runs.
  SVGDocument document = instantiateSubtree(
      R"svg(<defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
          <feImage id="i" href="#src" width="10"/>
        </filter>
        <rect id="src" x="24" y="24" width="16" height="16" fill="lime"/>
      </defs>
      <rect width="64" height="64" fill="red" filter="url(#f)"/>
      <animate href="#i" attributeName="width" from="64" to="64" dur="2s"/>)svg",
      {}, Vector2i(64, 64));
  document.setTime(1);
  const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "fe_image_animated_width_visible");
  EXPECT_THAT(PixelAt(actual, 32, 32), test::RgbaEq(0, 255, 0, 255));
}

// A fragment raster that would cover a large filter region must not exhaust the per-frame filter
// preparation budget: the feImage still renders, and so does a later filtered element.
TEST_F(RendererRegressionTests, FeImageFragmentWithLargeRegionKeepsFrameFilterBudget) {
  struct Case {
    std::string_view name;
    std::string_view filter;
    std::string_view source;
    std::string_view host;
    Vector2i canvas;
    Vector2i limePixel;
  };
  const std::array<Case, 2> cases = {{
      // Default -10%/120% region of a 900x900 element: 1080x1080 raster pixels.
      {"default_region", R"svg(<filter id="f"><feImage href="#src"/></filter>)svg",
       R"svg(x="400" y="400" width="100" height="100")svg", R"svg(width="900" height="900")svg",
       Vector2i(900, 900), Vector2i(360, 360)},
      // A 2000x2000 user-space region over a 200x200 canvas.
      {"user_space_region",
       R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-900" y="-900" width="2000"
          height="2000"><feImage href="#src"/></filter>)svg",
       R"svg(x="950" y="950" width="40" height="40")svg", R"svg(width="200" height="200")svg",
       Vector2i(200, 200), Vector2i(70, 70)},
  }};
  for (const Case& item : cases) {
    SCOPED_TRACE(item.name);
    const RendererBitmap actual = RenderFeImageCase(
        std::string(R"svg(<defs>)svg") + std::string(item.filter) + R"svg(<rect id="src" )svg" +
            std::string(item.source) + R"svg( fill="lime"/>
            <filter id="g"><feFlood flood-color="blue"/></filter>
          </defs>
          <rect )svg" +
            std::string(item.host) + R"svg( fill="red" filter="url(#f)"/>
          <rect x="10" y="10" width="20" height="20" filter="url(#g)"/>)svg",
        item.canvas);
    EXPECT_THAT(PixelAt(actual, item.limePixel.x, item.limePixel.y), test::RgbaEq(0, 255, 0, 255))
        << "the feImage fragment must render";
    EXPECT_THAT(PixelAt(actual, 20, 20), test::RgbaEq(0, 0, 255, 255))
        << "a later filtered element must still render";
  }
}

// Several fragment rasters in one frame must not need more of the filter preparation budget than
// canvas-sized rasters would: each 1000x1000 subregion alone fits the budget, but two do not.
TEST_F(RendererRegressionTests, FeImageFragmentsWithLargeRegionsShareFrameFilterBudget) {
  const RendererBitmap actual = RenderFeImageCase(
      R"svg(<defs>
        <filter id="f1" filterUnits="userSpaceOnUse" x="-200" y="-200" width="1000" height="1000">
          <feImage href="#a"/>
        </filter>
        <filter id="f2" filterUnits="userSpaceOnUse" x="-200" y="-200" width="1000" height="1000">
          <feImage href="#b"/>
        </filter>
        <rect id="a" x="300" y="300" width="40" height="40" fill="lime"/>
        <rect id="b" x="500" y="500" width="40" height="40" fill="lime"/>
        <filter id="g"><feFlood flood-color="blue"/></filter>
      </defs>
      <g filter="url(#f1)"><rect width="600" height="300" fill="red"/></g>
      <g filter="url(#f2)"><rect y="300" width="600" height="300" fill="red"/></g>
      <rect x="560" y="10" width="20" height="20" filter="url(#g)"/>)svg",
      Vector2i(600, 600));
  EXPECT_THAT(PixelAt(actual, 120, 120), test::RgbaEq(0, 255, 0, 255))
      << "the first feImage fragment must render";
  EXPECT_THAT(PixelAt(actual, 320, 320), test::RgbaEq(0, 255, 0, 255))
      << "the second feImage fragment must render";
  EXPECT_THAT(PixelAt(actual, 570, 20), test::RgbaEq(0, 0, 255, 255))
      << "a later filtered element must still render";
}

TEST_F(RendererRegressionTests, TinySkiaBitmapGlyphPreservesDecodedPremultipliedAlpha) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="220" height="180">
      <text id="emoji" x="20" y="150" font-family="Noto Color Emoji" font-size="109">&#x1F600;</text>
    </svg>)svg");
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  const RendererBitmap actual = RenderDocumentWithBackend(document, RendererBackend::TinySkia);
  ASSERT_THAT(actual.empty(), testing::IsFalse());

  auto access = document.writeAccess();
  const auto element = document.querySelector("#emoji");
  ASSERT_THAT(element, testing::Ne(std::nullopt));
  Registry& registry = document.registry();
  FontManager& fonts = registry.ctx().get<FontManager>();
  TextEngine& engine = registry.ctx().get<TextEngine>();
  const auto& geometry = engine.ensureComputedTextGeometryComponent(element->entityHandle());
  ASSERT_THAT(geometry.runs, testing::SizeIs(1));
  const TextRun& run = geometry.runs.front();
  EXPECT_THAT(run.font, testing::Eq(fonts.findFont("Noto Color Emoji")));
  ASSERT_THAT(engine.isBitmapOnly(run.font), testing::IsTrue());
  ASSERT_THAT(run.glyphs, testing::SizeIs(1));
  const TextGlyph& glyph = run.glyphs.front();
  EXPECT_THAT(glyph.glyphIndex, testing::Gt(0));
  EXPECT_THAT(glyph.xPosition, testing::DoubleEq(20));
  EXPECT_THAT(glyph.yPosition, testing::DoubleEq(150));
  const auto bitmap = engine.bitmapGlyph(run.font, glyph.glyphIndex,
                                         engine.scaleForPixelHeight(run.font, run.usedFontSizePx));
  ASSERT_THAT(bitmap, testing::Ne(std::nullopt));
  ASSERT_THAT(bitmap->scale, testing::DoubleEq(1));
  ASSERT_THAT(bitmap->width, testing::Gt(0));
  ASSERT_THAT(bitmap->height, testing::Gt(0));
  ASSERT_THAT(bitmap->rgbaPixels, testing::SizeIs(bitmap->width * bitmap->height * 4));
  int partialAlphaPixels = 0;
  for (std::size_t offset = 0; offset < bitmap->rgbaPixels.size(); offset += 4) {
    const uint8_t alpha = bitmap->rgbaPixels[offset + 3];
    if (alpha > 0 && alpha < 255 && bitmap->rgbaPixels[offset] > 0) {
      ++partialAlphaPixels;
    }
  }
  ASSERT_THAT(partialAlphaPixels, testing::Gt(0))
      << "Decoded glyph must exercise colored partial alpha";
  std::cout << "Decoded bitmap partial-alpha pixels: " << partialAlphaPixels << '\n';

  const int left = 20 + static_cast<int>(bitmap->bearingX);
  const int top = 150 - static_cast<int>(bitmap->bearingY);
  ASSERT_THAT(bitmap->bearingX, testing::DoubleEq(static_cast<int>(bitmap->bearingX)));
  ASSERT_THAT(bitmap->bearingY, testing::DoubleEq(static_cast<int>(bitmap->bearingY)));
  ASSERT_THAT(left, testing::Ge(0));
  ASSERT_THAT(top, testing::Ge(0));
  ASSERT_THAT(left + bitmap->width, testing::Le(220));
  ASSERT_THAT(top + bitmap->height, testing::Le(180));
  RendererBitmap expected;
  expected.dimensions = Vector2i(220, 180);
  expected.rowBytes = 220 * 4;
  expected.alphaType = AlphaType::Unpremultiplied;
  expected.pixels.resize(expected.rowBytes * 180, 0);
  // At the native strike scale and integer origin, decoded texels are the independent oracle.
  for (int row = 0; row < bitmap->height; ++row) {
    std::copy_n(bitmap->rgbaPixels.begin() + row * bitmap->width * 4, bitmap->width * 4,
                expected.pixels.begin() + (top + row) * expected.rowBytes + left * 4);
  }
  UnpremultiplyRgbaInPlace(expected.pixels);
  editor::tests::CompareBitmapToBitmap(actual, expected, "bitmap_glyph_native_alpha",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, TinySkiaBitmapGlyphRotationMatchesGroupRotation) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  for (const int angle : {90, -90, 30}) {
    SCOPED_TRACE(angle);
    const std::string text =
        R"svg(<text id="emoji" x="80" y="120" font-family="Noto Color Emoji" font-size="48")svg";
    const std::string outer =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="260" height="260">
        <g transform="translate(15 9) scale(1.25 0.75)">)svg";
    SVGDocument actualDocument =
        ParseSvg(outer + text + R"svg( rotate=")svg" + std::to_string(angle) +
                 R"svg(">&#x1F600;</text></g></svg>)svg");
    SVGDocument expectedDocument =
        ParseSvg(outer + R"svg(<g transform="rotate()svg" + std::to_string(angle) +
                 R"svg( 80 120)">)svg" + text + R"svg(>&#x1F600;</text></g></g></svg>)svg");
    RegisterFontsFromDirectoryForTesting(actualDocument, ResvgResourceRoot() / "fonts");
    RegisterFontsFromDirectoryForTesting(expectedDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual =
        RenderDocumentWithBackend(actualDocument, RendererBackend::TinySkia);
    const RendererBitmap expected =
        RenderDocumentWithBackend(expectedDocument, RendererBackend::TinySkia);
    ASSERT_THAT(actual.pixels, testing::Contains(testing::Gt(0))) << "Actual glyph must be visible";
    ASSERT_THAT(expected.pixels, testing::Contains(testing::Gt(0)))
        << "Reference glyph must be visible";
    for (auto [document, rotation] :
         {std::pair(&actualDocument, angle), std::pair(&expectedDocument, 0)}) {
      auto access = document->writeAccess();
      const auto element = document->querySelector("#emoji");
      ASSERT_THAT(element, testing::Ne(std::nullopt));
      Registry& registry = document->registry();
      FontManager& fonts = registry.ctx().get<FontManager>();
      TextEngine& engine = registry.ctx().get<TextEngine>();
      const auto& geometry = engine.ensureComputedTextGeometryComponent(element->entityHandle());
      ASSERT_THAT(geometry.runs, testing::SizeIs(1));
      const TextRun& run = geometry.runs.front();
      EXPECT_THAT(run.font, testing::Eq(fonts.findFont("Noto Color Emoji")));
      ASSERT_THAT(engine.isBitmapOnly(run.font), testing::IsTrue());
      ASSERT_THAT(run.glyphs, testing::SizeIs(1));
      const TextGlyph& glyph = run.glyphs.front();
      EXPECT_THAT(glyph.glyphIndex, testing::Gt(0));
      EXPECT_THAT(glyph.xPosition, testing::DoubleEq(80));
      EXPECT_THAT(glyph.yPosition, testing::DoubleEq(120));
      EXPECT_THAT(glyph.rotateDegrees, testing::DoubleEq(rotation));
      const auto bitmap = engine.bitmapGlyph(
          run.font, glyph.glyphIndex, engine.scaleForPixelHeight(run.font, run.usedFontSizePx));
      ASSERT_THAT(bitmap, testing::Ne(std::nullopt));
      ASSERT_THAT(bitmap->width, testing::Gt(0));
      ASSERT_THAT(bitmap->height, testing::Gt(0));
      ASSERT_THAT(bitmap->rgbaPixels, testing::SizeIs(bitmap->width * bitmap->height * 4));
      EXPECT_THAT(bitmap->rgbaPixels, testing::Contains(testing::Gt(0)));
    }
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "bitmap_glyph_rotation_" + std::to_string(angle),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, MiterJoinMatchesTipOrBevelPolygon) {
  struct Case {
    std::string_view miterLimit;
    std::string_view outerCorner;
  };
  // The corner's miter ratio is 5/3: the first limit keeps the tip, the second gives a bevel.
  for (const Case& test : {Case{"1.7", "L32 11.666666666666667"}, Case{"1.6", "L28 17 L36 17"}}) {
    SCOPED_TRACE(test.miterLimit);
    SVGDocument expectedDocument =
        ParseSvg(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
          <path fill="green" d="M16 33 )svg") +
                 std::string(test.outerCorner) +
                 R"svg( L48 33 L40 39 L32 28.333333333333333 L24 39 Z"/></svg>)svg");
    // Geometry identity excludes edge AA; the corpus comparison retains normal antialiasing.
    const RendererBitmap expected =
        RenderDocumentWithBackendForAscii(expectedDocument, ActiveRendererBackend());
    for (const std::string_view path : {"M20 36 L32 20 L44 36", "M44 36 L32 20 L20 36"}) {
      SCOPED_TRACE(path);
      SVGDocument document =
          ParseSvg(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
            <path fill="none" stroke="green" stroke-width="10" stroke-linejoin="miter"
                  stroke-miterlimit=")svg") +
                   std::string(test.miterLimit) + R"svg(" d=")svg" + std::string(path) +
                   R"svg("/></svg>)svg");
      const RendererBitmap actual =
          RenderDocumentWithBackendForAscii(document, ActiveRendererBackend());
      editor::tests::CompareBitmapToBitmap(actual, expected, "miter_analytic_join",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, FontPropertiesDoNotChangeReducedCrosshair) {
  SVGDocument reduced = instantiateSubtree(R"(
    <svg width="500" height="500" viewBox="0 0 200 200">
      <path d="M 20 100 L 180 100 M 100 20 L 100 180" stroke="gray" stroke-width="0.5"/>
    </svg>
  )",
                                           {}, Vector2i(500, 500));
  SVGDocument styled = instantiateSubtree(R"(
    <svg width="500" height="500" viewBox="0 0 200 200"
         style="font:italic bold 200px serif; font-kerning:none; font-size-adjust:0.3">
      <path d="M 20 100 L 180 100 M 100 20 L 100 180" stroke="gray" stroke-width="0.5"/>
    </svg>
  )",
                                          {}, Vector2i(500, 500));
  const auto pathOnly = RenderDocumentWithBackend(reduced, RendererBackend::TinySkia);
  const auto withFonts = RenderDocumentWithBackend(styled, RendererBackend::TinySkia);
  ASSERT_THAT(pathOnly.empty(), testing::IsFalse());
  ASSERT_THAT(pathOnly.dimensions, testing::Eq(Vector2i(500, 500)));
  ExpectVisibleBitmap(pathOnly, "crosshair_visible");
  ExpectBitmapsIdentical(withFonts, pathOnly, "font_properties_path_independence");
  std::cout << "Reduced crosshair alpha at (249,100)/(250,100): "
            << static_cast<int>(pathOnly.pixels[100 * pathOnly.rowBytes + 249 * 4 + 3]) << "/"
            << static_cast<int>(pathOnly.pixels[100 * pathOnly.rowBytes + 250 * 4 + 3]) << "\n";
  if (const char* output = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto straight = pathOnly.alphaType == AlphaType::Premultiplied
                              ? UnpremultiplyRgbaRows(pathOnly.pixels, 500, 500, pathOnly.rowBytes)
                              : CopyTightRgbaRows(pathOnly.pixels, 500, 500, pathOnly.rowBytes);
    const auto image = std::filesystem::path(output) / "font_crosshair_path_only.png";
    ASSERT_THAT(
        RendererImageIO::writeRgbaPixelsToPngFile(image.string().c_str(), straight, 500, 500),
        testing::IsTrue());
  }
}

TEST_F(RendererRegressionTests, FontSizeAdjustMatchesExplicitUsedSize) {
  SVGDocument adjusted = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200" font-family="Noto Sans" font-size="64">
      <text x="100" y="100" text-anchor="middle" font-size-adjust="0.3">Text</text>
    </svg>
  )",
                                            {}, Vector2i(500, 500));
  SVGDocument explicitSize = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200" font-family="Noto Sans" font-size="35.82089552238806">
      <text x="100" y="100" text-anchor="middle">Text</text>
    </svg>
  )",
                                                {}, Vector2i(500, 500));
  RegisterFontsFromDirectoryForTesting(adjusted, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(explicitSize, ResvgResourceRoot() / "fonts");
  const RendererBitmap actual = RenderDocumentWithBackend(adjusted, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(explicitSize, ActiveRendererBackend());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  ASSERT_THAT(actual.dimensions, testing::Eq(Vector2i(500, 500)));
  ExpectVisibleBitmap(actual, "font_size_adjust_visible");
  // Noto Sans has 1000 units per em and an OS/2 x-height of 536: 64 * 0.3 / 0.536.
  ExpectBitmapsIdentical(actual, expected, "font_size_adjust_used_size");
}

TEST_F(RendererRegressionTests, AutomaticCapViewportReplaysViewportFontSize) {
  if (!IsTextBuiltIn()) {
    GTEST_SKIP() << "requires a text backend for pinned face metrics";
  }
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" font-family="Noto Sans" font-size="20px"
         style="width:10cap;height:100px">
      <rect id="child" width="10" height="10" style="font-size:10vw"/>
    </svg>)svg");
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  const RendererBitmap rendered = RenderDocumentWithBackend(document, ActiveRendererBackend());
  ASSERT_THAT(rendered.empty(), testing::IsFalse());

  const Entity root = document.svgElement().entityHandle().entity();
  const double measuredWidth =
      document.registry().get<components::ComputedSizedElementComponent>(root).bounds.width();
  const auto* childStyle = document.registry()
                               .get<components::ComputedStyleComponent>(
                                   document.querySelector("#child")->entityHandle().entity())
                               .properties();
  ASSERT_THAT(childStyle, testing::NotNull());
  ASSERT_THAT(childStyle->fontSize.get(), testing::Optional(testing::_));
  EXPECT_THAT(measuredWidth, testing::Not(testing::DoubleNear(140.0, 1e-6)));
  EXPECT_NEAR(childStyle->fontSize.get()->value, measuredWidth * 0.1, 1e-6);
}

TEST_F(RendererRegressionTests, AutomaticMeasuredCanvasDrivesGeometryAndRefreshesAfterMutation) {
  if (!IsTextBuiltIn()) {
    GTEST_SKIP() << "requires a text backend for pinned face metrics";
  }
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" font-family="Noto Sans" font-size="20px"
         width="100ex" height="100px">
      <rect id="child" width="1lh" height="10" style="line-height:10vw"/>
    </svg>)svg");
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  SVGGeometryElement child = document.querySelector("#child")->cast<SVGGeometryElement>();

  std::ignore = RenderDocumentWithBackend(document, ActiveRendererBackend());
  const Entity root = document.svgElement().entityHandle().entity();
  EXPECT_THAT(document.registry().get<components::ComputedSizedElementComponent>(root).bounds,
              BoxEq(Vector2d(0, 0), Vector2d(1072, 100)));
  const auto initial = child.computedSpline();
  ASSERT_THAT(initial, testing::Optional(testing::_));
  EXPECT_THAT(initial->bounds(), BoxEq(Vector2d(0, 0), Vector2d(107.2, 10)));

  document.svgElement().setWidth(Lengthd(50, Lengthd::Unit::Ex));
  std::ignore = RenderDocumentWithBackend(document, ActiveRendererBackend());
  EXPECT_THAT(document.registry().get<components::ComputedSizedElementComponent>(root).bounds,
              BoxEq(Vector2d(0, 0), Vector2d(536, 100)));
  const auto mutated = child.computedSpline();
  ASSERT_THAT(mutated, testing::Optional(testing::_));
  EXPECT_THAT(mutated->bounds(), BoxEq(Vector2d(0, 0), Vector2d(53.6, 10)));
}

TEST_F(RendererRegressionTests, AutomaticCanvasFallbackHonorsPreserveAspectRatioNone) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" viewBox="0 0 100 50"
         preserveAspectRatio="none">
      <rect id="child" width="1lh" height="10" style="line-height:10vh"/>
    </svg>)svg");
  SVGGeometryElement child = document.querySelector("#child")->cast<SVGGeometryElement>();

  std::ignore = RenderDocumentWithBackend(document, ActiveRendererBackend());
  const Entity root = document.svgElement().entityHandle().entity();
  EXPECT_THAT(document.registry().get<components::ComputedSizedElementComponent>(root).bounds,
              BoxEq(Vector2d(0, 0), Vector2d(200, 512)));
  const auto bounds = child.computedSpline();
  ASSERT_THAT(bounds, testing::Optional(testing::_));
  EXPECT_THAT(bounds->bounds(), BoxEq(Vector2d(0, 0), Vector2d(51.2, 10)));
}

TEST_F(RendererRegressionTests, FontSizeAdjustDecorationMatchesExplicitDeclaringSize) {
  for (const std::string decoration : {"underline", "overline", "line-through"}) {
    for (bool childOverride : {false, true}) {
      SCOPED_TRACE(decoration);
      SCOPED_TRACE(childOverride);
      const std::string content =
          childOverride
              ? "<tspan font-family='MPLUS 1p' font-size='20' font-size-adjust='none'>Text</tspan>"
              : "Text";
      const std::string start =
          "<svg viewBox='0 0 200 200' font-family='Noto Sans'><text x='30' y='100' "
          "text-decoration='" +
          decoration + "' ";
      SVGDocument adjusted = instantiateSubtree(
          start + "font-size='64' font-size-adjust='0.3'>" + content + "</text></svg>", {},
          Vector2i(500, 500));
      SVGDocument explicitSize =
          instantiateSubtree(start + "font-size='35.82089552238806'>" + content + "</text></svg>",
                             {}, Vector2i(500, 500));
      RegisterFontsFromDirectoryForTesting(adjusted, ResvgResourceRoot() / "fonts");
      RegisterFontsFromDirectoryForTesting(explicitSize, ResvgResourceRoot() / "fonts");
      const RendererBitmap actual = RenderDocumentWithBackend(adjusted, ActiveRendererBackend());
      const RendererBitmap expected =
          RenderDocumentWithBackend(explicitSize, ActiveRendererBackend());
      ASSERT_THAT(actual.empty(), testing::IsFalse());
      ASSERT_THAT(expected.empty(), testing::IsFalse());
      const std::string label =
          "adjusted_decoration_" + decoration + (childOverride ? "_child" : "_self");
      ExpectVisibleBitmap(actual, label + "_visible");
      ExpectBitmapsIdentical(actual, expected, label);
    }
  }
}

TEST_F(RendererRegressionTests, ZeroAdjustedDecorationDoesNotUseDescendantSize) {
  SVGDocument decorated = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200" font-family="Noto Sans">
      <text x="30" y="100" font-size="64" font-size-adjust="0" text-decoration="underline">
        <tspan font-size="20" font-size-adjust="none">Text</tspan>
      </text>
    </svg>
  )",
                                             {}, Vector2i(500, 500));
  SVGDocument plain = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200" font-family="Noto Sans">
      <text x="30" y="100" font-size="20">Text</text>
    </svg>
  )",
                                         {}, Vector2i(500, 500));
  RegisterFontsFromDirectoryForTesting(decorated, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(plain, ResvgResourceRoot() / "fonts");
  const auto actual = RenderDocumentWithBackend(decorated, ActiveRendererBackend());
  const auto expected = RenderDocumentWithBackend(plain, ActiveRendererBackend());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  ExpectVisibleBitmap(actual, "zero_decoration_visible_text");
  ExpectBitmapsIdentical(actual, expected, "zero_declaring_size_has_no_decoration");
}

TEST_F(RendererRegressionTests, FontShorthandMatchesExpandedLonghands) {
  SVGDocument shorthand = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200">
      <g style="font: italic bold 200px serif; font-kerning: none; font-size-adjust: 0.3">
        <text x="55" y="100" style="font: 50px 'Noto Sans'">AVA</text>
      </g>
    </svg>
  )",
                                             {}, Vector2i(500, 500));
  SVGDocument expanded = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200">
      <text x="55" y="100" style="font-size:50px; font-family:'Noto Sans';
          font-style:normal; font-weight:400; font-kerning:auto; font-size-adjust:none">AVA</text>
    </svg>
  )",
                                            {}, Vector2i(500, 500));
  RegisterFontsFromDirectoryForTesting(shorthand, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(expanded, ResvgResourceRoot() / "fonts");
  const RendererBitmap actual = RenderDocumentWithBackend(shorthand, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(expanded, ActiveRendererBackend());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  ASSERT_THAT(actual.dimensions, testing::Eq(Vector2i(500, 500)));
  ExpectVisibleBitmap(actual, "font_shorthand_visible");
  ExpectBitmapsIdentical(actual, expected, "font_shorthand_expansion");
}

// One span whose face lacks some clusters draws each of them in the first face that covers it,
// exactly as spans naming each face would. Mplus 1p has CJK and Latin but no Arabic; Amiri has
// the Arabic word. Each tspan boundary here sits between faces, where no kerning applies.
TEST_F(RendererRegressionTests, MixedScriptSpanMatchesSpansNamingEachFace) {
  constexpr std::string_view kCjk = "&#x65E5;&#x672C; ";
  constexpr std::string_view kArabic = "&#x62F;&#x627;&#x644;";
  for (const std::string_view writingMode : {"horizontal-tb", "vertical-rl"}) {
    SCOPED_TRACE(writingMode);
    const std::string text =
        std::string(R"svg(<text x="40" y="40" font-size="32" writing-mode=")svg") +
        std::string(writingMode) + R"svg(" font-family="'Mplus 1p'">)svg";
    const RendererBitmap actual =
        RenderTextOpacityCase(text + std::string(kCjk) + std::string(kArabic) + "</text>");
    const RendererBitmap expected = RenderTextOpacityCase(
        text + "<tspan>" + std::string(kCjk) + R"svg(</tspan><tspan font-family="Amiri">)svg" +
        std::string(kArabic) + "</tspan></text>");
    AssertVisibleFixture(expected, "mixed_script_explicit_faces_visible");
    editor::tests::CompareBitmapToBitmap(
        actual, expected, std::string("mixed_script_span_") + std::string(writingMode),
        editor::tests::PixelmatchIdentityParams());
  }
}

/// Every glyph outline of the rendered text element matching \p selector, in the element's user
/// space, in glyph order.
std::vector<Path> GlyphOutlines(SVGDocument& document, std::string_view selector) {
  auto access = document.writeAccess();
  const std::optional<SVGElement> text = document.querySelector(selector);
  EXPECT_THAT(text, testing::Ne(std::nullopt)) << selector;
  if (text == std::nullopt) {
    return {};
  }
  TextEngine& engine = document.registry().ctx().get<TextEngine>();
  const components::ComputedTextGeometryComponent& geometry =
      engine.ensureComputedTextGeometryComponent(text->entityHandle());
  EXPECT_THAT(geometry.glyphs, testing::Not(testing::IsEmpty())) << selector;
  std::vector<Path> outlines;
  for (const components::ComputedTextGeometryComponent::GlyphGeometry& glyph : geometry.glyphs) {
    outlines.push_back(glyph.path);
  }
  return outlines;
}

/// Path data of \p outlines joined into one path.
std::string JoinedPathData(std::span<const Path> outlines) {
  PathBuilder joined;
  for (const Path& outline : outlines) {
    joined.addPath(outline);
  }
  return std::string(joined.build().toSVGPathData());
}

/// Path data of every glyph outline of the rendered text element matching \p selector, in the
/// element's user space, as one path.
std::string GlyphOutlinePathData(SVGDocument& document, std::string_view selector) {
  return JoinedPathData(GlyphOutlines(document, selector));
}

/// A text stroke paint, with the definitions it needs. Gradients and patterns use user space units,
/// so the text and a path drawn from its outlines resolve them identically.
struct TextStrokePaintCase {
  std::string_view label;  ///< Name of the comparison.
  std::string_view defs;   ///< Paint server definitions, or empty.
  std::string_view paint;  ///< `stroke` attribute value.
};

constexpr std::array<TextStrokePaintCase, 3> kTextStrokePaints = {{
    {"solid", "", "rgb(0,0,255)"},
    {"linear_gradient",
     R"svg(<linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="20" x2="180">)svg"
     R"svg(<stop offset="0" stop-color="blue"/><stop offset="1" stop-color="red"/>)svg"
     R"svg(</linearGradient>)svg",
     "url(#paint)"},
    {"pattern",
     R"svg(<pattern id="paint" patternUnits="userSpaceOnUse" width="10" height="10">)svg"
     R"svg(<rect width="5" height="10" fill="blue"/><rect x="5" width="5" height="10")svg"
     R"svg( fill="red"/></pattern>)svg",
     "url(#paint)"},
}};

/// The stroke attributes of the stroke-overlap comparisons: at this width the strokes of adjacent
/// glyphs overlap, and the translucent stroke shows how often an overlap is painted.
std::string TranslucentTextStroke(const TextStrokePaintCase& paint) {
  return R"svg(fill="none" stroke=")svg" + std::string(paint.paint) +
         R"svg(" stroke-opacity="0.5" stroke-width="8")svg";
}

/// `<defs>` holding \p paint's definitions, or nothing when it has none.
std::string TextStrokePaintDefs(const TextStrokePaintCase& paint) {
  return paint.defs.empty() ? std::string() : "<defs>" + std::string(paint.defs) + "</defs>";
}

TEST_F(RendererRegressionTests, TextStrokeOutlinesTheRunAsOnePath) {
  for (const TextStrokePaintCase& paint : kTextStrokePaints) {
    SCOPED_TRACE(paint.label);
    const std::string stroke = TranslucentTextStroke(paint);
    SVGDocument textDocument = instantiateSubtree(
        TextStrokePaintDefs(paint) +
            R"svg(<text id="text" x="20" y="120" font-family="Noto Sans" font-size="60" )svg" +
            stroke + ">Text</text>",
        parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());

    // One path made of every glyph outline of the run.
    SVGDocument pathDocument =
        instantiateSubtree(TextStrokePaintDefs(paint) + "<path d=\"" +
                               GlyphOutlinePathData(textDocument, "#text") + "\" " + stroke + "/>",
                           parser::SVGParser::Options(), Vector2i(200, 200));
    const RendererBitmap expected =
        RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "text_stroke_run_outline_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "text_stroke_run_outline_" + std::string(paint.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, DashedTextStrokeMatchesDashedGlyphOutlines) {
  // stroke-dasharray and stroke-dashoffset apply to text as to any shape: the stroked run matches
  // a `<path>` of the same glyph outlines with the same dashed stroke. "5 0" has only zero-length
  // gaps, so each dash still ends with a cap where a contour starts.
  constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kDashes = {{
      {"gaps", R"svg(stroke-dasharray="6 4" stroke-dashoffset="2")svg"},
      {"zero_gaps", R"svg(stroke-dasharray="5 0" stroke-linecap="square")svg"},
  }};
  for (const auto& [label, dash] : kDashes) {
    SCOPED_TRACE(label);
    const std::string stroke =
        R"svg(fill="none" stroke="black" stroke-width="2" )svg" + std::string(dash);
    SVGDocument textDocument = instantiateSubtree(
        R"svg(<text id="text" x="20" y="120" font-family="Noto Sans" font-size="60" )svg" + stroke +
            ">Text</text>",
        parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());

    SVGDocument pathDocument = instantiateSubtree(
        "<path d=\"" + GlyphOutlinePathData(textDocument, "#text") + "\" " + stroke + "/>",
        parser::SVGParser::Options(), Vector2i(200, 200));
    const RendererBitmap expected =
        RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "dashed_text_stroke_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "dashed_text_stroke_" + std::string(label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// Strokes of a "Te<tspan>xt</tspan>" text element and of the `<path>` that must draw the same
/// pixels.
struct SpanStrokeCase {
  std::string_view label;
  std::string_view textAttributes;   ///< Attributes of the `<text>`.
  std::string_view spanAttributes;   ///< Attributes of the `<tspan>` around "xt".
  std::string_view groupAttributes;  ///< Attributes of the `<g>` around both expected paths.
  std::string_view textStroke;       ///< Attributes of the path of the "Te" outlines.
  std::string_view spanStroke;       ///< Attributes of the path of the "xt" outlines.
  bool onTextPath = false;           ///< Lay the text out along a curved `<textPath>`.
  std::string_view defs;             ///< Paint server definitions of both documents, or empty.
  /// Draw each glyph outline as its own `<path>`, as a text fill paints glyph by glyph, instead of
  /// one path per span, as a text stroke strokes a span's chunk.
  bool pathPerGlyph = false;
};

/// The rendered text of a \ref SpanStrokeCase and the `<path>` rendering it must match.
struct SpanStrokeRenders {
  RendererBitmap actual;    ///< The text.
  RendererBitmap expected;  ///< The glyph outline paths, painted as the case states.
};

/// Renders \p testCase's text, and a `<path>` of the "Te" glyph outlines and one of the "xt"
/// outlines (or one per glyph), painted as the case states.
SpanStrokeRenders RenderSpanStrokeCase(const SpanStrokeCase& testCase) {
  const std::string content = "Te<tspan " + std::string(testCase.spanAttributes) + ">xt</tspan>";
  const std::string defs =
      testCase.defs.empty() ? std::string() : "<defs>" + std::string(testCase.defs) + "</defs>";
  SVGDocument textDocument = instantiateSubtree(
      defs +
          (testCase.onTextPath
               ? R"svg(<defs><path id="curve" d="M 20 150 Q 100 40 180 150"/></defs>)svg"
               : "") +
          std::string(
              R"svg(<text id="text" x="20" y="120" font-family="Noto Sans" font-size="60" )svg") +
          std::string(testCase.textAttributes) + ">" +
          (testCase.onTextPath ? R"svg(<textPath href="#curve">)svg" + content + "</textPath>"
                               : content) +
          "</text>",
      parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
  const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());

  const std::vector<Path> outlines = GlyphOutlines(textDocument, "#text");
  EXPECT_THAT(outlines, testing::SizeIs(4));
  if (outlines.size() != 4) {
    return {actual, RendererBitmap()};
  }
  const auto pathElements = [&](std::span<const Path> glyphs, std::string_view attributes) {
    const auto pathElement = [&](std::span<const Path> paths) {
      return "<path " + std::string(attributes) + " d=\"" + JoinedPathData(paths) + "\"/>";
    };
    if (!testCase.pathPerGlyph) {
      return pathElement(glyphs);
    }
    std::string elements;
    for (std::size_t i = 0; i < glyphs.size(); ++i) {
      elements += pathElement(glyphs.subspan(i, 1));
    }
    return elements;
  };
  const std::span<const Path> allOutlines(outlines);
  SVGDocument pathDocument =
      instantiateSubtree(defs + "<g " + std::string(testCase.groupAttributes) + ">" +
                             pathElements(allOutlines.first(2), testCase.textStroke) +
                             pathElements(allOutlines.subspan(2), testCase.spanStroke) + "</g>",
                         parser::SVGParser::Options(), Vector2i(200, 200));
  RendererBitmap expected = RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
  AssertVisibleFixture(expected, "span_stroke_visible");
  return {actual, std::move(expected)};
}

/// Compares the renders of \p testCase.
void ExpectSpanStrokesMatchOutlinePaths(const SpanStrokeCase& testCase) {
  SCOPED_TRACE(testCase.label);
  const SpanStrokeRenders renders = RenderSpanStrokeCase(testCase);
  editor::tests::CompareBitmapToBitmap(renders.actual, renders.expected,
                                       "span_stroke_" + std::string(testCase.label),
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, TextSpanResolvesItsOwnStrokeDash) {
  // Each span strokes with its own computed stroke-dasharray and stroke-dashoffset: "Te" takes the
  // text's dash and "xt" its tspan's.
  constexpr std::string_view kStroke = R"svg(fill="none" stroke="black" stroke-width="2")svg";
  const std::array<SpanStrokeCase, 3> cases = {{
      {"span_none", R"svg(fill="none" stroke="black" stroke-width="2" stroke-dasharray="6 4")svg",
       R"svg(stroke-dasharray="none")svg", kStroke, R"svg(stroke-dasharray="6 4")svg", ""},
      {"span_pattern", kStroke, R"svg(stroke-dasharray="3 2")svg", kStroke, "",
       R"svg(stroke-dasharray="3 2")svg"},
      {"span_offset", R"svg(fill="none" stroke="black" stroke-width="2" stroke-dasharray="6 4")svg",
       R"svg(stroke-dashoffset="3")svg", kStroke, R"svg(stroke-dasharray="6 4")svg",
       R"svg(stroke-dasharray="6 4" stroke-dashoffset="3")svg"},
  }};
  for (const SpanStrokeCase& testCase : cases) {
    ExpectSpanStrokesMatchOutlinePaths(testCase);
  }
}

TEST_F(RendererRegressionTests, TextSpanStrokeLengthsResolveAgainstTheSpanFontSize) {
  // Font-relative stroke-width, stroke-dasharray and stroke-dashoffset resolve against the font
  // size of the element that styles the span: 60 for the text, 40 for a tspan that sets its own.
  // The pinned Noto Sans has a 536-unit x-height in a 1000-unit em.
  constexpr std::string_view kPaint = R"svg(fill="none" stroke="black")svg";
  const std::array<SpanStrokeCase, 3> cases = {{
      {"em",
       R"svg(fill="none" stroke="black" stroke-width="0.04em" stroke-dasharray="0.1em 0.05em" stroke-dashoffset="0.05em")svg",
       "", kPaint, R"svg(stroke-width="2.4" stroke-dasharray="6 3" stroke-dashoffset="3")svg",
       R"svg(stroke-width="2.4" stroke-dasharray="6 3" stroke-dashoffset="3")svg"},
      {"ex",
       R"svg(fill="none" stroke="black" stroke-width="2" stroke-dasharray="0.2ex 0.1ex" stroke-dashoffset="0.1ex")svg",
       "", kPaint,
       R"svg(stroke-width="2" stroke-dasharray="6.432 3.216" stroke-dashoffset="3.216")svg",
       R"svg(stroke-width="2" stroke-dasharray="6.432 3.216" stroke-dashoffset="3.216")svg"},
      {"span_font_size",
       R"svg(fill="none" stroke="black" stroke-width="2" stroke-dasharray="6 4")svg",
       R"svg(font-size="40" stroke-width="0.05em" stroke-dasharray="0.1em 0.05em" stroke-dashoffset="0.05em")svg",
       kPaint, R"svg(stroke-width="2" stroke-dasharray="6 4")svg",
       R"svg(stroke-width="2" stroke-dasharray="4 2" stroke-dashoffset="2")svg"},
  }};
  for (const SpanStrokeCase& testCase : cases) {
    ExpectSpanStrokesMatchOutlinePaths(testCase);
  }
}

TEST_F(RendererRegressionTests, NonScalingTextStrokeKeepsEachSpanAtItsAuthoredLengths) {
  // Under `vector-effect: non-scaling-stroke` the text's stroke width and dash lengths stay at
  // their authored values on the canvas, for the text's own pattern and a tspan's, as for a
  // `<path>` of the same outlines under the same transform.
  constexpr std::string_view kText =
      R"svg(transform="scale(1.5) translate(-15 -60)" vector-effect="non-scaling-stroke" fill="none" stroke="black" stroke-width="2" stroke-dasharray="6 4" stroke-dashoffset="2")svg";
  constexpr std::string_view kGroup =
      R"svg(transform="scale(1.5) translate(-15 -60)" fill="none" stroke="black" stroke-width="2")svg";
  const std::array<SpanStrokeCase, 2> cases = {{
      {"text_pattern", kText, "", kGroup,
       R"svg(vector-effect="non-scaling-stroke" stroke-dasharray="6 4" stroke-dashoffset="2")svg",
       R"svg(vector-effect="non-scaling-stroke" stroke-dasharray="6 4" stroke-dashoffset="2")svg"},
      {"span_pattern", kText,
       R"svg(stroke-width="3" stroke-dasharray="3 2" stroke-dashoffset="1")svg", kGroup,
       R"svg(vector-effect="non-scaling-stroke" stroke-dasharray="6 4" stroke-dashoffset="2")svg",
       R"svg(vector-effect="non-scaling-stroke" stroke-width="3" stroke-dasharray="3 2" stroke-dashoffset="1")svg"},
  }};
  for (const SpanStrokeCase& testCase : cases) {
    ExpectSpanStrokesMatchOutlinePaths(testCase);
  }
}

TEST_F(RendererRegressionTests, TextSpanResolvesItsOwnStrokePaint) {
  // Each span strokes with its own computed stroke paint, width, opacity, line join and miter
  // limit: "Te" takes the text's stroke and "xt" its tspan's. A tspan whose stroke computes to
  // none, or whose stroke-width computes to zero, is not stroked even when the text is, and a
  // stroked tspan is stroked inside unstroked text. A tspan with `x` starts its own text chunk;
  // a tspan with no stroke property of its own shares the text's stroke.
  constexpr std::string_view kTextStroke = R"svg(fill="none" stroke="red" stroke-width="2")svg";
  constexpr std::string_view kWideTextStroke = R"svg(fill="none" stroke="red" stroke-width="6")svg";
  constexpr std::string_view kNoFill = R"svg(fill="none")svg";
  constexpr std::string_view kRed = R"svg(stroke="red" stroke-width="2")svg";
  constexpr std::string_view kWideRed = R"svg(stroke="red" stroke-width="6")svg";
  const std::array<SpanStrokeCase, 14> cases = {{
      {"span_none", kTextStroke, R"svg(stroke="none")svg", kNoFill, kRed, ""},
      {"span_none_new_chunk", kTextStroke, R"svg(x="110" stroke="none")svg", kNoFill, kRed, ""},
      {"span_none_on_text_path", kTextStroke, R"svg(stroke="none")svg", kNoFill, kRed, "",
       /*onTextPath=*/true},
      {"span_color", kTextStroke, R"svg(stroke="blue")svg", kNoFill, kRed,
       R"svg(stroke="blue" stroke-width="2")svg"},
      {"span_color_new_chunk", kTextStroke, R"svg(x="110" stroke="blue")svg", kNoFill, kRed,
       R"svg(stroke="blue" stroke-width="2")svg"},
      {"span_width", kTextStroke, R"svg(stroke-width="5")svg", kNoFill, kRed,
       R"svg(stroke="red" stroke-width="5")svg"},
      {"span_zero_width", kTextStroke, R"svg(stroke-width="0")svg", kNoFill, kRed, ""},
      {"span_opacity", kTextStroke, R"svg(stroke-opacity="0.4")svg", kNoFill, kRed,
       R"svg(stroke="red" stroke-width="2" stroke-opacity="0.4")svg"},
      {"span_line_join", kWideTextStroke, R"svg(stroke-linejoin="round")svg", kNoFill, kWideRed,
       R"svg(stroke="red" stroke-width="6" stroke-linejoin="round")svg"},
      {"span_miter_limit", kWideTextStroke, R"svg(stroke-miterlimit="1")svg", kNoFill, kWideRed,
       R"svg(stroke="red" stroke-width="6" stroke-miterlimit="1")svg"},
      {"stroked_span_in_unstroked_text", kNoFill, R"svg(stroke="blue" stroke-width="2")svg",
       kNoFill, "", R"svg(stroke="blue" stroke-width="2")svg"},
      {"stroked_span_on_unstroked_text_path", kNoFill, R"svg(stroke="blue" stroke-width="2")svg",
       kNoFill, "", R"svg(stroke="blue" stroke-width="2")svg", /*onTextPath=*/true},
      {"span_shares_translucent_stroke",
       R"svg(fill="none" stroke="red" stroke-width="8" stroke-opacity="0.5")svg",
       R"svg(fill="none")svg",
       R"svg(fill="none" stroke="red" stroke-width="8" stroke-opacity="0.5")svg", "", ""},
      {"span_shares_stroke_on_text_path", kTextStroke, "", kNoFill, kRed, kRed,
       /*onTextPath=*/true},
  }};
  for (const SpanStrokeCase& testCase : cases) {
    ExpectSpanStrokesMatchOutlinePaths(testCase);
  }
}

TEST_F(RendererRegressionTests, TextPaintReferenceWithFallbackPaintsTheReferencedServer) {
  // A fill or stroke that references a pattern or gradient with a fallback color paints the
  // referenced server, as it does without the fallback; the fallback color applies only when the
  // reference does not resolve.
  constexpr std::string_view kGradient = kTextStrokePaints[1].defs;
  constexpr std::string_view kPattern = kTextStrokePaints[2].defs;
  constexpr std::string_view kFill = R"svg(fill="url(#paint)")svg";
  constexpr std::string_view kStroke = R"svg(fill="none" stroke="url(#paint)" stroke-width="4")svg";
  const std::array<SpanStrokeCase, 6> cases = {{
      {"pattern_fill", R"svg(fill="url(#paint) red")svg", "", "", kFill, kFill, false, kPattern,
       /*pathPerGlyph=*/true},
      {"gradient_fill", R"svg(fill="url(#paint) red")svg", "", "", kFill, kFill, false, kGradient,
       /*pathPerGlyph=*/true},
      {"pattern_stroke", R"svg(fill="none" stroke="url(#paint) red" stroke-width="4")svg", "", "",
       kStroke, kStroke, false, kPattern},
      {"gradient_stroke", R"svg(fill="none" stroke="url(#paint) red" stroke-width="4")svg", "", "",
       kStroke, kStroke, false, kGradient},
      {"missing_fill", R"svg(fill="url(#missing) red")svg", "", "", R"svg(fill="red")svg",
       R"svg(fill="red")svg", false, "", /*pathPerGlyph=*/true},
      {"missing_stroke", R"svg(fill="none" stroke="url(#missing) red" stroke-width="4")svg", "", "",
       R"svg(fill="none" stroke="red" stroke-width="4")svg",
       R"svg(fill="none" stroke="red" stroke-width="4")svg"},
  }};
  for (const SpanStrokeCase& testCase : cases) {
    SCOPED_TRACE(testCase.label);
    const SpanStrokeRenders renders = RenderSpanStrokeCase(testCase);
    editor::tests::CompareBitmapToBitmap(renders.actual, renders.expected,
                                         "span_paint_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TextSpanWithTransparentStrokeIsNotPaintedWithTheTextPaintServer) {
  // A tspan whose own stroke is a fully transparent solid paints no stroke inside text stroked with
  // a gradient or a pattern: the text's paint server applies only where the span's computed stroke
  // is that paint server. The transparent forms are stroke-opacity 0, the `transparent` color and
  // span opacity 0. A tspan with no stroke of its own shares the text's paint server.
  constexpr std::string_view kTextStroke =
      R"svg(fill="none" stroke="url(#paint)" stroke-width="4")svg";
  constexpr std::string_view kStroke = R"svg(stroke="url(#paint)" stroke-width="4")svg";
  for (const TextStrokePaintCase& paint : {kTextStrokePaints[1], kTextStrokePaints[2]}) {
    SCOPED_TRACE(paint.label);
    const std::array<SpanStrokeCase, 4> cases = {{
        {"span_stroke_opacity_zero", kTextStroke, R"svg(stroke="red" stroke-opacity="0")svg",
         R"svg(fill="none")svg", kStroke, "", false, paint.defs},
        {"span_stroke_transparent", kTextStroke, R"svg(stroke="transparent")svg",
         R"svg(fill="none")svg", kStroke, "", false, paint.defs},
        {"span_opacity_zero", kTextStroke, R"svg(opacity="0")svg", R"svg(fill="none")svg", kStroke,
         "", false, paint.defs},
        {"span_shares_paint_server", kTextStroke, "", R"svg(fill="none")svg", kStroke, kStroke,
         false, paint.defs},
    }};
    for (const SpanStrokeCase& testCase : cases) {
      ExpectSpanStrokesMatchOutlinePaths(testCase);
    }
  }
}

TEST_F(RendererRegressionTests, TextSpanWithTransparentFillIsNotPaintedWithTheTextPaintServer) {
  // The fill counterpart: a tspan whose own fill is a fully transparent solid paints no fill inside
  // text filled with a pattern, and a tspan that shares the text's pattern paints it with the
  // span's own fill opacity.
  constexpr std::string_view kFill = R"svg(fill="url(#paint)")svg";
  constexpr std::string_view kPattern = kTextStrokePaints[2].defs;
  const std::array<SpanStrokeCase, 5> cases = {{
      {"span_fill_opacity_zero", kFill, R"svg(fill="red" fill-opacity="0")svg", "", kFill,
       R"svg(fill="none")svg", false, kPattern, /*pathPerGlyph=*/true},
      {"span_fill_transparent", kFill, R"svg(fill="transparent")svg", "", kFill,
       R"svg(fill="none")svg", false, kPattern, /*pathPerGlyph=*/true},
      {"span_opacity_zero", kFill, R"svg(opacity="0")svg", "", kFill, R"svg(fill="none")svg", false,
       kPattern, /*pathPerGlyph=*/true},
      {"span_shares_paint_server", kFill, "", "", kFill, kFill, false, kPattern,
       /*pathPerGlyph=*/true},
      {"span_shares_translucent_paint_server", kFill, R"svg(fill-opacity="0.5")svg", "", kFill,
       R"svg(fill="url(#paint)" fill-opacity="0.5")svg", false, kPattern, /*pathPerGlyph=*/true},
  }};
  for (const SpanStrokeCase& testCase : cases) {
    ExpectSpanStrokesMatchOutlinePaths(testCase);
  }
}

TEST_F(RendererRegressionTests, TextSpanWithNoFillIsNotFilledWithTheTextPaint) {
  // A tspan whose fill computes to none paints no fill inside text filled with a solid, a gradient
  // or a pattern, as does a tspan whose fill references a missing paint server with no fallback. A
  // tspan with no fill of its own shares the text's fill.
  constexpr std::string_view kNoFill = R"svg(fill="none")svg";
  for (const TextStrokePaintCase& paint : kTextStrokePaints) {
    SCOPED_TRACE(paint.label);
    const std::string fill = R"svg(fill=")svg" + std::string(paint.paint) + "\"";
    const std::array<SpanStrokeCase, 3> cases = {{
        {"span_fill_none", fill, kNoFill, "", fill, kNoFill, false, paint.defs,
         /*pathPerGlyph=*/true},
        {"span_fill_missing_reference", fill, R"svg(fill="url(#missing)")svg", "", fill, kNoFill,
         false, paint.defs, /*pathPerGlyph=*/true},
        {"span_shares_fill", fill, "", "", fill, fill, false, paint.defs, /*pathPerGlyph=*/true},
    }};
    for (const SpanStrokeCase& testCase : cases) {
      SCOPED_TRACE(testCase.label);
      const SpanStrokeRenders renders = RenderSpanStrokeCase(testCase);
      editor::tests::CompareBitmapToBitmap(renders.actual, renders.expected,
                                           "span_paint_" + std::string(testCase.label),
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
  // An unfilled span still draws its own stroke. The stroke is thin enough that the strokes of
  // neighboring glyphs do not meet, so stroking each glyph outline on its own draws the same
  // pixels as stroking the run.
  const SpanStrokeCase singleCase{"span_fill_none_stroked",
                                  R"svg(fill="blue")svg",
                                  R"svg(fill="none" stroke="red" stroke-width="1")svg",
                                  "",
                                  R"svg(fill="blue")svg",
                                  R"svg(fill="none" stroke="red" stroke-width="1")svg",
                                  false,
                                  "",
                                  /*pathPerGlyph=*/true};
  SCOPED_TRACE(singleCase.label);
  const SpanStrokeRenders renders = RenderSpanStrokeCase(singleCase);
  editor::tests::CompareBitmapToBitmap(renders.actual, renders.expected,
                                       "span_paint_" + std::string(singleCase.label),
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, TextSpanReferencingANonPaintServerIsNotPaintedWithTheTextPaint) {
  // A tspan whose fill or stroke references an element that exists but is neither a gradient nor a
  // pattern paints its fallback color, or nothing without one, as a shape with the same paint does,
  // inside text painted with a solid, a gradient or a pattern.
  constexpr std::string_view kShape = R"svg(<rect id="shape" width="10" height="10"/>)svg";
  constexpr std::string_view kNoFill = R"svg(fill="none")svg";
  for (const TextStrokePaintCase& paint : kTextStrokePaints) {
    SCOPED_TRACE(paint.label);
    const std::string defs = std::string(paint.defs) + std::string(kShape);
    const std::string fill = R"svg(fill=")svg" + std::string(paint.paint) + "\"";
    const std::string stroke =
        R"svg(fill="none" stroke-width="2" stroke=")svg" + std::string(paint.paint) + "\"";
    const std::array<SpanStrokeCase, 4> cases = {{
        {"span_fill_non_paint_server", fill, R"svg(fill="url(#shape)")svg", "", fill, kNoFill,
         false, defs, /*pathPerGlyph=*/true},
        {"span_fill_non_paint_server_fallback", fill, R"svg(fill="url(#shape) green")svg", "", fill,
         R"svg(fill="green")svg", false, defs, /*pathPerGlyph=*/true},
        {"span_stroke_non_paint_server", stroke, R"svg(stroke="url(#shape)")svg", "", stroke,
         kNoFill, false, defs},
        {"span_stroke_non_paint_server_fallback", stroke, R"svg(stroke="url(#shape) green")svg", "",
         stroke, R"svg(fill="none" stroke-width="2" stroke="green")svg", false, defs},
    }};
    for (const SpanStrokeCase& testCase : cases) {
      ExpectSpanStrokesMatchOutlinePaths(testCase);
    }
  }
}

/// A pattern of a tspan's own, different from every paint of \ref kTextStrokePaints.
constexpr std::string_view kSpanOwnPattern =
    R"svg(<pattern id="own" patternUnits="userSpaceOnUse" width="6" height="6">)svg"
    R"svg(<rect width="6" height="3" fill="green"/></pattern>)svg";

/// Text "Te<tspan>xt</tspan>" as the content of a `<use>` or a marker, with \p spanAttributes on
/// the tspan, and the glyph outline paths that must draw the same pixels.
struct SpanContextPaintCase {
  std::string_view label;
  std::string_view context;                ///< "use", "marker" or "none" (text drawn directly).
  std::string_view textAttributes;         ///< Attributes of the `<text>`.
  std::string_view spanAttributes;         ///< Attributes of the `<tspan>` around "xt".
  std::string_view textPaint;              ///< Attributes of the paths of the "Te" outlines.
  std::string_view spanPaint;              ///< Attributes of the paths of the "xt" outlines.
  std::string_view defs = "";              ///< Paint servers of both documents.
  std::string_view contextFill = "green";  ///< Fill of the `<use>` or the marker's shape.
  std::string_view markerOrigin = "0 0";   ///< Where the marker's shape starts.
};

TEST_F(RendererRegressionTests, TextSpanContextPaintTakesTheContextElementPaint) {
  // A tspan whose fill or stroke is `context-fill` or `context-stroke` paints with the paint of the
  // context element: the `<use>` that instantiates the text, or the shape that references the
  // marker holding it. Outside any context element the keywords paint nothing. Text whose own fill
  // is `context-fill` keeps painting the context paint. The text inside a `<use>` sets no stroke of
  // its own, since it would otherwise inherit the `<use>` element's stroke.
  constexpr std::string_view kText =
      R"svg(x="20" y="120" font-family="Noto Sans" font-size="60" )svg";

  // A gradient context paint keeps the context element's user space: the marker placed away from
  // the origin paints the canvas-space gradient, which the outline paths, drawn in the marker's
  // translated space, reach through a gradient transform that undoes the translation.
  constexpr std::string_view kContextGradients =
      R"svg(<linearGradient id="g" gradientUnits="userSpaceOnUse" x1="30" y1="0" x2="230")svg"
      R"svg( y2="0"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/>)svg"
      R"svg(</linearGradient><linearGradient id="shifted" href="#g")svg"
      R"svg( gradientTransform="translate(-30 -20)"/>)svg";
  const std::array<SpanContextPaintCase, 9> cases = {{
      {"use_span_context_fill", "use", R"svg(fill="black" stroke="none")svg",
       R"svg(fill="context-fill")svg", R"svg(fill="black")svg", R"svg(fill="green")svg"},
      {"use_span_context_stroke", "use", R"svg(fill="black" stroke="none")svg",
       R"svg(fill="none" stroke="context-stroke" stroke-width="1")svg", R"svg(fill="black")svg",
       R"svg(fill="none" stroke="blue" stroke-width="1")svg"},
      {"use_text_context_fill", "use", R"svg(fill="context-fill" stroke="none")svg", "",
       R"svg(fill="green")svg", R"svg(fill="green")svg"},
      {"marker_span_context_fill", "marker", R"svg(fill="black")svg",
       R"svg(fill="context-fill")svg", R"svg(fill="black")svg", R"svg(fill="green")svg"},
      {"marker_span_context_stroke", "marker", R"svg(fill="black")svg",
       R"svg(fill="none" stroke="context-stroke" stroke-width="1")svg", R"svg(fill="black")svg",
       R"svg(fill="none" stroke="blue" stroke-width="1")svg"},
      {"marker_text_context_fill", "marker", R"svg(fill="context-fill")svg", "",
       R"svg(fill="green")svg", R"svg(fill="green")svg"},
      {"no_context_span_fill", "none", R"svg(fill="black")svg", R"svg(fill="context-fill")svg",
       R"svg(fill="black")svg", R"svg(fill="none")svg"},
      {"no_context_span_stroke", "none", R"svg(fill="black" stroke="red" stroke-width="1")svg",
       R"svg(stroke="context-stroke")svg", R"svg(fill="black" stroke="red" stroke-width="1")svg",
       R"svg(fill="black")svg"},
      {"marker_span_context_gradient_away_from_origin", "marker", R"svg(fill="black")svg",
       R"svg(fill="context-fill")svg", R"svg(fill="black")svg", R"svg(fill="url(#shifted)")svg",
       kContextGradients, R"svg(url(#g))svg", "30 20"},
  }};
  for (const SpanContextPaintCase& testCase : cases) {
    SCOPED_TRACE(testCase.label);
    const std::string text = "<text id=\"text\" " + std::string(kText) +
                             std::string(testCase.textAttributes) + ">Te<tspan " +
                             std::string(testCase.spanAttributes) + ">xt</tspan></text>";
    std::string body;
    if (testCase.context == "use") {
      body = "<defs>" + std::string(testCase.defs) + text +
             R"svg(</defs><use href="#text" fill=")svg" + std::string(testCase.contextFill) +
             R"svg(" stroke="blue"/>)svg";
    } else if (testCase.context == "marker") {
      // The marker's user space is the canvas translated to the path's start, \c markerOrigin: it
      // does not scale or rotate, and it does not clip. The path itself paints nothing visible.
      body = "<defs>" + std::string(testCase.defs) +
             R"svg(<marker id="m" markerUnits="userSpaceOnUse" markerWidth="200")svg"
             R"svg( markerHeight="200" overflow="visible">)svg" +
             text + R"svg(</marker></defs><path d="M )svg" + std::string(testCase.markerOrigin) +
             R"svg( l 0 1" fill=")svg" + std::string(testCase.contextFill) +
             R"svg(" stroke="blue" stroke-opacity="0" marker-start="url(#m)"/>)svg";
    } else {
      body = text;
    }
    SVGDocument textDocument =
        instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());

    // The outlines come from the same text laid out on its own, at the same place.
    SVGDocument layoutDocument =
        instantiateSubtree(text, parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(layoutDocument, ResvgResourceRoot() / "fonts");
    (void)RenderDocumentWithBackend(layoutDocument, ActiveRendererBackend());
    const std::vector<Path> outlines = GlyphOutlines(layoutDocument, "#text");
    ASSERT_THAT(outlines, testing::SizeIs(4));
    const std::span<const Path> all(outlines);
    std::string paths = "<defs>" + std::string(testCase.defs) + "</defs><g transform=\"translate(" +
                        std::string(testCase.context == "marker" ? testCase.markerOrigin : "0 0") +
                        ")\">";
    for (std::size_t i = 0; i < all.size(); ++i) {
      paths += "<path " + std::string(i < 2 ? testCase.textPaint : testCase.spanPaint) + " d=\"" +
               JoinedPathData(all.subspan(i, 1)) + "\"/>";
    }
    paths += "</g>";
    SVGDocument pathDocument =
        instantiateSubtree(paths, parser::SVGParser::Options(), Vector2i(200, 200));
    const RendererBitmap expected =
        RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "span_context_paint_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "span_context_paint_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TextSpanContextPatternPaintTakesTheContextElementPattern) {
  constexpr std::string_view kText =
      R"svg(x="20" y="120" font-family="Noto Sans" font-size="60" )svg";
  constexpr std::string_view kContextPatterns =
      R"svg(<pattern id="p" patternUnits="userSpaceOnUse" width="6" height="6">)svg"
      R"svg(<rect width="6" height="3" fill="green"/>)svg"
      R"svg(<rect y="3" width="6" height="3" fill="orange"/></pattern>)svg"
      R"svg(<pattern id="other" patternUnits="userSpaceOnUse" width="6" height="6">)svg"
      R"svg(<rect width="3" height="6" fill="blue"/>)svg"
      R"svg(<rect x="3" width="3" height="6" fill="red"/></pattern>)svg"
      R"svg(<pattern id="shifted" href="#p" patternTransform="translate(-30 -20)"/>)svg"
      R"svg(<pattern id="shifted_x" href="#other" patternTransform="translate(-3 0)"/>)svg"
      R"svg(<pattern id="hidden_pat" display="none" patternUnits="userSpaceOnUse" width="6" height="6">)svg"
      R"svg(<rect width="6" height="6" fill="purple"/></pattern>)svg"
      R"svg(<pattern id="shown_pat" patternUnits="userSpaceOnUse" width="6" height="6">)svg"
      R"svg(<rect width="6" height="6" fill="purple"/></pattern>)svg"
      R"svg(<pattern id="zero" patternUnits="userSpaceOnUse" width="0" height="6">)svg"
      R"svg(<rect width="6" height="6" fill="purple"/></pattern>)svg"
      R"svg(<pattern id="empty" patternUnits="userSpaceOnUse" width="6" height="6"/>)svg";

  struct SpanContextPatternCase {
    std::string_view label;
    std::string_view context;
    std::string_view textAttributes;
    std::string_view spanAttributes;
    std::string_view textPaint;
    std::string_view spanPaint;
    std::string_view contextFill;
    std::string_view contextStroke;
    std::string_view markerOrigin = "0 0";
    std::string_view textTransform = "";
    bool strokeSpanAsChunk = false;
  };

  const std::array<SpanContextPatternCase, 10> cases = {{
      {"use_span_context_fill_pattern", "use", R"svg(fill="black" stroke="none")svg",
       R"svg(fill="context-fill")svg", R"svg(fill="black")svg", R"svg(fill="url(#p)")svg",
       R"svg(url(#p))svg", "blue"},
      {"use_span_context_stroke_pattern", "use", R"svg(fill="black" stroke="none")svg",
       R"svg(fill="none" stroke="context-stroke" stroke-width="2")svg", R"svg(fill="black")svg",
       R"svg(fill="none" stroke="url(#p)" stroke-width="2")svg", "green", R"svg(url(#p))svg", "0 0",
       "", /*strokeSpanAsChunk=*/true},
      {"use_span_context_fill_pattern_over_text_pattern", "use",
       R"svg(fill="url(#other)" stroke="none")svg", R"svg(fill="context-fill")svg",
       R"svg(fill="url(#other)")svg", R"svg(fill="url(#p)")svg", R"svg(url(#p))svg", "blue"},
      {"marker_span_context_fill_pattern", "marker", R"svg(fill="black")svg",
       R"svg(fill="context-fill")svg", R"svg(fill="black")svg", R"svg(fill="url(#shifted)")svg",
       R"svg(url(#p))svg", R"svg(url(#other))svg", "30 20"},
      {"marker_span_context_stroke_pattern", "marker", R"svg(fill="black")svg",
       R"svg(fill="none" stroke="context-stroke" stroke-width="2")svg", R"svg(fill="black")svg",
       R"svg(fill="none" stroke="url(#shifted)" stroke-width="2")svg", "green", R"svg(url(#p))svg",
       "30 20", "", /*strokeSpanAsChunk=*/true},
      {"use_span_context_fill_same_pattern_different_space", "use",
       R"svg(transform="translate(3 0)" fill="url(#other)" stroke="none")svg",
       R"svg(fill="context-fill")svg", R"svg(fill="url(#other)")svg",
       R"svg(fill="url(#shifted_x)")svg", R"svg(url(#other))svg", "blue", "0 0", "translate(3 0)"},
      {"use_span_context_fill_display_none_pattern_with_fallback", "use",
       R"svg(fill="url(#other)" stroke="none")svg", R"svg(fill="context-fill")svg",
       R"svg(fill="url(#other)")svg", R"svg(fill="url(#shown_pat)")svg",
       R"svg(url(#hidden_pat) green)svg", "blue"},
      {"use_span_context_fill_display_none_pattern", "use",
       R"svg(fill="url(#other)" stroke="none")svg", R"svg(fill="context-fill")svg",
       R"svg(fill="url(#other)")svg", R"svg(fill="url(#shown_pat)")svg",
       R"svg(url(#hidden_pat))svg", "blue"},
      {"use_span_context_fill_zero_pattern_fallback_over_text_pattern", "use",
       R"svg(fill="url(#other)" stroke="none")svg", R"svg(fill="context-fill")svg",
       R"svg(fill="url(#other)")svg", R"svg(fill="green")svg", R"svg(url(#zero) green)svg", "blue"},
      {"use_span_context_fill_empty_pattern_transparent_over_text_pattern", "use",
       R"svg(fill="url(#other)" stroke="none")svg", R"svg(fill="context-fill")svg",
       R"svg(fill="url(#other)")svg", R"svg(fill="url(#empty) green")svg",
       R"svg(url(#empty) green)svg", "blue"},
  }};

  for (const SpanContextPatternCase& testCase : cases) {
    SCOPED_TRACE(testCase.label);
    const std::string text = "<text id=\"text\" " + std::string(kText) +
                             std::string(testCase.textAttributes) + ">Te<tspan " +
                             std::string(testCase.spanAttributes) + ">xt</tspan></text>";
    std::string body;
    if (testCase.context == "use") {
      body = "<defs>" + std::string(kContextPatterns) + text +
             R"svg(</defs><use href="#text" fill=")svg" + std::string(testCase.contextFill) +
             R"svg(" stroke=")svg" + std::string(testCase.contextStroke) + R"svg("/>)svg";
    } else {
      body = "<defs>" + std::string(kContextPatterns) +
             R"svg(<marker id="m" markerUnits="userSpaceOnUse" markerWidth="200")svg"
             R"svg( markerHeight="200" overflow="visible">)svg" +
             text + R"svg(</marker></defs><path d="M )svg" + std::string(testCase.markerOrigin) +
             R"svg( l 0 1" fill=")svg" + std::string(testCase.contextFill) + R"svg(" stroke=")svg" +
             std::string(testCase.contextStroke) +
             R"svg(" stroke-opacity="0" marker-start="url(#m)"/>)svg";
    }
    SVGDocument textDocument =
        instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());

    SVGDocument layoutDocument =
        instantiateSubtree(text, parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(layoutDocument, ResvgResourceRoot() / "fonts");
    (void)RenderDocumentWithBackend(layoutDocument, ActiveRendererBackend());
    const std::vector<Path> outlines = GlyphOutlines(layoutDocument, "#text");
    ASSERT_THAT(outlines, testing::SizeIs(4));
    const std::span<const Path> all(outlines);
    const std::string groupTransform = testCase.context == "marker"
                                           ? "translate(" + std::string(testCase.markerOrigin) + ")"
                                           : std::string(testCase.textTransform);
    std::string paths = "<defs>" + std::string(kContextPatterns) + "</defs><g";
    if (!groupTransform.empty()) {
      paths += " transform=\"" + groupTransform + "\"";
    }
    paths += ">";
    for (std::size_t i = 0; i < 2; ++i) {
      paths += "<path " + std::string(testCase.textPaint) + " d=\"" +
               JoinedPathData(all.subspan(i, 1)) + "\"/>";
    }
    if (testCase.strokeSpanAsChunk) {
      paths += "<path " + std::string(testCase.spanPaint) + " d=\"" +
               JoinedPathData(all.subspan(2)) + "\"/>";
    } else {
      for (std::size_t i = 2; i < all.size(); ++i) {
        paths += "<path " + std::string(testCase.spanPaint) + " d=\"" +
                 JoinedPathData(all.subspan(i, 1)) + "\"/>";
      }
    }
    paths += "</g>";
    SVGDocument pathDocument =
        instantiateSubtree(paths, parser::SVGParser::Options(), Vector2i(200, 200));
    const RendererBitmap expected =
        RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "span_context_pattern_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "span_context_pattern_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, ExternalUseSpanContextPatternUsesFallbackWithoutCrossRegistryRead) {
  class SingleExternalSvgLoader final : public ResourceLoaderInterface {
  public:
    explicit SingleExternalSvgLoader(std::string_view svg) : bytes_(svg.begin(), svg.end()) {}

    std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
        std::string_view url) override {
      if (url != "external.svg") {
        return ResourceLoaderError::NotFound;
      }
      return bytes_;
    }

  private:
    std::vector<uint8_t> bytes_;
  };

  constexpr std::string_view kExternalSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">)svg"
      R"svg(<text id="text" x="20" y="120" font-family="Noto Sans" font-size="60" fill="black">)svg"
      R"svg(Te<tspan fill="context-fill">xt</tspan></text></svg>)svg";

  constexpr std::string_view kHostPattern =
      R"svg(<defs><pattern id="hostPat" patternUnits="userSpaceOnUse" width="6" height="6">)svg"
      R"svg(<rect width="6" height="6" fill="orange"/></pattern></defs>)svg";

  struct ExternalCase {
    std::string_view label;
    std::string_view hostFill;
    std::string_view expectedSpanFill;
  };
  const std::array<ExternalCase, 2> cases = {{
      {"with_fallback", R"svg(url(#hostPat) green)svg", "green"},
      {"without_fallback", R"svg(url(#hostPat))svg", "none"},
  }};

  for (const ExternalCase& testCase : cases) {
    SCOPED_TRACE(testCase.label);
    const std::string hostSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">)svg" +
        std::string(kHostPattern) + R"svg(<use href="external.svg#text" fill=")svg" +
        std::string(testCase.hostFill) + R"svg("/></svg>)svg";
    SVGDocument::Settings settings;
    settings.resourceLoader = std::make_unique<SingleExternalSvgLoader>(kExternalSvg);
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(hostSvg, warnings, parser::SVGParser::Options(),
                                              std::move(settings));
    ASSERT_FALSE(parsed.hasError()) << parsed.error();
    SVGDocument document = std::move(parsed.result());
    document.setCanvasSize(200, 200);
    RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());

    const std::string expectedBody =
        R"svg(<text x="20" y="120" font-family="Noto Sans" font-size="60" fill="black">)svg"
        R"svg(Te<tspan fill=")svg" +
        std::string(testCase.expectedSpanFill) + R"svg(">xt</tspan></text>)svg";
    SVGDocument expectedDocument =
        instantiateSubtree(expectedBody, parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(expectedDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap expected =
        RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "external_use_span_context_pattern_visible");
    editor::tests::CompareBitmapToBitmap(
        actual, expected, "external_use_span_context_pattern_" + std::string(testCase.label),
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TextSpanPaintsItsOwnPattern) {
  // A tspan whose own fill or stroke references a pattern paints that pattern, inside text painted
  // with a solid, a gradient or a pattern.
  constexpr std::string_view kOwnFill = R"svg(fill="url(#own)")svg";
  constexpr std::string_view kOwnStroke = R"svg(stroke="url(#own)")svg";
  constexpr std::string_view kOwnStrokePath =
      R"svg(fill="none" stroke-width="4" stroke="url(#own)")svg";
  for (const TextStrokePaintCase& paint : kTextStrokePaints) {
    SCOPED_TRACE(paint.label);
    const std::string defs = std::string(paint.defs) + std::string(kSpanOwnPattern);
    const std::string fill = R"svg(fill=")svg" + std::string(paint.paint) + "\"";
    const std::string stroke =
        R"svg(fill="none" stroke-width="4" stroke=")svg" + std::string(paint.paint) + "\"";
    const std::array<SpanStrokeCase, 2> cases = {{
        {"span_own_pattern_fill", fill, kOwnFill, "", fill, kOwnFill, false, defs,
         /*pathPerGlyph=*/true},
        {"span_own_pattern_stroke", stroke, kOwnStroke, "", stroke, kOwnStrokePath, false, defs},
    }};
    for (const SpanStrokeCase& testCase : cases) {
      SCOPED_TRACE(testCase.label);
      const SpanStrokeRenders renders = RenderSpanStrokeCase(testCase);
      editor::tests::CompareBitmapToBitmap(renders.actual, renders.expected,
                                           "span_paint_" + std::string(testCase.label),
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
  // Inside pattern-painted text, a span that declares the text's own pattern paints it, and a span
  // whose own fill or stroke is a gradient paints that gradient.
  constexpr std::string_view kPatternFill = R"svg(fill="url(#paint)")svg";
  constexpr std::string_view kPatternStroke =
      R"svg(fill="none" stroke-width="4" stroke="url(#paint)")svg";
  constexpr std::string_view kOwnGradientFill = R"svg(fill="url(#ownGradient)")svg";
  constexpr std::string_view kOwnGradientStroke = R"svg(stroke="url(#ownGradient)")svg";
  constexpr std::string_view kOwnGradientStrokePath =
      R"svg(fill="none" stroke-width="4" stroke="url(#ownGradient)")svg";
  const std::string defs =
      std::string(kTextStrokePaints[2].defs) +
      R"svg(<linearGradient id="ownGradient" gradientUnits="userSpaceOnUse" x1="20" x2="180">)svg"
      R"svg(<stop offset="0" stop-color="green"/><stop offset="1" stop-color="orange"/>)svg"
      R"svg(</linearGradient>)svg";
  const std::array<SpanStrokeCase, 3> patternTextCases = {{
      {"span_declares_the_text_pattern", kPatternFill, kPatternFill, "", kPatternFill, kPatternFill,
       false, defs, /*pathPerGlyph=*/true},
      {"span_own_gradient_fill_in_pattern_text", kPatternFill, kOwnGradientFill, "", kPatternFill,
       kOwnGradientFill, false, defs, /*pathPerGlyph=*/true},
      {"span_own_gradient_stroke_in_pattern_text", kPatternStroke, kOwnGradientStroke, "",
       kPatternStroke, kOwnGradientStrokePath, false, defs},
  }};
  for (const SpanStrokeCase& testCase : patternTextCases) {
    SCOPED_TRACE(testCase.label);
    const SpanStrokeRenders renders = RenderSpanStrokeCase(testCase);
    editor::tests::CompareBitmapToBitmap(renders.actual, renders.expected,
                                         "span_paint_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// Definitions shared by the span pattern draw-path tests: the text's pattern, a span's own
/// pattern, and a clip path that clips nothing.
std::string SpanPatternDefinitions() {
  return "<defs>" + std::string(kTextStrokePaints[2].defs) + std::string(kSpanOwnPattern) +
         R"svg(<clipPath id="everything"><rect width="200" height="200"/></clipPath></defs>)svg";
}

/// Text filled with the text's pattern whose "xt" tspan carries \p spanAttributes.
std::string SpanPatternText(std::string_view textAttributes, std::string_view spanAttributes) {
  return R"svg(<text id="text" x="20" y="120" font-family="Noto Sans" font-size="60" fill="url(#paint)" )svg" +
         std::string(textAttributes) + R"svg(>Te<tspan )svg" + std::string(spanAttributes) +
         ">xt</tspan></text>";
}

/// Renders \p body with the fonts the text tests use.
RendererBitmap RenderSpanPatternDocument(const std::string& body) {
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// Renders \p body by capturing a render snapshot of it and replaying the snapshot.
RendererBitmap RenderSpanPatternDocumentThroughSnapshot(const std::string& body) {
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  const std::unique_ptr<RendererInterface> renderer =
      CreateRendererInstance(ActiveRendererBackend());
  RendererDriver driver(*renderer);
  const RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  driver.draw(snapshot);
  return renderer->takeSnapshot();
}

TEST_F(RendererRegressionTests, TextSpanOwnPatternPaintsInUseCopiesAndEffectSpans) {
  // A `<use>` copy of the text paints the span's own pattern as the text itself does, and so does a
  // span drawn through its own instance because it declares a clip path.
  const std::string defs = SpanPatternDefinitions();
  const RendererBitmap expected =
      RenderSpanPatternDocument(defs + SpanPatternText("", R"svg(fill="url(#own)")svg"));
  AssertVisibleFixture(expected, "span_own_pattern_visible");
  editor::tests::CompareBitmapToBitmap(
      RenderSpanPatternDocument(defs + "<defs>" + SpanPatternText("", R"svg(fill="url(#own)")svg") +
                                R"svg(</defs><use href="#text"/>)svg"),
      expected, "span_own_pattern_use_copy", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      RenderSpanPatternDocument(
          defs + SpanPatternText("", R"svg(fill="url(#own)" clip-path="url(#everything)")svg")),
      expected, "span_own_pattern_effect_span", editor::tests::PixelmatchIdentityParams());
  // A render snapshot records the span's tile in its span slot and replays it.
  editor::tests::CompareBitmapToBitmap(RenderSpanPatternDocumentThroughSnapshot(
                                           defs + SpanPatternText("", R"svg(fill="url(#own)")svg")),
                                       expected, "span_own_pattern_snapshot_replay",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, TextSpanOwnPatternCycleInsideThePatternPaintsNothing) {
  // A pattern whose content holds text with a span painted by the same pattern: inside the tile the
  // span's pattern is already being rendered, so the span paints nothing there, as with no fill.
  const auto document = [](std::string_view innerSpanFill) {
    return std::string(
               R"svg(<defs><pattern id="loop" patternUnits="userSpaceOnUse" width="50" height="50">)svg") +
           R"svg(<text x="0" y="40" font-family="Noto Sans" font-size="40" fill="blue">A<tspan )svg" +
           std::string(innerSpanFill) +
           R"svg(>B</tspan></text></pattern></defs><rect width="200" height="200" fill="url(#loop)"/>)svg";
  };
  const RendererBitmap expected = RenderSpanPatternDocument(document(R"svg(fill="none")svg"));
  AssertVisibleFixture(expected, "span_pattern_cycle_visible");
  editor::tests::CompareBitmapToBitmap(
      RenderSpanPatternDocument(document(R"svg(fill="url(#loop)")svg")), expected,
      "span_pattern_cycle", editor::tests::PixelmatchIdentityParams());
}

/// Accepts any number of changed pixels, for tests that check that a reference draws at all.
constexpr editor::tests::BitmapGoldenCompareParams kCountChangedPixels{
    .threshold = 0.0f,
    .maxMismatchedPixels = std::numeric_limits<int>::max(),
    .includeAntiAliasing = true,
};

TEST_F(RendererRegressionTests, GroupsAndMasksEndAtAnElementWithItsOwnPattern) {
  // The pattern of a text span, or of a filter's paint input, is instantiated after the element
  // that uses it. A group or a mask that ends with this element still ends there, so it draws the
  // same as with an empty group behind the element, and what follows is not part of it.
  const std::string text = SpanPatternText("", R"svg(fill="url(#own)")svg");
  struct Case {
    std::string_view label;
    std::string_view open;
    std::string last;
    std::string_view close;
  };
  const std::array<Case, 3> cases = {{
      {"group", R"svg(<g opacity="0.5">)svg", text, "</g>"},
      {"mask",
       R"svg(<mask id="m" maskUnits="userSpaceOnUse" width="200" height="200">)svg"
       R"svg(<rect width="200" height="100" fill="white"/>)svg",
       text, R"svg(</mask><rect width="200" height="200" fill="blue" mask="url(#m)"/>)svg"},
      {"filter",
       R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="100" height="100">)svg"
       R"svg(<feOffset in="FillPaint"/></filter><g opacity="0.5">)svg",
       R"svg(<rect width="40" height="40" fill="blue"/><g filter="url(#f)" fill="url(#own)"/>)svg",
       "</g>"},
  }};
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.label);
    if (testCase.label == "filter" &&
        !ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
      continue;
    }
    const auto draw = [&](const std::string& last) {
      return RenderSpanPatternDocument(
          SpanPatternDefinitions() + std::string(testCase.open) + last +
          std::string(testCase.close) +
          R"svg(<rect x="140" y="140" width="40" height="40" fill="red"/>)svg");
    };
    const RendererBitmap actual = draw(testCase.last);
    AssertVisibleFixture(actual, "ends_at_own_pattern_visible_" + std::string(testCase.label));
    editor::tests::CompareBitmapToBitmap(actual, draw(testCase.last + "<g/>"),
                                         "ends_at_own_pattern_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());

    std::string unpainted = testCase.last;
    constexpr std::string_view kOwnPaint = "url(#own)";
    unpainted.replace(unpainted.find(kOwnPaint), kOwnPaint.size(), "none");
    int changedPixels = 0;
    editor::tests::CompareBitmapToBitmap(actual, draw(unpainted),
                                         "draws_own_pattern_" + std::string(testCase.label),
                                         kCountChangedPixels, &changedPixels);
    EXPECT_THAT(changedPixels, testing::Gt(0)) << "the pattern itself is drawn";
  }
}

TEST_F(RendererRegressionTests, TextSpanOwnPatternContentIsSkippedWithTheText) {
  // When text whose span has a pattern of its own is not drawn, or the span's pattern has no tile,
  // the pattern content is skipped in step with it: the shape drawn after the text paints as it
  // does without the text, and the content never reaches the canvas. The "empty" pattern's content
  // would cover the canvas origin if it were drawn as ordinary content. Text has no culling
  // bounds, so it is never culled.
  const std::string defs =
      SpanPatternDefinitions() +
      R"svg(<defs><pattern id="empty" patternUnits="userSpaceOnUse" width="0" height="6">)svg"
      R"svg(<rect width="60" height="60" fill="red"/></pattern>)svg" +
      PrimitiveLimitFilter("refused", 33) + "</defs>";
  constexpr std::string_view kAfter =
      R"svg(<rect x="140" y="140" width="40" height="40" fill="url(#own)"/>)svg";
  const RendererBitmap withoutText = RenderSpanPatternDocument(defs + std::string(kAfter));
  AssertVisibleFixture(withoutText, "span_pattern_skip_after_visible");
  struct Case {
    std::string_view label;
    std::string_view textAttributes;
  };
  for (const Case& testCase : {Case{"hidden", R"svg(visibility="hidden")svg"},
                               Case{"filter_hidden", R"svg(filter="url(#refused)")svg"}}) {
    SCOPED_TRACE(testCase.label);
    editor::tests::CompareBitmapToBitmap(
        RenderSpanPatternDocument(
            defs + SpanPatternText(testCase.textAttributes, R"svg(fill="url(#own)")svg") +
            std::string(kAfter)),
        withoutText, "span_pattern_skip_" + std::string(testCase.label),
        editor::tests::PixelmatchIdentityParams());
  }
  // A span pattern with no tile area paints nothing, like a span with no fill.
  editor::tests::CompareBitmapToBitmap(
      RenderSpanPatternDocument(defs + SpanPatternText("", R"svg(fill="url(#empty)")svg") +
                                std::string(kAfter)),
      RenderSpanPatternDocument(defs + SpanPatternText("", R"svg(fill="none")svg") +
                                std::string(kAfter)),
      "span_pattern_skip_empty_tile", editor::tests::PixelmatchIdentityParams());
  // Inside solid-filled text as well: with no tile and no fallback color the span paints nothing,
  // and with a fallback color it paints that color.
  const auto solidText = [&](std::string_view spanAttributes) {
    return defs +
           R"svg(<text x="20" y="120" font-family="Noto Sans" font-size="60" fill="blue">Te<tspan )svg" +
           std::string(spanAttributes) + ">xt</tspan></text>" + std::string(kAfter);
  };
  editor::tests::CompareBitmapToBitmap(
      RenderSpanPatternDocument(solidText(R"svg(fill="url(#empty)")svg")),
      RenderSpanPatternDocument(solidText(R"svg(fill="none")svg")),
      "span_pattern_skip_empty_tile_in_solid_text", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      RenderSpanPatternDocument(solidText(R"svg(fill="url(#empty) green")svg")),
      RenderSpanPatternDocument(solidText(R"svg(fill="green")svg")),
      "span_pattern_empty_tile_fallback_in_solid_text", editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, DashedTextStrokeIsChargedToTheFrameDashBudget) {
  // A dashed text stroke spends the frame's dash work budget as a dashed path does. Each "l"
  // here (an 88 x 760 font-unit rectangle, 1696 units round at font-size 1000) dashes into about
  // 150,000 segments, so each chunk stays under the rasterizer's per-path dash limit and its
  // expansion under the stroke output limit, while the eight together pass the frame's
  // one-million-unit dash budget. The text is then
  // rejected exactly as a `<path>` of the same outlines is, its fill included when the stroke is
  // painted first. One "l" alone stays under every limit and draws.
  if (ActiveRendererBackend() != RendererBackend::TinySkia) {
    GTEST_SKIP() << "The dash work budget is the CPU renderer's";
  }
  constexpr std::string_view kStroke =
      R"svg(stroke="black" stroke-width="2" stroke-dasharray="0.00565")svg";
  const auto render = [](const std::string& body) {
    SVGDocument document =
        instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
    return RenderDocumentWithBackend(document, RendererBackend::TinySkia);
  };
  const std::string text =
      R"svg(<text x="20" y="120" font-family="Noto Sans" font-size="1000" )svg" +
      std::string(kStroke) + R"svg( fill="none">l</text>)svg";
  AssertVisibleFixture(render(text), "dashed_text_stroke_under_budget_visible");

  for (const std::string_view fill :
       {R"svg(fill="none")svg", R"svg(fill="green" paint-order="stroke")svg"}) {
    SCOPED_TRACE(fill);
    SVGDocument textDocument = instantiateSubtree(
        R"svg(<text id="text" x="20 278 536 794 1052 1310 1568 1826" y="120" font-family="Noto Sans" font-size="1000" )svg" +
            std::string(kStroke) + " " + std::string(fill) + ">llllllll</text>",
        parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual =
        RenderDocumentWithBackend(textDocument, RendererBackend::TinySkia);
    const RendererBitmap expected =
        render("<path d=\"" + GlyphOutlinePathData(textDocument, "#text") + "\" " +
               std::string(kStroke) + " " + std::string(fill) + "/>");
    editor::tests::CompareBitmapToBitmap(actual, expected, "dashed_text_stroke_dash_budget",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TextStrokeMatchesItsOutlinesWhereGlyphsMeetTheTargetEdge) {
  // The CPU backend does not expand a text chunk whose glyph strokes cannot reach the drawing
  // target. These runs place glyphs across and just beyond the target's edge, under rotation and
  // skew, with miter joins and square caps that reach farther than the stroke's half width, and
  // inside a pattern tile, a filter and a mask, whose targets are their own surfaces, and as a
  // hairline. Each must match a `<path>` of the same glyph outlines, which is never culled.
  struct Case {
    std::string_view label;
    std::string_view defs;
    std::string_view open;
    std::string_view close;
    std::string_view text;
  };
  constexpr std::array<Case, 6> kCases = {{
      {"rotated_miter", "", R"svg(<g transform="rotate(25 100 100) skewX(15)">)svg", "</g>",
       R"svg(x="150" y="60" font-size="60" stroke-width="8" stroke-linejoin="miter"
             stroke-miterlimit="10">WWWW)svg"},
      {"skewed_square_cap", "", R"svg(<g transform="skewY(-20)">)svg", "</g>",
       R"svg(x="-30" y="215" font-size="60" stroke-width="10" stroke-linecap="square">x-x)svg"},
      {"pattern",
       R"svg(<pattern id="tile" width="40" height="40" patternUnits="userSpaceOnUse">CONTENT</pattern>)svg",
       R"svg(<rect width="200" height="200" fill="url(#tile)"/>)svg", "",
       R"svg(x="20" y="30" font-size="40" stroke-width="3">WW)svg"},
      {"filter",
       R"svg(<filter id="soft" filterUnits="userSpaceOnUse" x="100" y="40" width="120" height="100"><feGaussianBlur stdDeviation="1"/></filter>)svg",
       R"svg(<g filter="url(#soft)">)svg", "</g>",
       R"svg(x="120" y="120" font-size="80" stroke-width="4">WW)svg"},
      {"mask", R"svg(<mask id="clipper"><rect width="150" height="150" fill="white"/></mask>)svg",
       R"svg(<g mask="url(#clipper)">)svg", "</g>",
       R"svg(x="100" y="160" font-size="80" stroke-width="4">WW)svg"},
      {"hairline", "", "", "", R"svg(x="10" y="120" font-size="40" stroke-width="0.4">Text)svg"},
  }};
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.label);
    const auto document = [&](const std::string& content) {
      std::string defs(testCase.defs);
      std::string body = "<defs>";
      const std::size_t marker = defs.find("CONTENT");
      if (marker != std::string::npos) {
        defs.replace(marker, std::string("CONTENT").size(), content);
        body += defs + "</defs>" + std::string(testCase.open) + std::string(testCase.close);
      } else {
        body +=
            defs + "</defs>" + std::string(testCase.open) + content + std::string(testCase.close);
      }
      return body;
    };
    SVGDocument textDocument = instantiateSubtree(
        document(R"svg(<text id="text" font-family="Noto Sans" fill="none" stroke="black" )svg" +
                 std::string(testCase.text) + "</text>"),
        parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());

    const std::string text(testCase.text);
    const std::string strokeAttributes =
        text.substr(text.find("stroke-width"), text.find('>') - text.find("stroke-width"));
    SVGDocument pathDocument =
        instantiateSubtree(document("<path d=\"" + GlyphOutlinePathData(textDocument, "#text") +
                                    "\" fill=\"none\" stroke=\"black\" " + strokeAttributes + "/>"),
                           parser::SVGParser::Options(), Vector2i(200, 200));
    const RendererBitmap expected =
        RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "text_stroke_target_edge_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "text_stroke_target_edge_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TextStrokeCoversOverlapsOfNonAdjacentGlyphsOnce) {
  // Glyphs whose strokes overlap without being neighbours in the run: `dx`/`dy` move "x" back
  // onto "T" while "e" touches neither, and in a mixed-direction run the right-to-left glyphs are
  // drawn in the reverse of their order in the text. Each chunk is still one shape.
  constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kCases = {{
      {"moved_back", R"svg(font-family="Noto Sans" dx="0 0 -60" dy="0 100 -100">Tex)svg"},
      {"mixed_direction", R"svg(font-family="Amiri">AB&#x628;&#x62A;&#x646;)svg"},
  }};
  const std::string stroke = TranslucentTextStroke(kTextStrokePaints[0]);
  for (const auto& [label, text] : kCases) {
    SCOPED_TRACE(label);
    SVGDocument textDocument =
        instantiateSubtree(R"svg(<text id="text" x="20" y="120" font-size="60" )svg" + stroke +
                               " " + std::string(text) + "</text>",
                           parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());

    SVGDocument pathDocument = instantiateSubtree(
        "<path d=\"" + GlyphOutlinePathData(textDocument, "#text") + "\" " + stroke + "/>",
        parser::SVGParser::Options(), Vector2i(200, 200));
    const RendererBitmap expected =
        RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "text_stroke_non_adjacent_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "text_stroke_non_adjacent_" + std::string(label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TextStrokeOutlinesEachChunkAsItsOwnShape) {
  // The second x starts a new text chunk at "ext", moved left so its stroke overlaps the stroke of
  // "T". Each chunk is one shape, so that overlap is painted once per chunk: twice.
  for (const TextStrokePaintCase& paint : kTextStrokePaints) {
    SCOPED_TRACE(paint.label);
    const std::string stroke = TranslucentTextStroke(paint);
    SVGDocument textDocument = instantiateSubtree(
        TextStrokePaintDefs(paint) +
            R"svg(<text id="text" x="20 42" y="120" font-family="Noto Sans" font-size="60" )svg" +
            stroke + ">Text</text>",
        parser::SVGParser::Options(), Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(textDocument, ResvgResourceRoot() / "fonts");
    const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());

    const std::vector<Path> outlines = GlyphOutlines(textDocument, "#text");
    ASSERT_THAT(outlines, testing::SizeIs(4));
    const std::span<const Path> glyphs(outlines);
    SVGDocument pathDocument = instantiateSubtree(
        TextStrokePaintDefs(paint) + "<path d=\"" + JoinedPathData(glyphs.first(1)) + "\" " +
            stroke + "/><path d=\"" + JoinedPathData(glyphs.subspan(1)) + "\" " + stroke + "/>",
        parser::SVGParser::Options(), Vector2i(200, 200));
    const RendererBitmap expected =
        RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "text_stroke_chunk_outlines_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "text_stroke_chunk_outlines_" + std::string(paint.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// One text element of the editor's "Text and Style" sample: its attributes and content.
struct EditorSampleText {
  std::string_view attributes;  //!< Attributes, without `id`.
  std::string_view content;     //!< Character data.
};

/// The editor's "Text and Style" sample (`donner/editor/art/samples/text-style.svg`) at \p width x
/// \p height device pixels, with \p stroke inherited by every text element. Each text element is
/// drawn by \p drawText from its index and definition. Its `Inter, sans-serif` family falls back
/// to the embedded Public Sans, as in the editor.
std::string EditorTextStyleSample(
    int width, int height, std::string_view stroke,
    const std::function<std::string(size_t, const EditorSampleText&)>& drawText) {
  constexpr std::array<EditorSampleText, 4> kTexts = {{
      {R"svg(class="heading" x="48" y="110")svg", "Donner editor"},
      {R"svg(class="body" x="48" y="158")svg", "Text and style inspection"},
      {R"svg(x="48" y="270" fill="#f8f9fa" font-family="Inter, sans-serif" font-size="24px")svg",
       "Editable SVG source"},
      {R"svg(x="48" y="310" fill="#aeb6bf" font-family="Inter, sans-serif" font-size="18px")svg"
       R"svg( font-style="italic")svg",
       "Selectors, inheritance, and typography"},
  }};
  std::ostringstream svg;
  svg << R"svg(<svg xmlns="http://www.w3.org/2000/svg" width=")svg" << width
      << R"svg(" height=")svg" << height << R"svg(" viewBox="0 0 640 360">
  <rect width="640" height="360" fill="#17202a"/>
  <style>
    .heading { fill: #f8f9fa; font-family: Inter, sans-serif; font-size: 42px; font-weight: bold; }
    .body { fill: #9fe3c0; font-family: Inter, sans-serif; font-size: 22px; }
    .rule { stroke: #f0b429; stroke-width: 5; }
  </style>
  <g )svg"
      << stroke << ">";
  for (size_t i = 0; i < kTexts.size(); ++i) {
    svg << drawText(i, kTexts[i]);
  }
  svg << R"svg(</g>
  <line class="rule" x1="48" y1="202" x2="592" y2="202"/>
</svg>)svg";
  return svg.str();
}

TEST_F(RendererRegressionTests, EditorTextSampleStrokeMatchesStrokedGlyphOutlines) {
  // Adding a stroke to this sample was reported to draw the lowercase t crossbar as a rectangle
  // detached from its stem; no detached crossbar reproduces here. What this checks is that each
  // text element's stroke, with its fill removed, renders exactly like the stroke of a path made of
  // its glyph outlines, at the sample's own size and at twice that.
  const std::array<std::pair<Vector2i, std::string_view>, 4> cases = {{
      {Vector2i(640, 360), "1"},
      {Vector2i(640, 360), "2"},
      {Vector2i(640, 360), "4"},
      {Vector2i(1280, 720), "2"},
  }};
  for (const auto& [size, strokeWidth] : cases) {
    SCOPED_TRACE(testing::Message() << size << " stroke-width=" << strokeWidth);
    const std::string stroke =
        std::string(R"svg(stroke="#e8590c" stroke-width=")svg") + std::string(strokeWidth) + "\"";
    SVGDocument textDocument = ParseSvg(EditorTextStyleSample(
        size.x, size.y, stroke, [](size_t index, const EditorSampleText& text) {
          return "<text id=\"t" + std::to_string(index) + "\" style=\"fill: none\" " +
                 std::string(text.attributes) + ">" + std::string(text.content) + "</text>";
        }));
    const RendererBitmap actual = RenderDocumentWithBackend(textDocument, ActiveRendererBackend());
    SVGDocument pathDocument = ParseSvg(EditorTextStyleSample(
        size.x, size.y, stroke, [&textDocument](size_t index, const EditorSampleText& text) {
          return "<path d=\"" + GlyphOutlinePathData(textDocument, "#t" + std::to_string(index)) +
                 "\" style=\"fill: none\" " + std::string(text.attributes) + "/>";
        }));
    const RendererBitmap expected =
        RenderDocumentWithBackend(pathDocument, ActiveRendererBackend());
    AssertVisibleFixture(expected, "editor_text_sample_outlines_visible");
    editor::tests::CompareBitmapToBitmap(
        actual, expected,
        "editor_text_sample_stroke_" + std::to_string(size.x) + "_" + std::string(strokeWidth),
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, ExpandedThinCrossbarMatchesReferenceStroke) {
  const Path path = PathBuilder()
                        .moveTo({30, 10})
                        .lineTo({34, 10})
                        .lineTo({34, 24})
                        .lineTo({46, 24})
                        .lineTo({46, 28})
                        .lineTo({34, 28})
                        .lineTo({34, 55})
                        .lineTo({30, 55})
                        .lineTo({30, 28})
                        .lineTo({22, 28})
                        .lineTo({22, 24})
                        .lineTo({30, 24})
                        .closePath()
                        .build();
  const std::string header = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 80 80\">";
  const std::string source = header + "<path d=\"" + std::string(path.toSVGPathData()) +
                             "\" fill=\"none\" stroke=\"#ff00ff\" stroke-width=\"6\"/></svg>";
  const Path expanded = path.strokeToFill({.width = 6.0}, 0.1);
  const std::string outlineSource = header + "<path d=\"" + std::string(expanded.toSVGPathData()) +
                                    "\" fill=\"#ff00ff\" fill-rule=\"nonzero\"/></svg>";
  SVGDocument expectedDocument = instantiateSubtree(source, {}, {80, 80});
  SVGDocument actualDocument = instantiateSubtree(outlineSource, {}, {80, 80});
  const RendererBitmap expected =
      RenderDocumentWithBackend(expectedDocument, RendererBackend::TinySkia);
  const RendererBitmap actual =
      RenderDocumentWithBackend(actualDocument, RendererBackend::TinySkia);
  ExpectBitmapsIdentical(actual, expected, "expanded_thin_crossbar");
  if (IsRendererBackendAvailable(RendererBackend::Geode)) {
    const RendererBitmap geode =
        RenderDocumentWithBackend(expectedDocument, RendererBackend::Geode);
    ExpectBitmapsIdentical(geode, expected, "geode_thin_crossbar");
  }
}

TEST_F(RendererRegressionTests, ThickCrossbarStrokeMatchesItsUnionAtFractionalOffsets) {
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  constexpr std::string_view kCrossbar = "M30 10H34V24H46V28H34V55H30V28H22V24H30Z";
  // A six-unit miter stroke completely covers the four-unit-wide stem and crossbar.
  // Its boundary is the union of the two expanded axis-aligned rectangles.
  constexpr std::string_view kStrokeUnion = "M27 7H37V21H49V31H37V58H27V31H19V21H27Z";
  for (const std::string_view offset : {"0", "0.25", "-0.25"}) {
    for (const std::string_view opacity : {"1", "0.5"}) {
      SCOPED_TRACE(std::string(offset) + "/" + std::string(opacity));
      const std::string header =
          "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 80 80\"><g "
          "transform=\"translate(" +
          std::string(offset) + " " + std::string(offset) + ")\">";
      const std::string strokeSource =
          header + "<path d=\"" + std::string(kCrossbar) +
          "\" fill=\"none\" stroke=\"#ff00ff\" stroke-width=\"6\" stroke-opacity=\"" +
          std::string(opacity) + "\"/></g></svg>";
      const std::string unionSource = header + "<path d=\"" + std::string(kStrokeUnion) +
                                      "\" fill=\"#ff00ff\" fill-opacity=\"" + std::string(opacity) +
                                      "\"/></g></svg>";
      SVGDocument strokeDocument = instantiateSubtree(strokeSource, {}, {80, 80});
      SVGDocument unionDocument = instantiateSubtree(unionSource, {}, {80, 80});
      const RendererBitmap actual =
          RenderDocumentWithBackend(strokeDocument, RendererBackend::Geode);
      const RendererBitmap expected =
          RenderDocumentWithBackend(unionDocument, RendererBackend::Geode);
      const std::string label =
          "crossbar_union_" + std::string(offset) + "_" + std::string(opacity);
      ExpectBitmapsIdentical(actual, expected, label);
    }
  }
}

/// Default pixelmatch threshold with no differing pixels allowed and anti-aliased edge pixels
/// excluded. Identity is impossible here: the stroke and its reference are different
/// polygonizations of the same arc, which always differ on anti-aliased edge pixels. A sub-pixel
/// chord error therefore passes while a chord that misses whole pixels fails. The sub-pixel
/// guarantee comes from the Path-level sagitta test; these renderer tests catch chords that miss
/// whole pixels.
constexpr editor::tests::BitmapGoldenCompareParams kNoMismatchedPixelsParams =
    editor::tests::ApprovedPixelToleranceParams(0.02f, 0);

TEST_F(RendererRegressionTests, MagnifiedRoundStrokePiecesMatchTheirDeviceSizedGeometry) {
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  // Each magnified stroke is drawn through a 128x viewBox scale; its reference authors the same
  // geometry at device size, where the width-based subdivision keeps its chords far below a
  // pixel. Round pieces subdivided from the device-derived tolerance stay within a quarter pixel
  // of the reference, while pieces subdivided by their local width alone miss whole pixels.
  struct Case {
    const char* name;
    std::string_view magnified;
    std::string_view deviceSized;
  };
  const Case cases[] = {
      {"cap", R"(d="M1 2H2" stroke-width="2" stroke-linecap="round")",
       R"(d="M128 256H256" stroke-width="256" stroke-linecap="round")"},
      {"join", R"(d="M1 1H3V3" stroke-width="2" stroke-linejoin="round")",
       R"(d="M128 128H384V384" stroke-width="256" stroke-linejoin="round")"},
      {"dot", R"(d="M2 2h0" stroke-width="3" stroke-linecap="round")",
       R"(d="M256 256h0" stroke-width="384" stroke-linecap="round")"},
  };
  const auto source = [](std::string_view viewBox, std::string_view attributes) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"" + std::string(viewBox) +
           "\"><path fill=\"none\" stroke=\"#ff00ff\" " + std::string(attributes) + "/></svg>";
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    SVGDocument magnifiedDocument =
        instantiateSubtree(source("0 0 4 4", c.magnified), {}, {512, 512});
    SVGDocument deviceSizedDocument =
        instantiateSubtree(source("0 0 512 512", c.deviceSized), {}, {512, 512});
    const RendererBitmap expected =
        RenderDocumentWithBackend(deviceSizedDocument, RendererBackend::Geode);
    AssertVisibleFixture(expected, "magnified_round_" + std::string(c.name) + "_reference");
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithBackend(magnifiedDocument, RendererBackend::Geode), expected,
        "magnified_round_" + std::string(c.name), kNoMismatchedPixelsParams);
  }
}

TEST_F(RendererRegressionTests, HugeRoundCapMatchesItsTrueArc) {
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  // A round cap of radius 4e7 seen through a 256 px window centered on its edge. The reference
  // fills the true circle sampled about once per pixel along the window, so its edge is exact to
  // far below a pixel. The window sits pi / 8192 radians from the cap's apex, midway between two
  // vertices of a 4096-chord cap, where such a cap misses the arc by about 3 pixels.
  constexpr double kRadius = 4.0e7;
  const double windowAngle = -MathConstants<double>::kPi / 8192.0;
  const Vector2d windowCenter(128.5, 128.25);
  const Vector2d center =
      windowCenter - Vector2d(std::cos(windowAngle), std::sin(windowAngle)) * kRadius;
  const auto number = [](double value) {
    std::ostringstream stream;
    stream << std::setprecision(17) << value;
    return stream.str();
  };
  const auto point = [&](const Vector2d& p) { return number(p.x) + " " + number(p.y); };
  const auto document = [](const std::string& element) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 256 256\">" + element +
           "</svg>";
  };

  const std::string stroke = "<path fill=\"none\" stroke=\"#ff00ff\" stroke-width=\"" +
                             number(2.0 * kRadius) + "\" stroke-linecap=\"round\" d=\"M" +
                             point(center - Vector2d(10.0, 0.0)) + "L" + point(center) + "\"/>";

  // Sample the arc 1 px apart for 400 px on either side of the window center, then close the
  // polygon 1000 px inside the circle.
  constexpr int kHalfSamples = 400;
  std::string arc = "M";
  for (int i = -kHalfSamples; i <= kHalfSamples; ++i) {
    const double angle = windowAngle + static_cast<double>(i) / kRadius;
    arc += (i == -kHalfSamples ? "" : "L") +
           point(center + Vector2d(std::cos(angle), std::sin(angle)) * kRadius);
  }
  for (const int i : {kHalfSamples, -kHalfSamples}) {
    const double angle = windowAngle + static_cast<double>(i) / kRadius;
    arc += "L" + point(center + Vector2d(std::cos(angle), std::sin(angle)) * (kRadius - 1000.0));
  }
  const std::string reference = "<path fill=\"#ff00ff\" d=\"" + arc + "Z\"/>";

  SVGDocument strokeDocument = instantiateSubtree(document(stroke), {}, {256, 256});
  SVGDocument referenceDocument = instantiateSubtree(document(reference), {}, {256, 256});
  const RendererBitmap expected =
      RenderDocumentWithBackend(referenceDocument, RendererBackend::Geode);
  AssertVisibleFixture(expected, "huge_round_cap_reference");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(strokeDocument, RendererBackend::Geode), expected, "huge_round_cap",
      kNoMismatchedPixelsParams);
}

TEST_F(RendererRegressionTests, FractionalStrokeUnionPreservesGradientCoverage) {
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  for (const std::string_view offset : {"0.25", "-0.25"}) {
    const std::string header =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 80 80\">"
        "<defs><linearGradient id=\"paint\" gradientUnits=\"userSpaceOnUse\" x2=\"80\">"
        "<stop stop-color=\"red\"/><stop offset=\"1\" stop-color=\"blue\" stop-opacity=\"0.5\"/>"
        "</linearGradient></defs><g transform=\"translate(" +
        std::string(offset) + " " + std::string(offset) + ")\">";
    const std::string stroke =
        header +
        "<path d=\"M30 10H34V24H46V28H34V55H30V28H22V24H30Z\" "
        "fill=\"none\" stroke=\"url(#paint)\" stroke-width=\"6\"/></g></svg>";
    const std::string boundary = header +
                                 "<path d=\"M27 7H37V21H49V31H37V58H27V31H19V21H27Z\" "
                                 "fill=\"url(#paint)\"/></g></svg>";
    SVGDocument actualDocument = instantiateSubtree(stroke, {}, {80, 80});
    SVGDocument expectedDocument = instantiateSubtree(boundary, {}, {80, 80});
    ExpectBitmapsIdentical(RenderDocumentWithBackend(actualDocument, RendererBackend::Geode),
                           RenderDocumentWithBackend(expectedDocument, RendererBackend::Geode),
                           "gradient_stroke_union_" + std::string(offset));
  }
}

TEST_F(RendererRegressionTests, FractionalStrokeUnionPreservesClipMaskCoverage) {
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  const Path centerline = PathBuilder()
                              .moveTo({30, 10})
                              .lineTo({34, 10})
                              .lineTo({34, 24})
                              .lineTo({46, 24})
                              .lineTo({46, 28})
                              .lineTo({34, 28})
                              .lineTo({34, 55})
                              .lineTo({30, 55})
                              .lineTo({30, 28})
                              .lineTo({22, 28})
                              .lineTo({22, 24})
                              .lineTo({30, 24})
                              .closePath()
                              .build();
  const Path pieces = centerline.strokeToFill({.width = 6.0}, 0.1);
  for (const std::string_view offset : {"0.25", "-0.25"}) {
    const auto source = [&](std::string_view path) {
      return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 80 80\">"
             "<defs><clipPath id=\"clip\"><path transform=\"translate(" +
             std::string(offset) + " " + std::string(offset) + ")\" d=\"" + std::string(path) +
             "\"/></clipPath></defs><rect width=\"80\" height=\"80\" fill=\"#ff00ff\" "
             "fill-opacity=\"0.5\" clip-path=\"url(#clip)\"/></svg>";
    };
    SVGDocument actualDocument = instantiateSubtree(source(pieces.toSVGPathData()), {}, {80, 80});
    SVGDocument expectedDocument =
        instantiateSubtree(source("M27 7H37V21H49V31H37V58H27V31H19V21H27Z"), {}, {80, 80});
    ExpectBitmapsIdentical(RenderDocumentWithBackend(actualDocument, RendererBackend::Geode),
                           RenderDocumentWithBackend(expectedDocument, RendererBackend::Geode),
                           "clip_stroke_union_" + std::string(offset));
  }
}

TEST_F(RendererRegressionTests, MarkerPercentResolvesAgainstDefinitionViewport) {
  const auto render100 = [&](std::string_view source) {
    SVGDocument document = ParseSvg(source);
    document.setCanvasSize(100, 100);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  // Marker `m` is defined in the root 100x100 viewport, so markerWidth="20%" resolves to 20 user
  // units even when referenced by a path inside a nested 10x10 viewBox.
  const RendererBitmap actual = render100(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100" width="100" height="100">
      <defs>
        <marker id="m" markerWidth="20%" markerHeight="20%" refX="0" refY="0"
                markerUnits="userSpaceOnUse" orient="0">
          <rect width="100%" height="100%" fill="red"/>
        </marker>
      </defs>
      <svg x="0" y="0" width="100" height="100" viewBox="0 0 10 10">
        <path d="M 5 5 L 9 5" stroke="black" stroke-width="0.5" marker-start="url(#m)"/>
      </svg>
    </svg>
  )svg");
  const RendererBitmap expected = render100(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100" width="100" height="100">
      <defs>
        <marker id="m" markerWidth="20" markerHeight="20" refX="0" refY="0"
                markerUnits="userSpaceOnUse" orient="0">
          <rect width="100%" height="100%" fill="red"/>
        </marker>
      </defs>
      <svg x="0" y="0" width="100" height="100" viewBox="0 0 10 10">
        <path d="M 5 5 L 9 5" stroke="black" stroke-width="0.5" marker-start="url(#m)"/>
      </svg>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "marker_percent_definition_viewport_expected");
  editor::tests::CompareBitmapToBitmap(actual, expected, "marker_percent_definition_viewport",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Renders a stroked, unfilled underlined text with \p attributes, holding \p content, in a
/// 200 x 200 document. The default content is preserved spaces, which have no outlines, so only
/// the underline is drawn.
RendererBitmap RenderStrokedUnderline(std::string_view attributes,
                                      std::string_view content = "        ") {
  SVGDocument document = instantiateSubtree(
      R"svg(<text font-family="Noto Sans" font-size="40" xml:space="preserve" fill="none" stroke="black" style="text-decoration: underline" )svg" +
          std::string(attributes) + ">" + std::string(content) + "</text>",
      parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

TEST_F(RendererRegressionTests, TextDecorationStrokeWidthResolvesAgainstItsFontSize) {
  // A font-relative stroke-width on a decoration resolves against the font size of the element
  // that provides the decoration's paint. At 40px, 0.1em is 4px even over a 10px span, and
  // 0.2ex is 4.288px for the pinned Noto Sans (536/1000 em x-height).
  const RendererBitmap expected =
      RenderStrokedUnderline(R"svg(x="20" y="100" stroke-width="4")svg");
  AssertVisibleFixture(expected, "decoration_stroke_width_visible");
  constexpr std::string_view kSmallSpan = R"svg(<tspan font-size="10">        </tspan>)svg";
  const RendererBitmap expectedOverSpan =
      RenderStrokedUnderline(R"svg(x="20" y="100" stroke-width="4")svg", kSmallSpan);
  AssertVisibleFixture(expectedOverSpan, "decoration_stroke_width_over_span_visible");
  const RendererBitmap expectedEx =
      RenderStrokedUnderline(R"svg(x="20" y="100" stroke-width="4.288")svg");
  struct Case {
    std::string_view label;
    std::string_view width;
    std::string_view content;
    const RendererBitmap& expected;
  };
  for (const Case& testCase :
       {Case{"em", "0.1em", "        ", expected}, Case{"ex", "0.2ex", "        ", expectedEx},
        Case{"em_over_span", "0.1em", kSmallSpan, expectedOverSpan}}) {
    SCOPED_TRACE(testCase.label);
    const RendererBitmap actual = RenderStrokedUnderline(
        R"svg(x="20" y="100" stroke-width=")svg" + std::string(testCase.width) + "\"",
        testCase.content);
    editor::tests::CompareBitmapToBitmap(actual, testCase.expected,
                                         "decoration_stroke_width_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, NonScalingTextDecorationStrokeKeepsItsAuthoredWidth) {
  // Under `vector-effect: non-scaling-stroke` the underline's stroke takes the text stroke's
  // adjustment: its local width is the authored width divided by the square root of the
  // transform's determinant, as a stroke of that local width without the vector effect is.
  struct Case {
    std::string_view label;
    std::string_view transform;
    double determinant;
  };
  for (const Case& testCase :
       {Case{"uniform", "scale(2)", 4.0}, Case{"non_uniform", "scale(2 1)", 2.0}}) {
    SCOPED_TRACE(testCase.label);
    const std::string placed =
        R"svg(x="10" y="50" transform=")svg" + std::string(testCase.transform) + "\" ";
    std::ostringstream localWidth;
    localWidth << std::setprecision(17) << 4.0 / std::sqrt(testCase.determinant);
    const RendererBitmap actual = RenderStrokedUnderline(
        placed + R"svg(vector-effect="non-scaling-stroke" stroke-width="4")svg");
    const RendererBitmap expected =
        RenderStrokedUnderline(placed + "stroke-width=\"" + localWidth.str() + "\"");
    AssertVisibleFixture(expected, "non_scaling_decoration_visible_" + std::string(testCase.label));
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "non_scaling_decoration_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TextDecorationUnderlineRenders) {
  const char* svg = "donner/svg/renderer/testdata/geode_text_decoration_underline.svg";
  const char* golden = "donner/svg/renderer/testdata/golden/geode_text_decoration_underline.png";

  SVGDocument document = loadSVG(svg, ResvgResourceRoot());
  renderAndCompare(document, svg, golden, GoldenParams());
}

TEST_F(RendererRegressionTests, InlineSizeAutoFlowWrapsText) {
  // SVG2 inline-size: text greedily wraps to the 150px measure into stacked lines.
  const char* svg = "donner/svg/renderer/testdata/text_inline_size_wrap.svg";
  const char* golden = "donner/svg/renderer/testdata/golden/text_inline_size_wrap.png";

  SVGDocument document = loadSVG(svg, ResvgResourceRoot());
  Params params = GoldenParams();
  params.withGeodeMaxPixelsDifferent(160);
  renderAndCompare(document, svg, golden, params);
}

TEST_F(RendererRegressionTests, PatternFillOnTextDoesNotLeakToNextShape) {
  const char* svg = "donner/svg/renderer/testdata/geode_text_pattern_fill.svg";
  const char* golden = "donner/svg/renderer/testdata/golden/geode_text_pattern_fill.png";

  SVGDocument document = loadSVG(svg, ResvgResourceRoot());
  renderAndCompare(document, svg, golden, GoldenParams());
}

TEST_F(RendererRegressionTests, SpanGradientOverridesElementPatternFill) {
  const char* svg = "donner/svg/renderer/testdata/geode_text_span_gradient_over_pattern.svg";
  const char* golden =
      "donner/svg/renderer/testdata/golden/geode_text_span_gradient_over_pattern.png";

  SVGDocument document = loadSVG(svg, ResvgResourceRoot());
  renderAndCompare(document, svg, golden, GoldenParams());
}

TEST_F(RendererRegressionTests, SpanGradientOverridesElementPatternStroke) {
  const char* svg = "donner/svg/renderer/testdata/geode_text_span_gradient_over_pattern_stroke.svg";
  const char* golden =
      "donner/svg/renderer/testdata/golden/geode_text_span_gradient_over_pattern_stroke.png";

  SVGDocument document = loadSVG(svg, ResvgResourceRoot());
  renderAndCompare(document, svg, golden, GoldenParams());
}

TEST_F(RendererRegressionTests, NestedTextRotationMatchesExplicitCharacterRotations) {
  const RendererBitmap inherited = RenderTextOpacityCase(
      R"svg(<text x="15" y="90" font-family="Noto Sans" font-size="24"
                  rotate="1 2 3 4 5 6 7">A<tspan rotate="10 20 30">B<tspan>C</tspan><tspan rotate="90">D</tspan><tspan>E</tspan></tspan><tspan>F</tspan><tspan>G</tspan><tspan>H</tspan></text>)svg");
  const RendererBitmap explicitRotations = RenderTextOpacityCase(
      R"svg(<text x="15" y="90" font-family="Noto Sans" font-size="24"
                  rotate="1">A<tspan rotate="10">B<tspan rotate="20">C</tspan><tspan rotate="90">D</tspan><tspan rotate="30">E</tspan></tspan><tspan rotate="6">F</tspan><tspan rotate="7">G</tspan><tspan rotate="7">H</tspan></text>)svg");

  ASSERT_THAT(inherited.empty(), testing::IsFalse());
  ASSERT_THAT(explicitRotations.empty(), testing::IsFalse());
  AssertVisibleFixture(explicitRotations, "explicit_character_rotations_visible");
  editor::tests::CompareBitmapToBitmap(inherited, explicitRotations, "nested_character_rotations",
                                       editor::tests::PixelmatchIdentityParams());
}

// `lengthAdjust="spacing"` accrues one per-gap adjustment after each character of the span, the
// last included. SVG 2 leaves the following text undefined; Chrome shifts it by the accrued amount,
// and the resvg references agree. A span fitted to its natural length plus two gaps therefore
// places every glyph, including the following text, where a `letter-spacing` of one gap does.
TEST_F(RendererRegressionTests, SpacingTextLengthOnSpanPlacesFollowingTextLikeLetterSpacing) {
  constexpr double kGap = 6.0;
  const auto spanMarkup = [](std::string_view spanAttributes) {
    return std::string(
               R"svg(<text x="10" y="90" font-family="Noto Sans" font-size="24"><tspan id="span" )svg") +
           std::string(spanAttributes) + R"svg(>nmn</tspan>uu</text>)svg";
  };

  SVGDocument fitted =
      instantiateSubtree(spanMarkup(""), parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(fitted, ResvgResourceRoot() / "fonts");
  auto span = fitted.querySelector("#span")->cast<SVGTSpanElement>();
  span.setTextLength(Lengthd(span.getComputedTextLength() + 2.0 * kGap, Lengthd::Unit::None));
  const RendererBitmap actual = RenderDocumentWithBackend(fitted, ActiveRendererBackend());
  const RendererBitmap expected =
      RenderTextOpacityCase(spanMarkup("letter-spacing=\"" + std::to_string(kGap) + "\""));

  AssertVisibleFixture(expected, "letter_spaced_span_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "spacing_text_length_following_text",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, UnicodePositioningAcrossSpansMatchesExplicitPositions) {
  struct Case {
    const char* name;
    const char* prefix;
    int prefixCodepoints;
  };
  const Case cases[] = {
      {"supplementary", "&#x1F600;", 1},
      {"BMP", "&#xE9;", 1},
      {"combining", "A&#x301;", 2},
      {"joiner", "&#x200D;", 1},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.name);
    const std::string start = R"svg(<text font-family="Noto Sans" font-size="24" )svg";
    const std::string inherited = start +
                                  R"svg(x="10 20 30 40" y="55 65 75 85" dx="1 2 3 4" dy="1 2 3 4"
                      rotate="0 10 20 30">)svg" +
                                  test.prefix + "<tspan>B</tspan>C</text>";
    const int bX = 11 * (test.prefixCodepoints + 1);
    const int bY = 56 + 11 * test.prefixCodepoints;
    const int bRotation = 10 * test.prefixCodepoints;
    const std::string prefixPositions = test.prefixCodepoints == 1
                                            ? R"svg(x="11" y="56" rotate="0")svg"
                                            : R"svg(x="11" y="56" rotate="0")svg";
    const std::string explicitPositions =
        start + "><tspan " + prefixPositions + ">" + test.prefix + "</tspan><tspan x='" +
        std::to_string(bX + (test.prefixCodepoints == 2 ? 2 : 0)) + "' y='" +
        std::to_string(bY + (test.prefixCodepoints == 2 ? 2 : 0)) + "' rotate='" +
        std::to_string(bRotation) + "'>B</tspan><tspan x='" + std::to_string(bX + 11) + "' y='" +
        std::to_string(bY + 11) + "' rotate='" + std::to_string(bRotation + 10) +
        "'>C</tspan></text>";
    const RendererBitmap actual = RenderTextOpacityCase(inherited);
    const RendererBitmap expected = RenderTextOpacityCase(explicitPositions);
    ASSERT_THAT(actual.empty(), testing::IsFalse());
    AssertVisibleFixture(expected, std::string("unicode_positions_visible_") + test.name);
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         std::string("unicode_positions_") + test.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, TypographicGroupsSkipAbsoluteAndCarryRelativePositions) {
  const RendererBitmap actual = RenderTextOpacityCase(R"svg(
    <text font-family="Noto Sans" font-size="24" x="10 99 80" y="55 99 55"
          dx="1 2 3" dy="1 4 3" rotate="10 80 30">A&#x301;<tspan>B</tspan></text>
  )svg");
  const RendererBitmap expected = RenderTextOpacityCase(R"svg(
    <text font-family="Noto Sans" font-size="24"><tspan x="11" y="56" rotate="10">A&#x301;</tspan><tspan x="85" y="62" rotate="30">B</tspan></text>
  )svg");
  AssertVisibleFixture(expected, "typographic_groups_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "typographic_groups_positions",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, JoinerDoesNotMergeSeparatelyShapedGlyphs) {
  const RendererBitmap actual = RenderTextOpacityCase(
      R"svg(<text font-family="Noto Sans" font-size="24" x="12 99 80" y="65" rotate="0 70 20">A&#x200D;B</text>)svg");
  const RendererBitmap expected = RenderTextOpacityCase(
      R"svg(<text font-family="Noto Sans" font-size="24"><tspan x="12" y="65" rotate="0">A&#x200D;</tspan><tspan x="80" y="65" rotate="20">B</tspan></text>)svg");
  AssertVisibleFixture(expected, "separate_joiner_glyphs_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "separate_joiner_glyphs_positions",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, AbsolutePositionsBreakOptionalLigatures) {
  const RendererBitmap actual = RenderTextOpacityCase(
      R"svg(<text font-family="Noto Sans" font-size="24" x="12 70" y="65">fi</text>)svg");
  const RendererBitmap expected = RenderTextOpacityCase(
      R"svg(<text font-family="Noto Sans" font-size="24"><tspan x="12" y="65">f</tspan><tspan x="70" y="65">i</tspan></text>)svg");
  AssertVisibleFixture(expected, "optional_ligatures_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "optional_ligatures_positions",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, FinalInternalRotationRepeatsOnFollowingGroup) {
  const RendererBitmap actual = RenderTextOpacityCase(
      R"svg(<text font-family="Noto Sans" font-size="24" x="12 99 80" y="65" rotate="10 70">A&#x301;B</text>)svg");
  const RendererBitmap expected = RenderTextOpacityCase(
      R"svg(<text font-family="Noto Sans" font-size="24"><tspan x="12" y="65" rotate="10">A&#x301;</tspan><tspan x="80" y="65" rotate="70">B</tspan></text>)svg");
  AssertVisibleFixture(expected, "internal_rotation_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "internal_rotation_positions",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, JoinedOutlineGlyphsPreserveSourceIndicesAcrossSpans) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  const RendererBitmap actual = RenderTextOpacityCase(R"svg(
    <text font-family="Noto Sans Devanagari" font-size="20" x="15 99 99 85" y="80 99 99 130"
          dx="1 2 3 4" dy="1 2 3 4" rotate="0 10 20 30">&#x915;&#x200D;&#x93F;<tspan>B</tspan></text>
  )svg");
  const RendererBitmap expected = RenderTextOpacityCase(R"svg(
    <text font-family="Noto Sans Devanagari" font-size="20"><tspan x="16" y="81" rotate="0">&#x915;&#x200D;&#x93F;</tspan><tspan x="94" y="139" rotate="30">B</tspan></text>
  )svg");
  AssertVisibleFixture(expected, "joined_outline_glyphs_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "joined_outline_glyphs_positions",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, DevanagariConjunctSplitAcrossTspansRendersIdenticallyToUnsplit) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  const RendererBitmap expected = RenderTextOpacityCase(R"svg(
    <text font-family="Noto Sans Devanagari" font-size="32" x="20" y="100">&#x0928;&#x092E;&#x0938;&#x094D;&#x0924;&#x0947;</text>
  )svg");
  AssertVisibleFixture(expected, "devanagari_namaste_unsplit_visible");

  const std::pair<const char*, const char*> kSplitCases[] = {
      {"before_virama",
       R"svg(<text font-family="Noto Sans Devanagari" font-size="32" x="20" y="100">&#x0928;&#x092E;&#x0938;<tspan>&#x094D;&#x0924;&#x0947;</tspan></text>)svg"},
      {"after_virama",
       R"svg(<text font-family="Noto Sans Devanagari" font-size="32" x="20" y="100">&#x0928;&#x092E;&#x0938;&#x094D;<tspan>&#x0924;&#x0947;</tspan></text>)svg"},
      {"before_matra",
       R"svg(<text font-family="Noto Sans Devanagari" font-size="32" x="20" y="100">&#x0928;&#x092E;&#x0938;&#x094D;&#x0924;<tspan>&#x0947;</tspan></text>)svg"},
      {"every_codepoint",
       R"svg(<text font-family="Noto Sans Devanagari" font-size="32" x="20" y="100">&#x0928;<tspan>&#x092E;</tspan><tspan>&#x0938;</tspan><tspan>&#x094D;</tspan><tspan>&#x0924;</tspan><tspan>&#x0947;</tspan></text>)svg"},
  };

  for (const auto& [label, markup] : kSplitCases) {
    SCOPED_TRACE(label);
    const RendererBitmap actual = RenderTextOpacityCase(markup);
    editor::tests::CompareBitmapToBitmap(actual, expected, label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, EmptyTextSpansDoNotConsumeRelativePositioning) {
  const RendererBitmap actual = RenderTextOpacityCase(
      R"svg(<text font-family="Noto Sans" font-size="24" y="60" dx="5" dy="7"><tspan>A</tspan>B</text>)svg");
  const RendererBitmap expected = RenderTextOpacityCase(
      R"svg(<text font-family="Noto Sans" font-size="24" x="5" y="67">A<tspan>B</tspan></text>)svg");
  AssertVisibleFixture(expected, "empty_text_relative_positions_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "empty_text_relative_positions",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, TextOpacityAppliesOnceLikeGroupOpacity) {
  const RendererBitmap textOpacity = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120"
                  opacity="0.5">S</text>)svg");
  const RendererBitmap groupOpacity = RenderTextOpacityCase(
      R"svg(<g opacity="0.5"><text x="20" y="150" font-family="Noto Sans"
                                   font-size="120">S</text></g>)svg");
  const RendererBitmap opaque = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120">S</text>)svg");

  ExpectVisibleBitmap(textOpacity, "text_opacity_visible");
  ExpectBitmapsDiffer(textOpacity, opaque, "text_opacity_differs_from_opaque");
  ExpectBitmapsIdentical(textOpacity, groupOpacity, "text_opacity_matches_group_opacity");
}

TEST_F(RendererRegressionTests, ImageOpacityAppliesOnceLikeGroupOpacity) {
  const RendererBitmap imageOpacity = RenderImageOpacityCase(true, false);
  const RendererBitmap groupOpacity = RenderImageOpacityCase(false, true);
  const RendererBitmap opaque = RenderImageOpacityCase(false, false);

  ExpectBitmapsDiffer(imageOpacity, opaque, "image_opacity_differs_from_opaque");
  ExpectBitmapsIdentical(imageOpacity, groupOpacity, "image_opacity_matches_group_opacity");
}

/// A 4x4 checkerboard of two opaque colors, as a PNG data URI. Upscaled twelvefold, every
/// destination pixel lands between source texel centers, so the sampling kernel decides each one.
constexpr std::string_view kCheckerImageDataUri =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAQAAAAECAIAAAAmkwkpAAAAGklEQVR42mM4oRElt+oOhGSAs05oRDHglAEAXzIXcULo"
    "C6MAAAAASUVORK5CYII=";

/// Renders the checkerboard as an `<image>` at 48x48 on a 64x64 canvas with the given
/// `image-rendering` attribute, omitted when empty, with \p backend.
RendererBitmap RenderCheckerImage(std::string_view imageRendering,
                                  RendererBackend backend = ActiveRendererBackend()) {
  std::string body = R"svg(<image x="8" y="8" width="48" height="48")svg";
  if (!imageRendering.empty()) {
    body += " image-rendering=\"" + std::string(imageRendering) + "\"";
  }
  body += " href=\"" + std::string(kCheckerImageDataUri) + "\"/>";
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(64, 64));
  return RenderDocumentWithBackend(document, backend);
}

/// Renders the same placement through `feImage`, with the given `image-rendering` attribute on the
/// `feImage`, omitted when empty. Its default quality sampling is the Mitchell-Netravali cubic
/// (B = C = 1/3) on both backends, which makes it the oracle for the `<image>` quality kernel.
RendererBitmap RenderCheckerFeImage(std::string_view imageRendering = "") {
  std::string body =
      R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
              <feImage x="8" y="8" width="48" height="48")svg";
  if (!imageRendering.empty()) {
    body += " image-rendering=\"" + std::string(imageRendering) + "\"";
  }
  body += " href=\"" + std::string(kCheckerImageDataUri) + R"svg("/>
            </filter>
            <rect width="64" height="64" filter="url(#f)"/>)svg";
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

TEST_F(RendererRegressionTests, ImageQualityRenderingUsesMitchellCubicSampling) {
  const RendererBitmap mitchell = RenderCheckerFeImage();
  AssertVisibleFixture(mitchell, "image_mitchell_oracle_visible");
  for (std::string_view imageRendering : {"", "auto", "optimizeQuality", "high-quality"}) {
    SCOPED_TRACE(testing::Message() << "image-rendering=\"" << imageRendering << "\"");
    editor::tests::CompareBitmapToBitmap(
        RenderCheckerImage(imageRendering), mitchell,
        "image_quality_mitchell_" +
            std::string(imageRendering.empty() ? "unspecified" : imageRendering),
        editor::tests::PixelmatchIdentityParams());
  }
}

/// Straight RGBA pixels of a \p width x \p height image, row-major.
using StraightImage = std::vector<std::uint8_t>;

/// The 4x4 checkerboard decoded from \ref kCheckerImageDataUri.
StraightImage CheckerPixels() {
  StraightImage pixels;
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 4; ++x) {
      const bool even = (x + y) % 2 == 0;
      pixels.insert(pixels.end(), {std::uint8_t(even ? 200 : 30), std::uint8_t(even ? 40 : 170),
                                   std::uint8_t(even ? 90 : 220), 255});
    }
  }
  return pixels;
}

/// A 4x4 checkerboard of opaque black and half-transparent white, as a PNG data URI. Cubic
/// overshoot next to the opaque black texels pushes premultiplied color above alpha.
constexpr std::string_view kTranslucentCheckerDataUri =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAQAAAAECAYAAACp8Z5+AAAAG0lEQVR42mNgYGD4/////wY4jcJhYPjPQFAFAL5AI+Eh"
    "uRmVAAAAAElFTkSuQmCC";

/// The pixels decoded from \ref kTranslucentCheckerDataUri.
StraightImage TranslucentCheckerPixels() {
  StraightImage pixels;
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 4; ++x) {
      const bool even = (x + y) % 2 == 0;
      pixels.insert(pixels.end(), {std::uint8_t(even ? 0 : 255), std::uint8_t(even ? 0 : 255),
                                   std::uint8_t(even ? 0 : 255), std::uint8_t(even ? 255 : 128)});
    }
  }
  return pixels;
}

/// An 8x8 opaque image whose every texel differs from its neighbors, as a PNG data URI.
constexpr std::string_view kGradientImageDataUri =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAIAAABLbSncAAAAJ0lEQVR42mNkYGBQYPivwMCIRrIwKPxnYGBkYEAnWRgU"
    "sIgyDLAOAGXeId0ohAJHAAAAAElFTkSuQmCC";

/// The pixels decoded from \ref kGradientImageDataUri.
StraightImage GradientPixels() {
  StraightImage pixels;
  for (int y = 0; y < 8; ++y) {
    for (int x = 0; x < 8; ++x) {
      pixels.insert(pixels.end(), {std::uint8_t(x * 32), std::uint8_t(y * 32),
                                   std::uint8_t((x + y) % 2 == 0 ? 0 : 255), 255});
    }
  }
  return pixels;
}

/// Opaque gray canvas fill; under it, premultiplied color above alpha brightens the result.
constexpr std::uint8_t kReferenceGray = 128;

/// Renders `<image>` markup over an opaque gray 64x64 canvas with the active backend.
RendererBitmap RenderImageOverGray(std::string_view imageMarkup) {
  const std::string body =
      R"svg(<rect width="64" height="64" fill="rgb(128,128,128)"/>)svg" + std::string(imageMarkup);
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// Draws \p pixels (\p width x \p height, straight alpha) into \p destRect of an opaque gray
/// 64x64 canvas with tiny-skia directly, the sampling reference resvg and TinySkia share. Its
/// pipeline also picks nearest sampling for a translation-only transform.
RendererBitmap TinySkiaImageReference(const StraightImage& pixels, int width, int height,
                                      const Box2d& destRect, tiny_skia::FilterQuality quality) {
  constexpr int kSize = 64;
  std::vector<std::uint8_t> canvas(kSize * kSize * 4, kReferenceGray);
  for (std::size_t i = 3; i < canvas.size(); i += 4) {
    canvas[i] = 255;
  }
  std::optional<tiny_skia::Pixmap> target =
      tiny_skia::Pixmap::fromVec(std::move(canvas), tiny_skia::IntSize(kSize, kSize));
  const std::vector<std::uint8_t> premultiplied = PremultiplyRgba(pixels);
  const std::optional<tiny_skia::PixmapView> source = tiny_skia::PixmapView::fromBytes(
      premultiplied, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height));
  if (!target.has_value() || !source.has_value()) {
    ADD_FAILURE() << "could not build the tiny-skia reference pixmaps";
    return RendererBitmap{};
  }
  tiny_skia::PixmapPaint paint;
  paint.quality = quality;
  const tiny_skia::Transform targetFromImage = tiny_skia::Transform::fromRow(
      static_cast<float>(destRect.width() / width), 0.0f, 0.0f,
      static_cast<float>(destRect.height() / height), static_cast<float>(destRect.topLeft.x),
      static_cast<float>(destRect.topLeft.y));
  tiny_skia::MutablePixmapView targetView = target->mutableView();
  tiny_skia::Painter::drawPixmap(targetView, 0, 0, *source, paint, targetFromImage);
  const std::span<const std::uint8_t> data = target->data();
  RendererBitmap bitmap;
  bitmap.dimensions = Vector2i(kSize, kSize);
  bitmap.rowBytes = kSize * 4;
  bitmap.alphaType = AlphaType::Premultiplied;
  bitmap.pixels.assign(data.begin(), data.end());
  return bitmap;
}

TEST_F(RendererRegressionTests, ImageSmoothRenderingUsesBilinearSampling) {
  editor::tests::CompareBitmapToBitmap(
      RenderImageOverGray(
          R"svg(<image x="8" y="8" width="48" height="48" image-rendering="smooth" href=")svg" +
          std::string(kCheckerImageDataUri) + "\"/>"),
      TinySkiaImageReference(CheckerPixels(), 4, 4, Box2d::FromXYWH(8, 8, 48, 48),
                             tiny_skia::FilterQuality::Bilinear),
      "image_smooth_bilinear", editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, ImageCubicClampsChannelsOnlyToOne) {
  // Translucent source-over compositing onto an RGBA8Unorm target quantizes fragment output to
  // 8-bit before blending on Vulkan fixed-function blend units, differing by at most 1/255 from
  // float source-over (Metal matches by identity). Require zero pixels beyond that 1-step
  // tolerance on Geode and exact identity on TinySkia.
  const editor::tests::BitmapGoldenCompareParams params =
      ActiveRendererBackend() == RendererBackend::Geode
          ? editor::tests::ApprovedPixelToleranceParams(0.02f, 0, /*includeAntiAliasing=*/true)
          : editor::tests::PixelmatchIdentityParams();
  editor::tests::CompareBitmapToBitmap(
      RenderImageOverGray(R"svg(<image x="8" y="8" width="48" height="48" href=")svg" +
                          std::string(kTranslucentCheckerDataUri) + "\"/>"),
      TinySkiaImageReference(TranslucentCheckerPixels(), 4, 4, Box2d::FromXYWH(8, 8, 48, 48),
                             tiny_skia::FilterQuality::Bicubic),
      "image_cubic_translucent", params);
}

TEST_F(RendererRegressionTests, ImageRotatedBilinearAndCubicMatchSoftwareRenderer) {
  // Compare an interior region wholly covered by the 30-degree rotated 48x48 image centered at
  // (32, 32), so edge-coverage rasterization differences do not confound sampling parity.
  const Vector2i interiorOrigin(20, 20);
  const Vector2i interiorSize(24, 24);
  for (std::string_view imageRendering : {"smooth", "auto", "high-quality"}) {
    SCOPED_TRACE(testing::Message() << "image-rendering=\"" << imageRendering << "\"");
    const std::string svg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg"
        R"svg(<rect width="64" height="64" fill="rgb(128,128,128)"/>)svg"
        R"svg(<image x="8" y="8" width="48" height="48" transform="rotate(30 32 32)" image-rendering=")svg" +
        std::string(imageRendering) + R"svg(" href=")svg" + std::string(kCheckerImageDataUri) +
        R"svg("/></svg>)svg";
    SVGDocument softwareDoc = ParseSvg(svg);
    SVGDocument activeDoc = ParseSvg(svg);
    const RendererBitmap software =
        editor::tests::CropBitmap(RenderDocumentWithBackend(softwareDoc, RendererBackend::TinySkia),
                                  interiorOrigin, interiorSize);
    const RendererBitmap active =
        editor::tests::CropBitmap(RenderDocumentWithBackend(activeDoc, ActiveRendererBackend()),
                                  interiorOrigin, interiorSize);
    AssertVisibleFixture(software, "image_rotated_" + std::string(imageRendering) + "_visible");
    editor::tests::CompareBitmapToBitmap(active, software,
                                         "image_rotated_" + std::string(imageRendering),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// The `image-rendering` values of the sampling tests, with the empty string for none.
constexpr std::array<std::string_view, 8> kImageRenderingValues = {
    "",       "auto",          "optimizeQuality", "high-quality",
    "smooth", "optimizeSpeed", "crisp-edges",     "pixelated"};

std::string ImageRenderingLabel(std::string_view imageRendering) {
  return std::string(imageRendering.empty() ? "unspecified" : imageRendering);
}

/// The `image-rendering` attribute for \p imageRendering, empty when it is.
std::string ImageRenderingAttribute(std::string_view imageRendering) {
  return imageRendering.empty() ? std::string()
                                : " image-rendering=\"" + std::string(imageRendering) + "\"";
}

TEST_F(RendererRegressionTests, ImageTranslatedAtIntrinsicSizeSamplesNearest) {
  // The interior excludes the edge pixels the fractional translation covers partially.
  const Vector2i interiorOrigin(11, 21);
  const Vector2i interiorSize(7, 7);
  const RendererBitmap expected = editor::tests::CropBitmap(
      TinySkiaImageReference(GradientPixels(), 8, 8, Box2d::FromXYWH(10.25, 20.75, 8, 8),
                             tiny_skia::FilterQuality::Bicubic),
      interiorOrigin, interiorSize);
  for (std::string_view imageRendering : kImageRenderingValues) {
    SCOPED_TRACE(testing::Message() << "image-rendering=\"" << imageRendering << "\"");
    editor::tests::CompareBitmapToBitmap(
        editor::tests::CropBitmap(
            RenderImageOverGray(R"svg(<image x="10.25" y="20.75")svg" +
                                ImageRenderingAttribute(imageRendering) + " href=\"" +
                                std::string(kGradientImageDataUri) + "\"/>"),
            interiorOrigin, interiorSize),
        expected, "image_translated_nearest_" + ImageRenderingLabel(imageRendering),
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, ImageNearestAtFractionalScalesSamplesTexelUnderPixelCenter) {
  // Each placement stretches the 8x8 image by non-integer factors from integer edges, so no edge
  // pixel is covered partially. At 3.75, 2.5 and 0.75 device pixels per texel, texel boundaries
  // fall exactly on pixel centers, where the selected texel depends on how the inverse transform
  // rounds.
  const std::array<Box2d, 5> placements = {
      Box2d::FromXYWH(8, 8, 30, 30), Box2d::FromXYWH(8, 8, 20, 20), Box2d::FromXYWH(8, 8, 6, 6),
      Box2d::FromXYWH(8, 8, 30, 20), Box2d::FromXYWH(3, 5, 52, 46)};
  for (const Box2d& placement : placements) {
    const RendererBitmap expected = TinySkiaImageReference(GradientPixels(), 8, 8, placement,
                                                           tiny_skia::FilterQuality::Nearest);
    for (std::string_view imageRendering : {"optimizeSpeed", "crisp-edges"}) {
      SCOPED_TRACE(testing::Message()
                   << placement << " image-rendering=\"" << imageRendering << "\"");
      std::ostringstream markup;
      markup << "<image x=\"" << placement.topLeft.x << "\" y=\"" << placement.topLeft.y
             << "\" width=\"" << placement.width() << "\" height=\"" << placement.height()
             << "\" preserveAspectRatio=\"none\"" << ImageRenderingAttribute(imageRendering)
             << " href=\"" << kGradientImageDataUri << "\"/>";
      std::ostringstream label;
      label << "image_nearest_" << placement.width() << "x" << placement.height() << "_"
            << imageRendering;
      editor::tests::CompareBitmapToBitmap(RenderImageOverGray(markup.str()), expected, label.str(),
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// A PNG data URI for \p width x \p height opaque texels, each a distinct color.
std::string DistinctTexelImageDataUri(int width, int height) {
  std::vector<std::uint8_t> pixels;
  for (int i = 0; i < width * height; ++i) {
    pixels.insert(pixels.end(), {std::uint8_t(i * 53 % 256), std::uint8_t(i * 101 % 256),
                                 std::uint8_t(i * 197 % 256), 255});
  }
  const std::vector<std::uint8_t> png =
      RendererImageIO::writeRgbaPixelsToPngMemory(pixels, width, height);
  constexpr std::string_view kAlphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string uri = "data:image/png;base64,";
  for (std::size_t i = 0; i < png.size(); i += 3) {
    const std::uint32_t chunk = (std::uint32_t(png[i]) << 16) |
                                (i + 1 < png.size() ? std::uint32_t(png[i + 1]) << 8 : 0u) |
                                (i + 2 < png.size() ? std::uint32_t(png[i + 2]) : 0u);
    uri += kAlphabet[(chunk >> 18) & 63];
    uri += kAlphabet[(chunk >> 12) & 63];
    uri += i + 1 < png.size() ? kAlphabet[(chunk >> 6) & 63] : '=';
    uri += i + 2 < png.size() ? kAlphabet[chunk & 63] : '=';
  }
  return uri;
}

/// The texel coordinate `x * row[0] + (y * row[1] + row[2])` with the inner and outer
/// multiply-adds each fused or rounded after the multiply.
float NearestTexelCoordinate(const std::array<float, 3>& row, float x, float y, bool fusedInner,
                             bool fusedOuter) {
  volatile float yProduct = y * row[1];
  const float inner = fusedInner ? std::fma(y, row[1], row[2]) : yProduct + row[2];
  volatile float xProduct = x * row[0];
  return fusedOuter ? std::fma(x, row[0], inner) : xProduct + inner;
}

/// Whether \p row's texel at pixel center (\p x, \p y) depends on the evaluation order: some
/// fused or unfused order floors differently, or, for a row with a nonzero \p crossTerm, which a
/// compiler may also reassociate, the coordinate lies within 1/1024 texel of a texel boundary.
bool NearestTexelIsOrderDependent(const std::array<float, 3>& row, float crossTerm, float x,
                                  float y) {
  constexpr float kBoundaryMargin = 1.0f / 1024.0f;
  const float reference = NearestTexelCoordinate(row, x, y, false, false);
  for (const auto [fusedInner, fusedOuter] : {std::pair(false, false), std::pair(false, true),
                                              std::pair(true, false), std::pair(true, true)}) {
    const float value = NearestTexelCoordinate(row, x, y, fusedInner, fusedOuter);
    const bool nearBoundary =
        crossTerm != 0.0f && std::abs(value - std::round(value)) < kBoundaryMargin;
    if (std::floor(value) != std::floor(reference) || nearBoundary) {
      return true;
    }
  }
  return false;
}

/// The first pixel center of the \p size region at \p origin where nearest sampling through
/// \p targetFromTexel could select a different texel depending on how the GPU evaluates the
/// mapping, or `std::nullopt` when there is none. The software renderer evaluates it with a fused
/// multiply-add on some targets and without on others, and so may a GPU shader compiler; where the
/// orders disagree, the selected texel depends on the platform, and the two renderers cannot be
/// compared there. See \ref NearestTexelIsOrderDependent.
std::optional<Vector2i> FirstContractionDependentPixel(const Transform2d& targetFromTexel,
                                                       Vector2i origin, Vector2i size) {
  const std::optional<geode::NearestTexelRows> rows = geode::NearestTexelRowsFor(targetFromTexel);
  if (!rows.has_value()) {
    return origin;
  }
  for (int py = origin.y; py < origin.y + size.y; ++py) {
    for (int px = origin.x; px < origin.x + size.x; ++px) {
      const float x = static_cast<float>(px) + 0.5f;
      const float y = static_cast<float>(py) + 0.5f;
      // The cross term is the y coefficient of the x row and the x coefficient of the y row.
      if (NearestTexelIsOrderDependent(rows->texelX, rows->texelX[1], x, y) ||
          NearestTexelIsOrderDependent(rows->texelY, rows->texelY[0], x, y)) {
        return Vector2i(px, py);
      }
    }
  }
  return std::nullopt;
}

/// The \p size region at \p origin of \p svg rendered by the active backend and by the
/// software renderer, whose image sampling resvg shares.
struct RenderedImageRegions {
  RendererBitmap active;    //!< Rendered by the active backend.
  RendererBitmap software;  //!< Rendered by the software renderer.
};

RenderedImageRegions RenderImageRegions(std::string_view svg, Vector2i origin, Vector2i size) {
  SVGDocument softwareDocument = ParseSvg(svg);
  SVGDocument activeDocument = ParseSvg(svg);
  return RenderedImageRegions{
      editor::tests::CropBitmap(RenderDocumentWithBackend(activeDocument, ActiveRendererBackend()),
                                origin, size),
      editor::tests::CropBitmap(
          RenderDocumentWithBackend(softwareDocument, RendererBackend::TinySkia), origin, size)};
}

/// An `<image>` element drawing \p href into \p placement with nearest sampling.
std::string NearestImageMarkup(const Box2d& placement, std::string_view href) {
  std::ostringstream markup;
  markup << "<image x=\"" << placement.topLeft.x << "\" y=\"" << placement.topLeft.y
         << "\" width=\"" << placement.width() << "\" height=\"" << placement.height()
         << R"svg(" preserveAspectRatio="none" image-rendering="optimizeSpeed" href=")svg" << href
         << "\"/>";
  return markup.str();
}

TEST_F(RendererRegressionTests, ImageNearestSweepMatchesSoftwareRendererTexels) {
  // One row per placement: a W x 1 image stretched to each integer width from integer edges, so no
  // pixel is covered partially and, for even W, many texel boundaries pass through pixel centers.
  // A row with an order-dependent texel (see FirstContractionDependentPixel) is left out.
  constexpr int kMaxWidth = 80;
  int compared = 0;
  for (const int imageWidth : {2, 4, 8, 16}) {
    SCOPED_TRACE(testing::Message() << imageWidth << " texels");
    const std::string href = DistinctTexelImageDataUri(imageWidth, 1);
    std::ostringstream svg;
    svg << R"svg(<svg xmlns="http://www.w3.org/2000/svg" width=")svg" << kMaxWidth + 2
        << R"svg(" height=")svg" << kMaxWidth * 2 << "\">";
    for (int width = 1; width <= kMaxWidth; ++width) {
      const Box2d placement = Box2d::FromXYWH(1, (width - 1) * 2, width, 2);
      if (!FirstContractionDependentPixel(
               Transform2d::Scale(placement.width() / imageWidth, placement.height()) *
                   Transform2d::Translate(placement.topLeft),
               Vector2i(1, (width - 1) * 2), Vector2i(width, 2))
               .has_value()) {
        svg << NearestImageMarkup(placement, href);
        ++compared;
      }
    }
    svg << "</svg>";
    const RenderedImageRegions regions =
        RenderImageRegions(svg.str(), Vector2i(0, 0), Vector2i(kMaxWidth + 2, kMaxWidth * 2));
    const std::string label = "image_nearest_sweep_" + std::to_string(imageWidth);
    AssertVisibleFixture(regions.software, label + "_visible");
    editor::tests::CompareBitmapToBitmap(regions.active, regions.software, label,
                                         editor::tests::PixelmatchIdentityParams());
  }
  EXPECT_THAT(compared, testing::Gt(250));
}

TEST_F(RendererRegressionTests, ImageNearestAtAFarOriginMatchesSoftwareRendererTexels) {
  // Far from the origin, the inverse's rounding decides texels a double-precision inverse would
  // not. The compared region excludes the right edge column, which the image covers partially.
  const Box2d placement = Box2d::FromXYWH(1003, 2, 30.75, 4);
  ASSERT_THAT(
      FirstContractionDependentPixel(Transform2d::Scale(placement.width() / 3, placement.height()) *
                                         Transform2d::Translate(placement.topLeft),
                                     Vector2i(1003, 2), Vector2i(30, 4)),
      testing::Eq(std::nullopt));
  const RenderedImageRegions regions = RenderImageRegions(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="1040" height="8">)svg" +
          NearestImageMarkup(placement, DistinctTexelImageDataUri(3, 1)) + "</svg>",
      Vector2i(1003, 2), Vector2i(30, 4));
  const std::string label = "image_nearest_far_origin";
  AssertVisibleFixture(regions.software, label + "_visible");
  editor::tests::CompareBitmapToBitmap(regions.active, regions.software, label,
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, ImageNearestUnderTransformsMatchesSoftwareRendererTexels) {
  struct TransformCase {
    Transform2d deviceFromUser;
    std::string_view transform;
    std::string_view label;
    Vector2i interiorOrigin;
    Vector2i interiorSize;
  };
  // Rotation and skew use both off-diagonal terms of the inverse; the flip has a negative scale.
  // Each compared interior holds only pixels the 44-unit image covers completely: the software
  // renderer gives pixels an image edge crosses partial coverage, while Geode's image quad covers
  // a pixel fully or not at all. Under skewX(20) the right edge is x = 46 + 0.364 y, so row 12
  // keeps columns up to 49.
  const std::array<TransformCase, 4> cases = {{
      {Transform2d::Translate(-32, -32) * Transform2d::Rotate(MathConstants<double>::kPi / 6) *
           Transform2d::Translate(32, 32),
       "rotate(30 32 32)", "rotated", Vector2i(18, 18), Vector2i(28, 28)},
      {Transform2d::SkewX(MathConstants<double>::kPi / 9) * Transform2d::Translate(-6, 0),
       "translate(-6 0) skewX(20)", "skewed_x", Vector2i(20, 12), Vector2i(30, 36)},
      {Transform2d::SkewY(MathConstants<double>::kPi / 12) * Transform2d::Translate(0, -6),
       "translate(0 -6) skewY(15)", "skewed_y", Vector2i(12, 16), Vector2i(36, 33)},
      {Transform2d::Scale(-1, 1) * Transform2d::Translate(61, 0), "translate(61 0) scale(-1 1)",
       "flipped", Vector2i(0, 0), Vector2i(64, 64)},
  }};
  const Box2d placement = Box2d::FromXYWH(8, 8, 44, 44);
  for (const TransformCase& transformCase : cases) {
    SCOPED_TRACE(transformCase.label);
    ASSERT_THAT(FirstContractionDependentPixel(
                    Transform2d::Scale(placement.width() / 8, placement.height() / 8) *
                        Transform2d::Translate(placement.topLeft) * transformCase.deviceFromUser,
                    transformCase.interiorOrigin, transformCase.interiorSize),
                testing::Eq(std::nullopt));
    const RenderedImageRegions regions = RenderImageRegions(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><g transform=")svg" +
            std::string(transformCase.transform) + "\">" +
            NearestImageMarkup(placement, kGradientImageDataUri) + "</g></svg>",
        transformCase.interiorOrigin, transformCase.interiorSize);
    const std::string label = "image_nearest_" + std::string(transformCase.label);
    AssertVisibleFixture(regions.software, label + "_visible");
    editor::tests::CompareBitmapToBitmap(regions.active, regions.software, label,
                                         editor::tests::PixelmatchIdentityParams());
  }
  // The viewBox scale makes 28.125 device pixels per texel from integer device edges.
  const Box2d viewBoxPlacement = Box2d::FromXYWH(8, 8, 60, 60);
  ASSERT_THAT(FirstContractionDependentPixel(
                  Transform2d::Scale(viewBoxPlacement.width() / 8, viewBoxPlacement.height() / 8) *
                      Transform2d::Translate(viewBoxPlacement.topLeft) * Transform2d::Scale(3.75),
                  Vector2i(0, 0), Vector2i(300, 300)),
              testing::Eq(std::nullopt));
  const RenderedImageRegions regions = RenderImageRegions(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="300" viewBox="0 0 80 80">)svg" +
          NearestImageMarkup(viewBoxPlacement, kGradientImageDataUri) + "</svg>",
      Vector2i(0, 0), Vector2i(300, 300));
  const std::string label = "image_nearest_viewbox_scaled";
  AssertVisibleFixture(regions.software, label + "_visible");
  editor::tests::CompareBitmapToBitmap(regions.active, regions.software, label,
                                       editor::tests::PixelmatchIdentityParams());
}

// The feImage oracles compare against `<image>` drawn by tiny-skia, whose sampling resvg shares.
TEST_F(RendererRegressionTests, FeImageSamplesLikeImageForEachRendering) {
  for (std::string_view imageRendering : kImageRenderingValues) {
    SCOPED_TRACE(testing::Message() << "image-rendering=\"" << imageRendering << "\"");
    const RendererBitmap expected = RenderCheckerImage(imageRendering, RendererBackend::TinySkia);
    AssertVisibleFixture(expected, "feimage_image_oracle_" + ImageRenderingLabel(imageRendering));
    editor::tests::CompareBitmapToBitmap(RenderCheckerFeImage(imageRendering), expected,
                                         "feimage_sampling_" + ImageRenderingLabel(imageRendering),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// Renders \p element on a transparent 64x64 canvas through \p filterPrimitives, or unfiltered
/// when they are empty, inside \p groupTransform, with \p backend.
RendererBitmap RenderSamplingCase(std::string_view groupTransform, std::string_view element,
                                  std::string_view filterPrimitives,
                                  RendererBackend backend = ActiveRendererBackend()) {
  std::string body;
  if (!filterPrimitives.empty()) {
    body = R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-64" y="-64" width="192"
                         height="192">)svg" +
           std::string(filterPrimitives) + "</filter>";
  }
  body += "<g transform=\"" + std::string(groupTransform) + "\">";
  body += filterPrimitives.empty()
              ? std::string(element)
              : std::string(R"svg(<rect width="64" height="64" filter="url(#f)"/>)svg");
  body += "</g>";
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(64, 64));
  return RenderDocumentWithBackend(document, backend);
}

TEST_F(RendererRegressionTests, FeImageTranslatedAtIntrinsicSizeSamplesLikeImage) {
  // The interior excludes the edge pixels the fractional translation covers partially.
  const Vector2i interiorOrigin(11, 21);
  const Vector2i interiorSize(7, 7);
  for (std::string_view imageRendering : kImageRenderingValues) {
    SCOPED_TRACE(testing::Message() << "image-rendering=\"" << imageRendering << "\"");
    const std::string attributes = R"svg(x="10.25" y="20.75" width="8" height="8")svg" +
                                   ImageRenderingAttribute(imageRendering) + " href=\"" +
                                   std::string(kGradientImageDataUri) + "\"";
    editor::tests::CompareBitmapToBitmap(
        editor::tests::CropBitmap(RenderSamplingCase("", "", "<feImage " + attributes + "/>"),
                                  interiorOrigin, interiorSize),
        editor::tests::CropBitmap(RenderSamplingCase("", "<image " + attributes + "/>", ""),
                                  interiorOrigin, interiorSize),
        "feimage_translated_" + ImageRenderingLabel(imageRendering),
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, FeImageRotatedSamplesLikeImage) {
  // The interior excludes the image edges, which `<image>` antialiases and feImage clips to whole
  // pixels.
  const Vector2i interiorOrigin(16, 16);
  const Vector2i interiorSize(32, 32);
  for (std::string_view imageRendering : kImageRenderingValues) {
    SCOPED_TRACE(testing::Message() << "image-rendering=\"" << imageRendering << "\"");
    const std::string attributes = R"svg(x="8" y="8" width="48" height="48")svg" +
                                   ImageRenderingAttribute(imageRendering) + " href=\"" +
                                   std::string(kCheckerImageDataUri) + "\"";
    editor::tests::CompareBitmapToBitmap(
        editor::tests::CropBitmap(
            RenderSamplingCase("rotate(30 32 32)", "", "<feImage " + attributes + "/>"),
            interiorOrigin, interiorSize),
        editor::tests::CropBitmap(
            RenderSamplingCase("rotate(30 32 32)", "<image " + attributes + "/>", "",
                               RendererBackend::TinySkia),
            interiorOrigin, interiorSize),
        "feimage_rotated_" + ImageRenderingLabel(imageRendering),
        editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, EffectSpanLayoutRunsOncePerTextElement) {
  std::string body =
      R"svg(<defs><clipPath id="clip"><rect width="200" height="200"/></clipPath></defs>
                         <text x="10" y="150" font-family="Noto Sans" font-size="120">)svg";
  for (int span = 0; span < 12; ++span) {
    body += R"svg(<tspan clip-path="url(#clip)">S</tspan>)svg";
  }
  body += "</text>";
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");

  const RendererBitmap bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  ExpectVisibleBitmap(bitmap, "effect_span_layout_visible");
  const auto* textEngine = document.registry().ctx().find<TextEngine>();
  ASSERT_NE(textEngine, nullptr);
  EXPECT_EQ(textEngine->layoutCallCountForTesting(), 1u);

  const RendererBitmap second = RenderDocumentWithBackend(document, ActiveRendererBackend());
  ExpectBitmapsIdentical(second, bitmap, "effect_span_second_frame_matches_first");
  EXPECT_EQ(textEngine->layoutCallCountForTesting(), 2u);
}

TEST_F(RendererRegressionTests, ExternalTextEffectContextPaintIsResolvedForEachUse) {
  const std::filesystem::path testdata = "donner/svg/renderer/testdata/regressions";
  SVGDocument shared = loadSVG(
      "donner/svg/renderer/testdata/regressions/use-external-text-effect-context-shared.svg",
      testdata);
  SVGDocument separate = loadSVG(
      "donner/svg/renderer/testdata/regressions/use-external-text-effect-context-separate.svg",
      testdata);
  RegisterFontsFromDirectoryForTesting(shared, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(separate, ResvgResourceRoot() / "fonts");

  const RendererBitmap actual = RenderDocumentWithBackend(shared, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(separate, ActiveRendererBackend());
  ExpectVisibleBitmap(expected, "external_text_effect_context_visible");
  ExpectBitmapsIdentical(actual, expected, "external_text_effect_context_per_use");
}

TEST_F(RendererRegressionTests, EffectOwnerContextPaintOverridesTheTextRootPaint) {
  const std::filesystem::path testdata = "donner/svg/renderer/testdata/regressions";
  SVGDocument context =
      loadSVG("donner/svg/renderer/testdata/regressions/use-external-text-effect-owner-context.svg",
              testdata);
  SVGDocument explicitPaint = loadSVG(
      "donner/svg/renderer/testdata/regressions/use-external-text-effect-owner-explicit.svg",
      testdata);
  RegisterFontsFromDirectoryForTesting(context, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(explicitPaint, ResvgResourceRoot() / "fonts");

  const RendererBitmap actual = RenderDocumentWithBackend(context, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(explicitPaint, ActiveRendererBackend());
  ExpectVisibleBitmap(expected, "effect_owner_context_paint_visible");
  ExpectBitmapsIdentical(actual, expected, "effect_owner_context_paint_matches_explicit_red");
}

TEST_F(RendererRegressionTests, TextOpacityWithSpanWrapperAppliesOnceLikeGroupOpacity) {
  const RendererBitmap textOpacity = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120" opacity="0.5">
              <tspan>S</tspan></text>)svg");
  const RendererBitmap groupOpacity = RenderTextOpacityCase(
      R"svg(<g opacity="0.5"><text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan>S</tspan></text></g>)svg");
  const RendererBitmap opaque = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan>S</tspan></text>)svg");

  ExpectVisibleBitmap(textOpacity, "text_opacity_span_wrapper_visible");
  ExpectBitmapsDiffer(textOpacity, opaque, "text_opacity_span_wrapper_differs_from_opaque");
  ExpectBitmapsIdentical(textOpacity, groupOpacity,
                         "text_opacity_span_wrapper_matches_group_opacity");
}

TEST_F(RendererRegressionTests, NestedSpanOpacityComposesAsProduct) {
  const RendererBitmap nested = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan opacity="0.5"><tspan opacity="0.5">S</tspan></tspan></text>)svg");
  const RendererBitmap product = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan opacity="0.25">S</tspan></text>)svg");
  const RendererBitmap innerOnly = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan opacity="0.5">S</tspan></text>)svg");

  ExpectVisibleBitmap(nested, "nested_span_opacity_visible");
  ExpectBitmapsDiffer(nested, innerOnly, "nested_span_opacity_keeps_the_intermediate");
  ExpectBitmapsIdentical(nested, product, "nested_span_opacity_is_the_product");
}

TEST_F(RendererRegressionTests, SpanOpacityWithClipPathAppliesOnce) {
  const RendererBitmap spanOpacity = RenderTextOpacityCase(
      R"svg(<defs><clipPath id="clip"><rect width="200" height="200"/></clipPath></defs>
            <text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan opacity="0.5" clip-path="url(#clip)">S</tspan></text>)svg");
  const RendererBitmap groupOpacity = RenderTextOpacityCase(
      R"svg(<defs><clipPath id="clip"><rect width="200" height="200"/></clipPath></defs>
            <g opacity="0.5"><text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan clip-path="url(#clip)">S</tspan></text></g>)svg");
  const RendererBitmap opaque = RenderTextOpacityCase(
      R"svg(<defs><clipPath id="clip"><rect width="200" height="200"/></clipPath></defs>
            <text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan clip-path="url(#clip)">S</tspan></text>)svg");

  ExpectVisibleBitmap(spanOpacity, "span_opacity_clip_path_visible");
  ExpectBitmapsDiffer(spanOpacity, opaque, "span_opacity_clip_path_differs_from_opaque");
  ExpectBitmapsIdentical(spanOpacity, groupOpacity, "span_opacity_clip_path_applies_once");
}

TEST_F(RendererRegressionTests, OpaqueIntermediateSpanLeavesSpanOpacityUnchanged) {
  const RendererBitmap direct = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan opacity="0.5">S</tspan></text>)svg");
  const RendererBitmap throughOpaqueSpan = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan opacity="0.5"><tspan>S</tspan></tspan></text>)svg");
  const RendererBitmap opaque = RenderTextOpacityCase(
      R"svg(<text x="20" y="150" font-family="Noto Sans" font-size="120">
              <tspan><tspan>S</tspan></tspan></text>)svg");

  ExpectVisibleBitmap(direct, "span_opacity_visible");
  ExpectBitmapsDiffer(throughOpaqueSpan, opaque, "opaque_intermediate_span_differs_from_opaque");
  ExpectBitmapsIdentical(throughOpaqueSpan, direct, "opaque_intermediate_span_is_transparent");
}

TEST_F(RendererRegressionTests, NestedBaselineShiftRedrawIsIdempotent) {
  const char* svg = "donner/svg/renderer/testdata/text_nested_baseline_shift_idempotency.svg";
  SVGDocument document = loadSVG(svg, ResvgResourceRoot());

  const RendererBitmap first = RenderDocumentWithBackend(document, RendererBackend::TinySkia);
  const RendererBitmap second = RenderDocumentWithBackend(document, RendererBackend::TinySkia);

  ASSERT_FALSE(first.empty());
  ASSERT_FALSE(second.empty());
  ExpectBitmapsIdentical(second, first, "nested_baseline_shift_redraw");
}

TEST_F(RendererRegressionTests, FeImageFragmentRedrawIsIdempotent) {
  const char* svg = "donner/svg/renderer/testdata/feimage_fragment_idempotency.svg";
  SVGDocument document = loadSVG(svg, ResvgResourceRoot());

  const RendererBitmap first = RenderDocumentWithBackend(document, RendererBackend::TinySkia);
  const RendererBitmap second = RenderDocumentWithBackend(document, RendererBackend::TinySkia);

  ASSERT_FALSE(first.empty());
  ASSERT_FALSE(second.empty());
  ExpectBitmapsIdentical(second, first, "feimage_fragment_redraw");
}

// On a large canvas where a fragment feImage raster would exceed
// RendererFilterPreparationBudget::kMaximumImageBytes (4 MiB; 1600x1600 RGBA8 is ~10 MiB while
// staying within TinySkia's per-graph CPU work limit), the fragment is rasterized at a bounded
// reduced resolution and scaled into place instead of hiding the filtered element.
TEST_F(RendererRegressionTests, FeImageFragmentAboveImageBudgetRendersOnLargeCanvas) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="1600" height="1600" viewBox="0 0 200 200">
      <rect width="200" height="200" fill="#eeeeee"/>
      <defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="200">
          <feImage href="#source"/>
        </filter>
        <rect id="source" x="40" y="40" width="120" height="120" fill="#008000"/>
      </defs>
      <rect x="20" y="20" width="160" height="160" fill="#ff0000" filter="url(#f)"/>
    </svg>)svg");

  RendererTinySkia renderer;
  renderer.draw(document);
  const RendererBitmap bitmap = renderer.takeSnapshot();
  ASSERT_THAT(bitmap.empty(), testing::IsFalse());
  ASSERT_THAT(bitmap.dimensions, testing::Eq(Vector2i(1600, 1600)));

  const RendererFilterPreparationBudget* budget = renderer.filterPreparationBudget();
  ASSERT_THAT(budget, testing::NotNull());
  EXPECT_THAT(budget->rejected(), testing::IsFalse());
  EXPECT_THAT(budget->imageBytes(), testing::Gt(0u));
  EXPECT_THAT(budget->imageBytes(),
              testing::Le(RendererFilterPreparationBudget::kMaximumImageBytes));

  // Interior of #source (user [40, 160] -> device [320, 1280]) must paint green, not the gray
  // background from a dropped filter.
  EXPECT_THAT(PixelAt(bitmap, 800, 800), testing::ElementsAre(0, 128, 0, 255));
  // Outside #source on the gray background.
  EXPECT_THAT(PixelAt(bitmap, 80, 80), testing::ElementsAre(0xee, 0xee, 0xee, 255));
}

// On a large canvas where an external SVG feImage raster would exceed
// RendererFilterPreparationBudget::kMaximumImageBytes (4 MiB; 1200x1200 RGBA8 is ~5.5 MiB), the
// sub-document is rasterized at a bounded reduced resolution and scaled into place instead of
// hiding the filtered element.
TEST_F(RendererRegressionTests, FeImageExternalSvgAboveImageBudgetRendersOnLargeCanvas) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="1600" height="1600" viewBox="0 0 200 200">
      <rect width="200" height="200" fill="#eeeeee"/>
      <defs>
        <filter id="f" x="0" y="0" width="100%" height="100%"
                filterUnits="objectBoundingBox" primitiveUnits="userSpaceOnUse">
          <feImage href="data:image/svg+xml,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 viewBox=%220 0 100 100%22%3E%3Crect x=%2220%22 y=%2220%22 width=%2260%22 height=%2260%22 fill=%22%232244cc%22/%3E%3C/svg%3E"
                   x="25" y="25" width="150" height="150"
                   preserveAspectRatio="xMidYMid meet" result="extSvg"/>
          <feComposite in="extSvg" in2="SourceGraphic" operator="over"/>
        </filter>
      </defs>
      <rect x="25" y="25" width="150" height="150" fill="#44cc88" filter="url(#f)"/>
    </svg>)svg");

  RendererTinySkia renderer;
  renderer.draw(document);
  const RendererBitmap bitmap = renderer.takeSnapshot();
  ASSERT_THAT(bitmap.empty(), testing::IsFalse());
  ASSERT_THAT(bitmap.dimensions, testing::Eq(Vector2i(1600, 1600)));

  const RendererFilterPreparationBudget* budget = renderer.filterPreparationBudget();
  ASSERT_THAT(budget, testing::NotNull());
  EXPECT_THAT(budget->rejected(), testing::IsFalse());
  EXPECT_THAT(budget->imageBytes(), testing::Gt(0u));
  EXPECT_THAT(budget->imageBytes(),
              testing::Le(RendererFilterPreparationBudget::kMaximumImageBytes));

  // Center of the external SVG's blue square (user [55, 145] -> device [440, 1160]).
  EXPECT_THAT(PixelAt(bitmap, 800, 800), testing::ElementsAre(0x22, 0x44, 0xcc, 255));
  // Filtered green rect margin outside the external SVG's blue square (user (35, 35) -> device
  // (280, 280)).
  EXPECT_THAT(PixelAt(bitmap, 280, 280), testing::ElementsAre(0x44, 0xcc, 0x88, 255));
  // Unfiltered gray background.
  EXPECT_THAT(PixelAt(bitmap, 80, 80), testing::ElementsAre(0xee, 0xee, 0xee, 255));
}

// vector-effect: non-scaling-stroke keeps the stroke a constant device width under a scaled
// viewBox and an additional transform. The golden captures the correct rendering: thin (2px) blue
// non-scaling strokes next to thick (8px / 16px) red strokes that scale with the transform.
TEST_F(RendererRegressionTests, VectorEffectNonScalingStrokeIsConstantWidth) {
  const char* svg = "donner/svg/renderer/testdata/vector_effect_non_scaling_stroke.svg";
  const char* golden = "donner/svg/renderer/testdata/golden/vector_effect_non_scaling_stroke.png";

  SVGDocument document = loadSVG(svg, ResvgResourceRoot());
  renderAndCompare(document, svg, golden, GoldenParams());
}

// Self-validating guard against a silent no-op: the same document with and without the
// vector-effect attribute must render differently. If non-scaling-stroke were ignored, the two
// renders would be identical.
TEST_F(RendererRegressionTests, VectorEffectNonScalingStrokeChangesOutput) {
  const char* nonScalingSvg = "donner/svg/renderer/testdata/vector_effect_non_scaling_stroke.svg";
  const char* controlSvg = "donner/svg/renderer/testdata/vector_effect_scaling_stroke_control.svg";

  SVGDocument nonScalingDoc = loadSVG(nonScalingSvg, ResvgResourceRoot());
  SVGDocument controlDoc = loadSVG(controlSvg, ResvgResourceRoot());

  const RendererBitmap nonScaling =
      RenderDocumentWithBackend(nonScalingDoc, RendererBackend::TinySkia);
  const RendererBitmap control = RenderDocumentWithBackend(controlDoc, RendererBackend::TinySkia);

  ASSERT_FALSE(nonScaling.empty());
  ASSERT_FALSE(control.empty());
  ASSERT_EQ(nonScaling.dimensions, control.dimensions);
  ASSERT_EQ(nonScaling.pixels.size(), control.pixels.size());
  EXPECT_NE(nonScaling.pixels, control.pixels)
      << "vector-effect: non-scaling-stroke had no effect on the rendered output";
}

// `vector-effect: non-scaling-stroke` must hold the authored width under a non-uniform CTM.
// `scale(2, 1)` doubles a vertical stroke's device x extent while leaving a horizontal stroke's y
// extent unchanged; a single area-average scale factor cannot satisfy both. Both strokes must
// measure the authored 10px.
TEST_F(RendererRegressionTests, NonScalingStrokeIsExactUnderAnisotropicScale) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="120" height="60">
      <g transform="scale(2, 1)">
        <line x1="20" y1="5" x2="20" y2="55" stroke="black" stroke-width="10"
              vector-effect="non-scaling-stroke"/>
        <line x1="5" y1="40" x2="55" y2="40" stroke="black" stroke-width="10"
              vector-effect="non-scaling-stroke"/>
      </g>
    </svg>)svg");

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(document);
  ASSERT_FALSE(bitmap.empty());

  // Device row 30 crosses only the vertical stroke (device x = 40).
  EXPECT_MEASURED_EXTENT(CountOpaqueInRow(bitmap, 30), 10, 2, bitmap,
                         "non_scaling_stroke_anisotropic_scale",
                         "A vertical non-scaling stroke must keep its authored width under "
                         "scale(2, 1)");
  // Device column 100 crosses only the horizontal stroke (device y = 40).
  EXPECT_MEASURED_EXTENT(CountOpaqueInColumn(bitmap, 100), 10, 2, bitmap,
                         "non_scaling_stroke_anisotropic_scale",
                         "A horizontal non-scaling stroke must keep its authored width under "
                         "scale(2, 1)");
}

// The same contract through a non-uniform `viewBox` mapping: a 60x60 viewBox stretched to 120x60
// with `preserveAspectRatio="none"` scales x by 2 and y by 1, so the non-scaling strokes must
// still measure the authored 10px on both axes.
TEST_F(RendererRegressionTests, NonScalingStrokeIsExactUnderNonUniformViewBox) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="120" height="60" viewBox="0 0 60 60"
         preserveAspectRatio="none">
      <line x1="20" y1="5" x2="20" y2="55" stroke="black" stroke-width="10"
            vector-effect="non-scaling-stroke"/>
      <line x1="5" y1="40" x2="55" y2="40" stroke="black" stroke-width="10"
            vector-effect="non-scaling-stroke"/>
    </svg>)svg");

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(document);
  ASSERT_FALSE(bitmap.empty());

  EXPECT_MEASURED_EXTENT(CountOpaqueInRow(bitmap, 30), 10, 2, bitmap,
                         "non_scaling_stroke_non_uniform_viewbox",
                         "A vertical non-scaling stroke must keep its authored width under a "
                         "non-uniform viewBox");
  EXPECT_MEASURED_EXTENT(CountOpaqueInColumn(bitmap, 100), 10, 2, bitmap,
                         "non_scaling_stroke_non_uniform_viewbox",
                         "A horizontal non-scaling stroke must keep its authored width under a "
                         "non-uniform viewBox");
}

// Dash lengths are host-space CSS pixels for `non-scaling-stroke`, so an anisotropic CTM must not
// stretch them along the axis it scales. Under scale(2, 1) a horizontal dashed stroke would render
// each 10px dash as ~14px if the scalar compensation were still in effect.
TEST_F(RendererRegressionTests, NonScalingStrokeDashLengthIsExactUnderAnisotropicScale) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="160" height="40">
      <g transform="scale(2, 1)">
        <line x1="10" y1="20" x2="60" y2="20" stroke="black" stroke-width="4"
              stroke-dasharray="10 10" vector-effect="non-scaling-stroke"/>
      </g>
    </svg>)svg");

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(document);
  ASSERT_FALSE(bitmap.empty());

  // The line starts at device x = 20 and the first dash is authored at 10px.
  EXPECT_MEASURED_EXTENT(FirstOpaqueRunLengthInRow(bitmap, 20, 20), 10, 2, bitmap,
                         "non_scaling_stroke_dash_length",
                         "A non-scaling dashed stroke must keep its authored dash length under "
                         "scale(2, 1)");
}

// A `vector-effect: non-scaling-stroke` stroke under a non-similarity CTM is stroked from a
// centerline that the driver transforms into host space, so the element's own transform is baked
// into the geometry both backends memoize per shape entity. Their invalidation only watches
// `ComputedPathComponent`, which a transform-only DOM mutation never touches.
TEST_F(RendererRegressionTests, NonScalingStrokeTransformMutationInvalidatesHostSpaceStrokeCache) {
  const Vector2i canvasSize(64, 64);
  SVGDocument document = instantiateSubtree(NonScalingStrokeMarkup("scale(2, 1)"), {}, canvasSize);

  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
  ASSERT_NE(renderer, nullptr);
  renderer->draw(document);
  const RendererBitmap beforeMutation = renderer->takeSnapshot();
  ASSERT_FALSE(beforeMutation.empty());

  auto path = document.querySelector("#p");
  ASSERT_TRUE(path.has_value());
  path->setAttribute("transform", "scale(1, 2)");

  renderer->draw(document);
  const RendererBitmap afterMutation = renderer->takeSnapshot();
  ASSERT_FALSE(afterMutation.empty());

  SVGDocument freshDocument =
      instantiateSubtree(NonScalingStrokeMarkup("scale(1, 2)"), {}, canvasSize);
  const RendererBitmap fresh = RenderDocumentWithBackend(freshDocument, ActiveRendererBackend());
  ASSERT_FALSE(fresh.empty());

  // Guards against a vacuous pass: the mutation has to change the rendering for a stale
  // host-space conversion to be distinguishable from a correctly invalidated one.
  ExpectBitmapsDiffer(fresh, beforeMutation, "non_scaling_stroke_transform_mutation_control");
  ExpectBitmapsIdentical(afterMutation, fresh, "non_scaling_stroke_transform_mutation");
}

// The cull bounds for a `non-scaling-stroke` shape inflate the centerline box in the space the
// stroke is expanded in. A pattern-painted stroke is expanded in local space at
// `authored / sqrt(|det|)`, which under `scale(2, 1)` reaches `2 / sqrt(2)` = ~1.41x the authored
// half width along x. Inflating by the authored half width instead drops a stroke whose drawn
// pixels are inside the viewport.
//
// The control adds an off-canvas subpath whose own stroke never reaches the viewport but whose
// centerline widens the cull box enough to span it, so the only difference between the two
// documents is whether the culling decision fires. The comparison is a device extent rather than
// bitmap identity: the extra subpath perturbs pattern tiling and Geode's band layout by a pixel or
// two, which says nothing about culling. Device row 50 is where the slanted centerline is closest
// to the viewport, so the drawn stroke reaches roughly four columns there.
TEST_F(RendererRegressionTests, PatternNonScalingStrokeAtViewportEdgeIsNotCulled) {
  SVGDocument document = ParseSvg(PatternEdgeStrokeSvg(""));
  SVGDocument controlDocument = ParseSvg(PatternEdgeStrokeSvg("M -5 -40 L -4 -40 "));

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(document);
  const RendererBitmap control = RenderDocumentWithActiveBackend(controlDocument);
  ASSERT_FALSE(bitmap.empty());
  ASSERT_FALSE(control.empty());

  // Guards against a vacuous pass: the drawn stroke really does reach the left edge columns.
  const int controlRun = FirstOpaqueRunLengthInRow(control, 50, 0);
  ASSERT_THAT(controlRun, testing::Ge(3))
      << "the uncullable control must paint into the viewport; rendered bitmap: "
      << WriteBitmapToTestOutputs(control, "pattern_non_scaling_stroke_edge_cull_control");

  EXPECT_MEASURED_EXTENT(
      FirstOpaqueRunLengthInRow(bitmap, 50, 0), controlRun, 1, bitmap,
      "pattern_non_scaling_stroke_edge_cull",
      "A pattern-painted non-scaling stroke whose drawn pixels reach the viewport "
      "must not be culled");
}

// A miter join's outer tip sits `strokeWidth / (2 * sin(theta/2))` past the vertex, clamped by
// `stroke-miterlimit`. Here the legs meet at ~53.13 degrees, so the tip reaches 22.4px past the
// vertex while half the stroke width is 10px: a cull box inflated by the half width alone sits
// entirely to the right of the canvas while the tip is inside it. @see PatternEdgeStrokeSvg for
// the control.
TEST_F(RendererRegressionTests, NonScalingStrokeMiterTipInsideViewportIsNotCulled) {
  SVGDocument document = ParseSvg(MiterTipStrokeSvg(""));
  SVGDocument controlDocument = ParseSvg(MiterTipStrokeSvg("M -5 -40 L -4 -40 "));

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(document);
  const RendererBitmap control = RenderDocumentWithActiveBackend(controlDocument);
  ASSERT_FALSE(bitmap.empty());
  ASSERT_FALSE(control.empty());

  const int controlRun = CountOpaqueInRow(control, 30);
  ASSERT_THAT(controlRun, testing::Ge(3))
      << "the uncullable control must paint the miter tip; rendered bitmap: "
      << WriteBitmapToTestOutputs(control, "non_scaling_stroke_miter_tip_cull_control");

  EXPECT_MEASURED_EXTENT(CountOpaqueInRow(bitmap, 30), controlRun, 1, bitmap,
                         "non_scaling_stroke_miter_tip_cull",
                         "A sharp miter whose tip reaches the viewport must not be culled");
}

// A square cap extends the segment by half the stroke width, so its far corner sits
// sqrt(2) * halfStroke = 14.1px from the endpoint against a 10px half width. The centerline bounds
// start at device x = 40 and the half-width inflate reaches only x = 30, both outside the 28px
// canvas, while the cap corner reaches x = 25.9. @see
// NonScalingStrokeMiterTipInsideViewportIsNotCulled for the control construction.
TEST_F(RendererRegressionTests, NonScalingStrokeSquareCapInsideViewportIsNotCulled) {
  SVGDocument document = ParseSvg(SquareCapStrokeSvg(""));
  SVGDocument controlDocument = ParseSvg(SquareCapStrokeSvg("M -5 -40 L -4 -40 "));

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(document);
  const RendererBitmap control = RenderDocumentWithActiveBackend(controlDocument);
  ASSERT_FALSE(bitmap.empty());
  ASSERT_FALSE(control.empty());

  const int controlRun = CountOpaqueInColumn(control, 27);
  ASSERT_THAT(controlRun, testing::Ge(3))
      << "the uncullable control must paint the cap corner; rendered bitmap: "
      << WriteBitmapToTestOutputs(control, "non_scaling_stroke_square_cap_cull_control");

  EXPECT_MEASURED_EXTENT(CountOpaqueInColumn(bitmap, 27), controlRun, 1, bitmap,
                         "non_scaling_stroke_square_cap_cull",
                         "A square cap reaching into the viewport must not be culled");
}

// One shape entity is drawn twice in a single frame through two `<use>` copies under different
// anisotropic CTMs. Shadow instances share the shape's data entity, so both host-space geometry
// caches are keyed on that entity and must key on the producing transform too; without that the
// second copy is drawn with the first copy's geometry.
TEST_F(RendererRegressionTests, NonScalingStrokeSharedShapeUnderTwoTransformsInOneFrame) {
  SVGDocument document = ParseSvg(TwoInstanceStrokeSvg(/*useShadowTrees=*/true));
  SVGDocument expandedDocument = ParseSvg(TwoInstanceStrokeSvg(/*useShadowTrees=*/false));

  const RendererBitmap shared = RenderDocumentWithActiveBackend(document);
  const RendererBitmap expanded = RenderDocumentWithActiveBackend(expandedDocument);
  ASSERT_FALSE(shared.empty());
  ASSERT_FALSE(expanded.empty());

  ExpectVisibleBitmap(expanded, "non_scaling_stroke_two_instances_expected");
  ExpectBitmapsIdentical(shared, expanded, "non_scaling_stroke_two_instances");
}

// A gradient-painted host-space stroke keeps the gradient authored in the element's user space and
// remaps it onto the host-space outline, with `objectBoundingBox` units still resolving against the
// element's own box. The control bakes the transform into the geometry and carries the same
// gradient explicitly, which must produce the same pixels.
//
// The shape's local bounding box is exactly (0, 0)-(100, 100), so `objectBoundingBox` units and
// `userSpaceOnUse` coordinates scaled by 100 name the same coordinate system, and a rotation
// commutes with the uniform box mapping.
TEST_F(RendererRegressionTests, NonScalingStrokeGradientMatchesPreBakedGeometry) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="240" height="140">
      <defs>
        <linearGradient id="grad" gradientUnits="objectBoundingBox" gradientTransform="rotate(30)"
                        x1="0" y1="0" x2="1" y2="1">
          <stop offset="0" stop-color="red"/>
          <stop offset="1" stop-color="blue"/>
        </linearGradient>
      </defs>
      <g transform="scale(2, 1)">
        <path d="M 0 0 L 100 0 L 100 100 L 0 100 Z" fill="none" stroke="url(#grad)"
              stroke-width="16" vector-effect="non-scaling-stroke"/>
      </g>
    </svg>)svg");

  SVGDocument controlDocument = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="240" height="140">
      <defs>
        <linearGradient id="grad" gradientUnits="userSpaceOnUse"
                        gradientTransform="scale(2, 1) rotate(30)"
                        x1="0" y1="0" x2="100" y2="100">
          <stop offset="0" stop-color="red"/>
          <stop offset="1" stop-color="blue"/>
        </linearGradient>
      </defs>
      <path d="M 0 0 L 200 0 L 200 100 L 0 100 Z" fill="none" stroke="url(#grad)"
            stroke-width="16"/>
    </svg>)svg");

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(document);
  const RendererBitmap control = RenderDocumentWithActiveBackend(controlDocument);
  ASSERT_FALSE(bitmap.empty());
  ASSERT_FALSE(control.empty());

  ExpectVisibleBitmap(control, "non_scaling_stroke_gradient_control");
  ExpectBitmapsIdentical(bitmap, control, "non_scaling_stroke_gradient");
}

// `paint-order: stroke fill` draws the fill after the host-space stroke pass, which has to leave
// the renderer on the shape's own CTM. The control draws the same fill with the default paint
// order, where it precedes the stroke pass; only the fill is visible in both because the stroke is
// fully transparent.
TEST_F(RendererRegressionTests, NonScalingStrokePaintOrderKeepsFillPlacement) {
  SVGDocument document = ParseSvg(PaintOrderFillPlacementSvg("stroke fill"));
  SVGDocument controlDocument = ParseSvg(PaintOrderFillPlacementSvg("normal"));

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(document);
  const RendererBitmap control = RenderDocumentWithActiveBackend(controlDocument);
  ASSERT_FALSE(bitmap.empty());
  ASSERT_FALSE(control.empty());

  ExpectVisibleBitmap(control, "non_scaling_stroke_paint_order_control");
  ExpectBitmapsIdentical(bitmap, control, "non_scaling_stroke_paint_order");
}

// `pathLength` is authored against the element's own centerline, so the dash pattern it scales must
// not depend on whether the stroke happens to be drawn in local or host space. These two documents
// straddle the similarity threshold by one part in 5e8, which flips the branch; the rendered dash
// run has to be the same.
TEST_F(RendererRegressionTests, NonScalingStrokeDashPathLengthIsStableAcrossSimilarityBoundary) {
  SVGDocument similarity = ParseSvg(PathLengthDashSvg("0 0 100 50"));
  SVGDocument anisotropic = ParseSvg(PathLengthDashSvg("0 0 100 50.0000001"));

  const RendererBitmap similarityBitmap = RenderDocumentWithActiveBackend(similarity);
  const RendererBitmap anisotropicBitmap = RenderDocumentWithActiveBackend(anisotropic);
  ASSERT_FALSE(similarityBitmap.empty());
  ASSERT_FALSE(anisotropicBitmap.empty());

  // The authored 20-unit dash is held constant in host units, and `pathLength=100` against the
  // 50-unit local centerline scales it by 50 / 100, so each dash covers 10 host pixels. The
  // host-space branch reaches that number only because the dash array is resolved against the
  // local length before the geometry is mapped into host space.
  const int similarityRun = FirstOpaqueRunLengthInRow(similarityBitmap, 50, 0);
  EXPECT_MEASURED_EXTENT(similarityRun, 10, 2, similarityBitmap, "path_length_dash_similarity",
                         "pathLength must resolve the dash pattern against the local centerline");
  EXPECT_MEASURED_EXTENT(FirstOpaqueRunLengthInRow(anisotropicBitmap, 50, 0), similarityRun, 2,
                         anisotropicBitmap, "path_length_dash_anisotropic",
                         "a non-scaling dash run must not jump across the similarity threshold");
}

// The tiny-skia backend memoizes each shape's converted `tiny_skia::Path` on the shape's source
// entity, so a geometry change has to drop that entry before the next draw reads it. The caches
// live on the document, not on the renderer, so the control render has to come from a separately
// parsed document that has no cache entries at all - a second renderer over the same document
// would read the same (possibly stale) entry and agree with a wrong answer.
TEST_F(RendererRegressionTests, PathMutationInvalidatesTinySkiaConvertedPathCache) {
  SVGDocument document = instantiateSubtree(
      R"(<path id="p" d="M 0 0 L 4 0 L 4 4 Z" fill="black"/>)", {}, Vector2i(16, 16));

  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(RendererBackend::TinySkia);
  ASSERT_NE(renderer, nullptr);
  renderer->draw(document);
  const RendererBitmap beforeMutation = renderer->takeSnapshot();
  ASSERT_FALSE(beforeMutation.empty());

  auto path = document.querySelector("#p");
  ASSERT_TRUE(path.has_value());
  path->setAttribute("d", "M 0 0 L 16 0 L 16 16 Z");

  renderer->draw(document);
  const RendererBitmap afterMutation = renderer->takeSnapshot();
  ASSERT_FALSE(afterMutation.empty());
  // Guards against a vacuous pass: if the mutation were invisible, a stale cache would be
  // indistinguishable from a correctly invalidated one.
  ASSERT_NE(afterMutation.pixels, beforeMutation.pixels)
      << "the `d` mutation must change the rendering for this test to detect a stale conversion";

  SVGDocument freshDocument = instantiateSubtree(
      R"(<path id="p" d="M 0 0 L 16 0 L 16 16 Z" fill="black"/>)", {}, Vector2i(16, 16));
  const RendererBitmap fresh = RenderDocumentWithBackend(freshDocument, RendererBackend::TinySkia);
  ASSERT_FALSE(fresh.empty());
  ExpectBitmapsIdentical(afterMutation, fresh, "tiny_skia_path_cache_invalidation");
}

// Same contract for the premultiplied-image cache, which is keyed by the element that loaded the
// pixels: replacing the `href` drops the loaded image, and the cached conversion has to go with it.
TEST_F(RendererRegressionTests, ImageHrefChangeInvalidatesTinySkiaPremultipliedImageCache) {
  const std::string redMarkup =
      std::string(R"(<image id="i" x="0" y="0" width="16" height="16" href=")") +
      std::string(kRedImageDataUri) + R"(" />)";
  const std::string blueMarkup =
      std::string(R"(<image id="i" x="0" y="0" width="16" height="16" href=")") +
      std::string(kBlueImageDataUri) + R"(" />)";

  auto fragment = instantiateSubtreeElementAs<SVGImageElement>(redMarkup, {}, Vector2i(16, 16));

  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(RendererBackend::TinySkia);
  ASSERT_NE(renderer, nullptr);
  renderer->draw(fragment.document);
  const RendererBitmap beforeMutation = renderer->takeSnapshot();
  ASSERT_FALSE(beforeMutation.empty());

  fragment->setHref(RcString(kBlueImageDataUri));

  renderer->draw(fragment.document);
  const RendererBitmap afterMutation = renderer->takeSnapshot();
  ASSERT_FALSE(afterMutation.empty());
  ASSERT_NE(afterMutation.pixels, beforeMutation.pixels)
      << "the `href` mutation must change the rendering for this test to detect a stale conversion";

  auto freshFragment =
      instantiateSubtreeElementAs<SVGImageElement>(blueMarkup, {}, Vector2i(16, 16));
  const RendererBitmap fresh =
      RenderDocumentWithBackend(freshFragment.document, RendererBackend::TinySkia);
  ASSERT_FALSE(fresh.empty());
  ExpectBitmapsIdentical(afterMutation, fresh, "tiny_skia_image_cache_invalidation");
}

// Per the SVG 2 object-bounding-box definition, a container's box is the union of its
// children's boxes, and text contributes the union of its glyph cells: advance width by the
// font's full ascent and descent. `visibility: hidden` suppresses painting only, so a hidden text
// child still contributes.
TEST_F(RendererRegressionTests, GroupObjectBoundingBoxUnionsTextChildren) {
  SVGDocument document = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200" font-family="Noto Sans" font-size="40">
      <g id="group">
        <text id="hidden" x="50" y="105" font-size="50" visibility="hidden">Text</text>
        <text id="shown" x="60" y="100">Text</text>
      </g>
    </svg>
  )",
                                            {}, Vector2i(500, 500));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  // Rendering prepares the text layout that the bounding box is derived from.
  ASSERT_THAT(RenderDocumentWithBackend(document, RendererBackend::TinySkia).empty(),
              testing::IsFalse());

  auto group = document.querySelector("#group");
  auto hidden = document.querySelector("#hidden");
  auto shown = document.querySelector("#shown");
  ASSERT_THAT(group.has_value(), testing::IsTrue());
  ASSERT_THAT(hidden.has_value(), testing::IsTrue());
  ASSERT_THAT(shown.has_value(), testing::IsTrue());

  const Box2d hiddenBox = hidden->cast<SVGTextElement>().objectBoundingBox();
  const Box2d shownBox = shown->cast<SVGTextElement>().objectBoundingBox();
  ASSERT_THAT(hiddenBox.isEmpty(), testing::IsFalse())
      << "a `visibility: hidden` text element still has an object bounding box";
  ASSERT_THAT(shownBox.isEmpty(), testing::IsFalse());
  const Box2d expected = Box2d::Union(hiddenBox, shownBox);

  const std::optional<Box2d> actual =
      components::ShapeSystem().getShapeBounds(group->entityHandle());
  ASSERT_THAT(actual.has_value(), testing::IsTrue())
      << "a group whose only children are <text> must still report an object bounding box";
  EXPECT_THAT(*actual, BoxEq(Vector2Near(expected.topLeft.x, expected.topLeft.y),
                             Vector2Near(expected.bottomRight.x, expected.bottomRight.y)));
}

// `display: none` removes an element and its whole subtree from the rendering tree, so nothing
// inside it contributes to an ancestor's object bounding box. `display` does not inherit, so the
// `<text>` and `<rect>` below still report boxes of their own when asked directly; it is the
// hidden ancestor that keeps them out of the container's box.
TEST_F(RendererRegressionTests, GroupObjectBoundingBoxExcludesDisplayNoneSubtrees) {
  SVGDocument document = instantiateSubtree(R"(
    <svg viewBox="0 0 400 400" font-family="Noto Sans" font-size="40">
      <g id="group">
        <g display="none">
          <text id="hiddenText" x="250" y="300">Text</text>
          <rect id="hiddenRect" x="300" y="330" width="40" height="40"/>
        </g>
        <g>
          <text id="shownText" x="20" y="60">Text</text>
        </g>
      </g>
    </svg>
  )",
                                            {}, Vector2i(500, 500));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  // Rendering prepares the text layout that the bounding box is derived from.
  ASSERT_THAT(RenderDocumentWithBackend(document, RendererBackend::TinySkia).empty(),
              testing::IsFalse());

  auto group = document.querySelector("#group");
  auto hiddenText = document.querySelector("#hiddenText");
  auto hiddenRect = document.querySelector("#hiddenRect");
  auto shownText = document.querySelector("#shownText");
  ASSERT_THAT(group, testing::Ne(std::nullopt));
  ASSERT_THAT(hiddenText, testing::Ne(std::nullopt));
  ASSERT_THAT(hiddenRect, testing::Ne(std::nullopt));
  ASSERT_THAT(shownText, testing::Ne(std::nullopt));

  // The visible text inside a nested group is the whole of the expected box, which also proves the
  // traversal is not over-pruned into skipping visible nested subtrees.
  const Box2d expected = shownText->cast<SVGTextElement>().objectBoundingBox();
  ASSERT_THAT(expected.isEmpty(), testing::IsFalse());

  const Box2d hiddenTextBox = hiddenText->cast<SVGTextElement>().objectBoundingBox();
  const std::optional<Box2d> hiddenRectBox =
      components::ShapeSystem().getShapeBounds(hiddenRect->entityHandle());
  ASSERT_THAT(hiddenTextBox.isEmpty(), testing::IsFalse()) << "hidden text box: " << hiddenTextBox;
  ASSERT_THAT(hiddenRectBox, testing::Ne(std::nullopt));
  // Both hidden boxes must lie outside the expected box, otherwise including them would not be
  // observable and this test could not fail.
  ASSERT_THAT(hiddenTextBox.topLeft.x, testing::Gt(expected.bottomRight.x));
  ASSERT_THAT(hiddenRectBox->topLeft.x, testing::Gt(expected.bottomRight.x));

  const std::optional<Box2d> actual =
      components::ShapeSystem().getShapeBounds(group->entityHandle());
  ASSERT_THAT(actual.has_value(), testing::IsTrue());
  EXPECT_THAT(*actual, BoxEq(Vector2Near(expected.topLeft.x, expected.topLeft.y),
                             Vector2Near(expected.bottomRight.x, expected.bottomRight.y)));
}

/// A transformed, clipped text render and the boxes its text element reports.
struct ClippedTextRender {
  RendererBitmap bitmap;  //!< The rendered 200x200 canvas.
  Box2d objectBox;        //!< The text's object bounding box, in its own user space.
  Box2d inkBox;           //!< The text's glyph ink extents, in its own user space.
};

/// Renders "Hog" in 48px Noto Sans, rotated and translated by its own `transform`, under the
/// `#clip` clip path that \p clipPath defines.
ClippedTextRender RenderTransformedClippedText(std::string_view clipPath) {
  SVGDocument document = instantiateSubtree(
      std::string(clipPath) +
          R"svg(<text id="text" font-family="Noto Sans" font-size="48" fill="green"
                      clip-path="url(#clip)" transform="translate(40 30) rotate(30)">Hog</text>)svg",
      parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  ClippedTextRender result;
  // Rendering prepares the text layout that the boxes are derived from. The software renderer runs
  // in every variant, so both text tiers draw this case.
  result.bitmap = RenderDocumentWithBackend(document, RendererBackend::TinySkia);
  const auto text = document.querySelector("#text");
  EXPECT_THAT(text, testing::Ne(std::nullopt));
  if (text) {
    result.objectBox = text->cast<SVGTextElement>().objectBoundingBox();
    result.inkBox = text->cast<SVGTextElement>().inkBoundingBox();
  }
  return result;
}

/// The `#clip` userSpaceOnUse clip path whose rectangle covers the middle 60% of \p box, the
/// placement an objectBoundingBox rectangle at 0.2 with size 0.6 resolves to on that box.
std::string UserSpaceClipOnMiddleOf(const Box2d& box) {
  std::ostringstream clipPath;
  clipPath << std::setprecision(17)
           << R"svg(<clipPath id="clip" clipPathUnits="userSpaceOnUse"><rect x=")svg"
           << box.topLeft.x + 0.2 * box.width() << R"svg(" y=")svg"
           << box.topLeft.y + 0.2 * box.height() << R"svg(" width=")svg" << 0.6 * box.width()
           << R"svg(" height=")svg" << 0.6 * box.height() << R"svg("/></clipPath>)svg";
  return clipPath.str();
}

/// Counts the pixels where \p actual differs from \p expected under the canonical identity
/// comparison, without reporting the difference as a failure. Returns -1 when the two bitmaps
/// cannot be compared, for example because their sizes differ.
int IdentityMismatchCount(const RendererBitmap& actual, const RendererBitmap& expected,
                          std::string_view label) {
  int mismatchedPixels = -1;
  testing::TestPartResultArray differences;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &differences);
    editor::tests::CompareBitmapToBitmap(
        actual, expected, label, editor::tests::PixelmatchIdentityParams(), &mismatchedPixels);
  }
  return mismatchedPixels;
}

// An objectBoundingBox clip on text with a `transform` maps the unit square onto the text's
// object bounding box in the text's own user space, which the transform then places on the
// canvas. For text that box is the union of the glyph cells: each glyph's advance by the font's
// ascent and descent, not its ink. The same rectangle in userSpaceOnUse units must clip
// identically, and the rectangle placed on the ink extents must not.
TEST_F(RendererRegressionTests, ObjectBoundingBoxClipOnTransformedTextUsesLocalGlyphCells) {
  const ClippedTextRender objectUnits = RenderTransformedClippedText(
      R"svg(<clipPath id="clip" clipPathUnits="objectBoundingBox">
              <rect x="0.2" y="0.2" width="0.6" height="0.6"/></clipPath>)svg");
  AssertVisibleFixture(objectUnits.bitmap, "obb_clip_on_transformed_text_visible");

  // Noto Sans Regular has a 1000-unit em, ascent 1069 and descent -293. The text sits at its
  // local origin, so its glyph cells span y from -1.069 to 0.293 em at 48px.
  EXPECT_THAT(objectUnits.objectBox.topLeft, Vector2Near(0.0, -1.069 * 48.0));
  EXPECT_THAT(objectUnits.objectBox.bottomRight.y, testing::DoubleNear(0.293 * 48.0, 0.01));
  // The ink control is only meaningful if the two boxes differ.
  ASSERT_THAT(objectUnits.inkBox.topLeft.y, testing::Gt(objectUnits.objectBox.topLeft.y + 1.0));

  const ClippedTextRender cellUserSpace =
      RenderTransformedClippedText(UserSpaceClipOnMiddleOf(objectUnits.objectBox));
  editor::tests::CompareBitmapToBitmap(objectUnits.bitmap, cellUserSpace.bitmap,
                                       "obb_clip_matches_glyph_cell_user_space_clip",
                                       editor::tests::PixelmatchIdentityParams());

  const ClippedTextRender inkUserSpace =
      RenderTransformedClippedText(UserSpaceClipOnMiddleOf(objectUnits.inkBox));
  EXPECT_THAT(
      IdentityMismatchCount(objectUnits.bitmap, inkUserSpace.bitmap, "obb_clip_versus_ink_clip"),
      testing::Gt(0))
      << "a clip on the ink extents must render differently";
}

/// Renders an independently authored text paint scene with a configurable gradient mapping.
ClippedTextRender RenderTextRadialPaint(std::string_view gradientAttributes,
                                        std::string_view paintAttributes) {
  SVGDocument document = instantiateSubtree(
      std::string(R"svg(<radialGradient id="paint" )svg") + std::string(gradientAttributes) +
          R"svg(><stop stop-color="white"/><stop offset="1" stop-color="black"/>
                </radialGradient><text id="text" x="24" y="150" font-family="Noto Sans"
                font-size="125" transform="translate(8 4) scale(0.6 0.7)" )svg" +
          std::string(paintAttributes) +
          R"svg(>H<tspan fill-opacity="0.6" stroke-opacity="0.6">og</tspan></text>)svg",
      parser::SVGParser::Options(), Vector2i(200, 160));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  ClippedTextRender result;
  result.bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  const auto text = document.querySelector("#text");
  EXPECT_THAT(text, testing::Ne(std::nullopt));
  if (text) {
    result.objectBox = text->cast<SVGTextElement>().objectBoundingBox();
    result.inkBox = text->cast<SVGTextElement>().inkBoundingBox();
  }
  return result;
}

/// Maps a unit radial gradient onto a known rectangle in the text's local user space.
std::string UserSpaceRadialOn(const Box2d& box) {
  std::ostringstream attributes;
  attributes << std::setprecision(17)
             << R"svg(gradientUnits="userSpaceOnUse" cx="0.35" cy="0.65" r="0.55" fx="0.25" fy="0.5"
                      gradientTransform="matrix()svg"
             << box.width() << " 0 0 " << box.height() << " " << box.topLeft.x << " "
             << box.topLeft.y << R"svg()")svg";
  return attributes.str();
}

// SVG 2 requires full glyph cells for text object bounds, including stroke paint servers.
// https://www.w3.org/TR/SVG2/coords.html#BoundingBoxes
TEST_F(RendererRegressionTests, TextRadialFillAndStrokeUseGlyphCellsRatherThanInkBounds) {
  for (const std::string_view paint :
       {R"svg(fill="url(#paint)" stroke="none")svg",
        R"svg(fill="none" stroke="url(#paint)" stroke-width="2")svg",
        R"svg(fill="none" stroke="url(#paint)" stroke-width="7")svg"}) {
    SCOPED_TRACE(paint);
    const ClippedTextRender objectUnits =
        RenderTextRadialPaint(R"svg(cx="0.35" cy="0.65" r="0.55" fx="0.25" fy="0.5")svg", paint);
    ASSERT_THAT(objectUnits.bitmap.empty(), testing::IsFalse());
    ASSERT_THAT(objectUnits.inkBox.height(), testing::Lt(objectUnits.objectBox.height() - 1.0));

    // At 125px the 1000-unit font's advances and ascent/descent are binary-exact, including
    // full-text shaping's 1/64px positioning: H=741, o=605, g=615; ascent=1069, descent=-293.
    const Box2d expectedCells = Box2d::FromXYWH(24.0, 16.375, 245.125, 170.25);
    EXPECT_THAT(objectUnits.objectBox, BoxEq(expectedCells.topLeft, expectedCells.bottomRight));
    const ClippedTextRender cellUnits =
        RenderTextRadialPaint(UserSpaceRadialOn(expectedCells), paint);
    editor::tests::CompareBitmapToBitmap(objectUnits.bitmap, cellUnits.bitmap,
                                         "text_radial_matches_glyph_cell_mapping",
                                         editor::tests::PixelmatchIdentityParams());
    const ClippedTextRender inkUnits =
        RenderTextRadialPaint(UserSpaceRadialOn(objectUnits.inkBox), paint);
    const ClippedTextRender expandedUnits =
        RenderTextRadialPaint(UserSpaceRadialOn(expectedCells.inflatedBy(3.5)), paint);
    RendererBitmap transparent = objectUnits.bitmap;
    std::fill(transparent.pixels.begin(), transparent.pixels.end(), 0);
    const std::array<std::pair<const RendererBitmap*, std::string_view>, 3> negativeControls = {{
        {&transparent, "text_radial_visible"},
        {&inkUnits.bitmap, "text_radial_ink_mapping"},
        {&expandedUnits.bitmap, "text_radial_expanded_mapping"},
    }};
    for (const auto& [control, label] : negativeControls) {
      SCOPED_TRACE(label);
      int mismatchCount = -1;
      testing::TestPartResultArray differences;
      {
        testing::ScopedFakeTestPartResultReporter capture(
            testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &differences);
        editor::tests::CompareBitmapToBitmap(objectUnits.bitmap, *control, label,
                                             editor::tests::PixelmatchIdentityParams(),
                                             &mismatchCount);
      }
      EXPECT_THAT(mismatchCount, testing::Gt(0));
      EXPECT_THAT(differences.size(), testing::Eq(1));
    }
  }
}

// SVG 2 applies `clip-path`, `mask`, and `filter` to text content elements, so a `tspan` that
// covers all of its text element's content must render exactly as the same effect on the text
// element. Both forms resolve objectBoundingBox effect regions through the same glyph-cell box, so
// the two renders are pixel-identical and neither needs a golden image.
TEST_F(RendererRegressionTests, EffectOnFullCoverageTspanMatchesEffectOnTextElement) {
  struct Effect {
    const char* name;
    const char* defs;
    const char* attribute;
  };
  const Effect kEffects[] = {
      {"clip_path",
       R"svg(<clipPath id="e"><rect x="0" y="0" width="200" height="80"/></clipPath>)svg",
       R"svg(clip-path="url(#e)")svg"},
      {"mask",
       R"svg(<mask id="e"><rect x="20" y="20" width="160" height="160" fill="gray"/></mask>)svg",
       R"svg(mask="url(#e)")svg"},
      {"filter", R"svg(<filter id="e"><feGaussianBlur stdDeviation="3"/></filter>)svg",
       R"svg(filter="url(#e)")svg"},
  };

  for (const Effect& effect : kEffects) {
    SCOPED_TRACE(effect.name);

    const std::string prefix =
        std::string(effect.defs) + R"svg(<g font-family="Noto Sans" font-size="64">)svg";
    const std::string onSpanMarkup = prefix + R"svg(<text x="33" y="100"><tspan )svg" +
                                     effect.attribute + R"svg(>Text</tspan></text></g>)svg";
    const std::string onTextMarkup =
        prefix + R"svg(<text x="33" y="100" )svg" + effect.attribute + R"svg(>Text</text></g>)svg";
    const std::string plainMarkup = prefix + R"svg(<text x="33" y="100">Text</text></g>)svg";

    SVGDocument onSpan = instantiateSubtree(onSpanMarkup, {}, Vector2i(200, 200));
    SVGDocument onText = instantiateSubtree(onTextMarkup, {}, Vector2i(200, 200));
    SVGDocument plain = instantiateSubtree(plainMarkup, {}, Vector2i(200, 200));
    RegisterFontsFromDirectoryForTesting(onSpan, ResvgResourceRoot() / "fonts");
    RegisterFontsFromDirectoryForTesting(onText, ResvgResourceRoot() / "fonts");
    RegisterFontsFromDirectoryForTesting(plain, ResvgResourceRoot() / "fonts");

    const RendererBitmap actual = RenderDocumentWithBackend(onSpan, ActiveRendererBackend());
    const RendererBitmap expected = RenderDocumentWithBackend(onText, ActiveRendererBackend());
    const RendererBitmap unaffected = RenderDocumentWithBackend(plain, ActiveRendererBackend());
    ASSERT_THAT(actual.empty(), testing::IsFalse());
    ASSERT_THAT(expected.empty(), testing::IsFalse());
    ExpectVisibleBitmap(unaffected, std::string("plain_text_visible_") + effect.name);
    ExpectBitmapsDiffer(expected, unaffected, std::string("effect_on_text_changes_") + effect.name);
    ExpectBitmapsIdentical(actual, expected, std::string("effect_on_tspan_") + effect.name);
  }
}

// `visibility` is inherited and a descendant may set it back to `visible`, so a visible span
// inside a `visibility: hidden` `<text>` still paints. The text element renders as a unit through
// one rendering instance, and its draw already filters glyphs per span, so the instance has to
// survive the element's own hidden style for that filter to have anything to run on.
TEST_F(RendererRegressionTests, VisibleSpanInsideHiddenTextRootStillPaints) {
  const std::string kPrefix = R"svg(<g font-family="Noto Sans" font-size="40">)svg";
  const std::string kSuffix = R"svg(</g>)svg";
  const std::string kHiddenRoot =
      R"svg(<text x="20" y="60" visibility="hidden"><tspan visibility="visible">Text</tspan>)svg"
      R"svg(</text>)svg";
  const std::string kVisibleRoot =
      R"svg(<text x="20" y="60"><tspan visibility="visible">Text</tspan></text>)svg";
  const std::string kNoOverride =
      R"svg(<text x="20" y="60" visibility="hidden"><tspan>Text</tspan></text>)svg";

  SVGDocument hiddenRoot =
      instantiateSubtree(kPrefix + kHiddenRoot + kSuffix, {}, Vector2i(200, 200));
  SVGDocument visibleRoot =
      instantiateSubtree(kPrefix + kVisibleRoot + kSuffix, {}, Vector2i(200, 200));
  SVGDocument noOverride =
      instantiateSubtree(kPrefix + kNoOverride + kSuffix, {}, Vector2i(200, 200));
  SVGDocument noText = instantiateSubtree(kPrefix + kSuffix, {}, Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(hiddenRoot, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(visibleRoot, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(noOverride, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(noText, ResvgResourceRoot() / "fonts");

  const RendererBitmap actual = RenderDocumentWithBackend(hiddenRoot, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(visibleRoot, ActiveRendererBackend());
  const RendererBitmap inherited = RenderDocumentWithBackend(noOverride, ActiveRendererBackend());
  const RendererBitmap blank = RenderDocumentWithBackend(noText, ActiveRendererBackend());
  ASSERT_THAT(actual.empty(), testing::IsFalse()) << "the hidden-root document rendered nothing";
  ASSERT_THAT(expected.empty(), testing::IsFalse()) << "the visible-root document rendered nothing";

  // The span paints at all, so the comparison below cannot hold with nothing painted on either
  // side.
  ExpectVisibleBitmap(expected, "visible_span_inside_visible_text_root");
  ExpectBitmapsIdentical(actual, expected, "visible_span_inside_hidden_text_root");
  // A span that inherits the hidden root's visibility still paints nothing, so the fix is a filter
  // on the instance's spans rather than the removal of the visibility gate.
  ExpectBitmapsIdentical(inherited, blank, "hidden_text_root_without_visible_span");
}

// `visibility` is inherited, and a descendant may set it back to `visible`, so a visible span
// nested inside a `visibility: hidden` span still paints. A span that declares `clip-path`, `mask`
// or `filter` is painted by its own rendering instance, and the visible descendant's glyphs belong
// to that instance, so suppressing the instance from the hidden span's own style would drop them.
// A full-coverage clip path changes nothing it is applied to, which makes the render with the
// effect comparable to the same markup without it.
TEST_F(RendererRegressionTests, VisibleSpanInsideHiddenEffectSpanStillPaints) {
  const std::string kPrefix =
      R"svg(<clipPath id="c"><rect x="0" y="0" width="200" height="200"/></clipPath>)svg"
      R"svg(<g font-family="Noto Sans" font-size="40">)svg";
  const std::string kSuffix = R"svg(</g>)svg";
  const std::string kVisibleInsideHidden =
      R"svg(<text x="20" y="60"><tspan visibility="hidden" clip-path="url(#c)">)svg"
      R"svg(<tspan visibility="visible">Text</tspan></tspan></text>)svg";
  const std::string kVisibleInsideHiddenNoEffect =
      R"svg(<text x="20" y="60"><tspan visibility="hidden">)svg"
      R"svg(<tspan visibility="visible">Text</tspan></tspan></text>)svg";
  const std::string kAllHidden =
      R"svg(<text x="20" y="60"><tspan visibility="hidden" clip-path="url(#c)">Text</tspan>)svg"
      R"svg(</text>)svg";

  SVGDocument withEffect =
      instantiateSubtree(kPrefix + kVisibleInsideHidden + kSuffix, {}, Vector2i(200, 200));
  SVGDocument withoutEffect =
      instantiateSubtree(kPrefix + kVisibleInsideHiddenNoEffect + kSuffix, {}, Vector2i(200, 200));
  SVGDocument allHidden =
      instantiateSubtree(kPrefix + kAllHidden + kSuffix, {}, Vector2i(200, 200));
  SVGDocument noText = instantiateSubtree(kPrefix + kSuffix, {}, Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(withEffect, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(withoutEffect, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(allHidden, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(noText, ResvgResourceRoot() / "fonts");

  const RendererBitmap actual = RenderDocumentWithBackend(withEffect, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(withoutEffect, ActiveRendererBackend());
  const RendererBitmap hiddenOnly = RenderDocumentWithBackend(allHidden, ActiveRendererBackend());
  const RendererBitmap blank = RenderDocumentWithBackend(noText, ActiveRendererBackend());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  ASSERT_THAT(expected.empty(), testing::IsFalse());

  // The override has to be observable without the effect, otherwise the comparison below would
  // hold with nothing painted on either side.
  ExpectVisibleBitmap(expected, "visible_span_inside_hidden_span_no_effect");
  ExpectBitmapsIdentical(actual, expected, "visible_span_inside_hidden_effect_span");
  // A hidden span with no visible descendant still paints nothing, so the fix is a filter on the
  // effect instance's spans rather than the removal of the visibility gate.
  ExpectBitmapsIdentical(hiddenOnly, blank, "hidden_effect_span_without_visible_descendant");
}

// A `<use>` copy renders the referenced text through the light tree's laid-out spans, but the
// per-span instances that carry `clip-path`, `mask`, and `filter` exist only in the light tree.
// The copy must still paint every span; it does so without those effects, which is what it did
// before spans could own an effect at all. Pinning that as an equivalence keeps a later change
// deliberate: once a copy instantiates its own span instances, this comparison must be updated.
//
// The clip rect covers the referenced text where it renders in place and excludes the copy, so
// the referenced text is identical in both documents and only the copy can differ.
TEST_F(RendererRegressionTests, UseCopyPaintsEveryTextSpanWithoutSpanEffects) {
  const std::string kPrefix =
      R"svg(<clipPath id="c"><rect x="0" y="0" width="200" height="120"/></clipPath>)svg"
      R"svg(<g font-family="Noto Sans" font-size="40"><text id="t" x="20" y="60">)svg";
  const std::string kSuffix = R"svg(</text></g>)svg";
  const std::string kUse = R"svg(<use href="#t" y="100"/>)svg";
  const std::string kSpanWithEffect = R"svg(<tspan clip-path="url(#c)">Text</tspan>)svg";
  const std::string kSpanWithoutEffect = R"svg(<tspan>Text</tspan>)svg";

  SVGDocument withEffect =
      instantiateSubtree(kPrefix + kSpanWithEffect + kSuffix + kUse, {}, Vector2i(200, 200));
  SVGDocument withoutEffect =
      instantiateSubtree(kPrefix + kSpanWithoutEffect + kSuffix + kUse, {}, Vector2i(200, 200));
  SVGDocument withoutUse =
      instantiateSubtree(kPrefix + kSpanWithEffect + kSuffix, {}, Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(withEffect, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(withoutEffect, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(withoutUse, ResvgResourceRoot() / "fonts");

  const RendererBitmap actual = RenderDocumentWithBackend(withEffect, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(withoutEffect, ActiveRendererBackend());
  const RendererBitmap noCopy = RenderDocumentWithBackend(withoutUse, ActiveRendererBackend());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  ExpectBitmapsDiffer(actual, noCopy, "use_copy_of_effect_span_adds_ink");
  ExpectBitmapsIdentical(actual, expected, "use_copy_paints_span_without_effect");
}

// `<a>` carries the text components unconditionally so it can act as a text content element inside
// text, so an objectBoundingBox effect on an `<a>` that groups ordinary graphics must resolve its
// region from the children's shapes rather than reaching the text engine, which requires a text
// root. Outside text `<a>` is an ordinary group, so each form must render exactly as `<g>` does.
TEST_F(RendererRegressionTests, ObjectBoundingBoxEffectOnAnchorGroupingShapes) {
  struct Effect {
    const char* name;
    const char* defs;
    const char* attribute;
    /// False for an effect a container element does not apply yet, where comparing against the
    /// same document without the effect would prove nothing.
    bool observableOnAContainer;
  };
  const Effect kEffects[] = {
      {"clip_path", R"svg(<clipPath id="e"><circle cx="90" cy="80" r="40"/></clipPath>)svg",
       R"svg(clip-path="url(#e)")svg", true},
      // A `mask` on a container element is dropped. That predates this behavior and is unrelated
      // to it: reverting the bounding box source leaves the same result, and `<g>` in place of
      // `<a>` renders identically, so only the equivalence below is asserted for it.
      {"mask",
       R"svg(<mask id="e"><rect x="0" y="0" width="90" height="200" fill="white"/></mask>)svg",
       R"svg(mask="url(#e)")svg", false},
      {"filter", R"svg(<filter id="e"><feGaussianBlur stdDeviation="3"/></filter>)svg",
       R"svg(filter="url(#e)")svg", true},
  };

  for (const Effect& effect : kEffects) {
    SCOPED_TRACE(effect.name);

    const std::string rect = R"svg(<rect x="33" y="40" width="120" height="80"/>)svg";
    const std::string onAnchor =
        std::string(effect.defs) + "<a " + effect.attribute + ">" + rect + "</a>";
    const std::string onGroup =
        std::string(effect.defs) + "<g " + effect.attribute + ">" + rect + "</g>";
    const std::string plainMarkup = std::string(effect.defs) + rect;

    SVGDocument anchor = instantiateSubtree(onAnchor, {}, Vector2i(200, 200));
    SVGDocument group = instantiateSubtree(onGroup, {}, Vector2i(200, 200));
    SVGDocument plain = instantiateSubtree(plainMarkup, {}, Vector2i(200, 200));

    const RendererBitmap actual = RenderDocumentWithBackend(anchor, ActiveRendererBackend());
    const RendererBitmap expected = RenderDocumentWithBackend(group, ActiveRendererBackend());
    const RendererBitmap unaffected = RenderDocumentWithBackend(plain, ActiveRendererBackend());
    ASSERT_THAT(actual.empty(), testing::IsFalse());
    ASSERT_THAT(expected.empty(), testing::IsFalse());
    if (effect.observableOnAContainer) {
      ExpectBitmapsDiffer(expected, unaffected,
                          std::string("anchor_effect_changes_") + effect.name);
    }
    ExpectBitmapsIdentical(actual, expected, std::string("anchor_effect_") + effect.name);
  }
}

// A span that owns an effect paints after the spans the text root still paints, rather than in
// document order. That is a known limitation of giving a span its own rendering instance, and this
// pins it so a change to it is deliberate.
//
// The first span's filter floods a region wide enough to reach over the first glyph of the later
// span, and only that glyph. Sampling inside its stem discriminates the two orders: the flood wins
// there only because the span that owns it paints last. The later span's second glyph sits outside
// the flood region and stays its own color, which proves the sampled pixel is glyph ink the flood
// covered rather than a gap between the spans.
TEST_F(RendererRegressionTests, EffectSpanPaintsAfterTheTextRootsRemainingSpans) {
  const std::string markup =
      R"svg(<filter id="e" x="-5%" y="-5%" width="160%" height="110%">)svg"
      R"svg(<feFlood flood-color="blue"/></filter>)svg"
      R"svg(<g font-family="Noto Sans" font-size="64"><text x="20" y="100">)svg"
      R"svg(<tspan filter="url(#e)">AA</tspan><tspan fill="red">BB</tspan>)svg"
      R"svg(</text></g>)svg";
  SVGDocument document = instantiateSubtree(markup, {}, Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  const RendererBitmap bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());
  ASSERT_THAT(bitmap.empty(), testing::IsFalse());
  ASSERT_THAT(bitmap.dimensions, testing::Eq(Vector2i(200, 200)));

  // Noto Sans at 64 px: the filtered span's glyph cells run x 20 to 101.8, so a 160% region ends
  // at x 146.8. The later span's glyphs ink x 108.0 to 139.9 and x 149.6 to 181.5, putting the
  // first inside the flood and the second outside it.
  EXPECT_THAT(PixelAt(bitmap, 111, 75), test::RgbaEq(0, 0, 255, 255))
      << "the span that owns the filter must paint after the text root's remaining spans";
  EXPECT_THAT(PixelAt(bitmap, 152, 75), test::RgbaEq(255, 0, 0, 255))
      << "the sampled glyph must be ink the flood covered, not a gap between the spans";
}

/// Copy the \p size pixel window at \p origin out of \p source.
RendererBitmap CropBitmap(const RendererBitmap& source, Vector2i origin, Vector2i size) {
  RendererBitmap result;
  if (origin.x < 0 || origin.y < 0 || origin.x + size.x > source.dimensions.x ||
      origin.y + size.y > source.dimensions.y) {
    ADD_FAILURE() << "Crop window lies outside the source bitmap";
    return result;
  }
  result.dimensions = size;
  result.rowBytes = static_cast<std::size_t>(size.x) * 4u;
  result.alphaType = source.alphaType;
  result.pixels.resize(result.rowBytes * static_cast<std::size_t>(size.y));
  for (int y = 0; y < size.y; ++y) {
    const auto sourceRow = source.pixels.begin() +
                           static_cast<std::ptrdiff_t>((origin.y + y) * source.rowBytes +
                                                       static_cast<std::size_t>(origin.x) * 4u);
    std::copy_n(sourceRow, result.rowBytes,
                result.pixels.begin() + static_cast<std::ptrdiff_t>(y * result.rowBytes));
  }
  return result;
}

/// A filter that reads input pixels away from each output position, so pixels near a canvas edge
/// depend on filtered content that lies beyond the canvas. Each edge has its own primitives, so a
/// primitive that shifts content pulls it in from beyond that edge.
struct SpreadingFilterCase {
  std::string_view name;              ///< Test name suffix.
  std::string_view topLeft;           ///< Primitives for content past the top-left edges.
  std::string_view bottomRight;       ///< Primitives for content past the bottom-right edges.
  std::string_view filterAttributes;  ///< Extra attributes on the filter element.
};

/// Which canvas edges the filtered rectangle runs past.
enum class OffCanvasEdges { TopLeft, BottomRight };

using FilterInputMarginParam = std::tuple<SpreadingFilterCase, OffCanvasEdges>;

class FilterInputMarginTest : public testing::TestWithParam<FilterInputMarginParam> {};

/// Renders a filtered lime square through a filter whose region extends well past the canvas.
/// \p shift translates the whole scene, so a larger canvas can show the same scene with the
/// off-canvas content in view.
RendererBitmap RenderSpreadingFilter(const SpreadingFilterCase& filter, OffCanvasEdges edges,
                                     Vector2i canvasSize, int shift) {
  const bool topLeft = edges == OffCanvasEdges::TopLeft;
  const std::string_view rect = topLeft ? R"svg(x="-100" y="-100" width="140" height="140")svg"
                                        : R"svg(x="24" y="24" width="140" height="140")svg";
  const std::string markup =
      R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-200" y="-200" width="464" height="464" )svg" +
      std::string(filter.filterAttributes) + ">" +
      std::string(topLeft ? filter.topLeft : filter.bottomRight) + R"svg(</filter>
    <g transform="translate()svg" +
      std::to_string(shift) + " " + std::to_string(shift) +
      R"svg()"><g filter="url(#f)"><rect )svg" + std::string(rect) +
      R"svg( fill="lime"/></g></g>)svg";
  SVGDocument document = instantiateSubtree(markup, {}, canvasSize);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// Renders \p render at 64x64 and, as the oracle, on a canvas with 64 pixels of room on every side
/// cropped back to the original canvas; every reach in these scenes is far smaller than that room.
template <typename Render>
void ExpectEdgePixelsMatchRoomyCanvas(const Render& render, std::string_view label) {
  const RendererBitmap actual = render(Vector2i(64, 64), /*shift=*/0);
  const RendererBitmap roomy = render(Vector2i(192, 192), /*shift=*/64);
  ExpectVisibleBitmap(actual, std::string(label) + "_visible");
  editor::tests::CompareBitmapToBitmap(actual,
                                       CropBitmap(roomy, Vector2i(64, 64), Vector2i(64, 64)), label,
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(FilterInputMarginTest, ContentBeyondTheCanvasReachesEdgePixels) {
  const auto& [filter, edges] = GetParam();
  ExpectEdgePixelsMatchRoomyCanvas(
      [&](Vector2i canvasSize, int shift) {
        return RenderSpreadingFilter(filter, edges, canvasSize, shift);
      },
      "filter_input_margin");
}

/// Renders an feImage of a lime square, blurred, inside a filtered group translated so the square
/// and the filter region run past the canvas's top-left corner. The filter region is no larger than
/// the canvas, so the whole feImage subregion is rasterized. \p shift translates the whole scene,
/// as above.
RendererBitmap RenderBlurredFeImage(Vector2i canvasSize, int shift) {
  const std::string markup =
      R"svg(<defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="80" y="80" width="60" height="60">
          <feImage href="#src"/><feGaussianBlur stdDeviation="3"/>
        </filter>
        <rect id="src" width="140" height="140" fill="lime"/>
      </defs>
      <g transform="translate()svg" +
      std::to_string(shift) + " " + std::to_string(shift) +
      R"svg()"><g transform="translate(-100 -100)" filter="url(#f)">
        <rect width="400" height="400" fill="red"/>
      </g></g>)svg";
  SVGDocument document = instantiateSubtree(markup, {}, canvasSize);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

// An feImage result feeds the blur like any other input, so the referenced content just past the
// canvas edge must reach the blurred edge pixels.
TEST_F(RendererRegressionTests, BlurredFeImageReadsContentBeyondTheCanvas) {
  ExpectEdgePixelsMatchRoomyCanvas(RenderBlurredFeImage, "blurred_fe_image_input_margin");
}

// The transformed blur path blurs a rotated element along its own axes. It must keep working when
// the capture gets an input margin, here for an anisotropic blur crossing the top-left edges. A
// quarter turn keeps every transform exact, so the shifted oracle matches bit for bit.
RendererBitmap RenderRotatedAnisotropicBlur(Vector2i canvasSize, int shift) {
  const std::string markup =
      R"svg(<filter id="f"><feGaussianBlur stdDeviation="8 1"/></filter>
      <g transform="translate()svg" +
      std::to_string(shift) + " " + std::to_string(shift) +
      R"svg()"><g transform="rotate(90 10 10)" filter="url(#f)">
        <rect x="-20" y="-20" width="60" height="60" fill="lime"/>
      </g></g>)svg";
  SVGDocument document = instantiateSubtree(markup, {}, canvasSize);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

TEST_F(RendererRegressionTests, RotatedAnisotropicBlurReadsContentBeyondTheCanvas) {
  ExpectEdgePixelsMatchRoomyCanvas(RenderRotatedAnisotropicBlur, "rotated_blur_input_margin");
}

/// Renders \p primitives on a band under a horizontal skew. The band's filter region runs 50
/// pixels past the right canvas edge, so a capture with the whole sampling reach covers all of it
/// and renders the same pixels as a canvas with room past that edge.
RendererBitmap RenderSkewedFilter(std::string_view primitives, Vector2i canvasSize) {
  const std::string markup =
      R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-120" y="30" width="58" height="14">)svg" +
      std::string(primitives) + R"svg(</filter>
      <g transform="matrix(1 0 4 1 0 0)" filter="url(#f)">
        <rect x="-110" y="30" width="48" height="14" fill="lime"/>
      </g>)svg";
  SVGDocument document = instantiateSubtree(markup, {}, canvasSize);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// Stack the \p width pixels starting at column \p x0 of each of \p rows of \p source.
RendererBitmap RowStrips(const RendererBitmap& source, const std::vector<int>& rows, int x0,
                         int width) {
  RendererBitmap result;
  result.dimensions = Vector2i(width, static_cast<int>(rows.size()));
  result.rowBytes = static_cast<std::size_t>(width) * 4u;
  result.alphaType = source.alphaType;
  for (int y : rows) {
    const RendererBitmap row = CropBitmap(source, Vector2i(x0, y), Vector2i(width, 1));
    result.pixels.insert(result.pixels.end(), row.pixels.begin(), row.pixels.end());
  }
  return result;
}

// The transformed blur path samples along the skewed filter axes, so the capture must cover the
// device footprint of the sampling reach: a blur of 3 here reads about 45 pixels along device X.
//
// Oracle: on a canvas as wide as the filter region the whole band is in view, and some of its
// blurred rows are level across the 12 columns that end at x 64. Where the band runs on past the
// 64 pixel canvas, those rows must stay level up to its edge, so the edge strip (columns 58..63)
// of the 64 pixel render must match its interior strip (columns 52..57), raw pixels through
// pixelmatch. Each edge row must also be visible, so a row missing from both strips cannot pass
// as level. The strips come from one render because Geode's skewed resampling rounds a level or
// two differently for different canvas sizes, so a render on another canvas is not an exact
// reference.
TEST_F(RendererRegressionTests, SkewedBlurReadsContentBeyondTheCanvas) {
  for (std::string_view primitives :
       {std::string_view(R"svg(<feGaussianBlur stdDeviation="3"/>)svg"),
        std::string_view(
            R"svg(<feGaussianBlur stdDeviation="3"/><feOffset dx="-2" dy="-2"/>)svg")}) {
    SCOPED_TRACE(primitives);
    const RendererBitmap actual = RenderSkewedFilter(primitives, Vector2i(64, 64));
    const RendererBitmap roomy = RenderSkewedFilter(primitives, Vector2i(114, 64));
    ExpectVisibleBitmap(actual, "skewed_blur_input_margin_visible");
    std::vector<int> levelRows;
    for (int y = 0; y < 64; ++y) {
      const RendererBitmap row = CropBitmap(roomy, Vector2i(52, y), Vector2i(12, 1));
      // A row is checked when it is covered and every pixel matches its first one.
      bool level = row.pixels[3] != 0;
      for (int x = 1; x < 12 && level; ++x) {
        level = std::equal(row.pixels.begin(), row.pixels.begin() + 4, row.pixels.begin() + 4 * x);
      }
      if (level) {
        levelRows.push_back(y);
      }
    }
    ASSERT_THAT(levelRows, testing::Not(testing::IsEmpty()))
        << "the scene must have level rows to check";
    editor::tests::CompareBitmapToBitmap(
        RowStrips(actual, levelRows, 58, 6), RowStrips(actual, levelRows, 52, 6),
        "skewed_blur_edge_strip_level", editor::tests::PixelmatchIdentityParams());
    for (int y : levelRows) {
      SCOPED_TRACE(testing::Message() << "row " << y);
      ExpectVisibleBitmap(CropBitmap(actual, Vector2i(58, y), Vector2i(6, 1)),
                          "skewed_blur_edge_row_visible");
    }
  }
}

/// Renders a skewed band filtered by \p primitives, whose filter region ends at x 60, while the
/// band itself ends at \p bandRight. The skew sends the filter through the transformed
/// local-raster path.
RendererBitmap RenderSkewedBandInNarrowFilterRegion(std::string_view primitives, int bandRight) {
  const std::string markup =
      R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="20" y="20" width="40" height="60">)svg" +
      std::string(primitives) + R"svg(</filter>
      <g transform="skewX(20) translate(-10)" filter="url(#f)">
        <rect x="20" y="20" width=")svg" +
      std::to_string(bandRight - 20) + R"svg(" height="60" fill="lime"/>
      </g>)svg";
  SVGDocument document = instantiateSubtree(markup, {}, Vector2i(120, 100));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

// The filter region bounds SourceGraphic, so content past its edge must not reach the blur, even
// when a skew leaves the region a parallelogram on the canvas (resvg
// filters/filter/transform-on-shape-with-filter-region).
//
// Oracle: a band ending just past the region edge and a band running 80 units past it cover the
// region identically, so once SourceGraphic is cropped to the region both render the same pixels.
// The short band still extends 4 units past the edge, which keeps its own anti-aliased edge out of
// the samples taken inside the region. Without the crop, the long band feeds solid content into
// the blur and the region's right edge stays opaque instead of fading. The offset variant pulls
// content from past the edge back into the region, which the crop must also prevent.
TEST_F(RendererRegressionTests, SkewedBlurCropsSourceToFilterRegion) {
  for (std::string_view primitives :
       {std::string_view(R"svg(<feGaussianBlur stdDeviation="4"/>)svg"),
        std::string_view(R"svg(<feGaussianBlur stdDeviation="4"/><feOffset dx="-6"/>)svg")}) {
    SCOPED_TRACE(primitives);
    const RendererBitmap shortBand = RenderSkewedBandInNarrowFilterRegion(primitives, 64);
    const RendererBitmap longBand = RenderSkewedBandInNarrowFilterRegion(primitives, 140);
    ExpectVisibleBitmap(shortBand, "skewed_blur_region_crop_visible");
    editor::tests::CompareBitmapToBitmap(longBand, shortBand, "skewed_blur_region_crop",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// Renders \p markup on a 64x64 canvas and again shifted 32 device pixels right on a 96x64 canvas,
/// and checks the two agree over the shared 64x64 window. Offsets blend by a weight fixed per
/// shift, so the same content resamples identically wherever it sits on the raster. The shifted
/// copy keeps everything the filter reads on the canvas, so a difference means the capture near the
/// left edge fell short.
void ExpectFilterMatchesRenderWithRoom(std::string_view markup, std::string_view label) {
  SVGDocument atEdge = instantiateSubtree(markup, {}, Vector2i(64, 64));
  SVGDocument withRoom = instantiateSubtree(
      std::string(R"svg(<g transform="translate(32 0)">)svg") + std::string(markup) + "</g>", {},
      Vector2i(96, 64));
  const RendererBitmap actual = RenderDocumentWithBackend(atEdge, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, std::string(label) + "_visible");
  editor::tests::CompareBitmapToBitmap(
      actual,
      editor::tests::CropBitmap(RenderDocumentWithBackend(withRoom, ActiveRendererBackend()),
                                Vector2i(32, 0), Vector2i(64, 64)),
      label, editor::tests::PixelmatchIdentityParams());
}

// Eight offsets of 0.6 move content 4.8 pixels and each reads the pixel beyond its fractional
// shift, so the capture must reach 8 pixels: a square just past the left edge then renders as it
// does with room around it.
TEST_F(RendererRegressionTests, ChainedFractionalOffsetsReachPastTheCanvasEdge) {
  std::string offsets;
  for (int i = 0; i < 8; ++i) {
    offsets += R"svg(<feOffset dx="0.6"/>)svg";
  }
  ExpectFilterMatchesRenderWithRoom(
      R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-50" y="0" width="114" height="64">)svg" +
          offsets + R"svg(</filter>
      <g filter="url(#f)"><rect x="-8" y="8" width="8" height="16" fill="lime"/></g>)svg",
      "chained_fractional_offsets");
}

// Under a skew the transformed blur path runs offsets on a local raster whose axes are the filter
// axes. Under matrix(1 0 1 1 0 0) each fractional (0.6, -0.6) offset blends local pixels on both
// sides of its shift, so 24 of them, with the blur that selects the transformed path, read content
// well past the left edge; that content renders as it does with room around it.
TEST_F(RendererRegressionTests, SkewedLocalRasterOffsetsReachPastTheCanvasEdge) {
  std::string primitives;
  for (int i = 0; i < 24; ++i) {
    primitives += R"svg(<feOffset dx="0.6" dy="-0.6"/>)svg";
  }
  primitives += R"svg(<feGaussianBlur stdDeviation="0.01"/>)svg";
  ExpectFilterMatchesRenderWithRoom(
      R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-100" y="0" width="200" height="64">)svg" +
          primitives + R"svg(</filter>
      <g transform="matrix(1 0 1 1 0 0)" filter="url(#f)">
        <rect x="-40" y="36" width="8" height="12" fill="lime"/>
      </g>)svg",
      "skewed_local_raster_offsets");
}

// A fractional offset blends neighboring colors in the primitive's color-interpolation-filters
// space. Shifting a red and blue seam by a quarter pixel leaves the seam pixel a quarter red and
// three quarters blue: sRGB (137, 0, 225) when the blend runs in linearRGB, the default, and
// (64, 0, 191) when the filter interpolates in sRGB.
TEST_F(RendererRegressionTests, FractionalOffsetBlendsInTheInterpolationSpace) {
  const auto seam = [](std::string_view space) {
    SVGDocument document = instantiateSubtree(
        std::string(R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64"
                                height="64" color-interpolation-filters=")svg") +
            std::string(space) + R"svg("><feOffset dx="0.25"/></filter>
          <g filter="url(#f)"><rect x="8" y="8" width="16" height="16" fill="red"/>
            <rect x="24" y="8" width="16" height="16" fill="blue"/></g>)svg",
        {}, Vector2i(64, 64));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  const RendererBitmap linear = seam("linearRGB");
  const RendererBitmap srgb = seam("sRGB");
  WriteBitmapToTestOutputs(linear, "fractional_offset_seam_linear");
  WriteBitmapToTestOutputs(srgb, "fractional_offset_seam_srgb");
  EXPECT_THAT(PixelAt(linear, 24, 16), test::RgbaEq(137, 0, 225, 255));
  EXPECT_THAT(PixelAt(srgb, 24, 16), test::RgbaEq(64, 0, 191, 255));
  EXPECT_THAT(PixelAt(linear, 16, 16), test::RgbaEq(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(linear, 32, 16), test::RgbaEq(0, 0, 255, 255));
}

// A capture margin must never turn an admissible filter into a frame-wide rejection. At 8x zoom
// the blur reaches the largest blur radius, whose margin adds 769 pixels on every side. Around a
// 1536x16 canvas that makes a 3074x1554 raster, whose GPU filter intermediates exceed
// `kMaximumFilterIntermediateBytes` by about a fifth, so the layer falls back to a viewport-sized
// capture; it still renders, and so does a later filtered element. The canvas is a thin strip
// because the margin alone decides the fallback, while the fallback blur's cost grows with the
// canvas area.
TEST_F(RendererRegressionTests, LargeBlurMarginFallsBackWithinFrameFilterBudget) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="1536" height="16" viewBox="0 0 192 2">
      <filter id="f" filterUnits="userSpaceOnUse" x="-2000" y="-2000" width="4256" height="4256">
        <feGaussianBlur stdDeviation="40"/>
      </filter>
      <filter id="g"><feFlood flood-color="blue"/></filter>
      <rect x="-1000" y="-1000" width="2128" height="2128" fill="lime" filter="url(#f)"/>
      <rect x="184" y="0.5" width="6" height="1" filter="url(#g)"/>
    </svg>)svg");
  const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
  ASSERT_THAT(actual.dimensions, testing::Eq(Vector2i(1536, 16)));
  EXPECT_THAT(PixelAt(actual, 768, 8),
              test::Rgba(testing::Eq(0), testing::Gt(0), testing::Eq(0), testing::Gt(0)))
      << "the blurred element must render";
  EXPECT_THAT(PixelAt(actual, 1496, 8), test::RgbaEq(0, 0, 255, 255))
      << "a later filtered element must still render";
}

/// Renders a turbulence-filtered square, optionally inside a group whose filter shifts its content
/// out and back. That outer filter reads past the canvas but changes no pixels, so it must not
/// move the inner turbulence noise either.
RendererBitmap RenderTurbulenceInsideShift(bool shifted) {
  const std::string inner =
      R"svg(<rect x="-10" y="-10" width="40" height="40" filter="url(#t)"/>)svg";
  const std::string markup =
      std::string(R"svg(<filter id="t"><feTurbulence baseFrequency="0.1" numOctaves="2"/></filter>
      <filter id="shift" filterUnits="userSpaceOnUse" x="-50" y="-50" width="200" height="200">
        <feOffset dx="5" dy="5"/><feOffset dx="-5" dy="-5"/>
      </filter>)svg") +
      (shifted ? R"svg(<g filter="url(#shift)">)svg" + inner + "</g>" : "<g>" + inner + "</g>");
  SVGDocument document = instantiateSubtree(markup, {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

TEST_F(RendererRegressionTests, NestedTurbulenceKeepsItsNoiseUnderAnOuterInputMargin) {
  const RendererBitmap expected = RenderTurbulenceInsideShift(false);
  ExpectVisibleBitmap(expected, "nested_turbulence_visible");
  editor::tests::CompareBitmapToBitmap(RenderTurbulenceInsideShift(true), expected,
                                       "nested_turbulence_input_margin",
                                       editor::tests::PixelmatchIdentityParams());
}

// A large feImage fragment is rasterized only over what can reach the visible surface. A later
// primitive that pulls fragment content into view extends that reach: here the offset brings a
// square from beyond the visible fragment window to device pixels (3..8, 10..15). The square lies
// outside the canvas-sized fallback window too, so only a window widened by the reach finds it.
TEST_F(RendererRegressionTests, FeImageFragmentWindowIncludesDownstreamReach) {
  SVGDocument document = instantiateSubtree(
      R"svg(<defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="-100" y="-20" width="280" height="200">
          <feImage href="#src"/><feOffset dy="-10"/>
        </filter>
        <rect id="src" x="110" y="22" width="5" height="5" fill="lime"/>
      </defs>
      <g transform="rotate(90)" filter="url(#f)">
        <rect x="-100" y="-80" width="280" height="200" fill="red"/>
      </g>)svg",
      {}, Vector2i(64, 64));
  const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
  ExpectVisibleBitmap(actual, "fe_image_downstream_reach_visible");
  EXPECT_THAT(PixelAt(actual, 5, 12),
              test::Rgba(testing::Eq(0), testing::Gt(200), testing::Eq(0), testing::Gt(200)))
      << "the offset square must render";
  EXPECT_THAT(PixelAt(actual, 40, 40), test::RgbaEq(0, 0, 0, 0));
}

/// Renders the off-canvas feImage scene: before the translate(-96 -96) host transform, the
/// referenced square and the filtered element lie beyond the 64x64 canvas. \p primitives follow
/// the feImage, whose result is named "i".
RendererBitmap RenderOffCanvasFeImage(std::string_view primitives) {
  SVGDocument document = instantiateSubtree(std::string(R"svg(<defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="200">
          <feImage href="#src" result="i"/>)svg") +
                                                std::string(primitives) + R"svg(
        </filter>
        <rect id="src" x="104" y="104" width="16" height="16" fill="lime"/>
      </defs>
      <g transform="translate(-96 -96)" filter="url(#f)">
        <rect x="96" y="96" width="48" height="48" fill="red"/>
      </g>)svg",
                                            {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

// A reach-widened fragment window that exceeds the canvas-sized byte limit must fall back to the
// unwidened visible window, never to the canvas window, which ignores the host transform. A graph
// whose reach is the whole region keeps the unwidened visible window for the same reason.
TEST_F(RendererRegressionTests, FeImageFragmentWindowFallsBackToVisibleWindow) {
  for (std::string_view primitives :
       {std::string_view(R"svg(<feGaussianBlur stdDeviation="1"/>)svg"),
        std::string_view(R"svg(<feTile in="i"/>)svg")}) {
    SCOPED_TRACE(primitives);
    const RendererBitmap actual = RenderOffCanvasFeImage(primitives);
    ExpectVisibleBitmap(actual, "fe_image_visible_window_fallback_visible");
    EXPECT_THAT(PixelAt(actual, 16, 16),
                test::Rgba(testing::Eq(0), testing::Gt(200), testing::Eq(0), testing::Gt(200)))
        << "the referenced square must render";
  }
}

// Morphology dilation spreads content that lies entirely beyond the canvas into view.
TEST_F(RendererRegressionTests, DilateSpreadsContentFromBeyondTheCanvas) {
  ExpectEdgePixelsMatchRoomyCanvas(
      [](Vector2i canvasSize, int shift) {
        SVGDocument document = instantiateSubtree(
            std::string(R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-200" y="-200"
                width="464" height="464"><feMorphology operator="dilate" radius="6"/></filter>
              <g transform="translate()svg") +
                std::to_string(shift) + " " + std::to_string(shift) + R"svg()">
                <g filter="url(#f)"><rect x="-40" y="-40" width="38" height="38" fill="lime"/></g>
              </g>)svg",
            {}, canvasSize);
        return RenderDocumentWithBackend(document, ActiveRendererBackend());
      },
      "dilate_input_margin");
}

/// Renders \p replayed, which draws turbulence-filtered content again out of draw order, inside a
/// filter layer. When \p shifted, that layer reads past each output pixel and so gets an input
/// margin; otherwise it reads no neighbors. Turbulence noise follows raster pixel coordinates, so
/// the two renders differ only if the margin moves the noise.
RendererBitmap RenderReplayedTurbulence(std::string_view replayed, bool shifted) {
  SVGDocument document = instantiateSubtree(
      std::string(R"svg(<filter id="t"><feTurbulence baseFrequency="0.1" numOctaves="2"/></filter>
      <filter id="shift" filterUnits="userSpaceOnUse" x="-50" y="-50" width="200" height="200">
        <feOffset dx="5" dy="5"/><feOffset dx="-5" dy="-5"/>
      </filter>
      <filter id="same" filterUnits="userSpaceOnUse" x="-50" y="-50" width="200" height="200">
        <feColorMatrix type="saturate" values="1"/>
      </filter>
      <mask id="m"><rect x="-10" y="-10" width="40" height="40" fill="white" filter="url(#t)"/>
      </mask>
      <marker id="turbulent" markerUnits="userSpaceOnUse" markerWidth="64" markerHeight="64"
          overflow="visible">
        <rect x="-10" y="-10" width="40" height="40" filter="url(#t)"/>
      </marker>
      <marker id="masked" markerUnits="userSpaceOnUse" markerWidth="64" markerHeight="64"
          overflow="visible">
        <rect width="64" height="64" fill="lime" mask="url(#m)"/>
      </marker>)svg") +
          std::string(replayed) +
          (shifted ? R"svg(<g filter="url(#shift)">)svg" : R"svg(<g filter="url(#same)">)svg") +
          std::string(replayed) + "</g>",
      {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

// Mask and marker content draws again at the referencing element, so turbulence in it must keep
// its noise when that element lies inside a filter layer with an input margin. The cases cover a
// mask, a marker, and a mask inside a marker.
TEST_F(RendererRegressionTests, ReplayedTurbulenceKeepsItsNoiseUnderAnInputMargin) {
  for (std::string_view replayed :
       {std::string_view(R"svg(<rect width="64" height="64" fill="lime" mask="url(#m)"/>)svg"),
        std::string_view(R"svg(<path d="M0 0 L1 0" marker-start="url(#turbulent)"/>)svg"),
        std::string_view(R"svg(<path d="M0 0 L1 0" marker-start="url(#masked)"/>)svg")}) {
    SCOPED_TRACE(replayed);
    const RendererBitmap expected = RenderReplayedTurbulence(replayed, /*shifted=*/false);
    ExpectVisibleBitmap(expected, "replayed_turbulence_visible");
    editor::tests::CompareBitmapToBitmap(RenderReplayedTurbulence(replayed, /*shifted=*/true),
                                         expected, "replayed_turbulence_input_margin",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// A primitive with wrapping edges reads the opposite edge of its input. Here the filter region
// starts at the left canvas edge and ends 36 pixels beyond the right one, and a lime strip lies at
// its far end, beyond the canvas and beyond the primitive's own reach. Wrapping must still carry
// that strip around to the left canvas edge.
TEST_F(RendererRegressionTests, WrapEdgesReadTheOppositeRegionEdgeBeyondTheCanvas) {
  for (std::string_view primitive :
       {std::string_view(R"svg(<feGaussianBlur stdDeviation="3" edgeMode="wrap"/>)svg"),
        std::string_view(R"svg(<feConvolveMatrix order="5" edgeMode="wrap"
            kernelMatrix="1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"/>)svg")}) {
    SCOPED_TRACE(primitive);
    SVGDocument document = instantiateSubtree(
        std::string(R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="-200" width="100"
            height="464">)svg") +
            std::string(primitive) + R"svg(</filter>
        <g filter="url(#f)"><rect x="88" y="-200" width="12" height="464" fill="lime"/></g>)svg",
        {}, Vector2i(64, 64));
    const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
    ExpectVisibleBitmap(actual, "wrap_input_margin_visible");
    EXPECT_THAT(PixelAt(actual, 0, 32),
                test::Rgba(testing::Eq(0), testing::Gt(0), testing::Eq(0), testing::Gt(0)))
        << "the strip must wrap into view";
    EXPECT_THAT(PixelAt(actual, 32, 32), test::RgbaEq(0, 0, 0, 0));
  }
}

TEST_F(RendererRegressionTests, ConvolveWrapUsesTheLogicalInputEdge) {
  constexpr std::string_view kMarkup = R"svg(
      <rect x="10" y="10" width="1" height="4" fill="red"/>
      <rect x="13" y="10" width="1" height="2" fill="blue"/>
    </g></g>)svg";
  struct Case {
    std::string_view transform;
    Vector2i wrapped;
    Vector2i transparent;
  };
  constexpr std::array<Case, 3> cases = {{
      {"translate(0)", {10, 10}, {10, 13}},
      {"translate(20 12) scale(2)", {40, 32}, {40, 38}},
      {"rotate(90) translate(10 -30)", {16, 23}, {17, 23}},
  }};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.transform);
    for (const bool named : {false, true}) {
      const std::string source = named ? std::string(R"svg(
        <filter id="f" filterUnits="userSpaceOnUse" x="8" y="8" width="8" height="8">
          <feOffset x="10" y="10" width="4" height="4" result="bounded"/>
          <feConvolveMatrix in="bounded" order="3 1" kernelMatrix="0 0 1" edgeMode="wrap"/>
        </filter>)svg")
                                       : std::string(R"svg(
        <filter id="f" filterUnits="userSpaceOnUse" x="10" y="10" width="4" height="4">
          <feConvolveMatrix order="3 1" kernelMatrix="0 0 1" edgeMode="wrap"/>
        </filter>)svg");
      SCOPED_TRACE(named ? "bounded previous result" : "source graphic");
      SVGDocument document =
          instantiateSubtree(source + "<g transform=\"" + std::string(test.transform) +
                                 "\"><g filter=\"url(#f)\">" + std::string(kMarkup),
                             {}, Vector2i(80, 64));
      const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
      EXPECT_THAT(PixelAt(actual, test.wrapped.x, test.wrapped.y), test::RgbaEq(0, 0, 255, 255));
      EXPECT_THAT(PixelAt(actual, test.transparent.x, test.transparent.y),
                  test::RgbaEq(0, 0, 0, 0));
    }
  }
}

TEST_F(RendererRegressionTests, ConvolveDivisorZeroUsesDefaultDivisor) {
  const auto render = [&](std::string_view kernel, std::string_view divisorAttr) {
    std::string source =
        R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="32"
                      color-interpolation-filters="sRGB">
                <feConvolveMatrix order="3" kernelMatrix=")svg" +
        std::string(kernel) + "\"" + std::string(divisorAttr) + R"svg(/>
              </filter>
              <rect x="4" y="4" width="24" height="24" fill="rgb(100, 150, 200)"
                    filter="url(#f)"/>)svg";
    SVGDocument document = instantiateSubtree(source, {}, Vector2i(32, 32));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  // Non-zero kernel sum: divisor="0" must match omitted divisor (sum of coefficients = 0.9).
  const RendererBitmap nonzeroZeroDivisor =
      render("0.1 0.1 0.1 0.1 0.1 0.1 0.1 0.1 0.1", R"( divisor="0")");
  const RendererBitmap nonzeroDefaultDivisor = render("0.1 0.1 0.1 0.1 0.1 0.1 0.1 0.1 0.1", "");
  EXPECT_THAT(PixelAt(nonzeroZeroDivisor, 16, 16), test::RgbaEq(100, 150, 200, 255));
  editor::tests::CompareBitmapToBitmap(nonzeroZeroDivisor, nonzeroDefaultDivisor,
                                       "convolve_divisor_zero_matches_default_sum",
                                       editor::tests::PixelmatchIdentityParams());

  // Zero kernel sum: divisor="0" must match omitted divisor (default = 1).
  const RendererBitmap zeroSumZeroDivisor =
      render("0 -1 0 -1 4 -1 0 -1 0", R"( divisor="0" bias="0.5")");
  const RendererBitmap zeroSumDefaultDivisor = render("0 -1 0 -1 4 -1 0 -1 0", R"( bias="0.5")");
  editor::tests::CompareBitmapToBitmap(zeroSumZeroDivisor, zeroSumDefaultDivisor,
                                       "convolve_divisor_zero_sum_matches_default_one",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, ConvolveKernelUnitLengthScalesKernelSpacing) {
  // A 3x1 shift kernel (0 0 1, targetX=1) with kernelUnitLength="4 1" shifts pixels right by 4px
  // instead of 1px.
  const std::string shiftSvg = R"svg(
      <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="16"
              color-interpolation-filters="sRGB">
        <feConvolveMatrix order="3 1" kernelMatrix="0 0 1" edgeMode="none"
                          kernelUnitLength="4 1"/>
      </filter>
      <rect x="6" y="4" width="4" height="8" fill="rgb(200, 50, 100)" filter="url(#f)"/>)svg";
  const std::string expectedShiftSvg = R"svg(
      <rect x="10" y="4" width="4" height="8" fill="rgb(200, 50, 100)"/>)svg";

  SVGDocument shiftDoc = instantiateSubtree(shiftSvg, {}, Vector2i(32, 16));
  SVGDocument expectedShiftDoc = instantiateSubtree(expectedShiftSvg, {}, Vector2i(32, 16));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(shiftDoc, ActiveRendererBackend()),
      RenderDocumentWithBackend(expectedShiftDoc, ActiveRendererBackend()),
      "convolve_kernel_unit_length_horizontal_shift", editor::tests::PixelmatchIdentityParams());

  // Anisotropic kernelUnitLength="3 2" with a 3x3 bottom-right tap kernel shifts by (+3, +2).
  const std::string anisoSvg = R"svg(
      <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="32"
              color-interpolation-filters="sRGB">
        <feConvolveMatrix order="3" kernelMatrix="0 0 0 0 0 0 0 0 1" edgeMode="none"
                          kernelUnitLength="3 2"/>
      </filter>
      <rect x="5" y="5" width="6" height="6" fill="rgb(40, 180, 90)" filter="url(#f)"/>)svg";
  const std::string expectedAnisoSvg = R"svg(
      <rect x="8" y="7" width="6" height="6" fill="rgb(40, 180, 90)"/>)svg";

  SVGDocument anisoDoc = instantiateSubtree(anisoSvg, {}, Vector2i(32, 32));
  SVGDocument expectedAnisoDoc = instantiateSubtree(expectedAnisoSvg, {}, Vector2i(32, 32));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(anisoDoc, ActiveRendererBackend()),
      RenderDocumentWithBackend(expectedAnisoDoc, ActiveRendererBackend()),
      "convolve_kernel_unit_length_anisotropic_shift", editor::tests::PixelmatchIdentityParams());

  // Non-positive kernelUnitLength falls back to the 1 raster pixel default.
  const std::string defaultShiftSvg = R"svg(
      <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="16"
              color-interpolation-filters="sRGB">
        <feConvolveMatrix order="3 1" kernelMatrix="0 0 1" edgeMode="none"/>
      </filter>
      <rect x="6" y="4" width="4" height="8" fill="rgb(200, 50, 100)" filter="url(#f)"/>)svg";
  SVGDocument defaultShiftDoc = instantiateSubtree(defaultShiftSvg, {}, Vector2i(32, 16));
  const RendererBitmap defaultShift =
      RenderDocumentWithBackend(defaultShiftDoc, ActiveRendererBackend());

  for (const std::string_view invalidLength : {"0", "-2", "4 0", "4 -1"}) {
    SCOPED_TRACE(invalidLength);
    const std::string svg =
        R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="16"
                      color-interpolation-filters="sRGB">
                <feConvolveMatrix order="3 1" kernelMatrix="0 0 1" edgeMode="none"
                                  kernelUnitLength=")svg" +
        std::string(invalidLength) + R"svg("/>
              </filter>
              <rect x="6" y="4" width="4" height="8" fill="rgb(200, 50, 100)"
                    filter="url(#f)"/>)svg";
    SVGDocument doc = instantiateSubtree(svg, {}, Vector2i(32, 16));
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(doc, ActiveRendererBackend()),
                                         defaultShift,
                                         "convolve_kernel_unit_length_nonpositive_default",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // Scaled viewBox with kernelUnitLength="1": a 2x canvas scales the 1-user-unit step to 2 device
  // pixels, keeping the shift resolution-independent.
  const auto parseWithViewBox = [](const std::string& inner, Vector2i size,
                                   std::string_view viewBoxAttr) {
    std::string full = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width=")svg" +
                       std::to_string(size.x) + R"svg(" height=")svg" + std::to_string(size.y) +
                       "\"";
    if (!viewBoxAttr.empty()) {
      full += " ";
      full += viewBoxAttr;
    }
    full += ">" + inner + "</svg>";
    ParseWarningSink warnings;
    auto maybeDoc = parser::SVGParser::ParseSVG(full, warnings);
    EXPECT_THAT(maybeDoc, NoParseError());
    SVGDocument doc = std::move(maybeDoc.result());
    doc.setCanvasSize(size.x, size.y);
    return doc;
  };

  const std::string scaledSvg = R"svg(
      <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16"
              color-interpolation-filters="sRGB">
        <feConvolveMatrix order="3 1" kernelMatrix="0 0 1" edgeMode="none"
                          kernelUnitLength="1"/>
      </filter>
      <rect x="4" y="4" width="4" height="8" fill="rgb(60, 120, 220)" filter="url(#f)"/>)svg";
  const std::string expectedScaledSvg = R"svg(
      <rect x="5" y="4" width="4" height="8" fill="rgb(60, 120, 220)"/>)svg";
  SVGDocument scaledDoc =
      parseWithViewBox(scaledSvg, Vector2i(32, 32), R"svg(viewBox="0 0 16 16")svg");
  SVGDocument expectedScaledDoc =
      parseWithViewBox(expectedScaledSvg, Vector2i(32, 32), R"svg(viewBox="0 0 16 16")svg");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(scaledDoc, ActiveRendererBackend()),
      RenderDocumentWithBackend(expectedScaledDoc, ActiveRendererBackend()),
      "convolve_kernel_unit_length_scaled_viewbox", editor::tests::PixelmatchIdentityParams());

  // primitiveUnits="objectBoundingBox": kernelUnitLength="0.25 0.1" on a 20x10 rect gives a
  // (5, 1) user-unit step.
  const std::string obbSvg = R"svg(
      <filter id="f" filterUnits="userSpaceOnUse" primitiveUnits="objectBoundingBox"
              x="0" y="0" width="32" height="32" color-interpolation-filters="sRGB">
        <feConvolveMatrix order="3" kernelMatrix="0 0 0 0 0 0 0 0 1" edgeMode="none"
                          kernelUnitLength="0.25 0.1"/>
      </filter>
      <rect x="2" y="4" width="20" height="10" fill="rgb(180, 90, 40)" filter="url(#f)"/>)svg";
  const std::string expectedObbSvg = R"svg(
      <rect x="7" y="5" width="20" height="10" fill="rgb(180, 90, 40)"/>)svg";
  SVGDocument obbDoc = instantiateSubtree(obbSvg, {}, Vector2i(32, 32));
  SVGDocument expectedObbDoc = instantiateSubtree(expectedObbSvg, {}, Vector2i(32, 32));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(obbDoc, ActiveRendererBackend()),
      RenderDocumentWithBackend(expectedObbDoc, ActiveRendererBackend()),
      "convolve_kernel_unit_length_obb", editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, EmptyFractionalFilterPrimitiveSubregionDrawsZeroPixels) {
  struct Case {
    const char* name;
    Vector2i size;
    const char* viewBoxAttr;
    const char* primitive;
  };
  constexpr std::array<Case, 7> kCases{{
      {"zero_width_fractional_x",
       {32, 32},
       "",
       R"svg(<feFlood flood-color="green" x="8.5" y="8" width="0" height="9"/>)svg"},
      {"negative_width_fractional_x",
       {32, 32},
       "",
       R"svg(<feFlood flood-color="green" x="8.5" y="8" width="-3" height="9"/>)svg"},
      {"zero_height_fractional_y",
       {32, 32},
       "",
       R"svg(<feFlood flood-color="green" x="8" y="8.5" width="9" height="0"/>)svg"},
      {"zero_size_fractional_xy",
       {32, 32},
       "",
       R"svg(<feFlood flood-color="green" x="8.5" y="8.5" width="0" height="0"/>)svg"},
      {"scaled_viewbox_zero_width",
       {48, 48},
       R"svg(viewBox="0 0 32 32")svg",
       R"svg(<feFlood flood-color="green" x="9" y="8" width="0" height="8"/>)svg"},
      {"scaled_viewbox_zero_height",
       {48, 48},
       R"svg(viewBox="0 0 32 32")svg",
       R"svg(<feFlood flood-color="green" x="8" y="9" width="8" height="0"/>)svg"},
      {"blur_zero_width_fractional_x",
       {32, 32},
       "",
       R"svg(<feGaussianBlur stdDeviation="2" x="8.5" y="8" width="0" height="9"/>)svg"},
  }};

  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.name);
    std::string full = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width=")svg" +
                       std::to_string(testCase.size.x) + R"svg(" height=")svg" +
                       std::to_string(testCase.size.y) + "\"";
    if (testCase.viewBoxAttr[0] != '\0') {
      full += " ";
      full += testCase.viewBoxAttr;
    }
    full +=
        R"svg(><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="32">)svg";
    full += testCase.primitive;
    full += R"svg(</filter><rect width="32" height="32" fill="red" filter="url(#f)"/></svg>)svg";

    ParseWarningSink warnings;
    auto maybeDoc = parser::SVGParser::ParseSVG(full, warnings);
    ASSERT_THAT(maybeDoc, NoParseError());
    SVGDocument document = std::move(maybeDoc.result());
    document.setCanvasSize(testCase.size.x, testCase.size.y);
    const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
    ASSERT_THAT(actual.dimensions, testing::Eq(testCase.size));

    RendererBitmap expected;
    expected.dimensions = actual.dimensions;
    expected.rowBytes = actual.rowBytes;
    expected.pixels.assign(actual.pixels.size(), 0);
    editor::tests::CompareBitmapToBitmap(actual, expected, testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// An empty edge entry means the case does not discriminate on that edge and is not run there.
constexpr std::array<SpreadingFilterCase, 15> kSpreadingFilterCases = {{
    {"Blur", R"svg(<feGaussianBlur stdDeviation="3"/>)svg",
     R"svg(<feGaussianBlur stdDeviation="3"/>)svg", ""},
    {"BlurDuplicateEdges", R"svg(<feGaussianBlur stdDeviation="3" edgeMode="duplicate"/>)svg",
     R"svg(<feGaussianBlur stdDeviation="3" edgeMode="duplicate"/>)svg", ""},
    {"BlurWrapEdges", R"svg(<feGaussianBlur stdDeviation="3" edgeMode="wrap"/>)svg",
     R"svg(<feGaussianBlur stdDeviation="3" edgeMode="wrap"/>)svg", ""},
    {"ObjectBoundingBoxBlur", R"svg(<feGaussianBlur stdDeviation="0.03"/>)svg",
     R"svg(<feGaussianBlur stdDeviation="0.03"/>)svg",
     R"svg(primitiveUnits="objectBoundingBox")svg"},
    {"Erode", R"svg(<feMorphology operator="erode" radius="4"/>)svg",
     R"svg(<feMorphology operator="erode" radius="4"/>)svg", ""},
    {"Convolve",
     R"svg(<feConvolveMatrix order="5" edgeMode="none"
        kernelMatrix="1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"/>)svg",
     R"svg(<feConvolveMatrix order="5" edgeMode="none"
        kernelMatrix="1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"/>)svg",
     ""},
    {"ConvolveDuplicateEdges",
     R"svg(<feConvolveMatrix order="5" edgeMode="duplicate"
        kernelMatrix="1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"/>)svg",
     R"svg(<feConvolveMatrix order="5" edgeMode="duplicate"
        kernelMatrix="1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"/>)svg",
     ""},
    {"ConvolveWrapEdges",
     R"svg(<feConvolveMatrix order="5" edgeMode="wrap"
        kernelMatrix="1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"/>)svg",
     R"svg(<feConvolveMatrix order="5" edgeMode="wrap"
        kernelMatrix="1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"/>)svg",
     ""},
    {"DropShadow", R"svg(<feDropShadow dx="6" dy="6" stdDeviation="2"/>)svg",
     R"svg(<feDropShadow dx="-6" dy="-6" stdDeviation="2"/>)svg", ""},
    {"Offset", R"svg(<feOffset dx="10" dy="10"/>)svg", R"svg(<feOffset dx="-10" dy="-10"/>)svg",
     ""},
    {"BlurThenOffset", R"svg(<feGaussianBlur stdDeviation="2"/><feOffset dx="8" dy="8"/>)svg",
     R"svg(<feGaussianBlur stdDeviation="2"/><feOffset dx="-8" dy="-8"/>)svg", ""},
    // Red is 0 and green is 1, so the red channel displaces toward the top-left and the green
    // channel toward the bottom-right.
    {"Displacement",
     R"svg(<feDisplacementMap in="SourceGraphic" in2="SourceGraphic" scale="20"
        xChannelSelector="R" yChannelSelector="R"/>)svg",
     R"svg(<feDisplacementMap in="SourceGraphic" in2="SourceGraphic" scale="20"
        xChannelSelector="G" yChannelSelector="G"/>)svg",
     ""},
    // Lighting at the bottom-right edges matches with or without the margin, so it runs only at
    // the top-left edges.
    {"DiffuseLighting",
     R"svg(<feDiffuseLighting surfaceScale="10"><feDistantLight azimuth="45" elevation="30"/>
        </feDiffuseLighting>)svg",
     "", ""},
    // The tile source lies entirely beyond the canvas.
    {"Tile",
     R"svg(<feOffset x="-60" y="-60" width="20" height="20" result="t"/><feTile in="t"/>)svg",
     R"svg(<feOffset x="100" y="100" width="20" height="20" result="t"/><feTile in="t"/>)svg", ""},
    // The tile source subregion is shifted content, so the capture must also cover what the
    // offset reads beyond that subregion.
    {"OffsetTile",
     R"svg(<feOffset dx="30" dy="30" x="-60" y="-60" width="20" height="20" result="t"/>
        <feTile in="t"/>)svg",
     R"svg(<feOffset dx="-30" dy="-30" x="100" y="100" width="20" height="20" result="t"/>
        <feTile in="t"/>)svg",
     ""},
}};

/// Every case on every edge it has markup for.
std::vector<FilterInputMarginParam> SpreadingFilterParams() {
  std::vector<FilterInputMarginParam> params;
  for (const SpreadingFilterCase& filter : kSpreadingFilterCases) {
    if (!filter.topLeft.empty()) {
      params.emplace_back(filter, OffCanvasEdges::TopLeft);
    }
    if (!filter.bottomRight.empty()) {
      params.emplace_back(filter, OffCanvasEdges::BottomRight);
    }
  }
  return params;
}

INSTANTIATE_TEST_SUITE_P(SpreadingPrimitives, FilterInputMarginTest,
                         testing::ValuesIn(SpreadingFilterParams()),
                         [](const testing::TestParamInfo<FilterInputMarginParam>& info) {
                           return std::string(std::get<0>(info.param).name) +
                                  (std::get<1>(info.param) == OffCanvasEdges::TopLeft
                                       ? "TopLeft"
                                       : "BottomRight");
                         });

/// `hsl(120, 100%, 50%)` is exactly `rgb(0, 255, 0)`, the `lime` keyword.
constexpr std::string_view kLimeHsl = "hsl(120, 100%, 50%)";

/// Renders a 64x64 document whose root carries \p rootStyle, with the hermetic test fonts.
RendererBitmap RenderColorDocument(std::string_view rootStyle, std::string_view body) {
  SVGDocument document = ParseSvg(
      std::string(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" style=")svg") +
      std::string(rootStyle) + "\">" + std::string(body) + "</svg>");
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// Renders \p body under `color: hsl(...)` and under no color with `lime` substituted for each
/// `currentColor`, and expects identical lime-colored output.
void ExpectHslCurrentColorMatchesLime(std::string_view body, std::string_view label) {
  std::string limeBody(body);
  for (std::size_t pos = limeBody.find("currentColor"); pos != std::string::npos;
       pos = limeBody.find("currentColor", pos)) {
    limeBody.replace(pos, std::string_view("currentColor").size(), "lime");
  }
  const auto actual = RenderColorDocument("color: " + std::string(kLimeHsl), body);
  const auto expected = RenderColorDocument("", limeBody);
  ExpectVisibleBitmap(expected, label);
  editor::tests::CompareBitmapToBitmap(actual, expected, label,
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CurrentColorFromHslColorPaintsShapeFillAndStroke) {
  constexpr std::string_view kBody =
      R"svg(<rect x="8" y="8" width="20" height="48" fill="currentColor"/>
         <rect x="40" y="12" width="12" height="40" fill="none" stroke="currentColor"
               stroke-width="8"/>)svg";
  ExpectHslCurrentColorMatchesLime(kBody, "hsl_current_color_shape");
  const auto actual = RenderColorDocument("color: " + std::string(kLimeHsl), kBody);
  EXPECT_THAT(PixelAt(actual, 18, 32), testing::ElementsAre(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actual, 40, 32), testing::ElementsAre(0, 255, 0, 255));
}

TEST_F(RendererRegressionTests, HslColorDoesNotDisturbLiteralAndGradientPaint) {
  constexpr std::string_view kBody =
      R"svg(<linearGradient id="g"><stop stop-color="red"/><stop offset="1" stop-color="blue"/>
         </linearGradient>
         <rect x="8" y="8" width="20" height="48" fill="blue" stroke="red"/>
         <rect x="36" y="8" width="20" height="48" fill="url(#g)"/>)svg";
  const auto actual = RenderColorDocument("color: " + std::string(kLimeHsl), kBody);
  const auto expected = RenderColorDocument("", kBody);
  ExpectVisibleBitmap(expected, "hsl_color_literal_paint");
  editor::tests::CompareBitmapToBitmap(actual, expected, "hsl_color_literal_paint",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CurrentColorFromHslColorPaintsText) {
  ExpectHslCurrentColorMatchesLime(
      R"svg(<text x="4" y="40" font-size="32" fill="currentColor" stroke="currentColor"
               text-decoration="underline">Hi</text>)svg",
      "hsl_current_color_text");
}

TEST_F(RendererRegressionTests, CurrentColorKeywordOnColorPropertyInherits) {
  constexpr std::string_view kRect = R"svg(<rect width="64" height="64" fill="currentColor"/>)svg";
  const auto rootActual = RenderColorDocument("color: currentcolor", kRect);
  editor::tests::CompareBitmapToBitmap(rootActual, RenderColorDocument("", kRect),
                                       "root_currentcolor_initial",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(PixelAt(rootActual, 32, 32), testing::ElementsAre(0, 0, 0, 255));

  const auto lime = RenderColorDocument("", R"svg(<rect width="64" height="64" fill="lime"/>)svg");
  for (std::string_view body : {
           R"svg(<g style="color: hsl(120, 100%, 50%)">
                <rect width="64" height="64" style="color: currentcolor" fill="currentColor"/></g>)svg",
           R"svg(<g color="hsl(120, 100%, 50%)"><g color="currentColor">
                <rect width="64" height="64" fill="currentColor"/></g></g>)svg",
       }) {
    SCOPED_TRACE(body);
    const auto actual = RenderColorDocument("color: red", body);
    editor::tests::CompareBitmapToBitmap(actual, lime, "child_currentcolor_inherits",
                                         editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(PixelAt(actual, 32, 32), testing::ElementsAre(0, 255, 0, 255));
  }
}

TEST_F(RendererRegressionTests, CurrentColorFromHslColorResolvesFilterColors) {
  ExpectHslCurrentColorMatchesLime(
      R"svg(<filter id="f" x="0" y="0" width="1" height="1"><feFlood flood-color="currentColor"/>
         </filter><rect x="8" y="8" width="48" height="48" filter="url(#f)"/>)svg",
      "hsl_current_color_flood");
  ExpectHslCurrentColorMatchesLime(
      R"svg(<filter id="f"><feDropShadow dx="4" dy="4" stdDeviation="0"
                                      flood-color="currentColor"/></filter>
         <rect x="8" y="8" width="40" height="40" fill="blue" filter="url(#f)"/>)svg",
      "hsl_current_color_drop_shadow_primitive");
  ExpectHslCurrentColorMatchesLime(
      R"svg(<rect x="8" y="8" width="40" height="40" fill="blue"
               style="filter: drop-shadow(4px 4px 0 currentColor)"/>)svg",
      "hsl_current_color_drop_shadow_function");
  ExpectHslCurrentColorMatchesLime(
      R"svg(<filter id="f" x="0" y="0" width="1" height="1">
           <feDiffuseLighting lighting-color="currentColor" surfaceScale="0">
             <feDistantLight elevation="90"/></feDiffuseLighting></filter>
         <rect x="8" y="8" width="48" height="48" filter="url(#f)"/>)svg",
      "hsl_current_color_lighting");
}

TEST_F(RendererRegressionTests, CurrentColorFromHslColorResolvesStopColor) {
  ExpectHslCurrentColorMatchesLime(
      R"svg(<linearGradient id="g"><stop stop-color="currentColor"/>
           <stop offset="1" stop-color="currentColor" stop-opacity="0.5"/></linearGradient>
         <rect x="8" y="8" width="48" height="48" fill="url(#g)"/>)svg",
      "hsl_current_color_stop");
}

class ClipContourClosureTest : public testing::TestWithParam<std::string_view> {};

TEST_P(ClipContourClosureTest, OpenAndExplicitClosureProduceIdenticalMasks) {
  const std::string data(GetParam());
  SCOPED_TRACE(data);
  const auto render = [](std::string_view path) {
    auto document = instantiateSubtree(
        "<clipPath id='clip'><path d='" + std::string(path) +
            "'/></clipPath><rect width='64' height='64' fill='red' clip-path='url(#clip)'/>",
        {}, Vector2i(64, 64));
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  const auto actual = render(data);
  const auto expected = render(data + "Z");
  editor::tests::CompareBitmapToBitmap(actual, expected, "clip_contour_implicit_close",
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(CurvesAndContours, ClipContourClosureTest,
                         testing::Values("M8 32Q32 0 56 32T8 32",
                                         "M8 32A24 20 0 1 1 56 32A24 20 0 1 1 8 32", "M8 8H56V56H8",
                                         "M8 8H56V56H8 M20 20H44V44H20"));

TEST(ClipContourClosure, NormalOpenStrokeKeepsItsEndpoints) {
  auto actualDocument = instantiateSubtree(
      "<path d='M8 8H48V48' fill='none' stroke='red' stroke-width='8'/>", {}, Vector2i(64, 64));
  auto expectedDocument = instantiateSubtree(
      "<rect x='8' y='4' width='44' height='8' fill='red'/>"
      "<rect x='44' y='4' width='8' height='44' fill='red'/>",
      {}, Vector2i(64, 64));
  const auto actual = RenderDocumentWithBackend(actualDocument, ActiveRendererBackend());
  const auto expected = RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(actual, expected, "clip_closure_preserves_open_stroke",
                                       editor::tests::PixelmatchIdentityParams());
}

// An feImage fragment whose content is filled with the pattern that draws the filtered element: the
// fragment cycle is bounded by the feImage fragment guard. The document must render the same way
// on every draw through one renderer.
constexpr std::string_view kFeImagePatternCycle = R"svg(
  <defs>
    <filter id="f" x="0" y="0" width="1" height="1">
      <feImage href="#r" />
    </filter>
    <rect id="r" width="8" height="8" fill="url(#a)" stroke="black" stroke-width="2" />
  </defs>
  <pattern id="a" patternUnits="userSpaceOnUse" width="8" height="8">
    <rect width="8" height="8" fill="black" filter="url(#f)" />
  </pattern>
  <rect width="16" height="16" fill="url(#a)" />)svg";

TEST_F(RendererRegressionTests, FeImagePatternCycleDrawsTheSameEachTime) {
  SVGDocument document = instantiateSubtree(kFeImagePatternCycle, {}, Vector2i(16, 16));
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
  ASSERT_NE(renderer, nullptr);
  renderer->draw(document);
  const RendererBitmap first = renderer->takeSnapshot();
  ASSERT_FALSE(first.empty());
  renderer->draw(document);
  const RendererBitmap second = renderer->takeSnapshot();
  renderer->draw(document);
  const RendererBitmap third = renderer->takeSnapshot();
  editor::tests::CompareBitmapToBitmap(second, first, "feimage_pattern_cycle_second_draw",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(third, first, "feimage_pattern_cycle_third_draw",
                                       editor::tests::PixelmatchIdentityParams());
}

// Number of `OffscreenFeImage` shadow branches across all hosts in @p document.
std::size_t FeImageBranchCount(SVGDocument& document) {
  std::size_t count = 0;
  for (auto view = document.registry().view<const components::ComputedShadowTreeComponent>();
       const Entity host : view) {
    for (const auto& branch :
         view.get<const components::ComputedShadowTreeComponent>(host).branches) {
      count += branch.branchType == components::ShadowBranchType::OffscreenFeImage ? 1 : 0;
    }
  }
  return count;
}

// Draws @p document three times through one renderer and returns the shadow branch count after
// each draw.
std::vector<std::size_t> FeImageBranchCountsOverThreeDraws(SVGDocument& document) {
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
  std::vector<std::size_t> counts;
  for (int draw = 0; draw < 3; ++draw) {
    renderer->draw(document);
    counts.push_back(FeImageBranchCount(document));
  }
  return counts;
}

// A plain feImage fragment whose target is not in the render tree (it is in `<defs>`).
constexpr std::string_view kFeImageFragment = R"svg(
  <defs>
    <filter id="f" x="0" y="0" width="1" height="1">
      <feImage href="#r" />
    </filter>
    <rect id="r" width="16" height="16" fill="red" />
  </defs>
  <rect width="16" height="16" fill="black" filter="url(#f)" />)svg";

// Drawing an feImage fragment again without a render-tree rebuild reuses the fragment's shadow
// tree: it must not add another shadow branch and more rendering instances on every frame.
TEST_F(RendererRegressionTests, FeImageFragmentRedrawKeepsOneShadowTree) {
  SVGDocument document = instantiateSubtree(kFeImageFragment, {}, Vector2i(16, 16));
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
  ASSERT_NE(renderer, nullptr);
  const auto instanceCount = [&]() {
    return document.registry().view<components::RenderingInstanceComponent>().size();
  };

  renderer->draw(document);
  const RendererBitmap first = renderer->takeSnapshot();
  const std::size_t firstInstances = instanceCount();
  EXPECT_EQ(FeImageBranchCount(document), 1u);
  for (int draw = 2; draw <= 3; ++draw) {
    renderer->draw(document);
    EXPECT_EQ(FeImageBranchCount(document), 1u) << "draw " << draw;
    EXPECT_EQ(instanceCount(), firstInstances) << "draw " << draw;
    editor::tests::CompareBitmapToBitmap(renderer->takeSnapshot(), first,
                                         "feimage_fragment_redraw_" + std::to_string(draw),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// A plain feImage fragment drawn repeatedly renders the same way each time through one renderer,
// and after its target changes it renders the new target: the same image a fresh document with the
// new target gives, rendered by a separate renderer.
TEST_F(RendererRegressionTests, FeImageFragmentRedrawFollowsItsTarget) {
  SVGDocument document = instantiateSubtree(kFeImageFragment, {}, Vector2i(16, 16));
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
  ASSERT_NE(renderer, nullptr);
  renderer->draw(document);
  const RendererBitmap first = renderer->takeSnapshot();
  ASSERT_FALSE(first.empty());
  EXPECT_THAT(PixelAt(first, 8, 8), test::RgbaEq(255, 0, 0, 255));
  renderer->draw(document);
  editor::tests::CompareBitmapToBitmap(renderer->takeSnapshot(), first,
                                       "feimage_fragment_second_draw",
                                       editor::tests::PixelmatchIdentityParams());

  auto target = document.querySelector("#r");
  ASSERT_TRUE(target.has_value());
  target->setAttribute("fill", "blue");
  renderer->draw(document);
  const RendererBitmap mutated = renderer->takeSnapshot();
  EXPECT_THAT(PixelAt(mutated, 8, 8), test::RgbaEq(0, 0, 255, 255));
  EXPECT_EQ(FeImageBranchCount(document), 1u);

  std::string blueMarkup(kFeImageFragment);
  blueMarkup.replace(blueMarkup.find("fill=\"red\""), std::string_view("fill=\"red\"").size(),
                     "fill=\"blue\"");
  SVGDocument fresh = instantiateSubtree(blueMarkup, {}, Vector2i(16, 16));
  editor::tests::CompareBitmapToBitmap(
      mutated, RenderDocumentWithBackend(fresh, ActiveRendererBackend()),
      "feimage_fragment_target_mutation", editor::tests::PixelmatchIdentityParams());
}

// A fragment target that renders nothing (display none, or an empty group) keeps one shadow branch:
// its empty instantiation is remembered instead of repeated every frame.
TEST_F(RendererRegressionTests, FeImageFragmentWithoutContentKeepsOneShadowTree) {
  for (const std::string_view target :
       {std::string_view(R"svg(<rect id="r" width="16" height="16" display="none" />)svg"),
        std::string_view(R"svg(<g id="r" />)svg")}) {
    SVGDocument document = instantiateSubtree(
        std::string(R"svg(<defs><filter id="f" x="0" y="0" width="1" height="1">
          <feImage href="#r" /></filter>)svg") +
            std::string(target) +
            R"svg(</defs><rect width="16" height="16" fill="black" filter="url(#f)" />)svg",
        {}, Vector2i(16, 16));
    EXPECT_THAT(FeImageBranchCountsOverThreeDraws(document), testing::ElementsAre(1u, 1u, 1u))
        << target;
  }
}

// Two hosts sharing one fragment target keep one branch each.
TEST_F(RendererRegressionTests, FeImageFragmentSharedByTwoHostsKeepsOneBranchEach) {
  SVGDocument document = instantiateSubtree(R"svg(
  <defs>
    <filter id="f" x="0" y="0" width="1" height="1"><feImage href="#r" /></filter>
    <rect id="r" width="16" height="16" fill="red" />
  </defs>
  <rect width="8" height="16" fill="black" filter="url(#f)" />
  <rect x="8" width="8" height="16" fill="black" filter="url(#f)" />)svg",
                                            {}, Vector2i(16, 16));
  EXPECT_THAT(FeImageBranchCountsOverThreeDraws(document), testing::ElementsAre(2u, 2u, 2u));
}

// Removing the host rebuilds the render tree, which tears its fragment branch down.
TEST_F(RendererRegressionTests, FeImageFragmentBranchGoesAwayWithItsHost) {
  SVGDocument document = instantiateSubtree(R"svg(
  <defs>
    <filter id="f" x="0" y="0" width="1" height="1"><feImage href="#r" /></filter>
    <rect id="r" width="16" height="16" fill="red" />
  </defs>
  <rect id="host" width="16" height="16" fill="black" filter="url(#f)" />)svg",
                                            {}, Vector2i(16, 16));
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
  renderer->draw(document);
  EXPECT_EQ(FeImageBranchCount(document), 1u);
  auto host = document.querySelector("#host");
  ASSERT_TRUE(host.has_value());
  host->remove();
  renderer->draw(document);
  EXPECT_EQ(FeImageBranchCount(document), 0u);
}

// When the rendering instances are cleared but the shadow trees survive (as a retained update
// that rebuilds only instances does), the fragment branch is rebuilt in place, not duplicated.
TEST_F(RendererRegressionTests, FeImageFragmentBranchIsRebuiltInPlaceAfterInstancesClear) {
  SVGDocument document = instantiateSubtree(R"svg(
  <defs>
    <filter id="f" x="0" y="0" width="1" height="1"><feImage href="#r" /></filter>
    <rect id="r" width="16" height="16" fill="red" />
  </defs>
  <rect id="host" width="16" height="16" fill="black" filter="url(#f)" />)svg",
                                            {}, Vector2i(16, 16));
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
  renderer->draw(document);
  ASSERT_EQ(FeImageBranchCount(document), 1u);

  Registry& registry = document.registry();
  const Entity host = document.querySelector("#host")->entityHandle().entity();
  const Entity target = document.querySelector("#r")->entityHandle().entity();
  auto& renderingContext = registry.ctx().get<components::RenderingContext>();
  for (int round = 0; round < 3; ++round) {
    registry.clear<components::RenderingInstanceComponent>();
    const auto rebuilt = renderingContext.createFeImageShadowTree(host, target, false);
    EXPECT_TRUE(rebuilt.has_value()) << "round " << round;
    EXPECT_EQ(FeImageBranchCount(document), 1u) << "round " << round;
  }
}

// Fragment instances are drawn only into their fragment; rectangle queries must not return them.
TEST_F(RendererRegressionTests, FeImageFragmentInstancesAreNotReturnedByRectQueries) {
  SVGDocument document = instantiateSubtree(kFeImageFragment, {}, Vector2i(16, 16));
  auto& renderingContext = [&]() -> components::RenderingContext& {
    Registry& registry = document.registry();
    if (!registry.ctx().contains<components::RenderingContext>()) {
      registry.ctx().emplace<components::RenderingContext>(registry);
    }
    return registry.ctx().get<components::RenderingContext>();
  }();
  const Box2d canvas = Box2d::FromXYWH(0, 0, 16, 16);
  const std::vector<Entity> beforeDraw = renderingContext.findIntersectingRect(canvas);
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
  for (int draw = 0; draw < 3; ++draw) {
    renderer->draw(document);
  }
  EXPECT_THAT(renderingContext.findIntersectingRect(canvas), testing::ElementsAreArray(beforeDraw));
}

// Removing a presentation attribute through the DOM renders like a document authored without it:
// the rect inherits its group's fill again instead of taking the initial black.
TEST_F(RendererRegressionTests, RemovedFillPresentationAttributeInheritsAgain) {
  SVGDocument document = instantiateSubtree(
      "<g fill='red'><rect id='t' x='4' y='4' width='8' height='8' fill='blue'/></g>", {},
      Vector2i(16, 16));
  (void)RenderDocumentWithActiveBackend(document);
  std::optional<SVGElement> target = document.querySelector("#t");
  ASSERT_THAT(target, testing::Optional(testing::_));
  target->removeAttribute("fill");

  SVGDocument fresh = instantiateSubtree(
      "<g fill='red'><rect x='4' y='4' width='8' height='8'/></g>", {}, Vector2i(16, 16));
  const RendererBitmap expected = RenderDocumentWithActiveBackend(fresh);
  AssertVisibleFixture(expected, "removed_fill_oracle");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document), expected,
                                       "removed_fill_inherits",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Parses \p body into a 200x200 document with the hermetic test fonts.
SVGDocument BitmapGlyphDocument(std::string_view body) {
  SVGDocument document = instantiateSubtree(body, parser::SVGParser::Options(), Vector2i(200, 200));
  RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
  return document;
}

/**
 * One `<image>` for each bitmap glyph of the text element #emoji in \p body, drawing the strike the
 * font reports for that glyph. The placement is composed here, independently of the renderers:
 * the glyph origin comes from the text layout, and the strike's bearings and scale from the font,
 * so each image is `translate(origin) rotate(r) translate(-origin)` applied after
 * `translate(origin.x + bearingX, origin.y - bearingY) scale(strikeScale)`, resampled as an image
 * with `image-rendering: auto` is.
 */
std::vector<std::string> BitmapGlyphImages(std::string_view body) {
  SVGDocument document = BitmapGlyphDocument(body);
  // Rendering prepares the text engine and the layout.
  (void)RenderDocumentWithBackend(document, RendererBackend::TinySkia);
  auto access = document.writeAccess();
  const auto element = document.querySelector("#emoji");
  EXPECT_THAT(element, testing::Ne(std::nullopt));
  if (!element) {
    return {};
  }
  TextEngine& engine = document.registry().ctx().get<TextEngine>();
  const auto& geometry = engine.ensureComputedTextGeometryComponent(element->entityHandle());
  std::vector<std::string> images;
  for (const TextRun& run : geometry.runs) {
    for (const TextGlyph& glyph : run.glyphs) {
      const FontHandle face = glyph.font ? glyph.font : run.font;
      if (glyph.glyphIndex == 0 || !engine.isBitmapOnly(face)) {
        continue;
      }
      auto bitmap = engine.bitmapGlyph(face, glyph.glyphIndex,
                                       engine.scaleForPixelHeight(face, run.usedFontSizePx));
      EXPECT_THAT(bitmap, testing::Ne(std::nullopt));
      if (!bitmap) {
        continue;
      }
      UnpremultiplyRgbaInPlace(bitmap->rgbaPixels);
      const std::vector<uint8_t> png = RendererImageIO::writeRgbaPixelsToPngMemory(
          bitmap->rgbaPixels, bitmap->width, bitmap->height);
      std::ostringstream image;
      image << std::setprecision(17) << "<image width='" << bitmap->width << "' height='"
            << bitmap->height << "' preserveAspectRatio='none' image-rendering='auto' "
            << "transform='translate(" << glyph.xPosition << " " << glyph.yPosition << ") rotate("
            << glyph.rotateDegrees << ") translate(" << -glyph.xPosition << " " << -glyph.yPosition
            << ") translate(" << glyph.xPosition + bitmap->bearingX << " "
            << glyph.yPosition - bitmap->bearingY << ") scale(" << bitmap->scale
            << ")' href='data:image/png;base64," << EncodeBase64Data(png) << "'/>";
      images.push_back(image.str());
    }
  }
  return images;
}

/// Renders \p body with \p backend.
RendererBitmap RenderBitmapGlyphScene(std::string_view body, RendererBackend backend) {
  SVGDocument document = BitmapGlyphDocument(body);
  return RenderDocumentWithBackend(document, backend);
}

/// Removing the emoji from a scene changes far more pixels than any glyph edge could, so a scene
/// that changes by more than this depends on its strikes.
constexpr int kMinimumEmojiPixels = 1000;

// At its native strike size and an integer origin, a bitmap glyph's texels land on whole pixels,
// so both renderers draw it pixel for pixel.
TEST_F(RendererRegressionTests, BitmapGlyphAtItsNativeStrikeMatchesSoftwareRenderer) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  constexpr std::string_view kScene =
      R"svg(<text id="emoji" x="20" y="150" font-family="Noto Color Emoji" font-size="109">&#x1F600;</text>)svg";
  const RendererBitmap expected = RenderBitmapGlyphScene(kScene, RendererBackend::TinySkia);
  AssertVisibleFixture(expected, "native_strike_cpu_visible");
  editor::tests::CompareBitmapToBitmap(RenderBitmapGlyphScene(kScene, RendererBackend::Geode),
                                       expected, "native_strike",
                                       editor::tests::PixelmatchIdentityParams());
}

// A span's opacity scales the premultiplied texels of the bitmap glyphs drawn over it.
TEST_F(RendererRegressionTests, BitmapGlyphUnderSpanOpacityMatchesSoftwareRenderer) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
    GTEST_SKIP() << "Requires the Geode backend";
  }
  constexpr std::string_view kHalfOpacity =
      R"svg(<text id="emoji" x="20" y="150" font-family="Noto Color Emoji" font-size="109"><tspan opacity="0.5">&#x1F600;</tspan></text>)svg";
  constexpr std::string_view kFullOpacity =
      R"svg(<text id="emoji" x="20" y="150" font-family="Noto Color Emoji" font-size="109"><tspan>&#x1F600;</tspan></text>)svg";
  constexpr std::string_view kWithoutEmoji =
      R"svg(<text id="emoji" x="20" y="150" font-family="Noto Color Emoji" font-size="109"><tspan opacity="0.5"></tspan></text>)svg";
  const RendererBitmap expected = RenderBitmapGlyphScene(kHalfOpacity, RendererBackend::TinySkia);
  AssertVisibleFixture(expected, "span_opacity_cpu_visible");
  // The renderers round the product of a texel's premultiplied color and the span opacity
  // differently, so a premultiplied channel can differ between them by a level. The allowance is
  // the renderer suite's default per-pixel threshold, which covers that rounding, and no pixel may
  // exceed it.
  editor::tests::CompareBitmapToBitmap(
      RenderBitmapGlyphScene(kHalfOpacity, RendererBackend::Geode), expected, "span_opacity",
      editor::tests::ApprovedPixelToleranceParams(/*threshold=*/0.02f, /*maxMismatchedPixels=*/0,
                                                  /*includeAntiAliasing=*/true));
  for (const RendererBackend backend : {RendererBackend::Geode, RendererBackend::TinySkia}) {
    SCOPED_TRACE(RendererBackendName(backend));
    const RendererBitmap halfOpacity = RenderBitmapGlyphScene(kHalfOpacity, backend);
    EXPECT_THAT(IdentityMismatchCount(halfOpacity, RenderBitmapGlyphScene(kWithoutEmoji, backend),
                                      "span_opacity_emoji_removed"),
                testing::Gt(kMinimumEmojiPixels));
    // The opacity applies: the strike at full opacity differs nearly everywhere it covers.
    EXPECT_THAT(IdentityMismatchCount(halfOpacity, RenderBitmapGlyphScene(kFullOpacity, backend),
                                      "span_opacity_applied"),
                testing::Gt(kMinimumEmojiPixels));
  }
}

// Color emoji in the vendored Noto Color Emoji are bitmap strikes. Each scene renders the emoji
// text and, on the same renderer, the same strikes drawn as `<image>` elements placed from the
// font's metrics (\ref BitmapGlyphImages), with the scene's other content alongside. Both the
// active renderer and the software renderer must draw them identically.
TEST_F(RendererRegressionTests, BitmapGlyphsMatchTheirStrikesDrawnAsImages) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  struct Scene {
    std::string_view label;
    std::string text;
    /// Builds the reference scene from the strike images, or the scene without emoji from none.
    std::function<std::string(const std::vector<std::string>&)> reference;
  };
  const auto all = [](const std::vector<std::string>& images) {
    std::string result;
    for (const std::string& image : images) {
      result += image;
    }
    return result;
  };
  constexpr std::string_view kClip =
      R"svg(<clipPath id="clip"><circle cx="100" cy="100" r="60"/></clipPath>)svg";
  // Noto Color Emoji maps the space to an empty glyph with the emoji's advance, so a run of spaces
  // carries the decorations an emoji run of the same length carries.
  constexpr std::string_view kDecorated =
      R"svg(x="20" y="120" font-family="Noto Color Emoji" font-size="48" fill="#2040e0" xml:space="preserve")svg";
  constexpr std::string_view kUnderline = R"svg( style="text-decoration:underline")svg";
  const std::vector<Scene> scenes = {
      {"scaled_strike",
       R"svg(<text id="emoji" x="12" y="120" font-family="Noto Color Emoji" font-size="48">&#x1F600;&#x1F601;&#x1F602;</text>)svg",
       all},
      // Well above the 109 ppem strike, so the strike is upscaled.
      {"upscaled_strike",
       R"svg(<text id="emoji" x="8" y="160" font-family="Noto Color Emoji" font-size="140">&#x1F600;</text>)svg",
       all},
      {"rotated_under_transform",
       R"svg(<g transform="translate(15 9) scale(1.25 0.75)"><text id="emoji" x="20" y="150" font-family="Noto Color Emoji" font-size="40" rotate="30 -15">&#x1F600;&#x1F923;</text></g>)svg",
       [all](const std::vector<std::string>& images) {
         return R"svg(<g transform="translate(15 9) scale(1.25 0.75)">)svg" + all(images) + "</g>";
       }},
      {"clip",
       std::string(kClip) +
           R"svg(<text id="emoji" x="20" y="130" font-family="Noto Color Emoji" font-size="56" clip-path="url(#clip)">&#x1F600;&#x1F601;&#x1F602;</text>)svg",
       [all, kClip](const std::vector<std::string>& images) {
         return std::string(kClip) + R"svg(<g clip-path="url(#clip)">)svg" + all(images) + "</g>";
       }},
      {"decorations",
       "<text id='emoji' " + std::string(kDecorated) + std::string(kUnderline) +
           R"svg(><tspan style="text-decoration:line-through">&#x1F600;&#x1F601;</tspan></text>)svg",
       [all, kDecorated, kUnderline](const std::vector<std::string>& images) {
         // The underline paints beneath the glyphs and the line-through above them.
         return "<text " + std::string(kDecorated) + std::string(kUnderline) +
                "><tspan>  </tspan></text>" + all(images) + "<text " + std::string(kDecorated) +
                R"svg(><tspan style="text-decoration:line-through">  </tspan></text>)svg";
       }},
      {"no_fill",
       R"svg(<text id="emoji" x="12" y="120" font-family="Noto Color Emoji" font-size="48" fill="none">&#x1F600;&#x1F601;</text>)svg",
       all},
      {"transparent_span_fill",
       R"svg(<text id="emoji" x="12" y="120" font-family="Noto Color Emoji" font-size="48" fill="#2040e0"><tspan fill="transparent">&#x1F600;&#x1F601;</tspan></text>)svg",
       all},
  };
  for (const Scene& scene : scenes) {
    SCOPED_TRACE(scene.label);
    const std::vector<std::string> images = BitmapGlyphImages(scene.text);
    ASSERT_THAT(images, testing::Not(testing::IsEmpty()));
    const std::string withoutEmoji = scene.reference({});
    for (const RendererBackend backend : {ActiveRendererBackend(), RendererBackend::TinySkia}) {
      SCOPED_TRACE(RendererBackendName(backend));
      editor::tests::CompareBitmapToBitmap(RenderBitmapGlyphScene(scene.text, backend),
                                           RenderBitmapGlyphScene(scene.reference(images), backend),
                                           "bitmap_glyph_" +
                                               std::string(RendererBackendName(backend)) + "_" +
                                               std::string(scene.label),
                                           editor::tests::PixelmatchIdentityParams());
      EXPECT_THAT(IdentityMismatchCount(RenderBitmapGlyphScene(scene.text, backend),
                                        RenderBitmapGlyphScene(withoutEmoji, backend),
                                        "bitmap_glyph_removed_" + std::string(scene.label)),
                  testing::Gt(kMinimumEmojiPixels));
    }
  }
}

// A draw budget that the gradient's stops reject partway through a text draw stops the draw before
// the next bitmap glyph is decoded, as it stops every other glyph.
TEST_F(RendererRegressionTests, TinySkiaGradientRejectionStopsBitmapGlyphDecode) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  SVGDocument document = BitmapGlyphDocument(
      R"svg(<linearGradient id="g"><stop stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient>
            <text x="12" y="120" font-family="Noto Color Emoji" font-size="48" fill="url(#g)">&#x1F600;&#x1F601;&#x1F602;</text>)svg");
  RendererTinySkia renderer;
  renderer.setGradientStopBudgetForTesting(1);
  renderer.draw(document);
  const RendererResourceStats stats = renderer.resourceStats();
  EXPECT_THAT(stats.drawBudgetRejected, testing::IsTrue());
  EXPECT_THAT(stats.textUniqueOutlines, testing::Eq(1u));
}

// A bitmap-only fallback face draws an emoji inside a run of outline glyphs; the outline glyphs
// keep their positions, which the reference repeats with text elements of their own.
TEST_F(RendererRegressionTests, BitmapGlyphOfAFallbackFaceMatchesItsStrikeDrawnAsAnImage) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  constexpr std::string_view kScene =
      R"svg(<text id="emoji" x="10" y="120" font-family="Noto Sans, Noto Color Emoji" font-size="40" fill="#208040">A&#x1F600;B</text>)svg";
  const std::vector<std::string> images = BitmapGlyphImages(kScene);
  ASSERT_THAT(images, testing::SizeIs(1));
  double bPosition = 0.0;
  {
    SVGDocument document = BitmapGlyphDocument(kScene);
    (void)RenderDocumentWithBackend(document, RendererBackend::TinySkia);
    auto access = document.writeAccess();
    const auto element = document.querySelector("#emoji");
    ASSERT_THAT(element, testing::Ne(std::nullopt));
    const auto& geometry =
        document.registry().ctx().get<TextEngine>().ensureComputedTextGeometryComponent(
            element->entityHandle());
    ASSERT_THAT(geometry.runs, testing::Not(testing::IsEmpty()));
    ASSERT_THAT(geometry.runs.back().glyphs, testing::Not(testing::IsEmpty()));
    bPosition = geometry.runs.back().glyphs.back().xPosition;
  }
  std::ostringstream outlines;
  outlines
      << std::setprecision(17)
      << R"svg(<text x="10" y="120" font-family="Noto Sans" font-size="40" fill="#208040">A</text>)svg"
      << "<text x='" << bPosition
      << R"svg(' y="120" font-family="Noto Sans" font-size="40" fill="#208040">B</text>)svg";
  const RendererBitmap actual = RenderTextOpacityCase(kScene);
  editor::tests::CompareBitmapToBitmap(actual, RenderTextOpacityCase(outlines.str() + images[0]),
                                       "bitmap_glyph_fallback_face",
                                       editor::tests::PixelmatchIdentityParams());
  for (const RendererBackend backend : {ActiveRendererBackend(), RendererBackend::TinySkia}) {
    SCOPED_TRACE(RendererBackendName(backend));
    EXPECT_THAT(IdentityMismatchCount(RenderBitmapGlyphScene(kScene, backend),
                                      RenderBitmapGlyphScene(outlines.str(), backend),
                                      "bitmap_glyph_removed_fallback_face"),
                testing::Gt(500));
  }
}

TEST_F(RendererRegressionTests, GifImageUncoveredFirstFramePixelsRemainTransparent) {
  // 8x8 GIF with nonzero background color index 1 (pure red) and a 4x4 opaque green first frame
  // at (0, 0). Uncovered pixels must remain transparent so the yellow SVG backdrop shows through.
  std::vector<uint8_t> gif = {
      'G',  'I', 'F', '8', '9', 'a',              // Signature
      8,    0,   8,   0,                          // Logical screen 8x8
      0x81, 1,   0,                               // Global table (4 entries), background index 1
      0,    0,   0,                               // Index 0: black
      255,  0,   0,                               // Index 1: red
      0,    255, 0,                               // Index 2: green
      0,    0,   255,                             // Index 3: blue
      0x2C, 0,   0,   0,   0,   4,   0, 4, 0, 0,  // 4x4 frame at (0, 0)
  };
  std::vector<uint8_t> packed;
  uint32_t bits = 0;
  int bitCount = 0;
  const auto pushCode = [&](uint32_t code) {
    bits |= code << bitCount;
    bitCount += 3;
    while (bitCount >= 8) {
      packed.push_back(static_cast<uint8_t>(bits & 0xFFu));
      bits >>= 8;
      bitCount -= 8;
    }
  };
  for (int i = 0; i < 16; ++i) {
    pushCode(4);
    pushCode(2);
  }
  pushCode(5);
  if (bitCount > 0) {
    packed.push_back(static_cast<uint8_t>(bits & 0xFFu));
  }
  gif.push_back(2);
  gif.push_back(static_cast<uint8_t>(packed.size()));
  gif.insert(gif.end(), packed.begin(), packed.end());
  gif.push_back(0);
  gif.push_back(0x3B);

  const std::string gifDataUrl = "data:image/gif;base64," + EncodeBase64Data(gif);
  SVGDocument actualDocument =
      ParseSvg(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="rgb(255, 255, 0)"/>
        <image x="0" y="0" width="8" height="8" href=")svg") +
               gifDataUrl + R"svg("/></svg>)svg");
  SVGDocument expectedDocument = ParseSvg(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="rgb(255, 255, 0)"/>
        <rect x="0" y="0" width="4" height="4" fill="rgb(0, 255, 0)"/>
      </svg>)svg");

  const RendererBitmap actual = RenderDocumentWithBackend(actualDocument, ActiveRendererBackend());
  const RendererBitmap expected =
      RenderDocumentWithBackend(expectedDocument, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(actual, expected, "gif_image_uncovered_pixels_transparent",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, PatternTileContentIsNotCulledAgainstTheCanvas) {
  struct Case {
    std::string name;
    std::string pattern;  ///< Tile size and transform.
    std::string content;  ///< Child of the pattern.
    std::string expected;
  };
  const std::vector<Case> cases = {
      {"beyond_the_canvas_size", "width='1000' height='1000' patternTransform='scale(0.06)'",
       "<rect x='500' width='500' height='1000' fill='green'/>",
       "<rect x='30' width='30' height='60' fill='green'/>"},
      {"smaller_than_a_quarter_unit", "width='1' height='1' patternTransform='scale(60)'",
       "<rect width='0.2' height='0.2' fill='green'/>",
       "<rect width='12' height='12' fill='green'/>"},
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const Case& testCase : cases) {
      SCOPED_TRACE(testCase.name +
                   (backend == RendererBackend::TinySkia ? " TinySkia" : " active backend"));
      const auto draw = [backend](const std::string& content) {
        SVGDocument document = ParseSvg(
            "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>" + content + "</svg>");
        return RenderDocumentWithBackend(document, backend);
      };
      const RendererBitmap expected = draw(testCase.expected);
      AssertVisibleFixture(expected, "pattern_tile_culling_expected");
      const RendererBitmap actual =
          draw("<pattern id='p' patternUnits='userSpaceOnUse' " + testCase.pattern + ">" +
               testCase.content + "</pattern><rect width='60' height='60' fill='url(#p)'/>");
      editor::tests::CompareBitmapToBitmap(actual, expected,
                                           "pattern_tile_culling_" + testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// A pattern tile of `size` user units in a drawing that shows `view` by `view` user units.
struct LargePatternTileCase {
  std::string name;
  int size;
  int view;
};

// A tile larger than the raster limit is drawn.
TEST_F(RendererRegressionTests, LargePatternTilesAreDrawn) {
  const std::vector<LargePatternTileCase> cases = {
      {"below_the_limit", 2040, 6000},         {"small_on_the_device", 2050, 6000},
      {"one_tile_fills_the_view", 6000, 6000}, {"large_on_the_device", 3000, 60},
      {"far_over_the_limit", 100000, 60},
  };
  const auto draw = [](const LargePatternTileCase& testCase, std::string_view content,
                       std::string_view fill, RendererBackend backend) {
    const std::string size = std::to_string(testCase.size);
    const std::string view = std::to_string(testCase.view);
    SVGDocument document = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60' viewBox='0 0 " + view +
        " " + view + "'><pattern id='p' patternUnits='userSpaceOnUse' width='" + size +
        "' height='" + size + "'>" + std::string(content) + "</pattern><rect width='" + view +
        "' height='" + view + "' fill='" + std::string(fill) + "'/></svg>");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const LargePatternTileCase& testCase : cases) {
      SCOPED_TRACE(testCase.name +
                   (backend == RendererBackend::TinySkia ? " TinySkia" : " active backend"));
      const RendererBitmap expected = draw(testCase, "", "green", backend);
      AssertVisibleFixture(expected, "large_pattern_tile_expected");
      editor::tests::CompareBitmapToBitmap(
          draw(testCase, "<rect width='100000' height='100000' fill='green'/>", "url(#p) red",
               backend),
          expected, "large_pattern_tile_" + testCase.name,
          editor::tests::PixelmatchIdentityParams());
    }

    // The content keeps its place in the tile.
    const RendererBitmap halves = draw({"halves", 3000, 60},
                                       "<rect width='30' height='60' fill='green'/>"
                                       "<rect x='30' width='30' height='60' fill='blue'/>",
                                       "url(#p) red", backend);
    SVGDocument expectedHalvesDoc = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
        "<rect width='30' height='60' fill='green'/>"
        "<rect x='30' width='30' height='60' fill='blue'/></svg>");
    const RendererBitmap expectedHalves = RenderDocumentWithBackend(expectedHalvesDoc, backend);
    AssertVisibleFixture(expectedHalves, "large_pattern_tile_halves_expected");
    editor::tests::CompareBitmapToBitmap(halves, expectedHalves, "large_pattern_tile_halves",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, LargePatternTilesLeaveRoomForTheRestOfTheFrame) {
  const auto draw = [](std::string_view large, std::string_view small, RendererBackend backend) {
    const std::string largeRect =
        "<rect width='30' height='30' fill='" + std::string(large) + "'/>";
    SVGDocument document = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
        "<pattern id='large' patternUnits='userSpaceOnUse' width='3000' height='3000'>"
        "<rect width='3000' height='3000' fill='green'/></pattern>"
        "<pattern id='small' patternUnits='userSpaceOnUse' width='10' height='10'>"
        "<rect width='10' height='10' fill='blue'/></pattern>"
        "<clipPath id='c'><path d='M30 0h30v15z'/></clipPath>" +
        largeRect + largeRect + largeRect + largeRect +
        "<rect y='30' width='30' height='30' fill='" + std::string(small) +
        "'/><g clip-path='url(#c)'><rect x='30' width='30' height='30' fill='purple'/></g>"
        "<g opacity='0.5'><rect x='30' y='30' width='30' height='30'/></g></svg>");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    SCOPED_TRACE(backend == RendererBackend::TinySkia ? "TinySkia" : "active backend");
    const RendererBitmap expected = draw("green", "blue", backend);
    AssertVisibleFixture(expected, "large_pattern_tiles_frame_expected");
    editor::tests::CompareBitmapToBitmap(draw("url(#large) red", "url(#small) red", backend),
                                         expected, "large_pattern_tiles_frame",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, LargePatternTileKeepsItsFirstPixels) {
  const auto draw = [](std::string_view shape, RendererBackend backend) {
    SVGDocument document = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
        "<pattern id='p' patternUnits='userSpaceOnUse' width='100000' height='100000'>"
        "<rect width='30' height='60' fill='green'/></pattern>" +
        std::string(shape) + "</svg>");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    SCOPED_TRACE(backend == RendererBackend::TinySkia ? "TinySkia" : "active backend");
    const RendererBitmap expected = draw("<rect width='30' height='60' fill='green'/>", backend);
    AssertVisibleFixture(expected, "large_pattern_tile_edge_expected");
    editor::tests::CompareBitmapToBitmap(
        draw("<rect width='60' height='60' fill='url(#p) red'/>", backend), expected,
        "large_pattern_tile_edge", editor::tests::PixelmatchIdentityParams());
  }
}

// The view shows the same part of the tile whether the tile ends just outside it or far away,
// so the size at which only the visible part is rasterized must not change a pixel. Slanted edges
// end inside the view, and both sizes are a whole number of raster pixels.
TEST_F(RendererRegressionTests, LargePatternTileMatchesASmallerTile) {
  struct Case {
    std::string name;
    std::string pattern;  ///< Pattern attributes besides its size. `SIZE` is the size.
    std::string content;
    std::string shape;
  };
  const std::string arrow = "<path d='M10 10L35 18L18 35z' fill='green' stroke='blue'/>";
  const std::string rect = "<rect width='60' height='60' fill='url(#p) red'/>";
  const std::vector<Case> cases = {
      {"turned_and_skewed", "height='SIZE' patternTransform='matrix(0.6 0.8 1 0 0 0)'", arrow,
       rect},
      {"tile_corner_in_view", "height='SIZE' x='15' y='15'", arrow, rect},
      {"content_over_the_edge", "height='SIZE' x='30' y='30'",
       "<rect x='-10' y='-10' width='20' height='20' fill='green'/>", rect},
      {"small_on_one_axis", "height='7'", "<circle cx='20' cy='3' r='3' fill='green'/>", rect},
      {"stroke", "height='SIZE'", arrow,
       "<path d='M10 50L30 10L50 50' fill='none' stroke='url(#p) red' stroke-width='15'/>"},
      {"filtered_shape", "height='SIZE'", arrow,
       "<rect x='10' y='10' width='40' height='40' fill='url(#p) red' filter='url(#blur)'/>"},
      {"filtered_content", "height='SIZE'", "<g filter='url(#blur)'>" + arrow + "</g>", rect},
      {"nested", "height='SIZE' x='15'", "<rect width='40' height='40' fill='url(#inner) red'/>",
       rect},
      {"filled_text", "height='SIZE'",
       "<rect width='60' height='30' fill='green'/>"
       "<rect y='30' width='60' height='30' fill='blue'/>",
       "<text x='5' y='42' font-family='Noto Sans' font-size='32' fill='url(#p) red'>Ab</text>"},
      {"text_content", "height='SIZE' x='10' y='10'",
       "<text x='4' y='32' font-family='Noto Sans' font-size='24' fill='green'>Ab</text>", rect},
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const Case& testCase : cases) {
      SCOPED_TRACE(testCase.name +
                   (backend == RendererBackend::TinySkia ? " TinySkia" : " active backend"));
      const auto draw = [&](const std::string& size) {
        std::string source =
            "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
            "<filter id='blur'><feGaussianBlur stdDeviation='2'/></filter>"
            "<pattern id='inner' patternUnits='userSpaceOnUse' width='SIZE' height='SIZE' "
            "x='5'>" +
            arrow + "</pattern><pattern id='p' patternUnits='userSpaceOnUse' width='SIZE' " +
            testCase.pattern + ">" + testCase.content + "</pattern>" + testCase.shape + "</svg>";
        for (std::size_t at = 0; (at = source.find("SIZE", at)) != std::string::npos;) {
          source.replace(at, 4, size);
        }
        SVGDocument document = ParseSvg(source);
        RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
        return RenderDocumentWithBackend(document, backend);
      };
      const RendererBitmap expected = draw("2000");
      AssertVisibleFixture(expected, "large_pattern_tile_variant_expected");
      editor::tests::CompareBitmapToBitmap(draw("100000"), expected,
                                           "large_pattern_tile_" + testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// Inside a filtered group the surface does not bound what a paint can show, so the reach of the
// stroke has to.
// Round joins keep that reach small enough for the full resolution, so the colors meet exactly.
TEST_F(RendererRegressionTests, LargePatternTileCoversStrokesInAFilteredGroup) {
  struct Case {
    std::string name;
    std::string shape;  ///< Element with the paint `PAINT`.
  };
  const std::vector<Case> cases = {
      {"line", "<path d='M12 30H48' stroke='PAINT' stroke-width='16' stroke-linejoin='round'/>"},
      {"markers",
       "<path d='M12 29H48V31H12z' fill='none' stroke='PAINT' stroke-width='14' "
       "stroke-linejoin='round' marker-start='url(#m)'/>"},
      {"text",
       "<text x='28' y='36' font-family='Noto Sans' font-size='16' fill='none' "
       "stroke='PAINT' stroke-width='20' stroke-linejoin='round'>l</text>"},
      {"span",
       "<text x='28' y='36' font-family='Noto Sans' font-size='16' fill='none' stroke='PAINT'>"
       "<tspan stroke-width='20' stroke-linejoin='round'>l</tspan></text>"},
      {"stroke_of_a_copy",
       "<defs><text id='t' x='28' y='36' font-family='Noto Sans' font-size='16' fill='none' "
       "stroke='PAINT'>l</text></defs>"
       "<use href='#t' stroke-width='20' stroke-linejoin='round'/>"},
      {"copy_in_a_larger_viewport",
       "<defs><svg viewBox='0 0 15 15'><text id='t' x='28' y='36' font-family='Noto Sans' "
       "font-size='16' fill='none' stroke='PAINT' stroke-width='35%' stroke-linejoin='round'>l"
       "</text></svg></defs><use href='#t'/>"},
      {"span_of_a_copy",
       "<defs><text id='t' x='28' y='36' font-family='Noto Sans' font-size='16' fill='none' "
       "stroke='PAINT'><tspan stroke-width='20' stroke-linejoin='round'>l</tspan></text></defs>"
       "<use href='#t'/>"},
  };
  const auto draw = [](std::string shape, std::string_view paint, RendererBackend backend) {
    const std::string content =
        "<rect width='30' height='30' fill='green'/><rect x='30' width='30' height='30'/>"
        "<rect y='30' width='30' height='30' fill='blue'/>"
        "<rect x='30' y='30' width='30' height='30' fill='orange'/></pattern>";
    shape.replace(shape.find("PAINT"), 5, paint);
    SVGDocument document = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
        "<filter id='f' filterUnits='userSpaceOnUse' x='0' y='0' width='60' height='60'>"
        "<feOffset/></filter>"
        "<marker id='m' markerUnits='userSpaceOnUse' markerWidth='4' markerHeight='4'>"
        "<rect width='4' height='4' fill='purple'/></marker>"
        "<pattern id='small' patternUnits='userSpaceOnUse' width='2000' height='2000'>" +
        content + "<pattern id='large' patternUnits='userSpaceOnUse' width='3000' height='3000'>" +
        content + "<g filter='url(#f)'>" + shape + "</g></svg>");
    RegisterFontsFromDirectoryForTesting(document, ResvgResourceRoot() / "fonts");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const Case& testCase : cases) {
      SCOPED_TRACE(testCase.name +
                   (backend == RendererBackend::TinySkia ? " TinySkia" : " active backend"));
      const RendererBitmap expected = draw(testCase.shape, "url(#small) red", backend);
      AssertVisibleFixture(expected, "large_pattern_tile_filtered_stroke_expected");
      editor::tests::CompareBitmapToBitmap(draw(testCase.shape, "url(#large) red", backend),
                                           expected,
                                           "large_pattern_tile_filtered_stroke_" + testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, LargePatternTilesMeetWithoutASeam) {
  const auto draw = [](std::string_view fill, RendererBackend backend) {
    SVGDocument document = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
        "<pattern id='p' patternUnits='userSpaceOnUse' x='29.3' y='30.6' width='3000.3' "
        "height='2999.7'><rect width='4000' height='4000' fill='green'/></pattern>"
        "<rect width='60' height='60' fill='" +
        std::string(fill) + "'/></svg>");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    SCOPED_TRACE(backend == RendererBackend::TinySkia ? "TinySkia" : "active backend");
    const RendererBitmap expected = draw("green", backend);
    AssertVisibleFixture(expected, "large_pattern_tile_seam_expected");
    editor::tests::CompareBitmapToBitmap(draw("url(#p) red", backend), expected,
                                         "large_pattern_tile_seam",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, PartialDrawOfALargePatternTileMatchesAFullDraw) {
  SVGDocument document = ParseSvg(
      "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
      "<pattern id='p' patternUnits='userSpaceOnUse' x='-20.3' width='3000.3' height='7000.7' "
      "patternTransform='rotate(20)'><path d='M5 5L70 20L20 70z' fill='green' stroke='blue'/>"
      "</pattern><rect id='shape' width='60' height='60' fill='url(#p) red'/></svg>");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  const std::optional<SVGElement> shape = document.querySelector("#shape");
  ASSERT_THAT(shape, testing::Ne(std::nullopt));
  const Entity entity = shape->unsafeEntityHandle().entity();
  const RenderViewport viewport{Vector2d(60.0, 60.0)};
  const Vector2i origin(21, 13);
  const Vector2i size(9, 17);
  const Box2d damage = Box2d::FromXYWH(origin.x, origin.y, size.x, size.y);

  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    SCOPED_TRACE(backend == RendererBackend::TinySkia ? "TinySkia" : "active backend");
    const auto draw = [&](const Box2d& bounds) {
      const std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(backend);
      RendererDriver driver(*renderer);
      renderer->beginFrame(viewport);
      EXPECT_THAT(driver.drawEntityRangeIntoCurrentFrameInterruptibly(
                      document.registry(), entity, entity, viewport, Transform2d(), bounds, {}),
                  testing::IsTrue());
      renderer->endFrame();
      return renderer->takeSnapshot();
    };
    const RendererBitmap full = draw(Box2d::WithSize(viewport.size));
    const RendererBitmap part = draw(damage);
    AssertVisibleFixture(full, "large_pattern_tile_full_draw");
    editor::tests::CompareBitmapToBitmap(editor::tests::CropBitmap(part, origin, size),
                                         editor::tests::CropBitmap(full, origin, size),
                                         "large_pattern_tile_partial_draw",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// A drawing whose `HIDDEN` places take an attribute that must have no effect.
struct DisplayNoneReferenceCase {
  std::string name;
  std::string svg;
};

// SVG 2 sections 13.7.1 and 14.1: markers and paint servers can be referenced even when `display`
// on the element or on an ancestor is `none`.
TEST_F(RendererRegressionTests, DisplayNonePatternAndMarkerStayReferencable) {
  const std::string pattern =
      R"(<pattern id="p" HIDDEN patternUnits="userSpaceOnUse" width="10" height="10">)"
      R"(<rect width="6" height="10" fill="green"/></pattern>)";
  const std::string marker =
      R"(<marker id="m" HIDDEN markerUnits="userSpaceOnUse" markerWidth="12" markerHeight="12")"
      R"( refX="6" refY="6"><rect width="12" height="12" fill="green"/></marker>)";
  const std::string line = R"(<path d="M10 30H50" fill="none" stroke="black" stroke-width="2")"
                           R"svg( marker-start="url(#m)" marker-end="url(#m)"/>)svg";
  const std::string effects =
      R"(<filter id="f"><feOffset dx="0"/></filter>)"
      R"(<mask id="k"><rect width="60" height="60" fill="white"/></mask>)"
      R"(<clipPath id="c" clipPathUnits="objectBoundingBox"><rect width="1" height="0.5"/>)"
      R"(</clipPath>)";
  const auto withEffect = [&effects](std::string svg, std::string_view effect) {
    svg.insert(svg.find("HIDDEN"), std::string(effect) + " ");
    return effects + svg;
  };
  const std::string rect = R"svg(<rect width="60" height="60" fill="url(#p) red"/>)svg";
  const std::string templateRect = R"(<pattern id="q" HIDDEN href="#p"/>)"
                                   R"svg(<rect width="60" height="60" fill="url(#q) red"/>)svg";
  const std::string filter = R"svg(filter="url(#f)")svg";
  const std::string mask = R"svg(mask="url(#k)")svg";
  const std::string clip = R"svg(clip-path="url(#c)")svg";
  const std::vector<DisplayNoneReferenceCase> cases = {
      {"marker_with_filter", withEffect(marker, filter) + line},
      {"marker_with_mask", withEffect(marker, mask) + line},
      {"marker_with_clip_path", withEffect(marker, clip) + line},
      {"pattern_with_filter", withEffect(pattern, filter) + rect},
      {"pattern_with_mask", withEffect(pattern, mask) + rect},
      {"pattern_with_clip_path", withEffect(pattern, clip) + rect},
      {"pattern_template_with_filter", pattern + withEffect(templateRect, filter)},
      {"pattern_fill", pattern + R"(<rect width="60" height="60" fill="url(#p) red"/>)"},
      {"pattern_stroke",
       pattern + R"(<path d="M0 30H60" stroke="url(#p) red" stroke-width="20"/>)"},
      {"pattern_template", pattern + R"(<pattern id="q" HIDDEN href="#p"/>)"
                                     R"(<rect width="60" height="60" fill="url(#q) red"/>)"},
      {"pattern_template_chain",
       pattern + R"(<pattern id="q" HIDDEN href="#p"/><pattern id="r" href="#q"/>)"
                 R"(<rect width="60" height="60" fill="url(#r) red"/>)"},
      {"pattern_in_hidden_group",
       "<g HIDDEN>" + pattern + R"(</g><rect width="60" height="60" fill="url(#p) red"/>)"},
      {"pattern_in_group_opacity",
       pattern +
           R"svg(<g opacity="0.5"><rect x="5" y="5" width="50" height="50" fill="url(#p)"/>)svg"
           R"(<rect width="20" height="20"/></g>)"},
      {"marker", marker + line},
      {"marker_in_hidden_group", "<g HIDDEN>" + marker + "</g>" + line},
      {"marker_in_group_opacity", marker + R"(<g opacity="0.5">)" + line + line + "</g>"},
      {"marker_with_pattern",
       pattern +
           R"(<marker id="m" HIDDEN markerUnits="userSpaceOnUse" markerWidth="20")"
           R"( markerHeight="20"><rect width="20" height="20" fill="url(#p) red"/></marker>)" +
           line},
      {"gradient",
       R"(<linearGradient id="g" HIDDEN><stop stop-color="green"/><stop offset="1")"
       R"( stop-color="blue"/></linearGradient><rect width="60" height="60" fill="url(#g) red"/>)"},
  };
  const auto draw = [](std::string svg, std::string_view attribute, RendererBackend backend) {
    constexpr std::string_view kPlace = "HIDDEN";
    for (std::size_t at = svg.find(kPlace); at != std::string::npos; at = svg.find(kPlace)) {
      svg.replace(at, kPlace.size(), attribute);
    }
    SVGDocument document = ParseSvg(
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="60">)" + svg + "</svg>");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const DisplayNoneReferenceCase& testCase : cases) {
      SCOPED_TRACE(testCase.name +
                   (backend == RendererBackend::TinySkia ? " TinySkia" : " active backend"));
      const RendererBitmap expected = draw(testCase.svg, "", backend);
      AssertVisibleFixture(expected, "display_none_reference_visible");
      for (const std::string_view hidden :
           {R"(display="none")", R"(style="display: none !important")"}) {
        SCOPED_TRACE(hidden);
        editor::tests::CompareBitmapToBitmap(draw(testCase.svg, hidden, backend), expected,
                                             "display_none_reference_" + testCase.name,
                                             editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

// A change of `display` after the first draw keeps a referenced pattern or marker, too.
TEST_F(RendererRegressionTests, DisplayNoneSetAfterDrawKeepsPatternAndMarker) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    SCOPED_TRACE(backend == RendererBackend::TinySkia ? "TinySkia" : "active backend");
    SVGDocument document = ParseSvg(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="60">
          <filter id="f"><feOffset dx="0"/></filter>
          <pattern id="p" patternUnits="userSpaceOnUse" width="10" height="10">
            <rect width="5" height="10" fill="green"/></pattern>
          <marker id="m" filter="url(#f)" markerUnits="userSpaceOnUse" markerWidth="12"
              markerHeight="12"><rect width="12" height="12" fill="blue"/></marker>
          <path d="M10 10H40V40H10Z" fill="url(#p)" marker-start="url(#m)"/></svg>)svg");
    const RendererBitmap expected = RenderDocumentWithBackend(document, backend);
    AssertVisibleFixture(expected, "display_none_after_draw_visible");
    for (const std::string_view display : {"none", "inline"}) {
      SCOPED_TRACE(display);
      for (const char* selector : {"#p", "#m"}) {
        auto element = document.querySelector(selector);
        ASSERT_THAT(element, testing::Ne(std::nullopt));
        element->setAttribute("display", display);
      }
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), expected,
                                           "display_none_after_draw_" + std::string(display),
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// `display: none` still hides the content of a pattern or marker.
TEST_F(RendererRegressionTests, DisplayNoneHidesContentOfPatternAndMarker) {
  const auto draw = [](std::string_view content, RendererBackend backend) {
    const std::string child(content);
    SVGDocument document = ParseSvg(
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="60">)"
        R"(<clipPath id="c" clipPathUnits="objectBoundingBox"><rect width="1" height="0.5"/>)"
        R"svg(</clipPath><pattern id="p" display="none" clip-path="url(#c)")svg"
        R"( patternUnits="userSpaceOnUse" width="10" height="10">)"
        R"(<rect width="5" height="10" fill="green"/>)" +
        child +
        R"svg(</pattern><marker id="m" display="none" clip-path="url(#c)")svg"
        R"( markerUnits="userSpaceOnUse">)"
        R"(<rect width="3" height="3" fill="blue"/>)" +
        child +
        R"svg(</marker><path d="M10 10H50V50H10Z" fill="url(#p)" marker-start="url(#m)"/></svg>)svg");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    SCOPED_TRACE(backend == RendererBackend::TinySkia ? "TinySkia" : "active backend");
    const RendererBitmap expected = draw("", backend);
    AssertVisibleFixture(expected, "display_none_content_visible");
    editor::tests::CompareBitmapToBitmap(
        draw(R"(<g display="none"><rect width="60" height="60" fill="red"/></g>)", backend),
        expected, "display_none_content", editor::tests::PixelmatchIdentityParams());
  }
}

// A `<use>` or a `<feImage>` of a pattern or marker with `display: none` draws the element itself,
// not what it paints, so it adds neither pixels nor bounds.
TEST_F(RendererRegressionTests, DisplayNoneHidesUseOfPatternAndMarker) {
  const std::string definitions =
      R"(<pattern id="p" display="none" width="60" height="60" patternUnits="userSpaceOnUse">)"
      R"(<rect width="60" height="60"/></pattern>)"
      R"(<marker id="m" display="none" markerWidth="60" markerHeight="60")"
      R"( markerUnits="userSpaceOnUse"><rect width="60" height="60"/></marker><g id="empty"/>)"
      R"(<clipPath id="c" clipPathUnits="objectBoundingBox"><rect width="1" height="0.5"/>)"
      R"(</clipPath><mask id="k" maskContentUnits="objectBoundingBox">)"
      R"(<rect width="0.5" height="1" fill="white"/></mask>)"
      R"(<filter id="f" x="0" y="0" width="0.5" height="1"><feOffset dx="0"/></filter>)"
      R"(<filter id="i"><feImage href="#TARGET"/><feMerge><feMergeNode/>)"
      R"(<feMergeNode in="SourceGraphic"/></feMerge></filter>)";
  const std::vector<DisplayNoneReferenceCase> cases = {
      {"clip_path", R"svg(<g clip-path="url(#c)"><rect width="30" height="30" fill="green"/>)svg"
                    R"(<use href="#TARGET"/></g>)"},
      {"mask", R"svg(<g mask="url(#k)"><rect width="30" height="30" fill="green"/>)svg"
               R"(<use href="#TARGET"/></g>)"},
      {"filter", R"svg(<g filter="url(#f)"><rect width="30" height="30" fill="green"/>)svg"
                 R"(<use href="#TARGET"/></g>)"},
      {"fe_image", R"svg(<rect width="30" height="30" fill="green" filter="url(#i)"/>)svg"},
  };
  const auto draw = [&definitions](std::string svg, std::string_view target,
                                   RendererBackend backend) {
    svg = definitions + svg;
    constexpr std::string_view kPlace = "TARGET";
    for (std::size_t at = svg.find(kPlace); at != std::string::npos; at = svg.find(kPlace)) {
      svg.replace(at, kPlace.size(), target);
    }
    SVGDocument document = ParseSvg(
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="60">)" + svg + "</svg>");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const DisplayNoneReferenceCase& testCase : cases) {
      SCOPED_TRACE(testCase.name +
                   (backend == RendererBackend::TinySkia ? " TinySkia" : " active backend"));
      const RendererBitmap expected = draw(testCase.svg, "empty", backend);
      AssertVisibleFixture(expected, "display_none_use_visible");
      for (const std::string_view target : {"p", "m"}) {
        SCOPED_TRACE(target);
        editor::tests::CompareBitmapToBitmap(
            draw(testCase.svg, target, backend), expected,
            "display_none_use_" + testCase.name + "_" + std::string(target),
            editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

/// A drawing whose `TEST` places take a conditional processing attribute, and the same drawing as
/// it must look when that attribute's test fails.
struct ConditionalResourceCase {
  std::string name;
  std::string svg;
  std::string expected;
};

// SVG 2 section 5.6.1: conditional processing attributes have no effect on never-rendered elements,
// but decide whether the children of such an element contribute.
TEST_F(RendererRegressionTests, ConditionalProcessingOfReferencedResources) {
  const auto pattern = [](std::string_view attribute) {
    return "<pattern id='p' " + std::string(attribute) +
           " patternUnits='userSpaceOnUse' width='10' height='10'>"
           "<rect width='6' height='10' fill='green'/></pattern>";
  };
  const auto marker = [](std::string_view attribute) {
    return "<marker id='m' " + std::string(attribute) +
           " markerUnits='userSpaceOnUse' markerWidth='12' markerHeight='12' refX='6' refY='6'>"
           "<rect width='12' height='12' fill='green'/></marker>"
           "<path d='M10 30H50' stroke='black' stroke-width='2' marker-start='url(#m)'/>";
  };
  const auto clipped = [](std::string_view children) {
    return "<defs><rect id='passes' width='20' height='60'/>"
           "<rect id='tested' TEST width='60' height='20'/></defs><clipPath id='c'>" +
           std::string(children) +
           "</clipPath><rect width='60' height='10' fill='blue'/>"
           "<rect width='60' height='60' fill='green' clip-path='url(#c)'/>";
  };
  const auto masked = [](std::string_view attribute, std::string_view children) {
    return "<mask id='k' " + std::string(attribute) +
           " maskUnits='userSpaceOnUse' width='60' height='60'>"
           "<rect width='20' height='60' fill='white'/>" +
           std::string(children) +
           "</mask><rect width='60' height='60' fill='green' mask='url(#k)'/>";
  };
  const std::string patterned = "<rect width='60' height='60' fill='url(#p) red'/>";
  const std::string filter = "<filter id='f'><feOffset dx='0'/></filter>";
  const std::string shape = "<rect width='20' height='60'/>";
  const std::string tested = "<rect TEST width='60' height='20'/>";
  const std::vector<ConditionalResourceCase> cases = {
      {"pattern", pattern("TEST") + patterned, pattern("") + patterned},
      {"pattern_template",
       pattern("TEST") + "<pattern id='q' TEST href='#p'/>"
                         "<rect width='60' height='60' fill='url(#q) red'/>",
       pattern("") + patterned},
      {"marker", marker("TEST"), marker("")},
      {"marker_with_filter", filter + marker("TEST filter='url(#f)'"),
       filter + marker("filter='url(#f)'")},
      {"mask", masked("TEST", ""), masked("", "")},
      {"mask_child", masked("", "<rect TEST width='60' height='20' fill='white'/>"),
       masked("", "")},
      {"clip_path",
       "<clipPath id='c' TEST><rect width='20' height='60'/></clipPath>"
       "<rect width='60' height='60' fill='green' clip-path='url(#c)'/>",
       "<rect width='20' height='60' fill='green'/>"},
      {"clip_child", clipped(shape + tested), clipped(shape)},
      {"clip_only_child", clipped(tested), "<rect width='60' height='10' fill='blue'/>"},
      {"clip_use", clipped(shape + "<use TEST href='#passes' x='30'/>"), clipped(shape)},
      {"clip_use_target", clipped(shape + "<use href='#tested'/>"), clipped(shape)},
  };
  const auto draw = [](std::string svg, std::string_view attribute, RendererBackend backend) {
    constexpr std::string_view kPlace = "TEST";
    for (std::size_t at = svg.find(kPlace); at != std::string::npos; at = svg.find(kPlace)) {
      svg.replace(at, kPlace.size(), attribute);
    }
    SVGDocument document = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>" + svg + "</svg>");
    return RenderDocumentWithBackend(document, backend);
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const ConditionalResourceCase& testCase : cases) {
      SCOPED_TRACE(testCase.name +
                   (backend == RendererBackend::TinySkia ? " TinySkia" : " active backend"));
      const RendererBitmap expected = draw(testCase.expected, "", backend);
      AssertVisibleFixture(expected, "conditional_resource_expected");
      for (const std::string_view failing :
           {"systemLanguage='xx'", "requiredExtensions='https://example.com/unsupported'"}) {
        SCOPED_TRACE(failing);
        editor::tests::CompareBitmapToBitmap(draw(testCase.svg, failing, backend), expected,
                                             "conditional_resource_" + testCase.name,
                                             editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

// Changing a conditional processing attribute of a clip path's child updates the clip.
TEST_F(RendererRegressionTests, ConditionalProcessingChangeUpdatesClipPath) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    SCOPED_TRACE(backend == RendererBackend::TinySkia ? "TinySkia" : "active backend");
    SVGDocument expectedBothDoc = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
        "<rect width='20' height='60' fill='green'/>"
        "<rect width='60' height='20' fill='green'/></svg>");
    SVGDocument expectedLeftDoc = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'>"
        "<rect width='20' height='60' fill='green'/></svg>");
    const RendererBitmap expectedBoth = RenderDocumentWithBackend(expectedBothDoc, backend);
    const RendererBitmap expectedLeft = RenderDocumentWithBackend(expectedLeftDoc, backend);
    AssertVisibleFixture(expectedBoth, "conditional_clip_both_expected");
    AssertVisibleFixture(expectedLeft, "conditional_clip_left_expected");

    SVGDocument document = ParseSvg(
        "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'><clipPath id='c'>"
        "<rect width='20' height='60'/><rect id='tested' width='60' height='20'/></clipPath>"
        "<rect width='60' height='60' fill='green' clip-path='url(#c)'/></svg>");
    SVGElement tested = document.querySelector("#tested").value();
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), expectedBoth,
                                         "conditional_clip_before_mutation",
                                         editor::tests::PixelmatchIdentityParams());
    tested.setAttribute("systemLanguage", "xx");
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), expectedLeft,
                                         "conditional_clip_during_mutation",
                                         editor::tests::PixelmatchIdentityParams());
    tested.removeAttribute("systemLanguage");
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), expectedBoth,
                                         "conditional_clip_after_mutation",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// SVG 2 section 9.6.2: `path-length` CSS property overrides `pathLength` by cascade (including
// `none`), percentage dash lengths are unaffected by pathLength, `pathLength="0"` stays distinct
// from `none`, and `<textPath>` calibrates non-percentage `startOffset` against `path-length`.
TEST_F(RendererRegressionTests, PathLengthCssCascadePercentageDashZeroAndTextPath) {
  struct PairCase {
    const char* name;
    std::string_view actualSvg;
    std::string_view expectedSvg;
    bool loadFonts = false;
  };

  const PairCase kCases[] = {
      {
          "css_path_length_100_overrides_attr_50",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
            <rect width="120" height="40" fill="white"/>
            <style>path { path-length: 100; }</style>
            <path d="M 10 20 L 110 20" pathLength="50" fill="none" stroke="black"
                  stroke-width="8" stroke-dasharray="10 10"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
            <rect width="120" height="40" fill="white"/>
            <path d="M 10 20 L 110 20" fill="none" stroke="black"
                  stroke-width="8" stroke-dasharray="10 10"/>
          </svg>)svg",
      },
      {
          "css_path_length_none_overrides_attr_50",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
            <rect width="120" height="40" fill="white"/>
            <path d="M 10 20 L 110 20" pathLength="50" style="path-length: none" fill="none"
                  stroke="black" stroke-width="8" stroke-dasharray="10 10"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
            <rect width="120" height="40" fill="white"/>
            <path d="M 10 20 L 110 20" fill="none" stroke="black"
                  stroke-width="8" stroke-dasharray="10 10"/>
          </svg>)svg",
      },
      {
          "percentage_dash_unaffected_by_path_length",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
            <rect width="120" height="40" fill="white"/>
            <path d="M 10 20 L 110 20" pathLength="50" fill="none" stroke="black"
                  stroke-width="8" stroke-dasharray="25% 25%" stroke-dashoffset="10%"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
            <rect width="120" height="40" fill="white"/>
            <path d="M 10 20 L 110 20" fill="none" stroke="black"
                  stroke-width="8" stroke-dasharray="25% 25%" stroke-dashoffset="10%"/>
          </svg>)svg",
      },
      {
          "path_length_zero_distinct_from_none",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
            <rect width="120" height="40" fill="white"/>
            <path d="M 10 20 L 110 20" pathLength="0" fill="none" stroke="black"
                  stroke-width="8" stroke-dasharray="10 10"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
            <rect width="120" height="40" fill="white"/>
            <path d="M 10 20 L 110 20" fill="none" stroke="black" stroke-width="8"/>
          </svg>)svg",
      },
      {
          "textpath_scales_start_offset_with_attr_path_length",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="60"
                     font-family="Noto Sans" font-size="20">
            <rect width="160" height="60" fill="white"/>
            <defs><path id="p" d="M 10 40 L 110 40" pathLength="50"/></defs>
            <text fill="black"><textPath href="#p" startOffset="25">Hi</textPath></text>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="60"
                     font-family="Noto Sans" font-size="20">
            <rect width="160" height="60" fill="white"/>
            <defs><path id="p" d="M 10 40 L 110 40"/></defs>
            <text fill="black"><textPath href="#p" startOffset="50">Hi</textPath></text>
          </svg>)svg",
          true,
      },
      {
          "textpath_css_path_length_none_overrides_attr",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="60"
                     font-family="Noto Sans" font-size="20">
            <rect width="160" height="60" fill="white"/>
            <defs>
              <path id="p" d="M 10 40 L 110 40" pathLength="50" style="path-length: none"/>
            </defs>
            <text fill="black"><textPath href="#p" startOffset="25">Hi</textPath></text>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="60"
                     font-family="Noto Sans" font-size="20">
            <rect width="160" height="60" fill="white"/>
            <defs><path id="p" d="M 10 40 L 110 40"/></defs>
            <text fill="black"><textPath href="#p" startOffset="25">Hi</textPath></text>
          </svg>)svg",
          true,
      },
      {
          "textpath_percentage_start_offset_unaffected_by_path_length",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="60"
                     font-family="Noto Sans" font-size="20">
            <rect width="160" height="60" fill="white"/>
            <defs><path id="p" d="M 10 40 L 110 40" pathLength="50"/></defs>
            <text fill="black"><textPath href="#p" startOffset="25%">Hi</textPath></text>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="60"
                     font-family="Noto Sans" font-size="20">
            <rect width="160" height="60" fill="white"/>
            <defs><path id="p" d="M 10 40 L 110 40"/></defs>
            <text fill="black"><textPath href="#p" startOffset="25%">Hi</textPath></text>
          </svg>)svg",
          true,
      },
  };

  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const PairCase& testCase : kCases) {
      SCOPED_TRACE(std::string(testCase.name) +
                   " backend=" + (backend == RendererBackend::TinySkia ? "TinySkia" : "Active"));
      SVGDocument actualDoc = ParseSvg(testCase.actualSvg);
      SVGDocument expectedDoc = ParseSvg(testCase.expectedSvg);
      if (testCase.loadFonts) {
        RegisterFontsFromDirectoryForTesting(actualDoc, ResvgResourceRoot() / "fonts");
        RegisterFontsFromDirectoryForTesting(expectedDoc, ResvgResourceRoot() / "fonts");
      }
      const RendererBitmap actual = RenderDocumentWithBackend(actualDoc, backend);
      const RendererBitmap expected = RenderDocumentWithBackend(expectedDoc, backend);
      editor::tests::CompareBitmapToBitmap(actual, expected, testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// SVG 2 sections 14.1.1 and 16.1.3: gradient and pattern templates inherit `gradientTransform` /
// `patternTransform` through `href` chains when unset on the referencing element, and `href` takes
// precedence over `xlink:href` regardless of attribute order.
TEST_F(RendererRegressionTests, PaintServerTemplateTransformInheritanceAndHrefPrecedence) {
  struct PairCase {
    const char* name;
    std::string_view actualSvg;
    std::string_view expectedSvg;
  };

  const PairCase kCases[] = {
      {
          "linear_gradient_inherits_transform_via_href",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="base" gradientTransform="rotate(90 0.5 0.5)">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
              <linearGradient id="derived" href="#base"/>
            </defs>
            <rect width="80" height="80" fill="url(#derived)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="direct" gradientTransform="rotate(90 0.5 0.5)">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
            </defs>
            <rect width="80" height="80" fill="url(#direct)"/>
          </svg>)svg",
      },
      {
          "linear_gradient_own_transform_overrides_template",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="base" gradientTransform="rotate(90 0.5 0.5)">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
              <linearGradient id="derived" href="#base" gradientTransform="rotate(180 0.5 0.5)"/>
            </defs>
            <rect width="80" height="80" fill="url(#derived)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="direct" gradientTransform="rotate(180 0.5 0.5)">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
            </defs>
            <rect width="80" height="80" fill="url(#direct)"/>
          </svg>)svg",
      },
      {
          "radial_gradient_inherits_transform_via_href",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <radialGradient id="base" gradientTransform="translate(0.25 0) scale(0.5 1)">
                <stop offset="0" stop-color="yellow"/>
                <stop offset="1" stop-color="navy"/>
              </radialGradient>
              <radialGradient id="derived" href="#base"/>
            </defs>
            <rect width="80" height="80" fill="url(#derived)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <radialGradient id="direct" gradientTransform="translate(0.25 0) scale(0.5 1)">
                <stop offset="0" stop-color="yellow"/>
                <stop offset="1" stop-color="navy"/>
              </radialGradient>
            </defs>
            <rect width="80" height="80" fill="url(#direct)"/>
          </svg>)svg",
      },
      {
          "pattern_inherits_transform_via_href",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <pattern id="base" patternUnits="userSpaceOnUse" width="20" height="20"
                       patternTransform="translate(10 0)">
                <rect x="0" y="0" width="10" height="20" fill="green"/>
                <rect x="10" y="0" width="10" height="20" fill="orange"/>
              </pattern>
              <pattern id="derived" href="#base"/>
            </defs>
            <rect width="80" height="80" fill="url(#derived)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <pattern id="direct" patternUnits="userSpaceOnUse" width="20" height="20"
                       patternTransform="translate(10 0)">
                <rect x="0" y="0" width="10" height="20" fill="green"/>
                <rect x="10" y="0" width="10" height="20" fill="orange"/>
              </pattern>
            </defs>
            <rect width="80" height="80" fill="url(#direct)"/>
          </svg>)svg",
      },
      {
          "linear_gradient_href_before_xlink_href",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg"
                     xmlns:xlink="http://www.w3.org/1999/xlink" width="40" height="40">
            <defs>
              <linearGradient id="a"><stop offset="0" stop-color="green"/></linearGradient>
              <linearGradient id="b"><stop offset="0" stop-color="red"/></linearGradient>
              <linearGradient id="g" href="#a" xlink:href="#b"/>
            </defs>
            <rect width="40" height="40" fill="url(#g)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
            <rect width="40" height="40" fill="green"/>
          </svg>)svg",
      },
      {
          "linear_gradient_xlink_href_before_href",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg"
                     xmlns:xlink="http://www.w3.org/1999/xlink" width="40" height="40">
            <defs>
              <linearGradient id="a"><stop offset="0" stop-color="green"/></linearGradient>
              <linearGradient id="b"><stop offset="0" stop-color="red"/></linearGradient>
              <linearGradient id="g" xlink:href="#b" href="#a"/>
            </defs>
            <rect width="40" height="40" fill="url(#g)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
            <rect width="40" height="40" fill="green"/>
          </svg>)svg",
      },
      {
          "radial_gradient_href_precedence_both_orders",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg"
                     xmlns:xlink="http://www.w3.org/1999/xlink" width="80" height="40">
            <defs>
              <radialGradient id="a"><stop offset="0" stop-color="blue"/></radialGradient>
              <radialGradient id="b"><stop offset="0" stop-color="red"/></radialGradient>
              <radialGradient id="g1" href="#a" xlink:href="#b"/>
              <radialGradient id="g2" xlink:href="#b" href="#a"/>
            </defs>
            <rect x="0" y="0" width="40" height="40" fill="url(#g1)"/>
            <rect x="40" y="0" width="40" height="40" fill="url(#g2)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="40">
            <rect width="80" height="40" fill="blue"/>
          </svg>)svg",
      },
      {
          "linear_gradient_explicit_identity_overrides_template",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="base" gradientTransform="rotate(90 0.5 0.5)">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
              <linearGradient id="derived" href="#base" gradientTransform="matrix(1 0 0 1 0 0)"/>
            </defs>
            <rect width="80" height="80" fill="url(#derived)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="direct">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
            </defs>
            <rect width="80" height="80" fill="url(#direct)"/>
          </svg>)svg",
      },
      {
          "linear_gradient_multihop_chain_inherits_transform",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="a" gradientTransform="rotate(90 0.5 0.5)">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
              <linearGradient id="b" href="#a"/>
              <linearGradient id="c" href="#b"/>
            </defs>
            <rect width="80" height="80" fill="url(#c)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="direct" gradientTransform="rotate(90 0.5 0.5)">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
            </defs>
            <rect width="80" height="80" fill="url(#direct)"/>
          </svg>)svg",
      },
      {
          "linear_gradient_css_transform_and_var_preserved",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <style>
              svg { --t: rotate(90deg); }
              #g1 { transform: rotate(90deg); transform-origin: 0.5px 0.5px; }
              #g2 { transform: var(--t); transform-origin: 0.5px 0.5px; }
            </style>
            <defs>
              <linearGradient id="g1">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
              <linearGradient id="g2" href="#g1"/>
            </defs>
            <rect x="0" y="0" width="40" height="80" fill="url(#g1)"/>
            <rect x="40" y="0" width="40" height="80" fill="url(#g2)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
            <defs>
              <linearGradient id="direct" gradientTransform="rotate(90 0.5 0.5)">
                <stop offset="0" stop-color="red"/>
                <stop offset="1" stop-color="blue"/>
              </linearGradient>
            </defs>
            <rect x="0" y="0" width="40" height="80" fill="url(#direct)"/>
            <rect x="40" y="0" width="40" height="80" fill="url(#direct)"/>
          </svg>)svg",
      },
      {
          "linear_gradient_empty_href_overrides_xlink_href",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg"
                     xmlns:xlink="http://www.w3.org/1999/xlink" width="40" height="40">
            <rect width="40" height="40" fill="white"/>
            <defs>
              <linearGradient id="b"><stop offset="0" stop-color="red"/></linearGradient>
              <linearGradient id="g" href="" xlink:href="#b"/>
            </defs>
            <rect width="40" height="40" fill="url(#g)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
            <rect width="40" height="40" fill="white"/>
          </svg>)svg",
      },
      {
          "pattern_href_precedence_both_orders",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg"
                     xmlns:xlink="http://www.w3.org/1999/xlink" width="80" height="40">
            <defs>
              <pattern id="a" patternUnits="userSpaceOnUse" width="20" height="20">
                <rect width="20" height="20" fill="purple"/>
              </pattern>
              <pattern id="b" patternUnits="userSpaceOnUse" width="20" height="20">
                <rect width="20" height="20" fill="red"/>
              </pattern>
              <pattern id="p1" href="#a" xlink:href="#b"/>
              <pattern id="p2" xlink:href="#b" href="#a"/>
            </defs>
            <rect x="0" y="0" width="40" height="40" fill="url(#p1)"/>
            <rect x="40" y="0" width="40" height="40" fill="url(#p2)"/>
          </svg>)svg",
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="40">
            <rect width="80" height="40" fill="purple"/>
          </svg>)svg",
      },
  };

  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const PairCase& testCase : kCases) {
      SCOPED_TRACE(std::string(testCase.name) +
                   " backend=" + (backend == RendererBackend::TinySkia ? "TinySkia" : "Active"));
      SVGDocument actualDoc = ParseSvg(testCase.actualSvg);
      SVGDocument expectedDoc = ParseSvg(testCase.expectedSvg);
      const RendererBitmap actual = RenderDocumentWithBackend(actualDoc, backend);
      const RendererBitmap expected = RenderDocumentWithBackend(expectedDoc, backend);
      editor::tests::CompareBitmapToBitmap(actual, expected, testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
    }

    // Runtime `removeAttribute("gradientTransform")` restores template inheritance.
    SVGDocument dynamicDoc = ParseSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
        <defs>
          <linearGradient id="base" gradientTransform="rotate(90 0.5 0.5)">
            <stop offset="0" stop-color="red"/>
            <stop offset="1" stop-color="blue"/>
          </linearGradient>
          <linearGradient id="derived" href="#base" gradientTransform="rotate(180 0.5 0.5)"/>
        </defs>
        <rect width="80" height="80" fill="url(#derived)"/>
      </svg>
    )svg");
    ASSERT_THAT(RenderDocumentWithBackend(dynamicDoc, backend).empty(), testing::IsFalse());
    auto derived = dynamicDoc.querySelector("#derived");
    ASSERT_THAT(derived, testing::Ne(std::nullopt));
    derived->removeAttribute(xml::XMLQualifiedNameRef("gradientTransform"));
    const RendererBitmap afterRemove = RenderDocumentWithBackend(dynamicDoc, backend);

    SVGDocument expectedDoc = ParseSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
        <defs>
          <linearGradient id="direct" gradientTransform="rotate(90 0.5 0.5)">
            <stop offset="0" stop-color="red"/>
            <stop offset="1" stop-color="blue"/>
          </linearGradient>
        </defs>
        <rect width="80" height="80" fill="url(#direct)"/>
      </svg>
    )svg");
    const RendererBitmap expected = RenderDocumentWithBackend(expectedDoc, backend);
    editor::tests::CompareBitmapToBitmap(afterRemove, expected,
                                         "linear_gradient_remove_transform_restores_inheritance",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// Paint server kinds whose transform can come from an `href` template.
enum class TemplatedPaintServer { Linear, Radial, Pattern };

/// An 80x80 rect painted by `#derived`, which has \p derivedAttributes and \p derivedChildren. Its
/// template `#base` has a transform that is visible in the result. Colors change in one step, so
/// that content without a template and a transform can draw exactly the same picture.
std::string TemplatedPaintServerDocument(TemplatedPaintServer kind,
                                         std::string_view derivedAttributes,
                                         std::string_view siblings = "") {
  constexpr std::string_view kStops =
      R"svg(<stop offset="0.5" stop-color="red"/><stop offset="0.5" stop-color="blue"/>)svg";
  std::string_view element;
  std::string base;
  switch (kind) {
    case TemplatedPaintServer::Linear:
      element = "linearGradient";
      base = R"svg(<linearGradient id="base" gradientTransform="rotate(90 0.5 0.5)">)svg";
      base += kStops;
      break;
    case TemplatedPaintServer::Radial:
      element = "radialGradient";
      base = R"svg(<radialGradient id="base" gradientTransform="translate(0.25 0)">)svg";
      base += kStops;
      break;
    case TemplatedPaintServer::Pattern:
      element = "pattern";
      base = R"svg(<pattern id="base" patternUnits="userSpaceOnUse" width="20" height="20"
                            patternTransform="translate(5 0)">
                     <rect width="10" height="20" fill="green"/>
                     <rect x="10" width="10" height="20" fill="orange"/>)svg";
      break;
  }
  const std::string end = "</" + std::string(element) + ">";
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80"><defs>)svg" + base +
         end + "<" + std::string(element) + R"svg( id="derived" href="#base" )svg" +
         std::string(derivedAttributes) + ">" + end + std::string(siblings) +
         R"svg(</defs><rect width="80" height="80" fill="url(#derived)"/></svg>)svg";
}

struct TemplatedPaintServerKind {
  const char* name;
  TemplatedPaintServer kind;
  const char* attribute;
  /// Contents of 80x80 documents that draw what \ref TemplatedPaintServerDocument draws when the
  /// transform of `#derived` comes from the template, is the identity, or is `scale(0.5)`.
  const char* fromTemplate;
  const char* identity;
  const char* halfScale;
};

constexpr TemplatedPaintServerKind kTemplatedPaintServers[] = {
    {"linear", TemplatedPaintServer::Linear, "gradientTransform",
     R"svg(<rect width="80" height="80" fill="blue"/><path d="M0 0h80v40H0z" fill="red"/>)svg",
     R"svg(<rect width="80" height="80" fill="blue"/><path d="M0 0h40v80H0z" fill="red"/>)svg",
     R"svg(<rect width="80" height="80" fill="blue"/><path d="M0 0h20v80H0z" fill="red"/>)svg"},
    {"radial", TemplatedPaintServer::Radial, "gradientTransform",
     R"svg(<radialGradient id="g" cx="0.75"><stop offset="0.5" stop-color="red"/>
               <stop offset="0.5" stop-color="blue"/></radialGradient>
             <rect width="80" height="80" fill="url(#g)"/>)svg",
     R"svg(<radialGradient id="g"><stop offset="0.5" stop-color="red"/>
               <stop offset="0.5" stop-color="blue"/></radialGradient>
             <rect width="80" height="80" fill="url(#g)"/>)svg",
     R"svg(<radialGradient id="g" cx="0.25" cy="0.25" r="0.25"><stop offset="0.5" stop-color="red"/>
               <stop offset="0.5" stop-color="blue"/></radialGradient>
             <rect width="80" height="80" fill="url(#g)"/>)svg"},
    {"pattern", TemplatedPaintServer::Pattern, "patternTransform",
     R"svg(<rect width="80" height="80" fill="orange"/>
             <path d="M5 0h10v80H5zM25 0h10v80H25zM45 0h10v80H45zM65 0h10v80H65z" fill="green"/>)svg",
     R"svg(<rect width="80" height="80" fill="orange"/>
             <path d="M0 0h10v80H0zM20 0h10v80H20zM40 0h10v80H40zM60 0h10v80H60z" fill="green"/>)svg",
     R"svg(<rect width="80" height="80" fill="orange"/>
             <path stroke="green" stroke-width="5"
                   d="M2.5 0v80M12.5 0v80M22.5 0v80M32.5 0v80M42.5 0v80M52.5 0v80M62.5 0v80M72.5 0v80"/>)svg"},
};

/// Renders an 80x80 document with \p content.
RendererBitmap Render80(std::string_view content, RendererBackend backend) {
  SVGDocument document =
      ParseSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">)svg" +
               std::string(content) + "</svg>");
  return RenderDocumentWithBackend(document, backend);
}

// SVG 2 sections 14.1.1 and 14.3 with CSS Transforms 1: an attribute without transform functions
// maps to `transform: none`, which does not specify a transform for the template to lose to.
TEST_F(RendererRegressionTests, PaintServerTransformWithoutFunctionsUsesTheTemplate) {
  struct ValueCase {
    const char* name;
    const char* value;  //!< Attribute value, or null to test \ref style.
    const char* style;  //!< Value of the CSS `transform` property.
    bool usesTemplate;
  };
  const ValueCase kValues[] = {
      {"empty", "", nullptr, true},
      {"white_space", " &#9;&#10; ", nullptr, true},
      {"css_none", nullptr, "none", true},
      {"css_initial", nullptr, "initial", true},
      {"invalid", "rotate(", nullptr, true},
      {"identity_function", "translate(0)", nullptr, false},
      {"css_identity_function", nullptr, "translate(0px)", false},
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const TemplatedPaintServerKind& server : kTemplatedPaintServers) {
      const auto render = [&](std::string_view attributes) {
        SVGDocument document = ParseSvg(TemplatedPaintServerDocument(server.kind, attributes));
        return RenderDocumentWithBackend(document, backend);
      };
      const RendererBitmap inherited = render("");
      const RendererBitmap identity =
          render(std::string(server.attribute) + R"svg(="matrix(1 0 0 1 0 0)")svg");
      editor::tests::CompareBitmapToBitmap(inherited, Render80(server.fromTemplate, backend),
                                           std::string(server.name) + "_from_template",
                                           editor::tests::PixelmatchIdentityParams());
      editor::tests::CompareBitmapToBitmap(identity, Render80(server.identity, backend),
                                           std::string(server.name) + "_identity",
                                           editor::tests::PixelmatchIdentityParams());

      for (const ValueCase& value : kValues) {
        const std::string label = std::string(server.name) + "_" + value.name;
        SCOPED_TRACE(label);
        const std::string attributes =
            value.value != nullptr
                ? std::string(server.attribute) + "=\"" + value.value + "\""
                : R"svg(style="transform: )svg" + std::string(value.style) + "\"";
        editor::tests::CompareBitmapToBitmap(render(attributes),
                                             value.usesTemplate ? inherited : identity, label,
                                             editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

TEST_F(RendererRegressionTests, PaintServerTransformBecomesEmptyAtRuntime) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const TemplatedPaintServerKind& server : kTemplatedPaintServers) {
      SCOPED_TRACE(server.name);
      SVGDocument inheritedDocument = ParseSvg(TemplatedPaintServerDocument(server.kind, ""));
      const RendererBitmap inherited = RenderDocumentWithBackend(inheritedDocument, backend);

      const std::string own = std::string(server.attribute) + R"svg(="scale(0.5)")svg";
      SVGDocument document = ParseSvg(TemplatedPaintServerDocument(server.kind, own));
      const RendererBitmap overridden = RenderDocumentWithBackend(document, backend);
      editor::tests::CompareBitmapToBitmap(inherited, Render80(server.fromTemplate, backend),
                                           std::string(server.name) + "_inherited",
                                           editor::tests::PixelmatchIdentityParams());
      editor::tests::CompareBitmapToBitmap(overridden, Render80(server.halfScale, backend),
                                           std::string(server.name) + "_overridden",
                                           editor::tests::PixelmatchIdentityParams());

      SVGElement derived = document.querySelector("#derived").value();
      derived.setAttribute(xml::XMLQualifiedNameRef(server.attribute), "");
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), inherited,
                                           std::string(server.name) + "_set_empty",
                                           editor::tests::PixelmatchIdentityParams());
      EXPECT_THAT(derived.getAttribute(xml::XMLQualifiedNameRef(server.attribute)),
                  testing::Optional(RcString("")));

      derived.setAttribute(xml::XMLQualifiedNameRef(server.attribute), "scale(0.5)");
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), overridden,
                                           std::string(server.name) + "_set_again",
                                           editor::tests::PixelmatchIdentityParams());

      derived.removeAttribute(xml::XMLQualifiedNameRef(server.attribute));
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), inherited,
                                           std::string(server.name) + "_removed",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, PaintServerTransformAnimationReplacesTheTemplateWhileActive) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const TemplatedPaintServerKind& server : kTemplatedPaintServers) {
      SCOPED_TRACE(server.name);
      const std::string attribute = server.attribute;
      const std::string name = server.name;
      const std::string half = attribute + R"svg(="scale(0.5)")svg";
      const std::string target =
          R"svg( href="#derived" begin="1s" dur="1s" attributeName=")svg" + attribute + "\" ";
      const auto parse = [&](std::string_view attributes, std::string_view animation = "") {
        return ParseSvg(TemplatedPaintServerDocument(server.kind, attributes, animation));
      };
      SVGDocument inheritedDocument = parse("");
      const RendererBitmap inherited = RenderDocumentWithBackend(inheritedDocument, backend);
      SVGDocument halfDocument = parse(half);
      const RendererBitmap animated = RenderDocumentWithBackend(halfDocument, backend);
      editor::tests::CompareBitmapToBitmap(inherited, Render80(server.fromTemplate, backend),
                                           name + "_animation_inherited",
                                           editor::tests::PixelmatchIdentityParams());
      editor::tests::CompareBitmapToBitmap(animated, Render80(server.halfScale, backend),
                                           name + "_animation_active",
                                           editor::tests::PixelmatchIdentityParams());

      SVGDocument document =
          parse(attribute + "=\"\"",
                "<animateTransform" + target + R"svg(type="scale" from="0.5" to="0.5"/>)svg");
      SVGDocument emptied = parse(half, "<set" + target + R"svg(to=""/>)svg");
      for (const double time : {0.0, 1.5, 2.5}) {
        const bool active = time == 1.5;
        document.setTime(time);
        editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend),
                                             active ? animated : inherited,
                                             name + "_animated_at_" + std::to_string(time),
                                             editor::tests::PixelmatchIdentityParams());
        emptied.setTime(time);
        editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(emptied, backend),
                                             active ? inherited : animated,
                                             name + "_animated_empty_at_" + std::to_string(time),
                                             editor::tests::PixelmatchIdentityParams());
      }

      SVGDocument unusable = parse(
          half, "<animateTransform" + target + R"svg(type="scale" from="none" to="none"/>)svg");
      unusable.setTime(1.5);
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(unusable, backend), animated,
                                           name + "_unusable_animation",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, MarkerStrokeWidthUnitsMatchPixelEquivalent) {
  SVGDocument emDocument = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="120" height="100" viewBox="0 0 120 100">
      <defs>
        <marker id="dot" markerWidth="2" markerHeight="2" refX="1" refY="1"
                markerUnits="strokeWidth" overflow="visible">
          <rect width="2" height="2" fill="rgb(220, 40, 40)"/>
        </marker>
      </defs>
      <path d="M 30 50 L 90 50" fill="none" stroke="rgb(20, 60, 180)"
            font-size="10" stroke-width="2em" marker-start="url(#dot)" marker-end="url(#dot)"/>
    </svg>
  )svg");
  SVGDocument pxDocument = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="120" height="100" viewBox="0 0 120 100">
      <defs>
        <marker id="dot" markerWidth="2" markerHeight="2" refX="1" refY="1"
                markerUnits="strokeWidth" overflow="visible">
          <rect width="2" height="2" fill="rgb(220, 40, 40)"/>
        </marker>
      </defs>
      <path d="M 30 50 L 90 50" fill="none" stroke="rgb(20, 60, 180)"
            font-size="10" stroke-width="20px" marker-start="url(#dot)" marker-end="url(#dot)"/>
    </svg>
  )svg");

  const RendererBitmap actual = RenderDocumentWithBackend(emDocument, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(pxDocument, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(actual, expected, "marker_stroke_width_em_matches_px",
                                       editor::tests::PixelmatchIdentityParams());
}

// Nested mask referencing its enclosing parent mask resolves that parent to empty rather than
// dropping the mask attribute and leaking the masked-out red rectangle.
TEST_F(RendererRegressionTests, NestedMaskReferencingParentResolvesToEmptyMask) {
  const auto actual = RenderReferenceContract(R"svg(
    <mask id="mask1">
      <mask id="mask2">
        <rect id="rect1" x="0" y="0" width="64" height="64" fill="white" mask="url(#mask1)"/>
      </mask>
    </mask>
    <rect x="8" y="8" width="48" height="48" fill="green"/>
    <rect x="8" y="8" width="48" height="48" fill="red" mask="url(#mask2)"/>
  )svg");
  const auto expected = RenderReferenceContract(R"svg(
    <rect x="8" y="8" width="48" height="48" fill="green"/>
  )svg");
  ExpectVisibleBitmap(expected, "nested_mask_parent_expected_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "nested_mask_parent_empty",
                                       editor::tests::PixelmatchIdentityParams());
}

// A shape inside a mask that inherits a recursive marker referencing the mask drops only the
// cycle-closing link while keeping the non-recursive stroke and mask content.
TEST_F(RendererRegressionTests, MaskRecursiveOnInheritedMarkerDropsOnlyClosingLink) {
  const auto actual = RenderReferenceContract(R"svg(
    <marker id="m1" markerWidth="16" markerHeight="16" refX="8" refY="8" markerUnits="userSpaceOnUse">
      <rect x="0" y="0" width="16" height="16" fill="white" mask="url(#mask1)"/>
    </marker>
    <g marker-mid="url(#m1)">
      <mask id="mask1">
        <path d="M 8 32 L 32 32 L 56 32" fill="none" stroke="white" stroke-width="8"/>
      </mask>
    </g>
    <rect x="0" y="0" width="64" height="64" fill="green" mask="url(#mask1)"/>
  )svg");
  const auto expected = RenderReferenceContract(R"svg(
    <marker id="m1" markerWidth="16" markerHeight="16" refX="8" refY="8" markerUnits="userSpaceOnUse">
      <rect x="0" y="0" width="16" height="16" fill="white"/>
    </marker>
    <mask id="mask1">
      <path d="M 8 32 L 32 32 L 56 32" fill="none" stroke="white" stroke-width="8"
            marker-mid="url(#m1)"/>
    </mask>
    <rect x="0" y="0" width="64" height="64" fill="green" mask="url(#mask1)"/>
  )svg");
  ExpectVisibleBitmap(expected, "mask_recursive_inherited_marker_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "mask_recursive_inherited_marker",
                                       editor::tests::PixelmatchIdentityParams());
}

// Nested marker referencing its enclosing parent marker renders the parent marker's direct
// content while skipping the non-renderable nested marker element.
TEST_F(RendererRegressionTests, NestedMarkerReferencingParentRendersParentContent) {
  const auto actual = RenderReferenceContract(R"svg(
    <marker id="m1" markerWidth="20" markerHeight="20" refX="10" refY="10" markerUnits="userSpaceOnUse">
      <marker id="m2" markerWidth="20" markerHeight="20" refX="10" refY="10" markerUnits="userSpaceOnUse">
        <path d="M 0 10 L 10 10 L 20 10" fill="none" stroke="none" marker-mid="url(#m1)"/>
      </marker>
      <rect x="2" y="2" width="16" height="16" fill="green"/>
    </marker>
    <path d="M 8 32 L 32 32 L 56 32" fill="none" stroke="none" marker-mid="url(#m2)"/>
  )svg");
  const auto expected = RenderReferenceContract(R"svg(
    <rect x="24" y="24" width="16" height="16" fill="green"/>
  )svg");
  ExpectVisibleBitmap(expected, "nested_marker_parent_expected_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "nested_marker_parent",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Content that a pattern, mask, marker or `<feImage>` references.
/// All views refer to string literals.
struct ResourceContentCase {
  std::string_view label;
  std::string_view open;
  std::string_view close;
};
constexpr ResourceContentCase kResourceContentCases[] = {
    {"pattern", R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="64" height="64">)svg",
     R"svg(</pattern><rect width="64" height="64" fill="url(#c)"/>)svg"},
    {"mask", R"svg(<mask id="c" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">)svg",
     R"svg(</mask><rect width="64" height="64" fill="white" mask="url(#c)"/>)svg"},
    {"marker",
     R"svg(<marker id="c" markerUnits="userSpaceOnUse" markerWidth="64" markerHeight="64">)svg",
     R"svg(</marker><path d="M0 0H1" marker-start="url(#c)"/>)svg"},
    {"group_in_pattern",
     R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="64" height="64"><g>)svg",
     R"svg(</g></pattern><rect width="64" height="64" fill="url(#c)"/>)svg"},
    {"fe_image", R"svg(<defs><g id="c">)svg",
     R"svg(</g><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64"
         color-interpolation-filters="sRGB"><feImage href="#c"/></filter></defs>
       <rect width="64" height="64" filter="url(#f)"/>)svg"},
};

// SVG 2 section 5.5: `width` and `height` on a `<use>` override those of the `<symbol>` or `<svg>`
// it references, also when the `<use>` is content of a pattern, mask, marker or `<feImage>`.
// Without them a `<symbol>` that has no size of its own fills the viewport.
TEST_F(RendererRegressionTests, UseInsideResourceContentKeepsItsSize) {
  /// All views refer to string literals.
  struct Target {
    std::string_view label;
    std::string_view markup;
    std::string_view use = R"svg(<use href="#s" x="4" y="8" width="16" height="16"/>)svg";
  };
  constexpr Target kTargets[] = {
      {"symbol_view_box",
       R"svg(<symbol id="s" viewBox="0 0 2 2"><rect width="2" height="2" fill="white"/></symbol>)svg"},
      {"svg_view_box",
       R"svg(<svg id="s" viewBox="0 0 2 2"><rect width="2" height="2" fill="white"/></svg>)svg"},
      {"symbol_percentage",
       R"svg(<symbol id="s"><rect width="50%" height="100%" fill="white"/></symbol>)svg"},
      {"svg_percentage",
       R"svg(<svg id="s" x="2"><rect width="50%" height="100%" fill="white"/></svg>)svg"},
      {"unsized_symbol_view_box",
       R"svg(<symbol id="s" viewBox="0 0 2 2"><rect width="1" height="2" fill="white"/></symbol>)svg",
       R"svg(<use href="#s"/>)svg"},
  };
  for (const Target& target : kTargets) {
    const std::string defs = "<defs>" + std::string(target.markup) + "</defs>";
    const RendererBitmap expected = RenderReferenceContract(defs + std::string(target.use));
    ExpectVisibleBitmap(expected, target.label);
    for (const ResourceContentCase& container : kResourceContentCases) {
      const std::string label =
          "use_size_in_" + std::string(container.label) + "_" + std::string(target.label);
      const RendererBitmap actual =
          RenderReferenceContract(defs + std::string(container.open) + std::string(target.use) +
                                  std::string(container.close));
      editor::tests::CompareBitmapToBitmap(actual, expected, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// The size and position of an instance can depend on its styles: CSS `x` and `y` of an `<svg>`,
// font-relative lengths and `var()`.
TEST_F(RendererRegressionTests, StyledUseInsideResourceContentKeepsItsPlaceAndSize) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view target;
    std::string_view use;
    std::string_view expected;
  };
  constexpr std::string_view kSymbol =
      R"svg(<symbol id="s" viewBox="0 0 2 1"><rect width="2" height="1" fill="white"/></symbol>)svg";
  constexpr std::string_view kCssPosition =
      R"svg(<svg id="s" width="8" height="6" style="x: 16px; y: 4px">
        <rect width="100%" height="100%" fill="white"/></svg>)svg";
  constexpr std::string_view kSized = R"svg(<rect width="20" height="10" fill="white"/>)svg";
  const Case cases[] = {
      {"css_position", kCssPosition, R"svg(<use href="#s"/>)svg",
       R"svg(<rect x="16" y="4" width="8" height="6" fill="white"/>)svg"},
      {"css_position_sized_use", R"svg(<svg id="s" width="8" height="6" viewBox="0 0 2 1"
         style="x: 16px; y: 4px"><rect width="2" height="1" fill="white"/></svg>)svg",
       R"svg(<use href="#s" width="20" height="10"/>)svg",
       R"svg(<rect x="16" y="4" width="20" height="10" fill="white"/>)svg"},
      {"attribute_position",
       R"svg(<svg id="s" x="16" y="4" width="8" height="6">
         <rect width="100%" height="100%" fill="white"/></svg>)svg",
       R"svg(<use href="#s"/>)svg",
       R"svg(<rect x="16" y="4" width="8" height="6" fill="white"/>)svg"},
      {"em_on_target",
       R"svg(<svg id="s" width="2em" height="1em" viewBox="0 0 2 1">
         <rect width="2" height="1" fill="white"/></svg>)svg",
       R"svg(<use href="#s" font-size="10"/>)svg", kSized},
      {"em", kSymbol, R"svg(<use href="#s" width="2em" height="1em" font-size="10"/>)svg", kSized},
      {"em_inherited_font", kSymbol,
       R"svg(<g font-size="10"><use href="#s" width="2em" height="1em"/></g>)svg", kSized},
      {"em_other_target_font",
       R"svg(<symbol id="s" viewBox="0 0 2 1" font-size="20">
         <rect width="2" height="1" fill="white"/></symbol>)svg",
       R"svg(<use href="#s" width="2em" height="1em" font-size="10"/>)svg", kSized},
      {"variable", kSymbol,
       R"svg(<use href="#s" width="var(--w)" height="var(--h)" style="--w: 20; --h: 10"/>)svg",
       kSized},
      {"variable_of_svg",
       R"svg(<svg id="s" width="30" height="30" viewBox="0 0 2 1">
         <rect width="2" height="1" fill="white"/></svg>)svg",
       R"svg(<use href="#s" width="var(--w)" height="var(--h)" style="--w: 20; --h: 10"/>)svg",
       kSized},
      {"plain", kSymbol, R"svg(<use href="#s" width="20" height="10"/>)svg", kSized},
  };
  for (const Case& testCase : cases) {
    const std::string defs = "<defs>" + std::string(testCase.target) + "</defs>";
    const RendererBitmap expected = RenderReferenceContract(testCase.expected);
    ExpectVisibleBitmap(expected, testCase.label);
    for (const ResourceContentCase& container : kResourceContentCases) {
      const std::string label =
          "styled_use_in_" + std::string(container.label) + "_" + std::string(testCase.label);
      const RendererBitmap actual =
          RenderReferenceContract(defs + std::string(container.open) + std::string(testCase.use) +
                                  std::string(container.close));
      editor::tests::CompareBitmapToBitmap(actual, expected, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// The filtered element is the host of the `<feImage>` content, not a `<use>` of it, so its size
// does not apply to an `<svg>` that the `<feImage>` references.
TEST_F(RendererRegressionTests, FeImageTargetIgnoresTheSizeOfTheFilteredElement) {
  constexpr std::string_view kDefs =
      R"svg(<defs><svg id="t" width="8" height="8"><rect width="100%" height="100%" fill="white"/></svg>
        <symbol id="s"><rect width="4" height="4"/></symbol>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64"
          color-interpolation-filters="sRGB"><feImage href="#t"/></filter></defs>)svg";
  /// All views refer to string literals.
  struct Host {
    std::string_view label;
    std::string markup;
  };
  const Host hosts[] = {
      {"rect", R"svg(<rect width="40" height="40" filter="url(#f)"/>)svg"},
      {"image", R"svg(<image width="40" height="40" filter="url(#f)" href=")svg" +
                    std::string(kRedImageDataUri) + R"svg("/>)svg"},
      {"use", R"svg(<use href="#s" width="40" height="40" filter="url(#f)"/>)svg"},
      {"svg", R"svg(<svg width="40" height="40" filter="url(#f)">
                <rect width="4" height="4"/></svg>)svg"},
  };
  const RendererBitmap expected =
      RenderReferenceContract(R"svg(<rect width="8" height="8" fill="white"/>)svg");
  for (const Host& host : hosts) {
    editor::tests::CompareBitmapToBitmap(RenderReferenceContract(std::string(kDefs) + host.markup),
                                         expected, "fe_image_on_" + std::string(host.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// Percentages of `<image>` and `<use>` in `<feImage>` content refer to the viewport of the
// referenced element, in user units.
TEST_F(RendererRegressionTests, FeImageContentResolvesPercentagesLikeItsTarget) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string relative;
    std::string absolute;
  };
  const std::string image = std::string(R"svg( href=")svg") + std::string(kRedImageDataUri) +
                            R"svg(" preserveAspectRatio="none"/>)svg";
  const Case cases[] = {
      {"image", R"svg(<image width="50%" height="50%")svg" + image,
       R"svg(<image width="50" height="50")svg" + image},
      {"use_position", R"svg(<use href="#r" x="10%" y="20%"/>)svg",
       R"svg(<use href="#r" x="10" y="20"/>)svg"},
      {"use_size", R"svg(<use href="#s" width="50%" height="25%"/>)svg",
       R"svg(<rect width="50" height="25" fill="white"/>)svg"},
  };
  /// All views refer to string literals.
  struct Viewport {
    std::string_view label;
    std::string_view open;
    std::string_view close;
  };
  constexpr Viewport kViewports[] = {
      {"root", R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200"
                       viewBox="0 0 100 100">)svg",
       "</svg>"},
      {"nested", R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
                         <svg width="200" height="200" viewBox="0 0 100 100">)svg",
       "</svg></svg>"},
  };
  for (const Viewport& viewport : kViewports) {
    for (const Case& testCase : cases) {
      const auto render = [&](const std::string& content) {
        SVGDocument document =
            ParseSvg(std::string(viewport.open) +
                     R"svg(<defs><rect id="r" width="20" height="10" fill="white"/>
              <symbol id="s" viewBox="0 0 2 1"><rect width="2" height="1" fill="white"/></symbol>
              <g id="g">)svg" +
                     content +
                     R"svg(</g><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="100"
                height="100" color-interpolation-filters="sRGB"><feImage href="#g"/></filter></defs>
              <rect width="100" height="100" filter="url(#f)"/>)svg" +
                     std::string(viewport.close));
        return RenderDocumentWithBackend(document, ActiveRendererBackend());
      };
      const std::string label =
          "fe_image_percentage_" + std::string(viewport.label) + "_" + std::string(testCase.label);
      const RendererBitmap expected = render(testCase.absolute);
      ExpectVisibleBitmap(expected, label);
      editor::tests::CompareBitmapToBitmap(render(testCase.relative), expected, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// Parses \p content with \p defs in a 128x128 document that is 64x64 user units large.
SVGDocument ParseIn64UnitViewBox(std::string_view defs, std::string_view content) {
  return ParseSvg(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128" viewBox="0 0 64 64">
        <defs><rect id="r" width="8" height="6" fill="white"/>
          <symbol id="s" overflow="visible"><rect width="100%" height="100%" fill="white"/></symbol>
          )svg" +
      std::string(defs) + "</defs>" + std::string(content) + "</svg>");
}

/// Draws \p content with \p defs in the document of \ref ParseIn64UnitViewBox.
RendererBitmap RenderIn64UnitViewBox(std::string_view defs, std::string_view content) {
  SVGDocument document = ParseIn64UnitViewBox(defs, content);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

/// Two spellings of the same content, with percentages and with the lengths they stand for.
struct PercentageCase {
  std::string_view label;  ///< A string literal.
  std::string relative;
  std::string absolute;
};

// SVG 2 section 8.8: `pattern`, `mask` and `marker` elements do not create a viewport. Percentages
// in their content, and in that of `<feImage>`, refer to the `viewBox` of the nearest viewport.
TEST_F(RendererRegressionTests, ResourceContentPercentagesReferToTheDocumentViewBox) {
  const std::string image = std::string(R"svg( href=")svg") + std::string(kRedImageDataUri) +
                            R"svg(" preserveAspectRatio="none"/>)svg";
  const PercentageCase cases[] = {
      {"rect", R"svg(<rect x="12.5%" width="50%" height="25%" fill="white"/>)svg",
       R"svg(<rect x="8" width="32" height="16" fill="white"/>)svg"},
      {"circle", R"svg(<circle cx="50%" cy="25%" r="12.5%" fill="white"/>)svg",
       R"svg(<circle cx="32" cy="16" r="8" fill="white"/>)svg"},
      {"stroke", R"svg(<path d="M0 16H32" stroke="white" stroke-width="12.5%"/>)svg",
       R"svg(<path d="M0 16H32" stroke="white" stroke-width="8"/>)svg"},
      {"image", R"svg(<image width="50%" height="25%")svg" + image,
       R"svg(<image width="32" height="16")svg" + image},
      {"nested_svg", R"svg(<svg x="25%" y="12.5%" width="25%" height="12.5%">
         <rect width="50%" height="100%" fill="white"/></svg>)svg",
       R"svg(<rect x="16" y="8" width="8" height="8" fill="white"/>)svg"},
      {"use_position", R"svg(<use href="#r" x="25%" y="12.5%"/>)svg",
       R"svg(<use href="#r" x="16" y="8"/>)svg"},
      {"use_size", R"svg(<use href="#s" width="50%" height="25%"/>)svg",
       R"svg(<rect width="32" height="16" fill="white"/>)svg"},
  };
  for (const PercentageCase& testCase : cases) {
    for (const ResourceContentCase& container : kResourceContentCases) {
      const std::string label =
          "percentage_in_" + std::string(container.label) + "_" + std::string(testCase.label);
      const auto render = [&](const std::string& content) {
        return RenderIn64UnitViewBox(
            "", std::string(container.open) + content + std::string(container.close));
      };
      const RendererBitmap expected = render(testCase.absolute);
      ExpectVisibleBitmap(expected, label);
      editor::tests::CompareBitmapToBitmap(render(testCase.relative), expected, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// SVG 2 section 8.8: a `<symbol>` that a `<use>` instantiates creates a viewport. Percentages of a
// stroke in it refer to the size of the instance, as those of its shapes do.
TEST_F(RendererRegressionTests, InstanceStrokePercentagesReferToTheInstance) {
  const PercentageCase strokes[] = {
      {"width", R"(stroke-width="25%")", R"(stroke-width="4")"},
      {"calc_width", R"svg(stroke-width="calc(12.5% + 1px)")svg", R"(stroke-width="3")"},
      {"dash_array", R"(stroke-width="4" stroke-dasharray="25% 12.5%")",
       R"(stroke-width="4" stroke-dasharray="4 2")"},
      {"dash_offset", R"(stroke-width="4" stroke-dasharray="4" stroke-dashoffset="12.5%")",
       R"(stroke-width="4" stroke-dasharray="4" stroke-dashoffset="2")"},
  };
  // Without a `viewBox` the size of the instance counts, with one the `viewBox` does. Both are 16
  // units here.
  const std::pair<std::string_view, std::string_view> symbols[] = {
      {"size", ""}, {"view_box", R"(viewBox="0 0 16 16")"}};
  for (const PercentageCase& stroke : strokes) {
    for (const auto& [symbolLabel, symbolAttributes] : symbols) {
      for (const bool inherited : {false, true}) {
        const std::string label = "instance_stroke_" + std::string(stroke.label) + "_" +
                                  std::string(symbolLabel) + (inherited ? "_inherited" : "");
        const auto render = [&](const std::string& lengths) {
          return RenderIn64UnitViewBox(R"(<symbol id="a" overflow="visible" )" +
                                           std::string(symbolAttributes) +
                                           R"(><path d="M0 8H16" stroke="white" )" +
                                           (inherited ? "" : lengths) + "/></symbol>",
                                       R"(<use href="#a" x="8" width="16" height="16" )" +
                                           (inherited ? lengths : "") + "/>");
        };
        const RendererBitmap expected = render(stroke.absolute);
        ExpectVisibleBitmap(expected, label);
        editor::tests::CompareBitmapToBitmap(render(stroke.relative), expected, label,
                                             editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

// Instances of different sizes share the path of the shape, but not the lengths of its stroke.
TEST_F(RendererRegressionTests, InstanceStrokePercentagesDifferBetweenInstancesAndFollowEdits) {
  constexpr std::string_view kSymbol =
      R"svg(<symbol id="a" overflow="visible"><path d="M0 16H32" stroke="white"
        stroke-width="25%" stroke-dasharray="12.5%"/></symbol>)svg";
  // The same picture without percentages, for instances of the given sizes.
  const auto renderExpected = [](int first, int second) {
    const auto path = [](int y, int size) {
      return "<path d=\"M0 16H32\" stroke=\"white\" transform=\"translate(0 " + std::to_string(y) +
             ")\" stroke-width=\"" + std::to_string(size / 4) + "\" stroke-dasharray=\"" +
             std::to_string(size / 8) + "\"/>";
    };
    return RenderIn64UnitViewBox("", path(0, first) + path(32, second));
  };

  SVGDocument document =
      ParseIn64UnitViewBox(kSymbol, R"svg(<use id="first" href="#a" width="16" height="16"/>
                     <use href="#a" y="32" width="32" height="32"/>)svg");
  const RendererBitmap expected = renderExpected(16, 32);
  ExpectVisibleBitmap(expected, "instance_strokes_two_sizes");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       expected, "instance_strokes_two_sizes",
                                       editor::tests::PixelmatchIdentityParams());

  std::optional<SVGElement> first = document.querySelector("#first");
  ASSERT_THAT(first, testing::Optional(testing::_));
  first->setAttribute("width", "48");
  first->setAttribute("height", "48");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       renderExpected(48, 32), "instance_strokes_after_edit",
                                       editor::tests::PixelmatchIdentityParams());
}

// SVG 2 section 14.3: the `viewBox` of a pattern scales its content. Percentages of its own `x`,
// `y`, `width` and `height` refer to the viewport around the pattern's definition, as Chromium
// does.
TEST_F(RendererRegressionTests, PatternTilePercentagesDoNotReferToItsViewBox) {
  const PercentageCase tiles[] = {
      {"size", R"(width="50%" height="25%")", R"(width="32" height="16")"},
      {"position", R"(x="12.5%" y="6.25%" width="16" height="16")",
       R"(x="8" y="4" width="16" height="16")"},
      {"all", R"(x="12.5%" y="6.25%" width="25%" height="12.5%")",
       R"(x="8" y="4" width="16" height="8")"},
  };
  // Where the pattern gets its `viewBox` from, and whether its viewport is a nested `<svg>`.
  struct Definition {
    std::string_view label;       ///< A string literal.
    std::string_view open;        ///< A string literal.
    std::string_view attributes;  ///< A string literal.
    std::string_view close;       ///< A string literal.
  };
  constexpr Definition kDefinitions[] = {
      {"none", "", "", ""},
      {"own", "", R"(viewBox="0 0 10 10" preserveAspectRatio="none")", ""},
      {"offset", "", R"(viewBox="5 5 20 40")", ""},
      {"inherited",
       R"svg(<pattern id="base" viewBox="0 0 10 10"><rect width="5" height="5" fill="white"/>
         </pattern>)svg",
       R"(href="#base")", ""},
      {"nested_svg", R"svg(<svg width="8" height="8" viewBox="0 0 64 64">)svg",
       R"(viewBox="0 0 10 10")", "</svg>"},
      {"nested_pattern", R"svg(<pattern id="outer" viewBox="0 0 20 20">)svg",
       R"(viewBox="0 0 10 10")", "</pattern>"},
  };
  for (const PercentageCase& tile : tiles) {
    for (const Definition& definition : kDefinitions) {
      const std::string label =
          "pattern_tile_" + std::string(tile.label) + "_" + std::string(definition.label);
      const auto render = [&](const std::string& lengths) {
        return RenderIn64UnitViewBox(
            std::string(definition.open) + R"(<pattern id="p" patternUnits="userSpaceOnUse" )" +
                lengths + " " + std::string(definition.attributes) +
                R"svg(><rect width="8" height="8" fill="white"/></pattern>)svg" +
                std::string(definition.close),
            R"svg(<rect width="64" height="64" fill="url(#p)"/>)svg");
      };
      const RendererBitmap expected = render(tile.absolute);
      ExpectVisibleBitmap(expected, label);
      editor::tests::CompareBitmapToBitmap(render(tile.relative), expected, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// A pattern with a `viewBox` and a tile of the given lengths, and a square of 64 units with it.
std::string ViewBoxPatternSquare(std::string_view lengths) {
  return R"(<pattern id="p" patternUnits="userSpaceOnUse" viewBox="0 0 10 10" )" +
         std::string(lengths) +
         R"svg(><rect width="8" height="8" fill="white"/></pattern>
           <rect width="64" height="64" fill="url(#p)"/>)svg";
}

constexpr std::string_view kTileInPercent = R"(x="12.5%" width="50%" height="25%")";
constexpr std::string_view kTileOf64Units = R"(x="8" width="32" height="16")";

TEST_F(RendererRegressionTests, PatternTilePercentagesInAPatternAndAnotherFile) {
  const auto inPattern = [](std::string_view lengths) {
    return RenderIn64UnitViewBox(
        R"svg(<pattern id="outer" patternUnits="userSpaceOnUse" width="64" height="64"
          viewBox="0 0 128 128">)svg" +
            ViewBoxPatternSquare(lengths) + "</pattern>",
        R"svg(<rect width="64" height="64" fill="url(#outer)"/>)svg");
  };
  const RendererBitmap expectedInPattern = inPattern(kTileOf64Units);
  ExpectVisibleBitmap(expectedInPattern, "pattern_tile_in_pattern");
  editor::tests::CompareBitmapToBitmap(inPattern(kTileInPercent), expectedInPattern,
                                       "pattern_tile_in_pattern",
                                       editor::tests::PixelmatchIdentityParams());

  const auto inFile = [](std::string_view lengths) {
    return RenderSvgWithInnerResource(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
          <use href="inner.svg#a"/></svg>)svg",
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64"><g id="a">)svg" +
            ViewBoxPatternSquare(lengths) + "</g></svg>");
  };
  const RendererBitmap expectedInFile = inFile(kTileOf64Units);
  ExpectVisibleBitmap(expectedInFile, "pattern_tile_in_file");
  editor::tests::CompareBitmapToBitmap(inFile(kTileInPercent), expectedInFile,
                                       "pattern_tile_in_file",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, PatternTilePercentagesFollowTheRootViewBox) {
  SVGDocument document = ParseIn64UnitViewBox("", ViewBoxPatternSquare(kTileInPercent));
  for (const std::string_view viewBox : {"0 0 64 64", "0 0 32 32", "0 0 128 128"}) {
    const std::string label = "pattern_tile_after_edit_" + std::string(viewBox);
    document.svgElement().setAttribute("viewBox", viewBox);
    SVGDocument fresh = ParseIn64UnitViewBox("", ViewBoxPatternSquare(kTileInPercent));
    fresh.svgElement().setAttribute("viewBox", viewBox);
    const RendererBitmap expected = RenderDocumentWithBackend(fresh, ActiveRendererBackend());
    ExpectVisibleBitmap(expected, label);
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithBackend(document, ActiveRendererBackend()), expected, label,
        editor::tests::PixelmatchIdentityParams());
  }
}

/// The pattern `#p` with the given attributes, whose content covers 64 units.
std::string WhitePattern(std::string_view attributes) {
  return R"(<pattern id="p" )" + std::string(attributes) +
         R"svg(><rect width="64" height="64" fill="white"/></pattern>)svg";
}

/// A square of 64 units that is painted with \p paint, below a smaller white one that is always
/// there.
RendererBitmap RenderSquareWithPaint(const std::string& defs, const std::string& paint) {
  return RenderIn64UnitViewBox(defs, R"(<rect width="64" height="64" )" + paint +
                                         R"svg(/><rect x="24" y="24" width="16" height="16"
                                           fill="white"/>)svg");
}

// SVG 2 section 14.3: the initial value of `width` and `height` of a pattern is 0, and a pattern
// with a size of 0 applies no paint. As for an explicit 0, a fallback color is still used, as in
// Chromium, although the specification applies no paint.
TEST_F(RendererRegressionTests, PatternWithoutASizeAppliesNoPaint) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view attributes;
    std::string_view templatePattern = "";
  };
  constexpr Case kCases[] = {
      {"no_size", ""},
      {"no_size_user_space", R"(patternUnits="userSpaceOnUse")"},
      {"no_size_view_box", R"(viewBox="0 0 64 64")"},
      {"no_size_view_box_user_space", R"(patternUnits="userSpaceOnUse" viewBox="0 0 64 64")"},
      {"only_width", R"(width="1")"},
      {"only_width_user_space", R"(patternUnits="userSpaceOnUse" width="64")"},
      {"only_width_view_box", R"(width="1" viewBox="0 0 64 64")"},
      {"only_height", R"(height="1")"},
      {"only_height_user_space", R"(patternUnits="userSpaceOnUse" height="64")"},
      {"no_size_in_template", R"(href="#t")", R"(<pattern id="t"/>)"},
      {"only_width_in_template", R"(href="#t")", R"(<pattern id="t" width="1"/>)"},
      {"zero_size", R"(width="0" height="0")"},
      {"zero_width_only", R"(width="0")"},
      {"zero_width_in_template", R"(href="#t" height="1")", R"(<pattern id="t" width="0"/>)"},
  };
  const std::pair<std::string, std::string> paints[] = {
      {R"svg(fill="url(#p)")svg", R"(fill="none")"},
      {R"svg(fill="url(#p) blue")svg", R"(fill="blue")"},
      {R"svg(fill="none" stroke-width="16" stroke="url(#p)")svg", R"(fill="none")"},
      {R"svg(fill="none" stroke-width="16" stroke="url(#p) blue")svg",
       R"(fill="none" stroke-width="16" stroke="blue")"},
  };
  for (const Case& testCase : kCases) {
    const std::string defs =
        std::string(testCase.templatePattern) + WhitePattern(testCase.attributes);
    for (const auto& [paint, expectedPaint] : paints) {
      SCOPED_TRACE(paint);
      const std::string label = "pattern_" + std::string(testCase.label);
      const RendererBitmap expected = RenderSquareWithPaint("", expectedPaint);
      ExpectVisibleBitmap(expected, label);
      editor::tests::CompareBitmapToBitmap(RenderSquareWithPaint(defs, paint), expected, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, PatternTakesAMissingSizeFromItsTemplates) {
  constexpr std::string_view kSize = R"(patternUnits="userSpaceOnUse" width="32" height="128")";
  const std::pair<std::string_view, std::string_view> cases[] = {
      {R"(<pattern id="t" patternUnits="userSpaceOnUse" width="32" height="128"/>)",
       R"(href="#t")"},
      {R"(<pattern id="t" height="128"/>)",
       R"(href="#t" patternUnits="userSpaceOnUse" width="32")"},
      {R"(<pattern id="t" width="32"/>)",
       R"(href="#t" patternUnits="userSpaceOnUse" height="128")"},
      {R"(<pattern id="u" height="128"/><pattern id="t" href="#u" width="32"/>)",
       R"(href="#t" patternUnits="userSpaceOnUse")"},
  };
  // The content covers the left half of the tile.
  const auto pattern = [](std::string_view attributes) {
    return R"(<pattern id="p" )" + std::string(attributes) +
           R"svg(><rect width="16" height="64" fill="white"/></pattern>)svg";
  };
  const std::string paint = R"svg(fill="url(#p)")svg";
  const RendererBitmap expected = RenderSquareWithPaint(pattern(kSize), paint);
  ExpectVisibleBitmap(expected, "pattern_size_from_template");
  for (const auto& [templates, attributes] : cases) {
    SCOPED_TRACE(templates);
    editor::tests::CompareBitmapToBitmap(
        RenderSquareWithPaint(std::string(templates) + pattern(attributes), paint), expected,
        "pattern_size_from_template", editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, PatternFollowsASizeThatIsAddedAndRemoved) {
  constexpr std::string_view kDefs = R"svg(<pattern id="t" patternUnits="userSpaceOnUse">
      <rect width="16" height="64" fill="white"/></pattern><pattern id="p" href="#t"/>)svg";
  constexpr std::string_view kContent = R"svg(<rect width="64" height="64" fill="url(#p)"/>
      <rect x="24" y="24" width="16" height="16" fill="white"/>)svg";
  /// All views refer to string literals. Without a value the attribute is removed.
  struct Edit {
    std::string_view selector;
    std::string_view attribute;
    std::optional<std::string_view> value;
    bool paints;  ///< Whether the pattern has a size after the edit.
  };
  constexpr Edit kEdits[] = {
      {"#p", "width", "32", false},          {"#p", "height", "64", true},
      {"#p", "width", std::nullopt, false},  {"#t", "width", "32", true},
      {"#p", "height", std::nullopt, false}, {"#t", "height", "64", true},
      {"#t", "width", "0", false},           {"#t", "width", std::nullopt, false},
  };
  const RendererBitmap painted = RenderIn64UnitViewBox(
      R"svg(<pattern id="p" patternUnits="userSpaceOnUse" width="32" height="64">
        <rect width="16" height="64" fill="white"/></pattern>)svg",
      kContent);
  const RendererBitmap blank =
      RenderIn64UnitViewBox("", R"(<rect x="24" y="24" width="16" height="16" fill="white"/>)");
  ExpectVisibleBitmap(painted, "pattern_size_edit_painted");
  ExpectVisibleBitmap(blank, "pattern_size_edit_blank");

  SVGDocument document = ParseIn64UnitViewBox(kDefs, kContent);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       blank, "pattern_size_edit_start",
                                       editor::tests::PixelmatchIdentityParams());
  for (std::size_t i = 0; i < std::size(kEdits); ++i) {
    const Edit& edit = kEdits[i];
    SCOPED_TRACE(testing::Message() << "edit " << i << ": " << edit.selector << " "
                                    << edit.attribute << "=" << edit.value.value_or("(removed)"));
    SVGElement element = document.querySelector(edit.selector).value();
    if (edit.value) {
      element.setAttribute(edit.attribute, *edit.value);
    } else {
      element.removeAttribute(edit.attribute);
    }
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithBackend(document, ActiveRendererBackend()), edit.paints ? painted : blank,
        "pattern_size_edit_" + std::to_string(i), editor::tests::PixelmatchIdentityParams());
  }
}

// SVG 2 section 8.8: a `<symbol>` that a `<use>` instantiates creates a viewport, also when the
// `<use>` is content of a pattern, mask, marker or `<feImage>`.
TEST_F(RendererRegressionTests, InstanceContentPercentagesReferToTheInstance) {
  constexpr ResourceContentCase kDirect = {"document", "", ""};
  const std::string image = std::string(R"svg( href=")svg") + std::string(kRedImageDataUri) +
                            R"svg(" preserveAspectRatio="none"/>)svg";
  const PercentageCase cases[] = {
      {"rect", R"svg(<rect width="50%" height="25%" fill="white"/>)svg",
       R"svg(<rect width="20" height="10" fill="white"/>)svg"},
      {"image", R"svg(<image width="50%" height="25%")svg" + image,
       R"svg(<image width="20" height="10")svg" + image},
      {"nested_svg", R"svg(<svg x="25%" y="10%" width="50%" height="25%">
         <rect width="50%" height="100%" fill="white"/></svg>)svg",
       R"svg(<rect x="10" y="4" width="10" height="10" fill="white"/>)svg"},
      {"use_position", R"svg(<use href="#r" x="25%" y="10%"/>)svg",
       R"svg(<use href="#r" x="10" y="4"/>)svg"},
      {"use_size", R"svg(<use href="#s" width="50%" height="25%"/>)svg",
       R"svg(<rect width="20" height="10" fill="white"/>)svg"},
      {"use_absolute_size", R"svg(<use href="#s" width="20" height="10"/>)svg",
       R"svg(<rect width="20" height="10" fill="white"/>)svg"},
  };
  std::vector<ResourceContentCase> containers(std::begin(kResourceContentCases),
                                              std::end(kResourceContentCases));
  containers.push_back(kDirect);
  for (const PercentageCase& testCase : cases) {
    for (const ResourceContentCase& container : containers) {
      const std::string label = "instance_percentage_in_" + std::string(container.label) + "_" +
                                std::string(testCase.label);
      const auto render = [&](const std::string& content) {
        return RenderIn64UnitViewBox(
            R"svg(<symbol id="a" overflow="visible">)svg" + content + "</symbol>",
            std::string(container.open) + R"svg(<use href="#a" width="40" height="40"/>)svg" +
                std::string(container.close));
      };
      const RendererBitmap expected = render(testCase.absolute);
      ExpectVisibleBitmap(expected, label);
      editor::tests::CompareBitmapToBitmap(render(testCase.relative), expected, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// Percentages in pattern, mask and marker content refer to the viewport the element is defined in,
// not to that of the element it applies to. A `viewBox` on the pattern or marker changes the user
// units of its content, but SVG 2 section 8.8 does not make it a viewport.
TEST_F(RendererRegressionTests, ResourceContentPercentagesReferToTheViewportOfTheDefinition) {
  /// All views refer to string literals.
  struct Resource {
    std::string_view label;
    std::string_view open;
    std::string_view close;
    std::string_view user;
  };
  constexpr Resource kResources[] = {
      {"pattern", R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="64" height="64">)svg",
       "</pattern>", R"svg(<rect width="64" height="64" fill="url(#c)"/>)svg"},
      {"pattern_view_box", R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="64"
         height="64" viewBox="0 0 128 128">)svg",
       "</pattern>", R"svg(<rect width="64" height="64" fill="url(#c)"/>)svg"},
      {"mask", R"svg(<mask id="c" maskUnits="userSpaceOnUse" width="64" height="64">)svg",
       "</mask>", R"svg(<rect width="64" height="64" fill="white" mask="url(#c)"/>)svg"},
      {"marker", R"svg(<marker id="c" markerUnits="userSpaceOnUse" markerWidth="64"
         markerHeight="64">)svg",
       "</marker>", R"svg(<path d="M0 0H1" marker-start="url(#c)"/>)svg"},
      {"marker_view_box", R"svg(<marker id="c" markerUnits="userSpaceOnUse" markerWidth="64"
         markerHeight="64" viewBox="0 0 128 128">)svg",
       "</marker>", R"svg(<path d="M0 0H1" marker-start="url(#c)"/>)svg"},
  };
  /// Where the resource is defined and used, and the size that half the width and a quarter of the
  /// height stand for there. All views refer to string literals.
  struct Place {
    std::string_view label;
    std::string_view definitionOpen;
    std::string_view definitionClose;
    std::string_view userOpen;
    std::string_view userClose;
    std::string_view absolute;
  };
  constexpr std::string_view kNested = R"svg(<svg width="32" height="32" overflow="visible">)svg";
  constexpr std::string_view kOfDocument = R"svg(<rect width="32" height="16" fill="white"/>)svg";
  constexpr std::string_view kOfNested = R"svg(<rect width="16" height="8" fill="white"/>)svg";
  const Place places[] = {
      {"in_document", "", "", "", "", kOfDocument},
      {"defined_in_nested_svg", kNested, "</svg>", "", "", kOfNested},
      {"used_in_nested_svg", "", "", kNested, "</svg>", kOfDocument},
      {"defined_in_symbol", R"svg(<symbol viewBox="0 0 16 16">)svg", "</symbol>", "", "",
       kOfDocument},
      {"defined_in_resources_in_symbol",
       R"svg(<symbol viewBox="0 0 16 16"><mask><marker viewBox="0 0 8 8">)svg",
       "</marker></mask></symbol>", "", "", kOfDocument},
      {"defined_in_symbol_in_resource",
       R"svg(<symbol viewBox="0 0 16 16"><mask><symbol viewBox="0 0 8 8">)svg",
       "</symbol></mask></symbol>", "", "", kOfDocument},
      {"defined_in_nested_svg_in_resource",
       R"svg(<symbol viewBox="0 0 16 16"><mask><svg width="32" height="32" overflow="visible">)svg",
       "</svg></mask></symbol>", "", "", kOfNested},
  };
  for (const Place& place : places) {
    for (const Resource& resource : kResources) {
      const std::string label =
          "percentage_of_" + std::string(resource.label) + "_" + std::string(place.label);
      const auto render = [&](std::string_view content) {
        return RenderIn64UnitViewBox(
            std::string(place.definitionOpen) + std::string(resource.open) + std::string(content) +
                std::string(resource.close) + std::string(place.definitionClose),
            std::string(place.userOpen) + std::string(resource.user) +
                std::string(place.userClose));
      };
      const RendererBitmap expected = render(place.absolute);
      ExpectVisibleBitmap(expected, label);
      editor::tests::CompareBitmapToBitmap(
          render(R"svg(<rect width="50%" height="25%" fill="white"/>)svg"), expected, label,
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// Percentages that refer to a viewport of 16x16 units, and the lengths they stand for. All views
/// refer to string literals.
struct PercentageOf16UnitsCase {
  std::string_view label;
  std::string_view relative;
  std::string_view absolute;
};

/// Shapes and strokes with percentages.
constexpr PercentageOf16UnitsCase kPercentagesOf16Units[] = {
    {"rect", R"svg(<rect width="50%" height="25%" fill="white"/>)svg",
     R"svg(<rect width="8" height="4" fill="white"/>)svg"},
    {"stroke_width", R"svg(<path d="M0 8H16" stroke="white" stroke-width="25%"/>)svg",
     R"svg(<path d="M0 8H16" stroke="white" stroke-width="4"/>)svg"},
    {"dashes", R"svg(<path d="M0 8H16" stroke="white" stroke-width="4" stroke-dasharray="25%"
       stroke-dashoffset="12.5%"/>)svg",
     R"svg(<path d="M0 8H16" stroke="white" stroke-width="4" stroke-dasharray="4"
       stroke-dashoffset="2"/>)svg"},
};

// SVG 2 section 8.8: the viewBox of a `<symbol>` is the viewport that percentages of shapes and
// strokes in an instance refer to.
TEST_F(RendererRegressionTests, InstanceContentPercentagesReferToTheViewBoxOfTheSymbol) {
  std::vector<ResourceContentCase> containers(std::begin(kResourceContentCases),
                                              std::end(kResourceContentCases));
  containers.push_back({"document", "", ""});
  for (const PercentageOf16UnitsCase& testCase : kPercentagesOf16Units) {
    for (const ResourceContentCase& container : containers) {
      const std::string label = "symbol_view_box_percentage_in_" + std::string(container.label) +
                                "_" + std::string(testCase.label);
      const auto render = [&](std::string_view content) {
        return RenderIn64UnitViewBox(
            R"svg(<symbol id="a" viewBox="0 0 16 16" overflow="visible">)svg" +
                std::string(content) + "</symbol>",
            std::string(container.open) + R"svg(<use href="#a" width="32" height="32"/>)svg" +
                std::string(container.close));
      };
      const RendererBitmap expected = render(testCase.absolute);
      ExpectVisibleBitmap(expected, label);
      editor::tests::CompareBitmapToBitmap(render(testCase.relative), expected, label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// A `transform-origin` in percent refers to the viewport, which a `viewBox` on a pattern or marker
// does not change.
TEST_F(RendererRegressionTests, TransformOriginInResourceContentRefersToTheViewport) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view open;
    std::string_view close;
  };
  constexpr Case kCases[] = {
      {"pattern", R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="64" height="64"
         viewBox="0 0 128 128">)svg",
       R"svg(</pattern><rect width="64" height="64" fill="url(#c)"/>)svg"},
      {"group_in_pattern",
       R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="64" height="64"
         viewBox="0 0 128 128"><g>)svg",
       R"svg(</g></pattern><rect width="64" height="64" fill="url(#c)"/>)svg"},
      {"marker", R"svg(<marker id="c" markerUnits="userSpaceOnUse" markerWidth="64"
         markerHeight="64" viewBox="0 0 128 128">)svg",
       R"svg(</marker><path d="M0 0H1" marker-start="url(#c)"/>)svg"},
  };
  for (const Case& testCase : kCases) {
    const std::string label = "transform_origin_in_" + std::string(testCase.label);
    const auto render = [&](std::string_view origin) {
      return RenderIn64UnitViewBox(
          "", std::string(testCase.open) +
                  R"svg(<rect width="16" height="16" fill="white" transform="scale(2)"
              transform-origin=")svg" +
                  std::string(origin) + R"svg("/>)svg" + std::string(testCase.close));
    };
    const RendererBitmap expected = render("16 8");
    ExpectVisibleBitmap(expected, label);
    editor::tests::CompareBitmapToBitmap(render("25% 12.5%"), expected, label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// A query between two frames may meet the copy of a target whose filtered element or `<pattern>` is
// gone.
TEST_F(RendererRegressionTests, QueryAfterRemovingTheHostOfAnOffscreenBranch) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view content;
  };
  constexpr Case kCases[] = {
      {"fe_image_host", R"svg(<defs><g id="c"><rect width="50%" height="25%" fill="white"/></g>
         <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
           <feImage href="#c"/></filter></defs>
         <rect id="removed" width="64" height="64" filter="url(#f)"/>)svg"},
      {"pattern", R"svg(<pattern id="removed" patternUnits="userSpaceOnUse" width="64" height="64">
           <use href="#r" x="25%"/></pattern><rect width="64" height="64" fill="url(#removed)"/>)svg"},
  };
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.label);
    SVGDocument document = ParseIn64UnitViewBox(
        "", std::string(testCase.content) +
                R"svg(<path id="shape" d="M0 48H20" stroke="white" stroke-width="4"/>)svg");
    std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
    ASSERT_THAT(renderer, testing::NotNull());
    renderer->draw(document);
    ExpectVisibleBitmap(renderer->takeSnapshot(), testCase.label);

    document.querySelector("#removed")->remove();
    EXPECT_THAT(document.querySelector("#shape")->cast<SVGGeometryElement>().computedPathLength(),
                testing::DoubleEq(20.0));

    renderer->draw(document);
    const RendererBitmap expected =
        RenderIn64UnitViewBox("", R"svg(<path d="M0 48H20" stroke="white" stroke-width="4"/>)svg");
    ExpectVisibleBitmap(expected, testCase.label);
    editor::tests::CompareBitmapToBitmap(renderer->takeSnapshot(), expected,
                                         "removed_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// The instance around a nested `<use>` keeps drawing, and the nested one keeps its viewport, when
// the document is drawn again and when a change builds the shadow trees again.
TEST_F(RendererRegressionTests, NestedInstanceFollowsItsViewportAfterChanges) {
  std::vector<ResourceContentCase> containers(std::begin(kResourceContentCases),
                                              std::end(kResourceContentCases));
  containers.push_back({"document", "", ""});
  const RendererBitmap initial =
      RenderIn64UnitViewBox("", R"svg(<rect width="20" height="10" fill="white"/>)svg");
  const RendererBitmap wider =
      RenderIn64UnitViewBox("", R"svg(<rect width="30" height="10" fill="white"/>)svg");
  // The outer `<use>` is 20 units wide instead of 40.
  const RendererBitmap narrowOuter =
      RenderIn64UnitViewBox("", R"svg(<rect width="15" height="10" fill="white"/>)svg");
  // A viewBox of 40x40 is halved and centered in the instance of 20x40.
  const RendererBitmap scaled =
      RenderIn64UnitViewBox("", R"svg(<rect y="10" width="15" height="5" fill="white"/>)svg");
  ExpectVisibleBitmap(initial, "nested_instance_initial");
  ExpectVisibleBitmap(wider, "nested_instance_wider");
  ExpectVisibleBitmap(narrowOuter, "nested_instance_narrow_outer");
  ExpectVisibleBitmap(scaled, "nested_instance_scaled");

  for (const ResourceContentCase& container : containers) {
    SVGDocument document = ParseIn64UnitViewBox(
        R"svg(<symbol id="a" overflow="visible">
          <use id="inner" href="#s" width="50%" height="25%"/></symbol>)svg",
        std::string(container.open) +
            R"svg(<use id="outer" href="#a" width="40" height="40"/>)svg" +
            std::string(container.close));
    std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
    ASSERT_THAT(renderer, testing::NotNull());
    const std::string label = "nested_instance_in_" + std::string(container.label);
    const auto draw = [&] {
      renderer->draw(document);
      return renderer->takeSnapshot();
    };

    editor::tests::CompareBitmapToBitmap(draw(), initial, label + "_first",
                                         editor::tests::PixelmatchIdentityParams());
    editor::tests::CompareBitmapToBitmap(draw(), initial, label + "_unchanged",
                                         editor::tests::PixelmatchIdentityParams());

    document.querySelector("#inner")->setAttribute("width", "75%");
    editor::tests::CompareBitmapToBitmap(draw(), wider, label + "_wider",
                                         editor::tests::PixelmatchIdentityParams());

    document.querySelector("#outer")->setAttribute("width", "20");
    editor::tests::CompareBitmapToBitmap(draw(), narrowOuter, label + "_narrow_outer",
                                         editor::tests::PixelmatchIdentityParams());

    document.querySelector("#a")->setAttribute("viewBox", "0 0 40 40");
    editor::tests::CompareBitmapToBitmap(draw(), scaled, label + "_scaled",
                                         editor::tests::PixelmatchIdentityParams());
    editor::tests::CompareBitmapToBitmap(draw(), scaled, label + "_scaled_unchanged",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// The position of text follows the same viewports as the size of a shape.
TEST_F(RendererRegressionTests, TextPositionPercentagesReferToTheNearestViewport) {
  if (!IsTextBuiltIn()) {
    GTEST_SKIP() << "Requires built-in text support";
  }
  constexpr std::string_view kRelative =
      R"svg(<text x="25%" y="50%" font-size="12" fill="white">HE</text>)svg";
  constexpr std::string_view kOfDocument =
      R"svg(<text x="16" y="32" font-size="12" fill="white">HE</text>)svg";
  constexpr std::string_view kOfInstance =
      R"svg(<text x="10" y="20" font-size="12" fill="white">HE</text>)svg";
  std::vector<ResourceContentCase> containers(std::begin(kResourceContentCases),
                                              std::end(kResourceContentCases));
  containers.push_back({"document", "", ""});
  for (const ResourceContentCase& container : containers) {
    const auto render = [&](std::string_view text) {
      return RenderIn64UnitViewBox(
          "", std::string(container.open) + std::string(text) + std::string(container.close));
    };
    const auto renderInstance = [&](std::string_view text) {
      return RenderIn64UnitViewBox(
          R"svg(<symbol id="a" overflow="visible">)svg" + std::string(text) + "</symbol>",
          std::string(container.open) + R"svg(<use href="#a" width="40" height="40"/>)svg" +
              std::string(container.close));
    };
    const std::string label = "text_percentage_in_" + std::string(container.label);
    const RendererBitmap expected = render(kOfDocument);
    ExpectVisibleBitmap(expected, label);
    editor::tests::CompareBitmapToBitmap(render(kRelative), expected, label,
                                         editor::tests::PixelmatchIdentityParams());

    const std::string instanceLabel = "instance_" + label;
    const RendererBitmap expectedInstance = renderInstance(kOfInstance);
    ExpectVisibleBitmap(expectedInstance, instanceLabel);
    editor::tests::CompareBitmapToBitmap(renderInstance(kRelative), expectedInstance, instanceLabel,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// Filter Effects 1: `<feImage>` renders an element as a `<use>` would. So percentages in it refer
// to the viewport of the filtered element, wherever the target is defined.
TEST_F(RendererRegressionTests, FeImageContentPercentagesReferToTheFilteredElement) {
  constexpr std::string_view kFilter =
      R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64"
        color-interpolation-filters="sRGB"><feImage href="#c"/></filter>)svg";
  constexpr std::string_view kHost = R"svg(<rect width="64" height="64" filter="url(#f)"/>)svg";
  constexpr std::string_view kNested = R"svg(<svg width="32" height="32" overflow="visible">)svg";
  /// Half the width and a quarter of the height of the viewport. All views refer to string
  /// literals.
  struct Content {
    std::string_view label;
    std::string_view markup;
  };
  constexpr Content kContents[] = {
      {"rect", R"svg(<rect width="50%" height="25%" fill="white"/>)svg"},
      {"nested_svg", R"svg(<svg width="50%" height="25%">
         <rect width="100%" height="100%" fill="white"/></svg>)svg"},
      {"use_size", R"svg(<use href="#s" width="50%" height="25%"/>)svg"},
  };
  for (const Content& content : kContents) {
    const std::string group = R"svg(<g id="c">)svg" + std::string(content.markup) + "</g>";
    const std::string nestedHost = std::string(kNested) + std::string(kHost) + "</svg>";
    /// The size that the content has for the filtered element.
    struct Place {
      std::string_view label;  ///< A string literal.
      std::string defs;
      std::string body;
      std::string_view expected;  ///< A string literal.
    };
    constexpr std::string_view kOfDocument = R"svg(<rect width="32" height="16" fill="white"/>)svg";
    constexpr std::string_view kOfNested = R"svg(<rect width="16" height="8" fill="white"/>)svg";
    const Place places[] = {
        {"target_in_nested_svg", std::string(kNested) + group + "</svg>", std::string(kHost),
         kOfDocument},
        {"host_in_nested_svg", group, nestedHost, kOfNested},
        {"both_in_nested_svg", "",
         std::string(kNested) + "<defs>" + group + "</defs>" + std::string(kHost) + "</svg>",
         kOfNested},
        {"host_in_instance",
         group + R"svg(<symbol id="a" overflow="visible">)svg" + std::string(kHost) + "</symbol>",
         R"svg(<use href="#a" width="40" height="40"/>)svg",
         R"svg(<rect width="20" height="10" fill="white"/>)svg"},
    };
    for (const Place& place : places) {
      const std::string label =
          "fe_image_" + std::string(content.label) + "_" + std::string(place.label);
      const RendererBitmap expected = RenderIn64UnitViewBox("", place.expected);
      ExpectVisibleBitmap(expected, label);
      editor::tests::CompareBitmapToBitmap(
          RenderIn64UnitViewBox(std::string(kFilter) + place.defs, place.body), expected, label,
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

// Two filtered elements in different viewports do not share the image of their common target, in
// the first frame or in a later one.
TEST_F(RendererRegressionTests, FeImageTargetOfHostsInTwoViewportsIsDrawnForEach) {
  constexpr std::string_view kDefs =
      R"svg(<g id="c"><rect width="50%" height="25%" fill="white"/></g>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="32" height="32"
          color-interpolation-filters="sRGB"><feImage href="#c"/></filter>)svg";
  constexpr std::string_view kOuter = R"svg(<rect width="32" height="32" filter="url(#f)"/>)svg";
  constexpr std::string_view kInner = R"svg(<svg y="32" width="32" height="32">
      <rect width="32" height="32" filter="url(#f)"/></svg>)svg";
  const RendererBitmap expected =
      RenderIn64UnitViewBox("", R"svg(<rect width="32" height="16" fill="white"/>
        <rect y="32" width="16" height="8" fill="white"/>)svg");
  ExpectVisibleBitmap(expected, "fe_image_two_viewports");
  for (const bool outerFirst : {true, false}) {
    SCOPED_TRACE(outerFirst);
    const std::string hosts = outerFirst ? std::string(kOuter) + std::string(kInner)
                                         : std::string(kInner) + std::string(kOuter);
    SVGDocument document = ParseSvg(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128"
          viewBox="0 0 64 64"><defs>)svg" +
        std::string(kDefs) + "</defs>" + hosts + "</svg>");
    std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
    ASSERT_THAT(renderer, testing::NotNull());
    for (const std::string_view frame : {"first", "second"}) {
      renderer->draw(document);
      editor::tests::CompareBitmapToBitmap(renderer->takeSnapshot(), expected,
                                           "fe_image_two_viewports_" + std::string(frame),
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// SVG 2 section 8.8: a `clipPath` does not create a viewport either.
TEST_F(RendererRegressionTests, ClipPathContentPercentagesReferToTheViewportOfTheDefinition) {
  constexpr std::string_view kUser =
      R"svg(<rect width="64" height="64" fill="white" clip-path="url(#c)"/>)svg";
  constexpr std::string_view kNested = R"svg(<svg width="32" height="32" overflow="visible">)svg";
  const auto clip = [](std::string_view content) {
    return R"svg(<clipPath id="c">)svg" + std::string(content) + "</clipPath>";
  };
  const std::string half = clip(R"svg(<rect width="50%" height="25%"/>)svg");
  const std::string user(kUser);
  const std::string nested(kNested);
  constexpr std::string_view kOfDocument = R"svg(<rect width="32" height="16" fill="white"/>)svg";
  struct Case {
    std::string_view label;  ///< A string literal.
    std::string defs;
    std::string body;
    std::string expected;
  };
  const Case cases[] = {
      {"rect", half, user, std::string(kOfDocument)},
      {"circle", clip(R"svg(<circle cx="50%" cy="25%" r="12.5%"/>)svg"), user,
       R"svg(<clipPath id="d"><circle cx="32" cy="16" r="8"/></clipPath>
         <rect width="64" height="64" fill="white" clip-path="url(#d)"/>)svg"},
      {"use_position", clip(R"svg(<use href="#r" x="25%" y="12.5%"/>)svg"), user,
       R"svg(<rect x="16" y="8" width="8" height="6" fill="white"/>)svg"},
      {"defined_in_nested_svg", nested + half + "</svg>", user,
       R"svg(<rect width="16" height="8" fill="white"/>)svg"},
      {"used_in_nested_svg", half, nested + user + "</svg>", std::string(kOfDocument)},
      {"defined_in_symbol", R"svg(<symbol viewBox="0 0 16 16">)svg" + half + "</symbol>", user,
       std::string(kOfDocument)},
      {"used_in_instance",
       half + R"svg(<symbol id="a" overflow="visible">)svg" + user + "</symbol>",
       R"svg(<use href="#a" width="40" height="40"/>)svg", std::string(kOfDocument)},
  };
  for (const Case& testCase : cases) {
    const std::string label = "clip_path_percentage_" + std::string(testCase.label);
    const RendererBitmap expected = RenderIn64UnitViewBox("", testCase.expected);
    ExpectVisibleBitmap(expected, label);
    editor::tests::CompareBitmapToBitmap(RenderIn64UnitViewBox(testCase.defs, testCase.body),
                                         expected, label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// SVG 2 section 5.5: a zero `width` or `height` on a `<use>` disables rendering of the referenced
// `<symbol>` or `<svg>`. A negative `calc()` is clamped to zero.
TEST_F(RendererRegressionTests, ZeroUseSizeDisablesRendering) {
  struct TargetCase {
    std::string_view label;
    std::string_view markup;
  };
  constexpr TargetCase kTargets[] = {
      {"symbol", R"svg(<symbol id="s" width="30" height="10" overflow="visible">
        <rect width="20" height="10" fill="white"/></symbol>)svg"},
      {"svg", R"svg(<svg id="s" width="30" height="10" overflow="visible">
        <rect width="20" height="10" fill="white"/></svg>)svg"},
  };
  constexpr std::string_view kSizes[] = {
      R"svg(width="0")svg",
      R"svg(height="0")svg",
      R"svg(width="calc(-5px)")svg",
      R"svg(height="var(--h)" style="--h: calc(5px - 10px)")svg",
  };
  const RendererBitmap empty = RenderReferenceContract("");
  for (const TargetCase& target : kTargets) {
    const std::string defs = "<defs>" + std::string(target.markup) + "</defs>";
    ExpectVisibleBitmap(RenderReferenceContract(defs + R"svg(<use href="#s"/>)svg"),
                        "zero_use_size_" + std::string(target.label) + "_visible");
    for (const std::string_view size : kSizes) {
      SCOPED_TRACE(size);
      SCOPED_TRACE(target.label);
      editor::tests::CompareBitmapToBitmap(
          RenderReferenceContract(defs + R"svg(<use href="#s" )svg" + std::string(size) + "/>"),
          empty, "zero_use_size", editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, UseInsideResourceContentFollowsEdits) {
  for (const ResourceContentCase& container : kResourceContentCases) {
    SVGDocument document = instantiateSubtree(
        R"svg(<defs><svg id="s" width="8" height="6" viewBox="0 0 2 1" style="x: 16px; y: 4px">
          <rect width="2" height="1" fill="white"/></svg></defs>)svg" +
            std::string(container.open) +
            R"svg(<use id="use" href="#s" width="2em" height="1em" font-size="10"/>)svg" +
            std::string(container.close),
        {}, Vector2i(64, 64));
    std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
    ASSERT_THAT(renderer, testing::NotNull());
    const std::string label = "edited_use_in_" + std::string(container.label);
    renderer->draw(document);
    editor::tests::CompareBitmapToBitmap(
        renderer->takeSnapshot(),
        RenderReferenceContract(
            R"svg(<rect x="16" y="4" width="20" height="10" fill="white"/>)svg"),
        label + "_first", editor::tests::PixelmatchIdentityParams());

    document.querySelector("#use")->setAttribute("font-size", "15");
    renderer->draw(document);
    editor::tests::CompareBitmapToBitmap(
        renderer->takeSnapshot(),
        RenderReferenceContract(
            R"svg(<rect x="16" y="4" width="30" height="15" fill="white"/>)svg"),
        label + "_font", editor::tests::PixelmatchIdentityParams());

    document.querySelector("#s")->setAttribute("style", "x: 24px");
    renderer->draw(document);
    editor::tests::CompareBitmapToBitmap(
        renderer->takeSnapshot(),
        RenderReferenceContract(R"svg(<rect x="24" width="30" height="15" fill="white"/>)svg"),
        label + "_position", editor::tests::PixelmatchIdentityParams());
  }
}

// A cycle that passes through a sized `<use>` drops the same link as one through a nested `<svg>`.
TEST_F(RendererRegressionTests, RecursiveResourceThroughSizedUseDropsOnlyClosingLink) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view content;  ///< Content of the sized element, which refers back to `#c`.
    std::string_view open;
    std::string_view close;
  };
  constexpr Case kCases[] = {
      {"pattern", R"svg(<rect width="1" height="2" fill="green"/>
         <rect x="1" width="1" height="2" fill="url(#c) blue"/>)svg",
       R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="32" height="32">)svg",
       R"svg(</pattern><rect width="64" height="64" fill="url(#c)"/>)svg"},
      {"mask", R"svg(<rect width="1" height="2" fill="white"/>
         <rect x="1" width="1" height="2" fill="white" mask="url(#c)"/>)svg",
       R"svg(<mask id="c" maskUnits="userSpaceOnUse" width="64" height="64">)svg",
       R"svg(</mask><rect width="64" height="64" fill="green" mask="url(#c)"/>)svg"},
      {"marker", R"svg(<rect width="1" height="2" fill="green"/>
         <path d="M1 0H2" stroke="blue" marker-start="url(#c)"/>)svg",
       R"svg(<marker id="c" markerUnits="userSpaceOnUse" markerWidth="64" markerHeight="64">)svg",
       R"svg(</marker><path d="M8 8H9" marker-start="url(#c)"/>)svg"},
  };
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.label);
    const std::string content(testCase.content);
    const RendererBitmap actual =
        RenderReferenceContract(R"svg(<defs><symbol id="s" viewBox="0 0 2 2">)svg" + content +
                                "</symbol></defs>" + std::string(testCase.open) +
                                R"svg(<use href="#s" x="4" y="4" width="16" height="16"/>)svg" +
                                std::string(testCase.close));
    const RendererBitmap expected = RenderReferenceContract(
        std::string(testCase.open) +
        R"svg(<svg x="4" y="4" width="16" height="16" viewBox="0 0 2 2">)svg" + content + "</svg>" +
        std::string(testCase.close));
    ExpectVisibleBitmap(expected, testCase.label);
    editor::tests::CompareBitmapToBitmap(
        actual, expected, "recursive_through_sized_use_" + std::string(testCase.label),
        editor::tests::PixelmatchIdentityParams());
  }
}

// Cross-type marker <-> mask and marker <-> pattern recursion drops only the cycle-closing link.
TEST_F(RendererRegressionTests, MarkerRecursiveViaMaskAndPatternDropsOnlyClosingLink) {
  {
    const auto actual = RenderReferenceContract(R"svg(
      <mask id="mask1">
        <path d="M 0 32 L 32 32 L 64 32" fill="none" stroke="white" stroke-width="20"
              marker-mid="url(#m1)"/>
      </mask>
      <marker id="m1" markerWidth="32" markerHeight="32" refX="16" refY="16" markerUnits="userSpaceOnUse">
        <rect x="0" y="0" width="32" height="32" fill="green" mask="url(#mask1)"/>
      </marker>
      <path d="M 8 32 L 32 32 L 56 32" fill="none" stroke="none" marker-mid="url(#m1)"/>
    )svg");
    const auto expected = RenderReferenceContract(R"svg(
      <mask id="mask1">
        <path d="M 0 32 L 32 32 L 64 32" fill="none" stroke="white" stroke-width="20"/>
      </mask>
      <marker id="m1" markerWidth="32" markerHeight="32" refX="16" refY="16" markerUnits="userSpaceOnUse">
        <rect x="0" y="0" width="32" height="32" fill="green" mask="url(#mask1)"/>
      </marker>
      <path d="M 8 32 L 32 32 L 56 32" fill="none" stroke="none" marker-mid="url(#m1)"/>
    )svg");
    ExpectVisibleBitmap(expected, "marker_recursive_via_mask_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected, "marker_recursive_via_mask",
                                         editor::tests::PixelmatchIdentityParams());
  }
  {
    const auto actual = RenderReferenceContract(R"svg(
      <pattern id="p1" patternUnits="userSpaceOnUse" width="16" height="16">
        <path d="M 0 8 L 8 8 L 16 8" fill="none" stroke="green" stroke-width="4"
              marker-mid="url(#m1)"/>
      </pattern>
      <marker id="m1" markerWidth="32" markerHeight="32" refX="16" refY="16" markerUnits="userSpaceOnUse">
        <rect x="0" y="0" width="32" height="32" fill="url(#p1)"/>
      </marker>
      <path d="M 8 32 L 32 32 L 56 32" fill="none" stroke="none" marker-mid="url(#m1)"/>
    )svg");
    const auto expected = RenderReferenceContract(R"svg(
      <pattern id="p1" patternUnits="userSpaceOnUse" width="16" height="16">
        <path d="M 0 8 L 8 8 L 16 8" fill="none" stroke="green" stroke-width="4"/>
      </pattern>
      <marker id="m1" markerWidth="32" markerHeight="32" refX="16" refY="16" markerUnits="userSpaceOnUse">
        <rect x="0" y="0" width="32" height="32" fill="url(#p1)"/>
      </marker>
      <path d="M 8 32 L 32 32 L 56 32" fill="none" stroke="none" marker-mid="url(#m1)"/>
    )svg");
    ExpectVisibleBitmap(expected, "marker_recursive_via_pattern_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected, "marker_recursive_via_pattern",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// Pattern recursion through inherited fill/stroke, nested patterns, and indirect chains drops only
// the cycle-closing paint layer and preserves the remaining strokes/fills and tiling.
TEST_F(RendererRegressionTests, PatternCircularReferencesDropOnlyClosingPaintLayer) {
  // 1. Recursive on inherited fill: inner rect keeps its stroke and tiles.
  {
    const auto actual = RenderReferenceContract(R"svg(
      <g fill="url(#patt1)">
        <pattern id="patt1" patternUnits="userSpaceOnUse" width="16" height="16">
          <rect x="2" y="2" width="12" height="12" stroke="green" stroke-width="2"/>
        </pattern>
        <rect x="8" y="8" width="48" height="48"/>
      </g>
    )svg");
    const auto expected = RenderReferenceContract(R"svg(
      <pattern id="patt1" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="2" y="2" width="12" height="12" fill="none" stroke="green" stroke-width="2"/>
      </pattern>
      <rect x="8" y="8" width="48" height="48" fill="url(#patt1)"/>
    )svg");
    ExpectVisibleBitmap(expected, "pattern_recursive_inherited_fill_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected, "pattern_recursive_inherited_fill",
                                         editor::tests::PixelmatchIdentityParams());
  }
  // 2. Recursive on inherited stroke: inner rect keeps its fill and tiles.
  {
    const auto actual = RenderReferenceContract(R"svg(
      <g stroke="url(#patt1)">
        <pattern id="patt1" patternUnits="userSpaceOnUse" width="16" height="16">
          <rect x="2" y="2" width="12" height="12" fill="green"/>
        </pattern>
        <rect x="8" y="8" width="48" height="48" fill="none" stroke-width="8"/>
      </g>
    )svg");
    const auto expected = RenderReferenceContract(R"svg(
      <pattern id="patt1" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="2" y="2" width="12" height="12" fill="green" stroke="none"/>
      </pattern>
      <rect x="8" y="8" width="48" height="48" fill="none" stroke="url(#patt1)" stroke-width="8"/>
    )svg");
    ExpectVisibleBitmap(expected, "pattern_recursive_inherited_stroke_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected, "pattern_recursive_inherited_stroke",
                                         editor::tests::PixelmatchIdentityParams());
  }
  // 3. Nested pattern inheriting recursive fill from enclosing parent pattern.
  {
    const auto actual = RenderReferenceContract(R"svg(
      <pattern id="patt1" patternUnits="userSpaceOnUse" width="16" height="16" fill="url(#patt1)">
        <pattern id="patt2" patternUnits="userSpaceOnUse" width="16" height="16">
          <rect x="2" y="2" width="12" height="12" stroke="green" stroke-width="2"/>
        </pattern>
        <rect x="4" y="4" width="8" height="8" fill="blue"/>
      </pattern>
      <rect x="8" y="8" width="48" height="48" fill="url(#patt2)"/>
    )svg");
    const auto expected = RenderReferenceContract(R"svg(
      <pattern id="patt1" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="4" y="4" width="8" height="8" fill="blue"/>
      </pattern>
      <pattern id="patt2" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="2" y="2" width="12" height="12" fill="url(#patt1)" stroke="green" stroke-width="2"/>
      </pattern>
      <rect x="8" y="8" width="48" height="48" fill="url(#patt2)"/>
    )svg");
    ExpectVisibleBitmap(expected, "nested_pattern_inheriting_recursive_fill_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "nested_pattern_inheriting_recursive_fill",
                                         editor::tests::PixelmatchIdentityParams());
  }
  // 4. Indirect 3-hop pattern cycle: patt1 -> patt2 -> patt3 -> patt1 drops only patt3 -> patt1.
  {
    const auto actual = RenderReferenceContract(R"svg(
      <pattern id="patt1" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="1" y="1" width="14" height="14" fill="url(#patt2)" stroke="red" stroke-width="2"/>
      </pattern>
      <pattern id="patt2" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="3" y="3" width="10" height="10" fill="url(#patt3)" stroke="green" stroke-width="2"/>
      </pattern>
      <pattern id="patt3" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="5" y="5" width="6" height="6" fill="url(#patt1)" stroke="blue" stroke-width="2"/>
      </pattern>
      <rect x="8" y="8" width="48" height="48" fill="url(#patt1)"/>
    )svg");
    const auto expected = RenderReferenceContract(R"svg(
      <pattern id="patt1" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="1" y="1" width="14" height="14" fill="url(#patt2)" stroke="red" stroke-width="2"/>
      </pattern>
      <pattern id="patt2" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="3" y="3" width="10" height="10" fill="url(#patt3)" stroke="green" stroke-width="2"/>
      </pattern>
      <pattern id="patt3" patternUnits="userSpaceOnUse" width="16" height="16">
        <rect x="5" y="5" width="6" height="6" fill="none" stroke="blue" stroke-width="2"/>
      </pattern>
      <rect x="8" y="8" width="48" height="48" fill="url(#patt1)"/>
    )svg");
    ExpectVisibleBitmap(expected, "pattern_recursive_indirect_on_child_visible");
    editor::tests::CompareBitmapToBitmap(actual, expected, "pattern_recursive_indirect_on_child",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// A 3-hop feImage recursion chain (rect1 -> f1 -> rect2 -> f2 -> rect3 -> f3 -> rect1) drops only
// the cycle-closing feImage link back to rect1 while preserving the preceding feFlood/feMerge
// output.
TEST_F(RendererRegressionTests, FeImageThreeHopCycleDropsOnlyClosingLink) {
  const auto actual = RenderReferenceContract(R"svg(
    <defs>
      <filter id="f1" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
        <feImage href="#rect2" result="img"/>
      </filter>
      <filter id="f2" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
        <feImage href="#rect3" result="img"/>
      </filter>
      <filter id="f3" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
        <feFlood flood-color="green" result="bg"/>
        <feImage href="#rect1" result="loop"/>
        <feMerge>
          <feMergeNode in="bg"/>
          <feMergeNode in="loop"/>
        </feMerge>
      </filter>
      <rect id="rect2" x="8" y="8" width="48" height="48" fill="red" filter="url(#f2)"/>
      <rect id="rect3" x="8" y="8" width="48" height="48" fill="red" filter="url(#f3)"/>
    </defs>
    <rect id="rect1" x="8" y="8" width="48" height="48" fill="red" filter="url(#f1)"/>
  )svg");
  const auto expected = RenderReferenceContract(R"svg(
    <rect x="0" y="0" width="64" height="64" fill="green"/>
  )svg");
  ExpectVisibleBitmap(expected, "feimage_three_hop_cycle_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "feimage_three_hop_cycle",
                                       editor::tests::PixelmatchIdentityParams());
}

// A long linearGradient href chain ending in a loop (lg1 -> lg2 -> ... -> lg7 -> lg3) keeps all
// attributes and stops collected before the back-edge closes, including spreadMethod="reflect"
// from lg7.
TEST_F(RendererRegressionTests, LinearGradientLongHrefChainIntoLoopKeepsPreCycleAttributes) {
  const auto actual = RenderReferenceContract(R"svg(
    <defs>
      <linearGradient id="lg1" href="#lg2"/>
      <linearGradient id="lg2" href="#lg3" x1="0" y1="0" x2="0.5" y2="0"/>
      <linearGradient id="lg3" href="#lg4">
        <stop offset="0" stop-color="#ff0000"/>
        <stop offset="1" stop-color="#0000ff"/>
      </linearGradient>
      <linearGradient id="lg4" href="#lg5"/>
      <linearGradient id="lg5" href="#lg6"/>
      <linearGradient id="lg6" href="#lg7"/>
      <linearGradient id="lg7" href="#lg3" spreadMethod="reflect"/>
    </defs>
    <rect x="0" y="0" width="64" height="64" fill="url(#lg1)"/>
  )svg");
  const auto expected = RenderReferenceContract(R"svg(
    <defs>
      <linearGradient id="lgRef" x1="0" y1="0" x2="0.5" y2="0" spreadMethod="reflect">
        <stop offset="0" stop-color="#ff0000"/>
        <stop offset="1" stop-color="#0000ff"/>
      </linearGradient>
    </defs>
    <rect x="0" y="0" width="64" height="64" fill="url(#lgRef)"/>
  )svg");
  ExpectVisibleBitmap(expected, "linear_gradient_long_loop_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "linear_gradient_long_loop",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, ClampedUnitOverflowAndOverflowedCssTransformDisplayContract) {
  // 1e308in resolves past DBL_MAX and clamps to +DBL_MAX without producing inf or NaN on Y, so
  // pairing it with an ancestor translate(-DBL_MAX, 0) lands cleanly back at the origin.
  // Meanwhile, elements whose composed CSS transform product overflows (directly or across
  // parent/child composition, including non-scaling-stroke with a non-zero transform-origin) must
  // not be displayed per CSS Transforms 1.
  SVGDocument document = instantiateSubtree(
      R"svg(
        <g style="transform: translate(calc(-1e308 * 96px), 0px)">
          <rect x="0" y="0" width="64" height="64" fill="green"
                style="transform: translate(1e308in, 0)"/>
        </g>
        <rect id="overflowDirect" x="0" y="0" width="64" height="64" fill="red"
              style="transform: scale(1e200) translate(1em) scale(1e200)"/>
        <rect id="overflowTranslate" x="0" y="0" width="64" height="64" fill="red"
              style="transform: scale(1e200) translateX(1e200px)"/>
        <rect id="overflowStroke" x="8" y="8" width="48" height="48" fill="none" stroke="red"
              stroke-width="16" stroke-linecap="round" vector-effect="non-scaling-stroke"
              style="transform-origin: 32px 32px; transform: scale(1e200) translate(1em) scale(1e200)"/>
        <g style="transform: scale(1e200)">
          <rect id="overflowChained" x="0" y="0" width="64" height="64" fill="red"
                style="transform: scale(1e200)"/>
        </g>
      )svg",
      {}, Vector2i(64, 64));

  const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
  const RendererBitmap expected = RenderReferenceContract(R"svg(
    <rect x="0" y="0" width="64" height="64" fill="green"/>
  )svg");
  ExpectVisibleBitmap(expected, "clamped_and_overflowed_css_transform_expected_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected,
                                       "clamped_and_overflowed_css_transform_display",
                                       editor::tests::PixelmatchIdentityParams());

  for (const std::string_view selector :
       {"#overflowDirect", "#overflowTranslate", "#overflowStroke", "#overflowChained"}) {
    SCOPED_TRACE(selector);
    const auto element = document.querySelector(selector);
    ASSERT_THAT(element, testing::Optional(testing::_));
    EXPECT_THAT(document.registry().try_get<components::RenderingInstanceComponent>(
                    element->entityHandle().entity()),
                testing::IsNull());
  }
}

TEST_F(RendererRegressionTests, HighScaleGradientDeterminantOverflowUsesFallbackPaint) {
  // A gradient transform with finite entries whose determinant evaluates to (+inf) - (+inf) = NaN
  // cannot be inverted into a finite gradient-from-path mapping and must paint the fallback color
  // on both TinySkia and Geode.
  const RendererBitmap actual = RenderReferenceContract(R"svg(
    <defs>
      <linearGradient id="gStyle" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="32" y2="0"
                      style="transform: matrix(1e200, 1e200, 1e200, 2e200, 0, 0)">
        <stop offset="0" stop-color="red"/>
        <stop offset="1" stop-color="red"/>
      </linearGradient>
      <linearGradient id="gAttr" gradientUnits="userSpaceOnUse" x1="32" y1="0" x2="64" y2="0"
                      gradientTransform="matrix(1e200, 1e200, 1e200, 2e200, 0, 0)">
        <stop offset="0" stop-color="red"/>
        <stop offset="1" stop-color="red"/>
      </linearGradient>
    </defs>
    <rect x="0" y="0" width="32" height="64" fill="url(#gStyle) green"/>
    <rect x="32" y="0" width="32" height="64" fill="url(#gAttr) green"/>
  )svg");
  const RendererBitmap expected = RenderReferenceContract(R"svg(
    <rect x="0" y="0" width="64" height="64" fill="green"/>
  )svg");
  ExpectVisibleBitmap(expected, "high_scale_gradient_overflow_fallback_expected_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "high_scale_gradient_overflow_fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, OverflowedClipChildPreservesCircleClipBudgetAndGroupReferenceBox) {
  // An overflowed child inside a <clipPath> that also carries a basic-shape clip-path must not
  // poison the document-wide circle clip geometry budget, and an overflowed child inside a <g>
  // must not pull the group's basic-shape clip reference box toward (0, 0).
  const RendererBitmap actual = RenderReferenceContract(R"svg(
    <defs>
      <clipPath id="overflowClip">
        <rect x="0" y="0" width="64" height="64"
              style="clip-path: circle(50%); transform: scale(1e200) translate(1em) scale(1e200)"/>
      </clipPath>
    </defs>
    <rect x="0" y="0" width="64" height="64" fill="red" clip-path="url(#overflowClip)"/>
    <rect x="0" y="0" width="64" height="64" fill="blue"/>
    <g style="clip-path: circle(50%)">
      <rect x="16" y="16" width="32" height="32" fill="green"/>
      <rect x="0" y="0" width="10" height="10" fill="red"
            style="transform: scale(1e200) translate(1em) scale(1e200)"/>
    </g>
  )svg");
  const RendererBitmap expected = RenderReferenceContract(R"svg(
    <rect x="0" y="0" width="64" height="64" fill="blue"/>
    <g style="clip-path: circle(50%)">
      <rect x="16" y="16" width="32" height="32" fill="green"/>
    </g>
  )svg");
  ExpectVisibleBitmap(expected, "overflowed_clip_child_circle_budget_expected_visible");
  editor::tests::CompareBitmapToBitmap(actual, expected, "overflowed_clip_child_circle_budget",
                                       editor::tests::PixelmatchIdentityParams());
}

// Deeply nested acyclic pattern/mask reference chains stay strictly bounded without stack
// overflow or exponential blowup.
TEST_F(RendererRegressionTests, DeeplyNestedOffscreenReferenceChainTerminatesBoundedly) {
  std::ostringstream body;
  constexpr int kDepth = 72;
  for (int i = 0; i < kDepth; ++i) {
    body << R"svg(<pattern id="p)svg" << i
         << R"svg(" patternUnits="userSpaceOnUse" width="16" height="16">)svg";
    if (i + 1 < kDepth) {
      body << R"svg(<rect width="16" height="16" fill="url(#p)svg" << (i + 1) << R"svg()"/>)svg";
    } else {
      body << R"svg(<rect width="16" height="16" fill="green"/>)svg";
    }
    body << R"svg(</pattern>)svg";
  }
  body << R"svg(<rect width="64" height="64" fill="url(#p0)"/>)svg";
  const RendererBitmap actual = RenderReferenceContract(body.str());
  const RendererBitmap expected = RenderReferenceContract("");
  editor::tests::CompareBitmapToBitmap(actual, expected, "deeply_nested_offscreen_reference_chain",
                                       editor::tests::PixelmatchIdentityParams());
}

RendererBitmap RenderFullSvgDocument64(std::string_view svg) {
  SVGDocument document = ParseSvg(svg);
  document.setCanvasSize(64, 64);
  return RenderDocumentWithBackend(document, ActiveRendererBackend());
}

// Per SVG 2 section 7.12, never-rendered elements (`<defs>`, `<mask>`, `<clipPath>`, `<pattern>`,
// `<symbol>`) and their descendants do not contribute to an ancestor container's object bounding
// box, so an `objectBoundingBox` filter region on `<g>` or the root `<svg>` resolves strictly
// against the rendered geometry.
TEST_F(RendererRegressionTests, ContainerObjectBoundingBoxFilterExcludesNonrenderableChildren) {
  struct NonrenderableCase {
    std::string_view name;
    std::string_view childMarkup;
  };
  constexpr std::array<NonrenderableCase, 6> kCases = {{
      {"defs", R"svg(<defs><rect x="0" y="0" width="64" height="64"/></defs>)svg"},
      {"defs_mask",
       R"svg(<defs><mask id="unused"><rect x="0" y="0" width="64" height="64" fill="white"/></mask></defs>)svg"},
      {"direct_mask",
       R"svg(<mask id="unused"><rect x="0" y="0" width="64" height="64" fill="white"/></mask>)svg"},
      {"defs_clipPath",
       R"svg(<defs><clipPath id="unused"><rect x="0" y="0" width="64" height="64"/></clipPath></defs>)svg"},
      {"defs_pattern",
       R"svg(<defs><pattern id="unused" width="8" height="8"><rect x="0" y="0" width="64" height="64"/></pattern></defs>)svg"},
      {"symbol",
       R"svg(<symbol id="unused"><rect x="0" y="0" width="64" height="64"/></symbol>)svg"},
  }};

  const RendererBitmap expected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="16" y="12" width="20" height="24" fill="#00a86b"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "obb_filter_nonrenderable_expected_visible");

  for (const auto& testCase : kCases) {
    SCOPED_TRACE(testCase.name);

    const std::string groupSvg = std::string(R"svg(
          <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
            <filter id="flood" filterUnits="objectBoundingBox" x="0" y="0" width="1" height="1">
              <feFlood flood-color="#00a86b"/>
            </filter>
            <g filter="url(#flood)">)svg") +
                                 std::string(testCase.childMarkup) +
                                 R"svg(<rect x="16" y="12" width="20" height="24" fill="#d00000"/>
            </g>
          </svg>)svg";
    const RendererBitmap actualGroup = RenderFullSvgDocument64(groupSvg);
    editor::tests::CompareBitmapToBitmap(actualGroup, expected,
                                         "obb_filter_group_" + std::string(testCase.name),
                                         editor::tests::PixelmatchIdentityParams());

    const std::string rootSvg = std::string(R"svg(
          <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"
               filter="url(#flood)">
            <filter id="flood" filterUnits="objectBoundingBox" x="0" y="0" width="1" height="1">
              <feFlood flood-color="#00a86b"/>
            </filter>)svg") + std::string(testCase.childMarkup) +
                                R"svg(<rect x="16" y="12" width="20" height="24" fill="#d00000"/>
          </svg>)svg";
    const RendererBitmap actualRoot = RenderFullSvgDocument64(rootSvg);
    editor::tests::CompareBitmapToBitmap(actualRoot, expected,
                                         "obb_filter_root_" + std::string(testCase.name),
                                         editor::tests::PixelmatchIdentityParams());
  }

  // A `<use>` instantiating a `<symbol>` includes the symbol's rendered children while still
  // excluding nonrenderable `<defs>` and `<mask>` definitions inside that `<symbol>`.
  const RendererBitmap actualUseSymbol = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <filter id="flood" filterUnits="objectBoundingBox" x="0" y="0" width="1" height="1">
        <feFlood flood-color="#00a86b"/>
      </filter>
      <symbol id="sym">
        <defs><rect x="0" y="0" width="64" height="64"/></defs>
        <mask id="unused"><rect x="0" y="0" width="64" height="64" fill="white"/></mask>
        <rect x="16" y="12" width="20" height="24" fill="#d00000"/>
      </symbol>
      <g filter="url(#flood)">
        <use href="#sym"/>
      </g>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualUseSymbol, expected, "obb_filter_use_symbol",
                                       editor::tests::PixelmatchIdentityParams());
}

// An `objectBoundingBox` mask on `<g>` or the root `<svg>` resolves its mask region against only
// the rendered descendants, excluding sibling `<mask>`, `<defs>`, `<clipPath>`, `<pattern>`, and
// `<symbol>` definitions inside the masked container.
TEST_F(RendererRegressionTests, ContainerObjectBoundingBoxMaskExcludesNonrenderableChildren) {
  struct NonrenderableCase {
    std::string_view name;
    std::string_view extraMarkup;
  };
  constexpr std::array<NonrenderableCase, 5> kCases = {{
      {"direct_mask_only", ""},
      {"defs_rect", R"svg(<defs><rect x="0" y="0" width="64" height="64"/></defs>)svg"},
      {"defs_clipPath",
       R"svg(<defs><clipPath id="unused"><rect x="0" y="0" width="64" height="64"/></clipPath></defs>)svg"},
      {"defs_pattern",
       R"svg(<defs><pattern id="unused" width="8" height="8"><rect x="0" y="0" width="64" height="64"/></pattern></defs>)svg"},
      {"symbol",
       R"svg(<symbol id="unused"><rect x="0" y="0" width="64" height="64"/></symbol>)svg"},
  }};

  const RendererBitmap expected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="20" y="16" width="16" height="16" fill="#1d4ed8"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "obb_mask_nonrenderable_expected_visible");

  for (const auto& testCase : kCases) {
    SCOPED_TRACE(testCase.name);

    const std::string groupSvg = std::string(R"svg(
          <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
            <g mask="url(#halfMask)">
              <mask id="halfMask" maskUnits="objectBoundingBox" x="0" y="0" width="0.5" height="1">
                <rect x="0" y="0" width="64" height="64" fill="white"/>
              </mask>)svg") + std::string(testCase.extraMarkup) +
                                 R"svg(<rect x="20" y="16" width="32" height="16" fill="#1d4ed8"/>
            </g>
          </svg>)svg";
    const RendererBitmap actualGroup = RenderFullSvgDocument64(groupSvg);
    editor::tests::CompareBitmapToBitmap(actualGroup, expected,
                                         "obb_mask_group_" + std::string(testCase.name),
                                         editor::tests::PixelmatchIdentityParams());

    const std::string rootSvg = std::string(R"svg(
          <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"
               mask="url(#halfMask)">
            <mask id="halfMask" maskUnits="objectBoundingBox" x="0" y="0" width="0.5" height="1">
              <rect x="0" y="0" width="64" height="64" fill="white"/>
            </mask>)svg") + std::string(testCase.extraMarkup) +
                                R"svg(<rect x="20" y="16" width="32" height="16" fill="#1d4ed8"/>
          </svg>)svg";
    const RendererBitmap actualRoot = RenderFullSvgDocument64(rootSvg);
    editor::tests::CompareBitmapToBitmap(actualRoot, expected,
                                         "obb_mask_root_" + std::string(testCase.name),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// An `objectBoundingBox` gradient resolved against a container's bounding box (via `FillPaint` on
// `<g>` or the root `<svg>`, or `context-fill` on `<use>` referencing a group) excludes
// nonrenderable children inside that container.
TEST_F(RendererRegressionTests, ContainerObjectBoundingBoxGradientExcludesNonrenderableChildren) {
  const RendererBitmap expected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="20" y="16" width="16" height="16" fill="#e11d48"/>
      <rect x="36" y="16" width="16" height="16" fill="#0284c7"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "obb_gradient_nonrenderable_expected_visible");

  const RendererBitmap actualGroup = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <linearGradient id="split" gradientUnits="objectBoundingBox" x1="0" y1="0" x2="1" y2="0">
        <stop offset="0.5" stop-color="#e11d48"/>
        <stop offset="0.5" stop-color="#0284c7"/>
      </linearGradient>
      <filter id="paint" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64"
              color-interpolation-filters="sRGB">
        <feComposite in="FillPaint" in2="SourceAlpha" operator="in"/>
      </filter>
      <g fill="url(#split)" filter="url(#paint)">
        <defs><rect x="0" y="0" width="64" height="64"/></defs>
        <mask id="unused"><rect x="0" y="0" width="64" height="64" fill="white"/></mask>
        <rect x="20" y="16" width="32" height="16" fill="black"/>
      </g>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualGroup, expected, "obb_gradient_group_fill_paint",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap actualRoot = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"
         fill="url(#split)" filter="url(#paint)">
      <defs>
        <linearGradient id="split" gradientUnits="objectBoundingBox" x1="0" y1="0" x2="1" y2="0">
          <stop offset="0.5" stop-color="#e11d48"/>
          <stop offset="0.5" stop-color="#0284c7"/>
        </linearGradient>
        <filter id="paint" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64"
                color-interpolation-filters="sRGB">
          <feComposite in="FillPaint" in2="SourceAlpha" operator="in"/>
        </filter>
        <rect x="0" y="0" width="64" height="64"/>
      </defs>
      <mask id="unused"><rect x="0" y="0" width="64" height="64" fill="white"/></mask>
      <rect x="20" y="16" width="32" height="16" fill="black"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualRoot, expected, "obb_gradient_root_fill_paint",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap actualUseContext = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <linearGradient id="split" gradientUnits="objectBoundingBox" x1="0" y1="0" x2="1" y2="0">
          <stop offset="0.5" stop-color="#e11d48"/>
          <stop offset="0.5" stop-color="#0284c7"/>
        </linearGradient>
        <g id="tpl">
          <defs><rect x="0" y="0" width="64" height="64"/></defs>
          <mask id="unused"><rect x="0" y="0" width="64" height="64" fill="white"/></mask>
          <rect x="20" y="16" width="32" height="16" fill="context-fill"/>
        </g>
      </defs>
      <use href="#tpl" fill="url(#split)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualUseContext, expected, "obb_gradient_use_context_fill",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap actualUseSymbolContext = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <linearGradient id="split" gradientUnits="objectBoundingBox" x1="0" y1="0" x2="1" y2="0">
          <stop offset="0.5" stop-color="#e11d48"/>
          <stop offset="0.5" stop-color="#0284c7"/>
        </linearGradient>
        <symbol id="symTpl">
          <defs><rect x="0" y="0" width="64" height="64"/></defs>
          <mask id="unused"><rect x="0" y="0" width="64" height="64" fill="white"/></mask>
          <rect x="20" y="16" width="32" height="16" fill="context-fill"/>
        </symbol>
      </defs>
      <use href="#symTpl" fill="url(#split)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualUseSymbolContext, expected,
                                       "obb_gradient_use_symbol_context_fill",
                                       editor::tests::PixelmatchIdentityParams());
}

// Per CSS Masking 1 sections 6.1 and 7.2, `clip-path` applies to `<clipPath>` itself, resolving
// basic-shape `fill-box` / `stroke-box` percentages against the `<clipPath>` container's own
// rendered children rather than collapsing to an empty reference box.
TEST_F(RendererRegressionTests, ClipPathElementBasicShapeClipResolvesOwnReferenceBox) {
  const RendererBitmap actualCircle = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <clipPath id="c" clip-path="circle(50%)">
          <rect x="12" y="12" width="40" height="40"/>
        </clipPath>
      </defs>
      <rect x="0" y="0" width="64" height="64" fill="#00a86b" clip-path="url(#c)"/>
    </svg>
  )svg");
  const RendererBitmap expectedCircle = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="12" y="12" width="40" height="40" fill="#00a86b" clip-path="circle(50%)"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expectedCircle, "clip_path_basic_circle_expected_visible");
  editor::tests::CompareBitmapToBitmap(actualCircle, expectedCircle, "clip_path_basic_circle",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap actualInset = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <clipPath id="c" clip-path="inset(25%)">
          <rect x="12" y="12" width="40" height="40"/>
        </clipPath>
      </defs>
      <rect x="0" y="0" width="64" height="64" fill="#1d4ed8" clip-path="url(#c)"/>
    </svg>
  )svg");
  const RendererBitmap expectedInset = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="22" y="22" width="20" height="20" fill="#1d4ed8"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expectedInset, "clip_path_basic_inset_expected_visible");
  editor::tests::CompareBitmapToBitmap(actualInset, expectedInset, "clip_path_basic_inset",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, SizedElementCssAutoRenderingMatchesExpectedSizes) {
  const std::string imageActualSvg =
      std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
        <image x="2" y="2" width="10" height="12" style="width: auto" href=")svg") +
      std::string(kRedImageDataUri) + R"svg("/>
        <image x="20" y="2" width="10" height="12" style="height: auto" href=")svg" +
      std::string(kRedImageDataUri) + R"svg("/>
        <image x="36" y="2" width="10" height="12" style="width: auto; height: AUTO" href=")svg" +
      std::string(kRedImageDataUri) + R"svg("/>
        <rect x="20" y="20" width="20" height="12" style="width: auto" fill="#ff0000"/>
      </svg>)svg";
  const RendererBitmap imageActual = RenderFullSvgDocument64(imageActualSvg);
  const RendererBitmap imageExpected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect x="2" y="2" width="12" height="12" fill="#ff0000"/>
      <rect x="20" y="2" width="10" height="10" fill="#ff0000"/>
      <rect x="36" y="2" width="2" height="2" fill="#ff0000"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(imageExpected, "sized_element_css_auto_image_expected_visible");
  editor::tests::CompareBitmapToBitmap(imageActual, imageExpected, "sized_element_css_auto_image",
                                       editor::tests::PixelmatchIdentityParams());

  const std::string cascadeActualSvg =
      std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
        <style>
          image { width: 20px; }
          #e { width: auto; }
        </style>
        <image id="e" x="2" y="2" height="12" href=")svg") +
      std::string(kRedImageDataUri) + R"svg("/>
      </svg>)svg";
  const RendererBitmap cascadeActual = RenderFullSvgDocument64(cascadeActualSvg);
  const RendererBitmap cascadeExpected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect x="2" y="2" width="12" height="12" fill="#ff0000"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(cascadeExpected, "sized_element_css_auto_image_cascade_expected_visible");
  editor::tests::CompareBitmapToBitmap(cascadeActual, cascadeExpected,
                                       "sized_element_css_auto_image_cascade",
                                       editor::tests::PixelmatchIdentityParams());

  SVGDocument rootAutoDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 32" width="64" height="16"
         style="width: auto">
      <rect width="64" height="32" fill="#00a86b"/>
    </svg>
  )svg");
  SVGDocument rootInitialDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 32" width="32" height="16">
      <rect width="64" height="32" fill="#00a86b"/>
    </svg>
  )svg");
  const RendererBitmap rootAutoBitmap =
      RenderDocumentWithBackend(rootAutoDoc, ActiveRendererBackend());
  const RendererBitmap rootExpectedBitmap =
      RenderDocumentWithBackend(rootInitialDoc, ActiveRendererBackend());
  ExpectVisibleBitmap(rootExpectedBitmap, "sized_element_css_auto_root_svg_expected_visible");
  EXPECT_THAT(rootAutoBitmap.dimensions, Vector2Eq(32, 16));
  editor::tests::CompareBitmapToBitmap(rootAutoBitmap, rootExpectedBitmap,
                                       "sized_element_css_auto_root_svg",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, NestedSvgUseAndSymbolIgnoreCssSizingDuringRender) {
  const RendererBitmap nestedActual = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <style>
        .ruleSized { width: 50px !important; height: 50px !important; }
        use { width: 0px !important; height: 0px !important; }
        symbol { x: 50px !important; y: 50px !important; width: 0px !important; height: 0px !important; }
      </style>
      <defs>
        <symbol id="sym" viewBox="0 0 8 6" preserveAspectRatio="none"
                style="x: 50px; y: 50px; width: 0px; height: 0px">
          <rect width="8" height="6" fill="#2563eb"/>
        </symbol>
      </defs>
      <svg x="2" y="2" width="20" height="10" style="width: 50px; height: 40px">
        <rect width="100%" height="100%" fill="#dc2626"/>
      </svg>
      <svg x="26" y="2" width="20" height="10">
        <svg class="ruleSized" style="width: 4px; height: 4px">
          <rect width="100%" height="100%" fill="#16a34a"/>
        </svg>
      </svg>
      <use href="#sym" x="2" y="20" width="16" height="12" style="width: 4px; height: 4px"/>
      <svg x="26" y="20" width="16" height="12">
        <use href="#sym" style="width: 0px; height: 0px"/>
      </svg>
    </svg>
  )svg");
  const RendererBitmap nestedExpected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="2" y="2" width="20" height="10" fill="#dc2626"/>
      <rect x="26" y="2" width="20" height="10" fill="#16a34a"/>
      <rect x="2" y="20" width="16" height="12" fill="#2563eb"/>
      <rect x="26" y="20" width="16" height="12" fill="#2563eb"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(nestedExpected, "nested_svg_use_symbol_css_sizing_expected_visible");
  editor::tests::CompareBitmapToBitmap(nestedActual, nestedExpected,
                                       "nested_svg_use_symbol_css_sizing",
                                       editor::tests::PixelmatchIdentityParams());
}

// Measuring a `use` in `defs` expands it for the query, which must not change what later frames
// draw.
TEST_F(RendererRegressionTests, MeasuringUseInsideDefsDoesNotAffectRendering) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <defs>
        <rect id="r" x="8" y="8" width="16" height="16" />
        <use id="definition" href="#r" x="4" fill="#dc2626" />
      </defs>
      <use href="#definition" y="24" />
      <rect id="visible" x="40" y="8" width="16" height="16" fill="#2563eb" />
    </svg>
  )svg";
  SVGDocument measured = ParseSvg(kSource);
  SVGDocument untouched = ParseSvg(kSource);
  const auto measure = [&measured] {
    return measured.querySelector("#definition")->cast<SVGGraphicsElement>().getBBox();
  };
  const auto expectSameFrame = [&](std::string_view label) {
    const RendererBitmap actual = RenderDocumentWithBackend(measured, ActiveRendererBackend());
    const RendererBitmap expected = RenderDocumentWithBackend(untouched, ActiveRendererBackend());
    ExpectVisibleBitmap(expected, label);
    editor::tests::CompareBitmapToBitmap(actual, expected, label,
                                         editor::tests::PixelmatchIdentityParams());
  };

  EXPECT_THAT(measure(), BoxEq(Vector2d(12, 8), Vector2d(28, 24)));
  expectSameFrame("measured_defs_use_first_frame");
  EXPECT_THAT(measure(), BoxEq(Vector2d(12, 8), Vector2d(28, 24)));
  expectSameFrame("measured_defs_use_clean_frame");
  for (SVGDocument* document : {&measured, &untouched}) {
    document->querySelector("#visible")->setAttribute("fill", "#16a34a");
    document->querySelector("#definition")->setAttribute("fill", "#9333ea");
    document->querySelector("#r")->setAttribute("width", "24");
  }
  expectSameFrame("measured_defs_use_edited_frame");
  EXPECT_THAT(measure(), BoxEq(Vector2d(12, 8), Vector2d(36, 24)));
}

// An `feImage` fragment is expanded while drawing, after any number of box queries.
TEST_F(RendererRegressionTests, FeImageFragmentDrawsAfterManyUseMeasurements) {
  // Together the uses expand to more elements than the limit allows one frame.
  constexpr std::size_t kUses = 20;
  constexpr std::size_t kTargetRects =
      components::ShadowTreeResourceBudget::kMaximumGeneratedEntities / kUses + 1;
  std::string source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>
      <rect id="piece" width="16" height="16" fill="#dc2626" />
      <filter id="f" filterUnits="userSpaceOnUse" width="64" height="64">
        <feImage href="#piece" /></filter><g id="target">)svg";
  for (std::size_t i = 0; i < kTargetRects; ++i) {
    source += R"svg(<rect width="16" height="16" />)svg";
  }
  source += "</g>";
  for (std::size_t i = 0; i < kUses; ++i) {
    source += "<use id=\"u" + std::to_string(i) + "\" href=\"#target\" />";
  }
  source += R"svg(</defs><rect id="filtered" width="64" height="64" filter="url(#f)" /></svg>)svg";
  SVGDocument measured = ParseSvg(source);
  SVGDocument untouched = ParseSvg(source);
  for (SVGDocument* document : {&measured, &untouched}) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    RendererUtils::prepareDocumentForRendering(*document, /*verbose=*/false, warnings);
  }
  for (std::size_t i = 0; i < kUses; ++i) {
    EXPECT_THAT(
        measured.querySelector("#u" + std::to_string(i))->cast<SVGGraphicsElement>().getBBox(),
        BoxEq(Vector2d(0, 0), Vector2d(16, 16)));
  }
  const RendererBitmap actual = RenderDocumentWithBackend(measured, ActiveRendererBackend());
  const RendererBitmap expected = RenderDocumentWithBackend(untouched, ActiveRendererBackend());
  ExpectVisibleBitmap(expected, "fe_image_after_measurements_expected");
  editor::tests::CompareBitmapToBitmap(actual, expected, "fe_image_after_measurements",
                                       editor::tests::PixelmatchIdentityParams());
}

using FamilyBudget = components::DocumentResourceFamilyBudget;

/// Parses \p svg into a document that charges \p family, and prepares it for its first frame.
SVGDocument PrepareInFamily(std::string_view svg, std::shared_ptr<FamilyBudget> family) {
  SVGDocument::Settings settings;
  settings.resourceFamilyBudget = std::move(family);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed =
      parser::SVGParser::ParseSVG(svg, warnings, parser::SVGParser::Options(), std::move(settings));
  if (parsed.hasError()) {
    ADD_FAILURE() << "SVG parse error: " << parsed.error();
    return SVGDocument();
  }
  SVGDocument document = std::move(parsed.result());
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  return document;
}

// A query that runs out of the document family's memory is refused on its own: nothing it does may
// put the family in its permanent refusal state, which would drop content from later frames.
TEST_F(RendererRegressionTests, UseMeasurementsNearFamilyLimitDoNotAffectRendering) {
  // `dashed` needs style bytes for each copy, then path bytes. `plain` needs path bytes only.
  constexpr int kRects = 32;
  std::string dashed = R"svg(<g id="dashed">)svg";
  std::string plain = R"svg(<g id="plain">)svg";
  for (int i = 0; i < kRects; ++i) {
    std::string dashes = std::to_string(i + 1);
    for (int dash = 0; dash < 63; ++dash) {
      dashes += " 3";
    }
    dashed += "<rect width=\"16\" height=\"16\" stroke-dasharray=\"" + dashes + "\" />";
    plain += R"svg(<rect width="16" height="16" />)svg";
  }
  const auto source = [&](std::string_view uses, bool rendered) {
    const std::string group = "<g id=\"measured\">" + std::string(uses) + "</g>";
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs>)svg" +
           dashed + "</g>" + plain + "</g>" + (rendered ? "</defs>" + group : group + "</defs>") +
           R"svg(<rect id="visible" x="8" y="8" width="32" height="32" fill="#2563eb" /></svg>)svg";
  };
  struct Usage {
    std::size_t styles;
    std::size_t paths;
  };
  const auto usage = [&](std::string_view uses, bool rendered) {
    const auto family = std::make_shared<FamilyBudget>();
    const SVGDocument document = PrepareInFamily(source(uses, rendered), family);
    return Usage{.styles = family->retainedBytes(FamilyBudget::Kind::ComputedStyle),
                 .paths = family->retainedBytes(FamilyBudget::Kind::Geometry)};
  };

  // The total is the smallest limit, so it is the one the query meets.
  constexpr FamilyBudget::Limits kLimits{.maximumTotalRetainedBytes = 32 * 1024 * 1024};
  constexpr std::string_view kStylesFirst = R"svg(<use href="#dashed" />)svg";
  constexpr std::string_view kPathsFirst = R"svg(<use href="#plain" /><use href="#dashed" />)svg";
  for (const std::string_view uses : {kStylesFirst, kPathsFirst}) {
    SCOPED_TRACE(uses);
    // Rendering the uses shows what their copies need.
    const Usage before = usage(uses, /*rendered=*/false);
    const Usage rendered = usage(uses, /*rendered=*/true);
    const std::size_t styles = rendered.styles - before.styles;
    const std::size_t paths = rendered.paths - before.paths;
    ASSERT_THAT(styles, testing::Gt(paths));
    ASSERT_THAT(paths, testing::Gt(0u));

    struct Case {
      std::string_view label;
      std::size_t available;
      bool fits;
    };
    for (const Case& testCase : {
             Case{"nothing", 0, false},
             Case{"part of the styles", styles / 2, false},
             Case{"the first paths and part of the styles", paths / 2 + styles / 2, false},
             Case{"the styles and part of the paths", styles + paths / 2, false},
             Case{"one byte less than needed", styles + paths - 1, false},
             Case{"exactly what is needed", styles + paths, true},
         }) {
      SCOPED_TRACE(testCase.label);
      const auto measuredFamily = std::make_shared<FamilyBudget>(kLimits);
      const auto untouchedFamily = std::make_shared<FamilyBudget>(kLimits);
      SVGDocument measured = PrepareInFamily(source(uses, /*rendered=*/false), measuredFamily);
      SVGDocument untouched = PrepareInFamily(source(uses, /*rendered=*/false), untouchedFamily);

      // Another user of the family leaves only `available` bytes while the query runs. It is gone
      // before the next frame, because a renderer may reserve far more than the copies need.
      const std::size_t occupied =
          measuredFamily->availableBytes(FamilyBudget::Kind::ParsedPayload) - testCase.available;
      ASSERT_THAT(measuredFamily->reserve(FamilyBudget::Kind::ParsedPayload, occupied),
                  testing::IsTrue());
      const Box2d box = measured.querySelector("#measured")->cast<SVGGraphicsElement>().getBBox();
      measuredFamily->release(FamilyBudget::Kind::ParsedPayload, occupied);
      if (testCase.fits) {
        EXPECT_THAT(box, BoxEq(Vector2d(0, 0), Vector2d(16, 16)));
      } else if (testCase.available == 0) {
        EXPECT_THAT(box, BoxEq(Vector2d(0, 0), Vector2d(0, 0))) << "the query was not refused";
      }
      EXPECT_THAT(measuredFamily->securityStats().rejected, testing::IsFalse());
      EXPECT_THAT(measuredFamily->totalRetainedBytes(),
                  testing::Eq(untouchedFamily->totalRetainedBytes()));

      for (SVGDocument* document : {&measured, &untouched}) {
        SVGElement visible = *document->querySelector("#visible");
        visible.setAttribute("stroke", "#16a34a");
        visible.setAttribute("stroke-width", "4");
        visible.setAttribute("stroke-dasharray", "7 3 2 3");
      }
      const RendererBitmap actual = RenderDocumentWithBackend(measured, ActiveRendererBackend());
      const RendererBitmap expected = RenderDocumentWithBackend(untouched, ActiveRendererBackend());
      ASSERT_THAT(untouchedFamily->securityStats().rejected, testing::IsFalse());
      EXPECT_THAT(PixelAt(expected, 8, 8), test::Rgba(0x16, 0xa3, 0x4a, 255));
      editor::tests::CompareBitmapToBitmap(actual, expected, "use_measurement_near_family_limit",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// Text measured in the same query as an expanded `use` keeps its outlines, so they stay charged.
TEST_F(RendererRegressionTests, UseMeasurementsKeepTextOutlinesCharged) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <defs>
        <path id="curve" d="M8 48 C16 8 48 8 56 48" />
        <rect id="r" width="8" height="8" />
        <g id="group">
          <use href="#r" />
          <text id="text" font-size="16"><textPath href="#curve" method="stretch">AB</textPath></text>
        </g>
      </defs>
    </svg>
  )svg";
  struct Bytes {
    std::size_t before;
    std::size_t after;
  };
  const auto measure = [&](std::string_view selector) {
    const auto family = std::make_shared<FamilyBudget>();
    SVGDocument document = PrepareInFamily(kSource, family);
    const std::size_t before = family->retainedBytes(FamilyBudget::Kind::Geometry);
    const Box2d box = document.querySelector(selector)->cast<SVGGraphicsElement>().getBBox();
    EXPECT_THAT(box.isEmpty(), testing::IsFalse());
    return Bytes{before, family->retainedBytes(FamilyBudget::Kind::Geometry)};
  };
  const Bytes textOnly = measure("#text");
  const Bytes withUse = measure("#group");
  EXPECT_THAT(textOnly.after, testing::Gt(textOnly.before));
  EXPECT_THAT(withUse.after, testing::Eq(textOnly.after));
}

/// A way to reference an element by URL.
struct UrlReferenceHost {
  const char* name;
  /// 64x64 document in which `$` stands for the URL and `@` for the id of the referenced element.
  /// Always a string literal, so the view never dangles.
  std::string_view svg;
};

constexpr UrlReferenceHost kUrlReferenceHosts[] = {
    {"use_href", R"svg(<defs><rect id="@" width="30" height="30" fill="blue"/></defs>
                       <use href="$"/>)svg"},
    {"use_xlink_href", R"svg(<defs><rect id="@" width="30" height="30" fill="blue"/></defs>
                             <use xlink:href="$"/>)svg"},
    {"fill", R"svg(<linearGradient id="@"><stop stop-color="blue"/></linearGradient>
                   <rect width="30" height="30" fill="url('$')"/>)svg"},
    {"fill_style", R"svg(<linearGradient id="@"><stop stop-color="blue"/></linearGradient>
                         <rect width="30" height="30" style="fill: url('$') red"/>)svg"},
    {"stroke", R"svg(<linearGradient id="@" gradientUnits="userSpaceOnUse">
                       <stop stop-color="blue"/></linearGradient>
                     <path d="M0 20H60" stroke-width="10" stroke="url('$')"/>)svg"},
    {"marker", R"svg(<marker id="@" markerUnits="userSpaceOnUse" markerWidth="20" markerHeight="20">
                       <rect width="20" height="20" fill="blue"/></marker>
                     <path d="M10 10H40" marker-end="url('$')"/>)svg"},
    {"clip_path", R"svg(<clipPath id="@"><rect width="10" height="10"/></clipPath>
                        <rect width="30" height="30" fill="blue" clip-path="url('$')"/>)svg"},
    {"mask", R"svg(<mask id="@"><rect width="10" height="10" fill="white"/></mask>
                   <rect width="30" height="30" fill="blue" mask="url('$')"/>)svg"},
    {"filter", R"svg(<filter id="@"><feFlood flood-color="green"/></filter>
                     <rect width="30" height="30" fill="blue" filter="url('$')"/>)svg"},
    {"gradient_template",
     R"svg(<linearGradient id="@"><stop stop-color="blue"/></linearGradient>
           <linearGradient id="derived" href="$"/>
           <rect width="30" height="30" fill="url(#derived)"/>)svg"},
    {"pattern_template",
     R"svg(<pattern id="@" patternUnits="userSpaceOnUse" width="20" height="20">
             <rect width="10" height="20" fill="blue"/></pattern>
           <pattern id="derived" xlink:href="$"/>
           <rect width="30" height="30" fill="url(#derived)"/>)svg"},
    {"filter_image", R"svg(<defs><rect id="@" width="20" height="20" fill="blue"/></defs>
                           <filter id="f" filterUnits="userSpaceOnUse" width="40" height="40">
                             <feImage href="$"/></filter>
                           <rect width="30" height="30" fill="red" filter="url(#f)"/>)svg"},
    {"animation_target", R"svg(<rect id="@" width="20" height="20" fill="blue"/>
                               <set href="$" attributeName="x" to="30"/>)svg"},
    {"motion_path", R"svg(<defs><path id="@" d="M30 30H40"/></defs>
                          <rect width="20" height="20" fill="blue">
                            <animateMotion dur="1s"><mpath href="$"/></animateMotion></rect>)svg"},
};

/// The document of \p host with \p id and \p url as attribute text.
std::string WithUrlReference(const UrlReferenceHost& host, std::string_view id,
                             std::string_view url) {
  std::string body(host.svg);
  body.replace(body.find('@'), 1, id);
  body.replace(body.find('$'), 1, url);
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
                    width="64" height="64">)svg" +
         body + "</svg>";
}

RendererBitmap RenderAtTimeZero(std::string_view svg, RendererBackend backend) {
  SVGDocument document = ParseSvg(svg);
  document.setTime(0.0);
  return RenderDocumentWithBackend(document, backend);
}

// The URL standard removes white space around a URL. The fragment names the element whose id is the
// percent-decoded fragment, and not one whose id is the undecoded text.
TEST_F(RendererRegressionTests, UrlReferencesIgnoreSurroundingSpaceAndDecodeTheFragment) {
  struct UrlCase {
    const char* name;
    std::string id;
    std::string url;
    bool resolves;
  };
  const UrlCase kCases[] = {
      {"spaces", "t", "  #t ", true},
      {"tabs", "t", "&#9;#t&#9;", true},
      {"encoded_space", "a b", "#a%20b", true},
      {"spaces_and_encoded_space", "a b", " #a%20b ", true},
      {"encoded_utf8", "\xC3\xA9", "#%C3%a9", true},
      {"id_with_encoded_percent", "a%20b", "#a%2520b", true},
      {"id_equal_to_the_undecoded_fragment", "a%20b", "#a%20b", false},
      {"invalid_percent_in_id", "t%2", "#t%2", true},
      {"space_after_hash", "t", "# t", false},
      {"decoded_twice", "a b", "#a%2520b", false},
      {"invalid_percent", "t", "#t%zz", false},
      {"encoded_nul", "t", "#t%00", false},
      {"invalid_utf8", "t", "#t%FF", false},
  };
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const UrlReferenceHost& host : kUrlReferenceHosts) {
      const RendererBitmap resolved = RenderAtTimeZero(WithUrlReference(host, "t", "#t"), backend);
      const RendererBitmap unresolved =
          RenderAtTimeZero(WithUrlReference(host, "t", "#missing"), backend);
      int changedPixels = 0;
      editor::tests::CompareBitmapToBitmap(resolved, unresolved, host.name, kCountChangedPixels,
                                           &changedPixels);
      EXPECT_THAT(changedPixels, testing::Gt(0)) << host.name;
      for (const UrlCase& testCase : kCases) {
        const std::string label = std::string(host.name) + "_" + testCase.name;
        SCOPED_TRACE(label);
        editor::tests::CompareBitmapToBitmap(
            RenderAtTimeZero(WithUrlReference(host, testCase.id, testCase.url), backend),
            testCase.resolves ? resolved : unresolved, label,
            editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

TEST_F(RendererRegressionTests, UrlReferencePrefersTheIdThatEqualsTheDecodedFragment) {
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    const RendererBitmap actual = RenderAtTimeZero(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                <defs><rect id="a%20b" width="30" height="30" fill="red"/>
                      <rect id="a b" width="30" height="30" fill="green"/></defs>
                <use href="#a%20b"/></svg>)svg",
        backend);
    editor::tests::CompareBitmapToBitmap(
        actual,
        RenderAtTimeZero(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
                                 <rect width="30" height="30" fill="green"/></svg>)svg",
                         backend),
        "decoded_fragment", editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, UrlReferenceWithEncodedFragmentFollowsIdChanges) {
  constexpr std::string_view kUrl = " #a%20b ";
  for (const RendererBackend backend : {RendererBackend::TinySkia, ActiveRendererBackend()}) {
    for (const UrlReferenceHost& host : kUrlReferenceHosts) {
      SCOPED_TRACE(host.name);
      const RendererBitmap resolved = RenderAtTimeZero(WithUrlReference(host, "t", "#t"), backend);
      const RendererBitmap unresolved =
          RenderAtTimeZero(WithUrlReference(host, "t", "#missing"), backend);

      SVGDocument document = ParseSvg(WithUrlReference(host, "other", kUrl));
      document.setTime(0.0);
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), unresolved,
                                           std::string(host.name) + "_before_id_change",
                                           editor::tests::PixelmatchIdentityParams());
      SVGElement target = document.querySelector("#other").value();
      target.setId("a b");
      document.setTime(0.0);
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), resolved,
                                           std::string(host.name) + "_after_id_change",
                                           editor::tests::PixelmatchIdentityParams());
      target.setId("other");
      document.setTime(0.0);
      editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, backend), unresolved,
                                           std::string(host.name) + "_after_id_change_back",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST_F(RendererRegressionTests, UrlReferencesKeepTheirAuthoredText) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
              <linearGradient id="a b"><stop stop-color="blue"/></linearGradient>
              <rect id="shape" width="30" height="30" fill="url(' #a%20b ')"/>
              <use id="copy" href=" #shape "/></svg>)svg";
  SVGDocument document = ParseSvg(kSource);
  std::ignore = RenderDocumentWithBackend(document, ActiveRendererBackend());
  EXPECT_THAT(document.querySelector("#shape")->getAttribute("fill"),
              testing::Optional(RcString("url(' #a%20b ')")));
  EXPECT_THAT(document.querySelector("#copy")->getAttribute("href"),
              testing::Optional(RcString(" #shape ")));
  EXPECT_EQ(document.querySelector("#copy")->cast<SVGUseElement>().href(), RcString(" #shape "));
}

/// Serves `inner.svg` and records every requested URL.
class RecordingSvgResourceLoader final : public ResourceLoaderInterface {
public:
  RecordingSvgResourceLoader(std::string_view svg, std::vector<std::string>& requests)
      : loader_(svg), requests_(requests) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    requests_.emplace_back(url);
    return loader_.fetchExternalResource(url);
  }

private:
  SingleSvgResourceLoader loader_;
  std::vector<std::string>& requests_;
};

// The loader, the resource policy and the renderer all use the URL without surrounding white space.
TEST_F(RendererRegressionTests, ExternalUrlsAreLoadedWithoutSurroundingWhiteSpace) {
  constexpr std::string_view kInner =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="30" height="30">
              <rect id="a b" width="30" height="30" fill="blue"/></svg>)svg";
  const auto render = [&](std::string_view body, ProcessingMode mode,
                          std::vector<std::string>& requests) {
    SVGDocument::Settings settings;
    settings.processingMode = mode;
    settings.resourceLoader = std::make_unique<RecordingSvgResourceLoader>(kInner, requests);
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg" +
            std::string(body) + "</svg>",
        warnings, parser::SVGParser::Options(), std::move(settings));
    EXPECT_THAT(parsed, NoParseError());
    SVGDocument document = std::move(parsed.result());
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };
  std::vector<std::string> unused;
  const RendererBitmap expected = render(R"svg(<rect width="30" height="30" fill="blue"/>)svg",
                                         ProcessingMode::DynamicInteractive, unused);
  const RendererBitmap blank = render("", ProcessingMode::DynamicInteractive, unused);

  struct ExternalCase {
    const char* name;
    std::string_view body;  //!< Always a string literal.
  };
  constexpr ExternalCase kExternal[] = {
      {"use", R"svg(<use href=" inner.svg#a%20b "/>)svg"},
      {"use_newline_inside", R"svg(<use href="inner&#10;.svg#a%20b"/>)svg"},
      {"image", R"svg(<image width="30" height="30" href="&#9;inner.svg &#10;"/>)svg"},
      {"filter_image", R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="30"
                                     height="30" color-interpolation-filters="sRGB">
                               <feImage href=" inner.svg "/></filter>
                             <rect width="30" height="30" fill="red" filter="url(#f)"/>)svg"},
  };
  for (const ExternalCase& testCase : kExternal) {
    SCOPED_TRACE(testCase.name);
    std::vector<std::string> requests;
    editor::tests::CompareBitmapToBitmap(
        render(testCase.body, ProcessingMode::DynamicInteractive, requests), expected,
        std::string("external_url_") + testCase.name, editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(requests, testing::ElementsAre("inner.svg"));

    for (const ProcessingMode mode :
         {ProcessingMode::SecureStatic, ProcessingMode::SecureAnimated}) {
      std::vector<std::string> secureRequests;
      editor::tests::CompareBitmapToBitmap(render(testCase.body, mode, secureRequests), blank,
                                           std::string("external_url_secure_") + testCase.name,
                                           editor::tests::PixelmatchIdentityParams());
      EXPECT_THAT(secureRequests, testing::IsEmpty());
    }
  }

  std::vector<std::string> requests;
  const std::string dataImage =
      R"svg(<image width="30" height="30" href=" )svg" + EncodePercentSvgDataUrl(kInner) + " \"/>";
  editor::tests::CompareBitmapToBitmap(render(dataImage, ProcessingMode::SecureStatic, requests),
                                       expected, "data_url_with_surrounding_space",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(requests, testing::IsEmpty());

  // The comment makes the URL longer than an external URL may be.
  const std::string longData =
      EncodePercentSvgDataUrl(std::string(kInner) + "<!--" + std::string(5000, 'x') + "-->");
  int index = 0;
  for (const auto& [before, after] : std::initializer_list<std::pair<const char*, const char*>>{
           {" ", ""}, {"&#9;", ""}, {"&#10;", ""}, {"", " "}, {"", "&#9;"}, {"", "&#10;"}}) {
    SCOPED_TRACE(testing::Message() << "before '" << before << "', after '" << after << "'");
    editor::tests::CompareBitmapToBitmap(
        render(R"svg(<image width="30" height="30" href=")svg" + std::string(before) + longData +
                   after + "\"/>",
               ProcessingMode::SecureStatic, requests),
        expected, "long_data_url_with_white_space_" + std::to_string(index++),
        editor::tests::PixelmatchIdentityParams());
  }
  EXPECT_THAT(requests, testing::IsEmpty());
}

/// Elements that draw their content through another element, for \ref DocumentWithContentIn.
constexpr std::string_view kContentContainers[] = {
    "pattern", "marker", "pattern in marker", "marker in pattern", "mask", "feImage"};

/// A 64x64 document that draws @p content through @p container, or directly when that is empty.
/// White content gives the same pixels either way.
std::string DocumentWithContentIn(std::string_view container, std::string_view content) {
  const std::string pattern = "patternUnits='userSpaceOnUse' width='64' height='64'>";
  const std::string marker = "markerUnits='userSpaceOnUse' markerWidth='64' markerHeight='64'>";
  const std::string filled = "<rect width='64' height='64' fill='url(#c)'/>";
  const std::string marked = "<path d='M0 0H1' marker-start='url(#c)'/>";
  const std::string body(content);
  std::string document =
      "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='64'>"
      "<clipPath id='clip'><rect x='2' y='2' width='14' height='17'/></clipPath>"
      "<mask id='mask' maskUnits='userSpaceOnUse' x='0' y='0' width='64' height='64'>"
      "<rect x='4' y='4' width='15' height='14' fill='white'/></mask>"
      "<symbol id='symbol' width='16' height='16'><rect width='64' height='64' fill='white'/>"
      "</symbol><defs><svg id='nested' x='6' y='8' width='16' height='16'>"
      "<rect width='64' height='64' fill='white'/></svg></defs>";
  if (container.empty()) {
    document += body;
  } else if (container == "pattern") {
    document += "<pattern id='c' " + pattern + body + "</pattern>" + filled;
  } else if (container == "marker") {
    document += "<marker id='c' " + marker + body + "</marker>" + marked;
  } else if (container == "pattern in marker") {
    document += "<pattern id='d' " + pattern + body + "</pattern><marker id='c' " + marker +
                "<rect width='64' height='64' fill='url(#d)'/></marker>" + marked;
  } else if (container == "marker in pattern") {
    document += "<marker id='d' " + marker + body + "</marker><pattern id='c' " + pattern +
                "<path d='M0 0H1' marker-start='url(#d)'/></pattern>" + filled;
  } else if (container == "mask") {
    document += "<mask id='c' maskUnits='userSpaceOnUse' x='0' y='0' width='64' height='64'>" +
                body + "</mask><rect width='64' height='64' fill='white' mask='url(#c)'/>";
  } else {
    document += "<defs><g id='d'>" + body +
                "</g></defs><filter id='c' filterUnits='userSpaceOnUse' x='0' y='0' width='64' "
                "height='64' color-interpolation-filters='sRGB'><feImage href='#d'/></filter>"
                "<rect width='64' height='64' filter='url(#c)'/>";
  }
  return document + "</svg>";
}

/// Expects @p content drawn through every container to match @p expected drawn directly.
void ExpectContentMatchesInContainers(std::string_view content, std::string_view expected) {
  const RendererBitmap direct = RenderFullSvgDocument64(DocumentWithContentIn("", expected));
  ExpectVisibleBitmap(direct, "content_in_container_expected_visible");
  for (const std::string_view container : kContentContainers) {
    if (container == "feImage" &&
        !ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
      continue;
    }
    SCOPED_TRACE(testing::Message() << container << ": " << content);
    editor::tests::CompareBitmapToBitmap(
        RenderFullSvgDocument64(DocumentWithContentIn(container, content)), direct,
        "content_in_container", editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, NestedViewportsClipInsideResourceContent) {
  constexpr std::string_view kSquare = "<rect x='6' y='8' width='16' height='16' fill='white'/>";
  for (const std::string_view content : {
           "<svg x='6' y='8' width='16' height='16'><rect width='64' height='64' fill='white'/>"
           "</svg>",
           "<g><svg x='6' y='8' width='16' height='16' viewBox='0 0 8 8'>"
           "<rect width='64' height='64' fill='white'/></svg></g>",
           "<svg x='2' y='3' width='20' height='21'><svg x='4' y='5' width='40' height='40'>"
           "<rect width='64' height='64' fill='white'/></svg></svg>",
           "<use href='#nested'/>",
           "<use href='#symbol' x='6' y='8'/>",
           "<svg x='6' y='8' width='16' height='16' viewBox='0 0 8 4' "
           "preserveAspectRatio='xMidYMid slice'>"
           "<rect x='-8' y='-8' width='32' height='32' fill='white'/></svg>",
       }) {
    ExpectContentMatchesInContainers(content, kSquare);
  }
}

TEST_F(RendererRegressionTests, NestedViewportsInResourceContentKeepOtherEffects) {
  // The rect after each nested viewport shows a clip that is not removed.
  for (const std::string_view attributes :
       {"overflow='visible'", "opacity='0.5'", "clip-path='url(#clip)'", "mask='url(#mask)'",
        "style='isolation:isolate'", "clip-path='url(#clip)' mask='url(#mask)'",
        "style='isolation:isolate' clip-path='url(#clip)' mask='url(#mask)'"}) {
    const std::string content = "<svg x='6' y='8' width='16' height='16' " +
                                std::string(attributes) +
                                "><rect width='30' height='30' fill='white'/></svg>"
                                "<rect x='48' y='48' width='8' height='8' fill='white'/>";
    ExpectContentMatchesInContainers(content, content);
  }
}

TEST_F(RendererRegressionTests, NestedViewportsClipInsideTurnedMarkers) {
  const RendererBitmap actual = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <marker id="c" markerUnits="userSpaceOnUse" markerWidth="40" markerHeight="40" orient="90">
        <svg x="6" y="8" width="16" height="16"><rect width="64" height="64" fill="white"/></svg>
      </marker>
      <path d="M50 4H51" marker-start="url(#c)"/>
    </svg>
  )svg");
  const RendererBitmap expected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect x="26" y="10" width="16" height="16" fill="white"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "nested_viewport_turned_marker",
                                       editor::tests::PixelmatchIdentityParams());

  // At 30 degrees the viewport edges are no longer aligned with the pixels.
  const RendererBitmap slanted = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <marker id="c" markerUnits="userSpaceOnUse" markerWidth="60" markerHeight="60" orient="30">
        <svg x="6" y="8" width="16" height="16"><rect width="64" height="64" fill="white"/></svg>
      </marker>
      <path d="M24 4H25" marker-start="url(#c)"/>
    </svg>
  )svg");
  EXPECT_THAT(PixelAt(slanted, 28, 24), test::RgbaEq(255, 255, 255, 255)) << "center";
  EXPECT_THAT(PixelAt(slanted, 30, 33), test::RgbaEq(255, 255, 255, 255)) << "near a corner";
  EXPECT_THAT(PixelAt(slanted, 22, 35), test::RgbaEq(0, 0, 0, 0)) << "below the viewport";
  EXPECT_THAT(PixelAt(slanted, 38, 30), test::RgbaEq(0, 0, 0, 0)) << "right of the viewport";
}

/// The viewport clips the content and the filter applies to the clipped result, so a blur reaches
/// outside the viewport. The other effects apply after the filter.
TEST_F(RendererRegressionTests, FiltersReachOutsideTheirNestedViewport) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Requires filter effects";
  }
  constexpr std::string_view kEffects =
      "<filter id='blur' filterUnits='userSpaceOnUse' x='0' y='0' width='64' height='64'>"
      "<feGaussianBlur stdDeviation='2'/></filter>"
      "<clipPath id='edgeClip'><rect width='36' height='36'/></clipPath>"
      "<mask id='edgeMask' maskUnits='userSpaceOnUse' x='0' y='0' width='36' height='36'>"
      "<rect width='36' height='36' fill='white'/></mask>";
  struct Case {
    std::string_view attributes;
    int outsideMin;
    int outsideMax;
  };
  std::vector<std::string> containers = {""};
  containers.insert(containers.end(), std::begin(kContentContainers), std::end(kContentContainers));
  for (const std::string& container : containers) {
    for (const Case& testCase : {
             Case{"", 30, 90},
             Case{"opacity='0.5'", 12, 48},
             Case{"clip-path='url(#edgeClip)'", 0, 0},
             Case{"mask='url(#edgeMask)'", 0, 0},
         }) {
      SCOPED_TRACE(testing::Message() << container << ": " << testCase.attributes);
      // The content is larger than the viewport, which ends at 36.
      const std::string content = std::string(kEffects) +
                                  "<svg width='36' height='36' filter='url(#blur)' " +
                                  std::string(testCase.attributes) +
                                  "><rect x='20' y='20' width='40' height='40' fill='white'/></svg>"
                                  "<rect x='56' y='4' width='4' height='4' fill='white'/>";
      const RendererBitmap bitmap =
          RenderFullSvgDocument64(DocumentWithContentIn(container, content));
      const testing::Matcher<int> outside =
          testing::AllOf(testing::Ge(testCase.outsideMin), testing::Le(testCase.outsideMax));
      EXPECT_THAT(static_cast<int>(PixelAt(bitmap, 37, 28)[3]), outside) << "right of the viewport";
      EXPECT_THAT(static_cast<int>(PixelAt(bitmap, 28, 37)[3]), outside) << "below the viewport";
      EXPECT_THAT(PixelAt(bitmap, 50, 28)[3], testing::Eq(0)) << "clipped content";
      EXPECT_THAT(PixelAt(bitmap, 57, 5)[3], testing::Eq(255)) << "content after the viewport";
    }
  }
}

TEST_F(RendererRegressionTests, FiltersOnNestedViewportsMatchFiltersOnAGroupAroundThem) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Requires filter effects";
  }
  constexpr std::string_view kBlur =
      "<filter id='blur' filterUnits='userSpaceOnUse' x='-64' y='-64' width='192' height='192'>"
      "<feGaussianBlur stdDeviation='2'/></filter>";
  constexpr std::string_view kViewport = "x='20' y='20' width='16' height='16'";
  constexpr std::string_view kContent = "<rect width='40' height='40' fill='white'/></svg>";
  std::vector<std::string_view> containers = {""};
  containers.insert(containers.end(), std::begin(kContentContainers), std::end(kContentContainers));
  for (const std::string_view container : containers) {
    SCOPED_TRACE(container);
    const std::string onViewport = std::string(kBlur) + "<svg " + std::string(kViewport) +
                                   " filter='url(#blur)'>" + std::string(kContent);
    const std::string onGroup = std::string(kBlur) + "<g filter='url(#blur)'><svg " +
                                std::string(kViewport) + ">" + std::string(kContent) + "</g>";
    const RendererBitmap expected =
        RenderFullSvgDocument64(DocumentWithContentIn(container, onGroup));
    ExpectVisibleBitmap(expected, "filter_on_group_expected_visible");
    editor::tests::CompareBitmapToBitmap(
        RenderFullSvgDocument64(DocumentWithContentIn(container, onViewport)), expected,
        "filter_on_nested_viewport", editor::tests::PixelmatchIdentityParams());
  }
}

/// The root's `overflow` applies to the viewport, not to the element, so it does not clip what the
/// root's filter gets.
TEST_F(RendererRegressionTests, RootOverflowDoesNotClipTheInputOfTheRootFilter) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Requires filter effects";
  }
  for (const std::string_view overflow :
       {"", "overflow='visible'", "overflow='hidden'", "overflow='scroll'"}) {
    SCOPED_TRACE(overflow);
    const RendererBitmap bitmap = RenderFullSvgDocument64(
        "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='64' filter='url(#shift)' " +
        std::string(overflow) +
        "><filter id='shift' filterUnits='userSpaceOnUse' x='-32' y='0' width='96' height='64'>"
        "<feOffset dx='20'/></filter>"
        "<rect x='-16' y='8' width='16' height='16' fill='white'/></svg>");
    EXPECT_THAT(PixelAt(bitmap, 12, 16), test::RgbaEq(255, 255, 255, 255)) << "moved into view";
    EXPECT_THAT(PixelAt(bitmap, 2, 16), test::RgbaEq(0, 0, 0, 0)) << "left of the moved rect";
    EXPECT_THAT(PixelAt(bitmap, 24, 16), test::RgbaEq(0, 0, 0, 0)) << "right of the moved rect";
  }
}

// Children excluded by conditional processing (`systemLanguage`, `requiredExtensions`, or a
// non-selected `<switch>` branch) must not inflate a group's object bounding box for
// `objectBoundingBox` clip paths, masks, or filters.
TEST_F(RendererRegressionTests, ContainerObjectBoundingBoxExcludesConditionallyHiddenChildren) {
  struct ConditionalCase {
    std::string_view name;
    std::string_view extraMarkup;
  };
  constexpr std::array<ConditionalCase, 7> kCases = {{
      {"none", ""},
      {"display_none",
       R"svg(<rect x="30" y="10" width="20" height="20" fill="green" display="none"/>)svg"},
      {"system_language_unmatched",
       R"svg(<rect x="30" y="10" width="20" height="20" fill="green" systemLanguage="xx"/>)svg"},
      {"required_extensions_unknown",
       R"svg(<rect x="30" y="10" width="20" height="20" fill="green" requiredExtensions="https://example.invalid/ext"/>)svg"},
      {"group_system_language_unmatched",
       R"svg(<g systemLanguage="xx"><rect x="30" y="10" width="20" height="20" fill="green"/></g>)svg"},
      {"switch_unselected_child",
       R"svg(<switch><rect x="10" y="10" width="0" height="0"/><rect x="30" y="10" width="20" height="20" fill="green"/></switch>)svg"},
      {"use_system_language_unmatched",
       R"svg(<defs><rect id="hiddenRef" x="30" y="10" width="20" height="20" fill="green" systemLanguage="xx"/></defs><use href="#hiddenRef"/>)svg"},
  }};

  const RendererBitmap expected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="10" y="10" width="10" height="20" fill="green"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "obb_conditional_expected_visible");

  struct EffectCase {
    std::string_view name;
    std::string_view defs;
    std::string_view groupAttr;
  };
  constexpr std::array<EffectCase, 3> kEffects = {{
      {"clip",
       R"svg(<clipPath id="half" clipPathUnits="objectBoundingBox"><rect width="0.5" height="1"/></clipPath>)svg",
       R"svg(clip-path="url(#half)")svg"},
      {"mask",
       R"svg(<mask id="half" maskContentUnits="objectBoundingBox"><rect width="0.5" height="1" fill="white"/></mask>)svg",
       R"svg(mask="url(#half)")svg"},
      {"filter",
       R"svg(<filter id="half" filterUnits="objectBoundingBox" x="0" y="0" width="0.5" height="1"><feFlood flood-color="green"/></filter>)svg",
       R"svg(filter="url(#half)")svg"},
  }};

  for (const auto& effect : kEffects) {
    for (const auto& testCase : kCases) {
      SCOPED_TRACE(std::string(effect.name) + "_" + std::string(testCase.name));
      const std::string svg =
          std::string(
              R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">)svg") +
          std::string(effect.defs) + "<g " + std::string(effect.groupAttr) + ">" +
          R"svg(<rect x="10" y="10" width="20" height="20" fill="green"/>)svg" +
          std::string(testCase.extraMarkup) + "</g></svg>";
      const RendererBitmap actual = RenderFullSvgDocument64(svg);
      editor::tests::CompareBitmapToBitmap(
          actual, expected,
          "obb_conditional_" + std::string(effect.name) + "_" + std::string(testCase.name),
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

// A `<use>` child inside `<clipPath>` respects `display` and `visibility` on the referenced target,
// matching CSS Masking 1 section 6.1 for direct children. `display` is not inherited, so a visible
// target inside a `display="none"` group still clips.
TEST_F(RendererRegressionTests, ClipPathUseRespectsTargetDisplayAndVisibility) {
  const RendererBitmap expectedLeft = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="10" y="10" width="20" height="20" fill="green"/>
    </svg>
  )svg");
  const RendererBitmap expectedRight = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="40" y="10" width="10" height="20" fill="green"/>
    </svg>
  )svg");
  const RendererBitmap expectedEmpty = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"/>
  )svg");
  ExpectVisibleBitmap(expectedLeft, "clip_use_expected_left_visible");
  ExpectVisibleBitmap(expectedRight, "clip_use_expected_right_visible");

  struct ClipUseCase {
    std::string_view name;
    std::string_view defs;
    std::string_view clipContent;
    const RendererBitmap* expected;
  };
  const std::array<ClipUseCase, 8> kCases = {{
      {"visible_target", R"svg(<rect id="r" x="10" y="10" width="20" height="20"/>)svg",
       R"svg(<use href="#r"/>)svg", &expectedLeft},
      {"target_display_none_attr",
       R"svg(<rect id="r" display="none" x="10" y="10" width="20" height="20"/>)svg",
       R"svg(<use href="#r"/>)svg", &expectedEmpty},
      {"target_display_none_style",
       R"svg(<rect id="r" style="display:none" x="10" y="10" width="20" height="20"/>)svg",
       R"svg(<use href="#r"/>)svg", &expectedEmpty},
      {"target_visibility_hidden",
       R"svg(<rect id="r" visibility="hidden" x="10" y="10" width="20" height="20"/>)svg",
       R"svg(<use href="#r"/>)svg", &expectedEmpty},
      {"hidden_target_plus_visible_sibling",
       R"svg(<rect id="r" display="none" x="10" y="10" width="20" height="20"/>)svg",
       R"svg(<use href="#r"/><rect x="40" y="10" width="10" height="20"/>)svg", &expectedRight},
      {"use_display_none_visible_target",
       R"svg(<rect id="r" x="10" y="10" width="20" height="20"/>)svg",
       R"svg(<use display="none" href="#r"/>)svg", &expectedEmpty},
      {"direct_child_display_none", "",
       R"svg(<rect display="none" x="10" y="10" width="20" height="20"/>)svg", &expectedEmpty},
      {"visible_target_in_display_none_group",
       R"svg(<g display="none"><rect id="r" x="10" y="10" width="20" height="20"/></g>)svg",
       R"svg(<use href="#r"/>)svg", &expectedLeft},
  }};

  for (const auto& testCase : kCases) {
    SCOPED_TRACE(testCase.name);
    const std::string svg =
        std::string(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"><defs>)svg") +
        std::string(testCase.defs) + "</defs><clipPath id=\"c\">" +
        std::string(testCase.clipContent) + "</clipPath>" +
        R"svg(<rect width="64" height="64" fill="green" clip-path="url(#c)"/></svg>)svg";
    const RendererBitmap actual = RenderFullSvgDocument64(svg);
    editor::tests::CompareBitmapToBitmap(actual, *testCase.expected,
                                         "clip_use_" + std::string(testCase.name),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// A recursive `<use>` (either direct inside a `<symbol>` or mutual with a `<g>`) must stop before
// following the initial target a second time, both in authored markup and after a DOM edit creates
// the cycle.
TEST_F(RendererRegressionTests, RecursiveUsePaintsOnlyExpectedCopies) {
  const RendererBitmap expectedSymbol = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="0" y="8" width="8" height="8" fill="blue"/>
    </svg>
  )svg");
  const RendererBitmap expectedMutual = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="0" y="0" width="8" height="8" fill="blue"/>
      <rect x="0" y="8" width="8" height="8" fill="blue"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expectedSymbol, "recursive_use_expected_symbol_visible");
  ExpectVisibleBitmap(expectedMutual, "recursive_use_expected_mutual_visible");

  const RendererBitmap actualSymbolMarkup = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <symbol id="s">
        <rect width="8" height="8" fill="blue"/>
        <use href="#s" x="8"/>
      </symbol>
      <use href="#s" y="8"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualSymbolMarkup, expectedSymbol,
                                       "recursive_use_symbol_markup",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap actualMutualMarkup = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <g id="g">
        <rect width="8" height="8" fill="blue"/>
        <use href="#b" x="8"/>
      </g>
      <use id="b" href="#g" y="8"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualMutualMarkup, expectedMutual,
                                       "recursive_use_mutual_markup",
                                       editor::tests::PixelmatchIdentityParams());

  SVGDocument symbolDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <symbol id="s">
        <rect width="8" height="8" fill="blue"/>
        <use id="inner" x="8"/>
      </symbol>
      <use href="#s" y="8"/>
    </svg>
  )svg");
  symbolDoc.setCanvasSize(64, 64);
  std::ignore = RenderDocumentWithBackend(symbolDoc, ActiveRendererBackend());
  auto innerSymbolUse = symbolDoc.querySelector("#inner");
  ASSERT_THAT(innerSymbolUse, testing::Optional(testing::_));
  innerSymbolUse->setAttribute("href", "#s");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(symbolDoc, ActiveRendererBackend()), expectedSymbol,
      "recursive_use_symbol_dom_edit", editor::tests::PixelmatchIdentityParams());

  SVGDocument mutualDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <g id="g">
        <rect width="8" height="8" fill="blue"/>
        <use id="inner" x="8"/>
      </g>
      <use id="b" href="#g" y="8"/>
    </svg>
  )svg");
  mutualDoc.setCanvasSize(64, 64);
  std::ignore = RenderDocumentWithBackend(mutualDoc, ActiveRendererBackend());
  auto innerMutualUse = mutualDoc.querySelector("#inner");
  ASSERT_THAT(innerMutualUse, testing::Optional(testing::_));
  innerMutualUse->setAttribute("href", "#b");
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithBackend(mutualDoc, ActiveRendererBackend()), expectedMutual,
      "recursive_use_mutual_dom_edit", editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskManyExcludeLayersStayLinear) {
  // 33 layers of `exclude` over the same full mask: an odd number of identical masks XORs to full
  // coverage, whereas 32 layers XOR to empty. Exponential O(2^N) compositing would hang here.
  auto buildSvg = [](int count) {
    std::string images;
    std::string composites;
    for (int i = 0; i < count; ++i) {
      if (i > 0) {
        images += ", ";
        composites += ", ";
      }
      images += "url(#m)";
      composites += "exclude";
    }
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
          <rect x="8" y="8" width="48" height="48" fill="white"/>
        </mask>
      </defs>
      <rect width="64" height="64" fill="green" style="mask-image: )svg" +
           images + "; mask-composite: " + composites + R"svg("/>
    </svg>)svg";
  };

  const RendererBitmap expectedOdd = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="8" y="8" width="48" height="48" fill="green"/>
    </svg>
  )svg");
  const RendererBitmap expectedEven = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"/>
  )svg");

  const RendererBitmap actual33 = RenderFullSvgDocument64(buildSvg(33));
  const RendererBitmap actual32 = RenderFullSvgDocument64(buildSvg(32));
  editor::tests::CompareBitmapToBitmap(actual33, expectedOdd, "css_mask_33_exclude_layers",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(actual32, expectedEven, "css_mask_32_exclude_layers",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskCyclicMultiLayerReferencesDoNotHang) {
  const RendererBitmap actual = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <mask id="m1" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
          <rect x="0" y="0" width="32" height="64" fill="white" style="mask-image: url(#m2)"/>
        </mask>
        <mask id="m2" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
          <rect x="0" y="0" width="64" height="32" fill="white" style="mask-image: url(#m1)"/>
        </mask>
      </defs>
      <rect width="64" height="64" fill="green" style="mask-image: url(#m1), url(#m2)"/>
    </svg>
  )svg");
  EXPECT_EQ(actual.dimensions, Vector2i(64, 64));
}

TEST_F(RendererRegressionTests, CssMaskEdgeSizesZeroHugeAndCalc) {
  const RendererBitmap expectedEmpty = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"/>
  )svg");
  const RendererBitmap zeroSize = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(white, white); mask-size: 0px 0px"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(zeroSize, expectedEmpty, "css_mask_zero_size",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap hugeSize = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(white, white); mask-size: 1e30px 1e30px"/>
    </svg>
  )svg");
  EXPECT_EQ(hugeSize.dimensions, Vector2i(64, 64));

  const RendererBitmap calcMask = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(to right, white calc(50% - 4px), transparent calc(50% - 4px));
                   mask-position: calc(0% + 4px) 0px; mask-repeat: no-repeat"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(calcMask, "css_mask_calc_visible");
}

TEST_F(RendererRegressionTests, CssMaskCurrentColorInLinearAndRadialGradients) {
  // Linear gradient with `currentColor` resolves against the masked element's computed `color`.
  const RendererBitmap linearCurrentWhite = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="color: white; mask-mode: luminance;
                   mask-image: linear-gradient(to right, currentColor 50%, transparent 50%)"/>
    </svg>
  )svg");
  const RendererBitmap linearExplicitWhite = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-mode: luminance;
                   mask-image: linear-gradient(to right, white 50%, transparent 50%)"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(linearExplicitWhite, "css_mask_linear_currentcolor_visible");
  editor::tests::CompareBitmapToBitmap(linearCurrentWhite, linearExplicitWhite,
                                       "css_mask_linear_currentcolor_white",
                                       editor::tests::PixelmatchIdentityParams());

  // With `color: black` in luminance mode, `currentColor` masks out the element completely.
  const RendererBitmap linearCurrentBlack = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="color: black; mask-mode: luminance;
                   mask-image: linear-gradient(to right, currentColor, currentColor)"/>
    </svg>
  )svg");
  const RendererBitmap expectedEmpty = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"/>
  )svg");
  editor::tests::CompareBitmapToBitmap(linearCurrentBlack, expectedEmpty,
                                       "css_mask_linear_currentcolor_black",
                                       editor::tests::PixelmatchIdentityParams());

  // Radial gradient with `currentColor` in both luminance and alpha modes.
  const RendererBitmap radialCurrentWhite = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="color: white; mask-mode: luminance;
                   mask-image: radial-gradient(circle, currentColor 50%, transparent 50%)"/>
    </svg>
  )svg");
  const RendererBitmap radialExplicitWhite = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-mode: luminance;
                   mask-image: radial-gradient(circle, white 50%, transparent 50%)"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(radialExplicitWhite, "css_mask_radial_currentcolor_visible");
  editor::tests::CompareBitmapToBitmap(radialCurrentWhite, radialExplicitWhite,
                                       "css_mask_radial_currentcolor_white",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap radialCurrentHalfAlpha = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="color: rgba(255, 255, 255, 0.5); mask-mode: alpha;
                   mask-image: radial-gradient(currentColor, currentColor)"/>
    </svg>
  )svg");
  const RendererBitmap radialExplicitHalfAlpha = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-mode: alpha;
                   mask-image: radial-gradient(rgba(255, 255, 255, 0.5), rgba(255, 255, 255, 0.5))"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(radialCurrentHalfAlpha, radialExplicitHalfAlpha,
                                       "css_mask_radial_currentcolor_alpha",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskDefaultPositionAndCalcPercentageBases) {
  // Default `mask-position` is `0% 0%` (top-left), not centered (`50% 50%`).
  const RendererBitmap defaultPos = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(white, white); mask-size: 32px 32px;
                   mask-repeat: no-repeat"/>
    </svg>
  )svg");
  const RendererBitmap explicitTopLeft = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(white, white); mask-size: 32px 32px;
                   mask-repeat: no-repeat; mask-position: 0% 0%"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(explicitTopLeft, "css_mask_default_pos_visible");
  editor::tests::CompareBitmapToBitmap(defaultPos, explicitTopLeft, "css_mask_default_pos_0_0",
                                       editor::tests::PixelmatchIdentityParams());

  // `calc()` in `mask-position` resolves percentages against `containerSize - tileSize` (32px),
  // so `calc(50% + 0px)` equals `16px` rather than `32px`.
  const RendererBitmap calcPos = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(white, white); mask-size: 32px 32px;
                   mask-repeat: no-repeat; mask-position: calc(50% + 0px) calc(50% + 0px)"/>
    </svg>
  )svg");
  const RendererBitmap explicit16 = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(white, white); mask-size: 32px 32px;
                   mask-repeat: no-repeat; mask-position: 16px 16px"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(calcPos, explicit16,
                                       "css_mask_calc_position_available_space",
                                       editor::tests::PixelmatchIdentityParams());

  // Linear gradient stop `calc()` resolves percentages against `gradientLengthPx` (64px on a
  // 64x16 non-square tile with `to right`), not the normalized tile diagonal.
  const RendererBitmap linearCalcStop = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="16" fill="green"
            style="mask-image: linear-gradient(to right, white calc(50% + 0px), transparent calc(50% + 0px))"/>
    </svg>
  )svg");
  const RendererBitmap linearPercentStop = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="16" fill="green"
            style="mask-image: linear-gradient(to right, white 50%, transparent 50%)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(linearCalcStop, linearPercentStop,
                                       "css_mask_linear_calc_stop_basis",
                                       editor::tests::PixelmatchIdentityParams());

  // Radial gradient stop `calc()` resolves percentages against the radial gradient length
  // (`radii.x`), not the normalized tile diagonal.
  const RendererBitmap radialCalcStop = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: radial-gradient(circle 32px, white calc(50% + 0px), transparent calc(50% + 0px))"/>
    </svg>
  )svg");
  const RendererBitmap radialPercentStop = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: radial-gradient(circle 32px, white 50%, transparent 50%)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(radialCalcStop, radialPercentStop,
                                       "css_mask_radial_calc_stop_basis",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskZeroRadiusRadialGradientPaintsLastStop) {
  const RendererBitmap zeroRadiusReveal = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: radial-gradient(circle 0px, transparent, white)"/>
    </svg>
  )svg");
  const RendererBitmap solidGreen = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(zeroRadiusReveal, solidGreen,
                                       "css_mask_zero_radius_radial_reveal",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap zeroRadiusHide = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: radial-gradient(circle 0px, white, transparent)"/>
    </svg>
  )svg");
  const RendererBitmap expectedEmpty = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"/>
  )svg");
  editor::tests::CompareBitmapToBitmap(zeroRadiusHide, expectedEmpty,
                                       "css_mask_zero_radius_radial_hide",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskInheritedFontRelativeSizeUsesAncestorFontSize) {
  const RendererBitmap inheritedSize = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <g style="font-size: 20px; mask-size: 1em 1em">
        <rect width="64" height="64" fill="green"
              style="font-size: 40px; mask-image: linear-gradient(white, white);
                     mask-size: inherit; mask-repeat: no-repeat"/>
      </g>
    </svg>
  )svg");
  const RendererBitmap explicit20 = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(white, white);
                   mask-size: 20px 20px; mask-repeat: no-repeat"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(explicit20, "css_mask_inherited_em_size_visible");
  editor::tests::CompareBitmapToBitmap(inheritedSize, explicit20, "css_mask_inherited_em_size_20px",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskMultiLayerWorksThroughSnapshotReplay) {
  constexpr std::string_view kDocSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <mask id="left" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
          <rect x="0" y="0" width="44" height="64" fill="white"/>
        </mask>
        <mask id="right" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
          <rect x="20" y="0" width="44" height="64" fill="white"/>
        </mask>
      </defs>
      <rect width="64" height="64" fill="green" style="mask: url(#left) exclude, url(#right)"/>
    </svg>
  )svg";

  const RendererBitmap directBitmap = RenderFullSvgDocument64(kDocSvg);
  ExpectVisibleBitmap(directBitmap, "css_mask_snapshot_direct_visible");

  // `ConcurrentDom` snapshot recording + replay must preserve `pushMaskCompositeLayer` /
  // `popMaskCompositeLayer`.
  SVGDocument snapshotDoc = ParseSvg(kDocSvg);
  snapshotDoc.setCanvasSize(64, 64);
  snapshotDoc.setThreadingMode(ThreadingMode::ConcurrentDom);
  const RendererBitmap snapshotBitmap =
      RenderDocumentWithBackend(snapshotDoc, ActiveRendererBackend());
  editor::tests::CompareBitmapToBitmap(snapshotBitmap, directBitmap,
                                       "css_mask_multilayer_snapshot_replay",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskRepeatingZeroSpanGradientUsesAverageColor) {
  const RendererBitmap halfAlphaRef = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(rgba(255, 255, 255, 0.5), rgba(255, 255, 255, 0.5))"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(halfAlphaRef, "css_mask_repeating_zero_span_ref_visible");

  const RendererBitmap repeatingLinearZero = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: repeating-linear-gradient(to right, white 0px, transparent 0px)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(repeatingLinearZero, halfAlphaRef,
                                       "css_mask_repeating_linear_zero_span",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap repeatingRadialZero = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="green"
            style="mask-image: repeating-radial-gradient(circle, white 0px, transparent 0px)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(repeatingRadialZero, halfAlphaRef,
                                       "css_mask_repeating_radial_zero_span",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskTinySkiaRejectedCompositeLayerFailsClosed) {
  RendererTinySkia renderer;
  // Admit frame target + outer mask + bottom composite layer (3 surfaces), then reject the 2nd
  // composite layer (`Subtract`) so `popMaskCompositeLayer` must fail closed and clear the mask.
  renderer.replaceSurfaceBudgetLimitsForTesting(
      {.bytes = RendererSurfaceBudget::kMaximumBytes, .surfaces = 3});
  renderer.beginFrame(RenderViewport{.size = Vector2d(16.0, 16.0), .devicePixelRatio = 1.0});
  renderer.pushMask(std::nullopt, MaskType::Alpha);

  PaintParams whiteFill;
  whiteFill.fill = PaintServer::Solid{css::Color(css::RGBA(255, 255, 255, 255))};
  whiteFill.stroke = PaintServer::None{};
  whiteFill.opacity = 1.0;
  whiteFill.fillOpacity = 1.0;

  renderer.pushMaskCompositeLayer(MaskCompositeMode::Add);
  renderer.setPaint(whiteFill);
  renderer.drawRect(Box2d::FromXYWH(0.0, 0.0, 16.0, 16.0), StrokeParams{});
  renderer.popMaskCompositeLayer();

  renderer.pushMaskCompositeLayer(MaskCompositeMode::Subtract);
  renderer.setPaint(whiteFill);
  renderer.drawRect(Box2d::FromXYWH(0.0, 0.0, 16.0, 16.0), StrokeParams{});
  renderer.popMaskCompositeLayer();
  ASSERT_TRUE(renderer.resourceStats().surfaceBudgetRejected);

  renderer.transitionMaskToContent();
  PaintParams greenFill;
  greenFill.fill = PaintServer::Solid{css::Color(css::RGBA(0, 128, 0, 255))};
  greenFill.stroke = PaintServer::None{};
  greenFill.opacity = 1.0;
  greenFill.fillOpacity = 1.0;
  renderer.setPaint(greenFill);
  renderer.drawRect(Box2d::FromXYWH(0.0, 0.0, 16.0, 16.0), StrokeParams{});
  renderer.popMask();
  renderer.endFrame();

  const RendererBitmap actual = renderer.takeSnapshot();
  ASSERT_EQ(actual.dimensions, Vector2i(16, 16));
  EXPECT_THAT(PixelAt(actual, 8, 8), testing::ElementsAre(0, 0, 0, 0));
}

TEST_F(RendererRegressionTests, CssMaskNoClipCoversFilteredOutputOutsideLocalBoxes) {
  const auto render64 = [&](std::string_view source) {
    SVGDocument document = ParseSvg(source);
    document.setCanvasSize(64, 64);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  // The translated rect sits at local x in [0, 32], while feOffset shifts its filtered output to
  // local x in [-32, 0] (canvas x in [0, 32]), outside both the local strokeBox and viewBox.
  // `mask-clip: no-clip` must still cover the filtered output on the rendered surface.
  const RendererBitmap actual = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <filter id="shiftLeft" filterUnits="userSpaceOnUse" x="-32" y="0" width="64" height="32">
          <feOffset dx="-32" dy="0"/>
        </filter>
      </defs>
      <rect x="0" y="0" width="32" height="32" fill="green" transform="translate(32, 0)"
            filter="url(#shiftLeft)"
            style="mask-clip: no-clip; mask-image: linear-gradient(white, white)"/>
    </svg>
  )svg");
  const RendererBitmap expected = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="0" y="0" width="32" height="32" fill="green"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "css_mask_noclip_filter_offset_expected");
  editor::tests::CompareBitmapToBitmap(actual, expected, "css_mask_noclip_filter_offset",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskMultiLayerUrlMaskCoversFilteredOutputOutsideLocalBoxes) {
  const auto render64 = [&](std::string_view source) {
    SVGDocument document = ParseSvg(source);
    document.setCanvasSize(64, 64);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  // Multi-layer `<mask>` materialization (`url(#m), none`) must cover filtered pixels shifted to
  // negative local x outside both the element's strokeBox and local viewBox.
  const RendererBitmap actual = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <defs>
        <filter id="shiftLeft" filterUnits="userSpaceOnUse" x="-32" y="0" width="64" height="32">
          <feOffset dx="-32" dy="0"/>
        </filter>
        <mask id="m" maskUnits="userSpaceOnUse" x="-32" y="0" width="64" height="32">
          <rect x="-32" y="0" width="64" height="32" fill="white"/>
        </mask>
      </defs>
      <rect x="0" y="0" width="32" height="32" fill="green" transform="translate(32, 0)"
            filter="url(#shiftLeft)" style="mask-image: url(#m), none"/>
    </svg>
  )svg");
  const RendererBitmap expected = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="0" y="0" width="32" height="32" fill="green"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "css_mask_multilayer_url_filter_offset_expected");
  editor::tests::CompareBitmapToBitmap(actual, expected, "css_mask_multilayer_url_filter_offset",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskMixedStackCssRasterRejectionFailsClosed) {
  // First rect exhausts the 16M-unit CSS mask raster budget in O(1) (1024x1024 x 32 stops =
  // 33.5M > 16.7M). The second rect has `linear-gradient(white, white), url(#m)` with
  // `mask-composite: exclude` over an opaque `#m`. When the CSS layer rejects, the enclosing
  // multi-layer mask must fail closed (clearing `#m`) rather than revealing the element.
  std::string stops;
  for (int i = 0; i < 32; ++i) {
    if (i > 0) {
      stops += ", ";
    }
    stops += (i % 2 == 0) ? "white" : "black";
  }
  const std::string svg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <defs>
          <mask id="m"><rect width="32" height="32" fill="white"/></mask>
        </defs>
        <rect width="1024" height="1024" fill="green" style="mask-image: linear-gradient()svg" +
      stops +
      R"svg()"/>
        <rect width="32" height="32" fill="green"
              style="mask-image: linear-gradient(white, white), url(#m); mask-composite: exclude"/>
      </svg>)svg";
  SVGDocument document = ParseSvg(svg);
  document.setCanvasSize(32, 32);
  const RendererBitmap actual = RenderDocumentWithBackend(document, ActiveRendererBackend());
  ASSERT_EQ(actual.dimensions, Vector2i(32, 32));
  EXPECT_THAT(PixelAt(actual, 16, 16), testing::ElementsAre(0, 0, 0, 0));
}

TEST_F(RendererRegressionTests, CssMaskSubpixelRepeatingGradientsAveragePremultipliedStops) {
  const auto render64 = [&](std::string_view source) {
    SVGDocument document = ParseSvg(source);
    document.setCanvasSize(64, 64);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  const RendererBitmap halfAlphaRef = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect width="64" height="64" fill="green" opacity="0.5"/>
    </svg>
  )svg");

  const RendererBitmap subpixelLinear = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect width="64" height="64" fill="green"
            style="mask-image: repeating-linear-gradient(to right, white 0px, transparent 0.1px)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(subpixelLinear, halfAlphaRef,
                                       "css_mask_subpixel_repeating_linear",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap subpixelRadial = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect width="64" height="64" fill="green"
            style="mask-image: repeating-radial-gradient(circle, white 0px, transparent 0.1px)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(subpixelRadial, halfAlphaRef,
                                       "css_mask_subpixel_repeating_radial",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, CssMaskDegenerateRepeatingEllipsePreservesStopDistanceWeights) {
  const auto render64 = [&](std::string_view source) {
    SVGDocument document = ParseSvg(source);
    document.setCanvasSize(64, 64);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  // Uneven stops: white [0%, 90%] (weight 0.9, avg 1.0) + white->transparent [90%, 100%]
  // (weight 0.1, avg 0.5) => 0.95 uniform coverage (alpha ~242/255, not equal-spaced 0.75 = 191).
  const RendererBitmap ref95 = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect width="64" height="64" fill="green"
            style="mask-image: linear-gradient(rgba(255, 255, 255, 0.95), rgba(255, 255, 255, 0.95))"/>
    </svg>
  )svg");
  EXPECT_NEAR(PixelAt(ref95, 32, 32)[3], 242, 1);

  const RendererBitmap zeroHeight = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect width="64" height="64" fill="green"
            style="mask-image: repeating-radial-gradient(ellipse 32px 0px, white 0%, white 90%, transparent 100%)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(zeroHeight, ref95,
                                       "css_mask_degenerate_repeating_ellipse_zero_height",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap zeroWidth = render64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect width="64" height="64" fill="green"
            style="mask-image: repeating-radial-gradient(ellipse 0px 32px, white 0%, white 90%, transparent 100%)"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(zeroWidth, ref95,
                                       "css_mask_degenerate_repeating_ellipse_zero_width",
                                       editor::tests::PixelmatchIdentityParams());
}

// Percentages of gradients, patterns and markers with userSpaceOnUse resolve against the viewport
// around their definition, ignoring any enclosing <symbol> definition.
TEST_F(RendererRegressionTests, DefinitionViewportPercentagesForGradientsPatternsAndMarkers) {
  const auto render128 = [&](std::string_view source) {
    SVGDocument document = ParseSvg(source);
    document.setCanvasSize(128, 128);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  struct Case {
    const char* name;
    std::string_view actual;
    std::string_view expected;
  };

  const Case kCases[] = {
      {"linear_gradient_nested_to_doc",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <svg width="128" height="128" viewBox="0 0 32 32">
           <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="12.5%" y2="0" spreadMethod="repeat">
             <stop offset=".5" stop-color="blue"/>
             <stop offset=".5" stop-color="blue" stop-opacity="0"/>
           </linearGradient>
         </svg>
         <rect width="128" height="128" fill="url(#g)"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="4" y2="0" spreadMethod="repeat">
           <stop offset=".5" stop-color="blue"/>
           <stop offset=".5" stop-color="blue" stop-opacity="0"/>
         </linearGradient>
         <rect width="128" height="128" fill="url(#g)"/>
       </svg>)svg"},
      {"linear_gradient_doc_to_nested",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="12.5%" y2="0" spreadMethod="repeat">
           <stop offset=".5" stop-color="blue"/>
           <stop offset=".5" stop-color="blue" stop-opacity="0"/>
         </linearGradient>
         <svg width="128" height="128" viewBox="0 0 32 32">
           <rect width="32" height="32" fill="url(#g)"/>
         </svg>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="16" y2="0" spreadMethod="repeat">
           <stop offset=".5" stop-color="blue"/>
           <stop offset=".5" stop-color="blue" stop-opacity="0"/>
         </linearGradient>
         <svg width="128" height="128" viewBox="0 0 32 32">
           <rect width="32" height="32" fill="url(#g)"/>
         </svg>
       </svg>)svg"},
      {"radial_gradient_nested_to_doc",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <svg width="128" height="128" viewBox="0 0 32 32">
           <radialGradient id="g" gradientUnits="userSpaceOnUse" cx="0" cy="0" r="12.5%" spreadMethod="repeat">
             <stop offset=".5" stop-color="blue"/>
             <stop offset=".5" stop-color="blue" stop-opacity="0"/>
           </radialGradient>
         </svg>
         <rect width="128" height="128" fill="url(#g)"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <radialGradient id="g" gradientUnits="userSpaceOnUse" cx="0" cy="0" r="4" spreadMethod="repeat">
           <stop offset=".5" stop-color="blue"/>
           <stop offset=".5" stop-color="blue" stop-opacity="0"/>
         </radialGradient>
         <rect width="128" height="128" fill="url(#g)"/>
       </svg>)svg"},
      {"linear_gradient_symbol_to_same_symbol",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <symbol id="s" viewBox="0 0 32 32">
           <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="12.5%" y2="0" spreadMethod="repeat">
             <stop offset=".5" stop-color="blue"/>
             <stop offset=".5" stop-color="blue" stop-opacity="0"/>
           </linearGradient>
           <rect width="32" height="32" fill="url(#g)"/>
         </symbol>
         <use href="#s" width="128" height="128"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <symbol id="s" viewBox="0 0 32 32">
           <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="16" y2="0" spreadMethod="repeat">
             <stop offset=".5" stop-color="blue"/>
             <stop offset=".5" stop-color="blue" stop-opacity="0"/>
           </linearGradient>
           <rect width="32" height="32" fill="url(#g)"/>
         </symbol>
         <use href="#s" width="128" height="128"/>
       </svg>)svg"},
      {"pattern_symbol_to_doc",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <symbol id="s" viewBox="0 0 32 32">
           <pattern id="p" patternUnits="userSpaceOnUse" width="12.5%" height="12.5%">
             <rect width="4" height="4" fill="blue"/>
           </pattern>
         </symbol>
         <rect width="128" height="128" fill="url(#p)"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
           <rect width="4" height="4" fill="blue"/>
         </pattern>
         <rect width="128" height="128" fill="url(#p)"/>
       </svg>)svg"},
      {"pattern_symbol_to_same_symbol_scaled_doc_viewbox",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128" viewBox="0 0 64 64">
         <symbol id="s" viewBox="0 0 32 32">
           <pattern id="p" patternUnits="userSpaceOnUse" width="12.5%" height="12.5%">
             <rect width="2" height="2" fill="blue"/>
           </pattern>
           <rect width="32" height="32" fill="url(#p)"/>
         </symbol>
         <use href="#s" width="64" height="64"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128" viewBox="0 0 64 64">
         <symbol id="s" viewBox="0 0 32 32">
           <pattern id="p" patternUnits="userSpaceOnUse" width="8" height="8">
             <rect width="2" height="2" fill="blue"/>
           </pattern>
           <rect width="32" height="32" fill="url(#p)"/>
         </symbol>
         <use href="#s" width="64" height="64"/>
       </svg>)svg"},
      {"marker_nested_to_doc",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <svg width="128" height="128" viewBox="0 0 32 32">
           <marker id="m" markerUnits="userSpaceOnUse" markerWidth="12.5%" markerHeight="12.5%">
             <rect width="999" height="999" fill="blue"/>
           </marker>
         </svg>
         <path d="M 16 16 L 64 16" marker-start="url(#m)"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <marker id="m" markerUnits="userSpaceOnUse" markerWidth="4" markerHeight="4">
           <rect width="999" height="999" fill="blue"/>
         </marker>
         <path d="M 16 16 L 64 16" marker-start="url(#m)"/>
       </svg>)svg"},
      {"marker_doc_to_nested",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <marker id="m" markerUnits="userSpaceOnUse" markerWidth="12.5%" markerHeight="12.5%">
           <rect width="999" height="999" fill="blue"/>
         </marker>
         <svg width="128" height="128" viewBox="0 0 32 32">
           <path d="M 4 4 L 24 4" marker-start="url(#m)"/>
         </svg>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <marker id="m" markerUnits="userSpaceOnUse" markerWidth="16" markerHeight="16">
           <rect width="999" height="999" fill="blue"/>
         </marker>
         <svg width="128" height="128" viewBox="0 0 32 32">
           <path d="M 4 4 L 24 4" marker-start="url(#m)"/>
         </svg>
       </svg>)svg"},
      {"marker_symbol_to_same_symbol",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <symbol id="s" viewBox="0 0 32 32">
           <marker id="m" markerUnits="userSpaceOnUse" markerWidth="12.5%" markerHeight="12.5%">
             <rect width="999" height="999" fill="blue"/>
           </marker>
           <path d="M 4 4 L 24 4" marker-start="url(#m)"/>
         </symbol>
         <use href="#s" width="64" height="64"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <symbol id="s" viewBox="0 0 32 32">
           <marker id="m" markerUnits="userSpaceOnUse" markerWidth="16" markerHeight="16">
             <rect width="999" height="999" fill="blue"/>
           </marker>
           <path d="M 4 4 L 24 4" marker-start="url(#m)"/>
         </symbol>
         <use href="#s" width="64" height="64"/>
       </svg>)svg"},
  };

  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.name);
    const RendererBitmap expected = render128(testCase.expected);
    ExpectVisibleBitmap(expected, std::string("def_viewport_expected_") + testCase.name);
    editor::tests::CompareBitmapToBitmap(render128(testCase.actual), expected,
                                         std::string("def_viewport_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// Percentages in x, y, width and height of a userSpaceOnUse <mask> resolve against the viewport
// around the mask's definition, ignoring any enclosing <symbol> definition.
TEST_F(RendererRegressionTests, MaskRegionPercentagesUseDefinitionViewport) {
  const auto render128 = [&](std::string_view source) {
    SVGDocument document = ParseSvg(source);
    document.setCanvasSize(128, 128);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  struct Case {
    const char* name;
    std::string_view actual;
    std::string_view expected;
  };

  const Case kCases[] = {
      {"size_nested_to_doc",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <svg width="128" height="128" viewBox="0 0 32 32">
           <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="50%" height="50%">
             <rect width="999" height="999" fill="white"/>
           </mask>
         </svg>
         <rect width="128" height="128" fill="blue" mask="url(#m)"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <rect width="16" height="16" fill="blue"/>
       </svg>)svg"},
      {"size_doc_to_nested",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="50%" height="50%">
           <rect width="999" height="999" fill="white"/>
         </mask>
         <svg width="128" height="128" viewBox="0 0 32 32">
           <rect width="32" height="32" fill="blue" mask="url(#m)"/>
         </svg>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <rect width="128" height="128" fill="blue"/>
       </svg>)svg"},
      {"position_nested_to_doc",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <svg width="128" height="128" viewBox="0 0 32 32">
           <mask id="m" maskUnits="userSpaceOnUse" x="25%" y="25%" width="100" height="100">
             <rect width="999" height="999" fill="white"/>
           </mask>
         </svg>
         <rect width="128" height="128" fill="blue" mask="url(#m)"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <rect x="8" y="8" width="100" height="100" fill="blue"/>
       </svg>)svg"},
      {"position_doc_to_nested",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <mask id="m" maskUnits="userSpaceOnUse" x="12.5%" y="12.5%" width="100" height="100">
           <rect width="999" height="999" fill="white"/>
         </mask>
         <svg width="128" height="128" viewBox="0 0 32 32">
           <rect width="32" height="32" fill="blue" mask="url(#m)"/>
         </svg>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <rect x="64" y="64" width="64" height="64" fill="blue"/>
       </svg>)svg"},
      {"size_symbol_to_same_symbol",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <symbol id="s" viewBox="0 0 32 32">
           <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="12.5%" height="12.5%">
             <rect width="999" height="999" fill="white"/>
           </mask>
           <rect width="32" height="32" fill="blue" mask="url(#m)"/>
         </symbol>
         <use href="#s" width="128" height="128"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
         <rect width="64" height="64" fill="blue"/>
       </svg>)svg"},
  };

  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.name);
    const RendererBitmap expected = render128(testCase.expected);
    ExpectVisibleBitmap(expected, std::string("mask_region_expected_") + testCase.name);
    editor::tests::CompareBitmapToBitmap(render128(testCase.actual), expected,
                                         std::string("mask_region_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// Serves an in-memory map of external SVG documents by URL.
class MapSvgResourceLoader final : public ResourceLoaderInterface {
public:
  explicit MapSvgResourceLoader(std::vector<std::pair<std::string, std::string>> files)
      : files_(std::move(files)) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    for (const auto& [name, content] : files_) {
      if (url == name) {
        return std::vector<uint8_t>(content.begin(), content.end());
      }
    }
    return ResourceLoaderError::NotFound;
  }

private:
  std::vector<std::pair<std::string, std::string>> files_;
};

// Percentages on elements inside a <g> referenced by an external <use> resolve against the
// viewport around the <use>, including when one external file is used in two different viewports.
TEST_F(RendererRegressionTests, ExternalUseGroupPercentagesResolveAgainstHostViewport) {
  constexpr std::string_view kExternal = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <g id="a"><rect width="50%" height="25%" fill="blue"/></g>
      <g id="b"><rect width="16" height="8" fill="blue" style="transform: translate(25%, 50%)"/></g>
      <g id="c">
        <g transform="scale(.5)" transform-origin="50% 50%"><rect width="16" height="8" fill="blue"/></g>
      </g>
    </svg>
  )svg";

  const auto renderExternal = [&](std::string_view hostSource) {
    SVGDocument::Settings settings;
    settings.processingMode = ProcessingMode::DynamicInteractive;
    settings.resourceLoader = std::make_unique<MapSvgResourceLoader>(
        std::vector<std::pair<std::string, std::string>>{{"external.svg", std::string(kExternal)}});
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(hostSource, warnings, parser::SVGParser::Options(),
                                              std::move(settings));
    EXPECT_THAT(parsed, NoParseError());
    if (parsed.hasError()) {
      return RendererBitmap{};
    }
    SVGDocument document = std::move(parsed.result());
    document.setCanvasSize(64, 64);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  struct Case {
    const char* name;
    const char* fragment;
    std::string_view expected;
  };
  constexpr Case kCases[] = {
      {"rect_size", "a",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
         <rect x="0" y="0" width="32" height="16" fill="blue"/>
       </svg>)svg"},
      {"css_translate", "b",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
         <rect x="16" y="32" width="16" height="8" fill="blue"/>
       </svg>)svg"},
      {"transform_origin", "c",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
         <rect x="16" y="16" width="8" height="4" fill="blue"/>
       </svg>)svg"},
  };

  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.name);
    const std::string host =
        std::string(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><use href="external.svg#)svg") +
        testCase.fragment + R"svg("/></svg>)svg";
    const RendererBitmap expected = RenderFullSvgDocument64(testCase.expected);
    ExpectVisibleBitmap(expected, std::string("ext_use_group_expected_") + testCase.name);
    editor::tests::CompareBitmapToBitmap(renderExternal(host), expected,
                                         std::string("ext_use_group_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }

  // One external file used in two viewports of different sizes in the same host document.
  const std::string dualHost = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <use href="external.svg#a"/>
      <svg y="32" width="32" height="32">
        <use href="external.svg#a"/>
      </svg>
    </svg>
  )svg";
  const RendererBitmap dualExpected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect x="0" y="0" width="32" height="16" fill="blue"/>
      <rect x="0" y="32" width="16" height="8" fill="blue"/>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(renderExternal(dualHost), dualExpected,
                                       "ext_use_group_two_viewports",
                                       editor::tests::PixelmatchIdentityParams());
}

// Percentages in the transform of an element in a third file reached through two external <use>
// links resolve against the viewport around the first <use>.
TEST_F(RendererRegressionTests, ChainedExternalUseTransformPercentagesResolveAgainstHostViewport) {
  struct TargetCase {
    const char* name;
    std::string_view targetMarkup;
    std::string_view expected;
  };
  constexpr TargetCase kTargets[] = {
      {"group_transform_origin",
       R"svg(<g id="y" transform="scale(.5)" transform-origin="50% 50%">
         <rect width="16" height="8" fill="blue"/>
       </g>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
         <rect x="16" y="16" width="8" height="4" fill="blue"/>
       </svg>)svg"},
      {"group_translate",
       R"svg(<g id="y" style="transform: translate(25%, 50%)">
         <rect width="16" height="8" fill="blue"/>
       </g>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
         <rect x="16" y="32" width="16" height="8" fill="blue"/>
       </svg>)svg"},
      {"svg_transform_origin",
       R"svg(<svg id="y" width="16" height="16" transform="scale(.5)" transform-origin="50% 50%">
         <rect width="16" height="8" fill="blue"/>
       </svg>)svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
         <rect x="16" y="16" width="8" height="4" fill="blue"/>
       </svg>)svg"},
  };
  struct MiddleCase {
    const char* name;
    std::string_view middleMarkup;
  };
  constexpr MiddleCase kMiddles[] = {
      {"direct_use", R"svg(<use id="x" href="b.svg#y"/>)svg"},
      {"group_wrapped_use", R"svg(<g id="x"><use href="b.svg#y"/></g>)svg"},
  };

  constexpr std::string_view kHost =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><use href="a.svg#x"/></svg>)svg";

  for (const TargetCase& target : kTargets) {
    const std::string bSvg =
        std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">)svg") +
        std::string(target.targetMarkup) + "</svg>";
    const RendererBitmap expected = RenderFullSvgDocument64(target.expected);
    ExpectVisibleBitmap(expected, std::string("chained_ext_use_expected_") + target.name);

    for (const MiddleCase& middle : kMiddles) {
      const std::string label = std::string(target.name) + "_" + middle.name;
      SCOPED_TRACE(label);
      const std::string aSvg =
          std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">)svg") +
          std::string(middle.middleMarkup) + "</svg>";

      const std::vector<std::pair<std::string, std::string>> files = {{"a.svg", aSvg},
                                                                      {"b.svg", bSvg}};
      auto family = std::make_shared<components::DocumentResourceFamilyBudget>();
      auto makeParseCallback =
          [](auto& self, const std::vector<std::pair<std::string, std::string>>& allFiles,
             const std::shared_ptr<components::DocumentResourceFamilyBudget>& budget)
          -> std::function<std::optional<SVGDocumentHandle>(const std::vector<uint8_t>&,
                                                            ParseWarningSink&)> {
        return [self, allFiles, budget](
                   const std::vector<uint8_t>& bytes,
                   ParseWarningSink& subWarnings) -> std::optional<SVGDocumentHandle> {
          SVGDocument::Settings subSettings;
          subSettings.processingMode = ProcessingMode::DynamicInteractive;
          subSettings.resourceFamilyBudget = budget;
          subSettings.resourceLoader = std::make_unique<MapSvgResourceLoader>(allFiles);
          subSettings.svgParseCallback = self(self, allFiles, budget);
          auto subParsed = parser::SVGParser::ParseSVG(
              std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
              subWarnings, parser::SVGParser::Options(), std::move(subSettings));
          if (subParsed.hasError()) {
            return std::nullopt;
          }
          return subParsed.result().handle();
        };
      };

      SVGDocument::Settings settings;
      settings.processingMode = ProcessingMode::DynamicInteractive;
      settings.resourceFamilyBudget = family;
      settings.resourceLoader = std::make_unique<MapSvgResourceLoader>(files);
      settings.svgParseCallback = makeParseCallback(makeParseCallback, files, family);
      ParseWarningSink warnings;
      auto parsed = parser::SVGParser::ParseSVG(kHost, warnings, parser::SVGParser::Options(),
                                                std::move(settings));
      ASSERT_THAT(parsed, NoParseError());
      SVGDocument document = std::move(parsed.result());
      document.setCanvasSize(64, 64);
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithBackend(document, ActiveRendererBackend()), expected,
          "chained_ext_use_" + label, editor::tests::PixelmatchIdentityParams());
    }
  }
}

// Percentages in a visible <feImage> target resolve against the viewport of the filtered element
// rather than the target's own enclosing viewport.
TEST_F(RendererRegressionTests, VisibleFeImageTargetPercentagesUseFilteredElementViewport) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }

  const auto render128 = [&](std::string_view source) {
    SVGDocument document = ParseSvg(source);
    document.setCanvasSize(128, 128);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  };

  const RendererBitmap expected = render128(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="128" height="128" viewBox="0 0 64 64">
      <rect width="32" height="16" fill="white"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "visible_feimage_expected");

  struct Case {
    const char* name;
    std::string_view content;
  };
  constexpr Case kCases[] = {
      {"rect", R"svg(<rect width="50%" height="25%" fill="white"/>)svg"},
      {"svg",
       R"svg(<svg width="50%" height="25%"><rect width="100%" height="100%" fill="white"/></svg>)svg"},
      {"use", R"svg(<use width="50%" height="25%" href="#s"/>)svg"},
  };

  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.name);
    std::string svg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="128" height="128" viewBox="0 0 64 64">
        <defs>
          <symbol id="s"><rect width="100%" height="100%" fill="white"/></symbol>
        </defs>
        <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
          <feImage href="#c"/>
        </filter>
        <svg width="32" height="32" overflow="visible">
          <g id="c">)svg";
    svg += testCase.content;
    svg += R"svg(</g>
        </svg>
        <rect width="64" height="64" filter="url(#f)"/>
      </svg>
    )svg";
    editor::tests::CompareBitmapToBitmap(render128(svg), expected,
                                         std::string("visible_feimage_") + testCase.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(RendererRegressionTests, WideStrokeOfSmallCircleHasNoSpikeWhereThePathCloses) {
  for (const std::string_view shape :
       {R"(<circle cx="32" cy="32" r="1")", R"(<ellipse cx="32" cy="32" rx="1" ry="0.5")"}) {
    SCOPED_TRACE(shape);
    const RendererBitmap bitmap = RenderFullSvgDocument64(
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)") +
        std::string(shape) + R"( stroke="black" stroke-width="40"/></svg>)");

    // The stroke covers x = 11 to x = 53.
    EXPECT_THAT(PixelAt(bitmap, 54, 32), testing::ElementsAre(0, 0, 0, 0))
        << "rendered bitmap: " << WriteBitmapToTestOutputs(bitmap, "small_circle_wide_stroke");
    // tiny-skia strokes the curves itself and leaves a hole in the middle of so wide a stroke,
    // which is a defect of its own.
    if (ActiveRendererBackend() == RendererBackend::Geode) {
      EXPECT_THAT(CountOpaqueInRow(bitmap, 32), testing::Eq(42));
      // The corners of the square around the stroke stay empty.
      for (const Vector2i& corner :
           {Vector2i(15, 15), Vector2i(48, 15), Vector2i(48, 48), Vector2i(15, 48)}) {
        EXPECT_THAT(PixelAt(bitmap, corner.x, corner.y), testing::ElementsAre(0, 0, 0, 0));
      }
    }
  }
}

/// Returns for each pixel of a \p size bitmap with \p viewBoxFromPixel the distance of its center
/// to an ellipse with the given radii around the origin.
std::vector<double> DistancesToEllipse(const Vector2i& size, const Transform2d& viewBoxFromPixel,
                                       const Vector2d& radius) {
  std::vector<Vector2d> outline;
  for (int i = 0; i < 250; ++i) {
    const double angle = i * MathConstants<double>::kPi / 125;
    outline.emplace_back(radius.x * std::cos(angle), radius.y * std::sin(angle));
  }
  std::vector<double> distances;
  for (int y = 0; y < size.y; ++y) {
    for (int x = 0; x < size.x; ++x) {
      const Vector2d center = viewBoxFromPixel.transformPosition(Vector2d(x + 0.5, y + 0.5));
      double distance = std::numeric_limits<double>::infinity();
      for (const Vector2d& point : outline) {
        distance = std::min(distance, (center - point).length());
      }
      distances.push_back(distance);
    }
  }
  return distances;
}

/// A thin ellipse turns tightly at its ends but has no corner, so its stroke covers the points
/// within half the stroke width of it for every join.
TEST_F(RendererRegressionTests, StrokeOfThinEllipseDoesNotDependOnTheJoin) {
  if (ActiveRendererBackend() != RendererBackend::Geode) {
    GTEST_SKIP() << "The CPU renderer strokes curves itself, up to 0.6 units too wide here";
  }
  struct TestCase {
    Vector2d radius;
    double width;
  };
  const TestCase kCases[] = {{{100, 2}, 40}, {{100, 10}, 40}, {{60, 1}, 20}};
  const Vector2i kSize(480, 120);
  for (const TestCase& testCase : kCases) {
    const std::vector<double> distances = DistancesToEllipse(
        kSize, Transform2d::Scale(0.5) * Transform2d::Translate(-120, -30), testCase.radius);
    for (const std::string_view join : {"miter", "bevel", "round"}) {
      std::ostringstream svg;
      svg << R"(<svg xmlns="http://www.w3.org/2000/svg" width="480" height="120")"
          << R"( viewBox="-120 -30 240 60"><ellipse rx=")" << testCase.radius.x << R"(" ry=")"
          << testCase.radius.y << R"(" fill="none" stroke="black" stroke-width=")" << testCase.width
          << R"(" stroke-linejoin=")" << join << R"("/></svg>)";
      SCOPED_TRACE(svg.str());
      SVGDocument document = ParseSvg(svg.str());
      document.setCanvasSize(kSize.x, kSize.y);
      const RendererBitmap bitmap = RenderDocumentWithBackend(document, ActiveRendererBackend());

      std::vector<Vector2i> missing;
      std::vector<Vector2i> extra;
      for (int y = 0; y < kSize.y; ++y) {
        for (int x = 0; x < kSize.x; ++x) {
          // Half a unit is one pixel.
          const double fromEdge = distances[y * kSize.x + x] - testCase.width / 2;
          const bool painted = PixelAt(bitmap, x, y)[3] >= 128;
          if (fromEdge < -0.5 && !painted) {
            missing.emplace_back(x, y);
          } else if (fromEdge > 0.5 && painted) {
            extra.emplace_back(x, y);
          }
        }
      }
      EXPECT_THAT(missing, testing::IsEmpty());
      EXPECT_THAT(extra, testing::IsEmpty());
    }
  }
}

TEST_F(RendererRegressionTests, TightEndBendCubicStrokeDrawsRoundBend) {
  SVGDocument doc = ParseSvg(R"svg(
    <svg viewBox="0 0 200 200" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
      <path d="M 175 15 C 175 30 175.1 175 175 175 H 15"
            fill="none" stroke="green" stroke-width="20" stroke-linejoin="bevel"/>
    </svg>
  )svg");
  doc.setCanvasSize(200, 200);
  const RendererBitmap bitmap = RenderDocumentWithBackend(doc, ActiveRendererBackend());
  EXPECT_THAT(PixelAt(bitmap, 181, 181), testing::ElementsAre(0, 128, 0, 255));
}

TEST_F(RendererRegressionTests, SquareCapPreservesCurveOutlineWhenPathEndsWithLine) {
  SVGDocument buttDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96">
      <path d="M22 70 Q22 30 50 30 L72 45" fill="none" stroke="black"
            stroke-width="10" stroke-linecap="butt" stroke-linejoin="round"/>
    </svg>
  )svg");
  SVGDocument squareDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96">
      <path d="M22 70 Q22 30 50 30 L72 45" fill="none" stroke="black"
            stroke-width="10" stroke-linecap="square" stroke-linejoin="round"/>
    </svg>
  )svg");
  buttDoc.setCanvasSize(96, 96);
  squareDoc.setCanvasSize(96, 96);
  const RendererBitmap buttBitmap = RenderDocumentWithBackend(buttDoc, ActiveRendererBackend());
  const RendererBitmap squareBitmap = RenderDocumentWithBackend(squareDoc, ActiveRendererBackend());

  int maxAlphaDiff = 0;
  Vector2i worstCoord(0, 0);
  for (int y = 20; y <= 62; ++y) {
    for (int x = 15; x <= 50; ++x) {
      const int diff = std::abs(static_cast<int>(PixelAt(squareBitmap, x, y)[3]) -
                                static_cast<int>(PixelAt(buttBitmap, x, y)[3]));
      if (diff > maxAlphaDiff) {
        maxAlphaDiff = diff;
        worstCoord = Vector2i(x, y);
      }
    }
  }
  EXPECT_LE(maxAlphaDiff, 8) << "worst alpha mismatch at (" << worstCoord.x << ", " << worstCoord.y
                             << ")";
  for (const Vector2i& probe : {Vector2i(25, 42), Vector2i(33, 35), Vector2i(42, 30)}) {
    EXPECT_NEAR(PixelAt(squareBitmap, probe.x, probe.y)[3],
                PixelAt(buttBitmap, probe.x, probe.y)[3], 8)
        << "curve probe at (" << probe.x << ", " << probe.y << ")";
  }
}

TEST_F(RendererRegressionTests, DashedZeroLengthSubpathRendersCapWhenDashCoversPoint) {
  if (ActiveRendererBackend() != RendererBackend::TinySkia) {
    GTEST_SKIP() << "Dashed zero-length subpath cap parity for TinySkia (#3507)";
  }

  const auto renderAlpha = [](std::string_view d, std::string_view dasharray,
                              std::string_view dashoffset) {
    SVGDocument doc = ParseSvg(std::string(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
        <path d=")svg") + std::string(d) +
                               R"svg(" fill="none" stroke="black" stroke-width="20"
              stroke-linecap="round" stroke-dasharray=")svg" +
                               std::string(dasharray) + R"svg(" stroke-dashoffset=")svg" +
                               std::string(dashoffset) + R"svg("/>
      </svg>
    )svg");
    doc.setCanvasSize(200, 200);
    const RendererBitmap bitmap = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    return PixelAt(bitmap, 100, 100)[3];
  };

  EXPECT_EQ(renderAlpha("M100 100L100 100", "1 1", "0"), 255);
  EXPECT_EQ(renderAlpha("M100 100L100 100", "1 1", "1.5"), 0);
  EXPECT_EQ(renderAlpha("M100 100L100 100", "0 5", "0"), 255);
  EXPECT_EQ(renderAlpha("M100 100Z", "1 1", "0"), 255);
  EXPECT_EQ(renderAlpha("M100 100Z", "1 1", "1.5"), 0);
}

TEST_F(RendererRegressionTests, ZeroLengthSubpathSquareCapFollowsPathDirectionality) {
  const auto render = [](std::string_view d) {
    SVGDocument doc = ParseSvg(std::string(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
        <path d=")svg") + std::string(d) +
                               R"svg(" fill="none" stroke="black" stroke-width="20"
              stroke-linecap="square"/>
      </svg>
    )svg");
    doc.setCanvasSize(200, 200);
    return RenderDocumentWithBackend(doc, ActiveRendererBackend());
  };

  for (const std::string_view d :
       {"M20 20L40 40M100 100Z", "M20 20L40 40M100 100L100 100", "M100 100ZM20 20L40 40"}) {
    const RendererBitmap bitmap = render(d);
    EXPECT_THAT(PixelAt(bitmap, 112, 100), testing::ElementsAre(0, 0, 0, 255)) << "path: " << d;
    EXPECT_THAT(PixelAt(bitmap, 109, 109), testing::ElementsAre(0, 0, 0, 0)) << "path: " << d;
  }
}

TEST_F(RendererRegressionTests, ConvolveMatrixExtremeKernelUnitLengthDoesNotOverflow) {
  for (const std::string_view edgeMode : {"none", "duplicate", "wrap"}) {
    SCOPED_TRACE(edgeMode);
    SVGDocument doc = ParseSvg(std::string(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <defs>
          <filter id="f" x="0" y="0" width="32" height="32" filterUnits="userSpaceOnUse">
            <feConvolveMatrix order="3 1" kernelMatrix="0 0 1" divisor="1"
                              kernelUnitLength="1e30 1e30" edgeMode=")svg") +
                               std::string(edgeMode) + R"svg("/>
          </filter>
        </defs>
        <rect x="0" y="0" width="32" height="32" fill="red" filter="url(#f)"/>
      </svg>
    )svg");
    doc.setCanvasSize(32, 32);
    const RendererBitmap bitmap = RenderDocumentWithBackend(doc, ActiveRendererBackend());
    ASSERT_FALSE(bitmap.empty());
  }
}

TEST_F(RendererRegressionTests, TransformBoxRendersShapesGroupsAndNestedSvg) {
  // Shape with fill-box, content-box, stroke-box, border-box, and view-box.
  const RendererBitmap expectedShapeFill = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="8" y="16" width="24" height="12" stroke="navy" stroke-width="4" fill="green"
            style="transform-origin: 20px 22px; transform: translate(12px, 6px) rotate(90deg)" />
    </svg>
  )svg");
  ExpectVisibleBitmap(expectedShapeFill, "transform_box_shape_fill_visible");

  const RendererBitmap actualShapeFill = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="8" y="16" width="24" height="12" stroke="navy" stroke-width="4" fill="green"
            style="transform-box: fill-box; transform-origin: 50% 50%; transform: translate(50%, 50%) rotate(90deg)" />
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualShapeFill, expectedShapeFill,
                                       "transform_box_shape_fill",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap actualShapeContent = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="8" y="16" width="24" height="12" stroke="navy" stroke-width="4" fill="green"
            style="transform-box: content-box; transform-origin: 50% 50%; transform: translate(50%, 50%) rotate(90deg)" />
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualShapeContent, expectedShapeFill,
                                       "transform_box_shape_content",
                                       editor::tests::PixelmatchIdentityParams());

  // Stroke-box is [6, 34] x [14, 30] (28x16), so translate(50%, 50%) is (14, 8).
  const RendererBitmap expectedShapeStroke = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="8" y="16" width="24" height="12" stroke="navy" stroke-width="4" fill="green"
            style="transform-origin: 6px 14px; transform: translate(14px, 8px)" />
    </svg>
  )svg");
  const RendererBitmap actualShapeStroke = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="8" y="16" width="24" height="12" stroke="navy" stroke-width="4" fill="green"
            style="transform-box: stroke-box; transform-origin: 0% 0%; transform: translate(50%, 50%)" />
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualShapeStroke, expectedShapeStroke,
                                       "transform_box_shape_stroke",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap actualShapeBorder = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <rect x="8" y="16" width="24" height="12" stroke="navy" stroke-width="4" fill="green"
            style="transform-box: border-box; transform-origin: 0% 0%; transform: translate(50%, 50%)" />
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualShapeBorder, expectedShapeStroke,
                                       "transform_box_shape_border",
                                       editor::tests::PixelmatchIdentityParams());

  // Group with fill-box spanning [8, 28] x [10, 30] (center 18, 20).
  const RendererBitmap expectedGroup = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <g style="transform-origin: 18px 20px; transform: rotate(90deg)">
        <rect x="8" y="10" width="12" height="8" fill="crimson" />
        <rect x="20" y="22" width="8" height="8" fill="teal" />
      </g>
    </svg>
  )svg");
  const RendererBitmap actualGroup = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <g style="transform-box: fill-box; transform-origin: 50% 50%; transform: rotate(90deg)">
        <rect x="8" y="10" width="12" height="8" fill="crimson" />
        <rect x="20" y="22" width="8" height="8" fill="teal" />
      </g>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualGroup, expectedGroup, "transform_box_group_fill",
                                       editor::tests::PixelmatchIdentityParams());

  // Nested <svg> maps rect (0, 0, 10, 20) via scale(2) + translate(16, 12) to [16, 36] x [12, 52],
  // center (26, 32).
  const RendererBitmap expectedNestedSvg = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <svg x="16" y="12" width="40" height="40" viewBox="0 0 20 20"
           style="transform-origin: 26px 32px; transform: rotate(90deg)">
        <rect x="0" y="0" width="10" height="20" fill="purple" />
      </svg>
    </svg>
  )svg");
  const RendererBitmap actualNestedSvg = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <svg x="16" y="12" width="40" height="40" viewBox="0 0 20 20"
           style="transform-box: fill-box; transform-origin: 50% 50%; transform: rotate(90deg)">
        <rect x="0" y="0" width="10" height="20" fill="purple" />
      </svg>
    </svg>
  )svg");
  editor::tests::CompareBitmapToBitmap(actualNestedSvg, expectedNestedSvg,
                                       "transform_box_nested_svg_fill",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(RendererRegressionTests, TransformBoxRendersTextElement) {
  if (!IsTextBuiltIn()) {
    GTEST_SKIP() << "Text rendering is disabled in this build.";
  }

  SVGDocument probe = instantiateSubtree(
      R"svg(<text id="t" x="10" y="34" font-family="Noto Sans" font-size="16" fill="black">Hi</text>)svg",
      {}, Vector2i(64, 64));
  RegisterFontsFromDirectoryForTesting(probe, ResvgResourceRoot() / "fonts");
  auto textElement = probe.querySelector("#t");
  ASSERT_THAT(textElement, testing::Optional(testing::_));
  const Box2d textBox = textElement->cast<SVGTextElement>().objectBoundingBox();
  ASSERT_FALSE(textBox.isEmpty());

  const Vector2d center = textBox.topLeft + textBox.size() * 0.5;
  const std::string expectedMarkup =
      R"svg(<text x="10" y="34" font-family="Noto Sans" font-size="16" fill="black" )svg"
      "style=\"transform-origin: " +
      std::to_string(center.x) + "px " + std::to_string(center.y) + "px; transform: translate(" +
      std::to_string(textBox.width() * 0.5) + "px, 0px) rotate(180deg)\">Hi</text>";
  SVGDocument expectedDoc = instantiateSubtree(expectedMarkup, {}, Vector2i(64, 64));
  SVGDocument actualDoc = instantiateSubtree(
      R"svg(<text x="10" y="34" font-family="Noto Sans" font-size="16" fill="black"
            style="transform-box: fill-box; transform-origin: 50% 50%; transform: translate(50%, 0) rotate(180deg)">Hi</text>)svg",
      {}, Vector2i(64, 64));
  RegisterFontsFromDirectoryForTesting(expectedDoc, ResvgResourceRoot() / "fonts");
  RegisterFontsFromDirectoryForTesting(actualDoc, ResvgResourceRoot() / "fonts");

  const RendererBitmap expectedBitmap =
      RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
  const RendererBitmap actualBitmap = RenderDocumentWithBackend(actualDoc, ActiveRendererBackend());
  ExpectVisibleBitmap(actualBitmap, "transform_box_text_visible");
  editor::tests::CompareBitmapToBitmap(actualBitmap, expectedBitmap, "transform_box_text_fill",
                                       editor::tests::PixelmatchIdentityParams());
}

// A child with `transform-box: view-box` inside an externally `<use>`d `<symbol viewBox="...">`
// resolves its transform percentages against the symbol's `viewBox`, not the host viewport.
TEST_F(RendererRegressionTests, TransformBoxViewBoxInsideExternalSymbolUsesSymbolViewBox) {
  constexpr std::string_view kExternal = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <symbol id="s" viewBox="0 0 32 32">
        <rect width="16" height="8" fill="blue"
              style="transform-box: view-box; transform-origin: 50% 50%; transform: scale(0.5)"/>
      </symbol>
    </svg>
  )svg";
  constexpr std::string_view kHost = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <use href="external.svg#s" width="64" height="64"/>
    </svg>
  )svg";
  // In the symbol's 32x32 viewBox, 50% 50% is (16, 16); scaling (0,0)..(16,8) by 0.5 around
  // (16, 16) yields (8, 8)..(16, 12), which scales 2x to (16, 16)..(32, 24) on the 64x64 canvas.
  const RendererBitmap expected = RenderFullSvgDocument64(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <rect x="16" y="16" width="16" height="8" fill="blue"/>
    </svg>
  )svg");
  ExpectVisibleBitmap(expected, "transform_box_ext_symbol_expected");

  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::DynamicInteractive;
  settings.resourceLoader = std::make_unique<MapSvgResourceLoader>(
      std::vector<std::pair<std::string, std::string>>{{"external.svg", std::string(kExternal)}});
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(kHost, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(64, 64);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       expected, "transform_box_ext_symbol",
                                       editor::tests::PixelmatchIdentityParams());
}

// Dynamically updating the `viewBox` of a nested `<svg>` enclosing a `userSpaceOnUse` gradient
// updates the gradient's resolved percentage coordinates on the next render.
TEST_F(RendererRegressionTests, DynamicNestedViewportEditUpdatesUserSpaceGradient) {
  SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
      <svg id="inner" width="128" height="128" viewBox="0 0 32 32">
        <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="12.5%" y2="0"
                        spreadMethod="repeat">
          <stop offset=".5" stop-color="blue"/>
          <stop offset=".5" stop-color="blue" stop-opacity="0"/>
        </linearGradient>
      </svg>
      <rect width="128" height="128" fill="url(#g)"/>
    </svg>
  )svg");
  document.setCanvasSize(128, 128);
  std::ignore = RenderDocumentWithBackend(document, ActiveRendererBackend());

  auto inner = document.querySelector("#inner");
  ASSERT_THAT(inner, testing::Optional(testing::_));
  inner->setAttribute("viewBox", "0 0 64 64");

  SVGDocument expectedDoc = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
      <linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="8" y2="0"
                      spreadMethod="repeat">
        <stop offset=".5" stop-color="blue"/>
        <stop offset=".5" stop-color="blue" stop-opacity="0"/>
      </linearGradient>
      <rect width="128" height="128" fill="url(#g)"/>
    </svg>
  )svg");
  expectedDoc.setCanvasSize(128, 128);
  const RendererBitmap expected = RenderDocumentWithBackend(expectedDoc, ActiveRendererBackend());
  ExpectVisibleBitmap(expected, "dynamic_nested_viewport_gradient_expected");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithBackend(document, ActiveRendererBackend()),
                                       expected, "dynamic_nested_viewport_gradient",
                                       editor::tests::PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::svg
