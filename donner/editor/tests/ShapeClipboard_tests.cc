/// @file
/// Unit tests for the shape clipboard helpers.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/editor/ShapeClipboardCommands.h"
#include "donner/editor/ShapeClipboardPayload.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGMarkerElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGPolylineElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGSymbolElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {

namespace {

using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Optional;

/// Parse \p svg into a source-backed SVGDocument, asserting success.
svg::SVGDocument Parse(std::string_view svg) {
  ParseWarningSink sink;
  auto result = svg::parser::SVGParser::ParseSVG(svg, sink);
  EXPECT_FALSE(result.hasError()) << "parse failed for: " << svg;
  return result.result();
}

void PrepareStyledDocument(svg::SVGDocument& document) {
  // Run the public render-tree preflight so the data: stylesheet imports are available just
  // as they are when copying an element from a prepared editor document.
  EXPECT_EQ(document.preflightFontResourcesForElement(document.svgElement()).status,
            svg::FontResourcePreflight::Status::Ready);
}

/// Collect the selected elements named by \p ids from \p document.
std::vector<svg::SVGElement> Select(svg::SVGDocument& document,
                                    const std::vector<std::string>& ids) {
  std::vector<svg::SVGElement> selection;
  for (const std::string& id : ids) {
    auto element = document.querySelector("#" + id);
    EXPECT_TRUE(element.has_value()) << "missing #" << id;
    if (element.has_value()) {
      selection.push_back(*element);
    }
  }
  return selection;
}

/// Matches a paste that succeeded with no error.
auto PasteSucceeded() {
  return AllOf(Field("error", &PasteShapesResult::error, IsEmpty()),
               Field("ok", &PasteShapesResult::ok, true));
}

constexpr std::string_view kTwoRects =
    R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<rect id="a" x="0" y="0" width="10" height="10" fill="red"/>
<rect id="b" x="20" y="20" width="10" height="10" fill="blue"/>
</svg>)";

}  // namespace

TEST(ShapeClipboardPayload, HeaderedRoundTrip) {
  ShapeClipboardPayload payload;
  payload.svgFragment = R"(<rect id="a" x="0" y="0" width="10" height="10"/>)";
  payload.sourceElementIds = {"a", ""};
  payload.wasGroupSelection = false;
  payload.documentBounds = Box2d(Vector2d(1.0, 2.0), Vector2d(3.0, 4.0));

  const std::string text = payload.toClipboardText();
  EXPECT_THAT(text, HasSubstr(std::string(ShapeClipboardPayload::kHeader)));

  std::optional<ShapeClipboardPayload> parsed = ShapeClipboardPayload::parse(text);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->svgFragment, payload.svgFragment);
  EXPECT_EQ(parsed->sourceElementIds, payload.sourceElementIds);
  EXPECT_FALSE(parsed->wasGroupSelection);
  ASSERT_TRUE(parsed->documentBounds.has_value());
  EXPECT_DOUBLE_EQ(parsed->documentBounds->topLeft.x, 1.0);
  EXPECT_DOUBLE_EQ(parsed->documentBounds->bottomRight.y, 4.0);
}

TEST(ShapeClipboardPayload, EscapedIdsAndGroupSelectionRoundTrip) {
  ShapeClipboardPayload payload;
  payload.svgFragment = R"(<g id="group"><rect id="a,b"/><circle id="c\d"/></g>)";
  payload.sourceElementIds = {"a,b", R"(c\d)", ""};
  payload.wasGroupSelection = true;

  const std::string text = payload.toClipboardText();
  EXPECT_THAT(text, HasSubstr(R"(ids: a\,b,c\\d,)"));
  EXPECT_THAT(text, HasSubstr("group-selection: 1"));

  std::optional<ShapeClipboardPayload> parsed = ShapeClipboardPayload::parse(text);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->svgFragment, payload.svgFragment);
  EXPECT_EQ(parsed->sourceElementIds, payload.sourceElementIds);
  EXPECT_TRUE(parsed->wasGroupSelection);
  EXPECT_FALSE(parsed->documentBounds.has_value());
}

TEST(ShapeClipboardPayload, HeaderlessTextIsBestEffortFragment) {
  const std::string raw = R"(<rect id="z" x="0" y="0" width="5" height="5"/>)";
  std::optional<ShapeClipboardPayload> parsed = ShapeClipboardPayload::parse(raw);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->svgFragment, raw);
  EXPECT_TRUE(parsed->sourceElementIds.empty());
  EXPECT_FALSE(parsed->documentBounds.has_value());
}

TEST(ShapeClipboardPayload, EmptyTextRejected) {
  EXPECT_FALSE(ShapeClipboardPayload::parse("").has_value());
  EXPECT_FALSE(ShapeClipboardPayload::parse("   \n\t ").has_value());
}

TEST(ShapeClipboardPayload, HeaderedTextWithoutFragmentRejected) {
  EXPECT_FALSE(ShapeClipboardPayload::parse(ShapeClipboardPayload::kHeader).has_value());
  EXPECT_FALSE(
      ShapeClipboardPayload::parse(std::string(ShapeClipboardPayload::kHeader) + "\nids: a")
          .has_value());
  EXPECT_FALSE(ShapeClipboardPayload::parse(std::string(ShapeClipboardPayload::kHeader) + "\n\n")
                   .has_value());
}

TEST(ShapeClipboardPayload, MalformedMetadataIgnoredButFragmentSurvives) {
  const std::string text = std::string(ShapeClipboardPayload::kHeader) +
                           R"(
metadata without colon
unknown: ignored
ids:
bounds: 1 2 3 nope
group-selection: true

<rect id="z" width="5" height="5"/>)";

  std::optional<ShapeClipboardPayload> parsed = ShapeClipboardPayload::parse(text);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->svgFragment, R"(<rect id="z" width="5" height="5"/>)");
  EXPECT_TRUE(parsed->sourceElementIds.empty());
  EXPECT_TRUE(parsed->wasGroupSelection);
  EXPECT_FALSE(parsed->documentBounds.has_value());
}

TEST(ShapeClipboardPayload, IncompleteBoundsMetadataIgnored) {
  const std::string text = std::string(ShapeClipboardPayload::kHeader) +
                           R"(
bounds: 1 2 3

<rect id="z" width="5" height="5"/>)";

  std::optional<ShapeClipboardPayload> parsed = ShapeClipboardPayload::parse(text);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->svgFragment, R"(<rect id="z" width="5" height="5"/>)");
  EXPECT_FALSE(parsed->documentBounds.has_value());
}

TEST(ShapeClipboardPayload, RejectsInvalidBoundsNumbersByPosition) {
  for (const std::string& bounds : {"bad 2 3 4", "1 bad 3 4", "1 2 bad 4", "1 2 3 4px"}) {
    const std::string text = std::string(ShapeClipboardPayload::kHeader) + "\nbounds: " + bounds +
                             "\n\n<rect id=\"z\" width=\"5\" height=\"5\"/>";

    std::optional<ShapeClipboardPayload> parsed = ShapeClipboardPayload::parse(text);
    ASSERT_TRUE(parsed.has_value()) << bounds;
    EXPECT_EQ(parsed->svgFragment, R"(<rect id="z" width="5" height="5"/>)") << bounds;
    EXPECT_FALSE(parsed->documentBounds.has_value()) << bounds;
  }
}

TEST(ShapeClipboardPayload, WhitespaceOnlyTerminatorWithoutNewlineRejected) {
  EXPECT_FALSE(
      ShapeClipboardPayload::parse(std::string(ShapeClipboardPayload::kHeader) + "\nids: a\n   ")
          .has_value());
}

TEST(ShapeClipboardPayload, TrailingEscapedIdDropsDanglingEscape) {
  const std::string text = std::string(ShapeClipboardPayload::kHeader) +
                           R"(
ids: first\

<rect id="z" width="5" height="5"/>)";

  std::optional<ShapeClipboardPayload> parsed = ShapeClipboardPayload::parse(text);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->sourceElementIds, std::vector<std::string>{"first"});
}

TEST(ShapeClipboardCommands, CopySerializesStableFragment) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::vector<svg::SVGElement> selection = Select(document, {"a"});

  std::optional<ShapeClipboardPayload> payload = copySelectionToPayload(document, selection);
  ASSERT_TRUE(payload.has_value());
  // The fragment is the source-store substring, so the id and geometry survive
  // verbatim.
  EXPECT_THAT(payload->svgFragment, HasSubstr("id=\"a\""));
  EXPECT_THAT(payload->svgFragment, HasSubstr("width=\"10\""));
  EXPECT_THAT(payload->sourceElementIds, ElementsAre("a"));

  // Copy is deterministic: copying the same selection twice yields identical
  // fragment bytes.
  std::optional<ShapeClipboardPayload> payload2 = copySelectionToPayload(document, selection);
  ASSERT_TRUE(payload2.has_value());
  EXPECT_EQ(payload2->svgFragment, payload->svgFragment);
}

