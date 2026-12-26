#include "donner/svg/renderer/RenderingContext.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/PathOps.h"
#include "donner/base/RcString.h"
#include "donner/base/Utils.h"
#include "donner/base/parser/LengthParser.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/ComputedClipPathsComponent.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/DocumentMedia.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/FontMetricDependenciesComponent.h"
#include "donner/svg/components/FontPaintDependenciesComponent.h"
#include "donner/svg/components/ReferenceInvalidation.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationBaseValue.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/animation/AnimationValueMath.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterSystem.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/SymbolComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/paint/PaintSystem.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/resources/GifPlayback.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/RenderTargetComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shape/CircleComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/EllipseComponent.h"
#include "donner/svg/components/shape/LineComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/RectComponent.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/graph/Reference.h"
#ifdef DONNER_TEXT_ENABLED
#include "donner/svg/resources/FontManager.h"
#endif
#include "donner/svg/components/shadow/OffscreenShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowBranch.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/shape/StrokeGeometry.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/ExternalUseStyleContext.h"
#include "donner/svg/components/style/OwnerMeasuredViewportContext.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/components/text/TextSystem.h"
#include "donner/svg/core/CssTransform.h"
#include "donner/svg/core/NonScalingStroke.h"
#include "donner/svg/graph/RecursionGuard.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/parser/TransformParser.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"
#include "donner/svg/renderer/RetainedRenderTreeUpdate.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg::components {

namespace {

/// Get or create the RenderTreeState in the registry context.
RenderTreeState& getRenderTreeState(Registry& registry) {
  if (!registry.ctx().contains<RenderTreeState>()) {
    registry.ctx().emplace<RenderTreeState>();
  }
  return registry.ctx().get<RenderTreeState>();
}

/**
 * The current value of the context-fill and context-stroke paint servers, based on the rules
 * described here: https://www.w3.org/TR/SVG2/painting.html#SpecifyingPaint
 */
struct ContextPaintServers {
  /// The context element's resolved fill, substituted for `context-fill`.
  ResolvedPaintServer contextFill = PaintServer::None();
  /// The context element's resolved stroke, substituted for `context-stroke`.
  ResolvedPaintServer contextStroke = PaintServer::None();
  /// Maps the context element's local space to the world space of the tree it was instantiated in.
  Transform2d worldFromContextTransform;
  /// Bounding box of the context element in its own user space, for resolving `objectBoundingBox`
  /// paint units of inherited gradients/patterns. Empty when unknown or zero-size.
  Box2d contextBounds;
  /// True when this context was established by marker instantiation: consuming instances live in
  /// the marker's offscreen coordinate space, which is placed per path vertex at draw time, so
  /// paint remaps must be resolved by the renderer driver at draw time.
  bool resolveAtDrawTime = false;
};

/// Whether \p entity is a `<use>` instance's copy whose shadow-only children render: a shadow
/// entity of a same-document use, or a `<symbol>` an external use is instantiating. An external use
/// of another shadow-only container (mask, pattern, marker) renders nothing, per SVG 2.
bool IsInstanceRoot(const Registry& registry, Entity entity) {
  if (registry.all_of<ShadowTreeRootComponent>(entity)) {
    return true;
  }
  const auto* type = registry.try_get<ElementTypeComponent>(entity);
  return entity == ExternalUseInstanceRoot(registry) && type && type->type() == ElementType::Symbol;
}

/// Whether a sized element has a zero size, or a `viewBox` with one, which disables its rendering.
bool IsSizedElementEmpty(const Registry& registry, Entity treeEntity, EntityHandle dataHandle) {
  // A pattern can take its viewBox from a template, so the resolved value decides when it is drawn.
  if (const auto* type = dataHandle.try_get<ElementTypeComponent>();
      (!type || type->type() != ElementType::Pattern) &&
      ViewBoxDisablesRendering(PresentedViewBox(*dataHandle.registry(), dataHandle.entity()))) {
    return true;
  }
  if (const auto* shadowSizedElement =
          registry.try_get<ComputedShadowSizedElementComponent>(treeEntity)) {
    return shadowSizedElement->bounds.isEmpty();
  }
  if (const auto* sizedElement = registry.try_get<ComputedSizedElementComponent>(treeEntity)) {
    return sizedElement->bounds.isEmpty();
  }
  if (const auto* shadowSizedElement = dataHandle.try_get<ComputedShadowSizedElementComponent>()) {
    return shadowSizedElement->bounds.isEmpty();
  }
  if (const auto* sizedElement = dataHandle.try_get<ComputedSizedElementComponent>()) {
    return sizedElement->bounds.isEmpty();
  }
  return false;
}

/**
 * Creates a ShadowTreeSystem with a handler for shadow sized element components.
 * This allows LayoutSystem to process shadow sized elements without creating a circular dependency.
 */
ShadowTreeSystem createShadowTreeSystem() {
  return ShadowTreeSystem([](Registry& registry, Entity shadowEntity, EntityHandle useEntity,
                             Entity symbolEntity, ShadowBranchType branchType,
                             ParseWarningSink& warningSink) -> bool {
    // Only create shadow sized element components for the main branch
    if (branchType != ShadowBranchType::Main) {
      return false;
    }

    // Use LayoutSystem to handle the creation of shadow sized element components
    return LayoutSystem().createShadowSizedElementComponent(registry, shadowEntity, useEntity,
                                                            symbolEntity, branchType, warningSink);
  });
}

bool IsValidPaintServer(EntityHandle handle) {
  return handle.any_of<ComputedGradientComponent, ComputedPatternComponent>();
}

bool IsValidClipPath(EntityHandle handle) {
  return handle.all_of<ClipPathComponent>();
}

bool IsValidMask(EntityHandle handle) {
  return handle.all_of<MaskComponent>();
}

bool IsValidMarker(EntityHandle handle) {
  return handle.all_of<MarkerComponent>();
}

bool HasRenderableType(EntityHandle handle) {
  const auto* type = handle.try_get<ElementTypeComponent>();
  return type && type->type() != ElementType::Unknown;
}

struct ClipGeometry {
  EntityHandle dataEntity;
  EntityHandle textEntity;
  const ComputedPathComponent* path;
  const ComputedStyleComponent* style;
  bool isText;
};

std::optional<ClipGeometry> PrepareClipGeometry(EntityHandle entity, bool enforceVisibility) {
  const auto* shadowEntity = entity.try_get<ShadowEntityComponent>();
  const EntityHandle dataEntity =
      shadowEntity ? EntityHandle(*entity.registry(), shadowEntity->lightEntity) : entity;
  if (!HasRenderableType(dataEntity)) {
    return std::nullopt;
  }
  const auto* path = ShapeSystem::geometryHandle(entity).try_get<ComputedPathComponent>();
  const auto* style = entity.try_get<ComputedStyleComponent>();
#ifdef DONNER_TEXT_ENABLED
  const EntityHandle textEntity =
      entity.all_of<TextRootComponent, ComputedTextComponent>() ? entity : dataEntity;
  const bool isText = textEntity.all_of<TextRootComponent, ComputedTextComponent>();
#else
  const EntityHandle textEntity = dataEntity;
  const bool isText = false;
#endif
  if ((!path && !isText) || !style) {
    return std::nullopt;
  }
  const auto& properties = *style->properties();
  if (enforceVisibility && (properties.visibility.get().value() != Visibility::Visible ||
                            properties.display.get().value() == Display::None)) {
    return std::nullopt;
  }
  return ClipGeometry{ShapeSystem::geometryHandle(entity), textEntity, path, style, isText};
}

/// Removes every computed clip path together with the clip geometry and record lists shared
/// between them.
void ClearComputedClipPaths(Registry& registry) {
  registry.clear<ComputedClipPathsComponent>();
  registry.clear<SharedClipGeometryComponent>();
  registry.clear<SharedClipPathsComponent>();
}

class RenderingContextImpl {
public:
  explicit RenderingContextImpl(Registry& registry, bool verbose,
                                const ContextPaintServers& initialContext = {},
                                bool ignoreNonrenderable = false,
                                const std::function<bool()>* shouldCancel = nullptr,
                                std::span<const Entity> isolatedSpine = {})
      : registry_(registry),
        verbose_(verbose),
        ignoreNonrenderable_(ignoreNonrenderable),
        contextPaintServers_(initialContext),
        shouldCancel_(shouldCancel),
        isolatedSpine_(isolatedSpine),
        onIsolatedSpine_(!isolatedSpine.empty()) {
    // Get the LayoutSystem from the registry context if available
    LayoutSystem* layoutSystem = nullptr;
    if (registry_.ctx().contains<LayoutSystem*>()) {
      layoutSystem = registry_.ctx().get<LayoutSystem*>();
    }

    clipViewportFromDocumentWorld_ = layoutSystem
                                         ? layoutSystem->getRootViewBoxTransform(registry)
                                         : LayoutSystem().getRootViewBoxTransform(registry);
    const std::optional<Transform2d> maybeCanvasFromDocument =
        layoutSystem ? layoutSystem->tryGetCanvasFromDocumentTransform(registry)
                     : LayoutSystem().tryGetCanvasFromDocumentTransform(registry);
    canvasTransformValid_ = maybeCanvasFromDocument.has_value();
    canvasFromDocumentWorldTransform_ =
        maybeCanvasFromDocument.value_or(Transform2d::Scale(0.0, 0.0));

    // Cache the user's preferred languages and the declared extensions, used to evaluate the
    // conditional processing attributes (see ConditionalProcessingComponent). Languages default to
    // {"en"} and extensions to none when unset.
    if (registry_.ctx().contains<SVGDocumentContext>()) {
      const auto& documentContext = registry_.ctx().get<SVGDocumentContext>();
      userLanguages_ = documentContext.userLanguages;
      supportedExtensions_ = documentContext.supportedExtensions;

      // Zoom and pan move the root's content, but not the viewport that clips it. They apply after
      // the root's own transform, which moves both, so take that one out again.
      if (documentContext.hasZoomOrPan()) {
        const EntityHandle root(registry_, documentContext.rootEntity);
        const Transform2d canvasFromClipViewport =
            root.all_of<TransformComponent>() ? LayoutSystem().getEntityFromParentTransform(root)
                                              : Transform2d();
        const Transform2d clipViewportFromCanvas = canvasFromClipViewport.inverse();
        const Transform2d clipViewportFromDocumentWorld =
            canvasFromDocumentWorldTransform_ * clipViewportFromCanvas;
        // Not finite if the root's transform has no usable inverse.
        if (isFiniteClipTransform(clipViewportFromDocumentWorld)) {
          clipViewportFromDocumentWorld_ = clipViewportFromDocumentWorld;
        }
      }
    }

    if (verbose_) {
      std::cout << "Canvas from document-world transform: " << canvasFromDocumentWorldTransform_
                << "\n";
    }
  }
  /// Instantiate an feImage fragment: draw orders continue after every existing instance, so the
  /// fragment's instances never interleave with the main tree's, and each new instance is marked
  /// as fragment content.
  void beginFeImageFragment() {
    feImageFragment_ = true;
    for (auto view = registry_.view<RenderingInstanceComponent>(); const Entity entity : view) {
      drawOrder_ = std::max(drawOrder_, view.get<RenderingInstanceComponent>(entity).drawOrder + 1);
    }
  }

  /**
   * @brief Whether this instance paints a group of text spans rather than one element.
   *
   * Two do: the instance of a `<text>` element, which renders as a unit because its descendants
   * carry \ref RenderingBehavior::NoTraverseChildren, and the instance of a span that declared
   * `clip-path`, `mask` or `filter`, which paints every span in its own subtree.
   *
   * A shadow entity never carries \ref TextRootComponent, so the test is on the data handle: a
   * `<use>` copy of a text element keeps its data on the light entity. `TextRootComponent` and
   * `ComputedTextComponent` mark the same entities, since the text system emplaces the computed
   * component only on a text root, and the draw side selects on the computed one.
   *
   * @param textSpanRoot Text root whose spans this instance paints, or `entt::null` when the
   *   instance is not a span instance.
   * @param dataHandle Handle supplying the instance's data components.
   * @return True when the instance's draw filters what it paints per span.
   */
  bool instancePaintsTextSpans(Entity textSpanRoot, EntityHandle dataHandle) const {
#ifdef DONNER_TEXT_ENABLED
    return textSpanRoot != entt::null || dataHandle.all_of<TextRootComponent>();
#else
    (void)textSpanRoot;
    (void)dataHandle;
    return false;
#endif
  }

  /**
   * @brief Whether an instance whose own style is not `visible` still has spans to paint.
   *
   * `visibility` is inherited but a descendant may set it back to `visible`, and an instance that
   * paints a group of spans would take such a descendant's glyphs with it when suppressed. Those
   * instances survive instead, and their draw drops the hidden spans per span through
   * \ref ClearUnpaintedSpanGlyphs. An instance that paints one element is simply hidden.
   *
   * The subtree scan is a superset of that per-span filter: it answers "some element below this one
   * is visible", not "some visible span below this one has glyphs", so a visible descendant that
   * contributes no glyph keeps the instance alive and its draw then paints nothing. Keeping an
   * empty layer is the safe direction; the exact span set is not resolved until draw time.
   *
   * An entity with no computed style of its own inherits its nearest styled ancestor's visibility,
   * which the walk already covers, so it needs no entry of its own. The walk reads the styles of
   * the copy being instantiated, which for a `<use>` copy are the shadow tree's, while the per-span
   * filter reads the light tree's spans; the two differ only when a selector matches one and not
   * the other.
   *
   * `visible` also gates hit-testing and the bounds of an instance range, so a text root kept alive
   * for a visible span is hit-testable and contributes bounds over the element's laid-out ink, the
   * same coarseness a visible element containing a hidden span already has.
   *
   * @param textSpanRoot Text root whose spans this instance paints, or `entt::null` when the
   *   instance is not a span instance.
   * @param styleEntity Entity supplying the instance's style, and the root of the span subtree.
   * @param dataHandle Handle supplying the instance's data components.
   * @return True when the instance must still be drawn.
   */
  bool hiddenInstancePaintsVisibleSpans(Entity textSpanRoot, Entity styleEntity,
                                        EntityHandle dataHandle) const {
    if (!instancePaintsTextSpans(textSpanRoot, dataHandle)) {
      return false;
    }

    bool anyVisible = false;
    donner::components::ForAllChildrenRecursivePruned(
        EntityHandle(registry_, styleEntity), [&anyVisible](EntityHandle handle) {
          const auto* style = handle.try_get<ComputedStyleComponent>();
          if (style != nullptr && style->properties() &&
              style->properties()->visibility.get().value() == Visibility::Visible) {
            anyVisible = true;
            return false;
          }

          return true;
        });
    return anyVisible;
  }

  struct PreparedTraversalNode {
    Entity styleEntity = entt::null;
    bool traverseChildren = false;
    bool selectSwitchChild = false;
    int layerDepth = 0;
    std::optional<ContextPaintServers> savedContextPaintServers;
  };

  Box2d localViewportClip(Entity treeEntity, const Box2d& bounds) const {
    // Layout reports viewport bounds before the viewBox mapping. Store them in the
    // viewport's own user space so each renderer can use its actual surface transform.
    const Transform2d viewportFromContent =
        treeEntity == registry_.ctx().get<SVGDocumentContext>().rootEntity
            ? clipViewportFromDocumentWorld_
            : LayoutSystem().getEntityContentFromEntityTransform(
                  EntityHandle(registry_, treeEntity));
    return viewportFromContent.determinant() != 0.0
               ? viewportFromContent.inverse().transformBox(bounds)
               : Box2d::FromXYWH(0, 0, 0, 0);
  }

  std::optional<Transform2d> tryResolveWorldFromEntityTransform(Entity treeEntity) const {
    const auto& absoluteTransformComponent =
        LayoutSystem().getAbsoluteTransformComponent(EntityHandle(registry_, treeEntity));
    if (!absoluteTransformComponent.valid ||
        (absoluteTransformComponent.worldIsCanvas && !canvasTransformValid_)) {
      return std::nullopt;
    }
    const Transform2d worldFromEntityTransform =
        absoluteTransformComponent.worldFromEntity * (absoluteTransformComponent.worldIsCanvas
                                                          ? canvasFromDocumentWorldTransform_
                                                          : Transform2d());
    if (!isFiniteClipTransform(worldFromEntityTransform)) {
      return std::nullopt;
    }
    return worldFromEntityTransform;
  }

  /// Returns true if \p treeEntity is the instance of a pattern or marker whose content another
  /// element uses. A `<feImage>` that names one draws the element itself, so \ref offscreenRoot_ is
  /// not set then.
  bool isReferencedPatternOrMarker(Entity treeEntity) const {
    return offscreenRoot_ != entt::null &&
           ReferencedPatternOrMarkerRoot(registry_, treeEntity) == offscreenRoot_;
  }

  /// Returns true if `display: none` keeps \p treeEntity and its content from being rendered. It
  /// does not for the content of a referenced pattern, marker, or `<mask>` instance root.
  bool isHiddenByDisplay(EntityHandle dataHandle, Entity treeEntity,
                         const PropertyRegistry& properties) const {
    if (properties.display.get().value() != Display::None) {
      return false;
    }
    const bool isMaskRoot = dataHandle.get<ElementTypeComponent>().type() == ElementType::Mask &&
                            IsInstanceRoot(registry_, treeEntity);
    return !isMaskRoot && !isReferencedPatternOrMarker(treeEntity);
  }

  /// Returns true if \p treeEntity is the instance of a resource element whose content another
  /// element uses. SVG 2 gives conditional processing attributes no effect on these.
  bool isReferencedResource(Entity treeEntity) const {
    if (treeEntity != offscreenRoot_) {
      return isReferencedPatternOrMarker(treeEntity);
    }
    const auto* shadow = registry_.try_get<ShadowEntityComponent>(treeEntity);
    const auto* type =
        registry_.try_get<ElementTypeComponent>(shadow ? shadow->lightEntity : treeEntity);
    return (type && type->type() == ElementType::Mask) || isReferencedPatternOrMarker(treeEntity);
  }

  /// Returns true if the `systemLanguage` and `requiredExtensions` tests of the element that
  /// \p treeEntity is, or is an instance of, pass.
  bool passesConditionalProcessing(Entity treeEntity) const {
    const auto* shadow = registry_.try_get<ShadowEntityComponent>(treeEntity);
    const auto* conditional = registry_.try_get<ConditionalProcessingComponent>(
        shadow ? shadow->lightEntity : treeEntity);
    return !conditional || EvaluateConditionalProcessing(*conditional, conditionalContext());
  }

  /// Instantiate one tree entity and retain only the state needed while its
  /// children are traversed. Keeping this large operation out of the recursive
  /// DFS bounds native/WASM call-frame usage on browsers with small stacks.
  // TODO(jwmcglynn): Since 'stroke' and 'fill' may reference the same tree, we need to create two
  // instances of it in the render tree.
  std::optional<ResolvedFilterEffect> resolveElementFilter(
      EntityHandle dataHandle, bool hasFilterEffect,
      const std::vector<FilterEffect>& filterEffects) {
    if (!hasFilterEffect || dataHandle.get<ElementTypeComponent>().type() == ElementType::Mask) {
      return std::nullopt;
    }
    return resolveFilter(dataHandle, filterEffects);
  }

  std::optional<PreparedTraversalNode> prepareTraversalNode(Entity treeEntity) {
    // Consumed by this entity alone. Offscreen subtrees (mask, pattern, and marker content) are
    // instantiated from inside this function through their own `traverseTree` call, and they are
    // not text spans of the element that pulled them in.
    const Entity textSpanRoot = std::exchange(currentTextSpanRoot_, entt::null);

    const auto* shadowEntityComponent = registry_.try_get<ShadowEntityComponent>(treeEntity);
    const Entity styleEntity = treeEntity;
    const EntityHandle dataHandle(
        registry_, shadowEntityComponent ? shadowEntityComponent->lightEntity : treeEntity);
    bool traverseChildren = true;
    std::optional<Box2d> clipRect;
    int layerDepth = 0;
    std::optional<ContextPaintServers> savedContextPaintServers;
    const EntityHandle geometryHandle =
        ShapeSystem::geometryHandle(EntityHandle(registry_, styleEntity));
    const bool isShape = geometryHandle.all_of<ComputedPathComponent>();

    if (!HasRenderableType(dataHandle)) {
      return std::nullopt;
    }

    // Conditional-processing attributes (requiredExtensions, systemLanguage) disable rendering of
    // the element and its entire subtree when they evaluate to false. Never-rendered elements that
    // are referenced (gradients, patterns, markers, masks, clip paths) are not affected.
    if (!passesConditionalProcessing(treeEntity) && !isReferencedResource(treeEntity)) {
      return std::nullopt;
    }

    // ShadowOnlyChildren elements (e.g., <mask>, <pattern>) don't render content in the light
    // tree - only when instantiated as shadow trees. Track this so we can skip mask/clippath
    // resolution on them (which would wastefully consume shadow tree entities needed by the
    // actual users of those masks).
    bool isShadowOnlyInLightTree = false;

    if (const auto* behavior = dataHandle.try_get<RenderingBehaviorComponent>()) {
      if (behavior->behavior == RenderingBehavior::Nonrenderable && !ignoreNonrenderable_) {
        return std::nullopt;
      } else if (behavior->behavior == RenderingBehavior::NoTraverseChildren) {
        traverseChildren = false;
      } else if (behavior->behavior == RenderingBehavior::ShadowOnlyChildren) {
        if (!IsInstanceRoot(registry_, treeEntity)) {
          traverseChildren = false;
          isShadowOnlyInLightTree = true;
        }
      }
    }

    const auto& styleComponent = registry_.get<ComputedStyleComponent>(styleEntity);
    const auto& properties = *styleComponent.properties();

    if (isHiddenByDisplay(dataHandle, treeEntity, properties)) {
      return std::nullopt;
    }

    if (IsSizedElementEmpty(registry_, treeEntity, dataHandle)) {
      return std::nullopt;
    }

    const std::optional<Transform2d> maybeWorldFromEntityTransform =
        tryResolveWorldFromEntityTransform(treeEntity);
    if (!maybeWorldFromEntityTransform.has_value()) {
      return std::nullopt;
    }
    const Transform2d& worldFromEntityTransform = *maybeWorldFromEntityTransform;

    if (auto maybeClipRect = LayoutSystem().clipRect(EntityHandle(registry_, treeEntity))) {
      const Overflow overflow = styleComponent.properties()->overflow.get().value();

      if (overflow != Overflow::Visible && overflow != Overflow::Auto) {
        ++layerDepth;
        clipRect = localViewportClip(treeEntity, *maybeClipRect);
      }
    }

    auto& instance = registry_.emplace<RenderingInstanceComponent>(styleEntity);
    instance.drawOrder = drawOrder_++;
    instance.feImageFragment = feImageFragment_;
    instance.worldFromEntityTransform = worldFromEntityTransform;

    instance.clipRect = clipRect;
    instance.dataEntity = dataHandle.entity();
    instance.textSpanRoot = textSpanRoot;

    if (verbose_) {
      std::cout << "Instantiating " << dataHandle.get<ElementTypeComponent>().type() << " ";

      if (const auto* idComponent = dataHandle.try_get<IdComponent>()) {
        std::cout << "id=" << idComponent->id() << " ";
      }

      std::cout << dataHandle.entity();
      if (instance.isShadow(registry_)) {
        std::cout << " (shadow " << styleEntity << ")";
      }

      std::cout << "\n";
    }

    // No-copy access to the stored effect list (avoids copying the vector on
    // every recompute). An unset/initial `filter` has no stored value and means
    // "no effects", so fall back to an empty list.
    static const std::vector<FilterEffect> kNoFilterEffects;
    const std::vector<FilterEffect>* storedFilter = properties.filter.getStoredValue();
    const std::vector<FilterEffect>& filterEffects =
        storedFilter != nullptr ? *storedFilter : kNoFilterEffects;
    const bool hasFilterEffect = !filterEffects.empty();

    if (properties.visibility.get().value() != Visibility::Visible) {
      instance.visible = hiddenInstancePaintsVisibleSpans(textSpanRoot, styleEntity, dataHandle);
    }

    instance.resolvedFilter = resolveElementFilter(dataHandle, hasFilterEffect, filterEffects);

    if (!isShadowOnlyInLightTree) {
      if (const ClipPath* clip = properties.clipPath.getStoredValue()) {
        instantiateClipPath(dataHandle, styleEntity, instance, *clip);
      }

      if (properties.hasMaskLayers()) {
        if (auto resolved = resolveMaskLayers(EntityHandle(registry_, styleEntity), properties);
            resolved.valid()) {
          instance.mask = std::move(resolved);
        }
      }
    }

    // Fill and stroke are resolved before markers so marker content can inherit them through
    // `context-fill` / `context-stroke` (SVG2): the shape referencing the marker is the context
    // element for the marker's content.
    const ShadowTreeComponent* shadowTree = dataHandle.try_get<ShadowTreeComponent>();
    const bool setsContextColors = shadowTree && shadowTree->setsContextColors;

    if (setsContextColors || (instance.visible && (geometryHandle.all_of<ComputedPathComponent>() ||
                                                   dataHandle.all_of<ComputedTextComponent>() ||
                                                   instance.textSpanRoot != entt::null))) {
      if (auto fill = properties.fill.get()) {
        instance.resolvedFill =
            resolvePaint(ShadowBranchType::OffscreenFill, dataHandle, fill.value(),
                         instance.worldFromEntityTransform, styleComponent.externalFill);
      }

      if (auto stroke = properties.stroke.get()) {
        instance.resolvedStroke =
            resolvePaint(ShadowBranchType::OffscreenStroke, dataHandle, stroke.value(),
                         instance.worldFromEntityTransform, styleComponent.externalStroke);
      }

      resolveSpanContextPaints(dataHandle, instance);

      // Save the current context paint servers if this is a shadow tree host.
      if (setsContextColors) {
        savedContextPaintServers = contextPaintServers_;
        contextPaintServers_.contextFill = instance.resolvedFill;
        contextPaintServers_.contextStroke = instance.resolvedStroke;
        contextPaintServers_.worldFromContextTransform = instance.worldFromEntityTransform;
        contextPaintServers_.contextBounds = computeSubtreeContextBounds(treeEntity);
        if (verbose_) {
          std::cout << "Context bounds for " << treeEntity << ": "
                    << contextPaintServers_.contextBounds << "\n";
        }
        contextPaintServers_.resolveAtDrawTime = false;
      }
    }

    if (isShape) {
      // The shape is the context element for its markers' content: expose the shape's resolved
      // paints (and bounding box) while the marker subtrees are instantiated.
      const ContextPaintServers savedForMarkers = contextPaintServers_;
      contextPaintServers_.contextFill = instance.resolvedFill;
      contextPaintServers_.contextStroke = instance.resolvedStroke;
      contextPaintServers_.worldFromContextTransform = instance.worldFromEntityTransform;
      contextPaintServers_.contextBounds =
          geometryHandle.get<ComputedPathComponent>().localBounds();
      contextPaintServers_.resolveAtDrawTime = true;

      const bool ownsMarkerResolutionSession = activeMarkerStack_.empty();
      if (ownsMarkerResolutionSession) {
        cyclicMarkerReferences_.clear();
      }

      if (properties.markerStart.get()) {
        if (auto resolved = resolveMarker(dataHandle, EntityHandle(registry_, styleEntity),
                                          properties.markerStart.get().value(),
                                          ShadowBranchType::OffscreenMarkerStart);
            resolved.valid()) {
          instance.markerStart = resolved;
        }
      }

      if (properties.markerMid.get()) {
        if (auto resolved = resolveMarker(dataHandle, EntityHandle(registry_, styleEntity),
                                          properties.markerMid.get().value(),
                                          ShadowBranchType::OffscreenMarkerMid);
            resolved.valid()) {
          instance.markerMid = resolved;
        }
      }

      if (properties.markerEnd.get()) {
        if (auto resolved = resolveMarker(dataHandle, EntityHandle(registry_, styleEntity),
                                          properties.markerEnd.get().value(),
                                          ShadowBranchType::OffscreenMarkerEnd);
            resolved.valid()) {
          instance.markerEnd = resolved;
        }
      }

      if (ownsMarkerResolutionSession) {
        cyclicMarkerReferences_.clear();
      }

      contextPaintServers_ = savedForMarkers;
    }

    // Create a new layer if opacity is less than 1 or if there is an effect that requires an
    // isolated group.
    if (properties.opacity.get().value() < 1.0) {
      instance.isolatedLayer = true;
      ++layerDepth;
    }

    if (instance.resolvedFilter) {
      instance.isolatedLayer = true;
      ++layerDepth;
    }

    if (instance.hasClipPath()) {
      instance.isolatedLayer = true;
      ++layerDepth;
    }

    if (instance.mask) {
      instance.isolatedLayer = true;
      layerDepth += 2;
    }

    if (properties.mixBlendMode.get().value() != MixBlendMode::Normal ||
        properties.isolation.get().value() == Isolation::Isolate) {
      instance.isolatedLayer = true;
      ++layerDepth;
    }

    lastRenderedEntity_ = styleEntity;

    return PreparedTraversalNode{
        .styleEntity = styleEntity,
        .traverseChildren = traverseChildren,
        .selectSwitchChild = dataHandle.get<ElementTypeComponent>().type() == ElementType::Switch,
        .layerDepth = layerDepth,
        .savedContextPaintServers = std::move(savedContextPaintServers),
    };
  }

#ifdef DONNER_TEXT_ENABLED
  /// True when this text content element declares an effect that needs its own rendering layer.
  bool textSpanDeclaresEffect(Entity entity) const {
    const auto* style = registry_.try_get<ComputedStyleComponent>(entity);
    if (!style || !style->properties()) {
      return false;
    }

    const auto& properties = *style->properties();
    const std::vector<FilterEffect>* filterEffects = properties.filter.getStoredValue();
    return properties.clipPath.getStoredValue() != nullptr || properties.hasMaskLayers() ||
           (filterEffects != nullptr && !filterEffects->empty());
  }

