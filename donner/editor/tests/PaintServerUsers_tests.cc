#include "donner/editor/PaintServerUsers.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "donner/editor/EditorApp.h"
#include "donner/editor/PaintServerEditing.h"
#include "donner/svg/SVGGraphicsElement.h"

namespace donner::editor {
namespace {

using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::IsEmpty;
using ::testing::Optional;
using ::testing::UnorderedElementsAre;

std::string IdOf(const svg::SVGElement& element) {
  return std::string(std::string_view(element.id()));
}

MATCHER_P3(User, elementId, kind, property,
           std::string("user ") + elementId + " " + ::testing::PrintToString(kind)) {
  return IdOf(arg.element) == elementId && arg.kind == kind && arg.property == property;
}

MATCHER_P(ElementWithId, id, std::string("element #") + id) {
  return IdOf(arg) == id;
}

class PaintServerUsersTest : public ::testing::Test {
protected:
  void load(std::string_view source) { ASSERT_TRUE(app_.loadFromString(source)); }

  svg::SVGElement element(std::string_view id) {
    const auto found = app_.document().document().querySelector("#" + std::string(id));
    EXPECT_THAT(found, ::testing::Ne(std::nullopt)) << "missing #" << id;
    return *found;
  }

  GradientUsers usersOf(std::string_view gradientId) {
    const PaintServerUsageIndex index(app_.document().document());
    return index.usersOf(element(gradientId));
  }

  TargetPaint classify(std::initializer_list<std::string_view> ids, PaintProperty property) {
    PaintEditTarget target{.property = property};
    for (const std::string_view id : ids) {
      target.elements.push_back(element(id));
    }
    const PaintServerUsageIndex index(app_.document().document());
    return ClassifyTargetPaint(index, target);
  }

  EditorApp app_;
};

constexpr std::optional<PaintProperty> kFill = PaintProperty::Fill;
constexpr std::optional<PaintProperty> kStroke = PaintProperty::Stroke;
constexpr std::optional<PaintProperty> kNoProperty = std::nullopt;

TEST_F(PaintServerUsersTest, CountsEveryDeclarationWhetherRenderedOrNot) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <style>.ruled { stroke: url(#g) }</style>
    <defs>
      <linearGradient id="g"><stop offset="0" stop-color="red"/></linearGradient>
      <symbol id="sym"><rect id="inSymbol" width="5" height="5" fill="url(#g)"/></symbol>
      <marker id="mark"><path id="inMarker" d="M0 0 L1 1" style="fill: url(#g)"/></marker>
      <rect id="inDefs" width="5" height="5" fill="url(#g)"/>
    </defs>
    <rect id="attribute" width="5" height="5" fill="url(#g)"/>
    <rect id="inline" width="5" height="5" style="stroke: url(#g)"/>
    <rect id="ruled" class="ruled" width="5" height="5"/>
    <g style="display: none"><rect id="hidden" width="5" height="5" fill="url(#g)"/></g>
    <g visibility="hidden"><rect id="invisible" width="5" height="5" fill="url(#g)"/></g>
    <rect id="other" width="5" height="5" fill="red"/>
  </svg>)svg");

  const GradientUsers users = usersOf("g");
  EXPECT_TRUE(users.complete);
  EXPECT_THAT(
      users.users,
      UnorderedElementsAre(User("inSymbol", GradientReferenceKind::PresentationAttribute, kFill),
                           User("inMarker", GradientReferenceKind::InlineStyle, kFill),
                           User("inDefs", GradientReferenceKind::PresentationAttribute, kFill),
                           User("attribute", GradientReferenceKind::PresentationAttribute, kFill),
                           User("inline", GradientReferenceKind::InlineStyle, kStroke),
                           User("ruled", GradientReferenceKind::StyleRule, kStroke),
                           User("hidden", GradientReferenceKind::PresentationAttribute, kFill),
                           User("invisible", GradientReferenceKind::PresentationAttribute, kFill)));
}

TEST_F(PaintServerUsersTest, CountsDeclarationsThatLoseTheCascade) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="g"/>
    <rect id="overridden" width="5" height="5" fill="url(#g)" style="fill: red"/>
  </svg>)svg");

