#pragma once
/// @file

#include <span>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/shape/BoundsGeometry.h"
#include "donner/svg/components/shape/CircleComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/EllipseComponent.h"
#include "donner/svg/components/shape/LineComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/PolyComponent.h"
#include "donner/svg/components/shape/RectComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"

namespace donner::svg::components {

/// Resolve a computed stroke width with the viewport and font metrics used by shape rendering.
double ResolveComputedStrokeWidth(EntityHandle handle);

/// Shared work limit for resolving basic-shape reference geometry during one render preparation.
struct CircleClipGeometryBudget {
  /// Maximum aggregate path/entity work accepted during one preparation.
  static constexpr std::size_t kMaximumWork = Path::kMaximumGeometryQueryWork;

  /// Reserve bounded geometry work. Once rejected, every later reservation also fails.
  /// @param work Work units required by the next operation.
  /// @return True when the reservation was accepted.
  bool reserve(std::size_t work) {
    if (rejected || work > remainingWork) {
      rejected = true;
      return false;
    }
    remainingWork -= work;
    return true;
  }

  /// Reject this preparation and every later reservation.
  void reject() {
    rejected = true;
    remainingWork = 0;
  }

  std::size_t remainingWork = kMaximumWork;  ///< Work still available to this preparation.
  bool rejected = false;                     ///< Whether this budget has rejected any reservation.
};

/**
 * Creates computed path for shapes such as \ref xml_circle, \ref xml_line, and \ref xml_path.
 *
 * @ingroup ecs_systems
 * @see https://www.w3.org/TR/SVG2/shapes.html
 */
class ShapeSystem {
public:
  /// Select path/cache ownership without changing the instance's transform or resource owner.
  /// @param instance Style/tree entity. @return Instance geometry or its light-tree fallback.
  static EntityHandle geometryHandle(EntityHandle instance);

  /// Register the \ref TransformReferenceBoxProvider callback on \p registry if not already set,
  /// enabling `LayoutSystem` to resolve `transform-box: fill-box` and `stroke-box`.
  /// @param registry Document storage.
  static void ensureTransformReferenceBoxProvider(Registry& registry);

  /// Return the local object bounding box (`includeStroke == false`) or stroke bounding box
  /// (`includeStroke == true`) in \p handle's own coordinate space without evaluating \p handle's
  /// own `transform`, or `std::nullopt` when nothing contributes.
  /// @param handle Element whose transform reference box is required.
  /// @param includeStroke Whether to include stroke outlines in the returned box.
  std::optional<Box2d> getLocalTransformReferenceBox(EntityHandle handle, bool includeStroke);

  /// Prepare newly created shadow instances without resampling the rest of the document.
  /// @param registry Document storage. @param entities Admitted shadow entity span.
  /// @param warningSink Diagnostic sink.
  void instantiateShadowComputedPaths(Registry& registry, std::span<const Entity> entities,
                                      ParseWarningSink& warningSink);

  /**
   * Convert the given shape to a path, evaluating CSS styling information and presentation
   * attributes. Returns the \ref ComputedPathComponent if the path was successfully created, or
   * nullptr if the path could not be created.
   *
   * Paths may not be created if the shape is invalid, such as a circle with a negative radius.
   *
   * Suported components:
   * - \ref CircleComponent
   * - \ref EllipseComponent
   * - \ref LineComponent
   * - \ref PathComponent
   * - \ref PolyComponent
   * - \ref RectComponent
   *
   * @param handle Entity handle to create the computed path for
   * @param component Shape component attached to \p handle
   * @param fontMetrics Font metrics, used to scale lengths
   * @param warningSink Containing any warnings found
   */
  template <typename T>
  ComputedPathComponent* createComputedPath(EntityHandle handle, const T& component,
                                            const FontMetrics& fontMetrics,
                                            ParseWarningSink& warningSink) {
    const ComputedStyleComponent& style = StyleSystem().computeStyle(handle, warningSink);
    return createComputedShapeWithStyle(handle, component, style, fontMetrics, warningSink);
  }

  /**
   * Convert the given shape to a path, if the provided entity contains a shape. Returns the \ref
   * ComputedPathComponent if the path was successfully created, or nullptr if the path could not be
   * created.
   *
   * Paths may not be created if the shape is invalid, such as a circle with a negative radius.
   *
   * @param handle Entity handle to create the computed path for
   * @param fontMetrics Font metrics, used to scale lengths
   * @param warningSink Containing any warnings found
   */
  ComputedPathComponent* createComputedPathIfShape(EntityHandle handle,
                                                   const FontMetrics& fontMetrics,
                                                   ParseWarningSink& warningSink);

