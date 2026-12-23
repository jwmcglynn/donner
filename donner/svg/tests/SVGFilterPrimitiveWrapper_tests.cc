#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGFEBlendElement.h"
#include "donner/svg/SVGFEColorMatrixElement.h"
#include "donner/svg/SVGFEComponentTransferElement.h"
#include "donner/svg/SVGFECompositeElement.h"
#include "donner/svg/SVGFEConvolveMatrixElement.h"
#include "donner/svg/SVGFEDiffuseLightingElement.h"
#include "donner/svg/SVGFEDisplacementMapElement.h"
#include "donner/svg/SVGFEDistantLightElement.h"
#include "donner/svg/SVGFEDropShadowElement.h"
#include "donner/svg/SVGFEFloodElement.h"
#include "donner/svg/SVGFEFuncAElement.h"
#include "donner/svg/SVGFEFuncBElement.h"
#include "donner/svg/SVGFEFuncGElement.h"
#include "donner/svg/SVGFEFuncRElement.h"
#include "donner/svg/SVGFEGaussianBlurElement.h"
#include "donner/svg/SVGFEImageElement.h"
#include "donner/svg/SVGFEMergeElement.h"
#include "donner/svg/SVGFEMergeNodeElement.h"
#include "donner/svg/SVGFEMorphologyElement.h"
#include "donner/svg/SVGFEOffsetElement.h"
#include "donner/svg/SVGFEPointLightElement.h"
#include "donner/svg/SVGFESpecularLightingElement.h"
#include "donner/svg/SVGFESpotLightElement.h"
#include "donner/svg/SVGFETileElement.h"
#include "donner/svg/SVGFETurbulenceElement.h"
#include "donner/svg/SVGFilterElement.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg {
namespace {

using testing::Eq;
using testing::Optional;

template <typename ElementT>
void ExpectExperimentalElementInstantiates(std::string_view xml) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;

  auto fragment = instantiateSubtreeElementAs<ElementT>(xml, options);
  EXPECT_THAT(fragment.element.template tryCast<ElementT>(), testing::Ne(std::nullopt));
}

TEST(SVGFilterPrimitiveWrapperTests, TrivialWrappersInstantiate) {
  ExpectExperimentalElementInstantiates<SVGFEBlendElement>(R"(<feBlend />)");
  ExpectExperimentalElementInstantiates<SVGFEColorMatrixElement>(R"(<feColorMatrix />)");
  ExpectExperimentalElementInstantiates<SVGFEComponentTransferElement>(
      R"(<feComponentTransfer />)");
  ExpectExperimentalElementInstantiates<SVGFECompositeElement>(R"(<feComposite />)");
  ExpectExperimentalElementInstantiates<SVGFEConvolveMatrixElement>(R"(<feConvolveMatrix />)");
  ExpectExperimentalElementInstantiates<SVGFEDiffuseLightingElement>(R"(<feDiffuseLighting />)");
  ExpectExperimentalElementInstantiates<SVGFEDisplacementMapElement>(R"(<feDisplacementMap />)");
  ExpectExperimentalElementInstantiates<SVGFEDistantLightElement>(R"(<feDistantLight />)");
  ExpectExperimentalElementInstantiates<SVGFEDropShadowElement>(R"(<feDropShadow />)");
  ExpectExperimentalElementInstantiates<SVGFEFloodElement>(R"(<feFlood />)");
  ExpectExperimentalElementInstantiates<SVGFEFuncAElement>(R"(<feFuncA />)");
  ExpectExperimentalElementInstantiates<SVGFEFuncBElement>(R"(<feFuncB />)");
  ExpectExperimentalElementInstantiates<SVGFEFuncGElement>(R"(<feFuncG />)");
  ExpectExperimentalElementInstantiates<SVGFEFuncRElement>(R"(<feFuncR />)");
  ExpectExperimentalElementInstantiates<SVGFEGaussianBlurElement>(R"(<feGaussianBlur />)");
  ExpectExperimentalElementInstantiates<SVGFEImageElement>(R"(<feImage />)");
  ExpectExperimentalElementInstantiates<SVGFEMergeElement>(R"(<feMerge />)");
  ExpectExperimentalElementInstantiates<SVGFEMergeNodeElement>(R"(<feMergeNode />)");
  ExpectExperimentalElementInstantiates<SVGFEMorphologyElement>(R"(<feMorphology />)");
  ExpectExperimentalElementInstantiates<SVGFEPointLightElement>(R"(<fePointLight />)");
  ExpectExperimentalElementInstantiates<SVGFESpecularLightingElement>(R"(<feSpecularLighting />)");
  ExpectExperimentalElementInstantiates<SVGFESpotLightElement>(R"(<feSpotLight />)");
  ExpectExperimentalElementInstantiates<SVGFETileElement>(R"(<feTile />)");
  ExpectExperimentalElementInstantiates<SVGFETurbulenceElement>(R"(<feTurbulence />)");
}

