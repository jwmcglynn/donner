/// @file
/// Unit tests for the glyph-identity cache's key semantics and eviction
/// policy. No GPU device is created: every entry here carries an empty
/// resident slot, which is exactly the part of the cache that is pure
/// bookkeeping.

#include "donner/svg/renderer/geode/GeodeGlyphResidency.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <optional>

#include "donner/base/Path.h"

namespace donner::geode {

namespace {

GlyphGeometryKey MakeKey(uint32_t glyphIndex, float outlineScale = 0.25f) {
  GlyphGeometryKey key;
  key.fontId = 7u;
  key.glyphIndex = glyphIndex;
  key.outlineScale = outlineScale;
  return key;
}

/// An encode whose accounted size is `curveCount * sizeof(Curve)`, so a test
/// can hand the budget a known number of bytes without going through the
/// encoder.
EncodedPath MakeEncodeWithCurves(size_t curveCount) {
  EncodedPath encoded;
  encoded.curves.resize(curveCount);
  return encoded;
}

Path MakeOutlineWithPoints(size_t pointCount) {
  PathBuilder builder;
  builder.moveTo(Vector2d(0.0, 0.0));
  for (size_t index = 1; index < pointCount; ++index) {
    builder.lineTo(Vector2d(static_cast<double>(index), static_cast<double>(index & 1u)));
  }
  return builder.build();
}

/// Insert `key` and immediately mark it used in `frame`, which is what the
/// renderer does for every occurrence it draws.
GeodeGlyphResidentEntry* InsertUsed(GeodeGlyphCache& cache, const GlyphGeometryKey& key,
                                    size_t curveCount, uint64_t frame) {
  GeodeGlyphResidentEntry* entry = cache.insert(key, Path(), MakeEncodeWithCurves(curveCount));
  entry->lastUsedFrame = frame;
  return entry;
}

}  // namespace

TEST(GeodeGlyphCacheTest, DistinctGlyphIdentitiesTakeDistinctEntries) {
  GeodeGlyphCache cache(/*deviceId=*/1u);

  GlyphGeometryKey a = MakeKey(/*glyphIndex=*/10);
  GlyphGeometryKey b = MakeKey(/*glyphIndex=*/11);
  GlyphGeometryKey scaled = MakeKey(/*glyphIndex=*/10, /*outlineScale=*/0.5f);
  GlyphGeometryKey stretched = MakeKey(/*glyphIndex=*/10);
  stretched.stretchScaleX = 2.0f;
  GlyphGeometryKey otherFont = MakeKey(/*glyphIndex=*/10);
  otherFont.fontId = 8u;

  InsertUsed(cache, a, /*curveCount=*/1, /*frame=*/1);
  InsertUsed(cache, b, /*curveCount=*/1, /*frame=*/1);
  InsertUsed(cache, scaled, /*curveCount=*/1, /*frame=*/1);
  InsertUsed(cache, stretched, /*curveCount=*/1, /*frame=*/1);
  InsertUsed(cache, otherFont, /*curveCount=*/1, /*frame=*/1);

  EXPECT_EQ(cache.size(), 5u);
  EXPECT_NE(cache.find(a), nullptr);
  EXPECT_NE(cache.find(scaled), nullptr);
  EXPECT_NE(cache.find(a), cache.find(scaled));
  EXPECT_NE(cache.find(a), cache.find(stretched));
  EXPECT_NE(cache.find(a), cache.find(otherFont));
}

TEST(GeodeGlyphCacheTest, CubicApproximationToleranceSeparatesCachedGeometry) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  const GlyphGeometryKey original = MakeKey(42);
  GlyphGeometryKey refined = original;
  refined.fillTolerance = 0.1 / 32.0;
  InsertUsed(cache, original, 2u, 1u);
  EXPECT_THAT(cache.find(refined), testing::IsNull());
  InsertUsed(cache, refined, 4u, 1u);
  EXPECT_THAT(cache.size(), testing::Eq(2u));
  EXPECT_THAT(cache.find(refined)->encoded.curves.size(), testing::Eq(4u));
}

