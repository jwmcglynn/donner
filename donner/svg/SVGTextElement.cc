#include "donner/svg/SVGTextElement.h"

#include <utility>

#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"

namespace donner::svg {

SVGTextElement SVGTextElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  handle.emplace<components::TextRootComponent>();

  return SVGTextElement(handle);
}

std::vector<Path> SVGTextElement::convertToPath() const {
  // Both export APIs must refuse the same incomplete text. The geometry-only path list
  // remains available to the renderer for clipping individual scalable glyphs.
  auto glyphs = computedGlyphOutlines();
  std::vector<Path> paths;
  paths.reserve(glyphs.size());
  for (auto& glyph : glyphs) {
    paths.push_back(std::move(glyph.path));
  }
  return paths;
}

std::vector<TextGlyphOutline> SVGTextElement::convertToOutlineGlyphs() const {
  return computedGlyphOutlines();
}

Box2d SVGTextElement::inkBoundingBox() const {
  return computedInkBounds();
}

Box2d SVGTextElement::objectBoundingBox() const {
  return computedObjectBoundingBox();
}

}  // namespace donner::svg