TEST(ShapeClipboardCommands, CrossDocumentPasteKeepsIdSelectorAppearance) {
  svg::SVGDocument source = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>@import url("data:text/css,%23r%7Bfill:red%7D");</style>
    <rect id="r" width="10" height="10"/>
  </svg>)svg");
  PrepareStyledDocument(source);
  const auto original = source.querySelector("#r");
  ASSERT_TRUE(original);
  const auto payload = copySelectionToPayload(source, Select(source, {"r"}));
  ASSERT_TRUE(payload);
  EXPECT_THAT(payload->svgFragment, HasSubstr("fill: red"));

  svg::SVGDocument destination = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="r" width="1" height="1"/>
  </svg>)svg");
  const PasteShapesResult pasted =
      pasteShapes(destination, *payload, PastePlacement::InFrontNoOffset);
  ASSERT_THAT(pasted, PasteSucceeded());
  const auto copy = destination.querySelector("#r_pasted");
  ASSERT_TRUE(copy);
  EXPECT_EQ(copy->getComputedStyle().fill.get(), original->getComputedStyle().fill.get());
}

TEST(ShapeClipboardCommands, CopyEscapesMatchedStringsIdentifiersAndTokenBoundaries) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>#r { font-family: 'A"B', 'C\\D', Two\ Words, One/**/Two; }</style>
    <rect id="r" width="5" height="5"/>
  </svg>)svg");
  PrepareStyledDocument(document);
  const auto original = document.querySelector("#r");
  ASSERT_TRUE(original);
  const auto families = original->getComputedStyle().fontFamily.get();
  ASSERT_THAT(families, Optional(ElementsAre(RcString("A\"B"), RcString("C\\D"),
                                             RcString("Two Words"), RcString("One Two"))));

  const auto payload = copySelectionToPayload(document, {*original});
  ASSERT_TRUE(payload);
  ASSERT_THAT(pasteShapes(document, *payload, PastePlacement::InFrontNoOffset), PasteSucceeded());
  svg::SVGDocument reparsed = Parse(document.source());
  const auto copy = reparsed.querySelector("#r_pasted");
  ASSERT_TRUE(copy);
  EXPECT_THAT(copy->getComputedStyle().fontFamily.get(),
              Optional(testing::ElementsAreArray(*families)));
}

TEST(ShapeClipboardCommands, CopyEscapesRenamedUrlsInMatchedDeclarations) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>#r { fill: url(#paint\)); stroke: url("#a\"b") }</style>
    <g id="art">
      <linearGradient id="paint)"/>
      <linearGradient id="a&quot;b"/>
      <rect id="r" width="5" height="5"/>
    </g>
  </svg>)svg");
  PrepareStyledDocument(document);
  const auto payload = copySelectionToPayload(document, Select(document, {"art"}));
  ASSERT_TRUE(payload);
  ASSERT_THAT(pasteShapes(document, *payload, PastePlacement::InFrontNoOffset), PasteSucceeded());
  svg::SVGDocument reparsed = Parse(document.source());
  const auto copy = reparsed.querySelector("#r_pasted");
  ASSERT_TRUE(copy);
  EXPECT_THAT(copy->getAttribute("style"), Optional(HasSubstr(R"css(url(#paint\29 _pasted))css")));
  EXPECT_THAT(copy->getAttribute("style"), Optional(HasSubstr(R"css(url("#a\"b_pasted"))css")));
}

TEST(ShapeClipboardCommands, ClassOnlyMatchesShareTheCopyQueryBudget) {
  // The class stays live, so no inline snapshot is needed. Its declaration still has to be
  // projected for every matching element and must count against the shared query limit.
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>.tone { font-family: )svg";
  source += std::string(4096, 'x');
  source += R"svg(; }</style><g id="group">)svg";
  for (int i = 0; i < 1024; ++i) {
    source += R"svg(<rect class="tone" width="1" height="1"/>)svg";
  }
  source += "</g></svg>";
  svg::SVGDocument document = Parse(source);
  PrepareStyledDocument(document);
  const auto group = Select(document, {"group"});
  ASSERT_THAT(group, testing::SizeIs(1));
  Registry& registry = *document.svgElement().entityHandle().registry();
  const auto entitiesBefore = registry.storage<Entity>().size();
  EXPECT_FALSE(copySelectionToPayload(document, group));
  EXPECT_THAT(CloneElementsWithUniqueIds(document, group), IsEmpty());
  EXPECT_EQ(registry.storage<Entity>().size(), entitiesBefore);
}

TEST(ShapeClipboardCommands, ClassOnlyStyleStaysLiveOnDuplicate) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>@import url("data:text/css,.unrelated%7Bstroke:green%7D");
      #r { stroke: red; }
      .tone { fill: red; }
    </style>
    <rect id="r" class="tone" width="10" height="10"/>
  </svg>)svg");
  PrepareStyledDocument(document);
  const auto originals = Select(document, {"r"});
  const auto copies = CloneElementsWithUniqueIds(document, originals);
  ASSERT_THAT(copies, testing::SizeIs(1));
  ASSERT_THAT(copies[0].getAttribute("style"), Optional(testing::_));
  EXPECT_THAT(copies[0].getAttribute("style"), Optional(HasSubstr("stroke: red")));
  EXPECT_THAT(copies[0].getAttribute("style"), Optional(Not(HasSubstr("fill"))))
      << "an unaffected class property stays in the sheet";
  ASSERT_TRUE(document.insertElement(document.svgElement(), copies[0]).applied);

  const auto style = document.querySelector("style");
  ASSERT_TRUE(style);
  style->cast<svg::SVGStyleElement>().setContents(".tone { fill: blue; } #r { stroke: red; }");
  EXPECT_EQ(copies[0].getComputedStyle().fill.get(),
            document.querySelector("#r")->getComputedStyle().fill.get());
}

TEST(ShapeClipboardCommands, CopyEmptySelectionReturnsNullopt) {
  svg::SVGDocument document = Parse(kTwoRects);
  EXPECT_FALSE(copySelectionToPayload(document, {}).has_value());
}

TEST(ShapeClipboardCommands, CopyProgrammaticElementWithoutSourceMappingReturnsNullopt) {
  svg::SVGDocument document;
  svg::SVGRectElement rect = svg::SVGRectElement::Create(document);
  document.svgElement().appendChild(rect);

  EXPECT_FALSE(copySelectionToPayload(document, {rect}).has_value());
}

TEST(ShapeClipboardCommands, CopySkipsProgrammaticSiblingsButKeepsSourceBackedSelection) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::vector<svg::SVGElement> selection = Select(document, {"a"});
  svg::SVGRectElement programmatic = svg::SVGRectElement::Create(document);
  selection.push_back(programmatic);

  std::optional<ShapeClipboardPayload> payload = copySelectionToPayload(document, selection);

  ASSERT_TRUE(payload.has_value());
  EXPECT_THAT(payload->svgFragment, HasSubstr("id=\"a\""));
  EXPECT_THAT(payload->svgFragment, Not(HasSubstr("<rect/>")));
  EXPECT_THAT(payload->sourceElementIds, ::testing::ElementsAre("a"));
  EXPECT_FALSE(payload->wasGroupSelection);
  ASSERT_TRUE(payload->documentBounds.has_value());
}

TEST(ShapeClipboardCommands, CopySkipsSelectionWithClearedSourceLocation) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::vector<svg::SVGElement> selection = Select(document, {"a", "b"});
  selection.front().withWriteAccess([](svg::DocumentWriteAccess&, EntityHandle handle) {
    std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(handle);
    ASSERT_TRUE(xmlNode.has_value());
    xmlNode->clearSourceLocation();
  });

  std::optional<ShapeClipboardPayload> payload = copySelectionToPayload(document, selection);

  ASSERT_TRUE(payload.has_value());
  EXPECT_THAT(payload->svgFragment, Not(HasSubstr("id=\"a\"")));
  EXPECT_THAT(payload->svgFragment, HasSubstr("id=\"b\""));
  EXPECT_THAT(payload->sourceElementIds, ElementsAre("b"));
}

TEST(ShapeClipboardCommands, CopySkipsSelectionWithInvertedSourceRange) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::vector<svg::SVGElement> selection = Select(document, {"a", "b"});
  selection.front().withWriteAccess([](svg::DocumentWriteAccess&, EntityHandle handle) {
    std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(handle);
    ASSERT_TRUE(xmlNode.has_value());
    xmlNode->setSourceStartOffset(FileOffset::Offset(10));
    xmlNode->setSourceEndOffset(FileOffset::Offset(5));
  });

  std::optional<ShapeClipboardPayload> payload = copySelectionToPayload(document, selection);

  ASSERT_TRUE(payload.has_value());
  EXPECT_THAT(payload->svgFragment, Not(HasSubstr("id=\"a\"")));
  EXPECT_THAT(payload->svgFragment, HasSubstr("id=\"b\""));
  EXPECT_THAT(payload->sourceElementIds, ElementsAre("b"));
}

TEST(ShapeClipboardCommands, CopyGroupSelectionMarksPayloadAsGroupSelection) {
  constexpr std::string_view kGrouped =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<g id="group"><rect id="inside" x="0" y="0" width="10" height="10"/></g>
</svg>)";
  svg::SVGDocument document = Parse(kGrouped);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"group"}));

  ASSERT_TRUE(payload.has_value());
  EXPECT_TRUE(payload->wasGroupSelection);
  EXPECT_THAT(payload->svgFragment, HasSubstr("<g id=\"group\">"));
  EXPECT_THAT(payload->sourceElementIds, ::testing::ElementsAre("group"));
  EXPECT_FALSE(payload->documentBounds.has_value())
      << "group-only selections do not have geometry bounds of their own";
}