  /// True when two optional context remaps describe the exact same coordinate mapping.
  static bool SameContextRemap(const std::optional<PaintContextRemap>& lhs,
                               const std::optional<PaintContextRemap>& rhs) {
    if (!lhs.has_value() || !rhs.has_value()) {
      return !lhs.has_value() && !rhs.has_value();
    }
    return lhs->resolveAtDrawTime == rhs->resolveAtDrawTime &&
           lhs->seededFromStroke == rhs->seededFromStroke &&
           lhs->contextBounds == rhs->contextBounds &&
           lhs->entityFromContextTransform == rhs->entityFromContextTransform;
  }

  /// True when \p ownPaint and \p candidate stage the exact same pattern tile on this instance.
  static bool SameResolvedPattern(const ResolvedPaintServer& ownPaint,
                                  const PaintResolvedReference& candidate) {
    const auto* ownRef = std::get_if<PaintResolvedReference>(&ownPaint);
    if (ownRef == nullptr ||
        ownRef->reference.handle.entity() != candidate.reference.handle.entity() ||
        ownRef->subtreeInfo.has_value() != candidate.subtreeInfo.has_value()) {
      return false;
    }
    return SameContextRemap(ownRef->contextRemap, candidate.contextRemap);
  }

  /// True when \p ownPaint stages \p pattern directly (without a context remap).
  static bool OwnDirectPatternMatches(const ResolvedPaintServer& ownPaint, Entity pattern) {
    const auto* ownRef = std::get_if<PaintResolvedReference>(&ownPaint);
    return ownRef != nullptr && !ownRef->contextRemap.has_value() &&
           ownRef->reference.handle.entity() == pattern &&
           ownRef->reference.handle.all_of<ComputedPatternComponent>();
  }

  /// One walk over the text content a text-painting instance draws.
  struct TextSpanWalk {
    bool claimsEffectSpans = false;  ///< Give outermost effect spans their own instances.
    bool collectsPatterns = false;   ///< Record the patterns of the spans' own paint.
    ResolvedPaintServer ownFill = PaintServer::None();
    ResolvedPaintServer ownStroke = PaintServer::None();
    ResolvedPaintServer spanContextFill = PaintServer::None();
    ResolvedPaintServer spanContextStroke = PaintServer::None();
    std::vector<SpanPatternPaint> patterns;
    /// Sorted (pattern, source, kind) keys already in \ref patterns, so the walk stays bounded.
    std::vector<std::uint64_t> recorded;
    std::vector<Entity> effectSpans;
  };

  static bool InsertRecordedKey(std::vector<std::uint64_t>& recorded, std::uint64_t key) {
    const auto it = std::lower_bound(recorded.begin(), recorded.end(), key);
    if (it != recorded.end() && *it == key) {
      return false;
    }
    recorded.insert(it, key);
    return true;
  }

  /// Instantiates a span pattern's offscreen subtree from \p styleEntity first (for occurrence-only
  /// `<use>` styles), falling back to \p dataEntity when distinct (for marker shadow subtrees).
  std::optional<SubtreeInfo> instantiateSpanPatternSubtree(Entity styleEntity, Entity dataEntity,
                                                           ShadowBranchType branch) {
    if (auto subtree = instantiateOffscreenSubtree(EntityHandle(registry_, styleEntity), branch)) {
      return subtree;
    }
    if (styleEntity != dataEntity) {
      return instantiateOffscreenSubtree(EntityHandle(registry_, dataEntity), branch);
    }
    return std::nullopt;
  }

  /// Records a direct `url(#...)` pattern reference on a text span.
  void collectDirectSpanPattern(Entity styleEntity, Entity dataEntity, bool forStroke,
                                const PaintServer::ElementReference& elementRef,
                                TextSpanWalk& walk) {
    const auto resolved = elementRef.reference.resolve(registry_);
    if (!resolved || !IsValidPaintServer(resolved->handle) ||
        !resolved->handle.all_of<ComputedPatternComponent>()) {
      return;
    }
    const ResolvedPaintServer& ownPaint = forStroke ? walk.ownStroke : walk.ownFill;
    const Entity pattern = resolved->handle.entity();
    if (OwnDirectPatternMatches(ownPaint, pattern) ||
        walk.patterns.size() >= kMaxSpanPatternPaints ||
        !InsertRecordedKey(walk.recorded,
                           SpanPatternKey(pattern, forStroke, SpanPatternSource::OwnReference))) {
      return;
    }
    const ShadowBranchType branch =
        forStroke ? ShadowBranchType::OffscreenStroke : ShadowBranchType::OffscreenFill;
    walk.patterns.push_back(SpanPatternPaint{
        PaintResolvedReference{*resolved, elementRef.fallback,
                               instantiateSpanPatternSubtree(styleEntity, dataEntity, branch),
                               std::nullopt},
        forStroke, SpanPatternSource::OwnReference});
  }

  /// Records a `context-fill` or `context-stroke` pattern reference on a text span.
  void collectContextSpanPattern(bool forStroke, SpanPatternSource source,
                                 const ResolvedPaintServer& contextPaint, TextSpanWalk& walk) {
    const auto* contextRef = std::get_if<PaintResolvedReference>(&contextPaint);
    if (contextRef == nullptr || contextRef->reference.handle.registry() != &registry_ ||
        !contextRef->reference.handle.all_of<ComputedPatternComponent>()) {
      return;
    }
    const ResolvedPaintServer& ownPaint = forStroke ? walk.ownStroke : walk.ownFill;
    const Entity pattern = contextRef->reference.handle.entity();
    if (SameResolvedPattern(ownPaint, *contextRef) ||
        walk.patterns.size() >= kMaxSpanPatternPaints ||
        !InsertRecordedKey(walk.recorded, SpanPatternKey(pattern, forStroke, source))) {
      return;
    }
    walk.patterns.push_back(SpanPatternPaint{*contextRef, forStroke, source});
  }

  /// Records the pattern that \p styleEntity's own fill or stroke references (directly or via
  /// `context-fill` / `context-stroke`) in \p walk, and instantiates its tile content if needed,
  /// unless the instance's own paint or an earlier span of the walk already stages that exact
  /// pattern for the same kind of paint.
  void collectSpanPattern(Entity styleEntity, Entity dataEntity, bool forStroke,
                          TextSpanWalk& walk) {
    const auto* style = registry_.try_get<ComputedStyleComponent>(styleEntity);
    if (style == nullptr || !style->properties()) {
      return;
    }
    const std::optional<PaintServer> paint =
        StyleSystem::localPaintForInstantiation(*style, forStroke);
    if (!paint.has_value()) {
      return;
    }
    if (paint->is<PaintServer::ElementReference>()) {
      collectDirectSpanPattern(styleEntity, dataEntity, forStroke,
                               paint->get<PaintServer::ElementReference>(), walk);
      return;
    }
    if (paint->is<PaintServer::ContextFill>()) {
      collectContextSpanPattern(forStroke, SpanPatternSource::ContextFill, walk.spanContextFill,
                                walk);
      return;
    }
    if (paint->is<PaintServer::ContextStroke>()) {
      collectContextSpanPattern(forStroke, SpanPatternSource::ContextStroke, walk.spanContextStroke,
                                walk);
    }
  }

  /// Visit the text content below \p parent for \p walk. Content that the text system hides, by
  /// its own state or an ancestor's (\p parentHidden), paints no glyphs, so its paint records no
  /// pattern.
  void walkTextSpans(Entity parent, TextSpanWalk& walk, bool parentHidden = false) {
    for (Entity cur = registry_.get<donner::components::TreeComponent>(parent).firstChild();
         cur != entt::null;
         cur = registry_.get<donner::components::TreeComponent>(cur).nextSibling()) {
      if (walk.claimsEffectSpans && textSpanDeclaresEffect(cur)) {
        walk.effectSpans.push_back(cur);
        continue;
      }
      const auto* shadow = registry_.try_get<ShadowEntityComponent>(cur);
      const Entity dataCur = shadow != nullptr ? shadow->lightEntity : cur;
      bool hiddenByOccurrenceStyle = false;
      if (cur != dataCur) {
        if (const auto* style = registry_.try_get<ComputedStyleComponent>(cur);
            style != nullptr && style->properties()) {
          hiddenByOccurrenceStyle = style->properties()->display.get().value() == Display::None;
        }
      }
      const bool hidden =
          hiddenByOccurrenceStyle ||
          IsTextHidden(EntityHandle(registry_, dataCur), parentHidden, conditionalContext());
      if (walk.collectsPatterns && !hidden) {
        collectSpanPattern(cur, dataCur, /*forStroke=*/false, walk);
        collectSpanPattern(cur, dataCur, /*forStroke=*/true, walk);
      }
      walkTextSpans(cur, walk, hidden);
    }
  }

  /**
   * Walk the text content that the instance of \p treeEntity paints, once, when it paints text.
   *
   * A \ref xml_text element renders as a unit, so its descendants are never reached by the
   * ordinary traversal. For a \ref xml_text root in the light tree, each outermost \ref xml_tspan
   * or \ref xml_textPath that declares `clip-path`, `mask`, or `filter` gets its own rendering
   * instance, so the driver wraps that span's glyphs in the effect's layer. Recursion stops at
   * such a span: its instance paints the spans below it, and an effect nested inside another
   * span's effect would need nested layers, which the span instance does not provide yet.
   *
   * When the instance's paint is resolved, the walk also instantiates the tile content of each
   * distinct pattern that a span's own fill or stroke references other than the instance's own,
   * recorded in \ref RenderingInstanceComponent::spanPatternPaints. That content is instantiated
   * before the effect span instances, right after the instance's own paint content, which is the
   * order in which the driver renders the tiles. Text whose spans reference no other pattern
   * records nothing.
   *
   * @param treeEntity The entity just instantiated.
   */
  void traverseTextSpans(Entity treeEntity) {
    const auto* instance = registry_.try_get<RenderingInstanceComponent>(treeEntity);
    if (instance == nullptr) {
      return;
    }
    const EntityHandle dataHandle = instance->dataHandle(registry_);
    TextSpanWalk walk;
    walk.claimsEffectSpans = registry_.all_of<TextRootComponent>(treeEntity);
    if (!walk.claimsEffectSpans && instance->textSpanRoot == entt::null &&
        !dataHandle.all_of<ComputedTextComponent>()) {
      return;
    }
    walk.collectsPatterns = instance->visible;
    walk.ownFill = instance->resolvedFill;
    walk.ownStroke = instance->resolvedStroke;
    walk.spanContextFill = instance->spanContextFill;
    walk.spanContextStroke = instance->spanContextStroke;
    const Entity walkRoot =
        registry_.all_of<ShadowEntityComponent>(treeEntity) ? treeEntity : dataHandle.entity();
    walkTextSpans(walkRoot, walk);

    if (!walk.patterns.empty()) {
      registry_.get<RenderingInstanceComponent>(treeEntity).spanPatternPaints =
          std::move(walk.patterns);
    }
    for (const Entity span : walk.effectSpans) {
      if (isCancelled()) {
        break;
      }
      currentTextSpanRoot_ = treeEntity;
      traverseTree(span);
      currentTextSpanRoot_ = entt::null;
    }
  }
#endif

  /// Resolves fill and stroke paint servers for filtered elements (such as `<g>`) whose own
  /// geometry did not trigger paint resolution in `prepareTraversalNode`, so `FillPaint` and
  /// `StrokePaint` filter inputs have their resolved paints and pattern subtrees ready.
  void resolveFilterPaintInputsIfNeeded(Entity treeEntity, Entity styleEntity) {
    const auto& initialInstance = registry_.get<RenderingInstanceComponent>(styleEntity);
    if (!initialInstance.resolvedFilter.has_value()) {
      return;
    }
    const auto* shadowEntityComponent = registry_.try_get<ShadowEntityComponent>(treeEntity);
    const EntityHandle dataHandle(
        registry_, shadowEntityComponent ? shadowEntityComponent->lightEntity : treeEntity);
    const auto& styleComponent = registry_.get<ComputedStyleComponent>(styleEntity);
    const PropertyRegistry& properties = *styleComponent.properties();
    const Transform2d worldFromEntity = initialInstance.worldFromEntityTransform;

    if (std::holds_alternative<PaintServer::None>(initialInstance.resolvedFill)) {
      if (auto fill = properties.fill.get()) {
        ResolvedPaintServer resolved =
            resolvePaint(ShadowBranchType::OffscreenFill, dataHandle, fill.value(), worldFromEntity,
                         styleComponent.externalFill);
        registry_.get<RenderingInstanceComponent>(styleEntity).resolvedFill = std::move(resolved);
      }
    }
    if (std::holds_alternative<PaintServer::None>(
            registry_.get<RenderingInstanceComponent>(styleEntity).resolvedStroke)) {
      if (auto stroke = properties.stroke.get()) {
        ResolvedPaintServer resolved =
            resolvePaint(ShadowBranchType::OffscreenStroke, dataHandle, stroke.value(),
                         worldFromEntity, styleComponent.externalStroke);
        registry_.get<RenderingInstanceComponent>(styleEntity).resolvedStroke = std::move(resolved);
      }
    }
  }

  /**
   * Traverse a tree, instantiating each entity in the tree.
   *
   * @param treeEntity Current entity in the tree or shadow tree.
   * @param lastRenderedEntityIfSubtree Optional, entity of the last rendered element if this is a
   *   subtree.
   */
  bool tryStepIsolatedSpine(Entity treeEntity, std::optional<Entity> requiredChild = std::nullopt) {
    if (!onIsolatedSpine_ || isolatedSpineIndex_ + 1 >= isolatedSpine_.size() ||
        isolatedSpine_[isolatedSpineIndex_] != treeEntity) {
      return false;
    }
    const Entity nextOnSpine = isolatedSpine_[isolatedSpineIndex_ + 1];
    if (!isCancelled() && (!requiredChild.has_value() || *requiredChild == nextOnSpine)) {
      ++isolatedSpineIndex_;
      traverseTree(nextOnSpine);
    }
    return true;
  }

  void traverseChildren(Entity treeEntity, bool selectSwitchChild) {
    if (selectSwitchChild) {
      // <switch> ranks language matches up to the first unconditional child.
      const Entity selectedChild = this->selectSwitchChild(treeEntity);
      if (!tryStepIsolatedSpine(treeEntity, selectedChild) && selectedChild != entt::null) {
        traverseTree(selectedChild);
      }
      return;
    }
    if (tryStepIsolatedSpine(treeEntity)) {
      return;
    }
    const auto& tree = registry_.get<donner::components::TreeComponent>(treeEntity);
    for (auto cur = tree.firstChild(); cur != entt::null && !isCancelled();
         cur = registry_.get<donner::components::TreeComponent>(cur).nextSibling()) {
      traverseTree(cur);
    }
  }

  void finishTraversalNode(PreparedTraversalNode& prepared, Entity* lastRenderedEntityIfSubtree) {
    registry_.get<RenderingInstanceComponent>(prepared.styleEntity).subtreeLastEntity =
        lastRenderedEntity_;

    if (prepared.layerDepth > 0) {
      registry_.get<RenderingInstanceComponent>(prepared.styleEntity).subtreeInfo =
          SubtreeInfo{prepared.styleEntity, lastRenderedEntity_, prepared.layerDepth};
    }

    if (prepared.savedContextPaintServers) {
      contextPaintServers_ = std::move(prepared.savedContextPaintServers).value();
    }

    if (lastRenderedEntityIfSubtree) {
      *lastRenderedEntityIfSubtree = lastRenderedEntity_;
    }
  }

  void traverseTree(Entity treeEntity, Entity* lastRenderedEntityIfSubtree = nullptr) {
    if (isCancelled()) {
      return;
    }

    std::optional<PreparedTraversalNode> prepared = prepareTraversalNode(treeEntity);
    if (!prepared.has_value() || isCancelled()) {
      return;
    }
    resolveFilterPaintInputsIfNeeded(treeEntity, prepared->styleEntity);

#ifdef DONNER_TEXT_ENABLED
    if (isCancelled()) {
      return;
    }
    traverseTextSpans(treeEntity);
#endif

    if (prepared->traverseChildren) {
      traverseChildren(treeEntity, prepared->selectSwitchChild);
    }

    if (cancelled_) {
      return;
    }

    finishTraversalNode(*prepared, lastRenderedEntityIfSubtree);
  }

  /// Select the rendered child of a \ref xml_switch; see \ref SelectSwitchChild.
  /// @param switchEntity The `<switch>` element (or its shadow instance).
  Entity selectSwitchChild(Entity switchEntity) const {
    return SelectSwitchChild(registry_, switchEntity, conditionalContext());
  }

  /// Maximum nesting depth for acyclic `<clipPath>` reference chains (`clip-path="url(#...)"` on a
  /// `<clipPath>` element or its children). Matches `kMaximumOffscreenReferenceDepth` so deep
  /// chains fail closed before risking native stack exhaustion.
  static constexpr int kMaxClipPathDepth = 64;

  /// Maximum cumulative `<clipPath>` reference visits allowed while collecting a single element's
  /// clip path, preventing exponential fan-out across DAGs within `kMaxClipPathDepth`.
  static constexpr std::size_t kMaxClipPathVisits = 4096;

  using ClipTransformBounds = SharedClipPathsComponent::TransformBounds;

  struct ClipPathTraversalState {
    RecursionGuard& guard;
    std::size_t visitedReferences = 0;
    bool budgetExceeded = false;
  };

  struct BuiltClipPath {
    std::shared_ptr<const ComputedClipPathsComponent::ClipPathList> list;
    ClipTransformBounds transformBounds;
    int maxRelativeDepth = 0;
    bool cycleDetected = false;
  };

  struct NestedReferenceMapping {
    Transform2d parentFromNested;
    Transform2d parentFromEntity;
    bool resetsToRootSpace = false;
  };

  struct ClipPathCollection {
    std::vector<ComputedClipPathsComponent::ClipEntry>& entries;
    ClipPathTraversalState& state;
    Transform2d rootClipFromReference;
    Entity clipPathRoot = entt::null;
    ClipTransformBounds transformBounds;
    std::size_t flattenedCount = 0;
    int layer = 0;
    int depth = 0;
    int maxRelativeDepth = 0;
    bool useSharedLists = true;
    bool cycleDetected = false;
    bool hasAnyChildren = false;
    bool valid = true;
  };

  Transform2d clipPathFromEntityTransform(EntityHandle entity, Entity clipPathRoot) const {
    if (entity.entity() == clipPathRoot) {
      return Transform2d();
    }
    Transform2d clipPathFromEntity;
    Entity current = entity.entity();
    LayoutSystem layout;
    while (current != entt::null && current != clipPathRoot) {
      const EntityHandle handle(registry_, current);
      const Transform2d parentFromCurrent =
          current == entity.entity() ? layout.getEntityFromParentTransform(handle)
                                     : layout.getEntityContentFromParentTransform(handle);
      clipPathFromEntity = clipPathFromEntity * parentFromCurrent;
      const auto* tree = registry_.try_get<donner::components::TreeComponent>(current);
      if (!tree) {
        break;
      }
      current = tree->parent();
    }
    return clipPathFromEntity;
  }

  static bool isFiniteClipTransform(const Transform2d& clipFromEntity) {
    for (double value : clipFromEntity.data) {
      if (!std::isfinite(value)) {
        return false;
      }
    }
    return true;
  }

  static ClipTransformBounds measureClipTransformBounds(const Transform2d& parentFromSource) {
    const double row0 = std::abs(parentFromSource.data[0]) + std::abs(parentFromSource.data[1]);
    const double row1 = std::abs(parentFromSource.data[2]) + std::abs(parentFromSource.data[3]);
    const double col0 = std::abs(parentFromSource.data[0]) + std::abs(parentFromSource.data[2]);
    const double col1 = std::abs(parentFromSource.data[1]) + std::abs(parentFromSource.data[3]);
    return {
        .maxLinearNorm = std::max({row0, row1, col0, col1}),
        .maxTranslation =
            std::max(std::abs(parentFromSource.data[4]), std::abs(parentFromSource.data[5])),
    };
  }

  static ClipTransformBounds mergeClipTransformBounds(const ClipTransformBounds& lhs,
                                                      const ClipTransformBounds& rhs) {
    return {
        .maxLinearNorm = std::max(lhs.maxLinearNorm, rhs.maxLinearNorm),
        .maxTranslation = std::max(lhs.maxTranslation, rhs.maxTranslation),
    };
  }

  static bool isBoundedClipTransformNorms(const ClipTransformBounds& bounds, double ceiling) {
    return std::isfinite(bounds.maxLinearNorm) && std::isfinite(bounds.maxTranslation) &&
           bounds.maxLinearNorm <= ceiling && bounds.maxTranslation <= ceiling;
  }

  static std::optional<double> safeMultiplyBelowCeiling(double lhs, double rhs, double ceiling) {
    if (rhs > 1.0 && lhs > ceiling / rhs) {
      return std::nullopt;
    }
    return lhs * rhs;
  }

