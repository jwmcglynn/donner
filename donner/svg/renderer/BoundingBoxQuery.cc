#include "donner/svg/renderer/BoundingBoxQuery.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/base/RcString.h"
#include "donner/base/Transform.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/GeometryPreparationResourceBudget.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowBranch.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/MatchedPropertiesCache.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/core/MarkerOrient.h"
#include "donner/svg/core/MarkerUnits.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/ClipPath.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg::components {

namespace {

using OptionalBox = std::optional<Box2d>;
using donner::components::TreeComponent;

/// Grow \p box to include \p other; an absent box is the empty shape, which adds nothing.
void Unite(OptionalBox& box, const OptionalBox& other) {
  if (other) {
    box = box ? Box2d::Union(*box, *other) : *other;
  }
}

/// The overlap of \p box and \p clip, or nothing when they are disjoint.
OptionalBox Intersect(const OptionalBox& box, const OptionalBox& clip) {
  if (!box || !clip) {
    return std::nullopt;
  }
  const Vector2d topLeft(std::max(box->topLeft.x, clip->topLeft.x),
                         std::max(box->topLeft.y, clip->topLeft.y));
  const Vector2d bottomRight(std::min(box->bottomRight.x, clip->bottomRight.x),
                             std::min(box->bottomRight.y, clip->bottomRight.y));
  if (bottomRight.x < topLeft.x || bottomRight.y < topLeft.y) {
    return std::nullopt;
  }
  return Box2d(topLeft, bottomRight);
}

bool IsFiniteBox(const Box2d& box) {
  return std::isfinite(box.topLeft.x) && std::isfinite(box.topLeft.y) &&
         std::isfinite(box.bottomRight.x) && std::isfinite(box.bottomRight.y);
}

bool IsShapeType(ElementType type) {
  switch (type) {
    case ElementType::Circle:
    case ElementType::Ellipse:
    case ElementType::Line:
    case ElementType::Path:
    case ElementType::Polygon:
    case ElementType::Polyline:
    case ElementType::Rect: return true;
    default: return false;
  }
}

/// Element types a `clipPath` may contain (CSS Masking 1, the `clipPath` element).
bool IsClipPathContentType(ElementType type) {
  return IsShapeType(type) || type == ElementType::Text || type == ElementType::Use;
}

/// The element \p handle instantiates, or \p handle itself outside a shadow tree.
EntityHandle LightElement(EntityHandle handle) {
  if (const auto* shadow = handle.try_get<ShadowEntityComponent>()) {
    return EntityHandle(*handle.registry(), shadow->lightEntity);
  }
  return handle;
}

ElementType TypeOf(EntityHandle data) {
  const auto* type = data.try_get<ElementTypeComponent>();
  return type ? type->type() : ElementType::Unknown;
}

/// Result of resolving a `clip-path` for the box: whether it clips at all, and the clip region's
/// bounding box (absent when the region is empty).
struct ClipRegion {
  bool applies = false;
  OptionalBox bounds;
};

/// Exchanges a registry context object with a held one, and exchanges them back at the end of the
/// scope. Either may be missing.
template <typename T>
class ScopedContextSwap {
public:
  ScopedContextSwap(Registry& registry, std::optional<T>& held) : registry_(registry), held_(held) {
    swap();
  }

  ~ScopedContextSwap() { swap(); }

  ScopedContextSwap(const ScopedContextSwap&) = delete;
  ScopedContextSwap& operator=(const ScopedContextSwap&) = delete;

private:
  void swap() {
    std::optional<T> installed;
    if (T* existing = registry_.ctx().template find<T>()) {
      installed.emplace(std::move(*existing));
      registry_.ctx().template erase<T>();
    }
    if (held_) {
      registry_.ctx().template emplace<T>(std::move(*held_));
      held_.reset();
    }
    if (installed) {
      held_.emplace(std::move(*installed));
    }
  }

  Registry& registry_;
  std::optional<T>& held_;
};

/**
 * The `use` instances one query creates. They are removed when the query ends, and they draw on
 * budgets of their own, so a query is bounded like one frame and does not depend on earlier frames
 * or queries. The document's budgets are replaced only while instances are created or removed:
 * whatever else a query computes stays in the document and is charged to it, such as the outlines
 * of text outside the instances. Text inside an instance is measured without keeping its outlines.
 */
class UseExpansions {
public:
  explicit UseExpansions(Registry& registry) : registry_(registry) {
    const std::shared_ptr<DocumentResourceFamilyBudget> family = RemainingFamilyBudget(registry);
    const auto* style = registry.ctx().find<StyleResourceBudget>();
    styleBudget_.emplace(style ? style->limits() : StyleResourceBudget::Limits(), family);
    const auto* geometry = registry.ctx().find<GeometryPreparationResourceBudget>();
    geometryBudget_.emplace(
        family, geometry ? geometry->limits() : GeometryPreparationResourceBudget::Limits());
    if (const auto* animation = registry.ctx().find<AnimationResourceBudget>()) {
      animationBudget_ = *animation;
      animationBudget_->resetContextualWork();
    }
  }

  ~UseExpansions() {
    withBudgets([this] {
      for (auto& [use, instance] : instances_) {
        ShadowTreeSystem().teardown(registry_, instance);
      }
    });
  }

  UseExpansions(const UseExpansions&) = delete;
  UseExpansions& operator=(const UseExpansions&) = delete;

