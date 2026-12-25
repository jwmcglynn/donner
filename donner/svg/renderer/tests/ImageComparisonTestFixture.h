/// @file
#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <ostream>
#include <source_location>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "donner/svg/SVGDocument.h"
#include "donner/svg/renderer/TerminalImageViewer.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"
#include "donner/svg/text/TextTier.h"

namespace donner::svg {

/**
 * @brief Which renderer output a parameterized image-comparison run compares.
 *
 * The geode-enabled build runs each test under multiple modes (one golden
 * comparison per backend); the pure-CPU build runs `TinyGolden` only.
 */
enum class ComparisonMode : uint8_t {
  /// tiny-skia render vs the committed resvg golden (ground truth; every build).
  TinyGolden,
  /// geode render vs the committed golden (today's geode behavior; geode build).
  GeodeGolden,
};

/**
 * @brief The renderer backend a comparison mode renders with.
 *
 * @param mode The comparison mode.
 * @return The backend used to produce the "actual" image for the mode.
 */
constexpr RendererBackend BackendForMode(ComparisonMode mode) {
  return mode == ComparisonMode::TinyGolden ? RendererBackend::TinySkia : RendererBackend::Geode;
}

/**
 * @brief Short suffix appended to a test name to disambiguate modes.
 *
 * @param mode The comparison mode.
 * @return Suffix string (e.g. "TinyGolden").
 */
std::string_view ComparisonModeName(ComparisonMode mode);

/**
 * @brief The comparison modes active for the current build.
 *
 * Pure-CPU build: `{ TinyGolden }`. Geode-enabled build:
 * `{ TinyGolden, GeodeGolden }`. The former `GeodeTinyParity` mode is retired.
 *
 * @return The active modes, in run order.
 */
const std::vector<ComparisonMode>& ActiveComparisonModes();

/**
 * @brief Default maximum number of mismatched pixels allowed in image comparisons.
 *
 * Circle rendering is slightly different since Donner uses four custom curves instead of arcTo.
 * This constant allows a small number of mismatched pixels to accommodate these differences.
 */
static constexpr int kDefaultMismatchedPixels = 100;

/**
 * @brief Default per-pixel color difference threshold for image comparisons.
 *
 * Every comparison uses 0.02 unless its params set another value. A pixel whose color difference
 * exceeds the threshold counts toward the mismatched-pixel budget (default
 * \ref kDefaultMismatchedPixels). In the resvg suite, a threshold above 0.05 must be recorded in
 * `THRESHOLD_ALLOWLIST` in `tools/resvg_parity/parity_report.py`, which may only shrink.
 */
static constexpr float kDefaultThreshold = 0.02f;

/**
 * @brief Parameters for controlling image comparison tests.
 *
 * This struct allows customization of various aspects of the image comparison process,
 * such as error thresholds, skipping tests, and overriding golden image filenames.
 */
struct ImageComparisonParams {
  /// Maximum allowed difference per pixel (0.0 to 1.0).
  float threshold = kDefaultThreshold;
  /// Maximum number of pixels that can exceed the threshold.
  int maxMismatchedPixels = kDefaultMismatchedPixels;
  /// Override for maxMismatchedPixels when running without HarfBuzz text shaping
  /// (\ref BuiltTextTier is not \ref TextTier::Full). -1 means use maxMismatchedPixels for all
  /// configs.
  int simpleTextMaxMismatchedPixels = -1;
  /// Override for maxMismatchedPixels when rendering with Geode. -1 means use
  /// the active text-config maxMismatchedPixels budget.
  int geodeMaxMismatchedPixels = -1;
  /// If true, skip this test when running without HarfBuzz (simple text).
  bool skipSimpleText = false;
  /// If true, count anti-aliased pixels as mismatches instead of suppressing them.
  bool includeAntiAliasing = false;
  /// If true, the `GeodeGolden` comparison against the vendored resvg reference, or the shared
  /// golden, accepts edge pixels whose coverage differs from that quarter-pixel quantized image by
  /// no more than the quantization allows
  /// (`svg_suite::ComparisonOptions::acceptQuarterPixelEdgeCoverage`). Set it through
  /// \ref withGeodeQuarterPixelEdgeCoverage.
  bool geodeQuarterPixelEdgeCoverage = false;
  /// If true, skip this test case.
  bool skip = false;
  /// If true, allow updating golden images via an environment variable.
  bool updateGoldenFromEnv = false;
  /// If true, emit a terminal preview grid when comparisons fail.
  bool showTerminalPreview = true;
  /// Optional canvas size override, which determines the size of the rendered image.
  std::optional<Vector2i> canvasSize;
  /// If true and \ref canvasSize is unset, render on the canvas the comparison's reference image
  /// was rendered on (\ref ResolveComparisonCanvasSize). A reference that cannot be read fails the
  /// comparison instead of falling back to the document's own size.
  bool canvasSizeFromReference = false;
  /// Optional filename to use for the golden image, overriding the default.
  std::string_view overrideGoldenFilename;
  /// Optional Geode-specific golden image, used ONLY for the `GeodeGolden`
  /// comparison mode. Captures Geode's (correct) output when it legitimately
  /// differs from the shared resvg/tiny golden by a genuine sub-pixel analytic
  /// difference that no structural fix can close (e.g. amplified 8-bit
  /// filter-intermediate precision, or GPU bilinear resampling of a feImage
  /// raster). The TinyGolden mode still compares against the shared golden.
  std::string_view geodeOverrideGoldenFilename;
  /// Optional font directory relative to the resource root, replacing the default `fonts/`
  /// directory for this test case (for example, a case-scoped font subset that would collide with
  /// a global font of the same family name).
  std::string fontDirectory;
  /// Keep the corpus faces available after the case-specific faces for mixed-family runs.
  bool includeDefaultFonts = false;
  /// If false, skip the test when the active backend is TinySkia.
  bool allowTinySkia = true;
  /// If false, skip the test when the active backend is Geode.
  bool allowGeode = true;
  /// If false, skip the test when the active backend is Geode and \ref BuiltTextTier is not
  /// \ref TextTier::Full. Set it through \ref disableGeodeForSimpleText.
  bool allowGeodeSimpleText = true;
  /// Bitmask of required backend features, built from \ref RendererBackendFeatureMask.
  uint32_t requiredFeatures = 0;
  /// Human-readable reason used when backend restrictions cause a skip.
  std::string_view backendRequirementReason;
  /// Human-readable reason attached to Skip / UndefinedBehavior / DeprecatedInSVG2 /
  /// WithThreshold overrides.
  /// Surfaced in test skip messages and failure output - prefer this over trailing
  /// `// comments` so the reason is discoverable from test logs.
  std::string_view reason;

