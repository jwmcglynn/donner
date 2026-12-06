#include <gtest/gtest.h>

#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/ScopedCommaDecimalGlobalLocale.h"
#include "donner/svg/SVGAnimateTransformElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/components/animation/AnimateTransformComponent.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/parser/ListParser.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/parser/TransformParser.h"

namespace donner::svg {

namespace {

SVGDocument parseSVGWithExperimental(std::string_view svg) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;

  ParseWarningSink warnings;
  auto result = parser::SVGParser::ParseSVG(svg, warnings, options);
  EXPECT_THAT(result, NoParseError()) << "Failed to parse SVG";
  return std::move(result.result());
}

std::string repeatedTransformValues(std::size_t count) {
  std::string values;
  values.reserve(count * 2);
  for (std::size_t i = 0; i < count; ++i) {
    values += "1;";
  }
  return values;
}

std::optional<std::string> getAnimatedTransform(SVGDocument& document, const char* selector,
                                                double time) {
  auto& registry = document.registry();
  components::AnimationSystem().advance(registry, time, nullptr);

  auto element = document.querySelector(selector);
  if (!element.has_value()) {
    return std::nullopt;
  }

  auto* animValues =
      registry.try_get<components::AnimatedValuesComponent>(element->entityHandle().entity());
  if (!animValues) {
    return std::nullopt;
  }

  auto it = animValues->overrides.find("transform");
  if (it == animValues->overrides.end()) {
    return std::nullopt;
  }
  return it->second;
}

}  // namespace

// --- Parsing tests ---

TEST(SVGAnimateTransformElement, ParseRotate) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="rotate"
                          from="0 50 50" to="360 50 50" begin="0s" dur="4s" />
      </rect>
    </svg>
  )");

  auto& registry = document.registry();
  auto view = registry.view<components::AnimateTransformComponent>();
  ASSERT_FALSE(view.begin() == view.end());

  auto entity = *view.begin();
  auto& comp = registry.get<components::AnimateTransformComponent>(entity);
  EXPECT_EQ(comp.type, components::TransformAnimationType::Rotate);
  ASSERT_TRUE(comp.from.has_value());
  EXPECT_EQ(comp.from.value(), "0 50 50");
  ASSERT_TRUE(comp.to.has_value());
  EXPECT_EQ(comp.to.value(), "360 50 50");
}

TEST(SVGAnimateTransformElement, ParseTranslate) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="translate"
                          from="0" to="100" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  auto& registry = document.registry();
  auto view = registry.view<components::AnimateTransformComponent>();
  auto entity = *view.begin();
  auto& comp = registry.get<components::AnimateTransformComponent>(entity);
  EXPECT_EQ(comp.type, components::TransformAnimationType::Translate);
}

TEST(SVGAnimateTransformElement, PacedTranslateUsesUnequalValueDistances) {
  auto document = parseSVGWithExperimental(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><rect id="r">
      <animateTransform attributeName="transform" type="translate" values="0 0;10 0;110 0"
                        calcMode="paced" dur="2s"/>
    </rect></svg>)svg");
  EXPECT_THAT(getAnimatedTransform(document, "#r", 1),
              testing::Optional(testing::StrEq("translate(55)")));
}

TEST(SVGAnimateTransformElement, HrefPrecedesXlinkHref) {
  auto document = parseSVGWithExperimental(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <rect id="primary"/><rect id="legacy"/>
      <animateTransform href="#primary" xlink:href="#legacy" attributeName="transform"
                        type="translate" from="0" to="100" dur="2s"/>
    </svg>)svg");
  EXPECT_THAT(getAnimatedTransform(document, "#primary", 1),
              testing::Optional(testing::StrEq("translate(50)")));
  EXPECT_THAT(getAnimatedTransform(document, "#legacy", 1), testing::Eq(std::nullopt));
}

TEST(SVGAnimateTransformElement, ParseScale) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="scale"
                          from="1" to="2" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  auto& registry = document.registry();
  auto view = registry.view<components::AnimateTransformComponent>();
  auto entity = *view.begin();
  auto& comp = registry.get<components::AnimateTransformComponent>(entity);
  EXPECT_EQ(comp.type, components::TransformAnimationType::Scale);
}

