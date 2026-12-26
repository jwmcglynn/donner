#include "donner/svg/SVGTextPathElement.h"

#include "donner/svg/NumericSetterGuards.h"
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
  (void)setAttribute("href", href);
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
  if (offset) {
    if (!details::IsFiniteLength(*offset)) {
      return;
    }
    (void)setAttribute("startOffset", offset->toRcString());
  } else {
    removeAttribute("startOffset");
  }
}

std::optional<Lengthd> SVGTextPathElement::startOffset() const {
  if (const auto* comp = handle_.try_get<components::TextPathComponent>()) {
    return comp->startOffset;
  }
  return std::nullopt;
}

void SVGTextPathElement::setMethod(TextPathMethod method) {
  (void)setAttribute("method", method == TextPathMethod::Stretch ? "stretch" : "align");
}

TextPathMethod SVGTextPathElement::method() const {
  return components::TextPathComponent::MethodFromAttribute(getAttribute("method").value_or(""));
}

void SVGTextPathElement::setSpacing(TextPathSpacing spacing) {
  (void)setAttribute("spacing", spacing == TextPathSpacing::Auto ? "auto" : "exact");
}

TextPathSpacing SVGTextPathElement::spacing() const {
  return components::TextPathComponent::SpacingFromAttribute(getAttribute("spacing").value_or(""));
}

void SVGTextPathElement::setSide(TextPathSide side) {
  (void)setAttribute("side", side == TextPathSide::Right ? "right" : "left");
}

TextPathSide SVGTextPathElement::side() const {
  return components::TextPathComponent::SideFromAttribute(getAttribute("side").value_or(""));
}

}  // namespace donner::svg
