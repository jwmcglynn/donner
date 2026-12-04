#include "donner/editor/SessionSvgRecording.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/text/TextTier.h"

namespace donner::editor {
namespace {

using Time = SessionSvgRecording::Time;
using testing::HasSubstr;
using testing::Not;

const auto kRedSvg = std::make_shared<const std::string>(
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="24"><path d="M0 0H32V24H0Z" fill="red"/></svg>)");
const auto kBlueSvg = std::make_shared<const std::string>(
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="24"><path d="M0 0H32V24H0Z" fill="blue"/></svg>)");

SessionSvgRecording::Sample Sample(const Box2d& region,
                                   std::shared_ptr<const std::string> artwork = kRedSvg) {
  return {.region = region, .artworkScreenRect = region, .artwork = std::move(artwork)};
}

TEST(SessionSvgRecordingTest, CropsToVisibleDocumentAndInitialRegion) {
  const ViewportState viewport{
      .paneOrigin = Vector2d(30, 40),
      .paneSize = Vector2d(180, 100),
      .documentViewBox = Box2d::FromXYWH(10, 25, 75, 50),
      .zoom = 2.0,
      .panDocPoint = Vector2d(10, 25),
      .panScreenPoint = Vector2d(20, 70),
  };
  const Box2d visible = SessionSvgRecording::CaptureRegion(viewport, std::nullopt);
  EXPECT_EQ(visible, Box2d::FromXYWH(30, 70, 140, 70));
  const Box2d initial = Box2d::FromXYWH(50, 60, 100, 40);
  EXPECT_EQ(SessionSvgRecording::CaptureRegion(viewport, initial),
            Box2d::FromXYWH(50, 70, 100, 30));
  EXPECT_TRUE(
      SessionSvgRecording::CaptureRegion(viewport, Box2d::FromXYWH(0, 0, 20, 20)).isEmpty());
}

TEST(SessionSvgRecordingTest, WritesVectorArtworkControlsPointerAndMeasuredTiming) {
  SessionSvgRecording recording;
  const Box2d region = Box2d::FromXYWH(20, 30, 100, 60);
  EXPECT_TRUE(recording.appendFrame(Time(47), {}));
  EXPECT_TRUE(recording.toSvg(Time(47)).empty());
  ASSERT_TRUE(recording.appendFrame(Time(100), Sample(region)));
  auto overlay = Sample(region);
  overlay.pointer = SessionSvgRecording::Pointer{Vector2d(40, 55), Vector2d(5, 4), "cursor-test"};
  overlay.controls = "<rect id=\"control\" width=\"4\" height=\"4\"/>";
  ASSERT_TRUE(recording.appendFrame(Time(200), overlay));
  ASSERT_TRUE(recording.appendFrame(Time(230), overlay));
  const Box2d narrower = Box2d::FromXYWH(30, 35, 80, 50);
  ASSERT_TRUE(recording.appendFrame(Time(350), Sample(narrower, kBlueSvg)));
  const std::string svg = recording.toSvg(Time(600));
  EXPECT_THAT(svg, HasSubstr("viewBox=\"0 0 100 60\""));
  EXPECT_THAT(svg, HasSubstr("dur=\"500ms\" repeatCount=\"indefinite\""));
  EXPECT_THAT(svg, HasSubstr("keyTimes=\"0;0.200000000000;0.500000000000\""));
  EXPECT_THAT(svg, HasSubstr("id=\"artwork0\""));
  EXPECT_THAT(svg, Not(HasSubstr("id=\"artwork1\"")));
  EXPECT_THAT(svg, Not(HasSubstr("id=\"artwork2\"")));
  EXPECT_THAT(svg, Not(HasSubstr("<image")));
  EXPECT_THAT(svg, Not(HasSubstr("data:image/png")));
  EXPECT_THAT(svg, HasSubstr("href=\"#cursor-test\""));
  EXPECT_THAT(svg, HasSubstr("attributeName=\"fill\""));
  EXPECT_THAT(svg, HasSubstr("<rect id=\"control\""));
  EXPECT_THAT(svg, HasSubstr("attributeName=\"width\""));
}

TEST(SessionSvgRecordingTest, DonnerPlaysVectorFramesAndRestartsTheLoop) {
  SessionSvgRecording recording;
  const Box2d region = Box2d::FromXYWH(20, 30, 32, 24);
  ASSERT_TRUE(recording.appendFrame(Time(0), Sample(region)));
  ASSERT_TRUE(recording.appendFrame(Time(100), {}));
  ASSERT_TRUE(recording.appendFrame(Time(250), Sample(region, kBlueSvg)));
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto result = svg::parser::SVGParser::ParseSVG(recording.toSvg(Time(500)), warnings);
  ASSERT_FALSE(result.hasError());
  svg::SVGDocument document = std::move(result).result();
  const auto draw = [&](double time) {
    document.setTime(time);
    svg::Renderer renderer;
    renderer.draw(document);
    return renderer.takeSnapshot();
  };
  EXPECT_THAT(svg::test::PixelAt(draw(0.05), 16, 12), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.15), 16, 12), svg::test::Rgba(0, 0, 0, 0));
  EXPECT_THAT(svg::test::PixelAt(draw(0.35), 16, 12), svg::test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.55), 16, 12), svg::test::Rgba(255, 0, 0, 255));
}

