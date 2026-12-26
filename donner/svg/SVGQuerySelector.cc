#include "donner/svg/SVGQuerySelector.h"

#include "donner/base/SmallVector.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/css/selectors/SelectorMatchOptions.h"
#include "donner/svg/components/ClassComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/StyleElementView.h"

namespace donner::svg::details {
namespace {

class TraversalElement : public SVGElement {
public:
  explicit TraversalElement(EntityHandle handle) : SVGElement(handle) {}
};

/// Whether \p entity is an element that light-tree traversal visits, using the same definition of
/// an element as the style cascade. Shadow tree roots are excluded.
bool IsTraversableElement(const Registry& registry, Entity entity) {
  return entity != entt::null && registry.valid(entity) &&
         !registry.all_of<components::ShadowTreeRootComponent>(entity) &&
         components::IsSelectorElement(registry, entity);
}

/// Whether \p entity, which must be a traversable element, can be returned as an \ref SVGElement.
/// XML elements without an SVG element type cannot, such as those below the depth limit.
bool HasElementType(const Registry& registry, Entity entity) {
  return registry.all_of<components::ElementTypeComponent>(entity);
}

/**
 * An element of the light tree as selector matching sees it. Unlike \ref SVGElement, it can also be
 * an element without an SVG element type, so that those count as parents and siblings. Valid only
 * while the caller holds document access.
 */
class QueryElement {
public:
  QueryElement(const Registry& registry, Entity entity) : registry_(&registry), entity_(entity) {}

  bool operator==(const QueryElement& other) const { return entity_ == other.entity_; }

  std::optional<QueryElement> parentElement() const {
    const Entity parent = tree(entity_).parent();
    return IsTraversableElement(*registry_, parent)
               ? std::make_optional(QueryElement(*registry_, parent))
               : std::nullopt;
  }

  std::optional<QueryElement> firstChild(css::SelectorTraversalBudget* budget = nullptr) const {
    return findElement(tree(entity_).firstChild(), /*forward=*/true, budget);
  }

  std::optional<QueryElement> lastChild(css::SelectorTraversalBudget* budget = nullptr) const {
    return findElement(tree(entity_).lastChild(), /*forward=*/false, budget);
  }

  std::optional<QueryElement> previousSibling(
      css::SelectorTraversalBudget* budget = nullptr) const {
    return findElement(tree(entity_).previousSibling(), /*forward=*/false, budget);
  }

  std::optional<QueryElement> nextSibling(css::SelectorTraversalBudget* budget = nullptr) const {
    return findElement(tree(entity_).nextSibling(), /*forward=*/true, budget);
  }

  bool isEmptyForSelector(css::SelectorTraversalBudget* budget) const {
    return components::IsSelectorEmpty(*registry_, entity_, budget);
  }

  const xml::XMLQualifiedName& tagName() const { return tree(entity_).tagName(); }

  std::optional<RcString> namespaceUri() const {
    const xml::XMLQualifiedName& name = tagName();
    if (const auto* nsCtx = registry_->ctx().find<xml::components::XMLNamespaceContext>()) {
      if (auto uri = nsCtx->getNamespaceUri(*registry_, entity_, name.namespacePrefix)) {
        return uri;
      }
    }
    if (name.namespacePrefix.empty()) {
      if (const auto* type = registry_->try_get<components::ElementTypeComponent>(entity_);
          type != nullptr && type->inSvgNamespace()) {
        return RcString(xml::components::kSvgNamespaceUri);
      }
    }
    return std::nullopt;
  }

  std::optional<RcString> attributeNamespaceUri(const xml::XMLQualifiedNameRef& name) const {
    if (name.namespacePrefix.empty()) {
      return std::nullopt;
    }
    const auto* nsCtx = registry_->ctx().find<xml::components::XMLNamespaceContext>();
    if (!nsCtx) {
      return std::nullopt;
    }
    return nsCtx->getNamespaceUri(*registry_, entity_, RcString(name.namespacePrefix));
  }

  bool isKnownType() const {
    const auto* type = registry_->try_get<components::ElementTypeComponent>(entity_);
    return type != nullptr && type->type() != ElementType::Unknown;
  }

  bool isLink() const {
    if (!tagName().name.equalsLowercase("a")) {
      return false;
    }
    if (getAttribute(xml::XMLQualifiedNameRef("href")).has_value()) {
      return true;
    }
    const auto* attributes = this->attributes();
    return attributes != nullptr &&
           xml::components::FindXLinkAttributeName(*registry_, entity_, *attributes, "href")
               .has_value();
  }