  /// Creates the instance of \p use by calling \p create with an empty shadow tree, unless this
  /// query already did.
  template <typename Create>
  void instantiate(Entity use, const Create& create) {
    const auto [it, inserted] = instances_.try_emplace(use);
    if (inserted) {
      withBudgets([&] { create(it->second); });
    }
  }

private:
  /// A budget with what the document family has left. A refusal is permanent for the budget it
  /// happens in, so a query must not reserve from the family itself.
  static std::shared_ptr<DocumentResourceFamilyBudget> RemainingFamilyBudget(
      const Registry& registry) {
    const auto* context = registry.ctx().find<DocumentResourceFamilyContext>();
    if (!context || !context->budget) {
      return nullptr;
    }
    using Kind = DocumentResourceFamilyBudget::Kind;
    const DocumentResourceFamilyBudget& family = *context->budget;
    DocumentResourceFamilyBudget::Limits limits = family.limits();
    limits.computedStyleBytes = family.availableBytes(Kind::ComputedStyle);
    limits.geometryBytes = family.availableBytes(Kind::Geometry);
    limits.maximumTotalRetainedBytes -=
        std::min(limits.maximumTotalRetainedBytes, family.totalRetainedBytes());
    return std::make_shared<DocumentResourceFamilyBudget>(limits);
  }

  /// Runs \p callback with this query's budgets in place of the document's. The cache of matched
  /// styles is replaced too, because it would keep styles charged to this query.
  template <typename Callback>
  void withBudgets(const Callback& callback) {
    const ScopedContextSwap shadow(registry_, shadowBudget_);
    const ScopedContextSwap style(registry_, styleBudget_);
    const ScopedContextSwap styleCache(registry_, styleCache_);
    const ScopedContextSwap geometry(registry_, geometryBudget_);
    const ScopedContextSwap animation(registry_, animationBudget_);
    callback();
  }

  Registry& registry_;
  std::optional<ShadowTreeResourceBudget> shadowBudget_{std::in_place};
  std::optional<StyleResourceBudget> styleBudget_;
  std::optional<MatchedPropertiesCache> styleCache_{std::in_place};
  std::optional<GeometryPreparationResourceBudget> geometryBudget_;
  std::optional<AnimationResourceBudget> animationBudget_;
  std::map<Entity, ComputedShadowTreeComponent> instances_;
};

/**
 * One evaluation of the SVG 2 bounding box algorithm. Each element is measured with the transform
 * from its content coordinates (the space its children are placed in) to the target space, built
 * by composing local transforms downward from the queried element. Composing downward instead of
 * dividing out absolute transforms keeps the result exact when an ancestor's transform cannot be
 * inverted, such as an ancestor's or the element's own `transform="scale(0)"`.
 */
class BoundingBoxQuery {
public:
  /// Nesting limit for markers and clip paths, matching the renderer's offscreen reference depth
  /// limit, so deep reference chains fail closed.
  static constexpr std::size_t kMaximumReferenceDepth = 64;
  /// Elements measured inside nested references (a marker or clip path inside another) before the
  /// query gives up. This bounds the fan-out of marker content that itself carries markers, which
  /// grows exponentially with depth, while leaving any number of markers on ordinary shapes
  /// unbounded.
  static constexpr std::size_t kMaximumNestedReferenceWork = 1 << 14;

  explicit BoundingBoxQuery(Registry& registry) : registry_(registry) {
    if (const auto* document = registry.ctx().find<SVGDocumentContext>()) {
      userLanguages_ = document->userLanguages;
      supportedExtensions_ = document->supportedExtensions;
      rootEntity_ = document->rootEntity;
    }
  }

  /// Maps \p element's content coordinates into the coordinate system \ref
  /// SVGGraphicsElement::getBBox reports: the space its children live in, except that a `use`
  /// reports the space its `x` and `y` translate (SVG 2 section 8.10 example table, and Chromium).
  Transform2d boxSpaceFromContent(EntityHandle element) {
    if (TypeOf(LightElement(element)) == ElementType::Use) {
      return layout_.getEntityContentFromEntityTransform(element);
    }
    return Transform2d();
  }

  /// Whether the query ran out of work, in which case its result is incomplete.
  bool exhausted() const { return nestedReferenceWork_ > kMaximumNestedReferenceWork; }

  /**
   * The bounding box algorithm for one element.
   *
   * @param element Element or shadow instance to measure.
   * @param targetFromElement Maps \p element's content coordinates into the target space.
   * @param options Parts to include.
   *
   * The element itself is measured as if it were rendered; callers skip descendants that are
   * not rendered before measuring them.
   */
  OptionalBox measure(EntityHandle element, const Transform2d& targetFromElement,
                      const BoundingBoxOptions& options) {
    if (activeResources_.size() >= 2 && ++nestedReferenceWork_ > kMaximumNestedReferenceWork) {
      return std::nullopt;
    }
    const EntityHandle data = LightElement(element);
    const ElementType type = TypeOf(data);

    OptionalBox box;
    if (std::optional<OptionalBox> text = measureText(element, data, targetFromElement, options)) {
      return clip(element, *text, targetFromElement, options);
    }
    if (type == ElementType::Image || type == ElementType::ForeignObject) {
      // The positioning rectangle; fill, stroke and markers do not affect it.
      if (const OptionalBox position = sizedBounds(element, data)) {
        box = targetFromElement.transformBox(*position);
      }
    } else if (IsShapeType(type)) {
      box = measureShape(element, data, targetFromElement, options);
    } else {
      box = measureContainer(element, data, type, targetFromElement, options);
    }
    return clip(element, box, targetFromElement, options);
  }

private:
  /// Fill, stroke and marker geometry of a basic shape or path.
  OptionalBox measureShape(EntityHandle element, EntityHandle data,
                           const Transform2d& targetFromElement,
                           const BoundingBoxOptions& options) {
    // A shape whose geometry is missing or invalid has no path and contributes nothing.
    const ComputedPathComponent* path = shapePath(element);
    if (!path) {
      return std::nullopt;
    }
    OptionalBox box;
    if (options.fill) {
      box = path->spline.transformedBounds(targetFromElement);
    }
    if (options.stroke) {
      Unite(box, strokeBounds(element, path->spline, targetFromElement));
    }
    if (options.markers) {
      Unite(box, measureMarkers(element, path->spline, targetFromElement, options));
    }
    return box;
  }

