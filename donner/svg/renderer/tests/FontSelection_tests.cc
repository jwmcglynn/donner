/// @file
/// Face-selection coverage for the hermetic test font set.
///
/// These tests assert which font file a family request resolves to, independently of any pixel
/// comparison, so a selection regression is reported as a named face mismatch instead of a diff
/// count.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/StringUtils.h"
#include "donner/base/Utf8.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/css/FontFace.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/resources/FontMetadata.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/TextLayoutParams.h"
#include "donner/svg/text/tests/SfntTableTestUtils.h"

namespace donner::svg {
namespace {

using ::testing::AllOf;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::SizeIs;

/// Sentinel source name reported when a lookup resolved to the built-in Public Sans face.
constexpr const char* kEmbeddedFallback = "<embedded Public Sans fallback>";

std::filesystem::path TestFontsDir() {
  return std::filesystem::path(
      Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts"));
}

std::vector<uint8_t> ReadFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return {};
  }
  file.seekg(0, std::ios::end);
  const auto size = file.tellg();
  file.seekg(0);
  std::vector<uint8_t> data(static_cast<size_t>(size));
  file.read(reinterpret_cast<char*>(data.data()), size);
  return data;
}

/// Font files in the hermetic set, keyed by filename, so a resolved handle can be traced back to
/// the exact bytes it was loaded from.
const std::map<std::string, std::vector<uint8_t>>& VendoredFontBytes() {
  static const std::map<std::string, std::vector<uint8_t>> bytes = [] {
    std::map<std::string, std::vector<uint8_t>> result;
    for (const auto& entry : std::filesystem::directory_iterator(TestFontsDir())) {
      const std::string extension = entry.path().extension().string();
      if (extension != ".ttf" && extension != ".otf") {
        continue;
      }
      result.emplace(entry.path().filename().string(), ReadFile(entry.path()));
    }
    return result;
  }();
  return bytes;
}

/// The identity of a resolved face: where its bytes came from, plus the name-table and OS/2 values
/// that decide CSS font matching.
struct SelectedFace {
  std::string source;      ///< Vendored font filename, or \ref kEmbeddedFallback.
  std::string familyName;  ///< Family name from the font's name table.
  int weight = 0;          ///< OS/2 usWeightClass.
  int style = 0;           ///< 0 = normal, 1 = italic, 2 = oblique.

  bool operator==(const SelectedFace&) const = default;
};

std::ostream& operator<<(std::ostream& os, const SelectedFace& face) {
  return os << "SelectedFace{source=\"" << face.source << "\", family=\"" << face.familyName
            << "\", weight=" << face.weight << ", style=" << face.style << "}";
}

/// Matches the vendored font file a face was loaded from.
auto FaceFrom(std::string_view source) {
  return Field("source", &SelectedFace::source, Eq(std::string(source)));
}

SelectedFace DescribeFace(const FontManager& fontManager, FontHandle handle) {
  SelectedFace face;
  if (!handle) {
    face.source = "<no face>";
    return face;
  }

  const std::span<const uint8_t> data = fontManager.fontData(handle);
  face.source = kEmbeddedFallback;
  for (const auto& [filename, bytes] : VendoredFontBytes()) {
    if (data.size() == bytes.size() && std::equal(data.begin(), data.end(), bytes.begin())) {
      face.source = filename;
      break;
    }
  }

  if (const std::optional<FontMetadata> metadata = ParseFontMetadata(data)) {
    face.familyName = metadata->familyName;
    face.weight = metadata->fontWeight;
    face.style = metadata->fontStyle;
  }
  return face;
}

/// A FontManager carrying the same faces and generic-family mappings the renderer image
/// comparisons use.
class HermeticFontSet {
public:
  HermeticFontSet() {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    parser::SVGParser::Options options;
    auto result = parser::SVGParser::ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)",
                                              warnings, options);
    EXPECT_FALSE(result.hasError()) << "Parse error: " << result.error();
    document_ = std::move(result.result());
    RegisterFontsFromDirectoryForTesting(document_, TestFontsDir());

    // The hermetic set arrives as document resources; the text pipeline hands them to the font
    // manager on the first layout. Do the same here so face matching can be queried directly.
    auto& resourceManager = document_.registry().ctx().get<components::ResourceManagerContext>();
    for (const css::FontFace& face : resourceManager.fontFaces()) {
      fontManager().addFontFace(face);
    }
  }

  FontManager& fontManager() { return document_.registry().ctx().get<FontManager>(); }

  Registry& registry() { return document_.registry(); }

  SelectedFace select(std::string_view family) {
    return DescribeFace(fontManager(), fontManager().findFont(family));
  }

  SelectedFace select(std::string_view family, int weight, int style, int stretch) {
    return DescribeFace(fontManager(), fontManager().findFont(family, weight, style, stretch));
  }

private:
  SVGDocument document_;
};

/// Resolves the face the text pipeline actually uses for the first `<text>` element in @p svg,
/// exercising the same family-list cascade as rendering.
///
/// @param svg Document under test.
/// @param defaultFamily Replaces the suite's default family when set; empty clears it.
SelectedFace ResolveDocumentFace(std::string_view svg,
                                 std::optional<std::string_view> defaultFamily = std::nullopt) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  parser::SVGParser::Options options;
  auto result = parser::SVGParser::ParseSVG(svg, warnings, options);
  EXPECT_FALSE(result.hasError()) << "Parse error: " << result.error();
  if (result.hasError()) {
    return {};
  }

  SVGDocument document = std::move(result.result());
  RegisterFontsFromDirectoryForTesting(document, TestFontsDir());
  if (defaultFamily) {
    document.registry().ctx().get<FontManager>().setDefaultFamily(*defaultFamily);
  }

  std::optional<SVGElement> textElement = document.querySelector("text");
  EXPECT_TRUE(textElement.has_value()) << "SVG under test has no <text> element";
  if (!textElement) {
    return {};
  }

  Registry& registry = document.registry();
  auto& fontManager = registry.ctx().get<FontManager>();
  auto& textEngine = registry.ctx().contains<TextEngine>()
                         ? registry.ctx().get<TextEngine>()
                         : registry.ctx().emplace<TextEngine>(fontManager, registry);

  const EntityHandle handle = textElement->entityHandle();
  textEngine.prepareForElement(handle, warnings);

  const ResolvedTextFont resolved = textEngine.resolveUsedFont(
      handle, Box2d(Vector2d::Zero(), Vector2d(200, 200)), FontMetrics());
  return DescribeFace(fontManager, resolved.font);
}

std::string TextSvgWithFamily(std::string_view family, std::string_view extraAttributes = "") {
  return std::string(R"(<svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">)"
                     R"(<text x="100" y="100" font-size="40" font-family=")")
      .append(family)
      .append("\" ")
      .append(extraAttributes)
      .append(">Text</text></svg>");
}

TEST(FontSelectionTest, FontSizeAdjustScalesEveryMeasuredHeightMetricForRootAndChild) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="font-family: Noto Sans; font-size: 20px">
      <g id="base" style="font-size-adjust: none"/>
      <g id="adjusted" style="font-size-adjust: 1"/>
    </svg>
  )svg",
                                            warnings, {});
  ASSERT_FALSE(parsed.hasError()) << parsed.error();
  SVGDocument document = std::move(parsed.result());
  RegisterFontsFromDirectoryForTesting(document, TestFontsDir());
  components::StyleSystem().computeAllStyles(document.registry(), warnings);
  TextEngine::ensureDocumentFontsPrepared(document.registry());

  const Box2d viewBox = Box2d::FromXYWH(0, 0, 200, 100);
  const FontMetrics base = components::LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector("#base")->entityHandle().entity(), viewBox, true);
  const FontMetrics adjusted = components::LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector("#adjusted")->entityHandle().entity(), viewBox,
      true);
  const double ratio = adjusted.exUnitInEm / base.exUnitInEm;
  EXPECT_GT(ratio, 1.0);
  EXPECT_THAT(adjusted.capUnitInEm, testing::DoubleNear(base.capUnitInEm * ratio, 1e-6));
  EXPECT_GT(adjusted.chUnitInEm, base.chUnitInEm);
  EXPECT_GT(adjusted.icUnitInEm, base.icUnitInEm);
  ASSERT_THAT(base.lhPx, testing::Optional(testing::_));
  EXPECT_THAT(adjusted.lhPx, testing::Optional(testing::DoubleNear(*base.lhPx * ratio, 1e-6)));

  auto rootParsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="font-family: Noto Sans; font-size: 20px; font-size-adjust: 1"/>
  )svg",
                                                warnings, {});
  ASSERT_FALSE(rootParsed.hasError()) << rootParsed.error();
  SVGDocument rootDocument = std::move(rootParsed.result());
  RegisterFontsFromDirectoryForTesting(rootDocument, TestFontsDir());
  components::StyleSystem().computeAllStyles(rootDocument.registry(), warnings);
  TextEngine::ensureDocumentFontsPrepared(rootDocument.registry());
  const FontMetrics root = components::LayoutSystem::resolveFontMetrics(
      rootDocument.registry(), rootDocument.svgElement().entityHandle().entity(), viewBox, true);
  EXPECT_THAT(root.exUnitInEm, testing::DoubleNear(adjusted.exUnitInEm, 1e-6));
  EXPECT_THAT(root.capUnitInEm, testing::DoubleNear(adjusted.capUnitInEm, 1e-6));
  EXPECT_THAT(root.chUnitInEm, testing::DoubleNear(adjusted.chUnitInEm, 1e-6));
  EXPECT_THAT(root.icUnitInEm, testing::DoubleNear(adjusted.icUnitInEm, 1e-6));
  ASSERT_THAT(adjusted.lhPx, testing::Optional(testing::_));
  EXPECT_THAT(root.lhPx, testing::Optional(testing::DoubleNear(*adjusted.lhPx, 1e-6)));
}

TEST(FontSelectionTest, AdjustedNotoMetricsKeepComputedFontSizeAsLengthBasis) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <text id="adjusted" style="font-family:Noto Sans;font-size:10px;font-size-adjust:1.072">X</text>
    </svg>)svg",
                                            warnings, {});
  ASSERT_FALSE(parsed.hasError()) << parsed.error();
  SVGDocument document = std::move(parsed.result());
  RegisterFontsFromDirectoryForTesting(document, TestFontsDir());
  components::StyleSystem().computeAllStyles(document.registry(), warnings);
  TextEngine::ensureDocumentFontsPrepared(document.registry());
  const Entity adjusted = document.querySelector("#adjusted")->entityHandle().entity();
  const Box2d viewBox = Box2d::FromXYWH(0, 0, 200, 100);
  const FontMetrics metrics = components::LayoutSystem::resolveFontMetrics(
      document.registry(), adjusted, viewBox, /*needsFontTableMetrics=*/true);

  EXPECT_DOUBLE_EQ(metrics.fontSize, 10.0);
  EXPECT_NEAR(metrics.capUnitInEm * metrics.fontSize, 14.28, 1e-2);
}

std::uint32_t ReadBE(const std::vector<uint8_t>& bytes, std::size_t offset, std::size_t size) {
  std::uint32_t result = 0;
  for (std::size_t index = 0; index < size; ++index) {
    result = (result << 8) | bytes.at(offset + index);
  }
  return result;
}

void AppendBE16(std::vector<uint8_t>& bytes, std::initializer_list<std::uint32_t> values) {
  for (const std::uint32_t value : values) {
    bytes.push_back(static_cast<uint8_t>(value >> 8));
    bytes.push_back(static_cast<uint8_t>(value));
  }
}

/// Offset of the directory record of \p tag, or zero.
std::size_t FindTableRecord(const std::vector<uint8_t>& font, std::string_view tag) {
  for (std::size_t record = 12; record < 12 + ReadBE(font, 4, 2) * 16; record += 16) {
    if (std::equal(tag.begin(), tag.end(), font.begin() + static_cast<std::ptrdiff_t>(record))) {
      return record;
    }
  }
  ADD_FAILURE() << "no table " << tag;
  return 0;
}