  /**
   * Resolve the coordinates that the path of a \ref xml_line is built from: \p line with any
   * animated coordinate sampled for this element, using the element's font metrics as
   * \ref instantiateAllComputedPaths does. The query admits the same bounded sampling work as
   * preparation without charging the preparation's allowance, so if preparation ran out of that
   * allowance and drew the base coordinates, this still returns the sampled ones.
   *
   * @param handle Entity handle of the line
   * @param line Line component attached to \p handle
   * @param warningSink Containing any warnings found
   */
  LineComponent computeEffectiveLine(EntityHandle handle, const LineComponent& line,
                                     ParseWarningSink& warningSink);

  /**
   * Create \ref ComputedPathComponent for all entities in the registry that have a shape component.
   *
   * This assumes that \ref StyleSystem::computeAllStyles has already been called.
   *
   * @param registry Registry used to find all shape components
   * @param warningSink Containing any warnings found
   */
  void instantiateAllComputedPaths(Registry& registry, ParseWarningSink& warningSink);

  /// Prepare pending styles, layout and dependent shape paths for a synchronous DOM query.
  static void preparePendingGeometryForPublicQuery(Registry& registry);

  /// Recompute the prepared authored and instance paths whose styles changed in a retained edit.
  /// @param registry Document registry with freshly computed styles.
  /// @param entities Entities selected by the retained update plan.
  /// @param warningSink Destination for geometry diagnostics.
  /// @return False when the prepared paths cannot be committed without the full shape pass.
  [[nodiscard]] bool recomputeStyledPaths(Registry& registry, std::span<const Entity> entities,
                                          ParseWarningSink& warningSink);

  /**
   * Get the bounds for the given entity in the entity's local space, if it has a shape component.
   *
   * @param handle Entity handle to get the bounds for
   * @param budget Optional work budget. No value is returned once it rejects.
   */
  std::optional<Box2d> getShapeBounds(EntityHandle handle,
                                      CircleClipGeometryBudget* budget = nullptr);

  /**
   * Collect the geometry \ref getShapeBounds bounds, placed in a measurement space, so that its
   * bounds in any later target space follow from \ref BoundGeometryPieces without visiting the
   * entity again.
   *
   * @param handle Entity handle to collect the geometry of
   * @param spaceFromEntity Transform from the entity's local space to the measurement space
   * @param collector Receives the geometry. A path whose copy does not fit its allowance is
   *   collected as its bounding box
   * @return False, leaving the collected pieces unchanged, when the geometry cannot be bounded
   */
  bool collectShapeGeometry(EntityHandle handle, const Transform2d& spaceFromEntity,
                            const BoundsGeometryCollector& collector);

  /// Return the SVG stroke-shape bounds, including descendant object and stroke geometry.
  /// @param handle Element whose local reference box is required.
  std::optional<Box2d> getStrokeBounds(EntityHandle handle);

  /// Resolve the styled stroke outline of a prepared path in world space.
  /// @param handle Element whose style applies.
  /// @param path Path to stroke, in the element's space.
  /// @param worldFromPath Transform from the space of \p path to world space.
  /// @param includeUnpainted Whether to return the area that a stroke would cover when `stroke` is
  ///   `none`, instead of an empty path.
  /// @param usedCoarserOutline Optional output of \ref Path::strokeToFill, for counting its work.
  /// @param outlineRefused Optional output set to true when the outline is empty because a budget
  ///   or numeric limit refused it, rather than legitimately having no stroke area.
  Path strokeOutlineInWorld(EntityHandle handle, const Path& path, const Transform2d& worldFromPath,
                            bool includeUnpainted = false, bool* usedCoarserOutline = nullptr,
                            bool* outlineRefused = nullptr);

  /// Resolve a circle clipping shape in element-local coordinates; invalid geometry is empty.
  /// @param handle Styled element supplying reference geometry and length metrics.
  /// @param circle Parsed circle and reference-box selection.
  /// @param budget Shared admission budget for the render preparation.
  Path circleClipPath(EntityHandle handle, const CircleClipPath& circle,
                      CircleClipGeometryBudget& budget);

  /// Resolve an ellipse clipping shape in element-local coordinates.
  /// @param handle Styled element supplying reference geometry and length metrics.
  /// @param ellipse Parsed ellipse and reference-box selection.
  /// @param budget Shared admission budget for the render preparation.
  Path ellipseClipPath(EntityHandle handle, const EllipseClipPath& ellipse,
                       CircleClipGeometryBudget& budget);

  /// Resolve a polygon clipping shape in element-local coordinates.
  /// @param handle Styled element supplying reference geometry and length metrics.
  /// @param polygon Parsed vertices and reference-box selection.
  /// @param budget Shared admission budget for render preparation.
  Path polygonClipPath(EntityHandle handle, const PolygonClipPath& polygon,
                       CircleClipGeometryBudget& budget);

  /// Resolve a non-rounded inset clipping shape in element-local coordinates.
  /// @param handle Styled element supplying reference geometry and length metrics.
  /// @param inset Parsed offsets and reference-box selection.
  /// @param budget Shared admission budget for render preparation.
  Path insetClipPath(EntityHandle handle, const InsetClipPath& inset,
                     CircleClipGeometryBudget& budget);

