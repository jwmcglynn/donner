/// @file
/// The authored transform list of \c transform, \c gradientTransform and \c patternTransform.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Transform.h"
#include "donner/base/Utils.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGClipPathElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGradientElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/core/TransformFunction.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

using testing::ElementsAre;
using testing::Eq;
using testing::IsEmpty;
using testing::Ne;
using testing::Optional;

namespace donner::svg {
namespace {

using TransformList = std::vector<TransformFunction>;

SVGDocument ParseDocument(std::string_view content) {
  const std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\">" +
      std::string(content) + "</svg>";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto maybeDocument = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(maybeDocument, NoParseError());
  return std::move(maybeDocument).result();
}

template <typename ElementT>
ElementT Get(SVGDocument& document, std::string_view selector) {
  std::optional<SVGElement> element = document.querySelector(selector);
  UTILS_RELEASE_ASSERT_MSG(element.has_value(), "test document is missing the queried element");
  return element->cast<ElementT>();
}

RendererBitmap Draw(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// Expects \p edited, which was drawn before its last edit, to draw like a new document with
/// \p expectedContent, and that content to differ from \p before.
void ExpectDrawsLike(SVGDocument& edited, const RendererBitmap& before,
                     std::string_view expectedContent, std::string_view label) {
  SVGDocument fresh = ParseDocument(expectedContent);
  const RendererBitmap expected = Draw(fresh);

  auto anyDifference = editor::tests::PixelmatchIdentityParams();
  anyDifference.maxMismatchedPixels = std::numeric_limits<int>::max();
  int changedPixels = 0;
  editor::tests::CompareBitmapToBitmap(before, expected, std::string(label) + "_before",
                                       anyDifference, &changedPixels);
  EXPECT_GT(changedPixels, 0) << "The edit must be visible";
  editor::tests::CompareBitmapToBitmap(Draw(edited), expected, std::string(label) + "_after",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGTransformListTests, RoundTripsAuthoredFunctions) {
  SVGDocument document = ParseDocument(
      R"svg(<rect id="r" width="4" height="4" transform="translate(5,6) rotate(30 10 10)"/>)svg");
  SVGRectElement rect = Get<SVGRectElement>(document, "#r");

  TransformList functions = rect.transformList();
  EXPECT_THAT(functions, ElementsAre(TransformFunction::Translate({5, 6}),
                                     TransformFunction::Rotate(30, {10, 10})));
  EXPECT_THAT(rect.transform(),
              TransformEq(TransformFunction::ConsolidatedParentFromLocal(functions)));

  // Reading does not rewrite the attribute, and an edit keeps the other functions.
  EXPECT_THAT(rect.getAttribute("transform"), Optional(Eq("translate(5,6) rotate(30 10 10)")));
  functions[1] = TransformFunction::Rotate(45, functions[1].center());
  EXPECT_TRUE(rect.setTransformList(functions));

  EXPECT_THAT(rect.getAttribute("transform"), Optional(Eq("translate(5 6) rotate(45 10 10)")));
  EXPECT_THAT(rect.transformList(), Eq(functions));
  EXPECT_THAT(rect.transform(),
              TransformEq(TransformFunction::ConsolidatedParentFromLocal(functions)));
  EXPECT_THAT(document.querySelector("[transform='translate(5 6) rotate(45 10 10)']"),
              Ne(std::nullopt));
}

/// SVG 2 uses the attribute's initial value, an empty list, when it is absent or invalid.
TEST(SVGTransformListTests, AbsentEmptyAndInvalidAttributesAreEmptyLists) {
  for (const std::string_view attribute :
       {"", "transform=''", "transform='  '", "transform='none'", "transform='rotate(30 10)'",
        "transform='translate(1 2) spin(3)'", "transform='translate(1px, 2px)'",
        "transform='scale(1e308) scale(10)'", "transform='var(--t)'"}) {
    SCOPED_TRACE(attribute);
    SVGDocument document =
        ParseDocument("<rect id='r' style='--t: scale(2)' " + std::string(attribute) + "/>");
    EXPECT_THAT(Get<SVGRectElement>(document, "#r").transformList(), IsEmpty());
  }
}

TEST(SVGTransformListTests, InvalidAttributeAfterValidOneIsEmpty) {
  SVGDocument document = ParseDocument(R"svg(<rect id="r" transform="scale(2)"/>)svg");
  SVGRectElement rect = Get<SVGRectElement>(document, "#r");
  rect.setAttribute("transform", "bogus");
  EXPECT_THAT(rect.transformList(), IsEmpty());
  EXPECT_THAT(rect.transform(), TransformIsIdentity());

  EXPECT_TRUE(rect.setTransformList({TransformFunction::SkewX(10)}));
  EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::SkewX(10)));
  EXPECT_THAT(rect.transform(), TransformEq(TransformFunction::SkewX(10).parentFromLocal()));
}

/// Like `SVGTransformList.clear()`, an empty list writes an empty attribute.
TEST(SVGTransformListTests, SetEmptyList) {
  SVGDocument document = ParseDocument(R"svg(<rect id="r" transform="scale(2)"/>)svg");
  SVGRectElement rect = Get<SVGRectElement>(document, "#r");

  EXPECT_TRUE(rect.setTransformList({}));
  EXPECT_THAT(rect.getAttribute("transform"), Optional(Eq("")));
  EXPECT_THAT(rect.transformList(), IsEmpty());
  EXPECT_THAT(rect.transform(), TransformIsIdentity());
}

/// The list is the attribute, so a CSS declaration changes the computed matrix but not the list.
TEST(SVGTransformListTests, CssTransformOverridesTheMatrixOnly) {
  SVGDocument document = ParseDocument(R"svg(
    <style>#rule { transform: scale(3) }</style>
    <rect id="rule" transform="rotate(30 10 10)"/>
    <rect id="inline" transform="rotate(30 10 10)" style="transform: scale(3)"/>
    <rect id="cssOnly" style="transform: scale(3)"/>
  )svg");

  for (const std::string_view selector : {"#rule", "#inline"}) {
    SCOPED_TRACE(selector);
    SVGRectElement rect = Get<SVGRectElement>(document, selector);
    EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::Rotate(30, {10, 10})));
    EXPECT_THAT(rect.transform(), TransformIs(3, 0, 0, 3, 0, 0));

