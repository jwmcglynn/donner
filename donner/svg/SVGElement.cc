#include "donner/svg/SVGElement.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/StringUtils.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLEscape.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/css/selectors/SelectorMatchOptions.h"
#include "donner/svg/ElementClone.h"
#include "donner/svg/ElementFactory.h"
#include "donner/svg/ElementText.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGQuerySelector.h"
#include "donner/svg/UseReference.h"
#include "donner/svg/components/ClassComponent.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/CurrentView.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/DocumentMedia.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/NodeLifetimeCollector.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/TreeMutation.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/LineComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/style/SelectorDependencySummary.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/core/CssTransform.h"
#include "donner/svg/parser/CssAttributeValue.h"
#include "donner/svg/parser/TransformParser.h"
#include "donner/svg/properties/PresentationAttributeParsing.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/AnimationPresentation.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"

namespace donner::svg {

namespace {

/// Mark an entity with dirty flags for incremental invalidation.
void markDirty(EntityHandle handle, uint16_t flags) {
  handle.get_or_emplace<components::DirtyFlagsComponent>().mark(flags);
}

/**
 * Mark a style-cascade change on \p handle, plus any \p extraFlags.
 *
 * Text layout is memoized per text root in \ref components::ComputedTextGeometryComponent and both
 * renderers draw straight out of it, so a style change inside a text subtree has to drop it. The
 * font properties (`font-family`, `font-size`, `font-weight`, `letter-spacing`, ...) are exactly
 * the ones an editor writes, and without this every one of them is a silent no-op.
 */
void markStyleCascadeDirty(EntityHandle handle, uint16_t extraFlags = 0) {
  markDirty(handle, components::DirtyFlagsComponent::StyleCascade | extraFlags);
  (void)components::InvalidateTextLayout(handle);
}

/// Attributes outside the presentation whitelist do not need a style registry.
ParseResult<bool> TrySetCommonPresentationAttribute(const ElementAnchor& handle,
                                                    DocumentWriteAccess& access,
                                                    std::string_view name, std::string_view value) {
  if (!PropertyRegistry::isPresentationAttributeName(name)) {
    return false;
  }
  return handle.get_or_emplace<components::StyleComponent>(access).trySetPresentationAttribute(
      handle, name, value);
}

/// SMIL timing attributes share the `fill` name with the paint property; route them to XML
/// storage instead of presentation-attribute parsing on animation elements.
bool IsTimingFill(std::string_view name, const SVGElement& element) {
  if (name != "fill") {
    return false;
  }
  const auto type = element.type();
  return type == ElementType::Animate || type == ElementType::Set ||
         type == ElementType::AnimateMotion || type == ElementType::AnimateTransform;
}

/// Resource colors support explicit inheritance despite their non-inherited defaults.
bool ShouldInvalidateDescendantStyles(std::string_view name) {
  return PropertyRegistry::isPresentationAttributeInherited(name) || name == "flood-color" ||
         name == "stop-color";
}

void markNeedsFullStyleRecompute(EntityHandle handle);

Lengthd components::LineComponent::* LineCoordinateField(std::string_view name) {
  if (name == "x1") {
    return &components::LineComponent::x1;
  }
  if (name == "y1") {
    return &components::LineComponent::y1;
  }
  if (name == "x2") {
    return &components::LineComponent::x2;
  }
  if (name == "y2") {
    return &components::LineComponent::y2;
  }
  return nullptr;
}

bool IsUseHrefAttribute(EntityHandle handle, const xml::XMLQualifiedNameRef& name) {
  const auto* type = handle.try_get<components::ElementTypeComponent>();
  return type && type->type() == ElementType::Use &&
         (name == xml::XMLQualifiedNameRef("href") ||
          name == xml::XMLQualifiedNameRef("xlink", "href"));
}

/// The `<use>` attributes that place its instance and size the viewport it establishes.
bool IsUseGeometryAttribute(std::string_view name) {
  return name == "x" || name == "y" || name == "width" || name == "height";
}

bool SetCoreXMLAttribute(SVGElement& element, const xml::XMLQualifiedNameRef& name,
                         std::string_view value) {
  if (IsUseHrefAttribute(element.entityHandle(), name)) {
    // The stored attribute feeds `[href]` selectors; retargeting itself needs no restyle.
    if (components::StyleSystem().anyStylesheetUsesAttributeInSelector(
            *element.entityHandle().registry(), name.name)) {
      markNeedsFullStyleRecompute(element.entityHandle());
    }
    element.entityHandle().get_or_emplace<donner::components::AttributesComponent>().setAttribute(
        *element.entityHandle().registry(), name, RcString(value));
    RetargetUseFromAttributes(element.entityHandle());
    return true;
  }
  return false;
}

struct LineAttributeMutationResult {
  bool handled = false;
  std::optional<ParseDiagnostic> diagnostic;
};

LineAttributeMutationResult SetLineCoordinateAttribute(EntityHandle handle,
                                                       const xml::XMLQualifiedNameRef& name,
                                                       std::string_view value) {
  const auto* type = handle.try_get<components::ElementTypeComponent>();
  const auto field = name.namespacePrefix.empty() ? LineCoordinateField(name.name) : nullptr;
  if (!type || type->type() != ElementType::Line || !field) {
    return {};
  }

  auto parsed = parser::ParseLengthAttributeValue(value);
  handle.get_or_emplace<donner::components::AttributesComponent>().setAttribute(
      *handle.registry(), name, RcString(value));
  markNeedsFullStyleRecompute(handle);
  handle.remove<components::ComputedPathComponent>();
  markDirty(handle, components::DirtyFlagsComponent::Shape |
                        components::DirtyFlagsComponent::RenderInstance);
  auto& line = handle.get_or_emplace<components::LineComponent>();
  line.*field = Lengthd();
  if (parsed.hasError()) {
    return {true, std::move(parsed.error())};
  }
  line.*field = parsed.result();
  return {true, std::nullopt};
}

bool RemoveLineCoordinateAttribute(EntityHandle handle, const xml::XMLQualifiedNameRef& name) {
  const auto* type = handle.try_get<components::ElementTypeComponent>();
  const auto field = name.namespacePrefix.empty() ? LineCoordinateField(name.name) : nullptr;
  if (!type || type->type() != ElementType::Line || !field) {
    return false;
  }
  handle.get_or_emplace<components::LineComponent>().*field = Lengthd();
  handle.remove<components::ComputedPathComponent>();
  markDirty(handle, components::DirtyFlagsComponent::Shape |
                        components::DirtyFlagsComponent::RenderInstance);
  markNeedsFullStyleRecompute(handle);
  return true;
}

/// Restores an feConvolveMatrix `order` to its default when the attribute is removed, including
/// clearing an over-limit rejection.
bool RemoveConvolveOrderAttribute(EntityHandle handle, const xml::XMLQualifiedNameRef& name) {
  const auto* type = handle.try_get<components::ElementTypeComponent>();
  if (!type || type->type() != ElementType::FeConvolveMatrix ||
      name != xml::XMLQualifiedNameRef("order")) {
    return false;
  }
  auto& convolve = handle.get_or_emplace<components::FEConvolveMatrixComponent>();
  const components::FEConvolveMatrixComponent defaults;
  convolve.orderX = defaults.orderX;
  convolve.orderY = defaults.orderY;
  convolve.orderExceedsLimit = defaults.orderExceedsLimit;
  markNeedsFullStyleRecompute(handle);
  return true;
}

void invalidateComputedStyle(EntityHandle handle) {
  components::StyleSystem().invalidateComputed(handle);
  handle.remove<components::ComputedStopComponent>();
}

components::RenderTreeState& getRenderTreeState(EntityHandle handle) {
  auto& registry = *handle.registry();
  if (!registry.ctx().contains<components::RenderTreeState>()) {
    registry.ctx().emplace<components::RenderTreeState>();
  }
  return registry.ctx().get<components::RenderTreeState>();
}

void markNeedsFullStyleRecompute(EntityHandle handle) {
  components::RenderTreeState& state = getRenderTreeState(handle);
  state.requestFullStyleRecompute();
}

void markConditionalProcessingChanged(EntityHandle handle) {
  markNeedsFullStyleRecompute(handle);
  markStyleCascadeDirty(handle);
}

template <typename Func>
void ForEachStyleDescendant(EntityHandle handle, Func&& apply) {
  const auto& tree = handle.get<donner::components::TreeComponent>();
  Registry& registry = *handle.registry();
  auto filtered = [&apply](EntityHandle descendant) {
    if (descendant.any_of<components::ElementTypeComponent, components::ShadowEntityComponent>()) {
      apply(descendant);
    }
  };
  for (Entity child = tree.firstChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
    donner::components::ForAllChildrenRecursive(EntityHandle(registry, child), filtered);
  }
}

/// Propagate style-related dirty flags to all descendants of the given entity.
void propagateStyleDirtyToDescendants(EntityHandle handle) {
  ForEachStyleDescendant(handle, [](EntityHandle descendant) {
    markDirty(descendant, components::DirtyFlagsComponent::Style |
                              components::DirtyFlagsComponent::Paint |
                              components::DirtyFlagsComponent::RenderInstance);
    // The font properties inherit, so an ancestor edit restyles the text roots beneath it.
    if (descendant.all_of<components::TextRootComponent>()) {
      (void)components::InvalidateTextLayout(descendant);
    }
  });
}

// A narrow pass must collect every affected element before removing any old style records.
bool TryNarrowStyleEdit(EntityHandle handle, std::string_view attribute,
                        std::span<const std::string_view> changedClasses = {}) {
  using components::SelectorDependency;
  using components::StyleSystem;
  using Tree = donner::components::TreeComponent;
  Registry& registry = *handle.registry();
  auto* state = registry.ctx().find<components::RenderTreeState>();
  if (!state || !state->hasBeenBuilt || state->needsFullRebuild || state->needsFullStyleRecompute) {
    return false;
  }

  const auto relations = StyleSystem::styleEditDependencies(registry, attribute, changedClasses);
  if (relations & SelectorDependency::Ancestors) {
    return false;
  }

  for (Entity parent = handle.get<Tree>().parent(); parent != entt::null;
       parent = registry.get<Tree>(parent).parent()) {
    if (StyleSystem::isStyleEditSubtreeBoundary(registry, parent)) {
      return false;
    }
  }

  std::vector<Entity> affected;
  const auto addSubtree = [&](Entity root) {
    bool local = true;
    donner::components::ForAllChildrenRecursivePruned(
        EntityHandle(registry, root), [&](EntityHandle node) {
          if (StyleSystem::isStyleEditSubtreeBoundary(registry, node.entity())) {
            local = false;
          }
          if (local &&
              node.any_of<components::ElementTypeComponent, components::ShadowEntityComponent>()) {
            affected.push_back(node.entity());
          }
          return local;
        });
    return local;
  };

  Entity first = handle.entity();
  if (relations & SelectorDependency::PrecedingSiblings) {
    for (Entity previous = registry.get<Tree>(first).previousSibling(); previous != entt::null;
         previous = registry.get<Tree>(first).previousSibling()) {
      first = previous;
    }
  }
  const Entity end = relations & SelectorDependency::FollowingSiblings
                         ? entt::null
                         : handle.get<Tree>().nextSibling();
  for (Entity root = first; root != end; root = registry.get<Tree>(root).nextSibling()) {
    if (!addSubtree(root)) {
      return false;
    }
  }

  const std::size_t directCount = affected.size();
  if (!components::ShadowTreeSystem::appendStyleOccurrences(registry, affected) ||
      (affected.size() != directCount && (relations & (SelectorDependency::PrecedingSiblings |
                                                       SelectorDependency::FollowingSiblings)))) {
    return false;
  }
  StyleSystem::markEditedStyleTargets(registry, affected, components::ApplyLiveStyleUpdate);
  return true;
}

using TryStyleEdit = bool (*)(EntityHandle, std::string_view, std::string_view);

void MarkFullClassOrStyleEdit(EntityHandle handle) {
  markNeedsFullStyleRecompute(handle);
  invalidateComputedStyle(handle);
  ForEachStyleDescendant(handle, invalidateComputedStyle);
  markStyleCascadeDirty(handle);
  propagateStyleDirtyToDescendants(handle);
}

// Most class lists have only a few names. Bound the pairwise token comparisons; an oversized
// list uses the existing whole-document restyle.
bool RouteStyleEdit(EntityHandle handle, std::string_view attribute, std::string_view next) {
  if (attribute != "class") {
    return TryNarrowStyleEdit(handle, attribute);
  }
  const auto* component = handle.try_get<components::ClassComponent>();
  const std::string_view previous =
      component ? std::string_view(component->className) : std::string_view();
  constexpr std::size_t kMaximumClassBytes = 4096;
  constexpr std::size_t kMaximumClassTokens = 32;
  if (previous.size() > kMaximumClassBytes || next.size() > kMaximumClassBytes) {
    return false;
  }
  const auto oldClasses = StringUtils::SplitAsciiWhitespace(previous);
  const auto newClasses = StringUtils::SplitAsciiWhitespace(next);
  if (oldClasses.size() + newClasses.size() > kMaximumClassTokens) {
    return false;
  }
  std::array<std::string_view, kMaximumClassTokens> changed;
  std::size_t count = 0;
  const auto addRemoved = [&](const auto& from, const auto& to) {
    for (std::string_view token : from) {
      if (std::ranges::find(to, token) == to.end()) {
        changed[count++] = token;
      }
    }
  };
  addRemoved(oldClasses, newClasses);
  addRemoved(newClasses, oldClasses);
  return TryNarrowStyleEdit(handle, "class", std::span(changed.data(), count));
}

/// Dirty flags for an element whose compositing properties changed, see \ref markCompositingDirty.
constexpr uint16_t kCompositingDirtyFlags = components::DirtyFlagsComponent::Style |
                                            components::DirtyFlagsComponent::Compositing |
                                            components::DirtyFlagsComponent::RenderInstance;

/**
 * Mark a change to `opacity`, which only decides how the element's subtree is composited: the
 * element and its descendants are restyled (a descendant may say `opacity: inherit`) and the
 * render instances rebuilt, but no geometry, paint, filter or shadow-tree input changed.
 */
void markCompositingDirty(EntityHandle handle) {
  invalidateComputedStyle(handle);
  markDirty(handle, kCompositingDirtyFlags);
  // Text layout memoizes span styles; dropping it sends the frame through the full rebuild.
  (void)components::InvalidateTextLayout(handle);

  ForEachStyleDescendant(handle, [](EntityHandle desc) {
    components::StyleSystem().invalidateComputed(desc);
    markDirty(desc, kCompositingDirtyFlags);
    // Text below the written element memoizes each span's opacity, which `opacity: inherit`
    // ties to this element, so its layout is dropped too (taking the full rebuild).
    if (desc.all_of<components::TextRootComponent>()) {
      (void)components::InvalidateTextLayout(desc);
    }
  });
}

/// Propagate world-transform-related dirty flags to all descendants of the given entity.
void propagateWorldTransformDirtyToDescendants(EntityHandle handle) {
  ForEachStyleDescendant(handle, [](EntityHandle desc) {
    markDirty(desc, components::DirtyFlagsComponent::WorldTransform |
                        components::DirtyFlagsComponent::RenderInstance);
  });
}

/**
 * Parse parameters for an element-specific presentation attribute. `<use>` `x` and `y`
 * participate at presentation-attribute specificity `(0, 0, 0)` so CSS `x` and `y` rules override
 * them, whereas `<use>` `width` and `height` attributes are applied at override precedence so CSS
 * `width` and `height` rules cannot override them.
 */
parser::PropertyParseFnParams ElementAttributeParams(ElementType elementType, std::string_view name,
                                                     std::string_view value) {
  parser::PropertyParseFnParams params = parser::PropertyParseFnParams::CreateForAttribute(value);
  if (elementType == ElementType::Use && (name == "width" || name == "height")) {
    params.specificity = css::Specificity::Override();
  }
  return params;
}

/// \ref ElementAttributeParams for the attribute's initial value. The empty text is the initial
/// value of the list attributes, which have no property state.
parser::PropertyParseFnParams InitialElementAttributeParams(ElementType elementType,
                                                            std::string_view name) {
  parser::PropertyParseFnParams params = ElementAttributeParams(elementType, name, "");
  params.explicitState = PropertyState::ExplicitInitial;
  return params;
}

void MarkSelectorSensitivePresentationEdit(EntityHandle handle, std::string_view name,
                                           TryStyleEdit route) {
  if (components::StyleSystem().anyStylesheetUsesAttributeInSelector(*handle.registry(), name) &&
      (!route || !route(handle, name, {}))) {
    markNeedsFullStyleRecompute(handle);
  }
}

/**
 * Mark the invalidation a successful presentation-attribute write needs.
 *
 * @param handle The written element.
 * @param elementType The element's type.
 * @param name The attribute name as written.
 * @param actualName The presentation attribute it maps to (`gradientTransform` maps to
 *   `transform`).
 */
bool RoutePresentationStyleEdit(EntityHandle handle, std::string_view name, bool eligible,
                                TryStyleEdit route) {
  if (!eligible || !route || !route(handle, name, {})) {
    return false;
  }
  auto& dirty = handle.get<components::DirtyFlagsComponent>();
  if (!dirty.test(components::DirtyFlagsComponent::NarrowedStyle)) {
    dirty.mark(components::DirtyFlagsComponent::Shape);
  }
  return true;
}

bool TryMarkFastPathPresentationAttributeDirty(EntityHandle handle, ElementType elementType,
                                               std::string_view name, std::string_view actualName,
                                               bool commonProperty, TryStyleEdit route,
                                               bool markSettledTransformPaint) {
  if (actualName == "transform") {
    // The value is stored as an attribute, and attributes are a live selector input:
    // `[transform]`, `[transform="..."]` and combinators keyed on them can change matches.
    // Preserve the ordinary transform-only path when no stylesheet uses the attribute.
    MarkSelectorSensitivePresentationEdit(handle, name, route);
    components::LayoutSystem().invalidate(handle);
    if (markSettledTransformPaint) {
      markDirty(handle, components::DirtyFlagsComponent::RenderInstance);
      propagateWorldTransformDirtyToDescendants(handle);
    }
    return true;
  }
  if (actualName == "opacity" && elementType != ElementType::Stop) {
    // Preserve the compositing-only path when no stylesheet selects on the attribute.
    MarkSelectorSensitivePresentationEdit(handle, name, route);
    markCompositingDirty(handle);
    return true;
  }
  if (!commonProperty && elementType == ElementType::Use && IsUseGeometryAttribute(actualName)) {
    MarkSelectorSensitivePresentationEdit(handle, name, nullptr);
    InvalidateUseGeometry(handle);
    return true;
  }
  return false;
}

void MarkPresentationAttributeDirty(EntityHandle handle, ElementType elementType,
                                    std::string_view name, std::string_view actualName,
                                    bool commonProperty, TryStyleEdit route,
                                    bool markSettledTransformPaint = true) {
  if (IsFilterElementFamily(elementType)) {
    handle.registry()->clear<components::ComputedFilterComponent>();
  }
  if (TryMarkFastPathPresentationAttributeDirty(handle, elementType, name, actualName,
                                                commonProperty, route, markSettledTransformPaint)) {
    return;
  }
  // For CSS properties (fill, stroke, etc.) and element-specific attributes (cx, cy, r, d,
  // etc.), mark style cascade + shape dirty.
  const bool useGeometry = elementType == ElementType::Use && IsUseGeometryAttribute(actualName);
  // A rectangle's element-specific properties feed the same retained path preparation as
  // stylesheet geometry. Route their selector dependencies and shadow occurrences together.
  const bool localProperty = commonProperty || elementType == ElementType::Rect;
  if (RoutePresentationStyleEdit(handle, name, localProperty && !useGeometry, route)) {
    return;
  }
  markNeedsFullStyleRecompute(handle);
  invalidateComputedStyle(handle);
  markStyleCascadeDirty(handle, components::DirtyFlagsComponent::Shape);
  if (ShouldInvalidateDescendantStyles(actualName)) {
    ForEachStyleDescendant(handle, invalidateComputedStyle);
    propagateStyleDirtyToDescendants(handle);
  }
  if (useGeometry) {
    InvalidateUseGeometry(handle);
  }
}

/**
 * Remove the declarations the presentation attribute \p name contributed to the element's style,
 * so the properties it writes cascade as if it were never authored, with the invalidation a write
 * of that attribute needs. When it declared nothing, nothing is created, and only a stylesheet that
 * selects on the attribute is re-matched.
 *
 * @return False when \p name is not stored in the element's style, such as `transform` or an
 *   element-specific attribute like `cx`, whose state the caller resets instead.
 */
bool RemovePresentationDeclaration(const ElementAnchor& handle, DocumentWriteAccess& access,
                                   ElementType elementType, std::string_view name,
                                   TryStyleEdit route) {
  using Clear = PropertyRegistry::PresentationAttributeClear;
  if (name == "transform" || !PropertyRegistry::isPresentationAttributeName(name)) {
    // The typed reset must see a pending variable before clearing it, so it invalidates style.
    return false;
  }
  auto* style = handle.try_get<components::StyleComponent>(access);
  const Clear result = style ? style->clearPresentationAttribute(name)
                             : PropertyRegistry().clearPresentationAttribute(name);
  if (result == Clear::Cleared) {
    MarkPresentationAttributeDirty(handle, elementType, name, name, true, route);
  } else if (result == Clear::NotSet) {
    // The attribute may still be present, overridden by `style` or holding a value that did not
    // parse, so a stylesheet selecting on it must re-match.
    MarkSelectorSensitivePresentationEdit(handle, name, route);
  }
  return result != Clear::NotStored;
}

/// The shadow-root check is defense in depth: real shadow entities have no element type.
std::optional<EntityHandle> AuthoredElementHandle(Registry& registry, Entity entity) {
  if (entity == entt::null) {
    return std::nullopt;
  }

  EntityHandle handle(registry, entity);
  if (handle.all_of<components::ElementTypeComponent>() &&
      !handle.all_of<components::ShadowTreeRootComponent>()) {
    return handle;
  }
  return std::nullopt;
}

std::optional<EntityHandle> FirstElementChild(EntityHandle handle,
                                              css::SelectorTraversalBudget* budget) {
  const auto& tree = handle.get<donner::components::TreeComponent>();
  Registry& registry = *handle.registry();
  for (Entity child = tree.firstChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
    if (std::optional<EntityHandle> element = AuthoredElementHandle(registry, child)) {
      return element;
    }
    if (budget != nullptr && !budget->consume()) {
      return std::nullopt;
    }
  }

  return std::nullopt;
}

std::optional<EntityHandle> LastElementChild(EntityHandle handle,
                                             css::SelectorTraversalBudget* budget) {
  const auto& tree = handle.get<donner::components::TreeComponent>();
  Registry& registry = *handle.registry();
  for (Entity child = tree.lastChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).previousSibling()) {
    if (std::optional<EntityHandle> element = AuthoredElementHandle(registry, child)) {
      return element;
    }
    if (budget != nullptr && !budget->consume()) {
      return std::nullopt;
    }
  }