TEST(ShapeClipboardCommands, PasteInsertsInsideRootAndOffsets) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"a"}));
  ASSERT_TRUE(payload.has_value());

  PasteShapesResult result = pasteShapes(document, *payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  const std::size_t close = source.rfind("</svg>");
  ASSERT_NE(close, std::string::npos);
  EXPECT_THAT(source.substr(0, close), HasSubstr("translate(20,20)"));
  EXPECT_EQ(source.find("</svg>", close + 1), std::string::npos)
      << "paste must not add content after the root close tag";

  // Colliding id "a" is renamed deterministically.
  EXPECT_THAT(source, HasSubstr("id=\"a_pasted\""));
  EXPECT_THAT(result.pastedElementIds, ElementsAre("a_pasted"));
  EXPECT_TRUE(document.querySelector("#a").has_value());
  EXPECT_TRUE(document.querySelector("#a_pasted").has_value());

  // The updated source still parses cleanly.
  svg::SVGDocument reparsed = Parse(source);
  EXPECT_TRUE(reparsed.querySelector("#a").has_value());
  EXPECT_TRUE(reparsed.querySelector("#a_pasted").has_value());
}

TEST(ShapeClipboardCommands, PasteSkipsIdsThatADanglingReferenceNames) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="a" width="10" height="10"/>
  <use id="u" href="#a_pasted"/>
</svg>)svg");
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"a"}));
  ASSERT_TRUE(payload.has_value());

  PasteShapesResult result = pasteShapes(document, *payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;
  EXPECT_THAT(result.pastedElementIds, ElementsAre("a_pasted2"))
      << "the dangling <use> would otherwise start rendering the pasted copy";
}

TEST(ShapeClipboardCommands, PasteWithoutIdSelectsGeneratedWrapper) {
  svg::SVGDocument document = Parse(kTwoRects);
  ShapeClipboardPayload payload;
  payload.svgFragment = R"(<circle cx="5" cy="6" r="4"/>)";

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  ASSERT_EQ(result.pastedElementIds.size(), 1u);
  EXPECT_EQ(result.pastedElementIds[0], "donner-paste_pasted");
  EXPECT_THAT(std::string(document.source()), HasSubstr("id=\"donner-paste_pasted\""));
}

TEST(ShapeClipboardCommands, PasteRegeneratesIdsDeterministically) {
  svg::SVGDocument doc1 = Parse(kTwoRects);
  svg::SVGDocument doc2 = Parse(kTwoRects);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(doc1, Select(doc1, {"a", "b"}));
  ASSERT_TRUE(payload.has_value());

  PasteShapesResult first = pasteShapes(doc1, *payload, PastePlacement::EndOfRootOffset);
  PasteShapesResult second = pasteShapes(doc2, *payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(first.ok);
  ASSERT_TRUE(second.ok);
  // Same inputs produce identical id assignment and source output.
  EXPECT_EQ(first.pastedElementIds, second.pastedElementIds);
  EXPECT_EQ(std::string(doc1.source()), std::string(doc2.source()));
  EXPECT_THAT(first.pastedElementIds, ElementsAre("a_pasted", "b_pasted"));
}

TEST(ShapeClipboardCommands, PasteUniqueIdsKeepsFragmentIdsAndIgnoresIdSubstrings) {
  svg::SVGDocument document = Parse(kTwoRects);
  ShapeClipboardPayload payload;
  payload.svgFragment =
      R"(<rect gradientid="ignored" id='fresh' x="1" y="2" width="3" height="4"/>)";
  payload.sourceElementIds = {"fresh"};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  EXPECT_THAT(result.pastedElementIds, ::testing::ElementsAre("fresh"));
  EXPECT_THAT(source, HasSubstr("gradientid=\"ignored\""));
  EXPECT_THAT(source, HasSubstr("id=\"fresh\""));
  EXPECT_THAT(source, Not(HasSubstr("fresh_pasted")));
}

TEST(ShapeClipboardCommands, PasteIdRepairIgnoresNonReferenceAndEmptyReferenceTokens) {
  svg::SVGDocument document = Parse(kTwoRects);
  ShapeClipboardPayload payload;
  payload.svgFragment =
      R"SVG(<rect data-id="ignored" id="a" fill="url(#)" href="not-a-fragment" x="1" y="2" width="3" height="4"/>)SVG";
  payload.sourceElementIds = {"a"};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  EXPECT_THAT(result.pastedElementIds, ::testing::ElementsAre("a_pasted"));
  EXPECT_THAT(source, HasSubstr("data-id=\"ignored\""));
  EXPECT_THAT(source, HasSubstr("id=\"a_pasted\""));
  EXPECT_THAT(source, HasSubstr("fill=\"url(#)\""));
  EXPECT_THAT(source, HasSubstr("href=\"not-a-fragment\""));
}

TEST(ShapeClipboardCommands, PasteRepairsUrlAndHrefReferencesToRenamedIds) {
  constexpr std::string_view kDestination =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<defs><linearGradient id="grad"/></defs>
<rect id="shape" x="0" y="0" width="10" height="10"/>
</svg>)";
  svg::SVGDocument document = Parse(kDestination);
  ShapeClipboardPayload payload;
  payload.svgFragment =
      R"SVG(<defs><linearGradient id='grad'><stop offset="0" stop-color="red"/></linearGradient></defs>
<rect id="shape" x="1" y="1" width="10" height="10" fill="url(#grad)"/>
<use xlink:href='#shape'/>)SVG";
  payload.sourceElementIds = {"shape"};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  EXPECT_THAT(result.pastedElementIds, ::testing::ElementsAre("shape_pasted"));
  EXPECT_THAT(source, HasSubstr("id=\"grad_pasted\""));
  EXPECT_THAT(source, HasSubstr("fill=\"url(#grad_pasted)\""));
  EXPECT_THAT(source, HasSubstr("xlink:href=\"#shape_pasted\""));
}

TEST(ShapeClipboardCommands, PasteRepairsEncodedAndPaddedReferences) {
  svg::SVGDocument document = Parse(R"(<svg xmlns="http://www.w3.org/2000/svg">
<defs><linearGradient id="a b"/><linearGradient id="a%20b"/></defs>
<rect id="shape" width="10" height="10"/>
</svg>)");
  ShapeClipboardPayload payload;
  payload.svgFragment =
      R"SVG(<linearGradient id="a b"/><linearGradient id="a%20b"/>
<rect id="shape" width="10" height="10" fill="url(#a%20b)" stroke="url('#a%2520b')"/>
<use href=" #shape "/>)SVG";
  payload.sourceElementIds = {"shape"};

  const PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  EXPECT_THAT(source, HasSubstr("id=\"a b_pasted\""));
  EXPECT_THAT(source, HasSubstr("id=\"a%20b_pasted\""));
  EXPECT_THAT(source, HasSubstr("stroke=\"url('#a%2520b_pasted')\""));
  EXPECT_THAT(source, HasSubstr("href=\"#shape_pasted\""));
  const std::optional<svg::SVGElement> pasted = document.querySelector("#shape_pasted");
  ASSERT_THAT(pasted, testing::Ne(std::nullopt));
  const std::optional<RcString> fill = pasted->getAttribute("fill");
  ASSERT_THAT(fill, testing::Ne(std::nullopt));
  // The space may be written as a CSS escape or in quotes; either way it is not percent-encoded.
  EXPECT_THAT(fill->str(), testing::AllOf(HasSubstr("_pasted"), testing::Not(HasSubstr("%"))));
}

