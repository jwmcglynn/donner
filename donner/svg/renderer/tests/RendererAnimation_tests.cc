#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <utility>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGFEOffsetElement.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGLineElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGPolylineElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGSymbolElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/PolyComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/AnimationPresentation.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/tests/ParserTestUtils.h"

/// @file
/// Time-sampled golden render checks for the initial SMIL animation subset. Each test renders a
/// small SVG at fixed document times and compares the result against a hand-verifiable ASCII golden
/// (black fill renders as '@', background as '.'). Covers before/mid/after phases, freeze vs remove
/// fill, remove revert across time samples of one live document, transform animation, and
/// repeatCount.

namespace donner::svg {
namespace {

/// Parse an animated fragment through the default parser on a 16x16 canvas.
SVGDocument parseAnimated(std::string_view fragment) {
  parser::SVGParser::Options options;
  return instantiateSubtree(fragment, options, Vector2i(16, 16));
}

}  // namespace

TEST(RendererAnimation, MotionRetainsSmallOffsetsOnLargeCoordinates) {
  auto document = parseAnimated(
      "<rect width='4' height='4' transform='translate(-1000000000000)'>"
      "<animateMotion path='M1000000000002 0H1000000000010' dur='2s' fill='freeze'/>"
      "</rect>");
  for (const auto& [time, x] :
       {std::pair{0.0, 2}, std::pair{1.0, 6}, std::pair{3.0, 10}, std::pair{0.5, 4}}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    auto expected = parseAnimated("<rect x='" + std::to_string(x) + "' width='4' height='4'/>");
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                         RenderDocumentWithActiveBackend(expected),
                                         "motion-coordinate-precision-" + std::to_string(time),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimation, GeometryGrowFreeze) {
  // <animate> on rect width from 4 to 12 over 2s, frozen after.
  SVGDocument document = parseAnimated(R"(
    <rect x="0" y="0" width="4" height="16" fill="black">
      <animate attributeName="width" from="4" to="12" begin="0s" dur="2s" fill="freeze" />
    </rect>
  )");

  // t=0 (before/start): width = 4.
  document.setTime(0.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));

  // t=1 (mid, 50%): width = 8.
  document.setTime(1.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    )"));

  // t=3 (after, frozen): width = 12.
  document.setTime(3.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    @@@@@@@@@@@@....
    )"));
}

TEST(RendererAnimation, GeometryRemoveReverts) {
  // Default fill="remove": after the active interval the width reverts to its base (4). Rendering
  // the same live document at t=1 (active) then t=3 (after) exercises the base-component
  // backup/restore path.
  SVGDocument document = parseAnimated(R"(
    <rect x="0" y="0" width="4" height="16" fill="black">
      <animate attributeName="width" from="4" to="12" begin="0s" dur="2s" />
    </rect>
  )");

  // t=1 (active, 50%): width = 8.
  document.setTime(1.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    @@@@@@@@........
    )"));

  // t=3 (after, remove): reverts to base width = 4.
  document.setTime(3.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));
}

TEST(RendererAnimation, TransformTranslateFreeze) {
  // <animateTransform> translate from 0 to 8 over 2s, frozen after. A 4-wide bar slides right.
  SVGDocument document = parseAnimated(R"(
    <rect x="0" y="0" width="4" height="16" fill="black">
      <animateTransform attributeName="transform" type="translate"
                        from="0 0" to="8 0" begin="0s" dur="2s" fill="freeze" />
    </rect>
  )");

  // t=0: translate(0) -> columns 0-3.
  document.setTime(0.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));

  // t=1 (mid): translate(4) -> columns 4-7.
  document.setTime(1.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    ....@@@@........
    )"));

  // t=3 (after, frozen): translate(8) -> columns 8-11.
  document.setTime(3.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    ........@@@@....
    )"));
}

TEST(RendererAnimation, RepeatCount) {
  // width 0->16 over 2s, repeated twice. The frame at t=0.5 (iteration 0, 25%) and t=2.5
  // (iteration 1, 25%) must be identical (width = 4), demonstrating the repeat.
  SVGDocument document = parseAnimated(R"(
    <rect x="0" y="0" width="0" height="16" fill="black">
      <animate attributeName="width" from="0" to="16" begin="0s" dur="2s"
               repeatCount="2" fill="freeze" />
    </rect>
  )");

  // t=0.5: iteration 0, 25% -> width = 4.
  document.setTime(0.5);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));

  // t=2.5: iteration 1, 25% -> width = 4 again (repeat).
  document.setTime(2.5);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    @@@@............
    )"));

  // t=5: after active duration (4s), frozen at final width = 16.
  document.setTime(5.0);
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(document).matches(R"(
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    @@@@@@@@@@@@@@@@
    )"));
}

