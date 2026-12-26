#include "donner/svg/renderer/AnimationPresentation.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/RcString.h"
#include "donner/base/StringUtils.h"
#include "donner/base/VectorMap.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/PolyComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/CssTransform.h"
#include "donner/svg/parser/PointsListParser.h"
#include "donner/svg/parser/TransformParser.h"
#include "donner/svg/properties/PropertyParsing.h"
#include "donner/svg/renderer/AnimationAttributes.h"
#include "donner/svg/renderer/AnimationReferences.h"

namespace donner::svg::components {
namespace {

/// Set of animatable sized-element geometry length attribute names.
bool IsSizedGeometryLengthAttribute(std::string_view attrName) {
  return attrName == "x" || attrName == "y" || attrName == "width" || attrName == "height";
}

/**
 * Backs up base transform component values that the animation override applier mutates in place,
 * so the mutation can be reverted on a later frame when the animation is no longer active (or
 * targets a different value). Geometry overrides (`points`, `d`, and sized-element lengths) live
 * in dedicated presentation components instead so authored geometry getters never observe animated
 * values.
 */
struct AnimationBaseBackup {
  /// Authored attribute values captured before animation overrides.
  VectorMap<std::string, std::optional<RcString>> authored;
  std::string transformAttribute;
  bool transformCaptured = false;
  bool transformExisted = false;
  std::optional<TransformComponent> transform;
};

const std::optional<RcString>& AuthoredAttributeOrEmpty(
    const VectorMap<std::string, std::optional<RcString>>& authored, std::string_view name) {
  static const std::optional<RcString> kEmpty;
  const auto* found = authored.find(name);
  return found != authored.end() ? found->second : kEmpty;
}

std::optional<RcString> AuthoredAnimationAttribute(Registry& registry, Entity entity,
                                                   std::string_view name) {
  const auto* attributes = registry.try_get<donner::components::AttributesComponent>(entity);
  return attributes ? attributes->getAttribute(xml::XMLQualifiedNameRef(name)) : std::nullopt;
}

AnimationBaseBackup& AnimationBackupFor(Registry& registry, Entity entity) {
  auto& backup = registry.get_or_emplace<AnimationBaseBackup>(entity);
  if (backup.authored.empty()) {
    if (const auto* values = registry.try_get<AnimatedValuesComponent>(entity)) {
      backup.authored.reserve(values->overrides.size());
      for (const auto& [name, value] : values->overrides) {
        backup.authored.tryEmplace(name, AuthoredAnimationAttribute(registry, entity, name));
      }
    }
  }
  return backup;
}

template <typename Property, typename Value>
void SetAnimatedProperty(Property& property, Value&& value) {
  property.substitute(std::forward<Value>(value));
  property.specificity = css::Specificity::Animation();
}

void RestoreAnimatedTransform(Registry& registry, Entity entity, AnimationBaseBackup& backup) {
  auto* transform = registry.try_get<TransformComponent>(entity);
  if (!backup.transformCaptured || !transform ||
      transform->transform.specificity != css::Specificity::Animation()) {
    return;
  }
  const auto source = AuthoredAnimationAttribute(registry, entity, backup.transformAttribute);
  if (source != AuthoredAttributeOrEmpty(backup.authored, backup.transformAttribute)) {
    transform->transform.clear();
    if (source) {
      const auto parsed = parser::TransformParser::ParseCssTransform(*source);
      if (parsed.hasResult()) {
        transform->transform.set(parsed.result(), css::Specificity());
      }
    }
  } else if (backup.transformExisted) {
    *transform = *backup.transform;
  } else {
    registry.remove<TransformComponent>(entity);
  }
  LayoutSystem().invalidate(EntityHandle(registry, entity));
}

void ClearAnimatedGeometryPresentation(Registry& registry) {
  for (const Entity entity : registry.view<AnimatedSizedElementComponent>()) {
    LayoutSystem().invalidate(EntityHandle(registry, entity));
  }
  registry.clear<AnimatedSizedElementComponent>();
  for (const Entity entity : registry.view<AnimatedPolyComponent>()) {
    registry.remove<ComputedPathComponent>(entity);
  }
  registry.clear<AnimatedPolyComponent>();
  for (const Entity entity : registry.view<AnimatedPathComponent>()) {
    registry.remove<ComputedPathComponent>(entity);
  }
  registry.clear<AnimatedPathComponent>();
}

}  // namespace

const TransformComponent* BaseTransform(const Registry& registry, Entity entity) {
  const auto* transform = registry.try_get<TransformComponent>(entity);
  const auto* backup = registry.try_get<AnimationBaseBackup>(entity);
  if (transform == nullptr || backup == nullptr || !backup->transformCaptured ||
      transform->transform.specificity != css::Specificity::Animation()) {
    return transform;
  }
  return backup->transform ? &*backup->transform : nullptr;
}

void RestoreAnimationPresentationForMutation(Registry& registry, Entity entity) {
  RestoreAnimationReferences(registry, entity);
  RestoreAnimationAttributes(registry, entity);
  if (registry.all_of<AnimatedSizedElementComponent>(entity)) {
    registry.remove<AnimatedSizedElementComponent>(entity);
    LayoutSystem().invalidate(EntityHandle(registry, entity));
  }
  if (registry.any_of<AnimatedPolyComponent, AnimatedPathComponent>(entity)) {
    registry.remove<AnimatedPolyComponent, AnimatedPathComponent>(entity);
    registry.remove<ComputedPathComponent>(entity);
    // The mutation can turn out to change nothing, and the shape still has to be built again.
    registry.get_or_emplace<DirtyFlagsComponent>(entity).mark(DirtyFlagsComponent::Shape |
                                                              DirtyFlagsComponent::RenderInstance);
  }
  if (auto* saved = registry.try_get<AnimationBaseBackup>(entity)) {
    auto backup = std::move(*saved);
    registry.remove<AnimationBaseBackup>(entity);
    RestoreAnimatedTransform(registry, entity, backup);
  }
}

bool ReserveAnimationGeometryBackups(Registry& registry, AnimationResourceBudget& budget) {
  for (auto [entity, values] : registry.view<AnimatedValuesComponent>().each()) {
    if (!budget.reserveOutput(sizeof(AnimationBaseBackup))) {
      return false;
    }
    if (values.overrides.contains("points")) {
      if (const auto* poly = registry.try_get<PolyComponent>(entity)) {
        if (!budget.reserveOutput(poly->points.capacity() * sizeof(Vector2d)) ||
            !budget.reserveOutput(values.overrides.at("points").size() * sizeof(Vector2d))) {
          return false;
        }
      }
    }
    if (values.overrides.contains("d")) {
      if (const auto* path = registry.try_get<PathComponent>(entity);
          path && path->splineOverride) {
        const auto bytes = path->splineOverride->retainedBytes();
        if (!budget.reserveOutput(
                bytes.value_or(AnimationResourceBudget::kMaximumOutputBytes + 1))) {
          return false;
        }
      }
    }
  }
  return true;
}

void RestoreAnimationPresentation(Registry& registry) {
  RestoreAnimationReferences(registry);
  RestoreAnimationAttributes(registry);
  ClearAnimatedGeometryPresentation(registry);
  for (auto [entity, backup] : registry.view<AnimationBaseBackup>().each()) {
    RestoreAnimatedTransform(registry, entity, backup);
  }
  registry.clear<AnimationBaseBackup>();
}

namespace {

void RecomputeAnimationStyles(Registry& registry, bool enabled) {
  auto& animationStyle = registry.ctx().get<AnimationStyleContext>();
  animationStyle.enabled = enabled;
  animationStyle.deferredInherited.store(false, std::memory_order_relaxed);
  StyleSystem::discardComputedStyles(registry);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(registry, warnings);
}

void RestoreRejectedAnimationPresentation(Registry& registry, AnimationPass pass) {
  RestoreAnimationReferences(registry);
  RestoreAnimationAttributes(registry);
  ClearAnimatedGeometryPresentation(registry);
  for (auto [entity, backup] : registry.view<AnimationBaseBackup>().each()) {
    RestoreAnimatedTransform(registry, entity, backup);
  }
  registry.clear<AnimationBaseBackup>();
  registry.clear<AnimatedValuesComponent>();
  // Resolve any inherited lengths deferred during pass 1 even though overrides were rejected.
  RecomputeAnimationStyles(registry, true);
  FinalizeAnimationReferences(registry, pass);
}

bool IsTransformAnimationAttribute(std::string_view name) {
  return name == "transform" || name == "gradientTransform" || name == "patternTransform";
}

void ApplyAnimatedTransform(Registry& registry, Entity entity, std::string_view name,
                            std::string_view value) {
  auto parsed = parser::TransformParser::ParseCssTransform(value);
  if (!parsed.hasResult()) {
    return;
  }
  auto& backup = AnimationBackupFor(registry, entity);
  if (!backup.transformCaptured) {
    backup.transformCaptured = true;
    backup.transformAttribute = name;
    backup.transformExisted = registry.all_of<TransformComponent>(entity);
    if (backup.transformExisted) {
      backup.transform = registry.get<TransformComponent>(entity);
    }
  }
  auto& transform = registry.get_or_emplace<TransformComponent>(entity);
  SetAnimatedProperty(transform.transform, std::move(parsed.result()));
  LayoutSystem().invalidate(EntityHandle(registry, entity));
}

bool ApplyAnimatedPoints(Registry& registry, Entity entity, std::string_view value) {
  if (!registry.all_of<PolyComponent>(entity)) {
    return false;
  }
  auto parsed = parser::PointsListParser::ParseAttribute(value);
  if (parsed.hasError()) {
    return false;
  }
  registry.emplace_or_replace<AnimatedPolyComponent>(entity, std::move(parsed.result()));
  return true;
}

void ApplyAnimatedPath(Registry& registry, Entity entity, std::string_view value) {
  if (!registry.all_of<PathComponent>(entity)) {
    return;
  }
  registry.emplace_or_replace<AnimatedPathComponent>(entity, RcString(value));
  registry.remove<ComputedPathComponent>(entity);
}

void ApplyAnimatedSize(Registry& registry, Entity entity, std::string_view name,
                       std::string_view value) {
  if (!registry.all_of<SizedElementComponent>(entity)) {
    return;
  }
  auto params =
      parser::PropertyParseFnParams::CreateForAttribute(StringUtils::TrimWhitespace(value));
  if (params.explicitState != PropertyState::NotSet) {
    return;  // A CSS-wide keyword needs the cascade, which these animated values do not go through.
  }
  params.specificity = css::Specificity::Animation();
  auto& animated = registry.get_or_emplace<AnimatedSizedElementComponent>(entity);
  if (ParseSizedElementProperty(animated.properties, name, params)) {
    return;
  }
  LayoutSystem().invalidate(EntityHandle(registry, entity));
}

void ApplyAnimatedOverride(Registry& registry, Entity entity, std::string_view name,
                           std::string_view value, bool& geometryChanged) {
  if (IsTransformAnimationAttribute(name)) {
    ApplyAnimatedTransform(registry, entity, name, value);
  } else if (name == "points") {
    geometryChanged |= ApplyAnimatedPoints(registry, entity, value);
  } else if (name == "d") {
    ApplyAnimatedPath(registry, entity, value);
  } else if (IsSizedGeometryLengthAttribute(name)) {
    ApplyAnimatedSize(registry, entity, name, value);
  }
}

void ApplyAnimatedOverrides(Registry& registry) {
  ClearAnimatedGeometryPresentation(registry);
  for (auto [entity, values] : registry.view<AnimatedValuesComponent>().each()) {
    bool geometryChanged = false;
    for (const auto& [name, value] : values.overrides) {
      ApplyAnimatedOverride(registry, entity, name, value, geometryChanged);
    }
    if (geometryChanged) {
      registry.remove<ComputedPathComponent>(entity);
    }
  }
}

}  // namespace

void ApplyAnimationPresentation(Registry& registry, AnimationPass pass) {
  const double documentTime = registry.ctx().get<SVGDocumentContext>().documentTime;
  AnimationSystem().advance(registry, documentTime, nullptr);
  const auto* animationStyle = registry.ctx().find<AnimationStyleContext>();
  const bool hasDeferred =
      animationStyle && animationStyle->deferredInherited.load(std::memory_order_relaxed);
  if (!registry.view<AnimatedValuesComponent>().empty() || hasDeferred) {
    RecomputeAnimationStyles(registry, true);
  }

  if (!ReserveAnimationGeometryBackups(registry, registry.ctx().get<AnimationResourceBudget>()) ||
      !ApplyAnimationReferences(registry) || !ApplyAnimationAttributes(registry)) {
    RestoreRejectedAnimationPresentation(registry, pass);
    return;
  }

  FinalizeAnimationReferences(registry, pass);
  ApplyAnimatedOverrides(registry);
}

}  // namespace donner::svg::components
