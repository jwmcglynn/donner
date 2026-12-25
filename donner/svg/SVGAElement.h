#pragma once
/// @file

#include <optional>

#include "donner/base/RcString.h"
#include "donner/base/RcStringOrRef.h"
#include "donner/svg/SVGTextPositioningElement.h"

namespace donner::svg {

/**
 * @page xml_a &lt;a&gt;
 *
 * The `<a>` element creates a hyperlink around its child content. It is a transparent grouping
 * container: it draws nothing of its own and does not establish a new coordinate system, but its
 * children render in-place exactly as if the `<a>` were not there.
 *
 * - DOM object: SVGAElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/linking.html#AElement
 *
 * Unlike \ref xml_g, `<a>` is allowed both inside and outside of text content. When it appears
 * inside a \ref xml_text (or \ref xml_tspan) flow it behaves like a \ref xml_tspan - a text-content
 * group whose text children participate in the surrounding text layout, and which supports the
 * per-glyph positioning attributes `x`, `y`, `dx`, `dy`, and `rotate`. When it appears outside of
 * text it behaves like a \ref xml_g, grouping arbitrary graphics elements.
 *
 * The link target is given by `href` (or the legacy `xlink:href`). An embedding application can
 * call \ref DonnerController::hitTestLink to map a pointer position to the enclosing link, then
 * decide whether and how to navigate; Donner returns the authored target and never navigates on
 * its own. Hit testing operates at text-element granularity, so an `<a>` wrapping a whole
 * `<text>` is detected, while an inline `<a>` nested inside `<text>` is not returned as a separate
 * inline link.
 *
 * ## Attributes
 *
 * | Attribute      | Default | Description |
 * | -------------: | :-----: | :---------- |
 * | `href`         | (none)  | Link target retained on the DOM element. `xlink:href` is accepted as an alias. |
 * | `target`       | (none)  | Name of the browsing context that an embedding application should open the link in, such as `_blank`. |
 * | `x`            | (none)  | Absolute X position(s) in text layout; if omitted, the surrounding text position continues. |
 * | `y`            | (none)  | Absolute Y position(s) in text layout; if omitted, the surrounding text position continues. |
 * | `dx`           | (none)  | Relative X shift(s) for linked text glyphs. |
 * | `dy`           | (none)  | Relative Y shift(s) for linked text glyphs. |
 * | `rotate`       | (none)  | Rotation values for linked text glyphs, in degrees. |
 * | `textLength`   | (none)  | Author-specified total advance length for linked text. |
 * | `lengthAdjust` | `spacing` | `spacing` or `spacingAndGlyphs` adjustment mode. |
 *
 * ```svg
 * <text x="20" y="40">
 *   <a href="https://www.w3.org/TR/SVG2/">SVG 2</a>
 * </text>
 * ```
 */

/**
 * DOM object for a \ref xml_a element.
 *
 * `<a>` is a transparent grouping element that wraps its children in a hyperlink. It acts as a
 * text-content group (like \ref xml_tspan) when nested inside text, and as a general grouping
 * container (like \ref xml_g) otherwise.
 *
 * \see https://www.w3.org/TR/SVG2/linking.html#AElement
 */
class SVGAElement : public SVGTextPositioningElement {
  friend class details::ElementFactory;

private:
  /// Create an SVGAElement wrapper from an entity.
  explicit SVGAElement(EntityHandle handle) : SVGTextPositioningElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGAElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::A;
  /// XML tag name, \ref xml_a.
  static constexpr std::string_view Tag{"a"};

  static_assert(SVGTextPositioningElement::IsBaseOf(Type));
  static_assert(SVGTextContentElement::IsBaseOf(Type));
  static_assert(SVGGraphicsElement::IsBaseOf(Type));

  /**
   * Create a new \ref xml_a element.
   *
   * @param document Containing document.
   */
  static SVGAElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGAElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Set the hyperlink target (`href` / `xlink:href`).
   *
   * @param value Link target, or \c std::nullopt to clear it.
   */
  void setHref(const std::optional<RcString>& value);

  /**
   * Get the hyperlink target (`href` / `xlink:href`).
   *
   * @return Link target, or \c std::nullopt if not set.
   */
  std::optional<RcString> href() const;

  /**
   * Set where the link should open, the `target` attribute. This does not edit the document's
   * source text.
   *
   * @param value `_self`, `_parent`, `_top`, `_blank` or the name of a browsing context, or \c
   *   std::nullopt to remove the attribute.
   */
  void setTarget(const std::optional<RcStringOrRef>& value);

  /**
   * Get where the link should open, the authored value of the `target` attribute. Donner never
   * navigates on its own, so it is up to the embedding application to apply this.
   *
   * @return Target name, or \c std::nullopt if the attribute is missing or empty, which means the
   *   same as `_self`.
   */
  std::optional<RcString> target() const;
};

}  // namespace donner::svg
