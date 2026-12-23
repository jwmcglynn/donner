#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::Eq;
using testing::HasSubstr;
using testing::IsEmpty;
using testing::Ne;
using testing::Optional;

namespace donner::svg {
namespace {

MATCHER_P2(IsElement, type, tagName, "") {
  *result_listener << "with type " << testing::PrintToString(arg.type()) << " and tag name "
                   << arg.tagName().toString();
  return arg.type() == type && arg.tagName().toString() == std::string_view(tagName);
}

TEST(SVGElementCreate, CreatesEveryElementType) {
  SVGDocument document;
  [&]<typename... Types>(entt::type_list<Types...>) {
    (
        [&]<typename ElementT>() {
          SCOPED_TRACE(ElementT::Tag);
          const std::optional<SVGElement> element =
              SVGElement::CreateElement(document, ElementT::Tag);
          const ElementType expected =
              details::IsExperimentalElement<ElementT>() ? ElementType::Unknown : ElementT::Type;
          ASSERT_THAT(element, Optional(IsElement(expected, ElementT::Tag)));
          EXPECT_THAT(element->parentElement(), Eq(std::nullopt));
          EXPECT_THAT(element->attributes(), IsEmpty());
        }.template operator()<Types>(),
        ...);
  }(AllSVGElements{});
}

TEST(SVGElementCreate, UnknownNames) {
  SVGDocument document;
  for (const char* name : {"unknown", "RECT", "Rect", "lineargradient", "_a-b.c1", "\xC3\xA9"}) {
    SCOPED_TRACE(name);
    EXPECT_THAT(SVGElement::CreateElement(document, name),
                Optional(IsElement(ElementType::Unknown, name)));
  }
}

TEST(SVGElementCreate, KeepsThePrefix) {
  SVGDocument document;
  EXPECT_THAT(SVGElement::CreateElement(document, {"svg", "rect"}),
              Optional(IsElement(ElementType::Rect, "svg:rect")));
}

TEST(SVGElementCreate, RefusesInvalidNames) {
  SVGDocument document;
  // The last two contain invalid UTF-8 and U+FFFF.
  for (const char* name : {"", " ", "a b", " a", "a ", "1a", "-a", "svg:rect", "a/", "a>", "g/><g",
                           "g onload='x'", "!--", "?a", "xmlns", "a\xC3", "a\xEF\xBF\xBF"}) {
    SCOPED_TRACE(name);
    EXPECT_THAT(SVGElement::CreateElement(document, name), Eq(std::nullopt));
  }
  for (const char* prefix : {"xml", "xmlns", "a b", "1a", "a:b"}) {
    SCOPED_TRACE(prefix);
    EXPECT_THAT(SVGElement::CreateElement(document, {prefix, "rect"}), Eq(std::nullopt));
  }
}

TEST(SVGElementCreate, InsertsIntoAParsedDocument) {
  auto document = instantiateSubtree(R"(<g id="target"/>)");
  std::optional<SVGElement> circle = SVGElement::CreateElement(document, "circle");
  ASSERT_THAT(circle, Ne(std::nullopt));
  circle->setAttribute("r", "4");
  document.querySelector("#target")->appendChild(*circle);

  EXPECT_THAT(document.querySelector("#target > circle"), Optional(Eq(*circle)));
  EXPECT_THAT(circle->cast<SVGCircleElement>().r(), Eq(Lengthd(4)));
  EXPECT_THAT(document.source(), HasSubstr(R"(<circle r="4"/>)"));
}

TEST(SVGElementCreate, WorksWithConcurrentDom) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const std::optional<SVGElement> element = SVGElement::CreateElement(document, "rect");
  ASSERT_THAT(element, Ne(std::nullopt));
  EXPECT_TRUE(element->isKnownType());
}

}  // namespace
}  // namespace donner::svg
