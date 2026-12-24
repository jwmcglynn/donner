#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "donner/base/RcString.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLIncrementalParser.h"
#include "donner/base/xml/XMLParser.h"

using testing::HasSubstr;

namespace donner::xml {
namespace {

XMLDocument ParseWithOptions(std::string_view source, const XMLParser::Options& options) {
  ParseResult<XMLDocument> parsed = XMLParser::Parse(source, options);
  EXPECT_FALSE(parsed.hasError());
  return std::move(parsed.result());
}

/// Parse one opening tag under an explicit input ceiling, leaving every other limit at its default.
ParseResult<XMLDocument> ParseOpeningTagWithInputLimit(std::string_view openingTag,
                                                       std::size_t maximumInputSize) {
  XMLParser::Options options;
  options.maximumInputSize = maximumInputSize;
  return XMLIncrementalParser::ParseOpeningTag(openingTag, options);
}

MATCHER_P2(ParsedElementAttributeIs, attributeName, valueMatcher,
           "parses into an element whose attribute '" + std::string(attributeName) + "' " +
               testing::DescribeMatcher<std::optional<RcString>>(valueMatcher, negation)) {
  if (arg.hasError()) {
    *result_listener << "parse failed with " << arg.error();
    return false;
  }

  const std::optional<XMLNode> element = arg.result().root().firstChild();
  if (!element.has_value()) {
    *result_listener << "parsed document has no child node";
    return false;
  }

  return testing::ExplainMatchResult(valueMatcher, element->getAttribute(attributeName),
                                     result_listener);
}

/// Sweep the caller-supplied input ceiling above, at, and below the opening tag's own byte count.
void ExpectOpeningTagInputLimitBoundary(std::string_view openingTag) {
  SCOPED_TRACE(testing::Message() << "opening tag " << openingTag << " (" << openingTag.size()
                                  << " bytes)");
  {
    SCOPED_TRACE("ceiling above the input size");
    EXPECT_THAT(ParseOpeningTagWithInputLimit(openingTag, openingTag.size() + 4),
                ParsedElementAttributeIs("a", testing::Optional(RcString("1"))));
  }
  {
    SCOPED_TRACE("ceiling equal to the input size");
    EXPECT_THAT(ParseOpeningTagWithInputLimit(openingTag, openingTag.size()),
                ParsedElementAttributeIs("a", testing::Optional(RcString("1"))));
  }
  {
    SCOPED_TRACE("ceiling below the input size");
    EXPECT_THAT(ParseOpeningTagWithInputLimit(openingTag, openingTag.size() - 1),
                ParseErrorIs("XML source exceeds maximum input size"));
  }
}

TEST(XMLIncrementalLimits, RawInputFragmentEntryPointsRejectMalformedBytes) {
  EXPECT_THAT(XMLIncrementalParser::ParseAttribute("a='\x80'"),
              ParseErrorIs(HasSubstr("Invalid UTF-8")));
  EXPECT_THAT(XMLIncrementalParser::ParseOpeningTag("<node a='\x80'>"),
              ParseErrorIs(HasSubstr("Invalid UTF-8")));
  EXPECT_THAT(XMLIncrementalParser::ParsePcdata("\x80"), ParseErrorIs(HasSubstr("Invalid UTF-8")));
  EXPECT_THAT(XMLIncrementalParser::ParseTextLikeNode("<!--\x80-->"),
              ParseErrorIs(HasSubstr("Invalid UTF-8")));
  EXPECT_THAT(XMLIncrementalParser::ParseElement("<node>\x80</node>"),
              ParseErrorIs(HasSubstr("Invalid UTF-8")));
}

TEST(XMLIncrementalLimits, RawInputOpeningTagRespectsCallerLimitBeforeValidation) {
  const std::string valid = "<node a='\xC3\xA9'>";
  EXPECT_THAT(ParseOpeningTagWithInputLimit(valid, valid.size()), NoParseError());
  const std::string invalid = "<node a='\x80'>";
  EXPECT_THAT(ParseOpeningTagWithInputLimit(invalid, invalid.size()),
              ParseErrorIs(HasSubstr("Invalid UTF-8")));
  EXPECT_THAT(ParseOpeningTagWithInputLimit(invalid, invalid.size() - 1),
              ParseErrorIs("XML source exceeds maximum input size"));
}

TEST(XMLIncrementalLimits, ParsedAttributeLimitRejectsOpeningTagGrowthTransactionally) {
  XMLParser::Options options;
  options.maxElements = 2;
  options.maxNestingDepth = 2;
  options.maxTotalAttributes = 3;
  XMLDocument document = ParseWithOptions(R"(<root a="1"><child b="2"/></root>)", options);

  std::size_t insertion = document.source().find("/>", document.source().find("<child"));
  ASSERT_NE(insertion, std::string_view::npos);
  ApplySourceEditResult accepted = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertion), FileOffset::Offset(insertion)},
      .replacement = R"( c="3")",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);

  insertion = document.source().find("/>", document.source().find("<child"));
  const std::string sourceBefore(document.source());
  const std::uint64_t versionBefore = document.sourceVersion();
  ApplySourceEditResult rejected = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertion), FileOffset::Offset(insertion)},
      .replacement = R"( d="4")",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, HasSubstr("total-attribute limit"));
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
}

