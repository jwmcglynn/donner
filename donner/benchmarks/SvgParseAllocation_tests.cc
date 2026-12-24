/// @file
/// @brief C++ allocation and peak-live-requested-byte ceilings for SVG parsing and drawing.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "donner/base/Length.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/benchmarks/SvgParseAllocationTracker.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererTinySkia.h"

namespace donner::benchmarks {
namespace {

using parse_allocations::Snapshot;
using svg::parser::SVGParser;

struct ParseAllocationBudget {
  std::uint64_t allocationCalls;
  std::uint64_t allocationBytes;
  std::uint64_t liveBytes;
  std::uint64_t peakLiveBytes;
};

/// Broad resource ceiling with portability headroom for standard-library layout differences.
// Inline synthesis, decoration and text-transform properties add fixed storage to each allocated
// style slot. Keep byte headroom for that metadata and fixed rounded-inset radii while retaining
// the allocation-call work ceiling.
constexpr ParseAllocationBudget kRepeatedAttributesBudget = {
    .allocationCalls = 16'500,
    .allocationBytes = 7'900'000,
    .liveBytes = 7'550'000,
    .peakLiveBytes = 7'550'000,
};

/// Broad resource ceiling with portability headroom for standard-library layout differences.
// Clip and decoration properties add fixed storage to each style slot, not allocation calls.
constexpr ParseAllocationBudget kDonnerSplashBudget = {
    .allocationCalls = 26'500,
    .allocationBytes = 10'850'000,
    .liveBytes = 9'900'000,
    .peakLiveBytes = 9'900'000,
};

std::optional<std::string> ReadFile(std::string_view path) {
  std::ifstream file(std::string(path), std::ios::binary);
  if (!file) {
    return std::nullopt;
  }
  std::ostringstream contents;
  contents << file.rdbuf();
  return contents.str();
}

std::string RepeatedAttributesSvg() {
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg">)";
  for (int i = 0; i < 256; ++i) {
    source +=
        R"(<rect data-repeated-long-attribute="the-same-long-attribute-value-for-every-rect" )";
    source += "id=\"rect-" + std::to_string(i) + "\" x=\"1\" y=\"2\" width=\"3\" height=\"4\"/>";
  }
  source += "</svg>";
  return source;
}

std::optional<Snapshot> MeasureParse(std::string_view source, std::string& error) {
  ParseWarningSink warningSink = ParseWarningSink::Disabled();
  SVGParser::Options options;
  options.disableUserAttributes = false;

  parse_allocations::Scope scope;
  auto parsed = SVGParser::ParseSVG(source, warningSink, options);
  if (parsed.hasError()) {
    error = std::string(parsed.error().reason);
    return std::nullopt;
  }

  svg::SVGDocument document = std::move(parsed.result());
  Snapshot snapshot = scope.stop();
  (void)document;
  return snapshot;
}

void PrintSnapshot(std::string_view name, const Snapshot& snapshot) {
  std::fprintf(stderr,
               "SVG_PARSE_ALLOC name=%.*s calls=%" PRIu64 " bytes=%" PRIu64 " frees=%" PRIu64
               " live_bytes=%" PRIu64 " peak_live_bytes=%" PRIu64 "\n",
               static_cast<int>(name.size()), name.data(), snapshot.allocationCalls,
               snapshot.allocationBytes, snapshot.freeCalls, snapshot.liveBytes,
               snapshot.peakLiveBytes);
}

void ExpectWithinBudget(const Snapshot& snapshot, const ParseAllocationBudget& budget) {
  EXPECT_LE(snapshot.allocationCalls, budget.allocationCalls);
  EXPECT_LE(snapshot.allocationBytes, budget.allocationBytes);
  EXPECT_LE(snapshot.liveBytes, budget.liveBytes);
  EXPECT_LE(snapshot.peakLiveBytes, budget.peakLiveBytes);
  EXPECT_GE(snapshot.peakLiveBytes, snapshot.liveBytes);
}

TEST(AllocationTrackerTest, TracksLiveAndPeakRequestedBytes) {
  parse_allocations::Scope scope;
  void* first = ::operator new(64);
  void* second = ::operator new(32);
  ::operator delete(first);
  const Snapshot snapshot = scope.stop();
  ::operator delete(second);

  EXPECT_EQ(snapshot.allocationCalls, 2u);
  EXPECT_EQ(snapshot.allocationBytes, 96u);
  EXPECT_EQ(snapshot.freeCalls, 1u);
  EXPECT_EQ(snapshot.liveBytes, 32u);
  EXPECT_EQ(snapshot.peakLiveBytes, 96u);
}

TEST(AllocationTrackerTest, IgnoresAllocationsFromOtherGenerations) {
  void* untracked = ::operator new(8);
  void* priorGeneration = nullptr;
  {
    parse_allocations::Scope firstScope;
    priorGeneration = ::operator new(24);
    const Snapshot first = firstScope.stop();
    EXPECT_EQ(first.allocationCalls, 1u);
    EXPECT_EQ(first.liveBytes, 24u);
  }

  parse_allocations::Scope secondScope;
  void* currentGeneration = ::operator new(16);
  ::operator delete(untracked);
  ::operator delete(priorGeneration);
  const Snapshot second = secondScope.stop();
  ::operator delete(currentGeneration);

  EXPECT_EQ(second.allocationCalls, 1u);
  EXPECT_EQ(second.allocationBytes, 16u);
  EXPECT_EQ(second.freeCalls, 0u);
  EXPECT_EQ(second.liveBytes, 16u);
  EXPECT_EQ(second.peakLiveBytes, 16u);
}

TEST(AllocationTrackerTest, TracksAlignedAndZeroSizedAllocations) {
  parse_allocations::Scope scope;
  void* aligned = ::operator new(33, std::align_val_t(64));
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(aligned) % 64u, 0u);
  void* zeroSized = ::operator new(0, std::nothrow);
  ASSERT_NE(zeroSized, nullptr);
  ::operator delete(aligned, std::align_val_t(64));
  ::operator delete(zeroSized, std::nothrow);
  const Snapshot snapshot = scope.stop();