  return std::nullopt;
}

std::optional<EntityHandle> PreviousElementSibling(EntityHandle handle,
                                                   css::SelectorTraversalBudget* budget) {
  const auto& tree = handle.get<donner::components::TreeComponent>();
  Registry& registry = *handle.registry();
  for (Entity sibling = tree.previousSibling(); sibling != entt::null;
       sibling = registry.get<donner::components::TreeComponent>(sibling).previousSibling()) {
    if (std::optional<EntityHandle> element = AuthoredElementHandle(registry, sibling)) {
      return element;
    }
    if (budget != nullptr && !budget->consume()) {
      return std::nullopt;
    }
  }

  return std::nullopt;
}

std::optional<EntityHandle> NextElementSibling(EntityHandle handle,
                                               css::SelectorTraversalBudget* budget) {
  const auto& tree = handle.get<donner::components::TreeComponent>();
  Registry& registry = *handle.registry();
  for (Entity sibling = tree.nextSibling(); sibling != entt::null;
       sibling = registry.get<donner::components::TreeComponent>(sibling).nextSibling()) {
    if (std::optional<EntityHandle> element = AuthoredElementHandle(registry, sibling)) {
      return element;
    }
    if (budget != nullptr && !budget->consume()) {
      return std::nullopt;
    }
  }

  return std::nullopt;
}

}  // namespace

