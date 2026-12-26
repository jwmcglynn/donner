#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"

#include <gtest/gtest-spi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "donner/base/FileUtils.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/StringUtils.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/tests/TestTempDir.h"
#include "donner/css/FontFace.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/renderer/tests/RendererImageTestUtils.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/renderer/tests/TestFontDirectory.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/resources/FontMetadata.h"
#include "donner/svg/resources/SandboxedFileResourceLoader.h"
#include "tools/svg_suite/ImageCompare.h"

namespace donner::svg {

namespace {

/// Keeps the historical HTTPS corpus cases hermetic without expanding production resource access.
class ResvgFixtureResourceLoader final : public ResourceLoaderInterface {
public:
  ResvgFixtureResourceLoader(const std::filesystem::path& root,
                             const std::filesystem::path& documentPath,
                             const std::filesystem::path& httpsFixtureRoot)
      : local_(root, documentPath), httpsFixtureRoot_(httpsFixtureRoot) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    std::string_view filename;
    if (url ==
        "https://upload.wikimedia.org/wikipedia/commons/4/47/"
        "PNG_transparency_demonstration_1.png") {
      filename = "PNG_transparency_demonstration_1.png";
    } else if (url == "https://upload.wikimedia.org/wikipedia/commons/4/4f/SVG_Logo.svg") {
      filename = "SVG_Logo.svg";
    } else {
      return url.find("://") == std::string_view::npos
                 ? local_.fetchExternalResource(url)
                 : std::variant<std::vector<uint8_t>, ResourceLoaderError>(
                       ResourceLoaderError::NotFound);
    }
    const auto result = ReadFileBounded(httpsFixtureRoot_ / filename, 512 * 1024);
    if (const auto* bytes = std::get_if<std::string>(&result)) {
      return std::vector<uint8_t>(bytes->begin(), bytes->end());
    }
    return std::get<FileReadError>(result) == FileReadError::TooLarge
               ? ResourceLoaderError::TooLarge
               : ResourceLoaderError::NotFound;
  }

private:
  SandboxedFileResourceLoader local_;
  std::filesystem::path httpsFixtureRoot_;
};

std::filesystem::path ResolveRunfilesResourceRoot(const std::filesystem::path& runfilesRoot,
                                                  const std::filesystem::path& documentPath) {
  const std::filesystem::path absoluteRoot =
      std::filesystem::absolute(runfilesRoot).lexically_normal();
  const std::filesystem::path absoluteDocument =
      std::filesystem::absolute(documentPath).lexically_normal();
  const std::filesystem::path relativeDocument = absoluteDocument.lexically_relative(absoluteRoot);
  if (relativeDocument.empty() || relativeDocument.is_absolute()) {
    return runfilesRoot;
  }
  for (const auto& component : relativeDocument) {
    if (component == "..") {
      return runfilesRoot;
    }
  }

  std::error_code error;
  std::filesystem::path resolvedRoot = std::filesystem::canonical(documentPath, error);
  if (error) {
    return runfilesRoot;
  }
  for (const auto& component : relativeDocument) {
    static_cast<void>(component);
    resolvedRoot = resolvedRoot.parent_path();
  }
  return resolvedRoot;
}

/// Load all TTF/OTF fonts from a directory and register them as @font-face rules on the document.
/// Cache of font faces loaded from a directory, keyed by directory path.
/// Prevents re-reading 14MB of font files for every test in a shard, which causes glibc
/// heap fragmentation leading to std::bad_alloc on Linux CI after ~80 tests.
std::map<std::string, std::vector<css::FontFace>>& fontCache() {
  static std::map<std::string, std::vector<css::FontFace>> cache;
  return cache;
}

const std::vector<css::FontFace>& loadFontsFromDirectory(const std::filesystem::path& fontsDir) {
  const std::string key = fontsDir.string();
  auto it = fontCache().find(key);
  if (it != fontCache().end()) {
    return it->second;
  }

  std::error_code listError;
  const std::vector<std::filesystem::path> fontPaths = ListFontFilesSorted(fontsDir, listError);
  if (listError) {
    // Not cached, so every test that needs this directory reports why its fonts are missing.
    ADD_FAILURE() << "Cannot list test fonts in " << fontsDir << ": " << listError.message();
    static const std::vector<css::FontFace> kNoFaces;
    return kNoFaces;
  }

  std::vector<css::FontFace> faces;
  for (const std::filesystem::path& fontPath : fontPaths) {
    std::error_code typeError;
    if (!std::filesystem::is_regular_file(fontPath, typeError)) {
      continue;
    }

    std::ifstream fontFile(fontPath, std::ios::binary);
    if (!fontFile) {
      continue;
    }
    fontFile.seekg(0, std::ios::end);
    const auto size = fontFile.tellg();
    fontFile.seekg(0);
    std::vector<uint8_t> fontData(static_cast<size_t>(size));
    fontFile.read(reinterpret_cast<char*>(fontData.data()), size);

    const auto metadata = ParseFontMetadata(fontData);
    if (!metadata.has_value()) {
      continue;  // Skip fonts with unreadable name tables.
    }

    // Only register regular (400) and bold (700) weight variants. The vendored text/font-weight
    // references draw requests for 100 to 300 with Noto Sans Regular and 900 with Noto Sans Bold,
    // so registering Thin, Light or Black would select faces those references never used.
    if (metadata->fontWeight != 400 && metadata->fontWeight != 700) {
      continue;
    }

    css::FontFaceSource source;
    source.kind = css::FontFaceSource::Kind::Data;
    source.payload = std::make_shared<const std::vector<uint8_t>>(std::move(fontData));
    source.trusted = true;

    css::FontFace face;
    face.familyName = RcString(metadata->familyName);
    face.fontWeight = metadata->fontWeight;
    face.fontStyle = metadata->fontStyle;
    face.fontStretch = metadata->fontStretch;
    face.sources.push_back(std::move(source));
    faces.push_back(std::move(face));
  }

  return fontCache().emplace(key, std::move(faces)).first->second;
}

void registerFontsFromDirectory(SVGDocument& document, const std::filesystem::path& fontsDir) {
  const auto& faces = loadFontsFromDirectory(fontsDir);
  if (!faces.empty()) {
    auto& resourceManager = document.registry().ctx().get<components::ResourceManagerContext>();
    resourceManager.addFontFaces(faces);
  }

  // Register CSS generic family mappings using fonts from the resvg test suite.
  auto& registry = document.registry();
  auto& fontManager = registry.ctx().contains<FontManager>()
                          ? registry.ctx().get<FontManager>()
                          : registry.ctx().emplace<FontManager>(registry);
  fontManager.setGenericFamilyMapping("serif", "Noto Serif");
  fontManager.setGenericFamilyMapping("sans-serif", "Noto Sans");
  fontManager.setGenericFamilyMapping("monospace", "Noto Mono");
  fontManager.setGenericFamilyMapping("cursive", "Yellowtail");
  fontManager.setGenericFamilyMapping("fantasy", "Sedgwick Ave Display");
  // resvg's harness resolves a family list that matches nothing to its default serif family.
  fontManager.setDefaultFamily("serif");
}

/**
 * Returns the parse callback for SVG image sub-documents: it parses them as the parser does by
 * default, then registers the test fonts in \p fontsDir on each one. resvg renders every document
 * of a test, images included, with one process-wide font database holding the suite's fonts, much
 * as a browser renders an SVG image with the fonts installed on the system. The test fonts stand in
 * for those system fonts; nothing of the host document, such as its own `@font-face` rules, is
 * shared with the image.
 *
 * @param options Parser options of the host document.
 * @param resourceFamily Resource budget the host document shares with its sub-documents.
 * @param fontDirs Ordered directories of the test fonts.
 */
SVGDocument::SvgParseCallback SvgParseCallbackWithTestFonts(
    const parser::SVGParser::Options& options,
    const std::shared_ptr<components::DocumentResourceFamilyBudget>& resourceFamily,
    const std::vector<std::filesystem::path>& fontDirs) {
  parser::SVGParser::Options subOptions = options;
  // Image resources are independent documents, even when the parent was parsed inline.
  subOptions.parseAsInlineSVG = false;
  return [subOptions, resourceFamily, fontDirs](
             const std::vector<uint8_t>& svgContent,
             ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    SVGDocument::Settings subSettings;
    subSettings.processingMode = ProcessingMode::SecureStatic;
    subSettings.resourceFamilyBudget = resourceFamily;
    subSettings.svgParseCallback =
        SvgParseCallbackWithTestFonts(subOptions, resourceFamily, fontDirs);
    const std::string_view source(reinterpret_cast<const char*>(svgContent.data()),
                                  svgContent.size());
    auto result = parser::SVGParser::ParseSVG(source, warnings, subOptions, std::move(subSettings));
    if (result.hasError()) {
      warnings.add(ParseDiagnostic(result.error()));
      return std::nullopt;
    }
    SVGDocument document = std::move(result.result());
    for (const auto& dir : fontDirs) {
      registerFontsFromDirectory(document, dir);
    }
    // This callback runs no application code.
    document.registry()
        .ctx()
        .get<components::ResourceManagerContext>()
        .markSvgParseCallbackBuiltIn();
    if constexpr (kThreadingEnabled) {
      document.setThreadingMode(ThreadingMode::ConcurrentDom);
    }
    return document.handle();
  };
}

bool isEnabledFromEnv(const char* name, bool defaultValue) {
  const char* value = std::getenv(name);
  if (value == nullptr) {
    return defaultValue;
  }

  const std::string lower = StringUtils::ToLowerAscii(std::string_view(value));

  if (lower == "0" || lower == "false" || lower == "off") {
    return false;
  }

  if (lower == "1" || lower == "true" || lower == "on") {
    return true;
  }

  return defaultValue;
}

bool suppressVerboseFailureOutputForLlm() {
  return isEnabledFromEnv("LLM", false) && !isEnabledFromEnv("DONNER_RENDERER_TEST_VERBOSE", false);
}

bool shouldSkipForUnsupportedTextConfig(const ImageComparisonParams& params) {
  return params.skipSimpleText && !IsFullTextBuiltIn();
}

void printVerboseFailureOutputOverrideHint() {
  if (!suppressVerboseFailureOutputForLlm()) {
    return;
  }

  std::cout << "=> Verbose renderer failure output suppressed because LLM=1\n"
            << "=> To re-enable backend logs, pixel dumps, terminal preview, and SVG contents,\n"
            << "=> rerun with DONNER_RENDERER_TEST_VERBOSE=1, e.g.:\n"
            << "=>   DONNER_RENDERER_TEST_VERBOSE=1 bazel test <target> --test_output=errors\n\n";
}

TerminalPixelMode pixelModeFromEnv() {
  const char* mode = std::getenv("DONNER_TERMINAL_PIXEL_MODE");
  if (mode == nullptr) {
    return TerminalPixelMode::kQuarterPixel;
  }

  const std::string lower = StringUtils::ToLowerAscii(std::string_view(mode));

  if (lower == "half") {
    return TerminalPixelMode::kHalfPixel;
  }

  return TerminalPixelMode::kQuarterPixel;
}

int visibleLength(std::string_view line) {
  int length = 0;
  for (size_t i = 0; i < line.size();) {
    if (line[i] == '\r') {
      ++i;
      continue;
    }

    if (line[i] == '\x1b' && (i + 1) < line.size() && line[i + 1] == '[') {
      i += 2;
      while (i < line.size() && line[i] != 'm') {
        ++i;
      }
      if (i < line.size()) {
        ++i;
      }
      continue;
    }

    // Handle UTF-8 multi-byte sequences
    const unsigned char byte = static_cast<unsigned char>(line[i]);
    if (byte < 0x80) {
      // Single-byte ASCII character
      i += 1;
    } else if ((byte & 0xE0) == 0xC0) {
      // 2-byte UTF-8 sequence
      i += 2;
    } else if ((byte & 0xF0) == 0xE0) {
      // 3-byte UTF-8 sequence
      i += 3;
    } else if ((byte & 0xF8) == 0xF0) {
      // 4-byte UTF-8 sequence
      i += 4;
    } else {
      // Invalid UTF-8 or continuation byte, skip it
      i += 1;
    }
    ++length;
  }

  return length;
}

int maxVisibleWidth(const std::vector<std::string>& lines) {
  int maxWidth = 0;
  for (const std::string& line : lines) {
    maxWidth = std::max(maxWidth, visibleLength(line));
  }

  return maxWidth;
}

void padToWidth(std::string& line, int targetWidth) {
  const int currentWidth = visibleLength(line);
  if (currentWidth >= targetWidth) {
    return;
  }

  line.append(static_cast<size_t>(targetWidth - currentWidth), ' ');
}

std::vector<std::string> splitLines(const std::string& text) {
  std::vector<std::string> lines;
  std::string current;

  for (char character : text) {
    if (character == '\n') {
      if (!current.empty() && current.back() == '\r') {
        current.pop_back();
      }

      lines.push_back(current);
      current.clear();
    } else {
      current.push_back(character);
    }
  }

  if (!current.empty()) {
    lines.push_back(current);
  }

  if (!lines.empty() && lines.back().empty()) {
    lines.pop_back();
  }

  return lines;
}

struct ImageViewWithStorage {
  TerminalImageView view;
  std::vector<uint8_t> storage;
};

int cellColumns(const TerminalImageView& view, TerminalPixelMode mode) {
  const int cellWidth = mode == TerminalPixelMode::kQuarterPixel ? 2 : 1;
  return (view.width + cellWidth - 1) / cellWidth;
}

ImageViewWithStorage scaleImageIfNeeded(const TerminalImageView& source, TerminalPixelMode mode,
                                        int maxColumns) {
  const int columns = cellColumns(source, mode);
  if (columns <= maxColumns || source.width == 0 || source.height == 0) {
    return {source, {}};
  }

  const double scale = static_cast<double>(maxColumns) / static_cast<double>(columns);
  const int targetWidth = std::max(1, static_cast<int>(static_cast<double>(source.width) * scale));
  const int targetHeight =
      std::max(1, static_cast<int>(static_cast<double>(source.height) * scale));

  std::vector<uint8_t> pixels(static_cast<size_t>(targetWidth * targetHeight * 4));

  for (int y = 0; y < targetHeight; ++y) {
    const int sourceY =
        std::min(source.height - 1, static_cast<int>(static_cast<double>(y) / scale));
    const size_t sourceRowOffset = static_cast<size_t>(sourceY) * source.strideInPixels * 4;
    const size_t targetRowOffset = static_cast<size_t>(y) * targetWidth * 4;

    for (int x = 0; x < targetWidth; ++x) {
      const int sourceX =
          std::min(source.width - 1, static_cast<int>(static_cast<double>(x) / scale));
      const size_t sourceOffset = sourceRowOffset + static_cast<size_t>(sourceX) * 4;
      const size_t targetOffset = targetRowOffset + static_cast<size_t>(x) * 4;

      pixels[targetOffset] = source.data[sourceOffset];
      pixels[targetOffset + 1] = source.data[sourceOffset + 1];
      pixels[targetOffset + 2] = source.data[sourceOffset + 2];
      pixels[targetOffset + 3] = source.data[sourceOffset + 3];
    }
  }

  TerminalImageView scaledView{pixels, targetWidth, targetHeight, static_cast<size_t>(targetWidth)};
  return {scaledView, std::move(pixels)};
}

std::string renderCell(const TerminalImageView& view, std::string_view caption,
                       const TerminalImageViewer& viewer, TerminalPixelMode pixelMode,
                       const TerminalImageViewerConfig& baseConfig, int maxColumnWidth) {
  TerminalImageViewerConfig config = baseConfig;
  config.pixelMode = pixelMode;
  config.imageName = std::string(caption);  // Pass caption as image name

  std::ostringstream stream;

  if (config.enableITermInlineImages) {
    viewer.render(view, stream, config);
  } else {
    // For text mode, disable auto-scaling since we pre-scale to fit column width
    config.autoScale = false;
    const ImageViewWithStorage scaled = scaleImageIfNeeded(view, pixelMode, maxColumnWidth);
    viewer.render(scaled.view, stream, config);
  }

  return stream.str();
}

std::vector<std::string> combineColumns(const std::vector<std::string>& left,
                                        const std::vector<std::string>& right, int leftWidth,
                                        int rightWidth, int padding) {
  const size_t rows = std::max(left.size(), right.size());
  std::vector<std::string> combined;
  combined.reserve(rows);

  for (size_t row = 0; row < rows; ++row) {
    std::string leftLine = row < left.size() ? left[row] : std::string();
    std::string rightLine = row < right.size() ? right[row] : std::string();

    padToWidth(leftLine, leftWidth);
    padToWidth(rightLine, rightWidth);

    combined.push_back(leftLine + std::string(padding, ' ') + rightLine);
  }

  return combined;
}

/// Directory for comparison diff dumps: `$TEST_UNDECLARED_OUTPUTS_DIR` when set
/// (Bazel collects it), else the system temp dir.
std::filesystem::path parityOutputDir() {
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    return std::filesystem::path(dir);
  }
  return TestTempDir();
}

