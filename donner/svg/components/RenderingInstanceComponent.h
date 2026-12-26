#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <entt/entity/helper.hpp>  // entt::to_entity (2-arg overload)
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/Transform.h"
#include "donner/base/Utils.h"
#include "donner/svg/components/filter/FilterEffect.h"
#include "donner/svg/core/ClipPathUnits.h"
#include "donner/svg/core/MarkerUnits.h"
#include "donner/svg/core/MaskUnits.h"
#include "donner/svg/properties/MaskLayers.h"
#include "donner/svg/properties/PaintServer.h"

namespace donner::svg::components {

/**
 * Created on the start of a subtree, to inform the renderer about which element ends the current
 * subtree, plus how many isolated layers need to be popped when the subtree is complete.
 */
struct SubtreeInfo {
  /// Indicates the first entity within the current subtree. The renderer will continue rendering
  /// entities until it reaches this one, then it will pop \ref restorePopDepth isolated layers from
  /// the render state.
  Entity firstRenderedEntity;
  /// Indicates the last entity within the current subtree. The renderer will continue rendering
  /// entities until it reaches this one, then it will pop \ref restorePopDepth isolated layers from
  /// the render state.
  Entity lastRenderedEntity;
  /// How many isolated layers to pop after rendering this entity.
  int restorePopDepth = 0;
};

/**
 * Remap information for a paint inherited through the SVG2 `context-fill` / `context-stroke`
 * keywords (https://www.w3.org/TR/SVG2/painting.html#SpecifyingPaint).
 *
 * The inherited paint server is evaluated in the context element's user space - the \ref xml_use
 * element for `<use>` shadow trees, or the shape referencing a \ref xml_marker for marker content:
 * `objectBoundingBox` paint units resolve against the context element's bounding box, and the
 * resulting paint is transformed into the consuming entity's local space.
 */
struct PaintContextRemap {
  /// Bounding box of the context element in its own user space, used to resolve
  /// `objectBoundingBox` paint units. May be empty (e.g. for a zero-size shape), in which case
  /// `objectBoundingBox` context paints fail to instantiate and render nothing.
  Box2d contextBounds;

  /// Maps the context element's user space into the consuming entity's local space. When \ref
  /// resolveAtDrawTime is set this value is not yet meaningful - the renderer driver substitutes
  /// the concrete per-placement transform before handing the paint to the backend.
  Transform2d entityFromContextTransform;

  /// True when \ref entityFromContextTransform cannot be precomputed at render-tree instantiation
  /// time: the consuming entity lives in a marker's offscreen coordinate space, which is placed at
  /// multiple positions (one per path vertex) at draw time. The renderer driver resolves the
  /// concrete transform per placement.
  bool resolveAtDrawTime = false;

  /// For \ref resolveAtDrawTime remaps: identifies which of the referencing shape's paints seeded
  /// the context (`false` = the shape's fill, `true` = the shape's stroke), so the driver can
  /// chain through the shape's own context remap if its paint was itself inherited.
  bool seededFromStroke = false;
};

/**
 * Contains rendering information for a paint server, such as the subtree needed if it establishes
 * an isolated layer, and where the paint server is located.
 */
struct PaintResolvedReference {
  /// Reference to the paint server element.
  ResolvedReference reference;
  /// Fallback color to use if this paint fails to instantiate. This can happen for various reasons,
  /// such as if a gradient has no stops (making it invalid).
  std::optional<css::Color> fallback;
  /// If this paint server creates a subtree, such as for patterns, contains subtree info to inform
  /// the renderer how to render it.
  std::optional<SubtreeInfo> subtreeInfo;
  /// Set when this paint was inherited through `context-fill` / `context-stroke`; carries how to
  /// evaluate the paint in the context element's space. See \ref PaintContextRemap.
  std::optional<PaintContextRemap> contextRemap;
};

/**
 * Contains resolved information about the `clip-path` property, such as which element it is
 * pointing to.
 */
struct ResolvedClipPath {
  /// Reference to a \ref xml_clipPath element.
  ResolvedReference reference;
  /// The clip path units to use for this clip path.
  ClipPathUnits units;

