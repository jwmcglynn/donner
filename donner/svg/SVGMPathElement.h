#pragma once
/// @file

#include <optional>

#include "donner/base/RcString.h"
#include "donner/base/RcStringOrRef.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg {

/**
 * @page xml_mpath &lt;mpath&gt;
 * Supplies a local path reference to a parent \ref xml_animateMotion.
 *
 * - DOM object: SVGMPathElement
 * - Specification: https://svgwg.org/specs/animations/#MPathElement
 *
 * `href="#route"` refers to a path element in the same document; `xlink:href` is also accepted.
 * Changes to the referenced path data are sampled on the next frame. Missing, foreign-namespace,
 * or non-path targets produce no motion instead of falling back to the parent's inline path.
 * External resources are not fetched for motion references.
 */

/// DOM wrapper for the \ref xml_mpath element.
class SVGMPathElement : public SVGElement {
  friend class details::ElementFactory;

protected:
  /// Wrap an existing element.
  explicit SVGMPathElement(EntityHandle handle) : SVGElement(handle) {}
  /**
   * Initialize the element on the supplied internal handle.
   *
   * @param handle Internal handle to initialize.
   */
  static SVGMPathElement CreateOn(EntityHandle handle);

public:
  static constexpr ElementType Type = ElementType::MPath;  ///< Element type.
  static constexpr std::string_view Tag{"mpath"};          ///< XML tag.

  /**
   * Get the reference to the motion path, the authored value of the `href` attribute or of
   * `xlink:href` if there is no `href`.
   *
   * @return The reference, such as `#route`, or \c std::nullopt if neither attribute is present.
   */
  std::optional<RcString> href() const;

  /**
   * Set the reference to the motion path. This writes the `href` attribute, which takes precedence
   * over `xlink:href`, and does not edit the document's source text.
   *
   * @param value Reference to a \ref xml_path element in this document, such as `#route`. Pass \c
   *   std::nullopt to remove the `href` attribute, after which `xlink:href` applies if present.
   */
  void setHref(const std::optional<RcStringOrRef>& value);
};

}  // namespace donner::svg
