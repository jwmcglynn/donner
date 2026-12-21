#include "donner/base/xml/XMLSourceStore.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace donner::xml {
namespace {

ResolvedSourceSpan MustResolve(XMLSourceStore& store, SourceAnchorSpan span) {
  std::optional<ResolvedSourceSpan> resolved = store.resolveSpan(span);
  EXPECT_TRUE(resolved.has_value());
  return resolved.value_or(ResolvedSourceSpan{});
}

std::string_view SpanText(XMLSourceStore& store, SourceAnchorSpan span) {
  const ResolvedSourceSpan resolved = MustResolve(store, span);
  return store.source().substr(resolved.start, resolved.end - resolved.start);
}

TEST(XMLSourceStore, InsertBeforeSpanMovesResolvedOffsets) {
  XMLSourceStore store("<svg><rect/></svg>");
  std::optional<SourceAnchorSpan> span =
      store.createSpan(5, 12, SourceAnchorBias::After, SourceAnchorBias::Before);
  ASSERT_TRUE(span.has_value());
  EXPECT_EQ(SpanText(store, *span), "<rect/>");

  std::optional<XMLSourceDelta> delta = store.replace(5, 0, "<g/>");
  ASSERT_TRUE(delta.has_value());
  EXPECT_EQ(delta->offset, 5u);
  EXPECT_EQ(delta->removedLength, 0u);
  EXPECT_EQ(delta->insertedLength, 4u);
  EXPECT_EQ(delta->sourceVersion, 1u);

  EXPECT_EQ(store.source(), "<svg><g/><rect/></svg>");
  EXPECT_EQ(SpanText(store, *span), "<rect/>");
  EXPECT_EQ(MustResolve(store, *span), (ResolvedSourceSpan{9, 16}));
}

TEST(XMLSourceStore, VersionExhaustionRejectsAnEditWithoutChangingSource) {
  constexpr std::uint64_t kLastVersion = std::numeric_limits<std::uint64_t>::max();
  XMLSourceStore store("abc", 16, kLastVersion);

  EXPECT_FALSE(store.replace(0, 1, "z").has_value());
  EXPECT_EQ(store.source(), "abc");
  EXPECT_EQ(store.sourceVersion(), kLastVersion);
}

TEST(XMLSourceStore, BoundaryInsertionHonorsAnchorBias) {
  XMLSourceStore store("abcd");
  std::optional<SourceAnchorId> before = store.createAnchor(2, SourceAnchorBias::Before);
  std::optional<SourceAnchorId> after = store.createAnchor(2, SourceAnchorBias::After);
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(after.has_value());

  ASSERT_TRUE(store.replace(2, 0, "XY").has_value());

  EXPECT_EQ(store.source(), "abXYcd");
  EXPECT_EQ(store.resolveAnchor(*before), std::optional<std::size_t>(2));
  EXPECT_EQ(store.resolveAnchor(*after), std::optional<std::size_t>(4));
}

TEST(XMLSourceStore, ReplacementCannotGrowPastConfiguredSourceLimit) {
  XMLSourceStore store("<root/>", 16);
  const std::string original(store.source());
  const std::optional<SourceAnchorId> anchor =
      store.createAnchor(original.size(), SourceAnchorBias::After);
  ASSERT_TRUE(anchor.has_value());

  EXPECT_FALSE(store.replace(0, original.size(), "<root>1234</root>").has_value());
  EXPECT_EQ(store.source(), original);
  EXPECT_EQ(store.sourceVersion(), 0u);
  EXPECT_EQ(store.resolveAnchor(*anchor), std::optional<std::size_t>(original.size()));

  ASSERT_TRUE(store.replace(0, original.size(), "<root>12</root>").has_value());
  EXPECT_EQ(store.source().size(), 15u);
}

TEST(XMLSourceStore, ReplacementMovesBoundaryAnchorsAndInvalidatesInteriorAnchors) {
  XMLSourceStore store("0123456789");
  std::optional<SourceAnchorSpan> span = store.createSpan(2, 7);
  std::optional<SourceAnchorId> interior = store.createAnchor(4, SourceAnchorBias::Before);
  std::optional<SourceAnchorId> after = store.createAnchor(9, SourceAnchorBias::Before);
  ASSERT_TRUE(span.has_value());
  ASSERT_TRUE(interior.has_value());
  ASSERT_TRUE(after.has_value());

  ASSERT_TRUE(store.replace(2, 5, "AB").has_value());

  EXPECT_EQ(store.source(), "01AB789");
  EXPECT_EQ(MustResolve(store, *span), (ResolvedSourceSpan{2, 4}));
  EXPECT_EQ(SpanText(store, *span), "AB");
  EXPECT_EQ(store.resolveAnchor(*interior), std::nullopt);
  EXPECT_EQ(store.resolveAnchor(*after), std::optional<std::size_t>(6));
}

TEST(XMLSourceStore, DeleteExactSpanCollapsesBoundaryAnchors) {
  XMLSourceStore store("<a><b/></a>");
  std::optional<SourceAnchorSpan> span = store.createSpan(3, 7);
  ASSERT_TRUE(span.has_value());

  ASSERT_TRUE(store.replace(3, 4, "").has_value());

  EXPECT_EQ(store.source(), "<a></a>");
  EXPECT_EQ(MustResolve(store, *span), (ResolvedSourceSpan{3, 3}));
  EXPECT_EQ(SpanText(store, *span), "");
}

TEST(XMLSourceStore, ExplicitInvalidationMakesSpanUnresolvable) {
  XMLSourceStore store("abcdef");
  std::optional<SourceAnchorSpan> span = store.createSpan(1, 5);
  ASSERT_TRUE(span.has_value());

  store.invalidateAnchor(span->start);

  EXPECT_EQ(store.resolveAnchor(span->start), std::nullopt);
  EXPECT_EQ(store.resolveSpan(*span), std::nullopt);
}

TEST(XMLSourceStore, InvalidatedEndAnchorMakesSpanUnresolvable) {
  XMLSourceStore store("abcdef");
  std::optional<SourceAnchorSpan> span = store.createSpan(1, 5);
  ASSERT_TRUE(span.has_value());

  store.invalidateAnchor(span->end);

  EXPECT_EQ(store.resolveAnchor(span->end), std::nullopt);
  EXPECT_EQ(store.resolveSpan(*span), std::nullopt);
}

TEST(XMLSourceStore, InvalidAnchorIdsResolveToNullopt) {
  XMLSourceStore store("abcdef");
  ASSERT_TRUE(store.createAnchor(1).has_value());

  EXPECT_EQ(store.resolveAnchor(SourceAnchorId{}), std::nullopt);
  EXPECT_EQ(store.resolveAnchor(SourceAnchorId{999}), std::nullopt);

  store.invalidateAnchor(SourceAnchorId{});
  store.invalidateAnchor(SourceAnchorId{999});
  EXPECT_EQ(store.resolveAnchor(SourceAnchorId{999}), std::nullopt);
}

TEST(XMLSourceStore, ResolveSpanRejectsInvertedAnchorOrder) {
  XMLSourceStore store("abcdef");
  std::optional<SourceAnchorId> start = store.createAnchor(1);
  std::optional<SourceAnchorId> end = store.createAnchor(5);
  ASSERT_TRUE(start.has_value());
  ASSERT_TRUE(end.has_value());

  EXPECT_EQ(store.resolveSpan(SourceAnchorSpan{.start = *end, .end = *start}), std::nullopt);
}

TEST(XMLSourceStore, CreateSpanRejectsInvalidRangesAndInvalidatesPartialStart) {
  XMLSourceStore store(std::string("a\xC3\xA9z", 4));  // "aéz"

  EXPECT_FALSE(store.createSpan(3, 1).has_value());
  EXPECT_FALSE(store.createSpan(2, 3).has_value());

  EXPECT_FALSE(store.createSpan(0, 2).has_value());
  EXPECT_EQ(store.resolveAnchor(SourceAnchorId{1}), std::nullopt);
}

TEST(XMLSourceStore, ReplaceSkipsInvalidAnchors) {
  XMLSourceStore store("abcdef");
  std::optional<SourceAnchorId> invalidated = store.createAnchor(3);
  std::optional<SourceAnchorId> after = store.createAnchor(6);
  ASSERT_TRUE(invalidated.has_value());
  ASSERT_TRUE(after.has_value());

  store.invalidateAnchor(*invalidated);
  ASSERT_TRUE(store.replace(0, 1, "XY").has_value());

  EXPECT_EQ(store.resolveAnchor(*invalidated), std::nullopt);
  EXPECT_EQ(store.resolveAnchor(*after), std::optional<std::size_t>(7));
}

TEST(XMLSourceStore, RetiresInvalidAnchorsWithoutReusingIds) {
  XMLSourceStore store("abcdef");
  const std::optional<SourceAnchorId> first = store.createAnchor(1);
  const std::optional<SourceAnchorId> retired = store.createAnchor(3);
  const std::optional<SourceAnchorId> last = store.createAnchor(5);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(retired.has_value());
  ASSERT_TRUE(last.has_value());

  store.invalidateAnchor(*retired);
  const XMLSourceStore::ResourceStats afterRetirement = store.resourceStats();
  EXPECT_EQ(afterRetirement.liveAnchorCount, 2u);
  EXPECT_EQ(afterRetirement.peakLiveAnchorCount, 3u);
  EXPECT_EQ(afterRetirement.totalCreatedAnchors, 3u);
  EXPECT_EQ(afterRetirement.totalRetiredAnchors, 1u);

  const std::optional<SourceAnchorId> replacement = store.createAnchor(3);
  ASSERT_TRUE(replacement.has_value());
  EXPECT_NE(*replacement, *retired);
  EXPECT_EQ(store.resolveAnchor(*retired), std::nullopt);
  EXPECT_EQ(store.resolveAnchor(*replacement), std::optional<std::size_t>(3));
}

TEST(XMLSourceStore, LiveAnchorLimitCanReuseCapacityButNotIdentifiers) {
  XMLSourceStore store("abcdef", XMLSourceStore::ResourceLimits{
                                     .maximumSourceSize = 16,
                                     .maximumLiveAnchorCount = 2,
                                     .maximumAnchorUpdateWorkPerEdit = 2,
                                 });
  const std::optional<SourceAnchorId> first = store.createAnchor(1);
  const std::optional<SourceAnchorId> second = store.createAnchor(2);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_FALSE(store.createAnchor(3).has_value());

  store.invalidateAnchor(*first);
  const std::optional<SourceAnchorId> replacement = store.createAnchor(3);
  ASSERT_TRUE(replacement.has_value());
  EXPECT_NE(*replacement, *first);
  EXPECT_EQ(store.resolveAnchor(*first), std::nullopt);

  const XMLSourceStore::ResourceStats stats = store.resourceStats();
  EXPECT_EQ(stats.liveAnchorCount, 2u);
  EXPECT_EQ(stats.peakLiveAnchorCount, 2u);
  EXPECT_EQ(stats.totalCreatedAnchors, 3u);
  EXPECT_EQ(stats.totalRetiredAnchors, 1u);
}

TEST(XMLSourceStore, AnchorUpdateWorkLimitRejectsTransactionally) {
  XMLSourceStore store("abcdef", XMLSourceStore::ResourceLimits{
                                     .maximumSourceSize = 16,
                                     .maximumLiveAnchorCount = 8,
                                     .maximumAnchorUpdateWorkPerEdit = 2,
                                 });
  const std::optional<SourceAnchorId> before = store.createAnchor(1);
  const std::optional<SourceAnchorId> retired = store.createAnchor(3);
  const std::optional<SourceAnchorId> after = store.createAnchor(5);
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(retired.has_value());
  ASSERT_TRUE(after.has_value());
  store.invalidateAnchor(*retired);

  ASSERT_TRUE(store.replace(2, 1, "XY").has_value());
  XMLSourceStore::ResourceStats stats = store.resourceStats();
  EXPECT_EQ(stats.liveAnchorCount, 2u);
  EXPECT_EQ(stats.lastAnchorUpdateWork, 2u);
  EXPECT_EQ(stats.totalAnchorUpdateWork, 2u);
  EXPECT_EQ(stats.anchorUpdateWorkRejections, 0u);

  XMLSourceStore::ResourceLimits limits = store.resourceLimits();
  limits.maximumAnchorUpdateWorkPerEdit = 1;
  ASSERT_TRUE(store.setResourceLimits(limits));
  const std::string sourceBeforeRejection(store.source());
  const std::uint64_t versionBeforeRejection = store.sourceVersion();
  const std::optional<std::size_t> beforeOffset = store.resolveAnchor(*before);
  const std::optional<std::size_t> afterOffset = store.resolveAnchor(*after);

  EXPECT_FALSE(store.replace(0, 1, "Z").has_value());
  EXPECT_EQ(store.source(), sourceBeforeRejection);
  EXPECT_EQ(store.sourceVersion(), versionBeforeRejection);
  EXPECT_EQ(store.resolveAnchor(*before), beforeOffset);
  EXPECT_EQ(store.resolveAnchor(*after), afterOffset);

  stats = store.resourceStats();
  EXPECT_EQ(stats.liveAnchorCount, 2u);
  EXPECT_EQ(stats.lastAnchorUpdateWork, 0u);
  EXPECT_EQ(stats.totalAnchorUpdateWork, 2u);
  EXPECT_EQ(stats.anchorUpdateWorkRejections, 1u);
}

TEST(XMLSourceStore, RejectsOutOfBoundsEditsWithoutChangingVersion) {
  XMLSourceStore store("abc");

  EXPECT_FALSE(store.replace(4, 0, "x").has_value());
  EXPECT_FALSE(store.replace(2, 2, "x").has_value());

  EXPECT_EQ(store.source(), "abc");
  EXPECT_EQ(store.sourceVersion(), 0u);
}

TEST(XMLSourceStore, RejectsOffsetsInsideUtf8Codepoints) {
  XMLSourceStore store(std::string("a\xC3\xA9z", 4));  // "aéz"
  std::optional<SourceAnchorId> invalid = store.createAnchor(2, SourceAnchorBias::Before);
  EXPECT_FALSE(invalid.has_value());

  EXPECT_FALSE(store.replace(2, 0, "x").has_value());
  EXPECT_EQ(store.source(), std::string("a\xC3\xA9z", 4));
  EXPECT_EQ(store.sourceVersion(), 0u);
}

TEST(XMLSourceStore, RejectsInvalidUtf8Replacement) {
  XMLSourceStore store("abc");

  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xF8", 1)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xC3", 1)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xC3x", 2)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xE2\x82", 2)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xF0\x9F\x98", 3)).has_value());

  EXPECT_EQ(store.source(), "abc");
  EXPECT_EQ(store.sourceVersion(), 0u);
}

