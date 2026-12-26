#include "donner/svg/ElementAttributeEdit.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/ElementAttributeApply.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/SymbolComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/LinearGradientComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/paint/RadialGradientComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/shape/CircleComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/EllipseComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/RectComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {
namespace {

using xml::XMLQualifiedNameRef;

template <std::size_t N>
bool MatchesAttributeName(std::string_view name, const std::array<std::string_view, N>& names) {
  return std::ranges::find(names, name) != names.end();
}

template <std::size_t N>
bool MatchesElementType(ElementType type, const std::array<ElementType, N>& types) {
  return std::ranges::find(types, type) != types.end();
}

template <typename Component, std::size_t N>
bool HasNamedParameter(EntityHandle handle, std::string_view name,
                       const std::array<std::string_view, N>& names) {
  return handle.all_of<Component>() && MatchesAttributeName(name, names);
}

bool IsLineCoordinate(const SVGElement& element, const XMLQualifiedNameRef& name) {
  constexpr std::array<std::string_view, 4> kLineCoords{"x1", "y1", "x2", "y2"};
  return element.type() == ElementType::Line && name.namespacePrefix.empty() &&
         MatchesAttributeName(name.name, kLineCoords);
}

bool IsHrefAttribute(const XMLQualifiedNameRef& name) {
  return name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href");
}

bool IsSeparatedViewBoxElementType(ElementType type) {
  constexpr std::array kTypes{ElementType::SVG, ElementType::Symbol, ElementType::Marker,
                              ElementType::Pattern, ElementType::View};
  return MatchesElementType(type, kTypes);
}

bool IsSeparatedGeometryElementType(ElementType type) {
  constexpr std::array kTypes{ElementType::Circle,   ElementType::Ellipse, ElementType::Rect,
                              ElementType::Line,     ElementType::Polyline, ElementType::Polygon,
                              ElementType::Path};
  return MatchesElementType(type, kTypes);
}

bool IsSeparatedBoxLengthName(std::string_view name) {
  constexpr std::array<std::string_view, 4> kNames{"x", "y", "width", "height"};
  return MatchesAttributeName(name, kNames);
}

bool IsSeparatedViewportOrGeometryAttribute(ElementType type, EntityHandle handle,
                                            std::string_view name) {
  if (name == "points") {
    return type == ElementType::Polygon || type == ElementType::Polyline;
  }
  if (name == "pathLength") {
    return IsSeparatedGeometryElementType(type);
  }
  if (name == "viewBox") {
    return IsSeparatedViewBoxElementType(type);
  }
  if (name == "preserveAspectRatio") {
    return IsSeparatedViewBoxElementType(type) || type == ElementType::Image ||
           type == ElementType::FeImage;
  }
  return IsSeparatedBoxLengthName(name) &&
         handle.any_of<components::SizedElementComponent, components::PatternComponent,
                       components::MaskComponent, components::FilterComponent>();
}

bool IsSeparatedGradientOrPaintAttribute(EntityHandle handle, std::string_view name) {
  constexpr std::array<std::string_view, 4> kLinear{"x1", "y1", "x2", "y2"};
  constexpr std::array<std::string_view, 6> kRadial{"cx", "cy", "r", "fx", "fy", "fr"};
  constexpr std::array<std::string_view, 2> kGradient{"gradientUnits", "spreadMethod"};
  return HasNamedParameter<components::LinearGradientComponent>(handle, name, kLinear) ||
         HasNamedParameter<components::RadialGradientComponent>(handle, name, kRadial) ||
         HasNamedParameter<components::GradientComponent>(handle, name, kGradient) ||
         (handle.all_of<components::StopComponent>() && name == "offset") ||
         (handle.all_of<components::ClipPathComponent>() && name == "clipPathUnits");
}

bool IsSeparatedContainerOrMarkerAttribute(EntityHandle handle, std::string_view name) {
  constexpr std::array<std::string_view, 2> kPattern{"patternUnits", "patternContentUnits"};
  constexpr std::array<std::string_view, 2> kMask{"maskUnits", "maskContentUnits"};
  constexpr std::array<std::string_view, 2> kSymbol{"refX", "refY"};
  constexpr std::array<std::string_view, 2> kMarker{"markerUnits", "orient"};
  return HasNamedParameter<components::PatternComponent>(handle, name, kPattern) ||
         HasNamedParameter<components::MaskComponent>(handle, name, kMask) ||
         HasNamedParameter<components::SymbolComponent>(handle, name, kSymbol) ||
         HasNamedParameter<components::MarkerComponent>(handle, name, kMarker);
}

bool IsSeparatedColorFilterParameter(EntityHandle handle, std::string_view name) {
  constexpr std::array<std::string_view, 1> kBlend{"mode"};
  constexpr std::array<std::string_view, 5> kComposite{"operator", "k1", "k2", "k3", "k4"};
  constexpr std::array<std::string_view, 2> kColorMatrix{"type", "values"};
  constexpr std::array<std::string_view, 7> kFunc{
      "type", "tableValues", "slope", "intercept", "amplitude", "exponent", "offset"};
  constexpr std::array<std::string_view, 1> kMergeNode{"in"};
  return HasNamedParameter<components::FEBlendComponent>(handle, name, kBlend) ||
         HasNamedParameter<components::FECompositeComponent>(handle, name, kComposite) ||
         HasNamedParameter<components::FEColorMatrixComponent>(handle, name, kColorMatrix) ||
         HasNamedParameter<components::FEFuncComponent>(handle, name, kFunc) ||
         HasNamedParameter<components::FEMergeNodeComponent>(handle, name, kMergeNode);
}

bool IsSeparatedSamplingFilterParameter(EntityHandle handle, std::string_view name) {
  constexpr std::array<std::string_view, 2> kBlur{"stdDeviation", "edgeMode"};
  constexpr std::array<std::string_view, 2> kOffset{"dx", "dy"};
  constexpr std::array<std::string_view, 8> kConvolve{
      "order", "kernelMatrix", "divisor", "bias", "targetX", "targetY", "edgeMode",
      "preserveAlpha"};
  constexpr std::array<std::string_view, 3> kDisplace{"scale", "xChannelSelector",
                                                      "yChannelSelector"};
  constexpr std::array<std::string_view, 3> kDropShadow{"dx", "dy", "stdDeviation"};
  constexpr std::array<std::string_view, 2> kMorph{"operator", "radius"};
  constexpr std::array<std::string_view, 5> kTurb{"type", "baseFrequency", "numOctaves", "seed",
                                                  "stitchTiles"};
  return HasNamedParameter<components::FEGaussianBlurComponent>(handle, name, kBlur) ||
         HasNamedParameter<components::FEOffsetComponent>(handle, name, kOffset) ||
         HasNamedParameter<components::FEConvolveMatrixComponent>(handle, name, kConvolve) ||
         HasNamedParameter<components::FEDisplacementMapComponent>(handle, name, kDisplace) ||
         HasNamedParameter<components::FEDropShadowComponent>(handle, name, kDropShadow) ||
         HasNamedParameter<components::FEMorphologyComponent>(handle, name, kMorph) ||
         HasNamedParameter<components::FETurbulenceComponent>(handle, name, kTurb);
}

bool IsSeparatedLightingFilterParameter(EntityHandle handle, std::string_view name) {
  constexpr std::array<std::string_view, 2> kDiffuse{"surfaceScale", "diffuseConstant"};
  constexpr std::array<std::string_view, 3> kSpecular{"surfaceScale", "specularConstant",
                                                      "specularExponent"};
  constexpr std::array<std::string_view, 10> kLight{
      "azimuth", "elevation", "x", "y", "z", "pointsAtX", "pointsAtY", "pointsAtZ",
      "specularExponent", "limitingConeAngle"};
  return HasNamedParameter<components::FEDiffuseLightingComponent>(handle, name, kDiffuse) ||
         HasNamedParameter<components::FESpecularLightingComponent>(handle, name, kSpecular) ||
         HasNamedParameter<components::LightSourceComponent>(handle, name, kLight);
}

bool IsSeparatedFilterAttribute(EntityHandle handle, std::string_view name) {
  constexpr std::array<std::string_view, 2> kFilter{"filterUnits", "primitiveUnits"};
  constexpr std::array<std::string_view, 3> kPrim{"result", "in", "in2"};
  return HasNamedParameter<components::FilterComponent>(handle, name, kFilter) ||
         HasNamedParameter<components::FilterPrimitiveComponent>(handle, name, kPrim) ||
         IsSeparatedColorFilterParameter(handle, name) ||
         IsSeparatedSamplingFilterParameter(handle, name) ||
         IsSeparatedLightingFilterParameter(handle, name);
}

bool IsSeparatedTextAttribute(EntityHandle handle, std::string_view name) {
  constexpr std::array<std::string_view, 2> kText{"textLength", "lengthAdjust"};
  constexpr std::array<std::string_view, 5> kTextPos{"x", "y", "dx", "dy", "rotate"};
  constexpr std::array<std::string_view, 4> kTextPath{"startOffset", "method", "spacing", "side"};
  return HasNamedParameter<components::TextComponent>(handle, name, kText) ||
         HasNamedParameter<components::TextPositioningComponent>(handle, name, kTextPos) ||
         HasNamedParameter<components::TextPathComponent>(handle, name, kTextPath);
}

bool UsesSeparatedAnimationGeometry(const SVGElement& element, const XMLQualifiedNameRef& name) {
  if (!name.namespacePrefix.empty()) {
    return false;
  }
  const EntityHandle handle = element.entityHandle();
  return IsSeparatedViewportOrGeometryAttribute(element.type(), handle, name.name) ||
         IsSeparatedGradientOrPaintAttribute(handle, name.name) ||
         IsSeparatedContainerOrMarkerAttribute(handle, name.name) ||
         IsSeparatedFilterAttribute(handle, name.name) ||
         IsSeparatedTextAttribute(handle, name.name);
}

bool HasTypedStateToReapply(const SVGElement& element, const XMLQualifiedNameRef& name) {
  if (name == XMLQualifiedNameRef("id") || name == XMLQualifiedNameRef("class") ||
      name == XMLQualifiedNameRef("style") || IsLineCoordinate(element, name)) {
    return false;
  }
  if (UsesSeparatedAnimationGeometry(element, name)) {
    return true;
  }
  const auto* animated = element.entityHandle().try_get<components::AnimatedValuesComponent>();
  return animated == nullptr || !animated->overrides.contains(name.toString());
}

void DemoteEditedPatternLength(EntityHandle handle, const XMLQualifiedNameRef& name) {
  const auto* animated = handle.try_get<components::AnimatedValuesComponent>();
  auto* pattern = handle.try_get<components::PatternComponent>();
  if (!pattern || !animated || !animated->overrides.contains(name.toString())) {
    return;
  }
  using Properties = components::SizedElementProperties;
  for (const auto field :
       {&Properties::x, &Properties::y, &Properties::width, &Properties::height}) {
    auto& property = pattern->sizeProperties.*field;
    if (property.name == std::string_view(name.name)) {
      property.specificity = css::Specificity();
    }
  }
}

void DropComputedFilterGraph(Registry& registry, const SVGElement& /*element*/) {
  registry.clear<components::ComputedFilterComponent>();
  components::RenderingContext(registry).invalidateRenderTree();
}

void ReapplyRemainingLink(AttributeParseContext& context, SVGElement& element,
                          const XMLQualifiedNameRef& editedName) {
  const XMLQualifiedNameRef plain("href");
  const XMLQualifiedNameRef xlink("xlink", "href");
  const std::optional<RcString> plainValue = element.getAttribute(plain);
  const std::optional<RcString> xlinkValue = element.getAttribute(xlink);
  if (plainValue && editedName != plain) {
    (void)ApplyLoadedElementAttribute(context, element, plain, *plainValue);
  } else if (!plainValue && xlinkValue && editedName != xlink) {
    (void)ApplyLoadedElementAttribute(context, element, xlink, *xlinkValue);
  }
  (void)context.takeCommonAttributeFallThrough();
}

std::optional<ParseDiagnostic> EditDiagnostic(const ParseWarningSink& warnings,
                                              const std::optional<RcString>& editedValue,
                                              std::optional<ParseDiagnostic> diagnostic,
                                              std::size_t warningsBefore,
                                              std::size_t editedWarningsEnd) {
  if (!editedValue.has_value()) {
    return std::nullopt;
  }
  if (diagnostic.has_value() || editedWarningsEnd <= warningsBefore) {
    return diagnostic;
  }
  ParseDiagnostic warning = warnings.warnings()[warningsBefore];
  warning.severity = DiagnosticSeverity::Warning;
  return warning;
}

bool IsRemovedUseSizeAttribute(const SVGElement& element, const XMLQualifiedNameRef& editedName,
                               const std::optional<RcString>& editedValue) {
  if (editedValue.has_value() || element.type() != ElementType::Use ||
      !editedName.namespacePrefix.empty()) {
    return false;
  }
  return editedName.name == "width" || editedName.name == "height";
}

void ClearRemovedPatternAttribute(components::PatternComponent& pattern, std::string_view name) {
  using Properties = components::SizedElementProperties;
  for (const auto field :
       {&Properties::x, &Properties::y, &Properties::width, &Properties::height}) {
    if ((pattern.sizeProperties.*field).name == name) {
      (pattern.sizeProperties.*field).clear();
    }
  }
  if (name == "patternUnits") {
    pattern.patternUnits.reset();
  } else if (name == "patternContentUnits") {
    pattern.patternContentUnits.reset();
  }
}

void ClearRemovedGradientAttribute(components::GradientComponent& gradient, std::string_view name) {
  if (name == "gradientUnits") {
    gradient.gradientUnits.reset();
  } else if (name == "spreadMethod") {
    gradient.spreadMethod.reset();
  }
}

void ClearRemovedPaintServerAttribute(EntityHandle handle, const XMLQualifiedNameRef& name) {
  if (!name.namespacePrefix.empty()) {
    return;
  }
  if (auto* pattern = handle.try_get<components::PatternComponent>()) {
    ClearRemovedPatternAttribute(*pattern, name.name);
  } else if (auto* gradient = handle.try_get<components::GradientComponent>()) {
    ClearRemovedGradientAttribute(*gradient, name.name);
  }
}

void ClearRemovedViewAttribute(EntityHandle handle, const XMLQualifiedNameRef& name) {
  if (name == XMLQualifiedNameRef("preserveAspectRatio") &&
      handle.get<components::ElementTypeComponent>().type() == ElementType::View) {
    handle.remove<components::PreserveAspectRatioComponent>();
  }
}

bool IsViewportOrLayoutType(ElementType type) {
  constexpr std::array kTypes{ElementType::SVG,    ElementType::Symbol, ElementType::View,
                              ElementType::Marker, ElementType::Image,  ElementType::ForeignObject};
  return MatchesElementType(type, kTypes);
}

bool IsPaintServerType(ElementType type) {
  constexpr std::array kTypes{ElementType::Pattern, ElementType::LinearGradient,
                              ElementType::RadialGradient, ElementType::Stop};
  return MatchesElementType(type, kTypes);
}

bool IsTextLayoutType(ElementType type) {
  constexpr std::array kTypes{ElementType::Text, ElementType::TSpan, ElementType::TextPath};
  return MatchesElementType(type, kTypes);
}

bool IsSimpleRenderInvalidationType(ElementType type) {
  constexpr std::array kTypes{ElementType::ClipPath, ElementType::Mask, ElementType::Style};
  return MatchesElementType(type, kTypes);
}

void InvalidateShapeOrGeometry(EntityHandle handle, ElementType type,
                               const XMLQualifiedNameRef& name) {
  if (type == ElementType::Rect) {
    handle.remove<components::ComputedRectComponent>();
  } else if (type == ElementType::Circle) {
    handle.remove<components::ComputedCircleComponent>();
  } else if (type == ElementType::Ellipse) {
    handle.remove<components::ComputedEllipseComponent>();
  }
  handle.remove<components::ComputedPathComponent>();
  // Editing pathLength must mark style dirty so dependent <textPath> layout refreshes (#3679).
  if (name == XMLQualifiedNameRef("pathLength")) {
    handle.get_or_emplace<components::DirtyFlagsComponent>().mark(
        components::DirtyFlagsComponent::Style | components::DirtyFlagsComponent::Shape |
        components::DirtyFlagsComponent::Paint);
    components::StyleSystem().invalidateComputed(handle);
  }
  components::RenderingContext(*handle.registry()).invalidateRenderTree();
}

void InvalidatePaintServer(EntityHandle handle, ElementType type) {
  if (type == ElementType::Pattern) {
    components::LayoutSystem().invalidate(handle);
    handle.remove<components::ComputedPatternComponent>();
    components::ShadowTreeSystem().teardownInstances(handle);
    handle.remove<components::ComputedShadowTreeComponent>();
  } else if (type == ElementType::LinearGradient || type == ElementType::RadialGradient) {
    components::ShadowTreeSystem().teardownInstances(handle);
    handle.remove<components::ComputedShadowTreeComponent>();
  } else if (type == ElementType::Stop) {
    handle.remove<components::ComputedStopComponent>();
  }
  components::RenderingContext(*handle.registry()).invalidateRenderTree();
}

void InvalidateEditedElement(EntityHandle handle, ElementType type,
                             const XMLQualifiedNameRef& name) {
  Registry& registry = *handle.registry();
  if (IsViewportOrLayoutType(type)) {
    components::LayoutSystem().invalidate(handle, /*viewportChanged=*/type == ElementType::SVG);
    components::RenderingContext(registry).invalidateRenderTree();
  } else if (IsPaintServerType(type)) {
    InvalidatePaintServer(handle, type);
  } else if (IsTextLayoutType(type)) {
    (void)components::InvalidateTextLayout(handle);
  } else if (IsSimpleRenderInvalidationType(type)) {
    components::RenderingContext(registry).invalidateRenderTree();
  } else if (name == XMLQualifiedNameRef("pathLength") || IsSeparatedGeometryElementType(type)) {
    InvalidateShapeOrGeometry(handle, type, name);
  }
}

void ClearRemovedAndReapplyLink(AttributeParseContext& context, SVGElement& element,
                                const XMLQualifiedNameRef& name, bool removed) {
  if (removed) {
    ClearRemovedPaintServerAttribute(element.entityHandle(), name);
    ClearRemovedViewAttribute(element.entityHandle(), name);
  }
  if (IsHrefAttribute(name)) {
    ReapplyRemainingLink(context, element, name);
  }
}

}  // namespace

