#pragma once
/// @file

#include <optional>
#include <string_view>

#include "donner/base/Length.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/renderer/RendererImage.h"

namespace donner::svg {

/**
 * @page xml_foreignObject &lt;foreignObject&gt;
 *
 * Reserves a rectangle in the SVG document for content from another XML vocabulary, such as
 * XHTML.
 *
 * - DOM object: SVGForeignObjectElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/embedded.html#ForeignObjectElement
 *
 * The `x`, `y`, `width` and `height` geometry properties place the rectangle in the current user
 * coordinate system, which includes the element's own `transform`. They may also be set from CSS.
 * A missing, zero or negative `width` or `height` disables rendering of the element.
 *
 * Donner does not lay out or render foreign content: the element's children stay in the document
 * tree and in the source, but are never drawn, including any SVG elements among them, and they
 * never count toward a bounding box. Instead, the host application can bind a frame of pixels to
 * the element with \ref SVGForeignObjectElement::setRenderTarget, which the element draws stretched
 * to fill its rectangle: CPU pixels on any renderer, or on Geode a host GPU texture sampled
 * directly. The rectangle is the element's object bounding box: an ancestor's `filter`, `mask` and
 * `clip-path` with `objectBoundingBox` units include it, and the element's own `filter`, `mask` and
 * `clip-path` size against it. The element is an eligible child of \ref
 * xml_switch, so a fallback can follow it. A non-empty `requiredExtensions` is false unless the
 * host declares every extension it lists with `SVGDocument::setSupportedExtensions`, so the
 * `<text>` fallback draws unless the host declares the XHTML namespace:
 *
 * ```xml
 * <switch>
 *   <foreignObject x="10" y="10" width="200" height="100"
 *                  requiredExtensions="http://www.w3.org/1999/xhtml">
 *     <p xmlns="http://www.w3.org/1999/xhtml">Rich text</p>
 *   </foreignObject>
 *   <text x="10" y="30">Plain text fallback</text>
 * </switch>
 * ```
 *
 * | Attribute | Default | Description  |
 * | --------: | :-----: | :----------- |
 * | `x`       | `0` | X coordinate of the rectangle. |
 * | `y`       | `0` | Y coordinate of the rectangle. |
 * | `width`   | `auto` | Width of the rectangle. `auto` resolves to zero. |
 * | `height`  | `auto` | Height of the rectangle. `auto` resolves to zero. |
 */

/**
 * DOM object for a \ref xml_foreignObject element.
 *
 * Use the `x`, `y`, `width`, and `height` attributes to define the rectangle the element reserves.
 */
class SVGForeignObjectElement : public SVGGraphicsElement {
  friend class details::ElementFactory;

private:
  /// Create an SVGForeignObjectElement wrapper from an entity.
  explicit SVGForeignObjectElement(EntityHandle handle) : SVGGraphicsElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGForeignObjectElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::ForeignObject;
  /// XML tag name, \ref xml_foreignObject.
  static constexpr std::string_view Tag{"foreignObject"};

  static_assert(SVGGraphicsElement::IsBaseOf(Type));

  /**
   * Create a new \ref xml_foreignObject element.
   *
   * @param document Containing document.
   */
  static SVGForeignObjectElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGForeignObjectElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Set the X coordinate.
   *
   * @param value Coordinate value.
   */
  void setX(Lengthd value);

  /**
   * Get the X coordinate.
   */
  Lengthd x() const;

  /**
   * Set the Y coordinate.
   *
   * @param value Coordinate value.
   */
  void setY(Lengthd value);

  /**
   * Get the Y coordinate.
   */
  Lengthd y() const;

  /**
   * Set the width, or \c std::nullopt for `auto`, which resolves to zero.
   *
   * @param value Width value.
   */
  void setWidth(std::optional<Lengthd> value);

  /**
   * Get the width, or \c std::nullopt when it is `auto`.
   */
  std::optional<Lengthd> width() const;

  /**
   * Set the height, or \c std::nullopt for `auto`, which resolves to zero.
   *
   * @param value Height value.
   */
  void setHeight(std::optional<Lengthd> value);

  /**
   * Get the height, or \c std::nullopt when it is `auto`.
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

  /**
   * Bind the frame shown in this element's rectangle, replacing any previous frame. The frame is
   * stretched to fill the rectangle, and is drawn with the element's transform, opacity, filter,
   * clip path and mask. When the computed `overflow` is `hidden` or `scroll`, the drawing is
   * clipped to the rectangle. Each `<use>` of the element draws the same frame. An empty image,
   * one without pixels or with a zero or negative size, clears the binding.
   *
   * Binding is a document write, so it is safe under \ref ThreadingMode::ConcurrentDom, and a draw
   * that is under way keeps the frame it started with. It changes no style, layout or geometry,
   * and does not change the document source: serializing the document, or parsing its source
   * again, yields an element without a frame. The element holds the frame until it is replaced,
   * cleared or the element is destroyed.
   *
   * A renderer that redraws only what changed, such as the compositor, learns of a binding from a
   * mark that the first drawing of the document consumes. Draw the document with one such
   * renderer between bindings: drawing it first through another renderer, for example for a
   * screenshot, leaves the compositor showing the previous frame until something else changes.
   * A binding on an element of a sub-document, such as an SVG document loaded by `<image>`, is
   * not seen by the parent document's compositor.
   *
   * A CPU frame (a \ref RendererBitmap) must have positive dimensions of at most 16384 pixels per
   * side, and a row stride that covers its width and fits its pixel buffer. Its pixels are kept
   * with straight alpha, converted once when bound if needed, and are charged to the decoded-image
   * budget the document's `<image>` elements share. A replacement is charged for both frames at
   * once, until the previous frame is released, so a frame larger than the room left beside the
   * bound frame is refused.
   *
   * A GPU frame wraps a host texture with `geode::WrapHostTexture` (see `GeodeHostTexture.h`). A
   * Geode renderer on the texture's device samples it directly, with no readback and no upload,
   * and Donner hands the texture back through the frame's lease once nothing samples it. Any other
   * renderer, including the TinySkia renderer and a recorded concurrent-DOM draw, paints nothing
   * for a GPU frame and counts it.
   *
   * @param frame Frame to bind.
   * @return False, leaving the previous binding, when the frame is invalid or a CPU frame would
   *   exceed the document's decoded-image budget.
   */
  bool setRenderTarget(RendererImage frame);

  /// Remove the bound frame; the element paints nothing.
  void clearRenderTarget();

  /// Whether a frame is bound.
  bool hasRenderTarget() const;
};

}  // namespace donner::svg