  /// Returns true if the reference is valid, or false if this the \ref xml_clipPath did not
  /// properly resolve.
  bool valid() const { return reference.valid(); }
};

/// A single resolved CSS mask layer (`<mask>` reference, CSS gradient `<image>`, or `none`).
struct ResolvedMaskLayer {
  /// Reference to a \ref xml_mask element when this layer is a `<mask-source>`.
  ResolvedReference reference;
  /// Offscreen subtree info for the \ref xml_mask element.
  std::optional<SubtreeInfo> subtreeInfo;
  /// The mask content units for a \ref xml_mask element.
  MaskContentUnits contentUnits = MaskContentUnits::Default;
  /// Non-owning pointer to a CSS gradient image owned by `ResolvedMask::computedStyleOwner`.
  std::variant<std::monostate, const CssLinearGradient*, const CssRadialGradient*> cssImage;
  /// True when this layer represents `none` (transparent black) inside a multi-layer stack.
  bool isNone = false;
  /// Resolved per-layer `mask-mode`.
  MaskMode mode = MaskMode::MatchSource;
  /// Resolved per-layer `mask-repeat`.
  MaskRepeat repeat;
  /// Resolved per-layer `mask-position`.
  MaskPosition position;
  /// Resolved per-layer `mask-clip`.
  MaskGeometryBox clip = MaskGeometryBox::BorderBox;
  /// Resolved per-layer `mask-origin`.
  MaskGeometryBox origin = MaskGeometryBox::BorderBox;
  /// Resolved per-layer `mask-size`.
  MaskSize size;
  /// Resolved per-layer `mask-composite`.
  MaskComposite composite = MaskComposite::Add;

  /// True when this layer references a valid `<mask>` element.
  bool isMaskElement() const { return reference.valid(); }
  /// True when this layer is a CSS gradient image.
  bool isCssImage() const { return !std::holds_alternative<std::monostate>(cssImage); }
};

/**
 * Aggregate budget bounding newly allocated \ref ResolvedMaskLayer records during a render-tree
 * rebuild so unique inline styles or mask-element stacks cannot retain unbounded memory.
 */
class ResolvedMaskLayerResourceBudget {
public:
  /// Maximum newly allocated \ref ResolvedMaskLayer entries per render-tree rebuild.
  static constexpr std::size_t kMaximumLayers = 16 * 1024;

  /// Reset counters before a full render-tree rebuild while preserving any test-configured limit.
  void reset() {
    allocatedLayers_ = 0;
    rejected_ = false;
  }

  /// Reserve \p layerCount newly allocated \ref ResolvedMaskLayer entries.
  [[nodiscard]] bool reserve(std::size_t layerCount) {
    if (rejected_ || layerCount > limit_ - allocatedLayers_) {
      rejected_ = true;
      return false;
    }
    allocatedLayers_ += layerCount;
    return true;
  }

  /// Newly allocated layers admitted in the current rebuild (shared cache hits do not charge).
  [[nodiscard]] std::size_t allocatedLayers() const { return allocatedLayers_; }
  /// Whether any allocation exceeded the layer limit.
  [[nodiscard]] bool rejected() const { return rejected_; }
  /// Override the layer limit for unit tests.
  void setLimitForTesting(std::size_t limit) { limit_ = limit; }

private:
  std::size_t limit_ = kMaximumLayers;
  std::size_t allocatedLayers_ = 0;
  bool rejected_ = false;
};

/**
 * Contains resolved information about the `mask` / `mask-image` properties, including single-mask
 * fast-path fields and the full ordered CSS mask layer stack.
 */
struct ResolvedMask {
  /// Reference to a \ref xml_mask element (populated for single-`<mask>` fast path).
  ResolvedReference reference;
  /// Contains subtree info to inform the renderer how to render the mask.
  std::optional<SubtreeInfo> subtreeInfo;
  /// The mask content units to use for this mask.
  MaskContentUnits contentUnits = MaskContentUnits::Default;
  /// Shared immutable ordered CSS mask layers (front-to-back, matching CSS Masking 1).
  std::shared_ptr<const std::vector<ResolvedMaskLayer>> sharedLayers;
  /// Shared immutable computed-style record owning any CSS gradient payloads referenced by
  /// \ref sharedLayers.
  std::shared_ptr<const void> computedStyleOwner;

  /// Read-only view of the ordered CSS mask layers.
  [[nodiscard]] std::span<const ResolvedMaskLayer> layers() const UTILS_LIFETIME_BOUND {
    return sharedLayers ? std::span<const ResolvedMaskLayer>(*sharedLayers)
                        : std::span<const ResolvedMaskLayer>{};
  }