/// Points the directory record of \p tag at \p table, which is added at the end of the font.
void ReplaceTable(std::vector<uint8_t>& font, std::string_view tag,
                  const std::vector<uint8_t>& table) {
  const std::size_t record = FindTableRecord(font, tag);
  font.resize((font.size() + 3) & ~std::size_t{3}, 0);
  std::vector<uint8_t> range;
  for (const std::size_t value : {font.size(), table.size()}) {
    AppendBE16(range, {static_cast<std::uint32_t>(value >> 16),
                       static_cast<std::uint32_t>(value & 0xffff)});
  }
  std::copy(range.begin(), range.end(), font.begin() + static_cast<std::ptrdiff_t>(record + 8));
  font.insert(font.end(), table.begin(), table.end());
  font.resize((font.size() + 3) & ~std::size_t{3}, 0);
}

/// Roboto Flex with its printable ASCII characters from \p first, and with U+6C34 drawn as `W`, so
/// that `ch` and `ic` both measure a glyph of the variable font.
std::vector<uint8_t> VariableFontWithIdeograph(char first = ' ') {
  std::vector<uint8_t> font = ReadFile(TestFontsDir() / "case-scoped" / "text" /
                                       "font-variation-settings" / "RobotoFlex.subset.ttf");
  constexpr std::uint32_t kFirstGlyphDelta = 0x10000 - 0x1f;  // U+0020 is glyph 1.
  constexpr std::uint32_t kIdeographDelta = 0x10000 - 0x6c34 + ('W' - 0x1f);
  std::vector<uint8_t> cmap;
  AppendBE16(cmap, {0, 1, 3, 1, 0, 12});
  AppendBE16(cmap, {4, 40, 0, 6, 4, 1, 2});
  AppendBE16(cmap, {0x7e, 0x6c34, 0xffff, 0});                            // Segment ends.
  AppendBE16(cmap, {static_cast<std::uint32_t>(first), 0x6c34, 0xffff});  // Segment starts.
  AppendBE16(cmap, {kFirstGlyphDelta, kIdeographDelta, 1});               // Glyph index deltas.
  AppendBE16(cmap, {0, 0, 0});                                            // No glyph arrays.
  ReplaceTable(font, "cmap", cmap);
  return font;
}

/// Parses \p body and gives it \p font as the family `Variable`.
SVGDocument MakeVariableFontDocument(std::string_view body, std::vector<uint8_t> font,
                                     bool trusted) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400"
                             font-family="Variable" font-size="40">)svg") +
          std::string(body) + "</svg>",
      warnings, {});
  EXPECT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());
  css::FontFace face;
  face.familyName = "Variable";
  face.sources.push_back(css::FontFaceSource{
      .kind = css::FontFaceSource::Kind::Data,
      .payload = std::make_shared<const std::vector<std::uint8_t>>(std::move(font)),
      .formatHint = {},
      .techHints = {},
      .trusted = trusted,
  });
  RegisterFontsFromDirectoryForTesting(document, TestFontsDir());
  document.registry().ctx().get<components::ResourceManagerContext>().addFontFaces(
      std::span(&face, 1));
  components::StyleSystem().computeAllStyles(document.registry(), warnings);
  TextEngine::ensureDocumentFontsPrepared(document.registry());
  return document;
}

FontMetrics MetricsOf(SVGDocument& document, const std::string& selector) {
  return components::LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector(selector)->entityHandle().entity(),
      Box2d::FromXYWH(0, 0, 400, 400), /*needsFontTableMetrics=*/true);
}

double DrawnLength(SVGDocument& document, const std::string& selector) {
  return document.querySelector(selector)->cast<SVGTextElement>().getComputedTextLength();
}

// CSS Values 4 measures ch and ic in the font that draws the text, so a variable font uses the
// instance that the element selects. All elements share one face and size.
TEST(FontSelectionTest, AdvanceUnitsMatchTheDrawnVariableInstance) {
  constexpr std::string_view kStyles[] = {
      "font-variation-settings: 'wdth' 25",
      "font-variation-settings: 'wdth' 151",
      "font-stretch: ultra-condensed",
      "font-stretch: extra-expanded",
      "font-weight: 100",
      "font-weight: 900",
      "font-optical-sizing: none",
      "font-optical-sizing: auto",
      "font-variation-settings: 'wdth' 151; font-size-adjust: 0.7",
      "font-variation-settings: 'wdth' 151; writing-mode: vertical-rl",
      "font-variation-settings: 'wdth' 151; writing-mode: vertical-rl; text-orientation: upright",
      "font-variation-settings: 'wdth' 151; writing-mode: vertical-rl; text-orientation: sideways",
  };
  std::string body;
  for (std::size_t index = 0; index < std::size(kStyles); ++index) {
    const std::string open = std::to_string(index) + "\" style=\"" + std::string(kStyles[index]);
    body += "<text id=\"zero" + open + "\">0</text>";
    body += "<text id=\"water" + open + "\">\xE6\xB0\xB4</text>";
    body += "<text id=\"moved" + open + "\" dx=\"1ch\" dy=\"1ch\">0</text>";
  }
  SVGDocument document =
      MakeVariableFontDocument(body, VariableFontWithIdeograph(), /*trusted=*/true);
  std::vector<double> chUnits;
  for (std::size_t index = 0; index < std::size(kStyles); ++index) {
    SCOPED_TRACE(kStyles[index]);
    const std::string id = std::to_string(index);
    const FontMetrics metrics = MetricsOf(document, "#zero" + id);
    const double zero = DrawnLength(document, "#zero" + id);
    EXPECT_THAT(metrics.chUnitInEm * metrics.fontSize, testing::DoubleNear(zero, 1e-3));
    EXPECT_THAT(metrics.icUnitInEm * metrics.fontSize,
                testing::DoubleNear(DrawnLength(document, "#water" + id), 1e-3));
    // An upright glyph starts at an offset from the position, which both elements share.
    const auto start = document.querySelector("#zero" + id)
                           ->cast<SVGTextElement>()
                           .getStartPositionOfChar(0)
                           .value_or(Vector2d());
    const auto moved = document.querySelector("#moved" + id)->cast<SVGTextElement>();
    EXPECT_THAT(
        moved.getStartPositionOfChar(0),
        testing::Optional(Field("y", &Vector2d::y, testing::DoubleNear(start.y + zero, 1e-3))));
    chUnits.push_back(metrics.chUnitInEm);
  }
  EXPECT_THAT(chUnits[1], testing::Gt(chUnits[0] * 1.5));
  EXPECT_THAT(chUnits[3], testing::Gt(chUnits[2] * 1.2));
  EXPECT_THAT(chUnits[5], testing::Gt(chUnits[4]));
  EXPECT_THAT(chUnits[10], testing::Gt(chUnits[9] * 1.2));
  EXPECT_THAT(chUnits[11], testing::DoubleNear(chUnits[9], 1e-6));
}

// CSS Values 4 takes a zero that cannot be measured as 0.5em wide and 1em tall.
TEST(FontSelectionTest, MissingZeroFallsBackByOrientation) {
  SVGDocument document = MakeVariableFontDocument(
      R"svg(<text id="horizontal" style="text-orientation: upright">A</text>
            <g style="writing-mode: vertical-rl"><text id="mixed">A</text>
            <text id="upright" style="text-orientation: upright">A</text>
            <text id="sideways" style="text-orientation: sideways">A</text></g>)svg",
      VariableFontWithIdeograph('A'), /*trusted=*/true);
  EXPECT_THAT(MetricsOf(document, "#horizontal").chUnitInEm, testing::DoubleEq(0.5));
  EXPECT_THAT(MetricsOf(document, "#mixed").chUnitInEm, testing::DoubleEq(0.5));
  EXPECT_THAT(MetricsOf(document, "#upright").chUnitInEm, testing::DoubleEq(1.0));
  EXPECT_THAT(MetricsOf(document, "#sideways").chUnitInEm, testing::DoubleEq(0.5));
}

TEST(FontSelectionTest, InheritedVariationChangeUpdatesAdvanceUnits) {
  SVGDocument document = MakeVariableFontDocument(
      R"svg(<g id="group" style="font-variation-settings: 'wdth' 25"><text id="zero">0</text>
            <text id="moved" dy="1ch">0</text><rect id="box" width="1ch" height="10"/></g>)svg",
      VariableFontWithIdeograph(), /*trusted=*/true);
  const auto expectUnitsMatch = [&] {
    const double zero = DrawnLength(document, "#zero");
    EXPECT_THAT(document.querySelector("#moved")->cast<SVGTextElement>().getStartPositionOfChar(0),
                testing::Optional(Field("y", &Vector2d::y, testing::DoubleNear(zero, 1e-3))));
    const auto box = document.querySelector("#box")->cast<SVGGeometryElement>().worldBounds();
    EXPECT_THAT(box, testing::Optional(testing::Property("width", &Box2d::width,
                                                         testing::DoubleNear(zero, 1e-3))));
    return zero;
  };
  const double narrow = expectUnitsMatch();
  document.querySelector("#group")->setStyle("font-variation-settings: 'wdth' 151");
  EXPECT_THAT(expectUnitsMatch(), testing::Gt(narrow * 1.5));
}

/// `ch` of an untrusted font at the default instance and at a wide one, with the drawn wide zero.
struct UntrustedAdvances {
  double defaultCh = 0.0;
  double wideCh = 0.0;
  double wideDrawn = 0.0;
};

UntrustedAdvances MeasureUntrusted(std::vector<uint8_t> font, std::optional<std::size_t> limit) {
  SVGDocument document = MakeVariableFontDocument(
      R"svg(<g style="font-optical-sizing: none"><text id="default">0</text>
            <text id="wide" style="font-variation-settings: 'wdth' 151">0</text></g>)svg",
      std::move(font), /*trusted=*/false);
  if (limit) {
    document.registry().ctx().get<TextEngine>().setVariationWorkLimitForTesting(*limit);
  }
  const auto ch = [&](const std::string& selector) {
    const FontMetrics metrics = MetricsOf(document, selector);
    return metrics.chUnitInEm * metrics.fontSize;
  };
  return {ch("#default"), ch("#wide"), limit ? 0.0 : DrawnLength(document, "#wide")};
}

// Only the full tier draws this untrusted font. The base tier replaces it with the fallback font,
// which does not vary, so there the case only shows that the units follow that font.
TEST(FontSelectionTest, RefusedVariationsMeasureAdvanceUnitsAtTheDefaultInstance) {
  const UntrustedAdvances ordinary = MeasureUntrusted(VariableFontWithIdeograph(), std::nullopt);
  EXPECT_THAT(ordinary.wideCh, testing::DoubleNear(ordinary.wideDrawn, 1e-3));

  // This probe costs more than its allowance.
  const UntrustedAdvances limited = MeasureUntrusted(VariableFontWithIdeograph(), 1);
  EXPECT_THAT(limited.wideCh, testing::DoubleNear(ordinary.defaultCh, 1e-3));

  // A face with too many named instances always draws its default instance.
  std::vector<uint8_t> font = VariableFontWithIdeograph();
  const std::size_t record = FindTableRecord(font, "fvar");
  const auto begin = font.begin() + ReadBE(font, record + 8, 4);
  std::vector<uint8_t> fvar(begin, begin + ReadBE(font, record + 12, 4));
  constexpr std::uint32_t kInstances = 1025;
  const std::size_t start = ReadBE(fvar, 4, 2) + ReadBE(fvar, 8, 2) * ReadBE(fvar, 10, 2);
  const auto first = fvar.begin() + static_cast<std::ptrdiff_t>(start);
  const std::vector<uint8_t> instance(first, first + ReadBE(fvar, 14, 2));
  fvar.resize(start);
  for (std::uint32_t index = 0; index < kInstances; ++index) {
    fvar.insert(fvar.end(), instance.begin(), instance.end());
  }
  fvar[12] = static_cast<uint8_t>(kInstances >> 8);
  fvar[13] = static_cast<uint8_t>(kInstances);
  ReplaceTable(font, "fvar", fvar);
  const UntrustedAdvances refused = MeasureUntrusted(std::move(font), std::nullopt);
  EXPECT_THAT(refused.wideCh, testing::DoubleNear(ordinary.defaultCh, 1e-3));
  EXPECT_THAT(refused.wideDrawn, testing::DoubleNear(ordinary.defaultCh, 1e-3));
}