TEST(XMLSourceStore, RejectsInvalidXmlSourceCodepoints) {
  XMLSourceStore store("abc");

  EXPECT_FALSE(store.replace(1, 0, std::string_view("\0", 1)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\x01", 1)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xC0\xAF", 2)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xE0\x80\xAF", 3)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xF0\x80\x80\xAF", 4)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xF4\x90\x80\x80", 4)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xED\xA0\x80", 3)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xEF\xBF\xBE", 3)).has_value());
  EXPECT_FALSE(store.replace(1, 0, std::string_view("\xEF\xBF\xBF", 3)).has_value());

  EXPECT_EQ(store.source(), "abc");
  EXPECT_EQ(store.sourceVersion(), 0u);
}

TEST(XMLSourceStore, AcceptsValidMultibyteUtf8Replacement) {
  XMLSourceStore store("abc");

  ASSERT_TRUE(store.replace(1, 1, std::string_view("\xC3\xA9", 2)).has_value());
  ASSERT_TRUE(store.replace(3, 0, std::string_view("\xE2\x82\xAC", 3)).has_value());
  ASSERT_TRUE(store.replace(6, 0, std::string_view("\xF0\x9F\x98\x80", 4)).has_value());

  EXPECT_EQ(store.source(), std::string("a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80", 10) + "c");
  EXPECT_EQ(store.sourceVersion(), 3u);
}