  /// The stroke shape of \p path, ignoring the dash pattern; an unpainted stroke adds nothing.
  OptionalBox strokeBounds(EntityHandle styleElement, const Path& path,
                           const Transform2d& targetFromPath) {
    const Path outline = shapes_.strokeOutlineInWorld(styleElement, path, targetFromPath);
    if (outline.empty()) {
      return std::nullopt;
    }
    return outline.transformedBounds(Transform2d());
  }

  /// Whether a container renders its children; one that never does, such as `defs`, still
  /// contributes nothing when queried directly.
  static bool RendersChildren(EntityHandle data) {
    const auto* behavior = data.try_get<RenderingBehaviorComponent>();
    return !behavior || (behavior->behavior != RenderingBehavior::Nonrenderable &&
                         behavior->behavior != RenderingBehavior::NoTraverseChildren);
  }

  /// The union of a container's or `use` instance's rendered children.
  OptionalBox measureContainer(EntityHandle element, EntityHandle data, ElementType type,
                               const Transform2d& targetFromElement,
                               const BoundingBoxOptions& options) {
    OptionalBox box;
    if (type == ElementType::Use && !hasInstance(element)) {
      box = measureUninstancedUse(element, data, targetFromElement);
    }
    if (RendersChildren(data)) {
      Unite(box, measureChildren(element, type, targetFromElement, options));
    }
    const bool establishesViewport = type == ElementType::SVG || type == ElementType::Symbol;
    if (options.clipped && establishesViewport) {
      if (const std::optional<OptionalBox> viewport =
              overflowClip(element, data, targetFromElement)) {
        box = Intersect(box, *viewport);
      }
    }
    return box;
  }

  OptionalBox measureChildren(EntityHandle element, ElementType type,
                              const Transform2d& targetFromElement,
                              const BoundingBoxOptions& options) {
    const bool isSwitch = type == ElementType::Switch;
    const Entity selected =
        isSwitch ? SelectSwitchChild(registry_, element.entity(), conditionalContext())
                 : entt::null;
    OptionalBox box;
    for (Entity child = element.get<TreeComponent>().firstChild(); child != entt::null;
         child = registry_.get<TreeComponent>(child).nextSibling()) {
      const EntityHandle childHandle(registry_, child);
      if ((isSwitch && child != selected) || !isRendered(childHandle)) {
        continue;
      }
      Unite(box, measure(childHandle, childTransform(childHandle, targetFromElement), options));
    }
    return box;
  }

  ConditionalProcessingContext conditionalContext() const {
    return ConditionalProcessingContext{.userLanguages = userLanguages_,
                                        .supportedExtensions = supportedExtensions_};
  }

  const PropertyRegistry& style(EntityHandle element) {
    return *StyleSystem().computeStyle(element, warningSink_).properties();
  }

  /// Maps \p child's content coordinates into the target, given its parent's mapping.
  Transform2d childTransform(EntityHandle child, const Transform2d& targetFromParent) {
    return layout_.getEntityContentFromParentTransform(child) * targetFromParent;
  }

  /// Whether \p entity is a `use` instance's copy whose shadow-only children render, as the
  /// renderer decides it.
  bool isInstanceRoot(Entity entity) const {
    if (registry_.all_of<ShadowTreeRootComponent>(entity)) {
      return true;
    }
    const auto* type = registry_.try_get<ElementTypeComponent>(entity);
    return entity == ExternalUseInstanceRoot(registry_) && type &&
           type->type() == ElementType::Symbol;
  }

  /// Whether a sized element (`svg`, `image`, `foreignObject`, an instanced `symbol`) has a zero
  /// size, or a `viewBox` with one, which disables its rendering.
  bool isSizedElementEmpty(EntityHandle element, EntityHandle data) const {
    if (ViewBoxDisablesRendering(PresentedViewBox(*data.registry(), data.entity()))) {
      return true;
    }
    if (const auto* sized = element.try_get<ComputedShadowSizedElementComponent>()) {
      return sized->bounds.isEmpty();
    }
    if (const auto* sized = element.try_get<ComputedSizedElementComponent>()) {
      return sized->bounds.isEmpty();
    }
    if (const auto* sized = data.try_get<ComputedShadowSizedElementComponent>()) {
      return sized->bounds.isEmpty();
    }
    if (const auto* sized = data.try_get<ComputedSizedElementComponent>()) {
      return sized->bounds.isEmpty();
    }
    return false;
  }

  /// Whether a descendant renders, and so contributes to its ancestors' boxes.
  bool isRendered(EntityHandle child) {
    const EntityHandle data = LightElement(child);
    const ElementType type = TypeOf(data);
    if (type == ElementType::Unknown || IsFilterElementFamily(type)) {
      return false;
    }
    if (const auto* conditional = data.try_get<ConditionalProcessingComponent>();
        conditional && !EvaluateConditionalProcessing(*conditional, conditionalContext())) {
      return false;
    }
    if (const auto* behavior = data.try_get<RenderingBehaviorComponent>()) {
      if (behavior->behavior == RenderingBehavior::Nonrenderable) {
        return false;
      }
      // A `symbol` renders only as the root of a `use` instance.
      if (behavior->behavior == RenderingBehavior::ShadowOnlyChildren &&
          !isInstanceRoot(child.entity())) {
        return false;
      }
    }
    if (style(child).display.get().value() == Display::None) {
      return false;
    }
    return !isSizedElementEmpty(child, data);
  }

  /// Whether a `use` has instantiated content.
  bool hasInstance(EntityHandle use) const {
    for (Entity child = use.get<TreeComponent>().firstChild(); child != entt::null;
         child = registry_.get<TreeComponent>(child).nextSibling()) {
      if (registry_.all_of<ShadowEntityComponent>(child)) {
        return true;
      }
    }
    return false;
  }

