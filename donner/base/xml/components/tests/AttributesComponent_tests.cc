#include "donner/base/xml/components/AttributesComponent.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"

using testing::ElementsAre;

namespace donner::components {

using xml::XMLQualifiedNameRef;
using xml::components::XMLNamespaceContext;

TEST(AttributesComponent, HasAttribute) {
  Registry registry;
  Entity entity = registry.create();
  AttributesComponent& component = registry.emplace<AttributesComponent>(entity);

  EXPECT_FALSE(component.hasAttribute("test"));
  EXPECT_FALSE(component.hasAttribute(XMLQualifiedNameRef("namespace", "test")));

  component.setAttribute(registry, "test", "value");
  component.setAttribute(registry, XMLQualifiedNameRef("namespace", "test"), "value2");

  EXPECT_TRUE(component.hasAttribute("test"));
  EXPECT_TRUE(component.hasAttribute(XMLQualifiedNameRef("namespace", "test")));
}

TEST(AttributesComponent, GetAttribute) {
  Registry registry;
  registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity entity = registry.create();
  AttributesComponent& component = registry.emplace<AttributesComponent>(entity);

  EXPECT_FALSE(component.getAttribute("test").has_value());
  EXPECT_FALSE(component.getAttribute(XMLQualifiedNameRef("namespace", "test")).has_value());

  component.setAttribute(registry, "test", "value");
  component.setAttribute(registry, XMLQualifiedNameRef("namespace", "test"), "value2");

  EXPECT_EQ(component.getAttribute("test"), "value");
  EXPECT_EQ(component.getAttribute(XMLQualifiedNameRef("namespace", "test")), "value2");
}

TEST(AttributesComponent, Attributes) {
  Registry registry;
  registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity entity = registry.create();
  AttributesComponent& component = registry.emplace<AttributesComponent>(entity);

  EXPECT_TRUE(component.attributes().empty());

  component.setAttribute(registry, "test", "value");
  component.setAttribute(registry, XMLQualifiedNameRef("namespace", "test"), "value2");

  EXPECT_THAT(component.attributes(),
              ElementsAre(  //
                  "test",   //
                  XMLQualifiedNameRef("namespace", "test")));
}

TEST(AttributesComponent, FindMatchingAttributes) {
  Registry registry;
  registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity entity = registry.create();
  AttributesComponent& component = registry.emplace<AttributesComponent>(entity);

  EXPECT_TRUE(component.findMatchingAttributes("test").empty());

  component.setAttribute(registry, "test", "value");
  component.setAttribute(registry, XMLQualifiedNameRef("namespace", "test"), "value2");

  EXPECT_THAT(component.findMatchingAttributes("test"),  //
              ElementsAre("test"));
  EXPECT_THAT(component.findMatchingAttributes(XMLQualifiedNameRef("namespace", "test")),  //
              ElementsAre(                                                                 //
                  XMLQualifiedNameRef("namespace", "test")));
  EXPECT_THAT(component.findMatchingAttributes(XMLQualifiedNameRef("*", "test")),  //
              ElementsAre(                                                         //
                  "test",                                                          //
                  XMLQualifiedNameRef("namespace", "test")));
  EXPECT_THAT(component.findMatchingAttributes(XMLQualifiedNameRef("*", "no-match")),  //
              ElementsAre());
}

TEST(AttributesComponent, SetAttribute) {
  Registry registry;
  registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity entity = registry.create();
  AttributesComponent& component = registry.emplace<AttributesComponent>(entity);

  component.setAttribute(registry, "test", "value");
  component.setAttribute(registry, XMLQualifiedNameRef("namespace", "test"), "value2");

  EXPECT_EQ(component.getAttribute("test"), "value");
  EXPECT_EQ(component.getAttribute(XMLQualifiedNameRef("namespace", "test")), "value2");

  // Override an existing value.
  component.setAttribute(registry, "test", "value3");
  EXPECT_EQ(component.getAttribute("test"), "value3");
}

TEST(AttributesComponent, OverwriteKeepsNameIdentityAndOrder) {
  Registry registry;
  registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity entity = registry.create();
  AttributesComponent& component = registry.emplace<AttributesComponent>(entity);

  // Insert out of sorted order, so an overwrite that re-keyed the entry would be visible in the
  // reported order as well as in the values.
  component.setAttribute(registry, "width", "1");
  component.setAttribute(registry, XMLQualifiedNameRef("ns", "width"), "2");
  component.setAttribute(registry, "height", "3");

  const auto namesBefore = component.attributes();

  // Overwriting takes a separate path from first insertion; it must leave the stored name, the
  // reported order, and every other attribute untouched.
  component.setAttribute(registry, "width", "4");
  component.setAttribute(registry, XMLQualifiedNameRef("ns", "width"), "5");

  const auto namesAfter = component.attributes();
  ASSERT_EQ(namesBefore.size(), namesAfter.size());
  for (size_t i = 0; i < namesBefore.size(); ++i) {
    EXPECT_EQ(namesBefore[i], namesAfter[i]) << "at index " << i;
  }

  EXPECT_EQ(component.getAttribute("width"), "4");
  EXPECT_EQ(component.getAttribute(XMLQualifiedNameRef("ns", "width")), "5");
  EXPECT_EQ(component.getAttribute("height"), "3");

  // The overwritten attribute is still removable, which requires the name storage to still hold
  // the key the map entry points at.
  component.removeAttribute(registry, "width");
  EXPECT_FALSE(component.hasAttribute("width"));
  EXPECT_EQ(component.getAttribute(XMLQualifiedNameRef("ns", "width")), "5");
}

TEST(AttributesComponent, RemoveAttribute) {
  Registry registry;
  registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity entity = registry.create();
  AttributesComponent& component = registry.emplace<AttributesComponent>(entity);

  component.setAttribute(registry, "test", "value");
  component.setAttribute(registry, XMLQualifiedNameRef("namespace", "test"), "value2");

  component.removeAttribute(registry, "test");
  EXPECT_FALSE(component.hasAttribute("test"));

  component.removeAttribute(registry, XMLQualifiedNameRef("namespace", "test"));
  EXPECT_FALSE(component.hasAttribute(XMLQualifiedNameRef("namespace", "test")));
}

TEST(AttributesComponent, NamespaceOverride) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity entity = registry.create();
  AttributesComponent& component = registry.emplace<AttributesComponent>(entity);

