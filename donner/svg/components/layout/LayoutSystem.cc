#include "donner/svg/components/layout/LayoutSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "donner/base/CompileTimeMap.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/StringUtils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/components/CurrentView.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/layout/RootSizeResolution.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/SymbolComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/OwnerMeasuredViewportContext.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/core/TransformBox.h"
#include "donner/svg/core/TransformOrigin.h"
#include "donner/svg/core/TransformReferenceBoxProvider.h"
#include "donner/svg/parser/CssTransformParser.h"
#include "donner/svg/parser/LengthPercentageParser.h"
#include "donner/svg/parser/TransformParser.h"
#include "donner/svg/properties/PropertyParsing.h"

namespace donner::svg::components {

namespace {

static constexpr int kDefaultWidth = 512;
static constexpr int kDefaultHeight = 512;

// The maximum size supported for a rendered image.
static constexpr int kMaxDimension = 8192;

/// Parses a `width` or `height`. A negative `calc()` is clamped to zero (CSS Values 4 section
/// 10.12). A negative literal is kept, for the caller to handle as invalid.
ParseResult<Lengthd> ParseNonNegativeLength(const parser::PropertyParseFnParams& params) {
  return parser::ParseLengthPercentage(params.components(), params.allowUserUnits(),
                                       /*allowPercentage=*/true, /*minClamp=*/0.0);
}

using SizedElementPresentationAttributeParseFn = std::optional<ParseDiagnostic> (*)(
    SizedElementProperties& properties, const parser::PropertyParseFnParams& params);

constexpr std::array<std::pair<std::string_view, SizedElementPresentationAttributeParseFn>, 4>
    kPropertyEntries{{
        {"x",
         [](SizedElementProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(
               params,
               [](const parser::PropertyParseFnParams& params) {
                 return parser::ParseLengthPercentage(params.components(), params.allowUserUnits());
               },
               &properties.x);
         }},  //
        {"y",
         [](SizedElementProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(
               params,
               [](const parser::PropertyParseFnParams& params) {
                 return parser::ParseLengthPercentage(params.components(), params.allowUserUnits());
               },
               &properties.y);
         }},  //
        {"width",
         [](SizedElementProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(params, ParseNonNegativeLength, &properties.width);
         }},  //
        {"height",
         [](SizedElementProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(params, ParseNonNegativeLength, &properties.height);
         }},
    }};

DONNER_CONSTEXPR_MAP auto kProperties = makeCompileTimeMap(kPropertyEntries);

int RoundDimension(double dimension) {
  if (std::isnan(dimension)) {
    return 0;
  } else if (dimension >= std::numeric_limits<int>::max()) {
    return std::numeric_limits<int>::max();
  } else if (dimension <= std::numeric_limits<int>::min()) {
    return std::numeric_limits<int>::min();
  }

  return static_cast<int>(Round(dimension));
}

Vector2i RoundSize(Vector2d size) {
  return Vector2i(RoundDimension(size.x), RoundDimension(size.y));
}

PreserveAspectRatio GetPreserveAspectRatio(EntityHandle entity) {
  return PresentedPreserveAspectRatio(*entity.registry(), entity.entity());
}

bool AppendSvgTransformFunction(std::string& text, const css::Function& function) {
  const std::string_view name(function.name);
  if (!std::ranges::all_of(name, StringUtils::IsAsciiAlpha)) {
    return false;
  }
  text.append(name);
  text.push_back('(');
  for (const auto& argument : function.values) {
    if (const auto* number = argument.tryGetToken<css::Token::Number>()) {
      const std::string_view spelling(number->valueString);
      if (spelling.empty() || spelling.find_first_not_of("0123456789+-.eE") != spelling.npos) {
        return false;
      }
      text.append(spelling);
      // Substitution can place two number tokens next to each other. Keep their boundaries.
      text.push_back(' ');
    } else if (argument.isToken<css::Token::Comma>()) {
      text.push_back(',');
    } else if (!argument.isToken<css::Token::Whitespace>()) {
      return false;
    }
  }
  text.push_back(')');
  return true;
}

[[gnu::noinline]] std::optional<Transform2d> ParseSvgTransformTokens(
    std::span<const css::ComponentValue> components) {
  // Only number lists with validated function names reach the ordinary SVG text parser.
  // CSS dimensions and other token types retain their interpretation in the CSS parser.
  std::string text;
  for (const auto& component : components) {
    if (component.isToken<css::Token::Comma>()) {
      text.push_back(',');
    } else if (!component.isToken<css::Token::Whitespace>()) {
      const auto* function = std::get_if<css::Function>(&component.value);
      if (!function || !AppendSvgTransformFunction(text, *function)) {
        return std::nullopt;
      }
    }
  }
  auto svg = parser::TransformParser::Parse(text);
  return svg.hasResult() ? std::optional(svg.result()) : std::nullopt;
}

parser::PropertyParseFnParams DeferredTransformParams(const parser::UnparsedProperty& property) {
  if (property.substituted) {
    return parser::PropertyParseFnParams::Create(property,
                                                 parser::PropertyParseBehavior::AllowUserUnits);
  }
  parser::PropertyParseFnParams params;
  params.valueOrComponents = property.declaration.values;
  params.specificity = property.specificity;
  params.parseBehavior = parser::PropertyParseBehavior::AllowUserUnits;
  return params;
}

std::optional<ParseDiagnostic> ParseSizedCssProperty(SizedElementProperties& properties,
                                                     std::string_view propertyName,
                                                     const parser::UnparsedProperty& property,
                                                     parser::PropertyParseBehavior behavior) {
  const auto params = parser::PropertyParseFnParams::Create(property, behavior);
  if (!property.variableFromPresentation && (propertyName == "width" || propertyName == "height")) {
    Property<Lengthd>& destination = propertyName == "width" ? properties.width : properties.height;
    return Parse(
        params,
        [](const parser::PropertyParseFnParams& input) {
          return parser::ParseLengthPercentageOrAuto(input.components(), input.allowUserUnits());
        },
        &destination);
  }
  if (const SizedElementPresentationAttributeParseFn* parseFn = kProperties.find(propertyName)) {
    return (*parseFn)(properties, params);
  }
  return std::nullopt;
}

void ApplyUnparsedProperties(std::optional<EntityHandle> entity, SizedElementProperties& properties,
                             const std::map<RcString, parser::UnparsedProperty>& unparsedProperties,
                             ParseWarningSink& warningSink) {
  for (const auto& [name, property] : unparsedProperties) {
    const std::string_view propertyName(name);
    if (entity && !StyleSystem::acceptsSizedElementDeclaration(
                      *entity->registry(), entity->entity(), propertyName, property)) {
      continue;
    }
    if (auto maybeError = ParseSizedCssProperty(properties, propertyName, property,
                                                parser::PropertyParseBehavior::AllowUserUnits)) {
      warningSink.add(std::move(maybeError.value()));
    }
  }
}

bool IsElementType(EntityHandle entity, ElementType type) {
  const auto* elementType = entity.try_get<ElementTypeComponent>();
  return elementType && elementType->type() == type;
}

/// Whether an XML size attribute of \p entity contains `var()`.
bool HasVariableSizeAttribute(EntityHandle entity) {
  const auto* style = entity.try_get<StyleComponent>();
  return style && std::ranges::any_of(kPropertyEntries, [&](const auto& entry) {
           return style->properties().hasPendingPresentationVariable(entry.first);
         });
}

/// Whether \ref InstanceSizeProperties takes this declaration from the computed style.
bool AppliesToInstanceSize(std::string_view name, const parser::UnparsedProperty& property,
                           bool isSvg) {
  return property.variableFromPresentation || (isSvg && (name == "x" || name == "y"));
}

/**
 * The presented size attributes of \p lightEntity, with `var()` substituted from the computed style
 * of \p occurrence, the shadow entity that instantiates it or the element itself. The CSS `x` and
 * `y` of an `<svg>` apply too.
 *
 * A shadow entity has no computed style while its tree is being built, so values from the style are
 * left out until \ref SizeShadowTrees.
 */
SizedElementProperties InstanceSizeProperties(EntityHandle lightEntity, EntityHandle occurrence) {
  SizedElementProperties properties =
      PresentedSizedElementProperties(*lightEntity.registry(), lightEntity.entity());
  const bool isSvg = IsElementType(lightEntity, ElementType::SVG);
  if (!isSvg && !HasVariableSizeAttribute(lightEntity)) {
    return properties;
  }
  const auto* existing = occurrence.try_get<ComputedStyleComponent>();
  if (occurrence != lightEntity && !(existing && existing->properties())) {
    return properties;
  }
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const auto& style = StyleSystem().computeStyle(occurrence, disabledSink);
  if (!style.properties()) {
    return properties;
  }
  for (const auto& [name, property] : style.properties()->unparsedProperties) {
    if (AppliesToInstanceSize(name, property, isSvg)) {
      std::ignore = ParseSizedCssProperty(properties, name, property,
                                          parser::PropertyParseBehavior::AllowUserUnits);
    }
  }
  return properties;
}

/// The element that a shadow entity copies, or \p entity itself.
EntityHandle LightElement(EntityHandle entity) {
  const auto* shadow = entity.try_get<ShadowEntityComponent>();
  return shadow ? EntityHandle(*entity.registry(), shadow->lightEntity) : entity;
}

/// The occurrence of \p useEntity that \p instance belongs to. In a same-document instance, that is
/// the tree parent. An external instance is the referenced element, in another registry.
EntityHandle UseOccurrence(EntityHandle useEntity, EntityHandle instance) {
  return instance.all_of<ShadowEntityComponent>()
             ? EntityHandle(*instance.registry(),
                            instance.get<donner::components::TreeComponent>().parent())
             : useEntity;
}

/// The type of the element that \p entity is or mirrors.
ElementType PresentedElementType(const Registry& registry, Entity entity) {
  const auto* shadow = registry.try_get<ShadowEntityComponent>(entity);
  const auto* type = registry.try_get<ElementTypeComponent>(shadow ? shadow->lightEntity : entity);
  return type ? type->type() : ElementType::Unknown;
}

/// Whether other elements refer to \p entity, whose content then draws or clips with the viewport
/// around the definition. SVG 2 section 8.8: none of these elements creates a viewport, although a
/// `pattern` or `marker` can have a `viewBox`.
bool IsSharedResource(const Registry& registry, Entity entity) {
  const ElementType type = PresentedElementType(registry, entity);
  return type == ElementType::ClipPath || type == ElementType::Mask ||
         type == ElementType::Pattern || type == ElementType::Marker ||
         type == ElementType::LinearGradient || type == ElementType::RadialGradient;
}

/// The parent of \p entity, or \c entt::null. The root of an offscreen branch has the parent of the
/// element at whose place the branch stands. If that element is gone, the branch is out of date and
/// has no parent.
Entity ParentInDocument(const Registry& registry, Entity entity) {
  while (const auto* place = registry.try_get<OffscreenBranchPlaceComponent>(entity)) {
    if (!registry.valid(place->element)) {
      return entt::null;
    }
    entity = place->element;
  }
  return registry.get<donner::components::TreeComponent>(entity).parent();
}

/// The nearest ancestor of \p resource whose view box applies to its content, or \c entt::null. SVG
/// 2 section 8.8: a `<symbol>` creates a viewport only where a `<use>` instantiates it, so the
/// search starts again outside each `<symbol>` definition, up to the nearest `<svg>`.
Entity ViewportAroundResource(const Registry& registry, Entity resource) {
  Entity viewport = entt::null;
  for (Entity ancestor = resource; ancestor != entt::null;
       ancestor = ParentInDocument(registry, ancestor)) {
    const ElementType type = PresentedElementType(registry, ancestor);
    if (type == ElementType::Symbol && !registry.all_of<ShadowEntityComponent>(ancestor)) {
      viewport = entt::null;
    } else if (viewport == entt::null && !IsSharedResource(registry, ancestor)) {
      viewport = ancestor;
    }
    // A definition around the place of a branch does not apply to what was found inside the branch.
    if (type == ElementType::SVG ||
        (viewport != entt::null && registry.all_of<OffscreenBranchPlaceComponent>(ancestor))) {
      break;
    }
  }
  return viewport;
}

/// The nearest ancestor of \p entity whose view box applies to it, or \c entt::null. The lengths of
/// a pattern, mask, marker or clipPath itself use the view box around it like any other element;
/// its content does not use the `viewBox` of a `<symbol>` that it is defined in.
Entity ViewportAncestor(const Registry& registry, Entity entity) {
  const Entity parent = ParentInDocument(registry, entity);
  return parent != entt::null && IsSharedResource(registry, parent)
             ? ViewportAroundResource(registry, parent)
             : parent;
}

/// Replaces \p size with the `width` or `height` of a `<use>`. SVG 2 section 5.5: a negative value
/// is invalid and ignored. A negative `calc()` is clamped to zero instead. The length is resolved
/// here, because font-relative units refer to the font of the `<use>`, not to that of the element
/// it references.
void OverrideInstanceSize(Property<Lengthd>& size, const Property<Lengthd>& useSize,
                          const Box2d& viewBox, const FontMetrics& useFontMetrics,
                          Lengthd::Extent extent) {
  const std::optional<Lengthd> value = useSize.get();
  if (value && (value->hasMathExpr() || value->value >= 0.0)) {
    const double pixels = value->toPixels(viewBox, useFontMetrics, extent);
    size.substitute(Lengthd(std::max(pixels, 0.0), Lengthd::Unit::None));
  }
}

void ApplyUnparsedRootSizeProperties(const PropertyRegistry& props,
                                     SizedElementProperties& effective) {
  for (const auto& [name, property] : props.unparsedProperties) {
    if (name != "width" && name != "height") {
      continue;
    }
    std::ignore = ParseSizedCssProperty(effective, static_cast<std::string_view>(name), property,
                                        parser::PropertyParseBehavior::Default);
  }
}

SizedElementProperties EffectiveRootSizeProperties(Registry& registry, EntityHandle root,
                                                   bool allowMutation = true) {
  SizedElementProperties effective = PresentedSizedElementProperties(registry, root.entity());
  const ComputedStyleComponent* computedStyle = root.try_get<ComputedStyleComponent>();
  if (allowMutation && (!computedStyle || !computedStyle->properties())) {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    computedStyle = &StyleSystem().computeStyle(root, disabledSink);
  }
  if (computedStyle && computedStyle->properties()) {
    ApplyUnparsedRootSizeProperties(*computedStyle->properties(), effective);
  } else if (const auto* styleComp = root.try_get<StyleComponent>()) {
    ApplyUnparsedRootSizeProperties(styleComp->properties(), effective);
  }
  return effective;
}

bool RootSizeUsesFontMetricUnits(const SizedElementProperties& properties) {
  const auto usesMetrics = [](const Property<Lengthd>& property) {
    const std::optional<Lengthd> value = property.get();
    return value.has_value() && value->usesFontMetricUnit();
  };
  return usesMetrics(properties.width) || usesMetrics(properties.height);
}

FontMetrics ResolveRootSizingFontMetrics(Registry& registry, Entity root,
                                         const SizedElementProperties& properties,
                                         const Box2d& canvas, bool allowMutation) {
  const bool needsFontMetrics = RootSizeUsesFontMetricUnits(properties);
  if (!allowMutation && needsFontMetrics) {
    if (const auto* provider = registry.ctx().find<FontMetricsProvider>();
        provider && provider->resolveReadOnly) {
      return provider->resolveReadOnly(registry, root, canvas);
    }
  }
  return LayoutSystem::resolveFontMetrics(registry, root, canvas,
                                          allowMutation && needsFontMetrics);
}

Box2d GetViewBoxInternal(Registry& registry, Entity rootEntity, std::optional<Box2d> parentViewBox,
                         Entity currentEntity) {
  if (const auto* viewBoxComponent = registry.try_get<ComputedViewBoxComponent>(currentEntity)) {
    return viewBoxComponent->viewBox;
  }

  const auto* shadow = registry.try_get<ShadowEntityComponent>(currentEntity);
  const Entity lightEntity = shadow ? shadow->lightEntity : currentEntity;
  if (const std::optional<Box2d> presentedViewBox = PresentedViewBox(registry, lightEntity)) {
    return *presentedViewBox;
  }

  if (const auto* shadowSized =
          registry.try_get<ComputedShadowSizedElementComponent>(currentEntity)) {
    return Box2d::WithSize(shadowSized->bounds.size());
  }

  if (registry.all_of<ViewBoxComponent>(lightEntity) && lightEntity != rootEntity &&
      registry.all_of<SizedElementComponent>(lightEntity)) {
    const EntityHandle handle(registry, currentEntity);
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    const ComputedStyleComponent& computedStyle = StyleSystem().computeStyle(handle, disabledSink);

    const ComputedSizedElementComponent& computedSizedElement =
        LayoutSystem().createComputedSizedElementComponentWithStyle(
            handle, computedStyle,
            LayoutSystem::resolveFontMetrics(registry, currentEntity,
                                             parentViewBox.value_or(Box2d())),
            disabledSink);
    return computedSizedElement.bounds;
  }

  if (parentViewBox) {
    return parentViewBox.value();
  }

  // No viewBox found, use the document size.
  const Vector2i documentSize = LayoutSystem().calculateCanvasScaledDocumentSize(
      registry, LayoutSystem::InvalidSizeBehavior::ZeroSize);
  return Box2d(Vector2d::Zero(), documentSize);
}

/// Whether \p entity is an `image` or `foreignObject`, whose rectangle positions content in the
/// element's own user space instead of establishing a viewBox mapping for its children.
bool PlacesContentInUserSpace(EntityHandle entity) {
  return IsElementType(entity, ElementType::Image) ||
         IsElementType(entity, ElementType::ForeignObject);
}

bool LengthUsesViewBox(const Lengthd& length) {
  return length.usesPercentage() || length.usesViewportUnit();
}

/// Stores the size of the viewBox around \p useEntity in \ref ExternalUseInstanceContext if
/// \p shadowEntity is the root of an external instance.
void StoreViewBoxSizeAroundUse(LayoutSystem& layoutSystem, Registry& registry, Entity shadowEntity,
                               EntityHandle useEntity) {
  // A `<use>` has no instance if it refers to a `<use>` that is recursive or has no target.
  // \p shadowEntity is then null, also without a context.
  auto* context = registry.ctx().find<ExternalUseInstanceContext>();
  if (context && context->root == shadowEntity) {
    context->hostViewport = Box2d::WithSize(layoutSystem.getViewBox(useEntity).size());
  }
}

/// Whether \p handle uses a CSS layout box as its transform reference box (the outermost `<svg>`).
bool UsesCssLayoutBoxForTransform(EntityHandle handle) {
  const Entity rootEntity = handle.registry()->ctx().get<SVGDocumentContext>().rootEntity;
  return handle.entity() == rootEntity &&
         ExternalUseInstanceRoot(*handle.registry()) != handle.entity() &&
         handle.all_of<SizedElementComponent>() && !PlacesContentInUserSpace(handle);
}

/// Resolve the transform reference box from the registered provider, mapping `content-box` to
/// `fill-box` and `border-box` to `stroke-box`.
Box2d ResolveProviderTransformReferenceBox(Registry& registry, Entity entity,
                                           TransformBox transformBox) {
  const bool includeStroke =
      transformBox == TransformBox::StrokeBox || transformBox == TransformBox::BorderBox;
  if (const auto* provider = registry.ctx().find<TransformReferenceBoxProvider>();
      provider && provider->resolve) {
    if (const std::optional<Box2d> referenceBox =
            provider->resolve(registry, entity, includeStroke)) {
      return *referenceBox;
    }
  }
  return Box2d();
}

/// Whether the CSS transform or its origin depends on the nearest viewport/viewBox size.
bool TransformUsesViewBox(const CssTransform& raw, const TransformOrigin& originValue) {
  return raw.usesViewBox() ||
         (!raw.isEmpty() && (LengthUsesViewBox(originValue.x) || LengthUsesViewBox(originValue.y)));
}

/// Returns the entity whose viewport establishes the `view-box` reference box for \p handle.
EntityHandle NearestViewportEntity(EntityHandle handle) {
  const Entity ancestor = ViewportAncestor(*handle.registry(), handle.entity());
  return ancestor != entt::null ? EntityHandle(*handle.registry(), ancestor) : handle;
}

/// Returns the `view-box` reference size for \p handle's transform.
Vector2d TransformViewBoxSize(LayoutSystem& layoutSystem, EntityHandle handle) {
  if (const auto* externalInstance = ExternalUseInstance(*handle.registry());
      externalInstance != nullptr && handle.entity() == externalInstance->root) {
    return externalInstance->hostViewport.size();
  }
  return layoutSystem.getViewBox(NearestViewportEntity(handle)).size();
}

/// Resolve omitted dimensions without treating an SVG viewBox as its viewport size.
Vector2d DefaultSizedElementExtent(EntityHandle entity, const SizedElementProperties& properties,
                                   const Box2d& inheritedViewBox) {
  // `auto` resolves to zero for `foreignObject`, which never takes the size of its content. The
  // initial `width` and `height` of a `pattern` are zero, which disables it.
  if (IsElementType(entity, ElementType::ForeignObject) ||
      IsElementType(entity, ElementType::Pattern)) {
    return Vector2d::Zero();
  }

  Vector2d size = inheritedViewBox.size();
  if (const std::optional<Box2d> viewBox = PresentedViewBox(*entity.registry(), entity.entity())) {
    const bool isSvg = IsElementType(entity, ElementType::SVG);
    if (!isSvg && !properties.width.get() && !properties.height.get()) {
      size = viewBox->size();
    }
  }
  return size;
}

/// Apply authored dimensions only when the referenced element establishes a viewport.
Vector2d ApplySpecifiedDimensions(EntityHandle entity, const SizedElementProperties& properties,
                                  const Box2d& inheritedViewBox, FontMetrics fontMetrics,
                                  Vector2d size) {
  // A `<use>` sizes only a referenced viewport element. Offscreen shadow trees, such as the mask
  // content an element hosts, have no main branch and never change the host's own size.
  const ComputedShadowTreeComponent* shadowTree = entity.try_get<ComputedShadowTreeComponent>();
  const Entity mainLightRoot = shadowTree ? shadowTree->mainLightRoot() : Entity(entt::null);
  if (mainLightRoot == entt::null || entity.registry()->all_of<ViewBoxComponent>(mainLightRoot)) {
    if (const std::optional<Lengthd> width = properties.width.get()) {
      size.x = width->toPixels(inheritedViewBox, fontMetrics, Lengthd::Extent::X);
    }
    if (const std::optional<Lengthd> height = properties.height.get()) {
      size.y = height->toPixels(inheritedViewBox, fontMetrics, Lengthd::Extent::Y);
    }
  }
  return size;
}

constexpr double kDefaultImageWidth = 300.0;
constexpr double kDefaultImageHeight = 150.0;

struct IntrinsicImageDimensions {
  std::optional<double> width;
  std::optional<double> height;
  std::optional<double> aspectRatio;
};

std::optional<double> ResolveIntrinsicRootLength(const Property<Lengthd>& property,
                                                 Lengthd::Extent extent) {
  if (!IsDefiniteRootSize(property)) {
    return std::nullopt;
  }
  const double px = property.get()->toPixels(
      Box2d::WithSize(Vector2d(kDefaultImageWidth, kDefaultImageHeight)), FontMetrics(), extent);
  if (!std::isfinite(px) || px < 0.0) {
    return std::nullopt;
  }
  return px;
}

std::optional<double> ValidAspectRatio(double width, double height) {
  if (width <= 0.0 || height <= 0.0) {
    return std::nullopt;
  }
  const double ratio = width / height;
  if (!std::isfinite(ratio) || ratio <= 0.0) {
    return std::nullopt;
  }
  return ratio;
}

std::optional<double> ResolveSvgIntrinsicAspectRatio(EntityHandle root,
                                                     const IntrinsicImageDimensions& intrinsic) {
  if (intrinsic.width.has_value() && intrinsic.height.has_value()) {
    if (const std::optional<double> ratio = ValidAspectRatio(*intrinsic.width, *intrinsic.height)) {
      return ratio;
    }
  }
  if (const std::optional<Box2d> viewBox = PresentedViewBox(*root.registry(), root.entity())) {
    return ValidAspectRatio(viewBox->width(), viewBox->height());
  }
  return std::nullopt;
}

IntrinsicImageDimensions GetIntrinsicSvgImageDimensions(const SVGDocumentHandle& subDocument) {
  IntrinsicImageDimensions intrinsic;
  const DocumentReadAccess readAccess(*subDocument);
  Registry& subRegistry = subDocument->registry();
  const auto* docCtx = subRegistry.ctx().find<SVGDocumentContext>();
  if (docCtx == nullptr || !subRegistry.valid(docCtx->rootEntity)) {
    return intrinsic;
  }
  const EntityHandle root(subRegistry, docCtx->rootEntity);
  if (root.all_of<SizedElementComponent>()) {
    const SizedElementProperties properties =
        EffectiveRootSizeProperties(subRegistry, root, /*allowMutation=*/false);
    intrinsic.width = ResolveIntrinsicRootLength(properties.width, Lengthd::Extent::X);
    intrinsic.height = ResolveIntrinsicRootLength(properties.height, Lengthd::Extent::Y);
  }
  intrinsic.aspectRatio = ResolveSvgIntrinsicAspectRatio(root, intrinsic);
  return intrinsic;
}

std::optional<IntrinsicImageDimensions> GetIntrinsicImageDimensions(EntityHandle entity) {
  if (const auto maybeImageSize =
          entity.registry()->ctx().get<ResourceManagerContext>().getImageSize(entity)) {
    IntrinsicImageDimensions intrinsic;
    if (maybeImageSize->x > 0 && maybeImageSize->y > 0) {
      intrinsic.width = static_cast<double>(maybeImageSize->x);
      intrinsic.height = static_cast<double>(maybeImageSize->y);
      intrinsic.aspectRatio = *intrinsic.width / *intrinsic.height;
    }
    return intrinsic;
  }
  if (const auto* svgImage = entity.try_get<LoadedSVGImageComponent>();
      svgImage && svgImage->subDocument) {
    return GetIntrinsicSvgImageDimensions(svgImage->subDocument);
  }
  return std::nullopt;
}

/// Apply CSS Images 3 section 5.3.1 Default Sizing Algorithm when both `width` and `height` are
/// omitted on `<image>`.
Vector2d ResolveAutoImageExtent(const IntrinsicImageDimensions& intrinsic) {
  if (intrinsic.width.has_value() && intrinsic.height.has_value()) {
    return Vector2d(*intrinsic.width, *intrinsic.height);
  }
  if (intrinsic.width.has_value()) {
    const double height = intrinsic.aspectRatio.has_value()
                              ? (*intrinsic.width / *intrinsic.aspectRatio)
                              : kDefaultImageHeight;
    return Vector2d(*intrinsic.width, height);
  }
  if (intrinsic.height.has_value()) {
    const double width = intrinsic.aspectRatio.has_value()
                             ? (*intrinsic.height * *intrinsic.aspectRatio)
                             : kDefaultImageWidth;
    return Vector2d(width, *intrinsic.height);
  }
  if (intrinsic.aspectRatio.has_value()) {
    const double ratio = *intrinsic.aspectRatio;
    if (ratio >= kDefaultImageWidth / kDefaultImageHeight) {
      return Vector2d(kDefaultImageWidth, kDefaultImageWidth / ratio);
    }
    return Vector2d(kDefaultImageHeight * ratio, kDefaultImageHeight);
  }
  return Vector2d(kDefaultImageWidth, kDefaultImageHeight);
}

/// Apply SVG 2 sections 7.8 & 12.2 and CSS Images 3 Default Sizing Algorithm for `<image>`.
Vector2d ResolveIntrinsicImageExtent(EntityHandle entity, const SizedElementProperties& properties,
                                     const Box2d& inheritedViewBox, FontMetrics fontMetrics,
                                     Vector2d size) {
  const std::optional<IntrinsicImageDimensions> maybeIntrinsic =
      GetIntrinsicImageDimensions(entity);
  if (!maybeIntrinsic.has_value()) {
    return size;
  }
  const IntrinsicImageDimensions& intrinsic = *maybeIntrinsic;
  const std::optional<Lengthd> width = properties.width.get();
  const std::optional<Lengthd> height = properties.height.get();
  if (width && height) {
    return size;
  }
  if (!width && !height) {
    return ResolveAutoImageExtent(intrinsic);
  }
  if (!width) {
    const double specifiedHeight =
        height->toPixels(inheritedViewBox, fontMetrics, Lengthd::Extent::Y);
    const double resolvedWidth = intrinsic.aspectRatio.has_value()
                                     ? (specifiedHeight * *intrinsic.aspectRatio)
                                     : intrinsic.width.value_or(kDefaultImageWidth);
    return Vector2d(resolvedWidth, specifiedHeight);
  }
  const double specifiedWidth = width->toPixels(inheritedViewBox, fontMetrics, Lengthd::Extent::X);
  const double resolvedHeight = intrinsic.aspectRatio.has_value()
                                    ? (specifiedWidth / *intrinsic.aspectRatio)
                                    : intrinsic.height.value_or(kDefaultImageHeight);
  return Vector2d(specifiedWidth, resolvedHeight);
}

bool ClearSizedElementProperty(SizedElementProperties& properties, std::string_view name,
                               css::Specificity maxSpecificity) {
  const auto clearIfNotHigher = [maxSpecificity](Property<Lengthd>& property) {
    if (!property.isSpecified() || property.specificity <= maxSpecificity) {
      property.clear();
    }
  };
  if (name == "x") {
    clearIfNotHigher(properties.x);
  } else if (name == "y") {
    clearIfNotHigher(properties.y);
  } else if (name == "width") {
    clearIfNotHigher(properties.width);
  } else if (name == "height") {
    clearIfNotHigher(properties.height);
  } else {
    return false;
  }
  return true;
}

void DropCachedSizedElementLayout(EntityHandle handle) {
  handle.remove<ComputedSizedElementComponent>();
  handle.remove<ComputedShadowSizedElementComponent>();
  handle.remove<ComputedViewBoxComponent>();
}

}  // namespace

ParseResult<bool> ParseSizedElementPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params) {
  const SizedElementPresentationAttributeParseFn* parseFn = kProperties.find(name);
  if (parseFn != nullptr) {
    SizedElementProperties& properties = handle.get_or_emplace<SizedElementComponent>().properties;
    // Resetting a sized-element attribute (such as when `removeAttribute` clears `x`, `y`,
    // `width`, or `height`) clears the property back to NotSet unless a higher-specificity
    // C++ setter override is active.
    if (params.explicitState == PropertyState::ExplicitInitial &&
        (params.specificity == css::Specificity::FromABC(0, 0, 0) ||
         params.specificity == css::Specificity::Override())) {
      const bool cleared = ClearSizedElementProperty(properties, name, params.specificity);
      if (cleared) {
        DropCachedSizedElementLayout(handle);
      }
      return cleared;
    }
    auto maybeError = (*parseFn)(properties, params);
    if (maybeError) {
      return std::move(maybeError).value();
    } else {
      // Property found and parsed successfully.
      DropCachedSizedElementLayout(handle);
      return true;
    }
  }

  return false;
}

