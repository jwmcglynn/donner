/// @file
/// Referenced content inside an element whose `font-size` is in `ex` or `ch`. In a build with text,
/// such a font size makes the first frame compute its styles twice, before and after the fonts are
/// loaded. Each case compares a document that uses a reference with one that has the same content
/// in place.
///
/// The tests are built twice, with and without a font that the renderer can load. Without one,
/// `1ex` and `1ch` are `0.5em` in every pass.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "donner/base/PackagedResource.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererOptions.h"
#include "donner/svg/text/TextTier.h"

namespace donner::svg {
namespace {

#ifdef DONNER_TEST_HAS_FONT
constexpr bool kHasFont = true;
#else
constexpr bool kHasFont = false;

/// Makes the packaged font unavailable. In a build with text it is part of the renderer, so every
/// test can load it.
class NoFontEnvironment : public testing::Environment {
public:
  void SetUp() override {
    ASSERT_TRUE(SetPackagedResourceSession(std::make_shared<PackagedResourceSession>(
        [](const PackagedResource&) { return ResourceBytes(); })));
  }
};

[[maybe_unused]] const testing::Environment* const kNoFontEnvironment =
    testing::AddGlobalTestEnvironment(new NoFontEnvironment);
#endif

SVGDocument Parse(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError()) << parsed.error();
  return std::move(parsed.result());
}

RendererBitmap Draw(SVGDocument& document, RendererThreading threading) {
  Renderer renderer(RendererOptions{.threading = threading});
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// A document with \p content in an `<svg>` whose size depends on its font size, \p fontSize.
std::string Document(std::string_view fontSize, std::string_view content) {
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"64\" height=\"64\"><svg font-size=\"" +
         std::string(fontSize) + "\" width=\"2em\" height=\"2em\">" + std::string(content) +
         "</svg></svg>";
}

/// Content with a reference, and the same content in place. The views refer to string literals.
struct Content {
  std::string_view name;       ///< Test name, a string literal.
  std::string_view reference;  ///< Markup with a reference, a string literal.
  std::string_view inPlace;    ///< Markup that draws the same without it, a string literal.

  friend std::ostream& operator<<(std::ostream& os, const Content& content) {
    return os << content.name;
  }
};

using Parameters = std::tuple<Content, std::string_view, RendererThreading>;

class FontRelativeFontSizeUseTest : public testing::TestWithParam<Parameters> {
protected:
  static const Content& TestContent() { return std::get<Content>(GetParam()); }
  static std::string_view FontSize() { return std::get<std::string_view>(GetParam()); }
  static RendererThreading Threading() { return std::get<RendererThreading>(GetParam()); }

  /// Names the images of a failed comparison, a different name for each case.
  static std::string Label(std::string_view draw) {
    return "font_relative_font_size_" + std::string(TestContent().name) + "_" +
           std::string(FontSize()) +
           (Threading() == RendererThreading::Serial ? "_serial_" : "_scheduled_") +
           std::string(draw);
  }
};

TEST_P(FontRelativeFontSizeUseTest, DrawsLikeTheContentInPlace) {
  SVGDocument document = Parse(Document(FontSize(), TestContent().reference));
  SVGDocument expected = Parse(Document(FontSize(), TestContent().inPlace));
  const RendererBitmap expectedBitmap = Draw(expected, Threading());
  editor::tests::CompareBitmapToBitmap(Draw(document, Threading()), expectedBitmap,
                                       Label("first_draw"),
                                       editor::tests::PixelmatchIdentityParams());

  document.svgElement().setAttribute("class", "a");
  editor::tests::CompareBitmapToBitmap(Draw(document, Threading()), expectedBitmap,
                                       Label("second_draw"),
                                       editor::tests::PixelmatchIdentityParams());
}

int EntityCount(SVGDocument& document) {
  int count = 0;
  for (auto [entity] : document.registry().storage<Entity>().each()) {
    std::ignore = entity;
    ++count;
  }
  return count;
}

/// A font size in `em` computes its styles once, so it shows how many entities one tree needs.
TEST_P(FontRelativeFontSizeUseTest, CreatesOneTree) {
  SVGDocument document = Parse(Document(FontSize(), TestContent().reference));
  SVGDocument expected = Parse(Document("2em", TestContent().reference));
  std::ignore = Draw(document, Threading());
  std::ignore = Draw(expected, Threading());
  EXPECT_THAT(EntityCount(document), testing::Eq(EntityCount(expected)));
}

TEST(FontRelativeFontSizeAnimationTest, ReferenceIsRestoredAfterTheAnimation) {
  constexpr std::string_view kDefs =
      R"svg(<defs><rect id="a" width="1em" height="1em"/><rect id="b" width="0.5em" height="0.5em"/></defs>)svg";
  SVGDocument document = Parse(Document(
      "2ex", std::string(kDefs) +
                 R"svg(<use href="#a"><set attributeName="href" to="#b" dur="1s"/></use>)svg"));
  SVGDocument expected = Parse(Document("2ex", std::string(kDefs) + R"svg(<use href="#a"/>)svg"));
  std::ignore = Draw(document, RendererThreading::Serial);
  document.setTime(2.0);
  editor::tests::CompareBitmapToBitmap(
      Draw(document, RendererThreading::Serial), Draw(expected, RendererThreading::Serial),
      "font_relative_font_size_restored_reference", editor::tests::PixelmatchIdentityParams());
}

/// Shows that a draw finds the font, or finds none, as this build of the tests says. The x-height
/// of the packaged font is 0.517em. A build without text does not use it.
TEST(FontRelativeFontSizeFontTest, MeasuresTheFontIfThereIsOne) {
  SVGDocument document = Parse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><rect font-size="100" width="1ex" height="9"/></svg>)svg");
  SVGDocument expected = Parse(
      kHasFont && IsTextBuiltIn()
          ? R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><rect width="51.7" height="9"/></svg>)svg"
          : R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><rect width="50" height="9"/></svg>)svg");
  editor::tests::CompareBitmapToBitmap(
      Draw(document, RendererThreading::Serial), Draw(expected, RendererThreading::Serial),
      "font_relative_font_size_measures_the_font", editor::tests::PixelmatchIdentityParams());
}

std::string TestName(const testing::TestParamInfo<Parameters>& info) {
  return std::string(std::get<Content>(info.param).name) + "_" +
         std::string(std::get<std::string_view>(info.param)) +
         (std::get<RendererThreading>(info.param) == RendererThreading::Serial ? "_Serial"
                                                                               : "_Scheduled");
}

INSTANTIATE_TEST_SUITE_P(
    References, FontRelativeFontSizeUseTest,
    testing::Combine(
        testing::Values(
            Content{
                "Symbol",
                R"svg(<symbol id="s"><rect width="50%" height="50%"/></symbol><use href="#s" width="80%" height="80%"/>)svg",
                R"svg(<rect width="40%" height="40%"/>)svg"},
            Content{
                "TransparentSymbol",
                R"svg(<symbol id="s"><rect width="50%" height="50%" fill="red" fill-opacity="0.5"/></symbol><use href="#s" width="80%" height="80%"/>)svg",
                R"svg(<rect width="40%" height="40%" fill="red" fill-opacity="0.5"/>)svg"},
            Content{
                "NestedUse",
                R"svg(<defs><rect id="r" width="1em" height="1em" fill-opacity="0.5"/><use id="u" href="#r" x="1"/></defs><use href="#u" x="2"/>)svg",
                R"svg(<rect x="3" width="1em" height="1em" fill-opacity="0.5"/>)svg"},
            Content{
                "UseInMask",
                R"svg(<defs><rect id="r" width="1em" height="1em" fill="white" fill-opacity="0.5"/></defs><mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64"><use href="#r"/></mask><rect width="64" height="64" mask="url(#m)"/>)svg",
                R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64"><rect width="1em" height="1em" fill="white" fill-opacity="0.5"/></mask><rect width="64" height="64" mask="url(#m)"/>)svg"},
            Content{
                "UseInPattern",
                R"svg(<defs><rect id="r" width="0.5em" height="0.5em" fill-opacity="0.5"/></defs><pattern id="p" patternUnits="userSpaceOnUse" width="12" height="12"><use href="#r"/></pattern><rect width="64" height="64" fill="url(#p)"/>)svg",
                R"svg(<pattern id="p" patternUnits="userSpaceOnUse" width="12" height="12"><rect width="0.5em" height="0.5em" fill-opacity="0.5"/></pattern><rect width="64" height="64" fill="url(#p)"/>)svg"},
            Content{
                "PatternTemplate",
                R"svg(<pattern id="t" patternUnits="userSpaceOnUse" width="12" height="12"><rect width="0.5em" height="0.5em" fill-opacity="0.5"/></pattern><pattern id="p" href="#t"/><rect width="64" height="64" fill="url(#p)"/>)svg",
                R"svg(<pattern id="p" patternUnits="userSpaceOnUse" width="12" height="12"><rect width="0.5em" height="0.5em" fill-opacity="0.5"/></pattern><rect width="64" height="64" fill="url(#p)"/>)svg"},
            Content{
                "GradientTemplate",
                R"svg(<linearGradient id="t"><stop stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient><linearGradient id="g" href="#t"/><rect width="1em" height="1em" fill="url(#g)"/>)svg",
                R"svg(<linearGradient id="g"><stop stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient><rect width="1em" height="1em" fill="url(#g)"/>)svg"},
            Content{
                "AnimatedUse",
                R"svg(<defs><rect id="r" width="1em" height="1em" fill-opacity="0.5"/></defs><use href="#r"><set attributeName="fill" to="blue"/></use>)svg",
                R"svg(<rect width="1em" height="1em" fill="blue" fill-opacity="0.5"/>)svg"},
            Content{
                "AnimatedReference",
                R"svg(<defs><rect id="a" width="1em" height="1em"/><rect id="b" width="0.5em" height="0.5em" fill-opacity="0.5"/></defs><use href="#a"><set attributeName="href" to="#b"/></use>)svg",
                R"svg(<rect width="0.5em" height="0.5em" fill-opacity="0.5"/>)svg"},
            Content{
                "AdditiveAnimation",
                R"svg(<rect x="4" y="4" width="1em" height="1em" stroke="red" stroke-width="1"><animate attributeName="stroke-width" by="2" begin="-2s" dur="1s" fill="freeze"/></rect>)svg",
                R"svg(<rect x="4" y="4" width="1em" height="1em" stroke="red" stroke-width="3"/>)svg"}),
        testing::Values(std::string_view("2ex"), std::string_view("2ch")),
        testing::Values(RendererThreading::Scheduled, RendererThreading::Serial)),
    TestName);

}  // namespace
}  // namespace donner::svg
