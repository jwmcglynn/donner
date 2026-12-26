#pragma once
/// @file

#include <map>
#include <memory>
#include <optional>
#include <span>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/Transform.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/shadow/ShadowBranch.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/properties/PropertyParsing.h"

namespace donner::svg::components {

/**
 * Registry context installed on a referenced document while an external `<use>` draws the element
 * it names. That element is the root of the instance: absolute transforms stop at it, as if its
 * parent were the `<use>` element, and the render tree is built from it alone.
 */
struct ExternalUseInstanceContext {
  Entity root;  //!< The referenced element.
  /// The viewport around the referencing `<use>` in its host document. Percentages on `root`, and
  /// on descendants when `root` does not establish its own viewport, refer to this box.
  Box2d hostViewport{};
};

/// The external `<use>` instance context installed on \p registry, or null.
inline const ExternalUseInstanceContext* ExternalUseInstance(const Registry& registry) {
  return registry.ctx().find<ExternalUseInstanceContext>();
}

/// The root an external `<use>` is instantiating from \p registry, or `entt::null`.
inline Entity ExternalUseInstanceRoot(const Registry& registry) {
  const auto* context = ExternalUseInstance(registry);
  return context ? context->root : entt::null;
}

/**
 * Handles layout and bounds calculations for SVG elements. This system is responsible for
 * calculating the the document size, viewBoxes, and the bounds for elements.
 *
 * @ingroup ecs_systems
 * @see https://www.w3.org/TR/SVG2/coords.html
 */
class LayoutSystem {
public:
  /// Controls the behavior of \ref LayoutSystem::calculateCanvasScaledDocumentSize for invalid
  /// sizes.
  enum class InvalidSizeBehavior {
    ZeroSize,       //!< Return a size of 0x0.
    ReturnDefault,  //!< Return the default document size (512x512).
  };

  /// @name Regular properties
  /// @{

  /// Resolve full CSS Values 4 `FontMetrics` for \p entity using the registered
  /// \ref FontMetricsProvider when available, or falling back to computed `font-size` and
  /// `line-height` styles.
  static FontMetrics resolveFontMetrics(Registry& registry, Entity entity, const Box2d& viewBox,
                                        bool needsFontTableMetrics = true);

  /// Resolve a `stroke-width` length to user units using \p styleHandle's viewport/viewBox and
  /// font metrics, matching stroke rendering (`Lengthd::Extent::Mixed`). In a `<use>`,
  /// \p styleHandle is the instance.
  /// Plain user-unit and `px` lengths without math expressions return their numeric value directly.
  static double resolveStrokeWidth(EntityHandle dataHandle, EntityHandle styleHandle,
                                   const Lengthd& strokeWidth);

  /// Resolve the host viewport for font-relative viewport units, including definite automatic
  /// root dimensions when no explicit canvas override exists.
  static std::optional<Vector2d> resolveViewportSizeForFontMetrics(Registry& registry,
                                                                   const Box2d& viewBox);

  /// Refresh styles and retire stale cached layout once for public pre-render queries.
  static void preparePendingLayoutForPublicQuery(Registry& registry);

  /// Discard cached sizes, viewports and transforms, so that they are computed again when needed.
  static void discardComputedLayout(Registry& registry);

  /**
   * Calculate the intrinsic aspect ratio per
   * https://svgwg.org/svg2-draft/coords.html#SizingSVGInCSS, which defines how content is scaled to
   * fit the viewport. This may return std::nullopt if the aspect ratio is not defined.
   *
   * @param entity Current entity.
   */
  std::optional<float> intrinsicAspectRatio(EntityHandle entity, bool allowMutation = true) const;

  /**
   * Calculate the document size of the current entity. This is the size of the document viewBox
   * (the area that the SVG content is rendered into).
   *
   * @param registry ECS registry
   */
  Vector2i calculateDocumentSize(Registry& registry) const;

  /**
   * Get the viewBox affecting the current entity. This may be the viewBox of a viewBox-defining
   * parent element or the document viewBox.
   *
   * @param entity Current entity.
   */
  Box2d getViewBox(EntityHandle entity);

  /**
   * Get the viewBox around the current entity, for lengths that do not refer to a `viewBox` of the
   * entity itself, such as the tile of a `<pattern>`. For a `<pattern>` this is the one around its
   * definition, not around the element that it paints.
   *
   * @param entity Current entity.
   */
  Box2d getViewBoxAround(EntityHandle entity);