TEST(SessionSvgRecordingTest, EditsAnimateOneInlineShape) {
  SessionSvgRecording recording;
  const Box2d bounds = Box2d::FromXYWH(0, 0, 64, 32);
  const auto artwork = [](int offset, int width) {
    return std::make_shared<const std::string>(std::format(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 32"><path id="item" transform="translate({} 0)" d="M0 0H{}V16H0Z" fill="red"/></svg>)svg",
        offset, width));
  };
  ASSERT_TRUE(recording.appendFrame(Time(0), Sample(bounds, artwork(0, 8))));
  ASSERT_TRUE(recording.appendFrame(Time(200), Sample(bounds, artwork(24, 16))));
  const std::string output = recording.toSvg(Time(400));
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    std::ofstream(std::filesystem::path(dir) / "animated-path.svg") << output;
  }
  EXPECT_THAT(output, Not(HasSubstr("<image")));
  EXPECT_THAT(output, Not(HasSubstr("data:image")));
  EXPECT_THAT(output, HasSubstr("<animateTransform"));
  EXPECT_THAT(output, HasSubstr("attributeName=\"d\""));
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  ASSERT_NE(output.find("<path "), std::string::npos);
  EXPECT_EQ(output.find("<path "), output.rfind("<path "));
  const auto draw = [&](double time) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };
  EXPECT_THAT(svg::test::PixelAt(draw(0.1), 4, 6), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.3), 36, 6), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.3), 4, 6), svg::test::Rgba(0, 0, 0, 0));
}

TEST(SessionSvgRecordingTest, ViewportClipUsesOwnTransformAfterTransformedSibling) {
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="60" viewBox="0 0 100 60">
      <rect width="1" height="1" transform="translate(63 0)"/>
      <svg x="10" y="5" width="40" height="20" overflow="hidden">
        <rect width="90" height="40" fill="red"/></svg></svg>)svg",
      warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  doc.setCanvasSize(200, 120);
  svg::Renderer renderer;
  renderer.draw(doc);
  auto bitmap = renderer.takeSnapshot();
  EXPECT_THAT(svg::test::PixelAt(bitmap, 30, 20), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(bitmap, 110, 20), svg::test::Rgba(0, 0, 0, 0));
  EXPECT_THAT(svg::test::PixelAt(bitmap, 155, 20), svg::test::Rgba(0, 0, 0, 0));
}

TEST(SessionSvgRecordingTest, TimedInsertionAndRemovalShareOriginalArtwork) {
  const auto bounds = Box2d::FromXYWH(0, 0, 32, 24);
  const auto source = [](bool added) {
    std::string artwork =
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 24"><path id="logo" fill="blue" d="M0 0H8V8H0Z"/>)";
    if (added) {
      artwork += R"(<g id="label"><path fill="red" d="M12 0H24V12H12Z"/></g>)";
    }
    return std::make_shared<const std::string>(artwork + "</svg>");
  };
  SessionSvgRecording recording;
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(recording.appendFrame(Time(i * 100), Sample(bounds, source(i == 1))));
  }
  const auto output = recording.toSvg(Time(300));
  EXPECT_THAT(output, Not(HasSubstr("artwork1")));
  EXPECT_THAT(output, Not(HasSubstr("artwork2")));
  EXPECT_THAT(output, HasSubstr("artwork0-logo"));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  for (double time : {0.22, 0.12, 0.02, 0.42}) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    const auto bitmap = renderer.takeSnapshot();
    EXPECT_THAT(svg::test::PixelAt(bitmap, 3, 3), svg::test::Rgba(0, 0, 255, 255));
    if (time == 0.12 || time == 0.42) {
      EXPECT_THAT(svg::test::PixelAt(bitmap, 15, 5), svg::test::Rgba(255, 0, 0, 255));
    } else {
      EXPECT_THAT(svg::test::PixelAt(bitmap, 15, 5), svg::test::Rgba(0, 0, 0, 0));
    }
  }
}