TEST(GeodeGlyphCacheTest, SyntheticObliquePermissionSeparatesCachedOutlines) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  const GlyphGeometryKey automatic = MakeKey(42);
  GlyphGeometryKey disabled = automatic;
  disabled.allowSyntheticOblique = false;
  auto* automaticEntry = InsertUsed(cache, automatic, 2u, 1u);
  ASSERT_THAT(automaticEntry, testing::NotNull());
  EXPECT_THAT(cache.find(disabled), testing::IsNull());
  auto* disabledEntry = InsertUsed(cache, disabled, 3u, 1u);
  ASSERT_THAT(disabledEntry, testing::NotNull());
  EXPECT_THAT(disabledEntry, testing::Ne(automaticEntry));
  EXPECT_THAT(cache.find(automatic), testing::Eq(automaticEntry));
  EXPECT_THAT(cache.find(disabled), testing::Eq(disabledEntry));
  EXPECT_THAT(cache.size(), testing::Eq(2u));
}

TEST(GeodeGlyphCacheTest, VariationCoordinatesSeparateCachedOutlinesExactly) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  GlyphGeometryKey light = MakeKey(42);
  ASSERT_THAT(light.variations.set(0x77676874u, 100.0), testing::IsTrue());
  GlyphGeometryKey bold = light;
  ASSERT_THAT(bold.variations.set(0x77676874u, 700.0), testing::IsTrue());

  auto* lightEntry = InsertUsed(cache, light, 2u, 1u);
  ASSERT_THAT(lightEntry, testing::NotNull());
  EXPECT_THAT(cache.find(bold), testing::IsNull());
  auto* boldEntry = InsertUsed(cache, bold, 3u, 1u);
  ASSERT_THAT(boldEntry, testing::NotNull());
  EXPECT_THAT(boldEntry, testing::Ne(lightEntry));
  EXPECT_THAT(cache.find(light), testing::Eq(lightEntry));
  EXPECT_THAT(cache.find(bold), testing::Eq(boldEntry));
}

TEST(GeodeGlyphCacheTest, RepeatedLookupOfOneIdentityReusesTheSameEntry) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  const GlyphGeometryKey key = MakeKey(/*glyphIndex=*/42);

  GeodeGlyphResidentEntry* first = InsertUsed(cache, key, /*curveCount=*/3, /*frame=*/1);
  ASSERT_NE(first, nullptr);

  EXPECT_EQ(cache.find(key), first);
  EXPECT_EQ(cache.find(MakeKey(/*glyphIndex=*/42)), first);
  EXPECT_EQ(cache.size(), 1u);
}

TEST(GeodeGlyphCacheTest, ScalesThatDifferInTheLastBitDoNotShareAnEntry) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  const float scale = 0.25f;
  const float nudged = std::nextafter(scale, 1.0f);

  InsertUsed(cache, MakeKey(/*glyphIndex=*/5, scale), /*curveCount=*/1, /*frame=*/1);
  EXPECT_EQ(cache.find(MakeKey(/*glyphIndex=*/5, nudged)), nullptr);
}

TEST(GeodeGlyphCacheTest, MissingEntryReportsAMiss) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  EXPECT_EQ(cache.find(MakeKey(/*glyphIndex=*/1)), nullptr);
  EXPECT_EQ(cache.size(), 0u);
}

TEST(GeodeGlyphCacheTest, RetainedBytesIncludeOutlineCapacity) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  Path outline = MakeOutlineWithPoints(128u);
  const std::optional<std::size_t> outlineBytes = outline.retainedBytes();
  ASSERT_TRUE(outlineBytes.has_value());

  ASSERT_NE(cache.insert(MakeKey(/*glyphIndex=*/1), std::move(outline), EncodedPath()), nullptr);
  EXPECT_GE(cache.retainedBytes(), *outlineBytes);
}