class VendoredFaceLoader final : public ResourceLoaderInterface {
public:
  std::variant<std::vector<std::uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    const auto& fonts = VendoredFontBytes();
    const auto found = fonts.find(std::string(url));
    if (found == fonts.end()) {
      return ResourceLoaderError::NotFound;
    }
    return found->second;
  }
};

TEST(FontSelection, FontFacesFollowMediaConditions) {
  constexpr std::string_view kSerif =
      "@font-face { font-family: Switched; src: url('NotoSerif-Regular.ttf'); }";
  constexpr std::string_view kMono =
      "@font-face { font-family: Switched; src: url('NotoMono-Regular.ttf'); }";
  const std::string serif(kSerif);
  const std::string mono(kMono);
  for (const std::string& styles : {
           "<style>" + serif + "@media (min-width: 300px) {" + mono + "}</style>",
           "<style>" + serif + "</style><style media='(min-width: 300px)'>" + mono + "</style>",
           "<style>@media (max-width: 299px) {" + serif + "} @media (min-width: 300px) {" + mono +
               "}</style>",
           "<style>@layer a {" + serif + "} @media (min-width: 300px) { @layer b {" + mono +
               "} }</style>",
       }) {
    SCOPED_TRACE(styles);
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='80'>" + styles +
            "<text id='label' x='10' y='45' font-family='Switched' font-size='30'>ii</text></svg>",
        warnings, {});
    ASSERT_THAT(parsed.hasError(), testing::IsFalse());
    SVGDocument document = std::move(parsed.result());
    TrustDocumentFontFacesForTesting(document);
    document.registry().ctx().get<components::ResourceManagerContext>().setResourceLoader(
        std::make_unique<VendoredFaceLoader>());
    const auto label = document.querySelector("#label");
    ASSERT_THAT(label, testing::Optional(testing::_));

    const auto selectedAt = [&](int width) {
      document.setCanvasSize(width, 80);
      EXPECT_THAT(label->cast<SVGTextElement>().getComputedTextLength(), testing::Gt(0.0));
      auto& ctx = document.registry().ctx();
      const auto used = ctx.get<TextEngine>().resolveUsedFont(
          label->entityHandle(), Box2d(Vector2d::Zero(), Vector2d(200, 80)), FontMetrics());
      return DescribeFace(ctx.get<FontManager>(), used.font);
    };
    EXPECT_THAT(selectedAt(200), FaceFrom("NotoSerif-Regular.ttf"));
    EXPECT_THAT(selectedAt(400), FaceFrom("NotoMono-Regular.ttf"));
    EXPECT_THAT(selectedAt(200), FaceFrom("NotoSerif-Regular.ttf"));
    EXPECT_THAT(selectedAt(400), FaceFrom("NotoMono-Regular.ttf"));
  }
}

TEST(FontSelection, FontFacesFollowDisabledStylesheets) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="80">
      <style>@font-face { font-family: Fallback; src: url("NotoSerif-Regular.ttf"); }</style>
      <style id="mono">@font-face { font-family: Switched; src: url("NotoMono-Regular.ttf"); }</style>
      <text id="label" x="10" y="45" font-family="Switched, Fallback" font-size="30">ii</text>
    </svg>)svg",
                                            warnings, {});
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());
  TrustDocumentFontFacesForTesting(document);
  document.registry().ctx().get<components::ResourceManagerContext>().setResourceLoader(
      std::make_unique<VendoredFaceLoader>());
  const auto label = document.querySelector("#label");
  const auto mono = document.querySelector("#mono");
  ASSERT_THAT(label, testing::Optional(testing::_));
  ASSERT_THAT(mono, testing::Optional(testing::_));

  const auto selected = [&] {
    EXPECT_THAT(label->cast<SVGTextElement>().getComputedTextLength(), testing::Gt(0.0));
    auto& ctx = document.registry().ctx();
    const auto used = ctx.get<TextEngine>().resolveUsedFont(
        label->entityHandle(), Box2d(Vector2d::Zero(), Vector2d(200, 80)), FontMetrics());
    return DescribeFace(ctx.get<FontManager>(), used.font);
  };
  EXPECT_THAT(selected(), FaceFrom("NotoMono-Regular.ttf"));
  mono->cast<SVGStyleElement>().setDisabled(true);
  EXPECT_THAT(selected(), FaceFrom("NotoSerif-Regular.ttf"));
  mono->cast<SVGStyleElement>().setDisabled(false);
  EXPECT_THAT(selected(), FaceFrom("NotoMono-Regular.ttf"));
}

/// An `@font-face` rule for the family "Same" that uses the vendored font \p file.
std::string SameFamilyRule(std::string_view file) {
  return "@font-face { font-family: Same; src: url('" + std::string(file) + "'); }";
}

std::string StyleElement(std::string_view contents) {
  return "<style>" + std::string(contents) + "</style>";
}

/// A document whose text uses the family "Same".
class SameFamilyDocument {
public:
  explicit SameFamilyDocument(std::string_view styles) : document_(parse(styles)) {
    document_.registry().ctx().get<components::ResourceManagerContext>().setResourceLoader(
        std::make_unique<VendoredFaceLoader>());
  }

  SVGDocument& document() UTILS_LIFETIME_BOUND { return document_; }

  /// Insert a stylesheet with \p contents before the first one.
  void insertFirst(std::string_view contents) {
    SVGStyleElement style = SVGStyleElement::Create(document_);
    SVGElement root = document_.svgElement();
    root.insertBefore(style, root.firstChild());
    style.setContents(contents);
  }

  /// The font that the text uses.
  SelectedFace selected() {
    TrustDocumentFontFacesForTesting(document_);
    const SVGElement label = document_.querySelector("#label").value();
    EXPECT_THAT(label.cast<SVGTextElement>().getComputedTextLength(), testing::Gt(0.0));
    auto& ctx = document_.registry().ctx();
    const auto used = ctx.get<TextEngine>().resolveUsedFont(
        label.entityHandle(), Box2d(Vector2d::Zero(), Vector2d(200, 80)), FontMetrics());
    return DescribeFace(ctx.get<FontManager>(), used.font);
  }

private:
  static SVGDocument parse(std::string_view styles) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='80'>" + std::string(styles) +
            "<text id='label' x='10' y='45' font-family='Same' font-size='30'>ii</text></svg>",
        warnings, {});
    EXPECT_THAT(parsed.hasError(), testing::IsFalse());
    return std::move(parsed.result());
  }

  SVGDocument document_;
};

constexpr std::string_view kSerifFile = "NotoSerif-Regular.ttf";
constexpr std::string_view kMonoFile = "NotoMono-Regular.ttf";
constexpr std::string_view kSansFile = "NotoSans-Regular.ttf";

TEST(FontSelection, LastFontFaceWinsInOneStylesheet) {
  const std::string serif = SameFamilyRule(kSerifFile);
  const std::string mono = SameFamilyRule(kMonoFile);
  EXPECT_THAT(SameFamilyDocument(StyleElement(serif + mono)).selected(), FaceFrom(kMonoFile));
  EXPECT_THAT(SameFamilyDocument(StyleElement(mono + serif)).selected(), FaceFrom(kSerifFile));
}

TEST(FontSelection, RepeatedFontFaceWinsAtItsLastPosition) {
  const std::string serif = SameFamilyRule(kSerifFile);
  const std::string mono = SameFamilyRule(kMonoFile);
  EXPECT_THAT(SameFamilyDocument(StyleElement(serif + mono + serif)).selected(),
              FaceFrom(kSerifFile));
}

TEST(FontSelection, LastFontFaceWinsAcrossStylesheets) {
  const std::string serif = StyleElement(SameFamilyRule(kSerifFile));
  const std::string mono = StyleElement(SameFamilyRule(kMonoFile));
  const std::string sans = StyleElement(SameFamilyRule(kSansFile));
  EXPECT_THAT(SameFamilyDocument(serif + mono).selected(), FaceFrom(kMonoFile));
  EXPECT_THAT(SameFamilyDocument(mono + serif).selected(), FaceFrom(kSerifFile));
  EXPECT_THAT(SameFamilyDocument(serif + mono + sans).selected(), FaceFrom(kSansFile));
  EXPECT_THAT(SameFamilyDocument(sans + serif + mono).selected(), FaceFrom(kMonoFile));
  EXPECT_THAT(SameFamilyDocument(mono + sans + serif).selected(), FaceFrom(kSerifFile));
}

TEST(FontSelection, StylesheetInsertedFirstDoesNotWin) {
  SameFamilyDocument document(StyleElement(SameFamilyRule(kSerifFile)));
  EXPECT_THAT(document.selected(), FaceFrom(kSerifFile));
  document.insertFirst(SameFamilyRule(kMonoFile));
  EXPECT_THAT(document.selected(), FaceFrom(kSerifFile));
}

TEST(FontSelection, RemovedFontFacesAreNotUsed) {
  SameFamilyDocument document(StyleElement(SameFamilyRule(kSerifFile)) + "<style id='last'>" +
                              SameFamilyRule(kMonoFile) + "</style>");
  EXPECT_THAT(document.selected(), FaceFrom(kMonoFile));
  document.document().querySelector("#last").value().remove();
  EXPECT_THAT(document.selected(), FaceFrom(kSerifFile));
}

TEST(FontSelection, NewContentsReplaceTheFontFace) {
  SameFamilyDocument document("<style id='only'>" + SameFamilyRule(kSerifFile) + "</style>");
  EXPECT_THAT(document.selected(), FaceFrom(kSerifFile));
  auto style = document.document().querySelector("#only").value().cast<SVGStyleElement>();
  style.setContents(SameFamilyRule(kMonoFile));
  EXPECT_THAT(document.selected(), FaceFrom(kMonoFile));
  style.setContents(SameFamilyRule(kSerifFile));
  EXPECT_THAT(document.selected(), FaceFrom(kSerifFile));
}

TEST(FontSelection, RemovingOnlyFontFaceInvalidatesRenderedAndMeasuredText) {
  SameFamilyDocument plain("");
  const double fallbackLength = plain.document()
                                    .querySelector("#label")
                                    .value()
                                    .cast<SVGTextElement>()
                                    .getComputedTextLength();
  const SelectedFace fallbackFace = plain.selected();

  SameFamilyDocument document("<style id='only'>" + SameFamilyRule(kMonoFile) + "</style>");
  TrustDocumentFontFacesForTesting(document.document());
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  components::RenderingContext(document.document().registry())
      .instantiateRenderTree(false, warnings);
  const auto label = document.document().querySelector("#label").value().cast<SVGTextElement>();
  const double monoLength = label.getComputedTextLength();
  ASSERT_THAT(document.selected(), FaceFrom(kMonoFile));
  ASSERT_THAT(monoLength, testing::Not(testing::DoubleNear(fallbackLength, 1e-3)));

  // Remove the <style> element, then draw BEFORE measuring text length.
  document.document().querySelector("#only").value().remove();
  components::RenderingContext(document.document().registry())
      .instantiateRenderTree(false, warnings);
  EXPECT_THAT(label.getComputedTextLength(), testing::DoubleNear(fallbackLength, 1e-3));
  EXPECT_THAT(document.selected().familyName, testing::Eq(fallbackFace.familyName));
}