bool isSafeArtifactChar(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
         c == '_' || c == '-';
}

bool isBackendAllowed(RendererBackend backend, const ImageComparisonParams& params) {
  return params.allowsBackend(backend, IsFullTextBuiltIn());
}

std::optional<RendererBackendFeature> missingRequiredFeature(RendererBackend backend,
                                                             uint32_t requiredFeatures) {
  constexpr RendererBackendFeature kFeatures[] = {
      RendererBackendFeature::Text,
      RendererBackendFeature::TextFull,
      RendererBackendFeature::FilterEffects,
      RendererBackendFeature::AsciiSnapshot,
  };

  for (RendererBackendFeature feature : kFeatures) {
    if ((requiredFeatures & RendererBackendFeatureMask(feature)) != 0u &&
        !RendererBackendSupportsFeature(backend, feature)) {
      return feature;
    }
  }

  return std::nullopt;
}

/// True when \p params opt the comparison in \p mode into the quarter-pixel edge coverage rule:
/// only the Geode comparison against the row's vendored reference or its shared golden, never a
/// Geode golden, which is not quarter-pixel quantized. In the resvg suite a shared golden must be
/// recorded as a Donner software rendering, which is quantized like the references
/// (`quarter_pixel_edge_violations` in tools/resvg_parity/parity_report.py).
bool acceptsQuarterPixelEdgeCoverage(const ImageComparisonParams& params, ComparisonMode mode) {
  return params.geodeQuarterPixelEdgeCoverage && mode == ComparisonMode::GeodeGolden &&
         params.geodeOverrideGoldenFilename.empty();
}

