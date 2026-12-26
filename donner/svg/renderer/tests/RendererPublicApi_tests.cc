#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <latch>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <source_location>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGTextContentElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGTextPathElement.h"
#include "donner/svg/SVGUnknownElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/SubDocumentCache.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/graph/RecursionGuard.h"
#include "donner/svg/renderer/PixelFormatUtils.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererTinySkia.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/tests/MockRendererInterface.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"
#include "donner/svg/resources/UrlLoader.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

namespace donner::svg {
namespace {

using test::PixelAt;

using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Gt;
using ::testing::Lt;

SVGDocument ParseDocument(std::string_view svgSource) {
  ParseWarningSink warningSink;
  ParseResult<SVGDocument> maybeDocument = parser::SVGParser::ParseSVG(svgSource, warningSink);
  EXPECT_FALSE(maybeDocument.hasError());
  return std::move(maybeDocument.result());
}

SVGDocument ParseDocumentWithExperimental(std::string_view svgSource) {
  ParseWarningSink warningSink;
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  ParseResult<SVGDocument> maybeDocument =
      parser::SVGParser::ParseSVG(svgSource, warningSink, options);
  EXPECT_FALSE(maybeDocument.hasError());
  return std::move(maybeDocument.result());
}

struct SnapshotLayout {
  std::size_t tightRowBytes = 0;
  std::size_t minRequiredBytes = 0;
};

std::optional<SnapshotLayout> ValidateSnapshotLayout(const RendererBitmap& snapshot) {
  if (snapshot.dimensions.x < 0 || snapshot.dimensions.y < 0) {
    ADD_FAILURE() << "NormalizeSnapshot: negative bitmap dimensions " << snapshot.dimensions.x
                  << "x" << snapshot.dimensions.y;
    return std::nullopt;
  }
  if (snapshot.dimensions.x == 0 || snapshot.dimensions.y == 0) {
    return SnapshotLayout{0, 0};
  }

  const std::size_t width = static_cast<std::size_t>(snapshot.dimensions.x);
  const std::size_t height = static_cast<std::size_t>(snapshot.dimensions.y);
  if (width > std::numeric_limits<std::size_t>::max() / 4u) {
    ADD_FAILURE() << "NormalizeSnapshot: width " << snapshot.dimensions.x
                  << " overflows tight row byte size";
    return std::nullopt;
  }
  const std::size_t tightRowBytes = width * 4u;
  if (snapshot.rowBytes < tightRowBytes) {
    ADD_FAILURE() << "NormalizeSnapshot: rowBytes " << snapshot.rowBytes
                  << " is smaller than tight row width " << tightRowBytes << " for "
                  << snapshot.dimensions.x << "x" << snapshot.dimensions.y << " bitmap";
    return std::nullopt;
  }

  const std::size_t lastRowIndex = height - 1u;
  if (lastRowIndex >
      (std::numeric_limits<std::size_t>::max() - tightRowBytes) / snapshot.rowBytes) {
    ADD_FAILURE() << "NormalizeSnapshot: dimensions " << snapshot.dimensions.x << "x"
                  << snapshot.dimensions.y << " with rowBytes=" << snapshot.rowBytes
                  << " overflow byte size";
    return std::nullopt;
  }
  const std::size_t minRequiredBytes = lastRowIndex * snapshot.rowBytes + tightRowBytes;
  if (snapshot.pixels.size() < minRequiredBytes) {
    ADD_FAILURE() << "NormalizeSnapshot: pixel buffer has " << snapshot.pixels.size()
                  << " bytes, expected at least " << minRequiredBytes << " bytes for "
                  << snapshot.dimensions.x << "x" << snapshot.dimensions.y
                  << " bitmap with rowBytes=" << snapshot.rowBytes;
    return std::nullopt;
  }

  return SnapshotLayout{tightRowBytes, minRequiredBytes};
}

RendererBitmap NormalizeSnapshot(RendererBitmap snapshot) {
  const std::optional<SnapshotLayout> layout = ValidateSnapshotLayout(snapshot);
  if (!layout.has_value()) {
    return {};
  }
  if (layout->minRequiredBytes == 0) {
    return snapshot;
  }
  if (snapshot.rowBytes == layout->tightRowBytes &&
      snapshot.pixels.size() == layout->minRequiredBytes) {
    return snapshot;
  }

  RendererBitmap normalized;
  normalized.dimensions = snapshot.dimensions;
  normalized.rowBytes = layout->tightRowBytes;
  normalized.alphaType = snapshot.alphaType;

  const std::size_t height = static_cast<std::size_t>(snapshot.dimensions.y);
  if (height <= std::numeric_limits<std::size_t>::max() / snapshot.rowBytes &&
      snapshot.pixels.size() >= height * snapshot.rowBytes) {
    normalized.pixels = CopyTightRgbaRows(snapshot.pixels, snapshot.dimensions.x,
                                          snapshot.dimensions.y, snapshot.rowBytes);
  } else {
    if (height > 1u) {
      normalized.pixels = CopyTightRgbaRows(snapshot.pixels, snapshot.dimensions.x,
                                            snapshot.dimensions.y - 1, snapshot.rowBytes);
    }
    const auto lastRowBegin =
        snapshot.pixels.begin() + static_cast<std::ptrdiff_t>((height - 1u) * snapshot.rowBytes);
    normalized.pixels.insert(normalized.pixels.end(), lastRowBegin,
                             lastRowBegin + static_cast<std::ptrdiff_t>(layout->tightRowBytes));
  }

  return normalized;
}

RendererBitmap RenderCascadePriorityFixture(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return NormalizeSnapshot(renderer.takeSnapshot());
}

RendererBitmap CascadePriorityExpectedBitmap(const std::array<uint8_t, 4>& color,
                                             size_t paintedWidth = 8) {
  if (paintedWidth > 8) {
    ADD_FAILURE() << "analytic fixture width exceeds its canvas";
    return {};
  }
  RendererBitmap expected;
  expected.dimensions = {8, 8};
  expected.rowBytes = 32;
  expected.alphaType = AlphaType::Unpremultiplied;
  expected.pixels.resize(8 * 8 * 4);
  for (size_t y = 0; y < 8; ++y) {
    for (size_t x = 0; x < paintedWidth; ++x) {
      std::copy(color.begin(), color.end(), expected.pixels.begin() + 4 * (8 * y + x));
    }
  }
  return expected;
}

TEST(RendererPublicApiTest, NormalizeSnapshotPreservesVisibleRowsWithPoisonedPadding) {
  RendererBitmap padded;
  padded.dimensions = {8, 8};
  padded.rowBytes = 40;
  padded.alphaType = AlphaType::Unpremultiplied;
  padded.pixels.resize(8 * padded.rowBytes, 0x7f);
  const std::array<uint8_t, 4> red = {255, 0, 0, 128};
  for (std::size_t y = 0; y < 8; ++y) {
    for (std::size_t x = 0; x < 8; ++x) {
      std::copy(red.begin(), red.end(), padded.pixels.begin() + y * padded.rowBytes + 4 * x);
    }
  }
  const auto actual = NormalizeSnapshot(std::move(padded));
  EXPECT_EQ(actual.alphaType, AlphaType::Unpremultiplied);
  const auto expected = CascadePriorityExpectedBitmap(red);
  editor::tests::CompareBitmapToBitmap(actual, expected, "normalized-poisoned-padding",
                                       editor::tests::PixelmatchIdentityParams());
}

MATCHER_P(HasTightRgbaRows, expectedRows, "tightly packed RGBA rows matching expected rows") {
  const std::size_t expectedHeight = expectedRows.size();
  if (arg.dimensions.y != static_cast<int>(expectedHeight)) {
    *result_listener << "height " << arg.dimensions.y << " != expected " << expectedHeight;
    return false;
  }
  const std::size_t expectedRowBytes = static_cast<std::size_t>(arg.dimensions.x) * 4u;
  if (arg.rowBytes != expectedRowBytes) {
    *result_listener << "rowBytes " << arg.rowBytes << " != tight rowBytes " << expectedRowBytes;
    return false;
  }
  const std::size_t expectedSize = expectedRowBytes * expectedHeight;
  if (arg.pixels.size() != expectedSize) {
    *result_listener << "pixel buffer size " << arg.pixels.size() << " != expected "
                     << expectedSize;
    return false;
  }
  for (std::size_t y = 0; y < expectedHeight; ++y) {
    const std::vector<uint8_t> actualRow(
        arg.pixels.begin() + static_cast<std::ptrdiff_t>(y * expectedRowBytes),
        arg.pixels.begin() + static_cast<std::ptrdiff_t>((y + 1) * expectedRowBytes));
    if (actualRow != expectedRows[y]) {
      *result_listener << "row " << y << " differs: actual=" << testing::PrintToString(actualRow)
                       << ", expected=" << testing::PrintToString(expectedRows[y]);
      return false;
    }
  }
  return true;
}

TEST(RendererPublicApiTest, NormalizeSnapshotStripsRowPaddingAndPreservesDistinctRows) {
  const std::vector<std::vector<uint8_t>> expectedRows = {
      {10, 20, 30, 255, 40, 50, 60, 255},
      {70, 80, 90, 255, 100, 110, 120, 255},
      {130, 140, 150, 255, 160, 170, 180, 255},
  };
  constexpr std::array<uint8_t, 4> kPaddingSentinel = {0xDE, 0xAD, 0xBE, 0xEF};

  RendererBitmap padded;
  padded.dimensions = {2, 3};
  padded.rowBytes = 12;
  padded.alphaType = AlphaType::Premultiplied;
  for (const auto& row : expectedRows) {
    padded.pixels.insert(padded.pixels.end(), row.begin(), row.end());
    padded.pixels.insert(padded.pixels.end(), kPaddingSentinel.begin(), kPaddingSentinel.end());
  }

  const RendererBitmap normalized = NormalizeSnapshot(padded);
  EXPECT_EQ(normalized.alphaType, AlphaType::Premultiplied);
  EXPECT_THAT(normalized, HasTightRgbaRows(expectedRows));

  // Last row without trailing padding bytes is still valid (rowBytes * (height - 1) + width * 4).
  RendererBitmap unpaddedLastRow = padded;
  unpaddedLastRow.pixels.resize(unpaddedLastRow.rowBytes * 2u + 8u);
  const RendererBitmap normalizedUnpaddedLastRow = NormalizeSnapshot(std::move(unpaddedLastRow));
  EXPECT_EQ(normalizedUnpaddedLastRow.alphaType, AlphaType::Premultiplied);
  EXPECT_THAT(normalizedUnpaddedLastRow, HasTightRgbaRows(expectedRows));
}

TEST(RendererPublicApiTest, NormalizeSnapshotFailsOnShortBufferOrInvalidStride) {
  {
    RendererBitmap shortPadded;
    shortPadded.dimensions = {2, 3};
    shortPadded.rowBytes = 12;
    shortPadded.pixels.assign(31, 0xAB);  // 1 byte short of 12 * (3 - 1) + 2 * 4 = 32.
    RendererBitmap result;
    EXPECT_NONFATAL_FAILURE(result = NormalizeSnapshot(std::move(shortPadded)),
                            "expected at least");
    EXPECT_TRUE(result.pixels.empty());
  }

  {
    RendererBitmap shortTight;
    shortTight.dimensions = {2, 2};
    shortTight.rowBytes = 8;
    shortTight.pixels.assign(12, 0xCD);  // 4 bytes short of 8 * 2 = 16.
    RendererBitmap result;
    EXPECT_NONFATAL_FAILURE(result = NormalizeSnapshot(std::move(shortTight)), "expected at least");
    EXPECT_TRUE(result.pixels.empty());
  }

  {
    RendererBitmap narrowStride;
    narrowStride.dimensions = {2, 2};
    narrowStride.rowBytes = 4;  // Less than width * 4 = 8.
    narrowStride.pixels.assign(16, 0xEF);
    RendererBitmap result;
    EXPECT_NONFATAL_FAILURE(result = NormalizeSnapshot(std::move(narrowStride)), "rowBytes");
    EXPECT_TRUE(result.pixels.empty());
  }

  {
    RendererBitmap negativeDims;
    negativeDims.dimensions = {-1, 2};
    negativeDims.rowBytes = 8;
    negativeDims.pixels.assign(16, 0x11);
    RendererBitmap result;
    EXPECT_NONFATAL_FAILURE(result = NormalizeSnapshot(std::move(negativeDims)), "negative");
    EXPECT_TRUE(result.pixels.empty());
  }
}

TEST(RendererPublicApiTest, CascadePriorityImportantSelectorsKeepAbcInBothOrders) {
  const std::string high = "#target { fill: #ff0000 !important; }";
  const std::string low = "rect { fill: #0000ff !important; }";
  for (const bool highFirst : {false, true}) {
    const std::string source =
        "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'><style>" +
        (highFirst ? high + low : low + high) +
        "</style><rect id='target' width='8' height='8'/></svg>";
    auto document = ParseDocument(source);
    const auto actual = RenderCascadePriorityFixture(document);
    const auto expected = CascadePriorityExpectedBitmap({255, 0, 0, 255});
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         highFirst ? "important-high-first" : "important-low-first",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, CascadePriorityImportantInlineOutranksImportantSelector) {
  auto document = ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <style>#target { fill: #0000ff !important; }</style>
    <rect id="target" width="8" height="8" style="fill: #00ff00 !important"/>
  </svg>)svg");
  const auto actual = RenderCascadePriorityFixture(document);
  const auto expected = CascadePriorityExpectedBitmap({0, 255, 0, 255});
  editor::tests::CompareBitmapToBitmap(actual, expected, "important-inline",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, CascadePriorityUserAgentKeepsStyleComputedDisplayNone) {
  auto document = ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <rect width="4" height="8"/>
    <style id="sheet" display="inline" style="display: inline !important">
      #sheet { display: inline !important; }
      rect { fill: red; }
    </style>
  </svg>)svg");
  auto stylesheet = document.querySelector("#sheet");
  ASSERT_TRUE(stylesheet);
  EXPECT_EQ(stylesheet->getComputedStyle().display.get(), Display::None);
  const auto actual = RenderCascadePriorityFixture(document);
  const auto expected = CascadePriorityExpectedBitmap({255, 0, 0, 255}, 4);
  editor::tests::CompareBitmapToBitmap(actual, expected, "important-user-agent-style",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, CascadePriorityUserAgentImportantKeepsUsedSymbolVisible) {
  auto document = ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <style>symbol#symbol { display: none !important; overflow: visible; }</style>
    <defs><symbol id="symbol" viewBox="0 0 8 8"><rect width="8" height="8" fill="red"/></symbol></defs>
    <use href="#symbol" width="8" height="8"/>
  </svg>)svg");
  auto symbol = document.querySelector("#symbol");
  ASSERT_TRUE(symbol);
  EXPECT_EQ(symbol->getComputedStyle().overflow.get(), Overflow::Visible);
  const auto actual = RenderCascadePriorityFixture(document);
  const auto expected = CascadePriorityExpectedBitmap({255, 0, 0, 255});
  editor::tests::CompareBitmapToBitmap(actual, expected, "important-user-agent-symbol",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, CascadePrioritySymbolRootRetiresWithoutChangingDefinition) {
  auto document = ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <defs>
      <symbol id="symbol" viewBox="0 0 8 8" style="display:none!important">
        <rect width="8" height="8" fill="red"/>
      </symbol>
      <g id="group"><rect width="8" height="8" fill="blue"/></g>
    </defs>
    <use id="instance" href="#symbol" width="8" height="8"/>
  </svg>)svg");
  const auto symbol = document.querySelector("#symbol");
  auto instance = document.querySelector("#instance");
  ASSERT_THAT(symbol, testing::Optional(_));
  ASSERT_THAT(instance, testing::Optional(_));
  for (const bool useSymbol : {true, false, true}) {
    SVGUseElement use = instance->cast<SVGUseElement>();
    const RcString href = useSymbol ? "#symbol" : "#group";
    use.setHref(href);
    EXPECT_EQ(use.href(), href);
    const auto actual = RenderCascadePriorityFixture(document);
    const auto expected =
        CascadePriorityExpectedBitmap(useSymbol ? std::array<uint8_t, 4>{255, 0, 0, 255}
                                                : std::array<uint8_t, 4>{0, 0, 255, 255});
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         useSymbol ? "symbol-root-current" : "symbol-root-retired",
                                         editor::tests::PixelmatchIdentityParams());
    EXPECT_EQ(symbol->getComputedStyle().display.get(), Display::None);
  }
}

TEST(RendererPublicApiTest, CascadePriorityPrefixedSymbolRootRetiresWithoutChangingDefinition) {
  auto document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" xmlns:s="http://www.w3.org/2000/svg" width="8" height="8">
    <defs>
      <s:symbol id="symbol" viewBox="0 0 8 8" style="display:inline!important">
        <rect width="8" height="8" fill="red"/>
      </s:symbol>
      <g id="group"><rect width="8" height="8" fill="blue"/></g>
    </defs>
    <s:use id="instance" href="#symbol" width="8" height="8"/>
  </svg>)svg");
  const auto symbol = document.querySelector("#symbol");
  auto instance = document.querySelector("#instance");
  ASSERT_THAT(symbol, testing::Optional(_));
  ASSERT_THAT(instance, testing::Optional(_));
  for (const bool useSymbol : {true, false, true}) {
    SVGUseElement use = instance->cast<SVGUseElement>();
    const RcString href = useSymbol ? "#symbol" : "#group";
    use.setHref(href);
    EXPECT_EQ(use.href(), href);
    const auto actual = RenderCascadePriorityFixture(document);
    const auto expected =
        CascadePriorityExpectedBitmap(useSymbol ? std::array<uint8_t, 4>{255, 0, 0, 255}
                                                : std::array<uint8_t, 4>{0, 0, 255, 255});
    editor::tests::CompareBitmapToBitmap(
        actual, expected,
        useSymbol ? "prefixed-symbol-root-current" : "prefixed-symbol-root-retired",
        editor::tests::PixelmatchIdentityParams());
    EXPECT_EQ(symbol->getComputedStyle().display.get(), Display::None);
  }
}

TEST(RendererPublicApiTest, CascadePriorityNestedSymbolRemainsDefinition) {
  auto document = ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <defs><g id="group">
      <rect width="8" height="8" fill="red"/>
      <symbol id="nested" style="display:inline!important">
        <rect width="8" height="8" fill="blue"/>
      </symbol>
    </g></defs>
    <use href="#group"/>
  </svg>)svg");
  const auto actual = RenderCascadePriorityFixture(document);
  const auto expected = CascadePriorityExpectedBitmap({255, 0, 0, 255});
  editor::tests::CompareBitmapToBitmap(actual, expected, "nested-symbol-definition",
                                       editor::tests::PixelmatchIdentityParams());
  const auto nested = document.querySelector("#nested");
  ASSERT_THAT(nested, testing::Optional(_));
  EXPECT_EQ(nested->getComputedStyle().display.get(), Display::None);
}

TEST(RendererPublicApiTest, CascadePriorityNestedUseInstantiatesOnlyItsSymbolRoot) {
  auto document = ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <defs>
      <symbol id="symbol" viewBox="0 0 8 8" style="display:none!important">
        <rect width="8" height="8" fill="red"/>
      </symbol>
      <g id="group"><use href="#symbol" width="8" height="8"/></g>
    </defs>
    <use href="#group"/>
  </svg>)svg");
  const auto actual = RenderCascadePriorityFixture(document);
  const auto expected = CascadePriorityExpectedBitmap({255, 0, 0, 255});
  editor::tests::CompareBitmapToBitmap(actual, expected, "nested-use-symbol-root",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, CascadePriorityHiddenUseKeepsItsSymbolHidden) {
  auto document = ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <defs><symbol id="symbol" viewBox="0 0 8 8">
      <rect width="8" height="8" fill="red"/>
    </symbol></defs>
    <use href="#symbol" width="8" height="8" style="display:none!important"/>
  </svg>)svg");
  const auto actual = RenderCascadePriorityFixture(document);
  const auto expected = CascadePriorityExpectedBitmap({0, 0, 0, 0});
  editor::tests::CompareBitmapToBitmap(actual, expected, "hidden-use-symbol",
                                       editor::tests::PixelmatchIdentityParams());
}

RendererBitmap AnalyticCssGeometryRectangle(int left, int top, int width, int height) {
  RendererBitmap expected;
  expected.dimensions = Vector2i(16, 16);
  expected.rowBytes = 16 * 4;
  expected.pixels.resize(16 * 16 * 4, 0);
  for (int y = top; y < top + height; ++y) {
    for (int x = left; x < left + width; ++x) {
      const size_t offset = y * expected.rowBytes + x * 4;
      expected.pixels[offset] = 255;
      expected.pixels[offset + 3] = 255;
    }
  }
  return expected;
}

void CheckRectCssX(std::string_view value, Lengthd expectedLength, int expectedX, bool stylesheet) {
  const std::string declaration = "x:" + std::string(value);
  const std::string style = stylesheet ? "<style>rect{" + declaration + "}</style>" : "";
  const std::string attribute = stylesheet ? "" : " style='" + declaration + "'";
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" + style +
      "<rect id='target' x='4' y='4' width='4' height='4' fill='red'" + attribute + "/></svg>");
  const auto element = document.querySelector("#target");
  ASSERT_THAT(element, testing::Ne(std::nullopt));
  const SVGRectElement rect = element->cast<SVGRectElement>();
  EXPECT_THAT(rect.x(), testing::Eq(Lengthd(4, Lengthd::Unit::None)));
  EXPECT_THAT(rect.computedX(), testing::Eq(expectedLength));
  Renderer renderer;
  renderer.draw(document);
  const std::string label =
      std::string(stylesheet ? "rect-css-x-stylesheet-" : "rect-css-x-inline-") +
      std::string(value);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                       AnalyticCssGeometryRectangle(expectedX, 4, 4, 4), label,
                                       editor::tests::PixelmatchIdentityParams());
}

void CheckRectCssXGrammar(bool stylesheet) {
  CheckRectCssX("8", Lengthd(4, Lengthd::Unit::None), 4, stylesheet);
  CheckRectCssX("8px", Lengthd(8, Lengthd::Unit::Px), 8, stylesheet);
  CheckRectCssX("50%", Lengthd(50, Lengthd::Unit::Percent), 8, stylesheet);
  for (const std::string_view zero : {"0", "+0", "-0", "0.0", ".0", "0e0"}) {
    SCOPED_TRACE(zero);
    CheckRectCssX(zero, Lengthd(0, Lengthd::Unit::None), 0, stylesheet);
  }
}

TEST(RendererPublicApiTest, RectCssXInlineLengthGrammar) {
  CheckRectCssXGrammar(false);
}

TEST(RendererPublicApiTest, RectCssXStylesheetLengthGrammar) {
  CheckRectCssXGrammar(true);
}

TEST(RendererPublicApiTest, RectCssXUnitlessPresentationAttributeRemainsValid) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
      "<rect id='target' x='8' y='4' width='4' height='4' fill='red'/></svg>");
  const auto element = document.querySelector("#target");
  ASSERT_THAT(element, testing::Ne(std::nullopt));
  EXPECT_THAT(element->cast<SVGRectElement>().computedX(),
              testing::Eq(Lengthd(8, Lengthd::Unit::None)));
  Renderer renderer;
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), AnalyticCssGeometryRectangle(8, 4, 4, 4),
      "rect-css-x-unitless-presentation-attribute", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RectCssXUnitlessStrokeWidthRemainsValid) {
  RendererBitmap expected = AnalyticCssGeometryRectangle(3, 3, 10, 10);
  for (int y = 5; y < 11; ++y) {
    std::fill_n(expected.pixels.begin() + y * expected.rowBytes + 5 * 4, 6 * 4, 0);
  }
  for (const bool stylesheet : {false, true}) {
    SCOPED_TRACE(stylesheet);
    const std::string style = stylesheet ? "<style>rect{stroke-width:2}</style>" : "";
    const std::string attribute = stylesheet ? "" : " style='stroke-width:2'";
    SVGDocument document = ParseDocument(
        "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" + style +
        "<rect x='4' y='4' width='8' height='8' fill='none' stroke='red'" + attribute + "/></svg>");
    Renderer renderer;
    renderer.draw(document);
    editor::tests::CompareBitmapToBitmap(
        NormalizeSnapshot(renderer.takeSnapshot()), expected,
        stylesheet ? "rect-css-x-unitless-stroke-stylesheet" : "rect-css-x-unitless-stroke-inline",
        editor::tests::PixelmatchIdentityParams());
  }
}

/// A single in-memory SVG resource; unknown URLs never reach a network or filesystem loader.
class ExternalUseResourceLoader final : public ResourceLoaderInterface {
public:
  explicit ExternalUseResourceLoader(std::string_view svgSource,
                                     std::shared_ptr<std::vector<std::string>> trace = nullptr,
                                     std::string_view resourceUrl = "external.svg")
      : bytes_(svgSource.begin(), svgSource.end()),
        trace_(std::move(trace)),
        resourceUrl_(resourceUrl) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    requests_.emplace_back(url);
    if (trace_) {
      trace_->emplace_back(url);
    }
    if (url != resourceUrl_) {
      return ResourceLoaderError::NotFound;
    }
    return bytes_;
  }

  std::vector<std::string> requests() const { return requests_; }

private:
  std::vector<uint8_t> bytes_;
  std::vector<std::string> requests_;
  std::shared_ptr<std::vector<std::string>> trace_;
  std::string resourceUrl_;
};

/// Reasons of every warning in @p sink, in report order.
std::vector<std::string> WarningReasons(const ParseWarningSink& sink) {
  std::vector<std::string> reasons;
  for (const ParseDiagnostic& warning : sink.warnings()) {
    reasons.emplace_back(warning.reason.str());
  }
  return reasons;
}

struct ExternalUseRenderResult {
  RendererBitmap bitmap;
  std::vector<std::string> requests;
  /// Reasons of the warnings reported by the host draw.
  std::vector<std::string> renderWarnings;
};

/// Renders an external-use fixture through the public API and captures its resource requests and
/// render warnings.
ExternalUseRenderResult RenderExternalUse(std::string_view hostSource,
                                          std::string_view externalSource,
                                          ProcessingMode childMode = ProcessingMode::SecureStatic,
                                          std::string_view resourceUrl = "external.svg") {
  auto loader = std::make_unique<ExternalUseResourceLoader>(externalSource, nullptr, resourceUrl);
  const ExternalUseResourceLoader* observedLoader = loader.get();
  SVGDocument::Settings settings;
  settings.resourceLoader = std::move(loader);
  if (childMode != ProcessingMode::SecureStatic) {
    auto family = std::make_shared<components::DocumentResourceFamilyBudget>();
    settings.resourceFamilyBudget = family;
    settings.svgParseCallback =
        [childMode, family](const std::vector<uint8_t>& bytes,
                            ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
      SVGDocument::Settings childSettings;
      childSettings.processingMode = childMode;
      childSettings.resourceFamilyBudget = family;
      auto child = parser::SVGParser::ParseSVG(
          std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), warnings,
          parser::SVGParser::Options(), std::move(childSettings));
      return child.hasError() ? std::nullopt : std::optional(child.result().handle());
    };
  }
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(hostSource, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  if (parsed.hasError()) {
    ADD_FAILURE() << "External-use host parse failed: " << parsed.error();
    return {};
  }
  SVGDocument document = std::move(parsed.result());
  Renderer renderer;
  ParseWarningSink renderWarnings;
  renderer.draw(document, renderWarnings);
  return {NormalizeSnapshot(renderer.takeSnapshot()), observedLoader->requests(),
          WarningReasons(renderWarnings)};
}

constexpr std::string_view kAnalyticRedPngDataUrl =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAYAAADED76LAAAAEklEQVR4nGP4z8Dw"
    "Hx9mGBkKAMLXf4EvceABAAAAAElFTkSuQmCC";

std::string SvgDataUrl(std::string_view source) {
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string result = "data:image/svg+xml,";
  for (const unsigned char value : source) {
    result += '%';
    result += kHex[value >> 4];
    result += kHex[value & 15];
  }
  return result;
}

std::string SvgImageDocument(std::string_view href) {
  return "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
         "<image width='8' height='8' href='" +
         std::string(href) + "'/></svg>";
}

RendererBitmap AnalyticRedImage(int width = 8) {
  RendererBitmap expected;
  expected.dimensions = Vector2i(width, 8);
  expected.rowBytes = static_cast<size_t>(width) * 4;
  expected.pixels.resize(expected.rowBytes * 8, 0);
  for (size_t offset = 0; offset < expected.pixels.size(); offset += 4) {
    expected.pixels[offset] = 255;
    expected.pixels[offset + 3] = 255;
  }
  return expected;
}

TEST(RendererPublicApiTest, ExternalUseMediaQueriesUseTheHostViewport) {
  // The external file's own size, 1x1, is not its viewport.
  constexpr std::string_view kExternal =
      "<svg xmlns='http://www.w3.org/2000/svg' width='1' height='1'><style>"
      "rect { fill: red } @media (width: 512px) { rect { fill: green } }</style>"
      "<rect id='r' width='8' height='8'/></svg>";
  const ExternalUseRenderResult result = RenderExternalUse(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<use href='external.svg#r'/></svg>",
      kExternal);
  const ExternalUseRenderResult expected = RenderExternalUse(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<rect width='8' height='8' fill='green'/></svg>",
      kExternal);
  editor::tests::CompareBitmapToBitmap(result.bitmap, expected.bitmap, "external-use-media-query",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, MediaSettingsReachTheDocumentsThatADocumentDraws) {
  constexpr std::string_view kThemed =
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'><style>"
      "rect { fill: red } @media (prefers-color-scheme: dark) { rect { fill: blue } }</style>"
      "<rect id='r' width='8' height='8'/></svg>";
  const std::string filteredDocument =
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<filter id='f' x='0' y='0' width='1' height='1'><feImage href='" +
      SvgDataUrl(kThemed) + "'/></filter><rect width='8' height='8' filter='url(#f)'/></svg>";
  struct Case {
    std::string_view label;  //!< A string literal.
    std::string host;        //!< A document without conditional rules of its own.
    bool usesFilter = false;
  };
  const Case cases[] = {
      {"image", SvgImageDocument(SvgDataUrl(kThemed))},
      {"external use",
       "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
       "<use href='external.svg#r'/></svg>"},
      {"feImage", filteredDocument, true},
      {"feImage in an image", SvgImageDocument(SvgDataUrl(filteredDocument)), true},
  };
  for (const Case& testCase : cases) {
    if (testCase.usesFilter &&
        !ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
      continue;
    }
    SCOPED_TRACE(testCase.label);
    SVGDocument::Settings settings;
    settings.resourceLoader = std::make_unique<ExternalUseResourceLoader>(kThemed);
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(testCase.host, warnings, parser::SVGParser::Options(),
                                              std::move(settings));
    ASSERT_THAT(parsed, NoParseError());
    SVGDocument document = std::move(parsed.result());
    Renderer renderer;
    const auto centerPixel = [&] {
      renderer.draw(document);
      return PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), 4, 4);
    };
    EXPECT_THAT(centerPixel(), test::Rgba(255, 0, 0, 255));
    EXPECT_FALSE(document.hasPendingRenderInvalidation());

    document.setMediaSettings({.colorScheme = css::ColorScheme::Dark});
    EXPECT_TRUE(document.hasPendingRenderInvalidation());
    EXPECT_THAT(centerPixel(), test::Rgba(0, 0, 255, 255));

    document.setMediaSettings({});
    EXPECT_TRUE(document.hasPendingRenderInvalidation());
    EXPECT_THAT(centerPixel(), test::Rgba(255, 0, 0, 255));
  }
}

/// The center pixel of \p document drawn with a square canvas of \p canvasExtent pixels.
auto CenterPixelAtCanvasSize(Renderer& renderer, SVGDocument& document, int canvasExtent) {
  document.setCanvasSize(canvasExtent, canvasExtent);
  renderer.draw(document);
  return PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), canvasExtent / 2, canvasExtent / 2);
}

TEST(RendererPublicApiTest, MediaQueriesOfImagesUseTheirSizeInUserUnits) {
  const std::string artwork = SvgDataUrl(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'><style>"
      "rect { fill: red } @media (width: 100px) { rect { fill: lime } }"
      "@media (width: 200px) { rect { fill: blue } }</style><rect width='100' "
      "height='100'/></svg>");
  const std::string nested = SvgDataUrl(
      "<svg xmlns='http://www.w3.org/2000/svg'><image width='100%' height='100%' href='" + artwork +
      "'/></svg>");
  const std::string filtered = "<rect width='100' height='100' filter='url(#f)'/>";
  struct Case {
    std::string_view label;  //!< A string literal.
    std::string content;
    std::string_view extent;         //!< Width and height for 100 units, a string literal.
    std::string_view doubledExtent;  //!< Width and height for 200 units, a string literal.
    bool usesFilter = false;
  };
  const Case cases[] = {
      {"image", "<image id='image' href='" + artwork + "'/>", "100", "200"},
      {"image in a pattern",
       "<pattern id='p' patternUnits='userSpaceOnUse' width='100' height='100'>"
       "<image id='image' href='" +
           artwork + "'/></pattern><rect width='100' height='100' fill='url(#p)'/>",
       "100", "200"},
      {"feImage",
       "<filter id='f' x='0' y='0' width='1' height='1'><feImage id='image' href='" + artwork +
           "'/></filter>" + filtered,
       "100", "200", true},
      {"feImage with bounding box units",
       "<filter id='f' x='0' y='0' width='1' height='1' primitiveUnits='objectBoundingBox'>"
       "<feImage id='image' href='" +
           artwork + "'/></filter>" + filtered,
       "1", "2", true},
      {"image in a document without a size that an feImage draws",
       "<filter id='f' x='0' y='0' width='1' height='1'><feImage id='image' href='" + nested +
           "'/></filter>" + filtered,
       "100", "200", true},
  };
  for (const Case& testCase : cases) {
    if (testCase.usesFilter &&
        !ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
      continue;
    }
    for (const std::string_view transform : {"scale(1)", "scale(2)"}) {
      SCOPED_TRACE(testing::Message() << testCase.label << ", " << transform);
      SVGDocument document = ParseDocument(
          "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'><g transform='" +
          std::string(transform) + "'>" + testCase.content + "</g></svg>");
      std::optional<SVGElement> image = document.querySelector("#image");
      ASSERT_THAT(image, testing::Optional(testing::_));
      const auto setExtent = [&](std::string_view extent) {
        image->setAttribute("width", extent);
        image->setAttribute("height", extent);
      };
      setExtent(testCase.extent);

      Renderer renderer;
      // The raster of an feImage does not fit its budget at the largest size, and is reduced. A
      // pattern tile that large is not drawn, and <image> has no raster.
      constexpr int kLargeCanvas = 1200;
      static_assert(kLargeCanvas * kLargeCanvas * 4 >
                    RendererFilterPreparationBudget::kMaximumImageBytes);
      for (const int canvasExtent : {100, 200, testCase.usesFilter ? kLargeCanvas : 400, 100}) {
        SCOPED_TRACE(canvasExtent);
        EXPECT_THAT(CenterPixelAtCanvasSize(renderer, document, canvasExtent),
                    test::Rgba(0, 255, 0, 255));
      }

      setExtent(testCase.doubledExtent);
      EXPECT_THAT(CenterPixelAtCanvasSize(renderer, document, 100), test::Rgba(0, 0, 255, 255));
      EXPECT_THAT(CenterPixelAtCanvasSize(renderer, document, 200), test::Rgba(0, 0, 255, 255));
      setExtent(testCase.extent);
      EXPECT_THAT(CenterPixelAtCanvasSize(renderer, document, 200), test::Rgba(0, 255, 0, 255));
    }
  }
}

TEST(RendererPublicApiTest, ImageMediaQueriesUseViewportBeforePreserveAspectRatio) {
  const std::string viewBoxArtwork = SvgDataUrl(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'><style>"
      "rect { fill: red; }"
      "@media (width: 100px) and (height: 100px) { rect { fill: blue; } }"
      "@media (width: 200px) and (height: 200px) { rect { fill: yellow; } }"
      "@media (width: 200px) and (height: 100px) and (aspect-ratio: 2/1) and "
      "(orientation: landscape) { rect { fill: lime; } }"
      "</style><rect width='100' height='100'/></svg>");
  const std::string sizedArtwork = SvgDataUrl(
      "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='100'><style>"
      "rect { fill: red; }"
      "@media (width: 100px) and (height: 100px) { rect { fill: blue; } }"
      "@media (width: 200px) and (height: 100px) and (aspect-ratio: 2/1) and "
      "(orientation: landscape) { rect { fill: lime; } }"
      "</style><rect width='100' height='100'/></svg>");

  for (const std::string_view par : {"xMidYMid meet", "xMidYMid slice", "none"}) {
    for (const auto& [label, href] : std::array<std::pair<std::string_view, std::string>, 2>{
             {{"viewBox", viewBoxArtwork}, {"explicit width/height", sizedArtwork}}}) {
      SCOPED_TRACE(testing::Message() << "<image> " << label << ", preserveAspectRatio=" << par);
      SVGDocument document = ParseDocument(
          "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='100'>"
          "<image width='200' height='100' preserveAspectRatio='" +
          std::string(par) + "' href='" + href + "'/></svg>");
      Renderer renderer;
      renderer.draw(document);
      const RendererBitmap bitmap = NormalizeSnapshot(renderer.takeSnapshot());
      EXPECT_THAT(PixelAt(bitmap, 100, 50), test::Rgba(0, 255, 0, 255));
    }

    if (ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
      SCOPED_TRACE(testing::Message() << "<feImage>, preserveAspectRatio=" << par);
      SVGDocument document = ParseDocument(
          "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='100'>"
          "<filter id='f' x='0' y='0' width='1' height='1'>"
          "<feImage x='0' y='0' width='200' height='100' preserveAspectRatio='" +
          std::string(par) + "' href='" + viewBoxArtwork +
          "'/></filter><rect width='200' height='100' filter='url(#f)'/></svg>");
      Renderer renderer;
      renderer.draw(document);
      const RendererBitmap bitmap = NormalizeSnapshot(renderer.takeSnapshot());
      EXPECT_THAT(PixelAt(bitmap, 100, 50), test::Rgba(0, 255, 0, 255));
    }
  }
}

TEST(RendererPublicApiTest, FeImagesWithTheSameRasterSizeKeepTheirOwnMediaViewports) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter effects are not supported by this backend";
  }
  // Both widths need a raster that is 101 pixels wide.
  const std::string href = SvgDataUrl(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'><style>"
      "rect { fill: lime } @media (min-width: 100.5px) { rect { fill: blue } }</style>"
      "<rect width='100' height='100'/></svg>");
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='220' height='100'>"
      "<filter id='f' x='0' y='0' width='1' height='1'>"
      "<feImage x='0' y='0' width='100.2' height='100' result='first' href='" +
      href + "'/><feImage x='110' y='0' width='100.7' height='100' result='second' href='" + href +
      "'/><feMerge><feMergeNode in='first'/><feMergeNode in='second'/></feMerge></filter>"
      "<rect width='220' height='100' filter='url(#f)'/></svg>");
  Renderer renderer;
  for (const std::string_view label : {"first draw", "second draw"}) {
    SCOPED_TRACE(label);
    renderer.draw(document);
    const RendererBitmap bitmap = NormalizeSnapshot(renderer.takeSnapshot());
    EXPECT_THAT(PixelAt(bitmap, 50, 50), test::Rgba(0, 255, 0, 255));
    EXPECT_THAT(PixelAt(bitmap, 160, 50), test::Rgba(0, 0, 255, 255));
  }
}

TEST(RendererPublicApiTest, FeImagePlacesAnSvgDocumentLikeImageUnderAnUnevenCanvasScale) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter effects are not supported by this backend";
  }
  const std::string artwork = SvgDataUrl(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'>"
      "<rect width='100' height='100' fill='blue'/>"
      "<rect x='20' width='40' height='50' fill='lime'/></svg>");
  struct Viewport {
    std::string_view label;  //!< A string literal.
    std::string_view open;   //!< Markup around the image, a string literal.
    std::string_view close;  //!< Markup around the image, a string literal.
    std::string_view width;  //!< Width of the image, a string literal.
  };
  // The canvas is 200x100, so its scale to either viewBox differs between the axes.
  const Viewport viewports[] = {
      {"root", "", "", "100"},
      {"nested", "<svg width='100' height='100' viewBox='0 0 50 100'>", "</svg>", "50"},
  };
  for (const Viewport& viewport : viewports) {
    for (const std::string_view aspectRatio : {"xMidYMid meet", "xMidYMid slice", "none"}) {
      const std::string label = std::string(viewport.label) + "-" + std::string(aspectRatio);
      SCOPED_TRACE(label);
      const std::string width(viewport.width);
      const std::string image = " y='20' width='" + width + "' height='60' href='" + artwork +
                                "' preserveAspectRatio='" + std::string(aspectRatio) + "'/>";
      const auto render = [&](const std::string& content) {
        SVGDocument document = ParseDocument(
            "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='100' "
            "viewBox='0 0 100 100'>" +
            std::string(viewport.open) + content + std::string(viewport.close) + "</svg>");
        Renderer renderer;
        renderer.draw(document);
        return NormalizeSnapshot(renderer.takeSnapshot());
      };
      // Bilinear sampling keeps edges between whole pixels sharp when the raster is scaled down.
      const RendererBitmap actual = render(
          "<filter id='f' x='0' y='0' width='1' height='1'>"
          "<feImage image-rendering='smooth' x='0'" +
          image + "</filter><rect width='" + width + "' height='100' filter='url(#f)'/>");
      const RendererBitmap expected = render("<image x='0'" + image);
      ASSERT_THAT(PixelAt(expected, 100, 60), test::Rgba(0, 0, 255, 255));
      editor::tests::CompareBitmapToBitmap(actual, expected, "feimage-placement-" + label,
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST(RendererPublicApiTest, FeImageLaysOutADocumentWithoutASizeInUserUnits) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter effects are not supported by this backend";
  }
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'>"
      "<filter id='f' x='0' y='0' width='1' height='1'><feImage href='" +
      SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg'>"
                 "<rect width='60' height='60' fill='blue'/></svg>") +
      "'/></filter><rect width='100' height='100' filter='url(#f)'/></svg>");
  Renderer renderer;
  for (const int canvasExtent : {100, 200}) {
    SCOPED_TRACE(canvasExtent);
    EXPECT_THAT(CenterPixelAtCanvasSize(renderer, document, canvasExtent),
                test::Rgba(0, 0, 255, 255));
  }
}

TEST(RendererPublicApiTest, SecureDataImagesRenderThroughNestedSvgDocuments) {
  const RendererBitmap expected = AnalyticRedImage();
  for (const ProcessingMode mode : {ProcessingMode::DynamicInteractive,
                                    ProcessingMode::SecureStatic, ProcessingMode::SecureAnimated}) {
    std::string source = SvgImageDocument(kAnalyticRedPngDataUrl);
    for (int depth = 0; depth != 3; ++depth) {
      const std::string label = "data-image-mode-" + std::to_string(static_cast<int>(mode)) +
                                "-depth-" + std::to_string(depth);
      SCOPED_TRACE(label);
      SVGDocument::Settings settings;
      settings.processingMode = mode;
      ParseWarningSink warnings;
      auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                                std::move(settings));
      ASSERT_FALSE(parsed.hasError());
      SVGDocument document = std::move(parsed.result());
      Renderer renderer;
      renderer.draw(document);
      editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), expected,
                                           label, editor::tests::PixelmatchIdentityParams());
      source = SvgImageDocument(SvgDataUrl(source));
    }
  }
}

TEST(RendererPublicApiTest, PngIntrinsicDimensionsPlaceWidthHeightAndAutoImages) {
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' width='48' height='24'>"
      "<image x='0' y='0' href='" +
      std::string(kAnalyticRedPngDataUrl) + "'/><image x='10' y='0' width='16' href='" +
      std::string(kAnalyticRedPngDataUrl) + "'/><image x='28' y='0' height='4' href='" +
      std::string(kAnalyticRedPngDataUrl) +
      "'/><image x='34' y='0' width='auto' height='6' href='" +
      std::string(kAnalyticRedPngDataUrl) + "'/></svg>";
  SVGDocument document = ParseDocument(source);
  SVGDocument expected = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="48" height="24">
      <rect x="0" y="0" width="8" height="8" fill="red"/>
      <rect x="10" y="0" width="16" height="16" fill="red"/>
      <rect x="28" y="0" width="4" height="4" fill="red"/>
      <rect x="34" y="0" width="6" height="6" fill="red"/>
    </svg>)svg");

  Renderer renderer;
  renderer.draw(document);
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                       NormalizeSnapshot(expectedRenderer.takeSnapshot()),
                                       "png-intrinsic-image-placement",
                                       editor::tests::PixelmatchIdentityParams());
}

/// The text is red on the red image, so all builds draw the same pixels.
SVGDocument ImageTextAndGradientDocument() {
  return ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
      <linearGradient id="gradient" gradientUnits="userSpaceOnUse" x2="8"
          gradientTransform="translate(8 0)"><stop stop-color="lime"/><stop offset="1"/>
      </linearGradient>
      <g id="group"><rect id="rect" width="24" height="8" fill="url(#gradient)"/>
      <image width="8" height="8" href=")svg" +
      std::string(kAnalyticRedPngDataUrl) +
      R"svg("/><text x="2" y="6" font-size="4" fill="red">i</text></g></svg>)svg");
}

/// The crop is the painted part of the image, not the area that its attributes give.
TEST(RendererPublicApiTest, RenderElementCropsToThePaintedImage) {
  /// All views refer to string literals.
  struct Case {
    std::string_view description;
    std::string_view attributes;  ///< Position, size and placement of the image.
    Vector2i expectedSize;        ///< All pixels are red.
  };
  constexpr Case kCases[] = {
      {"intrinsic size", R"(x="3" y="5")", Vector2i(8, 8)},
      {"meet leaves the sides empty", R"(x="3" y="5" width="24" height="8")", Vector2i(8, 8)},
      {"meet at the end", R"(width="24" height="8" preserveAspectRatio="xMaxYMax")",
       Vector2i(8, 8)},
      {"slice is clipped by the viewport",
       R"(y="5" width="24" height="8" preserveAspectRatio="xMidYMid slice")", Vector2i(24, 8)},
      {"none fills the viewport", R"(width="24" height="8" preserveAspectRatio="none")",
       Vector2i(24, 8)},
      {"transform", R"svg(transform="translate(10 10) scale(2 1)" preserveAspectRatio="none")svg",
       Vector2i(16, 8)},
      {"opacity 0", R"(opacity="0")", Vector2i(0, 0)},
      {"hidden", R"(visibility="hidden")", Vector2i(0, 0)},
  };
  const std::string svgImage = SvgDataUrl(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><rect width="8" height="8" fill="red"/></svg>)svg");
  for (const std::string& href : {std::string(kAnalyticRedPngDataUrl), svgImage}) {
    for (const Case& testCase : kCases) {
      for (const std::string_view target : {"#image", "#use"}) {
        SCOPED_TRACE(testing::Message()
                     << href.substr(0, 14) << ", " << testCase.description << ", " << target);
        SVGDocument document = ParseDocument(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="32">
              <image id="image" )svg" +
            std::string(testCase.attributes) + " href=\"" + href +
            R"svg("/><use id="use" href="#image" x="30" y="2"/></svg>)svg");
        const RendererBitmap actual = NormalizeSnapshot(
            Renderer().renderElement(*document.querySelector(target), Vector2i(24, 8)).bitmap());
        ASSERT_EQ(actual.dimensions, testCase.expectedSize);
        if (!actual.empty()) {
          editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(testCase.expectedSize.x),
                                               "render-element-image",
                                               editor::tests::PixelmatchIdentityParams());
        }
      }
    }
  }
}

TEST(RendererPublicApiTest, RenderElementCropsAGroupToItsImagesAndShapes) {
  SVGDocument document =
      ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="16">
      <g id="group"><image x="4" width="8" height="8" href=")svg" +
                    std::string(kAnalyticRedPngDataUrl) +
                    R"svg("/><rect x="12" width="16" height="8" fill="red"/></g></svg>)svg");
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(
          Renderer().renderElement(*document.querySelector("#group"), Vector2i(24, 8)).bitmap()),
      AnalyticRedImage(24), "render-element-group-with-image",
      editor::tests::PixelmatchIdentityParams());
}

/// An SVG image without a size of its own fills the viewport of the element.
TEST(RendererPublicApiTest, RenderElementCropsToAnSvgImageWithoutASize) {
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="16">
      <image id="image" x="4" width="24" height="8" href=")svg" +
      SvgDataUrl(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect width="100%" height="100%" fill="red"/></svg>)svg") +
      R"svg("/></svg>)svg");
  Renderer renderer;
  const RendererBitmap actual = NormalizeSnapshot(
      renderer.renderElement(*document.querySelector("#image"), Vector2i(24, 8)).bitmap());
  editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(24), "render-element-unsized-image",
                                       editor::tests::PixelmatchIdentityParams());
}

/// The size of an SVG image can depend on a media query, which sees the viewport of the element.
TEST(RendererPublicApiTest, RenderElementCropsToAnSvgImageSizedByAMediaQuery) {
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="16">
      <image id="image" x="4" width="24" height="8" href=")svg" +
      SvgDataUrl(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <style>@media (width: 24px) { svg { width: 16px } }</style>
        <rect width="100%" height="100%" fill="red"/></svg>)svg") +
      R"svg("/></svg>)svg");
  Renderer renderer;
  const RendererBitmap actual = NormalizeSnapshot(
      renderer.renderElement(*document.querySelector("#image"), Vector2i(24, 8)).bitmap());
  editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(16), "render-element-media-image",
                                       editor::tests::PixelmatchIdentityParams());
}

/// In a build without text, the first getter that needs fonts can run after a draw.
TEST(RendererPublicApiTest, ComputedGeometryGetterKeepsTheNextDraw) {
  SVGDocument document = ImageTextAndGradientDocument();
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap expected = NormalizeSnapshot(renderer.takeSnapshot());
  EXPECT_THAT(document.querySelector("#rect")->cast<SVGRectElement>().computedSpline(),
              testing::Ne(std::nullopt));
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), expected,
                                       "computed-geometry-getter-next-draw",
                                       editor::tests::PixelmatchIdentityParams());
}

/// In a build without text, the text bounds in renderElement() are the first use of fonts.
TEST(RendererPublicApiTest, RenderElementWithTextKeepsImagesAndTheNextDraw) {
  SVGDocument document = ImageTextAndGradientDocument();
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap expected = NormalizeSnapshot(renderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(
          renderer.renderElement(*document.querySelector("#group"), Vector2i(24, 8)).bitmap()),
      expected, "render-element-with-text", editor::tests::PixelmatchIdentityParams());
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), expected,
                                       "render-element-with-text-next-draw",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, SecureDataSvgDoesNotExecuteExperimentalAnimation) {
  constexpr std::string_view kChild =
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<rect width='8' height='8' fill='red'>"
      "<set id='animation' attributeName='fill' to='blue' begin='0s' dur='1s' fill='freeze'/>"
      "</rect></svg>";
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  ParseWarningSink controlWarnings;
  auto control = parser::SVGParser::ParseSVG(kChild, controlWarnings, options);
  ASSERT_FALSE(control.hasError());
  Renderer controlRenderer;
  controlRenderer.draw(control.result());
  RendererBitmap blue = AnalyticRedImage();
  for (size_t offset = 0; offset < blue.pixels.size(); offset += 4) {
    blue.pixels[offset] = 0;
    blue.pixels[offset + 2] = 255;
  }
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(controlRenderer.takeSnapshot()), blue,
                                       "dynamic-animation-control",
                                       editor::tests::PixelmatchIdentityParams());

  for (const ProcessingMode mode : {ProcessingMode::DynamicInteractive,
                                    ProcessingMode::SecureStatic, ProcessingMode::SecureAnimated}) {
    const std::string label =
        "secure-data-static-animation-" + std::to_string(static_cast<int>(mode));
    SCOPED_TRACE(label);
    SVGDocument::Settings settings;
    settings.processingMode = mode;
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(SvgImageDocument(SvgDataUrl(kChild)), warnings,
                                              options, std::move(settings));
    ASSERT_FALSE(parsed.hasError());
    Renderer renderer;
    renderer.draw(parsed.result());
    const auto image = parsed.result().querySelector("image");
    ASSERT_TRUE(image);
    const auto* loaded = image->entityHandle().try_get<components::LoadedSVGImageComponent>();
    ASSERT_NE(loaded, nullptr);
    ASSERT_TRUE(loaded->subDocument);
    auto child = SVGDocument::CreateFromHandle(loaded->subDocument);
    const auto animation = child.querySelector("#animation");
    ASSERT_TRUE(animation);
    EXPECT_EQ(animation->type(), ElementType::Set);
    editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                         AnalyticRedImage(), label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, SecureDataSvgPreservesSameDocumentPaintReferences) {
  const std::string source = SvgImageDocument(
      SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
                 "<defs><linearGradient id='paint'><stop stop-color='red'/></linearGradient></defs>"
                 "<rect width='8' height='8' fill='url(#paint)'/></svg>"));
  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureStatic;
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  Renderer renderer;
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                       AnalyticRedImage(), "secure-data-same-document-paint",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, SecureDataSvgCannotBypassSharedParsedPayloadBudget) {
  const std::string source =
      SvgImageDocument(SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
                                  "<rect width='8' height='8' fill='red'/></svg>"));
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.parsedPayloadBytes = 65536;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureStatic;
  settings.resourceFamilyBudget = family;
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  ASSERT_FALSE(parsed.hasError());
  ASSERT_FALSE(warnings.hasWarnings());
  const auto image = parsed.result().querySelector("image");
  ASSERT_TRUE(image.has_value());
  ASSERT_FALSE(image->unsafeEntityHandle().get<components::ImageComponent>().href.empty());
  const auto kind = components::DocumentResourceFamilyBudget::Kind::ParsedPayload;
  const size_t retained = family->retainedBytes(kind);
  ASSERT_GT(retained, 0u);
  ASSERT_LT(retained, limits.parsedPayloadBytes);
  ASSERT_TRUE(family->reserve(kind, limits.parsedPayloadBytes - retained));
  SVGDocument document = std::move(parsed.result());
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  EXPECT_TRUE(warnings.hasWarnings());
  Renderer renderer;
  renderer.draw(document);
  RendererBitmap expected = AnalyticRedImage();
  std::fill(expected.pixels.begin(), expected.pixels.end(), 0);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), expected,
                                       "secure-data-family-budget",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_LE(family->retainedBytes(kind), limits.parsedPayloadBytes);
}

RendererBitmap AnalyticHalfRedImage(bool firstAdmitted) {
  RendererBitmap expected = AnalyticRedImage(16);
  const size_t transparentStart = firstAdmitted ? 32 : 0;
  for (size_t row = 0; row < 8; ++row) {
    std::fill_n(expected.pixels.begin() + row * expected.rowBytes + transparentStart, 32, 0);
  }
  return expected;
}

void CompareAdmittedDataImage(const RendererBitmap& actual, bool firstAdmitted,
                              std::string_view label) {
  editor::tests::CompareBitmapToBitmap(actual, AnalyticHalfRedImage(firstAdmitted), label,
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, SecureDataImageOracleRejectsWrongColorAndExtraAlpha) {
  RendererBitmap wrongColor = AnalyticHalfRedImage(true);
  wrongColor.pixels[0] = 0;
  EXPECT_NONFATAL_FAILURE(
      CompareAdmittedDataImage(wrongColor, true, "secure-data-oracle-wrong-color"),
      "pixels differ");
  RendererBitmap extraAlpha = AnalyticHalfRedImage(true);
  extraAlpha.pixels[35] = 128;
  EXPECT_NONFATAL_FAILURE(
      CompareAdmittedDataImage(extraAlpha, true, "secure-data-oracle-extra-alpha"),
      "pixels differ");
}

TEST(RendererPublicApiTest, SecureDataSvgSharesDecodedBudgetAndCachedImageOwnership) {
  for (const bool reuseChild : {false, true}) {
    SCOPED_TRACE(reuseChild);
    const std::string child = SvgImageDocument(kAnalyticRedPngDataUrl);
    const std::string firstUrl = SvgDataUrl(child);
    const std::string secondUrl = SvgDataUrl(reuseChild ? child : child + " ");
    const std::string source =
        "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='8'>"
        "<image id='first' width='8' height='8' href='" +
        firstUrl +
        "'/>"
        "<image x='8' width='8' height='8' href='" +
        secondUrl + "'/></svg>";
    components::DocumentResourceFamilyBudget::Limits limits;
    limits.decodedImageBytes = 256;
    auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
    SVGDocument::Settings settings;
    settings.processingMode = ProcessingMode::SecureStatic;
    settings.resourceFamilyBudget = family;
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                              std::move(settings));
    ASSERT_FALSE(parsed.hasError());
    SVGDocument document = std::move(parsed.result());
    Renderer renderer;
    renderer.draw(document);
    const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
    EXPECT_EQ(family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::DecodedImage),
              256u);
    if (reuseChild) {
      editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(16),
                                           "secure-data-cached-family-image",
                                           editor::tests::PixelmatchIdentityParams());
    } else {
      const auto first = document.querySelector("#first");
      ASSERT_TRUE(first.has_value());
      const auto* childImage =
          first->unsafeEntityHandle().try_get<components::LoadedSVGImageComponent>();
      ASSERT_NE(childImage, nullptr);
      SVGDocument childDocument = SVGDocument::CreateFromHandle(childImage->subDocument);
      const auto raster = childDocument.querySelector("image");
      ASSERT_TRUE(raster.has_value());
      const auto* loaded = raster->unsafeEntityHandle().try_get<components::LoadedImageComponent>();
      ASSERT_NE(loaded, nullptr);
      CompareAdmittedDataImage(actual, loaded->image.has_value(), "secure-data-family-one-image");
    }
  }
}

TEST(RendererPublicApiTest, ExternalUseInheritsHostFillWithoutExternalAncestors) {
  const ExternalUseRenderResult actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="external.svg#tile" fill="#0000ff"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" fill="#ff0000">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(0, 0, 255, 255));

  SVGDocument expectedDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="#0000ff"/>
      </svg>)svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  editor::tests::CompareBitmapToBitmap(
      actual.bitmap, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseNamedGifRendersOnlySvgContent) {
  const ExternalUseRenderResult actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="image.gif#tile"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <g id="tile"><script>marker()</script>
          <frame xmlns="http://www.w3.org/1999/xhtml" src="javascript:marker()"/>
          <rect width="8" height="8" fill="red"/>
        </g>
      </svg>)svg",
      ProcessingMode::SecureStatic, "image.gif");
  ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());
  EXPECT_THAT(actual.requests, ElementsAre("image.gif"));
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(255, 0, 0, 255));

  SVGDocument expectedDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="red"/>
      </svg>)svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  editor::tests::CompareBitmapToBitmap(
      actual.bitmap, NormalizeSnapshot(expectedRenderer.takeSnapshot()),
      "gif_named_svg_active_markup_projection", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseCachedFragmentsInheritIndependently) {
  const ExternalUseRenderResult actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="external.svg#tile" fill="#ff0000"/>
        <use href="external.svg#tile" x="8" fill="#0000ff"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" fill="#00ff00">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(actual.bitmap, 12, 4), test::Rgba(0, 0, 255, 255));

  SVGDocument expectedDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="8" height="8" fill="#ff0000"/>
        <rect x="8" width="8" height="8" fill="#0000ff"/>
      </svg>)svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  editor::tests::CompareBitmapToBitmap(
      actual.bitmap, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

// Two uses of one external symbol resolve `var()` sizes, theirs or the symbol's, on their own.
TEST(RendererPublicApiTest, ExternalUsesOfOneSymbolUseTheirOwnVariables) {
  struct Case {
    std::string_view description;
    std::string_view useSize;
    std::string_view symbolSize;
  };
  constexpr std::string_view kVariableSize = R"svg(width="var(--w)" height="8")svg";
  for (const Case& testCase :
       {Case{"variable on the use", kVariableSize, ""}, Case{"on the symbol", "", kVariableSize}}) {
    SCOPED_TRACE(testCase.description);
    const std::string useStart = R"svg(<use href="external.svg#tile" )svg";
    const ExternalUseRenderResult actual = RenderExternalUse(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">)svg" + useStart +
            std::string(testCase.useSize) + R"svg( style="--w: 2"/>)svg" + useStart +
            std::string(testCase.useSize) + R"svg( x="8" style="--w: 6"/></svg>)svg",
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><symbol id="tile" )svg" +
            std::string(testCase.symbolSize) +
            R"svg( viewBox="0 0 1 1" preserveAspectRatio="none">
              <rect width="1" height="1" fill="blue"/></symbol></svg>)svg");
    ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());

    SVGDocument expectedDocument = ParseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
          <rect width="2" height="8" fill="blue"/><rect x="8" width="6" height="8" fill="blue"/>
        </svg>)svg");
    Renderer expectedRenderer;
    expectedRenderer.draw(expectedDocument);
    editor::tests::CompareBitmapToBitmap(
        actual.bitmap, NormalizeSnapshot(expectedRenderer.takeSnapshot()),
        "external_uses_of_one_symbol_own_variables", editor::tests::PixelmatchIdentityParams());
  }
}

// SVG 2 section 5.5: an instance holds a copy of an inner `<use>`, so that `<use>` still gives the
// external symbol its viewport.
TEST(RendererPublicApiTest, ExternalUseInsideAnotherInstanceKeepsItsSize) {
  /// All views refer to string literals.
  struct Case {
    std::string_view description;
    std::string_view host;
    std::string_view expected;
  };
  constexpr std::string_view kSquare = R"svg(<rect width="16" height="16" fill="white"/>)svg";
  const Case cases[] = {
      {"use of a use",
       R"svg(<defs><use id="e" href="external.svg#s" width="16" height="16"/></defs>
         <use href="#e"/>)svg",
       kSquare},
      {"use of a group",
       R"svg(<defs><g id="e"><use href="external.svg#s" width="16" height="16"/></g></defs>
         <use href="#e"/>)svg",
       kSquare},
      {"pattern content",
       R"svg(<defs><pattern id="p" patternUnits="userSpaceOnUse" width="64" height="32">
           <use href="external.svg#s" width="16" height="16"/></pattern></defs>
         <rect width="64" height="32" fill="url(#p)"/>)svg",
       kSquare},
      {"marker content",
       R"svg(<defs><marker id="m" markerUnits="userSpaceOnUse" markerWidth="64" markerHeight="32">
           <use href="external.svg#s" width="16" height="16"/></marker></defs>
         <path d="M0 0H1" marker-start="url(#m)"/>)svg",
       kSquare},
      {"mask content",
       R"svg(<defs><mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="32">
           <use href="external.svg#s" width="16" height="16"/></mask></defs>
         <rect width="64" height="32" fill="white" mask="url(#m)"/>)svg",
       kSquare},
      {"font-relative size of each instance",
       R"svg(<defs><use id="e" href="external.svg#s" width="2em" height="2em"/></defs>
         <use href="#e" font-size="4"/><use href="#e" x="32" font-size="10"/>)svg",
       R"svg(<rect width="8" height="8" fill="white"/>
         <rect x="32" width="20" height="20" fill="white"/>)svg"},
      {"variable of each instance",
       R"svg(<defs><use id="e" href="external.svg#s" width="var(--w)" height="var(--w)"/></defs>
         <use href="#e" style="--w: 8"/><use href="#e" x="32" style="--w: 20"/>)svg",
       R"svg(<rect width="8" height="8" fill="white"/>
         <rect x="32" width="20" height="20" fill="white"/>)svg"},
  };
  const auto document = [](std::string_view content) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="32">)svg" +
           std::string(content) + "</svg>";
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.description);
    const ExternalUseRenderResult actual = RenderExternalUse(
        document(testCase.host),
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><symbol id="s" viewBox="0 0 2 2">
          <rect width="2" height="2" fill="white"/></symbol></svg>)svg");
    ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());
    SVGDocument expectedDocument = ParseDocument(document(testCase.expected));
    Renderer expectedRenderer;
    expectedRenderer.draw(expectedDocument);
    editor::tests::CompareBitmapToBitmap(
        actual.bitmap, NormalizeSnapshot(expectedRenderer.takeSnapshot()),
        "external_use_inside_another_instance", editor::tests::PixelmatchIdentityParams());
  }
}

// A percentage on an external `<use>` refers to the viewport of that `<use>`, also in content that
// is drawn in an offscreen branch.
TEST(RendererPublicApiTest, ExternalUsePercentageFollowsTheNestedViewport) {
  /// All views refer to string literals.
  struct Case {
    std::string_view description;
    std::string_view content;
  };
  const Case cases[] = {
      {"direct", R"svg(<use href="external.svg#s" width="50%" height="50%"/>)svg"},
      {"group outside the viewport", R"svg(<use href="#outside"/>)svg"},
      {"pattern", R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="200" height="100">
           <use href="external.svg#s" width="50%" height="50%"/></pattern>
         <rect width="200" height="100" fill="url(#c)"/>)svg"},
      {"mask", R"svg(<mask id="c" maskUnits="userSpaceOnUse" x="0" y="0" width="200" height="100">
           <use href="external.svg#s" width="50%" height="50%"/></mask>
         <rect width="200" height="100" fill="white" mask="url(#c)"/>)svg"},
      {"marker", R"svg(<marker id="c" markerUnits="userSpaceOnUse" markerWidth="200"
             markerHeight="100"><use href="external.svg#s" width="50%" height="50%"/></marker>
         <path d="M0 0H1" marker-start="url(#c)"/>)svg"},
      {"feImage", R"svg(<defs><g id="c"><use href="external.svg#s" width="50%" height="50%"/></g>
           <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="200" height="100"
             color-interpolation-filters="sRGB"><feImage href="#c"/></filter></defs>
         <rect width="200" height="100" filter="url(#f)"/>)svg"},
  };
  const auto document = [](std::string_view content) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs><g id="outside"><use href="external.svg#s" width="50%" height="50%"/></g></defs>
      <svg width="100" height="50" overflow="visible">)svg" +
           std::string(content) + "</svg></svg>";
  };
  SVGDocument expectedDocument =
      ParseDocument(document(R"svg(<rect width="50" height="25" fill="white"/>)svg"));
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.description);
    const ExternalUseRenderResult actual =
        RenderExternalUse(document(testCase.content),
                          R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <symbol id="s" viewBox="0 0 2 2" preserveAspectRatio="none">
          <rect width="2" height="2" fill="white"/></symbol></svg>)svg");
    ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());
    editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external_use_percentage",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// Inside an instance, a percentage on an external `<use>` refers to the viewport of the instance.
TEST(RendererPublicApiTest, ExternalUsePercentageFollowsTheInstance) {
  /// All views refer to string literals.
  struct Case {
    std::string_view description;
    std::string_view open;
    std::string_view close;
  };
  constexpr Case kCases[] = {
      {"direct", "", ""},
      {"pattern", R"svg(<pattern id="c" patternUnits="userSpaceOnUse" width="64" height="64">)svg",
       R"svg(</pattern><rect width="64" height="64" fill="url(#c)"/>)svg"},
      {"mask", R"svg(<mask id="c" maskUnits="userSpaceOnUse" width="64" height="64">)svg",
       R"svg(</mask><rect width="64" height="64" fill="white" mask="url(#c)"/>)svg"},
      {"marker", R"svg(<marker id="c" markerUnits="userSpaceOnUse" markerWidth="64"
         markerHeight="64">)svg",
       R"svg(</marker><path d="M0 0H1" marker-start="url(#c)"/>)svg"},
      {"feImage", R"svg(<defs><g id="c">)svg", R"svg(</g>
         <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="64" height="64"
           color-interpolation-filters="sRGB"><feImage href="#c"/></filter></defs>
         <rect width="64" height="64" filter="url(#f)"/>)svg"},
  };
  const auto document = [](std::string_view content) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <defs><symbol id="a" overflow="visible">
        <use href="external.svg#s" width="50%" height="25%"/></symbol></defs>)svg" +
           std::string(content) + "</svg>";
  };
  SVGDocument expectedDocument =
      ParseDocument(document(R"svg(<rect width="20" height="10" fill="white"/>)svg"));
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(expected.pixels, testing::Contains(testing::Ne(0))) << "nothing is drawn";
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.description);
    const ExternalUseRenderResult actual = RenderExternalUse(
        document(std::string(testCase.open) + R"svg(<use href="#a" width="40" height="40"/>)svg" +
                 std::string(testCase.close)),
        R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <symbol id="s" viewBox="0 0 2 2" preserveAspectRatio="none">
          <rect width="2" height="2" fill="white"/></symbol></svg>)svg");
    ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());
    editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external_use_in_instance",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, ExternalUseExplicitAndContextPaintOverrideInheritedFill) {
  const ExternalUseRenderResult actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="external.svg#explicit" fill="#0000ff"/>
        <use href="external.svg#context" x="8" fill="#0000ff"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" fill="#ff0000">
        <rect id="explicit" width="8" height="8" fill="#00ff00"/>
        <rect id="context" width="8" height="8" fill="context-fill"/>
      </svg>)svg");
  ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actual.bitmap, 12, 4), test::Rgba(0, 0, 255, 255));
}

struct ExternalUseFixture {
  SVGDocument document;
  std::shared_ptr<SVGDocumentHandle> child;
  std::shared_ptr<std::vector<std::string>> requests;
  std::shared_ptr<components::DocumentResourceFamilyBudget> family;
};

/// Retains a deterministic secure child for source/cached-state lifetime assertions.
ExternalUseFixture MakeExternalUseFixture(
    std::string_view host, std::string_view resource,
    std::shared_ptr<components::DocumentResourceFamilyBudget> family =
        std::make_shared<components::DocumentResourceFamilyBudget>(),
    ProcessingMode childMode = ProcessingMode::SecureStatic) {
  auto child = std::make_shared<SVGDocumentHandle>();
  auto requests = std::make_shared<std::vector<std::string>>();
  SVGDocument::Settings settings;
  settings.resourceFamilyBudget = family;
  settings.resourceLoader = std::make_unique<ExternalUseResourceLoader>(resource, requests);
  settings.svgParseCallback = [child, family, childMode](
                                  const std::vector<uint8_t>& bytes,
                                  ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    SVGDocument::Settings childSettings;
    childSettings.processingMode = childMode;
    childSettings.resourceFamilyBudget = family;
    auto parsed = parser::SVGParser::ParseSVG(
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), warnings,
        parser::SVGParser::Options(), std::move(childSettings));
    if (parsed.hasError()) {
      return std::nullopt;
    }
    *child = parsed.result().handle();
    return *child;
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(host, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  if (parsed.hasError()) {
    ADD_FAILURE() << parsed.error();
    return {SVGDocument(), child, requests, family};
  }
  return {std::move(parsed.result()), child, requests, family};
}

RendererBitmap RenderPublicDocument(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return NormalizeSnapshot(renderer.takeSnapshot());
}

RendererBitmap RenderInlineDocument(std::string_view svgSource) {
  SVGDocument document = ParseDocument(svgSource);
  return RenderPublicDocument(document);
}

/// A document of 32x32 units with \p content, where `SQUARE` stands for a blue square of 8x8 units
/// and `SIZE` for \p size.
std::string DocumentWithUses(std::string_view content, std::string_view size = "") {
  std::string result(content);
  const auto replaceAll = [&result](std::string_view name, std::string_view value) {
    for (std::size_t at = result.find(name); at != std::string::npos; at = result.find(name)) {
      result.replace(at, name.size(), value);
    }
  };
  replaceAll("SQUARE", R"(<rect width="8" height="8" fill="blue"/>)");
  replaceAll("SIZE", size);
  return R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">)" + result + "</svg>";
}

constexpr std::string_view kUseSizes[] = {"", R"(width="50%" height="50%")"};

// SVG 2 section 5.6: a `<use>` that refers to an element around it, also through another `<use>`,
// is in error. In the last two cases the square is in the target, so that a copy too many would be
// painted beside it. The others only check that the document is drawn.
TEST(RendererPublicApiTest, RecursiveUsesInMarkupPaintNothing) {
  /// All views refer to string literals.
  struct Case {
    std::string_view description;
    std::string_view content;
  };
  constexpr Case kCases[] = {
      {"a use of itself", R"(SQUARE<use id="a" href="#a" x="8" SIZE/>)"},
      {"two uses of each other",
       R"(SQUARE<use id="a" href="#b" x="8" SIZE/><use id="b" href="#a" y="8" SIZE/>)"},
      {"a use of a group with a use of it",
       R"(SQUARE<g id="g"><use href="#b" x="8" SIZE/></g><use id="b" href="#g" y="8" SIZE/>)"},
      {"a use in its own target", R"(<g id="g">SQUARE<use href="#g" x="8" SIZE/></g>)"},
      {"a use in its own svg", R"(<svg id="s">SQUARE<use href="#s" x="8" SIZE/></svg>)"},
  };
  const RendererBitmap square = RenderInlineDocument(DocumentWithUses("SQUARE"));
  ASSERT_THAT(test::CountNonTransparentPixels(square), testing::Eq(64u));
  for (const Case& testCase : kCases) {
    for (const std::string_view size : kUseSizes) {
      SCOPED_TRACE(std::string(testCase.description) + " " + std::string(size));
      editor::tests::CompareBitmapToBitmap(
          RenderInlineDocument(DocumentWithUses(testCase.content, size)), square,
          "recursive_uses_in_markup", editor::tests::PixelmatchIdentityParams());
    }
  }
}

// The same after an edit makes the reference of a drawn `<use>` recursive.
TEST(RendererPublicApiTest, UsesThatAnEditMakesRecursivePaintNothing) {
  const RendererBitmap square = RenderInlineDocument(DocumentWithUses("SQUARE"));
  const RendererBitmap threeSquares = RenderInlineDocument(
      DocumentWithUses(R"(SQUARE<rect x="8" width="8" height="16" fill="blue"/>)"));
  for (const std::string_view size : kUseSizes) {
    SCOPED_TRACE(size);
    SVGDocument document = ParseDocument(DocumentWithUses(
        R"(<symbol id="s">SQUARE</symbol>SQUARE<g id="g"><use id="a" href="#s" x="8" SIZE/></g>
           <use id="b" href="#g" y="8" SIZE/>)",
        size));
    Renderer renderer;
    const auto draw = [&] {
      renderer.draw(document);
      return NormalizeSnapshot(renderer.takeSnapshot());
    };
    editor::tests::CompareBitmapToBitmap(draw(), threeSquares, "uses_before_the_edit",
                                         editor::tests::PixelmatchIdentityParams());
    document.querySelector("#a")->setAttribute("href", "#b");
    editor::tests::CompareBitmapToBitmap(draw(), square, "uses_after_the_edit",
                                         editor::tests::PixelmatchIdentityParams());
    document.querySelector("#a")->setAttribute("href", "#s");
    editor::tests::CompareBitmapToBitmap(draw(), threeSquares, "uses_after_the_second_edit",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// A `<use>` that refers to a `<use>` without a target paints nothing.
TEST(RendererPublicApiTest, UsesWithoutAnInstancePaintNothing) {
  const RendererBitmap square = RenderInlineDocument(DocumentWithUses("SQUARE"));
  for (const std::string_view size : kUseSizes) {
    SCOPED_TRACE(size);
    editor::tests::CompareBitmapToBitmap(
        RenderInlineDocument(DocumentWithUses(
            R"(SQUARE<use href="#b" x="8" SIZE/><use id="b" href="#missing" y="8" SIZE/>)", size)),
        square, "uses_without_an_instance", editor::tests::PixelmatchIdentityParams());
  }
}

// The same after an edit removes the target of the second `<use>`.
TEST(RendererPublicApiTest, UsesThatLoseTheirInstancePaintNothing) {
  const RendererBitmap square = RenderInlineDocument(DocumentWithUses("SQUARE"));
  const RendererBitmap threeSquares = RenderInlineDocument(
      DocumentWithUses(R"(SQUARE<rect y="8" width="16" height="8" fill="blue"/>)"));
  for (const std::string_view size : kUseSizes) {
    SCOPED_TRACE(size);
    SVGDocument document = ParseDocument(DocumentWithUses(
        R"(<symbol id="s">SQUARE</symbol>SQUARE<use href="#b" x="8" SIZE/>
           <use id="b" href="#s" y="8" SIZE/>)",
        size));
    Renderer renderer;
    const auto draw = [&] {
      renderer.draw(document);
      return NormalizeSnapshot(renderer.takeSnapshot());
    };
    editor::tests::CompareBitmapToBitmap(draw(), threeSquares, "uses_before_the_removal",
                                         editor::tests::PixelmatchIdentityParams());
    document.querySelector("#s")->remove();
    editor::tests::CompareBitmapToBitmap(draw(), square, "uses_after_the_removal",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, ExternalUseInsideAnotherInstanceFollowsEdits) {
  ExternalUseFixture fixture = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="32">
        <defs><use id="e" href="external.svg#s" width="16" height="16"/></defs>
        <use id="outer" href="#e"/></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><symbol id="s" viewBox="0 0 2 2">
        <rect width="2" height="2" fill="blue"/></symbol></svg>)svg");
  const auto renderSquare = [](std::string_view size) {
    return RenderInlineDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="32"><rect width=")svg" +
        std::string(size) + R"svg(" height=")svg" + std::string(size) +
        R"svg(" fill="blue"/></svg>)svg");
  };
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(fixture.document), renderSquare("16"),
                                       "external_use_first_frame",
                                       editor::tests::PixelmatchIdentityParams());

  SVGElement inner = *fixture.document.querySelector("#e");
  inner.setAttribute("width", "8");
  inner.setAttribute("height", "8");
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(fixture.document), renderSquare("8"),
                                       "external_use_size_edit",
                                       editor::tests::PixelmatchIdentityParams());

  inner.setAttribute("width", "2em");
  inner.setAttribute("height", "2em");
  fixture.document.querySelector("#outer")->setAttribute("font-size", "12");
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(fixture.document), renderSquare("24"),
                                       "external_use_font_edit",
                                       editor::tests::PixelmatchIdentityParams());
}

// SVG 2 section 5.5: each instance has its own viewport, which percentages in it refer to.
TEST(RendererPublicApiTest, ExternalUsesOfOneSymbolResolvePercentagesOnTheirOwn) {
  /// All views refer to string literals.
  struct Case {
    std::string_view description;
    std::string_view uses;
    std::string_view expected;
  };
  const Case cases[] = {
      {"small, then large",
       R"svg(<use href="external.svg#s" width="4" height="8"/>
         <use href="external.svg#s" y="16" width="12" height="8"/>)svg",
       R"svg(<rect width="2" height="8" fill="blue"/>
         <rect y="16" width="6" height="8" fill="blue"/>)svg"},
      {"large, then small",
       R"svg(<use href="external.svg#s" width="12" height="8"/>
         <use href="external.svg#s" y="16" width="4" height="8"/>)svg",
       R"svg(<rect width="6" height="8" fill="blue"/>
         <rect y="16" width="2" height="8" fill="blue"/>)svg"},
      {"other fill and size",
       R"svg(<use href="external.svg#inherit" width="12" height="8" fill="blue"/>
         <use href="external.svg#inherit" y="16" width="4" height="8" fill="red"/>)svg",
       R"svg(<rect width="6" height="8" fill="blue"/>
         <rect y="16" width="2" height="8" fill="red"/>)svg"},
      {"another symbol in between",
       R"svg(<use href="external.svg#s" width="12" height="8"/>
         <use href="external.svg#other" x="16" width="4" height="4"/>
         <use href="external.svg#s" y="16" width="12" height="8"/>)svg",
       R"svg(<rect width="6" height="8" fill="blue"/><rect x="16" width="4" height="4" fill="red"/>
         <rect y="16" width="6" height="8" fill="blue"/>)svg"},
      {"use inside the symbol",
       R"svg(<use href="external.svg#nested" width="12" height="8"/>
         <use href="external.svg#nested" y="16" width="4" height="8"/>)svg",
       R"svg(<rect width="6" height="8" fill="blue"/>
         <rect y="16" width="2" height="8" fill="blue"/>)svg"},
  };
  const auto document = [](std::string_view content) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">)svg" +
           std::string(content) + "</svg>";
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.description);
    constexpr std::string_view kExternal = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <symbol id="s"><rect width="50%" height="100%" fill="blue"/></symbol>
        <symbol id="inherit"><rect width="50%" height="100%"/></symbol>
        <symbol id="other"><rect width="100%" height="100%" fill="red"/></symbol>
        <defs><rect id="half" width="50%" height="100%" fill="blue"/></defs>
        <symbol id="nested"><use href="#half"/></symbol>
      </svg>)svg";
    auto fixture = MakeExternalUseFixture(document(testCase.uses), kExternal);
    const RendererBitmap expected = RenderInlineDocument(document(testCase.expected));
    for (const std::string_view frame : {"first frame", "second frame"}) {
      SCOPED_TRACE(frame);
      editor::tests::CompareBitmapToBitmap(RenderPublicDocument(fixture.document), expected,
                                           "external_uses_of_one_symbol_percentages",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// SVG 2 section 5.5: the size of a `<use>` overrides that of the `<svg>` it references, whose
// `viewBox`, `x` and `y` then apply, also when that `<svg>` is the root of its file.
TEST(RendererPublicApiTest, ExternalUseOfARootSvgDrawsItLikeANestedOne) {
  constexpr std::string_view kContent =
      R"svg(<rect width="50%" height="16" fill="blue"/>
        <rect x="8" y="24" width="4" height="4" fill="none" stroke="red" stroke-width="2"
            vector-effect="non-scaling-stroke"/>)svg";
  /// All views refer to string literals.
  struct Root {
    std::string_view description;
    std::string_view attributes;
    std::string_view width;   ///< Of the root, if the `<use>` has none.
    std::string_view height;  ///< Of the root, if the `<use>` has none.
  };
  const Root roots[] = {
      {"no viewBox", "", "32", "32"},
      {"viewBox", R"(viewBox="0 0 32 32")", "32", "32"},
      {"viewBox of another size", R"(viewBox="0 0 64 64")", "32", "32"},
      {"viewBox with an origin", R"(viewBox="4 8 32 32")", "32", "32"},
      {"viewBox, stretched", R"(viewBox="0 0 32 32" preserveAspectRatio="none")", "32", "24"},
      {"position", R"(x="4" y="8")", "32", "32"},
      {"position and viewBox", R"(x="4" y="8" viewBox="0 0 32 32")", "32", "32"},
      {"overflow", R"(x="4" y="8" overflow="visible")", "16", "16"},
      {"translation", R"svg(x="4" viewBox="0 0 32 32" transform="translate(2 4)")svg", "32", "32"},
      {"no size", R"(viewBox="0 0 32 32")", "", ""},
      {"size in percent", R"(viewBox="0 0 32 32")", "10%", "50%"},
  };
  struct Size {
    std::string_view width;
    std::string_view height;
  };
  constexpr Size kSizes[] = {{"", ""},   {"16", "16"}, {"16", ""},
                             {"", "16"}, {"48", "24"}, {"0", "16"}};
  const auto size = [](std::string_view width, std::string_view height) {
    return (width.empty() ? "" : " width=\"" + std::string(width) + "\"") +
           (height.empty() ? "" : " height=\"" + std::string(height) + "\"");
  };
  constexpr std::string_view kSvg = R"(<svg xmlns="http://www.w3.org/2000/svg")";
  for (const Root& root : roots) {
    const std::string external = std::string(kSvg) + " id=\"s\" " + std::string(root.attributes) +
                                 size(root.width, root.height) + ">" + std::string(kContent) +
                                 "</svg>";
    // One `<use>` for each size, drawn from one file.
    std::string uses;
    std::string expected;
    for (std::size_t i = 0; i < std::size(kSizes); ++i) {
      const auto& [width, height] = kSizes[i];
      const std::string place = "<g transform=\"translate(" + std::to_string(i * 64) + " 0)\">";
      uses += place + "<use href=\"external.svg#s\"" + size(width, height) + "/></g>";
      expected += place + "<svg " + std::string(root.attributes) +
                  size(width.empty() ? root.width : width, height.empty() ? root.height : height) +
                  ">" + std::string(kContent) + "</svg></g>";
    }
    // The position of a `<use>` moves the viewport too.
    uses += R"(<use href="external.svg#s" x="386" y="4" width="16" height="16"/>)";
    expected += "<g transform=\"translate(386 4)\"><svg " + std::string(root.attributes) +
                size("16", "16") + ">" + std::string(kContent) + "</svg></g>";
    const std::string host = std::string(kSvg) + size("448", "64") + ">";
    auto fixture = MakeExternalUseFixture(host + uses + "</svg>", external);
    const RendererBitmap nested = RenderInlineDocument(host + expected + "</svg>");
    Renderer renderer;
    for (const std::string_view frame : {"first frame", "second frame"}) {
      SCOPED_TRACE(std::string(root.description) + ", " + std::string(frame));
      renderer.draw(fixture.document);
      editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), nested,
                                           "external_use_of_a_root_svg",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// The bounds of a `<use>` that references a root `<svg>` follow the `viewBox`, `x` and `y` of that
// `<svg>`, as the drawing does. They place the region of a filter and a clip path.
TEST(RendererPublicApiTest, ExternalUseOfARootSvgHasTheBoundsOfANestedOne) {
  /// All views refer to string literals.
  struct Root {
    std::string_view description;
    std::string_view attributes;
    std::string_view rect;
  };
  constexpr Root kRoots[] = {
      {"scaled up", R"(viewBox="0 0 4 4")", R"(width="4" height="4")"},
      {"scaled down", R"(viewBox="0 0 64 64")", R"(width="64" height="32")"},
      {"position", R"(x="4" y="8")", R"(width="8" height="8")"},
      {"position and viewBox", R"(x="4" y="8" viewBox="2 0 8 8")", R"(x="4" width="4" height="4")"},
  };
  constexpr std::string_view kEffects[] = {R"svg(filter="url(#f)")svg",
                                           R"svg(clip-path="url(#c)")svg"};
  const auto document = [](const std::string& content) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="48" height="48"><defs>
        <filter id="f"><feFlood flood-color="blue"/></filter>
        <clipPath id="c" clipPathUnits="objectBoundingBox"><rect width=".5" height=".5"/></clipPath>
        </defs><g transform="translate(8 8)">)svg" +
           content + "</g></svg>";
  };
  for (const Root& root : kRoots) {
    const std::string content = "<rect " + std::string(root.rect) + R"( fill="lime"/></svg>)";
    const std::string external = R"(<svg xmlns="http://www.w3.org/2000/svg" id="s" width="4" )" +
                                 (R"(height="4" )" + std::string(root.attributes)) + ">" + content;
    for (const std::string_view effect : kEffects) {
      if (effect.starts_with("filter") &&
          !ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
        continue;
      }
      SCOPED_TRACE(std::string(root.description) + ", " + std::string(effect));
      const std::string open = "<g " + std::string(effect) + ">";
      const RendererBitmap nested =
          RenderInlineDocument(document(open + R"(<svg width="16" height="16" )" +
                                        std::string(root.attributes) + ">" + content + "</g>"));
      constexpr std::string_view kUse = R"(<use href="external.svg#s" width="16" height="16")";
      const std::string uses[] = {
          std::string(kUse) + " " + std::string(effect) + "/>",
          open + std::string(kUse) + "/></g>",
      };
      for (const std::string& use : uses) {
        SCOPED_TRACE(use);
        auto fixture = MakeExternalUseFixture(document(use), external);
        editor::tests::CompareBitmapToBitmap(RenderPublicDocument(fixture.document), nested,
                                             "bounds_of_a_root_svg",
                                             editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

// An edit of the `viewBox` of a root `<svg>` moves the content of the `<use>` in the next frame.
TEST(RendererPublicApiTest, ExternalUseOfARootSvgFollowsItsViewBox) {
  constexpr std::string_view kRect = R"svg(<rect width="16" height="8" fill="blue"/></svg>)svg";
  const auto root = [&](std::string_view size, std::string_view viewBox) {
    return R"(<svg xmlns="http://www.w3.org/2000/svg" id="s" )" + std::string(size) +
           " viewBox=\"" + std::string(viewBox) + "\">" + std::string(kRect);
  };
  constexpr std::string_view kHost =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">)";
  auto fixture = MakeExternalUseFixture(
      std::string(kHost) + R"(<use href="external.svg#s" width="32" height="32"/></svg>)",
      root(R"(width="16" height="16")", "0 0 16 16"));
  Renderer renderer;
  for (const std::string_view viewBox : {"0 0 16 16", "0 0 32 32", "8 0 16 16"}) {
    SCOPED_TRACE(viewBox);
    if (fixture.child != nullptr && *fixture.child != nullptr) {
      SVGDocument::CreateFromHandle(*fixture.child).svgElement().setAttribute("viewBox", viewBox);
    }
    renderer.draw(fixture.document);
    editor::tests::CompareBitmapToBitmap(
        NormalizeSnapshot(renderer.takeSnapshot()),
        RenderInlineDocument(std::string(kHost) + root(R"(width="32" height="32")", viewBox) +
                             "</svg>"),
        "edited_root_view_box", editor::tests::PixelmatchIdentityParams());
  }
}

// CSS Transforms 1 section 6: percentages in `transform` and `transform-origin` refer to the
// nearest SVG viewport. A `<use>` places the element it references in the viewport around the
// `<use>`, also when that element is in another file.
TEST(RendererPublicApiTest, ExternalUseTransformsARootInTheViewportOfTheUse) {
  constexpr std::string_view kSvg = R"(<svg xmlns="http://www.w3.org/2000/svg")";
  /// Refers to string literals.
  constexpr std::string_view kTransforms[] = {
      R"svg(transform="scale(.5)")svg",
      R"svg(transform="rotate(90)")svg",
      R"svg(transform="translate(4 8)")svg",
      R"svg(transform="scale(.5)" transform-origin="0 0")svg",
      R"svg(transform="scale(.5)" transform-origin="25% 75%")svg",
      R"svg(transform="scale(.5)" viewBox="0 0 16 16")svg",
      R"svg(transform="scale(.5)" x="4" y="8")svg",
      R"svg(style="transform: translate(25%, 50%)")svg",
  };
  /// All views refer to string literals.
  struct Target {
    std::string_view description;
    std::string_view open;   ///< Before the `<svg>` in the external file.
    std::string_view close;  ///< After the `<svg>` in the external file.
  };
  constexpr Target kTargets[] = {
      {"root", "", ""},
      {"nested in a root of 32x32", R"( width="32" height="32">)", "</svg>"},
      {"nested in a root without a size", ">", "</svg>"},
  };
  // The viewports around the uses are 64x64, 32x24 and 128x128 units, and the uses share one file.
  const auto uses = [](std::string_view href) {
    const std::string use = "<use href=\"" + std::string(href) + "\"";
    return "<svg width=\"64\" height=\"64\">" + use +
           "/></svg><svg x=\"64\" width=\"32\" height=\"24\" overflow=\"visible\">" + use +
           " width=\"32\" height=\"32\"/></svg><svg x=\"128\" width=\"64\" height=\"64\" " +
           "viewBox=\"0 0 128 128\">" + use + " x=\"8\" width=\"16\" height=\"16\"/></svg>";
  };
  const auto host = [&](const std::string& content) {
    return std::string(kSvg) + R"( width="192" height="64">)" + content + "</svg>";
  };
  for (const Target& target : kTargets) {
    for (const std::string_view transform : kTransforms) {
      const std::string element = std::string(kSvg) + R"( id="s" width="32" height="32" )" +
                                  std::string(transform) +
                                  R"(><rect width="16" height="8" fill="blue"/></svg>)";
      const std::string external =
          (target.open.empty() ? "" : std::string(kSvg) + std::string(target.open)) + element +
          std::string(target.close);
      auto fixture = MakeExternalUseFixture(host(uses("external.svg#s")), external);
      const RendererBitmap sameDocument =
          RenderInlineDocument(host("<defs>" + element + "</defs>" + uses("#s")));
      ASSERT_THAT(test::CountNonTransparentPixels(sameDocument), testing::Gt(0u));
      Renderer renderer;
      for (const std::string_view frame : {"first frame", "second frame"}) {
        SCOPED_TRACE(std::string(target.description) + ", " + std::string(transform) + ", " +
                     std::string(frame));
        renderer.draw(fixture.document);
        editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                             sameDocument, "transform_of_an_external_root",
                                             editor::tests::PixelmatchIdentityParams());
      }
    }
  }
  // The default origin is the middle of the viewport, 32,32.
  auto fixture = MakeExternalUseFixture(
      std::string(kSvg) + R"( width="64" height="64"><use href="external.svg#s"/></svg>)",
      std::string(kSvg) + R"svg( id="s" width="32" height="32" transform="scale(.5)">
          <rect width="16" height="8" fill="blue"/></svg>)svg");
  editor::tests::CompareBitmapToBitmap(
      RenderPublicDocument(fixture.document),
      RenderInlineDocument(std::string(kSvg) + R"( width="64" height="64">
          <rect x="16" y="16" width="8" height="4" fill="blue"/></svg>)"),
      "origin_of_an_external_root", editor::tests::PixelmatchIdentityParams());
}

// The same for elements that are not an `<svg>`. Uses in two viewports share the file.
TEST(RendererPublicApiTest, ExternalUseTransformsOtherElementsInTheViewportOfTheUse) {
  constexpr std::string_view kSvg = R"(<svg xmlns="http://www.w3.org/2000/svg")";
  /// All views refer to string literals.
  struct Element {
    std::string_view open;
    std::string_view content;
  };
  constexpr Element kElements[] = {
      {"g", R"svg(><rect width="16" height="8" fill="blue"/></g>)svg"},
      {"rect", R"svg( width="16" height="8" fill="blue"/>)svg"},
      {"use", R"svg( href="#r"/>)svg"},
      {"g", R"svg(><use href="#r"/></g>)svg"},
  };
  /// Refers to string literals.
  constexpr std::string_view kTransforms[] = {
      R"svg(transform="scale(.5)" transform-origin="50% 50%")svg",
      R"svg(transform="rotate(90)" transform-origin="25% 75%")svg",
      R"svg(transform="scale(.5)")svg",
      R"svg(style="transform: translate(25%, 50%)")svg",
  };
  constexpr std::string_view kRect = R"svg(<rect id="r" width="16" height="8" fill="blue"/>)svg";
  const auto host = [&](const std::string& defs, std::string_view href) {
    const std::string use = "<use href=\"" + std::string(href) + "\"/>";
    return std::string(kSvg) + R"( width="128" height="64"><defs>)" + defs + "</defs>" +
           R"(<svg width="64" height="64">)" + use + "</svg>" +
           R"(<svg x="64" width="32" height="24" overflow="visible">)" + use + "</svg></svg>";
  };
  for (const Element& element : kElements) {
    for (const std::string_view transform : kTransforms) {
      const std::string target = std::string(kRect) + "<" + std::string(element.open) +
                                 " id=\"s\" " + std::string(transform) +
                                 std::string(element.content);
      auto fixture = MakeExternalUseFixture(
          host("", "external.svg#s"),
          std::string(kSvg) + R"( width="32" height="32">)" + target + "</svg>");
      const RendererBitmap sameDocument = RenderInlineDocument(host(target, "#s"));
      ASSERT_THAT(test::CountNonTransparentPixels(sameDocument), testing::Gt(0u));
      Renderer renderer;
      for (const std::string_view frame : {"first frame", "second frame"}) {
        SCOPED_TRACE(std::string(element.open) + ", " + std::string(transform) + ", " +
                     std::string(frame));
        renderer.draw(fixture.document);
        editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                             sameDocument, "transform_of_an_external_element",
                                             editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

// An external `<use>` target with `transform-box: fill-box` pivots around its own fill-box rather
// than the host viewport.
TEST(RendererPublicApiTest, ExternalUseHonorsTransformBoxFillBox) {
  constexpr std::string_view kSvg = R"(<svg xmlns="http://www.w3.org/2000/svg")";
  /// All views refer to string literals.
  struct Element {
    std::string_view open;
    std::string_view content;
  };
  constexpr Element kElements[] = {
      {"rect", R"svg( x="4" y="4" width="16" height="8" fill="blue"/>)svg"},
      {"g", R"svg(><rect x="4" y="4" width="16" height="8" fill="blue"/></g>)svg"},
  };
  const auto host = [&](const std::string& defs, std::string_view href) {
    const std::string use = "<use href=\"" + std::string(href) + "\"/>";
    return std::string(kSvg) + R"( width="128" height="64"><defs>)" + defs + "</defs>" +
           R"(<svg width="64" height="64">)" + use + "</svg>" +
           R"(<svg x="64" width="32" height="24" overflow="visible">)" + use + "</svg></svg>";
  };
  for (const Element& element : kElements) {
    const std::string target =
        "<" + std::string(element.open) +
        R"svg( id="s" style="transform-box: fill-box; transform-origin: 50% 50%; )svg"
        R"svg(transform: scale(.5)")svg" +
        std::string(element.content);
    const std::string viewBoxTarget =
        "<" + std::string(element.open) +
        R"svg( id="s" style="transform-box: view-box; transform-origin: 50% 50%; )svg"
        R"svg(transform: scale(.5)")svg" +
        std::string(element.content);
    auto fixture = MakeExternalUseFixture(
        host("", "external.svg#s"),
        std::string(kSvg) + R"( width="32" height="32">)" + target + "</svg>");
    const RendererBitmap sameDocument = RenderInlineDocument(host(target, "#s"));
    const RendererBitmap withViewBox = RenderInlineDocument(host(viewBoxTarget, "#s"));
    ASSERT_THAT(test::CountNonTransparentPixels(sameDocument), testing::Gt(0u));
    constexpr editor::tests::BitmapGoldenCompareParams kCountChangedPixels{
        .threshold = 0.0f,
        .maxMismatchedPixels = std::numeric_limits<int>::max(),
        .includeAntiAliasing = true,
    };
    int viewBoxDiffPixels = 0;
    editor::tests::CompareBitmapToBitmap(sameDocument, withViewBox,
                                         "transform_box_fill_box_vs_view_box", kCountChangedPixels,
                                         &viewBoxDiffPixels);
    ASSERT_GT(viewBoxDiffPixels, 0);
    Renderer renderer;
    for (const std::string_view frame : {"first frame", "second frame"}) {
      SCOPED_TRACE(std::string(element.open) + ", " + std::string(frame));
      renderer.draw(fixture.document);
      editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), sameDocument,
                                           "transform_box_fill_box_external_element",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// The same for a `<use>` in the content of a pattern or a mask, whose viewport is the one around
// the definition.
TEST(RendererPublicApiTest, ExternalUseTransformsInAPatternOrAMaskOfTheHost) {
  constexpr std::string_view kSvg = R"(<svg xmlns="http://www.w3.org/2000/svg")";
  constexpr std::string_view kTargets = R"svg(
      <g id="group" transform="scale(.5)" transform-origin="50% 50%">
        <rect width="16" height="8" fill="lime"/></g>
      <svg id="nested" width="16" height="16" transform="rotate(90)">
        <rect width="16" height="8" fill="lime"/></svg>)svg";
  /// Refers to string literals.
  constexpr std::string_view kPainted[] = {
      R"svg(<rect width="128" height="64" fill="url(#pattern)"/>)svg",
      R"svg(<rect width="128" height="64" fill="blue" mask="url(#mask)"/>)svg",
  };
  const auto host = [&](const std::string& defs, const std::string& file,
                        std::string_view painted) {
    const std::string uses =
        "<use href=\"" + file + "#group\"/><use href=\"" + file + "#nested\"/>";
    return std::string(kSvg) + R"( width="128" height="64"><defs>)" + defs +
           R"(</defs><svg width="64" height="64">)" +
           R"(<pattern id="pattern" patternUnits="userSpaceOnUse" width="64" height="64">)" + uses +
           R"(</pattern><mask id="mask" maskUnits="userSpaceOnUse" width="128" height="64">)" +
           uses + "</mask></svg>" + std::string(painted) + "</svg>";
  };
  for (const std::string_view painted : kPainted) {
    auto fixture = MakeExternalUseFixture(
        host("", "external.svg", painted),
        std::string(kSvg) + R"( width="32" height="32">)" + std::string(kTargets) + "</svg>");
    const RendererBitmap sameDocument =
        RenderInlineDocument(host(std::string(kTargets), "", painted));
    ASSERT_THAT(test::CountNonTransparentPixels(sameDocument), testing::Gt(0u));
    Renderer renderer;
    for (const std::string_view frame : {"first frame", "second frame"}) {
      SCOPED_TRACE(std::string(painted) + ", " + std::string(frame));
      renderer.draw(fixture.document);
      editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), sameDocument,
                                           "transform_in_a_resource",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

// The viewport around the `<use>` changes with the size of the host document. The file is prepared
// once, and draws two elements in each frame.
TEST(RendererPublicApiTest, ExternalUseTransformsFollowTheSizeOfTheHost) {
  constexpr std::string_view kSvg = R"(<svg xmlns="http://www.w3.org/2000/svg")";
  constexpr std::string_view kTargets = R"svg(
      <rect id="r" width="16" height="8" fill="blue"/>
      <g id="group" transform="scale(.5)" transform-origin="50% 50%"><use href="#r"/></g>
      <svg id="nested" width="16" height="16" transform="rotate(90)">
        <rect width="16" height="8" fill="red"/></svg>)svg";
  const auto host = [&](int size, const std::string& defs, const std::string& file) {
    const std::string length = std::to_string(size);
    return std::string(kSvg) + " width=\"" + length + "\" height=\"" + length + "\"><defs>" + defs +
           "</defs><use href=\"" + file + "#group\"/><use href=\"" + file + "#nested\"/></svg>";
  };
  auto fixture = MakeExternalUseFixture(
      host(64, "", "external.svg"),
      std::string(kSvg) + R"( width="32" height="32">)" + std::string(kTargets) + "</svg>");
  Renderer renderer;
  for (const int size : {64, 32, 96, 96, 64}) {
    SCOPED_TRACE(size);
    SVGSVGElement root = fixture.document.svgElement();
    root.setWidth(Lengthd(size));
    root.setHeight(Lengthd(size));
    const RendererBitmap sameDocument = RenderInlineDocument(host(size, std::string(kTargets), ""));
    ASSERT_THAT(test::CountNonTransparentPixels(sameDocument), testing::Gt(0u));
    renderer.draw(fixture.document);
    editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), sameDocument,
                                         "transform_in_a_resized_host",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// A percentage that an edit adds makes the viewport of each `<use>` matter, also of one that is
// hidden while the edit is drawn first.
TEST(RendererPublicApiTest, ExternalUseTransformsFollowAnEditThatAddsAPercentage) {
  constexpr std::string_view kSvg = R"(<svg xmlns="http://www.w3.org/2000/svg")";
  constexpr std::string_view kOrigin = R"( transform-origin="50% 50%")";
  const auto target = [](std::string_view origin) {
    return R"svg(<g id="s" transform="scale(.5)")svg" + std::string(origin) +
           R"svg(><rect width="16" height="8" fill="blue"/></g>)svg";
  };
  const auto host = [&](const std::string& defs, std::string_view href, bool showFirst) {
    const std::string use = "<use href=\"" + std::string(href) + "\"/>";
    return std::string(kSvg) + R"( width="96" height="64"><defs>)" + defs + "</defs>" +
           R"(<g id="first" display=")" + (showFirst ? "inline" : "none") +
           R"("><svg width="64" height="64">)" + use + "</svg></g>" +
           R"(<svg x="64" width="32" height="24" overflow="visible">)" + use + "</svg></svg>";
  };
  auto fixture = MakeExternalUseFixture(
      host("", "external.svg#s", true),
      std::string(kSvg) + R"( width="32" height="32">)" + target("") + "</svg>");
  Renderer renderer;
  const auto expectFrame = [&](std::string_view origin, bool showFirst) {
    fixture.document.querySelector("#first")->setAttribute("display",
                                                           showFirst ? "inline" : "none");
    renderer.draw(fixture.document);
    editor::tests::CompareBitmapToBitmap(
        NormalizeSnapshot(renderer.takeSnapshot()),
        RenderInlineDocument(host(target(origin), "#s", showFirst)), "transform_origin_added",
        editor::tests::PixelmatchIdentityParams());
  };
  expectFrame("", true);
  expectFrame("", true);
  ASSERT_THAT(*fixture.child, testing::NotNull());
  SVGDocument::CreateFromHandle(*fixture.child)
      .querySelector("#s")
      ->setAttribute("transform-origin", "50% 50%");
  expectFrame(kOrigin, false);
  expectFrame(kOrigin, true);
}

// A `<use>` without a fragment draws the whole file in its own size, also next to one of its root.
TEST(RendererPublicApiTest, ExternalUseOfAWholeFileKeepsItsViewBox) {
  constexpr std::string_view kExternal = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" id="s" width="32" height="32" viewBox="0 0 64 64">
        <symbol id="y" viewBox="0 0 8 8"><rect width="8" height="4" fill="lime"/></symbol>
        <rect width="32" height="16" fill="blue"/></svg>)svg";
  /// All views refer to string literals.
  struct Case {
    std::string_view uses;
    std::string_view expected;
  };
  constexpr Case kCases[] = {
      {R"svg(<use href="external.svg"/>)svg", R"svg(<rect width="16" height="8" fill="blue"/>)svg"},
      {R"svg(<use href="external.svg"/><use href="external.svg#s" x="32" width="16" height="16"/>
         <use href="external.svg" y="32"/>)svg",
       R"svg(<rect width="16" height="8" fill="blue"/>
         <rect x="32" width="8" height="4" fill="blue"/>
         <rect y="32" width="16" height="8" fill="blue"/>)svg"},
      {R"svg(<use href="external.svg#s" width="16" height="16"/>
         <use href="external.svg#y" x="32" width="16" height="16"/>
         <use href="external.svg#s" y="32"/>)svg",
       R"svg(<rect width="8" height="4" fill="blue"/><rect x="32" width="16" height="8" fill="lime"/>
         <rect y="32" width="16" height="8" fill="blue"/>)svg"},
      {R"svg(<image href="external.svg" width="32" height="32"/>
         <use href="external.svg#s" x="32" width="16" height="16"/>
         <image href="external.svg" y="32" width="32" height="32"/>)svg",
       R"svg(<rect width="16" height="8" fill="blue"/>
         <rect x="32" width="8" height="4" fill="blue"/>
         <rect y="32" width="16" height="8" fill="blue"/>)svg"},
  };
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.uses);
    const auto document = [](std::string_view content) {
      return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)svg" +
             std::string(content) + "</svg>";
    };
    auto fixture = MakeExternalUseFixture(document(testCase.uses), kExternal);
    editor::tests::CompareBitmapToBitmap(
        RenderPublicDocument(fixture.document), RenderInlineDocument(document(testCase.expected)),
        "external_use_of_a_whole_file", editor::tests::PixelmatchIdentityParams());
  }
}

// Entity ids are only unique within a document. The size of an external instance must not come from
// the element that has the same id in the referencing document.
TEST(RendererPublicApiTest, ExternalUseVariableSizeIgnoresHostInstanceWithSameEntityId) {
  constexpr int kHostRects = 100;
  const auto rects = [](int count) {
    std::string result;
    for (int i = 0; i < count; ++i) {
      result += "<rect/>";
    }
    return result;
  };
  const std::string host =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8"><defs><g id="g">)svg" +
      rects(kHostRects) + R"svg(</g></defs><use href="#g"/>)svg" +
      R"svg(<use href="external.svg#tile" width="var(--w)" height="8" style="--w: 2"/></svg>)svg";
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <rect width="2" height="8" fill="blue"/></svg>)svg");

  // The instance of `g` has over 100 consecutive ids. Moving the external symbol by 50 ids at a
  // time cannot step over them.
  int collisions = 0;
  for (int padding = 0; padding <= 400; padding += kHostRects / 2) {
    SCOPED_TRACE(padding);
    auto fixture = MakeExternalUseFixture(
        host, R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">)svg" +
                  rects(padding) +
                  R"svg(<symbol id="tile" viewBox="0 0 1 1" preserveAspectRatio="none">)svg" +
                  R"svg(<rect width="1" height="1" fill="blue"/></symbol></svg>)svg");
    const RendererBitmap actual = RenderPublicDocument(fixture.document);
    ASSERT_THAT(static_cast<bool>(*fixture.child), testing::IsTrue());
    SVGDocument child = SVGDocument::CreateFromHandle(*fixture.child);
    const Entity symbol = child.querySelector("#tile")->entityHandle().entity();
    const Registry& hostRegistry = fixture.document.registry();
    if (hostRegistry.valid(symbol) &&
        hostRegistry.all_of<components::ShadowEntityComponent>(symbol)) {
      ++collisions;
    }
    editor::tests::CompareBitmapToBitmap(actual, expected, "external_use_entity_id_collision",
                                         editor::tests::PixelmatchIdentityParams());
  }
  EXPECT_THAT(collisions, testing::Gt(0)) << "no symbol shared its id with a host instance";
}

TEST(RendererPublicApiTest, ExternalUseHostGradientOwnsSameIdAndConsumerBoundingBox) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs><linearGradient id="g"><stop stop-color="red"/>
          <stop offset="1" stop-color="blue"/></linearGradient></defs>
        <use href="external.svg#tile" fill="url(#g)"/>
        <use href="external.svg#explicit" x="8" fill="url(#g)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><linearGradient id="g"><stop stop-color="#00ff00"/>
          <stop offset="1" stop-color="#00ff00"/></linearGradient></defs>
        <rect id="tile" width="8" height="8"/>
        <rect id="explicit" width="8" height="8" fill="url(#g)"/>
      </svg>)svg");
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(Gt(0), 0, Gt(0), 255));
  EXPECT_THAT(PixelAt(actual.bitmap, 12, 4), test::Rgba(0, 255, 0, 255));
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs><linearGradient id="g"><stop stop-color="red"/>
          <stop offset="1" stop-color="blue"/></linearGradient></defs>
        <rect width="8" height="8" fill="url(#g)"/>
        <rect x="8" width="8" height="8" fill="#00ff00"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(
      actual.bitmap, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseHostUserSpaceGradientMatchesInlineTransform) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="16">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <use href="external.svg#tile" fill="url(#g)"/>
        <use href="external.svg#tile" x="8" fill="url(#g)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="16">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <rect width="8" height="8" fill="url(#g)"/>
        <g transform="translate(8,0)"><rect width="8" height="8" fill="url(#g)"/></g>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(
      actual.bitmap, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseCurrentColorHonorsHostAndExplicitChildColor) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8" color="blue">
        <use href="external.svg#tile" fill="currentColor"/>
        <use href="external.svg#explicit" x="8" fill="currentColor"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" color="green">
        <rect id="tile" width="8" height="8"/>
        <rect id="explicit" width="8" height="8" color="red"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual.bitmap, 12, 4), test::Rgba(255, 0, 0, 255));
}

TEST(RendererPublicApiTest, ExternalUseRelativeFontSizeUsesHostComputedBaseline) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="8" font-size="8">
        <use href="external.svg#tile" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="8" font-size="40">
        <rect id="tile" width="1em" height="8" font-size="150%"/>
      </svg>)svg");
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual.bitmap, 14, 4), test::IsTransparent());
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="8">
        <rect width="12" height="8" fill="blue"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(
      actual.bitmap, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseAnimatedFontInheritUsesEachHostParent) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="92" height="8">
        <use href="external.svg#tile" font-size="20"/>
        <use href="external.svg#tile" x="24" font-size="40"/>
        <use href="external.svg#tile" x="68" font-size="20"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" font-size="6">
        <rect id="tile" width="1em" height="8" fill="blue" style="font-size:8px">
          <set attributeName="font-size" to="inherit"/>
        </rect>
      </svg>)svg",
      ProcessingMode::SecureAnimated);
  const auto expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="92" height="8">
        <rect width="20" height="8" fill="blue"/>
        <rect x="24" width="40" height="8" fill="blue"/>
        <rect x="68" width="20" height="8" fill="blue"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external-animated-font-parent",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseAnimatedScalarInheritUsesEachHostParent) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <use href="external.svg#tile" fill-opacity="0.25"/>
        <use href="external.svg#tile" x="8" fill-opacity="0.75"/>
        <use href="external.svg#tile" x="16" fill-opacity="0.25"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" fill-opacity="0.1">
        <rect id="tile" width="8" height="8" fill="red" style="fill-opacity:0.1">
          <set attributeName="fill-opacity" to="inherit"/>
        </rect>
      </svg>)svg",
      ProcessingMode::SecureAnimated);
  const auto expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <rect width="8" height="8" fill="red" fill-opacity="0.25"/>
        <rect x="8" width="8" height="8" fill="red" fill-opacity="0.75"/>
        <rect x="16" width="8" height="8" fill="red" fill-opacity="0.25"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external-animated-scalar-parent",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseNestedGradientStaticControl) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="external.svg#tile"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
        <g id="tile">
          <defs><linearGradient id="paint"><stop stop-color="red"/>
            <stop offset="1" stop-color="red"/></linearGradient></defs>
          <rect width="8" height="8" fill="url(#paint)"/>
        </g>
      </svg>)svg",
      ProcessingMode::SecureAnimated);
  const auto expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="red"/>
      </svg>)svg");
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external-nested-gradient-control",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseGroupRangeIncludesNestedChildrenAndExcludesSiblings) {
  for (const std::string opacity : {"1", "0.5"}) {
    for (const auto mode : {ProcessingMode::SecureStatic, ProcessingMode::SecureAnimated}) {
      SCOPED_TRACE(opacity);
      SCOPED_TRACE(static_cast<int>(mode));
      const auto actual = RenderExternalUse(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
            <use href="external.svg#tile"/>
          </svg>)svg",
          "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='8'>"
          "<g id='tile' opacity='" +
              opacity +
              "'>"
              "<rect width='8' height='8' fill='red'/>"
              "<g><rect x='8' width='8' height='8' fill='blue'/></g>"
              "<rect width='16' height='8' fill='lime' display='none'/></g>"
              "<rect width='16' height='8' fill='lime'/></svg>",
          mode);
      const auto expected = RenderInlineDocument(
          "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='8'>"
          "<g opacity='" +
          opacity +
          "'>"
          "<rect width='8' height='8' fill='red'/>"
          "<rect x='8' width='8' height='8' fill='blue'/></g></svg>");
      editor::tests::CompareBitmapToBitmap(
          actual.bitmap, expected,
          "external-group-range-" + opacity + "-" + std::to_string(static_cast<int>(mode)),
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST(RendererPublicApiTest, ExternalUseDefaultSecureStaticPreservesAnimationBase) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="external.svg#tile" fill-opacity="0.75"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
        <rect id="tile" width="8" height="8" fill="red" fill-opacity="0.25">
          <set attributeName="fill-opacity" to="inherit"/>
        </rect>
      </svg>)svg");
  const auto expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="red" fill-opacity="0.25"/>
      </svg>)svg");
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external-secure-static-base",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseAnimatedResourceOpacityUsesCanonicalHostParent) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <use href="external.svg#tile" style="stop-opacity:0.25"/>
        <use href="external.svg#tile" x="8" style="stop-opacity:0.75"/>
        <use href="external.svg#tile" x="16" style="stop-opacity:0.25"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
        <style>* { stop-opacity:inherit; }</style>
        <g id="tile">
          <set attributeName="stop-opacity" to="inherit"/>
          <defs><linearGradient id="paint"><stop stop-color="red"/>
            <stop offset="1" stop-color="red"/></linearGradient></defs>
          <rect width="8" height="8" fill="url(#paint)"/>
        </g>
      </svg>)svg",
      ProcessingMode::SecureAnimated);
  const auto expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <rect width="8" height="8" fill="red" fill-opacity="0.25"/>
        <rect x="8" width="8" height="8" fill="red" fill-opacity="0.75"/>
        <rect x="16" width="8" height="8" fill="red" fill-opacity="0.25"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external-animated-resource-parent",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseAnimatedInheritedPaintRetainsHostUrlOwner) {
  auto fixture = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <defs>
          <linearGradient id="a"><stop stop-color="red"/><stop offset="1" stop-color="red"/></linearGradient>
          <linearGradient id="b"><stop stop-color="blue"/><stop offset="1" stop-color="blue"/></linearGradient>
        </defs>
        <use href="external.svg#tile" fill="url(#a)"/>
        <use href="external.svg#tile" x="8" fill="url(#b)"/>
        <use href="external.svg#tile" x="16" fill="url(#a)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs>
          <linearGradient id="a"><stop stop-color="lime"/><stop offset="1" stop-color="lime"/></linearGradient>
          <linearGradient id="b"><stop stop-color="lime"/><stop offset="1" stop-color="lime"/></linearGradient>
        </defs>
        <rect id="tile" width="8" height="8">
          <animate attributeName="fill" from="inherit" to="black" calcMode="discrete"
                   dur="2s" fill="freeze"/>
        </rect>
      </svg>)svg",
      std::make_shared<components::DocumentResourceFamilyBudget>(), ProcessingMode::SecureAnimated);
  std::ignore = RenderPublicDocument(fixture.document);
  ASSERT_TRUE(*fixture.child);
  SVGDocument child = SVGDocument::CreateFromHandle(*fixture.child);
  const std::string hostSource(fixture.document.source());
  const std::string childSource(child.source());
  const auto inherited = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <rect width="8" height="8" fill="red"/><rect x="8" width="8" height="8" fill="blue"/>
        <rect x="16" width="8" height="8" fill="red"/>
      </svg>)svg");
  const auto frozen = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="8">
        <rect width="24" height="8" fill="black"/>
      </svg>)svg");
  for (const double time : {0.25, 2.5, 0.25}) {
    SCOPED_TRACE(time);
    child.setTime(time);
    fixture.document.setTime(time);
    editor::tests::CompareBitmapToBitmap(
        RenderPublicDocument(fixture.document), time < 2 ? inherited : frozen,
        "external-animated-paint-owner", editor::tests::PixelmatchIdentityParams());
  }
  child.restartAnimations();
  fixture.document.restartAnimations();
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(fixture.document), inherited,
                                       "external-paint-owner-restart",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_EQ(fixture.document.source(), hostSource);
  EXPECT_EQ(child.source(), childSource);
  EXPECT_THAT(*fixture.requests, ElementsAre("external.svg"));
}

TEST(RendererPublicApiTest, ExternalUseRepeatedFramesRestoreCachedChildAndSource) {
  constexpr std::string_view resource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" fill="#00ff00">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg";
  auto fixture = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <use href="external.svg#tile" fill="red"/>
        <use href="external.svg#tile" x="8" fill="blue"/>
      </svg>)svg",
      resource);
  Renderer renderer;
  std::size_t retained = 0;
  for (int frame = 0; frame < 3; ++frame) {
    renderer.draw(fixture.document);
    const auto snapshot = NormalizeSnapshot(renderer.takeSnapshot());
    EXPECT_THAT(PixelAt(snapshot, 4, 4), test::Rgba(255, 0, 0, 255));
    EXPECT_THAT(PixelAt(snapshot, 12, 4), test::Rgba(0, 0, 255, 255));
    if (frame == 0) {
      retained = fixture.family->securityStats().totalRetainedBytes;
    }
    EXPECT_EQ(fixture.family->securityStats().totalRetainedBytes, retained);
  }
  EXPECT_THAT(*fixture.requests, ElementsAre("external.svg"));
  ASSERT_THAT(static_cast<bool>(*fixture.child), testing::IsTrue());
  SVGDocument child = SVGDocument::CreateFromHandle(*fixture.child);
  EXPECT_EQ(child.source(), resource);
  const auto canonical = RenderPublicDocument(child);
  EXPECT_THAT(PixelAt(canonical, 4, 4), test::Rgba(0, 255, 0, 255));
  EXPECT_EQ(child.source(), resource);
}

TEST(RendererPublicApiTest, ExternalUseSnapshotReplayOwnsGradientAfterSourceDestruction) {
  auto fixture = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><linearGradient id="g"><stop stop-color="red"/>
          <stop offset="1" stop-color="blue"/></linearGradient></defs>
        <use href="external.svg#tile" fill="url(#g)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  Renderer renderer;
  RendererDriver driver(renderer);
  RenderSnapshot snapshot = driver.captureRenderSnapshot(fixture.document);
  driver.draw(snapshot);
  const auto before = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(before.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(before, 4, 4), test::Rgba(Gt(0), 0, Gt(0), 255));
  fixture.document = SVGDocument();
  fixture.child->reset();
  driver.draw(snapshot);
  const auto after = NormalizeSnapshot(renderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(after, before, "external-use-snapshot-source-lifetime",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseParentSnapshotRefusesExcessFamilyBytes) {
  PropertyRegistry sample;
  sample.fontFamily.set(SmallVector<RcString, 1>{RcString("A")}, css::Specificity());
  const std::size_t bytes = sample.complexPropertyBytes();
  ASSERT_GT(bytes, 0u);
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.computedStyleBytes = bytes;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
  auto fixture = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="external.svg#tile" fill="blue" font-family="A"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg",
      family);
  const auto snapshot = RenderPublicDocument(fixture.document);
  EXPECT_THAT(PixelAt(snapshot, 4, 4), test::IsTransparent());
  EXPECT_THAT(family->securityStats().rejected, testing::IsTrue());
  EXPECT_LE(family->securityStats().retainedBytes[static_cast<std::size_t>(
                components::DocumentResourceFamilyBudget::Kind::ComputedStyle)],
            bytes);
}

TEST(RendererPublicApiTest, ExternalUseMissingFragmentDoesNotLeakScopedState) {
  auto fixture = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use id="host" href="external.svg#missing" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" fill="red">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  const auto missing = RenderPublicDocument(fixture.document);
  EXPECT_THAT(PixelAt(missing, 4, 4), test::IsTransparent());
  auto host = fixture.document.querySelector("#host");
  ASSERT_THAT(host.has_value(), testing::IsTrue());
  host->cast<SVGUseElement>().setHref("external.svg#tile");
  const auto valid = RenderPublicDocument(fixture.document);
  EXPECT_THAT(PixelAt(valid, 4, 4), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(*fixture.requests, ElementsAre("external.svg"));
}

/// An external-use target placed so that its own document does or does not render it.
struct ExternalUseTargetCase {
  const char* name;
  const char* content;        ///< Resource body; the referenced element has `id="t"`.
  const char* useAttributes;  ///< Extra attributes on the referencing `<use>`.
  Vector2i probe;             ///< Pixel checked in the expected bitmap before comparison.
  testing::Matcher<std::array<uint8_t, 4>> probeColor;
};

void PrintTo(const ExternalUseTargetCase& value, std::ostream* output) {
  *output << value.name << ": content=" << value.content << ", use=" << value.useAttributes;
}

class ExternalUseTargetTest : public testing::TestWithParam<ExternalUseTargetCase> {};

// A `<use>` instantiates a copy of its target, so where that target sits in its own document is
// irrelevant: an external reference renders exactly like the same content referenced in-document.
TEST_P(ExternalUseTargetTest, MatchesSameDocumentUse) {
  const ExternalUseTargetCase& params = GetParam();
  const std::string svgOpen = "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>";
  const std::string use = std::string(" ") + params.useAttributes + "/></svg>";
  const ExternalUseRenderResult actual = RenderExternalUse(
      svgOpen + "<use href='external.svg#t'" + use, svgOpen + params.content + "</svg>");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));

  const RendererBitmap expected =
      RenderInlineDocument(svgOpen + "<defs>" + params.content + "</defs><use href='#t'" + use);
  EXPECT_THAT(PixelAt(expected, params.probe.x, params.probe.y), params.probeColor);
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, params.name,
                                       editor::tests::PixelmatchIdentityParams());
}

testing::Matcher<std::array<uint8_t, 4>> OpaqueBlue() {
  return test::RgbaEq(0, 0, 255, 255);
}

INSTANTIATE_TEST_SUITE_P(
    ExternalUseTargets, ExternalUseTargetTest,
    testing::Values(
        ExternalUseTargetCase{"VisibleWithOwnTransform",
                              "<rect id='t' width='4' height='4' transform='translate(6 6)' "
                              "fill='blue'/>",
                              "x='2'",
                              {9, 7},
                              OpaqueBlue()},
        ExternalUseTargetCase{"InsideDefs",
                              "<defs><rect id='t' width='8' height='8' fill='blue'/></defs>",
                              "x='4' y='4'",
                              {8, 8},
                              OpaqueBlue()},
        ExternalUseTargetCase{"InsideDefsWithOwnTransform",
                              "<defs><rect id='t' width='4' height='4' transform='translate(6 6)' "
                              "fill='blue'/></defs>",
                              "x='2'",
                              {9, 7},
                              OpaqueBlue()},
        ExternalUseTargetCase{"InsideDefsUnderTransparentTranslatedGroup",
                              "<defs><g opacity='0' transform='translate(100 100)'>"
                              "<rect id='t' width='8' height='8' fill='blue'/></g></defs>",
                              "x='4' y='4'",
                              {8, 8},
                              OpaqueBlue()},
        ExternalUseTargetCase{"InsideDefsUnderSingularGroup",
                              "<defs><g transform='scale(0)'>"
                              "<rect id='t' width='8' height='8' fill='blue'/></g></defs>",
                              "x='4' y='4'",
                              {8, 8},
                              OpaqueBlue()},
        ExternalUseTargetCase{"GroupInsideDefs",
                              "<defs><g id='t' fill='blue'><rect width='4' height='4'/>"
                              "<rect x='4' y='4' width='4' height='4' fill='lime'/></g></defs>",
                              "x='4' y='4'",
                              {10, 10},
                              test::RgbaEq(0, 255, 0, 255)},
        ExternalUseTargetCase{"ScaledUseOfTranslatedTarget",
                              "<defs><rect id='t' width='2' height='2' transform='translate(1 1)' "
                              "fill='blue'/></defs>",
                              "x='1' transform='scale(2)'",
                              {5, 3},
                              OpaqueBlue()},
        // The overflowing rect checks that the symbol clips to the viewport the use establishes.
        ExternalUseTargetCase{"SymbolWithViewBox",
                              "<symbol id='t' viewBox='0 0 4 4'>"
                              "<rect width='6' height='6' fill='blue'/></symbol>",
                              "x='4' y='4' width='8' height='8'",
                              {10, 10},
                              OpaqueBlue()},
        ExternalUseTargetCase{"SymbolWithoutViewBox",
                              "<symbol id='t'><rect width='6' height='6' fill='blue'/></symbol>",
                              "x='2' y='2'",
                              {5, 5},
                              OpaqueBlue()},
        ExternalUseTargetCase{"OpacityOnUse",
                              "<defs><rect id='t' width='8' height='8' fill='blue'/></defs>",
                              "x='4' y='4' opacity='0.5'",
                              {8, 8},
                              test::Rgba(0, 0, 255, test::Near(128, 1))},
        ExternalUseTargetCase{
            "SymbolSliceAlignedToMaxCorner",
            "<symbol id='t' viewBox='0 0 4 2' preserveAspectRatio='xMaxYMax slice'>"
            "<rect width='4' height='2' fill='blue'/>"
            "<rect x='3' width='1' height='2' fill='lime'/></symbol>",
            "x='2' y='2' width='8' height='8'",
            {8, 5},
            test::RgbaEq(0, 255, 0, 255)},
        ExternalUseTargetCase{
            "SymbolWithTransformPositionAndSize",
            "<symbol id='t' viewBox='0 0 4 4'>"
            "<rect width='4' height='4' fill='blue'/></symbol>",
            "x='2' y='1' width='8' height='8' transform='translate(1 2) scale(0.5)'",
            {4, 4},
            OpaqueBlue()},
        ExternalUseTargetCase{"NestedSvgAsTarget",
                              "<defs><svg id='t' width='4' height='4' viewBox='0 0 2 2'>"
                              "<rect width='4' height='4' fill='blue'/></svg></defs>",
                              "x='4' y='4'",
                              {5, 5},
                              OpaqueBlue()},
        ExternalUseTargetCase{"NestedSvgWithVariableSizeFromUse",
                              "<defs><svg id='t' width='var(--w)' height='var(--w)' "
                              "viewBox='0 0 2 2'><rect width='2' height='2' fill='blue'/>"
                              "<rect x='1' y='1' width='1' height='1' fill='lime'/></svg></defs>",
                              "x='4' y='4' style='--w: 4'",
                              {7, 7},
                              test::RgbaEq(0, 255, 0, 255)},
        ExternalUseTargetCase{"SymbolWithVariableUseSize",
                              "<symbol id='t' viewBox='0 0 2 2'>"
                              "<rect width='2' height='2' fill='blue'/>"
                              "<rect x='1' y='1' width='1' height='1' fill='lime'/></symbol>",
                              "x='4' y='4' width='var(--w)' height='var(--w)' style='--w: 4'",
                              {7, 7},
                              test::RgbaEq(0, 255, 0, 255)},
        ExternalUseTargetCase{"HiddenAncestorOfVisibleDescendant",
                              "<defs><g id='t'><g visibility='hidden'>"
                              "<rect width='4' height='4' fill='red'/>"
                              "<rect x='4' width='4' height='4' fill='blue' visibility='visible'/>"
                              "</g></g></defs>",
                              "x='4' y='4'",
                              {9, 5},
                              OpaqueBlue()},
        ExternalUseTargetCase{"DisplayNoneAncestorOfDescendant",
                              "<defs><g id='t'><g display='none'>"
                              "<rect width='4' height='4' fill='red'/></g>"
                              "<rect x='4' width='4' height='4' fill='blue'/></g></defs>",
                              "x='4' y='4'",
                              {9, 5},
                              OpaqueBlue()},
        ExternalUseTargetCase{"UseInsideDefs",
                              "<defs><use id='t' href='#r'/>"
                              "<rect id='r' width='8' height='8' fill='blue'/></defs>",
                              "x='4' y='4'",
                              {8, 8},
                              OpaqueBlue()},
        ExternalUseTargetCase{"GroupWithUseInsideDefs",
                              "<defs><g id='t'><use href='#r'/></g>"
                              "<rect id='r' width='8' height='8' fill='blue'/></defs>",
                              "x='4' y='4'",
                              {8, 8},
                              OpaqueBlue()},
        ExternalUseTargetCase{"UnderHiddenParent",
                              "<g display='none'><rect id='t' width='8' height='8' "
                              "fill='blue'/></g>",
                              "x='4' y='4'",
                              {8, 8},
                              OpaqueBlue()},
        // The copy keeps the target's own `display: none`, so nothing renders in either case.
        ExternalUseTargetCase{"HiddenItself",
                              "<rect id='t' width='8' height='8' fill='blue' display='none'/>",
                              "x='4' y='4'",
                              {8, 8},
                              test::IsTransparent()}),
    [](const testing::TestParamInfo<ExternalUseTargetCase>& info) { return info.param.name; });

// Masks, patterns and markers render only where they are referenced as resources, never through a
// `<use>`.
TEST(RendererPublicApiTest, ExternalUseOfResourceContainerDrawsNothing) {
  const RendererBitmap empty =
      RenderInlineDocument("<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'/>");
  for (const std::string_view tag : {"mask", "pattern", "marker"}) {
    SCOPED_TRACE(tag);
    const ExternalUseRenderResult actual = RenderExternalUse(
        "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
        "<use href='external.svg#t'/></svg>",
        "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'><" + std::string(tag) +
            " id='t'><rect width='8' height='8' fill='blue'/></" + std::string(tag) + "></svg>");
    editor::tests::CompareBitmapToBitmap(actual.bitmap, empty,
                                         "external-use-resource-" + std::string(tag),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

constexpr std::string_view kSymbolResource =
    "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
    "<symbol id='sym' viewBox='0 0 4 4'><rect width='6' height='6' fill='blue'/></symbol>"
    "<rect x='12' y='12' width='4' height='4' fill='lime'/>"
    "<g transform='translate(8 0)'><g id='v' transform='translate(0 8)'>"
    "<rect width='4' height='4' fill='red'/></g></g>"
    "<use href='#sym' width='4' height='4'/></svg>";

// Each occurrence sizes the shared symbol from its own <use>, and none of that state survives into
// a later draw of the referenced document.
TEST(RendererPublicApiTest, ExternalUseInstanceLeavesReferencedDocumentClean) {
  auto fixture = MakeExternalUseFixture(
      "<svg xmlns='http://www.w3.org/2000/svg' width='32' height='16'>"
      "<use href='external.svg#sym' width='8' height='8'/>"
      "<use href='external.svg#sym' x='8' y='8' width='4' height='4'/>"
      "<use href='external.svg#v' x='12' y='-8'/><use href='external.svg' x='16'/></svg>",
      kSymbolResource);
  const RendererBitmap expected = RenderInlineDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='32' height='16'><defs>"
      "<symbol id='sym' viewBox='0 0 4 4'><rect width='6' height='6' fill='blue'/></symbol></defs>"
      "<use href='#sym' width='8' height='8'/><use href='#sym' x='8' y='8' width='4' height='4'/>"
      "<rect x='12' width='4' height='4' fill='red'/><image x='16' width='16' height='16' href='" +
      SvgDataUrl(kSymbolResource) + "'/></svg>");
  EXPECT_THAT(PixelAt(expected, 12, 12), test::IsTransparent());
  EXPECT_THAT(PixelAt(expected, 11, 11), test::RgbaEq(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(expected, 17, 1), test::RgbaEq(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(expected, 13, 1), test::RgbaEq(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(expected, 25, 9), test::RgbaEq(255, 0, 0, 255));

  Renderer renderer;
  for (int frame = 0; frame < 2; ++frame) {
    renderer.draw(fixture.document);
    editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), expected,
                                         "external-use-clean-frame-" + std::to_string(frame),
                                         editor::tests::PixelmatchIdentityParams());
  }

  ASSERT_THAT(*fixture.child, testing::NotNull());
  SVGDocument child = SVGDocument::CreateFromHandle(*fixture.child);
  editor::tests::CompareBitmapToBitmap(
      RenderPublicDocument(child), RenderInlineDocument(kSymbolResource),
      "external-use-clean-child", editor::tests::PixelmatchIdentityParams());
}

// A nested `<svg>` inside the referenced element clips to its own viewport.
TEST(RendererPublicApiTest, ExternalUseNestedSvgInsideTargetClips) {
  const ExternalUseRenderResult actual = RenderExternalUse(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
      "<use href='external.svg#t' x='4' y='4'/></svg>",
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'><defs><g id='t'>"
      "<svg width='4' height='4'><rect width='8' height='8' fill='blue'/></svg></g></defs></svg>");
  const RendererBitmap expected = RenderInlineDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
      "<rect x='4' y='4' width='4' height='4' fill='blue'/></svg>");
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external-use-nested-svg-clip",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Serves one SVG resource per URL; unknown URLs never reach a network or filesystem loader.
class MultiResourceLoader final : public ResourceLoaderInterface {
public:
  explicit MultiResourceLoader(std::map<std::string, std::string> resources)
      : resources_(std::move(resources)) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    const auto it = resources_.find(std::string(url));
    if (it == resources_.end()) {
      return ResourceLoaderError::NotFound;
    }
    return std::vector<uint8_t>(it->second.begin(), it->second.end());
  }

private:
  std::map<std::string, std::string> resources_;
};

// An external instance may itself reference a third document.
TEST(RendererPublicApiTest, ExternalUseOfTargetContainingExternalUse) {
  constexpr std::string_view leaf =
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'><defs>"
      "<rect id='s' width='8' height='8' fill='blue'/></defs></svg>";
  SVGDocument::Settings settings;
  settings.resourceLoader =
      std::make_unique<MultiResourceLoader>(std::map<std::string, std::string>{
          {"b.svg",
           "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'><defs><g id='t'>"
           "<use href='c.svg#s'/></g></defs></svg>"}});
  settings.svgParseCallback = [leaf](
                                  const std::vector<uint8_t>& bytes,
                                  ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    SVGDocument::Settings nested;
    nested.resourceLoader = std::make_unique<MultiResourceLoader>(
        std::map<std::string, std::string>{{"c.svg", std::string(leaf)}});
    auto parsed = parser::SVGParser::ParseSVG(
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), warnings,
        parser::SVGParser::Options(), std::move(nested));
    return parsed.hasError() ? std::nullopt : std::optional(parsed.result().handle());
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
      "<use href='b.svg#t' x='4' y='4'/></svg>",
      warnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_THAT(parsed.hasError(), testing::IsFalse()) << parsed.error();
  const RendererBitmap actual = RenderPublicDocument(parsed.result());

  const RendererBitmap expected = RenderInlineDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'><defs>"
      "<rect id='s' width='8' height='8' fill='blue'/></defs><use href='#s' x='4' y='4'/></svg>");
  EXPECT_THAT(PixelAt(expected, 8, 8), OpaqueBlue());
  editor::tests::CompareBitmapToBitmap(actual, expected, "external-use-nested-external",
                                       editor::tests::PixelmatchIdentityParams());
}

// Drawing an instance must leave the referenced document's own layout readable through the public
// API, with no standalone render in between. The `<use>` root is drawn last, so no later
// occurrence's rebuild can restore state that the instance dropped.
TEST(RendererPublicApiTest, ExternalUseInstanceKeepsReferencedLayoutReadable) {
  constexpr std::string_view resource =
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'><defs>"
      "<rect id='r' width='2' height='2' fill='blue'/><use id='u' href='#r' x='2' y='3'/></defs>"
      "<g id='g' transform='translate(5 6)'><rect id='c' x='1' width='2' height='2' "
      "fill='lime'/></g></svg>";
  auto fixture = MakeExternalUseFixture(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
      "<use href='external.svg#g' x='8'/><use href='external.svg#u'/></svg>",
      resource);
  Renderer renderer;
  renderer.draw(fixture.document);

  ASSERT_THAT(*fixture.child, testing::NotNull());
  SVGDocument child = SVGDocument::CreateFromHandle(*fixture.child);
  // Reads on a never-rendered `<use>` need its computed size, so the comparison document is
  // rendered once; the child gets no render of its own.
  SVGDocument fresh = ParseDocument(resource);
  (void)RenderPublicDocument(fresh);
  const auto element = [](SVGDocument& document, const char* selector) {
    auto found = document.querySelector(selector);
    EXPECT_THAT(found, testing::Optional(testing::_)) << selector;
    return found.value_or(document.svgElement());
  };
  EXPECT_EQ(element(child, "#c").cast<SVGGeometryElement>().worldBounds(),
            element(fresh, "#c").cast<SVGGeometryElement>().worldBounds());
  EXPECT_EQ(element(child, "#g").cast<SVGGraphicsElement>().elementFromWorld(),
            element(fresh, "#g").cast<SVGGraphicsElement>().elementFromWorld());
  EXPECT_EQ(element(child, "#u").cast<SVGGraphicsElement>().elementFromWorld(),
            element(fresh, "#u").cast<SVGGraphicsElement>().elementFromWorld());
}

// A same-document <use> inside a nested <svg> renders its target.
TEST(RendererPublicApiTest, UseInsideNestedSvgRenders) {
  const RendererBitmap actual = RenderInlineDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'><defs>"
      "<rect id='r' width='4' height='4' fill='blue'/>"
      "<symbol id='sym' viewBox='0 0 4 4'><rect width='4' height='4' fill='lime'/></symbol>"
      "</defs><svg x='8' width='8' height='8'><use href='#r'/>"
      "<use href='#sym' y='4' width='4' height='4'/></svg></svg>");
  EXPECT_THAT(PixelAt(actual, 9, 1), OpaqueBlue());
  EXPECT_THAT(PixelAt(actual, 9, 5), test::RgbaEq(0, 255, 0, 255));
}

// The host layer applies the `<use>` element's opacity, so the referenced content must not add a
// second one.
TEST(RendererPublicApiTest, ExternalUseOpacityAppliesOnce) {
  constexpr std::string_view resource =
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<rect id='t' width='8' height='8' fill='blue'/></svg>";
  for (const std::string_view href : {"external.svg#t", "external.svg"}) {
    SCOPED_TRACE(href);
    const ExternalUseRenderResult actual = RenderExternalUse(
        "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'><use href='" +
            std::string(href) + "' opacity='0.5'/></svg>",
        resource);
    EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(0, 0, 255, test::Near(128, 1)));
  }
}

TEST(RendererPublicApiTest, SvgImageOpacityAppliesOnce) {
  const RendererBitmap actual = RenderInlineDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<image width='8' height='8' opacity='0.5' href='" +
      SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
                 "<rect width='8' height='8' fill='blue'/></svg>") +
      "'/></svg>");
  EXPECT_THAT(PixelAt(actual, 4, 4), test::Rgba(0, 0, 255, test::Near(128, 1)));
}

/// A generic attribute write that retargets a `<use>`.
struct UseHrefMutationCase {
  const char* name;
  const char* prefix;  ///< Attribute namespace prefix: empty for `href`, `xlink` for `xlink:href`.
  const char* base;    ///< Href before the fragment: `external.svg`, or empty for same-document.
};

void PrintTo(const UseHrefMutationCase& value, std::ostream* output) {
  *output << value.name << ": prefix='" << value.prefix << "', base='" << value.base << "'";
}

class UseHrefMutationTest : public testing::TestWithParam<UseHrefMutationCase> {};

TEST_P(UseHrefMutationTest, SetAttributeRetargetsAndRemoveAttributeClears) {
  const UseHrefMutationCase& params = GetParam();
  const xml::XMLQualifiedNameRef attribute(params.prefix, "href");
  const std::string attributeSource =
      std::string_view(params.prefix).empty() ? "href" : std::string(params.prefix) + ":href";
  const std::string base(params.base);
  const std::string targets =
      "<defs><rect id='a' width='8' height='8' fill='red'/>"
      "<rect id='b' width='8' height='8' fill='blue'/></defs>";
  auto fixture = MakeExternalUseFixture(
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' "
      "width='8' height='8'>" +
          targets + "<use id='host' " + attributeSource + "='" + base + "#a'/></svg>",
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>" + targets + "</svg>");
  auto host = fixture.document.querySelector("#host");
  ASSERT_THAT(host, testing::Optional(testing::_));

  Renderer renderer;
  renderer.draw(fixture.document);
  EXPECT_THAT(PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), 4, 4),
              test::Rgba(255, 0, 0, 255));

  host->setAttribute(attribute, base + "#b");
  EXPECT_THAT(host->getAttribute(attribute), testing::Optional(RcString(base + "#b")));
  EXPECT_EQ(host->cast<SVGUseElement>().href(), base + "#b");
  renderer.draw(fixture.document);
  EXPECT_THAT(PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), 4, 4),
              test::Rgba(0, 0, 255, 255));

  host->removeAttribute(attribute);
  EXPECT_EQ(host->cast<SVGUseElement>().href(), "");
  renderer.draw(fixture.document);
  EXPECT_THAT(PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), 4, 4), test::IsTransparent());
}

// `href` wins over `xlink:href` in either source order; removing it falls back to `xlink:href`.
TEST(RendererPublicApiTest, UseHrefPrecedenceRenders) {
  const std::string open =
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' "
      "width='8' height='8'><defs><rect id='a' width='8' height='8' fill='red'/>"
      "<rect id='b' width='8' height='8' fill='blue'/></defs>";
  for (const std::string_view attributes :
       {"href='#a' xlink:href='#b'", "xlink:href='#b' href='#a'"}) {
    SCOPED_TRACE(attributes);
    SVGDocument document =
        ParseDocument(open + "<use id='host' " + std::string(attributes) + "/></svg>");
    Renderer renderer;
    renderer.draw(document);
    EXPECT_THAT(PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), 4, 4),
                test::Rgba(255, 0, 0, 255));

    auto host = document.querySelector("#host");
    ASSERT_THAT(host, testing::Optional(testing::_));
    host->removeAttribute(xml::XMLQualifiedNameRef("href"));
    renderer.draw(document);
    EXPECT_THAT(PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), 4, 4),
                test::Rgba(0, 0, 255, 255));
  }
}

// `setHref("")` stores an empty `href`, which wins over `xlink:href`: nothing renders.
TEST(RendererPublicApiTest, UseSetEmptyHrefRendersNothing) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' "
      "width='8' height='8'><defs><rect id='a' width='8' height='8' fill='red'/>"
      "<rect id='b' width='8' height='8' fill='blue'/></defs>"
      "<use id='host' href='#a' xlink:href='#b'/></svg>");
  auto host = document.querySelector("#host");
  ASSERT_THAT(host, testing::Optional(testing::_));
  host->cast<SVGUseElement>().setHref(RcString());
  EXPECT_THAT(PixelAt(RenderPublicDocument(document), 4, 4), test::IsTransparent());
}

INSTANTIATE_TEST_SUITE_P(
    UseHrefMutations, UseHrefMutationTest,
    testing::Values(UseHrefMutationCase{"ExternalHref", "", "external.svg"},
                    UseHrefMutationCase{"ExternalXlinkHref", "xlink", "external.svg"},
                    UseHrefMutationCase{"SameDocumentHref", "", ""},
                    UseHrefMutationCase{"SameDocumentXlinkHref", "xlink", ""}),
    [](const testing::TestParamInfo<UseHrefMutationCase>& info) { return info.param.name; });

TEST(RendererPublicApiTest, ExternalUseFrameWorkAdmissionStopsAtLimit) {
  components::StyleResourceBudget work;
  EXPECT_THAT(
      work.reserveExternalInstanceWork(components::StyleResourceBudget::kMaximumRuleElementMatches),
      testing::IsTrue());
  EXPECT_THAT(work.reserveExternalInstanceWork(1), testing::IsFalse());
  work.reset();
  EXPECT_THAT(work.reserveExternalInstanceWork(1), testing::IsTrue());
}

TEST(RendererPublicApiTest, ExternalUseMeasureWorkHasItsOwnAllowance) {
  components::StyleResourceBudget work;
  EXPECT_THAT(
      work.reserveExternalMeasureWork(components::StyleResourceBudget::kMaximumRuleElementMatches),
      testing::IsTrue());
  EXPECT_THAT(work.reserveExternalMeasureWork(1), testing::IsFalse());
  // A measurement refusal leaves drawing's allowance intact.
  EXPECT_THAT(work.reserveExternalInstanceWork(1), testing::IsTrue());
  work.reset();
  EXPECT_THAT(work.externalMeasureWork(), testing::Eq(0u));
  EXPECT_THAT(work.reserveExternalMeasureWork(1), testing::IsTrue());
}

// Small caller-supplied limits exercise actual traversal refusal without changing production
// limits.
std::shared_ptr<components::StyleResourceBudget> ExternalUseWorkBudget(std::size_t matches) {
  components::StyleResourceBudget::Limits limits;
  limits.ruleElementMatches = matches;
  return std::make_shared<components::StyleResourceBudget>(limits);
}

/// A caller-supplied external SVG whose only child resource comes from an in-memory loader.
ExternalUseFixture MakeFilteredExternalUseFixture(std::string_view host,
                                                  std::string_view color = "blue") {
  auto child = std::make_shared<SVGDocumentHandle>();
  auto requests = std::make_shared<std::vector<std::string>>();
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>();
  SVGDocument::Settings settings;
  settings.resourceFamilyBudget = family;
  settings.resourceLoader = std::make_unique<ExternalUseResourceLoader>("unused", requests);
  settings.svgParseCallback = [child, requests, family, color = std::string(color)](
                                  const std::vector<uint8_t>&,
                                  ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    SVGDocument::Settings nested;
    nested.resourceFamilyBudget = family;
    nested.resourceLoader = std::make_unique<ExternalUseResourceLoader>(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="2" height="2">
          <rect id="tile" width="2" height="2"/>
        </svg>)svg",
        requests);
    const std::string source =
        "<svg xmlns='http://www.w3.org/2000/svg' width='2' height='2'>"
        "<use href='external.svg#tile' fill='" +
        color + "'/></svg>";
    auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                              std::move(nested));
    if (parsed.hasError()) {
      return std::nullopt;
    }
    *child = parsed.result().handle();
    return *child;
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(host, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  if (parsed.hasError()) {
    ADD_FAILURE() << parsed.error();
    return {SVGDocument(), child, requests, family};
  }
  return {std::move(parsed.result()), child, requests, family};
}

TEST(RendererPublicApiTest, ExternalUseCurrentFrameRangesShareWorkAdmission) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in this variant (" << ActiveRendererBackendName()
                 << ")";
  }
  std::string hosts = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="2">
    <defs><filter id="f" x="0" y="0" width="1" height="1">
      <feImage href="external.svg"/></filter></defs>)svg";
  for (int i = 0; i < 64; ++i) {
    hosts += "<rect id='host" + std::to_string(i) + "' x='" + std::to_string(i * 2) +
             "' width='2' height='2' filter='url(#f)'/>";
  }
  hosts += "</svg>";
  auto fixture = MakeFilteredExternalUseFixture(hosts);
  Renderer renderer;
  auto work = ExternalUseWorkBudget(32);
  RendererDriver driver(renderer, false, nullptr, work);
  auto access = fixture.document.writeAccess();
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(fixture.document, false, warnings);
  RenderViewport viewport;
  viewport.size = Vector2d(128, 2);
  renderer.beginFrame(viewport);
  for (int i = 0; i < 64; ++i) {
    const auto host = fixture.document.querySelector("#host" + std::to_string(i));
    ASSERT_TRUE(host.has_value());
    const Entity entity = host->entityHandle().entity();
    driver.drawEntityRangeIntoCurrentFrame(fixture.document.registry(), entity, entity, viewport,
                                           Transform2d());
  }
  renderer.endFrame();
  const auto snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  EXPECT_THAT(PixelAt(snapshot, 1, 1), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(snapshot, 127, 1), test::IsTransparent());
  EXPECT_TRUE(work->rejected());
  EXPECT_THAT(*fixture.requests, ElementsAre("external.svg", "external.svg"));
  // A new real owner frame replenishes the same context, so its first occurrence renders again.
  driver.draw(fixture.document);
  const auto next = NormalizeSnapshot(renderer.takeSnapshot());
  EXPECT_THAT(PixelAt(next, 1, 1), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(next, 127, 1), test::IsTransparent());
}

TEST(RendererPublicApiTest, ExternalUseCurrentFrameMasksShareWorkAdmission) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in this variant (" << ActiveRendererBackendName()
                 << ")";
  }
  const std::string_view maskSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="130" height="2" viewBox="0 0 130 2">
        <defs><mask id="m" mask-type="alpha" maskUnits="userSpaceOnUse" x="0" y="0" width="2" height="2">
            <rect width="2" height="2" fill="white"/>
          </mask></defs><rect id="masked" width="2" height="2" mask="url(#m)"/>
      </svg>)svg";
  auto fixture = MakeFilteredExternalUseFixture(maskSource, "white");
  auto controlFixture = MakeFilteredExternalUseFixture(maskSource, "white");
  const std::string_view contentSource =
      "<svg xmlns='http://www.w3.org/2000/svg' width='130' height='2'>"
      "<defs><filter id='f' x='0' y='0' width='1' height='1'>"
      "<feImage href='external.svg'/></filter></defs>"
      "<rect width='2' height='2' filter='url(#f)'/></svg>";
  auto content = MakeFilteredExternalUseFixture(contentSource);
  auto controlContent = MakeFilteredExternalUseFixture(contentSource);
  SVGDocument background = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='130' height='2'>"
      "<rect width='2' height='2' fill='red'/></svg>");
  auto access = fixture.document.writeAccess();
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(fixture.document, false, warnings);
  const auto masked = fixture.document.querySelector("#masked");
  ASSERT_TRUE(masked.has_value());
  RenderViewport viewport;
  viewport.size = Vector2d(130, 2);
  const auto drawMask = [&](RendererDriver& driver, ExternalUseFixture& target,
                            ExternalUseFixture& maskContent) {
    const auto element = target.document.querySelector("#masked");
    EXPECT_TRUE(element.has_value());
    return driver.drawUnderEntityMaskIntoCurrentFrame(
        target.document.registry(), element->entityHandle().entity(), viewport, Transform2d(), [&] {
          driver.drawDocumentIntoCurrentFrame(maskContent.document, viewport, Transform2d());
          return true;
        });
  };
  // Independent first-admission control: the fixture actually renders blue through the mask.
  auto controlAccess = controlFixture.document.writeAccess();
  RendererUtils::prepareDocumentForRendering(controlFixture.document, false, warnings);
  Renderer control;
  RendererDriver controlDriver(control, false, nullptr, ExternalUseWorkBudget(32));
  control.beginFrame(viewport);
  ASSERT_TRUE(drawMask(controlDriver, controlFixture, controlContent));
  control.endFrame();
  const auto controlBitmap = NormalizeSnapshot(control.takeSnapshot());
  EXPECT_THAT(PixelAt(controlBitmap, 1, 1), test::Rgba(0, 0, 255, 255));

  Renderer renderer;
  auto work = ExternalUseWorkBudget(32);
  RendererDriver driver(renderer, false, nullptr, work);
  std::string rangeSource =
      "<svg xmlns='http://www.w3.org/2000/svg' width='130' height='2'>"
      "<defs><filter id='f' x='0' y='0' width='1' height='1'>"
      "<feImage href='external.svg'/></filter></defs>";
  for (int i = 0; i < 64; ++i) {
    rangeSource += "<rect id='r" + std::to_string(i) + "' x='" + std::to_string(2 + i * 2) +
                   "' width='2' height='2' filter='url(#f)'/>";
  }
  rangeSource += "</svg>";
  auto rangeFixture = MakeFilteredExternalUseFixture(rangeSource);
  auto rangeAccess = rangeFixture.document.writeAccess();
  RendererUtils::prepareDocumentForRendering(rangeFixture.document, false, warnings);
  renderer.beginFrame(viewport);
  for (int i = 0; i < 64; ++i) {
    const auto rect = rangeFixture.document.querySelector("#r" + std::to_string(i));
    ASSERT_TRUE(rect.has_value());
    const Entity entity = rect->entityHandle().entity();
    driver.drawEntityRangeIntoCurrentFrame(rangeFixture.document.registry(), entity, entity,
                                           viewport, Transform2d());
  }
  // Real range preparation consumes the allowance. The mask must preserve that refusal.
  driver.drawDocumentIntoCurrentFrame(background, viewport, Transform2d());
  EXPECT_TRUE(drawMask(driver, fixture, content));
  renderer.endFrame();
  const auto bitmap = NormalizeSnapshot(renderer.takeSnapshot());
  EXPECT_THAT(PixelAt(bitmap, 1, 1), test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(bitmap, 3, 1), test::Rgba(0, 0, 255, 255));
  EXPECT_TRUE(work->rejected());
  EXPECT_THAT(*content.requests, ElementsAre("external.svg", "external.svg"));
}

TEST(RendererPublicApiTest, SharedMaskReplaysForSecondUseInCurrentFrame) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="4">
      <defs>
        <mask id="mask" mask-type="alpha" maskUnits="objectBoundingBox"
              maskContentUnits="objectBoundingBox" x="0" y="0" width="1" height="1">
          <rect width="1" height="1" fill="white"/>
        </mask>
        <rect id="tile" width="4" height="4" mask="url(#mask)"/>
      </defs>
      <use href="#tile"/><use href="#tile" x="8"/>
    </svg>)svg");
  SVGDocument content = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='4'>"
      "<rect width='16' height='4'/></svg>");
  SVGDocument expected = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='4'>"
      "<rect width='4' height='4'/><rect x='8' width='4' height='4'/></svg>");

  auto access = document.writeAccess();
  auto contentAccess = content.writeAccess();
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  const auto tile = document.querySelector("#tile");
  ASSERT_THAT(tile, testing::Ne(std::nullopt));
  std::vector<std::pair<int, Entity>> maskedInstances;
  for (auto [entity, instance] :
       document.registry().view<components::RenderingInstanceComponent>().each()) {
    if (instance.dataEntity == tile->entityHandle().entity() && instance.mask) {
      maskedInstances.emplace_back(instance.drawOrder, entity);
    }
  }
  std::ranges::sort(maskedInstances);
  ASSERT_THAT(maskedInstances, testing::SizeIs(2));

  RenderViewport viewport;
  viewport.size = Vector2d(16, 4);
  Renderer renderer;
  RendererDriver driver(renderer);
  renderer.beginFrame(viewport);
  for (const auto& [drawOrder, entity] : maskedInstances) {
    SCOPED_TRACE(drawOrder);
    EXPECT_TRUE(driver.drawUnderEntityMaskIntoCurrentFrame(
        document.registry(), entity, viewport, Transform2d(), [&] {
          driver.drawDocumentIntoCurrentFrame(content, viewport, Transform2d());
          return true;
        }));
  }
  renderer.endFrame();

  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                       NormalizeSnapshot(expectedRenderer.takeSnapshot()),
                                       "shared-mask-second-use-current-frame",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseFeImageSharesOwnerWorkAdmission) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in this variant (" << ActiveRendererBackendName()
                 << ")";
  }
  auto fixture = MakeFilteredExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><filter id="f" x="0" y="0" width="1" height="1">
          <feImage href="external.svg"/>
        </filter></defs><rect width="8" height="8" filter="url(#f)"/>
      </svg>)svg");
  Renderer renderer;
  auto work = ExternalUseWorkBudget(0);
  RendererDriver driver(renderer, false, nullptr, work);
  driver.draw(fixture.document);
  const auto snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  EXPECT_THAT(PixelAt(snapshot, 4, 4), test::IsTransparent());
  EXPECT_TRUE(work->rejected());
  EXPECT_THAT(*fixture.requests, ElementsAre("external.svg", "external.svg"));
}

TEST(RendererPublicApiTest, ExternalUseSeparateDriversShareCurrentFrameWork) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in this variant (" << ActiveRendererBackendName()
                 << ")";
  }
  auto fixture = MakeFilteredExternalUseFixture(
      "<svg xmlns='http://www.w3.org/2000/svg' width='2' height='2'>"
      "<defs><filter id='f' x='0' y='0' width='1' height='1'>"
      "<feImage href='external.svg'/></filter></defs>"
      "<rect id='host' width='2' height='2' filter='url(#f)'/></svg>");
  SVGDocument background = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='2' height='2'>"
      "<rect width='2' height='2' fill='red'/></svg>");
  auto access = fixture.document.writeAccess();
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(fixture.document, false, warnings);
  const auto host = fixture.document.querySelector("#host");
  ASSERT_TRUE(host.has_value());
  const Entity entity = host->entityHandle().entity();
  Renderer renderer;
  auto work = ExternalUseWorkBudget(32);
  RenderViewport viewport;
  viewport.size = Vector2d(2, 2);
  renderer.beginFrame(viewport);
  for (int i = 0; i < 64; ++i) {
    RendererDriver driver(renderer, false, nullptr, work);
    driver.drawDocumentIntoCurrentFrame(background, viewport, Transform2d());
    driver.drawEntityRangeIntoCurrentFrame(fixture.document.registry(), entity, entity, viewport,
                                           Transform2d());
  }
  renderer.endFrame();
  EXPECT_THAT(PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), 1, 1),
              test::Rgba(255, 0, 0, 255));
  EXPECT_TRUE(work->rejected());
}

TEST(RendererPublicApiTest, ExternalUseSnapshotRecorderSharesOwnerWorkAdmission) {
  auto fixture = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="external.svg#tile" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  Renderer renderer;
  auto work = ExternalUseWorkBudget(0);
  RendererDriver driver(renderer, false, nullptr, work);
  const RenderSnapshot snapshot = driver.captureRenderSnapshot(fixture.document);
  driver.draw(snapshot);
  const auto bitmap = NormalizeSnapshot(renderer.takeSnapshot());
  EXPECT_THAT(PixelAt(bitmap, 4, 4), test::IsTransparent());
  EXPECT_TRUE(work->rejected());
  EXPECT_THAT(*fixture.requests, ElementsAre("external.svg"));
}

TEST(RendererPublicApiTest, ExternalUseCallerSelfHandlePreservesHostAndSiblings) {
  auto alias = std::make_shared<std::weak_ptr<DocumentState>>();
  auto requests = std::make_shared<std::vector<std::string>>();
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<ExternalUseResourceLoader>("unused", requests);
  settings.svgParseCallback = [alias](const std::vector<uint8_t>&,
                                      ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    return alias->lock();
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect id="tile" width="4" height="4" fill="red"/>
        <use href="external.svg#tile" fill="green"/>
        <rect x="4" width="4" height="4" fill="blue"/>
      </svg>)svg",
      warnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  *alias = document.handle();
  const auto source = document.source();
  for (int frame = 0; frame < 2; ++frame) {
    const auto snapshot = RenderPublicDocument(document);
    EXPECT_THAT(PixelAt(snapshot, 1, 1), test::Rgba(255, 0, 0, 255));
    EXPECT_THAT(PixelAt(snapshot, 5, 1), test::Rgba(0, 0, 255, 255));
    EXPECT_EQ(document.source(), source);
  }
  EXPECT_THAT(*requests, ElementsAre("external.svg"));
  // The caller deliberately supplied an alias; remove its cache self-reference during teardown.
  auto access = document.writeAccess();
  document.registry().clear<components::ExternalUseComponent>();
  document.registry().ctx().erase<components::SubDocumentCache>();
}

TEST(RendererPublicApiTest, ExternalUseCallerAncestorHandlePreservesHostAndSiblings) {
  auto root = std::make_shared<std::weak_ptr<DocumentState>>();
  auto child = std::make_shared<std::weak_ptr<DocumentState>>();
  auto requests = std::make_shared<std::vector<std::string>>();
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>();
  SVGDocument::Settings settings;
  settings.resourceFamilyBudget = family;
  settings.resourceLoader = std::make_unique<ExternalUseResourceLoader>("unused", requests);
  settings.svgParseCallback = [root, child, requests, family](
                                  const std::vector<uint8_t>&,
                                  ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    SVGDocument::Settings nested;
    nested.resourceFamilyBudget = family;
    nested.resourceLoader = std::make_unique<ExternalUseResourceLoader>("unused", requests);
    nested.svgParseCallback = [root](const std::vector<uint8_t>&,
                                     ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
      return root->lock();
    };
    auto parsed = parser::SVGParser::ParseSVG(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="4" height="4">
          <g id="fragment"><use href="external.svg#tile" fill="green"/>
            <rect width="4" height="4" fill="lime"/></g>
        </svg>)svg",
        warnings, parser::SVGParser::Options(), std::move(nested));
    if (parsed.hasError()) {
      return std::nullopt;
    }
    *child = parsed.result().handle();
    return child->lock();
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="12" height="4">
        <rect id="tile" width="4" height="4" fill="red"/>
        <use href="external.svg" x="4"/>
        <rect x="8" width="4" height="4" fill="blue"/>
      </svg>)svg",
      warnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  *root = document.handle();
  const auto source = document.source();
  for (int frame = 0; frame < 2; ++frame) {
    const auto snapshot = RenderPublicDocument(document);
    EXPECT_THAT(PixelAt(snapshot, 1, 1), test::Rgba(255, 0, 0, 255));
    EXPECT_THAT(PixelAt(snapshot, 5, 1), test::Rgba(0, 255, 0, 255));
    EXPECT_THAT(PixelAt(snapshot, 9, 1), test::Rgba(0, 0, 255, 255));
    EXPECT_EQ(document.source(), source);
  }
  EXPECT_THAT(*requests, ElementsAre("external.svg", "external.svg"));
  // Break only the synthetic callback alias edges after verifying cache reuse across both frames.
  const auto childHandle = child->lock();
  ASSERT_TRUE(static_cast<bool>(childHandle));
  SVGDocument childDocument = SVGDocument::CreateFromHandle(childHandle);
  auto childAccess = childDocument.writeAccess();
  childDocument.registry().clear<components::ExternalUseComponent>();
  childDocument.registry().ctx().erase<components::SubDocumentCache>();
  auto access = document.writeAccess();
  document.registry().clear<components::ExternalUseComponent>();
  document.registry().ctx().erase<components::SubDocumentCache>();
}

TEST(RendererPublicApiTest, ExternalUseHostSpecificityDoesNotOverrideExplicitChildPaint) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="external.svg#tile" style="fill:blue !important"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="tile" width="8" height="8" fill="red"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::Rgba(255, 0, 0, 255));
}

TEST(RendererPublicApiTest, ExternalUseTwoHostRelativeFontInstancesRemainIndependent) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="8">
        <use href="external.svg#tile" font-size="4" fill="red"/>
        <use href="external.svg#tile" x="16" font-size="8" fill="blue"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="8" font-size="40">
        <rect id="tile" width="1em" height="8" font-size="150%"/>
      </svg>)svg");
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="8">
        <rect width="6" height="8" fill="red"/>
        <rect x="16" width="12" height="8" fill="blue"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(
      actual.bitmap, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseRejectedHostPatternUsesSolidFillFallback) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="blue"/></pattern></defs>
        <use href="external.svg#tile" fill="url(#p) red"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="lime"/></pattern></defs>
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="red"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-use-pattern-fill-fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseRejectedHostPatternUsesConsumerCurrentColorFallback) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" color="blue">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="blue"/></pattern></defs>
        <use href="external.svg#tile" fill="url(#p) currentColor"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="lime"/></pattern></defs>
        <rect id="tile" width="8" height="8" color="red"/>
      </svg>)svg");
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="red"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-use-pattern-current-color-fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseRejectedHostPatternUsesStrokeFallback) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="blue"/></pattern></defs>
        <use href="external.svg#tile" fill="none" stroke="url(#p) red" stroke-width="2"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="lime"/></pattern></defs>
        <rect id="tile" x="2" y="2" width="4" height="4"/>
      </svg>)svg");
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect x="2" y="2" width="4" height="4" fill="none" stroke="red" stroke-width="2"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-use-pattern-stroke-fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseExplicitChildPatternOverridesHostFallback) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="blue"/></pattern></defs>
        <use href="external.svg#tile" fill="url(#p) red"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="lime"/></pattern></defs>
        <rect id="tile" width="8" height="8" fill="url(#p)"/>
      </svg>)svg");
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="lime"/>
      </svg>)svg");
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-use-explicit-child-pattern",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseHostPatternsFailClosedDespiteChildIdCollision) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="blue"/></pattern></defs>
        <use href="external.svg#tile" fill="url(#p)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <defs><pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
          <rect width="8" height="8" fill="red"/></pattern></defs>
        <rect id="tile" width="8" height="8"/>
      </svg>)svg");
  EXPECT_THAT(
      actual.renderWarnings,
      testing::Contains("External-use inherited cross-document URL resource is unsupported"));
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 4), test::IsTransparent());
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect width="8" height="8" fill="none"/>
      </svg>)svg");
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-use-pattern-without-fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseInheritedMarkersFailClosedWithoutChildLookup) {
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs><marker id="m" markerUnits="userSpaceOnUse" markerWidth="6" markerHeight="6"
          refX="3" refY="3"><rect width="6" height="6" fill="blue"/></marker></defs>
        <use href="external.svg#path" fill="none" stroke="black" marker-start="url(#m)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs><marker id="m" markerUnits="userSpaceOnUse" markerWidth="6" markerHeight="6"
          refX="3" refY="3"><rect width="6" height="6" fill="red"/></marker></defs>
        <path id="path" d="M4,4 L12,4"/>
      </svg>)svg");
  EXPECT_THAT(
      actual.renderWarnings,
      testing::Contains("External-use inherited cross-document URL resource is unsupported"));
  EXPECT_THAT(PixelAt(actual.bitmap, 4, 2), test::IsTransparent());
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
}

constexpr std::string_view kExternalUseHostSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="external.svg#tile"/>
      </svg>)svg";

/// The `x="bad"` attribute makes the referenced sub-document emit a parse warning when it is loaded
/// while the host is prepared for rendering.
constexpr std::string_view kExternalUseChildWithParseWarningSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <rect id="tile" x="bad" width="8" height="8" fill="lime"/>
      </svg>)svg";

constexpr std::string_view kUnresolvedUseSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="#missing"/>
      </svg>)svg";

/// Parses kExternalUseHostSvg with a loader serving kExternalUseChildWithParseWarningSvg.
SVGDocument ParseExternalUseHostWithChildWarning() {
  SVGDocument::Settings settings;
  settings.resourceLoader =
      std::make_unique<ExternalUseResourceLoader>(kExternalUseChildWithParseWarningSvg);
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(kExternalUseHostSvg, warnings,
                                            parser::SVGParser::Options(), std::move(settings));
  EXPECT_FALSE(parsed.hasError());
  return std::move(parsed.result());
}

constexpr std::string_view kChildParseWarning = "Invalid length or percentage";
constexpr std::string_view kUnresolvedUseWarning =
    "Warning: Failed to resolve shadow tree target with href '#missing'";

TEST(RendererPublicApiTest, DrawWithoutWarningSinkKeepsExternalUseWarningsOffStderr) {
  SVGDocument document = ParseExternalUseHostWithChildWarning();
  Renderer renderer;
  testing::internal::CaptureStderr();
  renderer.draw(document);
  EXPECT_THAT(testing::internal::GetCapturedStderr(),
              testing::Not(testing::HasSubstr(kChildParseWarning)));
}

TEST(RendererPublicApiTest, DrawReportsExternalUseSubDocumentWarningsToSink) {
  SVGDocument document = ParseExternalUseHostWithChildWarning();
  Renderer renderer;
  ParseWarningSink warnings;
  testing::internal::CaptureStderr();
  renderer.draw(document, warnings);
  EXPECT_THAT(testing::internal::GetCapturedStderr(),
              testing::Not(testing::HasSubstr(kChildParseWarning)));
  EXPECT_THAT(WarningReasons(warnings), ElementsAre(kChildParseWarning));
}

/// Parses a host with two occurrences of an external subtree that itself holds an unresolved
/// `<use>`, which is only found when the sub-document is prepared for rendering, not when it is
/// loaded.
SVGDocument ParseExternalUseHostWithChildPreparationWarning() {
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<ExternalUseResourceLoader>(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <g id="tile"><use href="#missing"/></g>
      </svg>)svg");
  ParseWarningSink parseWarnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
        <use href="external.svg#tile"/>
        <use href="external.svg#tile" x="4"/>
      </svg>)svg",
      parseWarnings, parser::SVGParser::Options(), std::move(settings));
  EXPECT_FALSE(parsed.hasError());
  return std::move(parsed.result());
}

TEST(RendererPublicApiTest, DrawReportsExternalUseSubDocumentPreparationWarningsToSink) {
  // The child is prepared again for each of the two occurrences and on every draw, but the warning
  // is delivered once.
  SVGDocument document = ParseExternalUseHostWithChildPreparationWarning();
  // Verbose, so the stderr check shows the sink takes precedence over printing.
  Renderer renderer(RendererOptions{.verbose = true});
  ParseWarningSink firstDraw;
  testing::internal::CaptureStderr();
  renderer.draw(document, firstDraw);
  EXPECT_THAT(testing::internal::GetCapturedStderr(),
              testing::Not(testing::HasSubstr(kUnresolvedUseWarning)));
  EXPECT_THAT(WarningReasons(firstDraw), ElementsAre(kUnresolvedUseWarning));
  ParseWarningSink secondDraw;
  renderer.draw(document, secondDraw);
  EXPECT_THAT(WarningReasons(secondDraw), testing::IsEmpty());
}

TEST(RendererPublicApiTest, DisabledSinkLeavesSubDocumentPreparationWarningsForALaterSink) {
  SVGDocument document = ParseExternalUseHostWithChildPreparationWarning();
  Renderer renderer;
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  renderer.draw(document, disabled);
  ParseWarningSink collecting;
  renderer.draw(document, collecting);
  EXPECT_THAT(WarningReasons(collecting), ElementsAre(kUnresolvedUseWarning));
}

TEST(RendererPublicApiTest, TruncatedSubDocumentPreparationWarningsMarkTheHostSinkIncomplete) {
  // More distinct unresolved references than one sink retains, all found while the sub-document is
  // prepared for rendering.
  std::string child =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><g id="tile">)svg";
  for (std::size_t i = 0; i <= ParseWarningSink::kMaximumWarnings; ++i) {
    child += "<use href=\"#missing" + std::to_string(i) + "\"/>";
  }
  child += "</g></svg>";
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<ExternalUseResourceLoader>(child);
  ParseWarningSink parseWarnings;
  auto parsed = parser::SVGParser::ParseSVG(kExternalUseHostSvg, parseWarnings,
                                            parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  Renderer renderer;
  ParseWarningSink warnings;
  renderer.draw(document, warnings);
  EXPECT_THAT(warnings.warnings(), testing::SizeIs(ParseWarningSink::kMaximumWarnings));
  EXPECT_TRUE(warnings.resourceLimitExceeded());
}

TEST(RendererPublicApiTest, DrawReportsSameDocumentWarningsToSink) {
  SVGDocument document = ParseDocument(kUnresolvedUseSvg);
  Renderer renderer;
  ParseWarningSink warnings;
  renderer.draw(document, warnings);
  EXPECT_THAT(WarningReasons(warnings), ElementsAre(kUnresolvedUseWarning));
}

TEST(RendererPublicApiTest, RedrawOfUnchangedDocumentReportsNoRepeatedWarnings) {
  SVGDocument document = ParseExternalUseHostWithChildWarning();
  Renderer renderer;
  ParseWarningSink firstDraw;
  renderer.draw(document, firstDraw);
  ParseWarningSink secondDraw;
  renderer.draw(document, secondDraw);
  EXPECT_THAT(WarningReasons(firstDraw), ElementsAre(kChildParseWarning));
  EXPECT_THAT(WarningReasons(secondDraw), testing::IsEmpty());
}

TEST(RendererPublicApiTest, VerboseDrawWithoutWarningSinkPrintsWarnings) {
  SVGDocument document = ParseDocument(kUnresolvedUseSvg);
  Renderer renderer(RendererOptions{.verbose = true});
  testing::internal::CaptureStderr();
  renderer.draw(document);
  EXPECT_THAT(testing::internal::GetCapturedStderr(), testing::HasSubstr(kUnresolvedUseWarning));
}

TEST(RendererPublicApiTest, VerboseDrawWithWarningSinkDoesNotPrintWarnings) {
  for (const bool disabled : {false, true}) {
    SCOPED_TRACE(disabled ? "disabled sink" : "collecting sink");
    SVGDocument document = ParseDocument(kUnresolvedUseSvg);
    Renderer renderer(RendererOptions{.verbose = true});
    ParseWarningSink warnings = disabled ? ParseWarningSink::Disabled() : ParseWarningSink();
    testing::internal::CaptureStderr();
    renderer.draw(document, warnings);
    EXPECT_THAT(testing::internal::GetCapturedStderr(),
                testing::Not(testing::HasSubstr(kUnresolvedUseWarning)));
    if (disabled) {
      EXPECT_THAT(WarningReasons(warnings), testing::IsEmpty());
    } else {
      EXPECT_THAT(WarningReasons(warnings), ElementsAre(kUnresolvedUseWarning));
    }
  }
}

/// One RendererDriver entry point that prepares a document.
struct DriverEntryPoint {
  std::string_view name;
  ThreadingMode threadingMode = ThreadingMode::SingleThreaded;
  std::function<void(RendererDriver&, RendererInterface&, SVGDocument&)> run;
};

TEST(RendererPublicApiTest, DriverReportsWarningsToSinkFromEveryEntryPoint) {
  RenderViewport viewport;
  viewport.size = Vector2d(8, 8);
  const auto drawDocument = [](RendererDriver& driver, RendererInterface& /*renderer*/,
                               SVGDocument& document) { driver.draw(document); };
  const auto drawViewport = [viewport](RendererDriver& driver, RendererInterface& /*renderer*/,
                                       SVGDocument& document) {
    driver.draw(document, viewport, Transform2d());
  };
  const std::vector<DriverEntryPoint> entryPoints = {
      {"draw", ThreadingMode::SingleThreaded, drawDocument},
      {"draw concurrent", ThreadingMode::ConcurrentDom, drawDocument},
      {"draw viewport", ThreadingMode::SingleThreaded, drawViewport},
      {"draw viewport concurrent", ThreadingMode::ConcurrentDom, drawViewport},
      {"drawInterruptibly", ThreadingMode::SingleThreaded,
       [viewport](RendererDriver& driver, RendererInterface& /*renderer*/, SVGDocument& document) {
         EXPECT_TRUE(
             driver.drawInterruptibly(document, viewport, Transform2d(), [] { return false; }));
       }},
      {"captureRenderSnapshot", ThreadingMode::SingleThreaded,
       [](RendererDriver& driver, RendererInterface& /*renderer*/, SVGDocument& document) {
         (void)driver.captureRenderSnapshot(document);
       }},
      {"drawDocumentIntoCurrentFrame", ThreadingMode::SingleThreaded,
       [viewport](RendererDriver& driver, RendererInterface& renderer, SVGDocument& document) {
         DocumentWriteAccess access = document.writeAccess();
         renderer.beginFrame(viewport);
         driver.drawDocumentIntoCurrentFrame(document, viewport, Transform2d());
         renderer.endFrame();
       }},
  };
  for (const DriverEntryPoint& entryPoint : entryPoints) {
    SCOPED_TRACE(entryPoint.name);
    SVGDocument document = ParseDocument(kUnresolvedUseSvg);
    document.setThreadingMode(entryPoint.threadingMode);
    Renderer renderer;
    ParseWarningSink warnings;
    RendererDriver driver(renderer, /*verbose=*/true, nullptr, nullptr, &warnings);
    testing::internal::CaptureStderr();
    entryPoint.run(driver, renderer, document);
    EXPECT_THAT(testing::internal::GetCapturedStderr(),
                testing::Not(testing::HasSubstr(kUnresolvedUseWarning)));
    EXPECT_THAT(WarningReasons(warnings), ElementsAre(kUnresolvedUseWarning));
  }
}

/// The warnings that a streaming sink delivers while \ref document is drawn.
struct StreamedWarnings {
  /// The document that is drawn.
  SVGDocument& document;
  /// Number of warnings to accept.
  std::size_t accepted = ParseWarningSink::kMaximumWarnings;
  /// Reasons of the accepted warnings.
  std::vector<std::string> reasons;
  /// For each accepted warning, whether another thread could read the document.
  std::vector<bool> readable;

  /// A sink that delivers up to \p count warnings here. This object must outlive it.
  ParseWarningSink sink(std::size_t count = ParseWarningSink::kMaximumWarnings) {
    return ParseWarningSink::Streaming(
        count, ParseWarningSink::kMaximumWarningBytes, this,
        [](void* context, const ParseDiagnostic& warning) {
          return static_cast<StreamedWarnings*>(context)->consume(warning);
        });
  }

  bool consume(const ParseDiagnostic& warning) {
    if (reasons.size() == accepted) {
      return false;
    }
    bool canRead = false;
    std::thread([&] {
      canRead = DocumentReadAccess::tryAcquire(*document.handle()).has_value();
    }).join();
    reasons.emplace_back(warning.reason);
    readable.push_back(canRead);
    return true;
  }
};

/// A concurrent document whose first draw warns about a reference and about an inline SVG image.
SVGDocument ParseConcurrentDocumentWithWarnings() {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<use href='#missing'/><image width='8' height='8' href='" +
      SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg'>") + "'/></svg>");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  return document;
}

/// The reasons that a collecting sink receives for \ref ParseConcurrentDocumentWithWarnings.
std::vector<std::string> CollectedReasons() {
  SVGDocument document = ParseConcurrentDocumentWithWarnings();
  Renderer renderer;
  ParseWarningSink warnings;
  RendererDriver driver(renderer, /*verbose=*/false, nullptr, nullptr, &warnings);
  driver.draw(document);
  std::vector<std::string> reasons;
  for (const ParseDiagnostic& warning : warnings.warnings()) {
    reasons.emplace_back(warning.reason);
  }
  EXPECT_THAT(reasons, testing::SizeIs(testing::Ge(2u)));
  return reasons;
}

TEST(RendererPublicApiTest, StreamedWarningsArriveWhenOtherThreadsCanReadTheDocument) {
  if (!kThreadingEnabled) {
    GTEST_SKIP() << "Documents have no locks without threading";
  }
  RenderViewport viewport;
  viewport.size = Vector2d(8, 8);
  using Draw = std::function<void(RendererDriver&, SVGDocument&)>;
  const std::vector<std::pair<std::string_view, Draw>> draws = {
      {"draw", [](RendererDriver& driver, SVGDocument& document) { driver.draw(document); }},
      {"draw viewport",
       [&](RendererDriver& driver, SVGDocument& document) {
         driver.draw(document, viewport, Transform2d());
       }},
      {"drawInterruptibly",
       [&](RendererDriver& driver, SVGDocument& document) {
         EXPECT_THAT(
             driver.drawInterruptibly(document, viewport, Transform2d(), [] { return false; }),
             testing::IsTrue());
       }},
      {"captureRenderSnapshot",
       [](RendererDriver& driver, SVGDocument& document) {
         std::ignore = driver.captureRenderSnapshot(document);
       }},
  };
  const std::vector<std::string> expected = CollectedReasons();
  for (const auto& [name, draw] : draws) {
    SCOPED_TRACE(name);
    SVGDocument document = ParseConcurrentDocumentWithWarnings();
    StreamedWarnings streamed{document};
    ParseWarningSink sink = streamed.sink();
    Renderer renderer;
    RendererDriver driver(renderer, /*verbose=*/false, nullptr, nullptr, &sink);
    draw(driver, document);
    EXPECT_THAT(streamed.reasons, testing::ElementsAreArray(expected));
    EXPECT_THAT(streamed.readable, testing::Each(testing::IsTrue()));
  }
}

TEST(RendererPublicApiTest, StreamedWarningsKeepTheLimitsOfTheSink) {
  if (!kThreadingEnabled) {
    GTEST_SKIP() << "Documents have no locks without threading";
  }
  const std::string first = CollectedReasons().front();
  for (const bool consumerRefuses : {false, true}) {
    SCOPED_TRACE(consumerRefuses ? "consumer refuses" : "sink limit");
    SVGDocument document = ParseConcurrentDocumentWithWarnings();
    StreamedWarnings streamed{document};
    streamed.accepted = consumerRefuses ? 1 : 2;
    ParseWarningSink sink = streamed.sink(/*count=*/consumerRefuses ? 2 : 1);
    Renderer renderer;
    RendererDriver driver(renderer, /*verbose=*/false, nullptr, nullptr, &sink);
    driver.draw(document);
    EXPECT_THAT(streamed.reasons, ElementsAre(first));
    EXPECT_THAT(sink.retainedCount(), testing::Eq(1u));
    EXPECT_THAT(sink.resourceLimitExceeded(), testing::IsTrue());
    EXPECT_THAT(sink.warningAttempts(), testing::Ge(2u));
  }
}

TEST(RendererPublicApiTest, StreamedWarningsArriveBeforeDrawReturnsWhenTheCallerHasAccess) {
  if (!kThreadingEnabled) {
    GTEST_SKIP() << "Documents have no locks without threading";
  }
  const std::vector<std::string> expected = CollectedReasons();
  SVGDocument document = ParseConcurrentDocumentWithWarnings();
  StreamedWarnings streamed{document};
  ParseWarningSink sink = streamed.sink();
  Renderer renderer;
  const DocumentWriteAccess access = document.writeAccess();
  renderer.draw(document, sink);
  EXPECT_THAT(streamed.reasons, testing::ElementsAreArray(expected));
  EXPECT_THAT(streamed.readable, testing::Each(testing::IsFalse()));
}

TEST(RendererPublicApiTest, ConcurrentDomDrawWithoutWarningSinkKeepsStderrClean) {
  SVGDocument document = ParseDocument(kUnresolvedUseSvg);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  Renderer renderer;
  RendererDriver driver(renderer);
  testing::internal::CaptureStderr();
  driver.draw(document);
  EXPECT_THAT(testing::internal::GetCapturedStderr(),
              testing::Not(testing::HasSubstr(kUnresolvedUseWarning)));
}

/// Parse a document that shows \p imageSource in an inline `<image>`, next to a path and a text,
/// and switch it to \ref ThreadingMode::ConcurrentDom.
SVGDocument ParseConcurrentImageDocument(std::string_view imageSource) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='24' height='8'>"
      "<image id='image' width='8' height='8' href='" +
      SvgDataUrl(imageSource) +
      "'/><path id='path' d='M8 0h8v8h-8z' fill='red'/><text id='text' x='16' y='8'>ab</text>"
      "</svg>");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  return document;
}

constexpr std::string_view kRedImageSvg =
    "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
    "<rect width='8' height='8' fill='red'/></svg>";

TEST(RendererPublicApiTest, ConcurrentDomDrawParsesInlineSvgImage) {
  SVGDocument document = ParseDocument(SvgImageDocument(SvgDataUrl(kRedImageSvg)));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  Renderer renderer;
  {
    const DocumentWriteAccess access = document.writeAccess();
    renderer.draw(document);
  }
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(), "concurrent-inline-svg-image",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ConcurrentDomDrawParsesNestedInlineSvgImage) {
  const std::string middle = SvgImageDocument(SvgDataUrl(kRedImageSvg));
  SVGDocument document = ParseDocument(SvgImageDocument(SvgDataUrl(middle)));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  Renderer renderer;
  {
    const DocumentWriteAccess access = document.writeAccess();
    renderer.draw(document);
  }
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(), "concurrent-nested-svg-image",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ConcurrentDomDrawParsesInlineSvgImageSetAfterTheFirstDraw) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<image width='8' height='8'/></svg>");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  Renderer renderer;
  {
    const DocumentWriteAccess access = document.writeAccess();
    renderer.draw(document);
    document.querySelector("image")->setAttribute("href", SvgDataUrl(kRedImageSvg));
    renderer.draw(document);
  }
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(), "concurrent-edited-svg-image",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ConcurrentDomRenderElementAllowsPendingInlineSvgImage) {
  SVGDocument document = ParseConcurrentImageDocument(kRedImageSvg);
  Renderer renderer;
  const RendererBitmap actual = NormalizeSnapshot(
      renderer.renderElement(*document.querySelector("#path"), Vector2i(8, 8)).bitmap());
  editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(), "concurrent-element",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ConcurrentDomTextQueryAllowsPendingInlineSvgImage) {
  SVGDocument document = ParseConcurrentImageDocument(kRedImageSvg);
  EXPECT_THAT(document.querySelector("#text")->cast<SVGTextElement>().getNumberOfChars(),
              testing::Eq(2));
}

/// An inline SVG image that does not load: one that is cut off, or one with more elements than the
/// parser accepts.
std::string UnloadableInlineSvgImage(bool tooLarge) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>";
  if (tooLarge) {
    for (std::size_t i = 0; i <= parser::SVGParser::kDefaultMaximumTreeNodes; ++i) {
      source += "<g/>";
    }
    source += "</svg>";
  }
  return source;
}

class UnloadableInlineSvgImageTest : public testing::TestWithParam<bool> {};

TEST_P(UnloadableInlineSvgImageTest, ConcurrentDomDrawReportsAWarning) {
  SVGDocument document = ParseConcurrentImageDocument(UnloadableInlineSvgImage(GetParam()));
  Renderer renderer;
  ParseWarningSink warnings;
  {
    const DocumentWriteAccess access = document.writeAccess();
    renderer.draw(document, warnings);
  }
  EXPECT_THAT(WarningReasons(warnings), testing::Not(testing::IsEmpty()));
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  EXPECT_THAT(actual.dimensions, testing::Eq(Vector2i(24, 8)));
}

INSTANTIATE_TEST_SUITE_P(All, UnloadableInlineSvgImageTest, testing::Bool(),
                         [](const auto& info) { return info.param ? "TooLarge" : "Malformed"; });

/// Draw \p document, render its path and ask for the path's bounds, each on its own thread.
void UseFromSeveralThreads(SVGDocument& document) {
  RendererBitmap drawn;
  RendererBitmap element;
  std::optional<Box2d> bounds;
  std::latch start(3);
  {
    std::jthread drawThread([&] {
      Renderer renderer;
      start.arrive_and_wait();
      {
        const DocumentWriteAccess access = document.writeAccess();
        renderer.draw(document);
      }
      drawn = NormalizeSnapshot(renderer.takeSnapshot());
    });
    std::jthread elementThread([&] {
      Renderer renderer;
      const SVGElement path = *document.querySelector("#path");
      start.arrive_and_wait();
      element = NormalizeSnapshot(renderer.renderElement(path, Vector2i(8, 8)).bitmap());
    });
    std::jthread boundsThread([&] {
      const SVGPathElement path = document.querySelector("#path")->cast<SVGPathElement>();
      start.arrive_and_wait();
      bounds = path.worldBounds();
    });
  }
  EXPECT_THAT(drawn.dimensions, testing::Eq(Vector2i(24, 8)));
  editor::tests::CompareBitmapToBitmap(element, AnalyticRedImage(), "threads-element",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(bounds, testing::Optional(testing::Eq(Box2d(Vector2d(8, 0), Vector2d(16, 8)))));
}

TEST(RendererPublicApiTest, SeveralThreadsUseADocumentWithAPendingInlineSvgImage) {
  SVGDocument document = ParseConcurrentImageDocument(SvgImageDocument(SvgDataUrl(kRedImageSvg)));
  UseFromSeveralThreads(document);
}

/// Draw \p document on this thread as \ref ThreadingMode::SingleThreaded, which loads its images,
/// and then make it available to other threads.
void LoadImagesBeforeTheModeChange(SVGDocument& document) {
  document.setThreadingMode(ThreadingMode::SingleThreaded);
  Renderer renderer;
  renderer.draw(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
}

TEST(RendererPublicApiTest, SeveralThreadsUseAnInlineSvgImageLoadedBeforeTheModeChange) {
  SVGDocument document = ParseConcurrentImageDocument(SvgImageDocument(SvgDataUrl(kRedImageSvg)));
  LoadImagesBeforeTheModeChange(document);
  UseFromSeveralThreads(document);
}

TEST(RendererPublicApiTest, ImageSizeIsReadWhileAnotherThreadDrawsTheImage) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' "
      "height='8'><image id='image' href='" +
      SvgDataUrl(kRedImageSvg) + "'/></svg>");
  LoadImagesBeforeTheModeChange(document);
  SVGImageElement image = document.querySelector("#image")->cast<SVGImageElement>();
  constexpr int kRounds = 20;
  std::vector<std::optional<Box2d>> sizes;
  std::vector<testing::Matcher<std::optional<Box2d>>> expectedSizes;
  std::latch start(2);
  {
    std::jthread drawThread([&] {
      Renderer renderer;
      start.arrive_and_wait();
      for (int i = 0; i < kRounds; ++i) {
        const DocumentWriteAccess access = document.writeAccess();
        renderer.draw(document);
      }
    });
    start.arrive_and_wait();
    for (int i = 1; i <= kRounds; ++i) {
      // Moving the image makes the next query lay it out again from the size of its document.
      const double x = i % 2;
      image.setX(Lengthd(x));
      sizes.push_back(image.computedBounds());
      expectedSizes.push_back(
          testing::Optional(testing::Eq(Box2d(Vector2d(x, 0), Vector2d(x + 8, 8)))));
    }
  }
  EXPECT_THAT(sizes, testing::ElementsAreArray(expectedSizes));
  Renderer renderer;
  {
    const DocumentWriteAccess access = document.writeAccess();
    renderer.draw(document);
  }
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(), "image-size-while-drawing",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TwoDocumentsShareImageDocumentsInOppositeOrder) {
  const std::string blueSource =
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<rect width='8' height='8' fill='blue'/></svg>";
  const std::string redUrl = SvgDataUrl(kRedImageSvg);
  const std::string blueUrl = SvgDataUrl(blueSource);
  auto shared = std::make_shared<std::map<std::vector<uint8_t>, SVGDocumentHandle>>();
  const auto makeHost = [&](const std::string& first, const std::string& second) {
    SVGDocument::Settings settings;
    settings.svgParseCallback = [shared](const std::vector<uint8_t>& bytes,
                                         ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
      SVGDocumentHandle& handle = (*shared)[bytes];
      if (!handle) {
        SVGDocument image = ParseDocument(std::string(bytes.begin(), bytes.end()));
        image.setThreadingMode(ThreadingMode::ConcurrentDom);
        handle = image.handle();
      }
      return handle;
    };
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
        "<image id='a' width='8' height='8' href='" +
            first + "'/><image id='b' width='8' height='8' href='" + second + "'/></svg>",
        warnings, parser::SVGParser::Options(), std::move(settings));
    EXPECT_THAT(parsed, NoParseError());
    SVGDocument document = std::move(parsed.result());
    LoadImagesBeforeTheModeChange(document);
    return document;
  };
  SVGDocument redOnTop = makeHost(blueUrl, redUrl);
  SVGDocument blueOnTop = makeHost(redUrl, blueUrl);
  ASSERT_THAT(*shared, testing::SizeIs(2));

  std::latch start(2);
  const auto swapAndDraw = [&](SVGDocument& document, const std::string& first,
                               const std::string& second) {
    Renderer renderer;
    start.arrive_and_wait();
    for (int i = 0; i < 10; ++i) {
      const DocumentWriteAccess access = document.writeAccess();
      const bool swapped = i % 2 == 0;
      // A new reference to a cached document is admitted again.
      document.querySelector("#a")->setAttribute("href", swapped ? second : first);
      document.querySelector("#b")->setAttribute("href", swapped ? first : second);
      renderer.draw(document);
    }
  };
  {
    std::jthread firstThread([&] { swapAndDraw(redOnTop, blueUrl, redUrl); });
    std::jthread secondThread([&] { swapAndDraw(blueOnTop, redUrl, blueUrl); });
  }
  Renderer renderer;
  {
    const DocumentWriteAccess access = redOnTop.writeAccess();
    renderer.draw(redOnTop);
  }
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(actual, AnalyticRedImage(), "shared-image-documents",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Printed when an application callback would run with write access held. Debug builds print the
/// function that checks, release builds the message.
constexpr const char* kCallbackWithWriteAccess =
    "AssertNoDocumentWriteAccessForUserCallback|must not run while document write access is held";

TEST(RendererPublicApiDeathTest, ConcurrentDomRejectsAnApplicationParseCallbackDuringADraw) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  SVGDocument::Settings settings;
  settings.svgParseCallback = [](const std::vector<uint8_t>&,
                                 ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    return std::nullopt;
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(SvgImageDocument(SvgDataUrl(kRedImageSvg)), warnings,
                                            parser::SVGParser::Options(), std::move(settings));
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const DocumentWriteAccess access = document.writeAccess();
  EXPECT_DEATH(Renderer().draw(document), kCallbackWithWriteAccess);
}

TEST(RendererPublicApiDeathTest, ConcurrentDomRejectsAnApplicationLoaderDuringADraw) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<ExternalUseResourceLoader>(kRedImageSvg);
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(SvgImageDocument("external.svg"), warnings,
                                            parser::SVGParser::Options(), std::move(settings));
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const DocumentWriteAccess access = document.writeAccess();
  EXPECT_DEATH(Renderer().draw(document), kCallbackWithWriteAccess);
}

TEST(RendererPublicApiTest, DriverSnapshotCaptureWithoutWarningSinkKeepsStderrClean) {
  SVGDocument document = ParseDocument(kUnresolvedUseSvg);
  Renderer renderer;
  RendererDriver driver(renderer);
  testing::internal::CaptureStderr();
  const RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
  EXPECT_THAT(testing::internal::GetCapturedStderr(),
              testing::Not(testing::HasSubstr(kUnresolvedUseWarning)));
  (void)snapshot;
}

struct PostPathSceneResult {
  RendererBitmap bitmap;
  long characters = 0;
  double tailAdvance = 0.0;
  double firstAdvance = 0.0;
  Box2d tailExtent;
  std::vector<Vector2d> positions;
  std::optional<double> authoredOffsetX;
  double offsetAdvance = 0.0;
  bool offsetOwnerMatches = false;
};

std::string PostPathCoordinate(double value) {
  std::ostringstream result;
  result << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
  return result.str();
}

void ReadPostPathOffsetPremises(SVGDocument& document, PostPathSceneResult& result) {
  const auto offset = document.querySelector("#offset");
  const auto owner = document.querySelector("#owner");
  const auto label = document.querySelector("#label");
  if (!offset || !owner || !label) {
    return;
  }
  const auto offsetHandle = offset->unsafeEntityHandle();
  const auto& text = label->unsafeEntityHandle().get<components::ComputedTextComponent>();
  for (const auto& span : text.spans) {
    if (span.sourceEntity == offsetHandle.entity()) {
      result.offsetOwnerMatches = span.textPathSourceEntity == owner->unsafeEntityHandle().entity();
      if (!span.xList.empty() && span.xList[0].has_value()) {
        result.authoredOffsetX = span.xList[0]->value;
      }
    }
  }
  result.offsetAdvance =
      offset->cast<SVGTextContentElement>().getSubStringLength(0, 1).value_or(0.0);
}

/// Prepares self-contained scenes and public text metrics; comparisons remain at each call site.
PostPathSceneResult RenderPostPathScene(std::string_view markup, std::size_t tailIndex,
                                        std::string_view pathData = "M0 50H100",
                                        std::string_view pathAttributes = {},
                                        std::string_view pathAncestorAttributes = {},
                                        double rootFontSize = 16.0) {
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' width='384' height='320'><defs><g " +
      std::string(pathAncestorAttributes) + "><path id='p' d='" + std::string(pathData) + "' " +
      std::string(pathAttributes) +
      "/></g></defs><g transform='translate(20 80)'>"
      "<text id='label' font-family='sans-serif' font-size='" +
      PostPathCoordinate(rootFontSize) + "' text-anchor='start'>" + std::string(markup) +
      "</text></g></svg>";
  SVGDocument document = ParseDocument(source);
  const auto element = document.querySelector("#label");
  EXPECT_THAT(element, testing::Ne(std::nullopt));
  if (!element) {
    return {};
  }
  Renderer renderer;
  renderer.draw(document);
  const SVGTextElement label = element->cast<SVGTextElement>();
  PostPathSceneResult result;
  result.bitmap = NormalizeSnapshot(renderer.takeSnapshot());
  result.characters = label.getNumberOfChars();
  EXPECT_THAT(result.characters, Gt(0));
  const std::size_t visibleTailIndex =
      result.characters > 0 ? std::min(tailIndex, static_cast<std::size_t>(result.characters - 1))
                            : 0;
  result.tailAdvance = label.getSubStringLength(visibleTailIndex, 1).value_or(0.0);
  result.firstAdvance = label.getSubStringLength(0, 1).value_or(0.0);
  result.tailExtent = label.getExtentOfChar(visibleTailIndex).value_or(Box2d());
  EXPECT_THAT(result.tailAdvance, Gt(0.0));
  EXPECT_THAT(result.tailExtent.size().x, Gt(0.0));
  EXPECT_THAT(result.tailExtent.size().y, Gt(0.0));
  for (long index = 0; index < result.characters; ++index) {
    result.positions.push_back(
        ValueOrTestFailure(label.getStartPositionOfChar(static_cast<std::size_t>(index))));
  }
  ReadPostPathOffsetPremises(document, result);
  return result;
}

TEST(RendererPublicApiTest, PostTextPathCursorOpenEndpointMatchesExplicitTail) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual =
      RenderPostPathScene("<textPath href='#p'>M</textPath><tspan fill='blue'>M</tspan>", 1);
  const auto expected = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan x='100' y='50' fill='blue'>M</tspan>", 1);
  ASSERT_EQ(actual.characters, 2);
  ASSERT_EQ(expected.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  ASSERT_THAT(expected.tailExtent.size().x, Gt(0.0));
  ASSERT_THAT(expected.tailExtent.size().y, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_open_endpoint",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorExplicitXYRemainsIndependent) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan x='40' y='30' fill='blue'>M</tspan>", 1);
  const auto expected = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan x='40' y='30' fill='blue'>M</tspan>", 1);
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  EXPECT_THAT(actual.positions[1], testing::Eq(Vector2d(40.0, 30.0)));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap,
                                       "postpath_explicit_xy_control",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorXOnlyMatchesOrdinaryAxis) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto ordinary = RenderPostPathScene("M<tspan x='40'>M</tspan>", 1);
  ASSERT_EQ(ordinary.characters, 2);
  EXPECT_THAT(ordinary.positions[1], testing::Eq(Vector2d(40.0, 0.0)));
  const auto actual =
      RenderPostPathScene("<textPath href='#p'>M</textPath><tspan x='40' fill='blue'>M</tspan>", 1);
  const auto expected = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan x='40' y='0' fill='blue'>M</tspan>", 1);
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_x_only_axis",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorYOnlyMatchesOrdinaryAxis) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto ordinary = RenderPostPathScene("M<tspan y='30'>M</tspan>", 1);
  ASSERT_EQ(ordinary.characters, 2);
  ASSERT_THAT(ordinary.positions[1].x, Gt(0.0));
  EXPECT_THAT(ordinary.positions[1].y, testing::Eq(30.0));
  const auto actual =
      RenderPostPathScene("<textPath href='#p'>M</textPath><tspan y='30' fill='blue'>M</tspan>", 1);
  const auto expected = RenderPostPathScene("<textPath href='#p'>M</textPath><tspan x='" +
                                                PostPathCoordinate(ordinary.positions[1].x) +
                                                "' y='30' fill='blue'>M</tspan>",
                                            1);
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_y_only_axis",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorRelativeTailUsesOneNominalTranslation) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto ordinary = RenderPostPathScene("<tspan dx='7 2' dy='9 3'>MM</tspan>", 1);
  ASSERT_EQ(ordinary.characters, 2);
  const Vector2d separation = ordinary.positions[1] - ordinary.positions[0];
  ASSERT_THAT(separation.x, Gt(0.0));
  EXPECT_THAT(separation.y, testing::Eq(3.0));
  const auto actual = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan dx='7 2' dy='9 3' fill='blue'>MM</tspan>", 2);
  const auto expected = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan x='100' y='50' fill='blue'>M</tspan><tspan x='" +
          PostPathCoordinate(100.0 + separation.x) + "' y='53' fill='blue'>M</tspan>",
      2);
  ASSERT_EQ(actual.characters, 3);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap,
                                       "postpath_nominal_translation",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorDistinctPathOwnerDoesNotInheritOffset) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene(
      "<textPath href='#p' startOffset='17'><tspan dy='5'>M</tspan></textPath>"
      "<textPath path='M200 80H300' fill='blue'>M</textPath>",
      1);
  const auto expected = RenderPostPathScene(
      "<textPath href='#p' startOffset='17'><tspan dy='5'>M</tspan></textPath>"
      "<tspan x='200' y='80' fill='blue'>M</tspan>",
      1);
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_distinct_owner",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorAllOffPathUsesEndpoint) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene(
      "<textPath href='#p' startOffset='200'>M</textPath><tspan fill='blue'>M</tspan>", 1);
  const auto expected = RenderPostPathScene(
      "<textPath href='#p' startOffset='200'>M</textPath><tspan x='100' y='50' "
      "fill='blue'>M</tspan>",
      1);
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_all_clipped",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorEmptyTagRetainsOrdinaryPosition) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene("<textPath href='#p'/><tspan fill='blue'>M</tspan>", 0);
  const auto expected = RenderPostPathScene("<tspan fill='blue'>M</tspan>", 0);
  ASSERT_EQ(actual.characters, 1);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_empty_tag",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorNonemptyHiddenTextUsesEndpoint) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene(
      "<textPath href='#p' visibility='hidden'>M</textPath><tspan fill='blue'>M</tspan>", 1);
  const auto expected = RenderPostPathScene(
      "<textPath href='#p' visibility='hidden'>M</textPath>"
      "<tspan x='100' y='50' fill='blue'>M</tspan>",
      1);
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_hidden_nonempty",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorChildZeroProducerHasNoPaintWithExplicitTail) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene(
      "<textPath href='#p' font-size='0'>M</textPath>"
      "<tspan x='100' y='50' font-size='16' fill='blue'>M</tspan>",
      1);
  const auto expected =
      RenderPostPathScene("<tspan x='100' y='50' font-size='16' fill='blue'>M</tspan>", 0);
  EXPECT_EQ(actual.characters, 2);
  EXPECT_THAT(actual.firstAdvance, testing::DoubleEq(0.0));
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap,
                                       "postpath_child_zero_producer",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorRootZeroProducerRetainsAddressableCharacter) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan x='100' y='50' font-size='16' fill='blue'>M</tspan>",
      1, "M0 50H100", {}, {}, 0.0);
  const auto expected = RenderPostPathScene(
      "<tspan x='100' y='50' font-size='16' fill='blue'>M</tspan>", 0, "M0 50H100", {}, {}, 0.0);
  EXPECT_EQ(actual.characters, 2);
  EXPECT_THAT(actual.firstAdvance, testing::DoubleEq(0.0));
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap,
                                       "postpath_root_zero_producer",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorRootZeroCursorRequiresProducerPremises) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan font-size='16' fill='blue'>M</tspan>", 1, "M0 50H100",
      {}, {}, 0.0);
  const auto expected = RenderPostPathScene(
      "<tspan x='100' y='50' font-size='16' fill='blue'>M</tspan>", 0, "M0 50H100", {}, {}, 0.0);
  // Failed zero-advance/addressability premises remain producer failures, not cursor evidence.
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(actual.firstAdvance, testing::DoubleEq(0.0));
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_root_zero_cursor",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorReferencedOwnTransformExcludesOriginalAncestor) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view attributes = "transform='matrix(0 2 -1 0 70 5)'";
  constexpr std::string_view ancestor = "transform='translate(100 100)'";
  const auto actual =
      RenderPostPathScene("<textPath href='#p'>M</textPath><tspan fill='blue'>M</tspan>", 1,
                          "M0 50H100", attributes, ancestor);
  const auto expected = RenderPostPathScene(
      "<textPath href='#p'>M</textPath><tspan x='20' y='205' fill='blue'>M</tspan>", 1, "M0 50H100",
      attributes, ancestor);
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap,
                                       "postpath_effective_transform",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorClosedSingleLoopOffsetUsesEquivalentEndpoint) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderPostPathScene(
      "<textPath href='#p' startOffset='30'>M</textPath><tspan fill='blue'>M</tspan>", 1,
      "M20 60H100V100H20Z");
  const auto expected = RenderPostPathScene(
      "<textPath href='#p' startOffset='30'>M</textPath><tspan x='50' y='60' fill='blue'>M</tspan>",
      1, "M20 60H100V100H20Z");
  ASSERT_EQ(actual.characters, 2);
  ASSERT_THAT(expected.tailAdvance, Gt(0.0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap, "postpath_closed_offset",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorWhitespaceCannotInventOriginHit) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="120"><text
        id="label" font-family="sans-serif" font-size="16" text-anchor="start" x="40" y="80">A<tspan
        x="100" y="20"> </tspan><tspan x="200" y="80">M</tspan></text></svg>)svg");
  const auto actualBitmap = RenderPublicDocument(document);
  const auto element = document.querySelector("#label");
  ASSERT_TRUE(element.has_value());
  const SVGTextElement label = element->cast<SVGTextElement>();

  ASSERT_EQ(label.getNumberOfChars(), 3);
  ASSERT_EQ(label.getStartPositionOfChar(1), Vector2d(100.0, 20.0));
  ASSERT_THAT(label.getSubStringLength(1, 1), ::testing::Optional(Gt(0.0)));
  const auto& geometry = document.registry().get<components::ComputedTextGeometryComponent>(
      label.unsafeEntityHandle().entity());
  ASSERT_THAT(geometry.characters, testing::SizeIs(3));
  ASSERT_TRUE(geometry.characters[1].rendered);
  ASSERT_FALSE(geometry.characters[1].hasExtent);
  ASSERT_EQ(geometry.characters[1].extent, Box2d());

  const Box2d visibleExtent = ValueOrTestFailure(label.getExtentOfChar(2));
  ASSERT_THAT(visibleExtent.width(), Gt(0.0));
  ASSERT_THAT(visibleExtent.height(), Gt(0.0));
  ASSERT_EQ(label.getCharNumAtPosition((visibleExtent.topLeft + visibleExtent.bottomRight) / 2.0),
            2);
  EXPECT_EQ(label.getCharNumAtPosition(Vector2d::Zero()), -1);

  SVGDocument reference = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="120"><text
        id="label" font-family="sans-serif" font-size="16" text-anchor="start" x="40" y="80">A<tspan
        x="200" y="80">M</tspan></text></svg>)svg");
  const auto expectedBitmap = RenderPublicDocument(reference);
  ASSERT_FALSE(actualBitmap.empty());
  ASSERT_FALSE(expectedBitmap.empty());
  editor::tests::CompareBitmapToBitmap(actualBitmap, expectedBitmap,
                                       "postpath_whitespace_no_origin_hit",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorHiddenLogicalMetricsPreserveNoPaint) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument visible = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="120"><text
        id="label" font-family="sans-serif" font-size="16" text-anchor="start" x="100"
        y="60">M</text></svg>)svg");
  const auto visibleBitmap = RenderPublicDocument(visible);
  const auto visibleElement = visible.querySelector("#label");
  ASSERT_TRUE(visibleElement.has_value());
  const SVGTextElement visibleLabel = visibleElement->cast<SVGTextElement>();
  ASSERT_EQ(visibleLabel.getNumberOfChars(), 1);
  ASSERT_EQ(visibleLabel.getStartPositionOfChar(0), Vector2d(100.0, 60.0));
  ASSERT_THAT(visibleLabel.getSubStringLength(0, 1), ::testing::Optional(Gt(0.0)));
  ASSERT_FALSE(visibleBitmap.empty());

  SVGDocument hidden = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="120"><text
        id="label" font-family="sans-serif" font-size="16" text-anchor="start" x="100"
        y="60" visibility="hidden">M</text></svg>)svg");
  const auto hiddenBitmap = RenderPublicDocument(hidden);
  const auto hiddenElement = hidden.querySelector("#label");
  ASSERT_TRUE(hiddenElement.has_value());
  const SVGTextElement hiddenLabel = hiddenElement->cast<SVGTextElement>();
  EXPECT_EQ(hiddenLabel.getNumberOfChars(), visibleLabel.getNumberOfChars());
  EXPECT_EQ(hiddenLabel.getStartPositionOfChar(0), visibleLabel.getStartPositionOfChar(0));
  EXPECT_EQ(hiddenLabel.getEndPositionOfChar(0), visibleLabel.getEndPositionOfChar(0));
  EXPECT_THAT(hiddenLabel.getSubStringLength(0, 1),
              testing::Optional(
                  testing::DoubleEq(ValueOrTestFailure(visibleLabel.getSubStringLength(0, 1)))));
  EXPECT_THAT(
      hiddenLabel.getRotationOfChar(0),
      testing::Optional(testing::DoubleEq(ValueOrTestFailure(visibleLabel.getRotationOfChar(0)))));
  EXPECT_EQ(hiddenLabel.getCharNumAtPosition(Vector2d::Zero()), -1);

  SVGDocument blank =
      ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="120"/>)svg");
  const auto blankBitmap = RenderPublicDocument(blank);
  ASSERT_FALSE(hiddenBitmap.empty());
  ASSERT_FALSE(blankBitmap.empty());
  editor::tests::CompareBitmapToBitmap(hiddenBitmap, blankBitmap,
                                       "postpath_hidden_metrics_no_paint",
                                       editor::tests::PixelmatchIdentityParams());
}

SVGDocument MakeTextPathPairFontProbe(bool kerning = true) {
  if (!kerning) {
    return ParseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
          font-family="Public Sans" font-size="64" style="font-kerning:none">
          <text id="pair">AV</text><text id="first">A</text><text id="second">V</text>
        </svg>)svg");
  }
  return ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <text id="pair">AV</text><text id="first">A</text><text id="second">V</text>
      </svg>)svg");
}

TEST(RendererPublicApiTest, TextPathPairSplitMatchesUnsplitPixels) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument probe = MakeTextPathPairFontProbe();
  const auto pairedText = probe.querySelector("#pair")->cast<SVGTextElement>();
  ASSERT_EQ(pairedText.getNumberOfChars(), 2);
  const double paired = ValueOrTestFailure(pairedText.getStartPositionOfChar(1)).x -
                        ValueOrTestFailure(pairedText.getStartPositionOfChar(0)).x;
  const auto standaloneText = probe.querySelector("#first")->cast<SVGTextElement>();
  ASSERT_EQ(standaloneText.getNumberOfChars(), 1);
  const double separate = standaloneText.getComputedTextLength();
  ASSERT_GT(paired, 0.0);
  ASSERT_GT(separate, 0.0);
  ASSERT_NE(paired, separate) << "The actual font must provide a nonzero A-V kerning adjustment";
  SVGDocument split = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">A<tspan paint-order="stroke fill">V</tspan></textPath></text>
      </svg>)svg");
  SVGDocument whole = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">AV</textPath></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(whole);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(split), expected, "textpath-pair-split",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TextPathInvalidInlineAndFragmentFreeHrefPaintsBlank) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto loader = std::make_unique<ExternalUseResourceLoader>("unused");
  const ExternalUseResourceLoader* observedLoader = loader.get();
  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureStatic;
  settings.resourceLoader = std::move(loader);
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"
        xmlns:xlink="http://www.w3.org/1999/xlink" width="192" height="96">
        <defs><path id="path1" d="M8 64H184"/></defs>
        <rect x="8" y="8" width="24" height="24" fill="#27ae60"/>
        <text font-family="Public Sans" font-size="32">
          <textPath path="q" xlink:href="path1">Must not render</textPath>
        </text>
      </svg>)svg",
      warnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(parsed.hasError());
  SVGDocument invalid = std::move(parsed.result());
  SVGDocument blank = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="192" height="96">
        <rect x="8" y="8" width="24" height="24" fill="#27ae60"/>
      </svg>)svg");

  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(invalid), RenderPublicDocument(blank),
                                       "textpath-invalid-path-fragment-free-href",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(observedLoader->requests(), testing::IsEmpty())
      << "SecureStatic textPath resolution must not treat a fragment-free relative URL as the "
         "in-document #path1 reference or fetch it as an admitted external SVG";
}

TEST(RendererPublicApiTest, TextPathStretchCurvedGeometryDiffersFromAlign) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto glyphPaths = [](std::string_view method) {
    SVGDocument document = ParseDocument(
        "<svg xmlns='http://www.w3.org/2000/svg' width='224' height='128' "
        "font-family='Public Sans' font-size='36'><defs><path id='p' "
        "d='M8 72 C48 8 96 120 136 56 S192 24 216 80'/></defs><text>"
        "<textPath href='#p' method='" +
        std::string(method) + "'>e</textPath></text></svg>");
    (void)RenderPublicDocument(document);
    const auto text = document.querySelector("text");
    EXPECT_THAT(text, testing::Optional(_));
    if (!text) {
      return std::vector<Path>();
    }
    return document.registry().ctx().get<TextEngine>().computedGlyphPaths(
        text->unsafeEntityHandle());
  };

  const std::vector<Path> align = glyphPaths("align");
  const std::vector<Path> stretch = glyphPaths("stretch");
  ASSERT_THAT(align, testing::SizeIs(1));
  ASSERT_THAT(stretch, testing::SizeIs(align.size()));
  EXPECT_THAT(stretch.front().points(),
              testing::SizeIs(testing::Gt(align.front().points().size())));
  EXPECT_THAT(stretch.front().bounds(), testing::Ne(align.front().bounds()));
}

TEST(RendererPublicApiTest, TextPathStretchOnStraightPathsMatchesOrdinaryRotatedText) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto compare = [](std::string_view route, std::string_view ordinaryAttributes,
                          std::string_view label) {
    SVGDocument stretched = ParseDocument(
        "<svg xmlns='http://www.w3.org/2000/svg' width='160' height='160' "
        "font-family='Public Sans' font-size='48'><defs><path id='p' d='" +
        std::string(route) +
        "'/></defs><text><textPath href='#p' method='stretch'>I</textPath>"
        "</text></svg>");
    SVGDocument ordinary = ParseDocument(
        "<svg xmlns='http://www.w3.org/2000/svg' width='160' height='160' "
        "font-family='Public Sans' font-size='48'><text " +
        std::string(ordinaryAttributes) + ">I</text></svg>");
    editor::tests::CompareBitmapToBitmap(RenderPublicDocument(stretched),
                                         RenderPublicDocument(ordinary), label,
                                         editor::tests::PixelmatchIdentityParams());
  };

  compare("M80 24V144", "x='80' y='24' rotate='90'", "textpath-stretch-vertical");
  compare("M24 24L136 136", "x='24' y='24' rotate='45'", "textpath-stretch-diagonal");
}

TEST(RendererPublicApiTest, TextPathInlinePrecedenceAndInvalidFallbackHaveCanonicalPlacement) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  struct Result {
    RendererBitmap bitmap;
    std::vector<Vector2d> starts;
    std::vector<Vector2d> ends;
    std::vector<double> rotations;
  };
  const auto render = [](bool inlineWins) {
    constexpr std::string_view kCurve = "M20 100 C35 135 85 135 100 100 C115 65 165 65 180 100";
    const std::string path = inlineWins ? std::string(kCurve) : "Invalid path";
    const std::string transform =
        inlineWins ? " transform='translate(100 100) rotate(90) translate(-100 -100)'" : "";
    SVGDocument document = ParseDocument(
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' "
        "width='200' height='200' viewBox='0 0 200 200'>"
        "<defs><path id='hrefPath' d='" +
        std::string(kCurve) + "'" + transform + "/></defs><path d='" + std::string(kCurve) +
        "' fill='none' stroke='gray'/><text id='text1' font-family='Noto Sans' font-size='21'>"
        "<textPath path='" +
        path + "' xlink:href='#hrefPath'>Text along a svg path</textPath></text></svg>");
    const auto fontPath =
        Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/NotoSans-Regular.ttf");
    std::ifstream file(fontPath, std::ios::binary);
    auto bytes = std::make_shared<const std::vector<uint8_t>>(std::istreambuf_iterator<char>(file),
                                                              std::istreambuf_iterator<char>());
    EXPECT_THAT(*bytes, testing::Not(testing::IsEmpty()));
    css::FontFaceSource source;
    source.kind = css::FontFaceSource::Kind::Data;
    source.payload = bytes;
    source.trusted = true;
    css::FontFace face;
    face.familyName = "Noto Sans";
    face.sources.push_back(std::move(source));
    auto& registry = document.registry();
    auto& fonts = registry.ctx().emplace<FontManager>(registry);
    fonts.addFontFace(face);
    const FontHandle handle = fonts.findFont("Noto Sans");
    EXPECT_THAT(handle, testing::Ne(FontHandle()));
    if (handle != FontHandle()) {
      EXPECT_THAT(fonts.fontData(handle), testing::ElementsAreArray(*bytes));
    }
    Result result{.bitmap = RenderPublicDocument(document)};
    const auto element = document.querySelector("#text1");
    EXPECT_THAT(element, testing::Optional(_));
    if (!element) {
      return result;
    }
    const SVGTextElement text = element->cast<SVGTextElement>();
    const long characters = text.getNumberOfChars();
    EXPECT_THAT(characters, testing::Gt(0));
    for (long index = 0; index < characters; ++index) {
      const std::size_t character = static_cast<std::size_t>(index);
      result.starts.push_back(ValueOrTestFailure(text.getStartPositionOfChar(character)));
      result.ends.push_back(ValueOrTestFailure(text.getEndPositionOfChar(character)));
      result.rotations.push_back(ValueOrTestFailure(text.getRotationOfChar(character)));
    }
    return result;
  };

  const Result precedence = render(/*inlineWins=*/true);
  const Result fallback = render(/*inlineWins=*/false);
  // hb-shape on the supplied Noto Sans Regular face, in design units (1000 per em).
  constexpr std::array<int, 21> kAdvances = {486, 544, 529, 361, 260, 561, 258, 605, 618, 615, 260,
                                             561, 260, 479, 508, 615, 260, 615, 561, 361, 618};
  ASSERT_THAT(precedence.starts, testing::SizeIs(kAdvances.size()));

  // Both cubics have identical speed. Integrate the derivative using Simpson's rule and
  // invert that integral by bisection, without using the renderer's path measurements.
  const auto distance = [](double end) {
    constexpr int kIntervals = 128;
    const double step = end / kIntervals;
    double sum = 0;
    for (int i = 0; i <= kIntervals; ++i) {
      const double t = i * step;
      const double dx = 45.0 + 210.0 * t * (1.0 - t);
      const double dy = 105.0 * (1.0 - 2.0 * t);
      const int weight = (i == 0 || i == kIntervals) ? 1 : (i % 2 ? 4 : 2);
      sum += weight * std::hypot(dx, dy);
    }
    return sum * step / 3.0;
  };
  const double halfLength = distance(1.0);
  double cursor = 0.0;
  for (std::size_t i = 0; i < kAdvances.size(); ++i) {
    SCOPED_TRACE(i);
    // The basic shaper applies each pair adjustment before the next glyph. The full
    // shaper folds it into the first glyph's advance. Only Te and ex have adjustments.
    const double advance = kAdvances[i] * 21.0 / 1000.0;
    const int pair = IsFullTextBuiltIn() ? 0 : (i == 0 ? 70 : (i == 1 ? 20 : 0));
    const double center = cursor + 0.5 * (advance + pair * 21.0 / 1000.0);
    cursor += advance;
    const bool second = center >= halfLength;
    const double localDistance = second ? center - halfLength : center;
    double lo = 0.0;
    double hi = 1.0;
    for (int j = 0; j < 40; ++j) {
      const double t = (lo + hi) * 0.5;
      if (distance(t) < localDistance) {
        lo = t;
      } else {
        hi = t;
      }
    }
    const double t = (lo + hi) * 0.5;
    const double x = (second ? 100.0 : 20.0) + t * (45.0 + t * (105.0 - 70.0 * t));
    const double height = second ? -105.0 : 105.0;
    const double y = 100.0 + height * t * (1.0 - t);
    const double dx = 45.0 + 210.0 * t * (1.0 - t);
    const double dy = height * (1.0 - 2.0 * t);
    const Vector2d mid = (precedence.starts[i] + precedence.ends[i]) * 0.5;
    EXPECT_NEAR(mid.x, x, 0.001);
    EXPECT_NEAR(mid.y, y, 0.001);
    EXPECT_NEAR(precedence.rotations[i], std::atan2(dy, dx) * 180.0 / std::numbers::pi, 0.001);
  }
  EXPECT_THAT(precedence.starts, testing::Eq(fallback.starts));
  EXPECT_THAT(precedence.ends, testing::Eq(fallback.ends));
  EXPECT_THAT(precedence.rotations, testing::Eq(fallback.rotations));
  editor::tests::CompareBitmapToBitmap(precedence.bitmap, fallback.bitmap,
                                       "textpath_path_precedence_invalid_fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TextPathStretchCurvedLowercaseEProducesGlyphGeometry) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="224" height="128"
        font-family="Public Sans" font-size="36">
        <defs><path id="p" d="M8 72 C48 8 96 120 136 56 S192 24 216 80"/></defs>
        <text><textPath href="#p" method="stretch">e</textPath></text>
      </svg>)svg");
  (void)RenderPublicDocument(document);
  const auto text = document.querySelector("text");
  ASSERT_TRUE(text.has_value());

  const std::vector<Path> glyphs =
      document.registry().ctx().get<TextEngine>().computedGlyphPaths(text->unsafeEntityHandle());

  ASSERT_THAT(glyphs, testing::SizeIs(1));
  EXPECT_FALSE(glyphs.front().empty());
}

TEST(RendererPublicApiTest, TextPathPairYOnlySpanMatchesUnsplitPixels) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument probe = MakeTextPathPairFontProbe();
  const auto pairedText = probe.querySelector("#pair")->cast<SVGTextElement>();
  ASSERT_EQ(pairedText.getNumberOfChars(), 2);
  const double paired = ValueOrTestFailure(pairedText.getStartPositionOfChar(1)).x -
                        ValueOrTestFailure(pairedText.getStartPositionOfChar(0)).x;
  const auto standaloneText = probe.querySelector("#first")->cast<SVGTextElement>();
  ASSERT_EQ(standaloneText.getNumberOfChars(), 1);
  const double separate = standaloneText.getComputedTextLength();
  ASSERT_GT(paired, 0.0);
  ASSERT_GT(separate, 0.0);
  ASSERT_NE(paired, separate) << "The actual font must provide a nonzero A-V kerning adjustment";
  SVGDocument split = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">A<tspan y="20">V</tspan></textPath></text>
      </svg>)svg");
  SVGDocument whole = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">AV</textPath></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(whole);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(split), expected,
                                       "textpath-pair-y-only-span",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TextPathPairEmptySpanMatchesUnsplitPixels) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument probe = MakeTextPathPairFontProbe();
  const auto pairedText = probe.querySelector("#pair")->cast<SVGTextElement>();
  ASSERT_EQ(pairedText.getNumberOfChars(), 2);
  const double paired = ValueOrTestFailure(pairedText.getStartPositionOfChar(1)).x -
                        ValueOrTestFailure(pairedText.getStartPositionOfChar(0)).x;
  const auto standaloneText = probe.querySelector("#first")->cast<SVGTextElement>();
  ASSERT_EQ(standaloneText.getNumberOfChars(), 1);
  const double separate = standaloneText.getComputedTextLength();
  ASSERT_GT(paired, 0.0);
  ASSERT_GT(separate, 0.0);
  ASSERT_NE(paired, separate) << "The actual font must provide a nonzero A-V kerning adjustment";
  SVGDocument split = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">A<tspan/><tspan>V</tspan></textPath></text>
      </svg>)svg");
  SVGDocument whole = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">AV</textPath></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(whole);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(split), expected,
                                       "textpath-pair-empty-span",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TextPathPairNoKerningMatchesUnsplitPixels) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument probe = MakeTextPathPairFontProbe(false);
  const auto pairedText = probe.querySelector("#pair")->cast<SVGTextElement>();
  ASSERT_EQ(pairedText.getNumberOfChars(), 2);
  const double paired = ValueOrTestFailure(pairedText.getStartPositionOfChar(1)).x -
                        ValueOrTestFailure(pairedText.getStartPositionOfChar(0)).x;
  const auto standaloneText = probe.querySelector("#first")->cast<SVGTextElement>();
  ASSERT_EQ(standaloneText.getNumberOfChars(), 1);
  const double separate = standaloneText.getComputedTextLength();
  ASSERT_GT(paired, 0.0);
  ASSERT_GT(separate, 0.0);
  ASSERT_DOUBLE_EQ(paired, separate) << "The SVG property must disable the actual pair kerning";
  SVGDocument split = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:none">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">A<tspan>V</tspan></textPath></text>
      </svg>)svg");
  SVGDocument whole = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:none">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">AV</textPath></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(whole);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(split), expected,
                                       "textpath-pair-no-kerning",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TextPathPairSeparateOwnersDoNotShareKerning) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument sharedText = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">A</textPath><textPath href="#p" startOffset="80">V</textPath></text>
      </svg>)svg");
  SVGDocument separateText = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="512" height="128"
        font-family="Public Sans" font-size="64" style="font-kerning:normal">
        <defs><path id="p" d="M16 88H496"/></defs>
        <text><textPath href="#p">A</textPath></text>
        <text><textPath href="#p" startOffset="80">V</textPath></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(separateText);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(sharedText), expected,
                                       "textpath-pair-separate-owners",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PostTextPathCursorClosedChunkUsesFirstAnchorAcrossStyleSpan) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto reference = RenderPostPathScene(
      "<textPath href='#p'>M<tspan text-anchor='start' fill='blue'>M</tspan></textPath>"
      "<tspan x='200' y='60' fill='green'>M</tspan>",
      2, "M0 64H128V192H0Z");
  ASSERT_EQ(reference.characters, 3);
  ASSERT_THAT(reference.tailAdvance, Gt(0.0));
  ASSERT_EQ(reference.positions[0], Vector2d(0.0, 64.0));
  ASSERT_THAT(reference.positions[1].x, Gt(reference.positions[0].x));
  ASSERT_EQ(reference.positions[1].y, 64.0);
  ASSERT_EQ(reference.positions[2], Vector2d(200.0, 60.0));
  const auto actual = RenderPostPathScene(
      "<textPath href='#p'>M<tspan text-anchor='end' fill='blue'>M</tspan></textPath>"
      "<tspan x='200' y='60' fill='green'>M</tspan>",
      2, "M0 64H128V192H0Z");
  ASSERT_EQ(actual.characters, 3);
  EXPECT_EQ(actual.positions[1], reference.positions[1]);
  editor::tests::CompareBitmapToBitmap(actual.bitmap, reference.bitmap,
                                       "postpath_closed_chunk_first_anchor",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ClosedTextPathAbsoluteXOutsideCircuitHasNoInk) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view path = "M20 30H45V55H20Z";
  const auto visible = RenderPostPathScene(
      "<textPath id='owner' href='#p'><tspan id='first'>A</tspan>"
      "<tspan id='offset' x='10' fill='red'>B</tspan></textPath>"
      "<tspan x='40' y='70' fill='green'>C</tspan>",
      2, path);
  const auto flatReference = RenderPostPathScene(
      "<textPath href='#p'><tspan>A</tspan></textPath>"
      "<tspan x='30' y='30' fill='red'>B</tspan>"
      "<tspan x='40' y='70' fill='green'>C</tspan>",
      2, path);
  ASSERT_TRUE(visible.authoredOffsetX.has_value());
  ASSERT_EQ(*visible.authoredOffsetX, 10.0);
  ASSERT_TRUE(visible.offsetOwnerMatches);
  ASSERT_GT(visible.offsetAdvance, 0.0);
  ASSERT_LT(visible.offsetAdvance, 30.0);
  ASSERT_FALSE(visible.bitmap.empty());
  ASSERT_FALSE(flatReference.bitmap.empty());
  editor::tests::CompareBitmapToBitmap(visible.bitmap, flatReference.bitmap,
                                       "closed_absolute_x_visible_control",
                                       editor::tests::PixelmatchIdentityParams());
  for (int absoluteX : {1000, -1000}) {
    SCOPED_TRACE(absoluteX);
    const std::string prefix =
        "<textPath id='owner' href='#p'><tspan>A</tspan>"
        "<tspan id='offset' x='" +
        std::to_string(absoluteX) + "' fill='red' ";
    const std::string suffix = ">B</tspan></textPath><tspan x='40' y='70' fill='green'>C</tspan>";
    const auto actual = RenderPostPathScene(prefix + suffix, 2, path);
    const auto expected = RenderPostPathScene(prefix + "visibility='hidden'" + suffix, 2, path);
    ASSERT_TRUE(actual.authoredOffsetX.has_value());
    ASSERT_EQ(*actual.authoredOffsetX, static_cast<double>(absoluteX));
    ASSERT_TRUE(actual.offsetOwnerMatches);
    ASSERT_GT(actual.offsetAdvance, 0.0);
    ASSERT_LT(actual.offsetAdvance, 30.0);
    ASSERT_FALSE(actual.bitmap.empty());
    ASSERT_FALSE(expected.bitmap.empty());
    ASSERT_THAT(actual.tailAdvance, Gt(0.0));
    ASSERT_THAT(expected.tailAdvance, Gt(0.0));
    editor::tests::CompareBitmapToBitmap(actual.bitmap, expected.bitmap,
                                         "closed_absolute_x_" + std::to_string(absoluteX),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, ExternalUseTextFragmentUsesHostStyleAndTransparentCanvas) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <use href="external.svg#label" fill="green" font-size="24"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40"
                 fill="red" font-size="8">
        <text id="label" x="4" y="28">Map</text>
      </svg>)svg");
  const auto expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <text x="4" y="28" fill="green" font-size="24">Map</text>
      </svg>)svg");
  ASSERT_THAT(actual.bitmap.empty(), testing::IsFalse());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  EXPECT_THAT(PixelAt(actual.bitmap, 0, 0), test::IsTransparent());
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external_text_host_style",
                                       editor::tests::PixelmatchIdentityParams());
}

/// A `data:` URL for one face from the hermetic resvg test font set, so a document can declare it
/// in a stylesheet. Yellowtail is a script face that looks nothing like the packaged fallback.
std::string HermeticFontDataUrl(std::string_view file) {
  const std::filesystem::path path(
      Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/" + std::string(file)));
  std::ifstream stream(path, std::ios::binary);
  const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(stream)),
                                   std::istreambuf_iterator<char>());
  EXPECT_THAT(bytes, testing::Not(testing::IsEmpty())) << path;
  return "data:font/ttf;base64," + EncodeBase64Data(bytes);
}

/// The `@font-face` rule declaring @p file as `HostFace`.
std::string HostFaceRule(std::string_view file = "Yellowtail-Regular.ttf") {
  return "@font-face { font-family: HostFace; src: url(" + HermeticFontDataUrl(file) + "); }";
}

/// The host document's `@font-face` rule for `HostFace`, as a `<style>` element.
std::string HostFaceStyle(std::string_view file = "Yellowtail-Regular.ttf") {
  return "<style>" + HostFaceRule(file) + "</style>";
}

/// Documents served by URL to every host parsed through one instance. Each source is parsed once,
/// so hosts referencing the same URL share one referenced document, as an application sharing a
/// sprite sheet between documents does.
class SharedDocuments {
public:
  explicit SharedDocuments(std::map<std::string, std::string, std::less<>> sources)
      : state_(std::make_shared<State>()) {
    state_->sources = std::move(sources);
  }

  /// Parse a host whose external references resolve to the shared documents.
  SVGDocument parse(std::string_view source) const {
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                              Settings(state_));
    EXPECT_FALSE(parsed.hasError());
    return std::move(parsed.result());
  }

  /// The shared document parsed from @p url's source, once a host has loaded it.
  SVGDocumentHandle handle(std::string_view url) const {
    const auto source = state_->sources.find(url);
    if (source == state_->sources.end()) {
      return nullptr;
    }
    const auto parsed = state_->parsed.find(source->second);
    return parsed == state_->parsed.end() ? nullptr : parsed->second;
  }

private:
  struct State {
    std::map<std::string, std::string, std::less<>> sources;
    std::map<std::string, SVGDocumentHandle, std::less<>> parsed;
    std::shared_ptr<components::DocumentResourceFamilyBudget> family =
        std::make_shared<components::DocumentResourceFamilyBudget>();
  };

  class Loader final : public ResourceLoaderInterface {
  public:
    explicit Loader(std::weak_ptr<State> state) : state_(std::move(state)) {}

    std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
        std::string_view url) override {
      const auto state = state_.lock();
      if (!state) {
        return ResourceLoaderError::NotFound;
      }
      const auto it = state->sources.find(url);
      if (it == state->sources.end()) {
        return ResourceLoaderError::NotFound;
      }
      return std::vector<uint8_t>(it->second.begin(), it->second.end());
    }

  private:
    std::weak_ptr<State> state_;
  };

  // The parsed documents keep these settings, so they refer to the state weakly.
  static SVGDocument::Settings Settings(const std::shared_ptr<State>& state) {
    SVGDocument::Settings settings;
    settings.resourceLoader = std::make_unique<Loader>(state);
    settings.resourceFamilyBudget = state->family;
    settings.svgParseCallback =
        [weak = std::weak_ptr<State>(state)](
            const std::vector<uint8_t>& bytes,
            ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
      const auto state = weak.lock();
      if (!state) {
        return std::nullopt;
      }
      std::string source(bytes.begin(), bytes.end());
      if (const auto it = state->parsed.find(source); it != state->parsed.end()) {
        return it->second;
      }
      auto child = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                               Settings(state));
      if (child.hasError()) {
        return std::nullopt;
      }
      SVGDocumentHandle handle = child.result().handle();
      state->parsed.emplace(std::move(source), handle);
      return handle;
    };
    return settings;
  }

  std::shared_ptr<State> state_;
};

/// Counts constructions of @p Component in one registry while alive: restyles construct computed
/// styles, and text layouts construct text geometry.
template <typename Component>
class ConstructionCount {
public:
  explicit ConstructionCount(Registry& registry) : registry_(registry) {
    registry_.on_construct<Component>().template connect<&ConstructionCount::onConstruct>(*this);
  }
  ~ConstructionCount() {
    registry_.on_construct<Component>().template disconnect<&ConstructionCount::onConstruct>(*this);
  }
  ConstructionCount(const ConstructionCount&) = delete;
  ConstructionCount& operator=(const ConstructionCount&) = delete;

  std::size_t count() const { return count_; }

private:
  void onConstruct(Registry&, Entity) { ++count_; }

  Registry& registry_;
  std::size_t count_ = 0;
};

/// A host 96x40 drawing `external.svg#label` in `HostFace` with @p style.
std::string HostFaceUseHost(std::string_view style) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" +
         std::string(style) +
         R"svg(<use href="external.svg#label" fill="green" font-size="24" font-family="HostFace"/>
         </svg>)svg";
}

/// The inline equivalent of \ref HostFaceUseHost.
RendererBitmap HostFaceInline(std::string_view style) {
  return RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" +
      std::string(style) +
      R"svg(<text x="4" y="28" fill="green" font-size="24" font-family="HostFace">Map</text>
      </svg>)svg");
}

constexpr std::string_view kHostFaceResource =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40" font-family="Arial">
      <text id="label" x="4" y="28">Map</text></svg>)svg";

// Lending fonts works in every text tier: where the tier cannot load the host's face, the text
// falls back exactly as the same content does in-document.
TEST(RendererPublicApiTest, ExternalUseHostFontFaceMatchesInlineInEveryTier) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderExternalUse(HostFaceUseHost(HostFaceStyle()), kHostFaceResource);
  const RendererBitmap expected = HostFaceInline(HostFaceStyle());
  ASSERT_THAT(expected.pixels, testing::Contains(Gt(0)));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external_host_font_any_tier",
                                       editor::tests::PixelmatchIdentityParams());
}

// One referenced document shared by two hosts that lend different faces under the same `<use>`
// style restyles for each host in turn, rather than reusing what it laid out for the other.
TEST(RendererPublicApiTest, SharedExternalTextRestylesWhenTheLentFontsChange) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SharedDocuments shared({{"external.svg", std::string(kHostFaceResource)}});
  SVGDocument first = shared.parse(HostFaceUseHost(HostFaceStyle("Yellowtail-Regular.ttf")));
  SVGDocument second = shared.parse(HostFaceUseHost(HostFaceStyle("NotoSerif-Regular.ttf")));
  (void)RenderPublicDocument(first);
  const SVGDocumentHandle child = shared.handle("external.svg");
  ASSERT_THAT(child, testing::NotNull());
  Registry& registry = child->registry();

  {
    ConstructionCount<components::ComputedStyleComponent> restyles(registry);
    (void)RenderPublicDocument(first);
    EXPECT_EQ(restyles.count(), 0u) << "the same host keeps the retained subtree";
  }
  for (SVGDocument* host : {&second, &first, &second}) {
    ConstructionCount<components::ComputedStyleComponent> restyles(registry);
    (void)RenderPublicDocument(*host);
    EXPECT_GT(restyles.count(), 0u) << "another host's lent fonts restyle the subtree";
  }
}

// Lending is constant work per occurrence: a host drawing one referenced text thousands of times
// builds its overlay once a frame, and a second frame neither restyles nor lays the text out again
// nor rebuilds the lent face set.
TEST(RendererPublicApiTest, ManyOccurrencesOfOneHostKeepTheLendingFastPath) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr int kUses = 2000;
  std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + HostFaceStyle();
  for (int i = 0; i < kUses; ++i) {
    source += R"svg(<use href="external.svg#label" font-size="4" font-family="HostFace"/>)svg";
  }
  source += "</svg>";
  SharedDocuments shared({{"external.svg", std::string(kHostFaceResource)}});
  SVGDocument document = shared.parse(source);
  Renderer renderer;
  RendererDriver driver(renderer);
  driver.draw(document);
  EXPECT_EQ(driver.textPreparationStatsForTesting().hostFontOverlayBuilds, 1u);

  const SVGDocumentHandle child = shared.handle("external.svg");
  ASSERT_THAT(child, testing::NotNull());
  Registry& registry = child->registry();
  const FontManager* fonts = registry.ctx().find<FontManager>();
  ASSERT_THAT(fonts, testing::NotNull());
  const size_t rebuilds = fonts->hostFontOverlayStats().rebuilds;
  ConstructionCount<components::ComputedStyleComponent> restyles(registry);
  ConstructionCount<components::ComputedTextGeometryComponent> layouts(registry);
  driver.draw(document);
  EXPECT_EQ(driver.textPreparationStatsForTesting().hostFontOverlayBuilds, 2u) << "once a frame";
  EXPECT_EQ(restyles.count(), 0u);
  EXPECT_EQ(layouts.count(), 0u);
  EXPECT_EQ(fonts->hostFontOverlayStats().rebuilds, rebuilds);
}

// A bounds query between frames measures external text with the host's fonts as they are then,
// not the overlay the last frame built: here the host's face is edited after a frame.
TEST(RendererPublicApiTest, BoundsQueryAfterAFrameBuildsTheHostsCurrentFonts) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SharedDocuments shared({{"external.svg", std::string(kHostFaceResource)}});
  SVGDocument document = shared.parse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">
        <style id="faces">)svg" +
      HostFaceRule("Yellowtail-Regular.ttf") +
      R"svg(</style><filter id="f"><feOffset/></filter>
        <g id="effect" filter="url(#f)"><use href="external.svg#label" fill="green"
          font-size="24" font-family="HostFace"/></g></svg>)svg");
  Renderer renderer;
  RendererDriver driver(renderer);
  driver.draw(document);
  const std::size_t builds = driver.textPreparationStatsForTesting().hostFontOverlayBuilds;
  ASSERT_GT(builds, 0u);

  auto faces = document.querySelector("#faces");
  ASSERT_THAT(faces, testing::Optional(testing::_));
  faces->cast<SVGStyleElement>().setContents(HostFaceRule("NotoSerif-Regular.ttf"));
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  auto effect = document.querySelector("#effect");
  ASSERT_THAT(effect, testing::Optional(testing::_));
  const Entity entity = effect->entityHandle().entity();
  const auto bounds = driver.computeEntityRangeBounds(
      document.registry(), entity, entity, RenderViewport{.size = Vector2d(96, 40)}, Transform2d());
  ASSERT_THAT(bounds, testing::Optional(testing::_));
  EXPECT_GT(driver.textPreparationStatsForTesting().hostFontOverlayBuilds, builds)
      << "the query builds the edited host's overlay instead of reusing the last frame's";
}

// An occurrence the frame's external work allowance refuses lends nothing and builds nothing.
TEST(RendererPublicApiTest, RefusedExternalOccurrenceLendsNoFonts) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  std::string resource = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">
      <g id="label"><text x="4" y="28">Map</text>)svg";
  for (int i = 0; i < 64; ++i) {
    resource += "<g/>";
  }
  resource += "</g></svg>";
  SharedDocuments shared({{"external.svg", resource}});
  SVGDocument document = shared.parse(HostFaceUseHost(HostFaceStyle()));
  components::StyleResourceBudget::Limits limits;
  limits.ruleElementMatches = 32;
  Renderer renderer;
  RendererDriver driver(renderer, false, nullptr,
                        std::make_shared<components::StyleResourceBudget>(limits));
  driver.draw(document);
  EXPECT_EQ(driver.textPreparationStatsForTesting().hostFontOverlayBuilds, 0u);
  EXPECT_THAT(NormalizeSnapshot(renderer.takeSnapshot()).pixels, testing::Each(0));
  if (const SVGDocumentHandle child = shared.handle("external.svg")) {
    if (const auto* fonts = child->registry().ctx().find<FontManager>()) {
      EXPECT_EQ(fonts->hostFontOverlayStats().rebuilds, 0u);
    }
  }
}

// The faces below arrive as untrusted `data:` URLs, which only the full text tier loads; the
// simple tier renders them with the fallback, so these comparisons cannot tell host fonts apart.
// Hosts lending different faces to one shared referenced document each draw their own face, in
// any order, and never the face another host lent before them.
TEST(RendererPublicApiTest, SharedExternalTextDrawsEachHostsFontFace) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  SharedDocuments shared({{"external.svg", std::string(kHostFaceResource)}});
  const std::string yellowtail = HostFaceStyle("Yellowtail-Regular.ttf");
  const std::string serif = HostFaceStyle("NotoSerif-Regular.ttf");
  SVGDocument first = shared.parse(HostFaceUseHost(yellowtail));
  SVGDocument second = shared.parse(HostFaceUseHost(serif));
  const RendererBitmap firstExpected = HostFaceInline(yellowtail);
  const RendererBitmap secondExpected = HostFaceInline(serif);
  ASSERT_THAT(firstExpected.pixels, testing::Ne(secondExpected.pixels));

  int frame = 0;
  for (const auto& [host, expected] :
       {std::pair{&first, &firstExpected}, std::pair{&second, &secondExpected},
        std::pair{&first, &firstExpected}}) {
    editor::tests::CompareBitmapToBitmap(RenderPublicDocument(*host), *expected,
                                         "shared_external_host_font_" + std::to_string(frame++),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// Editing the host's `@font-face` source changes the face its occurrences lend.
TEST(RendererPublicApiTest, ExternalTextFollowsAnEditedHostFontFace) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  SharedDocuments shared({{"external.svg", std::string(kHostFaceResource)}});
  SVGDocument host = shared.parse(HostFaceUseHost(
      R"(<style id="faces">)" + HostFaceRule("Yellowtail-Regular.ttf") + "</style>"));
  editor::tests::CompareBitmapToBitmap(
      RenderPublicDocument(host), HostFaceInline(HostFaceStyle("Yellowtail-Regular.ttf")),
      "edited_host_font_before", editor::tests::PixelmatchIdentityParams());
  auto faces = host.querySelector("#faces");
  ASSERT_THAT(faces, testing::Optional(testing::_));
  faces->cast<SVGStyleElement>().setContents(HostFaceRule("NotoSerif-Regular.ttf"));
  editor::tests::CompareBitmapToBitmap(
      RenderPublicDocument(host), HostFaceInline(HostFaceStyle("NotoSerif-Regular.ttf")),
      "edited_host_font_after", editor::tests::PixelmatchIdentityParams());
}

// A referenced document that references another passes on the fonts its own host lent it: two
// outer hosts lending different faces through the same middle and leaf documents each draw theirs.
TEST(RendererPublicApiTest, NestedExternalTextDrawsTheOuterHostsFontFace) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  SharedDocuments shared({
      {"middle.svg",
       R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">
         <g id="middle"><use href="leaf.svg#label"/></g></svg>)svg"},
      {"leaf.svg", std::string(kHostFaceResource)},
  });
  const auto outer = [&](std::string_view style) {
    return shared.parse(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" +
        std::string(style) +
        R"svg(<use href="middle.svg#middle" fill="green" font-size="24" font-family="HostFace"/>
        </svg>)svg");
  };
  const std::string yellowtail = HostFaceStyle("Yellowtail-Regular.ttf");
  const std::string serif = HostFaceStyle("NotoSerif-Regular.ttf");
  SVGDocument first = outer(yellowtail);
  SVGDocument second = outer(serif);
  int frame = 0;
  for (const auto& [host, style] : {std::pair{&first, &yellowtail}, std::pair{&second, &serif},
                                    std::pair{&first, &yellowtail}}) {
    editor::tests::CompareBitmapToBitmap(RenderPublicDocument(*host), HostFaceInline(*style),
                                         "nested_external_host_font_" + std::to_string(frame++),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// A referenced document whose `#tile` draws text that lives outside the fragment, in @p defs, in
/// `HostFace`.
std::string OutsideTextResource(std::string_view defs, std::string_view tile) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40"><defs>)svg" +
         std::string(defs) + "</defs>" + std::string(tile) + "</svg>";
}

/// Draw @p resource's `#tile` through hosts lending Yellowtail, then Noto Serif, then Yellowtail
/// again, then the document on its own; each must match the same content drawn in one document.
void ExpectOutsideTextFollowsEachHost(const std::string& label, std::string_view defs,
                                      std::string_view tile) {
  const std::string resource = OutsideTextResource(defs, tile);
  SharedDocuments shared({{"external.svg", resource}});
  const std::string yellowtail = HostFaceStyle("Yellowtail-Regular.ttf");
  const std::string serif = HostFaceStyle("NotoSerif-Regular.ttf");
  const auto host = [&](const std::string& style) {
    return shared.parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" +
                        style + R"svg(<use href="external.svg#tile"/></svg>)svg");
  };
  const auto inlineExpected = [&](const std::string& style) {
    return RenderInlineDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + style +
        "<defs>" + std::string(defs) + "</defs>" + std::string(tile) + "</svg>");
  };
  SVGDocument first = host(yellowtail);
  SVGDocument second = host(serif);
  const RendererBitmap firstExpected = inlineExpected(yellowtail);
  const RendererBitmap secondExpected = inlineExpected(serif);
  ASSERT_THAT(firstExpected.pixels, testing::Ne(secondExpected.pixels));
  int frame = 0;
  for (const auto& [document, expected] :
       {std::pair{&first, &firstExpected}, std::pair{&second, &secondExpected},
        std::pair{&first, &firstExpected}}) {
    editor::tests::CompareBitmapToBitmap(RenderPublicDocument(*document), *expected,
                                         label + "_" + std::to_string(frame++),
                                         editor::tests::PixelmatchIdentityParams());
  }
  // Drawn on its own, the document resolves only its own fonts.
  const SVGDocumentHandle child = shared.handle("external.svg");
  ASSERT_THAT(child, testing::NotNull());
  SVGDocument standalone = SVGDocument::CreateFromHandle(child);
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(standalone),
                                       RenderInlineDocument(resource), label + "_standalone",
                                       editor::tests::PixelmatchIdentityParams());
}

constexpr std::string_view kOutsideText =
    R"svg(<text x="4" y="28" font-size="24" fill="green" font-family="HostFace">Map</text>)svg";

// Text in a pattern outside the referenced fragment is laid out again for each host's fonts, and
// for the document's own fonts when it is drawn alone.
TEST(RendererPublicApiTest, PatternTextOutsideTheFragmentFollowsEachHost) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  ExpectOutsideTextFollowsEachHost(
      "outside_pattern_text",
      R"svg(<pattern id="p" patternUnits="userSpaceOnUse" width="96" height="40">)svg" +
          std::string(kOutsideText) + "</pattern>",
      R"svg(<rect id="tile" width="96" height="40" fill="url(#p)"/>)svg");
}

// The same for text in a marker.
TEST(RendererPublicApiTest, MarkerTextOutsideTheFragmentFollowsEachHost) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  ExpectOutsideTextFollowsEachHost(
      "outside_marker_text",
      R"svg(<marker id="m" markerUnits="userSpaceOnUse" markerWidth="96" markerHeight="40"
                    overflow="visible">)svg" +
          std::string(kOutsideText) + "</marker>",
      R"svg(<path id="tile" d="M0 0 L1 0" stroke="none" marker-start="url(#m)"/>)svg");
}

// The same for text in a clip path.
TEST(RendererPublicApiTest, ClipPathTextOutsideTheFragmentFollowsEachHost) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  ExpectOutsideTextFollowsEachHost(
      "outside_clip_text", R"svg(<clipPath id="c">)svg" + std::string(kOutsideText) + "</clipPath>",
      R"svg(<rect id="tile" width="96" height="40" fill="green" clip-path="url(#c)"/>)svg");
}

// In one frame, an occurrence of a document lends it the host's fonts and an `<image>` of the same
// document does not, whichever is drawn first.
TEST(RendererPublicApiTest, UseAndImageOfOneDocumentInOneFrameKeepTheirOwnFonts) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  constexpr std::string_view kResource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">
        <text id="label" x="4" y="28" fill="green" font-size="24" font-family="HostFace">Map</text>
      </svg>)svg";
  const std::string style = HostFaceStyle();
  const std::string use = R"svg(<use href="external.svg#label"/>)svg";
  const std::string image = R"svg(<image href="external.svg" x="96" width="96" height="40"/>)svg";
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="192" height="40">)svg" + style +
      R"svg(<text x="4" y="28" fill="green" font-size="24" font-family="HostFace">Map</text>
        <text x="100" y="28" fill="green" font-size="24" font-family="Unlent">Map</text></svg>)svg");
  for (const auto& [name, body] :
       {std::pair{"use_first", use + image}, std::pair{"image_first", image + use}}) {
    SCOPED_TRACE(name);
    SharedDocuments shared({{"external.svg", std::string(kResource)}});
    SVGDocument host =
        shared.parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="192" height="40">)svg" +
                     style + body + "</svg>");
    editor::tests::CompareBitmapToBitmap(RenderPublicDocument(host), expected,
                                         std::string("use_and_image_fonts_") + name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// A family the host declares with `@font-face` resolves for text in the referenced document,
// whether the text inherits the family from the referencing `<use>` or names it itself. The
// referenced document declares no faces, so without the host's faces both fall back.
TEST(RendererPublicApiTest, ExternalUseTextResolvesHostFontFace) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  const std::string inheritedHost =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + HostFaceStyle() +
      R"svg(<use href="external.svg#label" fill="green" font-size="24" font-family="HostFace"/>
      </svg>)svg";
  const std::string namedHost =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + HostFaceStyle() +
      R"svg(<use href="external.svg#named" fill="green" font-size="24"/></svg>)svg";
  constexpr std::string_view kResource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40" font-family="Arial">
        <text id="label" x="4" y="28">Map</text>
        <text id="named" x="4" y="28" font-family="HostFace">Map</text>
      </svg>)svg";
  const std::string expectedSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + HostFaceStyle() +
      R"svg(<text x="4" y="28" fill="green" font-size="24" font-family="HostFace">Map</text>
      </svg>)svg";
  const RendererBitmap expected = RenderInlineDocument(expectedSource);
  const RendererBitmap fallback = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">
        <text x="4" y="28" fill="green" font-size="24" font-family="HostFace">Map</text>
      </svg>)svg");
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  ASSERT_THAT(expected.pixels, testing::Contains(Gt(0)));
  // The comparison below can only fail when the host face is lost if the face changes the pixels.
  ASSERT_THAT(expected.pixels, testing::Ne(fallback.pixels));

  for (const auto& [name, host] : {std::pair{"inherited", std::string_view(inheritedHost)},
                                   std::pair{"named", std::string_view(namedHost)}}) {
    SCOPED_TRACE(name);
    const auto actual = RenderExternalUse(host, kResource);
    EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
    editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                         std::string("external_text_host_font_") + name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// The referenced document's own `@font-face` rule for a family outranks the host's rule for it, the
// same precedence its own rules have over a font provider.
TEST(RendererPublicApiTest, ExternalUseTextPrefersReferencedDocumentFontFace) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  const std::string ownStyle = "<style>@font-face { font-family: HostFace; src: url(" +
                               HermeticFontDataUrl("NotoSerif-Regular.ttf") + "); }</style>";
  const std::string host =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + HostFaceStyle() +
      R"svg(<use href="external.svg#label" fill="green" font-size="24" font-family="HostFace"/>
      </svg>)svg";
  const std::string resource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + ownStyle +
      R"svg(<text id="label" x="4" y="28">Map</text></svg>)svg";
  const RendererBitmap expected = RenderInlineDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + ownStyle +
      R"svg(<text x="4" y="28" fill="green" font-size="24" font-family="HostFace">Map</text>
      </svg>)svg");
  ASSERT_THAT(expected.pixels, testing::Contains(Gt(0)));
  const auto actual = RenderExternalUse(host, resource);
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external_text_own_font_wins",
                                       editor::tests::PixelmatchIdentityParams());
}

// Host fonts are lent only for an occurrence of an external `<use>`: the same document drawn as an
// `<image>` of the host, and drawn on its own after the occurrence, resolves only its own fonts.
TEST(RendererPublicApiTest, ExternalSvgImageAndStandaloneDrawDoNotSeeHostFontFace) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  constexpr std::string_view kResource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">
        <text id="label" x="4" y="28" fill="green" font-size="24" font-family="HostFace">Map</text>
      </svg>)svg";
  const RendererBitmap standalone = RenderInlineDocument(kResource);
  ASSERT_THAT(standalone.pixels, testing::Contains(Gt(0)));

  auto image = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + HostFaceStyle() +
          R"svg(<image href="external.svg" width="96" height="40"/></svg>)svg",
      kResource);
  const RendererBitmap imageBitmap = RenderPublicDocument(image.document);
  editor::tests::CompareBitmapToBitmap(imageBitmap, standalone, "external_image_no_host_font",
                                       editor::tests::PixelmatchIdentityParams());

  auto use = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="40">)svg" + HostFaceStyle() +
          R"svg(<use href="external.svg#label"/></svg>)svg",
      kResource);
  const RendererBitmap occurrence = RenderPublicDocument(use.document);
  ASSERT_THAT(occurrence.pixels, testing::Ne(standalone.pixels));
  ASSERT_THAT(use.child->get(), testing::NotNull());
  SVGDocument child = SVGDocument::CreateFromHandle(*use.child);
  editor::tests::CompareBitmapToBitmap(RenderPublicDocument(child), standalone,
                                       "external_standalone_after_occurrence",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseTextSpanInheritsHostGradientWithoutChildId) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="0" x2="64">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <use href="external.svg#label" fill="url(#paint)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <text id="label" x="4" y="28" font-size="24"><tspan>M</tspan></text>
      </svg>)svg");
  SVGDocument inlineDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="0" x2="64">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <text x="4" y="28" font-size="24" fill="url(#paint)"><tspan>M</tspan></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(inlineDocument);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "external-span-host-gradient-no-id",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseTextSpanHostGradientIgnoresCollidingChildId) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="0" x2="64">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <use href="external.svg#label" fill="url(#paint)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint"><stop stop-color="lime"/></linearGradient></defs>
        <text id="label" x="4" y="28" font-size="24"><tspan>M</tspan></text>
      </svg>)svg");
  SVGDocument inlineDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="0" x2="64">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <text x="4" y="28" font-size="24" fill="url(#paint)"><tspan>M</tspan></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(inlineDocument);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-span-host-gradient-collision",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseTextSpanTypographyOnlyFirstLetterPreservesHostGradient) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="0" x2="64">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <use href="external.svg#label" fill="url(#paint)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint"><stop stop-color="lime"/></linearGradient></defs>
        <style>text::first-letter { font-weight: bold; }</style>
        <text id="label" x="4" y="28" font-size="24"><tspan>M</tspan></text>
      </svg>)svg");
  SVGDocument inlineDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="0" x2="64">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <style>text::first-letter { font-weight: bold; }</style>
        <text x="4" y="28" font-size="24" fill="url(#paint)"><tspan>M</tspan></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(inlineDocument);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-span-first-letter-preserves-host-gradient",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseTextSpanExplicitChildGradientWins) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint"><stop stop-color="red"/></linearGradient></defs>
        <use href="external.svg#label" fill="url(#paint)"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint"><stop stop-color="lime"/></linearGradient></defs>
        <text id="label" x="4" y="28" font-size="24"><tspan fill="url(#paint)">M</tspan></text>
      </svg>)svg");
  SVGDocument inlineDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="child-paint"><stop stop-color="lime"/></linearGradient></defs>
        <text x="4" y="28" font-size="24" fill="red"><tspan fill="url(#child-paint)">M</tspan></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(inlineDocument);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-span-explicit-child-gradient",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseTextSpanInheritsHostStrokeAndDecorationGradient) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto actual = RenderExternalUse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="0" x2="64">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <use href="external.svg#label" fill="none" stroke="url(#paint)" stroke-width="1.5"/>
      </svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint"><stop stop-color="lime"/></linearGradient></defs>
        <text id="label" x="4" y="28" font-size="24" text-decoration="underline"><tspan>M</tspan></text>
      </svg>)svg");
  SVGDocument inlineDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="40">
        <defs><linearGradient id="paint" gradientUnits="userSpaceOnUse" x1="0" x2="64">
          <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient></defs>
        <text x="4" y="28" font-size="24" text-decoration="underline" fill="none"
          stroke="url(#paint)" stroke-width="1.5"><tspan>M</tspan></text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(inlineDocument);
  ASSERT_FALSE(expected.empty());
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  EXPECT_THAT(actual.requests, ElementsAre("external.svg"));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected,
                                       "external-span-host-stroke-decoration",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ExternalUseRelativeTextLayoutRestoresAcrossHostsAndFrames) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view resource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="80" font-size="40" fill="green">
        <text id="label" x="0" y="70" font-size="150%">M</text>
      </svg>)svg";
  auto fixture = MakeExternalUseFixture(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="80">
        <use href="external.svg#label" font-size="8" fill="red"/>
        <use href="external.svg#label" x="32" font-size="16" fill="blue"/>
      </svg>)svg",
      resource);
  SVGDocument inlineDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="80">
        <text x="0" y="70" font-size="12" fill="red">M</text>
        <text x="32" y="70" font-size="24" fill="blue">M</text>
      </svg>)svg");
  const auto expected = RenderPublicDocument(inlineDocument);
  EXPECT_THAT(expected.pixels, testing::Contains(Gt(0)));
  Renderer renderer;
  for (int frame = 0; frame < 3; ++frame) {
    renderer.draw(fixture.document);
    const auto actual = NormalizeSnapshot(renderer.takeSnapshot());
    editor::tests::CompareBitmapToBitmap(
        actual, expected, "external-use-relative-text-frame-" + std::to_string(frame),
        editor::tests::PixelmatchIdentityParams());
  }
  EXPECT_THAT(*fixture.requests, ElementsAre("external.svg"));
  ASSERT_THAT(static_cast<bool>(*fixture.child), testing::IsTrue());
  SVGDocument child = SVGDocument::CreateFromHandle(*fixture.child);
  const auto actualCanonical = RenderPublicDocument(child);
  SVGDocument canonicalDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="80">
        <text x="0" y="70" font-size="60" fill="green">M</text>
      </svg>)svg");
  const auto expectedCanonical = RenderPublicDocument(canonicalDocument);
  editor::tests::CompareBitmapToBitmap(actualCanonical, expectedCanonical,
                                       "external-use-relative-text-canonical",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_EQ(child.source(), resource);
}

TEST(RendererSurfaceBudgetTest, RejectsAggregateBytesAndSurfaceCountWithoutOvershoot) {
  RendererSurfaceBudget byteBudget;
  EXPECT_TRUE(byteBudget.reserve(4096, 4096, 4));
  EXPECT_FALSE(byteBudget.reserve(1, 1));
  EXPECT_EQ(byteBudget.bytes(), RendererSurfaceBudget::kMaximumBytes);
  EXPECT_TRUE(byteBudget.rejected());

  RendererSurfaceBudget countBudget;
  EXPECT_TRUE(countBudget.reserve(1, 1, RendererSurfaceBudget::kMaximumSurfaces));
  EXPECT_FALSE(countBudget.reserve(1, 1));
  EXPECT_EQ(countBudget.surfaces(), RendererSurfaceBudget::kMaximumSurfaces);
  EXPECT_LE(countBudget.bytes(), RendererSurfaceBudget::kMaximumBytes);
}

TEST(RendererSurfaceBudgetTest, CapacityPreflightDoesNotPoisonLaterReservations) {
  RendererSurfaceBudget budget;
  budget.setLimitsForTesting({.bytes = 1024, .surfaces = 4});
  ASSERT_TRUE(budget.reserve(8, 8));
  EXPECT_FALSE(budget.canReserveBytes(1024, 1));
  EXPECT_FALSE(budget.canReserveBytes(1, 4));
  EXPECT_FALSE(budget.rejected());
  EXPECT_EQ(budget.bytes(), 256u);
  EXPECT_EQ(budget.surfaces(), 1u);
  EXPECT_TRUE(budget.canReserveBytes(768, 3));
  EXPECT_TRUE(budget.reserve(8, 8, 3));
}

TEST(RendererSurfaceBudgetTest, ReleasedSurfacesRestoreActiveCapacity) {
  RendererSurfaceBudget budget;
  EXPECT_TRUE(budget.reserve(4096, 4096, 4));
  EXPECT_EQ(budget.bytes(), RendererSurfaceBudget::kMaximumBytes);
  EXPECT_EQ(budget.surfaces(), 4u);

  EXPECT_TRUE(budget.release(4096, 4096));
  EXPECT_EQ(budget.bytes(), RendererSurfaceBudget::kMaximumBytes * 3u / 4u);
  EXPECT_EQ(budget.surfaces(), 3u);

  EXPECT_TRUE(budget.reserve(4096, 4096));
  EXPECT_EQ(budget.bytes(), RendererSurfaceBudget::kMaximumBytes);
  EXPECT_EQ(budget.surfaces(), 4u);
  EXPECT_FALSE(budget.rejected());
}

TEST(RendererPublicApiTest, FrameResourceScopeKeepsOffscreenAndRootSurfaceCharges) {
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  ASSERT_NE(renderer, nullptr);
  std::unique_ptr<RendererInterface> offscreen = renderer->createOffscreenInstance();
  ASSERT_NE(offscreen, nullptr);
  const RenderViewport viewport{.size = Vector2d(1.0, 1.0), .devicePixelRatio = 1.0};

  renderer->beginFrameResourceScope();
  offscreen->beginFrame(viewport);
  offscreen->endFrame();
  EXPECT_EQ(renderer->resourceStats().surfaceCount, 1u);

  renderer->beginFrame(viewport);
  renderer->endFrame();
  EXPECT_EQ(renderer->resourceStats().surfaceCount, 2u)
      << "the root pass must not erase an earlier offscreen charge in the same outer frame";
  renderer->endFrameResourceScope();

  renderer->beginFrame(viewport);
  renderer->endFrame();
  EXPECT_EQ(renderer->resourceStats().surfaceCount, 1u)
      << "the next standalone frame starts a fresh budget epoch";
}

TEST(RendererPublicApiTest, FrameResourceScopeSharesFilterPreparationAcrossIndependentDrivers) {
  std::string firstSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="1" height="1">
      <defs><filter id="f"><feFlood/></filter></defs>
  )svg";
  for (std::size_t i = 0; i < RendererDriver::kMaximumPreparedFilterGraphs; ++i) {
    firstSource += R"svg(<rect width="1" height="1" filter="url(#f)"/>)svg";
  }
  firstSource += "</svg>";
  SVGDocument firstDocument = ParseDocument(firstSource);
  SVGDocument plusOneDocument = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="1" height="1">
      <defs><filter id="f"><feFlood/></filter></defs>
      <rect width="1" height="1" filter="url(#f)"/>
    </svg>
  )svg");

  RendererTinySkia renderer;
  RendererDriver::SecurityStats stats;
  RendererDriver firstDriver(renderer, /*verbose=*/false, &stats);
  RendererDriver plusOneDriver(renderer, /*verbose=*/false, &stats);

  renderer.beginFrameResourceScope();
  firstDriver.draw(firstDocument);
  plusOneDriver.draw(plusOneDocument);
  renderer.endFrameResourceScope();

  EXPECT_EQ(stats.filterPreparationAttempts, RendererDriver::kMaximumPreparedFilterGraphs);
  EXPECT_EQ(stats.preparedFilterGraphs, RendererDriver::kMaximumPreparedFilterGraphs);
  EXPECT_TRUE(stats.filterPreparationRejected);
}

TEST(RendererPublicApiTest, ConcurrentSnapshotCaptureSharesOuterFilterPreparationBudget) {
  std::string firstSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="1" height="1">
      <defs><filter id="f"><feFlood/></filter></defs>
  )svg";
  for (std::size_t i = 0; i < RendererDriver::kMaximumPreparedFilterGraphs; ++i) {
    firstSource += R"svg(<rect width="1" height="1" filter="url(#f)"/>)svg";
  }
  firstSource += "</svg>";
  SVGDocument firstDocument = ParseDocument(firstSource);
  SVGDocument plusOneDocument = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="1" height="1">
      <defs><filter id="f"><feFlood/></filter></defs>
      <rect width="1" height="1" filter="url(#f)"/>
    </svg>
  )svg");
  firstDocument.setThreadingMode(ThreadingMode::ConcurrentDom);
  plusOneDocument.setThreadingMode(ThreadingMode::ConcurrentDom);

  RendererTinySkia renderer;
  RendererDriver firstDriver(renderer);
  RendererDriver plusOneDriver(renderer);
  renderer.beginFrameResourceScope();
  firstDriver.draw(firstDocument);
  plusOneDriver.draw(plusOneDocument);
  renderer.endFrameResourceScope();

  RendererFilterPreparationBudget* budget = renderer.filterPreparationBudget();
  ASSERT_NE(budget, nullptr);
  EXPECT_EQ(budget->attempts(), RendererDriver::kMaximumPreparedFilterGraphs);
  EXPECT_TRUE(budget->rejected());
}

/// A batch gives the same images as one call per element, and leaves the document as it was.
TEST(RendererPublicApiTest, RenderElementsMatchesRenderElement) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">
      <defs><rect id="hidden" width="5" height="5" fill="blue"/></defs>
      <rect id="a" width="10" height="10" fill="red"/>
      <g id="b" opacity="0.5"><circle cx="15" cy="15" r="4" fill="green"/></g>
    </svg>
  )svg";
  SVGDocument document = ParseDocument(kSource);
  std::vector<SVGElement> elements;
  for (const std::string_view id : {"#a", "#hidden", "#b"}) {
    std::optional<SVGElement> element = document.querySelector(id);
    ASSERT_THAT(element, testing::Ne(std::nullopt)) << id;
    elements.push_back(*element);
  }

  Renderer renderer;
  EXPECT_THAT(renderer.renderElements({}, Vector2i(16, 16)), testing::IsEmpty());
  EXPECT_THAT(
      renderer.renderElements(elements, Vector2i(0, 16)),
      AllOf(testing::SizeIs(3), testing::Each(testing::Property(&RendererImage::empty, true))));
  const std::vector<RendererImage> images = renderer.renderElements(elements, Vector2i(16, 16));
  ASSERT_THAT(images, testing::SizeIs(3));
  EXPECT_TRUE(images[1].empty()) << "An element in <defs> is not rendered";
  for (const std::size_t i : {0u, 2u}) {
    const RendererBitmap expected =
        NormalizeSnapshot(renderer.renderElement(elements[i], Vector2i(16, 16)).bitmap());
    const RendererBitmap actual = NormalizeSnapshot(images[i].bitmap());
    ASSERT_FALSE(actual.empty());
    editor::tests::CompareBitmapToBitmap(actual, expected, "render-elements-" + std::to_string(i),
                                         editor::tests::PixelmatchIdentityParams());
  }

  // The next draw is the same as without the batch.
  Renderer fresh;
  SVGDocument other = ParseDocument(kSource);
  fresh.draw(other);
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(fresh.takeSnapshot()),
      "render-elements-next-draw", editor::tests::PixelmatchIdentityParams());

  // A pending edit stays pending.
  elements[0].setAttribute("fill", "yellow");
  ASSERT_TRUE(document.hasPendingRenderInvalidation());
  EXPECT_THAT(renderer.renderElements(elements, Vector2i(16, 16)), testing::SizeIs(3));
  EXPECT_TRUE(document.hasPendingRenderInvalidation());
}

TEST(RendererPublicApiTest, ReusedElementRendererStartsFreshFilterPreparationFrames) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
      <defs><filter id="f"><feFlood flood-color="red"/></filter></defs>
      <rect id="target" width="8" height="8" filter="url(#f)"/>
    </svg>
  )svg");
  std::optional<SVGElement> target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  Renderer renderer;
  RendererFilterPreparationBudget* budget = renderer.filterPreparationBudget();
  ASSERT_NE(budget, nullptr);
  RendererFilterPreparationBudget::Limits limits;
  limits.graphs = 1;
  budget->setLimitsForTesting(limits);

  EXPECT_FALSE(renderer.renderElement(*target, Vector2i(8, 8)).empty());
  EXPECT_EQ(budget->attempts(), 1u);
  EXPECT_FALSE(budget->rejected());

  EXPECT_FALSE(renderer.renderElement(*target, Vector2i(8, 8)).empty());
  EXPECT_EQ(budget->attempts(), 1u);
  EXPECT_FALSE(budget->rejected());
}

/// An element image of the document root is an image of the document, so it spans the canvas and
/// shows its background; an image of a descendant keeps its content crop and transparent backdrop.
TEST(RendererPublicApiTest, RenderElementPaintsTheCanvasBackgroundOnlyForTheRoot) {
  constexpr std::string_view kRing =
      R"svg(<rect id="ring" x="4" y="4" width="8" height="8" fill="none" stroke="red"/>)svg";
  // Renders the element matching the selector, or the document root for an empty selector.
  const auto render = [&](std::string_view rootStyle, std::string_view body,
                          std::string_view selector) -> RendererBitmap {
    SVGDocument document = ParseDocument(
        std::string(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" style=")svg") +
        std::string(rootStyle) + "\">" + std::string(body) + "</svg>");
    std::optional<SVGElement> element = document.svgElement();
    if (!selector.empty()) {
      element = document.querySelector(selector);
    }
    if (!element.has_value()) {
      ADD_FAILURE() << "no element matches " << selector;
      return {};
    }
    Renderer renderer;
    return NormalizeSnapshot(renderer.renderElement(*element, Vector2i(36, 36)).bitmap());
  };

  const std::string backed =
      std::string(R"svg(<rect width="16" height="16" fill="blue"/>)svg") + std::string(kRing);
  editor::tests::CompareBitmapToBitmap(render("background-color: blue", kRing, ""),
                                       render("", backed, ""), "element-image-root-background",
                                       editor::tests::PixelmatchIdentityParams());
  // The background is inside the root's own effects, as in a full render.
  editor::tests::CompareBitmapToBitmap(
      render("background-color: blue; opacity: 0.5; filter: invert(1)", kRing, ""),
      render("opacity: 0.5; filter: invert(1)", backed, ""),
      "element-image-root-background-group-effects", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      render("background-color: blue", kRing, "#ring"), render("", kRing, "#ring"),
      "element-image-descendant-backdrop", editor::tests::PixelmatchIdentityParams());
}

/// The crop of an element image uses the viewBox that the frame shows. An animated root viewBox
/// changes which part of the document is on the canvas, and its end brings the authored one back.
TEST(RendererPublicApiTest, RenderElementCropsToTheAnimatedRootViewBox) {
  constexpr std::string_view kArtwork = R"svg(
    <rect id="inside" x="50" y="50" width="20" height="20" fill="red"/>
    <rect id="edge" x="90" y="40" width="20" height="20" fill="blue"/>
    <rect id="authored" x="2" y="2" width="4" height="4" fill="lime"/>)svg";
  const auto parse = [&](std::string_view viewBox, std::string_view animation) {
    return ParseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox=")svg" +
        std::string(viewBox) + "\">" + std::string(animation) + std::string(kArtwork) + "</svg>");
  };
  const auto render = [](SVGDocument& document, std::string_view selector) -> RendererBitmap {
    const std::optional<SVGElement> element = document.querySelector(selector);
    if (!element.has_value()) {
      ADD_FAILURE() << "no element matches " << selector;
      return {};
    }
    Renderer renderer;
    return NormalizeSnapshot(renderer.renderElement(*element, Vector2i(32, 32)).bitmap());
  };

  SVGDocument document =
      parse("0 0 10 10", R"svg(<set attributeName="viewBox" to="0 0 100 100" dur="2s"/>)svg");
  SVGDocument shown = parse("0 0 100 100", "");

  document.setTime(1.0);
  const RendererBitmap inside = render(document, "#inside");
  EXPECT_EQ(inside.dimensions, Vector2i(32, 32));
  editor::tests::CompareBitmapToBitmap(inside, render(shown, "#inside"),
                                       "element-image-animated-root-viewbox",
                                       editor::tests::PixelmatchIdentityParams());
  // Only the left half of this rect is inside the animated viewBox.
  const RendererBitmap edge = render(document, "#edge");
  EXPECT_EQ(edge.dimensions, Vector2i(16, 32));
  editor::tests::CompareBitmapToBitmap(edge, render(shown, "#edge"),
                                       "element-image-animated-root-viewbox-edge",
                                       editor::tests::PixelmatchIdentityParams());

  document.setTime(3.0);
  SVGDocument authored = parse("0 0 10 10", "");
  EXPECT_TRUE(render(document, "#inside").empty());
  editor::tests::CompareBitmapToBitmap(render(document, "#authored"), render(authored, "#authored"),
                                       "element-image-after-root-viewbox-animation",
                                       editor::tests::PixelmatchIdentityParams());
}

/// A finite path whose world bounds overflow to NaN under a shear produces no element image instead
/// of sizing the image from a NaN extent.
TEST(RendererPublicApiTest, RenderElementRejectsNonFiniteSubtreeBounds) {
  // x' = 2x - 2y maps the corner (1e308, 1e308) to inf - inf, so the world bounds have a NaN
  // width. The root has no viewBox, so no canvas intersection runs before the image is sized.
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
      <path id="target" d="M0 0 L1e308 1e308" transform="matrix(2 0 -2 1 0 0)"/>
    </svg>
  )svg");
  std::optional<SVGElement> target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  Renderer renderer;
  EXPECT_TRUE(renderer.renderElement(*target, Vector2i(24, 24)).empty());
}

/// Documents shaped like the lunasvg #254 reports, where a stroke bounding box of an empty or
/// degenerate shape came out negative or NaN, render and produce element images without crashing.
TEST(RendererPublicApiTest, DegenerateStrokeBoundsRenderWithoutCrashing) {
  const std::string_view kSources[] = {
      // Skewed and scaled groups with clip and mask, square-capped dashes, a near-zero-width
      // gradient-stroked rect, and zero-opacity strokes.
      R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32" viewBox="0 0 200 200">
      <defs>
        <linearGradient id="g" x1="0" y1="0" x2="1" y2="1">
          <stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/>
        </linearGradient>
        <clipPath id="c"><circle cx="100" cy="100" r="80"/></clipPath>
        <mask id="m"><rect width="200" height="200" fill="white"/></mask>
      </defs>
      <g id="a" transform="rotate(-42) skewY(-45)" clip-path="url(#c)" mask="url(#m)">
        <circle cx="50" cy="50" r="20" fill="none" stroke="url(#g)" stroke-dasharray="0.2 0.8"
                stroke-linecap="square" stroke-linejoin="bevel"/>
        <line x1="10" y1="10" x2="90" y2="10" stroke="black" opacity="0"
              stroke-dasharray="0.2 0.8" stroke-linecap="square"/>
        <rect x="20" y="20" width="0.0001" height="80" fill="none" stroke="url(#g)"
              stroke-width="0.3" stroke-linejoin="bevel"/>
      </g>
      <g id="b" transform="scale(0.5) rotate(7)" clip-path="url(#c)" mask="url(#m)">
        <polygon points="10,10 90,10 50,90" fill="none" stroke="url(#g)"
                 stroke-dasharray="0.2 0.8" stroke-linecap="square" stroke-linejoin="bevel"/>
        <ellipse cx="100" cy="100" rx="30" ry="0.0001" stroke="green" stroke-width="0.2"
                 stroke-linecap="square"/>
        <path d="M10 10 L10 10 Z M20 20 L80 20" stroke="black" opacity="0"
              stroke-linecap="square" stroke-linejoin="bevel"/>
      </g>
    </svg>
  )svg",
      // Empty shapes with strokes thinner than one unit, under objectBoundingBox clip and mask.
      R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <defs>
        <clipPath id="c"><rect width="0" height="0" stroke="black" stroke-width="0.4"/></clipPath>
        <clipPath id="cb" clipPathUnits="objectBoundingBox"><rect width="1" height="1"/></clipPath>
        <mask id="m" maskContentUnits="objectBoundingBox">
          <rect width="1" height="1" fill="white"/>
        </mask>
      </defs>
      <g id="a" clip-path="url(#cb)" mask="url(#m)" opacity="0.5">
        <rect x="10" y="10" width="0" height="50" stroke="black" stroke-width="0.4"/>
        <polygon points="" stroke="black" stroke-width="0.4"/>
        <ellipse cx="50" cy="50" rx="0" ry="10" stroke="black" stroke-width="0.4"/>
        <circle cx="50" cy="50" r="0" stroke="black" stroke-width="0.4"/>
        <path d="M50 50 Z" stroke="black" stroke-width="0.4" stroke-linecap="square"/>
        <line x1="50" y1="50" x2="50" y2="50" stroke="black" stroke-width="0.4"
              stroke-linecap="square"/>
      </g>
      <g id="b" clip-path="url(#c)"><rect width="100" height="100"/></g>
    </svg>
  )svg",
      // Singular and near-singular transforms on stroked, clipped and masked shapes.
      R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <defs>
        <clipPath id="cb" clipPathUnits="objectBoundingBox">
          <circle cx="0.5" cy="0.5" r="0.5"/>
        </clipPath>
        <mask id="m" maskUnits="objectBoundingBox" maskContentUnits="objectBoundingBox">
          <rect width="1" height="1" fill="white"/>
        </mask>
      </defs>
      <g id="a" clip-path="url(#cb)" mask="url(#m)">
        <rect width="50" height="50" stroke="black" stroke-width="2" transform="scale(0)"/>
        <rect width="50" height="50" stroke="black" stroke-width="2"
              transform="matrix(1 1 1 1 0 0)"/>
        <rect width="50" height="50" stroke="black" stroke-width="2" transform="skewY(90)"/>
      </g>
      <polyline id="b" points="0,0 100,0 0,0.0000001" stroke="black" stroke-width="3"
                stroke-linejoin="miter" stroke-miterlimit="100000" clip-path="url(#cb)"
                mask="url(#m)"/>
    </svg>
  )svg",
  };

  for (const std::string_view source : kSources) {
    SCOPED_TRACE(source);
    SVGDocument document = ParseDocument(source);

    Renderer renderer;
    renderer.draw(document);
    EXPECT_THAT(renderer.takeSnapshot().dimensions, testing::Eq(Vector2i(32, 32)));

    for (const std::string_view id : {"#a", "#b"}) {
      std::optional<SVGElement> element = document.querySelector(id);
      ASSERT_TRUE(element.has_value()) << id;
      // Only the absence of a crash or sanitizer report matters; the image may be empty.
      (void)renderer.renderElement(*element, Vector2i(16, 16));
    }
  }
}

TEST(RendererDrawBudgetTest, RejectsEveryAggregateDimensionWithoutOvershoot) {
  RendererDrawBudget budget;
  EXPECT_TRUE(budget.reserve(
      {.drawCalls = RendererDrawBudget::kMaximumDrawCalls,
       .pathCommands = RendererDrawBudget::kMaximumPathCommands,
       .pathMeasurementWorkUnits = RendererDrawBudget::kMaximumPathMeasurementWorkUnits,
       .gradientStops = RendererDrawBudget::kMaximumGradientStops,
       .imageDraws = RendererDrawBudget::kMaximumImageDraws,
       .imageBytes = RendererDrawBudget::kMaximumImageBytes}));
  EXPECT_FALSE(budget.reserve({.drawCalls = 1}));
  EXPECT_TRUE(budget.rejected());
  EXPECT_EQ(budget.drawCalls(), RendererDrawBudget::kMaximumDrawCalls);
  EXPECT_EQ(budget.pathCommands(), RendererDrawBudget::kMaximumPathCommands);
  EXPECT_EQ(budget.pathMeasurementWorkUnits(),
            RendererDrawBudget::kMaximumPathMeasurementWorkUnits);
  EXPECT_EQ(budget.gradientStops(), RendererDrawBudget::kMaximumGradientStops);
  EXPECT_EQ(budget.imageDraws(), RendererDrawBudget::kMaximumImageDraws);
  EXPECT_EQ(budget.imageBytes(), RendererDrawBudget::kMaximumImageBytes);
}

TEST(RendererDrawBudgetTest, ReconcilesBoundedPathQueriesAtTheExactAggregateCap) {
  RendererDrawBudget budget;
  const std::optional<RendererDrawBudget::PathMeasurementReservation> first =
      budget.reservePathMeasurement();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->maximumWorkUnits(), RendererDrawBudget::kMaximumPathMeasurementWorkUnits);
  EXPECT_EQ(budget.pathMeasurementWorkUnits(),
            RendererDrawBudget::kMaximumPathMeasurementWorkUnits);

  ASSERT_TRUE(budget.reconcilePathMeasurement(
      *first, RendererDrawBudget::kMaximumPathMeasurementWorkUnits - 1u, /*completed=*/true));
  EXPECT_EQ(budget.pathMeasurementWorkUnits(),
            RendererDrawBudget::kMaximumPathMeasurementWorkUnits - 1u);
  EXPECT_FALSE(budget.rejected());

  const std::optional<RendererDrawBudget::PathMeasurementReservation> last =
      budget.reservePathMeasurement();
  ASSERT_TRUE(last.has_value());
  EXPECT_EQ(last->maximumWorkUnits(), 1u);
  ASSERT_TRUE(budget.reconcilePathMeasurement(*last, 1u, /*completed=*/true));
  EXPECT_EQ(budget.pathMeasurementWorkUnits(),
            RendererDrawBudget::kMaximumPathMeasurementWorkUnits);
  EXPECT_FALSE(budget.rejected());

  EXPECT_FALSE(budget.reservePathMeasurement().has_value());
  EXPECT_EQ(budget.pathMeasurementWorkUnits(),
            RendererDrawBudget::kMaximumPathMeasurementWorkUnits);
  EXPECT_TRUE(budget.rejected());

  budget.reset();
  const std::optional<RendererDrawBudget::PathMeasurementReservation> incomplete =
      budget.reservePathMeasurement();
  ASSERT_TRUE(incomplete.has_value());
  EXPECT_FALSE(budget.reconcilePathMeasurement(*incomplete, 5u, /*completed=*/false));
  EXPECT_EQ(budget.pathMeasurementWorkUnits(), 5u);
  EXPECT_TRUE(budget.rejected());
}

/// The CPU stroke limit an exactness check lowers.
enum class TinyStrokeLimit {
  StrokeOutputPoints,       ///< One stroke's outline; for a document that runs a single stroke.
  FrameStrokeOutputPoints,  ///< The frame's stroke outline total.
  FrameDashMeasureSteps,    ///< The frame's dash measurement total.
};

/// \p body in a 100 x 100 `<svg>`.
SVGDocument HundredSquareDocument(std::string_view body) {
  return ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)svg" +
      std::string(body) + "</svg>");
}

/// Draws \p body, in a fresh 100 x 100 document, within the default CPU stroke limits, which it
/// must fit, and returns what it used of \p limit. Every draw gets its own document because the
/// spans a draw retains belong to the document, and a later draw would replay them.
std::size_t TinyStrokeLimitUse(std::string_view body, TinyStrokeLimit limit,
                               bool retainedSpans = false) {
  SVGDocument document = HundredSquareDocument(body);
  RendererTinySkia renderer;
  renderer.setRetainedSpansEnabled(retainedSpans);
  renderer.draw(document);
  EXPECT_FALSE(renderer.resourceStats().drawBudgetRejected) << "within the default limits";
  return limit == TinyStrokeLimit::FrameDashMeasureSteps
             ? renderer.resourceStats().dashMeasureSteps
             : renderer.resourceStats().strokeOutputPoints;
}

/// Expects \p limit to hold exactly for \p body: it draws within the default limits, still draws
/// with \p limit lowered to what that draw used, and is rejected one below it.
void ExpectTinyStrokeLimitIsExact(std::string_view body, TinyStrokeLimit limit,
                                  bool retainedSpans = false) {
  const std::size_t used = TinyStrokeLimitUse(body, limit, retainedSpans);
  ASSERT_THAT(used, Gt(0u));
  for (const std::size_t lowered : {used, used - 1}) {
    SCOPED_TRACE(testing::Message() << "limit " << lowered << " of " << used);
    SVGDocument document = HundredSquareDocument(body);
    RendererTinySkia renderer;
    renderer.setRetainedSpansEnabled(retainedSpans);
    switch (limit) {
      case TinyStrokeLimit::StrokeOutputPoints:
        renderer.setStrokeOutputPointLimitForTesting(lowered);
        break;
      case TinyStrokeLimit::FrameStrokeOutputPoints:
        renderer.setFrameStrokeOutputPointLimitForTesting(lowered);
        break;
      case TinyStrokeLimit::FrameDashMeasureSteps:
        renderer.setFrameDashMeasureStepLimitForTesting(lowered);
        break;
    }
    renderer.draw(document);
    EXPECT_EQ(renderer.resourceStats().drawBudgetRejected, lowered < used);
    if (retainedSpans && lowered == used) {
      EXPECT_EQ(renderer.retainedSpanStats().capturedDraws, 1u) << "drawn through span capture";
    }
  }
}

/// Pixels with non-zero alpha inside the half-open rect [x0, x1) x [y0, y1), clipped to the
/// snapshot. An empty snapshot fails the calling test instead of covering no pixel of the rect.
std::size_t CoveredPixels(const RendererBitmap& snapshot, int x0, int y0, int x1, int y1,
                          std::source_location caller = std::source_location::current()) {
  if (!test::ExpectSnapshotHasPixels(snapshot, caller)) {
    return 0;
  }
  const RendererBitmap normalized = NormalizeSnapshot(snapshot);
  std::size_t covered = 0;
  for (int y = std::max(y0, 0); y < std::min(y1, normalized.dimensions.y); ++y) {
    for (int x = std::max(x0, 0); x < std::min(x1, normalized.dimensions.x); ++x) {
      const std::size_t offset =
          static_cast<std::size_t>(y) * normalized.rowBytes + static_cast<std::size_t>(x) * 4u + 3u;
      if (normalized.pixels[offset] != 0) {
        ++covered;
      }
    }
  }
  return covered;
}

/// Magnifies 100,000 times about the canvas center.
constexpr std::string_view kMagnify = R"svg(transform="translate(50 50) scale(100000)")svg";

TEST(RendererTinySkiaSecurityTest, TextGlyphCapRejectsNextRenderableGlyphBeforeMaterialization) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument limitedDocument = ParseDocument(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="48" height="20">
           <text x="2" y="14">A</text><text x="24" y="14">A</text>
         </svg>)");
  RendererTinySkia limitedRenderer;
  limitedRenderer.setMaximumGlyphs(1);
  limitedRenderer.draw(limitedDocument);

  const RendererResourceStats limitedStats = limitedRenderer.resourceStats();
  EXPECT_EQ(limitedStats.drawCalls, 1u);
  EXPECT_TRUE(limitedStats.drawBudgetRejected);
  EXPECT_EQ(limitedRenderer.frameCounters().textGlyphMaterializations, 1u);

  SVGDocument referenceDocument = ParseDocument(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="48" height="20">
           <text x="2" y="14">A</text>
         </svg>)");
  RendererTinySkia referenceRenderer;
  referenceRenderer.setMaximumGlyphs(1);
  referenceRenderer.draw(referenceDocument);
  EXPECT_EQ(referenceRenderer.frameCounters().textGlyphMaterializations, 1u);

  const RendererBitmap limitedSnapshot = limitedRenderer.takeSnapshot();
  const RendererBitmap referenceSnapshot = referenceRenderer.takeSnapshot();
  ASSERT_FALSE(limitedSnapshot.empty());
  ASSERT_FALSE(referenceSnapshot.empty());
  EXPECT_EQ(limitedSnapshot.dimensions, referenceSnapshot.dimensions);
  EXPECT_THAT(limitedSnapshot.pixels, testing::ContainerEq(referenceSnapshot.pixels));
}

TEST(RendererTinySkiaSecurityTest, TextReservesAStrokeDrawCallOnlyWhenStroked) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  RendererTinySkia renderer;
  SVGDocument filled = ParseDocument(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="20">
           <text x="2" y="14">AB</text>
         </svg>)");
  renderer.draw(filled);
  EXPECT_EQ(renderer.resourceStats().drawCalls, 2u) << "One fill draw per glyph.";

  SVGDocument stroked = ParseDocument(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="20">
           <text x="2" y="14" stroke="black">AB</text>
         </svg>)");
  renderer.draw(stroked);
  EXPECT_EQ(renderer.resourceStats().drawCalls, 4u) << "A fill and a stroke draw per glyph.";

  SVGDocument spanStroked = ParseDocument(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="20">
           <text x="2" y="14">A<tspan stroke="black">B</tspan></text>
         </svg>)");
  renderer.draw(spanStroked);
  EXPECT_EQ(renderer.resourceStats().drawCalls, 4u) << "A span's stroke paint counts too.";
}

TEST(RendererTinySkiaSecurityTest, TextStrokeExpansionIsChargedBeforeTheChunkIsKept) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Each glyph's expanded stroke is charged to the text budget as it is made, so a chunk whose
  // expansions pass the budget is rejected before they are all kept.
  constexpr std::string_view kHead =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="60">
           <text x="2" y="44" font-size="40" fill="none" )";
  SVGDocument filled = ParseDocument(std::string(kHead) + R"(>OOOO</text></svg>)");
  SVGDocument stroked =
      ParseDocument(std::string(kHead) + R"(stroke="black" stroke-width="2">OOOO</text></svg>)");

  RendererTinySkia renderer;
  renderer.draw(filled);
  const std::size_t outlinePoints = renderer.resourceStats().textMaterializationPoints;
  renderer.draw(stroked);
  const RendererResourceStats full = renderer.resourceStats();
  ASSERT_FALSE(full.textMaterializationBudgetRejected);
  ASSERT_THAT(full.textMaterializationPoints, Gt(outlinePoints))
      << "The expanded strokes are charged on top of the glyph outlines.";
  const std::size_t expansionPoints = full.textMaterializationPoints - outlinePoints;

  // Room for the outlines and about one and a half of the four expansions.
  const std::size_t limit = outlinePoints + expansionPoints * 3 / 8;
  RendererTinySkia limited;
  limited.setTextMaterializationBudgetForTesting(
      {.uniqueOutlines = RendererTextMaterializationBudget::kDefaultMaximumGlyphs,
       .commands = RendererTextMaterializationBudget::kMaximumCommands,
       .points = limit,
       .bytes = RendererTextMaterializationBudget::kMaximumBytes,
       .decodeWork = RendererTextMaterializationBudget::kMaximumDecodeWork});
  limited.draw(stroked);
  const RendererResourceStats stats = limited.resourceStats();
  EXPECT_TRUE(stats.textMaterializationBudgetRejected);
  EXPECT_TRUE(stats.drawBudgetRejected);
  EXPECT_THAT(stats.textMaterializationPoints, testing::Le(limit));
}

TEST(RendererTinySkiaSecurityTest, TextStrokeChunkStopsAtTheFrameStrokeOutput) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // One chunk of 200 stroked "O"s, all drawn at one place (letter-spacing cancels the 0.741 em
  // advance of the bundled font's "O"), each fitting the per-stroke limit, together pass a
  // lowered frame stroke-output total; the chunk's stroke is rejected there, before the text
  // budget's own limits.
  const std::string glyphs(200, 'O');
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <text x="10" y="60" font-size="40" letter-spacing="-29.64" fill="none" stroke="black"
                 stroke-width="2">)svg" +
      glyphs + "</text></svg>");
  RendererTinySkia unlimited;
  unlimited.draw(document);
  const std::size_t total = unlimited.resourceStats().strokeOutputPoints;
  ASSERT_FALSE(unlimited.resourceStats().drawBudgetRejected);
  ASSERT_THAT(total, Gt(0u));

  RendererTinySkia renderer;
  renderer.setFrameStrokeOutputPointLimitForTesting(total / 2);
  renderer.draw(document);
  const RendererResourceStats stats = renderer.resourceStats();
  EXPECT_TRUE(stats.drawBudgetRejected);
  EXPECT_FALSE(stats.textMaterializationBudgetRejected);
  EXPECT_THAT(stats.strokeOutputPoints, testing::Le(total / 2));
}

TEST(RendererTinySkiaSecurityTest, TextStrokeExpansionsOfSeparateTextsShareTheBudget) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Each stroked text alone fits the lowered text budget; the second one's expansion does not fit
  // beside the first's, so the frame is rejected.
  constexpr std::string_view kText =
      R"(<text x="2" y="44" font-size="40" fill="none" stroke="black" stroke-width="2">OO</text>)";
  const auto draw = [](std::string_view body, std::size_t points) {
    SVGDocument document = ParseDocument(
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="60">)") +
        std::string(body) + "</svg>");
    RendererTinySkia renderer;
    renderer.setTextMaterializationBudgetForTesting(
        {.uniqueOutlines = RendererTextMaterializationBudget::kDefaultMaximumGlyphs,
         .commands = RendererTextMaterializationBudget::kMaximumCommands,
         .points = points,
         .bytes = RendererTextMaterializationBudget::kMaximumBytes,
         .decodeWork = RendererTextMaterializationBudget::kMaximumDecodeWork});
    renderer.draw(document);
    return renderer.resourceStats();
  };
  const std::size_t onePoints =
      draw(kText, RendererTextMaterializationBudget::kMaximumPoints).textMaterializationPoints;
  const std::size_t limit = onePoints * 3 / 2;
  EXPECT_FALSE(draw(kText, limit).textMaterializationBudgetRejected);
  const RendererResourceStats both = draw(std::string(kText) + std::string(kText), limit);
  EXPECT_TRUE(both.textMaterializationBudgetRejected);
  EXPECT_TRUE(both.drawBudgetRejected);
}

TEST(RendererTinySkiaSecurityTest, TextStrokeIsNotExpandedForGlyphsOutsideTheCanvas) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // A chunk whose glyph strokes cannot reach the canvas is not expanded: starting a second chunk
  // far off the canvas charges only the visible chunk's expansion.
  const auto expansionPoints = [](std::string_view glyphs) {
    const auto points = [&](std::string_view stroke) {
      SVGDocument document = ParseDocument(
          std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="60">
                           <text y="44" x="2 5000" font-size="40" fill="none" )") +
          std::string(stroke) + ">" + std::string(glyphs) + "</text></svg>");
      RendererTinySkia renderer;
      renderer.draw(document);
      EXPECT_FALSE(renderer.resourceStats().textMaterializationBudgetRejected);
      return renderer.resourceStats().textMaterializationPoints;
    };
    return points(R"(stroke="black" stroke-width="2")") - points("");
  };
  const std::size_t one = expansionPoints("O");
  EXPECT_THAT(one, Gt(0u));
  EXPECT_EQ(expansionPoints("OO"), one);
}

TEST(RendererPublicApiTest, EmbeddedSvgUsesDocumentFontContext) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view kChild =
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16' viewBox='0 0 16 16' "
      "font-family='Public Sans' font-size='12'>"
      "<rect x='1' y='1' width='3' height='3' fill='#27ae60'/>"
      "<text x='6' y='13'>I</text></svg>";
  SVGDocument embedded = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
      "<image width='16' height='16' href='" +
      SvgDataUrl(kChild) + "'/></svg>");
  SVGDocument expected = ParseDocument(kChild);

  Renderer renderer;
  renderer.draw(embedded);
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  const RendererBitmap embeddedBitmap = NormalizeSnapshot(renderer.takeSnapshot());
  const RendererBitmap expectedBitmap = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  EXPECT_THAT(CoveredPixels(embeddedBitmap, 5, 4, 16, 16), Gt(0u))
      << "The region excludes the green control and must contain the embedded text.";
  EXPECT_THAT(CoveredPixels(expectedBitmap, 5, 4, 16, 16), Gt(0u));
  editor::tests::CompareBitmapToBitmap(embeddedBitmap, expectedBitmap,
                                       "embedded-svg-document-font-context",
                                       editor::tests::PixelmatchIdentityParams());
}

/// A renderer that could not read its frame back returns an empty snapshot, which covers no pixel
/// of any region; a region that must stay uncovered would otherwise accept it.
TEST(RendererPublicApiTest, CoveredPixelsOfAnEmptySnapshotFails) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  EXPECT_NONFATAL_FAILURE(CoveredPixels(RendererBitmap{}, 0, 0, 1, 1), "empty 0x0 snapshot");
}

TEST(RendererPublicApiTest, TextPathStretchCurvedWordProducesVisibleFrameAndGlyphGeometry) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument word = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="384" height="192"
        font-family="Public Sans" font-size="44" font-kerning="none">
        <defs><path id="p" d="M12 112 C80 12 152 180 220 80 S328 32 372 120"/></defs>
        <rect x="4" y="4" width="6" height="6" fill="lime"/>
        <text x="8 56 104 152 200"><textPath href="#p" method="stretch">Curve</textPath></text>
      </svg>)svg");
  SVGDocument separateGlyphs = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="384" height="192"
        font-family="Public Sans" font-size="44" font-kerning="none">
        <defs><path id="p" d="M12 112 C80 12 152 180 220 80 S328 32 372 120"/></defs>
        <rect x="4" y="4" width="6" height="6" fill="lime"/>
        <text x="8"><textPath href="#p" method="stretch">C</textPath></text>
        <text x="56"><textPath href="#p" method="stretch">u</textPath></text>
        <text x="104"><textPath href="#p" method="stretch">r</textPath></text>
        <text x="152"><textPath href="#p" method="stretch">v</textPath></text>
        <text x="200"><textPath href="#p" method="stretch">e</textPath></text>
      </svg>)svg");
  const RendererBitmap wordBitmap = RenderPublicDocument(word);
  editor::tests::CompareBitmapToBitmap(wordBitmap, RenderPublicDocument(separateGlyphs),
                                       "textpath-stretch-curved-word",
                                       editor::tests::PixelmatchIdentityParams());

  const auto text = word.querySelector("text");
  ASSERT_TRUE(text.has_value());
  const std::vector<Path> glyphs =
      word.registry().ctx().get<TextEngine>().computedGlyphPaths(text->unsafeEntityHandle());
  ASSERT_THAT(glyphs, testing::SizeIs(5));
  EXPECT_THAT(glyphs, testing::Each(testing::Property(&Path::empty, false)));

  SVGDocument outlines = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="384" height="192">
        <rect x="4" y="4" width="6" height="6" fill="lime"/>
      </svg>)svg");
  for (const Path& glyph : glyphs) {
    SVGPathElement outline = SVGPathElement::Create(outlines);
    outline.setSpline(glyph);
    outlines.svgElement().appendChild(outline);
  }
  editor::tests::CompareBitmapToBitmap(wordBitmap, RenderPublicDocument(outlines),
                                       "textpath-stretch-curved-word-outlines",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TextPathStretchAcrossSharpCornerMatchesCachedOutline) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128"
        font-family="Public Sans" font-size="32">
        <defs><path id="p" d="M8 64 H48 V112"/></defs>
        <rect x="4" y="4" width="6" height="6" fill="lime"/>
        <text><textPath href="#p" method="stretch" startOffset="20">M</textPath></text>
      </svg>)svg");
  const RendererBitmap textBitmap = RenderPublicDocument(document);
  const auto text = document.querySelector("text");
  ASSERT_TRUE(text.has_value());
  const std::vector<Path> glyphs =
      document.registry().ctx().get<TextEngine>().computedGlyphPaths(text->unsafeEntityHandle());
  ASSERT_THAT(glyphs, testing::ElementsAre(testing::Property(&Path::empty, false)));

  SVGDocument outlines = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
        <rect x="4" y="4" width="6" height="6" fill="lime"/>
      </svg>)svg");
  SVGPathElement outline = SVGPathElement::Create(outlines);
  outline.setSpline(glyphs.front());
  outlines.svgElement().appendChild(outline);
  editor::tests::CompareBitmapToBitmap(textBitmap, RenderPublicDocument(outlines),
                                       "textpath-stretch-sharp-corner-outline",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TextPathMeasurementWorkResetsAcrossTopLevelFrames) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="64"
        font-family="Public Sans" font-size="24">
        <defs><path id="p" d="M8 40 H120"/></defs>
        <text><textPath href="#p" method="stretch">A</textPath></text>
      </svg>)svg");
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.textPathMeasurementWorkUnits = 2;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
  auto& context = document.registry().ctx().get<components::DocumentResourceFamilyContext>();
  context.budget = family;

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap first = renderer.takeSnapshot();
  renderer.draw(document);
  const RendererBitmap second = renderer.takeSnapshot();

  editor::tests::CompareBitmapToBitmap(first, second, "textpath-measurement-frame-epoch",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_FALSE(family->securityStats().textPathMeasurementWorkRejected);
  EXPECT_LE(family->securityStats().textPathMeasurementWorkUnits,
            limits.textPathMeasurementWorkUnits);
}

TEST(RendererPublicApiTest, TextPathGeometryQueryRecoversAfterPriorWorkExhaustion) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="64"
        font-family="Public Sans" font-size="24">
        <defs><path id="p" d="M8 40 C8 0 120 0 120 40"/></defs>
        <text id="t"><textPath href="#p" method="stretch">A</textPath></text>
      </svg>)svg");
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.textPathMeasurementWorkUnits = 2;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
  document.registry().ctx().get<components::DocumentResourceFamilyContext>().budget = family;
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());
  TextEngine& engine = document.registry().ctx().get<TextEngine>();
  const auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  EXPECT_THAT(engine.computedGlyphPaths(text->unsafeEntityHandle()), testing::IsEmpty());
  EXPECT_EQ(family->securityStats().textPathMeasurementWorkUnits, 2u);
  document.querySelector("#p")->cast<SVGPathElement>().setD("M8 32 H120");
  document.querySelector("textPath")->cast<SVGTextPathElement>().setTextContent("B");
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());
  EXPECT_THAT(engine.computedGlyphPaths(text->unsafeEntityHandle()),
              testing::ElementsAre(testing::Property(&Path::empty, false)));
  EXPECT_FALSE(family->securityStats().textPathMeasurementWorkRejected);
}

TEST(RendererPublicApiTest, GroupBoundsQuerySharesTextPathWorkAcrossRoots) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="64"
        font-family="Public Sans" font-size="24">
        <defs>
          <path id="short" d="M8 40 H120"/>
          <path id="longer" d="M8 40 H64 V56"/>
        </defs>
        <g id="group">
          <text id="first"><textPath href="#short" method="stretch">A</textPath></text>
          <text id="second"><textPath href="#longer" method="stretch">B</textPath></text>
        </g>
      </svg>)svg");
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.textPathMeasurementWorkUnits = 4;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
  document.registry().ctx().get<components::DocumentResourceFamilyContext>().budget = family;
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());
  const auto group = document.querySelector("#group");
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(group, testing::Optional(_));
  ASSERT_THAT(first, testing::Optional(_));
  ASSERT_THAT(second, testing::Optional(_));

  const auto bounds = components::ShapeSystem().getShapeBounds(group->unsafeEntityHandle());
  ASSERT_THAT(bounds, testing::Optional(_));
  EXPECT_FALSE(bounds->isEmpty());
  EXPECT_EQ(family->securityStats().textPathMeasurementWorkUnits, 4u);
  EXPECT_TRUE(family->securityStats().textPathMeasurementWorkRejected);
  const auto& firstGeometry =
      first->unsafeEntityHandle().get<components::ComputedTextGeometryComponent>();
  const auto& secondGeometry =
      second->unsafeEntityHandle().get<components::ComputedTextGeometryComponent>();
  const std::array glyphCounts = {firstGeometry.glyphs.size(), secondGeometry.glyphs.size()};
  EXPECT_THAT(glyphCounts, testing::UnorderedElementsAre(0u, 1u));

  const auto refused = firstGeometry.glyphs.empty() ? first : second;
  Renderer renderer;
  renderer.draw(document);
  EXPECT_FALSE(refused->unsafeEntityHandle()
                   .get<components::ComputedTextGeometryComponent>()
                   .retryAfterTextPathWorkRejection);
  EXPECT_THAT(
      document.registry().ctx().get<TextEngine>().computedGlyphPaths(refused->unsafeEntityHandle()),
      testing::ElementsAre(testing::Property(&Path::empty, false)));
}

/// 52 letters at 26 font sizes: 1352 glyph occurrences and 1352 distinct outlines in one frame,
/// then a sentinel glyph alone in the bottom-right corner.
std::string ManyDistinctGlyphsDocument() {
  std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">)";
  for (int i = 0; i < 26; ++i) {
    svg += "<text x=\"0\" y=\"" + std::to_string(10 + 7 * i) + "\" font-size=\"" +
           std::to_string(8 + i) + "\">abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ</text>";
  }
  svg += R"(<text x="350" y="390" font-size="40">H</text></svg>)";
  return svg;
}

TEST(RendererPublicApiTest, TextPastOneThousandTwentyFourDistinctGlyphsStillDraws) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(ManyDistinctGlyphsDocument());
  Renderer renderer;
  renderer.draw(document);

  const RendererResourceStats stats = renderer.resourceStats();
  EXPECT_FALSE(stats.textMaterializationBudgetRejected);
  EXPECT_FALSE(stats.drawBudgetRejected);
  EXPECT_THAT(stats.textUniqueOutlines, Gt(1024u));

  const RendererBitmap snapshot = renderer.takeSnapshot();
  ASSERT_EQ(snapshot.dimensions, Vector2i(400, 400));
  EXPECT_THAT(CoveredPixels(snapshot, 340, 340, 400, 400), Gt(0u))
      << "The sentinel glyph after the first 1352 was not drawn.";
}

/// Ten dense pages of text: 300 lines of 100 glyphs at 12px, 30,000 occurrences in one frame,
/// overprinted in 22 rows above a sentinel glyph alone in the bottom-right corner.
std::string TenPagesOfTextDocument() {
  const std::string_view pangram = "Thequickbrownfoxjumpsoverthelazydog";
  std::string line;
  while (line.size() < 100) {
    line += pangram;
  }
  line.resize(100);

  std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">)";
  for (int i = 0; i < 300; ++i) {
    svg += "<text x=\"0\" y=\"" + std::to_string(12 + 14 * (i % 22)) + "\" font-size=\"12\">" +
           line + "</text>";
  }
  svg += R"(<text x="350" y="390" font-size="40">H</text></svg>)";
  return svg;
}

TEST(RendererPublicApiTest, TenPagesOfTextFitTheTextBudget) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(TenPagesOfTextDocument());
  Renderer renderer;
  renderer.draw(document);

  const RendererResourceStats stats = renderer.resourceStats();
  EXPECT_FALSE(stats.textMaterializationBudgetRejected)
      << "Text budget: " << stats.textMaterializationBytes << " bytes, "
      << stats.textMaterializationCommands << " commands, " << stats.textMaterializationPoints
      << " points, " << stats.textGlyphDecodeWork << " decode work.";
  EXPECT_FALSE(stats.drawBudgetRejected) << stats.drawCalls << " draw calls.";
  EXPECT_EQ(stats.textGlyphOccurrences, 30'001u);
  EXPECT_FALSE(stats.geometryBudgetRejected)
      << "Geometry budget: " << stats.geometryDraws << " draws, " << stats.geometryItems
      << " items, " << stats.geometryRetainedBytes << " bytes.";

  const RendererBitmap snapshot = renderer.takeSnapshot();
  ASSERT_EQ(snapshot.dimensions, Vector2i(400, 400));
  EXPECT_THAT(CoveredPixels(snapshot, 340, 340, 400, 400), Gt(0u))
      << "The sentinel glyph after 30,000 others was not drawn.";
}

TEST(RendererPublicApiTest, GlyphCapIsConfigurableAndSharedWithOffscreenInstances) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = ParseDocument(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="90" height="30">
           <text x="2" y="20" font-size="20">A</text>
           <text x="32" y="20" font-size="20">A</text>
           <text x="62" y="20" font-size="20">A</text>
         </svg>)");
  Renderer renderer;
  EXPECT_EQ(renderer.maximumGlyphs(), RendererTextMaterializationBudget::kDefaultMaximumGlyphs);

  std::unique_ptr<RendererInterface> offscreen = renderer.createOffscreenInstance();
  ASSERT_NE(offscreen, nullptr);
  offscreen->setMaximumGlyphs(2);
  EXPECT_EQ(renderer.maximumGlyphs(), 2u) << "The offscreen instance must share the parent's cap.";

  renderer.draw(document);
  const RendererResourceStats capped = renderer.resourceStats();
  EXPECT_EQ(capped.textGlyphOccurrences, 2u);
  EXPECT_TRUE(capped.textMaterializationBudgetRejected);
  const RendererBitmap cappedSnapshot = renderer.takeSnapshot();
  ASSERT_EQ(cappedSnapshot.dimensions, Vector2i(90, 30));
  EXPECT_THAT(CoveredPixels(cappedSnapshot, 30, 0, 60, 30), Gt(0u));
  EXPECT_EQ(CoveredPixels(cappedSnapshot, 60, 0, 90, 30), 0u)
      << "The glyph past the cap was drawn.";

  renderer.setMaximumGlyphs(3);
  EXPECT_EQ(offscreen->maximumGlyphs(), 3u);
  renderer.draw(document);
  const RendererResourceStats raised = renderer.resourceStats();
  EXPECT_EQ(raised.textGlyphOccurrences, 3u);
  EXPECT_FALSE(raised.textMaterializationBudgetRejected);
  EXPECT_THAT(CoveredPixels(renderer.takeSnapshot(), 60, 0, 90, 30), Gt(0u));
}

/// A stroked "O" at font size 80, under \p transform, as many times as \p count.
std::string StrokedGlyphs(std::string_view transform, int count = 1) {
  return R"svg(<text )svg" + std::string(transform) +
         R"svg( x="-5" y="29" font-size="80" fill="none" stroke="black" stroke-width="20">)svg" +
         std::string(static_cast<std::size_t>(count), 'O') + "</text>";
}

// Dashed text uses the frame's dash accounting on both the expanded and hairline paths.
TEST(RendererPublicApiTest, DashedTextAccountsForBothStrokePaths) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  for (const std::string_view width : {"3", "0.5"}) {
    SCOPED_TRACE(width);
    SVGDocument document = HundredSquareDocument(
        R"svg(<text x="10" y="65" font-size="48" fill="none" stroke="black" stroke-width=")svg" +
        std::string(width) + R"svg(" stroke-dasharray="4 2">O</text>)svg");
    RendererTinySkia renderer;
    renderer.draw(document);
    const RendererResourceStats stats = renderer.resourceStats();
    EXPECT_THAT(stats.dashMeasureSteps, Gt(0u));
    EXPECT_EQ(stats.drawBudgetRejected, false);
    if (width == "0.5") {
      EXPECT_EQ(stats.strokeOutputPoints, 0u);
    } else {
      EXPECT_THAT(stats.strokeOutputPoints, Gt(0u));
    }
  }
}

TEST(RendererTinySkiaSecurityTest, GlyphStrokeExpansionStopsAtTheOutputLimit) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // One stroked glyph magnified 100,000 times, where its wide stroke band covers the left side of
  // the "O", fits the default limits and stops expanding one point below its outline.
  ExpectTinyStrokeLimitIsExact(StrokedGlyphs(kMagnify), TinyStrokeLimit::StrokeOutputPoints);
}

TEST(RendererTinySkiaSecurityTest, GlyphStrokesStopAfterTheFirstPassesTheOutputLimit) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Four stroked "O"s magnified 100,000 times under a limit one point below the first one's
  // outline: the first rejects the draw, and no later glyph is stroked.
  const std::size_t points =
      TinyStrokeLimitUse(StrokedGlyphs(kMagnify), TinyStrokeLimit::StrokeOutputPoints);
  SVGDocument four = HundredSquareDocument(StrokedGlyphs(kMagnify, 4));
  RendererTinySkia renderer;
  renderer.setStrokeOutputPointLimitForTesting(points - 1);
  renderer.draw(four);
  EXPECT_TRUE(renderer.resourceStats().drawBudgetRejected);
  EXPECT_EQ(renderer.frameCounters().limitedStrokes, 1u);
}

TEST(RendererTinySkiaSecurityTest, DottedDecorationStrokeStopsAtTheOutputLimit) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // A dotted underline is a row of circles of cubics. Under preserved spaces, which have no
  // outlines of their own, and magnified 100,000 times, its stroke is the only one, and the limit
  // holds for it exactly.
  ExpectTinyStrokeLimitIsExact(
      R"svg(<text )svg" + std::string(kMagnify) +
          R"svg( x="-40" y="-8" font-size="80" fill="none" stroke="black" stroke-width="20"
             xml:space="preserve" style="text-decoration: underline dotted">     </text>)svg",
      TinyStrokeLimit::StrokeOutputPoints);
}

TEST(RendererPublicApiTest, GlyphCapIsZeroWithoutText) {
  if (IsTextBuiltIn()) {
    GTEST_SKIP() << "Text is built into this configuration (" << BuiltTextTier() << ")";
  }
  Renderer renderer;
  renderer.setMaximumGlyphs(5);
  EXPECT_EQ(renderer.maximumGlyphs(), 0u) << "A build without text must report no glyph cap.";
}

/// Path data of a circle of four cubics, radius 40 around (40, 0), so it passes through the origin.
constexpr std::string_view kCubicCircleData =
    R"svg(d="M80 0 C80 22.09 62.09 40 40 40 C17.91 40 0 22.09 0 0 C0 -22.09 17.91 -40 40 -40 C62.09 -40 80 -22.09 80 0 Z")svg";

/// The cubic circle stroked 2 wide, with \p attributes, under \p transform.
std::string StrokedCircleElement(std::string_view transform, std::string_view attributes = "") {
  return "<path " + std::string(transform) + " " + std::string(kCubicCircleData) +
         R"svg( fill="none" stroke="black" stroke-width="2" )svg" + std::string(attributes) + "/>";
}

/// A document body that runs one stroke, and whether to draw it through span capture.
struct StrokeContext {
  std::string_view label;
  std::string body;
  bool retainedSpans = false;
};

/// Where a stroke can run: as a path, in a pattern tile drawn by an offscreen renderer, in a
/// marker, and through span capture. Each context runs the one stroke \p element.
std::vector<StrokeContext> StrokeContexts(const std::string& element) {
  return {
      {"path", element},
      {"pattern",
       R"svg(<defs><pattern id="tile" width="100" height="100" patternUnits="userSpaceOnUse">)svg" +
           element +
           R"svg(</pattern></defs><rect width="100" height="100" fill="url(#tile)"/>)svg"},
      {"marker",
       R"svg(<defs><marker id="dot" markerUnits="userSpaceOnUse" markerWidth="100"
               markerHeight="100" overflow="visible">)svg" +
           element + R"svg(</marker></defs><path d="M0 0 L1 0" marker-start="url(#dot)"/>)svg"},
      {"span_capture", element, /*retainedSpans=*/true},
  };
}

TEST(RendererTinySkiaSecurityTest, PathStrokeExpansionStopsAtTheOutputLimit) {
  // The circle magnified 100,000 times about its leftmost point, which sits at the canvas center,
  // fits the default limits, and the stroke output limit holds for it exactly wherever it is
  // stroked.
  for (const StrokeContext& context : StrokeContexts(StrokedCircleElement(kMagnify))) {
    SCOPED_TRACE(context.label);
    ExpectTinyStrokeLimitIsExact(context.body, TinyStrokeLimit::StrokeOutputPoints,
                                 context.retainedSpans);
  }
  ExpectTinyStrokeLimitIsExact(
      R"svg(<circle )svg" + std::string(kMagnify) +
          R"svg( cx="40" cy="0" r="40" fill="none" stroke="black" stroke-width="2"/>)svg",
      TinyStrokeLimit::StrokeOutputPoints);
}

/// The cubic circle magnified 10,000 times about its leftmost point, at the canvas center, and
/// dashed so that the point falls in a dash.
std::string DashedMagnifiedCircle() {
  return StrokedCircleElement(R"svg(transform="translate(50 50) scale(10000)")svg",
                              R"svg(stroke-dasharray="4 4" stroke-dashoffset="4")svg");
}

TEST(RendererTinySkiaSecurityTest, DashedPathStopsAtTheDashMeasureLimit) {
  // Measuring a dashed curve subdivides it to the device tolerance. The dashed circle fits the
  // default limits, and the frame's dash measurement limit holds for it exactly wherever it is
  // stroked.
  for (const StrokeContext& context : StrokeContexts(DashedMagnifiedCircle())) {
    SCOPED_TRACE(context.label);
    ExpectTinyStrokeLimitIsExact(context.body, TinyStrokeLimit::FrameDashMeasureSteps,
                                 context.retainedSpans);
  }
  // At its own size the circle takes far fewer steps.
  EXPECT_THAT(
      TinyStrokeLimitUse(StrokedCircleElement(R"svg(transform="translate(10 50)")svg",
                                              R"svg(stroke-dasharray="4 4")svg"),
                         TinyStrokeLimit::FrameDashMeasureSteps),
      testing::Lt(
          TinyStrokeLimitUse(DashedMagnifiedCircle(), TinyStrokeLimit::FrameDashMeasureSteps) / 4));
}

TEST(RendererTinySkiaSecurityTest, StrokePaintPassSharesTheStrokeLimits) {
  // FillPaint and StrokePaint fill the filter region with the target's paint rather than
  // re-stroking descendant geometry, so the child circle is only stroked once for SourceGraphic.
  const std::string filtered =
      R"svg(<defs><filter id="f" x="0" y="0" width="100" height="100" filterUnits="userSpaceOnUse">
              <feMerge><feMergeNode in="StrokePaint"/><feMergeNode in="SourceGraphic"/></feMerge>
            </filter></defs><g filter="url(#f)">)svg" +
      DashedMagnifiedCircle() + "</g>";
  for (const TinyStrokeLimit limit :
       {TinyStrokeLimit::FrameDashMeasureSteps, TinyStrokeLimit::FrameStrokeOutputPoints}) {
    EXPECT_EQ(TinyStrokeLimitUse(filtered, limit),
              TinyStrokeLimitUse(DashedMagnifiedCircle(), limit));
    ExpectTinyStrokeLimitIsExact(filtered, limit);
  }
}

TEST(RendererTinySkiaStrokeAccuracyTest, MiterLimitLeavesCurvedStrokesUnchanged) {
  // A curved path without corners draws the same under a miter limit of 4 and of 10^9.
  const auto render = [](std::string_view miterLimit) {
    SVGDocument document = HundredSquareDocument(
        R"svg(<path transform="translate(10 50)" )svg" + std::string(kCubicCircleData) +
        R"svg( fill="none" stroke="black" stroke-width="10" stroke-miterlimit=")svg" +
        std::string(miterLimit) + "\"/>");
    RendererTinySkia renderer;
    renderer.draw(document);
    EXPECT_FALSE(renderer.resourceStats().drawBudgetRejected);
    return renderer.takeSnapshot();
  };
  const RendererBitmap expected = render("4");
  EXPECT_THAT(CoveredPixels(expected, 0, 0, 100, 100), Gt(0u));
  editor::tests::CompareBitmapToBitmap(render("1e9"), expected, "miter_limit_curved_stroke",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererTinySkiaStrokeAccuracyTest, PrecisionFloorKeepsShortLinesOfWideStrokes) {
  // A line 0.01 long stroked 10^10 wide under matrix(1000 0 0 1e-8 0 50) covers the device
  // rectangle from (0, 0) to (10, 100). The stroke radius puts the precision floor's coordinate
  // at 5 x 10^9, which coarsens the curve tolerance, but the test for a zero-length line keeps the
  // caller's resolution, so the line is still stroked: it renders as that rectangle does.
  const auto render = [](std::string_view body) {
    SVGDocument document = HundredSquareDocument(body);
    RendererTinySkia renderer;
    renderer.draw(document);
    EXPECT_FALSE(renderer.resourceStats().drawBudgetRejected);
    return renderer.takeSnapshot();
  };
  const RendererBitmap line =
      render(R"svg(<path transform="matrix(1000 0 0 1e-8 0 50)" d="M0 0 L0.01 0" fill="none"
                      stroke="black" stroke-width="1e10"/>)svg");
  const RendererBitmap rect =
      render(R"svg(<rect x="0" y="0" width="10" height="100" fill="black"/>)svg");
  editor::tests::CompareBitmapToBitmap(line, rect, "short_line_of_wide_stroke",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererTinySkiaStrokeAccuracyTest, LargeCoordinateCurvesMatchTheirGoldenAtModestZoom) {
  // 50 solid and 50 dashed cubic curves in a 10,000-unit region whose corner is at
  // (4,000,000, 4,000,000), as projected map coordinates are, viewed at 8x on a 500 x 500 canvas.
  // At this scale every curve's tolerance is above one float step of its coordinates, so the
  // precision floor does not engage, and the render matches its golden, which the README in the
  // golden directory traces to a render without the floor.
  std::ifstream file("donner/svg/renderer/testdata/tiny_skia_large_coordinate_curves_8x.svg");
  ASSERT_TRUE(file.is_open());
  const std::string svg((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  SVGDocument document = ParseDocument(svg);
  RendererTinySkia renderer;
  renderer.draw(document);
  ASSERT_FALSE(renderer.resourceStats().drawBudgetRejected);
  editor::tests::CompareBitmapToGolden(
      renderer.takeSnapshot(),
      "donner/svg/renderer/testdata/golden/tiny_skia_large_coordinate_curves_8x.png",
      "large_coordinate_curves_8x", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererTinySkiaSecurityTest, ExtremeMagnificationStrokesWithinTheLimits) {
  // Past the precision of the circle's coordinates, every larger magnification subdivides its
  // curves to the same tolerance. The dashes start near the origin, where float steps are finest,
  // so every segment is past its floor only above a scale of about 2 x 10^6: magnified 10^9
  // times, the solid and the dashed circle fit the default limits with the same work as at 10^7.
  // At 10^7 the canvas lies inside the stroke band (and, dashed, inside one dash) around the
  // circle's point at the origin, so they cover it as a black square does. At 10^9 the outline's
  // device bounds pass the 32-bit integer range the rasterizer rounds them to, so it fills
  // nothing, as it would without the floor.
  SVGDocument squareDocument =
      HundredSquareDocument(R"svg(<rect width="100" height="100" fill="black"/>)svg");
  RendererTinySkia squareRenderer;
  squareRenderer.draw(squareDocument);
  const RendererBitmap square = squareRenderer.takeSnapshot();
  for (const std::string_view dash :
       {std::string_view(),
        std::string_view(R"svg(stroke-dasharray="4 4" stroke-dashoffset="4")svg")}) {
    SCOPED_TRACE(dash);
    std::array<std::pair<std::size_t, std::size_t>, 2> work;
    for (std::size_t i = 0; i < 2; ++i) {
      const std::string transform = std::string(R"svg(transform="translate(50 50) scale()svg") +
                                    (i == 0 ? "1e7" : "1e9") + R"svg()")svg";
      SVGDocument document = HundredSquareDocument(StrokedCircleElement(transform, dash));
      RendererTinySkia renderer;
      renderer.draw(document);
      EXPECT_FALSE(renderer.resourceStats().drawBudgetRejected);
      if (i == 0) {
        editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), square,
                                             "magnified_circle_covers_the_canvas",
                                             editor::tests::PixelmatchIdentityParams());
      }
      work[i] = {renderer.resourceStats().strokeOutputPoints,
                 renderer.resourceStats().dashMeasureSteps};
    }
    EXPECT_EQ(work[0], work[1]);
    EXPECT_THAT(work[1].first, testing::Lt(Path::kMaximumStrokeOutputPoints / 64));
  }
}

TEST(RendererTinySkiaSecurityTest, StrokesThatEachFitShareTheFrameStrokeOutput) {
  // Twenty stroked circles each fit the per-stroke limit; together they pass a lowered frame
  // total, so the frame is rejected, and the strokes after the rejection are not run.
  std::string body = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">)svg";
  for (int i = 0; i < 20; ++i) {
    body += R"svg(<circle cx=")svg" + std::to_string(10 + (i % 10) * 18) + R"svg(" cy=")svg" +
            std::to_string(20 + (i / 10) * 40) +
            R"svg(" r="8" fill="none" stroke="black" stroke-width="2"/>)svg";
  }
  body += "</svg>";
  SVGDocument document = ParseDocument(body);

  RendererTinySkia unlimited;
  unlimited.draw(document);
  const std::size_t total = unlimited.resourceStats().strokeOutputPoints;
  ASSERT_FALSE(unlimited.resourceStats().drawBudgetRejected);
  ASSERT_THAT(total, Gt(0u));

  RendererTinySkia limited;
  limited.setFrameStrokeOutputPointLimitForTesting(total / 2);
  limited.draw(document);
  EXPECT_TRUE(limited.resourceStats().drawBudgetRejected);
  EXPECT_THAT(limited.resourceStats().strokeOutputPoints, testing::Le(total / 2));
  EXPECT_THAT(limited.frameCounters().limitedStrokes, testing::Lt(20u));
}

void SetStrokePaint(RendererInterface& renderer) {
  PaintParams paint;
  paint.fill = PaintServer::None{};
  paint.stroke = PaintServer::Solid{css::Color(css::RGBA(0, 0, 0, 255))};
  renderer.setPaint(paint);
}

TEST(RendererTinySkiaSecurityTest, PolygonChecksSpanMasksAndOffscreenDrawsUntilTheNextFrame) {
  RendererTinySkia renderer;
  renderer.setPolygonIntersectionLimitForTesting(2);
  const RenderViewport viewport{.size = Vector2d(16.0, 16.0), .devicePixelRatio = 1.0};
  PaintParams paint;
  paint.fill = PaintServer::Solid{css::Color(css::RGBA(255, 0, 0, 255))};
  // The horizontal edge contributes no crossing. The two sloping edges overlap in X,
  // so this contour needs exactly one intersection check.
  const Path triangle =
      PathBuilder().moveTo({1, 1}).lineTo({7, 6}).lineTo({3, 1}).closePath().build();
  renderer.beginFrame(viewport);
  renderer.setPaint(paint);
  renderer.drawPath(PathShape{.path = &triangle}, {});
  EXPECT_THAT(renderer.polygonBudgetForTesting().checks(), testing::Eq(1u));

  auto offscreen = renderer.createOffscreenInstance();
  ASSERT_THAT(offscreen, testing::NotNull());
  offscreen->beginFrame(viewport);
  offscreen->setPaint(paint);
  ResolvedClip clip;
  clip.clipPaths.push_back({.path = triangle});
  offscreen->pushClip(clip);
  EXPECT_THAT(renderer.polygonBudgetForTesting().checks(), testing::Eq(2u));
  offscreen->popClip();
  offscreen->setTransform(Transform2d::Translate(1, 1));
  offscreen->drawPath(PathShape{.path = &triangle}, {});
  offscreen->endFrame();
  EXPECT_THAT(renderer.polygonBudgetForTesting().declined(), testing::Eq(1u));

  renderer.drawPath(PathShape{.path = &triangle}, {});
  EXPECT_THAT(renderer.polygonBudgetForTesting().checks(), testing::Eq(2u));
  EXPECT_THAT(renderer.polygonBudgetForTesting().declined(), testing::Eq(2u));
  renderer.endFrame();

  renderer.beginFrame(viewport);
  renderer.setPaint(paint);
  EXPECT_THAT(renderer.polygonBudgetForTesting().checks(), testing::Eq(0u));
  renderer.drawPath(PathShape{.path = &triangle}, {});
  EXPECT_THAT(renderer.polygonBudgetForTesting().checks(), testing::Eq(1u));
  EXPECT_THAT(renderer.polygonBudgetForTesting().declined(), testing::Eq(0u));
  renderer.endFrame();
}

TEST(RendererTinySkiaSecurityTest, PolygonChecksIncludeBothTransformedFilterPaintCaptures) {
  using components::FilterStandardInput;
  for (const auto input : {FilterStandardInput::FillPaint, FilterStandardInput::StrokePaint}) {
    SCOPED_TRACE(input == FilterStandardInput::FillPaint ? "FillPaint" : "StrokePaint");
    RendererTinySkia renderer;
    renderer.setPolygonIntersectionLimitForTesting(1);
    renderer.beginFrame(RenderViewport{.size = Vector2d(100, 100), .devicePixelRatio = 1.0});
    PaintParams paint;
    paint.fill = PaintServer::Solid{css::Color(css::RGBA(255, 0, 0, 255))};
    paint.stroke = PaintServer::Solid{css::Color(css::RGBA(0, 0, 255, 255))};
    renderer.setPaint(paint);
    const Path triangle =
        PathBuilder().moveTo({1, 1}).lineTo({7, 6}).lineTo({3, 1}).closePath().build();
    renderer.drawPath(PathShape{.path = &triangle}, {});
    ASSERT_THAT(renderer.polygonBudgetForTesting().checks(), testing::Eq(1u));
    ASSERT_THAT(renderer.polygonBudgetForTesting().declined(), testing::Eq(0u));

    components::FilterNode node;
    node.inputs.push_back(components::FilterInput{input});
    node.primitive = components::filter_primitive::Offset{.dx = 1.0, .dy = 1.0};
    components::FilterGraph graph;
    graph.nodes.push_back(std::move(node));
    renderer.setTransform(Transform2d::Rotate(0.3) * Transform2d::Translate(20, 20));
    renderer.pushFilterLayer(graph, Box2d::FromXYWH(0, 0, 32, 32));
    // Inspect the paint capture before any SourceGraphic draw can also take the fallback.
    EXPECT_THAT(renderer.polygonBudgetForTesting().checks(), testing::Eq(1u));
    EXPECT_THAT(renderer.polygonBudgetForTesting().declined(), testing::Eq(1u));
    renderer.popFilterLayer();
    renderer.endFrame();
  }
}

TEST(RendererPublicApiTest, TinyDashWorkCountsContoursAndZeroLengthPhaseBeforeRasterizing) {
  RendererTinySkia renderer;
  renderer.setDashWorkBudgetForTesting(8);
  std::unique_ptr<RendererInterface> offscreen = renderer.createOffscreenInstance();
  ASSERT_NE(offscreen, nullptr);
  renderer.beginFrame(RenderViewport{.size = Vector2d(16.0, 16.0), .devicePixelRatio = 1.0});
  offscreen->beginFrame(RenderViewport{.size = Vector2d(16.0, 16.0), .devicePixelRatio = 1.0});
  SetStrokePaint(renderer);
  SetStrokePaint(*offscreen);
  renderer.setTransform(Transform2d::Scale(8.0));
  offscreen->setTransform(Transform2d::Scale(8.0));

  const Path acceptedPath = PathBuilder()
                                .moveTo({0.25, 0.5})
                                .lineTo({0.75, 0.5})
                                .moveTo({0.25, 1.5})
                                .lineTo({0.75, 1.5})
                                .build();
  const Path rejectedPath = PathBuilder().moveTo({0.25, 1.0}).lineTo({0.75, 1.0}).build();
  const StrokeParams stroke{.strokeWidth = 0.25, .dashArray = {0.0, 0.0, 0.0, 0.0, 1.0, 1.0}};
  renderer.drawPath(PathShape{.path = &acceptedPath}, stroke);

  RendererResourceStats stats = renderer.resourceStats();
  EXPECT_EQ(stats.drawCalls, 1u);
  EXPECT_FALSE(stats.drawBudgetRejected);

  offscreen->drawPath(PathShape{.path = &rejectedPath}, stroke);
  stats = renderer.resourceStats();
  EXPECT_EQ(stats.drawCalls, 2u);
  EXPECT_TRUE(stats.drawBudgetRejected);

  const RendererBitmap acceptedSnapshot = renderer.takeSnapshot();
  const RendererBitmap rejectedSnapshot = offscreen->takeSnapshot();
  ASSERT_FALSE(acceptedSnapshot.empty());
  ASSERT_FALSE(rejectedSnapshot.empty());
  EXPECT_THAT(acceptedSnapshot.pixels, testing::Not(testing::Each(0)));
  EXPECT_THAT(rejectedSnapshot.pixels, testing::Each(0));
  offscreen->endFrame();
  renderer.endFrame();
}

TEST(RendererTinySkiaSecurityTest, PathMeasurementWorkTracksActualAggregateAcrossCurves) {
  RendererTinySkia renderer;
  renderer.beginFrame(RenderViewport{.size = Vector2d(2.0, 2.0), .devicePixelRatio = 1.0});
  SetStrokePaint(renderer);

  const Path maximumWorkPath =
      PathBuilder().moveTo({0.0, 0.0}).curveTo({0.0, 1.0}, {1.0, 0.0}, {1.0, 1.0}).build();
  const std::size_t actualWork = maximumWorkPath.measure().measurementWorkUnits();
  ASSERT_GT(actualWork, 0u);
  ASSERT_LE(actualWork, RendererDrawBudget::kMaximumPathMeasurementWorkUnits / 2u);
  const StrokeParams measuredStroke{
      .strokeWidth = 0.25, .dashArray = {0.5, 0.5}, .pathLength = 1.0};
  renderer.drawPath(PathShape{.path = &maximumWorkPath}, measuredStroke);

  RendererResourceStats stats = renderer.resourceStats();
  EXPECT_EQ(stats.pathMeasurementWorkUnits, actualWork);
  EXPECT_FALSE(stats.drawBudgetRejected);

  renderer.drawPath(PathShape{.path = &maximumWorkPath}, measuredStroke);

  stats = renderer.resourceStats();
  EXPECT_EQ(stats.pathMeasurementWorkUnits, actualWork * 2u);
  EXPECT_FALSE(stats.drawBudgetRejected);
  renderer.endFrame();
}

TEST(RendererTinySkiaSecurityTest, PathMeasurementQueriesStopAtExactAggregateCapPlusOne) {
  PathBuilder builder;
  for (int i = 0; i < 10; ++i) {
    builder.moveTo({0.0, 0.0}).curveTo({0.0, 1.0}, {1.0, 0.0}, {1.0, 1.0});
  }
  for (int i = 0; i < 54; ++i) {
    builder.lineTo({1.0, 1.0});
  }
  const Path exactWorkPath = builder.build();
  const std::size_t workPerQuery = exactWorkPath.measure().measurementWorkUnits();
  ASSERT_EQ(workPerQuery, 1024u);
  ASSERT_EQ(RendererDrawBudget::kMaximumPathMeasurementWorkUnits % workPerQuery, 0u);

  RendererTinySkia renderer;
  renderer.beginFrame(RenderViewport{.size = Vector2d(2.0, 2.0), .devicePixelRatio = 1.0});
  SetStrokePaint(renderer);
  const StrokeParams measuredStroke{
      .strokeWidth = 0.25, .dashArray = {1000.0, 1000.0}, .pathLength = 1.0};
  const std::size_t admittedQueries =
      RendererDrawBudget::kMaximumPathMeasurementWorkUnits / workPerQuery;
  for (std::size_t i = 0; i < admittedQueries; ++i) {
    renderer.drawPath(PathShape{.path = &exactWorkPath}, measuredStroke);
  }

  RendererResourceStats stats = renderer.resourceStats();
  EXPECT_EQ(stats.pathMeasurementWorkUnits, RendererDrawBudget::kMaximumPathMeasurementWorkUnits);
  EXPECT_FALSE(stats.drawBudgetRejected);

  renderer.drawPath(PathShape{.path = &exactWorkPath}, measuredStroke);
  stats = renderer.resourceStats();
  EXPECT_EQ(stats.pathMeasurementWorkUnits, RendererDrawBudget::kMaximumPathMeasurementWorkUnits);
  EXPECT_TRUE(stats.drawBudgetRejected);
  renderer.endFrame();
}

TEST(RendererTinySkiaSecurityTest, ClipMaskAllocationsStopAtTheSurfaceCountCap) {
  RendererTinySkia renderer;
  renderer.beginFrame(RenderViewport{.size = Vector2d(1.0, 1.0), .devicePixelRatio = 1.0});

  ResolvedClip clip;
  clip.clipRect = Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0);
  for (std::size_t i = 1; i < RendererSurfaceBudget::kMaximumSurfaces; ++i) {
    renderer.pushClip(clip);
    renderer.popClip();
  }

  RendererResourceStats stats = renderer.resourceStats();
  EXPECT_EQ(stats.surfaceCount, RendererSurfaceBudget::kMaximumSurfaces);
  EXPECT_EQ(stats.surfaceBytes, 4u + RendererSurfaceBudget::kMaximumSurfaces - 1u);
  EXPECT_FALSE(stats.surfaceBudgetRejected);

  renderer.pushClip(clip);
  renderer.popClip();
  stats = renderer.resourceStats();
  EXPECT_EQ(stats.surfaceCount, RendererSurfaceBudget::kMaximumSurfaces);
  EXPECT_TRUE(stats.surfaceBudgetRejected);
  renderer.endFrame();
}

TEST(RendererTinySkiaSecurityTest, NestedClipShapeMasksStopAtTheSurfaceCountCap) {
  RendererTinySkia renderer;
  renderer.beginFrame(RenderViewport{.size = Vector2d(1.0, 1.0), .devicePixelRatio = 1.0});

  const Path shapePath =
      PathBuilder().moveTo({0.0, 0.0}).lineTo({1.0, 0.0}).lineTo({1.0, 1.0}).closePath().build();
  ResolvedClip clip;
  clip.clipRect = Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0);
  clip.clipPaths.reserve(RendererSurfaceBudget::kMaximumSurfaces - 2u);
  for (std::size_t i = RendererSurfaceBudget::kMaximumSurfaces - 2u; i > 0; --i) {
    ClipPathShape shape;
    shape.path = shapePath;
    shape.layer = static_cast<int>(i);
    clip.clipPaths.push_back(std::move(shape));
  }

  renderer.pushClip(clip);
  RendererResourceStats stats = renderer.resourceStats();
  EXPECT_EQ(stats.surfaceCount, RendererSurfaceBudget::kMaximumSurfaces);
  EXPECT_FALSE(stats.surfaceBudgetRejected);
  renderer.popClip();

  ResolvedClip extraClip;
  extraClip.clipRect = Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0);
  renderer.pushClip(extraClip);
  renderer.popClip();
  stats = renderer.resourceStats();
  EXPECT_EQ(stats.surfaceCount, RendererSurfaceBudget::kMaximumSurfaces);
  EXPECT_TRUE(stats.surfaceBudgetRejected);
  renderer.endFrame();
}

TEST(RendererPublicApiTest, MalformedOrExcessivelyNestedClipGroupsFailClosed) {
  const Path rectangle = PathBuilder().addRect(Box2d::FromXYWH(0, 0, 2, 2)).build();
  for (int scenario = 0; scenario < 4; ++scenario) {
    SCOPED_TRACE(scenario);
    auto renderer = CreateActiveRendererInstance();
    ASSERT_THAT(renderer, testing::NotNull());
    renderer->beginFrame(RenderViewport{.size = Vector2d(2, 2)});
    ResolvedClip clip;
    if (scenario == 0) {
      clip.clipPaths.push_back({.path = rectangle, .layer = 1});
      clip.clipPaths.push_back({.groupPathCount = std::numeric_limits<std::size_t>::max()});
    } else if (scenario == 1) {
      clip.clipPaths.push_back({.path = rectangle, .layer = 0});
      clip.clipPaths.push_back({.path = rectangle, .layer = 2});
      clip.clipPaths.push_back({.groupPathCount = 2});
    } else if (scenario == 2) {
      clip.clipPaths.push_back({.path = rectangle, .layer = 257});
      for (int layer = 256; layer >= 0; --layer) {
        clip.clipPaths.push_back({.layer = layer, .groupPathCount = clip.clipPaths.size()});
      }
    } else {
      clip.clipPaths.push_back({.path = rectangle, .layer = 0});
      clip.clipPaths.push_back({.path = rectangle, .layer = 1});
    }
    renderer->pushClip(clip);
    PaintParams paint;
    paint.fill = PaintServer::Solid{css::Color(css::RGBA(255, 0, 0, 255))};
    renderer->setPaint(paint);
    renderer->drawRect(Box2d::FromXYWH(0, 0, 2, 2), StrokeParams{});
    renderer->popClip();
    renderer->endFrame();
    const RendererBitmap actual = NormalizeSnapshot(renderer->takeSnapshot());
    ASSERT_THAT(actual.empty(), testing::IsFalse());
    RendererBitmap empty = actual;
    std::fill(empty.pixels.begin(), empty.pixels.end(), 0);
    editor::tests::CompareBitmapToBitmap(actual, empty, "rejected_clip_group",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererTinySkiaSecurityTest, RetainedClipEpochMasksHaveAFrameSurfaceEnvelope) {
  constexpr std::size_t kRetainedClipMasks = 8;
  RendererTinySkia renderer;
  renderer.setRetainedSpansEnabled(true);

  const auto beginAndCheckEnvelope = [&]() {
    renderer.beginFrame(RenderViewport{.size = Vector2d(1.0, 1.0), .devicePixelRatio = 1.0});
    const RendererResourceStats stats = renderer.resourceStats();
    EXPECT_EQ(stats.surfaceCount, 1u + kRetainedClipMasks);
    EXPECT_EQ(stats.surfaceBytes, 4u + kRetainedClipMasks);
    EXPECT_FALSE(stats.surfaceBudgetRejected);
  };

  beginAndCheckEnvelope();
  ResolvedClip clip;
  clip.clipRect = Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0);
  const std::size_t admittedClipMasks =
      RendererSurfaceBudget::kMaximumSurfaces - 1u - kRetainedClipMasks;
  for (std::size_t i = 0; i < admittedClipMasks; ++i) {
    renderer.pushClip(clip);
    renderer.popClip();
  }
  EXPECT_EQ(renderer.resourceStats().surfaceCount, RendererSurfaceBudget::kMaximumSurfaces);
  renderer.pushClip(clip);
  renderer.popClip();
  EXPECT_TRUE(renderer.resourceStats().surfaceBudgetRejected);
  renderer.endFrame();

  beginAndCheckEnvelope();
  renderer.endFrame();
}

// -- Pixel access and custom matchers --

MATCHER_P4(Rgba, rMatcher, gMatcher, bMatcher, aMatcher, "has RGBA channels") {
  const std::array<int, 4> channels = {static_cast<int>(arg[0]), static_cast<int>(arg[1]),
                                       static_cast<int>(arg[2]), static_cast<int>(arg[3])};
  return testing::ExplainMatchResult(ElementsAre(rMatcher, gMatcher, bMatcher, aMatcher), channels,
                                     result_listener);
}

MATCHER(IsOpaque, "pixel is opaque (alpha >= 200)") {
  *result_listener << "alpha=" << static_cast<int>(arg[3]);
  return arg[3] >= 200;
}

MATCHER(IsTransparent, "pixel is transparent (alpha == 0)") {
  *result_listener << "alpha=" << static_cast<int>(arg[3]);
  return arg[3] == 0;
}

MATCHER(IsSemiTransparent, "pixel is semi-transparent (0 < alpha < 200)") {
  *result_listener << "alpha=" << static_cast<int>(arg[3]);
  return arg[3] > 0 && arg[3] < 200;
}

MATCHER(IsRedish, "pixel has dominant red channel") {
  *result_listener << "RGBA(" << static_cast<int>(arg[0]) << "," << static_cast<int>(arg[1]) << ","
                   << static_cast<int>(arg[2]) << "," << static_cast<int>(arg[3]) << ")";
  return arg[0] > 150 && arg[1] < 100 && arg[2] < 100 && arg[3] > 0;
}

MATCHER(IsGreenish, "pixel has dominant green channel") {
  *result_listener << "RGBA(" << static_cast<int>(arg[0]) << "," << static_cast<int>(arg[1]) << ","
                   << static_cast<int>(arg[2]) << "," << static_cast<int>(arg[3]) << ")";
  return arg[0] < 100 && arg[1] > 150 && arg[2] < 100 && arg[3] > 0;
}

MATCHER(IsBlueish, "pixel has dominant blue channel") {
  *result_listener << "RGBA(" << static_cast<int>(arg[0]) << "," << static_cast<int>(arg[1]) << ","
                   << static_cast<int>(arg[2]) << "," << static_cast<int>(arg[3]) << ")";
  return arg[0] < 100 && arg[1] < 100 && arg[2] > 150 && arg[3] > 0;
}

class DefaultMethodRenderer final : public RendererInterface {
public:
  void draw(SVGDocument& document) override { RendererDriver(*this).draw(document); }
  void draw(SVGDocument& document, ParseWarningSink& warningSink) override {
    RendererDriver(*this, /*verbose=*/false, nullptr, nullptr, &warningSink).draw(document);
  }
  int width() const override { return 0; }
  int height() const override { return 0; }
  void beginFrame(const RenderViewport&) override {}
  void endFrame() override {}
  void setTransform(const Transform2d&) override {}
  void pushTransform(const Transform2d&) override {}
  void popTransform() override {}
  void pushClip(const ResolvedClip&) override {}
  void popClip() override {}
  void pushIsolatedLayer(double, MixBlendMode) override {}
  void popIsolatedLayer() override {}
  void pushFilterLayer(const components::FilterGraph&, const std::optional<Box2d>&) override {}
  void popFilterLayer() override {}
  void pushMask(const std::optional<Box2d>&) override {}
  void transitionMaskToContent() override {}
  void popMask() override {}
  bool beginPatternTile(const Box2d&, const Transform2d&) override { return true; }
  bool beginPatternWindow(const Box2d&, const Transform2d&, const Vector2i&) override {
    return true;
  }
  void endPatternTile(bool, std::optional<std::uint64_t>) override {}
  void setPaint(const PaintParams&) override {}
  void drawPath(const PathShape&, const StrokeParams&) override {}
  void drawRect(const Box2d&, const StrokeParams&) override {}
  void drawEllipse(const Box2d&, const StrokeParams&) override {}
  void drawImage(const ImageResource& image, const ImageParams&) override {
    lastImage = image;
    ++drawImageCount;
  }
  void drawText(Registry&, const components::ComputedTextComponent&, const TextParams&) override {}
  RendererBitmap takeSnapshot() const override { return {}; }

  ImageResource lastImage;
  int drawImageCount = 0;
};

class DefaultTextureSnapshot final : public RendererTextureSnapshot {
public:
  Vector2i dimensions() const override { return Vector2i(3, 5); }
  AlphaType alphaType() const override { return AlphaType::Premultiplied; }
};

void AssignClipToSelf(ResolvedClip& clip) {
  ResolvedClip& same = clip;
  clip = same;
}

TEST(RendererPublicApiTest, DrawProducesSnapshotAndPng) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="6" viewBox="0 0 8 6">
        <rect width="8" height="6" fill="#00ff00" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);

  const RendererBitmap snapshot = renderer.takeSnapshot();
  ASSERT_FALSE(snapshot.empty());
  EXPECT_EQ(renderer.width(), 8);
  EXPECT_EQ(renderer.height(), 6);
  EXPECT_EQ(snapshot.dimensions, Vector2i(8, 6));
  EXPECT_GT(snapshot.rowBytes, 0u);

  const std::filesystem::path outputPath =
      std::filesystem::path(::testing::TempDir()) / "renderer_public_api.png";
  EXPECT_TRUE(renderer.save(outputPath.c_str()));
  ASSERT_TRUE(std::filesystem::exists(outputPath));
  EXPECT_GT(std::filesystem::file_size(outputPath), 0u);
}

TEST(RendererPublicApiTest, ForeignNamespaceWrapperRendersNothing) {
  // A retained foreign-namespace element is kept in the tree for whole-tree consumers, but no
  // conforming SVG consumer paints foreign content: neither the wrapper nor its SVG-namespace
  // children reach the canvas. Ground truth is the same document with the foreign subtree
  // deleted outright, which must be pixel-identical. The <g> wrapper render is the vacuity
  // guard: if it matched too, the fixture would be painting nothing either way.
  SVGDocument foreignDocument = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" xmlns:other="http://example.test/other" width="8" height="6" viewBox="0 0 8 6">
        <other:wrapper><rect width="8" height="6" fill="#00ff00" /></other:wrapper>
      </svg>
    )svg");
  SVGDocument removedDocument = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" xmlns:other="http://example.test/other" width="8" height="6" viewBox="0 0 8 6">
      </svg>
    )svg");
  SVGDocument groupDocument = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="6" viewBox="0 0 8 6">
        <g><rect width="8" height="6" fill="#00ff00" /></g>
      </svg>
    )svg");

  Renderer foreignRenderer;
  foreignRenderer.draw(foreignDocument);
  const RendererBitmap foreignSnapshot = NormalizeSnapshot(foreignRenderer.takeSnapshot());

  Renderer removedRenderer;
  removedRenderer.draw(removedDocument);
  const RendererBitmap removedSnapshot = NormalizeSnapshot(removedRenderer.takeSnapshot());

  Renderer groupRenderer;
  groupRenderer.draw(groupDocument);
  const RendererBitmap groupSnapshot = NormalizeSnapshot(groupRenderer.takeSnapshot());

  ASSERT_FALSE(foreignSnapshot.empty());
  ASSERT_FALSE(removedSnapshot.empty());
  ASSERT_FALSE(groupSnapshot.empty());

  editor::tests::CompareBitmapToBitmap(foreignSnapshot, removedSnapshot,
                                       "foreign_namespace_wrapper_renders_nothing",
                                       editor::tests::PixelmatchIdentityParams());

  // Vacuity guard: the same content under a <g> wrapper does paint, so the identity above is a
  // statement about foreign content and not about an empty fixture.
  ASSERT_EQ(groupSnapshot.pixels.size(), removedSnapshot.pixels.size());
  EXPECT_NE(groupSnapshot.pixels, removedSnapshot.pixels);
}

SVGDocument RasterFeImageDocument(std::string_view hostTransform) {
  return ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='10' viewBox='0 0 16 10'>"
      "<defs><filter id='f' filterUnits='userSpaceOnUse' primitiveUnits='userSpaceOnUse'"
      " x='0' y='0' width='12' height='8' color-interpolation-filters='sRGB'>"
      "<feImage "
      "href='data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAQAAAACCAYAAAB/"
      "qH1jAAAADklEQVR4nGNg+I8G0QUABykP8RHZtOEAAAAASUVORK5CYII='"
      " x='2' y='2' width='4' height='2' preserveAspectRatio='none'"
      " image-rendering='crisp-edges'/></filter></defs>"
      "<rect width='12' height='8' fill='red' filter='url(#f)' transform='" +
      std::string(hostTransform) + "'/></svg>");
}

TEST(RendererPublicApiTest, RasterFeImageUprightMatchesLiteralPlacement) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Renderer does not support filter effects";
  }
  SVGDocument document = RasterFeImageDocument("matrix(1 0 0 1 0 0)");
  SVGDocument expected = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="10" viewBox="0 0 16 10">
        <rect x="2" y="2" width="4" height="2" fill="#00ff00"/>
      </svg>
    )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actualBitmap = NormalizeSnapshot(renderer.takeSnapshot());
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  const RendererBitmap expectedBitmap = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(actualBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(expectedBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(actualBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  ASSERT_THAT(expectedBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  EXPECT_THAT(PixelAt(expectedBitmap, 3, 2), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(expectedBitmap, 6, 2), test::Rgba(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(actualBitmap, expectedBitmap, "raster_feimage_upright",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(PixelAt(actualBitmap, 3, 2), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actualBitmap, 6, 2), test::Rgba(0, 0, 0, 0));
}

TEST(RendererPublicApiTest, RasterFeImageTranslatedMatchesLiteralPlacement) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Renderer does not support filter effects";
  }
  SVGDocument document = RasterFeImageDocument("translate(4 1)");
  SVGDocument expected = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="10" viewBox="0 0 16 10">
        <rect x="6" y="3" width="4" height="2" fill="#00ff00"/>
      </svg>
    )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actualBitmap = NormalizeSnapshot(renderer.takeSnapshot());
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  const RendererBitmap expectedBitmap = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(actualBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(expectedBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(actualBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  ASSERT_THAT(expectedBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  EXPECT_THAT(PixelAt(expectedBitmap, 7, 3), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(expectedBitmap, 3, 2), test::Rgba(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(actualBitmap, expectedBitmap, "raster_feimage_translated",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(PixelAt(actualBitmap, 7, 3), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actualBitmap, 3, 2), test::Rgba(0, 0, 0, 0));
}

TEST(RendererPublicApiTest, RasterFeImageScaledMatchesLiteralPlacement) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Renderer does not support filter effects";
  }
  SVGDocument document = RasterFeImageDocument("scale(2 1)");
  SVGDocument expected = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="10" viewBox="0 0 16 10">
        <rect x="4" y="2" width="8" height="2" fill="#00ff00"/>
      </svg>
    )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actualBitmap = NormalizeSnapshot(renderer.takeSnapshot());
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  const RendererBitmap expectedBitmap = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(actualBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(expectedBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(actualBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  ASSERT_THAT(expectedBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  EXPECT_THAT(PixelAt(expectedBitmap, 9, 2), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(expectedBitmap, 3, 2), test::Rgba(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(actualBitmap, expectedBitmap, "raster_feimage_scaled",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(PixelAt(actualBitmap, 9, 2), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actualBitmap, 3, 2), test::Rgba(0, 0, 0, 0));
}

TEST(RendererPublicApiTest, RasterFeImageQuarterTurnMatchesLiteralPlacement) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Renderer does not support filter effects";
  }
  SVGDocument document = RasterFeImageDocument("matrix(0 1 -1 0 12 0)");
  SVGDocument expected = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="10" viewBox="0 0 16 10">
        <rect x="8" y="2" width="2" height="4" fill="#00ff00"/>
      </svg>
    )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actualBitmap = NormalizeSnapshot(renderer.takeSnapshot());
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  const RendererBitmap expectedBitmap = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(actualBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(expectedBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(actualBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  ASSERT_THAT(expectedBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  EXPECT_THAT(PixelAt(expectedBitmap, 9, 3), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(expectedBitmap, 4, 2), test::Rgba(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(actualBitmap, expectedBitmap, "raster_feimage_quarterturn",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(PixelAt(actualBitmap, 9, 3), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actualBitmap, 4, 2), test::Rgba(0, 0, 0, 0));
}

TEST(RendererPublicApiTest, RasterFeImageAsymmetricQuarterTurnMatchesLiteralPlacement) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Renderer does not support filter effects";
  }
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="10" viewBox="0 0 16 10">
        <defs><filter id="f" filterUnits="userSpaceOnUse" primitiveUnits="userSpaceOnUse"
                      x="0" y="0" width="12" height="8" color-interpolation-filters="sRGB">
          <feImage href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAQAAAACCAYAAAB/qH1jAAAAEklEQVR4nGP4z8DwH4SRIKoAAAslD/HAvA0nAAAAAElFTkSuQmCC"
                   x="2" y="2" width="4" height="2" preserveAspectRatio="none"
                   image-rendering="crisp-edges"/>
        </filter></defs>
        <rect width="12" height="8" fill="red" filter="url(#f)"
              transform="matrix(0 1 -1 0 12 0)"/>
      </svg>
    )svg");
  SVGDocument expected = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="10" viewBox="0 0 16 10">
        <rect x="8" y="2" width="2" height="2" fill="#ff0000"/>
        <rect x="8" y="4" width="2" height="2" fill="#00ff00"/>
      </svg>
    )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actualBitmap = NormalizeSnapshot(renderer.takeSnapshot());
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  const RendererBitmap expectedBitmap = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(actualBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(expectedBitmap.empty(), testing::IsFalse());
  ASSERT_THAT(actualBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  ASSERT_THAT(expectedBitmap.dimensions, testing::Eq(Vector2i(16, 10)));
  EXPECT_THAT(PixelAt(expectedBitmap, 8, 3), test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(expectedBitmap, 9, 4), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(expectedBitmap, 4, 2), test::Rgba(0, 0, 0, 0));
  editor::tests::CompareBitmapToBitmap(actualBitmap, expectedBitmap,
                                       "raster_feimage_asymmetric_quarterturn",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(PixelAt(actualBitmap, 8, 3), test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(actualBitmap, 9, 4), test::Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(actualBitmap, 4, 2), test::Rgba(0, 0, 0, 0));
}

TEST(RendererPublicApiTest, FeImageFragmentUsesItsOwnSubregionOrigin) {
  struct PlacementCase {
    std::string_view attributes;
    Vector2i origin;
    std::string_view sourceTransform;
  };
  const std::array<PlacementCase, 6> cases = {{
      {" x='11' y='12' width='18' height='16'", {11, 12}, ""},
      {" x='0' y='0' width='18' height='16'", {0, 0}, ""},
      {" x='21' y='23' width='18' height='16'", {21, 23}, ""},
      {" x='11' width='18'", {11, 4}, ""},
      {" y='12' height='16'", {3, 12}, ""},
      {" x='11' y='12' width='18' height='16'", {11, 12}, " transform='translate(2 1)'"},
  }};
  for (size_t index = 0; index < cases.size(); ++index) {
    const PlacementCase& testCase = cases[index];
    SCOPED_TRACE(testCase.attributes);
    const std::string coordinates = " x='" + std::to_string(testCase.origin.x) + "' y='" +
                                    std::to_string(testCase.origin.y) + "'";
    SVGDocument document = ParseDocument(
        "<svg xmlns='http://www.w3.org/2000/svg' width='32' height='32'>"
        "<defs><rect id='source' width='6' height='8' fill='green'" +
        std::string(testCase.sourceTransform) + "/>" +
        "<filter id='f' filterUnits='userSpaceOnUse' x='3' y='4' width='24' height='22'>"
        "<feImage href='#source' image-rendering='crisp-edges'" +
        std::string(testCase.attributes) +
        "/>"
        "</filter></defs><rect x='10' y='10' width='12' height='12' fill='red' filter='url(#f)'/>"
        "</svg>");
    SVGDocument expected = ParseDocument(
        "<svg xmlns='http://www.w3.org/2000/svg' width='32' height='32'>"
        "<defs><clipPath id='bounds'><rect x='3' y='4' width='24' height='22'/></clipPath></defs>"
        "<rect" +
        coordinates + " width='6' height='8' fill='green' clip-path='url(#bounds)'" +
        std::string(testCase.sourceTransform) +
        "/>"
        "</svg>");
    Renderer renderer;
    renderer.draw(document);
    Renderer expectedRenderer;
    expectedRenderer.draw(expected);
    editor::tests::CompareBitmapToBitmap(
        NormalizeSnapshot(renderer.takeSnapshot()),
        NormalizeSnapshot(expectedRenderer.takeSnapshot()),
        "feimage_fragment_subregion_origin_" + std::to_string(index),
        editor::tests::PixelmatchIdentityParams());
  }
}

class UnrequestedImportLoader final : public ResourceLoaderInterface {
public:
  enum class Response { Cyclic, Deep, Oversized };

  UnrequestedImportLoader(std::shared_ptr<std::size_t> calls, Response response)
      : calls_(std::move(calls)), response_(response) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view /*url*/) override {
    ++*calls_;
    if (response_ == Response::Oversized) {
      return std::vector<uint8_t>(UrlLoader::kDefaultMaximumResourceSize + 1, 'x');
    }
    if (response_ == Response::Cyclic) {
      const std::string css = "@import 'https://example.test/style.css';";
      return std::vector<uint8_t>(css.begin(), css.end());
    }
    std::string css;
    for (std::size_t depth = 0; depth < 256; ++depth) {
      css += "@media all {";
    }
    css += "@import 'https://example.test/next-level.css';";
    css.append(256, '}');
    return std::vector<uint8_t>(css.begin(), css.end());
  }

private:
  std::shared_ptr<std::size_t> calls_;
  Response response_;
};

TEST(RendererPublicApiTest, HostileCssImportResponsesAreFetchedOnceAndBounded) {
  for (const auto response :
       {UnrequestedImportLoader::Response::Cyclic, UnrequestedImportLoader::Response::Deep,
        UnrequestedImportLoader::Response::Oversized}) {
    SCOPED_TRACE(static_cast<int>(response));
    auto calls = std::make_shared<std::size_t>(0);
    SVGDocument::Settings settings;
    settings.resourceLoader = std::make_unique<UnrequestedImportLoader>(calls, response);
    ParseWarningSink warnings;
    auto result = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4'>"
        "<style>@import url('https://example.test/style.css'); rect { fill: green; }</style>"
        "<rect width='4' height='4' fill='red'/></svg>",
        warnings, parser::SVGParser::Options(), std::move(settings));
    ASSERT_THAT(result.hasError(), testing::IsFalse());
    SVGDocument document = std::move(result.result());
    // Parsing never fetches: imports load when the document is first prepared for rendering.
    EXPECT_EQ(*calls, 0u);
    RendererTinySkia renderer;
    renderer.draw(document);
    renderer.draw(document);
    // A self-import is a cycle, imports nested in @media blocks are never requested, and an
    // oversized response is rejected; each case makes exactly one request across both draws.
    EXPECT_EQ(*calls, 1u);
    EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
    RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
    ASSERT_FALSE(snapshot.empty());
    EXPECT_THAT(PixelAt(snapshot, 2, 2), test::Rgba(0, 128, 0, 255));
  }
}

TEST(RendererPublicApiTest, SecureStaticDoesNotFetchSvgNamedGif) {
  auto calls = std::make_shared<std::size_t>(0);
  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureStatic;
  settings.resourceLoader =
      std::make_unique<UnrequestedImportLoader>(calls, UnrequestedImportLoader::Response::Cyclic);
  ParseWarningSink warnings;
  auto result = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<use href='image.gif#x'/></svg>",
      warnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_THAT(result.hasError(), testing::IsFalse());
  RendererTinySkia renderer;
  renderer.draw(result.result());
  EXPECT_THAT(*calls, testing::Eq(0u));
}

TEST(RendererPublicApiTest, UnloadedCssImportKeepsFollowingLocalRules) {
  // No resource loader is configured, so the import is diagnosed and ignored.
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4'>"
      "<style>@import 'hidden.css'; rect { fill: green; }</style>"
      "<rect width='4' height='4' fill='red'/></svg>");
  SVGDocument reference = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4'>"
      "<rect width='4' height='4' fill='green'/></svg>");
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(actual.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "unloaded_css_import_following_rule", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ImportedCssRulesRenderBeforeLocalRules) {
  class ThemeLoader final : public ResourceLoaderInterface {
  public:
    std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
        std::string_view url) override {
      if (url != "theme.css") {
        return ResourceLoaderError::NotFound;
      }
      constexpr std::string_view kCss = "rect { fill: red; stroke: green; } #r { fill: green; }";
      return std::vector<uint8_t>(kCss.begin(), kCss.end());
    }
  };
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<ThemeLoader>();
  ParseWarningSink warnings;
  auto result = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<style>@import 'theme.css'; rect { stroke: blue; }</style>"
      "<rect id='r' x='2' y='2' width='4' height='4' stroke-width='2'/></svg>",
      warnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_THAT(result.hasError(), testing::IsFalse());
  SVGDocument reference = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
      "<rect x='2' y='2' width='4' height='4' stroke-width='2' fill='green' stroke='blue'/></svg>");
  Renderer actual;
  actual.draw(result.result());
  Renderer expected;
  expected.draw(reference);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(actual.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "imported_css_rules_cascade", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, UnknownSvgWrapperDoesNotPaintDescendants) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="12">
        <rect width="16" height="12" fill="green"/>
        <unsupported style="display:inline !important" fill="red">
          <g><rect width="16" height="12"/></g>
        </unsupported>
      </svg>
    )svg");
  SVGDocument expected = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="12">
        <rect width="16" height="12" fill="green"/>
      </svg>
    )svg");

  ASSERT_THAT(document.querySelector("unsupported"), testing::Ne(std::nullopt));
  Renderer renderer;
  renderer.draw(document);
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                       NormalizeSnapshot(expectedRenderer.takeSnapshot()),
                                       "unknown_svg_wrapper_does_not_paint_descendants",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, SourceInsertedUnsupportedWrappersDoNotPaint) {
  for (const std::string_view replacement :
       {"<unsupported id='u' style='display:inline!important'><rect id='inner' width='16' "
        "height='12' fill='red'/></unsupported>",
        "<other:g id='u'><rect id='inner' width='16' height='12' fill='red'/></other:g>"}) {
    SCOPED_TRACE(replacement);
    SVGDocument document = ParseDocument(R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" xmlns:other="http://example.test/other" width="16" height="12">
          <rect width="16" height="12" fill="green"/>
          <g id="host"><rect id="old"/></g>
        </svg>
      )svg");
    SVGDocument expected = ParseDocument(R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="16" height="12">
          <rect width="16" height="12" fill="green"/>
        </svg>
      )svg");
    constexpr std::string_view oldChild = R"(<rect id="old"/>)";
    const size_t editStart = document.source().find(oldChild);
    ASSERT_THAT(editStart, testing::Ne(std::string_view::npos));
    const auto result = document.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(editStart),
                             FileOffset::Offset(editStart + oldChild.size())},
        .replacement = replacement,
        .sourceVersion = document.sourceVersion(),
    });
    ASSERT_THAT(result.applied, testing::IsTrue());
    ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
    ASSERT_THAT(document.querySelector("#u"), testing::Ne(std::nullopt));
    EXPECT_THAT(document.querySelector("#u")->type(), testing::Eq(ElementType::Unknown));
    ASSERT_THAT(document.querySelector("#inner"), testing::Ne(std::nullopt));
    EXPECT_THAT(document.querySelector("#inner")->type(), testing::Eq(ElementType::Rect));
    Renderer renderer;
    renderer.draw(document);
    Renderer expectedRenderer;
    expectedRenderer.draw(expected);
    editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                         NormalizeSnapshot(expectedRenderer.takeSnapshot()),
                                         "source_inserted_unsupported_wrapper",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, SourceProjectionPromotesKnownSvgContainerToRenderableGroup) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="12"/>
    )svg");
  SVGUnknownElement container = SVGUnknownElement::Create(document, "g");
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setWidth(Lengthd(16));
  rect.setHeight(Lengthd(12));
  rect.setAttribute("fill", "green");
  container.appendChild(rect);
  const auto result = document.insertElement(document.svgElement(), container);
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  EXPECT_THAT(container.type(), testing::Eq(ElementType::G));
  SVGDocument expected = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="12">
        <g><rect width="16" height="12" fill="green"/></g>
      </svg>
    )svg");
  Renderer renderer;
  renderer.draw(document);
  Renderer expectedRenderer;
  expectedRenderer.draw(expected);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()),
                                       NormalizeSnapshot(expectedRenderer.takeSnapshot()),
                                       "source_projection_known_group",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NamespaceAttributeChangesReprojectExistingGeometry) {
  for (const bool prefixed : {false, true}) {
    SCOPED_TRACE(prefixed);
    SVGDocument document = ParseDocument(
        prefixed ? "<svg xmlns='http://www.w3.org/2000/svg' xmlns:p='http://www.w3.org/2000/svg' "
                   "width='16' height='12'><p:g id='target'><p:rect width='16' height='12' "
                   "fill='green'/></p:g></svg>"
                 : "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'><g "
                   "id='target'><rect width='16' height='12' fill='green'/></g></svg>");
    SVGDocument empty =
        ParseDocument("<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'/>");
    SVGDocument green = ParseDocument(
        "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'><rect width='16' "
        "height='12' fill='green'/></svg>");
    SVGElement target = *document.querySelector("#target");
    const xml::XMLQualifiedName name =
        prefixed ? xml::XMLQualifiedName("xmlns", "p") : xml::XMLQualifiedName("xmlns");
    Renderer renderer;
    renderer.draw(document);
    const auto changed = document.setElementAttribute(target, name, "http://example.test/foreign");
    ASSERT_THAT(changed.applied, testing::IsTrue());
    ASSERT_THAT(changed.diagnostic, testing::Eq(std::nullopt));
    EXPECT_THAT(target.type(), testing::Eq(ElementType::Unknown));
    renderer.draw(document);
    Renderer emptyRenderer;
    emptyRenderer.draw(empty);
    editor::tests::CompareBitmapToBitmap(
        NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(emptyRenderer.takeSnapshot()),
        "namespace_attribute_hides_geometry", editor::tests::PixelmatchIdentityParams());
    const auto restored = document.removeElementAttribute(target, name);
    ASSERT_THAT(restored.applied, testing::IsTrue());
    ASSERT_THAT(restored.diagnostic, testing::Eq(std::nullopt));
    EXPECT_THAT(target.type(), testing::Eq(ElementType::G));
    renderer.draw(document);
    Renderer greenRenderer;
    greenRenderer.draw(green);
    editor::tests::CompareBitmapToBitmap(
        NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(greenRenderer.takeSnapshot()),
        "namespace_attribute_restores_geometry", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, ForeignNamespaceStylesheetStopsApplyingItsRules) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<style id='sheet'>rect {fill:red}</style><rect width='16' height='12' fill='green'/></svg>");
  SVGDocument green = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'><rect width='16' height='12' "
      "fill='green'/></svg>");
  SVGElement sheet = *document.querySelector("#sheet");
  Renderer renderer;
  renderer.draw(document);
  const auto result = document.setElementAttribute(sheet, "xmlns", "http://example.test/foreign");
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  renderer.draw(document);
  Renderer expected;
  expected.draw(green);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "foreign_namespace_stylesheet", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ForeignNamespaceAnimationStopsApplyingItsOverride) {
  SVGDocument document = ParseDocumentWithExperimental(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<rect width='16' height='12' fill='green'>"
      "<set id='animation' attributeName='fill' to='red' begin='0s' dur='10s'/></rect></svg>");
  SVGDocument green = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'><rect width='16' height='12' "
      "fill='green'/></svg>");
  SVGDocument red = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'><rect width='16' height='12' "
      "fill='red'/></svg>");
  Renderer greenRenderer;
  greenRenderer.draw(green);
  const RendererBitmap greenBitmap = NormalizeSnapshot(greenRenderer.takeSnapshot());
  Renderer redRenderer;
  redRenderer.draw(red);
  const RendererBitmap redBitmap = NormalizeSnapshot(redRenderer.takeSnapshot());

  // Anti-vacuity: the SVG-namespace animation applies before the edit.
  SVGElement animation = *document.querySelector("#animation");
  document.setTime(1.0);
  Renderer renderer;
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), redBitmap,
                                       "svg_namespace_animation_applies",
                                       editor::tests::PixelmatchIdentityParams());

  const auto foreign =
      document.setElementAttribute(animation, "xmlns", "http://example.test/foreign");
  ASSERT_THAT(foreign.applied, testing::IsTrue());
  ASSERT_THAT(foreign.diagnostic, testing::Eq(std::nullopt));
  document.setTime(1.0);
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), greenBitmap,
                                       "foreign_namespace_animation_inert",
                                       editor::tests::PixelmatchIdentityParams());

  const auto restored = document.removeElementAttribute(animation, "xmlns");
  ASSERT_THAT(restored.applied, testing::IsTrue());
  ASSERT_THAT(restored.diagnostic, testing::Eq(std::nullopt));
  document.setTime(1.0);
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(renderer.takeSnapshot()), redBitmap,
                                       "restored_namespace_animation_applies",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ForeignGradientStopIsExcludedAfterNamespaceEdit) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<defs><linearGradient id='paint'><stop id='stop' offset='0' stop-color='red'/>"
      "<stop offset='1' stop-color='green'/></linearGradient></defs>"
      "<rect width='16' height='12' fill='url(#paint)'/></svg>");
  SVGDocument green = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'><rect width='16' height='12' "
      "fill='green'/></svg>");
  SVGElement stop = *document.querySelector("#stop");
  Renderer renderer;
  renderer.draw(document);
  const auto result = document.setElementAttribute(stop, "xmlns", "http://example.test/foreign");
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  renderer.draw(document);
  Renderer expected;
  expected.draw(green);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "foreign_namespace_gradient_stop", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NamespaceSourceValueEditUpdatesMembership) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<g id='target' xmlns='http://www.w3.org/2000/svg'><rect width='16' height='12' "
      "fill='green'/></g></svg>");
  const std::string_view declaration = "http://www.w3.org/2000/svg";
  const size_t offset = document.source().rfind(declaration);
  ASSERT_THAT(offset, testing::Ne(std::string_view::npos));
  const auto result = document.applySourceEdit(xml::XMLEditIntent{
      .range =
          SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + declaration.size())},
      .replacement = "http://example.test/foreign",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#target")->type(), testing::Eq(ElementType::Unknown));
  Renderer renderer;
  renderer.draw(document);
  SVGDocument empty =
      ParseDocument("<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'/>");
  Renderer expected;
  expected.draw(empty);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "namespace_source_value_edit", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NamespaceFlipPreservesDescendantOverrideAndMaskBehavior) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<mask id='mask' maskUnits='userSpaceOnUse' x='0' y='0' width='16' height='12'>"
      "<g xmlns='http://www.w3.org/2000/svg'><rect width='16' height='12' fill='white'/></g></mask>"
      "<rect width='16' height='12' fill='green' mask='url(#mask)'/></svg>");
  SVGDocument green = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'><rect width='16' height='12' "
      "fill='green'/></svg>");
  SVGElement mask = *document.querySelector("#mask");
  Renderer renderer;
  renderer.draw(document);
  const auto foreign = document.setElementAttribute(mask, "xmlns", "http://example.test/foreign");
  ASSERT_THAT(foreign.applied, testing::IsTrue());
  ASSERT_THAT(foreign.diagnostic, testing::Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("mask g")->type(), testing::Eq(ElementType::G));
  const auto restored = document.removeElementAttribute(mask, "xmlns");
  ASSERT_THAT(restored.applied, testing::IsTrue());
  ASSERT_THAT(restored.diagnostic, testing::Eq(std::nullopt));
  EXPECT_THAT(mask.type(), testing::Eq(ElementType::Mask));
  renderer.draw(document);
  Renderer expected;
  expected.draw(green);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "namespace_mask_restoration", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ForeignReferencedGradientDoesNotKeepCachedInheritance) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<defs><linearGradient id='base'><stop stop-color='green'/></linearGradient>"
      "<linearGradient id='derived' href='#base'/></defs>"
      "<rect width='16' height='12' fill='url(#derived) red'/></svg>");
  Renderer renderer;
  renderer.draw(document);
  const auto result = document.setElementAttribute(*document.querySelector("#base"), "xmlns",
                                                   "http://example.test/foreign");
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  renderer.draw(document);
  SVGDocument empty = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<defs><linearGradient id='base' xmlns='http://example.test/foreign'>"
      "<stop stop-color='green'/></linearGradient>"
      "<linearGradient id='derived' href='#base'/></defs>"
      "<rect width='16' height='12' fill='url(#derived) red'/></svg>");
  Renderer expected;
  expected.draw(empty);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "foreign_cached_gradient_inheritance", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ForeignTextSpanDoesNotContributeGlyphsAfterNamespaceEdit) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='32'>"
      "<text x='2' y='24' font-size='20'>A<tspan id='span'>B</tspan>C</text></svg>");
  SVGDocument expectedDocument = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='32'>"
      "<text x='2' y='24' font-size='20'>AC</text></svg>");
  Renderer renderer;
  renderer.draw(document);
  const auto result = document.setElementAttribute(*document.querySelector("#span"), "xmlns",
                                                   "http://example.test/foreign");
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  renderer.draw(document);
  Renderer expected;
  expected.draw(expectedDocument);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "foreign_text_span_after_namespace_edit", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ForeignComponentTransferFunctionDoesNotAffectChannels) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<filter id='f' color-interpolation-filters='sRGB'><feComponentTransfer>"
      "<feFuncR id='function' type='linear' slope='0'/></feComponentTransfer></filter>"
      "<rect width='16' height='12' fill='red' filter='url(#f)'/></svg>");
  Renderer renderer;
  renderer.draw(document);
  const auto filter = document.querySelector("#f");
  ASSERT_THAT(filter, testing::Ne(std::nullopt));
  const auto transfer = filter->firstChild();
  ASSERT_THAT(transfer, testing::Ne(std::nullopt));
  const auto function = transfer->firstChild();
  ASSERT_THAT(function, testing::Ne(std::nullopt));
  const auto result =
      document.setElementAttribute(*function, "xmlns", "http://example.test/foreign");
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  renderer.draw(document);
  SVGDocument expectedDocument = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'><rect width='16' height='12' "
      "fill='red'/></svg>");
  Renderer expected;
  expected.draw(expectedDocument);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "foreign_component_transfer_function", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ForeignClipChildDoesNotContributeRetainedGeometry) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<clipPath id='clip'><rect id='shape' width='8' height='12'/></clipPath>"
      "<rect width='16' height='12' fill='green' clip-path='url(#clip)'/></svg>");
  Renderer renderer;
  renderer.draw(document);
  const auto shape = document.querySelector("#shape");
  ASSERT_THAT(shape, testing::Ne(std::nullopt));
  const auto result = document.setElementAttribute(*shape, "xmlns", "http://example.test/foreign");
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  renderer.draw(document);
  SVGDocument empty = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<clipPath id='clip'/><rect width='16' height='12' fill='green' "
      "clip-path='url(#clip)'/></svg>");
  Renderer expected;
  expected.draw(empty);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "foreign_clip_child_after_namespace_edit", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RebindingForeignRectangleBuildsRenderableGeometry) {
  SVGDocument document = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://example.test/foreign' "
      "id='namespace' width='16' height='12'>"
      "<x:rect id='shape' width='16' height='12' fill='green'/></svg>");
  const auto owner = document.svgElement();
  const auto shape = owner.firstChild();
  ASSERT_THAT(shape, testing::Ne(std::nullopt));
  EXPECT_THAT(shape->type(), testing::Eq(ElementType::Unknown));
  Renderer renderer;
  renderer.draw(document);
  const auto result = document.setElementAttribute(owner, xml::XMLQualifiedNameRef("xmlns", "x"),
                                                   "http://www.w3.org/2000/svg");
  ASSERT_THAT(result.applied, testing::IsTrue());
  ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
  EXPECT_THAT(result.scope, testing::Eq(xml::ReparseScope::AttributeValue));
  EXPECT_THAT(shape->type(), testing::Eq(ElementType::Rect));
  renderer.draw(document);
  SVGDocument expectedDocument = ParseDocument(
      "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='12'>"
      "<rect width='16' height='12' fill='green'/></svg>");
  Renderer expected;
  expected.draw(expectedDocument);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(renderer.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "foreign_rectangle_promotion", editor::tests::PixelmatchIdentityParams());
}

// An image, a use and a gradient built incrementally, by a namespace rebind or a source insertion,
// render exactly like a fresh parse of the edited source: translated red image, green used swatch,
// blue gradient fill.
TEST(RendererPublicApiTest, IncrementallyBuiltElementsRenderLikeAFreshParse) {
  constexpr std::string_view kRedPng =
      "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR42mP4z8DwH4QZ"
      "YAwAR8oH+Rq28akAAAAASUVORK5CYII=";
  const std::string elements =
      "<x:image width='8' height='12' transform='translate(2 0)' href='" + std::string(kRedPng) +
      "'/><x:use x='8' href='#swatch'/><x:linearGradient id='paint'>"
      "<x:stop offset='0' stop-color='blue'/><x:stop offset='1' stop-color='blue'/>"
      "</x:linearGradient><rect x='16' width='8' height='12' fill='url(#paint)'/>";
  std::string unprefixed = elements;
  for (std::size_t pos = unprefixed.find("x:"); pos != std::string::npos;
       pos = unprefixed.find("x:", pos)) {
    unprefixed.erase(pos, 2);
  }
  constexpr std::string_view kHeader =
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://example.test/foreign' width='24' "
      "height='12'><defs><rect id='swatch' width='8' height='12' fill='green'/></defs>";

  struct EditCase {
    std::string_view name;
    std::string_view label;
    std::string source;
    std::function<xml::ApplySourceEditResult(SVGDocument&)> edit;
    xml::ReparseScope scope;
  };
  const std::vector<EditCase> cases = {
      {"namespace rebind", "incrementally_built_by_rebind",
       std::string(kHeader) + elements + "</svg>",
       [](SVGDocument& document) {
         return document.setElementAttribute(document.svgElement(),
                                             xml::XMLQualifiedNameRef("xmlns", "x"),
                                             "http://www.w3.org/2000/svg");
       },
       xml::ReparseScope::AttributeValue},
      {"source insertion", "incrementally_built_by_insertion",
       std::string(kHeader) + "<g id='host'><rect id='old'/></g></svg>",
       [&unprefixed](SVGDocument& document) {
         constexpr std::string_view kOld = "<rect id='old'/>";
         const std::size_t start = document.source().find(kOld);
         return document.applySourceEdit(xml::XMLEditIntent{
             .range =
                 SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + kOld.size())},
             .replacement = unprefixed,
             .sourceVersion = document.sourceVersion(),
         });
       },
       xml::ReparseScope::ElementSubtree},
  };
  for (const EditCase& editCase : cases) {
    SCOPED_TRACE(editCase.name);
    SVGDocument document = ParseDocument(editCase.source);
    Renderer renderer;
    renderer.draw(document);

    const xml::ApplySourceEditResult result = editCase.edit(document);
    ASSERT_THAT(result.applied, testing::IsTrue());
    ASSERT_THAT(result.diagnostic, testing::Eq(std::nullopt));
    EXPECT_THAT(result.scope, testing::Eq(editCase.scope));

    renderer.draw(document);
    const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
    SVGDocument reparsed = ParseDocument(document.source());
    Renderer reparsedRenderer;
    reparsedRenderer.draw(reparsed);
    const RendererBitmap expected = NormalizeSnapshot(reparsedRenderer.takeSnapshot());
    EXPECT_THAT(PixelAt(expected, 4, 6), ElementsAre(255, 0, 0, 255));
    EXPECT_THAT(PixelAt(expected, 12, 6), ElementsAre(0, 128, 0, 255));
    EXPECT_THAT(PixelAt(expected, 20, 6), ElementsAre(0, 0, 255, 255));
    editor::tests::CompareBitmapToBitmap(actual, expected, editCase.label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, SnapshotReportsAndReturnsStraightAlpha) {
  // Backends composite in premultiplied space but publish straight alpha, so a
  // half-covered pixel has to come back carrying its full-strength color. A
  // 50%-opaque `#ff8000` fill pins all three channels to distinct values, which
  // makes both ways of getting the conversion wrong land somewhere different:
  //
  //   correct (straight)          (255, 128, 0, 128)
  //   conversion dropped (premul) (128,  64, 0, 128)
  //   conversion applied twice    (255, 255, 0, 128)
  //
  // Green is the channel that separates all three, so a failure message quoting
  // it says which mistake happened. Alpha is identical under every convention
  // and only proves the fill landed at all.
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="4" height="4" viewBox="0 0 4 4">
        <rect width="4" height="4" fill="#ff8000" fill-opacity="0.5" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);

  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());
  EXPECT_EQ(snapshot.alphaType, AlphaType::Unpremultiplied)
      << "snapshots publish straight alpha; consumers branch on this field";

  // Center of the fill, away from any edge coverage.
  const std::array<uint8_t, 4> pixel = PixelAt(snapshot, 2, 2);
  const int red = pixel[0];
  const int green = pixel[1];
  const int blue = pixel[2];
  const int alpha = pixel[3];

  EXPECT_GE(alpha, 120) << "fill did not land; RGBA=" << red << "," << green << "," << blue << ","
                        << alpha;
  EXPECT_LE(alpha, 136) << "fill did not land; RGBA=" << red << "," << green << "," << blue << ","
                        << alpha;

  // Bands are wide enough to absorb backend rounding and still miss both
  // failure modes by more than 50 units.
  EXPECT_GE(green, 112) << "green below the straight-alpha value: the premultiplied-to-straight "
                           "conversion looks skipped. RGBA="
                        << red << "," << green << "," << blue << "," << alpha;
  EXPECT_LE(green, 144) << "green above the straight-alpha value: the premultiplied-to-straight "
                           "conversion looks applied twice. RGBA="
                        << red << "," << green << "," << blue << "," << alpha;
  EXPECT_GE(red, 240)
      << "red lost its full-strength value, so the snapshot is still premultiplied. "
         "RGBA="
      << red << "," << green << "," << blue << "," << alpha;
  EXPECT_LE(blue, 8) << "blue should stay at the fill's zero. RGBA=" << red << "," << green << ","
                     << blue << "," << alpha;
}

TEST(RendererPublicApiTest, ContextOwnedFontManagerSurvivesRendererLifecycle) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <text x="1" y="7">text</text>
      </svg>
    )svg");
  Registry& registry = document.registry();
  FontManager& contextManager = registry.ctx().emplace<FontManager>(registry);
  FontManager peerManager(registry);

  // No-text variants do not ask the renderer for a font, so seed the same persistent budget before
  // exercising renderer teardown. Text-enabled variants continue to cover renderer-driven loading.
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    ASSERT_TRUE(static_cast<bool>(contextManager.fallbackFont()));
  }

  {
    Renderer renderer;
    renderer.draw(document);
    EXPECT_GT(contextManager.loadedFontBytes(), 0u);
    EXPECT_EQ(contextManager.loadedFontBytes(), peerManager.loadedFontBytes());
    EXPECT_EQ(contextManager.numLoadedFonts(), peerManager.numLoadedFonts());
  }

  EXPECT_GT(peerManager.loadedFontBytes(), 0u);
  EXPECT_EQ(peerManager.numLoadedFonts(), 1u);
}

// An atlas pass draws several independent documents into one frame. Nothing
// about a renderer's draw batching may key on an entity id alone: ids are only
// unique within one document's registry, and freshly parsed documents of the
// same shape hand out the same ids. When that leaks, the second tile inherits
// the first tile's geometry - the whole atlas renders as copies of tile 0. Both
// documents here are solid black fills of the same size, which is exactly the
// case an instanced-fill batch tries to coalesce.
TEST(RendererPublicApiTest, AtlasTilesKeepTheirOwnDocumentsGeometry) {
  SVGDocument leftHalf = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect width="8" height="16" fill="#000000" />
      </svg>
    )svg");
  SVGDocument rightHalf = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect x="8" width="8" height="16" fill="#000000" />
      </svg>
    )svg");

  const std::array<AtlasDocumentPlacement, 2> placements = {{
      {&leftHalf, Vector2i(0, 0)},
      {&rightHalf, Vector2i(16, 0)},
  }};

  Renderer renderer;
  const RendererBitmap atlas =
      NormalizeSnapshot(RenderDocumentsToAtlasBitmap(renderer, placements, Vector2i(32, 16)));
  ASSERT_EQ(atlas.dimensions, Vector2i(32, 16));

  EXPECT_THAT(PixelAt(atlas, 3, 8), IsOpaque()) << "first tile's own left half";
  EXPECT_THAT(PixelAt(atlas, 12, 8), IsTransparent()) << "first tile's own right half";
  EXPECT_THAT(PixelAt(atlas, 19, 8), IsTransparent())
      << "second tile drew the first tile's geometry";
  EXPECT_THAT(PixelAt(atlas, 28, 8), IsOpaque()) << "second tile's own right half";
}

TEST(RendererPublicApiTest, IncrementalStyleInvalidationMatchesFullRender) {
  SVGDocument incrementalDocument = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="12" height="12" viewBox="0 0 12 12">
        <rect id="target" x="2" y="2" width="8" height="8" fill="#ff0000" />
      </svg>
    )svg");

  Renderer incrementalRenderer;
  incrementalRenderer.draw(incrementalDocument);

  auto target = incrementalDocument.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  target->setAttribute("fill", "#0000ff");

  incrementalRenderer.draw(incrementalDocument);
  const RendererBitmap incrementalSnapshot = NormalizeSnapshot(incrementalRenderer.takeSnapshot());
  ASSERT_FALSE(incrementalSnapshot.empty());

  SVGDocument fullDocument = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="12" height="12" viewBox="0 0 12 12">
        <rect id="target" x="2" y="2" width="8" height="8" fill="#0000ff" />
      </svg>
    )svg");

  Renderer fullRenderer;
  fullRenderer.draw(fullDocument);
  const RendererBitmap fullSnapshot = NormalizeSnapshot(fullRenderer.takeSnapshot());
  ASSERT_FALSE(fullSnapshot.empty());

  EXPECT_EQ(incrementalSnapshot.dimensions, fullSnapshot.dimensions);
  EXPECT_EQ(incrementalSnapshot.rowBytes, fullSnapshot.rowBytes);
  EXPECT_EQ(incrementalSnapshot.pixels, fullSnapshot.pixels);
}

TEST(RendererPublicApiTest, TextUsesDocumentTransformForGlyphPlacement) {
  // Variant guard (issue #566): this test asserts that
  // text glyphs land at the viewBox-scaled coordinates. Without text
  // support compiled in (e.g. the `tiny` variant lane), no glyphs render
  // and the assertion is meaningless. Skip rather than fail so the same
  // source runs unmodified in every lane of `bazel test //...`.
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    GTEST_SKIP() << "Text rendering disabled in this variant (" << ActiveRendererBackendName()
                 << "); skipping glyph-placement assertion.";
  }

  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="500" height="500" viewBox="0 0 200 200"
           font-size="64">
        <text x="32" y="100">T</text>
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);

  const RendererBitmap snapshot = renderer.takeSnapshot();
  ASSERT_FALSE(snapshot.empty());
  ASSERT_EQ(snapshot.dimensions, Vector2i(500, 500));

  const auto pixelAt = [&](int x, int y) -> std::array<uint8_t, 4> {
    const size_t index = (static_cast<size_t>(y) * snapshot.rowBytes) + static_cast<size_t>(x) * 4u;
    return {snapshot.pixels[index], snapshot.pixels[index + 1], snapshot.pixels[index + 2],
            snapshot.pixels[index + 3]};
  };

  // The glyph should be placed after the viewBox-to-canvas scale, not at the unscaled SVG-space
  // coordinates near the top-left corner.
  EXPECT_THAT(pixelAt(80, 20), IsTransparent());
  EXPECT_THAT(pixelAt(120, 150), Rgba(_, _, _, Gt(0)));
}

// --- Dirty flag fast path tests ---

TEST(RendererPublicApiTest, DoubleDrawWithoutMutationProducesSameOutput) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10" viewBox="0 0 10 10">
        <rect width="10" height="10" fill="#ff0000" />
        <circle cx="5" cy="5" r="3" fill="#00ff00" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap firstSnapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(firstSnapshot.empty());

  // Second draw without any DOM mutation - exercises the dirty-flag fast path in
  // RenderingContext::instantiateRenderTree().
  renderer.draw(document);
  const RendererBitmap secondSnapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(secondSnapshot.empty());

  EXPECT_EQ(firstSnapshot.dimensions, secondSnapshot.dimensions);
  EXPECT_EQ(firstSnapshot.pixels, secondSnapshot.pixels);
}

RendererBitmap MakePaddedTwoByTwoBitmap() {
  RendererBitmap bitmap;
  bitmap.dimensions = Vector2i(2, 2);
  bitmap.rowBytes = 12;
  bitmap.alphaType = AlphaType::Premultiplied;
  bitmap.pixels = {
      255, 0, 0,   255, 0,   255, 0, 255, 99, 99, 99, 99,
      0,   0, 255, 255, 255, 255, 0, 255, 88, 88, 88, 88,
  };
  return bitmap;
}

TEST(RendererPublicApiTest, DrawBitmapFallbackPacksPaddedRowsBeforeDrawImage) {
  tests::MockRendererInterface renderer;
  const RendererBitmap bitmap = MakePaddedTwoByTwoBitmap();

  ImageResource capturedImage;
  EXPECT_CALL(renderer, drawImage(_, _))
      .WillOnce([&](const ImageResource& image, const ImageParams&) { capturedImage = image; });

  const std::vector<std::uint8_t> expectedData = {
      255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255,
  };

  ImageParams params;
  params.targetRect = Box2d(Vector2d::Zero(), Vector2d(2, 2));
  renderer.drawBitmap(bitmap, params);

  EXPECT_EQ(capturedImage.width, 2);
  EXPECT_EQ(capturedImage.height, 2);
  EXPECT_EQ(capturedImage.data, expectedData);
}

TEST(RendererPublicApiTest, DrawBitmapFallbackKeepsBilinearBlitSampling) {
  tests::MockRendererInterface renderer;
  std::vector<ImageRendering> captured;
  EXPECT_CALL(renderer, drawImage(_, _))
      .Times(3)
      .WillRepeatedly([&](const ImageResource&, const ImageParams& params) {
        captured.push_back(params.imageRendering);
      });

  ImageParams params;
  params.targetRect = Box2d(Vector2d::Zero(), Vector2d(4, 4));
  renderer.drawBitmap(MakePaddedTwoByTwoBitmap(), params);
  params.imageRendering = ImageRendering::CrispEdges;
  renderer.drawBitmap(MakePaddedTwoByTwoBitmap(), params);
  params.imageRendering = ImageRendering::HighQuality;
  renderer.drawBitmap(MakePaddedTwoByTwoBitmap(), params);

  EXPECT_THAT(captured, testing::ElementsAre(ImageRendering::Smooth, ImageRendering::CrispEdges,
                                             ImageRendering::HighQuality));
}

TEST(RendererPublicApiTest, BitmapBlitImageParamsResolvesOnlyUnpixelatedAuto) {
  ImageParams autoParams;
  ImageParams pixelatedAuto;
  pixelatedAuto.imageRenderingPixelated = true;
  ImageParams explicitQuality;
  explicitQuality.imageRendering = ImageRendering::OptimizeQuality;

  EXPECT_THAT(BitmapBlitImageParams(autoParams).imageRendering, ImageRendering::Smooth);
  EXPECT_THAT(BitmapBlitImageParams(pixelatedAuto),
              testing::AllOf(testing::Field(&ImageParams::imageRendering, ImageRendering::Auto),
                             testing::Field(&ImageParams::imageRenderingPixelated, true)));
  EXPECT_THAT(BitmapBlitImageParams(explicitQuality).imageRendering,
              ImageRendering::OptimizeQuality);
}

/// Draws the 2x2 bitmap upscaled to 16x16 through `RendererTinySkia::drawBitmap`.
RendererBitmap DrawScaledTinySkiaBitmap(ImageRendering imageRendering) {
  RendererTinySkia renderer;
  renderer.beginFrame(RenderViewport{.size = Vector2d(16.0, 16.0), .devicePixelRatio = 1.0});
  ImageParams params;
  params.targetRect = Box2d(Vector2d::Zero(), Vector2d(16, 16));
  params.imageRendering = imageRendering;
  renderer.drawBitmap(MakePaddedTwoByTwoBitmap(), params);
  renderer.endFrame();
  return NormalizeSnapshot(renderer.takeSnapshot());
}

TEST(RendererPublicApiTest, TinySkiaDrawBitmapBlitsAutoBilinearly) {
  const RendererBitmap autoBlit = DrawScaledTinySkiaBitmap(ImageRendering::Auto);
  editor::tests::CompareBitmapToBitmap(autoBlit, DrawScaledTinySkiaBitmap(ImageRendering::Smooth),
                                       "draw_bitmap_auto_is_smooth",
                                       editor::tests::PixelmatchIdentityParams());

  // The cubic kernel draws this upscale differently, so the identity above is not vacuous.
  int cubicDifferences = -1;
  testing::TestPartResultArray failures;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &failures);
    editor::tests::CompareBitmapToBitmap(
        autoBlit, DrawScaledTinySkiaBitmap(ImageRendering::HighQuality),
        "draw_bitmap_auto_is_not_cubic", editor::tests::PixelmatchIdentityParams(),
        &cubicDifferences);
  }
  EXPECT_THAT(cubicDifferences, Gt(0));
}

// A frame whose target the surface budget refused has an empty surface. Drawing a bitmap into it,
// scaled or not, does nothing and leaves the frame empty instead of reading a clip rectangle the
// empty surface cannot have.
TEST(RendererPublicApiTest, TinySkiaDrawBitmapIntoARefusedFrameTargetDrawsNothing) {
  RendererTinySkia renderer;
  renderer.replaceSurfaceBudgetLimitsForTesting(
      {.bytes = 16u * 16u * 4u / 2u, .surfaces = RendererSurfaceBudget::kMaximumSurfaces});
  renderer.beginFrame(RenderViewport{.size = Vector2d(16.0, 16.0), .devicePixelRatio = 1.0});
  ASSERT_TRUE(renderer.resourceStats().surfaceBudgetRejected)
      << "the frame target must be refused for this case to mean anything";
  ImageParams params;
  params.targetRect = Box2d(Vector2d::Zero(), Vector2d(2, 2));
  renderer.drawBitmap(MakePaddedTwoByTwoBitmap(), params);
  params.targetRect = Box2d(Vector2d::Zero(), Vector2d(16, 16));
  renderer.drawBitmap(MakePaddedTwoByTwoBitmap(), params);
  renderer.endFrame();
  EXPECT_TRUE(renderer.takeSnapshot().empty());
}

// The software renderer's frame is empty when the surface budget refuses its target. Paths and
// rectangles drawn into it return before rasterizing. An image drawn at its own size reaches the
// rasterizer's pixmap draw and its rectangle fill, which must return without building a clip from
// the empty size, and a scaled image takes the transformed fill.
TEST(RendererPublicApiTest, TinySkiaDrawsIntoARefusedFrameTargetDrawNothing) {
  RendererTinySkia renderer;
  renderer.replaceSurfaceBudgetLimitsForTesting(
      {.bytes = 16u * 16u * 4u / 2u, .surfaces = RendererSurfaceBudget::kMaximumSurfaces});
  renderer.beginFrame(RenderViewport{.size = Vector2d(16.0, 16.0), .devicePixelRatio = 1.0});
  ASSERT_TRUE(renderer.resourceStats().surfaceBudgetRejected)
      << "the frame target must be refused for this case to mean anything";

  const Path shape =
      PathBuilder().moveTo({2.0, 2.0}).lineTo({12.0, 3.0}).lineTo({10.0, 12.0}).closePath().build();
  PaintParams fill;
  fill.fill = PaintServer::Solid{css::Color(css::RGBA(255, 0, 0, 255))};
  fill.stroke = PaintServer::None{};
  renderer.setPaint(fill);
  renderer.drawPath(PathShape{.path = &shape}, StrokeParams{});
  renderer.drawRect(Box2d::FromXYWH(1.0, 1.0, 8.0, 8.0), StrokeParams{});

  SetStrokePaint(renderer);
  renderer.drawPath(PathShape{.path = &shape}, StrokeParams{.strokeWidth = 3.0});
  renderer.drawPath(PathShape{.path = &shape}, StrokeParams{.strokeWidth = 0.5});

  const ImageResource image{
      {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255}, 2, 2};
  ImageParams params;
  params.targetRect = Box2d::FromXYWH(0.0, 0.0, 2.0, 2.0);
  renderer.drawImage(image, params);
  params.targetRect = Box2d::FromXYWH(0.0, 0.0, 16.0, 16.0);
  renderer.drawImage(image, params);
  renderer.endFrame();
  EXPECT_TRUE(renderer.takeSnapshot().empty());
}

TEST(RendererPublicApiTest, RendererInterfaceDefaultMethodsRejectUnsupportedTexturePaths) {
  DefaultMethodRenderer renderer;
  DefaultTextureSnapshot texture;

  EXPECT_EQ(texture.backend(), RendererTextureSnapshotBackend::Unknown);
  EXPECT_FALSE(renderer.drawTextureSnapshot(texture, Box2d::FromXYWH(0.0, 0.0, 3.0, 5.0),
                                            /*opacity=*/0.5,
                                            /*pixelated=*/true));
  EXPECT_EQ(renderer.takeTextureSnapshot(), nullptr);
  EXPECT_TRUE(renderer.takePremultipliedSnapshot().empty());
  EXPECT_FALSE(renderer.requiresTextureSnapshotPresentation());
  EXPECT_EQ(renderer.createOffscreenInstance(), nullptr);
}

TEST(RendererPublicApiTest, TakePremultipliedSnapshotPreservesPremultipliedPixels) {
  Renderer renderer;
  renderer.beginFrame(RenderViewport{
      .size = Vector2d(8.0, 8.0),
      .devicePixelRatio = 1.0,
  });

  PaintParams paint;
  paint.opacity = 1.0;
  paint.fillOpacity = 1.0;
  paint.fill = PaintServer::Solid(css::Color(css::RGBA(200, 40, 40, 153)));
  renderer.setPaint(paint);
  renderer.drawRect(Box2d::FromXYWH(0.0, 0.0, 8.0, 8.0), StrokeParams{});
  renderer.endFrame();

  const RendererBitmap premul = renderer.takePremultipliedSnapshot();
  ASSERT_FALSE(premul.empty());
  EXPECT_EQ(premul.dimensions, Vector2i(8, 8));
  if (!renderer.supportsTextureSnapshotCompositing()) {
    EXPECT_EQ(premul.alphaType, AlphaType::Premultiplied);
    // For straight RGBA(200, 40, 40, 153): premultiplied channels are round(c * 153 / 255) =
    // (120, 24, 24, 153), which must not suffer an unpremultiply/repremultiply round-trip.
    EXPECT_THAT(PixelAt(premul, 0, 0), test::RgbaEq(120, 24, 24, 153));
  } else {
    EXPECT_EQ(premul.alphaType, AlphaType::Unpremultiplied);
    const RendererBitmap straight = renderer.takeSnapshot();
    editor::tests::CompareBitmapToBitmap(premul, straight,
                                         "take-premultiplied-snapshot-gpu-fallback",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, DrawBitmapAppliesImageParamsOpacity) {
  RendererBitmap source;
  source.dimensions = Vector2i(8, 8);
  source.rowBytes = 8u * 4u;
  source.alphaType = AlphaType::Unpremultiplied;
  source.pixels.resize(8u * 8u * 4u);
  for (std::size_t i = 0; i < source.pixels.size(); i += 4u) {
    source.pixels[i] = 200;
    source.pixels[i + 1u] = 100;
    source.pixels[i + 2u] = 0;
    source.pixels[i + 3u] = 255;
  }

  Renderer renderer;
  renderer.beginFrame(RenderViewport{
      .size = Vector2d(8.0, 8.0),
      .devicePixelRatio = 1.0,
  });

  PaintParams bgPaint;
  bgPaint.opacity = 1.0;
  bgPaint.fillOpacity = 1.0;
  bgPaint.fill = PaintServer::Solid(css::Color(css::RGBA(240, 240, 240, 255)));
  renderer.setPaint(bgPaint);
  renderer.drawRect(Box2d::FromXYWH(0.0, 0.0, 8.0, 8.0), StrokeParams{});

  renderer.setPaint(PaintParams{});
  ImageParams params;
  params.targetRect = Box2d::FromXYWH(0.0, 0.0, 8.0, 8.0);
  params.opacity = 0.5;
  renderer.drawBitmap(source, params);
  renderer.endFrame();

  const RendererBitmap actual = renderer.takeSnapshot();
  ASSERT_FALSE(actual.empty());
  EXPECT_THAT(PixelAt(actual, 4, 4), test::RgbaEq(220, 170, 120, 255));
}

TEST(RendererPublicApiTest, FacadeForwardsFrameStateAndPrimitiveCalls) {
  Renderer renderer;
  renderer.beginFrame(RenderViewport{
      .size = Vector2d(16.0, 16.0),
      .devicePixelRatio = 1.0,
  });

  renderer.setTransform(Transform2d::Translate(Vector2d(1.0, 2.0)));
  renderer.pushTransform(Transform2d::Scale(Vector2d(1.5, 1.5)));

  ResolvedClip clip;
  clip.clipRect = Box2d::FromXYWH(0.0, 0.0, 12.0, 12.0);
  renderer.pushClip(clip);
  renderer.popClip();

  renderer.pushIsolatedLayer(/*opacity=*/0.75, MixBlendMode::Normal);
  renderer.popIsolatedLayer();

  components::FilterGraph filterGraph;
  renderer.pushFilterLayer(filterGraph, Box2d::FromXYWH(0.0, 0.0, 16.0, 16.0));
  renderer.popFilterLayer();

  renderer.pushMask(Box2d::FromXYWH(0.0, 0.0, 16.0, 16.0));
  renderer.transitionMaskToContent();
  renderer.popMask();

  EXPECT_TRUE(renderer.beginPatternTile(Box2d::FromXYWH(0.0, 0.0, 4.0, 4.0), Transform2d()));
  renderer.endPatternTile(/*forStroke=*/false, std::nullopt);

  PaintParams paint;
  renderer.setPaint(paint);

  PathBuilder builder;
  builder.moveTo(Vector2d(1.0, 1.0));
  builder.lineTo(Vector2d(8.0, 1.0));
  builder.lineTo(Vector2d(8.0, 8.0));
  builder.closePath();
  const Path path = builder.build();
  renderer.drawPath(PathShape{.path = &path}, StrokeParams{});
  renderer.drawRect(Box2d::FromXYWH(2.0, 2.0, 4.0, 5.0), StrokeParams{});
  renderer.drawEllipse(Box2d::FromXYWH(6.0, 2.0, 5.0, 4.0), StrokeParams{});

  ImageResource image{
      .data = {255, 0, 0, 255},
      .width = 1,
      .height = 1,
  };
  ImageParams imageParams;
  imageParams.targetRect = Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0);
  renderer.drawImage(image, imageParams);

  RendererBitmap bitmap;
  bitmap.dimensions = Vector2i(1, 1);
  bitmap.rowBytes = 4;
  bitmap.alphaType = AlphaType::Premultiplied;
  bitmap.pixels = {0, 255, 0, 255};
  renderer.drawBitmap(bitmap, imageParams);

  renderer.popTransform();
  renderer.endFrame();

  EXPECT_GE(renderer.width(), 0);
  EXPECT_GE(renderer.height(), 0);
}

struct DefaultConvolveDivisorCase {
  const char* name;
  const char* kernel;
  const char* divisorAttribute;
  const char* preserveAlpha;
  const char* referencePaint;
};

void PrintTo(const DefaultConvolveDivisorCase& value, std::ostream* output) {
  *output << value.name << ": kernel=" << value.kernel << ", divisor=" << value.divisorAttribute
          << ", preserveAlpha=" << value.preserveAlpha;
}

class DefaultConvolveDivisorTest : public testing::TestWithParam<DefaultConvolveDivisorCase> {};

template <typename RendererT>
void ExpectSpecifiedConvolveNormalization(const DefaultConvolveDivisorCase& params,
                                          std::string_view sourceFill = "red") {
  const std::string source =
      std::string(
          "<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4'>"
          "<filter id='f' filterUnits='userSpaceOnUse' x='0' y='0' width='4' height='4' "
          "color-interpolation-filters='sRGB'><feConvolveMatrix order='1' kernelMatrix='") +
      params.kernel + "' " + params.divisorAttribute + " preserveAlpha='" + params.preserveAlpha +
      "'/></filter><rect width='4' height='4' fill='" + std::string(sourceFill) +
      "' filter='url(#f)'/></svg>";
  SVGDocument document = ParseDocument(source);
  SVGDocument reference =
      ParseDocument(std::string("<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4'>"
                                "<rect width='4' height='4' ") +
                    params.referencePaint + "/></svg>");
  RendererT actual;
  actual.draw(document);
  RendererT expected;
  expected.draw(reference);
  editor::tests::CompareBitmapToBitmap(NormalizeSnapshot(actual.takeSnapshot()),
                                       NormalizeSnapshot(expected.takeSnapshot()), params.name,
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(DefaultConvolveDivisorTest, MatchesSpecifiedNormalization) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  ExpectSpecifiedConvolveNormalization<Renderer>(GetParam());
}

class CpuSubnormalConvolveDivisorTest : public testing::TestWithParam<DefaultConvolveDivisorCase> {
};

TEST_P(CpuSubnormalConvolveDivisorTest, MatchesSpecifiedNormalization) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  ExpectSpecifiedConvolveNormalization<RendererTinySkia>(GetParam(), "#408000");
}

INSTANTIATE_TEST_SUITE_P(
    FilterCpuSubnormalDivisor, CpuSubnormalConvolveDivisorTest,
    testing::Values(
        DefaultConvolveDivisorCase{"PositiveOmitted", "1e-310", "", "false", "fill='#408000'"},
        DefaultConvolveDivisorCase{"NegativeOmitted", "-1e-310", "", "false", "fill='#408000'"},
        DefaultConvolveDivisorCase{"PositiveExplicit", "1e-310", "divisor='1e-310'", "false",
                                   "fill='#408000'"},
        DefaultConvolveDivisorCase{"NegativeExplicit", "-1e-310", "divisor='-1e-310'", "false",
                                   "fill='#408000'"}),
    [](const testing::TestParamInfo<DefaultConvolveDivisorCase>& info) { return info.param.name; });

INSTANTIATE_TEST_SUITE_P(
    FilterDefaultDivisor, DefaultConvolveDivisorTest,
    testing::Values(
        DefaultConvolveDivisorCase{"SmallPositiveOmitted", "5e-11", "", "false", "fill='red'"},
        DefaultConvolveDivisorCase{"SmallNegativeOmitted", "-5e-11", "", "false", "fill='red'"},
        DefaultConvolveDivisorCase{"SmallPositiveExplicit", "5e-11", "divisor='5e-11'", "false",
                                   "fill='red'"},
        DefaultConvolveDivisorCase{"SmallNegativeExplicit", "-5e-11", "divisor='-5e-11'", "false",
                                   "fill='red'"},
        DefaultConvolveDivisorCase{"ZeroSumOmitted", "0", "", "true", "fill='black'"},
        DefaultConvolveDivisorCase{"ZeroSumExplicitOne", "0", "divisor='1'", "true",
                                   "fill='black'"}),
    [](const testing::TestParamInfo<DefaultConvolveDivisorCase>& info) { return info.param.name; });

TEST(ConvolveKernelSumTest, PreservesRealResidualsAfterLargeCancellation) {
  using components::filter_primitive::ConvolveKernelSum;
  const std::array positive = {1e16, 5e-11, -1e16};
  const std::array negative = {-1e16, -5e-11, 1e16};
  const std::array subnormalPositive = {1e16, 1e-310, -1e16};
  const std::array subnormalNegative = {-1e16, -1e-310, 1e16};
  const std::array exactZero = {0.1, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1, -0.8};
  EXPECT_THAT(ConvolveKernelSum(positive), testing::Eq(5e-11));
  EXPECT_THAT(ConvolveKernelSum(negative), testing::Eq(-5e-11));
  EXPECT_THAT(ConvolveKernelSum(subnormalPositive), testing::Eq(1e-310));
  EXPECT_THAT(ConvolveKernelSum(subnormalNegative), testing::Eq(-1e-310));
  EXPECT_THAT(ConvolveKernelSum(exactZero), testing::Eq(0.0));
}

TEST(ConvolveKernelSumTest, DecimalFallbackPreservesRealResidualsAndBoundaries) {
  using components::kMaximumFilterKernelValues;
  using components::filter_primitive::ConvolveKernelDefaultDivisor;
  using components::filter_primitive::ConvolveKernelHasDecimalZeroSum;
  std::array decimalZero = {-0.3, 0.1, 0.2};
  do {
    EXPECT_THAT(ConvolveKernelDefaultDivisor(decimalZero), testing::Eq(1.0));
  } while (std::next_permutation(decimalZero.begin(), decimalZero.end()));

  const std::array nearZero = {0.1, 0.2, std::nextafter(-0.3, -1.0)};
  EXPECT_THAT(ConvolveKernelHasDecimalZeroSum(nearZero), testing::IsFalse());
  EXPECT_THAT(ConvolveKernelDefaultDivisor(nearZero),
              testing::Eq(components::filter_primitive::ConvolveKernelSum(nearZero)));
  for (const double residual :
       {5e-11, -5e-11, 1e-310, -1e-310, std::numeric_limits<double>::denorm_min()}) {
    SCOPED_TRACE(residual);
    const std::array lone = {residual};
    const std::array cancelledPair = {1e16, residual, -1e16};
    const std::array cancelledTriple = {1e16, 1e16, residual, -2e16};
    EXPECT_THAT(ConvolveKernelDefaultDivisor(lone), testing::Eq(residual));
    EXPECT_THAT(ConvolveKernelDefaultDivisor(cancelledPair), testing::Eq(residual));
    EXPECT_THAT(ConvolveKernelDefaultDivisor(cancelledTriple), testing::Eq(residual));
  }
  for (const std::array<double, 3>& zero :
       {std::array{1e-310, 2e-310, -3e-310}, std::array{1.0, 2.0, -3.0},
        std::array{1e300, 2e300, -3e300}}) {
    EXPECT_THAT(ConvolveKernelHasDecimalZeroSum(zero), testing::IsTrue());
  }
  const double largest = std::numeric_limits<double>::max();
  const std::array extremeZero = {largest, -largest};
  EXPECT_THAT(ConvolveKernelHasDecimalZeroSum(extremeZero), testing::IsTrue());
  const std::array nonfinite = {std::numeric_limits<double>::infinity()};
  EXPECT_THAT(ConvolveKernelHasDecimalZeroSum(nonfinite), testing::IsFalse());

  std::vector<double> maximum(kMaximumFilterKernelValues);
  for (std::size_t index = 0; index + 2 < maximum.size(); index += 3) {
    maximum[index] = 0.1;
    maximum[index + 1] = 0.2;
    maximum[index + 2] = -0.3;
  }
  EXPECT_THAT(ConvolveKernelDefaultDivisor(maximum), testing::Eq(1.0));
  maximum.push_back(0.0);
  EXPECT_THAT(ConvolveKernelHasDecimalZeroSum(maximum), testing::IsFalse());
}

TEST(RendererPublicApiTest, ReorderedZeroSumConvolveUsesFallbackDivisor) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  const auto makeSource = [](std::string_view divisorAttribute) {
    return std::string(
               "<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4'>"
               "<filter id='f' filterUnits='userSpaceOnUse' x='0' y='0' width='4' height='4' "
               "color-interpolation-filters='sRGB'><feConvolveMatrix order='3' "
               "kernelMatrix='0.1 0.1 0.1 0.1 0.1 0.1 0.1 0.1 -0.8' "
               "edgeMode='duplicate' bias='0' preserveAlpha='false' ") +
           std::string(divisorAttribute) +
           "/></filter><rect width='4' height='4' fill='#408000' filter='url(#f)'/></svg>";
  };
  SVGDocument document = ParseDocument(makeSource(""));
  SVGDocument reference = ParseDocument(makeSource("divisor='1'"));
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(actual.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "reordered_zero_sum_default_divisor", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, DecimalZeroSumConvolveUsesFallbackDivisor) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  const auto makeSource = [](std::string_view divisorAttribute) {
    return std::string(
               "<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4'>"
               "<filter id='f' filterUnits='userSpaceOnUse' x='0' y='0' width='4' height='4' "
               "color-interpolation-filters='sRGB'><feConvolveMatrix order='3 1' "
               "kernelMatrix='0.1 0.2 -0.3' "
               "edgeMode='duplicate' bias='0' preserveAlpha='false' ") +
           std::string(divisorAttribute) +
           "/></filter><rect width='4' height='4' fill='#408000' filter='url(#f)'/></svg>";
  };
  SVGDocument document = ParseDocument(makeSource(""));
  SVGDocument reference = ParseDocument(makeSource("divisor='1'"));
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  editor::tests::CompareBitmapToBitmap(
      NormalizeSnapshot(actual.takeSnapshot()), NormalizeSnapshot(expected.takeSnapshot()),
      "decimal_zero_sum_default_divisor", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, FilterSingleOperandInlineAmountTailPreservesPriorFilter) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
        <rect x="2" y="1" width="4" height="2" fill="red"
          style="filter: opacity(0); filter: brightness(1 2)"/>
      </svg>)svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  EXPECT_THAT(actual.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(actual, 0, 0), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual, 3, 2), test::Rgba(0, 0, 255, 255));

  SVGDocument expectedDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
      </svg>)svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  EXPECT_THAT(expected.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(expected, 3, 2), test::Rgba(0, 0, 255, 255));
  editor::tests::CompareBitmapToBitmap(
      actual, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, FilterSingleOperandInvalidStyleHuePreservesPresentationFilter) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
        <rect x="2" y="1" width="4" height="2" fill="red" filter="opacity(0)"
          style="filter: hue-rotate(90deg 180deg)"/>
      </svg>)svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  EXPECT_THAT(actual.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(actual, 0, 0), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual, 3, 2), test::Rgba(0, 0, 255, 255));

  SVGDocument expectedDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
      </svg>)svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  EXPECT_THAT(expected.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(expected, 3, 2), test::Rgba(0, 0, 255, 255));
  editor::tests::CompareBitmapToBitmap(
      actual, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, FilterSingleOperandStylesheetTailRejectsWholeFilterChain) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
        <style>#tile { filter: opacity(0); filter: brightness(1) opacity(50% bogus); }</style>
        <rect id="tile" x="2" y="1" width="4" height="2" fill="red"/>
      </svg>)svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  EXPECT_THAT(actual.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(actual, 0, 0), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual, 3, 2), test::Rgba(0, 0, 255, 255));

  SVGDocument expectedDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
      </svg>)svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  EXPECT_THAT(expected.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(expected, 3, 2), test::Rgba(0, 0, 255, 255));
  editor::tests::CompareBitmapToBitmap(
      actual, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, FilterSingleOperandValidOmittedValuesReplacePriorFilter) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
        <rect x="2" y="1" width="4" height="2" fill="red"
          style="filter: opacity(0);
                 filter: brightness() contrast() opacity() saturate() hue-rotate()"/>
      </svg>)svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  EXPECT_THAT(actual.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(actual, 0, 0), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual, 3, 2), test::Rgba(255, 0, 0, 255));

  SVGDocument expectedDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
        <rect x="2" y="1" width="4" height="2" fill="red"/>
      </svg>)svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  EXPECT_THAT(expected.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(expected, 3, 2), test::Rgba(255, 0, 0, 255));
  editor::tests::CompareBitmapToBitmap(
      actual, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, FilterSingleOperandValidSingleValuesReplacePriorFilter) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in " << ActiveRendererBackendName();
  }
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
        <rect x="2" y="1" width="4" height="2" fill="red"
          style="filter: opacity(0);
                 filter: brightness( /* legal */ 1 ) contrast(100%) grayscale(0) invert(0%)
                         opacity(100%) saturate(1) sepia(0) hue-rotate( 0deg )"/>
      </svg>)svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(actual.empty(), testing::IsFalse());
  EXPECT_THAT(actual.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(actual, 0, 0), test::Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(actual, 3, 2), test::Rgba(255, 0, 0, 255));

  SVGDocument expectedDocument = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="4">
        <rect width="8" height="4" fill="blue"/>
        <rect x="2" y="1" width="4" height="2" fill="red"/>
      </svg>)svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_THAT(expected.empty(), testing::IsFalse());
  EXPECT_THAT(expected.dimensions, testing::Eq(Vector2i(8, 4)));
  EXPECT_THAT(PixelAt(expected, 3, 2), test::Rgba(255, 0, 0, 255));
  editor::tests::CompareBitmapToBitmap(
      actual, expected, ::testing::UnitTest::GetInstance()->current_test_info()->name(),
      editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RejectedFilterSuppressesItsSubtreeAndRestoresParent) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filter rendering disabled in this variant (" << ActiveRendererBackendName()
                 << ")";
  }

  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  renderer->beginFrame(RenderViewport{.size = Vector2d(16.0, 8.0), .devicePixelRatio = 1.0});
  renderer->setTransform(Transform2d());

  components::FilterGraph rejectedGraph;
  rejectedGraph.nodes.resize(components::kMaximumFilterGraphNodes + 1);
  renderer->pushFilterLayer(rejectedGraph, Box2d::FromXYWH(0.0, 0.0, 16.0, 8.0));

  PaintParams green;
  green.fill = PaintServer::Solid{css::Color(css::RGBA(0, 255, 0, 255))};
  renderer->setPaint(green);
  renderer->drawRect(Box2d::FromXYWH(0.0, 0.0, 16.0, 8.0), StrokeParams{});
  renderer->popFilterLayer();

  PaintParams blue;
  blue.fill = PaintServer::Solid{css::Color(css::RGBA(0, 0, 255, 255))};
  renderer->setPaint(blue);
  renderer->drawRect(Box2d::FromXYWH(8.0, 0.0, 8.0, 8.0), StrokeParams{});
  renderer->endFrame();

  const RendererBitmap snapshot = NormalizeSnapshot(renderer->takeSnapshot());
  ASSERT_FALSE(snapshot.empty());
  EXPECT_THAT(PixelAt(snapshot, 2, 4), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 12, 4), IsBlueish());
}

TEST(RendererPublicApiTest, FacadeRejectsNonFiniteAndOutOfRangeFrameDimensionsBeforeCasting) {
  Renderer renderer;
  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

  for (const RenderViewport viewport : {
           RenderViewport{.size = Vector2d(kInfinity, 16.0), .devicePixelRatio = 1.0},
           RenderViewport{.size = Vector2d(kNaN, 16.0), .devicePixelRatio = 1.0},
           RenderViewport{.size = Vector2d(1.0e300, 16.0), .devicePixelRatio = 1.0},
           RenderViewport{.size = Vector2d(16.0, 16.0), .devicePixelRatio = kInfinity},
       }) {
    renderer.beginFrame(viewport);
    renderer.endFrame();
    EXPECT_EQ(renderer.width(), 0);
    EXPECT_EQ(renderer.height(), 0);
  }
}

TEST(RendererPublicApiTest, PatternTileRejectsUnsafeDimensionsWithoutChangingFrameState) {
  Renderer renderer;
  renderer.beginFrame(RenderViewport{
      .size = Vector2d(16.0, 16.0),
      .devicePixelRatio = 1.0,
  });
  renderer.setTransform(Transform2d());

  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(renderer.beginPatternTile(Box2d::FromXYWH(0.0, 0.0, 0.0, 4.0), Transform2d()));
  EXPECT_FALSE(renderer.beginPatternTile(Box2d::FromXYWH(0.0, 0.0, -1.0, 4.0), Transform2d()));
  EXPECT_FALSE(renderer.beginPatternTile(Box2d::FromXYWH(0.0, 0.0, kInfinity, 4.0), Transform2d()));
  EXPECT_FALSE(renderer.beginPatternTile(Box2d::FromXYWH(0.0, 0.0, kNaN, 4.0), Transform2d()));
  EXPECT_FALSE(renderer.beginPatternTile(Box2d::FromXYWH(0.0, 0.0, 3000.0, 4.0), Transform2d()));
  EXPECT_FALSE(
      renderer.beginPatternTile(Box2d::FromXYWH(0.0, 0.0, 4.0, 4.0), Transform2d::Scale(0.0, 1.0)));
  Transform2d nonFiniteTransform;
  nonFiniteTransform.data[0] = kInfinity;
  EXPECT_FALSE(renderer.beginPatternTile(Box2d::FromXYWH(0.0, 0.0, 4.0, 4.0), nonFiniteTransform));

  renderer.setPaint(PaintParams{});
  renderer.drawRect(Box2d::FromXYWH(0.0, 0.0, 2.0, 2.0), StrokeParams{});
  renderer.endFrame();
  EXPECT_EQ(renderer.width(), 16);
  EXPECT_EQ(renderer.height(), 16);
}

TEST(RendererPublicApiTest, DrawBitmapDefaultSkipsEmptyAndInvalidRowData) {
  DefaultMethodRenderer renderer;
  ImageParams params;
  params.targetRect = Box2d(Vector2d::Zero(), Vector2d(2, 2));

  renderer.drawBitmap(RendererBitmap(), params);
  EXPECT_EQ(renderer.drawImageCount, 0);

  RendererBitmap invalidRows;
  invalidRows.dimensions = Vector2i(2, 2);
  invalidRows.rowBytes = 4;
  invalidRows.alphaType = AlphaType::Unpremultiplied;
  invalidRows.pixels.resize(8);
  renderer.drawBitmap(invalidRows, params);
  EXPECT_EQ(renderer.drawImageCount, 0);
}

TEST(RendererPublicApiTest, GlyphCapDefaultsReportNoTextSupport) {
  DefaultMethodRenderer renderer;
  renderer.setMaximumGlyphs(7);
  EXPECT_EQ(renderer.maximumGlyphs(), 0u);
}

TEST(RendererPublicApiTest, ResolvedClipCopyAssignmentCopiesClipState) {
  ResolvedClip clip;
  EXPECT_TRUE(clip.empty());

  ResolvedClip source;
  source.clipRect = Box2d::FromXYWH(1.0, 2.0, 3.0, 4.0);

  clip = source;
  EXPECT_FALSE(clip.empty());
  ASSERT_TRUE(clip.clipRect.has_value());
  EXPECT_EQ(*clip.clipRect, Box2d::FromXYWH(1.0, 2.0, 3.0, 4.0));

  AssignClipToSelf(clip);
  ASSERT_TRUE(clip.clipRect.has_value());
  EXPECT_EQ(*clip.clipRect, Box2d::FromXYWH(1.0, 2.0, 3.0, 4.0));
}

TEST(RendererPublicApiTest, DrawBitmapHonorsPaddedRows) {
  Renderer renderer;
  RenderViewport viewport;
  viewport.size = Vector2d(2, 2);
  viewport.devicePixelRatio = 1.0;
  renderer.beginFrame(viewport);

  ImageParams params{.targetRect = Box2d(Vector2d::Zero(), Vector2d(2, 2)),
                     .imageRenderingPixelated = true};
  renderer.drawBitmap(MakePaddedTwoByTwoBitmap(), params);
  renderer.endFrame();

  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());
  ASSERT_EQ(snapshot.dimensions, Vector2i(2, 2));
  EXPECT_THAT(PixelAt(snapshot, 0, 0), Rgba(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(snapshot, 1, 0), Rgba(0, 255, 0, 255));
  EXPECT_THAT(PixelAt(snapshot, 0, 1), Rgba(0, 0, 255, 255));
  EXPECT_THAT(PixelAt(snapshot, 1, 1), Rgba(255, 255, 0, 255));
}

TEST(RendererPublicApiTest, PixelatedAndCrispEdgesUseDistinctNonIntegerScaling) {
  const ImageResource image{
      {
          255,
          0,
          0,
          255,
          0,
          0,
          255,
          255,
          255,
          0,
          0,
          255,
          0,
          0,
          255,
          255,
      },
      2,
      2,
  };

  const auto render = [&](ImageRendering imageRendering) {
    Renderer renderer;
    renderer.beginFrame(RenderViewport{.size = Vector2d(5, 5), .devicePixelRatio = 1.0});
    ImageParams params;
    params.targetRect = Box2d::FromXYWH(0.0, 0.0, 5.0, 5.0);
    params.imageRendering = imageRendering;
    renderer.drawImage(image, params);
    renderer.endFrame();
    return NormalizeSnapshot(renderer.takeSnapshot());
  };

  EXPECT_THAT(PixelAt(render(ImageRendering::Pixelated), 2, 2),
              Rgba(::testing::Gt(0), 0, ::testing::Gt(0), 255));
  EXPECT_THAT(PixelAt(render(ImageRendering::CrispEdges), 2, 2),
              ::testing::AnyOf(Rgba(255, 0, 0, 255), Rgba(0, 0, 255, 255)));
}

TEST(RendererPublicApiTest, LegacyOptimizeSpeedMatchesCrispEdgesSampling) {
  const ImageResource image{
      {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255}, 2, 2};
  const auto render = [&](ImageRendering imageRendering) {
    std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
    renderer->beginFrame(RenderViewport{.size = Vector2d(5, 5), .devicePixelRatio = 1.0});
    ImageParams params;
    params.targetRect = Box2d::FromXYWH(0.0, 0.0, 5.0, 5.0);
    params.imageRendering = imageRendering;
    renderer->drawImage(image, params);
    renderer->endFrame();
    return NormalizeSnapshot(renderer->takeSnapshot());
  };

  const RendererBitmap crispEdges = render(ImageRendering::CrispEdges);
  const RendererBitmap optimizeSpeed = render(ImageRendering::OptimizeSpeed);
  EXPECT_THAT(PixelAt(crispEdges, 0, 0), test::Rgba(255, 0, 0, 255));
  EXPECT_THAT(PixelAt(crispEdges, 4, 4), test::Rgba(255, 255, 0, 255));
  editor::tests::CompareBitmapToBitmap(optimizeSpeed, crispEdges,
                                       "legacy-optimize-speed-crisp-edges",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, PixelatedInterpolatesPremultipliedColors) {
  const ImageResource image{{255, 0, 0, 255, 0, 0, 255, 0}, 2, 1};
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(RendererBackend::TinySkia);
  renderer->beginFrame(RenderViewport{.size = Vector2d(5, 1), .devicePixelRatio = 1.0});

  ImageParams params;
  params.targetRect = Box2d::FromXYWH(0.0, 0.0, 5.0, 1.0);
  params.imageRendering = ImageRendering::Pixelated;
  renderer->drawImage(image, params);
  renderer->endFrame();

  EXPECT_THAT(PixelAt(NormalizeSnapshot(renderer->takeSnapshot()), 2, 0),
              Rgba(255, 0, 0, ::testing::AllOf(::testing::Ge(120), ::testing::Le(136))));
}

TEST(RendererPublicApiTest, PixelatedLargeLogicalIntermediateUsesBoundedSampler) {
  constexpr int kSourceWidth = 8193;
  ImageResource image;
  image.width = kSourceWidth;
  image.height = 1;
  image.data.resize(static_cast<std::size_t>(kSourceWidth) * 4u);
  for (int x = 0; x < kSourceWidth; ++x) {
    const std::size_t offset = static_cast<std::size_t>(x) * 4u;
    image.data[offset + 0] = x < 4096 ? 255 : 0;
    image.data[offset + 1] = 0;
    image.data[offset + 2] = x < 4096 ? 0 : 255;
    image.data[offset + 3] = 255;
  }

  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(RendererBackend::TinySkia);
  renderer->beginFrame(RenderViewport{.size = Vector2d(5, 1), .devicePixelRatio = 1.0});
  ImageParams params;
  params.targetRect = Box2d::FromXYWH(-10237.5, 0.0, kSourceWidth * 2.5, 1.0);
  params.imageRendering = ImageRendering::Pixelated;
  renderer->drawImage(image, params);
  renderer->endFrame();

  EXPECT_THAT(PixelAt(NormalizeSnapshot(renderer->takeSnapshot()), 2, 0),
              Rgba(::testing::Gt(0), 0, ::testing::Gt(0), 255));
}

TEST(RendererPublicApiTest, ActiveRendererRejectsShortAndTrailingImagePayloads) {
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  renderer->beginFrame(RenderViewport{.size = Vector2d(2, 1), .devicePixelRatio = 1.0});

  ImageParams shortParams{.targetRect = Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0)};
  renderer->drawImage(ImageResource{{255, 0, 0}, 1, 1}, shortParams);

  ImageParams trailingParams;
  trailingParams.targetRect = Box2d::FromXYWH(1.0, 0.0, 1.0, 1.0);
  renderer->drawImage(ImageResource{{255, 0, 0, 255, 17}, 1, 1}, trailingParams);
  renderer->endFrame();

  const RendererBitmap snapshot = NormalizeSnapshot(renderer->takeSnapshot());
  EXPECT_THAT(PixelAt(snapshot, 0, 0), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 1, 0), IsTransparent());
}

TEST(RendererPublicApiTest, PixelatedFallbackRejectsHostileTransform) {
  std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(RendererBackend::TinySkia);
  renderer->beginFrame(RenderViewport{.size = Vector2d(2, 2), .devicePixelRatio = 1.0});

  constexpr double kLargeScale = 20000.0;
  Transform2d deviceFromImage(Transform2d::uninitialized);
  deviceFromImage.data[0] = kLargeScale;
  deviceFromImage.data[1] = kLargeScale;
  deviceFromImage.data[2] = std::nextafter(kLargeScale, 0.0);
  deviceFromImage.data[3] = kLargeScale;
  deviceFromImage.data[4] = std::numeric_limits<double>::max();
  deviceFromImage.data[5] = std::numeric_limits<double>::max();
  renderer->pushTransform(deviceFromImage);

  ImageParams params;
  params.targetRect = Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0);
  params.imageRendering = ImageRendering::Pixelated;
  renderer->drawImage(ImageResource{{255, 0, 0, 255}, 1, 1}, params);
  renderer->popTransform();
  renderer->endFrame();

  const RendererBitmap snapshot = NormalizeSnapshot(renderer->takeSnapshot());
  EXPECT_THAT(PixelAt(snapshot, 0, 0), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 1, 1), IsTransparent());
}

TEST(RendererPublicApiTest, TripleDrawWithoutMutationStaysStable) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" viewBox="0 0 8 8">
        <rect x="1" y="1" width="6" height="6" fill="#abcdef" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snap1 = NormalizeSnapshot(renderer.takeSnapshot());

  renderer.draw(document);
  renderer.draw(document);
  const RendererBitmap snap3 = NormalizeSnapshot(renderer.takeSnapshot());

  EXPECT_EQ(snap1.pixels, snap3.pixels);
}

// --- DOM mutation invalidation tests ---

TEST(RendererPublicApiTest, ChangeFillColorInvalidatesAndProducesNewOutput) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" viewBox="0 0 8 8">
        <rect id="r" width="8" height="8" fill="#ff0000" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap before = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(before.empty());

  auto elem = document.querySelector("#r");
  ASSERT_TRUE(elem.has_value());
  elem->setAttribute("fill", "#0000ff");

  renderer.draw(document);
  const RendererBitmap after = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(after.empty());

  EXPECT_EQ(before.dimensions, after.dimensions);
  // Pixels must differ because fill changed from red to blue.
  EXPECT_NE(before.pixels, after.pixels);
}

TEST(RendererPublicApiTest, ChangeOpacityAttributeInvalidates) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" viewBox="0 0 8 8">
        <rect id="r" width="8" height="8" fill="#ff0000" opacity="1" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap before = NormalizeSnapshot(renderer.takeSnapshot());

  // Change opacity - a presentation attribute that should invalidate correctly.
  auto elem = document.querySelector("#r");
  ASSERT_TRUE(elem.has_value());
  elem->setAttribute("opacity", "0.5");

  renderer.draw(document);
  const RendererBitmap after = NormalizeSnapshot(renderer.takeSnapshot());

  EXPECT_EQ(before.dimensions, after.dimensions);
  EXPECT_NE(before.pixels, after.pixels);
}

TEST(RendererPublicApiTest, MutationThenNoMutationUsesCache) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" viewBox="0 0 8 8">
        <rect id="r" width="8" height="8" fill="#ff0000" />
      </svg>
    )svg");

  Renderer renderer;

  // Initial render.
  renderer.draw(document);

  // Mutate and render.
  auto elem = document.querySelector("#r");
  ASSERT_TRUE(elem.has_value());
  elem->setAttribute("fill", "#00ff00");
  renderer.draw(document);
  const RendererBitmap mutated = NormalizeSnapshot(renderer.takeSnapshot());

  // Render again without mutation - should use the fast path and produce identical output.
  renderer.draw(document);
  const RendererBitmap cached = NormalizeSnapshot(renderer.takeSnapshot());

  EXPECT_EQ(mutated.pixels, cached.pixels);
}

// --- Style invalidation tests ---

TEST(RendererPublicApiTest, SetStyleAttributeInvalidates) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" viewBox="0 0 8 8">
        <rect id="r" width="8" height="8" fill="#ff0000" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap before = NormalizeSnapshot(renderer.takeSnapshot());

  auto elem = document.querySelector("#r");
  ASSERT_TRUE(elem.has_value());
  elem->setStyle("fill: blue");

  renderer.draw(document);
  const RendererBitmap after = NormalizeSnapshot(renderer.takeSnapshot());

  EXPECT_EQ(before.dimensions, after.dimensions);
  EXPECT_NE(before.pixels, after.pixels);
}

TEST(RendererPublicApiTest, SetStyleAttributeMatchesFullRender) {
  // Render doc1 with red, mutate to blue via setStyle, compare against doc2 parsed with blue.
  SVGDocument doc1 = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" viewBox="0 0 8 8">
        <rect id="r" width="8" height="8" fill="#ff0000" />
      </svg>
    )svg");

  Renderer r1;
  r1.draw(doc1);

  auto elem = doc1.querySelector("#r");
  ASSERT_TRUE(elem.has_value());
  elem->setStyle("fill: #0000ff");
  r1.draw(doc1);
  const RendererBitmap incremental = NormalizeSnapshot(r1.takeSnapshot());

  SVGDocument doc2 = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="8" height="8" viewBox="0 0 8 8">
        <rect width="8" height="8" style="fill: #0000ff" />
      </svg>
    )svg");

  Renderer r2;
  r2.draw(doc2);
  const RendererBitmap full = NormalizeSnapshot(r2.takeSnapshot());

  EXPECT_EQ(incremental.dimensions, full.dimensions);
  EXPECT_EQ(incremental.pixels, full.pixels);
}

// --- Tree mutation tests ---

TEST(RendererPublicApiTest, AppendChildInvalidates) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10" viewBox="0 0 10 10">
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap before = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(before.empty());

  // Add a filled rect that covers the entire canvas.
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setAttribute("width", "10");
  rect.setAttribute("height", "10");
  rect.setAttribute("fill", "#ff0000");
  document.svgElement().appendChild(rect);

  renderer.draw(document);
  const RendererBitmap after = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(after.empty());

  EXPECT_EQ(before.dimensions, after.dimensions);
  EXPECT_NE(before.pixels, after.pixels);
}

TEST(RendererPublicApiTest, RemoveChildInvalidates) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10" viewBox="0 0 10 10">
        <rect id="r" width="10" height="10" fill="#ff0000" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap before = NormalizeSnapshot(renderer.takeSnapshot());

  auto elem = document.querySelector("#r");
  ASSERT_TRUE(elem.has_value());
  document.svgElement().removeChild(*elem);

  renderer.draw(document);
  const RendererBitmap after = NormalizeSnapshot(renderer.takeSnapshot());

  EXPECT_EQ(before.dimensions, after.dimensions);
  // After removing the red rect, the canvas should be transparent/white (different from before).
  EXPECT_NE(before.pixels, after.pixels);
}

TEST(RendererPublicApiTest, AppendChildMatchesFullRender) {
  // Start with empty SVG, add a green rect, verify the result matches a document parsed with the
  // rect already present.
  SVGDocument doc1 = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10" viewBox="0 0 10 10">
      </svg>
    )svg");

  Renderer r1;
  r1.draw(doc1);

  SVGRectElement rect = SVGRectElement::Create(doc1);
  rect.setAttribute("width", "10");
  rect.setAttribute("height", "10");
  rect.setAttribute("fill", "#00ff00");
  doc1.svgElement().appendChild(rect);

  r1.draw(doc1);
  const RendererBitmap incremental = NormalizeSnapshot(r1.takeSnapshot());

  SVGDocument doc2 = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10" viewBox="0 0 10 10">
        <rect width="10" height="10" fill="#00ff00" />
      </svg>
    )svg");

  Renderer r2;
  r2.draw(doc2);
  const RendererBitmap full = NormalizeSnapshot(r2.takeSnapshot());

  EXPECT_EQ(incremental.dimensions, full.dimensions);
  EXPECT_EQ(incremental.pixels, full.pixels);
}

// --- Mutation-class equivalence: incremental render vs. a fresh parse ---
//
// One test per class of DOM mutation. Each renders a document, mutates it, renders again, and
// requires the result to be byte-identical to rendering a freshly parsed document that already
// has the mutated state. These pin the invariant that reusing cached computed state can never
// produce different pixels than computing everything from scratch.

/// Render `initialSource`, apply `mutate`, render again, and require the pixels to match a fresh
/// render of `finalSource` exactly.
///
/// Includes an anti-vacuity control: if the mutation does not change the rendered output, the
/// equivalence assertion would hold no matter what the incremental path did, so the caller would
/// be testing nothing. Every case here is expected to be visible.
void ExpectIncrementalMatchesFullRender(std::string_view initialSource,
                                        const std::function<void(SVGDocument&)>& mutate,
                                        std::string_view finalSource) {
  SVGDocument incrementalDocument = ParseDocument(initialSource);
  Renderer incrementalRenderer;
  incrementalRenderer.draw(incrementalDocument);
  mutate(incrementalDocument);
  incrementalRenderer.draw(incrementalDocument);
  const RendererBitmap incremental = NormalizeSnapshot(incrementalRenderer.takeSnapshot());
  ASSERT_FALSE(incremental.empty());

  SVGDocument fullDocument = ParseDocument(finalSource);
  Renderer fullRenderer;
  fullRenderer.draw(fullDocument);
  const RendererBitmap full = NormalizeSnapshot(fullRenderer.takeSnapshot());
  ASSERT_FALSE(full.empty());

  SVGDocument initialDocument = ParseDocument(initialSource);
  Renderer initialRenderer;
  initialRenderer.draw(initialDocument);
  const RendererBitmap initial = NormalizeSnapshot(initialRenderer.takeSnapshot());
  ASSERT_FALSE(initial.empty());
  EXPECT_NE(initial.pixels, full.pixels)
      << "the mutation produced no visible change, so the equivalence assertion is vacuous";

  EXPECT_EQ(incremental.dimensions, full.dimensions);
  EXPECT_EQ(incremental.rowBytes, full.rowBytes);
  EXPECT_EQ(incremental.pixels, full.pixels);
}

TEST(RendererPublicApiTest, PresentationAttributeChangeMatchesFullRender) {
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect id="r" x="1" y="1" width="6" height="6" fill="#ff0000" stroke="#000000" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#r");
        ASSERT_TRUE(target.has_value());
        target->setAttribute("width", "11");
        target->setAttribute("fill", "#00ff00");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect x="1" y="1" width="11" height="6" fill="#00ff00" stroke="#000000" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, TransformAttributeChangeMatchesFullRender) {
  // A transform edit marks only layout/transform dirty, so this is the mutation class that
  // reaches the dirty-entity style pass.
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <g fill="#ff0000">
          <rect id="r" width="5" height="5" transform="translate(1, 1)" />
        </g>
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#r");
        ASSERT_TRUE(target.has_value());
        target->setAttribute("transform", "translate(9, 8)");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <g fill="#ff0000">
          <rect width="5" height="5" transform="translate(9, 8)" />
        </g>
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, TransformValueChangeUpdatesAttributeSelectorMatchesFullRender) {
  // The transform attribute is a selector input, not just layout state: changing its value
  // changes which `[transform="..."]` rules match.
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>rect { fill: #ff0000 } rect[transform="translate(9, 8)"] { fill: #0000ff }</style>
        <rect id="r" width="5" height="5" transform="translate(1, 1)" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#r");
        ASSERT_TRUE(target.has_value());
        target->setAttribute("transform", "translate(9, 8)");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>rect { fill: #ff0000 } rect[transform="translate(9, 8)"] { fill: #0000ff }</style>
        <rect width="5" height="5" transform="translate(9, 8)" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, TransformPresenceChangeUpdatesSiblingSelectorMatchesFullRender) {
  // The match this changes is on a *different* element than the one written: adding the attribute
  // makes `rect[transform] + rect` start matching the sibling. The transform itself is an
  // identity translation, so the sibling's fill is the only visible difference, which keeps the
  // anti-vacuity control pinned on exactly the non-local effect.
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>rect { fill: #ff0000 } rect[transform] + rect { fill: #0000ff }</style>
        <rect id="r" width="5" height="5" />
        <rect x="8" width="5" height="5" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#r");
        ASSERT_TRUE(target.has_value());
        target->setAttribute("transform", "translate(0, 0)");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>rect { fill: #ff0000 } rect[transform] + rect { fill: #0000ff }</style>
        <rect width="5" height="5" transform="translate(0, 0)" />
        <rect x="8" width="5" height="5" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, TransformChangeWithUseShadowTreeMatchesFullRender) {
  // Shadow-tree instances are torn down and recreated on every pass, so their entities are new
  // (and unstyled) each time even though nothing about them changed.
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">
        <defs>
          <g id="src" fill="#ff0000" stroke="#0000ff" stroke-width="1">
            <rect width="6" height="6" />
            <circle cx="9" cy="3" r="3" />
          </g>
        </defs>
        <use id="u" href="#src" transform="translate(1, 1)" />
        <use href="#src" transform="translate(1, 12)" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#u");
        ASSERT_TRUE(target.has_value());
        target->setAttribute("transform", "translate(10, 1)");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">
        <defs>
          <g id="src" fill="#ff0000" stroke="#0000ff" stroke-width="1">
            <rect width="6" height="6" />
            <circle cx="9" cy="3" r="3" />
          </g>
        </defs>
        <use href="#src" transform="translate(10, 1)" />
        <use href="#src" transform="translate(1, 12)" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, TransformChangeWithOffscreenShadowTreesMatchesFullRender) {
  // clipPath, mask, pattern and marker references all instantiate offscreen shadow trees, which
  // are likewise recreated on every pass.
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">
        <defs>
          <clipPath id="clip"><rect width="10" height="10" /></clipPath>
          <mask id="m"><rect width="24" height="24" fill="#ffffff" /></mask>
          <pattern id="p" width="4" height="4" patternUnits="userSpaceOnUse">
            <rect width="2" height="2" fill="#00ff00" />
          </pattern>
          <marker id="mk" markerWidth="3" markerHeight="3" refX="1" refY="1">
            <circle cx="1" cy="1" r="1" fill="#0000ff" />
          </marker>
        </defs>
        <rect id="r" width="12" height="12" fill="url(#p)" clip-path="url(#clip)" mask="url(#m)"
              transform="translate(1, 1)" />
        <path d="M 2 20 L 10 20 L 18 20" stroke="#000000" fill="none" marker-start="url(#mk)"
              marker-mid="url(#mk)" marker-end="url(#mk)" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#r");
        ASSERT_TRUE(target.has_value());
        target->setAttribute("transform", "translate(8, 6)");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">
        <defs>
          <clipPath id="clip"><rect width="10" height="10" /></clipPath>
          <mask id="m"><rect width="24" height="24" fill="#ffffff" /></mask>
          <pattern id="p" width="4" height="4" patternUnits="userSpaceOnUse">
            <rect width="2" height="2" fill="#00ff00" />
          </pattern>
          <marker id="mk" markerWidth="3" markerHeight="3" refX="1" refY="1">
            <circle cx="1" cy="1" r="1" fill="#0000ff" />
          </marker>
        </defs>
        <rect width="12" height="12" fill="url(#p)" clip-path="url(#clip)" mask="url(#m)"
              transform="translate(8, 6)" />
        <path d="M 2 20 L 10 20 L 18 20" stroke="#000000" fill="none" marker-start="url(#mk)"
              marker-mid="url(#mk)" marker-end="url(#mk)" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, ClassNameChangeMatchesFullRender) {
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>.a { fill: #ff0000 } .b { fill: #0000ff } .b rect { stroke: #00ff00 }</style>
        <g id="g" class="a"><rect width="10" height="10" /></g>
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#g");
        ASSERT_TRUE(target.has_value());
        target->setClassName("b");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>.a { fill: #ff0000 } .b { fill: #0000ff } .b rect { stroke: #00ff00 }</style>
        <g class="b"><rect width="10" height="10" /></g>
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, StyleAttributeChangeWithInheritanceMatchesFullRender) {
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <g id="g" style="fill: #ff0000"><rect width="10" height="10" /></g>
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#g");
        ASSERT_TRUE(target.has_value());
        target->setStyle("fill: #0000ff; opacity: 0.5");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <g style="fill: #0000ff; opacity: 0.5"><rect width="10" height="10" /></g>
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, RemoveChildMatchesFullRender) {
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect width="6" height="6" fill="#ff0000" />
        <rect id="r" x="8" width="6" height="6" fill="#0000ff" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#r");
        ASSERT_TRUE(target.has_value());
        document.svgElement().removeChild(*target);
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect width="6" height="6" fill="#ff0000" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, RemoveElementUpdatesStructuralSelectorsMatchesFullRender) {
  // Removing an element changes which of its remaining siblings match structural selectors, a
  // dependency that no per-entity dirty flag tracks.
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>rect { fill: #ff0000 } rect:last-child { fill: #0000ff }</style>
        <rect width="6" height="6" />
        <rect id="r" x="8" width="6" height="6" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#r");
        ASSERT_TRUE(target.has_value());
        std::ignore = document.removeElement(*target);
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>rect { fill: #ff0000 } rect:last-child { fill: #0000ff }</style>
        <rect width="6" height="6" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, InsertChildUpdatesStructuralSelectorsMatchesFullRender) {
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>rect { fill: #ff0000 } rect:last-child { fill: #0000ff }</style>
        <rect width="6" height="6" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        SVGRectElement rect = SVGRectElement::Create(document);
        rect.setAttribute("x", "8");
        rect.setAttribute("width", "6");
        rect.setAttribute("height", "6");
        document.svgElement().appendChild(rect);
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <style>rect { fill: #ff0000 } rect:last-child { fill: #0000ff }</style>
        <rect width="6" height="6" />
        <rect x="8" width="6" height="6" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, UseHrefRetargetMatchesFullRender) {
  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">
        <defs>
          <rect id="a" width="8" height="8" fill="#ff0000" />
          <circle id="b" cx="4" cy="4" r="4" fill="#0000ff" />
        </defs>
        <use id="u" href="#a" transform="translate(2, 2)" />
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#u");
        ASSERT_TRUE(target.has_value());
        target->cast<SVGUseElement>().setHref("#b");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">
        <defs>
          <rect id="a" width="8" height="8" fill="#ff0000" />
          <circle id="b" cx="4" cy="4" r="4" fill="#0000ff" />
        </defs>
        <use href="#b" transform="translate(2, 2)" />
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, TextContentEditMatchesFullRender) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    GTEST_SKIP() << "Text rendering disabled in this variant (" << ActiveRendererBackendName()
                 << "); skipping text-edit equivalence assertion.";
  }

  ExpectIncrementalMatchesFullRender(
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="64" height="32" viewBox="0 0 64 32"
           font-size="16">
        <text id="t" x="4" y="20">AAA</text>
      </svg>
    )svg",
      [](SVGDocument& document) {
        auto target = document.querySelector("#t");
        ASSERT_TRUE(target.has_value());
        target->cast<SVGTextElement>().setTextContent("BB");
      },
      R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="64" height="32" viewBox="0 0 64 32"
           font-size="16">
        <text x="4" y="20">BB</text>
      </svg>
    )svg");
}

TEST(RendererPublicApiTest, TransformChangeOnAnimatedDocumentMatchesFullRender) {
  // Animation overrides are written into the cached computed styles in place, so a document with
  // active overrides must keep producing the same pixels as a freshly parsed equivalent even when
  // a later mutation only touches the transform.
  constexpr std::string_view kInitialSource = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect id="r" width="6" height="6" fill="#ff0000" transform="translate(1, 1)">
          <set attributeName="fill" to="#0000ff" begin="1s" dur="2s" />
        </rect>
      </svg>
    )svg";
  constexpr std::string_view kFinalSource = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect width="6" height="6" fill="#ff0000" transform="translate(8, 7)">
          <set attributeName="fill" to="#0000ff" begin="1s" dur="2s" />
        </rect>
      </svg>
    )svg";

  SVGDocument incrementalDocument = ParseDocumentWithExperimental(kInitialSource);
  incrementalDocument.setTime(1.5);
  Renderer incrementalRenderer;
  incrementalRenderer.draw(incrementalDocument);

  auto target = incrementalDocument.querySelector("#r");
  ASSERT_TRUE(target.has_value());
  target->setAttribute("transform", "translate(8, 7)");

  incrementalRenderer.draw(incrementalDocument);
  const RendererBitmap incremental = NormalizeSnapshot(incrementalRenderer.takeSnapshot());
  ASSERT_FALSE(incremental.empty());

  SVGDocument fullDocument = ParseDocumentWithExperimental(kFinalSource);
  fullDocument.setTime(1.5);
  Renderer fullRenderer;
  fullRenderer.draw(fullDocument);
  const RendererBitmap full = NormalizeSnapshot(fullRenderer.takeSnapshot());
  ASSERT_FALSE(full.empty());

  // Anti-vacuity: prove the animation override is actually applied at t=1.5. Without this the
  // comparison would pass trivially if `<set>` never took effect, which is the whole behavior
  // this test exists to protect.
  SVGDocument beforeAnimationDocument = ParseDocumentWithExperimental(kFinalSource);
  beforeAnimationDocument.setTime(0.0);
  Renderer beforeAnimationRenderer;
  beforeAnimationRenderer.draw(beforeAnimationDocument);
  const RendererBitmap beforeAnimation = NormalizeSnapshot(beforeAnimationRenderer.takeSnapshot());
  ASSERT_FALSE(beforeAnimation.empty());
  EXPECT_NE(beforeAnimation.pixels, full.pixels)
      << "the <set> override never applied, so the equivalence assertion is vacuous";

  EXPECT_EQ(incremental.dimensions, full.dimensions);
  EXPECT_EQ(incremental.pixels, full.pixels);
}

TEST(RendererPublicApiTest, MultipleSequentialMutationsAccumulate) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10" viewBox="0 0 10 10">
        <rect id="r" width="10" height="10" fill="#ff0000" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap initial = NormalizeSnapshot(renderer.takeSnapshot());

  // First mutation: change fill color.
  auto elem = document.querySelector("#r");
  ASSERT_TRUE(elem.has_value());
  elem->setAttribute("fill", "#00ff00");
  renderer.draw(document);
  const RendererBitmap afterFill = NormalizeSnapshot(renderer.takeSnapshot());

  // Second mutation: change opacity.
  elem->setAttribute("opacity", "0.5");
  renderer.draw(document);
  const RendererBitmap afterOpacity = NormalizeSnapshot(renderer.takeSnapshot());

  // Third render with no mutation - fast path.
  renderer.draw(document);
  const RendererBitmap cached = NormalizeSnapshot(renderer.takeSnapshot());

  // Each mutation should produce a different result from the previous.
  EXPECT_NE(initial.pixels, afterFill.pixels);
  EXPECT_NE(afterFill.pixels, afterOpacity.pixels);
  // No-mutation render should match the previous.
  EXPECT_EQ(afterOpacity.pixels, cached.pixels);
}

// --- Coverage-oriented tests for RenderingContext / RendererTinySkia ---

// 1. Stroke rendering - rect with stroke-width, stroke-linecap, stroke-linejoin
TEST(RendererPublicApiTest, StrokeRenderingOnRect) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="50" height="50" viewBox="0 0 50 50">
        <rect x="10" y="10" width="30" height="30"
              fill="none" stroke="#ff0000" stroke-width="4"
              stroke-linecap="round" stroke-linejoin="bevel" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  EXPECT_EQ(renderer.width(), 50);
  EXPECT_EQ(renderer.height(), 50);

  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // The center of the rect should be transparent (fill=none).
  auto center = PixelAt(snapshot, 25, 25);
  EXPECT_THAT(center, IsTransparent());

  // A point on the stroke (top edge at x=25, y=10) should be red.
  auto strokePx = PixelAt(snapshot, 25, 10);
  EXPECT_THAT(strokePx, IsRedish());
}

// 2. Stroke-dasharray - verify dashed stroke renders differently from solid
TEST(RendererPublicApiTest, StrokeDasharrayDiffersFromSolid) {
  const char* solidSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="60" height="20" viewBox="0 0 60 20">
        <line x1="0" y1="10" x2="60" y2="10" stroke="black" stroke-width="4" />
      </svg>
    )svg";
  const char* dashedSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="60" height="20" viewBox="0 0 60 20">
        <line x1="0" y1="10" x2="60" y2="10" stroke="black" stroke-width="4"
              stroke-dasharray="8 4" />
      </svg>
    )svg";

  Renderer rSolid;
  SVGDocument docSolid = ParseDocument(solidSvg);
  rSolid.draw(docSolid);
  const RendererBitmap snapSolid = NormalizeSnapshot(rSolid.takeSnapshot());

  Renderer rDashed;
  SVGDocument docDashed = ParseDocument(dashedSvg);
  rDashed.draw(docDashed);
  const RendererBitmap snapDashed = NormalizeSnapshot(rDashed.takeSnapshot());

  ASSERT_FALSE(snapSolid.empty());
  ASSERT_FALSE(snapDashed.empty());
  EXPECT_EQ(snapSolid.dimensions, snapDashed.dimensions);
  // Pixels must differ because of the dash gaps.
  EXPECT_NE(snapSolid.pixels, snapDashed.pixels);
}

// 3. Opacity on shape
TEST(RendererPublicApiTest, ShapeOpacity) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20" viewBox="0 0 20 20">
        <rect width="20" height="20" fill="#ff0000" opacity="0.5" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // The pixel should be semi-transparent red (~128 alpha).
  auto px = PixelAt(snapshot, 10, 10);
  EXPECT_THAT(px, Rgba(Gt(100), _, _, AllOf(Gt(50), Lt(200))));
}

// 4. Fill-opacity + stroke-opacity
TEST(RendererPublicApiTest, FillOpacityAndStrokeOpacity) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <rect x="5" y="5" width="30" height="30"
              fill="#00ff00" fill-opacity="0.3"
              stroke="#ff0000" stroke-opacity="0.8" stroke-width="4" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Interior should have semi-transparent green fill.
  auto interior = PixelAt(snapshot, 20, 20);
  EXPECT_THAT(interior, Rgba(_, Gt(30), _, Lt(130)));

  // Stroke edge should have higher alpha from stroke-opacity 0.8.
  auto strokeEdge = PixelAt(snapshot, 5, 20);
  EXPECT_THAT(strokeEdge, Rgba(_, _, _, Gt(interior[3])));
}

// 5. Marker rendering - path with marker-start, marker-mid, marker-end
TEST(RendererPublicApiTest, MarkerRendering) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="80" height="40" viewBox="0 0 80 40">
        <defs>
          <marker id="dot" viewBox="0 0 10 10" refX="5" refY="5"
                  markerWidth="6" markerHeight="6" markerUnits="strokeWidth">
            <circle cx="5" cy="5" r="5" fill="red" />
          </marker>
        </defs>
        <polyline points="10,20 40,20 70,20" fill="none" stroke="black" stroke-width="2"
                  marker-start="url(#dot)" marker-mid="url(#dot)" marker-end="url(#dot)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  EXPECT_EQ(renderer.width(), 80);
  EXPECT_EQ(renderer.height(), 40);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Sample above the polyline stroke (y=20) where only the marker circle extends.
  // The marker is a red circle with r=5 at markerUnits=strokeWidth (stroke-width=2),
  // giving a marker diameter of 6px centered at each vertex. Sample y=17 which is
  // 3px above the stroke center - within the marker circle but outside the 2px stroke.
  auto markerPixel = PixelAt(snapshot, 10, 17);
  EXPECT_THAT(markerPixel, Rgba(Gt(150), _, _, Gt(0)));
}

TEST(RendererPublicApiTest, RecursiveMarkerStopsAtOneLevel) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="64" height="32" viewBox="0 0 64 32">
        <defs>
          <marker id="recursive" viewBox="0 0 10 10" refX="0" refY="0"
                  markerWidth="10" markerHeight="10" orient="0" style="overflow:visible">
            <rect x="0" y="0" width="4" height="4" fill="red" />
            <polyline points="0,0 8,0" fill="none" stroke="black" stroke-opacity="0"
                      marker-end="url(#recursive)" />
          </marker>
        </defs>
        <polyline points="8,16 24,16" fill="none" stroke="black" marker-end="url(#recursive)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  EXPECT_THAT(PixelAt(snapshot, 26, 18), IsRedish());
  EXPECT_THAT(PixelAt(snapshot, 34, 18), IsTransparent());
}

TEST(RendererPublicApiTest, RecursiveMarkerCycleEdgesRemainStableAcrossHostMarkers) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="80" height="32" viewBox="0 0 80 32">
        <defs>
          <marker id="a" refX="0" refY="0" markerWidth="32" markerHeight="10"
                  markerUnits="userSpaceOnUse" orient="0" style="overflow:visible">
            <rect x="0" y="0" width="4" height="4" fill="red" />
            <use href="#recursive-path" />
          </marker>
          <marker id="b" refX="0" refY="0" markerWidth="32" markerHeight="10"
                  markerUnits="userSpaceOnUse" orient="0" style="overflow:visible">
            <rect x="0" y="0" width="4" height="4" fill="blue" />
            <use href="#recursive-path" />
          </marker>
          <path id="recursive-path" d="M 8 0 H 16" fill="none" stroke="black"
                stroke-opacity="0" marker-start="url(#a)" marker-end="url(#b)" />
        </defs>
        <polyline points="8,16 48,16" fill="none" stroke="black" stroke-opacity="0"
                  marker-start="url(#a)" marker-end="url(#b)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  EXPECT_THAT(PixelAt(snapshot, 10, 18), IsRedish());
  EXPECT_THAT(PixelAt(snapshot, 26, 18), IsBlueish());
  EXPECT_THAT(PixelAt(snapshot, 50, 18), IsBlueish());
  EXPECT_THAT(PixelAt(snapshot, 58, 18), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 74, 18), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 2, 2), IsTransparent());
}

// 6. Use element rendering
TEST(RendererPublicApiTest, UseElementRendering) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="20" viewBox="0 0 40 20">
        <defs>
          <rect id="box" width="10" height="10" fill="#0000ff" />
        </defs>
        <use href="#box" x="5" y="5" />
        <use href="#box" x="25" y="5" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Both use instances should produce blue pixels.
  auto first = PixelAt(snapshot, 10, 10);
  EXPECT_THAT(first, IsBlueish());

  auto second = PixelAt(snapshot, 30, 10);
  EXPECT_THAT(second, IsBlueish());
}

// 7. Nested group transforms
TEST(RendererPublicApiTest, NestedGroupTransforms) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="60" height="60" viewBox="0 0 60 60">
        <g transform="translate(10,10)">
          <g transform="scale(2)">
            <rect width="10" height="10" fill="#ff0000" />
          </g>
        </g>
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // The rect should be 20x20 at position (10,10) due to translate + scale(2).
  // Inside the transformed rect (e.g., 20, 20) should be red.
  auto inside = PixelAt(snapshot, 20, 20);
  EXPECT_THAT(inside, IsOpaque());

  // Outside the transformed rect (e.g., 5, 5) should be transparent.
  auto outside = PixelAt(snapshot, 5, 5);
  EXPECT_THAT(outside, IsTransparent());

  // Beyond the transformed rect (e.g., 35, 35) should be transparent.
  auto beyond = PixelAt(snapshot, 35, 35);
  EXPECT_THAT(beyond, IsTransparent());
}

// 8. viewBox scaling
TEST(RendererPublicApiTest, ViewBoxScaling) {
  // viewBox is 100x100 but output size is 50x50 - everything scales by 0.5.
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="50" height="50" viewBox="0 0 100 100">
        <rect width="100" height="100" fill="#00ff00" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  EXPECT_EQ(renderer.width(), 50);
  EXPECT_EQ(renderer.height(), 50);

  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // The green rect should fill the entire 50x50 canvas.
  auto corner = PixelAt(snapshot, 0, 0);
  EXPECT_THAT(corner, IsGreenish());

  auto center = PixelAt(snapshot, 25, 25);
  EXPECT_THAT(center, IsGreenish());
}

// 9. Symbol with use
TEST(RendererPublicApiTest, SymbolWithUse) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <defs>
          <symbol id="sym" viewBox="0 0 10 10">
            <rect width="10" height="10" fill="#ff00ff" />
          </symbol>
        </defs>
        <use href="#sym" x="5" y="5" width="20" height="20" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // The symbol should be rendered at (5,5) with 20x20 size, containing magenta.
  auto inside = PixelAt(snapshot, 15, 15);
  EXPECT_THAT(inside, Rgba(Gt(200), _, Gt(200), Gt(200)));

  // Outside the use area should be transparent.
  auto outside = PixelAt(snapshot, 2, 2);
  EXPECT_THAT(outside, IsTransparent());
}

// 10. CSS class styling
TEST(RendererPublicApiTest, CssClassStyling) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20" viewBox="0 0 20 20">
        <style>.foo { fill: red }</style>
        <rect class="foo" width="20" height="20" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  auto px = PixelAt(snapshot, 10, 10);
  EXPECT_THAT(px, IsRedish());
}

// 11. Inline style override
TEST(RendererPublicApiTest, InlineStyleOverridesAttribute) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20" viewBox="0 0 20 20">
        <rect fill="blue" style="fill: red" width="20" height="20" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Style should override the fill attribute - result should be red, not blue.
  auto px = PixelAt(snapshot, 10, 10);
  EXPECT_THAT(px, IsRedish());
  EXPECT_THAT(px, IsOpaque());
}

// 12. Multiple gradients - two shapes with different linear gradient fills
TEST(RendererPublicApiTest, MultipleLinearGradients) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="20" viewBox="0 0 40 20">
        <defs>
          <linearGradient id="g1" x1="0" y1="0" x2="1" y2="0">
            <stop offset="0" stop-color="red" />
            <stop offset="1" stop-color="blue" />
          </linearGradient>
          <linearGradient id="g2" x1="0" y1="0" x2="1" y2="0">
            <stop offset="0" stop-color="green" />
            <stop offset="1" stop-color="yellow" />
          </linearGradient>
        </defs>
        <rect x="0" y="0" width="20" height="20" fill="url(#g1)" />
        <rect x="20" y="0" width="20" height="20" fill="url(#g2)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Left rect's left edge should be reddish.
  auto leftEdge = PixelAt(snapshot, 1, 10);
  EXPECT_THAT(leftEdge, Rgba(Gt(200), _, _, Gt(200)));

  // Right rect's left edge should be greenish.
  auto rightEdge = PixelAt(snapshot, 21, 10);
  EXPECT_THAT(rightEdge, Rgba(_, Gt(100), _, Gt(200)));
}

// 13. Radial gradient
TEST(RendererPublicApiTest, RadialGradient) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <defs>
          <radialGradient id="rg" cx="0.5" cy="0.5" r="0.5">
            <stop offset="0" stop-color="white" />
            <stop offset="1" stop-color="black" />
          </radialGradient>
        </defs>
        <rect width="40" height="40" fill="url(#rg)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Center should be white (near 255 in all channels).
  auto center = PixelAt(snapshot, 20, 20);
  EXPECT_THAT(center, Rgba(Gt(200), Gt(200), Gt(200), Gt(200)));

  // Corner should be darker.
  auto corner = PixelAt(snapshot, 0, 0);
  EXPECT_THAT(corner, Rgba(Lt(center[0]), _, _, _));
}

// 14. Image element - <image> with data: URI (small inline 2x2 red PNG)
// Exercises the image loading and drawImage code paths in RenderingContext/RendererTinySkia.
TEST(RendererPublicApiTest, ImageElementDataUri) {
  // A 2x2 solid red PNG encoded as base64 data URI.
  // Generated with: python3 -c "import base64,struct,zlib; ..."
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg"
           xmlns:xlink="http://www.w3.org/1999/xlink"
           width="20" height="20" viewBox="0 0 20 20">
        <image x="0" y="0" width="20" height="20"
               href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR42mP4z8DwH4QZYAwAR8oH+Rq28akAAAAASUVORK5CYII=" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());
  EXPECT_EQ(snapshot.dimensions, Vector2i(20, 20));

  // The data URI image should be decoded and rendered.  The 2x2 red PNG is scaled
  // to fill the 20x20 viewport, so center pixel should be red.
  auto px = PixelAt(snapshot, 10, 10);
  EXPECT_THAT(px, IsRedish());
}

// 15. Empty document - render SVG with no visible content
TEST(RendererPublicApiTest, EmptyDocumentProducesValidOutput) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="30" height="30" viewBox="0 0 30 30">
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  EXPECT_EQ(renderer.width(), 30);
  EXPECT_EQ(renderer.height(), 30);

  const RendererBitmap snapshot = renderer.takeSnapshot();
  ASSERT_FALSE(snapshot.empty());
  EXPECT_EQ(snapshot.dimensions, Vector2i(30, 30));

  // All pixels should be transparent.
  auto px = PixelAt(NormalizeSnapshot(renderer.takeSnapshot()), 15, 15);
  EXPECT_THAT(px, IsTransparent());
}

// 16. Circle element exercises drawEllipse path
TEST(RendererPublicApiTest, CircleElement) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <circle cx="20" cy="20" r="15" fill="#00ff00" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Center should be green.
  auto center = PixelAt(snapshot, 20, 20);
  EXPECT_THAT(center, IsGreenish());

  // Corner should be transparent (outside circle).
  auto corner = PixelAt(snapshot, 0, 0);
  EXPECT_THAT(corner, IsTransparent());
}

// 17. Ellipse element exercises drawEllipse code path with separate rx/ry
TEST(RendererPublicApiTest, EllipseElement) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="60" height="30" viewBox="0 0 60 30">
        <ellipse cx="30" cy="15" rx="25" ry="10" fill="#0000ff" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Center should be blue.
  auto center = PixelAt(snapshot, 30, 15);
  EXPECT_THAT(center, Rgba(_, _, Gt(200), _));
}

// 18. Pattern fill
TEST(RendererPublicApiTest, PatternFill) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <defs>
          <pattern id="pat" width="10" height="10" patternUnits="userSpaceOnUse">
            <rect width="5" height="5" fill="red" />
            <rect x="5" y="5" width="5" height="5" fill="blue" />
          </pattern>
        </defs>
        <rect width="40" height="40" fill="url(#pat)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // The pattern should produce non-transparent content.
  auto px = PixelAt(snapshot, 2, 2);
  EXPECT_THAT(px, Rgba(_, _, _, Gt(0)));

  // Different tile positions should potentially have different colors (red vs blue).
  auto px2 = PixelAt(snapshot, 7, 7);
  EXPECT_THAT(px2, Rgba(_, _, _, Gt(0)));
}

// 19. ClipPath
TEST(RendererPublicApiTest, ClipPathCropsContent) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <defs>
          <clipPath id="clip">
            <rect x="10" y="10" width="20" height="20" />
          </clipPath>
        </defs>
        <rect width="40" height="40" fill="red" clip-path="url(#clip)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Inside clip region should be red.
  auto inside = PixelAt(snapshot, 20, 20);
  EXPECT_THAT(inside, IsOpaque());

  // Outside clip region should be transparent.
  auto outside = PixelAt(snapshot, 2, 2);
  EXPECT_THAT(outside, IsTransparent());
}

TEST(RendererPublicApiTest, TransformedClipChildFlatControl) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect x="12" y="4" width="6" height="8" fill="#204060"/>
    </svg>
  )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(snapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(snapshot, 14, 6), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(snapshot, 20, 6), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 2, 6), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 14, 2), IsTransparent());
}

TEST(RendererPublicApiTest, TransformedClipChildCarriesNestedUserSpace) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <defs>
        <clipPath id="inner" clipPathUnits="userSpaceOnUse">
          <rect width="6" height="8"/>
        </clipPath>
        <clipPath id="outer">
          <rect width="12" height="8" transform="translate(12 4)" clip-path="url(#inner)"/>
        </clipPath>
      </defs>
      <rect width="32" height="16" fill="#204060" clip-path="url(#outer)"/>
    </svg>
  )svg");
  SVGDocument reference = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect x="12" y="4" width="6" height="8" fill="#204060"/>
    </svg>
  )svg");
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  const RendererBitmap actualSnapshot = NormalizeSnapshot(actual.takeSnapshot());
  const RendererBitmap expectedSnapshot = NormalizeSnapshot(expected.takeSnapshot());
  ASSERT_THAT(actualSnapshot.empty(), testing::IsFalse());
  ASSERT_THAT(expectedSnapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(actualSnapshot, 14, 6), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actualSnapshot, 20, 6), IsTransparent());
  EXPECT_THAT(PixelAt(actualSnapshot, 2, 6), IsTransparent());
  EXPECT_THAT(PixelAt(actualSnapshot, 14, 2), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actualSnapshot, expectedSnapshot,
                                       "nested_clip_transformed_child",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TransformedClipDefinitionComposesBeforeChild) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <defs>
        <clipPath id="inner" clipPathUnits="userSpaceOnUse" transform="scale(2 1)">
          <rect x="1" width="3" height="8"/>
        </clipPath>
        <clipPath id="outer">
          <rect width="12" height="8" transform="translate(12 4)" clip-path="url(#inner)"/>
        </clipPath>
      </defs>
      <rect width="32" height="16" fill="#204060" clip-path="url(#outer)"/>
    </svg>
  )svg");
  SVGDocument reference = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect x="14" y="4" width="6" height="8" fill="#204060"/>
    </svg>
  )svg");
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  const RendererBitmap actualSnapshot = NormalizeSnapshot(actual.takeSnapshot());
  const RendererBitmap expectedSnapshot = NormalizeSnapshot(expected.takeSnapshot());
  ASSERT_THAT(actualSnapshot.empty(), testing::IsFalse());
  ASSERT_THAT(expectedSnapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(actualSnapshot, 16, 6), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actualSnapshot, 22, 6), IsTransparent());
  EXPECT_THAT(PixelAt(actualSnapshot, 2, 2), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actualSnapshot, expectedSnapshot,
                                       "nested_clip_definition_before_child",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TransformedClipElementCarriesNestedUserSpace) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <defs>
        <clipPath id="inner" clipPathUnits="userSpaceOnUse">
          <rect width="6" height="8"/>
        </clipPath>
        <clipPath id="outer" transform="translate(12 4)" clip-path="url(#inner)">
          <rect width="12" height="8"/>
        </clipPath>
      </defs>
      <rect width="32" height="16" fill="#204060" clip-path="url(#outer)"/>
    </svg>
  )svg");
  SVGDocument reference = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect x="12" y="4" width="6" height="8" fill="#204060"/>
    </svg>
  )svg");
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  const RendererBitmap actualSnapshot = NormalizeSnapshot(actual.takeSnapshot());
  const RendererBitmap expectedSnapshot = NormalizeSnapshot(expected.takeSnapshot());
  ASSERT_THAT(actualSnapshot.empty(), testing::IsFalse());
  ASSERT_THAT(expectedSnapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(actualSnapshot, 14, 6), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actualSnapshot, 20, 6), IsTransparent());
  EXPECT_THAT(PixelAt(actualSnapshot, 2, 2), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actualSnapshot, expectedSnapshot,
                                       "nested_clip_transformed_element",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TransformedClipNestedObjectBoxPreservation) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32" viewBox="0 0 1 1">
      <defs>
        <clipPath id="inner" clipPathUnits="objectBoundingBox">
          <rect x="0.25" y="0.25" width="0.5" height="0.5"/>
        </clipPath>
        <clipPath id="outer" clipPathUnits="userSpaceOnUse">
          <rect width="2" height="2" transform="scale(0.5)" clip-path="url(#inner)"/>
        </clipPath>
      </defs>
      <rect width="1" height="1" fill="#204060" clip-path="url(#outer)"/>
    </svg>
  )svg");
  SVGDocument reference = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <rect x="8" y="8" width="16" height="16" fill="#204060"/>
    </svg>
  )svg");
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  const RendererBitmap actualSnapshot = NormalizeSnapshot(actual.takeSnapshot());
  const RendererBitmap expectedSnapshot = NormalizeSnapshot(expected.takeSnapshot());
  ASSERT_THAT(actualSnapshot.empty(), testing::IsFalse());
  ASSERT_THAT(expectedSnapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(actualSnapshot, 16, 16), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actualSnapshot, 26, 16), IsTransparent());
  EXPECT_THAT(PixelAt(actualSnapshot, 2, 2), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actualSnapshot, expectedSnapshot,
                                       "nested_clip_object_box_preservation",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, TransformedClipChildCarriesNestedObjectBox) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <defs>
        <clipPath id="inner" clipPathUnits="objectBoundingBox">
          <rect width="0.5" height="1"/>
        </clipPath>
        <clipPath id="outer">
          <rect width="12" height="8" transform="translate(12 4)" clip-path="url(#inner)"/>
        </clipPath>
      </defs>
      <rect width="32" height="16" fill="#204060" clip-path="url(#outer)"/>
    </svg>
  )svg");
  SVGDocument reference = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect x="12" y="4" width="6" height="8" fill="#204060"/>
    </svg>
  )svg");
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  const RendererBitmap actualSnapshot = NormalizeSnapshot(actual.takeSnapshot());
  const RendererBitmap expectedSnapshot = NormalizeSnapshot(expected.takeSnapshot());
  ASSERT_THAT(actualSnapshot.empty(), testing::IsFalse());
  ASSERT_THAT(expectedSnapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(actualSnapshot, 14, 6), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actualSnapshot, 20, 6), IsTransparent());
  EXPECT_THAT(PixelAt(actualSnapshot, 2, 6), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actualSnapshot, expectedSnapshot,
                                       "nested_clip_translated_object_box",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, ClipPathSelfUnitObjectBoxPreservesIdentity) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32" viewBox="0 0 1 1">
      <defs>
        <clipPath id="inner" clipPathUnits="objectBoundingBox"><rect width="1" height="1"/></clipPath>
        <clipPath id="outer" clip-path="url(#inner)"><rect width="1" height="1"/></clipPath>
      </defs>
      <rect width="1" height="1" fill="blue" clip-path="url(#outer)"/>
    </svg>
  )svg");
  SVGDocument reference = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <rect width="32" height="32" fill="blue"/>
    </svg>
  )svg");
  Renderer actual;
  actual.draw(document);
  Renderer expected;
  expected.draw(reference);
  const RendererBitmap actualSnapshot = NormalizeSnapshot(actual.takeSnapshot());
  const RendererBitmap expectedSnapshot = NormalizeSnapshot(expected.takeSnapshot());
  ASSERT_THAT(actualSnapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(actualSnapshot, 16, 16), ElementsAre(0, 0, 255, 255));
  editor::tests::CompareBitmapToBitmap(actualSnapshot, expectedSnapshot,
                                       "clip_self_object_box_identity",
                                       editor::tests::PixelmatchIdentityParams());
}

RendererBitmap RenderNestedClipSiblingFixture(std::string_view nestedDefinitions,
                                              std::string_view children,
                                              std::string_view outerAttributes = "") {
  std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16"><defs>)svg";
  source.append(nestedDefinitions);
  source += R"svg(<clipPath id="outer" clipPathUnits="userSpaceOnUse" )svg";
  source.append(outerAttributes);
  source += ">";
  source.append(children);
  source += R"svg(</clipPath></defs>
    <rect width="32" height="16" fill="#204060" clip-path="url(#outer)"/>
  </svg>)svg";
  SVGDocument document = ParseDocument(source);
  Renderer renderer;
  renderer.draw(document);
  return NormalizeSnapshot(renderer.takeSnapshot());
}

RendererBitmap RenderNestedClipSiblingReference() {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect x="2" y="4" width="6" height="8" fill="#204060"/>
    </svg>
  )svg");
  Renderer renderer;
  renderer.draw(document);
  return NormalizeSnapshot(renderer.takeSnapshot());
}

RendererBitmap RenderNestedClipEmptyReference() {
  SVGDocument document =
      ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16"/>)svg");
  Renderer renderer;
  renderer.draw(document);
  return NormalizeSnapshot(renderer.takeSnapshot());
}

TEST(RendererPublicApiTest, NestedClipSiblingFlatControl) {
  const RendererBitmap actual =
      RenderNestedClipSiblingFixture("", R"svg(<rect x="2" y="4" width="6" height="8"/>)svg");
  ASSERT_FALSE(actual.empty());
  ASSERT_EQ(actual.dimensions, Vector2i(32, 16));
  EXPECT_THAT(PixelAt(actual, 4, 8), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actual, 22, 8), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipSiblingReference(),
                                       "nested_clip_sibling_flat_control",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSiblingIntersectionsAreUnioned) {
  constexpr std::string_view definitions = R"svg(
    <clipPath id="left"><rect x="2" y="4" width="6" height="8"/></clipPath>
    <clipPath id="right"><rect x="20" y="4" width="6" height="8"/></clipPath>)svg";
  constexpr std::string_view left =
      R"svg(<rect width="12" height="16" clip-path="url(#left)"/>)svg";
  constexpr std::string_view right =
      R"svg(<rect x="16" width="16" height="16" clip-path="url(#right)"/>)svg";
  const RendererBitmap expected =
      RenderNestedClipSiblingFixture("", R"svg(<rect x="2" y="4" width="6" height="8"/>
               <rect x="20" y="4" width="6" height="8"/>)svg");
  for (bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    const std::string children =
        reverse ? std::string(right) + std::string(left) : std::string(left) + std::string(right);
    const RendererBitmap actual = RenderNestedClipSiblingFixture(definitions, children);
    ASSERT_THAT(actual.empty(), testing::IsFalse());
    EXPECT_THAT(PixelAt(actual, 4, 8), ElementsAre(32, 64, 96, 255));
    EXPECT_THAT(PixelAt(actual, 22, 8), ElementsAre(32, 64, 96, 255));
    EXPECT_THAT(PixelAt(actual, 14, 8), IsTransparent());
    editor::tests::CompareBitmapToBitmap(actual, expected, "nested_clip_sibling_intersections",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, NestedClipDoesNotRestrictUnclippedSibling) {
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="left"><rect x="2" y="4" width="6" height="8"/></clipPath>)svg",
      R"svg(<rect width="12" height="16" clip-path="url(#left)"/>
             <rect x="20" y="4" width="6" height="8"/>)svg");
  const RendererBitmap expected =
      RenderNestedClipSiblingFixture("", R"svg(<rect x="2" y="4" width="6" height="8"/>
               <rect x="20" y="4" width="6" height="8"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "nested_clip_unclipped_sibling",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSiblingSurvivesFollowingEmptyClip) {
  const RendererBitmap actual =
      RenderNestedClipSiblingFixture(R"svg(<clipPath id="empty"/>)svg",
                                     R"svg(<rect x="2" y="4" width="6" height="8"/>
        <rect x="20" y="4" width="6" height="8" clip-path="url(#empty)"/>)svg");
  ASSERT_FALSE(actual.empty());
  ASSERT_EQ(actual.dimensions, Vector2i(32, 16));
  EXPECT_THAT(PixelAt(actual, 4, 8), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actual, 22, 8), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipSiblingReference(),
                                       "nested_clip_good_before_empty",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSiblingSurvivesPrecedingEmptyClip) {
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="empty"/>)svg",
      R"svg(<rect x="20" y="4" width="6" height="8" clip-path="url(#empty)"/>
        <rect x="2" y="4" width="6" height="8"/>)svg");
  ASSERT_FALSE(actual.empty());
  ASSERT_EQ(actual.dimensions, Vector2i(32, 16));
  EXPECT_THAT(PixelAt(actual, 4, 8), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actual, 22, 8), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipSiblingReference(),
                                       "nested_clip_good_after_empty",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSiblingSurvivesOverflowingChildReference) {
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="huge" clipPathUnits="userSpaceOnUse" transform="scale(1e200)">
        <rect width="6" height="8"/>
      </clipPath>)svg",
      R"svg(<rect x="2" y="4" width="6" height="8"/>
        <rect width="6" height="8" transform="scale(1e200)" clip-path="url(#huge)"/>)svg");
  ASSERT_FALSE(actual.empty());
  ASSERT_EQ(actual.dimensions, Vector2i(32, 16));
  EXPECT_THAT(PixelAt(actual, 4, 8), ElementsAre(32, 64, 96, 255));
  EXPECT_THAT(PixelAt(actual, 22, 8), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipSiblingReference(),
                                       "nested_clip_good_before_overflow",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSelfReferenceIntersectsAllChildren) {
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="left"><rect width="16" height="16"/></clipPath>)svg",
      R"svg(<rect x="2" y="4" width="6" height="8"/>
             <rect x="20" y="4" width="6" height="8"/>)svg",
      R"svg(clip-path="url(#left)")svg");
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipSiblingReference(),
                                       "nested_clip_self_intersection",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSelfAndChildReferencesBothApply) {
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="left"><rect width="16" height="16"/></clipPath>
             <clipPath id="middle"><rect y="4" width="32" height="8"/></clipPath>)svg",
      R"svg(<rect x="2" width="6" height="16" clip-path="url(#middle)"/>
             <rect x="20" width="6" height="16" clip-path="url(#middle)"/>)svg",
      R"svg(clip-path="url(#left)")svg");
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipSiblingReference(),
                                       "nested_clip_self_and_child_intersections",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSelfReferencePreservesOuterSibling) {
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="left"><rect width="16" height="16"/></clipPath>
             <clipPath id="group" clip-path="url(#left)">
               <rect x="2" y="4" width="6" height="8"/>
               <rect x="20" y="4" width="6" height="8"/>
             </clipPath>
             <clipPath id="nested" clip-path="url(#group)">
               <rect width="16" height="16"/><rect x="16" width="16" height="16"/>
             </clipPath>)svg",
      R"svg(<rect width="32" height="16" clip-path="url(#nested)"/>
             <rect x="20" y="4" width="6" height="8"/>)svg");
  const RendererBitmap expected =
      RenderNestedClipSiblingFixture("", R"svg(<rect x="2" y="4" width="6" height="8"/>
               <rect x="20" y="4" width="6" height="8"/>)svg");
  editor::tests::CompareBitmapToBitmap(actual, expected, "nested_clip_group_outer_sibling",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSelfEmptyReferenceRemainsEmptyWithValidChild) {
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="empty"/>)svg", R"svg(<rect x="2" y="4" width="6" height="8"/>)svg",
      R"svg(clip-path="url(#empty)")svg");
  ASSERT_FALSE(actual.empty());
  ASSERT_EQ(actual.dimensions, Vector2i(32, 16));
  EXPECT_THAT(PixelAt(actual, 4, 8), IsTransparent());
  EXPECT_THAT(PixelAt(actual, 22, 8), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipEmptyReference(),
                                       "nested_clip_self_empty_reference",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipSelfOverflowingReferenceRemainsEmptyWithValidChild) {
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="huge" clipPathUnits="userSpaceOnUse" transform="scale(1e200)">
        <rect width="6" height="8"/>
      </clipPath>)svg",
      R"svg(<rect x="2" y="4" width="6" height="8"/>)svg",
      R"svg(transform="scale(1e200)" clip-path="url(#huge)")svg");
  ASSERT_FALSE(actual.empty());
  ASSERT_EQ(actual.dimensions, Vector2i(32, 16));
  EXPECT_THAT(PixelAt(actual, 4, 8), IsTransparent());
  EXPECT_THAT(PixelAt(actual, 22, 8), IsTransparent());
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipEmptyReference(),
                                       "nested_clip_self_overflowing_reference",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipPathChainRendersIntersectionCorrectly) {
  std::string defs =
      R"svg(<clipPath id="c0"><rect x="2" y="4" width="6" height="8"/></clipPath>)svg";
  constexpr std::size_t kDepth = 24;
  for (std::size_t i = 1; i < kDepth; ++i) {
    defs += "<clipPath id=\"c" + std::to_string(i) + "\" clip-path=\"url(#c" +
            std::to_string(i - 1) +
            ")\"><rect x=\"0\" y=\"0\" width=\"32\" height=\"16\"/></clipPath>";
  }
  RecursionGuard::ScopedStatsForTesting stats;
  const RendererBitmap actual =
      RenderNestedClipSiblingFixture(defs, R"svg(<rect x="0" y="0" width="32" height="16"/>)svg",
                                     R"svg(clip-path="url(#c23)")svg");
  EXPECT_EQ(stats.stats().copiedEntries, 0u);
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipSiblingReference(),
                                       "nested_clip_chain_intersection",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipPathDiamondDagRendersBothBranches) {
  RecursionGuard::ScopedStatsForTesting stats;
  const RendererBitmap actual = RenderNestedClipSiblingFixture(
      R"svg(<clipPath id="shared"><rect x="0" y="4" width="32" height="8"/></clipPath>)svg",
      R"svg(<rect x="2" y="0" width="6" height="16" clip-path="url(#shared)"/>
             <rect x="20" y="0" width="6" height="16" clip-path="url(#shared)"/>)svg");
  EXPECT_EQ(stats.stats().copiedEntries, 0u);

  SVGDocument expectedDoc = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect x="2" y="4" width="6" height="8" fill="#204060"/>
      <rect x="20" y="4" width="6" height="8" fill="#204060"/>
    </svg>
  )svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDoc);
  const RendererBitmap expected = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(actual, expected, "nested_clip_diamond_dag",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NestedClipPathLongChainFailsClosedWithoutQuadraticCopies) {
  std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16"><defs>)svg";
  source += R"svg(<clipPath id="c0"><rect width="32" height="16"/></clipPath>)svg";
  constexpr std::size_t kDepth = 1000;
  for (std::size_t i = 1; i < kDepth; ++i) {
    source += "<clipPath id=\"c" + std::to_string(i) + "\" clip-path=\"url(#c" +
              std::to_string(i - 1) + ")\"><rect width=\"32\" height=\"16\"/></clipPath>";
  }
  source +=
      R"svg(</defs><rect width="32" height="16" fill="#204060" clip-path="url(#c999)"/></svg>)svg";

  SVGDocument document = ParseDocument(source);
  RecursionGuard::ScopedStatsForTesting stats;
  Renderer renderer;
  renderer.draw(document);
  EXPECT_EQ(stats.stats().copiedEntries, 0u);
  // Acyclic <clipPath> collection stops at kMaxClipPathDepth (64) and fails closed instead of
  // recursing through all 1000 levels.
  constexpr std::size_t kExpectedClipPathDepthCap = 64;
  EXPECT_EQ(stats.stats().addCount, kExpectedClipPathDepthCap);
  EXPECT_EQ(stats.stats().removeCount, kExpectedClipPathDepthCap - 1);

  const RendererBitmap actual = NormalizeSnapshot(renderer.takeSnapshot());
  editor::tests::CompareBitmapToBitmap(actual, RenderNestedClipEmptyReference(),
                                       "nested_clip_long_chain_surface_cap",
                                       editor::tests::PixelmatchIdentityParams());
}

// 20. Mask element
TEST(RendererPublicApiTest, MaskElement) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <defs>
          <mask id="m">
            <rect width="40" height="40" fill="white" />
            <rect x="10" y="10" width="20" height="20" fill="black" />
          </mask>
        </defs>
        <rect width="40" height="40" fill="green" mask="url(#m)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Outside the black hole (corner) - mask is white, so green should show.
  auto corner = PixelAt(snapshot, 2, 2);
  EXPECT_THAT(corner, Rgba(_, Gt(100), _, Gt(100)));

  // Inside the black hole (center) - mask is black, so content should be masked.
  auto center = PixelAt(snapshot, 20, 20);
  EXPECT_THAT(center, Rgba(_, _, _, Lt(corner[3])));  // More transparent than the corner
}

TEST(RendererPublicApiTest, MaskTypeAlphaUsesAlphaChannel) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="20" viewBox="0 0 40 20">
        <defs>
          <mask id="alpha" style="mask-type: alpha">
            <rect width="20" height="20" fill="black" />
          </mask>
          <mask id="luminance">
            <rect width="20" height="20" fill="black" />
          </mask>
        </defs>
        <rect width="20" height="20" fill="green" mask="url(#alpha)" />
        <rect x="20" width="20" height="20" fill="green" mask="url(#luminance)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  EXPECT_THAT(PixelAt(snapshot, 10, 10), ElementsAre(0, 128, 0, 255));
  EXPECT_THAT(PixelAt(snapshot, 30, 10), IsTransparent());
}

TEST(RendererPublicApiTest, RotatedMaskRegionClipsInLocalCoordinatesAndRestoresSibling) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="24" height="16" viewBox="0 0 24 16">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="8" height="16">
          <rect width="16" height="16" fill="white" />
        </mask>
      </defs>
      <g mask="url(#m)" transform="rotate(45 8 8)">
        <rect width="16" height="16" fill="green" />
      </g>
      <rect x="20" y="4" width="4" height="8" fill="blue" />
    </svg>
  )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(snapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(snapshot, 5, 5), ElementsAre(0, 128, 0, 255));
  EXPECT_THAT(PixelAt(snapshot, 11, 11), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 22, 8), ElementsAre(0, 0, 255, 255));
}

TEST(RendererPublicApiTest, RotatedMaskRegionPreservesNestedMasksAndParentClips) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="24" height="16" viewBox="0 0 24 16">
      <defs>
        <clipPath id="parent"><rect width="16" height="8" /></clipPath>
        <mask id="inner" maskUnits="userSpaceOnUse" x="0" y="0" width="16" height="16" mask-type="alpha">
          <rect width="16" height="16" fill="black" />
        </mask>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="8" height="16" mask-type="alpha">
          <rect width="16" height="16" fill="black" mask="url(#inner)" />
        </mask>
      </defs>
      <g clip-path="url(#parent)">
        <g mask="url(#m)" transform="rotate(45 8 8)">
          <rect width="16" height="16" fill="green" />
        </g>
      </g>
      <rect x="20" y="4" width="4" height="8" fill="blue" />
    </svg>
  )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(snapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(snapshot, 5, 5), ElementsAre(0, 128, 0, 255));
  EXPECT_THAT(PixelAt(snapshot, 3, 9), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 11, 11), IsTransparent());
  EXPECT_THAT(PixelAt(snapshot, 22, 8), ElementsAre(0, 0, 255, 255));
}

TEST(RendererPublicApiTest, RotatedMaskRegionClipsBitmapMaskContent) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="8" height="16" mask-type="alpha">
          <image width="16" height="16"
            href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR42mP4z8DwH4QZYAwAR8oH+Rq28akAAAAASUVORK5CYII=" />
        </mask>
      </defs>
      <g mask="url(#m)" transform="rotate(45 8 8)">
        <rect width="16" height="16" fill="green" />
      </g>
    </svg>
  )svg");
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(snapshot.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(snapshot, 5, 5), ElementsAre(0, 128, 0, 255));
  EXPECT_THAT(PixelAt(snapshot, 11, 11), IsTransparent());
}

TEST(RendererPublicApiTest, RotatedMaskRegionCoverageIsIndependentOfContentRepresentation) {
  const std::array<std::string_view, 2> maskContents = {
      R"svg(<rect x="-64" y="-64" width="128" height="128" fill="white" />)svg",
      R"svg(<image x="-64" y="-64" width="128" height="128"
        href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAAC0lEQVR4nGP4DwQACfsD/fteaysAAAAASUVORK5CYII=" />)svg"};
  std::array<RendererBitmap, 2> snapshots;
  for (std::size_t i = 0; i < maskContents.size(); ++i) {
    const std::string svg = std::string(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">
        <defs>
          <mask id="m" maskUnits="userSpaceOnUse" x="4" y="4" width="16" height="12" mask-type="alpha">
    )svg") + std::string(maskContents[i]) +
                            R"svg(
          </mask>
        </defs>
        <g mask="url(#m)" transform="rotate(17 12 12) translate(0.25 0.125)">
          <rect x="-64" y="-64" width="128" height="128" fill="green" />
        </g>
      </svg>
    )svg";
    SVGDocument document = ParseDocument(svg);
    Renderer renderer;
    renderer.draw(document);
    snapshots[i] = NormalizeSnapshot(renderer.takeSnapshot());
    ASSERT_THAT(snapshots[i].empty(), testing::IsFalse());
    EXPECT_THAT(PixelAt(snapshots[i], 12, 10), ElementsAre(0, 128, 0, 255));
  }
  editor::tests::CompareBitmapToBitmap(snapshots[0], snapshots[1], "rotated-mask-content-coverage",
                                       editor::tests::PixelmatchIdentityParams());
}

namespace {

RendererBitmap RenderRotatedMaskContent(std::string_view maskContent) {
  const std::string source = std::string(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">
      <defs>
        <mask id="inner" maskUnits="userSpaceOnUse" x="-64" y="-64" width="128" height="128"
              mask-type="alpha">
          <rect x="-64" y="-64" width="128" height="128" fill="white"/>
        </mask>
        <mask id="m" maskUnits="userSpaceOnUse" x="4" y="4" width="16" height="12"
              mask-type="alpha">
  )svg") + std::string(maskContent) +
                             R"svg(
        </mask>
      </defs>
      <g mask="url(#m)" transform="rotate(17 12 12) translate(0.25 0.125)">
        <rect x="-64" y="-64" width="128" height="128" fill="green"/>
      </g>
    </svg>
  )svg";
  SVGDocument document = ParseDocument(source);
  Renderer renderer;
  renderer.draw(document);
  return NormalizeSnapshot(renderer.takeSnapshot());
}

}  // namespace

TEST(RendererPublicApiTest, RotatedMaskRegionIntersectsOpaqueOverlapsOnce) {
  const auto single = RenderRotatedMaskContent(
      R"svg(<rect x="-64" y="-64" width="128" height="128" fill="white"/>)svg");
  const auto duplicated = RenderRotatedMaskContent(R"svg(
      <rect x="-64" y="-64" width="128" height="128" fill="white"/>
      <rect x="-64" y="-64" width="128" height="128" fill="white"/>
  )svg");
  ASSERT_THAT(single.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(single, 12, 10), ElementsAre(0, 128, 0, 255));
  editor::tests::CompareBitmapToBitmap(duplicated, single, "mask-region-opaque-overlaps",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RotatedMaskRegionIntersectsIsolatedGroupOnce) {
  const auto flat = RenderRotatedMaskContent(
      R"svg(<rect x="-64" y="-64" width="128" height="128" fill="white" fill-opacity="0.4"/>)svg");
  const auto isolated = RenderRotatedMaskContent(R"svg(
      <g opacity="0.4"><rect x="-64" y="-64" width="128" height="128" fill="white"/></g>
  )svg");
  ASSERT_THAT(flat.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(flat, 12, 10), Rgba(_, _, _, testing::Gt(80)));
  editor::tests::CompareBitmapToBitmap(isolated, flat, "mask-region-isolated-group",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RotatedMaskRegionIntersectsNestedMaskOnce) {
  const auto flat = RenderRotatedMaskContent(
      R"svg(<rect x="-64" y="-64" width="128" height="128" fill="white"/>)svg");
  const auto nested = RenderRotatedMaskContent(R"svg(
      <g mask="url(#inner)"><rect x="-64" y="-64" width="128" height="128" fill="white"/></g>
  )svg");
  ASSERT_THAT(flat.empty(), testing::IsFalse());
  EXPECT_THAT(PixelAt(flat, 12, 10), ElementsAre(0, 128, 0, 255));
  editor::tests::CompareBitmapToBitmap(nested, flat, "mask-region-nested-mask",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, MaskCompositeAppliesParentClipOnceAndRestoresSiblingClip) {
  for (int angle : {0, 17}) {
    SCOPED_TRACE(angle);
    std::array<RendererBitmap, 2> snapshots;
    for (bool masked : {false, true}) {
      const std::string source = std::string(R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">
          <defs>
            <clipPath id="parent"><circle cx="12.25" cy="12.125" r="8.5"/></clipPath>
            <mask id="m" maskUnits="userSpaceOnUse" x="-64" y="-64" width="128"
                  height="128" mask-type="alpha">
              <rect x="-64" y="-64" width="128" height="128" fill="white"/>
            </mask>
          </defs>
          <g transform="rotate()svg") +
                                 std::to_string(angle) + R"svg( 12 12)">
            <g clip-path="url(#parent)">
              <g )svg" + (masked ? "mask=\"url(#m)\"" : "") +
                                 R"svg(>
                <rect x="-64" y="-64" width="128" height="128" fill="green"/>
              </g>
              <rect x="0" y="0" width="5" height="24" fill="red"/>
            </g>
          </g>
        </svg>
      )svg";
      SVGDocument document = ParseDocument(source);
      Renderer renderer;
      renderer.draw(document);
      snapshots[masked] = NormalizeSnapshot(renderer.takeSnapshot());
    }
    ASSERT_THAT(snapshots[0].empty(), testing::IsFalse());
    EXPECT_THAT(PixelAt(snapshots[0], 12, 12), ElementsAre(0, 128, 0, 255));
    editor::tests::CompareBitmapToBitmap(snapshots[1], snapshots[0], "mask-parent-clip-once",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, LinearRgbMaskConvertsStraightColorBeforeApplyingAlpha) {
  for (bool replaySnapshot : {false, true}) {
    SCOPED_TRACE(replaySnapshot ? "snapshot" : "document");
    SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="8" viewBox="0 0 40 8">
        <defs color-interpolation="linearRGB">
          <mask maskContentUnits="objectBoundingBox" id="linear"><rect width="1" height="1" fill="#808080" opacity="0.5" /></mask>
          <mask maskContentUnits="objectBoundingBox" id="srgb" color-interpolation="sRGB"><rect width="1" height="1" fill="#808080" opacity="0.5" /></mask>
          <mask maskContentUnits="objectBoundingBox" id="alpha" mask-type="alpha"><rect width="1" height="1" fill="#808080" opacity="0.5" /></mask>
          <mask maskContentUnits="objectBoundingBox" id="transparent"><rect width="1" height="1" fill="#808080" opacity="0" /></mask>
          <mask maskContentUnits="objectBoundingBox" id="auto" color-interpolation="auto"><rect width="1" height="1" fill="#808080" opacity="0.5" /></mask>
        </defs>
        <rect width="8" height="8" fill="white" mask="url(#linear)" />
        <rect x="8" width="8" height="8" fill="white" mask="url(#srgb)" />
        <rect x="16" width="8" height="8" fill="white" mask="url(#alpha)" />
        <rect x="24" width="8" height="8" fill="white" mask="url(#transparent)" />
        <rect x="32" width="8" height="8" fill="white" mask="url(#auto)" />
      </svg>
    )svg");
    Renderer renderer;
    if (replaySnapshot) {
      RendererDriver driver(renderer);
      const RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
      driver.draw(snapshot);
    } else {
      renderer.draw(document);
    }
    const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
    ASSERT_THAT(snapshot.empty(), testing::IsFalse());
    EXPECT_THAT(PixelAt(snapshot, 4, 4), Rgba(_, _, _, AllOf(testing::Ge(27), testing::Le(29))));
    EXPECT_THAT(PixelAt(snapshot, 12, 4), Rgba(_, _, _, AllOf(testing::Ge(63), testing::Le(65))));
    EXPECT_THAT(PixelAt(snapshot, 20, 4), Rgba(_, _, _, AllOf(testing::Ge(127), testing::Le(129))));
    EXPECT_THAT(PixelAt(snapshot, 28, 4), IsTransparent());
    EXPECT_THAT(PixelAt(snapshot, 36, 4), Rgba(_, _, _, AllOf(testing::Ge(63), testing::Le(65))));
  }
}

TEST(RendererPublicApiTest, LinearRgbMaskUsesTransferToeAndChromaticLuminance) {
  for (bool replaySnapshot : {false, true}) {
    SCOPED_TRACE(replaySnapshot ? "snapshot" : "document");
    SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="8">
        <defs color-interpolation="linearRGB">
          <mask id="toe" maskContentUnits="objectBoundingBox">
            <rect width="1" height="1" fill="#0a0a0a" />
          </mask>
          <mask id="chromatic" maskContentUnits="objectBoundingBox">
            <rect width="1" height="1" fill="#804020" opacity="0.5" />
          </mask>
        </defs>
        <rect width="8" height="8" fill="white" mask="url(#toe)" />
        <rect x="8" width="8" height="8" fill="white" mask="url(#chromatic)" />
      </svg>
    )svg");
    Renderer renderer;
    if (replaySnapshot) {
      RendererDriver driver(renderer);
      const RenderSnapshot commands = driver.captureRenderSnapshot(document);
      driver.draw(commands);
    } else {
      renderer.draw(document);
    }
    const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
    ASSERT_THAT(snapshot.empty(), testing::IsFalse());
    EXPECT_THAT(PixelAt(snapshot, 4, 4), Rgba(_, _, _, 1));
    EXPECT_THAT(PixelAt(snapshot, 12, 4), Rgba(_, _, _, AllOf(testing::Ge(10), testing::Le(12))));
  }
}

// 21. Mix-blend-mode triggers isolated layer
TEST(RendererPublicApiTest, MixBlendModeIsolatedLayer) {
  // Use cyan (#00ffff) over yellow (#ffff00) with multiply blend.
  // multiply(yellow, cyan) = (#00, #ff, #00) = green.
  // Without blend-mode (normal compositing), the result would be cyan.
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="30" height="30" viewBox="0 0 30 30">
        <rect width="30" height="30" fill="#ffff00" />
        <rect width="30" height="30" fill="#00ffff" style="mix-blend-mode: multiply" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // multiply(#ffff00, #00ffff) = #00ff00 (green)
  auto px = PixelAt(snapshot, 15, 15);
  EXPECT_THAT(px, Rgba(Lt(30), Gt(200), Lt(30), _));
}

// 22. Visibility hidden - element should not appear
TEST(RendererPublicApiTest, VisibilityHidden) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20" viewBox="0 0 20 20">
        <rect width="20" height="20" fill="red" visibility="hidden" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Hidden element should not render - pixel should be transparent.
  auto px = PixelAt(snapshot, 10, 10);
  EXPECT_THAT(px, IsTransparent());
}

// 23. Display none - element and children should not appear
TEST(RendererPublicApiTest, DisplayNone) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20" viewBox="0 0 20 20">
        <g display="none">
          <rect width="20" height="20" fill="blue" />
        </g>
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  auto px = PixelAt(snapshot, 10, 10);
  EXPECT_THAT(px, IsTransparent());
}

// 24. Gradient with gradient-transform exercises resolveGradientTransform
TEST(RendererPublicApiTest, GradientWithTransform) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <defs>
          <linearGradient id="g" x1="0" y1="0" x2="1" y2="0"
                          gradientTransform="rotate(90 0.5 0.5)">
            <stop offset="0" stop-color="red" />
            <stop offset="1" stop-color="blue" />
          </linearGradient>
        </defs>
        <rect width="40" height="40" fill="url(#g)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Because of 90-degree rotation, the gradient should go top to bottom.
  auto top = PixelAt(snapshot, 20, 1);
  auto bottom = PixelAt(snapshot, 20, 38);
  // Top should be more red, bottom more blue.
  EXPECT_THAT(top, Rgba(Gt(bottom[0]), _, Lt(bottom[2]), _));
}

// 25. Path element (exercises drawPath code path)
TEST(RendererPublicApiTest, PathElement) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <path d="M5,5 L35,5 L35,35 L5,35 Z" fill="#ff8800" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Inside the path should be orange.
  auto inside = PixelAt(snapshot, 20, 20);
  EXPECT_THAT(inside, Rgba(Gt(200), Gt(100), _, _));
}

// 26. Gradient userSpaceOnUse exercises non-objectBoundingBox branch
TEST(RendererPublicApiTest, GradientUserSpaceOnUse) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">
        <defs>
          <linearGradient id="gu" x1="0" y1="0" x2="40" y2="0"
                          gradientUnits="userSpaceOnUse">
            <stop offset="0" stop-color="cyan" />
            <stop offset="1" stop-color="magenta" />
          </linearGradient>
        </defs>
        <rect width="40" height="40" fill="url(#gu)" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // Left edge should be cyan (R=0, G=255, B=255).
  auto left = PixelAt(snapshot, 1, 20);
  EXPECT_THAT(left, Rgba(Lt(50), Gt(200), Gt(200), _));

  // Right edge should be magenta (R=255, G=0, B=255).
  auto right = PixelAt(snapshot, 38, 20);
  EXPECT_THAT(right, Rgba(Gt(200), _, Gt(200), _));
}

// 27. Stroke with path (exercises stroke on drawPath, not drawRect)
TEST(RendererPublicApiTest, StrokeOnPath) {
  SVGDocument document = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="50" height="50" viewBox="0 0 50 50">
        <path d="M10,25 L40,25" fill="none" stroke="#ff0000" stroke-width="6"
              stroke-linecap="square" />
      </svg>
    )svg");

  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap snapshot = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(snapshot.empty());

  // On the line at y=25 should be red.
  auto onLine = PixelAt(snapshot, 25, 25);
  EXPECT_THAT(onLine, Rgba(Gt(200), _, _, Gt(200)));

  // Far from the line should be transparent.
  auto farAway = PixelAt(snapshot, 25, 5);
  EXPECT_THAT(farAway, IsTransparent());
}

// A warm renderer that has already drawn a document must reflect edits to a context element's
// stroke or fill paint (pattern, gradient, or solid) inside shared markers using `context-stroke`
// or `context-fill`.
TEST(RendererPublicApiTest, WarmRendererUpdatesSharedMarkerContextPaintAfterEdit) {
  struct ContextPaintEditCase {
    std::string_view name;
    std::string_view markerFillAttr;
    std::string_view editedAttr;
    std::string_view initialPaint;
    std::string_view secondPaint;
    std::string_view updatedPaint;
  };
  const std::array<ContextPaintEditCase, 6> cases = {{
      {"context_stroke_pattern_to_pattern", "context-stroke", "stroke", "url(#p)", "url(#q)",
       "url(#q)"},
      {"context_stroke_pattern_to_gradient", "context-stroke", "stroke", "url(#p)", "url(#q)",
       "url(#g)"},
      {"context_stroke_pattern_to_solid", "context-stroke", "stroke", "url(#p)", "url(#q)",
       "#20a040"},
      {"context_stroke_solid_to_pattern", "context-stroke", "stroke", "#d02020", "url(#q)",
       "url(#q)"},
      {"context_fill_pattern_to_pattern", "context-fill", "fill", "url(#p)", "url(#q)", "url(#q)"},
      {"context_fill_gradient_to_pattern", "context-fill", "fill", "url(#g)", "url(#q)", "url(#q)"},
  }};

  const auto buildSvg = [](const ContextPaintEditCase& testCase, std::string_view firstPaint) {
    std::string svg;
    svg.append(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
        <defs>
          <pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
            <rect width="8" height="8" fill="#d02020"/>
            <rect width="4" height="4" fill="#ffe040"/>
          </pattern>
          <pattern id="q" width="8" height="8" patternUnits="userSpaceOnUse">
            <rect width="8" height="8" fill="#2040d0"/>
            <rect x="4" y="4" width="4" height="4" fill="#40e0ff"/>
          </pattern>
          <linearGradient id="g" x1="0" y1="0" x2="1" y2="0">
            <stop offset="0" stop-color="#20c060"/>
            <stop offset="1" stop-color="#9020c0"/>
          </linearGradient>
          <marker id="m" markerWidth="10" markerHeight="10" refX="5" refY="5"
                  markerUnits="userSpaceOnUse">
            <rect width="10" height="10" fill=")svg");
    svg.append(testCase.markerFillAttr);
    svg.append(R"svg("/>
          </marker>
        </defs>
        <path id="first" d="M 16 14 L 88 24" stroke-width="6" )svg");
    svg.append(testCase.editedAttr);
    svg.append("=\"");
    svg.append(firstPaint);
    svg.append(R"svg(" marker-end="url(#m)"/>
        <path id="second" d="M 16 46 L 88 56" stroke-width="6" )svg");
    svg.append(testCase.editedAttr);
    svg.append("=\"");
    svg.append(testCase.secondPaint);
    svg.append(R"svg(" marker-end="url(#m)"/>
      </svg>)svg");
    return svg;
  };

  for (const ContextPaintEditCase& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    SVGDocument warmDoc = ParseDocument(buildSvg(testCase, testCase.initialPaint));
    Renderer warmRenderer;
    warmRenderer.draw(warmDoc);
    warmRenderer.draw(warmDoc);
    const RendererBitmap beforeEdit = NormalizeSnapshot(warmRenderer.takeSnapshot());

    auto first = warmDoc.querySelector("#first");
    ASSERT_THAT(first, testing::Optional(_));
    first->setAttribute(testCase.editedAttr, testCase.updatedPaint);
    warmRenderer.draw(warmDoc);
    const RendererBitmap afterEdit = NormalizeSnapshot(warmRenderer.takeSnapshot());

    EXPECT_THAT(PixelAt(beforeEdit, 88, 24), testing::Not(IsTransparent()));
    EXPECT_THAT(PixelAt(afterEdit, 88, 24), testing::Not(IsTransparent()));
    EXPECT_THAT(PixelAt(afterEdit, 88, 24), testing::Ne(PixelAt(beforeEdit, 88, 24)));

    SVGDocument freshDoc = ParseDocument(buildSvg(testCase, testCase.updatedPaint));
    Renderer freshRenderer;
    freshRenderer.draw(freshDoc);

    std::string caseName = "warm_marker_";
    caseName.append(testCase.name);
    editor::tests::CompareBitmapToBitmap(afterEdit, freshRenderer.takeSnapshot(), caseName,
                                         editor::tests::PixelmatchIdentityParams());
  }

  // Also cover `<line>` with default `markerUnits="strokeWidth"` and `objectBoundingBox`
  // patterns across shared `context-stroke` markers.
  {
    const auto buildLineSvg = [](std::string_view firstStroke) {
      std::string svg;
      svg.append(R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
          <defs>
            <pattern id="p" width="0.5" height="0.5" patternUnits="objectBoundingBox">
              <rect width="64" height="64" fill="#d02020"/>
              <rect width="4" height="4" fill="#ffe040"/>
            </pattern>
            <pattern id="q" width="0.5" height="0.5" patternUnits="objectBoundingBox">
              <rect width="64" height="64" fill="#2040d0"/>
              <rect x="4" y="4" width="4" height="4" fill="#40e0ff"/>
            </pattern>
            <marker id="m" markerWidth="4" markerHeight="4" refX="2" refY="2">
              <rect width="4" height="4" fill="context-stroke"/>
            </marker>
          </defs>
          <line id="first" x1="16" y1="14" x2="88" y2="24" stroke=")svg");
      svg.append(firstStroke);
      svg.append(R"svg(" stroke-width="4" marker-end="url(#m)"/>
          <line id="second" x1="16" y1="46" x2="88" y2="56" stroke="url(#q)"
                stroke-width="4" marker-end="url(#m)"/>
        </svg>)svg");
      return svg;
    };

    SVGDocument warmDoc = ParseDocument(buildLineSvg("url(#p)"));
    Renderer warmRenderer;
    warmRenderer.draw(warmDoc);
    warmRenderer.draw(warmDoc);
    const RendererBitmap beforeEdit = NormalizeSnapshot(warmRenderer.takeSnapshot());

    auto first = warmDoc.querySelector("#first");
    ASSERT_THAT(first, testing::Optional(_));
    first->setAttribute("stroke", "url(#q)");
    warmRenderer.draw(warmDoc);
    const RendererBitmap afterEdit = NormalizeSnapshot(warmRenderer.takeSnapshot());

    EXPECT_THAT(PixelAt(beforeEdit, 88, 24), testing::Not(IsTransparent()));
    EXPECT_THAT(PixelAt(afterEdit, 88, 24), testing::Not(IsTransparent()));
    EXPECT_THAT(PixelAt(afterEdit, 88, 24), testing::Ne(PixelAt(beforeEdit, 88, 24)));

    SVGDocument freshDoc = ParseDocument(buildLineSvg("url(#q)"));
    Renderer freshRenderer;
    freshRenderer.draw(freshDoc);

    editor::tests::CompareBitmapToBitmap(afterEdit, freshRenderer.takeSnapshot(),
                                         "warm_marker_line_stroke_width_obb_pattern",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, NegativeStrokeWidthPresentationAttributeRendersAsInitialOnePx) {
  const auto renderSvg = [](std::string_view svg) {
    SVGDocument document = ParseDocument(svg);
    Renderer renderer;
    renderer.draw(document);
    return NormalizeSnapshot(renderer.takeSnapshot());
  };

  // A negative presentation attribute renders like stroke-width="1", with or without an ancestor
  // stroke-width.
  const RendererBitmap negativeAttr = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <rect x="20" y="20" width="60" height="60" fill="none" stroke="red" stroke-width="-20"/>
      </svg>
    )svg");
  const RendererBitmap initialOnePx = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <rect x="20" y="20" width="60" height="60" fill="none" stroke="red" stroke-width="1"/>
      </svg>
    )svg");
  const RendererBitmap inheritedAttrFivePx = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <g stroke-width="5">
          <rect x="20" y="20" width="60" height="60" fill="none" stroke="red" stroke-width="-20"/>
        </g>
      </svg>
    )svg");
  const RendererBitmap inheritedCssFivePx = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <g stroke-width="5">
          <rect x="20" y="20" width="60" height="60" fill="none" stroke="red" style="stroke-width: -20"/>
        </g>
      </svg>
    )svg");
  const RendererBitmap explicitFivePx = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <g stroke-width="5">
          <rect x="20" y="20" width="60" height="60" fill="none" stroke="red" stroke-width="5"/>
        </g>
      </svg>
    )svg");

  ASSERT_FALSE(negativeAttr.empty());
  // A 1px stroke centered on integer y=20 covers half of pixel row 20 (alpha ~128).
  EXPECT_THAT(PixelAt(negativeAttr, 50, 20), Rgba(Gt(200), Lt(50), Lt(50), Gt(100)));
  editor::tests::CompareBitmapToBitmap(negativeAttr, initialOnePx,
                                       "negative_stroke_width_attr_matches_initial_1px",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(inheritedAttrFivePx, initialOnePx,
                                       "negative_stroke_width_attr_overrides_parent_5px",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(inheritedCssFivePx, explicitFivePx,
                                       "negative_stroke_width_css_inherits_parent_5px",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTests, CssTransformFunctionListMatchesSvgAttributeOrder) {
  struct Case {
    std::string_view label;
    std::string_view cssTransform;
    std::string_view svgTransform;
    int probeX;
    int probeY;
  };
  // Use a translated group so the transformed shape stays cleanly inside the 64x64 viewport.
  constexpr std::array<Case, 3> kCases = {{
      {"rotate_scale", "rotate(90deg) scale(2, 1)", "rotate(90) scale(2, 1)", 26, 48},
      {"matrix_scale", "matrix(1, 0, 0, 1, 10, 0) scale(2, 1)",
       "matrix(1, 0, 0, 1, 10, 0) scale(2, 1)", 44, 34},
      {"skewx_skewy", "skewX(45deg) skewY(45deg)", "skewX(45) skewY(45)", 48, 42},
  }};

  const auto renderSvg = [](std::string_view attrText) {
    std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
          <rect width="64" height="64" fill="#ffffff"/>
          <g transform="translate(32, 32)">
            <rect x="0" y="0" width="10" height="8" fill="#2050d0" )svg";
    source.append(attrText);
    source.append(R"svg(/>
          </g>
        </svg>)svg");
    SVGDocument document = ParseDocument(source);
    Renderer renderer;
    renderer.draw(document);
    return NormalizeSnapshot(renderer.takeSnapshot());
  };

  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.label);
    const RendererBitmap cssBitmap =
        renderSvg("style=\"transform: " + std::string(testCase.cssTransform) + "\"");
    const RendererBitmap attrBitmap =
        renderSvg("transform=\"" + std::string(testCase.svgTransform) + "\"");
    EXPECT_THAT(PixelAt(cssBitmap, testCase.probeX, testCase.probeY),
                testing::Eq(std::array<uint8_t, 4>{0x20, 0x50, 0xd0, 0xff}));
    editor::tests::CompareBitmapToBitmap(cssBitmap, attrBitmap,
                                         "css_transform_list_order_" + std::string(testCase.label),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererPublicApiTest, ChildDeclaredValuePrecedesHigherSpecificityParent) {
  const auto renderSvg = [](std::string_view svg) {
    SVGDocument document = ParseDocument(svg);
    Renderer renderer;
    renderer.draw(document);
    return NormalizeSnapshot(renderer.takeSnapshot());
  };

  // Unrepaired inherited property (stroke-width): child presentation attribute beats parent inline
  // style.
  const RendererBitmap actualStroke = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <g style="stroke-width:10">
          <rect x="20" y="20" width="60" height="60" fill="none" stroke="black" stroke-width="2"/>
        </g>
      </svg>
    )svg");
  const RendererBitmap expectedStroke = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <rect x="20" y="20" width="60" height="60" fill="none" stroke="black" stroke-width="2"/>
      </svg>
    )svg");
  editor::tests::CompareBitmapToBitmap(actualStroke, expectedStroke,
                                       "child_stroke_width_beats_parent_style",
                                       editor::tests::PixelmatchIdentityParams());

  // Unrepaired inherited property (visibility): child presentation attribute beats parent inline
  // style.
  const RendererBitmap actualVisibility = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <g style="visibility:hidden">
          <rect x="20" y="20" width="60" height="60" fill="red" visibility="visible"/>
        </g>
      </svg>
    )svg");
  const RendererBitmap expectedVisibility = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <rect x="20" y="20" width="60" height="60" fill="red" visibility="visible"/>
      </svg>
    )svg");
  editor::tests::CompareBitmapToBitmap(actualVisibility, expectedVisibility,
                                       "child_visibility_beats_parent_style",
                                       editor::tests::PixelmatchIdentityParams());

  // Previously repaired inherited property (fill): continues to keep child value over parent
  // inline style without per-property repair.
  const RendererBitmap actualFill = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <g style="fill:blue">
          <rect x="20" y="20" width="60" height="60" fill="green"/>
        </g>
      </svg>
    )svg");
  const RendererBitmap expectedFill = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <rect x="20" y="20" width="60" height="60" fill="green"/>
      </svg>
    )svg");
  editor::tests::CompareBitmapToBitmap(actualFill, expectedFill, "child_fill_beats_parent_style",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RenderElementResolvesUnitBearingStrokeWidth) {
  const auto renderTarget = [](std::string_view svg) {
    SVGDocument document = ParseDocument(svg);
    const std::optional<SVGElement> target = document.querySelector("#target");
    EXPECT_TRUE(target.has_value());
    Renderer renderer;
    return NormalizeSnapshot(renderer.renderElement(*target, Vector2i(80, 80)).bitmap());
  };

  const RendererBitmap emBitmap = renderTarget(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <rect id="target" x="30" y="30" width="40" height="40"
              fill="none" stroke="red" font-size="10" stroke-width="2em"/>
      </svg>
    )svg");
  const RendererBitmap pxBitmap = renderTarget(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
        <rect id="target" x="30" y="30" width="40" height="40"
              fill="none" stroke="red" font-size="10" stroke-width="20px"/>
      </svg>
    )svg");

  ASSERT_FALSE(emBitmap.empty());
  editor::tests::CompareBitmapToBitmap(emBitmap, pxBitmap,
                                       "render_element_stroke_width_em_matches_px",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, NegativeStrokeDasharrayCssDoesNotOverwriteValidDashedStroke) {
  const auto renderSvg = [](std::string_view svg) {
    SVGDocument document = ParseDocument(svg);
    Renderer renderer;
    renderer.draw(document);
    return NormalizeSnapshot(renderer.takeSnapshot());
  };

  const RendererBitmap validDashed = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="40" viewBox="0 0 100 40">
        <line x1="10" y1="20" x2="90" y2="20" stroke="red" stroke-width="6"
              stroke-dasharray="10 10"/>
      </svg>
    )svg");
  const RendererBitmap solid = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="40" viewBox="0 0 100 40">
        <line x1="10" y1="20" x2="90" y2="20" stroke="red" stroke-width="6"/>
      </svg>
    )svg");
  const RendererBitmap negativeInlineCss = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="40" viewBox="0 0 100 40">
        <style>line { stroke-dasharray: 10 10; }</style>
        <line x1="10" y1="20" x2="90" y2="20" stroke="red" stroke-width="6"
              style="stroke-dasharray: 10 -5"/>
      </svg>
    )svg");
  const RendererBitmap negativeHigherSpecificityRule = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="40" viewBox="0 0 100 40">
        <style>
          line { stroke-dasharray: 10 10; }
          #target { stroke-dasharray: -5 10; }
        </style>
        <line id="target" x1="10" y1="20" x2="90" y2="20" stroke="red" stroke-width="6"/>
      </svg>
    )svg");
  const RendererBitmap negativeInheritedAttr = renderSvg(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="40" viewBox="0 0 100 40">
        <g stroke-dasharray="10 10">
          <line x1="10" y1="20" x2="90" y2="20" stroke="red" stroke-width="6"
                stroke-dasharray="10 -5"/>
        </g>
      </svg>
    )svg");

  ASSERT_FALSE(validDashed.empty());
  // Dash covers x in [10, 20), gap covers x in [20, 30).
  EXPECT_THAT(PixelAt(negativeInlineCss, 15, 20), Rgba(Gt(200), Lt(50), Lt(50), Gt(200)));
  EXPECT_THAT(PixelAt(negativeInlineCss, 25, 20), Rgba(Lt(5), Lt(5), Lt(5), Lt(5)));
  editor::tests::CompareBitmapToBitmap(negativeInlineCss, validDashed,
                                       "negative_stroke_dasharray_inline_css_preserves_rule",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      negativeHigherSpecificityRule, validDashed,
      "negative_stroke_dasharray_higher_specificity_preserves_rule",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(negativeInheritedAttr, solid,
                                       "negative_stroke_dasharray_attr_applies_initial",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, CustomEntityNearStartOfLargeSvgRendersGreen) {
  std::string largeSvg =
      "<!DOCTYPE svg [\n"
      "  <!ENTITY ns_svg \"http://www.w3.org/2000/svg\">\n"
      "  <!ENTITY fill_color \"green\">\n"
      "]>\n"
      "<svg xmlns=\"&ns_svg;\" width=\"16\" height=\"16\" viewBox=\"0 0 16 16\">\n"
      "  <rect width=\"16\" height=\"16\" fill=\"&fill_color;\"/>\n"
      "  <!-- ";
  largeSvg.append(100 * 1024, 'x');
  largeSvg += " -->\n</svg>\n";

  SVGDocument document = ParseDocument(largeSvg);
  Renderer renderer;
  renderer.draw(document);
  const RendererBitmap bitmap = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_FALSE(bitmap.empty());

  SVGDocument expectedDocument = ParseDocument(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">
        <rect width="16" height="16" fill="green"/>
      </svg>
    )svg");
  Renderer expectedRenderer;
  expectedRenderer.draw(expectedDocument);
  const RendererBitmap expectedBitmap = NormalizeSnapshot(expectedRenderer.takeSnapshot());
  ASSERT_FALSE(expectedBitmap.empty());

  editor::tests::CompareBitmapToBitmap(bitmap, expectedBitmap,
                                       "custom_entity_near_start_of_large_svg_renders_green",
                                       editor::tests::PixelmatchIdentityParams());
}

RendererBitmap MakeTransparentStrip(Vector2i size) {
  RendererBitmap strip;
  strip.dimensions = size;
  strip.rowBytes = static_cast<std::size_t>(size.x) * 4u;
  strip.alphaType = AlphaType::Unpremultiplied;
  strip.pixels.resize(strip.rowBytes * static_cast<std::size_t>(size.y), 0u);
  return strip;
}

void ExpectAllCropEdgesUnclipped(const RendererBitmap& bitmap, std::string_view labelPrefix) {
  ASSERT_THAT(bitmap.dimensions.x, Gt(2));
  ASSERT_THAT(bitmap.dimensions.y, Gt(2));
  const int width = bitmap.dimensions.x;
  const int height = bitmap.dimensions.y;
  const RendererBitmap verticalTransparent = MakeTransparentStrip(Vector2i(1, height));
  const RendererBitmap horizontalTransparent = MakeTransparentStrip(Vector2i(width, 1));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(bitmap, Vector2i(0, 0), Vector2i(1, height)), verticalTransparent,
      std::string(labelPrefix) + "_left_edge", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(bitmap, Vector2i(width - 1, 0), Vector2i(1, height)),
      verticalTransparent, std::string(labelPrefix) + "_right_edge",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(bitmap, Vector2i(0, 0), Vector2i(width, 1)), horizontalTransparent,
      std::string(labelPrefix) + "_top_edge", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(bitmap, Vector2i(0, height - 1), Vector2i(width, 1)),
      horizontalTransparent, std::string(labelPrefix) + "_bottom_edge",
      editor::tests::PixelmatchIdentityParams());
}

void ExpectNoFullDocumentInkOutsideCrop(std::string_view svgSource, const Box2d& cropBounds,
                                        std::string_view labelPrefix) {
  SVGDocument document = ParseDocument(svgSource);
  Renderer renderer;
  renderer.draw(document);
  RendererBitmap outsideOnly = NormalizeSnapshot(renderer.takeSnapshot());
  ASSERT_THAT(outsideOnly.empty(), testing::IsFalse());

  const int width = outsideOnly.dimensions.x;
  const int height = outsideOnly.dimensions.y;
  const int minX = std::clamp(static_cast<int>(std::floor(cropBounds.topLeft.x)) - 1, 0, width);
  const int maxX = std::clamp(static_cast<int>(std::ceil(cropBounds.bottomRight.x)) + 1, 0, width);
  const int minY = std::clamp(static_cast<int>(std::floor(cropBounds.topLeft.y)) - 1, 0, height);
  const int maxY = std::clamp(static_cast<int>(std::ceil(cropBounds.bottomRight.y)) + 1, 0, height);
  for (int y = minY; y < maxY; ++y) {
    const std::size_t rowOffset = static_cast<std::size_t>(y) * outsideOnly.rowBytes;
    for (int x = minX; x < maxX; ++x) {
      const std::size_t offset = rowOffset + static_cast<std::size_t>(x) * 4u;
      outsideOnly.pixels[offset + 0] = 0;
      outsideOnly.pixels[offset + 1] = 0;
      outsideOnly.pixels[offset + 2] = 0;
      outsideOnly.pixels[offset + 3] = 0;
    }
  }
  editor::tests::CompareBitmapToBitmap(outsideOnly, MakeTransparentStrip(outsideOnly.dimensions),
                                       std::string(labelPrefix) + "_outside_crop_unclipped",
                                       editor::tests::PixelmatchIdentityParams());
}

Vector2i ComputeExpectedElementImageSize(const Box2d& cropBounds, Vector2i maxSizePx) {
  const double scale = std::min(static_cast<double>(maxSizePx.x) / cropBounds.width(),
                                static_cast<double>(maxSizePx.y) / cropBounds.height());
  const int width =
      std::clamp(static_cast<int>(std::ceil(cropBounds.width() * scale)), 1, maxSizePx.x);
  const int height =
      std::clamp(static_cast<int>(std::ceil(cropBounds.height() * scale)), 1, maxSizePx.y);
  return Vector2i(width, height);
}

RendererBitmap RenderFullDocumentRegion(std::string_view svgSource, const Box2d& region,
                                        Vector2i sizePx) {
  SVGDocument document = ParseDocument(svgSource);
  SVGSVGElement root = document.svgElement();
  root.setViewBox(region.topLeft.x, region.topLeft.y, region.width(), region.height());
  root.setWidth(Lengthd(sizePx.x));
  root.setHeight(Lengthd(sizePx.y));
  document.setCanvasSize(sizePx.x, sizePx.y);
  Renderer renderer;
  renderer.draw(document);
  return NormalizeSnapshot(renderer.takeSnapshot());
}

TEST(RendererPublicApiTest, RenderElementPadsStrokedScalableTextAcrossJoinsAndCaps) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();

  const Vector2i kMaxSize(160, 160);
  const auto renderTarget = [&](std::string_view svg, Box2d* outInkBox = nullptr) {
    SVGDocument document = ParseDocument(svg);
    const std::optional<SVGElement> target = document.querySelector("#target");
    EXPECT_THAT(target.has_value(), testing::IsTrue());
    if (!target.has_value()) {
      return RendererBitmap{};
    }
    if (outInkBox != nullptr) {
      *outInkBox = target->cast<SVGTextElement>().inkBoundingBox();
    }
    Renderer renderer;
    return NormalizeSnapshot(renderer.renderElement(*target, kMaxSize).bitmap());
  };

  Box2d unstrokedIInk;
  const RendererBitmap unstrokedI = renderTarget(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
        <text id="target" x="60" y="70" font-family="sans-serif" font-size="48">I</text>
      </svg>
    )svg",
                                                 &unstrokedIInk);
  ASSERT_THAT(unstrokedI.empty(), testing::IsFalse());
  ASSERT_THAT(unstrokedIInk.isEmpty(), testing::IsFalse());

  constexpr std::string_view kMiterISvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
        <text id="target" x="60" y="70" font-family="sans-serif" font-size="48"
              fill="rgb(240, 210, 30)" stroke="black" stroke-width="16"
              stroke-linejoin="miter" stroke-miterlimit="4">I</text>
      </svg>
    )svg";
  Box2d miterIInk;
  const RendererBitmap miterI = renderTarget(kMiterISvg, &miterIInk);
  ASSERT_THAT(miterI.empty(), testing::IsFalse());
  EXPECT_THAT(miterIInk, testing::Eq(unstrokedIInk));
  EXPECT_THAT(miterI.dimensions.x, Gt(unstrokedI.dimensions.x));
  ExpectAllCropEdgesUnclipped(miterI, "stroked_text_miter_i");
  const Box2d expectedMiterICrop = unstrokedIInk.inflatedBy(32.0);
  const Vector2i expectedMiterISize = ComputeExpectedElementImageSize(expectedMiterICrop, kMaxSize);
  EXPECT_THAT(miterI.dimensions, testing::Eq(expectedMiterISize));
  ExpectNoFullDocumentInkOutsideCrop(kMiterISvg, expectedMiterICrop, "stroked_text_miter_i");
  editor::tests::CompareBitmapToBitmap(
      miterI, RenderFullDocumentRegion(kMiterISvg, expectedMiterICrop, expectedMiterISize),
      "render_element_stroked_text_miter_i", editor::tests::PixelmatchIdentityParams());

  constexpr std::string_view kRoundISvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
        <text id="target" x="60" y="70" font-family="sans-serif" font-size="48"
              fill="rgb(240, 210, 30)" stroke="rgb(20, 80, 210)" stroke-width="16"
              stroke-linejoin="round">I</text>
      </svg>
    )svg";
  const RendererBitmap roundI = renderTarget(kRoundISvg);
  ASSERT_THAT(roundI.empty(), testing::IsFalse());
  EXPECT_THAT(roundI.dimensions.x, Gt(unstrokedI.dimensions.x));
  EXPECT_THAT(miterI.dimensions.x, Gt(roundI.dimensions.x));
  const Box2d expectedRoundICrop = unstrokedIInk.inflatedBy(8.0);
  const Vector2i expectedRoundISize = ComputeExpectedElementImageSize(expectedRoundICrop, kMaxSize);
  EXPECT_THAT(roundI.dimensions, testing::Eq(expectedRoundISize));
  ExpectNoFullDocumentInkOutsideCrop(kRoundISvg, expectedRoundICrop, "stroked_text_round_i");
  editor::tests::CompareBitmapToBitmap(
      roundI, RenderFullDocumentRegion(kRoundISvg, expectedRoundICrop, expectedRoundISize),
      "render_element_stroked_text_round_i", editor::tests::PixelmatchIdentityParams());

  Box2d unstrokedVInk;
  const RendererBitmap unstrokedV = renderTarget(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
        <text id="target" x="60" y="70" font-family="sans-serif" font-size="48">V</text>
      </svg>
    )svg",
                                                 &unstrokedVInk);
  ASSERT_THAT(unstrokedV.empty(), testing::IsFalse());
  ASSERT_THAT(unstrokedVInk.isEmpty(), testing::IsFalse());

  constexpr std::string_view kSquareCapVSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
        <text id="target" x="60" y="70" font-family="sans-serif" font-size="48"
              fill="none" stroke="rgb(200, 30, 60)" stroke-width="16"
              stroke-linejoin="bevel" stroke-linecap="square" stroke-dasharray="6 6">V</text>
      </svg>
    )svg";
  const RendererBitmap squareV = renderTarget(kSquareCapVSvg);
  ASSERT_THAT(squareV.empty(), testing::IsFalse());
  const Box2d expectedSquareVCrop = unstrokedVInk.inflatedBy(8.0 * std::numbers::sqrt2);
  const Vector2i expectedSquareVSize =
      ComputeExpectedElementImageSize(expectedSquareVCrop, kMaxSize);
  EXPECT_THAT(squareV.dimensions, testing::Eq(expectedSquareVSize));
  ExpectNoFullDocumentInkOutsideCrop(kSquareCapVSvg, expectedSquareVCrop,
                                     "stroked_text_square_cap_v");
  editor::tests::CompareBitmapToBitmap(
      squareV, RenderFullDocumentRegion(kSquareCapVSvg, expectedSquareVCrop, expectedSquareVSize),
      "render_element_stroked_text_square_cap_v", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RenderElementPadsGroupAndTspanWithStrokedText) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();

  const Vector2i kMaxSize(160, 160);
  constexpr std::string_view kUnstrokedGroupSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="140">
        <g id="target">
          <rect x="60" y="15" width="40" height="80" fill="rgb(30, 90, 200)"/>
          <text id="label" x="40" y="68" font-family="sans-serif" font-size="48"
                fill="rgb(250, 220, 40)">I</text>
        </g>
      </svg>
    )svg";
  constexpr std::string_view kStrokedGroupSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="140">
        <g id="target">
          <rect x="60" y="15" width="40" height="80" fill="rgb(30, 90, 200)"/>
          <text id="label" x="40" y="68" font-family="sans-serif" font-size="48"
                fill="rgb(250, 220, 40)" stroke="rgb(220, 30, 30)" stroke-width="16"
                stroke-linejoin="round">I</text>
        </g>
      </svg>
    )svg";

  SVGDocument unstrokedDoc = ParseDocument(kUnstrokedGroupSvg);
  const std::optional<SVGElement> unstrokedGroupEl = unstrokedDoc.querySelector("#target");
  const std::optional<SVGElement> unstrokedLabelEl = unstrokedDoc.querySelector("#label");
  ASSERT_THAT(unstrokedGroupEl.has_value(), testing::IsTrue());
  ASSERT_THAT(unstrokedLabelEl.has_value(), testing::IsTrue());
  const Box2d labelInk = unstrokedLabelEl->cast<SVGTextElement>().inkBoundingBox();
  Renderer unstrokedRenderer;
  const RendererBitmap unstrokedGroup =
      NormalizeSnapshot(unstrokedRenderer.renderElement(*unstrokedGroupEl, kMaxSize).bitmap());
  ASSERT_THAT(unstrokedGroup.empty(), testing::IsFalse());

  SVGDocument strokedDoc = ParseDocument(kStrokedGroupSvg);
  const std::optional<SVGElement> strokedGroupEl = strokedDoc.querySelector("#target");
  ASSERT_THAT(strokedGroupEl.has_value(), testing::IsTrue());
  Renderer strokedRenderer;
  const RendererBitmap strokedGroup =
      NormalizeSnapshot(strokedRenderer.renderElement(*strokedGroupEl, kMaxSize).bitmap());
  ASSERT_THAT(strokedGroup.empty(), testing::IsFalse());

  EXPECT_THAT(strokedGroup.dimensions.x, Gt(unstrokedGroup.dimensions.x));
  const Box2d expectedGroupCrop =
      Box2d::Union(Box2d::FromXYWH(60, 15, 40, 80), labelInk.inflatedBy(8.0));
  const Vector2i expectedGroupSize = ComputeExpectedElementImageSize(expectedGroupCrop, kMaxSize);
  EXPECT_THAT(strokedGroup.dimensions, testing::Eq(expectedGroupSize));
  ExpectNoFullDocumentInkOutsideCrop(kStrokedGroupSvg, expectedGroupCrop, "stroked_group");
  editor::tests::CompareBitmapToBitmap(
      strokedGroup,
      RenderFullDocumentRegion(kStrokedGroupSvg, expectedGroupCrop, expectedGroupSize),
      "render_element_group_wrapping_stroked_text", editor::tests::PixelmatchIdentityParams());

  constexpr std::string_view kStrokedTspanSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="140">
        <text id="target" x="40" y="68" font-family="sans-serif" font-size="48"
              fill="rgb(30, 90, 200)" stroke="none"><tspan stroke="rgb(220, 30, 30)"
              stroke-width="16" stroke-linejoin="round">I</tspan></text>
      </svg>
    )svg";
  SVGDocument tspanDoc = ParseDocument(kStrokedTspanSvg);
  const std::optional<SVGElement> tspanTextEl = tspanDoc.querySelector("#target");
  ASSERT_THAT(tspanTextEl.has_value(), testing::IsTrue());
  Renderer tspanRenderer;
  const RendererBitmap strokedTspan =
      NormalizeSnapshot(tspanRenderer.renderElement(*tspanTextEl, kMaxSize).bitmap());
  ASSERT_THAT(strokedTspan.empty(), testing::IsFalse());
  const Box2d expectedTspanCrop = labelInk.inflatedBy(8.0);
  const Vector2i expectedTspanSize = ComputeExpectedElementImageSize(expectedTspanCrop, kMaxSize);
  EXPECT_THAT(strokedTspan.dimensions, testing::Eq(expectedTspanSize));
  ExpectNoFullDocumentInkOutsideCrop(kStrokedTspanSvg, expectedTspanCrop, "stroked_tspan");
  editor::tests::CompareBitmapToBitmap(
      strokedTspan,
      RenderFullDocumentRegion(kStrokedTspanSvg, expectedTspanCrop, expectedTspanSize),
      "render_element_text_with_stroked_tspan", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RenderElementPadsUseShadowTextAndNonScalingStroke) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();

  const Vector2i kMaxSize(160, 160);
  const auto renderTarget = [&](std::string_view svg, Box2d* outTextInk = nullptr) {
    SVGDocument document = ParseDocument(svg);
    const std::optional<SVGElement> target = document.querySelector("#target");
    EXPECT_THAT(target.has_value(), testing::IsTrue());
    if (!target.has_value()) {
      return RendererBitmap{};
    }
    if (outTextInk != nullptr) {
      *outTextInk = target->cast<SVGTextElement>().inkBoundingBox();
    }
    Renderer renderer;
    return NormalizeSnapshot(renderer.renderElement(*target, kMaxSize).bitmap());
  };

  Box2d labelInk;
  const RendererBitmap unstrokedLabel = renderTarget(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="140">
        <text id="target" x="40" y="68" font-family="sans-serif" font-size="48"
              fill="rgb(20, 80, 210)">I</text>
      </svg>
    )svg",
                                                     &labelInk);
  ASSERT_THAT(unstrokedLabel.empty(), testing::IsFalse());
  ASSERT_THAT(labelInk.isEmpty(), testing::IsFalse());

  constexpr std::string_view kUseStrokedTextSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="140">
        <defs>
          <text id="glyph" x="40" y="68" font-family="sans-serif" font-size="48"
                fill="rgb(250, 220, 40)" stroke="rgb(20, 80, 210)" stroke-width="16"
                stroke-linejoin="round">I</text>
        </defs>
        <use id="target" href="#glyph" x="15" y="10"/>
      </svg>
    )svg";
  const Transform2d worldFromUse = Transform2d::Translate(15.0, 10.0);
  const Box2d expectedUseCrop = worldFromUse.transformBox(labelInk.inflatedBy(8.0));
  const Vector2i expectedUseSize = ComputeExpectedElementImageSize(expectedUseCrop, kMaxSize);
  const RendererBitmap useStroked = renderTarget(kUseStrokedTextSvg);
  ASSERT_THAT(useStroked.empty(), testing::IsFalse());
  EXPECT_THAT(useStroked.dimensions, testing::Eq(expectedUseSize));
  ExpectNoFullDocumentInkOutsideCrop(kUseStrokedTextSvg, expectedUseCrop, "use_stroked_text");
  editor::tests::CompareBitmapToBitmap(
      useStroked, RenderFullDocumentRegion(kUseStrokedTextSvg, expectedUseCrop, expectedUseSize),
      "render_element_use_stroked_text", editor::tests::PixelmatchIdentityParams());

  constexpr std::string_view kUseContextStrokeSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="140">
        <defs>
          <text id="ctxGlyph" x="40" y="68" font-family="sans-serif" font-size="48"
                fill="rgb(250, 220, 40)" stroke="none"><tspan stroke="context-stroke"
                stroke-width="16" stroke-linejoin="round">I</tspan></text>
        </defs>
        <use id="target" href="#ctxGlyph" x="15" y="10" stroke="rgb(220, 30, 30)"/>
      </svg>
    )svg";
  const RendererBitmap useContextStroked = renderTarget(kUseContextStrokeSvg);
  ASSERT_THAT(useContextStroked.empty(), testing::IsFalse());
  EXPECT_THAT(useContextStroked.dimensions, testing::Eq(expectedUseSize));
  ExpectNoFullDocumentInkOutsideCrop(kUseContextStrokeSvg, expectedUseCrop,
                                     "use_context_stroke_tspan");
  editor::tests::CompareBitmapToBitmap(
      useContextStroked,
      RenderFullDocumentRegion(kUseContextStrokeSvg, expectedUseCrop, expectedUseSize),
      "render_element_use_context_stroke_tspan", editor::tests::PixelmatchIdentityParams());

  constexpr std::string_view kOutsideContextFillSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="140">
        <text id="target" x="40" y="68" font-family="sans-serif" font-size="48"
              fill="rgb(20, 80, 210)" stroke="context-fill" stroke-width="16"
              stroke-linejoin="round">I</text>
      </svg>
    )svg";
  const RendererBitmap outsideContextFill = renderTarget(kOutsideContextFillSvg);
  ASSERT_THAT(outsideContextFill.empty(), testing::IsFalse());
  EXPECT_THAT(outsideContextFill.dimensions, testing::Eq(unstrokedLabel.dimensions));
  editor::tests::CompareBitmapToBitmap(outsideContextFill, unstrokedLabel,
                                       "render_element_outside_context_fill_unpadded",
                                       editor::tests::PixelmatchIdentityParams());

  constexpr std::string_view kNonScalingStrokeSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="160">
        <text id="target" x="30" y="45" transform="scale(2)" vector-effect="non-scaling-stroke"
              font-family="sans-serif" font-size="24" fill="rgb(240, 210, 30)"
              stroke="rgb(20, 80, 210)" stroke-width="16" stroke-linejoin="round">I</text>
      </svg>
    )svg";
  constexpr std::string_view kEquivalentScaledStrokeSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="160">
        <text id="target" x="30" y="45" transform="scale(2)"
              font-family="sans-serif" font-size="24" fill="rgb(240, 210, 30)"
              stroke="rgb(20, 80, 210)" stroke-width="8" stroke-linejoin="round">I</text>
      </svg>
    )svg";
  Box2d smallInk;
  const RendererBitmap nonScaling = renderTarget(kNonScalingStrokeSvg, &smallInk);
  ASSERT_THAT(nonScaling.empty(), testing::IsFalse());
  ASSERT_THAT(smallInk.isEmpty(), testing::IsFalse());
  const Transform2d worldFromScaledText = Transform2d::Scale(2.0);
  const Box2d expectedNonScalingCrop = worldFromScaledText.transformBox(smallInk).inflatedBy(8.0);
  const Vector2i expectedNonScalingSize =
      ComputeExpectedElementImageSize(expectedNonScalingCrop, kMaxSize);
  EXPECT_THAT(nonScaling.dimensions, testing::Eq(expectedNonScalingSize));
  ExpectNoFullDocumentInkOutsideCrop(kNonScalingStrokeSvg, expectedNonScalingCrop,
                                     "non_scaling_stroke_text");
  editor::tests::CompareBitmapToBitmap(
      nonScaling,
      RenderFullDocumentRegion(kEquivalentScaledStrokeSvg, expectedNonScalingCrop,
                               expectedNonScalingSize),
      "render_element_non_scaling_stroke_text", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererPublicApiTest, RenderElementPartitionsSiblingEffectOwningTextSpans) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();

  const Vector2i kMaxSize(160, 160);
  constexpr std::string_view kMultiEffectTspansSvg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="240" height="140">
        <defs>
          <clipPath id="fullClip">
            <rect x="0" y="0" width="240" height="140"/>
          </clipPath>
          <mask id="fullMask">
            <rect x="0" y="0" width="240" height="140" fill="white"/>
          </mask>
        </defs>
        <g id="group">
          <text id="target" x="40" y="72" font-family="sans-serif" font-size="48"
                fill="rgb(30, 90, 200)" stroke="none"><tspan id="spanA"
                clip-path="url(#fullClip)" fill="rgb(250, 220, 40)"
                stroke="rgb(220, 30, 30)" stroke-width="16"
                stroke-linejoin="round">I</tspan><tspan id="spanB"
                mask="url(#fullMask)" dx="24" fill="rgb(40, 170, 90)"
                opacity="0.75">I</tspan><tspan id="spanC"
                clip-path="url(#fullClip)" dx="24" fill="rgb(20, 80, 210)"
                stroke="rgb(20, 20, 20)" stroke-width="12"
                stroke-linejoin="round">I</tspan></text>
        </g>
      </svg>
    )svg";

  SVGDocument document = ParseDocument(kMultiEffectTspansSvg);
  const std::optional<SVGElement> groupEl = document.querySelector("#group");
  const std::optional<SVGElement> textEl = document.querySelector("#target");
  const std::optional<SVGElement> spanAEl = document.querySelector("#spanA");
  ASSERT_THAT(groupEl.has_value(), testing::IsTrue());
  ASSERT_THAT(textEl.has_value(), testing::IsTrue());
  ASSERT_THAT(spanAEl.has_value(), testing::IsTrue());

  SVGTextElement typedText = textEl->cast<SVGTextElement>();
  ASSERT_THAT(typedText.getNumberOfChars(), testing::Eq(3));
  const Box2d char0Extent = ValueOrTestFailure(typedText.getExtentOfChar(0));
  const Box2d char1Extent = ValueOrTestFailure(typedText.getExtentOfChar(1));
  const Box2d char2Extent = ValueOrTestFailure(typedText.getExtentOfChar(2));
  const Box2d expectedSpanACrop = char0Extent.inflatedBy(8.0);
  const Box2d expectedAllCrop =
      Box2d::Union(Box2d::Union(expectedSpanACrop, char1Extent), char2Extent.inflatedBy(6.0));
  const Vector2i expectedAllSize = ComputeExpectedElementImageSize(expectedAllCrop, kMaxSize);
  const Vector2i expectedSpanASize = ComputeExpectedElementImageSize(expectedSpanACrop, kMaxSize);

  Renderer renderer;
  const RendererBitmap textCrop =
      NormalizeSnapshot(renderer.renderElement(*textEl, kMaxSize).bitmap());
  ASSERT_THAT(textCrop.empty(), testing::IsFalse());
  EXPECT_THAT(textCrop.dimensions, testing::Eq(expectedAllSize));
  ExpectNoFullDocumentInkOutsideCrop(kMultiEffectTspansSvg, expectedAllCrop,
                                     "multi_effect_tspans_text");
  editor::tests::CompareBitmapToBitmap(
      textCrop, RenderFullDocumentRegion(kMultiEffectTspansSvg, expectedAllCrop, expectedAllSize),
      "render_element_multi_effect_tspans_text", editor::tests::PixelmatchIdentityParams());

  const RendererBitmap groupCrop =
      NormalizeSnapshot(renderer.renderElement(*groupEl, kMaxSize).bitmap());
  ASSERT_THAT(groupCrop.empty(), testing::IsFalse());
  EXPECT_THAT(groupCrop.dimensions, testing::Eq(expectedAllSize));
  editor::tests::CompareBitmapToBitmap(groupCrop, textCrop,
                                       "render_element_multi_effect_tspans_group",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap spanACrop =
      NormalizeSnapshot(renderer.renderElement(*spanAEl, kMaxSize).bitmap());
  ASSERT_THAT(spanACrop.empty(), testing::IsFalse());
  EXPECT_THAT(spanACrop.dimensions, testing::Eq(expectedSpanASize));
}

/// Characters and glyphs that `renderElement` examines to bound a group holding one text element
/// with \p spanCount sibling spans that each own a clip.
std::size_t ElementBoundsVisitsForClippedSpans(int spanCount) {
  std::string svg = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="800" height="80">
        <defs><clipPath id="c"><rect width="800" height="80"/></clipPath></defs>
        <g id="group"><text x="8" y="48" font-family="sans-serif" font-size="16">)svg";
  for (int i = 0; i < spanCount; ++i) {
    svg += R"svg(<tspan clip-path="url(#c)" stroke="black" stroke-width="2">I</tspan>)svg";
  }
  svg += "</text></g></svg>";

  SVGDocument document = ParseDocument(svg);
  const std::optional<SVGElement> group = document.querySelector("#group");
  if (!group.has_value()) {
    ADD_FAILURE() << "Missing #group";
    return 0;
  }
  Renderer renderer;
  EXPECT_THAT(renderer.renderElement(*group, Vector2i(160, 64)).bitmap().empty(),
              testing::IsFalse());
  return document.registry().ctx().get<TextEngine>().elementBoundsVisitsForTesting();
}

TEST(RendererPublicApiTest, RenderElementBoundsWorkIsLinearInEffectOwningTextSpans) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();

  const std::size_t visitsFor32 = ElementBoundsVisitsForClippedSpans(32);
  EXPECT_THAT(visitsFor32, testing::Ge(std::size_t{32}));
  EXPECT_THAT(ElementBoundsVisitsForClippedSpans(128), testing::Eq(4 * visitsFor32));
}

}  // namespace
}  // namespace donner::svg
