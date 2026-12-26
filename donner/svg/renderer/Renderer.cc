#include "donner/svg/renderer/Renderer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/Utils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/ScopedRenderInvalidationRestore.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/shape/StrokeGeometry.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/core/NonScalingStroke.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/renderer/RendererInternal.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/TextEngine.h"

#if DONNER_THREADING_ENABLED
#include "donner/base/tasks/DefaultTaskScheduler.h"
#endif

namespace donner::svg {

namespace {

/// Holds \ref DocumentWriteAccess guards and releases them in strict LIFO order.
/// `std::vector` element destruction order is library-defined (forward on libstdc++), which
/// violates `~DocumentWriteAccess`'s innermost-lock assertion when multiple documents are locked.
class ScopedDocumentWriteAccessList {
public:
  explicit ScopedDocumentWriteAccessList(std::size_t capacity) { guards_.reserve(capacity); }

  ScopedDocumentWriteAccessList(const ScopedDocumentWriteAccessList&) = delete;
  ScopedDocumentWriteAccessList& operator=(const ScopedDocumentWriteAccessList&) = delete;
  ScopedDocumentWriteAccessList(ScopedDocumentWriteAccessList&&) = delete;
  ScopedDocumentWriteAccessList& operator=(ScopedDocumentWriteAccessList&&) = delete;

  ~ScopedDocumentWriteAccessList() {
    while (!guards_.empty()) {
      guards_.pop_back();
    }
  }

  void pushBack(DocumentWriteAccess&& guard) {
    UTILS_RELEASE_ASSERT(guards_.size() < guards_.capacity());
    guards_.push_back(std::move(guard));
  }

private:
  std::vector<DocumentWriteAccess> guards_;
};

class ScopedFrameResourceScope {
public:
  explicit ScopedFrameResourceScope(RendererInterface& renderer) : renderer_(renderer) {
    renderer_.beginFrameResourceScope();
  }

