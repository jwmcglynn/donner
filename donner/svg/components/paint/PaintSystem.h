#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"

namespace donner::svg::components {

/**
 * Manages Paint Servers for gradients and patterns, handling style and structural inheritance and
 * creating "computed" state and shadow trees for these elements.
 *
 * @ingroup ecs_systems
 * @see https://www.w3.org/TR/SVG2/pservers.html
 */
class PaintSystem {
public:
  /**
   * Create a \ref ComputedStopComponent for the given entity handle and its attached \ref
   * StopComponent, which applies CSS styling information and presentation attributes.
   *
   * @param handle Entity handle to create the computed gradient for
   * @param stop Stop component attached to \p handle
   * @param warningSink Containing any warnings found
   */
  const ComputedStopComponent& createComputedStop(EntityHandle handle, const StopComponent& stop,
                                                  ParseWarningSink& warningSink);

  /**
   * Create \ref ComputedGradientComponent for all entities in the registry that have a \ref
   * GradientComponent.
   *
   * This assumes that \ref createShadowTrees has already been called.
   *
   * Note that this function does not produce any warnings, its signature is used to create a common
   * API pattern.
   *
   * @param registry Registry used to find all \ref GradientComponent
   * @param warningSink Containing any warnings found
   */
  void instantiateAllComputedComponents(Registry& registry, ParseWarningSink& warningSink);

  /**
   * Create shadow trees for all gradient and pattern elements in the registry that have a valid
   * href="" attribute.
   *
   * This must be called before \ref instantiateAllComputedComponents.
   *
   * @param registry Registry used to find all \ref GradientComponent and \ref PatternComponent
   * components to compute shadow trees
   * @param warningSink Containing any warnings found
   */
  void createShadowTrees(Registry& registry, ParseWarningSink& warningSink);

private:
  /**
   * Initialize \ref computedGradient with the given entity handle. This method must be called after
   * construction to complete initialization.
   *
   * This method:
   * - Looks up \ref GradientComponent and other gradient components attached to the entity.
   * - Resolves the href reference and inherits attributes from the referenced gradient element.
   * - Aggregates \ref xml_stop information into the \ref stops field.
   *
   * @param handle Entity handle to initialize
   * @param computedGradient Computed gradient component to initialize
   * @param warningSink Containing any warnings found
   */
  void initializeComputedGradient(EntityHandle handle, ComputedGradientComponent& computedGradient,
                                  ParseWarningSink& warningSink);

  /**
   * Initialize \ref computedPattern with the given entity handle. This method must be called after
   * construction to complete initialization.
   *
   * This method:
   * - Looks up \ref PatternComponent and other pattern components attached to the entity.
   * - Resolves the href reference and inherits attributes from the referenced pattern element.
   *
   * @param handle Entity handle to initialize
   * @param computedPattern Computed pattern component to initialize
   * @param warningSink Containing any warnings found
   */
  void initializeComputedPattern(EntityHandle handle, ComputedPatternComponent& computedPattern,
                                 ParseWarningSink& warningSink);

  /**
   * Follow the href="" attributes of the given entity handle to find all entities in the
   * inheritance chain, returning a list from current -> base (inclusive).
   *
   * If recursion is detected, a warning will be emitted and the inheritance change except for the
   * first recursion is returned as-is.
   *
   * @param handle Entity handle to start the inheritance chain from
   * @param warningSink Containing any warnings found
   */
  std::vector<Entity> getInheritanceChain(EntityHandle handle, ParseWarningSink& warningSink);

  /**
   * Create a \ref ComputedStopComponent for a given entity handle and its attached \ref
   * StopComponent, which applies CSS styling information and presentation attributes.
   *
   * @param handle Entity handle to create the computed stop for
   * @param stop Stop component attached to \ref handle
   * @param style Computed style component for the entity, created from \ref StyleSystem
   * @param warningSink Containing any warnings found
   */
  const ComputedStopComponent& createComputedStopWithStyle(EntityHandle handle,
                                                           const StopComponent& stop,
                                                           const ComputedStyleComponent& style,
                                                           ParseWarningSink& warningSink);

