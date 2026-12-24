/// @file
/// Runs the script-free SVG reference tests from web-platform-tests. Each test names a reference
/// SVG with `rel="match"`; both are rendered with the same backend and must look the same.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/editor/tests/ExpectedBitmap.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/resources/SandboxedFileResourceLoader.h"

namespace donner::svg {
namespace {

/// The viewport web-platform-tests renders reference tests in.
constexpr Vector2i kViewportSize(800, 600);

std::filesystem::path WptRoot() {
  return Runfiles::instance().Rlocation("third_party/web-platform-tests");
}

/// Resolves \p url from \p document, where a leading slash means the root of the test tree.
std::filesystem::path ResolveUrl(const std::filesystem::path& document, std::string_view url) {
  return (url.starts_with('/') ? WptRoot() / url.substr(1) : document.parent_path() / url)
      .lexically_normal();
}

/// The `rel="match"` reference of the test at \p path, or `std::nullopt` if it is not a test.
std::optional<std::filesystem::path> ReferenceOf(const std::filesystem::path& path) {
  std::ifstream file(path);
  const std::string source((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
  static const std::regex kLink(R"(<(?:\w+:)?link\b[^>]*>)");
  static const std::regex kMatch(R"(\brel=["']match["'])");
  static const std::regex kHref(R"(\bhref=["']([^"']+)["'])");

  for (std::sregex_iterator it(source.begin(), source.end(), kLink), end; it != end; ++it) {
    const std::string link = it->str();
    std::smatch href;
    if (std::regex_search(link, kMatch) && std::regex_search(link, href, kHref)) {
      return ResolveUrl(path, href[1].str());
    }
  }
  return std::nullopt;
}

/// Loads files from the test tree, where a leading slash means the root of the tree.
class WptResourceLoader final : public ResourceLoaderInterface {
public:
  explicit WptResourceLoader(const std::filesystem::path& document)
      : root_(ResolveRunfilesResourceRootForTesting(WptRoot(), document)),
        loader_(root_, document) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    return loader_.fetchExternalResource(url.starts_with('/') ? root_.string() + std::string(url)
                                                              : std::string(url));
  }

private:
  std::filesystem::path root_;
  SandboxedFileResourceLoader loader_;
};

/// Tests that do not match their reference on any backend, by path under `svg/`, and why. They
/// still run, and fail once they are identical to it so that the entry is removed.
const std::map<std::string_view, std::string_view>& KnownFailures() {
  static const std::map<std::string_view, std::string_view> kFailures = {
      {"embedded/image-embedding-svg-with-viewport-units-inline-style",
       "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/circle-001", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/circle-002", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/circle-003", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/ellipse-001", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/ellipse-002", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/ellipse-003", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/percentage", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/rect-001", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/rect-002", "Not impl: shapes sized only by CSS (#3370)"},
      {"geometry/reftests/rect-003", "Not impl: shapes sized only by CSS (#3370)"},
      {"styling/css-var-on-length-attributes-01", "Not impl: shapes sized only by CSS (#3370)"},
      {"styling/css-var-on-length-attributes-03", "Not impl: shapes sized only by CSS (#3370)"},
      {"styling/rect-sizing-viewport-units", "Not impl: shapes sized only by CSS (#3370)"},
      {"coordinate-systems/viewBox-zero-disables-rendering-001",
       "Bug: a zero-size viewBox is still drawn (#3368)"},
      {"coordinate-systems/viewBox-zero-disables-rendering-002",
       "Bug: a zero-size viewBox is still drawn (#3368)"},
      {"coordinate-systems/viewBox-zero-disables-rendering-pattern",
       "Bug: a zero-size viewBox is still drawn (#3368)"},
      {"coordinate-systems/viewBox-zero-disables-rendering-symbol",
       "Bug: a zero-size viewBox is still drawn (#3368)"},
      {"linking/reftests/url-processing-whitespace-001",
       "Bug: white space and percent-encoding in references (#3369)"},
      {"linking/reftests/url-processing-whitespace-002",
       "Bug: white space and percent-encoding in references (#3369)"},
      {"linking/reftests/url-processing-whitespace-003",
       "Bug: white space and percent-encoding in references (#3369)"},
      {"struct/reftests/use-encoding",
       "Bug: white space and percent-encoding in references (#3369)"},
      {"struct/reftests/conditional-processing-never-rendered-resources",
       "Bug: conditional processing of never-rendered elements (#3367)"},
      {"pservers/reftests/linear-gradient-transform-empty-attr",
       "Bug: an empty transform attribute blocks the template value (#3372)"},
      {"pservers/reftests/pattern-transform-empty-attr",
       "Bug: an empty transform attribute blocks the template value (#3372)"},
      {"pservers/reftests/radial-gradient-transform-empty-attr",
       "Bug: an empty transform attribute blocks the template value (#3372)"},
      {"path/distance/path-length-css-overrides-presentation-attribute.tentative",
       "Bug: path-length lengths and zero path lengths (#3373)"},
      {"path/distance/path-length-css-property.tentative",
       "Bug: path-length lengths and zero path lengths (#3373)"},
      {"path/distance/path-length-css-zero.tentative",
       "Bug: path-length lengths and zero path lengths (#3373)"},
      {"path/distance/pathlength-path-zero",
       "Bug: path-length lengths and zero path lengths (#3373)"},
      {"text/reftests/textpath-pathlength-css-display-none.tentative",
       "Bug: path-length lengths and zero path lengths (#3373)"},
      {"painting/marker-orient-001", "Bug: marker direction on closed subpaths (#3371)"},
      {"painting/reftests/marker-path-021", "Bug: marker direction on closed subpaths (#3371)"},
      {"painting/reftests/markers-orient-002", "Bug: marker direction on closed subpaths (#3371)"},
      {"painting/reftests/marker-units-strokewidth-non-scaling-stroke",
       "Bug: markers scale with a non-scaling stroke (#3342)"},
      {"painting/reftests/marker-units-strokewidth-non-scaling-stroke-bounds",
       "Bug: markers scale with a non-scaling stroke (#3342)"},
      {"painting/reftests/gradient-external-reference",
       "Not impl: paint servers and markers in other documents (#3374)"},
      {"painting/reftests/marker-data-uri-reference",
       "Not impl: paint servers and markers in other documents (#3374)"},
      {"painting/reftests/marker-external-reference",
       "Not impl: paint servers and markers in other documents (#3374)"},
      {"painting/reftests/pattern-external-reference",
       "Not impl: paint servers and markers in other documents (#3374)"},
      {"embedded/image-embedding-svg-viewref-with-viewbox",
       "Bug: fragments on data: URLs are treated as data (#3421)"},
      {"painting/reftests/marker-path-022", "Bug: missing marker-mid on closed curves (#3381)"},
      {"painting/reftests/marker-path-023", "Bug: missing marker-mid on closed curves (#3381)"},
      {"painting/marker-007", "Bug: display=none on a referenced marker (#3378)"},
      {"painting/reftests/paint-fill-a98-rgb", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-a98-rgb",
       "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-display-p3",
       "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-oklab", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-oklch", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-prophoto-rgb",
       "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-rec2020",
       "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-srgb", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-srgb-linear",
       "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-xyz", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-xyz-d50",
       "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-xyz-d65",
       "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-display-p3", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-oklab", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-oklch", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-prophoto-rgb",
       "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-rec2020", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-srgb", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-srgb-linear", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-xyz", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-xyz-d50", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-xyz-d65", "Not impl: CSS Color 4 color functions (#3344)"},
      {"painting/reftests/paint-fill-attr-rgb-percent-rounding",
       "Bug: rgb() percentages round down (#3380)"},
      {"painting/reftests/paint-fill-rgb-percent-rounding",
       "Bug: rgb() percentages round down (#3380)"},
      {"styling/render/transform-box", "Not impl: transform-box (#1241)"},
      {"text/reftests/first-letter", "Not impl: ::first-letter (#3382)"},
      {"path/bearing/absolute", "Not in SVG 2: the path bearing command"},
      {"path/bearing/relative", "Not in SVG 2: the path bearing command"},
      {"path/bearing/zero", "Not in SVG 2: the path bearing command"},
      {"path/distance/path-length-css-zoom.tentative", "Not in SVG 2: the CSS zoom property"},
      {"styling/image-sizing-min-content.tentative", "Not in SVG 2: min-content for image sizes"},
      {"pservers/reftests/gradient-inheritance-not-in-rendertree-01.tentative",
       "Not in SVG 2: ignoring a paint server because of its parent"},
      {"pservers/reftests/pattern-inheritance-not-in-rendertree-01.tentative",
       "Not in SVG 2: ignoring a paint server because of its parent"},
      {"path/property/marker-path", "Not in SVG 2: path() in the d property"},
      {"path/property/mpath", "Not in SVG 2: path() in the d property"},
      {"path/property/priority", "Not in SVG 2: path() in the d property"},
      {"render/order/z-index.tentative", "Not in SVG 2: the z-index property"},
      {"pservers/reftests/radialgradient-fully-overlapping",
       "Contradicts SVG 2: fully overlapping circles paint nothing"},
      {"pservers/reftests/radialgradient-basic-003",
       "Contradicts SVG 2: an element with a negative fr is not rendered"},
      {"struct/reftests/use-symbol-display-none",
       "Contradicts SVG 2: a referenced symbol is always displayed"},
      {"text/reftests/text-bidi-controls-anchors-1", "Test and reference kern differently"},
      {"text/reftests/text-bidi-controls-anchors-2", "Test and reference kern differently"},
      {"text/reftests/text-xml-space-001", "Test and reference kern differently"},
      {"text/reftests/text-inline-size-001",
       "The reference also anchors the white space between its lines"},
      {"text/reftests/text-inline-size-101",
       "The reference also anchors the white space between its lines"},
      {"text/reftests/text-multiline-001",
       "The reference also anchors the white space between its lines"},
  };
  return kFailures;
}

/// Like \ref KnownFailures, for tests that match on TinySkia but not on Geode.
const std::map<std::string_view, std::string_view>& GeodeKnownFailures() {
  static const std::map<std::string_view, std::string_view> kFailures = {
      {"painting/marker-005", "Bug: turned overflow clips have hard edges (#3520)"},
  };
  return kFailures;
}

/// Tests whose result here says nothing about Donner, by path under `svg/`, and why. They do not
/// run.
const std::map<std::string_view, std::string_view>& NotRunnable() {
  static const std::map<std::string_view, std::string_view> kTests = {
      {"linking/reftests/url-processing-fetch-properties-001.sub",
       "Needs the web-platform-tests server to fill in host names"},
      {"linking/reftests/url-processing-fetch-properties-002.sub",
       "Needs the web-platform-tests server to fill in host names"},
      {"styling/outermost-svg-sizing-viewport-units",
       "The canvas size scales the root, so a root smaller than the viewport fills it"},
      {"pservers/reftests/pattern-viewbox-01", "The test and its reference are both blank (#3379)"},
      {"text/reftests/text-inline-size-002", "Needs the FreeSans font, which is not vendored"},
      {"text/reftests/text-inline-size-003", "Needs the FreeSans font, which is not vendored"},
      {"text/reftests/text-inline-size-005", "Needs the FreeSans font, which is not vendored"},
      {"text/reftests/text-inline-size-006", "Needs the FreeSans font, which is not vendored"},
      {"text/reftests/text-inline-size-007", "Needs the FreeSans font, which is not vendored"},
      {"text/reftests/text-inline-size-201", "Needs the FreeSans font, which is not vendored"},
      {"text/reftests/text-multiline-002", "Needs the FreeSans font, which is not vendored"},
      {"text/reftests/text-multiline-003", "Needs the FreeSans font, which is not vendored"},
  };
  return kTests;
}

/// Tests where Donner draws the test and its reference in different ways that agree except for
/// rounding or edge pixels, by path under `svg/`, and how they differ.
const std::map<std::string_view, std::string_view>& RoundingDifferences() {
  static const std::map<std::string_view, std::string_view> kTests = {
      {"painting/marker-005", "Marker content and plain shapes differ at edges"},
      {"painting/marker-006", "Marker content and plain shapes differ at edges"},
      {"painting/marker-009", "Clipped markers and plain shapes differ by one level"},
      {"painting/reftests/paint-context-003", "<use> content and plain shapes differ at edges"},
      {"painting/reftests/paint-context-006", "<use> content and plain shapes differ at edges"},
      {"painting/reftests/paint-context-007", "<use> content and plain shapes differ at edges"},
      {"pservers/reftests/pattern-opacity-01", "Half opacity rounds to 128 or 127"},
      {"pservers/reftests/radialgradient-basic-002", "Gradient colors differ by up to two levels"},
      {"text/reftests/opacity", "Opacity on text and on its parts rounds differently"},
  };
  return kTests;
}

/// Tests whose reference is meant to be blank, by path under `svg/`.
const std::set<std::string_view>& BlankReferences() {
  static const std::set<std::string_view> kTests = {
      "coordinate-systems/viewBox-zero-disables-rendering-001",
      "coordinate-systems/viewBox-zero-disables-rendering-002",
      "coordinate-systems/viewBox-zero-disables-rendering-003",
      "coordinate-systems/viewBox-zero-disables-rendering-pattern",
      "coordinate-systems/viewBox-zero-disables-rendering-symbol",
      "geometry/reftests/circle-006",
      "geometry/reftests/ellipse-007",
      "geometry/reftests/rect-005",
      "geometry/reftests/rect-006",
      "shapes/circle-01",
      "shapes/ellipse-04",
      "shapes/ellipse-09",
      "shapes/rect-05",
      "shapes/reftests/disabled-shapes-01",
      "struct/reftests/requiredextensions-empty-string",
  };
  return kTests;
}

/// The path of the test at \p path under `svg/`, without its extension.
std::string TestPath(const std::filesystem::path& path) {
  return path.lexically_relative(WptRoot() / "svg").replace_extension().generic_string();
}

/// Every test in the tree, sorted by path.
std::vector<ImageComparisonTestcase> WptTests() {
  std::vector<ImageComparisonTestcase> tests;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(WptRoot() / "svg")) {
    if (entry.path().extension() == ".svg" && ReferenceOf(entry.path())) {
      tests.push_back({entry.path(), {}});
    }
  }
  std::sort(tests.begin(), tests.end());
  return tests;
}

/// Names a test by its path under `svg/`, since file names repeat between directories.
std::string TestName(const testing::TestParamInfo<ImageComparisonTestParam>& info) {
  std::string name = TestPath(std::get<0>(info.param).svgFilename);
  std::replace_if(name.begin(), name.end(), [](unsigned char c) { return !std::isalnum(c); }, '_');
  if (NotRunnable().contains(TestPath(std::get<0>(info.param).svgFilename))) {
    name = "DISABLED_" + name;
  }
  if (ActiveComparisonModes().size() > 1) {
    name += "_" + std::string(ComparisonModeName(std::get<1>(info.param)));
  }
  return name;
}

/// Whether the root element's `width` and `height` attributes are both lengths, not percentages.
bool HasFixedSize(const SVGDocument& document) {
  const auto isLength = [&](const char* name) {
    const std::optional<RcString> value = document.svgElement().getAttribute(name);
    return value && !std::string_view(*value).ends_with('%');
  };
  return isLength("width") && isLength("height");
}

class WptSvgReftest : public ImageComparisonTestFixture {
protected:
  /// Renders \p path as a browser shows it in \ref kViewportSize, on a transparent page: in the
  /// top-left corner, and not scaled to fit when the root element has a fixed size.
  RendererBitmap renderPage(const std::filesystem::path& path) {
    SVGDocument document =
        loadSVG(path.string().c_str(), WptRoot(), std::make_unique<WptResourceLoader>(path));
    if (!HasFixedSize(document)) {
      document.setCanvasSize(kViewportSize.x, kViewportSize.y);
    }

    const RendererBitmap frame =
        RenderDocumentWithBackend(document, BackendForMode(std::get<1>(GetParam())));
    EXPECT_FALSE(frame.empty()) << path;

    const size_t rowBytes = size_t(kViewportSize.x) * 4;
    return editor::tests::ComposeExpectedFrame(
        RendererBitmap{.dimensions = kViewportSize,
                       .pixels = std::vector<uint8_t>(rowBytes * size_t(kViewportSize.y)),
                       .rowBytes = rowBytes,
                       .alphaType = frame.alphaType},
        frame, Vector2i::Zero());
  }
};

TEST_P(WptSvgReftest, MatchesReference) {
  const std::filesystem::path& path = std::get<0>(GetParam()).svgFilename;
  const std::string testPath = TestPath(path);
  const std::filesystem::path reference = *ReferenceOf(path);
  ASSERT_TRUE(std::filesystem::exists(reference)) << reference;

  const RendererBitmap actual = renderPage(path);
  const RendererBitmap expected = renderPage(reference);

  std::string label = testing::UnitTest::GetInstance()->current_test_info()->name();
  std::ranges::replace(label, '/', '_');

  RendererBitmap emptyPage = expected;
  std::ranges::fill(emptyPage.pixels, uint8_t{0});
  editor::tests::BitmapGoldenCompareParams blankParams = editor::tests::PixelmatchIdentityParams();
  const bool expectBlank = BlankReferences().contains(testPath);
  if (!expectBlank) {
    blankParams.maxMismatchedPixels = kViewportSize.x * kViewportSize.y;
  }
  int paintedPixels = 0;
  editor::tests::CompareBitmapToBitmap(expected, emptyPage, label + "_reference", blankParams,
                                       &paintedPixels);
  if (!expectBlank) {
    EXPECT_NE(paintedPixels, 0) << "The reference is blank: " << testPath;
  }

  editor::tests::BitmapGoldenCompareParams params = editor::tests::PixelmatchIdentityParams();
  if (RoundingDifferences().contains(testPath)) {
    params = editor::tests::ApprovedPixelToleranceParams(0.02f, 0);
  }

  std::string_view knownFailure;
  if (const auto it = KnownFailures().find(testPath); it != KnownFailures().end()) {
    knownFailure = it->second;
  } else if (BackendForMode(std::get<1>(GetParam())) == RendererBackend::Geode) {
    if (const auto geodeIt = GeodeKnownFailures().find(testPath);
        geodeIt != GeodeKnownFailures().end()) {
      knownFailure = geodeIt->second;
    }
  }
  if (!knownFailure.empty()) {
    params.maxMismatchedPixels = kViewportSize.x * kViewportSize.y;
  }

  int mismatchedPixels = 0;
  editor::tests::CompareBitmapToBitmap(actual, expected, label, params, &mismatchedPixels);
  if (!knownFailure.empty()) {
    EXPECT_NE(mismatchedPixels, 0)
        << "Now matches its reference. Remove its known failure entry: " << testPath;
    std::cout << "[  KNOWN   ] " << knownFailure << "\n";
  }
}

TEST(WptSvgReftests, ListsNameTests) {
  std::set<std::string> tests;
  for (const ImageComparisonTestcase& testcase : WptTests()) {
    tests.insert(TestPath(testcase.svgFilename));
  }
  EXPECT_THAT(tests, testing::SizeIs(311));
  for (const auto& [path, reason] : KnownFailures()) {
    EXPECT_THAT(tests, testing::Contains(path)) << reason;
  }
  for (const auto& [path, reason] : GeodeKnownFailures()) {
    EXPECT_THAT(tests, testing::Contains(path)) << reason;
  }
  for (const auto& [path, reason] : NotRunnable()) {
    EXPECT_THAT(tests, testing::Contains(path)) << reason;
  }
  for (const auto& [path, reason] : RoundingDifferences()) {
    EXPECT_THAT(tests, testing::Contains(path)) << reason;
  }
  for (const std::string_view path : BlankReferences()) {
    EXPECT_THAT(tests, testing::Contains(path));
  }
}

INSTANTIATE_TEST_SUITE_P(Svg, WptSvgReftest,
                         testing::Combine(testing::ValuesIn(WptTests()),
                                          testing::ValuesIn(ActiveComparisonModes())),
                         TestName);

}  // namespace
}  // namespace donner::svg
