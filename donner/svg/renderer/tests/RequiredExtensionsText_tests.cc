/// @file
/// `requiredExtensions` on a text span follows the extensions the host declares with
/// `SVGDocument::setSupportedExtensions`, including when the declaration changes between renders.

#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVG.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;

/// Parses a 64x64 document with one line of text whose content is \p spans. A parse error fails
/// the test and returns no document.
std::optional<SVGDocument> ParseText(std::string_view spans) {
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='64'>"
      "<text x='4' y='44' font-size='32'>" +
      std::string(spans) + "</text></svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Parse error: " << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

/// The rendered frame of a text line made of \p spans, or an empty bitmap after a parse error.
RendererBitmap RenderText(std::string_view spans) {
  std::optional<SVGDocument> document = ParseText(spans);
  if (!document) {
    return {};
  }
  Renderer renderer;
  renderer.draw(*document);
  return renderer.takeSnapshot();
}

TEST(RequiredExtensionsTextTests, SpanFollowsDeclarationAcrossRenders) {
  const RendererBitmap withoutSpan = RenderText("A");
  const RendererBitmap withSpan = RenderText("A<tspan>B</tspan>");
  // Premise: the span paints pixels of its own, so the oracles differ.
  EXPECT_NONFATAL_FAILURE(CompareBitmapToBitmap(withSpan, withoutSpan, "span_premise",
                                                PixelmatchIdentityParams()),
                          "pixels differ");

  std::optional<SVGDocument> document = ParseText(
      "A<tspan requiredExtensions='" + std::string(kRenderTargetExtension) + "'>B</tspan>");
  ASSERT_THAT(document, testing::Ne(std::nullopt));
  Renderer renderer;
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), withoutSpan, "span_undeclared",
                        PixelmatchIdentityParams());

  document->setSupportedExtensions({RcString(kRenderTargetExtension)});
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), withSpan, "span_declared",
                        PixelmatchIdentityParams());

  document->setSupportedExtensions({});
  renderer.draw(*document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), withoutSpan, "span_cleared",
                        PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::svg