TEST(RendererAnimation, AnimatedGroupFillIsInheritedAndReverts) {
  auto document = parseAnimated(R"svg(
    <g fill="white"><set attributeName="fill" to="black" begin="1s" dur="1s"/>
      <rect width="16" height="16"/></g>)svg");
  document.setTime(1.5);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith(std::string(16, '@')));
  document.setTime(3);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith(std::string(16, '.')));
}

TEST(RendererAnimation, AnimatedOpacityOverridesStyleButRespectsImportant) {
  auto document = parseAnimated(R"svg(
    <rect width="16" height="16" fill="black" style="opacity:1">
      <animate attributeName="opacity" from="0" to="0" dur="2s"/>
    </rect>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith(std::string(16, '.')));
  auto important = parseAnimated(R"svg(
    <rect width="16" height="16" fill="black" style="opacity:1!important">
      <animate attributeName="opacity" from="0" to="0" dur="2s"/>
    </rect>)svg");
  important.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(important).generated,
              testing::StartsWith(std::string(16, '@')));
}

TEST(RendererAnimation, AuthoredGeometryChangeSurvivesAnimationRemoval) {
  auto document = parseAnimated(R"svg(
    <rect id="r" width="4" height="16" fill="black">
      <animate attributeName="width" from="4" to="8" dur="1s"/>
    </rect>)svg");
  document.setTime(0.5);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@.........."));
  auto rect = document.querySelector("#r");
  ASSERT_THAT(rect, testing::Ne(std::nullopt));
  rect->setAttribute("width", "12");
  document.setTime(2);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@@@@@...."));
}

TEST(RendererAnimation, PolygonPointAnimationRendersAndReverts) {
  auto document = parseAnimated(R"svg(
    <polygon points="0 0 4 0 4 16 0 16" fill="black">
      <animate attributeName="points" from="0 0 4 0 4 16 0 16" to="0 0 12 0 12 16 0 16" dur="2s"/>
    </polygon>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@........"));
  document.setTime(3);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@............"));
}

TEST(RendererAnimation, SecureStaticDoesNotEvaluateAnimation) {
  parser::SVGParser::Options options;
  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureStatic;
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
      <rect width="16" height="16" fill="black"><set attributeName="fill" to="white"/></rect>
    </svg>)svg",
                                            warnings, options, std::move(settings));
  ASSERT_THAT(parsed, NoParseError());
  parsed.result().setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(parsed.result()).generated,
              testing::StartsWith(std::string(16, '@')));
  EXPECT_THAT(parsed.result().animationEvents(-1, 2).events, testing::IsEmpty());
}

TEST(RendererAnimation, LinearRgbColorInterpolationUsesLinearLight) {
  auto document = parseAnimated(R"svg(
    <rect width="16" height="16" color-interpolation="linearRGB">
      <animate attributeName="fill" from="black" to="white" dur="2s"/>
    </rect>)svg");
  document.setTime(1);
  const auto bitmap = RenderDocumentWithActiveBackend(document);
  EXPECT_THAT(test::PixelAt(bitmap, 8, 8), test::Rgba(188, 188, 188, 255));
}

TEST(RendererAnimation, ToOnlyGeometryUsesStylesheetUnderlyingValue) {
  auto document = parseAnimated(R"svg(
    <style>rect { width: 4px; }</style>
    <rect width="2" height="16" fill="black">
      <animate attributeName="width" to="12" dur="2s"/>
    </rect>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@........"));
}

TEST(RendererAnimation, FilterOffsetAnimationRendersAndRestores) {
  auto document = parseAnimated(R"svg(
    <defs><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <feOffset dx="0"><animate attributeName="dx" from="0" to="8" dur="2s"/></feOffset>
    </filter></defs><rect width="4" height="16" fill="black" filter="url(#f)"/>)svg");
  document.setTime(1);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("....@@@@........"));
  document.setTime(3);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@............"));
}

TEST(RendererAnimation, GradientGeometryMatchesIndependentStaticGradient) {
  auto document = parseAnimated(R"svg(
    <defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="8">
      <animate attributeName="x2" from="8" to="24" dur="2s"/>
      <stop stop-color="black"/><stop offset="1" stop-color="white"/>
    </linearGradient></defs><rect width="16" height="16" fill="url(#g)"/>)svg");
  auto expected = parseAnimated(R"svg(
    <defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="16">
      <stop stop-color="black"/><stop offset="1" stop-color="white"/>
    </linearGradient></defs><rect width="16" height="16" fill="url(#g)"/>)svg");
  document.setTime(1);
  EXPECT_EQ(RendererTestUtils::renderToAsciiImage(document).generated,
            RendererTestUtils::renderToAsciiImage(expected).generated);
}