  /**
   * The box of a `use` without an instance, before any content \ref instantiateUse gives it. An
   * unresolved reference keeps the position the `use` attributes define (SVG 2 section 8.10), and
   * so does a `symbol` or `svg` target. A `use` the renderer refused to expand, such as one in a
   * reference cycle, contributes nothing, as it renders nothing.
   */
  OptionalBox measureUninstancedUse(EntityHandle use, EntityHandle data,
                                    const Transform2d& targetFromUse) {
    const OptionalBox position = targetFromUse.transformBox(Box2d());
    const auto* shadowTree = data.try_get<ShadowTreeComponent>();
    if (!shadowTree) {
      return position;
    }
    const std::optional<ResolvedReference> resolved = shadowTree->mainTargetEntity(registry_);
    if (!resolved || !resolved->handle.all_of<TreeComponent>()) {
      return position;
    }
    if (!IsDormantDefinitionUse(registry_, use.entity(), *shadowTree)) {
      return std::nullopt;
    }
    const ElementType targetType = TypeOf(resolved->handle);
    if (targetType == ElementType::Symbol || targetType == ElementType::SVG) {
      return position;
    }
    instantiateUse(use, resolved->handle.entity(), shadowTree->mainHref().value_or(RcString()));
    return std::nullopt;
  }

  /**
   * Expand a `use` that the render tree leaves unexpanded because it is not presented, such as one
   * inside `defs`, so that its content inherits from it. The instance exists only for this query.
   * A `use` that exceeds the renderer's expansion limits stays without content.
   */
  void instantiateUse(EntityHandle use, Entity target, const RcString& href) {
    if (!expansions_) {
      expansions_.emplace(registry_);
    }
    expansions_->instantiate(use.entity(), [&](ComputedShadowTreeComponent& shadowTree) {
      ShadowTreeSystem().populateInstance(use, shadowTree, ShadowBranchType::Main, target, href,
                                          warningSink_);
      if (!shadowTree.mainBranch) {
        return;
      }
      const std::vector<Entity>& instance = shadowTree.mainBranch->shadowEntities;
      StyleSystem().computeStylesFor(registry_, instance, warningSink_);
      for (const Entity entity : instance) {
        sizeInstancedElement(EntityHandle(registry_, entity));
      }
      shapes_.instantiateShadowComputedPaths(registry_, instance, warningSink_);
    });
  }

  /// Compute the size of an instanced `svg`, `symbol`, `image` or `foreignObject`.
  void sizeInstancedElement(EntityHandle element) {
    const EntityHandle light = LightElement(element);
    const auto* root = element.try_get<ShadowTreeRootComponent>();
    if (root && layout_.createShadowSizedElementComponent(
                    registry_, element.entity(), EntityHandle(registry_, root->sourceEntity),
                    light.entity(), ShadowBranchType::Main, warningSink_)) {
      return;
    }
    if (light.all_of<SizedElementComponent>()) {
      layout_.createComputedSizedElementComponentWithStyle(
          element, StyleSystem().computeStyle(element, warningSink_),
          LayoutSystem::resolveFontMetrics(registry_, element.entity(), Box2d()), warningSink_);
    }
  }

  /// Enter a marker or clip path; false when it is already being measured (a reference cycle) or
  /// the nesting limit is reached.
  bool beginReference(Entity entity) {
    if (activeResources_.size() >= kMaximumReferenceDepth || activeResources_.contains(entity)) {
      return false;
    }
    activeResources_.insert(entity);
    return true;
  }

  void endReference(Entity entity) { activeResources_.erase(entity); }

  const ComputedPathComponent* shapePath(EntityHandle element) {
    if (const auto* shadow = element.try_get<ShadowEntityComponent>()) {
      const Entity owner = element.all_of<ComputedInstanceGeometryComponent>()
                               ? element.entity()
                               : shadow->lightEntity;
      return registry_.try_get<ComputedPathComponent>(owner);
    }
    return shapes_.createComputedPathIfShape(
        element, LayoutSystem::resolveFontMetrics(registry_, element.entity(), Box2d()),
        warningSink_);
  }

  /// The `x`, `y`, `width`, `height` rectangle of a sized element, in its own coordinates.
  OptionalBox sizedBounds(EntityHandle element, EntityHandle data) {
    if (const auto* sized = element.try_get<ComputedShadowSizedElementComponent>()) {
      return sized->bounds;
    }
    if (const auto* sized = element.try_get<ComputedSizedElementComponent>()) {
      return sized->bounds;
    }
    if (const auto* sized = data.try_get<ComputedSizedElementComponent>()) {
      return sized->bounds;
    }
    if (data.all_of<SizedElementComponent, TreeComponent>()) {
      const ComputedStyleComponent& computedStyle = StyleSystem().computeStyle(data, warningSink_);
      return layout_
          .createComputedSizedElementComponentWithStyle(
              data, computedStyle,
              LayoutSystem::resolveFontMetrics(registry_, data.entity(), Box2d()), warningSink_)
          .bounds;
    }
    return std::nullopt;
  }

  /**
   * The viewport of a nested `svg` or an instanced `symbol` whose `overflow` clips, in the target
   * space (an absent box when the viewport is empty), or nothing when the element does not clip
   * its content.
   */
  std::optional<OptionalBox> overflowClip(EntityHandle element, EntityHandle data,
                                          const Transform2d& targetFromElement) {
    const Overflow overflow = style(element).overflow.get().value();
    if (overflow == Overflow::Visible || overflow == Overflow::Auto) {
      return std::nullopt;
    }
    // The outermost `svg` viewport is the canvas, which a standalone document does not bound.
    if (element.entity() == rootEntity_) {
      return std::nullopt;
    }
    const OptionalBox viewport = sizedBounds(element, data);
    if (!viewport) {
      return std::nullopt;
    }
    // The viewport rectangle is outside the element's viewBox mapping.
    const Transform2d contentFromEntity = layout_.getEntityContentFromEntityTransform(element);
    if (contentFromEntity.determinant() == 0.0) {
      return OptionalBox();
    }
    return (contentFromEntity.inverse() * targetFromElement).transformBox(*viewport);
  }

