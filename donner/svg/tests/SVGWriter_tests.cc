#include "donner/svg/SVGWriter.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLWriter.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/tests/DocumentParityCheck.h"

namespace donner::svg {
namespace {

using testing::HasSubstr;
using testing::Not;

SVGDocument ParseOrFail(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, NoParseError());
  return std::move(parsed).result();
}

void ExpectRoundTripParity(std::string_view source) {
  SVGDocument original = ParseOrFail(source);
  original.setCanvasSize(64, 64);

  const auto written = WriteSvg(original);
  ASSERT_TRUE(written.has_value()) << written.error();

  SVGDocument reparsed = ParseOrFail(written.value());
  reparsed.setCanvasSize(64, 64);

  tests::DocumentParityOptions options;
  options.checkNodePositions = false;
  options.checkRevision = false;
  options.checkPreparedRenderState = false;
  const tests::ParityReport report = tests::CompareDocumentsParity(original, reparsed, 0, options);
  EXPECT_TRUE(report.ok()) << report << "\nwritten: " << written.value();
}

TEST(SVGWriterTests, RoundTripsDiverseSvgDocuments) {
  constexpr std::string_view kSamples[] = {
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><rect id="r" x="4" y="6" width="20" height="30" fill="red"/><circle id="c" cx="40" cy="30" r="10" stroke="blue"/></svg>)",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient></defs><rect width="40" height="40" fill="url(#g)"/></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><defs><filter id="f"><feGaussianBlur stdDeviation="2"/></filter></defs><rect width="20" height="20" filter="url(#f)"/></svg>)svg",
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><style>/* keep */ rect { fill: green; }</style><rect width="12" height="12"/></svg>)",
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><text x="4" y="16">Hello <tspan font-weight="bold">world</tspan><![CDATA[ & !]]></text></svg>)",
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" width="64" height="64"><defs><rect id="s" width="10" height="10"/></defs><use xlink:href="#s" x="5" y="6"/></svg>)",
  };

  for (const std::string_view sample : kSamples) {
    SCOPED_TRACE(sample);
    ExpectRoundTripParity(sample);
  }
}

