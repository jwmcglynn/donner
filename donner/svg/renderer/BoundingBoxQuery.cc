#include "donner/svg/renderer/BoundingBoxQuery.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <type_traits>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/base/RcString.h"
#include "donner/base/Transform.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/MarkerOrient.h"
#include "donner/svg/core/MarkerUnits.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/ClipPath.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/RenderingContext.h"

#ifdef DONNER_TEXT_ENABLED
#include "donner/svg/text/TextEngine.h"
#endif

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

/**
 * One evaluation of the SVG 2 bounding box algorithm. Boxes are accumulated in a target space,
 * reached from each entity through its absolute (world-from-entity) transform followed by the
 * target-from-world transform the caller supplies; markers and clip paths substitute their own
 * coordinate spaces for "world".
 */
class BoundingBoxQuery {
public:
  explicit BoundingBoxQuery(Registry& registry) : registry_(registry) {
    if (const auto* document = registry.ctx().find<SVGDocumentContext>()) {
      userLanguages_ = document->userLanguages;
      supportedExtensions_ = document->supportedExtensions;
    }
  }

  /// Maps world coordinates into the coordinate system \ref SVGGraphicsElement::getBBox reports
  /// for \p element: the space its children live in, except that a `use` reports the space its
  /// `x` and `y` translate (SVG 2 section 8.10 example table, and Chromium).
  Transform2d boxSpaceFromWorld(EntityHandle element) {
    const Transform2d worldFromElement = layout_.getEntityFromWorldTransform(element);
    if (TypeOf(LightElement(element)) == ElementType::Use) {
      return worldFromElement.inverse() * layout_.getEntityContentFromEntityTransform(element);
    }
    return worldFromElement.inverse();
  }

  /**
   * The bounding box algorithm for one element.
   *
   * @param element Element or shadow instance to measure.
   * @param targetFromWorld Maps \p element's world space into the target space.
   * @param options Parts to include.
   *
   * The element itself is measured as if it were rendered; callers skip descendants that are
   * not rendered before measuring them.
   */
  OptionalBox measure(EntityHandle element, const Transform2d& targetFromWorld,
                      const BoundingBoxOptions& options) {
    const EntityHandle data = LightElement(element);
    const ElementType type = TypeOf(data);
    const Transform2d worldFromElement = layout_.getEntityFromWorldTransform(element);
    const Transform2d targetFromElement = worldFromElement * targetFromWorld;

#ifdef DONNER_TEXT_ENABLED
    if (std::optional<OptionalBox> text = measureText(element, data, targetFromWorld, options)) {
      return clip(element, *text, worldFromElement, targetFromWorld, options);
    }
#endif

    OptionalBox box;
    if (type == ElementType::Image || type == ElementType::ForeignObject) {
      // The positioning rectangle; fill, stroke and markers do not affect it.
      if (const OptionalBox position = sizedBounds(element, data)) {
        box = targetFromElement.transformBox(*position);
      }
      return clip(element, box, worldFromElement, targetFromWorld, options);
    }

    if (IsShapeType(type)) {
      // A shape whose geometry is missing or invalid has no path and contributes nothing.
      if (const ComputedPathComponent* path = shapePath(element)) {
        if (options.fill) {
          box = path->spline.transformedBounds(targetFromElement);
        }
        if (options.stroke) {
          // The outline ignores the dash pattern; an unpainted stroke yields no outline.
          const Path outline =
              shapes_.strokeOutlineInWorld(element, path->spline, worldFromElement);
          if (!outline.empty()) {
            Unite(box, outline.transformedBounds(targetFromWorld));
          }
        }
        if (options.markers) {
          Unite(box,
                measureMarkers(element, data, path->spline, worldFromElement, targetFromWorld,
                               options));
        }
      }
      return clip(element, box, worldFromElement, targetFromWorld, options);
    }

    // Containers and `use`. A container that never renders its children, such as `defs`, still
    // contributes nothing when queried directly.
    const auto* behavior = data.try_get<RenderingBehaviorComponent>();
    const bool rendersChildren =
        !behavior || (behavior->behavior != RenderingBehavior::Nonrenderable &&
                      behavior->behavior != RenderingBehavior::NoTraverseChildren);
    if (type == ElementType::Use && !hasInstance(element)) {
      // An unresolved reference keeps the position its attributes define (SVG 2 section 8.10).
      box = targetFromElement.transformBox(Box2d());
    }

    if (rendersChildren) {
      const Entity selected =
          type == ElementType::Switch
              ? SelectSwitchChild(registry_, element.entity(), conditionalContext())
              : entt::null;
      for (Entity child = element.get<TreeComponent>().firstChild(); child != entt::null;
           child = registry_.get<TreeComponent>(child).nextSibling()) {
        const EntityHandle childHandle(registry_, child);
        if ((type == ElementType::Switch && child != selected) || !isRendered(childHandle)) {
          continue;
        }
        Unite(box, measure(childHandle, targetFromWorld, options));
      }
    }

    if (options.clipped && (type == ElementType::SVG || type == ElementType::Symbol)) {
      if (const OptionalBox viewport =
              overflowClip(element, data, worldFromElement, targetFromWorld)) {
        box = Intersect(box, viewport);
      }
    }
    return clip(element, box, worldFromElement, targetFromWorld, options);
  }

private:
  ConditionalProcessingContext conditionalContext() const {
    return ConditionalProcessingContext{.userLanguages = userLanguages_,
                                        .supportedExtensions = supportedExtensions_};
  }

