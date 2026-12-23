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

std::optional<double> SVGAnimationElement::getStartTime() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return components::AnimationSystem().currentIntervalBegin(*handle_.registry(), handle_.entity());
}

double SVGAnimationElement::getCurrentTime() const {
  DocumentReadAccess access = handle_.readAccess();
  return access.registry().ctx().get<components::SVGDocumentContext>().documentTime;
}

std::optional<double> SVGAnimationElement::getSimpleDuration() const {
  DocumentReadAccess access = handle_.readAccess();
  return components::AnimationSystem().definedSimpleDuration(access.registry(), handle_.entity());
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