std::optional<ParseDiagnostic> ApplyEditedTypedAttribute(const SVGElement& element,
                                                         const XMLQualifiedNameRef& name) {
  if (!HasTypedStateToReapply(element, name)) {
    return std::nullopt;
  }

  const EntityHandle handle = element.entityHandle();
  const ElementType type = element.type();
  const std::optional<RcString> editedValue = element.getAttribute(name);
  if (IsRemovedUseSizeAttribute(element, name, editedValue)) {
    return std::nullopt;
  }

  const auto* image = handle.try_get<components::ImageComponent>();
  const RcString previousImageHref = image ? image->href : RcString();

  ParseWarningSink warnings;
  AttributeParseContext context;
  context.warningSink = &warnings;
  context.typedAttributesOnly = true;

  SVGElement mutableElement = element;
  const std::size_t warningsBefore = warnings.warnings().size();
  std::optional<ParseDiagnostic> diagnostic = ApplyLoadedElementAttribute(
      context, mutableElement, name,
      editedValue ? std::string_view(*editedValue) : std::string_view());
  if (context.takeCommonAttributeFallThrough()) {
    return std::nullopt;
  }

  const std::size_t editedWarningsEnd = warnings.warnings().size();
  ClearRemovedAndReapplyLink(context, mutableElement, name, !editedValue.has_value());
  DemoteEditedPatternLength(handle, name);
  if (const auto* edited = handle.try_get<components::ImageComponent>();
      (edited ? edited->href : RcString()) != previousImageHref) {
    handle.remove<components::LoadedImageComponent, components::LoadedSVGImageComponent>();
  }
  if (IsFilterElementFamily(type)) {
    DropComputedFilterGraph(*handle.registry(), element);
  } else {
    InvalidateEditedElement(handle, type, name);
  }
  return EditDiagnostic(warnings, editedValue, std::move(diagnostic), warningsBefore,
                        editedWarningsEnd);
}

}  // namespace donner::svg