namespace {

const PropertyRegistry* TryComputedProperties(const Registry& registry, Entity entity) {
  if (entity == entt::null || !registry.valid(entity)) {
    return nullptr;
  }
  const auto* style = registry.try_get<ComputedStyleComponent>(entity);
  return (style && style->properties()) ? &*style->properties() : nullptr;
}

enum class FallbackLineHeightKind { Normal, Number, Length };

struct FallbackLineHeightValue {
  FallbackLineHeightKind kind = FallbackLineHeightKind::Normal;
  double px = 0.0;
  double multiplier = 1.2;
};

std::vector<Entity> FallbackLineage(const Registry& registry, Entity entity) {
  std::vector<Entity> lineage;
  const auto* docCtx = registry.ctx().find<SVGDocumentContext>();
  for (Entity current = entity; current != entt::null && registry.valid(current);) {
    lineage.push_back(current);
    if (docCtx && current == docCtx->rootEntity) {
      break;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    if (!tree || tree->parent() == current) {
      break;
    }
    current = tree->parent();
  }
  std::reverse(lineage.begin(), lineage.end());
  return lineage;
}

FallbackLineHeightValue ResolveInheritedFallbackLineHeight(
    const LineHeight& lh, double fontSizePx, std::size_t index,
    const std::vector<FallbackLineHeightValue>& resolved) {
  const std::size_t sourceIndex =
      lh.ancestorHops < index ? index - lh.ancestorHops : std::size_t{0};
  FallbackLineHeightValue value = resolved[sourceIndex];
  if (value.kind == FallbackLineHeightKind::Normal) {
    value.px = 1.2 * fontSizePx;
  } else if (value.kind == FallbackLineHeightKind::Number) {
    value.px = value.multiplier * fontSizePx;
  }
  return value;
}

FallbackLineHeightValue ResolveLocalFallbackLineHeight(const LineHeight& lh, double fontSizePx,
                                                       const Box2d& viewBox,
                                                       const FontMetrics& baseMetrics,
                                                       std::optional<double> parentLhPx,
                                                       std::optional<double> rootLhPx) {
  FontMetrics evalMetrics = baseMetrics;
  evalMetrics.fontSize = fontSizePx;
  evalMetrics.lhPx = parentLhPx;
  evalMetrics.rootLhPx = rootLhPx;
  FallbackLineHeightValue value;
  if (lh.isNumber()) {
    value.kind = FallbackLineHeightKind::Number;
    value.multiplier = lh.number.evaluate(viewBox, evalMetrics);
    value.px = value.multiplier * fontSizePx;
  } else if (lh.isLength()) {
    value.kind = FallbackLineHeightKind::Length;
    value.px = lh.length.toPixels(viewBox, evalMetrics, Lengthd::Extent::Y);
  } else {
    value.px = 1.2 * fontSizePx;
  }
  return value;
}

std::optional<double> ResolveFallbackLineHeight(const Registry& registry, Entity entity,
                                                const Box2d& viewBox,
                                                const FontMetrics& baseMetrics) {
  const std::vector<Entity> lineage = FallbackLineage(registry, entity);

  std::vector<FallbackLineHeightValue> resolved;
  resolved.reserve(lineage.size());
  std::optional<double> rootLhPx = baseMetrics.rootLhPx;
  for (std::size_t index = 0; index < lineage.size(); ++index) {
    const PropertyRegistry* props = TryComputedProperties(registry, lineage[index]);
    if (!props) {
      resolved.push_back({});
      continue;
    }
    const double fontSizePx = props->fontSize.get().value().value;
    if (!std::isfinite(fontSizePx) || fontSizePx < 0.0) {
      resolved.push_back({});
      continue;
    }
    const LineHeight lh = props->lineHeight.get().value();
    if (lh.ancestorHops > 0 && !resolved.empty()) {
      resolved.push_back(ResolveInheritedFallbackLineHeight(lh, fontSizePx, index, resolved));
    } else {
      const std::optional<double> parentLhPx = resolved.empty()
                                                   ? std::optional<double>(1.2 * fontSizePx)
                                                   : std::optional<double>(resolved.back().px);
      const std::optional<double> evalRootLhPx =
          index == 0 ? std::optional<double>(1.2 * fontSizePx) : rootLhPx;
      resolved.push_back(ResolveLocalFallbackLineHeight(lh, fontSizePx, viewBox, baseMetrics,
                                                        parentLhPx, evalRootLhPx));
    }
    if (index == 0) {
      rootLhPx = resolved.back().px;
    }
  }
  return resolved.empty() ? std::nullopt : std::optional<double>(resolved.back().px);
}

void ApplyStyleFontAndLineHeight(const Registry& registry, Entity entity,
                                 const PropertyRegistry& props, const Box2d& viewBox,
                                 FontMetrics& metrics, double& outFontSize,
                                 std::optional<double>& outLhPx) {
  const double fs = props.fontSize.get().value().value;
  if (!std::isfinite(fs) || fs < 0.0) {
    return;
  }
  outFontSize = fs;
  const LineHeight lh = props.lineHeight.get().value();
  if (lh.ancestorHops == 0 && lh.isNormal()) {
    outLhPx = 1.2 * fs;
    return;
  }
  if (lh.ancestorHops == 0 && lh.isNumber() && lh.number.isConstant()) {
    outLhPx = lh.number.constantValue * fs;
    return;
  }
  outLhPx = ResolveFallbackLineHeight(registry, entity, viewBox, metrics).value_or(1.2 * fs);
}

std::optional<Vector2d> ResolveFallbackViewportSize(const Registry& registry,
                                                    const Box2d& viewBox) {
  if (const auto automatic = StyleSystem::resolveAutomaticViewportSize(registry)) {
    return automatic;
  }
  if (!viewBox.isEmpty()) {
    return viewBox.size();
  }
  return std::nullopt;
}

void ApplyRootFallbackFontMetrics(const Registry& registry, const SVGDocumentContext* docCtx,
                                  const Box2d& viewBox, FontMetrics& metrics) {
  if (!docCtx) {
    return;
  }
  if (const auto* rootProps = TryComputedProperties(registry, docCtx->rootEntity)) {
    ApplyStyleFontAndLineHeight(registry, docCtx->rootEntity, *rootProps, viewBox, metrics,
                                metrics.rootFontSize, metrics.rootLhPx);
    const WritingMode rootWm = rootProps->writingMode.get().value();
    metrics.rootVerticalWritingMode =
        (rootWm == WritingMode::VerticalRl || rootWm == WritingMode::VerticalLr);
  }
}

}  // namespace

FontMetrics LayoutSystem::resolveFontMetrics(Registry& registry, Entity entity,
                                             const Box2d& viewBox, bool needsFontTableMetrics) {
  if (needsFontTableMetrics) {
    if (const auto* provider = registry.ctx().find<FontMetricsProvider>();
        provider && provider->resolve) {
      return provider->resolve(registry, entity, viewBox);
    }
  }
  FontMetrics metrics;
  const auto* docCtx = registry.ctx().find<SVGDocumentContext>();
  metrics.viewportSize = ResolveFallbackViewportSize(registry, viewBox);
  ApplyRootFallbackFontMetrics(registry, docCtx, viewBox, metrics);
  if (docCtx && entity == docCtx->rootEntity) {
    metrics.fontSize = metrics.rootFontSize;
    metrics.lhPx = metrics.rootLhPx;
  } else if (const auto* props = TryComputedProperties(registry, entity)) {
    ApplyStyleFontAndLineHeight(registry, entity, *props, viewBox, metrics, metrics.fontSize,
                                metrics.lhPx);
  }
  return metrics;
}

double LayoutSystem::resolveStrokeWidth(EntityHandle /*dataHandle*/, EntityHandle styleHandle,
                                        const Lengthd& strokeWidth) {
  const auto clampFiniteNonNegative = [](double resolved) {
    return (std::isfinite(resolved) && resolved < 0.0) ? 0.0 : resolved;
  };
  if (!strokeWidth.hasMathExpr()) {
    if (strokeWidth.unit == Lengthd::Unit::None || strokeWidth.unit == Lengthd::Unit::Px) {
      return clampFiniteNonNegative(strokeWidth.value);
    }
    if (strokeWidth.isAbsoluteSize()) {
      return clampFiniteNonNegative(
          strokeWidth.toPixels(Box2d(), FontMetrics{}, Lengthd::Extent::Mixed));
    }
  }
  const Box2d viewBox = LayoutSystem().getViewBox(styleHandle);
  if (!strokeWidth.hasMathExpr() && strokeWidth.unit == Lengthd::Unit::Percent) {
    return clampFiniteNonNegative(
        strokeWidth.toPixels(viewBox, FontMetrics{}, Lengthd::Extent::Mixed));
  }
  const FontMetrics fontMetrics = resolveFontMetrics(*styleHandle.registry(), styleHandle.entity(),
                                                     viewBox, strokeWidth.usesFontMetricUnit());
  return clampFiniteNonNegative(strokeWidth.toPixels(viewBox, fontMetrics, Lengthd::Extent::Mixed));
}

void LayoutSystem::preparePendingLayoutForPublicQuery(Registry& registry) {
  StyleSystem::preparePendingStylesForPublicQuery(registry);
  auto* state = registry.ctx().find<RenderTreeState>();
  if (!state || state->preRenderLayoutCurrent) {
    return;
  }
  discardComputedLayout(registry);
  state->preRenderLayoutCurrent = true;
}

void LayoutSystem::discardComputedLayout(Registry& registry) {
  registry.clear<ComputedSizedElementComponent>();
  registry.clear<ComputedLocalTransformComponent>();
  registry.clear<ComputedViewBoxComponent>();
  registry.clear<ComputedAbsoluteTransformComponent>();
}

std::optional<float> LayoutSystem::intrinsicAspectRatio(EntityHandle entity,
                                                        bool allowMutation) const {
  Registry& registry = *entity.registry();
  const SizedElementProperties properties =
      (registry.ctx().get<SVGDocumentContext>().rootEntity == entity.entity())
          ? EffectiveRootSizeProperties(registry, entity, allowMutation)
          : PresentedSizedElementProperties(registry, entity.entity());

  // Calculate the intrinsic aspect ratio per
  // https://svgwg.org/svg2-draft/coords.html#SizingSVGInCSS.

  // > 1. If the width and height sizing properties on the 'svg' element are both definite values:
  if (IsDefiniteRootSize(properties.width) && IsDefiniteRootSize(properties.height)) {
    const auto& ctx = registry.ctx().get<SVGDocumentContext>();
    const Box2d canvasMaxBounds = Box2d::WithSize(
        ctx.canvasSize.has_value() ? *ctx.canvasSize : Vector2i(kDefaultWidth, kDefaultHeight));
    const FontMetrics fontMetrics =
        resolveFontMetrics(registry, entity.entity(), canvasMaxBounds, allowMutation);
    const double width =
        properties.width.get()->toPixels(canvasMaxBounds, fontMetrics, Lengthd::Extent::X);
    const double height =
        properties.height.get()->toPixels(canvasMaxBounds, fontMetrics, Lengthd::Extent::Y);
    if (height > 0.0 && std::isfinite(width / height)) {
      return static_cast<float>(width / height);
    }
  }

  // > 2. If an SVG View is active:
  // > 3. If the 'viewBox' on the 'svg' element is correctly specified:
  // The presented viewBox is the one of the active view when that has one.
  if (const std::optional<Box2d> viewBox = PresentedViewBox(registry, entity.entity());
      viewBox && !viewBox->isEmpty()) {
    // > 1. let viewBox be the viewBox defined by the 'viewBox' attribute on the 'svg' element
    // > 2. return viewBox.width / viewBox.height
    return viewBox->size().x / viewBox->size().y;
  }

  // > 4. return null
  return std::nullopt;
}

Vector2i LayoutSystem::calculateDocumentSize(Registry& registry) const {
  return RoundSize(calculateRawDocumentSize(registry));
}

Box2d LayoutSystem::getViewBox(EntityHandle entity) {
  if (const auto* computedViewBox = entity.try_get<ComputedViewBoxComponent>()) {
    return computedViewBox->viewBox;
  }

  Registry& registry = *entity.registry();
  SmallVector<Entity, 8> parents;

  std::optional<Box2d> parentViewBox;

  // Traverse up through the parent list until we find the root or a previously computed viewBox.
  const auto* externalInstance = ExternalUseInstance(registry);
  for (Entity parent = entity; parent != entt::null; parent = ViewportAncestor(registry, parent)) {
    if (const auto* computedViewBox = registry.try_get<ComputedViewBoxComponent>(parent)) {
      parentViewBox = computedViewBox->viewBox;
      break;
    }

    parents.push_back(parent);
    if (externalInstance != nullptr && parent == externalInstance->root) {
      parentViewBox = externalInstance->hostViewport;
      break;
    }
  }

  assert(!parents.empty());

  // Now the parents list has parents in order from nearest -> root
  // Iterate from the end of the list to the start and cascade the viewBox.
  const Entity rootEntity = registry.ctx().get<SVGDocumentContext>().rootEntity;

  while (!parents.empty()) {
    Entity currentEntity = parents[parents.size() - 1];
    parents.pop_back();

    const Box2d currentViewBox =
        GetViewBoxInternal(registry, rootEntity, parentViewBox, currentEntity);
    registry.emplace<ComputedViewBoxComponent>(currentEntity, currentViewBox);

    parentViewBox = currentViewBox;
  }

  return parentViewBox.value();
}

Box2d LayoutSystem::getViewBoxAround(EntityHandle entity) {
  Registry& registry = *entity.registry();
  if (const auto* externalInstance = ExternalUseInstance(registry);
      externalInstance != nullptr && entity.entity() == externalInstance->root) {
    return externalInstance->hostViewport;
  }
  const Entity parent = ParentInDocument(registry, entity.entity());
  const Entity ancestor =
      parent != entt::null ? ViewportAroundResource(registry, parent) : entt::null;
  if (ancestor != entt::null) {
    return getViewBox(EntityHandle(registry, ancestor));
  }
  const Entity rootEntity = registry.ctx().get<SVGDocumentContext>().rootEntity;
  return getViewBox(EntityHandle(registry, rootEntity));
}

bool LayoutSystem::overridesViewBox(EntityHandle entity) const {
  return PresentedViewBox(*entity.registry(), entity.entity()).has_value();
}

static bool IsCleanRenderTreeForCachedCanvasSize(const Registry& registry) {
  const auto* state = registry.ctx().find<RenderTreeState>();
  if (!state || !state->hasBeenBuilt || state->hasUnrenderedChanges || state->needsFullRebuild ||
      state->needsFullStyleRecompute) {
    return false;
  }
  const auto dirtyView = registry.view<const DirtyFlagsComponent>();
  return dirtyView.begin() == dirtyView.end();
}

std::optional<Vector2i> LayoutSystem::cachedCanvasScaledDocumentSize(
    const Registry& registry) const {
  if (!IsCleanRenderTreeForCachedCanvasSize(registry)) {
    return std::nullopt;
  }
  const auto& ctx = registry.ctx().get<SVGDocumentContext>();
  const auto* computed = registry.try_get<ComputedSizedElementComponent>(ctx.rootEntity);
  if (!computed || computed->bounds.width() <= 0.0 || computed->bounds.height() <= 0.0) {
    return std::nullopt;
  }
  return RoundSize(computed->bounds.size());
}

bool LayoutSystem::rootSizeUsesFontMetricUnits(Registry& registry) const {
  const auto& ctx = registry.ctx().get<SVGDocumentContext>();
  const SizedElementProperties properties = EffectiveRootSizeProperties(
      registry, EntityHandle(registry, ctx.rootEntity), /*allowMutation=*/false);
  return RootSizeUsesFontMetricUnits(properties);
}

Vector2i LayoutSystem::calculateCanvasScaledDocumentSize(Registry& registry,
                                                         InvalidSizeBehavior behavior,
                                                         bool allowMutation) const {
  if (!allowMutation) {
    if (const auto cachedSize = cachedCanvasScaledDocumentSize(registry)) {
      return *cachedSize;
    }
  }
  const Vector2d documentSize = calculateRawDocumentSize(registry, allowMutation);
  const auto& ctx = registry.ctx().get<SVGDocumentContext>();

  std::optional<Vector2i> maybeCanvasSize = ctx.canvasSize;
  if (!std::isfinite(documentSize.x) || !std::isfinite(documentSize.y) || documentSize.x <= 0.0 ||
      documentSize.y <= 0.0) {
    if (behavior == InvalidSizeBehavior::ReturnDefault) {
      return maybeCanvasSize.value_or(Vector2i(kDefaultWidth, kDefaultHeight));
    } else {
      return Vector2i();
    }
  }

  if (!maybeCanvasSize) {
    if (documentSize.x <= kMaxDimension && documentSize.y <= kMaxDimension) {
      return RoundSize(documentSize);
    } else {
      const auto clampDimension = [](double dimension) {
        return std::min(kMaxDimension, RoundDimension(dimension));
      };
      maybeCanvasSize = Vector2i(clampDimension(documentSize.x), clampDimension(documentSize.y));
    }
  }

  Vector2d scale = Vector2d(maybeCanvasSize.value()) / documentSize;
  scale.x = scale.y = std::min(scale.x, scale.y);

  const Transform2d transform = Transform2d::Scale(scale);
  return RoundSize(transform.transformPosition(documentSize));
}

Transform2d LayoutSystem::getRawEntityFromParentTransform(EntityHandle entity) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const ComputedStyleComponent& style =
      components::StyleSystem().computeStyle(entity, disabledSink);