TEST(XMLSourceStore, AcceptsXmlWhitespaceControlCharacters) {
  XMLSourceStore store("abc");

  ASSERT_TRUE(store.replace(1, 0, "\t\n\r").has_value());

  EXPECT_EQ(store.source(), "a\t\n\rbc");
  EXPECT_EQ(store.sourceVersion(), 1u);
}

TEST(XMLSourceStore, RepeatedEditsBeforeSiblingDoNotRetargetSpan) {
  XMLSourceStore store("<svg><a/><b/><c/></svg>");
  const std::size_t bStart = store.source().find("<b/>");
  ASSERT_NE(bStart, std::string::npos);
  std::optional<SourceAnchorSpan> bSpan = store.createSpan(bStart, bStart + 4);
  ASSERT_TRUE(bSpan.has_value());

  ASSERT_TRUE(store.replace(5, 0, "<x/>").has_value());
  ASSERT_TRUE(store.replace(5, 0, "<y/>").has_value());
  ASSERT_TRUE(store.replace(5, 4, "").has_value());

  EXPECT_EQ(SpanText(store, *bSpan), "<b/>");
}

TEST(XMLSourceStore, RemoveRangesRebuildsSourceAndUpdatesAnchorsInSinglePass) {
  XMLSourceStore store("<svg><a/><b/><c/><d/><e/></svg>");
  const std::string original(store.source());
  const std::size_t aStart = original.find("<a/>");
  const std::size_t bStart = original.find("<b/>");
  const std::size_t cStart = original.find("<c/>");
  const std::size_t dStart = original.find("<d/>");
  const std::size_t eStart = original.find("<e/>");
  ASSERT_NE(aStart, std::string::npos);
  ASSERT_NE(bStart, std::string::npos);
  ASSERT_NE(cStart, std::string::npos);
  ASSERT_NE(dStart, std::string::npos);
  ASSERT_NE(eStart, std::string::npos);

  const auto aSpan = store.createSpan(aStart, aStart + 4);
  const auto bInterior = store.createAnchor(bStart + 2);
  const auto cSpan = store.createSpan(cStart, cStart + 4);
  const auto dBoundary = store.createAnchor(dStart + 4);
  const auto eSpan = store.createSpan(eStart, eStart + 4);
  ASSERT_THAT(aSpan, testing::Optional(testing::_));
  ASSERT_THAT(bInterior, testing::Optional(testing::_));
  ASSERT_THAT(cSpan, testing::Optional(testing::_));
  ASSERT_THAT(dBoundary, testing::Optional(testing::_));
  ASSERT_THAT(eSpan, testing::Optional(testing::_));

  const std::size_t initialAnchors = store.resourceStats().liveAnchorCount;
  const std::vector<SourceEditRange> ranges = {
      SourceEditRange{.start = bStart, .end = bStart + 4},
      SourceEditRange{.start = dStart, .end = dStart + 4},
  };
  const auto deltas = store.removeRanges(ranges);
  ASSERT_THAT(deltas, testing::Optional(testing::SizeIs(2u)));
  EXPECT_EQ(store.source(), "<svg><a/><c/><e/></svg>");
  EXPECT_EQ(store.sourceVersion(), 1u);

  // Single anchor-update pass for the entire batch.
  EXPECT_EQ(store.resourceStats().lastAnchorUpdateWork, initialAnchors);
  EXPECT_EQ(store.resourceStats().totalAnchorUpdateWork, initialAnchors);

  // Surviving anchors resolve to exact post-edit spans; interior anchor is retired.
  EXPECT_EQ(SpanText(store, *aSpan), "<a/>");
  EXPECT_THAT(store.resolveAnchor(*bInterior), testing::Eq(std::nullopt));
  EXPECT_EQ(SpanText(store, *cSpan), "<c/>");
  EXPECT_THAT(store.resolveAnchor(*dBoundary),
              testing::Optional(testing::Eq(store.source().find("<e/>"))));
  EXPECT_EQ(SpanText(store, *eSpan), "<e/>");

  // Replaying returned deltas sequentially reproduces the rebuilt source exactly.
  std::string replayed = original;
  for (const XMLSourceDelta& delta : *deltas) {
    EXPECT_EQ(delta.sourceVersion, 1u);
    EXPECT_EQ(delta.insertedLength, 0u);
    ASSERT_LE(delta.offset + delta.removedLength, replayed.size());
    replayed.erase(delta.offset, delta.removedLength);
  }
  EXPECT_EQ(replayed, store.source());

  // An anchor sitting on the shared boundary between two adjacent removed ranges [a, b) and [b, c)
  // collapses to `a` without retiring, matching sequential replace() semantics.
  XMLSourceStore adjacent("<svg><a/><b/><c/></svg>");
  const std::size_t adjA = adjacent.source().find("<a/>");
  const std::size_t adjB = adjacent.source().find("<b/>");
  const std::size_t adjC = adjacent.source().find("<c/>");
  ASSERT_NE(adjA, std::string::npos);
  ASSERT_NE(adjB, std::string::npos);
  ASSERT_NE(adjC, std::string::npos);
  const auto sharedBoundary = adjacent.createAnchor(adjB);
  ASSERT_THAT(sharedBoundary, testing::Optional(testing::_));

  const auto adjDeltas = adjacent.removeRanges(std::vector<SourceEditRange>{
      SourceEditRange{.start = adjA, .end = adjB},
      SourceEditRange{.start = adjB, .end = adjC},
  });
  ASSERT_THAT(adjDeltas, testing::Optional(testing::SizeIs(2u)));
  EXPECT_EQ(adjacent.source(), "<svg><c/></svg>");
  EXPECT_THAT(adjacent.resolveAnchor(*sharedBoundary), testing::Optional(testing::Eq(adjA)));
}