  /// Shared singleton representing a fail-closed empty (`none`) mask used when the resolved
  /// mask-layer budget is exceeded, requiring zero per-instance allocation.
  static std::shared_ptr<const std::vector<ResolvedMaskLayer>> RejectedEmptyMaskLayers() {
    static const auto kRejected = [] {
      ResolvedMaskLayer layer;
      layer.isNone = true;
      return std::make_shared<const std::vector<ResolvedMaskLayer>>(1, layer);
    }();
    return kRejected;
  }

  /// Returns true if a single `<mask>` reference or any mask layer is present.
  bool valid() const {
    return reference.valid() || (sharedLayers != nullptr && !sharedLayers->empty());
  }

  /// Deep copy (shares immutable layer payloads and style owner).
  ResolvedMask deepCopy() const { return *this; }
};

/// Animated marker lengths resolved once against the referencing rendering instance.
struct ResolvedMarkerLengths {
  double width = 0;   ///< Marker viewport width in user units.
  double height = 0;  ///< Marker viewport height in user units.
  double refX = 0;    ///< Reference X coordinate in the marker's chosen percentage space.
  double refY = 0;    ///< Reference Y coordinate in the marker's chosen percentage space.
};

/// Resolved \ref xml_marker reference applied to a rendering instance.
struct ResolvedMarker {
  /// Reference to a \ref xml_marker element.
  ResolvedReference reference;
  /// Contains subtree info to inform the renderer how to render the marker.
  std::optional<SubtreeInfo> subtreeInfo;
  /// Defines the coordinate system for marker attributes and contents.
  MarkerUnits markerUnits;
  /// Present only when this reference uses contextual animation.
  std::optional<ResolvedMarkerLengths> animatedLengths = std::nullopt;

  /// Returns true if the reference is valid, or false if this the \ref xml_mask did not
  /// properly resolve.
  bool valid() const { return reference.valid(); }
};

/// The resolved paint server for a fill or stroke.
using ResolvedPaintServer =
    std::variant<PaintServer::None, PaintServer::Solid, PaintResolvedReference>;

/// The resolved filter effect for a filter.
using ResolvedFilterEffect = std::variant<std::vector<FilterEffect>, ResolvedReference>;

/**
 * Returns true if the paint server is not a \ref PaintServer::None.
 *
 * @param paint The paint server to check.
 * @return True if the paint server is not a \ref PaintServer::None.
 */
inline bool HasPaint(const ResolvedPaintServer& paint) {
  return !std::holds_alternative<PaintServer::None>(paint);
}

/**
 * Returns true only when both paints are provably identical: both none, or the same solid color.
 * A resolved reference is never reported equal, because it carries per-resolution state such as
 * its paint subtree and context remapping.
 *
 * @param lhs First paint.
 * @param rhs Second paint.
 */
inline bool IsProvablySamePaint(const ResolvedPaintServer& lhs, const ResolvedPaintServer& rhs) {
  if (std::holds_alternative<PaintResolvedReference>(lhs) || lhs.index() != rhs.index()) {
    return false;
  }
  const auto* lhsSolid = std::get_if<PaintServer::Solid>(&lhs);
  return lhsSolid == nullptr || *lhsSolid == std::get<PaintServer::Solid>(rhs);
}

/**
 * Identifies how a text span obtained a pattern paint so direct `url(#...)` references and
 * `context-fill` / `context-stroke` references to the same `<pattern>` element keep distinct
 * pattern slots when their coordinate remaps differ.
 */
enum class SpanPatternSource : std::uint8_t {
  OwnReference = 0,   //!< Direct `url(#...)` paint on the span.
  ContextFill = 1,    //!< Paint inherited via `context-fill`.
  ContextStroke = 2,  //!< Paint inherited via `context-stroke`.
};

/// Key of a (pattern, source, kind of paint) tuple for span pattern slot lookup.
inline std::uint64_t SpanPatternKey(Entity pattern, bool forStroke, SpanPatternSource source) {
  static_assert(sizeof(entt::id_type) == sizeof(std::uint32_t));
  return (static_cast<std::uint64_t>(entt::to_integral(pattern)) << 3) |
         (static_cast<std::uint64_t>(source) << 1) | static_cast<std::uint64_t>(forStroke);
}

/**
 * A pattern that a text span's own fill or stroke references (directly or through
 * `context-fill` / `context-stroke`), other than the pattern of the instance's own fill or
 * stroke. Before the instance draws its text, the driver renders the pattern's tile into the
 * span pattern slot named by its index in \ref RenderingInstanceComponent::spanPatternPaints.
 */
struct SpanPatternPaint {
  PaintResolvedReference reference;  //!< The pattern, with the tile content it renders.
  bool forStroke = false;            //!< True for a span's stroke, false for its fill.
  SpanPatternSource source = SpanPatternSource::OwnReference;  //!< Origin of the span's paint.
};

/// Most span patterns one instance records. A span referencing a further distinct pattern gets
/// no slot: like a span that paints the text element's own pattern, it paints the text element's
/// staged tile when the text has one, and otherwise paints nothing for that pattern, as for a
/// pattern with no staged tile.
inline constexpr std::size_t kMaxSpanPatternPaints = std::size_t{1} << 16;

/**
 * The span pattern slot of entry \p index of \ref RenderingInstanceComponent::spanPatternPaints
 * for the instance at \p drawOrder in the document the renderer driver numbers \p document. Draw
 * orders restart in each document's render tree, so the document number keeps slots unique to
 * their instance among the documents one driver draws into a renderer in a frame: a tile one
 * instance staged and never drew cannot be read by another instance's draw.
 *
 * @param document The driver's number for the instance's document; its low 16 bits are used.
 * @param drawOrder The instance's draw order.
 * @param index Index below \ref kMaxSpanPatternPaints.
 */
inline std::uint64_t SpanPatternSlotId(std::uint32_t document, int drawOrder, std::size_t index) {
  return (static_cast<std::uint64_t>(document & 0xFFFFu) << 48) |
         (static_cast<std::uint64_t>(static_cast<std::uint32_t>(drawOrder)) << 16) |
         static_cast<std::uint64_t>(index);
}

/**
 * An instance of the entity in the rendering tree. Each renderered entity has an instance with a
 * unique \c drawOrder, which enables this list to be sorted and traversed to render the tree.
 */
struct RenderingInstanceComponent {
  /// Default constructor.
  RenderingInstanceComponent() = default;

