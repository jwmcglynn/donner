#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <limits>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/SVGComponentTransferFunctionElement.h"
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

using testing::ElementsAre;
using testing::Eq;
using testing::IsEmpty;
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

/// The typed setters update the DOM and the source text, and later attribute edits keep them.
TEST(SVGFilterPrimitiveWrapperTests, TypedValuesSurviveLaterAttributeEdits) {
  SVGDocument document = DocumentWith<SVGFECompositeElement>("in='a'");
  SVGFECompositeElement composite = ElementP<SVGFECompositeElement>(document);
  composite.setIn1("b");
  composite.setIn2("c");
  composite.setCompositeOperator(CompositeOperator::Arithmetic);
  composite.setK1(0.5);
  EXPECT_THAT(document.source(), testing::HasSubstr("in='b'"));
  EXPECT_THAT(document.source(), testing::HasSubstr("in2=\"c\""));
  EXPECT_THAT(document.source(), testing::HasSubstr("operator=\"arithmetic\""));
  EXPECT_THAT(document.source(), testing::HasSubstr("k1=\"0.5\""));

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
  for (const std::string_view attributes : {"", "mode='SCREEN'", "mode='scr/**/een'"}) {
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
  composite.setAttribute("k4", "/**/ 4 /* a */");
  EXPECT_THAT(composite.k4(), Eq(4.0));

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

/// \p keyword with its first letter written as a CSS escape.
std::string WithEscape(std::string_view keyword) {
  std::ostringstream result;
  result << '\\' << std::hex << static_cast<int>(keyword.front()) << ' ' << keyword.substr(1);
  return result.str();
}

/// Checks a keyword accessor of \p ElementT against \p keywords: each keyword parses, each value
/// writes its keyword, comments and escapes are read by the CSS syntax rules, and a missing or
/// invalid attribute reads as \p initial.
template <typename ElementT, typename Enum, typename Base, std::size_t N>
void ExpectKeywordsReflect(std::string_view attribute, Enum (Base::*get)() const,
                           void (Base::*set)(Enum), Enum initial,
                           const std::pair<Enum, std::string_view> (&keywords)[N]) {
  SCOPED_TRACE(std::string(ElementT::Tag) + " " + std::string(attribute));
  const auto documentWith = [&](std::string_view value) {
    return DocumentWith<ElementT>(std::string(attribute) + "='" + std::string(value) + "'");
  };
  SVGDocument missing = DocumentWith<ElementT>("");
  EXPECT_THAT((ElementP<ElementT>(missing).*get)(), Eq(initial));

  for (const auto& [value, keyword] : keywords) {
    SCOPED_TRACE(keyword);
    SVGDocument parsed = documentWith(keyword);
    EXPECT_THAT((ElementP<ElementT>(parsed).*get)(), Eq(value));
    SVGDocument commented = documentWith("/**/ " + std::string(keyword) + "/* a */");
    EXPECT_THAT((ElementP<ElementT>(commented).*get)(), Eq(value));
    SVGDocument escaped = documentWith(WithEscape(keyword));
    EXPECT_THAT((ElementP<ElementT>(escaped).*get)(), Eq(value));

    SVGDocument document = documentWith("bogus");
    ElementT element = ElementP<ElementT>(document);
    EXPECT_THAT((element.*get)(), Eq(initial));
    (element.*set)(value);
    EXPECT_THAT((element.*get)(), Eq(value));
    EXPECT_THAT(element.getAttribute(xml::XMLQualifiedNameRef(attribute)),
                Optional(RcString(keyword)));
  }
}

/// Checks a number accessor of \p ElementT: it parses, also between comments, it writes the
/// attribute, a missing or invalid attribute reads as \p initial, and a value that is not finite is
/// ignored.
template <typename ElementT, typename Base>
void ExpectNumberReflects(std::string_view attribute, double (Base::*get)() const,
                          void (Base::*set)(double), double initial) {
  SCOPED_TRACE(std::string(ElementT::Tag) + " " + std::string(attribute));
  const xml::XMLQualifiedNameRef name(attribute);
  for (const std::string_view value : {"", "='1px'", "=''", "='1/**/2'", "='\\31'"}) {
    SCOPED_TRACE(value);
    SVGDocument document =
        DocumentWith<ElementT>(value.empty() ? "" : std::string(attribute) + std::string(value));
    EXPECT_THAT((ElementP<ElementT>(document).*get)(), Eq(initial));
  }

  SVGDocument commented = DocumentWith<ElementT>(std::string(attribute) + "='/**/ 7 /* a */'");
  EXPECT_THAT((ElementP<ElementT>(commented).*get)(), Eq(7.0));

  SVGDocument document = DocumentWith<ElementT>(std::string(attribute) + "='-.5e1'");
  ElementT element = ElementP<ElementT>(document);
  EXPECT_THAT((element.*get)(), Eq(-5.0));
  (element.*set)(1.0 / 3.0);
  EXPECT_THAT((element.*get)(), Eq(1.0 / 3.0));
  EXPECT_THAT(element.getAttribute(name), Optional(RcString("0.3333333333333333")));
  (element.*set)(std::numeric_limits<double>::quiet_NaN());
  (element.*set)(-std::numeric_limits<double>::infinity());
  EXPECT_THAT(element.getAttribute(name), Optional(RcString("0.3333333333333333")));
}

TEST(SVGFilterPrimitiveWrapperTests, FeColorMatrixTypeReflectsTheAttribute) {
  ExpectKeywordsReflect<SVGFEColorMatrixElement>(
      "type", &SVGFEColorMatrixElement::matrixType, &SVGFEColorMatrixElement::setMatrixType,
      ColorMatrixType::Matrix,
      {{ColorMatrixType::Matrix, "matrix"},
       {ColorMatrixType::Saturate, "saturate"},
       {ColorMatrixType::HueRotate, "hueRotate"},
       {ColorMatrixType::LuminanceToAlpha, "luminanceToAlpha"}});
}

TEST(SVGFilterPrimitiveWrapperTests, FeColorMatrixValuesReflectTheAttribute) {
  const auto valuesOf = [](std::string_view attributes) {
    SVGDocument document = DocumentWith<SVGFEColorMatrixElement>(attributes);
    return ElementP<SVGFEColorMatrixElement>(document).values();
  };
  EXPECT_THAT(valuesOf(""), HoldsValue(IsEmpty()));
  EXPECT_THAT(valuesOf("values=''"), HoldsValue(IsEmpty()));
  EXPECT_THAT(valuesOf("values=' 1,.5\t-2e1 '"), HoldsValue(ElementsAre(1.0, 0.5, -20.0)));
  EXPECT_THAT(valuesOf("values='1 2 x 3'"), HoldsValue(IsEmpty()));
  EXPECT_THAT(valuesOf("values='/**/1/* 5 */2,/**/3/* open'"),
              HoldsValue(ElementsAre(1.0, 2.0, 3.0)));

  SVGDocument document = DocumentWith<SVGFEColorMatrixElement>("type='saturate' values='.5'");
  SVGFEColorMatrixElement matrix = ElementP<SVGFEColorMatrixElement>(document);
  EXPECT_THAT(matrix.setValues({1.0, -0.25, 1.0 / 3.0}), Succeeds());
  EXPECT_THAT(matrix.values(), HoldsValue(ElementsAre(1.0, -0.25, 1.0 / 3.0)));
  EXPECT_THAT(matrix.getAttribute("values"), Optional(RcString("1 -0.25 0.3333333333333333")));
  EXPECT_THAT(matrix.setValues({1.0, std::numeric_limits<double>::infinity()}),
              IsDomError(DomErrorType::TypeError));
  EXPECT_THAT(matrix.values(), HoldsValue(ElementsAre(1.0, -0.25, 1.0 / 3.0)));
  EXPECT_THAT(matrix.setValues({}), Succeeds());
  EXPECT_THAT(matrix.values(), HoldsValue(IsEmpty()));
  EXPECT_THAT(matrix.getAttribute("values"), Optional(RcString("")));
}

TEST(SVGFilterPrimitiveWrapperTests, FeDropShadowOffsetsReflectTheAttributes) {
  ExpectNumberReflects<SVGFEDropShadowElement>("dx", &SVGFEDropShadowElement::dx,
                                               &SVGFEDropShadowElement::setDx, 2.0);
  ExpectNumberReflects<SVGFEDropShadowElement>("dy", &SVGFEDropShadowElement::dy,
                                               &SVGFEDropShadowElement::setDy, 2.0);
}

TEST(SVGFilterPrimitiveWrapperTests, FeDropShadowStdDeviationReflectsTheAttribute) {
  const auto stdDeviation = [](const SVGFEDropShadowElement& shadow) {
    return std::array{shadow.stdDeviationX(), shadow.stdDeviationY()};
  };
  const auto stdDeviationOf = [&](std::string_view attributes) {
    SVGDocument document = DocumentWith<SVGFEDropShadowElement>(attributes);
    return stdDeviation(ElementP<SVGFEDropShadowElement>(document));
  };
  EXPECT_THAT(stdDeviationOf(""), ElementsAre(2.0, 2.0));
  EXPECT_THAT(stdDeviationOf("stdDeviation='x'"), ElementsAre(2.0, 2.0));
  EXPECT_THAT(stdDeviationOf("stdDeviation='3'"), ElementsAre(3.0, 3.0));
  EXPECT_THAT(stdDeviationOf("stdDeviation='3, 4'"), ElementsAre(3.0, 4.0));
  EXPECT_THAT(stdDeviationOf("stdDeviation='/**/3/**/4/**/'"), ElementsAre(3.0, 4.0));
  EXPECT_THAT(stdDeviationOf("stdDeviation='3&#9;4'"), ElementsAre(3.0, 4.0));

  SVGDocument document = DocumentWith<SVGFEDropShadowElement>("");
  SVGFEDropShadowElement shadow = ElementP<SVGFEDropShadowElement>(document);
  shadow.setStdDeviation(0.5, 1.5);
  EXPECT_THAT(stdDeviation(shadow), ElementsAre(0.5, 1.5));
  EXPECT_THAT(shadow.getAttribute("stdDeviation"), Optional(RcString("0.5 1.5")));
  shadow.setStdDeviation(3.0, 3.0);
  EXPECT_THAT(stdDeviation(shadow), ElementsAre(3.0, 3.0));
  EXPECT_THAT(shadow.getAttribute("stdDeviation"), Optional(RcString("3")));
  shadow.setStdDeviation(1.0, std::numeric_limits<double>::quiet_NaN());
  EXPECT_THAT(stdDeviation(shadow), ElementsAre(3.0, 3.0));
}

TEST(SVGFilterPrimitiveWrapperTests, FeGaussianBlurEdgeModeReflectsTheAttribute) {
  ExpectKeywordsReflect<SVGFEGaussianBlurElement>("edgeMode", &SVGFEGaussianBlurElement::edgeMode,
                                                  &SVGFEGaussianBlurElement::setEdgeMode,
                                                  FilterEdgeMode::None,
                                                  {{FilterEdgeMode::None, "none"},
                                                   {FilterEdgeMode::Duplicate, "duplicate"},
                                                   {FilterEdgeMode::Wrap, "wrap"}});
}

/// Checks every member of \ref SVGComponentTransferFunctionElement on \p ElementT.
template <typename ElementT>
void ExpectTransferFunctionReflects() {
  SCOPED_TRACE(ElementT::Tag);
  using Base = SVGComponentTransferFunctionElement;
  ExpectKeywordsReflect<ElementT>("type", &Base::functionType, &Base::setFunctionType,
                                  TransferFunctionType::Identity,
                                  {{TransferFunctionType::Identity, "identity"},
                                   {TransferFunctionType::Table, "table"},
                                   {TransferFunctionType::Discrete, "discrete"},
                                   {TransferFunctionType::Linear, "linear"},
                                   {TransferFunctionType::Gamma, "gamma"}});
  ExpectNumberReflects<ElementT>("slope", &Base::slope, &Base::setSlope, 1.0);
  ExpectNumberReflects<ElementT>("intercept", &Base::intercept, &Base::setIntercept, 0.0);
  ExpectNumberReflects<ElementT>("amplitude", &Base::amplitude, &Base::setAmplitude, 1.0);
  ExpectNumberReflects<ElementT>("exponent", &Base::exponent, &Base::setExponent, 1.0);
  ExpectNumberReflects<ElementT>("offset", &Base::offset, &Base::setOffset, 0.0);

  SVGDocument document = DocumentWith<ElementT>("tableValues='0, .5 1'");
  SVGElement element = *document.querySelector("#p");
  ASSERT_THAT(element.tryCast<Base>(), testing::Ne(std::nullopt));
  Base function = element.cast<Base>();
  EXPECT_THAT(function.tableValues(), HoldsValue(ElementsAre(0.0, 0.5, 1.0)));
  EXPECT_THAT(function.setTableValues({1.0, 0.25}), Succeeds());
  EXPECT_THAT(function.tableValues(), HoldsValue(ElementsAre(1.0, 0.25)));
  EXPECT_THAT(function.getAttribute("tableValues"), Optional(RcString("1 0.25")));
  EXPECT_THAT(function.setTableValues({std::numeric_limits<double>::infinity()}),
              IsDomError(DomErrorType::TypeError));
  EXPECT_THAT(function.tableValues(), HoldsValue(ElementsAre(1.0, 0.25)));
  function.setAttribute("tableValues", "/**/0/**/1/**/");
  EXPECT_THAT(function.tableValues(), HoldsValue(ElementsAre(0.0, 1.0)));
  function.setAttribute("tableValues", "0 1 x");
  EXPECT_THAT(function.tableValues(), HoldsValue(IsEmpty()));
}

TEST(SVGFilterPrimitiveWrapperTests, TransferFunctionsReflectTheAttributes) {
  ExpectTransferFunctionReflects<SVGFEFuncRElement>();
  ExpectTransferFunctionReflects<SVGFEFuncGElement>();
  ExpectTransferFunctionReflects<SVGFEFuncBElement>();
  ExpectTransferFunctionReflects<SVGFEFuncAElement>();
}

/// Checks an accessor of \p ElementT for a number or integer whose attribute can be missing: it
/// parses, it writes the attribute, and \c std::nullopt removes the attribute.
template <typename ElementT, typename Value>
void ExpectOptionalNumberReflects(std::string_view attribute,
                                  std::optional<Value> (ElementT::*get)() const,
                                  void (ElementT::*set)(std::optional<Value>)) {
  SCOPED_TRACE(attribute);
  const xml::XMLQualifiedNameRef name(attribute);
  SVGDocument missing = DocumentWith<ElementT>("");
  EXPECT_THAT((ElementP<ElementT>(missing).*get)(), Eq(std::nullopt));

  SVGDocument document = DocumentWith<ElementT>(std::string(attribute) + "='/**/ 2/* a */'");
  ElementT element = ElementP<ElementT>(document);
  EXPECT_THAT((element.*get)(), Optional(Value(2)));
  (element.*set)(Value(-1));
  EXPECT_THAT((element.*get)(), Optional(Value(-1)));
  EXPECT_THAT(element.getAttribute(name), Optional(RcString("-1")));
  (element.*set)(std::nullopt);
  EXPECT_THAT((element.*get)(), Eq(std::nullopt));
  EXPECT_THAT(element.hasAttribute(name), Eq(false));
  element.setAttribute(name, "x");
  EXPECT_THAT((element.*get)(), Eq(std::nullopt));
}

TEST(SVGFilterPrimitiveWrapperTests, FeConvolveMatrixOrderReflectsTheAttribute) {
  const auto order = [](const SVGFEConvolveMatrixElement& matrix) {
    return std::array{matrix.orderX(), matrix.orderY()};
  };
  const auto orderOf = [&](std::string_view attributes) {
    SVGDocument document = DocumentWith<SVGFEConvolveMatrixElement>(attributes);
    return order(ElementP<SVGFEConvolveMatrixElement>(document));
  };
  EXPECT_THAT(orderOf(""), ElementsAre(3, 3));
  EXPECT_THAT(orderOf("order='x'"), ElementsAre(3, 3));
  EXPECT_THAT(orderOf("order='0 2'"), ElementsAre(3, 3));
  EXPECT_THAT(orderOf("order='65'"), ElementsAre(3, 3));
  EXPECT_THAT(orderOf("order='2'"), ElementsAre(2, 2));
  EXPECT_THAT(orderOf("order='2,4'"), ElementsAre(2, 4));
  EXPECT_THAT(orderOf("order='/**/2/**/4'"), ElementsAre(2, 4));
  EXPECT_THAT(orderOf("order='2&#9;4'"), ElementsAre(2, 4));
  EXPECT_THAT(orderOf("order='2 0'"), ElementsAre(3, 3));

  SVGDocument document = DocumentWith<SVGFEConvolveMatrixElement>("order='65'");
  SVGFEConvolveMatrixElement matrix = ElementP<SVGFEConvolveMatrixElement>(document);
  matrix.setOrder(1, 5);
  EXPECT_THAT(order(matrix), ElementsAre(1, 5));
  EXPECT_THAT(matrix.getAttribute("order"), Optional(RcString("1 5")));
  matrix.setOrder(4, 4);
  EXPECT_THAT(order(matrix), ElementsAre(4, 4));
  EXPECT_THAT(matrix.getAttribute("order"), Optional(RcString("4")));
}

TEST(SVGFilterPrimitiveWrapperTests, FeConvolveMatrixKernelReflectsTheAttribute) {
  SVGDocument document = DocumentWith<SVGFEConvolveMatrixElement>("");
  SVGFEConvolveMatrixElement matrix = ElementP<SVGFEConvolveMatrixElement>(document);
  EXPECT_THAT(matrix.kernelMatrix(), HoldsValue(IsEmpty()));
  matrix.setAttribute("kernelMatrix", " 1 -2,\n.5 x 4");
  EXPECT_THAT(matrix.kernelMatrix(), HoldsValue(IsEmpty()));
  matrix.setAttribute("kernelMatrix", "/* 9 */1/**/2/**/");
  EXPECT_THAT(matrix.kernelMatrix(), HoldsValue(ElementsAre(1.0, 2.0)));
  EXPECT_THAT(matrix.setKernelMatrix({0.0, 1.5}), Succeeds());
  EXPECT_THAT(matrix.kernelMatrix(), HoldsValue(ElementsAre(0.0, 1.5)));
  EXPECT_THAT(matrix.getAttribute("kernelMatrix"), Optional(RcString("0 1.5")));
  EXPECT_THAT(matrix.setKernelMatrix({std::numeric_limits<double>::quiet_NaN()}),
              IsDomError(DomErrorType::TypeError));
  EXPECT_THAT(matrix.kernelMatrix(), HoldsValue(ElementsAre(0.0, 1.5)));
}

TEST(SVGFilterPrimitiveWrapperTests, FeConvolveMatrixOptionalNumbersReflectTheAttributes) {
  using Matrix = SVGFEConvolveMatrixElement;
  ExpectOptionalNumberReflects("divisor", &Matrix::divisor, &Matrix::setDivisor);
  ExpectOptionalNumberReflects("targetX", &Matrix::targetX, &Matrix::setTargetX);
  ExpectOptionalNumberReflects("targetY", &Matrix::targetY, &Matrix::setTargetY);
}

TEST(SVGFilterPrimitiveWrapperTests, FeConvolveMatrixBiasReflectsTheAttribute) {
  SVGDocument document = DocumentWith<SVGFEConvolveMatrixElement>("");
  SVGFEConvolveMatrixElement matrix = ElementP<SVGFEConvolveMatrixElement>(document);
  EXPECT_THAT(matrix.bias(), Eq(0.0));
  matrix.setBias(0.25);
  EXPECT_THAT(matrix.bias(), Eq(0.25));
  EXPECT_THAT(matrix.getAttribute("bias"), Optional(RcString("0.25")));
  matrix.setBias(std::numeric_limits<double>::infinity());
  EXPECT_THAT(matrix.bias(), Eq(0.25));
  matrix.setAttribute("bias", "/**/ .5 /**/");
  EXPECT_THAT(matrix.bias(), Eq(0.5));
  matrix.setAttribute("bias", "x");
  EXPECT_THAT(matrix.bias(), Eq(0.0));
}

TEST(SVGFilterPrimitiveWrapperTests, FeConvolveMatrixKeywordsReflectTheAttributes) {
  using Matrix = SVGFEConvolveMatrixElement;
  ExpectKeywordsReflect<Matrix>("edgeMode", &Matrix::edgeMode, &Matrix::setEdgeMode,
                                FilterEdgeMode::Duplicate,
                                {{FilterEdgeMode::None, "none"},
                                 {FilterEdgeMode::Duplicate, "duplicate"},
                                 {FilterEdgeMode::Wrap, "wrap"}});
  ExpectKeywordsReflect<Matrix>("preserveAlpha", &Matrix::preserveAlpha, &Matrix::setPreserveAlpha,
                                false, {{false, "false"}, {true, "true"}});
}

/// Checks the `kernelUnitLength` accessors of \p ElementT.
template <typename ElementT>
void ExpectKernelUnitLengthReflects() {
  SCOPED_TRACE(ElementT::Tag);
  const auto lengthOf = [](std::string_view value) {
    SVGDocument document = DocumentWith<ElementT>("kernelUnitLength='" + std::string(value) + "'");
    const ElementT element = ElementP<ElementT>(document);
    return std::array{element.kernelUnitLengthX(), element.kernelUnitLengthY()};
  };
  EXPECT_THAT(lengthOf("2"), ElementsAre(Optional(2.0), Optional(2.0)));
  EXPECT_THAT(lengthOf(" 2, .5 "), ElementsAre(Optional(2.0), Optional(0.5)));
  EXPECT_THAT(lengthOf("2\t.5"), ElementsAre(Optional(2.0), Optional(0.5)));
  EXPECT_THAT(lengthOf("/**/2/**/.5/**/"), ElementsAre(Optional(2.0), Optional(0.5)));
  for (const std::string_view value : {"", "0", "2 0", "-1 2", "1 x", "1 2 3", "1 2 3 x"}) {
    SCOPED_TRACE(value);
    EXPECT_THAT(lengthOf(value), ElementsAre(std::nullopt, std::nullopt));
  }

  SVGDocument document = DocumentWith<ElementT>("");
  ElementT element = ElementP<ElementT>(document);
  EXPECT_THAT(element.kernelUnitLengthX(), Eq(std::nullopt));
  element.setKernelUnitLength(1.5, 2.5);
  EXPECT_THAT(element.kernelUnitLengthX(), Optional(1.5));
  EXPECT_THAT(element.kernelUnitLengthY(), Optional(2.5));
  EXPECT_THAT(element.getAttribute("kernelUnitLength"), Optional(RcString("1.5 2.5")));
  element.setKernelUnitLength(1.0, std::numeric_limits<double>::infinity());
  EXPECT_THAT(element.getAttribute("kernelUnitLength"), Optional(RcString("1.5 2.5")));
}

TEST(SVGFilterPrimitiveWrapperTests, KernelUnitLengthReflectsTheAttribute) {
  ExpectKernelUnitLengthReflects<SVGFEConvolveMatrixElement>();
  ExpectKernelUnitLengthReflects<SVGFEDiffuseLightingElement>();
  ExpectKernelUnitLengthReflects<SVGFESpecularLightingElement>();
}

/// Checks a lighting constant, for which a negative number is invalid.
template <typename ElementT>
void ExpectLightingConstantReflects(std::string_view attribute, double (ElementT::*get)() const,
                                    void (ElementT::*set)(double)) {
  SCOPED_TRACE(attribute);
  SVGDocument document = DocumentWith<ElementT>("");
  ElementT element = ElementP<ElementT>(document);
  EXPECT_THAT((element.*get)(), Eq(1.0));
  (element.*set)(2.5);
  EXPECT_THAT((element.*get)(), Eq(2.5));
  EXPECT_THAT(element.getAttribute(xml::XMLQualifiedNameRef(attribute)), Optional(RcString("2.5")));
  (element.*set)(-1.0);
  EXPECT_THAT((element.*get)(), Eq(0.0));
}

TEST(SVGFilterPrimitiveWrapperTests, LightingPrimitivesReflectTheAttributes) {
  using Diffuse = SVGFEDiffuseLightingElement;
  using Specular = SVGFESpecularLightingElement;
  ExpectNumberReflects<Diffuse>("surfaceScale", &Diffuse::surfaceScale, &Diffuse::setSurfaceScale,
                                1.0);
  ExpectLightingConstantReflects("diffuseConstant", &Diffuse::diffuseConstant,
                                 &Diffuse::setDiffuseConstant);
  ExpectNumberReflects<Specular>("surfaceScale", &Specular::surfaceScale,
                                 &Specular::setSurfaceScale, 1.0);
  ExpectLightingConstantReflects("specularConstant", &Specular::specularConstant,
                                 &Specular::setSpecularConstant);
  ExpectNumberReflects<Specular>("specularExponent", &Specular::specularExponent,
                                 &Specular::setSpecularExponent, 1.0);
}

TEST(SVGFilterPrimitiveWrapperTests, LightSourcesReflectTheAttributes) {
  using Distant = SVGFEDistantLightElement;
  using Point = SVGFEPointLightElement;
  using Spot = SVGFESpotLightElement;
  ExpectNumberReflects<Distant>("azimuth", &Distant::azimuth, &Distant::setAzimuth, 0.0);
  ExpectNumberReflects<Distant>("elevation", &Distant::elevation, &Distant::setElevation, 0.0);
  ExpectNumberReflects<Point>("x", &Point::x, &Point::setX, 0.0);
  ExpectNumberReflects<Point>("y", &Point::y, &Point::setY, 0.0);
  ExpectNumberReflects<Point>("z", &Point::z, &Point::setZ, 0.0);
  ExpectNumberReflects<Spot>("x", &Spot::x, &Spot::setX, 0.0);
  ExpectNumberReflects<Spot>("y", &Spot::y, &Spot::setY, 0.0);
  ExpectNumberReflects<Spot>("z", &Spot::z, &Spot::setZ, 0.0);
  ExpectNumberReflects<Spot>("pointsAtX", &Spot::pointsAtX, &Spot::setPointsAtX, 0.0);
  ExpectNumberReflects<Spot>("pointsAtY", &Spot::pointsAtY, &Spot::setPointsAtY, 0.0);
  ExpectNumberReflects<Spot>("pointsAtZ", &Spot::pointsAtZ, &Spot::setPointsAtZ, 0.0);
  ExpectNumberReflects<Spot>("specularExponent", &Spot::specularExponent,
                             &Spot::setSpecularExponent, 1.0);
  ExpectOptionalNumberReflects("limitingConeAngle", &Spot::limitingConeAngle,
                               &Spot::setLimitingConeAngle);
}

/// Checks an accessor of \p ElementT for one or two numbers in \p attribute.
template <typename ElementT>
void ExpectNumberPairReflects(std::string_view attribute, double (ElementT::*getX)() const,
                              double (ElementT::*getY)() const,
                              void (ElementT::*set)(double, double)) {
  SCOPED_TRACE(attribute);
  const xml::XMLQualifiedNameRef name(attribute);
  SVGDocument document = DocumentWith<ElementT>("");
  ElementT element = ElementP<ElementT>(document);
  const auto read = [&] { return std::array{(element.*getX)(), (element.*getY)()}; };
  EXPECT_THAT(read(), ElementsAre(0.0, 0.0));
  element.setAttribute(name, ".5");
  EXPECT_THAT(read(), ElementsAre(0.5, 0.5));
  element.setAttribute(name, "1, 2");
  EXPECT_THAT(read(), ElementsAre(1.0, 2.0));
  element.setAttribute(name, "5\t6");
  EXPECT_THAT(read(), ElementsAre(5.0, 6.0));
  element.setAttribute(name, "/**/3/**/4/* open");
  EXPECT_THAT(read(), ElementsAre(3.0, 4.0));
  element.setAttribute(name, "x");
  EXPECT_THAT(read(), ElementsAre(0.0, 0.0));
  (element.*set)(0.25, 3.0);
  EXPECT_THAT(read(), ElementsAre(0.25, 3.0));
  EXPECT_THAT(element.getAttribute(name), Optional(RcString("0.25 3")));
  (element.*set)(3.0, 3.0);
  EXPECT_THAT(element.getAttribute(name), Optional(RcString("3")));
  (element.*set)(std::numeric_limits<double>::quiet_NaN(), 1.0);
  EXPECT_THAT(read(), ElementsAre(3.0, 3.0));
}

TEST(SVGFilterPrimitiveWrapperTests, FeDisplacementMapReflectsTheAttributes) {
  using Map = SVGFEDisplacementMapElement;
  ExpectNumberReflects<Map>("scale", &Map::scale, &Map::setScale, 0.0);
  const std::pair<ChannelSelector, std::string_view> keywords[] = {{ChannelSelector::R, "R"},
                                                                   {ChannelSelector::G, "G"},
                                                                   {ChannelSelector::B, "B"},
                                                                   {ChannelSelector::A, "A"}};
  ExpectKeywordsReflect<Map>("xChannelSelector", &Map::xChannelSelector, &Map::setXChannelSelector,
                             ChannelSelector::A, keywords);
  ExpectKeywordsReflect<Map>("yChannelSelector", &Map::yChannelSelector, &Map::setYChannelSelector,
                             ChannelSelector::A, keywords);
}

TEST(SVGFilterPrimitiveWrapperTests, FeMorphologyReflectsTheAttributes) {
  using Morphology = SVGFEMorphologyElement;
  ExpectKeywordsReflect<Morphology>(
      "operator", &Morphology::morphologyOperator, &Morphology::setMorphologyOperator,
      MorphologyOperator::Erode,
      {{MorphologyOperator::Erode, "erode"}, {MorphologyOperator::Dilate, "dilate"}});
  ExpectNumberPairReflects("radius", &Morphology::radiusX, &Morphology::radiusY,
                           &Morphology::setRadius);

  SVGDocument document = DocumentWith<Morphology>("radius='1 2 3'");
  EXPECT_THAT(ElementP<Morphology>(document).radiusX(), Eq(0.0));
}

TEST(SVGFilterPrimitiveWrapperTests, FeTurbulenceReflectsTheAttributes) {
  using Turbulence = SVGFETurbulenceElement;
  ExpectNumberPairReflects("baseFrequency", &Turbulence::baseFrequencyX,
                           &Turbulence::baseFrequencyY, &Turbulence::setBaseFrequency);
  ExpectNumberReflects<Turbulence>("seed", &Turbulence::seed, &Turbulence::setSeed, 0.0);
  ExpectKeywordsReflect<Turbulence>(
      "type", &Turbulence::turbulenceType, &Turbulence::setTurbulenceType,
      TurbulenceType::Turbulence,
      {{TurbulenceType::FractalNoise, "fractalNoise"}, {TurbulenceType::Turbulence, "turbulence"}});
  ExpectKeywordsReflect<Turbulence>("stitchTiles", &Turbulence::stitchTiles,
                                    &Turbulence::setStitchTiles, false,
                                    {{true, "stitch"}, {false, "noStitch"}});

  SVGDocument document = DocumentWith<Turbulence>("");
  Turbulence turbulence = ElementP<Turbulence>(document);
  EXPECT_THAT(turbulence.numOctaves(), Eq(1));
  turbulence.setNumOctaves(4);
  EXPECT_THAT(turbulence.numOctaves(), Eq(4));
  EXPECT_THAT(turbulence.getAttribute("numOctaves"), Optional(RcString("4")));
  turbulence.setAttribute("numOctaves", "/**/3/**/");
  EXPECT_THAT(turbulence.numOctaves(), Eq(3));
  turbulence.setAttribute("numOctaves", "2x");
  EXPECT_THAT(turbulence.numOctaves(), Eq(1));
}

TEST(SVGFilterPrimitiveWrapperTests, FeImageHrefReflectsTheAttributes) {
  SVGDocument document = DocumentWith<SVGFEImageElement>("xlink:href='#old'");
  SVGFEImageElement image = ElementP<SVGFEImageElement>(document);
  EXPECT_THAT(image.href(), Eq("#old"));
  image.setHref("#new");
  EXPECT_THAT(image.href(), Eq("#new"));
  EXPECT_THAT(image.getAttribute("href"), Optional(RcString("#new")));
  image.setHref("");
  EXPECT_THAT(image.href(), Eq(""));
  image.removeAttribute("href");
  EXPECT_THAT(image.href(), Eq("#old"));
  image.removeAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
  EXPECT_THAT(image.href(), Eq(""));
}

TEST(SVGFilterPrimitiveWrapperTests, FeImagePreserveAspectRatioReflectsTheAttribute) {
  SVGDocument document = DocumentWith<SVGFEImageElement>("");
  SVGFEImageElement image = ElementP<SVGFEImageElement>(document);
  EXPECT_THAT(image.preserveAspectRatio(), Eq(PreserveAspectRatio::Default()));
  image.setAttribute("preserveAspectRatio", "xMinYMax slice");
  const PreserveAspectRatio sliced{PreserveAspectRatio::Align::XMinYMax,
                                   PreserveAspectRatio::MeetOrSlice::Slice};
  EXPECT_THAT(image.preserveAspectRatio(), Eq(sliced));
  image.setPreserveAspectRatio(PreserveAspectRatio::None());
  EXPECT_THAT(image.preserveAspectRatio(), Eq(PreserveAspectRatio::None()));
  EXPECT_THAT(image.getAttribute("preserveAspectRatio"), Optional(RcString("none meet")));
  image.setPreserveAspectRatio(sliced);
  EXPECT_THAT(image.getAttribute("preserveAspectRatio"), Optional(RcString("xMinYMax slice")));
  image.setAttribute("preserveAspectRatio", "/**/n\\6f ne/**/slice");
  EXPECT_THAT(image.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::None,
                                     PreserveAspectRatio::MeetOrSlice::Slice}));
  image.setAttribute("preserveAspectRatio", "bogus");
  EXPECT_THAT(image.preserveAspectRatio(), Eq(PreserveAspectRatio::Default()));
}

