#pragma once
/// @file

#include "donner/base/Length.h"
#include "donner/base/RcString.h"
#include "donner/svg/SVGGraphicsElement.h"

namespace donner::svg {

/**
 * @page xml_use &lt;use&gt;
 *
 * `<use>` instantiates another element at a specified position, cloning its rendered output.
 * It's the SVG equivalent of "put another copy of that shape over here" - commonly used for
 * reusable icon libraries, tilesets, symbol sheets, and anywhere you'd otherwise copy-paste
 * the same shape multiple times. Define your artwork once (typically inside `<defs>` or a
 * `<symbol>`), then stamp it out wherever you need it with `<use href="#id" x="..." y="..." />`.
 *
 * The cloned content inherits styles from the `<use>` element itself, so a single symbol can
 * be re-coloured per instance by setting `fill`, `stroke`, etc. on each `<use>`. The clones
 * remain linked to the referenced source and automatically reflect later DOM mutations to the
 * original.
 *
 * - DOM object: SVGUseElement
 * - SVG spec: https://www.w3.org/TR/SVG2/struct.html#UseElement
 *
 * ## Example 1: basic reuse
 *
 * Define a circle once, then stamp a second instance at `x="100"` with a different fill:
 *
 * \htmlonly
 * <svg width="200" height="100" viewBox="0 0 200 100" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <circle id="xml_use_basic_a" cx="50" cy="50" r="40" stroke="blue" fill="none"/>
 *   <use href="#xml_use_basic_a" x="100" fill="blue"/>
 * </svg>
 * \endhtmlonly
 *
 * ```xml
 * <svg width="200" height="100">
 *   <circle id="a" cx="50" cy="50" r="40" stroke="blue" />
 *   <use href="#a" x="100" fill="blue" />
 * </svg>
 * ```
 *
 * ## Example 2: icon library via symbol
 *
 * A `<symbol>` is a template that isn't rendered on its own - it's only visible through a
 * `<use>` reference. Symbols can declare their own `viewBox`, which makes them resolution
 * independent: the `<use>` element's `width` and `height` decide how big the instance is, and
 * the symbol's `viewBox` is mapped into that box:
 *
 * \htmlonly
 * <svg width="260" height="100" viewBox="0 0 260 100" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <symbol id="xml_use_sym_star" viewBox="0 0 100 100">
 *       <polygon points="50,5 61,39 97,39 68,60 79,95 50,74 21,95 32,60 3,39 39,39" fill="gold" stroke="orange" stroke-width="3"/>
 *     </symbol>
 *   </defs>
 *   <use href="#xml_use_sym_star" x="10" y="20" width="60" height="60"/>
 *   <use href="#xml_use_sym_star" x="90" y="20" width="60" height="60"/>
 *   <use href="#xml_use_sym_star" x="170" y="20" width="60" height="60"/>
 * </svg>
 * \endhtmlonly
 *
 * ```xml
 * <defs>
 *   <symbol id="star" viewBox="0 0 100 100">
 *     <polygon points="50,5 61,39 97,39 68,60 79,95 50,74 21,95 32,60 3,39 39,39"
 *              fill="gold" stroke="orange" stroke-width="3" />
 *   </symbol>
 * </defs>
 * <use href="#star" x="10"  y="20" width="60" height="60" />
 * <use href="#star" x="90"  y="20" width="60" height="60" />
 * <use href="#star" x="170" y="20" width="60" height="60" />
 * ```
 *
 * ## How referenced viewports are fitted
 *
 * When `<use>` references a `<symbol>` or nested `<svg>` element that has its own `viewBox`,
 * the referenced element's `preserveAspectRatio` attribute decides how that content is fitted
 * into the `<use>` element's `width`/`height` box. It answers the question: *"when the
 * symbol's intrinsic aspect ratio doesn't match the destination rectangle, should we stretch,
 * letterbox, or crop?"*
 *
 * Donner parses `preserveAspectRatio` on the referenced `<symbol>` or `<svg>`, not on the
 * `<use>` element itself. Put the fitting mode on the element being reused.
 *
 * The attribute is a pair: `<align> <meetOrSlice>`.
 *
 * - **`<align>`** picks which corner or edge of the source content is aligned to which corner
 *   or edge of the destination when there's extra space. Valid values: `none`, `xMinYMin`,
 *   `xMidYMin`, `xMaxYMin`, `xMinYMid`, `xMidYMid` (the default), `xMaxYMid`, `xMinYMax`,
 *   `xMidYMax`, `xMaxYMax`. The `x*` part controls horizontal alignment (`Min` = left,
 *   `Mid` = center, `Max` = right); the `Y*` part controls vertical alignment (`Min` = top,
 *   `Mid` = middle, `Max` = bottom).
 * - **`<meetOrSlice>`** picks the fitting mode:
 *   - **`meet`** (the default) - scale the content uniformly so it fits *entirely* inside the
 *     destination. If aspect ratios differ, there's empty space on one axis. Think "fit".
 *   - **`slice`** - scale the content uniformly so it *entirely covers* the destination.
 *     If aspect ratios differ, the content is cropped on one axis. Think "fill".
 * - **`none`** as the alignment value disables aspect-ratio preservation entirely: the content
 *   is stretched non-uniformly to exactly fill the destination rectangle. `<meetOrSlice>` is
 *   ignored when alignment is `none`.
 *
 * The default is `xMidYMid meet`.
 *
 * ## Example 3: referenced preserveAspectRatio comparison
 *
 * All three instances reference square symbols (`viewBox="0 0 100 100"`) and are sized into
 * a **wider** 120×60 rectangle (dashed outline). Only the referenced symbol's
 * `preserveAspectRatio` differs:
 *
 * \htmlonly
 * <svg width="420" height="130" viewBox="0 0 420 130" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <symbol id="xml_use_par_meet" viewBox="0 0 100 100"
 *             preserveAspectRatio="xMidYMid meet">
 *       <rect x="5" y="5" width="90" height="90" fill="#cfe8ff" stroke="#3b82c4" stroke-width="4"/>
 *       <circle cx="50" cy="50" r="30" fill="#3b82c4"/>
 *     </symbol>
 *     <symbol id="xml_use_par_slice" viewBox="0 0 100 100"
 *             preserveAspectRatio="xMidYMid slice">
 *       <rect x="5" y="5" width="90" height="90" fill="#cfe8ff" stroke="#3b82c4" stroke-width="4"/>
 *       <circle cx="50" cy="50" r="30" fill="#3b82c4"/>
 *     </symbol>
 *     <symbol id="xml_use_par_none" viewBox="0 0 100 100" preserveAspectRatio="none">
 *       <rect x="5" y="5" width="90" height="90" fill="#cfe8ff" stroke="#3b82c4" stroke-width="4"/>
 *       <circle cx="50" cy="50" r="30" fill="#3b82c4"/>
 *     </symbol>
 *   </defs>
 *   <g transform="translate(15,15)">
 *     <rect width="120" height="60" fill="none" stroke="#888" stroke-dasharray="3,3"/>
 *     <use href="#xml_use_par_meet" width="120" height="60"/>
 *     <text x="60" y="85" text-anchor="middle" fill="#444">meet (fit)</text>
 *   </g>
 *   <g transform="translate(150,15)">
 *     <rect width="120" height="60" fill="none" stroke="#888" stroke-dasharray="3,3"/>
 *     <clipPath id="xml_use_par_clip"><rect width="120" height="60"/></clipPath>
 *     <g clip-path="url(#xml_use_par_clip)">
 *       <use href="#xml_use_par_slice" width="120" height="60"/>
 *     </g>
 *     <text x="60" y="85" text-anchor="middle" fill="#444">slice (fill, cropped)</text>
 *   </g>
 *   <g transform="translate(285,15)">
 *     <rect width="120" height="60" fill="none" stroke="#888" stroke-dasharray="3,3"/>
 *     <use href="#xml_use_par_none" width="120" height="60"/>
 *     <text x="60" y="85" text-anchor="middle" fill="#444">none (stretched)</text>
 *   </g>
 * </svg>
 * \endhtmlonly
 *
 * ```xml
 * <symbol id="fit" viewBox="0 0 100 100" preserveAspectRatio="xMidYMid meet"> ... </symbol>
 * <symbol id="fill" viewBox="0 0 100 100" preserveAspectRatio="xMidYMid slice"> ... </symbol>
 * <symbol id="stretch" viewBox="0 0 100 100" preserveAspectRatio="none"> ... </symbol>
 *
 * <use href="#fit" width="120" height="60" />
 * <use href="#fill" width="120" height="60" />
 * <use href="#stretch" width="120" height="60" />
 * ```
 *
 * Note: the referenced element's `preserveAspectRatio` only has an effect when that element has
 * an intrinsic coordinate system (a `viewBox`). Referencing a bare `<circle>` or `<path>` does
 * not create a fitted viewport.
 *
 * ## Attributes
 *
 * | Attribute             | Default         | Description |
 * | --------------------: | :-------------: | :---------- |
 * | `href`                | (none)          | URI (typically `#id`) of the element to reuse. |
 * | `x`                   | `0`             | X coordinate where the referenced element is placed. |
 * | `y`                   | `0`             | Y coordinate where the referenced element is placed. |
 * | `width`               | `auto`          | Width of the instance. Only meaningful when the referenced element has a `viewBox` (e.g. `<symbol>` or `<svg>`). |
 * | `height`              | `auto`          | Height of the instance. Only meaningful when the referenced element has a `viewBox`. |
 */

/**
 * DOM object for a \ref xml_use element.
 *
 * ```xml
 * <svg width="200" height="100">
 *   <circle id="a" cx="50" cy="50" r="40" stroke="blue" />
 *   <use href="#a" x="100" fill="blue" />
 * </svg>
 * ```
 * \htmlonly
 * <svg width="200" height="100">
 *   <circle id="a" cx="50" cy="50" r="40" stroke="blue" />
 *   <use href="#a" x="100" fill="blue" />
 * </svg>
 * \endhtmlonly
 *
 * | Attribute | Default | Description  |
 * | --------: | :-----: | :----------- |
 * | `x`       | `0`     | X coordinate where the referenced element is placed. |
 * | `y`       | `0`     | Y coordinate where the referenced element is placed. |
 * | `width`   | `auto`  | Width of the instance viewport for referenced `<symbol>` or `<svg>` content. |
 * | `height`  | `auto`  | Height of the instance viewport for referenced `<symbol>` or `<svg>` content. |
 * | `href`    | (none)  | URI to the element to reuse. |
 */
class SVGUseElement : public SVGGraphicsElement {
  friend class details::ElementFactory;

protected:
  /// Create an SVGUseElement object.
  explicit SVGUseElement(EntityHandle handle) : SVGGraphicsElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGUseElement CreateOn(EntityHandle handle);

public:
  /// A same-document definition and its placement at this instance.
  struct InstanceReference {
    SVGElement source;
    Transform2d instanceFromSource;
  };

