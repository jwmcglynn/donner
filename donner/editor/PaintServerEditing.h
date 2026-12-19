#pragma once
/// @file
/// Gradient creation and editing for the editor selection.
///
/// Every operation edits the paint that the selected elements show for one paint property. Before
/// it writes to a gradient, it computes that gradient's users (\ref PaintServerUsageIndex). When
/// any user lies outside the edit target, the gradient inherits from an `href` template, or a
/// stylesheet rule or animated `href` names it, the target first receives its own self-contained
/// copy of the gradient and is repointed to it through its inline `style`, so an edit never
/// changes an object outside the target. Otherwise the gradient is edited in place. An edit that
/// would not change a gradient neither copies nor writes it.
///
/// Each operation queues DOM commands through \ref EditorApp::applyMutation and records one
/// document-source undo entry on the next \ref EditorApp::flushFrame. A gradient whose last user an
/// operation drops is removed in the same undo entry, unless the users query was incomplete.
/// Operations return \ref PaintEditResult::InvalidRequest while earlier edits are still waiting
/// to be applied, because each one reads the applied document.
///
/// An element referenced by a `<use>` instance is edited like any other element; its instances
/// show the edit too, as they show every other change to the element.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/css/Color.h"
#include "donner/editor/PaintServerUsers.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/core/Gradient.h"