  const PropertyRegistry& style(EntityHandle element) {
    return *StyleSystem().computeStyle(element, warningSink_).properties();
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
          !child.all_of<ShadowTreeRootComponent>()) {
        return false;
      }
    }
    return style(child).display.get().value() != Display::None;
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

  /// The viewport of a nested `svg` or an instanced `symbol` whose `overflow` clips, in the target
  /// space, or nothing when the element does not clip its content.
  OptionalBox overflowClip(EntityHandle element, EntityHandle data,
                           const Transform2d& worldFromElement,
                           const Transform2d& targetFromWorld) {
    const Overflow overflow = style(element).overflow.get().value();
    if (overflow == Overflow::Visible || overflow == Overflow::Auto) {
      return std::nullopt;
    }
    // The outermost `svg` viewport is the canvas, which a standalone document does not bound.
    if (!element.all_of<ShadowEntityComponent>() &&
        element.get<TreeComponent>().parent() == entt::null) {
      return std::nullopt;
    }
    const OptionalBox viewport = sizedBounds(element, data);
    if (!viewport) {
      return std::nullopt;
    }
    // The viewport rectangle is outside the element's viewBox mapping.
    const Transform2d targetFromEntity =
        layout_.getEntityContentFromEntityTransform(element).inverse() * worldFromElement *
        targetFromWorld;
    return targetFromEntity.transformBox(*viewport);
  }

  /// Apply the element's own `clip-path` when \p options asks for clipped boxes.
  OptionalBox clip(EntityHandle element, const OptionalBox& box,
                   const Transform2d& worldFromElement, const Transform2d& targetFromWorld,
                   const BoundingBoxOptions& options) {
    if (!options.clipped || !box) {
      return box;
    }
    const std::optional<ClipPath> clipPath = style(element).clipPath.get();
    if (!clipPath) {
      return box;
    }
    // Clip paths are in the user space of the referencing element, outside its content mapping.
    const Transform2d targetFromUser =
        layout_.getEntityContentFromEntityTransform(element).inverse() * worldFromElement *
        targetFromWorld;
    const ClipRegion region = clipRegion(element, *clipPath, targetFromUser);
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
          } else {
            return Path();
          }
        },
        clipPath.value);
    if (shape.empty()) {
      return ClipRegion{};
    }
    return ClipRegion{.applies = true, .bounds = shape.transformedBounds(targetFromUser)};
  }

  ClipRegion referencedClipRegion(EntityHandle element, const Reference& reference,
                                  const Transform2d& targetFromUser) {
    // A reference to anything but a `clipPath` is treated as no clip (CSS Masking 1).
    const std::optional<ResolvedReference> resolved = reference.resolve(registry_);
    if (!resolved || TypeOf(resolved->handle) != ElementType::ClipPath ||
        !resolved->handle.all_of<ClipPathComponent>() ||
        activeResources_.contains(resolved->handle.entity())) {
      return ClipRegion{};
    }
    const EntityHandle clipPathElement = resolved->handle;
    activeResources_.insert(clipPathElement.entity());

    Transform2d targetFromClip = targetFromUser;
    ClipRegion region{.applies = true};
    if (clipPathElement.get<ClipPathComponent>().clipPathUnits.value_or(ClipPathUnits::Default) ==
        ClipPathUnits::ObjectBoundingBox) {
      // The object bounding box in the same user space as the clip, outside any viewBox mapping.
      const Transform2d userFromWorld =
          layout_.getEntityFromWorldTransform(element).inverse() *
          layout_.getEntityContentFromEntityTransform(element);
      const OptionalBox objectBox = measure(element, userFromWorld, {});
      if (!objectBox) {
        activeResources_.erase(clipPathElement.entity());
        return region;
      }
      targetFromClip = Transform2d::Scale(objectBox->size()) *
                       Transform2d::Translate(objectBox->topLeft) * targetFromUser;
    }

    // `clipPath` content is placed relative to the `clipPath`, which does not inherit its
    // ancestors' transforms, so the content's world space is the clip's coordinate system.
    const BoundingBoxOptions contentOptions{.clipped = true};
    for (Entity child = clipPathElement.get<TreeComponent>().firstChild(); child != entt::null;
         child = registry_.get<TreeComponent>(child).nextSibling()) {
      const EntityHandle childHandle(registry_, child);
      if (!IsClipPathContentType(TypeOf(childHandle)) || !isRendered(childHandle) ||
          style(childHandle).visibility.get().value() != Visibility::Visible) {
        continue;
      }
      Unite(region.bounds, measure(childHandle, targetFromClip, contentOptions));
    }
    activeResources_.erase(clipPathElement.entity());
    return region;
  }

  /// Marker content rendered on a shape, following the placement the renderer uses.
  OptionalBox measureMarkers(EntityHandle element, EntityHandle data, const Path& path,
                             const Transform2d& worldFromElement,
                             const Transform2d& targetFromWorld,
                             const BoundingBoxOptions& options) {
    if (path.commands().size() < 2) {
      return std::nullopt;
    }
    const PropertyRegistry& properties = style(element);
    const auto* instance = element.try_get<RenderingInstanceComponent>();
    const std::vector<Path::Vertex> vertices = path.vertices();
    OptionalBox box;
    for (size_t i = 0; i < vertices.size(); ++i) {
      const bool isStart = i == 0;
      const bool isEnd = !isStart && i == vertices.size() - 1;
      const auto& property =
          isStart ? properties.markerStart : (isEnd ? properties.markerEnd : properties.markerMid);
      const std::optional<ResolvedMarker>* resolvedMarker = nullptr;
      if (instance) {
        resolvedMarker = isStart ? &instance->markerStart
                                 : (isEnd ? &instance->markerEnd : &instance->markerMid);
      }
      const std::optional<Reference> reference = property.get();
      if (!reference) {
        continue;
      }
      Unite(box, measureMarker(element, data, *reference,
                               resolvedMarker && resolvedMarker->has_value()
                                   ? (*resolvedMarker)->animatedLengths
                                   : std::nullopt,
                               vertices[i],
                               isStart ? MarkerOrient::MarkerType::Start
                                       : MarkerOrient::MarkerType::Default,
                               worldFromElement, targetFromWorld, options));
    }
    return box;
  }

  OptionalBox measureMarker(EntityHandle element, EntityHandle data, const Reference& reference,
                            const std::optional<ResolvedMarkerLengths>& lengths,
                            const Path::Vertex& vertex, MarkerOrient::MarkerType orientType,
                            const Transform2d& worldFromElement,
                            const Transform2d& targetFromWorld,
                            const BoundingBoxOptions& options) {
    const std::optional<ResolvedReference> resolved = reference.resolve(registry_);
    if (!resolved || TypeOf(resolved->handle) != ElementType::Marker ||
        !resolved->handle.all_of<MarkerComponent, PreserveAspectRatioComponent>() ||
        activeResources_.contains(resolved->handle.entity())) {
      return std::nullopt;
    }
    const EntityHandle markerElement = resolved->handle;
    const MarkerComponent& marker = markerElement.get<MarkerComponent>();

    // Marker percentages use the referencing shape's viewport.
    const Box2d percentViewport = layout_.getViewBox(data);
    const Vector2d dimensions =
        lengths ? Vector2d(lengths->width, lengths->height)
                : Vector2d(marker.markerWidth.toPixels(percentViewport, FontMetrics(),
                                                       Lengthd::Extent::X),
                           marker.markerHeight.toPixels(percentViewport, FontMetrics(),
                                                        Lengthd::Extent::Y));
    if (dimensions.x <= 0.0 || dimensions.y <= 0.0) {
      return std::nullopt;
    }
    const std::optional<Box2d> viewBox =
        layout_.overridesViewBox(markerElement)
            ? std::optional<Box2d>(layout_.getViewBox(markerElement))
            : std::nullopt;
    if (viewBox && viewBox->isEmpty()) {
      return std::nullopt;
    }
    const Box2d referenceViewport = viewBox.value_or(percentViewport);
    const Vector2d referencePoint =
        lengths ? Vector2d(lengths->refX, lengths->refY)
                : Vector2d(marker.refX.toPixels(referenceViewport, FontMetrics(),
                                                Lengthd::Extent::X),
                           marker.refY.toPixels(referenceViewport, FontMetrics(),
                                                Lengthd::Extent::Y));
    const double markerScale =
        marker.markerUnits == MarkerUnits::StrokeWidth ? ResolveComputedStrokeWidth(element) : 1.0;
    const Transform2d markerUnitsFromViewBox =
        markerElement.get<PreserveAspectRatioComponent>()
            .preserveAspectRatio.elementContentFromViewBoxTransform(
                Box2d::FromXYWH(0, 0, dimensions.x, dimensions.y), viewBox);
    const double scaleX = markerUnitsFromViewBox.data[0];
    const double scaleY = markerUnitsFromViewBox.data[3];
    // The same placement as the renderer's marker drawing: viewBox scale, reference offset,
    // stroke-width scale, orientation, then the vertex position in the shape's coordinates.
    const Transform2d elementFromMarkerContent =
        Transform2d::Scale(scaleX, scaleY) *
        Transform2d::Translate(-referencePoint.x * scaleX, -referencePoint.y * scaleY) *
        Transform2d::Scale(markerScale) *
        Transform2d::Rotate(marker.orient.computeAngleRadians(vertex.orientation, orientType)) *
        Transform2d::Translate(vertex.point);

    // Marker content does not inherit the marker's ancestors' transforms; dividing out the
    // marker's own absolute transform leaves each child's placement inside the marker.
    const Transform2d targetFromMarkerWorld =
        layout_.getEntityFromWorldTransform(markerElement).inverse() * elementFromMarkerContent *
        worldFromElement * targetFromWorld;
    const BoundingBoxOptions contentOptions{
        .fill = true, .stroke = true, .markers = true, .clipped = options.clipped};

    activeResources_.insert(markerElement.entity());
    OptionalBox box;
    for (Entity child = markerElement.get<TreeComponent>().firstChild(); child != entt::null;
         child = registry_.get<TreeComponent>(child).nextSibling()) {
      const EntityHandle childHandle(registry_, child);
      if (!isRendered(childHandle)) {
        continue;
      }
      Unite(box, measure(childHandle, targetFromMarkerWorld, contentOptions));
    }
    activeResources_.erase(markerElement.entity());
    return box;
  }