TEST(FontSelection, ClearingOrRenamingFontFaceRuleInvalidatesRenderedText) {
  SameFamilyDocument plain("");
  const double fallbackLength = plain.document()
                                    .querySelector("#label")
                                    .value()
                                    .cast<SVGTextElement>()
                                    .getComputedTextLength();

  // Case 1: clear the rule via setContents("").
  {
    SameFamilyDocument document("<style id='only'>" + SameFamilyRule(kMonoFile) + "</style>");
    TrustDocumentFontFacesForTesting(document.document());
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    components::RenderingContext(document.document().registry())
        .instantiateRenderTree(false, warnings);
    ASSERT_THAT(document.selected(), FaceFrom(kMonoFile));

    auto style = document.document().querySelector("#only").value().cast<SVGStyleElement>();
    style.setContents("");
    components::RenderingContext(document.document().registry())
        .instantiateRenderTree(false, warnings);
    EXPECT_THAT(document.document()
                    .querySelector("#label")
                    .value()
                    .cast<SVGTextElement>()
                    .getComputedTextLength(),
                testing::DoubleNear(fallbackLength, 1e-3));
  }

  // Case 2: rename font-family in the rule via setContents().
  {
    SameFamilyDocument document("<style id='only'>" + SameFamilyRule(kMonoFile) + "</style>");
    TrustDocumentFontFacesForTesting(document.document());
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    components::RenderingContext(document.document().registry())
        .instantiateRenderTree(false, warnings);
    ASSERT_THAT(document.selected(), FaceFrom(kMonoFile));

    auto style = document.document().querySelector("#only").value().cast<SVGStyleElement>();
    style.setContents("@font-face { font-family: Other; src: url('" + std::string(kMonoFile) +
                      "'); }");
    components::RenderingContext(document.document().registry())
        .instantiateRenderTree(false, warnings);
    EXPECT_THAT(document.document()
                    .querySelector("#label")
                    .value()
                    .cast<SVGTextElement>()
                    .getComputedTextLength(),
                testing::DoubleNear(fallbackLength, 1e-3));
  }
}

TEST(FontSelection, UnicodeRangeFormsCompositeFontAndRestrictsCodepoints) {
  const auto measureWith = [](std::string_view styles, std::string_view text) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='80'>" + std::string(styles) +
            "<text id='label' x='10' y='45' font-family='Comp, FallbackFam' font-size='30'>" +
            std::string(text) + "</text></svg>",
        warnings, {});
    EXPECT_THAT(parsed.hasError(), testing::IsFalse());
    SVGDocument document = std::move(parsed.result());
    document.registry().ctx().get<components::ResourceManagerContext>().setResourceLoader(
        std::make_unique<VendoredFaceLoader>());
    TrustDocumentFontFacesForTesting(document);
    return document.querySelector("#label").value().cast<SVGTextElement>().getComputedTextLength();
  };

  const std::string monoAll = "<style>@font-face { font-family: Comp; src: url('" +
                              std::string(kMonoFile) + "'); }</style>";
  const std::string serifAll = "<style>@font-face { font-family: Comp; src: url('" +
                               std::string(kSerifFile) + "'); }</style>";
  const double monoI = measureWith(monoAll, "i");
  const double serifI = measureWith(serifAll, "i");
  const double monoW = measureWith(monoAll, "W");
  const double serifW = measureWith(serifAll, "W");
  ASSERT_THAT(monoI, testing::Not(testing::DoubleNear(serifI, 1e-3)));

  // Composite font: uppercase 'W' (U+0057) uses Mono, lowercase 'i' (U+0069) uses Serif.
  const std::string compositeStyles =
      "<style>"
      "@font-face { font-family: Comp; src: url('" +
      std::string(kMonoFile) +
      "'); unicode-range: U+0041-005A; font-display: swap; }"
      "@font-face { font-family: Comp; src: url('" +
      std::string(kSerifFile) +
      "'); unicode-range: U+0061-007A; font-display: fallback; }"
      "</style>";
  EXPECT_THAT(measureWith(compositeStyles, "W"), testing::DoubleNear(monoW, 1e-3));
  EXPECT_THAT(measureWith(compositeStyles, "i"), testing::DoubleNear(serifI, 1e-3));
  EXPECT_THAT(measureWith(compositeStyles, "Wi"), testing::DoubleNear(monoW + serifI, 1.0));

  // Overlapping unicode-range: later declaration wins for the overlapped code point ('i').
  const std::string overlappingStyles =
      "<style>"
      "@font-face { font-family: Comp; src: url('" +
      std::string(kSerifFile) +
      "'); unicode-range: U+0000-00FF; }"
      "@font-face { font-family: Comp; src: url('" +
      std::string(kMonoFile) +
      "'); unicode-range: U+0069; }"
      "</style>";
  EXPECT_THAT(measureWith(overlappingStyles, "i"), testing::DoubleNear(monoI, 1e-3));
  EXPECT_THAT(measureWith(overlappingStyles, "W"), testing::DoubleNear(serifW, 1e-3));

  // Restricted unicode-range excluding 'i' falls through to the next family in font-family.
  const std::string fallbackStyles =
      "<style>"
      "@font-face { font-family: Comp; src: url('" +
      std::string(kMonoFile) +
      "'); unicode-range: U+0030-0039; }"
      "@font-face { font-family: FallbackFam; src: url('" +
      std::string(kSerifFile) +
      "'); }"
      "</style>";
  EXPECT_THAT(measureWith(fallbackStyles, "i"), testing::DoubleNear(serifI, 1e-3));

  // Earlier single-face restricted family covering uppercase 'W' (excluding U+0020) must still
  // win over a later unrestricted fallback chosen by the space-based primary-font lookup.
  const std::string restrictedBeforeFallback =
      "<style>"
      "@font-face { font-family: Comp; src: url('" +
      std::string(kMonoFile) +
      "'); unicode-range: U+0041-005A; }"
      "@font-face { font-family: FallbackFam; src: url('" +
      std::string(kSerifFile) +
      "'); }"
      "</style>";
  EXPECT_THAT(measureWith(restrictedBeforeFallback, "W"), testing::DoubleNear(monoW, 1e-3));
  EXPECT_THAT(measureWith(restrictedBeforeFallback, "i"), testing::DoubleNear(serifI, 1e-3));
  EXPECT_THAT(measureWith(restrictedBeforeFallback, "Wi"),
              testing::DoubleNear(monoW + serifI, 1.0));
}

TEST(FontSelection, UnicodeRangeSplitsPrimaryLigatureBeforeShaping) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const std::string svg =
      "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='80'>"
      "<style>"
      "@font-face { font-family: FOnly; src: url('" +
      std::string(kMonoFile) +
      "'); unicode-range: U+0066; }"
      "@font-face { font-family: SerifFallback; src: url('" +
      std::string(kSerifFile) +
      "'); }"
      "</style>"
      "<text id='label' x='10' y='45' font-family='FOnly, SerifFallback' font-size='30'>fi</text>"
      "</svg>";
  auto parsed = parser::SVGParser::ParseSVG(svg, warnings, {});
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());
  document.registry().ctx().get<components::ResourceManagerContext>().setResourceLoader(
      std::make_unique<VendoredFaceLoader>());
  TrustDocumentFontFacesForTesting(document);

  SVGTextElement label = document.querySelector("#label").value().cast<SVGTextElement>();
  const double length = label.getComputedTextLength();

  const auto measureSingle = [](std::string_view file, std::string_view text) {
    ParseWarningSink singleWarnings = ParseWarningSink::Disabled();
    auto singleParsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='80'>"
        "<style>@font-face { font-family: Single; src: url('" +
            std::string(file) +
            "'); }</style>"
            "<text id='label' x='10' y='45' font-family='Single' font-size='30'>" +
            std::string(text) + "</text></svg>",
        singleWarnings, {});
    EXPECT_THAT(singleParsed.hasError(), testing::IsFalse());
    SVGDocument singleDoc = std::move(singleParsed.result());
    singleDoc.registry().ctx().get<components::ResourceManagerContext>().setResourceLoader(
        std::make_unique<VendoredFaceLoader>());
    TrustDocumentFontFacesForTesting(singleDoc);
    return singleDoc.querySelector("#label").value().cast<SVGTextElement>().getComputedTextLength();
  };

  // Even when the unrestricted fallback font ligates "fi" into one cluster, 'f' (U+0066) must
  // resolve to FOnly (Mono) and 'i' (U+0069) to SerifFallback (Serif).
  const double monoF = measureSingle(kMonoFile, "f");
  const double serifI = measureSingle(kSerifFile, "i");
  EXPECT_THAT(length, testing::DoubleNear(monoF + serifI, 1.0));

  auto& textEngine = document.registry().ctx().get<TextEngine>();
  const auto& computedText =
      document.registry().get<components::ComputedTextComponent>(label.entityHandle().entity());
  TextLayoutParams params;
  params.fontFamilies = {RcString("FOnly"), RcString("SerifFallback")};
  params.fontSize = Lengthd(30.0, Lengthd::Unit::Px);
  const auto runs = textEngine.layout(computedText, params);
  ASSERT_THAT(runs, testing::Not(testing::IsEmpty()));
  ASSERT_THAT(runs[0].glyphs, testing::SizeIs(2u));
  EXPECT_NE(runs[0].glyphs[0].font ? runs[0].glyphs[0].font : runs[0].font,
            runs[0].glyphs[1].font ? runs[0].glyphs[1].font : runs[0].font);
}

TEST(FontSelection, ColrV1TranslatedLayerIncludedInInkBounds) {
  auto appendBe24 = [](std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 16u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
  };
  auto buildColrV1Font = [&](std::uint16_t glyphId, std::int16_t dx) {
    Registry tmp;
    FontManager fm(tmp);
    const auto fallbackBytes = fm.fontData(fm.fallbackFont());
    std::vector<std::uint8_t> fontBytes(fallbackBytes.begin(), fallbackBytes.end());

    std::vector<std::uint8_t> cpal;
    tests::AppendBe16(cpal, 0u);
    tests::AppendBe16(cpal, 1u);
    tests::AppendBe16(cpal, 1u);
    tests::AppendBe16(cpal, 1u);
    tests::AppendBe32(cpal, 14u);
    tests::AppendBe16(cpal, 0u);
    cpal.push_back(0x00u);
    cpal.push_back(0x00u);
    cpal.push_back(0xFFu);
    cpal.push_back(0xFFu);

    std::vector<std::uint8_t> colr;
    tests::AppendBe16(colr, 1u);
    tests::AppendBe16(colr, 0u);
    tests::AppendBe32(colr, 0u);
    tests::AppendBe32(colr, 0u);
    tests::AppendBe16(colr, 0u);
    tests::AppendBe32(colr, 34u);  // baseGlyphListOffset
    tests::AppendBe32(colr, 0u);   // layerListOffset
    tests::AppendBe32(colr, 0u);   // clipListOffset
    tests::AppendBe32(colr, 0u);   // varIdxMapOffset
    tests::AppendBe32(colr, 0u);   // itemVariationStoreOffset
    tests::AppendBe32(colr, 1u);
    tests::AppendBe16(colr, glyphId);
    tests::AppendBe32(colr, 10u);
    // PaintTranslate (dx, 0) -> PaintGlyph(glyphId) -> PaintSolid(0, 1.0)
    colr.push_back(14u);
    appendBe24(colr, 8u);
    tests::AppendBe16(colr, static_cast<std::uint16_t>(dx));
    tests::AppendBe16(colr, 0u);
    colr.push_back(10u);
    appendBe24(colr, 6u);
    tests::AppendBe16(colr, glyphId);
    colr.push_back(2u);
    tests::AppendBe16(colr, 0u);
    tests::AppendBe16(colr, 0x4000u);

    fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
    return tests::WithSfntTable(fontBytes, "COLR", colr);
  };

  auto findFallbackGlyphA = []() -> std::uint16_t {
    Registry tmp;
    FontManager fm(tmp);
    TextEngine te(fm, tmp);
    TextLayoutParams p;
    p.fontSize = Lengthd(40.0, Lengthd::Unit::Px);
    components::ComputedTextComponent dummy;
    dummy.spans.push_back(
        {.text = RcString("A"), .start = 0, .end = 1, .sourceEntity = entt::null});
    const auto runs = te.layout(dummy, p);
    return (!runs.empty() && !runs[0].glyphs.empty())
               ? static_cast<std::uint16_t>(runs[0].glyphs[0].glyphIndex)
               : std::uint16_t{0};
  };
  const std::uint16_t glyphA = findFallbackGlyphA();
  ASSERT_GT(glyphA, 0u);

  auto measureBounds = [&](bool withColr) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='80'>"
        "<text id='label' x='10' y='45' font-family='ColrTest' font-size='40'>A</text></svg>",
        warnings, {});
    EXPECT_THAT(parsed.hasError(), testing::IsFalse());
    SVGDocument doc = std::move(parsed.result());
    auto& fm = doc.registry().ctx().emplace<FontManager>(doc.registry());
    const auto baseBytes = fm.fontData(fm.fallbackFont());
    std::vector<std::uint8_t> bytes =
        withColr ? buildColrV1Font(glyphA, 1000)
                 : std::vector<std::uint8_t>(baseBytes.begin(), baseBytes.end());
    css::FontFace face;
    face.familyName = RcString("ColrTest");
    face.sources.push_back(css::FontFaceSource{
        .kind = css::FontFaceSource::Kind::Data,
        .payload = std::make_shared<const std::vector<uint8_t>>(std::move(bytes)),
        .trusted = true,
    });
    fm.addFontFace(face);
    doc.registry().ctx().emplace<TextEngine>(fm, doc.registry());
    SVGTextElement label = doc.querySelector("#label").value().cast<SVGTextElement>();
    return label.inkBoundingBox();
  };

  const Box2d plainBounds = measureBounds(false);
  const Box2d colrBounds = measureBounds(true);
  // PublicSans uses 2000 unitsPerEm, so translating by 1000 design units at 40px shifts ink by
  // exactly 20px (within float rounding of the glyph scale).
  EXPECT_NEAR(colrBounds.topLeft.x, plainBounds.topLeft.x + 20.0, 1e-3);
  EXPECT_NEAR(colrBounds.bottomRight.x, plainBounds.bottomRight.x + 20.0, 1e-3);
}

