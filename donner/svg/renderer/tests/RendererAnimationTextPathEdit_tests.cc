/// @file
/// Editing a text path attribute while it is animated gives the same result after the animation as
/// in a document that was never animated.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGTextPathElement.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

namespace donner::svg {
namespace {

using testing::AllOf;
using testing::Eq;
using testing::Field;
using testing::Property;

/// Edits of one attribute of a text path, made while an animation overrides it. The views refer to
/// string literals.
struct EditCase {
  std::string_view name;       //!< Test name.
  std::string_view attribute;  //!< The animated attribute.
  std::string base;            //!< Authored value.
  std::string animated;        //!< Value set by the animation.
  /// Values set one after the other without a render in between; `std::nullopt` removes the
  /// attribute.
  std::vector<std::optional<std::string>> edits;
};

void PrintTo(const EditCase& value, std::ostream* os) {
  *os << value.name;
}

/// A document whose text path has \p attribute set to \p value, if any, followed by \p animation.
SVGDocument TextPathDocument(std::string_view attribute, const std::optional<std::string>& value,
                             std::string_view animation = {}) {
  const std::string authored = value ? std::string(attribute) + "='" + *value + "'" : "";
  return instantiateSubtree(
      "<defs><path id='a' d='M1 9Q8 1 15 9'/></defs><text font-size='6'>"
      "<textPath id='p' href='#a' " +
          authored + ">HHH</textPath></text>" + std::string(animation),
      parser::SVGParser::Options(), Vector2i(16, 16));
}

SVGTextPathElement Target(SVGDocument& document) {
  std::optional<SVGElement> target = document.querySelector("#p");
  UTILS_RELEASE_ASSERT(target.has_value());
  return target->cast<SVGTextPathElement>();
}

const components::TextPathComponent& TypedState(SVGDocument& document UTILS_LIFETIME_BOUND) {
  return Target(document).entityHandle().get<components::TextPathComponent>();
}

/// Matches a text path whose getters return the same as those of \p expected.
testing::Matcher<SVGTextPathElement> HasGettersOf(const SVGTextPathElement& expected) {
  return AllOf(Property("side", &SVGTextPathElement::side, Eq(expected.side())),
               Property("method", &SVGTextPathElement::method, Eq(expected.method())),
               Property("spacing", &SVGTextPathElement::spacing, Eq(expected.spacing())));
}

/// Matches typed state that lays out the text the same way as \p expected.
testing::Matcher<components::TextPathComponent> HasStateOf(
    const components::TextPathComponent& expected) {
  using State = components::TextPathComponent;
  return AllOf(Field("side", &State::side, Eq(expected.side)),
               Field("method", &State::method, Eq(expected.method)),
               Field("spacing", &State::spacing, Eq(expected.spacing)),
               Field("inlinePath", &State::inlinePath, Eq(expected.inlinePath)));
}

class RendererAnimationTextPathEdit : public testing::TestWithParam<EditCase> {};

TEST_P(RendererAnimationTextPathEdit, MatchesTheAuthoredMarkup) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const EditCase& item = GetParam();
  const std::string set = "<set href='#p' attributeName='" + std::string(item.attribute) +
                          "' to='" + item.animated + "' dur='1s'/>";
  SVGDocument reference = TextPathDocument(item.attribute, item.edits.back());
  const RendererBitmap edited = RenderDocumentWithActiveBackend(reference);
  SVGDocument animatedReference = TextPathDocument(item.attribute, item.animated);
  const RendererBitmap animated = RenderDocumentWithActiveBackend(animatedReference);

  // Without the animation the edits already work, so a failure with it belongs to the animation.
  for (const bool animate : {false, true}) {
    SCOPED_TRACE(animate ? "animated" : "not animated");
    SVGDocument document = TextPathDocument(item.attribute, item.base, animate ? set : "");
    const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
    const auto drawAt = [&](double time) {
      document.setTime(time);
      renderer->draw(document);
      return SnapshotActiveFrame(*renderer);
    };
    (void)drawAt(0.5);

    for (const std::optional<std::string>& value : item.edits) {
      if (value) {
        Target(document).setAttribute(item.attribute, *value);
      } else {
        Target(document).removeAttribute(item.attribute);
      }
    }
    EXPECT_THAT(TypedState(document), HasStateOf(TypedState(reference))) << "right after the edit";
    EXPECT_THAT(Target(document), HasGettersOf(Target(reference))) << "right after the edit";

    const std::string name = std::string(item.name) + (animate ? "_animated" : "_control");
    editor::tests::CompareBitmapToBitmap(drawAt(0.5), animate ? animated : edited,
                                         name + "_playing",
                                         editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(Target(document), HasGettersOf(Target(reference))) << "after the next render";
    editor::tests::CompareBitmapToBitmap(drawAt(2.0), edited, name + "_ended",
                                         editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(TypedState(document), HasStateOf(TypedState(reference))) << "after the end";
    EXPECT_THAT(Target(document), HasGettersOf(Target(reference))) << "after the end";
  }
}

std::vector<EditCase> EditCases() {
  const std::string low = "M0 6H16";
  const std::string middle = "M0 11H16";
  const std::string high = "M0 15H16";
  return {
      {"SideValid", "side", "right", "left", {"left"}},
      {"SideInvalid", "side", "right", "left", {"bogus"}},
      {"SideRemoved", "side", "right", "left", {std::nullopt}},
      {"SideValidTwice", "side", "right", "left", {"left", "right"}},
      {"SideValidThenInvalid", "side", "left", "right", {"right", "bogus"}},
      {"SideValidThenRemoved", "side", "left", "right", {"right", std::nullopt}},
      {"MethodValid", "method", "stretch", "align", {"align"}},
      {"MethodInvalid", "method", "stretch", "align", {"bogus"}},
      {"MethodRemoved", "method", "stretch", "align", {std::nullopt}},
      {"MethodValidTwice", "method", "stretch", "align", {"align", "stretch"}},
      {"MethodValidThenInvalid", "method", "align", "stretch", {"stretch", "bogus"}},
      {"MethodValidThenRemoved", "method", "align", "stretch", {"stretch", std::nullopt}},
      {"SpacingValid", "spacing", "auto", "exact", {"exact"}},
      {"SpacingInvalid", "spacing", "auto", "exact", {"bogus"}},
      {"SpacingRemoved", "spacing", "auto", "exact", {std::nullopt}},
      {"SpacingValidTwice", "spacing", "auto", "exact", {"exact", "auto"}},
      {"SpacingValidThenInvalid", "spacing", "exact", "auto", {"auto", "bogus"}},
      {"SpacingValidThenRemoved", "spacing", "exact", "auto", {"auto", std::nullopt}},
      {"PathValid", "path", low, middle, {high}},
      {"PathInvalid", "path", low, middle, {"bogus"}},
      {"PathRemoved", "path", low, middle, {std::nullopt}},
      {"PathValidTwice", "path", low, middle, {middle, high}},
      {"PathValidThenInvalid", "path", low, middle, {high, "bogus"}},
      {"PathValidThenRemoved", "path", low, middle, {high, std::nullopt}},
  };
}

INSTANTIATE_TEST_SUITE_P(Attributes, RendererAnimationTextPathEdit, testing::ValuesIn(EditCases()),
                         testing::PrintToStringParamName());

}  // namespace
}  // namespace donner::svg