TEST(XMLSourceStore, RemoveRangesRejectsInvalidOrMidUtf8RangesAtomically) {
  XMLSourceStore store(
      "a\xC3\xA9"
      "bc");  // "aébc": 'é' is bytes [1, 3)
  const auto versionBefore = store.sourceVersion();

  // Unsorted ranges.
  EXPECT_THAT(store.removeRanges(std::vector<SourceEditRange>{{3, 4}, {0, 1}}),
              testing::Eq(std::nullopt));
  // Overlapping ranges.
  EXPECT_THAT(store.removeRanges(std::vector<SourceEditRange>{{0, 4}, {3, 5}}),
              testing::Eq(std::nullopt));
  // Inverted range.
  EXPECT_THAT(store.removeRanges(std::vector<SourceEditRange>{{4, 3}}), testing::Eq(std::nullopt));
  // Out of bounds.
  EXPECT_THAT(store.removeRanges(std::vector<SourceEditRange>{{0, 99}}), testing::Eq(std::nullopt));
  // Mid-UTF-8 boundary (byte 2 is continuation byte of 'é').
  EXPECT_THAT(store.removeRanges(std::vector<SourceEditRange>{{0, 2}}), testing::Eq(std::nullopt));
  EXPECT_THAT(store.removeRanges(std::vector<SourceEditRange>{{2, 4}}), testing::Eq(std::nullopt));

  EXPECT_EQ(store.source(),
            "a\xC3\xA9"
            "bc");
  EXPECT_EQ(store.sourceVersion(), versionBefore);
}