  /// Apply the element's own `clip-path` when \p options asks for clipped boxes.
  OptionalBox clip(EntityHandle element, const OptionalBox& box,
                   const Transform2d& targetFromElement, const BoundingBoxOptions& options) {
    if (!options.clipped || !box) {
      return box;
    }
    const std::optional<ClipPath> clipPath = style(element).clipPath.get();
    if (!clipPath) {
      return box;
    }
    // The clip region is in the element's user space, the coordinates its content is placed in,
    // as the renderer applies it.
    const ClipRegion region = clipRegion(element, *clipPath, targetFromElement);
    return region.applies ? Intersect(box, region.bounds) : box;
  }

  ClipRegion clipRegion(EntityHandle element, const ClipPath& clipPath,
                        const Transform2d& targetFromUser) {
    if (const auto* reference = std::get_if<Reference>(&clipPath.value)) {
      return referencedClipRegion(element, *reference, targetFromUser);
    }
    CircleClipGeometryBudget budget;
    const Path shape = std::visit(
        [&](const auto& value) -> Path {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<T, CircleClipPath>) {
            return shapes_.circleClipPath(element, value, budget);
          } else if constexpr (std::is_same_v<T, EllipseClipPath>) {
            return shapes_.ellipseClipPath(element, value, budget);
          } else if constexpr (std::is_same_v<T, PolygonClipPath>) {
            return shapes_.polygonClipPath(element, value, budget);
          } else if constexpr (std::is_same_v<T, InsetClipPath>) {
            return shapes_.insetClipPath(element, value, budget);
          } else if constexpr (std::is_same_v<T, PathClipPath>) {
            return shapes_.pathClipPath(element, value, budget);
          } else if constexpr (std::is_same_v<T, GeometryBoxClipPath>) {
            return shapes_.geometryBoxClipPath(element, value, budget);
          } else {
            return Path();
          }
        },
        clipPath.value);
    // A basic shape that resolves to no geometry clips everything away, as when rendering.
    if (shape.empty()) {
      return ClipRegion{.applies = true};
    }
    return ClipRegion{.applies = true, .bounds = shape.transformedBounds(targetFromUser)};
  }

  ClipRegion referencedClipRegion(EntityHandle element, const Reference& reference,
                                  const Transform2d& targetFromUser) {
    // A reference to anything but a `clipPath` is treated as no clip (CSS Masking 1).
    const std::optional<EntityHandle> clipPathElement = resolveClipPathElement(reference);
    if (!clipPathElement) {
      return ClipRegion{};
    }
    // A reference back into the active chain is ignored, as when rendering; an over-deep chain
    // fails closed: the region is empty.
    if (activeResources_.contains(clipPathElement->entity())) {
      return ClipRegion{};
    }
    if (!beginReference(clipPathElement->entity())) {
      return ClipRegion{.applies = true};
    }

    Transform2d targetFromClipRoot = targetFromUser;
    if (PresentedClipPathUnits(registry_, clipPathElement->entity()) ==
        ClipPathUnits::ObjectBoundingBox) {
      // The object bounding box, in the same user space as the clip.
      const OptionalBox objectBox = measure(element, Transform2d(), {});
      if (!objectBox) {
        endReference(clipPathElement->entity());
        return ClipRegion{.applies = true};
      }
      targetFromClipRoot = Transform2d::Scale(objectBox->size()) *
                           Transform2d::Translate(objectBox->topLeft) * targetFromUser;
    }
    const ClipRegion region =
        clipPathContentRegion(*clipPathElement, targetFromClipRoot, targetFromClipRoot);
    endReference(clipPathElement->entity());
    return region;
  }

  /// The `clipPath` element \p reference names, when it is a usable one.
  std::optional<EntityHandle> resolveClipPathElement(const Reference& reference) {
    const std::optional<ResolvedReference> resolved = reference.resolve(registry_);
    if (!resolved || TypeOf(resolved->handle) != ElementType::ClipPath ||
        !resolved->handle.all_of<ClipPathComponent, TreeComponent>()) {
      return std::nullopt;
    }
    return resolved->handle;
  }

  /**
   * The region of a `clipPath` element: the union of its children, intersected with the region of
   * the `clipPath` element's own `clip-path`.
   *
   * @param clipPathElement The `clipPath` element.
   * @param targetFromReference Maps the space this `clipPath` is placed in into the target.
   * @param targetFromClipRoot Maps the space the outermost `clipPath` of the chain is applied in
   *   (the referencing user space, after the object bounding box mapping for `objectBoundingBox`
   *   units) into the target.
   */
  ClipRegion clipPathContentRegion(EntityHandle clipPathElement,
                                   const Transform2d& targetFromReference,
                                   const Transform2d& targetFromClipRoot) {
    // `clipPath` content does not inherit the `clipPath`'s ancestors' transforms, only its own.
    const Transform2d targetFromClipContent =
        layout_.getEntityFromWorldTransform(clipPathElement) * targetFromReference;
    ClipRegion region{.applies = true};
    const BoundingBoxOptions contentOptions{.clipped = true};
    for (Entity child = clipPathElement.get<TreeComponent>().firstChild(); child != entt::null;
         child = registry_.get<TreeComponent>(child).nextSibling()) {
      const EntityHandle childHandle(registry_, child);
      if (!IsClipPathContentType(TypeOf(childHandle)) || !isRendered(childHandle) ||
          style(childHandle).visibility.get().value() != Visibility::Visible) {
        continue;
      }
      Unite(region.bounds, measure(childHandle, childTransform(childHandle, targetFromClipContent),
                                   contentOptions));
    }
    const ClipRegion own =
        ownClipRegion(clipPathElement, targetFromClipContent, targetFromClipRoot);
    if (own.applies) {
      region.bounds = Intersect(region.bounds, own.bounds);
    }
    return region;
  }

