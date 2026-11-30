#include "donner/svg/SVGForeignObjectElement.h"

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SizedElementAttributes.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {
namespace {

using components::SizedElementProperties;

void InvalidateGeometry(EntityHandle handle) {
  components::LayoutSystem().invalidate(handle);
  components::RenderingContext(*handle.registry()).invalidateRenderTree();
}

}  // namespace

SVGForeignObjectElement SVGForeignObjectElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  // Foreign content is kept in the document tree but never rendered.
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  handle.emplace<components::SizedElementComponent>();
  return SVGForeignObjectElement(handle);
}

void SVGForeignObjectElement::setX(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::x, value);
  InvalidateGeometry(handle_);
}

void SVGForeignObjectElement::setY(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::y, value);
  InvalidateGeometry(handle_);
}

void SVGForeignObjectElement::setWidth(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::width,
                                 value);
  InvalidateGeometry(handle_);
}

void SVGForeignObjectElement::setHeight(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::height,
                                 value);
  InvalidateGeometry(handle_);
}

Lengthd SVGForeignObjectElement::x() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGForeignObjectElement::y() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGForeignObjectElement::width() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGForeignObjectElement::height() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::height);
}

}  // namespace donner::svg
