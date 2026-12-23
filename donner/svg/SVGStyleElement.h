#pragma once
/// @file

#include <functional>
#include <string_view>

#include "donner/base/RcString.h"
#include "donner/base/RcStringOrRef.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg {

/**
 * @page xml_style &lt;style&gt;
 *
 * Defines a CSS stylesheet for the document. Multiple \ref xml_style elements may be defined in a
 * single document, and the aggregate document style is computed from that using CSS cascading
 * rules.
 *
 * Stylesheet syntax is parsed using CSS Syntax Level 3:
 * https://www.w3.org/TR/css-syntax-3/
 *
 * - DOM object: SVGStyleElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/styling.html#StyleElement
 *
 * The `<style>` element is SVG's native way to embed a CSS stylesheet directly in the document
 * - the counterpart of HTML's `<style>` tag. Rules inside it use supported CSS selectors,
 * including element, class, id, attribute, and structural pseudo-class selectors such as
 * `:nth-child`. They can set supported SVG presentation properties such as `fill`, `stroke`,
 * `stroke-width`, `opacity`, `font-family`, and `transform`. A single document may contain
 * multiple `<style>` elements; Donner combines them using the CSS cascade, so later rules and
 * more specific selectors can override earlier ones.
 *
 * Use `<style>` to share static visual properties across many shapes or keep presentation
 * separate from structure. User-action pseudo-classes such as `:hover` and CSS keyframe
 * animations are not currently supported. For one-off styling, the inline `style="..."`
 * attribute on an individual element is usually simpler.
 *
 * \htmlonly
 * <svg xmlns="http://www.w3.org/2000/svg" viewBox="20 20 750 290">
 *   <style>
 *     .code-box { fill: #f8f9fa; stroke: #dee2e6; stroke-width: 2; }
 *     .code-text { font-family: monospace; font-size: 14px; fill: #212529; }
 *     .rect { fill: crimson; stroke: darkred; stroke-width: 3; }
 *     circle:nth-child(3n+1) { fill: red; }
 *     circle:nth-child(3n+2) { fill: limegreen; }
 *     circle:nth-child(3n+3) { fill: blue; }
 *   </style>
 *
 *   <!-- Code Example Box -->
 *   <rect x="40" y="40" width="430" height="250" class="code-box" rx="4"/>
 *   <text x="60" y="70" class="code-text">&lt;style&gt;</text>
 *   <text x="60" y="90" class="code-text">&#160;&#160;.rect { </text>
 *   <text x="60" y="110" class="code-text">&#160;&#160;&#160;&#160;fill: crimson;</text>
 *   <text x="60" y="130" class="code-text">&#160;&#160;&#160;&#160;stroke: darkred;</text>
 *   <text x="60" y="150" class="code-text">&#160;&#160;}</text>
 *   <text x="60" y="180" class="code-text">&#160;&#160;.circle:nth-child(3n+1) { fill: red; }</text>
 *   <text x="60" y="210" class="code-text">&#160;&#160;.circle:nth-child(3n+2) { fill: limegreen; }</text>
 *   <text x="60" y="240" class="code-text">&#160;&#160;.circle:nth-child(3n+3) { fill: blue; }</text>
 *   <text x="60" y="270" class="code-text">&lt;/style&gt;</text>
 *
 *   <!-- Visual Demo -->
 *   <rect x="490" y="40" width="260" height="250" class="code-box" rx="4"/>
 *   <rect x="560" y="120" width="120" height="40" class="rect"/>
 *   <g>
 *     <circle cx="540" cy="200" r="15" />
 *     <circle cx="580" cy="200" r="15" />
 *     <circle cx="620" cy="200" r="15" />
 *     <circle cx="660" cy="200" r="15" />
 *     <circle cx="700" cy="200" r="15" />
 *   </g>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute | Default    | Description  |
 * | --------: | :--------: | :----------- |
 * | `type`    | `text/css` | Type of the stylesheets contents, currently only `text/css` is supported. |
 * | `media`   | (empty)    | Media query list that must match for the style sheet to apply, evaluated against \ref SVGDocument::setMediaSettings and the canvas size. |
 * | `title`   | (empty)    | [unsupported] Specifies a title for the style sheet, which is used when selecting between alternate style sheets. |
 *
 * Note that `type` is defined to be a media type [[rfc2046](https://www.ietf.org/rfc/rfc2046.txt)].
 *
 * ## Children
 *
 * Either text or CDATA nodes are allowed as child nodes.
 */