TEST(XMLSourceStore, RemoveRangesEnforcesAnchorUpdateWorkLimitOnce) {
  XMLSourceStore store("<svg><a/><b/></svg>",
                       XMLSourceStore::ResourceLimits{.maximumAnchorUpdateWorkPerEdit = 1});
  ASSERT_THAT(store.createAnchor(0), testing::Optional(testing::_));
  ASSERT_THAT(store.createAnchor(5), testing::Optional(testing::_));

  EXPECT_THAT(store.removeRanges(std::vector<SourceEditRange>{{5, 9}, {9, 13}}),
              testing::Eq(std::nullopt));
  EXPECT_EQ(store.source(), "<svg><a/><b/></svg>");
  EXPECT_EQ(store.sourceVersion(), 0u);
  EXPECT_EQ(store.resourceStats().anchorUpdateWorkRejections, 1u);
}

TEST(XMLSourceStore, InterleavedInvalidationEditRebasingAndCompactionRemainBounded) {
  constexpr std::size_t kItemCount = 1000;
  std::string initialSource = "<svg>";
  for (std::size_t i = 0; i < kItemCount; ++i) {
    initialSource += "<a/>";
  }
  initialSource += "</svg>";

  XMLSourceStore store(initialSource);
  std::vector<SourceAnchorSpan> spans;
  spans.reserve(kItemCount);
  for (std::size_t i = 0; i < kItemCount; ++i) {
    const std::size_t start = 5 + i * 4;
    const std::optional<SourceAnchorSpan> span =
        store.createSpan(start, start + 4, SourceAnchorBias::After, SourceAnchorBias::Before);
    ASSERT_THAT(span, testing::Optional(testing::_));
    spans.push_back(*span);
  }
  EXPECT_EQ(store.resourceStats().liveAnchorCount, 2 * kItemCount);

  const auto resolveSpanText = [&store](SourceAnchorSpan span) -> std::optional<std::string_view> {
    const std::optional<ResolvedSourceSpan> resolved = store.resolveSpan(span);
    if (!resolved.has_value()) {
      return std::nullopt;
    }
    return store.source().substr(resolved->start, resolved->end - resolved->start);
  };

  std::size_t explicitInvalidations = 0;

  // Phase 1: Invalidate 400 spans (800 of 2000 anchors = 40%, leaving tombstones uncompacted).
  for (std::size_t i = 0; i < 400; ++i) {
    store.invalidateAnchor(spans[i].start);
    store.invalidateAnchor(spans[i].end);
    explicitInvalidations += 2;
    // Double invalidation is a no-op and must not double-retire.
    store.invalidateAnchor(spans[i].start);
    ++explicitInvalidations;
  }
  EXPECT_EQ(store.resourceStats().liveAnchorCount, 1200u);
  EXPECT_EQ(store.resourceStats().totalCreatedAnchors, 2000u);
  EXPECT_EQ(store.resourceStats().totalRetiredAnchors, 800u);
  EXPECT_THAT(store.resolveSpan(spans[0]), testing::Eq(std::nullopt));
  EXPECT_THAT(store.resolveSpan(spans[399]), testing::Eq(std::nullopt));
  EXPECT_THAT(resolveSpanText(spans[400]), testing::Optional(testing::Eq("<a/>")));
  EXPECT_THAT(resolveSpanText(spans[999]), testing::Optional(testing::Eq("<a/>")));

  // Phase 2: Interleave 100 newly created spans while tombstones exist, then invalidate 450 more
  // original spans to cross the >50% tombstone threshold and trigger lazy compaction.
  std::vector<SourceAnchorSpan> extraSpans;
  extraSpans.reserve(100);
  for (std::size_t i = 0; i < 100; ++i) {
    const std::size_t start = 5 + (900 + i) * 4;
    const std::optional<SourceAnchorSpan> extra =
        store.createSpan(start, start + 4, SourceAnchorBias::Before, SourceAnchorBias::After);
    ASSERT_THAT(extra, testing::Optional(testing::_));
    extraSpans.push_back(*extra);
  }
  EXPECT_EQ(store.resourceStats().liveAnchorCount, 1400u);

  for (std::size_t i = 400; i < 850; ++i) {
    store.invalidateAnchor(spans[i].start);
    store.invalidateAnchor(spans[i].end);
    explicitInvalidations += 2;
  }
  EXPECT_EQ(store.resourceStats().liveAnchorCount, 500u);
  EXPECT_THAT(store.resolveSpan(spans[600]), testing::Eq(std::nullopt));
  EXPECT_THAT(resolveSpanText(spans[850]), testing::Optional(testing::Eq("<a/>")));
  EXPECT_THAT(resolveSpanText(extraSpans[50]), testing::Optional(testing::Eq("<a/>")));

  // Phase 3: Retire 25 more spans (leaving uncompacted tombstones), then run replace() and
  // removeRanges() to verify tombstones do not inflate anchor-update work or corrupt rebasing.
  for (std::size_t i = 850; i < 875; ++i) {
    store.invalidateAnchor(spans[i].start);
    store.invalidateAnchor(spans[i].end);
    explicitInvalidations += 2;
  }
  const std::size_t liveBeforeInsert = store.resourceStats().liveAnchorCount;
  EXPECT_EQ(liveBeforeInsert, 450u);

  ASSERT_THAT(store.replace(5, 0, "<g/>"), testing::Optional(testing::_));
  EXPECT_EQ(store.resourceStats().lastAnchorUpdateWork, liveBeforeInsert);
  for (std::size_t i = 875; i < kItemCount; ++i) {
    EXPECT_THAT(resolveSpanText(spans[i]), testing::Optional(testing::Eq("<a/>")));
  }
  for (const SourceAnchorSpan& extra : extraSpans) {
    EXPECT_THAT(resolveSpanText(extra), testing::Optional(testing::Eq("<a/>")));
  }

  // Replace span 875's interior plus an interior anchor so live interior retirement and existing
  // tombstones are exercised together.
  const std::optional<ResolvedSourceSpan> span875 = store.resolveSpan(spans[875]);
  ASSERT_THAT(span875, testing::Optional(testing::_));
  const std::optional<SourceAnchorId> interiorLive = store.createAnchor(span875->start + 2);
  ASSERT_THAT(interiorLive, testing::Optional(testing::_));
  store.invalidateAnchor(spans[876].start);
  store.invalidateAnchor(spans[876].end);
  explicitInvalidations += 2;

  const std::size_t liveBeforeInteriorReplace = store.resourceStats().liveAnchorCount;
  ASSERT_THAT(store.replace(span875->start, 4, "<bc/>"), testing::Optional(testing::_));
  EXPECT_EQ(store.resourceStats().lastAnchorUpdateWork, liveBeforeInteriorReplace);
  EXPECT_THAT(store.resolveAnchor(*interiorLive), testing::Eq(std::nullopt));
  EXPECT_THAT(resolveSpanText(spans[877]), testing::Optional(testing::Eq("<a/>")));

  // Batch removeRanges() with fresh tombstones present.
  store.invalidateAnchor(spans[877].start);
  store.invalidateAnchor(spans[877].end);
  explicitInvalidations += 2;
  const std::optional<ResolvedSourceSpan> removeA = store.resolveSpan(spans[878]);
  const std::optional<ResolvedSourceSpan> removeB = store.resolveSpan(spans[880]);
  ASSERT_THAT(removeA, testing::Optional(testing::_));
  ASSERT_THAT(removeB, testing::Optional(testing::_));
  const std::optional<SourceAnchorId> removeInterior = store.createAnchor(removeA->start + 1);
  ASSERT_THAT(removeInterior, testing::Optional(testing::_));
  const std::size_t liveBeforeBatchRemove = store.resourceStats().liveAnchorCount;
  ASSERT_THAT(store.removeRanges(std::vector<SourceEditRange>{
                  SourceEditRange{.start = removeA->start, .end = removeA->end},
                  SourceEditRange{.start = removeB->start, .end = removeB->end},
              }),
              testing::Optional(testing::SizeIs(2u)));
  EXPECT_EQ(store.resourceStats().lastAnchorUpdateWork, liveBeforeBatchRemove);
  EXPECT_THAT(store.resolveAnchor(*removeInterior), testing::Eq(std::nullopt));
  EXPECT_THAT(resolveSpanText(spans[879]), testing::Optional(testing::Eq("<a/>")));
  EXPECT_THAT(resolveSpanText(spans[881]), testing::Optional(testing::Eq("<a/>")));

  // Phase 4: Retire all remaining anchors down to zero and verify fresh creation still works.
  for (std::size_t i = 875; i < kItemCount; ++i) {
    store.invalidateAnchor(spans[i].start);
    store.invalidateAnchor(spans[i].end);
    explicitInvalidations += 2;
  }
  for (const SourceAnchorSpan& extra : extraSpans) {
    store.invalidateAnchor(extra.start);
    store.invalidateAnchor(extra.end);
    explicitInvalidations += 2;
  }
  EXPECT_EQ(store.resourceStats().liveAnchorCount, 0u);

  const std::optional<SourceAnchorId> afterDrain = store.createAnchor(0);
  ASSERT_THAT(afterDrain, testing::Optional(testing::_));
  EXPECT_THAT(store.resolveAnchor(*afterDrain), testing::Optional(testing::Eq(0u)));
  EXPECT_EQ(store.resourceStats().liveAnchorCount, 1u);

  const double retirementWorkPerCall = static_cast<double>(store.anchorRetirementWorkForTesting()) /
                                       static_cast<double>(explicitInvalidations);
  RecordProperty("retirementWorkPerCall", std::to_string(retirementWorkPerCall));
  EXPECT_THAT(retirementWorkPerCall, testing::Le(16.0));
}

}  // namespace
}  // namespace donner::xml
