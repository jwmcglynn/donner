#include "donner/svg/SVGStopElement.h"

#include "donner/base/FormatNumber.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/paint/PaintSystem.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

SVGStopElement SVGStopElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::Nonrenderable);
  handle.emplace<components::StopComponent>();
  return SVGStopElement(handle);
}

void SVGStopElement::setOffset(float value) {
  if (!details::IsFiniteNumber(value)) {
    return;
  }
  assert(value >= 0.0f && value <= 1.0f);
  (void)setAttribute("offset", donner::detail::FormatNumberForSVG(value));
}

void SVGStopElement::setStopColor(css::Color value) {
  const std::string formatted =
      value.isCurrentColor() ? std::string("currentColor") : value.asRGBA().toHexString();
  (void)setAttribute("stop-color", formatted);
}

void SVGStopElement::setStopOpacity(double value) {
  if (!details::IsFiniteNumber(value)) {
    return;
  }
  assert(value >= 0.0 && value <= 1.0);
  (void)setAttribute("stop-opacity", donner::detail::FormatNumberForSVG(value));
}

float SVGStopElement::offset() const {
  const auto* component = handle_.try_get<components::StopComponent>();
  return component ? component->properties.offset : components::StopProperties().offset;
}

css::Color SVGStopElement::stopColor() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* component = handle_.try_get<components::StopComponent>();
  const auto* style = specifiedStyle();
  if (style && style->stopColor.isSpecified() &&
      (!component || style->stopColor.specificity >= component->properties.stopColor.specificity)) {
    return style->stopColor.get().value();
  }
  return component ? component->properties.stopColor.get().value()
                   : components::StopProperties().stopColor.get().value();
}

double SVGStopElement::stopOpacity() const {
  const auto* component = handle_.try_get<components::StopComponent>();
  return component ? component->properties.stopOpacity.get().value()
                   : components::StopProperties().stopOpacity.get().value();
}

css::Color SVGStopElement::computedStopColor() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const components::ComputedStopComponent& computed = components::PaintSystem().createComputedStop(
      handle_, handle_.get_or_emplace<components::StopComponent>(access), disabledSink);
  return computed.properties.stopColor.get().value();
}

double SVGStopElement::computedStopOpacity() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const components::ComputedStopComponent& computed = components::PaintSystem().createComputedStop(
      handle_, handle_.get_or_emplace<components::StopComponent>(access), disabledSink);
  return computed.properties.stopOpacity.get().value();
}

void SVGStopElement::invalidate() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  handle_.remove<components::ComputedStopComponent>(access);
  components::RenderingContext(*handle_.registry()).invalidateRenderTree();
}

}  // namespace donner::svg
