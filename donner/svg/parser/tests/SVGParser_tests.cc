#include "donner/svg/parser/SVGParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <ostream>
#include <string>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/XMLSourceStore.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/svg/SVGAElement.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGFEImageElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGTextPathElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/DescriptiveTextComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/renderer/RendererUtils.h"

using testing::AllOf;
using testing::ElementsAre;

MATCHER_P3(ParseWarningIs, line, offset, errorMessageMatcher, "") {
  if (arg.range.start.lineInfo) {
    return testing::ExplainMatchResult(errorMessageMatcher, arg.reason, result_listener) &&
           arg.range.start.lineInfo->offsetOnLine == offset &&
           arg.range.start.lineInfo->line == line;
  }

  return testing::ExplainMatchResult(errorMessageMatcher, arg.reason, result_listener) &&
         line == 0 && arg.range.start.offset == offset;
}

// TODO: Add an ErrorHighlightsText matcher

namespace donner::svg::parser {

TEST(SVGParser, Simple) {
  const std::string_view simpleXml(
      R"(<svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
          </svg>)");

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(simpleXml, warnings), NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
}

TEST(SVGParser, RawInputMetadataAcceptanceRequiresValidUtf8XmlCharacters) {
  const std::array<std::pair<std::string, bool>, 10> values{{{"ASCII", true},
                                                             {"\xC3\xA9\xF0\x9F\x99\x82", true},
                                                             {"\x80", false},
                                                             {"\xC0\xAF", false},
                                                             {"\xE2\x82", false},
                                                             {"\xED\xA0\x80", false},
                                                             {"\xF4\x90\x80\x80", false},
                                                             {"\x0B", false},
                                                             {"\xEF\xBF\xBE", false},
                                                             {std::string(1, '\0'), false}}};
  for (size_t index = 0; index < values.size(); ++index) {
    SCOPED_TRACE(index);
    const auto& [value, accepted] = values[index];
    ParseWarningSink warnings;
    const auto result = SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg'><metadata>" + value + "</metadata></svg>",
        warnings);
    EXPECT_EQ(result.hasResult(), accepted);
    EXPECT_EQ(result.hasError(), !accepted);
  }
}

TEST(SVGParser, Svgz) {
  // gzip-compressed "<svg xmlns='http://www.w3.org/2000/svg'></svg>"
  static const uint8_t kGzipData[] = {
      0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03, 0xb3, 0x29, 0x2e,
      0x4b, 0x57, 0xa8, 0xc8, 0xcd, 0xc9, 0x2b, 0xb6, 0x55, 0xcf, 0x28, 0x29, 0x29,
      0xb0, 0xd2, 0xd7, 0x2f, 0x2f, 0x2f, 0xd7, 0x2b, 0x37, 0xd6, 0xcb, 0x2f, 0x4a,
      0xd7, 0x37, 0x32, 0x30, 0x30, 0xd0, 0x07, 0xaa, 0x50, 0xb7, 0xb3, 0x01, 0x51,
      0x76, 0x00, 0xf7, 0xa3, 0x84, 0x65, 0x2e, 0x00, 0x00, 0x00};
  const std::string_view gzipStr(reinterpret_cast<const char*>(kGzipData), sizeof(kGzipData));

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(gzipStr, warnings), NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
}

TEST(SVGParser, RejectsInputLargerThanConfiguredLimit) {
  SVGParser::Options options;
  options.maximumInputSize = 64;

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(std::string(65, ' '), warnings, options),
              ParseErrorIs(testing::HasSubstr("maximum input size")));
}

TEST(SVGParser, RejectsSvgzWhoseExpandedSizeExceedsConfiguredLimit) {
  // 128 repeated 'A' bytes compressed with gzip -n. The compressed input is 24 bytes.
  static const uint8_t kGzipData[] = {
      0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x73, 0x74,
      0x1c, 0x58, 0x00, 0x00, 0xde, 0x8a, 0x18, 0x04, 0x80, 0x00, 0x00, 0x00,
  };
  SVGParser::Options options;
  options.maximumInputSize = 64;

  ParseWarningSink warnings;
  const std::string_view gzipStr(reinterpret_cast<const char*>(kGzipData), sizeof(kGzipData));
  EXPECT_THAT(SVGParser::ParseSVG(gzipStr, warnings, options),
              ParseErrorIs(testing::HasSubstr("maximum decompressed size")));
}

TEST(SVGParser, WithoutNamespace) {
  const std::string_view simpleXml("<svg></svg>");

  ParseWarningSink warnings;
  EXPECT_THAT(
      SVGParser::ParseSVG(simpleXml, warnings),
      ParseErrorIs("<svg> has an empty namespace URI. Expected 'http://www.w3.org/2000/svg'"));

  EXPECT_THAT(warnings.warnings(), ElementsAre());
}

TEST(SVGParser, WithoutNamespaceInline) {
  const std::string_view simpleXml("<svg></svg>");

  SVGParser::Options options;
  options.parseAsInlineSVG = true;

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(simpleXml, warnings, options), NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
}

TEST(SVGParser, Style) {
  const std::string_view simpleXml(
      R"(<svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
           <rect x="5" y="5" width="90" height="90" stroke="red" />
           <rect x="10" y="10" width="80" height="80" fill="green" />
         </svg>)");

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(simpleXml, warnings), NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
}

// Imports that are diagnosed and ignored at parse time (here, ones with an invalid condition)
// report their warnings at the import's position in the SVG document source.
constexpr std::string_view kIgnoredImport =
    "Invalid CSS @import supports() condition; this import is ignored";

TEST(SVGParser, CssImportWarningUsesDocumentSourceOffset) {
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg'><style>\n "
      "@import 'hidden.css' supports(!); rect { fill: green; }</style><rect/></svg>";
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(source, warnings), NoParseError());
  ASSERT_THAT(warnings.warnings(), testing::SizeIs(1));
  EXPECT_THAT(warnings.warnings()[0].severity, testing::Eq(DiagnosticSeverity::Warning));
  EXPECT_THAT(warnings.warnings()[0].reason, testing::Eq(kIgnoredImport));
  EXPECT_THAT(warnings.warnings()[0].range.start.offset, testing::Eq(source.find("@import")));
  EXPECT_THAT(warnings.warnings()[0], ParseWarningIs(2, 1, testing::Eq(kIgnoredImport)));
}

TEST(SVGParser, CssImportWarningsMapTextCdataAndSplitKeywords) {
  const std::array<std::string_view, 4> bodies = {
      "  @import 'hidden.css' supports(!); rect { fill: green; }",
      "<![CDATA[@import 'hidden.css' supports(!); rect { fill: green; }]]>",
      " \n <![CDATA[@import 'hidden.css' supports(!); rect { fill: green; }]]>",
      "  @<![CDATA[import 'hidden.css' supports(!); rect { fill: green; }]]>"};
  for (const std::string_view body : bodies) {
    SCOPED_TRACE(body);
    const std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><style>" +
                               std::string(body) + "</style><rect/></svg>";
    ParseWarningSink warnings;
    EXPECT_THAT(SVGParser::ParseSVG(source, warnings), NoParseError());
    ASSERT_THAT(warnings.warnings(), testing::SizeIs(1));
    EXPECT_THAT(warnings.warnings().front().range.start.offset, testing::Eq(source.find('@')));
    EXPECT_THAT(warnings.warnings().front().range.end.offset, testing::Eq(source.find('@')));
  }
}

TEST(SVGParser, CssImportSourceOffsetCountsUtf8Bytes) {
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg'><style>/* \xc3\xa9 */ @import 'hidden.css' "
      "supports(!);"
      "rect { fill: green; }</style><rect/></svg>";
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(source, warnings), NoParseError());
  ASSERT_THAT(warnings.warnings(), testing::SizeIs(1));
  EXPECT_THAT(warnings.warnings().front().range.start.offset, testing::Eq(source.find("@import")));
  EXPECT_THAT(
      warnings.warnings().front(),
      ParseWarningIs(1, source.find("@import"), testing::HasSubstr("supports() condition")));
}

TEST(SVGParser, SourceLessCssImportWarningKeepsCssLocalOffset) {
  xml::XMLDocument xmlDocument;
  auto svg = xml::XMLNode::CreateElementNode(xmlDocument, "svg");
  svg.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  xmlDocument.root().appendChild(svg);
  auto style = xml::XMLNode::CreateElementNode(xmlDocument, "style");
  svg.appendChild(style);
  auto data = xml::XMLNode::CreateDataNode(xmlDocument, "  @import 'hidden.css' supports(!);");
  style.appendChild(data);
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseXMLDocument(std::move(xmlDocument), warnings), NoParseError());
  ASSERT_THAT(warnings.warnings(), testing::SizeIs(1));
  EXPECT_THAT(warnings.warnings().front().range.start.offset, testing::Eq(2u));
  EXPECT_THAT(warnings.warnings().front().range.start.lineInfo, testing::Eq(std::nullopt));
}

TEST(SVGParser, CssImportAfterUnmappedChunkBoundaryKeepsCssLocalOffset) {
  // The entity makes the second chunk's source length differ from its decoded value, so only the
  // CDATA chunk is mapped. The import starts exactly where that mapped chunk ends, which is not
  // the end of the stylesheet, so it must not be mapped to the end of the CDATA content.
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg'><style><![CDATA[/*x*/]]>@import 'hidden.css' "
      "supports(!); "
      "/* &amp; */</style><rect/></svg>";
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(source, warnings), NoParseError());
  ASSERT_THAT(warnings.warnings(), testing::SizeIs(1));
  EXPECT_THAT(warnings.warnings().front().range.start.offset,
              testing::Eq(std::string_view("/*x*/").size()));
  EXPECT_THAT(warnings.warnings().front().range.start.lineInfo, testing::Eq(std::nullopt));
}

TEST(SVGParser, StylesheetPointMappingUsesSegmentEndOnlyAtStylesheetEnd) {
  components::StylesheetSourceMap trailingUnmapped;
  trailingUnmapped.addSegment(0, 3, FileOffset::Offset(100));
  trailingUnmapped.setCssLength(10);
  EXPECT_THAT(trailingUnmapped.mapPointToDocumentSource(FileOffset::Offset(3)),
              testing::Eq(std::nullopt));

  components::StylesheetSourceMap fullyMapped;
  fullyMapped.addSegment(0, 3, FileOffset::Offset(100));
  fullyMapped.setCssLength(3);
  EXPECT_THAT(fullyMapped.mapPointToDocumentSource(FileOffset::Offset(3)),
              testing::Eq(FileOffset::Offset(103)));
}

