#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Vector2.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextContentProjection.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"

namespace donner::svg {
namespace {

using testing::Contains;
using testing::ElementsAreArray;
using testing::IsEmpty;
using testing::Ne;
using testing::Not;

constexpr std::string_view kMixedText =
    R"(<text id="t" x="10" y="40" font-size="30">Hel<tspan fill="red">lo</tspan> you</text>)";

std::string Svg(std::string_view content) {
  return R"(<svg xmlns="http://www.w3.org/2000/svg" width="260" height="60" )"
         R"(font-family="Noto Sans">)" +
         std::string(content) + "</svg>";
}

std::string Text(std::string_view content, std::string_view attributes = "") {
  return R"(<text id="t" x="10" y="40" font-size="30" )" + std::string(attributes) + ">" +
         std::string(content) + "</text>";
}

SVGDocument Parse(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto result = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(result, NoParseError());
  SVGDocument document = std::move(result).result();
  RegisterFontsFromDirectoryForTesting(
      document, Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts"));
  return document;
}

SVGElement Get(SVGDocument& document, std::string_view selector) {
  return document.querySelector(selector).value();
}

/// Start position of every character, as reported by the text DOM.
std::vector<Vector2d> CharacterStarts(SVGDocument& document) {
  const SVGTextElement text = Get(document, "#t").cast<SVGTextElement>();
  std::vector<Vector2d> starts;
  for (long i = 0; i < text.getNumberOfChars(); ++i) {
    starts.push_back(ValueOrTestFailure(text.getStartPositionOfChar(i)));
  }
  return starts;
}

/// The direct text of every text element, split at its child elements.
std::vector<std::vector<std::string>> TextBetweenChildren(SVGDocument& document) {
  std::vector<std::vector<std::string>> result;
  for (const SVGElement& element : document.querySelectorAll("text, tspan, textPath, a")) {
    const EntityHandle handle = element.entityHandle();
    const auto& text = handle.get<components::TextComponent>();
    std::vector<std::string>& pieces = result.emplace_back();
    std::size_t begin = 0;
    components::ForAllChildrenSplittingText(handle, [&](EntityHandle child) {
      const std::size_t end = components::FirstChunkAfterChild(text, child, begin);
      pieces.push_back(components::JoinTextChunks(text, begin, end).str());
      begin = end;
    });
    pieces.push_back(components::JoinTextChunks(text, begin, text.textChunks.size()).str());
  }
  return result;
}

/// Expects \p document to have the same characters as a new parse of \p expected, and the same
/// pixels if the build can draw text.
void ExpectDrawsLike(SVGDocument& document, std::string_view expected, std::string_view name) {
  SVGDocument reference = Parse(expected);
  const std::vector<Vector2d> expectedStarts = CharacterStarts(reference);
  ASSERT_THAT(expectedStarts, Not(IsEmpty()));
  EXPECT_THAT(CharacterStarts(document), ElementsAreArray(expectedStarts));

  EXPECT_THAT(Get(document, "#t").cast<SVGTextElement>().textContent(),
              testing::Eq(Get(reference, "#t").cast<SVGTextElement>().textContent()));

  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    return;  // This build stores and measures text, but does not draw it.
  }
  const RendererBitmap expectedPixels = RenderDocumentWithActiveBackend(reference);
  ASSERT_THAT(expectedPixels.pixels, Contains(Ne(0))) << "the text must be visible";
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document), expectedPixels,
                                       name, editor::tests::PixelmatchIdentityParams());
}

struct SplitTextCase {
  std::string_view name;
  std::string_view content;
  std::string_view expected;
  std::string_view attributes = "";
};

