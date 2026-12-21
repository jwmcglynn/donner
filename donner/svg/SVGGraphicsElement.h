#pragma once
/// @file

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>

#include "donner/base/Path.h"
#include "donner/base/Transform.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg {

/**
 * Base class for elements which render or impact the rendering tree, such as \ref xml_path and \ref
 * xml_g.
 *
 * This cannot be instantiated directly.
 *
 * Holds a transformation which defaults to identity.
 */
class SVGGraphicsElement : public SVGElement {
  friend class parser::SVGParserImpl;

protected:
  /// Inheriting constructor to be called by derived classes. \ref SVGGraphicsElement cannot be
  /// instantiated directly.
  explicit SVGGraphicsElement(EntityHandle handle);

public:
  /// Returns true if the given element type can be cast to \ref SVGGraphicsElement.
  static constexpr bool IsBaseOf(ElementType type) {
    constexpr std::array kGraphicsTypes = {
        ElementType::A,       ElementType::Circle,        ElementType::Defs,
        ElementType::Ellipse, ElementType::ForeignObject, ElementType::G,
        ElementType::Image,   ElementType::Line,          ElementType::Path,
        ElementType::Polygon, ElementType::Polyline,      ElementType::Rect,
        ElementType::SVG,     ElementType::Switch,        ElementType::Symbol,
        ElementType::Text,    ElementType::TextPath,      ElementType::TSpan,
        ElementType::Unknown, ElementType::Use,
    };
    return std::ranges::find(kGraphicsTypes, type) != kGraphicsTypes.end();
  }

  /// Get the 2d transformation for this element, which maps element coordinates into the parent's
  /// coordinate space (parent-from-element). The `transform-origin` offset is not included.
  Transform2d transform() const;

  /// Set the 2d transformation for this element (parent-from-element), overriding any authored
  /// `transform`. The `transform-origin` offset still applies on top of it.
  void setTransform(const Transform2d& transform);

  /**
   * Get the transform that maps this element's coordinates into document coordinates: the user
   * space established by the outermost \ref xml_svg element's `viewBox`. It includes the
   * element's own `transform` (and, for a nested \ref xml_svg or a \ref xml_use, its own
   * position and `viewBox` mapping) and the same for every ancestor below the outermost \ref
   * xml_svg, but not the outermost element's `viewBox` fit or its `transform`; compose with \ref
   * SVGDocument::canvasFromDocumentTransform for canvas coordinates, or use \ref getScreenCTM.
   *
   * Despite the name, this is the document-from-element transform; invert it to map document
   * points into element space. For an element inside a `<pattern>`, `<mask>`, `<clipPath>` or
   * `<marker>`, the result is relative to that resource element instead of the document (and
   * includes the `<clipPath>` or `<marker>` element's own `transform`). Inside a `<symbol>` it
   * includes the symbol's `viewBox` fitted to a default size, which has no meaning because the
   * content renders only through a `<use>`; \ref getCTM ends at the symbol instead.
   */
  Transform2d elementFromWorld() const;

  /**
   * Get the current transformation matrix (CTM): the transform from this element's coordinate
   * system to the coordinate system of its nearest viewport-establishing ancestor, matching the
   * SVG DOM `getCTM()` method.
   *
   * The result includes this element's `transform` (and, for a nested \ref xml_svg, its own
   * position and `viewBox` mapping), the transforms of the ancestors in between,
   * and the nearest viewport element's own position, `viewBox`/`preserveAspectRatio` mapping and
   * `transform`, so it maps into the user space that viewport element is placed in. When the
   * nearest viewport is the outermost \ref xml_svg (or this is the outermost \ref xml_svg), the
   * result maps into canvas coordinates and equals \ref getScreenCTM. That includes the outermost
   * element's `transform`, as the SVG 2 text for `getCTM()` specifies.
   *
   * Viewport-establishing ancestors are \ref xml_svg and \ref xml_symbol. A `<symbol>` in the
   * document tree has no viewport size of its own, so it ends the walk without contributing a
   * transform.
   *
   * For a \ref xml_use, the `x` and `y` attributes are not part of the matrix. SVG 2 is ambiguous
   * about whether they apply to the `<use>` element itself or to its content; like Chromium, Donner
   * places them inside the `<use>` element's bounding box and leaves them out of its matrix, so the
   * matrix maps that box to where the instance renders. Elements in the document tree under a
   * `<use>`, which do not render, still include its `x` and `y`.
   *
   * Elements that are not rendered, such as those inside `<defs>` or under `display="none"`,
   * still return the matrix implied by their position in the document tree.
   *
   * @return The viewport-from-element transform, or \c std::nullopt if this element is not
   * connected to the document tree.
   */
  [[nodiscard]] std::optional<Transform2d> getCTM() const;

  /**
   * Get the transform from this element's coordinate system to canvas coordinates, matching the
   * SVG DOM `getScreenCTM()` method. Donner renders a standalone document, so "screen" is the
   * pixel grid of the rendered canvas (see \ref SVGDocument::setCanvasSize). The result includes
   * every ancestor transform and viewport mapping, and the outermost \ref xml_svg element's
   * `viewBox` fit and `transform`; it equals \ref elementFromWorld composed with \ref
   * SVGDocument::canvasFromDocumentTransform for rendered elements, except that for a \ref xml_use
   * it leaves out the `x` and `y` attributes, as \ref getCTM does.
   *
   * @return The canvas-from-element transform, or \c std::nullopt if this element is not
   * connected to the document tree.
   */
  [[nodiscard]] std::optional<Transform2d> getScreenCTM() const;

  /// Return this element's computed `stroke-width` resolved to user units (including font-relative,
  /// percentage, viewport, physical, and `calc()` lengths), before any `non-scaling-stroke`
  /// adjustment.
  [[nodiscard]] double computedStrokeWidth() const;

  /// Resolve the local transform needed for an absolute document pose while preserving any
  /// element viewport/content mapping. The resolved transform includes the origin adjustment,
  /// so apply it with a zero transform origin. The element is left untouched.
  /// @param documentFromElement Desired absolute mapping of the element's content coordinates.
  /// @return Local transform, or nullopt when a required coordinate mapping is singular.
  [[nodiscard]] std::optional<Transform2d> localTransformForDocumentPose(
      const Transform2d& documentFromElement) const;

  /// Return this element's single effective clip outline in document coordinates. The transform
  /// includes the referencing element's own transform, as required for userSpaceOnUse and
  /// objectBoundingBox clips; callers can distinguish an inherited clip by querying the ancestor
  /// that owns it. An absent, invalid, nested, or multi-shape boolean clip returns nullopt rather
  /// than a misleading source outline. If provided, `hasClipPath` distinguishes absence from an
  /// unsupported effective clip; callers combining ancestor clips must fail closed in the latter
  /// case. Explicit limits bound source and returned path storage. This reads the prepared render
  /// tree, and returns nullopt when this element has no visible rendering instance.
  ///
  /// @param maxVerbs Maximum number of path verbs accepted in the source clip path.
  /// @param maxPoints Maximum number of points accepted in the source clip path.
  /// @param maxBytes Maximum retained bytes for the source clip path and the returned outline.
  /// @param hasClipPath Optional output, set to true when the element has an effective clip path.
  std::optional<Path> resolvedSimpleClipPathOutline(std::size_t maxVerbs, std::size_t maxPoints,
                                                    std::size_t maxBytes,
                                                    bool* hasClipPath = nullptr) const;
};

}  // namespace donner::svg
