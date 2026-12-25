#include "donner/svg/DonnerController.h"

#include <unordered_map>
#include <unordered_set>

#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg {

namespace {

DonnerController::OccurrenceComputedStyle ReadOccurrenceStrokeStyle(EntityHandle styleHandle) {
  DonnerController::OccurrenceComputedStyle result;
  const auto* computed = styleHandle.try_get<components::ComputedStyleComponent>();
  if (computed == nullptr || computed->properties() == nullptr) {
    return result;
  }
  const PropertyRegistry& properties = *computed->properties();
  result.strokePainted = !properties.stroke.get().value().is<PaintServer::None>();
  result.strokeWidth = components::ResolveComputedStrokeWidth(styleHandle);
  result.vectorEffect = properties.vectorEffect.get().value();
  result.strokeLinecap = properties.strokeLinecap.get().value();
  result.strokeLinejoin = properties.strokeLinejoin.get().value();
  result.strokeMiterlimit = properties.strokeMiterlimit.get().value();
  return result;
}

void PopulateOccurrenceStroke(EntityHandle styleHandle,
                              DonnerController::TextOccurrenceGeometry& result) {
  const auto style = ReadOccurrenceStrokeStyle(styleHandle);
  result.strokePainted = style.strokePainted;
  result.strokeWidth = style.strokeWidth;
  result.vectorEffect = style.vectorEffect;
  result.strokeLinecap = style.strokeLinecap;
  result.strokeLinejoin = style.strokeLinejoin;
  result.strokeMiterlimit = style.strokeMiterlimit;
}

struct UseOccurrenceGeometry {
  Entity dataEntity;
  std::vector<Entity> instancePath;
  DonnerController::OccurrenceGeometry geometry;
};

bool IsInRenderedSubtree(Registry& registry, Entity entity, Entity root) {
  for (Entity current = entity; current != entt::null;) {
    if (current == root) {
      return true;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    if (tree == nullptr) {
      return false;
    }
    current = tree->parent();
  }
  return false;
}

bool HasGeometryShadowHostAncestor(Registry& registry, Entity entity, Entity shadowRoot) {
  const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
  for (Entity ancestor = tree ? tree->parent() : entt::null;
       ancestor != entt::null && ancestor != shadowRoot;) {
    if (registry.all_of<components::ComputedShadowTreeComponent>(ancestor)) {
      const auto* path = components::ShapeSystem::geometryHandle(EntityHandle(registry, ancestor))
                             .try_get<components::ComputedPathComponent>();
      if (path != nullptr && !path->spline.empty()) {
        return true;
      }
    }
    const auto* ancestorTree = registry.try_get<donner::components::TreeComponent>(ancestor);
    ancestor = ancestorTree ? ancestorTree->parent() : entt::null;
  }
  return false;
}

std::vector<UseOccurrenceGeometry> CollectUseOccurrenceGeometries(Registry& registry,
                                                                  Entity shadowRoot) {
  std::vector<UseOccurrenceGeometry> result;
  for (const Entity entity : registry.view<const components::RenderingInstanceComponent>()) {
    const auto& instance = registry.get<const components::RenderingInstanceComponent>(entity);
    if (!instance.visible || instance.feImageFragment ||
        !IsInRenderedSubtree(registry, entity, shadowRoot) ||
        HasGeometryShadowHostAncestor(registry, entity, shadowRoot)) {
      continue;
    }
    const auto* computed = components::ShapeSystem::geometryHandle(EntityHandle(registry, entity))
                               .try_get<components::ComputedPathComponent>();
    if (computed != nullptr && !computed->spline.empty()) {
      result.push_back(UseOccurrenceGeometry{
          instance.dataEntity, components::RenderingContext::ShadowEventPath(registry, entity),
          DonnerController::OccurrenceGeometry{
              computed->spline, instance.worldFromEntityTransform,
              ReadOccurrenceStrokeStyle(instance.styleHandle(registry))}});
    }
  }
  return result;
}

std::vector<DonnerController::OccurrenceGeometry> SelectOccurrenceGeometries(
    std::span<const UseOccurrenceGeometry> occurrences, Entity requestedEntity) {
  const auto matches = [requestedEntity](const UseOccurrenceGeometry& occurrence) {
    return occurrence.dataEntity == requestedEntity ||
           std::ranges::find(occurrence.instancePath, requestedEntity) !=
               occurrence.instancePath.end();
  };
  std::vector<DonnerController::OccurrenceGeometry> result;
  for (const auto& occurrence : occurrences) {
    if (matches(occurrence)) {
      result.push_back(occurrence.geometry);
    }
  }
  return result;
}

}  // namespace

std::optional<SVGGraphicsElement> DonnerController::HitTarget(Registry& registry, Entity hit) {
  const Entity target = components::RenderingContext::EventTargetEntity(registry, hit);
  if (target == entt::null) {
    return std::nullopt;
  }
  SVGElement element(EntityHandle(registry, target));
  const std::optional<ElementType> type = element.tryType();
  if (!type || !SVGGraphicsElement::IsBaseOf(*type)) {
    return std::nullopt;
  }
  return element.cast<SVGGraphicsElement>();
}

std::vector<SVGElement> DonnerController::AttachedInstancePath(Registry& registry, Entity hit) {
  std::vector<SVGElement> path;
  for (Entity light : components::RenderingContext::ShadowEventPath(registry, hit)) {
    const auto* lifetime = registry.try_get<components::NodeLifetimeComponent>(light);
    if (lifetime && lifetime->treeState == components::NodeLifetimeComponent::TreeState::Attached) {
      path.push_back(SVGElement(EntityHandle(registry, light)));
    }
  }
  return path;
}

struct DonnerController::HitTestSnapshot::Impl {
  std::optional<std::vector<components::RenderingContext::HitRecord>> records;
  std::vector<PointerTarget> targets;
};

bool DonnerController::HitTestSnapshot::complete() const {
  return impl_->records.has_value();
}

void DonnerController::HitTestSnapshot::visitTargetBounds(
    const std::function<void(const SVGGraphicsElement&, const Box2d&)>& visitor) const {
  if (!impl_->records || !visitor) {
    return;
  }
  for (std::size_t i = 0; i < impl_->records->size(); ++i) {
    visitor(impl_->targets[i].element, (*impl_->records)[i].geometry.documentBounds);
  }
}

std::optional<SVGGraphicsElement> DonnerController::HitTestSnapshot::findIntersecting(
    const Vector2d& point, double strokeTolerance) const {
  if (const auto target = pointerTargetAt(point, strokeTolerance)) {
    return target->element;
  }
  return std::nullopt;
}

std::optional<DonnerController::PointerTarget> DonnerController::HitTestSnapshot::pointerTargetAt(
    const Vector2d& point, double strokeTolerance) const {
  if (!impl_->records) {
    return std::nullopt;
  }
  components::StrokeHitBudget budget;
  for (std::size_t i = 0; i < impl_->records->size(); ++i) {
    const auto& record = (*impl_->records)[i];
    if (record.geometry.contains(point, &record.path, strokeTolerance, budget)) {
      return impl_->targets[i];
    }
  }
  return std::nullopt;
}

std::shared_ptr<const DonnerController::HitTestSnapshot> DonnerController::captureHitTest() {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  auto impl = std::make_shared<HitTestSnapshot::Impl>();
  auto records = components::RenderingContext(registry).captureHitGeometry();
  if (records) {
    impl->records.emplace();
    impl->records->reserve(records->size());
    impl->targets.reserve(records->size());
    std::size_t remainingInstancePathEntries = 65536;
    for (auto& record : *records) {
      if (std::optional<SVGGraphicsElement> target = HitTarget(registry, record.entity)) {
        auto instancePath = AttachedInstancePath(registry, record.entity);
        if (instancePath.size() > remainingInstancePathEntries) {
          impl->records.reset();
          impl->targets.clear();
          break;
        }
        remainingInstancePathEntries -= instancePath.size();
        impl->records->push_back(std::move(record));
        impl->targets.push_back(PointerTarget{std::move(*target), std::move(instancePath)});
      }
    }
  }
  return std::shared_ptr<const HitTestSnapshot>(new HitTestSnapshot(std::move(impl)));
}

DonnerController::DonnerController(SVGDocument document) : document_(std::move(document)) {}

std::optional<SVGGraphicsElement> DonnerController::findIntersecting(const Vector2d& point,
                                                                     HitTestMode mode,
                                                                     double strokeTolerance) {
  DocumentWriteAccess access = document_.writeAccess();
  Registry& registry = access.registry();
  components::RenderingContext context(registry);
  const Entity entity = context.findIntersecting(point, mode, strokeTolerance);
  if (entity == entt::null) {
    return std::nullopt;
  }
  if (std::optional<SVGGraphicsElement> target = HitTarget(registry, entity)) {
    return target;
  }
  // Like the captured snapshot, a hit without a graphics target does not occlude the hits below.
  for (const Entity below : context.findAllIntersecting(point, mode, strokeTolerance)) {
    if (std::optional<SVGGraphicsElement> target = HitTarget(registry, below)) {
      return target;
    }
  }
  return std::nullopt;
}

std::vector<SVGGraphicsElement> DonnerController::findAllIntersecting(const Vector2d& point,
                                                                      HitTestMode mode,
                                                                      double strokeTolerance) {
  DocumentWriteAccess access = document_.writeAccess();
  Registry& registry = access.registry();
  const std::vector<Entity> entities =
      components::RenderingContext(registry).findAllIntersecting(point, mode, strokeTolerance);
  std::vector<SVGGraphicsElement> results;
  results.reserve(entities.size());
  // Several shapes instantiated by one `<use>` report that `<use>` once, at its frontmost hit.
  std::unordered_set<Entity> reported;
  for (const Entity entity : entities) {
    std::optional<SVGGraphicsElement> target = HitTarget(registry, entity);
    if (target && reported.insert(target->entityHandle().entity()).second) {
      results.push_back(std::move(*target));
    }
  }
  return results;
}

std::optional<Cursor> DonnerController::cursorAt(const Vector2d& point) {
  DocumentWriteAccess access = document_.writeAccess();
  Registry& registry = access.registry();
  const Entity entity = components::RenderingContext(registry).findIntersecting(point);
  if (entity == entt::null) {
    return std::nullopt;
  }

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const components::ComputedStyleComponent& style =
      components::StyleSystem().computeStyle(EntityHandle(registry, entity), disabledSink);
  return style.properties()->cursor.get().value();
}

namespace {

bool IsWithinScope(const SVGElement& element, const SVGElement& scope) {
  for (std::optional<SVGElement> current = element; current; current = current->parentElement()) {
    if (*current == scope) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::vector<SVGElement> DonnerController::hitTestUseContent(const Vector2d& point,
                                                            const SVGGraphicsElement& use,
                                                            const SVGElement& scope,
                                                            double strokeTolerance) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  for (Entity hit : components::RenderingContext(registry).findAllIntersecting(
           point, HitTestMode::EditorSelection, strokeTolerance)) {
    if (HitTarget(registry, hit) == use) {
      std::vector<SVGElement> path = AttachedInstancePath(registry, hit);
      if (std::ranges::any_of(
              path, [&](const SVGElement& element) { return IsWithinScope(element, scope); })) {
        return path;
      }
    }
  }
  return {};
}

std::vector<SVGGraphicsElement> DonnerController::hitTestUseContentRect(
    const Box2d& rect, const SVGGraphicsElement& use, const SVGElement& scope) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  return ScopedInstanceTargets(registry,
                               components::RenderingContext(registry).findUseIntersections(
                                   use.entityHandle().entity(), rect),
                               scope);
}

std::vector<SVGGraphicsElement> DonnerController::findAllInUse(const Vector2d& point,
                                                               const SVGGraphicsElement& use,
                                                               const SVGElement& scope,
                                                               double strokeTolerance) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  auto hits = components::RenderingContext(registry).findAllIntersecting(
      point, HitTestMode::EditorSelection, strokeTolerance);
  std::erase_if(hits, [&](Entity hit) { return HitTarget(registry, hit) != use; });
  return ScopedInstanceTargets(registry, hits, scope);
}

std::vector<SVGGraphicsElement> DonnerController::ScopedInstanceTargets(
    Registry& registry, std::span<const Entity> hits, const SVGElement& scope) {
  std::unordered_set<Entity> seen;
  std::vector<SVGGraphicsElement> result;
  for (Entity hit : hits) {
    for (const auto& light : AttachedInstancePath(registry, hit)) {
      if (const auto target = light.tryCast<SVGGraphicsElement>();
          target && IsWithinScope(*target, scope)) {
        if (seen.insert(light.entityHandle().entity()).second) {
          result.push_back(*target);
        }
        break;
      }
    }
  }
  return result;
}

std::optional<DonnerController::TextOccurrenceGeometry> DonnerController::textOccurrenceGeometry(
    const SVGGraphicsElement& use, const SVGTextElement& text) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  components::RenderingContext context(registry);
  if (!context.useReference(use.entityHandle().entity()) ||
      !registry.ctx().contains<TextEngine>()) {
    return std::nullopt;
  }
  const Entity source = text.entityHandle().entity();
  std::optional<Entity> occurrenceEntity;
  for (const Entity entity : registry.view<const components::RenderingInstanceComponent>()) {
    const auto& instance = registry.get<const components::RenderingInstanceComponent>(entity);
    if ((instance.dataEntity != source && instance.textSpanRoot != source) ||
        components::RenderingContext::EventTargetEntity(registry, entity) !=
            use.entityHandle().entity()) {
      continue;
    }
    occurrenceEntity = entity;
    break;
  }
  if (occurrenceEntity) {
    const auto* authored = registry.try_get<components::ComputedTextComponent>(source);
    if (authored == nullptr) {
      return std::nullopt;
    }
    const auto styleContext = BuildShadowTextStyleContext(registry, *occurrenceEntity, *authored);
    if (!styleContext) {
      return std::nullopt;
    }
    const auto geometry = registry.ctx().get<TextEngine>().occurrenceGeometry(
        EntityHandle(registry, source), *styleContext);
    TextOccurrenceGeometry result;
    result.frame = geometry.emBoxBounds;
    result.inkBounds = geometry.inkBounds;
    result.lineHeight = geometry.lineHeightPx;
    result.ascent = geometry.ascentPx;
    result.descent = geometry.descentPx;
    const auto& instance =
        registry.get<const components::RenderingInstanceComponent>(*occurrenceEntity);
    PopulateOccurrenceStroke(instance.styleHandle(registry), result);
    result.characters.reserve(geometry.characters.size());
    for (const auto& character : geometry.characters) {
      result.characters.push_back(TextOccurrenceGeometry::Character{
          character.startPosition, character.endPosition, character.extent, character.hasExtent});
    }
    return result;
  }
  return std::nullopt;
}