ElementAnchor::ElementAnchor(EntityHandle handle) : entity_(handle ? handle.entity() : entt::null) {
  if (handle && handle.valid()) {
    auto* context = handle.registry()->ctx().find<components::SVGDocumentContext>();
    documentHandle_ = context != nullptr ? context->getSharedDocumentState() : nullptr;
    auto* lifetime = handle.try_get<components::NodeLifetimeComponent>();
    if (lifetime == nullptr) {
      UTILS_RELEASE_ASSERT_MSG(
          !documentHandle_ || documentHandle_->threadingMode() != ThreadingMode::ConcurrentDom ||
              documentHandle_->currentThreadHasWriteAccess(),
          "SVGElement anchor construction requires NodeLifetimeComponent in ConcurrentDom");
      lifetime = &handle.get_or_emplace<components::NodeLifetimeComponent>();
    }
    generation_ = lifetime->generation;
    externalRefs_ = lifetime->externalRefs;
  }
}

ElementAnchor::ElementAnchor(const ElementAnchor& other)
    : documentHandle_(other.documentHandle_),
      externalRefs_(other.externalRefs_),
      entity_(other.entity_),
      generation_(other.generation_) {}

ElementAnchor::ElementAnchor(ElementAnchor&& other) noexcept
    : documentHandle_(std::move(other.documentHandle_)),
      externalRefs_(std::move(other.externalRefs_)),
      entity_(other.entity_),
      generation_(other.generation_) {
  other.entity_ = entt::null;
  other.generation_ = 0;
}

ElementAnchor::~ElementAnchor() noexcept {
  release();
}

ElementAnchor& ElementAnchor::operator=(const ElementAnchor& other) {
  if (this == &other) {
    return *this;
  }

  release();
  documentHandle_ = other.documentHandle_;
  externalRefs_ = other.externalRefs_;
  entity_ = other.entity_;
  generation_ = other.generation_;
  return *this;
}

ElementAnchor& ElementAnchor::operator=(ElementAnchor&& other) noexcept {
  if (this == &other) {
    return *this;
  }

  release();
  documentHandle_ = std::move(other.documentHandle_);
  externalRefs_ = std::move(other.externalRefs_);
  entity_ = other.entity_;
  generation_ = other.generation_;
  other.entity_ = entt::null;
  other.generation_ = 0;
  return *this;
}

DocumentMutationBatch ElementAnchor::mutationBatch(bool commitOnScopeExit) const {
  UTILS_RELEASE_ASSERT_MSG(documentHandle_, "SVGElement has no document state");
  DocumentMutationBatch mutation(*documentHandle_, commitOnScopeExit);
  if (const auto handle = resolve()) {
    components::RestoreAnimationPresentationForMutation(*handle.registry(), handle.entity());
  }
  return mutation;
}

EntityHandle ElementAnchor::resolve() const {
  assertScopedEntityHandleAccessAllowed();
  return unsafeResolve();
}

EntityHandle ElementAnchor::unsafeResolve() const {
  if (!documentHandle_ || entity_ == entt::null || !documentHandle_->registry().valid(entity_)) {
    return EntityHandle();
  }

  EntityHandle handle(documentHandle_->registry(), entity_);
  if (const auto* lifetime = handle.try_get<components::NodeLifetimeComponent>()) {
    UTILS_RELEASE_ASSERT_MSG(lifetime->generation == generation_,
                             "SVGElement anchor generation mismatch");
  }
  return handle;
}

void ElementAnchor::assertScopedEntityHandleAccessAllowed() const {
  if (!documentHandle_ || documentHandle_->threadingMode() != ThreadingMode::ConcurrentDom) {
    return;
  }

  UTILS_RELEASE_ASSERT_MSG(
      documentHandle_->currentThreadHasAccess(),
      "SVGElement raw ECS access requires withReadAccess() or withWriteAccess() in ConcurrentDom; "
      "use unsafeEntityHandle() for intentionally unguarded ECS access");
}

void ElementAnchor::release() noexcept {
  if (!externalRefs_) {
    return;
  }

  const bool lastPublicHandle = externalRefs_.use_count() == 2;
  const bool potentiallyDetached = externalRefs_->isDetached.load(std::memory_order_acquire);
  externalRefs_.reset();
  if (!lastPublicHandle || !potentiallyDetached || !documentHandle_ || entity_ == entt::null) {
    return;
  }

  const auto collectIfUnreferenced = [this](Registry& registry) {
    if (!registry.valid(entity_)) {
      return;
    }

    EntityHandle handle(registry, entity_);
    if (auto* lifetime = handle.try_get<components::NodeLifetimeComponent>()) {
      if (lifetime->generation == generation_ && !lifetime->isAttached() &&
          lifetime->externalRefCount() == 0) {
        components::NodeLifetimeCollector::Collect(registry);
      }
    }
  };

  if (documentHandle_->currentThreadHasAccess() &&
      !documentHandle_->currentThreadHasWriteAccess()) {
    DocumentReadAccess readAccess = documentHandle_->read();
    auto writeAccess = readAccess.tryUpgrade();
    if (writeAccess) {
      collectIfUnreferenced(writeAccess->registry());
    }
    return;
  }

  DocumentWriteAccess writeAccess = documentHandle_->write();
  collectIfUnreferenced(writeAccess.registry());
}

SVGElement::SVGElement(EntityHandle handle) : handle_(handle) {}

SVGElement::SVGElement(const SVGElement& other) = default;
SVGElement::SVGElement(SVGElement&& other) noexcept = default;
SVGElement::~SVGElement() noexcept = default;
SVGElement& SVGElement::operator=(const SVGElement& other) = default;
SVGElement& SVGElement::operator=(SVGElement&& other) noexcept = default;

namespace {

/// Whether XML source can hold this name, given as written and split into prefix and local name.
bool IsWritableName(const std::string& name, const xml::XMLQualifiedNameRef& splitName) {
  // The tag parser does not check the encoding of the name.
  return xml::EscapeTextContent(name).has_value() &&
         xml::XMLParser::IsCompleteOpeningTag("<" + name + "/>", splitName);
}

/// Whether this is an XML name of ASCII characters without a colon.
bool IsAsciiName(std::string_view name) {
  static constexpr std::string_view kNameChars =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789-.";
  static constexpr std::string_view kNameStartChars = kNameChars.substr(0, 53);
  return !name.empty() && kNameStartChars.find(name.front()) != std::string_view::npos &&
         name.find_first_not_of(kNameChars) == std::string_view::npos;
}

/// Whether XML source can hold an attribute with this name. The prefix can be given separately or
/// as part of the name, as in `xlink:href`.
bool IsValidAttributeName(const xml::XMLQualifiedNameRef& attributeName) {
  const std::string name = attributeName.toString();
  const std::string_view nameView = name;
  const std::size_t colon = nameView.find(':');
  const std::string_view prefix =
      colon == std::string_view::npos ? std::string_view() : nameView.substr(0, colon);
  const std::string_view localName =
      colon == std::string_view::npos ? nameView : nameView.substr(colon + 1);

  // Nearly every name is plain ASCII, which needs no parser.
  if (IsAsciiName(localName) && (colon == std::string_view::npos || IsAsciiName(prefix))) {
    return true;
  }
  return IsWritableName(name, xml::XMLQualifiedNameRef(prefix, localName));
}

/// Check whether an element name is valid in the SVG namespace, following "validate and extract"
/// in https://dom.spec.whatwg.org/#validate-and-extract.
std::optional<DomError> ValidateElementName(const xml::XMLQualifiedNameRef& tagName) {
  if (!IsWritableName(tagName.toString(), tagName)) {
    return DomError{DomErrorType::InvalidCharacterError,
                    RcString("Element name is not a valid XML name")};
  }
  if (tagName.namespacePrefix == "xml" || tagName.namespacePrefix == "xmlns" ||
      tagName == xml::XMLQualifiedNameRef("xmlns")) {
    return DomError{DomErrorType::NamespaceError,
                    RcString("Element name uses a reserved XML namespace")};
  }
  return std::nullopt;
}

bool IsSameOrDescendant(EntityHandle candidate, EntityHandle maybeAncestor) {
  if (candidate.entity() == maybeAncestor.entity()) {
    return true;
  }
  const Registry& registry = *candidate.registry();
  for (Entity cursor = candidate.get<donner::components::TreeComponent>().parent();
       cursor != entt::null;
       cursor = registry.get<donner::components::TreeComponent>(cursor).parent()) {
    if (cursor == maybeAncestor.entity()) {
      return true;
    }
  }
  return false;
}

std::optional<DomError> ValidateChildReference(const SVGElement& parent,
                                               const SVGElement& reference) {
  const EntityHandle parentHandle = parent.unsafeEntityHandle();
  if (!reference.belongsToRegistry(parentHandle.registry()) ||
      reference.unsafeEntityHandle().get<donner::components::TreeComponent>().parent() !=
          parentHandle.entity()) {
    return DomError{DomErrorType::NotFoundError,
                    RcString("Reference node is not a child of this element")};
  }
  return std::nullopt;
}

std::optional<DomError> ValidateCanInsert(const SVGElement& parent, const SVGElement& child,
                                          const std::optional<SVGElement>& reference) {
  const Registry* parentRegistry = parent.unsafeEntityHandle().registry();
  if (!child.belongsToRegistry(parentRegistry)) {
    return DomError{DomErrorType::WrongDocumentError,
                    RcString("Cannot insert an element from another document")};
  }
  if (IsSameOrDescendant(parent.unsafeEntityHandle(), child.unsafeEntityHandle())) {
    return DomError{DomErrorType::HierarchyRequestError,
                    RcString("Cannot insert an element as a descendant of itself")};
  }
  if (reference.has_value()) {
    return ValidateChildReference(parent, *reference);
  }
  return std::nullopt;
}

}  // namespace