    EXPECT_TRUE(rect.setTransformList({TransformFunction::Translate({1, 2})}));
    EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::Translate({1, 2})));
    EXPECT_THAT(rect.transform(), TransformIs(3, 0, 0, 3, 0, 0));
  }

  SVGRectElement cssOnly = Get<SVGRectElement>(document, "#cssOnly");
  EXPECT_THAT(cssOnly.transformList(), IsEmpty());
  EXPECT_THAT(cssOnly.transform(), TransformIs(3, 0, 0, 3, 0, 0));
}

/// `setTransform` writes the serialized transform attribute, and a later list replaces it.
TEST(SVGTransformListTests, CombinesWithSetTransform) {
  SVGDocument document = ParseDocument(R"svg(<rect id="r" transform="rotate(30 10 10)"/>)svg");
  SVGRectElement rect = Get<SVGRectElement>(document, "#r");

  rect.setTransform(Transform2d::Translate({3, 4}));
  EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::Translate({3, 4})));

  EXPECT_TRUE(rect.setTransformList({TransformFunction::Scale({2, 5})}));
  EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::Scale({2, 5})));
  EXPECT_THAT(rect.transform(), TransformIs(2, 0, 0, 5, 0, 0));
}

TEST(SVGTransformListTests, RejectsNonFiniteLists) {
  SVGDocument document = ParseDocument(R"svg(<rect id="r" transform="scale(2)"/>)svg");
  SVGRectElement rect = Get<SVGRectElement>(document, "#r");

  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(rect.setTransformList({TransformFunction::Translate({kInfinity, 0})}));
  EXPECT_FALSE(rect.setTransformList({TransformFunction::Rotate(kNaN)}));
  EXPECT_FALSE(rect.setTransformList(
      {TransformFunction::Scale({1e200, 1}), TransformFunction::Scale({1e200, 1})}));

  EXPECT_THAT(rect.getAttribute("transform"), Optional(Eq("scale(2)")));
  EXPECT_THAT(rect.transform(), TransformIs(2, 0, 0, 2, 0, 0));
}