  static std::optional<ClipTransformBounds> composeClipTransformBounds(
      const ClipTransformBounds& innerBounds, const Transform2d& outerFromInner) {
    constexpr double kSafeCeiling = std::numeric_limits<double>::max() / 4.0;
    if (!isFiniteClipTransform(outerFromInner) ||
        !isBoundedClipTransformNorms(innerBounds, std::numeric_limits<double>::max())) {
      return std::nullopt;
    }
    const ClipTransformBounds outerBounds = measureClipTransformBounds(outerFromInner);
    if (!isBoundedClipTransformNorms(outerBounds, kSafeCeiling)) {
      return std::nullopt;
    }
    const auto composedLinear = safeMultiplyBelowCeiling(innerBounds.maxLinearNorm,
                                                         outerBounds.maxLinearNorm, kSafeCeiling);
    const auto scaledTranslation = safeMultiplyBelowCeiling(
        innerBounds.maxTranslation, outerBounds.maxLinearNorm, kSafeCeiling);
    if (!composedLinear || !scaledTranslation ||
        *scaledTranslation > kSafeCeiling - outerBounds.maxTranslation) {
      return std::nullopt;
    }
    return ClipTransformBounds{
        .maxLinearNorm = *composedLinear,
        .maxTranslation = *scaledTranslation + outerBounds.maxTranslation,
    };
  }

  static bool isFiniteNonemptyClipBox(const Box2d& box) {
    return std::isfinite(box.topLeft.x) && std::isfinite(box.topLeft.y) &&
           std::isfinite(box.width()) && std::isfinite(box.height()) && box.width() > 0.0 &&
           box.height() > 0.0;
  }

  static std::optional<NestedReferenceMapping> resolveNestedReferenceMapping(
      ClipPathUnits units, const ComputedPathComponent* clipPathData,
      const Transform2d& referenceFromEntity, const Transform2d& rootClipFromReference,
      const Transform2d& parentFromTargetClip) {
    const Transform2d rootClipFromEntity = referenceFromEntity * rootClipFromReference;
    if (units == ClipPathUnits::UserSpaceOnUse) {
      const Transform2d parentFromNested = parentFromTargetClip * rootClipFromEntity;
      if (!isFiniteClipTransform(rootClipFromEntity) || !isFiniteClipTransform(parentFromNested)) {
        return std::nullopt;
      }
      return NestedReferenceMapping{
          .parentFromNested = parentFromNested,
          .parentFromEntity = rootClipFromEntity,
          .resetsToRootSpace = false,
      };
    }

    // Container boxes are unmodeled here; retain their existing definition-space geometry.
    if (!clipPathData) {
      if (!isFiniteClipTransform(parentFromTargetClip)) {
        return std::nullopt;
      }
      return NestedReferenceMapping{
          .parentFromNested = parentFromTargetClip,
          .parentFromEntity = Transform2d(),
          .resetsToRootSpace = true,
      };
    }
    if (!isFiniteClipTransform(rootClipFromEntity)) {
      return std::nullopt;
    }
    const Box2d box = clipPathData->localBounds();
    if (!isFiniteNonemptyClipBox(box)) {
      return std::nullopt;
    }
    const Transform2d entityFromNormalized =
        Transform2d::Scale(box.size()) * Transform2d::Translate(box.topLeft);
    const Transform2d rootClipFromNormalized =
        entityFromNormalized * parentFromTargetClip * rootClipFromEntity;
    if (!isFiniteClipTransform(rootClipFromNormalized)) {
      return std::nullopt;
    }
    return NestedReferenceMapping{
        .parentFromNested = rootClipFromNormalized,
        .parentFromEntity = rootClipFromEntity,
        .resetsToRootSpace = false,
    };
  }

  Path basicShapeClipPath(EntityHandle entity, const ClipPath& clip) {
    if (const auto* circle = std::get_if<CircleClipPath>(&clip.value)) {
      return ShapeSystem().circleClipPath(entity, *circle, circleClipBudget_);
    }
    if (const auto* polygon = std::get_if<PolygonClipPath>(&clip.value)) {
      return ShapeSystem().polygonClipPath(entity, *polygon, circleClipBudget_);
    }
    if (const auto* inset = std::get_if<InsetClipPath>(&clip.value)) {
      return ShapeSystem().insetClipPath(entity, *inset, circleClipBudget_);
    }
    if (const auto* path = std::get_if<PathClipPath>(&clip.value)) {
      return ShapeSystem().pathClipPath(entity, *path, circleClipBudget_);
    }
    if (const auto* geometryBox = std::get_if<GeometryBoxClipPath>(&clip.value)) {
      return ShapeSystem().geometryBoxClipPath(entity, *geometryBox, circleClipBudget_);
    }
    return ShapeSystem().ellipseClipPath(entity, std::get<EllipseClipPath>(clip.value),
                                         circleClipBudget_);
  }

  void appendClipShapeEntry(std::shared_ptr<const Path> path, const Transform2d& rootClipFromEntity,
                            ClipRule clipRule, bool hasOwnClipRule, int layer,
                            ClipPathCollection& collection) {
    if (collection.flattenedCount == std::numeric_limits<std::size_t>::max()) {
      collection.valid = false;
      return;
    }
    collection.entries.emplace_back(ComputedClipPathsComponent::ClipPath{
        std::move(path), rootClipFromEntity, clipRule, hasOwnClipRule, layer});
    ++collection.flattenedCount;
    collection.transformBounds = mergeClipTransformBounds(
        collection.transformBounds, measureClipTransformBounds(rootClipFromEntity));
  }

  bool tryAttachSharedNestedClip(const BuiltClipPath& child, const NestedReferenceMapping& mapping,
                                 ClipPathCollection& collection) {
    if (!child.list || collection.flattenedCount >
                           std::numeric_limits<std::size_t>::max() - child.list->flattenedCount) {
      return false;
    }
    if (!mapping.resetsToRootSpace) {
      const auto composed =
          composeClipTransformBounds(child.transformBounds, mapping.parentFromNested);
      const auto entityCheck =
          composeClipTransformBounds(ClipTransformBounds{}, mapping.parentFromEntity);
      if (!composed || !entityCheck) {
        return false;
      }
      collection.transformBounds = mergeClipTransformBounds(collection.transformBounds, *composed);
      collection.transformBounds =
          mergeClipTransformBounds(collection.transformBounds, *entityCheck);
    }
    collection.flattenedCount += child.list->flattenedCount;
    collection.entries.emplace_back(ComputedClipPathsComponent::NestedClipPath{
        .list = child.list,
        .parentFromNested = mapping.parentFromNested,
        .layerOffset = collection.layer + 1,
        .resetsToRootSpace = mapping.resetsToRootSpace,
    });
    return true;
  }

  bool collectUnsharedClipPath(EntityHandle clipPathHandle, const Transform2d& rootClipFromNested,
                               int nestedLayer, int nestedDepth, ClipPathCollection& parent) {
    if (nestedDepth >= kMaxClipPathDepth || parent.state.visitedReferences >= kMaxClipPathVisits) {
      parent.state.budgetExceeded = true;
      return false;
    }
    ++parent.state.visitedReferences;
    ClipPathCollection unshared{parent.entries, parent.state, rootClipFromNested};
    unshared.transformBounds = parent.transformBounds;
    unshared.flattenedCount = parent.flattenedCount;
    unshared.layer = nestedLayer;
    unshared.depth = nestedDepth;
    unshared.useSharedLists = false;
    const bool valid = populateClipPathCollection(clipPathHandle, nestedLayer, unshared);
    parent.cycleDetected = parent.cycleDetected || unshared.cycleDetected;
    parent.maxRelativeDepth = std::max(parent.maxRelativeDepth, 1 + unshared.maxRelativeDepth);
    if (valid) {
      parent.flattenedCount = unshared.flattenedCount;
      parent.transformBounds = unshared.transformBounds;
    }
    return valid;
  }

  bool collectNestedClipReference(EntityHandle targetClipPath,
                                  const NestedReferenceMapping& mapping,
                                  ClipPathCollection& collection) {
    const auto guardEntry = collection.state.guard.scoped(targetClipPath);
    if (!collection.useSharedLists) {
      return collectUnsharedClipPath(targetClipPath, mapping.parentFromNested, collection.layer + 1,
                                     collection.depth + 1, collection);
    }
    const std::size_t savedVisits = collection.state.visitedReferences;
    const BuiltClipPath child =
        buildOrReuseSharedClipPath(targetClipPath, collection.state, collection.depth + 1);
    collection.cycleDetected = collection.cycleDetected || child.cycleDetected;
    collection.maxRelativeDepth = std::max(collection.maxRelativeDepth, 1 + child.maxRelativeDepth);
    if (collection.state.budgetExceeded || !child.list) {
      return false;
    }
    if (tryAttachSharedNestedClip(child, mapping, collection)) {
      return true;
    }
    collection.state.visitedReferences = savedVisits;
    return collectUnsharedClipPath(targetClipPath, mapping.parentFromNested, collection.layer + 1,
                                   collection.depth + 1, collection);
  }

  std::optional<NestedReferenceMapping> resolveTargetNestedMapping(
      const ResolvedClipPath& resolved, const ComputedPathComponent* clipPathData,
      const Transform2d& referenceFromEntity, const Transform2d& rootClipFromReference) {
    const auto& targetClipAbsTransform =
        LayoutSystem().getAbsoluteTransformComponent(resolved.reference.handle);
    if (!targetClipAbsTransform.valid) {
      return std::nullopt;
    }
    return resolveNestedReferenceMapping(resolved.units, clipPathData, referenceFromEntity,
                                         rootClipFromReference,
                                         targetClipAbsTransform.worldFromEntity);
  }

  bool collectNestedClipForEntity(EntityHandle entity, const ComputedPathComponent* clipPathData,
                                  ClipPathCollection& collection) {
    const auto& absoluteTransform = LayoutSystem().getAbsoluteTransformComponent(entity);
    if (!absoluteTransform.valid) {
      return false;
    }
    const auto* computedStyle = entity.try_get<ComputedStyleComponent>();
    const ClipPath* clip =
        computedStyle ? computedStyle->properties()->clipPath.getStoredValue() : nullptr;
    if (!clip) {
      return true;
    }
    const Transform2d referenceFromEntity =
        clipPathFromEntityTransform(entity, collection.clipPathRoot);
    if (!std::holds_alternative<Reference>(clip->value)) {
      const Transform2d rootClipFromEntity = referenceFromEntity * collection.rootClipFromReference;
      if (!isFiniteClipTransform(rootClipFromEntity)) {
        return false;
      }
      appendClipShapeEntry(std::make_shared<const Path>(basicShapeClipPath(entity, *clip)),
                           rootClipFromEntity, clip->clipRule(), true, collection.layer + 1,
                           collection);
      return collection.valid;
    }
    const ResolvedClipPath resolved = resolveClipPath(entity, *clip);
    if (!resolved.valid()) {
      return true;
    }
    if (collection.state.guard.hasRecursion(resolved.reference.handle)) {
      collection.cycleDetected = true;
      return true;
    }
    if (collection.depth + 1 >= kMaxClipPathDepth ||
        collection.state.visitedReferences >= kMaxClipPathVisits) {
      collection.maxRelativeDepth = std::max(collection.maxRelativeDepth, 1);
      collection.state.budgetExceeded = true;
      return false;
    }

    const auto mapping = resolveTargetNestedMapping(resolved, clipPathData, referenceFromEntity,
                                                    collection.rootClipFromReference);
    if (!mapping) {
      return false;
    }
    return collectNestedClipReference(resolved.reference.handle, *mapping, collection);
  }

  static bool clipChildIsVisible(const PropertyRegistry& style, bool enforceVisibility) {
    return !enforceVisibility || (style.visibility.get().value() == Visibility::Visible &&
                                  style.display.get().value() != Display::None);
  }

  void recordClipFontDependencies(EntityHandle dataEntity) {
#ifdef DONNER_TEXT_ENABLED
    if (const auto* dependencies = dataEntity.try_get<FontMetricDependenciesComponent>()) {
      if (auto* manager = registry_.ctx().find<FontManager>()) {
        manager->recordDependencies(dependencies->fontDependencies);
      }
    }
#else
    (void)dataEntity;
#endif
  }

  /// Returns the shared clip geometry of \p owner, building it with \p build on first use. Every
  /// clip record built from the same clip child references these paths instead of owning a copy.
  /// The faces consulted by the build are recorded again for each later reuse, so every element
  /// clipped by shared text depends on its fonts.
  template <typename Build>
  const std::vector<std::shared_ptr<const Path>>& sharedClipGeometry(EntityHandle owner,
                                                                     Build build) {
    auto& shared = owner.get_or_emplace<SharedClipGeometryComponent>();
#ifdef DONNER_TEXT_ENABLED
    auto* fontManager = registry_.ctx().find<FontManager>();
    if (!shared.built) {
      std::optional<FontManager::DependencyCapture> capture;
      if (fontManager) {
        capture.emplace(*fontManager, shared.fontDependencies);
      }
      build(shared.paths);
      shared.built = true;
    } else if (fontManager) {
      fontManager->recordDependencies(shared.fontDependencies);
    }
#else
    if (!shared.built) {
      build(shared.paths);
      shared.built = true;
    }
#endif
    return shared.paths;
  }

  void appendClipGeometry(const ComputedPathComponent* clipPathData, EntityHandle dataEntity,
                          EntityHandle textEntity, EntityHandle instanceEntity,
                          const Transform2d& rootClipFromEntity, ClipRule clipRule,
                          ClipPathCollection& collection) {
    if (!isFiniteClipTransform(rootClipFromEntity)) {
      collection.valid = false;
      return;
    }
    if (clipPathData) {
      recordClipFontDependencies(dataEntity);
      if (instanceEntity.entity() != dataEntity.entity()) {
        recordClipFontDependencies(instanceEntity);
      }
      const auto& shared =
          sharedClipGeometry(dataEntity, [&](std::vector<std::shared_ptr<const Path>>& paths) {
            paths.push_back(std::make_shared<const Path>(clipPathData->spline));
          });
      appendClipShapeEntry(shared.front(), rootClipFromEntity, clipRule, false, collection.layer,
                           collection);
    }
#ifdef DONNER_TEXT_ENABLED
    else if (auto* textEngine = registry_.ctx().find<TextEngine>()) {
      const auto& shared =
          sharedClipGeometry(textEntity, [&](std::vector<std::shared_ptr<const Path>>& paths) {
            for (Path& glyphPath : textEngine->computedClipGlyphPaths(textEntity)) {
              if (!glyphPath.empty()) {
                paths.push_back(std::make_shared<const Path>(std::move(glyphPath)));
              }
            }
          });
      for (const std::shared_ptr<const Path>& glyphPath : shared) {
        appendClipShapeEntry(glyphPath, rootClipFromEntity, clipRule, false, collection.layer,
                             collection);
      }
    }
#else
    (void)textEntity;
#endif
  }

  void appendClipPathFromEntity(EntityHandle entity, bool enforceVisibility,
                                ClipPathCollection& collection) {
    if (!collection.valid) {
      return;
    }
    const auto& absoluteTransform = LayoutSystem().getAbsoluteTransformComponent(entity);
    if (!absoluteTransform.valid) {
      collection.valid = false;
      return;
    }
    const auto geometry = PrepareClipGeometry(entity, enforceVisibility);
    if (!geometry) {
      return;
    }
    const auto& [dataEntity, textEntity, clipPathData, computedStyle, isTextClipChild] = *geometry;
    const auto& style = *computedStyle->properties();
    // Keep text glyphs separate for evenodd; reject nested clips until layers preserve groups.
    if (isTextClipChild && style.clipPath.getStoredValue()) {
      collection.valid = false;
      return;
    }
    if (!collectNestedClipForEntity(entity, clipPathData, collection)) {
      collection.valid = false;
      return;
    }
    collection.hasAnyChildren = true;
    const Transform2d referenceFromEntity =
        clipPathFromEntityTransform(entity, collection.clipPathRoot);
    const Transform2d rootClipFromEntity = referenceFromEntity * collection.rootClipFromReference;
    appendClipGeometry(clipPathData, dataEntity, textEntity, entity, rootClipFromEntity,
                       style.clipRule.get().value_or(ClipRule::NonZero), collection);
  }

  void appendClipChildGeometryAndUse(EntityHandle child, ClipPathCollection& collection) {
    if (!passesConditionalProcessing(child.entity())) {
      return;
    }
    appendClipPathFromEntity(child, true, collection);
    const auto* type = child.try_get<ElementTypeComponent>();
    if (!type || type->type() != ElementType::Use) {
      return;
    }
    const auto* useStyle = child.try_get<ComputedStyleComponent>();
    if (!useStyle || !clipChildIsVisible(*useStyle->properties(), true)) {
      return;
    }
    const auto* shadow = child.try_get<ComputedShadowTreeComponent>();
    if (shadow && shadow->mainBranch) {
      const Entity shadowRoot = shadow->mainBranch->shadowRoot();
      if (shadowRoot != entt::null && passesConditionalProcessing(shadowRoot)) {
        appendClipPathFromEntity(EntityHandle(registry_, shadowRoot), true, collection);
      }
    }
  }

  void appendClipChildAndUse(EntityHandle child, ClipPathCollection& collection) {
    if (!collection.valid) {
      return;
    }
    const std::size_t entryCount = collection.entries.size();
    const std::size_t savedFlattenedCount = collection.flattenedCount;
    const ClipTransformBounds savedTransformBounds = collection.transformBounds;
    const bool hadChildren = collection.hasAnyChildren;
    appendClipChildGeometryAndUse(child, collection);
    if (!collection.valid) {
      collection.entries.erase(collection.entries.begin() + entryCount, collection.entries.end());
      collection.flattenedCount = savedFlattenedCount;
      collection.transformBounds = savedTransformBounds;
      collection.hasAnyChildren = hadChildren;
      if (!collection.state.budgetExceeded) {
        collection.valid = true;
      }
    }
  }

  bool populateClipPathCollection(EntityHandle clipPathHandle, int baseLayer,
                                  ClipPathCollection& collection) {
    const std::size_t entryBegin = collection.entries.size();
    const std::size_t flattenedBegin = collection.flattenedCount;
    const Entity savedClipPathRoot = collection.clipPathRoot;
    collection.clipPathRoot = clipPathHandle.entity();
    collection.layer = baseLayer;
    collection.valid = collectNestedClipForEntity(clipPathHandle, nullptr, collection);
    const std::size_t childFlattenedBegin = collection.flattenedCount;
    const bool hasGroupClip = collection.entries.size() != entryBegin;
    if (hasGroupClip) {
      collection.layer = baseLayer + 1;
    }
    donner::components::ForAllChildren(
        clipPathHandle, [&](EntityHandle child) { appendClipChildAndUse(child, collection); });
    collection.clipPathRoot = savedClipPathRoot;
    const bool valid =
        collection.valid && !collection.state.budgetExceeded && collection.hasAnyChildren;
    if (!valid) {
      collection.entries.erase(collection.entries.begin() + entryBegin, collection.entries.end());
      collection.flattenedCount = flattenedBegin;
      return false;
    }
    if (hasGroupClip) {
      if (collection.flattenedCount == std::numeric_limits<std::size_t>::max()) {
        collection.entries.erase(collection.entries.begin() + entryBegin, collection.entries.end());
        collection.flattenedCount = flattenedBegin;
        return false;
      }
      collection.entries.emplace_back(ComputedClipPathsComponent::ClipPath{
          emptyClipGeometry_, Transform2d{}, ClipRule::NonZero, false, baseLayer,
          collection.flattenedCount - childFlattenedBegin});
      ++collection.flattenedCount;
    }
    return true;
  }

  void recordSharedClipFonts(std::span<const FontFaceDependency> dependencies) {
#ifdef DONNER_TEXT_ENABLED
    if (auto* fontManager = registry_.ctx().find<FontManager>()) {
      fontManager->recordDependencies(dependencies);
    }
#else
    (void)dependencies;
#endif
  }

  void cacheBuiltClipPath(
      SharedClipPathsComponent& shared,
      const std::shared_ptr<const ComputedClipPathsComponent::ClipPathList>& builtList,
      std::vector<FontFaceDependency>&& capturedFonts, const ClipPathCollection& collection,
      std::size_t visitsBefore) {
    if (!collection.state.budgetExceeded && !collection.cycleDetected) {
      shared.list = builtList;
      shared.fontDependencies = std::move(capturedFonts);
      shared.maxRelativeDepth = collection.maxRelativeDepth;
      shared.visitCount = collection.state.visitedReferences - visitsBefore;
      shared.transformBounds = collection.transformBounds;
      shared.built = true;
      return;
    }
    if (collection.depth != 0 || visitsBefore != 0) {
      return;
    }
    if (collection.state.budgetExceeded && !collection.cycleDetected) {
      shared.list = nullptr;
      shared.maxRelativeDepth = kMaxClipPathDepth;
      shared.visitCount = collection.state.visitedReferences - visitsBefore;
      shared.built = true;
    } else if (!collection.state.budgetExceeded && collection.cycleDetected) {
      shared.topLevelCyclicList = builtList;
      shared.topLevelCyclicFontDependencies = std::move(capturedFonts);
      shared.topLevelCyclicBuilt = true;
    }
  }

  std::optional<BuiltClipPath> tryReuseCachedClipPath(const SharedClipPathsComponent& shared,
                                                      ClipPathTraversalState& state, int depth) {
    if (shared.built) {
      if (depth + shared.maxRelativeDepth >= kMaxClipPathDepth ||
          state.visitedReferences + shared.visitCount > kMaxClipPathVisits) {
        state.budgetExceeded = true;
        return BuiltClipPath{.maxRelativeDepth = shared.maxRelativeDepth};
      }
      state.visitedReferences += shared.visitCount;
      recordSharedClipFonts(shared.fontDependencies);
      return BuiltClipPath{
          .list = shared.list,
          .transformBounds = shared.transformBounds,
          .maxRelativeDepth = shared.maxRelativeDepth,
          .cycleDetected = false,
      };
    }
    if (depth == 0 && state.visitedReferences == 0 && shared.topLevelCyclicBuilt) {
      ++state.visitedReferences;
      recordSharedClipFonts(shared.topLevelCyclicFontDependencies);
      return BuiltClipPath{.list = shared.topLevelCyclicList, .cycleDetected = true};
    }
    return std::nullopt;
  }

  BuiltClipPath buildOrReuseSharedClipPath(EntityHandle clipPathHandle,
                                           ClipPathTraversalState& state, int depth) {
    if (depth >= kMaxClipPathDepth || state.visitedReferences >= kMaxClipPathVisits) {
      state.budgetExceeded = true;
      return {};
    }

    auto& shared = clipPathHandle.get_or_emplace<SharedClipPathsComponent>();
    if (const auto cached = tryReuseCachedClipPath(shared, state, depth)) {
      return *cached;
    }

    const std::size_t visitsBefore = state.visitedReferences;
    ++state.visitedReferences;

    std::vector<FontFaceDependency> capturedFonts;
#ifdef DONNER_TEXT_ENABLED
    std::optional<FontManager::DependencyCapture> capture;
    if (auto* fontManager = registry_.ctx().find<FontManager>()) {
      capture.emplace(*fontManager, capturedFonts);
    }
#endif

    std::vector<ComputedClipPathsComponent::ClipEntry> entries;
    ClipPathCollection collection{entries, state, Transform2d()};
    collection.depth = depth;
    const bool valid = populateClipPathCollection(clipPathHandle, /*baseLayer=*/0, collection);

#ifdef DONNER_TEXT_ENABLED
    if (!valid) {
      capturedFonts.clear();
    }
    capture.reset();
#endif

    std::shared_ptr<const ComputedClipPathsComponent::ClipPathList> builtList;
    if (valid) {
      auto list = std::make_shared<ComputedClipPathsComponent::ClipPathList>();
      list->entries = std::move(entries);
      list->flattenedCount = collection.flattenedCount;
      builtList = std::move(list);
    }

    cacheBuiltClipPath(shared, builtList, std::move(capturedFonts), collection, visitsBefore);
    return {
        .list = std::move(builtList),
        .transformBounds = collection.transformBounds,
        .maxRelativeDepth = collection.maxRelativeDepth,
        .cycleDetected = collection.cycleDetected,
    };
  }

  std::optional<SubtreeInfo> instantiateOffscreenSubtree(EntityHandle shadowHostHandle,
                                                         ShadowBranchType branchType,
                                                         Entity targetEntity = entt::null) {
    const auto* computedShadowTree = shadowHostHandle.try_get<ComputedShadowTreeComponent>();
    if (!computedShadowTree) {
      // If there's not a shadow tree, there is no offscreen subtree.  This is a gradient and not a
      // <pattern>.
      return std::nullopt;
    }

    const std::optional<size_t> maybeShadowIndex =
        targetEntity != entt::null
            ? computedShadowTree->findOffscreenShadow(branchType, targetEntity)
            : computedShadowTree->findOffscreenShadow(branchType);
    if (!maybeShadowIndex) {
      // Theres no subtree here.
      return std::nullopt;
    }

    Entity firstEntity = computedShadowTree->offscreenShadowRoot(maybeShadowIndex.value());

    // If this subtree was already traversed (e.g., multiple shadow entities sharing the same
    // light entity's offscreen branch, or an earlier render of the tree), reuse it to avoid
    // re-traversal and assertion failures from duplicate RenderingInstanceComponent emplacement.
    // Mask recursion is detected at a higher level by activeMaskElements_ in resolveMask().
    if (const auto* root = registry_.try_get<RenderingInstanceComponent>(firstEntity)) {
      const Entity lastEntity = root->subtreeLastEntity;
      return SubtreeInfo{firstEntity, lastEntity != entt::null ? lastEntity : firstEntity, 0};
    }

    const Entity savedOffscreenRoot = std::exchange(offscreenRoot_, firstEntity);
    const bool savedOnIsolatedSpine = std::exchange(onIsolatedSpine_, false);
    const Entity savedLastRenderedEntity = lastRenderedEntity_;
    Entity lastEntity = entt::null;
    traverseTree(firstEntity, &lastEntity);
    onIsolatedSpine_ = savedOnIsolatedSpine;
    offscreenRoot_ = savedOffscreenRoot;
    // Only the element that uses this content draws it, so it never ends the tree of that element.
    lastRenderedEntity_ = savedLastRenderedEntity;

    if (lastEntity != entt::null) {
      return SubtreeInfo{firstEntity, lastEntity, 0};
    } else {
      // This could happen if the subtree has no nodes.
      return std::nullopt;
    }
  }