  bool isVisited() const {
    const auto* state = registry_->try_get<components::PseudoClassStateComponent>(entity_);
    return state != nullptr && state->visited;
  }

  bool isHovered() const {
    const auto* state = registry_->try_get<components::PseudoClassStateComponent>(entity_);
    return state != nullptr && state->hovered;
  }

  bool isActive() const {
    const auto* state = registry_->try_get<components::PseudoClassStateComponent>(entity_);
    return state != nullptr && state->active;
  }

  bool isFocused() const {
    const auto* state = registry_->try_get<components::PseudoClassStateComponent>(entity_);
    return state != nullptr && state->focused;
  }

  bool isFocusVisible() const {
    const auto* state = registry_->try_get<components::PseudoClassStateComponent>(entity_);
    return state != nullptr && state->focusVisible;
  }

  bool isFocusWithin(css::SelectorTraversalBudget* budget = nullptr) const {
    for (const auto [entity, state] :
         registry_->view<const components::PseudoClassStateComponent>().each()) {
      if (budget != nullptr && !budget->consume()) {
        return false;
      }
      if (!state.focused) {
        continue;
      }
      for (Entity current = entity; IsTraversableElement(*registry_, current);
           current = tree(current).parent()) {
        if (budget != nullptr && !budget->consume()) {
          return false;
        }
        if (current == entity_) {
          return true;
        }
      }
    }
    return false;
  }

  RcString id() const {
    const auto* component = registry_->try_get<components::IdComponent>(entity_);
    return component != nullptr ? component->id() : RcString();
  }

  RcString className() const {
    const auto* component = registry_->try_get<components::ClassComponent>(entity_);
    return component != nullptr ? component->className : RcString();
  }

  std::optional<RcString> getAttribute(const xml::XMLQualifiedNameRef& name) const {
    const auto* attributes = this->attributes();
    return attributes != nullptr ? attributes->getAttribute(name) : std::nullopt;
  }

  SmallVector<xml::XMLQualifiedNameRef, 1> findMatchingAttributes(
      const xml::XMLQualifiedNameRef& matcher) const {
    const auto* attributes = this->attributes();
    return attributes != nullptr ? attributes->findMatchingAttributes(matcher)
                                 : SmallVector<xml::XMLQualifiedNameRef, 1>();
  }

private:
  const donner::components::TreeComponent& tree(Entity entity) const {
    return registry_->get<donner::components::TreeComponent>(entity);
  }

  const donner::components::AttributesComponent* attributes() const {
    return registry_->try_get<donner::components::AttributesComponent>(entity_);
  }

  /// The first element at or after \p target in the given direction. Each other node that is
  /// skipped is charged to \p budget.
  std::optional<QueryElement> findElement(Entity target, bool forward,
                                          css::SelectorTraversalBudget* budget) const {
    while (target != entt::null) {
      if (IsTraversableElement(*registry_, target)) {
        return QueryElement(*registry_, target);
      }
      if (budget != nullptr && !budget->consume()) {
        return std::nullopt;
      }
      target = forward ? tree(target).nextSibling() : tree(target).previousSibling();
    }
    return std::nullopt;
  }

  const Registry* registry_;
  Entity entity_;
};

bool PushTraversalChildrenReverse(EntityHandle element, SmallVector<Entity, 16>& stack,
                                  css::SelectorTraversalBudget& traversalBudget) {
  const auto& tree = element.get<donner::components::TreeComponent>();
  Registry& registry = *element.registry();
  for (Entity child = tree.lastChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).previousSibling()) {
    if (!traversalBudget.consume()) {
      return false;
    }
    if (IsTraversableElement(registry, child)) {
      stack.push_back(child);
    }
  }
  return true;
}

enum class VisitResult { Continue, Stop };

/**
 * Call \p visit for each descendant of \p root that has an SVG element type and matches
 * \p selector, in document order, until it returns \ref VisitResult::Stop. `:scope` is bound to
 * \p root, and one traversal budget is shared across every candidate.
 *
 * @return false if the traversal budget was exhausted before the search finished.
 */
template <typename Visitor>
bool VisitMatchingDescendants(const css::Selector& selector, EntityHandle root,
                              css::SelectorTraversalBudget& traversalBudget, Visitor&& visit) {
  Registry& registry = *root.registry();
  const QueryElement scope(registry, root.entity());
  css::SelectorMatchOptions<QueryElement> options;
  options.scopeElement = &scope;
  options.traversalBudget = &traversalBudget;

  SmallVector<Entity, 16> stack;
  if (!PushTraversalChildrenReverse(root, stack, traversalBudget)) {
    return false;
  }
  while (!stack.empty()) {
    EntityHandle childHandle(registry, stack[stack.size() - 1]);
    stack.pop_back();

    if (HasElementType(registry, childHandle.entity())) {
      const css::SelectorMatchResult result =
          selector.matches(QueryElement(registry, childHandle.entity()), options);
      if (traversalBudget.rejected()) {
        return false;
      }
      if (result.matched && visit(TraversalElement(childHandle)) == VisitResult::Stop) {
        return true;
      }
    }

    if (!PushTraversalChildrenReverse(childHandle, stack, traversalBudget)) {
      return false;
    }
  }

  return true;
}

}  // namespace

