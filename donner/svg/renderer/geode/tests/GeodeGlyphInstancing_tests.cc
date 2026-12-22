/// @file
/// End-to-end gate for glyph-outline residency and per-occurrence instancing.
///
/// The unit of work these tests are about is the glyph OCCURRENCE: a letter at
/// one position in one run. Text used to pay for every occurrence in full - the
/// outline was fetched from the font backend, transformed into place, banded,
/// and uploaded, once per occurrence per frame. The behaviour under test is
/// that the expensive half of that is now paid once per unique glyph outline
/// and retained, while the occurrence contributes only an instance record.
///
/// The observables are the frame counters (`glyphResidencyUploads`,
/// `glyphResidencyHits`, `glyphResidencyEvictions`, `pathEncodes`,
/// `drawCalls`) plus pixels, because a counter that improves while the text
/// stops rendering is not an improvement.
///
/// Fonts come from the checked-in hermetic set: glyph identity is the cache
/// key, so resolving fonts from the host would make every count here a
/// property of the machine that ran the test.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Vector2.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGTextContentElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/RendererTinySkia.h"
#include "donner/svg/renderer/geode/GeoEncoder.h"
#include "donner/svg/renderer/geode/GeodeCounters.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/GeodeGlyphResidency.h"
#include "donner/svg/renderer/geode/tests/SharedGeodeTestDevice.h"
#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"

namespace donner::svg {
namespace {

using test::CountNonTransparentPixels;
using test::PixelAt;

/// Hermetic test fonts, relative to the runfiles root.
constexpr std::string_view kFontsRunfilesPath = "third_party/resvg-test-suite/fonts";

class GeodeGlyphInstancingTest : public ::testing::Test {
protected:
  /// Process-wide shared device, matching the other GPU-opening geode suites:
  /// device creation dominates the runtime of a short test.
  static std::shared_ptr<geode::GeodeDevice> sharedDevice() {
    return geode::AcquireSharedGeodeTestDevice();
  }

  void SetUp() override {
    ASSERT_TRUE(sharedDevice()) << "No headless GPU device; the glyph residency gate needs one.";
    const std::filesystem::path fontsDir =
        Runfiles::instance().Rlocation(std::string(kFontsRunfilesPath));
    ASSERT_TRUE(std::filesystem::is_directory(fontsDir))
        << "Hermetic test fonts not found at '" << fontsDir
        << "'; without them glyph identity depends on the host's installed fonts.";
  }

  /// Parse `source` and point its generic font families at the hermetic set.
  SVGDocument parse(std::string_view source, int canvasEdge = 200) {
    ParseWarningSink sink = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(source, sink);
    EXPECT_FALSE(parsed.hasError()) << (parsed.hasError() ? parsed.error().reason : "");
    SVGDocument document = std::move(parsed.result());
    TrustDocumentFontFacesForTesting(document);
    RegisterFontsFromDirectoryForTesting(
        document, Runfiles::instance().Rlocation(std::string(kFontsRunfilesPath)));
    document.setCanvasSize(canvasEdge, canvasEdge);
    return document;
  }

  /// One rendered frame plus the counters it cost.
  struct Frame {
    RendererBitmap bitmap;
    geode::GeodeCounters counters;
  };

  Frame render(RendererGeode& renderer, SVGDocument& document) {
    Frame frame;
    renderer.draw(document);
    frame.counters = renderer.lastFrameTimings().counters;
    frame.bitmap = renderer.takeSnapshot();
    return frame;
  }
};

TEST_F(GeodeGlyphInstancingTest, ZoomRefinesGlyphEncodesAndReusesTheScaleBucket) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="2">
        <text id="t" x="0" y="2" fill="black">ee</text>
      </svg>)svg");
  RendererGeode renderer(sharedDevice());
  const Frame first = render(renderer, document);
  ASSERT_THAT(first.counters.glyphResidencyUploads, testing::Eq(1u));
  auto text = document.querySelector("#t");
  ASSERT_THAT(text, testing::Optional(testing::_));
  text->setAttribute("transform", "scale(32)");
  const Frame zoomed = render(renderer, document);
  EXPECT_THAT(zoomed.counters.glyphResidencyUploads, testing::Eq(1u));
  EXPECT_THAT(zoomed.counters.pathEncodes, testing::Eq(1u));
  EXPECT_THAT(CountNonTransparentPixels(zoomed.bitmap), testing::Gt(0u));
  text->setAttribute("transform", "scale(25)");
  const Frame sameBucket = render(renderer, document);
  EXPECT_THAT(sameBucket.counters.glyphResidencyUploads, testing::Eq(0u));
  EXPECT_THAT(sameBucket.counters.pathEncodes, testing::Eq(0u));
  EXPECT_THAT(CountNonTransparentPixels(sameBucket.bitmap), testing::Gt(0u));
}

/// A run repeats a handful of outlines across many occurrences. The first frame
/// pays one upload per DISTINCT outline; every later occurrence, in that frame
/// and in every frame after it, hits the resident entry and re-encodes nothing.
TEST_F(GeodeGlyphInstancingTest, RepeatedGlyphsShareOneResidentOutline) {
  // "eeee" is four occurrences of one outline, so the occurrence count and the
  // distinct-outline count cannot be confused for each other.
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="32">
        <text x="10" y="60" fill="black">eeee</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  const Frame first = render(renderer, document);
  ASSERT_GT(CountNonTransparentPixels(first.bitmap), 0u) << "Text did not render at all.";

  EXPECT_EQ(first.counters.glyphResidencyUploads, 1u)
      << "Four occurrences of one outline must upload exactly one resident glyph.";
  EXPECT_EQ(first.counters.glyphResidencyHits, 3u)
      << "The second and later occurrences must come from the resident entry.";
  EXPECT_EQ(renderer.residentGlyphCountForTesting(document), 1u);

  const Frame second = render(renderer, document);
  EXPECT_EQ(second.counters.glyphResidencyUploads, 0u)
      << "An unchanged frame must not re-derive any glyph outline.";
  EXPECT_EQ(second.counters.glyphResidencyHits, 4u)
      << "Every occurrence of an unchanged frame comes from residency.";
  EXPECT_EQ(second.counters.pathEncodes, 0u) << "An unchanged text frame must re-encode nothing.";
  EXPECT_EQ(CountNonTransparentPixels(second.bitmap), CountNonTransparentPixels(first.bitmap))
      << "The resident second frame must draw the same coverage as the first.";
}

/// Two separate `<text>` elements are distinct source entities that share one
/// glyph outline: residency is keyed on the glyph, not on the element, so the
/// outline is built once for both.
///
/// Their DRAWS do not currently share a batch - each element's fill loop closes
/// its batch before anything else can emit, so batching collapses occurrences
/// within an element and cross-element batching is future work. What this pins
/// is the property batching can get wrong wherever it does apply: instances of
/// one draw must still composite in painter order.
TEST_F(GeodeGlyphInstancingTest, OverlappingTextElementsCompositeInPaintOrder) {
  // Both elements draw the same glyphs at the same place: opaque blue is
  // painted last, so blue must win everywhere the two overlap.
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="96">
        <text x="10" y="120" fill="#ff0000">HH</text>
        <text x="10" y="120" fill="#0000ff">HH</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  const Frame first = render(renderer, document);
  const size_t covered = CountNonTransparentPixels(first.bitmap);
  ASSERT_GT(covered, 0u) << "Text did not render at all.";

  // One outline serves all four occurrences across the two elements.
  EXPECT_EQ(first.counters.glyphResidencyUploads, 1u);
  EXPECT_EQ(renderer.residentGlyphCountForTesting(document), 1u);

  // Find a pixel the glyphs fully cover and check the painter-order winner.
  bool foundOpaque = false;
  for (int y = 0; y < first.bitmap.dimensions.y && !foundOpaque; ++y) {
    for (int x = 0; x < first.bitmap.dimensions.x; ++x) {
      const std::array<uint8_t, 4> pixel = PixelAt(first.bitmap, x, y);
      if (pixel[3] == 255) {
        EXPECT_LT(pixel[0], 16) << "Red shows through at (" << x << ", " << y
                                << "); the later element must win in painter order.";
        EXPECT_GT(pixel[2], 200) << "Blue is missing at (" << x << ", " << y << ").";
        foundOpaque = true;
        break;
      }
    }
  }
  EXPECT_TRUE(foundOpaque) << "No fully covered glyph pixel to check painter order against.";

  const Frame second = render(renderer, document);
  EXPECT_EQ(second.counters.glyphResidencyUploads, 0u);
  EXPECT_EQ(second.counters.pathEncodes, 0u)
      << "Two elements' worth of glyphs must all come from residency on an unchanged frame.";
  EXPECT_EQ(CountNonTransparentPixels(second.bitmap), covered);

  if (RendererGeode::sceneBatchingEnabledForTesting()) {
    EXPECT_LT(second.counters.drawCalls, 4u)
        << "Four glyph occurrences over one resident outline must collapse into fewer draws "
           "than occurrences.";
  }
}

