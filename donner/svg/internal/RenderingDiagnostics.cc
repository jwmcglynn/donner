#include "donner/svg/internal/RenderingDiagnostics.h"

#include <array>
#include <unordered_set>
#include <utility>

#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/MatchedPropertiesCache.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"

namespace donner::svg::internal {

void DisableMatchedPropertiesCacheForTesting(SVGDocument& document) {
  document.registry().ctx().emplace<components::DisableMatchedPropertiesCacheForTesting>();
}
namespace {

std::string RenderDiagnosticLabel(const Registry& registry, Entity entity) {
  if (!registry.valid(entity)) {
    return "null";
  }
  std::string label = "entity";
  if (const auto* tree = registry.try_get<donner::components::TreeComponent>(entity)) {
    label = std::string(tree->tagName().name);
  }
  if (const auto* id = registry.try_get<components::IdComponent>(entity);
      id != nullptr && !id->id().empty()) {
    label.push_back('#');
    label.append(std::string_view(id->id()));
  }
  label.append(" #");
  label.append(std::to_string(static_cast<std::uint32_t>(entity)));
  return label;
}

std::vector<std::string_view> RenderDiagnosticDirtyNames(std::uint16_t flags) {
  using D = components::DirtyFlagsComponent;
  constexpr std::array<std::pair<D::Flags, std::string_view>, 12> names{{
      {D::Style, "style"},
      {D::Layout, "layout"},
      {D::Transform, "transform"},
      {D::WorldTransform, "world_transform"},
      {D::Shape, "shape"},
      {D::Paint, "paint"},
      {D::Filter, "filter"},
      {D::RenderInstance, "render_instance"},
      {D::ShadowTree, "shadow_tree"},
      {D::TextGeometry, "text_geometry"},
      {D::ReferencedContent, "referenced_content"},
      {D::ContentFrame, "content_frame"},
  }};
  std::vector<std::string_view> result;
  for (const auto& [flag, name] : names) {
    if ((flags & flag) != 0) {
      result.push_back(name);
    }
  }
  return result;
}

RenderingDiagnostics::Instance RenderDiagnosticInstance(const Registry& registry, Entity entity) {
  const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
  RenderingDiagnostics::Instance out;
  out.entity = entity;
  out.dataEntity = instance.dataEntity;
  out.label = RenderDiagnosticLabel(registry, entity);
  out.dataLabel = RenderDiagnosticLabel(registry, instance.dataEntity);
  out.drawOrder = instance.drawOrder;
  out.visible = instance.visible;
  if (const auto* style = registry.try_get<components::ComputedStyleComponent>(entity);
      style != nullptr && style->properties()) {
    out.style = RenderingDiagnostics::StyleState{
        .displayNone = style->properties()->display.get().value() == Display::None,
        .visibility = static_cast<int>(style->properties()->visibility.get().value()),
    };
  }
  return out;
}
}  // namespace

RenderingDiagnostics CaptureRenderingDiagnostics(const SVGDocument& document,
                                                 std::size_t maxRecords) {
  DocumentReadAccess access = document.readAccess();
  const Registry& registry = access.registry();
  RenderingDiagnostics result;
  if (const auto* state = registry.ctx().find<components::RenderTreeState>()) {
    result.state = RenderingDiagnostics::TreeState{
        .hasBeenBuilt = state->hasBeenBuilt,
        .needsFullRebuild = state->needsFullRebuild,
        .needsFullStyleRecompute = state->needsFullStyleRecompute,
    };
  }
  if (const auto* metrics = registry.ctx().find<components::StyleCascadeMetrics>()) {
    result.styleCascade = metrics->counters;
    result.styleTime = metrics->styleTime;
  }
  std::unordered_set<const components::ComputedStyle*> computedStyleRecords;
  for (const auto& style : registry.view<const components::ComputedStyleComponent>()) {
    const auto& component = registry.get<components::ComputedStyleComponent>(style);
    if (component.style) {
      computedStyleRecords.insert(component.style.get());
    }
  }
  result.distinctComputedStyleRecords = computedStyleRecords.size();
  for (const Entity entity : registry.view<const components::DirtyFlagsComponent>()) {
    ++result.dirtyCount;
    if (result.dirtyEntities.size() < maxRecords) {
      const auto flags = registry.get<components::DirtyFlagsComponent>(entity).flags;
      result.dirtyEntities.push_back({entity, flags, RenderDiagnosticDirtyNames(flags)});
    }
  }
  for (const Entity entity : registry.view<const components::RenderingInstanceComponent>()) {
    ++result.instanceCount;
    if (result.instances.size() < maxRecords) {
      result.instances.push_back(RenderDiagnosticInstance(registry, entity));
    }
  }
  return result;
}

RenderingFrameWork CaptureRenderingFrameWork(const SVGDocument& document) {
  const auto access = document.readAccess();
  const auto& context = access.registry().ctx();
  RenderingFrameWork work;
  if (const auto* style = context.find<components::StyleCascadeMetrics>()) {
    work.styleCascade = style->counters;
    work.scheduledPasses = style->scheduledPasses;
    work.styleTime = style->styleTime;
  }
  if (const auto* render = context.find<components::RenderTreeState>()) {
    work.fullRebuilds = render->counters.fullRebuilds;
    work.retainedUpdates = render->counters.retainedUpdates;
    work.shadowTreeTeardowns = render->counters.shadowTreeTeardowns;
  }
  return work;
}

namespace {

bool MatchesFill(const components::ResolvedPaintServer& fill, const PropertyRegistry& style,
                 const ExpectedRenderedFill& expected) {
  if (const auto* rgba = std::get_if<css::RGBA>(&expected)) {
    const auto* solid = std::get_if<PaintServer::Solid>(&fill);
    return solid && style.resolveColor(solid->color) == *rgba;
  }
  const auto* resolved = std::get_if<components::PaintResolvedReference>(&fill);
  const auto& paintServer = std::get<std::reference_wrapper<const SVGElement>>(expected).get();
  return resolved && resolved->reference.valid() &&
         Entity(resolved->reference) == paintServer.entityHandle().entity();
}

}  // namespace

VisibleFillCount CountVisibleFills(const SVGDocument& document, const SVGElement& target,
                                   const ExpectedRenderedFill& expected) {
  const auto access = document.readAccess();
  const Entity source = target.entityHandle().entity();
  const auto instances = access.registry().view<const components::RenderingInstanceComponent>();
  VisibleFillCount result;
  for (const auto entity : instances) {
    const auto& instance = instances.get<const components::RenderingInstanceComponent>(entity);
    if (instance.dataEntity == source && instance.visible) {
      ++result.instances;
      // The style of the instance, not of its data element: a `use` can give each copy another
      // `color`. An edit after the last draw can leave an instance without a computed style.
      const auto* style =
          access.registry().try_get<const components::ComputedStyleComponent>(entity);
      if (style && style->properties() &&
          MatchesFill(instance.resolvedFill, *style->properties(), expected)) {
        ++result.matching;
      }
    }
  }
  return result;
}

}  // namespace donner::svg::internal
