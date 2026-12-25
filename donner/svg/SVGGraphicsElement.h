#pragma once
/// @file

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/base/Path.h"
#include "donner/base/RcString.h"
#include "donner/base/Transform.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/core/TransformFunction.h"

namespace donner::svg {

/**
 * Selects which parts of an element \ref SVGGraphicsElement::getBBox includes, matching the SVG 2
 * `SVGBoundingBoxOptions` dictionary. Each option applies to the element and its descendants.
 */
struct SVGBoundingBoxOptions {
  bool fill = true;      ///< Include the geometry of shapes and the glyph cells of text.
  bool stroke = false;   ///< Include the stroke shape, ignoring any dash pattern.
  bool markers = false;  ///< Include the content of the markers rendered on shapes.
  bool clipped = false;  ///< Intersect with clipping paths and with `overflow` clips.
};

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
   * Get the authored `transform` attribute as a list of functions, so `rotate(30 10 10)` keeps
   * its angle and center. Unlike \ref transform, this does not include a CSS `transform`
   * declaration, which overrides the attribute without changing it.
   *
   * @return The functions in authored order. The list is empty if the attribute is absent, empty,
   *   or not a valid transform list, which includes the CSS-only values `none` and `var()`.
   *   The computed matrix can differ from an empty list: it keeps its value when an attribute edit
   *   is not valid.
   *   A matrix set through \ref setTransform is returned as one `matrix()` function until a
   *   new list is set, even if the attribute is written in between.
   */
  std::vector<TransformFunction> transformList() const;

  /**
   * Set the `transform` attribute from a list of functions. An empty list sets an empty
   * attribute, which is the identity. A CSS `transform` declaration still overrides it.
   *
   * Like the other typed setters, this does not edit \ref SVGDocument::source.
   *
   * @param functions Functions in authored order, so the last one applies to the content first.
   * @return False, leaving the element unchanged, if an argument or the combined matrix is not
   *   finite.
   */
  bool setTransformList(const std::vector<TransformFunction>& functions);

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
   * element's `transform`, \ref SVGSVGElement::currentScale and \ref
   * SVGSVGElement::currentTranslate, as the SVG 2 text for `getCTM()` specifies.
   *
   * Viewport-establishing ancestors are \ref xml_svg and \ref xml_symbol. A `<symbol>` in the
   * document tree has no viewport size of its own, so it ends the walk without contributing a
   * transform.
   *
   * For a \ref xml_use, the `x` and `y` attributes are not part of the matrix. SVG 2 is ambiguous
   * about whether they apply to the `<use>` element itself or to its content; like Chromium, Donner
   * places them inside the `<use>` element's bounding box (\ref getBBox) and leaves them out of its
   * matrix, so the matrix maps that box to where the instance renders. Elements in the document
   * tree under a `<use>`, which do not render, still include its `x` and `y`.
   *
   * Elements that are not rendered, such as those inside `<defs>` or under `display="none"`,
   * still return the matrix implied by their position in the document tree. If any
   * transform in the chain, or their product, overflows to a non-finite matrix, the result is zero
   * scale.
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
   * `viewBox` fit, `transform`, \ref SVGSVGElement::currentScale and \ref
   * SVGSVGElement::currentTranslate; it equals \ref elementFromWorld composed with \ref
   * SVGDocument::canvasFromDocumentTransform for rendered elements, except that for a \ref xml_use
   * it leaves out the `x` and `y` attributes, and that a chain that overflows is zero scale, as for
   * \ref getCTM.
   *
   * @return The canvas-from-element transform, or \c std::nullopt if this element is not
   * connected to the document tree.
   */
  [[nodiscard]] std::optional<Transform2d> getScreenCTM() const;