  EXPECT_THAT(usersOf("g").users,
              ElementsAre(User("overridden", GradientReferenceKind::PresentationAttribute, kFill)));
}

TEST_F(PaintServerUsersTest, FollowsHrefTemplateChains) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
    <linearGradient id="base"><stop offset="0" stop-color="red"/></linearGradient>
    <linearGradient id="middle" href="#base"/>
    <radialGradient id="leaf" xlink:href="#middle"/>
    <rect id="usesBase" width="5" height="5" fill="url(#base)"/>
    <rect id="usesLeaf" width="5" height="5" stroke="url(#leaf)"/>
  </svg>)svg");

  const GradientUsers users = usersOf("base");
  EXPECT_TRUE(users.complete);
  EXPECT_THAT(users.users,
              UnorderedElementsAre(
                  User("usesBase", GradientReferenceKind::PresentationAttribute, kFill),
                  User("middle", GradientReferenceKind::Href, kNoProperty),
                  User("leaf", GradientReferenceKind::Href, kNoProperty),
                  User("usesLeaf", GradientReferenceKind::PresentationAttribute, kStroke)));
  EXPECT_THAT(usersOf("leaf").users,
              ElementsAre(User("usesLeaf", GradientReferenceKind::PresentationAttribute, kStroke)));
}

TEST_F(PaintServerUsersTest, FollowsTheAuthoredHrefWhileItIsAnimated) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="authored"/>
    <linearGradient id="animated"/>
    <linearGradient id="leaf" href="#authored">
      <set attributeName="href" to="#animated" dur="1s"/>
    </linearGradient>
    <rect id="target" width="5" height="5" fill="url(#leaf)"/>
  </svg>)svg");
  app_.document().document().setTime(0.5);
  // The bounding box query prepares the render tree, which applies the animation.
  (void)element("target").cast<svg::SVGGraphicsElement>().getBBox();

  EXPECT_THAT(
      usersOf("authored").users,
      UnorderedElementsAre(User("leaf", GradientReferenceKind::Href, kNoProperty),
                           User("target", GradientReferenceKind::PresentationAttribute, kFill)));
}

TEST_F(PaintServerUsersTest, CountsAnimationValues) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="g"/>
    <linearGradient id="h"/>
    <rect id="target" width="5" height="5" fill="red">
      <animate id="keyframes" attributeName="fill" values="red; url(#g); blue" dur="1s"/>
      <set id="setter" attributeName="stroke" to="url(#h)"/>
      <animate id="unrelated" attributeName="opacity" values="0;1" dur="1s"/>
    </rect>
  </svg>)svg");

  EXPECT_THAT(usersOf("g").users,
              ElementsAre(User("keyframes", GradientReferenceKind::Animation, kFill)));
  EXPECT_THAT(usersOf("h").users,
              ElementsAre(User("setter", GradientReferenceKind::Animation, kStroke)));
}

TEST_F(PaintServerUsersTest, CountsCustomPropertyPaintThroughComputedStyle) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="g"/>
    <rect id="variable" width="5" height="5" style="--paint: url(#g); fill: var(--paint)"/>
  </svg>)svg");

  EXPECT_THAT(usersOf("g").users,
              ElementsAre(User("variable", GradientReferenceKind::InlineStyle, kFill)));
}

TEST_F(PaintServerUsersTest, PinsGradientsNamedOutsideOneElement) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>.never { fill: url(#ruled) } .vars { --paint: url(#variable) }</style>
    <linearGradient id="ruled"/>
    <linearGradient id="variable"/>
    <linearGradient id="inlineVariable"/>
    <linearGradient id="animated"/>
    <linearGradient id="plain"/>
    <linearGradient id="template"><set attributeName="href" to="#animated"/></linearGradient>
    <rect id="r" width="5" height="5" fill="url(#plain)" style="--other: url(#inlineVariable)"/>
  </svg>)svg");

  const PaintServerUsageIndex index(app_.document().document());
  EXPECT_TRUE(index.pinned(element("ruled")));
  EXPECT_TRUE(index.pinned(element("variable")));
  EXPECT_TRUE(index.pinned(element("inlineVariable")));
  EXPECT_TRUE(index.pinned(element("animated")));
  EXPECT_FALSE(index.pinned(element("plain")));
}