TEST(RendererAnimation, AnimatedViewBoxMatchesIndependentStaticViewport) {
  auto document = parseAnimated(R"svg(
    <svg width="16" height="16" viewBox="0 0 16 16" preserveAspectRatio="none">
      <animate attributeName="viewBox" from="0 0 16 16" to="0 0 32 16" dur="1s" fill="freeze"/>
      <rect width="16" height="16" fill="black"/>
    </svg>)svg");
  document.setTime(2);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@........"));
}

TEST(RendererAnimation, AuthoredShapeEditsDuringPlaybackSurviveRemoval) {
  struct Case {
    std::string_view fragment;
    std::string_view attribute;
    std::string_view replacement;
    std::string_view expected;
    std::string_view removed;
  };
  const Case cases[] = {
      {R"(<path id="s" d="M0 0H4V16H0Z"><set attributeName="d" to="M0 0H8V16H0Z" dur="1s"/></path>)",
       "d", "M0 0H12V16H0Z", "@@@@@@@@@@@@....", "................"},
      {R"(<polygon id="s" points="0 0 4 0 4 16 0 16"><set attributeName="points" to="0 0 8 0 8 16 0 16" dur="1s"/></polygon>)",
       "points", "0 0 12 0 12 16 0 16", "@@@@@@@@@@@@....", "................"},
      {R"(<line id="s" x2="4" y1="1" y2="1" stroke="black" stroke-width="2"><set attributeName="x2" to="8" dur="1s"/></line>)",
       "x2", "12", "@@@@@@@@@@@@....", "................"},
      {R"svg(<rect id="s" width="4" height="16" transform="translate(4)"><set attributeName="transform" to="translate(8)" dur="1s"/></rect>)svg",
       "transform", "translate(12)", "............@@@@", "@@@@............"}};
  for (const auto& item : cases) {
    for (bool remove : {false, true}) {
      SCOPED_TRACE(testing::Message() << item.attribute << " remove=" << remove);
      auto document = parseAnimated(item.fragment);
      document.setTime(0.5);
      (void)RendererTestUtils::renderToAsciiImage(document);
      auto element = document.querySelector("#s").value();
      if (remove) {
        element.removeAttribute(item.attribute);
      } else {
        element.setAttribute(item.attribute, item.replacement);
      }
      document.setTime(2);
      EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
                  testing::StartsWith(std::string(remove ? item.removed : item.expected)));
    }
  }
}

TEST(RendererAnimation, TypedLineEditDuringPlaybackSurvivesRemoval) {
  auto document = parseAnimated(R"(
    <line id="s" x2="4" y1="1" y2="1" stroke="black" stroke-width="2">
      <set attributeName="x2" to="8" dur="1s"/></line>)");
  document.setTime(0.5);
  (void)RendererTestUtils::renderToAsciiImage(document);
  document.querySelector("#s")->cast<SVGLineElement>().setX2(Lengthd(12));
  document.setTime(2);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("@@@@@@@@@@@@...."));
}

TEST(RendererAnimation, TypedFilterEditDuringPlaybackSurvivesRemoval) {
  auto document = parseAnimated(R"svg(
    <defs><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
      <feOffset id="s" dx="0"><set attributeName="dx" to="4" dur="1s"/></feOffset>
    </filter></defs><rect width="4" height="16" fill="black" filter="url(#f)"/>)svg");
  document.setTime(0.5);
  (void)RendererTestUtils::renderToAsciiImage(document);
  document.querySelector("#s")->cast<SVGFEOffsetElement>().setOffset(12, 0);
  document.setTime(2);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("............@@@@"));
}

TEST(RendererAnimation, GeometryRestorationStorageSharesTheOutputBudget) {
  for (bool path : {false, true}) {
    SCOPED_TRACE(path);
    auto document = parseAnimated(
        path
            ? R"(<path id="s" d="M0 0L4 4"><set attributeName="d" to="M0 0L8 8" dur="2s"/></path>)"
            : R"(<polygon id="s" points="0 0 4 0 4 4"><set attributeName="points" to="0 0 8 0 8 8" dur="2s"/></polygon>)");
    auto handle = document.querySelector("#s")->entityHandle();
    components::AnimationSystem().advance(document.registry(), 1);
    components::AnimationResourceBudget smallGeometry;
    ASSERT_THAT(smallGeometry.reserveOutput(smallGeometry.kMaximumOutputBytes - 65536),
                testing::IsTrue());
    EXPECT_THAT(components::ReserveAnimationGeometryBackups(document.registry(), smallGeometry),
                testing::IsTrue());
    if (path) {
      PathBuilder spline;
      spline.moveTo({0, 0});
      for (int i = 0; i < 5000; ++i) {
        spline.lineTo({double(i), 0});
      }
      handle.get<components::PathComponent>().splineOverride = spline.build();
    } else {
      handle.get<components::PolyComponent>().points.resize(5000);
    }
    components::AnimationResourceBudget largeGeometry;
    ASSERT_THAT(largeGeometry.reserveOutput(largeGeometry.kMaximumOutputBytes - 65536),
                testing::IsTrue());
    EXPECT_THAT(components::ReserveAnimationGeometryBackups(document.registry(), largeGeometry),
                testing::IsFalse());
    EXPECT_THAT(largeGeometry.rejected(), testing::IsTrue());
  }
}