TEST(SVGWriterTests, AddsSvgXmlnsForBuiltDocumentsAndRoundTrips) {
  SVGDocument built;
  SVGGElement group = SVGGElement::Create(built);
  ASSERT_TRUE(group.setAttribute("id", "layer").has_value());
  SVGRectElement rect = SVGRectElement::Create(built);
  ASSERT_TRUE(rect.setAttribute("x", "2").has_value());
  ASSERT_TRUE(rect.setAttribute("width", "10").has_value());
  ASSERT_TRUE(rect.setAttribute("height", "8").has_value());
  ASSERT_TRUE(group.appendChild(rect).has_value());
  SVGTextElement text = SVGTextElement::Create(built);
  ASSERT_TRUE(text.setTextContent("hi & bye").has_value());
  ASSERT_TRUE(group.appendChild(text).has_value());
  ASSERT_TRUE(built.svgElement().appendChild(group).has_value());

  const auto written = WriteSvg(built);
  ASSERT_TRUE(written.has_value()) << written.error();
  EXPECT_THAT(written.value(), HasSubstr(R"(xmlns="http://www.w3.org/2000/svg")"));

  SVGDocument reparsed = ParseOrFail(written.value());
  ASSERT_TRUE(reparsed.querySelector("#layer").has_value()) << written.value();
  ASSERT_TRUE(reparsed.querySelector("text").has_value()) << written.value();
  EXPECT_EQ(reparsed.querySelector("text")->textContent(), "hi & bye");
}

TEST(SVGWriterTests, OmitsUseShadowTrees) {
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">)"
      R"(<defs><rect id="tile" width="10" height="10" fill="red"/></defs>)"
      R"(<use id="u" href="#tile" x="4" y="4"/></svg>)";
  SVGDocument document = ParseOrFail(kSource);
  document.setCanvasSize(32, 32);
  (void)document.querySelector("#u")->cast<SVGGraphicsElement>().getBBox();

  const auto written = WriteSvg(document);
  ASSERT_TRUE(written.has_value()) << written.error();
  EXPECT_THAT(written.value(), HasSubstr("<use "));
  EXPECT_THAT(written.value(), Not(HasSubstr("use><rect")));
}

TEST(SVGWriterTests, RefusesUnrepresentableTextContent) {
  SVGDocument document;
  SVGTextElement text = SVGTextElement::Create(document);
  ASSERT_TRUE(text.setTextContent("bad\x01text").has_value());
  ASSERT_TRUE(document.svgElement().appendChild(text).has_value());

  const auto written = WriteSvg(document);
  ASSERT_FALSE(written.has_value());
  EXPECT_EQ(written.error().type, xml::WriteErrorType::InvalidCharacter);
}

TEST(SVGWriterTests, RefusesInvalidElementNames) {
  SVGDocument document = ParseOrFail(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  xml::XMLDocument xmlDoc = document.xmlDocument();
  xml::XMLNode bad = xml::XMLNode::CreateElementNode(xmlDoc, "1invalid");
  xml::XMLNode root = xmlDoc.root().firstChild().value();
  root.appendChild(bad);

  const auto written = WriteSvg(document);
  ASSERT_FALSE(written.has_value());
  EXPECT_EQ(written.error().type, xml::WriteErrorType::InvalidName);
}

TEST(SVGWriterTests, DoesNotDuplicateExistingXmlnsAndEscapesCarriageReturn) {
  SVGDocument document =
      ParseOrFail(R"(<svg xmlns="http://www.w3.org/2000/svg"><text>a</text></svg>)");
  ASSERT_TRUE(document.querySelector("text")->setTextContent("a\rb").has_value());
  const auto written = WriteSvg(document);
  ASSERT_TRUE(written.has_value()) << written.error();
  const std::size_t first = written.value().find("xmlns=");
  ASSERT_NE(first, std::string::npos);
  EXPECT_EQ(written.value().find("xmlns=", first + 1), std::string::npos);
  EXPECT_THAT(written.value(), HasSubstr("a&#13;b"));
}

TEST(SVGWriterTests, AcceptsLexicalQualifiedAttributeNamesAndRefusesMalformedOnes) {
  SVGDocument built;
  ASSERT_TRUE(built.svgElement().setAttribute("xml:space", "preserve").has_value());

  const auto written = WriteSvg(built);
  ASSERT_TRUE(written.has_value()) << written.error();
  EXPECT_THAT(written.value(), HasSubstr(R"(xml:space="preserve")"));

  for (const std::string_view badName : {"a:b:c", ":bad", "bad:"}) {
    SCOPED_TRACE(badName);
    SVGDocument document = ParseOrFail(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
    xml::XMLDocument xmlDoc = document.xmlDocument();
    xml::XMLNode root = xmlDoc.root().firstChild().value();
    root.setAttribute(xml::XMLQualifiedNameRef(badName), "v");

    const auto badWritten = WriteSvg(document);
    ASSERT_FALSE(badWritten.has_value());
    EXPECT_EQ(badWritten.error().type, xml::WriteErrorType::InvalidName);
  }
}

std::vector<std::string> AttachedPrologXmlStylesheets(const SVGDocument& document) {
  std::vector<std::string> instructions;
  const xml::XMLDocument xmlDoc = document.xmlDocument();
  for (std::optional<xml::XMLNode> node = xmlDoc.root().firstChild(); node.has_value();
       node = node->nextSibling()) {
    if (node->type() == xml::XMLNode::Type::Element) {
      break;
    }
    if (node->type() == xml::XMLNode::Type::ProcessingInstruction &&
        node->tagName().name == "xml-stylesheet") {
      instructions.emplace_back(node->value().value_or(RcString()).str());
    }
  }
  return instructions;
}

TEST(SVGWriterTests, PreservesAttachedPrologXmlStylesheetInstructionsInOrder) {
  constexpr std::string_view kSingle = R"(<?xml-stylesheet type="text/css" href="a.css"?>)"
                                       R"(<svg xmlns="http://www.w3.org/2000/svg"><rect/></svg>)";
  const SVGDocument singleDoc = ParseOrFail(kSingle);
  const auto singleWritten = WriteSvg(singleDoc);
  ASSERT_TRUE(singleWritten.has_value()) << singleWritten.error();
  EXPECT_EQ(singleWritten.value(), kSingle);

  constexpr std::string_view kTwo =
      R"(<?xml-stylesheet type="text/css" href="a.css"?>)"
      R"(<?xml-stylesheet type="text/css" media="screen" href="b.css"?>)"
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect/></svg>)";
  const SVGDocument twoDoc = ParseOrFail(kTwo);
  const auto twoWritten = WriteSvg(twoDoc);
  ASSERT_TRUE(twoWritten.has_value()) << twoWritten.error();
  EXPECT_EQ(twoWritten.value(), kTwo);

  const SVGDocument reparsed = ParseOrFail(twoWritten.value());
  EXPECT_EQ(AttachedPrologXmlStylesheets(reparsed), AttachedPrologXmlStylesheets(twoDoc));
}

}  // namespace
}  // namespace donner::svg
