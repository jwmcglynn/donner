#pragma once
/// @file

#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace donner::svg {

class SVGElement;

/// Target attribute and authored candidate values of one `<animate>` or `<set>` element.
struct SVGAnimatedAttributeValues {
  std::string attributeName;        ///< Value of the `attributeName` attribute.
  std::vector<std::string> values;  ///< `from`, `to` and `by` when present, then each keyframe.

  /// Equality operator.
  bool operator==(const SVGAnimatedAttributeValues& other) const = default;

  /// Output the attribute name and values, for test diagnostics.
  friend std::ostream& operator<<(std::ostream& os, const SVGAnimatedAttributeValues& value) {
    os << value.attributeName << " [";
    for (const std::string& item : value.values) {
      os << " '" << item << "'";
    }
    return os << " ]";
  }
};

/// Conservatively determine whether an animation may target \p element.
///
/// An animation element (\ref xml_animate, \ref xml_animateTransform, \ref xml_animateMotion,
/// \ref xml_set) animates the element named by its `href`, or its own parent when `href` is absent.
/// A caller that must not change how a document paints uses this to tell whether an element is
/// observed by an animation: a group holding an animation element is animated without naming
/// itself anywhere, and moving a child out of it changes what the animation applies to.
///
/// Work is bounded. When the analysis exhausts its budget, this returns true, so callers cannot
/// treat an incomplete query as permission to move an element out of an animated container.
///
/// @param element Element to test.
/// @return True for a target or exhausted analysis; false only for a proven non-target.
bool IsAnimationTarget(const SVGElement& element);

/// The element ids an animation `begin` or `end` value names, in order: the source of each
/// syncbase (`a.end`), event-base (`a.click`), and repeat (`a.repeat(2)`) time. The value is parsed
/// with the same timing-list parser the animation system uses, so offsets, wallclock and
/// `indefinite` times name nothing, and a value that does not parse names nothing.
///
/// @param timeList A `begin` or `end` attribute value.
/// @return The named ids, possibly repeated, or empty.
std::vector<std::string> AnimationTimingSourceIds(std::string_view timeList);

/// Read the parsed target attribute and value list of an \ref xml_animate or \ref xml_set element.
///
/// The values are the parser's split of the `values` keyframe list plus any `from`, `to` and `by`
/// values, each as authored. Callers that must find every resource an animation can reference
/// read them here instead of re-splitting attribute text.
///
/// @param element Element to inspect.
/// @return The attribute and values, or \c std::nullopt when \p element is not an `<animate>` or
///   `<set>` element.
std::optional<SVGAnimatedAttributeValues> AnimatedAttributeValues(const SVGElement& element);

}  // namespace donner::svg