std::vector<std::optional<DonnerController::OccurrenceComputedStyle>>
DonnerController::occurrenceComputedStyles(const SVGGraphicsElement& use,
                                           std::span<const SVGElement> elements) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  std::vector<std::optional<OccurrenceComputedStyle>> result(elements.size());
  if (use.entityHandle().registry() != &registry ||
      !components::RenderingContext(registry).useReference(use.entityHandle().entity())) {
    return result;
  }
  std::unordered_map<Entity, std::size_t> requested;
  requested.reserve(elements.size());
  for (std::size_t i = 0; i < elements.size(); ++i) {
    if (elements[i].entityHandle().registry() == &registry) {
      requested.emplace(elements[i].entityHandle().entity(), i);
    }
  }
  for (const Entity entity : registry.view<const components::RenderingInstanceComponent>()) {
    const auto& instance = registry.get<const components::RenderingInstanceComponent>(entity);
    const auto found = requested.find(instance.dataEntity);
    if (found == requested.end() || result[found->second].has_value() ||
        components::RenderingContext::EventTargetEntity(registry, entity) !=
            use.entityHandle().entity()) {
      continue;
    }
    result[found->second] = ReadOccurrenceStrokeStyle(instance.styleHandle(registry));
  }
  return result;
}

std::vector<std::vector<DonnerController::OccurrenceGeometry>>
DonnerController::occurrenceGeometries(const SVGGraphicsElement& use,
                                       std::span<const SVGElement> elements) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  std::vector<std::vector<OccurrenceGeometry>> result(elements.size());
  if (use.entityHandle().registry() != &registry) {
    return result;
  }
  const auto reference =
      components::RenderingContext(registry).useReference(use.entityHandle().entity());
  if (!reference) {
    return result;
  }
  const auto* tree =
      registry.try_get<components::ComputedShadowTreeComponent>(use.entityHandle().entity());
  if (tree == nullptr || !tree->mainBranch || tree->mainBranch->shadowRoot() == entt::null) {
    return result;
  }

  const auto occurrences = CollectUseOccurrenceGeometries(registry, tree->mainBranch->shadowRoot());
  for (std::size_t i = 0; i < elements.size(); ++i) {
    if (elements[i].entityHandle().registry() == &registry) {
      result[i] = SelectOccurrenceGeometries(occurrences, elements[i].entityHandle().entity());
    }
  }
  return result;
}

