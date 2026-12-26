#include "donner/svg/SVGTextPathElement.h"

#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/renderer/AnimationPresentation.h"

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
  std::optional<RcString> href = components::AuthoredReferenceValue(handle_);
  return href && !href->empty() ? href : std::nullopt;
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
  (void)setAttributeFromXMLMutation("method",
                                    method == TextPathMethod::Stretch ? "stretch" : "align");
  invalidateTextGeometry();
}

TextPathMethod SVGTextPathElement::method() const {
  return components::TextPathComponent::MethodFromAttribute(getAttribute("method").value_or(""));
}

void SVGTextPathElement::setSpacing(TextPathSpacing spacing) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPathComponent>(access).spacing = spacing;
  (void)setAttributeFromXMLMutation("spacing", spacing == TextPathSpacing::Auto ? "auto" : "exact");
  invalidateTextGeometry();
}

TextPathSpacing SVGTextPathElement::spacing() const {
  return components::TextPathComponent::SpacingFromAttribute(getAttribute("spacing").value_or(""));
}

void SVGTextPathElement::setSide(TextPathSide side) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPathComponent>(access).side = side;
  (void)setAttributeFromXMLMutation("side", side == TextPathSide::Right ? "right" : "left");
  invalidateTextGeometry();
}

TextPathSide SVGTextPathElement::side() const {
  return components::TextPathComponent::SideFromAttribute(getAttribute("side").value_or(""));
}

}  // namespace donner::svg