TEST(SVGFilterPrimitiveWrapperTests, FeOffsetSetterAndGetter) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;

  auto offset = instantiateSubtreeElementAs<SVGFEOffsetElement>(R"(<feOffset />)", options);
  offset->setOffset(3.0, 4.0);

  EXPECT_DOUBLE_EQ(offset->dx(), 3.0);
  EXPECT_DOUBLE_EQ(offset->dy(), 4.0);
}

TEST(SVGFilterPrimitiveWrapperTests, FilterPrimitiveStandardAttributes) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;

  auto offset = instantiateSubtreeElementAs<SVGFEOffsetElement>(R"(<feOffset />)", options);
  EXPECT_THAT(offset->x(), LengthIs(-10.0, Lengthd::Unit::Percent));
  EXPECT_THAT(offset->y(), LengthIs(-10.0, Lengthd::Unit::Percent));
  EXPECT_THAT(offset->width(), LengthIs(120.0, Lengthd::Unit::Percent));
  EXPECT_THAT(offset->height(), LengthIs(120.0, Lengthd::Unit::Percent));
  EXPECT_EQ(offset->result(), std::nullopt);

  offset->setX(Lengthd(1, Lengthd::Unit::Px));
  offset->setY(Lengthd(2, Lengthd::Unit::Px));
  offset->setWidth(Lengthd(3, Lengthd::Unit::Px));
  offset->setHeight(Lengthd(4, Lengthd::Unit::Px));
  offset->setResult("out");

  EXPECT_THAT(offset->x(), LengthIs(1.0, Lengthd::Unit::Px));
  EXPECT_THAT(offset->y(), LengthIs(2.0, Lengthd::Unit::Px));
  EXPECT_THAT(offset->width(), LengthIs(3.0, Lengthd::Unit::Px));
  EXPECT_THAT(offset->height(), LengthIs(4.0, Lengthd::Unit::Px));
  EXPECT_THAT(offset->result(), testing::Optional(testing::Eq("out")));
}

TEST(SVGFilterPrimitiveWrapperTests, PrimitiveSettersInvalidateComputedFilter) {
  SVGDocument document;
  SVGFilterElement filter = SVGFilterElement::Create(document);
  SVGFEGaussianBlurElement blur = SVGFEGaussianBlurElement::Create(document);
  SVGFEOffsetElement offset = SVGFEOffsetElement::Create(document);
  filter.appendChild(blur);
  filter.appendChild(offset);

  filter.entityHandle().emplace<components::ComputedFilterComponent>();
  offset.setOffset(1.0, 2.0);
  EXPECT_FALSE(filter.entityHandle().all_of<components::ComputedFilterComponent>());

  filter.entityHandle().emplace<components::ComputedFilterComponent>();
  offset.setResult("offsetOut");
  EXPECT_FALSE(filter.entityHandle().all_of<components::ComputedFilterComponent>());

  filter.entityHandle().emplace<components::ComputedFilterComponent>();
  blur.setStdDeviation(3.0, 4.0);
  EXPECT_FALSE(filter.entityHandle().all_of<components::ComputedFilterComponent>());
}

/// Parses a filter whose `<ElementT id="p">` has \p attributes, and returns the document.
template <typename ElementT>
SVGDocument DocumentWith(std::string_view attributes) {
  return instantiateSubtree("<filter id='f'><" + std::string(ElementT::Tag) + " id='p' " +
                            std::string(attributes) + "/></filter>");
}

template <typename ElementT>
ElementT ElementP(SVGDocument& document) {
  return document.querySelector("#p")->cast<ElementT>();
}

