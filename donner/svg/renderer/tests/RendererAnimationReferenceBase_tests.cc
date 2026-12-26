/// @file
/// An animated `href` is presented without replacing the authored one: getters return the authored
/// value, and an edit during playback changes it. Every expectation comes from a document that was
/// never animated.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGFilterElement.h"
#include "donner/svg/SVGGradientElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGTextPathElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/renderer/AnimationPresentation.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/TextTier.h"

namespace donner::svg {
namespace {

using testing::Eq;
using testing::Optional;

/// An element with an animatable `href`, whose target is `#p`.
struct ReferenceCase {
  std::string name;    //!< Test name.
  std::string markup;  //!< Document content, with `@` in place of the reference attribute.
  /// Reads the authored reference.
  std::function<std::optional<RcString>(const SVGElement&)> getter;
  /// Public setter, if the element has one.
  std::function<void(SVGElement&, std::string_view)> setter;
  bool usesFilter = false;         //!< Whether the document needs filter support.
  bool usesText = false;           //!< Whether the document needs text support.
  std::string base = "#a";         //!< Authored value.
  std::string animated = "#b";     //!< Value set by the animation.
  std::string edited = "#c";       //!< Value set during playback.
  std::string attribute = "href";  //!< Authored and animated attribute, `href` or `xlink:href`.
  /// Content without any reference that looks like the authored value.
  std::string baseContent = "<rect width='16' height='16' fill='red'/>";
  /// Content without any reference that looks like the animated value.
  std::string animatedContent = "<rect width='16' height='16' fill='blue'/>";
};

/// How the reference is edited during playback.
enum class Edit {
  Set,          //!< `setAttribute` with a new valid value.
  SetTwice,     //!< Two `setAttribute` calls without a render in between.
  SetAnimated,  //!< `setAttribute` with the value the animation presents.
  Remove,       //!< `removeAttribute`.
  TypedSetter,  //!< The element's own setter.
  XlinkSet,     //!< `setAttribute` of `xlink:href`, in a document authored with `xlink:href`.
  SourceEdit,   //!< An edit of the attribute value in the document source.
};

/// One kind of edit of an animated reference.
struct EditCase {
  ReferenceCase reference;  //!< The element and its values.
  Edit edit;                //!< How its reference is edited.
};

/// The test name of \p edit, which is a string literal.
std::string_view EditName(Edit edit) {
  switch (edit) {
    case Edit::Set: return "Set";
    case Edit::SetTwice: return "SetTwice";
    case Edit::SetAnimated: return "SetAnimated";
    case Edit::Remove: return "Remove";
    case Edit::TypedSetter: return "TypedSetter";
    case Edit::XlinkSet: return "XlinkSet";
    case Edit::SourceEdit: return "SourceEdit";
  }
  return "";
}

void PrintTo(const ReferenceCase& value, std::ostream* os) {
  *os << value.name;
}

void PrintTo(const EditCase& value, std::ostream* os) {
  *os << value.reference.name << "_" << EditName(value.edit);
}

/// Rects `a`, `b` and `c` in red, blue and lime.
constexpr std::string_view kShapes =
    "<defs><rect id='a' width='16' height='16' fill='red'/><rect id='b' width='16' height='16' "
    "fill='blue'/><rect id='c' width='16' height='16' fill='lime'/></defs>";

/// ` attribute='value'`, or nothing without a value.
std::string Attribute(std::string_view name, const std::optional<std::string>& value) {
  if (!value) {
    return "";
  }
  return " " + std::string(name) + "='" + *value + "'";
}

/// The document of \p item with \p attributes on the target, followed by \p animation.
SVGDocument MakeDocument(const ReferenceCase& item, std::string_view attributes,
                         std::string_view animation = {}) {
  std::string markup = item.markup;
  markup.replace(markup.find('@'), 1, attributes);
  return instantiateSubtree(
      "<g xmlns:xlink='http://www.w3.org/1999/xlink'>" + markup + std::string(animation) + "</g>",
      parser::SVGParser::Options(), Vector2i(16, 16));
}

/// The attribute of \p item as a qualified name.
xml::XMLQualifiedName AttributeName(const ReferenceCase& item) {
  return item.attribute == "href" ? xml::XMLQualifiedName("href")
                                  : xml::XMLQualifiedName("xlink", "href");
}

/// A `<set>` of the attribute of \p item to its animated value during the first second.
std::string SetFor1s(const ReferenceCase& item) {
  return "<set id='s' href='#p' attributeName='" + item.attribute + "' to='" + item.animated +
         "' dur='1s'/>";
}

/// The element `#p` of \p document.
SVGElement Target(SVGDocument& document) {
  std::optional<SVGElement> target = document.querySelector("#p");
  UTILS_RELEASE_ASSERT(target.has_value());
  return *target;
}

/// Draws \p document at \p time with \p renderer, which keeps its caches between calls.
RendererBitmap DrawAt(RendererInterface& renderer, SVGDocument& document, double time) {
  document.setTime(time);
  renderer.draw(document);
  return SnapshotActiveFrame(renderer);
}

RendererBitmap RenderContent(std::string_view content) {
  SVGDocument document =
      instantiateSubtree(content, parser::SVGParser::Options(), Vector2i(16, 16));
  return RenderDocumentWithActiveBackend(document);
}

RendererBitmap RenderAuthored(const ReferenceCase& item, std::string_view attributes) {
  SVGDocument document = MakeDocument(item, attributes);
  return RenderDocumentWithActiveBackend(document);
}

/// Applies \p edit to `#p` and returns the attributes that \p document then has on it.
std::string ApplyEdit(const ReferenceCase& item, Edit edit, SVGDocument& document) {
  SVGElement target = Target(document);
  const xml::XMLQualifiedName name = AttributeName(item);
  switch (edit) {
    case Edit::Set: target.setAttribute(name, item.edited); break;
    case Edit::SetTwice:
      target.setAttribute(name, "#first");
      target.setAttribute(name, item.edited);
      break;
    case Edit::SetAnimated:
      target.setAttribute(name, item.animated);
      return Attribute(item.attribute, item.animated);
    case Edit::Remove: target.removeAttribute(name); return "";
    case Edit::TypedSetter: item.setter(target, item.edited); break;
    case Edit::XlinkSet:
      target.setAttribute(xml::XMLQualifiedNameRef("xlink", "href"), item.edited);
      return Attribute("xlink:href", item.edited);
    case Edit::SourceEdit: {
      const std::string authored = Attribute(item.attribute, item.base);
      const std::size_t start = document.source().find(authored);
      UTILS_RELEASE_ASSERT(start != std::string_view::npos);
      const std::string replacement = Attribute(item.attribute, item.edited);
      const auto result = document.applySourceEdit(xml::XMLEditIntent{
          .range = {FileOffset::Offset(start), FileOffset::Offset(start + authored.size())},
          .replacement = replacement,
          .sourceVersion = document.sourceVersion(),
      });
      EXPECT_TRUE(result.applied);
      break;
    }
  }
  return Attribute(item.attribute, item.edited);
}

std::string AuthoredAttributes(const ReferenceCase& item, Edit edit) {
  return Attribute(edit == Edit::XlinkSet ? "xlink:href" : item.attribute, item.base);
}

bool IsSupported(const ReferenceCase& item) {
  return (!item.usesFilter ||
          ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) &&
         (!item.usesText || IsTextBuiltIn());
}

class RendererAnimationReferenceBase : public testing::TestWithParam<ReferenceCase> {};

TEST_P(RendererAnimationReferenceBase, PresentsTheAnimatedValueAndKeepsTheAuthoredOne) {
  const ReferenceCase& item = GetParam();
  if (!IsSupported(item)) {
    GTEST_SKIP() << "Filters or text are disabled in this configuration";
  }
  const std::string authored = Attribute(item.attribute, item.base);
  const RendererBitmap base = RenderContent(item.baseContent);
  const RendererBitmap animated = RenderContent(item.animatedContent);

  SVGDocument document = MakeDocument(item, authored, SetFor1s(item));
  const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  for (const double time : {0.5, 2.0, 0.5}) {
    SCOPED_TRACE(time);
    editor::tests::CompareBitmapToBitmap(DrawAt(*renderer, document, time),
                                         time < 1 ? animated : base,
                                         item.name + (time < 1 ? "_animated" : "_restored"),
                                         editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(item.getter(Target(document)), Optional(Eq(RcString(item.base))));
    EXPECT_THAT(Target(document).getAttribute(AttributeName(item)),
                Optional(Eq(RcString(item.base))));
  }
}

TEST_P(RendererAnimationReferenceBase, KeepsTheAuthoredValueWhenTheAnimationIsDetached) {
  const ReferenceCase& item = GetParam();
  if (!IsSupported(item)) {
    GTEST_SKIP() << "Filters or text are disabled in this configuration";
  }
  const std::string authored = Attribute(item.attribute, item.base);
  const auto hasAuthoredValue = Optional(Eq(RcString(item.base)));
  for (const bool retarget : {true, false}) {
    SCOPED_TRACE(retarget ? "retargeted" : "removed");
    SVGDocument document = MakeDocument(item, authored, SetFor1s(item));
    const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
    (void)DrawAt(*renderer, document, 0.5);

    std::optional<SVGElement> animation = document.querySelector("#s");
    ASSERT_THAT(animation, testing::Ne(std::nullopt));
    if (retarget) {
      animation->setAttribute("href", "#missing");
    } else {
      animation->remove();
    }
    EXPECT_THAT(item.getter(Target(document)), hasAuthoredValue) << "before the next render";
    editor::tests::CompareBitmapToBitmap(DrawAt(*renderer, document, 0.5),
                                         RenderAuthored(item, authored),
                                         item.name + (retarget ? "_retargeted" : "_removed"),
                                         editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(item.getter(Target(document)), hasAuthoredValue) << "after the next render";
  }
}

TEST_P(RendererAnimationReferenceBase, KeepsTheAuthoredValueWhenTheElementIsRemoved) {
  const ReferenceCase& item = GetParam();
  if (!IsSupported(item)) {
    GTEST_SKIP() << "Filters or text are disabled in this configuration";
  }
  const auto hasAuthoredValue = Optional(Eq(RcString(item.base)));
  SVGDocument document = MakeDocument(item, Attribute(item.attribute, item.base), SetFor1s(item));
  const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  (void)DrawAt(*renderer, document, 0.5);

  SVGElement target = Target(document);
  target.remove();
  EXPECT_THAT(item.getter(target), hasAuthoredValue) << "before the next render";
  (void)DrawAt(*renderer, document, 0.5);
  EXPECT_THAT(item.getter(target), hasAuthoredValue) << "after the next render";
}

/// Three large image references exceed what a long animated point list leaves of the animation's
/// memory budget, so nothing is animated. One `<use>` is animated before the images and one after
/// them, so that a reference was already replaced when the budget runs out, whichever order the
/// animations apply in.
TEST(RendererAnimationReferenceBudget, RejectedAnimationKeepsTheAuthoredValue) {
  constexpr std::size_t kLimit = components::AnimationResourceBudget::kMaximumOutputBytes;
  // Each byte of an animated point list is charged as text and as a point: 80 % of the limit.
  const std::string points = "0,0" + std::string(kLimit * 8 / 10 / (1 + sizeof(Vector2d)), ' ');
  // Each image is charged twice for its authored reference: 30 % of the limit for the three.
  const std::string image = "data:image/png;base64," + std::string(kLimit / 20, 'A');
  std::string content = std::string(kShapes) +
                        "<use id='p' href='#a'/><use id='q' href='#a'/>"
                        "<polygon id='points' points='0,0'/>";
  std::string animations = "<set href='#points' attributeName='points' to='" + points +
                           "' dur='1s'/><set href='#p' attributeName='href' to='#b' dur='1s'/>";
  for (int i = 0; i < 3; ++i) {
    const std::string id = "image" + std::to_string(i);
    content += "<image id='" + id + "' href='" + image + "'/>";
    animations += "<set href='#" + id + "' attributeName='href' to='data:,' dur='1s'/>";
  }
  animations += "<set href='#q' attributeName='href' to='#b' dur='1s'/>";
  const auto parse = [](std::string_view source) {
    return instantiateSubtree(source, parser::SVGParser::Options(), Vector2i(16, 16));
  };
  SVGDocument document = parse(content + animations);
  SVGDocument authored = parse(content);
  document.setTime(0.5);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(authored),
      "rejected_reference_animation", editor::tests::PixelmatchIdentityParams());
  const auto& budget = document.registry().ctx().get<components::AnimationResourceBudget>();
  EXPECT_TRUE(budget.rejected()) << "charged " << budget.outputBytes() << " output bytes";
  for (const std::string_view id : {"#p", "#q"}) {
    EXPECT_EQ(document.querySelector(id)->cast<SVGUseElement>().href(), "#a") << id;
  }
}

class RendererAnimationReferenceEdit : public testing::TestWithParam<EditCase> {};

/// The edit works without an animation, so a failure below belongs to the animation.
TEST_P(RendererAnimationReferenceEdit, WithoutAnimation) {
  const auto& [item, edit] = GetParam();
  if (!IsSupported(item)) {
    GTEST_SKIP() << "Filters or text are disabled in this configuration";
  }
  SVGDocument document = MakeDocument(item, AuthoredAttributes(item, edit));
  const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  (void)DrawAt(*renderer, document, 0.5);

  const std::string attributes = ApplyEdit(item, edit, document);
  SVGDocument reference = MakeDocument(item, attributes);
  const std::optional<RcString> expected = item.getter(Target(reference));
  EXPECT_THAT(item.getter(Target(document)), Eq(expected));
  editor::tests::CompareBitmapToBitmap(DrawAt(*renderer, document, 2.0),
                                       RenderAuthored(item, attributes),
                                       item.name + std::string(EditName(edit)) + "_control",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererAnimationReferenceEdit, DuringPlaybackMatchesTheAuthoredMarkup) {
  const auto& [item, edit] = GetParam();
  if (!IsSupported(item)) {
    GTEST_SKIP() << "Filters or text are disabled in this configuration";
  }
  const std::string name = item.name + std::string(EditName(edit));
  const RendererBitmap animated = RenderAuthored(item, Attribute(item.attribute, item.animated));

  SVGDocument document = MakeDocument(item, AuthoredAttributes(item, edit), SetFor1s(item));
  const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  (void)DrawAt(*renderer, document, 0.5);

  const std::string attributes = ApplyEdit(item, edit, document);
  SVGDocument reference = MakeDocument(item, attributes);
  const std::optional<RcString> expected = item.getter(Target(reference));
  const RendererBitmap edited = RenderAuthored(item, attributes);
  if (edit == Edit::Remove) {
    // The getters of `use` and `image` return a plain string, which is empty without a reference.
    EXPECT_EQ(expected.value_or(""), "");
  }
  EXPECT_THAT(item.getter(Target(document)), Eq(expected)) << "right after the edit";
  for (const double time : {0.5, 2.0}) {
    SCOPED_TRACE(time < 1 ? "playing" : "ended");
    editor::tests::CompareBitmapToBitmap(
        DrawAt(*renderer, document, time), time < 1 ? animated : edited,
        name + (time < 1 ? "_playing" : "_ended"), editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(item.getter(Target(document)), Eq(expected));
  }
}

template <typename Element>
std::optional<RcString> ReadHref(const SVGElement& element) {
  return element.cast<Element>().href();
}

template <typename Element>
void WriteHref(SVGElement& element, std::string_view value) {
  element.cast<Element>().setHref(RcString(value));
}

/// `<tag id='..' attributes>content</tag>` for `a`, `b` and `c`, with `$` in \p content replaced by
/// red, blue and lime.
std::string ThreeColors(std::string_view tag, std::string_view attributes,
                        std::string_view content) {
  std::string result;
  for (const auto& [id, color] :
       {std::pair("a", "red"), std::pair("b", "blue"), std::pair("c", "lime")}) {
    std::string body(content);
    body.replace(body.find('$'), 1, color);
    result += "<" + std::string(tag) + " id='" + id + "' " + std::string(attributes) + ">" + body +
              "</" + std::string(tag) + ">";
  }
  return result;
}

std::vector<ReferenceCase> ReferenceCases() {
  const std::string png = "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAA";
  const std::string red = png + "EElEQVR4nGP4z8AARAwQCgAf7gP9i18U1AAAAABJRU5ErkJggg==";
  const std::string blue = png + "D0lEQVR4nGNgYPgPRmAKABf2A/1+6zfzAAAAAElFTkSuQmCC";
  const std::string lime = png + "D0lEQVR4nGNg+M8AQhAKABvyA/1tVLjHAAAAAElFTkSuQmCC";
  const std::string shapes(kShapes);
  const std::string paint = "<rect width='16' height='16' fill='url(#p)'/>";
  const std::string filtered = "<rect width='16' height='16' filter='url(#p)'/>";
  std::vector<ReferenceCase> cases = {
      {.name = "Use",
       .markup = shapes + "<use id='p'@/>",
       .getter = &ReadHref<SVGUseElement>,
       .setter = &WriteHref<SVGUseElement>},
      {.name = "LinearGradient",
       .markup = ThreeColors("linearGradient", "", "<stop stop-color='$'/>") +
                 "<linearGradient id='p'@/>" + paint,
       .getter = &ReadHref<SVGGradientElement>,
       .setter = &WriteHref<SVGGradientElement>},
      {.name = "RadialGradient",
       .markup = ThreeColors("radialGradient", "", "<stop stop-color='$'/>") +
                 "<radialGradient id='p'@/>" + paint,
       .getter = &ReadHref<SVGGradientElement>,
       .setter = &WriteHref<SVGGradientElement>},
      {.name = "Pattern",
       .markup = ThreeColors("pattern", "width='1' height='1'",
                             "<rect width='16' height='16' fill='$'/>") +
                 "<pattern id='p'@/>" + paint,
       .getter = &ReadHref<SVGPatternElement>,
       .setter =
           [](SVGElement& element, std::string_view value) {
             const RcStringOrRef href(value);
             element.cast<SVGPatternElement>().setHref(href);
           }},
      {.name = "Filter",
       .markup =
           ThreeColors("filter", "", "<feFlood flood-color='$'/>") + "<filter id='p'@/>" + filtered,
       .getter = &ReadHref<SVGFilterElement>,
       .setter =
           [](SVGElement& element, std::string_view value) {
             const RcStringOrRef href(value);
             element.cast<SVGFilterElement>().setHref(href);
           },
       .usesFilter = true},
      {.name = "FeImageFragment",
       .markup = shapes +
                 "<filter id='f' filterUnits='userSpaceOnUse' x='0' y='0' width='16' height='16'>"
                 "<feImage id='p' x='0' y='0' width='16' height='16'@/></filter>"
                 "<rect width='16' height='16' filter='url(#f)'/>",
       // There is no public getter, so this reads what one would return.
       .getter =
           [](const SVGElement& element) {
             return components::AuthoredReferenceValue(element.entityHandle());
           },
       .usesFilter = true},
      {.name = "TextPath",
       .markup = "<defs><path id='a' d='M0 6H16'/><path id='b' d='M0 11H16'/><path id='c' d='M0 "
                 "15H16'/></defs><text font-size='6'><textPath id='p'@>HH</textPath></text>",
       .getter = &ReadHref<SVGTextPathElement>,
       .setter = &WriteHref<SVGTextPathElement>,
       .usesText = true,
       .baseContent = "<text y='6' font-size='6'>HH</text>",
       .animatedContent = "<text y='11' font-size='6'>HH</text>"},
      {.name = "Image",
       .markup = "<image id='p' width='16' height='16'@/>",
       .getter = &ReadHref<SVGImageElement>,
       .setter = &WriteHref<SVGImageElement>,
       .base = red,
       .animated = blue,
       .edited = lime},
  };
  const auto fragment = std::find_if(cases.begin(), cases.end(), [](const ReferenceCase& item) {
    return item.name == "FeImageFragment";
  });
  ReferenceCase feImageData = *fragment;
  feImageData.name = "FeImageData";
  feImageData.base = red;
  feImageData.animated = blue;
  feImageData.edited = lime;
  cases.push_back(std::move(feImageData));

  const std::size_t count = cases.size();
  for (std::size_t i = 0; i < count; ++i) {
    ReferenceCase xlink = cases[i];
    xlink.name += "Xlink";
    xlink.attribute = "xlink:href";
    cases.push_back(std::move(xlink));
  }
  return cases;
}

std::vector<EditCase> EditCases() {
  std::vector<EditCase> result;
  for (const ReferenceCase& item : ReferenceCases()) {
    for (const Edit edit :
         {Edit::Set, Edit::SetTwice, Edit::SetAnimated, Edit::Remove, Edit::SourceEdit}) {
      result.push_back({item, edit});
    }
    if (item.attribute == "href") {
      result.push_back({item, Edit::XlinkSet});
      if (item.setter) {
        result.push_back({item, Edit::TypedSetter});
      }
    }
  }
  return result;
}

INSTANTIATE_TEST_SUITE_P(Elements, RendererAnimationReferenceBase,
                         testing::ValuesIn(ReferenceCases()), testing::PrintToStringParamName());
INSTANTIATE_TEST_SUITE_P(Elements, RendererAnimationReferenceEdit, testing::ValuesIn(EditCases()),
                         testing::PrintToStringParamName());

}  // namespace
}  // namespace donner::svg