TEST(XMLIncrementalLimits, ParsedNodeLimitRejectsSubtreeGrowthTransactionally) {
  XMLParser::Options options;
  options.maxElements = 4;
  options.maxNestingDepth = 4;
  XMLDocument document = ParseWithOptions(R"(<root><host/></root>)", options);

  const std::string_view initialHost = R"(<host/>)";
  std::size_t editStart = document.source().find(initialHost);
  ASSERT_NE(editStart, std::string_view::npos);
  ApplySourceEditResult accepted = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + initialHost.size())},
      .replacement = R"(<host><child/></host>)",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);

  const std::size_t insertion = document.source().find("</host>");
  ASSERT_NE(insertion, std::string_view::npos);
  const std::string sourceBefore(document.source());
  const std::uint64_t versionBefore = document.sourceVersion();
  ApplySourceEditResult rejected = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertion), FileOffset::Offset(insertion)},
      .replacement = "<extra/><too/>",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, HasSubstr("tree-node limit"));
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
}

TEST(XMLIncrementalLimits, ParsedDepthLimitRejectsSubtreeGrowthTransactionally) {
  XMLParser::Options options;
  options.maxElements = 8;
  options.maxNestingDepth = 3;
  XMLDocument document = ParseWithOptions(R"(<root><host/></root>)", options);

  const std::string_view initialHost = R"(<host/>)";
  std::size_t editStart = document.source().find(initialHost);
  ASSERT_NE(editStart, std::string_view::npos);
  ApplySourceEditResult accepted = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + initialHost.size())},
      .replacement = R"(<host><level/></host>)",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);

  const std::string_view level = R"(<level/>)";
  editStart = document.source().find(level);
  ASSERT_NE(editStart, std::string_view::npos);
  const std::string sourceBefore(document.source());
  const std::uint64_t versionBefore = document.sourceVersion();
  ApplySourceEditResult rejected = document.applySourceEdit(XMLEditIntent{
      .range =
          SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editStart + level.size())},
      .replacement = R"(<level><too/></level>)",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, HasSubstr("tree-depth limit"));
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
}