TEST(GeodeGlyphCacheTest, RetainedBytesIncludeOverflowVariationStorage) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  GlyphGeometryKey key = MakeKey(1);
  for (uint32_t index = 0; index < 5; ++index) {
    ASSERT_THAT(key.variations.set(0x41414141u + index, static_cast<double>(index)),
                testing::IsTrue());
  }
  const std::size_t variationBytes = key.variations.dynamicBytes();
  ASSERT_THAT(variationBytes, testing::Gt(0u));
  ASSERT_THAT(cache.insert(key, Path(), EncodedPath()), testing::NotNull());
  EXPECT_THAT(cache.retainedBytes(),
              testing::Eq(GeodeGlyphCache::kEntryOverheadBytes + variationBytes));
}

TEST(GeodeGlyphCacheTest, RetainedByteAdmissionRejectsBeforeTakingOutlineOwnership) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  Path outline = MakeOutlineWithPoints(128u);

  EXPECT_EQ(cache.insertWithinBudget(MakeKey(/*glyphIndex=*/1), std::move(outline), EncodedPath(),
                                     /*oldestOpenFrame=*/1, /*maxEntries=*/100,
                                     /*maxRetainedBytes=*/1),
            nullptr);
  EXPECT_EQ(cache.size(), 0u);
  EXPECT_EQ(cache.retainedBytes(), 0u);
}

TEST(GeodeGlyphCacheTest, EmptyOutlineEntriesCountAgainstTheByteCap) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  constexpr uint64_t kTwoEntries = 2u * GeodeGlyphCache::kEntryOverheadBytes;
  for (uint32_t glyphIndex = 1; glyphIndex <= 3; ++glyphIndex) {
    (void)cache.insertWithinBudget(MakeKey(glyphIndex), Path(), EncodedPath(),
                                   /*oldestOpenFrame=*/1, /*maxEntries=*/1000,
                                   /*maxRetainedBytes=*/kTwoEntries);
  }

  EXPECT_EQ(cache.size(), 2u)
      << "An entry with no outline still retains memory; the byte cap has to bound it.";
  EXPECT_EQ(cache.retainedBytes(), kTwoEntries);
}

/// Once eviction finds only entries an open frame still uses, every later miss in that frame
/// would rescan the whole cache and fail, so admission stays closed until the next frame.
TEST(GeodeGlyphCacheTest, CacheFullOfOpenFrameEntriesClosesAdmissionUntilTheNextFrame) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  constexpr uint64_t kTwoEntries = 2u * GeodeGlyphCache::kEntryOverheadBytes;
  constexpr uint64_t kFourEntries = 2u * kTwoEntries;
  (void)cache.beginFrame(/*frameIndex=*/5, /*oldestOpenFrame=*/5, /*maxEntries=*/1000, kTwoEntries);
  for (uint32_t glyphIndex = 1; glyphIndex <= 2; ++glyphIndex) {
    GeodeGlyphResidentEntry* entry =
        cache.insertWithinBudget(MakeKey(glyphIndex), Path(), EncodedPath(),
                                 /*oldestOpenFrame=*/5, /*maxEntries=*/1000, kTwoEntries);
    ASSERT_NE(entry, nullptr);
    entry->lastUsedFrame = 5;
  }
  ASSERT_TRUE(cache.admissionOpen());

  EXPECT_EQ(cache.insertWithinBudget(MakeKey(/*glyphIndex=*/3), Path(), EncodedPath(),
                                     /*oldestOpenFrame=*/5, /*maxEntries=*/1000, kTwoEntries),
            nullptr);
  EXPECT_FALSE(cache.admissionOpen());
  EXPECT_EQ(cache.insertWithinBudget(MakeKey(/*glyphIndex=*/3), Path(), EncodedPath(),
                                     /*oldestOpenFrame=*/5, /*maxEntries=*/1000, kFourEntries),
            nullptr)
      << "Admission must stay closed for the rest of the frame even when room appears.";

  (void)cache.beginFrame(/*frameIndex=*/6, /*oldestOpenFrame=*/6, /*maxEntries=*/1000,
                         kFourEntries);
  EXPECT_TRUE(cache.admissionOpen());
  EXPECT_NE(cache.insertWithinBudget(MakeKey(/*glyphIndex=*/3), Path(), EncodedPath(),
                                     /*oldestOpenFrame=*/6, /*maxEntries=*/1000, kFourEntries),
            nullptr);
  EXPECT_EQ(cache.size(), 3u);
}