/**
 * DOM object for a \ref xml_style element, which contains a CSS stylesheet.
 *
 * \htmlonly
 * <svg xmlns="http://www.w3.org/2000/svg" viewBox="20 20 750 290">
 *   <style>
 *     .code-box { fill: #f8f9fa; stroke: #dee2e6; stroke-width: 2; }
 *     .code-text { font-family: monospace; font-size: 14px; fill: #212529; }
 *     .rect { fill: crimson; stroke: darkred; stroke-width: 3; }
 *     circle:nth-child(3n+1) { fill: red; }
 *     circle:nth-child(3n+2) { fill: limegreen; }
 *     circle:nth-child(3n+3) { fill: blue; }
 *   </style>
 *
 *   <!-- Code Example Box -->
 *   <rect x="40" y="40" width="430" height="250" class="code-box" rx="4"/>
 *   <text x="60" y="70" class="code-text">&lt;style&gt;</text>
 *   <text x="60" y="90" class="code-text">&#160;&#160;.rect { </text>
 *   <text x="60" y="110" class="code-text">&#160;&#160;&#160;&#160;fill: crimson;</text>
 *   <text x="60" y="130" class="code-text">&#160;&#160;&#160;&#160;stroke: darkred;</text>
 *   <text x="60" y="150" class="code-text">&#160;&#160;}</text>
 *   <text x="60" y="180" class="code-text">&#160;&#160;.circle:nth-child(3n+1) { fill: red; }</text>
 *   <text x="60" y="210" class="code-text">&#160;&#160;.circle:nth-child(3n+2) { fill: limegreen; }</text>
 *   <text x="60" y="240" class="code-text">&#160;&#160;.circle:nth-child(3n+3) { fill: blue; }</text>
 *   <text x="60" y="270" class="code-text">&lt;/style&gt;</text>
 *
 *   <!-- Visual Demo -->
 *   <rect x="490" y="40" width="260" height="250" class="code-box" rx="4"/>
 *   <rect x="560" y="120" width="120" height="40" class="rect"/>
 *   <g>
 *     <circle cx="540" cy="200" r="15" />
 *     <circle cx="580" cy="200" r="15" />
 *     <circle cx="620" cy="200" r="15" />
 *     <circle cx="660" cy="200" r="15" />
 *     <circle cx="700" cy="200" r="15" />
 *   </g>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute | Default    | Description  |
 * | --------: | :--------: | :----------- |
 * | `type`    | `text/css` | Type of the stylesheets contents, currently only `text/css` is supported. Use \ref SVGStyleElement::isCssType() to check. |
 * | `media`   | (empty)    | Media query list that must match for the style sheet to apply, evaluated against \ref SVGDocument::setMediaSettings and the canvas size. |
 * | `title`   | (empty)    | [not evaluated] Specifies a title for the style sheet, which is used when selecting between alternate style sheets. Read it with \ref SVGStyleElement::title(). |
 *
 * Note that `type` is defined to be a media type [[rfc2046](https://www.ietf.org/rfc/rfc2046.txt)].
 *
 * ## Setting Style
 *
 * Use \ref SVGStyleElement::setContents and pass a CSS stylesheet string.
 */
class SVGStyleElement : public SVGElement {
  friend class details::ElementFactory;

protected:
  /// Create an SVGStyleElement wrapper from an entity.
  explicit SVGStyleElement(EntityHandle handle) : SVGElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGStyleElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::Style;
  /// XML tag name, \ref xml_style.
  static constexpr std::string_view Tag{"style"};

  /**
   * Create a new \ref xml_style element.
   *
   * @param document Containing document.
   */
  static SVGStyleElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGStyleElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Get the type of the stylesheet, the `type` attribute. An empty string, the default, means
   * `text/css`; use \ref isCssType to test for that.
   */
  RcString stylesheetType() const;