  // No namespace URI is the default
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, entity, ""), testing::Eq(std::nullopt));

  component.setAttribute(registry, XMLQualifiedNameRef("", "xmlns"), "https://example.com");
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, entity, ""), "https://example.com");

  component.setAttribute(registry, XMLQualifiedNameRef("xmlns", "test"),
                         "https://example.com/test");
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, entity, "test"), "https://example.com/test");

  component.removeAttribute(registry, XMLQualifiedNameRef("", "xmlns"));
  EXPECT_FALSE(namespaceContext.getNamespaceUri(registry, entity, ""));

  // Previous namespace is still there
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, entity, "test"), "https://example.com/test");

  // Changing the attribute replaces the namespace
  component.setAttribute(registry, XMLQualifiedNameRef("xmlns", "test"), "https://example.com/2");
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, entity, "test"), "https://example.com/2");

  // Removing the attribute removes the namespace
  component.removeAttribute(registry, XMLQualifiedNameRef("xmlns", "test"));
  EXPECT_FALSE(namespaceContext.getNamespaceUri(registry, entity, "test"));
}

TEST(AttributesComponent, NamespaceInTree) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity parent = registry.create();
  AttributesComponent& parentAttributes = registry.emplace<AttributesComponent>(parent);

  Entity child = registry.create();
  AttributesComponent& childAttributes = registry.emplace<AttributesComponent>(child);

  // Link the two together
  {
    auto& parentTree = registry.emplace<TreeComponent>(parent, "parent");
    registry.emplace<TreeComponent>(child, "child");
    parentTree.appendChild(registry, child);
  }

  // Set the default namespace of the parent, query on the child
  parentAttributes.setAttribute(registry, XMLQualifiedNameRef("", "xmlns"), "https://example.com");
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, child, ""), "https://example.com");

  // Override on the child
  childAttributes.setAttribute(registry, XMLQualifiedNameRef("", "xmlns"),
                               "https://example.com/child");
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, child, ""), "https://example.com/child");

  // Remove the override
  childAttributes.removeAttribute(registry, XMLQualifiedNameRef("", "xmlns"));
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, child, ""), "https://example.com");

  // Destroy the entity and check the parent
  registry.destroy(child);
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, parent, ""), "https://example.com");
}