  const FontMetrics fontMetrics =
      resolveFontMetrics(*entity.registry(), entity.entity(), getViewBox(entity));
  const ComputedLocalTransformComponent& computedTransform =
      createComputedLocalTransformComponentWithStyle(entity, style, fontMetrics, disabledSink);

  return computedTransform.parentFromEntity;
}

namespace {

double ClampLayoutScalarToFinite(double value) {
  if (std::isnan(value)) {
    return 0.0;
  }
  return std::clamp(value, std::numeric_limits<double>::lowest(),
                    std::numeric_limits<double>::max());
}

bool IsFiniteLayoutTransform(const Transform2d& destFromSource) {
  return std::all_of(std::begin(destFromSource.data), std::end(destFromSource.data),
                     [](double value) { return std::isfinite(value); });
}

}  // namespace

std::optional<Transform2d> LayoutSystem::tryGetEntityFromParentTransform(EntityHandle entity) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const ComputedStyleComponent& style =
      components::StyleSystem().computeStyle(entity, disabledSink);

  const FontMetrics fontMetrics =
      resolveFontMetrics(*entity.registry(), entity.entity(), getViewBox(entity));
  const ComputedLocalTransformComponent& computedTransform =
      createComputedLocalTransformComponentWithStyle(entity, style, fontMetrics, disabledSink);
  if (!computedTransform.valid) {
    return std::nullopt;
  }

  // Apply the transform-origin pivot: translate the origin to (0,0), apply the element transform,
  // then translate back. Donner's `operator*` is left-first (`A * B` applies A, then B), so the
  // pivot-out translation `Translate(-origin)` must come first in the product and the pivot-back
  // `Translate(origin)` last - equivalent to the column-matrix product T(origin)*M*T(-origin).
  const Transform2d parentFromEntity = Transform2d::Translate(-computedTransform.transformOrigin) *
                                       computedTransform.parentFromEntity *
                                       Transform2d::Translate(computedTransform.transformOrigin);
  if (!IsFiniteLayoutTransform(parentFromEntity)) {
    return std::nullopt;
  }
  return parentFromEntity;
}