TEST(ShapeClipboardCommands, PasteFindsEncodedReferencesInTheDestination) {
  svg::SVGDocument document = Parse(R"(<svg xmlns="http://www.w3.org/2000/svg">
<linearGradient id="a b"/><rect id="r" width="1" height="1"/></svg>)");
  ShapeClipboardPayload payload;
  payload.svgFragment = R"SVG(<rect id="shape" width="10" height="10" fill="url(#a%20b)"/>)SVG";
  payload.sourceElementIds = {"shape"};

  const PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;
  EXPECT_THAT(std::string(document.source()), HasSubstr("fill=\"url(#a%20b)\""));
}

TEST(ShapeClipboardCommands, PasteRepairsReferencesWithIdTokenCharacters) {
  constexpr std::string_view kDestination =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<defs><linearGradient id="a:b.c_d-1"/></defs>
<rect id="shape" x="0" y="0" width="10" height="10"/>
</svg>)";
  svg::SVGDocument document = Parse(kDestination);
  ShapeClipboardPayload payload;
  payload.svgFragment =
      R"SVG(<defs><linearGradient id="a:b.c_d-1"/></defs>
<style>.shape { fill: url(#a:b.c_d-1); }</style>
<rect id="shape" x="1" y="1" width="10" height="10" fill="url(#a:b.c_d-1)" href="#shape"/>)SVG";
  payload.sourceElementIds = {"shape", ""};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  EXPECT_THAT(result.pastedElementIds, ::testing::ElementsAre("shape_pasted"));
  EXPECT_THAT(source, HasSubstr("id=\"a:b.c_d-1_pasted\""));
  EXPECT_THAT(source, HasSubstr("fill=\"url(#a:b.c_d-1_pasted)\""));
  EXPECT_THAT(source, HasSubstr("fill: url(#a:b.c_d-1_pasted)"));
  EXPECT_THAT(source, HasSubstr("href=\"#shape_pasted\""));
}

TEST(ShapeClipboardCommands, PasteRepairsInternalAnimationTimingReferences) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="outside"/>
  <g id="art">
    <rect id="r&amp;x" begin="r&amp;x.click"/>
    <animate id="pulse" attributeName="opacity" from="1" to="0"
      begin=" r&amp;x.click + 1s ; outside.end - 2s; click; 3s; r&amp;x.end +"
      end="outside.click; r&amp;x.end + 4s" dur="1s"/>
  </g>
</svg>)svg");
  const std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"art"}));
  ASSERT_TRUE(payload.has_value());

  const PasteShapesResult result = pasteShapes(document, *payload, PastePlacement::EndOfRootOffset);
  ASSERT_THAT(result, PasteSucceeded());
  const std::optional<svg::SVGElement> animation = document.querySelector("#pulse_pasted");
  ASSERT_THAT(animation, Not(std::nullopt));
  EXPECT_THAT(
      animation->getAttribute("begin"),
      Optional(RcString(" r&x_pasted.click + 1s ; outside.end - 2s; click; 3s; r&x.end +")));
  EXPECT_THAT(animation->getAttribute("end"),
              Optional(RcString("outside.click; r&x_pasted.end + 4s")));

  const std::optional<svg::SVGElement> pastedGroup = document.querySelector("#art_pasted");
  ASSERT_THAT(pastedGroup, Not(std::nullopt));
  const std::optional<svg::SVGElement> pastedRect = pastedGroup->firstChild();
  ASSERT_THAT(pastedRect, Not(std::nullopt));
  EXPECT_THAT(pastedRect->getAttribute("begin"), Optional(RcString("r&x.click")))
      << "a begin-shaped attribute on a non-animation element is not SMIL timing";
  EXPECT_THAT(document.dispatchAnimationEvent("click", *pastedRect), ::testing::IsTrue())
      << "the copied eventbase resolves to the copied rect";
  EXPECT_THAT(std::string(document.source()), HasSubstr(R"(id="r&amp;x_pasted")"));
}

TEST(ShapeClipboardCommands, PasteRepairsAnimatedHrefValues) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <g id="outside"/>
  <g id="art">
    <g id="b"/>
    <use href="#b">
      <animate id="list" attributeName="href" values="#outside; #b ;#%62"/>
      <animate id="ends" attributeName="xlink:href" from="#b" to="#b" by="#b"/>
      <set id="set" attributeName="href" to="#b"/>
      <animate id="color" attributeName="fill" values="#b;#c" to="#b"/>
    </use>
  </g>
</svg>)svg");
  const std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"art"}));
  ASSERT_THAT(payload.has_value(), ::testing::IsTrue());
  ASSERT_THAT(pasteShapes(document, *payload, PastePlacement::EndOfRootOffset), PasteSucceeded());

  const auto pasted = [&document](std::string_view id, std::string_view name) {
    const auto element = document.querySelector("#" + std::string(id) + "_pasted");
    return element ? element->getAttribute(name) : std::nullopt;
  };
  EXPECT_THAT(pasted("list", "values"), Optional(RcString("#outside; #b_pasted ;#b_pasted")));
  for (const std::string_view name : {"from", "to", "by"}) {
    EXPECT_THAT(pasted("ends", name), Optional(RcString("#b_pasted"))) << name;
  }
  EXPECT_THAT(pasted("set", "to"), Optional(RcString("#b_pasted")));
  EXPECT_THAT(pasted("color", "values"), Optional(RcString("#b;#c")));
  EXPECT_THAT(pasted("color", "to"), Optional(RcString("#b")));
}

TEST(ShapeClipboardCommands, PasteKeepsAnAnimatedHrefToAMissingElement) {
  svg::SVGDocument document =
      Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="a"/></svg>)svg");
  ShapeClipboardPayload payload;
  payload.svgFragment = R"svg(<g id="a"/>
    <use id="u" href="#a"><animate id="list" attributeName="href" values="#a;#b"/></use>)svg";
  payload.sourceElementIds = {"u"};

  ASSERT_THAT(pasteShapes(document, payload, PastePlacement::EndOfRootOffset), PasteSucceeded());
  const auto animation = document.querySelector("#list");
  ASSERT_THAT(animation, Not(std::nullopt));
  EXPECT_THAT(animation->getAttribute("values"), Optional(RcString("#a_pasted;#b")));
}

TEST(ShapeClipboardCommands, RefusalShortensALongIdBetweenCharacters) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg"/>)svg");
  // The two-byte character covers bytes 99 and 100, so the cut goes before it.
  const std::string start(99, 'a');
  ShapeClipboardPayload payload;
  payload.svgFragment = "<use href=\"#" + start + "\xC3\xA9" + "tail\"/>";

  const PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  EXPECT_FALSE(result.ok);
  EXPECT_THAT(result.error, HasSubstr("'#" + start + "...'"));
}

TEST(ShapeClipboardCommands, PastedIdsDoNotCaptureAMissingAnimatedHref) {
  svg::SVGDocument document =
      Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="a"/></svg>)svg");
  ShapeClipboardPayload payload;
  payload.svgFragment = R"svg(<g id="a"/><use id="u" href="#a">
    <animate id="list" attributeName="href" values="#a;#a_pasted"/></use>)svg";
  payload.sourceElementIds = {"a", "u"};

  ASSERT_THAT(pasteShapes(document, payload, PastePlacement::EndOfRootOffset), PasteSucceeded());
  const auto animation = document.querySelector("#list");
  ASSERT_THAT(animation, Not(std::nullopt));
  EXPECT_THAT(animation->getAttribute("values"), Optional(RcString("#a_pasted2;#a_pasted")));
}

TEST(ShapeClipboardCommands, PasteAcceptsAnimatedHrefTargetsInTheFragment) {
  svg::SVGDocument document =
      Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="a"/></svg>)svg");
  ShapeClipboardPayload payload;
  payload.svgFragment = R"svg(<g id="a"/><g id="b"/>
    <use id="u" href="#a"><animate id="list" attributeName="href" values="#a;#b"/></use>)svg";
  payload.sourceElementIds = {"u"};

  ASSERT_THAT(pasteShapes(document, payload, PastePlacement::EndOfRootOffset), PasteSucceeded());
  const auto animation = document.querySelector("#list");
  ASSERT_THAT(animation, Not(std::nullopt));
  EXPECT_THAT(animation->getAttribute("values"), Optional(RcString("#a_pasted;#b")));
}

TEST(ShapeClipboardCommands, PasteAcceptsAnimatedLinksToOtherDocuments) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg"/>)svg");
  ShapeClipboardPayload payload;
  payload.svgFragment = R"svg(<a id="link" href="https://example.com/">
    <animate id="list" attributeName="href" values="https://example.com/#b;other.svg#c;other.svg"/>
    <set id="set" attributeName="href" to="https://example.com/#b"/></a>)svg";
  payload.sourceElementIds = {"link"};

  ASSERT_THAT(pasteShapes(document, payload, PastePlacement::EndOfRootOffset), PasteSucceeded());
  const auto list = document.querySelector("#list");
  const auto set = document.querySelector("#set");
  ASSERT_THAT(list, Not(std::nullopt));
  ASSERT_THAT(set, Not(std::nullopt));
  EXPECT_THAT(list->getAttribute("values"),
              Optional(RcString("https://example.com/#b;other.svg#c;other.svg")));
  EXPECT_THAT(set->getAttribute("to"), Optional(RcString("https://example.com/#b")));
}

TEST(ShapeClipboardCommands, PasteChecksExternalTimingSourcesBeforeInsertingAnything) {
  ShapeClipboardPayload payload;
  payload.svgFragment = R"svg(<g id="art" xmlns:s="http://www.w3.org/2000/svg" xmlns:x="urn:test">
    <rect id="r" begin="other.click"/>
    <animate xmlns="urn:test" begin="foreign.click"/>
    <s:set id="pulse" attributeName="opacity" to="0" x:end="ignored.end"
           begin="click; trigger.click + 1s; bad.end +" end="r.click; earlier.end"/>
  </g>)svg";
  for (std::string_view missing : {"trigger", "earlier"}) {
    const std::string source =
        missing == "trigger"
            ? R"svg(<svg xmlns="http://www.w3.org/2000/svg"><set id="earlier"/></svg>)svg"
            : R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="trigger"/></svg>)svg";
    svg::SVGDocument document = Parse(source);
    const PasteShapesResult result =
        pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
    EXPECT_FALSE(result.ok);
    EXPECT_THAT(result.error, HasSubstr("#" + std::string(missing)));
    EXPECT_EQ(document.source(), source);
    EXPECT_EQ(document.querySelector("#art"), std::nullopt);
  }

  svg::SVGDocument destination = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="trigger"/><set id="earlier"/>
  </svg>)svg");
  ASSERT_THAT(pasteShapes(destination, payload, PastePlacement::EndOfRootOffset), PasteSucceeded());
  const auto animation = destination.querySelector("#pulse");
  ASSERT_TRUE(animation.has_value());
  EXPECT_THAT(animation->getAttribute("begin"),
              Optional(RcString("click; trigger.click + 1s; bad.end +")));
  EXPECT_THAT(animation->getAttribute("end"), Optional(RcString("r.click; earlier.end")));
}