TEST(SVGParser, CssImportWarningRefusalFlagsSurviveSourceMapping) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><style>";
  for (std::size_t i = 0; i <= ParseWarningSink::kMaximumWarnings; ++i) {
    source += "@import 'hidden.css' supports(!);";
  }
  source += "rect { fill: green; }</style><rect/></svg>";
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(source, warnings), NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::SizeIs(ParseWarningSink::kMaximumWarnings));
  EXPECT_THAT(warnings.resourceLimitExceeded(), testing::IsTrue());
  EXPECT_LE(warnings.warningBytes(), ParseWarningSink::kMaximumWarningBytes);
}

TEST(SVGParser, CssImportDiagnosticsDoNotBypassStylesheetPayloadAdmission) {
  constexpr std::string_view source =
      "<svg xmlns='http://www.w3.org/2000/svg'><style>"
      "@import 'hidden.css' supports(!); rect { fill: green; }</style></svg>";
  SVGParser::Options options;
  options.maximumParsedPayloadSize = 4096;
  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings, options);
  ASSERT_THAT(result, NoParseError());
  const auto* budget =
      result.result().registry().ctx().find<components::ParsedPayloadResourceBudget>();
  ASSERT_THAT(budget, testing::NotNull());
  EXPECT_THAT(budget->securityStats().rejected, testing::IsTrue());
  EXPECT_THAT(warnings.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("parsed-payload budget"))));
  EXPECT_THAT(warnings.resourceLimitExceeded(), testing::IsFalse());
}

TEST(SVGParser, StylesheetPointMappingDoesNotChangeExistingRangeEndSemantics) {
  components::StylesheetSourceMap map;
  map.addSegment(0, 3, FileOffset::Offset(100));
  map.addSegment(3, 10, FileOffset::Offset(300));
  EXPECT_THAT(map.mapPointToDocumentSource(FileOffset::Offset(3)),
              testing::Eq(FileOffset::Offset(300)));
  EXPECT_THAT(map.mapToDocumentSource(SourceRange{FileOffset::Offset(0), FileOffset::Offset(3)}),
              testing::Eq(SourceRange{FileOffset::Offset(100), FileOffset::Offset(103)}));
}

TEST(SVGParser, StyleConcatenatesTextAndCDataButRejectsElementChildren) {
  const std::string_view styleXml(
      R"(<svg xmlns="http://www.w3.org/2000/svg">
           <style>
             rect { fill:
             <![CDATA[red;]]>
             }
           </style>
         </svg>)");
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(styleXml, warnings), NoParseError());

  const std::string_view badStyleXml(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style><rect/></style></svg>)");
  ParseWarningSink badWarnings;
  EXPECT_THAT(SVGParser::ParseSVG(badStyleXml, badWarnings),
              ParseErrorIs(testing::HasSubstr("Unexpected <style> element contents")));
}

TEST(SVGParser, TextContentElementsCollectTextAndChunkBoundaries) {
  const std::string_view textXml(
      R"(<svg xmlns="http://www.w3.org/2000/svg">
           <text>one<tspan>two<g/></tspan><a>three<g/></a>
             <textPath href="#path">four<g/></textPath>
           </text>
         </svg>)");

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(textXml, warnings), NoParseError());
}

TEST(SVGParser, UnsupportedNamespacesWarnAndContinueInsideSvg) {
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:other="http://example.test/other">
           <rect other:attr="value"/>
           <other:rect/>
         </svg>)");

  ParseWarningSink warnings;
  auto documentResult = SVGParser::ParseSVG(source, warnings);

  EXPECT_THAT(documentResult, NoParseError());
  EXPECT_THAT(warnings.warnings(),
              ElementsAre(AllOf(
                  testing::Field(&ParseDiagnostic::severity, DiagnosticSeverity::Warning),
                  ParseErrorIs("Retaining element <other:rect> with an unsupported namespace as "
                               "unknown. Expected '', found 'other'"))));
}

TEST(SVGParser, DeclaredForeignNamespaceAttributesAreRetainedWithoutDiagnostics) {
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:app="https://example.invalid/ns/app/0">
           <rect app:origin="1 2" width="4" height="4"/>
         </svg>)");

  ParseWarningSink warnings;
  auto documentResult = SVGParser::ParseSVG(source, warnings);
  ASSERT_THAT(documentResult, NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
  const SVGElement rect = documentResult.result().querySelector("rect").value();
  EXPECT_THAT(rect.getAttribute(xml::XMLQualifiedNameRef("app", "origin")),
              testing::Optional(RcString("1 2")));
}

TEST(SVGParser, DeclaredForeignNamespaceAttributesSurviveDisabledUserAttributes) {
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:app="https://example.invalid/ns/app/0">
           <rect app:origin="1 2" width="4" height="4"/>
         </svg>)");
  SVGParser::Options options;
  options.disableUserAttributes = true;

  ParseWarningSink warnings;
  auto documentResult = SVGParser::ParseSVG(source, warnings, options);
  ASSERT_THAT(documentResult, NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
  const SVGElement rect = documentResult.result().querySelector("rect").value();
  EXPECT_THAT(rect.getAttribute(xml::XMLQualifiedNameRef("app", "origin")),
              testing::Optional(RcString("1 2")));
}

TEST(SVGParser, XmlPrefixedAttributesAreRetainedWithoutDiagnostics) {
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><text xml:space="preserve">a  b</text></svg>)");

  ParseWarningSink warnings;
  auto documentResult = SVGParser::ParseSVG(source, warnings);
  ASSERT_THAT(documentResult, NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
  const SVGElement text = documentResult.result().querySelector("text").value();
  EXPECT_THAT(text.getAttribute(xml::XMLQualifiedNameRef("xml", "space")),
              testing::Optional(RcString("preserve")));
}

TEST(SVGParser, Attributes) {
  const std::string_view attributeXml =
      std::string_view(R"(<svg id="svg1" xmlns="http://www.w3.org/2000/svg">
           <rect stroke="red" user-attribute="value" />
         </svg>)");

  SVGParser::Options options;
  {
    options.disableUserAttributes = false;

    ParseWarningSink warnings;
    auto documentResult = SVGParser::ParseSVG(attributeXml, warnings, options);
    ASSERT_THAT(documentResult, NoParseError());

    EXPECT_THAT(warnings.warnings(), ElementsAre());

    auto maybeRect = documentResult.result().querySelector("rect");
    ASSERT_THAT(maybeRect, testing::Ne(std::nullopt));

    const SVGElement rect = maybeRect.value();

    EXPECT_THAT(rect.getAttribute("stroke"), testing::Optional(RcString("red")));
    EXPECT_THAT(rect.getAttribute("user-attribute"), testing::Optional(RcString("value")));
  }

  {
    options.disableUserAttributes = true;

    ParseWarningSink warnings;
    auto documentResult = SVGParser::ParseSVG(attributeXml, warnings, options);
    ASSERT_THAT(documentResult, NoParseError());

    EXPECT_THAT(warnings.warnings(),
                ElementsAre(ParseWarningIs(
                    2, 30, "Unknown attribute 'user-attribute' (disableUserAttributes: true)")));

    const SVGElement rect = documentResult.result().querySelector("rect").value();

    EXPECT_THAT(rect.getAttribute("stroke"), testing::Optional(RcString("red")));
    EXPECT_THAT(rect.getAttribute("user-attribute"), testing::Eq(std::nullopt));
  }
}

TEST(SVGParser, XmlParseErrors) {
  {
    const std::string_view badXml = std::string_view(R"(<!)");

    ParseWarningSink warnings;
    EXPECT_THAT(SVGParser::ParseSVG(badXml, warnings),
                AllOf(ParseErrorPos(1, 1), ParseErrorIs("Unrecognized node starting with '<!'")));
  }

  {
    const std::string_view badXml(
        R"(<svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
             <path></invalid>
           </svg>)");

    ParseWarningSink warnings;
    EXPECT_THAT(SVGParser::ParseSVG(badXml, warnings),
                AllOf(ParseErrorPos(2, 21), ParseErrorIs("Mismatched closing tag")));
  }
}

TEST(SVGParser, ParseXMLDocumentReportsMissingSvgRoot) {
  xml::XMLParser::Options options = xml::XMLParser::Options::ParseAll();
  auto xmlResult = xml::XMLParser::Parse("<!-- only comments -->", options);
  ASSERT_THAT(xmlResult, NoParseError());

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseXMLDocument(std::move(xmlResult.result()), warnings),
              ParseErrorIs("No SVG element found in document"));
}

TEST(SVGParser, Warning) {
  const std::string_view simpleXml(
      R"(<svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
           <path d="M 100 100 h 2!" />
         </svg>)");

  // TODO: Add another test to verify warnings from SVGParser and not during render-tree
  // instantiation.
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  auto documentResult = SVGParser::ParseSVG(simpleXml, disabled);
  ASSERT_THAT(documentResult, NoParseError());
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(documentResult.result(), /*verbose*/ false, warnings);
  // TODO: Map this offset back to absolute values (2, 24)
  EXPECT_THAT(warnings.warnings(),
              ElementsAre(ParseWarningIs(0, 13, "Failed to parse number: Unexpected character")));
}

TEST(SVGParser, InvalidPresentationAttributeWarnsOnceAndKeepsRawAttribute) {
  const std::string_view invalidXml(
      R"(<svg xmlns="http://www.w3.org/2000/svg">
           <rect stroke-width="notanumber" />
         </svg>)");

  ParseWarningSink warnings;
  auto documentResult = SVGParser::ParseSVG(invalidXml, warnings);
  ASSERT_THAT(documentResult, NoParseError());

  // Exactly one diagnostic: the presentation-attribute value is parsed once, so a failure is
  // reported once. The position is the subparser's own, since an attribute value is not a view
  // into the document text and cannot be mapped back to it.
  EXPECT_THAT(warnings.warnings(),
              ElementsAre(ParseWarningIs(1, 0, "Invalid length or percentage")));

  // A value that fails to parse is still round-tripped as a raw XML attribute.
  const SVGElement rect = documentResult.result().querySelector("rect").value();
  EXPECT_THAT(rect.getAttribute("stroke-width"), testing::Optional(RcString("notanumber")));
}