  ResolvedPaintServer resolveExternalHostPaint(ShadowBranchType branchType) {
    const ResolvedPaintServer resolved =
        StyleSystem::externalHostPaint(registry_, branchType == ShadowBranchType::OffscreenStroke);
    if (const auto* reference = std::get_if<PaintResolvedReference>(&resolved);
        reference && reference->reference.handle.all_of<ComputedPatternComponent>()) {
      StyleSystem::rejectExternalHostResource(registry_);
      if (reference->fallback) {
        return PaintServer::Solid(*reference->fallback);
      }
      return PaintServer::None();
    }
    return resolved;
  }

  /// Records on a text instance the paints that `context-fill` and `context-stroke` take in its
  /// spans: the current context element's paints, resolved like the text's own context paint.
  void resolveSpanContextPaints(EntityHandle dataHandle, RenderingInstanceComponent& instance) {
    if (!dataHandle.all_of<ComputedTextComponent>() && instance.textSpanRoot == entt::null) {
      return;
    }
    instance.spanContextFill =
        resolvePaint(ShadowBranchType::OffscreenFill, dataHandle,
                     PaintServer(PaintServer::ContextFill()), instance.worldFromEntityTransform);
    instance.spanContextStroke =
        resolvePaint(ShadowBranchType::OffscreenStroke, dataHandle,
                     PaintServer(PaintServer::ContextStroke()), instance.worldFromEntityTransform);
  }

  ResolvedPaintServer resolvePatternReference(ShadowBranchType branchType, EntityHandle dataHandle,
                                              const PaintServer::ElementReference& ref,
                                              const ResolvedReference& resolvedRef) {
    const Entity patternElement = resolvedRef.handle.entity();
    if (activePatternElements_.count(patternElement) ||
        activeOffscreenReferenceDepth() >= kMaximumOffscreenReferenceDepth) {
      return ref.fallback ? ResolvedPaintServer(PaintServer::Solid(ref.fallback.value()))
                          : ResolvedPaintServer(PaintServer::None());
    }
    activePatternElements_.insert(patternElement);
    auto subtree = instantiateOffscreenSubtree(dataHandle, branchType);
    activePatternElements_.erase(patternElement);
    return PaintResolvedReference{resolvedRef, ref.fallback, std::move(subtree), std::nullopt};
  }

  ResolvedPaintServer resolvePaint(ShadowBranchType branchType, EntityHandle dataHandle,
                                   const PaintServer& paint, const Transform2d& worldFromEntity,
                                   bool externalHost = false) {
    if (externalHost) {
      return resolveExternalHostPaint(branchType);
    }
    if (paint.is<PaintServer::Solid>()) {
      return paint.get<PaintServer::Solid>();
    }
    if (paint.is<PaintServer::ElementReference>()) {
      const PaintServer::ElementReference& ref = paint.get<PaintServer::ElementReference>();
      if (auto resolvedRef = ref.reference.resolve(*dataHandle.registry());
          resolvedRef && IsValidPaintServer(resolvedRef->handle)) {
        if (resolvedRef->handle.all_of<ComputedPatternComponent>()) {
          return resolvePatternReference(branchType, dataHandle, ref, resolvedRef.value());
        }
        return PaintResolvedReference{resolvedRef.value(), ref.fallback,
                                      instantiateOffscreenSubtree(dataHandle, branchType),
                                      std::nullopt};
      }
      return ref.fallback ? ResolvedPaintServer(PaintServer::Solid(ref.fallback.value()))
                          : ResolvedPaintServer(PaintServer::None());
    }
    if (paint.is<PaintServer::ContextFill>()) {
      return resolveContextPaint(contextPaintServers_.contextFill, /*seededFromStroke=*/false,
                                 worldFromEntity);
    }
    if (paint.is<PaintServer::ContextStroke>()) {
      return resolveContextPaint(contextPaintServers_.contextStroke, /*seededFromStroke=*/true,
                                 worldFromEntity);
    }
    return PaintServer::None();
  }

  /**
   * Substitute a `context-fill` / `context-stroke` paint with the context element's resolved
   * paint. Solid colors and `none` pass through unchanged; gradient/pattern references are
   * augmented with a \ref PaintContextRemap so the renderer evaluates them in the context
   * element's space (objectBoundingBox units against the context bounding box, coordinates
   * remapped from the context element's user space into the consuming entity's space).
   *
   * @param storedPaint The context element's resolved paint.
   * @param seededFromStroke True if this paint came from the context element's stroke (used for
   *   draw-time resolution of marker contexts).
   * @param worldFromEntity The consuming entity's world transform, in the same tree-world as
   *   \ref ContextPaintServers::worldFromContextTransform.
   */
  /// Rejects a pattern reference belonging to another document's registry (external `<use>`),
  /// matching \ref resolveExternalHostPaint.
  ResolvedPaintServer rejectCrossRegistryPattern(const PaintResolvedReference& ref) {
    StyleSystem::rejectExternalHostResource(registry_);
    if (ref.fallback) {
      return PaintServer::Solid(*ref.fallback);
    }
    return PaintServer::None();
  }

  ResolvedPaintServer resolveContextPaint(const ResolvedPaintServer& storedPaint,
                                          bool seededFromStroke,
                                          const Transform2d& worldFromEntity) {
    const auto* ref = std::get_if<PaintResolvedReference>(&storedPaint);
    if (!ref) {
      return storedPaint;
    }
    if (ref->reference.handle.registry() != &registry_ &&
        ref->reference.handle.all_of<ComputedPatternComponent>()) {
      return rejectCrossRegistryPattern(*ref);
    }

    PaintResolvedReference augmented = *ref;
    if (augmented.contextRemap && augmented.contextRemap->resolveAtDrawTime) {
      // The stored paint is already tied to a draw-time marker context; the renderer driver
      // chains through intermediate hops at draw time, so keep the stored remap unchanged.
      return augmented;
    }

    if (contextPaintServers_.resolveAtDrawTime) {
      // Marker context: the consuming entity lives in the marker's offscreen space, which is
      // placed per path vertex at draw time - the driver computes the concrete transform then.
      // Preserve the original context bounds if the stored paint was itself inherited.
      const Box2d contextBounds = augmented.contextRemap ? augmented.contextRemap->contextBounds
                                                         : contextPaintServers_.contextBounds;
      augmented.contextRemap = PaintContextRemap{contextBounds, Transform2d(),
                                                 /*resolveAtDrawTime=*/true, seededFromStroke};
    } else {
      // Same-world (<use>) context: the transform is fully determined at instantiation time.
      const Transform2d entityFromContextTransform =
          contextPaintServers_.worldFromContextTransform * worldFromEntity.inverse();
      if (augmented.contextRemap) {
        // The stored paint was itself inherited from an outer context: keep the original context
        // bounds and extend the chain originalContext -> contextElement -> thisEntity.
        augmented.contextRemap->entityFromContextTransform =
            augmented.contextRemap->entityFromContextTransform * entityFromContextTransform;
      } else {
        augmented.contextRemap =
            PaintContextRemap{contextPaintServers_.contextBounds, entityFromContextTransform,
                              /*resolveAtDrawTime=*/false, /*seededFromStroke=*/false};
      }
    }

    return augmented;
  }

  /**
   * Compute the bounding box of a shadow-tree host's content in the host's local space, used as
   * the context bounding box for `context-fill` / `context-stroke` paints with
   * `objectBoundingBox` units.
   *
   * Accumulates bottom-up: each element's box is the union of its own tight path bounds and its
   * children's boxes mapped through the child transforms, taking an axis-aligned bounding box at
   * every level. This matches how resvg computes group bounding boxes (`Group::bounding_box`), so
   * rotated subtrees produce the same (level-wise AABB) context box as the reference renders.
   *
   * @param rootEntity Style/shadow entity of the shadow-tree host (e.g. the \ref xml_use element).
   */
  Box2d computeSubtreeContextBounds(Entity rootEntity) {
    return subtreeBoundsInLocalSpace(rootEntity).value_or(Box2d());
  }

  /// Object bounding box of a `<text>` element (light or shadow occurrence) in its local space,
  /// or `std::nullopt` when @p dataHandle is not a text root or has empty bounds.
  std::optional<Box2d> textObjectBoundsInLocalSpace(Entity entity, EntityHandle dataHandle) {
#ifdef DONNER_TEXT_ENABLED
    if (!dataHandle.all_of<TextRootComponent>()) {
      return std::nullopt;
    }
    const auto* textEngine = registry_.ctx().find<TextEngine>();
    if (textEngine == nullptr) {
      return std::nullopt;
    }
    Box2d textBox;
    if (registry_.all_of<ShadowEntityComponent>(entity)) {
      const auto* text = dataHandle.try_get<ComputedTextComponent>();
      if (text == nullptr) {
        return std::nullopt;
      }
      const auto styleContext = BuildShadowTextStyleContext(registry_, entity, *text);
      if (!styleContext) {
        return std::nullopt;
      }
      textBox = textEngine->occurrenceGeometry(dataHandle, *styleContext).emBoxBounds;
    } else {
      textBox = textEngine->computedObjectBoundingBox(dataHandle);
    }
    return textBox.isEmpty() ? std::nullopt : std::optional(textBox);
#else
    (void)entity;
    (void)dataHandle;
    return std::nullopt;
#endif
  }

  /// Whether @p entity renders in the current tree and may contribute to subtree context bounds.
  bool isRenderedForSubtreeBounds(Entity entity, EntityHandle dataHandle) const {
    if (!HasRenderableType(dataHandle) ||
        IsFilterElementFamily(dataHandle.get<ElementTypeComponent>().type())) {
      return false;
    }
    if (const auto* behavior = dataHandle.try_get<RenderingBehaviorComponent>()) {
      if (behavior->behavior == RenderingBehavior::Nonrenderable && !ignoreNonrenderable_) {
        return false;
      }
      if (behavior->behavior == RenderingBehavior::ShadowOnlyChildren &&
          !IsInstanceRoot(registry_, entity)) {
        return false;
      }
    }
    if (IsSizedElementEmpty(registry_, entity, dataHandle)) {
      return false;
    }
    const auto* style = registry_.try_get<ComputedStyleComponent>(entity);
    return !style || !style->properties() ||
           style->properties()->display.get().value() != Display::None;
  }

  /**
   * Bounds of @p entity's own geometry plus its descendants, in the coordinate space established
   * by @p entity (i.e. the space its children live in). See \ref computeSubtreeContextBounds.
   */
  std::optional<Box2d> subtreeBoundsInLocalSpace(Entity entity) {
    const std::optional<Transform2d> maybeWorldFromEntity =
        tryResolveWorldFromEntityTransform(entity);
    if (!maybeWorldFromEntity.has_value()) {
      return std::nullopt;
    }

    std::optional<Box2d> bounds;
    const auto addBox = [&bounds](const Box2d& box) {
      bounds = bounds ? Box2d::Union(*bounds, box) : box;
    };

    {
      const auto* shadowEntityComponent = registry_.try_get<ShadowEntityComponent>(entity);
      const EntityHandle dataHandle(
          registry_, shadowEntityComponent ? shadowEntityComponent->lightEntity : entity);
      if (!isRenderedForSubtreeBounds(entity, dataHandle)) {
        return std::nullopt;
      }
      if (const auto* path = ShapeSystem::geometryHandle(EntityHandle(registry_, entity))
                                 .try_get<ComputedPathComponent>();
          path && !path->spline.empty()) {
        addBox(path->localBounds());
      }
      if (const std::optional<Box2d> textBounds =
              textObjectBoundsInLocalSpace(entity, dataHandle)) {
        addBox(*textBounds);
        return bounds;
      }
      if (RendersWithoutChildren(dataHandle.try_get<RenderingBehaviorComponent>())) {
        return bounds;
      }
    }

    const Transform2d entityFromWorld = maybeWorldFromEntity->inverse();
    const auto& tree = registry_.get<donner::components::TreeComponent>(entity);
    for (auto cur = tree.firstChild(); cur != entt::null;
         cur = registry_.get<donner::components::TreeComponent>(cur).nextSibling()) {
      if (const std::optional<Box2d> childBounds = subtreeBoundsInLocalSpace(cur)) {
        const Transform2d entityFromChild =
            *tryResolveWorldFromEntityTransform(cur) * entityFromWorld;
        addBox(entityFromChild.transformBox(*childBounds));
      }
    }

    return bounds;
  }

  void instantiateClipPath(EntityHandle dataHandle, Entity styleEntity,
                           RenderingInstanceComponent& instance, const ClipPath& clip) {
    const bool isBasicShape = !std::holds_alternative<Reference>(clip.value);
    const ResolvedClipPath resolved = resolveClipPath(dataHandle, clip);
    if (!isBasicShape && !resolved.valid()) {
      return;
    }
    auto& paths = registry_.emplace<ComputedClipPathsComponent>(styleEntity);
#ifdef DONNER_TEXT_ENABLED
    std::optional<FontManager::DependencyCapture> capture;
    auto* fontManager = registry_.ctx().find<FontManager>();
    if (fontManager) {
      capture.emplace(*fontManager, paths.fontDependencies);
    }
#endif
    if (isBasicShape) {
      instance.basicClipPath = true;
      paths.basicShape.emplace(std::make_shared<const Path>(
                                   basicShapeClipPath(EntityHandle(registry_, styleEntity), clip)),
                               Transform2d(), clip.clipRule(), true, 0);
    } else {
      instance.clipPath = resolved;
      RecursionGuard guard;
      guard.add(styleEntity);
      ClipPathTraversalState state{guard};
      paths.sharedList =
          buildOrReuseSharedClipPath(resolved.reference.handle, state, /*depth=*/0).list;
    }
#ifdef DONNER_TEXT_ENABLED
    capture.reset();
    if (fontManager) {
      paths.fontResourceRevision = fontManager->fontResourceRevision();
      paths.hostFontKey = fontManager->hostFontKey();
    }
#endif
  }

  ResolvedClipPath resolveClipPath(EntityHandle dataHandle, const ClipPath& clip) {
    const auto* reference = std::get_if<Reference>(&clip.value);
    if (!reference) {
      return ResolvedClipPath{ResolvedReference{EntityHandle()}, ClipPathUnits::Default};
    }
    // Only resolve paints if the paint server references a supported <clipPath> element, and the
    // shadow tree was instantiated. If the shadow tree is not instantiated, that indicates there
    // was recursion and we treat the reference as invalid.
    if (auto resolvedRef = reference->resolve(*dataHandle.registry());
        resolvedRef && IsValidClipPath(resolvedRef->handle)) {
      return ResolvedClipPath{
          resolvedRef.value(),
          PresentedClipPathUnits(*resolvedRef->handle.registry(), resolvedRef->handle.entity())};
    }

    return ResolvedClipPath{ResolvedReference{EntityHandle()}, ClipPathUnits::Default};
  }

  bool maskHasDirectCycle(EntityHandle maskHandle) const {
    const Entity maskElement = maskHandle.entity();
    if (activeMaskElements_.count(maskElement) ||
        activeOffscreenReferenceDepth() >= kMaximumOffscreenReferenceDepth) {
      return true;
    }
    // One-step lookahead for direct <mask mask="url(#...)"> mutual recursion.
    const auto* maskStyle = maskHandle.try_get<ComputedStyleComponent>();
    if (!maskStyle || !maskStyle->properties()) {
      return false;
    }
    const auto* nestedMasks = maskStyle->properties()->maskImage.getStoredValue();
    if (!nestedMasks) {
      return false;
    }
    for (const MaskImageSource& src : *nestedMasks) {
      if (const auto* nestedMask = std::get_if<Reference>(&src.value)) {
        const auto nestedRef = nestedMask->resolve(*maskHandle.registry());
        if (nestedRef && activeMaskElements_.count(nestedRef->handle.entity()) != 0) {
          return true;
        }
      }
    }
    return false;
  }

  EntityHandle resolveOffscreenShadowHost(EntityHandle styleHandle) const {
    if (const auto* shadowEntity = styleHandle.try_get<ShadowEntityComponent>()) {
      return EntityHandle(*styleHandle.registry(), shadowEntity->lightEntity);
    }
    return styleHandle;
  }

  bool populateMaskElementLayer(EntityHandle styleHandle, EntityHandle shadowTreeHost,
                                const ComputedShadowTreeComponent* computedShadow,
                                const Reference& ref, ResolvedMaskLayer& layer) {
    auto resolvedRef = ref.resolve(*styleHandle.registry());
    if (!resolvedRef || !IsValidMask(resolvedRef->handle) ||
        maskHasDirectCycle(resolvedRef->handle) || computedShadow == nullptr) {
      return false;
    }
    const Entity maskElement = resolvedRef->handle.entity();
    if (!computedShadow->findOffscreenShadow(ShadowBranchType::OffscreenMask, maskElement)
             .has_value()) {
      return false;
    }
    activeMaskElements_.insert(maskElement);
    auto subtree =
        instantiateOffscreenSubtree(shadowTreeHost, ShadowBranchType::OffscreenMask, maskElement);
    activeMaskElements_.erase(maskElement);
    layer.reference = resolvedRef.value();
    layer.subtreeInfo = std::move(subtree);
    layer.contentUnits =
        PresentedMaskComponent(*resolvedRef->handle.registry(), maskElement)->maskContentUnits;
    return true;
  }

  bool populateMaskLayerSource(EntityHandle styleHandle, EntityHandle shadowTreeHost,
                               const ComputedShadowTreeComponent* computedShadow,
                               const MaskImageSource& src, ResolvedMaskLayer& layer) {
    if (std::holds_alternative<MaskImageSource::None>(src.value)) {
      layer.isNone = true;
      return false;
    }
    if (const auto* ref = std::get_if<Reference>(&src.value)) {
      if (populateMaskElementLayer(styleHandle, shadowTreeHost, computedShadow, *ref, layer)) {
        return true;
      }
      layer.isNone = true;
      return false;
    }
    if (const auto* lin = std::get_if<CssLinearGradient>(&src.value)) {
      layer.cssImage = lin;
      return true;
    }
    layer.cssImage = &std::get<CssRadialGradient>(src.value);
    return true;
  }

  template <typename T>
  static T IndexedMaskProp(const std::vector<T>& values, std::size_t index, T fallback) {
    return values.empty() ? fallback : values[index % values.size()];
  }

  ResolvedMaskLayerResourceBudget& maskLayerBudget() {
    if (auto* budget = registry_.ctx().find<ResolvedMaskLayerResourceBudget>()) {
      return *budget;
    }
    return registry_.ctx().emplace<ResolvedMaskLayerResourceBudget>();
  }

  static bool IsCssOnlyMaskImages(const std::vector<MaskImageSource>& images) {
    return std::none_of(images.begin(), images.end(), [](const MaskImageSource& src) {
      return std::holds_alternative<Reference>(src.value);
    });
  }

  static ResolvedMask MakeRejectedMask() {
    ResolvedMask rejected;
    rejected.sharedLayers = ResolvedMask::RejectedEmptyMaskLayers();
    return rejected;
  }

  std::shared_ptr<const std::vector<ResolvedMaskLayer>> buildMaskLayers(
      EntityHandle styleHandle, const PropertyRegistry& properties,
      const std::vector<MaskImageSource>& images, bool& outAnyValidLayer) {
    const auto modes =
        properties.maskMode.get().value_or(std::vector<MaskMode>{MaskMode::MatchSource});
    const auto repeats =
        properties.maskRepeat.get().value_or(std::vector<MaskRepeat>{MaskRepeat{}});
    const auto positions =
        properties.maskPosition.get().value_or(std::vector<MaskPosition>{MaskPosition{}});
    const auto clips = properties.maskClip.get().value_or(
        std::vector<MaskGeometryBox>{MaskGeometryBox::BorderBox});
    const auto origins = properties.maskOrigin.get().value_or(
        std::vector<MaskGeometryBox>{MaskGeometryBox::BorderBox});
    const auto sizes = properties.maskSize.get().value_or(std::vector<MaskSize>{MaskSize{}});
    const auto composites =
        properties.maskComposite.get().value_or(std::vector<MaskComposite>{MaskComposite::Add});

    const EntityHandle shadowTreeHost = resolveOffscreenShadowHost(styleHandle);
    const auto* computedShadow = shadowTreeHost.try_get<ComputedShadowTreeComponent>();

    std::vector<ResolvedMaskLayer> built;
    built.reserve(images.size());
    outAnyValidLayer = false;
    for (std::size_t i = 0; i < images.size(); ++i) {
      ResolvedMaskLayer layer;
      layer.mode = IndexedMaskProp(modes, i, MaskMode::MatchSource);
      layer.repeat = IndexedMaskProp(repeats, i, MaskRepeat{});
      layer.position = IndexedMaskProp(positions, i, MaskPosition{});
      layer.clip = IndexedMaskProp(clips, i, MaskGeometryBox::BorderBox);
      layer.origin = IndexedMaskProp(origins, i, MaskGeometryBox::BorderBox);
      layer.size = IndexedMaskProp(sizes, i, MaskSize{});
      layer.composite = IndexedMaskProp(composites, i, MaskComposite::Add);
      outAnyValidLayer |=
          populateMaskLayerSource(styleHandle, shadowTreeHost, computedShadow, images[i], layer);
      built.push_back(std::move(layer));
    }
    if (!outAnyValidLayer) {
      return nullptr;
    }
    return std::make_shared<const std::vector<ResolvedMaskLayer>>(std::move(built));
  }

  std::optional<ResolvedMask> lookupCachedCssMaskLayers(
      const std::shared_ptr<const void>& styleOwner) const {
    const auto it = sharedCssMaskLayersCache_.find(styleOwner);
    if (it == sharedCssMaskLayersCache_.end()) {
      return std::nullopt;
    }
    if (it->second == nullptr) {
      return ResolvedMask{};
    }
    ResolvedMask cached;
    cached.sharedLayers = it->second;
    cached.computedStyleOwner = styleOwner;
    return cached;
  }

  static ResolvedMask FinalizeResolvedMask(
      std::shared_ptr<const std::vector<ResolvedMaskLayer>> shared,
      std::shared_ptr<const void> styleOwner) {
    if (shared == nullptr || shared->empty()) {
      return {};
    }
    ResolvedMask result;
    result.sharedLayers = std::move(shared);
    result.computedStyleOwner = std::move(styleOwner);
    if (result.sharedLayers->size() == 1 && (*result.sharedLayers)[0].isMaskElement()) {
      result.reference = (*result.sharedLayers)[0].reference;
      result.subtreeInfo = (*result.sharedLayers)[0].subtreeInfo;
      result.contentUnits = (*result.sharedLayers)[0].contentUnits;
    }
    return result;
  }

  ResolvedMask resolveMaskLayers(EntityHandle styleHandle, const PropertyRegistry& properties) {
    const auto* images = properties.maskImage.getStoredValue();
    if (!images || images->empty()) {
      return {};
    }

    const auto* styleComp = styleHandle.try_get<ComputedStyleComponent>();
    const std::shared_ptr<const void> styleOwner = styleComp ? styleComp->style : nullptr;
    const bool cacheable = styleOwner != nullptr && IsCssOnlyMaskImages(*images);
    if (cacheable) {
      if (auto cached = lookupCachedCssMaskLayers(styleOwner)) {
        return std::move(*cached);
      }
    }

    if (!maskLayerBudget().reserve(images->size())) {
      return MakeRejectedMask();
    }

    bool anyValidLayer = false;
    auto shared = buildMaskLayers(styleHandle, properties, *images, anyValidLayer);
    if (cacheable) {
      sharedCssMaskLayersCache_.emplace(styleOwner, shared);
    }
    return anyValidLayer ? FinalizeResolvedMask(std::move(shared), styleOwner) : ResolvedMask{};
  }

  std::optional<ResolvedMarkerLengths> resolveMarkerLengths(EntityHandle dataHandle,
                                                            EntityHandle markerHandle) {
    Registry& registry = *dataHandle.registry();
    const Entity target = markerHandle.entity();
    const std::array<std::string_view, 4> names = {"markerWidth", "markerHeight", "refX", "refY"};
    if (std::none_of(names.begin(), names.end(), [&](std::string_view name) {
          return ContextualLengthFor(registry, target, name) != nullptr;
        })) {
      return std::nullopt;
    }
    LayoutSystem layout;
    const Box2d viewport = layout.getViewBoxAround(markerHandle);
    const Box2d referenceViewport =
        layout.overridesViewBox(markerHandle) ? layout.getViewBox(markerHandle) : viewport;
    const auto& marker = markerHandle.get<MarkerComponent>();
    const std::array<Lengthd, 4> bases = {marker.markerWidth, marker.markerHeight, marker.refX,
                                          marker.refY};
    std::array<double, 4> resolved;
    for (std::size_t i = 0; i < names.size(); ++i) {
      AnimationValueContext context;
      context.viewBox = i < 2 ? viewport : referenceViewport;
      context.extent = i % 2 == 0 ? Lengthd::Extent::X : Lengthd::Extent::Y;
      const Lengthd length =
          ResolveContextualLength(registry, target, names[i], bases[i], context).value_or(bases[i]);
      resolved[i] = length.toPixels(context.viewBox, context.fontMetrics, context.extent);
    }
    return ResolvedMarkerLengths{resolved[0], resolved[1], resolved[2], resolved[3]};
  }