// Every user of a shared gradient adds an entry under the same key, so a reference table that
// scans the entries for a key makes indexing quadratic in the number of users. Quadrupling the
// users must not raise the entries examined per user.
TEST_F(PaintServerUsersTest, ReferenceTableWorkPerUserDoesNotGrowWithSharedUsers) {
  constexpr double kMaximumProbesPerUser = 8;
  for (const int userCount : {500, 2000}) {
    SCOPED_TRACE(::testing::Message() << userCount << " users");
    std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><linearGradient id="g"/>)svg";
    for (int i = 0; i < userCount; ++i) {
      source += R"svg(<rect width="1" height="1" fill="url(#g)"/>)svg";
    }
    load(source + "</svg>");

    const PaintServerUsageIndex index(app_.document().document());
    const std::uint64_t probes = index.referenceKeyProbesForTesting();
    ASSERT_TRUE(index.complete());
    EXPECT_EQ(index.directUsersOf(element("g")).size(), static_cast<std::size_t>(userCount));
    EXPECT_LE(static_cast<double>(probes) / userCount, kMaximumProbesPerUser);
  }
}

// Constructing a property registry costs more than parsing a typical paint value, so indexing
// must not construct one for every element with a paint attribute.
TEST_F(PaintServerUsersTest, IndexingPaintAttributesDoesNotConstructARegistryPerElement) {
  constexpr std::uint64_t kMaximumRegistries = 2;
  for (const int userCount : {500, 2000}) {
    SCOPED_TRACE(::testing::Message() << userCount << " users");
    std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><linearGradient id="g"/>)svg";
    for (int i = 0; i < userCount; ++i) {
      source += R"svg(<rect width="1" height="1" fill="url(#g)" stroke="none"/>)svg";
    }
    load(source + "</svg>");

    const PaintServerUsageIndex index(app_.document().document());
    EXPECT_LE(index.paintParseRegistriesForTesting(), kMaximumRegistries);
    EXPECT_EQ(index.directUsersOf(element("g")).size(), static_cast<std::size_t>(userCount));
  }
}