  /**
   * Instantiate shadow trees for valid "href" attributes in gradient elements for all elements in
   * the registry.
   *
   * For gradient inheritance, \ref xml_stop elements may be inherited from a referenced
   * gradient element, assuming that the current element has no structural children.
   *
   * > if the current element does not have any child content other than descriptive elements, than
   * > the child content of the template element is cloned to replace it.
   *
   * When this occurs, this is represented by instantiating a new shadow tree on the current
   * element, by creating a \ref ShadowTreeComponent.
   *
   * For example, given the following gradients:
   * ```xml
   * <linearGradient id="a">
   *   <stop offset="0" stop-color="red" />
   *   <stop offset="100" stop-color="blue" />
   * </linearGradient>
   * <linearGradient id="b" href="#a" />
   * ```
   *
   * Conceptually this represents a tree where all elements of `#a` are cloned under `#b`:
   * ```
   * <!-- From -->
   * <linearGradient id="b" href="#a" />
   *
   * <!-- To -->
   * <linearGradient id="b">
   * + - copy  - paste - - - - - - - - - - - - +
   * | <stop offset="0" stop-color="red" />    |
   * | <stop offset="100" stop-color="blue" /> |
   * + - - - - - - - - - - - - - - - - - - - - +
   * </linearGradient>
   * ```
   *
   * This is represented by adding a `ShadowTreeComponent` to the `#b` element, references the
   * children of `#a`. During \ref instantiateAllComputedComponents, the shadow tree will be
   * traversed to find the \ref xml_stop elements to inherit.
   *
   * @see https://www.w3.org/TR/SVG2/pservers.html#PaintServerTemplates
   *
   * During instantiation, warnings may be emitted if the "href" attribute does not reference a
   * valid gradient element.
   *
   * @param registry Registry used to find all \ref GradientComponent to compute shadow trees
   * @param warningSink Containing any warnings found
   */
  void createGradientShadowTrees(Registry& registry, ParseWarningSink& warningSink);

  /**
   * Instantiate shadow trees for valid "href" attributes in pattern elements for all elements in
   * the registry.
   *
   * For pattern inheritance, graphical elements may be inherited from a referenced pattern element,
   * assuming that the current element has no structural children.
   *
   * > if the current element does not have any child content other than descriptive elements, than
   * > the child content of the template element is cloned to replace it.
   *
   * When this occurs, this is represented by instantiating a new shadow tree on the current
   * element, by creating a \ref ShadowTreeComponent.
   *
   * For example, given the following gradients:
   * ```xml
   * <pattern id="a" patternUnits="userSpaceOnUse" width="20" height="20">
   *   <rect x="0" y="0" width="10" height="10" fill="grey"/>
   *   <rect x="10" y="10" width="10" height="10" fill="green"/>
   * </pattern>
   * <pattern id="b" href="#a" />
   * ```
   *
   * Conceptually this represents a tree where all elements of `#a` are cloned under `#b`:
   * ```
   * <!-- From -->
   * <pattern id="b" href="#a" />
   *
   * <!-- To -->
   * <pattern id="b">
   * + - copy  - paste - - - - - - - - - - - - - - - - - - - - - +
   * | <rect x="0" y="0" width="10" height="10" fill="grey"/>    |
   * | <rect x="10" y="10" width="10" height="10" fill="green"/> |
   * + - - - - - - - - - - - - - - - - - - - - - - - - - - - - - +
   * </linearGradient>
   * ```
   *
   * This is represented by adding a `ShadowTreeComponent` to the `#b` element, references the
   * children of `#a`. During rendering, the shadow tree will be traversed to find the pattern
   * contents.
   *
   * @see https://www.w3.org/TR/SVG2/pservers.html#PaintServerTemplates
   *
   * During instantiation, warnings may be emitted if the "href" attribute does not reference a
   * valid gradient element.
   *
   * @param registry Registry used to find all \ref PatternComponent to compute shadow trees
   * @param warningSink Containing any warnings found
   */
  void createPatternShadowTrees(Registry& registry, ParseWarningSink& warningSink);
};

/**
 * Whether the paint server \p source authors its own transform, through its `gradientTransform` or
 * `patternTransform` attribute or a CSS `transform`. A paint server that does not inherits the
 * transform of its `href` template, and so does one whose transform is an empty list or `none`. The
 * computed style of \p source must be current.
 *
 * @param source Paint server entity.
 */
bool HasAuthoredPaintTransform(EntityHandle source);

}  // namespace donner::svg::components