/// An animation changes the presented transform, not the authored list.
TEST(SVGTransformListTests, AnimationKeepsTheAuthoredList) {
  SVGDocument document = ParseDocument(R"svg(
    <rect id="r" width="4" height="4" transform="rotate(30 10 10)">
      <animateTransform attributeName="transform" type="translate" from="0 0" to="8 0" dur="2s"/>
    </rect>
  )svg");
  document.setTime(1.0);
  Draw(document);
  EXPECT_THAT(Get<SVGRectElement>(document, "#r").transformList(),
              ElementsAre(TransformFunction::Rotate(30, {10, 10})));
}

/// A typed setter writes the transform attribute, which persists while an animation is presented.
TEST(SVGTransformListTests, AnimationKeepsTheMatrixOfSetTransform) {
  SVGDocument document = ParseDocument(R"svg(
    <rect id="r" width="4" height="4" transform="rotate(30 10 10)">
      <animateTransform attributeName="transform" type="translate" from="0 0" to="8 0" dur="2s"/>
    </rect>
  )svg");
  SVGRectElement rect = Get<SVGRectElement>(document, "#r");
  const Transform2d parentFromLocal = Transform2d::Translate(3, 4);
  rect.setTransform(parentFromLocal);
  document.setTime(1.0);
  Draw(document);
  EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::Translate({3, 4})));
}

/// A list set while an animation is presented replaces the matrix that the animation covers.
TEST(SVGTransformListTests, SetDuringAnimationReplacesTheMatrixOfSetTransform) {
  SVGDocument document = ParseDocument(R"svg(
    <rect id="r" width="4" height="4" transform="rotate(30 10 10)">
      <animateTransform attributeName="transform" type="translate" from="0 0" to="8 0" dur="2s"/>
    </rect>
  )svg");
  SVGRectElement rect = Get<SVGRectElement>(document, "#r");
  rect.setTransform(Transform2d::Translate(3, 4));
  document.setTime(1.0);
  Draw(document);

  EXPECT_TRUE(rect.setTransformList({TransformFunction::Scale({2, 5})}));
  EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::Scale({2, 5})));
  Draw(document);
  EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::Scale({2, 5})));
}

/// An empty list specifies no transform, so the one of the template applies, as without the
/// attribute. An identity function does override the template.
TEST(SVGTransformListTests, EmptyGradientListUsesTheTemplate) {
  const auto content = [](std::string_view attribute) {
    return "<linearGradient id='base' gradientTransform='rotate(90 0.5 0.5)'>"
           "<stop stop-color='red'/><stop offset='1' stop-color='blue'/></linearGradient>"
           "<linearGradient id='g' href='#base' " +
           std::string(attribute) + "/><rect width='32' height='32' fill='url(#g)'/>";
  };
  SVGDocument document = ParseDocument(content("gradientTransform='scale(0.5)'"));
  const RendererBitmap before = Draw(document);
  SVGGradientElement gradient = Get<SVGGradientElement>(document, "#g");
  EXPECT_TRUE(gradient.setGradientTransformList({}));
  EXPECT_THAT(gradient.getAttribute("gradientTransform"), Optional(Eq("")));
  ExpectDrawsLike(document, before, content(""), "transform_list_empty_gradient");

  const RendererBitmap inherited = Draw(document);
  EXPECT_TRUE(gradient.setGradientTransformList({TransformFunction::Translate({0, 0})}));
  ExpectDrawsLike(document, inherited, content("gradientTransform='translate(0)'"),
                  "transform_list_identity_gradient");
}

