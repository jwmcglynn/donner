#include "donner/svg/SVGUseElement.h"

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SizedElementAttributes.h"
#include "donner/svg/UseReference.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

std::optional<SVGUseElement::InstanceReference> SVGUseElement::instanceReference() const {
  [[maybe_unused]] const auto access = handle_.writeAccess();
  restoreStandaloneState();
  Registry& registry = *handle_.registry();
  const auto reference = components::RenderingContext(registry).useReference(handle_.entity());
  if (!reference) {
    return std::nullopt;
  }
  const auto& [source, instanceFromSource] = *reference;
  const auto* lifetime = registry.try_get<components::NodeLifetimeComponent>(source);
  if (!lifetime || lifetime->treeState != components::NodeLifetimeComponent::TreeState::Attached) {
    return std::nullopt;
  }
  return InstanceReference{SVGElement(EntityHandle(registry, source)), instanceFromSource};
}

std::optional<Box2d> SVGUseElement::worldBounds() const {
  [[maybe_unused]] const auto access = handle_.writeAccess();
  restoreStandaloneState();
  return components::RenderingContext(*handle_.registry()).useWorldBounds(handle_.entity());
}

std::vector<Box2d> SVGUseElement::sharedInstanceWorldBounds() const {
  [[maybe_unused]] const auto access = handle_.writeAccess();
  restoreStandaloneState();
  return components::RenderingContext(*handle_.registry()).sharedUseWorldBounds(handle_.entity());
}

std::vector<Transform2d> SVGUseElement::sharedInstanceTransforms() const {
  [[maybe_unused]] const auto access = handle_.writeAccess();
  restoreStandaloneState();
  return components::RenderingContext(*handle_.registry()).sharedUseTransforms(handle_.entity());
}

bool SVGUseElement::intersectsWorldRect(const Box2d& rect) const {
  [[maybe_unused]] const auto access = handle_.writeAccess();
  restoreStandaloneState();
  return !components::RenderingContext(*handle_.registry())
              .findUseIntersections(handle_.entity(), rect, /*maximumHits=*/1)
              .empty();
}

SVGUseElement SVGUseElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::SizedElementComponent>().applyTranslationForUseElement = true;
  return SVGUseElement(handle);
}

void SVGUseElement::setHref(const RcString& value) {
  // Like the other typed setters, this updates the DOM attribute without editing source text; the
  // stored `href` attribute is what the reference is resolved from.
  (void)setAttributeFromXMLMutation(xml::XMLQualifiedNameRef("href"), value);
}

RcString SVGUseElement::href() const {
  if (const auto* component = handle_.try_get<components::ShadowTreeComponent>()) {
    if (auto maybeMainHref = component->mainHref()) {
      return maybeMainHref.value();
    }
  }

  return "";
}

void SVGUseElement::setX(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::SizedElementComponent>(access).properties.x.set(
      value, css::Specificity::Override());
  InvalidateUseGeometry(handle_);
}

void SVGUseElement::setY(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::SizedElementComponent>(access).properties.y.set(
      value, css::Specificity::Override());
  InvalidateUseGeometry(handle_);
}

void SVGUseElement::setWidth(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::SizedElementComponent>(access).properties.width.set(
      value, css::Specificity::Override());
  InvalidateUseGeometry(handle_);
}

void SVGUseElement::setHeight(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::SizedElementComponent>(access).properties.height.set(
      value, css::Specificity::Override());
  InvalidateUseGeometry(handle_);
}

Lengthd SVGUseElement::x() const {
  const auto* component = handle_.try_get<components::SizedElementComponent>();
  return component ? component->properties.x.get().value()
                   : components::SizedElementComponent().properties.x.get().value();
}

Lengthd SVGUseElement::y() const {
  const auto* component = handle_.try_get<components::SizedElementComponent>();
  return component ? component->properties.y.get().value()
                   : components::SizedElementComponent().properties.y.get().value();
}

std::optional<Lengthd> SVGUseElement::width() const {
  const auto* component = handle_.try_get<components::SizedElementComponent>();
  return component ? component->properties.width.get() : std::nullopt;
}

std::optional<Lengthd> SVGUseElement::height() const {
  const auto* component = handle_.try_get<components::SizedElementComponent>();
  return component ? component->properties.height.get() : std::nullopt;
}

Lengthd SVGUseElement::computedX() const {
  return details::GetComputedSizedElementLength(handle_, &components::SizedElementProperties::x).value();
}

Lengthd SVGUseElement::computedY() const {
  return details::GetComputedSizedElementLength(handle_, &components::SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGUseElement::computedWidth() const {
  return details::GetComputedSizedElementLength(handle_, &components::SizedElementProperties::width);
}

std::optional<Lengthd> SVGUseElement::computedHeight() const {
  return details::GetComputedSizedElementLength(handle_, &components::SizedElementProperties::height);
}

}  // namespace donner::svg