TEST(SVGParser, InvalidXmlns) {
  const std::string_view invalidXml(R"(<svg id="svg1" viewBox="0 0 200 200" xmlns="invalid">
         </svg>)");

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(invalidXml, warnings),
              ParseErrorIs("<svg> has an unexpected namespace URI 'invalid'. "
                           "Expected 'http://www.w3.org/2000/svg'"));

  EXPECT_THAT(warnings.warnings(), ElementsAre(AllOf(ParseErrorIs("Unexpected namespace 'invalid'"),
                                                     ParseErrorPos(1, 37))));
}

TEST(SVGParser, DoubleXmlNs) {
  const std::string_view invalidXml(
      R"(<svg id="svg1" xmlns="http://www.w3.org/2000/svg" xmlns:svg="http://www.w3.org/2000/svg">
            <rect id="rect" />
            <svg:rect svg:id="nsRect" />
         </svg>)");

  ParseWarningSink warnings;
  auto docResult = SVGParser::ParseSVG(invalidXml, warnings);
  ASSERT_THAT(docResult, NoParseError());
  EXPECT_THAT(warnings.warnings(), ElementsAre());

  // Get both <rect> elements and verify they are the right type.
  SVGDocument document = docResult.result();

  auto maybeFirstRect = document.svgElement().firstChild();
  ASSERT_THAT(maybeFirstRect, testing::Ne(std::nullopt));

  const SVGElement firstRect = maybeFirstRect.value();
  EXPECT_THAT(firstRect.tagName(), testing::Eq("rect"));
  EXPECT_EQ(firstRect.type(), ElementType::Rect);

  // Verify the attribute is set correctly.
  EXPECT_THAT(firstRect.getAttribute("id"), testing::Optional(RcString("rect")));

  auto maybeSecondRect = maybeFirstRect->nextSibling();
  ASSERT_THAT(maybeSecondRect, testing::Ne(std::nullopt));

  const SVGElement secondRect = maybeSecondRect.value();
  EXPECT_THAT(secondRect.tagName(), testing::Eq(xml::XMLQualifiedNameRef("svg", "rect")));
  EXPECT_EQ(secondRect.type(), ElementType::Rect);

  // Verify the attribute is set correctly.
  EXPECT_THAT(secondRect.getAttribute(xml::XMLQualifiedNameRef("svg", "id")),
              testing::Optional(RcString("nsRect")));
}

TEST(SVGParser, PrefixedXmlns) {
  const std::string_view xmlnsXml(
      R"(<svg:svg viewBox="0 0 200 200" xmlns:svg="http://www.w3.org/2000/svg">
           <svg:path d="M 100 100 h 2" />
         </svg:svg>)");

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(xmlnsXml, warnings), NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
}

TEST(SVGParser, PrefixedXmlnsWithAttributes) {
  const std::string_view xmlnsXml(
      R"(<svg:svg viewBox="0 0 200 200" xmlns:svg="http://www.w3.org/2000/svg">
           <svg:path svg:d="M 100 100 h 2" />
         </svg:svg>)");

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(xmlnsXml, warnings), NoParseError());

  EXPECT_THAT(warnings.warnings(), ElementsAre());
}

TEST(SVGParser, MismatchedNamespace) {
  {
    const std::string_view mismatchedSvgXmlnsXml(
        R"(<svg viewBox="0 0 200 200" xmlns:svg="http://www.w3.org/2000/svg">
             <svg:path d="M 100 100 h 2" />
           </svg>)");

    ParseWarningSink warnings;
    EXPECT_THAT(
        SVGParser::ParseSVG(mismatchedSvgXmlnsXml, warnings),
        AllOf(ParseErrorPos(1, 0), ParseErrorIs("<svg> has an empty namespace "
                                                "URI. Expected 'http://www.w3.org/2000/svg'")));
  }

  {
    const std::string_view mismatchedXmlnsXml(
        R"(<svg:svg viewBox="0 0 200 200" xmlns:svg="http://www.w3.org/2000/svg">
             <path d="M 100 100 h 2" />
           </svg:svg>)");

    ParseWarningSink warnings;
    EXPECT_THAT(SVGParser::ParseSVG(mismatchedXmlnsXml, warnings), NoParseError());

    EXPECT_THAT(
        warnings.warnings(),
        ElementsAre(AllOf(
            ParseErrorPos(2, 13),
            ParseErrorRange(mismatchedXmlnsXml.find("<path"), mismatchedXmlnsXml.find("<path")),
            testing::Field(&ParseDiagnostic::severity, DiagnosticSeverity::Warning),
            ParseErrorIs("Retaining element <path> with an unsupported namespace as "
                         "unknown. Expected 'svg', found ''"))));
  }

  {
    const std::string_view invalidAttributeNsXml(
        R"(<svg:svg viewBox="0 0 200 200" xmlns:svg="http://www.w3.org/2000/svg">
             <svg:path invalid:d="M 100 100 h 2" />
           </svg:svg>)");

    ParseWarningSink warnings;
    auto documentResult = SVGParser::ParseSVG(invalidAttributeNsXml, warnings);
    ASSERT_THAT(documentResult, NoParseError());

    EXPECT_THAT(warnings.warnings(),
                ElementsAre(AllOf(
                    ParseErrorPos(2, 23),
                    testing::Field(&ParseDiagnostic::severity, DiagnosticSeverity::Warning),
                    ParseErrorIs("Retaining attribute 'invalid:d' with undeclared namespace prefix "
                                 "'invalid' without SVG interpretation"))));
    const std::optional<SVGElement> path = documentResult.result().svgElement().firstChild();
    ASSERT_THAT(path, testing::Ne(std::nullopt));
    EXPECT_THAT(path->getAttribute(xml::XMLQualifiedNameRef("invalid", "d")),
                testing::Optional(RcString("M 100 100 h 2")));
  }
}

TEST(SVGParser, RootElementNotSvgFails) {
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(R"(<foo xmlns="http://www.w3.org/2000/svg"/>)", warnings),
              ParseErrorIs("Unexpected element <foo> at root, first element must be <svg>"));
}

TEST(SVGParser, UnsupportedDeclaredEncodingFollowsRawByteValidation) {
  ParseWarningSink warnings;
  constexpr std::string_view prefix =
      "<?xml version='1.0' encoding='Windows-1251'?>"
      "<svg xmlns='http://www.w3.org/2000/svg'><text>";
  EXPECT_THAT(SVGParser::ParseSVG(std::string(prefix) + "ASCII</text></svg>", warnings),
              ParseErrorIs(testing::HasSubstr("Unsupported XML encoding")));
  EXPECT_THAT(SVGParser::ParseSVG(std::string(prefix) + "\xCF\xF0</text></svg>", warnings),
              ParseErrorIs("Invalid UTF-8 sequence"));
}

namespace {

std::string EncodeSvgAsciiAsUtf16(std::string_view ascii, bool littleEndian, bool withBom) {
  std::string bytes;
  bytes.reserve((ascii.size() + (withBom ? 1u : 0u)) * 2u);
  const auto appendUnit = [&](uint16_t unit) {
    if (littleEndian) {
      bytes.push_back(static_cast<char>(unit & 0xFFu));
      bytes.push_back(static_cast<char>((unit >> 8) & 0xFFu));
    } else {
      bytes.push_back(static_cast<char>((unit >> 8) & 0xFFu));
      bytes.push_back(static_cast<char>(unit & 0xFFu));
    }
  };
  if (withBom) {
    appendUnit(0xFEFFu);
  }
  for (unsigned char ch : ascii) {
    appendUnit(static_cast<uint16_t>(ch));
  }
  return bytes;
}

}  // namespace

TEST(SVGParser, ParsesUtf16LeAndBeSvgWithBom) {
  for (const bool littleEndian : {true, false}) {
    SCOPED_TRACE(littleEndian ? "LE" : "BE");
    const std::string svg = EncodeSvgAsciiAsUtf16(
        "<?xml version='1.0' encoding='UTF-16'?>"
        "<svg xmlns='http://www.w3.org/2000/svg'><rect id='r' width='10' height='20'/></svg>",
        littleEndian, /*withBom=*/true);

    ParseWarningSink warnings;
    auto result = SVGParser::ParseSVG(svg, warnings);
    ASSERT_THAT(result, NoParseError());
    EXPECT_EQ(result.result().svgElement().type(), ElementType::SVG);
    auto rect = result.result().querySelector("#r");
    ASSERT_TRUE(rect.has_value());
    EXPECT_EQ(rect->type(), ElementType::Rect);
  }
}

TEST(SVGParser, RejectsMalformedAndMismatchedUtf16Svg) {
  ParseWarningSink warnings;

  // Mismatched encoding declaration (UTF-16LE bytes declaring UTF-8).
  const std::string mismatched = EncodeSvgAsciiAsUtf16(
      "<?xml version='1.0' encoding='UTF-8'?><svg xmlns='http://www.w3.org/2000/svg'/>",
      /*littleEndian=*/true, /*withBom=*/true);
  EXPECT_THAT(SVGParser::ParseSVG(mismatched, warnings),
              ParseErrorIs(testing::HasSubstr("Unsupported XML encoding")));

  // Unpaired high surrogate in UTF-16BE SVG.
  std::string unpaired = EncodeSvgAsciiAsUtf16("<svg xmlns='http://www.w3.org/2000/svg'><title>",
                                               /*littleEndian=*/false, /*withBom=*/true);
  unpaired.push_back(static_cast<char>(0xD8));
  unpaired.push_back(static_cast<char>(0x00));
  unpaired += EncodeSvgAsciiAsUtf16("</title></svg>", /*littleEndian=*/false, /*withBom=*/false);
  EXPECT_THAT(SVGParser::ParseSVG(unpaired, warnings),
              ParseErrorIs(testing::HasSubstr("unpaired high surrogate")));

  // Odd byte count in UTF-16LE SVG.
  std::string truncated = EncodeSvgAsciiAsUtf16("<svg xmlns='http://www.w3.org/2000/svg'/>",
                                                /*littleEndian=*/true, /*withBom=*/true);
  truncated.pop_back();
  EXPECT_THAT(SVGParser::ParseSVG(truncated, warnings),
              ParseErrorIs(testing::HasSubstr("odd byte count")));
}

TEST(SVGParser, UnknownElementInSvgNamespace) {
  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><notAnElement id="u"/></svg>)", warnings);
  ASSERT_THAT(result, NoParseError());

  auto unknown = result.result().querySelector("#u");
  ASSERT_TRUE(unknown.has_value());
  EXPECT_EQ(unknown->type(), ElementType::Unknown);
  EXPECT_THAT(unknown->tagName(), testing::Eq("notAnElement"));
}

