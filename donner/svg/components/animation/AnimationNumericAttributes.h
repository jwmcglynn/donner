#pragma once
/// @file

#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string_view>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg::components {

/**
 * The most numbers an animated filter number list keeps: one more than the attribute's structural
 * limit, so a longer list is still over the limit and fails closed like the authored value, while
 * the rest of it is never read.
 *
 * @param name Animated attribute name.
 * @return The count for `values`, `kernelMatrix` and `tableValues`; zero for other attributes.
 */
constexpr std::size_t AnimatedFilterListCapacity(std::string_view name) {
  if (name == "values") {
    return kMaximumFilterColorMatrixValues + 1;
  }
  if (name == "kernelMatrix") {
    return kMaximumFilterKernelValues + 1;
  }
  return name == "tableValues" ? kMaximumFilterTableValues + 1 : 0;
}

/// A numeric attribute, the authored member that holds it and the member for its active override.
template <typename Component, typename Animated, typename Value>
struct AnimationNumberField {
  std::string_view attribute;               //!< Attribute name. Refers to a string literal.
  Value Component::* base;                  //!< Authored value.
  std::optional<double> Animated::* value;  //!< Active animation override.
};

/** Visit a matching numeric field on an existing component.
 * @param registry Document storage with write access held.
 * @param target Animation target.
 * @param name Attribute name.
 * @param fields Attribute/member mappings for this component type.
 * @param visitor Called once with the authored component, its member pointer and the member pointer
 *   of the override when found.
 * @return Whether a matching field exists on this target.
 */
template <typename Component, typename Animated, typename Value, typename Visitor>
bool VisitAnimationNumberFields(
    Registry& registry, Entity target, std::string_view name,
    std::initializer_list<AnimationNumberField<Component, Animated, Value>> fields,
    Visitor& visitor) {
  const auto* component = registry.try_get<Component>(target);
  if (!component) {
    return false;
  }
  for (const auto& field : fields) {
    if (field.attribute == name) {
      visitor(*component, field.base, field.value);
      return true;
    }
  }
  return false;
}

/** Use one field mapping for numeric animation application and underlying-value reads.
 * @param registry Document storage with write access held.
 * @param target Animation target.
 * @param name Attribute name.
 * @param visitor Called with the authored component, its numeric member pointer and the member
 *   pointer of the override.
 * @return Whether this is a supported numeric attribute on the target.
 */