  /**
   * The region of the `clip-path` set on a `clipPath` element itself, placed as the renderer places
   * it: a basic shape or a `userSpaceOnUse` reference in the `clipPath`'s content coordinates, and
   * an `objectBoundingBox` reference, which has no box of its own to use, in the space the
   * outermost `clipPath` of the chain is applied in. A reference back into the active chain is
   * ignored, as when rendering; an over-deep chain fails closed.
   */
  ClipRegion ownClipRegion(EntityHandle clipPathElement, const Transform2d& targetFromClipContent,
                           const Transform2d& targetFromClipRoot) {
    const std::optional<ClipPath> clipPath = style(clipPathElement).clipPath.get();
    if (!clipPath) {
      return ClipRegion{};
    }
    const auto* reference = std::get_if<Reference>(&clipPath->value);
    if (reference == nullptr) {
      return clipRegion(clipPathElement, *clipPath, targetFromClipContent);
    }
    const std::optional<EntityHandle> nested = resolveClipPathElement(*reference);
    if (!nested || activeResources_.contains(nested->entity())) {
      return ClipRegion{};
    }
    if (!beginReference(nested->entity())) {
      return ClipRegion{.applies = true};
    }
    const bool objectBoundingBoxUnits =
        PresentedClipPathUnits(registry_, nested->entity()) == ClipPathUnits::ObjectBoundingBox;
    const ClipRegion region = clipPathContentRegion(
        *nested, objectBoundingBoxUnits ? targetFromClipRoot : targetFromClipContent,
        targetFromClipRoot);
    endReference(nested->entity());
    return region;
  }

  /// The marker property and resolved lengths for one vertex of a shape.
  struct VertexMarker {
    std::optional<Reference> reference;
    std::optional<ResolvedMarkerLengths> lengths;
  };

  static VertexMarker MarkerForVertex(const PropertyRegistry& properties,
                                      const RenderingInstanceComponent* instance, bool isStart,
                                      bool isEnd) {
    if (isStart) {
      return VertexMarker{properties.markerStart.get(),
                          AnimatedLengths(instance, &RenderingInstanceComponent::markerStart)};
    }
    if (isEnd) {
      return VertexMarker{properties.markerEnd.get(),
                          AnimatedLengths(instance, &RenderingInstanceComponent::markerEnd)};
    }
    return VertexMarker{properties.markerMid.get(),
                        AnimatedLengths(instance, &RenderingInstanceComponent::markerMid)};
  }

  static std::optional<ResolvedMarkerLengths> AnimatedLengths(
      const RenderingInstanceComponent* instance,
      std::optional<ResolvedMarker> RenderingInstanceComponent::* member) {
    if (!instance || !(instance->*member).has_value()) {
      return std::nullopt;
    }
    return (instance->*member)->animatedLengths;
  }

  /// Marker content rendered on a shape, following the placement the renderer uses.
  OptionalBox measureMarkers(EntityHandle element, const Path& path,
                             const Transform2d& targetFromElement,
                             const BoundingBoxOptions& options) {
    if (path.empty()) {
      return std::nullopt;
    }
    const PropertyRegistry& properties = style(element);
    const auto* instance = element.try_get<RenderingInstanceComponent>();
    const std::vector<Path::Vertex> vertices = path.vertices();
    OptionalBox box;
    for (size_t i = 0; i < vertices.size(); ++i) {
      const bool isStart = i == 0;
      const bool isEnd = !isStart && i == vertices.size() - 1;
      const VertexMarker marker = MarkerForVertex(properties, instance, isStart, isEnd);
      if (!marker.reference) {
        continue;
      }
      const MarkerOrient::MarkerType orientType =
          isStart ? MarkerOrient::MarkerType::Start : MarkerOrient::MarkerType::Default;
      Unite(box, measureMarker(element, *marker.reference, marker.lengths, vertices[i], orientType,
                               targetFromElement, options));
    }
    return box;
  }

  /// The marker element \p reference names, when it is a usable `marker`.
  std::optional<EntityHandle> resolveMarker(const Reference& reference) {
    const std::optional<ResolvedReference> resolved = reference.resolve(registry_);
    if (!resolved || TypeOf(resolved->handle) != ElementType::Marker ||
        !resolved->handle.all_of<MarkerComponent, PreserveAspectRatioComponent, TreeComponent>()) {
      return std::nullopt;
    }
    return resolved->handle;
  }

  /// Where one marker instance is drawn.
  struct MarkerPlacement {
    /// Maps marker content coordinates into the referencing shape's coordinates.
    Transform2d elementFromMarkerContent;
    /// The marker viewport in marker content coordinates, which clips the content unless the
    /// marker's `overflow` is visible.
    Box2d viewport;
  };