TEST(SessionSvgRecordingTest, RemovingExplicitPaintRestoresInheritedPaint) {
  const auto bounds = Box2d::FromXYWH(0, 0, 12, 12);
  SessionSvgRecording recording;
  for (int i = 0; i < 3; ++i) {
    const auto art = std::make_shared<const std::string>(std::format(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 12 12"><g fill="red"><rect width="12" height="12"{}/></g></svg>)",
        i == 1 ? R"( fill="blue")" : ""));
    ASSERT_TRUE(recording.appendFrame(Time(i * 100), Sample(bounds, art)));
  }
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(recording.toSvg(Time(300)), warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  for (const double time : {0.25, 0.15, 0.05}) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    const bool blue = time == 0.15;
    EXPECT_THAT(svg::test::PixelAt(renderer.takeSnapshot(), 6, 6),
                svg::test::Rgba(blue ? 0 : 255, 0, blue ? 255 : 0, 255));
  }
}

TEST(SessionSvgRecordingTest, ConstantInlinePaintKeepsPrecedenceWhileGeometryAnimates) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 32, 16);
  SessionSvgRecording recording;
  for (int i = 0; i < 2; ++i) {
    const auto art = std::make_shared<const std::string>(std::format(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 16"><style>rect {{ fill:blue }}</style><rect x="{}" width="8" height="8" style=" --custom :  7 ; fill : red !important ; stroke:none"/></svg>)",
        i * 16));
    ASSERT_TRUE(recording.appendFrame(Time(i * 100), Sample(bounds, art)));
  }
  auto warnings = ParseWarningSink::Disabled();
  const std::string output = recording.toSvg(Time(200));
  EXPECT_THAT(output, HasSubstr("style=\" --custom :  7 ; fill : red !important ; stroke:none\""));
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  const auto draw = [&](double time) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };
  EXPECT_THAT(svg::test::PixelAt(draw(0.05), 4, 4), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.15), 20, 4), svg::test::Rgba(255, 0, 0, 255));
}

TEST(SessionSvgRecordingTest, AttributeSelectorChangeUsesSeparateScenes) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 32, 16);
  SessionSvgRecording recording;
  for (const int x : {0, 20}) {
    const auto art = std::make_shared<const std::string>(std::format(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 16"><style>rect {{ fill:blue }} rect[x="0"] {{ fill:red }}</style><rect x="{}" width="8" height="8"/></svg>)",
        x));
    ASSERT_TRUE(recording.appendFrame(Time(x == 0 ? 0 : 100), Sample(bounds, art)));
  }
  const std::string output = recording.toSvg(Time(200));
  EXPECT_THAT(output, HasSubstr("display=\"inline\" height=\"8\" width=\"8\" x=\"0\""));
  EXPECT_THAT(output, HasSubstr("display=\"none\" height=\"8\" width=\"8\" x=\"20\""));
  EXPECT_THAT(output, Not(HasSubstr("attributeName=\"x\"")));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  const auto draw = [&](double time) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };
  EXPECT_THAT(svg::test::PixelAt(draw(0.05), 4, 4), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.15), 24, 4), svg::test::Rgba(0, 0, 255, 255));
}

TEST(SessionSvgRecordingTest, StylesheetOverrideKeepsPresentationAttributeEditsDiscrete) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 16, 16);
  SessionSvgRecording recording;
  for (const std::string_view fill : {"blue", "green"}) {
    const auto art = std::make_shared<const std::string>(std::format(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"><style>rect {{ fill:red }}</style><rect width="16" height="16" fill="{}"/></svg>)",
        fill));
    ASSERT_TRUE(recording.appendFrame(Time(fill == "blue" ? 0 : 100), Sample(bounds, art)));
  }
  const std::string output = recording.toSvg(Time(200));
  EXPECT_THAT(output, HasSubstr("id=\"artwork1\""));
  EXPECT_THAT(output, Not(HasSubstr("attributeName=\"fill\"")));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  for (const double time : {0.05, 0.15}) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    EXPECT_THAT(svg::test::PixelAt(renderer.takeSnapshot(), 8, 8), svg::test::Rgba(255, 0, 0, 255));
  }
}

TEST(SessionSvgRecordingTest, ImportantDisplayKeepsStructuralEditsDiscrete) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 16, 16);
  for (const std::string_view declaration : {"display:inline!important", "all:initial!important"}) {
    SCOPED_TRACE(declaration);
    SessionSvgRecording recording;
    for (const bool present : {false, true}) {
      const auto art = std::make_shared<const std::string>(std::format(
          R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"><style>rect {{ {}; fill:red }}</style>{}</svg>)",
          declaration, present ? "<rect width=\"16\" height=\"16\"/>" : ""));
      ASSERT_TRUE(recording.appendFrame(Time(present ? 100 : 0), Sample(bounds, art)));
    }
    const std::string output = recording.toSvg(Time(200));
    EXPECT_THAT(output, HasSubstr("id=\"artwork1\""));
    auto warnings = ParseWarningSink::Disabled();
    auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
    ASSERT_FALSE(parsed.hasError());
    auto doc = std::move(parsed).result();
    for (const auto [time, alpha] : {std::pair(0.05, 0), std::pair(0.15, 255)}) {
      doc.setTime(time);
      svg::Renderer renderer;
      renderer.draw(doc);
      EXPECT_THAT(svg::test::PixelAt(renderer.takeSnapshot(), 8, 8),
                  svg::test::Rgba(alpha, 0, 0, alpha));
    }
  }
}

