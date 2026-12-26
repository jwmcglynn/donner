#include "donner/svg/SVGGradientElement.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/PaintSystem.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

SVGGradientElement::SVGGradientElement(EntityHandle handle) : SVGElement(handle) {
  handle.emplace<components::GradientComponent>();
}

std::optional<RcString> SVGGradientElement::href() const {
  const auto* component = handle_.try_get<components::GradientComponent>();
  const std::optional<Reference> maybeHref = component ? component->href : std::nullopt;
  if (maybeHref) {
    return maybeHref.value().href;
  } else {
    return std::nullopt;
  }
}

GradientUnits SVGGradientElement::gradientUnits() const {
  const auto* component = handle_.try_get<components::GradientComponent>();
  return component ? component->gradientUnits.value_or(GradientUnits::Default)
                   : GradientUnits::Default;
}

Transform2d SVGGradientElement::gradientTransform() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return components::LayoutSystem().getRawEntityFromParentTransform(handle_);
}

std::optional<Transform2d> SVGGradientElement::authoredGradientTransform() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  components::StyleSystem().computeStyle(handle_, disabledSink);
  if (!components::HasAuthoredPaintTransform(handle_)) {
    return std::nullopt;
  }
  return components::LayoutSystem().getEntityFromParentTransform(handle_);
}

GradientSpreadMethod SVGGradientElement::spreadMethod() const {
  const auto* component = handle_.try_get<components::GradientComponent>();
  return component ? component->spreadMethod.value_or(GradientSpreadMethod::Default)
                   : GradientSpreadMethod::Default;
}

void SVGGradientElement::setHref(const std::optional<RcString>& value) {
  if (value) {
    setHrefAttribute(std::string_view(*value));
  } else {
    setHrefAttribute(std::nullopt);
  }
}

void SVGGradientElement::setGradientUnits(GradientUnits value) {
  (void)setAttribute("gradientUnits", value == GradientUnits::UserSpaceOnUse ? "userSpaceOnUse"
                                                                             : "objectBoundingBox");
}

void SVGGradientElement::setGradientTransform(const Transform2d& value) {
  if (!details::IsFiniteTransform(value)) {
    return;
  }
  const RcString serialized = toSVGTransformString(value);
  (void)setAttribute("gradientTransform",
                     serialized.empty() ? RcString("matrix(1 0 0 1 0 0)") : serialized);
}

std::vector<TransformFunction> SVGGradientElement::gradientTransformList() const {
  return transformListAttribute("gradientTransform");
}

bool SVGGradientElement::setGradientTransformList(const std::vector<TransformFunction>& functions) {
  return setTransformListAttribute("gradientTransform", functions);
}

void SVGGradientElement::setSpreadMethod(GradientSpreadMethod value) {
  std::string_view keyword = "pad";
  if (value == GradientSpreadMethod::Reflect) {
    keyword = "reflect";
  } else if (value == GradientSpreadMethod::Repeat) {
    keyword = "repeat";
  }
  (void)setAttribute("spreadMethod", keyword);
}

void SVGGradientElement::invalidate() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  components::RenderingContext(*handle_.registry()).invalidateRenderTree();
}

}  // namespace donner::svg