  /**
   * Set the type of the stylesheet, currently only `text/css` is supported.
   *
   * @param type Stylesheet type.
   */
  void setType(const RcStringOrRef& type);

  /**
   * Set the contents of the stylesheet. Ignored if the stylesheet type is not `text/css`
   * (see \ref isCssType).
   *
   * Imported stylesheets are ignored. This setter does not expose parsing diagnostics; use
   * css::parser::StylesheetParser with an enabled warning sink when diagnostics are needed.
   *
   * @param style Stylesheet contents (CSS text).
   */
  void setContents(std::string_view style);

  /**
   * Return the raw CSS text the stylesheet was parsed from. This is the authoritative text
   * representation of the `<style>` element's content, as opposed to the parsed rules, and is
   * retained even though the SVG element tree does not keep the source `Data` child nodes.
   */
  RcString textContent() const;

  /**
   * Replace the text content of the `<style>` element with @p text and reparse the stylesheet, so
   * the parsed rules and \ref textContent stay coherent. Equivalent to \ref setContents.
   *
   * @param text New stylesheet text (CSS).
   */
  void setTextContent(std::string_view text);

  /// Return true if the stylesheet is of type `text/css`.
  bool isCssType() const;

  /**
   * Get the media query list of the stylesheet, the `media` attribute, or an empty string if it is
   * not set. The stylesheet applies only while the list matches, see \ref
   * SVGDocument::setMediaSettings.
   */
  RcString media() const;

  /**
   * Set the media query list of the stylesheet. This writes the `media` attribute, and does not
   * edit the document's source text.
   *
   * @param value Media query list, such as `print`.
   */
  void setMedia(const RcStringOrRef& value);

  /**
   * Get the title of the stylesheet, the `title` attribute, or an empty string if it is not set.
   * Donner does not support alternate stylesheets: the stylesheet applies whatever its title.
   */
  RcString title() const;

  /**
   * Set the title of the stylesheet. This writes the `title` attribute, and does not edit the
   * document's source text.
   *
   * @param value Stylesheet title.
   */
  void setTitle(const RcStringOrRef& value);

  /**
   * Return true if the stylesheet was turned off with \ref setDisabled. Always false if the
   * stylesheet is not of type `text/css` (see \ref isCssType).
   */
  bool disabled() const;

  /**
   * Turn the stylesheet off or on again. A disabled stylesheet takes no part in the cascade: its
   * rules, `@font-face` rules, cascade layers and imports stop applying until it is enabled again.
   *
   * This is runtime state with no content attribute, so it is not saved with the document. It
   * belongs to the current contents: replacing or editing the stylesheet text enables the
   * stylesheet again, as HTML specifies for the `<style>` element. Unlike in HTML, it can be set
   * while the element is outside the tree, and it stays as long as the document keeps the element.
   * Moving a parent of a `<style>` that has text and no `id` replaces the `<style>` with a new
   * element, so its stylesheet is enabled again.
   *
   * Ignored if the stylesheet is not of type `text/css`.
   *
   * @param disabled True to turn the stylesheet off.
   */
  void setDisabled(bool disabled);

  /// An element id that a selector names.
  struct SelectorId {
    std::string_view id;           ///< The id, valid only during the visit.
    bool caseInsensitive = false;  ///< Whether the selector matches every ASCII case variant.
  };

  /**
   * Visit every element id that a selector in this stylesheet or one of its loaded imports names:
   * `#id` selectors in sorted order, then the literals of equality attribute selectors on `id`
   * (`[id="x"]`, or `[id="x" i]`, which is case-insensitive). Read from the parsed selectors, so
   * ids that only appear in comments, strings or declarations are not visited, nor are other
   * attribute operators on `id` (`^=`, `$=`, `*=`, `~=`, `|=`). Visits nothing for a non-CSS
   * stylesheet.
   *
   * @param visit Called with each id; returns false to stop.
   * @return false if @p visit stopped the walk.
   */
  bool visitSelectorIds(const std::function<bool(const SelectorId&)>& visit) const;
};

}  // namespace donner::svg