TEST(ShapeClipboardCommands, PasteRetainsForeignTimingAndSerializesNestedAnimation) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <g id="art">
    <rect id="r" width="40" height="40">
      <animate id="fade" attributeName="opacity" from="1" to="0" dur="1s" begin="r.click"/>
    </rect>
    <animate xmlns="urn:foreign" begin="r.click"/>
  </g>
</svg>)svg");
  const auto payload = copySelectionToPayload(document, Select(document, {"art"}));
  ASSERT_TRUE(payload.has_value());
  ASSERT_THAT(pasteShapes(document, *payload, PastePlacement::EndOfRootOffset), PasteSucceeded());
  svg::SVGDocument reparsed = Parse(document.source());
  const auto copied = reparsed.querySelector("#fade_pasted");
  ASSERT_TRUE(copied.has_value());
  EXPECT_THAT(copied->getAttribute("begin"), Optional(RcString("r_pasted.click")));
  const auto original = reparsed.querySelector("#fade");
  ASSERT_TRUE(original.has_value());
  EXPECT_THAT(original->getAttribute("begin"), Optional(RcString("r.click")));
  const auto group = reparsed.querySelector("#art_pasted");
  ASSERT_TRUE(group.has_value());
  const auto foreign = group->lastChild();
  ASSERT_TRUE(foreign.has_value());
  EXPECT_THAT(foreign->getAttribute("begin"), Optional(RcString("r.click")));
}

TEST(ShapeClipboardCommands, SelectorsOnRenamedReferencesKeepTheirMatchedProperties) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>
      [href="#shape"] { opacity: 0.5 }
      [fill="url(#paint)"] { stroke: red }
      [begin="shape.click"] { color: blue }
    </style>
    <g id="art">
      <linearGradient id="paint"/>
      <rect id="shape" fill="url(#paint)" width="10" height="10"/>
      <use id="instance" href="#shape"/>
      <animate id="fade" attributeName="opacity" from="1" to="0" dur="1s" begin="shape.click"/>
    </g>
  </svg>)svg");
  const auto payload = copySelectionToPayload(document, Select(document, {"art"}));
  ASSERT_TRUE(payload);
  ASSERT_THAT(pasteShapes(document, *payload, PastePlacement::InFrontNoOffset), PasteSucceeded());
  auto reparsed = Parse(document.source());
  const auto instance = reparsed.querySelector("#instance_pasted");
  const auto shape = reparsed.querySelector("#shape_pasted");
  const auto animation = reparsed.querySelector("#fade_pasted");
  ASSERT_TRUE(instance && shape && animation);
  EXPECT_THAT(instance->getAttribute("href"), Optional(RcString("#shape_pasted")));
  EXPECT_THAT(instance->getAttribute("style"), Optional(HasSubstr("opacity: 0.5")));
  EXPECT_THAT(shape->getAttribute("style"), Optional(HasSubstr("stroke: red")));
  EXPECT_THAT(animation->getAttribute("style"), Optional(HasSubstr("color: blue")));
}

TEST(ShapeClipboardCommands, PasteKeepsBothAncestorStyleAndNestedEventTarget) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>#art > rect { fill: red }</style>
  <g id="art">
    <rect id="r" width="40" height="40">
      <animate id="fade" attributeName="opacity" from="1" to="0" dur="1s" begin="r.click"/>
    </rect>
  </g>
</svg>)svg");
  const auto payload = copySelectionToPayload(document, Select(document, {"art"}));
  ASSERT_TRUE(payload.has_value());
  ASSERT_THAT(pasteShapes(document, *payload, PastePlacement::InFrontNoOffset), PasteSucceeded());
  svg::SVGDocument reparsed = Parse(document.source());
  const auto original = reparsed.querySelector("#r");
  const auto copy = reparsed.querySelector("#r_pasted");
  const auto animation = reparsed.querySelector("#fade_pasted");
  ASSERT_TRUE(original && copy && animation);
  EXPECT_EQ(copy->getComputedStyle().fill.get(), original->getComputedStyle().fill.get());
  EXPECT_THAT(animation->getAttribute("begin"), Optional(RcString("r_pasted.click")));
  EXPECT_TRUE(reparsed.dispatchAnimationEvent("click", *copy));
}

TEST(ShapeClipboardCommands, PasteRepairsReferencesToNonAsciiIds) {
  // "caf\303\251" is "cafe" with an acute accent: the reference scan must carry the whole id.
  const std::string id = "caf\303\251";
  const std::string destination =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100"><defs><linearGradient id=")" +
      id + R"("/></defs><rect id="shape" x="0" y="0" width="10" height="10"/></svg>)";
  svg::SVGDocument document = Parse(destination);
  ShapeClipboardPayload payload;
  payload.svgFragment = R"svg(<defs><linearGradient id=")svg" + id + R"svg("/></defs>)svg" +
                        R"svg(<rect id="shape" width="10" height="10" fill="url(#)svg" + id +
                        R"svg()"/>)svg";
  payload.sourceElementIds = {"shape"};

  EXPECT_THAT(pasteShapes(document, payload, PastePlacement::EndOfRootOffset), PasteSucceeded());
  EXPECT_THAT(std::string(document.source()), AllOf(HasSubstr("id=\"" + id + "_pasted\""),
                                                    HasSubstr("fill=\"url(#" + id + "_pasted)\"")));
}

TEST(ShapeClipboardCommands, PasteIdRepairSkipsAlreadyTakenGeneratedIds) {
  constexpr std::string_view kDestination =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<rect id="shape" x="0" y="0" width="10" height="10"/>
<rect id="shape_pasted" x="20" y="0" width="10" height="10"/>
</svg>)";
  svg::SVGDocument document = Parse(kDestination);
  ShapeClipboardPayload payload;
  payload.svgFragment = R"(<rect id="shape" x="1" y="1" width="10" height="10"/>)";
  payload.sourceElementIds = {"shape"};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  EXPECT_THAT(result.pastedElementIds, ::testing::ElementsAre("shape_pasted2"));
  EXPECT_THAT(std::string(document.source()), HasSubstr("id=\"shape_pasted2\""));
}

TEST(ShapeClipboardCommands, PasteInFrontHasNoOffsetAndPaintsAfterSource) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"a"}));
  ASSERT_TRUE(payload.has_value());

  PasteShapesResult result = pasteShapes(document, *payload, PastePlacement::InFrontNoOffset);
  ASSERT_TRUE(result.ok) << result.error;
  const std::string source(document.source());
  EXPECT_THAT(source, Not(HasSubstr("translate(20,20)")));

  // The pasted copy is the last child of the root -> painted in front. Its id
  // appears after the original #a in source order.
  const std::size_t origPos = source.find("id=\"a\"");
  const std::size_t pastedPos = source.find("id=\"a_pasted\"");
  ASSERT_NE(origPos, std::string::npos);
  ASSERT_NE(pastedPos, std::string::npos);
  EXPECT_LT(origPos, pastedPos);
}

TEST(ShapeClipboardCommands, PasteIntoSelectedGroupLandsInsideGroup) {
  constexpr std::string_view kGrouped =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<g id="grp"><rect id="inside" x="0" y="0" width="4" height="4"/></g>
<rect id="loose" x="50" y="50" width="4" height="4"/>
</svg>)";
  svg::SVGDocument document = Parse(kGrouped);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"loose"}));
  ASSERT_TRUE(payload.has_value());

  std::optional<svg::SVGElement> group = document.querySelector("#grp");
  ASSERT_TRUE(group.has_value());
  PasteShapesResult result =
      pasteShapes(document, *payload, PastePlacement::EndOfRootOffset, group);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  const std::size_t wrapperPos = source.find("loose_pasted");
  const std::size_t groupClose = source.find("</g>");
  ASSERT_NE(wrapperPos, std::string::npos);
  ASSERT_NE(groupClose, std::string::npos);
  EXPECT_LT(wrapperPos, groupClose);
}

TEST(ShapeClipboardCommands, PasteIntoNestedSelectedGroupUsesMatchingCloseTag) {
  constexpr std::string_view kNested =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<g id="outer"><g id="inner"><rect id="inside" x="0" y="0" width="4" height="4"/></g></g>
<rect id="loose" x="50" y="50" width="4" height="4"/>
</svg>)";
  svg::SVGDocument document = Parse(kNested);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"loose"}));
  ASSERT_TRUE(payload.has_value());

  std::optional<svg::SVGElement> outer = document.querySelector("#outer");
  ASSERT_TRUE(outer.has_value());
  PasteShapesResult result =
      pasteShapes(document, *payload, PastePlacement::EndOfRootOffset, outer);
  ASSERT_TRUE(result.ok) << result.error;

  std::optional<svg::SVGElement> pastedRect = document.querySelector("#loose_pasted");
  ASSERT_TRUE(pastedRect.has_value());
  ASSERT_TRUE(pastedRect->parentElement().has_value());
  EXPECT_EQ(pastedRect->parentElement()->parentElement(), outer);
}