/// Residency is budgeted. Under a budget smaller than the working set the
/// oldest unused entries are dropped, misses that cannot be admitted use
/// frame-scoped geometry, and the text keeps rendering identically throughout.
TEST_F(GeodeGlyphInstancingTest, EvictionUnderPressureKeepsRenderingCorrect) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="24">
        <text x="10" y="60" fill="black">abcdefghij</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  const Frame unbudgeted = render(renderer, document);
  const size_t covered = CountNonTransparentPixels(unbudgeted.bitmap);
  ASSERT_GT(covered, 0u) << "Text did not render at all.";
  ASSERT_GT(renderer.residentGlyphCountForTesting(document), 2u)
      << "This document needs more distinct glyphs than the budget below to create pressure.";
  EXPECT_EQ(unbudgeted.counters.glyphResidencyEvictions, 0u)
      << "The default budget must not evict a ten-glyph document.";

  renderer.setGlyphResidencyBudgetForTesting(/*maxEntries=*/2, /*maxRetainedBytes=*/1u << 30);

  const Frame squeezed = render(renderer, document);
  EXPECT_GT(squeezed.counters.glyphResidencyEvictions, 0u)
      << "A budget below the working set must drop entries.";
  EXPECT_LE(renderer.residentGlyphCountForTesting(document), 2u)
      << "The current frame must not repopulate the cache past its admission limit.";
  EXPECT_EQ(CountNonTransparentPixels(squeezed.bitmap), covered)
      << "Eviction must not change what the frame draws.";

  // Still correct once the budget is lifted again: the entries that survived
  // the squeeze are still usable, not left half-released.
  renderer.setGlyphResidencyBudgetForTesting(/*maxEntries=*/1024, /*maxRetainedBytes=*/1u << 30);
  const Frame restored = render(renderer, document);
  EXPECT_EQ(CountNonTransparentPixels(restored.bitmap), covered);
}

TEST_F(GeodeGlyphInstancingTest, FirstFrameAdmissionHonorsResidencyEntryBudget) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="24">
        <text x="10" y="60" fill="black">abcdefghij</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  constexpr size_t kMaximumEntries = 2u;
  renderer.setGlyphResidencyBudgetForTesting(kMaximumEntries,
                                             /*maxRetainedBytes=*/1u << 30);

  const Frame frame = render(renderer, document);
  ASSERT_GT(CountNonTransparentPixels(frame.bitmap), 0u) << "Text did not render at all.";
  EXPECT_LE(renderer.residentGlyphCountForTesting(document), kMaximumEntries)
      << "A single frame must not retain more glyph entries than the configured admission cap.";
}

TEST_F(GeodeGlyphInstancingTest, MaterializationBudgetRejectsBeforeSecondOutlineDecode) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="48">
        <text x="10" y="80" fill="black">ab</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  renderer.setTextMaterializationBudgetForTesting(
      {.uniqueOutlines = 1u,
       .commands = RendererTextMaterializationBudget::kMaximumCommands,
       .points = RendererTextMaterializationBudget::kMaximumPoints,
       .bytes = RendererTextMaterializationBudget::kMaximumBytes,
       .decodeWork = RendererTextMaterializationBudget::kMaximumDecodeWork},
      /*maximumGlyphOccurrences=*/2u);

  const Frame frame = render(renderer, document);
  const RendererResourceStats stats = renderer.resourceStats();
  EXPECT_TRUE(stats.textMaterializationBudgetSupported);
  EXPECT_EQ(stats.textUniqueOutlines, 1u);
  EXPECT_EQ(stats.textGlyphOccurrences, 2u);
  EXPECT_TRUE(stats.textMaterializationBudgetRejected);
  EXPECT_EQ(frame.counters.glyphResidencyUploads, 1u)
      << "The cap+1 glyph must be rejected before its outline reaches the cache miss builder.";
  EXPECT_EQ(renderer.residentGlyphCountForTesting(document), 1u);
}

TEST_F(GeodeGlyphInstancingTest, MaterializationBudgetIsSharedAcrossOffscreenRenderers) {
  SVGDocument firstDocument = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="48">
        <text x="10" y="80" fill="black">a</text>
      </svg>)svg");
  SVGDocument secondDocument = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="48">
        <text x="10" y="80" fill="black">b</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  renderer.setTextMaterializationBudgetForTesting(
      {.uniqueOutlines = 1u,
       .commands = RendererTextMaterializationBudget::kMaximumCommands,
       .points = RendererTextMaterializationBudget::kMaximumPoints,
       .bytes = RendererTextMaterializationBudget::kMaximumBytes,
       .decodeWork = RendererTextMaterializationBudget::kMaximumDecodeWork},
      /*maximumGlyphOccurrences=*/2u);
  std::unique_ptr<RendererInterface> offscreen = renderer.createOffscreenInstance();
  ASSERT_NE(offscreen, nullptr);

  const Frame first = render(renderer, firstDocument);
  ASSERT_GT(CountNonTransparentPixels(first.bitmap), 0u);
  offscreen->draw(secondDocument);

  const RendererResourceStats stats = renderer.resourceStats();
  EXPECT_EQ(stats.textUniqueOutlines, 1u);
  EXPECT_EQ(stats.textGlyphOccurrences, 2u);
  EXPECT_TRUE(stats.textMaterializationBudgetRejected);
  EXPECT_EQ(renderer.residentGlyphCountForTesting(firstDocument), 1u);
  EXPECT_EQ(renderer.residentGlyphCountForTesting(secondDocument), 0u)
      << "The offscreen cap+1 miss must not decode or populate its document cache.";
}

TEST_F(GeodeGlyphInstancingTest, ResidentGlyphHitsStillRequireGeometrySubmissionAdmission) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="48">
        <text x="10" y="80" fill="black">a</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  const Frame first = render(renderer, document);
  ASSERT_GT(CountNonTransparentPixels(first.bitmap), 0u);
  ASSERT_EQ(renderer.residentGlyphCountForTesting(document), 1u);

  renderer.setGeometryBudgetForTesting(/*maximumDraws=*/0u, /*maximumItems=*/1u << 20,
                                       /*maximumFrameBytes=*/64u << 20,
                                       /*maximumCacheBytes=*/64u << 20,
                                       /*maximumResidentBytes=*/64u << 20);
  const Frame rejected = render(renderer, document);
  EXPECT_EQ(rejected.counters.glyphResidencyHits, 1u)
      << "The second frame must exercise the resident-cache hit path.";
  EXPECT_TRUE(renderer.resourceStats().geometryBudgetRejected);
  EXPECT_EQ(CountNonTransparentPixels(rejected.bitmap), 0u)
      << "A resident hit must not bypass a rejected geometry submission.";
}

TEST_F(GeodeGlyphInstancingTest, SceneBatchChargesEachLogicalGlyphExactlyOnce) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="48">
        <text x="10" y="80" fill="black">eeee</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  renderer.setGeometryBudgetForTesting(/*maximumDraws=*/4u, /*maximumItems=*/1u << 20,
                                       /*maximumFrameBytes=*/64u << 20,
                                       /*maximumCacheBytes=*/64u << 20,
                                       /*maximumResidentBytes=*/64u << 20);
  const Frame exact = render(renderer, document);
  ASSERT_GT(CountNonTransparentPixels(exact.bitmap), 0u);
  EXPECT_EQ(renderer.resourceStats().geometryDraws, 4u);
  EXPECT_FALSE(renderer.resourceStats().geometryBudgetRejected)
      << "The final batch draw must consume the four append-time reservations, not charge again.";

  renderer.setGeometryBudgetForTesting(/*maximumDraws=*/3u, /*maximumItems=*/1u << 20,
                                       /*maximumFrameBytes=*/64u << 20,
                                       /*maximumCacheBytes=*/64u << 20,
                                       /*maximumResidentBytes=*/64u << 20);
  const Frame capPlusOne = render(renderer, document);
  EXPECT_EQ(renderer.resourceStats().geometryDraws, 3u);
  EXPECT_TRUE(renderer.resourceStats().geometryBudgetRejected);
  EXPECT_GT(CountNonTransparentPixels(capPlusOne.bitmap), 0u)
      << "Accepted glyphs must remain drawable when the cap+1 occurrence is rejected.";
}