  /// Resolve an SVG path clipping shape in element-local coordinates.
  /// @param handle Styled element supplying reference geometry.
  /// @param path Parsed path and reference-box selection.
  /// @param budget Shared admission budget for render preparation.
  Path pathClipPath(EntityHandle handle, const PathClipPath& path,
                    CircleClipGeometryBudget& budget);

  /// Resolve a geometry-box-only clipping path in element-local coordinates.
  /// @param handle Styled element supplying reference geometry.
  /// @param geometryBox Selected reference box.
  /// @param budget Shared admission budget for render preparation.
  Path geometryBoxClipPath(EntityHandle handle, const GeometryBoxClipPath& geometryBox,
                           CircleClipGeometryBudget& budget);

  /**
   * Get the bounds for the given entity in world space, if it has a shape component.
   *
   * @param handle Entity handle to get the bounds for
   * @param includeStroke Whether to include the styled stroke outline.
   */
  std::optional<Box2d> getShapeWorldBounds(EntityHandle handle, bool includeStroke = false);

  /**
   * Returns true if the shape's path fill intersects the given point.
   *
   * @param handle Entity handle containing the shape
   * @param point Point to intersect
   * @param fillRule Fill rule to use for the intersection test
   */
  bool pathFillIntersects(EntityHandle handle, const Vector2d& point, FillRule fillRule);

  /**
   * Returns true if the given point is within half of \p strokeWidth of the shape's path. Caps and
   * joins are approximated as round.
   *
   * @param handle Entity handle containing the shape
   * @param point Point to intersect
   * @param strokeWidth Full stroke width to use for the intersection test
   */
  bool pathStrokeIntersects(EntityHandle handle, const Vector2d& point, double strokeWidth);

private:
  /// Prepare one shadow's contextual geometry at most once in the current shape pass.
  /// @param handle Shadow entity. @param warningSink Diagnostic sink.
  void instantiateShadowComputedPath(EntityHandle handle, ParseWarningSink& warningSink);

  using AllShapes = entt::type_list<CircleComponent, EllipseComponent, LineComponent, PathComponent,
                                    PolyComponent, RectComponent>;

  /**
   * Get the tight bounds for the given entity in a specific coordinate space, if it has a shape
   * component.
   *
   * @param handle Entity handle to get the bounds for
   * @param targetFromWorld Transform from world coordinates to the target coordinate system
   */
  std::optional<Box2d> getTransformedShapeBounds(EntityHandle handle,
                                                 const Transform2d& targetFromWorld,
                                                 bool includeStroke = false,
                                                 CircleClipGeometryBudget* budget = nullptr);

  /// Resolve the selected circle reference box in the element's local coordinate space.
  /// @param handle Styled element supplying reference geometry.
  /// @param box Reference-box selection.
  /// @param budget Shared geometry work budget.
  std::optional<Box2d> getCircleReferenceBox(EntityHandle handle, CircleClipPath::Box box,
                                             CircleClipGeometryBudget& budget);

  ComputedPathComponent* createComputedShapeWithStyle(EntityHandle handle,
                                                      const CircleComponent& circle,
                                                      const ComputedStyleComponent& style,
                                                      const FontMetrics& fontMetrics,
                                                      ParseWarningSink& warningSink);

  ComputedPathComponent* createComputedShapeWithStyle(EntityHandle handle,
                                                      const EllipseComponent& ellipse,
                                                      const ComputedStyleComponent& style,
                                                      const FontMetrics& fontMetrics,
                                                      ParseWarningSink& warningSink);

  ComputedPathComponent* createComputedShapeWithStyle(EntityHandle handle,
                                                      const LineComponent& line,
                                                      const ComputedStyleComponent& style,
                                                      const FontMetrics& fontMetrics,
                                                      ParseWarningSink& warningSink);

  ComputedPathComponent* createComputedShapeWithStyle(EntityHandle handle,
                                                      const PathComponent& path,
                                                      const ComputedStyleComponent& style,
                                                      const FontMetrics& fontMetrics,
                                                      ParseWarningSink& warningSink);

  ComputedPathComponent* createComputedShapeWithStyle(EntityHandle handle,
                                                      const PolyComponent& poly,
                                                      const ComputedStyleComponent& style,
                                                      const FontMetrics& fontMetrics,
                                                      ParseWarningSink& warningSink);

  ComputedPathComponent* createComputedShapeWithStyle(EntityHandle handle,
                                                      const RectComponent& rect,
                                                      const ComputedStyleComponent& style,
                                                      const FontMetrics& fontMetrics,
                                                      ParseWarningSink& warningSink);
};

/**
 * Parse presentation attributes for a \ref xml_path element (the "d" attribute).
 */
ParseResult<bool> ParsePathPresentationAttribute(EntityHandle handle, std::string_view name,
                                                 const parser::PropertyParseFnParams& params);

}  // namespace donner::svg::components
