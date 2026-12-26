#include "donner/svg/components/animation/AnimationSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "donner/base/VectorMap.h"
#include "donner/base/VectorSet.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimateTransformComponent.h"
#include "donner/svg/components/animation/AnimateValueComponent.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationBaseValue.h"
#include "donner/svg/components/animation/AnimationMotion.h"
#include "donner/svg/components/animation/AnimationReference.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationStateComponent.h"
#include "donner/svg/components/animation/AnimationTimeline.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/animation/AnimationValueSampler.h"
#include "donner/svg/components/animation/SetAnimationComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/resources/GifPlayback.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/parser/ClockValueParser.h"

namespace donner::svg::components {

namespace {

/// Resolve the target entity for an animation by href, or its parent if it has no href.
Entity resolveTargetByHrefOrParent(Registry& registry, Entity animationEntity,
                                   const std::optional<std::string>& href,
                                   AnimationResourceBudget& budget) {
  if (href.has_value()) {
    return FindAnimationReferenceByUrl(registry, *href, budget);
  }

  if (auto* tree = registry.try_get<donner::components::TreeComponent>(animationEntity)) {
    return tree->parent();
  }

  return entt::null;
}

bool AnimatesContextAttribute(Registry& registry, Entity entity, bool reference) {
  const auto matches = [reference](std::string_view name) {
    return reference ? name == "href" || name == "xlink:href"
                     : name == "gradientUnits" || name == "maskUnits" || name == "patternUnits" ||
                           name == "filterUnits" || name == "primitiveUnits";
  };
  if (const auto* value = registry.try_get<AnimateValueComponent>(entity)) {
    return matches(value->attributeName);
  }
  if (const auto* value = registry.try_get<SetAnimationComponent>(entity)) {
    return matches(value->attributeName);
  }
  return false;
}

/// Returns true if the animation value should be applied (active or frozen).
bool shouldApplyValue(AnimationPhase phase, AnimationFill fill) {
  return phase == AnimationPhase::Active ||
         (phase == AnimationPhase::After && fill == AnimationFill::Freeze);
}

std::optional<double> CompletedIterationCount(double elapsed, double simpleDuration) {
  if (!(elapsed > 0.0) || !(simpleDuration > 0.0) || !std::isfinite(simpleDuration)) {
    return std::nullopt;
  }
  const double iterations = elapsed / simpleDuration;
  if (!std::isfinite(iterations)) {
    return std::nullopt;
  }
  const double nearestIteration = std::round(iterations);
  const double tolerance =
      8 * std::numeric_limits<double>::epsilon() * std::max(1.0, std::abs(iterations));
  return nearestIteration >= 1.0 && std::abs(iterations - nearestIteration) <= tolerance
             ? std::optional(nearestIteration)
             : std::nullopt;
}

/// Compute the interpolation progress [0,1] within the active interval.
/// Handles repeat iterations and keyTimes.
double computeProgress(double documentTime, double beginTime, double simpleDuration,
                       double activeDuration, bool frozen) {
  double elapsed = documentTime - beginTime;

  // Clamp to active duration.
  if (std::isfinite(activeDuration)) {
    elapsed = std::min(elapsed, activeDuration);
  }

  // Compute simple time within current iteration.
  double simpleTime = elapsed;
  if (std::isfinite(simpleDuration) && simpleDuration > 0.0) {
    // Handle repeat: simpleTime = elapsed mod simpleDuration
    simpleTime = std::fmod(elapsed, simpleDuration);
    // At the end of the last iteration, use full duration. Decimal clock values can put the
    // quotient a few ULPs from its mathematical integer, so exact remainder equality is unsafe.
    if (frozen && CompletedIterationCount(elapsed, simpleDuration)) {
      simpleTime = simpleDuration;
    }
  }

  // Compute progress [0,1] within simple duration.
  double progress = 0.0;
  if (std::isfinite(simpleDuration) && simpleDuration > 0.0) {
    progress = simpleTime / simpleDuration;
  }

  progress = std::clamp(progress, 0.0, 1.0);
  return progress;
}

struct AnimationSamplePosition {
  double progress = 0;
  double iteration = 0;
  double sampleTime = 0;
  double beginTime = 0;
  bool repeatingContentEnded = false;
  AnimationPhase phase = AnimationPhase::Before;
};

std::optional<AnimationSamplePosition> SamplePositionAtTime(const AnimationStateComponent& state,
                                                            const AnimationTimingComponent& timing,
                                                            double time) {
  const AnimationInterval* selected = nullptr;
  for (const auto& interval : state.intervals) {
    if (interval.begin > time) {
      break;
    }
    selected = &interval;
  }
  if (!selected) {
    return std::nullopt;
  }

  const AnimationPhase phase =
      time < selected->end ? AnimationPhase::Active : AnimationPhase::After;
  if (!shouldApplyValue(phase, timing.fill) ||
      (timing.fill == AnimationFill::Remove &&
       time >= selected->begin + selected->repeatDuration)) {
    return std::nullopt;
  }

  const double activeDuration = selected->end - selected->begin;
  const double sampleTime =
      phase == AnimationPhase::Active || !std::isfinite(activeDuration) ? time : selected->end;
  const double cappedTime = std::min(sampleTime, selected->begin + selected->repeatDuration);
  const double progress = computeProgress(
      cappedTime, selected->begin, state.simpleDuration, activeDuration,
      phase == AnimationPhase::After || sampleTime >= selected->begin + selected->repeatDuration);
  double iteration = 0;
  if (std::isfinite(state.simpleDuration) && state.simpleDuration > 0) {
    const double elapsed = cappedTime - selected->begin;
    iteration = std::floor(elapsed / state.simpleDuration);
    if (progress == 1 && iteration > 0) {
      if (const auto completed = CompletedIterationCount(elapsed, state.simpleDuration)) {
        iteration = *completed - 1;
      } else {
        --iteration;
      }
    }
  }
  return AnimationSamplePosition{
      .progress = progress,
      .iteration = iteration,
      .sampleTime = cappedTime,
      .beginTime = selected->begin,
      .repeatingContentEnded = sampleTime >= selected->begin + selected->repeatDuration,
      .phase = phase};
}

bool IsPartialFrozenToOnly(const AnimationSamplePosition& sample,
                           const AnimationTimingComponent& timing,
                           const AnimateValueComponent* value) {
  return value && value->values.empty() && !value->from && value->to &&
         (sample.phase == AnimationPhase::After || sample.repeatingContentEnded) &&
         timing.fill == AnimationFill::Freeze && sample.progress < 1;
}

std::string_view AnimatedAttribute(const SetAnimationComponent* set,
                                   const AnimateValueComponent* value,
                                   const AnimateTransformComponent* transform) {
  return set ? std::string_view(set->attributeName)
             : (value ? std::string_view(value->attributeName)
                      : (transform ? std::string_view(transform->attributeName) : "transform"));
}

void AddAnimationSourceBytes(std::string_view value, std::size_t& sourceBytes) {
  if (sourceBytes <= AnimationResourceBudget::kMaximumSourceBytes) {
    sourceBytes += std::min(value.size(), AnimationResourceBudget::kMaximumSourceBytes + 1);
  }
}

void AddOptionalAnimationSourceBytes(const std::optional<std::string>& value,
                                     std::size_t& sourceBytes) {
  if (value.has_value()) {
    AddAnimationSourceBytes(*value, sourceBytes);
  }
}

std::size_t AnimationSourceBytes(const SetAnimationComponent* setComp,
                                 const AnimateValueComponent* valueComp,
                                 const AnimateTransformComponent* transformComp,
                                 const AnimateMotionComponent* motionComp) {
  std::size_t sourceBytes = 0;
  const auto addValues = [&](const auto& component) {
    sourceBytes += (component.keyTimes.size() + component.keySplines.size()) * sizeof(double);
    AddOptionalAnimationSourceBytes(component.from, sourceBytes);
    AddOptionalAnimationSourceBytes(component.to, sourceBytes);
    AddOptionalAnimationSourceBytes(component.by, sourceBytes);
    for (const std::string& value : component.values) {
      AddAnimationSourceBytes(value, sourceBytes);
      if (sourceBytes > AnimationResourceBudget::kMaximumSourceBytes) {
        break;
      }
    }
  };
  if (setComp) {
    AddAnimationSourceBytes(setComp->attributeName, sourceBytes);
    AddOptionalAnimationSourceBytes(setComp->to, sourceBytes);
    AddOptionalAnimationSourceBytes(setComp->href, sourceBytes);
  } else if (valueComp) {
    addValues(*valueComp);
    AddAnimationSourceBytes(valueComp->attributeName, sourceBytes);
    AddOptionalAnimationSourceBytes(valueComp->href, sourceBytes);
  } else if (transformComp) {
    addValues(*transformComp);
    AddAnimationSourceBytes(transformComp->attributeName, sourceBytes);
    AddOptionalAnimationSourceBytes(transformComp->href, sourceBytes);
  } else if (motionComp) {
    addValues(*motionComp);
    AddOptionalAnimationSourceBytes(motionComp->path, sourceBytes);
    AddAnimationSourceBytes(motionComp->rotate, sourceBytes);
    AddOptionalAnimationSourceBytes(motionComp->href, sourceBytes);
    sourceBytes += motionComp->keyPoints.size() * sizeof(double);
  }
  return sourceBytes;
}

/// The `href` of an animation element, taken from whichever animation component carries it.
const std::optional<std::string>& AnimationHref(Registry& registry, Entity entity) {
  if (const auto* setComp = registry.try_get<SetAnimationComponent>(entity)) {
    return setComp->href;
  }
  if (const auto* valueComp = registry.try_get<AnimateValueComponent>(entity)) {
    return valueComp->href;
  }
  if (const auto* motion = registry.try_get<AnimateMotionComponent>(entity)) {
    return motion->href;
  }
  return registry.get<AnimateTransformComponent>(entity).href;
}

/// Resolve live authored targeting without refreshing typed animation state under a read lock.
Entity ResolveAuthoredAnimationTarget(Registry& registry, Entity entity,
                                      AnimationResourceBudget& budget) {
  const auto* attributes = registry.try_get<donner::components::AttributesComponent>(entity);
  if (!attributes) {
    return resolveTargetByHrefOrParent(registry, entity, AnimationHref(registry, entity), budget);
  }
  auto href = attributes->getAttribute("href");
  if (!href) {
    href = xml::components::FindXLinkAttribute(registry, entity, *attributes, "href");
  }
  if (!href) {
    return resolveTargetByHrefOrParent(registry, entity, std::nullopt, budget);
  }
  if (!budget.reserveSourceBytes(href->size())) {
    return entt::null;
  }
  return resolveTargetByHrefOrParent(registry, entity, std::string(std::string_view(*href)),
                                     budget);
}

/// Whether an empty string is a value of \p attribute, rather than the absence of a value.
bool AcceptsEmptyValue(std::string_view attribute) {
  return attribute == "href" || attribute == "xlink:href" || attribute == "result" ||
         attribute == "d" || attribute == "gradientTransform" || attribute == "patternTransform";
}

bool ValidTransformAttribute(Registry& registry, Entity target, std::string_view name) {
  const auto* type = registry.try_get<ElementTypeComponent>(target);
  if (!type) {
    return false;
  }
  if (name == "transform") {
    return true;
  }
  if (name == "gradientTransform") {
    return type->type() == ElementType::LinearGradient ||
           type->type() == ElementType::RadialGradient;
  }
  return name == "patternTransform" && type->type() == ElementType::Pattern;
}

using ContextualRecipes =
    VectorMap<Entity, VectorMap<std::string, std::vector<ContextualLengthSample>>>;

constexpr std::size_t kMaximumFrozenSandwichDepth = 256;

struct FrozenLowerLayer {
  Entity entity = entt::null;
  AnimationSamplePosition sample;
  const SetAnimationComponent* set = nullptr;
  const AnimateValueComponent* value = nullptr;
  const AnimateTransformComponent* transform = nullptr;
};

bool ContainsContextAttribute(std::span<const std::string_view> attributes,
                              std::string_view attribute) {
  return std::find(attributes.begin(), attributes.end(), attribute) != attributes.end();
}

/// Whether \p type is a basic shape or a path, which are the elements that have `pathLength`.
bool IsShapeElement(ElementType type) {
  static constexpr std::array kShapes = {
      ElementType::Circle,  ElementType::Ellipse,  ElementType::Line, ElementType::Path,
      ElementType::Polygon, ElementType::Polyline, ElementType::Rect};
  return std::find(kShapes.begin(), kShapes.end(), type) != kShapes.end();
}

bool ElementNeedsInstanceValueContext(ElementType type, std::string_view attribute) {
  static constexpr std::array<std::string_view, 6> kRect = {"x",      "y",  "width",
                                                            "height", "rx", "ry"};
  static constexpr std::array<std::string_view, 3> kCircle = {"cx", "cy", "r"};
  static constexpr std::array<std::string_view, 4> kEllipse = {"cx", "cy", "rx", "ry"};
  static constexpr std::array<std::string_view, 4> kLine = {"x1", "y1", "x2", "y2"};
  static constexpr std::array<std::string_view, 6> kText = {"textLength", "x",  "y",
                                                            "dx",         "dy", "rotate"};
  static constexpr std::array<std::string_view, 2> kTextPath = {"textLength", "startOffset"};
  static constexpr std::array<std::string_view, 4> kMarker = {"markerWidth", "markerHeight", "refX",
                                                              "refY"};
  switch (type) {
    case ElementType::Rect: return ContainsContextAttribute(kRect, attribute);
    case ElementType::Circle: return ContainsContextAttribute(kCircle, attribute);
    case ElementType::Ellipse: return ContainsContextAttribute(kEllipse, attribute);
    case ElementType::Line: return ContainsContextAttribute(kLine, attribute);
    case ElementType::Text:
    case ElementType::TSpan:
    case ElementType::A: return ContainsContextAttribute(kText, attribute);
    case ElementType::TextPath: return ContainsContextAttribute(kTextPath, attribute);
    case ElementType::Marker: return ContainsContextAttribute(kMarker, attribute);
    default: return false;
  }
}

bool NeedsInstanceValueContext(Registry& registry, Entity target, std::string_view attribute) {
  if (attribute == "font-size" || IsContextualScalarAttribute(attribute) ||
      IsContextualPaintAttribute(attribute)) {
    return true;
  }
  const auto* type = registry.try_get<ElementTypeComponent>(target);
  if (!type) {
    return false;
  }
  if (registry.all_of<FilterPrimitiveComponent>(target) &&
      (attribute == "x" || attribute == "y" || attribute == "width" || attribute == "height")) {
    return true;
  }
  if (attribute == "pathLength") {
    return IsShapeElement(type->type());
  }
  return ElementNeedsInstanceValueContext(type->type(), attribute);
}

bool AppendContextualLengthSample(std::vector<ContextualLengthSample>& samples,
                                  const SetAnimationComponent* set,
                                  const AnimateValueComponent* value, double progress,
                                  double iteration, bool usesFrozenUnderlying,
                                  std::shared_ptr<const ContextualLengthRecipe> frozenUnderlying,
                                  AnimationResourceBudget& budget) {
  const std::size_t sourceBytes = AnimationSourceBytes(set, value, nullptr, nullptr);
  const std::size_t keyframes = value ? value->values.size() : 0;
  if (keyframes > AnimationResourceBudget::kMaximumOutputBytes / (2 * sizeof(std::string))) {
    return budget.reserveOutput(AnimationResourceBudget::kMaximumOutputBytes + 1);
  }
  const std::size_t retained =
      2 * (sizeof(ContextualLengthSample) + sourceBytes + keyframes * sizeof(std::string)) + 256;
  if (!budget.reserveOutput(retained)) {
    return false;
  }
  ContextualLengthSample sample;
  sample.progress = progress;
  sample.iteration = iteration;
  sample.usesFrozenUnderlying = usesFrozenUnderlying;
  sample.frozenUnderlying = std::move(frozenUnderlying);
  if (set) {
    sample.declaration = *set;
  } else {
    sample.declaration = *value;
  }
  samples.push_back(std::move(sample));
  return true;
}

bool RetainContextualLength(ContextualRecipes& recipes, Entity target, std::string_view attribute,
                            const SetAnimationComponent* set, const AnimateValueComponent* value,
                            double progress, double iteration, bool usesFrozenUnderlying,
                            std::shared_ptr<const ContextualLengthRecipe> frozenUnderlying,
                            AnimationResourceBudget& budget) {
  auto& samples = recipes[target][std::string(attribute)];
  return AppendContextualLengthSample(samples, set, value, progress, iteration,
                                      usesFrozenUnderlying, std::move(frozenUnderlying), budget);
}

std::optional<std::vector<FrozenLowerLayer>> CollectFrozenLowerLayers(
    Registry& registry, std::span<const Entity> documentAnimations, Entity upperAnimation,
    const AnimationSamplePosition& upperSample, Entity target, std::string_view attribute,
    bool contextualOnly, AnimationResourceBudget& budget) {
  const auto upperOrder =
      std::find(documentAnimations.begin(), documentAnimations.end(), upperAnimation);
  if (upperOrder == documentAnimations.end()) {
    return std::vector<FrozenLowerLayer>{};
  }

  std::vector<FrozenLowerLayer> result;
  for (auto it = documentAnimations.begin(); it != documentAnimations.end(); ++it) {
    const Entity entity = *it;
    if (entity == upperAnimation || !budget.reserveReferenceWork(attribute.size() + 1)) {
      if (budget.rejected()) {
        return std::nullopt;
      }
      continue;
    }
    const auto* set = registry.try_get<SetAnimationComponent>(entity);
    const auto* value = registry.try_get<AnimateValueComponent>(entity);
    const auto* transform = registry.try_get<AnimateTransformComponent>(entity);
    if ((!set && !value && !transform) || (contextualOnly && !set && !value) ||
        AnimatedAttribute(set, value, transform) != attribute) {
      continue;
    }
    auto& state = registry.get<AnimationStateComponent>(entity);
    state.targetEntity = ResolveAuthoredAnimationTarget(registry, entity, budget);
    if (budget.rejected()) {
      return std::nullopt;
    }
    if (state.targetEntity != target) {
      continue;
    }
    const auto sample = SamplePositionAtTime(state, registry.get<AnimationTimingComponent>(entity),
                                             upperSample.sampleTime);
    if (!sample || sample->beginTime > upperSample.beginTime ||
        (sample->beginTime == upperSample.beginTime && it >= upperOrder)) {
      continue;
    }
    result.push_back(FrozenLowerLayer{
        .entity = entity, .sample = *sample, .set = set, .value = value, .transform = transform});
  }
  std::stable_sort(result.begin(), result.end(), [](const auto& first, const auto& second) {
    return first.sample.beginTime < second.sample.beginTime;
  });
  return result;
}

std::shared_ptr<const ContextualLengthRecipe> BuildFrozenContextualUnderlying(
    Registry& registry, std::span<const Entity> documentAnimations, Entity upperAnimation,
    const AnimationSamplePosition& upperSample, Entity target, std::string_view attribute,
    AnimationResourceBudget& budget, std::size_t depth) {
  if (depth >= kMaximumFrozenSandwichDepth) {
    budget.reserveOutput(AnimationResourceBudget::kMaximumOutputBytes + 1);
    return nullptr;
  }

  const auto lowerLayers = CollectFrozenLowerLayers(registry, documentAnimations, upperAnimation,
                                                    upperSample, target, attribute, true, budget);
  if (!lowerLayers) {
    return nullptr;
  }
  std::vector<ContextualLengthSample> samples;
  for (const auto& layer : *lowerLayers) {
    const auto& timing = registry.get<AnimationTimingComponent>(layer.entity);
    std::shared_ptr<const ContextualLengthRecipe> frozenUnderlying;
    const bool usesFrozenUnderlying = IsPartialFrozenToOnly(layer.sample, timing, layer.value);
    if (usesFrozenUnderlying) {
      frozenUnderlying =
          BuildFrozenContextualUnderlying(registry, documentAnimations, layer.entity, layer.sample,
                                          target, attribute, budget, depth + 1);
      if (budget.rejected()) {
        return nullptr;
      }
    }
    if (!AppendContextualLengthSample(samples, layer.set, layer.value, layer.sample.progress,
                                      layer.sample.iteration, usesFrozenUnderlying,
                                      std::move(frozenUnderlying), budget)) {
      return nullptr;
    }
  }
  if (samples.empty()) {
    return nullptr;
  }
  auto result = ContextualLengthRecipe::Create(std::move(samples));
  if (!result) {
    budget.reserveOutput(AnimationResourceBudget::kMaximumOutputBytes + 1);
  }
  return result;
}

/// Value beneath an animation layer.
struct UnderlyingValue {
  std::string value;      ///< Serialized value.
  bool combined = false;  ///< Whether \ref IsCombinedAnimationValue holds for the value.
};

std::optional<UnderlyingValue> RebuildFrozenUnderlyingValue(
    Registry& registry, std::span<const Entity> documentAnimations, Entity upperAnimation,
    const AnimationSamplePosition& upperSample, Entity target, std::string_view attribute,
    const std::string& base, const AnimationValueContext& context, AnimationResourceBudget& budget,
    std::size_t depth) {
  if (depth >= kMaximumFrozenSandwichDepth) {
    budget.reserveOutput(AnimationResourceBudget::kMaximumOutputBytes + 1);
    return std::nullopt;
  }

  const auto lowerLayers = CollectFrozenLowerLayers(registry, documentAnimations, upperAnimation,
                                                    upperSample, target, attribute, false, budget);
  if (!lowerLayers) {
    return std::nullopt;
  }
  UnderlyingValue underlying{base};
  for (const auto& layer : *lowerLayers) {
    const auto& timing = registry.get<AnimationTimingComponent>(layer.entity);
    UnderlyingValue layerUnderlying = underlying;
    if (IsPartialFrozenToOnly(layer.sample, timing, layer.value)) {
      auto frozen =
          RebuildFrozenUnderlyingValue(registry, documentAnimations, layer.entity, layer.sample,
                                       target, attribute, base, context, budget, depth + 1);
      if (!frozen) {
        return std::nullopt;
      }
      layerUnderlying = std::move(*frozen);
    }
    if (!budget.reserveSourceBytes(
            AnimationSourceBytes(layer.set, layer.value, layer.transform, nullptr))) {
      return std::nullopt;
    }
    const auto sampled =
        SampleAnimationValue(layer.sample.progress, layer.sample.iteration, layer.set, layer.value,
                             layer.transform, layerUnderlying.value, context, &budget);
    if (budget.rejected()) {
      return std::nullopt;
    }
    if (!sampled) {
      continue;
    }
    if (sampled->second.empty() && !AcceptsEmptyValue(sampled->first)) {
      continue;
    }
    if (!budget.reserveOutput(sampled->second.size())) {
      return std::nullopt;
    }
    underlying = {sampled->second, IsCombinedAnimationValue(layer.value, layer.sample.iteration,
                                                            layerUnderlying.combined)};
  }
  return underlying;
}

bool ProcessContextualAnimation(Registry& registry, std::span<const Entity> documentAnimations,
                                Entity entity, const AnimationSamplePosition& sample,
                                const AnimationTimingComponent& timing, Entity target,
                                std::string_view attribute, const SetAnimationComponent* setComp,
                                const AnimateValueComponent* valueComp, ContextualRecipes& recipes,
                                AnimationResourceBudget& budget) {
  std::shared_ptr<const ContextualLengthRecipe> frozenUnderlying;
  const bool partial = IsPartialFrozenToOnly(sample, timing, valueComp);
  if (partial) {
    frozenUnderlying = BuildFrozenContextualUnderlying(registry, documentAnimations, entity, sample,
                                                       target, attribute, budget, 0);
    if (budget.rejected()) {
      return false;
    }
  }
  return RetainContextualLength(recipes, target, attribute, setComp, valueComp, sample.progress,
                                sample.iteration, partial, std::move(frozenUnderlying), budget);
}

bool NeedsUnderlyingValue(const AnimateValueComponent* value,
                          const AnimateTransformComponent* transform,
                          const AnimateMotionComponent* motion) {
  return motion || (value && (value->additive || (value->values.empty() && !value->from))) ||
         (transform && (transform->additive || (!transform->from && transform->by)));
}

bool UsesContextualValue(Registry& registry, Entity target, std::string_view attribute,
                         const SetAnimationComponent* set, const AnimateValueComponent* value) {
  return (set || value) && NeedsInstanceValueContext(registry, target, attribute);
}

std::optional<UnderlyingValue> ResolveOrdinaryUnderlying(
    Registry& registry, std::span<const Entity> documentAnimations, Entity entity,
    const AnimationSamplePosition& sample, const AnimationTimingComponent& timing, Entity target,
    std::string_view attribute, const AnimateValueComponent* valueComp,
    const AnimateTransformComponent* transformComp, const AnimateMotionComponent* motionComp,
    const AnimationValueContext& context, AnimationResourceBudget& budget) {
  const bool needsUnderlying = NeedsUnderlyingValue(valueComp, transformComp, motionComp);
  auto underlying = needsUnderlying
                        ? UnderlyingAnimationValue(registry, target, attribute, context, budget)
                        : std::optional(std::string{});
  if (budget.rejected()) {
    return std::nullopt;
  }
  if (!underlying) {
    return std::nullopt;
  }
  if (!IsPartialFrozenToOnly(sample, timing, valueComp)) {
    const auto* values = registry.try_get<AnimatedValuesComponent>(target);
    return UnderlyingValue{std::move(*underlying),
                           values && values->combined.contains(std::string(attribute))};
  }
  const auto base = BaseAnimationValue(registry, target, attribute, context, budget);
  if (budget.rejected() || !base) {
    return std::nullopt;
  }
  return RebuildFrozenUnderlyingValue(registry, documentAnimations, entity, sample, target,
                                      attribute, *base, context, budget, 0);
}

std::optional<std::pair<std::string, std::string>> SampleOrdinaryOverride(
    Registry& registry, Entity entity, Entity target, const AnimationSamplePosition& sample,
    const SetAnimationComponent* setComp, const AnimateValueComponent* valueComp,
    const AnimateTransformComponent* transformComp, const AnimateMotionComponent* motionComp,
    const std::string& underlying, const AnimationValueContext& context,
    VectorMap<Entity, std::string>& motionBases, AnimationResourceBudget& budget) {
  if (!motionComp) {
    return SampleAnimationValue(sample.progress, sample.iteration, setComp, valueComp,
                                transformComp, underlying, context, &budget);
  }
  auto motionSample = SampleAnimationMotion(registry, entity, *motionComp, sample.progress,
                                            sample.iteration, budget);
  std::string& motion = motionSample.transform;
  const auto [base, inserted] = motionBases.tryEmplace(target, underlying);
  const std::string& prefix = motionSample.additive ? underlying : base->second;
  if (!motion.empty() && !prefix.empty()) {
    motion = prefix + " " + motion;
  }
  return std::pair<std::string, std::string>{"transform", std::move(motion)};
}

bool StoreAnimationOverride(Registry& registry, Entity target,
                            std::optional<std::pair<std::string, std::string>> sampled,
                            bool combined, AnimationResourceBudget& budget) {
  if (budget.rejected()) {
    return false;
  }
  if (!sampled) {
    return true;
  }
  if (sampled->second.empty() && !AcceptsEmptyValue(sampled->first)) {
    return true;
  }
  if (!budget.reserveOutput(sampled->second.size())) {
    return false;
  }
  auto& values = registry.get_or_emplace<AnimatedValuesComponent>(target);
  if (combined) {
    values.combined.insert(sampled->first);
  } else {
    values.combined.erase(sampled->first);
  }
  values.overrides[std::move(sampled->first)] = std::move(sampled->second);
  return true;
}

bool ProcessAnimation(Registry& registry, Entity entity, double documentTime,
                      AnimationResourceBudget& resourceBudget,
                      VectorMap<Entity, std::string>& motionBases, ContextualRecipes& recipes,
                      std::span<const Entity> documentAnimations) {
  const auto& timing = registry.get<AnimationTimingComponent>(entity);
  auto& state = registry.get_or_emplace<AnimationStateComponent>(entity);
  const auto* setComp = registry.try_get<SetAnimationComponent>(entity);
  const auto* valueComp = registry.try_get<AnimateValueComponent>(entity);
  const auto* transformComp = registry.try_get<AnimateTransformComponent>(entity);
  const auto* motionComp = registry.try_get<AnimateMotionComponent>(entity);

  if (!resourceBudget.reserveAnimation(
          AnimationSourceBytes(setComp, valueComp, transformComp, motionComp))) {
    return false;
  }
  state.targetEntity = resolveTargetByHrefOrParent(registry, entity,
                                                   AnimationHref(registry, entity), resourceBudget);
  if (resourceBudget.rejected()) {
    return false;
  }
  if (!registry.valid(state.targetEntity)) {
    return true;
  }
  if (!IsAnimationInSvgNamespace(registry, state.targetEntity)) {
    return true;
  }

  if (transformComp &&
      !ValidTransformAttribute(registry, state.targetEntity, transformComp->attributeName)) {
    return true;
  }

  const auto sample = SamplePositionAtTime(state, timing, documentTime);
  if (!sample) {
    return true;
  }
  const std::string_view attribute = AnimatedAttribute(setComp, valueComp, transformComp);
  if (UsesContextualValue(registry, state.targetEntity, attribute, setComp, valueComp)) {
    return ProcessContextualAnimation(registry, documentAnimations, entity, *sample, timing,
                                      state.targetEntity, attribute, setComp, valueComp, recipes,
                                      resourceBudget);
  }
  const auto context =
      setComp ? AnimationValueContext{}
              : AnimationContextFor(registry, state.targetEntity, attribute, resourceBudget);
  auto underlyingValue = ResolveOrdinaryUnderlying(
      registry, documentAnimations, entity, *sample, timing, state.targetEntity, attribute,
      valueComp, transformComp, motionComp, context, resourceBudget);
  if (!underlyingValue) {
    return !resourceBudget.rejected();
  }
  auto sampled = SampleOrdinaryOverride(
      registry, entity, state.targetEntity, *sample, setComp, valueComp, transformComp, motionComp,
      underlyingValue->value, context, motionBases, resourceBudget);
  return StoreAnimationOverride(
      registry, state.targetEntity, std::move(sampled),
      IsCombinedAnimationValue(valueComp, sample->iteration, underlyingValue->combined),
      resourceBudget);
}

void ClearSampledAnimationValues(Registry& registry, VectorSet<Entity>* invalidatedText = nullptr) {
  bool hadPathLength = false;
  for (auto [entity, values] : registry.view<AnimatedValuesComponent>().each()) {
    const bool hadContextualValues = !values.contextualLengths.empty();
    hadPathLength |= values.contextualLengths.contains("pathLength");
    values.overrides.clear();
    values.combined.clear();
    values.contextualLengths.clear();
    if (hadContextualValues && (!invalidatedText || invalidatedText->insert(entity))) {
      InvalidateAnimatedText(registry, entity);
    }
  }
  if (hadPathLength) {
    InvalidateAllTextPaths(registry);
  }
}

void PublishContextualRecipes(Registry& registry, ContextualRecipes& recipes,
                              const AnimationResourceBudget& budget,
                              VectorSet<Entity>& invalidatedText) {
  if (budget.rejected()) {
    return;
  }
  bool hasPathLength = false;
  for (auto& [target, attributes] : recipes) {
    auto& values = registry.get_or_emplace<AnimatedValuesComponent>(target);
    for (auto& [attribute, samples] : attributes) {
      hasPathLength |= attribute == "pathLength";
      const auto recipe = ContextualLengthRecipe::Create(std::move(samples));
      if (!recipe) {
        ClearSampledAnimationValues(registry, &invalidatedText);
        return;
      }
      values.contextualLengths.emplace(attribute, recipe);
      if (invalidatedText.insert(target)) {
        InvalidateAnimatedText(registry, target);
      }
    }
  }
  if (hasPathLength) {
    InvalidateAllTextPaths(registry);
  }
}

/// Higher layers add to the unclamped value, so this runs after the last one.
void ClampCombinedOverrides(Registry& registry) {
  for (auto [entity, values] : registry.view<AnimatedValuesComponent>().each()) {
    for (const std::string& name : values.combined) {
      std::string& value = values.overrides.at(name);
      value = ClampCombinedAnimationValue(name, std::move(value));
    }
  }
}

void RemoveEmptyAnimationValues(Registry& registry) {
  for (auto [entity, values] : registry.view<AnimatedValuesComponent>().each()) {
    if (values.overrides.empty() && values.contextualLengths.empty()) {
      registry.remove<AnimatedValuesComponent>(entity);
    }
  }
}

std::string_view MouseEventName(EventType type) {
  switch (type) {
    case EventType::Click: return "click";
    case EventType::DblClick: return "dblclick";
    case EventType::MouseDown: return "mousedown";
    case EventType::MouseUp: return "mouseup";
    case EventType::MouseMove: return "mousemove";
    case EventType::MouseEnter: return "mouseenter";
    case EventType::MouseLeave: return "mouseleave";
    case EventType::MouseOver: return "mouseover";
    case EventType::MouseOut: return "mouseout";
    default: return {};
  }
}

VectorSet<Entity> MouseEventPath(Registry& registry, Entity target, bool bubbles) {
  VectorSet<Entity> path;
  constexpr std::size_t kMaximumEventDepth = 4096;
  while (registry.valid(target) && path.size() < kMaximumEventDepth && path.insert(target)) {
    const auto* tree = registry.try_get<donner::components::TreeComponent>(target);
    if (!bubbles || tree == nullptr) {
      break;
    }
    target = tree->parent();
  }
  return path;
}

struct PendingAnimationEvent {
  Entity animation;
  bool begin;
  std::vector<double> instances;
};

bool ReservePendingHistory(std::vector<PendingAnimationEvent>& pending,
                           AnimationResourceBudget& budget) {
  if (pending.size() == pending.capacity()) {
    const std::size_t capacity = std::max<std::size_t>(16, pending.capacity() * 2);
    if (!budget.reserveOutput(capacity * sizeof(PendingAnimationEvent))) {
      return false;
    }
    pending.reserve(capacity);
  }
  return budget.reserveOutput(1024 * sizeof(double));
}

bool StageEventInstance(Registry& registry, Entity animation, bool begin, double time,
                        AnimationResourceBudget& budget,
                        std::vector<PendingAnimationEvent>& pending,
                        std::optional<std::size_t>& historyIndex) {
  if (!std::isfinite(time)) {
    return true;
  }
  const auto& state = registry.get<AnimationStateComponent>(animation);
  const auto& original = begin ? state.eventBeginTimes : state.eventEndTimes;
  const auto& instances = historyIndex ? pending[*historyIndex].instances : original;
  if (!budget.reserveReferenceWork(2 * instances.size() + 1)) {
    return false;
  }
  if (std::binary_search(instances.begin(), instances.end(), time)) {
    return true;
  }
  if (instances.size() >= 1024) {
    return false;
  }
  if (!historyIndex) {
    if (!ReservePendingHistory(pending, budget)) {
      return false;
    }
    PendingAnimationEvent history{animation, begin, {}};
    history.instances.reserve(1024);
    history.instances.assign(original.begin(), original.end());
    historyIndex = pending.size();
    pending.push_back(std::move(history));
  }
  return InsertAnimationInstance(pending[*historyIndex].instances, time);
}

Entity ResolveAnimationEventSource(Registry& registry, const AnimationTimeSpecifier& spec,
                                   Entity defaultTarget, AnimationResourceBudget& budget) {
  return spec.sourceId.empty() ? defaultTarget
                               : FindAnimationReference(registry, spec.sourceId, budget);
}

bool StageMatchingEvents(Registry& registry, Entity animation,
                         const std::optional<std::string>& value, Entity defaultTarget,
                         std::string_view event, const VectorSet<Entity>& path, double time,
                         bool begin, bool futureOnly, AnimationResourceBudget& budget,
                         std::vector<PendingAnimationEvent>& pending) {
  if (!value) {
    return true;
  }
  const auto specs = ParseAnimationTimeList(*value);
  if (!specs) {
    return false;
  }
  std::optional<std::size_t> historyIndex;
  for (const auto& spec : *specs) {
    if (spec.kind != AnimationTimeSpecifier::Kind::Event || spec.event != event) {
      continue;
    }
    const Entity source = ResolveAnimationEventSource(registry, spec, defaultTarget, budget);
    if (budget.rejected()) {
      return false;
    }
    if (path.contains(source) && (!futureOnly || spec.offset > 0) &&
        !StageEventInstance(registry, animation, begin, time + spec.offset, budget, pending,
                            historyIndex)) {
      return false;
    }
  }
  return true;
}

bool StageAnimationMouseEvent(Registry& registry, Entity entity,
                              const AnimationTimingComponent& timing, std::string_view eventName,
                              const VectorSet<Entity>& path, double time,
                              AnimationResourceBudget& budget,
                              std::vector<PendingAnimationEvent>& pending) {
  const auto& state = registry.get<AnimationStateComponent>(entity);
  const Entity target =
      resolveTargetByHrefOrParent(registry, entity, AnimationHref(registry, entity), budget);
  return !budget.rejected() &&
         StageMatchingEvents(registry, entity, timing.endValue, target, eventName, path, time,
                             false, state.phase != AnimationPhase::Active, budget, pending) &&
         StageMatchingEvents(registry, entity, timing.beginValue, target, eventName, path, time,
                             true, false, budget, pending);
}

bool CommitAnimationEvents(Registry& registry, std::vector<PendingAnimationEvent>& pending) {
  for (auto& event : pending) {
    auto& state = registry.get<AnimationStateComponent>(event.animation);
    auto& instances = event.begin ? state.eventBeginTimes : state.eventEndTimes;
    instances.swap(event.instances);
  }
  return !pending.empty();
}

}  // namespace

bool IsAnimationInSvgNamespace(Registry& registry, Entity entity) {
  const auto& namespaces = registry.ctx().get<xml::components::XMLNamespaceContext>();
  for (std::size_t depth = 0; depth < 4096; ++depth) {
    const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
    if (!tree) {
      return false;
    }
    const auto uri = namespaces.getNamespaceUri(registry, entity, tree->tagName().namespacePrefix);
    if ((uri && *uri != "http://www.w3.org/2000/svg") ||
        (!uri && !tree->tagName().namespacePrefix.empty())) {
      return false;
    }
    if (tree->parent() == entt::null) {
      return true;
    }
    entity = tree->parent();
  }
  return false;
}

bool CollectAnimationEntity(Registry& registry, Entity current, AnimationCollectionMode mode,
                            std::size_t& declarations, std::vector<Entity>& result) {
  if (!registry.any_of<SetAnimationComponent, AnimateValueComponent, AnimateTransformComponent,
                       AnimateMotionComponent>(current)) {
    return true;
  }
  if (++declarations > AnimationResourceBudget::kMaximumAnimations) {
    result.resize(AnimationResourceBudget::kMaximumAnimations + 1, entt::null);
    return false;
  }
  if (HasSvgNamespace(registry, current) && IsAnimationInSvgNamespace(registry, current)) {
    result.push_back(current);
  } else if (mode == AnimationCollectionMode::DiscardExcludedState) {
    registry.remove<AnimationStateComponent>(current);
  }
  return result.size() <= AnimationResourceBudget::kMaximumAnimations;
}

Entity NextAnimationTraversalEntity(Registry& registry, Entity current, Entity root) {
  const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
  if (!tree) {
    return entt::null;
  }
  if (tree->firstChild() != entt::null) {
    return tree->firstChild();
  }
  while (tree && tree->nextSibling() == entt::null) {
    if (current == root) {
      return entt::null;
    }
    current = tree->parent();
    tree = registry.try_get<donner::components::TreeComponent>(current);
  }
  return tree ? tree->nextSibling() : entt::null;
}

std::vector<Entity> CollectAnimationEntities(Registry& registry, AnimationCollectionMode mode) {
  std::vector<Entity> result;
  const Entity root = registry.ctx().get<SVGDocumentContext>().rootEntity;
  Entity current = root;
  std::size_t visited = 0;
  std::size_t declarations = 0;
  while (current != entt::null && ++visited <= 1024 * 1024) {
    if (!CollectAnimationEntity(registry, current, mode, declarations, result)) {
      break;
    }
    current = NextAnimationTraversalEntity(registry, current, root);
  }
  if (current != entt::null && visited > 1024 * 1024) {
    result.resize(AnimationResourceBudget::kMaximumAnimations + 1, entt::null);
  }
  return result;
}

bool AnimationSystem::isAnimationTarget(Registry& registry, Entity targetEntity) const {
  if (!IsEntityAttachedToDocument(registry, targetEntity) ||
      !IsAnimationInSvgNamespace(registry, targetEntity)) {
    return false;
  }

  const auto animations = CollectAnimationEntities(registry);
  if (animations.size() > AnimationResourceBudget::kMaximumAnimations) {
    return true;
  }
  AnimationResourceBudget budget;
  for (const Entity entity : animations) {
    const Entity resolved = ResolveAuthoredAnimationTarget(registry, entity, budget);
    if (budget.rejected()) {
      return true;
    }
    if (resolved == targetEntity) {
      return true;
    }
  }

  return false;
}

Entity AnimationSystem::animationTarget(Registry& registry, Entity animation) const {
  if (!IsEntityAttachedToDocument(registry, animation) ||
      !IsAnimationInSvgNamespace(registry, animation)) {
    return entt::null;
  }
  AnimationResourceBudget budget;
  const Entity target = ResolveAuthoredAnimationTarget(registry, animation, budget);
  return !budget.rejected() && registry.valid(target) && IsAnimationInSvgNamespace(registry, target)
             ? target
             : entt::null;
}

std::optional<double> AnimationSystem::currentIntervalBegin(Registry& registry,
                                                            Entity animation) const {
  if (registry.ctx().get<ResourceManagerContext>().processingMode() ==
      ProcessingMode::SecureStatic) {
    return std::nullopt;
  }
  const auto animations = CollectAnimationEntities(registry);
  const double time = registry.ctx().get<SVGDocumentContext>().documentTime;
  if (std::find(animations.begin(), animations.end(), animation) == animations.end() ||
      !ResolveAnimationTimeline(registry, animations, time)) {
    return std::nullopt;
  }
  // Intervals are sorted and do not overlap, so the first one still to end is active or next.
  const auto& intervals = registry.get<AnimationStateComponent>(animation).intervals;
  const auto current = std::find_if(intervals.begin(), intervals.end(),
                                    [&](const auto& interval) { return time < interval.end; });
  return current != intervals.end() ? std::optional(current->begin) : std::nullopt;
}

std::optional<double> AnimationSystem::definedSimpleDuration(const Registry& registry,
                                                             Entity animation) const {
  // The parsed timing component may be stale, and refreshing it would need write access.
  const auto* attributes = registry.try_get<donner::components::AttributesComponent>(animation);
  const auto value = attributes ? attributes->getAttribute("dur") : std::nullopt;
  if (!value) {
    return std::nullopt;
  }
  const auto clock = parser::ClockValueParser::Parse(std::string_view(*value));
  if (clock.hasError()) {
    return std::nullopt;
  }
  const double duration = clock.result().seconds();
  return duration > 0 && std::isfinite(duration) ? std::optional(duration) : std::nullopt;
}

bool AnimationSystem::dispatchMouseEvent(Registry& registry, Entity targetEntity, EventType type,
                                         double documentTime) {
  return dispatchEvent(registry, targetEntity, MouseEventName(type), eventBubbles(type),
                       documentTime);
}

bool AnimationSystem::dispatchEvent(Registry& registry, Entity targetEntity, std::string_view name,
                                    bool bubbles, double documentTime,
                                    std::span<const Entity> instancePath) {
  if (name.empty() || name.size() > 128 || !registry.valid(targetEntity) ||
      !std::isfinite(documentTime)) {
    return false;
  }
  const auto animations =
      CollectAnimationEntities(registry, AnimationCollectionMode::DiscardExcludedState);
  AnimationResourceBudget budget;
  if (!ResolveAnimationTimeline(registry, animations, documentTime, budget)) {
    return false;
  }
  auto path = MouseEventPath(registry, targetEntity, bubbles);
  for (Entity instanceSource : instancePath) {
    path.insert(instanceSource);
  }
  std::vector<PendingAnimationEvent> pending;
  for (Entity entity : animations) {
    const auto& timing = registry.get<AnimationTimingComponent>(entity);
    std::size_t sourceBytes = 0;
    AddOptionalAnimationSourceBytes(timing.beginValue, sourceBytes);
    AddOptionalAnimationSourceBytes(timing.endValue, sourceBytes);
    if (!budget.reserveAnimation(sourceBytes) ||
        !StageAnimationMouseEvent(registry, entity, timing, name, path, documentTime, budget,
                                  pending)) {
      return false;
    }
  }
  return CommitAnimationEvents(registry, pending);
}

void AnimationSystem::advance(Registry& registry, double documentTime,
                              std::vector<ParseDiagnostic>* /*outWarnings*/) {
  if (registry.ctx().contains<AnimationResourceBudget>()) {
    registry.ctx().erase<AnimationResourceBudget>();
  }
  auto& resourceBudget = registry.ctx().emplace<AnimationResourceBudget>();
  if (const auto* context = registry.ctx().find<AnimationContextualWorkContext>()) {
    resourceBudget.setContextualWorkBudget(context->budget);
  }
  VectorSet<Entity> invalidatedText;
  ClearSampledAnimationValues(registry, &invalidatedText);

  if (registry.ctx().get<ResourceManagerContext>().processingMode() ==
      ProcessingMode::SecureStatic) {
    registry.clear<AnimatedValuesComponent>();
    return;
  }
  auto animations =
      CollectAnimationEntities(registry, AnimationCollectionMode::DiscardExcludedState);
  if (!ResolveAnimationTimeline(registry, animations, documentTime, resourceBudget)) {
    return;
  }
  const std::vector<Entity> documentAnimations = animations;
  std::stable_sort(animations.begin(), animations.end(), [&](Entity first, Entity second) {
    return registry.get<AnimationStateComponent>(first).beginTime <
           registry.get<AnimationStateComponent>(second).beginTime;
  });
  std::stable_partition(animations.begin(), animations.end(), [&](Entity entity) {
    return !registry.all_of<AnimateMotionComponent>(entity);
  });
  // Coordinate interpolation needs the final sampled unit selection, including inherited units.
  std::stable_partition(animations.begin(), animations.end(), [&](Entity entity) {
    return AnimatesContextAttribute(registry, entity, false);
  });
  std::stable_partition(animations.begin(), animations.end(), [&](Entity entity) {
    return AnimatesContextAttribute(registry, entity, true);
  });
  VectorMap<Entity, std::string> motionBases;
  ContextualRecipes recipes;
  for (std::size_t index = 0; index < animations.size(); ++index) {
    if (!ProcessAnimation(registry, animations[index], documentTime, resourceBudget, motionBases,
                          recipes, documentAnimations)) {
      ClearSampledAnimationValues(registry, &invalidatedText);
      recipes.clear();
      break;
    }
  }

  PublishContextualRecipes(registry, recipes, resourceBudget, invalidatedText);
  ClampCombinedOverrides(registry);
  RemoveEmptyAnimationValues(registry);
}

namespace {

std::optional<double> OptionalMinTime(std::optional<double> a, std::optional<double> b) {
  if (!a.has_value()) {
    return b;
  }
  if (!b.has_value()) {
    return a;
  }
  return std::min(*a, *b);
}

struct DiscreteSteps {
  std::span<const double> times;
  std::size_t count;
};

template <typename Animation>
std::optional<DiscreteSteps> StepsFor(const Animation* animation) {
  if (!animation || animation->calcMode != CalcMode::Discrete || !animation->valid ||
      animation->values.empty()) {
    return std::nullopt;
  }
  const auto& times = animation->keyTimes;
  if (!times.empty() && (times.size() != animation->values.size() || times.front() != 0 ||
                         times.back() > 1 || !std::is_sorted(times.begin(), times.end()))) {
    return std::nullopt;
  }
  return DiscreteSteps{times, animation->values.size()};
}

double NextDiscreteStep(DiscreteSteps steps, const AnimationInterval& interval, double duration,
                        double now) {
  const double elapsed = now - interval.begin;
  const double offset = std::fmod(elapsed, duration);
  const double origin = now - offset;
  double fraction = 1;
  if (steps.times.empty()) {
    fraction = std::min(1.0, (std::floor(offset / duration * steps.count) + 1) / steps.count);
  } else {
    const auto next = std::upper_bound(steps.times.begin(), steps.times.end(), offset / duration);
    if (next != steps.times.end()) {
      fraction = *next;
    }
  }
  const double boundary = std::min(
      {origin + fraction * duration, interval.end, interval.begin + interval.repeatDuration});
  return std::max(std::nextafter(now, std::numeric_limits<double>::infinity()), boundary);
}

bool HasSimpleInterpolation(bool isSet, double duration) {
  return !isSet && std::isfinite(duration) && duration > 0;
}

std::optional<double> NextIntervalChangeTime(const AnimationInterval& interval,
                                             const AnimationTimingComponent& timing,
                                             double simpleDuration, bool isSet, double currentTime,
                                             std::optional<DiscreteSteps> steps) {
  if (interval.begin > currentTime) {
    return std::isfinite(interval.begin) ? std::optional(interval.begin) : std::nullopt;
  }
  if (currentTime < interval.end) {
    const bool interpolates = HasSimpleInterpolation(isSet, simpleDuration);
    if (interpolates && currentTime < interval.begin + interval.repeatDuration) {
      return steps ? NextDiscreteStep(*steps, interval, simpleDuration, currentTime) : currentTime;
    }
    if ((isSet || timing.fill == AnimationFill::Remove) && std::isfinite(interval.end)) {
      return interval.end;
    }
  }
  return std::nullopt;
}

std::optional<double> NextDeclarativeAnimationFrameTime(Registry& registry, double currentTime) {
  if (registry.view<const AnimationTimingComponent>().empty()) {
    return std::nullopt;
  }
  const auto animations =
      CollectAnimationEntities(registry, AnimationCollectionMode::DiscardExcludedState);
  if (animations.empty() || !ResolveAnimationTimeline(registry, animations, currentTime)) {
    return std::nullopt;
  }

  std::optional<double> earliest;
  for (Entity entity : animations) {
    const bool isSet = registry.all_of<SetAnimationComponent>(entity);
    const auto& timing = registry.get<AnimationTimingComponent>(entity);
    const auto& state = registry.get<AnimationStateComponent>(entity);
    auto steps = StepsFor(registry.try_get<AnimateValueComponent>(entity));
    if (!steps) {
      steps = StepsFor(registry.try_get<AnimateTransformComponent>(entity));
    }
    for (const auto& interval : state.intervals) {
      earliest =
          OptionalMinTime(earliest, NextIntervalChangeTime(interval, timing, state.simpleDuration,
                                                           isSet, currentTime, steps));
      if (earliest.has_value() && *earliest <= currentTime) {
        return currentTime;
      }
    }
  }
  return earliest;
}

bool RepeatsFromStart(const AnimationInterval& interval) {
  return !std::isfinite(interval.end) && std::isinf(interval.repeatDuration) && interval.begin == 0;
}

}  // namespace

std::pair<double, bool> AnimationSystem::previewRange(Registry& registry) {
  const auto animations = CollectAnimationEntities(registry, AnimationCollectionMode::ReadOnly);
  if (!ResolveAnimationTimeline(registry, animations,
                                registry.ctx().get<SVGDocumentContext>().documentTime)) {
    return {};
  }
  double extent = 0;
  bool commonLoop = true;
  bool unbounded = false;
  for (Entity entity : animations) {
    const auto& state = registry.get<AnimationStateComponent>(entity);
    for (const auto& interval : state.intervals) {
      unbounded |= !std::isfinite(interval.end);
      const bool loop = RepeatsFromStart(interval);
      const double end =
          std::isfinite(interval.end) ? interval.end : interval.begin + state.simpleDuration;
      commonLoop &= loop && (extent == 0 || extent == end);
      if (std::isfinite(end)) {
        extent = std::max(extent, end);
      }
    }
  }
  return {unbounded && !commonLoop ? 0.0 : extent, extent > 0 && commonLoop};
}

std::optional<double> AnimationSystem::nextAnimationFrameTime(Registry& registry,
                                                              bool loadInlineImages) {
  auto& resources = registry.ctx().get<ResourceManagerContext>();
  if (resources.processingMode() == ProcessingMode::SecureStatic) {
    return std::nullopt;
  }
  if (loadInlineImages) {
    resources.loadInlineImageResources();
  }
  const double currentTime = registry.ctx().get<SVGDocumentContext>().documentTime;
  return OptionalMinTime(NextAnimatedImageFrameTime(registry, currentTime),
                         NextDeclarativeAnimationFrameTime(registry, currentTime));
}

}  // namespace donner::svg::components
