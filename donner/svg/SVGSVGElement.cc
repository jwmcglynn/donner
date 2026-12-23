#include "donner/svg/SVGSVGElement.h"

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGQuerySelector.h"
#include "donner/svg/SizedElementAttributes.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/core/UserAgentStylesheet.h"

namespace donner::svg {

using components::SizedElementProperties;

SVGSVGElement SVGSVGElement::CreateOn(EntityHandle handle, std::string_view userAgentStylesheet) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::ViewBoxComponent>();
  handle.emplace<components::PreserveAspectRatioComponent>();
  handle.emplace<components::SizedElementComponent>();

  auto& stylesheetComponent = handle.emplace<components::StylesheetComponent>();
  stylesheetComponent.isUserAgentStylesheet = true;

  // From https://www.w3.org/TR/SVG2/styling.html#UAStyleSheet
  stylesheetComponent.parseStylesheet(userAgentStylesheet.empty() ? kUserAgentStylesheet
                                                                  : userAgentStylesheet);
  return SVGSVGElement(handle);
}

std::optional<Box2d> SVGSVGElement::viewBox() const {
  return handle_.get<components::ViewBoxComponent>().viewBox;
}

PreserveAspectRatio SVGSVGElement::preserveAspectRatio() const {
  return handle_.get<components::PreserveAspectRatioComponent>().preserveAspectRatio;
}

Lengthd SVGSVGElement::x() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGSVGElement::y() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGSVGElement::width() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGSVGElement::height() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::height);
}

Lengthd SVGSVGElement::computedX() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGSVGElement::computedY() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGSVGElement::computedWidth() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGSVGElement::computedHeight() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::height);
}

void SVGSVGElement::setViewBox(std::optional<Box2d> viewBox) {
  auto mutation = mutationScope(
      [this]() { components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/true); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get<components::ViewBoxComponent>(access).viewBox = viewBox;
}

void SVGSVGElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  auto mutation = mutationScope(
      [this]() { components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/true); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get<components::PreserveAspectRatioComponent>(access).preserveAspectRatio =
      preserveAspectRatio;
}

void SVGSVGElement::setX(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::x, value);
}

void SVGSVGElement::setY(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::y, value);
}

void SVGSVGElement::setWidth(std::optional<Lengthd> value) {
  auto mutation = mutationScope(
      [this]() { components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/true); });
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::width, value);
}

void SVGSVGElement::setHeight(std::optional<Lengthd> value) {
  auto mutation = mutationScope(
      [this]() { components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/true); });
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::height,
                                 value);
}

std::optional<SVGElement> SVGSVGElement::getElementById(std::string_view id) const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  return details::FindDescendantById(id, handle_.resolve());
}

}  // namespace donner::svg