TEST(RendererAnimation, TypedEditsEqualToPresentationBecomeNewBaseValues) {
  auto document = parseAnimated(R"svg(
    <line id="line" x2="4"><set attributeName="x2" to="8" dur="1s"/></line>
    <polygon id="poly" points="0 0 4 0 4 4"><set attributeName="points" to="0 0 8 0 8 8" dur="1s"/></polygon>
    <filter><feOffset id="offset" dx="0"><set attributeName="dx" to="4" dur="1s"/></feOffset></filter>)svg");
  document.setTime(0.5);
  (void)RendererTestUtils::renderToAsciiImage(document);
  auto line = document.querySelector("#line")->cast<SVGLineElement>();
  auto poly = document.querySelector("#poly")->cast<SVGPolygonElement>();
  auto offset = document.querySelector("#offset")->cast<SVGFEOffsetElement>();
  line.setX2(Lengthd(8));
  poly.setPoints({{0, 0}, {8, 0}, {8, 8}});
  offset.setOffset(4, 0);
  document.setTime(2);
  (void)RendererTestUtils::renderToAsciiImage(document);
  EXPECT_THAT(line.x2(), testing::Eq(Lengthd(8)));
  EXPECT_THAT(poly.points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0), Vector2d(8, 8)));
  EXPECT_EQ(offset.dx(), 4);
}

TEST(RendererAnimation, SetNoneClearsStrokeDashesAndRestoresAfterSeeking) {
  auto document = parseAnimated(R"svg(
    <line id="line" x2="16" y1="8" y2="8" stroke="black" stroke-width="4"
          stroke-dasharray="4 4">
      <set attributeName="stroke-dasharray" to="none" begin="1s" dur="1s"/>
    </line>)svg");
  const std::string source(document.source());
  document.setTime(0);
  const auto dashed = RendererTestUtils::renderToAsciiImage(document).generated;
  EXPECT_THAT(dashed, testing::HasSubstr("@@@@....@@@@...."));
  document.setTime(1.5);
  const auto solid = RendererTestUtils::renderToAsciiImage(document).generated;
  EXPECT_THAT(solid, testing::HasSubstr("@@@@@@@@@@@@@@@@"));
  EXPECT_NE(solid, dashed);
  for (double time : {2.0, 0.5}) {
    document.setTime(time);
    EXPECT_EQ(RendererTestUtils::renderToAsciiImage(document).generated, dashed);
  }
  EXPECT_EQ(document.source(), source);
}

TEST(RendererAnimation, FractionalDurationFreezeRetainsEndpointAcrossSeeks) {
  auto document = parseAnimated(R"svg(
    <rect id="target" width="4" height="16">
      <animate attributeName="x" from="0" to="8" begin="0.1s" dur="0.3s" fill="freeze"/>
    </rect>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  document.setTime(0.25);
  (void)RendererTestUtils::renderToAsciiImage(document);
  EXPECT_NEAR(target->cast<SVGRectElement>().computedX().value, 4, 1e-12);
  for (double time : {0.4, 0.9, 100.0}) {
    document.setTime(time);
    EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
                testing::StartsWith("........@@@@...."));
  }
  document.setTime(0.25);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("....@@@@........"));
  document.setTime(0.4);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
              testing::StartsWith("........@@@@...."));
}

TEST(RendererAnimation, FractionalExplicitEndFreezesMidIterationAcrossSeeks) {
  auto document = parseAnimated(R"svg(
    <rect id="target" width="4" height="16">
      <animate attributeName="x" from="0" to="8" begin="0.1s" dur="0.3s" end="0.25s"
               fill="freeze"/>
    </rect>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  for (double time : {0.25, 1.0, 0.25}) {
    document.setTime(time);
    EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated,
                testing::StartsWith("....@@@@........"));
    EXPECT_NEAR(target->cast<SVGRectElement>().computedX().value, 4, 1e-12);
  }
}