/// The cache key carries every parameter that changes the outline. A font-size
/// change alters the scale the outline is built at, so it must mint new entries
/// and draw the new size rather than serving the old geometry.
TEST_F(GeodeGlyphInstancingTest, FontSizeChangeInvalidatesResidentGlyphGeometry) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <text id="t" x="10" y="120" font-family="Noto Sans" font-size="24"
              fill="black">HH</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  const Frame small = render(renderer, document);
  const size_t smallCovered = CountNonTransparentPixels(small.bitmap);
  ASSERT_GT(smallCovered, 0u) << "Text did not render at all.";
  ASSERT_EQ(renderer.residentGlyphCountForTesting(document), 1u);

  auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());
  text->setAttribute("font-size", "96");

  const Frame large = render(renderer, document);
  EXPECT_GT(large.counters.glyphResidencyUploads, 0u)
      << "A scale change must build a new outline rather than reuse the old entry.";
  EXPECT_EQ(renderer.residentGlyphCountForTesting(document), 2u)
      << "The two sizes are distinct glyph identities and must not share an entry.";
  EXPECT_GT(CountNonTransparentPixels(large.bitmap), smallCovered * 3u)
      << "The larger font must cover substantially more of the canvas; serving the cached "
         "small outline would keep the coverage the same.";

  // Returning to the original size renders the original geometry again. This
  // deliberately does not assert a cache hit: a style mutation re-resolves the
  // document's fonts, and a re-resolved font is a new identity, so the earlier
  // entry no longer matches. That costs a rebuild on a mutating document and
  // the stale entries age out through the residency budget; what must never
  // happen is the wrong geometry being served, which the coverage check below
  // is what pins.
  text->setAttribute("font-size", "24");
  const Frame backToSmall = render(renderer, document);
  EXPECT_EQ(CountNonTransparentPixels(backToSmall.bitmap), smallCovered)
      << "Returning to the original size must render the original geometry.";
}

/// Per-glyph `rotate` is part of glyph identity, so a rotated run is cached and
/// instanced exactly like an upright one: one angle costs one outline no matter
/// how many occurrences carry it.
TEST_F(GeodeGlyphInstancingTest, WholeRunRotationCostsOneResidentOutlinePerAngle) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="32">
        <text x="20" y="120" fill="black" rotate="30">eeee</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  const Frame first = render(renderer, document);
  ASSERT_GT(CountNonTransparentPixels(first.bitmap), 0u) << "Rotated text did not render at all.";

  EXPECT_EQ(first.counters.glyphResidencyUploads, 1u)
      << "Four occurrences of one glyph at one angle must build one outline.";
  EXPECT_EQ(renderer.residentGlyphCountForTesting(document), 1u);

  const Frame second = render(renderer, document);
  EXPECT_EQ(second.counters.glyphResidencyUploads, 0u);
  EXPECT_EQ(second.counters.pathEncodes, 0u)
      << "An unchanged rotated text frame must re-encode nothing.";
  EXPECT_EQ(CountNonTransparentPixels(second.bitmap), CountNonTransparentPixels(first.bitmap));
}

/// Angle is part of the key, so glyphs that differ ONLY in rotation must not
/// share an outline - serving one angle's geometry for another would draw the
/// glyph tilted the wrong way.
TEST_F(GeodeGlyphInstancingTest, DistinctRotationsTakeDistinctResidentOutlines) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="32">
        <text x="20" y="120" fill="black" rotate="0 45 90">eee</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  const Frame first = render(renderer, document);
  ASSERT_GT(CountNonTransparentPixels(first.bitmap), 0u) << "Rotated text did not render at all.";

  EXPECT_EQ(renderer.residentGlyphCountForTesting(document), 3u)
      << "One glyph at three angles is three glyph identities.";
  EXPECT_EQ(first.counters.glyphResidencyUploads, 3u);
}

/// A document that keeps mutating - the editor's typing and drag loop - must
/// not churn glyph identities when the mutation says nothing about the glyphs.
/// A style recompute re-resolves the text element's font, and the resolved font
/// entity is what `GlyphGeometryKey::fontId` carries, so an unstable entity
/// would silently give every glyph a new key on every keystroke: total misses,
/// every outline refetched and re-uploaded, and the superseded entries left to
/// be evicted. Recoloring changes no glyph geometry, so residency must hold at
/// the run's distinct-outline count with nothing re-derived and nothing
/// evicted.
TEST_F(GeodeGlyphInstancingTest, RepeatedMutationKeepsResidencyBounded) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <text id="t" x="10" y="120" font-family="Noto Sans" font-size="24"
              fill="black">Hello</text>
      </svg>)svg");

  auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  RendererGeode renderer(sharedDevice());
  // "Hello" resolves to four distinct glyph outlines, and a recolor changes
  // none of them, so this is the exact count for every round rather than a
  // ceiling: any other number means identities are being churned.
  constexpr size_t kDistinctGlyphs = 4u;

  uint64_t totalEvictions = 0;
  uint64_t uploadsAfterFirstFrame = 0;
  for (int round = 0; round < 20; ++round) {
    // Alternate the fill so every round is a real style mutation while the
    // glyph geometry stays identical.
    text->setAttribute("fill", (round % 2) == 0 ? "#101010" : "#202020");
    const Frame frame = render(renderer, document);
    ASSERT_GT(CountNonTransparentPixels(frame.bitmap), 0u)
        << "Text stopped rendering at mutation round " << round;
    totalEvictions += frame.counters.glyphResidencyEvictions;
    if (round > 0) {
      uploadsAfterFirstFrame += frame.counters.glyphResidencyUploads;
    }

    EXPECT_EQ(renderer.residentGlyphCountForTesting(document), kDistinctGlyphs)
        << "A recolor changed the resident glyph set at mutation round " << round;
  }

  EXPECT_EQ(uploadsAfterFirstFrame, 0u)
      << "A mutation that changes no glyph geometry re-derived an outline; the glyph key is not "
         "stable across style recomputes.";
  EXPECT_EQ(totalEvictions, 0u)
      << "Nothing was superseded, so nothing should have needed reclaiming.";
}

/// The counterpart to the recolor loop: a mutation that DOES change glyph
/// geometry legitimately produces new identities every round, and the residency
/// has to reclaim the superseded ones rather than growing without limit. This
/// is what keeps the eviction path exercised now that ordinary mutation no
/// longer churns.
TEST_F(GeodeGlyphInstancingTest, GlyphChurnStaysBoundedByEviction) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <text id="t" x="10" y="120" font-family="Noto Sans" font-size="24"
              fill="black">Hello</text>
      </svg>)svg");

  auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  RendererGeode renderer(sharedDevice());
  constexpr size_t kMaxEntries = 16u;
  constexpr size_t kDistinctGlyphsPerFrame = 4u;
  constexpr size_t kCeiling = kMaxEntries + kDistinctGlyphsPerFrame;
  renderer.setGlyphResidencyBudgetForTesting(kMaxEntries, /*maxRetainedBytes=*/1u << 30);

  uint64_t totalEvictions = 0;
  size_t settledCount = 0;
  for (int round = 0; round < 20; ++round) {
    // A new font size every round is a genuinely new outline scale, so each
    // round's glyphs are new identities and the previous round's are dead.
    text->setAttribute("font-size", std::to_string(20 + round));
    const Frame frame = render(renderer, document);
    ASSERT_GT(CountNonTransparentPixels(frame.bitmap), 0u)
        << "Text stopped rendering at mutation round " << round;
    totalEvictions += frame.counters.glyphResidencyEvictions;

    const size_t resident = renderer.residentGlyphCountForTesting(document);
    EXPECT_LE(resident, kCeiling) << "Residency exceeded its budget at mutation round " << round;

    // Once the churn has filled the budget, the count must stop climbing:
    // that, not the absolute number, is what says superseded identities are
    // reclaimed rather than stranded.
    if (round == 9) {
      settledCount = resident;
    } else if (round > 9) {
      EXPECT_LE(resident, settledCount)
          << "Residency grew after settling, at mutation round " << round;
    }
  }

  EXPECT_GT(totalEvictions, 0u)
      << "Glyph churn must be reclaimed by eviction, not accumulated. If this fails while "
         "the ceiling assertion passes, the churn stopped happening and this test is now "
         "measuring nothing.";
}

