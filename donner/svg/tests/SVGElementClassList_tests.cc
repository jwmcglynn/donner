#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <string_view>

#include "donner/base/DomError.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::ElementsAre;
using testing::Eq;
using testing::HasSubstr;
using testing::IsEmpty;
using testing::Ne;
using testing::Optional;

namespace donner::svg {
namespace {

class SVGElementClassListTests : public testing::Test {
protected:
  /// Create a detached element, with a "class" attribute if \p value is set.
  SVGElement createWithClass(std::optional<std::string_view> value) {
    SVGElement element = SVGRectElement::Create(document_);
    if (value) {
      element.setAttribute("class", *value);
    }
    return element;
  }

  SVGDocument document_;
};

TEST_F(SVGElementClassListTests, ListsNamesInOrderWithoutDuplicates) {
  EXPECT_THAT(createWithClass(std::nullopt).classList(), IsEmpty());
  EXPECT_THAT(createWithClass("").classList(), IsEmpty());
  EXPECT_THAT(createWithClass(" \t\n\f\r ").classList(), IsEmpty());
  EXPECT_THAT(createWithClass(" b\ta b \n c\f").classList(), ElementsAre("b", "a", "c"));
}

TEST_F(SVGElementClassListTests, HasClassMatchesWholeNamesCaseSensitively) {
  const SVGElement element = createWithClass("one two");
  EXPECT_TRUE(element.hasClass("one"));
  EXPECT_TRUE(element.hasClass("two"));
  EXPECT_FALSE(element.hasClass("ONE"));
  EXPECT_FALSE(element.hasClass("tw"));
  EXPECT_FALSE(element.hasClass("one two"));
  EXPECT_FALSE(element.hasClass(""));
}

TEST_F(SVGElementClassListTests, AddClassAppends) {
  SVGElement element = createWithClass(std::nullopt);
  EXPECT_THAT(element.addClass("a"), Succeeds());
  EXPECT_THAT(element.getAttribute("class"), Optional(Eq("a")));
  EXPECT_THAT(element.addClass("b"), Succeeds());
  EXPECT_THAT(element.getAttribute("class"), Optional(Eq("a b")));
  EXPECT_THAT(element.className(), Eq("a b"));
}

// https://dom.spec.whatwg.org/#dom-domtokenlist-add runs the update steps for a name that is
// already present too.
TEST_F(SVGElementClassListTests, AddClassSerializesTheSetEvenIfPresent) {
  SVGElement element = createWithClass("  b a\tb ");
  EXPECT_THAT(element.addClass("a"), Succeeds());
  EXPECT_THAT(element.getAttribute("class"), Optional(Eq("b a")));
}

TEST_F(SVGElementClassListTests, RemoveClassKeepsTheOtherNames) {
  SVGElement element = createWithClass(" a  b a c ");
  EXPECT_THAT(element.removeClass("a"), Succeeds());
  EXPECT_THAT(element.getAttribute("class"), Optional(Eq("b c")));
  EXPECT_THAT(element.removeClass("missing"), Succeeds());
  EXPECT_THAT(element.getAttribute("class"), Optional(Eq("b c")));
}

TEST_F(SVGElementClassListTests, RemoveClassLeavesAnEmptyAttributeButAddsNone) {
  SVGElement element = createWithClass("a");
  EXPECT_THAT(element.removeClass("a"), Succeeds());
  EXPECT_THAT(element.getAttribute("class"), Optional(Eq("")));

  SVGElement withoutClass = createWithClass(std::nullopt);
  EXPECT_THAT(withoutClass.removeClass("a"), Succeeds());
  EXPECT_THAT(withoutClass.getAttribute("class"), Eq(std::nullopt));
}

TEST_F(SVGElementClassListTests, ToggleClass) {
  struct Case {
    std::string_view before;
    std::optional<bool> force;
    bool result;
    std::string_view after;
  };
  // A toggle that changes nothing leaves the attribute as it is, including its whitespace.
  for (const Case& test : {Case{" b", std::nullopt, true, "b a"}, Case{" b", true, true, "b a"},
                           Case{" b", false, false, " b"}, Case{" b a", std::nullopt, false, "b"},
                           Case{" b a", true, true, " b a"}, Case{" b a", false, false, "b"}}) {
    SCOPED_TRACE(testing::Message()
                 << "before='" << test.before << "' force=" << testing::PrintToString(test.force));
    SVGElement element = createWithClass(test.before);
    EXPECT_THAT(element.toggleClass("a", test.force), HoldsValue(test.result));
    EXPECT_THAT(element.getAttribute("class"), Optional(Eq(test.after)));
  }
}

TEST_F(SVGElementClassListTests, InvalidNamesChangeNothing) {
  const auto errorFor = [](std::string_view name) {
    return name.empty() ? DomErrorType::SyntaxError : DomErrorType::InvalidCharacterError;
  };
  for (const std::string_view name : {"", " ", "a b", "a\n", "\tc"}) {
    SCOPED_TRACE(testing::Message() << "name='" << name << "'");
    SVGElement element = createWithClass(" a  b ");
    EXPECT_THAT(element.addClass(name), IsDomError(errorFor(name)));
    EXPECT_THAT(element.removeClass(name), IsDomError(errorFor(name)));
    EXPECT_THAT(element.toggleClass(name), IsDomError(errorFor(name)));
    EXPECT_THAT(element.toggleClass(name, true), IsDomError(errorFor(name)));
    // The DOM checks the name even if there is nothing to remove.
    EXPECT_THAT(element.toggleClass(name, false), IsDomError(errorFor(name)));
    EXPECT_THAT(element.getAttribute("class"), Optional(Eq(" a  b ")));
  }
}

TEST_F(SVGElementClassListTests, ParsedDocumentUpdatesSelectorsStyleAndSource) {
  auto document = instantiateSubtree(R"svg(
    <style>.on { opacity: 0.25 } .on + rect { opacity: 0.5 }</style>
    <rect id="a" class="base"/>
    <rect id="b"/>
  )svg");
  SVGElement a = document.querySelector("#a").value();
  SVGElement b = document.querySelector("#b").value();
  ASSERT_THAT(a.getComputedStyle().opacity.get(), Optional(1.0));

  EXPECT_THAT(a.addClass("on"), Succeeds());
  EXPECT_THAT(document.querySelector(".base.on"), Optional(Eq(a)));
  EXPECT_THAT(a.getComputedStyle().opacity.get(), Optional(0.25));
  EXPECT_THAT(b.getComputedStyle().opacity.get(), Optional(0.5));
  EXPECT_THAT(document.source(), HasSubstr(R"(<rect id="a" class="base on"/>)"));

  EXPECT_THAT(a.toggleClass("on"), HoldsValue(false));
  EXPECT_THAT(document.querySelector(".on"), Eq(std::nullopt));
  EXPECT_THAT(a.getComputedStyle().opacity.get(), Optional(1.0));
  EXPECT_THAT(b.getComputedStyle().opacity.get(), Optional(1.0));
  EXPECT_THAT(document.source(), HasSubstr(R"(<rect id="a" class="base"/>)"));
}

TEST_F(SVGElementClassListTests, WorksWithConcurrentDom) {
  SVGElement element = createWithClass("a");
  document_.setThreadingMode(ThreadingMode::ConcurrentDom);
  EXPECT_THAT(element.addClass("b"), Succeeds());
  EXPECT_THAT(element.removeClass("a"), Succeeds());
  EXPECT_THAT(element.toggleClass("c"), HoldsValue(true));
  EXPECT_TRUE(element.hasClass("b"));
  EXPECT_THAT(element.classList(), ElementsAre("b", "c"));
}

TEST(SVGElementClassListAnimationTests, UnchangedClassKeepsAnimatedGeometry) {
  constexpr std::string_view kShapes[] = {
      R"(<path id="a" class="on"><animate attributeName="d" values="M0 0h8v8z;M0 0h8v8z" dur="9s"/></path>)",
      R"(<polygon id="a" class="on"><animate attributeName="points" values="0,0 8,0 8,8;0,0 8,0 8,8" dur="9s"/></polygon>)",
  };
  for (const std::string_view shape : kShapes) {
    SCOPED_TRACE(shape);
    auto document = instantiateSubtree(shape);
    document.setTime(1);
    Renderer renderer;
    renderer.draw(document);
    const RendererBitmap before = renderer.takeSnapshot();

    document.querySelector("#a")->addClass("on");
    renderer.draw(document);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), before, "unchanged_class",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

}  // namespace
}  // namespace donner::svg