TEST(SVGParser, ForeignNamespaceElementsAreRetainedAsUnknown) {
  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:other="http://example.test/other">)"
      R"(<other:group id="foreign" custom="kept"><rect id="inner" width="10" height="10"/>))"
      R"(</other:group></svg>)",
      warnings);
  ASSERT_THAT(result, NoParseError());

  // Retained and selectable, like unknown SVG-namespace elements.
  auto foreign = result.result().querySelector("#foreign");
  ASSERT_TRUE(foreign.has_value());
  EXPECT_EQ(foreign->type(), ElementType::Unknown);

  // SVG-namespace children inside the foreign wrapper project normally.
  auto inner = result.result().querySelector("#inner");
  ASSERT_TRUE(inner.has_value());
  EXPECT_EQ(inner->type(), ElementType::Rect);
  EXPECT_THAT(inner->getAttribute("width"), testing::Optional(RcString("10")));

  // The shared XML tree keeps the foreign element with attributes and source locations.
  xml::XMLDocument xmlDoc = result.result().xmlDocument();
  std::optional<xml::XMLNode> svgNode = xmlDoc.root().firstChild();
  ASSERT_TRUE(svgNode.has_value());
  std::optional<xml::XMLNode> foreignNode = svgNode->firstChild();
  ASSERT_TRUE(foreignNode.has_value());
  EXPECT_EQ(foreignNode->tagName(), xml::XMLQualifiedName(RcString("other"), RcString("group")));
  EXPECT_THAT(foreignNode->getAttribute("custom"), testing::Optional(RcString("kept")));
  std::optional<SourceRange> location = foreignNode->getNodeLocation();
  ASSERT_TRUE(location.has_value());
  ASSERT_TRUE(location->start.offset.has_value());
  ASSERT_TRUE(location->end.offset.has_value());
  const std::string_view source = result.result().source();
  EXPECT_THAT(
      source.substr(*location->start.offset, *location->end.offset - *location->start.offset),
      testing::StartsWith("<other:group"));
}

TEST(SVGParser, BrowserActiveMarkupIsInertInProjectionButRetainedInSource) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
  <frame id="html-frame" xmlns="http://www.w3.org/1999/xhtml" src="javascript:marker()"/>
  <iframe id="html-iframe" xmlns="http://www.w3.org/1999/xhtml" srcdoc="marker"/>
  <foreignObject id="foreign"><script id="script">marker()</script></foreignObject>
  <svg id="nested" onload="marker()"/>
  <a id="link" href="#safe"><animate id="animated-href" attributeName="href"
      values="JavaScript:marker()"/></a>
</svg>)svg";
  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings);
  ASSERT_THAT(result, NoParseError());
  SVGDocument& document = result.result();

  for (const char* id : {"html-frame", "html-iframe", "script"}) {
    SCOPED_TRACE(id);
    auto element = document.querySelector(std::string("#") + id);
    ASSERT_THAT(element, testing::Ne(std::nullopt));
    EXPECT_THAT(element->type(), testing::Eq(ElementType::Unknown));
  }
  const auto foreign = document.querySelector("#foreign");
  ASSERT_THAT(foreign, testing::Ne(std::nullopt));
  EXPECT_THAT(foreign->type(), testing::Eq(ElementType::ForeignObject));
  const auto nested = document.querySelector("#nested");
  ASSERT_THAT(nested, testing::Ne(std::nullopt));
  EXPECT_THAT(nested->type(), testing::Eq(ElementType::SVG));
  const auto animatedHref = document.querySelector("#animated-href");
  ASSERT_THAT(animatedHref, testing::Ne(std::nullopt));
  EXPECT_THAT(animatedHref->type(), testing::Eq(ElementType::Animate));
  EXPECT_THAT(document.source(), testing::Eq(source));
  EXPECT_THAT(document.source(), testing::HasSubstr("onload="));
}

TEST(SVGParser, XmlStylesheetInstructionIsParsedAsProcessingInstruction) {
  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(
      "<?xml version='1.0' encoding='UTF-8'?>"
      "<?xml-stylesheet type='text/xsl' href='data:text/xsl,marker'?>"
      "<svg xmlns='http://www.w3.org/2000/svg'/>",
      warnings);
  ASSERT_THAT(result, NoParseError());
  EXPECT_EQ(result.result().svgElement().type(), ElementType::SVG);
  EXPECT_TRUE(warnings.warnings().empty());
}

TEST(SVGParser, MisplacedXmlDeclarationIsRejectedBeforeSvgProjection) {
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG("<?xml-stylesheet type='text/css' href='style.css'?>"
                                  "<?xml version='1.0' encoding='UTF-8'?>"
                                  "<svg xmlns='http://www.w3.org/2000/svg'/>",
                                  warnings),
              ParseErrorIs("XML declaration is only allowed at the start of the document"));
  EXPECT_THAT(SVGParser::ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'>"
                                  "<?xml version='1.0'?>"
                                  "</svg>",
                                  warnings),
              ParseErrorIs("XML declaration is only allowed at the start of the document"));
}

TEST(SVGParser, ForeignNamespaceSubtreeWarnsOnceAndCountsTowardCaps) {
  // A retained foreign subtree materializes one entity per element and is charged to the
  // tree-node and depth caps like any other content. Under the default caps a large subtree
  // parses, and the unsupported-namespace warning is reported once at the top of the subtree
  // rather than once per descendant.
  constexpr int kForeignDescendants = 512;
  std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:other="http://example.test/other">)"
      R"(<other:root id="foreign-root">)";
  for (int i = 0; i < kForeignDescendants; ++i) {
    source += "<other:child/>";
  }
  source += "</other:root></svg>";

  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings);
  ASSERT_THAT(result, NoParseError());

  std::vector<std::string> retentionWarnings;
  std::string allWarnings;
  for (const ParseDiagnostic& warning : warnings.warnings()) {
    allWarnings += warning.reason.str();
    allWarnings += "\n";
    if (warning.reason.str().find("Retaining element") != std::string::npos) {
      retentionWarnings.push_back(warning.reason.str());
    }
  }
  ASSERT_EQ(retentionWarnings.size(), 1u) << allWarnings;
  EXPECT_THAT(retentionWarnings[0], testing::HasSubstr("other:root"));

  auto foreignRoot = result.result().querySelector("#foreign-root");
  ASSERT_TRUE(foreignRoot.has_value());
  EXPECT_EQ(foreignRoot->type(), ElementType::Unknown);
}

TEST(SVGParser, ForeignNamespaceNestingDoesNotSuppressALaterForeignSibling) {
  // The suppression state is counted, not a flag: leaving a foreign element nested inside a
  // foreign element must restore "inside a foreign subtree", while leaving the outer one must
  // clear it so the next top-level foreign element is still reported.
  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:other="http://example.test/other">)"
      R"(<other:outer><other:inner/></other:outer>)"
      R"(<other:sibling/>)"
      R"(</svg>)",
      warnings);
  ASSERT_THAT(result, NoParseError());

  std::vector<std::string> retentionWarnings;
  std::string allWarnings;
  for (const ParseDiagnostic& warning : warnings.warnings()) {
    allWarnings += warning.reason.str();
    allWarnings += "\n";
    if (warning.reason.str().find("Retaining element") != std::string::npos) {
      retentionWarnings.push_back(warning.reason.str());
    }
  }
  ASSERT_EQ(retentionWarnings.size(), 2u) << allWarnings;
  EXPECT_THAT(retentionWarnings[0], testing::HasSubstr("other:outer"));
  EXPECT_THAT(retentionWarnings[1], testing::HasSubstr("other:sibling"));
}

TEST(SVGParser, ForeignNamespaceSubtreeExceedingTreeNodeCapIsRejected) {
  // The cap is enforced on the retained subtree, so a foreign document cannot buy unbounded
  // entities by being foreign.
  SVGParser::Options options;
  options.maximumTreeNodes = 8;

  std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:other="http://example.test/other">)"
      R"(<other:root>)";
  for (int i = 0; i < 32; ++i) {
    source += "<other:child/>";
  }
  source += "</other:root></svg>";

  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings, options);
  EXPECT_THAT(result, ParseErrorIs(testing::HasSubstr("count exceeded")));
}

TEST(SVGParser, AnimationElementsDoNotRequireExperimentalOptIn) {
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><animate id="a" attributeName="x"/></svg>)");

  {
    // Animation elements are enabled by the default parser.
    ParseWarningSink warnings;
    auto result = SVGParser::ParseSVG(source, warnings);
    ASSERT_THAT(result, NoParseError());

    auto element = result.result().querySelector("#a");
    ASSERT_TRUE(element.has_value());
    EXPECT_EQ(element->type(), ElementType::Animate);
  }

  {
    SVGParser::Options options;
    options.enableExperimental = true;

    ParseWarningSink warnings;
    auto result = SVGParser::ParseSVG(source, warnings, options);
    ASSERT_THAT(result, NoParseError());

    auto element = result.result().querySelector("#a");
    ASSERT_TRUE(element.has_value());
    EXPECT_EQ(element->type(), ElementType::Animate);
  }
}

TEST(SVGParser, NestedStyleElementContentsErrorPropagates) {
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(
                  R"(<svg xmlns="http://www.w3.org/2000/svg"><g><style><rect/></style></g></svg>)",
                  warnings),
              ParseErrorIs(testing::HasSubstr("Unexpected <style> element contents")));
}

TEST(SVGParser, GzipErrors) {
  {
    // Gzip magic bytes with no payload.
    const std::string_view truncated("\x1f\x8b", 2);
    ParseWarningSink warnings;
    EXPECT_THAT(SVGParser::ParseSVG(truncated, warnings),
                ParseErrorIs(testing::HasSubstr("Failed to decompress gzip data")));
  }

  {
    // Valid magic bytes followed by a corrupt stream.
    std::string corrupt("\x1f\x8b", 2);
    corrupt += std::string(32, 'x');

    ParseWarningSink warnings;
    EXPECT_THAT(SVGParser::ParseSVG(corrupt, warnings), ParseErrorIs(testing::HasSubstr("gzip")));
  }
}

TEST(SVGParser, InlineSvgWithExplicitInvalidNamespaceFails) {
  SVGParser::Options options;
  options.parseAsInlineSVG = true;

  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(R"(<svg xmlns="invalid"></svg>)", warnings, options),
              ParseErrorIs("<svg> has an unexpected namespace URI 'invalid'. "
                           "Expected 'http://www.w3.org/2000/svg'"));
}