  /**
   * @brief Creates parameters to skip a test.
   *
   * A skipped test does not render, so it loses regression, no-crash and sanitizer coverage. In
   * the resvg suite a skip is only for an unimplemented feature with an issue number,
   * `Not impl: <feature> (#<issue>)`, and every skip must be listed in `SKIP_ALLOWLIST` in
   * `tools/resvg_parity/parity_report.py`, which needs maintainer approval to grow. Reference
   * disagreements, harness mismatches and API-policy differences compare against a
   * Donner-rendered golden with a recorded justification instead (\ref WithGoldenOverride).
   * @param reason Human-readable explanation, shown in the skip message.
   * @return ImageComparisonParams configured to skip.
   */
  static ImageComparisonParams Skip(std::string_view reason = std::string_view()) {
    ImageComparisonParams result;
    result.skip = true;
    result.reason = reason;
    return result;
  }

  /**
   * @brief Renders the test without a pixel comparison because its behavior is undefined.
   *
   * For tests whose output the specification leaves undefined or implementation-defined, or
   * whose resvg reference is the UB marker image. Rendering still has to complete, which keeps
   * no-crash and sanitizer coverage. Reference disagreements, harness mismatches and API-policy
   * differences use \ref WithGoldenOverride with a reason; unimplemented features use \ref Skip.
   * @param reason Human-readable explanation, shown in the test log.
   * @return ImageComparisonParams configured to render without comparing.
   */
  static ImageComparisonParams UndefinedBehavior(std::string_view reason) {
    ImageComparisonParams result;
    result.renderOnly_ = true;
    result.renderOnlyBucket_ = "undefined behavior";
    result.reason = reason;
    return result;
  }