TEST(AttributesComponent, NamespaceEntityDelete) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity parent = registry.create();
  AttributesComponent& parentAttributes = registry.emplace<AttributesComponent>(parent);

  Entity child = registry.create();
  AttributesComponent& childAttributes = registry.emplace<AttributesComponent>(child);

  // Link the two together
  {
    auto& parentTree = registry.emplace<TreeComponent>(parent, "parent");
    registry.emplace<TreeComponent>(child, "child");
    parentTree.appendChild(registry, child);
  }

  // Override on the child
  childAttributes.setAttribute(registry, XMLQualifiedNameRef("", "xmlns"),
                               "https://example.com/child");
  EXPECT_TRUE(childAttributes.hasNamespaceOverrides());
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, child, ""), "https://example.com/child");
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, parent, ""), testing::Eq(std::nullopt));

  // Override on the parent
  parentAttributes.setAttribute(registry, XMLQualifiedNameRef("", "xmlns"), "https://example.com");
  EXPECT_TRUE(parentAttributes.hasNamespaceOverrides());

  // Destroy the entity and check the parent
  registry.destroy(child);
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, parent, ""), "https://example.com");
}

TEST(AttributesComponent, NamespaceAfterReparenting) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  const auto createNode = [&registry](const char* tagName) {
    const Entity entity = registry.create();
    registry.emplace<AttributesComponent>(entity);
    registry.emplace<TreeComponent>(entity, tagName);
    return entity;
  };

  const Entity firstParent = createNode("first");
  const Entity secondParent = createNode("second");
  const Entity child = createNode("child");
  const Entity grandchild = createNode("grandchild");

  registry.get<TreeComponent>(child).appendChild(registry, grandchild);
  registry.get<TreeComponent>(firstParent).appendChild(registry, child);

  registry.get<AttributesComponent>(firstParent)
      .setAttribute(registry, XMLQualifiedNameRef("", "xmlns"), "https://example.com/first");
  registry.get<AttributesComponent>(secondParent)
      .setAttribute(registry, XMLQualifiedNameRef("", "xmlns"), "https://example.com/second");

  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, child, ""), "https://example.com/first");
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, grandchild, ""),
            "https://example.com/first");

  // Moving the child moves the whole subtree into the second parent's namespace scope, so a
  // resolution cached under the first parent must not survive the move.
  registry.get<TreeComponent>(secondParent).appendChild(registry, child);
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, child, ""), "https://example.com/second");
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, grandchild, ""),
            "https://example.com/second");

  // Detaching leaves the subtree with no declaration in scope at all.
  registry.get<TreeComponent>(child).remove(registry);
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, child, ""), testing::Eq(std::nullopt));
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, grandchild, ""),
              testing::Eq(std::nullopt));
}