Transform2d LayoutSystem::getEntityFromParentTransform(EntityHandle entity) {
  return tryGetEntityFromParentTransform(entity).value_or(Transform2d::Scale(0.0, 0.0));
}

Transform2d LayoutSystem::getRootViewBoxTransform(Registry& registry) {
  EntityHandle rootEntity(registry, registry.ctx().get<SVGDocumentContext>().rootEntity);
  if (rootEntity.all_of<ComputedShadowSizedElementComponent>()) {
    // An external `<use>` references the root itself, which is then placed like a nested `<svg>`,
    // in the viewport that the `<use>` establishes.
    return getEntityContentFromEntityTransform(rootEntity);
  }
  if (rootEntity.all_of<SizedElementComponent>()) {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    const ComputedStyleComponent& computedStyle =
        StyleSystem().computeStyle(rootEntity, disabledSink);

    const FontMetrics fontMetrics = resolveFontMetrics(registry, rootEntity.entity(), Box2d());
    const ComputedSizedElementComponent& computedSizedElement =
        createComputedSizedElementComponentWithStyle(rootEntity, computedStyle, fontMetrics,
                                                     disabledSink);
    return elementContentFromViewBoxTransform(rootEntity, computedSizedElement);
  }
  return Transform2d();
}

std::optional<Transform2d> LayoutSystem::tryGetCanvasFromDocumentTransform(Registry& registry) {
  const auto& documentContext = registry.ctx().get<SVGDocumentContext>();
  EntityHandle rootEntity(registry, documentContext.rootEntity);
  const Transform2d rootFromDocument = getRootViewBoxTransform(registry);
  if (!IsFiniteLayoutTransform(rootFromDocument)) {
    return std::nullopt;
  }
  Transform2d unzoomedCanvasFromRoot;
  if (rootEntity.all_of<TransformComponent>()) {
    // SVG 2 section 8.6: `transform` on the outermost `<svg>` applies conceptually outside the
    // element, after its `viewBox` mapping. In left-first multiplication, `rootFromDocument` runs
    // first and the root element's own `unzoomedCanvasFromRoot` transform runs second.
    const std::optional<Transform2d> maybeUnzoomedCanvasFromRoot =
        tryGetEntityFromParentTransform(rootEntity);
    if (!maybeUnzoomedCanvasFromRoot.has_value()) {
      return std::nullopt;
    }
    unzoomedCanvasFromRoot = *maybeUnzoomedCanvasFromRoot;
  }

  // The zoom and pan of the document apply to the result, outside the root's own `transform`.
  const Transform2d canvasFromUnzoomedCanvas =
      Transform2d::Scale(documentContext.currentScale) *
      Transform2d::Translate(documentContext.currentTranslate);
  const Transform2d canvasFromDocument =
      rootFromDocument * unzoomedCanvasFromRoot * canvasFromUnzoomedCanvas;
  if (!IsFiniteLayoutTransform(canvasFromDocument)) {
    return std::nullopt;
  }
  return canvasFromDocument;
}