TEST(FontSelection, RepeatedColrV1GlyphStopsAtGeometryWorkBudget) {
  auto appendBe24 = [](std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 16u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
  };
  auto findFallbackGlyphA = []() -> std::uint16_t {
    Registry tmp;
    FontManager fm(tmp);
    TextEngine te(fm, tmp);
    TextLayoutParams p;
    p.fontSize = Lengthd(40.0, Lengthd::Unit::Px);
    components::ComputedTextComponent dummy;
    dummy.spans.push_back(
        {.text = RcString("A"), .start = 0, .end = 1, .sourceEntity = entt::null});
    const auto runs = te.layout(dummy, p);
    return (!runs.empty() && !runs[0].glyphs.empty())
               ? static_cast<std::uint16_t>(runs[0].glyphs[0].glyphIndex)
               : std::uint16_t{0};
  };
  const std::uint16_t glyphA = findFallbackGlyphA();
  ASSERT_GT(glyphA, 0u);

  // Build a COLR v1 font where glyph 'A' has 255 layers: layers 0..253 at dx=0, layer 254 at
  // dx=2000 (40px at 40px/2000upem). 20 repeated 'A's require 5100 layer decodes > 4096 cap, so
  // the final occurrences stop before decoding layer 254.
  constexpr std::uint32_t kLayers = 255u;
  constexpr std::uint32_t kLayerListOff = 44u;
  const std::uint32_t kPayloadStart = kLayerListOff + 4u + kLayers * 4u;
  std::vector<std::uint8_t> cpal;
  tests::AppendBe16(cpal, 0u);
  tests::AppendBe16(cpal, 1u);
  tests::AppendBe16(cpal, 1u);
  tests::AppendBe16(cpal, 1u);
  tests::AppendBe32(cpal, 14u);
  tests::AppendBe16(cpal, 0u);
  cpal.push_back(0x00u);
  cpal.push_back(0x00u);
  cpal.push_back(0xFFu);
  cpal.push_back(0xFFu);

  std::vector<std::uint8_t> payload;
  const std::uint32_t plainPaintRel =
      kPayloadStart - kLayerListOff + static_cast<std::uint32_t>(payload.size());
  payload.push_back(10u);
  appendBe24(payload, 6u);
  tests::AppendBe16(payload, glyphA);
  payload.push_back(2u);
  tests::AppendBe16(payload, 0u);
  tests::AppendBe16(payload, 0x4000u);

  const std::uint32_t shiftedPaintRel =
      kPayloadStart - kLayerListOff + static_cast<std::uint32_t>(payload.size());
  payload.push_back(14u);
  appendBe24(payload, 8u);
  tests::AppendBe16(payload, 2000u);
  tests::AppendBe16(payload, 0u);
  payload.push_back(10u);
  appendBe24(payload, 6u);
  tests::AppendBe16(payload, glyphA);
  payload.push_back(2u);
  tests::AppendBe16(payload, 0u);
  tests::AppendBe16(payload, 0x4000u);

  const std::uint32_t rootPaintAbs = kPayloadStart + static_cast<std::uint32_t>(payload.size());
  payload.push_back(1u);
  payload.push_back(static_cast<std::uint8_t>(kLayers));
  tests::AppendBe32(payload, 0u);

  std::vector<std::uint8_t> colr;
  tests::AppendBe16(colr, 1u);
  tests::AppendBe16(colr, 0u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe16(colr, 0u);
  tests::AppendBe32(colr, 34u);
  tests::AppendBe32(colr, kLayerListOff);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, glyphA);
  tests::AppendBe32(colr, rootPaintAbs - 34u);
  tests::AppendBe32(colr, kLayers);
  for (std::uint32_t i = 0; i + 1u < kLayers; ++i) {
    tests::AppendBe32(colr, plainPaintRel);
  }
  tests::AppendBe32(colr, shiftedPaintRel);
  colr.insert(colr.end(), payload.begin(), payload.end());

  auto measureRepeated = [&](std::string_view text) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='1000' height='80'>"
        "<text id='label' x='10' y='45' font-family='ColrMany' font-size='40'>" +
            std::string(text) + "</text></svg>",
        warnings, {});
    EXPECT_THAT(parsed.hasError(), testing::IsFalse());
    SVGDocument doc = std::move(parsed.result());
    auto& fm = doc.registry().ctx().emplace<FontManager>(doc.registry());
    const auto baseBytes = fm.fontData(fm.fallbackFont());
    std::vector<std::uint8_t> bytes(baseBytes.begin(), baseBytes.end());
    bytes = tests::WithSfntTable(bytes, "CPAL", cpal);
    bytes = tests::WithSfntTable(bytes, "COLR", colr);
    css::FontFace face;
    face.familyName = RcString("ColrMany");
    face.sources.push_back(css::FontFaceSource{
        .kind = css::FontFaceSource::Kind::Data,
        .payload = std::make_shared<const std::vector<uint8_t>>(std::move(bytes)),
        .trusted = true,
    });
    fm.addFontFace(face);
    doc.registry().ctx().emplace<TextEngine>(fm, doc.registry());
    return doc.querySelector("#label").value().cast<SVGTextElement>().inkBoundingBox();
  };

  // With 16 'A's (4080 <= 4096 decodes), the 16th glyph still decodes its dx=2000 layer (40px
  // right). With 20 'A's (5100 > 4096), the budget stops before the 17th-20th glyphs reach layer
  // 254, so bottomRight.x does not grow past the 16th glyph's shifted edge.
  const Box2d sixteenBounds = measureRepeated("AAAAAAAAAAAAAAAA");
  const Box2d twentyBounds = measureRepeated("AAAAAAAAAAAAAAAAAAAA");
  EXPECT_NEAR(twentyBounds.bottomRight.x, sixteenBounds.bottomRight.x, 1e-3);
}

TEST(FontSelection, RestrictedOnlyFamilyFallsBackToEmbeddedFont) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const std::string svg =
      "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='80'>"
      "<style>@font-face { font-family: DigitsOnly; src: url('" +
      std::string(kMonoFile) +
      "'); unicode-range: U+0030-0039; }</style>"
      "<text id='label' x='10' y='45' font-family='DigitsOnly' font-size='30'>A</text>"
      "</svg>";
  auto parsed = parser::SVGParser::ParseSVG(svg, warnings, {});
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());
  document.registry().ctx().get<components::ResourceManagerContext>().setResourceLoader(
      std::make_unique<VendoredFaceLoader>());
  TrustDocumentFontFacesForTesting(document);

  SVGTextElement label = document.querySelector("#label").value().cast<SVGTextElement>();
  (void)label.getComputedTextLength();

  auto& fontManager = document.registry().ctx().get<FontManager>();
  auto& textEngine = document.registry().ctx().get<TextEngine>();
  const FontHandle digitsFace = fontManager.findFont("DigitsOnly");
  const FontHandle embeddedFace = fontManager.fallbackFont();
  ASSERT_NE(digitsFace, FontHandle());
  ASSERT_NE(embeddedFace, FontHandle());
  ASSERT_NE(digitsFace, embeddedFace);
  ASSERT_FALSE(fontManager.hasDefaultFamily());

  const auto& computedText =
      document.registry().get<components::ComputedTextComponent>(label.entityHandle().entity());
  TextLayoutParams params;
  params.fontFamilies = {RcString("DigitsOnly")};
  params.fontSize = Lengthd(30.0, Lengthd::Unit::Px);
  const auto runs = textEngine.layout(computedText, params);
  ASSERT_THAT(runs, testing::Not(testing::IsEmpty()));
  ASSERT_THAT(runs[0].glyphs, testing::SizeIs(1u));
  const FontHandle selected = runs[0].glyphs[0].font ? runs[0].glyphs[0].font : runs[0].font;
  EXPECT_EQ(selected, embeddedFace);
  EXPECT_NE(selected, digitsFace);
}

/// Serves an `@font-face` rule for the family "Same" as `<font file>.css`.
class FontRuleLoader final : public ResourceLoaderInterface {
public:
  std::variant<std::vector<std::uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    if (!url.ends_with(".css")) {
      return ResourceLoaderError::NotFound;
    }
    url.remove_suffix(std::string_view(".css").size());
    const std::string rule = SameFamilyRule(url);
    return std::vector<std::uint8_t>(rule.begin(), rule.end());
  }
};

/// The sources of the font faces of a new document with \p styles, from the weakest to the
/// strongest.
std::vector<std::string> FontFaceSources(std::string_view styles) {
  SameFamilyDocument document(styles);
  Registry& registry = document.document().registry();
  auto& resources = registry.ctx().get<components::ResourceManagerContext>();
  resources.setResourceLoader(std::make_unique<FontRuleLoader>());
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  components::RenderingContext(registry).instantiateRenderTree(false, warnings);
  std::vector<std::string> sources;
  const auto add = [&](const css::FontFace& face) {
    sources.emplace_back(std::get<RcString>(face.sources.at(0).payload));
  };
  if (const auto& order = resources.layeredFontFaceOrder()) {
    for (const std::size_t index : *order) {
      add(resources.fontFaces()[index]);
    }
  } else {
    std::ranges::for_each(resources.fontFaces(), add);
  }
  return sources;
}