/// Reports the pixels the quarter-pixel edge coverage rule accepted, if any.
void printEdgeCoverage(const svg_suite::ComparisonResult& comparison) {
  if (comparison.edgeCoveragePixels != 0) {
    std::cout << "Quarter-pixel edge coverage: " << comparison.edgeCoveragePixels
              << " pixels accepted, max alpha delta " << comparison.maxEdgeCoverageAlphaDelta
              << "\n";
  }
}

std::optional<std::string> skipReasonIfUnsupported(RendererBackend backend,
                                                   const ImageComparisonParams& params) {
  if (shouldSkipForUnsupportedTextConfig(params)) {
    return params.reason.empty() ? std::string("Test case disabled") : std::string(params.reason);
  }

  if (!isBackendAllowed(backend, params)) {
    const std::string_view reason = params.backendRequirementReason.empty()
                                        ? std::string_view("this test case")
                                        : params.backendRequirementReason;
    return std::string(RendererBackendName(backend)) + " backend does not support " +
           std::string(reason);
  }

  const std::optional<RendererBackendFeature> missingFeature =
      missingRequiredFeature(backend, params.requiredFeatures);
  if (missingFeature.has_value()) {
    const std::string_view reason = params.backendRequirementReason.empty()
                                        ? RendererBackendFeatureName(*missingFeature)
                                        : params.backendRequirementReason;
    return std::string(RendererBackendName(backend)) + " backend does not support " +
           std::string(reason);
  }

  return std::nullopt;
}