  /**
   * Returns true if the given entity overrides the viewBox.
   *
   * @param entity Current entity.
   */
  bool overridesViewBox(EntityHandle entity) const;

  /**
   * Get the document size scaled to fit the canvas.
   *
   * @param registry ECS registry
   * @param behavior Controls the behavior when the document size is invalid, either returning a
   * default size or empty box.
   */
  Vector2i calculateCanvasScaledDocumentSize(Registry& registry, InvalidSizeBehavior behavior,
                                             bool allowMutation = true) const;

  /// Return the prepared document size when the clean render tree owns a current root layout.
  std::optional<Vector2i> cachedCanvasScaledDocumentSize(const Registry& registry) const;

  /// Return whether the effective root dimensions require font-table-derived metrics.
  bool rootSizeUsesFontMetricUnits(Registry& registry) const;

  /**
   * Returns the parentFromEntity transform without modifiers (e.g. not including transform-origin)
   *
   * @param entity Current entity.
   */
  Transform2d getRawEntityFromParentTransform(EntityHandle entity);

  /**
   * Returns the parentFromEntity transform with modifiers.
   *
   * @param entity Current entity.
   */
  Transform2d getEntityFromParentTransform(EntityHandle entity);

  /// As \ref getEntityFromParentTransform, but `std::nullopt` instead of zero scale when the
  /// transform overflowed to a non-finite matrix.
  std::optional<Transform2d> tryGetEntityFromParentTransform(EntityHandle entity);

  /**
   * Get the root `<svg>` element's viewBox-to-viewport transform before applying any `transform`
   * attribute/property on the root `<svg>` itself. While an external `<use>` references the root,
   * the viewport is the one that the `<use>` establishes.
   *
   * @param registry ECS registry
   */
  Transform2d getRootViewBoxTransform(Registry& registry);

  /**
   * Try to compute the canvas-from-document transform, returning `std::nullopt` if the root
   * `<svg>` element's `transform` or its composition with the root `viewBox` transform and the
   * document's zoom and pan overflowed to a non-finite matrix.
   *
   * @param registry ECS registry.
   */
  std::optional<Transform2d> tryGetCanvasFromDocumentTransform(Registry& registry);

  /**
   * Get the transform that maps viewBox-space points to canvas-scaled output
   * space, baking in the root `preserveAspectRatio` fit followed by the root
   * `<svg>` element's own `transform` (SVG 2 section 8.6) and the document's zoom
   * and pan (\ref SVGSVGElement::setCurrentScale). Despite the previous
   * `getDocumentFromCanvasTransform` name, this is a `canvasFromDocument`
   * transform (input = document/viewBox, output = canvas).
   *
   * @param registry ECS registry
   */
  Transform2d getCanvasFromDocumentTransform(Registry& registry);

  /**
   * Get the transform for entityContent-from-entity, which is an additional transform for specific
   * elements that define their own coordinate system, such as nested \ref xml_svg and \ref xml_use
   * elements.
   *
   * This transform is used to convert coordinates from the entity's coordinate system to the
   * coordinate system of its content.
   *
   * For example, a nested SVG element, where for the inner SVG element the content transform is
   * `scale(2) translate(50 50)`:
   * ```xml
   * <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
   *   <svg x="50" y="50" width="100" height="100" viewBox="0 0 50 50">
   *     <rect x="0" y="0" width="50" height="50" fill="red"/>
   *   </svg>
   * </svg>
   * ```
   *
   * @param entity Current entity.
   */
  Transform2d getEntityContentFromEntityTransform(EntityHandle entity);

  /**
   * Get the entityContent-from-parent transform: \ref getEntityContentFromEntityTransform composed
   * with the entity's own transform, or with no transform for elements whose rendering behavior
   * ignores it. Each ancestor contributes this factor to an absolute transform.
   *
   * @param entity Current entity.
   */
  Transform2d getEntityContentFromParentTransform(EntityHandle entity);

  /// As \ref getEntityContentFromParentTransform, but `std::nullopt` instead of zero scale when the
  /// transform overflowed to a non-finite matrix.
  std::optional<Transform2d> tryGetEntityContentFromParentTransform(EntityHandle entity);

  /**
   * Set the parentFromEntity transform for the current entity. This will be transformed with
   * modifiers such as transform-origin before being applied to the entity.
   *
   * @param entity Current entity.
   * @param parentFromEntity New transform.
   */
  void setRawEntityFromParentTransform(EntityHandle entity, const Transform2d& parentFromEntity);