TEST(RendererAnimation, TinyExplicitEndDoesNotCompleteAnIteration) {
  auto document = parseAnimated(R"svg(
    <rect id="target" width="4" height="16">
      <animate attributeName="x" from="0" to="8" dur="1s" end="0.0000000000000001s"
               fill="freeze"/>
    </rect>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  for (double time : {0.0000000000000001, 1.0}) {
    document.setTime(time);
    (void)RendererTestUtils::renderToAsciiImage(document);
    EXPECT_NEAR(target->cast<SVGRectElement>().computedX().value, 0, 1e-12);
  }
}

TEST(RendererAnimation, FractionalRepeatedAccumulationRetainsEveryCompletedIteration) {
  auto document = parseAnimated(R"svg(
    <rect id="target" x="2" width="2" height="16">
      <animate attributeName="x" by="4" begin="0.2s" dur="0.1s" repeatCount="3"
               additive="sum" accumulate="sum" fill="freeze"/>
    </rect>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  for (const auto& [time, x] : {std::pair{0.45, 12.0}, std::pair{0.5, 14.0}, std::pair{1.0, 14.0},
                                std::pair{0.45, 12.0}, std::pair{0.5, 14.0}}) {
    document.setTime(time);
    (void)RendererTestUtils::renderToAsciiImage(document);
    EXPECT_NEAR(target->cast<SVGRectElement>().computedX().value, x, 1e-12);
  }
}

TEST(RendererAnimation, RejectedPropertyProbePreservesAnimatedAppearance) {
  auto document = parseAnimated(
      R"(<rect id="r" width="4" height="16"><set attributeName="width" to="8" dur="2s"/></rect>)");
  document.setTime(1);
  const auto before = RendererTestUtils::renderToAsciiImage(document).generated;
  auto rect = document.querySelector("#r").value();
  EXPECT_THAT(rect.trySetPresentationAttribute("unknown-property", "12"), NoParseError());
  EXPECT_THAT(rect.trySetPresentationAttribute("fill", "this-is-not-a-valid-color").hasError(),
              testing::IsTrue());
  EXPECT_EQ(RendererTestUtils::renderToAsciiImage(document).generated, before);
}

TEST(RendererAnimation, AuthoredGeometryGettersPreserveBaseValuesAcrossAnimation) {
  auto document = parseAnimated(R"svg(
    <defs>
      <symbol id="symbol" x="1"><set attributeName="x" to="5" dur="2s"/></symbol>
    </defs>
    <polyline id="polyline" points="0,0 4,0">
      <set attributeName="points" to="0,0 8,0" dur="2s"/>
    </polyline>
    <polygon id="polygon" points="0,0 4,0 4,4">
      <set attributeName="points" to="0,0 8,0 8,8" dur="2s"/>
    </polygon>
    <use id="use" href="#rect" x="1"><set attributeName="x" to="5" dur="2s"/></use>
    <image id="image" width="1"><set attributeName="width" to="5" dur="2s"/></image>
    <foreignObject id="fo" height="1"><set attributeName="height" to="5" dur="2s"/></foreignObject>
    <svg id="svg" y="1"><set attributeName="y" to="5" dur="2s"/></svg>
    <path id="path" d="M0 0H4"><set attributeName="d" to="M0 0H8" dur="2s"/></path>
    <line id="line" x2="1"><set attributeName="x2" to="5" dur="2s"/></line>
    <rect id="rect" x="1" width="2" height="2"><set attributeName="x" to="5" dur="2s"/></rect>
  )svg");

  const auto symbol = document.querySelector("#symbol")->cast<SVGSymbolElement>();
  const auto polyline = document.querySelector("#polyline")->cast<SVGPolylineElement>();
  const auto polygon = document.querySelector("#polygon")->cast<SVGPolygonElement>();
  const auto use = document.querySelector("#use")->cast<SVGUseElement>();
  const auto image = document.querySelector("#image")->cast<SVGImageElement>();
  const auto foreignObject = document.querySelector("#fo")->cast<SVGForeignObjectElement>();
  const auto nestedSvg = document.querySelector("#svg")->cast<SVGSVGElement>();
  const auto path = document.querySelector("#path")->cast<SVGPathElement>();
  const auto line = document.querySelector("#line")->cast<SVGLineElement>();
  const auto rect = document.querySelector("#rect")->cast<SVGRectElement>();

  const auto expectAuthoredBaseValues = [&](std::string_view phase) {
    SCOPED_TRACE(phase);
    EXPECT_THAT(polyline.points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(4, 0)));
    EXPECT_THAT(polygon.points(),
                testing::ElementsAre(Vector2d(0, 0), Vector2d(4, 0), Vector2d(4, 4)));
    EXPECT_THAT(use.x(), LengthIs(1.0, Lengthd::Unit::None));
    EXPECT_THAT(image.width(), testing::Optional(LengthIs(1.0, Lengthd::Unit::None)));
    EXPECT_THAT(foreignObject.height(), testing::Optional(LengthIs(1.0, Lengthd::Unit::None)));
    EXPECT_THAT(nestedSvg.y(), LengthIs(1.0, Lengthd::Unit::None));
    EXPECT_THAT(symbol.x(), LengthIs(1.0, Lengthd::Unit::None));
    EXPECT_THAT(path.d(), testing::Eq(RcString("M0 0H4")));
    EXPECT_THAT(line.x2(), LengthIs(1.0, Lengthd::Unit::None));
    EXPECT_THAT(rect.x(), LengthIs(1.0, Lengthd::Unit::None));
  };

  const auto expectComputedValues = [&](std::string_view phase, double length, double endpoint) {
    SCOPED_TRACE(phase);
    EXPECT_THAT(polyline.computedPoints(),
                testing::ElementsAre(Vector2d(0, 0), Vector2d(endpoint, 0)));
    EXPECT_THAT(
        polygon.computedPoints(),
        testing::ElementsAre(Vector2d(0, 0), Vector2d(endpoint, 0), Vector2d(endpoint, endpoint)));
    EXPECT_THAT(use.computedX(), LengthIs(length, Lengthd::Unit::None));
    EXPECT_THAT(image.computedWidth(), testing::Optional(LengthIs(length, Lengthd::Unit::None)));
    EXPECT_THAT(foreignObject.computedHeight(),
                testing::Optional(LengthIs(length, Lengthd::Unit::None)));
    EXPECT_THAT(nestedSvg.computedY(), LengthIs(length, Lengthd::Unit::None));
    const std::optional<Path> spline = path.computedSpline();
    ASSERT_THAT(spline, testing::Ne(std::nullopt));
    EXPECT_THAT(spline->points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(endpoint, 0)));
    EXPECT_THAT(line.computedX2(), LengthIs(length, Lengthd::Unit::None));
    EXPECT_THAT(rect.computedX(), LengthIs(length, Lengthd::Unit::None));
  };

  expectAuthoredBaseValues("before first render");
  expectComputedValues("before first render", 1.0, 4.0);

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  document.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  expectAuthoredBaseValues("after render at t=1s");
  expectComputedValues("after render at t=1s", 5.0, 8.0);

  document.setTime(3.0);
  expectAuthoredBaseValues("after setTime(3) before next render");
  expectComputedValues("after setTime(3) before next render", 5.0, 8.0);

  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  expectAuthoredBaseValues("after render at t=3s");
  expectComputedValues("after render at t=3s", 1.0, 4.0);
}