  /**
   * Compute the bounding box of this element in its own user coordinate system, following the
   * bounding box algorithm of SVG 2 section 8.10 (coords.html#BoundingBoxes).
   *
   * The element's own `transform` is outside the box and its descendants' transforms are inside
   * it. A nested or outermost \ref xml_svg reports its content in `viewBox` units, and a \ref
   * xml_use includes its `x` and `y`. Descendants that are not rendered (inside \ref xml_defs,
   * `display: none`, failing conditional processing, or not selected by a \ref xml_switch) do not
   * contribute, but the element itself is measured as if it were rendered, including when it is
   * not in the document tree.
   *
   * With \ref SVGBoundingBoxOptions::clipped, a clipping path narrows the box to the bounding box
   * of the clip region (including a `clip-path` set on the \ref xml_clipPath element itself), and
   * a marker whose `overflow` is neither `visible` nor `auto` narrows its content to its viewport;
   * for a clip region that is not a rectangle aligned with the box, the result can be larger than
   * the tightest box around the clipped geometry.
   *
   * Text is measured from the union of its glyph cells in the text element's coordinates, mapped
   * into the box's coordinates, so under a rotation or skew between the two the box can be larger
   * than one formed from each cell separately. A text content element whose own `display` is
   * `none` currently reports a box with zero position and size, because its glyphs are not laid
   * out; this limitation may be lifted.
   *
   * With \ref SVGBoundingBoxOptions::stroke, a `vector-effect: non-scaling-stroke` stroke is sized
   * in the queried element's coordinate system, not in the host coordinate system, so scales
   * between the two do not shrink or grow its width.
   *
   * Reference chains are bounded: markers, clipping paths and `use` targets nest at most 64 deep,
   * and content measured inside nested references (such as markers in marker content) is limited
   * to 16384 elements, past which the query reports a box with zero position and size.
   *
   * @param options Which parts of the element to include.
   * @return The box, or a box with zero position and size when nothing contributes, such as an
   *   empty group or a shape whose geometry is invalid.
   */
  Box2d getBBox(const SVGBoundingBoxOptions& options = {}) const;

  /**
   * Get the extensions that this element requires, the `requiredExtensions` attribute split at
   * whitespace, matching the SVG DOM `SVGTests` interface.
   *
   * The element is not rendered unless every extension is supported, see \ref
   * SVGDocument::setSupportedExtensions. An attribute with no entries is not the same as a missing
   * one: the element is then not rendered.
   *
   * A value that alone exceeds the document's limit for parsed values, \ref
   * parser::SVGParser::Options::maximumParsedPayloadSize, is not split, because the list would take
   * many times the memory of the text. By default that is about 1 MiB of text. The parser ignores
   * such an attribute for rendering too. \ref getAttribute still returns the text.
   *
   * @return The extension names, or \c std::nullopt if the attribute is not set. `OperationError`
   *   if the value exceeds the document's limit, never a shortened list.
   */
  [[nodiscard]] Expected<std::optional<std::vector<RcString>>, DomError> requiredExtensions() const;

  /**
   * Set the extensions that this element requires. This writes the `requiredExtensions` attribute,
   * and does not edit the document's source text.
   *
   * @param value Extension names, joined with spaces, so one that contains whitespace reads back as
   *   several. Pass \c std::nullopt to remove the attribute.
   * @return `OperationError` if the joined value exceeds the document's limit, see \ref
   *   requiredExtensions. The attribute is then unchanged.
   */
  Expected<void, DomError> setRequiredExtensions(const std::optional<std::vector<RcString>>& value);

  /**
   * Get the languages that this element is meant for, the `systemLanguage` attribute split at
   * commas, matching the SVG DOM `SVGTests` interface. Whitespace around an entry and empty
   * entries are left out.
   *
   * The element is not rendered unless one of the languages matches a user language, see \ref
   * SVGDocument::setUserLanguages. An attribute with no entries is not the same as a missing one:
   * the element is then not rendered.
   *
   * The document's limit for parsed values applies as for \ref requiredExtensions.
   *
   * @return The BCP 47 language tags, or \c std::nullopt if the attribute is not set.
   *   `OperationError` if the value exceeds the document's limit, never a shortened list.
   */
  [[nodiscard]] Expected<std::optional<std::vector<RcString>>, DomError> systemLanguage() const;

  /**
   * Set the languages that this element is meant for. This writes the `systemLanguage` attribute,
   * and does not edit the document's source text.
   *
   * @param value BCP 47 language tags, joined with commas, so one that contains a comma reads back
   *   as several. Pass \c std::nullopt to remove the attribute.
   * @return `OperationError` if the joined value exceeds the document's limit, see \ref
   *   requiredExtensions. The attribute is then unchanged.
   */
  Expected<void, DomError> setSystemLanguage(const std::optional<std::vector<RcString>>& value);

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