TEST(ShapeClipboardCommands, PasteIntoSelectedGroupHandlesTabAndNewlineAfterTagName) {
  constexpr std::string_view kTabGrouped =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 100 100\">\n"
      "<g\tid=\"grp\"><rect id=\"inside\" x=\"0\" y=\"0\" width=\"4\" height=\"4\"/></g>\n"
      "<rect id=\"loose\" x=\"50\" y=\"50\" width=\"4\" height=\"4\"/>\n"
      "</svg>";
  constexpr std::string_view kNewlineGrouped =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 100 100\">\n"
      "<g\nid=\"grp\"><rect id=\"inside\" x=\"0\" y=\"0\" width=\"4\" height=\"4\"/></g>\n"
      "<rect id=\"loose\" x=\"50\" y=\"50\" width=\"4\" height=\"4\"/>\n"
      "</svg>";

  for (std::string_view source : {kTabGrouped, kNewlineGrouped}) {
    SCOPED_TRACE(source);
    svg::SVGDocument document = Parse(source);
    std::optional<ShapeClipboardPayload> payload =
        copySelectionToPayload(document, Select(document, {"loose"}));
    ASSERT_TRUE(payload.has_value());

    std::optional<svg::SVGElement> group = document.querySelector("#grp");
    ASSERT_TRUE(group.has_value());
    PasteShapesResult result =
        pasteShapes(document, *payload, PastePlacement::EndOfRootOffset, group);
    ASSERT_TRUE(result.ok) << result.error;

    std::optional<svg::SVGElement> pastedRect = document.querySelector("#loose_pasted");
    ASSERT_TRUE(pastedRect.has_value());
    ASSERT_TRUE(pastedRect->parentElement().has_value());
    EXPECT_EQ(pastedRect->parentElement()->parentElement(), group);
  }
}

TEST(ShapeClipboardCommands, PasteWithNonGroupSelectedElementFallsBackToRoot) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"b"}));
  ASSERT_TRUE(payload.has_value());

  std::optional<svg::SVGElement> rect = document.querySelector("#a");
  ASSERT_TRUE(rect.has_value());
  PasteShapesResult result = pasteShapes(document, *payload, PastePlacement::EndOfRootOffset, rect);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  const std::size_t rectClose = source.find("/>", source.find("id=\"a\""));
  const std::size_t wrapperPos = source.find("b_pasted");
  const std::size_t rootClose = source.rfind("</svg>");
  ASSERT_NE(rectClose, std::string::npos);
  ASSERT_NE(wrapperPos, std::string::npos);
  ASSERT_NE(rootClose, std::string::npos);
  EXPECT_GT(wrapperPos, rectClose);
  EXPECT_LT(wrapperPos, rootClose);
}

TEST(ShapeClipboardCommands, PasteWithSelectedGroupFromAnotherDocumentFallsBackToRoot) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"b"}));
  ASSERT_TRUE(payload.has_value());

  svg::SVGDocument otherDocument =
      Parse(R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="elsewhere"/></svg>)");
  std::optional<svg::SVGElement> otherGroup = otherDocument.querySelector("#elsewhere");
  ASSERT_TRUE(otherGroup.has_value());

  PasteShapesResult result =
      pasteShapes(document, *payload, PastePlacement::EndOfRootOffset, otherGroup);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  const std::size_t wrapperPos = source.find("b_pasted");
  const std::size_t rootClose = source.rfind("</svg>");
  ASSERT_NE(wrapperPos, std::string::npos);
  ASSERT_NE(rootClose, std::string::npos);
  EXPECT_LT(wrapperPos, rootClose);
}

TEST(ShapeClipboardCommands, FailedPasteLeavesDocumentUnchanged) {
  svg::SVGDocument document = Parse(kTwoRects);

  ShapeClipboardPayload payload;
  payload.svgFragment =
      R"SVG(<rect id="needs-ref" x="0" y="0" width="5" height="5" fill="url(#missing-grad)"/>)SVG";
  payload.sourceElementIds = {"needs-ref"};

  const std::string sourceBefore(document.source());
  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  EXPECT_FALSE(result.ok);
  EXPECT_THAT(result.error, HasSubstr("missing-grad"));
  EXPECT_EQ(std::string(document.source()), sourceBefore);
}

TEST(ShapeClipboardCommands, FailedPasteWithoutDestinationSourceText) {
  svg::SVGDocument document;
  ShapeClipboardPayload payload;
  payload.svgFragment = R"(<rect id="shape" x="0" y="0" width="5" height="5"/>)";
  payload.sourceElementIds = {"shape"};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);

  EXPECT_FALSE(result.ok);
  EXPECT_THAT(result.error, HasSubstr("no source text"));
}

TEST(ShapeClipboardCommands, PasteIntoSelfClosingRootExpandsRootElement) {
  svg::SVGDocument document =
      Parse(R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100"/>)");
  ShapeClipboardPayload payload;
  payload.svgFragment = R"(<rect id="shape" x="0" y="0" width="5" height="5"/>)";
  payload.sourceElementIds = {"shape"};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);

  ASSERT_TRUE(result.ok) << result.error;
  EXPECT_TRUE(document.querySelector("#shape").has_value());
  EXPECT_THAT(std::string(document.source()), HasSubstr("</svg>"));
}

TEST(ShapeClipboardCommands, FailedPasteOnMalformedFragment) {
  svg::SVGDocument document = Parse(kTwoRects);
  const std::string sourceBefore(document.source());
  ShapeClipboardPayload payload;
  payload.svgFragment = "<rect <<< not valid";
  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(std::string(document.source()), sourceBefore);
}

TEST(ShapeClipboardCommands, CopyModifyPasteRoundTripPreservesGeometryAtOffset) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"a"}));
  ASSERT_TRUE(payload.has_value());
  const std::string copiedFragment = payload->svgFragment;

  PasteShapesResult result = pasteShapes(document, *payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  std::optional<svg::SVGElement> pastedRect = document.querySelector("#a_pasted");
  ASSERT_TRUE(pastedRect.has_value());
  EXPECT_THAT(copiedFragment, HasSubstr("width=\"10\""));
  EXPECT_THAT(std::string(document.source()), HasSubstr("translate(20,20)"));
}

TEST(ShapeClipboardCommands, PasteIntoSelectedGroupContainingSelfClosingChildGroup) {
  constexpr std::string_view kWithSelfClosingChild =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<g id="outer"><g id="empty"/><rect id="inside" x="0" y="0" width="4" height="4"/></g>
<rect id="loose" x="50" y="50" width="4" height="4"/>
</svg>)";
  svg::SVGDocument document = Parse(kWithSelfClosingChild);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"loose"}));
  ASSERT_TRUE(payload.has_value());

  std::optional<svg::SVGElement> outer = document.querySelector("#outer");
  ASSERT_TRUE(outer.has_value());
  PasteShapesResult result =
      pasteShapes(document, *payload, PastePlacement::EndOfRootOffset, outer);
  ASSERT_TRUE(result.ok) << result.error;

  std::optional<svg::SVGElement> pastedRect = document.querySelector("#loose_pasted");
  ASSERT_TRUE(pastedRect.has_value());
  ASSERT_TRUE(pastedRect->parentElement().has_value());
  EXPECT_EQ(pastedRect->parentElement()->parentElement(), outer)
      << "pasted wrapper must land inside #outer even when #outer contains a self-closing <g/>";
}