Expected<SVGElement, DomError> SVGElement::CreateElement(SVGDocument& document,
                                                         const xml::XMLQualifiedNameRef& tagName) {
  if (std::optional<DomError> error = ValidateElementName(tagName)) {
    return Unexpected(std::move(*error));
  }

  DocumentMutationBatch mutation = CreateElementMutationBatch(document);
  const EntityHandle handle = CreateEmptyEntity(mutation.access());
  // The factory keeps an existing tag name, which can have a prefix.
  handle.emplace<donner::components::TreeComponent>(tagName);

  std::optional<SVGElement> result;
  const bool experimentalElementsEnabled =
      handle.registry()->ctx().get<components::SVGDocumentContext>().experimentalElementsEnabled;
  if (!details::ElementFactory::VisitType(
          std::string_view(tagName.name), experimentalElementsEnabled, [&]<typename ElementT>() {
            result = details::ElementFactory::CreateOn<ElementT>(handle);
          })) {
    result = details::ElementFactory::CreateUnknownOn(handle, tagName);
  }
  return *result;
}

ElementType SVGElement::type() const {
  DocumentReadAccess access = handle_.readAccess();
  return access.registry().get<components::ElementTypeComponent>(handle_.entity()).type();
}

std::optional<ElementType> SVGElement::tryType() const {
  if (!handle_) {
    return std::nullopt;
  }

  DocumentReadAccess access = handle_.readAccess();
  if (!access.registry().all_of<components::ElementTypeComponent>(handle_.entity())) {
    return std::nullopt;
  }

  return access.registry().get<components::ElementTypeComponent>(handle_.entity()).type();
}

xml::XMLQualifiedName SVGElement::tagName() const {
  DocumentReadAccess access = handle_.readAccess();
  return access.registry().get<donner::components::TreeComponent>(handle_.entity()).tagName();
}

std::optional<xml::XMLQualifiedName> SVGElement::tryTagName() const {
  if (!handle_) {
    return std::nullopt;
  }

  DocumentReadAccess access = handle_.readAccess();
  if (!access.registry().all_of<donner::components::TreeComponent>(handle_.entity())) {
    return std::nullopt;
  }

  return access.registry().get<donner::components::TreeComponent>(handle_.entity()).tagName();
}

bool SVGElement::isKnownType() const {
  return type() != ElementType::Unknown;
}

RcString SVGElement::id() const {
  if (!handle_) {
    return "";
  }

  DocumentReadAccess access = handle_.readAccess();
  if (const auto* component =
          access.registry().try_get<components::IdComponent>(handle_.entity())) {
    return component->id();
  } else {
    return "";
  }
}

void SVGElement::setId(std::string_view id) {
  (void)setAttribute("id", id);
}

template <bool kLiveStyle>
void SVGElement::setIdImpl(std::string_view id) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  RcString previousId;
  if (const auto* existing = handle_.try_get<components::IdComponent>()) {
    previousId = existing->id();
  }
  // Explicitly remove and re-create, so that SVGDocumentContext can update its
  // id-to-entity map.
  handle_.remove<components::IdComponent>(access);
  if (!id.empty()) {
    handle_.emplace<components::IdComponent>(access, RcString(id));
  }

  handle_.get_or_emplace<donner::components::AttributesComponent>(access).setAttribute(
      *handle_.registry(), xml::XMLQualifiedName("id"), RcString(id));
  markNeedsFullStyleRecompute(handle_);
  components::UpdateCurrentView(*handle_.registry(), previousId);
  components::UpdateCurrentView(*handle_.registry(), RcString(id));
  if (previousId != id) {
    const RcString& currentViewId =
        handle_.registry()->ctx().get<components::SVGDocumentContext>().currentViewId;
    if (!currentViewId.empty() && (currentViewId == previousId || currentViewId == id)) {
      components::LayoutSystem().invalidateCanvasTransform(*handle_.registry());
    }
    auto& state = getRenderTreeState(handle_);
    if (!previousId.empty()) {
      state.changedIds.insert(std::move(previousId));
    }
    if (!id.empty()) {
      state.changedIds.insert(RcString(id));
    }
    state.changedIdEntities.insert(handle_.entity());
  }
}

RcString SVGElement::className() const {
  if (const auto* component = handle_.try_get<components::ClassComponent>()) {
    return component->className;
  } else {
    return "";
  }
}

void SVGElement::setClassName(std::string_view name) {
  (void)setAttribute("class", name);
}

template <bool kLiveStyle>
void SVGElement::setClassNameImpl(std::string_view name) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  const RcString next(name);
  bool routed = false;
  if constexpr (kLiveStyle) {
    // The live router reads the old class tokens before this writer replaces their storage.
    routed = RouteStyleEdit(handle_, "class", next);
  }
  if (!name.empty()) {
    auto& component = handle_.get_or_emplace<components::ClassComponent>(access);
    component.className = next;
  } else {
    handle_.remove<components::ClassComponent>(access);
  }

  handle_.get_or_emplace<donner::components::AttributesComponent>(access).setAttribute(
      *handle_.registry(), xml::XMLQualifiedName("class"), next);
  if (!routed) {
    MarkFullClassOrStyleEdit(handle_);
  }
}

namespace {

/// WHATWG ASCII whitespace used to separate tokens in the "class" attribute (excludes vertical tab,
/// matching \ref StringUtils::SplitAsciiWhitespace).
constexpr std::string_view kAsciiWhitespace = " \t\n\f\r";

std::size_t MaximumRetainedAttributeBytes(const ElementAnchor& handle) {
  using Budget = components::ParsedPayloadResourceBudget;
  [[maybe_unused]] DocumentReadAccess access = handle.readAccess();
  return handle.registry()->ctx().get<Budget>().maximumRetainedBytes();
}

bool AttributeSizeFits(std::string_view name, std::size_t valueSize,
                       std::size_t maximumRetainedBytes) {
  using Budget = components::ParsedPayloadResourceBudget;
  if (valueSize > std::numeric_limits<std::size_t>::max() - name.size()) {
    return false;
  }
  const std::optional<std::size_t> bytes =
      Budget::estimateAttributeBytes(name.size() + valueSize, /*attributeCount=*/1);
  return bytes && *bytes <= maximumRetainedBytes;
}

/// Whether an attribute with a value of \p valueSize bytes can fit the document's limit for parsed
/// values. The estimate allows for more memory than building a list of the entries takes. It does
/// not depend on what else the document holds, so a value that a setter wrote can be read again.
bool ListAttributeFits(const ElementAnchor& handle, std::string_view name, std::size_t valueSize) {
  return AttributeSizeFits(name, valueSize, MaximumRetainedAttributeBytes(handle));
}

DomError ListTooLargeError() {
  return DomError{DomErrorType::OperationError,
                  "The list exceeds the document's limit for parsed values"};
}

/// Scans \p value token-by-token without allocating a list.
bool ContainsClassToken(std::string_view value, std::string_view name) {
  if (name.empty()) {
    return false;
  }
  for (std::size_t start = value.find_first_not_of(kAsciiWhitespace);
       start != std::string_view::npos;) {
    const std::size_t end = value.find_first_of(kAsciiWhitespace, start);
    const std::string_view token =
        value.substr(start, end == std::string_view::npos ? end : end - start);
    if (token == name) {
      return true;
    }
    start = end == std::string_view::npos ? end : value.find_first_not_of(kAsciiWhitespace, end);
  }
  return false;
}

/// The checks that https://dom.spec.whatwg.org/#dom-domtokenlist-add makes before any change.
Expected<void, DomError> CheckClassName(std::string_view name) {
  if (name.empty()) {
    return Unexpected(DomError{DomErrorType::SyntaxError, "Empty class name"});
  }
  if (name.find_first_of(kAsciiWhitespace) != std::string_view::npos) {
    return Unexpected(
        DomError{DomErrorType::InvalidCharacterError, "Class name contains whitespace"});
  }
  return {};
}

/// Write \p names to the "class" attribute, following the update steps of
/// https://dom.spec.whatwg.org/#concept-dtl-update.
Expected<void, DomError> WriteClassNames(const ElementAnchor& handle, SVGElement& element,
                                         const std::vector<RcString>& names) {
  const std::optional<RcString> previous = element.getAttribute("class");
  if (names.empty() && !previous.has_value()) {
    return {};
  }

  const std::size_t maximumRetainedBytes = MaximumRetainedAttributeBytes(handle);
  std::string value;
  for (const RcString& name : names) {
    const std::size_t separatorSize = value.empty() ? 0 : 1;
    if (separatorSize > std::numeric_limits<std::size_t>::max() - value.size() ||
        name.size() > std::numeric_limits<std::size_t>::max() - value.size() - separatorSize ||
        !AttributeSizeFits("class", value.size() + separatorSize + name.size(),
                           maximumRetainedBytes)) {
      return Unexpected(ListTooLargeError());
    }
    if (separatorSize != 0) {
      value += ' ';
    }
    value += name;
  }
  if (previous == std::string_view(value)) {
    return {};
  }
  return element.setAttribute("class", value);
}

}  // namespace

Expected<std::vector<RcString>, DomError> SVGElement::classList() const {
  const std::optional<RcString> value = getAttribute("class");
  if (!value) {
    return std::vector<RcString>{};
  }
  if (!ListAttributeFits(handle_, "class", value->size())) {
    return Unexpected(ListTooLargeError());
  }
  std::vector<RcString> result;
  std::unordered_set<std::string_view> seen;
  for (const std::string_view name : StringUtils::SplitAsciiWhitespace(*value)) {
    if (seen.insert(name).second) {
      result.emplace_back(name);
    }
  }
  return result;
}

bool SVGElement::hasClass(std::string_view name) const {
  const std::optional<RcString> value = getAttribute("class");
  return value.has_value() && ContainsClassToken(*value, name);
}

Expected<void, DomError> SVGElement::addClass(std::string_view name) {
  if (Expected<void, DomError> check = CheckClassName(name); !check) {
    return check;
  }

  DocumentMutationBatch mutation = handle_.mutationBatch(false);
  Expected<std::vector<RcString>, DomError> names = classList();
  if (!names) {
    return Unexpected(names.error());
  }
  if (std::ranges::find(*names, name) == names->end()) {
    names->emplace_back(name);
  }
  return WriteClassNames(handle_, *this, *names);
}

Expected<void, DomError> SVGElement::removeClass(std::string_view name) {
  if (Expected<void, DomError> check = CheckClassName(name); !check) {
    return check;
  }

  DocumentMutationBatch mutation = handle_.mutationBatch(false);
  Expected<std::vector<RcString>, DomError> names = classList();
  if (!names) {
    return Unexpected(names.error());
  }
  std::erase(*names, name);
  return WriteClassNames(handle_, *this, *names);
}

Expected<bool, DomError> SVGElement::toggleClass(std::string_view name, std::optional<bool> force) {
  if (Expected<void, DomError> check = CheckClassName(name); !check) {
    return Unexpected(check.error());
  }

  DocumentMutationBatch mutation = handle_.mutationBatch(false);
  const bool present = hasClass(name);
  if (force.value_or(!present) == present) {
    return present;
  }
  if (Expected<void, DomError> change = present ? removeClass(name) : addClass(name); !change) {
    return Unexpected(change.error());
  }
  return !present;
}