TEST(SVGParser, PrefixedXmlnsDeclaredBeforeDefault) {
  const std::string_view source(
      R"(<svg xmlns:s="http://www.w3.org/2000/svg" xmlns="http://www.w3.org/2000/svg">
           <rect id="plain"/>
           <s:rect s:id="prefixed"/>
         </svg>)");

  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings);
  ASSERT_THAT(result, NoParseError());
  EXPECT_THAT(warnings.warnings(), ElementsAre());

  SVGDocument document = result.result();
  auto plain = document.querySelector("#plain");
  ASSERT_TRUE(plain.has_value());
  EXPECT_EQ(plain->type(), ElementType::Rect);

  auto prefixed = document.svgElement().lastChild();
  ASSERT_TRUE(prefixed.has_value());
  EXPECT_EQ(prefixed->type(), ElementType::Rect);
  EXPECT_THAT(prefixed->tagName(), testing::Eq(xml::XMLQualifiedNameRef("s", "rect")));
}

TEST(SVGParser, ParseXMLDocumentSuccessAndRootError) {
  xml::XMLParser::Options xmlOptions = xml::XMLParser::Options::ParseAll();

  {
    auto xmlResult = xml::XMLParser::Parse(
        R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/></svg>)", xmlOptions);
    ASSERT_THAT(xmlResult, NoParseError());

    ParseWarningSink warnings;
    auto result = SVGParser::ParseXMLDocument(std::move(xmlResult.result()), warnings);
    ASSERT_THAT(result, NoParseError());
    EXPECT_TRUE(result.result().querySelector("#r").has_value());
  }

  {
    auto xmlResult = xml::XMLParser::Parse("<foo/>", xmlOptions);
    ASSERT_THAT(xmlResult, NoParseError());

    ParseWarningSink warnings;
    EXPECT_THAT(SVGParser::ParseXMLDocument(std::move(xmlResult.result()), warnings),
                ParseErrorIs("Unexpected element <foo> at root, first element must be <svg>"));
  }
}

TEST(SVGParser, ParseXMLDocumentEnforcesConversionTreeNodeLimit) {
  xml::XMLDocument xmlDocument;
  xml::XMLNode svg = xml::XMLNode::CreateElementNode(xmlDocument, "svg");
  svg.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  xmlDocument.root().appendChild(svg);
  svg.appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "rect"));
  svg.appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "circle"));

  SVGParser::Options options;
  options.maximumTreeNodes = 2;
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseXMLDocument(std::move(xmlDocument), warnings, options),
              ParseErrorIs(testing::HasSubstr("tree-node count")));
}

TEST(SVGParser, ParseXMLDocumentEnforcesConversionTreeDepthLimit) {
  xml::XMLDocument xmlDocument;
  xml::XMLNode svg = xml::XMLNode::CreateElementNode(xmlDocument, "svg");
  svg.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  xmlDocument.root().appendChild(svg);
  xml::XMLNode group = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  svg.appendChild(group);
  group.appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "rect"));

  SVGParser::Options options;
  options.maximumTreeDepth = 2;
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseXMLDocument(std::move(xmlDocument), warnings, options),
              ParseErrorIs(testing::HasSubstr("element depth")));
}

TEST(SVGParser, ParseSVGAppliesConversionLimitsToRawInput) {
  SVGParser::Options options;
  options.maximumTreeNodes = 2;
  ParseWarningSink warnings;
  EXPECT_THAT(
      SVGParser::ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect/><circle/></svg>)",
                          warnings, options),
      ParseErrorIs(testing::HasSubstr("element count")));
}

TEST(SVGParser, ParseSVGAppliesConversionDepthLimitToRawInput) {
  SVGParser::Options options;
  options.maximumTreeDepth = 2;
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><g><rect/></g></svg>)",
                                  warnings, options),
              ParseErrorIs(testing::AnyOf(testing::HasSubstr("nesting depth"),
                                          testing::HasSubstr("element depth"))));
}

TEST(SVGParser, ProgrammaticDocumentStyleWithoutSourceLocations) {
  // Build an XML document via the DOM API. Its nodes have no source offsets, exercising the
  // <style> source-map fallback paths.
  xml::XMLDocument xmlDocument;

  xml::XMLNode svg = xml::XMLNode::CreateElementNode(xmlDocument, "svg");
  svg.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  xmlDocument.root().appendChild(svg);

  xml::XMLNode style = xml::XMLNode::CreateElementNode(xmlDocument, "style");
  svg.appendChild(style);
  style.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, "rect { fill: red; }"));

  ParseWarningSink warnings;
  auto result = SVGParser::ParseXMLDocument(std::move(xmlDocument), warnings);
  ASSERT_THAT(result, NoParseError());

  auto styleElement = result.result().querySelector("style");
  ASSERT_TRUE(styleElement.has_value());
  const auto& stylesheet = styleElement->entityHandle().get<components::StylesheetComponent>();
  EXPECT_EQ(stylesheet.text, "rect { fill: red; }");
  EXPECT_FALSE(stylesheet.stylesheet.rules().empty());
}

TEST(SVGParser, DescriptiveElementsCaptureTextContent) {
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg">
           <title id="t">Hello<!-- ignored --><![CDATA[ World]]></title>
         </svg>)");

  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings);
  ASSERT_THAT(result, NoParseError());

  auto title = result.result().querySelector("#t");
  ASSERT_TRUE(title.has_value());
  const auto& descriptiveText = title->entityHandle().get<components::DescriptiveTextComponent>();
  EXPECT_EQ(descriptiveText.text, "Hello World");
}

TEST(SVGParser, AttributeDiagnosticsPrecedeContentBudgetDiagnostics) {
  ParseWarningSink warnings;
  SVGParser::Options options;
  options.maximumContentProjectionChunks = 1;
  auto result = SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'>"
      "<text stroke-width='invalid'>one<![CDATA[two]]></text></svg>",
      warnings, options);
  ASSERT_THAT(result, NoParseError());
  EXPECT_THAT(warnings.warnings(),
              ElementsAre(testing::Field(&ParseDiagnostic::reason,
                                         testing::Eq("Invalid length or percentage")),
                          testing::Field(&ParseDiagnostic::reason,
                                         testing::HasSubstr("content-projection budget"))));
  const auto text = result.result().querySelector("text");
  ASSERT_THAT(text, testing::Ne(std::nullopt));
  EXPECT_THAT(text->getAttribute("stroke-width"), testing::Optional(RcString("invalid")));
  EXPECT_THAT(text->cast<SVGTextElement>().textContent(), testing::IsEmpty());
}

TEST(SVGParser, NestedElementsConsumeTextChunksButNotDescriptiveChunks) {
  for (const std::string_view tag : {"text", "title", "desc", "metadata"}) {
    SCOPED_TRACE(tag);
    const std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><" + std::string(tag) +
                               " id='parent'>one<g/><!-- ignored --><![CDATA[two]]></" +
                               std::string(tag) + "></svg>";
    for (const std::size_t limit : {2u, 3u}) {
      SCOPED_TRACE(limit);
      SVGParser::Options options;
      options.maximumContentProjectionChunks = limit;
      ParseWarningSink warnings;
      auto result = SVGParser::ParseSVG(source, warnings, options);
      ASSERT_THAT(result, NoParseError());
      const auto parent = result.result().querySelector("#parent");
      ASSERT_THAT(parent, testing::Ne(std::nullopt));
      const bool rejected = tag == "text" && limit == 2;
      if (tag == "text") {
        EXPECT_THAT(parent->cast<SVGTextElement>().textContent(),
                    testing::Eq(rejected ? "" : "onetwo"));
      } else {
        EXPECT_THAT(parent->entityHandle().get<components::DescriptiveTextComponent>().text,
                    testing::Eq("onetwo"));
      }
      EXPECT_THAT(result.result()
                      .registry()
                      .ctx()
                      .get<components::ParsedPayloadResourceBudget>()
                      .securityStats()
                      .rejected,
                  testing::Eq(rejected));
      if (rejected) {
        EXPECT_THAT(warnings.warnings(),
                    ElementsAre(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("content-projection budget"))));
      } else {
        EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
      }
    }
  }
}

namespace {

/// Per-element lookup probes in the parser's per-element tables, after parsing \p elementCount
/// sibling elements.
struct ParseLookupProbes {
  double payloadReservationsPerElement = 0;  //!< ParsedPayloadResourceBudget lookups.
  double namespaceScopesPerElement = 0;      //!< XMLNamespaceContext scope cache lookups.
};

std::ostream& operator<<(std::ostream& os, const ParseLookupProbes& probes) {
  return os << "{payloadReservationsPerElement=" << probes.payloadReservationsPerElement
            << ", namespaceScopesPerElement=" << probes.namespaceScopesPerElement << "}";
}

ParseLookupProbes CountParseLookupProbes(int elementCount) {
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg">)";
  for (int i = 0; i < elementCount; ++i) {
    source += R"(<rect width="1" height="1" fill="red"/>)";
  }
  source += "</svg>";

  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(result, NoParseError());
  if (result.hasError()) {
    return {};
  }
  const Registry& registry = result.result().registry();
  const double elements = static_cast<double>(elementCount);
  return {
      .payloadReservationsPerElement =
          static_cast<double>(registry.ctx()
                                  .get<components::ParsedPayloadResourceBudget>()
                                  .lookupProbesForTesting()) /
          elements,
      .namespaceScopesPerElement =
          static_cast<double>(registry.ctx()
                                  .get<xml::components::XMLNamespaceContext>()
                                  .scopeCacheProbesForTesting()) /
          elements,
  };
}

}  // namespace

// Each element owns one entry in these tables, so a lookup that scans them makes parsing
// quadratic. Quadrupling the document must not raise the per-element lookup cost.
TEST(SVGParser, PerElementTableLookupsDoNotGrowWithTheDocument) {
  constexpr double kMaximumProbesPerElement = 8;
  for (const int elementCount : {500, 2000}) {
    SCOPED_TRACE(testing::Message() << elementCount << " elements");
    EXPECT_THAT(CountParseLookupProbes(elementCount),
                AllOf(testing::Field("payloadReservationsPerElement",
                                     &ParseLookupProbes::payloadReservationsPerElement,
                                     testing::Le(kMaximumProbesPerElement)),
                      testing::Field("namespaceScopesPerElement",
                                     &ParseLookupProbes::namespaceScopesPerElement,
                                     testing::Le(kMaximumProbesPerElement))));
  }
}

