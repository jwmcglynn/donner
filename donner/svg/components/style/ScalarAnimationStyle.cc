#include "donner/svg/components/style/ScalarAnimationStyle.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

#include "donner/base/StringUtils.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationValueSampler.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/parser/CssNumberParser.h"

namespace donner::svg::components {
namespace {

struct ScalarContext {
  double parent = 1;
  double initial = 1;
  bool inherited = false;
  bool percentages = true;
};

std::optional<double> ResolveScalarOperand(std::string_view value, const ScalarContext& context) {
  value = StringUtils::TrimWhitespace(value);
  if (StringUtils::EqualsLowercase(value, std::string_view("initial"))) {
    return context.initial;
  }
  if (StringUtils::EqualsLowercase(value, std::string_view("inherit"))) {
    return context.parent;
  }
  if (StringUtils::EqualsLowercase(value, std::string_view("unset"))) {
    return context.inherited ? context.parent : context.initial;
  }
  const auto numbers = ParseAnimationLengths(value);
  if (!numbers || numbers->size() != 1) {
    return std::nullopt;
  }
  const auto& number = numbers->front();
  if (number.unit == Lengthd::Unit::None) {
    return number.value;
  }
  return context.percentages && number.unit == Lengthd::Unit::Percent
             ? std::optional(number.value / 100)
             : std::nullopt;
}

bool NormalizeScalarOperand(std::optional<std::string>& value, const ScalarContext& context) {
  if (!value) {
    return true;
  }
  const auto number = ResolveScalarOperand(*value, context);
  if (!number || !std::isfinite(*number)) {
    return false;
  }
  value = Lengthd(*number).toRcString().str();
  return true;
}

bool NormalizeScalarDeclaration(AnimateValueComponent& declaration, const ScalarContext& context) {
  if (declaration.values.empty()) {
    if (declaration.to) {
      return NormalizeScalarOperand(declaration.from, context) &&
             NormalizeScalarOperand(declaration.to, context);
    }
    return NormalizeScalarOperand(declaration.from, context) &&
           NormalizeScalarOperand(declaration.by, context);
  }
  for (auto& value : declaration.values) {
    const auto number = ResolveScalarOperand(value, context);
    if (!number || !std::isfinite(*number)) {
      return false;
    }
    value = Lengthd(*number).toRcString().str();
  }
  return true;
}

std::optional<double> SampleScalarLayer(const ContextualLengthSample& source, double underlying,
                                        const ScalarContext& context) {
  ContextualLengthSample sample = source;
  const bool valid = std::visit(
      [&](auto& declaration) {
        if constexpr (std::is_same_v<std::decay_t<decltype(declaration)>, AnimateValueComponent>) {
          return NormalizeScalarDeclaration(declaration, context);
        } else {
          return NormalizeScalarOperand(declaration.to, context);
        }
      },
      sample.declaration);
  if (!valid) {
    return std::nullopt;
  }
  AnimationValueContext numericContext;
  numericContext.maximumNumbers = 1;
  const auto value = SampleAnimationValue(
      sample.progress, sample.iteration, std::get_if<SetAnimationComponent>(&sample.declaration),
      std::get_if<AnimateValueComponent>(&sample.declaration), nullptr,
      Lengthd(underlying).toRcString().str(), numericContext);
  return value ? ResolveScalarOperand(value->second, context) : std::nullopt;
}

/// Returns the animations of \p name on \p source, or null if there are none in this style pass or
/// the budget does not allow them.
const ContextualLengthRecipe* AdmitStyleRecipe(const Registry& registry UTILS_LIFETIME_BOUND,
                                               AnimationResourceBudget* animationBudget,
                                               Entity source, std::string_view name) {
  const auto* enabled = registry.ctx().find<AnimationStyleContext>();
  const auto* values = registry.try_get<AnimatedValuesComponent>(source);
  if (!enabled || !enabled->enabled || !values) {
    return nullptr;
  }
  const auto recipe = values->contextualLengths.find(std::string(name));
  if (recipe == values->contextualLengths.end()) {
    return nullptr;
  }
  UTILS_RELEASE_ASSERT(animationBudget);
  return animationBudget->reserveContextualWork(recipe->second->evaluationWork)
             ? recipe->second.get()
             : nullptr;
}

std::optional<double> SampleScalarStyle(const Registry& registry,
                                        AnimationResourceBudget* animationBudget, Entity source,
                                        std::string_view name, double underlying,
                                        const ScalarContext& context) {
  const ContextualLengthRecipe* recipe = AdmitStyleRecipe(registry, animationBudget, source, name);
  if (!recipe) {
    return std::nullopt;
  }
  return SampleContextualAnimationRecipe(
      *recipe, underlying,
      [&](const ContextualLengthSample& sample, double lower) -> std::optional<double> {
        const auto value = SampleScalarLayer(sample, lower, context);
        return value && std::isfinite(*value) ? value : std::nullopt;
      },
      [](double& value) { value = std::max(0.0, value); });
}

template <typename PropertyType>
ScalarContext ContextForScalar(const PropertyType& property, double parent) {
  return {.parent = parent,
          .initial = property.getInitialFn().value_or(0),
          .inherited = PropertyType::kCascadeMode != PropertyCascade::None,
          .percentages = property.name != "stroke-miterlimit"};
}

template <typename PropertyType>
double BaseScalar(const PropertyType& property, const ScalarContext& context) {
  switch (property.state) {
    case PropertyState::NotSet:
    case PropertyState::PendingSubstitution:
    case PropertyState::ExplicitUnset: return context.inherited ? context.parent : context.initial;
    case PropertyState::Inherit: return context.parent;
    case PropertyState::ExplicitInitial: return context.initial;
    default: return property.get().value_or(context.initial);
  }
}

template <typename PropertyType>
void ApplyRegisteredScalar(const Registry& registry, AnimationResourceBudget* animationBudget,
                           Entity source, PropertyRegistry& properties,
                           const PropertyType& property, double parent) {
  const auto context = ContextForScalar(property, parent);
  if (const auto value = SampleScalarStyle(registry, animationBudget, source, property.name,
                                           BaseScalar(property, context), context)) {
    std::ignore =
        properties.parsePresentationAttribute(property.name, Lengthd(*value).toRcString().str(),
                                              EntityHandle(), css::Specificity::Animation());
  }
}

Property<double> ResourceOpacityBase(const Registry& registry, Entity source, bool flood,
                                     const PropertyRegistry& properties,
                                     StyleResourceBudget& budget, ParseWarningSink& warnings) {
  Property<double> result{flood ? "flood-opacity" : "stop-opacity",
                          []() -> std::optional<double> { return 1; }};
  if (flood) {
    if (const auto* component = registry.try_get<FEFloodComponent>(source)) {
      result = component->floodOpacity;
    } else if (const auto* shadow = registry.try_get<FEDropShadowComponent>(source)) {
      result = shadow->floodOpacity;
    }
  } else if (const auto* stop = registry.try_get<StopComponent>(source)) {
    result = stop->properties.stopOpacity;
  }
  const auto declared = properties.unparsedProperties.find(RcString(result.name));
  if (declared == properties.unparsedProperties.end()) {
    return result;
  }
  const auto& declaration = declared->second.declaration;
  if (!budget.reserveDeclarationApplication(declaration.values.size(),
                                            declaration.sourceByteSize)) {
    return result;
  }
  const auto params = parser::PropertyParseFnParams::Create(
      declared->second, parser::PropertyParseBehavior::AllowUserUnits);
  if (auto error = Parse(
          params,
          [](const parser::PropertyParseFnParams& input) {
            return parser::ParseAlphaValue(input.components());
          },
          &result)) {
    warnings.add(std::move(*error));
  }
  return result;
}

double ApplyResourceScalar(const Registry& registry, AnimationResourceBudget* animationBudget,
                           Entity source, Property<double>& property, double parent) {
  const auto context = ContextForScalar(property, parent);
  if (const auto value = SampleScalarStyle(registry, animationBudget, source, property.name,
                                           BaseScalar(property, context), context)) {
    const std::string text = Lengthd(*value).toRcString().str();
    auto params = parser::PropertyParseFnParams::CreateForAttribute(text);
    params.specificity = css::Specificity::Animation();
    std::ignore = Parse(
        params,
        [](const parser::PropertyParseFnParams& input) {
          return parser::ParseAlphaValue(input.components());
        },
        &property);
  }
  return BaseScalar(property, context);
}

/// Value beneath the animations of `pathLength`: the `path-length` property if it is specified, or
/// else the attribute. No path length counts as zero.
double BasePathLength(const Registry& registry, Entity styleEntity, Entity dataEntity,
                      double rootFontSizePx, const PropertyRegistry& properties) {
  if (!properties.pathLength.isSpecified()) {
    return AuthoredPathLength(registry, dataEntity).value_or(0.0);
  }
  const std::optional<Lengthd> length = properties.pathLength.get();
  if (!length) {
    return 0.0;
  }
  FontMetrics metrics = FontMetrics::DefaultsWithFontSize(properties.fontSize.get().value().value);
  metrics.rootFontSize = rootFontSizePx;
  if (length->usesFontMetricUnit()) {
    if (const auto* provider = registry.ctx().find<FontMetricsProvider>();
        provider && provider->resolveReadOnly) {
      metrics = provider->resolveReadOnly(registry, styleEntity, Box2d());
      metrics.rootFontSize = rootFontSizePx;
    } else if (const auto* fsState = registry.ctx().find<FontMetricFontSizeState>()) {
      fsState->present.store(true, std::memory_order_relaxed);
    }
  }
  if (const auto* document = registry.ctx().find<SVGDocumentContext>();
      document && document->canvasSize && !metrics.viewportSize) {
    metrics.viewportSize = Vector2d(*document->canvasSize);
  }
  return std::max(0.0, length->toPixels(Box2d(), metrics));
}

/// Value of one `pathLength` animation, or `std::nullopt` if it is invalid or a negative literal on
/// a non-combined layer.
std::optional<double> SamplePathLengthLayer(const ContextualLengthSample& sample, double underlying,
                                            bool underlyingCombined) {
  AnimationValueContext context;
  context.maximumNumbers = 1;
  const auto* animate = std::get_if<AnimateValueComponent>(&sample.declaration);
  const auto value = SampleAnimationValue(
      sample.progress, sample.iteration, std::get_if<SetAnimationComponent>(&sample.declaration),
      animate, nullptr, Lengthd(underlying).toRcString().str(), context);
  if (!value) {
    return std::nullopt;
  }
  const bool combined = IsCombinedAnimationValue(animate, sample.iteration, underlyingCombined);
  const auto number = parser::ParseNumberAttributeValue(value->second, /*minClamp=*/0.0);
  if (!number.hasResult() || !std::isfinite(number.result()) ||
      (!combined && number.result() < 0.0)) {
    return std::nullopt;
  }
  return number.result();
}

}  // namespace

ComputedResourceOpacities ApplyScalarAnimationStyles(
    const Registry& registry, AnimationResourceBudget* animationBudget, Entity source,
    const ComputedStyleComponent* parent, PropertyRegistry& properties, StyleResourceBudget& budget,
    ParseWarningSink& warnings) {
  const PropertyRegistry* inherited =
      parent && parent->properties() ? &*parent->properties() : nullptr;
  ApplyRegisteredScalar(registry, animationBudget, source, properties, properties.opacity,
                        inherited ? inherited->opacity.get().value() : 1.0);
  ApplyRegisteredScalar(registry, animationBudget, source, properties, properties.fillOpacity,
                        inherited ? inherited->fillOpacity.get().value() : 1.0);
  ApplyRegisteredScalar(registry, animationBudget, source, properties, properties.strokeOpacity,
                        inherited ? inherited->strokeOpacity.get().value() : 1.0);
  ApplyRegisteredScalar(registry, animationBudget, source, properties, properties.strokeMiterlimit,
                        inherited ? inherited->strokeMiterlimit.get().value() : 4.0);
  auto stop = ResourceOpacityBase(registry, source, false, properties, budget, warnings);
  auto flood = ResourceOpacityBase(registry, source, true, properties, budget, warnings);
  const ComputedResourceOpacities parentValues = parent && parent->resourceOpacities()
                                                     ? *parent->resourceOpacities()
                                                     : ComputedResourceOpacities();
  const double stopValue =
      ApplyResourceScalar(registry, animationBudget, source, stop, parentValues.stopOpacity);
  const double floodValue =
      ApplyResourceScalar(registry, animationBudget, source, flood, parentValues.floodOpacity);
  return {.stopOpacity = stopValue,
          .floodOpacity = floodValue,
          .stopSpecificity = stop.specificity,
          .floodSpecificity = flood.specificity};
}

void ApplyAnimatedPathLength(const Registry& registry, AnimationResourceBudget* animationBudget,
                             Entity styleEntity, Entity dataEntity, double rootFontSizePx,
                             PropertyRegistry& properties) {
  const ContextualLengthRecipe* recipe =
      AdmitStyleRecipe(registry, animationBudget, dataEntity, "pathLength");
  if (!recipe || properties.pathLength.specificity > css::Specificity::Animation()) {
    return;
  }
  const auto value = SampleContextualAnimationRecipe(
      *recipe, BasePathLength(registry, styleEntity, dataEntity, rootFontSizePx, properties),
      SamplePathLengthLayer, [](double& result) { result = std::max(0.0, result); });
  if (value) {
    properties.pathLength.set(Lengthd(*value, Lengthd::Unit::Px), css::Specificity::Animation());
  }
}

}  // namespace donner::svg::components