  /**
   * @brief Renders the test without a pixel comparison because it exercises a feature that SVG 2
   * removed or deprecated.
   *
   * For features Donner deliberately does not implement because SVG 2 removed or deprecated them,
   * such as `enable-background`, `<tref>` or `icc-color()` paint. Rendering still has to complete,
   * which keeps no-crash and sanitizer coverage for documents that use the old feature.
   * @param reason Human-readable explanation naming the feature, shown in the test log.
   * @return ImageComparisonParams configured to render without comparing.
   */
  static ImageComparisonParams DeprecatedInSVG2(std::string_view reason) {
    ImageComparisonParams result;
    result.renderOnly_ = true;
    result.renderOnlyBucket_ = "deprecated in SVG 2";
    result.reason = reason;
    return result;
  }

  /**
   * @brief Creates parameters with a specific threshold and maximum mismatched pixels.
   *
   * @param threshold The per-pixel difference threshold.
   * @param maxMismatchedPixels The maximum number of pixels allowed to mismatch.
   * @param reason Human-readable explanation for why the threshold is raised.
   * @return ImageComparisonParams configured with the specified thresholds.
   */
  static ImageComparisonParams WithThreshold(float threshold,
                                             int maxMismatchedPixels = kDefaultMismatchedPixels,
                                             std::string_view reason = std::string_view()) {
    ImageComparisonParams result;
    result.threshold = threshold;
    result.maxMismatchedPixels = maxMismatchedPixels;
    result.reason = reason;
    return result;
  }

  /**
   * @brief Creates parameters with an overridden golden image filename.
   *
   * In the resvg suite every golden override needs a reason (here, or through \ref withReason or
   * \ref withGeodeGoldenOverride), and the golden needs a row with its SHA-256 in
   * `donner/svg/renderer/testdata/golden/README.md`; `parity_report_tests` checks both.
   *
   * @param filename The filename to use for the golden image.
   * @param threshold Optional per-pixel difference threshold to use with the override.
   * @param reason Human-readable explanation for why the override is needed.
   * @return ImageComparisonParams configured with the golden override.
   */
  static ImageComparisonParams WithGoldenOverride(std::string_view filename,
                                                  float threshold = kDefaultThreshold,
                                                  std::string_view reason = std::string_view()) {
    ImageComparisonParams result;
    result.overrideGoldenFilename = filename;
    result.threshold = threshold;
    result.reason = reason;
    return result;
  }