TEST(SVGTransformListTests, EmptyPatternListUsesTheTemplate) {
  const auto content = [](std::string_view attribute) {
    return "<pattern id='base' width='8' height='8' patternUnits='userSpaceOnUse' "
           "patternTransform='translate(3)'><rect width='4' height='8' fill='green'/></pattern>"
           "<pattern id='p' href='#base' " +
           std::string(attribute) + "/><rect width='32' height='32' fill='url(#p)'/>";
  };
  SVGDocument document = ParseDocument(content("patternTransform='scale(2)'"));
  const RendererBitmap before = Draw(document);
  EXPECT_TRUE(Get<SVGPatternElement>(document, "#p").setPatternTransformList({}));
  ExpectDrawsLike(document, before, content(""), "transform_list_empty_pattern");
}

TEST(SVGTransformListTests, NewElement) {
  SVGDocument document = ParseDocument("");
  SVGRectElement rect = SVGRectElement::Create(document);
  EXPECT_THAT(rect.transformList(), IsEmpty());
  EXPECT_TRUE(rect.setTransformList({TransformFunction::Rotate(30, {10, 10})}));
  EXPECT_THAT(rect.getAttribute("transform"), Optional(Eq("rotate(30 10 10)")));
}

TEST(SVGTransformListTests, RendersElementEdit) {
  const auto content = [](std::string_view transform) {
    return "<g id='t' transform='" + std::string(transform) +
           "'><rect x='8' y='12' width='16' height='8' fill='blue'/></g>";
  };
  SVGDocument document = ParseDocument(content("rotate(30 16 16)"));
  const RendererBitmap before = Draw(document);

  const std::string source(document.source());
  SVGGraphicsElement element = Get<SVGGraphicsElement>(document, "#t");
  EXPECT_TRUE(element.setTransformList(
      {TransformFunction::Translate({2, 0}), TransformFunction::Rotate(70, {16, 16})}));
  EXPECT_NE(document.source(), source);
  EXPECT_THAT(std::string(document.source()),
              ::testing::HasSubstr("transform='translate(2) rotate(70 16 16)'"));
  ExpectDrawsLike(document, before, content("translate(2 0) rotate(70 16 16)"),
                  "transform_list_element");
}

TEST(SVGTransformListTests, GradientTransform) {
  const auto content = [](std::string_view transform) {
    return "<linearGradient id='t' gradientTransform='" + std::string(transform) +
           "'><stop stop-color='red'/><stop offset='1' stop-color='blue'/></linearGradient>"
           "<rect width='32' height='32' fill='url(#t)'/>";
  };
  SVGDocument document = ParseDocument(content("rotate(30 0.5 0.5)"));
  const RendererBitmap before = Draw(document);

  SVGGradientElement gradient = Get<SVGGradientElement>(document, "#t");
  EXPECT_THAT(gradient.gradientTransformList(),
              ElementsAre(TransformFunction::Rotate(30, {0.5, 0.5})));
  EXPECT_TRUE(gradient.setGradientTransformList({TransformFunction::Rotate(90, {0.5, 0.5})}));
  EXPECT_THAT(gradient.getAttribute("gradientTransform"), Optional(Eq("rotate(90 0.5 0.5)")));
  EXPECT_THAT(gradient.getAttribute("transform"), Eq(std::nullopt));
  EXPECT_THAT(gradient.gradientTransform(),
              TransformEq(TransformFunction::Rotate(90, {0.5, 0.5}).parentFromLocal()));
  ExpectDrawsLike(document, before, content("rotate(90 0.5 0.5)"), "transform_list_gradient");

  gradient.setGradientTransform(Transform2d::Scale(2.0));
  EXPECT_THAT(gradient.gradientTransformList(), ElementsAre(TransformFunction::Scale({2, 2})));
}

/// A template's transform is inherited by the computed matrix only.
TEST(SVGTransformListTests, GradientTemplateListIsNotInherited) {
  SVGDocument document = ParseDocument(R"svg(
    <linearGradient id="base" gradientTransform="rotate(30)"/>
    <linearGradient id="t" href="#base"/>
  )svg");
  EXPECT_THAT(Get<SVGGradientElement>(document, "#t").gradientTransformList(), IsEmpty());
}