TEST(SessionSvgRecordingTest, NamespacedIdAndHrefSelectorsObserveOriginalValues) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 32, 16);
  const auto art = std::make_shared<const std::string>(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
         viewBox="0 0 32 16">
      <style>@namespace xlink url(http://www.w3.org/1999/xlink);
        [id="item"][id^="it"][id$="tem"][id*="te"] { fill:red }
        [id|="item"] { fill:blue!important }
        [*|href="#item"] { opacity:.5 }
        [|href="#item"] { display:inline }
        [xlink|href="#other"][xlink|href^="#ot"][xlink|href$="her"] { visibility:visible }
        [fill="url(#grad)"] { stroke:blue }
      </style>
      <defs><linearGradient id="grad"><stop stop-color="red"/></linearGradient>
        <rect id="item" width="8" height="8" fill="url(#grad)"/>
        <rect id="other" width="8" height="8" fill="red"/></defs>
      <use x="0" y="0" href="#item" xlink:href="#other"/>
      <use x="12" y="0" href="#item" xlink:href="#other"/>
    </svg>)svg");
  SessionSvgRecording recording;
  ASSERT_TRUE(recording.appendFrame(Time(0), Sample(bounds, art)));
  const std::string output = recording.toSvg(Time(100));
  EXPECT_THAT(output, HasSubstr("data-donner-recording-original-attribute-"));
  EXPECT_THAT(output, HasSubstr("=\"item\""));
  EXPECT_THAT(output, HasSubstr("=\"#item\""));
  EXPECT_THAT(output, HasSubstr("=\"#other\""));
  EXPECT_THAT(output, HasSubstr("=\"url(#grad)\""));
  EXPECT_THAT(output, HasSubstr("*|data-donner-recording-original-attribute-"));
  EXPECT_THAT(output, HasSubstr("[|data-donner-recording-original-attribute-"));
  EXPECT_THAT(output, HasSubstr("|=\"item\""));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  svg::Renderer renderer;
  renderer.draw(parsed.result());
  const auto bitmap = renderer.takeSnapshot();
  EXPECT_THAT(svg::test::PixelAt(bitmap, 4, 4), svg::test::Rgba(0, 0, 255, 128));
  EXPECT_THAT(svg::test::PixelAt(bitmap, 16, 4), svg::test::Rgba(0, 0, 255, 128));
}

TEST(SessionSvgRecordingTest, SelectorObservableBaseAttributeSurvivesInlineOverride) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 16, 16);
  const auto art = std::make_shared<const std::string>(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"><style>rect[x="0"] { fill:red!important }</style><rect x="0" width="8" height="8" style="x:5px"/><rect y="8" width="8" height="8" style="x:5px"/></svg>)");
  SessionSvgRecording recording;
  ASSERT_TRUE(recording.appendFrame(Time(0), Sample(bounds, art)));
  const std::string output = recording.toSvg(Time(100));
  EXPECT_THAT(output, HasSubstr("height=\"8\" style=\"x:5px\" width=\"8\" x=\"0\""));
  EXPECT_THAT(output, HasSubstr("<rect height=\"8\" style=\"x:5px\" width=\"8\" y=\"8\"/>"));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  svg::Renderer renderer;
  renderer.draw(doc);
  EXPECT_THAT(svg::test::PixelAt(renderer.takeSnapshot(), 6, 4), svg::test::Rgba(255, 0, 0, 255));
}

TEST(SessionSvgRecordingTest, UnitBearingInlineTransformUsesSeparateScenes) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 32, 16);
  SessionSvgRecording recording;
  for (const int x : {0, 16}) {
    const auto art = std::make_shared<const std::string>(std::format(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 16"><rect width="8" height="8" fill="red" style="transform:translate({}px, 0px)"/></svg>)svg",
        x));
    ASSERT_TRUE(recording.appendFrame(Time(x == 0 ? 0 : 100), Sample(bounds, art)));
  }
  const std::string output = recording.toSvg(Time(200));
  EXPECT_THAT(output, HasSubstr("id=\"artwork1\""));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  const auto draw = [&](double time) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };
  EXPECT_THAT(svg::test::PixelAt(draw(0.05), 4, 4), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.15), 20, 4), svg::test::Rgba(255, 0, 0, 255));
}