RendererBitmap NormalizeSnapshot(RendererBitmap snapshot) {
  const std::size_t tightRowBytes = static_cast<std::size_t>(snapshot.dimensions.x) * 4u;
  if (snapshot.empty() || snapshot.rowBytes == tightRowBytes) {
    return snapshot;
  }

  RendererBitmap normalized;
  normalized.dimensions = snapshot.dimensions;
  normalized.rowBytes = tightRowBytes;
  normalized.pixels.resize(tightRowBytes * static_cast<std::size_t>(snapshot.dimensions.y));

  for (int y = 0; y < snapshot.dimensions.y; ++y) {
    const auto sourceBegin =
        snapshot.pixels.begin() +
        static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * snapshot.rowBytes);
    const auto destBegin =
        normalized.pixels.begin() +
        static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * normalized.rowBytes);
    std::copy_n(sourceBegin, static_cast<std::ptrdiff_t>(tightRowBytes), destBegin);
  }

  return normalized;
}

}  // namespace

std::filesystem::path ResolveRunfilesResourceRootForTesting(
    const std::filesystem::path& runfilesRoot, const std::filesystem::path& documentPath) {
  return ResolveRunfilesResourceRoot(runfilesRoot, documentPath);
}

std::unique_ptr<ResourceLoaderInterface> CreateResvgResourceLoaderForTesting(
    const std::filesystem::path& resourceRoot, const std::filesystem::path& documentPath,
    const std::filesystem::path& httpsFixtureRoot) {
  return std::make_unique<ResvgFixtureResourceLoader>(
      ResolveRunfilesResourceRoot(resourceRoot, documentPath), documentPath, httpsFixtureRoot);
}

void TrustDocumentFontFacesForTesting(SVGDocument& document) {
  const auto trustFace = [](css::FontFace& face) {
    for (css::FontFaceSource& source : face.sources) {
      source.trusted = true;
    }
  };

  auto& resourceManager = document.registry().ctx().get<components::ResourceManagerContext>();
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  resourceManager.loadStylesheetImports(disabled);

  for (auto view = document.registry().view<components::StylesheetComponent>();
       const Entity entity : view) {
    // Includes the faces of media conditions that do not match yet, and imported/linked sheets.
    auto& sheet = view.get<components::StylesheetComponent>(entity);
    sheet.stylesheet.editFontFaces(trustFace);
    for (css::Stylesheet& imported : sheet.importedStylesheets) {
      imported.editFontFaces(trustFace);
    }
    for (css::FontFace& face : sheet.combinedFontFaces) {
      trustFace(face);
    }
  }

  for (const css::FontFace& face : resourceManager.fontFaces()) {
    trustFace(const_cast<css::FontFace&>(face));
  }
}

CanvasSizeResult CanvasSizeFromReferenceImage(const std::filesystem::path& referencePath) {
  // The 8-byte signature, then the IHDR chunk: its 4-byte length 13, the type, and the big-endian
  // 32-bit width and height.
  constexpr std::string_view kHeaderPrefix("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR", 16);
  constexpr size_t kHeaderSize = 24;
  constexpr uint32_t kMaxDimension = 16384;
  const std::string where = "the reference image " + referencePath.string();

  std::ifstream file(referencePath, std::ios::binary);
  if (!file) {
    return {std::nullopt, where + " is missing or cannot be opened"};
  }
  std::array<char, kHeaderSize> header{};
  file.read(header.data(), header.size());
  const auto bytesRead = static_cast<size_t>(file.gcount());
  if (bytesRead < kHeaderSize) {
    return {std::nullopt, where + " is " + std::to_string(bytesRead) +
                              " bytes, shorter than a PNG signature and IHDR header"};
  }
  if (std::string_view(header.data(), kHeaderPrefix.size()) != kHeaderPrefix) {
    return {std::nullopt,
            where + " does not start with the PNG signature and a 13-byte IHDR chunk"};
  }
  auto bigEndian = [&header](size_t offset) {
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
      value = (value << 8) | static_cast<uint8_t>(header[offset + i]);
    }
    return value;
  };
  const uint32_t width = bigEndian(16);
  const uint32_t height = bigEndian(20);
  if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension) {
    return {std::nullopt, where + " has invalid dimensions " + std::to_string(width) + "x" +
                              std::to_string(height)};
  }
  const int side = static_cast<int>(std::max(width, height));
  return {Vector2i(side, side), {}};
}

namespace {

/// While goldens are being written, a missing golden takes the case's vendored PNG's canvas.
std::optional<std::filesystem::path> MissingGoldenCanvasFallback(
    const std::filesystem::path& svgFilename) {
  if (getenv("UPDATE_GOLDEN_IMAGES_DIR") == nullptr) {
    return std::nullopt;
  }
  return std::filesystem::path(svgFilename).replace_extension(".png");
}

}  // namespace

CanvasSizeResult ResolveComparisonCanvasSize(
    const ImageComparisonParams& params, const std::filesystem::path& referencePath,
    const std::optional<std::filesystem::path>& missingReferenceFallback) {
  if (params.canvasSize || !params.canvasSizeFromReference) {
    return {params.canvasSize, {}};
  }
  const bool useFallback = missingReferenceFallback && !std::filesystem::exists(referencePath);
  CanvasSizeResult result =
      CanvasSizeFromReferenceImage(useFallback ? *missingReferenceFallback : referencePath);
  if (!result.error.empty()) {
    if (useFallback) {
      result.error = "the reference image " + referencePath.string() +
                     " is missing, and as its fallback " + result.error;
    }
    result.error +=
        ", so the canvas size cannot be taken from it. Check the WithGoldenOverride or "
        "withGeodeGoldenOverride path for a typo and that the image is a Bazel data "
        "dependency of the test. To write a deleted golden, run with "
        "UPDATE_GOLDEN_IMAGES_DIR set; a case whose vendored PNG is missing too needs "
        "an explicit setCanvasSize().";
  }
  return result;
}