  /// The draw order of the element, computed from the traversal order of the tree.
  int drawOrder = 0;

  /// Last rendered descendant, including this instance when it has no rendered children.
  Entity subtreeLastEntity = entt::null;

  /// Whether the element is visible. Note that elements may still influence rendering behavior when
  /// they are hidden, such as \ref xml_pattern elements.
  bool visible = true;

  /// True if this instance establishes a new rendering layer, such as if there is opacity.
  bool isolatedLayer = false;

  /// True for instances created while instantiating an feImage fragment, including the paint,
  /// mask and marker content they draw. They are drawn only into the fragment, never by the main
  /// traversal.
  bool feImageFragment = false;

  /// Cascaded transform mapping entity-local coords to canvas coords.
  /// Applying this to a `<circle>`'s `(cx, cy)` yields that circle's canvas
  /// position. Composed with `RendererDriver::surfaceFromCanvasTransform_` as
  /// `worldFromEntityTransform * surfaceFromCanvasTransform_` (donner's
  /// left-first `operator*`: "apply entity→world, then world→surface") to
  /// form the final render CTM.
  Transform2d worldFromEntityTransform;

  std::optional<Box2d> clipRect;  //!< The clip rect of the element, if set.

  /// Whether either reference or CSS basic-shape clipping constrains this subtree.
  bool hasClipPath() const { return basicClipPath || clipPath.has_value(); }

  bool basicClipPath = false;  //!< A resolved CSS basic shape establishes a subtree clip.
  std::optional<ResolvedClipPath> clipPath;  //!< The clip path of the element, if set.

  std::optional<ResolvedMask> mask;  //!< The mask of the element, if set.

  /// The resolved marker for marker-start, if any.
  std::optional<ResolvedMarker> markerStart;

  /// The resolved marker for marker-mid, if any.
  std::optional<ResolvedMarker> markerMid;

  /// The resolved marker for marker-end, if any.
  std::optional<ResolvedMarker> markerEnd;

  /**
   * The entity containing the structural components of the instance, element-specific
   * components like \ref IdComponent.
   */
  Entity dataEntity = entt::null;