TEST(XMLIncrementalLimits, ParsedAttributeLimitRejectsSubtreeGrowthTransactionally) {
  XMLParser::Options options;
  options.maxTotalAttributes = 6;
  XMLDocument document =
      ParseWithOptions(R"(<root a="1"><host id="h"><child id="c" x="1"/></host></root>)", options);

  const std::string_view initial = R"(<child id="c" x="1"/>)";
  std::size_t editStart = document.source().find(initial);
  ASSERT_NE(editStart, std::string_view::npos);
  ApplySourceEditResult accepted = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + initial.size())},
      .replacement = R"(<child id="c" x="1"/><new id="n" y="1"/>)",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);

  const std::string_view current = R"(<child id="c" x="1"/><new id="n" y="1"/>)";
  editStart = document.source().find(current);
  ASSERT_NE(editStart, std::string_view::npos);
  const std::string sourceBefore(document.source());
  const std::uint64_t versionBefore = document.sourceVersion();
  ApplySourceEditResult rejected = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + current.size())},
      .replacement = R"(<child id="c" x="1"/><new id="n" y="1"/><extra id="e"/>)",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, HasSubstr("total-attribute limit"));
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
}

TEST(XMLIncrementalLimits, OpeningTagInputLimitBoundsOrdinaryTag) {
  ExpectOpeningTagInputLimitBoundary(R"(<rect a="1">)");
}

TEST(XMLIncrementalLimits, OpeningTagInputLimitBoundsSelfClosingTag) {
  ExpectOpeningTagInputLimitBoundary(R"(<rect a="1"/>)");
}

TEST(XMLIncrementalLimits, OpeningTagInputLimitRejectsOversizedInput) {
  std::string oversized = R"(<rect a=")";
  oversized.append(64 * 1024, 'x');
  oversized.append(R"(">)");

  EXPECT_THAT(ParseOpeningTagWithInputLimit(oversized, 32),
              ParseErrorIs("XML source exceeds maximum input size"));
}

TEST(XMLIncrementalLimits, OpeningTagInputLimitDoesNotWrapAtMaximumCeiling) {
  EXPECT_THAT(
      ParseOpeningTagWithInputLimit(R"(<rect a="1">)", std::numeric_limits<std::size_t>::max()),
      ParsedElementAttributeIs("a", testing::Optional(RcString("1"))));
}

TEST(XMLIncrementalLimits, OpeningTagInputLimitKeepsParserDiagnosticsForBoundedMalformedTags) {
  EXPECT_THAT(ParseOpeningTagWithInputLimit("<rect", 64),
              ParseErrorIs("Opening tag is missing '>'"));
  EXPECT_THAT(ParseOpeningTagWithInputLimit("<rect a>", 64),
              ParseErrorIs("Attribute name without value, expected '=' followed by a string"));
}

TEST(XMLIncrementalLimits, OpeningTagInputLimitPreservesOtherCallerLimits) {
  XMLParser::Options attributesPerElement;
  attributesPerElement.maximumInputSize = 64;
  attributesPerElement.maxAttributesPerElement = 1;
  EXPECT_THAT(XMLIncrementalParser::ParseOpeningTag(R"(<rect a="1" b="2">)", attributesPerElement),
              ParseErrorIs("Maximum attributes-per-element count exceeded"));

  XMLParser::Options totalAttributes;
  totalAttributes.maximumInputSize = 64;
  totalAttributes.maxTotalAttributes = 1;
  EXPECT_THAT(XMLIncrementalParser::ParseOpeningTag(R"(<rect a="1" b="2">)", totalAttributes),
              ParseErrorIs("Maximum total attribute count exceeded"));
}

TEST(XMLIncrementalLimits, ParsedPerElementAttributeLimitRejectsGrowthTransactionally) {
  XMLParser::Options options;
  options.maxAttributesPerElement = 2;
  XMLDocument document = ParseWithOptions(R"(<root a="1"><child/></root>)", options);

  const std::string_view marker = R"(a="1")";
  const std::size_t insertPos = document.source().find(marker) + marker.size();
  const std::string sourceBefore(document.source());
  const std::uint64_t versionBefore = document.sourceVersion();

  ApplySourceEditResult rejected = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertPos), FileOffset::Offset(insertPos)},
      .replacement = R"( b="2" c="3")",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, HasSubstr("attribute"));
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
}