std::optional<TerminalPreviewConfig> PreviewConfigFromEnv(const ImageComparisonParams& params) {
  if (!params.showTerminalPreview) {
    return std::nullopt;
  }

  if (!isEnabledFromEnv("DONNER_ENABLE_TERMINAL_IMAGES", /*defaultValue=*/true)) {
    return std::nullopt;
  }

  TerminalPreviewConfig config;
  config.pixelMode = pixelModeFromEnv();
  config.terminalWidth = TerminalImageViewer::DetectTerminalSize().columns;
  return config;
}

std::string_view ComparisonModeName(ComparisonMode mode) {
  switch (mode) {
    case ComparisonMode::TinyGolden: return "TinyGolden";
    case ComparisonMode::GeodeGolden: return "GeodeGolden";
  }
  return "Unknown";
}

const std::vector<ComparisonMode>& ActiveComparisonModes() {
  static const std::vector<ComparisonMode> modes = [] {
#ifdef DONNER_GEODE_BACKEND_AVAILABLE
    // Geode builds compare each backend to the reference via TinyGolden /
    // GeodeGolden. GeodeTinyParity (geode-pixel-vs-tiny) was retired in favor
    // of per-backend golden comparison: with Geode's analytic dual-ray Slug
    // coverage, the analytic result legitimately differs
    // from tiny-skia's finite-sample scan-converter, so a pixel-vs-tiny gate
    // can only be satisfied by degrading Geode to tiny's quantization - the
    // opposite of aligning with Slug. Both backends already gate against the
    // same reference, so geode-vs-tiny adds no correctness signal the goldens
    // don't.
    return std::vector<ComparisonMode>{ComparisonMode::TinyGolden, ComparisonMode::GeodeGolden};
#else
    return std::vector<ComparisonMode>{ComparisonMode::TinyGolden};
#endif
  }();
  return modes;
}

std::string TestNameFromFilename(const testing::TestParamInfo<ImageComparisonTestParam>& info) {
  const ImageComparisonTestcase& testcase = std::get<0>(info.param);
  const ComparisonMode mode = std::get<1>(info.param);

  std::string name = testcase.svgFilename.stem().string();

  // Sanitize the test name, notably replacing '-' with '_'.
  std::transform(name.begin(), name.end(), name.begin(), [](char c) {
    const bool asciiAlnum =
        (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    if (!asciiAlnum) {
      return '_';
    } else {
      return c;
    }
  });

  // Emit a mode suffix only when the build runs more than one mode, so the
  // single-mode (CPU) build keeps the exact historical names that
  // `--test_filter` patterns and golden tooling rely on.
  if (ActiveComparisonModes().size() > 1) {
    name += "_";
    name += ComparisonModeName(mode);
  }

  if (testcase.params.shouldSkip()) {
    return "DISABLED_" + name;
  } else {
    return name;
  }
}

namespace {

/// Names which of a comparison's two bitmaps is empty, for its failure message.
std::string_view EmptyBitmapSides(const RendererBitmap& actual, const RendererBitmap& expected) {
  if (actual.empty() && expected.empty()) {
    return "the actual and expected bitmaps are empty";
  }
  return actual.empty() ? "the actual bitmap is empty" : "the expected bitmap is empty";
}

}  // namespace

std::string EscapeArtifactFilename(std::string_view filename) {
  // macOS (and most common filesystems) cap filename components at 255
  // bytes. The test runfiles paths we escape into single names can blow
  // past that - `resvg_test_suite_geode_text` sandbox runfiles reach
  // ~290 chars - which makes the resulting `/tmp/<escaped>.png` impossible
  // to open for debugging. Truncate overlong names, preserving the tail
  // (where the distinguishing test filename lives) and keeping a short
  // hash prefix so collisions between long names stay detectable.
  constexpr size_t kMaxComponentBytes = 240;
  constexpr size_t kHashHexLength = 8;
  std::string out;
  if (filename.size() > kMaxComponentBytes) {
    // Simple 32-bit FNV-1a over the full original string.
    uint32_t hash = 2166136261u;
    for (unsigned char c : filename) {
      hash ^= static_cast<uint32_t>(c);
      hash *= 16777619u;
    }
    char hashBuf[kHashHexLength + 1];
    std::snprintf(hashBuf, sizeof(hashBuf), "%08x", hash);
    // Keep the tail (the distinguishing filename + extension); replace the
    // long prefix with an 8-char hash so the result fits in 240 bytes.
    const size_t tailLen = kMaxComponentBytes - kHashHexLength - 1;
    out.reserve(kMaxComponentBytes);
    out.append(hashBuf, kHashHexLength);
    out.push_back('_');
    for (char raw : filename.substr(filename.size() - tailLen)) {
      const unsigned char c = static_cast<unsigned char>(raw);
      out.push_back(isSafeArtifactChar(c) ? static_cast<char>(c) : '_');
    }
    return out;
  }
  out.reserve(filename.size());
  for (char raw : filename) {
    const unsigned char c = static_cast<unsigned char>(raw);
    out.push_back(isSafeArtifactChar(c) ? static_cast<char>(c) : '_');
  }
  return out;
}

std::string WriteBitmapToTestOutputs(const RendererBitmap& bitmap, std::string_view label) {
  const std::filesystem::path path =
      parityOutputDir() / ("actual_" + EscapeArtifactFilename(label) + ".png");
  RendererImageIO::writeRgbaPixelsToPngFile(path.string().c_str(), bitmap.pixels,
                                            bitmap.dimensions.x, bitmap.dimensions.y,
                                            bitmap.rowBytes / 4u);
  return path.string();
}

void ExpectBitmapsIdentical(const RendererBitmap& actual, const RendererBitmap& expected,
                            std::string_view label) {
  // An empty bitmap is a render that was not read back. Two of them agree on every size field, so
  // without this they would reach the pixel comparison with no pixels, which is never identity.
  if (actual.empty() || expected.empty()) {
    ADD_FAILURE() << label << ": " << EmptyBitmapSides(actual, expected)
                  << ", so the renderer returned no pixels to compare";
    return;
  }
  if (actual.dimensions != expected.dimensions || actual.rowBytes != expected.rowBytes ||
      actual.pixels.size() != expected.pixels.size()) {
    ADD_FAILURE() << label << ": bitmap size mismatch (actual " << actual.dimensions.x << "x"
                  << actual.dimensions.y << " vs expected " << expected.dimensions.x << "x"
                  << expected.dimensions.y << ")";
    return;
  }

  const int width = actual.dimensions.x;
  const int height = actual.dimensions.y;
  const size_t strideInPixels = actual.rowBytes / 4u;

  auto comparison = svg_suite::CompareImages({width, height, strideInPixels, expected.pixels},
                                             {width, height, strideInPixels, actual.pixels});
  ASSERT_TRUE(comparison.error.empty()) << comparison.error;
  ASSERT_TRUE(comparison.mismatchedPixels.has_value());
  const int mismatched = *comparison.mismatchedPixels;
  const auto& diffImage = comparison.diff->data;
  if (mismatched == 0) {
    std::cout << "[" << label << "] PASS bitmap identity (0 px differ)\n";
    return;
  }

  const std::filesystem::path outDir = parityOutputDir();
  const std::string flat = EscapeArtifactFilename(label);
  RendererImageIO::writeRgbaPixelsToPngFile((outDir / ("actual_" + flat + ".png")).string().c_str(),
                                            actual.pixels, width, height, strideInPixels);
  RendererImageIO::writeRgbaPixelsToPngFile(
      (outDir / ("expected_" + flat + ".png")).string().c_str(), expected.pixels, width, height,
      strideInPixels);
  RendererImageIO::writeRgbaPixelsToPngFile((outDir / ("diff_" + flat + ".png")).string().c_str(),
                                            diffImage, width, height, strideInPixels);
  ADD_FAILURE() << label << ": " << mismatched << " pixels differ (expected identical). Diff: "
                << (outDir / ("diff_" + flat + ".png")).string();
}

void ExpectBitmapsDiffer(const RendererBitmap& actual, const RendererBitmap& expected,
                         std::string_view label, std::source_location caller) {
  if (!test::ExpectSnapshotHasPixels(actual, caller) ||
      !test::ExpectSnapshotHasPixels(expected, caller)) {
    return;
  }
  testing::TestPartResultArray differences;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &differences);
    ExpectBitmapsIdentical(actual, expected, label);
  }
  if (differences.size() == 0) {
    ADD_FAILURE_AT(caller.file_name(), caller.line())
        << label << ": expected the renders to differ, but they are pixel-identical";
  }
}