  EXPECT_EQ(snapshot.allocationCalls, 2u);
  EXPECT_EQ(snapshot.allocationBytes, 33u);
  EXPECT_EQ(snapshot.freeCalls, 2u);
  EXPECT_EQ(snapshot.liveBytes, 0u);
  EXPECT_EQ(snapshot.peakLiveBytes, 33u);
}

TEST(AllocationTrackerTest, TracksConcurrentAllocations) {
  constexpr std::size_t kWorkerCount = 4;
  constexpr std::size_t kAllocationsPerWorker = 128;
  constexpr std::size_t kAllocationSize = 32;
  std::atomic<bool> start = false;
  std::atomic<std::uintptr_t> observedAddresses = 0;
  std::array<std::thread, kWorkerCount> workers;
  for (std::thread& worker : workers) {
    worker = std::thread([&start, &observedAddresses] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (std::size_t i = 0; i < kAllocationsPerWorker; ++i) {
        void* allocation = ::operator new(kAllocationSize);
        observedAddresses.fetch_xor(reinterpret_cast<std::uintptr_t>(allocation),
                                    std::memory_order_relaxed);
        ::operator delete(allocation);
      }
    });
  }

  parse_allocations::Scope scope;
  start.store(true, std::memory_order_release);
  for (std::thread& worker : workers) {
    worker.join();
  }
  const Snapshot snapshot = scope.stop();

  constexpr std::uint64_t kExpectedAllocations = kWorkerCount * kAllocationsPerWorker;
  EXPECT_EQ(snapshot.allocationCalls, kExpectedAllocations);
  EXPECT_EQ(snapshot.allocationBytes, kExpectedAllocations * kAllocationSize);
  EXPECT_EQ(snapshot.freeCalls, kExpectedAllocations);
  EXPECT_EQ(snapshot.liveBytes, 0u);
  EXPECT_GE(snapshot.peakLiveBytes, kAllocationSize);
  (void)observedAddresses.load(std::memory_order_relaxed);
}

TEST(AllocationTrackerTest, RejectsOverlappingScopes) {
  EXPECT_DEATH(
      {
        parse_allocations::Scope first;
        parse_allocations::Scope second;
      },
      "");
}

std::optional<Snapshot> MeasurePathClipRedraw(int childCount) {
  std::string data = "M0 0";
  for (int i = 0; i < 2000; ++i) {
    data += "H1V1H0V0";
  }
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'>"
      "<g style='clip-path:path(\"" +
      data + "\") view-box'>";
  for (int i = 0; i < childCount; ++i) {
    source += "<rect width='64' height='64' clip-path='inherit'/>";
  }
  source += "</g></svg>";
  svg::RendererTinySkia renderer;
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, NoParseError());
  if (!parsed.hasResult()) {
    return std::nullopt;
  }
  auto document = std::move(parsed).result();
  document.setCanvasSize(64, 64);
  renderer.draw(document);
  document.svgElement().setTransform(Transform2d::Translate({1, 0}));
  parse_allocations::Scope scope;
  renderer.draw(document);
  const Snapshot snapshot = scope.stop();
  return snapshot;
}