void SVGElement::setStyle(std::string_view style) {
  (void)setAttribute("style", style);
}

template <bool kLiveStyle>
void SVGElement::setStyleImpl(std::string_view style) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::StyleComponent>(access).setStyle(style);

  handle_.get_or_emplace<donner::components::AttributesComponent>(access).setAttribute(
      *handle_.registry(), xml::XMLQualifiedName("style"), RcString(style));
  bool routed = false;
  if constexpr (kLiveStyle) {
    routed = RouteStyleEdit(handle_, "style", {});
  }
  if (!routed) {
    MarkFullClassOrStyleEdit(handle_);
  }
}

void SVGElement::updateStyle(std::string_view style) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  if (!components::StyleSystem().updateStyle(handle_, style, false)) {
    return;
  }
  if (const std::shared_ptr<Registry> registry = mutation.access().documentState().sharedRegistry();
      registry->ctx().contains<xml::components::XMLDocumentContext>()) {
    xml::XMLDocument xmlDocument = xml::XMLDocument::CreateFromRegistry(registry);
    if (xmlDocument.hasSourceStore()) {
      if (const std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(handle_.resolve())) {
        if (const std::optional<RcString> merged = getAttribute("style")) {
          (void)xmlDocument.setAttribute(*xmlNode, xml::XMLQualifiedNameRef("style"), *merged);
        }
      }
    }
  }
  if (!RouteStyleEdit(handle_, "style", {})) {
    MarkFullClassOrStyleEdit(handle_);
  }
}

ParseResult<bool> SVGElement::trySetPresentationAttribute(std::string_view name,
                                                          std::string_view value) {
  return trySetPresentationAttributeImpl<true>(
      name, value,
      [](const ElementAnchor& handle, DocumentWriteAccess& access, std::string_view attrName,
         std::string_view attrValue) {
        const std::shared_ptr<Registry> registry = access.documentState().sharedRegistry();
        if (registry->ctx().contains<xml::components::XMLDocumentContext>()) {
          xml::XMLDocument xmlDocument = xml::XMLDocument::CreateFromRegistry(registry);
          if (xmlDocument.hasSourceStore()) {
            if (std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(handle.resolve())) {
              const xml::ApplySourceEditResult sourceEdit =
                  xmlDocument.setAttribute(*xmlNode, xml::XMLQualifiedNameRef(attrName), attrValue);
              if (sourceEdit.applied) {
                return;
              }
            }
          }
        }
        handle.get_or_emplace<donner::components::AttributesComponent>(access).setAttribute(
            *handle.registry(), xml::XMLQualifiedName(RcString(attrName)), RcString(attrValue));
      });
}

namespace {

bool HasPendingPresentationVariable(const ElementAnchor& handle, std::string_view name) {
  const auto* style = handle.try_get<components::StyleComponent>();
  return style && style->properties().hasPendingPresentationVariable(name);
}

void MarkPresentationVariableReplacement(const ElementAnchor& handle, DocumentWriteAccess& access,
                                         ElementType elementType, std::string_view name,
                                         bool commonProperty, bool previouslyPendingVariable) {
  if (!commonProperty) {
    if (auto* style = handle.try_get<components::StyleComponent>(access)) {
      style->discardPendingPresentationVariable(name);
    }
  }
  const bool usesFastPath =
      name == "transform" || (elementType == ElementType::Use && IsUseGeometryAttribute(name));
  if (usesFastPath && (previouslyPendingVariable || HasPendingPresentationVariable(handle, name))) {
    // The ordinary transform or `<use>` geometry path does not redo the cascade.
    MarkFullClassOrStyleEdit(handle);
  }
}

/// Clear the typed size that \p name set on a `<use>` or `<symbol>` before its value contained
/// `var()`. Typed sizes have override precedence there, so an old one would hide the variable.
void ClearSizeReplacedByVariable(EntityHandle handle, ElementType elementType,
                                 std::string_view name) {
  if ((elementType != ElementType::Use && elementType != ElementType::Symbol) ||
      !handle.all_of<components::SizedElementComponent>()) {
    return;
  }
  const auto* style = handle.try_get<components::StyleComponent>();
  if (style && style->properties().hasPendingPresentationVariable(name)) {
    parser::PropertyParseFnParams params;
    params.explicitState = PropertyState::ExplicitInitial;
    params.specificity = css::Specificity::Override();
    std::ignore = components::ParseSizedElementPresentationAttribute(handle, name, params);
  }
}

using PresentationAttributeStoreFn = void (*)(const ElementAnchor&, DocumentWriteAccess&,
                                              std::string_view, std::string_view);

std::string_view ResolvedPresentationAttributeName(ElementType elementType, std::string_view name) {
  if (((elementType == ElementType::LinearGradient || elementType == ElementType::RadialGradient) &&
       name == "gradientTransform") ||
      (elementType == ElementType::Pattern && name == "patternTransform")) {
    return "transform";
  }
  return name;
}

void StorePresentationAttribute(const ElementAnchor& handle, DocumentWriteAccess& access,
                                std::string_view name, std::string_view value,
                                PresentationAttributeStoreFn syncSource) {
  if (syncSource != nullptr) {
    syncSource(handle, access, name, value);
    return;
  }
  handle.get_or_emplace<donner::components::AttributesComponent>(access).setAttribute(
      *handle.registry(), xml::XMLQualifiedName(RcString(name)), RcString(value));
}

}  // namespace

template <bool kLiveStyle>
ParseResult<bool> SVGElement::trySetPresentationAttributeImpl(std::string_view name,
                                                              std::string_view value,
                                                              PresentationAttributeStore syncSource,
                                                              PresentationValue applied,
                                                              bool markSettledTransformPaint) {
  if (IsTimingFill(name, *this)) {
    return false;
  }
  // A rejected probe must leave the currently presented animation untouched.
  DocumentWriteAccess probeAccess = handle_.writeAccess();
  DocumentMutationBatch mutation(probeAccess.documentState(), true);
  DocumentWriteAccess& access = mutation.access();

  // The element's type is read several times below, and each read is an ECS component lookup.
  // Resolve it once; the type cannot change while this call runs.
  const ElementType elementType = type();
  const std::string_view actualName = ResolvedPresentationAttributeName(elementType, name);

  const bool initial = applied == PresentationValue::Initial;
  const bool previouslyPendingVariable = HasPendingPresentationVariable(handle_, actualName);
  // Try common CSS properties first (fill, stroke, opacity, transform, etc.).
  auto trySetResult =
      TrySetCommonPresentationAttribute(handle_, access, actualName, initial ? "initial" : value);

  if (trySetResult.hasError()) {
    mutation.cancel();
    return trySetResult;
  }

  const bool commonProperty = trySetResult.result();
  if (!commonProperty) {
    // Try element-specific presentation attributes (cx, cy, r, rx, ry, d, etc.).
    trySetResult = parser::ParsePresentationAttribute(
        elementType, handle_, actualName,
        initial ? InitialElementAttributeParams(elementType, actualName)
                : ElementAttributeParams(elementType, actualName, value));
  }

  if (trySetResult.hasResult() && trySetResult.result()) {
    // Set succeeded, so store the attribute value (and sync the XML source when called directly).
    StorePresentationAttribute(handle_, access, name, value, syncSource);

    MarkPresentationVariableReplacement(handle_, access, elementType, actualName, commonProperty,
                                        previouslyPendingVariable);
    ClearSizeReplacedByVariable(handle_, elementType, actualName);
    if constexpr (kLiveStyle) {
      MarkPresentationAttributeDirty(handle_, elementType, name, actualName, commonProperty,
                                     RouteStyleEdit, markSettledTransformPaint);
    } else {
      MarkPresentationAttributeDirty(handle_, elementType, name, actualName, commonProperty,
                                     nullptr, markSettledTransformPaint);
    }
    return true;
  }

  mutation.cancel();
  return trySetResult;
}

bool SVGElement::hasAttribute(const xml::XMLQualifiedNameRef& name) const {
  if (!handle_) {
    return false;
  }

  DocumentReadAccess access = handle_.readAccess();
  const auto* attributes =
      access.registry().try_get<donner::components::AttributesComponent>(handle_.entity());
  return attributes != nullptr && attributes->hasAttribute(name);
}

std::optional<RcString> SVGElement::getAttribute(const xml::XMLQualifiedNameRef& name) const {
  if (!handle_) {
    return std::nullopt;
  }

  DocumentReadAccess access = handle_.readAccess();
  const auto* attributes =
      access.registry().try_get<donner::components::AttributesComponent>(handle_.entity());
  return attributes != nullptr ? attributes->getAttribute(name) : std::nullopt;
}

SmallVector<xml::XMLQualifiedNameRef, 1> SVGElement::findMatchingAttributes(
    const xml::XMLQualifiedNameRef& matcher) const {
  if (!handle_) {
    return SmallVector<xml::XMLQualifiedNameRef, 1>();
  }

  DocumentReadAccess access = handle_.readAccess();
  const auto* attributes =
      access.registry().try_get<donner::components::AttributesComponent>(handle_.entity());
  return attributes != nullptr ? attributes->findMatchingAttributes(matcher)
                               : SmallVector<xml::XMLQualifiedNameRef, 1>();
}

SmallVector<xml::XMLQualifiedNameRef, 10> SVGElement::attributes() const {
  if (!handle_) {
    return SmallVector<xml::XMLQualifiedNameRef, 10>();
  }

  DocumentReadAccess access = handle_.readAccess();
  const auto* attributes =
      access.registry().try_get<donner::components::AttributesComponent>(handle_.entity());
  return attributes != nullptr ? attributes->attributes()
                               : SmallVector<xml::XMLQualifiedNameRef, 10>();
}

Expected<void, DomError> SVGElement::setAttribute(const xml::XMLQualifiedNameRef& name,
                                                  std::string_view value) {
  if (!IsValidAttributeName(name)) {
    return Unexpected(DomError{DomErrorType::InvalidCharacterError, "Invalid attribute name"});
  }

  SVGDocument document = ownerDocument();
  const xml::ApplySourceEditResult result =
      document.setElementAttributeImpl(*this, name, value, /*markSettledTransformPaint=*/true);
  // Only an edit of the source text selects a smaller scope than the document. Without one, the
  // value is stored, and a diagnostic means that it does not parse, which is not an error.
  if (result.diagnostic && !result.applied && result.scope != xml::ReparseScope::Document) {
    return Unexpected(DomError{DomErrorType::OperationError, result.diagnostic->reason});
  }
  return {};
}

void SVGElement::setHrefAttribute(std::optional<std::string_view> value) {
  if (value) {
    (void)setAttribute("href", *value);
  } else {
    DocumentMutationBatch mutation = handle_.mutationBatch();
    removeAttribute("href");
    removeAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
  }
}

void SVGElement::setAttributeWithoutSettledTransformPaint(const xml::XMLQualifiedNameRef& name,
                                                          std::string_view value) {
  if (!IsValidAttributeName(name)) {
    return;
  }

  SVGDocument document = ownerDocument();
  (void)document.setElementAttributeImpl(*this, name, value, /*markSettledTransformPaint=*/false);
}