std::optional<SVGElement> QuerySelectorSearch(const css::Selector& selector, EntityHandle root,
                                              css::SelectorTraversalBudget& traversalBudget) {
  std::optional<SVGElement> found;
  VisitMatchingDescendants(selector, root, traversalBudget, [&found](const SVGElement& element) {
    found = element;
    return VisitResult::Stop;
  });
  return found;
}

std::vector<SVGElement> QuerySelectorAllSearch(const css::Selector& selector, EntityHandle root,
                                               css::SelectorTraversalBudget& traversalBudget) {
  std::vector<SVGElement> found;
  const bool completed = VisitMatchingDescendants(selector, root, traversalBudget,
                                                  [&found](const SVGElement& element) {
                                                    found.push_back(element);
                                                    return VisitResult::Continue;
                                                  });
  if (!completed) {
    // A partial list would silently drop later matches; report an exhausted search as empty.
    found.clear();
  }
  return found;
}

bool MatchesSelector(const css::Selector& selector, EntityHandle element,
                     css::SelectorTraversalBudget& traversalBudget) {
  const QueryElement scope(*element.registry(), element.entity());
  css::SelectorMatchOptions<QueryElement> options;
  options.scopeElement = &scope;
  options.traversalBudget = &traversalBudget;
  // The element is both the candidate and the scoping root, so a subject `:scope` matches it.
  options.allowScopeOnlyMatch = true;

  const css::SelectorMatchResult result = selector.matches(scope, options);
  return result.matched && !traversalBudget.rejected();
}

std::optional<SVGElement> ClosestSearch(const css::Selector& selector, EntityHandle element,
                                        css::SelectorTraversalBudget& traversalBudget) {
  const QueryElement scope(*element.registry(), element.entity());
  css::SelectorMatchOptions<QueryElement> options;
  options.scopeElement = &scope;
  options.traversalBudget = &traversalBudget;
  // The first candidate is the scoping root, so a subject `:scope` matches it.
  options.allowScopeOnlyMatch = true;

  Registry& registry = *element.registry();
  for (Entity current = element.entity(); IsTraversableElement(registry, current);
       current = registry.get<donner::components::TreeComponent>(current).parent()) {
    if (!traversalBudget.consume()) {
      return std::nullopt;
    }

    if (!HasElementType(registry, current)) {
      continue;
    }
    const css::SelectorMatchResult result =
        selector.matches(QueryElement(registry, current), options);
    if (traversalBudget.rejected()) {
      return std::nullopt;
    }
    if (result.matched) {
      return TraversalElement(EntityHandle(registry, current));
    }
  }

  return std::nullopt;
}

std::optional<SVGElement> FindElementById(std::string_view id, EntityHandle root) {
  if (id.empty() || !IsTraversableElement(*root.registry(), root.entity())) {
    return std::nullopt;
  }

  Registry& registry = *root.registry();
  SmallVector<Entity, 16> stack;
  stack.push_back(root.entity());
  while (!stack.empty()) {
    const Entity entity = stack[stack.size() - 1];
    stack.pop_back();

    if (const auto* idComponent = registry.try_get<components::IdComponent>(entity);
        idComponent != nullptr && idComponent->id() == id && HasElementType(registry, entity)) {
      return TraversalElement(EntityHandle(registry, entity));
    }

    const auto& tree = registry.get<donner::components::TreeComponent>(entity);
    for (Entity child = tree.lastChild(); child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).previousSibling()) {
      if (IsTraversableElement(registry, child)) {
        stack.push_back(child);
      }
    }
  }

  return std::nullopt;
}

std::optional<SVGElement> FindDescendantById(std::string_view id, EntityHandle root) {
  Registry& registry = *root.registry();
  for (Entity child = root.get<donner::components::TreeComponent>().firstChild();
       child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
    if (std::optional<SVGElement> found = FindElementById(id, EntityHandle(registry, child))) {
      return found;
    }
  }

  return std::nullopt;
}

}  // namespace donner::svg::details