/// A batched occurrence draws its glyph from resident geometry, so the frame retains only its
/// instance record: nine occurrences fit a frame budget of exactly nine records.
TEST_F(GeodeGlyphInstancingTest, ResidentGlyphOccurrencesChargeTheFrameTheirRecord) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Occurrences draw solo without scene batching and charge their geometry.";
  }
  constexpr std::string_view kNineOccurrences = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="24">
        <text x="10" y="60" fill="black">eeeeeeeee</text>
      </svg>)svg";
  constexpr std::uint64_t kNineRecords = 9u * sizeof(geode::InstanceRecord);
  constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max();
  constexpr std::uint64_t kUnlimitedBytes = std::numeric_limits<std::uint64_t>::max();

  SVGDocument fits = parse(kNineOccurrences);
  RendererGeode renderer(sharedDevice());
  renderer.setGeometryBudgetForTesting(kUnlimited, kUnlimited, kNineRecords, kUnlimitedBytes,
                                       kUnlimitedBytes);
  EXPECT_GT(CountNonTransparentPixels(render(renderer, fits).bitmap), 0u);
  EXPECT_FALSE(renderer.resourceStats().geometryBudgetRejected)
      << "Nine occurrences of one resident outline must cost the frame nine records.";

  SVGDocument overflows = parse(kNineOccurrences);
  RendererGeode tighter(sharedDevice());
  tighter.setGeometryBudgetForTesting(kUnlimited, kUnlimited, kNineRecords - 1u, kUnlimitedBytes,
                                      kUnlimitedBytes);
  (void)render(tighter, overflows);
  EXPECT_TRUE(tighter.resourceStats().geometryBudgetRejected)
      << "One byte less than nine records must not fit nine occurrences.";
}

/// Every occurrence still evaluates its outline on the GPU, so each one keeps counting the
/// outline's items toward the frame's work bound even though its geometry is shared.
TEST_F(GeodeGlyphInstancingTest, ResidentGlyphOccurrencesStillCountTheirItems) {
  constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max();
  constexpr std::uint64_t kUnlimitedBytes = std::numeric_limits<std::uint64_t>::max();
  const auto parseRun = [&](std::string_view glyphs) {
    return parse(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
        font-family="Noto Sans" font-size="24"><text x="10" y="60" fill="black">)svg") +
                 std::string(glyphs) + "</text></svg>");
  };

  SVGDocument one = parseRun("e");
  RendererGeode measure(sharedDevice());
  ASSERT_GT(CountNonTransparentPixels(render(measure, one).bitmap), 0u);
  const std::size_t itemsPerOccurrence = measure.resourceStats().geometryItems;
  ASSERT_GT(itemsPerOccurrence, 0u);

  SVGDocument fits = parseRun("eeeeeeeee");
  RendererGeode renderer(sharedDevice());
  renderer.setGeometryBudgetForTesting(kUnlimited, 9u * itemsPerOccurrence, kUnlimitedBytes,
                                       kUnlimitedBytes, kUnlimitedBytes);
  (void)render(renderer, fits);
  EXPECT_FALSE(renderer.resourceStats().geometryBudgetRejected);

  SVGDocument overflows = parseRun("eeeeeeeee");
  RendererGeode tighter(sharedDevice());
  tighter.setGeometryBudgetForTesting(kUnlimited, 9u * itemsPerOccurrence - 1u, kUnlimitedBytes,
                                      kUnlimitedBytes, kUnlimitedBytes);
  (void)render(tighter, overflows);
  EXPECT_TRUE(tighter.resourceStats().geometryBudgetRejected)
      << "Nine occurrences must be charged nine times their outline's items.";
}

/// Strokes wide enough that every glyph's stroke overlaps its neighbours', so a run's strokes form
/// one connected shape.
std::string TouchingStrokeRun(std::size_t glyphs) {
  return std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
      font-family="Noto Sans" font-size="40"><text x="10" y="120" fill="none" stroke="black"
      stroke-width="8">)svg") +
         std::string(glyphs, 'e') + "</text></svg>";
}

/// The glyphs of \p run, a `TouchingStrokeRun`, drawn as separate `<text>` elements of
/// \p groupSize glyphs each, every one placed where \p run places its first glyph. Each element is
/// stroked as its own shape, so this is an independently authored picture of the run's strokes
/// drawn group by group.
std::string SeparatelyStrokedGroups(SVGDocument& run, std::size_t glyphs, std::size_t groupSize) {
  const std::optional<SVGElement> text = run.querySelector("text");
  EXPECT_TRUE(text.has_value());
  std::string body = R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
      font-family="Noto Sans" font-size="40">)svg";
  for (std::size_t first = 0; first < glyphs; first += groupSize) {
    const Vector2d start =
        ValueOrTestFailure(text->cast<SVGTextContentElement>().getStartPositionOfChar(first));
    body += std::format(
        R"svg(<text x="{}" y="{}" fill="none" stroke="black" stroke-width="8">{}</text>)svg",
        start.x, start.y, std::string(std::min(groupSize, glyphs - first), 'e'));
  }
  return body + "</svg>";
}

/// When the path encoder cannot take a run's joined stroke, the stroke is still drawn and the frame
/// is not rejected, as long as each glyph's own stroke fits.
TEST_F(GeodeGlyphInstancingTest, StrokedRunPastTheEncoderLimitStillDraws) {
  SVGDocument one = parse(TouchingStrokeRun(1));
  RendererGeode measure(sharedDevice());
  ASSERT_GT(CountNonTransparentPixels(render(measure, one).bitmap), 0u);
  const std::size_t itemsPerGlyph = measure.resourceStats().geometryItems;
  ASSERT_GT(itemsPerGlyph, 0u);

  const std::uint64_t drawsPerGlyph = measure.lastFrameTimings().counters.drawCalls;

  SVGDocument run = parse(TouchingStrokeRun(4));
  RendererGeode renderer(sharedDevice());
  // The limit counts encoded geometry items, as `geometryItems` does: each glyph's stroke fits, the
  // four joined do not.
  renderer.setPathEncoderItemLimitForTesting(itemsPerGlyph + itemsPerGlyph / 2);
  const Frame frame = render(renderer, run);
  EXPECT_FALSE(renderer.resourceStats().geometryBudgetRejected);
  EXPECT_THAT(frame.counters.drawCalls, testing::Eq(drawsPerGlyph + 3))
      << "The rejected group is drawn glyph by glyph.";
  SVGDocument glyphByGlyph = parse(SeparatelyStrokedGroups(run, 4, 1));
  RendererGeode referenceRenderer(sharedDevice());
  editor::tests::CompareBitmapToBitmap(frame.bitmap, render(referenceRenderer, glyphByGlyph).bitmap,
                                       "stroked_run_past_encoder_limit",
                                       editor::tests::PixelmatchIdentityParams());
}

