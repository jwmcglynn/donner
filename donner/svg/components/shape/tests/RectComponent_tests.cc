#include "donner/svg/components/shape/RectComponent.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/css/CSS.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGRectElement.h"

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

}  // namespace

TEST(RectComponent, ComputedRectComponentAppliesUnparsedProperties) {
  ParseWarningSink warningSink;
  const auto unparsedProperties = ParseUnparsedProperties("x: 15px; ry: auto");

  ComputedRectComponent computed(RectProperties(), unparsedProperties, warningSink);

  EXPECT_FALSE(warningSink.hasWarnings());
  EXPECT_THAT(computed.properties.x.get(), Optional(Lengthd(15, Lengthd::Unit::Px)));
  EXPECT_TRUE(computed.properties.ry.isSpecified());
  EXPECT_THAT(computed.properties.ry.get(), Eq(std::nullopt));
}

TEST(RectComponent, UnitlessCssXPreservesPresentationAttribute) {
  RectProperties input;
  input.x.set(Lengthd(4, Lengthd::Unit::None), css::Specificity::FromABC(0, 0, 0));
  ParseWarningSink warnings;
  const ComputedRectComponent computed(input, ParseUnparsedProperties("x: 8"), warnings);

  EXPECT_THAT(warnings.warnings(),
              testing::ElementsAre(ParseErrorIs("Invalid length or percentage")));
  EXPECT_THAT(computed.properties.x.get(), Optional(Lengthd(4, Lengthd::Unit::None)));
}

TEST(RectComponent, CssLengthGrammarForAllRectProperties) {
  const std::array<std::pair<std::string_view, Property<Lengthd> RectProperties::*>, 6> properties{{
      {"x", &RectProperties::x},
      {"y", &RectProperties::y},
      {"width", &RectProperties::width},
      {"height", &RectProperties::height},
      {"rx", &RectProperties::rx},
      {"ry", &RectProperties::ry},
  }};
  for (const auto& [name, member] : properties) {
    SCOPED_TRACE(name);
    RectProperties input;
    (input.*member).set(Lengthd(4, Lengthd::Unit::None), css::Specificity::FromABC(0, 0, 0));
    for (const std::string_view value : {"8", "0", "+0", "8px"}) {
      SCOPED_TRACE(value);
      ParseWarningSink warnings;
      const auto declarations =
          ParseUnparsedProperties(std::string(name) + ":" + std::string(value));
      const ComputedRectComponent computed(input, declarations, warnings);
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

TEST(RectComponent, ComputedRectComponentReportsInvalidUnparsedProperty) {
  ParseWarningSink warningSink;
  const auto unparsedProperties = ParseUnparsedProperties("width: bogus; unknown: 10");

  ComputedRectComponent computed(RectProperties(), unparsedProperties, warningSink);

  ASSERT_TRUE(warningSink.hasWarnings());
  ASSERT_EQ(warningSink.warnings().size(), 1u);
  EXPECT_THAT(warningSink.warnings().front(), ParseErrorIs("Invalid length or percentage"));
  EXPECT_THAT(computed.properties.width.get(), Optional(Lengthd(0, Lengthd::Unit::None)));
}

TEST(RectComponent, ParseRectPresentationAttributeParsesKnownAttribute) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);

  EXPECT_THAT(
      ParseRectPresentationAttribute(rect.entityHandle(), "height",
                                     parser::PropertyParseFnParams::CreateForAttribute("12%")),
      ParseResultIs(true));

  const RectProperties& properties = rect.entityHandle().get<RectComponent>().properties;
  EXPECT_THAT(properties.height.get(), Optional(Lengthd(12, Lengthd::Unit::Percent)));
}

TEST(RectComponent, ParseRectPresentationAttributeReturnsErrorForInvalidAttributeValue) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);

  EXPECT_THAT(
      ParseRectPresentationAttribute(rect.entityHandle(), "rx",
                                     parser::PropertyParseFnParams::CreateForAttribute("bogus")),
      ParseErrorIs("Invalid length or percentage"));

  const RectProperties& properties = rect.entityHandle().get<RectComponent>().properties;
  EXPECT_FALSE(properties.rx.isSpecified());
}

TEST(RectComponent, ParseRectPresentationAttributeReturnsFalseForUnknownAttribute) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);

  EXPECT_THAT(
      ParseRectPresentationAttribute(rect.entityHandle(), "cx",
                                     parser::PropertyParseFnParams::CreateForAttribute("10")),
      ParseResultIs(false));
  EXPECT_FALSE(HasSpecifiedProperty(rect.entityHandle().get<RectComponent>().properties));
}

TEST(RectComponent, ComputedRectComponentAcceptsCssAutoWidthAndHeightAsZero) {
  RectProperties input;
  input.width.set(Lengthd(25, Lengthd::Unit::None), css::Specificity::FromABC(0, 0, 0));
  input.height.set(Lengthd(30, Lengthd::Unit::None), css::Specificity::FromABC(0, 0, 0));

  ParseWarningSink warnings;
  const ComputedRectComponent computed(input, ParseUnparsedProperties("width: auto; height: AUTO"),
                                       warnings);
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  EXPECT_THAT(computed.properties.width.get(), Optional(LengthIs(0.0, Lengthd::Unit::None)));
  EXPECT_THAT(computed.properties.height.get(), Optional(LengthIs(0.0, Lengthd::Unit::None)));

  auto presentationAuto = ParseUnparsedProperties("width: auto");
  presentationAuto.at("width").variableFromPresentation = true;
  ParseWarningSink presentationWarnings;
  const ComputedRectComponent computedPresentationAuto(input, presentationAuto,
                                                       presentationWarnings);
  EXPECT_THAT(presentationWarnings.warnings(),
              testing::Contains(ParseErrorIs("Invalid length or percentage")));
  EXPECT_THAT(computedPresentationAuto.properties.width.get(),
              Optional(LengthIs(25.0, Lengthd::Unit::None)));

  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  EXPECT_THAT(
      ParseRectPresentationAttribute(rect.entityHandle(), "width",
                                     parser::PropertyParseFnParams::CreateForAttribute("auto")),
      ParseErrorIs("Invalid length or percentage"));
}

}  // namespace donner::svg::components