TEST(FontSelection, ImportedFontFacesComeBeforeTheOnesOfTheirStylesheet) {
  const std::string importSerif = "@import url('" + std::string(kSerifFile) + ".css');";
  const std::string mono = SameFamilyRule(kMonoFile);
  const std::string sans = SameFamilyRule(kSansFile);
  EXPECT_THAT(FontFaceSources(StyleElement(importSerif + mono)),
              ElementsAre(kSerifFile, kMonoFile));
  EXPECT_THAT(FontFaceSources(StyleElement(sans) + StyleElement(importSerif + mono)),
              ElementsAre(kSansFile, kSerifFile, kMonoFile));
  EXPECT_THAT(FontFaceSources(StyleElement(importSerif + mono) + StyleElement(sans)),
              ElementsAre(kSerifFile, kMonoFile, kSansFile));
}

TEST(FontSelection, FirstDrawWithAFontFaceNeedsNoFontRefresh) {
  SameFamilyDocument document(StyleElement(SameFamilyRule(kSerifFile)));
  TrustDocumentFontFacesForTesting(document.document());
  Registry& registry = document.document().registry();
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  components::RenderingContext(registry).instantiateRenderTree(false, warnings);
  ASSERT_THAT(registry.ctx().contains<TextEngine>(), testing::IsTrue());
  EXPECT_THAT(registry.ctx().get<TextEngine>().needsFontResourceRefresh(), testing::IsFalse());
  EXPECT_THAT(document.document().refreshFontResources(), testing::IsFalse());
}

TEST(FontSelection, LayeredFontFacesUseCurrentDocumentPrecedence) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="80">
      <style id="order">@layer base, theme;</style>
      <style>
        @layer theme {
          @layer text {
            @font-face { font-family: LayeredAlias; src: url("NotoSerif-Regular.ttf"); }
          }
        }
      </style>
      <style>
        @layer base {
          @font-face { font-family: LayeredAlias; src: url("NotoMono-Regular.ttf"); }
        }
      </style>
      <text id="label" x="10" y="45" font-family="LayeredAlias" font-size="30">iiiiiiii</text>
    </svg>)svg";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, {});
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  auto document = std::move(parsed.result());
  // VendoredFaceLoader only serves the packaged fixture fonts. The Tiny backend requires
  // explicit trust for those bytes, as in the rest of the hermetic image suite.
  TrustDocumentFontFacesForTesting(document);
  const auto label = document.querySelector("#label");
  const auto order = document.querySelector("#order");
  ASSERT_THAT(label, testing::Optional(testing::_));
  ASSERT_THAT(order, testing::Optional(testing::_));
  const auto text = label->cast<SVGTextElement>();
  auto& resources = document.registry().ctx().get<components::ResourceManagerContext>();
  components::StyleSystem::synchronizeDocumentFontFaces(document.registry());
  EXPECT_THAT(resources.pendingFontFaceCount(), Eq(2u));
  components::StyleSystem::synchronizeDocumentFontFaces(document.registry());
  EXPECT_THAT(resources.pendingFontFaceCount(), Eq(2u));
  const auto initialOrder = resources.layeredFontFaceOrder();
  ASSERT_THAT(initialOrder, testing::Optional(SizeIs(2)));

  const auto selected = [&] {
    auto& ctx = document.registry().ctx();
    auto& engine = ctx.get<TextEngine>();
    const auto used = engine.resolveUsedFont(
        label->entityHandle(), Box2d(Vector2d::Zero(), Vector2d(200, 80)), FontMetrics());
    return DescribeFace(ctx.get<FontManager>(), used.font);
  };

  EXPECT_THAT(text.getComputedTextLength(), testing::Gt(0.0));
  EXPECT_THAT(selected(), FaceFrom(kEmbeddedFallback));
  resources.setResourceLoader(std::make_unique<VendoredFaceLoader>());
  const double before = text.getComputedTextLength();
  EXPECT_THAT(before, testing::Gt(0.0));
  EXPECT_THAT(selected(), FaceFrom("NotoSerif-Regular.ttf"));
  EXPECT_THAT(resources.layeredFontFaceOrder(), Eq(initialOrder));
  const auto revision = [&] {
    return document.registry().ctx().get<FontManager>().familySelectionRevision();
  };
  const auto originalRevision = revision();
  EXPECT_THAT(text.getComputedTextLength(), Eq(before));
  EXPECT_THAT(revision(), Eq(originalRevision));
  EXPECT_THAT(resources.pendingFontFaceCount(), Eq(0u));
  const auto resourceEntries = resources.fontFaces().size();
  const auto fetchAttempts = resources.fetchSecurityStats().attempts;
  order->cast<SVGStyleElement>().setContents("@layer theme, base;");
  const double after = text.getComputedTextLength();
  EXPECT_THAT(after, testing::Gt(0.0));
  EXPECT_THAT(after, testing::Ne(before));
  EXPECT_THAT(selected(), FaceFrom("NotoMono-Regular.ttf"));
  EXPECT_THAT(revision(), testing::Gt(originalRevision));
  EXPECT_THAT(resources.fontFaces(), SizeIs(resourceEntries));
  EXPECT_THAT(resources.fetchSecurityStats().attempts, Eq(fetchAttempts));

  css::FontFace programmatic;
  programmatic.familyName = "ProgrammaticAlias";
  programmatic.sources.push_back(css::FontFaceSource{
      .kind = css::FontFaceSource::Kind::Data,
      .payload = std::make_shared<const std::vector<std::uint8_t>>(
          VendoredFontBytes().at("NotoSerif-Regular.ttf")),
      .formatHint = {},
      .techHints = {},
      .trusted = true,
  });
  resources.addFontFaces(std::span(&programmatic, 1));
  EXPECT_THAT(text.getComputedTextLength(), Eq(after));
  auto& fonts = document.registry().ctx().get<FontManager>();
  EXPECT_THAT(DescribeFace(fonts, fonts.findFont("ProgrammaticAlias")),
              FaceFrom("NotoSerif-Regular.ttf"));

  Renderer renderer;
  renderer.draw(document);
  EXPECT_THAT(selected(), FaceFrom("NotoMono-Regular.ttf"));
  EXPECT_THAT(renderer.takeSnapshot().empty(), testing::IsFalse());
}

TEST(FontSelection, GenericFamiliesResolveToVendoredFaces) {
  HermeticFontSet fonts;

  EXPECT_THAT(fonts.select("serif"), FaceFrom("NotoSerif-Regular.ttf"));
  EXPECT_THAT(fonts.select("sans-serif"), FaceFrom("NotoSans-Regular.ttf"));
  EXPECT_THAT(fonts.select("monospace"), FaceFrom("NotoMono-Regular.ttf"));
  EXPECT_THAT(fonts.select("cursive"), FaceFrom("Yellowtail-Regular.ttf"));
  EXPECT_THAT(fonts.select("fantasy"), FaceFrom("SedgwickAveDisplay-Regular.ttf"));
}

TEST(FontSelection, NamedFamiliesResolveToVendoredFaces) {
  HermeticFontSet fonts;

  EXPECT_THAT(fonts.select("Noto Sans"), FaceFrom("NotoSans-Regular.ttf"));
  EXPECT_THAT(fonts.select("Source Sans Pro"), FaceFrom("SourceSansPro-Regular.ttf"));
  EXPECT_THAT(fonts.select("Mplus 1p"), FaceFrom("MPLUS1p-Regular.ttf"));
  EXPECT_THAT(fonts.select("Noto Sans Arabic"), FaceFrom("NotoSansArabic-Regular.ttf"));
}

TEST(FontSelection, BoldRequestSelectsTheBoldFace) {
  HermeticFontSet fonts;

  EXPECT_THAT(fonts.select("sans-serif", 700, 0, 5), FaceFrom("NotoSans-Bold.ttf"));
  EXPECT_THAT(fonts.select("Noto Sans", 700, 0, 5), FaceFrom("NotoSans-Bold.ttf"));
}

TEST(FontSelection, ItalicRequestSelectsTheItalicFace) {
  HermeticFontSet fonts;

  EXPECT_THAT(fonts.select("Noto Sans", 400, 1, 5), FaceFrom("NotoSans-Italic.ttf"));
}

TEST(FontSelection, BoldItalicRequestSelectsAvailableItalicFaceBeforeUprightBold) {
  // The vendored set has separate Bold and Italic files, but no BoldItalic file. CSS face
  // matching prioritizes style over weight; this identifies the face, not synthetic-bold output.
  HermeticFontSet fonts;
  const SelectedFace expected{"NotoSans-Italic.ttf", "Noto Sans", 400, 1};
  EXPECT_EQ(fonts.select("Noto Sans", 700, 1, 5), expected);
  EXPECT_EQ(ResolveDocumentFace(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 60">
      <text x="4" y="38" style="font: bold italic 28px Noto Sans">Ab</text>
    </svg>)svg"),
            expected);
}

TEST(FontSelection, OnlyRegularAndBoldWeightsAreRegistered) {
  // Thin, Light and Black Noto Sans files are vendored but deliberately not registered, so light
  // requests resolve to Regular and heavy ones to Bold.
  HermeticFontSet fonts;

  EXPECT_THAT(fonts.select("Noto Sans", 100, 0, 5), FaceFrom("NotoSans-Regular.ttf"));
  EXPECT_THAT(fonts.select("Noto Sans", 300, 0, 5), FaceFrom("NotoSans-Regular.ttf"));
  EXPECT_THAT(fonts.select("Noto Sans", 900, 0, 5), FaceFrom("NotoSans-Bold.ttf"));
}

TEST(FontSelection, FamilyInheritedFromTheRootResolvesToTheRegularFace) {
  const SelectedFace expected{"NotoSans-Regular.ttf", "Noto Sans", 400, 0};
  EXPECT_EQ(ResolveDocumentFace(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 40" font-family="Noto Sans">
      <text x="4" y="32">label</text>
    </svg>)svg"),
            expected);
}

TEST(FontSelection, UnknownFamilyFallsBackToTheEmbeddedFace) {
  HermeticFontSet fonts;

  EXPECT_THAT(fonts.select("Invalid"), FaceFrom(kEmbeddedFallback));
}

TEST(FontSelection, DocumentGenericFamilyResolvesThroughTheTextPipeline) {
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("sans-serif")),
              FaceFrom("NotoSans-Regular.ttf"));
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("serif")), FaceFrom("NotoSerif-Regular.ttf"));
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("monospace")),
              FaceFrom("NotoMono-Regular.ttf"));
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("cursive")),
              FaceFrom("Yellowtail-Regular.ttf"));
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("fantasy")),
              FaceFrom("SedgwickAveDisplay-Regular.ttf"));
}

TEST(FontSelection, DocumentBoldGenericFamilyResolvesToTheBoldFace) {
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("sans-serif", R"(font-weight="bold")")),
              FaceFrom("NotoSans-Bold.ttf"));
}

// The suite sets serif as the user agent's default family, as resvg's harness does, so a family
// list that matches nothing renders in the serif face rather than the product's embedded face.
TEST(FontSelection, UnmatchedFamilyListUsesTheSuiteDefaultFamily) {
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("Invalid")), FaceFrom("NotoSerif-Regular.ttf"));
}

TEST(FontSelection, FullyUnknownFamilyListFallsBackToTheEmbeddedFace) {
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("Invalid"), ""), FaceFrom(kEmbeddedFallback));
}

TEST(FontSelection, UnmatchedFamilyListUsesTheDefaultFamilyFaceForTheRequest) {
  EXPECT_THAT(
      ResolveDocumentFace(TextSvgWithFamily("Invalid", R"(font-weight="bold")"), "Noto Sans"),
      FaceFrom("NotoSans-Bold.ttf"));
  EXPECT_THAT(
      ResolveDocumentFace(TextSvgWithFamily("Invalid", R"(font-style="italic")"), "Noto Sans"),
      FaceFrom("NotoSans-Italic.ttf"));
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("Invalid"), "Noto Sans"),
              FaceFrom("NotoSans-Regular.ttf"));
}