TEST(SVGAnimateTransformElement, ValuesListCapRejectsOverflowTransactionally) {
  const auto parsedValueCount = [](std::size_t count) {
    const std::string svg =
        "<svg xmlns='http://www.w3.org/2000/svg'><rect><animateTransform "
        "attributeName='transform' type='scale' values='" +
        repeatedTransformValues(count) + "'/></rect></svg>";
    auto document = parseSVGWithExperimental(svg);
    auto view = document.registry().view<components::AnimateTransformComponent>();
    EXPECT_FALSE(view.begin() == view.end());
    return document.registry()
        .get<components::AnimateTransformComponent>(*view.begin())
        .values.size();
  };

  EXPECT_EQ(parsedValueCount(parser::ListParser::kMaximumItems), parser::ListParser::kMaximumItems);
  EXPECT_EQ(parsedValueCount(parser::ListParser::kMaximumItems + 1), 0u);
}

// --- Interpolation tests ---

TEST(SVGAnimateTransformElement, RotateInterpolation) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="rotate"
                          from="0 50 50" to="360 50 50" begin="0s" dur="4s" />
      </rect>
    </svg>
  )");

  // At t=0: rotate(0, 50, 50)
  auto val0 = getAnimatedTransform(document, "#r", 0.0);
  ASSERT_TRUE(val0.has_value());
  EXPECT_EQ(val0.value(), "rotate(0, 50, 50)");

  // At t=2s (50%): rotate(180, 50, 50)
  auto val2 = getAnimatedTransform(document, "#r", 2.0);
  ASSERT_TRUE(val2.has_value());
  EXPECT_EQ(val2.value(), "rotate(180, 50, 50)");
}

TEST(SVGAnimateTransformElement, TranslateInterpolation) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="translate"
                          from="0 0" to="100 50" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  // At t=1s (50%): translate(50, 25)
  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "translate(50, 25)");
}

TEST(SVGAnimateTransformElement, ScaleInterpolation) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="scale"
                          from="1 1" to="2 3" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  // At t=1s (50%): scale(1.5, 2)
  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "scale(1.5, 2)");
}

TEST(SVGAnimateTransformElement, SkewXInterpolation) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="skewX"
                          from="0" to="30" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  // At t=1s (50%): skewX(15)
  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "skewX(15)");
}

TEST(SVGAnimateTransformElement, ByOnlyTranslate) {
  // A by-only animation goes from the neutral value (translate 0 0) to `by`.
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="translate"
                          by="100 50" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  // At t=1s (50%): translate(50, 25)
  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "translate(50, 25)");
}

TEST(SVGAnimateTransformElement, FromByTranslate) {
  // A from/by animation goes from `from` to `from + by`.
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="translate"
                          from="10 20" by="100 50" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  // At t=1s (50%): from (10, 20) halfway to (110, 70) is translate(60, 45)
  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "translate(60, 45)");
}

TEST(SVGAnimateTransformElement, ByOnlyScale) {
  // The SVG animation additive zero for scale is 0, so by="2" runs from 0 to 2.
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="scale"
                          by="2" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  // At t=1s (50%): scale(1)
  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "scale(1)");
}

TEST(SVGAnimateTransformElement, ByOnlyRotate) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="rotate"
                          by="90" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  // At t=1s (50%): rotate(45)
  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "rotate(45)");
}

TEST(SVGAnimateTransformElement, FreezeAfterEnd) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="rotate"
                          from="0" to="90" begin="0s" dur="1s" fill="freeze" />
      </rect>
    </svg>
  )");

  // After end with freeze: should be rotate(90)
  auto val = getAnimatedTransform(document, "#r", 2.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "rotate(90)");
}

