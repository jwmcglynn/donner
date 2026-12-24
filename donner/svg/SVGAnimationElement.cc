#include "donner/svg/SVGAnimationElement.h"

#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimationSystem.h"

namespace donner::svg {

std::optional<SVGElement> SVGAnimationElement::targetElement() const {
  // Resolving the target fills the namespace cache.
  DocumentWriteAccess access = handle_.writeAccess();
  Registry& registry = access.registry();
  const Entity target = components::AnimationSystem().animationTarget(registry, handle_.entity());
  return target != entt::null
             ? std::optional(CreateFromEntityHandle(EntityHandle(registry, target)))
             : std::nullopt;
}

Expected<double, DomError> SVGAnimationElement::getStartTime() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  if (const std::optional<double> begin = components::AnimationSystem().currentIntervalBegin(
          *handle_.registry(), handle_.entity())) {
    return *begin;
  }
  return Unexpected(DomError{DomErrorType::InvalidStateError, "No current interval"});
}

double SVGAnimationElement::getCurrentTime() const {
  DocumentReadAccess access = handle_.readAccess();
  return access.registry().ctx().get<components::SVGDocumentContext>().documentTime;
}

Expected<double, DomError> SVGAnimationElement::getSimpleDuration() const {
  DocumentReadAccess access = handle_.readAccess();
  if (const std::optional<double> duration = components::AnimationSystem().definedSimpleDuration(
          access.registry(), handle_.entity())) {
    return *duration;
  }
  return Unexpected(DomError{DomErrorType::NotSupportedError, "Simple duration is not defined"});
}

bool SVGAnimationElement::beginElement() {
  return beginElementAt(0.0);
}

bool SVGAnimationElement::beginElementAt(double offset) {
  return ownerDocument().beginAnimation(*this, offset);
}

bool SVGAnimationElement::endElement() {
  return endElementAt(0.0);
}

bool SVGAnimationElement::endElementAt(double offset) {
  return ownerDocument().endAnimation(*this, offset);
}

}  // namespace donner::svg
