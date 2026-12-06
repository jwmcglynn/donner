/// @file
/// `requiredExtensions` evaluates against the extensions the host declares with
/// `SVGDocument::setSupportedExtensions`, both for `<switch>` children and for ordinary elements.
/// Each case renders a document and compares it with one that states the expected result directly.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVG.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;

constexpr std::string_view kOther = "https://example.test/other";

/// Parses a 16x16 document around \p body. A parse error fails the test and returns no document.
std::optional<SVGDocument> Parse(std::string_view body) {
  const std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" +
                             std::string(body) + "</svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Parse error: " << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

/// The rendered frame of \p body after declaring \p extensions, or an empty bitmap after a parse
/// error.
RendererBitmap Render(std::string_view body, std::vector<RcString> extensions = {}) {
  std::optional<SVGDocument> document = Parse(body);
  if (!document) {
    return {};
  }
  document->setSupportedExtensions(std::move(extensions));
  Renderer renderer;
  renderer.draw(*document);
  return renderer.takeSnapshot();
}

/// A switch whose first child requires \p required, with a green fallback.
std::string SwitchRequiring(std::string_view required) {
  return "<switch><g requiredExtensions='" + std::string(required) +
         "'><rect width='16' height='16' fill='#2050d0'/></g>"
         "<rect width='16' height='16' fill='#20c040'/></switch>";
}

constexpr std::string_view kBlue = "<rect width='16' height='16' fill='#2050d0'/>";
constexpr std::string_view kGreen = "<rect width='16' height='16' fill='#20c040'/>";

TEST(RequiredExtensionsTests, SwitchFallsBackWithoutDeclaration) {
  CompareBitmapToBitmap(Render(SwitchRequiring(kRenderTargetExtension)), Render(kGreen),
                        "required_extensions_undeclared", PixelmatchIdentityParams());
}

TEST(RequiredExtensionsTests, SwitchSelectsDeclaredExtension) {
  CompareBitmapToBitmap(
      Render(SwitchRequiring(kRenderTargetExtension), {RcString(kRenderTargetExtension)}),
      Render(kBlue), "required_extensions_declared", PixelmatchIdentityParams());
}

TEST(RequiredExtensionsTests, SwitchNeedsEveryTokenDeclared) {
  const std::string both = std::string(kRenderTargetExtension) + "\n\t" + std::string(kOther);
  CompareBitmapToBitmap(Render(SwitchRequiring(both), {RcString(kRenderTargetExtension)}),
                        Render(kGreen), "required_extensions_one_missing",
                        PixelmatchIdentityParams());
  CompareBitmapToBitmap(
      Render(SwitchRequiring(both), {RcString(kOther), RcString(kRenderTargetExtension)}),
      Render(kBlue), "required_extensions_all_declared", PixelmatchIdentityParams());
}

TEST(RequiredExtensionsTests, OrdinaryElementRendersOnlyWhenDeclared) {
  const std::string rect = std::string(kGreen) +
                           "<rect x='4' y='4' width='8' height='8' fill='#2050d0' "
                           "requiredExtensions='" +
                           std::string(kRenderTargetExtension) + "'/>";
  CompareBitmapToBitmap(Render(rect), Render(kGreen), "required_extensions_element_hidden",
                        PixelmatchIdentityParams());
  CompareBitmapToBitmap(
      Render(rect, {RcString(kRenderTargetExtension)}),
      Render(std::string(kGreen) + "<rect x='4' y='4' width='8' height='8' fill='#2050d0'/>"),
      "required_extensions_element_shown", PixelmatchIdentityParams());
}

TEST(RequiredExtensionsTests, EmptyAndWhitespaceRequiredExtensionsEvaluateToFalse) {
  constexpr std::array<std::pair<std::string_view, std::string_view>, 3> kBlankCases = {{
      {"", "empty"},
      {" ", "space"},
      {"\t\n\r ", "whitespace"},
  }};
  for (const auto& [blank, label] : kBlankCases) {
    SCOPED_TRACE(label);
    const std::string suffix = "_" + std::string(label);
    // Inside <switch>, an empty or whitespace-only requiredExtensions child is skipped in favor
    // of the fallback, even when the host has declared extensions.
    CompareBitmapToBitmap(Render(SwitchRequiring(blank)), Render(kGreen),
                          "required_extensions_switch_blank" + suffix, PixelmatchIdentityParams());
    CompareBitmapToBitmap(Render(SwitchRequiring(blank), {RcString(kRenderTargetExtension)}),
                          Render(kGreen), "required_extensions_switch_blank_declared" + suffix,
                          PixelmatchIdentityParams());

    // On a direct shape, an empty or whitespace-only requiredExtensions hides the shape.
    const std::string rect = std::string(kGreen) +
                             "<rect x='4' y='4' width='8' height='8' fill='#2050d0' "
                             "requiredExtensions='" +
                             std::string(blank) + "'/>";
    CompareBitmapToBitmap(Render(rect), Render(kGreen), "required_extensions_shape_blank" + suffix,
                          PixelmatchIdentityParams());
    CompareBitmapToBitmap(Render(rect, {RcString(kRenderTargetExtension)}), Render(kGreen),
                          "required_extensions_shape_blank_declared" + suffix,
                          PixelmatchIdentityParams());
  }

  // An absent requiredExtensions attribute still evaluates to true on <switch> and direct shapes,
  // including when another conditional-processing attribute is present and after removing an empty
  // requiredExtensions attribute.
  const RendererBitmap kGreenWithBlueBox =
      Render(std::string(kGreen) + "<rect x='4' y='4' width='8' height='8' fill='#2050d0'/>");
  CompareBitmapToBitmap(
      Render("<switch><rect width='16' height='16' fill='#2050d0' systemLanguage='en'/>"
             "<rect width='16' height='16' fill='#20c040'/></switch>"),
      Render(kBlue), "required_extensions_switch_absent", PixelmatchIdentityParams());
  CompareBitmapToBitmap(
      Render(std::string(kGreen) +
             "<rect x='4' y='4' width='8' height='8' fill='#2050d0' systemLanguage='en'/>"),
      kGreenWithBlueBox, "required_extensions_shape_absent_with_system_language",
      PixelmatchIdentityParams());

  std::optional<SVGDocument> document =
      Parse(std::string(kGreen) +
            "<rect id='shape' x='4' y='4' width='8' height='8' fill='#2050d0' "
            "requiredExtensions=''/>");
  ASSERT_THAT(document, testing::Ne(std::nullopt));
  Renderer renderer;
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Render(kGreen),
                        "required_extensions_shape_before_remove", PixelmatchIdentityParams());

  std::optional<SVGElement> shape = document->querySelector("#shape");
  ASSERT_THAT(shape, testing::Ne(std::nullopt));
  shape->removeAttribute("requiredExtensions");
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), kGreenWithBlueBox,
                        "required_extensions_shape_after_remove", PixelmatchIdentityParams());
}