TEST(GeodeGlyphCacheTest, SharedDocumentFamilyRejectsSecondSubdocumentAtCapPlusOne) {
  Path firstOutline = MakeOutlineWithPoints(128u);
  const std::optional<std::size_t> outlineBytes = firstOutline.retainedBytes();
  ASSERT_TRUE(outlineBytes.has_value());
  Path secondOutline = MakeOutlineWithPoints(128u);
  ASSERT_EQ(secondOutline.retainedBytes(), outlineBytes);
  const uint64_t entryBytes =
      GeodeGlyphCache::kEntryOverheadBytes + static_cast<uint64_t>(*outlineBytes);

  svg::components::DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.geometryBytes = entryBytes * 2u - 1u;
  familyLimits.maximumTotalRetainedBytes = entryBytes * 2u - 1u;
  auto family = std::make_shared<svg::components::DocumentResourceFamilyBudget>(familyLimits);
  auto firstDocument = std::make_shared<GeodeDocumentGeometryBudget>(family);
  auto secondDocument = std::make_shared<GeodeDocumentGeometryBudget>(family);

  {
    GeodeGlyphCache firstCache(/*deviceId=*/1u, firstDocument);
    GeodeGlyphCache secondCache(/*deviceId=*/1u, secondDocument);
    ASSERT_NE(firstCache.insert(MakeKey(/*glyphIndex=*/1), std::move(firstOutline), EncodedPath()),
              nullptr);
    EXPECT_EQ(family->retainedBytes(svg::components::DocumentResourceFamilyBudget::Kind::Geometry),
              entryBytes);

    EXPECT_EQ(
        secondCache.insert(MakeKey(/*glyphIndex=*/2), std::move(secondOutline), EncodedPath()),
        nullptr)
        << "The shared family cap must reject the cap+1 subdocument before cache insertion.";
    EXPECT_EQ(secondCache.size(), 0u);
  }

  EXPECT_EQ(family->retainedBytes(svg::components::DocumentResourceFamilyBudget::Kind::Geometry),
            0u)
      << "Destroying every subdocument cache must release the exact family reservation.";
}

TEST(GeodeGlyphCacheTest, FamilyReservationTracksDuplicateAndEvictionExactly) {
  svg::components::DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.geometryBytes = 1u << 20;
  familyLimits.maximumTotalRetainedBytes = 1u << 20;
  auto family = std::make_shared<svg::components::DocumentResourceFamilyBudget>(familyLimits);
  auto document = std::make_shared<GeodeDocumentGeometryBudget>(family);

  {
    GeodeGlyphCache cache(/*deviceId=*/1u, document);
    const GlyphGeometryKey firstKey = MakeKey(/*glyphIndex=*/1);
    GeodeGlyphResidentEntry* first =
        cache.insert(firstKey, Path(), MakeEncodeWithCurves(/*curveCount=*/4u));
    ASSERT_NE(first, nullptr);
    first->lastUsedFrame = 1u;
    const uint64_t firstBytes = cache.retainedBytes();
    ASSERT_GT(firstBytes, 0u);
    EXPECT_EQ(document->cacheBytes(), firstBytes);

    EXPECT_EQ(cache.insert(firstKey, Path(), MakeEncodeWithCurves(/*curveCount=*/8u)), first);
    EXPECT_EQ(document->cacheBytes(), firstBytes)
        << "A duplicate key must not acquire a second family reservation.";

    GeodeGlyphResidentEntry* second =
        cache.insert(MakeKey(/*glyphIndex=*/2), Path(), MakeEncodeWithCurves(/*curveCount=*/6u));
    ASSERT_NE(second, nullptr);
    second->lastUsedFrame = 2u;
    EXPECT_EQ(document->cacheBytes(), cache.retainedBytes());

    ASSERT_EQ(cache.evictToBudget(/*oldestOpenFrame=*/3u, /*maxEntries=*/1u,
                                  /*maxRetainedBytes=*/1u << 20),
              1u);
    EXPECT_EQ(document->cacheBytes(), cache.retainedBytes());
  }

  EXPECT_EQ(document->cacheBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(svg::components::DocumentResourceFamilyBudget::Kind::Geometry),
            0u);
}

