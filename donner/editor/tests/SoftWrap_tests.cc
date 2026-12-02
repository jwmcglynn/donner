#include "donner/editor/SoftWrap.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <vector>

namespace donner::editor {
namespace {

MATCHER_P2(SoftWrapSegmentIs, expectedIndentColumns, expectedContinuation, "") {
  return testing::ExplainMatchResult(
      testing::AllOf(testing::Field("indentColumns", &SoftWrapSegment::indentColumns,
                                    testing::Eq(expectedIndentColumns)),
                     testing::Field("continuation", &SoftWrapSegment::continuation,
                                    testing::Eq(expectedContinuation))),
      arg, result_listener);
}

TEST(SoftWrapTest, AlignsXmlAttributeContinuationAfterElementName) {
  constexpr std::string_view line = R"(  <rect id="target" x="10" y="20" width="30" height="40"/>)";

  EXPECT_EQ(ComputeXmlContinuationIndent(line), 8);

  const std::vector<SoftWrapSegment> segments = ComputeSoftWrapSegments(line, 30);
  ASSERT_GE(segments.size(), 2u);
  EXPECT_THAT(segments[0], SoftWrapSegmentIs(0, false));
  EXPECT_THAT(segments[1], SoftWrapSegmentIs(8, true));
}

TEST(SoftWrapTest, UsesPreviousLineIndentForNonElementText) {
  constexpr std::string_view line = "    text that should wrap near a word boundary";

  EXPECT_EQ(ComputeXmlContinuationIndent(line), 4);

  const std::vector<SoftWrapSegment> segments = ComputeSoftWrapSegments(line, 22);
  ASSERT_GE(segments.size(), 2u);
  EXPECT_THAT(segments[1], SoftWrapSegmentIs(4, true));
}

TEST(SoftWrapTest, EmptyLineStillProducesOneVisualRow) {
  EXPECT_EQ(ComputeSoftWrapSegments("", 20), (std::vector<SoftWrapSegment>{SoftWrapSegment{}}));
}

TEST(SoftWrapTest, XmlContinuationIndentFallsBackForSpecialTagsAndBareOpen) {
  EXPECT_EQ(ComputeXmlContinuationIndent("\t</g>"), 2);
  EXPECT_EQ(ComputeXmlContinuationIndent("  <!-- comment -->"), 2);
  EXPECT_EQ(ComputeXmlContinuationIndent("  <?xml version=\"1.0\"?>"), 2);
  EXPECT_EQ(ComputeXmlContinuationIndent("<"), 0);
}

TEST(SoftWrapTest, SegmentsBreakOnTabsAndForceLongUnbrokenRuns) {
  const std::vector<SoftWrapSegment> tabBreak =
      ComputeSoftWrapSegments("alpha\tbeta gamma delta", 16);
  ASSERT_GE(tabBreak.size(), 2u);
  EXPECT_EQ(tabBreak[0].endColumn, 10);
  EXPECT_EQ(tabBreak[1].startColumn, 11);

  const std::vector<SoftWrapSegment> unbroken =
      ComputeSoftWrapSegments("abcdefghijklmnopqrstuvwxyz", 12);
  ASSERT_GE(unbroken.size(), 2u);
  EXPECT_EQ(unbroken[0].startColumn, 0);
  EXPECT_EQ(unbroken[0].endColumn, 12);
  EXPECT_TRUE(unbroken[1].continuation);
}

TEST(SoftWrapTest, SegmentsUseVisualColumnsForMultibyteUtf8Lines) {
  // Twelve two-byte characters occupy 24 bytes but only 12 visual columns, so they fit on one row.
  std::string twelveAccented;
  for (int i = 0; i < 12; ++i) {
    twelveAccented += "\xC3\xA9";
  }
  const std::vector<SoftWrapSegment> singleRow = ComputeSoftWrapSegments(twelveAccented, 12);
  ASSERT_THAT(singleRow.size(), testing::Eq(1u));
  EXPECT_THAT(singleRow[0].startColumn, testing::Eq(0));
  EXPECT_THAT(singleRow[0].endColumn, testing::Eq(12));

  // Sixteen two-byte characters wrap at column 12 rather than byte 12.
  std::string sixteenAccented = twelveAccented;
  for (int i = 0; i < 4; ++i) {
    sixteenAccented += "\xC3\xA9";
  }
  const std::vector<SoftWrapSegment> wrapped = ComputeSoftWrapSegments(sixteenAccented, 12);
  ASSERT_THAT(wrapped.size(), testing::Eq(2u));
  EXPECT_THAT(wrapped[0].startColumn, testing::Eq(0));
  EXPECT_THAT(wrapped[0].endColumn, testing::Eq(12));
  EXPECT_THAT(wrapped[1].startColumn, testing::Eq(12));
  EXPECT_THAT(wrapped[1].endColumn, testing::Eq(16));

  // Tab expansion respects the caller's tabSize for both segment columns and continuation indents.
  const std::vector<SoftWrapSegment> tabTwo =
      ComputeSoftWrapSegments("alpha\tbeta gamma", 12, /*tabSize=*/2);
  ASSERT_THAT(tabTwo.size(), testing::Eq(2u));
  EXPECT_THAT(tabTwo[0].startColumn, testing::Eq(0));
  EXPECT_THAT(tabTwo[0].endColumn, testing::Eq(10));
  EXPECT_THAT(tabTwo[1].startColumn, testing::Eq(11));
  EXPECT_THAT(tabTwo[1].endColumn, testing::Eq(16));
  EXPECT_THAT(ComputeXmlContinuationIndent("\t<rect\tx=\"1\"/>", /*tabSize=*/4), testing::Eq(12));

  // Truncated and stray UTF-8 bytes advance safely by single columns without swallowing ASCII.
  const std::vector<SoftWrapSegment> malformed = ComputeSoftWrapSegments(
      "\xE2\x80"
      "abcdefghijklm",
      12);
  ASSERT_THAT(malformed.size(), testing::Eq(2u));
  EXPECT_THAT(malformed[0].startColumn, testing::Eq(0));
  EXPECT_THAT(malformed[0].endColumn, testing::Eq(12));
  EXPECT_THAT(malformed[1].startColumn, testing::Eq(12));
  EXPECT_THAT(malformed[1].endColumn, testing::Eq(14));
}

}  // namespace
}  // namespace donner::editor
