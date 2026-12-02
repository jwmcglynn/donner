/// @file
/// Verifies diagnostics for element-specific typed attribute edits when a binary links
/// `//donner/svg:svg_core` without `//donner/svg/parser`.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/svg/AllSVGElements.h"
#include "donner/svg/ElementFactory.h"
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

  SVGPathElement path = SVGPathElement::Create(document);
  document.svgElement().appendChild(path);
  ExpectTypedAttributeWarning(document, path, xml::XMLQualifiedNameRef("pathLength"), "100");

  SVGPolygonElement polygon = SVGPolygonElement::Create(document);
  document.svgElement().appendChild(polygon);
  ExpectTypedAttributeWarning(document, polygon, xml::XMLQualifiedNameRef("pathLength"), "50");

  SVGSymbolElement symbol = SVGSymbolElement::Create(document);
  document.svgElement().appendChild(symbol);
  ExpectTypedAttributeWarning(document, symbol, xml::XMLQualifiedNameRef("width"), "24");
}

TEST(ParserlessTypedAttributeTest, GenericAndCoreHandledAttributesDoNotWarn) {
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

  // <use href> is handled directly in svg_core on both set and remove.
  SVGUseElement use = SVGUseElement::Create(document);
  document.svgElement().appendChild(use);
  EXPECT_THAT(
      document.setElementAttribute(use, xml::XMLQualifiedNameRef("href"), "#target").diagnostic,
      Eq(std::nullopt));
  EXPECT_THAT(document.removeElementAttribute(use, xml::XMLQualifiedNameRef("href")).diagnostic,
              Eq(std::nullopt));

  // Filter attributes whose typed state is reset directly by svg_core do not warn on removal.
  SVGFilterElement filter = SVGFilterElement::Create(document);
  document.svgElement().appendChild(filter);

  SVGFEGaussianBlurElement blur = SVGFEGaussianBlurElement::Create(document);
  filter.appendChild(blur);
  EXPECT_THAT(
      document.setElementAttribute(blur, xml::XMLQualifiedNameRef("stdDeviation"), "2").diagnostic,
      Eq(std::nullopt));
  EXPECT_THAT(
      document.removeElementAttribute(blur, xml::XMLQualifiedNameRef("stdDeviation")).diagnostic,
      Eq(std::nullopt));

  SVGFEColorMatrixElement colorMatrix = details::ElementFactory::CreateOn<SVGFEColorMatrixElement>(
      EntityHandle(document.registry(), document.registry().create()));
  filter.appendChild(colorMatrix);
  EXPECT_THAT(document.setElementAttribute(colorMatrix, xml::XMLQualifiedNameRef("values"), "0.5")
                  .diagnostic,
              Eq(std::nullopt));
  EXPECT_THAT(
      document.removeElementAttribute(colorMatrix, xml::XMLQualifiedNameRef("values")).diagnostic,
      Eq(std::nullopt));

  SVGFEConvolveMatrixElement convolve =
      details::ElementFactory::CreateOn<SVGFEConvolveMatrixElement>(
          EntityHandle(document.registry(), document.registry().create()));
  filter.appendChild(convolve);
  EXPECT_THAT(
      document.removeElementAttribute(convolve, xml::XMLQualifiedNameRef("order")).diagnostic,
      Eq(std::nullopt));

  // Text positioning removal is not reset by svg_core, so it warns when parserless.
  SVGTextElement text = SVGTextElement::Create(document);
  document.svgElement().appendChild(text);
  EXPECT_THAT(document.setElementAttribute(text, xml::XMLQualifiedNameRef("x"), "10").diagnostic,
              Eq(std::nullopt));
  EXPECT_THAT(document.removeElementAttribute(text, xml::XMLQualifiedNameRef("x")).diagnostic,
              Optional(testing::AllOf(
                  Field(&ParseDiagnostic::severity, Eq(DiagnosticSeverity::Warning)),
                  Field(&ParseDiagnostic::reason, HasSubstr("was stored but not applied")))));
}

}  // namespace
}  // namespace donner::svg