/// The three states of an input accessor and its reflection to the content attribute.
template <typename ElementT>
void ExpectInputReflects(std::string_view attribute,
                         std::optional<RcString> (ElementT::*get)() const,
                         void (ElementT::*set)(const std::optional<RcStringOrRef>&)) {
  SCOPED_TRACE(std::string(ElementT::Tag) + " " + std::string(attribute));
  const xml::XMLQualifiedNameRef name(attribute);

  SVGDocument parsed = DocumentWith<ElementT>(std::string(attribute) + "='SourceAlpha'");
  EXPECT_THAT((ElementP<ElementT>(parsed).*get)(), Optional(RcString("SourceAlpha")));

  SVGDocument document = DocumentWith<ElementT>("");
  ElementT element = ElementP<ElementT>(document);
  EXPECT_THAT((element.*get)(), Eq(std::nullopt));

  (element.*set)("blurred");
  EXPECT_THAT((element.*get)(), Optional(RcString("blurred")));
  EXPECT_THAT(element.getAttribute(name), Optional(RcString("blurred")));

  (element.*set)("");
  EXPECT_THAT((element.*get)(), Eq(std::nullopt));
  EXPECT_THAT(element.getAttribute(name), Optional(RcString("")));

  (element.*set)("SourceGraphic");
  EXPECT_THAT((element.*get)(), Optional(RcString("SourceGraphic")));
  (element.*set)(std::nullopt);
  EXPECT_THAT((element.*get)(), Eq(std::nullopt));
  EXPECT_THAT(element.getAttribute(name), Eq(std::nullopt));
}

template <typename ElementT>
void ExpectIn1Reflects() {
  ExpectInputReflects<ElementT>("in", &ElementT::in1, &ElementT::setIn1);
}

template <typename ElementT>
void ExpectIn2Reflects() {
  ExpectInputReflects<ElementT>("in2", &ElementT::in2, &ElementT::setIn2);
}

TEST(SVGFilterPrimitiveWrapperTests, In1ReflectsTheInAttribute) {
  ExpectIn1Reflects<SVGFEColorMatrixElement>();
  ExpectIn1Reflects<SVGFEComponentTransferElement>();
  ExpectIn1Reflects<SVGFEConvolveMatrixElement>();
  ExpectIn1Reflects<SVGFEDiffuseLightingElement>();
  ExpectIn1Reflects<SVGFEDropShadowElement>();
  ExpectIn1Reflects<SVGFEGaussianBlurElement>();
  ExpectIn1Reflects<SVGFEMergeNodeElement>();
  ExpectIn1Reflects<SVGFEMorphologyElement>();
  ExpectIn1Reflects<SVGFEOffsetElement>();
  ExpectIn1Reflects<SVGFESpecularLightingElement>();
  ExpectIn1Reflects<SVGFETileElement>();
  ExpectIn1Reflects<SVGFEBlendElement>();
  ExpectIn1Reflects<SVGFECompositeElement>();
  ExpectIn1Reflects<SVGFEDisplacementMapElement>();
}

TEST(SVGFilterPrimitiveWrapperTests, In2ReflectsTheIn2Attribute) {
  ExpectIn2Reflects<SVGFEBlendElement>();
  ExpectIn2Reflects<SVGFECompositeElement>();
  ExpectIn2Reflects<SVGFEDisplacementMapElement>();
}

/// The typed setters change the DOM without editing the source text, and later attribute edits of
/// the same element, which do edit it, keep the typed values.
TEST(SVGFilterPrimitiveWrapperTests, TypedValuesSurviveLaterAttributeEdits) {
  SVGDocument document = DocumentWith<SVGFECompositeElement>("in='a'");
  SVGFECompositeElement composite = ElementP<SVGFECompositeElement>(document);
  const std::string source(document.source());
  composite.setIn1("b");
  composite.setIn2("c");
  composite.setCompositeOperator(CompositeOperator::Arithmetic);
  composite.setK1(0.5);
  EXPECT_THAT(document.source(), Eq(source));

  composite.setAttribute("result", "out");
  EXPECT_THAT(document.source(), testing::HasSubstr("result=\"out\""));
  EXPECT_THAT(composite.in1(), Optional(RcString("b")));
  EXPECT_THAT(composite.in2(), Optional(RcString("c")));
  EXPECT_THAT(composite.compositeOperator(), Eq(CompositeOperator::Arithmetic));
  EXPECT_THAT(composite.k1(), Eq(0.5));

  composite.setAttribute("in", "d");
  EXPECT_THAT(composite.in1(), Optional(RcString("d")));
  composite.removeAttribute("in");
  EXPECT_THAT(composite.in1(), Eq(std::nullopt));
}