Transform2d LayoutSystem::getCanvasFromDocumentTransform(Registry& registry) {
  return tryGetCanvasFromDocumentTransform(registry).value_or(Transform2d::Scale(0.0, 0.0));
}

namespace {

Transform2d ComputeShadowEntityContentTransform(LayoutSystem& layoutSystem, EntityHandle entity,
                                                const ShadowEntityComponent& shadow) {
  const EntityHandle lightEntity(*entity.registry(), shadow.lightEntity);
  if (const auto* shadowComputed = entity.try_get<ComputedSizedElementComponent>();
      shadowComputed && lightEntity.all_of<SizedElementComponent>() &&
      lightEntity.entity() != entity.registry()->ctx().get<SVGDocumentContext>().rootEntity) {
    if (lightEntity.get<SizedElementComponent>().applyTranslationForUseElement) {
      return Transform2d::Translate(shadowComputed->bounds.topLeft);
    }
    return layoutSystem.elementContentFromViewBoxTransform(lightEntity, *shadowComputed);
  }
  // Descendants of a use instance carry their SVG geometry on the source element.
  // A nested svg still contributes its own viewport transform inside a referenced group.
  return layoutSystem.getEntityContentFromEntityTransform(lightEntity);
}

Transform2d ComputeShadowSizedInstanceTransform(
    LayoutSystem& layoutSystem, EntityHandle entity,
    const ComputedShadowSizedElementComponent& computedShadowSizedElement) {
  const auto* shadowEntity = entity.try_get<ShadowEntityComponent>();
  EntityHandle lightEntity(*entity.registry(),
                           shadowEntity ? shadowEntity->lightEntity : entity.entity());

  // If there is no viewBox there is no scaling, but the instance viewport's origin (the
  // `x`/`y` attributes on the referenced `<svg>`/`<symbol>`) still offsets the content.
  if (!layoutSystem.overridesViewBox(lightEntity)) {
    return Transform2d::Translate(computedShadowSizedElement.bounds.topLeft);
  }

  const PreserveAspectRatio preserveAspectRatio = GetPreserveAspectRatio(lightEntity);
  const Box2d viewBox = layoutSystem.getViewBox(lightEntity);
  const Transform2d elementContentFromViewBox =
      preserveAspectRatio.elementContentFromViewBoxTransform(computedShadowSizedElement.bounds,
                                                             viewBox);

  if (const auto symbolComponent =
          PresentedSymbolComponent(*lightEntity.registry(), lightEntity.entity())) {
    // refX/refY resolve against the symbol's viewBox; percentages (and the
    // left/center/right / top/center/bottom keywords, which the parser maps to percentages)
    // use the viewBox width/height as the basis.
    const FontMetrics fontMetrics =
        LayoutSystem::resolveFontMetrics(*entity.registry(), entity.entity(), viewBox);
    const double refXPixels =
        symbolComponent->refX.toPixels(viewBox, fontMetrics, Lengthd::Extent::X);
    const double refYPixels =
        symbolComponent->refY.toPixels(viewBox, fontMetrics, Lengthd::Extent::Y);
    return Transform2d::Translate(-refXPixels, -refYPixels) * elementContentFromViewBox;
  }
  return elementContentFromViewBox;
}

}  // namespace

Transform2d LayoutSystem::getEntityContentFromEntityTransform(EntityHandle entity) {
  // A `<use>` instance root may carry a ComputedShadowSizedElementComponent, the viewport the use
  // establishes for a referenced <symbol> or <svg>. Same-document instances are shadow tree roots;
  // an external instance root is the referenced element itself.
  if (const auto* computedShadowSizedElement =
          entity.try_get<ComputedShadowSizedElementComponent>();
      UTILS_PREDICT_FALSE(computedShadowSizedElement != nullptr)) {
    return ComputeShadowSizedInstanceTransform(*this, entity, *computedShadowSizedElement);
  } else if (const auto* shadow = entity.try_get<ShadowEntityComponent>()) {
    return ComputeShadowEntityContentTransform(*this, entity, *shadow);
  } else if (entity.all_of<SizedElementComponent>() &&
             entity.registry()->ctx().get<SVGDocumentContext>().rootEntity != entity.entity()) {
    const SizedElementComponent& sizedElement = entity.get<SizedElementComponent>();
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    if (sizedElement.applyTranslationForUseElement) {
      // A layout invalidation drops the computed size of a <use>; a query before the next render
      // recomputes it, as the branch below does for other sized elements.
      if (const auto* computed = entity.try_get<ComputedSizedElementComponent>()) {
        return Transform2d::Translate(computed->bounds.topLeft);
      }
      const ComputedStyleComponent& computedStyle =
          StyleSystem().computeStyle(entity, disabledSink);
      const FontMetrics fontMetrics =
          resolveFontMetrics(*entity.registry(), entity.entity(), Box2d());
      return Transform2d::Translate(createComputedSizedElementComponentWithStyle(
                                        entity, computedStyle, fontMetrics, disabledSink)
                                        .bounds.topLeft);
    }

    const ComputedStyleComponent& computedStyle = StyleSystem().computeStyle(entity, disabledSink);
    const FontMetrics fontMetrics =
        resolveFontMetrics(*entity.registry(), entity.entity(), Box2d());

    const ComputedSizedElementComponent& computedSizedElement =
        createComputedSizedElementComponentWithStyle(entity, computedStyle, fontMetrics,
                                                     disabledSink);
    const Transform2d viewBoxTransform =
        elementContentFromViewBoxTransform(entity, computedSizedElement);

    return viewBoxTransform;
  }

  return Transform2d();
}

void LayoutSystem::setRawEntityFromParentTransform(EntityHandle entity,
                                                   const Transform2d& parentFromEntity) {
  auto& component = entity.get_or_emplace<components::TransformComponent>();
  component.transform.set(CssTransform(parentFromEntity), css::Specificity::Override());

  invalidate(entity);
}

namespace {

bool CanWalkTransformParent(const Registry& registry, Entity parent, Entity rootEntity) {
  return parent != entt::null && parent != rootEntity &&
         registry.any_of<components::TransformComponent, components::ShadowEntityComponent>(parent);
}

Entity ResolveTransformLightEntity(const Registry& registry, Entity entity) {
  while (const auto* shadowEntity = registry.try_get<ShadowEntityComponent>(entity)) {
    entity = shadowEntity->lightEntity;
  }
  return entity;
}

}  // namespace

const ComputedAbsoluteTransformComponent& LayoutSystem::getAbsoluteTransformComponent(
    EntityHandle entity) {
  if (const auto* computedAbsoluteTransform =
          entity.try_get<ComputedAbsoluteTransformComponent>()) {
    return *computedAbsoluteTransform;
  }

  Registry& registry = *entity.registry();
  SmallVector<Entity, 8> parents;

  Transform2d worldFromParent;
  bool worldIsCanvas = true;
  bool valid = true;

  // Traverse up through the parent list until we find the root or a previously computed viewBox.
  // The outermost root `<svg>`'s own `transform` applies outside its `viewBox` mapping (SVG 2
  // section 8.6) and is folded into `getCanvasFromDocumentTransform`, so document/viewBox-space
  // absolute transforms stop before the root.
  const Entity rootEntity = registry.ctx().get<SVGDocumentContext>().rootEntity;
  for (Entity parent = entity; CanWalkTransformParent(registry, parent, rootEntity);
       parent = registry.get<donner::components::TreeComponent>(parent).parent()) {
    if (const auto* computedAbsoluteTransform =
            registry.try_get<ComputedAbsoluteTransformComponent>(parent)) {
      worldFromParent = computedAbsoluteTransform->worldFromEntity;
      worldIsCanvas = computedAbsoluteTransform->worldIsCanvas;
      valid = computedAbsoluteTransform->valid;
      break;
    }

    const Entity lightEntity = ResolveTransformLightEntity(registry, parent);

    if (const auto* renderingBehavior = registry.try_get<RenderingBehaviorComponent>(lightEntity);
        renderingBehavior && !renderingBehavior->inheritsParentTransform) {
      worldFromParent = Transform2d();
      worldIsCanvas = false;
      if (renderingBehavior->appliesSelfTransform) {
        parents.push_back(parent);
      }

      break;
    }

    parents.push_back(parent);
    // An external use instance is placed by its <use>, never by its ancestors in this document.
    if (parent == ExternalUseInstanceRoot(registry)) {
      worldFromParent = Transform2d();
      worldIsCanvas = false;
      break;
    }
  }

  if (parents.empty()) {
    return entity.emplace<ComputedAbsoluteTransformComponent>(worldFromParent, worldIsCanvas,
                                                              valid);
  }

  // Now the parents list has parents in order from nearest -> root
  // Iterate from the end of the list to the start and cascade the transform.
  cascadeAbsoluteTransforms(registry, parents, worldFromParent, worldIsCanvas, valid);

  return entity.get<ComputedAbsoluteTransformComponent>();
}

std::optional<Transform2d> LayoutSystem::tryCascadeAbsoluteTransform(
    EntityHandle entity, const Transform2d& worldFromParent) {
  const std::optional<Transform2d> maybeParentFromContent =
      tryGetEntityContentFromParentTransform(entity);
  if (!maybeParentFromContent.has_value()) {
    return std::nullopt;
  }
  const Transform2d candidateWorldFromEntity = *maybeParentFromContent * worldFromParent;
  if (!IsFiniteLayoutTransform(candidateWorldFromEntity)) {
    return std::nullopt;
  }
  return candidateWorldFromEntity;
}

void LayoutSystem::cascadeAbsoluteTransforms(Registry& registry, SmallVector<Entity, 8>& parents,
                                             Transform2d worldFromParent, bool worldIsCanvas,
                                             bool valid) {
  while (!parents.empty()) {
    EntityHandle currentHandle(registry, parents[parents.size() - 1]);
    parents.pop_back();

    const std::optional<Transform2d> maybeWorldFromEntity =
        valid ? tryCascadeAbsoluteTransform(currentHandle, worldFromParent) : std::nullopt;
    valid = maybeWorldFromEntity.has_value();
    const Transform2d worldFromEntity = maybeWorldFromEntity.value_or(Transform2d::Scale(0.0, 0.0));
    currentHandle.emplace<ComputedAbsoluteTransformComponent>(worldFromEntity, worldIsCanvas,
                                                              valid);

    worldFromParent = worldFromEntity;
  }
}

