#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <latch>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/FileOffset.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/parser/SVGParser.h"

using testing::Eq;
using testing::IsEmpty;

namespace donner::svg {
namespace {

SVGDocument ParseConcurrent() {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="t">Text</text>
    </svg>)svg";
  ParseWarningSink sink = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSource, sink);
  EXPECT_FALSE(parsed.hasError()) << parsed.error().reason;
  SVGDocument document = std::move(parsed).result();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  return document;
}

xml::XMLNode TextElement(SVGDocument& document) {
  return *xml::XMLNode::TryCast(document.querySelector("#t")->unsafeEntityHandle());
}

/// The text node inside `#t`. Parsing drops text nodes from the tree, and a source edit keeps them.
xml::XMLNode TextNodeFromSourceEdit(SVGDocument& document) {
  constexpr std::string_view kBefore = R"(<text id="t">Text</text>)";
  const std::size_t start = document.source().find(kBefore);
  const auto edit = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + kBefore.size())},
      .replacement = R"(<text id="t">Text<![CDATA[more]]></text>)",
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_TRUE(edit.applied);

  const std::optional<xml::XMLNode> node = TextElement(document).firstChild();
  UTILS_RELEASE_ASSERT_MSG(node.has_value(), "The source edit kept no text node");
  EXPECT_THAT(node->type(), Eq(xml::XMLNode::Type::Data));
  return *node;
}

/// Call \p callback once on each of four threads, after all of them hold read access.
template <typename Callback>
void OnFourReaders(const SVGDocument& document, const Callback& callback) {
  std::latch allReading(4);
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&] {
      document.withReadAccess([&](auto&) {
        allReading.arrive_and_wait();
        callback();
      });
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
}

/// @test Several readers ask a node without attributes whether it has one.
TEST(XMLReadAccessConcurrencyTests, HasAttributeOnTextNode) {
  SVGDocument document = ParseConcurrent();
  const xml::XMLNode text = TextNodeFromSourceEdit(document);

  OnFourReaders(document, [&] { EXPECT_FALSE(text.hasAttribute("id")); });
}

/// @test Several readers get an attribute of a node without attributes.
TEST(XMLReadAccessConcurrencyTests, GetAttributeOnTextNode) {
  SVGDocument document = ParseConcurrent();
  const xml::XMLNode text = TextNodeFromSourceEdit(document);

  OnFourReaders(document, [&] { EXPECT_THAT(text.getAttribute("id"), Eq(std::nullopt)); });
}

/// @test Several readers list the attributes of a node without attributes.
TEST(XMLReadAccessConcurrencyTests, AttributesOfTextNode) {
  SVGDocument document = ParseConcurrent();
  const xml::XMLNode text = TextNodeFromSourceEdit(document);

  OnFourReaders(document, [&] { EXPECT_THAT(text.attributes(), IsEmpty()); });
}

}  // namespace
}  // namespace donner::svg
