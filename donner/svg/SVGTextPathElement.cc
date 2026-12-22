#include "donner/svg/SVGTextPathElement.h"

#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/text/TextPathComponent.h"

namespace donner::svg {

SVGTextPathElement SVGTextPathElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  handle.emplace<components::TextPathComponent>();

  return SVGTextPathElement(handle);
}

void SVGTextPathElement::setHref(const RcStringOrRef& href) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPathComponent>(access).href = RcString(href);
  invalidateTextGeometry();
}

std::optional<RcString> SVGTextPathElement::href() const {
  if (const auto* comp = handle_.try_get<components::TextPathComponent>()) {
    if (!comp->href.empty()) {
      return comp->href;
    }
  }
  return std::nullopt;
}

void SVGTextPathElement::setStartOffset(std::optional<Lengthd> offset) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPathComponent>(access).startOffset = offset;
  invalidateTextGeometry();
}

std::optional<Lengthd> SVGTextPathElement::startOffset() const {
  if (const auto* comp = handle_.try_get<components::TextPathComponent>()) {
    return comp->startOffset;
  }
  return std::nullopt;
}

void SVGTextPathElement::setMethod(TextPathMethod method) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPathComponent>(access).method = method;
  // setAttribute() only reapplies typed values when the SVG parser is linked in, so both are set.
  setAttribute("method", method == TextPathMethod::Stretch ? "stretch" : "align");
  invalidateTextGeometry();
}

TextPathMethod SVGTextPathElement::method() const {
  const auto* component = handle_.try_get<components::TextPathComponent>();
  return component ? component->method : TextPathMethod::Default;
}

void SVGTextPathElement::setSpacing(TextPathSpacing spacing) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPathComponent>(access).spacing = spacing;
  setAttribute("spacing", spacing == TextPathSpacing::Auto ? "auto" : "exact");
  invalidateTextGeometry();
}

TextPathSpacing SVGTextPathElement::spacing() const {
  const auto* component = handle_.try_get<components::TextPathComponent>();
  return component ? component->spacing : TextPathSpacing::Default;
}

void SVGTextPathElement::setSide(TextPathSide side) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPathComponent>(access).side = side;
  setAttribute("side", side == TextPathSide::Right ? "right" : "left");
  invalidateTextGeometry();
}

TextPathSide SVGTextPathElement::side() const {
  const auto* component = handle_.try_get<components::TextPathComponent>();
  return component ? component->side : TextPathSide::Default;
}

}  // namespace donner::svg