  /**
   * @brief Attach a human-readable reason to a chained Params() expression.
   *
   * Use when you're starting from `Params()` (or any other builder) and want
   * to record why the override exists. Surfaces in skip/failure messages.
   *
   * @param text Reason text.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& withReason(std::string_view text) {
    reason = text;
    return *this;
  }

  /**
   * @brief Use a Geode-specific golden for the `GeodeGolden` comparison mode.
   *
   * The shared golden still gates `TinyGolden`. Use only when Geode's output is
   * verified correct and differs from the shared reference by a genuine
   * sub-pixel analytic difference (never to absorb a structural bug).
   *
   * @param filename Path (under the workspace) to the Geode golden PNG.
   * @param text Justification for the per-backend golden.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& withGeodeGoldenOverride(std::string_view filename,
                                                 std::string_view text = std::string_view()) {
    geodeOverrideGoldenFilename = filename;
    if (!text.empty()) {
      reason = text;
    }
    return *this;
  }

  /**
   * @brief Overrides the test font directory for this case, relative to the resource root.
   *
   * Replaces the default `fonts/` directory so a case-scoped font (such as a subset claiming the
   * same family name as a global font) is loaded only for this test case.
   *
   * @param dir Relative path under the resource root (e.g.
   * `"fonts/case-scoped/text/color-font/cbdt"`).
   * @param includeDefaults Also register the ordinary corpus fonts after this directory.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& withFontDirectory(std::string_view dir, bool includeDefaults = false) {
    fontDirectory = std::string(dir);
    includeDefaultFonts = includeDefaults;
    return *this;
  }

  /**
   * @brief Counts anti-aliased pixel differences as mismatches.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& includeAntiAliasingDifferences() {
    includeAntiAliasing = true;
    return *this;
  }

  /**
   * @brief Lets the `GeodeGolden` comparison accept quarter-pixel edge coverage differences.
   *
   * For a row whose vendored resvg reference samples coverage on four sub-scanlines per pixel, so
   * its horizontal edges sit on quarter-pixel boundaries while Geode renders exact coverage. The
   * comparison then accepts an edge pixel that both images cover partially, whose upper or lower
   * neighbor in the reference is empty or fully covered (and neither the pixel above nor the pixel
   * below has its alpha), whose alphas differ by at most
   * `svg_suite::kQuarterPixelEdgeCoverageMaxAlphaDelta` and whose colors match when both carry the
   * smaller alpha (`svg_suite::ComparisonOptions::acceptQuarterPixelEdgeCoverage`).
   * Other comparison modes, and a comparison against a Geode golden, are unaffected. A shared
   * golden (\ref WithGoldenOverride) is compared under the rule too, so it must be quarter-pixel
   * quantized: in the resvg suite, a Donner software rendering recorded in the golden README.
   * In the resvg suite every such row must be listed in `QUARTER_PIXEL_EDGE_ALLOWLIST` in
   * `tools/resvg_parity/parity_report.py`; `//tools/resvg_parity:parity_report_tests` checks that
   * the list equals the opted-in rows.
   *
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& withGeodeQuarterPixelEdgeCoverage() {
    geodeQuarterPixelEdgeCoverage = true;
    return *this;
  }

  /**
   * @brief Enables updating golden images based on an environment variable.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& enableGoldenUpdateFromEnv() {
    updateGoldenFromEnv = true;
    return *this;
  }

  /**
   * @brief Sets a custom canvas size for rendering.
   *
   * @param width The width of the canvas.
   * @param height The height of the canvas.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& setCanvasSize(int width, int height) {
    canvasSize = Vector2i(width, height);
    return *this;
  }

  /**
   * @brief Sets \ref canvasSizeFromReference, so the case renders on the canvas its reference
   * image implies unless \ref setCanvasSize sets one.
   *
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& enableCanvasSizeFromReference() {
    canvasSizeFromReference = true;
    return *this;
  }

  /**
   * @brief Disables one backend for this test case.
   *
   * @param backend The backend to disable.
   * @param reason Optional human-readable skip reason.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& disableBackend(RendererBackend backend,
                                        std::string_view reason = std::string_view()) {
    switch (backend) {
      case RendererBackend::TinySkia: allowTinySkia = false; break;
      case RendererBackend::Geode: allowGeode = false; break;
    }

    if (!reason.empty()) {
      backendRequirementReason = reason;
    }

    return *this;
  }

  /**
   * @brief Disables the Geode comparison in the simple text tier only, for a cause that tier alone
   * has; the Geode comparison with full text shaping still runs.
   *
   * @param reason Human-readable skip reason.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& disableGeodeForSimpleText(std::string_view reason) {
    allowGeodeSimpleText = false;
    backendRequirementReason = reason;
    return *this;
  }

  /**
   * @brief Returns true if the comparison with \p backend runs, in a build whose text tier is full
   * (\p fullText) or simple.
   *
   * @param backend The backend the comparison renders with.
   * @param fullText True when \ref BuiltTextTier is \ref TextTier::Full.
   */
  bool allowsBackend(RendererBackend backend, bool fullText) const {
    switch (backend) {
      case RendererBackend::TinySkia: return allowTinySkia;
      case RendererBackend::Geode: return allowGeode && (allowGeodeSimpleText || fullText);
    }
    return false;
  }