/// A joined stroke the encoder refuses whole is drawn glyph by glyph from kept shapes. On an
/// unchanged frame it repeats only the refused encode attempt: the glyph strokes drawn in its
/// place stay resident, as every later shape of the element does.
TEST_F(GeodeGlyphInstancingTest, RefusedJoinedStrokeKeepsTheGlyphStrokesDrawnInItsPlace) {
  SVGDocument one = parse(TouchingStrokeRun(1));
  RendererGeode measure(sharedDevice());
  (void)render(measure, one);
  const std::size_t itemsPerGlyph = measure.resourceStats().geometryItems;
  ASSERT_THAT(itemsPerGlyph, testing::Gt(0u));

  SVGDocument run = parse(TouchingStrokeRun(4));
  RendererGeode renderer(sharedDevice());
  // Each glyph's stroke fits the encoder's item limit; the four joined do not.
  renderer.setPathEncoderItemLimitForTesting(itemsPerGlyph + itemsPerGlyph / 2);
  (void)render(renderer, run);
  ASSERT_THAT(renderer.resourceStats().geometryBudgetRejected, testing::IsFalse());
  EXPECT_THAT(renderer.textShapeResidencyForTesting(run).shapes, testing::Eq(4u))
      << "the four glyph strokes drawn in the refused group's place are kept";

  const Frame steady = render(renderer, run);
  EXPECT_THAT(steady.counters.pathEncodes, testing::Eq(1u))
      << "only the refused joined encode is attempted again";
  EXPECT_THAT(steady.counters.bufferWrites, testing::Eq(0u));
  EXPECT_THAT(steady.counters.bindgroupCreates, testing::Eq(0u));
  SVGDocument glyphByGlyph = parse(SeparatelyStrokedGroups(run, 4, 1));
  RendererGeode reference(sharedDevice());
  editor::tests::CompareBitmapToBitmap(steady.bitmap, render(reference, glyphByGlyph).bitmap,
                                       "refused_joined_stroke_steady",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Touching strokes are joined into shapes of at most the group point limit, so a long, heavily
/// stroked line is drawn as several shapes rather than one.
TEST_F(GeodeGlyphInstancingTest, TouchingStrokesJoinUpToTheGroupPointLimit) {
  SVGDocument one = parse(TouchingStrokeRun(1));
  RendererGeode measure(sharedDevice());
  const Frame single = render(measure, one);
  const std::uint64_t pointsPerGlyph = single.counters.strokeOutlinePoints;
  ASSERT_GT(pointsPerGlyph, 0u);

  SVGDocument joined = parse(TouchingStrokeRun(4));
  RendererGeode unsplit(sharedDevice());
  const Frame whole = render(unsplit, joined);
  EXPECT_THAT(whole.counters.drawCalls, testing::Eq(single.counters.drawCalls))
      << "Four touching strokes are one shape.";

  SVGDocument split = parse(TouchingStrokeRun(4));
  RendererGeode renderer(sharedDevice());
  // Two glyphs' outlines fit in a group, three do not.
  renderer.setTextStrokeGroupPointLimitForTesting(2 * pointsPerGlyph + 1);
  const Frame pairs = render(renderer, split);
  EXPECT_FALSE(renderer.resourceStats().geometryBudgetRejected);
  EXPECT_THAT(pairs.counters.drawCalls, testing::Eq(single.counters.drawCalls + 1))
      << "Four touching strokes in groups of two are two shapes.";
  SVGDocument twoByTwo = parse(SeparatelyStrokedGroups(split, 4, 2));
  RendererGeode referenceRenderer(sharedDevice());
  editor::tests::CompareBitmapToBitmap(pairs.bitmap, render(referenceRenderer, twoByTwo).bitmap,
                                       "touching_strokes_in_pairs",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Strokes that do not touch stay separate shapes, so a long line of ordinary stroked text is not
/// joined into one wide shape.
TEST_F(GeodeGlyphInstancingTest, SeparateStrokesStaySeparateShapes) {
  const auto parseRun = [&](std::size_t glyphs) {
    return parse(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
        font-family="Noto Sans" font-size="20" letter-spacing="8"><text x="4" y="120" fill="none"
        stroke="black" stroke-width="1">)svg") +
                 std::string(glyphs, 'e') + "</text></svg>");
  };
  SVGDocument one = parseRun(1);
  RendererGeode measure(sharedDevice());
  const Frame single = render(measure, one);

  SVGDocument run = parseRun(8);
  RendererGeode renderer(sharedDevice());
  const Frame frame = render(renderer, run);
  EXPECT_THAT(frame.counters.drawCalls, testing::Eq(single.counters.drawCalls + 7))
      << "Eight strokes that do not touch are eight shapes.";
}

/// Grouping a chunk's strokes tests only bounds that overlap along the chunk's longer axis, so a
/// long run costs a near-linear number of tests in vertical writing as in horizontal.
TEST_F(GeodeGlyphInstancingTest, StrokeGroupingStaysLinearInEitherWritingMode) {
  constexpr std::size_t kGlyphs = 200;
  for (const std::string_view writingMode : {"horizontal-tb", "vertical-rl"}) {
    SCOPED_TRACE(writingMode);
    SVGDocument document = parse(
        std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
            font-family="Noto Sans" font-size="4" letter-spacing="2"><text x="100" y="2"
            writing-mode=")svg") +
        std::string(writingMode) + R"svg(" fill="none" stroke="black" stroke-width="0.25">)svg" +
        std::string(kGlyphs, 'e') + "</text></svg>");
    RendererGeode renderer(sharedDevice());
    const Frame frame = render(renderer, document);
    EXPECT_THAT(frame.counters.strokeOutlineFlattens, testing::Eq(kGlyphs));
    EXPECT_THAT(frame.counters.textStrokeBoundsTests, testing::Le(2 * kGlyphs));
  }
}

/// Each glyph stroke of a run whose glyphs overlap is tested against at least its predecessor, so
/// the bounds-test counter sees every overlap the sweep visits.
TEST_F(GeodeGlyphInstancingTest, OverlappingGlyphStrokesAreEachTestedForContact) {
  constexpr std::size_t kGlyphs = 20;
  SVGDocument document =
      parse(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
          font-family="Noto Sans" font-size="16" letter-spacing="-4"><text x="10" y="100"
          fill="none" stroke="black" stroke-width="1">)svg") +
            std::string(kGlyphs, 'e') + "</text></svg>");
  RendererGeode renderer(sharedDevice());
  const Frame frame = render(renderer, document);
  EXPECT_THAT(frame.counters.strokeOutlineFlattens, testing::Eq(kGlyphs));
  EXPECT_THAT(frame.counters.textStrokeBoundsTests,
              testing::AllOf(testing::Ge(kGlyphs - 1), testing::Le(2 * kGlyphs)));
}

/// Grouping the strokes of a run whose glyphs all overlap, here every "e" drawn at the same place
/// because letter-spacing cancels its 0.564 em advance, costs a linear number of bounds tests,
/// not one for every pair of glyphs.
TEST_F(GeodeGlyphInstancingTest, CoincidentGlyphStrokesGroupInLinearBoundsTests) {
  // 200 coincident strokes separate linear grouping (<= 2N = 400 tests) from pairwise O(N^2)
  // testing (N*(N-1)/2 = 19,900 tests) by ~50x without spending tens of seconds rasterizing
  // thousands of stacked strokes on software Vulkan or under ASan.
  constexpr std::size_t kGlyphs = 200;
  SVGDocument document =
      parse(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
          font-family="Noto Sans" font-size="10" letter-spacing="-5.64"><text x="100" y="100"
          fill="none" stroke="black" stroke-width="0.5">)svg") +
            std::string(kGlyphs, 'e') + "</text></svg>");
  RendererGeode renderer(sharedDevice());
  const Frame frame = render(renderer, document);
  EXPECT_THAT(frame.counters.strokeOutlineFlattens, testing::Eq(kGlyphs));
  EXPECT_THAT(frame.counters.textStrokeBoundsTests,
              testing::AllOf(testing::Ge(kGlyphs - 1), testing::Le(2 * kGlyphs)));
}

/// Expanded glyph strokes are charged to the frame geometry budget as each is produced, so a long
/// run with a fine dash array is rejected after a bounded amount of expansion instead of expanding
/// every glyph first.
TEST_F(GeodeGlyphInstancingTest, DashedTextStrokeExpansionIsChargedAsItIsProduced) {
  constexpr std::size_t kGlyphs = 400;
  SVGDocument document =
      parse(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
          font-family="Noto Sans" font-size="16"><text x="10" y="100" fill="none" stroke="black"
          stroke-width="0.5" stroke-dasharray="0.05 0.05">)svg") +
            std::string(kGlyphs, 'e') + "</text></svg>");
  RendererGeode renderer(sharedDevice());
  constexpr std::uint64_t kFrameBytes = std::uint64_t{1} << 20;
  renderer.setGeometryBudgetForTesting(
      std::numeric_limits<std::size_t>::max(), std::numeric_limits<std::size_t>::max(), kFrameBytes,
      std::numeric_limits<std::uint64_t>::max(), std::numeric_limits<std::uint64_t>::max());
  const Frame frame = render(renderer, document);
  EXPECT_TRUE(renderer.resourceStats().geometryBudgetRejected);
  EXPECT_THAT(frame.counters.strokeOutlineFlattens, testing::Lt(kGlyphs))
      << "Expansion stops once the expanded strokes exhaust the frame budget.";
  EXPECT_THAT(frame.counters.strokeOutlinePoints * sizeof(Vector2d), testing::Lt(4 * kFrameBytes))
      << "Expanded stroke points stay within a few times the frame budget.";
}