std::optional<Transform2d> LayoutSystem::tryGetEntityContentFromParentTransform(
    EntityHandle entity) {
  // Elements whose rendering behavior disables self-transform (e.g. `<symbol>` under SVG 1.1, where
  // a `transform` attribute is ignored) contribute only their viewport/content mapping. The light
  // entity carries the RenderingBehaviorComponent for shadow instances.
  Registry& registry = *entity.registry();
  Entity behaviorEntity = entity.entity();
  while (const auto* shadowEntity = registry.try_get<ShadowEntityComponent>(behaviorEntity)) {
    behaviorEntity = shadowEntity->lightEntity;
  }
  const auto* renderingBehavior = registry.try_get<RenderingBehaviorComponent>(behaviorEntity);
  Transform2d parentFromEntity;
  if (!renderingBehavior || renderingBehavior->appliesSelfTransform) {
    const std::optional<Transform2d> maybeParentFromEntity =
        tryGetEntityFromParentTransform(entity);
    if (!maybeParentFromEntity.has_value()) {
      return std::nullopt;
    }
    parentFromEntity = *maybeParentFromEntity;
  }
  const Transform2d parentFromContent =
      getEntityContentFromEntityTransform(entity) * parentFromEntity;
  if (!IsFiniteLayoutTransform(parentFromContent)) {
    return std::nullopt;
  }
  return parentFromContent;
}

Transform2d LayoutSystem::getEntityContentFromParentTransform(EntityHandle entity) {
  return tryGetEntityContentFromParentTransform(entity).value_or(Transform2d::Scale(0.0, 0.0));
}

Transform2d LayoutSystem::getEntityFromWorldTransform(EntityHandle entity) {
  return getAbsoluteTransformComponent(entity).worldFromEntity;
}

namespace {

/// Whether \p entity is the document root or one of its descendants.
bool IsConnectedToDocument(const Registry& registry, Entity entity) {
  const Entity rootEntity = registry.ctx().get<SVGDocumentContext>().rootEntity;
  for (Entity current = entity; current != entt::null;
       current = registry.get<donner::components::TreeComponent>(current).parent()) {
    if (current == rootEntity) {
      return true;
    }
  }
  return false;
}

/// \p destFromSource, or zero scale if it overflowed to a non-finite matrix.
Transform2d FiniteOrZeroScale(const Transform2d& destFromSource) {
  return IsFiniteLayoutTransform(destFromSource) ? destFromSource : Transform2d::Scale(0.0, 0.0);
}

/**
 * The parent-from-element transform that \p element contributes to its own or a descendant's CTM.
 *
 * @param layout Layout system computing the transform.
 * @param element Element in the document tree.
 * @param isQueried Whether \p element is the element whose CTM is being computed.
 * @return The transform, or std::nullopt if it overflowed to a non-finite matrix.
 */
std::optional<Transform2d> DocumentTreeStep(LayoutSystem& layout, EntityHandle element,
                                            bool isQueried) {
  const auto* type = element.try_get<ElementTypeComponent>();
  if (type == nullptr) {
    return layout.tryGetEntityContentFromParentTransform(element);
  }
  if (type->type() == ElementType::Symbol) {
    // A `symbol` in the document tree has no viewport size of its own.
    return Transform2d();
  }
  if (isQueried && type->type() == ElementType::Use) {
    // SVG 2 is ambiguous about whether a use element's x/y are part of its own matrix. Like
    // Chromium, leave them out: they are inside the use element's bounding box instead. Only the
    // queried element drops them; a use ancestor of non-rendered document-tree children keeps its
    // full content transform.
    return layout.tryGetEntityFromParentTransform(element);
  }
  return layout.tryGetEntityContentFromParentTransform(element);
}

/**
 * Compose the document-tree transforms from \p entity upward. A `symbol` in the document tree has
 * no viewport size of its own, so it contributes nothing.
 *
 * @param layout Layout system computing each element's transform.
 * @param entity Element entity in the document tree.
 * @param stopAtNearestViewport Stop after the nearest viewport-establishing ancestor instead of
 *   continuing to the canvas.
 * @return The ancestor-from-entity transform, or std::nullopt if \p entity is not connected to the
 * document root. A chain that overflows to a non-finite matrix is zero scale, as for absolute
 * transforms.
 */
std::optional<Transform2d> ComposeDocumentTreeTransform(LayoutSystem& layout, EntityHandle entity,
                                                        bool stopAtNearestViewport) {
  Registry& registry = *entity.registry();
  if (!IsConnectedToDocument(registry, entity.entity())) {
    return std::nullopt;
  }
  const Entity rootEntity = registry.ctx().get<SVGDocumentContext>().rootEntity;
  Transform2d ancestorFromEntity;
  for (Entity current = entity.entity(); current != rootEntity;
       current = registry.get<donner::components::TreeComponent>(current).parent()) {
    const auto* type = registry.try_get<ElementTypeComponent>(current);
    const std::optional<Transform2d> parentFromCurrent =
        DocumentTreeStep(layout, EntityHandle(registry, current), current == entity.entity());
    if (!parentFromCurrent) {
      return Transform2d::Scale(0.0, 0.0);
    }
    ancestorFromEntity = ancestorFromEntity * *parentFromCurrent;
    if (stopAtNearestViewport && current != entity.entity() && type != nullptr &&
        LayoutSystem::establishesViewport(type->type())) {
      return FiniteOrZeroScale(ancestorFromEntity);
    }
  }
  const std::optional<Transform2d> canvasFromDocument =
      layout.tryGetCanvasFromDocumentTransform(registry);
  return canvasFromDocument ? FiniteOrZeroScale(ancestorFromEntity * *canvasFromDocument)
                            : Transform2d::Scale(0.0, 0.0);
}

}  // namespace

bool LayoutSystem::establishesViewport(ElementType type) {
  // SVG 2 coords 8.8 lists `svg` and a `symbol` instanced by `use`. A document-tree `symbol` is
  // never the instance, so the spec does not cover it; like Chrome, treat it as a viewport too.
  // `foreignObject` and `image` establish CSS boxes, not SVG viewports.
  return type == ElementType::SVG || type == ElementType::Symbol;
}

std::optional<Transform2d> LayoutSystem::getNearestViewportFromEntityTransform(
    EntityHandle entity) {
  return ComposeDocumentTreeTransform(*this, entity, /*stopAtNearestViewport=*/true);
}

std::optional<Transform2d> LayoutSystem::getCanvasFromEntityTransform(EntityHandle entity) {
  return ComposeDocumentTreeTransform(*this, entity, /*stopAtNearestViewport=*/false);
}

void LayoutSystem::invalidateAbsoluteTransforms(EntityHandle entity) {
  Registry& registry = *entity.registry();
  std::vector<Entity> stack{entity.entity()};
  while (!stack.empty()) {
    const Entity current = stack.back();
    stack.pop_back();
    registry.remove<ComputedAbsoluteTransformComponent>(current);
    for (Entity child = registry.get<donner::components::TreeComponent>(current).firstChild();
         child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      stack.push_back(child);
    }
  }
}

void LayoutSystem::invalidate(EntityHandle entity, bool viewportChanged) {
  entity.remove<components::ComputedLocalTransformComponent>();
  entity.remove<components::ComputedAbsoluteTransformComponent>();
  entity.remove<components::ComputedSizedElementComponent>();
  entity.remove<components::ComputedShadowSizedElementComponent>();
  entity.remove<components::ComputedViewBoxComponent>();

  // `ComputedAbsoluteTransformComponent` is a cascaded value - parent
  // transform × local transform. When this entity's local transform
  // changes, every descendant's cached absolute is stale. Walk the DOM
  // subtree and clear them too.
  //
  // `getAbsoluteTransformComponent` early-returns any cached value (see
  // the first branch in that function) before walking up to find a
  // fresher parent, so a stale descendant cache hides the fresh parent
  // unless we drop it here. The symptom was: dragging a plain `<g>` by
  // +Δ moved the group's own RIC transform but left its children
  // painting at their pre-drag positions on the first post-demote
  // render. See compositor golden
  // `TwoPhaseDragOfPlainGroupMovesChildren`.
  Registry& registry = *entity.registry();
  std::vector<Entity> descendantStack;
  if (const auto* tree = entity.try_get<donner::components::TreeComponent>()) {
    for (Entity child = tree->firstChild(); child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      descendantStack.push_back(child);
    }
  }
  while (!descendantStack.empty()) {
    const Entity e = descendantStack.back();
    descendantStack.pop_back();
    EntityHandle handle(registry, e);
    handle.remove<components::ComputedAbsoluteTransformComponent>();
    if (viewportChanged) {
      handle.remove<components::ComputedViewBoxComponent>();
      handle.remove<components::ComputedSizedElementComponent>();
      handle.remove<components::ComputedShadowSizedElementComponent>();
      handle.remove<components::ComputedLocalTransformComponent>();
    }
    if (const auto* childTree = handle.try_get<donner::components::TreeComponent>()) {
      for (Entity grandchild = childTree->firstChild(); grandchild != entt::null;
           grandchild = registry.get<donner::components::TreeComponent>(grandchild).nextSibling()) {
        descendantStack.push_back(grandchild);
      }
    }
  }

  // Mark the entity as dirty so that the render tree is rebuilt on the next
  // prepareDocumentForRendering call.  Without this, the render tree fast-path
  // check in instantiateRenderTree skips recomputation because nothing sets
  // DirtyFlagsComponent or needsFullRebuild after the compositor clears them.
  entity.get_or_emplace<components::DirtyFlagsComponent>().mark(
      components::DirtyFlagsComponent::Layout | components::DirtyFlagsComponent::Transform |
      components::DirtyFlagsComponent::WorldTransform);

  if (const auto* context = registry.ctx().find<SVGDocumentContext>();
      context && context->rootEntity != entity.entity() &&
      ViewOverridingRoot(registry, context->rootEntity) == entity.entity()) {
    invalidateCanvasTransform(registry);
  }
}

void LayoutSystem::invalidateCanvasTransform(Registry& registry) {
  invalidate(EntityHandle(registry, registry.ctx().get<SVGDocumentContext>().rootEntity),
             /*viewportChanged=*/true);
  // Everything on the canvas moves or scales, which the dirty flags of the root do not say.
  if (auto* renderState = registry.ctx().find<RenderTreeState>()) {
    renderState->needsFullRebuild = true;
  }
}

Transform2d LayoutSystem::elementContentFromViewBoxTransform(
    EntityHandle entity, const ComputedSizedElementComponent& computedSizedElement) const {
  const PreserveAspectRatio& preserveAspectRatio = GetPreserveAspectRatio(entity);
  // If this entity also has a viewBox, it defines a viewport.
  if (entity.any_of<ViewBoxComponent, AnimatedViewBoxComponent>()) {
    return preserveAspectRatio.elementContentFromViewBoxTransform(
        computedSizedElement.bounds, PresentedViewBox(*entity.registry(), entity.entity()));
  } else if (PlacesContentInUserSpace(entity)) {
    // Images compute their transform based on the image's intrinsic size, not the viewBox, and
    // foreignObject content is not rendered.
    // TODO: This should be based on the image's intrinsic size; move this transform computation
    // into layout rather than leaving it in the renderer.
    return Transform2d();
  } else {
    // This branch is hit for <use> elements.
    return preserveAspectRatio.elementContentFromViewBoxTransform(
        computedSizedElement.bounds, computedSizedElement.inheritedViewBox);
  }
}