TEST(ShapeClipboardCommands, PasteDoesNotCorruptTextOrCommentContentOnIdCollision) {
  svg::SVGDocument document = Parse(kTwoRects);
  ShapeClipboardPayload payload;
  payload.svgFragment =
      R"SVG(<rect id="a" x="1" y="2" width="3" height="4"/>
<text id="label">id="a" url(#a) href="#a"</text>
<!-- id="a" url(#a) -->)SVG";
  payload.sourceElementIds = {"a", "label"};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  EXPECT_THAT(result.pastedElementIds, ElementsAre("a_pasted", "label"));
  EXPECT_THAT(source, HasSubstr(R"(id="a_pasted")"));
  EXPECT_THAT(source, HasSubstr(R"(<!-- id="a" url(#a) -->)"));
  std::optional<svg::SVGElement> label = document.querySelector("#label");
  ASSERT_TRUE(label.has_value());
  std::optional<xml::XMLNode> labelXml = xml::XMLNode::TryCast(label->entityHandle());
  ASSERT_TRUE(labelXml.has_value());
  ASSERT_TRUE(labelXml->firstChild().has_value());
  EXPECT_EQ(labelXml->firstChild()->value(), RcString(R"(id="a" url(#a) href="#a")"));
}

TEST(ShapeClipboardCommands, PasteRepairsQuotedUrlAndStyleIdSelectorReferences) {
  constexpr std::string_view kDestination =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<defs><linearGradient id="grad"/></defs>
<rect id="box" x="0" y="0" width="10" height="10"/>
</svg>)";
  svg::SVGDocument document = Parse(kDestination);
  ShapeClipboardPayload payload;
  payload.svgFragment =
      R"SVG(<defs><linearGradient id="grad"/></defs>
<style>#box { fill: url("#grad"); }</style>
<rect id="box" x="1" y="1" width="10" height="10" stroke="url('#grad')"/>)SVG";
  payload.sourceElementIds = {"box"};

  PasteShapesResult result = pasteShapes(document, payload, PastePlacement::EndOfRootOffset);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string source(document.source());
  EXPECT_THAT(result.pastedElementIds, ElementsAre("box_pasted"));
  EXPECT_THAT(source, HasSubstr(R"(#box_pasted)"));
  EXPECT_THAT(source, HasSubstr(R"(url("#grad_pasted"))"));
  EXPECT_THAT(source, HasSubstr(R"(url('#grad_pasted'))"));
}

TEST(ShapeClipboardCommands, CopyCapturesStyleAndBoundsUnderConcurrentDomThreadingMode) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>#a { fill: red }</style>
    <rect id="a" width="10" height="20"/>
  </svg>)svg");
  PrepareStyledDocument(document);
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  const auto payload = copySelectionToPayload(document, Select(document, {"a"}));
  ASSERT_TRUE(payload);
  EXPECT_THAT(payload->svgFragment, HasSubstr("fill: red"));
  ASSERT_TRUE(payload->documentBounds);
  EXPECT_EQ(payload->documentBounds->width(), 10.0);
  EXPECT_EQ(payload->documentBounds->height(), 20.0);
}

TEST(ShapeClipboardCommands, CopyAndDuplicateRefuseForeignElementsBeforeReadingTheirStyles) {
  svg::SVGDocument document = Parse(kTwoRects);
  svg::SVGDocument other = Parse(kTwoRects);
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  other.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  std::vector<svg::SVGElement> selection = Select(document, {"a"});
  selection.push_back(Select(other, {"b"}).front());

  EXPECT_FALSE(copySelectionToPayload(document, selection));
  EXPECT_THAT(CloneElementsWithUniqueIds(document, selection), IsEmpty());
  EXPECT_EQ(document.source(), kTwoRects);
  EXPECT_EQ(other.source(), kTwoRects);
}

TEST(ShapeClipboardCommands, PasteSucceedsUnderConcurrentDomThreadingMode) {
  svg::SVGDocument document = Parse(kTwoRects);
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(document, Select(document, {"a"}));
  ASSERT_TRUE(payload.has_value());

  svg::SVGDocument otherDocument = Parse(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <g id="foreign"/>
    </svg>
  )");
  const std::optional<svg::SVGElement> foreignGroup = otherDocument.querySelector("#foreign");
  ASSERT_TRUE(foreignGroup.has_value());

  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  PasteShapesResult result =
      pasteShapes(document, *payload, PastePlacement::EndOfRootOffset, foreignGroup);
  ASSERT_TRUE(result.ok) << result.error;
  EXPECT_THAT(result.pastedElementIds, ElementsAre("a_pasted"));
  EXPECT_TRUE(document.querySelector("#a_pasted").has_value());
}

TEST(ShapeClipboardTest, CloneElementsWithUniqueIdsInsertsCopiesThatFollowTheirOwnReferences) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs><linearGradient id="outside"/></defs>
  <g id="art"><linearGradient id="inside"/><rect id="r" fill="url(#inside)" stroke="url(#outside)"/></g>
</svg>)svg");
  const std::vector<svg::SVGElement> originals = Select(document, {"art"});
  const std::vector<svg::SVGElement> copies = CloneElementsWithUniqueIds(document, originals);
  ASSERT_EQ(copies.size(), 1u);
  EXPECT_FALSE(copies.front().parentElement().has_value()) << "copies start detached";

  const xml::ApplySourceEditResult inserted =
      document.insertElement(document.svgElement(), copies.front());
  ASSERT_TRUE(inserted.applied);

  EXPECT_THAT(std::string(document.source()), HasSubstr(R"(<g id="art_copy">)"));
  EXPECT_THAT(std::string(document.source()), HasSubstr(R"(<linearGradient id="inside_copy")"));
  const std::optional<svg::SVGElement> copiedRect = document.querySelector("#r_copy");
  ASSERT_TRUE(copiedRect.has_value());
  EXPECT_EQ(copiedRect->type(), svg::ElementType::Rect);
  EXPECT_EQ(copiedRect->getAttribute("fill"), RcString("url(#inside_copy)"))
      << "a reference to an id inside the copy follows the copy";
  EXPECT_EQ(copiedRect->getAttribute("stroke"), RcString("url(#outside)"))
      << "a reference to an element outside the copy stays";
}

TEST(ShapeClipboardTest, DuplicateRepairsInternalAnimationTimingReferences) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="outside"/>
  <g id="art">
    <rect id="r&amp;x" begin="r&amp;x.click"/>
    <animate id="pulse" attributeName="opacity" from="1" to="0"
      begin="r&amp;x.begin + 1s; outside.click; r&amp;x.click; r&amp;x.end +"
      end="outside.end - 2s; r&amp;x.repeat(2) + 3s" dur="1s"/>
  </g>
</svg>)svg");
  const std::vector<svg::SVGElement> copies =
      CloneElementsWithUniqueIds(document, Select(document, {"art"}));
  ASSERT_THAT(copies, ::testing::SizeIs(1u));
  ASSERT_THAT(document.insertElement(document.svgElement(), copies.front()).applied,
              ::testing::IsTrue());

  const std::optional<svg::SVGElement> animation = document.querySelector("#pulse_copy");
  ASSERT_THAT(animation, Not(std::nullopt));
  EXPECT_THAT(animation->getAttribute("begin"),
              Optional(RcString("r&x_copy.begin + 1s; outside.click; r&x_copy.click; r&x.end +")));
  EXPECT_THAT(animation->getAttribute("end"),
              Optional(RcString("outside.end - 2s; r&x_copy.repeat(2) + 3s")));

  const std::optional<svg::SVGElement> copiedGroup = document.querySelector("#art_copy");
  ASSERT_THAT(copiedGroup, Not(std::nullopt));
  const std::optional<svg::SVGElement> copiedRect = copiedGroup->firstChild();
  ASSERT_THAT(copiedRect, Not(std::nullopt));
  EXPECT_THAT(copiedRect->getAttribute("begin"), Optional(RcString("r&x.click")))
      << "non-animation attributes keep their authored target";
  EXPECT_THAT(document.dispatchAnimationEvent("click", *copiedRect), ::testing::IsTrue())
      << "the duplicated eventbase resolves to the duplicated rect";
  EXPECT_THAT(std::string(document.source()), HasSubstr(R"(id="r&amp;x_copy")"));
}

TEST(ShapeClipboardTest, OnlyResolvedSvgTimingIsRewrittenWithoutDefaultNamespace) {
  svg::SVGDocument document = Parse(R"svg(<s:svg xmlns:s="http://www.w3.org/2000/svg">
  <g id="art">
    <s:rect id="r" width="40" height="40"/>
    <animate id="other" begin="r.click"/>
    <s:animate id="fade" attributeName="opacity" from="1" to="0" dur="1s" begin="r.click"/>
  </g>
</s:svg>)svg");
  const auto copies = CloneElementsWithUniqueIds(document, Select(document, {"art"}));
  ASSERT_THAT(copies, ::testing::SizeIs(1u));
  ASSERT_TRUE(document.insertElement(document.svgElement(), copies.front()).applied);
  const auto other = document.querySelector("#other_copy");
  const auto animation = document.querySelector("#fade_copy");
  ASSERT_TRUE(other.has_value());
  ASSERT_TRUE(animation.has_value());
  EXPECT_THAT(other->getAttribute("begin"), Optional(RcString("r.click")));
  EXPECT_THAT(animation->getAttribute("begin"), Optional(RcString("r_copy.click")));
}

TEST(ShapeClipboardTest, DuplicateKeepsStylesFromRenamedAncestorSelectors) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>#art > rect { fill: inherit; } [id="art"] > rect { stroke: blue; }</style>
    <g id="art" fill="red"><rect id="r" width="10" height="10"/></g>
  </svg>)svg");
  const auto original = document.querySelector("#r");
  ASSERT_TRUE(original);
  const auto copies = CloneElementsWithUniqueIds(document, Select(document, {"art"}));
  ASSERT_THAT(copies, testing::SizeIs(1));
  ASSERT_TRUE(document.insertElement(document.svgElement(), copies[0]).applied);
  const auto copiedRect = document.querySelector("#r_copy");
  ASSERT_TRUE(copiedRect);
  EXPECT_EQ(copiedRect->getComputedStyle().fill.get(), original->getComputedStyle().fill.get());
  EXPECT_EQ(copiedRect->getComputedStyle().stroke.get(), original->getComputedStyle().stroke.get());
}

TEST(ShapeClipboardTest, DuplicatePreservesCascadeAndRewritesSnapshottedReferences) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>
      #r { fill: url(#paint); stroke: red !important; }
      .tone { stroke: blue !important; }
    </style>
    <g id="art">
      <linearGradient id="paint"/>
      <rect id="r" class="tone" style="stroke: green !important" width="10" height="10"/>
    </g>
  </svg>)svg");
  const auto original = document.querySelector("#r");
  ASSERT_TRUE(original);
  const auto copies = CloneElementsWithUniqueIds(document, Select(document, {"art"}));
  ASSERT_THAT(copies, testing::SizeIs(1));
  ASSERT_TRUE(document.insertElement(document.svgElement(), copies[0]).applied);
  const auto copiedRect = document.querySelector("#r_copy");
  ASSERT_TRUE(copiedRect);
  EXPECT_THAT(copiedRect->getAttribute("style"), Optional(HasSubstr("url(#paint_copy)")));
  EXPECT_THAT(copiedRect->getComputedStyle().fill.get(),
              Optional(svg::PaintServer(svg::PaintServer::ElementReference("#paint_copy"))));
  EXPECT_THAT(original->getComputedStyle().fill.get(),
              Optional(svg::PaintServer(svg::PaintServer::ElementReference("#paint"))));
  EXPECT_EQ(copiedRect->getComputedStyle().stroke.get(), original->getComputedStyle().stroke.get())
      << "the original inline !important remains above captured author rules";
}