TEST(SVGAnimateTransformElement, ValuesListInterpolation) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="rotate"
                          values="0;90;0" begin="0s" dur="4s" />
      </rect>
    </svg>
  )");

  // At t=1s (25%, midpoint of first interval): rotate(45)
  auto val1 = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val1.has_value());
  EXPECT_EQ(val1.value(), "rotate(45)");

  // At t=2s (50%, start of second interval): rotate(90)
  auto val2 = getAnimatedTransform(document, "#r", 2.0);
  ASSERT_TRUE(val2.has_value());
  EXPECT_EQ(val2.value(), "rotate(90)");

  // At t=3s (75%, midpoint of second interval): rotate(45)
  auto val3 = getAnimatedTransform(document, "#r", 3.0);
  ASSERT_TRUE(val3.has_value());
  EXPECT_EQ(val3.value(), "rotate(45)");
}

TEST(SVGAnimateTransformElement, SkewYInterpolation) {
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="skewY"
                          from="0" to="40" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "skewY(20)");
}

TEST(SVGAnimateTransformElement, SkewXByOnlyStartsFromIdentity) {
  // A by-only skew animates from the neutral skewX(0) to skewX(by).
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="skewX"
                          by="30" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "skewX(15)");
}

TEST(SVGAnimateTransformElement, ToOnlyTranslateAppliesConstant) {
  // A to-only animateTransform has a single keyframe applied for the whole active interval.
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="translate"
                          to="100 50" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  auto val05 = getAnimatedTransform(document, "#r", 0.5);
  ASSERT_TRUE(val05.has_value());
  EXPECT_EQ(val05.value(), "translate(100, 50)");

  auto val15 = getAnimatedTransform(document, "#r", 1.5);
  ASSERT_TRUE(val15.has_value());
  EXPECT_EQ(val15.value(), "translate(100, 50)");
}

TEST(SVGAnimateTransformElement, MissingValueSpecProducesNoOverride) {
  // <animateTransform> without values/from/to/by has nothing to apply.
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="scale" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  EXPECT_FALSE(getAnimatedTransform(document, "#r", 1.0).has_value());
}

TEST(SVGAnimateTransformElement, SingleNumberTranslatePadsTyToZero) {
  // translate with one number pads ty to 0, which is omitted from the formatted result.
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="translate"
                          from="0" to="100" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "translate(50)");
}

TEST(SVGAnimateTransformElement, TwoNumberRotatePadsCenterY) {
  // rotate with two numbers pads cy to 0; a nonzero cx keeps the center in the output.
  auto document = parseSVGWithExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="100" height="100">
        <animateTransform attributeName="transform" type="rotate"
                          from="0 25" to="90 25" begin="0s" dur="2s" />
      </rect>
    </svg>
  )");

  auto val = getAnimatedTransform(document, "#r", 1.0);
  ASSERT_TRUE(val.has_value());
  EXPECT_EQ(val.value(), "rotate(45, 25, 0)");
}

TEST(SVGAnimateTransformElement, RejectsMissingAndNonTransformAttributeNames) {
  for (const std::string_view name : {"", "fill", "gradientTransform", "patternTransform"}) {
    SCOPED_TRACE(name);
    auto document = parseSVGWithExperimental(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg"><rect id="r">
        <animateTransform id="a" type="translate" from="0" to="20" dur="2s"/>
      </rect></svg>)svg");
    if (!name.empty()) {
      document.querySelector("#a")->setAttribute("attributeName", name);
    }
    EXPECT_THAT(getAnimatedTransform(document, "#r", 1), testing::Eq(std::nullopt));
  }
}

TEST(SVGAnimateTransformElement, PaintTransformsRetainTheirUnderlyingValue) {
  for (const std::string_view tag : {"linearGradient", "pattern"}) {
    const std::string name = tag == "pattern" ? "patternTransform" : "gradientTransform";
    auto document = parseSVGWithExperimental(
        "<svg xmlns='http://www.w3.org/2000/svg'><" + std::string(tag) + " id='r' " + name +
        "='translate(100)'><animateTransform attributeName='" + name +
        "' type='translate' from='0' to='20' dur='2s' additive='sum'/></" + std::string(tag) +
        "></svg>");
    components::AnimationSystem().advance(document.registry(), 1);
    const auto& values = document.querySelector("#r")
                             ->entityHandle()
                             .get<components::AnimatedValuesComponent>()
                             .overrides;
    ASSERT_THAT(values, testing::Contains(testing::Key(name)));
    auto parsed = parser::TransformParser::Parse(values.at(name));
    ASSERT_THAT(parsed, NoParseError());
    EXPECT_EQ(parsed.result().transformPosition(Vector2d()).x, 110);
  }
}