  bool isMarkerReferenceBlocked(Entity markerElement) {
    if (!activeMarkerStack_.empty() &&
        cyclicMarkerReferences_.count({activeMarkerStack_.back(), markerElement})) {
      return true;
    }
    if (activeMarkerElements_.count(markerElement)) {
      if (!activeMarkerStack_.empty()) {
        cyclicMarkerReferences_.insert({activeMarkerStack_.back(), markerElement});
      }
      return true;
    }
    return activeOffscreenReferenceDepth() >= kMaximumOffscreenReferenceDepth;
  }

  ResolvedMarker resolveMarker(EntityHandle dataHandle, EntityHandle styleHandle,
                               const Reference& reference, ShadowBranchType branchType) {
    auto resolvedRef = reference.resolve(*styleHandle.registry());
    if (!resolvedRef || !IsValidMarker(resolvedRef->handle)) {
      return ResolvedMarker{ResolvedReference{EntityHandle()}, std::nullopt, MarkerUnits::Default};
    }
    const Entity markerElement = resolvedRef->handle.entity();
    if (isMarkerReferenceBlocked(markerElement)) {
      return ResolvedMarker{ResolvedReference{EntityHandle()}, std::nullopt, MarkerUnits::Default};
    }

    const EntityHandle shadowTreeHost = resolveOffscreenShadowHost(styleHandle);
    const auto* computedShadow = shadowTreeHost.try_get<ComputedShadowTreeComponent>();
    if (!computedShadow || !computedShadow->findOffscreenShadow(branchType).has_value()) {
      return ResolvedMarker{ResolvedReference{EntityHandle()}, std::nullopt, MarkerUnits::Default};
    }

    activeMarkerElements_.insert(markerElement);
    activeMarkerStack_.push_back(markerElement);
    auto subtree = instantiateOffscreenSubtree(shadowTreeHost, branchType);
    activeMarkerStack_.pop_back();
    activeMarkerElements_.erase(markerElement);
    return ResolvedMarker{
        resolvedRef.value(), std::move(subtree),
        PresentedMarkerComponent(*resolvedRef->handle.registry(), resolvedRef->handle.entity())
            ->markerUnits,
        resolveMarkerLengths(dataHandle, resolvedRef->handle)};
  }

  ResolvedFilterEffect resolveFilter(EntityHandle dataHandle,
                                     const std::vector<FilterEffect>& filters) {
    // If the list is exactly one element reference, resolve it directly to keep the existing
    // ResolvedReference path (which provides filter region info from the <filter> element).
    if (filters.size() == 1 && filters.front().is<FilterEffect::ElementReference>()) {
      const FilterEffect::ElementReference& ref =
          filters.front().get<FilterEffect::ElementReference>();

      if (auto resolvedRef = ref.reference.resolve(*dataHandle.registry());
          resolvedRef && HasSvgNamespace(*dataHandle.registry(), *resolvedRef) &&
          resolvedRef->handle.all_of<FilterComponent>()) {
        return resolvedRef.value();
      } else {
        return std::vector<FilterEffect>();
      }
    }

    // For lists of filter functions (possibly including url() references), return the vector
    // directly. The renderer will handle resolution of element references within the list.
    return filters;
  }

private:
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
  Registry& registry_;  //!< Registry being operated on for rendering..
  /// Geometry of group marker records, which carry no path of their own.
  const std::shared_ptr<const Path> emptyClipGeometry_ = std::make_shared<const Path>();
  CircleClipGeometryBudget circleClipBudget_;  //!< Shared by all basic-shape clips in this pass.
  bool verbose_;                               //!< If true, enable verbose logging.
  bool ignoreNonrenderable_;                   //!< If true, skip the Nonrenderable behavior check.

  int drawOrder_ = 0;             //!< The current draw order index.
  bool feImageFragment_ = false;  //!< Whether this traversal instantiates an feImage fragment.
  /// Root \ref xml_text entity for the one effect-carrying span about to be instantiated. Cleared
  /// by \ref prepareTraversalNode as soon as that span consumes it.
  Entity currentTextSpanRoot_ = entt::null;
  /// The last entity rendered in the tree being traversed, not counting its offscreen content.
  Entity lastRenderedEntity_ = entt::null;
  /// Root of the offscreen subtree, such as pattern or marker content, being instantiated.
  Entity offscreenRoot_ = entt::null;
  /// Holds the current paint servers for resolving the `context-fill` and `context-stroke` paint
  /// values.
  ContextPaintServers contextPaintServers_;

  /// Transform from the SVG document viewBox space to the viewport that clips the root `<svg>`: the
  /// viewBox fit and the document's zoom and pan, without any root `<svg>` `transform`.
  Transform2d clipViewportFromDocumentWorld_;

  /// Transform from the SVG document viewBox space to the canvas (viewBox fit * root transform
  /// * zoom and pan).
  Transform2d canvasFromDocumentWorldTransform_;
  bool canvasTransformValid_ = true;

  /// User's preferred languages for evaluating the `systemLanguage` conditional processing
  /// attribute. Defaults to {"en"} when the document context is unavailable.
  std::vector<RcString> userLanguages_ = {RcString("en")};

public:
  /// Whether traversal stopped early due to the caller's cancellation callback.
  bool wasCancelled() const { return cancelled_; }

private:
  bool isCancelled() {
    if (cancelled_) {
      return true;
    }
    if (shouldCancel_ != nullptr && *shouldCancel_ && (*shouldCancel_)()) {
      cancelled_ = true;
      return true;
    }
    return false;
  }

  /// Extension IRIs the host declared, for evaluating `requiredExtensions`. Empty by default.
  std::vector<RcString> supportedExtensions_;
  const std::function<bool()>* shouldCancel_ = nullptr;
  std::span<const Entity> isolatedSpine_;
  std::size_t isolatedSpineIndex_ = 0;
  bool onIsolatedSpine_ = false;
  bool cancelled_ = false;

  /// The cached languages and extensions, for conditional-processing evaluation. The result
  /// borrows this object's lists, so use it within the evaluation call that receives it.
  ConditionalProcessingContext conditionalContext() const UTILS_LIFETIME_BOUND {
    return ConditionalProcessingContext{.userLanguages = userLanguages_,
                                        .supportedExtensions = supportedExtensions_};
  }

  static constexpr std::size_t kMaximumOffscreenReferenceDepth = 64;

  std::size_t activeOffscreenReferenceDepth() const {
    return activeMaskElements_.size() + activeMarkerElements_.size() +
           activePatternElements_.size();
  }

  /// Tracks mask elements currently being rendered to detect mutual recursion
  /// (e.g., mask1→mask2→mask1). When a mask reference resolves to an element already in this
  /// set, the cycle is broken by treating the mask attribute as "none".
  std::set<Entity> activeMaskElements_;

  /// Tracks pattern elements currently being instantiated so recursive pattern fill/stroke
  /// references drop only the cycle-closing paint layer while keeping the element's other layers.
  std::set<Entity> activePatternElements_;

  /// Tracks marker elements currently being instantiated so recursive marker references stop
  /// after the first level instead of repeatedly expanding the same cycle.
  std::set<Entity> activeMarkerElements_;

  /// Marker expansion order, used to identify the exact reference edge that closes a cycle.
  std::vector<Entity> activeMarkerStack_;

  /// Cycle-closing marker reference edges, keyed by source and target marker. Decisions remain
  /// active while all markers on one host shape are resolved, so a reciprocal marker does not
  /// expand the same cycle again from the opposite endpoint.
  std::set<std::pair<Entity, Entity>> cyclicMarkerReferences_;

  /// Per-rebuild cache of immutable CSS-only resolved mask layers keyed by the shared immutable
  /// ComputedStyleComponent::style payload, preventing O(N * L) per-instance copies.
  std::unordered_map<std::shared_ptr<const void>,
                     std::shared_ptr<const std::vector<ResolvedMaskLayer>>>
      sharedCssMaskLayersCache_;
};

/**
 * Points \p entity's offscreen shadow tree branch \p branchType at \p reference when it names an
 * element that has \p TargetComponent, and otherwise drops the branch. A branch therefore follows
 * an edit that retargets or removes the reference after an earlier render built it.
 */
template <typename TargetComponent>
void SyncOffscreenBranch(Registry& registry, Entity entity, ShadowBranchType branchType,
                         const Reference* reference) {
  if (reference != nullptr) {
    if (auto resolvedRef = reference->resolve(registry);
        resolvedRef && resolvedRef->handle.all_of<TargetComponent>()) {
      registry.get_or_emplace<OffscreenShadowTreeComponent>(entity).setBranchHref(branchType,
                                                                                  reference->href);
      return;
    }
  }
  if (auto* offscreen = registry.try_get<OffscreenShadowTreeComponent>(entity)) {
    offscreen->clearBranch(branchType);
  }
}

void InstantiatePaintShadowTree(Registry& registry, Entity entity, ShadowBranchType branchType,
                                const std::optional<PaintServer>& paint,
                                ParseWarningSink& warningSink) {
  const Reference* reference = paint && paint->is<PaintServer::ElementReference>()
                                   ? &paint->get<PaintServer::ElementReference>().reference
                                   : nullptr;
  SyncOffscreenBranch<PatternComponent>(registry, entity, branchType, reference);
}

struct CachedMaskShadowBranches {
  std::optional<RcString> primaryHref;
  std::shared_ptr<const std::vector<Reference>> extraRefs;
};

struct MaskShadowBranchState {
  /// Maximum newly allocated extra `<mask>` branch references retained per rebuild pass.
  static constexpr std::size_t kMaximumExtraBranchRefs =
      ShadowTreeResourceBudget::kMaximumGeneratedEntities;
  /// Maximum uncached `<mask>` URL resolutions performed per rebuild pass.
  static constexpr std::size_t kMaximumMaskResolutions = 64 * 1024;

  std::unordered_map<std::shared_ptr<const void>, CachedMaskShadowBranches> cache;
  std::size_t allocatedExtraRefs = 0;
  std::size_t maskResolutions = 0;
};

CachedMaskShadowBranches ResolveUniqueMaskBranches(Registry& registry,
                                                   const std::vector<MaskImageSource>& maskImages,
                                                   MaskShadowBranchState& state) {
  std::vector<Reference> uniqueMaskRefs;
  std::set<Entity> seenTargets;
  for (const MaskImageSource& src : maskImages) {
    const auto* ref = std::get_if<Reference>(&src.value);
    if (ref == nullptr) {
      continue;
    }
    if (state.maskResolutions >= MaskShadowBranchState::kMaximumMaskResolutions) {
      break;
    }
    ++state.maskResolutions;
    if (auto resolved = ref->resolve(registry);
        resolved && resolved->handle.all_of<MaskComponent>()) {
      if (seenTargets.insert(resolved->handle.entity()).second) {
        uniqueMaskRefs.push_back(*ref);
      }
    }
  }

  CachedMaskShadowBranches result;
  if (uniqueMaskRefs.empty()) {
    return result;
  }
  result.primaryHref = uniqueMaskRefs[0].href;
  if (uniqueMaskRefs.size() > 1) {
    const std::size_t extraCount = uniqueMaskRefs.size() - 1;
    if (extraCount <= MaskShadowBranchState::kMaximumExtraBranchRefs - state.allocatedExtraRefs) {
      state.allocatedExtraRefs += extraCount;
      result.extraRefs = std::make_shared<const std::vector<Reference>>(uniqueMaskRefs.begin() + 1,
                                                                        uniqueMaskRefs.end());
    }
  }
  return result;
}

void ApplyMaskShadowBranches(Registry& registry, Entity entity,
                             const CachedMaskShadowBranches& branches) {
  if (!branches.primaryHref.has_value()) {
    if (auto* offscreen = registry.try_get<OffscreenShadowTreeComponent>(entity)) {
      offscreen->clearBranch(ShadowBranchType::OffscreenMask);
      offscreen->clearExtraMaskBranches();
    }
    return;
  }
  auto& offscreen = registry.get_or_emplace<OffscreenShadowTreeComponent>(entity);
  offscreen.setBranchHref(ShadowBranchType::OffscreenMask, *branches.primaryHref);
  offscreen.setExtraMaskBranches(branches.extraRefs);
}

void InstantiateMaskShadowTree(Registry& registry, Entity entity,
                               const ComputedStyleComponent& styleComponent,
                               MaskShadowBranchState& state) {
  const auto* maskImages = styleComponent.properties()->maskImage.getStoredValue();
  if (maskImages == nullptr || maskImages->empty()) {
    ApplyMaskShadowBranches(registry, entity, {});
    return;
  }
  if (styleComponent.style != nullptr) {
    if (const auto it = state.cache.find(styleComponent.style); it != state.cache.end()) {
      ApplyMaskShadowBranches(registry, entity, it->second);
      return;
    }
    auto resolved = ResolveUniqueMaskBranches(registry, *maskImages, state);
    auto [inserted, _] = state.cache.emplace(styleComponent.style, std::move(resolved));
    ApplyMaskShadowBranches(registry, entity, inserted->second);
    return;
  }
  ApplyMaskShadowBranches(registry, entity,
                          ResolveUniqueMaskBranches(registry, *maskImages, state));
}

void InstantiateMarkerShadowTree(Registry& registry, Entity entity, ShadowBranchType branchType,
                                 const std::optional<Reference>& reference,
                                 ParseWarningSink& warningSink) {
  SyncOffscreenBranch<MarkerComponent>(registry, entity, branchType,
                                       reference ? &*reference : nullptr);
}

/// Configuration for hit-testing based on the pointer-events property.
struct HitTestConfig {
  bool testFill;              ///< Whether to test fill intersection.
  bool testStroke;            ///< Whether to test stroke intersection.
  bool requireVisible;        ///< Whether element must be visible.
  bool requirePaintedFill;    ///< Whether fill must be non-none.
  bool requirePaintedStroke;  ///< Whether stroke must be non-none.
};

/// Returns the hit-test configuration for a given PointerEvents value.
HitTestConfig configFromPointerEvents(PointerEvents pe) {
  switch (pe) {
    case PointerEvents::Auto:
    case PointerEvents::VisiblePainted: return {true, true, true, true, true};
    case PointerEvents::None:
      return {false, false, false, false, false};  // Should be filtered before this call.
    case PointerEvents::BoundingBox:
      return {false, false, false, false, false};  // Handled separately.
    case PointerEvents::VisibleFill: return {true, false, true, false, false};
    case PointerEvents::VisibleStroke: return {false, true, true, false, false};
    case PointerEvents::Visible: return {true, true, true, false, false};
    case PointerEvents::Painted: return {true, true, false, true, true};
    case PointerEvents::Fill: return {true, false, false, false, false};
    case PointerEvents::Stroke: return {false, true, false, false, false};
    case PointerEvents::All: return {true, true, false, false, false};
  }
  UTILS_UNREACHABLE();
}

/**
 * Whether \p entity sits in a `<defs>` reached only through `<g>` ancestors. Inside an external
 * use's instance the definition is presented, so the walk stops at the instance root.
 */
bool IsUnpresentedDefinition(const Registry& registry, Entity entity) {
  const Entity instanceRoot = ExternalUseInstanceRoot(registry);
  for (Entity current = entity; current != instanceRoot;) {
    current = registry.get<donner::components::TreeComponent>(current).parent();
    const auto* type =
        current != entt::null ? registry.try_get<ElementTypeComponent>(current) : nullptr;
    if (type == nullptr || current == instanceRoot) {
      return false;
    }
    if (type->type() == ElementType::Defs) {
      return true;
    }
    if (type->type() != ElementType::G) {
      return false;
    }
  }
  return false;
}

bool IsShadowBudgetRejected(const Registry& registry) {
  const auto* budget = registry.ctx().find<ShadowTreeResourceBudget>();
  return budget != nullptr && budget->rejected();
}

void InstantiateMainShadowTrees(Registry& registry, ParseWarningSink& warningSink) {
  // Admit each external document once for this rebuild, however many uses reference it.
  registry.ctx().get<ResourceManagerContext>().beginExternalSVGAdmissionPass();
  for (auto view = registry.view<ShadowTreeComponent>(); auto entity : view) {
    if (IsShadowBudgetRejected(registry)) {
      return;
    }
    auto [shadowTreeComponent] = view.get(entity);
    // A referencing host expands these local uses from their light tree when it is presented.
    if (IsDormantDefinitionUse(registry, entity, shadowTreeComponent)) {
      continue;
    }
    if (auto targetEntity = shadowTreeComponent.mainTargetEntity(registry)) {
      auto& shadow = registry.get_or_emplace<ComputedShadowTreeComponent>(entity);
      createShadowTreeSystem().populateInstance(
          EntityHandle(registry, entity), shadow, ShadowBranchType::Main, targetEntity.value(),
          shadowTreeComponent.mainHref().value(), warningSink);

      // populateInstance() just created these entities, each carrying an empty computed-style
      // placeholder that the passes below dereference unconditionally. No mutation hook can have
      // flagged them, so flag them here: the style pass is allowed to visit only dirty entities.
      if (shadow.mainBranch) {
        for (const Entity shadowEntity : shadow.mainBranch->shadowEntities) {
          registry.get_or_emplace<DirtyFlagsComponent>(shadowEntity)
              .mark(DirtyFlagsComponent::Style);
        }
      }
    } else if (shadowTreeComponent.mainHref()) {
      // Same-document resolution failed. Check if this is an external reference.
      const RcString href = shadowTreeComponent.mainHref().value();
      if (Reference(href).isExternal()) {
        AttachExternalUse(registry, entity, href, warningSink);
      } else {
        ParseDiagnostic err;
        err.reason = std::string("Warning: Failed to resolve shadow tree target with href '") +
                     shadowTreeComponent.mainHref().value_or("") + "'";
        warningSink.add(std::move(err));
      }
    }
  }
}

}  // namespace

bool IsDormantDefinitionUse(Registry& registry, Entity entity,
                            const ShadowTreeComponent& shadowTree) {
  const auto* hostType = registry.try_get<ElementTypeComponent>(entity);
  if (hostType == nullptr || hostType->type() != ElementType::Use) {
    return false;
  }
  const std::optional<RcString> href = shadowTree.mainHref();
  if (!href || Reference(*href).isExternal() || !shadowTree.mainTargetEntity(registry)) {
    return false;
  }
  return IsUnpresentedDefinition(registry, entity);
}

RenderingContext::RenderingContext(Registry& registry) : registry_(registry) {}

namespace {

bool IsProvablySameContextPaint(const std::optional<ResolvedPaintServer>& lhs,
                                const std::optional<ResolvedPaintServer>& rhs) {
  return lhs.has_value() == rhs.has_value() && (!lhs || IsProvablySamePaint(*lhs, *rhs));
}

/// Remove \ref DirtyFlagsComponent::ContentFrame from every entity, dropping components left
/// without flags.
/// @param registry Document registry.
/// @return The entities that carried the flag.
std::vector<Entity> StripContentFrameMarks(Registry& registry) {
  std::vector<Entity> marked;
  std::vector<Entity> clean;
  for (const auto& [entity, dirty] : registry.view<DirtyFlagsComponent>().each()) {
    if (!dirty.test(DirtyFlagsComponent::ContentFrame)) {
      continue;
    }
    marked.push_back(entity);
    dirty.clear(DirtyFlagsComponent::ContentFrame);
    if (dirty.flags == DirtyFlagsComponent::None) {
      clean.push_back(entity);
    }
  }
  registry.remove<DirtyFlagsComponent>(clean.begin(), clean.end());
  return marked;
}

/**
 * Sets \ref DirtyFlagsComponent::ContentFrame marks aside while the render tree is prepared, so
 * they cause no preparation work, and puts them back afterwards. A changed frame needs no
 * preparation: the next draw reads the bound frame. Only drawing consumes the marks, so a
 * preparation for a hit test or a bounds query between a binding and the next frame leaves them
 * for that frame's renderer and does no work for them. Spreading the marks to what draws the
 * element happens in the drawing preparation and in a compositor's reference invalidation.
 */
class ContentFrameMarksAside {
public:
  /// Set aside the marks in \p registry.
  explicit ContentFrameMarksAside(Registry& registry) : registry_(registry) {
    if (HasContentFrameMarks(registry_)) {
      marked_ = StripContentFrameMarks(registry_);
    }
  }

  /// Put the marks back on the entities that still exist.
  ~ContentFrameMarksAside() {
    for (const Entity entity : marked_) {
      if (registry_.valid(entity)) {
        registry_.get_or_emplace<DirtyFlagsComponent>(entity).mark(
            DirtyFlagsComponent::ContentFrame);
      }
    }
  }

  ContentFrameMarksAside(const ContentFrameMarksAside&) = delete;
  ContentFrameMarksAside& operator=(const ContentFrameMarksAside&) = delete;

  /// Whether any mark was set aside.
  bool any() const { return !marked_.empty(); }

private:
  Registry& registry_;
  std::vector<Entity> marked_;
};

}  // namespace

void RenderingContext::setInitialContextPaint(const ResolvedPaintServer& fill,
                                              const ResolvedPaintServer& stroke) {
  const std::optional<ResolvedPaintServer> newFill = fill;
  const std::optional<ResolvedPaintServer> newStroke = stroke;
  if (IsProvablySameContextPaint(initialContextFill_, newFill) &&
      IsProvablySameContextPaint(initialContextStroke_, newStroke)) {
    return;
  }
  initialContextFill_ = newFill;
  initialContextStroke_ = newStroke;
  getRenderTreeState(registry_).needsInstanceRebuild = true;
}

void RenderingContext::clearInitialContextPaint() {
  if (!initialContextFill_ && !initialContextStroke_) {
    return;
  }
  initialContextFill_.reset();
  initialContextStroke_.reset();
  getRenderTreeState(registry_).needsInstanceRebuild = true;
}

void RenderingContext::setIsolatedTarget(Entity target) {
  if (isolatedTarget_ == target) {
    return;
  }
  isolatedTarget_ = target;
  getRenderTreeState(registry_).needsInstanceRebuild = true;
}

void RenderingContext::clearIsolatedTarget() {
  setIsolatedTarget(entt::null);
}

namespace {

void RecordUnrenderedChangesBeforePrepare(Registry& registry, RenderTreeState& renderState) {
  renderState.hasUnrenderedChanges = true;
  if (renderState.needsFullRebuild || renderState.needsFullStyleRecompute ||
      renderState.needsInstanceRebuild) {
    renderState.unrenderedNeedsFullRebuild = true;
  }
  if (renderState.unrenderedNeedsFullRebuild) {
    renderState.unrenderedDirtyFlags.clear();
    return;
  }
  const auto dirtyView = registry.view<DirtyFlagsComponent>();
  for (const Entity entity : dirtyView) {
    const uint16_t flags = dirtyView.get<DirtyFlagsComponent>(entity).flags;
    if (flags != DirtyFlagsComponent::Flags::None) {
      renderState.unrenderedDirtyFlags[entity] |= flags;
    }
  }
}

}  // namespace

namespace {

bool IsRenderTreeCurrent(const RenderTreeState& renderState, bool hasDirtyEntities) {
  return renderState.hasBeenBuilt && !renderState.needsFullStyleRecompute &&
         !renderState.needsFullRebuild && !renderState.needsInstanceRebuild && !hasDirtyEntities;
}

bool IsPreparationCancelled(const std::function<bool()>& shouldCancel) {
  return shouldCancel && shouldCancel();
}

}  // namespace

void RenderingContext::instantiateRenderTree(bool verbose, ParseWarningSink& warningSink,
                                             StylePassScheduler scheduler) {
  std::ignore = instantiateRenderTreeInterruptibly(verbose, warningSink, {}, std::move(scheduler));
}

bool RenderingContext::instantiateRenderTreeInterruptibly(bool verbose,
                                                          ParseWarningSink& warningSink,
                                                          const std::function<bool()>& shouldCancel,
                                                          StylePassScheduler scheduler) {
  if (IsPreparationCancelled(shouldCancel)) {
    return false;
  }

  if (!registry_.ctx().contains<ExternalUseStyleContext>()) {
    ExternalUseStyleRetention::RestoreStandalone(registry_);
  }

  auto& renderState = getRenderTreeState(registry_);
  const ContentFrameMarksAside contentFrames(registry_);
  const bool hasDirtyEntities = !registry_.view<DirtyFlagsComponent>().empty();

  // Fast path: if the render tree has been built, nothing is dirty, and no rebuild is required,
  // skip all recomputation.
  if (IsRenderTreeCurrent(renderState, hasDirtyEntities)) {
    renderState.counters.contentFrameOnlyPrepares += contentFrames.any() ? 1 : 0;
    return true;
  }

  if (renderState.hasBeenBuilt) {
    RecordUnrenderedChangesBeforePrepare(registry_, renderState);
  }

  if (!ensureComputedComponentsInterruptibly(warningSink, scheduler, shouldCancel)) {
    return false;
  }

  ++renderState.counters.instanceRebuilds;
  if (IsPreparationCancelled(shouldCancel) ||
      !instantiateRenderTreeWithPrecomputedTree(verbose, shouldCancel)) {
    StyleSystem::discardComputedStylesForFullRestyle(registry_);
    renderState.needsFullRebuild = true;
    renderState.requestFullStyleRecompute();
    renderState.needsInstanceRebuild = true;
    return false;
  }

  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  renderState.needsInstanceRebuild = false;
  renderState.hasBeenBuilt = true;
  renderState.markPreRenderQueriesCurrent();
  return true;
}