TEST(SVGFilterPrimitiveWrapperTests, OnlyTransferFunctionsCastToTheirBase) {
  SVGDocument document = DocumentWith<SVGFEComponentTransferElement>("");
  EXPECT_THAT(document.querySelector("#p")->tryCast<SVGComponentTransferFunctionElement>(),
              Eq(std::nullopt));
}

/// An attribute with a list of numbers and its accessors.
struct ListAttribute {
  std::string_view tag;   // Refers to a string literal.
  std::string_view name;  // Refers to a string literal.
  Expected<std::vector<double>, DomError> (*get)(const SVGElement& element);
  Expected<void, DomError> (*set)(const SVGElement& element, const std::vector<double>& values);
};

std::ostream& operator<<(std::ostream& os, const ListAttribute& attribute) {
  return os << attribute.name;
}

constexpr std::size_t kSmallPayloadLimit = 64 * 1024;

/// The longest value of \p name that fits \ref kSmallPayloadLimit: 64 bytes for each byte of the
/// name and the value, and 128 bytes for the attribute.
std::size_t LongestValue(std::string_view name) {
  return (kSmallPayloadLimit - 128) / 64 - name.size();
}

/// The longest value of \p name that the parser and setter accept on `#p` in \ref Parse, where
/// the root `xmlns` attribute and `#p`'s `id` attribute take part of \ref kSmallPayloadLimit.
std::size_t LongestParsedValue(std::string_view name) {
  constexpr std::size_t kRootBytes =
      64 * std::string_view("xmlnshttp://www.w3.org/2000/svg").size() + 128;
  constexpr std::size_t kIdBytes = 64 * std::string_view("idp").size() + 128;
  return (kSmallPayloadLimit - kRootBytes - kIdBytes - 128) / 64 - name.size();
}