  ~ScopedFrameResourceScope() { renderer_.endFrameResourceScope(); }

private:
  RendererInterface& renderer_;
};

void CollectSubtreeEntities(const SVGElement& element, std::vector<Entity>& out) {
  out.push_back(element.entityHandle().entity());
  for (std::optional<SVGElement> child = element.firstChild(); child.has_value();
       child = child->nextSibling()) {
    CollectSubtreeEntities(*child, out);
  }
}

struct SubtreeRenderSpan {
  Entity firstEntity = entt::null;
  Entity lastEntity = entt::null;
  std::optional<Box2d> worldBounds;
};

/**
 * Returns true if every corner coordinate of \p box is finite.
 *
 * Subtree bounds can overflow while being transformed to world space, for example when coordinates
 * near the double range meet a skew, leaving an infinite or NaN extent. A NaN extent passes both
 * \ref Box2::isEmpty and \ref IntersectBoxes, so callers must reject it explicitly.
 *
 * @param box Box to check.
 */
bool IsFiniteBox(const Box2d& box) {
  return std::isfinite(box.topLeft.x) && std::isfinite(box.topLeft.y) &&
         std::isfinite(box.bottomRight.x) && std::isfinite(box.bottomRight.y);
}

std::optional<Box2d> IntersectBoxes(const Box2d& lhs, const Box2d& rhs) {
  const double left = std::max(lhs.topLeft.x, rhs.topLeft.x);
  const double top = std::max(lhs.topLeft.y, rhs.topLeft.y);
  const double right = std::min(lhs.bottomRight.x, rhs.bottomRight.x);
  const double bottom = std::min(lhs.bottomRight.y, rhs.bottomRight.y);
  if (right <= left || bottom <= top) {
    return std::nullopt;
  }
  return Box2d(Vector2d(left, top), Vector2d(right, bottom));
}

/// Canvas-space bounds of the root viewBox that the frame shows. This includes an animated viewBox,
/// as the canvas transform does.
std::optional<Box2d> RootViewBoxCanvasBounds(Registry& registry) {
  const std::optional<Box2d> viewBox = components::PresentedViewBox(
      registry, registry.ctx().get<components::SVGDocumentContext>().rootEntity);
  if (!viewBox.has_value()) {
    return std::nullopt;
  }

  const Transform2d canvasFromDocumentWorldTransform =
      components::LayoutSystem().getCanvasFromDocumentTransform(registry);
  return canvasFromDocumentWorldTransform.transformBox(*viewBox);
}

struct ThumbnailTransform {
  RenderViewport viewport;
  Transform2d surfaceFromCanvas;
};

Vector2i ComputeThumbnailBitmapSize(const Box2d& cropBounds, Vector2i maxSizePx) {
  const double availableW = std::max(1.0, static_cast<double>(maxSizePx.x));
  const double availableH = std::max(1.0, static_cast<double>(maxSizePx.y));
  const double boundsW = cropBounds.width();
  const double boundsH = cropBounds.height();
  const double scale = std::min(availableW / boundsW, availableH / boundsH);

  const int width = std::clamp(static_cast<int>(std::ceil(boundsW * scale)), 1, maxSizePx.x);
  const int height = std::clamp(static_cast<int>(std::ceil(boundsH * scale)), 1, maxSizePx.y);
  return Vector2i(width, height);
}

ThumbnailTransform ComputeThumbnailTransform(const Box2d& cropBounds, Vector2i sizePx,
                                             bool centerInViewport = true) {
  ThumbnailTransform result;
  result.viewport.size = Vector2d(sizePx.x, sizePx.y);
  result.viewport.devicePixelRatio = 1.0;

  const double availableW = std::max(1.0, result.viewport.size.x);
  const double availableH = std::max(1.0, result.viewport.size.y);

  const double boundsW = cropBounds.width();
  const double boundsH = cropBounds.height();
  const double scale = std::min(availableW / boundsW, availableH / boundsH);

  const double scaledW = boundsW * scale;
  const double scaledH = boundsH * scale;
  const Vector2d offset = centerInViewport ? Vector2d((result.viewport.size.x - scaledW) * 0.5,
                                                      (result.viewport.size.y - scaledH) * 0.5)
                                           : Vector2d::Zero();

  result.surfaceFromCanvas = Transform2d::Translate(-cropBounds.topLeft) *
                             Transform2d::Scale(scale) * Transform2d::Translate(offset);
  return result;
}

/// Draw @p span into @p renderer and take the result in whichever form the backend produces
/// natively: a sampleable texture when it has one, CPU pixels otherwise.
RendererImage RenderThumbnailRange(RendererInterface& renderer, Registry& registry,
                                   const SubtreeRenderSpan& span, const Box2d& cropBounds,
                                   Vector2i sizePx) {
  const ThumbnailTransform thumbnailTransform = ComputeThumbnailTransform(cropBounds, sizePx);
  RendererDriver driver(renderer);
  driver.drawEntityRange(registry, span.firstEntity, span.lastEntity, thumbnailTransform.viewport,
                         thumbnailTransform.surfaceFromCanvas);
  if (std::shared_ptr<const RendererTextureSnapshot> texture = renderer.takeTextureSnapshot()) {
    return RendererImage(std::move(texture));
  }
  return RendererImage(driver.takeSnapshot());
}

bool SolidPaintContributesBounds(const PaintServer::Solid& solid, css::RGBA currentColor,
                                 double opacity) {
  if (opacity <= 0.0) {
    return false;
  }

  return solid.color.resolve(currentColor, static_cast<float>(opacity)).a > 0u;
}

bool ResolvedPaintContributesBounds(const components::ResolvedPaintServer& paint,
                                    css::RGBA currentColor, double opacity) {
  if (opacity <= 0.0 || std::holds_alternative<PaintServer::None>(paint)) {
    return false;
  }

  if (const auto* solid = std::get_if<PaintServer::Solid>(&paint)) {
    return SolidPaintContributesBounds(*solid, currentColor, opacity);
  }

  const auto* reference = std::get_if<components::PaintResolvedReference>(&paint);
  if (reference == nullptr) {
    return true;
  }

  if (reference->reference.valid()) {
    return true;
  }

  return reference->fallback.has_value() &&
         reference->fallback->resolve(currentColor, static_cast<float>(opacity)).a > 0u;
}

double ResolveInstanceStrokeWidth(Registry& registry,
                                  const components::RenderingInstanceComponent& instance,
                                  const Lengthd& strokeWidth) {
  return components::LayoutSystem::resolveStrokeWidth(instance.dataHandle(registry),
                                                      instance.styleHandle(registry), strokeWidth);
}

bool RenderingInstanceContributesBounds(Registry& registry,
                                        const components::RenderingInstanceComponent& instance,
                                        const components::ComputedStyleComponent& style) {
  if (!style.properties()) {
    return true;
  }

  const auto& props = *style.properties();
  const double opacity = props.opacity.get().value();
  if (opacity <= 0.0) {
    return false;
  }

  const css::RGBA currentColor =
      props.color.get().value().resolve(css::RGBA::RGB(0, 0, 0), /*opacity=*/1.0f);
  const bool fillContributes = ResolvedPaintContributesBounds(
      instance.resolvedFill, currentColor, opacity * props.fillOpacity.get().value());
  const bool strokeContributes =
      ResolveInstanceStrokeWidth(registry, instance, props.strokeWidth.get().value()) > 0.0 &&
      ResolvedPaintContributesBounds(instance.resolvedStroke, currentColor,
                                     opacity * props.strokeOpacity.get().value());
  return fillContributes || strokeContributes;
}

bool PathCanHaveStrokeJoin(const Path& path) {
  int segmentCountInSubpath = 0;
  for (const Path::Command& command : path.commands()) {
    switch (command.verb) {
      case Path::Verb::MoveTo: segmentCountInSubpath = 0; break;
      case Path::Verb::LineTo:
      case Path::Verb::QuadTo:
      case Path::Verb::CurveTo:
        if (segmentCountInSubpath >= 1) {
          return true;
        }
        ++segmentCountInSubpath;
        break;
      case Path::Verb::ClosePath:
        if (segmentCountInSubpath >= 2) {
          return true;
        }
        segmentCountInSubpath = 0;
        break;
    }
  }
  return false;
}

using components::ScopedRenderInvalidationRestore;

/// True when walking the tree parent chain from @p entity reaches an entity in
/// @p subtreeEntities. Rendering instances for shadow-tree content (e.g. the
/// expansion of a `<use>`) are stored on shadow entities whose tree parent
/// chain passes through the instantiating light element (the shadow root is a
/// tree child of the `<use>` itself), so this resolves both light and shadow
/// instances to their position in the light tree. Matching only
/// `instance.dataEntity` against the light subtree is wrong in both
/// directions: it drops shadow instances whose host `<use>` is inside the
/// subtree (the shadow instance's dataEntity is the referenced element, which
/// usually lives in `<defs>` elsewhere), and it wrongly claims instances whose
/// `<use>` is outside the subtree but whose referenced element is inside it.
bool InstanceIsInSubtree(Registry& registry, Entity storageEntity,
                         const std::vector<Entity>& sortedSubtreeEntities) {
  for (Entity current = storageEntity; current != entt::null;) {
    if (std::binary_search(sortedSubtreeEntities.begin(), sortedSubtreeEntities.end(), current)) {
      return true;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    if (tree == nullptr) {
      break;
    }
    current = tree->parent();
  }
  return false;
}

TextEngine& EnsureTextEngineForBounds(Registry& registry) {
  auto& fontManager = registry.ctx().contains<FontManager>()
                          ? registry.ctx().get<FontManager>()
                          : registry.ctx().emplace<FontManager>(registry);
  if (auto* textEngine = registry.ctx().find<TextEngine>()) {
    return *textEngine;
  }
  return registry.ctx().emplace<TextEngine>(fontManager, registry);
}

Entity InstanceTextRootEntityForBounds(Registry& registry,
                                       const components::RenderingInstanceComponent& instance) {
  if (instance.textSpanRoot != entt::null) {
    return instance.textSpanRoot;
  }
  return registry.all_of<components::ComputedTextComponent>(instance.dataEntity)
             ? instance.dataEntity
             : entt::null;
}

bool PathHasOpenOrZeroLengthSubpath(const Path& path) {
  bool inSubpath = false;
  bool hasSegment = false;
  for (const Path::Command& command : path.commands()) {
    switch (command.verb) {
      case Path::Verb::MoveTo:
        if (inSubpath) {
          return true;
        }
        inSubpath = true;
        hasSegment = false;
        break;
      case Path::Verb::LineTo:
      case Path::Verb::QuadTo:
      case Path::Verb::CurveTo: hasSegment = true; break;
      case Path::Verb::ClosePath:
        if (!hasSegment) {
          return true;
        }
        inSubpath = false;
        hasSegment = false;
        break;
    }
  }
  return inSubpath;
}

double SubtreeTextStrokePadding(const Path& path, const PropertyRegistry& properties,
                                double strokeWidth) {
  const std::optional<StrokeDasharray> dashArray = properties.strokeDasharray.get();
  const bool hasEndcaps =
      (dashArray.has_value() && !dashArray->empty()) || PathHasOpenOrZeroLengthSubpath(path);
  const StrokeLinecap effectiveCap =
      hasEndcaps ? properties.strokeLinecap.get().value() : StrokeLinecap::Butt;
  const StrokeLinejoin effectiveJoin =
      PathCanHaveStrokeJoin(path) ? properties.strokeLinejoin.get().value() : StrokeLinejoin::Bevel;
  return StrokeCullHalfExtent(strokeWidth, effectiveCap, effectiveJoin,
                              properties.strokeMiterlimit.get().value());
}

struct TextSpanOwnershipForBounds {
  Entity effectOwner = entt::null;
  double layerOpacity = 1.0;
};

TextSpanOwnershipForBounds ResolveTextSpanOwnershipForBounds(Registry& registry,
                                                             Entity textRootEntity,
                                                             Entity spanSourceEntity,
                                                             bool spansHaveOwnEffectInstances) {
  TextSpanOwnershipForBounds ownership;
  for (Entity current = spanSourceEntity;
       current != entt::null && current != textRootEntity &&
       !registry.all_of<components::TextRootComponent>(current);) {
    if (spansHaveOwnEffectInstances) {
      const auto* spanInstance = registry.try_get<components::RenderingInstanceComponent>(current);
      if (spanInstance != nullptr && spanInstance->textSpanRoot == textRootEntity) {
        ownership.effectOwner = current;
        return ownership;
      }
    }
    if (const auto* style = registry.try_get<components::ComputedStyleComponent>(current);
        style != nullptr && style->properties()) {
      ownership.layerOpacity *= style->properties()->opacity.get().value();
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    current = tree != nullptr ? tree->parent() : entt::null;
  }
  return ownership;
}

std::pair<Entity, const components::ComputedStyleComponent*> ResolveTextSpanStyleForBounds(
    Registry& registry, const TextStyleContext* styleContext, Entity sourceEntity) {
  Entity styleEntity = styleContext ? styleContext->styleEntityFor(sourceEntity) : sourceEntity;
  const auto* style = registry.try_get<components::ComputedStyleComponent>(styleEntity);
  while ((style == nullptr || !style->properties()) &&
         registry.all_of<donner::components::TreeComponent>(styleEntity)) {
    const auto& tree = registry.get<donner::components::TreeComponent>(styleEntity);
    if (tree.parent() == entt::null) {
      break;
    }
    styleEntity = tree.parent();
    style = registry.try_get<components::ComputedStyleComponent>(styleEntity);
  }
  return {styleEntity, style};
}

components::ResolvedPaintServer ResolveExternalTextStrokePaintForBounds(Registry& registry) {
  const auto resolved = components::StyleSystem::externalHostPaint(registry, /*stroke=*/true);
  if (const auto* reference = std::get_if<components::PaintResolvedReference>(&resolved);
      reference != nullptr &&
      reference->reference.handle.all_of<components::ComputedPatternComponent>()) {
    return reference->fallback
               ? components::ResolvedPaintServer(PaintServer::Solid(*reference->fallback))
               : components::ResolvedPaintServer(PaintServer::None());
  }
  return resolved;
}

components::ResolvedPaintServer ResolveTextPaintServerForBounds(Registry& registry,
                                                                const PaintServer& paint) {
  if (paint.is<PaintServer::Solid>()) {
    return paint.get<PaintServer::Solid>();
  }
  if (paint.is<PaintServer::ElementReference>()) {
    const auto& ref = paint.get<PaintServer::ElementReference>();
    const auto resolvedRef = ref.reference.resolve(registry);
    if (resolvedRef && resolvedRef->handle &&
        resolvedRef->handle.any_of<components::ComputedGradientComponent,
                                   components::ComputedPatternComponent>()) {
      return components::PaintResolvedReference{*resolvedRef, ref.fallback, std::nullopt};
    }
    if (ref.fallback) {
      return PaintServer::Solid(*ref.fallback);
    }
  }
  return PaintServer::None();
}

components::ResolvedPaintServer ResolveTextSpanStrokePaintForBounds(
    Registry& registry, const components::RenderingInstanceComponent& instance,
    const components::ComputedStyleComponent& style) {
  if (style.externalStroke) {
    return ResolveExternalTextStrokePaintForBounds(registry);
  }
  const PaintServer strokePaint = style.properties()->stroke.get().value();
  if (strokePaint.is<PaintServer::ContextFill>()) {
    return instance.spanContextFill;
  }
  if (strokePaint.is<PaintServer::ContextStroke>()) {
    return instance.spanContextStroke;
  }
  return ResolveTextPaintServerForBounds(registry, strokePaint);
}

bool OpenTypeSvgContextStrokeContributesBounds(const components::ResolvedPaintServer& strokePaint,
                                               css::RGBA currentColor) {
  if (const auto* solid = std::get_if<PaintServer::Solid>(&strokePaint)) {
    return solid->color.resolve(currentColor, /*opacity=*/1.0f).a > 0u;
  }
  if (const auto* reference = std::get_if<components::PaintResolvedReference>(&strokePaint)) {
    return reference->fallback.has_value() &&
           reference->fallback->resolve(currentColor, /*opacity=*/1.0f).a > 0u;
  }
  return false;
}

double TextStrokeLengthScaleForBounds(const components::RenderingInstanceComponent& instance,
                                      const components::ComputedStyleComponent& textRootStyle) {
  if (!textRootStyle.properties()) {
    return 1.0;
  }
  const NonScalingStrokeMode mode = ResolveNonScalingStrokeMode(
      textRootStyle.properties()->vectorEffect.getOr(VectorEffect::None),
      instance.worldFromEntityTransform,
      /*geometryMustStayLocal=*/true);
  return EffectiveStrokeWidth(1.0, mode, instance.worldFromEntityTransform);
}

void UnionLocalBounds(Box2d& total, bool& hasBounds, const Box2d& box) {
  if (box.isEmpty()) {
    return;
  }
  if (!hasBounds) {
    total = box;
    hasBounds = true;
  } else {
    total.addBox(box);
  }
}

/// Index of a character or glyph in a text root's geometry, with the opacity of its span layers.
struct IndexedSpanItemForBounds {
  std::size_t index = 0;
  double layerOpacity = 1.0;
};

/// The parts of a text root's geometry that one rendering instance paints.
struct TextEffectOwnerBoundsBucket {
  std::vector<IndexedSpanItemForBounds> characters;
  std::vector<IndexedSpanItemForBounds> glyphs;
  std::vector<IndexedSpanItemForBounds> intrinsicGlyphs;
};

/// A text root's geometry partitioned by the instance that paints it. Light-tree text borrows the
/// registry's geometry component; a `<use>` occurrence owns its geometry and style context.
struct TextRootBoundsGeometry {
  Entity textRootEntity = entt::null;
  const components::ComputedTextGeometryComponent* lightGeometry = nullptr;
  std::optional<components::ComputedTextGeometryComponent> shadowGeometry;
  std::optional<TextStyleContext> shadowStyleContext;
  Box2d viewBox;
  /// Keyed by effect-owning span, with `entt::null` for what the text root itself paints.
  std::unordered_map<Entity, TextEffectOwnerBoundsBucket> bucketsByEffectOwner;

  const components::ComputedTextGeometryComponent* geometry() const {
    return shadowGeometry ? &*shadowGeometry : lightGeometry;
  }

  const TextStyleContext* styleContext() const {
    return shadowStyleContext ? &*shadowStyleContext : nullptr;
  }
};

/// Geometry of the most recent light-tree text root, shared by its effect-owning spans, which
/// follow it in draw order. Only one root is kept, because preparing another root can move or
/// replace the component that `lightGeometry` points to.
using LightTextRootBoundsCache = std::optional<TextRootBoundsGeometry>;

TextSpanOwnershipForBounds ResolveMemoizedTextSpanOwnership(
    Registry& registry, Entity textRootEntity, Entity spanSourceEntity,
    bool spansHaveOwnEffectInstances,
    std::unordered_map<Entity, TextSpanOwnershipForBounds>& memo) {
  auto [it, inserted] = memo.try_emplace(spanSourceEntity);
  if (inserted) {
    it->second = ResolveTextSpanOwnershipForBounds(registry, textRootEntity, spanSourceEntity,
                                                   spansHaveOwnEffectInstances);
  }
  return it->second;
}

void PartitionTextGeometryByEffectOwner(
    Registry& registry, Entity textRootEntity, bool spansHaveOwnEffectInstances,
    const components::ComputedTextGeometryComponent& geometry,
    std::unordered_map<Entity, TextEffectOwnerBoundsBucket>& buckets) {
  EnsureTextEngineForBounds(registry).recordElementBoundsVisits(
      geometry.characters.size() + geometry.glyphs.size() + geometry.intrinsicGlyphs.size());
  std::unordered_map<Entity, TextSpanOwnershipForBounds> ownershipBySource;
  for (std::size_t i = 0; i < geometry.characters.size(); ++i) {
    const auto& character = geometry.characters[i];
    if (!character.hasExtent) {
      continue;
    }
    const TextSpanOwnershipForBounds ownership =
        ResolveMemoizedTextSpanOwnership(registry, textRootEntity, character.sourceEntity,
                                         spansHaveOwnEffectInstances, ownershipBySource);
    buckets[ownership.effectOwner].characters.push_back({i, ownership.layerOpacity});
  }
  for (std::size_t i = 0; i < geometry.glyphs.size(); ++i) {
    const auto& glyph = geometry.glyphs[i];
    const TextSpanOwnershipForBounds ownership =
        ResolveMemoizedTextSpanOwnership(registry, textRootEntity, glyph.sourceEntity,
                                         spansHaveOwnEffectInstances, ownershipBySource);
    buckets[ownership.effectOwner].glyphs.push_back({i, ownership.layerOpacity});
  }
  for (std::size_t i = 0; i < geometry.intrinsicGlyphs.size(); ++i) {
    const auto& intrinsic = geometry.intrinsicGlyphs[i];
    if (!intrinsic.strokedExtent.has_value()) {
      continue;
    }
    const TextSpanOwnershipForBounds ownership =
        ResolveMemoizedTextSpanOwnership(registry, textRootEntity, intrinsic.sourceEntity,
                                         spansHaveOwnEffectInstances, ownershipBySource);
    buckets[ownership.effectOwner].intrinsicGlyphs.push_back({i, ownership.layerOpacity});
  }
}

struct TextBoundsContext {
  double instanceOpacity = 1.0;
  double strokeLengthScale = 1.0;
  Box2d viewBox;
  const TextStyleContext* styleContext = nullptr;
};

void AccumulateTextCharacterInkBounds(const components::ComputedTextGeometryComponent& geometry,
                                      const TextEffectOwnerBoundsBucket& bucket,
                                      double instanceOpacity, Box2d& localBounds,
                                      bool& hasLocalBounds, std::size_t& visits) {
  for (const IndexedSpanItemForBounds& item : bucket.characters) {
    ++visits;
    if (instanceOpacity * item.layerOpacity > 0.0) {
      UnionLocalBounds(localBounds, hasLocalBounds, geometry.characters[item.index].extent);
    }
  }
}

bool AccumulateTextOutlineStrokeBounds(Registry& registry,
                                       const components::RenderingInstanceComponent& instance,
                                       const components::ComputedTextGeometryComponent& geometry,
                                       const TextEffectOwnerBoundsBucket& bucket,
                                       const TextBoundsContext& ctx, Box2d& localBounds,
                                       bool& hasLocalBounds, std::size_t& visits) {
  for (const IndexedSpanItemForBounds& item : bucket.glyphs) {
    ++visits;
    const double effectiveOpacity = ctx.instanceOpacity * item.layerOpacity;
    if (effectiveOpacity <= 0.0) {
      continue;
    }
    const auto& glyph = geometry.glyphs[item.index];
    UnionLocalBounds(localBounds, hasLocalBounds, glyph.extent);

    const auto [styleEntity, spanStyle] =
        ResolveTextSpanStyleForBounds(registry, ctx.styleContext, glyph.sourceEntity);
    if (spanStyle == nullptr || !spanStyle->properties()) {
      continue;
    }
    const auto& props = *spanStyle->properties();
    const css::RGBA currentColor =
        props.color.get().value().resolve(css::RGBA::RGB(0, 0, 0), /*opacity=*/1.0f);
    const components::ResolvedPaintServer strokePaint =
        ResolveTextSpanStrokePaintForBounds(registry, instance, *spanStyle);
    if (!ResolvedPaintContributesBounds(strokePaint, currentColor,
                                        effectiveOpacity * props.strokeOpacity.get().value())) {
      continue;
    }
    components::StrokeLengthResolver strokeLengthResolver(EntityHandle(registry, styleEntity),
                                                          ctx.viewBox, ctx.strokeLengthScale);
    const double strokeWidth = strokeLengthResolver(props.strokeWidth.get().value());
    if (!(strokeWidth > 0.0)) {
      continue;
    }
    const double padding = SubtreeTextStrokePadding(glyph.path, props, strokeWidth);
    if (!std::isfinite(padding)) {
      return false;
    }
    const Box2d strokedBox(glyph.extent.topLeft - Vector2d(padding, padding),
                           glyph.extent.bottomRight + Vector2d(padding, padding));
    UnionLocalBounds(localBounds, hasLocalBounds, strokedBox);
  }
  return true;
}

void AccumulateTextIntrinsicStrokeBounds(Registry& registry,
                                         const components::RenderingInstanceComponent& instance,
                                         const components::ComputedTextGeometryComponent& geometry,
                                         const TextEffectOwnerBoundsBucket& bucket,
                                         const TextBoundsContext& ctx, Box2d& localBounds,
                                         bool& hasLocalBounds, std::size_t& visits) {
  for (const IndexedSpanItemForBounds& item : bucket.intrinsicGlyphs) {
    ++visits;
    const double effectiveOpacity = ctx.instanceOpacity * item.layerOpacity;
    if (effectiveOpacity <= 0.0) {
      continue;
    }
    const auto& intrinsic = geometry.intrinsicGlyphs[item.index];
    const auto [styleEntity, spanStyle] =
        ResolveTextSpanStyleForBounds(registry, ctx.styleContext, intrinsic.sourceEntity);
    (void)styleEntity;
    if (spanStyle == nullptr || !spanStyle->properties()) {
      continue;
    }
    const auto& props = *spanStyle->properties();
    const css::RGBA currentColor =
        props.color.get().value().resolve(css::RGBA::RGB(0, 0, 0), /*opacity=*/1.0f);
    const components::ResolvedPaintServer strokePaint =
        ResolveTextSpanStrokePaintForBounds(registry, instance, *spanStyle);
    if (OpenTypeSvgContextStrokeContributesBounds(strokePaint, currentColor)) {
      UnionLocalBounds(localBounds, hasLocalBounds, *intrinsic.strokedExtent);
    }
  }
}

/// Padding for the stroke of \p path: half the width, times the miter limit for a miter join.
double SubtreeStrokePadding(const Path& path, const PropertyRegistry& properties,
                            double strokeWidth) {
  const double halfWidth = strokeWidth * 0.5;
  if (!PathCanHaveStrokeJoin(path)) {
    return halfWidth;
  }
  if (properties.strokeLinejoin.get().value() == StrokeLinejoin::Miter) {
    return halfWidth * properties.strokeMiterlimit.get().value();
  }
  return halfWidth;
}

void AccumulateWorldBounds(std::optional<Box2d>& total, const Box2d& world) {
  if (!total) {
    total = world;
  } else {
    total->addBox(world);
  }
}

bool AccumulateShapeInstanceBounds(Registry& registry,
                                   const components::RenderingInstanceComponent& instance,
                                   const components::ComputedPathComponent& path,
                                   std::optional<Box2d>& worldBounds) {
  const auto& style = instance.styleHandle(registry).get<components::ComputedStyleComponent>();
  if (!RenderingInstanceContributesBounds(registry, instance, style)) {
    return true;
  }

  Box2d local = path.spline.bounds();
  if (style.properties()) {
    const auto& props = *style.properties();
    const double strokeWidth =
        ResolveInstanceStrokeWidth(registry, instance, props.strokeWidth.get().value());
    if (ResolvedPaintContributesBounds(
            instance.resolvedStroke,
            props.color.get().value().resolve(css::RGBA::RGB(0, 0, 0), /*opacity=*/1.0f),
            props.opacity.get().value() * props.strokeOpacity.get().value()) &&
        strokeWidth > 0.0) {
      const double padding = SubtreeStrokePadding(path.spline, props, strokeWidth);
      if (!std::isfinite(padding)) {
        return false;
      }
      local = Box2d(local.topLeft - Vector2d(padding, padding),
                    local.bottomRight + Vector2d(padding, padding));
    }
  }
  if (!local.isEmpty()) {
    AccumulateWorldBounds(worldBounds, instance.worldFromEntityTransform.transformBox(local));
  }
  return true;
}

struct PreparedTextBoundsInput {
  PreparedTextBoundsInput() = default;
  /// Not copyable or movable: the pointers below can refer to `shadowRoot`.
  PreparedTextBoundsInput(const PreparedTextBoundsInput&) = delete;
  PreparedTextBoundsInput& operator=(const PreparedTextBoundsInput&) = delete;

  /// Owns the geometry of a `<use>` occurrence; unset for light-tree text.
  std::optional<TextRootBoundsGeometry> shadowRoot;
  const components::ComputedTextGeometryComponent* geometry = nullptr;
  const TextEffectOwnerBoundsBucket* bucket = nullptr;
  TextBoundsContext context;
};

const components::ComputedStyleComponent* ResolveTextRootStyleForBounds(
    Registry& registry, const components::RenderingInstanceComponent& instance,
    Entity textRootEntity, const components::ComputedStyleComponent& instanceStyle) {
  const auto* style = instance.textSpanRoot != entt::null
                          ? registry.try_get<components::ComputedStyleComponent>(textRootEntity)
                          : &instanceStyle;
  return (style != nullptr && style->properties()) ? style : nullptr;
}

const TextRootBoundsGeometry& EnsureLightTextRootBounds(Registry& registry, Entity textRootEntity,
                                                        LightTextRootBoundsCache& cache) {
  if (cache && cache->textRootEntity == textRootEntity) {
    return *cache;
  }
  TextEngine& textEngine = EnsureTextEngineForBounds(registry);
  const EntityHandle textRootHandle(registry, textRootEntity);
  TextRootBoundsGeometry& root = cache.emplace();
  root.textRootEntity = textRootEntity;
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  textEngine.prepareForElement(textRootHandle, warnings);
  root.lightGeometry = &textEngine.ensureComputedTextGeometryComponent(textRootHandle);
  root.viewBox = components::LayoutSystem().getViewBox(textRootHandle);
  PartitionTextGeometryByEffectOwner(registry, textRootEntity,
                                     /*spansHaveOwnEffectInstances=*/true, *root.lightGeometry,
                                     root.bucketsByEffectOwner);
  return root;
}

/// Builds the geometry of one `<use>` occurrence of a text root. Each occurrence has a single
/// rendering instance, so nothing can reuse the result and the caller drops it afterwards.
bool BuildShadowTextRootBounds(Registry& registry, Entity storageEntity, Entity textRootEntity,
                               const components::ComputedTextComponent& computedText,
                               TextRootBoundsGeometry& root) {
  root.textRootEntity = textRootEntity;
  root.shadowStyleContext = BuildShadowTextStyleContext(registry, storageEntity, computedText);
  if (!root.shadowStyleContext) {
    return false;
  }
  root.shadowGeometry = EnsureTextEngineForBounds(registry).occurrenceGeometry(
      EntityHandle(registry, textRootEntity), *root.shadowStyleContext, /*retainOutlines=*/true);
  root.viewBox = components::LayoutSystem().getViewBox(
      EntityHandle(registry, root.shadowStyleContext->rootEntity));
  PartitionTextGeometryByEffectOwner(registry, textRootEntity,
                                     /*spansHaveOwnEffectInstances=*/false, *root.shadowGeometry,
                                     root.bucketsByEffectOwner);
  return true;
}

Entity ResolveExpectedTextEffectOwner(Registry& registry,
                                      const components::RenderingInstanceComponent& instance) {
  return (!instance.isShadow(registry) && instance.textSpanRoot != entt::null) ? instance.dataEntity
                                                                               : entt::null;
}

bool PrepareTextBoundsInput(Registry& registry, Entity storageEntity,
                            const components::RenderingInstanceComponent& instance,
                            LightTextRootBoundsCache& lightCache, PreparedTextBoundsInput& out) {
  const Entity textRootEntity = InstanceTextRootEntityForBounds(registry, instance);
  const auto* computedText =
      textRootEntity != entt::null
          ? registry.try_get<components::ComputedTextComponent>(textRootEntity)
          : nullptr;
  if (computedText == nullptr) {
    return false;
  }
  const auto& instanceStyle =
      instance.styleHandle(registry).get<components::ComputedStyleComponent>();
  const double instanceOpacity =
      instanceStyle.properties() ? instanceStyle.properties()->opacity.get().value() : 1.0;
  const auto* textRootStyle =
      ResolveTextRootStyleForBounds(registry, instance, textRootEntity, instanceStyle);
  if (instanceOpacity <= 0.0 || textRootStyle == nullptr) {
    return false;
  }

  const bool isShadow = instance.isShadow(registry);
  if (isShadow && !BuildShadowTextRootBounds(registry, storageEntity, textRootEntity, *computedText,
                                             out.shadowRoot.emplace())) {
    return false;
  }
  const TextRootBoundsGeometry& root =
      isShadow ? *out.shadowRoot : EnsureLightTextRootBounds(registry, textRootEntity, lightCache);
  const Entity expectedEffectOwner = ResolveExpectedTextEffectOwner(registry, instance);
  const auto bucketIt = root.bucketsByEffectOwner.find(expectedEffectOwner);
  if (bucketIt == root.bucketsByEffectOwner.end()) {
    return false;
  }

  out.geometry = root.geometry();
  out.bucket = &bucketIt->second;
  out.context.instanceOpacity = instanceOpacity;
  out.context.strokeLengthScale = TextStrokeLengthScaleForBounds(instance, *textRootStyle);
  out.context.viewBox = root.viewBox;
  out.context.styleContext = root.styleContext();
  return true;
}

bool AccumulateTextInstanceBounds(Registry& registry, Entity storageEntity,
                                  const components::RenderingInstanceComponent& instance,
                                  LightTextRootBoundsCache& lightCache,
                                  std::optional<Box2d>& worldBounds) {
  PreparedTextBoundsInput prepared;
  if (!PrepareTextBoundsInput(registry, storageEntity, instance, lightCache, prepared)) {
    return true;
  }

  Box2d localBounds;
  bool hasLocalBounds = false;
  std::size_t visits = 0;
  AccumulateTextCharacterInkBounds(*prepared.geometry, *prepared.bucket,
                                   prepared.context.instanceOpacity, localBounds, hasLocalBounds,
                                   visits);
  if (!AccumulateTextOutlineStrokeBounds(registry, instance, *prepared.geometry, *prepared.bucket,
                                         prepared.context, localBounds, hasLocalBounds, visits)) {
    return false;
  }
  AccumulateTextIntrinsicStrokeBounds(registry, instance, *prepared.geometry, *prepared.bucket,
                                      prepared.context, localBounds, hasLocalBounds, visits);
  EnsureTextEngineForBounds(registry).recordElementBoundsVisits(visits);
  if (hasLocalBounds && !localBounds.isEmpty()) {
    AccumulateWorldBounds(worldBounds, instance.worldFromEntityTransform.transformBox(localBounds));
  }
  return true;
}

void AccumulateImageInstanceBounds(Registry& registry, Entity storageEntity,
                                   const components::RenderingInstanceComponent& instance,
                                   std::optional<Box2d>& worldBounds) {
  const auto& style = instance.styleHandle(registry).get<components::ComputedStyleComponent>();
  if (style.properties() && style.properties()->opacity.get().value() <= 0.0) {
    return;
  }
  if (const std::optional<Box2d> painted =
          RendererDriver::ImagePaintedRect(registry, storageEntity, instance)) {
    AccumulateWorldBounds(worldBounds, instance.worldFromEntityTransform.transformBox(*painted));
  }
}

SubtreeRenderSpan ResolveSubtreeRenderSpan(Registry& registry,
                                           const std::vector<Entity>& sortedSubtreeEntities) {
  SubtreeRenderSpan span;
  LightTextRootBoundsCache lightTextCache;
  int firstDrawOrder = 0;
  int lastDrawOrder = 0;
  for (auto view = std::as_const(registry).view<const components::RenderingInstanceComponent>();
       auto storageEntity : view) {
    const auto& instance = view.get<const components::RenderingInstanceComponent>(storageEntity);
    if (!InstanceIsInSubtree(registry, storageEntity, sortedSubtreeEntities)) {
      continue;
    }

    if (span.firstEntity == entt::null || instance.drawOrder < firstDrawOrder) {
      firstDrawOrder = instance.drawOrder;
      span.firstEntity = storageEntity;
    }
    if (span.lastEntity == entt::null || instance.drawOrder > lastDrawOrder) {
      lastDrawOrder = instance.drawOrder;
      span.lastEntity = storageEntity;
    }

    if (!instance.visible) {
      continue;
    }
    const auto* path = components::ShapeSystem::geometryHandle(instance.styleHandle(registry))
                           .template try_get<components::ComputedPathComponent>();
    if (path == nullptr) {
      // Text instances draw through the text engine rather than `ComputedPathComponent`.
      if (!AccumulateTextInstanceBounds(registry, storageEntity, instance, lightTextCache,
                                        span.worldBounds)) {
        span.worldBounds.reset();
        return span;
      }
      AccumulateImageInstanceBounds(registry, storageEntity, instance, span.worldBounds);
      continue;
    }
    if (!AccumulateShapeInstanceBounds(registry, instance, *path, span.worldBounds)) {
      span.worldBounds.reset();
      return span;
    }
  }
  return span;
}

/// Canvas-space crop of an element image of @p span: its content bounds within the root viewBox,
/// and for an image of the root the canvas whose background it paints, which the root viewport
/// does not clip. Empty when the image has nothing to show or its content bounds are not finite.
std::optional<Box2d> ElementImageCropBounds(Registry& registry, const SubtreeRenderSpan& span) {
  const std::optional<Box2d> backgroundBounds =
      RendererDriver::CanvasBackgroundRect(registry, span.firstEntity);
  std::optional<Box2d> contentBounds;
  if (span.worldBounds.has_value() && !span.worldBounds->isEmpty()) {
    if (!IsFiniteBox(*span.worldBounds)) {
      return std::nullopt;
    }
    contentBounds = *span.worldBounds;
    if (const std::optional<Box2d> rootCanvasBounds = RootViewBoxCanvasBounds(registry)) {
      contentBounds = IntersectBoxes(*contentBounds, *rootCanvasBounds);
    }
  }
  if (!backgroundBounds.has_value()) {
    return contentBounds;
  }
  Box2d cropBounds = *backgroundBounds;
  if (contentBounds.has_value()) {
    cropBounds.addBox(*contentBounds);
  }
  return cropBounds;
}

/// Shared body of element-subtree rendering. @p offscreenRenderer is the isolated instance the
/// subtree draws into; the caller owns its lifetime and decides whether it is reused across calls.
RendererImage RenderElementSubtreeToImage(RendererInterface& offscreenRenderer, SVGElement element,
                                          Vector2i sizePx) {
  if (sizePx.x <= 0 || sizePx.y <= 0) {
    return RendererImage{};
  }

  SVGDocument document = element.ownerDocument();
  std::optional<DocumentWriteAccess> access =
      RendererDriver::acquireWriteAccessWithPrefetchedResources(document);
  if (!access) {
    return RendererImage{};
  }
  Registry& registry = document.registry();
  // Text bounds load fonts, which discards layout. Do it before the state is saved and prepared.
  if (!registry.ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(registry);
  }
  ScopedRenderInvalidationRestore restoreInvalidation(registry);

  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings,
                                             offscreenRenderer.preparationScheduler());

  std::vector<Entity> subtreeEntities;
  CollectSubtreeEntities(element, subtreeEntities);
  std::sort(subtreeEntities.begin(), subtreeEntities.end());
  subtreeEntities.erase(std::unique(subtreeEntities.begin(), subtreeEntities.end()),
                        subtreeEntities.end());
  const SubtreeRenderSpan span = ResolveSubtreeRenderSpan(registry, subtreeEntities);
  if (span.firstEntity == entt::null || span.lastEntity == entt::null) {
    return RendererImage{};
  }
  const std::optional<Box2d> cropBounds = ElementImageCropBounds(registry, span);
  if (!cropBounds.has_value()) {
    return RendererImage{};
  }

  const Vector2i imageSizePx = ComputeThumbnailBitmapSize(*cropBounds, sizePx);
  return RenderThumbnailRange(offscreenRenderer, registry, span, *cropBounds, imageSizePx);
}

}  // namespace

#if DONNER_THREADING_ENABLED
StylePassScheduler Renderer::DefaultPreparationScheduler() {
  return &tasks::DefaultTaskScheduler();
}
#endif

Renderer::Renderer(const RendererOptions& options, StylePassScheduler preparationScheduler)
    : impl_(CreateRendererImplementation(options)) {
  preparationScheduler_ = preparationScheduler;
  impl_->preparationScheduler_ = preparationScheduler;
}

Renderer::~Renderer() = default;

Renderer::Renderer(Renderer&&) noexcept = default;

Renderer& Renderer::operator=(Renderer&&) noexcept = default;

void Renderer::draw(SVGDocument& document) {
  impl_->draw(document);
}

void Renderer::draw(SVGDocument& document, ParseWarningSink& warningSink) {
  impl_->draw(document, warningSink);
}

namespace {

bool AnyDocumentCallerLocked(std::span<SVGDocument* const> documents) {
  return std::any_of(documents.begin(), documents.end(), [](const SVGDocument* document) {
    return document->handle()->currentThreadHasAccess();
  });
}

std::pair<SVGDocument*, components::ResourceManagerContext::PendingExternalFetches>
FindPendingAtlasDocument(std::span<SVGDocument* const> documents) {
  for (SVGDocument* document : documents) {
    if (document->threadingMode() != ThreadingMode::ConcurrentDom) {
      continue;
    }
    auto pending = RendererDriver::collectPendingExternalResources(*document);
    if (!pending.urls.empty()) {
      return {document, std::move(pending)};
    }
  }
  return {nullptr, {}};
}

void FetchAndCommitAtlasDocument(
    SVGDocument& document,
    const components::ResourceManagerContext::PendingExternalFetches& pending) {
  size_t attemptedCount = 0;
  auto fetched = components::ResourceManagerContext::fetchPendingExternalResources(pending, {},
                                                                                   &attemptedCount);
  DocumentWriteAccess commitAccess = document.writeAccess();
  if (auto* resourceManager =
          document.registry().ctx().find<components::ResourceManagerContext>()) {
    if (pending.attemptsReserved) {
      resourceManager->releaseUnusedFetchAttempts(
          pending.cacheGeneration, pending.urls.size() - attemptedCount, attemptedCount);
    }
    resourceManager->commitFetchedExternalResources(pending.cacheGeneration, pending.urls,
                                                    std::move(fetched), pending.attemptsReserved);
  }
}

std::vector<SVGDocument*> CollectAtlasLockOrder(std::span<SVGDocument* const> tileDocuments) {
  std::vector<SVGDocument*> lockOrder(tileDocuments.begin(), tileDocuments.end());
  const auto byDocumentState = [](const SVGDocument* lhs, const SVGDocument* rhs) {
    return std::less<const DocumentState*>{}(lhs->handle().get(), rhs->handle().get());
  };
  std::sort(lockOrder.begin(), lockOrder.end(), byDocumentState);
  lockOrder.erase(std::unique(lockOrder.begin(), lockOrder.end(),
                              [](const SVGDocument* lhs, const SVGDocument* rhs) {
                                return lhs->handle().get() == rhs->handle().get();
                              }),
                  lockOrder.end());
  return lockOrder;
}

void AcquireAtlasWriteLocksWithPrefetch(
    std::span<SVGDocument* const> lockOrder,
    std::optional<ScopedDocumentWriteAccessList>& accessGuards) {
  const bool anyCallerLocked = AnyDocumentCallerLocked(lockOrder);
  for (;;) {
    accessGuards.emplace(lockOrder.size());
    for (SVGDocument* document : lockOrder) {
      accessGuards->pushBack(document->writeAccess());
    }
    if (anyCallerLocked) {
      break;
    }
    auto [pendingDoc, pending] = FindPendingAtlasDocument(lockOrder);
    if (pendingDoc == nullptr) {
      // All locks in lockOrder remain held directly into rendering with no TOCTOU gap.
      break;
    }
    // Release all document locks in strict LIFO order before invoking ResourceLoader.
    accessGuards.reset();
    FetchAndCommitAtlasDocument(*pendingDoc, pending);
  }
}

}  // namespace

RendererImage RenderDocumentsToAtlasImage(RendererInterface& renderer,
                                          std::span<const AtlasDocumentPlacement> placements,
                                          Vector2i atlasSizePx) {
  if (atlasSizePx.x <= 0 || atlasSizePx.y <= 0 || placements.empty()) {
    return RendererImage{};
  }

  RenderViewport viewport;
  viewport.size = Vector2d(atlasSizePx.x, atlasSizePx.y);
  viewport.devicePixelRatio = 1.0;

  std::vector<SVGDocument*> tileDocuments;
  std::vector<Transform2d> tileTransforms;
  tileDocuments.reserve(placements.size());
  tileTransforms.reserve(placements.size());
  for (const AtlasDocumentPlacement& placement : placements) {
    if (placement.document == nullptr) {
      continue;
    }
    tileDocuments.push_back(placement.document);
    tileTransforms.push_back(
        Transform2d::Translate(Vector2d(placement.originPx.x, placement.originPx.y)));
  }

  if (tileDocuments.empty()) {
    return RendererImage{};
  }

  // Acquire write access for every unique placed document in canonical DocumentState
  // address order and hold all guards through endFrame()/snapshot so concurrent atlas
  // passes cannot deadlock and GPU backends retain document-owned buffers until submission.
  const std::vector<SVGDocument*> lockOrder = CollectAtlasLockOrder(tileDocuments);
  std::optional<ScopedDocumentWriteAccessList> accessGuards;
  AcquireAtlasWriteLocksWithPrefetch(lockOrder, accessGuards);

  renderer.beginFrame(viewport);
  RendererDriver driver(renderer);
  for (std::size_t i = 0; i < tileDocuments.size(); ++i) {
    // A root `<svg>` viewport clip is pushed *before* its own entity transform
    // is set (see `RendererDriver::drawPreparedEntityRange`), so it lands in
    // whatever matrix the renderer already holds. Standalone rendering leaves
    // that as the identity that `beginFrame` installs; here the tile offset has
    // to be active first or the clip would scissor the tile away.
    renderer.setTransform(tileTransforms[i]);
    driver.drawDocumentIntoCurrentFrame(*tileDocuments[i], viewport, tileTransforms[i]);
  }
  renderer.endFrame();

  if (renderer.supportsTextureSnapshotCompositing()) {
    std::shared_ptr<const RendererTextureSnapshot> texture = renderer.takeTextureSnapshot();
    return texture ? RendererImage(std::move(texture)) : RendererImage{};
  }
  return RendererImage(renderer.takeSnapshot());
}

RendererBitmap RenderDocumentsToAtlasBitmap(RendererInterface& renderer,
                                            std::span<const AtlasDocumentPlacement> placements,
                                            Vector2i atlasSizePx) {
  RendererImage image = RenderDocumentsToAtlasImage(renderer, placements, atlasSizePx);
  return image.bitmap();
}

RendererImage Renderer::renderElement(SVGElement element, Vector2i sizePx) {
  const ScopedFrameResourceScope resourceScope(*impl_);
  if (elementThumbnailRenderer_ == nullptr) {
    elementThumbnailRenderer_ = impl_->createOffscreenInstance();
  }
  return RenderElementSubtreeToImage(
      elementThumbnailRenderer_ != nullptr ? *elementThumbnailRenderer_ : *impl_, element, sizePx);
}

std::vector<RendererImage> Renderer::renderElements(std::span<const SVGElement> elements,
                                                    Vector2i sizePx) {
  if (elements.empty() || sizePx.x <= 0 || sizePx.y <= 0) {
    return std::vector<RendererImage>(elements.size());
  }

  SVGElement firstElement = elements.front();
  SVGDocument document = firstElement.ownerDocument();
  std::optional<DocumentWriteAccess> access =
      RendererDriver::acquireWriteAccessWithPrefetchedResources(document);
  if (!access) {
    return std::vector<RendererImage>(elements.size());
  }
  // Each image restores the state it found, so prepare the document here for all of them.
  const ScopedRenderInvalidationRestore restoreInvalidation(document.registry());
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings,
                                             impl_->preparationScheduler());