namespace {

bool SizedElementUsesFontMetrics(const SizedElementProperties& props) {
  return (props.x.get().has_value() && props.x.get()->usesFontMetricUnit()) ||
         (props.y.get().has_value() && props.y.get()->usesFontMetricUnit()) ||
         (props.width.get().has_value() && props.width.get()->usesFontMetricUnit()) ||
         (props.height.get().has_value() && props.height.get()->usesFontMetricUnit());
}

bool SizedElementUsesFontMetrics(const SizedElementProperties& props,
                                 const ComputedStyleComponent& style) {
  return (style.properties() && !style.properties()->unparsedProperties.empty()) ||
         SizedElementUsesFontMetrics(props);
}

bool TransformUsesFontMetrics(const TransformComponent& transform,
                              const ComputedStyleComponent& style) {
  if (transform.transform.isSpecified()) {
    return true;
  }
  if (!style.properties()) {
    return false;
  }
  if (style.properties()->unparsedProperties.contains(RcString("transform"))) {
    return true;
  }
  const TransformOrigin origin = style.properties()->transformOrigin.get().value();
  return origin.x.usesFontMetricUnit() || origin.y.usesFontMetricUnit();
}

/// Sizes \p entity, a copy in a shadow tree, unless it is an instance that a `<use>` sizes.
void SizeShadowElement(LayoutSystem& layoutSystem, Registry& registry, Entity entity,
                       ParseWarningSink& warningSink) {
  const auto* shadow = registry.try_get<ShadowEntityComponent>(entity);
  const auto* style = registry.try_get<ComputedStyleComponent>(entity);
  if (!shadow || !style || !style->properties() ||
      registry.all_of<ComputedShadowSizedElementComponent>(entity) ||
      !registry.all_of<SizedElementComponent>(shadow->lightEntity)) {
    return;
  }
  const FontMetrics fontMetrics = LayoutSystem::resolveFontMetrics(
      registry, entity, Box2d(),
      SizedElementUsesFontMetrics(PresentedSizedElementProperties(registry, shadow->lightEntity),
                                  *style));
  layoutSystem.createComputedSizedElementComponentWithStyle(EntityHandle(registry, entity), *style,
                                                            fontMetrics, warningSink);
}

/// Size the `<use>` instances again. They were first sized when their shadow trees were created,
/// which can be before the fonts are loaded and is always before the instances have styles. The
/// content of all shadow trees follows, because its percentages can refer to one of these.
void SizeShadowTrees(LayoutSystem& layoutSystem, Registry& registry,
                     ParseWarningSink& warningSink) {
  for (const auto& [entity, root, shadow, sized] :
       registry
           .view<ShadowTreeRootComponent, ShadowEntityComponent,
                 ComputedShadowSizedElementComponent>()
           .each()) {
    layoutSystem.createShadowSizedElementComponent(
        registry, entity, EntityHandle(registry, root.sourceEntity), shadow.lightEntity,
        ShadowBranchType::Main, warningSink);
  }
  for (const auto& [host, tree] : registry.view<ComputedShadowTreeComponent>().each()) {
    if (tree.mainBranch) {
      layoutSystem.sizeNestedUseInstances(registry, tree.mainBranch->shadowEntities, warningSink);
    }
    for (const auto& branch : tree.branches) {
      // A `<feImage>` branch is sized when the renderer creates it.
      if (branch.branchType != ShadowBranchType::OffscreenFeImage) {
        layoutSystem.sizeNestedUseInstances(registry, branch.shadowEntities, warningSink);
      }
    }
  }
}

}  // namespace

void LayoutSystem::instantiateAllComputedComponents(Registry& registry,
                                                    ParseWarningSink& warningSink) {
  OwnerMeasuredViewportScope measuredViewportScope(registry);
  registry.clear<ComputedAbsoluteTransformComponent>();
  // Building the shadow trees looked up view boxes before the instances around them had a size, and
  // a style edit limited to some elements can change a viewport without discarding it.
  registry.clear<ComputedViewBoxComponent>();

  const Entity rootEntity = registry.ctx().get<SVGDocumentContext>().rootEntity;
  if (registry.all_of<SizedElementComponent, ComputedStyleComponent>(rootEntity)) {
    const EntityHandle root(registry, rootEntity);
    const auto& style = registry.get<ComputedStyleComponent>(rootEntity);
    const FontMetrics metrics = resolveFontMetrics(
        registry, rootEntity, Box2d(),
        SizedElementUsesFontMetrics(PresentedSizedElementProperties(registry, rootEntity), style));
    const auto& measured =
        createComputedSizedElementComponentWithStyle(root, style, metrics, warningSink);
    registry.ctx().insert_or_assign<OwnerMeasuredViewportContext>(
        OwnerMeasuredViewportContext{measured.bounds.size()});
    StyleSystem::recomputeViewportFontSizes(registry, measured.bounds.size(), warningSink);
  }

  for (auto view = registry.view<SizedElementComponent, ComputedStyleComponent>();
       auto entity : view) {
    const auto& style = view.get<ComputedStyleComponent>(entity);
    const EntityHandle handle(registry, entity);
    const FontMetrics fontMetrics = resolveFontMetrics(
        registry, entity, Box2d(),
        SizedElementUsesFontMetrics(PresentedSizedElementProperties(registry, entity), style));
    createComputedSizedElementComponentWithStyle(handle, style, fontMetrics, warningSink);
  }

  SizeShadowTrees(*this, registry, warningSink);

  for (auto view = registry.view<TransformComponent, ComputedStyleComponent>();
       auto entity : view) {
    auto [transform, style] = view.get(entity);
    const EntityHandle handle(registry, entity);
    const FontMetrics fontMetrics =
        resolveFontMetrics(registry, entity, Box2d(), TransformUsesFontMetrics(transform, style));
    createComputedLocalTransformComponentWithStyle(handle, style, fontMetrics, warningSink);
  }

  // Now traverse the tree from the root down and compute values that inherit from the parent.
  // TODO(jwmcglynn): Also calculate the absolute transform
  SmallVector<Entity, 16> stack;
  stack.push_back(rootEntity);

  while (!stack.empty()) {
    const Entity current = stack[stack.size() - 1];
    stack.pop_back();

    std::ignore = getViewBox(EntityHandle(registry, current));
    for (Entity child = registry.get<donner::components::TreeComponent>(current).firstChild();
         child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      stack.push_back(child);
    }
  }
}

void LayoutSystem::recomputeBoxDependentTransforms(Registry& registry,
                                                   ParseWarningSink& warningSink) {
  SmallVector<Entity, 8> boxDependentEntities;
  const auto collectIfBoxDependent = [&](Entity entity, const ComputedStyleComponent& style) {
    if (!style.properties() ||
        style.properties()->transformBox.get().value() == TransformBox::ViewBox) {
      return;
    }
    const EntityHandle handle(registry, entity);
    if (UsesCssLayoutBoxForTransform(handle)) {
      return;
    }
    boxDependentEntities.push_back(entity);
  };

  for (auto view = registry.view<TransformComponent, ComputedStyleComponent>();
       auto entity : view) {
    collectIfBoxDependent(entity, view.get<ComputedStyleComponent>(entity));
  }
  for (auto view = registry.view<ShadowEntityComponent, ComputedStyleComponent>();
       auto entity : view) {
    if (!registry.all_of<TransformComponent>(entity)) {
      collectIfBoxDependent(entity, view.get<ComputedStyleComponent>(entity));
    }
  }

  if (boxDependentEntities.empty()) {
    return;
  }

  registry.clear<ComputedAbsoluteTransformComponent>();
  for (const Entity entity : boxDependentEntities) {
    const EntityHandle handle(registry, entity);
    const auto& style = registry.get<ComputedStyleComponent>(entity);
    const auto* transform = registry.try_get<TransformComponent>(entity);
    const bool needsFontMetrics = transform ? TransformUsesFontMetrics(*transform, style) : true;
    const FontMetrics fontMetrics = resolveFontMetrics(registry, entity, Box2d(), needsFontMetrics);
    createComputedLocalTransformComponentWithStyle(handle, style, fontMetrics, warningSink);
  }
}

void LayoutSystem::recomputeInvalidatedLayout(EntityHandle entity, ParseWarningSink& warningSink) {
  const auto& style = entity.get<ComputedStyleComponent>();
  const FontMetrics fontMetrics = resolveFontMetrics(*entity.registry(), entity.entity(), Box2d());
  // An instance has its own computed size, and the size properties of the element it was made from.
  const auto* shadow = entity.try_get<ShadowEntityComponent>();
  const Entity sizeSource = shadow ? shadow->lightEntity : entity.entity();
  if (entity.registry()->all_of<SizedElementComponent>(sizeSource)) {
    createComputedSizedElementComponentWithStyle(entity, style, fontMetrics, warningSink);
  }
  if (entity.all_of<TransformComponent>()) {
    createComputedLocalTransformComponentWithStyle(entity, style, fontMetrics, warningSink);
  }
  invalidateAbsoluteTransforms(entity);
  std::ignore = getViewBox(entity);
}

SizedElementProperties LayoutSystem::resolveSizeProperties(
    const SizedElementProperties& sizeProperties,
    const std::map<RcString, parser::UnparsedProperty>& unparsedProperties,
    ParseWarningSink& warningSink) {
  SizedElementProperties result = sizeProperties;
  ApplyUnparsedProperties(std::nullopt, result, unparsedProperties, warningSink);
  return result;
}

SizedElementProperties LayoutSystem::resolveSizeProperties(
    EntityHandle entity, const SizedElementProperties& sizeProperties,
    const std::map<RcString, parser::UnparsedProperty>& unparsedProperties,
    ParseWarningSink& warningSink) {
  SizedElementProperties result = sizeProperties;
  ApplyUnparsedProperties(entity, result, unparsedProperties, warningSink);
  return result;
}

SizedElementProperties LayoutSystem::resolveRootSizeProperties(Registry& registry,
                                                               bool allowMutation) const {
  const Entity rootEntity = registry.ctx().get<SVGDocumentContext>().rootEntity;
  return EffectiveRootSizeProperties(registry, EntityHandle(registry, rootEntity), allowMutation);
}

// Evaluates SizedElementProperties and returns the resulting bounds.
Box2d LayoutSystem::computeSizeProperties(
    EntityHandle entity, const SizedElementProperties& sizeProperties,
    const std::map<RcString, parser::UnparsedProperty>& unparsedProperties, const Box2d& viewBox,
    FontMetrics fontMetrics, ParseWarningSink& warningSink) {
  const auto properties =
      resolveSizeProperties(entity, sizeProperties, unparsedProperties, warningSink);
  return calculateSizedElementBounds(entity, properties, viewBox, fontMetrics);
}

// Creates a ComputedSizedElementComponent for the linked entity, using precomputed style
// information.
const ComputedSizedElementComponent& LayoutSystem::createComputedSizedElementComponentWithStyle(
    EntityHandle entity, const ComputedStyleComponent& style, FontMetrics fontMetrics,
    ParseWarningSink& warningSink) {
  EntityHandle lightEntity = entity;
  if (const auto* shadow = entity.try_get<ShadowEntityComponent>()) {
    lightEntity = EntityHandle(*entity.registry(), shadow->lightEntity);
  }
  const Entity rootEntity = entity.registry()->ctx().get<SVGDocumentContext>().rootEntity;
  const Entity ancestor = ViewportAncestor(*entity.registry(), entity.entity());
  Box2d viewBox;
  if (const auto* externalInstance = ExternalUseInstance(*entity.registry());
      externalInstance != nullptr && entity.entity() == externalInstance->root) {
    viewBox = externalInstance->hostViewport;
  } else if (ancestor != entt::null) {
    viewBox = getViewBox(EntityHandle(*entity.registry(), ancestor));
  } else if (entity.entity() != rootEntity) {
    // An element outside the document tree resolves against the document viewport instead of
    // recursing back into getViewBox(entity).
    viewBox = getViewBox(EntityHandle(*entity.registry(), rootEntity));
  } else {
    viewBox = getViewBox(entity);
  }

  const Box2d bounds = computeSizeProperties(
      lightEntity, PresentedSizedElementProperties(*entity.registry(), lightEntity.entity()),
      style.properties()->unparsedProperties, viewBox, fontMetrics, warningSink);
  return entity.emplace_or_replace<ComputedSizedElementComponent>(bounds, viewBox);
}

Property<CssTransform> LayoutSystem::resolveCssTransform(EntityHandle lightEntity,
                                                         const ComputedStyleComponent& style,
                                                         ParseWarningSink& warningSink) {
  // Work on a local copy so CSS `transform` rules never mutate the authored TransformComponent
  // on the light-tree element or contaminate sibling `<use>` shadow instances.
  TransformComponent effectiveTransform;
  // An instance keeps its link to a destroyed light element until the shadow tree is rebuilt.
  if (const auto* authored = lightEntity.try_get<TransformComponent>()) {
    effectiveTransform = *authored;
  }

  // TODO(jwmcglynn): This should avoid recomputing the transform each request.
  const auto& properties = style.properties()->unparsedProperties;
  if (auto it = properties.find("transform"); it != properties.end()) {
    const parser::UnparsedProperty& property = it->second;
    const auto params = DeferredTransformParams(property);

    auto maybeError = Parse(
        params,
        [&](const parser::PropertyParseFnParams& input) -> ParseResult<CssTransform> {
          const auto components = input.components();
          auto result = parser::CssTransformParser::Parse(components);
          if (result.hasError() && property.variableFromPresentation) {
            if (const auto svg = ParseSvgTransformTokens(components)) {
              return CssTransform(*svg);
            }
          }
          return result;
        },
        &effectiveTransform.transform);

    if (maybeError) {
      warningSink.add(std::move(maybeError.value()));
    }
  }

  return effectiveTransform.transform;
}