/// A list of ones with a text of \p size bytes.
std::string OnesText(std::size_t size) {
  std::string text;
  while (text.size() < size) {
    text += text.size() % 2 == 0 ? '1' : ' ';
  }
  return text;
}

class FilterListAttributeLimitTest : public testing::TestWithParam<ListAttribute> {
protected:
  /// A document with the element as `#p`, whose limit is \ref kSmallPayloadLimit.
  static SVGDocument Parse(std::string_view value) {
    parser::SVGParser::Options options;
    options.maximumParsedPayloadSize = kSmallPayloadLimit;
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    auto result = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg'><" + std::string(GetParam().tag) + " id='p' " +
            std::string(GetParam().name) + "='" + std::string(value) + "'/></svg>",
        disabled, options);
    EXPECT_THAT(result, NoParseError());
    return std::move(result).result();
  }
};

INSTANTIATE_TEST_SUITE_P(
    Attributes, FilterListAttributeLimitTest,
    testing::Values(
        ListAttribute{
            "feColorMatrix", "values",
            [](const SVGElement& e) { return e.cast<SVGFEColorMatrixElement>().values(); },
            [](const SVGElement& e, const std::vector<double>& values) {
              return e.cast<SVGFEColorMatrixElement>().setValues(values);
            }},
        ListAttribute{
            "feConvolveMatrix", "kernelMatrix",
            [](const SVGElement& e) { return e.cast<SVGFEConvolveMatrixElement>().kernelMatrix(); },
            [](const SVGElement& e, const std::vector<double>& values) {
              return e.cast<SVGFEConvolveMatrixElement>().setKernelMatrix(values);
            }},
        ListAttribute{"feFuncR", "tableValues",
                      [](const SVGElement& e) {
                        return e.cast<SVGComponentTransferFunctionElement>().tableValues();
                      },
                      [](const SVGElement& e, const std::vector<double>& values) {
                        return e.cast<SVGComponentTransferFunctionElement>().setTableValues(values);
                      }}),
    testing::PrintToStringParamName());