// Common presentation-attribute paint values do not need CSS component-value tokenization during
// usage indexing, while escaped, commented, quoted, functional and malformed values still fall
// back to the CSS tokenizer.
TEST_F(PaintServerUsersTest, IndexingCommonPaintAttributesAvoidsComponentTokenization) {
  constexpr std::string_view kCommonElements[] = {
      R"svg(<rect width="1" height="1" fill="url(#g)" stroke="none"/>)svg",
      R"svg(<rect width="1" height="1" fill="url(#g) red" stroke="#112233"/>)svg",
      R"svg(<rect width="1" height="1" fill="url(#g) #00ff00" stroke="currentColor"/>)svg",
      R"svg(<rect width="1" height="1" fill="url(#g) none" stroke="context-stroke"/>)svg",
  };
  for (const int userCount : {500, 2000}) {
    SCOPED_TRACE(::testing::Message() << userCount << " users");
    std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><linearGradient id="g"/>)svg";
    for (int i = 0; i < userCount; ++i) {
      source += kCommonElements[static_cast<std::size_t>(i) % std::size(kCommonElements)];
    }
    load(source + "</svg>");

    const PaintServerUsageIndex index(app_.document().document());
    ASSERT_TRUE(index.complete());
    EXPECT_THAT(index.paintValueTokenizationsForTesting(), ::testing::Eq(0u));
    EXPECT_THAT(index.directUsersOf(element("g")),
                ::testing::SizeIs(static_cast<std::size_t>(userCount)));
  }
}

TEST_F(PaintServerUsersTest, IndexingComplexPaintAttributesFallsBackToComponentTokenization) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="g"/>
    <rect id="escaped" width="5" height="5" fill="u\72l(#g)"/>
    <rect id="commented" width="5" height="5" fill="url(#g)/*c*/"/>
    <rect id="quoted" width="5" height="5" fill='url("#g")'/>
    <rect id="functional" width="5" height="5" fill="rgb(1, 2, 3)"/>
    <rect id="malformed" width="5" height="5" fill="url(#"/>
  </svg>)svg");

  const PaintServerUsageIndex index(app_.document().document());
  EXPECT_THAT(index.paintValueTokenizationsForTesting(), ::testing::Eq(5u));
  EXPECT_THAT(
      index.usersOf(element("g")).users,
      UnorderedElementsAre(User("escaped", GradientReferenceKind::PresentationAttribute, kFill),
                           User("commented", GradientReferenceKind::PresentationAttribute, kFill),
                           User("quoted", GradientReferenceKind::PresentationAttribute, kFill)));
}

// Paint attribute values are parsed one after another, so each must be read on its own: an
// invalid or keyword value must not report the paint of an earlier element.
TEST_F(PaintServerUsersTest, EachPaintAttributeIsParsedIndependently) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="g"/>
    <linearGradient id="h"/>
    <rect id="first" width="5" height="5" fill="url(#g)" stroke="url(#h)"/>
    <rect id="invalid" width="5" height="5" fill="url(#" stroke="bogus"/>
    <rect id="inherit" width="5" height="5" fill="inherit" stroke="none"/>
    <rect id="fallback" width="5" height="5" fill="url(#h) red" stroke="url(#g)"/>
    <rect id="variable" width="5" height="5" style="--p: url(#g)" fill="var(--p)"/>
    <rect id="last" width="5" height="5" fill="red"/>
  </svg>)svg");

  EXPECT_THAT(
      usersOf("g").users,
      UnorderedElementsAre(User("first", GradientReferenceKind::PresentationAttribute, kFill),
                           User("fallback", GradientReferenceKind::PresentationAttribute, kStroke),
                           User("variable", GradientReferenceKind::PresentationAttribute, kFill)));
  EXPECT_THAT(
      usersOf("h").users,
      UnorderedElementsAre(User("first", GradientReferenceKind::PresentationAttribute, kStroke),
                           User("fallback", GradientReferenceKind::PresentationAttribute, kFill)));
}

// Animation values are parsed one after another too, so an invalid value must not report the paint
// of the value before it.
TEST_F(PaintServerUsersTest, EachAnimatedPaintValueIsParsedIndependently) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="g"/>
    <linearGradient id="h"/>
    <rect width="5" height="5">
      <animate id="anim" attributeName="fill" values="url(#g);url(#;inherit;url(#h)" dur="1s"/>
    </rect>
  </svg>)svg");

  EXPECT_THAT(usersOf("g").users,
              ElementsAre(User("anim", GradientReferenceKind::Animation, kFill)));
  EXPECT_THAT(usersOf("h").users,
              ElementsAre(User("anim", GradientReferenceKind::Animation, kFill)));
}

TEST_F(PaintServerUsersTest, HrefCycleMakesUsersIncomplete) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="a" href="#b"/>
    <linearGradient id="b" href="#a"/>
    <rect id="r" width="5" height="5" fill="url(#a)"/>
  </svg>)svg");

  EXPECT_FALSE(usersOf("a").complete);
  const PaintServerUsageIndex index(app_.document().document());
  EXPECT_FALSE(index.templateChain(element("a")).complete);
}