const ComputedLocalTransformComponent& LayoutSystem::createComputedLocalTransformComponentWithStyle(
    EntityHandle handle, const ComputedStyleComponent& style, const FontMetrics& fontMetrics,
    ParseWarningSink& warningSink) {
  EntityHandle lightEntity = handle;
  if (const auto* shadowComponent = lightEntity.try_get<ShadowEntityComponent>()) {
    lightEntity = EntityHandle(*handle.registry(), shadowComponent->lightEntity);
  }

  const Property<CssTransform> effectiveTransform =
      resolveCssTransform(lightEntity, style, warningSink);

  auto& computedTransform = handle.get_or_emplace<ComputedLocalTransformComponent>();
  if (const auto* raw = effectiveTransform.getStoredValue()) {
    computedTransform.rawCssTransform = *raw;
    const TransformOrigin originValue = style.properties()->transformOrigin.get().value();
    const TransformBox transformBox = style.properties()->transformBox.get().value();

    // Resolve the reference box per CSS Transforms 1 section 4.
    Box2d bounds;
    if (UsesCssLayoutBoxForTransform(handle)) {
      // The outermost <svg> has a CSS layout box; compute its bounds.
      const ComputedSizedElementComponent& sizedElement =
          createComputedSizedElementComponentWithStyle(handle, style, fontMetrics, warningSink);
      bounds = sizedElement.bounds;
    } else if (transformBox == TransformBox::ViewBox) {
      // For non-root SVG elements (including <use> and nested <svg>), the view-box reference box
      // sits at user-space (0, 0) with the size of the nearest SVG viewport (or the host `<use>`
      // viewport for an externally instanced root).
      bounds = Box2d::WithSize(TransformViewBoxSize(*this, handle));
    } else {
      bounds =
          ResolveProviderTransformReferenceBox(*handle.registry(), handle.entity(), transformBox);
    }

    // Percentages are resolved against the size of the bounding box.
    const Box2d percentageBox = Box2d::WithSize(bounds.size());

    Vector2d originOffset(ClampLayoutScalarToFinite(originValue.x.toPixels(
                              percentageBox, fontMetrics, Lengthd::Extent::X)),
                          ClampLayoutScalarToFinite(originValue.y.toPixels(
                              percentageBox, fontMetrics, Lengthd::Extent::Y)));

    // The final origin is the top-left of the bounds plus the computed offset.
    const Vector2d absoluteOrigin(ClampLayoutScalarToFinite(bounds.topLeft.x + originOffset.x),
                                  ClampLayoutScalarToFinite(bounds.topLeft.y + originOffset.y));
    computedTransform.transformOrigin = absoluteOrigin;
    computedTransform.usesViewBox =
        transformBox == TransformBox::ViewBox && TransformUsesViewBox(*raw, originValue);

    // The transform itself is also computed relative to the element's bounding box.
    if (const std::optional<Transform2d> maybeParentFromEntity =
            raw->tryCompute(percentageBox, fontMetrics)) {
      computedTransform.parentFromEntity = *maybeParentFromEntity;
      computedTransform.valid = true;
    } else {
      computedTransform.parentFromEntity = Transform2d::Scale(0.0, 0.0);
      computedTransform.valid = false;
    }
  } else {
    computedTransform = {};
  }

  return computedTransform;
}

std::optional<Box2d> LayoutSystem::clipRect(EntityHandle handle) const {
  // Check for shadow sized element component
  if (const auto* shadowSizedElement = handle.try_get<ComputedShadowSizedElementComponent>()) {
    return shadowSizedElement->bounds;
  }

  if (const auto* shadow = handle.try_get<ShadowEntityComponent>()) {
    if (handle.registry()->all_of<ViewBoxComponent>(shadow->lightEntity)) {
      if (const auto* sizedElement = handle.try_get<ComputedSizedElementComponent>()) {
        return sizedElement->bounds;
      }
    }
    return clipRect(EntityHandle(*handle.registry(), shadow->lightEntity));
  }

  // Check for regular sized element component
  if (handle.all_of<ViewBoxComponent>()) {
    if (const auto* sizedElement = handle.try_get<ComputedSizedElementComponent>()) {
      return sizedElement->bounds;
    }
  }

  return std::nullopt;
}

Box2d LayoutSystem::calculateSizedElementBounds(EntityHandle entity,
                                                const SizedElementProperties& properties,
                                                const Box2d& inheritedViewBox,
                                                FontMetrics fontMetrics) {
  Registry& registry = *entity.registry();
  if (entity.all_of<ViewBoxComponent>() &&
      registry.ctx().get<SVGDocumentContext>().rootEntity == entity.entity()) {
    const Vector2i documentSize =
        calculateCanvasScaledDocumentSize(registry, InvalidSizeBehavior::ZeroSize);
    return Box2d(Vector2d(), documentSize);
  }

  Vector2d size =
      ApplySpecifiedDimensions(entity, properties, inheritedViewBox, fontMetrics,
                               DefaultSizedElementExtent(entity, properties, inheritedViewBox));
  const Vector2d origin(
      properties.x.get().value().toPixels(inheritedViewBox, fontMetrics, Lengthd::Extent::X),
      properties.y.get().value().toPixels(inheritedViewBox, fontMetrics, Lengthd::Extent::Y));
  if (registry.all_of<ImageComponent>(entity)) {
    size = ResolveIntrinsicImageExtent(entity, properties, inheritedViewBox, fontMetrics, size);
  } else if (IsElementType(entity, ElementType::ForeignObject)) {
    // A negative width or height is invalid, so it computes to `auto`, which is zero here.
    size = Vector2d(std::max(size.x, 0.0), std::max(size.y, 0.0));
  } else if (registry.all_of<MaskComponent>(entity)) {
    // The bounds of a shadow entity are determined by the light entity.
    return Box2d(origin, origin + size);
  }
  return Box2d(origin, origin + size);
}

Vector2d LayoutSystem::calculateRawDocumentSize(Registry& registry, bool allowMutation) const {
  const auto& ctx = registry.ctx().get<SVGDocumentContext>();
  const EntityHandle root(registry, ctx.rootEntity);
  const SizedElementProperties properties =
      EffectiveRootSizeProperties(registry, root, allowMutation);

  const std::optional<Vector2i> maybeCanvasSize = ctx.canvasSize;
  const Box2d canvasMaxBounds = Box2d::WithSize(
      maybeCanvasSize.has_value() ? *maybeCanvasSize : Vector2i(kDefaultWidth, kDefaultHeight));
  const FontMetrics rootFontMetrics = ResolveRootSizingFontMetrics(
      registry, ctx.rootEntity, properties, canvasMaxBounds, allowMutation);

  // Determine the document size based on the CSS Default Sizing Algorithm:
  // https://www.w3.org/TR/css-images-3/#default-sizing-algorithm

  // > If the specified size is a definite width and height, the concrete object size is given that
  // > width and height.
  const PreserveAspectRatio preserveAspectRatio = GetPreserveAspectRatio(root);
  std::optional<float> aspect;
  if (IsDefiniteRootSize(properties.width) != IsDefiniteRootSize(properties.height)) {
    aspect = intrinsicAspectRatio(root, allowMutation);
  }
  if (const auto definite = ResolveDefiniteRootSize(
          properties, canvasMaxBounds, rootFontMetrics,
          aspect ? std::make_optional(static_cast<double>(*aspect)) : std::nullopt,
          preserveAspectRatio)) {
    return *definite;
  }

  // > If the specified size has no constraints:
  // TODO(jwmcglynn): Skipping "1. If the object has a natural height or width, its size is resolved
  // as if its natural dimensions were given as the specified size."
  //
  // > 2. Otherwise, its size is resolved as a contain constraint against the default object size.
  // A viewBox with a zero size has no aspect ratio to keep.
  const std::optional<Box2d> viewBox = PresentedViewBox(registry, root.entity());
  if (!viewBox || viewBox->isEmpty()) {
    return maybeCanvasSize.value_or(Vector2i(kDefaultWidth, kDefaultHeight));
  }

  const Vector2d viewBoxSize = viewBox->size();

  // If there's no canvas size, there's no scaling to do, so we can directly return the rounded
  // viewBox.
  if (!maybeCanvasSize) {
    return viewBoxSize;
  }

  const Vector2d canvasSize(maybeCanvasSize.value());

  // Scale the original viewBox to fit the canvas (a "contain" constraint, per the default sizing
  // algorithm). The concrete object size is the *extent* of the scaled viewBox, so we transform the
  // viewBox size as a vector. Using transformPosition here would fold in the aspect-ratio letterbox
  // translation (the centering offset for a non-square viewBox), inflating the reported size - e.g.
  // a 200x100 viewBox in a 500x500 canvas would report 500x375 instead of the correct 500x250.
  const Transform2d contentFromViewBox = preserveAspectRatio.elementContentFromViewBoxTransform(
      Box2d(Vector2d(), canvasSize), viewBox);

  return contentFromViewBox.transformVector(viewBoxSize);
}

bool LayoutSystem::createShadowSizedElementComponent(Registry& registry, Entity shadowEntity,
                                                     EntityHandle useEntity, Entity symbolEntity,
                                                     ShadowBranchType branchType,
                                                     ParseWarningSink& warningSink) {
  if (branchType != ShadowBranchType::Main) {
    return false;
  }

  StoreViewBoxSizeAroundUse(*this, registry, shadowEntity, useEntity);

  // Must be sized elements. An external `<use>` inside another instance is a copy, whose size
  // attributes are on the original.
  const EntityHandle lightUse = LightElement(useEntity);
  const auto* parentSizedElement = lightUse.try_get<SizedElementComponent>();
  const auto* targetSizedElement = registry.try_get<SizedElementComponent>(symbolEntity);
  if (!parentSizedElement || !targetSizedElement) {
    return false;
  }

  // From https://www.w3.org/TR/SVG2/struct.html#UseElement:
  // > The width and height attributes only have an effect if the referenced element defines a
  // > viewport (i.e., if it is a 'svg' or 'symbol')
  const auto* targetElementType = registry.try_get<ElementTypeComponent>(symbolEntity);
  const bool targetIsSvg = targetElementType && targetElementType->type() == ElementType::SVG;
  if (!targetSizedElement->canOverrideWidthHeightForSymbol && !targetIsSvg) {
    return false;
  }

  const EntityHandle instance(registry, shadowEntity);
  const EntityHandle occurrence = UseOccurrence(useEntity, instance);
  // The copies in a shadow tree get their styles after it is built. Until then, looking up the view
  // box of the copy around this instance would compute the style of that copy before it is marked
  // as an instance, and a `<symbol>` would keep `display: none`. So this first size refers to the
  // original `<use>`; \ref sizeNestedUseInstances replaces it once the styles exist.
  const auto* style = instance.try_get<ComputedStyleComponent>();
  const bool hasNoStyleYet = style && !style->properties();
  const Box2d parentViewBox = getViewBox(hasNoStyleYet ? useEntity : occurrence);

  // Override the width/height only when the use element resolves a concrete size.
  SizedElementProperties properties =
      InstanceSizeProperties(EntityHandle(registry, symbolEntity), instance);
  const SizedElementProperties parentProperties = InstanceSizeProperties(lightUse, occurrence);

  const FontMetrics fontMetrics =
      resolveFontMetrics(registry, shadowEntity, Box2d(), SizedElementUsesFontMetrics(properties));
  const FontMetrics useFontMetrics =
      resolveFontMetrics(*occurrence.registry(), occurrence.entity(), Box2d(),
                         SizedElementUsesFontMetrics(parentProperties));
  OverrideInstanceSize(properties.width, parentProperties.width, parentViewBox, useFontMetrics,
                       Lengthd::Extent::X);
  OverrideInstanceSize(properties.height, parentProperties.height, parentViewBox, useFontMetrics,
                       Lengthd::Extent::Y);

  Vector2d size = parentViewBox.size();

  if (const std::optional<Lengthd> width = properties.width.get()) {
    size.x = width->toPixels(parentViewBox, fontMetrics, Lengthd::Extent::X);
  }
  if (const std::optional<Lengthd> height = properties.height.get()) {
    size.y = height->toPixels(parentViewBox, fontMetrics, Lengthd::Extent::Y);
  }

  const Vector2d origin(
      properties.x.get().value().toPixels(parentViewBox, fontMetrics, Lengthd::Extent::X),
      properties.y.get().value().toPixels(parentViewBox, fontMetrics, Lengthd::Extent::Y));

  // Create the shadow component
  auto& shadowSized =
      registry.emplace_or_replace<ComputedShadowSizedElementComponent>(shadowEntity);
  shadowSized.bounds = Box2d(origin, origin + size);

  return true;
}

void LayoutSystem::sizeNestedUseInstances(Registry& registry,
                                          std::span<const Entity> shadowEntities,
                                          ParseWarningSink& warningSink) {
  registry.remove<ComputedViewBoxComponent>(shadowEntities.begin(), shadowEntities.end());
  // An element comes before the ones inside it, whose percentages can refer to it.
  for (const Entity entity : shadowEntities) {
    const auto* root = registry.try_get<ShadowTreeRootComponent>(entity);
    // The source of the first entity is the host of the branch, whose size does not apply to it.
    if (root && entity != shadowEntities.front()) {
      createShadowSizedElementComponent(registry, entity,
                                        EntityHandle(registry, root->sourceEntity),
                                        registry.get<ShadowEntityComponent>(entity).lightEntity,
                                        ShadowBranchType::Main, warningSink);
    }
    SizeShadowElement(*this, registry, entity, warningSink);
  }
}

}  // namespace donner::svg::components