TEST(AttributesComponent, NamespaceOverrideCountedPerDeclarationNotPerWrite) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  Entity parent = registry.create();
  AttributesComponent& parentAttributes = registry.emplace<AttributesComponent>(parent);

  Entity child = registry.create();
  AttributesComponent& childAttributes = registry.emplace<AttributesComponent>(child);

  {
    auto& parentTree = registry.emplace<TreeComponent>(parent, "parent");
    registry.emplace<TreeComponent>(child, "child");
    parentTree.appendChild(registry, child);
  }

  parentAttributes.setAttribute(registry, XMLQualifiedNameRef("", "xmlns"),
                                "https://example.com/parent");

  // Writing the same declaration twice is still one declaration.
  childAttributes.setAttribute(registry, XMLQualifiedNameRef("", "xmlns"),
                               "https://example.com/child");
  childAttributes.setAttribute(registry, XMLQualifiedNameRef("", "xmlns"),
                               "https://example.com/child2");
  EXPECT_TRUE(childAttributes.hasNamespaceOverrides());
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, child, ""), "https://example.com/child2");

  // Removing it leaves the element with no declarations, so the parent's applies again.
  childAttributes.removeAttribute(registry, XMLQualifiedNameRef("", "xmlns"));
  EXPECT_FALSE(childAttributes.hasNamespaceOverrides());
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, child, ""), "https://example.com/parent");
}

TEST(AttributesComponent, NamespaceAfterInsertBefore) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  const auto createNode = [&registry](const char* tagName) {
    const Entity entity = registry.create();
    registry.emplace<AttributesComponent>(entity);
    registry.emplace<TreeComponent>(entity, tagName);
    return entity;
  };

  const Entity firstParent = createNode("first");
  const Entity secondParent = createNode("second");
  const Entity moved = createNode("moved");
  const Entity reference = createNode("reference");

  registry.get<TreeComponent>(firstParent).appendChild(registry, moved);
  registry.get<TreeComponent>(secondParent).appendChild(registry, reference);

  registry.get<AttributesComponent>(firstParent)
      .setAttribute(registry, XMLQualifiedNameRef("", "xmlns"), "https://example.com/first");
  registry.get<AttributesComponent>(secondParent)
      .setAttribute(registry, XMLQualifiedNameRef("", "xmlns"), "https://example.com/second");

  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, moved, ""), "https://example.com/first");

  registry.get<TreeComponent>(secondParent).insertBefore(registry, moved, reference);
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, moved, ""), "https://example.com/second");
}

TEST(AttributesComponent, NamespaceCacheSurvivesUnrelatedTreeChange) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  const auto createNode = [&registry](const char* tagName) {
    const Entity entity = registry.create();
    registry.emplace<AttributesComponent>(entity);
    registry.emplace<TreeComponent>(entity, tagName);
    return entity;
  };

  const Entity root = createNode("root");
  const Entity keptBranch = createNode("kept");
  const Entity keptLeaf = createNode("keptLeaf");
  const Entity movedBranch = createNode("moved");
  const Entity otherParent = createNode("other");

  registry.get<TreeComponent>(root).appendChild(registry, keptBranch);
  registry.get<TreeComponent>(keptBranch).appendChild(registry, keptLeaf);
  registry.get<TreeComponent>(root).appendChild(registry, movedBranch);

  registry.get<AttributesComponent>(root).setAttribute(registry, XMLQualifiedNameRef("", "xmlns"),
                                                       "https://example.com/root");

  // Warm the cache for the branch that is about to be left alone.
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, keptLeaf, ""), "https://example.com/root");
  const std::uint64_t warmed = namespaceContext.scopeResolutionCountForTesting();
  EXPECT_GT(warmed, 0u);

  // A cached lookup must not recompute anything.
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, keptLeaf, ""), "https://example.com/root");
  EXPECT_EQ(namespaceContext.scopeResolutionCountForTesting(), warmed);

  // Moving an unrelated sibling must not throw away the cached branch. Blanket invalidation
  // would still answer correctly here, but it would recompute, which is what costs parse time
  // when a document has a text node between every element.
  registry.get<TreeComponent>(otherParent).appendChild(registry, movedBranch);
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, keptLeaf, ""), "https://example.com/root");
  EXPECT_EQ(namespaceContext.scopeResolutionCountForTesting(), warmed);

  // The moved subtree itself does have to be recomputed.
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, movedBranch, ""),
              testing::Eq(std::nullopt));
  EXPECT_GT(namespaceContext.scopeResolutionCountForTesting(), warmed);
}