TEST(SvgParseAllocationTest, PathClipDrawStopsCopyingAfterGeometryRefusal) {
  const auto smaller = MeasurePathClipRedraw(64);
  const auto larger = MeasurePathClipRedraw(128);
  ASSERT_THAT(smaller, testing::Optional(testing::_));
  ASSERT_THAT(larger, testing::Optional(testing::_));
  PrintSnapshot("path_clip_draw_64", *smaller);
  PrintSnapshot("path_clip_draw_128", *larger);
  // Both draws exhaust geometry work; the larger rejected tail needs only small instance records.
  EXPECT_LE(larger->allocationBytes, smaller->allocationBytes + 1024u * 1024u);
}

/// Number of one-character `<tspan>` siblings, and of values in the long `dx` list.
constexpr std::size_t kPositionedSpans = 2000;

/// Measures the first draw of a `<text>` with \ref kPositionedSpans one-character spans.
///
/// @param dxValueCount Number of zeros in the `dx` list on the `<text>`. The glyph positions do not
///   depend on it, so two draws that differ only in this count do the same layout.
/// @param animated Whether an active animation sets `y`, which makes the text engine look up every
///   character's position again.
std::optional<Snapshot> MeasurePositionedTextDraw(std::size_t dxValueCount, bool animated) {
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><text id='t' y='20' dx='";
  for (std::size_t i = 0; i < dxValueCount; ++i) {
    source += "0 ";
  }
  source += "'>";
  if (animated) {
    source += "<set attributeName='y' to='30' dur='2s'/>";
  }
  for (std::size_t i = 0; i < kPositionedSpans; ++i) {
    source += "<tspan>a</tspan>";
  }
  source += "</text></svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, NoParseError());
  if (!parsed.hasResult()) {
    return std::nullopt;
  }
  auto document = std::move(parsed).result();
  document.setCanvasSize(64, 64);
  document.setTime(1.0);

  svg::RendererTinySkia renderer;
  parse_allocations::Scope scope;
  renderer.draw(document);
  const Snapshot snapshot = scope.stop();

  // The animated value is only visible if the per-character lookup ran.
  const auto text = document.querySelector("#t")->cast<svg::SVGTextElement>();
  EXPECT_NEAR(ValueOrTestFailure(text.getStartPositionOfChar(0)).y, animated ? 30.0 : 20.0, 1e-3);
  return snapshot;
}

/// Expects that drawing with a long `dx` list allocates little more than with a one-value list.
/// Copying the list once per span allocates `kPositionedSpans` times its size, which grows with the
/// square of the document. The allowance is an eighth of that.
void ExpectPositionListsAreNotCopiedPerSpan(bool animated) {
  const auto oneValue = MeasurePositionedTextDraw(1, animated);
  const auto manyValues = MeasurePositionedTextDraw(kPositionedSpans, animated);
  ASSERT_THAT(oneValue, testing::Optional(testing::_));
  ASSERT_THAT(manyValues, testing::Optional(testing::_));
  PrintSnapshot(animated ? "animated_text_dx_1" : "text_dx_1", *oneValue);
  PrintSnapshot(animated ? "animated_text_dx_many" : "text_dx_many", *manyValues);

  constexpr std::uint64_t kListBytes = kPositionedSpans * sizeof(Lengthd);
  EXPECT_LE(manyValues->allocationBytes,
            oneValue->allocationBytes + kPositionedSpans * kListBytes / 8);
}

TEST(SvgParseAllocationTest, TextPositionListsAreNotCopiedPerSpan) {
  ExpectPositionListsAreNotCopiedPerSpan(/*animated=*/false);
}

TEST(SvgParseAllocationTest, AnimatedTextPositionListsAreNotCopiedPerCharacter) {
  ExpectPositionListsAreNotCopiedPerSpan(/*animated=*/true);
}

/// Numbers of values in two filter lists that are over every list limit, of at most 4096 values.
constexpr std::size_t kShortFilterList = 5'000;
constexpr std::size_t kLongFilterList = 100'000;

/// Number of primitives that fills a filter graph.
constexpr std::size_t kFullFilterGraph = 32;

/// A filter with an authored list, and optionally an animation. The views refer to string literals.
struct FilterListCase {
  std::string_view name;       //!< Label.
  std::string prefix;          //!< Primitives up to the list value.
  std::string_view suffix;     //!< Primitives after the list value.
  std::string_view animation;  //!< Animation of the element `p` that holds the list.
};