namespace {

/// Per-removed-text-node maintenance work during SVG parsing of `<text>` children containing
/// character data.
struct ProjectedTextRemovalWork {
  double namespaceScopeMaintenancePerNode = 0;  //!< XMLNamespaceContext invalidation/destroy work.
  double anchorRetirementWorkPerNode = 0;       //!< XMLSourceStore::invalidateAnchor work.
};

std::ostream& operator<<(std::ostream& os, const ProjectedTextRemovalWork& work) {
  return os << "{namespaceScopeMaintenancePerNode=" << work.namespaceScopeMaintenancePerNode
            << ", anchorRetirementWorkPerNode=" << work.anchorRetirementWorkPerNode << "}";
}

ProjectedTextRemovalWork CountProjectedTextRemovalWork(std::string_view childTagName,
                                                       int childCount) {
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg"><text>)";
  source.reserve(source.size() +
                 static_cast<std::size_t>(childCount) * (childTagName.size() * 2 + 6) + 16);
  for (int i = 0; i < childCount; ++i) {
    source += '<';
    source += childTagName;
    source += ">a</";
    source += childTagName;
    source += '>';
  }
  source += "</text></svg>";

  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(result, NoParseError());
  if (result.hasError()) {
    return {};
  }

  const Registry& registry = result.result().registry();
  const auto& sourceStore =
      registry.ctx().get<xml::components::XMLDocumentContext>().sourceStoreHolder->store;
  EXPECT_NE(sourceStore, nullptr);
  if (sourceStore == nullptr) {
    return {};
  }

  const double removedNodes = static_cast<double>(childCount);
  return {
      .namespaceScopeMaintenancePerNode =
          static_cast<double>(registry.ctx()
                                  .get<xml::components::XMLNamespaceContext>()
                                  .scopeMaintenanceWorkForTesting()) /
          removedNodes,
      .anchorRetirementWorkPerNode =
          static_cast<double>(sourceStore->anchorRetirementWorkForTesting()) / removedNodes,
  };
}

}  // namespace

// Removing each projected character-data child inside `<text>` must not scan the namespace-scope
// cache or shift the tail of the source-anchor vector.
TEST(SVGParser, ProjectedTextRemovalWorkDoesNotGrowWithTheDocument) {
  constexpr double kMaximumWorkPerRemovedTextNode = 8;
  for (const std::string_view childTagName : {std::string_view("tspan"), std::string_view("g")}) {
    for (const int childCount : {500, 2000}) {
      SCOPED_TRACE(testing::Message() << childCount << " <" << childTagName << "> children");
      const ProjectedTextRemovalWork work = CountProjectedTextRemovalWork(childTagName, childCount);
      const std::string prefix = std::string(childTagName) + "_" + std::to_string(childCount) + "_";
      RecordProperty(prefix + "namespaceScopeMaintenancePerNode",
                     std::to_string(work.namespaceScopeMaintenancePerNode));
      RecordProperty(prefix + "anchorRetirementWorkPerNode",
                     std::to_string(work.anchorRetirementWorkPerNode));
      EXPECT_THAT(work,
                  AllOf(testing::Field("namespaceScopeMaintenancePerNode",
                                       &ProjectedTextRemovalWork::namespaceScopeMaintenancePerNode,
                                       testing::Le(kMaximumWorkPerRemovedTextNode)),
                        testing::Field("anchorRetirementWorkPerNode",
                                       &ProjectedTextRemovalWork::anchorRetirementWorkPerNode,
                                       testing::Le(kMaximumWorkPerRemovedTextNode))));
    }
  }
}

TEST(SVGParser, TextContentSkipsCommentsAndCollectsCData) {
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg">
           <text id="text">one<!-- c --><![CDATA[two]]><tspan id="span"><![CDATA[three]]><!-- c --></tspan><a id="link"><![CDATA[four]]><!-- c --></a><textPath id="tp"><![CDATA[five]]><!-- c --></textPath></text>
         </svg>)");

  ParseWarningSink warnings;
  auto result = SVGParser::ParseSVG(source, warnings);
  ASSERT_THAT(result, NoParseError());

  SVGDocument document = result.result();
  EXPECT_EQ(document.querySelector("#text")->cast<SVGTextElement>().textContent(),
            "onetwothreefourfive");
  EXPECT_EQ(document.querySelector("#span")->cast<SVGTSpanElement>().textContent(), "three");
  EXPECT_EQ(document.querySelector("#link")->cast<SVGAElement>().textContent(), "four");
  EXPECT_EQ(document.querySelector("#tp")->cast<SVGTextPathElement>().textContent(), "five");
}

TEST(SVGParser, SubDocumentParseErrorsReportedAsWarnings) {
  // data URI decodes to "<notsvg/>", which fails SVG parsing inside the sub-document callback.
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg">
           <image href="data:image/svg+xml;base64,PG5vdHN2Zy8+" width="10" height="10"/>
         </svg>)");

  ParseWarningSink parseWarnings;
  auto result = SVGParser::ParseSVG(source, parseWarnings);
  ASSERT_THAT(result, NoParseError());

  ParseWarningSink renderWarnings;
  SVGDocument document = result.result();
  RendererUtils::prepareDocumentForRendering(document, /*verbose*/ false, renderWarnings);

  EXPECT_THAT(
      renderWarnings.warnings(),
      testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                       testing::HasSubstr("Unexpected element <notsvg> at root"))));
}

TEST(SVGParser, SecureStaticModeParsesDataSubDocuments) {
  const std::string_view source(
      R"(<svg xmlns="http://www.w3.org/2000/svg">
           <image href="data:image/svg+xml;base64,PG5vdHN2Zy8+" width="10" height="10"/>
         </svg>)");

  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureStatic;

  ParseWarningSink parseWarnings;
  auto result =
      SVGParser::ParseSVG(source, parseWarnings, SVGParser::Options(), std::move(settings));
  ASSERT_THAT(result, NoParseError());

  ParseWarningSink renderWarnings;
  SVGDocument document = result.result();
  RendererUtils::prepareDocumentForRendering(document, /*verbose*/ false, renderWarnings);

  EXPECT_THAT(
      renderWarnings.warnings(),
      testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                       testing::HasSubstr("Unexpected element <notsvg> at root"))));
}

namespace {

FontSourceVerdict AcceptAnyFont(const css::FontFaceSource& /*source*/) {
  return FontSourceVerdict::Font;
}

std::string SvgDataUrl(std::string_view source) {
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string result = "data:image/svg+xml,";
  for (const unsigned char byte : source) {
    result += '%';
    result += kHex[byte >> 4];
    result += kHex[byte & 15];
  }
  return result;
}

std::string SvgImageDocument(std::string_view uri) {
  return "<svg xmlns='http://www.w3.org/2000/svg'><image id='image' href='" + std::string(uri) +
         "' width='8' height='8'/></svg>";
}

class NestedSvgOptionsTest : public testing::TestWithParam<ProcessingMode> {
protected:
  ParseResult<SVGDocument> parseParent(std::string_view uri, SVGParser::Options options = {},
                                       SVGDocument::Settings settings = {}) {
    settings.processingMode = GetParam();
    return SVGParser::ParseSVG(SvgImageDocument(uri), warnings_, options, std::move(settings));
  }

  SVGDocumentHandle loadChild(SVGDocument& document) {
    const DocumentWriteAccess access = document.writeAccess();
    document.registry().ctx().get<components::ResourceManagerContext>().loadResources(
        warnings_, AcceptAnyFont);
    auto image = document.querySelector("#image");
    if (!image) {
      ADD_FAILURE() << "The parent image must survive parsing";
      return {};
    }
    const auto* loaded = image->entityHandle().try_get<components::LoadedSVGImageComponent>();
    return loaded ? loaded->subDocument : SVGDocumentHandle{};
  }

  ParseWarningSink warnings_;
};

/// Matches warnings that include the one about an unescaped '#' in a `data:` URL.
auto HasUnescapedHashWarning() {
  return testing::Contains(testing::Field("reason", &ParseDiagnostic::reason,
                                          testing::HasSubstr("must be written as '%23'")));
}

/// An unescaped '#' ends the data, which leaves a document that does not parse.
TEST_P(NestedSvgOptionsTest, DataChildEndsAtTheFirstHash) {
  const std::string start =
      "data:image/svg+xml,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22%3E%3Crect fill=%22";
  const std::string end = "0f0%22/%3E%3C/svg%3E";

  auto escaped = parseParent(start + "%23" + end + "#fragment");
  ASSERT_THAT(escaped, NoParseError());
  EXPECT_TRUE(loadChild(escaped.result()));
  EXPECT_THAT(warnings_.warnings(), testing::Not(HasUnescapedHashWarning()));

  auto unescaped = parseParent(start + "#" + end);
  ASSERT_THAT(unescaped, NoParseError());
  EXPECT_FALSE(loadChild(unescaped.result()));
  EXPECT_THAT(warnings_.warnings(), HasUnescapedHashWarning());
}

/// Without a comma before the '#' there is no data at all.
TEST_P(NestedSvgOptionsTest, DataChildWithHashBeforeTheComma) {
  auto parent =
      parseParent("data:image/svg+xml#,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22/%3E");
  ASSERT_THAT(parent, NoParseError());
  EXPECT_FALSE(loadChild(parent.result()));
  EXPECT_THAT(warnings_.warnings(), HasUnescapedHashWarning());
}

TEST_P(NestedSvgOptionsTest, TreeNodeLimitAppliesToDataChild) {
  const std::string uri =
      SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg'><rect/><circle/></svg>");
  SVGParser::Options options;
  options.maximumTreeNodes = 2;
  auto parent = parseParent(uri, options);
  ASSERT_THAT(parent, NoParseError());
  EXPECT_FALSE(loadChild(parent.result()));
  EXPECT_THAT(warnings_.warnings(),
              testing::Contains(
                  testing::Field(&ParseDiagnostic::reason, testing::HasSubstr("element count"))));
  auto unrestricted = parseParent(uri);
  ASSERT_THAT(unrestricted, NoParseError());
  EXPECT_TRUE(loadChild(unrestricted.result()));
}

TEST_P(NestedSvgOptionsTest, TreeDepthLimitAppliesToDataChild) {
  const std::string uri =
      SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg'><g><rect/></g></svg>");
  SVGParser::Options options;
  options.maximumTreeDepth = 2;
  auto parent = parseParent(uri, options);
  ASSERT_THAT(parent, NoParseError());
  EXPECT_FALSE(loadChild(parent.result()));
  EXPECT_THAT(warnings_.warnings(), testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                                                     testing::HasSubstr("depth"))));
  auto unrestricted = parseParent(uri);
  ASSERT_THAT(unrestricted, NoParseError());
  EXPECT_TRUE(loadChild(unrestricted.result()));
}