TEST(SVGTransformListTests, PatternTransform) {
  const auto content = [](std::string_view transform) {
    return "<pattern id='t' width='8' height='8' patternUnits='userSpaceOnUse' patternTransform='" +
           std::string(transform) +
           "'><rect width='4' height='4' fill='green'/></pattern>"
           "<rect width='32' height='32' fill='url(#t)'/>";
  };
  SVGDocument document = ParseDocument(content("translate(1) scale(2)"));
  const RendererBitmap before = Draw(document);

  SVGPatternElement pattern = Get<SVGPatternElement>(document, "#t");
  EXPECT_THAT(pattern.patternTransformList(),
              ElementsAre(TransformFunction::Translate({1, 0}), TransformFunction::Scale({2, 2})));
  EXPECT_TRUE(pattern.setPatternTransformList({TransformFunction::SkewX(20)}));
  EXPECT_THAT(pattern.getAttribute("patternTransform"), Optional(Eq("skewX(20)")));
  EXPECT_THAT(pattern.getAttribute("transform"), Eq(std::nullopt));
  EXPECT_THAT(pattern.patternTransform(),
              TransformEq(TransformFunction::SkewX(20).parentFromLocal()));
  ExpectDrawsLike(document, before, content("skewX(20)"), "transform_list_pattern");

  pattern.setPatternTransform(Transform2d::Scale(2.0));
  EXPECT_THAT(pattern.patternTransformList(), ElementsAre(TransformFunction::Scale({2, 2})));
}

TEST(SVGTransformListTests, IdentityPaintTransformOverridesTemplate) {
  {
    SVGDocument document = ParseDocument(R"svg(
      <linearGradient id="base" gradientTransform="translate(10 20)"/>
      <linearGradient id="g" href="#base" gradientTransform="scale(2)"/>
    )svg");
    SVGGradientElement gradient = Get<SVGGradientElement>(document, "#g");
    gradient.setGradientTransform(Transform2d());
    EXPECT_THAT(gradient.getAttribute("gradientTransform"), Optional(Eq("matrix(1 0 0 1 0 0)")));
    EXPECT_THAT(gradient.gradientTransform(), TransformEq(Transform2d()));
  }

  {
    SVGDocument document = ParseDocument(R"svg(
      <pattern id="base" width="8" height="8" patternTransform="translate(10 20)"/>
      <pattern id="p" href="#base" patternTransform="scale(2)"/>
    )svg");
    SVGPatternElement pattern = Get<SVGPatternElement>(document, "#p");
    pattern.setPatternTransform(Transform2d());
    EXPECT_THAT(pattern.getAttribute("patternTransform"), Optional(Eq("matrix(1 0 0 1 0 0)")));
    EXPECT_THAT(pattern.patternTransform(), TransformEq(Transform2d()));
  }
}

TEST(SVGTransformListTests, ClipPathTransform) {
  const auto content = [](std::string_view transform) {
    return "<clipPath id='t' transform='" + std::string(transform) +
           "'><rect x='8' y='12' width='16' height='8'/></clipPath>"
           "<rect width='32' height='32' fill='blue' clip-path='url(#t)'/>";
  };
  SVGDocument document = ParseDocument(content("rotate(30 16 16)"));
  const RendererBitmap before = Draw(document);

  SVGClipPathElement clipPath = Get<SVGClipPathElement>(document, "#t");
  EXPECT_THAT(clipPath.transformList(), ElementsAre(TransformFunction::Rotate(30, {16, 16})));
  EXPECT_THAT(clipPath.transform(),
              TransformEq(TransformFunction::Rotate(30, {16, 16}).parentFromLocal()));

  EXPECT_TRUE(clipPath.setTransformList({TransformFunction::Rotate(70, {16, 16})}));
  EXPECT_THAT(clipPath.getAttribute("transform"), Optional(Eq("rotate(70 16 16)")));
  EXPECT_THAT(clipPath.transform(),
              TransformEq(TransformFunction::Rotate(70, {16, 16}).parentFromLocal()));
  ExpectDrawsLike(document, before, content("rotate(70 16 16)"), "transform_list_clip_path");
}

}  // namespace
}  // namespace donner::svg