  /**
   * Get the computed absolute transform for the current entity. This is the same as \ref
   * getEntityFromWorldTransform except it returns the component containing additional flags as
   * well.
   *
   * @param entity Current entity.
   */
  const ComputedAbsoluteTransformComponent& getAbsoluteTransformComponent(EntityHandle entity);

  /**
   * Get the entity-from-world transform for the current entity, representing the entity position
   * relative to the world after applying all parent transformations.
   *
   * @param entity Current entity.
   */
  Transform2d getEntityFromWorldTransform(EntityHandle entity);

  /**
   * Get the SVG DOM `getCTM()` matrix for \p entity, walking the document tree rather than the
   * render tree: the product of the entity's own and each ancestor's \ref
   * getEntityContentFromParentTransform, up to and including the nearest viewport-establishing
   * ancestor (see \ref establishesViewport). Reaching the outermost `svg` ends with \ref
   * getCanvasFromDocumentTransform instead. A `symbol` in the document tree has no viewport size
   * of its own, so it ends the walk without contributing a transform.
   *
   * @param entity Element entity in the document tree.
   * @return The viewport-from-entity transform, zero scale if the chain overflows to a non-finite
   * matrix, or std::nullopt if \p entity is not connected to the document root.
   */
  std::optional<Transform2d> getNearestViewportFromEntityTransform(EntityHandle entity);

  /// Whether an element of \p type establishes an SVG viewport for its descendants, as SVG DOM
  /// `viewportElement` and `getCTM()` use it: `svg` and `symbol`. The spec lists only a `symbol`
  /// instanced by `use`; for a `symbol` in the document tree this follows Chrome and counts it too.
  static bool establishesViewport(ElementType type);

  /**
   * Get the SVG DOM `getScreenCTM()` matrix for \p entity: the same document-tree walk as \ref
   * getNearestViewportFromEntityTransform, continued through every viewport to the outermost
   * `svg` and its \ref getCanvasFromDocumentTransform.
   *
   * @param entity Element entity in the document tree.
   * @return The canvas-from-entity transform, zero scale if the chain overflows to a non-finite
   * matrix, or std::nullopt if \p entity is not connected to the document root.
   */
  std::optional<Transform2d> getCanvasFromEntityTransform(EntityHandle entity);

  /**
   * Invalidate cached state for the current entity, such as the computed viewBox and
   * entity-from-world transform. Invalidating the document's current view also invalidates the root
   * `<svg>`, which takes its viewport attributes from it.
   *
   * @param entity Current entity.
   * @param viewportChanged Also invalidate descendant viewport-dependent layout caches.
   */
  void invalidate(EntityHandle entity, bool viewportChanged = false);

  /**
   * Invalidate the document after a change to how it is placed on the canvas other than an edit of
   * the root element, including rasters retained for parts of it.
   *
   * @param registry ECS registry.
   */
  void invalidateCanvasTransform(Registry& registry);

  /**
   * Drop the cached absolute transforms of \p entity and its descendants, which depend on where
   * the entity is placed, while keeping its computed size, viewBox and local transform. Marks
   * nothing dirty.
   *
   * @param entity Root of the subtree.
   */
  void invalidateAbsoluteTransforms(EntityHandle entity);

  /// @}

  /// @name Computed properties
  /// @{

  /**
   * Create all computed components, such as \ref ComputedViewBoxComponent and \ref
   * ComputedSizedElementComponent.
   *
   * @param registry ECS registry.
   * @param warningSink Output vector of parse errors, if any.
   */
  void instantiateAllComputedComponents(Registry& registry, ParseWarningSink& warningSink);

  /**
   * Recompute local transforms for elements whose `transform-box` depends on rendered geometry
   * (`fill-box`, `stroke-box`, `content-box`, `border-box`) after shape and text geometry have
   * been prepared. No-op when no transformed element uses a non-default `transform-box`.
   *
   * @param registry ECS registry.
   * @param warningSink Output vector of parse errors, if any.
   */
  void recomputeBoxDependentTransforms(Registry& registry, ParseWarningSink& warningSink);