  /**
   * @brief Requires a renderer feature for this test case.
   *
   * @param feature The feature to require.
   * @param reason Optional human-readable skip reason.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& requireFeature(RendererBackendFeature feature,
                                        std::string_view reason = std::string_view()) {
    requiredFeatures |= RendererBackendFeatureMask(feature);
    if (!reason.empty()) {
      backendRequirementReason = reason;
    }

    return *this;
  }

  /**
   * @brief Sets a separate maxMismatchedPixels for simple text (without HarfBuzz shaping).
   *
   * When \ref BuiltTextTier is not \ref TextTier::Full, this value is used instead of
   * maxMismatchedPixels.
   * This allows tests that require text shaping (combining marks, ligatures, etc.) to have
   * a looser threshold for simple text while keeping a strict threshold for HarfBuzz.
   *
   * @param pixels The max mismatched pixels for simple text.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& withSimpleTextMaxPixels(int pixels) {
    simpleTextMaxMismatchedPixels = pixels;
    return *this;
  }

  /**
   * @brief Sets the max mismatched pixels for this test case.
   *
   * @param pixels The max mismatched pixels.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& withMaxPixelsDifferent(int pixels) {
    maxMismatchedPixels = pixels;
    return *this;
  }

  /**
   * @brief Sets the max mismatched pixels for the Geode comparison mode.
   *
   * @param pixels The max mismatched pixels when rendering with Geode.
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& withGeodeMaxPixelsDifferent(int pixels) {
    geodeMaxMismatchedPixels = pixels;
    return *this;
  }

  /**
   * @brief Skip this test entirely when running without HarfBuzz (simple text).
   *
   * Use this for tests that require text-full features (e.g., color emoji fonts that
   * can't be loaded by stb_truetype at all).
   *
   * @return Reference to this ImageComparisonParams object.
   */
  ImageComparisonParams& onlyTextFull() {
    skipSimpleText = true;
    return *this;
  }

  /**
   * @brief Returns the effective maxMismatchedPixels for the active mode and text config.
   *
   * @param mode The comparison mode being evaluated.
   * @return Max mismatched pixels for the active configuration.
   */
  int effectiveMaxMismatchedPixels(ComparisonMode mode = ComparisonMode::TinyGolden) const {
    const int textConfigMaxMismatchedPixels =
        !IsFullTextBuiltIn() && simpleTextMaxMismatchedPixels >= 0 ? simpleTextMaxMismatchedPixels
                                                                   : maxMismatchedPixels;
    if (BackendForMode(mode) == RendererBackend::Geode && geodeMaxMismatchedPixels >= 0) {
      return geodeMaxMismatchedPixels;
    }

    return textConfigMaxMismatchedPixels;
  }

  /**
   * @brief Returns true if this test should be skipped for the active text config.
   */
  bool shouldSkip() const {
    if (skip) {
      return true;
    }
    return skipSimpleText && !IsFullTextBuiltIn();
  }

  /// True if the case renders without a pixel comparison, which only \ref UndefinedBehavior and
  /// \ref DeprecatedInSVG2 can set. Rendering still has to complete.
  bool isRenderOnly() const { return renderOnly_; }

  /// The render-without-compare bucket for the test log, empty unless \ref isRenderOnly.
  std::string_view renderOnlyBucket() const { return renderOnlyBucket_; }

private:
  // Private so that a designated initializer or field assignment cannot render a case without
  // comparing it outside the two named factories, whose reasons the parity report checks.
  bool renderOnly_ = false;
  std::string_view renderOnlyBucket_;
};

/**
 * @brief Represents a single test case for image comparison.
 *
 * Contains the path to the SVG file to be tested and the parameters for the comparison.
 */
struct ImageComparisonTestcase {
  std::filesystem::path svgFilename;  //!< Path to the SVG file for this test case.
  ImageComparisonParams params;       //!< Parameters for this test case.