  std::vector<RendererImage> images;
  images.reserve(elements.size());
  for (SVGElement element : elements) {
    UTILS_RELEASE_ASSERT_MSG(element.ownerDocument() == document,
                             "Elements must be in the same document");
    images.push_back(renderElement(element, sizePx));
  }
  return images;
}

void Renderer::beginFrameResourceScope() {
  impl_->beginFrameResourceScope();
}

void Renderer::endFrameResourceScope() {
  impl_->endFrameResourceScope();
}

void Renderer::beginFrame(const RenderViewport& viewport) {
  impl_->beginFrame(viewport);
}

void Renderer::endFrame() {
  impl_->endFrame();
}

void Renderer::setPreserveTargetOnBeginFrame(bool preserve) {
  impl_->setPreserveTargetOnBeginFrame(preserve);
}

void Renderer::setTransform(const Transform2d& transform) {
  impl_->setTransform(transform);
}

void Renderer::pushTransform(const Transform2d& transform) {
  impl_->pushTransform(transform);
}

void Renderer::popTransform() {
  impl_->popTransform();
}

void Renderer::pushClip(const ResolvedClip& clip) {
  impl_->pushClip(clip);
}

void Renderer::popClip() {
  impl_->popClip();
}

void Renderer::pushIsolatedLayer(double opacity, MixBlendMode blendMode) {
  impl_->pushIsolatedLayer(opacity, blendMode);
}

void Renderer::popIsolatedLayer() {
  impl_->popIsolatedLayer();
}

void Renderer::pushFilterLayer(const components::FilterGraph& filterGraph,
                               const std::optional<Box2d>& filterRegion) {
  impl_->pushFilterLayer(filterGraph, filterRegion);
}

void Renderer::popFilterLayer() {
  impl_->popFilterLayer();
}

void Renderer::pushMask(const std::optional<Box2d>& maskBounds) {
  impl_->pushMask(maskBounds);
}

void Renderer::pushMask(const std::optional<Box2d>& maskBounds, MaskType maskType) {
  impl_->pushMask(maskBounds, maskType);
}

void Renderer::pushMask(const std::optional<Box2d>& maskBounds, MaskType maskType,
                        ColorInterpolation colorInterpolation) {
  impl_->pushMask(maskBounds, maskType, colorInterpolation);
}

void Renderer::transitionMaskToContent() {
  impl_->transitionMaskToContent();
}

void Renderer::popMask() {
  impl_->popMask();
}

void Renderer::pushMaskCompositeLayer(MaskCompositeMode mode) {
  impl_->pushMaskCompositeLayer(mode);
}

void Renderer::popMaskCompositeLayer() {
  impl_->popMaskCompositeLayer();
}

bool Renderer::beginPatternTile(const Box2d& tileRect, const Transform2d& targetFromPattern) {
  return impl_->beginPatternTile(tileRect, targetFromPattern);
}

bool Renderer::beginPatternWindow(const Box2d& windowRect, const Transform2d& targetFromWindow,
                                  const Vector2i& rasterSize) {
  return impl_->beginPatternWindow(windowRect, targetFromWindow, rasterSize);
}

void Renderer::endPatternTile(bool forStroke, std::optional<std::uint64_t> spanSlot) {
  impl_->endPatternTile(forStroke, spanSlot);
}

void Renderer::setPaint(const PaintParams& paint) {
  impl_->setPaint(paint);
}

void Renderer::drawPath(const PathShape& path, const StrokeParams& stroke) {
  impl_->drawPath(path, stroke);
}

void Renderer::drawRect(const Box2d& rect, const StrokeParams& stroke) {
  impl_->drawRect(rect, stroke);
}

void Renderer::drawEllipse(const Box2d& bounds, const StrokeParams& stroke) {
  impl_->drawEllipse(bounds, stroke);
}

void Renderer::drawImage(const ImageResource& image, const ImageParams& params) {
  impl_->drawImage(image, params);
}

void Renderer::drawBitmap(const RendererBitmap& bitmap, const ImageParams& params) {
  // Forward so the backend's zero-copy premultiplied path is reachable -
  // falling through to the base default here would convert through the
  // unpremultiplied ImageResource contract on every compositor blit.
  impl_->drawBitmap(bitmap, params);
}

bool Renderer::drawTextureSnapshot(const RendererTextureSnapshot& texture, const Box2d& targetRect,
                                   double opacity, bool pixelated) {
  return impl_->drawTextureSnapshot(texture, targetRect, opacity, pixelated);
}

void Renderer::drawText(Registry& registry, const components::ComputedTextComponent& text,
                        const TextParams& params) {
  impl_->drawText(registry, text, params);
}

RendererBitmap Renderer::takeSnapshot() const {
  return impl_->takeSnapshot();
}

RendererBitmap Renderer::takePremultipliedSnapshot() const {
  return impl_->takePremultipliedSnapshot();
}

RendererBitmap Renderer::takeSnapshotInterruptibly(
    const std::function<bool()>& shouldCancel) const {
  return impl_->takeSnapshotInterruptibly(shouldCancel);
}

RendererReadbackStats Renderer::consumeReadbackStats() {
  return impl_->consumeReadbackStats();
}

RendererReadbackStats Renderer::peekReadbackStats() const {
  return impl_->peekReadbackStats();
}

std::shared_ptr<const RendererTextureSnapshot> Renderer::takeTextureSnapshot() {
  return impl_->takeTextureSnapshot();
}

const RendererTextureSnapshot* Renderer::borrowTextureSnapshot() {
  return impl_->borrowTextureSnapshot();
}

bool Renderer::supportsTextureSnapshotCompositing() const {
  return impl_->supportsTextureSnapshotCompositing();
}

bool Renderer::requiresTextureSnapshotPresentation() const {
  return impl_->requiresTextureSnapshotPresentation();
}

RendererFilterPreparationBudget* Renderer::filterPreparationBudget() {
  return impl_->filterPreparationBudget();
}

RendererCssMaskRasterWorkBudget* Renderer::cssMaskRasterWorkBudget() {
  return impl_->cssMaskRasterWorkBudget();
}

std::unique_ptr<RendererInterface> Renderer::createOffscreenInstance() const {
  return impl_->createOffscreenInstance();
}

void Renderer::setOffscreenCreationHookForTesting(std::function<void()> hook) {
  impl_->setOffscreenCreationHookForTesting(std::move(hook));
}

void Renderer::replaceSurfaceBudgetLimitsForTesting(RendererSurfaceBudget::Limits limits) {
  impl_->replaceSurfaceBudgetLimitsForTesting(limits);
}

RendererResourceStats Renderer::resourceStats() const {
  return impl_->resourceStats();
}

std::uint64_t Renderer::filterBudgetChunksForTesting() const {
  return impl_->filterBudgetChunksForTesting();
}

void Renderer::setDebugGeometryOverlay(bool enabled) {
  impl_->setDebugGeometryOverlay(enabled);
}

bool Renderer::debugGeometryOverlay() const {
  return impl_->debugGeometryOverlay();
}

void Renderer::setMaximumGlyphs(std::size_t maximumGlyphs) {
  impl_->setMaximumGlyphs(maximumGlyphs);
}

std::size_t Renderer::maximumGlyphs() const {
  return impl_->maximumGlyphs();
}

bool Renderer::save(const char* filename) {
  const RendererBitmap snapshot = takeSnapshot();
  if (snapshot.empty()) {
    return false;
  }

  const std::size_t strideInPixels = snapshot.rowBytes / 4u;
  return RendererImageIO::writeRgbaPixelsToPngFile(filename, snapshot.pixels, snapshot.dimensions.x,
                                                   snapshot.dimensions.y, strideInPixels);
}

int Renderer::width() const {
  return impl_->width();
}

int Renderer::height() const {
  return impl_->height();
}

}  // namespace donner::svg