namespace {

[[gnu::always_inline]] inline bool WasPresentationAttributeSet(ParseResult<bool>& result) {
  return result.hasResult() && result.result();
}

[[gnu::always_inline]] inline void MarkSettledTransform(const ElementAnchor& handle,
                                                        std::string_view name) {
  if (name == "transform") {
    // XML-sourced transforms must reraster filtered layers at their settled position.
    markDirty(handle, components::DirtyFlagsComponent::Paint);
  }
}

bool RemoveTypedPresentationAttribute(EntityHandle handle, const xml::XMLQualifiedNameRef& name) {
  return RemoveLineCoordinateAttribute(handle, name) || RemoveConvolveOrderAttribute(handle, name);
}

void RemoveConditionalAttribute(const ElementAnchor& handle, DocumentWriteAccess& access,
                                const xml::XMLQualifiedNameRef& name) {
  if (auto* conditional = handle.try_get<components::ConditionalProcessingComponent>(access)) {
    (void)components::RemoveConditionalProcessingAttribute(*conditional, name);
    if (!components::HasConditionalProcessingAttributes(*conditional)) {
      handle.remove<components::ConditionalProcessingComponent>(access);
    }
  }
  markConditionalProcessingChanged(handle);
}

/// Evaluate the `media` attribute of a `<style>` element after it was set, or removed, which gives
/// it an empty \p value.
void ApplyStylesheetMedia(EntityHandle handle, ElementType type,
                          const xml::XMLQualifiedNameRef& name, std::string_view value) {
  if (type == ElementType::Style && name == xml::XMLQualifiedNameRef("media")) {
    std::ignore = components::GetOrCreateStylesheet(handle).setMedia(RcString(value));
  }
}

bool HasActiveHtmlLinkStylesheetRel(std::string_view rel) {
  bool hasStylesheet = false;
  for (std::string_view token : StringUtils::SplitAsciiWhitespace(rel)) {
    const RcString tokenStr(token);
    if (tokenStr.equalsLowercase("alternate")) {
      return false;
    }
    if (tokenStr.equalsLowercase("stylesheet")) {
      hasStylesheet = true;
    }
  }
  return hasStylesheet;
}

bool IsNamespaceDeclarationAttr(const xml::XMLQualifiedNameRef& name) {
  return name.namespacePrefix == "xmlns" ||
         (name.namespacePrefix.empty() &&
          (name.name == "xmlns" || std::string_view(name.name).starts_with("xmlns:")));
}

bool IsHtmlLinkStylesheetAttr(const xml::XMLQualifiedNameRef& name) {
  if (!name.namespacePrefix.empty()) {
    return false;
  }
  return name.name == "href" || name.name == "rel" || name.name == "type" || name.name == "media";
}

void RemoveLinkedStylesheet(EntityHandle handle) {
  if (const auto* existing = handle.try_get<components::StylesheetComponent>();
      existing != nullptr && existing->isDocumentLinkedStylesheet) {
    handle.remove<components::StylesheetComponent>();
    components::StyleSystem::discardComputedStyles(*handle.registry());
  }
}

bool IsHtmlLinkElement(const std::optional<xml::XMLNode>& node) {
  if (!node.has_value() || node->type() != xml::XMLNode::Type::Element) {
    return false;
  }
  const xml::XMLQualifiedNameRef tagName = node->tagName();
  return tagName.name == "link" &&
         node->getNamespaceUri(tagName.namespacePrefix) == "http://www.w3.org/1999/xhtml";
}

std::optional<components::ExternalStylesheetSpec> ExtractActiveHtmlLinkSpec(
    const donner::components::AttributesComponent& attrs) {
  const std::optional<RcString> rel = attrs.getAttribute("rel");
  const std::optional<RcString> href = attrs.getAttribute("href");
  if (!rel || !href || href->empty() || !HasActiveHtmlLinkStylesheetRel(*rel)) {
    return std::nullopt;
  }
  const std::optional<RcString> linkType = attrs.getAttribute("type");
  if (linkType && !linkType->empty() && !linkType->equalsIgnoreCase("text/css")) {
    return std::nullopt;
  }
  return components::ExternalStylesheetSpec{
      .href = *href,
      .type = linkType.value_or(RcString()),
      .media = attrs.getAttribute("media").value_or(RcString()),
  };
}

void SyncSingleHtmlLinkElement(EntityHandle handle) {
  const std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(handle);
  const auto* attrs = handle.try_get<donner::components::AttributesComponent>();
  if (!IsHtmlLinkElement(node) || attrs == nullptr) {
    RemoveLinkedStylesheet(handle);
    return;
  }

  const std::optional<components::ExternalStylesheetSpec> spec = ExtractActiveHtmlLinkSpec(*attrs);
  if (!spec) {
    RemoveLinkedStylesheet(handle);
    return;
  }

  components::AttachExternalStylesheet(handle, *spec,
                                       node->sourceStartOffset().value_or(FileOffset::Offset(0)));
  components::StyleSystem::discardComputedStyles(*handle.registry());
}

/// Synchronize the linked \ref components::StylesheetComponent of an XHTML `<link>` element (and
/// descendant `<link>` elements when a namespace declaration changes) after a DOM attribute edit
/// or removal.
void SyncHtmlLinkStylesheet(EntityHandle handle, ElementType type,
                            const xml::XMLQualifiedNameRef& name) {
  if (IsNamespaceDeclarationAttr(name)) {
    donner::components::ForAllChildrenRecursive(handle, [](EntityHandle candidate) {
      const auto* candidateType = candidate.try_get<components::ElementTypeComponent>();
      if (candidateType != nullptr && candidateType->type() == ElementType::Unknown) {
        SyncSingleHtmlLinkElement(candidate);
      }
    });
    return;
  }
  if (type == ElementType::Unknown && IsHtmlLinkStylesheetAttr(name)) {
    SyncSingleHtmlLinkElement(handle);
  }
}

}  // namespace

std::optional<ParseDiagnostic> SVGElement::setAttributeFromXMLMutation(
    const xml::XMLQualifiedNameRef& name, std::string_view value,
    bool* consumedAsPresentationAttribute, bool markSettledTransformPaint) {
  return setAttributeImpl<true>(name, value, consumedAsPresentationAttribute,
                                markSettledTransformPaint);
}

std::optional<ParseDiagnostic> ApplyLoadedCommonAttribute(SVGElement& element,
                                                          const xml::XMLQualifiedNameRef& name,
                                                          std::string_view value,
                                                          bool* consumedAsPresentationAttribute) {
  return element.setAttributeImpl<false>(name, value, consumedAsPresentationAttribute);
}

void RemoveLoadedCommonAttribute(SVGElement& element, const xml::XMLQualifiedNameRef& name) {
  element.removeAttributeImpl<false>(name);
}

template <bool kLiveStyle>
void SVGElement::setInvalidPresentationAttributeImpl(std::string_view name,
                                                     std::string_view value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  bool removed = false;
  if (parser::IsRollbackKeyword(value)) {
    if constexpr (kLiveStyle) {
      removed = RemovePresentationDeclaration(handle_, access, type(), name, RouteStyleEdit);
    } else {
      removed = RemovePresentationDeclaration(handle_, access, type(), name, nullptr);
    }
  }
  if (!removed) {
    auto applied = trySetPresentationAttributeImpl<kLiveStyle>(name, value, nullptr,
                                                               PresentationValue::Initial);
    if (WasPresentationAttributeSet(applied)) {
      MarkSettledTransform(handle_, name);
      return;
    }
  }
  markNeedsFullStyleRecompute(handle_);
  StorePresentationAttribute(handle_, access, name, value, nullptr);
}

namespace {

bool RecordPresentationConsumed(bool* out, bool consumed) {
  if (out != nullptr) {
    *out = consumed;
  }
  return consumed;
}

bool TrySetSpecialNonPresentationAttribute(ElementAnchor& handle, DocumentWriteAccess& access,
                                           const xml::XMLQualifiedNameRef& name,
                                           std::string_view value) {
  if (!components::IsConditionalProcessingAttribute(name)) {
    return false;
  }
  auto& conditional = handle.get_or_emplace<components::ConditionalProcessingComponent>(access);
  (void)components::SetConditionalProcessingAttribute(conditional, name, value);
  handle.get_or_emplace<donner::components::AttributesComponent>(access).setAttribute(
      *handle.registry(), name, RcString(value));
  return true;
}

}  // namespace

template <bool kLiveStyle>
std::optional<ParseDiagnostic> SVGElement::setAttributeImpl(const xml::XMLQualifiedNameRef& name,
                                                            std::string_view value,
                                                            bool* consumedAsPresentationAttribute,
                                                            bool markSettledTransformPaint) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  RecordPresentationConsumed(consumedAsPresentationAttribute, false);
  if (name == xml::XMLQualifiedNameRef("id")) {
    setIdImpl<kLiveStyle>(value);
    return std::nullopt;
  }
  if (name == xml::XMLQualifiedNameRef("class")) {
    setClassNameImpl<kLiveStyle>(value);
    return std::nullopt;
  }
  if (name == xml::XMLQualifiedNameRef("style")) {
    setStyleImpl<kLiveStyle>(value);
    return std::nullopt;
  }
  if (SetCoreXMLAttribute(*this, name, value)) {
    return std::nullopt;
  }
  if (TrySetSpecialNonPresentationAttribute(handle_, access, name, value)) {
    markConditionalProcessingChanged(handle_);
    return std::nullopt;
  }

  if (auto lineResult = SetLineCoordinateAttribute(handle_, name, value); lineResult.handled) {
    return std::move(lineResult.diagnostic);
  }

  // If it's not in the list above, it may be presentation attribute.
  // TODO(jwmcglynn): Add support for namespace when parsing presentation attributes.
  // Only parse empty namespaces for now.
  if (name.namespacePrefix.empty()) {
    auto trySetResult = trySetPresentationAttributeImpl<kLiveStyle>(
        name.name, value, nullptr, PresentationValue::Authored, markSettledTransformPaint);
    if (RecordPresentationConsumed(consumedAsPresentationAttribute,
                                   WasPresentationAttributeSet(trySetResult))) {
      if (markSettledTransformPaint) {
        MarkSettledTransform(handle_, name.name);
      }
      // Early-return since if this succeeds, the attribute has already been stored.
      return std::nullopt;
    }

    if (trySetResult.hasError()) {
      setInvalidPresentationAttributeImpl<kLiveStyle>(name.name, value);
      return std::move(trySetResult).error();
    }
  }

  // Otherwise store as a generic attribute.
  markNeedsFullStyleRecompute(handle_);
  handle_.get_or_emplace<donner::components::AttributesComponent>(access).setAttribute(
      *handle_.registry(), name, RcString(value));
  ApplyStylesheetMedia(handle_.resolve(), type(), name, value);
  SyncHtmlLinkStylesheet(handle_.resolve(), type(), name);
  return std::nullopt;
}

void SVGElement::removeAttribute(const xml::XMLQualifiedNameRef& name) {
  SVGDocument document = ownerDocument();
  (void)document.removeElementAttribute(*this, name);
}

void SVGElement::removeAttributeFromXMLMutation(const xml::XMLQualifiedNameRef& name) {
  removeAttributeImpl<true>(name);
}

namespace {

void FinishElementSpecificAttributeRemoval(EntityHandle handle, ElementType elementType,
                                           std::string_view name, bool hadPendingVariable,
                                           ParseResult<bool>& resetResult) {
  if (elementType == ElementType::Use && IsUseGeometryAttribute(name) && !hadPendingVariable) {
    if (!WasPresentationAttributeSet(resetResult)) {
      MarkSelectorSensitivePresentationEdit(handle, name, nullptr);
      InvalidateUseGeometry(handle);
    }
    return;
  }
  markNeedsFullStyleRecompute(handle);
}

}  // namespace