/// After a typed setter added or removed `in` on the DOM only, attribute edits bring the DOM and
/// the source text back in step.
TEST(SVGFilterPrimitiveWrapperTests, AttributeEditsAfterTypedSettersUpdateTheSource) {
  SVGDocument added = DocumentWith<SVGFEOffsetElement>("");
  SVGFEOffsetElement offset = ElementP<SVGFEOffsetElement>(added);
  offset.setIn1("a");
  offset.setAttribute("in", "b");
  EXPECT_THAT(offset.in1(), Optional(RcString("b")));
  EXPECT_THAT(added.source(), testing::HasSubstr("in=\"b\""));

  SVGDocument removed = DocumentWith<SVGFEOffsetElement>("in='authored'");
  SVGFEOffsetElement authored = ElementP<SVGFEOffsetElement>(removed);
  authored.setIn1(std::nullopt);
  authored.removeAttribute("in");
  EXPECT_THAT(authored.in1(), Eq(std::nullopt));
  EXPECT_THAT(authored.getAttribute("in"), Eq(std::nullopt));
  EXPECT_THAT(removed.source(), testing::Not(testing::HasSubstr("authored")));
}

TEST(SVGFilterPrimitiveWrapperTests, TypedSettersUpdateAttributeSelectors) {
  SVGDocument document = DocumentWith<SVGFEBlendElement>("mode='multiply'");
  SVGFEBlendElement blend = ElementP<SVGFEBlendElement>(document);
  blend.setMode(MixBlendMode::Screen);
  EXPECT_THAT(document.querySelector("[mode=screen]"), Optional(Eq(blend)));
  EXPECT_THAT(document.querySelector("[mode=multiply]"), Eq(std::nullopt));
}

TEST(SVGFilterPrimitiveWrapperTests, FeBlendModeReflectsTheAttribute) {
  const std::pair<MixBlendMode, std::string_view> kModes[] = {
      {MixBlendMode::Normal, "normal"},
      {MixBlendMode::Multiply, "multiply"},
      {MixBlendMode::Screen, "screen"},
      {MixBlendMode::Overlay, "overlay"},
      {MixBlendMode::Darken, "darken"},
      {MixBlendMode::Lighten, "lighten"},
      {MixBlendMode::ColorDodge, "color-dodge"},
      {MixBlendMode::ColorBurn, "color-burn"},
      {MixBlendMode::HardLight, "hard-light"},
      {MixBlendMode::SoftLight, "soft-light"},
      {MixBlendMode::Difference, "difference"},
      {MixBlendMode::Exclusion, "exclusion"},
      {MixBlendMode::Hue, "hue"},
      {MixBlendMode::Saturation, "saturation"},
      {MixBlendMode::Color, "color"},
      {MixBlendMode::Luminosity, "luminosity"},
  };
  for (const auto& [mode, keyword] : kModes) {
    SCOPED_TRACE(keyword);
    SVGDocument parsed = DocumentWith<SVGFEBlendElement>("mode='" + std::string(keyword) + "'");
    EXPECT_THAT(ElementP<SVGFEBlendElement>(parsed).mode(), Eq(mode));

    SVGDocument document = DocumentWith<SVGFEBlendElement>("mode='bogus'");
    SVGFEBlendElement blend = ElementP<SVGFEBlendElement>(document);
    blend.setMode(mode);
    EXPECT_THAT(blend.mode(), Eq(mode));
    EXPECT_THAT(blend.getAttribute("mode"), Optional(RcString(keyword)));
  }
}