namespace donner::editor {

class EditorApp;

/// Outcome of a paint edit request.
enum class PaintEditResult : std::uint8_t {
  Applied,   ///< Commands were queued; the next flush records one undo entry.
  NoChange,  ///< The target already had the requested paint, so nothing was queued.
  /// The target's paint is read-only (see \ref ClassifyTargetPaint for the reason), or the edit
  /// needs a copy of an animated gradient, which a copy cannot reproduce.
  ReadOnly,
  /// No document or selection, edits still pending, no gradient to edit, or an argument out of
  /// range.
  InvalidRequest,
};

/// Output the name of \p result.
std::ostream& operator<<(std::ostream& os, PaintEditResult result);

/**
 * Parse a CSS color as authored in a paint or stop attribute, including `currentColor`.
 *
 * @param value Authored color text.
 * @return The color, or \c std::nullopt when \p value is not a CSS color.
 */
[[nodiscard]] std::optional<css::Color> ParseAuthoredColor(std::string_view value);

/**
 * Whether a local copy can make \p element's paint editable: it shows a gradient that is
 * read-only only because its users are unknown or its template chain leaves the document.
 *
 * @param element One element's classified paint.
 */
[[nodiscard]] bool IsLocallyCopyable(const ElementPaint& element);

/**
 * Classify the paint of the current selection for \p property.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 */
[[nodiscard]] TargetPaint ClassifySelectionPaint(EditorApp& app, PaintProperty property);

/// Geometry of a radial gradient, in the gradient's own units.
struct RadialGradientGeometry {
  Vector2d center;                ///< `cx`, `cy`.
  double radius = 0.5;            ///< `r`.
  std::optional<Vector2d> focal;  ///< `fx`, `fy`; absent places the focal point at the center.
};

/// One stop of a gradient as it renders.
struct GradientStopDescription {
  /// Effective DOM identity for editing. Standalone preview colors have no element.
  std::optional<svg::SVGElement> element;
  /// Popup-local logical identity retained across copy-before-write reconstruction.
  std::uint64_t editIdentity = 0;
  double offset = 0.0;   ///< Offset in [0, 1], never below the previous stop's.
  css::RGBA color;       ///< Computed `stop-color`, including its alpha.
  double opacity = 1.0;  ///< Computed `stop-opacity`.
};

/// A gradient as it renders, resolved through its `href` templates, for display.
struct GradientDescription {
  svg::SVGElement gradient;                                ///< The gradient the paint references.
  bool radial = false;                                     ///< True for `<radialGradient>`.
  svg::GradientUnits units = svg::GradientUnits::Default;  ///< Effective `gradientUnits`.
  svg::GradientSpreadMethod spreadMethod = svg::GradientSpreadMethod::Default;  ///< Effective.
  std::vector<GradientStopDescription> stops;  ///< Effective stops, in order.
  /// Linear `x1`, `y1` and `x2`, `y2` in the gradient's own units, when every coordinate is a plain
  /// number, or a percentage of an `objectBoundingBox`.
  std::optional<std::pair<Vector2d, Vector2d>> linearEndpoints;
  /// Radial geometry in the gradient's own units, under the same condition. The focal point is
  /// present only when the gradient sets `fx` or `fy`.
  std::optional<RadialGradientGeometry> radialGeometry;
};

/// Paint of the selection, with the gradient its first element shows.
struct SelectionPaintDescription {
  TargetPaint paint;  ///< Classification of the whole selection.
  /// The gradient the first selected element shows, including a read-only one that a local copy
  /// can be made of.
  std::optional<GradientDescription> gradient;
  /// Whether every reference in the document is known, so an edit may allocate a new gradient id.
  bool canAllocateIds = true;
};

/**
 * Classify the paint of the current selection for \p property and describe the gradient that its
 * first element shows, with one users query.
 *
 * @param app Editor whose selection is described.
 * @param property Active paint property.
 */
[[nodiscard]] SelectionPaintDescription DescribeSelectionPaint(EditorApp& app,
                                                               PaintProperty property);

/**
 * Set the paint type of every selected element.
 *
 * - \ref PaintKind::None writes `none`.
 * - \ref PaintKind::Solid keeps the color of the first stop of a gradient paint, or uses black for
 *   `none`. A solid paint is left unchanged.
 * - \ref PaintKind::LinearGradient and \ref PaintKind::RadialGradient give each element its own new
 *   gradient with `gradientUnits="userSpaceOnUse"`, spanning the element's local bounds: a linear
 *   gradient runs across its width (its height when it has no width), a radial gradient is centered
 *   with a radius of half the larger side. A gradient paint keeps its stops; otherwise the stops
 *   run from the current color to white, or to black when the color is light.
 *
 * Elements that already show the requested kind are left unchanged.
 *
 * None and Solid are allowed when the only read-only reason is
 * \ref PaintReadOnlyReason::UsersUnknown: they only repoint the selected elements, and no gradient
 * is deleted while users are unknown. A gradient kind needs a new id that an unknown reference may
 * name, so it returns \ref PaintEditResult::ReadOnly whenever users are unknown.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param kind None, Solid, LinearGradient or RadialGradient.
 */
PaintEditResult SetPaintType(EditorApp& app, PaintProperty property, PaintKind kind);

/**
 * Add a stop at \p offset, colored by interpolating its neighbors.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param offset Stop offset, clamped to [0, 1].
 */
PaintEditResult AddGradientStop(EditorApp& app, PaintProperty property, double offset);

/**
 * Move stop \p index to \p offset, reordering the stops so offsets stay ascending.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param index Stop index in document order.
 * @param offset New offset, clamped to [0, 1].
 */
PaintEditResult MoveGradientStop(EditorApp& app, PaintProperty property, std::size_t index,
                                 double offset);

/**
 * Remove stop \p index. A gradient keeps at least two stops.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param index Stop index in document order.
 */
PaintEditResult RemoveGradientStop(EditorApp& app, PaintProperty property, std::size_t index);

/**
 * Set the color of stop \p index. The alpha channel is ignored and the stop's color becomes
 * opaque, replacing any alpha the previous color had; use \ref SetGradientStopOpacity for
 * opacity.
 *
 * The value is written where it wins the cascade: in the stop's `style` attribute when that or a
 * stylesheet rule declares `stop-color` (or, on a copied stop, when any rule declares it),
 * otherwise as the `stop-color` attribute.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param index Stop index in document order.
 * @param color New color.
 */
PaintEditResult SetGradientStopColor(EditorApp& app, PaintProperty property, std::size_t index,
                                     css::RGBA color);

/**
 * Set the opacity of stop \p index, written like \ref SetGradientStopColor.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param index Stop index in document order.
 * @param opacity New opacity, clamped to [0, 1].
 */
PaintEditResult SetGradientStopOpacity(EditorApp& app, PaintProperty property, std::size_t index,
                                       double opacity);

/**
 * Reverse the stops: each offset `t` becomes `1 - t` and the stop order flips.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 */
PaintEditResult ReverseGradient(EditorApp& app, PaintProperty property);

/**
 * Set the endpoints of a linear gradient, in the gradient's own units.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param start New `x1`, `y1`.
 * @param end New `x2`, `y2`.
 */
PaintEditResult SetLinearGradientEndpoints(EditorApp& app, PaintProperty property,
                                           const Vector2d& start, const Vector2d& end);

/**
 * Set the center, radius and focal point of a radial gradient.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param geometry New geometry. A negative radius is clamped to zero.
 */
PaintEditResult SetRadialGradientGeometry(EditorApp& app, PaintProperty property,
                                          const RadialGradientGeometry& geometry);

/**
 * Set the gradient transform. It is written to `gradientTransform`, where the identity removes the
 * attribute, unless CSS may style the transform (a stylesheet rule declares `transform` or
 * `transform-origin`, or the gradient's inline style or `transform-origin` attribute does); then
 * it is written as an inline `transform` with a zero `transform-origin`, which overrides normal
 * rules. Returns \ref PaintEditResult::ReadOnly when an `!important` rule sets the transform or
 * its origin, since no write could take effect.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param userFromGradient New gradient transform.
 */
PaintEditResult SetGradientTransform(EditorApp& app, PaintProperty property,
                                     const Transform2d& userFromGradient);

/**
 * Set `spreadMethod`.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 * @param spreadMethod New spread method.
 */
PaintEditResult SetGradientSpreadMethod(EditorApp& app, PaintProperty property,
                                        svg::GradientSpreadMethod spreadMethod);

/**
 * Give each selected element whose gradient is read-only because its users are unknown, or because
 * a template in its `href` chain is in another document, a self-contained copy of the gradient as
 * this document renders it, and repoint the element to the copy. The copy is then editable.
 *
 * Elements with editable paint are left unchanged. Returns \ref PaintEditResult::ReadOnly when a
 * selected element is read-only for another reason or names a paint server in another document
 * directly, when the gradient is animated, which a copy cannot reproduce, or when the document has
 * rules the users query cannot see, such as an imported stylesheet, since one could already name
 * the copy's new id. Returns \ref PaintEditResult::InvalidRequest when no selected element has
 * such a gradient.
 *
 * The copy's id avoids every id in the document and every id a reference names, so a gradient
 * whose users are unknown only because of a template cycle can still be copied. The original
 * gradient is removed only when the users query is complete and the copy took its last user.
 *
 * @param app Editor whose selection is the edit target.
 * @param property Active paint property.
 */
PaintEditResult MakeLocalGradientCopy(EditorApp& app, PaintProperty property);

/**
 * Keep \p element's gradient attached through an edit that maps its local coordinates by
 * \p newLocalFromOldLocal, by composing that mapping into `gradientTransform`.
 *
 * The edit target is \p element alone, so a gradient shared with any other user is forked first.
 * For `objectBoundingBox` units the new bounding box is taken to be the axis-aligned bounds of the
 * mapped current bounds, which is exact for the translations and scales that geometry edits write.
 * Elements whose paint is not a gradient are left unchanged. The transform is written as by
 * \ref SetGradientTransform, including its read-only case.
 *
 * Only geometry elements (shapes and paths) are supported, since their own geometry defines the
 * bounding box; any other element returns \ref PaintEditResult::InvalidRequest.
 *
 * @param app Editor that owns \p element.
 * @param element Element whose geometry is changing.
 * @param property Paint property whose gradient follows the geometry.
 * @param newLocalFromOldLocal Mapping from the element's current local coordinates to the new ones.
 */
PaintEditResult RemapGradientForElement(EditorApp& app, const svg::SVGElement& element,
                                        PaintProperty property,
                                        const Transform2d& newLocalFromOldLocal);

}  // namespace donner::editor