std::vector<std::optional<Box2d>> DonnerController::occurrenceWorldBounds(
    const SVGGraphicsElement& use, std::span<const SVGElement> elements) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  if (use.entityHandle().registry() != &registry) {
    return std::vector<std::optional<Box2d>>(elements.size());
  }
  std::vector<Entity> lightEntities;
  lightEntities.reserve(elements.size());
  for (const SVGElement& element : elements) {
    lightEntities.push_back(element.entityHandle().registry() == &registry
                                ? element.entityHandle().entity()
                                : Entity(entt::null));
  }
  return components::RenderingContext(registry).useContentWorldBounds(use.entityHandle().entity(),
                                                                      lightEntities);
}

std::vector<std::optional<Box2d>> DonnerController::sharedOccurrenceWorldBounds(
    const SVGGraphicsElement& use, std::span<const SVGElement> elements) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  if (use.entityHandle().registry() != &registry) {
    return {};
  }
  std::vector<Entity> lightEntities;
  lightEntities.reserve(elements.size());
  for (const SVGElement& element : elements) {
    lightEntities.push_back(element.entityHandle().registry() == &registry
                                ? element.entityHandle().entity()
                                : Entity(entt::null));
  }
  return components::RenderingContext(registry).sharedUseContentWorldBounds(
      use.entityHandle().entity(), lightEntities);
}