/// The parser refuses both values, since the other attributes take a part of the limit. The getter
/// only looks at the size of its own value.
TEST_P(FilterListAttributeLimitTest, GetterRefusesAValueOverTheLimit) {
  const std::size_t longest = LongestValue(GetParam().name);

  // The parser refuses all attributes of the element, also the ID, so this looks for its tag.
  SVGDocument fits = Parse(OnesText(longest));
  const std::optional<SVGElement> longestElement = fits.querySelector(GetParam().tag);
  ASSERT_THAT(longestElement, testing::Ne(std::nullopt));
  EXPECT_THAT(GetParam().get(*longestElement),
              HoldsValue(testing::AllOf(testing::SizeIs((longest + 1) / 2), testing::Each(1.0))));

  const std::string tooLong = OnesText(longest + 1);
  SVGDocument exceeds = Parse(tooLong);
  const std::optional<SVGElement> element = exceeds.querySelector(GetParam().tag);
  ASSERT_THAT(element, testing::Ne(std::nullopt));
  EXPECT_THAT(GetParam().get(*element), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(element->getAttribute(GetParam().name), Optional(Eq(tooLong)));
}

TEST_P(FilterListAttributeLimitTest, SetterRefusesWhatTheGetterWouldRefuse) {
  const std::size_t parsedLongest = LongestParsedValue(GetParam().name);
  SVGDocument document = Parse("5");
  const SVGElement element = *document.querySelector("#p");

  // Ones take two bytes with the separator, and the last number fills the rest.
  std::vector<double> values(parsedLongest / 2, 1.0);
  values.back() = parsedLongest % 2 == 0 ? 12.0 : 123.0;
  const auto textSize = [&] { return element.getAttribute(GetParam().name)->size(); };
  EXPECT_THAT(GetParam().set(element, values), Succeeds());
  EXPECT_THAT(textSize(), Eq(parsedLongest));
  EXPECT_THAT(GetParam().get(element), HoldsValue(Eq(values)));

  std::vector<double> tooLong = values;
  tooLong.back() = tooLong.back() * 10;
  EXPECT_THAT(GetParam().set(element, tooLong), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(textSize(), Eq(parsedLongest));
  EXPECT_THAT(GetParam().get(element), HoldsValue(Eq(values)));

  // A detached element outside the source is bounded only by the single-attribute limit.
  const std::size_t detachedLongest = LongestValue(GetParam().name);
  std::vector<double> detachedValues(detachedLongest / 2, 1.0);
  detachedValues.back() = detachedLongest % 2 == 0 ? 12.0 : 123.0;
  std::vector<double> detachedTooLong = detachedValues;
  detachedTooLong.back() = detachedTooLong.back() * 10;
  Expected<SVGElement, DomError> detachedResult =
      SVGElement::CreateElement(document, GetParam().tag);
  ASSERT_TRUE(detachedResult.has_value());
  const SVGElement detached = std::move(*detachedResult);
  EXPECT_THAT(GetParam().set(detached, detachedValues), Succeeds());
  EXPECT_THAT(detached.getAttribute(GetParam().name)->size(), Eq(detachedLongest));
  EXPECT_THAT(GetParam().get(detached), HoldsValue(Eq(detachedValues)));
  EXPECT_THAT(GetParam().set(detached, detachedTooLong), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(detached.getAttribute(GetParam().name)->size(), Eq(detachedLongest));
}

}  // namespace
}  // namespace donner::svg