TEST(GeodeGlyphCacheTest, EntryCountBudgetDropsTheLeastRecentlyUsedFirst) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  const GlyphGeometryKey oldest = MakeKey(/*glyphIndex=*/1);
  const GlyphGeometryKey middle = MakeKey(/*glyphIndex=*/2);
  const GlyphGeometryKey newest = MakeKey(/*glyphIndex=*/3);
  InsertUsed(cache, oldest, /*curveCount=*/1, /*frame=*/1);
  InsertUsed(cache, middle, /*curveCount=*/1, /*frame=*/2);
  InsertUsed(cache, newest, /*curveCount=*/1, /*frame=*/3);

  EXPECT_EQ(cache.evictToBudget(/*oldestOpenFrame=*/4, /*maxEntries=*/2,
                                /*maxRetainedBytes=*/1u << 20),
            1u);
  EXPECT_EQ(cache.size(), 2u);
  EXPECT_EQ(cache.find(oldest), nullptr);
  EXPECT_NE(cache.find(middle), nullptr);
  EXPECT_NE(cache.find(newest), nullptr);
}

TEST(GeodeGlyphCacheTest, ByteBudgetDropsEntriesUntilItFits) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  const uint64_t curveBytes = 6u * sizeof(float);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/1), /*curveCount=*/4, /*frame=*/1);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/2), /*curveCount=*/4, /*frame=*/2);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/3), /*curveCount=*/4, /*frame=*/3);
  ASSERT_EQ(cache.encodedBytes(), 12u * curveBytes);
  const uint64_t entryBytes = GeodeGlyphCache::kEntryOverheadBytes + 4u * curveBytes;
  ASSERT_EQ(cache.retainedBytes(), 3u * entryBytes);

  EXPECT_EQ(cache.evictToBudget(/*oldestOpenFrame=*/4, /*maxEntries=*/100,
                                /*maxRetainedBytes=*/entryBytes + curveBytes),
            2u);
  EXPECT_EQ(cache.size(), 1u);
  EXPECT_EQ(cache.encodedBytes(), 4u * curveBytes);
  EXPECT_NE(cache.find(MakeKey(/*glyphIndex=*/3)), nullptr);
}

TEST(GeodeGlyphCacheTest, EntriesAnUnsubmittedFrameTouchedSurviveAnOverBudgetTrim) {
  // A frame that touched these entries has not submitted; its recorded draws
  // still read their geometry, so freeing the slab range would hand it to a
  // later allocation to overwrite.
  GeodeGlyphCache cache(/*deviceId=*/1u);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/1), /*curveCount=*/1, /*frame=*/9);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/2), /*curveCount=*/1, /*frame=*/9);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/3), /*curveCount=*/1, /*frame=*/9);

  EXPECT_EQ(cache.evictToBudget(/*oldestOpenFrame=*/9, /*maxEntries=*/1,
                                /*maxRetainedBytes=*/1u << 20),
            0u);
  EXPECT_EQ(cache.size(), 3u);
}

TEST(GeodeGlyphCacheTest, TrimIsSkippedWhenTheCacheAlreadyFits) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/1), /*curveCount=*/1, /*frame=*/1);

  EXPECT_EQ(cache.evictToBudget(/*oldestOpenFrame=*/2, /*maxEntries=*/4,
                                /*maxRetainedBytes=*/1u << 20),
            0u);
  EXPECT_EQ(cache.size(), 1u);
}

