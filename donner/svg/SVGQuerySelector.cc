#include "donner/svg/SVGQuerySelector.h"

#include "donner/base/SmallVector.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/css/selectors/SelectorMatchOptions.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"

namespace donner::svg::details {
namespace {

class TraversalElement : public SVGElement {
public:
  explicit TraversalElement(EntityHandle handle) : SVGElement(handle) {}
};

/// Whether \p entity is an element that light-tree traversal visits. Shadow tree roots are
/// excluded; the shadow-root check is defense in depth, since real shadow entities have no element
/// type.
bool IsTraversableElement(Registry& registry, Entity entity) {
  return entity != entt::null && registry.valid(entity) &&
         registry.all_of<components::ElementTypeComponent>(entity) &&
         !registry.all_of<components::ShadowTreeRootComponent>(entity);
}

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
 * Call \p visit for each descendant of \p root that matches \p selector, in document order,
 * until it returns \ref VisitResult::Stop. `:scope` is bound to \p root, and one traversal
 * budget is shared across every candidate.
 *
 * @return false if the traversal budget was exhausted before the search finished.
 */
template <typename Visitor>
bool VisitMatchingDescendants(const css::Selector& selector, EntityHandle root,
                              css::SelectorTraversalBudget& traversalBudget, Visitor&& visit) {
  css::SelectorMatchOptions<SVGElement> options;
  TraversalElement scope(root);
  options.scopeElement = &scope;
  options.traversalBudget = &traversalBudget;

  Registry& registry = *root.registry();
  SmallVector<Entity, 16> stack;
  if (!PushTraversalChildrenReverse(root, stack, traversalBudget)) {
    return false;
  }
  while (!stack.empty()) {
    EntityHandle childHandle(registry, stack[stack.size() - 1]);
    stack.pop_back();

    TraversalElement childElement(childHandle);
    const SVGElement& childElementBase = childElement;
    const css::SelectorMatchResult result = selector.matches(childElementBase, options);
    if (traversalBudget.rejected()) {
      return false;
    }
    if (result.matched && visit(childElementBase) == VisitResult::Stop) {
      return true;
    }

    if (!PushTraversalChildrenReverse(childHandle, stack, traversalBudget)) {
      return false;
    }
  }

  return true;
}

}  // namespace

std::optional<SVGElement> QuerySelectorSearch(const css::Selector& selector, EntityHandle root) {
  css::SelectorTraversalBudget traversalBudget;
  return QuerySelectorSearch(selector, root, traversalBudget);
}

std::optional<SVGElement> QuerySelectorSearch(const css::Selector& selector, EntityHandle root,
                                              css::SelectorTraversalBudget& traversalBudget) {
  std::optional<SVGElement> found;
  VisitMatchingDescendants(selector, root, traversalBudget, [&found](const SVGElement& element) {
    found = element;
    return VisitResult::Stop;
  });
  return found;
}

std::vector<SVGElement> QuerySelectorAllSearch(const css::Selector& selector, EntityHandle root) {
  css::SelectorTraversalBudget traversalBudget;
  return QuerySelectorAllSearch(selector, root, traversalBudget);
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

bool MatchesSelector(const css::Selector& selector, EntityHandle element) {
  css::SelectorTraversalBudget traversalBudget;
  return MatchesSelector(selector, element, traversalBudget);
}

bool MatchesSelector(const css::Selector& selector, EntityHandle element,
                     css::SelectorTraversalBudget& traversalBudget) {
  css::SelectorMatchOptions<SVGElement> options;
  TraversalElement scope(element);
  options.scopeElement = &scope;
  options.traversalBudget = &traversalBudget;
  // The element is both the candidate and the scoping root, so a subject `:scope` matches it.
  options.allowScopeOnlyMatch = true;

  const SVGElement& target = scope;
  const css::SelectorMatchResult result = selector.matches(target, options);
  return result.matched && !traversalBudget.rejected();
}

std::optional<SVGElement> ClosestSearch(const css::Selector& selector, EntityHandle element) {
  css::SelectorTraversalBudget traversalBudget;
  return ClosestSearch(selector, element, traversalBudget);
}

std::optional<SVGElement> ClosestSearch(const css::Selector& selector, EntityHandle element,
                                        css::SelectorTraversalBudget& traversalBudget) {
  css::SelectorMatchOptions<SVGElement> options;
  TraversalElement scope(element);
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

    TraversalElement candidate(EntityHandle(registry, current));
    const SVGElement& candidateBase = candidate;
    const css::SelectorMatchResult result = selector.matches(candidateBase, options);
    if (traversalBudget.rejected()) {
      return std::nullopt;
    }
    if (result.matched) {
      return candidate;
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
        idComponent != nullptr && idComponent->id() == id) {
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
