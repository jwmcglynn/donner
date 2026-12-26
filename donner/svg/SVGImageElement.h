#pragma once
/// @file

#include "donner/base/Length.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/core/PreserveAspectRatio.h"

namespace donner::svg {

/**
 * @page xml_image &lt;image&gt;
 *
 * Embeds an image into the SVG document.
 *
 * - DOM object: SVGImageElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/embedded.html#ImageElement
 *
 * The `<image>` element embeds an external raster image (PNG, JPEG, or GIF) or another SVG file
 * into the current document at a specified rectangle. You point it at a source file via the
 * `href` attribute - this can be a normal URL, a relative path, or an inline `data:` URL
 * containing base64-encoded pixel data - and set `x`, `y`, `width`, and `height` to place it
 * on the canvas. When the image's intrinsic aspect ratio differs from the target rectangle,
 * `preserveAspectRatio` controls how the image is scaled or letterboxed to fit.
 *
 * Multi-frame GIF images render frame 0 at document time zero and advance with
 * \ref SVGDocument::setTime(), honoring frame delays (with delays of 10 ms or less clamped to
 * 100 ms), disposal methods, and Netscape loop counts. Documents parsed in
 * \ref ProcessingMode::SecureStatic (including SVG sub-documents loaded through `<image>`) always
 * render frame 0.
 *
 * Use `<image>` when you need to combine bitmap artwork (photos, pre-rendered icons, texture
 * maps) with vector SVG content in a single document.
 *
 * If `width` or `height` are omitted, the sizes will be inferred using the image's intrinsic size,
 * using the CSS default sizing algorithm, https://www.w3.org/TR/css-images-3/#default-sizing.
 *
 * To reference an external image, provide its name or URL. Note that Donner must have a valid
 * ResourceLoader provided to \ref parser::SVGParser::ParseSVG, such as \ref
 * SandboxedFileResourceLoader.
 * ```xml
 * <image href="image.png" x="10" y="10" width="100" height="100" />
 * ```
 *
 * A fragment that names a \ref xml_view element of an SVG file shows that view of the file, which
 * suits a sprite sheet. Any other fragment shows the whole file.
 * ```xml
 * <image href="sprites.svg#left" width="100" height="100" />
 * ```
 *
 * To reference an embedded image using a data URL. The data ends at the first `#`, which starts a
 * fragment as above, so a `#` in percent-encoded data must be written as `%23`:
 * ```xml
 * <image href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAABAAAAAQBAMAAADt3eJSAAAAFVBMVEUAAAAisUztHCSo5h3/8gD/fgBNbfOxiPXkAAAAAXRSTlMAQObYZgAAAD9JREFUCNdjwASMDIxABGIICEIZQAFBARADDOEMZMCkxMrAwmAMZCmwBrgwM4AZLCzMbAlABlCKmSEBrgYPAACkeQLx8K5PDQAAAABJRU5ErkJggg==" />
 * ```
 *
 * \htmlonly
 * <svg viewBox="-2 -2 18 18" width="300" height="300" xmlns="http://www.w3.org/2000/svg">
 *   <image style="image-rendering: pixelated" href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAABAAAAAQBAMAAADt3eJSAAAAFVBMVEUAAAAisUztHCSo5h3/8gD/fgBNbfOxiPXkAAAAAXRSTlMAQObYZgAAAD9JREFUCNdjwASMDIxABGIICEIZQAFBARADDOEMZMCkxMrAwmAMZCmwBrgwM4AZLCzMbAlABlCKmSEBrgYPAACkeQLx8K5PDQAAAABJRU5ErkJggg==" />
 * </svg>
 * \endhtmlonly
 *
 * @note The `image-rendering: pixelated` style first scales to the closest positive integer
 * multiple with nearest-neighbor sampling, then smooths to the final size. Donner also accepts
 * `auto`, `smooth`, `high-quality`, `crisp-edges`, and the legacy SVG aliases `optimizeSpeed` and
 * `optimizeQuality`.
 *
 * | Attribute | Default | Description  |
 * | --------: | :-----: | :----------- |
 * | `href`    | (none) | URL or base64 data URL of the image. |
 * | `preserveAspectRatio` | `xMidYMid meet` | How to scale the image to fit the rectangle defined by `width` and `height` if the image's intrinsic size is different. |
 * | `x`       | `0` | X coordinate of the image. |
 * | `y`       | `0` | Y coordinate of the image. |
 * | `width`   | `auto` | Width of the image. If omitted, this value will be inferred from the `height` attribute (if provided), or it will fall back to the image's intrinsic size. |
 * | `height`  | `auto` | Height of the image. If omitted, this value will be inferred from the `width` attribute (if provided), or it will fall back to the image's intrinsic size. |
 */

/**
 * DOM object for a \ref xml_image element.
 *
 * Use the `href`, `x`, `y`, `width`, and `height` attributes to define the image.
 */
class SVGImageElement : public SVGGraphicsElement {
  friend class details::ElementFactory;

private:
  /// Create an SVGImageElement wrapper from an entity.
  explicit SVGImageElement(EntityHandle handle) : SVGGraphicsElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGImageElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::Image;
  /// XML tag name, \ref xml_image.
  static constexpr std::string_view Tag{"image"};

  static_assert(SVGGraphicsElement::IsBaseOf(Type));

  /**
   * Create a new \ref xml_image element.
   *
   * @param document Containing document.
   */
  static SVGImageElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGImageElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Set the href attribute.
   *
   * @param value URL or base64 data string of the image.
   */
  void setHref(RcStringOrRef value);

  /**
   * Get the authored value of the `href` attribute, which an animation does not change. Returns an
   * empty string if the attribute is missing.
   */
  RcString href() const;

  /**
   * Set the `preserveAspectRatio` attribute, which defines how to scale the image to fit the
   * rectangle defined by `width` and `height` if the image's intrinsic size doesn't match.
   *
   * @param preserveAspectRatio The preserveAspectRatio value to set.
   */
  void setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio);

  /**
   * The value of the `preserveAspectRatio` attribute, which defines how to scale the image to fit
   * the rectangle defined by `width` and `height` if the image's intrinsic size doesn't match.
   */
  PreserveAspectRatio preserveAspectRatio() const;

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
   * Set the width, or \c std::nullopt to use the image's intrinsic width.
   *
   * @param value Width value.
   */
  void setWidth(std::optional<Lengthd> value);

  /**
   * Get the width.
   */
  std::optional<Lengthd> width() const;

  /**
   * Set the height, or \c std::nullopt to use the image's intrinsic height.
   *
   * @param value Height value.
   */
  void setHeight(std::optional<Lengthd> value);

  /**
   * Get the height.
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
   * Get the computed layout rectangle of the image in element coordinates, or \c std::nullopt if
   * `display: none` or empty.
   */
  std::optional<Box2d> computedBounds() const;

  /**
   * Get the bounding box of the image in world (document) coordinates, or \c std::nullopt if
   * `display: none` or empty.
   */
  std::optional<Box2d> worldBounds() const;
};

}  // namespace donner::svg