TEST(AttributesComponent, NamespaceScopeCacheRejectsAggregateBindingAmplification) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry, 3);

  const auto createNode = [&registry](const char* tagName) {
    const Entity entity = registry.create();
    registry.emplace<AttributesComponent>(entity);
    registry.emplace<TreeComponent>(entity, tagName);
    return entity;
  };

  const Entity root = createNode("root");
  const Entity child = createNode("child");
  const Entity grandchild = createNode("grandchild");
  registry.get<TreeComponent>(root).appendChild(registry, child);
  registry.get<TreeComponent>(child).appendChild(registry, grandchild);

  registry.get<AttributesComponent>(root).setAttribute(
      registry, XMLQualifiedNameRef("xmlns", "one"), "https://example.com/one");
  registry.get<AttributesComponent>(child).setAttribute(
      registry, XMLQualifiedNameRef("xmlns", "two"), "https://example.com/two");
  registry.get<AttributesComponent>(grandchild)
      .setAttribute(registry, XMLQualifiedNameRef("xmlns", "three"), "https://example.com/three");

  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, grandchild, "three"),
            "https://example.com/three");
  EXPECT_TRUE(namespaceContext.scopeCacheRejectedForTesting());
  EXPECT_EQ(namespaceContext.cachedScopeBindingsForTesting(), 0u);

  // Once admission is closed, direct bounded ancestor resolution must retain normal shadowing
  // semantics instead of treating every prefix as absent.
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, grandchild, "two"),
            "https://example.com/two");
  EXPECT_EQ(namespaceContext.getNamespaceUri(registry, grandchild, "one"),
            "https://example.com/one");
}

TEST(AttributesComponent, NamespaceScopeRemovalUpdatesBindingsWithoutScanningCache) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  const auto createElement = [&registry](const char* tagName) {
    const Entity entity = registry.create();
    registry.emplace<AttributesComponent>(entity);
    registry.emplace<TreeComponent>(entity, tagName);
    return entity;
  };
  const auto createTextLikeNode = [&registry]() {
    const Entity entity = registry.create();
    registry.emplace<TreeComponent>(entity, "");
    return entity;
  };

  const Entity root = createElement("root");
  registry.get<AttributesComponent>(root).setAttribute(registry, XMLQualifiedNameRef("", "xmlns"),
                                                       "https://example.com/root");

  constexpr int kSiblingCount = 600;
  std::vector<Entity> siblings;
  std::vector<Entity> textNodes;
  siblings.reserve(kSiblingCount);
  textNodes.reserve(kSiblingCount);
  for (int i = 0; i < kSiblingCount; ++i) {
    const Entity sibling = createElement("item");
    const Entity text = createTextLikeNode();
    registry.get<TreeComponent>(sibling).appendChild(registry, text);
    registry.get<TreeComponent>(root).appendChild(registry, sibling);
    siblings.push_back(sibling);
    textNodes.push_back(text);
  }

  const Entity declaredBranch = createElement("branch");
  registry.get<AttributesComponent>(declaredBranch)
      .setAttribute(registry, XMLQualifiedNameRef("xmlns", "ext"), "https://example.com/ext");
  const Entity branchChildA = createElement("childA");
  const Entity branchChildB = createElement("childB");
  registry.get<TreeComponent>(declaredBranch).appendChild(registry, branchChildA);
  registry.get<TreeComponent>(declaredBranch).appendChild(registry, branchChildB);
  registry.get<TreeComponent>(root).appendChild(registry, declaredBranch);

  // Warm the namespace scope cache across all siblings and the multi-entity declared branch.
  for (const Entity sibling : siblings) {
    EXPECT_THAT(namespaceContext.getNamespaceUri(registry, sibling, ""),
                testing::Optional(testing::Eq("https://example.com/root")));
  }
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, branchChildA, "ext"),
              testing::Optional(testing::Eq("https://example.com/ext")));
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, branchChildB, ""),
              testing::Optional(testing::Eq("https://example.com/root")));
  EXPECT_EQ(namespaceContext.cachedScopeBindingsForTesting(), 3u);

  const std::uint64_t resolutionsAfterWarm = namespaceContext.scopeResolutionCountForTesting();
  const std::uint64_t workBeforeRemovals = namespaceContext.scopeMaintenanceWorkForTesting();

  // Detaching one child that shares `declaredBranch`'s scope keeps the shared scope's bindings.
  registry.get<TreeComponent>(branchChildA).remove(registry);
  EXPECT_EQ(namespaceContext.cachedScopeBindingsForTesting(), 3u);

  // Detaching `declaredBranch` evicts both remaining holders (`declaredBranch` and `branchChildB`),
  // dropping its 2 bindings while keeping `root`'s 1 binding cached for the 600 siblings.
  registry.get<TreeComponent>(declaredBranch).remove(registry);
  EXPECT_EQ(namespaceContext.cachedScopeBindingsForTesting(), 1u);

  // Remove 200 uncached text-like children and destroy 200 cached non-declaring sibling elements.
  constexpr int kRemovedCount = 200;
  for (int i = 0; i < kRemovedCount; ++i) {
    registry.get<TreeComponent>(textNodes[i]).remove(registry);
    registry.destroy(textNodes[i]);
  }
  for (int i = 0; i < kRemovedCount; ++i) {
    registry.get<TreeComponent>(siblings[i]).remove(registry);
    registry.destroy(siblings[i]);
  }

  constexpr int kTotalRemovalOperations = 3 + 2 * kRemovedCount;
  const double workPerOperation =
      static_cast<double>(namespaceContext.scopeMaintenanceWorkForTesting() - workBeforeRemovals) /
      static_cast<double>(kTotalRemovalOperations);
  RecordProperty("workPerOperation", std::to_string(workPerOperation));
  EXPECT_THAT(workPerOperation, testing::Le(8.0));
  EXPECT_EQ(namespaceContext.cachedScopeBindingsForTesting(), 1u);

  // Surviving siblings remain warm in the cache without recomputation.
  for (int i = kRemovedCount; i < kSiblingCount; ++i) {
    EXPECT_THAT(namespaceContext.getNamespaceUri(registry, siblings[i], ""),
                testing::Optional(testing::Eq("https://example.com/root")));
  }
  EXPECT_EQ(namespaceContext.scopeResolutionCountForTesting(), resolutionsAfterWarm);

  // The detached branch no longer inherits `root`'s default namespace, while retaining its own
  // `xmlns:ext` declaration.
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, branchChildB, ""),
              testing::Eq(std::nullopt));
  EXPECT_THAT(namespaceContext.getNamespaceUri(registry, branchChildB, "ext"),
              testing::Optional(testing::Eq("https://example.com/ext")));
}