  /**
   * Recreate the computed layout of one entity that \ref invalidate dropped while its viewport
   * stayed the same (for example after a transform write), matching what \ref
   * instantiateAllComputedComponents computes for it: its computed size, local transform and
   * viewBox. Descendants keep their computed layout; only their absolute transforms were dropped,
   * and those are recomputed on demand.
   *
   * @param entity Entity whose layout was invalidated. Must have a computed style.
   * @param warningSink Output vector of parse errors, if any.
   */
  void recomputeInvalidatedLayout(EntityHandle entity, ParseWarningSink& warningSink);

  /** Apply the size-property cascade while preserving unresolved lengths.
   * @param sizeProperties Typed properties, including their cascade specificity.
   * @param unparsedProperties CSS declarations to apply.
   * @param warningSink Destination for invalid-property diagnostics.
   * @return Resolved properties with authored length units retained.
   */
  SizedElementProperties resolveSizeProperties(
      const SizedElementProperties& sizeProperties,
      const std::map<RcString, parser::UnparsedProperty>& unparsedProperties,
      ParseWarningSink& warningSink);

  /**
   * Apply the size-property cascade for \p entity while preserving unresolved lengths, ignoring
   * CSS declarations that do not apply to \p entity's element type.
   *
   * @param entity Entity handle receiving the resolved properties.
   * @param sizeProperties Typed properties, including their cascade specificity.
   * @param unparsedProperties CSS declarations to apply.
   * @param warningSink Destination for invalid-property diagnostics.
   * @return Resolved properties with authored length units retained.
   */
  SizedElementProperties resolveSizeProperties(
      EntityHandle entity, const SizedElementProperties& sizeProperties,
      const std::map<RcString, parser::UnparsedProperty>& unparsedProperties,
      ParseWarningSink& warningSink);

  /**
   * Resolve the outermost `svg` element's size properties the way document sizing does. Unlike \ref
   * resolveSizeProperties, this ignores nonzero CSS lengths without a unit (other than those from a
   * presentation attribute that uses `var()`), and applies CSS only to `width` and `height`.
   *
   * @param registry ECS registry.
   * @param allowMutation Whether to compute the root style when it is missing. Without it, a
   *   missing style leaves out stylesheet rules.
   * @return Resolved properties with authored length units retained.
   */
  SizedElementProperties resolveRootSizeProperties(Registry& registry,
                                                   bool allowMutation = true) const;

  /**
   * Evaluates SizedElementProperties and returns the resulting bounds, using precomputed style
   * information.
   *
   * @param entity Entity handle.
   * @param sizeProperties Size properties to evaluate.
   * @param unparsedProperties Unparsed properties to evaluate.
   * @param viewBox ViewBox to use when converting size percentages.
   * @param fontMetrics Font metrics, used to scale lengths.
   * @param warningSink Output vector of parse errors, if any.
   * @return Computed bounds.
   */
  Box2d computeSizeProperties(
      EntityHandle entity, const SizedElementProperties& sizeProperties,
      const std::map<RcString, parser::UnparsedProperty>& unparsedProperties, const Box2d& viewBox,
      FontMetrics fontMetrics, ParseWarningSink& warningSink);

  /**
   * Creates a ComputedShadowSizedElementComponent for shadow trees where a parent element's size
   * properties should override target element's size properties (e.g., use element overriding
   * symbol element's size). For the root of an external instance, also stores the size of the
   * viewBox around \p useEntity in \ref ExternalUseInstanceContext, whether or not the element has
   * a size.
   *
   * @param registry ECS registry.
   * @param shadowEntity The shadow entity to create a computed component for.
   * @param useEntity The source \ref xml_use that may provide size override.
   * @param symbolEntity The target \ref xml_symbol entity whose properties might be overridden.
   * @param branchType The type of branch being created.
   * @param warningSink Output vector of parse errors, if any.
   * @return true if a component was created, false otherwise.
   */
  bool createShadowSizedElementComponent(Registry& registry, Entity shadowEntity,
                                         EntityHandle useEntity, Entity symbolEntity,
                                         ShadowBranchType branchType,
                                         ParseWarningSink& warningSink);

  /**
   * Sizes the instances of the `<use>` elements inside a shadow tree, and the other elements in it
   * that have a size or position. This goes from the outermost to the innermost, because
   * percentages can refer to an instance or `<svg>` further out. The styles must be computed first.
   *
   * @param registry ECS registry.
   * @param shadowEntities Entities of the shadow tree in tree order, starting with its root.
   * @param warningSink Output vector of parse errors, if any.
   */
  void sizeNestedUseInstances(Registry& registry, std::span<const Entity> shadowEntities,
                              ParseWarningSink& warningSink);

