#pragma once
/// @file

#include <optional>

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg {

/**
 * Base class of the \ref elements_animation that have timing: \ref xml_animate, \ref
 * xml_animateMotion, \ref xml_animateTransform and \ref xml_set.
 *
 * The timing queries follow the document clock, so they answer for the time last passed to
 * \ref SVGDocument::setTime and do not need a render first.
 *
 * ```
 * document.setTime(1.5);
 * auto animation = document.querySelector("#fade")->cast<SVGAnimationElement>();
 * if (Expected<double, DomError> start = animation.getStartTime()) {
 *   // The current interval begins, or began, at *start seconds.
 * }
 * ```
 *
 * @see https://svgwg.org/specs/animations/#InterfaceSVGAnimationElement
 */
class SVGAnimationElement : public SVGElement {
protected:
  /**
   * Constructor to be called by derived classes. \ref SVGAnimationElement cannot be instantiated
   * directly.
   *
   * @param handle Internal handle to wrap.
   */
  explicit SVGAnimationElement(EntityHandle handle) : SVGElement(handle) {}

public:
  /**
   * Returns true if the given element type can be cast to \ref SVGAnimationElement.
   *
   * @param type Element type to check.
   */
  static constexpr bool IsBaseOf(ElementType type) {
    return type == ElementType::Animate || type == ElementType::AnimateMotion ||
           type == ElementType::AnimateTransform || type == ElementType::Set;
  }

  /**
   * Get the element being animated: the one the `href` attribute (or `xlink:href`, if there is no
   * `href`) references, or the parent element if neither attribute is present.
   *
   * This updates cached document state, so it takes write access. In \ref
   * donner::svg::ThreadingMode::ConcurrentDom, do not call it inside a read scope while other
   * threads may also hold read access, which is a fatal error; use a write scope instead.
   *
   * @return The target element, or \c std::nullopt if nothing is being animated, because the
   *   reference does not match an SVG element in the document or because this element is not in the
   *   document.
   */
  std::optional<SVGElement> targetElement() const;

  /**
   * Get the begin time of the current interval, in seconds of document time.
   *
   * The current interval is the one that is active at the current document time, or otherwise the
   * next one to begin, so the returned time may be in the future. Once the last interval has ended
   * there is no current interval, including when `fill="freeze"` keeps its final value.
   *
   * This updates cached document state, so it takes write access. In \ref
   * donner::svg::ThreadingMode::ConcurrentDom, do not call it inside a read scope while other
   * threads may also hold read access, which is a fatal error; use a write scope instead.
   *
   * @return The begin time, or `InvalidStateError` if there is no current interval. That is also
   *   the case for an element that is not in the document, in documents with
   *   \ref donner::svg::ProcessingMode::SecureStatic, which do not animate, and in documents that
   *   exceed the animation limits, for example with more than 4096 animations.
   */
  Expected<double, DomError> getStartTime() const;

  /**
   * Get the current time of the document's animation timeline in seconds, the same value as
   * \ref SVGDocument::currentTime.
   */
  double getCurrentTime() const;

  /**
   * Get the simple duration in seconds: the length of one iteration, given by the `dur` attribute
   * and not affected by repeats, `end`, `min` or `max`.
   *
   * @return The simple duration, or `NotSupportedError` if it is not defined, because `dur` is
   *   missing, `indefinite`, or not a clock value greater than zero.
   */
  Expected<double, DomError> getSimpleDuration() const;

  /**
   * Begin the animation at the current document time, subject to its `restart` attribute.
   * Equivalent to \ref beginElementAt with an offset of zero.
   *
   * @return Whether a begin time was added, see \ref SVGDocument::beginAnimation.
   */
  bool beginElement();

  /**
   * Begin the animation at an offset from the current document time, subject to its `restart`
   * attribute.
   *
   * @param offset Seconds relative to the current document time, which may be negative.
   * @return Whether a begin time was added, see \ref SVGDocument::beginAnimation.
   */
  bool beginElementAt(double offset);

  /**
   * End the animation at the current document time. Equivalent to \ref endElementAt with an offset
   * of zero.
   *
   * @return Whether an end time was added, see \ref SVGDocument::endAnimation.
   */
  bool endElement();

  /**
   * End the animation at an offset from the current document time. Ignored if the animation is not
   * active at the current document time.
   *
   * @param offset Seconds relative to the current document time.
   * @return Whether an end time was added, see \ref SVGDocument::endAnimation.
   */
  bool endElementAt(double offset);
};

}  // namespace donner::svg
