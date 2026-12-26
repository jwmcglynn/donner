#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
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
          const Expected<SVGElement, DomError> element =
              SVGElement::CreateElement(document, ElementT::Tag);
          const ElementType expected =
              details::IsExperimentalElement<ElementT>() ? ElementType::Unknown : ElementT::Type;
          ASSERT_THAT(element, HoldsValue(IsElement(expected, ElementT::Tag)));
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
                HoldsValue(IsElement(ElementType::Unknown, name)));
  }
}

TEST(SVGElementCreate, KeepsThePrefix) {
  SVGDocument document;
  EXPECT_THAT(SVGElement::CreateElement(document, {"svg", "rect"}),
              HoldsValue(IsElement(ElementType::Rect, "svg:rect")));
}

TEST(SVGElementCreate, RefusesInvalidNames) {
  SVGDocument document;
  // The last two contain invalid UTF-8 and U+FFFF.
  for (const char* name : {"", " ", "a b", " a", "a ", "1a", "-a", "svg:rect", "a/", "a>", "g/><g",
                           "g onload='x'", "!--", "?a", "a\xC3", "a\xEF\xBF\xBF"}) {
    SCOPED_TRACE(name);
    EXPECT_THAT(SVGElement::CreateElement(document, name),
                IsDomError(DomErrorType::InvalidCharacterError));
  }
  EXPECT_THAT(SVGElement::CreateElement(document, "xmlns"),
              IsDomError(DomErrorType::NamespaceError));
  for (const char* prefix : {"xml", "xmlns"}) {
    SCOPED_TRACE(prefix);
    EXPECT_THAT(SVGElement::CreateElement(document, {prefix, "rect"}),
                IsDomError(DomErrorType::NamespaceError));
  }
  for (const char* prefix : {"a b", "1a", "a:b"}) {
    SCOPED_TRACE(prefix);
    EXPECT_THAT(SVGElement::CreateElement(document, {prefix, "rect"}),
                IsDomError(DomErrorType::InvalidCharacterError));
  }
}

TEST(SVGElementCreate, InsertsIntoAParsedDocument) {
  auto document = instantiateSubtree(R"(<g id="target"/>)");
  Expected<SVGElement, DomError> circle = SVGElement::CreateElement(document, "circle");
  ASSERT_TRUE(circle.has_value());
  circle->setAttribute("r", "4");
  document.querySelector("#target")->appendChild(*circle);

  EXPECT_THAT(document.querySelector("#target > circle"), Optional(Eq(*circle)));
  EXPECT_THAT(circle->cast<SVGCircleElement>().r(), Eq(Lengthd(4)));
  EXPECT_THAT(document.source(), HasSubstr(R"(<circle r="4"/>)"));
}

TEST(SVGElementCreate, WorksWithConcurrentDom) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const Expected<SVGElement, DomError> element = SVGElement::CreateElement(document, "rect");
  ASSERT_TRUE(element.has_value());
  EXPECT_TRUE(element->isKnownType());
}

}  // namespace
}  // namespace donner::svg