std::string RenderTerminalComparisonGridForTesting(const TerminalImageView& actual,
                                                   const TerminalImageView& expected,
                                                   const TerminalImageView& diff,
                                                   int maxTerminalWidth,
                                                   TerminalPixelMode pixelMode,
                                                   const TerminalImageViewerConfig& config) {
  const int columnPadding = 2;
  const int maxColumnWidth = std::max(10, (maxTerminalWidth - columnPadding) / 2);

  TerminalImageViewer viewer;
  std::string actualText = renderCell(actual, "Actual", viewer, pixelMode, config, maxColumnWidth);
  std::string expectedText =
      renderCell(expected, "Expected", viewer, pixelMode, config, maxColumnWidth);
  std::string diffText = renderCell(diff, "Diff", viewer, pixelMode, config, maxColumnWidth);

  std::string output;

  if (config.enableITermInlineImages) {
    // For iTerm inline images, calculate the actual row height based on image size
    // iTerm uses width=30%, so we calculate expected rows dynamically
    const int imageRows = viewer.calculateITermImageRows(
        actual.width, actual.height, 30, TerminalImageViewer::DetectTerminalSize(),
        TerminalImageViewer::DetectTerminalCellSize());

    const std::string ESC = "\x1b";

    std::ostringstream result;
    result << "Actual:\n";
    result << actualText;
    result << ESC << "[" << imageRows << "A";  // Move up to the start line
    result << "Expected:";
    result << ESC << "[1B";  // Move down one line
    result << ESC << "[9D";  // Move left to the start of the "Expected" image

    result << expectedText;
    result << "\n";

    // Output the diff on a second line
    result << "Diff:\n";
    result << diffText;

    output = result.str();
  } else {
    // Convert into two columns for side-by-side images.
    const std::vector<std::string> emptyLines = {""};

    std::vector<std::string> actualLines = splitLines(actualText);
    std::vector<std::string> expectedLines = splitLines(expectedText);
    std::vector<std::string> diffLines = splitLines(diffText);

    actualLines.insert(actualLines.begin(), "Actual");
    expectedLines.insert(expectedLines.begin(), "Expected");
    diffLines.insert(diffLines.begin(), "Diff");

    const int leftWidth = std::max(maxVisibleWidth(actualLines), maxVisibleWidth(diffLines));
    const int rightWidth = std::max(maxVisibleWidth(expectedLines), maxVisibleWidth(emptyLines));

    std::vector<std::string> combined =
        combineColumns(actualLines, expectedLines, leftWidth, rightWidth, columnPadding);
    std::vector<std::string> lower =
        combineColumns(diffLines, emptyLines, leftWidth, rightWidth, columnPadding);
    combined.insert(combined.end(), lower.begin(), lower.end());

    for (const std::string& line : combined) {
      output.append(line);
      output.push_back('\n');
    }
  }

  return output;
}

void RegisterFontsFromDirectoryForTesting(SVGDocument& document,
                                          const std::filesystem::path& fontsDir) {
  registerFontsFromDirectory(document, fontsDir);
}

namespace {

bool isSafeRelativeSubpath(const std::filesystem::path& relativePath) {
  if (relativePath.empty() || relativePath.is_absolute() || relativePath.has_root_name() ||
      relativePath.has_root_directory()) {
    return false;
  }
  for (const auto& part : relativePath) {
    if (part == ".." || part == ".") {
      return false;
    }
  }
  return true;
}

bool isCanonicalSubdirectoryWithin(const std::filesystem::path& root,
                                   const std::filesystem::path& candidate) {
  std::error_code error;
  if (std::filesystem::is_symlink(candidate, error) || error) {
    return false;
  }
  const std::filesystem::path canonicalRoot = std::filesystem::canonical(root, error);
  if (error) {
    return false;
  }
  const std::filesystem::path canonicalCandidate = std::filesystem::canonical(candidate, error);
  return !error && isSafeRelativeSubpath(canonicalCandidate.lexically_relative(canonicalRoot));
}

std::optional<std::filesystem::path> resolveTestFontsDirectory(
    const std::optional<std::filesystem::path>& resourceDir, std::string_view fontDirRelative) {
  if (fontDirRelative.empty()) {
    if (resourceDir && std::filesystem::is_directory(*resourceDir / "fonts")) {
      return *resourceDir / "fonts";
    }
    return std::nullopt;
  }

  const std::filesystem::path relativePath(fontDirRelative);
  if (!resourceDir.has_value() || !isSafeRelativeSubpath(relativePath)) {
    ADD_FAILURE() << "Invalid case-scoped font directory: " << fontDirRelative;
    return std::nullopt;
  }

  const std::filesystem::path candidate = *resourceDir / relativePath;
  std::error_code dirError;
  if (!std::filesystem::is_directory(candidate, dirError) || dirError) {
    ADD_FAILURE() << "Missing case-scoped font directory: " << candidate;
    return std::nullopt;
  }
  if (!isCanonicalSubdirectoryWithin(*resourceDir, candidate)) {
    ADD_FAILURE() << "Escaping or symlinked case-scoped font directory: " << candidate;
    return std::nullopt;
  }
  return candidate;
}

}  // namespace