TEST(FontSelection, ChUnitOfAnUnmatchedFamilyListUsesTheDefaultFamily) {
  HermeticFontSet fonts;
  FontManager& fontManager = fonts.fontManager();
  TextEngine engine(fontManager, fonts.registry());
  const std::vector<RcString> unmatched = {RcString("Invalid")};
  const std::vector<RcString> mono = {RcString("Noto Mono")};

  fontManager.setDefaultFamily("monospace");
  const std::optional<double> defaultCh = engine.measureChUnitInEm(unmatched);
  const std::optional<double> monoCh = engine.measureChUnitInEm(mono);
  ASSERT_THAT(defaultCh, testing::Optional(testing::Gt(0.0)));
  EXPECT_THAT(defaultCh, testing::Eq(monoCh));

  fontManager.setDefaultFamily("");
  EXPECT_THAT(engine.measureChUnitInEm(unmatched), testing::Ne(monoCh));
}

/// Parses @p svg with the hermetic fonts and @p defaultFamily as the default family.
SVGDocument ParseWithHermeticFonts(std::string_view svg, std::string_view defaultFamily) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  parser::SVGParser::Options options;
  auto result = parser::SVGParser::ParseSVG(svg, warnings, options);
  EXPECT_FALSE(result.hasError()) << "Parse error: " << result.error();
  SVGDocument document = std::move(result.result());
  RegisterFontsFromDirectoryForTesting(document, TestFontsDir());
  document.registry().ctx().get<FontManager>().setDefaultFamily(defaultFamily);
  return document;
}

/// The computed text length of the first `<text>` element, which lays it out when needed.
double FirstTextLength(SVGDocument& document) {
  std::optional<SVGElement> text = document.querySelector("text");
  EXPECT_TRUE(text.has_value()) << "SVG under test has no <text> element";
  return text ? text->cast<SVGTextElement>().getComputedTextLength() : 0.0;
}

std::string RectSvgWithFamily(std::string_view family) {
  return std::string(R"(<svg width="200" height="200" xmlns="http://www.w3.org/2000/svg">)"
                     R"(<rect width="4ch" height="10" font-size="20" font-family=")")
      .append(family)
      .append("\"/></svg>");
}

/// The width of the first `<rect>` element's bounds after rendering @p document, which computes
/// its path with the measured `ch`.
double FirstRectWidth(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  std::optional<SVGElement> rect = document.querySelector("rect");
  EXPECT_TRUE(rect.has_value()) << "SVG under test has no <rect> element";
  const std::optional<Box2d> bounds =
      rect ? rect->cast<SVGGeometryElement>().worldBounds() : std::nullopt;
  EXPECT_TRUE(bounds.has_value()) << "<rect> has no bounds";
  return bounds ? bounds->width() : 0.0;
}

TEST(FontSelection, DefaultFamilyChangeLaysOutPreparedTextAgain) {
  SVGDocument document = ParseWithHermeticFonts(TextSvgWithFamily("Invalid"), "");
  SVGDocument monoDocument = ParseWithHermeticFonts(TextSvgWithFamily("Noto Mono"), "");
  const double fallbackLength = FirstTextLength(document);
  const double monoLength = FirstTextLength(monoDocument);
  ASSERT_THAT(fallbackLength, testing::Ne(monoLength));

  document.registry().ctx().get<FontManager>().setDefaultFamily("monospace");
  EXPECT_TRUE(document.refreshFontResources());
  EXPECT_THAT(FirstTextLength(document), testing::DoubleEq(monoLength));
}

TEST(FontSelection, GenericFamilyMappingChangeLaysOutPreparedTextAgain) {
  SVGDocument document = ParseWithHermeticFonts(TextSvgWithFamily("serif"), "");
  SVGDocument monoDocument = ParseWithHermeticFonts(TextSvgWithFamily("Noto Mono"), "");
  const double serifLength = FirstTextLength(document);
  const double monoLength = FirstTextLength(monoDocument);
  ASSERT_THAT(serifLength, testing::Ne(monoLength));

  document.registry().ctx().get<FontManager>().setGenericFamilyMapping("serif", "Noto Mono");
  EXPECT_TRUE(document.refreshFontResources());
  EXPECT_THAT(FirstTextLength(document), testing::DoubleEq(monoLength));
}

TEST(FontSelection, DefaultFamilyChangeRecomputesChUnitShapes) {
  SVGDocument document = ParseWithHermeticFonts(RectSvgWithFamily("Invalid"), "");
  SVGDocument monoDocument = ParseWithHermeticFonts(RectSvgWithFamily("Noto Mono"), "");
  const double fallbackWidth = FirstRectWidth(document);
  const double monoWidth = FirstRectWidth(monoDocument);
  ASSERT_THAT(fallbackWidth, testing::Ne(monoWidth));

  document.registry().ctx().get<FontManager>().setDefaultFamily("monospace");
  EXPECT_TRUE(document.refreshFontResources());
  EXPECT_THAT(FirstRectWidth(document), testing::DoubleEq(monoWidth));
}

/// Supplies one family from the hermetic Noto Mono bytes.
class SingleFamilyProvider final : public FontFamilyProvider {
public:
  explicit SingleFamilyProvider(std::string family) : family_(std::move(family)) {}

  std::vector<FontFamilyInfo> families() const override { return {{family_}}; }

  bool hasFamily(std::string_view family) const override {
    return StringUtils::Equals<StringComparison::IgnoreCase>(family, family_);
  }

  std::vector<uint8_t> loadFamilyData(std::string_view family,
                                      const FontFaceRequest&) const override {
    return hasFamily(family) ? bytes_ : std::vector<uint8_t>();
  }

private:
  std::string family_;
  std::vector<uint8_t> bytes_ = ReadFile(TestFontsDir() / "NotoMono-Regular.ttf");
};

TEST(FontSelection, FontProviderChangeLaysOutPreparedTextAgain) {
  const SingleFamilyProvider provider("Provided Mono");
  SVGDocument document = ParseWithHermeticFonts(TextSvgWithFamily("Provided Mono"), "");
  SVGDocument monoDocument = ParseWithHermeticFonts(TextSvgWithFamily("Noto Mono"), "");
  const double fallbackLength = FirstTextLength(document);
  const double monoLength = FirstTextLength(monoDocument);
  ASSERT_THAT(fallbackLength, testing::Ne(monoLength));

  document.registry().ctx().get<FontManager>().setFontProvider(&provider);
  EXPECT_TRUE(document.refreshFontResources());
  EXPECT_THAT(FirstTextLength(document), testing::DoubleEq(monoLength));
}

TEST(FontSelection, FamilyListSkipsAnUnknownFamily) {
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("Invalid, Noto Sans")),
              FaceFrom("NotoSans-Regular.ttf"));
}

TEST(FontSelection, FamilyListPrefersTheFirstAvailableFamily) {
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("'Source Sans Pro', Noto Sans, serif")),
              FaceFrom("SourceSansPro-Regular.ttf"));
}

TEST(FontSelection, QuotedFamilyNameContainingADigitResolves) {
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("&apos;Mplus 1p&apos;")),
              FaceFrom("MPLUS1p-Regular.ttf"));
}

TEST(FontSelection, UnquotedFamilyNameContainingADigitIsRejected) {
  // `1p` is a dimension token, not an identifier, so the declaration is invalid and font-family
  // keeps its initial `serif` value. Quoting the name is required to select this family.
  EXPECT_THAT(ResolveDocumentFace(TextSvgWithFamily("Mplus 1p")),
              FaceFrom("NotoSerif-Regular.ttf"));
}

TEST(FontSelection, CoverageFallbackSelectsAFaceSupportingTheCodepoint) {
  HermeticFontSet fonts;
  TextEngine engine(fonts.fontManager(), fonts.registry());

  components::ComputedTextComponent text;
  components::ComputedTextComponent::TextSpan span;
  span.text = RcString("\u534a");  // Absent from Noto Sans; only the Japanese face covers it.
  span.start = 0;
  span.end = span.text.size();
  span.startsNewChunk = true;
  text.spans.push_back(span);

  TextLayoutParams params;
  params.fontFamilies.emplace_back(RcString("Noto Sans"));
  params.fontSize = Lengthd(48, Lengthd::Unit::Px);
  params.viewBox = Box2d(Vector2d::Zero(), Vector2d(200, 200));
  params.fontMetrics = FontMetrics();

  const std::vector<TextRun> runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, SizeIs(1));
  // The run keeps the span's face; the glyph it cannot render carries the covering face.
  EXPECT_THAT(DescribeFace(fonts.fontManager(), runs[0].font), FaceFrom("NotoSans-Regular.ttf"));
  EXPECT_THAT(DescribeFace(fonts.fontManager(), GlyphFont(runs[0], runs[0].glyphs[0])),
              FaceFrom("MPLUS1p-Regular.ttf"));
}

/// The face that draws one laid-out glyph, identified by the source codepoint it starts at.
struct GlyphFace {
  char32_t codepoint = 0;  ///< First codepoint of the glyph's source cluster.
  std::string source;      ///< Vendored font filename, or \ref kEmbeddedFallback.
  bool drawn = true;       ///< False when the glyph is `.notdef`, which renderers skip.

  bool operator==(const GlyphFace&) const = default;
};

std::ostream& operator<<(std::ostream& os, const GlyphFace& face) {
  return os << "GlyphFace{U+" << std::hex << static_cast<uint32_t>(face.codepoint) << std::dec
            << ", source=\"" << face.source << "\", drawn=" << face.drawn << "}";
}

/**
 * Lays out @p utf8 as one span and reports the face that draws each glyph, in source order, so a
 * per-cluster selection error names the cluster and the face instead of a pixel count.
 *
 * Glyphs are sorted by source cluster because the full-text tier returns right-to-left glyphs in
 * visual order while the simple tier keeps logical order.
 */
std::vector<GlyphFace> LayOutGlyphFaces(std::string_view utf8,
                                        std::initializer_list<const char*> families) {
  HermeticFontSet fonts;
  TextEngine engine(fonts.fontManager(), fonts.registry());

  components::ComputedTextComponent text;
  components::ComputedTextComponent::TextSpan span;
  span.text = RcString(utf8);
  span.start = 0;
  span.end = span.text.size();
  span.startsNewChunk = true;
  text.spans.push_back(span);

  TextLayoutParams params;
  for (const char* family : families) {
    params.fontFamilies.emplace_back(RcString(family));
  }
  params.fontSize = Lengthd(32, Lengthd::Unit::Px);
  params.viewBox = Box2d(Vector2d::Zero(), Vector2d(200, 200));
  params.fontMetrics = FontMetrics();

  const std::vector<TextRun> runs = engine.layout(text, params);
  EXPECT_THAT(runs, SizeIs(1));
  if (runs.empty()) {
    return {};
  }

  std::vector<TextGlyph> glyphs = runs[0].glyphs;
  std::stable_sort(glyphs.begin(), glyphs.end(),
                   [](const TextGlyph& a, const TextGlyph& b) { return a.cluster < b.cluster; });
  std::vector<GlyphFace> result;
  for (const TextGlyph& glyph : glyphs) {
    const char32_t codepoint = std::get<0>(Utf8::NextCodepoint(utf8.substr(glyph.cluster)));
    result.push_back({codepoint,
                      DescribeFace(fonts.fontManager(), GlyphFont(runs[0], glyph)).source,
                      glyph.glyphIndex != 0});
  }
  return result;
}

TEST(FontSelection, PerClusterFallbackKeepsThePrimaryFaceForClustersItCovers) {
  // Mplus 1p covers the CJK, the space and nothing Arabic, so only the Arabic clusters fall back,
  // to Amiri. A whole-span choice would either drop the Arabic glyphs or draw the CJK in a face
  // without them.
  EXPECT_THAT(
      LayOutGlyphFaces("\u65e5\u672c \u062f\u0627\u0644", {"Mplus 1p"}),
      ElementsAre(
          GlyphFace{U'\u65e5', "MPLUS1p-Regular.ttf"}, GlyphFace{U'\u672c', "MPLUS1p-Regular.ttf"},
          GlyphFace{U' ', "MPLUS1p-Regular.ttf"}, GlyphFace{U'\u062f', "Amiri-Regular.ttf"},
          GlyphFace{U'\u0627', "Amiri-Regular.ttf"}, GlyphFace{U'\u0644', "Amiri-Regular.ttf"}));
}

