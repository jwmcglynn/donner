#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <utility>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

/// @file
/// Text-position regressions follow https://svgwg.org/svg2-draft/text.html#TSpanAttributes.

namespace donner::svg {
namespace {

SVGDocument ParseTextPosition(std::string_view source) {
  return instantiateSubtree(source, parser::SVGParser::Options(), Vector2i(160, 48));
}

void CompareTextPosition(SVGDocument& document, std::string_view expectedSource,
                         const std::string& checkpoint) {
  const std::string source(document.source());
  auto expected = ParseTextPosition(expectedSource);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                       RenderDocumentWithActiveBackend(expected), checkpoint,
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_EQ(document.source(), source);
}

TEST(RendererAnimationTextPosition, LocalListAnimationRetainsAncestorFallback) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  struct Case {
    const char* name;
    const char* parent;
    const char* before;
    const char* content;
    const char* after;
    const char* attribute;
    const char* to;
    const char* midpoint;
    const char* start;
  };
  const Case cases[] = {
      {"preceding-character", "dx='0 4'", "A", "B", "", "dx", "8", "4", "0"},
      {"two-dx-values", "dx='0 4 8'", "A", "BC", "", "dx", "8 12", "4 6", "0 0"},
      {"two-dy-values", "dy='0 2 4'", "A", "BC", "", "dy", "6 8", "3 4", "0 0"},
      {"nested-anchor", "dx='0 4 8'", "A<a>B", "C", "</a>", "dx", "12", "6", "0"},
      {"multibyte-character", "dx='0 4'", "&#xE9;", "H", "", "dx", "8", "4", "0"},
      {"collapsed-whitespace", "dx='0 2 4'", "A   ", "B", "", "dx", "8", "4", "0"},
      {"split-owner", "dx='0 2 4 6'", "A", "B<a>C</a>D", "", "dx", "6 8 10", "3 4 5", "0 0 0"},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.name);
    const std::string prefix =
        std::string("<text y='24' font-size='12' ") + item.parent + ">" + item.before;
    const std::string suffix =
        std::string(">") + item.content + "</tspan>" + item.after + "</text>";
    auto document = ParseTextPosition(prefix + "<tspan id='target'" + suffix +
                                      "<animate href='#target' attributeName='" + item.attribute +
                                      "' to='" + item.to + "' dur='2s'/>");
    for (const double time : {0.0, 1.0, 3.0, 1.0}) {
      SCOPED_TRACE(time);
      document.setTime(time);
      const char* value = time == 0 ? item.start : item.midpoint;
      const std::string sampled =
          time <= 1 ? std::string(" ") + item.attribute + "='" + value + "'" : "";
      CompareTextPosition(document, prefix + "<tspan" + sampled + suffix,
                          std::string("inherited-text-") + item.name + "-" + std::to_string(time));
    }
  }
}

TEST(RendererAnimationTextPosition, AnimatedAndFallbackLengthsUseTheirDeclaringFonts) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = ParseTextPosition(
      "<text y='24' font-size='20' dx='0 1em 2em'>A<tspan id='target' font-size='40'>BC</tspan>"
      "</text><animate href='#target' attributeName='dx' to='1em' dur='2s'/>");
  document.setTime(1.0);
  CompareTextPosition(
      document,
      "<text y='24' font-size='20' dx='0 20px 40px'>A<tspan font-size='40' dx='20px'>BC</tspan>"
      "</text>",
      "animated-local-and-parent-fallback-fonts");
}

TEST(RendererAnimationTextPosition, PxTextLengthDoesNotMakeAnimatedLhUseCheapMetrics) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = ParseTextPosition(
      "<text id='target' y='24' font-size='20' style='line-height:40px' textLength='10px' "
      "dx='0'>A</text><animate href='#target' attributeName='dx' to='1lh' dur='2s'/>");
  document.setTime(1.0);
  CompareTextPosition(
      document,
      "<text y='24' font-size='20' style='line-height:40px' textLength='10px' dx='20px'>A</text>",
      "animated-lh-with-px-text-length");
}

TEST(RendererAnimationTextPosition, LocalRotationListRepeatsItsLastSampleAcrossDescendants) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = ParseTextPosition(
      "<text y='24' font-size='12'>A<tspan id='target' rotate='10 30'>B<a>C</a>D</tspan></text>"
      "<animate href='#target' attributeName='rotate' to='50 90' dur='2s'/>");
  for (const double time : {1.0, 3.0, 1.0}) {
    document.setTime(time);
    const std::string angles = time == 1 ? "30 60" : "10 30";
    CompareTextPosition(
        document,
        "<text y='24' font-size='12'>A<tspan rotate='" + angles + "'>B<a>C</a>D</tspan></text>",
        "text-local-rotation-list-" + std::to_string(time));
  }
}