void RenderingContext::consumeContentFrameMarks() {
  std::ignore = StripContentFrameMarks(registry_);
  if (auto* renderState = registry_.ctx().find<RenderTreeState>()) {
    renderState->imagesAdvancedAheadOfDraw = false;
  }
}

void RenderingContext::consumePendingRenderInvalidation() {
  if (auto* renderState = registry_.ctx().find<RenderTreeState>()) {
    renderState->hasUnrenderedChanges = false;
    renderState->unrenderedNeedsFullRebuild = false;
    renderState->unrenderedDirtyFlags.clear();
  }
}

void RenderingContext::ensureComputedComponents(ParseWarningSink& warningSink,
                                                StylePassScheduler scheduler) {
  std::ignore = ensureComputedComponentsInterruptibly(warningSink, std::move(scheduler), {});
}

bool RenderingContext::ensureComputedComponentsInterruptibly(
    ParseWarningSink& warningSink, StylePassScheduler scheduler,
    const std::function<bool()>& shouldCancel) {
  if (shouldCancel && shouldCancel()) {
    return false;
  }

  InvalidateReferenceDependents(registry_);
  auto& renderState = getRenderTreeState(registry_);
  const bool hasDirtyEntities = !registry_.view<DirtyFlagsComponent>().empty();

  if (!renderState.needsFullStyleRecompute && !renderState.needsFullRebuild && !hasDirtyEntities) {
    return true;
  }

  if (renderState.hasBeenBuilt) {
    RecordUnrenderedChangesBeforePrepare(registry_, renderState);
  }

  if (!tryRetainedUpdate(warningSink, scheduler)) {
    ++renderState.counters.fullRebuilds;
    ComputedComponentsResult rebuildResult =
        rebuildComputedComponents(renderState, warningSink, scheduler, shouldCancel);
    if (rebuildResult == ComputedComponentsResult::NeedsFullStyleRecompute) {
      renderState.requestFullStyleRecompute();
      rebuildResult = rebuildComputedComponents(renderState, warningSink, scheduler, shouldCancel);
    }
    if (rebuildResult == ComputedComponentsResult::Cancelled) {
      StyleSystem::discardComputedStylesForFullRestyle(registry_);
      renderState.needsFullRebuild = true;
      renderState.requestFullStyleRecompute();
      renderState.needsInstanceRebuild = true;
      renderState.computeEditedFrameStyles = nullptr;
      return false;
    }
    registry_.clear<DirtyFlagsComponent>();
    renderState.needsFullRebuild = false;
    renderState.needsFullStyleRecompute = false;
    renderState.needsInstanceRebuild = true;
  }
  renderState.computeEditedFrameStyles = nullptr;
  return true;
}

RenderingContext::ComputedComponentsResult RenderingContext::rebuildComputedComponents(
    RenderTreeState& renderState, ParseWarningSink& warningSink, StylePassScheduler scheduler,
    const std::function<bool()>& shouldCancel) {
  if (shouldCancel && shouldCancel()) {
    return ComputedComponentsResult::Cancelled;
  }
  ShadowTreeSystem::beginRebuild(registry_);
  if (auto* maskLayerBudget = registry_.ctx().find<ResolvedMaskLayerResourceBudget>()) {
    maskLayerBudget->reset();
  } else {
    registry_.ctx().emplace<ResolvedMaskLayerResourceBudget>();
  }
  const auto shadowView = registry_.view<ComputedShadowTreeComponent>();
  const std::vector<Entity> shadowHosts(shadowView.begin(), shadowView.end());
  for (const Entity entity : shadowHosts) {
    if (shouldCancel && shouldCancel()) {
      return ComputedComponentsResult::Cancelled;
    }
    if (!registry_.valid(entity)) {
      continue;
    }
    if (auto* shadow = registry_.try_get<ComputedShadowTreeComponent>(entity)) {
      createShadowTreeSystem().teardown(registry_, *shadow);
      ++renderState.counters.shadowTreeTeardowns;
    }
  }
  registry_.clear<ComputedShadowTreeComponent>();
  ShadowTreeSystem::destroyOrphanedInstances(registry_);
  // The size of an <svg>, or the <svg> an element is in, may have changed. Shadow trees and layout
  // read these on demand, so none may be left from the frame before.
  registry_.clear<ComputedViewBoxComponent>();
  registry_.clear<RenderingInstanceComponent>();
  ClearComputedClipPaths(registry_);
  registry_.clear<FontPaintDependenciesComponent>();

  // Animated presentation attributes are written straight into the cached computed styles (see
  // applyAnimationOverrides above), which is only sound while every pass rebuilds those styles
  // from their unanimated base. Keep documents carrying animation overrides on the whole-tree
  // restyle; every other document may use the dirty-entity style pass.
  //
  // Entities that the shadow-tree instantiation below creates are handled there: it flags the
  // fresh clones dirty so the dirty-entity pass populates their placeholder styles.
  if (!registry_.view<AnimatedValuesComponent>().empty()) {
    renderState.requestFullStyleRecompute();
  }

  return createComputedComponents(renderState, warningSink, scheduler, shouldCancel);
}

bool RenderingContext::tryRetainedUpdate(ParseWarningSink& warningSink,
                                         StylePassScheduler scheduler) {
  auto& renderState = getRenderTreeState(registry_);
  if (!renderState.retainedUpdatesEnabled || !renderState.hasBeenBuilt ||
      renderState.needsFullRebuild || renderState.needsFullStyleRecompute) {
    return false;
  }
  if (const auto apply = renderState.applyLiveStyleUpdate) {
    return apply(registry_, warningSink, scheduler);
  }
  const std::optional<RetainedUpdatePlan> plan = PlanRetainedUpdate(registry_);
  if (!plan) {
    return false;
  }

  ++renderState.counters.retainedUpdates;
  renderState.counters.retargetedUses += plan->retargetedUses.size();
  ApplyRetainedUpdate(registry_, *plan, warningSink, scheduler);
  registry_.clear<DirtyFlagsComponent>();
  // The instances still describe the previous frame; the next instantiation rebuilds them.
  renderState.needsInstanceRebuild = true;
  return true;
}

namespace {

/// The part of a stroke that can cover a point.
struct StrokePart {
  Path centerline;              ///< Path to stroke. Empty if the stroke has nothing near the point.
  std::optional<Path> outline;  ///< Outline of the stroke, or none to go by the distance instead.
};

/// The path of a stroke hit test, with its prepared bounds if there are any.
struct StrokeHitPath {
  const Path& path;
  const std::optional<Box2d>& bounds;
};

/// Whether \p point is further than \p distance from \p box along an axis. Returns false if a value
/// is NaN.
bool IsFurtherFromBox(const Box2d& box, const Vector2d& point, double distance) {
  return point.x < box.topLeft.x - distance || point.x > box.bottomRight.x + distance ||
         point.y < box.topLeft.y - distance || point.y > box.bottomRight.y + distance;
}

/// Whether \p point is not finite, or too far from the bounds of a path to be within \p reach of
/// it.
bool IsOutOfReach(const StrokeHitPath& hitPath, const Vector2d& point, double reach) {
  return !std::isfinite(point.x) || !std::isfinite(point.y) ||
         (hitPath.bounds && IsFurtherFromBox(*hitPath.bounds, point, reach));
}

/// Furthest that a stroke paints from its path, or infinity if that is too far for a number.
double StrokeReach(const StrokeStyle& stroke) {
  // Round caps and joins reach as far as butt caps and bevel joins.
  return StrokeCullHalfExtent(
      stroke.width, stroke.cap == LineCap::Square ? StrokeLinecap::Square : StrokeLinecap::Butt,
      stroke.join == LineJoin::Miter ? StrokeLinejoin::Miter : StrokeLinejoin::Bevel,
      stroke.miterLimit);
}

/// Returns the part of a stroke that is at most \p margin away from \p point, with its outline. The
/// commands of the path and the outline are charged to \p budget.
StrokePart StrokePartNearPoint(const StrokeHitPath& hitPath, const StrokeStyle& stroke,
                               const Vector2d& point, double margin, StrokeHitBudget& budget) {
  // No cap or join reaches past this distance, so the rest of the path cannot affect the result.
  const double reach = StrokeReach(stroke) + margin;
  if (IsOutOfReach(hitPath, point, reach)) {
    return StrokePart{};
  }
  budget.countVisitedCommands(hitPath.path.commands().size());
  budget.spend(hitPath.path.commands().size());
  StrokePart part{.centerline = PathPartNearPoint(hitPath.path, point, reach)};
  if (part.centerline.empty()) {
    return part;
  }
  bool usedCoarserOutline = false;
  bool outlineRefused = false;
  Path outline = part.centerline.strokeToFill(
      stroke, StrokeHitFlattenTolerance(part.centerline.bounds(), stroke.width),
      &usedCoarserOutline, &outlineRefused);
  if (!outline.empty()) {
    budget.spendOutline(outline.points().size(), usedCoarserOutline);
    part.outline = std::move(outline);
  } else if (!outlineRefused) {
    part.centerline = Path();  // Valid empty outline (e.g., zero-length stroke with no caps).
  } else {
    budget.spend(Path::kMaximumStrokeOutputPoints);  // The outline was refused for its size.
  }
  return part;
}

/// Largest factor by which \p destFromSource stretches a distance.
double LargestScale(const Transform2d& destFromSource) {
  const auto& m = destFromSource.data;
  return 0.5 * (std::hypot(m[0] + m[3], m[1] - m[2]) + std::hypot(m[0] - m[3], m[1] + m[2]));
}

/// Bounds of the control points of a segment.
Box2d SegmentHull(const Vector2d& start, std::span<const Vector2d> points) {
  Box2d hull = Box2d::CreateEmpty(start);
  for (const Vector2d& point : points) {
    hull.addPoint(point);
  }
  return hull;
}

/// Appends one segment as a subpath of its own.
void AppendSegment(PathBuilder& builder, Path::Verb verb, const Vector2d& start,
                   std::span<const Vector2d> points) {
  builder.moveTo(start);
  switch (verb) {
    case Path::Verb::QuadTo: builder.quadTo(points[0], points[1]); break;
    case Path::Verb::CurveTo: builder.curveTo(points[0], points[1], points[2]); break;
    default: builder.lineTo(points[0]); break;
  }
}

/// Whether a path passes within \p distance of \p documentPoint, as a distance in the document.
/// Used without budget, so it copies a limited number of segments near the point at a time.
bool PathIsWithinDocumentDistance(const StrokeHitPath& hitPath, const Vector2d& documentPoint,
                                  const Transform2d& entityFromDocument, double distance,
                                  StrokeHitBudget& budget) {
  constexpr std::size_t kMaximumCopiedPoints = 64 * 1024;
  const Vector2d point = entityFromDocument.transformPosition(documentPoint);
  const double reach = distance * LargestScale(entityFromDocument);
  if (IsOutOfReach(hitPath, point, reach)) {
    return false;
  }
  budget.countVisitedCommands(hitPath.path.commands().size());

  const Transform2d documentFromEntity = entityFromDocument.inverse();
  PathBuilder nearSegments;
  std::size_t copiedPoints = 0;
  const auto copiedSegmentsAreNear = [&] {
    copiedPoints = 0;
    return std::exchange(nearSegments, PathBuilder())
        .build()
        .transformed(documentFromEntity)
        .isOnPath(documentPoint, distance);
  };
  Vector2d current;
  for (const Path::Command& command : hitPath.path.commands()) {
    // A ClosePath has no points of its own, but refers to the start of its subpath.
    const std::span<const Vector2d> points = hitPath.path.points().subspan(
        command.pointIndex, std::max<std::size_t>(1, Path::pointsPerVerb(command.verb)));
    if (command.verb != Path::Verb::MoveTo &&
        !IsFurtherFromBox(SegmentHull(current, points), point, reach)) {
      AppendSegment(nearSegments, command.verb, current, points);
      copiedPoints += points.size() + 1;
    }
    current = points.back();
    if (copiedPoints >= kMaximumCopiedPoints && copiedSegmentsAreNear()) {
      return true;
    }
  }
  return copiedSegmentsAreNear();
}

/// Whether \p point, in the space of \p path, is in the area of a stroke.
bool StrokeContains(const StrokeHitPath& path, const StrokeStyle& stroke, const Vector2d& point,
                    bool buildOutline, StrokeHitBudget& budget) {
  if (!buildOutline) {
    return PathIsWithinDocumentDistance(path, point, Transform2d(), stroke.width * 0.5, budget);
  }
  const StrokePart part = StrokePartNearPoint(path, stroke, point, 0.0, budget);
  if (part.centerline.empty()) {
    return false;
  }
  return part.outline ? part.outline->isInside(point, FillRule::NonZero, 0.0)
                      : part.centerline.isOnPath(point, stroke.width * 0.5);
}

/// Whether \p documentPoint is at most \p tolerance outside the area of a stroke, as a distance in
/// the document. A tolerance that is not positive and finite has no such points, and neither has a
/// transform without a usable inverse.
bool StrokeIsWithinDocumentDistance(const StrokeHitPath& path, const StrokeStyle& stroke,
                                    const Vector2d& documentPoint,
                                    const Transform2d& entityFromDocument, double tolerance,
                                    bool buildOutline, StrokeHitBudget& budget) {
  // The document distance reaches furthest in the entity where the entity is drawn smallest.
  const double largestScale = LargestScale(entityFromDocument);
  const double margin = tolerance * largestScale;
  if (!std::isnormal(entityFromDocument.determinant()) || !std::isfinite(margin) || margin <= 0.0) {
    return false;
  }
  // Without an outline, take the stroke as equally wide in all directions, at its narrowest in the
  // document. This leaves out caps and joins. Under an uneven scale it can miss a point near a wide
  // side of the stroke, but it hits nothing further than the tolerance from a stroke with round
  // caps.
  const double distanceWithoutOutline = stroke.width * 0.5 / largestScale + tolerance;
  if (!buildOutline) {
    return PathIsWithinDocumentDistance(path, documentPoint, entityFromDocument,
                                        distanceWithoutOutline, budget);
  }
  const StrokePart part = StrokePartNearPoint(
      path, stroke, entityFromDocument.transformPosition(documentPoint), margin, budget);
  if (part.centerline.empty()) {
    return false;
  }

  const Transform2d documentFromEntity = entityFromDocument.inverse();
  if (part.outline) {
    return part.outline->transformed(documentFromEntity)
        .isInside(documentPoint, FillRule::NonZero, tolerance);
  }
  return part.centerline.transformed(documentFromEntity)
      .isOnPath(documentPoint, distanceWithoutOutline);
}

/// Whether a fill covers \p documentPoint, or is so close to it that the user of a pointer cannot
/// tell. The latter helps to hit a fill that is thinner than a pixel, also one without any area. It
/// reaches at most \p tolerance in the document, and no further than a tenth of a unit of the path.
bool FillContains(const Path& path, FillRule fillRule, const Vector2d& documentPoint,
                  const Transform2d& entityFromDocument, double tolerance) {
  constexpr double kMaximumEntityDistance = 0.1;
  if (!std::isnormal(entityFromDocument.determinant())) {
    return false;
  }
  const Transform2d documentFromEntity = entityFromDocument.inverse();
  const double nearDistance =
      std::isfinite(tolerance) && tolerance > 0.0
          ? std::min(tolerance, kMaximumEntityDistance * LargestScale(documentFromEntity))
          : 0.0;

  // Most points are far from the fill. Rule them out before the path is copied, with a distance
  // that is never too small for the tests below.
  const double reach = std::max(
      nearDistance, 2.0 * FillBoundaryTolerance(documentFromEntity.transformBox(path.bounds())));
  if (!path.isInside(entityFromDocument.transformPosition(documentPoint), fillRule,
                     reach * LargestScale(entityFromDocument))) {
    return false;
  }

  const Path documentPath = path.transformed(documentFromEntity);
  return HasFillAtPoint(documentPath, fillRule, documentPoint) ||
         (nearDistance > 0.0 && documentPath.isInside(documentPoint, fillRule, nearDistance));
}

}  // namespace

bool RenderingContext::HitGeometry::contains(const Vector2d& point, const Path* path,
                                             double strokeTolerance,
                                             StrokeHitBudget& budget) const {
  const Vector2d localPoint = entityFromDocumentTransform.transformPosition(point);
  if (textBounds) {
    return textBounds->contains(localPoint);
  }
  if (boundsOnly) {
    return documentBounds.contains(point);
  }
  if (path == nullptr) {
    return false;
  }
  if (testFill && documentBounds.contains(point) &&
      FillContains(*path, fillRule, point, entityFromDocumentTransform, strokeTolerance)) {
    return true;
  }
  if (!testStroke) {
    return false;
  }
  if (!(stroke.width > 0.0)) {
    return false;
  }
  // Both tests below use the same method, also if the first one spends the budget.
  const bool buildOutline = budget.allowsOutlineOf(path->commands().size());
  const StrokeHitPath hitPath{.path = *path, .bounds = pathBounds};
  if (StrokeContains(hitPath, stroke, localPoint, buildOutline, budget)) {
    return true;
  }
  return StrokeIsWithinDocumentDistance(hitPath, stroke, point, entityFromDocumentTransform,
                                        strokeTolerance, buildOutline, budget);
}

namespace {
void ConfigureHitPaint(Registry& registry, Entity entity, const ComputedStyleComponent& style,
                       const HitTestConfig& config, RenderingContext::HitGeometry& geometry) {
  const bool fillPainted = style.properties()->fill.get().value() != PaintServer::None();
  const bool strokePainted = style.properties()->stroke.get().value() != PaintServer::None();
  geometry.testFill = config.testFill && (!config.requirePaintedFill || fillPainted);
  geometry.testStroke = config.testStroke && (!config.requirePaintedStroke || strokePainted);
  const EntityHandle handle(registry, entity);
  if (geometry.testStroke) {
    geometry.stroke = SolidStrokeStyle(
        *style.properties(), LayoutSystem::resolveStrokeWidth(
                                 handle, handle, style.properties()->strokeWidth.get().value()));
  }
  geometry.fillRule = style.properties()->fillRule.get().value();
}

std::optional<Box2d> TextHitBounds([[maybe_unused]] Registry& registry,
                                   [[maybe_unused]] Entity entity,
                                   [[maybe_unused]] EntityHandle textData) {
#ifdef DONNER_TEXT_ENABLED
  // Shadow text retains its authored text-root component on the light entity.
  if (textData.all_of<TextRootComponent>() && registry.ctx().contains<TextEngine>()) {
    TextEngine& textEngine = registry.ctx().get<TextEngine>();
    if (registry.all_of<ShadowEntityComponent>(entity)) {
      const auto* text = textData.try_get<ComputedTextComponent>();
      if (text == nullptr) {
        return Box2d();
      }
      const auto styleContext = BuildShadowTextStyleContext(registry, entity, *text);
      if (!styleContext) {
        return Box2d();
      }
      return textEngine.computedInkBounds(textData, *styleContext);
    }
    return textEngine.computedInkBounds(textData);
  }
#endif
  return std::nullopt;
}

bool HasLoadedImageContent(EntityHandle dataHandle) {
  if (const auto* loadedRaster = dataHandle.try_get<LoadedImageComponent>();
      loadedRaster != nullptr && loadedRaster->image.has_value()) {
    return true;
  }
  const auto* loadedSvg = dataHandle.try_get<LoadedSVGImageComponent>();
  return loadedSvg != nullptr && loadedSvg->subDocument != nullptr;
}

Box2d SizedElementHitBox(Registry& registry, Entity entity, EntityHandle dataHandle) {
  const EntityHandle child(registry, entity);
  if (const auto* sized = child.try_get<ComputedShadowSizedElementComponent>()) {
    return sized->bounds;
  }
  if (const auto* sized = child.try_get<ComputedSizedElementComponent>()) {
    return sized->bounds;
  }
  if (const auto* sized = dataHandle.try_get<ComputedSizedElementComponent>()) {
    return sized->bounds;
  }
  return Box2d();
}

std::optional<Box2d> ImageHitBounds(Registry& registry, const RenderingInstanceComponent& instance,
                                    Entity entity, PointerEvents pointerEvents, HitTestMode mode) {
  const EntityHandle dataHandle = instance.dataHandle(registry);
  const auto* type = dataHandle.try_get<ElementTypeComponent>();
  if (type == nullptr || type->type() != ElementType::Image) {
    return std::nullopt;
  }
  const bool allowUnloaded =
      mode == HitTestMode::EditorSelection || pointerEvents == PointerEvents::BoundingBox;
  if (!allowUnloaded && !HasLoadedImageContent(dataHandle)) {
    return Box2d();
  }
  return SizedElementHitBox(registry, entity, dataHandle);
}

std::optional<Box2d> LocalHitBounds(Registry& registry, const RenderingInstanceComponent& instance,
                                    Entity entity, PointerEvents pointerEvents, HitTestMode mode) {
  if (const auto textBounds = TextHitBounds(registry, entity, instance.dataHandle(registry))) {
    return textBounds;
  }
  return ImageHitBounds(registry, instance, entity, pointerEvents, mode);
}

bool IsHitTestableInstance(const Registry& registry, const RenderingInstanceComponent* instance,
                           Entity entity) {
  return instance != nullptr && !instance->feImageFragment &&
         RenderingContext::EventTargetEntity(registry, entity) != entt::null;
}
}  // namespace

Entity RenderingContext::EventTargetEntity(const Registry& registry, Entity entity) {
  // A `<use>` shadow root is attached under the element that instantiated it, while offscreen
  // roots are detached, so only `<use>` content walks out of its shadow tree.
  while (entity != entt::null && registry.all_of<ShadowEntityComponent>(entity)) {
    const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
    entity = tree != nullptr ? tree->parent() : Entity(entt::null);
  }
  return entity;
}

std::vector<Entity> RenderingContext::ShadowEventPath(const Registry& registry, Entity hit) {
  std::vector<Entity> result;
  while (const auto* shadow = registry.try_get<ShadowEntityComponent>(hit)) {
    if (result.size() == 128) {
      return {};
    }
    result.push_back(shadow->lightEntity);
    const auto* tree = registry.try_get<donner::components::TreeComponent>(hit);
    if (!tree || tree->parent() == entt::null) {
      return {};
    }
    hit = tree->parent();
  }
  return result;
}

std::optional<std::pair<Entity, Transform2d>> RenderingContext::useReference(Entity use) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, sink);
  const auto* tree = registry_.try_get<ComputedShadowTreeComponent>(use);
  if (!tree || !tree->mainBranch || tree->mainBranch->shadowRoot() == entt::null) {
    return std::nullopt;
  }
  const Entity source = tree->mainLightRoot();
  const Transform2d sourceFromLocal =
      LayoutSystem().getEntityFromWorldTransform(EntityHandle(registry_, source));
  const Transform2d instanceFromLocal = LayoutSystem().getEntityFromWorldTransform(
      EntityHandle(registry_, tree->mainBranch->shadowRoot()));
  if (sourceFromLocal.determinant() == 0.0 || instanceFromLocal.determinant() == 0.0) {
    return std::nullopt;
  }
  const Transform2d instanceFromSource = sourceFromLocal.inverse() * instanceFromLocal;
  if (!std::ranges::all_of(instanceFromSource.data,
                           [](double value) { return std::isfinite(value); })) {
    return std::nullopt;
  }
  return std::pair(source, instanceFromSource);
}

std::optional<Box2d> RenderingContext::useWorldBounds(Entity use) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, sink);
  const auto* tree = registry_.try_get<ComputedShadowTreeComponent>(use);
  if (!tree || !tree->mainBranch || tree->mainBranch->shadowRoot() == entt::null) {
    return std::nullopt;
  }
  return ShapeSystem().getShapeWorldBounds(EntityHandle(registry_, tree->mainBranch->shadowRoot()),
                                           /*includeStroke=*/true);
}

std::vector<Box2d> RenderingContext::sharedUseWorldBounds(Entity use) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, sink);
  std::vector<Box2d> bounds;
  const auto* tree = registry_.try_get<ComputedShadowTreeComponent>(use);
  if (!tree || tree->mainLightRoot() == entt::null) {
    return bounds;
  }
  const auto candidates =
      registry_.view<const ComputedShadowTreeComponent, const RenderingInstanceComponent>();
  for (Entity candidate : candidates) {
    const auto& instance = candidates.get<const RenderingInstanceComponent>(candidate);
    const auto& shadow = candidates.get<const ComputedShadowTreeComponent>(candidate);
    if (candidate == use || !instance.visible || instance.feImageFragment ||
        shadow.mainLightRoot() != tree->mainLightRoot() ||
        shadow.mainBranch->shadowRoot() == entt::null ||
        EventTargetEntity(registry_, candidate) == entt::null) {
      continue;
    }
    if (const auto box = ShapeSystem().getShapeWorldBounds(
            EntityHandle(registry_, shadow.mainBranch->shadowRoot()), /*includeStroke=*/true)) {
      bounds.push_back(*box);
    }
  }
  return bounds;
}

namespace {

void AppendFiniteTransform(std::vector<Transform2d>& transforms, const Transform2d& transform) {
  if (std::ranges::all_of(transform.data, [](double value) { return std::isfinite(value); })) {
    transforms.push_back(transform);
  }
}

}  // namespace