TEST(GeodeGlyphCacheTest, BeginFrameTrimsAtMostOncePerFrame) {
  GeodeGlyphCache cache(/*deviceId=*/1u);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/1), /*curveCount=*/1, /*frame=*/1);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/2), /*curveCount=*/1, /*frame=*/1);
  InsertUsed(cache, MakeKey(/*glyphIndex=*/3), /*curveCount=*/1, /*frame=*/1);

  EXPECT_EQ(cache.beginFrame(/*frameIndex=*/2, /*oldestOpenFrame=*/2, /*maxEntries=*/2,
                             /*maxRetainedBytes=*/1u << 20),
            1u);
  // A second touch of the same frame must not trim again, even though the
  // renderer calls the accessor once per glyph occurrence.
  EXPECT_EQ(cache.beginFrame(/*frameIndex=*/2, /*oldestOpenFrame=*/2, /*maxEntries=*/1,
                             /*maxRetainedBytes=*/1u << 20),
            0u);
  EXPECT_EQ(cache.size(), 2u);

  EXPECT_EQ(cache.beginFrame(/*frameIndex=*/3, /*oldestOpenFrame=*/3, /*maxEntries=*/1,
                             /*maxRetainedBytes=*/1u << 20),
            1u);
  EXPECT_EQ(cache.size(), 1u);
}

TEST(GeodeOccurrenceRecordsTest, OccurrenceAddressesSurviveGrowth) {
  // A pending batch holds pointers into these entries while later occurrences
  // are still appending; a reallocating container would leave the batch
  // writing through dangling pointers at flush.
  GeodeOccurrenceRecords component;
  component.occurrences.push_back(std::make_unique<GeodeOccurrenceRecords::Occurrence>());
  const GeodeOccurrenceRecords::Occurrence* first = component.occurrences.front().get();

  for (int i = 0; i < 512; ++i) {
    component.occurrences.push_back(std::make_unique<GeodeOccurrenceRecords::Occurrence>());
  }

  EXPECT_EQ(component.occurrences.front().get(), first);
}

TEST(GeodeOccurrenceRecordsTest, SharedFamilyBoundsProjectedOccurrenceStorage) {
  uint64_t occurrenceBytes = 0;
  {
    auto probeBudget = std::make_shared<GeodeDocumentGeometryBudget>();
    GeodeOccurrenceRecords probe;
    ASSERT_TRUE(probe.reserveOccurrence(probeBudget));
    ASSERT_TRUE(probe.appendReservedOccurrence(GeodeRecordSlab::Slot{}));
    occurrenceBytes = probe.cpuRetainedBytesForTesting();
  }
  svg::components::DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.geometryBytes = occurrenceBytes;
  familyLimits.maximumTotalRetainedBytes = occurrenceBytes;
  auto family = std::make_shared<svg::components::DocumentResourceFamilyBudget>(familyLimits);
  auto firstDocument = std::make_shared<GeodeDocumentGeometryBudget>(family);
  auto secondDocument = std::make_shared<GeodeDocumentGeometryBudget>(family);

  {
    GeodeOccurrenceRecords first;
    GeodeOccurrenceRecords second;
    ASSERT_TRUE(first.reserveOccurrence(firstDocument));
    ASSERT_TRUE(first.appendReservedOccurrence(GeodeRecordSlab::Slot{}));
    EXPECT_FALSE(second.reserveOccurrence(secondDocument));
    EXPECT_EQ(family->retainedBytes(svg::components::DocumentResourceFamilyBudget::Kind::Geometry),
              occurrenceBytes);
  }

  EXPECT_EQ(family->retainedBytes(svg::components::DocumentResourceFamilyBudget::Kind::Geometry),
            0u);
}