template <bool kLiveStyle>
void SVGElement::removeAttributeImpl(const xml::XMLQualifiedNameRef& name) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  // TODO: Namespace support for these attributes
  // First check some special cases which will never be presentation attributes.
  if (name == xml::XMLQualifiedNameRef("id")) {
    setIdImpl<kLiveStyle>("");
  } else if (name == xml::XMLQualifiedNameRef("class")) {
    setClassNameImpl<kLiveStyle>("");
  } else if (name == xml::XMLQualifiedNameRef("style")) {
    setStyleImpl<kLiveStyle>("");
  } else if (components::IsConditionalProcessingAttribute(name)) {
    RemoveConditionalAttribute(handle_, access, name);
  } else if (RemoveTypedPresentationAttribute(handle_, name)) {
  } else if (!name.namespacePrefix.empty()) {
    markNeedsFullStyleRecompute(handle_);
  } else {
    const bool hadPendingVariable = HasPendingPresentationVariable(handle_, name.name);
    bool removedDecl = false;
    if constexpr (kLiveStyle) {
      removedDecl =
          RemovePresentationDeclaration(handle_, access, type(), name.name, RouteStyleEdit);
    } else {
      removedDecl = RemovePresentationDeclaration(handle_, access, type(), name.name, nullptr);
    }
    if (!removedDecl) {
      // Element-specific attributes reset their typed state and require a full restyle unless
      // `<use>` geometry can take its retained invalidation path.
      auto resetResult = trySetPresentationAttributeImpl<kLiveStyle>(name.name, "initial", nullptr,
                                                                     PresentationValue::Initial);
      FinishElementSpecificAttributeRemoval(handle_, type(), name.name, hadPendingVariable,
                                            resetResult);
    }
  }

  // Remove any storage for this attribute.
  handle_.get_or_emplace<donner::components::AttributesComponent>(access).removeAttribute(
      *handle_.registry(), name);
  ApplyStylesheetMedia(handle_.resolve(), type(), name, "");
  SyncHtmlLinkStylesheet(handle_.resolve(), type(), name);
  if (IsUseHrefAttribute(handle_, name)) {
    RetargetUseFromAttributes(handle_);
  }
}

SVGDocument SVGElement::ownerDocument() {
  DocumentReadAccess access = handle_.readAccess();
  SVGDocumentHandle documentState =
      access.registry().ctx().get<components::SVGDocumentContext>().getSharedDocumentState();
  return SVGDocument(std::move(documentState));
}

std::optional<SVGElement> SVGElement::parentElement() const {
  DocumentReadAccess access = handle_.readAccess();
  EntityHandle handle = handle_.resolve();
  const auto& tree = handle.get<donner::components::TreeComponent>();
  const EntityHandle parent(access.registry(), tree.parent());
  const bool isSVGElement = (parent && parent.all_of<components::ElementTypeComponent>());

  return isSVGElement ? std::make_optional(SVGElement(parent)) : std::nullopt;
}

std::optional<SVGElement> SVGElement::firstChild() const {
  return firstChild(nullptr);
}

std::optional<SVGElement> SVGElement::firstChild(css::SelectorTraversalBudget* budget) const {
  if (!handle_) {
    return std::nullopt;
  }

  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  if (std::optional<EntityHandle> handle = FirstElementChild(handle_, budget)) {
    return SVGElement(*handle);
  }

  return std::nullopt;
}

bool SVGElement::isEmptyForSelector(css::SelectorTraversalBudget* budget) const {
  if (!handle_) {
    return true;
  }
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const EntityHandle handle = unsafeEntityHandle();
  return components::IsSelectorEmpty(*handle.registry(), handle.entity(), budget);
}

std::optional<SVGElement> SVGElement::lastChild() const {
  return lastChild(nullptr);
}

std::optional<SVGElement> SVGElement::lastChild(css::SelectorTraversalBudget* budget) const {
  if (!handle_) {
    return std::nullopt;
  }

  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  if (std::optional<EntityHandle> handle = LastElementChild(handle_, budget)) {
    return SVGElement(*handle);
  }

  return std::nullopt;
}

std::optional<SVGElement> SVGElement::previousSibling() const {
  return previousSibling(nullptr);
}

std::optional<SVGElement> SVGElement::previousSibling(css::SelectorTraversalBudget* budget) const {
  if (!handle_) {
    return std::nullopt;
  }

  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  if (std::optional<EntityHandle> handle = PreviousElementSibling(handle_, budget)) {
    return SVGElement(*handle);
  }

  return std::nullopt;
}

std::optional<SVGElement> SVGElement::nextSibling() const {
  return nextSibling(nullptr);
}

std::optional<SVGElement> SVGElement::nextSibling(css::SelectorTraversalBudget* budget) const {
  if (!handle_) {
    return std::nullopt;
  }

  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  if (std::optional<EntityHandle> handle = NextElementSibling(handle_, budget)) {
    return SVGElement(*handle);
  }

  return std::nullopt;
}