std::vector<Transform2d> RenderingContext::sharedUseTransforms(Entity use) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, sink);
  std::vector<Transform2d> transforms;
  const auto* tree = registry_.try_get<ComputedShadowTreeComponent>(use);
  if (!tree || tree->mainLightRoot() == entt::null) {
    return transforms;
  }
  const Entity source = tree->mainLightRoot();
  const Transform2d sourceFromLocal =
      LayoutSystem().getEntityFromWorldTransform(EntityHandle(registry_, source));
  if (sourceFromLocal.determinant() == 0.0) {
    return transforms;
  }
  const auto candidates =
      registry_.view<const ComputedShadowTreeComponent, const RenderingInstanceComponent>();
  for (Entity candidate : candidates) {
    const auto& instance = candidates.get<const RenderingInstanceComponent>(candidate);
    const auto& shadow = candidates.get<const ComputedShadowTreeComponent>(candidate);
    if (candidate == use || !instance.visible || instance.feImageFragment ||
        shadow.mainLightRoot() != source || shadow.mainBranch->shadowRoot() == entt::null ||
        EventTargetEntity(registry_, candidate) == entt::null) {
      continue;
    }
    const Transform2d instanceFromLocal = LayoutSystem().getEntityFromWorldTransform(
        EntityHandle(registry_, shadow.mainBranch->shadowRoot()));
    const Transform2d instanceFromSource = sourceFromLocal.inverse() * instanceFromLocal;
    AppendFiniteTransform(transforms, instanceFromSource);
  }
  return transforms;
}

std::vector<std::optional<Box2d>> RenderingContext::useContentWorldBounds(
    Entity use, std::span<const Entity> lightEntities) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, sink);
  std::vector<std::optional<Box2d>> result(lightEntities.size());
  std::unordered_map<Entity, std::size_t> requested;
  requested.reserve(lightEntities.size());
  for (std::size_t i = 0; i < lightEntities.size(); ++i) {
    requested.emplace(lightEntities[i], i);
  }
  for (const Entity occurrence : registry_.view<const ShadowEntityComponent>()) {
    const auto& shadow = registry_.get<const ShadowEntityComponent>(occurrence);
    const auto found = requested.find(shadow.lightEntity);
    if (found == requested.end() || EventTargetEntity(registry_, occurrence) != use) {
      continue;
    }
    Entity boundsRoot = occurrence;
    if (const auto* nested = registry_.try_get<ComputedShadowTreeComponent>(occurrence);
        nested && nested->mainBranch && nested->mainBranch->shadowRoot() != entt::null) {
      boundsRoot = nested->mainBranch->shadowRoot();
    }
    if (const auto bounds = ShapeSystem().getShapeWorldBounds(EntityHandle(registry_, boundsRoot),
                                                              /*includeStroke=*/true)) {
      auto& destination = result[found->second];
      destination = destination ? std::make_optional(Box2d::Union(*destination, *bounds)) : bounds;
    }
  }
  return result;
}

namespace {

std::vector<Entity> SharedUseOccurrences(Registry& registry, Entity use) {
  const auto* tree = registry.try_get<ComputedShadowTreeComponent>(use);
  if (!tree || tree->mainLightRoot() == entt::null) {
    return {};
  }
  std::vector<Entity> result{use};
  const Entity source = tree->mainLightRoot();
  const auto candidates =
      registry.view<const ComputedShadowTreeComponent, const RenderingInstanceComponent>();
  for (Entity candidate : candidates) {
    const auto& instance = candidates.get<const RenderingInstanceComponent>(candidate);
    const auto& shadow = candidates.get<const ComputedShadowTreeComponent>(candidate);
    if (candidate != use && instance.visible && !instance.feImageFragment &&
        shadow.mainLightRoot() == source && shadow.mainBranch &&
        shadow.mainBranch->shadowRoot() != entt::null &&
        RenderingContext::EventTargetEntity(registry, candidate) != entt::null) {
      result.push_back(candidate);
    }
  }
  return result;
}

std::vector<std::optional<Box2d>> RequestedOccurrenceBounds(Registry& registry,
                                                            std::span<const Entity> occurrences,
                                                            std::span<const Entity> lightEntities) {
  std::vector<std::optional<Box2d>> result(occurrences.size());
  std::unordered_map<Entity, std::size_t> occurrenceIndices;
  occurrenceIndices.reserve(occurrences.size());
  for (std::size_t i = 0; i < occurrences.size(); ++i) {
    occurrenceIndices.emplace(occurrences[i], i);
  }
  const std::unordered_set<Entity> requested(lightEntities.begin(), lightEntities.end());
  for (const Entity shadowEntity : registry.view<const ShadowEntityComponent>()) {
    const auto& shadow = registry.get<const ShadowEntityComponent>(shadowEntity);
    const auto occurrence =
        occurrenceIndices.find(RenderingContext::EventTargetEntity(registry, shadowEntity));
    if (!requested.contains(shadow.lightEntity) || occurrence == occurrenceIndices.end()) {
      continue;
    }
    Entity boundsRoot = shadowEntity;
    if (const auto* nested = registry.try_get<ComputedShadowTreeComponent>(shadowEntity);
        nested && nested->mainBranch && nested->mainBranch->shadowRoot() != entt::null) {
      boundsRoot = nested->mainBranch->shadowRoot();
    }
    if (const auto bounds = ShapeSystem().getShapeWorldBounds(EntityHandle(registry, boundsRoot),
                                                              /*includeStroke=*/true)) {
      auto& destination = result[occurrence->second];
      destination = destination ? std::make_optional(Box2d::Union(*destination, *bounds)) : bounds;
    }
  }
  return result;
}

}  // namespace

std::vector<std::optional<Box2d>> RenderingContext::sharedUseContentWorldBounds(
    Entity use, std::span<const Entity> lightEntities) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, sink);
  const std::vector<Entity> occurrences = SharedUseOccurrences(registry_, use);
  return RequestedOccurrenceBounds(registry_, occurrences, lightEntities);
}

namespace {

bool BoxOverlapsRect(const Box2d& bounds, const Box2d& rect) {
  return bounds.topLeft.x <= rect.bottomRight.x && bounds.bottomRight.x >= rect.topLeft.x &&
         bounds.topLeft.y <= rect.bottomRight.y && bounds.bottomRight.y >= rect.topLeft.y;
}

bool BoxCrossesRect(const Box2d& bounds, const Box2d& rect) {
  return BoxOverlapsRect(bounds, rect) &&
         !(bounds.contains(rect.topLeft) && bounds.contains(rect.bottomRight));
}

bool BoxEnclosedByRect(const Box2d& bounds, const Box2d& rect) {
  // Allow for rounding in the transform between the two spaces.
  const Box2d tolerantRect = rect.inflatedBy(1e-6);
  return tolerantRect.contains(bounds.topLeft) && tolerantRect.contains(bounds.bottomRight);
}

bool FilledPathMatchesRect(const Path& path, FillRule fillRule, const Transform2d& rectFromPath,
                           const Box2d& rect, RectMatch match) {
  const Box2d bounds = path.transformedBounds(rectFromPath);
  if (match == RectMatch::Encloses) {
    return BoxEnclosedByRect(bounds, rect);
  }
  if (!BoxOverlapsRect(bounds, rect)) {
    return false;
  }
  if (match == RectMatch::Marquee) {
    return FilledPathIntersectsRect(path, fillRule, rectFromPath, rect);
  }
  // FilledPathIntersectsRect skips a rectangle that lies wholly inside the fill, where any one of
  // its corners is inside too.
  const Path pathInRectSpace = path.transformed(rectFromPath);
  return FilledPathIntersectsRect(pathInRectSpace, fillRule, Transform2d(), rect) ||
         IsPointInFillArea(pathInRectSpace, fillRule, rect.topLeft);
}

bool LocalBoundsMatchRect(const Box2d& localBounds, const Transform2d& rectFromLocal,
                          const Box2d& rect, RectMatch match) {
  return FilledPathMatchesRect(PathBuilder().addRect(localBounds).build(), FillRule::NonZero,
                               rectFromLocal, rect, match);
}

/// Match the area that a path fills, for the DOM queries.
/// @return Whether it matches, or `std::nullopt` if the path fills nothing that could match.
std::optional<bool> FilledAreaMatchesRect(const Path& path, FillRule fillRule,
                                          const Transform2d& rectFromPath, const Box2d& rect,
                                          RectMatch match) {
  const Box2d bounds = path.transformedBounds(rectFromPath);
  if (!BoxOverlapsRect(bounds, rect)) {
    return false;
  }
  const bool encloses = match == RectMatch::Encloses;
  const Box2d aroundPath = bounds.inflatedBy(1.0);

  // Any area inside the rectangle settles an intersection, and any area outside it rules out an
  // enclosure. If the whole path is inside, any area at all settles both.
  const bool pathInside = BoxEnclosedByRect(bounds, rect);
  const RectSide side = encloses && !pathInside ? RectSide::Outside : RectSide::Inside;
  if (SampledEdgeHasFill(path, fillRule, rectFromPath, pathInside ? aroundPath : rect, side)) {
    return side == RectSide::Inside;
  }

  const FilledArea area =
      FindFilledArea(path, fillRule, rectFromPath, encloses ? aroundPath : rect);
  if (area.tooComplex) {
    // Too many edges are near the rectangle to tell, so assume that the path fills some area there.
    return !encloses || pathInside;
  }
  if (!area.bounds) {
    return std::nullopt;
  }
  return !encloses || BoxEnclosedByRect(*area.bounds, rect);
}

/// Whether a stroke could reach the rectangle, judged without building its outline.
bool StrokeMayReachRect(const ComputedStyleComponent& style, const Path& path,
                        const Transform2d& documentFromLocal, double strokeWidth, const Box2d& rect,
                        const Transform2d& rectFromDocument) {
  const auto& properties = *style.properties();
  const double reach = StrokeCullHalfExtent(strokeWidth, properties.strokeLinecap.get().value(),
                                            properties.strokeLinejoin.get().value(),
                                            properties.strokeMiterlimit.get().value());
  if (!std::isfinite(reach)) {
    return true;
  }
  // The width applies in local space, or in document space for a non-scaling stroke. Covering both
  // keeps this independent of `vector-effect`.
  const Box2d documentBounds =
      Box2d::Union(documentFromLocal.transformBox(path.bounds().inflatedBy(reach)),
                   path.transformedBounds(documentFromLocal).inflatedBy(reach));
  return BoxOverlapsRect(rectFromDocument.transformBox(documentBounds), rect);
}

/// Match a stroke without its outline, by the bounds of the path segments, widened by half the
/// stroke width. This can match beside a diagonal segment, and leaves out miter joins.
bool WidenedSegmentsMatchRect(const Path& path, const Transform2d& documentFromLocal,
                              double strokeWidth, const Box2d& rect,
                              const Transform2d& rectFromDocument, RectMatch match) {
  const Transform2d rectFromLocal = documentFromLocal * rectFromDocument;
  // As above, the width can apply in either space.
  const double halfWidth =
      0.5 * strokeWidth * std::max(LargestScale(rectFromLocal), LargestScale(rectFromDocument));
  if (match == RectMatch::Encloses) {
    return BoxEnclosedByRect(path.transformedBounds(rectFromLocal).inflatedBy(halfWidth), rect);
  }
  Vector2d current;
  for (const Path::Command& command : path.commands()) {
    // A ClosePath has no points of its own, but refers to the start of its subpath.
    const std::span<const Vector2d> points = path.points().subspan(
        command.pointIndex, std::max<std::size_t>(1, Path::pointsPerVerb(command.verb)));
    if (command.verb != Path::Verb::MoveTo &&
        BoxOverlapsRect(
            rectFromLocal.transformBox(SegmentHull(current, points)).inflatedBy(halfWidth), rect)) {
      return true;
    }
    current = points.back();
  }
  return false;
}

bool StrokeMatchesRect(EntityHandle child, const Path& path, const Transform2d& documentFromLocal,
                       double strokeWidth, const Box2d& rect, const Transform2d& rectFromDocument,
                       RectMatch match, StrokeHitBudget& budget) {
  if (!StrokeMayReachRect(child.get<ComputedStyleComponent>(), path, documentFromLocal, strokeWidth,
                          rect, rectFromDocument)) {
    return false;
  }
  if (budget.allowsOutlineOf(path.commands().size())) {
    budget.spend(path.commands().size());
    // The caller already accounts for the paint: `pointer-events: stroke` tests unpainted strokes.
    bool usedCoarserOutline = false;
    bool outlineRefused = false;
    const Path outline = ShapeSystem().strokeOutlineInWorld(child, path, documentFromLocal,
                                                            /*includeUnpainted=*/true,
                                                            &usedCoarserOutline, &outlineRefused);
    if (!outline.empty()) {
      budget.spendOutline(outline.points().size(), usedCoarserOutline);
      return FilledPathMatchesRect(outline, FillRule::NonZero, rectFromDocument, rect, match);
    }
    if (!outlineRefused) {
      return false;  // Valid empty outline (e.g., zero-length stroke with no caps).
    }
    budget.spend(Path::kMaximumStrokeOutputPoints);  // The outline was refused for its size.
  }
  return WidenedSegmentsMatchRect(path, documentFromLocal, strokeWidth, rect, rectFromDocument,
                                  match);
}

/// Match the fill of a shape. For the DOM queries, a fill without area is not sensitive.
/// @return Whether it matches, or `std::nullopt` if there is no fill to test.
std::optional<bool> FillMatchesRect(const RenderingContext::HitGeometry& geometry, const Path& path,
                                    const Transform2d& documentFromLocal, const Box2d& rect,
                                    const Transform2d& rectFromDocument, RectMatch match) {
  if (!geometry.testFill) {
    return std::nullopt;
  }
  if (match == RectMatch::Marquee) {
    return BoxOverlapsRect(geometry.documentBounds, rect) &&
           FilledPathIntersectsRect(path, geometry.fillRule, documentFromLocal, rect);
  }
  return FilledAreaMatchesRect(path, geometry.fillRule, documentFromLocal * rectFromDocument, rect,
                               match);
}

/// Match the fill and stroke of a shape. Any part is enough to intersect the rectangle, but all
/// parts have to be enclosed by it.
bool ShapeMatchesRect(EntityHandle child, const RenderingContext::HitGeometry& geometry,
                      const Path& path, const Transform2d& documentFromLocal, const Box2d& rect,
                      const Transform2d& rectFromDocument, RectMatch match,
                      StrokeHitBudget& budget) {
  const std::optional<bool> fillMatches =
      FillMatchesRect(geometry, path, documentFromLocal, rect, rectFromDocument, match);
  const bool fillDecides = fillMatches == (match != RectMatch::Encloses);
  if (fillDecides || !geometry.testStroke || geometry.stroke.width <= 0.0) {
    return fillMatches.value_or(false);
  }
  return StrokeMatchesRect(child, path, documentFromLocal, geometry.stroke.width, rect,
                           rectFromDocument, match, budget);
}

/// Whether content with this transform has an area to match. The DOM queries also find content that
/// has a very small scale.
bool CanMatchAtScale(const Transform2d& documentFromLocal, RectMatch match) {
  const double determinant = documentFromLocal.determinant();
  const double minimumDeterminant = match == RectMatch::Marquee ? 1e-12 : 0.0;
  return std::isfinite(determinant) && determinant != 0.0 &&
         std::abs(determinant) >= minimumDeterminant;
}

bool HitGeometryMatchesRect(EntityHandle child, const RenderingContext::HitGeometry& geometry,
                            const Path* path, const Box2d& rect,
                            const Transform2d& rectFromDocument, RectMatch match,
                            StrokeHitBudget& budget) {
  const Transform2d documentFromLocal = geometry.entityFromDocumentTransform.inverse();
  if (!CanMatchAtScale(documentFromLocal, match)) {
    return false;
  }
  const Transform2d rectFromLocal = documentFromLocal * rectFromDocument;
  if (geometry.textBounds) {
    return LocalBoundsMatchRect(*geometry.textBounds, rectFromLocal, rect, match);
  }
  if (!path) {
    if (match == RectMatch::Marquee) {
      return geometry.boundsOnly && BoxCrossesRect(geometry.documentBounds, rect);
    }
    // `pointer-events: bounding-box` also gives groups bounds, but the DOM queries only test
    // graphics elements, so what is left is `foreignObject`.
    Registry& registry = *child.registry();
    const EntityHandle data = child.get<RenderingInstanceComponent>().dataHandle(registry);
    return geometry.boundsOnly &&
           data.get<ElementTypeComponent>().type() == ElementType::ForeignObject &&
           LocalBoundsMatchRect(SizedElementHitBox(registry, child.entity(), data), rectFromLocal,
                                rect, match);
  }
  return geometry.boundsOnly ? LocalBoundsMatchRect(path->bounds(), rectFromLocal, rect, match)
                             : ShapeMatchesRect(child, geometry, *path, documentFromLocal, rect,
                                                rectFromDocument, match, budget);
}

}  // namespace

std::vector<Entity> RenderingContext::findUseIntersections(Entity use, const Box2d& rect,
                                                           std::size_t maximumHits) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, sink);
  const auto* tree = registry_.try_get<ComputedShadowTreeComponent>(use);
  std::vector<Entity> hits;
  if (!tree || !tree->mainBranch || tree->mainBranch->shadowRoot() == entt::null) {
    return hits;
  }
  StrokeHitBudget budget = StrokeHitBudget::ForRectQuery();
  donner::components::ForAllChildrenRecursivePruned(
      EntityHandle(registry_, tree->mainBranch->shadowRoot()), [&](EntityHandle child) {
        if (hits.size() >= maximumHits) {
          return false;
        }
        HitGeometry geometry;
        const Path* path = nullptr;
        if (prepareHitGeometry(child.entity(), geometry, path, HitTestMode::EditorSelection) &&
            HitGeometryMatchesRect(child, geometry, path, rect, Transform2d(), RectMatch::Marquee,
                                   budget)) {
          hits.push_back(child.entity());
        }
        return hits.size() < maximumHits;
      });
  return hits;
}

bool RenderingContext::matchesRect(Entity entity, const Box2d& rect,
                                   const Transform2d& rectFromDocument, RectMatch match,
                                   StrokeHitBudget& budget) {
  // Intersecting outlines needs an area in common. A negligible margin gives a line or a point one,
  // and finds shapes that only touch the rectangle, like Chromium does.
  constexpr double kTouchMargin = 1e-3;
  const Box2d testRect = match == RectMatch::Intersects ? rect.inflatedBy(kTouchMargin) : rect;
  Entity root = entity;
  if (const auto* tree = registry_.try_get<ComputedShadowTreeComponent>(entity);
      tree && tree->mainBranch && tree->mainBranch->shadowRoot() != entt::null) {
    root = tree->mainBranch->shadowRoot();
  }
  bool matches = false;
  donner::components::ForAllChildrenRecursivePruned(
      EntityHandle(registry_, root), [&](EntityHandle child) {
        HitGeometry geometry;
        const Path* path = nullptr;
        matches = matches || (prepareHitGeometry(child.entity(), geometry, path) &&
                              HitGeometryMatchesRect(child, geometry, path, testRect,
                                                     rectFromDocument, match, budget));
        return !matches;
      });
  return matches;
}

bool RenderingContext::prepareHitGeometry(Entity entity, HitGeometry& geometry, const Path*& path,
                                          HitTestMode mode) {
  path = nullptr;
  const auto* instance = registry_.try_get<RenderingInstanceComponent>(entity);
  if (!IsHitTestableInstance(registry_, instance, entity)) {
    return false;
  }
  ParseWarningSink sink = ParseWarningSink::Disabled();
  const auto& style = StyleSystem().computeStyle(EntityHandle(registry_, entity), sink);
  const PointerEvents pointerEvents = mode == HitTestMode::EditorSelection
                                          ? PointerEvents::VisiblePainted
                                          : style.properties()->pointerEvents.get().value();
  const HitTestConfig config = configFromPointerEvents(pointerEvents);
  if (pointerEvents == PointerEvents::None || (config.requireVisible && !instance->visible)) {
    return false;
  }
  ConfigureHitPaint(registry_, entity, style, config, geometry);
  geometry.entityFromDocumentTransform =
      LayoutSystem().getEntityFromWorldTransform(EntityHandle(registry_, entity)).inverse();
  geometry.textBounds = LocalHitBounds(registry_, *instance, entity, pointerEvents, mode);
  if (geometry.textBounds) {
    return !geometry.textBounds->isEmpty();
  }
  const auto bounds = ShapeSystem().getShapeWorldBounds(EntityHandle(registry_, entity));
  if (!bounds) {
    return false;
  }
  geometry.documentBounds = bounds->inflatedBy(geometry.stroke.width);
  // A frame bound to a `foreignObject` paints the whole rectangle.
  geometry.boundsOnly = pointerEvents == PointerEvents::BoundingBox ||
                        instance->dataHandle(registry_).all_of<RenderTargetComponent>();
  if (const auto* computed = ShapeSystem().createComputedPathIfShape(
          EntityHandle(registry_, entity), FontMetrics(), sink)) {
    path = &computed->spline;
    geometry.pathBounds = computed->localBounds();
  }
  return true;
}

bool RenderingContext::hitTestEntity(Entity entity, const Vector2d& point, HitTestMode mode,
                                     double strokeTolerance, StrokeHitBudget& budget) {
  HitGeometry geometry;
  const Path* path = nullptr;
  return prepareHitGeometry(entity, geometry, path, mode) &&
         geometry.contains(point, path, strokeTolerance, budget);
}

std::optional<std::vector<RenderingContext::HitRecord>> RenderingContext::captureHitGeometry(
    std::size_t maximumRecords, std::size_t maximumPathBytes) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, sink);
  maximumRecords = std::min<std::size_t>(maximumRecords, 65536);
  maximumPathBytes = std::min<std::size_t>(maximumPathBytes, 32 * 1024 * 1024);
  std::size_t visited = 0;
  std::size_t retainedBytes = 0;
  std::vector<HitRecord> records;
  auto view = registry_.view<RenderingInstanceComponent>();
  for (auto it = view.rbegin(); it != view.rend(); ++it) {
    if (++visited > maximumRecords) {
      return std::nullopt;
    }
    HitGeometry geometry;
    const Path* path = nullptr;
    if (!prepareHitGeometry(*it, geometry, path)) {
      continue;
    }
    const auto bytes = path != nullptr ? path->retainedBytes() : std::optional<std::size_t>(0);
    if (!bytes || *bytes > maximumPathBytes - retainedBytes) {
      return std::nullopt;
    }
    retainedBytes += *bytes;
    records.push_back(HitRecord{*it, geometry, path != nullptr ? *path : Path()});
  }
  return records;
}

Entity RenderingContext::findIntersecting(const Vector2d& point, HitTestMode mode,
                                          double strokeTolerance) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, disabledSink);

  StrokeHitBudget budget;
  // Brute-force reverse scan.
  auto view = registry_.view<RenderingInstanceComponent>();
  for (auto it = view.rbegin(); it != view.rend(); ++it) {
    if (hitTestEntity(*it, point, mode, strokeTolerance, budget)) {
      return *it;
    }
  }

  return entt::null;
}

std::vector<Entity> RenderingContext::findAllIntersecting(const Vector2d& point, HitTestMode mode,
                                                          double strokeTolerance) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, disabledSink);

  StrokeHitBudget budget;
  std::vector<Entity> results;

  auto view = registry_.view<RenderingInstanceComponent>();
  for (auto it = view.rbegin(); it != view.rend(); ++it) {
    if (hitTestEntity(*it, point, mode, strokeTolerance, budget)) {
      results.push_back(*it);
    }
  }

  return results;
}

std::vector<Entity> RenderingContext::findIntersectingRect(const Box2d& rect) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, disabledSink);

  std::vector<Entity> results;

  // Brute-force scan in reverse draw order.
  auto view = registry_.view<RenderingInstanceComponent>();
  for (auto it = view.rbegin(); it != view.rend(); ++it) {
    const auto& instance = view.get<RenderingInstanceComponent>(*it);
    // feImage fragment instances are drawn only into their fragment, not into the document.
    if (instance.dataEntity == entt::null || instance.feImageFragment) {
      continue;
    }

    const auto bounds = ShapeSystem().getShapeWorldBounds(instance.styleHandle(registry_));
    if (bounds && bounds->topLeft.x <= rect.bottomRight.x &&
        bounds->bottomRight.x >= rect.topLeft.x && bounds->topLeft.y <= rect.bottomRight.y &&
        bounds->bottomRight.y >= rect.topLeft.y) {
      results.push_back(*it);
    }
  }

  return results;
}

std::optional<Box2d> RenderingContext::getWorldBounds(Entity entity) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  instantiateRenderTree(false, disabledSink);

  const auto* instance = registry_.try_get<RenderingInstanceComponent>(entity);
  if (!instance || instance->dataEntity == entt::null) {
    return std::nullopt;
  }

  return ShapeSystem().getShapeWorldBounds(instance->styleHandle(registry_));
}

namespace {

/// Marks the shadow root of an feImage fragment whose instantiation produced no rendering
/// instances (for example a target with `display: none`, or an empty group). Cleared with the
/// rendering instances, so a later instantiation runs again.
struct FeImageFragmentWithoutContentTag {};

}  // namespace

void RenderingContext::invalidateRenderTree() {
  registry_.clear<RenderingInstanceComponent>();
  registry_.clear<FeImageFragmentWithoutContentTag>();
  ClearComputedClipPaths(registry_);
  auto& renderState = getRenderTreeState(registry_);
  renderState.needsFullRebuild = true;
  renderState.requestFullStyleRecompute();
}

bool RenderingContext::setMedia(const css::MediaSettings& settings,
                                std::optional<Vector2d> viewport) {
  auto& documentContext = registry_.ctx().get<SVGDocumentContext>();
  documentContext.mediaSettings = settings;
  documentContext.mediaViewport = viewport;
  if (!UpdateStylesheetMedia(registry_)) {
    return false;
  }
  invalidateRenderTree();
  return true;
}