TEST(SVGAnimateTransformElement, TypedTransformIsTheUnderlyingValue) {
  auto document = parseSVGWithExperimental(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><rect id="r">
      <animateTransform attributeName="transform" type="translate" from="0" to="20"
                        dur="2s" additive="sum"/>
    </rect></svg>)svg");
  document.querySelector("#r")->cast<SVGGraphicsElement>().setTransform(
      Transform2d::Translate({100, 0}));
  const auto value = getAnimatedTransform(document, "#r", 1);
  ASSERT_THAT(value, testing::Ne(std::nullopt));
  auto parsed = parser::TransformParser::Parse(*value);
  ASSERT_THAT(parsed, NoParseError());
  EXPECT_EQ(parsed.result().transformPosition(Vector2d()).x, 110);
}

// Animated values are serialized to text and parsed back by locale-independent parsers, so the
// C++ global locale must not change their formatting.
TEST(SVGAnimateTransformElement, SerializedValueIgnoresGlobalLocale) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><rect id="r">
      <animateTransform attributeName="transform" type="translate" from="0" to="2001" dur="2s"/>
    </rect></svg>)svg";
  auto classicDocument = parseSVGWithExperimental(kSource);
  ASSERT_THAT(getAnimatedTransform(classicDocument, "#r", 1),
              testing::Optional(testing::StrEq("translate(1000.5)")));

  const ScopedCommaDecimalGlobalLocale commaDecimalLocale;
  auto document = parseSVGWithExperimental(kSource);
  EXPECT_THAT(getAnimatedTransform(document, "#r", 1),
              testing::Optional(testing::StrEq("translate(1000.5)")));
}

TEST(SVGAnimateTransformElement, ToOverridesByWhenFromIsAbsent) {
  auto document = parseSVGWithExperimental(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><rect id="r" width="10" height="10">
      <animateTransform attributeName="transform" type="translate"
                        to="16 8" by="100 50" begin="0s" dur="2s"/>
    </rect></svg>)svg");

  EXPECT_THAT(getAnimatedTransform(document, "#r", 1.0),
              testing::Optional(testing::StrEq("translate(16, 8)")));
}

TEST(SVGAnimateTransformElement, SetAttributeFillFreezeWritesTimingAttribute) {
  auto document = parseSVGWithExperimental(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><rect id="r" width="10" height="10"/></svg>)svg");
  auto target = document.querySelector("#r");
  ASSERT_THAT(target, testing::Ne(std::nullopt));

  auto track = SVGAnimateTransformElement::Create(document);
  const auto presentationResult = track.trySetPresentationAttribute("fill", "freeze");
  ASSERT_THAT(presentationResult.hasResult(), testing::IsTrue());
  EXPECT_THAT(presentationResult.result(), testing::IsFalse());

  track.setAttribute("attributeName", "transform");
  track.setAttribute("type", "translate");
  track.setAttribute("from", "0 0");
  track.setAttribute("to", "20 10");
  track.setAttribute("dur", "2s");
  target->appendChild(track);
  EXPECT_THAT(getAnimatedTransform(document, "#r", 3.0), testing::Eq(std::nullopt));

  track.setAttribute("fill", "freeze");
  EXPECT_THAT(track.getAttribute("fill"), testing::Optional(testing::Eq(RcString("freeze"))));
  EXPECT_THAT(getAnimatedTransform(document, "#r", 3.0),
              testing::Optional(testing::StrEq("translate(20, 10)")));
}

}  // namespace donner::svg