namespace {

struct NamespaceDestructionProbeRatios {
  double scopeLookupProbesPerElement = 0;
  double leafDestroyWorkPerElement = 0;
  double declaringDestroyWorkPerElement = 0;
};

std::ostream& operator<<(std::ostream& os, const NamespaceDestructionProbeRatios& ratios) {
  return os << "{scopeLookupProbesPerElement=" << ratios.scopeLookupProbesPerElement
            << ", leafDestroyWorkPerElement=" << ratios.leafDestroyWorkPerElement
            << ", declaringDestroyWorkPerElement=" << ratios.declaringDestroyWorkPerElement << "}";
}

NamespaceDestructionProbeRatios MeasureNamespaceDestructionProbes(int elementCount) {
  Registry registry;
  auto& namespaceContext = registry.ctx().emplace<XMLNamespaceContext>(registry);

  const auto createElement = [&registry](const char* tagName) {
    const Entity entity = registry.create();
    registry.emplace<AttributesComponent>(entity);
    registry.emplace<TreeComponent>(entity, tagName);
    return entity;
  };

  const Entity root = createElement("root");
  registry.get<AttributesComponent>(root).setAttribute(registry, XMLQualifiedNameRef("", "xmlns"),
                                                       "https://example.com/root");

  std::vector<Entity> branches;
  std::vector<Entity> leaves;
  branches.reserve(static_cast<std::size_t>(elementCount));
  leaves.reserve(static_cast<std::size_t>(elementCount));
  for (int i = 0; i < elementCount; ++i) {
    const Entity branch = createElement("branch");
    const std::string uri = "https://example.com/ext/" + std::to_string(i);
    registry.get<AttributesComponent>(branch).setAttribute(
        registry, XMLQualifiedNameRef("xmlns", "ext"), RcString(uri));
    const Entity leaf = createElement("leaf");
    registry.get<TreeComponent>(branch).appendChild(registry, leaf);
    registry.get<TreeComponent>(root).appendChild(registry, branch);
    branches.push_back(branch);
    leaves.push_back(leaf);
  }

  const std::uint64_t probesBeforeWarm = namespaceContext.scopeCacheProbesForTesting();
  for (int i = 0; i < elementCount; ++i) {
    const std::string expectedUri = "https://example.com/ext/" + std::to_string(i);
    EXPECT_THAT(namespaceContext.getNamespaceUri(registry, leaves[i], "ext"),
                testing::Optional(testing::Eq(expectedUri)));
  }
  const std::uint64_t warmLookupProbes =
      namespaceContext.scopeCacheProbesForTesting() - probesBeforeWarm;

  const std::uint64_t workBeforeLeafDestroy = namespaceContext.scopeMaintenanceWorkForTesting();
  for (const Entity leaf : leaves) {
    registry.get<TreeComponent>(leaf).remove(registry);
    registry.destroy(leaf);
  }
  const std::uint64_t leafDestroyWork =
      namespaceContext.scopeMaintenanceWorkForTesting() - workBeforeLeafDestroy;

  const std::uint64_t workBeforeBranchDestroy = namespaceContext.scopeMaintenanceWorkForTesting();
  for (const Entity branch : branches) {
    registry.get<TreeComponent>(branch).remove(registry);
    registry.destroy(branch);
  }
  const std::uint64_t branchDestroyWork =
      namespaceContext.scopeMaintenanceWorkForTesting() - workBeforeBranchDestroy;
  EXPECT_EQ(namespaceContext.cachedScopeBindingsForTesting(), 0u);

  const double count = static_cast<double>(elementCount);
  return {
      .scopeLookupProbesPerElement = static_cast<double>(warmLookupProbes) / count,
      .leafDestroyWorkPerElement = static_cast<double>(leafDestroyWork) / count,
      .declaringDestroyWorkPerElement = static_cast<double>(branchDestroyWork) / count,
  };
}

}  // namespace