TEST_F(PaintServerUsersTest, ClassifiesNoneSolidLinearRadialAndMixed) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="lin"/>
    <radialGradient id="rad"/>
    <rect id="none" width="5" height="5" fill="none"/>
    <rect id="solid" width="5" height="5" fill="#336699"/>
    <rect id="linear" width="5" height="5" fill="url(#lin)"/>
    <rect id="linear2" width="5" height="5" style="fill: url(#lin)"/>
    <rect id="radial" width="5" height="5" fill="url(#rad)"/>
    <rect id="missing" width="5" height="5" fill="url(#nothing) green"/>
  </svg>)svg");

  EXPECT_EQ(classify({"none"}, PaintProperty::Fill).kind, PaintKind::None);
  const TargetPaint solid = classify({"solid"}, PaintProperty::Fill);
  EXPECT_EQ(solid.kind, PaintKind::Solid);
  EXPECT_THAT(solid.elements,
              ElementsAre(Field(&ElementPaint::color,
                                Optional(css::Color(css::RGBA(0x33, 0x66, 0x99, 0xFF))))));
  const TargetPaint linear = classify({"linear", "linear2"}, PaintProperty::Fill);
  EXPECT_EQ(linear.kind, PaintKind::LinearGradient);
  EXPECT_THAT(linear.sharedGradient, Optional(ElementWithId("lin")));
  EXPECT_EQ(classify({"radial"}, PaintProperty::Fill).kind, PaintKind::RadialGradient);
  const TargetPaint mixed = classify({"linear", "radial"}, PaintProperty::Fill);
  EXPECT_EQ(mixed.kind, PaintKind::Mixed);
  EXPECT_EQ(mixed.sharedGradient, std::nullopt);
  EXPECT_EQ(classify({"missing"}, PaintProperty::Fill).kind, PaintKind::Solid);
  EXPECT_EQ(classify({"solid"}, PaintProperty::Stroke).kind, PaintKind::None);
}

TEST_F(PaintServerUsersTest, InheritedGradientIsShownForTheChild) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="g"/>
    <g id="group" fill="url(#g)"><rect id="child" width="5" height="5"/></g>
  </svg>)svg");

  const TargetPaint paint = classify({"child"}, PaintProperty::Fill);
  EXPECT_EQ(paint.kind, PaintKind::LinearGradient);
  EXPECT_THAT(paint.sharedGradient, Optional(ElementWithId("g")));
}

TEST_F(PaintServerUsersTest, ReadOnlyReasons) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>#important { fill: red !important }</style>
    <linearGradient id="g"/>
    <linearGradient id="externalTemplate" href="other.svg#g"/>
    <pattern id="pat" width="1" height="1"/>
    <rect id="important" width="5" height="5" fill="url(#g)"/>
    <rect id="externalPaint" width="5" height="5" fill="url(other.svg#g)"/>
    <rect id="externalHref" width="5" height="5" fill="url(#externalTemplate)"/>
    <rect id="pattern" width="5" height="5" fill="url(#pat)"/>
    <rect id="plain" width="5" height="5" fill="url(#g)"/>
  </svg>)svg");

  const auto reasonFor = [this](std::string_view id) {
    return classify({id}, PaintProperty::Fill).readOnlyReason;
  };
  EXPECT_THAT(reasonFor("important"), Optional(PaintReadOnlyReason::ImportantStyleRule));
  EXPECT_THAT(reasonFor("externalPaint"), Optional(PaintReadOnlyReason::ExternalReference));
  EXPECT_THAT(reasonFor("externalHref"), Optional(PaintReadOnlyReason::ExternalReference));
  // Only a local gradient whose template is external is kept, for making a local copy.
  EXPECT_THAT(
      classify({"externalHref"}, PaintProperty::Fill).elements,
      ElementsAre(Field(&ElementPaint::gradient, Optional(ElementWithId("externalTemplate")))));
  EXPECT_THAT(classify({"externalPaint"}, PaintProperty::Fill).elements,
              ElementsAre(Field(&ElementPaint::gradient, testing::Eq(std::nullopt))));
  EXPECT_THAT(reasonFor("pattern"), Optional(PaintReadOnlyReason::UnsupportedPaint));
  EXPECT_EQ(reasonFor("plain"), std::nullopt);
  const TargetPaint combined = classify({"plain", "important"}, PaintProperty::Fill);
  EXPECT_EQ(combined.kind, PaintKind::ReadOnly);
  EXPECT_THAT(combined.readOnlyReason, Optional(PaintReadOnlyReason::ImportantStyleRule));
}

TEST_F(PaintServerUsersTest, ClassifySelectionPaintUsesTheEditorSelection) {
  load(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="r" width="5" height="5" fill="none" stroke="blue"/>
  </svg>)svg");
  app_.setSelection(element("r"));

  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Fill).kind, PaintKind::None);
  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Stroke).kind, PaintKind::Solid);
  app_.clearSelection();
  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).elements, IsEmpty());
}

}  // namespace
}  // namespace donner::editor