TEST(SVGFilterPrimitiveWrapperTests, FeCompositeOperatorReflectsTheAttribute) {
  const std::pair<CompositeOperator, std::string_view> kOperators[] = {
      {CompositeOperator::Over, "over"},
      {CompositeOperator::In, "in"},
      {CompositeOperator::Out, "out"},
      {CompositeOperator::Atop, "atop"},
      {CompositeOperator::Xor, "xor"},
      {CompositeOperator::Lighter, "lighter"},
      {CompositeOperator::Arithmetic, "arithmetic"},
  };
  for (const auto& [op, keyword] : kOperators) {
    SCOPED_TRACE(keyword);
    SVGDocument parsed =
        DocumentWith<SVGFECompositeElement>("operator='" + std::string(keyword) + "'");
    EXPECT_THAT(ElementP<SVGFECompositeElement>(parsed).compositeOperator(), Eq(op));

    SVGDocument document = DocumentWith<SVGFECompositeElement>("operator='bogus'");
    SVGFECompositeElement composite = ElementP<SVGFECompositeElement>(document);
    composite.setCompositeOperator(op);
    EXPECT_THAT(composite.compositeOperator(), Eq(op));
    EXPECT_THAT(composite.getAttribute("operator"), Optional(RcString(keyword)));
  }
}

/// A missing or invalid keyword or number reads as the initial value, and an invalid one stays in
/// the content attribute.
TEST(SVGFilterPrimitiveWrapperTests, MissingAndInvalidValuesReadAsInitial) {
  for (const std::string_view attributes : {"", "mode='SCREEN'"}) {
    SCOPED_TRACE(attributes);
    SVGDocument document = DocumentWith<SVGFEBlendElement>(attributes);
    EXPECT_THAT(ElementP<SVGFEBlendElement>(document).mode(), Eq(MixBlendMode::Normal));
  }
  for (const std::string_view attributes : {"", "operator='plus' k1='1px' k2='x' k3='' k4='50%'"}) {
    SCOPED_TRACE(attributes);
    SVGDocument document = DocumentWith<SVGFECompositeElement>(attributes);
    SVGFECompositeElement composite = ElementP<SVGFECompositeElement>(document);
    EXPECT_THAT(composite.compositeOperator(), Eq(CompositeOperator::Over));
    EXPECT_THAT((std::array{composite.k1(), composite.k2(), composite.k3(), composite.k4()}),
                testing::Each(Eq(0.0)));
  }

  SVGDocument document = DocumentWith<SVGFEBlendElement>("mode='screen'");
  SVGFEBlendElement blend = ElementP<SVGFEBlendElement>(document);
  ASSERT_THAT(blend.mode(), Eq(MixBlendMode::Screen));
  blend.setAttribute("mode", "bogus");
  EXPECT_THAT(blend.mode(), Eq(MixBlendMode::Normal));
  EXPECT_THAT(blend.getAttribute("mode"), Optional(RcString("bogus")));
}

TEST(SVGFilterPrimitiveWrapperTests, FeCompositeCoefficientsReflectTheAttributes) {
  SVGDocument document = DocumentWith<SVGFECompositeElement>("k1='.5' k2='-2' k3='1e1' k4='3'");
  SVGFECompositeElement composite = ElementP<SVGFECompositeElement>(document);
  const auto coefficients = [&] {
    return std::array{composite.k1(), composite.k2(), composite.k3(), composite.k4()};
  };
  EXPECT_THAT(coefficients(), testing::ElementsAre(0.5, -2.0, 10.0, 3.0));

  composite.setK1(-0.25);
  composite.setK2(1.0 / 3.0);
  composite.setK3(1e-7);
  composite.setK4(1e21);
  EXPECT_THAT(coefficients(), testing::ElementsAre(-0.25, 1.0 / 3.0, 1e-7, 1e21));
  EXPECT_THAT(composite.getAttribute("k1"), Optional(RcString("-0.25")));
  EXPECT_THAT(composite.getAttribute("k2"), Optional(RcString("0.3333333333333333")));

  composite.setK1(std::numeric_limits<double>::quiet_NaN());
  composite.setK2(std::numeric_limits<double>::infinity());
  EXPECT_THAT(coefficients(), testing::ElementsAre(-0.25, 1.0 / 3.0, 1e-7, 1e21));
  EXPECT_THAT(composite.getAttribute("k1"), Optional(RcString("-0.25")));
}

}  // namespace
}  // namespace donner::svg