TEST(RendererAnimationTextPosition, UnanimatedLongOwnerDoesNotSuppressShortDescendantAnimation) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const std::string prefix =
      "<text y='12' font-size='10'><tspan>" + std::string(80, 'A') + "</tspan>";
  auto document = ParseTextPosition(prefix +
                                    "<tspan id='target' x='0' y='40' dx='4'>B</tspan></text>"
                                    "<animate href='#target' attributeName='dx' to='8' dur='2s'/>");
  document.setTime(1);
  CompareTextPosition(document, prefix + "<tspan x='0' y='40' dx='6'>B</tspan></text>",
                      "text-short-animation-in-long-owner");
}

TEST(RendererAnimationTextPosition, RotationReplacesLowerValuesWhenAdditionIsRequested) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = ParseTextPosition(
      "<text y='24' font-size='12' rotate='0 30'>A<tspan id='target'>B</tspan></text>"
      "<animate href='#target' attributeName='rotate' from='40' to='60' dur='2s'/>"
      "<animate href='#target' attributeName='rotate' from='10' to='20' additive='sum' dur='2s'/>");
  for (const auto& [time, angle] :
       {std::pair{0.0, 10}, std::pair{1.0, 15}, std::pair{3.0, 30}, std::pair{1.0, 15}}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    CompareTextPosition(document,
                        "<text y='24' font-size='12'>A<tspan rotate='" + std::to_string(angle) +
                            "'>B</tspan></text>",
                        "text-rotation-replacement-" + std::to_string(time));
  }
}

TEST(RendererAnimationTextPosition, ParentListEditsAffectFallbackAfterAnimationRemoval) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = ParseTextPosition(
      "<text id='root' y='24' font-size='12' dx='0 4'>A<tspan id='target'>B</tspan></text>"
      "<animate id='animation' href='#target' attributeName='dx' to='12' dur='2s'/>");
  document.setTime(1);
  CompareTextPosition(document, "<text y='24' font-size='12'>A<tspan dx='6'>B</tspan></text>",
                      "text-list-before-edit");
  auto root = document.querySelector("#root");
  ASSERT_TRUE(root.has_value());
  root->setAttribute("dx", "0 8");
  document.setTime(1);
  CompareTextPosition(document, "<text y='24' font-size='12'>A<tspan dx='6'>B</tspan></text>",
                      "text-list-after-edit");
  auto animation = document.querySelector("#animation");
  ASSERT_TRUE(animation.has_value());
  ASSERT_TRUE(document.removeElement(*animation).applied);
  CompareTextPosition(document, "<text y='24' font-size='12'>A<tspan dx='8'>B</tspan></text>",
                      "text-list-after-removal");
}

TEST(RendererAnimationTextPosition, EmptyBasePaddingUsesEachLayerOperandArity) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = ParseTextPosition(
      "<text id='target' y='24' font-size='12'>AB</text>"
      "<animate href='#target' attributeName='dx' to='8' dur='2s'/>"
      "<animate href='#target' attributeName='dx' to='10 20' dur='4s'/>");
  for (const auto& [time, value] : {std::pair{0.5, 2}, std::pair{1.5, 6}, std::pair{0.5, 2}}) {
    document.setTime(time);
    CompareTextPosition(document,
                        "<text y='24' font-size='12' dx='" + std::to_string(value) + "'>AB</text>",
                        "text-stack-list-arity-" + std::to_string(time));
  }
}

TEST(RendererAnimationTextPosition, ToTakesPrecedenceOverAnInvalidByOperand) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = ParseTextPosition(
      "<text id='target' y='24' font-size='12' dx='2'>AB</text>"
      "<animate href='#target' attributeName='dx' from='2' to='6' by='invalid' dur='2s'/>");
  document.setTime(1);
  CompareTextPosition(document, "<text y='24' font-size='12' dx='4'>AB</text>",
                      "text-to-ignores-by");
}

TEST(RendererAnimationTextPosition, LocalRelativeListsUseEachTextInstanceFont) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = ParseTextPosition(
      "<defs><text id='label' y='24' dx='0 7em'>A<tspan id='target' "
      "dx='1em'>B</tspan></text></defs>"
      "<animate href='#target' attributeName='dx' to='20px' dur='2s'/>"
      "<use href='#label' font-size='8'/><use href='#label' x='60' font-size='16'/>");
  for (const double time : {1.0, 3.0, 1.0}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    const std::string first = time == 1 ? "14" : "8";
    const std::string second = time == 1 ? "18" : "16";
    CompareTextPosition(document,
                        "<text y='24' font-size='8'>A<tspan dx='" + first +
                            "'>B</tspan></text><g transform='translate(60)'>"
                            "<text y='24' font-size='16'>A<tspan dx='" +
                            second + "'>B</tspan></text></g>",
                        "text-instance-relative-list-" + std::to_string(time));
  }
}

}  // namespace
}  // namespace donner::svg
