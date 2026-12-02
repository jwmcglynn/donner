/// @file
/// Verifies diagnostics for element-specific typed attribute edits when a binary links
/// `//donner/svg:svg_core` without `//donner/svg/parser`.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGDocument.h"

namespace donner::svg {
namespace {

using testing::Eq;
using testing::Field;
using testing::HasSubstr;
using testing::Optional;

void ExpectTypedAttributeWarning(SVGDocument& document, const SVGElement& element,
                                 const xml::XMLQualifiedNameRef& name, std::string_view value) {
  SCOPED_TRACE(name.toString());
  const auto setResult = document.setElementAttribute(element, name, value);
  EXPECT_THAT(setResult.diagnostic,
              Optional(testing::AllOf(
                  Field(&ParseDiagnostic::severity, Eq(DiagnosticSeverity::Warning)),
                  Field(&ParseDiagnostic::reason, HasSubstr("was stored but not applied")))));

  const auto removeResult = document.removeElementAttribute(element, name);
  EXPECT_THAT(removeResult.diagnostic,
              Optional(testing::AllOf(
                  Field(&ParseDiagnostic::severity, Eq(DiagnosticSeverity::Warning)),
                  Field(&ParseDiagnostic::reason, HasSubstr("was stored but not applied")))));
}

TEST(ParserlessTypedAttributeTest, ReportsWarningForNonFilterAndFilterElementSpecificAttributes) {
  SVGDocument document;

  SVGPolylineElement polyline = SVGPolylineElement::Create(document);
  document.svgElement().appendChild(polyline);
  ExpectTypedAttributeWarning(document, polyline, xml::XMLQualifiedNameRef("points"), "0 0 10 10");

  SVGMarkerElement marker = SVGMarkerElement::Create(document);
  document.svgElement().appendChild(marker);
  ExpectTypedAttributeWarning(document, marker, xml::XMLQualifiedNameRef("refX"), "2");

  SVGTextPathElement textPath = SVGTextPathElement::Create(document);
  document.svgElement().appendChild(textPath);
  ExpectTypedAttributeWarning(document, textPath, xml::XMLQualifiedNameRef("startOffset"), "40");

  SVGLinearGradientElement gradient = SVGLinearGradientElement::Create(document);
  document.svgElement().appendChild(gradient);
  ExpectTypedAttributeWarning(document, gradient, xml::XMLQualifiedNameRef("gradientUnits"),
                              "userSpaceOnUse");

  SVGPatternElement pattern = SVGPatternElement::Create(document);
  document.svgElement().appendChild(pattern);
  ExpectTypedAttributeWarning(document, pattern, xml::XMLQualifiedNameRef("patternUnits"),
                              "userSpaceOnUse");

  SVGClipPathElement clipPath = SVGClipPathElement::Create(document);
  document.svgElement().appendChild(clipPath);
  ExpectTypedAttributeWarning(document, clipPath, xml::XMLQualifiedNameRef("clipPathUnits"),
                              "objectBoundingBox");

  SVGMaskElement mask = SVGMaskElement::Create(document);
  document.svgElement().appendChild(mask);
  ExpectTypedAttributeWarning(document, mask, xml::XMLQualifiedNameRef("maskUnits"),
                              "userSpaceOnUse");

  ExpectTypedAttributeWarning(document, document.svgElement(), xml::XMLQualifiedNameRef("viewBox"),
                              "0 0 16 16");

  SVGFilterElement filter = SVGFilterElement::Create(document);
  document.svgElement().appendChild(filter);
  ExpectTypedAttributeWarning(document, filter, xml::XMLQualifiedNameRef("filterUnits"),
                              "userSpaceOnUse");

  SVGFEGaussianBlurElement blur = SVGFEGaussianBlurElement::Create(document);
  filter.appendChild(blur);
  ExpectTypedAttributeWarning(document, blur, xml::XMLQualifiedNameRef("edgeMode"), "duplicate");
}

TEST(ParserlessTypedAttributeTest, GenericAndPresentationAttributesDoNotWarn) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.svgElement().appendChild(rect);

  EXPECT_THAT(
      document.setElementAttribute(rect, xml::XMLQualifiedNameRef("fill"), "red").diagnostic,
      Eq(std::nullopt));
  EXPECT_THAT(
      document.setElementAttribute(rect, xml::XMLQualifiedNameRef("data-note"), "ok").diagnostic,
      Eq(std::nullopt));
  EXPECT_THAT(
      document.removeElementAttribute(rect, xml::XMLQualifiedNameRef("data-note")).diagnostic,
      Eq(std::nullopt));
}

}  // namespace
}  // namespace donner::svg
