#pragma once
/// @file

#include <optional>

#include "donner/base/Length.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/layout/SizedElementComponent.h"

namespace donner::svg::details {

/// One of the `x`, `y`, `width` or `height` properties of \ref components::SizedElementProperties.
using SizedElementLength = Property<Lengthd> components::SizedElementProperties::*;

/**
 * Read a geometry property of a sized element, falling back to the property's initial value when
 * the element has no \ref components::SizedElementComponent.
 *
 * @param handle Element anchor.
 * @param property Property to read.
 * @return The property value, or \c std::nullopt when it has no value (`width` and `height`
 *   have no initial value).
 */
std::optional<Lengthd> GetSizedElementLength(const ElementAnchor& handle,
                                             SizedElementLength property);

/**
 * Read the computed value of a geometry property of a sized element: the property after the CSS
 * cascade and any animation applied by the last render, with its authored units retained.
 *
 * @param handle Element anchor.
 * @param property Property to read.
 * @return The computed value, or \c std::nullopt when it is `auto` (`width` and `height` only).
 */
std::optional<Lengthd> GetComputedSizedElementLength(const ElementAnchor& handle,
                                                     SizedElementLength property);

}  // namespace donner::svg::details