SVGDocument ImageComparisonTestFixture::loadSVG(
    const char* filename, const std::optional<std::filesystem::path>& resourceDir,
    std::unique_ptr<ResourceLoaderInterface> resourceLoader, std::string_view fontDirRelative,
    bool includeDefaultFonts) {
  std::ifstream file(filename);
  EXPECT_TRUE(file) << "Failed to open file: " << filename;
  if (!file) {
    return SVGDocument();
  }

  std::string fileData;
  file.seekg(0, std::ios::end);
  const std::streamsize fileLength = file.tellg();
  file.seekg(0);

  fileData.resize(fileLength);
  file.read(fileData.data(), fileLength);

  parser::SVGParser::Options options;

  SVGDocument::Settings settings;
  if (resourceLoader) {
    settings.resourceLoader = std::move(resourceLoader);
  } else if (resourceDir) {
    settings.resourceLoader = std::make_unique<SandboxedFileResourceLoader>(
        ResolveRunfilesResourceRootForTesting(*resourceDir, filename),
        std::filesystem::path(filename));
  }
  // SVG images see the test fonts too, as they would see the fonts installed on a system.
  std::vector<std::filesystem::path> fontDirs;
  if (const auto scoped = resolveTestFontsDirectory(resourceDir, fontDirRelative)) {
    fontDirs.push_back(*scoped);
    if (includeDefaultFonts && !fontDirRelative.empty()) {
      if (const auto defaults = resolveTestFontsDirectory(resourceDir, {})) {
        fontDirs.push_back(*defaults);
      }
    }
    settings.resourceFamilyBudget = std::make_shared<components::DocumentResourceFamilyBudget>(
        components::DocumentResourceFamilyBudget::Limits{
            .parsedPayloadBytes = options.maximumParsedPayloadSize,
        });
    settings.svgParseCallback =
        SvgParseCallbackWithTestFonts(options, settings.resourceFamilyBudget, fontDirs);
  }

  ParseWarningSink disabled = ParseWarningSink::Disabled();
  auto maybeResult = parser::SVGParser::ParseSVG(fileData, disabled, options, std::move(settings));
  EXPECT_FALSE(maybeResult.hasError()) << "Parse Error: " << maybeResult.error();
  if (maybeResult.hasError()) {
    return SVGDocument();
  }

  SVGDocument document = std::move(maybeResult.result());
  TrustDocumentFontFacesForTesting(document);

  // If a resource directory is provided, load any fonts from its fonts/ subdirectory.
  for (const auto& dir : fontDirs) {
    registerFontsFromDirectory(document, dir);
  }

  return document;
}

void ImageComparisonTestFixture::renderAndCompare(SVGDocument& document,
                                                  const std::filesystem::path& svgFilename,
                                                  const char* goldenImageFilename) {
  const ImageComparisonTestcase& testcase = std::get<0>(GetParam());
  const ComparisonMode mode = std::get<1>(GetParam());

  renderAndCompare(document, svgFilename, goldenImageFilename, testcase.params, mode);
}