  /**
   * Places marker content at \p vertex the same way as the renderer's marker drawing: viewBox
   * scale, reference offset, stroke-width scale, orientation, then the vertex position. Nothing
   * when the marker renders nothing.
   */
  std::optional<MarkerPlacement> markerPlacement(
      EntityHandle element, EntityHandle markerElement,
      const std::optional<ResolvedMarkerLengths>& lengths, const Path::Vertex& vertex,
      MarkerOrient::MarkerType orientType) {
    const MarkerComponent marker = *PresentedMarkerComponent(registry_, markerElement.entity());
    // Marker percentages resolve against the viewport around the marker definition.
    const Box2d percentViewport = layout_.getViewBoxAround(markerElement);
    const FontMetrics markerFontMetrics =
        LayoutSystem::resolveFontMetrics(registry_, markerElement.entity(), percentViewport);
    const Vector2d dimensions = lengths ? Vector2d(lengths->width, lengths->height)
                                        : MarkerSize(marker, percentViewport, markerFontMetrics);
    if (dimensions.x <= 0.0 || dimensions.y <= 0.0) {
      return std::nullopt;
    }
    std::optional<Box2d> viewBox;
    if (layout_.overridesViewBox(markerElement)) {
      viewBox = layout_.getViewBox(markerElement);
      if (ViewBoxDisablesRendering(viewBox)) {
        return std::nullopt;
      }
    }
    const Vector2d referencePoint =
        lengths
            ? Vector2d(lengths->refX, lengths->refY)
            : MarkerReferencePoint(marker, viewBox.value_or(percentViewport), markerFontMetrics);
    const double markerScale =
        marker.markerUnits == MarkerUnits::StrokeWidth ? ResolveComputedStrokeWidth(element) : 1.0;
    const Transform2d markerUnitsFromViewBox =
        PresentedPreserveAspectRatio(registry_, markerElement.entity())
            .elementContentFromViewBoxTransform(Box2d::FromXYWH(0, 0, dimensions.x, dimensions.y),
                                                viewBox);
    const double scaleX = markerUnitsFromViewBox.data[0];
    const double scaleY = markerUnitsFromViewBox.data[3];
    return MarkerPlacement{
        .elementFromMarkerContent =
            Transform2d::Scale(scaleX, scaleY) *
            Transform2d::Translate(-referencePoint.x * scaleX, -referencePoint.y * scaleY) *
            Transform2d::Scale(markerScale) *
            Transform2d::Rotate(marker.orient.computeAngleRadians(vertex.orientation, orientType)) *
            Transform2d::Translate(vertex.point),
        // The viewport, not the viewBox: they differ when preserveAspectRatio letterboxes or crops.
        .viewport = markerUnitsFromViewBox.inverse().transformBox(
            Box2d::FromXYWH(0, 0, dimensions.x, dimensions.y))};
  }

  /// Whether the marker's `overflow` clips its content to its viewport, as in the renderer.
  bool clipsToViewport(EntityHandle markerElement) {
    const ComputedStyleComponent& style = StyleSystem().computeStyle(markerElement, warningSink_);
    const Overflow overflow = style.properties()->overflow.get().value();
    return overflow != Overflow::Visible && overflow != Overflow::Auto;
  }

  static Vector2d MarkerSize(const MarkerComponent& marker, const Box2d& viewport,
                             const FontMetrics& fontMetrics) {
    return Vector2d(marker.markerWidth.toPixels(viewport, fontMetrics, Lengthd::Extent::X),
                    marker.markerHeight.toPixels(viewport, fontMetrics, Lengthd::Extent::Y));
  }

  static Vector2d MarkerReferencePoint(const MarkerComponent& marker, const Box2d& viewport,
                                       const FontMetrics& fontMetrics) {
    return Vector2d(marker.refX.toPixels(viewport, fontMetrics, Lengthd::Extent::X),
                    marker.refY.toPixels(viewport, fontMetrics, Lengthd::Extent::Y));
  }

  OptionalBox measureMarker(EntityHandle element, const Reference& reference,
                            const std::optional<ResolvedMarkerLengths>& lengths,
                            const Path::Vertex& vertex, MarkerOrient::MarkerType orientType,
                            const Transform2d& targetFromElement,
                            const BoundingBoxOptions& options) {
    const std::optional<EntityHandle> markerElement = resolveMarker(reference);
    if (!markerElement) {
      return std::nullopt;
    }
    const std::optional<MarkerPlacement> placement =
        markerPlacement(element, *markerElement, lengths, vertex, orientType);
    if (!placement || !beginReference(markerElement->entity())) {
      return std::nullopt;
    }
    const Transform2d targetFromMarkerContent =
        placement->elementFromMarkerContent * targetFromElement;
    const BoundingBoxOptions contentOptions{
        .fill = true, .stroke = true, .markers = true, .clipped = options.clipped};
    OptionalBox box;
    for (Entity child = markerElement->get<TreeComponent>().firstChild(); child != entt::null;
         child = registry_.get<TreeComponent>(child).nextSibling()) {
      const EntityHandle childHandle(registry_, child);
      if (!isRendered(childHandle)) {
        continue;
      }
      Unite(box, measure(childHandle, childTransform(childHandle, targetFromMarkerContent),
                         contentOptions));
    }
    endReference(markerElement->entity());
    if (options.clipped && clipsToViewport(*markerElement)) {
      // Both boxes contain the clipped content, so their overlap does too; it is exact when the
      // marker is not rotated or skewed in the target space.
      box = Intersect(box, targetFromMarkerContent.transformBox(placement->viewport));
    }
    return box;
  }

  static bool IsTextContentType(ElementType type) {
    return type == ElementType::Text || type == ElementType::TSpan ||
           type == ElementType::TextPath || type == ElementType::A;
  }

  /// Mapping from a text content element to its enclosing text root occurrence and target space.
  struct TextRootOccurrence {
    EntityHandle rootOccurrence;
    Transform2d targetFromText;
  };