namespace {

/// Return the nearest ancestor of \p handle whose element type satisfies \p matches.
template <typename Predicate>
std::optional<EntityHandle> NearestAncestorElement(EntityHandle handle, Predicate matches) {
  Registry& registry = *handle.registry();
  for (Entity current = registry.get<donner::components::TreeComponent>(handle.entity()).parent();
       current != entt::null;
       current = registry.get<donner::components::TreeComponent>(current).parent()) {
    const auto* type = registry.try_get<components::ElementTypeComponent>(current);
    if (type != nullptr && matches(type->type())) {
      return EntityHandle(registry, current);
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<SVGElement> SVGElement::ownerSVGElement() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  if (std::optional<EntityHandle> owner = NearestAncestorElement(
          handle_.resolve(), [](ElementType type) { return type == ElementType::SVG; })) {
    return SVGElement(*owner);
  }
  return std::nullopt;
}

std::optional<SVGElement> SVGElement::viewportElement() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const std::optional<EntityHandle> viewport =
      NearestAncestorElement(handle_.resolve(), &components::LayoutSystem::establishesViewport);
  if (viewport) {
    return SVGElement(*viewport);
  }
  return std::nullopt;
}

SVGElement SVGElement::cloneNode(bool deep) const {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  const auto createLike = [&access](EntityHandle source) {
    const xml::XMLQualifiedName tagName = source.get<donner::components::TreeComponent>().tagName();
    const EntityHandle handle = CreateEmptyEntity(access);
    CreateEntityOn(handle, tagName, source.get<components::ElementTypeComponent>().parsedType());
    return handle;
  };

  const EntityHandle root = handle_.resolve();
  std::vector<std::pair<EntityHandle, EntityHandle>> clones{{root, createLike(root)}};
  SVGElement result(clones.front().second);
  if (deep) {
    for (std::size_t i = 0; i < clones.size(); ++i) {
      const auto [source, clone] = clones[i];
      for (std::optional<EntityHandle> child = FirstElementChild(source, nullptr); child;
           child = NextElementSibling(*child, nullptr)) {
        const EntityHandle childClone = createLike(*child);
        components::TreeMutation::AppendChild(clone, childClone);
        clones.emplace_back(*child, childClone);
      }
    }
  }
  for (const auto& [source, clone] : clones) {
    details::CopyElementState(source, clone, deep);
  }
  if (deep) {
    details::CopyTextNodes(result.ownerDocument().xmlDocument(), clones);
  }
  // Destroy the copy if its last handle goes away before it is inserted.
  components::NodeLifetimeCollector::EnqueueDetachedRoot(*result.handle_.registry(),
                                                         clones.front().second.entity());
  return result;
}

namespace {

DomError OperationErrorFromEditResult(const xml::ApplySourceEditResult& result,
                                      std::string_view fallback) {
  return DomError{DomErrorType::OperationError,
                  result.diagnostic ? result.diagnostic->reason : RcString(fallback)};
}

std::optional<DomError> RemoveElementCheckingSource(SVGDocument& document, const SVGElement& child,
                                                    bool wasInSource, std::string_view fallback) {
  const xml::ApplySourceEditResult res = document.removeElement(child);
  if (!res.applied && (wasInSource || res.diagnostic.has_value())) {
    return OperationErrorFromEditResult(res, fallback);
  }
  return std::nullopt;
}

}  // namespace

Expected<void, DomError> SVGElement::insertBefore(const SVGElement& newNode,
                                                  std::optional<SVGElement> referenceNode) {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  if (std::optional<DomError> error = ValidateCanInsert(*this, newNode, referenceNode)) {
    return Unexpected(std::move(*error));
  }
  if (referenceNode == newNode) {
    return {};
  }
  SVGDocument document = ownerDocument();
  if (document.hasSourceStore() && SVGDocument::IsInSource(handle_)) {
    const xml::ApplySourceEditResult res = document.insertElement(*this, newNode, referenceNode);
    if (!res.applied) {
      return Unexpected(OperationErrorFromEditResult(res, "Insertion was refused"));
    }
    return {};
  }
  if (!document.prepareInsertionOutsideSource(*this, newNode, referenceNode)) {
    return Unexpected(
        DomError{DomErrorType::OperationError, RcString("Insertion outside source was refused")});
  }

  components::TreeMutation::InsertBefore(handle_, newNode.handle_,
                                         referenceNode ? referenceNode->handle_ : EntityHandle());
  document.buildInsertedXMLElements(newNode.unsafeEntityHandle());
  return {};
}

Expected<void, DomError> SVGElement::appendChild(const SVGElement& child) {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  if (std::optional<DomError> error = ValidateCanInsert(*this, child, std::nullopt)) {
    return Unexpected(std::move(*error));
  }
  SVGDocument document = ownerDocument();
  if (document.hasSourceStore() && SVGDocument::IsInSource(handle_)) {
    const xml::ApplySourceEditResult res = document.insertElement(*this, child, std::nullopt);
    if (!res.applied) {
      return Unexpected(OperationErrorFromEditResult(res, "Insertion was refused"));
    }
    return {};
  }
  if (!document.prepareInsertionOutsideSource(*this, child, std::nullopt)) {
    return Unexpected(
        DomError{DomErrorType::OperationError, RcString("Insertion outside source was refused")});
  }

  components::TreeMutation::AppendChild(handle_, child.handle_);
  document.buildInsertedXMLElements(child.unsafeEntityHandle());
  return {};
}

Expected<void, DomError> SVGElement::replaceChild(const SVGElement& newChild,
                                                  const SVGElement& oldChild) {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  if (std::optional<DomError> error = ValidateCanInsert(*this, newChild, oldChild)) {
    return Unexpected(std::move(*error));
  }
  if (newChild == oldChild) {
    return {};
  }
  SVGDocument document = ownerDocument();
  if (document.hasSourceStore() && SVGDocument::IsInSource(handle_)) {
    if (oldChild == document.svgElement()) {
      return Unexpected(
          DomError{DomErrorType::HierarchyRequestError, RcString("Cannot replace document root")});
    }
    const bool newChildWasInSource = SVGDocument::IsInSource(newChild.handle_);
    const xml::ApplySourceEditResult insertResult =
        document.insertElement(*this, newChild, oldChild);
    if (!insertResult.applied) {
      return Unexpected(OperationErrorFromEditResult(insertResult, "Replacement was refused"));
    }
    if (std::optional<DomError> removeError = RemoveElementCheckingSource(
            document, oldChild, SVGDocument::IsInSource(oldChild.handle_),
            "Replacement was refused")) {
      if (!newChildWasInSource) {
        (void)document.removeElement(newChild);
      }
      return Unexpected(std::move(*removeError));
    }
    return {};
  }
  if (!document.prepareInsertionOutsideSource(*this, newChild, oldChild)) {
    return Unexpected(
        DomError{DomErrorType::OperationError, RcString("Replacement outside source was refused")});
  }

  components::TreeMutation::ReplaceChild(handle_, newChild.handle_, oldChild.handle_);
  document.buildInsertedXMLElements(newChild.unsafeEntityHandle());
  return {};
}

Expected<void, DomError> SVGElement::removeChild(const SVGElement& child) {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  if (std::optional<DomError> error = ValidateChildReference(*this, child)) {
    return Unexpected(std::move(*error));
  }
  SVGDocument document = ownerDocument();
  if (document.hasSourceStore()) {
    if (std::optional<DomError> removeError = RemoveElementCheckingSource(
            document, child, SVGDocument::IsInSource(child.handle_), "Removal was refused")) {
      return Unexpected(std::move(*removeError));
    }
    return {};
  }

  components::TreeMutation::RemoveChild(handle_, child.handle_);
  return {};
}

void SVGElement::remove() {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  SVGDocument document = ownerDocument();
  // The document root cannot be removed. remove() has no result, so this is a silent no-op;
  // SVGDocument::removeElement returns a diagnostic for the same request.
  if (*this == document.svgElement()) {
    return;
  }
  if (document.hasSourceStore() && SVGDocument::IsInSource(handle_)) {
    (void)document.removeElement(*this);
    return;
  }

  components::TreeMutation::Remove(handle_);
}

namespace {

/// Whether the source between the tags of \p node is \p text and nothing else.
bool SourceContentIsText(const xml::XMLNode& node, std::string_view source, std::string_view text) {
  const std::optional<SourceRange> opening = node.getOpeningTagLocation();
  const std::optional<SourceRange> closing = node.getClosingTagLocation();
  if (!closing.has_value()) {
    return text.empty();
  }
  if (!opening.has_value() || !opening->end.offset.has_value() ||
      !closing->start.offset.has_value() || *opening->end.offset > *closing->start.offset ||
      *closing->start.offset > source.size()) {
    return false;
  }
  const std::size_t start = *opening->end.offset;
  const std::optional<RcString> escaped = xml::EscapeTextContent(text);
  return escaped.has_value() &&
         source.substr(start, *closing->start.offset - start) == std::string_view(*escaped);
}

/// Whether the tree content of \p element is \p text and nothing else.
bool TreeContentIsText(EntityHandle element, const RcString& text) {
  const Entity child = element.get<donner::components::TreeComponent>().firstChild();
  if (child == entt::null) {
    return text.empty();
  }
  const auto node = xml::XMLNode::TryCast(EntityHandle(*element.registry(), child));
  return node.has_value() && node->type() == xml::XMLNode::Type::Data && node->value() == text &&
         !node->nextSibling().has_value();
}

}  // namespace

RcString SVGElement::textContent() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  return RcString(details::ReadTextContent(handle_.resolve()));
}

Expected<void, DomError> SVGElement::setTextContent(std::string_view text) {
  SVGDocument document = ownerDocument();
  // Combines the source edit and the tree change into one revision.
  DocumentMutationBatch batch(*document.handle());
  const EntityHandle element = handle_.resolve();
  if (std::optional<RcString> refusal = details::WhyTextCannotBeStored(element, text.size())) {
    return Unexpected(DomError{DomErrorType::OperationError, std::move(*refusal)});
  }

  // The text can refer to the source or to text that this call replaces.
  const RcString newText(text);
  const bool inSource = document.hasSourceStore() && SVGDocument::IsInSource(handle_);
  if (inSource) {
    const xml::XMLNode node = xml::XMLNode::TryCast(handle_).value();
    if (!SourceContentIsText(node, document.source(), newText)) {
      const xml::ApplySourceEditResult result = document.setElementTextContent(*this, newText);
      if (result.diagnostic.has_value()) {
        return Unexpected(DomError{DomErrorType::OperationError, result.diagnostic->reason});
      }
      components::RestoreAnimationPresentationForMutation(*element.registry(), element.entity());
    }
  }
  if (TreeContentIsText(element, newText) && textContent() == newText) {
    return {};
  }

  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::ReplaceContentWithText(element, newText);
  return {};
}

std::optional<SVGElement> SVGElement::querySelector(std::string_view str) {
  return tryQuerySelector(str).value_or(std::nullopt);
}

Expected<std::optional<SVGElement>, DomError> SVGElement::tryQuerySelector(std::string_view str) {
  return details::SearchWithSelector(
      str, [this](const css::Selector& selector, css::SelectorTraversalBudget& budget) {
        [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
        return details::QuerySelectorSearch(selector, handle_.resolve(), budget);
      });
}

std::vector<SVGElement> SVGElement::querySelectorAll(std::string_view str) {
  return tryQuerySelectorAll(str).value_or(std::vector<SVGElement>());
}

Expected<std::vector<SVGElement>, DomError> SVGElement::tryQuerySelectorAll(std::string_view str) {
  return details::SearchWithSelector(
      str, [this](const css::Selector& selector, css::SelectorTraversalBudget& budget) {
        [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
        return details::QuerySelectorAllSearch(selector, handle_.resolve(), budget);
      });
}

bool SVGElement::matches(std::string_view str) const {
  return tryMatches(str).value_or(false);
}

Expected<bool, DomError> SVGElement::tryMatches(std::string_view str) const {
  return details::SearchWithSelector(
      str, [this](const css::Selector& selector, css::SelectorTraversalBudget& budget) {
        [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
        return details::MatchesSelector(selector, handle_.resolve(), budget);
      });
}

std::optional<SVGElement> SVGElement::closest(std::string_view str) const {
  return tryClosest(str).value_or(std::nullopt);
}

Expected<std::optional<SVGElement>, DomError> SVGElement::tryClosest(std::string_view str) const {
  return details::SearchWithSelector(
      str, [this](const css::Selector& selector, css::SelectorTraversalBudget& budget) {
        [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
        return details::ClosestSearch(selector, handle_.resolve(), budget);
      });
}

std::vector<TransformFunction> SVGElement::transformListAttribute(std::string_view name) const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  if (const auto* component = components::BaseTransform(*handle_.registry(), handle_.entity());
      component && component->transform.specificity == css::Specificity::Override()) {
    if (const CssTransform* cssTransform = component->transform.getStoredValue()) {
      // The typed setters only store a constant matrix, so it does not depend on the context.
      return {TransformFunction::Matrix(cssTransform->compute(Box2d(), FontMetrics()))};
    }
  }

  const std::optional<RcString> value = getAttribute(name);
  if (!value) {
    return {};
  }
  auto maybeFunctions = parser::TransformParser::ParseList(*value);
  return maybeFunctions.hasResult() ? std::move(maybeFunctions.result())
                                    : std::vector<TransformFunction>();
}

bool SVGElement::setTransformListAttribute(std::string_view name,
                                           const std::vector<TransformFunction>& functions) {
  const RcString value = TransformFunction::Serialize(functions);
  if (parser::TransformParser::Parse(value).hasError()) {
    return false;
  }

  DocumentMutationBatch mutation = handle_.mutationBatch();
  // A matrix from a typed setter outranks the attribute, so it would hide the new value.
  if (auto* component = handle_.try_get<components::TransformComponent>(mutation.access());
      component && component->transform.specificity == css::Specificity::Override()) {
    component->transform.clear();
  }
  (void)setAttribute(xml::XMLQualifiedNameRef(name), value);
  return true;
}

void SVGElement::restoreStandaloneState() const {
  components::ExternalUseStyleRetention::RestoreStandaloneForRead(*handle_.registry());
}

const PropertyRegistry& SVGElement::getComputedStyle() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  components::StyleSystem::preparePendingStylesForPublicQuery(*handle_.registry());
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const components::ComputedStyleComponent& computedStyle =
      components::StyleSystem().computeStyle(handle_, disabledSink);
  return *computedStyle.properties();
}

const PropertyRegistry* SVGElement::specifiedStyle() const {
  DocumentReadAccess access = handle_.readAccess();
  const auto* style = access.registry().try_get<components::StyleComponent>(handle_.entity());
  return style != nullptr ? &style->properties() : nullptr;
}

const PropertyRegistry* SVGElement::computedStyleIfPresent() const {
  DocumentReadAccess access = handle_.readAccess();
  if (components::ExternalUseStyleRetention::IsOccurrenceStyled(access.registry(),
                                                                handle_.entity())) {
    return nullptr;
  }
  const auto* computedStyle =
      access.registry().try_get<components::ComputedStyleComponent>(handle_.entity());
  return computedStyle != nullptr && computedStyle->properties() ? &*computedStyle->properties()
                                                                 : nullptr;
}

std::optional<PaintServer> SVGElement::resolvedFillPaint() const {
  DocumentReadAccess access = handle_.readAccess();
  if (components::ExternalUseStyleRetention::HasOccurrenceState(access.registry())) {
    return std::nullopt;
  }
  const auto* instance =
      access.registry().try_get<components::RenderingInstanceComponent>(handle_.entity());
  if (instance == nullptr) {
    return std::nullopt;
  }

  if (std::holds_alternative<PaintServer::None>(instance->resolvedFill)) {
    return PaintServer(PaintServer::None());
  }
  if (const auto* solid = std::get_if<PaintServer::Solid>(&instance->resolvedFill)) {
    return PaintServer(*solid);
  }

  const auto& resolved = std::get<components::PaintResolvedReference>(instance->resolvedFill);
  RcString href;
  if (resolved.reference.valid()) {
    const SVGElement target(resolved.reference.handle);
    if (const RcString id = target.id(); !id.empty()) {
      href = Reference::UrlForId(id);
    }
  }
  return PaintServer(PaintServer::ElementReference(Reference(href), resolved.fallback));
}

DocumentWriteAccess SVGElement::CreateElementWriteAccess(SVGDocument& document) {
  return document.writeAccess();
}

DocumentMutationBatch SVGElement::CreateElementMutationBatch(SVGDocument& document) {
  return DocumentMutationBatch(*document.handle(), true);
}

EntityHandle SVGElement::CreateEmptyEntity(SVGDocument& document) {
  DocumentMutationBatch mutation = CreateElementMutationBatch(document);
  DocumentWriteAccess& access = mutation.access();
  EntityHandle handle = CreateEmptyEntity(access);
  return handle;
}

EntityHandle SVGElement::CreateEmptyEntity(DocumentWriteAccess& access) {
  Registry& registry = access.registry();
  Entity entity = registry.create();

  return EntityHandle(registry, entity);
}

void SVGElement::CreateEntityOn(EntityHandle handle, const xml::XMLQualifiedNameRef& tagName,
                                ElementType type) {
  if (!handle.all_of<donner::components::TreeComponent>()) {
    handle.emplace<donner::components::TreeComponent>(tagName);
  }
  const auto& tree = handle.get<donner::components::TreeComponent>();
  handle.emplace<components::ElementTypeComponent>(type);
  handle.emplace<components::TransformComponent>();
  auto& lifetime = handle.get_or_emplace<components::NodeLifetimeComponent>();
  if (tree.parent() != entt::null) {
    lifetime.markAttached();
  } else {
    lifetime.markDetached(handle.entity());
  }
}

}  // namespace donner::svg
