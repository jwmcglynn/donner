#pragma once
/// @file

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"

namespace donner::svg::components {

/// One declarative timing source and its offset.
struct AnimationTimeSpecifier {
  /// An offset, a begin/end dependency, a repeat dependency, a host event, or an access key, which
  /// is never resolved.
  enum class Kind { Offset, Begin, End, Repeat, Event, AccessKey };
  Kind kind = Kind::Offset;  ///< Source type.
  std::string sourceId;      ///< Empty for an event or repeat of the animation target.
  std::string event;         ///< Host event name.
  double offset = 0;         ///< Signed offset in seconds.
  unsigned repeat = 0;       ///< One-based repeat index.
};

/// One parsed source id and its byte range in the timing-list value.
struct AnimationTimeSourceReference {
  std::string sourceId;   ///< Decoded source element id.
  std::size_t start = 0;  ///< First source-id byte in the timing-list value.
  std::size_t end = 0;    ///< One past the last source-id byte.
};

/** Parse a bounded timing list. Unsupported entries remain unresolved.
 * @param value Authored timing list.
 * @param references Optional parsed source-id output, cleared before parsing.
 * @return Parsed sources, or nullopt when a list exceeds its resource budget.
 */
std::optional<std::vector<AnimationTimeSpecifier>> ParseAnimationTimeList(
    std::string_view value, std::vector<AnimationTimeSourceReference>* references = nullptr);

/** Resolve animation intervals and select their state at an arbitrary document time.
 * @param registry Document storage.
 * @param animations Admitted animation declarations, in document order.
 * @param time Document time in seconds.
 * @param until Resolve dependency cycles up to this time if it is later than \p time.
 * @return False if dependency expansion exceeds the bounded timing budget.
 */
bool ResolveAnimationTimeline(Registry& registry, std::span<const Entity> animations, double time,
                              std::optional<double> until = std::nullopt);

/** Resolve intervals using the caller's shared reference allowance.
 * @param registry Document storage.
 * @param animations Admitted declarations in document order.
 * @param time Document time in seconds.
 * @param budget Shared sample or event allowance.
 * @param until Resolve dependency cycles up to this time if it is later than \p time.
 * @return False on timing or reference-work exhaustion.
 */
bool ResolveAnimationTimeline(Registry& registry, std::span<const Entity> animations, double time,
                              AnimationResourceBudget& budget,
                              std::optional<double> until = std::nullopt);

/** Retain a finite event instance time, without discarding earlier intervals.
 * @param times Sorted runtime instance times.
 * @param time New instance time.
 * @return Whether a new instance was retained.
 */
bool InsertAnimationInstance(std::vector<double>& times, double time);

}  // namespace donner::svg::components