  /**
   * Set when this instance paints part of a text element rather than its own geometry: the root
   * \ref xml_text entity whose laid-out spans it draws.
   *
   * A \ref xml_tspan or \ref xml_textPath that carries `clip-path`, `mask`, or `filter` becomes
   * its own instance so those effects get their own layer, while \ref dataEntity stays the span so
   * `objectBoundingBox` effect regions resolve against the span's own box. The text root's instance
   * paints every span that no such instance claims. A span nested inside a claimed span is painted
   * by the outer instance, so its own effects are not applied yet, and a claimed span paints after
   * the text root's remaining spans rather than in document order. A `<use>` copy has no span
   * instances of its own, so it paints every span without the span-level effects.
   */
  Entity textSpanRoot = entt::null;

  /**
   * The resolved paint server for the instance's fill, if any.
   */
  ResolvedPaintServer resolvedFill = PaintServer::None();

  /**
   * The resolved paint server for the instance's stroke, if any.
   */
  ResolvedPaintServer resolvedStroke = PaintServer::None();

  /**
   * For an instance that paints text, the paints a text span whose own fill or stroke is
   * `context-fill` or `context-stroke` takes: the context element's fill and stroke, resolved as
   * the text's own fill and stroke would take them, or none outside any context element.
   */
  ResolvedPaintServer spanContextFill = PaintServer::None();

  /// The stroke counterpart of \ref spanContextFill.
  ResolvedPaintServer spanContextStroke = PaintServer::None();

  /**
   * The distinct patterns that the text spans this instance paints reference from their own fill
   * or stroke (directly or via `context-fill` / `context-stroke`), other than the instance's own
   * fill or stroke pattern. Empty for an instance that does not paint text, and for text whose
   * spans paint only the text element's own paint.
   */
  std::vector<SpanPatternPaint> spanPatternPaints;

  /**
   * Calls \p visit with the mask, marker and pattern content drawn for this instance, including the
   * pattern tiles of its text spans' own paint (\ref spanPatternPaints). That content
   * is instantiated once, as rendering instances of its own, after the first element that draws
   * it, and shared by every later element that draws the same marker, mask or pattern. It reaches
   * the frame only through the elements that draw it, never as content of its own.
   *
   * @param visit Called with the \ref SubtreeInfo of each content subtree.
   */
  template <typename Visit>
  void forEachDrawnContent(Visit&& visit) const {
    if (mask.has_value() && mask->subtreeInfo.has_value()) {
      visit(*mask->subtreeInfo);
    }
    for (const auto* marker : {&markerStart, &markerMid, &markerEnd}) {
      if (marker->has_value() && (*marker)->subtreeInfo.has_value()) {
        visit(*(*marker)->subtreeInfo);
      }
    }
    for (const auto* paint :
         {&resolvedFill, &resolvedStroke, &spanContextFill, &spanContextStroke}) {
      if (const auto* reference = std::get_if<PaintResolvedReference>(paint);
          reference != nullptr && reference->subtreeInfo.has_value()) {
        visit(*reference->subtreeInfo);
      }
    }
    for (const SpanPatternPaint& span : spanPatternPaints) {
      if (span.reference.subtreeInfo.has_value()) {
        visit(*span.reference.subtreeInfo);
      }
    }
  }

  /**
   * The resolved filter effect on this instance, if any.
   */
  std::optional<ResolvedFilterEffect> resolvedFilter;

  /**
   * Information about this elements subtree, if there is a rendering-influencing subtree attached
   * to this entity.
   */
  std::optional<SubtreeInfo> subtreeInfo;

  /**
   * Shortcut for creating a handle for the \ref dataEntity, the entity containing the structural
   * components of the instance like \ref ClassComponent.
   *
   * @param registry The registry to use.
   * @return A handle for the \ref dataEntity.
   */
  EntityHandle dataHandle(Registry& registry) const { return EntityHandle(registry, dataEntity); }

  /**
   * A handle for the entity containing style information, which may be different than the \ref
   * dataHandle if this instance is within a shadow tree.
   *
   * @param registry The registry to use.
   * @return A handle for the style entity.
   */
  EntityHandle styleHandle(Registry& registry) const {
    return EntityHandle(registry,
                        entt::to_entity(registry.storage<RenderingInstanceComponent>(), *this));
  }

  /**
   * Return true if this is a shadow tree instance.
   *
   * @param registry The registry to use.
   * @return True if this is a shadow tree instance.
   */
  bool isShadow(Registry& registry) const {
    return entt::to_entity(registry.storage<RenderingInstanceComponent>(), *this) != dataEntity;
  }
};

}  // namespace donner::svg::components

DONNER_DECLARE_ECS_STORAGE_EXTERN(::donner::svg::components::RenderingInstanceComponent)