#ifdef DONNER_TEXT_ENABLED
  /// Measure a text content element from its glyph cells. Returns nullopt when \p element is not
  /// text content, otherwise its (possibly empty) box.
  std::optional<OptionalBox> measureText(EntityHandle element, EntityHandle data,
                                         const Transform2d& targetFromWorld,
                                         const BoundingBoxOptions& options) {
    const ElementType type = TypeOf(data);
    if (type != ElementType::Text && type != ElementType::TSpan &&
        type != ElementType::TextPath && type != ElementType::A) {
      return std::nullopt;
    }
    auto* textEngine = registry_.ctx().find<TextEngine>();
    if (!textEngine) {
      return std::nullopt;
    }
    const Entity textRoot = textEngine->textRootEntity(data);
    if (textRoot == entt::null) {
      return std::nullopt;
    }
    // Glyph positions are in the text root's coordinates; find this occurrence of the root.
    EntityHandle rootOccurrence = element;
    while (LightElement(rootOccurrence).entity() != textRoot) {
      const Entity parent = rootOccurrence.get<TreeComponent>().parent();
      if (parent == entt::null) {
        return OptionalBox();
      }
      rootOccurrence = EntityHandle(registry_, parent);
    }
    const Transform2d worldFromText = layout_.getEntityFromWorldTransform(rootOccurrence);

    OptionalBox box;
    if (options.fill) {
      const Box2d cells = textEngine->computedObjectBoundingBox(data);
      if (!cells.isEmpty()) {
        box = (worldFromText * targetFromWorld).transformBox(cells);
      }
    }
    if (options.stroke) {
      std::size_t remainingWork = CircleClipGeometryBudget::kMaximumWork;
      if (const auto geometry = textEngine->referenceGeometry(data, true, remainingWork)) {
        for (const auto& glyph : geometry->outlines) {
          const Path outline = shapes_.strokeOutlineInWorld(
              EntityHandle(registry_, glyph.sourceEntity), glyph.path, worldFromText);
          if (!outline.empty()) {
            Unite(box, outline.transformedBounds(targetFromWorld));
          }
        }
      }
    }
    return box;
  }
#endif

  Registry& registry_;
  LayoutSystem layout_;
  ShapeSystem shapes_;
  ParseWarningSink warningSink_ = ParseWarningSink::Disabled();
  std::vector<RcString> userLanguages_ = {RcString("en")};
  std::vector<RcString> supportedExtensions_;
  /// Markers and clip paths being measured, so that a reference cycle ends the recursion.
  std::set<Entity> activeResources_;
};

}  // namespace

Box2d ComputeBoundingBox(EntityHandle handle, const BoundingBoxOptions& options) {
  BoundingBoxQuery query(*handle.registry());
  const OptionalBox box = query.measure(handle, query.boxSpaceFromWorld(handle), options);
  if (!box || !IsFiniteBox(*box)) {
    return Box2d();
  }
  return *box;
}

}  // namespace donner::svg::components
