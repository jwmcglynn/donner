#include "donner/svg/renderer/RendererDriver.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/Length.h"
#include "donner/base/MathUtils.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/base/RelativeLengthMetrics.h"
#include "donner/base/Utils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/AttachedIdLookup.h"
#include "donner/svg/components/ComputedClipPathsComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/DocumentMedia.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/FontPaintDependenciesComponent.h"
#include "donner/svg/components/FontResourceGraph.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationValueSampler.h"
#include "donner/svg/components/filter/ComputedFilterResourceBudget.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/RenderTargetComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowBranch.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/shape/StrokeGeometry.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/ExternalUseStyleContext.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/core/ImageRendering.h"
#include "donner/svg/core/NonScalingStroke.h"
#include "donner/svg/core/Overflow.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"
#include "donner/svg/renderer/FilterRegionContext.h"
#include "donner/svg/renderer/ImageSampling.h"
#include "donner/svg/renderer/PatternTile.h"
#ifdef DONNER_TEXT_ENABLED
#include "donner/svg/renderer/PlacedTextGeometry.h"
#include "donner/svg/text/OpenTypeSvgGlyph.h"
#endif
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/renderer/SubDocumentWarnings.h"
#include "donner/svg/renderer/common/RenderingInstanceView.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg {

using renderer_detail::RendererFilterImageCacheKey;
using renderer_detail::RendererFilterImageDocumentRevision;
using renderer_detail::RendererFilterPreparedImage;

struct RendererDriverTextFrameCache {
  struct Group {
    components::ComputedTextComponent text;
    std::shared_ptr<PreparedTextDraw> prepared;
    bool stylesResolved = false;
  };

  struct Root {
    std::unordered_map<Entity, Group> groups;
    Box2d elementBounds;
#ifdef DONNER_TEXT_ENABLED
    /// SVG glyph choices of the whole root, made in glyph order before any group draws.
    std::shared_ptr<OpenTypeSvgGlyphSelector> svgGlyphs;
#endif
    bool prepared = false;
  };

  using Roots = std::unordered_map<Entity, Root>;
  std::unordered_map<Registry*, Roots> roots;
  std::unordered_map<Registry*, std::unordered_map<Entity, std::optional<TextStyleContext>>>
      shadowStyles;
  /// \ref RendererDriver::hostFontOverlay per host registry and the digest of the overlay the
  /// host was itself lent (zero for none), for the current frame.
  std::map<std::pair<const Registry*, std::uint64_t>,
           std::shared_ptr<const FontManager::HostFontOverlay>>
      hostFonts;
  /// The number of each document whose text this driver drew, for \ref
  /// components::SpanPatternSlotId.
  std::unordered_map<const Registry*, std::uint32_t> spanPatternDocuments;

  /// Forget what the previous frame prepared and numbered.
  void clearFrame() {
    roots.clear();
    shadowStyles.clear();
    hostFonts.clear();
    spanPatternDocuments.clear();
  }

  /// The first span pattern slot of \p instance in \p registry's document. An instance that
  /// stages no span pattern gets zero without numbering its document.
  std::uint64_t spanPatternSlotBase(const Registry& registry,
                                    const components::RenderingInstanceComponent& instance) {
    if (instance.spanPatternPaints.empty()) {
      return 0;
    }
    const auto [found, inserted] = spanPatternDocuments.try_emplace(
        &registry, static_cast<std::uint32_t>(spanPatternDocuments.size()));
    return components::SpanPatternSlotId(found->second, instance.drawOrder, 0);
  }

  // A pattern or marker can revisit text in the same registry with a different paint context.
  // Keep its preparations separate without evicting the caller's text between effect runs.
  class ScopedRegistryOccurrence {
  public:
    ScopedRegistryOccurrence(RendererDriverTextFrameCache& cache, Registry& registry)
        : cache_(cache), registry_(&registry) {
      savedRoots_.swap(cache_.roots[registry_]);
    }

    ~ScopedRegistryOccurrence() { savedRoots_.swap(cache_.roots[registry_]); }

    ScopedRegistryOccurrence(const ScopedRegistryOccurrence&) = delete;
    ScopedRegistryOccurrence& operator=(const ScopedRegistryOccurrence&) = delete;

  private:
    RendererDriverTextFrameCache& cache_;
    Registry* registry_;
    Roots savedRoots_;
  };
};

namespace {

/**
 * Deliver one render warning to the host's sink, or print it to stderr only in verbose mode.
 *
 * @param warningSink Host destination, or null when the host did not provide one.
 * @param verbose Whether warnings without a host destination are printed.
 * @param warning The warning to deliver.
 */
void ReportRenderWarning(ParseWarningSink* warningSink, bool verbose, ParseDiagnostic&& warning) {
  if (warningSink != nullptr) {
    warningSink->add(std::move(warning));
  } else if (verbose) {
    std::cerr << warning << '\n';
  }
}

class ScopedTextPathMeasurementWorkEpoch {
public:
  explicit ScopedTextPathMeasurementWorkEpoch(Registry& registry) {
    auto& context = registry.ctx();
    if (!context.contains<components::DocumentResourceFamilyContext>()) {
      context.emplace<components::DocumentResourceFamilyContext>();
    }
    auto& familyContext = context.get<components::DocumentResourceFamilyContext>();
    if (!familyContext.budget) {
      familyContext.budget = std::make_shared<components::DocumentResourceFamilyBudget>();
    }
    family_ = familyContext.budget;
    family_->beginTextPathMeasurementWorkEpoch();
  }

  ~ScopedTextPathMeasurementWorkEpoch() { family_->endTextPathMeasurementWorkEpoch(); }

  ScopedTextPathMeasurementWorkEpoch(const ScopedTextPathMeasurementWorkEpoch&) = delete;
  ScopedTextPathMeasurementWorkEpoch& operator=(const ScopedTextPathMeasurementWorkEpoch&) = delete;

private:
  std::shared_ptr<components::DocumentResourceFamilyBudget> family_;
};

/// Record which font state @p paint's dependencies were captured under.
void StampFontIdentity(const FontManager* manager,
                       components::FontPaintDependenciesComponent& paint) {
  paint.fontResourceRevision = manager ? manager->fontResourceRevision() : 0;
  paint.hostFontKey = manager ? manager->hostFontKey() : 0;
}

class CapturePaintFontDependencies {
public:
  CapturePaintFontDependencies(Registry& registry, Entity host, bool preparesReferences)
      : registry_(registry),
        host_(host),
        manager_(registry.ctx().find<FontManager>()),
        preparesReferences_(preparesReferences) {
    if (manager_) {
      capture_.emplace(*manager_, dependencies_);
    }
  }

  ~CapturePaintFontDependencies() {
    capture_.reset();
    if (!registry_.valid(host_)) {
      return;
    }
    auto& paint = registry_.get_or_emplace<components::FontPaintDependenciesComponent>(host_);
    const bool preparationChanged = preparesReferences_ && !paint.prepared;
    if (preparationChanged || !dependencies_.empty()) {
      StampFontIdentity(manager_, paint);
    }
    const auto before = paint.fontDependencies;
    paint.prepared |= preparesReferences_;
    for (const auto& dependency : dependencies_) {
      const auto existing = std::find_if(
          paint.fontDependencies.begin(), paint.fontDependencies.end(), [&](const auto& face) {
            return face.family == dependency.family && face.request == dependency.request;
          });
      if (existing == paint.fontDependencies.end()) {
        paint.fontDependencies.push_back(dependency);
      } else {
        *existing = dependency;
      }
    }
    if (preparationChanged || before != paint.fontDependencies) {
      components::InvalidateFontResourcePreparation(registry_);
    }
  }

private:
  Registry& registry_;
  Entity host_;
  FontManager* manager_;
  bool preparesReferences_;
  std::vector<FontFaceDependency> dependencies_;
  std::optional<FontManager::DependencyCapture> capture_;
};

static_assert(components::kMaximumFontChildDocuments ==
              components::SubDocumentCache::Limits{}.maximumDocuments);

template <typename T>
bool VectorContains(const std::vector<T>& values, const std::type_identity_t<T>& target) {
  return std::find(values.begin(), values.end(), target) != values.end();
}

template <typename T>
bool VectorInsertUnique(std::vector<T>& values, const std::type_identity_t<T>& target) {
  if (VectorContains(values, target)) {
    return false;
  }
  values.push_back(target);
  return true;
}

template <typename T>
void VectorEraseValue(std::vector<T>& values, const std::type_identity_t<T>& target) {
  const auto it = std::find(values.begin(), values.end(), target);
  if (it != values.end()) {
    values.erase(it);
  }
}

class ActiveFontSubDocument {
public:
  ActiveFontSubDocument(std::vector<const DocumentState*>& active, const DocumentState* document)
      : active_(active), document_(document) {}
  ~ActiveFontSubDocument() { VectorEraseValue(active_, document_); }
  ActiveFontSubDocument(const ActiveFontSubDocument&) = delete;
  ActiveFontSubDocument& operator=(const ActiveFontSubDocument&) = delete;

private:
  std::vector<const DocumentState*>& active_;
  const DocumentState* document_;
};

bool HasCompleteFragmentRange(const Registry& registry, Entity target,
                              const components::RenderingInstanceComponent& instance) {
  if (instance.subtreeLastEntity != entt::null) {
    return registry.valid(instance.subtreeLastEntity);
  }
  if (instance.subtreeInfo) {
    return instance.subtreeInfo->firstRenderedEntity == target &&
           registry.valid(instance.subtreeInfo->lastRenderedEntity);
  }
  // A text root draws its own complete span layout without traversing child instances.
  if (registry.all_of<components::ComputedTextComponent>(instance.dataEntity)) {
    return true;
  }
  const auto* tree = registry.try_get<donner::components::TreeComponent>(target);
  return tree && tree->firstChild() == entt::null;
}

bool SameChildFontEvidence(const components::ChildFontPaintDependencies& a,
                           const components::ChildFontPaintDependencies& b) {
  return a.fontDependencies == b.fontDependencies &&
         a.renderedFontDependencies == b.renderedFontDependencies &&
         a.needsRender == b.needsRender && a.renderedNeedsRender == b.renderedNeedsRender &&
         a.resourceLimit == b.resourceLimit && a.renderedResourceLimit == b.renderedResourceLimit;
}

/// Device-pixel threshold below which a draw call is skipped as "too small to
/// meaningfully influence the render". At 0.25 px per axis, the entire shape
/// fits inside a quarter of a pixel - even with rasterizer AA, fill contribution
/// rounds to < 1 subpixel. Strokes and markers are accounted for by inflating
/// the bounds before this check.
inline constexpr double kMinCullableExtentDevicePx = 0.25;

/// Maximum nesting depth for chained `<feImage>` fragment references
/// (filter1→rect3→filter2→rect4→...). The visited-set guard already stops a true
/// *cycle*, but an arbitrarily long *acyclic* chain would otherwise recurse once
/// per link - each level standing up a GPU offscreen instance - and can exhaust
/// the native stack (issue #552, segfault on macOS/Metal). Past this depth the
/// over-deep fragment is rendered as empty/transparent instead of recursing
/// further. Real documents nest at most a couple of levels (resvg's
/// `chained-feImage` is depth 2); 32 is far above any legitimate use while still
/// safely bounding stack growth.
inline constexpr int kMaxFeImageFragmentDepth = 32;

/// Slack margin (in device pixels) applied when intersecting the viewport for
/// culling. Keeps fractional-pixel strokes at the viewport edge safely on-screen
/// - we'd rather do a little extra work than cull content the user should see.
inline constexpr double kViewportCullSlackDevicePx = 1.0;

class ScopedFrameResourceScope {
public:
  explicit ScopedFrameResourceScope(RendererInterface& renderer) : renderer_(renderer) {
    renderer_.beginFrameResourceScope();
  }

  ~ScopedFrameResourceScope() { renderer_.endFrameResourceScope(); }

private:
  RendererInterface& renderer_;
};

// A mask can consume its shadow tree while the owning group's children remain pending.
bool HasPendingSubtree(const RenderingInstanceView& view, const Registry& registry,
                       const components::RenderingInstanceComponent& instance) {
  if (!instance.subtreeInfo || view.done()) {
    return false;
  }
  const auto& last = registry.get<components::RenderingInstanceComponent>(
      instance.subtreeInfo->lastRenderedEntity);
  return view.get().drawOrder <= last.drawOrder;
}

Vector2i CheckedRenderingSize(const RenderViewport& viewport) {
  constexpr double kMaximumDimension = static_cast<double>(std::numeric_limits<int>::max());
  if (!std::isfinite(viewport.size.x) || !std::isfinite(viewport.size.y) || viewport.size.x < 0.0 ||
      viewport.size.y < 0.0 || viewport.size.x > kMaximumDimension ||
      viewport.size.y > kMaximumDimension) {
    return Vector2i::Zero();
  }
  return Vector2i(static_cast<int>(viewport.size.x), static_cast<int>(viewport.size.y));
}

double ResolvedStrokeWidth(Registry& registry,
                           const components::RenderingInstanceComponent& instance,
                           const PropertyRegistry& properties);

/// Surface-space bounds of @p localBox grown by the furthest the stroke of @p style can reach from
/// the centerline, including the worst-case miter tip and square-cap corner, or the box itself
/// when the element's resolved stroke paints nothing. @p strokeWidth is the stroke width in user
/// units, resolved from its authored length as the draw resolves it (\ref ResolvedStrokeWidth):
/// the authored number alone would read `5em` as 5 and `0.5in` as 0.5.
///
/// The stroke inflate is applied in the space the stroke is actually expanded in: host space at
/// the authored width for a \ref NonScalingStrokeMode::HostSpace stroke, local space at the
/// CTM-adjusted width otherwise. Applying an area-average local inflate to a host-space stroke (or
/// the authored host inflate to a local one) under-counts along one axis of an anisotropic CTM and
/// wrongly culls a visible stroke. Returns `std::nullopt` when the reach is not finite, which
/// reads as "cannot bound" rather than substituting a bound that may under-count.
std::optional<Box2d> StrokedDeviceBox(Box2d localBox,
                                      const components::ComputedStyleComponent& style,
                                      const components::ResolvedPaintServer& resolvedStroke,
                                      double strokeWidth, NonScalingStrokeMode strokeMode,
                                      const Transform2d& worldFromEntity,
                                      const Transform2d& surfaceFromCanvas) {
  if (style.properties()) {
    const auto& props = *style.properties();
    if (components::HasPaint(resolvedStroke) && strokeWidth > 0.0) {
      const double inflate = StrokeCullHalfExtent(
          EffectiveStrokeWidth(strokeWidth, strokeMode, worldFromEntity),
          props.strokeLinecap.get().value(), props.strokeLinejoin.get().value(),
          props.strokeMiterlimit.get().value());
      if (!std::isfinite(inflate)) {
        return std::nullopt;
      }

      const Vector2d inflateVector(inflate, inflate);
      if (strokeMode == NonScalingStrokeMode::HostSpace) {
        const Box2d hostBox = worldFromEntity.transformBox(localBox);
        return surfaceFromCanvas.transformBox(
            Box2d(hostBox.topLeft - inflateVector, hostBox.bottomRight + inflateVector));
      }

      localBox = Box2d(localBox.topLeft - inflateVector, localBox.bottomRight + inflateVector);
    }
  }

  return (worldFromEntity * surfaceFromCanvas).transformBox(localBox);
}

/// Compute the draw call's device (surface) space AABB, inclusive of stroke reach (see
/// \ref StrokedDeviceBox), for the given entity, or `std::nullopt` if the entity has no drawable
/// content that this pass can cheaply bound (i.e., it's a group, or it's text/<image> whose bounds
/// live in a different component than `ComputedPathComponent`).
std::optional<Box2d> DeviceDrawableBoundsWithStroke(
    Registry& registry, const components::RenderingInstanceComponent& instance,
    const EntityHandle& dataHandle, const components::ComputedStyleComponent& style,
    NonScalingStrokeMode strokeMode, const Transform2d& worldFromEntity,
    const Transform2d& surfaceFromCanvas) {
  const auto* path = dataHandle.try_get<components::ComputedPathComponent>();
  if (!path) {
    // Text and <image> draws are not culled by this path: text measurement would require asking
    // the text engine, and `<image>` bounds live on `ComputedSizedElementComponent`. Both are far
    // rarer than paths in complex documents, where culling pays off.
    return std::nullopt;
  }

  const Box2d box = path->localBounds();
  if (box.isEmpty()) {
    return std::nullopt;
  }
  const double strokeWidth =
      style.properties() ? ResolvedStrokeWidth(registry, instance, *style.properties()) : 0.0;
  return StrokedDeviceBox(box, style, instance.resolvedStroke, strokeWidth, strokeMode,
                          worldFromEntity, surfaceFromCanvas);
}

#ifdef DONNER_TEXT_ENABLED
/// The text engine when it, rather than ShapeSystem, owns @p handle's object bounding box.
///
/// Not `TextComponent`: `<a>` carries one unconditionally so that it can act as a text content
/// element when nested in text, but outside text it is an ordinary group whose box comes from its
/// children's shapes. Asking the text engine for that element's box would trip its assertion that
/// a text root exists.
const TextEngine* ObjectBoxTextEngine(Registry& registry, EntityHandle handle) {
  const auto* textEngine = registry.ctx().find<TextEngine>();
  return textEngine && textEngine->textRootEntity(handle) != entt::null ? textEngine : nullptr;
}
#endif

/// Return the SVG object bounding box used by objectBoundingBox effects.
///
/// ShapeSystem covers path-backed elements and their path-backed descendants, but text geometry
/// is produced by TextEngine instead of ComputedPathComponent. Falling back to an empty shape box
/// for text collapses objectBoundingBox filter regions to zero and clips the entire filter output.
/// @p shapeBudget, when given, bounds the work of measuring shape geometry.
std::optional<Box2d> RenderingObjectBoundingBox(
    Registry& registry, EntityHandle handle,
    components::CircleClipGeometryBudget* shapeBudget = nullptr) {
#ifdef DONNER_TEXT_ENABLED
  if (const TextEngine* textEngine = ObjectBoxTextEngine(registry, handle)) {
    return textEngine->computedObjectBoundingBox(handle);
  }
#else
  (void)registry;
#endif

  return components::ShapeSystem().getShapeBounds(handle, shapeBudget);
}

/// Collect the geometry \ref RenderingObjectBoundingBox bounds into @p collector, placed in a
/// measurement space by @p spaceFromEntity. A text box is collected as a box; an empty text has no
/// box and collects nothing, as in-document bounds skip it.
void CollectRenderingObjectGeometry(Registry& registry, EntityHandle handle,
                                    const Transform2d& spaceFromEntity,
                                    const components::BoundsGeometryCollector& collector) {
#ifdef DONNER_TEXT_ENABLED
  if (const TextEngine* textEngine = ObjectBoxTextEngine(registry, handle)) {
    const Box2d box = textEngine->computedObjectBoundingBox(handle);
    if (!box.isEmpty()) {
      collector.pieces.push_back(
          components::BoundsGeometryPiece{.spaceFromPiece = spaceFromEntity, .geometry = box});
    }
    return;
  }
#else
  (void)registry;
#endif

  // Geometry that cannot be bounded contributes nothing, as its object bounding box would be empty.
  (void)components::ShapeSystem().collectShapeGeometry(handle, spaceFromEntity, collector);
}

bool IsNonDrawingContainer(const EntityHandle& dataHandle) {
  const auto* type = dataHandle.try_get<components::ElementTypeComponent>();
  if (type == nullptr) {
    return false;
  }

  // A mask/clipPath or <use> root contributes through its shadow children, not a direct path on
  // the root instance. Walking those children gives a conservative bound (including extra mask
  // geometry is safe because a mask can only remove source coverage).
  switch (type->type()) {
    case ElementType::A:
    case ElementType::ClipPath:
    case ElementType::Defs:
    case ElementType::G:
    case ElementType::Mask:
    case ElementType::SVG:
    case ElementType::Switch:
    case ElementType::Symbol:
    case ElementType::Use: return true;
    default: return false;
  }
}

/// Returns true if the transformed AABB should be skipped because it falls
/// outside the render target or because it's below the sub-pixel visible
/// threshold. Device-pixel coordinates assumed.
bool ShouldCullDeviceBox(const Box2d& deviceBox, const Box2d& renderingBounds) {
  const double minX = deviceBox.topLeft.x;
  const double minY = deviceBox.topLeft.y;
  const double maxX = deviceBox.bottomRight.x;
  const double maxY = deviceBox.bottomRight.y;

  // Viewport culling: entire box is beyond one of the four edges, with a
  // one-device-pixel slack to tolerate floating-point drift at the boundary.
  if (maxX < renderingBounds.topLeft.x - kViewportCullSlackDevicePx ||
      maxY < renderingBounds.topLeft.y - kViewportCullSlackDevicePx ||
      minX > renderingBounds.bottomRight.x + kViewportCullSlackDevicePx ||
      minY > renderingBounds.bottomRight.y + kViewportCullSlackDevicePx) {
    return true;
  }

  // Too-small culling: both axes below the quarter-pixel threshold. One-axis
  // line segments (extent == 0 along one axis) aren't culled here - strokes
  // of thin lines must still render.
  const double extentX = maxX - minX;
  const double extentY = maxY - minY;
  if (extentX < kMinCullableExtentDevicePx && extentY < kMinCullableExtentDevicePx) {
    return true;
  }

  return false;
}

}  // namespace

namespace {

css::RGBA ResolvedCurrentColor(const PropertyRegistry& properties);

components::ResolvedPaintServer resolvePaintServer(Registry& registry, const PaintServer& paint) {
  if (paint.is<PaintServer::Solid>()) {
    return paint.get<PaintServer::Solid>();
  }

  if (paint.is<PaintServer::ElementReference>()) {
    const auto& ref = paint.get<PaintServer::ElementReference>();
    // Only a gradient or pattern paints; a reference to any other element takes the fallback or
    // paints nothing, as for a shape.
    auto resolvedRef = ref.reference.resolve(registry);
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

/// Keep inherited span URLs qualified to the scoped host and reject unsupported host patterns.
components::ResolvedPaintServer ResolveExternalSpanPaint(Registry& registry, bool stroke) {
  const auto resolved = components::StyleSystem::externalHostPaint(registry, stroke);
  if (const auto* reference = std::get_if<components::PaintResolvedReference>(&resolved);
      reference && reference->reference.handle.all_of<components::ComputedPatternComponent>()) {
    components::StyleSystem::rejectExternalHostResource(registry);
    if (reference->fallback) {
      return PaintServer::Solid(*reference->fallback);
    }
    return PaintServer::None();
  }
  return resolved;
}

/// Resolve decoration metrics only when the text engine is available for this draw.
std::optional<ResolvedTextFont> ResolveDecorationFont(Registry& registry, Entity source,
                                                      const Box2d& viewBox,
                                                      const FontMetrics& fontMetrics) {
  const auto* engine = registry.ctx().find<TextEngine>();
  return engine ? std::optional(
                      engine->resolveUsedFont(EntityHandle(registry, source), viewBox, fontMetrics))
                : std::nullopt;
}

/// How a span's ancestors, up to its text root, decide which instance paints it and how much
/// `opacity` that instance's isolated layer does not already apply.
struct SpanLayerOwnership {
  /// The \ref xml_tspan or \ref xml_textPath whose own rendering instance paints the span, or
  /// `entt::null` when the text root's own instance paints it.
  Entity effectOwner = entt::null;
  /// Product of the `opacity` of every text content element from the span's source entity up to,
  /// but excluding, the element named by \ref effectOwner, or the text root when it is null.
  double opacity = 1.0;
};

/**
 * @brief Walk from a span's source entity towards its text root, resolving which rendering
 * instance paints the span and the `opacity` product below that instance.
 *
 * A \ref xml_tspan or \ref xml_textPath carrying `clip-path`, `mask`, or `filter` renders through
 * its own instance, which is marked by \ref components::RenderingInstanceComponent::textSpanRoot.
 * That element's own `opacity` rides on the isolated layer the driver pushes for its instance,
 * exactly like a \ref xml_g, so the walk stops below it and leaves its `opacity` out of the
 * product. With no such ancestor-or-self the text root's own instance paints the span and owns its
 * `opacity` the same way.
 *
 * @param registry The registry to query.
 * @param textRootEntity Root text entity, where the walk stops.
 * @param spanSourceEntity The span's source entity.
 * @param spansHaveOwnEffectInstances Whether the copy being drawn has the per-span instances at
 *   all. A `<use>` shadow copy does not, so no layer applies a span-level `opacity` there and the
 *   product must run all the way to the text root.
 * @return The owning span entity and the opacity product below it.
 */
SpanLayerOwnership ResolveSpanLayerOwnership(Registry& registry, Entity textRootEntity,
                                             Entity spanSourceEntity,
                                             bool spansHaveOwnEffectInstances) {
  SpanLayerOwnership ownership;
  for (Entity current = spanSourceEntity;
       current != entt::null && current != textRootEntity &&
       !registry.all_of<components::TextRootComponent>(current);) {
    if (spansHaveOwnEffectInstances) {
      const auto* instance = registry.try_get<components::RenderingInstanceComponent>(current);
      if (instance != nullptr && instance->textSpanRoot == textRootEntity) {
        ownership.effectOwner = current;
        return ownership;
      }
    }

    if (const auto* style = registry.try_get<components::ComputedStyleComponent>(current);
        style != nullptr && style->properties()) {
      ownership.opacity *= style->properties()->opacity.get().value();
    }

    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    current = tree != nullptr ? tree->parent() : entt::null;
  }

  return ownership;
}

/// Resolve an instance style entity to its authored text data.
/// @param registry Document storage. @param styleEntity Rendered instance entity.
Entity AuthoredTextEntity(Registry& registry, Entity styleEntity) {
  const auto* shadow = registry.try_get<components::ShadowEntityComponent>(styleEntity);
  return shadow ? shadow->lightEntity : styleEntity;
}

using components::StrokeLengthResolver;

/// The stroke width of the shape drawn for \p instance, in user units: its authored length
/// resolved as `toStrokeParams` resolves it, before any `non-scaling-stroke` adjustment. Font,
/// viewport and physical units all resolve; a plain user-unit or `px` width skips the viewport
/// lookup, which resolves it to the same number.
double ResolvedStrokeWidth(Registry& registry,
                           const components::RenderingInstanceComponent& instance,
                           const PropertyRegistry& properties) {
  return components::LayoutSystem::resolveStrokeWidth(instance.dataHandle(registry),
                                                      instance.styleHandle(registry),
                                                      properties.strokeWidth.get().value());
}

/// Builds the decoration that \p declaringProperties declare, painted with the style of
/// \p provider. Its stroke width resolves as the text root's does (\ref StrokeLengthResolver),
/// against the provider's own font size, then multiplied by \p strokeScale, the text's
/// `non-scaling-stroke` adjustment.
/// Origin of a span's local paint for matching against staged span pattern slots.
components::SpanPatternSource SpanPatternSourceForPaint(const PaintServer& paint) {
  if (paint.is<PaintServer::ContextFill>()) {
    return components::SpanPatternSource::ContextFill;
  }
  if (paint.is<PaintServer::ContextStroke>()) {
    return components::SpanPatternSource::ContextStroke;
  }
  return components::SpanPatternSource::OwnReference;
}

/// The span pattern slot of the pattern \p paint references among \p slots, if any.
std::optional<std::uint64_t> SpanPatternSlot(
    const std::unordered_map<std::uint64_t, std::uint64_t>& slots,
    const components::ResolvedPaintServer& paint, bool forStroke,
    components::SpanPatternSource source) {
  const auto* reference = std::get_if<components::PaintResolvedReference>(&paint);
  if (reference == nullptr) {
    return std::nullopt;
  }
  const auto found = slots.find(
      components::SpanPatternKey(reference->reference.handle.entity(), forStroke, source));
  return found != slots.end() ? std::optional(found->second) : std::nullopt;
}

/// Resolves the staged span pattern slot for one decoration origin paint, or nullopt when none
/// applies.
std::optional<std::uint64_t> ResolveDecorationPatternSlot(
    const std::unordered_map<std::uint64_t, std::uint64_t>& patternSlots,
    const components::ResolvedPaintServer& resolved, const PaintServer& localPaint,
    bool externalHost, bool forStroke) {
  if (externalHost || patternSlots.empty()) {
    return std::nullopt;
  }
  return SpanPatternSlot(patternSlots, resolved, forStroke, SpanPatternSourceForPaint(localPaint));
}

template <typename ResolvePaint>
std::optional<components::TextDecorationOrigin> BuildDecorationOrigin(
    Registry& registry, Entity provider, const PropertyRegistry& declaringProperties,
    const Box2d& viewBox, const FontMetrics& baseFm, double strokeScale,
    const std::unordered_map<std::uint64_t, std::uint64_t>& patternSlots,
    const ResolvePaint& resolveSpanPaint) {
  const auto* providerStyle = registry.try_get<components::ComputedStyleComponent>(provider);
  if (!providerStyle || !providerStyle->properties()) {
    return std::nullopt;
  }
  {
    const auto& props = *providerStyle->properties();
    const PaintServer fillPaint = props.fill.get().value();
    const PaintServer strokePaint = props.stroke.get().value();
    components::TextDecorationOrigin origin;
    origin.lines = declaringProperties.textDecoration.get().value();
    origin.fill = resolveSpanPaint(fillPaint, providerStyle->externalFill, false);
    origin.stroke = resolveSpanPaint(strokePaint, providerStyle->externalStroke, true);
    origin.fillOpacity = props.fillOpacity.get().value();
    origin.strokeOpacity = props.strokeOpacity.get().value();
    origin.strokeWidth = StrokeLengthResolver(EntityHandle(registry, provider), viewBox,
                                              strokeScale)(props.strokeWidth.get().value());
    origin.paintOrder = props.paintOrder.get().value();
    origin.style =
        declaringProperties.textDecorationStyle.get().value_or(TextDecorationStyle::Solid);
    // SVG 2 section 11.11 paints the decoration with the fill and stroke where it is declared; an
    // author-specified text-decoration-color (CSS Text Decoration 3) replaces that fill paint.
    // currentcolor resolves against the declaring element's color.
    if (const auto color = declaringProperties.textDecorationColor.get()) {
      const css::RGBA currentColor = declaringProperties.color.get()
                                         .value_or(css::Color(css::RGBA(0, 0, 0, 0xFF)))
                                         .resolve(css::RGBA(0, 0, 0, 0xFF), 1.0f);
      origin.fill = PaintServer::Solid(css::Color(color->resolve(currentColor, 1.0f)));
    }
    origin.fillPatternSlot = ResolveDecorationPatternSlot(
        patternSlots, origin.fill, fillPaint, providerStyle->externalFill, /*forStroke=*/false);
    origin.strokePatternSlot =
        ResolveDecorationPatternSlot(patternSlots, origin.stroke, strokePaint,
                                     providerStyle->externalStroke, /*forStroke=*/true);
    origin.font = ResolveDecorationFont(registry, provider, viewBox, baseFm);
    origin.thickness = declaringProperties.textDecorationThickness.get().value();
    if (origin.thickness.kind == TextDecorationThickness::Kind::Length) {
      const double usedSize =
          origin.font ? origin.font->usedSizePx : props.fontSize.get().value().value;
      FontMetrics decMetrics =
          components::LayoutSystem::resolveFontMetrics(registry, provider, viewBox);
      double value = 0.0;
      if (origin.thickness.value.hasMathExpr()) {
        const CssMathExprPtr bound = origin.thickness.value.mathExpr->bindDeclaringLengths(
            decMetrics.fontSize, decMetrics.rootFontSize, usedSize);
        value = bound->evaluate(viewBox, decMetrics, LengthExtent::Mixed);
      } else if (origin.thickness.value.unit == Lengthd::Unit::Percent) {
        value = origin.thickness.value.value * usedSize / 100.0;
      } else {
        value = origin.thickness.value.toPixels(viewBox, decMetrics);
      }
      origin.thickness.value = Lengthd(value, Lengthd::Unit::Px);
    }
    return origin;
  }
}

void RetainSpanDecorations(Registry& registry, components::ComputedTextComponent::TextSpan& span,
                           std::span<components::TextDecorationOrigin> origins, std::size_t count) {
  if (count != 0) {
    if (!registry.ctx().contains<components::DocumentResourceFamilyContext>()) {
      registry.ctx().emplace<components::DocumentResourceFamilyContext>();
    }
    auto& family = registry.ctx().get<components::DocumentResourceFamilyContext>();
    if (!family.budget) {
      family.budget = std::make_shared<components::DocumentResourceFamilyBudget>();
    }
    std::reverse(origins.begin(), origins.begin() + count);
    span.decorations =
        components::TextDecorationData::Create(family.budget, std::span(origins).first(count));
    if (span.decorations) {
      for (const auto& origin : span.decorations->origins()) {
        span.textDecoration |= origin.lines;
      }
    }
  }
}

Entity DecorationProvider(Registry& registry, Entity origin, Entity nearestText) {
  if (registry.all_of<components::TextComponent>(AuthoredTextEntity(registry, origin))) {
    return origin;
  }
  return nearestText == entt::null ? origin : nearestText;
}

template <typename ResolvePaint>
void ResolveSpanDecorations(Registry& registry, Entity styleEntity,
                            components::ComputedTextComponent::TextSpan& span, const Box2d& viewBox,
                            const FontMetrics& baseFm, double strokeScale,
                            const std::unordered_map<std::uint64_t, std::uint64_t>& patternSlots,
                            const ResolvePaint& resolveSpanPaint) {
  span.textDecoration = TextDecoration::None;
  span.decorations.reset();
  std::array<components::TextDecorationOrigin, components::TextDecorationData::kMaximumOrigins>
      origins;
  std::size_t count = 0;
  Entity nearestTextStyleEntity =
      registry.all_of<components::TextComponent>(AuthoredTextEntity(registry, styleEntity))
          ? styleEntity
          : entt::null;
  for (Entity walkEntity = styleEntity; walkEntity != entt::null;) {
    if (registry.all_of<components::TextComponent>(AuthoredTextEntity(registry, walkEntity))) {
      nearestTextStyleEntity = walkEntity;
    }
    const auto* walkStyle = registry.try_get<components::ComputedStyleComponent>(walkEntity);
    if (walkStyle && walkStyle->properties() &&
        walkStyle->properties()->textDecoration.get().value() != TextDecoration::None) {
      if (count == origins.size()) {
        return;
      }
      const Entity provider = DecorationProvider(registry, walkEntity, nearestTextStyleEntity);
      if (const auto origin =
              BuildDecorationOrigin(registry, provider, *walkStyle->properties(), viewBox, baseFm,
                                    strokeScale, patternSlots, resolveSpanPaint)) {
        origins[count++] = *origin;
      }
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(walkEntity);
    walkEntity = tree ? tree->parent() : entt::null;
  }
  RetainSpanDecorations(registry, span, origins, count);
}

/// A text span's stroke width, dash lengths and dash offset in user units.
struct SpanStrokeLengths {
  double width = 0.0;                                    ///< `stroke-width`.
  std::shared_ptr<const std::vector<double>> dashArray;  ///< `stroke-dasharray`; null when solid.
  double dashOffset = 0.0;                               ///< `stroke-dashoffset`.
};

/// Resolves the stroke lengths of the spans styled by \p properties, as `toStrokeParams` resolves
/// the text root's (\ref StrokeLengthResolver), multiplied by \p strokeScale, the text's
/// `non-scaling-stroke` adjustment. The dash lengths are returned apart, for the caller to share.
std::pair<SpanStrokeLengths, std::vector<double>> ResolveSpanStrokeLengths(
    EntityHandle style, const PropertyRegistry& properties, const Box2d& viewBox,
    double strokeScale) {
  StrokeLengthResolver toPixels(style, viewBox, strokeScale);

  SpanStrokeLengths lengths;
  lengths.width = toPixels(properties.strokeWidth.get().value());
  lengths.dashOffset = toPixels(properties.strokeDashoffset.get().value());
  std::vector<double> dashes;
  if (const std::optional<StrokeDasharray> dashArray = properties.strokeDasharray.get()) {
    dashes.reserve(dashArray->size());
    for (const Lengthd& dashLength : *dashArray) {
      dashes.push_back(toPixels(dashLength));
    }
  }
  return {lengths, std::move(dashes)};
}

/**
 * The stroke lengths of the spans of one text element, resolved once per style entity, with each
 * distinct dash list kept once.
 *
 * Each text node becomes a span styled by its element, and every element inherits its parent's
 * `stroke-dasharray`, so a text with many child elements, empty ones included, has many spans
 * whose resolved dash lists are equal. Keeping one shared copy of each distinct list bounds the
 * dash lengths the spans retain by the lists the document declares, not by its span count.
 */
class SpanStrokeLengthCache {
public:
  explicit SpanStrokeLengthCache(Registry& registry) : registry_(registry) {}

  /// The stroke lengths of the spans styled by \p styleEntity, whose style is \p properties.
  const SpanStrokeLengths& lengthsFor(Entity styleEntity, const PropertyRegistry& properties,
                                      const Box2d& viewBox, double strokeScale) {
    auto [found, inserted] = byStyle_.try_emplace(styleEntity);
    if (inserted) {
      auto [lengths, dashes] = ResolveSpanStrokeLengths(EntityHandle(registry_, styleEntity),
                                                        properties, viewBox, strokeScale);
      lengths.dashArray = share(std::move(dashes));
      found->second = std::move(lengths);
    }
    return found->second;
  }

private:
  /// The kept copy of \p dashes, or null for a solid stroke.
  std::shared_ptr<const std::vector<double>> share(std::vector<double> dashes) {
    if (dashes.empty()) {
      return nullptr;
    }
    std::size_t hash = dashes.size();
    for (const double dash : dashes) {
      hash = hash * 31 + std::hash<double>()(dash);
    }
    auto [first, last] = distinctDashes_.equal_range(hash);
    for (; first != last; ++first) {
      if (*first->second == dashes) {
        return first->second;
      }
    }
    auto shared = std::make_shared<const std::vector<double>>(std::move(dashes));
    distinctDashes_.emplace(hash, shared);
    return shared;
  }

  Registry& registry_;
  std::unordered_map<Entity, SpanStrokeLengths> byStyle_;
  std::unordered_multimap<std::size_t, std::shared_ptr<const std::vector<double>>> distinctDashes_;
};

/// The viewport box that the spans of \p textRootHandle resolve their lengths against: the text
/// root's, or, for a `<use>` copy, that of the copy's root.
Box2d SpanStyleViewBox(Registry& registry, EntityHandle textRootHandle,
                       const TextStyleContext* styleContext) {
  if (!textRootHandle.registry()) {
    return Box2d();
  }
  return components::LayoutSystem().getViewBox(
      styleContext ? EntityHandle(registry, styleContext->rootEntity) : textRootHandle);
}

/// Sets \p span's stroke from \p properties, the style of \p styleEntity, with its stroke lengths
/// from \p strokeLengths.
void ResolveSpanStroke(const PropertyRegistry& properties, Entity styleEntity, const Box2d& viewBox,
                       double strokeScale, SpanStrokeLengthCache& strokeLengths,
                       components::ComputedTextComponent::TextSpan& span) {
  const SpanStrokeLengths& lengths =
      strokeLengths.lengthsFor(styleEntity, properties, viewBox, strokeScale);
  span.strokeWidth = lengths.width;
  span.strokeDashArray = lengths.dashArray;
  span.strokeDashOffset = lengths.dashOffset;
  span.strokeLinecap = properties.strokeLinecap.get().value();
  span.strokeLinejoin = properties.strokeLinejoin.get().value();
  span.strokeMiterLimit = properties.strokeMiterlimit.get().value();
}

/// The entity whose computed style a span with source \p sourceEntity takes, with that style: the
/// source itself, or the nearest ancestor with computed style so inherited paint and decoration
/// continue to work for nested tspans with no local ComputedStyleComponent. The style is null, or
/// has no properties, when no such ancestor exists.
std::pair<Entity, const components::ComputedStyleComponent*> SpanStyleSource(
    Registry& registry, const TextStyleContext* styleContext, Entity sourceEntity) {
  Entity styleEntity = styleContext ? styleContext->styleEntityFor(sourceEntity) : sourceEntity;
  const auto* style = registry.try_get<components::ComputedStyleComponent>(styleEntity);
  while ((!style || !style->properties()) &&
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

/// Builds the lookup table mapping each staged span pattern's (pattern, source, kind) key to its
/// slot id, \p slotBase plus its index.
std::unordered_map<std::uint64_t, std::uint64_t> BuildSpanPatternSlots(
    std::span<const components::SpanPatternPaint> patterns, std::uint64_t slotBase) {
  std::unordered_map<std::uint64_t, std::uint64_t> slots;
  slots.reserve(patterns.size());
  for (std::size_t index = 0; index < patterns.size(); ++index) {
    slots.emplace(components::SpanPatternKey(patterns[index].reference.reference.handle.entity(),
                                             patterns[index].forStroke, patterns[index].source),
                  slotBase | static_cast<std::uint64_t>(index));
  }
  return slots;
}

/// Clears any previously assigned span pattern slots on \p span.
void ClearSpanPatternSlotPair(components::ComputedTextComponent::TextSpan& span) {
  span.fillPatternSlot.reset();
  span.strokePatternSlot.reset();
}

/// Points \p span's fill and stroke pattern slots at their staged entries in \p patternSlots.
void AssignSpanPatternSlotPair(
    components::ComputedTextComponent::TextSpan& span,
    const components::ComputedStyleComponent& style, const PaintServer& fillPaint,
    const PaintServer& strokePaint,
    const std::unordered_map<std::uint64_t, std::uint64_t>& patternSlots) {
  span.fillPatternSlot = !style.externalFill
                             ? SpanPatternSlot(patternSlots, span.resolvedFill, /*forStroke=*/false,
                                               SpanPatternSourceForPaint(fillPaint))
                             : std::nullopt;
  span.strokePatternSlot =
      !style.externalStroke ? SpanPatternSlot(patternSlots, span.resolvedStroke, /*forStroke=*/true,
                                              SpanPatternSourceForPaint(strokePaint))
                            : std::nullopt;
}

/// Resolves one span paint property against external-host and `context-fill` / `context-stroke`.
components::ResolvedPaintServer ResolveSpanPaintWithContext(
    Registry& registry, const PaintServer& paint, bool externalHost, bool stroke,
    const components::ResolvedPaintServer& contextFill,
    const components::ResolvedPaintServer& contextStroke) {
  if (externalHost) {
    return ResolveExternalSpanPaint(registry, stroke);
  }
  if (paint.is<PaintServer::ContextFill>()) {
    return contextFill;
  }
  if (paint.is<PaintServer::ContextStroke>()) {
    return contextStroke;
  }
  return resolvePaintServer(registry, paint);
}

/// Applies computed paint, stroke, and span pattern slots from \p style onto \p span.
template <typename ResolvePaintFn>
void ApplySpanComputedStyle(components::ComputedTextComponent::TextSpan& span, Entity styleEntity,
                            const components::ComputedStyleComponent* style, const Box2d& viewBox,
                            double strokeScale, SpanStrokeLengthCache& strokeLengths,
                            bool updatePatternSlots,
                            const std::unordered_map<std::uint64_t, std::uint64_t>& patternSlots,
                            const ResolvePaintFn& resolveSpanPaint) {
  if (style == nullptr || !style->properties()) {
    if (updatePatternSlots) {
      ClearSpanPatternSlotPair(span);
    }
    return;
  }
  const PaintServer fillPaint = style->properties()->fill.get().value();
  const PaintServer strokePaint = style->properties()->stroke.get().value();
  span.resolvedFill = resolveSpanPaint(fillPaint, style->externalFill, false);
  span.resolvedStroke = resolveSpanPaint(strokePaint, style->externalStroke, true);
  span.currentColor = ResolvedCurrentColor(*style->properties());
  span.hasComputedPaint = true;
  span.fillOpacity = style->properties()->fillOpacity.get().value();
  span.strokeOpacity = style->properties()->strokeOpacity.get().value();
  ResolveSpanStroke(*style->properties(), styleEntity, viewBox, strokeScale, strokeLengths, span);
  span.paintOrder = style->properties()->paintOrder.get().value();
  if (updatePatternSlots) {
    AssignSpanPatternSlotPair(span, *style, fillPaint, strokePaint, patternSlots);
  }
}

/// Resolves renderer-facing per-span style properties from each span's sourceEntity.
/// Layout-facing span state is delegated to TextEngine.
///
/// `contextFill` / `contextStroke` are the context element's paints for the text instance,
/// substituted when a span's fill or stroke computes to `context-fill` / `context-stroke` - the
/// render-tree instantiation resolved them (including any \ref components::PaintContextRemap) on
/// the instance, and spans share the text element's coordinate space.
///
/// `strokeScale` is the text's `non-scaling-stroke` adjustment (\ref TextStrokeLengthScale), which
/// each span's stroke width and dash lengths, and each decoration's stroke width, take as the text
/// root's stroke does.
///
/// `spansHaveOwnEffectInstances` says whether the copy being drawn has the per-span rendering
/// instances that carry span-level `clip-path` / `mask` / `filter`. When it does not, every span is
/// left for this draw to paint, without those effects.
/// An owner slice that already has layout and layer ownership may skip refreshing those fields.
///
/// `spanPatterns` are the span patterns the drawing instance stages from slot
/// `spanPatternSlotBase`: each span whose own fill or stroke references one of them (directly or
/// via `context-fill` / `context-stroke`) is pointed at its slot.
void resolvePerSpanStyles(Registry& registry, components::ComputedTextComponent& text,
                          EntityHandle textRootHandle,
                          const components::ResolvedPaintServer& contextFill,
                          const components::ResolvedPaintServer& contextStroke, double strokeScale,
                          bool spansHaveOwnEffectInstances, bool refreshLayoutAndOwnership,
                          std::span<const components::SpanPatternPaint> spanPatterns,
                          std::uint64_t spanPatternSlotBase,
                          const TextStyleContext* styleContext = nullptr) {
  if (refreshLayoutAndOwnership) {
    if (auto* textEngine = registry.ctx().find<TextEngine>()) {
      textEngine->resolvePerSpanLayoutStyles(textRootHandle, text, styleContext);
    }
  }

  const auto resolveSpanPaint = [&](const PaintServer& paint, bool externalHost,
                                    bool stroke) -> components::ResolvedPaintServer {
    return ResolveSpanPaintWithContext(registry, paint, externalHost, stroke, contextFill,
                                       contextStroke);
  };

  const Box2d viewBox = SpanStyleViewBox(registry, textRootHandle, styleContext);
  SpanStrokeLengthCache strokeLengths(registry);
  const bool updatePatternSlots = !spanPatterns.empty() || text.spanPatternSlotsAssigned;
  const std::unordered_map<std::uint64_t, std::uint64_t> patternSlots =
      spanPatterns.empty() ? std::unordered_map<std::uint64_t, std::uint64_t>{}
                           : BuildSpanPatternSlots(spanPatterns, spanPatternSlotBase);

  for (auto& span : text.spans) {
    if (span.sourceEntity == entt::null) {
      if (updatePatternSlots) {
        ClearSpanPatternSlotPair(span);
      }
      continue;
    }

    if (refreshLayoutAndOwnership) {
      const SpanLayerOwnership ownership = ResolveSpanLayerOwnership(
          registry, textRootHandle.entity(), span.sourceEntity, spansHaveOwnEffectInstances);
      span.effectOwner = ownership.effectOwner;
      span.opacity = ownership.opacity;
    }

    const FontMetrics baseFm = FontMetrics::DefaultsWithFontSize(12.0);
    const auto [styleEntity, style] = SpanStyleSource(registry, styleContext, span.sourceEntity);
    ApplySpanComputedStyle(span, styleEntity, style, viewBox, strokeScale, strokeLengths,
                           updatePatternSlots, patternSlots, resolveSpanPaint);
    ResolveSpanDecorations(registry, styleEntity, span, viewBox, baseFm, strokeScale, patternSlots,
                           resolveSpanPaint);
  }
  if (updatePatternSlots) {
    text.spanPatternSlotsAssigned = !spanPatterns.empty();
  }
}

/// The part of \p box inside \p bounds, with zero size when they do not meet.
Box2d ClampedIntersection(const Box2d& box, const Box2d& bounds) {
  const Vector2d topLeft(std::max(box.topLeft.x, bounds.topLeft.x),
                         std::max(box.topLeft.y, bounds.topLeft.y));
  return Box2d(topLeft,
               Vector2d(std::max(topLeft.x, std::min(box.bottomRight.x, bounds.bottomRight.x)),
                        std::max(topLeft.y, std::min(box.bottomRight.y, bounds.bottomRight.y))));
}

/// Furthest reach of the strokes of the text that \p instance draws and of its spans, in the units
/// of the text. A span can have a wider stroke than its text element, and a copy made by `<use>`
/// has its own styles.
double TextStrokeReach(Registry& registry, const components::RenderingInstanceComponent& instance,
                       NonScalingStrokeMode strokeMode) {
  double reach = 0.0;
  const EntityHandle text = instance.styleHandle(registry);
  donner::components::ForAllChildrenRecursive(text, [&](EntityHandle element) {
    const auto* style = element.try_get<components::ComputedStyleComponent>();
    if (style == nullptr || !style->properties()) {
      return;
    }
    const PropertyRegistry& properties = *style->properties();
    const double width = components::LayoutSystem::resolveStrokeWidth(
        text, element, properties.strokeWidth.get().value());
    reach = std::max(
        reach, StrokeCullHalfExtent(
                   EffectiveStrokeWidth(width, strokeMode, instance.worldFromEntityTransform),
                   properties.strokeLinecap.get().value(), properties.strokeLinejoin.get().value(),
                   properties.strokeMiterlimit.get().value()));
  });
  return reach;
}

/// Surface bounds of the fill and stroke of a shape or text, or nullopt when its stroke has no
/// finite reach. Markers are painted on their own and do not count.
std::optional<Box2d> FillAndStrokeBounds(Registry& registry,
                                         const components::RenderingInstanceComponent& instance,
                                         const components::ComputedStyleComponent& style,
                                         NonScalingStrokeMode strokeMode,
                                         const Transform2d& surfaceFromCanvas) {
  const EntityHandle styleHandle = instance.styleHandle(registry);
  if (const auto* path = components::ShapeSystem::geometryHandle(styleHandle)
                             .try_get<components::ComputedPathComponent>()) {
    const double strokeWidth =
        style.properties() ? ResolvedStrokeWidth(registry, instance, *style.properties()) : 0.0;
    return StrokedDeviceBox(path->localBounds(), style, instance.resolvedStroke, strokeWidth,
                            strokeMode, instance.worldFromEntityTransform, surfaceFromCanvas);
  }

  const Box2d box = RenderingObjectBoundingBox(registry, styleHandle).value_or(Box2d());
  // Glyphs can reach outside the object bounding box.
  const double reach =
      std::min(box.width(), box.height()) + TextStrokeReach(registry, instance, strokeMode);
  if (!std::isfinite(reach)) {
    return std::nullopt;
  }
  return (instance.worldFromEntityTransform * surfaceFromCanvas)
      .transformBox(box.inflatedBy(reach));
}

/// Extend \p bounds by the regions that \p stages can fill with the element's paint.
void AddFilterRegions(std::span<const components::FilterGraph> stages,
                      const Transform2d& surfaceFromEntity, Box2d& bounds) {
  for (const components::FilterGraph& stage : stages) {
    if (stage.filterRegion) {
      bounds.addBox(surfaceFromEntity.transformBox(*stage.filterRegion));
    }
  }
}

/// Raster limit for a pattern under a filter, whose reach the surface of \p surfaceSize pixels does
/// not bound.
int FilteredPatternRasterLimit(const Vector2d& surfaceSize) {
  constexpr double kMinimum = 64.0;
  return static_cast<int>(std::clamp(2.0 * std::max(surfaceSize.x, surfaceSize.y), kMinimum,
                                     static_cast<double>(kMaxPatternTileRasterDimension)));
}

/// Owned tile bounds and transforms for one pattern placement.
struct PatternPlacement {
  Box2d tileBounds;                           ///< Tile bounds at the pattern origin.
  Transform2d patternContentFromPatternTile;  ///< Transform used while painting the tile content.
  Transform2d targetFromPattern;              ///< Placement of the tile in the consuming entity.
};

/// Transform used while painting the content of a pattern whose tile is \p tileBounds.
Transform2d PatternContentFromPatternTile(const components::ComputedPatternComponent& pattern,
                                          const Box2d& tileBounds, const Box2d& pathBounds) {
  if (pattern.viewBox) {
    return pattern.preserveAspectRatio.elementContentFromViewBoxTransform(tileBounds.toOrigin(),
                                                                          pattern.viewBox);
  }
  return pattern.patternContentUnits == PatternContentUnits::ObjectBoundingBox
             ? Transform2d::Scale(pathBounds.size())
             : Transform2d();
}

/// Resolve pattern placement without changing renderer state or retaining component borrows.
std::optional<PatternPlacement> ResolvePatternPlacement(
    Registry& registry, const components::RenderingInstanceComponent& instance,
    const components::PaintResolvedReference& ref, EntityHandle target,
    const components::ComputedPatternComponent& pattern, Box2d rect) {
  if (components::ViewBoxDisablesRendering(pattern.viewBox)) {
    return std::nullopt;
  }

  const Box2d viewBox = components::LayoutSystem().getViewBox(instance.dataHandle(registry));
  // For paints inherited via `context-fill` / `context-stroke`, objectBoundingBox units resolve
  // against the context element's bounding box instead of the consuming shape's.
  const Box2d pathBounds =
      ref.contextRemap
          ? ref.contextRemap->contextBounds
          : RenderingObjectBoundingBox(registry, instance.styleHandle(registry)).value_or(Box2d());

  const bool objectBoundingBox = pattern.patternUnits == PatternUnits::ObjectBoundingBox;

  if (objectBoundingBox) {
    if (NearZero(pathBounds.width()) || NearZero(pathBounds.height())) {
      return std::nullopt;
    }

    const Vector2d rectSize = rect.size();
    rect.topLeft = rect.topLeft * pathBounds.size() + pathBounds.topLeft;
    rect.bottomRight = rectSize * pathBounds.size() + rect.topLeft;
  }

  const Transform2d patternContentFromPatternTile =
      PatternContentFromPatternTile(pattern, rect, pathBounds);

  // Resolve the pattern's own transform (patternTransform attribute).
  const auto* maybeTransformComponent =
      target.try_get<components::ComputedLocalTransformComponent>();
  Transform2d contextFromPattern;
  if (maybeTransformComponent) {
    const Vector2d origin = maybeTransformComponent->transformOrigin;
    // Pivot order matches shapes (LayoutSystem::getEntityFromParentTransform, #609):
    // `Translate(-origin)*M*Translate(origin)` (left-first `operator*`). The reversed order
    // offsets the pattern tile away from its `transform-origin` pivot (#621).
    const FontMetrics patternFontMetrics =
        components::LayoutSystem::resolveFontMetrics(*target.registry(), target.entity(), viewBox);
    const std::optional<Transform2d> maybeParentFromEntity =
        maybeTransformComponent->rawCssTransform.tryCompute(viewBox, patternFontMetrics);
    if (!maybeParentFromEntity.has_value()) {
      return std::nullopt;
    }
    contextFromPattern =
        Transform2d::Translate(-origin) * *maybeParentFromEntity * Transform2d::Translate(origin);
  }

  // Context paints are positioned in the context element's user space, then remapped into the
  // consuming entity's local space.
  const Transform2d entityFromContextTransform =
      ref.contextRemap ? ref.contextRemap->entityFromContextTransform : Transform2d();
  const Transform2d targetFromPattern =
      Transform2d::Translate(rect.topLeft) * contextFromPattern * entityFromContextTransform;
  if (!std::all_of(std::begin(targetFromPattern.data), std::end(targetFromPattern.data),
                   [](double value) { return std::isfinite(value); })) {
    return std::nullopt;
  }

  return PatternPlacement{rect.toOrigin(), patternContentFromPatternTile, targetFromPattern};
}

/// Build a cached path view, allowing deferred borrowing only while its geometry stays stable.
/// Scoped external-use styles can recompute the same child between draws.
PathShape toPathShape(EntityHandle sourceEntity,
                      const components::ComputedPathComponent& path UTILS_LIFETIME_BOUND,
                      const components::ComputedStyleComponent& style) {
  PathShape shape;
  shape.path = &path.spline;
  shape.fillRule = style.properties()->fillRule.get().value();
  shape.sourceEntity = sourceEntity;
  shape.allowDeferredGeometry =
      !sourceEntity.registry()->ctx().contains<components::ExternalUseStyleContext>();
  return shape;
}

StrokeParams toStrokeParams(Registry& registry,
                            const components::RenderingInstanceComponent& instance,
                            const components::ComputedStyleComponent& style,
                            NonScalingStrokeMode strokeMode) {
  StrokeParams stroke;
  const auto& properties = *style.properties();

  const EntityHandle dataHandle = instance.dataHandle(registry);
  const EntityHandle styleHandle = instance.styleHandle(registry);
  const EntityHandle geometryHandle = components::ShapeSystem::geometryHandle(styleHandle);

  components::ShapeStrokeLengths lengths = components::ResolveShapeStrokeLengths(
      dataHandle, styleHandle, properties,
      geometryHandle.try_get<components::ComputedPathComponent>(), strokeMode,
      instance.worldFromEntityTransform);
  stroke.strokeWidth = lengths.width;
  stroke.lineCap = properties.strokeLinecap.get().value();
  stroke.lineJoin = properties.strokeLinejoin.get().value();
  stroke.miterLimit = properties.strokeMiterlimit.get().value();
  stroke.dashArray = std::move(lengths.dashArray);
  stroke.dashOffset = lengths.dashOffset;
  return stroke;
}

/// Builds the paint remap that carries a `non-scaling-stroke` paint server from the element's
/// local space into host (root canvas) space.
///
/// The stroke centerline is transformed into host space and stroked there, but paint servers stay
/// authored in local space. The remap's `entityFromContextTransform` composes the forward
/// local-to-host transform onto the paint's resolved transform, and `contextBounds` preserves the
/// authored local bounding box so `objectBoundingBox` paint units still resolve against the
/// element's own box rather than the host-space geometry bounds.
components::PaintContextRemap ComposeStrokeHostRemap(
    const std::optional<components::PaintContextRemap>& existing, const Transform2d& hostFromLocal,
    const Box2d& localBounds) {
  components::PaintContextRemap remap;
  if (existing) {
    // An unresolved remap carries a placeholder transform that only the marker placement loop can
    // fill in, and a shape's own stroke pass never runs from inside that loop. Every draw site that
    // reaches a path stroke calls `applyDrawTimeContextRemaps` on the paint first, so the
    // invariant holds for authored content as well as for internally built paint.
    UTILS_RELEASE_ASSERT_MSG(!existing->resolveAtDrawTime,
                             "host-space stroke needs a resolved paint context transform");
    remap = *existing;
    remap.entityFromContextTransform = remap.entityFromContextTransform * hostFromLocal;
  } else {
    remap.contextBounds = localBounds;
    remap.entityFromContextTransform = hostFromLocal;
  }
  return remap;
}

/// Returns whether a pattern paints \p instance's stroke. A pattern's tile placement is built in
/// path-local space and is not part of the stroke pass, so such a stroke cannot be handed
/// host-space geometry.
bool StrokeIsPatternPainted(const components::RenderingInstanceComponent& instance) {
  const auto* strokeRef = std::get_if<components::PaintResolvedReference>(&instance.resolvedStroke);
  return strokeRef != nullptr &&
         strokeRef->reference.handle.try_get<components::ComputedPatternComponent>() != nullptr;
}

/// Resolves how a shape's stroke is realized under its CTM. @see NonScalingStrokeMode.
NonScalingStrokeMode ShapeNonScalingStrokeMode(
    const components::RenderingInstanceComponent& instance,
    const components::ComputedStyleComponent& style) {
  return ResolveNonScalingStrokeMode(style.properties()->vectorEffect.getOr(VectorEffect::None),
                                     instance.worldFromEntityTransform,
                                     StrokeIsPatternPainted(instance));
}

/// Returns whether a shape's stroke must be drawn by transforming its centerline into host (root
/// canvas) space before stroking.
bool UseHostSpaceStroke(const components::RenderingInstanceComponent& instance,
                        const components::ComputedStyleComponent& style, const PaintParams& paint) {
  return ShapeNonScalingStrokeMode(instance, style) == NonScalingStrokeMode::HostSpace &&
         paint.drawStrokeComponent && !std::holds_alternative<PaintServer::None>(paint.stroke) &&
         paint.strokeParams.strokeWidth > 0.0;
}

/**
 * Returns the computed `color` property as RGBA, the value that `currentColor` paints with.
 *
 * The computed value may still hold a non-RGBA form such as `hsl()`, so it is converted here once
 * and renderers only ever see RGBA. `currentcolor` on `color` itself computes to the inherited
 * value during cascade; it falls back to the initial value, black, if it ever reaches this point.
 *
 * @param properties Computed properties of the element being painted.
 */
css::RGBA ResolvedCurrentColor(const PropertyRegistry& properties) {
  return properties.color.get().value().resolve(css::RGBA::RGB(0, 0, 0), /*opacity=*/1.0f);
}

/// The canvas background painted into the root element group: its color and its rectangle in
/// canvas coordinates.
struct RootCanvasBackground {
  css::RGBA color;
  Box2d canvasRect;
};

/// CSS Backgrounds 3 section 2.11.1 propagates the root background to the canvas. Compositing 1
/// section 8.3 paints it into the root element group, so it is drawn as the root's first paint,
/// inside the root's opacity, mask, clip-path and filter layers (except a default-region filter
/// reference; see RootBackgroundIsBelowFilter), in canvas coordinates rather than the root's
/// viewBox user space. A range beginning at a descendant (a layer, mask or thumbnail)
/// retains its transparent backdrop and has no value here.
std::optional<RootCanvasBackground> ResolveRootCanvasBackground(Registry& registry,
                                                                Entity first = entt::null) {
  const Entity root = registry.ctx().get<components::SVGDocumentContext>().rootEntity;
  if (first != entt::null && first != root) {
    return std::nullopt;
  }
  const auto* style = registry.try_get<components::ComputedStyleComponent>(root);
  if (!style || !style->properties()) {
    return std::nullopt;
  }
  const auto& properties = *style->properties();
  // A root with `display: none` has no rendering instance and never reaches here; the check is
  // kept so the function stays correct on its own.
  if (!properties.backgroundColor.isSpecified() || properties.display.get() == Display::None) {
    return std::nullopt;
  }
  const auto color =
      properties.backgroundColor.get().value().resolve(ResolvedCurrentColor(properties), 1.0f);
  if (color.a == 0) {
    return std::nullopt;
  }
  const Vector2i size = components::LayoutSystem().calculateCanvasScaledDocumentSize(
      registry, components::LayoutSystem::InvalidSizeBehavior::ReturnDefault,
      /*allowMutation=*/false);
  if (size.x <= 0 || size.y <= 0) {
    return std::nullopt;
  }
  return RootCanvasBackground{color, Box2d::FromXYWH(0, 0, size.x, size.y)};
}

/// Whether the canvas background is painted below the root's filter rather than inside it. That
/// holds only for a single `filter: url()` reference whose filter region keeps the default
/// objectBoundingBox units and extent. Compositing 1 section 8.3 puts the background inside the
/// root group, but such a region is a fraction of the root's object bounding box, and CSS Masking's
/// mapping for an element with a layout box could instead read that box as the viewport. With the
/// spec ambiguous there, Donner follows Chromium, which (like Firefox and WebKit, as measured)
/// leaves the background unfiltered. The background stays inside the root's opacity, clip-path and
/// mask either way, as the spec describes; no measured browser applies root opacity to it. The
/// region counts as default when its computed values equal the defaults, so `x="-10%"` qualifies
/// while the equivalent `x="-0.1"` keeps the spec model.
bool RootBackgroundIsBelowFilter(Registry& registry,
                                 const components::RenderingInstanceComponent& instance) {
  const auto* reference = instance.resolvedFilter.has_value()
                              ? std::get_if<ResolvedReference>(&*instance.resolvedFilter)
                              : nullptr;
  const auto* filter =
      reference ? registry.try_get<components::ComputedFilterComponent>(*reference) : nullptr;
  if (!filter) {
    return false;
  }
  const components::ComputedFilterComponent defaults;
  return filter->filterUnits == FilterUnits::ObjectBoundingBox && filter->x == defaults.x &&
         filter->y == defaults.y && filter->width == defaults.width &&
         filter->height == defaults.height;
}

/// Sets a flag for the guard's lifetime and then restores its previous value, so nested scopes and
/// early returns leave it as they found it.
class ScopedFlag {
public:
  explicit ScopedFlag(bool& flag, bool value = true)
      : flag_(flag), saved_(std::exchange(flag, value)) {}
  ~ScopedFlag() { flag_ = saved_; }
  ScopedFlag(const ScopedFlag&) = delete;
  ScopedFlag& operator=(const ScopedFlag&) = delete;

private:
  bool& flag_;
  bool saved_;
};

/// Paints the canvas background when @p first is the root. Returns the root entity when it painted,
/// else null.
Entity PaintRootBackground(RendererInterface& renderer, Registry& registry,
                           const Transform2d& surfaceFromCanvas, Entity first = entt::null) {
  const std::optional<RootCanvasBackground> background =
      ResolveRootCanvasBackground(registry, first);
  if (!background.has_value()) {
    return entt::null;
  }
  PaintParams paint;
  paint.fill = PaintServer::Solid(css::Color(background->color));
  paint.viewBox = background->canvasRect;
  renderer.setTransform(surfaceFromCanvas);
  renderer.setPaint(paint);
  renderer.drawRect(paint.viewBox, {});
  return registry.ctx().get<components::SVGDocumentContext>().rootEntity;
}

/// Extends the scanned bounds of a range by the canvas background that the root paints when the
/// range begins at the root. The root's effects can only shrink that area, so the union stays a
/// superset. Unknown bounds stay unknown.
std::optional<Box2d> WithRootBackgroundBounds(Registry& registry, Entity firstEntity,
                                              const Transform2d& surfaceFromCanvas,
                                              const std::optional<Box2d>& scanned, bool unknown) {
  if (unknown) {
    return scanned;
  }
  const std::optional<RootCanvasBackground> background =
      ResolveRootCanvasBackground(registry, firstEntity);
  if (!background.has_value()) {
    return scanned;
  }
  Box2d bounds = surfaceFromCanvas.transformBox(background->canvasRect);
  if (scanned.has_value()) {
    bounds.addBox(*scanned);
  }
  return bounds;
}

PaintParams toPaintParams(Registry& registry,
                          const components::RenderingInstanceComponent& instance,
                          const components::ComputedStyleComponent& style) {
  PaintParams paint;
  const auto& properties = *style.properties();

  paint.opacity = properties.opacity.get().value();
  paint.fill = instance.resolvedFill;
  paint.fillOpacity = properties.fillOpacity.get().value();
  paint.stroke = instance.resolvedStroke;
  paint.spanContextFill = instance.spanContextFill;
  paint.spanContextStroke = instance.spanContextStroke;
  paint.strokeOpacity = properties.strokeOpacity.get().value();
  paint.currentColor = ResolvedCurrentColor(properties);
  paint.viewBox = components::LayoutSystem().getViewBox(instance.dataHandle(registry));

  paint.strokeParams =
      toStrokeParams(registry, instance, style, ShapeNonScalingStrokeMode(instance, style));

  return paint;
}

/// Charge the flattened records of \p clipPaths and the geometry they name to \p budget, stopping
/// at the first charge that does not fit.
[[nodiscard]] bool ReserveClipGeometry(const components::ComputedClipPathsComponent& clipPaths,
                                       RendererTextMaterializationBudget& budget,
                                       RendererDriver::SecurityStats* securityStats) {
  const std::size_t shapeCount = clipPaths.flattenedCount();
  if (shapeCount > std::numeric_limits<std::size_t>::max() / sizeof(ClipPathShape) ||
      !budget.reserve({.bytes = shapeCount * sizeof(ClipPathShape), .decodeWork = shapeCount})) {
    return false;
  }
  return clipPaths.forEachClipPath(
      [&](const components::ComputedClipPathsComponent::ClipPath& path) -> bool {
        if (securityStats) {
          ++securityStats->clipGeometryPathsPreflighted;
        }
        const std::size_t commands = path.path->commands().size();
        const std::size_t points = path.path->points().size();
        const std::optional<std::size_t> retainedBytes = path.path->retainedBytes();
        return retainedBytes.has_value() &&
               commands <= std::numeric_limits<std::size_t>::max() - points &&
               budget.reserve({.uniqueOutlines = 1,
                               .commands = commands,
                               .points = points,
                               .bytes = *retainedBytes,
                               .decodeWork = commands + points});
      });
}

ResolvedClip toResolvedClip(const components::RenderingInstanceComponent& instance,
                            const components::ComputedStyleComponent& style, Registry& registry,
                            RendererTextMaterializationBudget& copyBudget,
                            RendererDriver::SecurityStats* securityStats) {
  ResolvedClip clip;
  clip.clipRect = instance.clipRect;
  // Note: mask is handled separately by the caller, not through ResolvedClip.

  if (const auto* clipPaths =
          instance.styleHandle(registry).try_get<components::ComputedClipPathsComponent>()) {
    // Compute objectBoundingBox and clipPath-self transform if needed.
    if (instance.clipPath && instance.clipPath->valid()) {
      const Transform2d userFromClipPath =
          components::LayoutSystem()
              .getAbsoluteTransformComponent(instance.clipPath->reference.handle)
              .worldFromEntity;
      if (instance.clipPath->units == ClipPathUnits::ObjectBoundingBox) {
        if (auto maybeBounds =
                RenderingObjectBoundingBox(registry, instance.styleHandle(registry))) {
          const Box2d bounds = maybeBounds.value();
          clip.clipPathUnitsTransform = Transform2d::Scale(bounds.size()) *
                                        Transform2d::Translate(bounds.topLeft) * userFromClipPath;
        } else {
          clip.clipPathUnitsTransform = userFromClipPath;
        }
      } else {
        clip.clipPathUnitsTransform = userFromClipPath;
      }
    }

    RendererTextMaterializationBudget candidateBudget = copyBudget;
    if (!ReserveClipGeometry(*clipPaths, candidateBudget, securityStats)) {
      copyBudget.reject();
      if (securityStats) {
        securityStats->clipGeometryCopyRejected = true;
      }
      clip.clipPaths.emplace_back();
      return clip;
    }

    copyBudget = std::move(candidateBudget);
    clip.sourceEntity = instance.styleHandle(registry);
    clip.clipPaths.reserve(clipPaths->flattenedCount());
    clipPaths->forEachClipPath([&](const components::ComputedClipPathsComponent::ClipPath& path) {
      ClipPathShape shape;
      shape.path = *path.path;
      // Per CSS Masking 1 section 6.2, `clip-rule` applies only to graphics elements inside
      // `<clipPath>` (and CSS basic shapes carry their own rule); the referencing element's
      // `clip-rule` never overrides the clip path's winding rule.
      shape.fillRule = path.clipRule == ClipRule::EvenOdd ? FillRule::EvenOdd : FillRule::NonZero;
      shape.parentFromEntity = path.parentFromEntity;
      shape.layer = path.layer;
      shape.groupPathCount = path.groupPathCount;
      clip.clipPaths.push_back(std::move(shape));
    });
  }

  // If clip-path is set but has no computed paths (e.g., empty <clipPath> element),
  // add an empty path to force a clip that hides everything.
  if (instance.hasClipPath() && clip.clipPaths.empty()) {
    clip.clipPaths.emplace_back();
  }

  return clip;
}

/// Convert a Lengthd to pixel value, resolving relative units (em, ex, rem, etc.) via font
/// metrics.
double lengthToPixels(const Lengthd& length, const Box2d& viewBox, const FontMetrics& fontMetrics) {
  return length.toPixels(viewBox, fontMetrics);
}

/// Collect every entity that belongs to an `OffscreenFeImage` shadow branch.
///
/// `createFeImageShadowTree` instantiates the referenced fragment's subtree as an
/// offscreen shadow tree and emplaces a `RenderingInstanceComponent` per shadow
/// entity into the global pool (so the feImage pre-pass can rasterize it). Those
/// instances are offscreen-only - they are consumed by the feImage pre-render and
/// must never be drawn by the main pass. They are NOT torn down between renders
/// (the render-tree fast path skips a rebuild when nothing is dirty), so on any
/// re-draw they linger in the `RenderingInstanceComponent` storage. Unlike
/// mask/marker/paint offscreen subtrees, no main-pool host instance owns them via
/// `subtreeInfo`, so the main traversal would otherwise pick them up as top-level
/// content. We filter them out of the main-entity snapshot by entity identity. The same holds
/// for the paint, mask and marker content instantiated while building a fragment, which
/// `RenderingInstanceComponent::feImageFragment` marks.
std::vector<Entity> collectOffscreenFeImageShadowEntities(Registry& registry) {
  std::vector<Entity> result;
  for (auto view = std::as_const(registry).view<const components::RenderingInstanceComponent>();
       const Entity entity : view) {
    if (view.get<const components::RenderingInstanceComponent>(entity).feImageFragment) {
      result.push_back(entity);
    }
  }
  for (auto view = std::as_const(registry).view<const components::ComputedShadowTreeComponent>();
       auto hostEntity : view) {
    const auto& shadow = view.get<const components::ComputedShadowTreeComponent>(hostEntity);
    for (const auto& branch : shadow.branches) {
      if (branch.branchType != components::ShadowBranchType::OffscreenFeImage) {
        continue;
      }
      for (const Entity shadowEntity : branch.shadowEntities) {
        result.push_back(shadowEntity);
      }
    }
  }
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

/// Draw order of the last instance among the mask, marker and pattern content drawn for
/// @p instance, or the instance's own draw order when it draws none. Content shared from an
/// earlier element lies before the instance and does not extend the result.
int DrawnContentLastDrawOrder(Registry& registry,
                              const components::RenderingInstanceComponent& instance) {
  int last = instance.drawOrder;
  instance.forEachDrawnContent([&](const components::SubtreeInfo& content) {
    if (const auto* contentLast =
            registry.try_get<components::RenderingInstanceComponent>(content.lastRenderedEntity)) {
      last = std::max(last, contentLast->drawOrder);
    }
  });
  return last;
}

/// Draw order of @p entity's rendering instance, or the largest draw order when it has none.
int DrawOrderOrLast(Registry& registry, Entity entity) {
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
  return instance != nullptr ? instance->drawOrder : std::numeric_limits<int>::max();
}

/// Whether a range draw that ends at draw order @p lastDrawOrder still has instances to draw. The
/// range's last entity is not always visited by the caller's loop: when it is content drawn for
/// an earlier instance, that instance consumes it, so the draw order ends the range too.
bool RangeDrawContinues(const RenderingInstanceView& view, bool reachedLast, int lastDrawOrder) {
  return !view.done() && !reachedLast && view.get().drawOrder <= lastDrawOrder;
}

/// Advances @p view to @p entity, or to its end when @p entity is not in it.
void SeekToEntity(RenderingInstanceView& view, Entity entity) {
  while (!view.done() && view.currentEntity() != entity) {
    view.advance();
  }
}

/// Finds shared mask, marker and pattern content that was instantiated before a range of instances,
/// visiting each content once.
class EarlierDrawnContent {
public:
  /// Finds content before @p firstDrawOrder.
  EarlierDrawnContent(Registry& registry, int firstDrawOrder)
      : registry_(registry), firstDrawOrder_(firstDrawOrder) {}

  /// Queue the earlier content that @p entity draws, unless it was queued before.
  void queueContentOf(Entity entity) {
    const auto& instance = registry_.get<components::RenderingInstanceComponent>(entity);
    instance.forEachDrawnContent([this](const components::SubtreeInfo& content) {
      const auto* first =
          registry_.try_get<components::RenderingInstanceComponent>(content.firstRenderedEntity);
      const auto* last =
          registry_.try_get<components::RenderingInstanceComponent>(content.lastRenderedEntity);
      if (first != nullptr && last != nullptr && first->drawOrder < firstDrawOrder_ &&
          queued_.insert(content.firstRenderedEntity).second) {
        pending_.emplace_back(first->drawOrder, last->drawOrder);
      }
    });
  }

  /// The queued content and the content that it draws in turn, in draw order and without
  /// @p excluded, which is sorted.
  std::vector<Entity> collect(std::span<const Entity> excluded) {
    if (pending_.empty()) {
      return {};
    }
    const auto drawOrder = [this](Entity entity) {
      return registry_.get<components::RenderingInstanceComponent>(entity).drawOrder;
    };
    const std::vector<Entity> before = instancesBefore(excluded);
    std::vector<bool> drawn(before.size());
    while (!pending_.empty()) {
      const auto [first, last] = pending_.back();
      pending_.pop_back();
      const auto begin = std::ranges::lower_bound(before, first, {}, drawOrder);
      const auto end = std::ranges::upper_bound(before, last, {}, drawOrder);
      for (auto it = begin; it < end; ++it) {
        const auto index = static_cast<std::size_t>(it - before.begin());
        if (!drawn[index]) {
          drawn[index] = true;
          queueContentOf(*it);
        }
      }
    }

    std::vector<Entity> result;
    for (std::size_t i = 0; i < before.size(); ++i) {
      if (drawn[i]) {
        result.push_back(before[i]);
      }
    }
    return result;
  }

private:
  std::vector<Entity> instancesBefore(std::span<const Entity> excluded) const {
    std::vector<Entity> result;
    for (RenderingInstanceView view(registry_);
         !view.done() && view.get().drawOrder < firstDrawOrder_; view.advance()) {
      if (!std::binary_search(excluded.begin(), excluded.end(), view.currentEntity())) {
        result.push_back(view.currentEntity());
      }
    }
    return result;
  }

  Registry& registry_;
  int firstDrawOrder_;
  std::vector<std::pair<int, int>> pending_;  ///< Draw order ranges that are still to be visited.
  std::unordered_set<Entity> queued_;         ///< First entities of the content queued so far.
};

/// Snapshot render instances in draw order, leaving out those in @p excluded, which is sorted.
/// Filter preparation can reorder rendering instance storage, so traversals iterate this snapshot
/// rather than a live view.
///
/// With @p range, the snapshot goes from `range->first` (empty when it is not found) through
/// `range->second` inclusive, or at the last instance when that is never reached. It then keeps
/// the mask, marker and pattern content drawn for the instances in the range: that content is
/// instantiated after the instance that draws it, so it can follow `range->second`, and a range
/// draw reaches it only through the instance. Content that an instance before the range shares with
/// it comes first, before `range->first`. Without @p range, the snapshot holds every instance.
std::vector<Entity> CollectRenderingSlice(Registry& registry,
                                          std::optional<std::pair<Entity, Entity>> range,
                                          std::span<const Entity> excluded) {
  std::vector<Entity> entities;
  RenderingInstanceView view(registry);
  if (range) {
    SeekToEntity(view, range->first);
  }
  bool reachedLast = false;
  // Draw order through which the range's instances draw content. Set by the first instance, so it
  // has a value once `range->second` is reached.
  int contentLastDrawOrder = std::numeric_limits<int>::min();
  while (!view.done()) {
    const Entity entity = view.currentEntity();
    const components::RenderingInstanceComponent& instance = view.get();
    if (reachedLast && instance.drawOrder > contentLastDrawOrder) {
      break;
    }
    if (range) {
      reachedLast = reachedLast || entity == range->second;
      contentLastDrawOrder =
          std::max(contentLastDrawOrder, DrawnContentLastDrawOrder(registry, instance));
    }
    if (!std::binary_search(excluded.begin(), excluded.end(), entity)) {
      entities.push_back(entity);
    }
    view.advance();
  }
  if (range && !entities.empty()) {
    const int firstDrawOrder =
        registry.get<components::RenderingInstanceComponent>(entities.front()).drawOrder;
    EarlierDrawnContent content(registry, firstDrawOrder);
    std::ranges::for_each(entities, [&](Entity entity) { content.queueContentOf(entity); });
    const std::vector<Entity> earlier = content.collect(excluded);
    entities.insert(entities.begin(), earlier.begin(), earlier.end());
  }
  return entities;
}

/// \ref CollectRenderingSlice of the main pass, which leaves out offscreen feImage shadow instances
/// (see \ref collectOffscreenFeImageShadowEntities).
std::vector<Entity> CollectMainEntities(
    Registry& registry, std::optional<std::pair<Entity, Entity>> range = std::nullopt) {
  return CollectRenderingSlice(registry, range, collectOffscreenFeImageShadowEntities(registry));
}

/// Draw order of the last rendered instance in @p instance's subtree, itself when it has none.
int SubtreeLastDrawOrder(Registry& registry,
                         const components::RenderingInstanceComponent& instance) {
  const auto* last =
      registry.try_get<components::RenderingInstanceComponent>(instance.subtreeLastEntity);
  return last != nullptr ? std::max(last->drawOrder, instance.drawOrder) : instance.drawOrder;
}

/// Calls @p visit with the mask, marker and pattern content drawn for @p instance. That content is
/// instantiated once, under the first element that draws it, and shared by every later element
/// that draws the same marker, mask or pattern.
template <typename Visit>
void ForEachDrawnContent(const components::RenderingInstanceComponent& instance, Visit&& visit) {
  instance.forEachDrawnContent(std::forward<Visit>(visit));
}

/// Draw order through which @p instance's output depends on rendered instances: its subtree and
/// the mask, marker and pattern content drawn for it. That content can come after the subtree.
int ContentLastDrawOrder(Registry& registry,
                         const components::RenderingInstanceComponent& instance) {
  int last = SubtreeLastDrawOrder(registry, instance);
  const auto extend = [&](const components::SubtreeInfo& content) {
    if (const auto* contentLast =
            registry.try_get<components::RenderingInstanceComponent>(content.lastRenderedEntity)) {
      last = std::max(last, contentLast->drawOrder);
    }
  };
  if (instance.subtreeInfo.has_value()) {
    extend(*instance.subtreeInfo);
  }
  ForEachDrawnContent(instance, extend);
  return last;
}

/// Closed draw-order ranges, for finding the shared content that a visible element draws.
class DrawOrderRanges {
public:
  /// Add the range of rendered instances in @p content, if both its ends are rendered.
  void add(Registry& registry, const components::SubtreeInfo& content) {
    const auto* first =
        registry.try_get<components::RenderingInstanceComponent>(content.firstRenderedEntity);
    const auto* last =
        registry.try_get<components::RenderingInstanceComponent>(content.lastRenderedEntity);
    if (first != nullptr && last != nullptr) {
      ranges_.emplace_back(first->drawOrder, std::max(first->drawOrder, last->drawOrder));
    }
  }

  /// Sort and merge the ranges; required before \ref contains and comparison.
  void normalize() {
    std::sort(ranges_.begin(), ranges_.end());
    std::vector<std::pair<int, int>> merged;
    for (const auto& range : ranges_) {
      if (!merged.empty() && range.first <= merged.back().second) {
        merged.back().second = std::max(merged.back().second, range.second);
      } else {
        merged.push_back(range);
      }
    }
    ranges_ = std::move(merged);
  }

  /// Whether @p drawOrder lies in a range. The ranges must be normalized.
  [[nodiscard]] bool contains(int drawOrder) const {
    const auto it = std::upper_bound(
        ranges_.begin(), ranges_.end(), drawOrder,
        [](int order, const std::pair<int, int>& range) { return order < range.first; });
    return it != ranges_.begin() && drawOrder <= std::prev(it)->second;
  }

  bool operator==(const DrawOrderRanges&) const = default;

private:
  std::vector<std::pair<int, int>> ranges_;
};

/// Whether @p instance paints nothing itself and contributes nothing through its subtree or its
/// content: a zero `opacity` hides it and everything drawn for it, and a hidden leaf draws neither
/// its geometry nor the markers, mask or pattern content drawn for it.
///
/// A hidden leaf's filter therefore never runs, even a filter that would paint with no source
/// (`feFlood`), as browsers do. A visible descendant of a hidden group is not a leaf of that group
/// and keeps its filter. `visibility` hides graphics, not a container's own filter output, so an
/// empty hidden container such as `<g>` with a filter keeps it; without a filter it draws nothing,
/// and neither does the mask content drawn for it.
bool IsInvisibleInstance(Registry& registry,
                         const components::RenderingInstanceComponent& instance) {
  const bool filteredContainer =
      instance.resolvedFilter.has_value() && IsNonDrawingContainer(instance.dataHandle(registry));
  if (!instance.visible && SubtreeLastDrawOrder(registry, instance) == instance.drawOrder &&
      !filteredContainer) {
    return true;
  }
  const EntityHandle styleHandle = instance.styleHandle(registry);
  const auto& style = styleHandle.get<components::ComputedStyleComponent>();
  return style.properties() && style.properties()->opacity.get().value() <= 0.0;
}

/// Filtered instances that reach the frame in one pass over @p entities, and the shared content
/// those reaching instances draw.
struct VisibilityPass {
  std::vector<Entity> filtered;  ///< Filtered instances that reach the frame, in draw order.
  DrawOrderRanges reached;       ///< Shared content drawn by instances that reach the frame.
};

/// Whether @p instance, at a draw order inside a hidden element's range, still reaches the frame:
/// only when a visible element also draws it as shared content and it is not invisible itself.
bool ReachesFrameFromHiddenRange(Registry& registry,
                                 const components::RenderingInstanceComponent& instance,
                                 const DrawOrderRanges& shownContent) {
  return shownContent.contains(instance.drawOrder) && !IsInvisibleInstance(registry, instance);
}

/// One pass of \ref VisibleFilteredEntities, keeping content in @p shownContent even when it was
/// instantiated under a hidden element.
VisibilityPass ScanVisibleInstances(Registry& registry, std::span<const Entity> entities,
                                    const DrawOrderRanges& shownContent) {
  VisibilityPass pass;
  std::optional<int> hiddenThroughDrawOrder;
  for (const Entity entity : entities) {
    const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
    if (instance == nullptr) {
      continue;
    }
    if (hiddenThroughDrawOrder && instance->drawOrder <= *hiddenThroughDrawOrder) {
      // Content drawn for hidden content is hidden too, and can end after the hidden subtree,
      // unless a visible element also draws it.
      hiddenThroughDrawOrder =
          std::max(*hiddenThroughDrawOrder, ContentLastDrawOrder(registry, *instance));
      if (!ReachesFrameFromHiddenRange(registry, *instance, shownContent)) {
        continue;
      }
    } else {
      hiddenThroughDrawOrder.reset();
      if (IsInvisibleInstance(registry, *instance)) {
        hiddenThroughDrawOrder = ContentLastDrawOrder(registry, *instance);
        continue;
      }
    }
    ForEachDrawnContent(*instance, [&](const components::SubtreeInfo& content) {
      pass.reached.add(registry, content);
    });
    if (instance->resolvedFilter.has_value()) {
      pass.filtered.push_back(entity);
    }
  }
  pass.reached.normalize();
  return pass;
}

/// The filtered instances among @p entities, in draw order, whose output can reach the frame.
///
/// Rendered but invisible content (anything drawn for a zero-opacity element, or for a hidden
/// leaf) is left out, so its filters neither run nor spend the frame's filter budget; an
/// unprepared filter hides its element, which was invisible anyway. A `<use>` copy is a separate
/// instance under its referencing element and stays in. Marker, mask and pattern content is shared
/// by every element that draws it, so content that a visible element draws stays in even when it
/// was instantiated under a hidden one; within it, only instances that are themselves invisible
/// are left out.
std::vector<Entity> VisibleFilteredEntities(Registry& registry, std::span<const Entity> entities) {
  const bool anyFilter = std::any_of(entities.begin(), entities.end(), [&](Entity entity) {
    const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
    return instance != nullptr && instance->resolvedFilter.has_value();
  });
  if (!anyFilter) {
    return {};
  }
  // Shared content that a visible element draws can make more content visible, including content
  // it draws in turn, so repeat until the shared content drawn by visible elements stops growing.
  // The hidden ranges are the same on every pass and the shown set only grows, so this ends.
  DrawOrderRanges shownContent;
  while (true) {
    VisibilityPass pass = ScanVisibleInstances(registry, entities, shownContent);
    if (pass.reached == shownContent) {
      return std::move(pass.filtered);
    }
    shownContent = std::move(pass.reached);
  }
}

void SamplePreparedImageDimension(components::FilterNode& node, std::size_t index,
                                  std::optional<Lengthd>& dimension,
                                  const components::AnimationValueContext& context,
                                  double defaultSize, components::AnimationResourceBudget& budget) {
  const auto recipe = std::exchange(node.animatedRegion[index], nullptr);
  if (!recipe || !budget.reserveContextualWork(recipe->evaluationWork)) {
    return;
  }
  if (const auto sampled = components::SampleContextualLengthRecipe(
          *recipe, dimension.value_or(Lengthd(defaultSize, Lengthd::Unit::Px)), context)) {
    dimension = *sampled;
  }
}

void SamplePreparedImageDimensions(const components::FilterGraph& graph,
                                   components::FilterNode& node, Registry& registry) {
  const Box2d region = graph.filterRegion.value_or(Box2d::FromXYWH(0, 0, 1, 1));
  const bool objectBounds = graph.primitiveUnits == PrimitiveUnits::ObjectBoundingBox &&
                            graph.elementBoundingBox.has_value();
  components::AnimationValueContext context;
  context.viewBox =
      objectBounds ? *graph.elementBoundingBox : graph.primitiveViewport.value_or(region);
  context.mappedLengths = true;
  auto& budget = registry.ctx().emplace<components::AnimationResourceBudget>();
  context.extent = Lengthd::Extent::X;
  context.unitlessScale = objectBounds ? context.viewBox.width() : 1;
  SamplePreparedImageDimension(node, 2, node.width, context, region.width(), budget);
  context.extent = Lengthd::Extent::Y;
  context.unitlessScale = objectBounds ? context.viewBox.height() : 1;
  SamplePreparedImageDimension(node, 3, node.height, context, region.height(), budget);
}

/// Resolve one feImage primitive subregion length in user space; an absent length uses the
/// default subregion's extent.
double resolveFeImageSubregionLength(const std::optional<Lengthd>& length, Lengthd::Extent extent,
                                     const Box2d& defaultSubregion, const Box2d& referenceBox,
                                     bool isObjectBoundingBox, const FontMetrics& fontMetrics) {
  const bool isX = extent == Lengthd::Extent::X;
  if (!length.has_value()) {
    return isX ? defaultSubregion.width() : defaultSubregion.height();
  }

  const double refSize = isX ? referenceBox.width() : referenceBox.height();
  if (isObjectBoundingBox && length->unit == Lengthd::Unit::None) {
    return length->value * refSize;
  }
  if (length->unit == Lengthd::Unit::Percent) {
    return refSize * length->value / 100.0;
  }
  return length->toPixels(referenceBox, fontMetrics, extent);
}

/// Resolve an feImage primitive subregion's size in user space.
std::optional<Vector2d> resolveFeImageSubregionSize(const components::FilterGraph& filterGraph,
                                                    const components::FilterNode& node) {
  const Box2d defaultSubregion =
      filterGraph.filterRegion.value_or(Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0));
  const bool isOBB = filterGraph.primitiveUnits == PrimitiveUnits::ObjectBoundingBox &&
                     filterGraph.elementBoundingBox.has_value();
  const Box2d referenceBox = isOBB ? *filterGraph.elementBoundingBox
                                   : filterGraph.primitiveViewport.value_or(defaultSubregion);

  const double widthUser = resolveFeImageSubregionLength(
      node.width, Lengthd::Extent::X, defaultSubregion, referenceBox, isOBB, node.fontMetrics);
  const double heightUser = resolveFeImageSubregionLength(
      node.height, Lengthd::Extent::Y, defaultSubregion, referenceBox, isOBB, node.fontMetrics);
  if (!std::isfinite(widthUser) || !std::isfinite(heightUser) || widthUser <= 0.0 ||
      heightUser <= 0.0) {
    return std::nullopt;
  }
  return Vector2d(widthUser, heightUser);
}

/// Computes a uniform scale factor (<= 1.0) so \p desiredSize fits within
/// \ref components::kMaximumFilterSurfaceDimension and \p maxPixels.
double ComputeFilterImageBudgetScale(Vector2d desiredSize, std::uint64_t maxPixels) {
  const double maxDim = static_cast<double>(components::kMaximumFilterSurfaceDimension);
  double scale = std::min({1.0, maxDim / desiredSize.x, maxDim / desiredSize.y});
  const double scaledPixels = (desiredSize.x * scale) * (desiredSize.y * scale);
  const double maxPixelsDouble = static_cast<double>(maxPixels);
  if (scaledPixels > maxPixelsDouble) {
    scale *= std::sqrt(maxPixelsDouble / scaledPixels);
  }
  return scale;
}

/// Trims \p size down so `size.x * size.y <= maxPixels` after rounding or extreme aspect-ratio
/// clamping, preserving positive dimensions.
Vector2i ClampFilterImageExtentToPixels(Vector2i size, std::uint64_t maxPixels) {
  while (static_cast<std::uint64_t>(size.x) * static_cast<std::uint64_t>(size.y) > maxPixels) {
    if (size.x >= size.y && size.x > 1) {
      size.x = std::max(1, static_cast<int>(std::min<std::uint64_t>(
                               static_cast<std::uint64_t>(size.x - 1),
                               maxPixels / static_cast<std::uint64_t>(size.y))));
    } else {
      size.y = std::max(1, static_cast<int>(std::min<std::uint64_t>(
                               static_cast<std::uint64_t>(size.y - 1),
                               maxPixels / static_cast<std::uint64_t>(size.x))));
    }
  }
  return size;
}

/// Returns whether \p size has finite, strictly positive width and height.
bool IsPositiveFiniteSize(Vector2d size) {
  return std::isfinite(size.x) && std::isfinite(size.y) && size.x > 0.0 && size.y > 0.0;
}

/// Scales positive pixel dimensions \p desiredSize down uniformly to the largest integer extent
/// whose RGBA8 footprint fits within \p maxBytes and the filter surface limits. Returns
/// `std::nullopt` when \p desiredSize is non-positive/non-finite or \p maxBytes cannot hold a 1x1
/// pixel.
std::optional<Vector2i> FitFilterImageSizeToBudget(Vector2d desiredSize, std::uint64_t maxBytes) {
  const std::uint64_t maxPixels =
      std::min<std::uint64_t>(maxBytes / 4u, components::kMaximumFilterSurfacePixels);
  if (!IsPositiveFiniteSize(desiredSize) || maxPixels == 0) {
    return std::nullopt;
  }

  const double scale = ComputeFilterImageBudgetScale(desiredSize, maxPixels);
  const int rawWidth = scale >= 1.0 ? static_cast<int>(std::ceil(desiredSize.x))
                                    : static_cast<int>(std::floor(desiredSize.x * scale));
  const int rawHeight = scale >= 1.0 ? static_cast<int>(std::ceil(desiredSize.y))
                                     : static_cast<int>(std::floor(desiredSize.y * scale));
  const Vector2i clamped(std::clamp(rawWidth, 1, components::kMaximumFilterSurfaceDimension),
                         std::clamp(rawHeight, 1, components::kMaximumFilterSurfaceDimension));
  return ClampFilterImageExtentToPixels(clamped, maxPixels);
}

/// Counts unprepared `feImage` nodes (external SVG sub-documents and same-document fragments) in
/// \p filterGraph so a multi-`feImage` graph can split its remaining frame image budget without
/// the first large image starving later images.
std::size_t CountUnpreparedFeImages(const components::FilterGraph& filterGraph) {
  std::size_t count = 0;
  for (const components::FilterNode& node : filterGraph.nodes) {
    const auto* image = std::get_if<components::filter_primitive::Image>(&node.primitive);
    if (image && !image->hasPreparedImage() &&
        (image->svgSubDocument || !image->fragmentId.empty())) {
      ++count;
    }
  }
  return count;
}

/// Share of remaining frame image bytes available for the next unprepared `feImage` in
/// \p filterGraph.
std::uint64_t AffordableFeImageBytes(const components::FilterGraph& filterGraph,
                                     const RendererFilterPreparationBudget& budget) {
  const std::size_t remainingImages =
      std::max<std::size_t>(1, CountUnpreparedFeImages(filterGraph));
  return budget.remainingImageBytes() / remainingImages;
}

/// Raster size in pixels that shows an feImage of \p userSize user units at full resolution.
std::optional<Vector2d> resolveFeImageDesiredPixelSize(const components::FilterGraph& filterGraph,
                                                       const std::optional<Vector2d>& userSize) {
  if (!userSize.has_value()) {
    return std::nullopt;
  }
  const double scaleX = filterGraph.userToPixelScale.x > 0.0 ? filterGraph.userToPixelScale.x : 1.0;
  const double scaleY = filterGraph.userToPixelScale.y > 0.0 ? filterGraph.userToPixelScale.y : 1.0;
  const double pixelWidth = userSize->x * scaleX;
  const double pixelHeight = userSize->y * scaleY;
  if (!std::isfinite(pixelWidth) || !std::isfinite(pixelHeight) || pixelWidth <= 0.0 ||
      pixelHeight <= 0.0) {
    return std::nullopt;
  }
  return Vector2d(pixelWidth, pixelHeight);
}

std::optional<std::uint64_t> BoundedRgbaBytes(Vector2i size) {
  if (size.x <= 0 || size.y <= 0 || size.x > components::kMaximumFilterSurfaceDimension ||
      size.y > components::kMaximumFilterSurfaceDimension) {
    return std::nullopt;
  }
  const std::uint64_t pixels =
      static_cast<std::uint64_t>(size.x) * static_cast<std::uint64_t>(size.y);
  if (pixels > components::kMaximumFilterSurfacePixels) {
    return std::nullopt;
  }
  return pixels * 4u;
}

RendererFilterImageDocumentRevision FilterImageDocumentRevision(const Registry& registry) {
  const auto& context = registry.ctx().get<components::SVGDocumentContext>();
  const auto* resources = registry.ctx().find<components::ResourceManagerContext>();
#ifdef DONNER_TEXT_ENABLED
  const auto* fonts = registry.ctx().find<FontManager>();
#endif
  return RendererFilterImageDocumentRevision{
      .document = context.documentIdentity(),
      .mutation = context.mutationRevision(),
#ifdef DONNER_TEXT_ENABLED
      .fonts = fonts ? fonts->fontResourceRevision() : 0,
      .hostFonts = fonts ? fonts->hostFontKey() : 0,
#endif
      .resources = resources != nullptr ? resources->cacheGeneration() : 0,
  };
}

// A viewBox-less source can be drawn at several occurrence sizes in one frame. The renderer
// changes its canvas for layout, which advances the document revision without editing the
// artwork. Only coalesce adjacent renderer-owned viewport changes. A different revision, even
// one produced by an explicit setCanvasSize from the caller, starts a new content generation.
struct FilterImageOccurrenceViewport {
  std::uint64_t contentRevision;
  std::uint64_t viewportRevision;
};

std::uint64_t FilterImageContentRevision(const Registry& registry, std::uint64_t current) {
  const auto* occurrence = registry.ctx().find<FilterImageOccurrenceViewport>();
  return occurrence && occurrence->viewportRevision == current ? occurrence->contentRevision
                                                               : current;
}

void SetFilterImageSourceRevision(RendererFilterImageCacheKey& key, const Registry& registry) {
  key.source = FilterImageDocumentRevision(registry);
  key.source.mutation = FilterImageContentRevision(registry, key.source.mutation);
  key.sourceIdentity =
      entt::to_integral(registry.ctx().get<components::SVGDocumentContext>().rootEntity);
}

std::vector<RendererFilterImageDocumentRevision> ActiveFilterImageDocumentRevisions(
    const std::shared_ptr<std::vector<const DocumentState*>>& active) {
  std::vector<RendererFilterImageDocumentRevision> result;
  if (active == nullptr) {
    return result;
  }
  result.reserve(active->size());
  for (const DocumentState* document : *active) {
    if (document != nullptr) {
      result.push_back(FilterImageDocumentRevision(document->registry()));
    }
  }
  return result;
}

void ApplyPreparedFilterImage(const RendererFilterPreparedImage& prepared,
                              components::filter_primitive::Image& image) {
  image.imageData = prepared.pixels;
  image.imageTexture = prepared.texture;
  image.imageWidth = prepared.width;
  image.imageHeight = prepared.height;
}

RendererFilterPreparedImage PreparedFilterImage(const components::filter_primitive::Image& image) {
  return RendererFilterPreparedImage{image.imageData, image.imageTexture, image.imageWidth,
                                     image.imageHeight};
}

/// Canvas-pixel window that a same-document feImage reference is rasterized into, together with
/// the actual raster pixel extent (which may be scaled down from \ref size to stay within the
/// frame's filter preparation image-byte budget).
struct FragmentRasterWindow {
  Vector2i offset;      ///< Canvas pixel at the window's top-left corner.
  Vector2i size;        ///< Window extent in canvas pixels.
  Vector2i rasterSize;  ///< Offscreen raster size in pixels (<= size when scaled down).
};

/// Whether a raster window corner, in whole canvas pixels, fits comfortably in an `int`.
bool isRepresentableRasterOrigin(double left, double top) {
  constexpr double kMaxOffset = static_cast<double>(std::numeric_limits<int>::max() / 2);
  return std::isfinite(left) && std::isfinite(top) && std::abs(left) <= kMaxOffset &&
         std::abs(top) <= kMaxOffset;
}

/// Whether a raster of \p width by \p height whole pixels is within the filter surface limits.
bool fitsFilterSurface(double width, double height) {
  return std::isfinite(width) && std::isfinite(height) && width >= 1.0 && height >= 1.0 &&
         width <= components::kMaximumFilterSurfaceDimension &&
         height <= components::kMaximumFilterSurfaceDimension &&
         width * height <= static_cast<double>(components::kMaximumFilterSurfacePixels);
}

/// The whole-pixel canvas window covering \p fragmentRegion, a rectangle in the referenced
/// content's user space, or `std::nullopt` when it is empty or exceeds the filter surface limits.
std::optional<FragmentRasterWindow> fragmentWindowFor(const Box2d& fragmentRegion,
                                                      const Transform2d& canvasFromDocument) {
  const Box2d canvasBox = canvasFromDocument.transformBox(fragmentRegion);
  const double left = std::floor(canvasBox.topLeft.x);
  const double top = std::floor(canvasBox.topLeft.y);
  const double width = std::ceil(canvasBox.bottomRight.x) - left;
  const double height = std::ceil(canvasBox.bottomRight.y) - top;
  if (!isRepresentableRasterOrigin(left, top) || !fitsFilterSurface(width, height)) {
    return std::nullopt;
  }
  const Vector2i size(static_cast<int>(width), static_cast<int>(height));
  return FragmentRasterWindow{Vector2i(static_cast<int>(left), static_cast<int>(top)), size, size};
}

/// Whether a raster window's RGBA bytes fit within \p affordableBytes.
bool isAffordableWindow(const std::optional<FragmentRasterWindow>& window,
                        std::uint64_t affordableBytes) {
  if (!window.has_value()) {
    return false;
  }
  const std::optional<std::uint64_t> bytes = BoundedRgbaBytes(window->size);
  return bytes.has_value() && *bytes <= affordableBytes;
}

/// Inputs for choosing an feImage element reference's raster window.
struct FragmentWindowRequest {
  Transform2d canvasFromDocument;  ///< Document user space to canvas pixels.
  Vector2i canvasSize;             ///< Canvas size, the fallback window.
  /// Visible draw surface in the filtered element's user space, when known.
  std::optional<Box2d> visibleUser;
  /// \ref visibleUser widened by the filter graph's sampling reach, when that reach is bounded.
  std::optional<Box2d> widenedVisibleUser;
  std::uint64_t affordableBytes = 0;  ///< Source-image bytes left in the frame's budget.
};

/// The part of the primitive subregion, in fragment user space, that can land on the visible draw
/// surface. Only known when the placement origin is the filter region's corner, which holds when
/// the primitive has no `x`, `y` or animated region.
std::optional<Box2d> visibleFragmentRegion(const components::FilterGraph& filterGraph,
                                           const components::FilterNode& node,
                                           const Box2d& subregion,
                                           const std::optional<Box2d>& visibleUser) {
  if (!visibleUser.has_value() || !filterGraph.filterRegion.has_value() || node.x.has_value() ||
      node.y.has_value() || node.hasAnimatedRegion()) {
    return std::nullopt;
  }
  const Vector2d origin = filterGraph.filterRegion->topLeft;
  const Box2d visible(visibleUser->topLeft - origin, visibleUser->bottomRight - origin);
  const Box2d clipped(Vector2d(std::max(subregion.topLeft.x, visible.topLeft.x),
                               std::max(subregion.topLeft.y, visible.topLeft.y)),
                      Vector2d(std::min(subregion.bottomRight.x, visible.bottomRight.x),
                               std::min(subregion.bottomRight.y, visible.bottomRight.y)));
  if (clipped.width() <= 0.0 || clipped.height() <= 0.0) {
    return std::nullopt;
  }
  return clipped;
}

/// Scales \p candidate's raster extent down to fit within \p affordableBytes when needed.
FragmentRasterWindow FitFragmentWindowToBudget(FragmentRasterWindow candidate,
                                               std::uint64_t affordableBytes) {
  if (const std::optional<Vector2i> fitted = FitFilterImageSizeToBudget(
          Vector2d(candidate.size.x, candidate.size.y), affordableBytes)) {
    candidate.rasterSize = *fitted;
  }
  return candidate;
}

/// Finds the first visible fragment window (widened by sampling reach, then plain), returning it
/// immediately if it fits \p byteLimit, or recording the first valid window in \p bestVisible.
std::optional<FragmentRasterWindow> FindAffordableVisibleFragmentWindow(
    const components::FilterGraph& filterGraph, const components::FilterNode& node,
    const Box2d& subregion, const FragmentWindowRequest& request, std::uint64_t byteLimit,
    std::optional<FragmentRasterWindow>& bestVisible) {
  for (const std::optional<Box2d>& visibleUser :
       {request.widenedVisibleUser, request.visibleUser}) {
    const std::optional<Box2d> visible =
        visibleFragmentRegion(filterGraph, node, subregion, visibleUser);
    if (!visible.has_value()) {
      continue;
    }
    const std::optional<FragmentRasterWindow> window =
        fragmentWindowFor(*visible, request.canvasFromDocument);
    if (isAffordableWindow(window, byteLimit)) {
      return *window;
    }
    if (!bestVisible.has_value() && window.has_value()) {
      bestVisible = window;
    }
  }
  return std::nullopt;
}

/// Chooses the tightest fallback window when no full-resolution candidate fits \p affordableBytes.
FragmentRasterWindow ChooseScaledFragmentWindow(
    const std::optional<FragmentRasterWindow>& bestVisible,
    const std::optional<FragmentRasterWindow>& whole, const FragmentRasterWindow& canvasWindow,
    std::uint64_t affordableBytes) {
  if (bestVisible.has_value()) {
    return FitFragmentWindowToBudget(*bestVisible, affordableBytes);
  }
  const std::optional<std::uint64_t> wholeBytes =
      whole.has_value() ? BoundedRgbaBytes(whole->size) : std::nullopt;
  const std::optional<std::uint64_t> canvasBytes = BoundedRgbaBytes(canvasWindow.size);
  if (wholeBytes.has_value() && canvasBytes.has_value() && *wholeBytes <= *canvasBytes) {
    return FitFragmentWindowToBudget(*whole, affordableBytes);
  }
  return FitFragmentWindowToBudget(canvasWindow, affordableBytes);
}

/// Choose the canvas-pixel window and raster extent for an feImage element reference. The
/// referenced content is placed with its user-space origin at the primitive subregion's origin and
/// the result is clipped to that subregion, so only user-space points from the origin to the
/// subregion size can reach the output. Rasterize that rectangle rather than the canvas: the
/// filtered element's transform can bring content into view that lies outside the canvas in
/// document coordinates. A chosen window never needs more bytes than the canvas window: no frame
/// whose canvas-sized rasters fit the filter preparation budget can be pushed over it. When the
/// whole subregion is larger, keep the part that can land on the visible surface after the graph's
/// sampling reach, then without it, and otherwise fall back to the canvas. When even the chosen
/// window exceeds the remaining image-byte budget, scale \ref FragmentRasterWindow::rasterSize
/// down uniformly to the largest extent that fits the budget so the filtered element still renders
/// within the 4 MiB preparation ceiling.
FragmentRasterWindow resolveFragmentRasterWindow(const components::FilterGraph& filterGraph,
                                                 const components::FilterNode& node,
                                                 const FragmentWindowRequest& request) {
  const FragmentRasterWindow canvasWindow{Vector2i(0, 0), request.canvasSize, request.canvasSize};
  const std::optional<Vector2d> userSize = resolveFeImageSubregionSize(filterGraph, node);
  if (!userSize.has_value() || node.animatedRegion[2] || node.animatedRegion[3]) {
    return FitFragmentWindowToBudget(canvasWindow, request.affordableBytes);
  }

  const std::uint64_t byteLimit =
      std::min(request.affordableBytes,
               BoundedRgbaBytes(request.canvasSize).value_or(request.affordableBytes));
  const Box2d subregion(Vector2d::Zero(), *userSize);
  const std::optional<FragmentRasterWindow> whole =
      fragmentWindowFor(subregion, request.canvasFromDocument);
  if (isAffordableWindow(whole, byteLimit)) {
    return *whole;
  }
  std::optional<FragmentRasterWindow> bestVisible;
  if (const std::optional<FragmentRasterWindow> visible = FindAffordableVisibleFragmentWindow(
          filterGraph, node, subregion, request, byteLimit, bestVisible)) {
    return *visible;
  }
  if (isAffordableWindow(canvasWindow, request.affordableBytes)) {
    return canvasWindow;
  }
  return ChooseScaledFragmentWindow(bestVisible, whole, canvasWindow, request.affordableBytes);
}

/// The visible draw surface, widened by \p reach device pixels on each side, mapped back into the
/// filtered element's user space, or `std::nullopt` when that mapping is not invertible.
std::optional<Box2d> visibleUserRegion(const Transform2d& surfaceFromUser, Vector2i surfaceSize,
                                       Vector2d reach) {
  const double determinant = surfaceFromUser.determinant();
  if (!std::isfinite(determinant) || determinant == 0.0) {
    return std::nullopt;
  }
  const Box2d visible = surfaceFromUser.inverse().transformBox(
      Box2d(-reach, Vector2d(surfaceSize.x, surfaceSize.y) + reach));
  if (!std::isfinite(visible.topLeft.x) || !std::isfinite(visible.topLeft.y) ||
      !std::isfinite(visible.bottomRight.x) || !std::isfinite(visible.bottomRight.y)) {
    return std::nullopt;
  }
  return visible;
}

/// The visible draw surface in a filtered element's user space, plain and widened by the filter
/// graph's sampling reach.
struct HostVisibleRegions {
  std::optional<Box2d> visible;  ///< Surface mapped back through the element's transform.
  /// Surface widened by how far the graph reads past each output pixel, so a later primitive that
  /// pulls content into view still finds it, plus any tile source rectangle and what its inputs
  /// read. Absent when the reach is the whole region.
  std::optional<Box2d> widened;
};

/// Map the visible draw surface back into a filtered element's user space, read from its
/// rendering instance.
HostVisibleRegions hostVisibleUserRegions(Registry& registry, Entity hostEntity,
                                          const components::FilterGraph& filterGraph,
                                          const Transform2d& surfaceFromCanvas,
                                          Vector2i surfaceSize) {
  const auto* hostInstance = registry.try_get<components::RenderingInstanceComponent>(hostEntity);
  if (hostInstance == nullptr) {
    return {};
  }
  const Transform2d surfaceFromUser = hostInstance->worldFromEntityTransform * surfaceFromCanvas;
  HostVisibleRegions regions;
  regions.visible = visibleUserRegion(surfaceFromUser, surfaceSize, Vector2d::Zero());
  const FilterInputMargin reach = ComputeFilterSamplingReach(filterGraph, surfaceFromUser);
  if (reach.wholeRegion) {
    return regions;
  }
  regions.widened = visibleUserRegion(surfaceFromUser, surfaceSize, reach.pixels);
  if (regions.widened.has_value() && reach.userCapture.has_value()) {
    const Box2d source = surfaceFromUser.transformBox(*reach.userCapture);
    const Box2d read(source.topLeft - reach.captureReach, source.bottomRight + reach.captureReach);
    regions.widened = Box2d::Union(*regions.widened, surfaceFromUser.inverse().transformBox(read));
  }
  return regions;
}

bool HasCompleteSnapshotRows(const RendererBitmap& snapshot) {
  if (snapshot.empty()) {
    return false;
  }
  const std::size_t tightRowBytes = static_cast<std::size_t>(snapshot.dimensions.x) * 4u;
  const std::size_t height = static_cast<std::size_t>(snapshot.dimensions.y);
  return snapshot.rowBytes >= tightRowBytes && height <= snapshot.pixels.size() / snapshot.rowBytes;
}

components::ComputedFilterResourceBudget& GetDriverComputedFilterResourceBudget(
    Registry& registry) {
  if (!registry.ctx().contains<components::ComputedFilterResourceBudget>()) {
    std::shared_ptr<components::DocumentResourceFamilyBudget> family;
    if (const auto* context = registry.ctx().find<components::DocumentResourceFamilyContext>()) {
      family = context->budget;
    }
    registry.ctx().emplace<components::ComputedFilterResourceBudget>(std::move(family));
  }
  return registry.ctx().get<components::ComputedFilterResourceBudget>();
}

std::optional<std::uint64_t> ExistingFilterImageBytes(const components::FilterGraph& filterGraph) {
  std::uint64_t bytes = 0;
  for (const components::FilterNode& node : filterGraph.nodes) {
    const auto* image = std::get_if<components::filter_primitive::Image>(&node.primitive);
    if (!image) {
      continue;
    }
    const std::uint64_t imageBytes = image->preparedImageBytes();
    if (imageBytes > RendererDriver::kMaximumPreparedFilterImageBytes - bytes) {
      return std::nullopt;
    }
    bytes += imageBytes;
  }
  return bytes;
}

std::optional<std::size_t> BoundedShadowTreeEntityCount(Registry& registry, Entity root,
                                                        std::size_t maximumCount) {
  struct WorkItem {
    Entity entity = entt::null;
    bool leaving = false;
  };

  std::vector<WorkItem> stack = {{root, false}};
  std::vector<Entity> activeReferences;
  std::size_t scheduledEntities = 1;
  std::size_t count = 0;
  while (!stack.empty()) {
    const WorkItem work = stack.back();
    stack.pop_back();
    if (work.entity == entt::null) {
      continue;
    }
    if (work.leaving) {
      VectorEraseValue(activeReferences, work.entity);
      continue;
    }
    if (!VectorInsertUnique(activeReferences, work.entity)) {
      continue;
    }
    if (count >= maximumCount) {
      return std::nullopt;
    }
    ++count;
    stack.push_back({work.entity, true});

    if (const auto* shadow = registry.try_get<components::ShadowTreeComponent>(work.entity)) {
      if (const std::optional<ResolvedReference> target = shadow->mainTargetEntity(registry)) {
        if (scheduledEntities >= maximumCount) {
          return std::nullopt;
        }
        ++scheduledEntities;
        stack.push_back({target->handle, false});
      }
      continue;
    }

    const auto* tree = registry.try_get<donner::components::TreeComponent>(work.entity);
    if (!tree) {
      continue;
    }
    for (Entity child = tree->lastChild(); child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).previousSibling()) {
      if (scheduledEntities >= maximumCount) {
        return std::nullopt;
      }
      ++scheduledEntities;
      stack.push_back({child, false});
    }
  }
  return count;
}

std::optional<components::FilterGraph> resolveFilterGraph(
    Registry& registry, const components::ResolvedFilterEffect& filter, css::RGBA currentColor,
    const Box2d& viewBox, const FontMetrics& fontMetrics) {
  if (const auto* effects = std::get_if<std::vector<FilterEffect>>(&filter)) {
    // Convert CSS filter functions to a FilterGraph.
    // CSS Filter Effects Level 1 §6: shorthand filter functions use sRGB color space for
    // interpolation, unlike SVG filter elements which default to linearRGB.
    if (effects->size() > components::kMaximumFilterGraphNodes) {
      return std::nullopt;
    }
    components::FilterGraph graph;
    graph.colorInterpolationFilters = ColorInterpolationFilters::SRGB;
    for (const FilterEffect& effect : *effects) {
      std::visit(
          [&](const auto& e) {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, FilterEffect::None>) {
              // No-op.
            } else if constexpr (std::is_same_v<T, FilterEffect::Blur>) {
              components::FilterNode node;
              node.primitive = components::filter_primitive::GaussianBlur{
                  .stdDeviationX = lengthToPixels(e.stdDeviationX, viewBox, fontMetrics),
                  .stdDeviationY = lengthToPixels(e.stdDeviationY, viewBox, fontMetrics),
              };
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::HueRotate>) {
              components::FilterNode node;
              node.primitive = components::filter_primitive::ColorMatrix{
                  .type = components::filter_primitive::ColorMatrix::Type::HueRotate,
                  .values = {e.angleDegrees},
              };
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::Brightness>) {
              components::FilterNode node;
              components::filter_primitive::ComponentTransfer ct;
              ct.funcR = {.type = components::filter_primitive::ComponentTransfer::FuncType::Linear,
                          .slope = e.amount,
                          .intercept = 0.0};
              ct.funcG = ct.funcR;
              ct.funcB = ct.funcR;
              node.primitive = std::move(ct);
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::Contrast>) {
              components::FilterNode node;
              components::filter_primitive::ComponentTransfer ct;
              ct.funcR = {.type = components::filter_primitive::ComponentTransfer::FuncType::Linear,
                          .slope = e.amount,
                          .intercept = -(0.5 * e.amount) + 0.5};
              ct.funcG = ct.funcR;
              ct.funcB = ct.funcR;
              node.primitive = std::move(ct);
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::Grayscale>) {
              // grayscale(n) = saturate(1 - n)
              components::FilterNode node;
              node.primitive = components::filter_primitive::ColorMatrix{
                  .type = components::filter_primitive::ColorMatrix::Type::Saturate,
                  .values = {1.0 - e.amount},
              };
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::Invert>) {
              components::FilterNode node;
              components::filter_primitive::ComponentTransfer ct;
              ct.funcR = {
                  .type = components::filter_primitive::ComponentTransfer::FuncType::Table,
                  .tableValues = {e.amount, 1.0 - e.amount},
              };
              ct.funcG = ct.funcR;
              ct.funcB = ct.funcR;
              node.primitive = std::move(ct);
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::FilterOpacity>) {
              components::FilterNode node;
              components::filter_primitive::ComponentTransfer ct;
              ct.funcA = {.type = components::filter_primitive::ComponentTransfer::FuncType::Linear,
                          .slope = e.amount,
                          .intercept = 0.0};
              node.primitive = std::move(ct);
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::Saturate>) {
              components::FilterNode node;
              node.primitive = components::filter_primitive::ColorMatrix{
                  .type = components::filter_primitive::ColorMatrix::Type::Saturate,
                  .values = {e.amount},
              };
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::Sepia>) {
              // Sepia matrix per CSS Filter Effects Level 1 spec.
              const double s = e.amount;
              components::FilterNode node;
              // clang-format off
              node.primitive = components::filter_primitive::ColorMatrix{
                  .type = components::filter_primitive::ColorMatrix::Type::Matrix,
                  .values = {
                      0.393 + 0.607 * (1.0 - s), 0.769 - 0.769 * (1.0 - s), 0.189 - 0.189 * (1.0 - s), 0, 0,
                      0.349 - 0.349 * (1.0 - s), 0.686 + 0.314 * (1.0 - s), 0.168 - 0.168 * (1.0 - s), 0, 0,
                      0.272 - 0.272 * (1.0 - s), 0.534 - 0.534 * (1.0 - s), 0.131 + 0.869 * (1.0 - s), 0, 0,
                      0, 0, 0, 1, 0,
                  },
              };
              // clang-format on
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));

            } else if constexpr (std::is_same_v<T, FilterEffect::DropShadow>) {
              // Resolve currentColor to the element's computed color property value.
              const css::RGBA resolvedRGBA = e.color.resolve(currentColor, 1.0f);
              components::FilterNode node;
              node.primitive = components::filter_primitive::DropShadow{
                  .dx = lengthToPixels(e.offsetX, viewBox, fontMetrics),
                  .dy = lengthToPixels(e.offsetY, viewBox, fontMetrics),
                  .stdDeviationX = lengthToPixels(e.stdDeviation, viewBox, fontMetrics),
                  .stdDeviationY = lengthToPixels(e.stdDeviation, viewBox, fontMetrics),
                  .floodColor = css::Color(resolvedRGBA),
                  // The color already carries its alpha; flood-opacity is an independent factor.
                  .floodOpacity = 1.0,
              };
              node.inputs.push_back(components::FilterInput{});
              graph.nodes.push_back(std::move(node));
            }
          },
          effect.value);
      if (graph.nodes.size() > components::kMaximumFilterGraphNodes) {
        return std::nullopt;
      }
    }
    return graph;
  }

  if (const auto* reference = std::get_if<ResolvedReference>(&filter)) {
    if (const auto* computed = registry.try_get<components::ComputedFilterComponent>(*reference)) {
      return computed->filterGraph;
    }
  }

  return std::nullopt;
}

/// Compute the filter region bounds in entity-local coordinates from a resolved filter reference.
/// @param objectBounds The element's object bounding box when the caller already has it.
std::optional<Box2d> computeFilterRegion(Registry& registry,
                                         const components::ResolvedFilterEffect& filter,
                                         const components::RenderingInstanceComponent& instance,
                                         const std::optional<Box2d>& objectBounds = std::nullopt) {
  const auto* reference = std::get_if<ResolvedReference>(&filter);
  if (!reference) {
    return std::nullopt;
  }

  const auto* computed = registry.try_get<components::ComputedFilterComponent>(*reference);
  if (!computed) {
    return std::nullopt;
  }

  // Determine the bounds reference for resolving percentages.
  const Box2d shapeBounds =
      objectBounds
          ? *objectBounds
          : RenderingObjectBoundingBox(registry, instance.styleHandle(registry)).value_or(Box2d());

  const Box2d viewBox = components::LayoutSystem().getViewBox(instance.dataHandle(registry));
  const FontMetrics filterMetrics = components::LayoutSystem::resolveFontMetrics(
      *reference->handle.registry(), reference->handle.entity(), viewBox);

  if (computed->filterUnits == FilterUnits::ObjectBoundingBox) {
    // In objectBoundingBox mode, x/y/width/height are fractions/percentages of the bbox.
    // Unitless values are fractions (e.g., 0.1 = 10% of bbox dimension).
    // Percent values use toPixels which handles the /100 division.
    auto resolveOBB = [&](const Lengthd& len, double bboxDim) -> double {
      if (len.unit == Lengthd::Unit::None) {
        return len.value * bboxDim;
      }
      // Percent and other units: toPixels resolves relative to shapeBounds.
      return len.toPixels(shapeBounds, filterMetrics,
                          bboxDim == shapeBounds.width() ? Lengthd::Extent::X : Lengthd::Extent::Y);
    };
    const double xPx = resolveOBB(computed->x, shapeBounds.width()) + shapeBounds.topLeft.x;
    const double yPx = resolveOBB(computed->y, shapeBounds.height()) + shapeBounds.topLeft.y;
    const double wPx = resolveOBB(computed->width, shapeBounds.width());
    const double hPx = resolveOBB(computed->height, shapeBounds.height());
    return Box2d::FromXYWH(xPx, yPx, wPx, hPx);
  }

  const double xPx = computed->x.toPixels(viewBox, filterMetrics, Lengthd::Extent::X);
  const double yPx = computed->y.toPixels(viewBox, filterMetrics, Lengthd::Extent::Y);
  const double wPx = computed->width.toPixels(viewBox, filterMetrics, Lengthd::Extent::X);
  const double hPx = computed->height.toPixels(viewBox, filterMetrics, Lengthd::Extent::Y);
  return Box2d::FromXYWH(xPx, yPx, wPx, hPx);
}

/// Resolve SVG filters, including valid filters whose preparation failed closed.
std::optional<ResolvedReference> resolveFilterReference(
    Registry& registry, const FilterEffect::ElementReference& effect) {
  auto reference = effect.reference.resolve(registry);
  if (!reference || !components::HasSvgNamespace(registry, *reference) ||
      !reference->handle
           .any_of<components::FilterComponent, components::ComputedFilterComponent>()) {
    return std::nullopt;
  }
  return reference;
}

/// Group adjacent CSS functions while retaining one stage per referenced filter.
std::optional<std::vector<components::ResolvedFilterEffect>> collectFilterStages(
    Registry& registry, const components::ResolvedFilterEffect& filter) {
  const auto* effects = std::get_if<std::vector<FilterEffect>>(&filter);
  if (!effects) {
    return std::vector<components::ResolvedFilterEffect>{filter};
  }
  if (effects->size() > components::kMaximumFilterGraphNodes) {
    return std::nullopt;
  }
  std::vector<components::ResolvedFilterEffect> stages;
  std::vector<FilterEffect> functions;
  for (const FilterEffect& effect : *effects) {
    if (effect.is<FilterEffect::ElementReference>()) {
      const auto reference =
          resolveFilterReference(registry, effect.get<FilterEffect::ElementReference>());
      if (!reference) {
        // One invalid URL invalidates the entire CSS filter chain.
        return std::vector<components::ResolvedFilterEffect>();
      }
      if (!functions.empty()) {
        stages.emplace_back(std::move(functions));
        functions.clear();
      }
      stages.emplace_back(*reference);
    } else if (!effect.is<FilterEffect::None>()) {
      functions.push_back(effect);
    }
  }
  if (!functions.empty()) {
    stages.emplace_back(std::move(functions));
  }
  return stages;
}

/// Whether any referenced filter of @p filter needs the element's object bounding box:
/// for `objectBoundingBox` filter/primitive units, or for `FillPaint`/`StrokePaint`
/// `objectBoundingBox` gradient resolution.
bool FilterResolvesAgainstObjectBounds(Registry& registry,
                                       const components::ResolvedFilterEffect& filter) {
  const auto stages = collectFilterStages(registry, filter);
  return stages.has_value() && std::any_of(stages->begin(), stages->end(), [&](const auto& stage) {
           const auto* reference = std::get_if<ResolvedReference>(&stage);
           const auto* computed =
               reference ? registry.try_get<components::ComputedFilterComponent>(*reference)
                         : nullptr;
           if (computed == nullptr) {
             return false;
           }
           const components::FilterStandardInputUsage usage =
               components::StandardInputUsage(computed->filterGraph);
           return computed->filterUnits == FilterUnits::ObjectBoundingBox ||
                  computed->primitiveUnits == PrimitiveUnits::ObjectBoundingBox ||
                  usage.fillPaint || usage.strokePaint;
         });
}

/// Resolve each referenced filter in its own input, result-name, region and units scope.
std::optional<std::vector<components::FilterGraph>> resolveFilterStages(
    Registry& registry, const components::ResolvedFilterEffect& filter,
    const components::RenderingInstanceComponent& instance, css::RGBA currentColor,
    const Box2d& viewBox, const FontMetrics& fontMetrics,
    const std::optional<Box2d>& objectBounds) {
  const auto resolved = collectFilterStages(registry, filter);
  if (!resolved) {
    return std::nullopt;
  }
  std::vector<components::FilterGraph> stages;
  std::size_t nodeCount = 0;
  for (const components::ResolvedFilterEffect& stage : *resolved) {
    std::optional<components::FilterGraph> graph =
        resolveFilterGraph(registry, stage, currentColor, viewBox, fontMetrics);
    if (!graph) {
      return std::nullopt;
    }
    if (graph->empty()) {
      components::FilterNode transparent;
      transparent.primitive = components::filter_primitive::Flood{.floodOpacity = 0.0};
      graph->nodes.push_back(std::move(transparent));
    }
    if (graph->nodes.size() > components::kMaximumFilterGraphNodes - nodeCount) {
      return std::nullopt;
    }
    for (components::FilterNode& node : graph->nodes) {
      if (node.primitiveEntity != entt::null && registry.valid(node.primitiveEntity)) {
        node.fontMetrics =
            components::LayoutSystem::resolveFontMetrics(registry, node.primitiveEntity, viewBox);
      } else {
        node.fontMetrics = fontMetrics;
      }
    }
    nodeCount += graph->nodes.size();
    graph->filterRegion = computeFilterRegion(registry, stage, instance, objectBounds);
    stages.push_back(std::move(*graph));
  }
  return stages;
}

css::Color resolveFillColor(const components::RenderingInstanceComponent& instance,
                            const components::ComputedStyleComponent& style) {
  const auto& properties = *style.properties();
  const css::RGBA currentColor = ResolvedCurrentColor(properties);
  const float fillOpacity = NarrowToFloat(properties.fillOpacity.get().value());

  const auto resolveSolid = [&](const PaintServer::Solid& solid) {
    return css::Color(solid.color.resolve(currentColor, fillOpacity));
  };

  if (const auto* resolved = std::get_if<PaintServer::Solid>(&instance.resolvedFill)) {
    return resolveSolid(*resolved);
  }

  const PaintServer fill = properties.fill.get().value();
  if (const auto* solid = std::get_if<PaintServer::Solid>(&fill.value)) {
    return resolveSolid(*solid);
  }

  return css::Color(css::RGBA(currentColor.r, currentColor.g, currentColor.b,
                              static_cast<uint8_t>(NarrowToFloat(currentColor.a) * fillOpacity)));
}

/// The `non-scaling-stroke` mode of a text element's stroke. A text stroke expands glyph outlines
/// in local space, so it can never be handed host-space geometry and always takes the scalar width
/// adjustment.
NonScalingStrokeMode TextNonScalingStrokeMode(
    const components::RenderingInstanceComponent& instance,
    const components::ComputedStyleComponent& style) {
  return ResolveNonScalingStrokeMode(style.properties()->vectorEffect.getOr(VectorEffect::None),
                                     instance.worldFromEntityTransform,
                                     /*geometryMustStayLocal=*/true);
}

/// The factor that `non-scaling-stroke` applies to a text element's stroke lengths, which
/// `toStrokeParams` applies to the text root's stroke and the span resolution to each span's.
double TextStrokeLengthScale(const components::RenderingInstanceComponent& instance,
                             const components::ComputedStyleComponent& style) {
  return EffectiveStrokeWidth(1.0, TextNonScalingStrokeMode(instance, style),
                              instance.worldFromEntityTransform);
}

double ResolveTextIndentPx(Registry& registry, Entity entity, const PropertyRegistry& properties,
                           double inlineSizePx, const Box2d& viewBox,
                           const FontMetrics& elementMetrics) {
  const Lengthd indent = properties.textIndent.get().value();
  const Box2d percentBox = Box2d::FromXYWH(0, 0, inlineSizePx, inlineSizePx);
  if (properties.textIndentAncestorHops == 0 || !indent.usesFontMetricUnit()) {
    return indent.toPixels(percentBox, elementMetrics, Lengthd::Extent::X);
  }
  Entity declaring = entity;
  for (uint16_t hop = 0; hop < properties.textIndentAncestorHops; ++hop) {
    const auto* tree = registry.try_get<donner::components::TreeComponent>(declaring);
    if (!tree || tree->parent() == entt::null || !registry.valid(tree->parent())) {
      break;
    }
    declaring = tree->parent();
  }
  FontMetrics declaringMetrics =
      components::LayoutSystem::resolveFontMetrics(registry, declaring, viewBox, true);
  if (!declaringMetrics.viewportSize.has_value()) {
    declaringMetrics.viewportSize = elementMetrics.viewportSize;
  }
  return indent.toPixels(percentBox, declaringMetrics, Lengthd::Extent::X);
}

TextParams toTextParams(Registry& registry, const components::RenderingInstanceComponent& instance,
                        const components::ComputedStyleComponent& style,
                        const components::TextComponent* textComp, EntityHandle textRootHandle) {
  TextParams params;
  const auto& properties = *style.properties();
  const css::RGBA currentColor = ResolvedCurrentColor(properties);

  params.fillColor = resolveFillColor(instance, style);

  if (const auto* stroke = std::get_if<PaintServer::Solid>(&instance.resolvedStroke)) {
    const float strokeOpacity = NarrowToFloat(properties.strokeOpacity.get().value());
    params.strokeColor = css::Color(stroke->color.resolve(currentColor, strokeOpacity));
  }

  // Always populate stroke params when there's any non-none stroke (solid, gradient, or pattern),
  // so that the renderer knows to stroke text outlines.
  if (!std::holds_alternative<PaintServer::None>(instance.resolvedStroke)) {
    params.strokeParams =
        toStrokeParams(registry, instance, style, TextNonScalingStrokeMode(instance, style));
  }

  params.fontFamilies = properties.fontFamily.get().value();
  params.fontSize = properties.fontSize.get().value();
  params.viewBox = components::LayoutSystem().getViewBox(textRootHandle);
  params.fontMetrics = components::LayoutSystem::resolveFontMetrics(
      registry, instance.styleHandle(registry).entity(), params.viewBox);
  if (!properties.lineHeight.get().value().isNormal()) {
    params.lineHeightPx = params.fontMetrics.lhPx;
  }
  params.textAnchor = properties.textAnchor.get().value();
  params.direction = properties.direction.get().value();
  params.bidiOverride = OverridesBidi(properties.unicodeBidi.get().value());
  params.bidiPlaintext = properties.unicodeBidi.get().value() == UnicodeBidi::Plaintext;
  params.textDecoration = properties.textDecoration.get().value();
  params.writingMode = properties.writingMode.get().value();

  // Resolve letter-spacing and word-spacing to pixels.
  params.letterSpacingPx = properties.letterSpacing.get().value().toPixels(
      params.viewBox, params.fontMetrics, Lengthd::Extent::X);
  params.wordSpacingPx = properties.wordSpacing.get().value().toPixels(
      params.viewBox, params.fontMetrics, Lengthd::Extent::X);

  // SVG2 inline-size auto-flow measure (inline/X axis). <= 0 means no wrapping area.
  params.inlineSizePx = properties.inlineSize.get().value().toPixels(
      params.viewBox, params.fontMetrics, Lengthd::Extent::X);

  if (textComp) {
    params.textLength = textComp->textLength;
    params.lengthAdjust = components::PresentedLengthAdjust(registry, textRootHandle.entity());
  }

  params.textIndentPx =
      ResolveTextIndentPx(registry, instance.styleHandle(registry).entity(), properties,
                          params.inlineSizePx, params.viewBox, params.fontMetrics);

  // Pass @font-face declarations so renderers can resolve custom fonts.
  if (auto* resourceManager = registry.ctx().find<components::ResourceManagerContext>()) {
    params.fontFaces = resourceManager->fontFaces();
  }

  // Pass the text root entity for cached layout lookup.
  params.textRootEntity = textRootHandle.entity();
  params.spanEffectOwner = instance.textSpanRoot != entt::null ? instance.dataEntity : entt::null;

  return params;
}

/**
 * @brief The root text entity whose laid-out spans this instance paints.
 *
 * A span instance paints part of another element's text, so it names that root explicitly; every
 * other instance paints its own text, if it has any.
 *
 * @param registry The registry to query.
 * @param instance The rendering instance.
 * @return The text root entity, or `entt::null` when this instance paints no text.
 */
Entity InstanceTextRootEntity(Registry& registry,
                              const components::RenderingInstanceComponent& instance) {
  if (instance.textSpanRoot != entt::null) {
    return instance.textSpanRoot;
  }

  return registry.all_of<components::ComputedTextComponent>(instance.dataEntity)
             ? instance.dataEntity
             : entt::null;
}

#ifdef DONNER_TEXT_ENABLED
/// The laid-out runs for @p textRootHandle: its cached geometry when that is current for the fonts
/// lent now, otherwise a fresh layout.
std::vector<TextRun> TextRootRuns(Registry& registry, TextEngine& textEngine,
                                  EntityHandle textRootHandle,
                                  const components::ComputedTextComponent& text,
                                  const TextParams& params) {
  const auto* fonts = registry.ctx().find<FontManager>();
  const uint64_t hostFontKey = fonts ? fonts->hostFontKey() : 0;
  const auto* cached =
      registry.try_get<components::ComputedTextGeometryComponent>(textRootHandle.entity());
  if (cached == nullptr) {
    return textEngine.layout(text, ToTextLayoutParams(params));
  }
  // Laid out under other lent fonts, its runs may name faces this occurrence does not see.
  if (cached->hostFontKey != hostFontKey || cached->retryAfterTextPathWorkRejection) {
    return textEngine.ensureComputedTextGeometryComponent(textRootHandle).runs;
  }
  return cached->runs.empty() ? textEngine.layout(text, ToTextLayoutParams(params)) : cached->runs;
}

/// Whether the renderers try the glyphs of run \p runIndex for SVG artwork: a visible span, no
/// stretched text path, and a font that renders at the run's size.
bool RendererTriesSvgGlyphsOfRun(TextEngine& textEngine,
                                 const components::ComputedTextComponent& text, const TextRun& run,
                                 size_t runIndex) {
  return run.font != FontHandle() && !run.stretchedTextPath &&
         (runIndex >= text.spans.size() ||
          text.spans[runIndex].visibility == Visibility::Visible) &&
         CanRenderTextRun(textEngine.isBitmapOnly(run.font),
                          textEngine.scaleForPixelHeight(run.font, run.usedFontSizePx));
}

/**
 * Choose the SVG glyphs of a whole text root in glyph order, visiting the glyphs the renderers
 * visit, so that drawing the root in several effect groups makes the choices one draw of the root
 * makes, under one set of per-root caps. Stops between runs once \p shouldCancel reports
 * cancellation; the draw that follows is cancelled too.
 */
std::shared_ptr<OpenTypeSvgGlyphSelector> SelectTextRootSvgGlyphs(
    Registry& registry, TextEngine& textEngine, const components::ComputedTextComponent& text,
    std::span<const TextRun> runs, const std::function<bool()>& shouldCancel) {
  auto selector = std::make_shared<OpenTypeSvgGlyphSelector>();
  const auto* fonts = registry.ctx().find<FontManager>();
  if (fonts == nullptr) {
    return selector;
  }
  for (size_t runIndex = 0; runIndex < runs.size(); ++runIndex) {
    if (shouldCancel && shouldCancel()) {
      break;
    }
    const TextRun& run = runs[runIndex];
    if (!RendererTriesSvgGlyphsOfRun(textEngine, text, run, runIndex)) {
      continue;
    }
    for (const TextGlyph& glyph : run.glyphs) {
      if (glyph.glyphIndex != 0) {
        (void)selector->select(registry, *fonts, GlyphFont(run, glyph), glyph.glyphIndex);
      }
    }
  }
  return selector;
}

void PrepareTextRoot(Registry& registry, EntityHandle textRootHandle,
                     components::ComputedTextComponent& text, const TextParams& params,
                     RendererDriverTextFrameCache::Root& preparedRoot,
                     RendererDriver::TextPreparationStats& stats) {
  ++stats.fullElementStylePasses;
  TextEngine& textEngine = registry.ctx().get<TextEngine>();
  textEngine.resolvePerSpanLayoutStyles(textRootHandle, text);
  const std::vector<TextRun> runs =
      TextRootRuns(registry, textEngine, textRootHandle, text, params);
  preparedRoot.elementBounds = ComputeTextBounds(textEngine, runs);
  preparedRoot.svgGlyphs =
      SelectTextRootSvgGlyphs(registry, textEngine, text, runs, params.shouldCancel);

  for (size_t runIndex = 0; runIndex < runs.size(); ++runIndex) {
    Entity owner = entt::null;
    if (runIndex < text.spans.size() && text.spans[runIndex].sourceEntity != entt::null) {
      auto& span = text.spans[runIndex];
      const SpanLayerOwnership ownership =
          ResolveSpanLayerOwnership(registry, textRootHandle.entity(), span.sourceEntity,
                                    /*spansHaveOwnEffectInstances=*/true);
      span.effectOwner = ownership.effectOwner;
      span.opacity = ownership.opacity;
      owner = span.effectOwner;
    }
    auto& group = preparedRoot.groups[owner];
    if (!group.prepared) {
      group.prepared = std::make_shared<PreparedTextDraw>();
      group.prepared->elementBounds = preparedRoot.elementBounds;
      group.text.spanPatternSlotsAssigned = text.spanPatternSlotsAssigned;
    }
    if (runIndex < text.spans.size()) {
      group.text.spans.push_back(text.spans[runIndex]);
    }
    group.prepared->runs.push_back(std::move(runs[runIndex]));
  }
  preparedRoot.prepared = true;
}

bool DrawPreparedInstanceText(RendererInterface& renderer, Registry& registry,
                              const components::RenderingInstanceComponent& instance,
                              Entity textRootEntity, EntityHandle textRootHandle,
                              components::ComputedTextComponent& text, const PaintParams& paint,
                              double strokeLengthScale, bool spansHaveOwnEffectInstances,
                              TextParams& textParams, RendererDriverTextFrameCache& textFrameCache,
                              RendererDriver::TextPreparationStats& textPreparationStats) {
  if (!spansHaveOwnEffectInstances || !registry.ctx().contains<TextEngine>()) {
    return false;
  }

  auto& preparedRoot = textFrameCache.roots[&registry][textRootEntity];
  if (!preparedRoot.prepared) {
    PrepareTextRoot(registry, textRootHandle, text, textParams, preparedRoot, textPreparationStats);
  }
  auto& group = preparedRoot.groups[textParams.spanEffectOwner];
  if (!group.prepared) {
    group.prepared = std::make_shared<PreparedTextDraw>();
    group.prepared->elementBounds = preparedRoot.elementBounds;
  }
  if (!group.stylesResolved) {
    textPreparationStats.spanStyleVisits += group.text.spans.size();
    resolvePerSpanStyles(registry, group.text, textRootHandle, paint.spanContextFill,
                         paint.spanContextStroke, strokeLengthScale,
                         /*spansHaveOwnEffectInstances=*/true,
                         /*refreshLayoutAndOwnership=*/false, instance.spanPatternPaints,
                         textFrameCache.spanPatternSlotBase(registry, instance));
    group.stylesResolved = true;
  }
  textParams.preparedTextDraw = group.prepared;
  textParams.svgGlyphSelector = preparedRoot.svgGlyphs;
  renderer.drawText(registry, group.text, textParams);
  return true;
}
#endif

/**
 * @brief Draw the spans of \p textRootEntity that \p instance is responsible for.
 *
 * @param renderer Backend to emit the draw to.
 * @param registry The registry to query.
 * @param instance The rendering instance being drawn.
 * @param entity Entity owning the instance, for font dependency capture.
 * @param textRootEntity Root text entity supplying the laid-out spans.
 * @param style Computed style of \p entity.
 * @param paint Paint already resolved for \p instance.
 * @param textFrameCache Prepared text shared by all effect instances in this traversal.
 * @param textPreparationStats Counter evidence for full-span style work.
 * @param shouldCancel Polled during glyph preparation and offscreen drawing.
 */
void DrawInstanceText(RendererInterface& renderer, Registry& registry,
                      const components::RenderingInstanceComponent& instance, Entity entity,
                      Entity textRootEntity, const components::ComputedStyleComponent& style,
                      const PaintParams& paint, RendererDriverTextFrameCache& textFrameCache,
                      RendererDriver::TextPreparationStats& textPreparationStats,
                      const std::function<bool()>& shouldCancel) {
  const EntityHandle textRootHandle(registry, textRootEntity);
  auto* text = textRootHandle.try_get<components::ComputedTextComponent>();
  if (text == nullptr) {
    return;
  }

  // A span instance carries the span's own style, which is what its effects and paint resolve
  // against, but the element-level layout parameters belong to the text root.
  const auto* textRootStyle = instance.textSpanRoot != entt::null
                                  ? textRootHandle.try_get<components::ComputedStyleComponent>()
                                  : &style;
  if (textRootStyle == nullptr || !textRootStyle->properties()) {
    return;
  }

  const CapturePaintFontDependencies captureFontDependencies(registry, entity,
                                                             /*preparesReferences=*/false);
  const auto* textComp = textRootHandle.try_get<components::TextComponent>();
  TextParams textParams =
      toTextParams(registry, instance, *textRootStyle, textComp, textRootHandle);
  textParams.shouldCancel = shouldCancel;
  const double strokeLengthScale = TextStrokeLengthScale(instance, *textRootStyle);

  // A shadow instance (from `<use>`) paints the light tree's text, but the span instances that
  // carry `clip-path` / `mask` / `filter` were only created for the light tree, so this draw is the
  // only one that paints the copy. Claiming spans for instances that do not exist in this copy
  // would drop them entirely, so the copy paints every span, without the span-level effects.
  const bool spansHaveOwnEffectInstances = !instance.isShadow(registry);
#ifdef DONNER_TEXT_ENABLED
  if (DrawPreparedInstanceText(renderer, registry, instance, textRootEntity, textRootHandle, *text,
                               paint, strokeLengthScale, spansHaveOwnEffectInstances, textParams,
                               textFrameCache, textPreparationStats)) {
    return;
  }
#else
  (void)textFrameCache;
#endif
  const TextStyleContext* styleContext = nullptr;
  if (!spansHaveOwnEffectInstances) {
#ifndef DONNER_TEXT_ENABLED
    return;
#else
    auto [found, inserted] = textFrameCache.shadowStyles[&registry].try_emplace(entity);
    if (inserted) {
      found->second = BuildShadowTextStyleContext(registry, entity, *text);
    }
    if (!found->second) {
      return;
    }
    styleContext = &*found->second;
    textParams.viewBox = components::LayoutSystem().getViewBox(EntityHandle(registry, entity));
    // Each instance can shape differently from the original text's cached geometry.
    textParams.textRootEntity = entt::null;
#endif
  }
  ++textPreparationStats.fullElementStylePasses;
  textPreparationStats.spanStyleVisits += text->spans.size();
  resolvePerSpanStyles(registry, *text, textRootHandle, paint.spanContextFill,
                       paint.spanContextStroke, strokeLengthScale, spansHaveOwnEffectInstances,
                       /*refreshLayoutAndOwnership=*/true, instance.spanPatternPaints,
                       textFrameCache.spanPatternSlotBase(registry, instance), styleContext);
  renderer.drawText(registry, *text, textParams);
}

const components::ComputedSizedElementComponent* ResolveInstanceSizedElement(
    Registry& registry, Entity entity, const components::RenderingInstanceComponent& instance) {
  if (const auto* sized = registry.try_get<components::ComputedSizedElementComponent>(entity)) {
    return sized;
  }
  return instance.dataHandle(registry).try_get<components::ComputedSizedElementComponent>();
}

std::optional<ImageParams> toImageParams(const components::RenderingInstanceComponent& instance,
                                         Entity entity,
                                         const components::ComputedStyleComponent& style,
                                         const components::LoadedImageComponent& image,
                                         Registry& registry) {
  if (!image.image.has_value()) {
    return std::nullopt;
  }

  const auto* sizedElement = ResolveInstanceSizedElement(registry, entity, instance);
  if (sizedElement == nullptr) {
    return std::nullopt;
  }

  ImageParams params;
  params.targetRect = Box2d::WithSize(Vector2d(image.image->width, image.image->height));
  params.sourceEntity = instance.dataHandle(registry);

  params.imageRendering = style.properties()->imageRendering.get().value();

  return params;
}

/// True when \p instance draws any marker.
bool HasMarkers(const components::RenderingInstanceComponent& instance) {
  return instance.markerStart.has_value() || instance.markerMid.has_value() ||
         instance.markerEnd.has_value();
}

bool IsPlainVisibleLeaf(const components::RenderingInstanceComponent& instance) {
  return instance.visible && !instance.subtreeInfo.has_value() &&
         !instance.resolvedFilter.has_value() && !instance.mask.has_value() &&
         !instance.hasClipPath() && !instance.clipRect.has_value() && !HasMarkers(instance);
}

/// Device bounds for viewport culling a shape, or nullopt when the shape must not be culled. A
/// shape with markers is never culled: its own bounds do not include the markers, which can reach
/// onto the canvas from a path that lies off it.
std::optional<Box2d> CullableDeviceBounds(Registry& registry,
                                          const components::RenderingInstanceComponent& instance,
                                          const EntityHandle& dataHandle,
                                          const components::ComputedStyleComponent& style,
                                          NonScalingStrokeMode strokeMode,
                                          const Transform2d& worldFromEntity,
                                          const Transform2d& surfaceFromCanvas) {
  if (HasMarkers(instance)) {
    return std::nullopt;
  }
  return DeviceDrawableBoundsWithStroke(registry, instance, dataHandle, style, strokeMode,
                                        worldFromEntity, surfaceFromCanvas);
}

bool HasNeutralLeafCompositing(const components::ComputedStyleComponent& style) {
  return style.properties()->opacity.get().value() == 1.0 &&
         style.properties()->mixBlendMode.get().value() == MixBlendMode::Normal &&
         style.properties()->isolation.get().value() != Isolation::Isolate;
}

/// Collect a masked host followed by its mask content, including masks shared with an earlier host.
std::vector<Entity> CollectMaskReplaySlice(Registry& registry, Entity maskedEntity,
                                           Entity maskFirst, Entity maskLast) {
  const std::vector<Entity> feImageShadowEntities = collectOffscreenFeImageShadowEntities(registry);
  std::vector<Entity> sliceEntities{maskedEntity};
  RenderingInstanceView view(registry);
  while (!view.done() && view.currentEntity() != maskFirst) {
    view.advance();
  }
  for (; !view.done(); view.advance()) {
    const Entity entity = view.currentEntity();
    if (entity == maskedEntity) {
      return {};
    }
    if (!std::binary_search(feImageShadowEntities.begin(), feImageShadowEntities.end(), entity)) {
      sliceEntities.push_back(entity);
    }
    if (entity == maskLast) {
      return sliceEntities;
    }
  }
  return {};
}

}  // namespace

void RendererDriver::syncFilterPreparationStats() {
  if (!securityStats_) {
    return;
  }
  securityStats_->filterPreparationAttempts = filterPreparationBudget_->attempts();
  securityStats_->preparedFilterGraphs = filterPreparationBudget_->graphs();
  securityStats_->preparedFilterNodes = filterPreparationBudget_->nodes();
  securityStats_->preparedFilterImageBytes = filterPreparationBudget_->imageBytes();
  securityStats_->preparedFilterMaterializationBytes =
      filterPreparationBudget_->materializationBytes();
  securityStats_->preparedFilterPayloadBytes = filterPreparationBudget_->payloadBytes();
  securityStats_->preparedFilterShadowEntities = filterPreparationBudget_->shadowEntities();
  securityStats_->filterPreparationRejected = filterPreparationBudget_->rejected();
}

RendererDriver::RendererDriver(
    RendererInterface& renderer, bool verbose, SecurityStats* securityStats,
    std::shared_ptr<components::StyleResourceBudget> externalUseStyleWork,
    ParseWarningSink* warningSink, StylePassScheduler scheduler)
    : renderer_(renderer),
      verbose_(verbose),
      textFrameCache_(std::make_unique<RendererDriverTextFrameCache>()),
      externalUseStyleWork_(externalUseStyleWork
                                ? std::move(externalUseStyleWork)
                                : std::make_shared<components::StyleResourceBudget>()),
      securityStats_(securityStats),
      warningSink_(warningSink),
      scheduler_(scheduler ? scheduler : renderer.preparationScheduler()) {
  if (RendererFilterPreparationBudget* shared = renderer_.filterPreparationBudget()) {
    filterPreparationBudget_ = shared;
  }
  if (RendererCssMaskRasterWorkBudget* shared = renderer_.cssMaskRasterWorkBudget()) {
    cssMaskRasterWorkBudget_ = shared;
  }
}

RendererDriver::~RendererDriver() = default;

/// Collects the warnings of one draw and gives them to the host's sink when it goes out of scope.
/// Create it before taking document access, so that a streaming consumer runs without that access.
class RendererDriver::DeferredWarnings {
public:
  explicit DeferredWarnings(RendererDriver& driver)
      : driver_(driver),
        hostSink_(driver.warningSink_),
        warnings_(hostSink_ ? hostSink_->remainingAllowance() : ParseWarningSink::Disabled()) {
    if (hostSink_) {
      driver_.warningSink_ = &warnings_;
    }
  }

  ~DeferredWarnings() {
    if (hostSink_) {
      driver_.warningSink_ = hostSink_;
      hostSink_->merge(std::move(warnings_));
    }
  }

  DeferredWarnings(const DeferredWarnings&) = delete;
  DeferredWarnings& operator=(const DeferredWarnings&) = delete;

private:
  RendererDriver& driver_;
  ParseWarningSink* hostSink_;
  ParseWarningSink warnings_;
};

void RendererDriver::resetOwnedSecurityBudgets() {
  if (filterPreparationBudget_ == &ownedFilterPreparationBudget_) {
    ownedFilterPreparationBudget_ = {};
    if (securityStats_) {
      *securityStats_ = {};
    }
  }
  if (clipGeometryCopyBudget_ == &ownedClipGeometryCopyBudget_) {
    ownedClipGeometryCopyBudget_.reset();
    if (securityStats_) {
      securityStats_->clipGeometryPathsPreflighted = 0;
      securityStats_->clipGeometryCopyRejected = false;
    }
  }
  if (cssMaskRasterWorkBudget_ == &ownedCssMaskRasterWorkBudget_) {
    ownedCssMaskRasterWorkBudget_.reset();
    if (securityStats_) {
      securityStats_->cssMaskRasterRejected = false;
    }
  }
}

void RendererDriver::draw(SVGDocument& document) {
  const DeferredWarnings deferredWarnings(*this);
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  if (document.threadingMode() == ThreadingMode::ConcurrentDom) {
    const ScopedFrameResourceScope resourceScope(renderer_);
    RenderSnapshot snapshot = captureRenderSnapshot(document);
    if (snapshot.fontPayloadLimitExceeded()) {
      // A bounded snapshot may omit fonts. Render directly while holding document access so
      // ordinary draw() remains complete even when the snapshot font budget rejects capture.
      std::optional<DocumentWriteAccess> access =
          acquireWriteAccessWithPrefetchedResources(document, {}, warningSink_);
      if (!access) {
        return;
      }
      const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(
          *externalUseStyleWork_, document.registry());
      prepareDocument(document);
      drawPreparedDocument(document);
      return;
    }
    draw(snapshot);
    return;
  }

  DocumentWriteAccess access = document.writeAccess();
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            document.registry());
  const ScopedTextPathMeasurementWorkEpoch textPathWorkEpoch(document.registry());

  prepareDocument(document);

  drawPreparedDocument(document);
}

namespace {

std::vector<std::string> CollectPendingExternalUseUrls(Registry& registry) {
  std::vector<std::string> urls;
  for (auto shadowView = registry.view<const components::ShadowTreeComponent>();
       const Entity entity : shadowView) {
    const auto& shadowTree = shadowView.get<const components::ShadowTreeComponent>(entity);
    if (const auto href = shadowTree.mainHref(); href && !shadowTree.mainTargetEntity(registry)) {
      const Reference ref(*href);
      if (ref.isExternal()) {
        urls.emplace_back(std::string_view(ref.documentUrl()));
      }
    }
  }
  return urls;
}

bool ReloadCachedStylesheetImports(Registry& registry,
                                   components::ResourceManagerContext& resourceManager,
                                   ParseWarningSink* warningSink) {
  ParseWarningSink importWarnings =
      warningSink != nullptr ? ParseWarningSink() : ParseWarningSink::Disabled();
  const bool importsReloaded = resourceManager.loadStylesheetImports(importWarnings);
  if (warningSink != nullptr) {
    warningSink->merge(std::move(importWarnings));
  }
  if (importsReloaded) {
    if (auto* renderState = registry.ctx().find<components::RenderTreeState>()) {
      renderState->requestFullStyleRecompute();
    }
    components::StyleSystem::discardComputedStyles(registry);
  }
  return importsReloaded;
}

components::ResourceManagerContext::PendingExternalFetches CollectReadyExternalBatch(
    Registry& registry, components::ResourceManagerContext& resourceManager,
    ParseWarningSink* fontWarnings) {
  components::StyleSystem::synchronizeDocumentFontFaces(registry);
  ParseWarningSink disabledFontSink = ParseWarningSink::Disabled();
  ParseWarningSink& targetFontSink = fontWarnings != nullptr ? *fontWarnings : disabledFontSink;
  const bool fontsReady = resourceManager.loadResourcesForFontQuery(
      targetFontSink, TextEngine::fontSourceCheck(registry));

  const std::vector<std::string> extraExternalUseUrls = CollectPendingExternalUseUrls(registry);
  std::vector<std::string_view> extraExternalUseViews;
  extraExternalUseViews.reserve(extraExternalUseUrls.size());
  for (const std::string& url : extraExternalUseUrls) {
    extraExternalUseViews.push_back(url);
  }
  return resourceManager.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/!fontsReady,
      extraExternalUseViews);
}

bool FetchAndCommitExternalBatch(
    SVGDocument& document, std::optional<DocumentWriteAccess>& access,
    const components::ResourceManagerContext::PendingExternalFetches& pending,
    const std::function<bool()>& shouldCancel) {
  access.reset();
  size_t attemptedCount = 0;
  auto fetched = components::ResourceManagerContext::fetchPendingExternalResources(
      pending, shouldCancel, &attemptedCount);
  const bool cancelled = shouldCancel && shouldCancel();
  access.emplace(document.writeAccess());
  if (auto* resourceManager =
          document.registry().ctx().find<components::ResourceManagerContext>()) {
    if (pending.attemptsReserved) {
      resourceManager->releaseUnusedFetchAttempts(
          pending.cacheGeneration, pending.urls.size() - attemptedCount, attemptedCount);
    }
    if (!cancelled) {
      resourceManager->commitFetchedExternalResources(pending.cacheGeneration, pending.urls,
                                                      std::move(fetched), pending.attemptsReserved);
    }
  }
  return !cancelled;
}

}  // namespace

components::ResourceManagerContext::PendingExternalFetches
RendererDriver::collectPendingExternalResources(SVGDocument& document,
                                                ParseWarningSink* warningSink,
                                                ParseWarningSink* fontWarnings) {
  Registry& registry = document.registry();
  auto* resourceManager = registry.ctx().find<components::ResourceManagerContext>();
  if (resourceManager == nullptr) {
    return {};
  }

  for (;;) {
    // Prefetch and install stylesheet @imports first so any @font-face rules inside imported
    // sheets are visible before we inspect font sources.
    auto pendingImports = resourceManager->collectPendingExternalFetches(
        /*includeImages=*/false, /*includeStylesheetImports=*/true, /*includeFonts=*/false);
    if (!pendingImports.urls.empty()) {
      return pendingImports;
    }
    if (ReloadCachedStylesheetImports(registry, *resourceManager, warningSink)) {
      continue;
    }
    return CollectReadyExternalBatch(registry, *resourceManager, fontWarnings);
  }
}

std::optional<DocumentWriteAccess> RendererDriver::acquireWriteAccessWithPrefetchedResources(
    SVGDocument& document, const std::function<bool()>& shouldCancel,
    ParseWarningSink* warningSink) {
  if (document.threadingMode() != ThreadingMode::ConcurrentDom ||
      document.handle()->currentThreadHasAccess()) {
    return document.writeAccess();
  }

  ParseWarningSink pendingFontWarnings =
      warningSink != nullptr ? ParseWarningSink() : ParseWarningSink::Disabled();
  for (;;) {
    if (shouldCancel && shouldCancel()) {
      return std::nullopt;
    }
    std::optional<DocumentWriteAccess> access(document.writeAccess());
    const auto pending =
        collectPendingExternalResources(document, warningSink, &pendingFontWarnings);
    if (pending.urls.empty()) {
      if (warningSink != nullptr) {
        warningSink->merge(std::move(pendingFontWarnings));
      }
      return access;
    }
    if (!FetchAndCommitExternalBatch(document, access, pending, shouldCancel)) {
      return std::nullopt;
    }
  }
}

void RendererDriver::draw(SVGDocument& document, const RenderViewport& viewport,
                          const Transform2d& surfaceFromCanvas) {
  const DeferredWarnings deferredWarnings(*this);
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  if (document.threadingMode() == ThreadingMode::ConcurrentDom) {
    const ScopedFrameResourceScope resourceScope(renderer_);
    RenderSnapshot snapshot;
    {
      std::optional<DocumentWriteAccess> access =
          acquireWriteAccessWithPrefetchedResources(document, {}, warningSink_);
      if (!access) {
        return;
      }
      const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(
          *externalUseStyleWork_, document.registry());

      prepareDocument(document);

      snapshot.setSourceRevision(document.handle()->revision());
      RenderSnapshotRecorder recorder(snapshot, renderer_);
      RendererDriver snapshotDriver(recorder, verbose_, nullptr, externalUseStyleWork_,
                                    warningSink_);
      snapshotDriver.preparedFilterImageDependencyObservations_ =
          preparedFilterImageDependencyObservations_;
      snapshotDriver.drawPreparedDocument(document, viewport, surfaceFromCanvas);
    }
    if (snapshot.fontPayloadLimitExceeded()) {
      std::optional<DocumentWriteAccess> access =
          acquireWriteAccessWithPrefetchedResources(document, {}, warningSink_);
      if (!access) {
        return;
      }
      const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(
          *externalUseStyleWork_, document.registry());
      prepareDocument(document);
      drawPreparedDocument(document, viewport, surfaceFromCanvas);
      return;
    }
    draw(snapshot);
    return;
  }

  DocumentWriteAccess access = document.writeAccess();
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            document.registry());

  prepareDocument(document);

  drawPreparedDocument(document, viewport, surfaceFromCanvas);
}

bool RendererDriver::drawInterruptibly(SVGDocument& document, const RenderViewport& viewport,
                                       const Transform2d& surfaceFromCanvas,
                                       const std::function<bool()>& shouldCancel,
                                       InterruptibleDrawTimings* timings) {
  const DeferredWarnings deferredWarnings(*this);
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  std::optional<DocumentWriteAccess> access =
      acquireWriteAccessWithPrefetchedResources(document, shouldCancel, warningSink_);
  if (!access) {
    return false;
  }
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            document.registry());
  components::ScopedFontResourceRender fontRenderScope(
      document.registry(),
      document.registry().ctx().get<components::SVGDocumentContext>().rootEntity);

  const auto prepareStart = std::chrono::steady_clock::now();
  const bool prepared = prepareDocumentInterruptibly(document, shouldCancel);
  if (timings != nullptr) {
    timings->prepareMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - prepareStart)
            .count();
    timings->drawMs = 0.0;
  }
  if (!prepared || (shouldCancel && shouldCancel())) {
    return false;
  }

  const std::vector<Entity> mainEntities = CollectMainEntities(document.registry());

  const auto drawStart = std::chrono::steady_clock::now();
  bool completed = true;
  if (mainEntities.empty()) {
    renderer_.beginFrame(viewport);
    syncFilterPreparationStats();
    // No rendered entities means the root itself is not rendered (`display: none`, a false
    // conditional processing attribute, or a zero width or height, which Donner does not render),
    // so there is no canvas background to paint.
    renderer_.endFrame();
    fontRenderScope.finish();
  } else {
    completed =
        drawEntityRangeInterruptibly(document.registry(), mainEntities.front(), mainEntities.back(),
                                     viewport, surfaceFromCanvas, shouldCancel);
    fontRenderScope.finish(completed);
  }
  if (timings != nullptr) {
    timings->drawMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - drawStart)
            .count();
  }
  return completed;
}

RenderSnapshot RendererDriver::captureRenderSnapshot(SVGDocument& document) {
  const DeferredWarnings deferredWarnings(*this);
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  const ScopedFrameResourceScope resourceScope(renderer_);
  RenderSnapshot snapshot;
  std::optional<DocumentWriteAccess> access =
      acquireWriteAccessWithPrefetchedResources(document, {}, warningSink_);
  if (!access) {
    return snapshot;
  }
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            document.registry());

  prepareDocument(document);

  snapshot.setSourceRevision(document.handle()->revision());

  RenderSnapshotRecorder recorder(snapshot, renderer_);
  RendererDriver snapshotDriver(recorder, verbose_, nullptr, externalUseStyleWork_, warningSink_);
  snapshotDriver.preparedFilterImageDependencyObservations_ =
      preparedFilterImageDependencyObservations_;
  snapshotDriver.drawPreparedDocument(document);
  return snapshot;
}

void RendererDriver::draw(const RenderSnapshot& snapshot) {
  snapshot.replay(renderer_);
  fontCollectionCache_.reset();
  activeFontSubDocuments_.reset();
  visitedFontSubDocuments_.reset();
  resetFrameEffectState();
}

void RendererDriver::drawPreparedDocument(SVGDocument& document) {
  renderingSize_ = document.canvasSize();
  RenderViewport viewport;
  viewport.size = Vector2d(renderingSize_.x, renderingSize_.y);
  viewport.devicePixelRatio = 1.0;
  drawPreparedDocument(document, viewport, Transform2d());
}

void RendererDriver::drawPreparedDocument(SVGDocument& document, const RenderViewport& viewport,
                                          const Transform2d& surfaceFromCanvas) {
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            document.registry());
  const ScopedTextPathMeasurementWorkEpoch textPathWorkEpoch(document.registry());
  textFrameCache_->clearFrame();
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  components::ScopedFontResourceRender fontRenderScope(
      document.registry(),
      document.registry().ctx().get<components::SVGDocumentContext>().rootEntity);
  resetOwnedSecurityBudgets();
  renderingSize_ = CheckedRenderingSize(viewport);
  surfaceFromCanvasTransform_ = surfaceFromCanvas;

  renderer_.beginFrame(viewport);
  syncFilterPreparationStats();

  // Snapshot the entities we intend to traverse BEFORE the filter-graph pre-pass, so that shadow
  // entities created by feImage pre-rendering don't get picked up by the main traversal view.
  // `beginFrame` must come first - some callers (notably the RendererDriver unit tests) populate
  // the render tree inside a `beginFrame` hook.
  //
  // Filter out OffscreenFeImage shadow instances: a prior render's feImage pre-pass leaves them in
  // the global RenderingInstanceComponent pool (the render-tree fast path skips a rebuild when
  // nothing is dirty), so without this filter the 2nd+ render of a document containing an feImage
  // fragment reference would draw the referenced fragment as if it were main content. See
  // `collectOffscreenFeImageShadowEntities`.
  const std::vector<Entity> mainEntities = CollectMainEntities(document.registry());

  // Pre-pass: resolve + pre-render feImage fragments, caching per-entity. Must run before the
  // main traverse so the main view doesn't observe the storage mutation that
  // `createFeImageShadowTree` performs (it emplaces new rendering instances and sorts the global
  // pool).
  prepareFilterGraphs(document.registry(), mainEntities);

  RenderingInstanceView view(document.registry(), mainEntities);
  traverse(view, document.registry());
  renderer_.endFrame();
  fontRenderScope.finish(true);
  surfaceFromCanvasTransform_ = Transform2d();
  fontCollectionCache_.reset();
  activeFontSubDocuments_.reset();
  visitedFontSubDocuments_.reset();
  resetFrameEffectState();
}

void RendererDriver::drawEntityRange(Registry& registry, Entity firstEntity, Entity lastEntity,
                                     const RenderViewport& viewport,
                                     const Transform2d& surfaceFromCanvas) {
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            registry);
  const ScopedTextPathMeasurementWorkEpoch textPathWorkEpoch(registry);
  textFrameCache_->clearFrame();
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  components::ScopedFontResourceRender fontRenderScope(registry);
  resetOwnedSecurityBudgets();
  renderingSize_ = CheckedRenderingSize(viewport);
  surfaceFromCanvasTransform_ = surfaceFromCanvas;

  renderer_.beginFrame(viewport);
  syncFilterPreparationStats();
  (void)drawPreparedEntityRange(registry, firstEntity, lastEntity, {});
  renderer_.endFrame();
  fontRenderScope.finish(true);
  surfaceFromCanvasTransform_ = Transform2d();
  fontCollectionCache_.reset();
  activeFontSubDocuments_.reset();
  visitedFontSubDocuments_.reset();
  resetFrameEffectState();
}

bool RendererDriver::drawEntityRangeInterruptibly(Registry& registry, Entity firstEntity,
                                                  Entity lastEntity, const RenderViewport& viewport,
                                                  const Transform2d& surfaceFromCanvas,
                                                  const std::function<bool()>& shouldCancel) {
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            registry);
  const ScopedTextPathMeasurementWorkEpoch textPathWorkEpoch(registry);
  textFrameCache_->clearFrame();
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  components::ScopedFontResourceRender fontRenderScope(registry);
  resetOwnedSecurityBudgets();
  renderingSize_ = CheckedRenderingSize(viewport);
  surfaceFromCanvasTransform_ = surfaceFromCanvas;

  renderer_.beginFrame(viewport);
  syncFilterPreparationStats();
  allowDamageMaskElisionInRange_ = damageMaskElisionEnabled_ && viewport.devicePixelRatio == 1.0 &&
                                   renderer_.supportsTextureSnapshotCompositing();
  const bool completed = drawPreparedEntityRange(registry, firstEntity, lastEntity, shouldCancel);
  allowDamageMaskElisionInRange_ = false;
  renderer_.endFrame();
  fontRenderScope.finish(completed);
  surfaceFromCanvasTransform_ = Transform2d();
  fontCollectionCache_.reset();
  activeFontSubDocuments_.reset();
  visitedFontSubDocuments_.reset();
  resetFrameEffectState();
  return completed;
}

void RendererDriver::drawDocumentIntoCurrentFrame(SVGDocument& document,
                                                  const RenderViewport& viewport,
                                                  const Transform2d& surfaceFromCanvas) {
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            document.registry());
  const ScopedTextPathMeasurementWorkEpoch textPathWorkEpoch(document.registry());
  // Atlas tiles never print: without a host sink their warnings are discarded even when verbose.
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(
      document, verbose_, warningSink_ != nullptr ? *warningSink_ : disabledSink, scheduler_);

  const std::vector<Entity> mainEntities = CollectMainEntities(document.registry());

  // A root that is not rendered has no box and no canvas background; see drawInterruptibly.
  if (mainEntities.empty()) {
    return;
  }

  drawEntityRangeIntoCurrentFrame(document.registry(), mainEntities.front(), mainEntities.back(),
                                  viewport, surfaceFromCanvas);
}

void RendererDriver::drawEntityRangeIntoCurrentFrame(Registry& registry, Entity firstEntity,
                                                     Entity lastEntity,
                                                     const RenderViewport& viewport,
                                                     const Transform2d& surfaceFromCanvas) {
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            registry);
  const ScopedTextPathMeasurementWorkEpoch textPathWorkEpoch(registry);
  textFrameCache_->clearFrame();
  components::ScopedFontResourceRender fontRenderScope(registry);
  renderingSize_ = CheckedRenderingSize(viewport);
  surfaceFromCanvasTransform_ = surfaceFromCanvas;

  (void)drawPreparedEntityRange(registry, firstEntity, lastEntity, {});
  fontRenderScope.finish(true);
  surfaceFromCanvasTransform_ = Transform2d();
  fontCollectionCache_.reset();
  activeFontSubDocuments_.reset();
  visitedFontSubDocuments_.reset();
  resetFrameEffectState();
}

bool RendererDriver::drawEntityRangeIntoCurrentFrameInterruptibly(
    Registry& registry, Entity firstEntity, Entity lastEntity, const RenderViewport& viewport,
    const Transform2d& surfaceFromCanvas, const Box2d& cullingBounds,
    const std::function<bool()>& shouldCancel) {
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            registry);
  const ScopedTextPathMeasurementWorkEpoch textPathWorkEpoch(registry);
  textFrameCache_->clearFrame();
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  components::ScopedFontResourceRender fontRenderScope(registry);
  resetOwnedSecurityBudgets();
  renderingSize_ = CheckedRenderingSize(viewport);
  surfaceFromCanvasTransform_ = surfaceFromCanvas;
  const std::optional<Box2d> savedCullingBounds = std::exchange(cullingBounds_, cullingBounds);

  syncFilterPreparationStats();
  allowDamageMaskElisionInRange_ = damageMaskElisionEnabled_ && viewport.devicePixelRatio == 1.0 &&
                                   renderer_.supportsTextureSnapshotCompositing();
  const bool completed = drawPreparedEntityRange(registry, firstEntity, lastEntity, shouldCancel);
  allowDamageMaskElisionInRange_ = false;
  cullingBounds_ = savedCullingBounds;
  fontRenderScope.finish(completed);
  surfaceFromCanvasTransform_ = Transform2d();
  fontCollectionCache_.reset();
  activeFontSubDocuments_.reset();
  visitedFontSubDocuments_.reset();
  resetFrameEffectState();
  return completed;
}

bool RendererDriver::drawUnderEntityMaskIntoCurrentFrame(Registry& registry, Entity maskedEntity,
                                                         const RenderViewport& viewport,
                                                         const Transform2d& surfaceFromCanvas,
                                                         const std::function<bool()>& drawContent) {
  const auto* maskedInstance =
      registry.try_get<components::RenderingInstanceComponent>(maskedEntity);
  if (maskedInstance == nullptr || !maskedInstance->mask.has_value() ||
      !maskedInstance->mask->valid() || !maskedInstance->mask->subtreeInfo.has_value()) {
    return false;
  }
  const std::vector<Entity> sliceEntities = CollectMaskReplaySlice(
      registry, maskedEntity, maskedInstance->mask->subtreeInfo->firstRenderedEntity,
      maskedInstance->mask->subtreeInfo->lastRenderedEntity);
  if (sliceEntities.empty() || sliceEntities.front() != maskedEntity) {
    return false;
  }

  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            registry);
  const ScopedTextPathMeasurementWorkEpoch textPathWorkEpoch(registry);
  textFrameCache_->clearFrame();
  components::ScopedFontResourceRender fontRenderScope(registry);
  renderingSize_ = CheckedRenderingSize(viewport);
  surfaceFromCanvasTransform_ = surfaceFromCanvas;
  // Filter preparation can reorder `RenderingInstanceComponent` storage, so the instance is
  // looked up again afterwards.
  prepareFilterGraphs(registry, sliceEntities);
  const auto& instance = registry.get<components::RenderingInstanceComponent>(maskedEntity);

  RenderingInstanceView view(registry, sliceEntities);
  view.advance();
  renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);
  const int maskDepth = renderMask(view, registry, instance, *instance.mask);
  bool drawn = false;
  if (maskDepth > 0) {
    renderer_.setTransform(Transform2d());
    drawn = drawContent();
    for (int i = 0; i < maskDepth; ++i) {
      renderer_.popMask();
    }
  }

  fontRenderScope.finish(true);
  surfaceFromCanvasTransform_ = Transform2d();
  fontCollectionCache_.reset();
  activeFontSubDocuments_.reset();
  visitedFontSubDocuments_.reset();
  resetFrameEffectState();
  return drawn;
}

namespace {

bool IsDocumentRoot(Registry& registry, const components::RenderingInstanceComponent& instance) {
  return instance.styleHandle(registry).entity() ==
         registry.ctx().get<components::SVGDocumentContext>().rootEntity;
}

}  // namespace

bool RendererDriver::pushViewportClip(Registry& registry,
                                      const components::RenderingInstanceComponent& instance) {
  if (!instance.clipRect.has_value() || IsDocumentRoot(registry, instance)) {
    return false;
  }
  ResolvedClip viewportClip;
  viewportClip.clipRect = instance.clipRect;
  renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);
  renderer_.pushClip(viewportClip);
  return true;
}

ResolvedClip RendererDriver::resolveElementClip(
    const components::RenderingInstanceComponent& instance,
    const components::ComputedStyleComponent& style, Registry& registry) {
  ResolvedClip clip =
      toResolvedClip(instance, style, registry, *clipGeometryCopyBudget_, securityStats_);
  applyExternalUseClipBounds(clip, registry, instance);
  if (!IsDocumentRoot(registry, instance)) {
    clip.clipRect = std::nullopt;
  }
  return clip;
}

void RendererDriver::popEndedSubtrees(std::vector<DeferredPop>& markers, Entity entity) {
  while (!markers.empty() && markers.back().lastEntity == entity) {
    const DeferredPop& deferred = markers.back();
    if (deferred.hasViewportClip) {
      renderer_.popClip();
    }
    popFilterStages(deferred.filterLayerCount);
    if (deferred.hasEntityClip) {
      renderer_.popClip();
    }
    for (int mi = 0; mi < deferred.maskDepth; ++mi) {
      renderer_.popMask();
    }
    if (deferred.hasIsolatedLayer) {
      renderer_.popIsolatedLayer();
    }
    markers.pop_back();
  }
}

bool RendererDriver::hasOpenFilterLayer(const std::vector<DeferredPop>& markers) const {
  return insideEnclosingFilterLayer_ ||
         std::any_of(markers.begin(), markers.end(),
                     [](const DeferredPop& marker) { return marker.filterLayerCount != 0; });
}

bool RendererDriver::cullsSurfaceBox(const Box2d& surfaceBox) const {
  const Transform2d rasterFromSurface = Transform2d::Scale(rasterFromSurfaceScale_);
  return ShouldCullDeviceBox(rasterFromSurface.transformBox(surfaceBox),
                             rasterFromSurface.transformBox(cullingSurfaceBounds()));
}

bool RendererDriver::shouldCullEarlyLeaf(Registry& registry,
                                         const components::RenderingInstanceComponent& instance,
                                         const components::ComputedStyleComponent& style,
                                         const std::vector<DeferredPop>& markers) const {
  if (!earlyLeafViewportCulling_ || !IsPlainVisibleLeaf(instance) ||
      !HasNeutralLeafCompositing(style) || hasOpenFilterLayer(markers)) {
    return false;
  }
  const auto bounds = DeviceDrawableBoundsWithStroke(
      registry, instance, components::ShapeSystem::geometryHandle(instance.styleHandle(registry)),
      style, ShapeNonScalingStrokeMode(instance, style), instance.worldFromEntityTransform,
      surfaceFromCanvasTransform_);
  return bounds.has_value() && cullsSurfaceBox(*bounds);
}

namespace {

/// The `preserveAspectRatio` of a sized element, or the default when it has none.
PreserveAspectRatio ElementPreserveAspectRatio(const EntityHandle& data) {
  return components::PresentedPreserveAspectRatio(*data.registry(), data.entity());
}

}  // namespace

void RendererDriver::drawElementContent(RenderingInstanceView& view, Registry& registry,
                                        const components::RenderingInstanceComponent& instance,
                                        Entity entity,
                                        const components::ComputedStyleComponent& style,
                                        const PaintParams& paint,
                                        const std::function<bool()>& shouldCancel) {
  const EntityHandle data = instance.dataHandle(registry);
  if (const auto* path = components::ShapeSystem::geometryHandle(instance.styleHandle(registry))
                             .try_get<components::ComputedPathComponent>()) {
    drawPathWithPaintOrder(view, registry, instance, *path, style, paint,
                           instance.worldFromEntityTransform * surfaceFromCanvasTransform_);
  } else if (const Entity textRootEntity = InstanceTextRootEntity(registry, instance);
             textRootEntity != entt::null) {
    DrawInstanceText(renderer_, registry, instance, entity, textRootEntity, style, paint,
                     *textFrameCache_, textPreparationStats_, shouldCancel);
  } else if (const auto* svgImage = data.try_get<components::LoadedSVGImageComponent>()) {
    drawElementSvgImage(registry, instance, entity, *svgImage);
  } else if (const auto* externalUse = data.try_get<components::ExternalUseComponent>()) {
    // External SVG sub-document referenced by <use>.
    if (externalUse->subDocument) {
      SVGDocument subDoc = SVGDocument::CreateFromHandle(externalUse->subDocument);
      drawExternalUse(subDoc, externalUse->fragment, instance, style, registry, entity);
    }
  } else if (const auto* image = data.try_get<components::LoadedImageComponent>()) {
    drawElementImage(registry, instance, entity, style, *image);
  } else {
    drawRenderTarget(registry, instance, entity, style);
  }
}

void RendererDriver::drawElementSvgImage(Registry& registry,
                                         const components::RenderingInstanceComponent& instance,
                                         Entity entity,
                                         const components::LoadedSVGImageComponent& svgImage) {
  // SVG sub-document referenced by <image>.
  if (!svgImage.subDocument) {
    return;
  }
  const EntityHandle data = instance.dataHandle(registry);
  const auto* sizedElement = ResolveInstanceSizedElement(registry, entity, instance);
  if (verbose_) {
    std::cout << "[svg-image] sizedElement=" << (sizedElement != nullptr);
    if (sizedElement) {
      std::cout << " bounds=" << sizedElement->bounds;
    }
    std::cout << "\n";
  }
  if (sizedElement != nullptr) {
    SVGDocument subDoc = SVGDocument::CreateFromHandle(svgImage.subDocument);
    drawSubDocument(subDoc, sizedElement->bounds, ElementPreserveAspectRatio(data),
                    instance.worldFromEntityTransform * surfaceFromCanvasTransform_, registry,
                    entity);
  }
}

void RendererDriver::drawElementImage(Registry& registry,
                                      const components::RenderingInstanceComponent& instance,
                                      Entity entity,
                                      const components::ComputedStyleComponent& style,
                                      const components::LoadedImageComponent& image) {
  const std::optional<ImageParams> imageParams =
      toImageParams(instance, entity, style, image, registry);
  if (!imageParams.has_value()) {
    return;
  }
  const EntityHandle data = instance.dataHandle(registry);
  const auto* sizedElement = ResolveInstanceSizedElement(registry, entity, instance);
  if (sizedElement == nullptr) {
    renderer_.drawImage(*image.image, *imageParams);
    return;
  }
  // The image is placed in, and clipped to, its viewport.
  ResolvedClip imageClip;
  imageClip.clipRect = sizedElement->bounds;
  renderer_.pushClip(imageClip);
  renderer_.pushTransform(ElementPreserveAspectRatio(data).elementContentFromViewBoxTransform(
      sizedElement->bounds, imageParams->targetRect));
  renderer_.drawImage(*image.image, *imageParams);
  renderer_.popTransform();
  renderer_.popClip();
}

bool RendererDriver::pushRangeEntityIsolatedLayer(Entity entity,
                                                  const components::ComputedStyleComponent& style,
                                                  bool filterHidesElement) {
  const double opacity = filterHidesElement ? 0.0 : style.properties()->opacity.get().value();
  const MixBlendMode blendMode = style.properties()->mixBlendMode.get().value();
  const Isolation isolation = style.properties()->isolation.get().value();
  if (entity == deferredRootOpacityEntity_ && !filterHidesElement &&
      blendMode == MixBlendMode::Normal && opacity > 0.0 && opacity < 1.0) {
    deferredRootOpacity_ = opacity;
    return false;
  }
  if (opacity < 1.0 || blendMode != MixBlendMode::Normal || isolation == Isolation::Isolate) {
    renderer_.pushIsolatedLayer(opacity, blendMode);
    return true;
  }
  return false;
}

namespace {

/// Latches one cancellation observation so nested glyph work and the outer traversal agree.
class RangeCancellation {
public:
  explicit RangeCancellation(const std::function<bool()>& callback) : callback_(callback) {}

  /// Poll the caller once while work remains, returning true after cancellation is latched.
  bool poll() {
    if (completed_ && callback_ && callback_()) {
      completed_ = false;
    }
    return !completed_;
  }

  bool& completedState() { return completed_; }

  /// Predicate borrowed by nested text preparation for this traversal only.
  std::function<bool()> nestedPredicate() {
    if (!callback_) {
      return {};
    }
    return [this] { return poll(); };
  }

private:
  const std::function<bool()>& callback_;
  bool completed_ = true;
};

}  // namespace

bool RendererDriver::drawPreparedEntityRange(Registry& registry, Entity firstEntity,
                                             Entity lastEntity,
                                             const std::function<bool()>& shouldCancel) {
  deferredRootOpacity_ = 1.0;
  RangeCancellation cancellation(shouldCancel);
  const auto cancelled = [&] { return cancellation.poll(); };
  if (cancelled()) {
    return false;
  }
  const bool ownsCacheWrites = beginPreparedFilterImageCacheWrites();
  // Snapshot the entity slice [firstEntity, lastEntity] and pre-resolve filter graphs before the
  // main traversal, for the same reason as `draw()`: `preRenderFeImageFragments` mutates
  // `RenderingInstanceComponent` storage (emplace + sort inside `createFeImageShadowTree`), which
  // would invalidate a live-iterating view. Also filter out OffscreenFeImage shadow instances
  // left in the pool by a prior render's feImage pre-pass (see
  // `collectOffscreenFeImageShadowEntities` + `draw()`); they are offscreen-only and must not be
  // drawn as main content on a re-render (e.g. an editor partial re-draw).
  const std::vector<Entity> rangeEntities =
      CollectMainEntities(registry, std::pair(firstEntity, lastEntity));

  prepareFilterGraphs(registry, rangeEntities);

  if (cancelled()) {
    finishPreparedFilterImageCacheWrites(/*commit=*/false, ownsCacheWrites);
    return false;
  }

  RenderingInstanceView view(registry, rangeEntities);

  // Advance to the first entity.
  while (!view.done() && view.currentEntity() != firstEntity) {
    view.advance();
  }

  // Traverse from first to last (inclusive).
  const int lastDrawOrder = DrawOrderOrLast(registry, lastEntity);
  bool reachedLast = false;
  bool& completed = cancellation.completedState();
  // A nested glyph can observe a one-shot cancellation even on the last entity. Latch the
  // result and let this iteration balance its layers before leaving the traversal.
  std::function<bool()> cancelText = cancellation.nestedPredicate();
  const std::function<bool()>* const savedCancelPoll = activeCancelPoll_;
  activeCancelPoll_ = &cancelText;
  struct ScopedRestoreCancelPoll {
    const std::function<bool()>*& slot;
    const std::function<bool()>* previous;
    ~ScopedRestoreCancelPoll() { slot = previous; }
  } restoreCancelPoll{activeCancelPoll_, savedCancelPoll};
  while (completed && RangeDrawContinues(view, reachedLast, lastDrawOrder)) {
    if (cancelled()) {
      break;
    }
    reachedLast = (view.currentEntity() == lastEntity);

    const components::RenderingInstanceComponent& instance = view.get();
    const Entity entity = view.currentEntity();
    view.advance();

    const auto& style = instance.styleHandle(registry).get<components::ComputedStyleComponent>();
    if (!style.properties()) {
      popEndedSubtrees(subtreeMarkers_, entity);
      continue;
    }

    if (shouldCullEarlyLeaf(registry, instance, style, subtreeMarkers_)) {
      components::ScopedFontResourceRender::recordDraw(registry, entity, /*culled=*/true);
      popEndedSubtrees(subtreeMarkers_, entity);
      continue;
    }

    // `Transform2d::operator*` is left-first: `A * B` means "apply A,
    // then B". The entity's coords need to go local → world via
    // worldFromEntityTransform, then world → tight-bitmap via
    // surfaceFromCanvasTransform_ (which is `Translate(-topLeft)` for
    // tight-bounded segments). Had this swapped; worked when
    // surfaceFromCanvasTransform_ was identity (non-tight) and for
    // pure-translation element transforms (translations commute) but
    // silently pushed rotated paths off the tight bitmap entirely -
    // regression guarded by TightBoundsRotatedEllipseWithRotatingGradient.
    renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);

    const auto* filterStages = preparedFilterStagesFor(entity);
    const std::size_t filterLayerCount = filterStages ? filterStages->size() : 0;
    const bool filterHidesElement = instance.resolvedFilter.has_value() && !filterStages;
    const bool hasIsolatedLayer = pushRangeEntityIsolatedLayer(entity, style, filterHidesElement);

    int maskDepth = 0;

    if (instance.mask.has_value() && instance.mask->valid()) {
      maskDepth = renderRangeMask(view, registry, instance, style, entity, firstEntity, lastEntity);
    }

    const ResolvedClip entityClip = resolveElementClip(instance, style, registry);
    // Mask is handled separately from clip - access it directly from instance.
    const bool hasEntityClip = !entityClip.empty();
    if (hasEntityClip) {
      renderer_.pushClip(entityClip);
    }

    const bool drawsElement = instance.visible && !filterHidesElement;
    renderPaintPatterns(view, registry, instance, drawsElement);

    PaintParams paint = toPaintParams(registry, instance, style);
    applyDrawTimeContextRemaps(paint, instance);
    renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);
    renderer_.setPaint(paint);

    paintRootGroupBackground(registry, entity, instance, paint, filterHidesElement,
                             /*belowFilter=*/true);
    pushFilterStages(entity, static_cast<std::uint32_t>(hasIsolatedLayer) +
                                 static_cast<std::uint32_t>(maskDepth));
    paintRootGroupBackground(registry, entity, instance, paint, filterHidesElement,
                             /*belowFilter=*/false);
    const bool hasViewportClip = pushViewportClip(registry, instance);

    skipUndrawnMarkerContent(view, registry, instance, filterHidesElement, /*cullDraw=*/false);
    if (drawsElement) {
      drawElementContent(view, registry, instance, entity, style, paint, cancelText);
    }

    if (HasPendingSubtree(view, registry, instance)) {
      DeferredPop deferred;
      deferred.lastEntity = instance.subtreeInfo->lastRenderedEntity;
      deferred.hasViewportClip = hasViewportClip;
      deferred.hasIsolatedLayer = hasIsolatedLayer;
      deferred.filterLayerCount = filterLayerCount;
      deferred.hasEntityClip = hasEntityClip;
      deferred.maskDepth = maskDepth;
      subtreeMarkers_.push_back(deferred);
    } else {
      if (hasViewportClip) {
        renderer_.popClip();
      }
      popFilterStages(filterLayerCount);
      if (hasEntityClip) {
        renderer_.popClip();
      }
      for (int mi = 0; mi < maskDepth; ++mi) {
        renderer_.popMask();
      }
      if (hasIsolatedLayer) {
        renderer_.popIsolatedLayer();
      }
    }

    popEndedSubtrees(subtreeMarkers_, entity);
  }

  // Pop any remaining deferred layers (handles the case where lastEntity is
  // a subtree root whose deferred pop hasn't fired yet).
  while (!subtreeMarkers_.empty()) {
    const DeferredPop& deferred = subtreeMarkers_.back();
    if (deferred.hasViewportClip) {
      renderer_.popClip();
    }
    popFilterStages(deferred.filterLayerCount);
    if (deferred.hasEntityClip) {
      renderer_.popClip();
    }
    for (int mi = 0; mi < deferred.maskDepth; ++mi) {
      renderer_.popMask();
    }
    if (deferred.hasIsolatedLayer) {
      renderer_.popIsolatedLayer();
    }
    subtreeMarkers_.pop_back();
  }
  finishPreparedFilterImageCacheWrites(completed, ownsCacheWrites);
  return completed;
}

namespace {

struct RangeBoundContribution {
  bool unknown = false;
  std::optional<Box2d> bounds;
  std::optional<Entity> consumedSubtreeEnd;
};

bool TraceRangeBounds() {
  static const bool enabled = std::getenv("DONNER_TRACE_BOUNDS") != nullptr;
  return enabled;
}

void TraceBoundReason(Entity entity, const char* reason) {
  if (TraceRangeBounds()) {
    std::fprintf(stderr, "[bounds] entity=%u %s → BAIL\n", static_cast<unsigned>(entity), reason);
  }
}

void TraceBoundBox(Entity entity, const char* kind, const Box2d& box) {
  if (TraceRangeBounds()) {
    std::fprintf(stderr, "[bounds] entity=%u %s box=(%.1f,%.1f → %.1f,%.1f)\n",
                 static_cast<unsigned>(entity), kind, box.topLeft.x, box.topLeft.y,
                 box.bottomRight.x, box.bottomRight.y);
  }
}

std::vector<Entity> CollectMainPaintRange(Registry& registry, Entity firstEntity,
                                          Entity lastEntity) {
  // feImage shadow instances are offscreen-only even when interleaved in this storage.
  const std::vector<Entity> shadows = collectOffscreenFeImageShadowEntities(registry);
  std::vector<Entity> entities;
  RenderingInstanceView view(registry);
  while (!view.done() && view.currentEntity() != firstEntity) {
    view.advance();
  }
  bool reachedLast = false;
  while (!view.done() && !reachedLast) {
    reachedLast = view.currentEntity() == lastEntity;
    if (!std::binary_search(shadows.begin(), shadows.end(), view.currentEntity())) {
      entities.push_back(view.currentEntity());
    }
    view.advance();
  }
  return entities;
}

bool SkipBoundedSubtree(RenderingInstanceView& view, Entity subtreeEnd, Entity rangeEnd) {
  bool skippedRangeEnd = false;
  while (!view.done() && view.currentEntity() != subtreeEnd) {
    skippedRangeEnd = skippedRangeEnd || view.currentEntity() == rangeEnd;
    view.advance();
  }
  if (!view.done()) {
    skippedRangeEnd = skippedRangeEnd || view.currentEntity() == rangeEnd;
    view.advance();
  }
  return skippedRangeEnd;
}

/// What a range bounds scan needs beyond the render tree itself.
struct RangeBoundsContext {
  /// Whether a masked element may be bounded by its unmasked content.
  bool allowMaskSuperset = false;
  /// The object bounding box a filtered element's region resolves against, when it needs one.
  /// Without it a filtered element cannot be bounded.
  std::function<std::optional<Box2d>(Entity, const components::RenderingInstanceComponent&)>
      filterObjectBounds;
  /// Whether the bounds must stay valid when the whole range is later drawn at another scale. A
  /// stroke whose width does not scale with its geometry then cannot be bounded.
  bool scaleInvariant = false;
};

RangeBoundContribution BoundFilteredEntity(Registry& registry, Entity entity,
                                           const components::RenderingInstanceComponent& instance,
                                           const Transform2d& finalTransform,
                                           const RangeBoundsContext& context) {
  if (const auto* reference = std::get_if<ResolvedReference>(&*instance.resolvedFilter);
      reference != nullptr && !registry.all_of<components::ComputedFilterComponent>(*reference)) {
    RangeBoundContribution hidden;
    if (instance.subtreeInfo && entity != instance.subtreeInfo->lastRenderedEntity) {
      hidden.consumedSubtreeEnd = instance.subtreeInfo->lastRenderedEntity;
    }
    return hidden;
  }
  if (!context.filterObjectBounds) {
    TraceBoundReason(entity, "filter (no object bounds source)");
    return {.unknown = true};
  }
  const std::optional<Box2d> local = computeFilterRegion(
      registry, *instance.resolvedFilter, instance, context.filterObjectBounds(entity, instance));
  if (!local) {
    TraceBoundReason(entity, "filter (no region)");
    return {.unknown = true};
  }
  const Box2d canvas = finalTransform.transformBox(*local);
  TraceBoundBox(entity, "filter", canvas);
  RangeBoundContribution result{.bounds = canvas};
  if (instance.subtreeInfo && entity != instance.subtreeInfo->lastRenderedEntity) {
    result.consumedSubtreeEnd = instance.subtreeInfo->lastRenderedEntity;
  }
  return result;
}

RangeBoundContribution BoundPathEntity(Registry& registry, Entity entity,
                                       const components::RenderingInstanceComponent& instance,
                                       const components::ComputedStyleComponent& style,
                                       const Transform2d& surfaceFromCanvas,
                                       const components::ComputedPathComponent& path,
                                       bool scaleInvariant) {
  // Marker geometry can extend beyond the path and is not bounded here.
  if (instance.markerStart || instance.markerMid || instance.markerEnd) {
    TraceBoundReason(entity, "marker");
    return {.unknown = true};
  }
  const NonScalingStrokeMode strokeMode = ShapeNonScalingStrokeMode(instance, style);
  if (scaleInvariant && strokeMode != NonScalingStrokeMode::Scaling &&
      components::HasPaint(instance.resolvedStroke)) {
    TraceBoundReason(entity, "non-scaling stroke");
    return {.unknown = true};
  }
  // The same stroke reach the viewport cull uses: square caps, miter-like joins and host-space
  // widths all reach past half the stroke width.
  const std::optional<Box2d> canvas = StrokedDeviceBox(
      path.localBounds(), style, instance.resolvedStroke,
      style.properties() ? ResolvedStrokeWidth(registry, instance, *style.properties()) : 0.0,
      strokeMode, instance.worldFromEntityTransform, surfaceFromCanvas);
  if (!canvas.has_value()) {
    return {.unknown = true};
  }
  TraceBoundBox(entity, "path/shape", *canvas);
  return {.bounds = *canvas};
}

/// The rectangle that the frame bound to the `foreignObject` element \p data fills, mapped to the
/// render surface by \p finalTransform.
RangeBoundContribution BoundRenderTarget(Entity entity, const EntityHandle& data,
                                         const Transform2d& finalTransform) {
  const auto* sizedElement =
      data.registry()->try_get<components::ComputedSizedElementComponent>(entity);
  if (sizedElement == nullptr) {
    sizedElement = data.try_get<components::ComputedSizedElementComponent>();
  }
  if (sizedElement == nullptr) {
    TraceBoundReason(entity, "render target without layout");
    return {.unknown = true};
  }
  const Box2d box = finalTransform.transformBox(sizedElement->bounds);
  TraceBoundBox(entity, "render target", box);
  return {.bounds = box};
}

/// The kind of content \p data draws that the bound scan does not model, or null: text, an image,
/// or external `<use>` content, which is drawn from its sub-document and so not visited here.
const char* UnmodeledContentKind(Registry& registry,
                                 const components::RenderingInstanceComponent& instance,
                                 const EntityHandle& data) {
  if (InstanceTextRootEntity(registry, instance) != entt::null) {
    return "text";
  }
  if (data.try_get<components::LoadedSVGImageComponent>()) {
    return "svg image";
  }
  if (data.try_get<components::LoadedImageComponent>()) {
    return "image";
  }
  if (data.try_get<components::ExternalUseComponent>()) {
    return "external use";
  }
  return nullptr;
}

RangeBoundContribution BoundVisibleEntity(Registry& registry, Entity entity,
                                          const components::RenderingInstanceComponent& instance,
                                          const components::ComputedStyleComponent& style,
                                          const Transform2d& surfaceFromCanvas,
                                          const RangeBoundsContext& context) {
  // Transform2d composes left-first: entity-local → canvas → render surface.
  const Transform2d finalTransform = instance.worldFromEntityTransform * surfaceFromCanvas;
  if (instance.resolvedFilter) {
    return BoundFilteredEntity(registry, entity, instance, finalTransform, context);
  }
  if (instance.mask && instance.mask->valid() && !context.allowMaskSuperset) {
    TraceBoundReason(entity, "mask");
    return {.unknown = true};
  }
  const EntityHandle data = instance.dataHandle(registry);
  if (const auto* path = components::ShapeSystem::geometryHandle(instance.styleHandle(registry))
                             .try_get<components::ComputedPathComponent>()) {
    return BoundPathEntity(registry, entity, instance, style, surfaceFromCanvas, *path,
                           context.scaleInvariant);
  }
  if (const char* reason = UnmodeledContentKind(registry, instance, data)) {
    TraceBoundReason(entity, reason);
    return {.unknown = true};
  }
  if (data.all_of<components::RenderTargetComponent>()) {
    return BoundRenderTarget(entity, data, finalTransform);
  }
  // Every remaining entity (containers, unresolved <use>, zero-sized shapes without a computed
  // path, unloaded <image>, etc.) draws nothing in `drawElementContent`.
  return {};
}

bool IsPaintedBoundsCandidate(const components::RenderingInstanceComponent& instance,
                              const components::ComputedStyleComponent& style) {
  return style.properties() && instance.visible &&
         style.properties()->display.get().value() != Display::None;
}

void AddRangeBound(std::optional<Box2d>& accumulated, const Box2d& box) {
  if (accumulated) {
    accumulated->addBox(box);
  } else {
    accumulated = box;
  }
}

struct ScannedRangeBounds {
  std::optional<Box2d> bounds;
  bool unknown = false;
};

ScannedRangeBounds ScanRangeBounds(Registry& registry, RenderingInstanceView& view,
                                   Entity lastEntity, const Transform2d& surfaceFromCanvas,
                                   const RangeBoundsContext& context) {
  std::optional<Box2d> accumulated;
  bool reachedLast = false;
  while (!view.done() && !reachedLast) {
    const Entity entity = view.currentEntity();
    reachedLast = entity == lastEntity;
    const components::RenderingInstanceComponent& instance = view.get();
    view.advance();
    const auto& style = instance.styleHandle(registry).get<components::ComputedStyleComponent>();
    if (!IsPaintedBoundsCandidate(instance, style)) {
      continue;
    }
    const RangeBoundContribution bound =
        BoundVisibleEntity(registry, entity, instance, style, surfaceFromCanvas, context);
    if (bound.unknown) {
      return {.bounds = std::nullopt, .unknown = true};
    }
    if (bound.bounds) {
      AddRangeBound(accumulated, *bound.bounds);
    }
    if (bound.consumedSubtreeEnd) {
      reachedLast = reachedLast || SkipBoundedSubtree(view, *bound.consumedSubtreeEnd, lastEntity);
    }
  }
  return {.bounds = accumulated, .unknown = false};
}

std::optional<Box2d> FinalizeRangeBounds(std::optional<Box2d> accumulated,
                                         const Vector2d& canvasSize, bool clipToCanvas) {
  if (!accumulated || !clipToCanvas) {
    return accumulated;
  }
  const Box2d canvasRect(Vector2d::Zero(), canvasSize);
  const Vector2d topLeft(std::max(accumulated->topLeft.x, canvasRect.topLeft.x),
                         std::max(accumulated->topLeft.y, canvasRect.topLeft.y));
  const Vector2d bottomRight(std::min(accumulated->bottomRight.x, canvasRect.bottomRight.x),
                             std::min(accumulated->bottomRight.y, canvasRect.bottomRight.y));
  if (topLeft.x >= bottomRight.x || topLeft.y >= bottomRight.y) {
    return std::nullopt;
  }
  if (TraceRangeBounds()) {
    std::fprintf(stderr, "[bounds] ---> final: (%.1f,%.1f → %.1f,%.1f)\n", topLeft.x, topLeft.y,
                 bottomRight.x, bottomRight.y);
  }
  return Box2d(topLeft, bottomRight);
}

std::optional<Box2d> MaskRegionBounds(EntityHandle maskHandle,
                                      const components::MaskComponent& mask,
                                      const Box2d& shapeLocalBounds);

bool HasPositiveBoxExtent(const Box2d& box) {
  return box.topLeft.x < box.bottomRight.x && box.topLeft.y < box.bottomRight.y;
}

std::optional<Box2d> TransformPositiveBox(const Transform2d& destFromSource, const Box2d& box) {
  if (!HasPositiveBoxExtent(box)) {
    return std::nullopt;
  }
  const Box2d transformed = destFromSource.transformBox(box);
  if (!HasPositiveBoxExtent(transformed)) {
    return std::nullopt;
  }
  return transformed;
}

std::optional<Box2d> IntersectRangeBoxes(const std::optional<Box2d>& lhs,
                                         const std::optional<Box2d>& rhs) {
  if (!lhs.has_value() || !rhs.has_value()) {
    return std::nullopt;
  }
  const Vector2d topLeft(std::max(lhs->topLeft.x, rhs->topLeft.x),
                         std::max(lhs->topLeft.y, rhs->topLeft.y));
  const Vector2d bottomRight(std::min(lhs->bottomRight.x, rhs->bottomRight.x),
                             std::min(lhs->bottomRight.y, rhs->bottomRight.y));
  if (!(topLeft.x < bottomRight.x && topLeft.y < bottomRight.y)) {
    return std::nullopt;
  }
  return Box2d(topLeft, bottomRight);
}

class ClipPathBoundsEvaluator {
public:
  ClipPathBoundsEvaluator(std::span<const components::ComputedClipPathsComponent::ClipPath> paths,
                          const Transform2d& clipUnitsFromShape,
                          const Transform2d& surfaceFromEntity)
      : paths_(paths),
        clipUnitsFromShape_(clipUnitsFromShape),
        surfaceFromEntity_(surfaceFromEntity),
        index_(static_cast<std::ptrdiff_t>(paths.size()) - 1) {}

  std::optional<Box2d> evaluate() {
    if (paths_.empty() || paths_.back().layer != 0) {
      return std::nullopt;
    }
    const std::optional<Box2d> result = buildLayer(0, 0);
    if (failed_ || index_ != -1) {
      return std::nullopt;
    }
    return result;
  }

private:
  std::optional<Box2d> renderShapeBounds(
      const components::ComputedClipPathsComponent::ClipPath& shape) const {
    if (!shape.path || shape.path->empty()) {
      return std::nullopt;
    }
    const Transform2d surfaceFromClipShape =
        clipUnitsFromShape_ * shape.parentFromEntity * surfaceFromEntity_;
    return TransformPositiveBox(surfaceFromClipShape, shape.path->bounds());
  }

  std::optional<Box2d> buildShapeBounds(
      const components::ComputedClipPathsComponent::ClipPath& shape, std::ptrdiff_t lowerBound) {
    if (shape.groupPathCount == 0) {
      return renderShapeBounds(shape);
    }
    if (shape.groupPathCount > static_cast<std::size_t>(index_ - lowerBound + 1) ||
        paths_[static_cast<std::size_t>(index_)].layer <= shape.layer) {
      failed_ = true;
      return std::nullopt;
    }
    const std::ptrdiff_t groupBegin =
        index_ + 1 - static_cast<std::ptrdiff_t>(shape.groupPathCount);
    const std::optional<Box2d> result =
        buildLayer(paths_[static_cast<std::size_t>(index_)].layer, groupBegin);
    failed_ = failed_ || index_ != groupBegin - 1;
    return result;
  }

  std::optional<Box2d> buildLayer(int layer, std::ptrdiff_t lowerBound) {
    if (depth_ >= RendererSurfaceBudget::kMaximumSurfaces) {
      failed_ = true;
      return std::nullopt;
    }
    ++depth_;
    std::optional<Box2d> layerBounds;
    while (!failed_ && index_ >= lowerBound &&
           paths_[static_cast<std::size_t>(index_)].layer == layer) {
      const auto& shape = paths_[static_cast<std::size_t>(index_--)];
      std::optional<Box2d> shapeBounds = buildShapeBounds(shape, lowerBound);
      if (!failed_ && index_ >= lowerBound &&
          paths_[static_cast<std::size_t>(index_)].layer > layer) {
        const std::optional<Box2d> nestedBounds =
            buildLayer(paths_[static_cast<std::size_t>(index_)].layer, lowerBound);
        shapeBounds = IntersectRangeBoxes(shapeBounds, nestedBounds);
      }
      if (shapeBounds.has_value()) {
        AddRangeBound(layerBounds, *shapeBounds);
      }
    }
    --depth_;
    return layerBounds;
  }

  std::span<const components::ComputedClipPathsComponent::ClipPath> paths_;
  Transform2d clipUnitsFromShape_;
  Transform2d surfaceFromEntity_;
  std::ptrdiff_t index_ = -1;
  std::size_t depth_ = 0;
  bool failed_ = false;
};

/// The work of one bounds scan, counting everything it reaches more than once. Once any limit
/// refuses a charge, the scan's result is unknown.
class RangeBoundsScanBudget {
public:
  explicit RangeBoundsScanBudget(RendererDriver::SecurityStats* securityStats)
      : securityStats_(securityStats) {}

  /// Charge one instance scanned or skipped.
  [[nodiscard]] bool reserveInstance() {
    if (!shapeWork_.reserve(kInstanceWork)) {
      return false;
    }
    if (securityStats_ != nullptr) {
      ++securityStats_->boundsInstancesReached;
    }
    return true;
  }

  /// Charge \p clipPaths what drawing charges for it, before it is expanded.
  [[nodiscard]] bool reserveClip(const components::ComputedClipPathsComponent& clipPaths) {
    if (!ReserveClipGeometry(clipPaths, clipGeometry_, /*securityStats=*/nullptr)) {
      clipGeometry_.reject();
      return false;
    }
    if (securityStats_ != nullptr) {
      securityStats_->clipBoundsPathsExpanded += clipPaths.flattenedCount();
    }
    return true;
  }

  /// Budget charged for measuring object bounding boxes.
  components::CircleClipGeometryBudget* shapeWork() { return &shapeWork_; }

  /// Whether any charge was refused.
  [[nodiscard]] bool rejected() const { return shapeWork_.rejected || clipGeometry_.rejected(); }

private:
  /// A scan reaches at most as many instances as reference expansion may generate.
  static constexpr std::size_t kInstanceWork =
      components::CircleClipGeometryBudget::kMaximumWork /
      components::ShadowTreeResourceBudget::kMaximumGeneratedEntities;

  RendererDriver::SecurityStats* securityStats_;
  components::CircleClipGeometryBudget shapeWork_;
  RendererTextMaterializationBudget clipGeometry_{RendererDriver::kClipGeometryCopyLimits};
};

class ScaleInvariantBoundsScanner {
public:
  ScaleInvariantBoundsScanner(Registry& registry, std::span<const Entity> entities,
                              RendererDriver::SecurityStats* securityStats)
      : registry_(registry), entities_(entities), budget_(securityStats) {
    indexByEntity_.reserve(entities.size());
    for (std::size_t i = 0; i < entities.size(); ++i) {
      indexByEntity_.emplace(entities[i], i);
    }
  }

  ScannedRangeBounds scan(Entity firstEntity, Entity lastEntity) {
    const auto found = indexByEntity_.find(firstEntity);
    if (found == indexByEntity_.end()) {
      return {};
    }
    std::size_t cursor = found->second;
    const ScannedRangeBounds scanned =
        scanSubtreeRange(cursor, lastEntity, Transform2d(), /*depth=*/0);
    if (budget_.rejected()) {
      return {.bounds = std::nullopt, .unknown = true};
    }
    return scanned;
  }

private:
  static constexpr int kMaximumMaskBoundsDepth = 64;

  void skipOwnOffscreenContent(std::size_t& cursor,
                               const components::RenderingInstanceComponent& instance) {
    int lastOffscreenOrder = DrawnContentLastDrawOrder(registry_, instance);
    while (cursor < entities_.size()) {
      const auto& nextInstance =
          registry_.get<components::RenderingInstanceComponent>(entities_[cursor]);
      if (nextInstance.drawOrder > lastOffscreenOrder || !budget_.reserveInstance()) {
        break;
      }
      lastOffscreenOrder =
          std::max(lastOffscreenOrder, DrawnContentLastDrawOrder(registry_, nextInstance));
      ++cursor;
    }
  }

  void skipSubtreeThroughEntity(std::size_t& cursor, Entity subtreeLastEntity) {
    const int maxOrder = DrawOrderOrLast(registry_, subtreeLastEntity);
    bool reachedEnd = false;
    while (!reachedEnd && cursor < entities_.size()) {
      const Entity current = entities_[cursor];
      const auto& currentInstance = registry_.get<components::RenderingInstanceComponent>(current);
      if (currentInstance.drawOrder > maxOrder || !budget_.reserveInstance()) {
        break;
      }
      reachedEnd = current == subtreeLastEntity;
      ++cursor;
      skipOwnOffscreenContent(cursor, currentInstance);
    }
  }

  std::optional<Box2d> objectBounds(const components::RenderingInstanceComponent& instance) {
    return RenderingObjectBoundingBox(registry_, instance.styleHandle(registry_),
                                      budget_.shapeWork());
  }

  /// Bound an instance's `clip-path`. The result is unknown when the clip is past a limit, and has
  /// no bounds when it hides everything.
  ScannedRangeBounds evaluateClipPathBounds(const components::RenderingInstanceComponent& instance,
                                            const Transform2d& surfaceFromEntity) {
    const auto* computed =
        instance.styleHandle(registry_).try_get<components::ComputedClipPathsComponent>();
    if (computed == nullptr || computed->empty()) {
      return {};
    }
    if (!budget_.reserveClip(*computed)) {
      return {.bounds = std::nullopt, .unknown = true};
    }
    Transform2d clipUnitsFromShape;
    if (instance.clipPath && instance.clipPath->units == ClipPathUnits::ObjectBoundingBox) {
      const std::optional<Box2d> clippedBox = objectBounds(instance);
      if (!clippedBox.has_value() || clippedBox->isEmpty()) {
        return {.bounds = std::nullopt, .unknown = budget_.rejected()};
      }
      clipUnitsFromShape =
          Transform2d::Scale(clippedBox->size()) * Transform2d::Translate(clippedBox->topLeft);
    }
    const std::vector<components::ComputedClipPathsComponent::ClipPath> flattenedClipPaths =
        computed->flattenedClipPaths();
    return {
        .bounds = ClipPathBoundsEvaluator(flattenedClipPaths, clipUnitsFromShape, surfaceFromEntity)
                      .evaluate(),
        .unknown = false};
  }

  ScannedRangeBounds evaluateMaskBounds(const components::RenderingInstanceComponent& instance,
                                        const Transform2d& surfaceFromEntity, int depth) {
    const EntityHandle maskHandle = instance.mask->reference.handle;
    const auto* maskComponent =
        maskHandle.valid() ? maskHandle.try_get<components::MaskComponent>() : nullptr;
    if (maskComponent == nullptr || !instance.mask->subtreeInfo.has_value()) {
      return {};
    }
    const auto maskFirst = indexByEntity_.find(instance.mask->subtreeInfo->firstRenderedEntity);
    if (maskFirst == indexByEntity_.end()) {
      return {};
    }
    std::optional<Box2d> measuredBox;
    Transform2d surfaceFromMaskContent = surfaceFromEntity;
    if (maskComponent->maskContentUnits == MaskContentUnits::ObjectBoundingBox) {
      measuredBox = objectBounds(instance).value_or(Box2d());
      const Transform2d entityFromMaskContent =
          Transform2d::Scale(measuredBox->size()) * Transform2d::Translate(measuredBox->topLeft);
      surfaceFromMaskContent = entityFromMaskContent * surfaceFromEntity;
    }
    std::size_t maskCursor = maskFirst->second;
    const ScannedRangeBounds maskContent =
        scanSubtreeRange(maskCursor, instance.mask->subtreeInfo->lastRenderedEntity,
                         surfaceFromMaskContent, depth + 1);
    if (maskContent.unknown) {
      return {.bounds = std::nullopt, .unknown = true};
    }
    const Box2d shapeLocalBounds =
        measuredBox ? *measuredBox : objectBounds(instance).value_or(Box2d());
    if (shapeLocalBounds.isEmpty()) {
      return {};
    }
    const std::optional<Box2d> localMaskRegion =
        MaskRegionBounds(instance.mask->reference.handle, *maskComponent, shapeLocalBounds);
    const std::optional<Box2d> surfaceMaskRegion =
        localMaskRegion ? TransformPositiveBox(surfaceFromEntity, *localMaskRegion) : std::nullopt;
    return {.bounds = IntersectRangeBoxes(surfaceMaskRegion, maskContent.bounds), .unknown = false};
  }

  ScannedRangeBounds boundOwnVisibleContent(Entity entity,
                                            const components::RenderingInstanceComponent& instance,
                                            const components::ComputedStyleComponent& style,
                                            const Transform2d& surfaceFromCanvas,
                                            const Transform2d& surfaceFromEntity) const {
    if (!instance.visible) {
      return {};
    }
    const EntityHandle data = instance.dataHandle(registry_);
    if (const auto* path = components::ShapeSystem::geometryHandle(instance.styleHandle(registry_))
                               .try_get<components::ComputedPathComponent>()) {
      const RangeBoundContribution pathBound = BoundPathEntity(
          registry_, entity, instance, style, surfaceFromCanvas, *path, /*scaleInvariant=*/true);
      return {.bounds = pathBound.bounds, .unknown = pathBound.unknown};
    }
    if (const char* reason = UnmodeledContentKind(registry_, instance, data)) {
      TraceBoundReason(entity, reason);
      return {.bounds = std::nullopt, .unknown = true};
    }
    if (data.all_of<components::RenderTargetComponent>()) {
      const RangeBoundContribution targetBound = BoundRenderTarget(entity, data, surfaceFromEntity);
      return {.bounds = targetBound.bounds, .unknown = targetBound.unknown};
    }
    return {};
  }

  ScannedRangeBounds applyInstanceClipsAndMask(
      const components::RenderingInstanceComponent& instance, const Transform2d& surfaceFromEntity,
      std::optional<Box2d> subtreeBounds, int depth) {
    if (instance.clipRect.has_value()) {
      subtreeBounds = IntersectRangeBoxes(
          subtreeBounds, TransformPositiveBox(surfaceFromEntity, *instance.clipRect));
    }
    if (instance.hasClipPath()) {
      const ScannedRangeBounds clipBounds = evaluateClipPathBounds(instance, surfaceFromEntity);
      if (clipBounds.unknown) {
        return {.bounds = std::nullopt, .unknown = true};
      }
      subtreeBounds = IntersectRangeBoxes(subtreeBounds, clipBounds.bounds);
    }
    if (instance.mask.has_value() && instance.mask->valid()) {
      const ScannedRangeBounds maskBounds = evaluateMaskBounds(instance, surfaceFromEntity, depth);
      if (maskBounds.unknown) {
        return {.bounds = std::nullopt, .unknown = true};
      }
      subtreeBounds = IntersectRangeBoxes(subtreeBounds, maskBounds.bounds);
    }
    return {.bounds = subtreeBounds, .unknown = false};
  }

  static Entity SubtreeLastOrSelf(Entity entity,
                                  const components::RenderingInstanceComponent& instance) {
    return instance.subtreeLastEntity != entt::null ? instance.subtreeLastEntity : entity;
  }

  static bool IsDisplayNone(const components::ComputedStyleComponent& style) {
    return !style.properties() || style.properties()->display.get().value() == Display::None;
  }

  static void MergeOptionalRangeBound(std::optional<Box2d>& target,
                                      const std::optional<Box2d>& addition) {
    if (addition.has_value()) {
      AddRangeBound(target, *addition);
    }
  }

  Entity resolveDescendantScanEnd(Entity entity,
                                  const components::RenderingInstanceComponent& instance,
                                  Entity lastMainEntity, int maxMainDrawOrder,
                                  bool& reachedRangeEnd) const {
    if (reachedRangeEnd) {
      return entt::null;
    }
    const Entity subtreeLast = SubtreeLastOrSelf(entity, instance);
    if (subtreeLast == entity) {
      return entt::null;
    }
    if (DrawOrderOrLast(registry_, subtreeLast) >= maxMainDrawOrder) {
      reachedRangeEnd = true;
      return lastMainEntity;
    }
    return subtreeLast;
  }

  ScannedRangeBounds scanOneSubtreeEntity(Entity entity,
                                          const components::RenderingInstanceComponent& instance,
                                          std::size_t& cursor, Entity lastMainEntity,
                                          int maxMainDrawOrder, bool& reachedRangeEnd,
                                          const Transform2d& surfaceFromCanvas, int depth) {
    const Entity descendantLast = resolveDescendantScanEnd(entity, instance, lastMainEntity,
                                                           maxMainDrawOrder, reachedRangeEnd);
    const auto& style = instance.styleHandle(registry_).get<components::ComputedStyleComponent>();
    if (IsDisplayNone(style)) {
      if (descendantLast != entt::null) {
        skipSubtreeThroughEntity(cursor, descendantLast);
      }
      return {};
    }
    if (instance.resolvedFilter) {
      TraceBoundReason(entity, "filter (no object bounds source)");
      return {.bounds = std::nullopt, .unknown = true};
    }

    const Transform2d surfaceFromEntity = instance.worldFromEntityTransform * surfaceFromCanvas;
    ScannedRangeBounds result =
        boundOwnVisibleContent(entity, instance, style, surfaceFromCanvas, surfaceFromEntity);
    if (result.unknown) {
      return result;
    }
    if (descendantLast != entt::null) {
      const ScannedRangeBounds children =
          scanSubtreeRange(cursor, descendantLast, surfaceFromCanvas, depth + 1);
      if (children.unknown) {
        return {.bounds = std::nullopt, .unknown = true};
      }
      MergeOptionalRangeBound(result.bounds, children.bounds);
    }
    return applyInstanceClipsAndMask(instance, surfaceFromEntity, result.bounds, depth);
  }

  ScannedRangeBounds scanSubtreeRange(std::size_t& cursor, Entity lastMainEntity,
                                      const Transform2d& surfaceFromCanvas, int depth) {
    if (depth > kMaximumMaskBoundsDepth) {
      return {.bounds = std::nullopt, .unknown = true};
    }
    const int maxMainDrawOrder = DrawOrderOrLast(registry_, lastMainEntity);
    std::optional<Box2d> accumulated;
    bool reachedRangeEnd = false;
    while (!reachedRangeEnd && cursor < entities_.size()) {
      const Entity entity = entities_[cursor];
      const auto& instance = registry_.get<components::RenderingInstanceComponent>(entity);
      if (instance.drawOrder > maxMainDrawOrder) {
        break;
      }
      if (!budget_.reserveInstance()) {
        return {.bounds = std::nullopt, .unknown = true};
      }
      reachedRangeEnd = entity == lastMainEntity;
      ++cursor;
      skipOwnOffscreenContent(cursor, instance);

      const ScannedRangeBounds entityBounds =
          scanOneSubtreeEntity(entity, instance, cursor, lastMainEntity, maxMainDrawOrder,
                               reachedRangeEnd, surfaceFromCanvas, depth);
      if (entityBounds.unknown) {
        return {.bounds = std::nullopt, .unknown = true};
      }
      if (entityBounds.bounds.has_value()) {
        AddRangeBound(accumulated, *entityBounds.bounds);
      }
    }
    return {.bounds = accumulated, .unknown = false};
  }

  Registry& registry_;
  std::span<const Entity> entities_;
  RangeBoundsScanBudget budget_;
  std::unordered_map<Entity, std::size_t> indexByEntity_;
};

}  // namespace

std::optional<Box2d> RendererDriver::computeEntityRangeBounds(
    Registry& registry, Entity firstEntity, Entity lastEntity, const RenderViewport& viewport,
    const Transform2d& surfaceFromCanvas) {
  return computeEntityRangeBounds(registry, firstEntity, lastEntity, viewport, surfaceFromCanvas,
                                  EntityRangeBoundsOptions{});
}

std::optional<Box2d> RendererDriver::computeEntityRangeBounds(Registry& registry,
                                                              Entity firstEntity, Entity lastEntity,
                                                              const RenderViewport& viewport,
                                                              const Transform2d& surfaceFromCanvas,
                                                              EntityRangeBoundsOptions options) {
  if (options.outUnknown != nullptr) {
    *options.outUnknown = false;
  }
  const Vector2d canvasSize = viewport.size;
  if (canvasSize.x <= 0.0 || canvasSize.y <= 0.0) {
    if (options.outUnknown != nullptr) {
      *options.outUnknown = true;
    }
    return std::nullopt;
  }

  // Keep the main-paint slice to the range itself, as drawPreparedEntityRange draws it: content
  // drawn for the range's instances is reached through them. Shadow feImage instances are
  // rendered offscreen and must not expand an owner's bounds.
  std::vector<Entity> entities = CollectMainPaintRange(registry, firstEntity, lastEntity);
  RenderingInstanceView view(registry, entities);
  if (view.done() || view.currentEntity() != firstEntity) {
    return std::nullopt;
  }
  if (TraceRangeBounds()) {
    std::fprintf(stderr, "[bounds] --- computeEntityRangeBounds(first=%u, last=%u) ---\n",
                 static_cast<unsigned>(firstEntity), static_cast<unsigned>(lastEntity));
  }
  // Bounds measured here describe the document as it is now, not as the last frame drew it, so
  // the hosts' fonts are gathered again too.
  textFrameCache_->hostFonts.clear();
  const components::StyleResourceBudget::OwnerScope styleWorkScope(*externalUseStyleWork_);
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            registry);
  forgetAllEffectBounds();
  const RangeBoundsContext context{
      .allowMaskSuperset = options.allowMaskSuperset,
      .filterObjectBounds = [&](Entity entity,
                                const components::RenderingInstanceComponent& instance) {
        return filterObjectBounds(registry, entity, instance);
      }};
  const ScannedRangeBounds scanned =
      ScanRangeBounds(registry, view, lastEntity, surfaceFromCanvas, context);
  if (options.outUnknown != nullptr) {
    *options.outUnknown = scanned.unknown;
  }
  const std::optional<Box2d> accumulated = WithRootBackgroundBounds(
      registry, firstEntity, surfaceFromCanvas, scanned.bounds, scanned.unknown);
  std::optional<Box2d> bounds = FinalizeRangeBounds(accumulated, canvasSize, options.clipToCanvas);
  forgetAllEffectBounds();
  textFrameCache_->hostFonts.clear();
  return bounds;
}

std::optional<Box2d> RendererDriver::ComputeScaleInvariantRangeBounds(
    Registry& registry, Entity firstEntity, Entity lastEntity, bool& outUnknown,
    SecurityStats* securityStats) {
  outUnknown = false;
  const std::vector<Entity> entities = CollectMainEntities(registry);
  const ScannedRangeBounds scanned =
      ScaleInvariantBoundsScanner(registry, entities, securityStats).scan(firstEntity, lastEntity);
  outUnknown = scanned.unknown;
  return scanned.bounds;
}

RendererBitmap RendererDriver::takeSnapshot() const {
  return renderer_.takeSnapshot();
}

const std::vector<components::FilterGraph>* RendererDriver::preparedFilterStagesFor(
    Entity entity) const {
  if (const auto it = preparedFilterGraphs_.find(entity); it != preparedFilterGraphs_.end()) {
    return &it->second;
  }
  return nullptr;
}

void RendererDriver::pushFilterStages(Entity entity, std::uint32_t elementLayers) {
  const auto prepared = preparedFilterGraphs_.find(entity);
  if (prepared == preparedFilterGraphs_.end()) {
    return;
  }
  std::uint32_t backdropLayerSkip = elementLayers;
  for (auto it = prepared->second.rbegin(); it != prepared->second.rend(); ++it) {
    it->backdropLayerSkip = backdropLayerSkip++;
    renderer_.pushFilterLayer(*it, it->filterRegion);
  }
  pushedFilterLayers_ += prepared->second.size();
}

void RendererDriver::popFilterStages(std::size_t count) {
  for (std::size_t i = 0; i < count; ++i) {
    renderer_.popFilterLayer();
  }
  pushedFilterLayers_ -= count;
}

bool RendererDriver::reservePreparedFilterGraph(const components::FilterGraph& filterGraph) {
  std::uint64_t payloadBytes = 0;
  for (const components::FilterNode& node : filterGraph.nodes) {
    const std::uint64_t nodeBytes = components::FilterPrimitivePayloadBytes(node.primitive);
    if (nodeBytes > kMaximumPreparedFilterPayloadBytes - payloadBytes) {
      const bool accepted =
          filterPreparationBudget_->reservePayloadBytes(kMaximumPreparedFilterPayloadBytes + 1);
      syncFilterPreparationStats();
      return accepted;
    }
    payloadBytes += nodeBytes;
  }
  if (!filterPreparationBudget_->reservePayloadBytes(payloadBytes)) {
    syncFilterPreparationStats();
    return false;
  }
  const std::optional<std::uint64_t> decodedImageBytes = ExistingFilterImageBytes(filterGraph);
  if (!decodedImageBytes.has_value() ||
      !filterPreparationBudget_->reserveImageBytes(*decodedImageBytes)) {
    syncFilterPreparationStats();
    return false;
  }
  const bool accepted = filterPreparationBudget_->reserveNodes(filterGraph.nodes.size());
  syncFilterPreparationStats();
  return accepted;
}

bool RendererDriver::reservePreparedFilterMaterialization(
    const components::FilterGraph& filterGraph) {
  const std::optional<std::uint64_t> imageBytes = ExistingFilterImageBytes(filterGraph);
  const std::uint64_t materializationBytes =
      !imageBytes.has_value() || *imageBytes > kMaximumPreparedFilterMaterializationBytes / 2u
          ? kMaximumPreparedFilterMaterializationBytes + 1u
          : *imageBytes * 2u;
  const bool accepted = filterPreparationBudget_->reserveMaterializationBytes(materializationBytes);
  syncFilterPreparationStats();
  return accepted;
}

std::optional<std::uint64_t> RendererDriver::reservePreparedFilterImage(Vector2i size) {
  const std::optional<std::uint64_t> bytes = BoundedRgbaBytes(size);
  if (!bytes.has_value() || !filterPreparationBudget_->reserveImageBytes(*bytes)) {
    syncFilterPreparationStats();
    return std::nullopt;
  }
  syncFilterPreparationStats();
  return bytes;
}

bool RendererDriver::reservePreparedFilterShadowTree(Registry& registry, Entity targetEntity) {
  const std::optional<std::size_t> entityCount =
      BoundedShadowTreeEntityCount(registry, targetEntity, kMaximumPreparedFilterShadowEntities);
  if (!entityCount.has_value()) {
    return false;
  }
  const bool accepted = filterPreparationBudget_->reserveShadowEntities(*entityCount);
  syncFilterPreparationStats();
  return accepted;
}

std::shared_ptr<const std::vector<std::uint8_t>> RendererDriver::adoptPreparedFilterSnapshot(
    RendererBitmap snapshot, std::uint64_t reservedBytes, Registry& registry) {
  const std::optional<std::uint64_t> actualBytes = BoundedRgbaBytes(snapshot.dimensions);
  if (!HasCompleteSnapshotRows(snapshot) || !actualBytes.has_value() ||
      *actualBytes > reservedBytes) {
    return nullptr;
  }
  const std::size_t tightRowBytes = static_cast<std::size_t>(snapshot.dimensions.x) * 4u;
  if (snapshot.rowBytes == tightRowBytes) {
    return GetDriverComputedFilterResourceBudget(registry).adoptImage(std::move(snapshot.pixels));
  }
  std::vector<uint8_t> tightPixels(tightRowBytes * snapshot.dimensions.y);
  for (int y = 0; y < snapshot.dimensions.y; ++y) {
    std::memcpy(tightPixels.data() + y * tightRowBytes,
                snapshot.pixels.data() + y * snapshot.rowBytes, tightRowBytes);
  }
  return GetDriverComputedFilterResourceBudget(registry).adoptImage(std::move(tightPixels));
}

void RendererDriver::adoptPreparedFilterRaster(RendererInterface& offscreen,
                                               components::filter_primitive::Image& image,
                                               std::uint64_t reservedBytes, Registry& registry) {
  if (!renderer_.supportsTextureSnapshotCompositing()) {
    RendererBitmap snapshot = offscreen.takeSnapshot();
    const Vector2i snapshotDimensions = snapshot.dimensions;
    image.imageData = adoptPreparedFilterSnapshot(std::move(snapshot), reservedBytes, registry);
    if (image.imageData) {
      image.imageWidth = snapshotDimensions.x;
      image.imageHeight = snapshotDimensions.y;
    }
    return;
  }

  // The consumer samples the offscreen target where it was rendered; a failed capture is not read
  // back instead.
  std::shared_ptr<const RendererTextureSnapshot> texture = offscreen.takeTextureSnapshot();
  if (!texture || texture->alphaType() != AlphaType::Premultiplied) {
    return;
  }
  const std::optional<std::uint64_t> actualBytes = BoundedRgbaBytes(texture->dimensions());
  if (!actualBytes.has_value() || *actualBytes > reservedBytes) {
    return;
  }
  std::shared_ptr<const void> charge =
      GetDriverComputedFilterResourceBudget(registry).admitExternalImage(*actualBytes);
  if (!charge) {
    return;
  }
  // Members are destroyed in reverse order, so the texture is released before its charge, as the
  // byte path frees its pixels before their reservation.
  struct ChargedTexture {
    std::shared_ptr<const void> charge;
    std::shared_ptr<const RendererTextureSnapshot> texture;
  };
  auto charged =
      std::make_shared<const ChargedTexture>(ChargedTexture{std::move(charge), std::move(texture)});
  const RendererTextureSnapshot* snapshot = charged->texture.get();
  image.imageWidth = snapshot->dimensions().x;
  image.imageHeight = snapshot->dimensions().y;
  image.imageTexture = std::shared_ptr<const RendererTextureSnapshot>(std::move(charged), snapshot);
}

std::optional<RendererFilterPreparedImage> RendererDriver::findPreparedFilterImage(
    const RendererFilterImageCacheKey& key) {
  if (preparedFilterImageCacheWrites_ != nullptr) {
    const auto pending =
        std::ranges::find_if(*preparedFilterImageCacheWrites_,
                             [&](const auto& entry) { return entry.key.matches(key); });
    if (pending != preparedFilterImageCacheWrites_->end()) {
      return pending->image;
    }
  }
  return filterPreparationBudget_->findCachedImage(key);
}

void RendererDriver::stagePreparedFilterImage(RendererFilterImageCacheKey key,
                                              RendererFilterPreparedImage image,
                                              std::uint64_t bytes) {
  if (preparedFilterImageCacheWrites_ == nullptr) {
    filterPreparationBudget_->storeCachedImage(std::move(key), std::move(image), bytes);
    return;
  }
  if (auto existing =
          std::ranges::find_if(*preparedFilterImageCacheWrites_,
                               [&](const auto& entry) { return entry.key.matches(key); });
      existing != preparedFilterImageCacheWrites_->end()) {
    *existing = PreparedFilterImageCacheWrite{std::move(key), std::move(image), bytes};
  } else {
    preparedFilterImageCacheWrites_->push_back(
        PreparedFilterImageCacheWrite{std::move(key), std::move(image), bytes});
  }
}

bool RendererDriver::beginPreparedFilterImageCacheWrites() {
  if (preparedFilterImageCacheWrites_ != nullptr) {
    return false;
  }
  ownedPreparedFilterImageCacheWrites_.clear();
  preparedFilterImageCacheWrites_ = &ownedPreparedFilterImageCacheWrites_;
  return true;
}

void RendererDriver::finishPreparedFilterImageCacheWrites(bool commit, bool ownsCacheWrites) {
  if (!ownsCacheWrites) {
    return;
  }
  UTILS_RELEASE_ASSERT(preparedFilterImageCacheWrites_ == &ownedPreparedFilterImageCacheWrites_);
  if (commit) {
    for (PreparedFilterImageCacheWrite& entry : ownedPreparedFilterImageCacheWrites_) {
      filterPreparationBudget_->storeCachedImage(std::move(entry.key), std::move(entry.image),
                                                 entry.bytes);
    }
  }
  ownedPreparedFilterImageCacheWrites_.clear();
  preparedFilterImageCacheWrites_ = nullptr;
}

bool RendererDriver::reusePreparedFilterImage(const RendererFilterImageCacheKey& key,
                                              components::filter_primitive::Image& image) {
  const std::optional<RendererFilterPreparedImage> cached = findPreparedFilterImage(key);
  if (!cached.has_value()) {
    return false;
  }
  observePreparedFilterImageDocument(key.source.document);
  ApplyPreparedFilterImage(*cached, image);
  return true;
}

void RendererDriver::publishPreparedFilterImage(RendererFilterImageCacheKey key,
                                                const components::filter_primitive::Image& image,
                                                std::uint64_t bytes) {
  if (image.hasPreparedImage()) {
    stagePreparedFilterImage(std::move(key), PreparedFilterImage(image), bytes);
  }
}

bool RendererDriver::beginPreparedFilterImageDependencyObservation(
    PreparedFilterImageDependencyObservation& observation) {
  const bool ownsObservations = preparedFilterImageDependencyObservations_ == nullptr;
  if (ownsObservations) {
    ownedPreparedFilterImageDependencyObservations_.clear();
    preparedFilterImageDependencyObservations_ = &ownedPreparedFilterImageDependencyObservations_;
  }
  preparedFilterImageDependencyObservations_->push_back(&observation);
  return ownsObservations;
}

void RendererDriver::finishPreparedFilterImageDependencyObservation(
    PreparedFilterImageDependencyObservation& observation, bool ownsObservations) {
  UTILS_RELEASE_ASSERT(preparedFilterImageDependencyObservations_ != nullptr);
  UTILS_RELEASE_ASSERT(!preparedFilterImageDependencyObservations_->empty());
  UTILS_RELEASE_ASSERT(preparedFilterImageDependencyObservations_->back() == &observation);
  preparedFilterImageDependencyObservations_->pop_back();
  if (ownsObservations) {
    UTILS_RELEASE_ASSERT(preparedFilterImageDependencyObservations_->empty());
    ownedPreparedFilterImageDependencyObservations_.clear();
    preparedFilterImageDependencyObservations_ = nullptr;
  }
}

void RendererDriver::finishPreparedFilterImageCandidate(
    PreparedFilterImageDependencyObservation& observation, bool ownsObservations,
    RendererFilterImageCacheKey key, const components::filter_primitive::Image& image,
    std::uint64_t bytes) {
  finishPreparedFilterImageDependencyObservation(observation, ownsObservations);
  if (!observation.cannotReuse) {
    publishPreparedFilterImage(std::move(key), image, bytes);
  }
}

void RendererDriver::observePreparedFilterImageDocument(const std::weak_ptr<const void>& document) {
  if (preparedFilterImageDependencyObservations_ == nullptr) {
    return;
  }
  for (PreparedFilterImageDependencyObservation* observation :
       *preparedFilterImageDependencyObservations_) {
    if (observation != nullptr && (observation->rootDocument.owner_before(document) ||
                                   document.owner_before(observation->rootDocument))) {
      observation->cannotReuse = true;
    }
  }
}

const components::RenderingInstanceComponent* RendererDriver::beginPreparingFilterEntity(
    Registry& registry, Entity entity) {
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
  if (!instance || !instance->resolvedFilter.has_value()) {
    return nullptr;
  }
  if (!filterPreparationBudget_->beginGraph()) {
    syncFilterPreparationStats();
    return nullptr;
  }
  syncFilterPreparationStats();
  const auto& style = instance->styleHandle(registry).get<components::ComputedStyleComponent>();
  return style.properties() ? instance : nullptr;
}

bool RendererDriver::configureFilterStages(std::vector<components::FilterGraph>& stages,
                                           const Box2d& viewBox,
                                           const std::optional<Box2d>& elementBounds) {
  for (components::FilterGraph& graph : stages) {
    if (!reservePreparedFilterGraph(graph)) {
      return false;
    }
    graph.primitiveViewport = viewBox;
    graph.paintBoundingBox = elementBounds;
    if (graph.primitiveUnits == PrimitiveUnits::ObjectBoundingBox) {
      graph.elementBoundingBox = elementBounds;
    }
    if (viewBox.width() > 0 && viewBox.height() > 0) {
      graph.userToPixelScale =
          Vector2d(renderingSize_.x / viewBox.width(), renderingSize_.y / viewBox.height());
    }
  }
  return true;
}

bool RendererDriver::materializeFilterStages(std::vector<components::FilterGraph>& stages,
                                             Registry& registry, Entity entity) {
  // All configuration was copied before feImage preparation can mutate instance storage.
  for (components::FilterGraph& graph : stages) {
    preRenderSvgFeImages(graph, registry, entity);
    preRenderFeImageFragments(graph, registry, entity, graph.filterRegion);
    if (!reservePreparedFilterMaterialization(graph)) {
      return false;
    }
  }
  return true;
}

namespace {

/// Content an instance draws again out of draw order: mask and marker content, which the driver
/// replays at the referencing instance. Pattern content draws into its own tile surface instead.
struct ReplayedContent {
  int replayedAt = 0;  ///< Draw order of the referencing instance.
  int first = 0;       ///< Draw order of the first instance of the content.
  int last = 0;        ///< Draw order of the last instance of the content.
};

/// Collect every mask and marker content range and the instance that replays it.
std::vector<ReplayedContent> CollectReplayedContent(Registry& registry) {
  std::vector<ReplayedContent> replays;
  const auto add = [&](int replayedAt, const std::optional<components::SubtreeInfo>& content) {
    if (!content) {
      return;
    }
    const auto* first =
        registry.try_get<components::RenderingInstanceComponent>(content->firstRenderedEntity);
    const auto* last =
        registry.try_get<components::RenderingInstanceComponent>(content->lastRenderedEntity);
    if (first == nullptr || last == nullptr) {
      return;
    }
    replays.push_back({replayedAt, first->drawOrder, last->drawOrder});
  };
  for (auto&& [entity, instance] :
       std::as_const(registry).view<const components::RenderingInstanceComponent>().each()) {
    if (instance.mask) {
      add(instance.drawOrder, instance.mask->subtreeInfo);
      for (const auto& layer : instance.mask->layers()) {
        add(instance.drawOrder, layer.subtreeInfo);
      }
    }
    for (const auto* marker : {&instance.markerStart, &instance.markerMid, &instance.markerEnd}) {
      if (marker->has_value()) {
        add(instance.drawOrder, (*marker)->subtreeInfo);
      }
    }
  }
  return replays;
}

/// Treat every instance that replays content containing turbulence as containing it, repeating
/// until stable, since replayed content can itself replay content.
void AddReplayedTurbulence(std::vector<int>& turbulenceDrawOrders,
                           const std::vector<ReplayedContent>& replays) {
  const auto contains = [&](int drawOrder) {
    return std::find(turbulenceDrawOrders.begin(), turbulenceDrawOrders.end(), drawOrder) !=
           turbulenceDrawOrders.end();
  };
  for (bool changed = true; changed;) {
    changed = false;
    for (const ReplayedContent& replay : replays) {
      const bool replaysTurbulence = std::any_of(
          turbulenceDrawOrders.begin(), turbulenceDrawOrders.end(),
          [&](int drawOrder) { return drawOrder >= replay.first && drawOrder <= replay.last; });
      if (replaysTurbulence && !contains(replay.replayedAt)) {
        turbulenceDrawOrders.push_back(replay.replayedAt);
        changed = true;
      }
    }
  }
}

/// Whether a single draw uses a vector path and paint independent of the device raster.
bool SupportsFilterSpacePaint(Registry& registry,
                              const components::RenderingInstanceComponent& instance) {
  if (std::holds_alternative<components::PaintResolvedReference>(instance.resolvedFill) ||
      std::holds_alternative<components::PaintResolvedReference>(instance.resolvedStroke)) {
    return false;
  }
  const EntityHandle styleHandle = instance.styleHandle(registry);
  const auto* style = styleHandle.try_get<components::ComputedStyleComponent>();
  return style != nullptr && style->properties() &&
         style->properties()->vectorEffect.getOr(VectorEffect::None) == VectorEffect::None &&
         components::ShapeSystem::geometryHandle(styleHandle)
             .all_of<components::ComputedPathComponent>();
}

/// Whether a draw replays or clips other geometry within the active capture.
bool HasFilterCaptureSubtreeEffects(const components::RenderingInstanceComponent& instance) {
  return instance.clipRect || instance.hasClipPath() || instance.mask || instance.markerStart ||
         instance.markerMid || instance.markerEnd;
}

/// Complex layers, resource subtrees and device-dependent paint keep the existing capture.
bool SupportsFilterSpaceVectorCapture(Registry& registry,
                                      const components::RenderingInstanceComponent& instance) {
  if (HasFilterCaptureSubtreeEffects(instance) || instance.isShadow(registry) ||
      (instance.isolatedLayer && !instance.resolvedFilter)) {
    return false;
  }
  const auto* type = instance.dataHandle(registry).try_get<components::ElementTypeComponent>();
  return (type != nullptr && type->type() == ElementType::G) ||
         SupportsFilterSpacePaint(registry, instance);
}

/// Whether a single-stage transformed blur can paint its own source in filter space.
bool IsFilterSpaceCaptureCandidate(Registry& registry, const Transform2d& surfaceFromCanvas,
                                   Entity entity, const components::FilterGraph& graph) {
  if (graph.keepsViewportAlignedCapture) {
    return false;
  }
  const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
  const Transform2d deviceFromFilter = instance.worldFromEntityTransform * surfaceFromCanvas;
  return UsesTransformedBlurPath(graph, graph.filterRegion, deviceFromFilter,
                                 /*fullExecutionFits=*/true) &&
         FilterOutputIsBlurred(graph, FilterDeviceAxisScale(deviceFromFilter)) &&
         SupportsFilterSpaceVectorCapture(registry, instance);
}

components::FilterGraph* FindEligibleSingleFilterCapture(
    std::unordered_map<Entity, std::vector<components::FilterGraph>>& preparedGraphs,
    Entity entity) {
  const auto it = preparedGraphs.find(entity);
  if (it == preparedGraphs.end() || it->second.size() != 1 ||
      !it->second.front().canCaptureSourceInFilterSpace) {
    return nullptr;
  }
  return &it->second.front();
}

/// Validate tentative captures in draw order. A nested filter rules out the enclosing
/// capture before its own range starts, so only one range can remain eligible at a time.
void RejectBlockedFilterCaptureRanges(
    Registry& registry,
    std::unordered_map<Entity, std::vector<components::FilterGraph>>& preparedGraphs) {
  components::FilterGraph* active = nullptr;
  int lastDrawOrder = 0;
  // RenderingContext sorts this entire storage, including replayed content, by draw order.
  // This pass only reads the storage. It must also see descendants outside any draw slice.
  const auto* storage = std::as_const(registry).storage<components::RenderingInstanceComponent>();
  if (storage == nullptr) {
    return;
  }
  for (const auto& instance : *storage) {
    if (active && instance.drawOrder > lastDrawOrder) {
      active = nullptr;
    }
    if (active &&
        (instance.resolvedFilter || !SupportsFilterSpaceVectorCapture(registry, instance))) {
      active->canCaptureSourceInFilterSpace = false;
      active = nullptr;
    }
    if (instance.resolvedFilter) {
      if (auto* candidate = FindEligibleSingleFilterCapture(preparedGraphs,
                                                            entt::to_entity(*storage, instance))) {
        active = candidate;
        lastDrawOrder = SubtreeLastDrawOrder(registry, instance);
      }
    }
  }
}

void MarkFilterSpaceVectorCaptures(
    Registry& registry, const Transform2d& surfaceFromCanvas,
    std::unordered_map<Entity, std::vector<components::FilterGraph>>& preparedGraphs) {
  bool hasCandidate = false;
  for (auto& [entity, stages] : preparedGraphs) {
    if (stages.size() == 1) {
      auto& graph = stages.front();
      graph.canCaptureSourceInFilterSpace =
          IsFilterSpaceCaptureCandidate(registry, surfaceFromCanvas, entity, graph);
      hasCandidate |= graph.canCaptureSourceInFilterSpace;
    }
  }
  if (hasCandidate) {
    RejectBlockedFilterCaptureRanges(registry, preparedGraphs);
  }
}

/// Mark every prepared filter layer that contains feTurbulence, or encloses a filter layer that
/// does, directly or through replayed mask or marker content, to keep its input capture aligned
/// with the viewport. Both backends size feTurbulence stitchTiles periods from the capture raster
/// extent, so an input margin on any enclosing layer, or on an outer stage of the same element,
/// would change stitched tile dimensions. Stages of one element nest, and a
/// descendant's draw order lies within its ancestor's subtree range.
void MarkViewportAlignedFilterCaptures(
    Registry& registry,
    std::unordered_map<Entity, std::vector<components::FilterGraph>>& preparedGraphs) {
  std::vector<int> turbulenceDrawOrders;
  for (const auto& [entity, stages] : preparedGraphs) {
    if (std::any_of(stages.begin(), stages.end(), components::FilterGraphHasTurbulence)) {
      turbulenceDrawOrders.push_back(
          registry.get<components::RenderingInstanceComponent>(entity).drawOrder);
    }
  }
  if (turbulenceDrawOrders.empty()) {
    return;
  }
  AddReplayedTurbulence(turbulenceDrawOrders, CollectReplayedContent(registry));
  for (auto& [entity, stages] : preparedGraphs) {
    const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
    const auto* last =
        registry.try_get<components::RenderingInstanceComponent>(instance.subtreeLastEntity);
    const int lastDrawOrder = last != nullptr ? last->drawOrder : instance.drawOrder;
    const bool enclosesTurbulence =
        std::any_of(turbulenceDrawOrders.begin(), turbulenceDrawOrders.end(), [&](int drawOrder) {
          return drawOrder >= instance.drawOrder && drawOrder <= lastDrawOrder;
        });
    for (components::FilterGraph& stage : stages) {
      stage.keepsViewportAlignedCapture = stage.keepsViewportAlignedCapture || enclosesTurbulence;
    }
  }
}

}  // namespace

void RendererDriver::prepareFilterGraphs(Registry& registry, std::span<const Entity> entities) {
  // Iterate a caller-provided snapshot of entity IDs so that mid-loop storage mutation (from
  // `createFeImageShadowTree` inside `preRenderFeImageFragments`) cannot invalidate the iteration.
  // Each iteration re-reads the component from storage via `storage.get(entity)`, so references
  // are re-bound after any previous iteration's mutation.
  for (const Entity entity : VisibleFilteredEntities(registry, entities)) {
    const auto* instance = beginPreparingFilterEntity(registry, entity);
    if (!instance) {
      continue;
    }
    // Even an empty/unsupported URL graph has completed its preparation attempt. Preserve any
    // referenced-font dependencies until the render tree or prepared pixels are invalidated.
    const CapturePaintFontDependencies captureFontDependencies(registry, entity,
                                                               /*preparesReferences=*/true);
    const auto& style = instance->styleHandle(registry).get<components::ComputedStyleComponent>();

    const Box2d filterViewBox =
        components::LayoutSystem().getViewBox(instance->dataHandle(registry));
    const FontMetrics filterFontMetrics = components::LayoutSystem::resolveFontMetrics(
        registry, instance->styleHandle(registry).entity(), filterViewBox);

    const std::optional<Box2d> elementBounds = filterObjectBounds(registry, entity, *instance);
    std::optional<std::vector<components::FilterGraph>> stages = resolveFilterStages(
        registry, instance->resolvedFilter.value(), *instance,
        ResolvedCurrentColor(*style.properties()), filterViewBox, filterFontMetrics, elementBounds);
    if (!stages) {
      continue;
    }
    if (configureFilterStages(*stages, filterViewBox, elementBounds) &&
        materializeFilterStages(*stages, registry, entity)) {
      preparedFilterGraphs_[entity] = std::move(*stages);
    }
  }
  MarkViewportAlignedFilterCaptures(registry, preparedFilterGraphs_);
  MarkFilterSpaceVectorCaptures(registry, surfaceFromCanvasTransform_, preparedFilterGraphs_);
}

/// Returns the effective group opacity for \p instance. `<mask>` elements ignore `opacity` per
/// CSS Masking 1 section 7.1, and unresolved filters hide the element.
double EffectiveEntityOpacity(Registry& registry,
                              const components::RenderingInstanceComponent& instance,
                              const components::ComputedStyleComponent& style,
                              bool filterHidesElement) {
  if (instance.dataHandle(registry).get<components::ElementTypeComponent>().type() ==
      ElementType::Mask) {
    return 1.0;
  }
  return filterHidesElement ? 0.0 : style.properties()->opacity.get().value();
}

bool IsSingleDefaultMaskLayer(const components::ResolvedMask& mask) {
  const auto layers = mask.layers();
  if (layers.size() > 1) {
    return false;
  }
  return layers.empty() || (!layers[0].isCssImage() && layers[0].mode == MaskMode::MatchSource);
}

void RendererDriver::traverse(RenderingInstanceView& view, Registry& registry) {
  while (!view.done()) {
    const components::RenderingInstanceComponent& instance = view.get();
    const Entity entity = view.currentEntity();
    view.advance();

    const auto& style = instance.styleHandle(registry).get<components::ComputedStyleComponent>();
    if (!style.properties()) {
      continue;
    }

    // Set the absolute transform for this entity. This uses setMatrix (no save/restore),
    // so it doesn't interact with the clip/layer save stack.
    // `Transform2d::operator*` is left-first: entity-local coords must map
    // through entity->canvas first, then canvas->surface.
    if (verbose_) {
      const Transform2d combined = instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
      std::cout << "[traverse] entity=" << entt::to_integral(entity)
                << " visible=" << instance.visible << " maskDepth=" << instance.mask.has_value()
                << " hasSubtree=" << instance.subtreeInfo.has_value() << " transform=" << combined
                << "\n";
    }
    renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);

    const auto* filterStages = preparedFilterStagesFor(entity);
    const std::size_t filterLayerCount = filterStages ? filterStages->size() : 0;
    const bool hasFilterLayer = filterLayerCount != 0;
    const bool filterHidesElement = instance.resolvedFilter.has_value() && !filterStages;
    const double opacity = EffectiveEntityOpacity(registry, instance, style, filterHidesElement);
    const MixBlendMode blendMode = style.properties()->mixBlendMode.get().value();
    const Isolation isolation = style.properties()->isolation.get().value();
    const bool hasIsolatedLayer =
        opacity < 1.0 || blendMode != MixBlendMode::Normal || isolation == Isolation::Isolate;
    if (hasIsolatedLayer) {
      renderer_.pushIsolatedLayer(opacity, blendMode);
    }

    int maskDepth = 0;

    if (instance.mask.has_value() && instance.mask->valid()) {
      maskDepth = renderMask(view, registry, instance, *instance.mask);
    }

    // Clip paths are in entity-local coordinates.
    // Per SVG spec, the rendering order is: paint → filter → clip-path → mask → opacity.
    // Push in reverse so pop order applies the effects in spec order: mask outermost,
    // then clip-path, then filter innermost.
    const ResolvedClip entityClip = resolveElementClip(instance, style, registry);
    const bool hasEntityClip = !entityClip.empty();
    if (hasEntityClip) {
      renderer_.pushClip(entityClip);
    }

    // Viewport + too-small culling. Safe to skip the draw when (a) we're not
    // inside a filter layer (a filter can pull pixels from outside the
    // original geometry back into view via blur / displacement, so culling
    // filter inputs is unsafe) and (b) we can compute a tight local AABB for
    // the drawable. Groups have no drawable content of their own, so the
    // culling block is a no-op for them; they still push/pop their own
    // clip/filter/isolation layers above.
    bool cullDraw = false;
    if (instance.visible && !filterHidesElement) {
      const bool insideFilterLayer = hasFilterLayer || hasOpenFilterLayer(subtreeMarkers_);
      if (!insideFilterLayer) {
        if (const auto deviceBounds = CullableDeviceBounds(
                registry, instance,
                components::ShapeSystem::geometryHandle(instance.styleHandle(registry)), style,
                ShapeNonScalingStrokeMode(instance, style), instance.worldFromEntityTransform,
                surfaceFromCanvasTransform_);
            deviceBounds.has_value()) {
          cullDraw = cullsSurfaceBox(*deviceBounds);
        }
      }
    }

    // Render pattern subtrees and set paint before pushing filter stages so
    // `FillPaint` and `StrokePaint` inputs can rasterize the target element's
    // resolved fill/stroke paint across the filter region.
    const bool drawsElement = instance.visible && !filterHidesElement && !cullDraw;
    renderPaintPatterns(view, registry, instance, drawsElement);

    PaintParams paint = toPaintParams(registry, instance, style);
    applyDrawTimeContextRemaps(paint, instance);
    renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);
    renderer_.setPaint(paint);

    paintRootGroupBackground(registry, entity, instance, paint, filterHidesElement,
                             /*belowFilter=*/true);
    pushFilterStages(entity, static_cast<std::uint32_t>(hasIsolatedLayer) +
                                 static_cast<std::uint32_t>(maskDepth));
    paintRootGroupBackground(registry, entity, instance, paint, filterHidesElement,
                             /*belowFilter=*/false);
    const bool hasViewportClip = pushViewportClip(registry, instance);

    components::ScopedFontResourceRender::recordDraw(registry, entity, cullDraw);
    skipUndrawnMarkerContent(view, registry, instance, filterHidesElement, cullDraw);
    if (drawsElement) {
      drawElementContent(view, registry, instance, entity, style, paint);
    }

    if (HasPendingSubtree(view, registry, instance)) {
      DeferredPop deferred;
      deferred.lastEntity = instance.subtreeInfo->lastRenderedEntity;
      deferred.hasViewportClip = hasViewportClip;
      deferred.hasIsolatedLayer = hasIsolatedLayer;
      deferred.filterLayerCount = filterLayerCount;
      deferred.hasEntityClip = hasEntityClip;
      deferred.maskDepth = maskDepth;
      subtreeMarkers_.push_back(deferred);
    } else {
      if (hasViewportClip) {
        renderer_.popClip();
      }
      popFilterStages(filterLayerCount);
      if (hasEntityClip) {
        renderer_.popClip();
      }
      for (int mi = 0; mi < maskDepth; ++mi) {
        renderer_.popMask();
      }
      if (hasIsolatedLayer) {
        renderer_.popIsolatedLayer();
      }
    }

    // Pop deferred subtree layers when we reach their last entity.
    while (!subtreeMarkers_.empty() && subtreeMarkers_.back().lastEntity == entity) {
      const DeferredPop& deferred = subtreeMarkers_.back();
      if (deferred.hasViewportClip) {
        renderer_.popClip();
      }
      popFilterStages(deferred.filterLayerCount);
      if (deferred.hasEntityClip) {
        renderer_.popClip();
      }
      for (int mi = 0; mi < deferred.maskDepth; ++mi) {
        renderer_.popMask();
      }
      if (deferred.hasIsolatedLayer) {
        renderer_.popIsolatedLayer();
      }
      subtreeMarkers_.pop_back();
    }
  }
}

void RendererDriver::traverseRange(RenderingInstanceView& view, Registry& registry,
                                   Entity startEntity, Entity endEntity) {
  // Advance to the start entity.
  while (!view.done() && view.currentEntity() != startEntity) {
    view.advance();
  }

  // Use a local deferred-pop stack for the marker subtree.
  std::vector<DeferredPop> localDeferred;

  // Draw until (and including) the end entity.
  bool foundEnd = false;
  while (!view.done() && !foundEnd) {
    foundEnd = view.currentEntity() == endEntity;

    const components::RenderingInstanceComponent& instance = view.get();
    const Entity entity = view.currentEntity();
    view.advance();

    const auto& style = instance.styleHandle(registry).get<components::ComputedStyleComponent>();
    if (!style.properties()) {
      popEndedSubtrees(localDeferred, entity);
      continue;
    }

    if (shouldCullEarlyLeaf(registry, instance, style, localDeferred)) {
      components::ScopedFontResourceRender::recordDraw(registry, entity, /*culled=*/true);
      popEndedSubtrees(localDeferred, entity);
      continue;
    }

    // Apply the layer base transform composed with the entity's world transform.
    if (verbose_) {
      const Transform2d combined = instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
      std::cout << "[traverseRange] entity=" << entt::to_integral(entity)
                << " visible=" << instance.visible
                << "\n  surfaceFromCanvas=" << surfaceFromCanvasTransform_
                << "\n  worldFromEntity=" << instance.worldFromEntityTransform
                << "\n  combined=" << combined << "\n";
    }
    renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);

    const auto* filterStages = preparedFilterStagesFor(entity);
    const std::size_t filterLayerCount = filterStages ? filterStages->size() : 0;
    const bool hasFilterLayer = filterLayerCount != 0;
    const bool filterHidesElement = instance.resolvedFilter.has_value() && !filterStages;
    const double opacity = EffectiveEntityOpacity(registry, instance, style, filterHidesElement);
    const MixBlendMode blendMode = style.properties()->mixBlendMode.get().value();
    const Isolation isolation = style.properties()->isolation.get().value();
    const bool hasIsolatedLayer =
        opacity < 1.0 || blendMode != MixBlendMode::Normal || isolation == Isolation::Isolate;
    if (hasIsolatedLayer) {
      renderer_.pushIsolatedLayer(opacity, blendMode);
    }

    int maskDepth = 0;
    if (instance.mask.has_value() && instance.mask->valid()) {
      maskDepth = renderMask(view, registry, instance, *instance.mask);
    }

    // Per SVG spec, apply paint → filter → clip-path → mask.
    const ResolvedClip entityClip = resolveElementClip(instance, style, registry);
    const bool hasEntityClip = !entityClip.empty();
    if (hasEntityClip) {
      renderer_.pushClip(entityClip);
    }

    // Viewport + too-small culling. Safe to skip the draw when (a) we're not
    // inside a filter layer (a filter can pull pixels from outside the
    // original geometry back into view via blur / displacement, so culling
    // filter inputs is unsafe) and (b) we can compute a tight local AABB for
    // the drawable. Groups have no drawable content of their own, so the
    // culling block is a no-op for them; they still push/pop their own
    // clip/filter/isolation layers above.
    bool cullDraw = false;
    if (instance.visible && !filterHidesElement) {
      const bool insideFilterLayer = hasFilterLayer || hasOpenFilterLayer(localDeferred);
      if (!insideFilterLayer) {
        if (const auto deviceBounds = CullableDeviceBounds(
                registry, instance,
                components::ShapeSystem::geometryHandle(instance.styleHandle(registry)), style,
                ShapeNonScalingStrokeMode(instance, style), instance.worldFromEntityTransform,
                surfaceFromCanvasTransform_);
            deviceBounds.has_value()) {
          cullDraw = cullsSurfaceBox(*deviceBounds);
        }
      }
    }

    // Render pattern subtrees and set paint before pushing filter stages so
    // `FillPaint` and `StrokePaint` inputs can rasterize the target element's
    // resolved fill/stroke paint across the filter region.
    const bool drawsElement = instance.visible && !filterHidesElement && !cullDraw;
    renderPaintPatterns(view, registry, instance, drawsElement);

    PaintParams paint = toPaintParams(registry, instance, style);
    applyDrawTimeContextRemaps(paint, instance);
    renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);
    renderer_.setPaint(paint);

    pushFilterStages(entity, static_cast<std::uint32_t>(hasIsolatedLayer) +
                                 static_cast<std::uint32_t>(maskDepth));
    const bool hasViewportClip = pushViewportClip(registry, instance);

    components::ScopedFontResourceRender::recordDraw(registry, entity, cullDraw);
    skipUndrawnMarkerContent(view, registry, instance, filterHidesElement, cullDraw);
    if (drawsElement) {
      drawElementContent(view, registry, instance, entity, style, paint);
    }

    DeferredPop deferred;
    deferred.lastEntity = instance.subtreeInfo ? instance.subtreeInfo->lastRenderedEntity : entity;
    deferred.hasViewportClip = hasViewportClip;
    deferred.hasIsolatedLayer = hasIsolatedLayer;
    deferred.filterLayerCount = filterLayerCount;
    deferred.hasEntityClip = hasEntityClip;
    deferred.maskDepth = maskDepth;
    localDeferred.push_back(deferred);

    popEndedSubtrees(localDeferred, entity);
  }
}

void RendererDriver::paintRootGroupBackground(
    Registry& registry, Entity entity, const components::RenderingInstanceComponent& instance,
    const PaintParams& paint, bool filterHidesElement, bool belowFilter) {
  // A root hidden by an unusable filter renders nothing, so its group holds no background. An
  // OpenType SVG glyph document or external `<use>` target has no canvas and paints none. Each
  // traversal calls this once below the filter layers and once inside them; only the call matching
  // RootBackgroundIsBelowFilter paints.
  if (entity != registry.ctx().get<components::SVGDocumentContext>().rootEntity ||
      filterHidesElement || drawingWithoutCanvas_ ||
      belowFilter != RootBackgroundIsBelowFilter(registry, instance) ||
      PaintRootBackground(renderer_, registry, surfaceFromCanvasTransform_, entity) == entt::null) {
    return;
  }
  renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);
  renderer_.setPaint(paint);
}

std::optional<Box2d> RendererDriver::CanvasBackgroundRect(Registry& registry, Entity firstEntity) {
  const std::optional<RootCanvasBackground> background =
      ResolveRootCanvasBackground(registry, firstEntity);
  if (!background.has_value()) {
    return std::nullopt;
  }
  return background->canvasRect;
}

int RendererDriver::LastDrawOrderOfDrawnContent(
    Registry& registry, const components::RenderingInstanceComponent& instance) {
  return DrawnContentLastDrawOrder(registry, instance);
}

void RendererDriver::skipDrawnContent(RenderingInstanceView& view, Registry& registry,
                                      const components::SubtreeInfo& subtree) {
  const auto* lastInstance =
      registry.try_get<components::RenderingInstanceComponent>(subtree.lastRenderedEntity);
  if (lastInstance == nullptr) {
    skipUntil(view, subtree.lastRenderedEntity);
    return;
  }
  int lastDrawOrder = lastInstance->drawOrder;
  while (!view.done()) {
    const auto& instance =
        registry.get<components::RenderingInstanceComponent>(view.currentEntity());
    if (instance.drawOrder > lastDrawOrder) {
      break;
    }
    lastDrawOrder = std::max(lastDrawOrder, ContentLastDrawOrder(registry, instance));
    view.advance();
  }
}

void RendererDriver::skipUntil(RenderingInstanceView& view, Entity endEntity) {
  while (!view.done()) {
    const bool isEnd = view.currentEntity() == endEntity;
    view.advance();
    if (isEnd) {
      break;
    }
  }
}

Transform2d RendererDriver::resolveRemapEntityFromContextTransform(
    const components::PaintContextRemap& remap, const Transform2d& surfaceFromEntity) const {
  if (!remap.resolveAtDrawTime) {
    return remap.entityFromContextTransform;
  }

  if (markerPaintContexts_.empty()) {
    // Marker content is being drawn outside a marker placement (should not happen); leave the
    // paint in the consuming entity's own space.
    return Transform2d();
  }

  const MarkerPaintContext& markerContext = markerPaintContexts_.back();
  const Transform2d& surfaceFromContext = remap.seededFromStroke
                                              ? markerContext.surfaceFromStrokeContextTransform
                                              : markerContext.surfaceFromFillContextTransform;
  // Context space -> surface, then surface -> entity local.
  return surfaceFromContext * surfaceFromEntity.inverse();
}

components::ResolvedPaintServer RendererDriver::resolvePaintContextRemap(
    const components::ResolvedPaintServer& paint, const Transform2d& surfaceFromEntity) const {
  const auto* ref = std::get_if<components::PaintResolvedReference>(&paint);
  if (!ref || !ref->contextRemap || !ref->contextRemap->resolveAtDrawTime) {
    return paint;
  }

  components::PaintResolvedReference concrete = *ref;
  concrete.contextRemap->entityFromContextTransform =
      resolveRemapEntityFromContextTransform(*ref->contextRemap, surfaceFromEntity);
  concrete.contextRemap->resolveAtDrawTime = false;
  return concrete;
}

void RendererDriver::applyDrawTimeContextRemaps(
    PaintParams& paint, const components::RenderingInstanceComponent& instance) const {
  const Transform2d surfaceFromEntity =
      instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
  paint.fill = resolvePaintContextRemap(paint.fill, surfaceFromEntity);
  paint.stroke = resolvePaintContextRemap(paint.stroke, surfaceFromEntity);
  paint.spanContextFill = resolvePaintContextRemap(paint.spanContextFill, surfaceFromEntity);
  paint.spanContextStroke = resolvePaintContextRemap(paint.spanContextStroke, surfaceFromEntity);
}

namespace {

/// Resolve a mask region using the mask's definition viewport (for `userSpaceOnUse`) or the
/// masked element's bounds (for `objectBoundingBox`).
std::optional<Box2d> MaskRegionBounds(EntityHandle maskHandle,
                                      const components::MaskComponent& mask,
                                      const Box2d& shapeLocalBounds) {
  const bool objectBoundingBox = mask.maskUnits == MaskUnits::ObjectBoundingBox;
  const Box2d maskUnitsBounds = objectBoundingBox
                                    ? shapeLocalBounds
                                    : components::LayoutSystem().getViewBoxAround(maskHandle);
  const FontMetrics maskFontMetrics =
      maskHandle.valid() ? components::LayoutSystem::resolveFontMetrics(
                               *maskHandle.registry(), maskHandle.entity(), maskUnitsBounds)
                         : FontMetrics();

  const Lengthd x = mask.x.value_or(Lengthd(-10.0, Lengthd::Unit::Percent));
  const Lengthd y = mask.y.value_or(Lengthd(-10.0, Lengthd::Unit::Percent));
  const Lengthd width = mask.width.value_or(Lengthd(120.0, Lengthd::Unit::Percent));
  const Lengthd height = mask.height.value_or(Lengthd(120.0, Lengthd::Unit::Percent));

  // In an objectBoundingBox coordinate system, unitless values are fractions of the target
  // bounds and positions are relative to its origin. Percentages use the same origin, while
  // absolute lengths retain their CSS pixel conversion. The default -10%/-10%/120%/120%
  // region is real clipping state too, rather than an unbounded auto region.
  const auto resolveMaskLength = [&](const Lengthd& length, Lengthd::Extent extent,
                                     bool isPosition) {
    const double extentPixels =
        extent == Lengthd::Extent::X ? maskUnitsBounds.width() : maskUnitsBounds.height();
    double pixels = objectBoundingBox && length.unit == Lengthd::Unit::None
                        ? length.value * extentPixels
                        : length.toPixels(maskUnitsBounds, maskFontMetrics, extent);
    if (objectBoundingBox && isPosition) {
      pixels +=
          extent == Lengthd::Extent::X ? maskUnitsBounds.topLeft.x : maskUnitsBounds.topLeft.y;
    }
    return pixels;
  };

  const double xPx = resolveMaskLength(x, Lengthd::Extent::X, true);
  const double yPx = resolveMaskLength(y, Lengthd::Extent::Y, true);
  const double wPx = resolveMaskLength(width, Lengthd::Extent::X, false);
  const double hPx = resolveMaskLength(height, Lengthd::Extent::Y, false);
  return Box2d::FromXYWH(xPx, yPx, wPx, hPx);
}

/// Read the mask's resolved type and color space without changing cascade behavior.
std::pair<MaskType, ColorInterpolation> MaskPaintOptions(EntityHandle maskHandle) {
  MaskType maskType = MaskType::Luminance;
  ColorInterpolation colorInterpolation = ColorInterpolation::SRGB;
  if (const auto* maskStyle = maskHandle.try_get<components::ComputedStyleComponent>();
      maskStyle != nullptr && maskStyle->properties()) {
    maskType = maskStyle->properties()->maskType.get().value_or(MaskType::Luminance);
    colorInterpolation =
        maskStyle->properties()->colorInterpolation.get().value_or(ColorInterpolation::SRGB);
  }
  return {maskType, colorInterpolation};
}

/// Work in surface pixels. A three-pixel guard covers the analytic AA fringe, the adjacent
/// sample footprint of the mask composite, and rounding when Geode narrows its coordinates.
constexpr double kMaskInteriorMargin = 3.0;
constexpr double kMaximumMaskProofCoordinate = 8192.0;

bool SafeMaskProofPoint(const Vector2d& point) {
  return std::abs(point.x) <= kMaximumMaskProofCoordinate &&
         std::abs(point.y) <= kMaximumMaskProofCoordinate;
}

bool SafeMaskProofTransform(const Transform2d& surfaceFromEntity) {
  return surfaceFromEntity.data[1] == 0 && surfaceFromEntity.data[2] == 0 &&
         surfaceFromEntity.data[0] >= 0.0625 && surfaceFromEntity.data[0] <= 16 &&
         surfaceFromEntity.data[3] >= 0.0625 && surfaceFromEntity.data[3] <= 16 &&
         SafeMaskProofPoint(surfaceFromEntity.translation());
}

bool HullMissesMaskViewport(std::span<const Vector2d> points, const Box2d& viewport) {
  Box2d hull = Box2d::CreateEmpty(points.front());
  for (const Vector2d& point : points) {
    hull.addPoint(point);
  }
  return hull.bottomRight.x < viewport.topLeft.x || hull.topLeft.x > viewport.bottomRight.x ||
         hull.bottomRight.y < viewport.topLeft.y || hull.topLeft.y > viewport.bottomRight.y;
}

void AccumulateChordWinding(const Vector2d& first, const Vector2d& last, const Vector2d& point,
                            int& winding) {
  if ((first.y > point.y) != (last.y > point.y)) {
    const double side =
        (last.x - first.x) * (point.y - first.y) - (last.y - first.y) * (point.x - first.x);
    if ((side > 0) == (last.y > first.y)) {
      winding += (last.y > first.y) ? 1 : -1;
    }
  }
}

/// Both the Bézier and the replacement chord lie in their control hull. If it is
/// disjoint from the inflated viewport, replacing it cannot change interior winding.
bool ProveMaskSegment(std::array<Vector2d, 4> points, std::size_t count, const Box2d& viewport,
                      int& winding) {
  const Vector2d center = (viewport.topLeft + viewport.bottomRight) * 0.5;
  if (HullMissesMaskViewport(std::span(points).first(count), viewport)) {
    AccumulateChordWinding(points[0], points[count - 1], center, winding);
    return true;
  }
  if (count == 2) {
    // The line supporting this segment separates its hull from the rectangle even when
    // their axis-aligned boxes overlap. Leave a small guard around the arithmetic.
    const Vector2d direction = points[1] - points[0];
    const Vector2d fromStart = center - points[0];
    const Vector2d halfExtent = (viewport.bottomRight - viewport.topLeft) * 0.5;
    const double distance = std::abs(direction.x * fromStart.y - direction.y * fromStart.x);
    const double radius =
        std::abs(direction.x) * halfExtent.y + std::abs(direction.y) * halfExtent.x;
    if (distance <= radius + 1e-6) {
      return false;
    }
    AccumulateChordWinding(points[0], points[1], center, winding);
    return true;
  }
  // At most one de Casteljau split. An inconclusive hull always uses normal masking.
  std::array<Vector2d, 4> left;
  std::array<Vector2d, 4> right;
  left[0] = points[0];
  right[count - 1] = points[count - 1];
  for (std::size_t depth = 1; depth < count; ++depth) {
    for (std::size_t i = 0; i < count - depth; ++i) {
      points[i] = (points[i] + points[i + 1]) * 0.5;
    }
    left[depth] = points[0];
    right[count - 1 - depth] = points[count - 1 - depth];
  }
  if (!HullMissesMaskViewport(std::span(left).first(count), viewport) ||
      !HullMissesMaskViewport(std::span(right).first(count), viewport)) {
    return false;
  }
  AccumulateChordWinding(left[0], left[count - 1], center, winding);
  AccumulateChordWinding(right[0], right[count - 1], center, winding);
  return true;
}

std::size_t MaskSegmentPointCount(Path::Verb verb) {
  switch (verb) {
    case Path::Verb::LineTo: return 1;
    case Path::Verb::QuadTo: return 2;
    case Path::Verb::CurveTo: return 3;
    default: return 0;
  }
}

bool IsShortClosedMaskContour(const Path& path, const Transform2d& surfaceFromPath) {
  const auto commands = path.commands();
  return commands.size() >= 4 && commands.size() <= 64 && !path.points().empty() &&
         commands.front().verb == Path::Verb::MoveTo && commands.front().pointIndex == 0 &&
         commands.back().verb == Path::Verb::ClosePath && SafeMaskProofTransform(surfaceFromPath);
}

bool ReadMaskSegmentControls(std::span<const Vector2d> points, std::size_t first, std::size_t count,
                             const Transform2d& surfaceFromPath,
                             std::array<Vector2d, 4>& controls) {
  if (count == 0 || first > points.size() || count > points.size() - first) {
    return false;
  }
  for (std::size_t i = 0; i < count; ++i) {
    const Vector2d local = points[first + i];
    controls[i + 1] = surfaceFromPath.transformPosition(local);
    if (!SafeMaskProofPoint(local) || !SafeMaskProofPoint(controls[i + 1])) {
      return false;
    }
  }
  return true;
}

bool ClosedMaskContourCoversViewport(const Path& path, const Transform2d& surfaceFromPath,
                                     const Box2d& viewport, FillRule fillRule) {
  if (!IsShortClosedMaskContour(path, surfaceFromPath)) {
    return false;
  }
  const auto commands = path.commands();
  const auto points = path.points();
  const Vector2d first = surfaceFromPath.transformPosition(points.front());
  if (!SafeMaskProofPoint(points.front()) || !SafeMaskProofPoint(first)) {
    return false;
  }
  Vector2d current = first;
  int winding = 0;
  for (const Path::Command& command : commands.subspan(1, commands.size() - 2)) {
    const std::size_t count = MaskSegmentPointCount(command.verb);
    std::array<Vector2d, 4> controls{current};
    if (!ReadMaskSegmentControls(points, command.pointIndex, count, surfaceFromPath, controls) ||
        !ProveMaskSegment(controls, count + 1, viewport, winding)) {
      return false;
    }
    current = controls[count];
  }
  return ProveMaskSegment({current, first}, 2, viewport, winding) &&
         (fillRule == FillRule::EvenOdd ? winding % 2 != 0 : winding != 0);
}

bool MaskProofNodeIsNeutral(const components::RenderingInstanceComponent& node,
                            const components::ComputedStyleComponent* style) {
  return style && style->properties() && HasNeutralLeafCompositing(*style) && !node.hasClipPath() &&
         !node.clipRect && !node.mask && !node.resolvedFilter && !HasMarkers(node) &&
         node.textSpanRoot == entt::null &&
         !std::holds_alternative<components::PaintResolvedReference>(node.resolvedFill) &&
         !std::holds_alternative<components::PaintResolvedReference>(node.resolvedStroke);
}

bool OpaqueMaskFill(const components::RenderingInstanceComponent& node,
                    const components::ComputedStyleComponent& style, MaskType type) {
  const auto* fill = std::get_if<PaintServer::Solid>(&node.resolvedFill);
  if (!node.visible || !fill || !std::holds_alternative<PaintServer::None>(node.resolvedStroke) ||
      style.properties()->fillOpacity.get().value() != 1.0) {
    return false;
  }
  const css::RGBA color = fill->color.resolve(ResolvedCurrentColor(*style.properties()), 1.0f);
  return type == MaskType::Alpha ? color.a == 255 : color == css::RGBA();
}

bool IsMaskProofWrapper(ElementType type) {
  return type == ElementType::Use || type == ElementType::Mask || type == ElementType::G;
}

const components::ElementTypeComponent* KnownMaskProofType(const EntityHandle& data) {
  return data.all_of<components::ExternalUseComponent>()
             ? nullptr
             : data.try_get<components::ElementTypeComponent>();
}

bool MaskSubtreeIsOpaque(RenderingInstanceView& view, Registry& registry,
                         const components::SubtreeInfo& subtree, MaskType maskType,
                         const Transform2d& surfaceFromMask, const Box2d& viewport) {
  bool foundPath = false;
  for (int depth = 0; depth < 4 && !view.done(); ++depth, view.advance()) {
    const auto& node = view.get();
    const EntityHandle styleHandle = node.styleHandle(registry);
    const auto* style = styleHandle.try_get<components::ComputedStyleComponent>();
    const EntityHandle data = node.dataHandle(registry);
    const auto* type = KnownMaskProofType(data);
    if (!type || !MaskProofNodeIsNeutral(node, style)) {
      return false;
    }
    if (const auto* path = components::ShapeSystem::geometryHandle(styleHandle)
                               .try_get<components::ComputedPathComponent>()) {
      if (foundPath || !OpaqueMaskFill(node, *style, maskType) ||
          !ClosedMaskContourCoversViewport(path->spline,
                                           node.worldFromEntityTransform * surfaceFromMask,
                                           viewport, style->properties()->fillRule.get().value())) {
        return false;
      }
      foundPath = true;
    } else if (!IsMaskProofWrapper(type->type())) {
      return false;
    }
    if (view.currentEntity() == subtree.lastRenderedEntity) {
      return foundPath;
    }
  }
  return false;
}

std::optional<components::MaskComponent> UserSpaceMaskForProof(
    const components::ResolvedMask& mask) {
  if (!mask.reference.handle.valid()) {
    return std::nullopt;
  }
  const auto component = components::PresentedMaskComponent(*mask.reference.handle.registry(),
                                                            mask.reference.handle.entity());
  return component && component->maskUnits == MaskUnits::UserSpaceOnUse &&
                 component->maskContentUnits == MaskContentUnits::UserSpaceOnUse
             ? component
             : std::nullopt;
}

bool ValidDamageMaskInteriorInputs(const Box2d& cullingBounds, const Box2d& region,
                                   const Transform2d& surfaceFromHost) {
  return SafeMaskProofTransform(surfaceFromHost) && SafeMaskProofPoint(cullingBounds.topLeft) &&
         SafeMaskProofPoint(cullingBounds.bottomRight) && cullingBounds.width() > 0 &&
         cullingBounds.height() > 0 && SafeMaskProofPoint(region.topLeft) &&
         SafeMaskProofPoint(region.bottomRight);
}

std::optional<Box2d> DamageMaskInteriorViewport(const Box2d& cullingBounds, const Box2d& region,
                                                const Transform2d& surfaceFromHost) {
  if (!ValidDamageMaskInteriorInputs(cullingBounds, region, surfaceFromHost)) {
    return std::nullopt;
  }
  const Vector2d margin(kMaskInteriorMargin, kMaskInteriorMargin);
  const Box2d target(cullingBounds.topLeft - margin, cullingBounds.bottomRight + margin);
  const Vector2d regionMin = surfaceFromHost.transformPosition(region.topLeft);
  const Vector2d regionMax = surfaceFromHost.transformPosition(region.bottomRight);
  return regionMin.x < target.topLeft.x && regionMin.y < target.topLeft.y &&
                 regionMax.x > target.bottomRight.x && regionMax.y > target.bottomRight.y
             ? std::optional(target)
             : std::nullopt;
}

void PushMaskWithColorSpace(RendererInterface& renderer, const std::optional<Box2d>& bounds,
                            MaskType maskType, ColorInterpolation colorInterpolation) {
  if (colorInterpolation == ColorInterpolation::LinearRGB) {
    renderer.pushMask(bounds, maskType, colorInterpolation);
  } else {
    renderer.pushMask(bounds, maskType);
  }
}

void LogVerboseMaskStep(std::size_t chainSize, const std::optional<Box2d>& maskBounds,
                        const Transform2d& surfaceFromCanvas, const Transform2d& worldFromEntity,
                        MaskContentUnits maskContentUnits) {
  std::cout << "[renderMask] chain depth=" << chainSize
            << " maskBounds=" << (maskBounds ? "yes" : "none")
            << "\n  surfaceFromCanvas=" << surfaceFromCanvas
            << "\n  worldFromEntity=" << worldFromEntity << "\n  maskContentUnits="
            << (maskContentUnits == MaskContentUnits::ObjectBoundingBox ? "OBB" : "userSpace")
            << "\n";
}

bool MarkerNeedsOverflowClip(EntityHandle markerHandle) {
  const auto& markerStyle = markerHandle.get<components::ComputedStyleComponent>();
  const Overflow overflow = markerStyle.properties()->overflow.get().value();
  return overflow != Overflow::Visible && overflow != Overflow::Auto;
}

}  // namespace

int RendererDriver::renderRangeMask(RenderingInstanceView& view, Registry& registry,
                                    const components::RenderingInstanceComponent& instance,
                                    const components::ComputedStyleComponent& style, Entity entity,
                                    Entity first, Entity last) {
  // An opted-in complete damage owner is first on a newly cleared target. Its normal
  // blending sees the same transparent backdrop as the mask content texture.
  if (allowDamageMaskElisionInRange_ && entity == first && !instance.clipRect &&
      HasNeutralLeafCompositing(style) && !instance.hasClipPath() && !instance.resolvedFilter &&
      instance.subtreeLastEntity == last && skipOpaqueDamageMask(view, registry, instance)) {
    return 0;
  }
  return renderMask(view, registry, instance, *instance.mask);
}

bool RendererDriver::skipOpaqueDamageMask(RenderingInstanceView& view, Registry& registry,
                                          const components::RenderingInstanceComponent& instance) {
  const auto& mask = *instance.mask;
  if (!IsSingleDefaultMaskLayer(mask) || !mask.subtreeInfo || view.done() ||
      view.currentEntity() != mask.subtreeInfo->firstRenderedEntity ||
      externalUseStyleWork_->rejected()) {
    return false;
  }
  const auto maskStyle = UserSpaceMaskForProof(mask);
  if (!maskStyle) {
    return false;
  }
  const Box2d shapeBounds = maskObjectBounds(registry, instance, *maskStyle);
  if (shapeBounds.isEmpty()) {
    return false;
  }
  const auto region = MaskRegionBounds(mask.reference.handle, *maskStyle, shapeBounds);
  const Transform2d surfaceFromHost =
      instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
  const auto target =
      region ? DamageMaskInteriorViewport(cullingSurfaceBounds(), *region, surfaceFromHost)
             : std::nullopt;
  if (!target) {
    return false;
  }
  const auto saved = view.save();
  const MaskType type = MaskPaintOptions(mask.reference.handle).first;
  const bool opaque =
      MaskSubtreeIsOpaque(view, registry, *mask.subtreeInfo, type, surfaceFromHost, *target);
  view.restore(saved);
  if (opaque) {
    skipDrawnContent(view, registry, *mask.subtreeInfo);
  }
  return opaque;
}

void RendererDriver::renderMaskContents(RenderingInstanceView& view, Registry& registry,
                                        const components::RenderingInstanceComponent& instance,
                                        const components::ResolvedMask& mask,
                                        const Box2d& shapeLocalBounds) {
  const bool subtreeAhead =
      registry.get<components::RenderingInstanceComponent>(mask.subtreeInfo->firstRenderedEntity)
          .drawOrder > instance.drawOrder;
  if (!shapeLocalBounds.isEmpty()) {
    RendererDriverTextFrameCache::ScopedRegistryOccurrence textOccurrence(*textFrameCache_,
                                                                          registry);
    if (subtreeAhead) {
      traverseRange(view, registry, mask.subtreeInfo->firstRenderedEntity,
                    mask.subtreeInfo->lastRenderedEntity);
    } else {
      // Shared mask content has already passed the caller's forward-only draw cursor.
      const RenderingInstanceView::SavedState savedPosition = view.save();
      if (view.isFullSnapshot() && view.seek(mask.subtreeInfo->firstRenderedEntity)) {
        traverseRange(view, registry, mask.subtreeInfo->firstRenderedEntity,
                      mask.subtreeInfo->lastRenderedEntity);
        view.restore(savedPosition);
      } else {
        RenderingInstanceView replay(registry);
        traverseRange(replay, registry, mask.subtreeInfo->firstRenderedEntity,
                      mask.subtreeInfo->lastRenderedEntity);
      }
    }
  } else if (subtreeAhead) {
    skipDrawnContent(view, registry, *mask.subtreeInfo);
  }
}

namespace {

struct ResolvedStop {
  double pos = 0.0;
  double r = 0.0;
  double g = 0.0;
  double b = 0.0;
  double a = 0.0;
};

ResolvedStop ConvertCssGradientStop(const CssGradientStop& stop, double gradientLengthPx,
                                    const FontMetrics& fontMetrics, css::RGBA currentColor) {
  const css::RGBA rgba = stop.color.resolve(currentColor, 1.0f);
  ResolvedStop rs;
  rs.r = static_cast<double>(rgba.r) / 255.0;
  rs.g = static_cast<double>(rgba.g) / 255.0;
  rs.b = static_cast<double>(rgba.b) / 255.0;
  rs.a = static_cast<double>(rgba.a) / 255.0;
  if (!stop.position.has_value()) {
    rs.pos = std::numeric_limits<double>::quiet_NaN();
  } else if (!stop.position->hasMathExpr() && stop.position->unit == Lengthd::Unit::Percent) {
    rs.pos = stop.position->value / 100.0;
  } else if (std::isfinite(gradientLengthPx) && gradientLengthPx > 0.0) {
    const Box2d gradBox = Box2d::FromXYWH(0.0, 0.0, gradientLengthPx, gradientLengthPx);
    const double px = stop.position->toPixels(gradBox, fontMetrics, Lengthd::Extent::X);
    rs.pos = std::isfinite(px) ? px / gradientLengthPx : 0.0;
  } else {
    rs.pos = 0.0;
  }
  return rs;
}

void ClampStopPositionsMonotonic(std::vector<ResolvedStop>& resolved) {
  double maxSoFar = resolved.front().pos;
  for (std::size_t i = 1; i < resolved.size(); ++i) {
    if (!std::isnan(resolved[i].pos)) {
      resolved[i].pos = std::max(resolved[i].pos, maxSoFar);
      maxSoFar = resolved[i].pos;
    }
  }
}

void InterpolateMissingStopPositions(std::vector<ResolvedStop>& resolved) {
  std::size_t i = 0;
  while (i < resolved.size()) {
    if (!std::isnan(resolved[i].pos)) {
      ++i;
      continue;
    }
    const std::size_t runStart = i;
    while (i < resolved.size() && std::isnan(resolved[i].pos)) {
      ++i;
    }
    const double startPos = resolved[runStart - 1].pos;
    const double endPos = resolved[i].pos;
    const std::size_t count = i - runStart + 1;
    for (std::size_t k = 0; k < i - runStart; ++k) {
      resolved[runStart + k].pos = startPos + (endPos - startPos) * (static_cast<double>(k + 1) /
                                                                     static_cast<double>(count));
    }
  }
}

std::vector<ResolvedStop> ResolveGradientStops(const std::vector<CssGradientStop>& stops,
                                               double gradientLengthPx,
                                               const FontMetrics& fontMetrics,
                                               css::RGBA currentColor) {
  std::vector<ResolvedStop> resolved;
  resolved.reserve(stops.size());
  for (const CssGradientStop& stop : stops) {
    resolved.push_back(ConvertCssGradientStop(stop, gradientLengthPx, fontMetrics, currentColor));
  }
  if (resolved.empty()) {
    return resolved;
  }
  if (std::isnan(resolved.front().pos)) {
    resolved.front().pos = 0.0;
  }
  if (std::isnan(resolved.back().pos)) {
    resolved.back().pos = 1.0;
  }
  ClampStopPositionsMonotonic(resolved);
  InterpolateMissingStopPositions(resolved);
  return resolved;
}

std::array<double, 4> AveragePremultipliedStopColor(const std::vector<ResolvedStop>& stops) {
  if (stops.empty()) {
    return {0.0, 0.0, 0.0, 0.0};
  }
  if (stops.size() == 1) {
    return {stops[0].r, stops[0].g, stops[0].b, stops[0].a};
  }
  // Per CSS Images 3 section 3.5.3, average stops in premultiplied RGBA space using
  // distance-weighted trapezoidal integration when the stop span is positive, and equal segment
  // weights when the stop span is zero.
  const double totalSpan = stops.back().pos - stops.front().pos;
  const bool useDistanceWeights = std::isfinite(totalSpan) && totalSpan > 0.0;
  double sumPr = 0.0;
  double sumPg = 0.0;
  double sumPb = 0.0;
  double sumPa = 0.0;
  for (std::size_t i = 1; i < stops.size(); ++i) {
    const ResolvedStop& a = stops[i - 1];
    const ResolvedStop& b = stops[i];
    const double weight = useDistanceWeights ? (b.pos - a.pos) : 1.0;
    if (!(weight > 0.0) || !std::isfinite(weight)) {
      continue;
    }
    sumPr += 0.5 * (a.r * a.a + b.r * b.a) * weight;
    sumPg += 0.5 * (a.g * a.a + b.g * b.a) * weight;
    sumPb += 0.5 * (a.b * a.a + b.b * b.a) * weight;
    sumPa += 0.5 * (a.a + b.a) * weight;
  }
  const double denom = useDistanceWeights ? totalSpan : static_cast<double>(stops.size() - 1);
  const double avgA = std::clamp(sumPa / denom, 0.0, 1.0);
  if (avgA <= 0.0) {
    return {0.0, 0.0, 0.0, 0.0};
  }
  return {std::clamp((sumPr / denom) / avgA, 0.0, 1.0),
          std::clamp((sumPg / denom) / avgA, 0.0, 1.0),
          std::clamp((sumPb / denom) / avgA, 0.0, 1.0), avgA};
}

std::array<double, 4> SampleResolvedStops(const std::vector<ResolvedStop>& stops, double t,
                                          bool repeating) {
  if (stops.empty()) {
    return {0.0, 0.0, 0.0, 0.0};
  }
  const double first = stops.front().pos;
  const double last = stops.back().pos;
  if (repeating) {
    if (last > first) {
      const double span = last - first;
      t = first + std::fmod(std::fmod(t - first, span) + span, span);
    } else {
      return AveragePremultipliedStopColor(stops);
    }
  }
  if (t <= first) {
    return {stops.front().r, stops.front().g, stops.front().b, stops.front().a};
  }
  if (t >= last) {
    return {stops.back().r, stops.back().g, stops.back().b, stops.back().a};
  }
  const auto it =
      std::lower_bound(stops.begin() + 1, stops.end(), t,
                       [](const ResolvedStop& stop, double value) { return stop.pos < value; });
  if (it != stops.end()) {
    const ResolvedStop& a = *(it - 1);
    const ResolvedStop& b = *it;
    const double denom = b.pos - a.pos;
    const double u = denom > 0.0 ? (t - a.pos) / denom : 1.0;
    // Interpolate in premultiplied alpha space per CSS Images 4.
    const double pa = a.a + (b.a - a.a) * u;
    if (pa <= 0.0) {
      return {0.0, 0.0, 0.0, 0.0};
    }
    const double pr = (a.r * a.a) + (b.r * b.a - a.r * a.a) * u;
    const double pg = (a.g * a.a) + (b.g * b.a - a.g * a.a) * u;
    const double pb = (a.b * a.a) + (b.b * b.a - a.b * a.a) * u;
    return {std::clamp(pr / pa, 0.0, 1.0), std::clamp(pg / pa, 0.0, 1.0),
            std::clamp(pb / pa, 0.0, 1.0), std::clamp(pa, 0.0, 1.0)};
  }
  return {stops.back().r, stops.back().g, stops.back().b, stops.back().a};
}

double MaskCoverageFromRgba(const std::array<double, 4>& rgba, MaskMode mode) {
  if (mode == MaskMode::Luminance) {
    const double lum = 0.2126 * rgba[0] + 0.7152 * rgba[1] + 0.0722 * rgba[2];
    return std::clamp(lum * rgba[3], 0.0, 1.0);
  }
  return std::clamp(rgba[3], 0.0, 1.0);
}

double ResolvePositionAxis(const RadialClipPath::Position& pos, double containerSize,
                           double tileSize, const FontMetrics& fontMetrics,
                           Lengthd::Extent extent) {
  const double available = containerSize - tileSize;
  double offset = 0.0;
  if (!pos.offset.hasMathExpr() && pos.offset.unit == Lengthd::Unit::Percent) {
    offset = available * (pos.offset.value / 100.0);
  } else {
    const Box2d availableBox = Box2d::FromXYWH(0.0, 0.0, available, available);
    offset = pos.offset.toPixels(availableBox, fontMetrics, extent);
  }
  return pos.fromFarEdge ? (available - offset) : offset;
}

double ResolveCenterAxis(const RadialClipPath::Position& pos, double size, const Box2d& refBox,
                         const FontMetrics& fontMetrics, Lengthd::Extent extent) {
  const double offset = !pos.offset.hasMathExpr() && pos.offset.unit == Lengthd::Unit::Percent
                            ? size * (pos.offset.value / 100.0)
                            : pos.offset.toPixels(refBox, fontMetrics, extent);
  return pos.fromFarEdge ? (size - offset) : offset;
}

struct PreparedCssGradient {
  enum class Kind { None, Linear, Radial, SolidLastStop };
  Kind kind = Kind::None;
  bool repeating = false;
  std::vector<ResolvedStop> stops;
  Vector2d dir;
  double gradLen = 0.0;
  double cx = 0.0;
  double cy = 0.0;
  Vector2d radii;
};

Vector2d ResolveLinearGradientDirection(const CssLinearGradient& lin, double tileW, double tileH) {
  if (lin.directionKind == CssLinearGradient::DirectionKind::ToSideOrCorner) {
    const double vx = static_cast<double>(lin.toX) * tileH;
    const double vy = static_cast<double>(lin.toY) * tileW;
    const double len = std::hypot(vx, vy);
    return (std::isfinite(len) && len > 0.0) ? Vector2d(vx / len, vy / len) : Vector2d(0.0, 1.0);
  }
  const double rad = lin.angleDeg * (std::numbers::pi / 180.0);
  return Vector2d(std::sin(rad), -std::cos(rad));
}

Vector2d ResolveExplicitRadialRadii(const CssRadialGradient& rad, const Box2d& tileBox,
                                    const FontMetrics& fontMetrics) {
  const double rx =
      rad.radiusX ? rad.radiusX->toPixels(tileBox, fontMetrics, Lengthd::Extent::X) : 0.0;
  const double ry =
      rad.radiusY ? rad.radiusY->toPixels(tileBox, fontMetrics, Lengthd::Extent::Y) : rx;
  return Vector2d(rx, ry);
}

Vector2d ResolveRadialGradientRadii(const CssRadialGradient& rad, double cx, double cy,
                                    double tileW, double tileH, const Box2d& tileBox,
                                    const FontMetrics& fontMetrics) {
  if (rad.extent == CssRadialGradient::Extent::Explicit) {
    return ResolveExplicitRadialRadii(rad, tileBox, fontMetrics);
  }
  const bool useFar = rad.extent == CssRadialGradient::Extent::FarthestSide ||
                      rad.extent == CssRadialGradient::Extent::FarthestCorner;
  const bool useCorner = rad.extent == CssRadialGradient::Extent::ClosestCorner ||
                         rad.extent == CssRadialGradient::Extent::FarthestCorner;
  const double dx = useFar ? std::max(std::abs(cx), std::abs(tileW - cx))
                           : std::min(std::abs(cx), std::abs(tileW - cx));
  const double dy = useFar ? std::max(std::abs(cy), std::abs(tileH - cy))
                           : std::min(std::abs(cy), std::abs(tileH - cy));
  if (rad.shape == CssRadialGradient::Shape::Circle) {
    const double r =
        useCorner ? std::hypot(dx, dy) : (useFar ? std::max(dx, dy) : std::min(dx, dy));
    return Vector2d(r, r);
  }
  const double factor = useCorner ? std::numbers::sqrt2 : 1.0;
  return Vector2d(dx * factor, dy * factor);
}

PreparedCssGradient MakeSolidAverageGradient(const std::vector<ResolvedStop>& stops) {
  PreparedCssGradient prepared;
  if (stops.empty()) {
    return prepared;
  }
  prepared.kind = PreparedCssGradient::Kind::SolidLastStop;
  const auto avg = AveragePremultipliedStopColor(stops);
  prepared.stops.push_back(ResolvedStop{0.0, avg[0], avg[1], avg[2], avg[3]});
  return prepared;
}

PreparedCssGradient PrepareLinearCssGradient(const CssLinearGradient& lin, double tileW,
                                             double tileH, double stepX, double stepY,
                                             const FontMetrics& fontMetrics,
                                             css::RGBA currentColor) {
  PreparedCssGradient prepared;
  const Vector2d dir = ResolveLinearGradientDirection(lin, tileW, tileH);
  const double gradLen = std::abs(tileW * dir.x) + std::abs(tileH * dir.y);
  if (!std::isfinite(gradLen) || !(gradLen > 0.0)) {
    return prepared;
  }
  prepared.kind = PreparedCssGradient::Kind::Linear;
  prepared.repeating = lin.repeating;
  prepared.dir = dir;
  prepared.gradLen = gradLen;
  prepared.stops = ResolveGradientStops(lin.stops, gradLen, fontMetrics, currentColor);
  if (lin.repeating && !prepared.stops.empty()) {
    const double repeatSpanLocal =
        (prepared.stops.back().pos - prepared.stops.front().pos) * gradLen;
    const double pixelStepAlongGrad = std::hypot(stepX * dir.x, stepY * dir.y);
    if (!std::isfinite(repeatSpanLocal) || !std::isfinite(pixelStepAlongGrad) ||
        repeatSpanLocal < pixelStepAlongGrad) {
      return MakeSolidAverageGradient(prepared.stops);
    }
  }
  return prepared;
}

PreparedCssGradient PrepareDegenerateRadialCssGradient(const CssRadialGradient& rad,
                                                       const Vector2d& radii,
                                                       const FontMetrics& fontMetrics,
                                                       css::RGBA currentColor) {
  PreparedCssGradient prepared;
  if (rad.stops.empty()) {
    return prepared;
  }
  if (rad.repeating) {
    const double refRadius = std::max(radii.x, radii.y);
    const auto resolved = ResolveGradientStops(rad.stops, refRadius, fontMetrics, currentColor);
    return MakeSolidAverageGradient(resolved);
  }
  prepared.kind = PreparedCssGradient::Kind::SolidLastStop;
  prepared.stops.push_back(
      ConvertCssGradientStop(rad.stops.back(), 0.0, fontMetrics, currentColor));
  return prepared;
}

bool IsSubpixelRepeatingRadial(const std::vector<ResolvedStop>& stops, const Vector2d& radii,
                               double stepX, double stepY) {
  if (stops.empty() || !(stepX > 0.0) || !(stepY > 0.0)) {
    return true;
  }
  const double stopSpan = stops.back().pos - stops.front().pos;
  const double repeatSpanPixelsX = stopSpan * radii.x / stepX;
  const double repeatSpanPixelsY = stopSpan * radii.y / stepY;
  return !std::isfinite(repeatSpanPixelsX) || !std::isfinite(repeatSpanPixelsY) ||
         repeatSpanPixelsX < 1.0 || repeatSpanPixelsY < 1.0;
}

PreparedCssGradient PrepareRadialCssGradient(const CssRadialGradient& rad, double tileW,
                                             double tileH, double stepX, double stepY,
                                             const Box2d& tileBox, const FontMetrics& fontMetrics,
                                             css::RGBA currentColor) {
  PreparedCssGradient prepared;
  const double cx =
      ResolveCenterAxis(rad.center.x, tileW, tileBox, fontMetrics, Lengthd::Extent::X);
  const double cy =
      ResolveCenterAxis(rad.center.y, tileH, tileBox, fontMetrics, Lengthd::Extent::Y);
  if (!std::isfinite(cx) || !std::isfinite(cy)) {
    return prepared;
  }
  const Vector2d radii =
      ResolveRadialGradientRadii(rad, cx, cy, tileW, tileH, tileBox, fontMetrics);
  if (!std::isfinite(radii.x) || !std::isfinite(radii.y) || radii.x < 0.0 || radii.y < 0.0) {
    return prepared;
  }
  if (radii.x == 0.0 || radii.y == 0.0) {
    return PrepareDegenerateRadialCssGradient(rad, radii, fontMetrics, currentColor);
  }
  prepared.kind = PreparedCssGradient::Kind::Radial;
  prepared.repeating = rad.repeating;
  prepared.cx = cx;
  prepared.cy = cy;
  prepared.radii = radii;
  prepared.stops = ResolveGradientStops(rad.stops, radii.x, fontMetrics, currentColor);
  if (rad.repeating && IsSubpixelRepeatingRadial(prepared.stops, radii, stepX, stepY)) {
    return MakeSolidAverageGradient(prepared.stops);
  }
  return prepared;
}

using CssMaskImageRef =
    std::variant<std::monostate, const CssLinearGradient*, const CssRadialGradient*>;

PreparedCssGradient PrepareCssGradient(const CssMaskImageRef& cssImage, double tileW, double tileH,
                                       double stepX, double stepY, const FontMetrics& fontMetrics,
                                       css::RGBA currentColor) {
  if (!std::isfinite(tileW) || !(tileW > 0.0) || !std::isfinite(tileH) || !(tileH > 0.0)) {
    return {};
  }
  const Box2d tileBox = Box2d::FromXYWH(0.0, 0.0, tileW, tileH);
  if (const auto* lin = std::get_if<const CssLinearGradient*>(&cssImage);
      lin != nullptr && *lin != nullptr) {
    return PrepareLinearCssGradient(**lin, tileW, tileH, stepX, stepY, fontMetrics, currentColor);
  }
  if (const auto* rad = std::get_if<const CssRadialGradient*>(&cssImage);
      rad != nullptr && *rad != nullptr) {
    return PrepareRadialCssGradient(**rad, tileW, tileH, stepX, stepY, tileBox, fontMetrics,
                                    currentColor);
  }
  return {};
}

std::array<double, 4> SamplePreparedCssGradient(const PreparedCssGradient& prepared, double tx,
                                                double ty, double tileW, double tileH) {
  if (prepared.kind == PreparedCssGradient::Kind::Linear) {
    const double d = (tx - tileW * 0.5) * prepared.dir.x + (ty - tileH * 0.5) * prepared.dir.y;
    const double t = (d + prepared.gradLen * 0.5) / prepared.gradLen;
    return std::isfinite(t) ? SampleResolvedStops(prepared.stops, t, prepared.repeating)
                            : std::array<double, 4>{0.0, 0.0, 0.0, 0.0};
  }
  if (prepared.kind == PreparedCssGradient::Kind::SolidLastStop) {
    return prepared.stops.empty()
               ? std::array<double, 4>{0.0, 0.0, 0.0, 0.0}
               : std::array<double, 4>{prepared.stops.back().r, prepared.stops.back().g,
                                       prepared.stops.back().b, prepared.stops.back().a};
  }
  if (prepared.kind == PreparedCssGradient::Kind::Radial) {
    const double t =
        std::hypot((tx - prepared.cx) / prepared.radii.x, (ty - prepared.cy) / prepared.radii.y);
    return std::isfinite(t) ? SampleResolvedStops(prepared.stops, t, prepared.repeating)
                            : std::array<double, 4>{0.0, 0.0, 0.0, 0.0};
  }
  return {0.0, 0.0, 0.0, 0.0};
}

Box2d ResolveMaskGeometryBox(Registry& registry,
                             const components::RenderingInstanceComponent& instance,
                             MaskGeometryBox box, const Box2d& fillBox, const Box2d& strokeBox) {
  switch (box) {
    case MaskGeometryBox::FillBox:
    case MaskGeometryBox::PaddingBox:
    case MaskGeometryBox::ContentBox: return fillBox;
    case MaskGeometryBox::StrokeBox:
    case MaskGeometryBox::BorderBox:
    case MaskGeometryBox::NoClip: return strokeBox.isEmpty() ? fillBox : strokeBox;
    case MaskGeometryBox::ViewBox:
      return components::LayoutSystem().getViewBox(instance.dataHandle(registry));
  }
  return fillBox;
}

double CompositeMaskAlpha(double src, double dst, MaskComposite op) {
  switch (op) {
    case MaskComposite::Add: return std::clamp(src + dst * (1.0 - src), 0.0, 1.0);
    case MaskComposite::Subtract: return std::clamp(src * (1.0 - dst), 0.0, 1.0);
    case MaskComposite::Intersect: return std::clamp(src * dst, 0.0, 1.0);
    case MaskComposite::Exclude: return std::clamp(src * (1.0 - dst) + dst * (1.0 - src), 0.0, 1.0);
  }
  return src;
}

void ExpandOptionalBox(std::optional<Box2d>& target, const Box2d& box) {
  if (box.isEmpty()) {
    return;
  }
  if (target) {
    target->addBox(box);
  } else {
    target = box;
  }
}

bool IsFiniteNonEmptyBox(const Box2d& box) {
  return !box.isEmpty() && std::isfinite(box.topLeft.x) && std::isfinite(box.topLeft.y) &&
         std::isfinite(box.bottomRight.x) && std::isfinite(box.bottomRight.y);
}

std::optional<Box2d> ComputeLocalSurfaceBounds(const Box2d& surfaceBounds,
                                               const Transform2d& surfaceFromEntity) {
  if (!IsFiniteNonEmptyBox(surfaceBounds)) {
    return std::nullopt;
  }
  const double det = surfaceFromEntity.determinant();
  if (!std::isfinite(det) || std::abs(det) <= 1e-12) {
    return std::nullopt;
  }
  const Transform2d entityFromSurface = surfaceFromEntity.inverse();
  const Box2d localBounds = entityFromSurface.transformBox(surfaceBounds);
  return IsFiniteNonEmptyBox(localBounds) ? std::optional<Box2d>(localBounds) : std::nullopt;
}

std::optional<Box2d> ComputeTotalMaskBounds(Registry& registry,
                                            const components::RenderingInstanceComponent& instance,
                                            std::span<const components::ResolvedMaskLayer> layers,
                                            const Box2d& viewBox, const Box2d& fillBox,
                                            const Box2d& strokeBox,
                                            const std::optional<Box2d>& localSurfaceBounds,
                                            bool expandNoClipToLocalBoxes) {
  std::optional<Box2d> totalBounds;
  for (const auto& layer : layers) {
    if (layer.clip == MaskGeometryBox::NoClip) {
      if (localSurfaceBounds.has_value()) {
        ExpandOptionalBox(totalBounds, *localSurfaceBounds);
      }
      if (!localSurfaceBounds.has_value() || expandNoClipToLocalBoxes) {
        ExpandOptionalBox(totalBounds, viewBox);
        ExpandOptionalBox(totalBounds, strokeBox.isEmpty() ? fillBox : strokeBox);
      }
    } else {
      ExpandOptionalBox(totalBounds,
                        ResolveMaskGeometryBox(registry, instance, layer.clip, fillBox, strokeBox));
    }
  }
  return totalBounds;
}

bool WrapRepeatCoord(double& coord, double tileSize, MaskRepeatKeyword repeat) {
  if (repeat == MaskRepeatKeyword::NoRepeat) {
    return coord >= 0.0 && coord < tileSize;
  }
  coord = std::fmod(std::fmod(coord, tileSize) + tileSize, tileSize);
  return true;
}

struct MaskLayerTileLayout {
  std::optional<Box2d> clipBox;
  double posX = 0.0;
  double posY = 0.0;
  double tileW = 0.0;
  double tileH = 0.0;
};

MaskLayerTileLayout ResolveMaskLayerTileLayout(
    Registry& registry, const components::RenderingInstanceComponent& instance,
    const components::ResolvedMaskLayer& layer, const Box2d& fillBox, const Box2d& strokeBox,
    const FontMetrics& fontMetrics) {
  MaskLayerTileLayout layout;
  const Box2d originBox =
      ResolveMaskGeometryBox(registry, instance, layer.origin, fillBox, strokeBox);
  if (layer.clip != MaskGeometryBox::NoClip) {
    layout.clipBox = ResolveMaskGeometryBox(registry, instance, layer.clip, fillBox, strokeBox);
  }
  layout.tileW = originBox.width();
  layout.tileH = originBox.height();
  if (layer.size.mode == MaskSize::Mode::Lengths) {
    if (layer.size.width.has_value()) {
      layout.tileW = layer.size.width->toPixels(originBox, fontMetrics, Lengthd::Extent::X);
    }
    if (layer.size.height.has_value()) {
      layout.tileH = layer.size.height->toPixels(originBox, fontMetrics, Lengthd::Extent::Y);
    }
  }
  layout.posX =
      originBox.topLeft.x + ResolvePositionAxis(layer.position.x, originBox.width(), layout.tileW,
                                                fontMetrics, Lengthd::Extent::X);
  layout.posY =
      originBox.topLeft.y + ResolvePositionAxis(layer.position.y, originBox.height(), layout.tileH,
                                                fontMetrics, Lengthd::Extent::Y);
  return layout;
}

int SafeClampedRasterDim(double extent, double scale, int maxDim) {
  if (!std::isfinite(extent) || !(extent > 0.0)) {
    return 0;
  }
  const double safeScale = (std::isfinite(scale) && scale > 1.0) ? scale : 1.0;
  const double scaled = std::ceil(extent * safeScale);
  if (!std::isfinite(scaled) || !(scaled > 0.0)) {
    return maxDim;
  }
  const double clamped = std::clamp(scaled, 1.0, static_cast<double>(maxDim));
  return static_cast<int>(clamped);
}

bool HasFinitePositiveTile(const MaskLayerTileLayout& layout) {
  return std::isfinite(layout.tileW) && layout.tileW > 0.0 && std::isfinite(layout.tileH) &&
         layout.tileH > 0.0 && std::isfinite(layout.posX) && std::isfinite(layout.posY);
}

double SampleMaskLayerAtLocalPoint(const components::ResolvedMaskLayer& layer,
                                   const MaskLayerTileLayout& layout,
                                   const PreparedCssGradient& prepared, double localX,
                                   double localY) {
  if (prepared.kind == PreparedCssGradient::Kind::None || !HasFinitePositiveTile(layout)) {
    return 0.0;
  }
  if (layout.clipBox.has_value() && !layout.clipBox->contains(Vector2d(localX, localY))) {
    return 0.0;
  }
  double tx = localX - layout.posX;
  double ty = localY - layout.posY;
  if (!std::isfinite(tx) || !std::isfinite(ty) ||
      !WrapRepeatCoord(tx, layout.tileW, layer.repeat.x) ||
      !WrapRepeatCoord(ty, layout.tileH, layer.repeat.y)) {
    return 0.0;
  }
  const auto rgba = SamplePreparedCssGradient(prepared, tx, ty, layout.tileW, layout.tileH);
  return MaskCoverageFromRgba(rgba, layer.mode);
}

std::uint64_t CssMaskLayerStopCount(const components::ResolvedMaskLayer& layer) {
  if (const auto* lin = std::get_if<const CssLinearGradient*>(&layer.cssImage);
      lin != nullptr && *lin != nullptr) {
    return std::max<std::uint64_t>(1u, static_cast<std::uint64_t>((*lin)->stops.size()));
  }
  if (const auto* rad = std::get_if<const CssRadialGradient*>(&layer.cssImage);
      rad != nullptr && *rad != nullptr) {
    return std::max<std::uint64_t>(1u, static_cast<std::uint64_t>((*rad)->stops.size()));
  }
  return 1u;
}

std::uint64_t EstimateCssMaskRasterWorkUnits(std::span<const components::ResolvedMaskLayer> layers,
                                             std::uint64_t pixelCount) {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t total = 0;
  for (const auto& layer : layers) {
    const std::uint64_t stops = CssMaskLayerStopCount(layer);
    const std::uint64_t layerWork = (pixelCount > kMax / stops) ? kMax : (pixelCount * stops);
    if (layerWork > kMax - total) {
      return kMax;
    }
    total += layerWork;
  }
  return total;
}

bool IsCancelRequested(const std::function<bool()>* shouldCancel) {
  return shouldCancel != nullptr && *shouldCancel && (*shouldCancel)();
}

bool RasterizeSingleCssMaskLayer(const components::ResolvedMaskLayer& layer,
                                 const MaskLayerTileLayout& layout, const Box2d& outLocalRect,
                                 int pixelW, int pixelH, const FontMetrics& fontMetrics,
                                 css::RGBA currentColor, bool isBottom,
                                 const std::function<bool()>* shouldCancel,
                                 std::vector<double>& accum) {
  const double stepX = outLocalRect.width() / static_cast<double>(pixelW);
  const double stepY = outLocalRect.height() / static_cast<double>(pixelH);
  const PreparedCssGradient prepared =
      (!layer.isNone && layer.isCssImage() && HasFinitePositiveTile(layout))
          ? PrepareCssGradient(layer.cssImage, layout.tileW, layout.tileH, stepX, stepY,
                               fontMetrics, currentColor)
          : PreparedCssGradient{};
  for (int py = 0; py < pixelH; ++py) {
    if (IsCancelRequested(shouldCancel)) {
      return false;
    }
    const double localY = outLocalRect.topLeft.y + (static_cast<double>(py) + 0.5) * stepY;
    for (int px = 0; px < pixelW; ++px) {
      const double localX = outLocalRect.topLeft.x + (static_cast<double>(px) + 0.5) * stepX;
      const double srcAlpha = SampleMaskLayerAtLocalPoint(layer, layout, prepared, localX, localY);
      const std::size_t off = static_cast<std::size_t>(py) * static_cast<std::size_t>(pixelW) +
                              static_cast<std::size_t>(px);
      accum[off] = isBottom ? srcAlpha : CompositeMaskAlpha(srcAlpha, accum[off], layer.composite);
    }
  }
  return true;
}

MaskCompositeMode ToMaskCompositeMode(MaskComposite op) {
  switch (op) {
    case MaskComposite::Add: return MaskCompositeMode::Add;
    case MaskComposite::Subtract: return MaskCompositeMode::Subtract;
    case MaskComposite::Intersect: return MaskCompositeMode::Intersect;
    case MaskComposite::Exclude: return MaskCompositeMode::Exclude;
  }
  return MaskCompositeMode::Add;
}

ImageResource BuildAlphaMaskImageResource(int pixelW, int pixelH,
                                          const std::vector<double>& accum) {
  ImageResource img;
  img.width = pixelW;
  img.height = pixelH;
  img.data.resize(static_cast<std::size_t>(pixelW) * static_cast<std::size_t>(pixelH) * 4u);
  for (std::size_t i = 0; i < accum.size(); ++i) {
    const double clamped = std::isfinite(accum[i]) ? std::clamp(accum[i], 0.0, 1.0) : 0.0;
    const std::uint8_t a = static_cast<std::uint8_t>(std::lround(clamped * 255.0));
    img.data[i * 4 + 0] = 255;
    img.data[i * 4 + 1] = 255;
    img.data[i * 4 + 2] = 255;
    img.data[i * 4 + 3] = a;
  }
  return img;
}

css::RGBA MaskElementCurrentColor(Registry& registry,
                                  const components::RenderingInstanceComponent& instance) {
  const auto* style = instance.styleHandle(registry).try_get<components::ComputedStyleComponent>();
  return (style && style->properties()) ? ResolvedCurrentColor(*style->properties())
                                        : css::RGBA::RGB(0, 0, 0);
}

struct CssMaskRasterContext {
  RendererDriver::CssMaskRasterWorkBudget* workBudget = nullptr;
  RendererDriver::SecurityStats* securityStats = nullptr;
  const std::function<bool()>* shouldCancel = nullptr;
  std::optional<Box2d> localSurfaceBounds;
  bool expandNoClipToLocalBoxes = false;
};

void SetFlag(bool* flag, bool value) {
  if (flag != nullptr) {
    *flag = value;
  }
}

bool ReserveCssMaskRasterWork(const CssMaskRasterContext& context,
                              std::span<const components::ResolvedMaskLayer> layers,
                              std::uint64_t pixelCount) {
  const std::uint64_t workUnits = EstimateCssMaskRasterWorkUnits(layers, pixelCount);
  if (context.workBudget != nullptr && !context.workBudget->reserve(workUnits)) {
    if (context.securityStats != nullptr) {
      context.securityStats->cssMaskRasterRejected = true;
    }
    return false;
  }
  return true;
}

ImageResource RasterizeCssMaskLayers(Registry& registry,
                                     const components::RenderingInstanceComponent& instance,
                                     std::span<const components::ResolvedMaskLayer> layers,
                                     const Box2d& fillBox, const Box2d& strokeBox,
                                     const Transform2d& surfaceFromEntity,
                                     const CssMaskRasterContext& context, Box2d& outLocalRect,
                                     bool* outRejected = nullptr) {
  SetFlag(outRejected, false);
  if (IsCancelRequested(context.shouldCancel)) {
    SetFlag(outRejected, true);
    outLocalRect = Box2d();
    return {};
  }
  const Box2d viewBox = components::LayoutSystem().getViewBox(instance.dataHandle(registry));
  const FontMetrics fontMetrics = components::LayoutSystem::resolveFontMetrics(
      registry, instance.styleHandle(registry).entity(), viewBox);
  const css::RGBA currentColor = MaskElementCurrentColor(registry, instance);

  const auto totalBounds =
      ComputeTotalMaskBounds(registry, instance, layers, viewBox, fillBox, strokeBox,
                             context.localSurfaceBounds, context.expandNoClipToLocalBoxes);
  if (!totalBounds || totalBounds->isEmpty()) {
    outLocalRect = Box2d();
    return {};
  }
  outLocalRect = *totalBounds;

  const double scaleX = std::hypot(surfaceFromEntity.data[0], surfaceFromEntity.data[1]);
  const double scaleY = std::hypot(surfaceFromEntity.data[2], surfaceFromEntity.data[3]);
  constexpr int kMaxMaskRasterDim = 1024;
  const int pixelW = SafeClampedRasterDim(outLocalRect.width(), scaleX, kMaxMaskRasterDim);
  const int pixelH = SafeClampedRasterDim(outLocalRect.height(), scaleY, kMaxMaskRasterDim);
  if (pixelW <= 0 || pixelH <= 0) {
    outLocalRect = Box2d();
    return {};
  }

  const std::uint64_t pixelCount =
      static_cast<std::uint64_t>(pixelW) * static_cast<std::uint64_t>(pixelH);
  if (!ReserveCssMaskRasterWork(context, layers, pixelCount)) {
    SetFlag(outRejected, true);
    outLocalRect = Box2d();
    return {};
  }

  std::vector<double> accum(static_cast<std::size_t>(pixelCount), 0.0);
  for (std::size_t idx = layers.size(); idx-- > 0;) {
    const auto layout = ResolveMaskLayerTileLayout(registry, instance, layers[idx], fillBox,
                                                   strokeBox, fontMetrics);
    if (!RasterizeSingleCssMaskLayer(layers[idx], layout, outLocalRect, pixelW, pixelH, fontMetrics,
                                     currentColor, idx + 1 == layers.size(), context.shouldCancel,
                                     accum)) {
      SetFlag(outRejected, true);
      outLocalRect = Box2d();
      return {};
    }
  }
  return BuildAlphaMaskImageResource(pixelW, pixelH, accum);
}

MaskType ApplyMaskModeOverride(MaskType baseType, MaskMode mode) {
  if (mode == MaskMode::Alpha) {
    return MaskType::Alpha;
  }
  if (mode == MaskMode::Luminance) {
    return MaskType::Luminance;
  }
  return baseType;
}

}  // namespace

int RendererDriver::renderSingleMaskElement(RenderingInstanceView& view, Registry& registry,
                                            const components::RenderingInstanceComponent& instance,
                                            const components::ResolvedMask& mask) {
  const auto layers = mask.layers();
  const EntityHandle maskHandle =
      layers.empty() ? mask.reference.handle : layers[0].reference.handle;
  const auto maskComponent =
      components::PresentedMaskComponent(*maskHandle.registry(), maskHandle.entity());
  if (!maskComponent) {
    return 0;
  }

  const Box2d shapeLocalBounds = maskObjectBounds(registry, instance, *maskComponent);
  const std::optional<Box2d> maskBounds =
      MaskRegionBounds(maskHandle, *maskComponent, shapeLocalBounds);
  auto [maskType, colorInterpolation] = MaskPaintOptions(maskHandle);
  if (!layers.empty()) {
    maskType = ApplyMaskModeOverride(maskType, layers[0].mode);
  }

  if (verbose_) {
    LogVerboseMaskStep(1, maskBounds, surfaceFromCanvasTransform_,
                       instance.worldFromEntityTransform, maskComponent->maskContentUnits);
  }
  PushMaskWithColorSpace(renderer_, maskBounds, maskType, colorInterpolation);

  const Transform2d savedSurfaceFromCanvas = surfaceFromCanvasTransform_;
  surfaceFromCanvasTransform_ = instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
  if (maskComponent->maskContentUnits == MaskContentUnits::ObjectBoundingBox) {
    const Transform2d userSpaceFromMaskContent = Transform2d::Scale(shapeLocalBounds.size()) *
                                                 Transform2d::Translate(shapeLocalBounds.topLeft);
    surfaceFromCanvasTransform_ = userSpaceFromMaskContent * surfaceFromCanvasTransform_;
  }
  if (mask.subtreeInfo.has_value()) {
    renderMaskContents(view, registry, instance, mask, shapeLocalBounds);
  }

  surfaceFromCanvasTransform_ = savedSurfaceFromCanvas;
  renderer_.transitionMaskToContent();
  renderer_.setTransform(instance.worldFromEntityTransform * surfaceFromCanvasTransform_);
  return 1;
}

int RendererDriver::renderCssImageMask(Registry& registry,
                                       const components::RenderingInstanceComponent& instance,
                                       std::span<const components::ResolvedMaskLayer> layers,
                                       const Box2d& fillBox, const Box2d& strokeBox,
                                       const Transform2d& surfaceFromEntity) {
  const bool allNone =
      std::all_of(layers.begin(), layers.end(),
                  [](const components::ResolvedMaskLayer& layer) { return layer.isNone; });
  PushMaskWithColorSpace(renderer_, std::nullopt, MaskType::Alpha, ColorInterpolation::SRGB);
  if (!allNone) {
    Box2d localRect;
    const CssMaskRasterContext rasterContext{
        cssMaskRasterWorkBudget_, securityStats_, activeCancelPoll_,
        ComputeLocalSurfaceBounds(cullingSurfaceBounds(), surfaceFromEntity),
        pushedFilterLayers_ > 0 || insideEnclosingFilterLayer_};
    const ImageResource image =
        RasterizeCssMaskLayers(registry, instance, layers, fillBox, strokeBox, surfaceFromEntity,
                               rasterContext, localRect);
    if (!localRect.isEmpty() && image.width > 0 && image.height > 0) {
      renderer_.setTransform(surfaceFromEntity);
      ImageParams params;
      params.targetRect = localRect;
      params.opacity = 1.0;
      renderer_.drawImage(image, params);
    }
  }
  renderer_.transitionMaskToContent();
  renderer_.setTransform(surfaceFromEntity);
  return 1;
}

void RendererDriver::replayMaskSubtree(RenderingInstanceView& view, Registry& registry,
                                       const components::SubtreeInfo& subtree,
                                       const Box2d& bounds) {
  if (bounds.isEmpty()) {
    return;
  }
  RendererDriverTextFrameCache::ScopedRegistryOccurrence textOccurrence(*textFrameCache_, registry);
  const RenderingInstanceView::SavedState savedPosition = view.save();
  if (view.isFullSnapshot() && view.seek(subtree.firstRenderedEntity)) {
    traverseRange(view, registry, subtree.firstRenderedEntity, subtree.lastRenderedEntity);
    view.restore(savedPosition);
  } else {
    RenderingInstanceView replay(registry);
    traverseRange(replay, registry, subtree.firstRenderedEntity, subtree.lastRenderedEntity);
  }
}

bool DrawSingleCssMaskLayerImage(RendererInterface& renderer, Registry& registry,
                                 const components::RenderingInstanceComponent& instance,
                                 const components::ResolvedMaskLayer& layer, const Box2d& fillBox,
                                 const Box2d& strokeBox, const Transform2d& surfaceFromEntity,
                                 const CssMaskRasterContext& rasterContext) {
  Box2d localRect;
  bool rejected = false;
  const std::span<const components::ResolvedMaskLayer> singleSpan(&layer, 1);
  const ImageResource image =
      RasterizeCssMaskLayers(registry, instance, singleSpan, fillBox, strokeBox, surfaceFromEntity,
                             rasterContext, localRect, &rejected);
  if (rejected) {
    return false;
  }
  if (!localRect.isEmpty() && image.width > 0 && image.height > 0) {
    renderer.setTransform(surfaceFromEntity);
    ImageParams params;
    params.targetRect = localRect;
    params.opacity = 1.0;
    renderer.drawImage(image, params);
  }
  return true;
}

bool RendererDriver::renderMaskLayerIntoActiveTarget(
    RenderingInstanceView& view, Registry& registry,
    const components::RenderingInstanceComponent& instance,
    const components::ResolvedMaskLayer& layer, const Box2d& fillBox, const Box2d& strokeBox,
    const Box2d& coverRect, const Transform2d& surfaceFromEntity) {
  if (layer.isNone) {
    return true;
  }
  if (layer.isCssImage()) {
    const CssMaskRasterContext rasterContext{
        cssMaskRasterWorkBudget_, securityStats_, activeCancelPoll_,
        ComputeLocalSurfaceBounds(cullingSurfaceBounds(), surfaceFromEntity),
        pushedFilterLayers_ > 0 || insideEnclosingFilterLayer_};
    return DrawSingleCssMaskLayerImage(renderer_, registry, instance, layer, fillBox, strokeBox,
                                       surfaceFromEntity, rasterContext);
  }
  if (!layer.isMaskElement()) {
    return true;
  }

  const EntityHandle maskHandle = layer.reference.handle;
  const auto mc = components::PresentedMaskComponent(*maskHandle.registry(), maskHandle.entity());
  if (!mc) {
    return true;
  }
  const Box2d shapeBounds = maskObjectBounds(registry, instance, *mc);
  const std::optional<Box2d> maskBounds = MaskRegionBounds(maskHandle, *mc, shapeBounds);
  auto [maskType, colorInterpolation] = MaskPaintOptions(maskHandle);
  maskType = ApplyMaskModeOverride(maskType, layer.mode);

  renderer_.setTransform(surfaceFromEntity);
  PushMaskWithColorSpace(renderer_, maskBounds, maskType, colorInterpolation);
  const Transform2d savedSurfaceFromCanvas = surfaceFromCanvasTransform_;
  surfaceFromCanvasTransform_ = surfaceFromEntity;
  if (mc->maskContentUnits == MaskContentUnits::ObjectBoundingBox) {
    const Transform2d userFromMask =
        Transform2d::Scale(shapeBounds.size()) * Transform2d::Translate(shapeBounds.topLeft);
    surfaceFromCanvasTransform_ = userFromMask * surfaceFromCanvasTransform_;
  }
  if (layer.subtreeInfo.has_value()) {
    replayMaskSubtree(view, registry, *layer.subtreeInfo, shapeBounds);
  }
  surfaceFromCanvasTransform_ = savedSurfaceFromCanvas;
  renderer_.transitionMaskToContent();
  renderer_.setTransform(surfaceFromEntity);
  PaintParams whitePaint;
  whitePaint.fill = PaintServer::Solid(css::Color(css::RGBA(255, 255, 255, 255)));
  whitePaint.stroke = PaintServer::None();
  whitePaint.opacity = 1.0;
  whitePaint.fillOpacity = 1.0;
  renderer_.setPaint(whitePaint);
  renderer_.drawRect(coverRect, StrokeParams{});
  renderer_.popMask();
  return true;
}

void RendererDriver::skipAheadMaskSubtrees(RenderingInstanceView& view, Registry& registry,
                                           const components::RenderingInstanceComponent& instance,
                                           const components::ResolvedMask& mask) {
  std::vector<components::SubtreeInfo> aheadSubtrees;
  for (const auto& layer : mask.layers()) {
    if (layer.subtreeInfo.has_value() &&
        registry.get<components::RenderingInstanceComponent>(layer.subtreeInfo->firstRenderedEntity)
                .drawOrder > instance.drawOrder) {
      aheadSubtrees.push_back(*layer.subtreeInfo);
    }
  }
  std::sort(aheadSubtrees.begin(), aheadSubtrees.end(),
            [&](const components::SubtreeInfo& a, const components::SubtreeInfo& b) {
              return registry.get<components::RenderingInstanceComponent>(a.firstRenderedEntity)
                         .drawOrder <
                     registry.get<components::RenderingInstanceComponent>(b.firstRenderedEntity)
                         .drawOrder;
            });
  for (const auto& subtree : aheadSubtrees) {
    if (!view.done() && view.currentEntity() == subtree.firstRenderedEntity) {
      skipDrawnContent(view, registry, subtree);
    }
  }
}

Box2d ComputeMaskCoverRect(const Box2d& viewBox, const Box2d& strokeBox,
                           const std::optional<Box2d>& localSurfaceBounds) {
  std::optional<Box2d> coverRect;
  ExpandOptionalBox(coverRect, viewBox);
  ExpandOptionalBox(coverRect, strokeBox);
  if (localSurfaceBounds.has_value()) {
    ExpandOptionalBox(coverRect, *localSurfaceBounds);
  }
  return coverRect.value_or(Box2d());
}

std::uint64_t MaskSubtreeInstanceCount(const Registry& registry,
                                       const components::SubtreeInfo& subtree) {
  const auto& first =
      registry.get<components::RenderingInstanceComponent>(subtree.firstRenderedEntity);
  const auto& last =
      registry.get<components::RenderingInstanceComponent>(subtree.lastRenderedEntity);
  return last.drawOrder >= first.drawOrder
             ? static_cast<std::uint64_t>(last.drawOrder - first.drawOrder) + 1u
             : 1u;
}

bool ReserveMaskLayerReplayBudget(const Registry& registry,
                                  const components::ResolvedMaskLayer& layer,
                                  RendererCssMaskRasterWorkBudget* workBudget,
                                  RendererDriver::SecurityStats* securityStats) {
  if (!layer.isMaskElement() || workBudget == nullptr) {
    return true;
  }
  const std::uint64_t instances =
      layer.subtreeInfo.has_value() ? MaskSubtreeInstanceCount(registry, *layer.subtreeInfo) : 1u;
  if (workBudget->reserveMaskReplay(instances)) {
    return true;
  }
  if (securityStats != nullptr) {
    securityStats->cssMaskRasterRejected = true;
  }
  return false;
}

bool IsIdentityNoneMaskLayer(const components::ResolvedMaskLayer& layer, MaskCompositeMode mode) {
  // A `none` (alpha=0) layer is an identity no-op under `add` (source-over) and `exclude` (xor).
  return layer.isNone && (mode == MaskCompositeMode::Add || mode == MaskCompositeMode::Exclude);
}

void ClearAccumulatedMaskOnRejection(RendererInterface& renderer, bool drewAnyLayer) {
  if (drewAnyLayer) {
    renderer.pushMaskCompositeLayer(MaskCompositeMode::Intersect);
    renderer.popMaskCompositeLayer();
  }
}

int RendererDriver::renderMultiLayerMask(RenderingInstanceView& view, Registry& registry,
                                         const components::RenderingInstanceComponent& instance,
                                         const components::ResolvedMask& mask, const Box2d& fillBox,
                                         const Box2d& strokeBox,
                                         const Transform2d& surfaceFromEntity) {
  // Strictly O(N) iterative, backend-native (GPU-resident on Geode, zero readback) compositing of
  // multi-layer `<mask>` stacks with O(1) extra surfaces.
  const Box2d viewBox = components::LayoutSystem().getViewBox(instance.dataHandle(registry));
  const std::optional<Box2d> localSurfaceBounds =
      ComputeLocalSurfaceBounds(cullingSurfaceBounds(), surfaceFromEntity);
  const Box2d coverRect = ComputeMaskCoverRect(viewBox, strokeBox, localSurfaceBounds);

  const auto layers = mask.layers();
  PushMaskWithColorSpace(renderer_, std::nullopt, MaskType::Alpha, ColorInterpolation::SRGB);
  const bool replayAllowed =
      cssMaskRasterWorkBudget_ == nullptr || !cssMaskRasterWorkBudget_->maskReplayExhausted;
  bool drewAnyLayer = false;
  if (replayAllowed) {
    for (std::size_t idx = layers.size(); idx-- > 0;) {
      if (IsCancelRequested(activeCancelPoll_)) {
        ClearAccumulatedMaskOnRejection(renderer_, drewAnyLayer);
        break;
      }
      const auto& layer = layers[idx];
      const bool isBottom = (idx + 1 == layers.size());
      const MaskCompositeMode mode =
          isBottom ? MaskCompositeMode::Add : ToMaskCompositeMode(layer.composite);
      if (IsIdentityNoneMaskLayer(layer, mode)) {
        continue;
      }
      if (!ReserveMaskLayerReplayBudget(registry, layer, cssMaskRasterWorkBudget_,
                                        securityStats_)) {
        ClearAccumulatedMaskOnRejection(renderer_, drewAnyLayer);
        break;
      }
      renderer_.pushMaskCompositeLayer(mode);
      const bool layerOk = renderMaskLayerIntoActiveTarget(view, registry, instance, layer, fillBox,
                                                           strokeBox, coverRect, surfaceFromEntity);
      renderer_.popMaskCompositeLayer();
      if (!layerOk) {
        ClearAccumulatedMaskOnRejection(renderer_, drewAnyLayer);
        break;
      }
      drewAnyLayer = true;
    }
  }
  renderer_.transitionMaskToContent();
  skipAheadMaskSubtrees(view, registry, instance, mask);
  renderer_.setTransform(surfaceFromEntity);
  return 1;
}

int RendererDriver::renderMask(RenderingInstanceView& view, Registry& registry,
                               const components::RenderingInstanceComponent& instance,
                               const components::ResolvedMask& mask) {
  const auto layers = mask.layers();
  const bool isSingleMaskElement = (layers.empty() && mask.reference.valid()) ||
                                   (layers.size() == 1 && layers[0].isMaskElement());
  if (isSingleMaskElement) {
    return renderSingleMaskElement(view, registry, instance, mask);
  }
  if (layers.empty()) {
    return 0;
  }

  const Box2d fillBox =
      RenderingObjectBoundingBox(registry, instance.styleHandle(registry)).value_or(Box2d());
  const Box2d strokeBox =
      components::ShapeSystem().getStrokeBounds(instance.styleHandle(registry)).value_or(fillBox);
  const Transform2d surfaceFromEntity =
      instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
  const bool hasMaskElement =
      std::any_of(layers.begin(), layers.end(),
                  [](const components::ResolvedMaskLayer& layer) { return layer.isMaskElement(); });
  if (!hasMaskElement) {
    return renderCssImageMask(registry, instance, layers, fillBox, strokeBox, surfaceFromEntity);
  }
  return renderMultiLayerMask(view, registry, instance, mask, fillBox, strokeBox,
                              surfaceFromEntity);
}

void RendererDriver::renderPatternTileContents(RenderingInstanceView& view, Registry& registry,
                                               Entity pattern,
                                               const components::SubtreeInfo& subtree,
                                               bool subtreeAhead,
                                               const PatternTileSurface& surface) {
  struct ActivePatternScope {
    std::vector<ActivePatternTile>& tiles;
    ~ActivePatternScope() { tiles.pop_back(); }
  };
  activePatternTiles_.push_back(ActivePatternTile{&registry, pattern});
  const ActivePatternScope activePattern{activePatternTiles_};

  // A pattern tile has its own coordinate system. Neither a fragment raster window nor the
  // owner frame's damage rectangle describes the content visible inside the tile.
  const Transform2d savedSurfaceFromCanvas =
      std::exchange(surfaceFromCanvasTransform_, surface.surfaceFromCanvas);
  const Vector2d savedRasterFromSurfaceScale =
      std::exchange(rasterFromSurfaceScale_, surface.rasterFromSurfaceScale);
  const std::optional<Vector2i> savedDrawSurfaceSize =
      std::exchange(drawSurfaceSize_, std::nullopt);
  const std::optional<Box2d> savedCullingBounds =
      std::exchange(cullingBounds_, surface.visibleBounds);
  const std::optional<Box2d> savedFullSurfaceBounds =
      std::exchange(fullSurfaceBounds_, surface.visibleBounds);

  RendererDriverTextFrameCache::ScopedRegistryOccurrence textOccurrence(*textFrameCache_, registry);
  if (subtreeAhead) {
    traverseRange(view, registry, subtree.firstRenderedEntity, subtree.lastRenderedEntity);
  } else {
    // Re-render the shared subtree without disturbing the caller's cursor: rewind to the start
    // of the snapshot so traverseRange can locate the (already-passed) subtree entities.
    const RenderingInstanceView::SavedState savedPosition = view.save();
    view.restore(RenderingInstanceView::SavedState{0});
    traverseRange(view, registry, subtree.firstRenderedEntity, subtree.lastRenderedEntity);
    view.restore(savedPosition);
  }

  surfaceFromCanvasTransform_ = savedSurfaceFromCanvas;
  rasterFromSurfaceScale_ = savedRasterFromSurfaceScale;
  drawSurfaceSize_ = savedDrawSurfaceSize;
  cullingBounds_ = savedCullingBounds;
  fullSurfaceBounds_ = savedFullSurfaceBounds;
}

bool RendererDriver::isActivePatternTile(const Registry& registry, Entity pattern) const {
  return std::any_of(activePatternTiles_.begin(), activePatternTiles_.end(),
                     [&](const ActivePatternTile& tile) {
                       return tile.registry == &registry && tile.pattern == pattern;
                     });
}

RendererDriver::PaintBounds RendererDriver::paintBounds(
    Registry& registry, const components::RenderingInstanceComponent& instance) const {
  const EntityHandle styleHandle = instance.styleHandle(registry);
  const auto& style = styleHandle.get<components::ComputedStyleComponent>();
  const Box2d surface = fullSurfaceBounds();
  Box2d full =
      FillAndStrokeBounds(registry, instance, style, ShapeNonScalingStrokeMode(instance, style),
                          surfaceFromCanvasTransform_)
          .value_or(surface);

  const auto* filterStages = preparedFilterStagesFor(styleHandle.entity());
  const bool hasOwnFilter = filterStages != nullptr && !filterStages->empty();
  if (!hasOwnFilter && pushedFilterLayers_ == 0 && !insideEnclosingFilterLayer_) {
    const bool isShape = components::ShapeSystem::geometryHandle(styleHandle)
                             .all_of<components::ComputedPathComponent>();
    return PaintBounds{isShape ? ClampedIntersection(full, surface) : surface, false};
  }

  if (hasOwnFilter) {
    AddFilterRegions(*filterStages, instance.worldFromEntityTransform * surfaceFromCanvasTransform_,
                     full);
  }
  return PaintBounds{full, true};
}

bool RendererDriver::drawPatternWindow(RenderingInstanceView& view, Registry& registry,
                                       const components::RenderingInstanceComponent& instance,
                                       const PlacedPatternTile& tile,
                                       const Transform2d& rasterFromTile) {
  const Transform2d rasterFromSurface = Transform2d::Scale(rasterFromSurfaceScale_);
  const PaintBounds bounds = paintBounds(registry, instance);
  const Vector2d surfaceSize = rasterFromSurface.transformBox(fullSurfaceBounds()).size();
  const std::optional<PatternTileWindow> window = ComputePatternTileWindow(PatternTileWindowParams{
      .tileRect = tile.bounds,
      .deviceFromPattern = rasterFromTile,
      .paintedBounds = rasterFromSurface.transformBox(bounds.box),
      .maxRasterSize = bounds.filtered ? FilteredPatternRasterLimit(surfaceSize)
                                       : kMaxPatternTileRasterDimension,
  });
  if (!window) {
    return false;
  }

  const Vector2d origin = window->rect.topLeft;
  const Box2d windowRect = window->rect.toOrigin();
  if (!renderer_.beginPatternWindow(windowRect,
                                    Transform2d::Translate(origin) * tile.targetFromPattern,
                                    window->rasterSize)) {
    return false;
  }

  bool subtreeAhead = tile.subtreeAhead;
  for (const Vector2d& tileOrigin : window->tileOrigins) {
    const Box2d tileRect = tile.bounds + (tileOrigin - origin);
    const bool needsClip = window->tileOrigins.size() > 1;
    if (needsClip) {
      ResolvedClip clip;
      clip.clipRect = tileRect;
      renderer_.setTransform(Transform2d());
      renderer_.pushClip(clip);
    }
    renderPatternTileContents(
        view, registry, tile.pattern, tile.subtree, subtreeAhead,
        PatternTileSurface{
            .visibleBounds = ClampedIntersection(tileRect, windowRect),
            .surfaceFromCanvas = tile.tileFromContent * Transform2d::Translate(tileRect.topLeft),
            .rasterFromSurfaceScale =
                Vector2d(window->rasterSize.x, window->rasterSize.y) / windowRect.size(),
        });
    subtreeAhead = false;
    if (needsClip) {
      renderer_.popClip();
    }
  }
  return true;
}

bool RendererDriver::drawPatternTile(RenderingInstanceView& view, Registry& registry,
                                     const components::RenderingInstanceComponent& instance,
                                     const PlacedPatternTile& tile) {
  const Transform2d rasterFromTile = tile.targetFromPattern * instance.worldFromEntityTransform *
                                     surfaceFromCanvasTransform_ *
                                     Transform2d::Scale(rasterFromSurfaceScale_);
  if (PatternTileNeedsWindow(tile.bounds, rasterFromTile)) {
    return drawPatternWindow(view, registry, instance, tile, rasterFromTile);
  }
  if (!renderer_.beginPatternTile(tile.bounds, tile.targetFromPattern)) {
    return false;
  }

  const std::optional<PatternTileRasterMetrics> metrics =
      ComputePatternTileRasterMetrics(tile.bounds, rasterFromTile);
  renderPatternTileContents(
      view, registry, tile.pattern, tile.subtree, tile.subtreeAhead,
      PatternTileSurface{
          .visibleBounds = tile.bounds,
          .surfaceFromCanvas = tile.tileFromContent,
          .rasterFromSurfaceScale = metrics ? metrics->rasterFromPatternScale : Vector2d(1.0, 1.0),
      });
  return true;
}

void RendererDriver::renderPattern(RenderingInstanceView& view, Registry& registry,
                                   const components::RenderingInstanceComponent& instance,
                                   const components::PaintResolvedReference& refIn, bool forStroke,
                                   std::optional<std::uint64_t> spanSlot) {
  if (!refIn.subtreeInfo) {
    return;
  }

  const EntityHandle target = refIn.reference.handle;
  if (!target.valid()) {
    return;
  }

  const auto* computedPattern = target.try_get<components::ComputedPatternComponent>();
  if (computedPattern == nullptr) {
    return;
  }

  // Resolve any draw-time context remap (`context-fill` / `context-stroke` inside marker
  // content) into a concrete transform for this placement.
  const Transform2d surfaceFromEntity =
      instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
  const components::ResolvedPaintServer resolvedPaint =
      resolvePaintContextRemap(components::ResolvedPaintServer(refIn), surfaceFromEntity);
  const components::PaintResolvedReference& ref =
      std::get<components::PaintResolvedReference>(resolvedPaint);

  // A context paint shares the context element's pattern subtree, which sits *before* this
  // consumer in draw order and has already been consumed from the view; only inline subtrees
  // (ahead of the cursor) are consumed here.
  const bool subtreeAhead =
      registry.get<components::RenderingInstanceComponent>(ref.subtreeInfo->firstRenderedEntity)
          .drawOrder > instance.drawOrder;
  const auto skipSubtree = [&]() {
    if (subtreeAhead) {
      skipDrawnContent(view, registry, *ref.subtreeInfo);
    }
  };

  // A pending host pattern would override the child's fallback paint.
  if (instance.dataHandle(registry).all_of<components::ExternalUseComponent>()) {
    skipSubtree();
    return;
  }

  Box2d rect = computedPattern->tileRect;
  if (NearZero(rect.width()) || NearZero(rect.height())) {
    skipSubtree();
    return;
  }

  // A pattern already being rendered further up closes a cycle: this layer paints nothing.
  if (isActivePatternTile(registry, target.entity())) {
    skipSubtree();
    return;
  }

  const auto placement =
      ResolvePatternPlacement(registry, instance, ref, target, *computedPattern, rect);

  if (!placement ||
      !drawPatternTile(view, registry, instance,
                       PlacedPatternTile{
                           .pattern = target.entity(),
                           .subtree = *ref.subtreeInfo,
                           .subtreeAhead = subtreeAhead,
                           .bounds = placement->tileBounds,
                           .tileFromContent = placement->patternContentFromPatternTile,
                           .targetFromPattern = placement->targetFromPattern,
                       })) {
    skipSubtree();
    return;
  }

  renderer_.endPatternTile(forStroke, spanSlot);
}

void RendererDriver::renderPaintPatterns(RenderingInstanceView& view, Registry& registry,
                                         const components::RenderingInstanceComponent& instance,
                                         bool drawsElement) {
  for (const bool forStroke : {false, true}) {
    const auto* ref = std::get_if<components::PaintResolvedReference>(
        forStroke ? &instance.resolvedStroke : &instance.resolvedFill);
    if (ref != nullptr && ref->subtreeInfo &&
        ref->reference.handle.try_get<components::ComputedPatternComponent>()) {
      renderPattern(view, registry, instance, *ref, forStroke, std::nullopt);
    }
  }
  if (instance.spanPatternPaints.empty()) {
    return;
  }
  const std::uint64_t slotBase = textFrameCache_->spanPatternSlotBase(registry, instance);
  for (std::size_t slot = 0; slot < instance.spanPatternPaints.size(); ++slot) {
    const components::SpanPatternPaint& span = instance.spanPatternPaints[slot];
    if (drawsElement) {
      renderPattern(view, registry, instance, span.reference, span.forStroke,
                    slotBase | static_cast<std::uint64_t>(slot));
    } else {
      skipPatternContent(view, registry, instance, span.reference);
    }
  }
}

void RendererDriver::skipPatternContent(RenderingInstanceView& view, Registry& registry,
                                        const components::RenderingInstanceComponent& instance,
                                        const components::PaintResolvedReference& ref) {
  if (ref.subtreeInfo.has_value() &&
      registry.get<components::RenderingInstanceComponent>(ref.subtreeInfo->firstRenderedEntity)
              .drawOrder > instance.drawOrder) {
    skipDrawnContent(view, registry, *ref.subtreeInfo);
  }
}

void RendererDriver::drawPathWithPaintOrder(RenderingInstanceView& view, Registry& registry,
                                            const components::RenderingInstanceComponent& instance,
                                            const components::ComputedPathComponent& path,
                                            const components::ComputedStyleComponent& style,
                                            const PaintParams& paint,
                                            const Transform2d& deviceFromLocalForShape) {
  const PaintOrder paintOrder = style.properties()->paintOrder.get().value();
  const PathShape pathShape = toPathShape(
      components::ShapeSystem::geometryHandle(instance.styleHandle(registry)), path, style);

  // `vector-effect: non-scaling-stroke` strokes the centerline in host (root canvas) space, so an
  // anisotropic CTM or shear cannot distort the width or dash geometry. The fill still uses the
  // element's own CTM, so the stroke is drawn as a separate pass with the centerline transformed
  // forward into host space and its paint server remapped there.
  const bool hostSpaceStroke = UseHostSpaceStroke(instance, style, paint);

  // Fast path: canonical order (fill, stroke, markers) is the common case and lets a
  // single drawPath emit both fill and stroke together.
  if (paintOrder == PaintOrder{} && !hostSpaceStroke) {
    renderer_.drawPath(pathShape, paint.strokeParams);
    drawMarkers(view, registry, instance, path, style);
    return;
  }

  for (const PaintComponent component : paintOrder.order) {
    switch (component) {
      case PaintComponent::Fill: {
        PaintParams fillPaint = paint;
        fillPaint.drawFillComponent = true;
        fillPaint.drawStrokeComponent = false;
        renderer_.setPaint(fillPaint);
        renderer_.drawPath(pathShape, fillPaint.strokeParams);
        break;
      }
      case PaintComponent::Stroke: {
        PaintParams strokePaint = paint;
        strokePaint.drawFillComponent = false;
        strokePaint.drawStrokeComponent = true;

        if (hostSpaceStroke) {
          drawHostSpaceStroke(instance, path, pathShape, strokePaint);
        } else {
          renderer_.setPaint(strokePaint);
          renderer_.drawPath(pathShape, strokePaint.strokeParams);
        }
        break;
      }
      case PaintComponent::Markers:
        // Drawing markers sub-traverses the marker shadow tree, which leaves the
        // renderer's transform pointing at the last marker child. Restore the painted
        // shape's transform afterwards so any following fill/stroke pass draws in the
        // correct space.
        drawMarkers(view, registry, instance, path, style);
        renderer_.setTransform(deviceFromLocalForShape);
        break;
    }
  }

  // Restore the combined paint state so subsequent draw calls for this instance
  // (and the post-draw bookkeeping) see the unmodified params.
  renderer_.setPaint(paint);
}

void RendererDriver::drawHostSpaceStroke(const components::RenderingInstanceComponent& instance,
                                         const components::ComputedPathComponent& path,
                                         const PathShape& pathShape,
                                         const PaintParams& strokePaint) {
  // Draw the host-space path with the canvas-to-surface transform only, so the centerline is
  // stroked after the element CTM has been applied.
  const Transform2d hostFromLocal = instance.worldFromEntityTransform;
  const PathShape hostShape{&path.hostSpaceSpline(hostFromLocal), pathShape.fillRule,
                            pathShape.sourceEntity, hostFromLocal, pathShape.allowDeferredGeometry};

  PaintParams remappedPaint = strokePaint;
  if (auto* hostRef = std::get_if<components::PaintResolvedReference>(&remappedPaint.stroke)) {
    hostRef->contextRemap =
        ComposeStrokeHostRemap(hostRef->contextRemap, hostFromLocal, path.localBounds());
  }

  // The restore target is recomputed here rather than taken from the caller: it must match the
  // composition `traverse`/`traverseRange` hand to `setTransform` for this instance, and a
  // following fill pass under `paint-order: stroke fill` draws with whatever is left here.
  const Transform2d deviceFromLocalForShape = hostFromLocal * surfaceFromCanvasTransform_;

  renderer_.setTransform(surfaceFromCanvasTransform_);
  renderer_.setPaint(remappedPaint);
  renderer_.drawPath(hostShape, remappedPaint.strokeParams);
  renderer_.setTransform(deviceFromLocalForShape);
}

void RendererDriver::skipUndrawnMarkerContent(
    RenderingInstanceView& view, Registry& registry,
    const components::RenderingInstanceComponent& instance, bool filterHidesElement,
    bool cullDraw) {
  // A drawn path skips its inline marker content in drawMarkers.
  if (instance.visible && !filterHidesElement && !cullDraw) {
    return;
  }
  skipInlineMarkerContent(view, registry, instance);
}

void RendererDriver::skipInlineMarkerContent(
    RenderingInstanceView& view, Registry& registry,
    const components::RenderingInstanceComponent& instance) {
  if (!HasMarkers(instance)) {
    return;
  }
  // Skip past inline marker definition entities to avoid double-rendering. A subtree is inline
  // when it was instantiated by this shape (drawOrder ahead of the shape); subtrees shared from
  // an earlier instantiation lie behind the cursor and are left alone. Skip to the furthest
  // inline subtree.
  int skipToDrawOrder = instance.drawOrder;
  const auto considerMarkerSubtree = [&](const std::optional<components::ResolvedMarker>& marker) {
    if (!marker.has_value() || !marker->subtreeInfo) {
      return;
    }

    if (registry
            .get<components::RenderingInstanceComponent>(marker->subtreeInfo->firstRenderedEntity)
            .drawOrder <= instance.drawOrder) {
      return;  // Shared subtree instantiated earlier; not inline.
    }

    const int lastDrawOrder =
        registry
            .get<components::RenderingInstanceComponent>(marker->subtreeInfo->lastRenderedEntity)
            .drawOrder;
    skipToDrawOrder = std::max(skipToDrawOrder, lastDrawOrder);
  };
  considerMarkerSubtree(instance.markerStart);
  considerMarkerSubtree(instance.markerMid);
  considerMarkerSubtree(instance.markerEnd);

  // Marker render ranges intentionally exclude nested marker definitions because nested paths
  // render those definitions through drawMarker(). Walk the active traversal snapshot in draw
  // order and extend the cleanup frontier whenever an in-range instance owns another inline
  // marker subtree. Do not scan the registry: it can contain offscreen filter instances that are
  // deliberately absent from this view.
  RenderingInstanceView nestedView = view;
  while (!nestedView.done()) {
    const auto& nestedInstance = nestedView.get();
    if (nestedInstance.drawOrder > skipToDrawOrder) {
      break;
    }

    if (nestedInstance.drawOrder > instance.drawOrder) {
      considerMarkerSubtree(nestedInstance.markerStart);
      considerMarkerSubtree(nestedInstance.markerMid);
      considerMarkerSubtree(nestedInstance.markerEnd);
      // Pattern and mask content drawn by marker content is instantiated after the marker
      // subtree's last entity; it is drawn only through that content, so skip it too.
      skipToDrawOrder = std::max(skipToDrawOrder, ContentLastDrawOrder(registry, nestedInstance));
    }
    nestedView.advance();
  }

  while (!view.done() &&
         registry.get<components::RenderingInstanceComponent>(view.currentEntity()).drawOrder <=
             skipToDrawOrder) {
    view.advance();
  }
}

void RendererDriver::drawMarkers(RenderingInstanceView& view, Registry& registry,
                                 const components::RenderingInstanceComponent& instance,
                                 const components::ComputedPathComponent& path,
                                 const components::ComputedStyleComponent& style) {
  const bool hasMarkerStart = instance.markerStart.has_value();
  const bool hasMarkerMid = instance.markerMid.has_value();
  const bool hasMarkerEnd = instance.markerEnd.has_value();

  if (!hasMarkerStart && !hasMarkerMid && !hasMarkerEnd) {
    return;
  }

  if (path.spline.empty()) {
    skipInlineMarkerContent(view, registry, instance);
    return;
  }

  // The shape referencing the markers is the context element for `context-fill` /
  // `context-stroke` paints inside the marker content (SVG2). Record where each of the shape's
  // paints originated - chaining through the shape's own context remap if its paint was itself
  // inherited - so paint remaps can be resolved per marker placement.
  const Transform2d surfaceFromShape =
      instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
  const auto surfaceFromPaintContext =
      [&](const components::ResolvedPaintServer& paint) -> Transform2d {
    if (const auto* ref = std::get_if<components::PaintResolvedReference>(&paint);
        ref && ref->contextRemap) {
      // Original context -> shape local, then shape local -> surface.
      return resolveRemapEntityFromContextTransform(*ref->contextRemap, surfaceFromShape) *
             surfaceFromShape;
    }
    return surfaceFromShape;
  };

  MarkerPaintContext markerContext;
  markerContext.surfaceFromFillContextTransform = surfaceFromPaintContext(instance.resolvedFill);
  markerContext.surfaceFromStrokeContextTransform =
      surfaceFromPaintContext(instance.resolvedStroke);
  markerPaintContexts_.push_back(markerContext);

  const RenderingInstanceView::SavedState viewSnapshot = view.save();
  const std::vector<Path::Vertex> vertices = path.spline.vertices();

  for (size_t i = 0; i < vertices.size(); ++i) {
    const Path::Vertex& vertex = vertices[i];

    if (i == 0) {
      if (hasMarkerStart) {
        drawMarker(view, registry, instance, instance.markerStart.value(), vertex.point,
                   vertex.orientation, MarkerOrient::MarkerType::Start, style);
      }
    } else if (i == vertices.size() - 1) {
      if (hasMarkerEnd) {
        drawMarker(view, registry, instance, instance.markerEnd.value(), vertex.point,
                   vertex.orientation, MarkerOrient::MarkerType::Default, style);
      }
    } else if (hasMarkerMid) {
      drawMarker(view, registry, instance, instance.markerMid.value(), vertex.point,
                 vertex.orientation, MarkerOrient::MarkerType::Default, style);
    }

    view.restore(viewSnapshot);
  }

  markerPaintContexts_.pop_back();

  skipInlineMarkerContent(view, registry, instance);
}

namespace {

Vector2d MarkerDimensions(const components::ResolvedMarker& marker,
                          const components::MarkerComponent& component, const Box2d& viewport,
                          const FontMetrics& fontMetrics) {
  if (marker.animatedLengths) {
    return {marker.animatedLengths->width, marker.animatedLengths->height};
  }
  return {component.markerWidth.toPixels(viewport, fontMetrics, Lengthd::Extent::X),
          component.markerHeight.toPixels(viewport, fontMetrics, Lengthd::Extent::Y)};
}

Vector2d MarkerReferencePoint(const components::ResolvedMarker& marker,
                              const components::MarkerComponent& component, const Box2d& viewport,
                              const FontMetrics& fontMetrics) {
  if (marker.animatedLengths) {
    return {marker.animatedLengths->refX, marker.animatedLengths->refY};
  }
  return {component.refX.toPixels(viewport, fontMetrics, Lengthd::Extent::X),
          component.refY.toPixels(viewport, fontMetrics, Lengthd::Extent::Y)};
}

/// Returns the marker's viewBox, or std::nullopt when it has none.
std::optional<Box2d> MarkerViewBox(components::LayoutSystem& layoutSystem,
                                   EntityHandle markerHandle) {
  if (!layoutSystem.overridesViewBox(markerHandle)) {
    return std::nullopt;
  }
  return layoutSystem.getViewBox(markerHandle);
}

}  // namespace

void RendererDriver::drawMarker(RenderingInstanceView& view, Registry& registry,
                                const components::RenderingInstanceComponent& instance,
                                const components::ResolvedMarker& marker,
                                const Vector2d& vertexPosition, const Vector2d& direction,
                                MarkerOrient::MarkerType markerOrientType,
                                const components::ComputedStyleComponent& style) {
  const EntityHandle markerHandle = marker.reference.handle;
  const auto markerComponent =
      markerHandle.valid()
          ? components::PresentedMarkerComponent(*markerHandle.registry(), markerHandle.entity())
          : std::nullopt;
  if (!markerComponent) {
    return;
  }

  components::LayoutSystem layoutSystem;
  // Marker percentages resolve against the viewport around the marker definition.
  const Box2d markerPercentViewport = layoutSystem.getViewBoxAround(markerHandle);
  const FontMetrics markerFontMetrics = components::LayoutSystem::resolveFontMetrics(
      *markerHandle.registry(), markerHandle.entity(), markerPercentViewport);
  const Vector2d dimensions =
      MarkerDimensions(marker, *markerComponent, markerPercentViewport, markerFontMetrics);

  if (dimensions.x <= 0.0 || dimensions.y <= 0.0) {
    return;
  }

  const Box2d markerSize = Box2d::FromXYWH(0, 0, dimensions.x, dimensions.y);

  const std::optional<Box2d> markerViewBox = MarkerViewBox(layoutSystem, markerHandle);
  if (components::ViewBoxDisablesRendering(markerViewBox)) {
    return;
  }

  // Per SVG2 §11.6.2, when the marker has a viewBox, refX/refY percentages (and the
  // left/center/right / top/center/bottom keywords the parser maps to percentages) resolve
  // against that viewBox's width/height. Without a viewBox there is no such basis, so they fall
  // back to the referencing element's viewport - the same basis markerWidth/markerHeight use, and
  // the behavior the resvg reference expects (e.g. painting/marker/percent-values).
  const Box2d refPercentViewport = markerViewBox.value_or(markerPercentViewport);
  const Vector2d referencePoint =
      MarkerReferencePoint(marker, *markerComponent, refPercentViewport, markerFontMetrics);
  const PreserveAspectRatio preserveAspectRatio =
      components::PresentedPreserveAspectRatio(*markerHandle.registry(), markerHandle.entity());

  const double angleRadians =
      markerComponent->orient.computeAngleRadians(direction, markerOrientType);

  double markerScale = 1.0;
  if (markerComponent->markerUnits == MarkerUnits::StrokeWidth) {
    const double strokeWidth = ResolvedStrokeWidth(registry, instance, *style.properties());
    markerScale = strokeWidth;
  }

  const Transform2d markerUnitsFromViewBox =
      preserveAspectRatio.elementContentFromViewBoxTransform(markerSize, markerViewBox);

  const Transform2d markerOffsetFromVertex =
      Transform2d::Translate(-referencePoint.x * markerUnitsFromViewBox.data[0],
                             -referencePoint.y * markerUnitsFromViewBox.data[3]);

  const Transform2d vertexFromEntity = Transform2d::Scale(markerScale) *
                                       Transform2d::Rotate(angleRadians) *
                                       Transform2d::Translate(vertexPosition);

  const Transform2d vertexFromWorld =
      vertexFromEntity * instance.worldFromEntityTransform * surfaceFromCanvasTransform_;

  const Transform2d markerUserSpaceFromWorld =
      Transform2d::Scale(markerUnitsFromViewBox.data[0], markerUnitsFromViewBox.data[3]) *
      markerOffsetFromVertex * vertexFromWorld;

  // Save the current layer base transform and override it for the marker subtree.
  const Transform2d savedSurfaceFromCanvas = surfaceFromCanvasTransform_;
  surfaceFromCanvasTransform_ = markerUserSpaceFromWorld;

  // Apply overflow clipping if needed. The clip rect is in the marker's content coordinates, so it
  // turns with the marker.
  const bool needsClip = MarkerNeedsOverflowClip(markerHandle);

  if (needsClip) {
    renderer_.setTransform(markerUserSpaceFromWorld);
    ResolvedClip markerClip;
    // The clip is the marker's viewport (SVG 2 section 13.7.4), which differs from its viewBox
    // whenever preserveAspectRatio letterboxes (`meet`) or crops (`slice`) the content.
    markerClip.clipRect = markerUnitsFromViewBox.inverse().transformBox(markerSize);
    // Where a renderer cannot intersect this clip exactly with an enclosing turned clip, it may
    // keep the enclosing clip and clip to this viewport's device-space bounds; before the marker
    // clip turned with the marker, it was always the device-space bounds of the viewBox rectangle.
    markerClip.boundsFallbackWhenStacked = true;
    renderer_.pushClip(markerClip);
  }

  if (marker.subtreeInfo) {
    RendererDriverTextFrameCache::ScopedRegistryOccurrence textOccurrence(*textFrameCache_,
                                                                          registry);
    // The marker subtree may lie *behind* the caller's cursor when it is shared with an earlier
    // instantiation (e.g. the same shape stamped through several marker branches reuses one
    // cached offscreen subtree). Rewind to the start of the snapshot so traverseRange can locate
    // it, then restore the caller's position - drawMarkers consumes inline subtrees separately.
    const RenderingInstanceView::SavedState savedPosition = view.save();
    view.restore(RenderingInstanceView::SavedState{0});
    traverseRange(view, registry, marker.subtreeInfo->firstRenderedEntity,
                  marker.subtreeInfo->lastRenderedEntity);
    view.restore(savedPosition);
  }

  if (needsClip) {
    renderer_.popClip();
  }

  surfaceFromCanvasTransform_ = savedSurfaceFromCanvas;
}

components::FontResourceGraphCache& RendererDriver::fontCollectionCache() {
  if (!fontCollectionCache_) {
    if (securityStats_) {
      securityStats_->nestedFontResources = {};
    }
    fontCollectionCache_ = std::make_shared<components::FontResourceGraphCache>(
        securityStats_ ? &securityStats_->nestedFontResources : nullptr);
  }
  return *fontCollectionCache_;
}

void RendererDriver::prepareSubDocument(SVGDocument& document) {
  Registry& registry = document.registry();
  // One child registry can be traversed by several external uses with different context paints.
  textFrameCache_->roots.erase(&registry);
  textFrameCache_->shadowStyles.erase(&registry);
  details::DropStaleSubDocumentWarnings(registry);
  const auto* state = registry.ctx().find<components::RenderTreeState>();
  if (!state || !state->hasBeenBuilt || document.hasPendingRenderInvalidation()) {
    components::InvalidateFontResourcePreparation(registry);
  }
  // Warnings from preparing the referenced subtree, such as an unresolved `<use>` inside it, reach
  // the host sink once. A warning dropped by a resource limit, here or in the collecting sink,
  // marks the host sink truncated so it does not look complete; as with any sink limit, the host
  // sink then drops the rest of this draw's warnings. Without a collecting host sink the warnings
  // are held for a later draw with one, and not printed even when verbose, since printing would
  // repeat them for every traversal.
  const bool collecting = warningSink_ != nullptr && warningSink_->isEnabled();
  if (collecting) {
    details::DeliverHeldSubDocumentWarnings(registry, *warningSink_);
  }
  const auto deliver = [&](const ParseWarningSink& warnings) {
    if (collecting) {
      details::ReportSubDocumentWarnings(registry, warnings, *warningSink_);
    } else {
      details::HoldSubDocumentWarnings(registry, warnings);
    }
  };
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, verbose_, warnings, scheduler_);
  deliver(warnings);
  if (components::ExternalUseStyleRetention::RestoreOtherSubtreesIfReadingOutside(registry)) {
    ParseWarningSink restoredWarnings;
    RendererUtils::prepareDocumentForRendering(document, verbose_, restoredWarnings, scheduler_);
    deliver(restoredWarnings);
  }
}

void RendererDriver::prepareDocument(SVGDocument& document) {
  std::ignore = prepareDocumentInterruptibly(document, {});
}

bool RendererDriver::prepareDocumentInterruptibly(SVGDocument& document,
                                                  const std::function<bool()>& shouldCancel) {
  if (warningSink_ != nullptr) {
    return RendererUtils::prepareDocumentForRenderingInterruptibly(
        document, verbose_, *warningSink_, shouldCancel, scheduler_);
  }
  // Without a host sink, only verbose mode pays for formatting warnings.
  ParseWarningSink warnings = verbose_ ? ParseWarningSink() : ParseWarningSink::Disabled();
  const bool prepared = RendererUtils::prepareDocumentForRenderingInterruptibly(
      document, verbose_, warnings, shouldCancel, scheduler_);
  if (prepared) {
    for (const ParseDiagnostic& warning : warnings.warnings()) {
      std::cerr << warning << '\n';
    }
  }
  return prepared;
}

void RendererDriver::recordChildFontDependencies(SVGDocument& child, Entity target,
                                                 Registry& hostRegistry, Entity host) {
  if (!hostRegistry.valid(host)) {
    return;
  }
  auto& paint = hostRegistry.get_or_emplace<components::FontPaintDependenciesComponent>(host);
  paint.prepared = true;
  const auto handle = child.handle();
  const auto previous = std::find_if(
      paint.children.begin(), paint.children.end(),
      [&](const auto& entry) { return entry.document.lock() == handle && entry.target == target; });
  if (previous == paint.children.end() &&
      paint.children.size() >= components::kMaximumFontChildDocuments) {
    paint.resourceLimit = true;
    components::InvalidateFontResourcePreparation(hostRegistry);
    return;
  }
  auto full = fontCollectionCache().collect(handle, target);
  auto rendered = fontCollectionCache().collect(
      handle, target, components::FontResourceGraph::Purpose::RenderedFrame);
  components::ChildFontPaintDependencies snapshot{
      .document = handle,
      .target = target,
      .preparationEpoch =
          child.registry().ctx().emplace<components::FontResourcePreparationState>().epoch,
      .renderScopeToken =
          child.registry().ctx().emplace<components::RenderedFontResourceScope>().token,
      .fontDependencies = std::move(full.dependencies),
      .renderedFontDependencies = std::move(rendered.dependencies),
      .renderedNeedsRender = rendered.needsRender,
      .renderedResourceLimit = rendered.resourceLimit,
      .fontResourceRevision = child.fontResourceRevision(),
      .needsRender = full.needsRender,
      .resourceLimit = full.resourceLimit,
  };
  const bool changed =
      previous == paint.children.end() || !SameChildFontEvidence(*previous, snapshot);
  if (previous == paint.children.end()) {
    paint.children.push_back(std::move(snapshot));
  } else {
    *previous = std::move(snapshot);
  }
  if (changed) {
    components::InvalidateFontResourcePreparation(hostRegistry);
  }
}

bool RendererDriver::beginSubDocumentFontTraversal(const SVGDocumentHandle& child,
                                                   Registry& hostRegistry, Entity hostEntity) {
  if (!activeFontSubDocuments_) {
    activeFontSubDocuments_ = std::make_shared<std::vector<const DocumentState*>>();
    visitedFontSubDocuments_ = std::make_shared<std::vector<const DocumentState*>>();
  }
  if (child) {
    // The handle already carries the same weak identity as SVGDocumentContext. Avoid
    // consulting a child registry before entering its document access scope.
    observePreparedFilterImageDocument(child);
  }
  if (!child || &child->registry() == &hostRegistry ||
      externalUseStyleWork_->isRegistryActive(child->registry()) ||
      VectorContains(*activeFontSubDocuments_, child.get()) ||
      (!VectorContains(*visitedFontSubDocuments_, child.get()) &&
       visitedFontSubDocuments_->size() >= components::kMaximumFontChildDocuments)) {
    auto& paint =
        hostRegistry.get_or_emplace<components::FontPaintDependenciesComponent>(hostEntity);
    paint.prepared = true;
    paint.resourceLimit = true;
    return false;
  }
  VectorInsertUnique(*visitedFontSubDocuments_, child.get());
  VectorInsertUnique(*activeFontSubDocuments_, child.get());
  return true;
}

namespace {

/// Which frame allowance an external-use occurrence's layout work is charged to.
enum class ExternalWorkCharge : std::uint8_t {
  Draw,     ///< Drawing the occurrence, against the external instance allowance.
  Measure,  ///< Measuring it for a host effect, against the separate measurement allowance.
};

/// Charge @p entities of layout work for one occurrence to the allowance @p charge names.
bool ReserveExternalWork(components::StyleResourceBudget& work, ExternalWorkCharge charge,
                         std::size_t entities) {
  return charge == ExternalWorkCharge::Draw ? work.reserveExternalInstanceWork(entities)
                                            : work.reserveExternalMeasureWork(entities);
}

/// Lends fonts to the referenced document for one occurrence and restores what it lent before;
/// see \ref FontManager::HostFontOverlay. Constructed only for an admitted occurrence, so a
/// document drawn as an image, on its own, or refused by the work budget is lent nothing.
class ExternalUseHostFontScope {
public:
  ExternalUseHostFontScope(Registry& child,
                           std::shared_ptr<const FontManager::HostFontOverlay> overlay)
      : manager_(child.ctx().contains<FontManager>() ? child.ctx().get<FontManager>()
                                                     : child.ctx().emplace<FontManager>(child)),
        previous_(manager_.hostFontOverlay()) {
    manager_.setHostFontOverlay(std::move(overlay));
  }

  // Restoring a non-null previous overlay is unreachable today: a document is never re-entered
  // while one of its occurrences is drawing. It is restored anyway so nesting stays correct.
  ~ExternalUseHostFontScope() { manager_.setHostFontOverlay(std::move(previous_)); }

  ExternalUseHostFontScope(const ExternalUseHostFontScope&) = delete;
  ExternalUseHostFontScope& operator=(const ExternalUseHostFontScope&) = delete;

  /// Identity of the fonts lent while this scope is installed.
  std::uint64_t key() const { return manager_.hostFontKey(); }

private:
  FontManager& manager_;
  std::shared_ptr<const FontManager::HostFontOverlay> previous_;
};

/// Supplies an occurrence's lent fonts once the occurrence is admitted.
using HostFontSource = std::function<std::shared_ptr<const FontManager::HostFontOverlay>()>;

class ExternalUseStyleScope {
public:
  ExternalUseStyleScope(Registry& child, Entity root, Registry& host,
                        const components::ComputedStyleComponent& style,
                        const components::ResolvedPaintServer& fill,
                        const components::ResolvedPaintServer& stroke,
                        std::shared_ptr<components::StyleResourceBudget> work,
                        ParseWarningSink* warningSink, bool verbose,
                        const HostFontSource& hostFonts,
                        ExternalWorkCharge charge = ExternalWorkCharge::Draw)
      : registry_(child),
        warningSink_(warningSink),
        verbose_(verbose),
        hostLease_(
            EntityHandle(host, host.ctx().get<components::SVGDocumentContext>().rootEntity)) {
    const auto* treeStorage = std::as_const(child).storage<donner::components::TreeComponent>();
    const std::size_t treeSize = treeStorage != nullptr ? treeStorage->size() : 0;
    if (!style.style || child.ctx().contains<components::ExternalUseStyleContext>() ||
        !ReserveExternalWork(*work, charge, treeSize)) {
      return;
    }
    if (auto overlay = hostFonts()) {
      hostFonts_.emplace(child, std::move(overlay));
    }
    child.ctx()
        .emplace<components::ExternalUseStyleContext>(root, style.style, fill, stroke,
                                                      std::move(work))
        .hostFontKey = hostFonts_ ? hostFonts_->key() : 0;
    retainPaintOwner(fill, resourceLeases_[0]);
    retainPaintOwner(stroke, resourceLeases_[1]);
    components::ExternalUseStyleRetention::PrepareOccurrence(child);
    installed_ = true;
  }

  ~ExternalUseStyleScope() {
    if (!installed_) {
      return;
    }
    auto& context = registry_.ctx().get<components::ExternalUseStyleContext>();
    if (context.unsupportedResource && context.work->reportExternalResourceWarning()) {
      ReportRenderWarning(warningSink_, verbose_,
                          ParseDiagnostic::Warning(
                              "External-use inherited cross-document URL resource is unsupported",
                              FileOffset::EndOfString()));
    }
    components::ExternalUseStyleRetention::FinishOccurrence(registry_);
    if (auto* budget = registry_.ctx().find<components::StyleResourceBudget>()) {
      budget->setAggregateWorkBudget(nullptr);
    }
    registry_.ctx().erase<components::ExternalUseStyleContext>();
  }

  bool installed() const { return installed_; }

  ExternalUseStyleScope(const ExternalUseStyleScope&) = delete;
  ExternalUseStyleScope& operator=(const ExternalUseStyleScope&) = delete;

private:
  static void retainPaintOwner(const components::ResolvedPaintServer& paint, ElementAnchor& owner) {
    const auto* reference = std::get_if<components::PaintResolvedReference>(&paint);
    if (reference && reference->reference.handle.valid()) {
      owner = ElementAnchor(reference->reference.handle);
    }
  }

  Registry& registry_;
  ParseWarningSink* warningSink_;
  bool verbose_;
  ElementAnchor hostLease_;
  /// Restores the previously lent fonts when the scope ends, after the context is removed.
  std::optional<ExternalUseHostFontScope> hostFonts_;
  std::array<ElementAnchor, 2> resourceLeases_;
  bool installed_ = false;
};

/**
 * Makes the element an external `<use>` references the root of an instance in its own document for
 * one occurrence: layout places it relative to the use rather than its ancestors, and a referenced
 * `<symbol>` or `<svg>` gets the viewport the use establishes.
 */
class ExternalUseInstanceScope {
public:
  ExternalUseInstanceScope(Registry& child, Entity root, EntityHandle use) : root_(child, root) {
    // Cached absolute transforms in the root's subtree differ between an instance, placed by the
    // <use> with the viewport it establishes, and the document's own layout, so entering and
    // leaving an instance drops them. Only those caches and the use-established viewport are
    // occurrence state; skipping the drop requires a key covering the root and that viewport.
    resetInstanceLayout();
    const Box2d hostViewport = Box2d::WithSize(components::LayoutSystem().getViewBox(use).size());
    child.ctx().emplace<components::ExternalUseInstanceContext>(root, hostViewport);
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    (void)components::LayoutSystem().createShadowSizedElementComponent(
        child, root, use, root, components::ShadowBranchType::Main, disabledSink);
  }

  ~ExternalUseInstanceScope() {
    root_.registry()->ctx().erase<components::ExternalUseInstanceContext>();
    resetInstanceLayout();
  }

  ExternalUseInstanceScope(const ExternalUseInstanceScope&) = delete;
  ExternalUseInstanceScope& operator=(const ExternalUseInstanceScope&) = delete;

private:
  void resetInstanceLayout() {
    root_.remove<components::ComputedShadowSizedElementComponent>();
    components::LayoutSystem().invalidateAbsoluteTransforms(root_);
  }

  EntityHandle root_;
};

}  // namespace

std::shared_ptr<const FontManager::HostFontOverlay> RendererDriver::hostFontOverlay(
    Registry& host, Registry& child) {
#ifdef DONNER_TEXT_ENABLED
  // Text reads lent fonts, and a `<use>` may pass them on to a document it references; the check
  // is per document and constant time. Font-relative shape lengths (`ex`, `ch`) also read fonts:
  // in a document with neither text nor `<use>` they resolve against its own fonts only.
  const auto* textStorage = std::as_const(child).storage<components::TextComponent>();
  const auto* shadowStorage = std::as_const(child).storage<components::ShadowTreeComponent>();
  if ((textStorage == nullptr || textStorage->empty()) &&
      (shadowStorage == nullptr || shadowStorage->empty())) {
    return nullptr;
  }
  const auto* hostFonts = host.ctx().find<FontManager>();
  const auto inherited = hostFonts ? hostFonts->hostFontOverlay() : nullptr;
  const auto key =
      std::pair<const Registry*, std::uint64_t>(&host, inherited ? inherited->digest : 0);
  auto [it, inserted] = textFrameCache_->hostFonts.try_emplace(key);
  if (inserted) {
    const auto* resources = host.ctx().find<components::ResourceManagerContext>();
    it->second = FontManager::HostFontOverlay::Make(
        resources ? std::span<const css::FontFace>(resources->fontFaces())
                  : std::span<const css::FontFace>(),
        hostFonts);
    ++textPreparationStats_.hostFontOverlayBuilds;
  }
  return it->second;
#else
  (void)host;
  (void)child;
  return nullptr;
#endif
}

void RendererDriver::drawRenderTarget(Registry& registry,
                                      const components::RenderingInstanceComponent& instance,
                                      Entity entity,
                                      const components::ComputedStyleComponent& style) {
  const EntityHandle data = instance.dataHandle(registry);
  const auto* target = data.try_get<components::RenderTargetComponent>();
  const auto* sizedElement = ResolveInstanceSizedElement(registry, entity, instance);
  if (target == nullptr || sizedElement == nullptr) {
    return;
  }

  // Hold the frame for the whole draw: a host that binds a newer one replaces the component, not
  // these pixels.
  const std::shared_ptr<const components::RenderTargetFrame> frame = target->frame;
  const ImageRendering imageRendering = style.properties()->imageRendering.get().value();

  const Overflow overflow = style.properties()->overflow.get().value();
  const bool clips = overflow != Overflow::Visible && overflow != Overflow::Auto;
  if (clips) {
    ResolvedClip clip;
    clip.clipRect = sizedElement->bounds;
    renderer_.pushClip(clip);
  }
  bool drawn = true;
  if (frame->pixels.has_value()) {
    ImageParams params;
    params.targetRect = sizedElement->bounds;
    params.sourceEntity = data;
    params.imageRendering = imageRendering;
    renderer_.drawImage(*frame->pixels, params);
  } else {
    // A GPU frame is sampled where it lives; a renderer that cannot sample it draws nothing.
    drawn = renderer_.drawTextureSnapshot(
        *frame->texture, sizedElement->bounds, /*opacity=*/1.0,
        ImageSamplingKernelFor(imageRendering) == ImageSamplingKernel::Nearest);
  }
  if (clips) {
    renderer_.popClip();
  }
  if (!drawn) {
    // Emplacing returns the counters setRenderTarget created.
    ++registry.ctx().emplace<components::RenderTargetCounters>().skippedTextureDraws;
  }
}

namespace {

/// Evaluate the media queries of a document that \p host draws against the host's settings and
/// \p viewport. Prepared state is kept unless this changes which stylesheet rules apply.
void SetSubDocumentMedia(SVGDocument& subDocument, const Registry& host, const Vector2d& viewport) {
  Registry& registry = subDocument.registry();
  DocumentMutationBatch mutation(*subDocument.handle(), true);
  if (!components::RenderingContext(registry).setMedia(
          components::DocumentMediaEnvironment(host).settings, viewport)) {
    mutation.cancel();
    return;
  }
  // The root element's size can depend on the rules that apply.
  registry.clear<components::ComputedViewBoxComponent>();
  registry.clear<components::ComputedSizedElementComponent>();
}

}  // namespace

void RendererDriver::drawExternalUse(SVGDocument& subDocument, std::string_view fragment,
                                     const components::RenderingInstanceComponent& instance,
                                     const components::ComputedStyleComponent& style,
                                     Registry& hostRegistry, Entity hostEntity) {
  const auto access = subDocument.writeAccess();
  Registry& child = subDocument.registry();
  const auto childHandle = subDocument.handle();
  if (!beginSubDocumentFontTraversal(childHandle, hostRegistry, hostEntity)) {
    return;
  }
  const ActiveFontSubDocument active(*activeFontSubDocuments_, childHandle.get());
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            child);
  SetSubDocumentMedia(subDocument, hostRegistry,
                      components::DocumentMediaEnvironment(hostRegistry).viewportSize);
  const Entity root = fragment.empty()
                          ? child.ctx().get<components::SVGDocumentContext>().rootEntity
                          : components::FindAttachedEntityByFragment(child, RcString(fragment));
  if (root == entt::null || !style.properties()) {
    return;
  }
  ExternalUseStyleScope scope(child, root, hostRegistry, style, instance.resolvedFill,
                              instance.resolvedStroke, externalUseStyleWork_, warningSink_,
                              verbose_, [&] { return hostFontOverlay(hostRegistry, child); });
  if (!scope.installed()) {
    return;
  }
  textFrameCache_->roots.erase(&child);
  textFrameCache_->shadowStyles.erase(&child);
  setSubDocumentContextPaint(subDocument, instance.resolvedFill, instance.resolvedStroke);
  const Transform2d surfaceFromHost =
      instance.worldFromEntityTransform * surfaceFromCanvasTransform_;
  const ScopedFlag withoutCanvas(drawingWithoutCanvas_);
  if (!fragment.empty()) {
    const ExternalUseInstanceScope instanceScope(child, root,
                                                 EntityHandle(hostRegistry, hostEntity));
    components::ExternalUseStyleRetention::PrepareInstance(child);
    drawExternalUseInstance(subDocument, fragment, surfaceFromHost, hostRegistry, hostEntity);
  } else {
    components::ExternalUseStyleRetention::PrepareInstance(child);
    const Vector2i size = subDocument.canvasSize();
    drawAdmittedSubDocument(subDocument, Box2d::WithSize(Vector2d(size.x, size.y)),
                            PreserveAspectRatio::Default(), surfaceFromHost, hostRegistry,
                            hostEntity);
  }
  textFrameCache_->roots.erase(&child);
  textFrameCache_->shadowStyles.erase(&child);
}

void RendererDriver::drawSubDocument(SVGDocument& subDocument, const Box2d& viewportBounds,
                                     const PreserveAspectRatio& aspectRatio,
                                     const Transform2d& parentAbsoluteTransform,
                                     Registry& hostRegistry, Entity hostEntity) {
  const auto childAccess = subDocument.writeAccess();
  const auto child = subDocument.handle();
  if (!beginSubDocumentFontTraversal(child, hostRegistry, hostEntity)) {
    return;
  }
  const ActiveFontSubDocument active(*activeFontSubDocuments_, child.get());
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            child->registry());
  const ScopedFlag withCanvas(drawingWithoutCanvas_, false);
  SetSubDocumentMedia(subDocument, hostRegistry, viewportBounds.size());
  drawAdmittedSubDocument(subDocument, viewportBounds, aspectRatio, parentAbsoluteTransform,
                          hostRegistry, hostEntity);
}

namespace {

int ClampViewportDimension(double dimension) {
  if (!std::isfinite(dimension) || dimension <= 1.0) {
    return 1;
  }
  constexpr double kMaxInt = static_cast<double>(std::numeric_limits<int>::max());
  if (dimension >= kMaxInt) {
    return std::numeric_limits<int>::max();
  }
  return static_cast<int>(std::lround(dimension));
}

/// Sets an embedded SVG sub-document's viewport (`canvasSize`) to the referencing `<image>`
/// element's concrete bounds when the sub-document has neither a `viewBox` nor an intrinsic
/// aspect ratio from definite root `width` and `height` (SVG 2 sections 7.8 and 12.3).
/// Leaves `canvasSize` in place across draws so equal-sized occurrences reuse the prepared
/// render tree and font-resource graph while distinct `<image>` sizes re-prepare on demand.
void EnsureSubDocumentOccurrenceViewport(SVGDocument& subDocument, const Box2d& viewportBounds) {
  Registry& subRegistry = subDocument.registry();
  const auto& ctx = subRegistry.ctx().get<components::SVGDocumentContext>();
  if (!subRegistry.valid(ctx.rootEntity)) {
    return;
  }
  if (components::PresentedViewBox(subRegistry, ctx.rootEntity).has_value()) {
    return;
  }
  const std::optional<float> intrinsicRatio = components::LayoutSystem().intrinsicAspectRatio(
      EntityHandle(subRegistry, ctx.rootEntity), /*allowMutation=*/false);
  if (intrinsicRatio.has_value() && std::isfinite(*intrinsicRatio) && *intrinsicRatio > 0.0f) {
    return;
  }
  const Vector2i occurrenceViewport(ClampViewportDimension(viewportBounds.width()),
                                    ClampViewportDimension(viewportBounds.height()));
  if (ctx.canvasSize != occurrenceViewport) {
    const auto before = ctx.mutationRevision();
    const auto content = FilterImageContentRevision(subRegistry, before);
    subDocument.setCanvasSize(occurrenceViewport.x, occurrenceViewport.y);
    const auto after = ctx.mutationRevision();
    if (after == before + 1) {
      subRegistry.ctx().insert_or_assign(FilterImageOccurrenceViewport{content, after});
    }
    subRegistry.clear<components::ComputedViewBoxComponent>();
    subRegistry.clear<components::ComputedSizedElementComponent>();
  }
}

}  // namespace

std::optional<Box2d> RendererDriver::ImagePaintedRect(
    Registry& registry, Entity entity, const components::RenderingInstanceComponent& instance) {
  const EntityHandle data = instance.dataHandle(registry);
  const auto* sizedElement = ResolveInstanceSizedElement(registry, entity, instance);
  if (sizedElement == nullptr || sizedElement->bounds.isEmpty()) {
    return std::nullopt;
  }
  const Box2d& viewport = sizedElement->bounds;

  Vector2i imageSize;
  if (const auto* svgImage = data.try_get<components::LoadedSVGImageComponent>()) {
    if (!svgImage->subDocument) {
      return std::nullopt;
    }
    SVGDocument subDocument = SVGDocument::CreateFromHandle(svgImage->subDocument);
    const auto access = subDocument.writeAccess();
    SetSubDocumentMedia(subDocument, registry, viewport.size());
    EnsureSubDocumentOccurrenceViewport(subDocument, viewport);
    imageSize = subDocument.canvasSize();
  } else if (const auto* image = data.try_get<components::LoadedImageComponent>();
             image != nullptr && image->image.has_value()) {
    imageSize = Vector2i(image->image->width, image->image->height);
  }
  if (imageSize.x <= 0 || imageSize.y <= 0) {
    return std::nullopt;
  }

  const Box2d imageRect = Box2d::WithSize(Vector2d(imageSize.x, imageSize.y));
  const Box2d placed = ElementPreserveAspectRatio(data)
                           .elementContentFromViewBoxTransform(viewport, imageRect)
                           .transformBox(imageRect);
  const Vector2d topLeft(std::max(placed.topLeft.x, viewport.topLeft.x),
                         std::max(placed.topLeft.y, viewport.topLeft.y));
  const Vector2d bottomRight(std::min(placed.bottomRight.x, viewport.bottomRight.x),
                             std::min(placed.bottomRight.y, viewport.bottomRight.y));
  if (!(topLeft.x < bottomRight.x && topLeft.y < bottomRight.y)) {
    return std::nullopt;
  }
  return Box2d(topLeft, bottomRight);
}

void RendererDriver::drawAdmittedSubDocument(SVGDocument& subDocument, const Box2d& viewportBounds,
                                             const PreserveAspectRatio& aspectRatio,
                                             const Transform2d& parentAbsoluteTransform,
                                             Registry& hostRegistry, Entity hostEntity) {
  if (!std::isfinite(viewportBounds.width()) || !std::isfinite(viewportBounds.height()) ||
      viewportBounds.width() <= 0.0 || viewportBounds.height() <= 0.0) {
    return;
  }
  EnsureSubDocumentOccurrenceViewport(subDocument, viewportBounds);
  // Prepare the sub-document's render tree (styles, layout, resources).
  prepareSubDocument(subDocument);
  components::ScopedFontResourceRender fontRenderScope(
      subDocument.registry(),
      subDocument.registry().ctx().get<components::SVGDocumentContext>().rootEntity);

  // Determine the sub-document's intrinsic size for preserveAspectRatio mapping.
  const Vector2i subDocSize = subDocument.canvasSize();
  const Box2d subDocRect = Box2d::WithSize(Vector2d(subDocSize.x, subDocSize.y));

  // Clip to the <image> element's bounds.
  ResolvedClip imageClip;
  imageClip.clipRect = viewportBounds;
  renderer_.pushClip(imageClip);

  // Each sub-document instance's worldFromEntityTransform already maps entity coordinates to the
  // sub-document canvas, so composing hostEntityFromSubCanvas with parentAbsoluteTransform maps
  // the sub-document canvas (including its root background) to the render surface.
  const Transform2d hostEntityFromSubCanvas =
      aspectRatio.elementContentFromViewBoxTransform(viewportBounds, subDocRect);
  const Transform2d surfaceFromSubCanvas = hostEntityFromSubCanvas * parentAbsoluteTransform;

  // Save and override surfaceFromCanvasTransform for sub-document rendering.
  const Transform2d savedSurfaceFromCanvas = surfaceFromCanvasTransform_;
  surfaceFromCanvasTransform_ = surfaceFromSubCanvas;

  // Traverse the sub-document's render tree, emitting draw calls to the same renderer.
  traverseSubDocument(subDocument.registry());
  fontRenderScope.finish();
  recordChildFontDependencies(
      subDocument, subDocument.registry().ctx().get<components::SVGDocumentContext>().rootEntity,
      hostRegistry, hostEntity);

  surfaceFromCanvasTransform_ = savedSurfaceFromCanvas;

  renderer_.popClip();
}

void RendererDriver::drawExternalUseInstance(SVGDocument& subDocument, std::string_view fragmentId,
                                             const Transform2d& parentAbsoluteTransform,
                                             Registry& hostRegistry, Entity hostEntity) {
  hostRegistry.get_or_emplace<components::FontPaintDependenciesComponent>(hostEntity).prepared =
      true;
  // Prepare the sub-document's render tree.
  prepareSubDocument(subDocument);
  components::ScopedFontResourceRender fontRenderScope(subDocument.registry());

  // Find the referenced element by ID.
  const Entity targetEntity =
      components::FindAttachedEntityByFragment(subDocument.registry(), RcString(fragmentId));
  if (targetEntity == entt::null) {
    fontRenderScope.finish();
    recordChildFontDependencies(subDocument, entt::null, hostRegistry, hostEntity);
    if (verbose_) {
      std::cerr << "[drawExternalUseInstance] Fragment '" << fragmentId << "' not found\n";
    }
    return;
  }

  // Find the target's RenderingInstanceComponent in the sub-document's render tree.
  const auto* targetInstance =
      subDocument.registry().try_get<components::RenderingInstanceComponent>(targetEntity);
  if (targetInstance == nullptr) {
    fontRenderScope.finish();
    recordChildFontDependencies(subDocument, entt::null, hostRegistry, hostEntity);
    if (verbose_) {
      std::cerr << "[drawExternalUseInstance] No RenderingInstanceComponent for fragment '"
                << fragmentId << "'\n";
    }
    return;
  }

  if (HasCompleteFragmentRange(subDocument.registry(), targetEntity, *targetInstance)) {
    fontRenderScope.setCoverageRoot(targetEntity);
  }

  // Layout places the instance relative to the <use> element, so its transforms map directly into
  // the use's space.
  const Transform2d savedSurfaceFromCanvas = surfaceFromCanvasTransform_;
  surfaceFromCanvasTransform_ = parentAbsoluteTransform;

  // The render tree holds only the instance, so a full traversal applies every layer and viewport
  // clip a same-document instance gets. The target's viewport clip is in the <use> element's space.
  renderer_.setTransform(parentAbsoluteTransform);
  const ScopedFlag subDocumentScope(drawingWithoutCanvas_);
  traverseSubDocument(subDocument.registry());
  fontRenderScope.finish();
  recordChildFontDependencies(subDocument, targetEntity, hostRegistry, hostEntity);

  surfaceFromCanvasTransform_ = savedSurfaceFromCanvas;
}

std::optional<Box2d> RendererDriver::objectBoundingBox(Registry& registry, Entity entity) {
  if (const auto cached = objectBoundsCache_[&registry].find(entity);
      cached != objectBoundsCache_[&registry].end()) {
    return cached->second;
  }
  const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
  std::optional<Box2d> bounds =
      RenderingObjectBoundingBox(registry, instance.styleHandle(registry));
  const Transform2d entityFromWorld = instance.worldFromEntityTransform.inverse();
  for (const auto& [drawOrder, use] : externalUsesInSubtree(registry, instance)) {
    const auto& useInstance = registry.get<components::RenderingInstanceComponent>(use);
    const std::optional<Box2d> content = components::BoundGeometryPieces(
        externalUseGeometry(registry, use), useInstance.worldFromEntityTransform * entityFromWorld);
    if (content) {
      bounds = bounds ? Box2d::Union(*bounds, *content) : *content;
    }
  }
  objectBoundsCache_[&registry][entity] = bounds;
  return bounds;
}

void RendererDriver::collectObjectGeometry(Registry& registry, Entity entity,
                                           const Transform2d& spaceFromEntity,
                                           std::vector<components::BoundsGeometryPiece>& pieces) {
  const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
  CollectRenderingObjectGeometry(registry, instance.styleHandle(registry), spaceFromEntity,
                                 geometryCollector(pieces));
  const Transform2d entityFromWorld = instance.worldFromEntityTransform.inverse();
  for (const auto& [drawOrder, use] : externalUsesInSubtree(registry, instance)) {
    const auto& useInstance = registry.get<components::RenderingInstanceComponent>(use);
    const Transform2d spaceFromUse =
        useInstance.worldFromEntityTransform * entityFromWorld * spaceFromEntity;
    for (const components::BoundsGeometryPiece& piece : externalUseGeometry(registry, use)) {
      pieces.push_back(components::BoundsGeometryPiece{
          .spaceFromPiece = piece.spaceFromPiece * spaceFromUse, .geometry = piece.geometry});
    }
  }
}

std::optional<Box2d> RendererDriver::filterObjectBounds(
    Registry& registry, Entity entity, const components::RenderingInstanceComponent& instance) {
  return FilterResolvesAgainstObjectBounds(registry, *instance.resolvedFilter)
             ? objectBoundingBox(registry, entity)
             : std::nullopt;
}

Box2d RendererDriver::maskObjectBounds(Registry& registry,
                                       const components::RenderingInstanceComponent& instance,
                                       const components::MaskComponent& mask) {
  const EntityHandle styleHandle = instance.styleHandle(registry);
  const bool needsBounds = mask.maskUnits == MaskUnits::ObjectBoundingBox ||
                           mask.maskContentUnits == MaskContentUnits::ObjectBoundingBox;
  return (needsBounds ? objectBoundingBox(registry, styleHandle.entity())
                      : RenderingObjectBoundingBox(registry, styleHandle))
      .value_or(Box2d());
}

std::span<const std::pair<int, Entity>> RendererDriver::externalUsesInSubtree(
    Registry& registry, const components::RenderingInstanceComponent& instance) {
  const std::vector<std::pair<int, Entity>>& uses = externalUseInstances(registry);
  const auto first =
      std::lower_bound(uses.begin(), uses.end(), std::pair(instance.drawOrder, Entity()));
  const int lastDrawOrder = SubtreeLastDrawOrder(registry, instance);
  const auto last = std::partition_point(
      first, uses.end(), [lastDrawOrder](const auto& use) { return use.first <= lastDrawOrder; });
  return std::span<const std::pair<int, Entity>>(first, last);
}

const std::vector<std::pair<int, Entity>>& RendererDriver::externalUseInstances(
    Registry& registry) {
  const auto [entry, inserted] = externalUseInstances_.try_emplace(&registry);
  const auto externalUses = std::as_const(registry).view<const components::ExternalUseComponent>();
  if (!inserted || externalUses.begin() == externalUses.end()) {
    return entry->second;
  }
  // Offscreen feImage shadows number their own draw orders and are not drawn in the main tree.
  const std::vector<Entity> feImageShadowEntities = collectOffscreenFeImageShadowEntities(registry);
  for (auto view = std::as_const(registry).view<const components::RenderingInstanceComponent>();
       const Entity entity : view) {
    const auto& instance = view.get<const components::RenderingInstanceComponent>(entity);
    if (instance.dataHandle(registry).all_of<components::ExternalUseComponent>() &&
        !std::binary_search(feImageShadowEntities.begin(), feImageShadowEntities.end(), entity)) {
      entry->second.emplace_back(instance.drawOrder, entity);
    }
  }
  std::sort(entry->second.begin(), entry->second.end());
  return entry->second;
}

void RendererDriver::forgetEffectBounds(const Registry& registry) {
  objectBoundsCache_.erase(&registry);
  externalUseGeometryCache_.erase(&registry);
  externalUseInstances_.erase(&registry);
}

void RendererDriver::forgetAllEffectBounds() {
  objectBoundsCache_.clear();
  externalUseGeometryCache_.clear();
  externalUseGeometryPaths_.clear();
  externalUseInstances_.clear();
}

void RendererDriver::resetFrameEffectState() {
  preparedFilterGraphs_.clear();
  forgetAllEffectBounds();
  pushedFilterLayers_ = 0;
}

void RendererDriver::applyExternalUseClipBounds(
    ResolvedClip& clip, Registry& registry,
    const components::RenderingInstanceComponent& instance) {
  const auto externalUses = std::as_const(registry).view<const components::ExternalUseComponent>();
  if (!instance.clipPath || instance.clipPath->units != ClipPathUnits::ObjectBoundingBox ||
      externalUses.begin() == externalUses.end()) {
    return;
  }
  if (const auto bounds = objectBoundingBox(registry, instance.styleHandle(registry).entity())) {
    const Transform2d userFromClipPath =
        components::LayoutSystem()
            .getAbsoluteTransformComponent(instance.clipPath->reference.handle)
            .worldFromEntity;
    clip.clipPathUnitsTransform = Transform2d::Scale(bounds->size()) *
                                  Transform2d::Translate(bounds->topLeft) * userFromClipPath;
  }
}

components::BoundsGeometryCollector RendererDriver::geometryCollector(
    std::vector<components::BoundsGeometryPiece>& pieces) {
  return components::BoundsGeometryCollector{
      .pieces = pieces, .paths = externalUseGeometryPaths_, .budget = *externalUseStyleWork_};
}

const std::vector<components::BoundsGeometryPiece>& RendererDriver::externalUseGeometry(
    Registry& hostRegistry, Entity hostEntity) {
  if (const auto cached = externalUseGeometryCache_[&hostRegistry].find(hostEntity);
      cached != externalUseGeometryCache_[&hostRegistry].end()) {
    return cached->second;
  }
  std::vector<components::BoundsGeometryPiece> geometry =
      measureExternalUseGeometry(hostRegistry, hostEntity);
  // Measuring can add entries for other registries, so look this one up again.
  return externalUseGeometryCache_[&hostRegistry][hostEntity] = std::move(geometry);
}

std::vector<components::BoundsGeometryPiece> RendererDriver::measureExternalUseGeometry(
    Registry& hostRegistry, Entity hostEntity) {
  const auto& instance = hostRegistry.get<components::RenderingInstanceComponent>(hostEntity);
  const auto* externalUse =
      instance.dataHandle(hostRegistry).try_get<components::ExternalUseComponent>();
  if (externalUse == nullptr || !externalUse->subDocument || externalUse->fragment.empty()) {
    return {};
  }
  const auto& style = instance.styleHandle(hostRegistry).get<components::ComputedStyleComponent>();
  SVGDocument subDocument = SVGDocument::CreateFromHandle(externalUse->subDocument);
  const auto access = subDocument.writeAccess();
  Registry& child = subDocument.registry();
  if (!beginSubDocumentFontTraversal(subDocument.handle(), hostRegistry, hostEntity)) {
    return {};
  }
  const ActiveFontSubDocument active(*activeFontSubDocuments_, subDocument.handle().get());
  const components::StyleResourceBudget::ActiveRegistryScope activeRegistry(*externalUseStyleWork_,
                                                                            child);
  SetSubDocumentMedia(subDocument, hostRegistry,
                      components::DocumentMediaEnvironment(hostRegistry).viewportSize);
  const Entity root = components::FindAttachedEntityByFragment(child, externalUse->fragment);
  if (root == entt::null || !style.properties()) {
    return {};
  }
  // Lay the fragment out with the occurrence's styles, exactly as drawing it does. Measuring is
  // charged to its own frame allowance rather than the external instance work drawing charges;
  // style matching for both still shares the frame's rule budget. Measuring recurses into the
  // occurrence's own external uses and forgets those results afterwards, so the allowance is what
  // bounds a family of documents that each use the next several times.
  ExternalUseStyleScope scope(
      child, root, hostRegistry, style, instance.resolvedFill, instance.resolvedStroke,
      externalUseStyleWork_, warningSink_, verbose_,
      [&] { return hostFontOverlay(hostRegistry, child); }, ExternalWorkCharge::Measure);
  if (!scope.installed()) {
    return {};
  }
  const ExternalUseInstanceScope instanceScope(child, root, EntityHandle(hostRegistry, hostEntity));
  // The render tree may hold another occurrence's instance, as drawing finds it.
  components::ExternalUseStyleRetention::PrepareInstance(child);
  prepareSubDocument(subDocument);
  // The instance is laid out relative to the <use> element, so its world space is the use's. Its
  // own external uses are measured in this layout too, then forgotten with it.
  forgetEffectBounds(child);
  const EntityHandle target(child, root);
  std::vector<components::BoundsGeometryPiece> geometry;
  if (const auto* rootInstance = child.try_get<components::RenderingInstanceComponent>(root)) {
    // Includes the viewBox transform of a document root, which the layout helper leaves out.
    const Transform2d useFromRoot = rootInstance->worldFromEntityTransform;
    collectObjectGeometry(child, root, useFromRoot, geometry);
  } else {
    // The layout helper's result maps the root into the use's space.
    const Transform2d useFromRoot = components::LayoutSystem().getEntityFromWorldTransform(target);
    (void)components::ShapeSystem().collectShapeGeometry(target, useFromRoot,
                                                         geometryCollector(geometry));
  }
  forgetEffectBounds(child);
  return geometry;
}

void RendererDriver::traverseSubDocument(Registry& registry) {
  // Snapshot before preparing filters: feImage preparation can reorder instance storage.
  const std::vector<Entity> entities = CollectMainEntities(registry);
  // Bounds measured in this registry belong to the layout of another occurrence.
  forgetEffectBounds(registry);
  auto hostFilterGraphs = std::exchange(preparedFilterGraphs_, {});
  std::vector<DeferredPop> hostSubtreeMarkers = std::exchange(subtreeMarkers_, {});
  // A filter layer the host has open can pull off-surface sub-document content into view, so the
  // sub-document must not cull against the surface while one is open.
  const bool hostInsideFilterLayer =
      std::exchange(insideEnclosingFilterLayer_, pushedFilterLayers_ != 0);
  // The feImage recursion guard holds entity ids of the registry being prepared.
  std::vector<entt::id_type>* hostFeImageGuard = std::exchange(feImageFragmentGuard_, nullptr);
  prepareFilterGraphs(registry, entities);
  RenderingInstanceView view(registry, entities);
  traverse(view, registry);
  // A subtree whose last entity was never visited would leave its layers open; close them here so
  // the host's layer stack stays balanced.
  while (!subtreeMarkers_.empty()) {
    popEndedSubtrees(subtreeMarkers_, subtreeMarkers_.back().lastEntity);
  }
  forgetEffectBounds(registry);
  feImageFragmentGuard_ = hostFeImageGuard;
  insideEnclosingFilterLayer_ = hostInsideFilterLayer;
  subtreeMarkers_ = std::move(hostSubtreeMarkers);
  preparedFilterGraphs_ = std::move(hostFilterGraphs);
}

void RendererDriver::setSubDocumentContextPaint(
    SVGDocument& subDocument, const components::ResolvedPaintServer& contextFill,
    const components::ResolvedPaintServer& contextStroke) {
  components::InvalidateFontResourcePreparation(subDocument.registry());
  if (!subDocument.registry().ctx().contains<components::RenderingContext>()) {
    subDocument.registry().ctx().emplace<components::RenderingContext>(subDocument.registry());
  }
  auto& renderCtx = subDocument.registry().ctx().get<components::RenderingContext>();
  renderCtx.setInitialContextPaint(contextFill, contextStroke);
}

void RendererDriver::materializeSvgFeImage(SVGDocument& subDocument,
                                           components::filter_primitive::Image& image,
                                           RendererFilterImageCacheKey cacheKey,
                                           Vector2i targetSize, std::uint64_t imageBytes,
                                           Registry& hostRegistry, Entity hostEntity) {
  {
    // Key lookup and consumption of a hit must see the same revision. Leave the access
    // scope before asking the backend to allocate an offscreen target.
    const auto access = subDocument.writeAccess();
    SetFilterImageSourceRevision(cacheKey, subDocument.registry());
    if (reusePreparedFilterImage(cacheKey, image)) {
      image.svgSubDocument.reset();
      return;
    }
  }

  auto offscreen = renderer_.createOffscreenInstance();
  if (!offscreen) {
    if (verbose_) {
      std::cerr << "[preRenderSvgFeImages] Backend does not support offscreen rendering\n";
    }
    return;
  }

  PreparedFilterImageDependencyObservation dependencyObservation{.rootDocument =
                                                                     cacheKey.source.document};
  const bool ownsDependencyObservations =
      beginPreparedFilterImageDependencyObservation(dependencyObservation);

  RenderViewport viewport;
  viewport.size = Vector2d(targetSize.x, targetSize.y);
  viewport.devicePixelRatio = 1.0;
  offscreen->beginFrame(viewport);

  RendererDriver subDriver(*offscreen, verbose_, nullptr, externalUseStyleWork_, warningSink_);
  subDriver.renderingSize_ = targetSize;
  subDriver.filterPreparationBudget_ = filterPreparationBudget_;
  subDriver.preparedFilterImageCacheWrites_ = preparedFilterImageCacheWrites_;
  subDriver.preparedFilterImageDependencyObservations_ = preparedFilterImageDependencyObservations_;
  subDriver.clipGeometryCopyBudget_ = clipGeometryCopyBudget_;
  subDriver.cssMaskRasterWorkBudget_ = cssMaskRasterWorkBudget_;
  subDriver.activeCancelPoll_ = activeCancelPoll_;
  subDriver.securityStats_ = securityStats_;
  (void)fontCollectionCache();
  subDriver.fontCollectionCache_ = fontCollectionCache_;
  if (!activeFontSubDocuments_) {
    activeFontSubDocuments_ = std::make_shared<std::vector<const DocumentState*>>();
    visitedFontSubDocuments_ = std::make_shared<std::vector<const DocumentState*>>();
  }
  subDriver.activeFontSubDocuments_ = activeFontSubDocuments_;
  subDriver.visitedFontSubDocuments_ = visitedFontSubDocuments_;
  {
    // Allocation can yield to an editor. Bind publication to the revision actually rendered,
    // under the same reentrant access as drawSubDocument. A canvas-only layout update has its
    // own occurrence dimensions in the key. Other changes during drawing preclude reuse.
    const auto access = subDocument.writeAccess();
    SetFilterImageSourceRevision(cacheKey, subDocument.registry());
    // Draw in user units, as for an <image>, so that layout and media queries do not depend on the
    // size of the raster.
    const Vector2d userSize = cacheKey.media.viewportSize;
    const Transform2d rasterFromUser =
        Transform2d::Scale(Vector2d(targetSize.x, targetSize.y) / userSize);
    offscreen->setTransform(rasterFromUser);
    subDriver.drawSubDocument(subDocument, Box2d::WithSize(userSize), image.preserveAspectRatio,
                              rasterFromUser, hostRegistry, hostEntity);
    const auto rendered = cacheKey.source;
    SetFilterImageSourceRevision(cacheKey, subDocument.registry());
    if (!rendered.matches(cacheKey.source)) {
      dependencyObservation.cannotReuse = true;
    }
  }
  offscreen->endFrame();
  adoptPreparedFilterRaster(*offscreen, image, imageBytes, hostRegistry);
  finishPreparedFilterImageCandidate(dependencyObservation, ownsDependencyObservations,
                                     std::move(cacheKey), image, imageBytes);

  // Clear the sub-document pointer since we've now rendered to pixels.
  image.svgSubDocument.reset();
}

void RendererDriver::preRenderSvgFeImages(components::FilterGraph& filterGraph, Registry& registry,
                                          Entity hostEntity) {
  for (auto& node : filterGraph.nodes) {
    auto* imageNode = std::get_if<components::filter_primitive::Image>(&node.primitive);
    if (!imageNode || !imageNode->svgSubDocument || imageNode->hasPreparedImage()) {
      continue;
    }

    SamplePreparedImageDimensions(filterGraph, node, registry);
    SVGDocument subDoc = SVGDocument::CreateFromHandle(imageNode->svgSubDocument);
    const std::optional<Vector2d> userSize = resolveFeImageSubregionSize(filterGraph, node);
    const std::optional<Vector2d> desiredSize =
        resolveFeImageDesiredPixelSize(filterGraph, userSize);
    if (!desiredSize.has_value()) {
      imageNode->svgSubDocument.reset();
      continue;
    }
    const std::uint64_t affordableBytes =
        AffordableFeImageBytes(filterGraph, *filterPreparationBudget_);
    const std::optional<Vector2i> fittedSize =
        FitFilterImageSizeToBudget(*desiredSize, affordableBytes);
    std::optional<std::uint64_t> imageBytes;
    if (fittedSize.has_value()) {
      imageBytes = reservePreparedFilterImage(*fittedSize);
    } else {
      (void)filterPreparationBudget_->reserveImageBytes(kMaximumPreparedFilterImageBytes + 1u);
      syncFilterPreparationStats();
    }
    if (!imageBytes.has_value()) {
      auto& paint = registry.get_or_emplace<components::FontPaintDependenciesComponent>(hostEntity);
      paint.resourceLimit = true;
      imageNode->svgSubDocument.reset();
      continue;
    }
    const Vector2i targetSize = *fittedSize;

    RendererFilterImageCacheKey cacheKey{
        .kind = RendererFilterImageCacheKey::Kind::SvgDocument,
        .textureCompositing = renderer_.supportsTextureSnapshotCompositing(),
        .host = FilterImageDocumentRevision(registry),
        .hostIdentity = entt::to_integral(hostEntity),
        .rasterSize = targetSize,
        .windowSize = targetSize,
        .userToPixelScale = filterGraph.userToPixelScale,
        .preserveAspectRatio = imageNode->preserveAspectRatio,
        .media = {components::DocumentMediaEnvironment(registry).settings, *userSize},
        .activeDocuments = ActiveFilterImageDocumentRevisions(activeFontSubDocuments_),
    };
    materializeSvgFeImage(subDoc, *imageNode, std::move(cacheKey), targetSize, *imageBytes,
                          registry, hostEntity);
    if (imageNode->hasPreparedImage()) {
      // The raster covers the whole subregion and has the aspect ratio applied already.
      imageNode->preserveAspectRatio = PreserveAspectRatio::None();
    }
  }
}

namespace {

/// RAII scope guarding a filtered host entity (and its light entity when shadowed) in the active
/// feImage recursion stack so cycles returning to the host drop only the cycle-closing link.
class ScopedFeImageHostGuard {
public:
  ScopedFeImageHostGuard(std::vector<entt::id_type>* guard, const Registry& registry,
                         Entity hostEntity)
      : guard_(guard) {
    if (guard_ == nullptr || hostEntity == entt::null) {
      return;
    }
    insertId(entt::to_integral(hostEntity));
    if (const auto* shadow = registry.try_get<components::ShadowEntityComponent>(hostEntity);
        shadow && shadow->lightEntity != entt::null) {
      insertId(entt::to_integral(shadow->lightEntity));
    }
  }

  ScopedFeImageHostGuard(const ScopedFeImageHostGuard&) = delete;
  ScopedFeImageHostGuard& operator=(const ScopedFeImageHostGuard&) = delete;
  ScopedFeImageHostGuard(ScopedFeImageHostGuard&&) = delete;
  ScopedFeImageHostGuard& operator=(ScopedFeImageHostGuard&&) = delete;

  ~ScopedFeImageHostGuard() {
    for (auto it = inserted_.rbegin(); it != inserted_.rend(); ++it) {
      VectorEraseValue(*guard_, *it);
    }
  }

private:
  void insertId(entt::id_type id) {
    if (!VectorContains(*guard_, id)) {
      guard_->push_back(id);
      inserted_.push_back(id);
    }
  }

  std::vector<entt::id_type>* guard_ = nullptr;
  std::vector<entt::id_type> inserted_;
};

void ClearUnpreparedFeImageFragments(components::FilterGraph& filterGraph) {
  for (auto& node : filterGraph.nodes) {
    if (auto* imageNode = std::get_if<components::filter_primitive::Image>(&node.primitive);
        imageNode && !imageNode->fragmentId.empty() && !imageNode->hasPreparedImage()) {
      imageNode->fragmentId = RcString();
    }
  }
}

// A visible `<feImage>` target can be drawn directly only when it was laid out in the same
// viewport as the filtered element; otherwise it needs an offscreen shadow copy at the host's
// place so percentages resolve against the filtered element's viewport.
bool CanReuseVisibleFeImageTarget(Registry& registry, Entity hostEntity, Entity targetEntity) {
  if (!registry.all_of<components::RenderingInstanceComponent>(targetEntity)) {
    return false;
  }
  components::LayoutSystem layout;
  return layout.getViewBoxAround(EntityHandle(registry, targetEntity)) ==
         layout.getViewBoxAround(EntityHandle(registry, hostEntity));
}
// A cached raster replaces drawing, not the construction of the fragment's style and
// instance tree. A full rebuild can discard the offscreen branch without changing the
// document revision. Let the ordinary preparation path rebuild it on the next draw.
std::optional<std::uint64_t> PreparedFragmentRoot(Registry& registry, Entity host, Entity target) {
  if (CanReuseVisibleFeImageTarget(registry, host, target)) {
    return entt::to_integral(target);
  }
  if (const auto* shadow = registry.try_get<components::ComputedShadowTreeComponent>(host)) {
    for (const auto& branch : shadow->branches) {
      if (branch.branchType == components::ShadowBranchType::OffscreenFeImage &&
          branch.lightTarget == target && branch.shadowRoot() != entt::null &&
          registry.all_of<components::RenderingInstanceComponent>(branch.shadowRoot())) {
        return entt::to_integral(branch.shadowRoot());
      }
    }
  }
  return std::nullopt;
}

std::optional<std::pair<Entity, Entity>> ResolveFeImageSliceRange(
    Registry& registry, Entity hostEntity, Entity targetEntity, bool verbose,
    const std::function<bool(Registry&, Entity)>& reserveShadowTree) {
  if (CanReuseVisibleFeImageTarget(registry, hostEntity, targetEntity)) {
    const auto& targetInstance = registry.get<components::RenderingInstanceComponent>(targetEntity);
    const Entity lastEntity = targetInstance.subtreeLastEntity != entt::null
                                  ? targetInstance.subtreeLastEntity
                                  : targetEntity;
    return std::make_pair(targetEntity, lastEntity);
  }
  if (!reserveShadowTree(registry, targetEntity)) {
    return std::nullopt;
  }
  if (!registry.ctx().contains<components::RenderingContext>()) {
    registry.ctx().emplace<components::RenderingContext>(registry);
  }
  auto& renderCtx = registry.ctx().get<components::RenderingContext>();
  if (auto shadowResult = renderCtx.createFeImageShadowTree(hostEntity, targetEntity, verbose)) {
    return std::make_pair(shadowResult->firstEntity, shadowResult->lastEntity);
  }
  return std::nullopt;
}

}  // namespace

void RendererDriver::renderFeImageFragmentNode(
    components::FilterGraph& filterGraph, components::FilterNode& node,
    components::filter_primitive::Image& imageNode, Registry& registry, Entity hostEntity,
    Entity targetEntity, const std::optional<Box2d>& hostVisible,
    const std::optional<Box2d>& hostWidened, const std::optional<Box2d>& filterRegion) {
  const Transform2d canvasFromDocument =
      components::LayoutSystem().getCanvasFromDocumentTransform(registry);
  const FragmentRasterWindow window = resolveFragmentRasterWindow(
      filterGraph, node,
      FragmentWindowRequest{canvasFromDocument, renderingSize_, hostVisible, hostWidened,
                            AffordableFeImageBytes(filterGraph, *filterPreparationBudget_)});
  const std::optional<std::uint64_t> imageBytes = reservePreparedFilterImage(window.rasterSize);
  if (!imageBytes.has_value()) {
    imageNode.fragmentId = RcString();
    return;
  }

  const double rasterScaleX =
      static_cast<double>(window.rasterSize.x) / static_cast<double>(window.size.x);
  const double rasterScaleY =
      static_cast<double>(window.rasterSize.y) / static_cast<double>(window.size.y);
  imageNode.fragmentUserFromPixel = Transform2d::Scale(1.0 / rasterScaleX, 1.0 / rasterScaleY) *
                                    Transform2d::Translate(window.offset.x, window.offset.y) *
                                    canvasFromDocument.inverse();
  if (filterRegion.has_value()) {
    imageNode.fragmentRegionTopLeft = Vector2d(filterRegion->topLeft.x, filterRegion->topLeft.y);
  }

  std::vector<std::uint64_t> activeFragments;
  activeFragments.reserve(feImageFragmentGuard_->size());
  for (entt::id_type entity : *feImageFragmentGuard_) {
    activeFragments.push_back(static_cast<std::uint64_t>(entity));
  }
  const auto documentRevision = FilterImageDocumentRevision(registry);
  RendererFilterImageCacheKey cacheKey{
      .kind = RendererFilterImageCacheKey::Kind::Fragment,
      .textureCompositing = renderer_.supportsTextureSnapshotCompositing(),
      .host = documentRevision,
      .source = documentRevision,
      .hostIdentity = entt::to_integral(hostEntity),
      .sourceIdentity = entt::to_integral(targetEntity),
      .fragmentRoot = PreparedFragmentRoot(registry, hostEntity, targetEntity),
      .rasterSize = window.rasterSize,
      .windowOffset = window.offset,
      .windowSize = window.size,
      .sourceUserFromPixel = *imageNode.fragmentUserFromPixel,
      .userToPixelScale = filterGraph.userToPixelScale,
      .preserveAspectRatio = imageNode.preserveAspectRatio,
      .media = components::DocumentMediaEnvironment(registry),
      .activeDocuments = ActiveFilterImageDocumentRevisions(activeFontSubDocuments_),
      .activeFragments = std::move(activeFragments),
  };
  // External <use> lends its inherited paints to this document without changing its revision.
  // The same target can have a different fill even in the next occurrence of this frame.
  const bool occurrenceStyled = registry.ctx().contains<components::ExternalUseStyleContext>();
  if (!occurrenceStyled && reusePreparedFilterImage(cacheKey, imageNode)) {
    imageNode.fragmentId = RcString();
    return;
  }

  auto offscreen = renderer_.createOffscreenInstance();
  if (!offscreen) {
    return;
  }

  const auto entityId = entt::to_integral(targetEntity);
  VectorInsertUnique(*feImageFragmentGuard_, entityId);

  const auto sliceRange = ResolveFeImageSliceRange(
      registry, hostEntity, targetEntity, verbose_, [this](Registry& reg, Entity target) {
        return reservePreparedFilterShadowTree(reg, target);
      });
  if (!sliceRange.has_value()) {
    VectorEraseValue(*feImageFragmentGuard_, entityId);
    imageNode.fragmentId = RcString();
    return;
  }

  // Publish with the resolved root, never the missing identity used for a cold lookup.
  cacheKey.fragmentRoot = entt::to_integral(sliceRange->first);
  PreparedFilterImageDependencyObservation dependencyObservation{
      .rootDocument = cacheKey.source.document, .cannotReuse = occurrenceStyled};
  const bool ownsDependencyObservations =
      beginPreparedFilterImageDependencyObservation(dependencyObservation);

  RenderViewport viewport;
  viewport.size = Vector2d(window.rasterSize.x, window.rasterSize.y);
  viewport.devicePixelRatio = 1.0;
  offscreen->beginFrame(viewport);

  RendererDriver subDriver(*offscreen, verbose_, nullptr, externalUseStyleWork_, warningSink_);
  subDriver.renderingSize_ = renderingSize_;
  subDriver.feImageFragmentGuard_ = feImageFragmentGuard_;
  subDriver.feImageFragmentDepth_ = feImageFragmentDepth_ + 1;
  subDriver.filterPreparationBudget_ = filterPreparationBudget_;
  subDriver.preparedFilterImageCacheWrites_ = preparedFilterImageCacheWrites_;
  subDriver.preparedFilterImageDependencyObservations_ = preparedFilterImageDependencyObservations_;
  subDriver.clipGeometryCopyBudget_ = clipGeometryCopyBudget_;
  subDriver.cssMaskRasterWorkBudget_ = cssMaskRasterWorkBudget_;
  subDriver.activeCancelPoll_ = activeCancelPoll_;
  subDriver.securityStats_ = securityStats_;
  (void)fontCollectionCache();
  subDriver.fontCollectionCache_ = fontCollectionCache_;

  subDriver.surfaceFromCanvasTransform_ =
      Transform2d::Translate(-window.offset.x, -window.offset.y) *
      Transform2d::Scale(rasterScaleX, rasterScaleY);
  subDriver.drawSurfaceSize_ = window.rasterSize;

  const std::vector<Entity> subEntities =
      CollectRenderingSlice(registry, sliceRange, /*excluded=*/{});
  subDriver.prepareFilterGraphs(registry, subEntities);
  {
    RenderingInstanceView subView(registry, subEntities);
    subDriver.traverseRange(subView, registry, sliceRange->first, sliceRange->second);
  }

  offscreen->endFrame();
  adoptPreparedFilterRaster(*offscreen, imageNode, *imageBytes, registry);
  finishPreparedFilterImageCandidate(dependencyObservation, ownsDependencyObservations,
                                     std::move(cacheKey), imageNode, *imageBytes);
  VectorEraseValue(*feImageFragmentGuard_, entityId);
  imageNode.fragmentId = RcString();
}

void RendererDriver::preRenderFeImageFragments(components::FilterGraph& filterGraph,
                                               Registry& registry, Entity hostEntity,
                                               const std::optional<Box2d>& filterRegion) {
  std::vector<entt::id_type> localGuard;
  const bool ownsGuard = (feImageFragmentGuard_ == nullptr);
  if (ownsGuard) {
    feImageFragmentGuard_ = &localGuard;
  }
  struct OwnedGuardReset {
    std::vector<entt::id_type>*& slot;
    bool owns;
    ~OwnedGuardReset() {
      if (owns) {
        slot = nullptr;
      }
    }
  } ownedGuardReset{feImageFragmentGuard_, ownsGuard};

  if (feImageFragmentDepth_ >= kMaxFeImageFragmentDepth) {
    ClearUnpreparedFeImageFragments(filterGraph);
    return;
  }

  const ScopedFeImageHostGuard hostGuard(feImageFragmentGuard_, registry, hostEntity);
  const HostVisibleRegions hostVisible = hostVisibleUserRegions(
      registry, hostEntity, filterGraph, surfaceFromCanvasTransform_, cullingSurfaceSize());

  for (auto& node : filterGraph.nodes) {
    auto* imageNode = std::get_if<components::filter_primitive::Image>(&node.primitive);
    if (!imageNode || imageNode->fragmentId.empty() || imageNode->hasPreparedImage()) {
      continue;
    }
    const Entity targetEntity =
        components::FindAttachedEntityByFragment(registry, imageNode->fragmentId);
    if (targetEntity == entt::null ||
        VectorContains(*feImageFragmentGuard_, entt::to_integral(targetEntity))) {
      imageNode->fragmentId = RcString();
      continue;
    }
    renderFeImageFragmentNode(filterGraph, node, *imageNode, registry, hostEntity, targetEntity,
                              hostVisible.visible, hostVisible.widened, filterRegion);
  }
}

}  // namespace donner::svg