TEST(XMLIncrementalLimits, DefaultPerElementAttributeLimitRejectsEditTransactionally) {
  XMLDocument document = ParseWithOptions(R"(<root keep="1"><child/></root>)", {});

  const std::string_view marker = R"(keep="1")";
  const std::size_t insertPos = document.source().find(marker) + marker.size();
  const std::string sourceBefore(document.source());
  const std::uint64_t versionBefore = document.sourceVersion();

  std::string extraAttrs;
  extraAttrs.reserve(1005 * 10);
  for (int i = 0; i < 1005; ++i) {
    extraAttrs += " a" + std::to_string(i) + R"(="1")";
  }

  ApplySourceEditResult rejected = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertPos), FileOffset::Offset(insertPos)},
      .replacement = extraAttrs,
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
  ASSERT_TRUE(document.root().firstChild().has_value());
  ASSERT_TRUE(document.root().firstChild()->firstChild().has_value());
  EXPECT_EQ(document.root().firstChild()->firstChild()->tagName(), XMLQualifiedNameRef("child"));
}

}  // namespace

/// All views refer to string literals, or to a string that outlives the case.
struct RefusedEditCase {
  std::string_view name;
  std::string_view replacement;  ///< Replaces `<b/>`.
  bool limitExceeded;            ///< Expected in the result.
  bool applied;                  ///< Expected in the result.
};

TEST(XMLIncrementalLimits, ResultTellsWhetherALimitRefusedTheEdit) {
  constexpr std::string_view kTarget = "<b/>";
  const std::string longComment = "<!--" + std::string(200, 'x') + "-->";
  XMLParser::Options options;
  options.maximumInputSize = 100;
  options.maxElements = 5;
  options.maxNestingDepth = 3;
  options.maxAttributesPerElement = 2;
  options.maxTotalAttributes = 3;
  for (const RefusedEditCase& test : {
           RefusedEditCase{"fits", "<b/><c/>", false, true},
           RefusedEditCase{"malformed", "<b", false, true},
           RefusedEditCase{"nodes", "<b/><c/><d/><e/>", true, false},
           // The result has 5 nodes, but this document also keeps the replaced one.
           RefusedEditCase{"nodes with the replaced one", "<b/><c/><d/>", false, false},
           RefusedEditCase{"depth", "<b><c><d/></c></b>", true, false},
           RefusedEditCase{"attributes of an element", "<b x='1' y='1' z='1'/>", true, false},
           RefusedEditCase{"attributes", "<b x='1' y='1'/><c x='1' y='1'/>", true, false},
           RefusedEditCase{"input size", longComment, true, false},
       }) {
    SCOPED_TRACE(test.name);
    XMLDocument document = ParseWithOptions("<root><a/><b/></root>", options);
    const std::string source(document.source());
    const std::size_t start = source.find(kTarget);

    const ApplySourceEditResult result = document.applySourceEdit(XMLEditIntent{
        .range = {FileOffset::Offset(start), FileOffset::Offset(start + kTarget.size())},
        .replacement = test.replacement,
        .sourceVersion = document.sourceVersion(),
    });

    EXPECT_EQ(result.limitExceeded, test.limitExceeded);
    EXPECT_EQ(result.applied, test.applied);
    if (!test.applied) {
      EXPECT_THAT(result.diagnostic, testing::Ne(std::nullopt));
      EXPECT_EQ(document.source(), source);
    }
  }

  XMLDocument document = ParseWithOptions("<root><a/><b/></root>", options);
  const ApplySourceEditResult stale = document.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(0), FileOffset::Offset(0)},
      .replacement = "",
      .sourceVersion = document.sourceVersion() + 1,
  });
  EXPECT_FALSE(stale.applied);
  EXPECT_FALSE(stale.limitExceeded);
}

}  // namespace donner::xml