std::optional<DonnerController::LinkHit> DonnerController::hitTestLink(const Vector2d& point) {
  const auto access = document_.writeAccess();
  Registry& registry = access.registry();
  components::RenderingContext context(registry);
  Entity renderedHit = context.findIntersecting(point);
  if (renderedHit == entt::null) {
    return std::nullopt;
  }
  auto hit = HitTarget(registry, renderedHit);
  if (!hit) {
    for (Entity candidate : context.findAllIntersecting(point)) {
      if ((hit = HitTarget(registry, candidate))) {
        renderedHit = candidate;
        break;
      }
    }
    if (!hit) {
      return std::nullopt;
    }
  }

  return LinkForTarget(*hit, AttachedInstancePath(registry, renderedHit));
}

std::optional<DonnerController::LinkHit> DonnerController::LinkForTarget(
    const SVGGraphicsElement& hit, std::span<const SVGElement> instancePath) {
  for (const auto& element : instancePath) {
    if (auto anchor = element.tryCast<SVGAElement>()) {
      if (auto href = anchor->href()) {
        return LinkHit{*anchor, std::move(*href), hit, anchor->target()};
      }
    }
  }

  // Enclosing-<a> semantics: a hit on any descendant of an `<a>` resolves to that `<a>`'s target.
  // Walk the ancestor chain, starting at the hit element itself, to the nearest `<a>` that carries
  // a link target. An `<a>` without an href is not a link and is skipped so an outer linked `<a>`
  // can still match.
  std::optional<SVGElement> current = hit;
  while (current) {
    if (std::optional<SVGAElement> anchor = current->tryCast<SVGAElement>()) {
      if (std::optional<RcString> href = anchor->href()) {
        return LinkHit{*anchor, std::move(*href), hit, anchor->target()};
      }
    }

    current = current->parentElement();
  }

  return std::nullopt;
}

}  // namespace donner::svg