TEST(RendererAnimation, SetSplineBasePreservesEmptyAuthoredPathDataDuringAnimation) {
  auto document = parseAnimated(R"svg(
    <path id="path" d="M0 0H2">
      <set attributeName="d" to="M0 0H8" dur="2s"/>
    </path>)svg");
  auto path = document.querySelector("#path")->cast<SVGPathElement>();
  path.setSpline(PathBuilder().moveTo({0, 0}).lineTo({4, 0}).build());

  EXPECT_THAT(path.d(), testing::Eq(RcString("")));
  ASSERT_THAT(path.computedSpline(), testing::Ne(std::nullopt));
  EXPECT_THAT(path.computedSpline()->points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(4, 0)));

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  document.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(path.d(), testing::Eq(RcString("")));
  ASSERT_THAT(path.computedSpline(), testing::Ne(std::nullopt));
  EXPECT_THAT(path.computedSpline()->points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0)));

  document.setTime(3.0);
  EXPECT_THAT(path.d(), testing::Eq(RcString("")));
  ASSERT_THAT(path.computedSpline(), testing::Ne(std::nullopt));
  EXPECT_THAT(path.computedSpline()->points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0)));

  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(path.d(), testing::Eq(RcString("")));
  ASSERT_THAT(path.computedSpline(), testing::Ne(std::nullopt));
  EXPECT_THAT(path.computedSpline()->points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(4, 0)));
}