TEST(ShapeClipboardTest, CloneElementsWithUniqueIdsRefusesWithoutLeavingAnyCopyBehind) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="r" width="10" height="10"/>
  <filter id="f"><feFlood id="flood"/></filter>
</svg>)svg");
  const std::vector<svg::SVGElement> originals = Select(document, {"r", "flood"});
  EXPECT_TRUE(CanCloneElement(originals[0]));
  EXPECT_FALSE(CanCloneElement(originals[1])) << "a filter primitive has no standalone factory";

  Registry& registry = *document.svgElement().entityHandle().registry();
  const std::size_t entitiesBefore = registry.storage<Entity>().size();
  EXPECT_THAT(CloneElementsWithUniqueIds(document, originals), ::testing::IsEmpty());
  EXPECT_EQ(registry.storage<Entity>().size(), entitiesBefore)
      << "the rect is not copied before the filter primitive is refused";
}

TEST(ShapeClipboardTest, CanCloneElementTakesItsOwnReadAccessOnAConcurrentDocument) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="r" width="10" height="10"/>
  <filter id="f"><feFlood id="flood"/></filter>
</svg>)svg");
  const std::vector<svg::SVGElement> elements = Select(document, {"r", "flood"});
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  EXPECT_TRUE(CanCloneElement(elements[0])) << "callable without holding a document access guard";
  EXPECT_FALSE(CanCloneElement(elements[1]));
}

TEST(ShapeClipboardTest, CloneElementsWithUniqueIdsSkipsIdsThatReferencesOrSelectorsName) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>#r_copy2 { fill: red }</style>
  <rect id="r" width="10" height="10"/>
  <use id="u" href="#r_copy"/>
</svg>)svg");
  const std::vector<svg::SVGElement> copies =
      CloneElementsWithUniqueIds(document, Select(document, {"r"}));
  ASSERT_EQ(copies.size(), 1u);
  ASSERT_TRUE(document.insertElement(document.svgElement(), copies.front()).applied);

  EXPECT_THAT(std::string(document.source()), HasSubstr(R"(id="r_copy3")"))
      << "the dangling <use> and the #r_copy2 rule would otherwise capture the copy";
}

TEST(ShapeClipboardTest, CloneElementsWithUniqueIdsRefusesWhenTheReferenceScanIsIncomplete) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="r" width="10" height="10"/>
  <rect width="10" height="10"/>
</svg>)svg");
  const std::vector<svg::SVGElement> originals = Select(document, {"r"});
  Registry& registry = *document.svgElement().entityHandle().registry();
  const std::size_t entitiesBefore = registry.storage<Entity>().size();

  std::string reason;
  EXPECT_THAT(CloneElementsWithUniqueIds(document, originals, {.maxElements = 1}, &reason),
              ::testing::IsEmpty());
  EXPECT_THAT(reason, HasSubstr("too large"));
  EXPECT_EQ(registry.storage<Entity>().size(), entitiesBefore) << "nothing is created";
}

TEST(ShapeClipboardTest, CloneElementsWithUniqueIdsChargesSelectorIdsToTheReferenceScan) {
  // Elements define r_copy ... r_copy150 and a stylesheet names #r_copy151 ... #r_copy300, beside
  // 200 stylesheets that name nothing. Selector ids are read once and charged to the scan.
  std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/><style>)svg";
  for (int i = 151; i <= 300; ++i) {
    svg += "#r_copy" + std::to_string(i) + " { fill: red }\n";
  }
  svg += "</style><rect id=\"r_copy\"/>";
  for (int i = 2; i <= 150; ++i) {
    svg += "<rect id=\"r_copy" + std::to_string(i) + "\"/>";
  }
  for (int i = 0; i < 200; ++i) {
    svg += "<style/>";
  }
  svg += "</svg>";

  {
    svg::SVGDocument document = Parse(svg);
    std::string reason;
    EXPECT_THAT(CloneElementsWithUniqueIds(document, Select(document, {"r"}),
                                           {.maxCssComponents = 100}, &reason),
                ::testing::IsEmpty());
    EXPECT_THAT(reason, HasSubstr("too large"));
  }
  {
    svg::SVGDocument document = Parse(svg);
    const std::vector<svg::SVGElement> copies =
        CloneElementsWithUniqueIds(document, Select(document, {"r"}));
    ASSERT_EQ(copies.size(), 1u);
    ASSERT_TRUE(document.insertElement(document.svgElement(), copies.front()).applied);
    EXPECT_THAT(std::string(document.source()), HasSubstr(R"(id="r_copy301")"));
  }
}

/// Render optional typed state readably for comparison.
template <typename T>
std::string Describe(const std::optional<T>& value) {
  std::ostringstream out;
  if (value.has_value()) {
    out << *value;
  } else {
    out << "unset";
  }
  return out.str();
}

std::string DescribePoints(const std::vector<Vector2d>& points) {
  std::ostringstream out;
  out << points.size();
  for (const Vector2d& point : points) {
    out << " " << point;
  }
  return out.str();
}

TEST(ShapeClipboardTest, CloneElementsWithUniqueIdsParsesTheCopiedRootLikeItsSource) {
  // A copy's root gets the same type-specific attribute parsing as a parsed element, so state
  // held outside generic attributes (an image's href, a polygon's points) follows the copy.
  struct Case {
    std::string markup;
    std::function<std::string(const svg::SVGElement&)> state;
  };
  const std::vector<Case> cases = {
      {R"(<image id="src" width="2" height="2" href="data:image/png;base64,iVBORw0KGgo="/>)",
       [](const svg::SVGElement& e) { return std::string(e.cast<svg::SVGImageElement>().href()); }},
      {R"(<use id="src" href="#target" x="3"/>)",
       [](const svg::SVGElement& e) { return std::string(e.cast<svg::SVGUseElement>().href()); }},
      {R"(<polygon id="src" points="0,0 10,0 10,10"/>)",
       [](const svg::SVGElement& e) {
         return DescribePoints(e.cast<svg::SVGPolygonElement>().points());
       }},
      {R"(<polyline id="src" points="0,0 5,5 10,0"/>)",
       [](const svg::SVGElement& e) {
         return DescribePoints(e.cast<svg::SVGPolylineElement>().points());
       }},
      {R"(<linearGradient id="src" x1="0.25" href="#target"/>)",
       [](const svg::SVGElement& e) {
         const auto gradient = e.cast<svg::SVGLinearGradientElement>();
         return Describe(gradient.x1()) + " " + Describe(gradient.href());
       }},
      {R"(<pattern id="src" viewBox="0 0 4 4" width="4" height="4"/>)",
       [](const svg::SVGElement& e) {
         return Describe(e.cast<svg::SVGPatternElement>().viewBox());
       }},
      {R"(<marker id="src" viewBox="0 0 6 6"/>)",
       [](const svg::SVGElement& e) {
         return Describe(e.cast<svg::SVGMarkerElement>().viewBox());
       }},
      {R"(<symbol id="src" viewBox="0 0 8 8"/>)",
       [](const svg::SVGElement& e) {
         return Describe(e.cast<svg::SVGSymbolElement>().viewBox());
       }},
      {R"(<text id="src" x="7">label</text>)",
       [](const svg::SVGElement& e) { return Describe(e.cast<svg::SVGTextElement>().x()); }},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.markup);
    svg::SVGDocument document = Parse(R"(<svg xmlns="http://www.w3.org/2000/svg">)" +
                                      testCase.markup + R"(<rect id="target"/></svg>)");
    const std::vector<svg::SVGElement> originals = Select(document, {"src"});
    ASSERT_EQ(originals.size(), 1u);
    const std::vector<svg::SVGElement> copies = CloneElementsWithUniqueIds(document, originals);
    ASSERT_EQ(copies.size(), 1u);
    ASSERT_TRUE(document.insertElement(document.svgElement(), copies.front()).applied);
    EXPECT_EQ(testCase.state(copies.front()), testCase.state(originals.front()));
  }
}

TEST(ShapeClipboardTest, CloneElementsWithUniqueIdsNeverGivesTwoCopiesTheSameId) {
  svg::SVGDocument document = Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <g id="first"><rect id="dup"/></g>
  <g id="second"><rect id="dup"/></g>
</svg>)svg");
  const std::vector<svg::SVGElement> copies =
      CloneElementsWithUniqueIds(document, Select(document, {"first", "second"}));
  ASSERT_EQ(copies.size(), 2u);
  for (const svg::SVGElement& copy : copies) {
    ASSERT_TRUE(document.insertElement(document.svgElement(), copy).applied);
  }

  EXPECT_THAT(std::string(document.source()), HasSubstr(R"(<rect id="dup_copy"/>)"));
  EXPECT_THAT(std::string(document.source()), HasSubstr(R"(<rect id="dup_copy2"/>)"))
      << "copies made together share one set of taken ids";
}

}  // namespace donner::editor
