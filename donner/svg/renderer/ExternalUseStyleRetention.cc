#include "donner/svg/renderer/ExternalUseStyleRetention.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/FontResourceGraph.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/filter/FilterEffect.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/shape/CircleComponent.h"
#include "donner/svg/components/shape/EllipseComponent.h"
#include "donner/svg/components/shape/LineComponent.h"
#include "donner/svg/components/shape/RectComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/ExternalUseStyleContext.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg::components {
namespace {

/// Whether \p paint carries no reference: none or a solid color. Only such occurrence paints are
/// retained, so no retained state holds a handle into the host document.
bool IsPlainPaint(const ResolvedPaintServer& paint) {
  return !std::holds_alternative<PaintResolvedReference>(paint);
}

/// The occurrence inputs a referenced subtree's computed styles were derived from.
struct OccurrenceInputs {
  /// The host's computed style the subtree was styled under.
  std::shared_ptr<const ComputedStyle> parent;
  ResolvedPaintServer fill;
  ResolvedPaintServer stroke;
  /// Whether restyling the subtree for these inputs refused an inherited host resource.
  bool unsupportedResource = false;
  /// Fonts the host lent; text laid out under other lent fonts must be laid out again.
  std::uint64_t hostFontKey = 0;

  bool matches(const ExternalUseStyleContext& occurrence) const {
    const std::shared_ptr<const ComputedStyle>& current = occurrence.parent.style;
    // Records never change once stored, so the same record has the same values.
    return current &&
           (parent == current || (parent->properties == current->properties &&
                                  parent->customProperties == current->customProperties &&
                                  parent->resourceOpacities == current->resourceOpacities)) &&
           hostFontKey == occurrence.hostFontKey && IsProvablySamePaint(fill, occurrence.fill) &&
           IsProvablySamePaint(stroke, occurrence.stroke);
  }
};

/// What the coordinate system of a referenced subtree was when it was laid out.
struct LayoutInputs {
  /// The viewport the `<use>` established, if any. A `<use>` of a whole document establishes none.
  std::optional<Box2d> viewport;
  /// The viewport around the referencing `<use>` in its host document, if this is a fragment
  /// instance.
  std::optional<Box2d> hostViewport;
  /// The `viewBox` of the subtree's root, if it had one.
  std::optional<Box2d> viewBox;

  /// Whether a layout for these inputs also holds for \p other. A `viewBox` hides the established
  /// viewport from the content, while `hostViewport` still applies to percentages on descendants of
  /// a non-viewport root or on the root's own transform when it depends on the viewBox.
  bool holdsFor(const LayoutInputs& other, bool rootTransformUsesViewBox) const {
    const bool hostViewportMatters = !viewport || !other.viewport || rootTransformUsesViewBox;
    return (!hostViewportMatters || hostViewport == other.hostViewport) &&
           viewBox == other.viewBox && (viewBox || viewport == other.viewport);
  }
};

/// A referenced subtree that is styled for an occurrence rather than for its own document.
struct RetainedSubtree {
  Entity root;
  /// Inputs the subtree is styled for, or `std::nullopt` once a restyle may have reached it
  /// without them.
  std::optional<OccurrenceInputs> inputs;
  /// Value of \ref ExternalUseRetainedState::draws when this subtree was last drawn.
  std::uint64_t lastDrawn = 0;
  /// What the subtree was last laid out for, or `std::nullopt` if its layout was dropped. Rebuilds
  /// for other occurrences lay the subtree out in this viewport too, see
  /// \ref InstallOtherViewports.
  std::optional<LayoutInputs> layout;
};

/// The occurrence the rendering instances were last built for.
struct RenderTreeOccurrence {
  Entity root;
  ResolvedPaintServer fill;
  ResolvedPaintServer stroke;
  /// The viewport the `<use>` establishes for a referenced `<symbol>` or `<svg>`, if any.
  std::optional<Box2d> viewport;
  /// The viewport around the referencing `<use>` in its host document, if this is a fragment
  /// instance.
  std::optional<Box2d> hostViewport;
  /// Fonts the host lent when the instances were built.
  std::uint64_t hostFontKey = 0;

  bool matches(const ExternalUseStyleContext& occurrence,
               const std::optional<Box2d>& occurrenceViewport) const {
    return root == occurrence.root && hostFontKey == occurrence.hostFontKey &&
           IsProvablySamePaint(fill, occurrence.fill) &&
           IsProvablySamePaint(stroke, occurrence.stroke) && viewport == occurrenceViewport;
  }
};

/// Stored in the referenced document's registry context.
struct ExternalUseRetainedState {
  ExternalUseRetainedState() = default;
  ExternalUseRetainedState(ExternalUseRetainedState&&) noexcept = default;
  ExternalUseRetainedState& operator=(ExternalUseRetainedState&&) noexcept = default;
  // Declared explicitly: the registry context copies any value whose type reports itself
  // copyable, and a vector does even when its elements are not.
  ExternalUseRetainedState(const ExternalUseRetainedState&) = delete;
  ExternalUseRetainedState& operator=(const ExternalUseRetainedState&) = delete;

