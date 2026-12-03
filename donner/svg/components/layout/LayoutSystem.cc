#include "donner/svg/components/layout/LayoutSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>

#include "donner/base/CompileTimeMap.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/StringUtils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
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
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/core/TransformOrigin.h"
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
           return Parse(
               params,
               [](const parser::PropertyParseFnParams& params) {
                 return parser::ParseLengthPercentage(params.components(), params.allowUserUnits());
               },
               &properties.width);
         }},  //
        {"height",
         [](SizedElementProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(
               params,
               [](const parser::PropertyParseFnParams& params) {
                 return parser::ParseLengthPercentage(params.components(), params.allowUserUnits());
               },
               &properties.height);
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
  if (const auto* preserveAspectRatioComponent = entity.try_get<PreserveAspectRatioComponent>()) {
    return preserveAspectRatioComponent->preserveAspectRatio;
  }

  return PreserveAspectRatio::Default();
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

void ApplyUnparsedProperties(SizedElementProperties& properties,
                             const std::map<RcString, parser::UnparsedProperty>& unparsedProperties,
                             ParseWarningSink& warningSink) {
  for (const auto& [name, property] : unparsedProperties) {
    const SizedElementPresentationAttributeParseFn* parseFn =
        kProperties.find(static_cast<std::string_view>(name));
    if (parseFn != nullptr) {
      auto maybeError =
          (*parseFn)(properties, parser::PropertyParseFnParams::Create(
                                     property, parser::PropertyParseBehavior::AllowUserUnits));
      if (maybeError) {
        warningSink.add(std::move(maybeError.value()));
      }
    }
  }
}

template <typename T, PropertyCascade kCascade>
bool IsAbsolute(const Property<T, kCascade>& property) {
  // Guard on the *resolved value*, not isSpecified(): a property specified as
  // inherit/initial/unset is isSpecified()==true but resolves to no value, so
  // pairing isSpecified() with a value access would abort (e.g. a root
  // <svg width="inherit">). A property is a definite absolute size only when it
  // resolves to an absolute Length.
  const std::optional<T> value = property.get();
  return value.has_value() && value->isAbsoluteSize();
}

template <typename T, PropertyCascade kCascade>
double GetDefiniteSize(const Property<T, kCascade>& property) {
  assert(IsAbsolute(property) && "Property must be absolute to get definite size");

  // Since we know the size is absolute, we don't need to specify a real viewBox or FontMetrics.
  return property.get().value().toPixels(Box2d::CreateEmpty(Vector2d()), FontMetrics());
}

Box2d GetViewBoxInternal(Registry& registry, Entity rootEntity, std::optional<Box2d> parentViewBox,
                         Entity currentEntity) {
  if (const auto* viewBoxComponent = registry.try_get<ComputedViewBoxComponent>(currentEntity)) {
    return viewBoxComponent->viewBox;
  } else {
    if (const auto* newViewBox = registry.try_get<ViewBoxComponent>(currentEntity)) {
      if (newViewBox->viewBox) {
        return newViewBox->viewBox.value();
      } else if (currentEntity != rootEntity &&
                 registry.all_of<SizedElementComponent>(currentEntity)) {
        const EntityHandle handle(registry, currentEntity);
        ParseWarningSink disabledSink = ParseWarningSink::Disabled();
        const ComputedStyleComponent& computedStyle =
            StyleSystem().computeStyle(handle, disabledSink);

        const ComputedSizedElementComponent& computedSizedElement =
            LayoutSystem().createComputedSizedElementComponentWithStyle(
                handle, computedStyle, FontMetrics(), disabledSink);
        return computedSizedElement.bounds;
      }
    }

    if (parentViewBox) {
      return parentViewBox.value();
    } else {
      // No viewBox found, use the document size.
      const Vector2i documentSize = LayoutSystem().calculateCanvasScaledDocumentSize(
          registry, LayoutSystem::InvalidSizeBehavior::ZeroSize);
      return Box2d(Vector2d::Zero(), documentSize);
    }
  }
}

bool IsElementType(EntityHandle entity, ElementType type) {
  const auto* elementType = entity.try_get<ElementTypeComponent>();
  return elementType && elementType->type() == type;
}

/// Whether \p entity is an `image` or `foreignObject`, whose rectangle positions content in the
/// element's own user space instead of establishing a viewBox mapping for its children.
bool PlacesContentInUserSpace(EntityHandle entity) {
  return entity.all_of<ImageComponent>() || IsElementType(entity, ElementType::ForeignObject);
}

/// Whether \p handle uses a CSS layout box as its transform reference box (the outermost `<svg>`).
bool UsesCssLayoutBoxForTransform(EntityHandle handle) {
  const Entity rootEntity = handle.registry()->ctx().get<SVGDocumentContext>().rootEntity;
  return handle.entity() == rootEntity && handle.all_of<SizedElementComponent>() &&
         !PlacesContentInUserSpace(handle);
}

/// Returns the entity whose viewport establishes the `view-box` reference box for \p handle.
EntityHandle NearestViewportEntity(EntityHandle handle) {
  const Entity parent = handle.get<donner::components::TreeComponent>().parent();
  return parent != entt::null ? EntityHandle(*handle.registry(), parent) : handle;
}

/// Resolve omitted dimensions without treating an SVG viewBox as its viewport size.
Vector2d DefaultSizedElementExtent(EntityHandle entity, const SizedElementProperties& properties,
                                   const Box2d& inheritedViewBox) {
  // `auto` resolves to zero for `foreignObject`, which never takes the size of its content.
  if (IsElementType(entity, ElementType::ForeignObject)) {
    return Vector2d::Zero();
  }

  Vector2d size = inheritedViewBox.size();
  if (const auto* viewBox = entity.try_get<ViewBoxComponent>()) {
    const bool isSvg = IsElementType(entity, ElementType::SVG);
    if (!isSvg && !properties.width.get() && !properties.height.get() && viewBox->viewBox) {
      size = viewBox->viewBox->size();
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

/// Retain the existing intrinsic-image sizing algorithm after authored dimensions resolve.
Vector2d ResolveIntrinsicImageExtent(EntityHandle entity, const SizedElementProperties& properties,
                                     const Box2d& inheritedViewBox, FontMetrics fontMetrics,
                                     Vector2d size) {
  if (auto maybeImageSize =
          entity.registry()->ctx().get<ResourceManagerContext>().getImageSize(entity)) {
    const Vector2i imageSize = *maybeImageSize;
    const std::optional<Lengthd> width = properties.width.get();
    const std::optional<Lengthd> height = properties.height.get();
    if (width && height) {
      return size;
    } else if (!width && !height) {
      size = Vector2d(imageSize);
    } else {
      const float aspectRatio = static_cast<float>(imageSize.x) / static_cast<float>(imageSize.y);
      if (!width) {
        size.x = height->toPixels(inheritedViewBox, fontMetrics, Lengthd::Extent::X) * aspectRatio;
      } else if (!height) {
        size.y = width->toPixels(inheritedViewBox, fontMetrics, Lengthd::Extent::Y) / aspectRatio;
      }
    }
  }
  return size;
}

}  // namespace

ParseResult<bool> ParseSizedElementPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params) {
  const SizedElementPresentationAttributeParseFn* parseFn = kProperties.find(name);
  if (parseFn != nullptr) {
    SizedElementProperties& properties = handle.get_or_emplace<SizedElementComponent>().properties;
    auto maybeError = (*parseFn)(properties, params);
    if (maybeError) {
      return std::move(maybeError).value();
    } else {
      // Property found and parsed successfully.
      return true;
    }
  }

  return false;
}

std::optional<float> LayoutSystem::intrinsicAspectRatio(EntityHandle entity) const {
  const SizedElementProperties& properties = entity.get<SizedElementComponent>().properties;

  // Calculate the intrinsic aspect ratio per
  // https://svgwg.org/svg2-draft/coords.html#SizingSVGInCSS.

  // > 1. If the width and height sizing properties on the 'svg' element are both absolute values:
  if (IsAbsolute(properties.width) && IsAbsolute(properties.height)) {
    // > 1. return width / height
    // Since we know the size is absolute, we don't need to specify a real viewBox or FontMetrics.
    return GetDefiniteSize(properties.width) / GetDefiniteSize(properties.height);
  }

  // TODO(svg views): Do not handle "2. If an SVG View is active", this feature is not supported.

  // > 3. If the 'viewBox' on the 'svg' element is correctly specified:
  if (const auto* viewBox = entity.try_get<ViewBoxComponent>(); viewBox && viewBox->viewBox) {
    // > 1. let viewBox be the viewBox defined by the 'viewBox' attribute on the 'svg' element
    // > 2. return viewBox.width / viewBox.height
    return viewBox->viewBox->size().x / viewBox->viewBox->size().y;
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
  for (Entity parent = entity; parent != entt::null;
       parent = registry.get<donner::components::TreeComponent>(parent).parent()) {
    if (const auto* computedViewBox = registry.try_get<ComputedViewBoxComponent>(parent)) {
      parentViewBox = computedViewBox->viewBox;
      break;
    }

    parents.push_back(parent);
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

bool LayoutSystem::overridesViewBox(EntityHandle entity) const {
  if (const auto* viewBoxComponent = entity.try_get<ViewBoxComponent>()) {
    return viewBoxComponent->viewBox.has_value();
  }

  return false;
}

Vector2i LayoutSystem::calculateCanvasScaledDocumentSize(Registry& registry,
                                                         InvalidSizeBehavior behavior) const {
  const Vector2d documentSize = calculateRawDocumentSize(registry);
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

  const ComputedLocalTransformComponent& computedTransform =
      createComputedLocalTransformComponentWithStyle(entity, style, FontMetrics(), disabledSink);

  return computedTransform.parentFromEntity;
}

Transform2d LayoutSystem::getEntityFromParentTransform(EntityHandle entity) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const ComputedStyleComponent& style =
      components::StyleSystem().computeStyle(entity, disabledSink);

  const ComputedLocalTransformComponent& computedTransform =
      createComputedLocalTransformComponentWithStyle(entity, style, FontMetrics(), disabledSink);

  // Apply the transform-origin pivot: translate the origin to (0,0), apply the element transform,
  // then translate back. Donner's `operator*` is left-first (`A * B` applies A, then B), so the
  // pivot-out translation `Translate(-origin)` must come first in the product and the pivot-back
  // `Translate(origin)` last - equivalent to the column-matrix product T(origin)·M·T(-origin).
  return Transform2d::Translate(-computedTransform.transformOrigin) *
         computedTransform.parentFromEntity *
         Transform2d::Translate(computedTransform.transformOrigin);
}

Transform2d LayoutSystem::getCanvasFromDocumentTransform(Registry& registry) {
  EntityHandle rootEntity(registry, registry.ctx().get<SVGDocumentContext>().rootEntity);
  if (rootEntity.all_of<SizedElementComponent>()) {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    const ComputedStyleComponent& computedStyle =
        StyleSystem().computeStyle(rootEntity, disabledSink);

    const ComputedSizedElementComponent& computedSizedElement =
        createComputedSizedElementComponentWithStyle(rootEntity, computedStyle, FontMetrics(),
                                                     disabledSink);
    return elementContentFromViewBoxTransform(rootEntity, computedSizedElement);
  } else {
    return Transform2d();
  }
}

Transform2d LayoutSystem::getEntityContentFromEntityTransform(EntityHandle entity) {
  // A `<use>` instance root may carry a ComputedShadowSizedElementComponent, the viewport the use
  // establishes for a referenced <symbol> or <svg>. Same-document instances are shadow tree roots;
  // an external instance root is the referenced element itself.
  if (const auto* computedShadowSizedElement =
          entity.try_get<ComputedShadowSizedElementComponent>();
      UTILS_PREDICT_FALSE(computedShadowSizedElement != nullptr)) {
    const auto* shadowEntity = entity.try_get<ShadowEntityComponent>();
    EntityHandle lightEntity(*entity.registry(),
                             shadowEntity ? shadowEntity->lightEntity : entity.entity());

    // If there is no viewBox there is no scaling, but the instance viewport's origin (the
    // `x`/`y` attributes on the referenced `<svg>`/`<symbol>`) still offsets the content.
    if (!overridesViewBox(lightEntity)) {
      return Transform2d::Translate(computedShadowSizedElement->bounds.topLeft);
    }

    const PreserveAspectRatio& preserveAspectRatio = GetPreserveAspectRatio(lightEntity);

    const Box2d viewBox = getViewBox(lightEntity);
    const Transform2d elementContentFromViewBox =
        preserveAspectRatio.elementContentFromViewBoxTransform(computedShadowSizedElement->bounds,
                                                               viewBox);

    if (const auto* symbolComponent = lightEntity.try_get<SymbolComponent>()) {
      // refX/refY resolve against the symbol's viewBox; percentages (and the
      // left/center/right / top/center/bottom keywords, which the parser maps to percentages)
      // use the viewBox width/height as the basis.
      // TODO: Plumb FontMetrics so font-relative refX/refY units resolve correctly.
      const FontMetrics fontMetrics;
      const double refXPixels =
          symbolComponent->refX.toPixels(viewBox, fontMetrics, Lengthd::Extent::X);
      const double refYPixels =
          symbolComponent->refY.toPixels(viewBox, fontMetrics, Lengthd::Extent::Y);
      const Transform2d symbolContentFromElementContent =
          Transform2d::Translate(-refXPixels, -refYPixels);

      return symbolContentFromElementContent * elementContentFromViewBox;
    } else {
      return elementContentFromViewBox;
    }
  } else if (const auto* shadow = entity.try_get<ShadowEntityComponent>()) {
    // Descendants of a use instance carry their SVG geometry on the source element.
    // A nested svg still contributes its own viewport transform inside a referenced group.
    return getEntityContentFromEntityTransform(
        EntityHandle(*entity.registry(), shadow->lightEntity));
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
      return Transform2d::Translate(createComputedSizedElementComponentWithStyle(
                                        entity, computedStyle, FontMetrics(), disabledSink)
                                        .bounds.topLeft);
    }

    const ComputedStyleComponent& computedStyle = StyleSystem().computeStyle(entity, disabledSink);

    const ComputedSizedElementComponent& computedSizedElement =
        createComputedSizedElementComponentWithStyle(entity, computedStyle, FontMetrics(),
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

const ComputedAbsoluteTransformComponent& LayoutSystem::getAbsoluteTransformComponent(
    EntityHandle entity) {
  if (const auto* computedAbsoluteTransform =
          entity.try_get<ComputedAbsoluteTransformComponent>()) {
    return *computedAbsoluteTransform;
  }

  Registry& registry = *entity.registry();
  SmallVector<Entity, 8> parents;

  Transform2d parentFromWorld;
  bool worldIsCanvas = true;

  // Traverse up through the parent list until we find the root or a previously computed viewBox.
  for (Entity parent = entity;
       parent != entt::null &&
       registry.any_of<components::TransformComponent, components::ShadowEntityComponent>(parent);
       parent = registry.get<donner::components::TreeComponent>(parent).parent()) {
    if (const auto* computedAbsoluteTransform =
            registry.try_get<ComputedAbsoluteTransformComponent>(parent)) {
      parentFromWorld = computedAbsoluteTransform->worldFromEntity;
      worldIsCanvas = computedAbsoluteTransform->worldIsCanvas;
      break;
    }

    Entity lightEntity = parent;
    while (const auto* shadowEntity = registry.try_get<ShadowEntityComponent>(lightEntity)) {
      lightEntity = shadowEntity->lightEntity;
    }

    if (const auto* renderingBehavior = registry.try_get<RenderingBehaviorComponent>(lightEntity);
        renderingBehavior && !renderingBehavior->inheritsParentTransform) {
      parentFromWorld = Transform2d();
      worldIsCanvas = false;
      if (renderingBehavior->appliesSelfTransform) {
        parents.push_back(parent);
      }

      break;
    }

    parents.push_back(parent);
    // An external use instance is placed by its <use>, never by its ancestors in this document.
    if (parent == ExternalUseInstanceRoot(registry)) {
      parentFromWorld = Transform2d();
      worldIsCanvas = false;
      break;
    }
  }

  if (parents.empty()) {
    return entity.emplace<ComputedAbsoluteTransformComponent>(parentFromWorld, worldIsCanvas);
  }

  // Now the parents list has parents in order from nearest -> root
  // Iterate from the end of the list to the start and cascade the transform.

  while (!parents.empty()) {
    EntityHandle currentHandle(registry, parents[parents.size() - 1]);
    parents.pop_back();

    const Transform2d worldFromEntity =
        getEntityContentFromParentTransform(currentHandle) * parentFromWorld;
    currentHandle.emplace<ComputedAbsoluteTransformComponent>(worldFromEntity, worldIsCanvas);

    parentFromWorld = worldFromEntity;
  }

  return entity.get<ComputedAbsoluteTransformComponent>();
}

Transform2d LayoutSystem::getEntityContentFromParentTransform(EntityHandle entity) {
  // Elements whose rendering behavior disables self-transform (e.g. `<symbol>` under SVG 1.1, where
  // a `transform` attribute is ignored) contribute only their viewport/content mapping. The light
  // entity carries the RenderingBehaviorComponent for shadow instances.
  Registry& registry = *entity.registry();
  Entity behaviorEntity = entity.entity();
  while (const auto* shadowEntity = registry.try_get<ShadowEntityComponent>(behaviorEntity)) {
    behaviorEntity = shadowEntity->lightEntity;
  }
  const auto* renderingBehavior = registry.try_get<RenderingBehaviorComponent>(behaviorEntity);
  const Transform2d entityFromParent =
      (renderingBehavior && !renderingBehavior->appliesSelfTransform)
          ? Transform2d()
          : getEntityFromParentTransform(entity);
  return getEntityContentFromEntityTransform(entity) * entityFromParent;
}

Transform2d LayoutSystem::getEntityFromWorldTransform(EntityHandle entity) {
  return getAbsoluteTransformComponent(entity).worldFromEntity;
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
}

Transform2d LayoutSystem::elementContentFromViewBoxTransform(
    EntityHandle entity, const ComputedSizedElementComponent& computedSizedElement) const {
  const PreserveAspectRatio& preserveAspectRatio = GetPreserveAspectRatio(entity);
  // If this entity also has a viewBox, it defines a viewport.
  if (const auto* viewBox = entity.try_get<ViewBoxComponent>()) {
    return preserveAspectRatio.elementContentFromViewBoxTransform(computedSizedElement.bounds,
                                                                  viewBox->viewBox);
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

void LayoutSystem::instantiateAllComputedComponents(Registry& registry,
                                                    ParseWarningSink& warningSink) {
  registry.clear<ComputedAbsoluteTransformComponent>();

  for (auto view = registry.view<SizedElementComponent, ComputedStyleComponent>();
       auto entity : view) {
    auto [component, style] = view.get(entity);
    createComputedSizedElementComponentWithStyle(EntityHandle(registry, entity), style,
                                                 FontMetrics(), warningSink);
  }

  for (auto view = registry.view<TransformComponent, ComputedStyleComponent>();
       auto entity : view) {
    auto [transform, style] = view.get(entity);
    createComputedLocalTransformComponentWithStyle(EntityHandle(registry, entity), style,
                                                   FontMetrics(), warningSink);
  }

  // Now traverse the tree from the root down and compute values that inherit from the parent.
  // TODO(jwmcglynn): Also calculate the absolute transform
  struct ElementContext {
    Entity entity;
    std::optional<Box2d> parentViewBox;
  };

  const Entity rootEntity = registry.ctx().get<SVGDocumentContext>().rootEntity;

  SmallVector<ElementContext, 16> stack;
  stack.push_back(ElementContext{rootEntity, std::nullopt});

  while (!stack.empty()) {
    ElementContext current = stack[stack.size() - 1];
    stack.pop_back();

    const Box2d currentViewBox =
        GetViewBoxInternal(registry, rootEntity, current.parentViewBox, current.entity);
    registry.emplace_or_replace<ComputedViewBoxComponent>(current.entity, currentViewBox);

    for (Entity child =
             registry.get<donner::components::TreeComponent>(current.entity).firstChild();
         child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      stack.push_back(ElementContext{child, currentViewBox});
    }
  }
}

void LayoutSystem::recomputeInvalidatedLayout(EntityHandle entity, ParseWarningSink& warningSink) {
  const auto& style = entity.get<ComputedStyleComponent>();
  if (entity.all_of<SizedElementComponent>()) {
    createComputedSizedElementComponentWithStyle(entity, style, FontMetrics(), warningSink);
  }
  if (entity.all_of<TransformComponent>()) {
    createComputedLocalTransformComponentWithStyle(entity, style, FontMetrics(), warningSink);
  }
  invalidateAbsoluteTransforms(entity);
  std::ignore = getViewBox(entity);
}

SizedElementProperties LayoutSystem::resolveSizeProperties(
    const SizedElementProperties& sizeProperties,
    const std::map<RcString, parser::UnparsedProperty>& unparsedProperties,
    ParseWarningSink& warningSink) {
  SizedElementProperties result = sizeProperties;
  ApplyUnparsedProperties(result, unparsedProperties, warningSink);
  return result;
}

// Evaluates SizedElementProperties and returns the resulting bounds.
Box2d LayoutSystem::computeSizeProperties(
    EntityHandle entity, const SizedElementProperties& sizeProperties,
    const std::map<RcString, parser::UnparsedProperty>& unparsedProperties, const Box2d& viewBox,
    FontMetrics fontMetrics, ParseWarningSink& warningSink) {
  const auto properties = resolveSizeProperties(sizeProperties, unparsedProperties, warningSink);
  return calculateSizedElementBounds(entity, properties, viewBox, fontMetrics);
}

// Creates a ComputedSizedElementComponent for the linked entity, using precomputed style
// information.
const ComputedSizedElementComponent& LayoutSystem::createComputedSizedElementComponentWithStyle(
    EntityHandle entity, const ComputedStyleComponent& style, FontMetrics fontMetrics,
    ParseWarningSink& warningSink) {
  SizedElementComponent& sizedElement = entity.get<SizedElementComponent>();

  const Entity parent = entity.get<donner::components::TreeComponent>().parent();
  const Box2d viewBox = parent != entt::null ? getViewBox(EntityHandle(*entity.registry(), parent))
                                             : getViewBox(entity);

  const Box2d bounds =
      computeSizeProperties(entity, sizedElement.properties, style.properties()->unparsedProperties,
                            viewBox, fontMetrics, warningSink);
  return entity.emplace_or_replace<ComputedSizedElementComponent>(bounds, viewBox);
}

const ComputedLocalTransformComponent& LayoutSystem::createComputedLocalTransformComponentWithStyle(
    EntityHandle handle, const ComputedStyleComponent& style, const FontMetrics& fontMetrics,
    ParseWarningSink& warningSink) {
  EntityHandle lightEntity = handle;
  if (const auto* shadowComponent = lightEntity.try_get<ShadowEntityComponent>()) {
    lightEntity = EntityHandle(*handle.registry(), shadowComponent->lightEntity);
  }

  // Work on a local copy so CSS `transform` rules never mutate the authored TransformComponent
  // on the light-tree element or contaminate sibling `<use>` shadow instances.
  TransformComponent effectiveTransform = lightEntity.get<TransformComponent>();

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

  auto& computedTransform = handle.get_or_emplace<ComputedLocalTransformComponent>();
  if (const auto* raw = effectiveTransform.transform.getStoredValue()) {
    computedTransform.rawCssTransform = *raw;
    const TransformOrigin originValue = style.properties()->transformOrigin.get().value();

    // The transform-origin is relative to the element's reference box.
    Box2d bounds;
    if (UsesCssLayoutBoxForTransform(handle)) {
      // The outermost <svg> has a CSS layout box; compute its bounds.
      const ComputedSizedElementComponent& sizedElement =
          createComputedSizedElementComponentWithStyle(handle, style, fontMetrics, warningSink);
      bounds = sizedElement.bounds;
    } else {
      // For non-root SVG elements (including <use> and nested <svg>), the view-box reference box
      // sits at user-space (0, 0) with the size of the nearest SVG viewport.
      bounds = Box2d::WithSize(getViewBox(NearestViewportEntity(handle)).size());
    }

    // Percentages are resolved against the size of the bounding box.
    const Box2d percentageBox = Box2d::WithSize(bounds.size());

    Vector2d originOffset(originValue.x.toPixels(percentageBox, fontMetrics, Lengthd::Extent::X),
                          originValue.y.toPixels(percentageBox, fontMetrics, Lengthd::Extent::Y));

    // The final origin is the top-left of the bounds plus the computed offset.
    const Vector2d absoluteOrigin = bounds.topLeft + originOffset;
    computedTransform.transformOrigin = absoluteOrigin;

    // The transform itself is also computed relative to the element's bounding box.
    computedTransform.parentFromEntity = raw->compute(percentageBox, fontMetrics);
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

Vector2d LayoutSystem::calculateRawDocumentSize(Registry& registry) const {
  const auto& ctx = registry.ctx().get<SVGDocumentContext>();
  const EntityHandle root(registry, ctx.rootEntity);
  const SizedElementProperties& properties = root.get<SizedElementComponent>().properties;

  const std::optional<Vector2i> maybeCanvasSize = ctx.canvasSize;
  const Box2d canvasMaxBounds = Box2d::WithSize(
      maybeCanvasSize.has_value() ? *maybeCanvasSize : Vector2i(kDefaultWidth, kDefaultHeight));

  const bool definiteWidth = IsAbsolute(properties.width);
  const bool definiteHeight = IsAbsolute(properties.height);

  // Determine the document size based on the CSS Default Sizing Algorithm:
  // https://www.w3.org/TR/css-images-3/#default-sizing-algorithm

  // > If the specified size is a definite width and height, the concrete object size is given that
  // > width and height.
  if (definiteWidth && definiteHeight) {
    return Vector2d(GetDefiniteSize(properties.width), GetDefiniteSize(properties.height));
  }

  const PreserveAspectRatio preserveAspectRatio = GetPreserveAspectRatio(root);

  // > If the specified size is only a width or height (but not both) then the concrete object size
  // > is given that specified width or height.
  if (definiteWidth || definiteHeight) {
    // > The other dimension is calculated as follows:

    // > 1. If the object has a natural aspect ratio, the missing dimension of the concrete object
    // > size is calculated using that aspect ratio and the present dimension.
    if (const auto maybeAspectRatio = intrinsicAspectRatio(root);
        maybeAspectRatio && preserveAspectRatio != PreserveAspectRatio::None()) {
      if (!definiteWidth) {
        const double height = GetDefiniteSize(properties.height);
        return Vector2d(height * maybeAspectRatio.value(), height);
      } else {
        const double width = GetDefiniteSize(properties.width);
        return Vector2d(width, width / maybeAspectRatio.value());
      }
    }

    // TODO(jwmcglynn): What are the objects "natural dimensions" for "2. Otherwise, if the missing
    // dimension is present in the object's natural dimensions"

    // > 3. Otherwise, the missing dimension of the concrete object size is taken from the default
    // > object size.
    // TODO(jwmcglynn): PreserveAspectRatio

    if (!definiteWidth) {
      return Vector2d(canvasMaxBounds.size().x, GetDefiniteSize(properties.height));
    } else {
      return Vector2d(GetDefiniteSize(properties.width), canvasMaxBounds.size().y);
    }
  }

  // > If the specified size has no constraints:
  // TODO(jwmcglynn): Skipping "1. If the object has a natural height or width, its size is resolved
  // as if its natural dimensions were given as the specified size."
  //
  // > 2. Otherwise, its size is resolved as a contain constraint against the default object size.
  const ViewBoxComponent& viewBox = root.get<ViewBoxComponent>();
  if (!viewBox.viewBox) {
    return maybeCanvasSize.value_or(Vector2i(kDefaultWidth, kDefaultHeight));
  }

  const Vector2d viewBoxSize = viewBox.viewBox->size();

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
      Box2d(Vector2d(), canvasSize), viewBox.viewBox);

  return contentFromViewBox.transformVector(viewBoxSize);
}

bool LayoutSystem::createShadowSizedElementComponent(Registry& registry, Entity shadowEntity,
                                                     EntityHandle useEntity, Entity symbolEntity,
                                                     ShadowBranchType branchType,
                                                     ParseWarningSink& warningSink) {
  // TODO: Plumb FontMetrics
  FontMetrics fontMetrics;

  if (branchType != ShadowBranchType::Main) {
    return false;
  }

  // Must be sized elements
  const auto* parentSizedElement = useEntity.try_get<SizedElementComponent>();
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

  const Box2d parentViewBox = getViewBox(useEntity);

  // Override the width/height only when the use element resolves a concrete size.
  SizedElementProperties properties = targetSizedElement->properties;

  if (parentSizedElement->properties.width.get()) {
    properties.width = parentSizedElement->properties.width;
  }
  if (parentSizedElement->properties.height.get()) {
    properties.height = parentSizedElement->properties.height;
  }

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

}  // namespace donner::svg::components