TEST(FontSelection, PerClusterFallbackUsesTheFirstCoveringFaceInFileNameOrder) {
  // Amiri and Noto Sans Arabic both cover Arabic, and no listed family does. The clusters take the
  // first covering face in registration order, which is file-name order, as in resvg's harness.
  EXPECT_THAT(LayOutGlyphFaces("\u062f\u0627\u0644", {"Noto Sans"}),
              AllOf(SizeIs(3), Each(Field("source", &GlyphFace::source, Eq("Amiri-Regular.ttf")))));
}

TEST(FontSelection, PerClusterFallbackPrefersTheNextListedFamilyThatCoversTheCluster) {
  // Noto Emoji has no Latin letters. Every vendored text face covers `A`, so the listed family
  // must win over the registration order of the other faces.
  EXPECT_THAT(LayOutGlyphFaces("\U0001F600A", {"Noto Emoji", "Yellowtail"}),
              ElementsAre(GlyphFace{U'\U0001F600', "NotoEmoji-Regular.ttf"},
                          GlyphFace{U'A', "Yellowtail-Regular.ttf"}));
}

TEST(FontSelection, PerClusterFallbackMovesACombiningMarkWithItsBase) {
  // Yellowtail lacks U+0301, and `q` has no precomposed acute form. The base and its mark fall
  // back together to the next listed family covering both; the neighbors keep Yellowtail. The
  // full-text tier reports the mark glyph under its base's cluster, so only the ends are fixed.
  const std::vector<GlyphFace> faces = LayOutGlyphFaces("aq\u0301b", {"Yellowtail", "Noto Serif"});
  ASSERT_THAT(faces, SizeIs(4));
  EXPECT_THAT(faces.front(), Eq(GlyphFace{U'a', "Yellowtail-Regular.ttf"}));
  EXPECT_THAT(faces.back(), Eq(GlyphFace{U'b', "Yellowtail-Regular.ttf"}));
  EXPECT_THAT(std::vector<GlyphFace>(faces.begin() + 1, faces.end() - 1),
              Each(AllOf(Field("source", &GlyphFace::source, Eq("NotoSerif-Regular.ttf")),
                         Field("drawn", &GlyphFace::drawn, Eq(true)))));
}

TEST(FontSelection, PerClusterFallbackKeepsAnIndicSyllableInOneFace) {
  // Yellowtail has no Devanagari. Every glyph of the syllable, including the virama, the second
  // consonant and the vowel sign that a shaper merges into the syllable's cluster, must come from
  // the face that covers it and must not be `.notdef`.
  const std::vector<GlyphFace> faces =
      LayOutGlyphFaces("a\u0938\u094d\u0924\u0947", {"Yellowtail", "Noto Sans Devanagari"});
  ASSERT_THAT(faces, SizeIs(testing::Ge(2u)));
  EXPECT_THAT(faces.front(), Eq(GlyphFace{U'a', "Yellowtail-Regular.ttf"}));
  EXPECT_THAT(std::vector<GlyphFace>(faces.begin() + 1, faces.end()),
              Each(AllOf(Field("source", &GlyphFace::source, Eq("NotoSansDevanagari-Regular.ttf")),
                         Field("drawn", &GlyphFace::drawn, Eq(true)))));
}

/// A font manager with a face that covers no Latin letters as "Primary", \p decoys more such faces,
/// and Yellowtail as "Covering". Spans list the families in that order, so a Latin cluster's
/// fallback search tries every decoy before the covering face.
class FallbackBudgetFontSet {
public:
  explicit FallbackBudgetFontSet(int decoys) : fontManager_(registry_) {
    add("NotoEmoji-Regular.ttf", "Primary");
    for (int index = 0; index < decoys; ++index) {
      // Distinct trailing padding keeps identical font bytes from sharing one loaded face.
      add("NotoEmoji-Regular.ttf", "Decoy" + std::to_string(index),
          4u * static_cast<size_t>(index + 1));
    }
    add("Yellowtail-Regular.ttf", "Covering");
  }

  /// Lays out \p utf8 in "Primary" and reports the face that draws each glyph.
  std::vector<GlyphFace> layOut(std::string_view utf8) {
    TextEngine engine(fontManager_, registry_);
    components::ComputedTextComponent text;
    components::ComputedTextComponent::TextSpan span;
    span.text = RcString(utf8);
    span.start = 0;
    span.end = span.text.size();
    span.startsNewChunk = true;
    text.spans.push_back(span);
    TextLayoutParams params;
    params.fontFamilies = families_;
    params.fontSize = Lengthd(32, Lengthd::Unit::Px);
    params.viewBox = Box2d(Vector2d::Zero(), Vector2d(200, 200));
    params.fontMetrics = FontMetrics();
    const std::vector<TextRun> runs = engine.layout(text, params);
    coverageEntries_ = engine.fallbackCoverageEntriesForTesting();
    EXPECT_THAT(runs, SizeIs(1));
    std::vector<GlyphFace> result;
    for (const TextRun& run : runs) {
      for (const TextGlyph& glyph : run.glyphs) {
        result.push_back({std::get<0>(Utf8::NextCodepoint(utf8.substr(glyph.cluster))),
                          DescribeFace(fontManager_, GlyphFont(run, glyph)).source,
                          glyph.glyphIndex != 0});
      }
    }
    return result;
  }

  /// Coverage answers fallback retained during the last \ref layOut.
  std::size_t coverageEntries() const { return coverageEntries_; }

private:
  void add(const std::string& file, const std::string& family, size_t padding = 0) {
    std::vector<uint8_t> bytes = ReadFile(TestFontsDir() / file);
    bytes.resize(bytes.size() + padding, 0);
    css::FontFaceSource source;
    source.kind = css::FontFaceSource::Kind::Data;
    source.payload = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
    source.trusted = true;
    css::FontFace face;
    face.familyName = RcString(family);
    face.sources.push_back(std::move(source));
    fontManager_.addFontFace(face);
    families_.emplace_back(RcString(family));
  }

  Registry registry_;
  FontManager fontManager_;
  SmallVector<RcString, 1> families_;
  std::size_t coverageEntries_ = 0;
};

TEST(FontSelection, FallbackReadsTheDeclaredFacesOncePerLayout) {
  // Every span needs fallback for its Arabic letter, which Noto Sans lacks. The registered faces'
  // family list is read once for the layout rather than once per span, so fallback work does not
  // grow with the number of spans times the number of faces.
  HermeticFontSet fonts;
  TextEngine engine(fonts.fontManager(), fonts.registry());

  constexpr size_t kSpans = 8;
  components::ComputedTextComponent text;
  for (size_t index = 0; index < kSpans; ++index) {
    components::ComputedTextComponent::TextSpan span;
    span.text = RcString("\u062f");
    span.start = 0;
    span.end = span.text.size();
    span.startsNewChunk = index == 0;
    text.spans.push_back(span);
  }

  TextLayoutParams params;
  params.fontFamilies.emplace_back(RcString("Noto Sans"));
  params.fontSize = Lengthd(32, Lengthd::Unit::Px);
  params.viewBox = Box2d(Vector2d::Zero(), Vector2d(200, 200));
  params.fontMetrics = FontMetrics();

  const std::vector<TextRun> runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(kSpans));
  EXPECT_THAT(engine.declaredFamilyListBuildsForTesting(), Eq(1u));
}

TEST(FontSelection, FallbackSearchesEveryCandidateFaceForAShortSpan) {
  // One Latin letter must reach the covering face after 40 faces that lack it, even though that
  // takes more coverage queries than a one-byte span's per-byte grant.
  FallbackBudgetFontSet fonts(40);
  EXPECT_THAT(fonts.layOut("B"), ElementsAre(GlyphFace{U'B', "Yellowtail-Regular.ttf", true}));
}

TEST(FontSelection, FallbackStopsSearchingOnceTheQueryGrantIsSpent) {
  // Each distinct Latin letter costs about 42 coverage queries (the primary face, 40 decoys and
  // the covering face) against a grant of 32 per byte, so early letters fall back and the last
  // ones stay `.notdef` on the primary face.
  FallbackBudgetFontSet fonts(40);
  const std::vector<GlyphFace> faces = fonts.layOut("BCDEFGHIJKLMNOPQ");
  ASSERT_THAT(faces, SizeIs(16));
  EXPECT_THAT(faces.front(), Eq(GlyphFace{U'B', "Yellowtail-Regular.ttf", true}));
  EXPECT_THAT(faces.back(), Eq(GlyphFace{U'Q', "NotoEmoji-Regular.ttf", false}));
}

TEST(FontSelection, FallbackCoverageMemoryStaysBoundedForManyDistinctCodepoints) {
  // 1000 distinct CJK codepoints that no registered face covers, against 41 candidate faces: the
  // query grant allows every lookup, but the retained answers must stay within a fixed bound so a
  // document cannot grow fallback memory with its text length times its face count.
  FallbackBudgetFontSet fonts(40);
  std::string text;
  for (char32_t codepoint = U'一'; codepoint < U'一' + 1000; ++codepoint) {
    Utf8::Append(codepoint, std::back_inserter(text));
  }
  const std::vector<GlyphFace> faces = fonts.layOut(text);
  ASSERT_THAT(faces, SizeIs(1000));
  EXPECT_THAT(faces, Each(Field("drawn", &GlyphFace::drawn, Eq(false))));
  EXPECT_THAT(fonts.coverageEntries(), testing::Le(TextEngine::kMaximumFallbackCoverageEntries));
}

TEST(FontSelection, FallbackFaceKernsAcrossAPaintOnlySpanBoundary) {
  // Noto Emoji has no Latin, so both letters of "AV" fall back to Noto Sans, which kerns the pair.
  // Splitting the text into two spans that differ only in paint must not change the spacing.
  HermeticFontSet fonts;
  TextEngine engine(fonts.fontManager(), fonts.registry());
  TextLayoutParams params;
  params.fontFamilies.emplace_back(RcString("Noto Emoji"));
  params.fontFamilies.emplace_back(RcString("Noto Sans"));
  params.fontSize = Lengthd(64, Lengthd::Unit::Px);
  params.viewBox = Box2d(Vector2d::Zero(), Vector2d(200, 200));
  params.fontMetrics = FontMetrics();

  const auto makeSpan = [](std::string_view utf8, bool startsNewChunk) {
    components::ComputedTextComponent::TextSpan span;
    span.text = RcString(utf8);
    span.start = 0;
    span.end = span.text.size();
    span.startsNewChunk = startsNewChunk;
    return span;
  };
  components::ComputedTextComponent unsplit;
  unsplit.spans.push_back(makeSpan("AV", true));
  components::ComputedTextComponent split;
  split.spans.push_back(makeSpan("A", true));
  auto paintOnly = makeSpan("V", false);
  paintOnly.paintOrder.order = {PaintComponent::Stroke, PaintComponent::Fill,
                                PaintComponent::Markers};
  split.spans.push_back(std::move(paintOnly));

  const auto glyphXs = [&](const components::ComputedTextComponent& text) {
    std::vector<double> xs;
    for (const TextRun& run : engine.layout(text, params)) {
      for (const TextGlyph& glyph : run.glyphs) {
        EXPECT_THAT(DescribeFace(fonts.fontManager(), GlyphFont(run, glyph)),
                    FaceFrom("NotoSans-Regular.ttf"));
        xs.push_back(glyph.xPosition);
      }
    }
    return xs;
  };
  const std::vector<double> unsplitXs = glyphXs(unsplit);
  ASSERT_THAT(unsplitXs, SizeIs(2));
  EXPECT_THAT(glyphXs(split), testing::Pointwise(testing::DoubleNear(1e-9), unsplitXs));
}

}  // namespace
}  // namespace donner::svg