TEST_P(NestedSvgOptionsTest, ExpandedInputLimitAppliesToDataChild) {
  // SVGZ expands to a namespace-qualified SVG containing 1024 'A' bytes in a desc element.
  constexpr std::string_view kUri =
      "data:image/svg+xml;base64,"
      "H4sIAAAAAAAC/7MpLktXqMjNySu2Vc8oKSmw0tcvLy/XKzfWyy9K1zcyMDDQB6pQt7NJSS1OtnMcBaNg"
      "FIxYYKMPLgZsQGWCHQCOY7VtOwQAAA==";
  SVGParser::Options options;
  options.maximumInputSize = 512;
  ASSERT_LT(SvgImageDocument(kUri).size(), options.maximumInputSize);
  auto parent = parseParent(kUri, options);
  ASSERT_THAT(parent, NoParseError());
  EXPECT_FALSE(loadChild(parent.result()));
  EXPECT_THAT(warnings_.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("maximum input size"))));
  auto unrestricted = parseParent(kUri);
  ASSERT_THAT(unrestricted, NoParseError());
  EXPECT_TRUE(loadChild(unrestricted.result()));
}

TEST_P(NestedSvgOptionsTest, ContentProjectionLimitAppliesToDataChild) {
  const std::string uri = SvgDataUrl(
      "<svg xmlns='http://www.w3.org/2000/svg'><text id='t'>one<![CDATA[two]]></text></svg>");
  SVGParser::Options options;
  options.maximumContentProjectionChunks = 1;
  auto parent = parseParent(uri, options);
  ASSERT_THAT(parent, NoParseError());
  auto childHandle = loadChild(parent.result());
  ASSERT_TRUE(childHandle);
  auto child = SVGDocument::CreateFromHandle(childHandle);
  const DocumentReadAccess access = child.readAccess();
  ASSERT_TRUE(child.querySelector("#t"));
  EXPECT_TRUE(child.querySelector("#t")->cast<SVGTextElement>().textContent().empty());
  EXPECT_TRUE(child.registry()
                  .ctx()
                  .get<components::ParsedPayloadResourceBudget>()
                  .securityStats()
                  .rejected);
  EXPECT_THAT(warnings_.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("content-projection budget"))));
}

TEST_P(NestedSvgOptionsTest, LocalPayloadLimitSurvivesLargerSuppliedFamily) {
  const std::string uri = SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg'><style>" +
                                     std::string(128, ' ') + "rect { fill: green; }</style></svg>");
  SVGParser::Options options;
  options.maximumParsedPayloadSize = 64 * 1024;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>();
  SVGDocument::Settings settings;
  settings.resourceFamilyBudget = family;
  auto parent = parseParent(uri, options, std::move(settings));
  ASSERT_THAT(parent, NoParseError());
  EXPECT_FALSE(parent.result()
                   .registry()
                   .ctx()
                   .get<components::ParsedPayloadResourceBudget>()
                   .securityStats()
                   .rejected);
  auto childHandle = loadChild(parent.result());
  ASSERT_TRUE(childHandle);
  auto child = SVGDocument::CreateFromHandle(childHandle);
  const DocumentReadAccess access = child.readAccess();
  EXPECT_EQ(child.registry().ctx().get<components::DocumentResourceFamilyContext>().budget, family);
  EXPECT_TRUE(child.registry()
                  .ctx()
                  .get<components::ParsedPayloadResourceBudget>()
                  .securityStats()
                  .rejected);
  EXPECT_THAT(warnings_.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("parsed-payload budget"))));
}

TEST_P(NestedSvgOptionsTest, LimitSnapshotReachesGrandchild) {
  const std::string grandchild = "<svg xmlns='http://www.w3.org/2000/svg'><rect/><circle/></svg>";
  const std::string childSource = SvgImageDocument(SvgDataUrl(grandchild));
  SVGParser::Options options;
  options.maximumTreeNodes = 2;
  auto parent = parseParent(SvgDataUrl(childSource), options);
  ASSERT_THAT(parent, NoParseError());
  options.maximumTreeNodes = SVGParser::kDefaultMaximumTreeNodes;
  auto childHandle = loadChild(parent.result());
  ASSERT_TRUE(childHandle);
  auto child = SVGDocument::CreateFromHandle(childHandle);
  EXPECT_FALSE(loadChild(child));
  EXPECT_THAT(warnings_.warnings(),
              testing::Contains(
                  testing::Field(&ParseDiagnostic::reason, testing::HasSubstr("element count"))));
}

TEST_P(NestedSvgOptionsTest, FeatureAndAttributeOptionsReachGrandchild) {
  const std::string grandchild =
      "<svg xmlns='http://www.w3.org/2000/svg'><animate id='a' attributeName='x'/>"
      "<rect id='r' user-attribute='value'/></svg>";
  SVGParser::Options options;
  options.enableExperimental = true;
  options.disableUserAttributes = true;
  auto parent = parseParent(SvgDataUrl(SvgImageDocument(SvgDataUrl(grandchild))), options);
  ASSERT_THAT(parent, NoParseError());
  auto childHandle = loadChild(parent.result());
  ASSERT_TRUE(childHandle);
  auto child = SVGDocument::CreateFromHandle(childHandle);
  auto grandchildHandle = loadChild(child);
  ASSERT_TRUE(grandchildHandle);
  auto nested = SVGDocument::CreateFromHandle(grandchildHandle);
  ASSERT_TRUE(nested.querySelector("#a"));
  EXPECT_EQ(nested.querySelector("#a")->type(), ElementType::Animate);
  ASSERT_TRUE(nested.querySelector("#r"));
  EXPECT_EQ(nested.querySelector("#r")->getAttribute("user-attribute"), std::nullopt);
}

TEST_P(NestedSvgOptionsTest, DataChildForeignNamespaceAttributesAreRetainedWithoutDiagnostics) {
  const std::string child =
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:app='https://example.invalid/ns/app/0'>"
      "<rect id='r' app:origin='1 2' width='4' height='4'/></svg>";
  auto parent = parseParent(SvgDataUrl(child));
  ASSERT_THAT(parent, NoParseError());
  auto childHandle = loadChild(parent.result());
  ASSERT_TRUE(childHandle);

  EXPECT_THAT(warnings_.warnings(), ElementsAre());
  auto nested = SVGDocument::CreateFromHandle(childHandle);
  EXPECT_THAT(
      nested.querySelector("#r").value().getAttribute(xml::XMLQualifiedNameRef("app", "origin")),
      testing::Optional(RcString("1 2")));
}

TEST_P(NestedSvgOptionsTest, InlineParentDoesNotMakeDataChildInline) {
  SVGParser::Options options;
  options.parseAsInlineSVG = true;
  auto parent = parseParent(SvgDataUrl("<svg><rect/></svg>"), options);
  ASSERT_THAT(parent, NoParseError());
  EXPECT_FALSE(loadChild(parent.result()));
  EXPECT_THAT(warnings_.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("empty namespace URI"))));
}

TEST_P(NestedSvgOptionsTest, ExplicitCallbackRetainsItsOwnParsingPolicy) {
  const std::string childSource = "<svg xmlns='http://www.w3.org/2000/svg'><rect/><circle/></svg>";
  int callbackCount = 0;
  SVGDocument suppliedChild;
  SVGDocument::Settings settings;
  settings.svgParseCallback = [&callbackCount, &childSource, &suppliedChild](
                                  const std::vector<uint8_t>& bytes,
                                  ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    ++callbackCount;
    EXPECT_EQ(std::string(bytes.begin(), bytes.end()), childSource);
    return suppliedChild.handle();
  };
  SVGParser::Options options;
  options.maximumTreeNodes = 2;
  auto parent = parseParent(SvgDataUrl(childSource), options, std::move(settings));
  ASSERT_THAT(parent, NoParseError());
  EXPECT_EQ(loadChild(parent.result()), suppliedChild.handle());
  EXPECT_EQ(callbackCount, 1);
  EXPECT_THAT(suppliedChild.threadingMode(), testing::Eq(ThreadingMode::SingleThreaded));
}

TEST_P(NestedSvgOptionsTest, ImageDocumentsAreConcurrentInEitherParentMode) {
  constexpr ThreadingMode kImageMode =
      kThreadingEnabled ? ThreadingMode::ConcurrentDom : ThreadingMode::SingleThreaded;
  const std::string middle =
      SvgImageDocument(SvgDataUrl("<svg xmlns='http://www.w3.org/2000/svg'/>"));
  for (const ThreadingMode parentMode : {ThreadingMode::SingleThreaded, kImageMode}) {
    SCOPED_TRACE(static_cast<int>(parentMode));
    auto parent = parseParent(SvgDataUrl(middle));
    ASSERT_THAT(parent, NoParseError());
    parent.result().setThreadingMode(parentMode);
    const SVGDocumentHandle childHandle = loadChild(parent.result());
    ASSERT_THAT(childHandle, testing::NotNull());
    auto child = SVGDocument::CreateFromHandle(childHandle);
    const SVGDocumentHandle nestedHandle = loadChild(child);
    ASSERT_THAT(nestedHandle, testing::NotNull());
    EXPECT_THAT(parent.result().threadingMode(), testing::Eq(parentMode));
    EXPECT_THAT(child.threadingMode(), testing::Eq(kImageMode));
    EXPECT_THAT(nestedHandle->threadingMode(), testing::Eq(kImageMode));
  }
}

INSTANTIATE_TEST_SUITE_P(ProcessingModes, NestedSvgOptionsTest,
                         testing::Values(ProcessingMode::DynamicInteractive,
                                         ProcessingMode::SecureStatic,
                                         ProcessingMode::SecureAnimated));

TEST(SVGParser, PrettyPrintedLargeDocumentsParseWithDefaultOptions) {
  for (const int rectCount : {5'000, 10'000}) {
    std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\">\n";
    svg.reserve(static_cast<std::size_t>(rectCount) * 14 + 64);
    for (int i = 0; i < rectCount; ++i) {
      svg += "  <rect/>\n";
    }
    svg += "</svg>\n";

    ParseWarningSink warnings;
    const auto result = SVGParser::ParseSVG(svg, warnings);
    ASSERT_THAT(result, NoParseError()) << "rectCount=" << rectCount;
    int counted = 0;
    for (auto child = result.result().svgElement().firstChild(); child;
         child = child->nextSibling()) {
      ++counted;
    }
    EXPECT_EQ(counted, rectCount);
  }
}