  std::vector<RetainedSubtree> subtrees;
  std::optional<RenderTreeOccurrence> renderTree;
  /// Root of the occurrence being drawn when it must not outlive its draw, else `entt::null`.
  Entity unretainedRoot = entt::null;
  std::uint64_t draws = 0;
};

template <typename T>
T& GetOrEmplaceContext(Registry& registry) {
  if (T* existing = registry.ctx().find<T>()) {
    return *existing;
  }
  return registry.ctx().emplace<T>();
}

/// Drop \p root's style-derived state (computed styles and stops, layout, text layout) so the next
/// render-tree preparation restyles the subtree under whichever occurrence context, if any, is
/// installed then. Path, paint server and filter data are rebuilt from computed styles on every
/// preparation.
void InvalidateSubtree(Registry& registry, Entity root) {
  if (!registry.valid(root) || !registry.all_of<donner::components::TreeComponent>(root)) {
    return;
  }
  // An instance and the document's own layout, or another instance, differ in viewport.
  LayoutSystem().invalidate(EntityHandle(registry, root), /*viewportChanged=*/true);
  std::vector<Entity> pending{root};
  while (!pending.empty()) {
    const Entity entity = pending.back();
    pending.pop_back();
    StyleSystem().invalidateComputed(EntityHandle(registry, entity));
    registry.remove<ComputedStopComponent>(entity);
    registry.get_or_emplace<DirtyFlagsComponent>(entity).mark(DirtyFlagsComponent::All);
    if (registry.all_of<TextRootComponent>(entity)) {
      (void)InvalidateTextLayout(EntityHandle(registry, entity));
    }
    for (Entity child = registry.get<donner::components::TreeComponent>(entity).firstChild();
         child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      pending.push_back(child);
    }
  }
  InvalidateFontResourcePreparation(registry);
}

/// Drop every rendering instance and the occurrence's context paint, which may refer to the host.
void DropOccurrenceRenderState(Registry& registry, ExternalUseRetainedState& state) {
  registry.clear<RenderingInstanceComponent>();
  state.renderTree.reset();
  GetOrEmplaceContext<RenderTreeState>(registry).needsInstanceRebuild = true;
  if (auto* context = registry.ctx().find<RenderingContext>()) {
    context->clearInitialContextPaint();
  }
}

bool IsAncestorOrSelf(const Registry& registry, Entity ancestor, Entity entity) {
  while (entity != entt::null && registry.valid(entity)) {
    if (entity == ancestor) {
      return true;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
    entity = tree ? tree->parent() : entt::null;
  }
  return false;
}

bool Overlaps(const Registry& registry, Entity lhs, Entity rhs) {
  return IsAncestorOrSelf(registry, lhs, rhs) || IsAncestorOrSelf(registry, rhs, lhs);
}

/// Snapshot \p occurrence's inputs, sharing the computed record and its existing lifetime charge.
std::optional<OccurrenceInputs> SnapshotInputs(const ExternalUseStyleContext& occurrence) {
  if (!occurrence.parent.style) {
    return std::nullopt;
  }
  return OccurrenceInputs{.parent = occurrence.parent.style,
                          .fill = occurrence.fill,
                          .stroke = occurrence.stroke,
                          .hostFontKey = occurrence.hostFontKey};
}

/**
 * Restyle and forget the least recently drawn subtree other than \p keep, forgetting the inputs of
 * every retained subtree that overlaps it. The eviction marks those subtrees dirty after this
 * occurrence's `ForgetInputsReachedByRestyle` pass, so the coming preparation restyles them under
 * the current occurrence without anything else resetting their saved inputs.
 */
void EvictLeastRecentlyDrawn(Registry& registry, ExternalUseRetainedState& state, Entity keep) {
  auto victim = state.subtrees.end();
  for (auto it = state.subtrees.begin(); it != state.subtrees.end(); ++it) {
    if (it->root != keep && (victim == state.subtrees.end() || it->lastDrawn < victim->lastDrawn)) {
      victim = it;
    }
  }
  if (victim == state.subtrees.end()) {
    return;
  }
  const Entity evicted = victim->root;
  InvalidateSubtree(registry, evicted);
  state.subtrees.erase(victim);
  for (RetainedSubtree& other : state.subtrees) {
    if (Overlaps(registry, other.root, evicted)) {
      other.inputs.reset();
    }
  }
}

std::vector<Entity> StyleDirtyEntities(Registry& registry) {
  std::vector<Entity> entities;
  for (const auto& [entity, dirty] : registry.view<DirtyFlagsComponent>().each()) {
    if (dirty.test(DirtyFlagsComponent::Style)) {
      entities.push_back(entity);
    }
  }
  return entities;
}

/// Whether the next preparation restyles every element: a first build, a whole-document restyle,
/// or any rebuild of an animated document.
bool RestylesWholeDocument(Registry& registry, const RenderTreeState& renderState,
                           bool restylingCurrent) {
  if (!renderState.hasBeenBuilt || renderState.needsFullStyleRecompute) {
    return true;
  }
  const bool rebuilds = restylingCurrent || renderState.needsFullRebuild ||
                        !registry.view<DirtyFlagsComponent>().empty();
  return rebuilds && !registry.view<AnimatedValuesComponent>().empty();
}

/**
 * Forget the inputs of every retained subtree other than \p current's that the next preparation
 * restyles. That restyle runs under the current occurrence alone, so it leaves those subtrees
 * without their own inputs.
 */
void ForgetInputsReachedByRestyle(Registry& registry, ExternalUseRetainedState& state,
                                  const RenderTreeState& renderState, Entity current,
                                  bool restylingCurrent) {
  const bool wholeDocument = RestylesWholeDocument(registry, renderState, restylingCurrent);
  const std::vector<Entity> styleDirty =
      wholeDocument ? std::vector<Entity>() : StyleDirtyEntities(registry);
  for (RetainedSubtree& subtree : state.subtrees) {
    const bool reached =
        wholeDocument || std::any_of(styleDirty.begin(), styleDirty.end(), [&](Entity entity) {
          return IsAncestorOrSelf(registry, subtree.root, entity);
        });
    if (subtree.root != current && reached) {
      subtree.inputs.reset();
    }
  }
}

/**
 * Drop the style-derived state of \p root's subtree and of every retained subtree that is its
 * ancestor, forgetting those ancestors, since \p root's subtree reads them, such as the root's font
 * size for rem lengths. Returns \p root and the forgotten ancestor roots.
 */
std::vector<Entity> InvalidateWithRetainedAncestors(Registry& registry,
                                                    ExternalUseRetainedState& state, Entity root) {
  std::vector<Entity> invalidated{root};
  for (const RetainedSubtree& other : state.subtrees) {
    if (other.root != root && IsAncestorOrSelf(registry, other.root, root)) {
      invalidated.push_back(other.root);
    }
  }
  for (const Entity entity : invalidated) {
    InvalidateSubtree(registry, entity);
  }
  std::erase_if(state.subtrees, [&](const RetainedSubtree& s) {
    return s.root != root &&
           std::find(invalidated.begin(), invalidated.end(), s.root) != invalidated.end();
  });
  return invalidated;
}

/**
 * Restyle \p occurrence's subtree for its inputs, first restoring every retained ancestor subtree
 * to the document's own styles. Forgets the inputs of every retained subtree the restyle overlaps.
 * Returns the occurrence's entry, which records the inputs only when \p retain is set.
 */
RetainedSubtree& RestyleForOccurrence(Registry& registry, ExternalUseRetainedState& state,
                                      const ExternalUseStyleContext& occurrence, bool retain) {
  const std::vector<Entity> invalidated =
      InvalidateWithRetainedAncestors(registry, state, occurrence.root);
  for (RetainedSubtree& other : state.subtrees) {
    if (other.root != occurrence.root &&
        std::any_of(invalidated.begin(), invalidated.end(),
                    [&](Entity root) { return Overlaps(registry, other.root, root); })) {
      other.inputs.reset();
    }
  }
  auto entry = std::find_if(state.subtrees.begin(), state.subtrees.end(),
                            [&](const RetainedSubtree& s) { return s.root == occurrence.root; });
  if (entry == state.subtrees.end()) {
    if (state.subtrees.size() >= ExternalUseStyleRetention::kMaximumRetainedSubtrees) {
      EvictLeastRecentlyDrawn(registry, state, occurrence.root);
    }
    entry = state.subtrees.insert(state.subtrees.end(), RetainedSubtree{.root = occurrence.root});
  }
  entry->inputs.reset();
  // The layout is dropped too, and made again in the viewport of this draw.
  entry->layout.reset();
  if (retain) {
    entry->inputs = SnapshotInputs(occurrence);
  }
  return *entry;
}

/// Whether no property in \p properties, a copy, has a length that is relative to anything.
template <typename Properties>
bool HasAbsoluteLengths(Properties properties) {
  return std::apply(
      [](const auto&... property) {
        return ((!property.get() || property.get()->isAbsoluteSize()) && ...);
      },
      properties.allProperties());
}

bool HasAbsoluteLengths(const LineComponent& line) {
  return line.x1.isAbsoluteSize() && line.y1.isAbsoluteSize() && line.x2.isAbsoluteSize() &&
         line.y2.isAbsoluteSize();
}

/// Whether the \p Component of \p entity holds absolute lengths only. A shape without geometry
/// attributes has no such component, and its default lengths are absolute.
template <typename Component>
bool HasAbsoluteShape(const Registry& registry, Entity entity) {
  const auto* shape = registry.try_get<Component>(entity);
  if constexpr (std::is_same_v<Component, LineComponent>) {
    return !shape || HasAbsoluteLengths(*shape);
  } else {
    return !shape || HasAbsoluteLengths(shape->properties);
  }
}

/// Whether \p entity is a `<g>` or a shape whose attributes hold absolute lengths only.
bool HasAbsoluteGeometry(const Registry& registry, Entity entity, ElementType type) {
  switch (type) {
    case ElementType::G:
    case ElementType::Path:
    case ElementType::Polygon:
    case ElementType::Polyline: return true;
    case ElementType::Rect: return HasAbsoluteShape<RectComponent>(registry, entity);
    case ElementType::Circle: return HasAbsoluteShape<CircleComponent>(registry, entity);
    case ElementType::Ellipse: return HasAbsoluteShape<EllipseComponent>(registry, entity);
    case ElementType::Line: return HasAbsoluteShape<LineComponent>(registry, entity);
    default: return false;
  }
}

bool IsColorOrNone(const std::optional<PaintServer>& paint) {
  return !paint || paint->is<PaintServer::None>() || paint->is<PaintServer::Solid>();
}

bool HasAbsoluteStroke(const PropertyRegistry& style) {
  const std::optional<StrokeDasharray> dashes = style.strokeDasharray.get();
  return style.strokeWidth.get().value().isAbsoluteSize() &&
         style.strokeDashoffset.get().value().isAbsoluteSize() &&
         (!dashes || std::all_of(dashes->begin(), dashes->end(),
                                 [](const Lengthd& dash) { return dash.isAbsoluteSize(); }));
}

bool HasReferenceOrEffect(const PropertyRegistry& style) {
  const auto filter = style.filter.get();
  return !IsColorOrNone(style.fill.get()) || !IsColorOrNone(style.stroke.get()) ||
         style.clipPath.get() || style.hasMaskLayers() || style.markerStart.get() ||
         style.markerMid.get() || style.markerEnd.get() || (filter && !filter->empty());
}

/// Whether the transform of \p entity, if any, is the same in every viewport.
bool HasAbsoluteTransform(const Registry& registry, Entity entity, const PropertyRegistry& style) {
  const auto* component = registry.try_get<TransformComponent>(entity);
  const auto transform = component ? component->transform.get() : std::nullopt;
  if (!transform) {
    return true;
  }
  const TransformOrigin origin = style.transformOrigin.get().value();
  return transform->isConstant() && origin.x.isAbsoluteSize() && origin.y.isAbsoluteSize();
}

/**
 * Whether the style and geometry of \p entity are known not to depend on the viewport. Properties
 * that are parsed for their element only, such as `width` or `transform` in a stylesheet, are not
 * looked into: any of them counts as dependent.
 */
bool IsSizeIndependent(const Registry& registry, Entity entity, bool isViewportRoot) {
  const auto* type = registry.try_get<ElementTypeComponent>(entity);
  const auto* style = registry.try_get<ComputedStyleComponent>(entity);
  if (!type || !style || !style->properties()) {
    return false;
  }
  const PropertyRegistry& properties = *style->properties();
  return (isViewportRoot ? type->type() == ElementType::Symbol
                         : HasAbsoluteGeometry(registry, entity, type->type())) &&
         properties.unparsedProperties.empty() && HasAbsoluteStroke(properties) &&
         !HasReferenceOrEffect(properties) && HasAbsoluteTransform(registry, entity, properties);
}

/// Whether \p entity describes the content around it. It draws nothing, and neither does anything
/// in it.
bool IsDescriptive(const Registry& registry, Entity entity) {
  const auto* type = registry.try_get<ElementTypeComponent>(entity);
  return type && (type->type() == ElementType::Title || type->type() == ElementType::Desc ||
                  type->type() == ElementType::Metadata);
}

/**
 * Whether \p root's subtree holds only elements whose layout is known to be the same in every
 * viewport: a `<symbol>` with groups and shapes in absolute lengths. Descriptive elements are
 * passed over together with their children. Everything else counts as dependent. The clip and the
 * position of the symbol are read from the viewport for every draw. Stops at the first dependent
 * element, and visits each one at most once, which is less than the layout of the whole document
 * that it avoids or precedes.
 */
bool IsSubtreeSizeIndependent(const Registry& registry, RenderTreeState& renderState, Entity root,
                              bool isViewportRoot) {
  std::vector<Entity> pending{root};
  while (!pending.empty()) {
    const Entity entity = pending.back();
    pending.pop_back();
    ++renderState.counters.sizeIndependenceVisits;
    if (IsDescriptive(registry, entity)) {
      continue;
    }
    if (!IsSizeIndependent(registry, entity, isViewportRoot && entity == root)) {
      return false;
    }
    for (Entity child = registry.get<donner::components::TreeComponent>(entity).firstChild();
         child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      pending.push_back(child);
    }
  }
  return true;
}

/**
 * Whether the layout of \p subtree also holds in \p viewport. Decided from the current content for
 * every draw in another size, so there is nothing to forget when the content changes; a document
 * with pending changes or animations is laid out again.
 */
bool KeepsLayoutInViewport(const Registry& registry, RenderTreeState& renderState,
                           const RetainedSubtree& subtree, const std::optional<Box2d>& viewport) {
  const bool compatibleViewport = viewport
                                      ? (subtree.layout && subtree.layout->viewport &&
                                         subtree.layout->viewport->topLeft == viewport->topLeft)
                                      : (subtree.layout && !subtree.layout->viewport);
  return compatibleViewport && !renderState.needsFullRebuild &&
         !renderState.needsFullStyleRecompute &&
         registry.view<const DirtyFlagsComponent>().empty() &&
         registry.view<const AnimationTimingComponent>().empty() &&
         registry.view<const AnimatedValuesComponent>().empty() &&
         IsSubtreeSizeIndependent(registry, renderState, subtree.root, viewport.has_value());
}

/**
 * Lay out \p occurrence's subtree again if its retained layout is not for \p viewport, which
 * percentages in it refer to. A target with a `viewBox` has its own coordinate system, so its
 * content depends on that instead of the viewport. Content in absolute lengths depends on neither.
 *
 * @return True if the retained layout was kept for a different viewport because the subtree is
 *   size-independent.
 */
bool InvalidateLayoutForOtherViewport(Registry& registry, ExternalUseRetainedState& state,
                                      RenderTreeState& renderState,
                                      ExternalUseStyleContext& occurrence,
                                      const std::optional<Box2d>& viewport,
                                      const std::optional<Box2d>& hostViewport,
                                      bool rootTransformUsesViewBox) {
  const auto entry =
      std::find_if(state.subtrees.begin(), state.subtrees.end(),
                   [&](const RetainedSubtree& s) { return s.root == occurrence.root; });
  if (entry == state.subtrees.end()) {
    return false;
  }
  const LayoutInputs inputs{.viewport = viewport,
                            .hostViewport = hostViewport,
                            .viewBox = PresentedViewBox(registry, occurrence.root)};
  if (entry->layout && !entry->layout->holdsFor(inputs, rootTransformUsesViewBox) &&
      !rootTransformUsesViewBox && KeepsLayoutInViewport(registry, renderState, *entry, viewport)) {
    // Keep the record: it names what the subtree is laid out for.
    return true;
  }
  const std::optional<LayoutInputs> previous = std::exchange(entry->layout, inputs);
  if (!previous || previous->holdsFor(inputs, rootTransformUsesViewBox)) {
    return false;
  }
  InvalidateSubtree(registry, occurrence.root);
  if (viewport) {
    registry.emplace_or_replace<ComputedShadowSizedElementComponent>(occurrence.root, *viewport);
  }
  ForgetInputsReachedByRestyle(registry, state, renderState, occurrence.root,
                               /*restylingCurrent=*/true);
  // The restyle finds any refusal of the occurrence's inherited resources again.
  occurrence.unsupportedResource = false;
  return false;
}

/**
 * Give every retained subtree other than \p current's the viewport of its own `<use>` until
 * \ref RemoveOtherViewports. A full rebuild lays out the whole document, so this keeps the layout
 * of those subtrees valid for their next draw. Subtrees without inputs are laid out again anyway.
 * Those with inputs do not overlap \p current's, whose restyle resets the inputs of all that do.
 */
void InstallOtherViewports(Registry& registry, const ExternalUseRetainedState& state,
                           Entity current) {
  for (const RetainedSubtree& other : state.subtrees) {
    if (other.root != current && other.inputs && other.layout && registry.valid(other.root)) {
      if (const std::optional<Box2d> box =
              other.layout->viewport ? other.layout->viewport : other.layout->hostViewport) {
        registry.emplace_or_replace<ComputedShadowSizedElementComponent>(other.root, *box);
      }
    }
  }
}

void RemoveOtherViewports(Registry& registry, const ExternalUseRetainedState& state,
                          Entity current) {
  for (const RetainedSubtree& other : state.subtrees) {
    if (other.root != current && registry.valid(other.root)) {
      registry.remove<ComputedShadowSizedElementComponent>(other.root);
    }
  }
}

/// Restore \p root's subtree to the document's own styles and forget it.
void RestoreSubtree(Registry& registry, ExternalUseRetainedState& state, Entity root) {
  InvalidateSubtree(registry, root);
  std::erase_if(state.subtrees, [&](const RetainedSubtree& s) { return s.root == root; });
}

/// The element a gradient, pattern or `<use>` inherits from or instantiates, if any.
std::optional<ResolvedReference> ReferencedElement(Registry& registry, Entity entity) {
  if (const auto* gradient = registry.try_get<GradientComponent>(entity);
      gradient && gradient->href) {
    return gradient->href->resolve(registry);
  }
  if (const auto* pattern = registry.try_get<PatternComponent>(entity); pattern && pattern->href) {
    return pattern->href->resolve(registry);
  }
  if (const auto* shadowTree = registry.try_get<ShadowTreeComponent>(entity)) {
    return shadowTree->mainTargetEntity(registry);
  }
  return std::nullopt;
}

/// Whether \p handle names an element of \p registry outside \p root's subtree.
bool IsOutside(const Registry& registry, Entity root, const EntityHandle& handle) {
  return handle && handle.registry() == &registry &&
         !IsAncestorOrSelf(registry, root, handle.entity());
}

bool IsOutside(Registry& registry, Entity root, const std::optional<Reference>& reference) {
  if (!reference) {
    return false;
  }
  const std::optional<ResolvedReference> resolved = reference->resolve(registry);
  return resolved && IsOutside(registry, root, resolved->handle);
}

bool PaintIsOutside(const Registry& registry, Entity root, const ResolvedPaintServer& paint) {
  const auto* reference = std::get_if<PaintResolvedReference>(&paint);
  return reference != nullptr && IsOutside(registry, root, reference->reference.handle);
}

/// Whether a resolved clip path, mask or marker names an element outside \p root's subtree.
template <typename Resolved>
bool ResolvedIsOutside(const Registry& registry, Entity root,
                       const std::optional<Resolved>& value) {
  return value && IsOutside(registry, root, value->reference.handle);
}

/// Whether \p instance resolved a paint server, clip path, mask, marker or filter outside
/// \p root's subtree.
bool InstanceReadsOutside(const Registry& registry, Entity root,
                          const RenderingInstanceComponent& instance) {
  const auto* filter =
      instance.resolvedFilter ? std::get_if<ResolvedReference>(&*instance.resolvedFilter) : nullptr;
  return PaintIsOutside(registry, root, instance.resolvedFill) ||
         PaintIsOutside(registry, root, instance.resolvedStroke) ||
         ResolvedIsOutside(registry, root, instance.clipPath) ||
         ResolvedIsOutside(registry, root, instance.mask) ||
         ResolvedIsOutside(registry, root, instance.markerStart) ||
         ResolvedIsOutside(registry, root, instance.markerMid) ||
         ResolvedIsOutside(registry, root, instance.markerEnd) ||
         (filter != nullptr && IsOutside(registry, root, filter->handle));
}

std::optional<Reference> PaintReference(const std::optional<PaintServer>& paint) {
  const auto* reference =
      paint ? std::get_if<PaintServer::ElementReference>(&paint->value) : nullptr;
  return reference ? std::optional<Reference>(reference->reference) : std::nullopt;
}

/// Whether \p style references a paint server, clip path, mask, marker or filter outside
/// \p root's subtree. Covers elements without rendering instances, such as paint server content.
std::optional<Reference> ClipReference(const std::optional<ClipPath>& clip) {
  const auto* reference = clip ? std::get_if<Reference>(&clip->value) : nullptr;
  return reference ? std::optional<Reference>(*reference) : std::nullopt;
}

bool FilterIsOutside(Registry& registry, Entity root,
                     const std::optional<std::vector<FilterEffect>>& filters) {
  return filters && std::any_of(filters->begin(), filters->end(), [&](const FilterEffect& effect) {
           const auto* reference = std::get_if<FilterEffect::ElementReference>(&effect.value);
           return reference && IsOutside(registry, root, reference->reference);
         });
}

bool MaskIsOutside(Registry& registry, Entity root,
                   const std::optional<std::vector<MaskImageSource>>& images) {
  return images && std::any_of(images->begin(), images->end(), [&](const MaskImageSource& src) {
           const auto* reference = std::get_if<Reference>(&src.value);
           return reference && IsOutside(registry, root, *reference);
         });
}

bool StyleReadsOutside(Registry& registry, Entity root, const PropertyRegistry& style) {
  return IsOutside(registry, root, PaintReference(style.fill.get())) ||
         IsOutside(registry, root, PaintReference(style.stroke.get())) ||
         IsOutside(registry, root, ClipReference(style.clipPath.get())) ||
         MaskIsOutside(registry, root, style.maskImage.get()) ||
         IsOutside(registry, root, style.markerStart.get()) ||
         IsOutside(registry, root, style.markerMid.get()) ||
         IsOutside(registry, root, style.markerEnd.get()) ||
         FilterIsOutside(registry, root, style.filter.get());
}

/// Whether \p entity is an element whose reference this check does not model.
bool IsUnmodeledReference(const Registry& registry, Entity entity) {
  const auto* type = registry.try_get<ElementTypeComponent>(entity);
  return type && (type->type() == ElementType::FeImage || type->type() == ElementType::TextPath ||
                  type->type() == ElementType::MPath);
}

/// Whether \p entity, inside \p root's subtree, reads any element outside that subtree.
bool ElementReadsOutside(Registry& registry, Entity root, Entity entity) {
  if (IsUnmodeledReference(registry, entity)) {
    return true;
  }
  const auto* instance = registry.try_get<RenderingInstanceComponent>(entity);
  const auto* style = registry.try_get<ComputedStyleComponent>(entity);
  const std::optional<ResolvedReference> referenced = ReferencedElement(registry, entity);
  return (instance && InstanceReadsOutside(registry, root, *instance)) ||
         (style && style->properties() &&
          StyleReadsOutside(registry, root, *style->properties())) ||
         (referenced && IsOutside(registry, root, referenced->handle));
}

/**
 * Whether drawing \p root's subtree may read any element outside it. Content that an outside
 * element pulls in, such as a pattern's children or the gradients those use, is not followed: any
 * outside reference counts.
 */
bool ReadsOutsideSubtree(Registry& registry, Entity root) {
  std::vector<Entity> pending{root};
  while (!pending.empty()) {
    const Entity entity = pending.back();
    pending.pop_back();
    if (ElementReadsOutside(registry, root, entity)) {
      return true;
    }
    for (Entity child = registry.get<donner::components::TreeComponent>(entity).firstChild();
         child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      pending.push_back(child);
    }
  }
  return false;
}

/**
 * Whether \p root's subtree holds a `<use>` the installed instance expands but that has no shadow
 * tree, as a definition use is left when the render tree was built for another root. A full
 * rebuild gives every such use a shadow tree component, even one whose expansion is refused for a
 * cycle or a resource limit, so the check does not fire again until another root's rebuild.
 */
bool HasUnexpandedUse(Registry& registry, Entity root) {
  std::vector<Entity> pending{root};
  while (!pending.empty()) {
    const Entity entity = pending.back();
    pending.pop_back();
    const auto* shadowTree = registry.try_get<ShadowTreeComponent>(entity);
    const auto* type = registry.try_get<ElementTypeComponent>(entity);
    if (shadowTree && type && type->type() == ElementType::Use &&
        !registry.all_of<ComputedShadowTreeComponent>(entity) &&
        shadowTree->mainTargetEntity(registry) &&
        !IsDormantDefinitionUse(registry, entity, *shadowTree)) {
      return true;
    }
    for (Entity child = registry.get<donner::components::TreeComponent>(entity).firstChild();
         child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      pending.push_back(child);
    }
  }
  return false;
}

/// Whether the transform of \p root, as of the last build, depends on the size of the viewBox
/// around the `<use>`. Without a computed transform it may.
bool RootTransformUsesViewBox(const Registry& registry, Entity root) {
  const auto* transform = registry.try_get<ComputedLocalTransformComponent>(root);
  return transform == nullptr || transform->usesViewBox;
}

/// The host viewport around the external `<use>` being drawn, if one is active.
std::optional<Box2d> HostViewportOf(const Registry& registry) {
  const auto* instance = ExternalUseInstance(registry);
  return instance ? std::optional<Box2d>(instance->hostViewport) : std::nullopt;
}

/// Whether the retained render tree instances can be reused for \p occurrence without rebuilding.
bool CanReuseRenderTree(const ExternalUseRetainedState& state,
                        const ExternalUseStyleContext& occurrence,
                        const std::optional<Box2d>& viewport,
                        const std::optional<Box2d>& hostViewport, bool retain,
                        bool rootTransformUsesViewBox, bool keptForOtherViewport) {
  if (!retain || !state.renderTree || !state.renderTree->matches(occurrence, viewport)) {
    return false;
  }
  const bool hostViewportMatters = rootTransformUsesViewBox || (!viewport && !keptForOtherViewport);
  return !hostViewportMatters || state.renderTree->hostViewport == hostViewport;
}

}  // namespace

void ExternalUseStyleRetention::PrepareOccurrence(Registry& registry) {
  auto& occurrence = registry.ctx().get<ExternalUseStyleContext>();
  auto& state = GetOrEmplaceContext<ExternalUseRetainedState>(registry);
  auto& renderState = GetOrEmplaceContext<RenderTreeState>(registry);
  const bool retain = IsPlainPaint(occurrence.fill) && IsPlainPaint(occurrence.stroke);

  auto retained = std::find_if(state.subtrees.begin(), state.subtrees.end(),
                               [&](const RetainedSubtree& s) { return s.root == occurrence.root; });
  const bool matches = retain && retained != state.subtrees.end() && retained->inputs &&
                       retained->inputs->matches(occurrence);
  ForgetInputsReachedByRestyle(registry, state, renderState, occurrence.root, !matches);
  RetainedSubtree& entry =
      matches ? *retained : RestyleForOccurrence(registry, state, occurrence, retain);
  entry.lastDrawn = ++state.draws;
  state.unretainedRoot = retain ? entt::null : occurrence.root;
  // A retained subtree is not restyled, so it does not refuse its inherited resources again; a
  // root that is restyled anyway finds the refusal itself.
  const auto* rootDirty = registry.try_get<DirtyFlagsComponent>(occurrence.root);
  occurrence.unsupportedResource = matches && entry.inputs->unsupportedResource &&
                                   !renderState.needsFullStyleRecompute &&
                                   !(rootDirty && rootDirty->test(DirtyFlagsComponent::Style));
}

void ExternalUseStyleRetention::PrepareInstance(Registry& registry) {
  auto& occurrence = registry.ctx().get<ExternalUseStyleContext>();
  auto* state = registry.ctx().find<ExternalUseRetainedState>();
  if (state == nullptr) {
    return;
  }
  const auto* sized = registry.try_get<ComputedShadowSizedElementComponent>(occurrence.root);
  const std::optional<Box2d> viewport = sized ? std::optional<Box2d>(sized->bounds) : std::nullopt;
  const std::optional<Box2d> hostViewport = HostViewportOf(registry);
  auto& renderState = GetOrEmplaceContext<RenderTreeState>(registry);
  const bool rootTransformUsesViewBox = RootTransformUsesViewBox(registry, occurrence.root);
  const bool keptForOtherViewport = InvalidateLayoutForOtherViewport(
      registry, *state, renderState, occurrence, viewport, hostViewport, rootTransformUsesViewBox);
  InstallOtherViewports(registry, *state, occurrence.root);
  const bool retain = state->unretainedRoot == entt::null;
  if (CanReuseRenderTree(*state, occurrence, viewport, hostViewport, retain,
                         rootTransformUsesViewBox, keptForOtherViewport)) {
    if (viewport) {
      // An edit may make the root transform depend on the host viewport; this draw then builds the
      // instances for this size.
      state->renderTree->hostViewport = hostViewport;
    }
    return;
  }
  renderState.needsInstanceRebuild = true;
  state->renderTree.reset();
  if (retain) {
    state->renderTree = RenderTreeOccurrence{.root = occurrence.root,
                                             .fill = occurrence.fill,
                                             .stroke = occurrence.stroke,
                                             .viewport = viewport,
                                             .hostViewport = hostViewport,
                                             .hostFontKey = occurrence.hostFontKey};
  }
  if (HasUnexpandedUse(registry, occurrence.root)) {
    // A rebuild for another root re-expanded only the `<use>` elements that root presents, so
    // this subtree's definition uses need the shadow trees a full rebuild instantiates.
    renderState.needsFullRebuild = true;
    ForgetInputsReachedByRestyle(registry, *state, renderState, occurrence.root,
                                 /*restylingCurrent=*/true);
  }
}

void ExternalUseStyleRetention::ScheduleFullRestyle(Registry& registry) {
  auto& renderState = GetOrEmplaceContext<RenderTreeState>(registry);
  renderState.requestFullStyleRecompute();
  renderState.needsFullRebuild = true;
  auto* occurrence = registry.ctx().find<ExternalUseStyleContext>();
  if (occurrence != nullptr) {
    // The restyle finds any refusal of the occurrence's inherited resources again.
    occurrence->unsupportedResource = false;
  }
  auto* state = registry.ctx().find<ExternalUseRetainedState>();
  if (occurrence != nullptr && state != nullptr) {
    ForgetInputsReachedByRestyle(registry, *state, renderState, occurrence->root,
                                 /*restylingCurrent=*/true);
  }
}

// Only self-contained subtrees keep their retained styles next to others: a sheet whose sprites
// share top-level gradients, patterns or filters restores the other subtrees, and so restyles them,
// for every occurrence that reads outside its own subtree.
bool ExternalUseStyleRetention::RestoreOtherSubtreesIfReadingOutside(Registry& registry) {
  const auto* occurrence = registry.ctx().find<ExternalUseStyleContext>();
  auto* state = registry.ctx().find<ExternalUseRetainedState>();
  if (occurrence == nullptr || state == nullptr || state->subtrees.size() < 2 ||
      !ReadsOutsideSubtree(registry, occurrence->root)) {
    return false;
  }
  const Entity root = occurrence->root;
  for (const RetainedSubtree& subtree : state->subtrees) {
    if (subtree.root != root) {
      InvalidateSubtree(registry, subtree.root);
    }
  }
  std::erase_if(state->subtrees, [&](const RetainedSubtree& s) { return s.root != root; });
  return true;
}

void ExternalUseStyleRetention::FinishOccurrence(Registry& registry) {
  const auto& occurrence = registry.ctx().get<ExternalUseStyleContext>();
  auto* state = registry.ctx().find<ExternalUseRetainedState>();
  if (state == nullptr) {
    return;
  }
  const auto entry =
      std::find_if(state->subtrees.begin(), state->subtrees.end(),
                   [&](const RetainedSubtree& s) { return s.root == occurrence.root; });
  if (entry != state->subtrees.end() && entry->inputs) {
    entry->inputs->unsupportedResource = occurrence.unsupportedResource;
  }
  RemoveOtherViewports(registry, *state, occurrence.root);
  const auto* budget = registry.ctx().find<StyleResourceBudget>();
  const bool limited = budget != nullptr && budget->rejected();
  if (state->unretainedRoot == entt::null && !limited) {
    return;
  }
  state->unretainedRoot = entt::null;
  RestoreSubtree(registry, *state, occurrence.root);
  DropOccurrenceRenderState(registry, *state);
}

void ExternalUseStyleRetention::RestoreStandalone(Registry& registry) {
  const bool drawingOccurrence = registry.ctx().contains<ExternalUseStyleContext>();
  assert(!drawingOccurrence && "RestoreStandalone called while an external use is drawing");
  auto* state = registry.ctx().find<ExternalUseRetainedState>();
  if (drawingOccurrence || state == nullptr) {
    return;
  }
  for (const RetainedSubtree& subtree : state->subtrees) {
    InvalidateSubtree(registry, subtree.root);
  }
  DropOccurrenceRenderState(registry, *state);
  registry.ctx().erase<ExternalUseRetainedState>();
}

void ExternalUseStyleRetention::RestoreStandaloneForRead(Registry& registry) {
  if (!HasOccurrenceState(registry)) {
    return;
  }
  auto* context = registry.ctx().find<RenderingContext>();
  if (context == nullptr) {
    context = &registry.ctx().emplace<RenderingContext>(registry);
  }
  // Preparation diagnostics are dropped here: a read reports values, not warnings. A later verbose
  // render of the document that finds the render tree already prepared does not repeat them.
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  context->instantiateRenderTree(/*verbose=*/false, disabledSink);
}

bool ExternalUseStyleRetention::IsOccurrenceStyled(const Registry& registry, Entity entity) {
  const auto* state = registry.ctx().find<ExternalUseRetainedState>();
  return state != nullptr &&
         std::any_of(state->subtrees.begin(), state->subtrees.end(), [&](const RetainedSubtree& s) {
           return IsAncestorOrSelf(registry, s.root, entity);
         });
}

bool ExternalUseStyleRetention::HasOccurrenceState(const Registry& registry) {
  return registry.ctx().find<ExternalUseRetainedState>() != nullptr;
}

}  // namespace donner::svg::components