  /**
   * Finds the enclosing occurrence of \p textRoot for \p element and maps the text root's
   * coordinates, where glyphs are positioned, into the target space. The transform between them is
   * the identity unless a span carries a transform. Nothing when \p element is not inside an
   * occurrence of \p textRoot or the mapping cannot be inverted.
   */
  std::optional<TextRootOccurrence> resolveTextRootOccurrence(
      EntityHandle element, Entity textRoot, const Transform2d& targetFromElement) {
    EntityHandle rootOccurrence = element;
    Transform2d rootFromElement;
    while (LightElement(rootOccurrence).entity() != textRoot) {
      rootFromElement =
          rootFromElement * layout_.getEntityContentFromParentTransform(rootOccurrence);
      const Entity parent = rootOccurrence.get<TreeComponent>().parent();
      if (parent == entt::null) {
        return std::nullopt;
      }
      rootOccurrence = EntityHandle(registry_, parent);
    }
    if (rootFromElement.determinant() == 0.0) {
      return std::nullopt;
    }
    return TextRootOccurrence{
        .rootOccurrence = rootOccurrence,
        .targetFromText = rootFromElement.inverse() * targetFromElement,
    };
  }

  /// Build the occurrence style mapping when \p rootOccurrence is a `<use>` shadow text root.
  std::optional<TextStyleContext> shadowTextStyleContext(EntityHandle rootOccurrence,
                                                         Entity textRoot) {
    const ComputedTextComponent* authoredText = registry_.try_get<ComputedTextComponent>(textRoot);
    if (!authoredText) {
      return std::nullopt;
    }
    std::size_t remainingWork = CircleClipGeometryBudget::kMaximumWork;
    std::optional<TextStyleContext> styleContext = BuildShadowTextStyleContext(
        registry_, rootOccurrence.entity(), *authoredText, &remainingWork);
    if (!styleContext) {
      return std::nullopt;
    }
    for (const auto& [authoredEntity, shadowEntity] : styleContext->entities) {
      (void)authoredEntity;
      StyleSystem().computeStyle(EntityHandle(registry_, shadowEntity), warningSink_);
    }
    return styleContext;
  }

  /// Measure a text content element from its glyph cells. Returns nullopt when \p element is not
  /// text content, otherwise its (possibly empty) box.
  std::optional<OptionalBox> measureText(EntityHandle element, EntityHandle data,
                                         const Transform2d& targetFromElement,
                                         const BoundingBoxOptions& options) {
    TextEngine* textEngine = registry_.ctx().find<TextEngine>();
    if (!IsTextContentType(TypeOf(data)) || !textEngine) {
      return std::nullopt;
    }
    const Entity textRoot = textEngine->textRootEntity(data);
    if (textRoot == entt::null) {
      return std::nullopt;
    }
    const std::optional<TextRootOccurrence> occurrence =
        resolveTextRootOccurrence(element, textRoot, targetFromElement);
    if (!occurrence) {
      return OptionalBox();
    }

    const TextStyleContext* styleContextPtr = nullptr;
    std::optional<TextStyleContext> styleContext;
    if (occurrence->rootOccurrence.all_of<ShadowEntityComponent>()) {
      assert(occurrence->rootOccurrence == element && "Shadow text must be measured at its root");
      styleContext = shadowTextStyleContext(occurrence->rootOccurrence, textRoot);
      if (!styleContext) {
        return OptionalBox();
      }
      styleContextPtr = &*styleContext;
    }

    OptionalBox box;
    if (options.fill) {
      box = textFillBounds(*textEngine, data, occurrence->targetFromText, styleContextPtr);
    }
    if (options.stroke) {
      Unite(box, textStrokeBounds(*textEngine, data, occurrence->targetFromText, styleContextPtr));
    }
    return box;
  }

  /// The glyph-cell bounding box of a text content element in the target space. A \p styleContext
  /// is for a whole shadow text root: queries start at authored elements, so a shadow text is
  /// always measured at its root.
  OptionalBox textFillBounds(TextEngine& textEngine, EntityHandle data,
                             const Transform2d& targetFromText,
                             const TextStyleContext* styleContext) {
    const Box2d cells = styleContext
                            ? textEngine.occurrenceGeometry(data, *styleContext).emBoxBounds
                            : textEngine.computedObjectBoundingBox(data);
    if (cells.isEmpty()) {
      return std::nullopt;
    }
    return targetFromText.transformBox(cells);
  }

  /// The stroke shapes of a text element's glyph outlines.
  OptionalBox textStrokeBounds(TextEngine& textEngine, EntityHandle data,
                               const Transform2d& targetFromText,
                               const TextStyleContext* styleContext) {
    std::size_t remainingWork = CircleClipGeometryBudget::kMaximumWork;
    const std::optional<TextEngine::ReferenceGeometry> geometry =
        textEngine.referenceGeometry(data, true, remainingWork, styleContext);
    if (!geometry) {
      return std::nullopt;
    }
    OptionalBox box;
    for (const TextEngine::GlyphOutline& glyph : geometry->outlines) {
      Unite(box,
            strokeBounds(EntityHandle(registry_, glyph.sourceEntity), glyph.path, targetFromText));
    }
    return box;
  }

  Registry& registry_;
  LayoutSystem layout_;
  ShapeSystem shapes_;
  ParseWarningSink warningSink_ = ParseWarningSink::Disabled();
  std::vector<RcString> userLanguages_ = {RcString("en")};
  std::vector<RcString> supportedExtensions_;
  Entity rootEntity_ = entt::null;
  /// Markers and clip paths being measured, so that a reference cycle ends the recursion and the
  /// nesting depth is bounded.
  std::set<Entity> activeResources_;
  std::size_t nestedReferenceWork_ = 0;
  /// Created by the first `use` this query expands.
  std::optional<UseExpansions> expansions_;
};

}  // namespace

Box2d ComputeBoundingBox(EntityHandle handle, const BoundingBoxOptions& options) {
  BoundingBoxQuery query(*handle.registry());
  const OptionalBox box = query.measure(handle, query.boxSpaceFromContent(handle), options);
  // A query that ran out of work has an incomplete result, so it reports nothing.
  if (!box || query.exhausted() || !IsFiniteBox(*box)) {
    return Box2d();
  }
  return *box;
}

}  // namespace donner::svg::components
