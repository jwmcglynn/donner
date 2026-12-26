#pragma once
/// @file

#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

#include "donner/svg/components/animation/AnimateTransformComponent.h"
#include "donner/svg/components/animation/AnimateValueComponent.h"
#include "donner/svg/components/animation/AnimationValueMath.h"
#include "donner/svg/components/animation/ContextualLengthRecipe.h"
#include "donner/svg/components/animation/SetAnimationComponent.h"

namespace donner::svg::components {

class AnimationResourceBudget;

/// Whether a layer computes its value from an offset, so that the result can leave the range of the
/// property although every operand is valid.
/// @param value Value declaration, or null for a set declaration.
/// @param iteration Number of completed iterations.
/// @param underlyingCombined Whether this holds for the value beneath the layer, which is where a
///   `to` animation without `from` starts.
bool IsCombinedAnimationValue(const AnimateValueComponent* value, double iteration,
                              bool underlyingCombined);

namespace detail {

/// Recursive implementation of \ref donner::svg::components::SampleContextualAnimationRecipe.
/// @param recipe Admitted stack to fold.
/// @param base Value that frozen-underlying layers start from.
/// @param underlying Value beneath the first layer.
/// @param sampler Callable(sample, lowerValue) or Callable(sample, lowerValue, underlyingCombined)
///   returning a contributed value or nullopt.
/// @param combined False on entry. Set to \ref IsCombinedAnimationValue of the last contributing
///   layer.
template <typename Value, typename Sampler>
std::optional<Value> SampleContextualAnimationRecipeImpl(const ContextualLengthRecipe& recipe,
                                                         const Value& base, Value underlying,
                                                         Sampler& sampler, bool& combined) {
  std::optional<Value> result;
  for (const auto& sample : recipe.samples) {
    Value layerUnderlying = underlying;
    bool underlyingCombined = combined;
    if (sample.usesFrozenUnderlying) {
      layerUnderlying = base;
      underlyingCombined = false;
    }
    if (sample.frozenUnderlying) {
      bool frozenCombined = false;
      if (auto frozen = SampleContextualAnimationRecipeImpl(*sample.frozenUnderlying, base, base,
                                                            sampler, frozenCombined)) {
        layerUnderlying = std::move(*frozen);
        underlyingCombined = frozenCombined;
      }
    }
    auto value = [&]() {
      if constexpr (std::is_invocable_v<Sampler&, const ContextualLengthSample&, const Value&,
                                        bool>) {
        return sampler(sample, layerUnderlying, underlyingCombined);
      } else {
        return sampler(sample, layerUnderlying);
      }
    }();
    if (value) {
      underlying = *value;
      result = std::move(*value);
      combined = IsCombinedAnimationValue(std::get_if<AnimateValueComponent>(&sample.declaration),
                                          sample.iteration, underlyingCombined);
    }
  }
  return result;
}

}  // namespace detail

/** Fold an admitted contextual animation stack, rebuilding frozen to-only underliers as needed.
 * @tparam Value Owning consumer value copied at frozen sandwich boundaries.
 * @param recipe Immutable admitted stack.
 * @param underlying Authored, styled, or typed base for the referencing instance.
 * @param sampler Callable(sample, lowerValue) or Callable(sample, lowerValue, underlyingCombined)
 *   returning a valid contributed value or nullopt.
 * @param clamp Callable(value) that brings the result into the range of the property. Called only
 *   for the final value, and only if it is computed from an offset.
 * @return Last valid contribution, or nullopt when no layer contributes.
 */
template <typename Value, typename Sampler, typename Clamp>
std::optional<Value> SampleContextualAnimationRecipe(const ContextualLengthRecipe& recipe,
                                                     Value underlying, Sampler&& sampler,
                                                     Clamp&& clamp) {
  bool combined = false;
  auto result = detail::SampleContextualAnimationRecipeImpl(recipe, underlying, underlying, sampler,
                                                            combined);
  if (result && combined) {
    clamp(*result);
  }
  return result;
}

/// \ref SampleContextualAnimationRecipe for a property that allows every value.
template <typename Value, typename Sampler>
std::optional<Value> SampleContextualAnimationRecipe(const ContextualLengthRecipe& recipe,
                                                     Value underlying, Sampler&& sampler) {
  return SampleContextualAnimationRecipe(recipe, std::move(underlying), sampler, [](Value&) {});
}

/** Sample one animation without document or timing side effects.
 * @param progress Progress within the current iteration.
 * @param iteration Number of completed iterations.
 * @param setComp Set declaration, or null.
 * @param valueComp Value declaration, or null.
 * @param transformComp Transform declaration, or null. Exactly one declaration must be supplied.
 * @param underlying Current lower-layer value.
 * @param context Coordinate and color context.
 * @param budget Optional shared path admission; borrowed only during this call.
 * @return Owning attribute/value pair, or nullopt when the declaration cannot be sampled.
 */
std::optional<std::pair<std::string, std::string>> SampleAnimationValue(
    double progress, double iteration, const SetAnimationComponent* setComp,
    const AnimateValueComponent* valueComp, const AnimateTransformComponent* transformComp,
    const std::string& underlying, const AnimationValueContext& context,
    AnimationResourceBudget* budget = nullptr);

/** Evaluate an admitted contextual length stack with the shared interpolation rules.
 * @param recipe Immutable, previously admitted samples in sandwich order.
 * @param underlying Authored or typed base value in this instance.
 * @param context Actual percentage and font context.
 * @return Final finite single length within the range of the attribute, or nullopt when no layer
 * contributes.
 * The caller must admit recipe.evaluationWork before invoking this operation.
 */
std::optional<Lengthd> SampleContextualLengthRecipe(const ContextualLengthRecipe& recipe,
                                                    Lengthd underlying,
                                                    const AnimationValueContext& context);

/// An animated value of a property that takes a length or `auto`.
struct AnimatedLengthOrAuto {
  Lengthd length;       ///< The length, or the length that `auto` stands for.
  bool isAuto = false;  ///< Whether the value is `auto`.
};

/** Like \ref SampleContextualLengthRecipe, for a property that also takes `auto`. There is no value
 * between `auto` and a length, so an animation between them is discrete.
 * @param recipe Immutable, previously admitted samples in sandwich order.
 * @param underlying Authored or typed base value in this instance.
 * @param autoLength The length that `auto` stands for, which higher layers can add to.
 * @param context Actual percentage and font context.
 * @return Final value, or nullopt when no layer contributes.
 */
std::optional<AnimatedLengthOrAuto> SampleContextualLengthOrAutoRecipe(
    const ContextualLengthRecipe& recipe, Lengthd underlying, Lengthd autoLength,
    const AnimationValueContext& context);

}  // namespace donner::svg::components