/// Measures the first draw of an element filtered by \p item with \p count zeros in its list.
std::optional<Snapshot> MeasureFilterListDraw(const FilterListCase& item, std::size_t count) {
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><filter id='f'>" + item.prefix;
  for (std::size_t i = 0; i < count; ++i) {
    source += "0 ";
  }
  source += std::string(item.suffix) + "</filter><rect width='9' height='9' filter='url(#f)'/>" +
            std::string(item.animation) + "</svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, NoParseError());
  if (!parsed.hasResult()) {
    return std::nullopt;
  }
  auto document = std::move(parsed).result();
  document.setCanvasSize(64, 64);
  document.setTime(0.5);

  svg::RendererTinySkia renderer;
  parse_allocations::Scope scope;
  renderer.draw(document);
  return scope.stop();
}

std::vector<FilterListCase> FilterListCases() {
  const std::string matrix = "<feColorMatrix id='p' values='";
  const std::string table = "<feComponentTransfer><feFuncR id='p' type='table' tableValues='";
  const std::string kernel = "<feConvolveMatrix id='p' order='1' kernelMatrix='";
  std::string fullGraph;
  for (std::size_t i = 0; i < kFullFilterGraph; ++i) {
    fullGraph += "<feOffset/>";
  }
  constexpr std::string_view kEnd = "'/>";
  constexpr std::string_view kTableEnd = "'/></feComponentTransfer>";
  return {
      {"matrix", matrix, kEnd, ""},
      {"matrix_replaced", matrix, kEnd,
       "<set href='#p' attributeName='values' to='1 0 0 0 0 0 1 0 0 0 0 0 1 0 0 0 0 0 1 0' "
       "dur='1s'/>"},
      {"matrix_other_animated", matrix, kEnd,
       "<set href='#p' attributeName='type' to='saturate' dur='1s'/>"},
      {"table", table, kTableEnd, ""},
      {"table_replaced", table, kTableEnd,
       "<set href='#p' attributeName='tableValues' to='0 1' dur='1s'/>"},
      {"table_other_animated", table, kTableEnd,
       "<set href='#p' attributeName='slope' to='2' dur='1s'/>"},
      {"kernel", kernel, kEnd, ""},
      {"kernel_replaced", kernel, kEnd,
       "<set href='#p' attributeName='kernelMatrix' to='1' dur='1s'/>"},
      {"kernel_other_animated", kernel, kEnd,
       "<set href='#p' attributeName='bias' to='0.5' dur='1s'/>"},
      {"kernel_after_full_graph", fullGraph + kernel, kEnd, ""},
  };
}

// A filter list over its limit is rejected or replaced without being copied, so drawing allocates
// no more for a far longer one.
TEST(SvgParseAllocationTest, FilterListsOverTheLimitAreNotCopied) {
  for (const FilterListCase& item : FilterListCases()) {
    SCOPED_TRACE(item.name);
    const auto shorter = MeasureFilterListDraw(item, kShortFilterList);
    const auto longer = MeasureFilterListDraw(item, kLongFilterList);
    ASSERT_THAT(shorter, testing::Optional(testing::_));
    ASSERT_THAT(longer, testing::Optional(testing::_));
    PrintSnapshot(std::string("filter_list_short_") + std::string(item.name), *shorter);
    PrintSnapshot(std::string("filter_list_long_") + std::string(item.name), *longer);
    EXPECT_LE(longer->allocationBytes,
              shorter->allocationBytes + kLongFilterList * sizeof(double) / 8);
  }
}

TEST(SvgParseAllocationTest, RepeatedAttributes) {
  const std::string source = RepeatedAttributesSvg();
  std::string error;
  const std::optional<Snapshot> snapshot = MeasureParse(source, error);
  ASSERT_TRUE(snapshot.has_value()) << error;
  PrintSnapshot("repeated_attributes", *snapshot);
  ExpectWithinBudget(*snapshot, kRepeatedAttributesBudget);
}

TEST(SvgParseAllocationTest, DonnerSplash) {
  const std::optional<std::string> source = ReadFile("donner_splash.svg");
  ASSERT_TRUE(source.has_value()) << "donner_splash.svg not found in runfiles";
  ASSERT_FALSE(source->empty());

  std::string error;
  const std::optional<Snapshot> snapshot = MeasureParse(*source, error);
  ASSERT_TRUE(snapshot.has_value()) << error;
  PrintSnapshot("donner_splash", *snapshot);
  ExpectWithinBudget(*snapshot, kDonnerSplashBudget);
}

}  // namespace
}  // namespace donner::benchmarks