void ImageComparisonTestFixture::renderAndCompare(SVGDocument& document,
                                                  const std::filesystem::path& svgFilename,
                                                  const char* goldenImageFilename,
                                                  const ImageComparisonParams& params,
                                                  ComparisonMode mode) {
  const RendererBackend backend = BackendForMode(mode);

  if (const std::optional<std::string> skipReason = skipReasonIfUnsupported(backend, params);
      skipReason.has_value()) {
    GTEST_SKIP() << *skipReason;
  }

  // Goldens are shared across backends. Per-test exceptions belong in
  // ImageComparisonParams so every comparison mode sees the same policy.
  // Exception: a verified-correct Geode output that differs from the shared
  // reference only by a sub-pixel analytic difference may carry its own
  // per-backend golden, used ONLY for the GeodeGolden mode.
  std::string geodeGoldenStorage;
  const char* effectiveGoldenFilename = goldenImageFilename;
  if (mode == ComparisonMode::GeodeGolden && !params.geodeOverrideGoldenFilename.empty()) {
    geodeGoldenStorage = std::string(params.geodeOverrideGoldenFilename);
    effectiveGoldenFilename = geodeGoldenStorage.c_str();
  }

  // The canvas is explicit, implied by the image this mode compares with, or the document's own.
  const CanvasSizeResult canvas = ResolveComparisonCanvasSize(
      params, effectiveGoldenFilename, MissingGoldenCanvasFallback(svgFilename));
  ASSERT_TRUE(canvas.error.empty()) << canvas.error;
  if (canvas.size) {
    document.setCanvasSize(canvas.size->x, canvas.size->y);
  }

  std::cout << "[  COMPARE ] " << svgFilename.string() << " [" << RendererBackendName(backend)
            << "]: ";  // No endl yet, the line will be continued

  const RendererBitmap snapshot = NormalizeSnapshot(RenderDocumentWithBackend(document, backend));
  ASSERT_FALSE(snapshot.empty()) << "the " << RendererBackendName(backend)
                                 << " renderer returned an empty snapshot, so there are no pixels "
                                    "to compare with the golden";
  ASSERT_EQ(snapshot.rowBytes % 4u, 0u);

  const size_t strideInPixels = snapshot.rowBytes / 4u;
  const int width = snapshot.dimensions.x;
  const int height = snapshot.dimensions.y;
  ASSERT_GT(width, 0);
  ASSERT_GT(height, 0);
  ASSERT_EQ(snapshot.pixels.size(), snapshot.rowBytes * static_cast<std::size_t>(height));

  if (params.updateGoldenFromEnv) {
    const char* goldenImageDirToUpdate = getenv("UPDATE_GOLDEN_IMAGES_DIR");
    if (goldenImageDirToUpdate != nullptr) {
      const std::filesystem::path goldenImagePath =
          std::filesystem::path(goldenImageDirToUpdate) / goldenImageFilename;
      std::filesystem::create_directories(goldenImagePath.parent_path());
      RendererImageIO::writeRgbaPixelsToPngFile(goldenImagePath.string().c_str(), snapshot.pixels,
                                                width, height, strideInPixels);
      std::cout << "Updated golden image: " << goldenImagePath.string() << "\n";
      return;
    }
  }

  // If the resolved golden image doesn't exist and UPDATE_GOLDEN_IMAGES_DIR is set, create it
  // from the current rendering regardless of backend.
  if (!std::filesystem::exists(effectiveGoldenFilename)) {
    const char* goldenImageDirToUpdate = getenv("UPDATE_GOLDEN_IMAGES_DIR");
    if (goldenImageDirToUpdate != nullptr) {
      const std::filesystem::path goldenImagePath =
          std::filesystem::path(goldenImageDirToUpdate) / effectiveGoldenFilename;
      std::filesystem::create_directories(goldenImagePath.parent_path());
      RendererImageIO::writeRgbaPixelsToPngFile(goldenImagePath.string().c_str(), snapshot.pixels,
                                                width, height, strideInPixels);
      std::cout << "Created golden image: " << goldenImagePath.string() << "\n";
      return;
    }
  }

  if (params.isRenderOnly()) {
    std::cout << "RENDER-ONLY (comparison skipped, " << params.renderOnlyBucket() << ")";
    if (!params.reason.empty()) {
      std::cout << ": " << params.reason;
    }
    std::cout << "\n";
    return;
  }

  auto maybeGoldenImage = RendererImageTestUtils::readRgbaImageFromPngFile(effectiveGoldenFilename);
  ASSERT_TRUE(maybeGoldenImage.has_value());

  Image goldenImage = std::move(maybeGoldenImage.value());
  ASSERT_EQ(goldenImage.width, width);
  ASSERT_EQ(goldenImage.height, height);
  ASSERT_EQ(goldenImage.strideInPixels, strideInPixels);
  ASSERT_EQ(goldenImage.data.size(), snapshot.pixels.size());

  const int maxMismatchedPixels = params.effectiveMaxMismatchedPixels(mode);
  auto comparison = svg_suite::CompareImages(
      {width, height, strideInPixels, goldenImage.data},
      {width, height, strideInPixels, snapshot.pixels},
      {.threshold = params.threshold,
       .maxMismatchedPixels = maxMismatchedPixels,
       .includeAntiAliasing = params.includeAntiAliasing,
       .acceptQuarterPixelEdgeCoverage = acceptsQuarterPixelEdgeCoverage(params, mode)});
  ASSERT_TRUE(comparison.error.empty()) << comparison.error;
  ASSERT_TRUE(comparison.mismatchedPixels.has_value());
  const int mismatchedPixels = *comparison.mismatchedPixels;
  const auto& diffImage = comparison.diff->data;
  if (mismatchedPixels > maxMismatchedPixels) {
    std::cout << "FAIL (" << mismatchedPixels << " pixels differ, with " << maxMismatchedPixels
              << " max)\n";

    const std::filesystem::path actualImagePath =
        parityOutputDir() / ("actual_" + EscapeArtifactFilename(effectiveGoldenFilename));
    RendererImageIO::writeRgbaPixelsToPngFile(actualImagePath.string().c_str(), snapshot.pixels,
                                              width, height, strideInPixels);

    const std::filesystem::path expectedImagePath =
        parityOutputDir() / ("expected_" + EscapeArtifactFilename(effectiveGoldenFilename));
    EXPECT_TRUE(RendererImageIO::writeRgbaPixelsToPngFile(
        expectedImagePath.string().c_str(), goldenImage.data, width, height, strideInPixels));

    const std::filesystem::path diffFilePath =
        parityOutputDir() / ("diff_" + EscapeArtifactFilename(effectiveGoldenFilename));
    RendererImageIO::writeRgbaPixelsToPngFile(diffFilePath.string().c_str(), diffImage, width,
                                              height, strideInPixels);

    const bool suppressVerboseOutput = suppressVerboseFailureOutputForLlm();
    if (!suppressVerboseOutput) {
      std::cout << "=> Re-rendering with verbose backend output\n";
      (void)RenderDocumentWithBackend(document, backend, /*verbose=*/true);
    } else {
      printVerboseFailureOutputOverrideHint();
    }

    ADD_FAILURE() << mismatchedPixels << " pixels different.";

    if (!suppressVerboseOutput) {
      // Output the SVG content for easier debugging
      std::cout << "\n\nSVG Content for " << svgFilename.filename().string() << ":\n---\n";
      std::ifstream svgFile(svgFilename);
      if (svgFile) {
        std::string svgContent((std::istreambuf_iterator<char>(svgFile)),
                               std::istreambuf_iterator<char>());
        std::cout << svgContent << "\n---\n";
      } else {
        std::cout << "Could not read SVG file: " << svgFilename << "\n---\n";
      }
    }

    std::cout << "Actual rendering: " << actualImagePath.string() << "\n";
    std::cout << "Expected: " << expectedImagePath.string() << "\n";
    std::cout << "Diff: " << diffFilePath.string() << "\n\n";

    const std::optional<TerminalPreviewConfig> previewConfig = PreviewConfigFromEnv(params);
    if (previewConfig.has_value()) {
      TerminalImageViewerConfig viewerConfig = TerminalImageViewer::DetectConfigFromEnvironment();
      viewerConfig.autoScale = true;  // Enable auto-scaling for terminal preview

      const TerminalImageView actualView{snapshot.pixels, width, height, strideInPixels};
      const TerminalImageView expectedView{goldenImage.data, width, height, strideInPixels};
      const TerminalImageView diffView{diffImage, width, height, strideInPixels};

      std::cout << "Terminal preview:\n"
                << RenderTerminalComparisonGridForTesting(actualView, expectedView, diffView,
                                                          previewConfig->terminalWidth,
                                                          previewConfig->pixelMode, viewerConfig)
                << "\n";
    }

    if (params.updateGoldenFromEnv) {
      std::cout << "To update the golden image, prefix UPDATE_GOLDEN_IMAGES_DIR=$(bazel info "
                   "workspace) to the bazel run command, e.g.:\n";
      std::cout << "  UPDATE_GOLDEN_IMAGES_DIR=$(bazel info workspace) bazel run "
                   "//donner/svg/renderer/tests:renderer_tests\n\n";
    }
  } else {
    std::cout << "PASS";
    if (mismatchedPixels != 0) {
      std::cout << " (" << mismatchedPixels << " pixels differ, out of " << maxMismatchedPixels
                << " max)";
    }
    std::cout << "\n";
  }
  printEdgeCoverage(comparison);
}

}  // namespace donner::svg
