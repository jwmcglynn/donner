#include "donner/svg/components/DocumentMedia.h"

#include "donner/svg/components/SVGDocumentContext.h"

namespace donner::svg::components {

css::MediaEnvironment DocumentMediaEnvironment(const Registry& registry) {
  css::MediaEnvironment result;
  if (const auto* context = registry.ctx().find<SVGDocumentContext>()) {
    result.settings = context->mediaSettings;
    if (context->mediaViewport) {
      result.viewportSize = *context->mediaViewport;
    } else if (context->canvasSize) {
      result.viewportSize = Vector2d(context->canvasSize->x, context->canvasSize->y);
    }
  }
  return result;
}

bool UpdateStylesheetMedia(Registry& registry) {
  const css::MediaEnvironment environment = DocumentMediaEnvironment(registry);
  bool changed = false;
  for (auto view = registry.view<StylesheetComponent>(); const Entity entity : view) {
    changed |= view.get<StylesheetComponent>(entity).applyMediaEnvironment(environment);
  }
  return changed;
}

StylesheetComponent& GetOrCreateStylesheet(EntityHandle handle) {
  if (auto* existing = handle.try_get<StylesheetComponent>()) {
    return *existing;
  }
  auto& created = handle.emplace<StylesheetComponent>();
  created.applyMediaEnvironment(DocumentMediaEnvironment(*handle.registry()));
  return created;
}

}  // namespace donner::svg::components