TEST(SessionSvgRecordingTest, InsertionAndUnitTransformEditUseSeparateScenes) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 32, 16);
  const auto source = [](bool inserted) {
    return std::make_shared<const std::string>(std::format(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 16"><g>{}<rect id="old" width="8" height="8" fill="red" style="transform:translate({}px, 0px)"/></g></svg>)svg",
        inserted ? R"(<rect id="new" y="8" width="8" height="8" fill="blue"/>)" : "",
        inserted ? 16 : 0));
  };
  SessionSvgRecording recording;
  ASSERT_TRUE(recording.appendFrame(Time(0), Sample(bounds, source(false))));
  ASSERT_TRUE(recording.appendFrame(Time(100), Sample(bounds, source(true))));
  const std::string output = recording.toSvg(Time(200));
  EXPECT_THAT(output, HasSubstr("id=\"artwork1\""));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  const auto draw = [&](double time) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };
  EXPECT_THAT(svg::test::PixelAt(draw(0.05), 4, 4), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.15), 20, 4), svg::test::Rgba(255, 0, 0, 255));
}

TEST(SessionSvgRecordingTest, ImportantInlineAnimationConflictUsesSeparateScenes) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 16, 16);
  SessionSvgRecording recording;
  const std::array samples{std::pair{"red", true}, std::pair{"blue", false},
                           std::pair{"blue", true}};
  for (std::size_t i = 0; i < samples.size(); ++i) {
    const auto& [fill, important] = samples[i];
    const auto art = std::make_shared<const std::string>(std::format(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"><style>rect {{ fill:green!important }}</style><rect width="16" height="16" style="fill:{}{}"/></svg>)",
        fill, important ? "!important" : ""));
    ASSERT_TRUE(recording.appendFrame(Time(i * 100), Sample(bounds, art)));
  }
  const std::string output = recording.toSvg(Time(300));
  EXPECT_THAT(output, HasSubstr("id=\"artwork1\""));
  EXPECT_THAT(output, HasSubstr("id=\"artwork2\""));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  const auto draw = [&](double time) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };
  EXPECT_THAT(svg::test::PixelAt(draw(0.05), 8, 8), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.15), 8, 8), svg::test::Rgba(0, 128, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.25), 8, 8), svg::test::Rgba(0, 0, 255, 255));
}

TEST(SessionSvgRecordingTest, StructuralSelectorInsertionUsesSeparateScenes) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 32, 16);
  const auto source = [](bool inserted) {
    return std::make_shared<const std::string>(std::format(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 16"><style>g > rect<![CDATA[:first-child]]> {{ fill:red }} rect {{ fill:blue }}</style><g>{}<rect id="old" x="16" width="8" height="8"/></g></svg>)",
        inserted ? R"(<rect id="new" width="8" height="8"/>)" : ""));
  };
  SessionSvgRecording recording;
  ASSERT_TRUE(recording.appendFrame(Time(0), Sample(bounds, source(false))));
  ASSERT_TRUE(recording.appendFrame(Time(100), Sample(bounds, source(true))));
  const std::string output = recording.toSvg(Time(200));
  EXPECT_THAT(output, HasSubstr("id=\"artwork1\""));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  const auto draw = [&](double time) {
    doc.setTime(time);
    svg::Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };
  EXPECT_THAT(svg::test::PixelAt(draw(0.05), 20, 4), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.15), 4, 4), svg::test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(svg::test::PixelAt(draw(0.15), 20, 4), svg::test::Rgba(0, 0, 255, 255));
}

TEST(SessionSvgRecordingTest, TransformTracksPreserveLastChildAndAnonymousTargets) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 32, 16);
  for (const bool named : {true, false}) {
    SCOPED_TRACE(named);
    SessionSvgRecording recording;
    for (const int x : {0, 16}) {
      const auto art = std::make_shared<const std::string>(std::format(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 16"><style>g > rect:last-child {{fill:red}} rect {{fill:blue}}</style><g {} transform="translate({} 0)"><rect width="8" height="8"/></g></svg>)svg",
          named ? R"(id="moving")" : "", x));
      ASSERT_TRUE(recording.appendFrame(Time(x == 0 ? 0 : 100), Sample(bounds, art)));
    }
    const auto output = recording.toSvg(Time(200));
    if (named) {
      EXPECT_THAT(output, HasSubstr("href=\"#artwork0-moving\""));
      EXPECT_THAT(output, Not(HasSubstr("id=\"artwork1\"")));
    }
    auto warnings = ParseWarningSink::Disabled();
    auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
    ASSERT_FALSE(parsed.hasError());
    auto doc = std::move(parsed).result();
    for (const auto& [time, x] : {std::pair(0.05, 4), std::pair(0.15, 20)}) {
      doc.setTime(time);
      svg::Renderer renderer;
      renderer.draw(doc);
      EXPECT_THAT(svg::test::PixelAt(renderer.takeSnapshot(), x, 4),
                  svg::test::Rgba(255, 0, 0, 255));
    }
  }
}