TEST(GeodeOccurrenceRecordsTest, ChargedOccurrenceMovesAndReleasesExactlyOnce) {
  auto budget = std::make_shared<GeodeDocumentGeometryBudget>();

  {
    GeodeOccurrenceRecords source;
    ASSERT_TRUE(source.reserveOccurrence(budget));
    ASSERT_TRUE(source.appendReservedOccurrence(GeodeRecordSlab::Slot{}));
    const uint64_t occurrenceBytes = source.cpuRetainedBytesForTesting();
    GeodeOccurrenceRecords moved(std::move(source));
    GeodeOccurrenceRecords assigned;
    assigned = std::move(moved);
    EXPECT_EQ(budget->cacheBytes(), occurrenceBytes);
  }

  EXPECT_EQ(budget->cacheBytes(), 0u);
}

TEST(GeodeOccurrenceRecordsTest, MoveLeavesTheSourceWithNoSlotsToRelease) {
  // entt's swap-and-pop removal move-assigns the surviving component over the
  // removed one; a source that kept its slots would free the survivor's
  // records from its own destructor.
  GeodeOccurrenceRecords source;
  source.occurrences.push_back(std::make_unique<GeodeOccurrenceRecords::Occurrence>());
  source.lastFrame = 5u;

  GeodeOccurrenceRecords moved = std::move(source);
  EXPECT_EQ(moved.occurrences.size(), 1u);
  EXPECT_EQ(moved.lastFrame, 5u);
  EXPECT_TRUE(source.occurrences.empty());

  GeodeOccurrenceRecords assigned;
  assigned = std::move(moved);
  EXPECT_EQ(assigned.occurrences.size(), 1u);
  EXPECT_TRUE(moved.occurrences.empty());
}

/// A shape kept past an ordinal that holds nothing (a draw that could not be kept) keeps its own
/// ordinal, the empty ordinal stays empty, and releasing a shape gives back exactly its charge.
TEST(GeodeTextShapeCacheTest, AShapeAfterAnEmptyOrdinalIsKeptAndReleaseReturnsItsCharge) {
  auto budget = std::make_shared<GeodeDocumentGeometryBudget>();
  GeodeTextShapeCache cache;
  const Path first = MakeOutlineWithPoints(4);
  const Path third = MakeOutlineWithPoints(6);
  EncodedPath firstEncode = MakeEncodeWithCurves(2);
  EncodedPath thirdEncode = MakeEncodeWithCurves(3);
  ASSERT_THAT(cache.store(0, first, FillRule::NonZero, 0.25, firstEncode, budget, 8),
              testing::NotNull());
  const uint64_t oneShape = cache.retainedBytes();
  ASSERT_THAT(cache.store(2, third, FillRule::NonZero, 0.25, thirdEncode, budget, 8),
              testing::NotNull())
      << "an empty ordinal before it must not refuse a later shape";

  EXPECT_THAT(cache.size(), testing::Eq(3u));
  EXPECT_THAT(cache.keptShapes(), testing::Eq(2u));
  EXPECT_THAT(cache.find(1, first, FillRule::NonZero, 0.25), testing::IsNull());
  EXPECT_THAT(cache.find(2, third, FillRule::NonZero, 0.25), testing::NotNull());
  EXPECT_THAT(budget->cacheBytes(), testing::Eq(cache.retainedBytes()));

  cache.release(2);
  EXPECT_THAT(cache.keptShapes(), testing::Eq(1u));
  EXPECT_THAT(cache.find(2, third, FillRule::NonZero, 0.25), testing::IsNull());
  // The owner vector grew from one owner to three for ordinal 2 and keeps that capacity, so only
  // the released shape's bytes come back.
  const uint64_t ownerGrowth = 2u * sizeof(GeodeTextShapeCache::ShapeOwner);
  EXPECT_THAT(cache.retainedBytes(), testing::Eq(oneShape + ownerGrowth));
  EXPECT_THAT(budget->cacheBytes(), testing::Eq(oneShape + ownerGrowth));

  EncodedPath pastTheCap = MakeEncodeWithCurves(1);
  EXPECT_THAT(cache.store(8, third, FillRule::NonZero, 0.25, pastTheCap, budget, 8),
              testing::IsNull());
  EXPECT_THAT(pastTheCap.curves.size(), testing::Eq(1u)) << "a refused encode is not consumed";
}

}  // namespace donner::geode