TEST(RendererAnimation, AnimatedSizedGeometryRespectsImportantStylesAndTypedMutations) {
  auto normalStyle = parseAnimated(R"svg(
    <defs><rect id="r" width="4" height="16" fill="black"/></defs>
    <use id="u" href="#r" x="1" style="x: 3px">
      <set attributeName="x" to="8" dur="2s"/>
    </use>)svg");
  auto normalUse = normalStyle.querySelector("#u")->cast<SVGUseElement>();
  normalStyle.setTime(1.0);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(normalStyle).generated,
              testing::StartsWith("........@@@@...."));
  EXPECT_THAT(normalUse.x(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(normalUse.computedX(), LengthIs(8.0, Lengthd::Unit::None));

  normalUse.setX(Lengthd(12.0));
  EXPECT_THAT(normalUse.x(), LengthIs(12.0, Lengthd::Unit::None));
  EXPECT_THAT(normalUse.computedX(), LengthIs(12.0, Lengthd::Unit::None));
  normalStyle.setTime(3.0);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(normalStyle).generated,
              testing::StartsWith("............@@@@"));
  EXPECT_THAT(normalUse.x(), LengthIs(12.0, Lengthd::Unit::None));
  EXPECT_THAT(normalUse.computedX(), LengthIs(12.0, Lengthd::Unit::None));

  auto importantStyle = parseAnimated(R"svg(
    <defs><rect id="r" width="4" height="16" fill="black"/></defs>
    <use id="u" href="#r" x="1" style="x: 4px !important">
      <set attributeName="x" to="8" dur="2s"/>
    </use>)svg");
  const auto importantUse = importantStyle.querySelector("#u")->cast<SVGUseElement>();
  importantStyle.setTime(1.0);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(importantStyle).generated,
              testing::StartsWith("....@@@@........"));
  EXPECT_THAT(importantUse.x(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(importantUse.computedX(), LengthIs(4.0, Lengthd::Unit::Px));

  ParseWarningSink rootWarnings = ParseWarningSink::Disabled();
  auto rootAnimatedResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="10" style="font-size: 8px">
      <set attributeName="width" to="4em" dur="2s"/>
    </svg>)svg",
                                                        rootWarnings);
  ASSERT_THAT(rootAnimatedResult, NoParseError());
  SVGDocument rootAnimated = std::move(rootAnimatedResult).result();
  rootAnimated.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(rootAnimated, /*verbose=*/false, rootWarnings);
  EXPECT_THAT(rootAnimated.svgElement().width(),
              testing::Optional(LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_THAT(rootAnimated.svgElement().computedWidth(),
              testing::Optional(LengthIs(4.0, Lengthd::Unit::Em)));
  rootAnimated.registry()
      .remove<components::ComputedStyleComponent, components::ComputedSizedElementComponent>(
          rootAnimated.svgElement().entityHandle().entity());
  EXPECT_EQ(rootAnimated.canvasSize(), Vector2i(32, 10));
  EXPECT_THAT(rootAnimated.svgElement().width(),
              testing::Optional(LengthIs(20.0, Lengthd::Unit::None)));
}

TEST(RendererAnimation, AnimatedNestedSvgAndUseWidthIgnoreCssSizingIncludingImportant) {
  auto doc = parseAnimated(R"svg(
    <defs>
      <symbol id="sym" viewBox="0 0 4 4" preserveAspectRatio="none">
        <rect width="4" height="4" fill="black"/>
      </symbol>
    </defs>
    <svg id="nested" y="0" width="4" height="4" style="width: 16px !important">
      <animate attributeName="width" to="12" dur="2s"/>
      <rect width="100%" height="100%" fill="black"/>
    </svg>
    <use id="u" href="#sym" y="8" width="4" height="4" style="width: 16px !important">
      <set attributeName="width" to="10" dur="2s"/>
    </use>)svg");

  doc.setTime(1.0);
  const auto nested = doc.querySelector("#nested")->cast<SVGSVGElement>();
  const auto use = doc.querySelector("#u")->cast<SVGUseElement>();
  const AsciiImage rendered = RendererTestUtils::renderToAsciiImage(doc);
  EXPECT_THAT(nested.width(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(nested.computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(use.width(), testing::Optional(LengthIs(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(use.computedWidth(), testing::Optional(LengthIs(10.0, Lengthd::Unit::None)));

  const AsciiImage expected = RendererTestUtils::renderToAsciiImage(R"svg(
    <rect x="0" y="0" width="8" height="4" fill="black"/>
    <rect x="0" y="8" width="10" height="4" fill="black"/>)svg");
  EXPECT_THAT(rendered.generated, testing::Eq(expected.generated));

  ParseWarningSink rootWarnings = ParseWarningSink::Disabled();
  auto rootImportantResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="10"
         style="width: 40px !important">
      <set attributeName="width" to="12" dur="2s"/>
    </svg>)svg",
                                                         rootWarnings);
  ASSERT_THAT(rootImportantResult, NoParseError());
  SVGDocument rootImportant = std::move(rootImportantResult).result();
  rootImportant.setTime(1.0);
  RendererUtils::prepareDocumentForRendering(rootImportant, /*verbose=*/false, rootWarnings);
  EXPECT_THAT(rootImportant.svgElement().computedWidth(),
              testing::Optional(LengthIs(40.0, Lengthd::Unit::Px)));
  EXPECT_THAT(rootImportant.canvasSize(), Vector2Eq(40, 10));
}

TEST(RendererAnimationTests, SymbolCssTransformBaseWorksWhileFilterPrimitiveIgnoresCssSizing) {
  SVGDocument symbolDoc = instantiateSubtree(R"svg(
    <defs>
      <symbol id="sym" style="transform: matrix(1, 0, 0, 1, 4, 0)">
        <animateTransform attributeName="transform" type="translate" by="4 0" dur="2s"/>
      </symbol>
    </defs>)svg");
  symbolDoc.setTime(1.0);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(symbolDoc, /*verbose=*/false, warnings);
  const auto symbol = symbolDoc.querySelector("#sym");
  ASSERT_THAT(symbol, testing::Optional(testing::_));
  EXPECT_THAT(symbol->cast<SVGSymbolElement>().transform(),
              TransformEq(Transform2d::Translate({6.0, 0.0})));

  SVGDocument floodWithCss = instantiateSubtree(R"svg(
    <defs>
      <filter id="f" filterUnits="userSpaceOnUse" primitiveUnits="userSpaceOnUse"
              x="0" y="0" width="16" height="16">
        <feFlood flood-color="black" style="x: 8px !important; width: 4px !important">
          <animate attributeName="width" to="12" dur="2s"/>
        </feFlood>
      </filter>
    </defs>
    <rect width="16" height="16" filter="url(#f)"/>)svg");
  SVGDocument floodBaseline = instantiateSubtree(R"svg(
    <defs>
      <filter id="f" filterUnits="userSpaceOnUse" primitiveUnits="userSpaceOnUse"
              x="0" y="0" width="16" height="16">
        <feFlood flood-color="black">
          <animate attributeName="width" to="12" dur="2s"/>
        </feFlood>
      </filter>
    </defs>
    <rect width="16" height="16" filter="url(#f)"/>)svg");
  floodWithCss.setTime(1.0);
  floodBaseline.setTime(1.0);
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(floodWithCss).generated,
              testing::Eq(RendererTestUtils::renderToAsciiImage(floodBaseline).generated));
}

/// Interpolation starts from the XML `var()` value of an attribute that CSS may not set.
TEST(RendererAnimation, SizedElementAnimationBaseUsesXmlVariableAttributes) {
  auto doc = parseAnimated(R"svg(
    <g style="--w: 4">
      <svg id="nested" width="var(--w)" height="4">
        <animate attributeName="width" to="12" dur="2s"/>
      </svg>
      <use id="use" height="4">
        <animate attributeName="width" to="12" dur="2s"/>
      </use>
    </g>)svg");
  EXPECT_THAT(doc.querySelector("#use")->trySetPresentationAttribute("width", "var(--w)"),
              ParseResultIs(true));
  doc.setTime(1.0);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(doc, /*verbose=*/false, warnings);
  EXPECT_THAT(doc.querySelector("#nested")->cast<SVGSVGElement>().computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(doc.querySelector("#use")->cast<SVGUseElement>().computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
}

TEST(RendererAnimation, SymbolAnimationBaseUsesXmlVariableAttributes) {
  auto doc = parseAnimated(R"svg(
    <symbol id="symbol" height="4" style="--w: 4">
      <animate attributeName="x" to="12" dur="2s"/>
      <animate attributeName="width" to="12" dur="2s"/>
    </symbol>)svg");
  EXPECT_THAT(doc.querySelector("#symbol")->trySetPresentationAttribute("x", "var(--w)"),
              ParseResultIs(true));
  EXPECT_THAT(doc.querySelector("#symbol")->trySetPresentationAttribute("width", "var(--w)"),
              ParseResultIs(true));
  doc.setTime(1.0);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(doc, /*verbose=*/false, warnings);
  const EntityHandle symbol = doc.querySelector("#symbol")->entityHandle();
  const auto presented =
      components::PresentedSizedElementProperties(*symbol.registry(), symbol.entity());
  EXPECT_THAT(presented.x.get(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(presented.width.get(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
}

TEST(RendererAnimation, SizedElementAnimationBaseKeepsXmlVariableUnderIgnoredCss) {
  auto doc = parseAnimated(R"svg(
    <style>use { width: 16px !important }</style>
    <g style="--w: 4">
      <svg id="nested" width="var(--w)" height="4" style="width: 16px !important">
        <animate attributeName="width" to="12" dur="2s"/>
      </svg>
      <use id="use" height="4">
        <animate attributeName="width" to="12" dur="2s"/>
      </use>
    </g>)svg");
  EXPECT_THAT(doc.querySelector("#use")->trySetPresentationAttribute("width", "var(--w)"),
              ParseResultIs(true));
  doc.setTime(1.0);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(doc, /*verbose=*/false, warnings);
  EXPECT_THAT(doc.querySelector("#nested")->cast<SVGSVGElement>().computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(doc.querySelector("#use")->cast<SVGUseElement>().computedWidth(),
              testing::Optional(LengthIs(testing::DoubleNear(8.0, 1e-12), Lengthd::Unit::None)));
}

}  // namespace donner::svg