  /**
   * @brief Comparison operator for sorting test cases by filename.
   */
  friend bool operator<(const ImageComparisonTestcase& lhs, const ImageComparisonTestcase& rhs) {
    return lhs.svgFilename < rhs.svgFilename;
  }

  /**
   * @brief Stream insertion operator for printing the test case (prints the SVG filename).
   */
  friend std::ostream& operator<<(std::ostream& os, const ImageComparisonTestcase& rhs) {
    return os << rhs.svgFilename.string();
  }
};

/**
 * @brief The parameterized fixture's GTest parameter: a test case + its mode.
 *
 * `INSTANTIATE_TEST_SUITE_P` sites build this via
 * `Combine(ValuesIn(getTestsInCategory(...)), ValuesIn(ActiveComparisonModes()))`.
 */
using ImageComparisonTestParam = std::tuple<ImageComparisonTestcase, ComparisonMode>;

/**
 * @brief Generates a test name from the SVG filename (and mode when >1 active).
 *
 * The mode suffix is emitted only when the build runs more than one comparison
 * mode, so single-mode (CPU) builds keep the exact historical test names that
 * `--test_filter` patterns and golden tooling rely on.
 *
 * @param info Test parameter information containing the test case + mode.
 * @return A string suitable for use as a test name.
 */
std::string TestNameFromFilename(const testing::TestParamInfo<ImageComparisonTestParam>& info);

/**
 * @brief Asserts two live renderer bitmaps are pixel-for-pixel identical.
 *
 * An empty bitmap on either side fails the test: a render that was not read back is never
 * identical to anything, including another empty one.
 *
 * Strict identity pixelmatch (threshold 0, AA included, 0 mismatches allowed) -
 * the renderer suite's shared bitmap-to-bitmap comparator (so tests don't roll a
 * private one; mirrors the editor's `CompareBitmapToBitmap`). On mismatch, adds a
 * gtest failure and writes `actual_/expected_/diff_<label>.png` to
 * `$TEST_UNDECLARED_OUTPUTS_DIR` (else the temp dir). Use when the ground truth
 * is another render (e.g. a re-draw idempotency check), not a committed golden.
 *
 * @param actual The bitmap under test.
 * @param expected The reference bitmap.
 * @param label Short identifier for log output and dumped PNG names.
 */
void ExpectBitmapsIdentical(const RendererBitmap& actual, const RendererBitmap& expected,
                            std::string_view label);

/**
 * @brief Asserts two live renderer bitmaps are not pixel-for-pixel identical, by the strict
 * identity \ref ExpectBitmapsIdentical applies.
 *
 * For a check that a change alters output, so an equivalence test cannot pass by having neither
 * render draw the thing under test. An empty bitmap on either side fails the test at the caller's
 * line, outside the comparison, because its failure inside the comparison would read as a
 * difference. Two identical bitmaps fail the test at the caller's line.
 *
 * @param actual The bitmap under test.
 * @param expected The bitmap it must differ from.
 * @param label Short identifier for log output and dumped PNG names.
 * @param caller Where the check was made; defaults to the call site.
 */
void ExpectBitmapsDiffer(const RendererBitmap& actual, const RendererBitmap& expected,
                         std::string_view label,
                         std::source_location caller = std::source_location::current());

/**
 * @brief Writes @p bitmap to `actual_<label>.png` under `$TEST_UNDECLARED_OUTPUTS_DIR`.
 *
 * For assertions that measure a geometric quantity pixelmatch cannot express (a stroke's device
 * extent, a dash run length), so a CI failure still ships the image that produced the number.
 *
 * @param bitmap Bitmap to write.
 * @param label Short identifier used in the filename.
 * @return Path the bitmap was written to.
 */
std::string WriteBitmapToTestOutputs(const RendererBitmap& bitmap, std::string_view label);

/**
 * @brief Sanitizes a label or path into a single artifact-safe filename component.
 *
 * Replaces any byte outside `[A-Za-z0-9._-]` with `_`. Inputs longer than 240 bytes are truncated
 * to 240 bytes by keeping the trailing 231 sanitized bytes (preserving the distinguishing filename
 * and extension) prefixed with an 8-hex-digit FNV-1a hash of the original input and `_`.
 *
 * @param filename Raw label or path to sanitize.
 * @return Sanitized filename component of at most 240 bytes.
 */
std::string EscapeArtifactFilename(std::string_view filename);

/**
 * @brief The canvas size of one comparison, or why it cannot be determined.
 */
struct CanvasSizeResult {
  /// Canvas to render on; empty when the document's own size applies or on error.
  std::optional<Vector2i> size;
  /// Why the canvas cannot be determined; empty on success.
  std::string error;
};

/**
 * @brief Reads the canvas a reference image was rendered on: the square whose side is the
 * image's longer dimension.
 *
 * The resvg suite renders each reference by fitting the document into a square canvas, so a 2:1
 * document gives a 500x250 reference from a 500x500 canvas. Only the PNG signature and IHDR
 * header are read.
 *
 * @param referencePath The reference PNG.
 * @return The canvas size, or an error naming @p referencePath when it is missing, unreadable,
 * shorter than a PNG header, does not start with the PNG signature and a 13-byte IHDR chunk, or
 * has dimensions outside 1 to 16384 pixels.
 */
CanvasSizeResult CanvasSizeFromReferenceImage(const std::filesystem::path& referencePath);

/**
 * @brief Resolves the canvas of one comparison.
 *
 * The canvas is \ref ImageComparisonParams::canvasSize when set; otherwise, when
 * \ref ImageComparisonParams::canvasSizeFromReference is set, the canvas \p referencePath implies;
 * otherwise none, so the document's own size applies.
 *
 * When \p referencePath does not exist and \p missingReferenceFallback is given, the canvas comes
 * from that image instead. The fixture passes the case's vendored corpus PNG only while
 * `UPDATE_GOLDEN_IMAGES_DIR` is set, so a deleted override golden is written again on the canvas of
 * the case's vendored reference; outside that mode a missing reference fails.
 *
 * @param params Comparison parameters.
 * @param referencePath The image this comparison is compared with.
 * @param missingReferenceFallback Image whose canvas applies when \p referencePath is missing.
 * @return The canvas, or an error when it must come from an image that cannot be read.
 */
CanvasSizeResult ResolveComparisonCanvasSize(
    const ImageComparisonParams& params, const std::filesystem::path& referencePath,
    const std::optional<std::filesystem::path>& missingReferenceFallback = std::nullopt);

/**
 * @brief Terminal preview configuration derived from the environment.
 */
struct TerminalPreviewConfig {
  TerminalPixelMode pixelMode = TerminalPixelMode::kQuarterPixel;  //!< Pixel mode to use.
  int terminalWidth = 120;                                         //!< Maximum terminal width.
};

/**
 * @brief Reads preview configuration and gating flags from the environment.
 */
std::optional<TerminalPreviewConfig> PreviewConfigFromEnv(const ImageComparisonParams& params);

/**
 * @brief Render a 2x2 terminal preview grid for testing.
 */
std::string RenderTerminalComparisonGridForTesting(
    const TerminalImageView& actual, const TerminalImageView& expected,
    const TerminalImageView& diff, int maxTerminalWidth, TerminalPixelMode pixelMode,
    const TerminalImageViewerConfig& viewerConfig = {});

/// Maps a runfiles-tree resource root onto the canonical tree containing @p documentPath.
std::filesystem::path ResolveRunfilesResourceRootForTesting(
    const std::filesystem::path& runfilesRoot, const std::filesystem::path& documentPath);

/// Creates the resvg-only loader that maps two exact HTTPS URLs to pinned local inputs.
/// @param resourceRoot Root for ordinary sandboxed corpus files.
/// @param documentPath Document whose relative references are resolved.
/// @param httpsFixtureRoot Directory holding the two committed HTTP-resource snapshots.
std::unique_ptr<ResourceLoaderInterface> CreateResvgResourceLoaderForTesting(
    const std::filesystem::path& resourceRoot, const std::filesystem::path& documentPath,
    const std::filesystem::path& httpsFixtureRoot);

/// Marks font bytes embedded in a committed golden-test document as trusted test data.
void TrustDocumentFontFacesForTesting(SVGDocument& document);

/**
 * @brief Register the hermetic test font set on @p document.
 *
 * Loads every regular/bold TTF/OTF under @p fontsDir as trusted `@font-face` rules and points the
 * CSS generic families (serif, sans-serif, monospace, cursive, fantasy) at them, so text tests
 * resolve glyphs from checked-in font data instead of whatever the host machine happens to have
 * installed. Exposed for suites that need the same hermetic fonts without the golden-image
 * comparison machinery.
 *
 * @param document Document to register the fonts on.
 * @param fontsDir Directory of font files, e.g. the vendored resvg-test-suite `fonts` directory.
 */
void RegisterFontsFromDirectoryForTesting(SVGDocument& document,
                                          const std::filesystem::path& fontsDir);

/**
 * @brief A Google Test fixture for tests that compare rendered SVG output against golden images.
 *
 * This fixture is parameterized with \ref ImageComparisonTestcase, allowing multiple SVG files
 * to be tested with different comparison parameters. It provides helper methods for loading
 * SVG documents and performing the rendering and comparison.
 */
class ImageComparisonTestFixture : public testing::TestWithParam<ImageComparisonTestParam> {
protected:
  /**
   * @brief Loads an SVG document from the given filename.
   *
   * @param filename The path to the SVG file.
   * @param resourceDir Optional path to a directory containing resources (e.g., external images)
   *                    referenced by the SVG.
   * @param resourceLoader Optional explicit test loader; otherwise files use the sandboxed loader.
   * @param fontDirRelative Optional font directory relative to @p resourceDir, replacing the
   *                        default `fonts/` directory for this document and its SVG sub-documents.
   * @param includeDefaultFonts Retain default corpus faces after the scoped directory.
   * @return The loaded \ref SVGDocument.
   */
  SVGDocument loadSVG(const char* filename,
                      const std::optional<std::filesystem::path>& resourceDir = std::nullopt,
                      std::unique_ptr<ResourceLoaderInterface> resourceLoader = nullptr,
                      std::string_view fontDirRelative = {}, bool includeDefaultFonts = false);