// 1. Setup shadow trees
// 2. Evaluate and propagate styles
// 3. Instantiate shadow trees and propagate style information to them
// 4. Determine element sizes and layout
// 5. Compute transforms
// 6. Decompose shapes to paths
// 7. Resolve fill and stroke references (paints)
// 8. Resolve filter references
namespace {

bool InstantiateStyledPaintTrees(Registry& registry, ParseWarningSink& warningSink,
                                 const std::function<bool()>& shouldCancel) {
  MaskShadowBranchState maskBranchState;
  for (auto view = registry.view<ComputedStyleComponent>(); auto entity : view) {
    if (shouldCancel && shouldCancel()) {
      return false;
    }
    auto [styleComponent] = view.get(entity);

    const auto& properties = *styleComponent.properties();

    InstantiatePaintShadowTree(registry, entity, ShadowBranchType::OffscreenFill,
                               StyleSystem::localPaintForInstantiation(styleComponent, false),
                               warningSink);
    InstantiatePaintShadowTree(registry, entity, ShadowBranchType::OffscreenStroke,
                               StyleSystem::localPaintForInstantiation(styleComponent, true),
                               warningSink);
    InstantiateMaskShadowTree(registry, entity, styleComponent, maskBranchState);
    InstantiateMarkerShadowTree(registry, entity, ShadowBranchType::OffscreenMarkerStart,
                                properties.markerStart.get(), warningSink);
    InstantiateMarkerShadowTree(registry, entity, ShadowBranchType::OffscreenMarkerMid,
                                properties.markerMid.get(), warningSink);
    InstantiateMarkerShadowTree(registry, entity, ShadowBranchType::OffscreenMarkerEnd,
                                properties.markerEnd.get(), warningSink);
  }
  return true;
}

void PopulateAndStyleOffscreenBranch(Registry& registry, Entity entity, ShadowBranchType branchType,
                                     Entity targetEntity, const RcString& href,
                                     ParseWarningSink& warningSink) {
  auto& computedShadow = registry.get_or_emplace<ComputedShadowTreeComponent>(entity);
  const std::optional<size_t> maybeInstanceIndex = createShadowTreeSystem().populateInstance(
      EntityHandle(registry, entity), computedShadow, branchType, targetEntity, href, warningSink);
  if (maybeInstanceIndex) {
    // Apply styles to the tree.
    const std::span<const Entity> shadowEntities =
        computedShadow.offscreenShadowEntities(maybeInstanceIndex.value());
    StyleSystem().computeStylesFor(registry, shadowEntities, warningSink);
  }
}

void PopulateOffscreenPaintTrees(Registry& registry, ParseWarningSink& warningSink) {
  for (auto view = registry.view<OffscreenShadowTreeComponent>(); auto entity : view) {
    if (IsShadowBudgetRejected(registry)) {
      return;
    }
    auto [offscreenTree] = view.get(entity);
    for (auto [branchType, ref] : offscreenTree.branches()) {
      if (IsShadowBudgetRejected(registry)) {
        return;
      }
      if (auto targetEntity = offscreenTree.branchTargetEntity(registry, branchType)) {
        PopulateAndStyleOffscreenBranch(registry, entity, branchType, targetEntity.value(),
                                        ref.href, warningSink);
      } else {
        // We had a href but it failed to resolve.
        ParseDiagnostic err;
        err.reason =
            std::string("Warning: Failed to resolve offscreen shadow tree target with href '") +
            ref.href + "'";
        warningSink.add(std::move(err));
      }
    }
    for (const Reference& extraRef : offscreenTree.extraMaskBranches()) {
      if (IsShadowBudgetRejected(registry)) {
        return;
      }
      if (auto targetEntity = extraRef.resolve(registry)) {
        PopulateAndStyleOffscreenBranch(registry, entity, ShadowBranchType::OffscreenMask,
                                        targetEntity->handle.entity(), extraRef.href, warningSink);
      }
    }
  }
}

struct NestedMarkerWork {
  Entity shadowEntity;
  ShadowBranchType branchType;
  Reference reference;
};

void CollectNestedMarkerWorkForShadowIndex(Registry& registry,
                                           const ComputedShadowTreeComponent& computedShadow,
                                           size_t instanceIndex,
                                           std::vector<NestedMarkerWork>& outWork) {
  for (const Entity shadowEntity : computedShadow.offscreenShadowEntities(instanceIndex)) {
    const auto* shadowStyle = registry.try_get<ComputedStyleComponent>(shadowEntity);
    if (!shadowStyle || !shadowStyle->properties()) {
      continue;
    }
    const auto& props = *shadowStyle->properties();
    if (auto m = props.markerStart.get()) {
      outWork.push_back({shadowEntity, ShadowBranchType::OffscreenMarkerStart, m.value()});
    }
    if (auto m = props.markerMid.get()) {
      outWork.push_back({shadowEntity, ShadowBranchType::OffscreenMarkerMid, m.value()});
    }
    if (auto m = props.markerEnd.get()) {
      outWork.push_back({shadowEntity, ShadowBranchType::OffscreenMarkerEnd, m.value()});
    }
  }
}

void InstantiateNestedMarkerTrees(Registry& registry, ParseWarningSink& warningSink) {
  {
    // Collect shadow entities that need marker shadow trees (can't modify registry while
    // iterating views).
    std::vector<NestedMarkerWork> nestedMarkerWork;

    for (auto view = registry.view<ComputedShadowTreeComponent>(); auto entity : view) {
      const auto& computedShadow = view.get<ComputedShadowTreeComponent>(entity);
      const auto* offscreen = registry.try_get<OffscreenShadowTreeComponent>(entity);
      if (!offscreen) {
        continue;
      }
      for (auto [branchType, ref] : offscreen->branches()) {
        if (const auto instanceIndex = computedShadow.findOffscreenShadow(branchType)) {
          CollectNestedMarkerWorkForShadowIndex(registry, computedShadow, *instanceIndex,
                                                nestedMarkerWork);
        }
      }
      for (const Reference& extraRef : offscreen->extraMaskBranches()) {
        const auto resolved = extraRef.resolve(registry);
        if (!resolved) {
          continue;
        }
        if (const auto instanceIndex = computedShadow.findOffscreenShadow(
                ShadowBranchType::OffscreenMask, resolved->handle.entity())) {
          CollectNestedMarkerWorkForShadowIndex(registry, computedShadow, *instanceIndex,
                                                nestedMarkerWork);
        }
      }
    }

    for (const auto& work : nestedMarkerWork) {
      InstantiateMarkerShadowTree(registry, work.shadowEntity, work.branchType, work.reference,
                                  warningSink);
    }

    // Populate and style the newly-created nested marker shadow trees.
    for (const auto& work : nestedMarkerWork) {
      auto* offscreen = registry.try_get<OffscreenShadowTreeComponent>(work.shadowEntity);
      if (!offscreen) {
        continue;
      }
      auto targetEntity = offscreen->branchTargetEntity(registry, work.branchType);
      if (!targetEntity) {
        continue;
      }
      auto& computedShadow =
          registry.get_or_emplace<ComputedShadowTreeComponent>(work.shadowEntity);
      if (computedShadow.findOffscreenShadow(work.branchType).has_value()) {
        continue;  // Already instantiated.
      }
      const std::optional<size_t> maybeInstanceIndex = createShadowTreeSystem().populateInstance(
          EntityHandle(registry, work.shadowEntity), computedShadow, work.branchType,
          targetEntity.value(), work.reference.href, warningSink);
      if (maybeInstanceIndex) {
        const std::span<const Entity> shadowEntities =
            computedShadow.offscreenShadowEntities(maybeInstanceIndex.value());
        StyleSystem().computeStylesFor(registry, shadowEntities, warningSink);
      }
    }
  }
}

#ifdef DONNER_TEXT_ENABLED
/**
 * Warn once per document when it contains text and the packaged fallback font is unavailable,
 * since text that matches no other font then has no face to draw with.
 *
 * @param registry Document registry.
 * @param fontManager The document's font manager.
 * @param warningSink Receives the warning.
 */
void ReportMissingFallbackFontOnce(Registry& registry, FontManager& fontManager,
                                   ParseWarningSink& warningSink) {
  if (!warningSink.isEnabled() || registry.ctx().contains<MissingFallbackFontReported>() ||
      registry.view<TextRootComponent>().empty() || fontManager.fallbackFont()) {
    return;
  }

  registry.ctx().emplace<MissingFallbackFontReported>();
  warningSink.add(ParseDiagnostic::Warning(
      "Packaged fallback font (Public Sans) is unavailable; text that matches no @font-face, "
      "provider or system font is not rendered",
      FileOffset::Offset(0)));
}
#endif

}  // namespace

void ForgetMissingFallbackFontReport(Registry& registry) {
  registry.ctx().erase<MissingFallbackFontReported>();
}

namespace {

bool ComputeFrameStyles(Registry& registry, ParseWarningSink& warningSink,
                        StylePassScheduler scheduler, RenderTreeState::StylePassRefused refused) {
  StyleSystem styleSystem;
  using Restyle = StyleSystem::FullRestyle;
  styleSystem.computeAllStyles(registry, warningSink, Restyle::ComputeMissing, scheduler);
  if (refused && refused(registry)) {
    return false;
  }

  // Advance SMIL before computing clone styles, layout, and geometry.
  ApplyAnimationPresentation(registry, AnimationPass::BeforeResources);
  PaintSystem().createShadowTrees(registry, warningSink);
  InstantiateMainShadowTrees(registry, warningSink);
  styleSystem.computeAllStyles(registry, warningSink, Restyle::ComputeMissing, scheduler);
  return !refused || !refused(registry);
}

void AdvanceNewlyLoadedAnimatedImages(Registry& registry) {
  const double currentTime = registry.ctx().get<components::SVGDocumentContext>().documentTime;
  if (currentTime != 0.0) {
    components::AdvanceAnimatedImagesForDraw(registry, currentTime,
                                             components::kDefaultMaxGifDecodeBytesPerDraw,
                                             /*markContentFrameDirty=*/false);
  }
}

}  // namespace

#ifdef DONNER_TEXT_ENABLED
namespace {

void RecomputeStylesIfFontMetricFontSizesPresent(Registry& registry, ParseWarningSink& warningSink,
                                                 StylePassScheduler scheduler,
                                                 bool installedNewProvider) {
  auto* fallback = registry.ctx().find<AnimationFallbackFontMetricsState>();
  if (StyleSystem::invalidateFontMetricStyles(registry)) {
    if (fallback) {
      fallback->used = false;
    }
    // Font metrics do not change what a reference refers to, so the shadow trees from the first
    // pass stay. Layout sizes the instances after this. Animations start from the values without
    // them, as in the first pass.
    RestoreAnimationPresentation(registry);
    registry.ctx().get<AnimationStyleContext>().enabled = false;
    StyleSystem().computeAllStyles(registry, warningSink, StyleSystem::FullRestyle::ComputeMissing,
                                   scheduler);
    ApplyAnimationPresentation(registry, AnimationPass::AfterResources);
  } else if (installedNewProvider && fallback && fallback->used) {
    fallback->used = false;
    RestoreAnimationPresentation(registry);
    ApplyAnimationPresentation(registry, AnimationPass::AfterResources);
  }
}

}  // namespace
#endif

RenderingContext::ComputedComponentsResult RenderingContext::computeFrameStylesForRebuild(
    RenderTreeState& renderState, ParseWarningSink& warningSink, StylePassScheduler scheduler,
    const std::function<bool()>& shouldCancel) {
  // Stylesheet imports must be in place before any style is computed. Reloading them changes
  // which rules match anywhere in the document, so every cached style is discarded, including
  // styles that queries computed before the first render.
  const bool importsReloaded =
      registry_.ctx().get<components::ResourceManagerContext>().loadStylesheetImports(warningSink);
  if (IsPreparationCancelled(shouldCancel)) {
    return ComputedComponentsResult::Cancelled;
  }
  if (importsReloaded) {
    renderState.requestFullStyleRecompute();
  }
  // A full restyle discards every computed style once, here. Both style passes below then compute
  // only entities without a computed style: the first the document tree, the second the shadow-tree
  // clones instantiated after it.
  if (renderState.hasBeenBuilt && renderState.needsFullStyleRecompute) {
    StyleSystem::discardComputedStylesForFullRestyle(registry_);
  } else if (importsReloaded) {
    StyleSystem::discardComputedStyles(registry_);
  }
  if (renderState.computeEditedFrameStyles && !renderState.needsFullStyleRecompute) {
    if (!renderState.computeEditedFrameStyles(registry_, warningSink, scheduler,
                                              ComputeFrameStyles)) {
      return ComputedComponentsResult::NeedsFullStyleRecompute;
    }
  } else {
    std::ignore = ComputeFrameStyles(registry_, warningSink, scheduler, nullptr);
  }
  return IsPreparationCancelled(shouldCancel) ? ComputedComponentsResult::Cancelled
                                              : ComputedComponentsResult::Completed;
}

bool RenderingContext::prepareFontAndTextContext(ParseWarningSink& warningSink,
                                                 StylePassScheduler scheduler,
                                                 const std::function<bool()>& shouldCancel) {
  // Synchronize document @font-face rules so removed or edited stylesheets are reflected before
  // loading font resources.
  StyleSystem::synchronizeDocumentFontFaces(registry_);
  // After styles are computed, we can load fonts and other embedded resources.
  registry_.ctx().get<components::ResourceManagerContext>().loadResources(
      warningSink, TextEngine::fontSourceCheck(registry_));
  if (IsPreparationCancelled(shouldCancel)) {
    return false;
  }
  AdvanceNewlyLoadedAnimatedImages(registry_);

#ifdef DONNER_TEXT_ENABLED
  // Create shared font registry + text engine in the registry context.
  // This must happen after loadResources() so @font-face data is available.
  {
    auto& resourceManager = registry_.ctx().get<components::ResourceManagerContext>();
    auto& fontManager = registry_.ctx().emplace<FontManager>(registry_);
    bool fontFacesChanged = false;
    if (const auto& order = resourceManager.layeredFontFaceOrder()) {
      fontFacesChanged =
          fontManager.synchronizeLayeredResourceFaces(resourceManager.fontFaces(), *order);
    } else {
      for (const auto& face : resourceManager.fontFaces()) {
        fontManager.addFontFace(face);
      }
    }
    if (fontFacesChanged) {
      const auto roots = registry_.view<const components::ComputedTextComponent>();
      const std::vector<Entity> invalidated(roots.begin(), roots.end());
      for (const Entity root : invalidated) {
        const Entity owner = components::InvalidateTextLayout(EntityHandle(registry_, root));
        if (owner != entt::null) {
          registry_.remove<components::ComputedTextComponent>(owner);
        }
      }
    }
    auto& textEngine = registry_.ctx().emplace<TextEngine>(fontManager, registry_);
    const bool installedNewProvider = !registry_.ctx().contains<FontMetricsProvider>();
    TextEngine::installFontMetricsProvider(registry_, textEngine);
    ReportMissingFallbackFontOnce(registry_, fontManager, warningSink);
    RecomputeStylesIfFontMetricFontSizesPresent(registry_, warningSink, scheduler,
                                                installedNewProvider);
  }
  if (IsPreparationCancelled(shouldCancel)) {
    return false;
  }
#else
  (void)scheduler;
#endif
  return true;
}

namespace {

/// Drops the cached text layouts. They depend on the viewport of the text, on the size of the
/// document and canvas, and on the viewport of a path that the text follows.
void DropCachedTextLayouts(Registry& registry) {
  for (const Entity textRoot : registry.view<ComputedTextGeometryComponent>()) {
    std::ignore = InvalidateTextLayout(EntityHandle(registry, textRoot));
  }
}

}  // namespace

bool RenderingContext::instantiateComputedSubsystems(ParseWarningSink& warningSink,
                                                     const std::function<bool()>& shouldCancel) {
  if (!InstantiateStyledPaintTrees(registry_, warningSink, shouldCancel) ||
      IsPreparationCancelled(shouldCancel)) {
    return false;
  }

  using PhaseFn = void (*)(Registry&, ParseWarningSink&);
  constexpr std::array<PhaseFn, 8> kPhases = {
      &PopulateOffscreenPaintTrees,
      &InstantiateNestedMarkerTrees,
      [](Registry& reg, ParseWarningSink& sink) {
        ShapeSystem::ensureTransformReferenceBoxProvider(reg);
        LayoutSystem().instantiateAllComputedComponents(reg, sink);
        DropCachedTextLayouts(reg);
      },
      // Shapes are computed before text so that a <textPath> referencing a basic shape, such as a
      // <rect>, finds that shape's equivalent path already attached.
      [](Registry& reg, ParseWarningSink& sink) {
        ShapeSystem().instantiateAllComputedPaths(reg, sink);
      },
      [](Registry& reg, ParseWarningSink& sink) {
        TextSystem().instantiateAllComputedComponents(reg, sink);
      },
      [](Registry& reg, ParseWarningSink& sink) {
        LayoutSystem().recomputeBoxDependentTransforms(reg, sink);
      },
      [](Registry& reg, ParseWarningSink& sink) {
        PaintSystem().instantiateAllComputedComponents(reg, sink);
      },
      [](Registry& reg, ParseWarningSink& sink) {
        FilterSystem().instantiateAllComputedComponents(reg, sink);
      },
  };

  for (const PhaseFn phase : kPhases) {
    phase(registry_, warningSink);
    if (IsPreparationCancelled(shouldCancel)) {
      return false;
    }
  }
  return true;
}

RenderingContext::ComputedComponentsResult RenderingContext::createComputedComponents(
    RenderTreeState& renderState, ParseWarningSink& warningSink, StylePassScheduler scheduler,
    const std::function<bool()>& shouldCancel) {
  if (IsPreparationCancelled(shouldCancel)) {
    return ComputedComponentsResult::Cancelled;
  }

  OwnerMeasuredViewportScope measuredViewportScope(registry_);

  RestoreAnimationPresentation(registry_);

  if (!registry_.ctx().contains<AnimationStyleContext>()) {
    registry_.ctx().emplace<AnimationStyleContext>();
  }
  registry_.ctx().get<AnimationStyleContext>().enabled = false;

  const ComputedComponentsResult styleResult =
      computeFrameStylesForRebuild(renderState, warningSink, scheduler, shouldCancel);
  if (styleResult != ComputedComponentsResult::Completed) {
    return styleResult;
  }

  if (!prepareFontAndTextContext(warningSink, scheduler, shouldCancel) ||
      !instantiateComputedSubsystems(warningSink, shouldCancel)) {
    return ComputedComponentsResult::Cancelled;
  }

  return ComputedComponentsResult::Completed;
}

namespace {

/// The rendered range of an feImage fragment branch: its root and the branch entity drawn last.
/// Empty when none of the branch's entities has a rendering instance.
std::optional<RenderingContext::FeImageSubtreeResult> FeImageBranchRange(
    const Registry& registry, const ComputedShadowTreeComponent::BranchStorage& branch,
    Entity root) {
  Entity lastEntity = entt::null;
  int lastDrawOrder = 0;
  for (const Entity entity : branch.shadowEntities) {
    const auto* instance = registry.try_get<RenderingInstanceComponent>(entity);
    if (instance != nullptr && (lastEntity == entt::null || instance->drawOrder > lastDrawOrder)) {
      lastEntity = entity;
      lastDrawOrder = instance->drawOrder;
    }
  }
  if (lastEntity == entt::null) {
    return std::nullopt;
  }
  return RenderingContext::FeImageSubtreeResult{root, lastEntity};
}

}  // namespace

std::optional<RenderingContext::FeImageSubtreeResult> RenderingContext::createFeImageShadowTree(
    Entity hostEntity, Entity targetEntity, bool verbose) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  auto& computedShadow = registry_.get_or_emplace<ComputedShadowTreeComponent>(hostEntity);

  // The render tree survives frames in which nothing is dirty, and so do the fragment trees built
  // on earlier frames. A host keeps at most one branch per target: building another every frame
  // would leave the old one's entities and instances behind.
  for (size_t index = 0; index < computedShadow.offscreenShadowCount(); ++index) {
    auto& branch = computedShadow.branches[index];
    if (branch.branchType != ShadowBranchType::OffscreenFeImage ||
        branch.lightTarget != targetEntity) {
      continue;
    }
    const Entity root = computedShadow.offscreenShadowRoot(index);
    if (root == entt::null || registry_.all_of<FeImageFragmentWithoutContentTag>(root)) {
      return std::nullopt;  // The fragment has no rendered content.
    }
    if (std::optional<FeImageSubtreeResult> retained =
            FeImageBranchRange(registry_, branch, root)) {
      return retained;
    }
    // The rendering instances were cleared while the shadow tree survived: tear the branch down
    // and build it again below, restyling it, since styles may have changed.
    ComputedShadowTreeComponent stale;
    stale.branches.push_back(std::move(branch));
    computedShadow.branches.erase(computedShadow.branches.begin() +
                                  static_cast<std::ptrdiff_t>(index));
    createShadowTreeSystem().teardown(registry_, stale);
    break;
  }

  const std::optional<size_t> maybeIndex = createShadowTreeSystem().populateInstance(
      EntityHandle(registry_, hostEntity), computedShadow, ShadowBranchType::OffscreenFeImage,
      targetEntity, RcString(), disabledSink);

  if (!maybeIndex) {
    return std::nullopt;
  }

  const std::span<const Entity> shadowEntities =
      computedShadow.offscreenShadowEntities(maybeIndex.value());
  StyleSystem().computeStylesFor(registry_, shadowEntities, disabledSink);
  LayoutSystem().sizeNestedUseInstances(registry_, shadowEntities, disabledSink);
  ShapeSystem().instantiateShadowComputedPaths(registry_, shadowEntities, disabledSink);

  const Entity shadowRoot = computedShadow.offscreenShadowRoot(maybeIndex.value());
  if (shadowRoot == entt::null) {
    return std::nullopt;
  }

  RenderingContextImpl impl(registry_, verbose);
  impl.beginFeImageFragment();
  Entity lastEntity = entt::null;
  impl.traverseTree(shadowRoot, &lastEntity);

  registry_.sort<RenderingInstanceComponent>(
      [](const RenderingInstanceComponent& lhs, const RenderingInstanceComponent& rhs) {
        return lhs.drawOrder < rhs.drawOrder;
      });

  if (lastEntity == entt::null) {
    registry_.emplace_or_replace<FeImageFragmentWithoutContentTag>(shadowRoot);
    return std::nullopt;
  }

  return FeImageSubtreeResult{shadowRoot, lastEntity};
}

namespace {

/// Builds the ancestor spine from `rootEntity` down to `isolatedTarget` when isolated-target
/// rendering is active. Sets `outUnreachable` to true if `isolatedTarget` is not a descendant of
/// `rootEntity`.
std::vector<Entity> BuildIsolatedTargetSpine(const Registry& registry, Entity rootEntity,
                                             Entity instanceRoot, Entity isolatedTarget,
                                             bool& outUnreachable) {
  outUnreachable = false;
  std::vector<Entity> isolatedSpine;
  if (isolatedTarget == entt::null || instanceRoot != entt::null || isolatedTarget == rootEntity) {
    return isolatedSpine;
  }

  constexpr std::size_t kMaximumIsolatedSpineDepth = 1024;
  for (Entity current = isolatedTarget; current != entt::null && registry.valid(current) &&
                                        isolatedSpine.size() < kMaximumIsolatedSpineDepth;) {
    isolatedSpine.push_back(current);
    if (current == rootEntity) {
      std::ranges::reverse(isolatedSpine);
      return isolatedSpine;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    current = tree != nullptr ? tree->parent() : Entity(entt::null);
  }

  isolatedSpine.clear();
  outUnreachable = true;
  return isolatedSpine;
}

}  // namespace

bool RenderingContext::instantiateRenderTreeWithPrecomputedTree(
    bool verbose, const std::function<bool()>& shouldCancel) {
  invalidateRenderTree();

  // An external use draws only its instance, which renders whether or not this document does.
  const Entity instanceRoot = ExternalUseInstanceRoot(registry_);
  const Entity rootEntity = instanceRoot != entt::null
                                ? instanceRoot
                                : registry_.ctx().get<SVGDocumentContext>().rootEntity;

  // Build initial context paint servers if set.
  ContextPaintServers initialContext;
  if (initialContextFill_.has_value()) {
    initialContext.contextFill = *initialContextFill_;
  }
  if (initialContextStroke_.has_value()) {
    initialContext.contextStroke = *initialContextStroke_;
  }

  bool isolatedTargetUnreachable = false;
  const std::vector<Entity> isolatedSpine = BuildIsolatedTargetSpine(
      registry_, rootEntity, instanceRoot, isolatedTarget_, isolatedTargetUnreachable);
  if (isolatedTargetUnreachable) {
    return true;
  }

  RenderingContextImpl impl(registry_, verbose, initialContext, /*ignoreNonrenderable=*/false,
                            shouldCancel ? &shouldCancel : nullptr, isolatedSpine);
  impl.traverseTree(rootEntity);
  if (impl.wasCancelled()) {
    invalidateRenderTree();
    StyleSystem::discardComputedStylesForFullRestyle(registry_);
    return false;
  }

  registry_.sort<RenderingInstanceComponent>(
      [](const RenderingInstanceComponent& lhs, const RenderingInstanceComponent& rhs) {
        return lhs.drawOrder < rhs.drawOrder;
      });
  return true;
}

}  // namespace donner::svg::components