TEST(RequiredExtensionsTests, ChangingDeclarationChangesNextRenderAndKeepsTheTree) {
  std::optional<SVGDocument> document = Parse(SwitchRequiring(kRenderTargetExtension));
  ASSERT_THAT(document, testing::Ne(std::nullopt));
  const std::optional<SVGElement> group = document->querySelector("g");
  ASSERT_THAT(group, testing::Ne(std::nullopt));
  const Entity groupEntity = group->entityHandle().entity();
  const RcString source(document->source());

  Renderer renderer;
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Render(kGreen), "required_extensions_before",
                        PixelmatchIdentityParams());

  document->setSupportedExtensions({RcString(kRenderTargetExtension)});
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Render(kBlue), "required_extensions_after",
                        PixelmatchIdentityParams());

  document->setSupportedExtensions({});
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), Render(kGreen), "required_extensions_cleared",
                        PixelmatchIdentityParams());

  // The element keeps its entity and the source is unchanged. The invalidation comparison in
  // SVGDocument_tests shows the change takes the same render-tree rebuild as a language change.
  const std::optional<SVGElement> groupAfter = document->querySelector("g");
  ASSERT_THAT(groupAfter, testing::Ne(std::nullopt));
  EXPECT_THAT(groupAfter->entityHandle().entity(), testing::Eq(groupEntity));
  EXPECT_THAT(document->source(), testing::Eq(std::string_view(source)));
}

}  // namespace
}  // namespace donner::svg