  /**
   * Creates a \ref ComputedSizedElementComponent for the linked entity, using precomputed style
   * information.
   *
   * @param handle Entity handle.
   * @param style Precomputed style information for this element
   * @param fontMetrics Font metrics, used to scale lengths
   * @param warningSink Output vector of parse errors, if any.
   * @return reference to the computed component
   */
  const ComputedSizedElementComponent& createComputedSizedElementComponentWithStyle(
      EntityHandle handle, const ComputedStyleComponent& style, FontMetrics fontMetrics,
      ParseWarningSink& warningSink);

  /**
   * Resolves the `transform` that applies to \p lightEntity from its attribute, an animation of it
   * and the CSS cascade. No value is stored if none of them sets one.
   *
   * @param lightEntity Entity in the light tree.
   * @param style Precomputed style information for the element or one of its instances.
   * @param warningSink Output vector of parse errors, if any.
   */
  static Property<CssTransform> resolveCssTransform(EntityHandle lightEntity,
                                                    const ComputedStyleComponent& style,
                                                    ParseWarningSink& warningSink);

  /**
   * Creates a \ref ComputedLocalTransformComponent for the linked entity, using precomputed style
   * information.
   *
   * @param handle Entity handle.
   * @param style Precomputed style information for this element
   * @param fontMetrics Font metrics, used to scale lengths
   * @param warningSink Output vector of parse errors, if any.
   */
  const ComputedLocalTransformComponent& createComputedLocalTransformComponentWithStyle(
      EntityHandle handle, const ComputedStyleComponent& style, const FontMetrics& fontMetrics,
      ParseWarningSink& warningSink);

  /**
   * If this element establishes a clipping context, returns the clip rect in the parent's
   * coordinate system.
   *
   * @param handle Entity handle.
   * @return std::optional<Box2d> Clip rect, or std::nullopt if this element does not establish a
   *   clipping context.
   */
  std::optional<Box2d> clipRect(EntityHandle handle) const;

  /**
   * Computes the elementContent-from-viewBox transform (using dest-from-source notation), from the
   * from the parent's coordinate system (resized to the viewBox of this element) to the element's
   * coordinate system for children (content).
   *
   * @param handle Entity handle.
   * @param computedSizedElement Precomputed sized element information.
   * @return Transform2d Transformation from viewBox (source) to element content (destination).
   */
  Transform2d elementContentFromViewBoxTransform(
      EntityHandle handle, const ComputedSizedElementComponent& computedSizedElement) const;

  /// @}

private:
  std::optional<Transform2d> tryCascadeAbsoluteTransform(EntityHandle entity,
                                                         const Transform2d& worldFromParent);
  void cascadeAbsoluteTransforms(Registry& registry, SmallVector<Entity, 8>& parents,
                                 Transform2d worldFromParent, bool worldIsCanvas, bool valid);

  /**
   * Calculate the size of an element such as \ref xml_svg and \ref xml_use, which defines x, y,
   * width, height, and an optional viewBox.
   *
   * @param entity The entity to calculate the size for.
   * @param properties The size properties of the element.
   * @param inheritedViewBox The viewBox of the parent element.
   * @param fontMetrics Font metrics, used to calculate the size of text elements.
   */
  Box2d calculateSizedElementBounds(EntityHandle entity, const SizedElementProperties& properties,
                                    const Box2d& inheritedViewBox, FontMetrics fontMetrics);

  /**
   * Get the document size scaled to fit the canvas, as a floating-point number without rounding.
   * This is called internally by \ref calculateDocumentSize.
   *
   * @param registry ECS registry
   */
  Vector2d calculateRawDocumentSize(Registry& registry, bool allowMutation = true) const;
};

/**
 * Parse \p params into the property of \p properties called \p name: `x`, `y`, `width` or `height`.
 * Any other name is ignored.
 *
 * @param properties Properties to update. They are not changed if there is an error.
 * @param name Property name.
 * @param params Value and specificity.
 * @return The parse error, if any.
 */
std::optional<ParseDiagnostic> ParseSizedElementProperty(
    SizedElementProperties& properties, std::string_view name,
    const parser::PropertyParseFnParams& params);

/**
 * Parse presentation attributes for sized elements (SVG, Use, Image), such as x, y, width, height.
 */
ParseResult<bool> ParseSizedElementPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params);

}  // namespace donner::svg::components