/// A stroke whose bounds touch only the union of a group's bounds, not any one member's, joins
/// the group's shape. Its ink is more than two device pixels from every member's, so no pixel has
/// coverage from both, and the joined shape paints exactly what drawing it on its own paints, even
/// with a translucent stroke.
TEST_F(GeodeGlyphInstancingTest, StrokeJoinedThroughGroupBoundsPaintsAsItsOwnShape) {
  // Periods at font-size 100 (ink 72..196 x -14..121 font units, advance 26.8). The first two
  // touch diagonally. The third sits above the second and right of the first, inside the pair's
  // bounds but more than a device pixel from either; the fourth, far to the right, makes the run
  // wider than it is tall, so the sweep runs along x and reaches the third while the pair's group
  // is open. Pen positions only increase, so anchoring does not move the chunk.
  constexpr std::string_view kHead =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" font-family="Noto Sans"
          font-size="100" fill="none" stroke="black" stroke-width="2" stroke-opacity="0.5">)svg";
  SVGDocument joined =
      parse(std::string(kHead) +
            R"svg(<text x="20" y="100" dx="0 -16.8 -18.8 85.2" dy="0 12 -19 7">....</text>
            </svg>)svg");
  SVGDocument separate = parse(std::string(kHead) +
                               R"svg(<text x="20" y="100" dx="0 -16.8 93.2" dy="0 12 -12">...</text>
            <text x="38" y="93">.</text></svg>)svg");
  RendererGeode renderer(sharedDevice());
  const Frame joinedFrame = render(renderer, joined);
  const Frame separateFrame = render(renderer, separate);
  EXPECT_THAT(joinedFrame.counters.drawCalls, testing::Eq(separateFrame.counters.drawCalls - 1))
      << "The third period joins the pair's shape instead of being drawn on its own.";
  EXPECT_THAT(joinedFrame.counters.strokeOutlineFlattens, testing::Eq(4u));
  editor::tests::CompareBitmapToBitmap(joinedFrame.bitmap, separateFrame.bitmap,
                                       "stroke_joined_through_group_bounds",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Lowering the glyph cap shrinks a document's resident outlines on the next frame, even when the
/// lower cap rejects all of that frame's text before any glyph is looked up.
TEST_F(GeodeGlyphInstancingTest, LoweredGlyphCapShrinksTheCacheEvenWhenItRejectsTheText) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="24">
        <text x="10" y="60" fill="black">abcdefghij</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  ASSERT_GT(CountNonTransparentPixels(render(renderer, document).bitmap), 0u);
  ASSERT_EQ(renderer.residentGlyphCountForTesting(document), 10u);

  renderer.setMaximumGlyphs(2);
  (void)render(renderer, document);
  EXPECT_TRUE(renderer.resourceStats().textMaterializationBudgetRejected);
  EXPECT_LE(renderer.residentGlyphCountForTesting(document), 2u);
}

/// A glyph with no outline still costs an entry. Distinct outline-less keys, here non-breaking
/// spaces at distinct rotations, must be bounded by the frame's byte budget rather than only by
/// the glyph count.
TEST_F(GeodeGlyphInstancingTest, OutlineLessGlyphMissesAreChargedTheirEntry) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200"
           font-family="Noto Sans" font-size="24">
        <text x="10" y="60" rotate="1 2 3 4 5 6">&#160;&#160;&#160;&#160;&#160;&#160;</text>
      </svg>)svg");

  RendererGeode renderer(sharedDevice());
  constexpr uint64_t kThreeEntries = 3u * geode::GeodeGlyphCache::kEntryOverheadBytes;
  renderer.setTextMaterializationBudgetForTesting(
      {.uniqueOutlines = RendererTextMaterializationBudget::kDefaultMaximumGlyphs,
       .commands = RendererTextMaterializationBudget::kMaximumCommands,
       .points = RendererTextMaterializationBudget::kMaximumPoints,
       .bytes = kThreeEntries,
       .decodeWork = RendererTextMaterializationBudget::kMaximumDecodeWork},
      RendererTextMaterializationBudget::kDefaultMaximumGlyphs);

  (void)render(renderer, document);
  const RendererResourceStats stats = renderer.resourceStats();
  EXPECT_EQ(stats.textGlyphOccurrences, 6u);
  EXPECT_EQ(stats.textMaterializationBytes, kThreeEntries);
  EXPECT_TRUE(stats.textMaterializationBudgetRejected);
  EXPECT_EQ(renderer.residentGlyphCountForTesting(document), 3u);
}

/// The public glyph cap also caps resident outlines: churn that mints four new outlines per frame
/// settles at the cap instead of growing, and every frame still draws.
TEST_F(GeodeGlyphInstancingTest, ResidentGlyphsStayWithinTheConfiguredGlyphCap) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <text id="t" x="10" y="120" font-family="Noto Sans" font-size="24"
              fill="black">Hello</text>
      </svg>)svg");
  auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  RendererGeode renderer(sharedDevice());
  constexpr size_t kMaximumGlyphs = 8u;
  renderer.setMaximumGlyphs(kMaximumGlyphs);

  uint64_t totalEvictions = 0;
  for (int round = 0; round < 6; ++round) {
    text->setAttribute("font-size", std::to_string(20 + round));
    const Frame frame = render(renderer, document);
    ASSERT_GT(CountNonTransparentPixels(frame.bitmap), 0u)
        << "Text stopped rendering at mutation round " << round;
    totalEvictions += frame.counters.glyphResidencyEvictions;
    EXPECT_LE(renderer.residentGlyphCountForTesting(document), kMaximumGlyphs)
        << "Residency exceeded the glyph cap at mutation round " << round;
  }
  EXPECT_GT(totalEvictions, 0u) << "Six rounds of four new outlines must overflow a cap of eight.";
}

/// The narrowest statement of the same invariant, on the mutation an editor
/// drag actually performs: moving a `<text>` element changes where its glyphs
/// land, never which outlines they are. Every frame after the first must serve
/// all of them from residency, re-encoding and re-uploading nothing.
TEST_F(GeodeGlyphInstancingTest, RepositioningTextReusesEveryResidentGlyph) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <text id="t" x="10" y="120" font-family="Noto Sans" font-size="24"
              fill="black">Hello</text>
      </svg>)svg");

  auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  RendererGeode renderer(sharedDevice());
  const Frame first = render(renderer, document);
  ASSERT_GT(CountNonTransparentPixels(first.bitmap), 0u) << "Text did not render at all.";
  const size_t residentAfterFirst = renderer.residentGlyphCountForTesting(document);
  ASSERT_GT(residentAfterFirst, 0u) << "No glyphs became resident; the loop below proves nothing.";

  for (int round = 0; round < 16; ++round) {
    text->setAttribute("x", std::to_string(10 + round));
    const Frame frame = render(renderer, document);
    ASSERT_GT(CountNonTransparentPixels(frame.bitmap), 0u)
        << "Text stopped rendering at drag step " << round;

    EXPECT_EQ(frame.counters.glyphResidencyUploads, 0u)
        << "A move re-derived a glyph outline at drag step " << round;
    EXPECT_EQ(frame.counters.pathEncodes, 0u)
        << "A move re-encoded glyph geometry at drag step " << round;
    EXPECT_EQ(frame.counters.glyphResidencyEvictions, 0u)
        << "A move superseded a glyph identity at drag step " << round;
    EXPECT_EQ(renderer.residentGlyphCountForTesting(document), residentAfterFirst)
        << "Residency changed size on a move at drag step " << round;
  }
}

/// Reuse must not go so far that a genuinely different font keeps the old
/// glyphs. Switching `font-family` selects different outlines for the same
/// characters, so those are new identities that have to be built and drawn.
TEST_F(GeodeGlyphInstancingTest, FontFamilyChangeTakesNewGlyphIdentities) {
  SVGDocument document = parse(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <text id="t" x="10" y="120" font-family="Noto Sans" font-size="48"
              fill="black">Hello</text>
      </svg>)svg");

  auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  RendererGeode renderer(sharedDevice());
  const Frame sans = render(renderer, document);
  const size_t sansPixels = CountNonTransparentPixels(sans.bitmap);
  ASSERT_GT(sansPixels, 0u) << "Text did not render at all.";
  const size_t sansResident = renderer.residentGlyphCountForTesting(document);
  ASSERT_GT(sansResident, 0u);

  text->setAttribute("font-family", "Noto Serif");
  const Frame serif = render(renderer, document);
  EXPECT_GT(CountNonTransparentPixels(serif.bitmap), 0u)
      << "Text stopped rendering after the swap.";
  EXPECT_GT(serif.counters.glyphResidencyUploads, 0u)
      << "A different font must build its own outlines rather than reusing the previous font's.";
  EXPECT_GT(renderer.residentGlyphCountForTesting(document), sansResident)
      << "The serif glyphs are additional identities, not the sans ones renamed.";
  EXPECT_NE(CountNonTransparentPixels(serif.bitmap), sansPixels)
      << "The serif face drew exactly the sans coverage; the font swap did not reach the glyphs.";
}

