#include "donner/svg/SVGImageElement.h"

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SizedElementAttributes.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {
namespace {

using components::SizedElementProperties;

void InvalidateImage(EntityHandle handle) {
  components::LayoutSystem().invalidate(handle);
  handle.remove<components::LoadedImageComponent, components::LoadedSVGImageComponent>();
  components::RenderingContext(*handle.registry()).invalidateRenderTree();
}

}  // namespace

SVGImageElement SVGImageElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  handle.emplace<components::SizedElementComponent>();
  handle.emplace<components::PreserveAspectRatioComponent>();
  return SVGImageElement(handle);
}

void SVGImageElement::setHref(RcStringOrRef value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::ImageComponent>(access).href = RcString(value);
  InvalidateImage(handle_);
}

RcString SVGImageElement::href() const {
  const auto* component = handle_.try_get<components::ImageComponent>();
  return component ? component->href : "";
}

void SVGImageElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::PreserveAspectRatioComponent>(access).preserveAspectRatio =
      preserveAspectRatio;
  InvalidateImage(handle_);
}

PreserveAspectRatio SVGImageElement::preserveAspectRatio() const {
  const auto* component = handle_.try_get<components::PreserveAspectRatioComponent>();
  return component ? component->preserveAspectRatio : PreserveAspectRatio();
}

void SVGImageElement::setX(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::x, value);
  InvalidateImage(handle_);
}

void SVGImageElement::setY(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::y, value);
  InvalidateImage(handle_);
}

void SVGImageElement::setWidth(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::width,
                                 value);
  InvalidateImage(handle_);
}

void SVGImageElement::setHeight(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::height,
                                 value);
  InvalidateImage(handle_);
}

Lengthd SVGImageElement::x() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGImageElement::y() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGImageElement::width() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGImageElement::height() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::height);
}

}  // namespace donner::svg