TEST(AttributesComponent, NamespaceEntityDestructionWorkDoesNotGrowWithElementCount) {
  constexpr double kMaximumWorkPerElement = 8.0;
  for (const int elementCount : {500, 2000}) {
    SCOPED_TRACE(testing::Message() << elementCount << " distinct namespace branches");
    const NamespaceDestructionProbeRatios ratios = MeasureNamespaceDestructionProbes(elementCount);
    const std::string prefix = "ns_" + std::to_string(elementCount) + "_";
    RecordProperty(prefix + "scopeLookupProbesPerElement",
                   std::to_string(ratios.scopeLookupProbesPerElement));
    RecordProperty(prefix + "leafDestroyWorkPerElement",
                   std::to_string(ratios.leafDestroyWorkPerElement));
    RecordProperty(prefix + "declaringDestroyWorkPerElement",
                   std::to_string(ratios.declaringDestroyWorkPerElement));
    EXPECT_THAT(ratios,
                testing::AllOf(
                    testing::Field("scopeLookupProbesPerElement",
                                   &NamespaceDestructionProbeRatios::scopeLookupProbesPerElement,
                                   testing::Le(kMaximumWorkPerElement)),
                    testing::Field("leafDestroyWorkPerElement",
                                   &NamespaceDestructionProbeRatios::leafDestroyWorkPerElement,
                                   testing::Le(kMaximumWorkPerElement)),
                    testing::Field("declaringDestroyWorkPerElement",
                                   &NamespaceDestructionProbeRatios::declaringDestroyWorkPerElement,
                                   testing::Le(kMaximumWorkPerElement))));
  }
}

}  // namespace donner::components