TEST(SessionSvgRecordingTest, AuthoredPathSelectorsExcludeGeneratedGlyphs) {
  if (!svg::IsTextBuiltIn()) {
    GTEST_SKIP() << "Text rendering is disabled";
  }
  const Box2d bounds = Box2d::FromXYWH(0, 0, 128, 64);
  const auto renderCapture = [&](std::string_view selector) {
    auto warnings = ParseWarningSink::Disabled();
    auto parsed = svg::parser::SVGParser::ParseSVG(
        std::format(
            R"(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="64"><style>path::before {{color:green}} {} /*keep*/ {{fill:blue!important}}</style><path id="authored" data-donner-recording-glyph="authored" d="M0 0h8v8h-8z"/><text id="label" x="12" y="48" font-size="40" fill="red">SVG</text></svg>)",
            selector),
        warnings);
    auto document = std::move(parsed).result();
    const auto access = document.writeAccess();
    const auto art = SerializeSessionArtwork(document, bounds, {}, nullptr);
    EXPECT_THAT(art, HasSubstr("path::before {color:green}"));
    SessionSvgRecording recording;
    EXPECT_TRUE(
        recording.appendFrame(Time(0), Sample(bounds, std::make_shared<const std::string>(art))));
    auto captured = svg::parser::SVGParser::ParseSVG(recording.toSvg(Time(200)), warnings);
    EXPECT_TRUE(captured.result().querySelector("#artwork0-label path"));
    svg::Renderer renderer;
    renderer.draw(captured.result());
    return renderer.takeSnapshot();
  };
  const auto expected = renderCapture("#authored");
  EXPECT_THAT(svg::test::PixelAt(expected, 4, 4), svg::test::Rgba(0, 0, 255, 255));
  tests::CompareBitmapToBitmap(renderCapture("path"), expected, "recorded_glyph_selector",
                               tests::PixelmatchIdentityParams());
}