  /// Resolve the editable local definition after preparing the render tree.
  std::optional<InstanceReference> instanceReference() const;

  /// Document-space bounds of the instantiated content, including its stroke.
  std::optional<Box2d> worldBounds() const;

  /// Bounds of other rendered instances that reuse this definition.
  std::vector<Box2d> sharedInstanceWorldBounds() const;
  /// Source-to-instance transforms of other rendered uses of this definition.
  std::vector<Transform2d> sharedInstanceTransforms() const;

  /// Whether the rectangle overlaps any visible instantiated leaf in document space.
  bool intersectsWorldRect(const Box2d& rect) const;

  /// Element type.
  static constexpr ElementType Type = ElementType::Use;
  /// XML tag name, \ref xml_use.
  static constexpr std::string_view Tag{"use"};

  static_assert(SVGGraphicsElement::IsBaseOf(Type));

  /**
   * Create a new \ref xml_use element.
   *
   * @param document Containing document.
   */
  static SVGUseElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGUseElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Set the URI to the element to reuse.
   *
   * Sets the `href` attribute, which takes precedence over a `xlink:href` attribute.
   *
   * @param value URI to the element to reuse, such as `#elementId`. An empty value is stored as an
   *   empty `href`, which still takes precedence over `xlink:href`, so the element renders
   *   nothing.
   */
  void setHref(const RcString& value);

