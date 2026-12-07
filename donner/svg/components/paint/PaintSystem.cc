#include "donner/svg/components/paint/PaintSystem.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/EvaluatedReferenceComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/ReferenceResolutionBudget.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/graph/RecursionGuard.h"

namespace donner::svg::components {

namespace {

/// Drops the template reference that an earlier pass resolved for a gradient or pattern whose
/// `href` is now absent or no longer names a paint server of its kind, so that it stops inheriting
/// the old template's attributes and children.
void DropPaintReference(Registry& registry, Entity entity) {
  registry.remove<EvaluatedReferenceComponent<PaintSystem>, ShadowTreeComponent>(entity);
}

void InvalidateInactivePaintReference(Registry& registry, Entity entity) {
  const auto* evaluated = registry.try_get<EvaluatedReferenceComponent<PaintSystem>>(entity);
  if (evaluated && (!HasSvgNamespace(registry, entity) ||
                    !HasSvgNamespace(registry, evaluated->target.entity()))) {
    registry.remove<EvaluatedReferenceComponent<PaintSystem>, ShadowTreeComponent>(entity);
  }
}

ReferenceResolutionBudget& GetReferenceResolutionBudget(Registry& registry) {
  if (!registry.ctx().contains<ReferenceResolutionBudget>()) {
    registry.ctx().emplace<ReferenceResolutionBudget>();
  }
  return registry.ctx().get<ReferenceResolutionBudget>();
}

/**
 * Returns true if the given component does not have any child content other than descriptive
 * elements, per https://www.w3.org/TR/SVG2/pservers.html#PaintServerTemplates
 *
 * @param handle Entity handle to check.
 * @return true if this element has no child content other than structural elements.
 */
bool HasNoStructuralChildren(EntityHandle handle) {
  const Registry& registry = *handle.registry();

  const auto& tree = handle.get<donner::components::TreeComponent>();
  for (auto cur = tree.firstChild(); cur != entt::null;
       cur = registry.get<donner::components::TreeComponent>(cur).nextSibling()) {
    // Descriptive elements (<title>, <desc>, <metadata>) are never rendered and do not count as
    // structural content per https://www.w3.org/TR/SVG2/pservers.html#PaintServerTemplates.
    if (const auto* elementType = registry.try_get<ElementTypeComponent>(cur)) {
      const ElementType type = elementType->type();
      if (type == ElementType::Title || type == ElementType::Desc ||
          type == ElementType::Metadata) {
        continue;
      }
    }

    return false;
  }

  return true;
}

bool HasAuthoredPaintTransform(EntityHandle source) {
  if (const auto* transform = source.try_get<TransformComponent>();
      transform && transform->transform.getStoredValue() != nullptr) {
    return true;
  }
  if (const auto* style = source.try_get<ComputedStyleComponent>();
      style && style->properties() &&
      style->properties()->unparsedProperties.contains(RcString("transform"))) {
    return true;
  }
  return false;
}

/// Inherits `gradientTransform` / `patternTransform` along \p inheritanceChain when \p handle does
/// not specify its own transform.
void InheritPaintTransform(EntityHandle handle, const std::vector<Entity>& inheritanceChain) {
  Registry& registry = *handle.registry();
  for (const Entity entity : inheritanceChain) {
    const EntityHandle source(registry, entity);
    if (!HasAuthoredPaintTransform(source)) {
      continue;
    }
    if (source == handle) {
      return;
    }
    if (const auto* computed = source.try_get<ComputedLocalTransformComponent>()) {
      const ComputedLocalTransformComponent inherited = *computed;
      handle.emplace_or_replace<ComputedLocalTransformComponent>(inherited);
    } else {
      handle.remove<ComputedLocalTransformComponent>();
    }
    return;
  }
  handle.remove<ComputedLocalTransformComponent>();
}

}  // namespace

const ComputedStopComponent& PaintSystem::createComputedStop(EntityHandle handle,
                                                             const StopComponent& stop,
                                                             ParseWarningSink& warningSink) {
  if (const auto* computedStop = handle.try_get<ComputedStopComponent>()) {
    return *computedStop;
  }

  const ComputedStyleComponent& style = StyleSystem().computeStyle(handle, warningSink);
  return createComputedStopWithStyle(handle, stop, style, warningSink);
}

void PaintSystem::instantiateAllComputedComponents(Registry& registry,
                                                   ParseWarningSink& warningSink) {
  // Should instantiate <stop> before gradients.
  for (auto view = registry.view<StopComponent, ComputedStyleComponent>(); auto entity : view) {
    if (!HasSvgNamespace(registry, entity)) {
      continue;
    }
    auto [stop, style] = view.get(entity);
    createComputedStopWithStyle(EntityHandle(registry, entity), stop, style, warningSink);
  }

  // Create ComputedGradientComponent for all entities in the registry that have a GradientComponent
  for (auto view = registry.view<GradientComponent>(); auto entity : view) {
    if (!HasSvgNamespace(registry, entity)) {
      continue;
    }
    std::ignore = registry.emplace_or_replace<ComputedGradientComponent>(entity);
  }

  for (auto view = registry.view<ComputedGradientComponent>(); auto entity : view) {
    if (!HasSvgNamespace(registry, entity)) {
      continue;
    }
    auto [computedGradient] = view.get(entity);
    initializeComputedGradient(EntityHandle(registry, entity), computedGradient, warningSink);
  }

  // Create ComputedPatternComponent for all entities in the registry that have a PatternComponent
  for (auto view = registry.view<PatternComponent>(); auto entity : view) {
    if (!HasSvgNamespace(registry, entity)) {
      continue;
    }
    std::ignore = registry.emplace_or_replace<ComputedPatternComponent>(entity);
  }

  for (auto view = registry.view<ComputedPatternComponent>(); auto entity : view) {
    if (!HasSvgNamespace(registry, entity)) {
      continue;
    }
    auto [computedPattern] = view.get(entity);
    initializeComputedPattern(EntityHandle(registry, entity), computedPattern, warningSink);
  }
}

void PaintSystem::createShadowTrees(Registry& registry, ParseWarningSink& warningSink) {
  auto& budget = GetReferenceResolutionBudget(registry);
  budget.reset(ReferenceResolutionBudget::Kind::Gradient);
  budget.reset(ReferenceResolutionBudget::Kind::Pattern);
  createGradientShadowTrees(registry, warningSink);
  createPatternShadowTrees(registry, warningSink);
}

void PaintSystem::initializeComputedGradient(EntityHandle handle,
                                             ComputedGradientComponent& computedGradient,
                                             ParseWarningSink& warningSink) {
  if (computedGradient.initialized) {
    return;
  }

  computedGradient.initialized = true;

  Registry& registry = *handle.registry();

  //
  // 1. Inherit attributes following the `href` attribute inheritance chain.
  //
  {
    std::vector<Entity> inheritanceChain = getInheritanceChain(handle, warningSink);

    // Iterate over the inheritance chain backwards to propagate attributes from base -> current.
    EntityHandle base;
    for (auto it = inheritanceChain.rbegin(); it != inheritanceChain.rend(); ++it) {
      EntityHandle cur = EntityHandle(registry, *it);

      auto& curComputed = cur.get_or_emplace<ComputedGradientComponent>();
      initializeComputedGradient(cur, curComputed, warningSink);

      computedGradient.inheritAttributesFrom(cur, base);

      base = cur;
    }
    InheritPaintTransform(handle, inheritanceChain);
  }

  //
  // 2. Find the tree containing the `<stop>` elements by following the shadow tree hierarchy.
  //
  EntityHandle treeEntity = handle;
  {
    RecursionGuard shadowGuard;
    shadowGuard.add(treeEntity);

    while (auto* shadow = treeEntity.try_get<ComputedShadowTreeComponent>()) {
      if (shadow->mainLightRoot() == entt::null) {
        return;
      }

      treeEntity = EntityHandle(registry, shadow->mainLightRoot());

      if (shadowGuard.hasRecursion(treeEntity)) {
        return;
      }

      shadowGuard.add(treeEntity);
    }
  }

  //
  // 3. Parse GradientStop information into the computed component.
  //
  const auto& tree = treeEntity.get<donner::components::TreeComponent>();
  for (auto cur = tree.firstChild(); cur != entt::null;
       cur = registry.get<donner::components::TreeComponent>(cur).nextSibling()) {
    if (const auto* stop = registry.try_get<ComputedStopComponent>(cur);
        stop && HasSvgNamespace(registry, cur)) {
      computedGradient.stops.emplace_back(
          GradientStop{stop->properties.offset, stop->properties.stopColor.get().value(),
                       NarrowToFloat(stop->properties.stopOpacity.get().value())});
    }
  }
}

void PaintSystem::initializeComputedPattern(EntityHandle handle,
                                            ComputedPatternComponent& computedPattern,
                                            ParseWarningSink& warningSink) {
  if (computedPattern.initialized) {
    return;
  }

  computedPattern.initialized = true;

  Registry& registry = *handle.registry();

  //
  // 1. Inherit attributes following the `href` attribute inheritance chain.
  //
  std::vector<Entity> inheritanceChain = getInheritanceChain(handle, warningSink);

  // Iterate over the inheritance chain backwards to propagate attributes from base -> current.
  EntityHandle base;
  for (auto it = inheritanceChain.rbegin(); it != inheritanceChain.rend(); ++it) {
    EntityHandle cur = EntityHandle(registry, *it);

    auto& curComputed = cur.get_or_emplace<ComputedPatternComponent>();
    initializeComputedPattern(cur, curComputed, warningSink);

    computedPattern.inheritAttributesFrom(cur, base);

    base = cur;
  }
  InheritPaintTransform(handle, inheritanceChain);

  //
  // 2. Resolve the pattern size attributes
  //
  const auto& style = handle.get<ComputedStyleComponent>();

  // If patternUnits are objectBoundingBox, we want to evaluate percentages to [0, 1]. Otherwise
  // evaluate to userUnits.
  const Box2d tileViewBox = (computedPattern.patternUnits == PatternUnits::ObjectBoundingBox)
                                ? Box2d(Vector2d(), Vector2d(1.0, 1.0))
                                : LayoutSystem().getViewBox(handle);

  computedPattern.tileRect = LayoutSystem().computeSizeProperties(
      handle, computedPattern.sizeProperties, style.properties()->unparsedProperties, tileViewBox,
      FontMetrics(), warningSink);

  //
  // 3. Apply viewBox transform
  //
  // To disambiguate the inherited viewBox, check to see if this pattern has an explicitly-provided
  // viewBox before inheriting from the computed viewBox.
  if (const auto& viewBox = handle.get<ViewBoxComponent>(); viewBox.viewBox) {
    if (const auto* component = handle.try_get<PreserveAspectRatioComponent>()) {
      computedPattern.preserveAspectRatio = component->preserveAspectRatio;
    }
    computedPattern.viewBox = viewBox.viewBox.value();
  }
}

std::vector<Entity> PaintSystem::getInheritanceChain(EntityHandle handle,
                                                     ParseWarningSink& warningSink) {
  std::vector<Entity> inheritanceChain;
  inheritanceChain.push_back(handle);

  // If there's an href, first fill the computed component with defaults from that.
  {
    RecursionGuard guard;
    auto& budget = GetReferenceResolutionBudget(*handle.registry());
    const ReferenceResolutionBudget::Kind kind = handle.all_of<PatternComponent>()
                                                     ? ReferenceResolutionBudget::Kind::Pattern
                                                     : ReferenceResolutionBudget::Kind::Gradient;

    EntityHandle current = handle;
    while (const auto* ref = current.try_get<EvaluatedReferenceComponent<PaintSystem>>()) {
      const bool alreadyRejected = budget.stats(kind).rejected;
      if (!budget.reserve(kind, inheritanceChain.size())) {
        if (!alreadyRejected) {
          warningSink.add(ParseDiagnostic::Warning("Paint inheritance resource limit exceeded",
                                                   FileOffset::Offset(0)));
        }
        break;
      }
      if (guard.hasRecursion(ref->target)) {
        {
          ParseDiagnostic err;
          err.reason = "Circular paint inheritance detected";
          warningSink.add(std::move(err));
        }

        // Note that in the case of recursion, we simply stop evaluating the inheritance instead
        // of treating the gradient as invalid.
        break;
      }

      guard.add(ref->target);

      inheritanceChain.push_back(ref->target);
      current = ref->target;
    }
  }

  return inheritanceChain;
}

const ComputedStopComponent& PaintSystem::createComputedStopWithStyle(
    EntityHandle handle, const StopComponent& stop, const ComputedStyleComponent& style,
    ParseWarningSink& warningSink) {
  return handle.emplace_or_replace<ComputedStopComponent>(
      stop.properties, style, style.properties()->unparsedProperties, warningSink);
}

// Instantiate shadow trees for valid "href" attributes in gradient elements for all elements in
// the registry
void PaintSystem::createGradientShadowTrees(Registry& registry, ParseWarningSink& warningSink) {
  auto& budget = GetReferenceResolutionBudget(registry);
  for (auto view = registry.view<GradientComponent>(); auto entity : view) {
    InvalidateInactivePaintReference(registry, entity);
    if (!HasSvgNamespace(registry, entity)) {
      continue;
    }
    const auto& [gradient] = view.get(entity);
    bool referenced = false;

    if (gradient.href) {
      if (!budget.reserve(ReferenceResolutionBudget::Kind::Gradient, 1)) {
        warningSink.add(ParseDiagnostic::Warning("Gradient reference resource limit exceeded",
                                                 FileOffset::Offset(0)));
        break;
      }
      // Resolve the href to its entity and confirm its a gradient
      if (auto resolvedReference = gradient.href.value().resolve(registry)) {
        const EntityHandle resolvedHandle = resolvedReference.value().handle;
        if (resolvedHandle.all_of<GradientComponent>()) {
          referenced = true;
          registry.emplace_or_replace<EvaluatedReferenceComponent<PaintSystem>>(entity,
                                                                                resolvedHandle);

          // If this element has no children, create a shadow tree to clone the `<stop>` elements
          // under this element.
          //
          // From https://www.w3.org/TR/SVG2/pservers.html#PaintServerTemplates
          // > Furthermore, if the current element does not have any child content other than
          // > descriptive elements, than the child content of the template element is cloned to
          // > replace it.
          if (HasNoStructuralChildren(EntityHandle(registry, entity))) {
            // Success: Create the shadow
            registry.get_or_emplace<ShadowTreeComponent>(entity).setMainHref(gradient.href->href);
          } else {
            registry.remove<ShadowTreeComponent>(entity);
          }
        } else {
          ParseDiagnostic err;
          err.reason = "Gradient element href=\"" + gradient.href.value().href +
                       "\" attribute points to a non-gradient element, inheritance "
                       "ignored";
          warningSink.add(std::move(err));
        }
      }
    }
    if (!referenced) {
      DropPaintReference(registry, entity);
    }
  }
}

void PaintSystem::createPatternShadowTrees(Registry& registry, ParseWarningSink& warningSink) {
  auto& budget = GetReferenceResolutionBudget(registry);
  for (auto view = registry.view<PatternComponent>(); auto entity : view) {
    InvalidateInactivePaintReference(registry, entity);
    if (!HasSvgNamespace(registry, entity)) {
      continue;
    }
    const auto& [pattern] = view.get(entity);
    bool referenced = false;

    if (pattern.href) {
      if (!budget.reserve(ReferenceResolutionBudget::Kind::Pattern, 1)) {
        warningSink.add(ParseDiagnostic::Warning("Pattern reference resource limit exceeded",
                                                 FileOffset::Offset(0)));
        break;
      }
      if (auto resolvedReference = pattern.href.value().resolve(registry)) {
        const EntityHandle resolvedHandle = resolvedReference.value().handle;
        if (resolvedHandle.all_of<PatternComponent>()) {
          referenced = true;
          registry.emplace_or_replace<EvaluatedReferenceComponent<PaintSystem>>(entity,
                                                                                resolvedHandle);

          if (HasNoStructuralChildren(EntityHandle(registry, entity))) {
            registry.get_or_emplace<ShadowTreeComponent>(entity).setMainHref(pattern.href->href);
          } else {
            registry.remove<ShadowTreeComponent>(entity);
          }
        } else {
          ParseDiagnostic err;
          err.reason = "Pattern element href=\"" + pattern.href.value().href +
                       "\" attribute points to a non-pattern element, inheritance "
                       "ignored";
          warningSink.add(std::move(err));
        }
      }
    }
    if (!referenced) {
      DropPaintReference(registry, entity);
    }
  }
}

}  // namespace donner::svg::components