constexpr SplitTextCase kSplitTextCases[] = {
    {"comment", "Hel<!-- c -->lo", "Hello"},
    {"cdata", "Hel<![CDATA[lo]]> you", "Hello you"},
    {"comment_before_tspan", R"(H<!-- c -->el<tspan fill="red">lo</tspan> you)",
     R"(Hel<tspan fill="red">lo</tspan> you)"},
    {"cdata_after_tspan", R"(Hel<tspan fill="red">lo</tspan> <![CDATA[you]]>)",
     R"(Hel<tspan fill="red">lo</tspan> you)"},
    {"spaces_collapse", "a <!-- c --> b", "a  b"},
    {"spaces_preserved", "a <!-- c --> b", "a  b", R"(xml:space="preserve")"},
};

TEST(MixedContentText, CommentsAndCDataDoNotSplitText) {
  for (const SplitTextCase& testCase : kSplitTextCases) {
    SCOPED_TRACE(testCase.name);
    SVGDocument document = Parse(Svg(Text(testCase.content, testCase.attributes)));
    ExpectDrawsLike(document, Svg(Text(testCase.expected, testCase.attributes)),
                    "split_text_" + std::string(testCase.name));
  }
}

TEST(MixedContentText, AppendTextTwiceDrawsBoth) {
  SVGDocument document = Parse(Svg(Text("H")));
  SVGTextElement text = Get(document, "#t").cast<SVGTextElement>();
  text.appendText("el");
  text.appendText("lo");
  ExpectDrawsLike(document, Svg(Text("Hello")), "append_text_twice");
}

struct ChangeCase {
  std::string name;
  std::string source;
  void (*change)(SVGDocument& document);
  std::string expected;
  /// False for text set through the DOM, which the source does not record.
  bool inSource = true;

  friend void PrintTo(const ChangeCase& testCase, std::ostream* os) { *os << testCase.name; }
};

class MixedContentTextChange : public testing::TestWithParam<ChangeCase> {};

TEST_P(MixedContentTextChange, DrawsLikeNewParse) {
  const ChangeCase& testCase = GetParam();
  SVGDocument document = Parse(Svg(testCase.source));
  testCase.change(document);
  SVGDocument reference = Parse(Svg(testCase.expected));
  EXPECT_THAT(TextBetweenChildren(document), ElementsAreArray(TextBetweenChildren(reference)));
  ExpectDrawsLike(document, Svg(testCase.expected), testCase.name + "_expected");
  if (testCase.inSource) {
    ExpectDrawsLike(document, document.source(), testCase.name + "_source");
  }
}

const std::string kTwoSpans =
    Text(R"(a<tspan id="b" fill="red">b</tspan>c<tspan id="d" fill="red">d</tspan>e)");
const std::string kNestedSpans =
    Text(R"(a<tspan id="b" fill="red">b<tspan id="c" fill="blue">c</tspan>d</tspan>e)");
const std::string kPath = R"(<path id="p" d="M10 40H250" fill="none"/>)";
const std::string kOtherText =
    R"(<text id="other" x="150" y="40">x<tspan id="z" fill="red">z</tspan>y</text>)";