  /**
   * @brief Renders the given SVG document and compares it against a golden image.
   *
   * Uses the test case's effective parameters and comparison mode from the GTest
   * parameter. Only valid for parameterized (`TEST_P`) tests.
   *
   * @param document The \ref SVGDocument to render.
   * @param svgFilename The original path of the SVG file (used for naming output files).
   * @param goldenImageFilename The path to the golden image file.
   */
  void renderAndCompare(SVGDocument& document, const std::filesystem::path& svgFilename,
                        const char* goldenImageFilename);

  /**
   * @brief Renders the given SVG document and compares it against a golden image using specified
   * parameters.
   *
   * The `mode` selects which backend renders the "actual" image; it defaults to
   * the build's primary backend (TinySkia on CPU, Geode on the geode build) so
   * non-parameterized `TEST_F` callers keep today's behavior.
   *
   * @param document The \ref SVGDocument to render.
   * @param svgFilename The original path of the SVG file (used for naming output files).
   * @param goldenImageFilename The path to the golden image file.
   * @param params The \ref ImageComparisonParams to use for the comparison.
   * @param mode The comparison mode (backend) to render with.
   */
  void renderAndCompare(SVGDocument& document, const std::filesystem::path& svgFilename,
                        const char* goldenImageFilename, const ImageComparisonParams& params,
                        ComparisonMode mode = ActiveRendererBackend() == RendererBackend::Geode
                                                  ? ComparisonMode::GeodeGolden
                                                  : ComparisonMode::TinyGolden);
};

}  // namespace donner::svg