/// A linear gradient of \p stops evenly spaced stops with id `g`, in user space across the
/// canvas.
std::string GradientDefs(int stops) {
  std::string defs =
      R"svg(<defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" x2="200">)svg";
  for (int i = 0; i < stops; ++i) {
    defs += std::format(R"svg(<stop offset="{}" stop-color="#{:02x}{:02x}{:02x}"/>)svg",
                        i / (stops - 1.0), (i * 67 + 13) % 256, (i * 151 + 101) % 256,
                        (i * 29 + 200) % 256);
  }
  return defs + "</linearGradient></defs>";
}

/// Gradient-painted text charges the frame's stop budget as the CPU renderer does: once for the
/// text element's own fill and stroke, then once for each run's fill and stroke, however many
/// glyphs the run has. Each of those paints converts its stops once, so the frame converts what
/// it charges, and every glyph draws from its run's paints. Two runs of three and two glyphs carry
/// one 20-stop gradient in fill and stroke, so tiny-skia charges 120 stops; unbounded, and under
/// caps that refuse the second run's stroke, the first run's stroke, and the element's stroke,
/// Geode's charged stops and verdict equal tiny-skia's.
TEST_F(GeodeGlyphInstancingTest, GradientTextChargesItsStopsOncePerRunLikeTinySkia) {
  const std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">)svg" + GradientDefs(20) +
      R"svg(<text x="10" y="120" font-family="Noto Sans" font-size="48" fill="url(#g)")svg"
      R"svg( stroke="url(#g)" stroke-width="2">Abc<tspan>de</tspan></text></svg>)svg";
  for (const std::size_t limit : {RendererDrawBudget::kMaximumGradientStops, std::size_t{119},
                                  std::size_t{70}, std::size_t{30}}) {
    SCOPED_TRACE(limit);
    SVGDocument document = parse(source);
    SVGDocument referenceDocument = parse(source);
    RendererTinySkia reference;
    reference.setGradientStopBudgetForTesting(limit);
    reference.draw(referenceDocument);
    RendererGeode renderer(sharedDevice());
    renderer.setGradientStopBudgetForTesting(limit);
    const Frame frame = render(renderer, document);
    const RendererResourceStats stats = renderer.resourceStats();
    const RendererResourceStats referenceStats = reference.resourceStats();
    const bool unbounded = limit == RendererDrawBudget::kMaximumGradientStops;
    if (unbounded) {
      ASSERT_EQ(referenceStats.gradientStops, 120u) << "Premise: tiny-skia charges six times";
      EXPECT_GT(CountNonTransparentPixels(frame.bitmap), 0u) << "The text must render";
      EXPECT_EQ(frame.counters.gradientStopConversions, 6u * 20u)
          << "One conversion for each charge, none per glyph";
      // Stop ramp lookups are bounded by the charge, not by the glyphs drawn.
      const std::uint64_t chargedBytes =
          stats.gradientStops * sizeof(geode::LinearGradientParams::Stop);
      EXPECT_LE(frame.counters.gradientStopBytesHashed, chargedBytes);
      EXPECT_LE(frame.counters.gradientStopBytesCompared, 6u * chargedBytes);
    }
    EXPECT_EQ(referenceStats.drawBudgetRejected, !unbounded);
    EXPECT_EQ(stats.drawBudgetRejected, referenceStats.drawBudgetRejected);
    EXPECT_EQ(stats.gradientStops, referenceStats.gradientStops);
    EXPECT_LE(frame.counters.gradientStopConversions, stats.gradientStops);
  }
}

/// A run that paints with the text element's own gradient draws from the element's resolution,
/// charged once per text draw, and a span's own gradient is charged whether or not its run has
/// glyphs to paint, as on the CPU renderer. Each case renders unbounded and under a cap equal to
/// tiny-skia's charge, which admits the whole frame on both: one more charge on Geode would
/// refuse it. The `fill="none"` span takes the element's fill today; once such a span paints
/// nothing, the charges stay those of tiny-skia, which then charges nothing for it either.
TEST_F(GeodeGlyphInstancingTest, TextRunsChargeTheElementPaintOnceLikeTinySkia) {
  struct ChargeCase {
    std::string_view label;
    std::string_view text;
    std::uint64_t cpuStops;
  };
  const std::array<ChargeCase, 3> cases = {{
      // Element fill, then the first span's fill; the unfilled span charges nothing more.
      {"fill_none_span",
       R"svg(<text x="10" y="120" font-family="Noto Sans" font-size="48" fill="url(#g)">)svg"
       R"svg(Ab<tspan fill="none">cd</tspan></text>)svg",
       2u * 20u},
      // Element fill and stroke, both spans' fills, and the first span's stroke only.
      {"stroke_none_span",
       R"svg(<text x="10" y="120" font-family="Noto Sans" font-size="48" fill="url(#g)")svg"
       R"svg( stroke="url(#g)" stroke-width="2">Ab<tspan stroke="none">cd</tspan></text>)svg",
       5u * 20u},
      // No font has a glyph for these private-use characters, and missing glyphs add nothing to
      // the text bounds, so they are empty: the element's fill and the span's fill are still
      // charged, in user space, though nothing is drawn.
      {"empty_bounds",
       R"svg(<text x="10" y="120" font-family="Noto Sans" font-size="48" fill="url(#g)">)svg"
       R"svg(&#xE000;&#xE001;</text>)svg",
       2u * 20u},
  }};
  for (const ChargeCase& chargeCase : cases) {
    SCOPED_TRACE(chargeCase.label);
    const std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">)svg" +
        GradientDefs(20) + std::string(chargeCase.text) + "</svg>";
    for (const std::size_t limit : {RendererDrawBudget::kMaximumGradientStops,
                                    static_cast<std::size_t>(chargeCase.cpuStops)}) {
      SCOPED_TRACE(limit);
      SVGDocument document = parse(source);
      SVGDocument referenceDocument = parse(source);
      RendererTinySkia reference;
      reference.setGradientStopBudgetForTesting(limit);
      reference.draw(referenceDocument);
      RendererGeode renderer(sharedDevice());
      renderer.setGradientStopBudgetForTesting(limit);
      const Frame frame = render(renderer, document);
      const RendererResourceStats stats = renderer.resourceStats();
      const RendererResourceStats referenceStats = reference.resourceStats();
      ASSERT_EQ(referenceStats.gradientStops, chargeCase.cpuStops) << "Premise: tiny-skia's charge";
      ASSERT_FALSE(referenceStats.drawBudgetRejected)
          << "Premise: the cap admits tiny-skia's frame";
      EXPECT_EQ(stats.drawBudgetRejected, referenceStats.drawBudgetRejected);
      EXPECT_EQ(stats.gradientStops, referenceStats.gradientStops);
      EXPECT_LE(frame.counters.gradientStopConversions, stats.gradientStops);
    }
  }
}

/// A gradient-stop refusal keeps the text drawn before it and drops every draw after it: solid
/// text and a rect, then a rect with a 20-stop gradient under a cap of 19, then another rect. The
/// frame must equal the unbounded rendering of the text and the first rect alone, and the charged
/// stops and verdict must equal tiny-skia's.
TEST_F(GeodeGlyphInstancingTest, TextBeforeAGradientStopRefusalIsKept) {
  const std::string before =
      R"svg(<text x="10" y="120" font-family="Noto Sans" font-size="48" fill="#d02020">Ab</text>)svg"
      R"svg(<rect y="150" width="60" height="40" fill="#2020d0"/>)svg";
  const auto document = [&](std::string_view body) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">)svg" +
           GradientDefs(20) + before + std::string(body) + "</svg>";
  };
  const std::string source =
      document(R"svg(<rect x="100" width="40" height="200" fill="url(#g)"/>)svg"
               R"svg(<rect x="150" width="40" height="200" fill="#208020"/>)svg");
  SVGDocument capped = parse(source);
  SVGDocument referenceDocument = parse(source);
  SVGDocument prefix = parse(document(""));
  RendererTinySkia reference;
  reference.setGradientStopBudgetForTesting(19u);
  reference.draw(referenceDocument);
  RendererGeode renderer(sharedDevice());
  renderer.setGradientStopBudgetForTesting(19u);
  const Frame frame = render(renderer, capped);
  EXPECT_TRUE(reference.resourceStats().drawBudgetRejected);
  EXPECT_EQ(renderer.resourceStats().drawBudgetRejected,
            reference.resourceStats().drawBudgetRejected);
  EXPECT_EQ(renderer.resourceStats().gradientStops, reference.resourceStats().gradientStops);
  RendererGeode unbounded(sharedDevice());
  const Frame expected = render(unbounded, prefix);
  ASSERT_GT(CountNonTransparentPixels(expected.bitmap), 0u);
  editor::tests::CompareBitmapToBitmap(frame.bitmap, expected.bitmap, "text_before_stop_refusal",
                                       editor::tests::PixelmatchIdentityParams());
}

/// The glyphs of a gradient text run draw from one stop ramp lookup: the run's 200-stop gradient
/// is hashed once, and compared with no ramp, however many glyphs the run has.
TEST_F(GeodeGlyphInstancingTest, GradientTextRunLooksUpItsStopRampOnce) {
  constexpr std::uint64_t kStopBytes = 200u * sizeof(geode::LinearGradientParams::Stop);
  for (const std::size_t glyphs : {std::size_t{8}, std::size_t{64}}) {
    SCOPED_TRACE(glyphs);
    SVGDocument document =
        parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">)svg" +
              GradientDefs(200) +
              R"svg(<text x="4" y="120" font-family="Noto Sans" font-size="4" fill="url(#g)">)svg" +
              std::string(glyphs, 'A') + "</text></svg>");
    RendererGeode renderer(sharedDevice());
    const Frame frame = render(renderer, document);
    ASSERT_GT(CountNonTransparentPixels(frame.bitmap), 0u) << "The text must render";
    EXPECT_EQ(frame.counters.gradientStopBytesHashed, kStopBytes);
    EXPECT_EQ(frame.counters.gradientStopBytesCompared, 0u);
  }
}

/// Once the frame's geometry budget has refused a draw, gradient text after it is neither charged
/// nor converted: the frame draws nothing more.
TEST_F(GeodeGlyphInstancingTest, GradientTextAfterAGeometryRefusalConvertsNothing) {
  SVGDocument document = parse(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">)svg" + GradientDefs(20) +
      R"svg(<rect width="40" height="40" fill="red"/><rect x="50" width="40" height="40" fill="blue"/>)svg"
      R"svg(<text x="10" y="120" font-family="Noto Sans" font-size="48" fill="url(#g)")svg"
      R"svg( stroke="url(#g)" stroke-width="2">Abc</text></svg>)svg");
  RendererGeode renderer(sharedDevice());
  renderer.setGeometryBudgetForTesting(/*maximumDraws=*/1u, /*maximumItems=*/1u << 20,
                                       /*maximumFrameBytes=*/64u << 20,
                                       /*maximumCacheBytes=*/64u << 20,
                                       /*maximumResidentBytes=*/64u << 20);
  const Frame frame = render(renderer, document);
  EXPECT_TRUE(renderer.resourceStats().geometryBudgetRejected) << "Premise: the second rect";
  EXPECT_EQ(renderer.resourceStats().gradientStops, 0u);
  EXPECT_EQ(frame.counters.gradientStopConversions, 0u);
}

/// Text painted by every kind of paint the glyph cache's solid fills do not cover: pattern and
/// gradient glyph fills, pattern, gradient and solid glyph strokes, decoration lines filled with a
/// solid, a pattern and a gradient and stroked with a gradient, and a solid fill along a text path.
/// Each pattern paints one element: a pattern several elements paint renders its tile once per
/// element, and the repeated draws of its content are a separate cost.
constexpr std::string_view kPaintedTextSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
     viewBox="0 0 200 200" font-family="Noto Sans">
  <defs>
    <pattern id="p1" patternUnits="userSpaceOnUse" width="6" height="6">
      <rect width="3" height="3" fill="#2050c0"/>
    </pattern>
    <pattern id="p2" patternUnits="userSpaceOnUse" width="6" height="6">
      <rect x="3" y="3" width="3" height="3" fill="#c05020"/>
    </pattern>
    <pattern id="p3" patternUnits="userSpaceOnUse" width="6" height="6">
      <rect width="6" height="3" fill="#20a080"/>
    </pattern>
    <linearGradient id="g">
      <stop offset="0" stop-color="#c02050"/>
      <stop offset="1" stop-color="#20a050"/>
    </linearGradient>
    <path id="arc" d="M 10 190 Q 100 150 190 190"/>
  </defs>
  <text x="8" y="32" font-size="30" fill="url(#p1)">Pat<tspan fill="url(#g)">Gr</tspan></text>
  <text x="8" y="70" font-size="30" fill="none" stroke="url(#p2)" stroke-width="2"
    >St<tspan stroke="url(#g)">Gr</tspan><tspan stroke="#208040">So</tspan></text>
  <text x="8" y="108" font-size="30" fill="url(#p3)"
        text-decoration="underline line-through">Dec</text>
  <text x="120" y="108" font-size="30" fill="#303030" text-decoration="overline">Ov</text>
  <text x="8" y="146" font-size="30" fill="url(#g)" stroke="url(#g)" stroke-width="1"
        text-decoration="underline">Gd</text>
  <text font-size="18" fill="#404040"><textPath xlink:href="#arc">Along the arc</textPath></text>
</svg>)svg";

/// Painted text keeps the encodes and residence of the shapes it paints outside the glyph cache, so
/// an unchanged frame encodes, uploads, creates and binds nothing for them, and draws what a fresh
/// renderer draws.
TEST_F(GeodeGlyphInstancingTest, PaintedTextUnchangedFrameEncodesWritesAndCreatesNothing) {
  SVGDocument document = parse(kPaintedTextSvg);
  RendererGeode renderer(sharedDevice());
  const Frame first = render(renderer, document);
  ASSERT_THAT(CountNonTransparentPixels(first.bitmap), testing::Gt(0u))
      << "Premise: the text must paint";
  ASSERT_THAT(first.counters.pathEncodes, testing::Gt(20u))
      << "Premise: the painted glyphs, strokes and decoration lines all encode on the first frame";
  const RendererGeode::TextShapeResidency kept = renderer.textShapeResidencyForTesting(document);
  std::fprintf(
      stderr, "[painted-text] shapes=%zu chargedBytes=%" PRIu64 " shapeOverheadBytes=%" PRIu64 "\n",
      kept.shapes, kept.chargedBytes, geode::GeodeTextShapeCache::kShapeOverheadBytes);
  EXPECT_THAT(kept.shapes, testing::Ge(20u)) << "the painted shapes are kept";
  EXPECT_THAT(kept.chargedBytes,
              testing::Ge(kept.shapes * geode::GeodeTextShapeCache::kShapeOverheadBytes))
      << "every kept shape charges at least its fixed size to the document";

  for (int frameNumber = 2; frameNumber <= 3; ++frameNumber) {
    SCOPED_TRACE(testing::Message() << "unchanged frame " << frameNumber);
    const Frame frame = render(renderer, document);
    const geode::GeodeCounters& c = frame.counters;
    std::fprintf(stderr,
                 "[painted-text] frame %d pathEncodes=%" PRIu64 " textureCreates=%" PRIu64
                 " bufferWrites=%" PRIu64 " bindgroupCreates=%" PRIu64 " drawCalls=%" PRIu64
                 " strokeOutlineFlattens=%" PRIu64 "\n",
                 frameNumber, c.pathEncodes, c.textureCreates, c.bufferWrites, c.bindgroupCreates,
                 c.drawCalls, c.strokeOutlineFlattens);
    EXPECT_THAT(c.drawCalls, testing::Ge(20u)) << "Premise: every painted shape still draws";
    EXPECT_EQ(c.pathEncodes, 0u) << "A painted text shape re-encoded on an unchanged frame";
    EXPECT_EQ(c.textureCreates, 0u);
    EXPECT_EQ(c.bufferWrites, 0u)
        << "A painted text shape re-uploaded its geometry or rewrote its uniform";
    EXPECT_EQ(c.bindgroupCreates, 0u) << "A painted text shape built a bind group";
    if (frameNumber == 3) {
      SVGDocument fresh = parse(kPaintedTextSvg);
      RendererGeode reference(sharedDevice());
      editor::tests::CompareBitmapToBitmap(frame.bitmap, render(reference, fresh).bitmap,
                                           "painted_text_steady",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

}  // namespace
}  // namespace donner::svg