template <typename Visitor>
bool VisitAnimationNumberAttribute(Registry& registry, Entity target, std::string_view name,
                                   Visitor&& visitor) {
  return VisitAnimationNumberFields<FEOffsetComponent, AnimatedFEOffsetComponent, double>(
             registry, target, name,
             {{"dx", &FEOffsetComponent::dx, &AnimatedFEOffsetComponent::dx},
              {"dy", &FEOffsetComponent::dy, &AnimatedFEOffsetComponent::dy}},
             visitor) ||
         VisitAnimationNumberFields<FEDropShadowComponent, AnimatedFEDropShadowComponent, double>(
             registry, target, name,
             {{"dx", &FEDropShadowComponent::dx, &AnimatedFEDropShadowComponent::dx},
              {"dy", &FEDropShadowComponent::dy, &AnimatedFEDropShadowComponent::dy}},
             visitor) ||
         VisitAnimationNumberFields<FECompositeComponent, AnimatedFECompositeComponent, double>(
             registry, target, name,
             {{"k1", &FECompositeComponent::k1, &AnimatedFECompositeComponent::k1},
              {"k2", &FECompositeComponent::k2, &AnimatedFECompositeComponent::k2},
              {"k3", &FECompositeComponent::k3, &AnimatedFECompositeComponent::k3},
              {"k4", &FECompositeComponent::k4, &AnimatedFECompositeComponent::k4}},
             visitor) ||
         VisitAnimationNumberFields<FEFuncComponent, AnimatedFEFuncComponent, double>(
             registry, target, name,
             {{"slope", &FEFuncComponent::slope, &AnimatedFEFuncComponent::slope},
              {"intercept", &FEFuncComponent::intercept, &AnimatedFEFuncComponent::intercept},
              {"amplitude", &FEFuncComponent::amplitude, &AnimatedFEFuncComponent::amplitude},
              {"exponent", &FEFuncComponent::exponent, &AnimatedFEFuncComponent::exponent},
              {"offset", &FEFuncComponent::offset, &AnimatedFEFuncComponent::offset}},
             visitor) ||
         VisitAnimationNumberFields<FEConvolveMatrixComponent, AnimatedFEConvolveMatrixComponent,
                                    double>(
             registry, target, name,
             {{"bias", &FEConvolveMatrixComponent::bias, &AnimatedFEConvolveMatrixComponent::bias}},
             visitor) ||
         VisitAnimationNumberFields<FEConvolveMatrixComponent, AnimatedFEConvolveMatrixComponent,
                                    std::optional<double>>(
             registry, target, name,
             {{"divisor", &FEConvolveMatrixComponent::divisor,
               &AnimatedFEConvolveMatrixComponent::divisor}},
             visitor) ||
         VisitAnimationNumberFields<FEDisplacementMapComponent, AnimatedFEDisplacementMapComponent,
                                    double>(registry, target, name,
                                            {{"scale", &FEDisplacementMapComponent::scale,
                                              &AnimatedFEDisplacementMapComponent::scale}},
                                            visitor) ||
         VisitAnimationNumberFields<FETurbulenceComponent, AnimatedFETurbulenceComponent, double>(
             registry, target, name,
             {{"seed", &FETurbulenceComponent::seed, &AnimatedFETurbulenceComponent::seed}},
             visitor) ||
         VisitAnimationNumberFields<FEDiffuseLightingComponent, AnimatedFEDiffuseLightingComponent,
                                    double>(
             registry, target, name,
             {{"surfaceScale", &FEDiffuseLightingComponent::surfaceScale,
               &AnimatedFEDiffuseLightingComponent::surfaceScale},
              {"diffuseConstant", &FEDiffuseLightingComponent::diffuseConstant,
               &AnimatedFEDiffuseLightingComponent::diffuseConstant}},
             visitor) ||
         VisitAnimationNumberFields<FESpecularLightingComponent,
                                    AnimatedFESpecularLightingComponent, double>(
             registry, target, name,
             {{"surfaceScale", &FESpecularLightingComponent::surfaceScale,
               &AnimatedFESpecularLightingComponent::surfaceScale},
              {"specularConstant", &FESpecularLightingComponent::specularConstant,
               &AnimatedFESpecularLightingComponent::specularConstant},
              {"specularExponent", &FESpecularLightingComponent::specularExponent,
               &AnimatedFESpecularLightingComponent::specularExponent}},
             visitor) ||
         VisitAnimationNumberFields<LightSourceComponent, AnimatedLightSourceComponent, double>(
             registry, target, name,
             {{"azimuth", &LightSourceComponent::azimuth, &AnimatedLightSourceComponent::azimuth},
              {"elevation", &LightSourceComponent::elevation,
               &AnimatedLightSourceComponent::elevation},
              {"x", &LightSourceComponent::x, &AnimatedLightSourceComponent::x},
              {"y", &LightSourceComponent::y, &AnimatedLightSourceComponent::y},
              {"z", &LightSourceComponent::z, &AnimatedLightSourceComponent::z},
              {"pointsAtX", &LightSourceComponent::pointsAtX,
               &AnimatedLightSourceComponent::pointsAtX},
              {"pointsAtY", &LightSourceComponent::pointsAtY,
               &AnimatedLightSourceComponent::pointsAtY},
              {"pointsAtZ", &LightSourceComponent::pointsAtZ,
               &AnimatedLightSourceComponent::pointsAtZ},
              {"specularExponent", &LightSourceComponent::spotExponent,
               &AnimatedLightSourceComponent::spotExponent}},
             visitor) ||
         VisitAnimationNumberFields<LightSourceComponent, AnimatedLightSourceComponent,
                                    std::optional<double>>(
             registry, target, name,
             {{"limitingConeAngle", &LightSourceComponent::limitingConeAngle,
               &AnimatedLightSourceComponent::limitingConeAngle}},
             visitor);
}

}  // namespace donner::svg::components