INSTANTIATE_TEST_SUITE_P(
    TreeChanges, MixedContentTextChange,
    testing::Values(
        ChangeCase{"load", kTwoSpans, [](SVGDocument&) {}, kTwoSpans},
        ChangeCase{
            "move_text", kTwoSpans + "<g/>",
            [](SVGDocument& document) { document.svgElement().appendChild(Get(document, "#t")); },
            kTwoSpans},
        ChangeCase{"move_group", R"(<g id="group">)" + kTwoSpans + "</g><g/>",
                   [](SVGDocument& document) {
                     document.svgElement().appendChild(Get(document, "#group"));
                   },
                   kTwoSpans},
        ChangeCase{"delete_first_child", kTwoSpans,
                   [](SVGDocument& document) { document.removeElement(Get(document, "#b")); },
                   Text(R"(ac<tspan fill="red">d</tspan>e)")},
        ChangeCase{"delete_first_child_after_move", kTwoSpans + "<g/>",
                   [](SVGDocument& document) {
                     document.svgElement().appendChild(Get(document, "#t"));
                     document.removeElement(Get(document, "#b"));
                   },
                   Text(R"(ac<tspan fill="red">d</tspan>e)")},
        ChangeCase{"remove_both_children", kTwoSpans,
                   [](SVGDocument& document) {
                     Get(document, "#d").remove();
                     Get(document, "#t").removeChild(Get(document, "#b"));
                   },
                   Text("ace")},
        ChangeCase{
            "append_child_from_other_text", kTwoSpans + kOtherText,
            [](SVGDocument& document) { Get(document, "#t").appendChild(Get(document, "#z")); },
            Text(R"(a<tspan fill="red">b</tspan>c<tspan fill="red">d</tspan>e)"
                 R"(<tspan fill="red">z</tspan>)") +
                R"(<text x="150" y="40">xy</text>)"},
        ChangeCase{
            "append_own_first_child", kTwoSpans,
            [](SVGDocument& document) { Get(document, "#t").appendChild(Get(document, "#b")); },
            Text(R"(ac<tspan fill="red">d</tspan>e<tspan fill="red">b</tspan>)")},
        ChangeCase{"insert_before_first_child", kTwoSpans + kOtherText,
                   [](SVGDocument& document) {
                     Get(document, "#t").insertBefore(Get(document, "#z"), Get(document, "#b"));
                   },
                   Text(R"(a<tspan fill="red">z</tspan><tspan fill="red">b</tspan>c)"
                        R"(<tspan fill="red">d</tspan>e)") +
                       R"(<text x="150" y="40">xy</text>)"},
        ChangeCase{"replace_child", kTwoSpans + kOtherText,
                   [](SVGDocument& document) {
                     Get(document, "#t").replaceChild(Get(document, "#z"), Get(document, "#b"));
                   },
                   Text(R"(a<tspan fill="red">z</tspan>c<tspan fill="red">d</tspan>e)") +
                       R"(<text x="150" y="40">xy</text>)"},
        ChangeCase{
            "move_text_with_nested_spans", kNestedSpans + "<g/>",
            [](SVGDocument& document) { document.svgElement().appendChild(Get(document, "#t")); },
            kNestedSpans},
        ChangeCase{"delete_nested_span", kNestedSpans,
                   [](SVGDocument& document) { document.removeElement(Get(document, "#c")); },
                   Text(R"(a<tspan fill="red">bd</tspan>e)")},
        ChangeCase{
            "move_nested_span_out", kNestedSpans,
            [](SVGDocument& document) { Get(document, "#t").appendChild(Get(document, "#c")); },
            Text(R"(a<tspan fill="red">bd</tspan>e<tspan fill="blue">c</tspan>)")},
        ChangeCase{"delete_child_of_text_path",
                   kPath + Text(R"(<textPath href="#p">a<tspan id="b">b</tspan>c</textPath>)"),
                   [](SVGDocument& document) { document.removeElement(Get(document, "#b")); },
                   kPath + Text(R"(<textPath href="#p">ac</textPath>)")},
        ChangeCase{"append_text_to_comment", Text("<!-- c -->"),
                   [](SVGDocument& document) {
                     Get(document, "#t").cast<SVGTextElement>().appendText("ab");
                   },
                   Text("ab"), false},
        ChangeCase{
            "append_child_to_comment", Text("<!-- c -->") + kOtherText,
            [](SVGDocument& document) { Get(document, "#t").appendChild(Get(document, "#z")); },
            Text(R"(<tspan fill="red">z</tspan>)") + R"(<text x="150" y="40">xy</text>)"},
        ChangeCase{
            "move_child_to_other_text_and_back", kTwoSpans + kOtherText,
            [](SVGDocument& document) {
              Get(document, "#other").appendChild(Get(document, "#b"));
              Get(document, "#t").insertBefore(Get(document, "#b"), Get(document, "#d"));
            },
            Text(R"(ac<tspan fill="red">b</tspan><tspan fill="red">d</tspan>e)") + kOtherText},
        ChangeCase{"move_child_to_group_and_back", kTwoSpans + R"(<g id="g"/>)",
                   [](SVGDocument& document) {
                     Get(document, "#g").appendChild(Get(document, "#b"));
                     Get(document, "#t").appendChild(Get(document, "#b"));
                   },
                   Text(R"(ac<tspan fill="red">d</tspan>e<tspan fill="red">b</tspan>)")},
        ChangeCase{"delete_child_of_used_text", kTwoSpans + R"(<use href="#t" x="120"/>)",
                   [](SVGDocument& document) { document.removeElement(Get(document, "#b")); },
                   Text(R"(ac<tspan fill="red">d</tspan>e)") + R"(<use href="#t" x="120"/>)"},
        ChangeCase{"append_text_after_removal", kTwoSpans,
                   [](SVGDocument& document) {
                     Get(document, "#d").remove();
                     Get(document, "#t").cast<SVGTextElement>().appendText("f");
                   },
                   Text(R"(a<tspan fill="red">b</tspan>cef)"), false},
        ChangeCase{"set_text_content_after_removal", kTwoSpans,
                   [](SVGDocument& document) {
                     Get(document, "#b").remove();
                     Get(document, "#t").cast<SVGTextElement>().setTextContent("x");
                   },
                   Text("x"), false},
        ChangeCase{"append_text", kTwoSpans,
                   [](SVGDocument& document) {
                     Get(document, "#t").cast<SVGTextElement>().appendText("f");
                   },
                   Text(R"(a<tspan fill="red">b</tspan>c<tspan fill="red">d</tspan>ef)"), false},
        ChangeCase{"append_child_then_text", Text("a"),
                   [](SVGDocument& document) {
                     SVGTextElement text = Get(document, "#t").cast<SVGTextElement>();
                     for (const char* content : {"b", "d"}) {
                       SVGTSpanElement child = SVGTSpanElement::Create(document);
                       child.setAttribute("fill", "red");
                       text.appendChild(child);
                       child.appendText(content);
                       text.appendText(content == std::string_view("b") ? "c" : "e");
                     }
                   },
                   kTwoSpans, false},
        ChangeCase{"set_text_content_replaces_children",
                   Text(R"(One<tspan fill="red">two</tspan>three)"),
                   [](SVGDocument& document) {
                     Get(document, "#t").cast<SVGTextElement>().setTextContent("new");
                   },
                   Text("new")},
        ChangeCase{"refused_text_content", kNestedSpans,
                   [](SVGDocument& document) {
                     EXPECT_THAT(Get(document, "#t").setTextContent("\x01"),
                                 IsDomError(DomErrorType::OperationError));
                   },
                   kNestedSpans},
        ChangeCase{"set_text_content_then_append", kTwoSpans,
                   [](SVGDocument& document) {
                     SVGTextElement text = Get(document, "#t").cast<SVGTextElement>();
                     text.setTextContent("x");
                     text.appendText("y");
                   },
                   Text("xy"), false}),
    [](const testing::TestParamInfo<ChangeCase>& info) { return info.param.name; });

/// Replaces the first occurrence of \p from in the source.
void EditSource(SVGDocument& document, std::string_view from, std::string_view to) {
  const std::size_t start = document.source().find(from);
  const xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + from.size())},
      .replacement = to,
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_THAT(result.applied, testing::IsTrue());
  EXPECT_THAT(result.diagnostic, testing::Eq(std::nullopt));
}

INSTANTIATE_TEST_SUITE_P(
    SourceEdits, MixedContentTextChange,
    testing::Values(
        ChangeCase{"edit", std::string(kMixedText),
                   [](SVGDocument& document) { EditSource(document, "you", "yes"); },
                   Text(R"(Hel<tspan fill="red">lo</tspan> yes)")},
        ChangeCase{"second_edit", std::string(kMixedText),
                   [](SVGDocument& document) {
                     EditSource(document, "you", "yes");
                     EditSource(document, "yes", "yet");
                   },
                   Text(R"(Hel<tspan fill="red">lo</tspan> yet)")},
        ChangeCase{"edit_after_comment", Text("Hel<!-- c -->lo"),
                   [](SVGDocument& document) { EditSource(document, "lo<", "p<"); }, Text("Help")},
        ChangeCase{"edit_before_cdata", Text("Hel<![CDATA[lo]]>"),
                   [](SVGDocument& document) { EditSource(document, "Hel", "Jel"); },
                   Text("Jello")},
        ChangeCase{"second_edit_after_comment", Text("Hel<!-- c -->lo"),
                   [](SVGDocument& document) {
                     EditSource(document, "lo<", "p<");
                     EditSource(document, "p<", "m<");
                   },
                   Text("Helm")},
        ChangeCase{"edit_into_comment_only", Text("<!-- c -->"),
                   [](SVGDocument& document) { EditSource(document, "-->", "-->ab"); }, Text("ab")},
        ChangeCase{"edit_nested_span_twice", kNestedSpans,
                   [](SVGDocument& document) {
                     EditSource(document, ">b<", ">x<");
                     EditSource(document, ">x<", ">y<");
                   },
                   Text(R"(a<tspan fill="red">y<tspan fill="blue">c</tspan>d</tspan>e)")},
        ChangeCase{"set_namespace", std::string(kMixedText),
                   [](SVGDocument& document) {
                     document.svgElement().setAttribute(xml::XMLQualifiedNameRef("xmlns", "x"),
                                                        "urn:x");
                   },
                   std::string(kMixedText)},
        ChangeCase{"edit_in_namespace", std::string(kMixedText),
                   [](SVGDocument& document) {
                     EditSource(document, "<text ", R"(<text xmlns:x="urn:x" )");
                   },
                   std::string(kMixedText)},
        ChangeCase{"edit_in_namespace_after_comment", Text("Hel<!-- c -->lo"),
                   [](SVGDocument& document) {
                     EditSource(document, "<text ", R"(<text xmlns:x="urn:x" )");
                   },
                   Text("Hello")},
        ChangeCase{"set_text_then_namespace", kTwoSpans,
                   [](SVGDocument& document) {
                     SVGTextElement text = Get(document, "#t").cast<SVGTextElement>();
                     text.setTextContent("x");
                     text.setAttribute(xml::XMLQualifiedNameRef("xmlns", "x"), "urn:x");
                   },
                   Text("x"), false},
        ChangeCase{"delete_child_after_edit", std::string(kMixedText),
                   [](SVGDocument& document) {
                     EditSource(document, "you", "yes");
                     document.removeElement(Get(document, "tspan"));
                   },
                   Text("Hel yes")}),
    [](const testing::TestParamInfo<ChangeCase>& info) { return info.param.name; });

TEST(MixedContentText, KeepsOrderAfterMove) {
  const std::string source = Svg(std::string(kMixedText) + R"(<g id="dest"/>)");
  {
    SCOPED_TRACE("appendChild");
    SVGDocument document = Parse(source);
    document.svgElement().appendChild(Get(document, "#t"));
    ExpectDrawsLike(document, source, "mixed_text_append_child");
  }
  {
    SCOPED_TRACE("insertBefore");
    SVGDocument document = Parse(Svg(R"(<g id="dest"/>)" + std::string(kMixedText)));
    document.svgElement().insertBefore(Get(document, "#t"), Get(document, "#dest"));
    ExpectDrawsLike(document, source, "mixed_text_insert_before");
  }
}

std::size_t ChunkCount(const SVGElement& element) {
  return element.entityHandle().get<components::TextComponent>().textChunks.size();
}

TEST(MixedContentText, RepeatedMovesDoNotAddChunks) {
  SVGDocument document = Parse(Svg(kTwoSpans));
  SVGElement text = Get(document, "#t");
  for (int i = 0; i < 100; ++i) {
    text.appendChild(Get(document, "#b"));
    text.insertBefore(Get(document, "#b"), Get(document, "#d"));
  }
  // The parse makes three chunks, and the first move starts an empty one after the last child.
  EXPECT_THAT(ChunkCount(text), testing::Eq(4u));
}

TEST(MixedContentText, RepeatedAppendAndRemoveKeepsChunksBounded) {
  SVGDocument document = Parse(Svg(Text("")));
  SVGTextElement text = Get(document, "#t").cast<SVGTextElement>();
  constexpr int kRounds = 1000;
  for (int i = 0; i < kRounds; ++i) {
    text.appendText("a");
    text.appendChild(SVGTSpanElement::Create(document));
    if (i > 0) {
      text.firstChild()->remove();
    }
    ASSERT_THAT(ChunkCount(text), testing::Le(17u)) << "round " << i;
  }
  EXPECT_THAT(TextBetweenChildren(document),
              testing::ElementsAre(testing::ElementsAre(std::string(kRounds, 'a'), ""),
                                   testing::ElementsAre("")));

  text.setTextContent("b");
  text.appendText("c");
  EXPECT_THAT(TextBetweenChildren(document), testing::ElementsAre(testing::ElementsAre("bc")));
  EXPECT_THAT(ChunkCount(text), testing::Eq(1u));
}

TEST(MixedContentText, RepeatedRejectedEditsKeepChunksBounded) {
  parser::SVGParser::Options options;
  options.maximumContentProjectionChunks = 5;
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(Svg(Text("a<tspan/>b<tspan/>c")), warnings, options);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();

  const auto replace = [&document](std::string_view from, std::string_view to) {
    const std::size_t start = document.source().find(from);
    return document.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + from.size())},
        .replacement = to,
        .sourceVersion = document.sourceVersion(),
    });
  };
  for (int i = 0; i < 20; ++i) {
    EXPECT_THAT(replace("c</text>", "c<tspan/>d</text>").diagnostic, testing::Ne(std::nullopt));
    EXPECT_THAT(ChunkCount(Get(document, "#t")), testing::Le(4u));
    EXPECT_THAT(replace("c<tspan/>d</text>", "c</text>").diagnostic, testing::Eq(std::nullopt));
    EXPECT_THAT(ChunkCount(Get(document, "#t")), testing::Eq(3u));
  }
}

TEST(MixedContentText, KeepsOrderInMovedTextPath) {
  const std::string source =
      Svg(R"(<path id="p" d="M10 40H250" fill="none"/>)" +
          Text(R"(<textPath href="#p">Hel<tspan fill="red">lo</tspan> you</textPath>)"));
  SVGDocument document = Parse(source);
  document.svgElement().appendChild(Get(document, "#t"));
  ExpectDrawsLike(document, source, "mixed_text_path_move");
}

TEST(MixedContentText, KeepsOrderAfterMoveWithNonRenderedChildren) {
  const std::string source =
      Svg(Text("He<title>name</title>l<!-- c --><tspan fill=\"red\">lo</tspan> you"));
  SVGDocument document = Parse(source);
  document.svgElement().appendChild(Get(document, "#t"));

  // Unlike the drawing, `textContent` includes the title.
  EXPECT_THAT(Get(document, "#t").textContent(), testing::Eq("Henamello you"));

  SVGDocument reference = Parse(Svg(kMixedText));
  EXPECT_THAT(CharacterStarts(document), ElementsAreArray(CharacterStarts(reference)));
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    return;  // This build stores and measures text, but does not draw it.
  }
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(reference),
      "mixed_text_title_comment_move", editor::tests::PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::svg