  /**
   * Set the X coordinate to position the referenced element.
   *
   * @param value X coordinate to position the referenced element.
   */
  void setX(Lengthd value);

  /**
   * Set the Y coordinate to position the referenced element.
   *
   * @param value Y coordinate to position the referenced element.
   */
  void setY(Lengthd value);

  /**
   * Set the width to scale the referenced element.
   *
   * @param value Width to scale the referenced element.
   */
  void setWidth(std::optional<Lengthd> value);

  /**
   * Set the height to scale the referenced element.
   *
   * @param value Height to scale the referenced element.
   */
  void setHeight(std::optional<Lengthd> value);

  /**
   * Get the URI to the element to reuse, the authored value of the `href` attribute, which an
   * animation does not change. Returns an empty string if the attribute is missing.
   */
  RcString href() const;

  /**
   * Get the X coordinate to position the referenced element.
   */
  Lengthd x() const;

  /**
   * Get the Y coordinate to position the referenced element.
   */
  Lengthd y() const;

  /**
   * Get the width to scale the referenced element.
   */
  std::optional<Lengthd> width() const;

  /**
   * Get the height to scale the referenced element.
   */
  std::optional<Lengthd> height() const;

  /**
   * Get the computed X coordinate: the current CSS cascade applied, with animation as of the last
   * render.
   *
   * @return Coordinate value.
   */
  Lengthd computedX() const;

  /**
   * Get the computed Y coordinate: the current CSS cascade applied, with animation as of the last
   * render.
   *
   * @return Coordinate value.
   */
  Lengthd computedY() const;

  /**
   * Get the computed width: the current CSS cascade applied, with animation as of the last
   * render.
   *
   * @return Width value, or \c std::nullopt if the computed value is `auto`.
   */
  std::optional<Lengthd> computedWidth() const;

  /**
   * Get the computed height: the current CSS cascade applied, with animation as of the last
   * render.
   *
   * @return Height value, or \c std::nullopt if the computed value is `auto`.
   */
  std::optional<Lengthd> computedHeight() const;
};

}  // namespace donner::svg