TEST(SVGParser, TwoThousandBuiltInAndNumericEntitiesParseWithDefaultOptions) {
  std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\"><title>";
  for (int i = 0; i < 1'200; ++i) {
    svg += "&amp;&#45;";
  }
  svg += "</title></svg>";

  ParseWarningSink warnings;
  const auto result = SVGParser::ParseSVG(svg, warnings);
  ASSERT_THAT(result, NoParseError());
}

TEST(SVGParser, ParseXMLDocumentRejectsFloodOfDiscardedNonElementNodes) {
  xml::XMLDocument xmlDocument;
  xml::XMLNode svg = xml::XMLNode::CreateElementNode(xmlDocument, "svg");
  svg.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  xmlDocument.root().appendChild(svg);
  for (int i = 0; i < 20; ++i) {
    svg.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, " "));
  }

  SVGParser::Options options;
  options.maximumTreeNodes = 4;
  ParseWarningSink warnings;
  EXPECT_THAT(SVGParser::ParseXMLDocument(std::move(xmlDocument), warnings, options),
              ParseErrorIs(testing::HasSubstr("tree-node count")));
}

TEST(SVGParser, XLinkHrefMatchesByNamespaceUri) {
  {
    const std::string_view source(
        R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xl="http://www.w3.org/1999/xlink">
             <rect id="a" width="4" height="4"/>
             <use xl:href="#a"/>
           </svg>)");
    ParseWarningSink warnings;
    auto documentResult = SVGParser::ParseSVG(source, warnings);
    ASSERT_THAT(documentResult, NoParseError());
    EXPECT_THAT(warnings.warnings(), ElementsAre());

    const SVGElement use = documentResult.result().querySelector("use").value();
    EXPECT_THAT(use.getAttribute(xml::XMLQualifiedNameRef("xl", "href")),
                testing::Optional(RcString("#a")));
    EXPECT_EQ(use.cast<SVGUseElement>().href(), RcString("#a"));
  }

  {
    const std::string_view unbound(
        R"(<svg xmlns="http://www.w3.org/2000/svg">
             <rect id="a" width="4" height="4"/>
             <use xlink:href="#a"/>
           </svg>)");
    ParseWarningSink warnings;
    auto documentResult = SVGParser::ParseSVG(unbound, warnings);
    ASSERT_THAT(documentResult, NoParseError());
    EXPECT_THAT(warnings.warnings(),
                testing::Contains(ParseErrorIs(testing::HasSubstr("undeclared namespace prefix"))));

    const SVGElement use = documentResult.result().querySelector("use").value();
    EXPECT_EQ(use.cast<SVGUseElement>().href(), RcString());
  }

  {
    const std::string_view wrongUri(
        R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="urn:example:not-xlink">
             <rect id="a" width="4" height="4"/>
             <use xlink:href="#a"/>
           </svg>)");
    ParseWarningSink warnings;
    auto documentResult = SVGParser::ParseSVG(wrongUri, warnings);
    ASSERT_THAT(documentResult, NoParseError());
    EXPECT_THAT(warnings.warnings(), ElementsAre());

    const SVGElement use = documentResult.result().querySelector("use").value();
    EXPECT_EQ(use.cast<SVGUseElement>().href(), RcString());
  }

  {
    const std::string_view precedence(
        R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xl="http://www.w3.org/1999/xlink">
             <rect id="a" width="4" height="4"/>
             <rect id="b" width="4" height="4"/>
             <use id="u1" xl:href="#a" href="#b"/>
             <use id="u2" href="#b" xl:href="#a"/>
           </svg>)");
    ParseWarningSink warnings;
    auto documentResult = SVGParser::ParseSVG(precedence, warnings);
    ASSERT_THAT(documentResult, NoParseError());
    EXPECT_THAT(warnings.warnings(), ElementsAre());

    for (const char* id : {"#u1", "#u2"}) {
      const SVGElement use = documentResult.result().querySelector(id).value();
      EXPECT_EQ(use.cast<SVGUseElement>().href(), RcString("#b"));
    }
  }
}

TEST(SVGParser, NamespaceEditReconcilesComponentBackedHrefs) {
  ParseWarningSink warnings;
  auto documentResult = SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xl="http://www.w3.org/1999/xlink">
           <defs>
             <rect id="target" width="4" height="4"/>
             <linearGradient id="base"/>
             <linearGradient id="grad" xl:href="#base"/>
             <filter id="flt"><feImage id="fe" xl:href="fx.png"/></filter>
           </defs>
           <image id="img" xl:href="picture.png"/>
           <image id="plain-img" href="plain.png" xl:href="xlink.png"/>
           <use id="u" xl:href="#target"/>
         </svg>)",
      warnings);
  ASSERT_THAT(documentResult, NoParseError());
  SVGDocument document = std::move(documentResult).result();

  const auto img = document.querySelector("#img")->cast<SVGImageElement>();
  const auto plainImg = document.querySelector("#plain-img")->cast<SVGImageElement>();
  const auto use = document.querySelector("#u")->cast<SVGUseElement>();
  const auto grad = document.querySelector("#grad")->cast<SVGLinearGradientElement>();
  const auto fe = document.querySelector("#fe")->cast<SVGFEImageElement>();
  const auto feHandle = fe.entityHandle();

  EXPECT_EQ(img.href(), RcString("picture.png"));
  EXPECT_EQ(plainImg.href(), RcString("plain.png"));
  EXPECT_EQ(use.href(), RcString("#target"));
  EXPECT_THAT(grad.href(), testing::Optional(RcString("#base")));
  EXPECT_EQ(feHandle.get<components::FEImageComponent>().href, RcString("fx.png"));
  ASSERT_TRUE(feHandle.all_of<components::ImageComponent>());
  EXPECT_EQ(feHandle.get<components::ImageComponent>().href, RcString("fx.png"));

  const auto replaceNamespaceDecl = [&](std::string_view current, std::string_view replacement) {
    const std::size_t pos = document.source().find(current);
    ASSERT_NE(pos, std::string_view::npos) << current;
    const xml::ApplySourceEditResult edit = document.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(pos), FileOffset::Offset(pos + current.size())},
        .replacement = std::string(replacement),
        .sourceVersion = document.sourceVersion(),
    });
    ASSERT_EQ(edit.diagnostic, std::nullopt);
  };

  constexpr std::string_view kXLinkDecl = R"(xmlns:xl="http://www.w3.org/1999/xlink")";
  constexpr std::string_view kOtherDecl = R"(xmlns:xl="urn:example:not-xlink")";

  // Removing xmlns:xl clears every component-backed XLink href while keeping plain href.
  replaceNamespaceDecl(kXLinkDecl, "");
  EXPECT_EQ(img.href(), RcString());
  EXPECT_EQ(plainImg.href(), RcString("plain.png"));
  EXPECT_EQ(use.href(), RcString());
  EXPECT_EQ(grad.href(), std::nullopt);
  EXPECT_EQ(feHandle.get<components::FEImageComponent>().href, RcString());
  EXPECT_FALSE(feHandle.all_of<components::ImageComponent>());

  // Rebinding xmlns:xl back to the XLink URI restores every component-backed href.
  {
    const std::size_t insertPos = document.source().find('>');
    ASSERT_NE(insertPos, std::string_view::npos);
    const xml::ApplySourceEditResult restore = document.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(insertPos), FileOffset::Offset(insertPos)},
        .replacement = std::string(" ") + std::string(kXLinkDecl),
        .sourceVersion = document.sourceVersion(),
    });
    ASSERT_EQ(restore.diagnostic, std::nullopt);
  }
  EXPECT_EQ(img.href(), RcString("picture.png"));
  EXPECT_EQ(plainImg.href(), RcString("plain.png"));
  EXPECT_EQ(use.href(), RcString("#target"));
  EXPECT_THAT(grad.href(), testing::Optional(RcString("#base")));
  EXPECT_EQ(feHandle.get<components::FEImageComponent>().href, RcString("fx.png"));
  ASSERT_TRUE(feHandle.all_of<components::ImageComponent>());
  EXPECT_EQ(feHandle.get<components::ImageComponent>().href, RcString("fx.png"));

  // Rebinding xmlns:xl to a non-XLink URI clears them again while keeping plain href.
  replaceNamespaceDecl(kXLinkDecl, kOtherDecl);
  EXPECT_EQ(img.href(), RcString());
  EXPECT_EQ(plainImg.href(), RcString("plain.png"));
  EXPECT_EQ(use.href(), RcString());
  EXPECT_EQ(grad.href(), std::nullopt);
  EXPECT_EQ(feHandle.get<components::FEImageComponent>().href, RcString());
  EXPECT_FALSE(feHandle.all_of<components::ImageComponent>());
}

TEST(SVGParser, WellFormednessErrorsEmitWarnings) {
  const auto warningsFor = [](std::string_view source) {
    ParseWarningSink warnings;
    const auto result = SVGParser::ParseSVG(source, warnings);
    EXPECT_THAT(result, NoParseError()) << source;
    return warnings.warnings();
  };

  EXPECT_THAT(
      warningsFor(
          R"(<svg xmlns="http://www.w3.org/2000/svg"><rect fill="red" fill="blue"/></svg>)"),
      testing::Contains(ParseErrorIs(testing::HasSubstr("Duplicate attribute"))));
  EXPECT_THAT(
      warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg"><text>&unknown;</text></svg>)"),
      testing::Contains(ParseErrorIs(testing::HasSubstr("Undeclared entity"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg"><text>AT&T</text></svg>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("Malformed entity"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect data-x="a<b"/></svg>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("contains '<'"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg"><!-- a -- b --></svg>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("contains '--'"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg"><text>a ]]> b</text></svg>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("contains ']]>'"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect x="1"y="2"/></svg>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("whitespace between attributes"))));
  EXPECT_THAT(
      warningsFor(R"(<!DOCTYPE svg><!DOCTYPE svg><svg xmlns="http://www.w3.org/2000/svg"/>)"),
      testing::Contains(ParseErrorIs(testing::HasSubstr("Duplicate DOCTYPE"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg"><!DOCTYPE svg></svg>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("DOCTYPE"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xml="urn:wrong"/>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("xml"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xmlns="urn:wrong"/>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("xmlns"))));
  EXPECT_THAT(warningsFor(R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:p=""/>)"),
              testing::Contains(ParseErrorIs(testing::HasSubstr("empty"))));
}

}  // namespace

}  // namespace donner::svg::parser