TEST(SessionSvgRecordingTest, OutlinedTextKeepsItsOwnSelectorMatchesAndClipping) {
  if (!svg::IsTextBuiltIn()) {
    GTEST_SKIP() << "Text rendering is disabled";
  }
  const Box2d bounds = Box2d::FromXYWH(0, 0, 128, 64);
  const auto capture = [&](std::string_view rules, std::string_view attributes) {
    auto warnings = ParseWarningSink::Disabled();
    auto parsed = svg::parser::SVGParser::ParseSVG(
        std::format(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="64">
          <style>{}</style>
          <defs><clipPath id="half"><rect width="30" height="64"/></clipPath></defs>
          <g id="ordinary"><rect width="8" height="8"/></g>
          <text class="clipped" x="12" y="42" font-size="40" fill="red" {}>SVG</text>
          <text x="60" y="62" font-size="18" fill="red">ink</text>
        </svg>)svg",
            rules, attributes),
        warnings);
    auto document = std::move(parsed).result();
    const auto access = document.writeAccess();
    auto art =
        std::make_shared<const std::string>(SerializeSessionArtwork(document, bounds, {}, nullptr));
    SessionSvgRecording recording;
    EXPECT_TRUE(recording.appendFrame(Time(0), Sample(bounds, art)));
    auto output = svg::parser::SVGParser::ParseSVG(recording.toSvg(Time(100)), warnings);
    svg::Renderer renderer;
    renderer.draw(output.result());
    return renderer.takeSnapshot();
  };
  const auto expected = capture("#ordinary { fill:blue }", R"svg(clip-path="url(#half)")svg");
  EXPECT_THAT(svg::test::PixelAt(expected, 4, 4), svg::test::Rgba(0, 0, 255, 255));
  tests::CompareBitmapToBitmap(capture("g { fill:blue }", R"svg(clip-path="url(#half)")svg"),
                               expected, "recorded_outline_group_paint",
                               tests::PixelmatchIdentityParams());
  // The class rule comes last but has lower specificity than the text-and-class selector.
  tests::CompareBitmapToBitmap(capture("#ordinary { fill:blue } text.clipped { "
                                       "clip-path:url(#half) } .clipped { clip-path:none }",
                                       ""),
                               expected, "recorded_text_selector_clipping",
                               tests::PixelmatchIdentityParams());
}

TEST(SessionSvgRecordingTest, RootSelectorTargetsEmbeddedArtworkRoot) {
  const Box2d bounds = Box2d::FromXYWH(0, 0, 16, 16);
  const auto art = std::make_shared<const std::string>(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16" data-donner-recording-root="authored"><style><![CDATA[:root]]> { fill:red }</style><rect width="16" height="16"/></svg>)");
  SessionSvgRecording recording;
  ASSERT_TRUE(recording.appendFrame(Time(0), Sample(bounds, art)));
  const std::string output = recording.toSvg(Time(100));
  EXPECT_THAT(output, HasSubstr("data-donner-recording-root=\"authored\""));
  EXPECT_THAT(output, HasSubstr("data-donner-recording-root-2=\"1\""));
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto doc = std::move(parsed).result();
  doc.setTime(0.05);
  svg::Renderer renderer;
  renderer.draw(doc);
  EXPECT_THAT(svg::test::PixelAt(renderer.takeSnapshot(), 8, 8), svg::test::Rgba(255, 0, 0, 255));
}

TEST(SessionSvgRecordingTest, LateGeometryIsEmittedOnceAcrossPriorEdits) {
  const auto bounds = Box2d::FromXYWH(0, 0, 40, 40);
  SessionSvgRecording recording;
  std::string path = "M0 0";
  for (int i = 0; i < 16384; ++i) {
    path += "L2 3";
  }
  for (int i = 0; i <= 128; ++i) {
    const auto art = std::make_shared<const std::string>(std::format(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 40"><circle cx="{}" cy="8" r="2"/>{}</svg>)",
        i, i == 128 ? std::format(R"(<path d="{}"/>)", path) : ""));
    ASSERT_TRUE(recording.appendFrame(Time(i * 10), Sample(bounds, art)));
  }
  const auto output = recording.toSvg(Time(1300));
  EXPECT_THAT(output, Not(HasSubstr("artwork1")));
  ASSERT_NE(output.find(path), std::string::npos);
  EXPECT_EQ(output.find(path), output.rfind(path));
}

TEST(SessionSvgRecordingTest, RetainsAnAuthoredImage) {
  const std::string href = "data:image/png;base64,AA==";
  const std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 8 8\"><image href=\"" + href +
      "\"/></svg>";
  const auto output = MakeSessionSvgAsset("asset", source);
  EXPECT_THAT(output, HasSubstr("<image"));
  EXPECT_THAT(output, HasSubstr(href));
  EXPECT_EQ(output.find("<image"), output.rfind("<image"));
}

TEST(SessionSvgRecordingTest, SerializesPresentedPoseWithoutChangingTheAuthoredSvg) {
  const auto source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 24">
      <style>#shape { fill: url(#paint); }</style>
      <defs><linearGradient id="paint"><stop stop-color="red"/></linearGradient></defs>
      <text x="0" y="22">Before<tspan fill="blue">typed</tspan>After</text>
      <g transform="translate(4 0)">
        <path id="shape" d="M0 0H8V8H0Z">
          <animate attributeName="opacity" to="0" dur="2s"/>
        </path>
      </g>
    </svg>)svg";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto result = svg::parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(result.hasError());
  svg::SVGDocument document = std::move(result).result();
  const auto access = document.writeAccess();
  const auto element = document.querySelector("#shape");
  ASSERT_TRUE(element);
  const PresentationPose pose{.entity = element->entity(),
                              .documentFromElement = Transform2d::Translate(Vector2d(18, 4))};
  const Box2d bounds = Box2d::FromXYWH(0, 0, 32, 24);
  const std::string capture =
      SerializeSessionArtwork(document, bounds, std::span(&pose, 1), nullptr);
  EXPECT_THAT(capture, HasSubstr("matrix(1,0,0,1,14,4)"));
  EXPECT_THAT(capture, HasSubstr("url(#paint)"));
  const auto glyphs =
      document.querySelector("text")->cast<svg::SVGTextElement>().convertToOutlineGlyphs();
  if (svg::IsTextBuiltIn()) {
    ASSERT_FALSE(glyphs.empty());
    EXPECT_THAT(capture, Not(HasSubstr("<text ")));
    for (const auto& glyph : glyphs) {
      if (!glyph.path.empty()) {
        EXPECT_THAT(capture, HasSubstr(glyph.path.toSVGPathData().str()));
      }
    }
  }
  EXPECT_THAT(capture, Not(HasSubstr("<animate ")));
  EXPECT_EQ(document.source(), source);

  auto exported = svg::parser::SVGParser::ParseSVG(capture, warnings);
  ASSERT_FALSE(exported.hasError());
  svg::Renderer renderer;
  renderer.draw(exported.result());
  const auto bitmap = renderer.takeSnapshot();
  EXPECT_THAT(svg::test::PixelAt(bitmap, 6, 5), svg::test::Rgba(0, 0, 0, 0));
  EXPECT_THAT(svg::test::PixelAt(bitmap, 20, 5), svg::test::Rgba(255, 0, 0, 255));
}

TEST(SessionSvgRecordingTest, RecordedSvgLabelUsesLiveInkBounds) {
  if (!svg::IsTextBuiltIn()) {
    GTEST_SKIP() << "Text rendering is disabled";
  }
  constexpr auto source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 260 120"><style>text { transform:translate(4px,3px) }</style><rect width="260" height="120" fill="#0e111d"/><text id="label" x="21" y="89" font-size="72" fill="#ffcc00">SVG</text></svg>)";
  auto warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto document = std::move(parsed).result();
  auto access = document.writeAccess();
  auto text = document.querySelector("#label")->cast<svg::SVGTextElement>();
  const Box2d expected = text.elementFromWorld().transformBox(text.inkBoundingBox());
  ASSERT_FALSE(expected.isEmpty());
  const Box2d bounds = Box2d::FromXYWH(0, 0, 260, 120);
  SessionSvgRecording recording;
  auto art =
      std::make_shared<const std::string>(SerializeSessionArtwork(document, bounds, {}, nullptr));
  const std::array<svg::SVGElement, 1> selection{text};
  auto chrome = OverlayRenderer::captureChromeSnapshot(selection, {}, Transform2d(), {}, {}, {},
                                                       SelectionChromeDetail::CombinedBoundsOnly);
  ASSERT_EQ(chrome.aabbsDoc.size(), 1u);
  auto sample = Sample(bounds, art);
  sample.chrome = OverlayRenderer::serializeChrome(chrome);
  ASSERT_TRUE(recording.appendFrame(Time(0), std::move(sample)));
  const auto output = recording.toSvg(Time(500));
  EXPECT_THAT(output, Not(HasSubstr("<image")));
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    std::ofstream(std::filesystem::path(dir) / "svg-label-selection.svg") << output;
  }
  auto captured = svg::parser::SVGParser::ParseSVG(output, warnings);
  ASSERT_FALSE(captured.hasError());
  auto group = captured.result().querySelector("#artwork0-label");
  ASSERT_TRUE(group);
  std::optional<Box2d> ink;
  for (auto child = group->firstChild(); child; child = child->nextSibling()) {
    const auto bounds = child->cast<svg::SVGGeometryElement>().worldBounds();
    ASSERT_TRUE(bounds);
    ink = ink ? Box2d::Union(*ink, *bounds) : *bounds;
  }
  ASSERT_TRUE(ink);
  EXPECT_TRUE(chrome.aabbsDoc.front().contains(ink->topLeft));
  EXPECT_TRUE(chrome.aabbsDoc.front().contains(ink->bottomRight));
  EXPECT_NEAR(ink->topLeft.x, expected.topLeft.x, 0.05);
  EXPECT_NEAR(ink->topLeft.y, expected.topLeft.y, 0.05);
  EXPECT_NEAR(ink->bottomRight.x, expected.bottomRight.x, 0.05);
  EXPECT_NEAR(ink->bottomRight.y, expected.bottomRight.y, 0.05);
}

TEST(SessionSvgRecordingTest, ReusesArtworkPreparationAcrossDragSamples) {
  std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400"><text id="label" x="16" y="32">SVG</text>)";
  for (int i = 0; i < 200; ++i) {
    source += std::format(R"(<rect x="{}" y="50" width="1" height="1"/>)", i);
  }
  source += "</svg>";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(parsed.hasError());
  auto document = std::move(parsed).result();
  auto access = document.writeAccess();
  auto element = document.querySelector("#label");
  ASSERT_TRUE(element);
  const auto bounds = Box2d::FromXYWH(0, 0, 400, 400);
  SessionArtworkCapture cached;
  std::vector<std::string> expected;
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 40; ++i) {
    const PresentationPose pose{element->entity(), Transform2d::Translate(Vector2d(i, 0))};
    expected.push_back(SerializeSessionArtwork(document, bounds, std::span(&pose, 1), nullptr));
  }
  const auto cold = std::chrono::steady_clock::now();
  for (int i = 0; i < 40; ++i) {
    const PresentationPose pose{element->entity(), Transform2d::Translate(Vector2d(i, 0))};
    ASSERT_EQ(cached.capture(document, bounds, std::span(&pose, 1), nullptr, 0), expected[i]);
  }
  const auto done = std::chrono::steady_clock::now();
  RecordProperty("fresh_preparation_us",
                 std::chrono::duration_cast<std::chrono::microseconds>(cold - start).count());
  RecordProperty("reused_preparation_us",
                 std::chrono::duration_cast<std::chrono::microseconds>(done - cold).count());
}

}  // namespace
}  // namespace donner::editor
