#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/css/CSS.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGEllipseElement.h"
#include "donner/svg/components/shape/CircleComponent.h"
#include "donner/svg/components/shape/EllipseComponent.h"

namespace donner::svg::components {
namespace {

using testing::Eq;
using testing::Optional;

std::map<RcString, parser::UnparsedProperty> ParseUnparsedProperties(std::string_view style) {
  std::map<RcString, parser::UnparsedProperty> properties;

  for (const auto& declaration : css::CSS::ParseStyleAttribute(style)) {
    properties.emplace(declaration.name,
                       parser::UnparsedProperty{declaration, css::Specificity::StyleAttribute()});
  }

  return properties;
}

/// Whether any property of a shape has a value other than its default.
template <typename Properties>
bool HasSpecifiedProperty(Properties properties) {
  return std::apply([](const auto&... property) { return (property.isSpecified() || ...); },
                    properties.allProperties());
}

TEST(CircleComponent, ComputedCircleComponentAppliesUnparsedProperties) {
  ParseWarningSink warningSink;
  const auto unparsedProperties = ParseUnparsedProperties("cx: 15px; r: 12%");

  ComputedCircleComponent computed(CircleProperties(), unparsedProperties, warningSink);

  EXPECT_FALSE(warningSink.hasWarnings());
  EXPECT_THAT(computed.properties.cx.get(), Optional(Lengthd(15, Lengthd::Unit::Px)));
  EXPECT_THAT(computed.properties.r.get(), Optional(Lengthd(12, Lengthd::Unit::Percent)));
}

TEST(CircleComponent, CssLengthGrammarForAllCircleProperties) {
  const std::array<std::pair<std::string_view, Property<Lengthd> CircleProperties::*>, 3>
      properties{{
          {"cx", &CircleProperties::cx},
          {"cy", &CircleProperties::cy},
          {"r", &CircleProperties::r},
      }};
  for (const auto& [name, member] : properties) {
    SCOPED_TRACE(name);
    CircleProperties input;
    (input.*member).set(Lengthd(4, Lengthd::Unit::None), css::Specificity::FromABC(0, 0, 0));
    for (const std::string_view value : {"8", "0", "+0", "8px"}) {
      SCOPED_TRACE(value);
      ParseWarningSink warnings;
      const auto declarations =
          ParseUnparsedProperties(std::string(name) + ":" + std::string(value));
      const ComputedCircleComponent computed(input, declarations, warnings);
      if (value == "8") {
        EXPECT_THAT(warnings.warnings(),
                    testing::ElementsAre(ParseErrorIs("Invalid length or percentage")));
        EXPECT_THAT((computed.properties.*member).get(), Optional(Lengthd(4, Lengthd::Unit::None)));
      } else {
        EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
        const Lengthd expected =
            value == "8px" ? Lengthd(8, Lengthd::Unit::Px) : Lengthd(0, Lengthd::Unit::None);
        EXPECT_THAT((computed.properties.*member).get(), Optional(expected));
      }
    }
  }
}

TEST(CircleComponent, ComputedCircleComponentReportsInvalidUnparsedProperty) {
  ParseWarningSink warningSink;
  const auto unparsedProperties = ParseUnparsedProperties("cy: bogus; unknown: 10");

  ComputedCircleComponent computed(CircleProperties(), unparsedProperties, warningSink);

  ASSERT_TRUE(warningSink.hasWarnings());
  ASSERT_EQ(warningSink.warnings().size(), 1u);
  EXPECT_THAT(warningSink.warnings().front(), ParseErrorIs("Invalid length or percentage"));
  EXPECT_THAT(computed.properties.cy.get(), Optional(Lengthd(0, Lengthd::Unit::None)));
}

TEST(CircleComponent, ParseCirclePresentationAttributeParsesKnownAttribute) {
  SVGDocument document;
  SVGCircleElement circle = SVGCircleElement::Create(document);

  EXPECT_THAT(
      ParseCirclePresentationAttribute(circle.entityHandle(), "r",
                                       parser::PropertyParseFnParams::CreateForAttribute("8")),
      ParseResultIs(true));

  const CircleProperties& properties = circle.entityHandle().get<CircleComponent>().properties;
  EXPECT_THAT(properties.r.get(), Optional(Lengthd(8, Lengthd::Unit::None)));
}

TEST(CircleComponent, ParseCirclePresentationAttributeReturnsErrorForInvalidValue) {
  SVGDocument document;
  SVGCircleElement circle = SVGCircleElement::Create(document);

  EXPECT_THAT(
      ParseCirclePresentationAttribute(circle.entityHandle(), "cy",
                                       parser::PropertyParseFnParams::CreateForAttribute("bogus")),
      ParseErrorIs("Invalid length or percentage"));

  const CircleProperties& properties = circle.entityHandle().get<CircleComponent>().properties;
  EXPECT_THAT(properties.cy.get(), Optional(Lengthd(0, Lengthd::Unit::None)));
}

TEST(CircleComponent, ParseCirclePresentationAttributeReturnsFalseForUnknownAttribute) {
  SVGDocument document;
  SVGCircleElement circle = SVGCircleElement::Create(document);

  EXPECT_THAT(
      ParseCirclePresentationAttribute(circle.entityHandle(), "width",
                                       parser::PropertyParseFnParams::CreateForAttribute("10")),
      ParseResultIs(false));
  EXPECT_FALSE(HasSpecifiedProperty(circle.entityHandle().get<CircleComponent>().properties));
}

TEST(EllipseComponent, ComputedEllipseComponentAppliesUnparsedProperties) {
  ParseWarningSink warningSink;
  const auto unparsedProperties = ParseUnparsedProperties("cx: 15px; ry: auto");

  ComputedEllipseComponent computed(EllipseProperties(), unparsedProperties, warningSink);

  EXPECT_FALSE(warningSink.hasWarnings());
  EXPECT_THAT(computed.properties.cx.get(), Optional(Lengthd(15, Lengthd::Unit::Px)));
  EXPECT_TRUE(computed.properties.ry.isSpecified());
  EXPECT_THAT(computed.properties.ry.get(), Eq(std::nullopt));
}

TEST(EllipseComponent, CssLengthGrammarForAllEllipseProperties) {
  const std::array<std::pair<std::string_view, Property<Lengthd> EllipseProperties::*>, 4>
      properties{{
          {"cx", &EllipseProperties::cx},
          {"cy", &EllipseProperties::cy},
          {"rx", &EllipseProperties::rx},
          {"ry", &EllipseProperties::ry},
      }};
  for (const auto& [name, member] : properties) {
    SCOPED_TRACE(name);
    EllipseProperties input;
    (input.*member).set(Lengthd(4, Lengthd::Unit::None), css::Specificity::FromABC(0, 0, 0));
    for (const std::string_view value : {"8", "0", "+0", "8px"}) {
      SCOPED_TRACE(value);
      ParseWarningSink warnings;
      const auto declarations =
          ParseUnparsedProperties(std::string(name) + ":" + std::string(value));
      const ComputedEllipseComponent computed(input, declarations, warnings);
      if (value == "8") {
        EXPECT_THAT(warnings.warnings(),
                    testing::ElementsAre(ParseErrorIs("Invalid length or percentage")));
        EXPECT_THAT((computed.properties.*member).get(), Optional(Lengthd(4, Lengthd::Unit::None)));
      } else {
        EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
        const Lengthd expected =
            value == "8px" ? Lengthd(8, Lengthd::Unit::Px) : Lengthd(0, Lengthd::Unit::None);
        EXPECT_THAT((computed.properties.*member).get(), Optional(expected));
      }
    }
  }
}

TEST(EllipseComponent, ComputedEllipseComponentReportsInvalidUnparsedProperty) {
  ParseWarningSink warningSink;
  const auto unparsedProperties = ParseUnparsedProperties("rx: bogus; unknown: 10");

  ComputedEllipseComponent computed(EllipseProperties(), unparsedProperties, warningSink);

  ASSERT_TRUE(warningSink.hasWarnings());
  ASSERT_EQ(warningSink.warnings().size(), 1u);
  EXPECT_THAT(warningSink.warnings().front(), ParseErrorIs("Invalid length or percentage"));
  EXPECT_FALSE(computed.properties.rx.isSpecified());
}

TEST(EllipseComponent, ParseEllipsePresentationAttributeParsesKnownAttribute) {
  SVGDocument document;
  SVGEllipseElement ellipse = SVGEllipseElement::Create(document);

  EXPECT_THAT(
      ParseEllipsePresentationAttribute(ellipse.entityHandle(), "rx",
                                        parser::PropertyParseFnParams::CreateForAttribute("12%")),
      ParseResultIs(true));

  const EllipseProperties& properties = ellipse.entityHandle().get<EllipseComponent>().properties;
  EXPECT_THAT(properties.rx.get(), Optional(Lengthd(12, Lengthd::Unit::Percent)));
}

TEST(EllipseComponent, ParseEllipsePresentationAttributeReturnsErrorForInvalidValue) {
  SVGDocument document;
  SVGEllipseElement ellipse = SVGEllipseElement::Create(document);

  EXPECT_THAT(
      ParseEllipsePresentationAttribute(ellipse.entityHandle(), "ry",
                                        parser::PropertyParseFnParams::CreateForAttribute("bogus")),
      ParseErrorIs("Invalid length or percentage"));

  const EllipseProperties& properties = ellipse.entityHandle().get<EllipseComponent>().properties;
  EXPECT_FALSE(properties.ry.isSpecified());
}

TEST(EllipseComponent, ParseEllipsePresentationAttributeReturnsFalseForUnknownAttribute) {
  SVGDocument document;
  SVGEllipseElement ellipse = SVGEllipseElement::Create(document);

  EXPECT_THAT(
      ParseEllipsePresentationAttribute(ellipse.entityHandle(), "width",
                                        parser::PropertyParseFnParams::CreateForAttribute("10")),
      ParseResultIs(false));
  EXPECT_FALSE(HasSpecifiedProperty(ellipse.entityHandle().get<EllipseComponent>().properties));
}

}  // namespace
}  // namespace donner::svg::components
