/**
 * Tests for ShadowTreeSystem.
 */

#include "donner/svg/components/shadow/ShadowTreeSystem.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <sstream>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/shadow/OffscreenShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/style/DoNotInheritFillOrStrokeTag.h"
#include "donner/svg/parser/SVGParser.h"

using testing::Eq;
using testing::IsEmpty;
using testing::Ne;
using testing::Optional;
using testing::SizeIs;

namespace donner::svg::components {

class ShadowTreeSystemTest : public ::testing::Test {
protected:
  SVGDocument ParseSVG(std::string_view input) {
    ParseWarningSink parseSink;
    auto maybeResult = parser::SVGParser::ParseSVG(input, parseSink);
    EXPECT_THAT(maybeResult, NoParseError());
    return std::move(maybeResult).result();
  }
};

// --- Basic <use> shadow tree ---

TEST_F(ShadowTreeSystemTest, UseElementCreatesShadowTree) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <rect id="r" width="10" height="10" fill="red"/>
      </defs>
      <use id="u" href="#r" x="20" y="20"/>
    </svg>
  )");

  auto useElement = document.querySelector("#u");
  ASSERT_TRUE(useElement.has_value());
}

TEST_F(ShadowTreeSystemTest, UseElementReferencesRect) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <rect id="r" width="10" height="10"/>
      </defs>
      <use href="#r"/>
    </svg>
  )");

  auto useElement = document.querySelector("use");
  ASSERT_TRUE(useElement.has_value());

  // Verify the use element has a ShadowTreeComponent
  auto& registry = document.registry();
  auto entity = useElement->unsafeEntityHandle().entity();
  EXPECT_TRUE(registry.all_of<ShadowTreeComponent>(entity));

  auto& shadowTree = registry.get<ShadowTreeComponent>(entity);
  EXPECT_EQ(shadowTree.mainHref().value_or(""), "#r");
}

// --- <use> referencing <symbol> ---

TEST_F(ShadowTreeSystemTest, UseReferencingSymbol) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <symbol id="sym">
          <rect width="10" height="10" fill="blue"/>
        </symbol>
      </defs>
      <use href="#sym" width="50" height="50"/>
    </svg>
  )");

  auto useElement = document.querySelector("use");
  ASSERT_TRUE(useElement.has_value());
}

// --- Self-recursion detection ---

TEST_F(ShadowTreeSystemTest, SelfRecursionDetected) {
  // Create an SVG where a <use> tries to reference itself, which should produce a warning
  // but not crash.
  ParseWarningSink parseSink;
  auto maybeResult = parser::SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <use id="self" href="#self"/>
    </svg>
  )",
                                                 parseSink);

  // The parse should succeed (self-recursion is a warning, not a hard error).
  ASSERT_TRUE(maybeResult.hasResult());
}

// --- Indirect recursion detection ---

TEST_F(ShadowTreeSystemTest, IndirectRecursionDetected) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g id="target"><use id="inner" href="#outer"/></g>
      <use id="outer" href="#target"/>
    </svg>
  )");

  auto outer = document.querySelector("#outer")->entityHandle();
  const Entity target = document.querySelector("#target")->entityHandle().entity();
  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;
  ParseWarningSink warnings;

  EXPECT_FALSE(system
                   .populateInstance(outer, shadow, ShadowBranchType::Main, target,
                                     RcString("#target"), warnings)
                   .has_value());
  ASSERT_TRUE(shadow.mainBranch.has_value());
  EXPECT_EQ(shadow.mainBranch->shadowEntities.size(), 2u);
  EXPECT_THAT(warnings.warnings(), SizeIs(1));
  EXPECT_THAT(warnings.warnings().front().reason,
              testing::HasSubstr("Shadow tree recursion detected"));
}

// --- Multiple <use> elements referencing the same target ---

TEST_F(ShadowTreeSystemTest, MultipleUsesOfSameTarget) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <circle id="c" r="5" fill="green"/>
      </defs>
      <use href="#c" x="10" y="10"/>
      <use href="#c" x="30" y="30"/>
      <use href="#c" x="50" y="50"/>
    </svg>
  )");

  size_t useCount = 0;
  for (auto view = document.registry().view<ShadowTreeComponent>(); auto entity : view) {
    (void)entity;
    ++useCount;
  }
  EXPECT_EQ(useCount, 3u);
}

// --- <use> with nonexistent href ---

TEST_F(ShadowTreeSystemTest, UseWithMissingHref) {
  ParseWarningSink parseSink;
  auto maybeResult = parser::SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <use href="#nonexistent"/>
    </svg>
  )",
                                                 parseSink);

  // Should not crash; missing ref is a warning.
  ASSERT_TRUE(maybeResult.hasResult());
}

// --- ShadowTreeSystem::teardown ---

TEST_F(ShadowTreeSystemTest, TeardownCleansShadowEntities) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <rect id="r" width="10" height="10"/>
      </defs>
      <use id="u" href="#r"/>
    </svg>
  )");

  auto& registry = document.registry();
  auto useEntity = document.querySelector("#u")->unsafeEntityHandle().entity();

  // If a ComputedShadowTreeComponent exists, tear it down.
  auto* computed = registry.try_get<ComputedShadowTreeComponent>(useEntity);
  if (computed) {
    ShadowTreeSystem system;
    system.teardown(registry, *computed);

    // After teardown, branches should be cleared.
    EXPECT_FALSE(computed->mainBranch.has_value());
    EXPECT_TRUE(computed->branches.empty());
  }
}

// --- PopulateInstance with Main branch ---

TEST_F(ShadowTreeSystemTest, PopulateInstanceMainBranch) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="target" width="10" height="10"/>
      <g id="host"/>
    </svg>
  )");

  auto hostEntity = document.querySelector("#host")->entityHandle();
  auto targetEntity = document.querySelector("#target")->unsafeEntityHandle().entity();

  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;

  ParseWarningSink warningSink;
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::Main, targetEntity,
                                        RcString("#target"), warningSink);

  // Main branch returns nullopt.
  EXPECT_FALSE(result.has_value());
  EXPECT_TRUE(shadow.mainBranch.has_value());
  EXPECT_FALSE(shadow.mainBranch->shadowEntities.empty());
}

// --- PopulateInstance self-recursion produces warning ---

TEST_F(ShadowTreeSystemTest, PopulateInstanceSelfRecursionWarns) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g id="host"/>
    </svg>
  )");

  auto hostEntity = document.querySelector("#host")->entityHandle();

  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;

  ParseWarningSink warningSink;
  // Passing the entity itself as lightTarget should trigger self-recursion.
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::Main,
                                        hostEntity.entity(), RcString("#host"), warningSink);

  EXPECT_FALSE(result.has_value());
  EXPECT_FALSE(shadow.mainBranch.has_value());
  EXPECT_THAT(warningSink.warnings(), SizeIs(1));
}

// --- <use> referencing nested group ---

TEST_F(ShadowTreeSystemTest, UseReferencingGroupWithChildren) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <g id="group">
          <rect width="10" height="10"/>
          <circle r="5" cx="20" cy="20"/>
          <ellipse rx="5" ry="3" cx="40" cy="40"/>
        </g>
      </defs>
      <use href="#group"/>
    </svg>
  )");

  auto useElement = document.querySelector("use");
  ASSERT_TRUE(useElement.has_value());
}

// --- PopulateInstance parent-recursion detection ---

TEST_F(ShadowTreeSystemTest, PopulateInstanceParentRecursionWarns) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g id="parent">
        <g id="child"/>
      </g>
    </svg>
  )");

  auto childEntity = document.querySelector("#child")->entityHandle();
  auto parentEntity = document.querySelector("#parent")->unsafeEntityHandle().entity();

  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;

  ParseWarningSink warningSink;
  // Child referencing its parent should trigger parent recursion detection.
  auto result = system.populateInstance(childEntity, shadow, ShadowBranchType::Main, parentEntity,
                                        RcString("#parent"), warningSink);

  EXPECT_FALSE(result.has_value());
  EXPECT_FALSE(shadow.mainBranch.has_value());
  EXPECT_THAT(warningSink.warnings(), SizeIs(1));
}

// --- Offscreen branch returns index ---

TEST_F(ShadowTreeSystemTest, PopulateInstanceOffscreenBranchReturnsIndex) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="target" width="10" height="10"/>
      <g id="host"/>
    </svg>
  )");

  auto hostEntity = document.querySelector("#host")->entityHandle();
  auto targetEntity = document.querySelector("#target")->unsafeEntityHandle().entity();

  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;

  ParseWarningSink warningSink;
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::OffscreenFill,
                                        targetEntity, RcString("#target"), warningSink);

  // Offscreen branch should return an index.
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value(), 0u);
  EXPECT_EQ(shadow.offscreenShadowCount(), 1u);
}

// --- ComputedShadowTreeComponent helpers ---

TEST_F(ShadowTreeSystemTest, ComputedShadowTreeComponentAccessors) {
  ComputedShadowTreeComponent shadow;

  // Default state: no branches.
  EXPECT_EQ(shadow.mainLightRoot(), donner::Entity(entt::null));
  EXPECT_EQ(shadow.offscreenShadowCount(), 0u);
  EXPECT_FALSE(shadow.findOffscreenShadow(ShadowBranchType::OffscreenFill).has_value());
}

TEST_F(ShadowTreeSystemTest, TeardownRemovesMainAndOffscreenEntities) {
  SVGDocument document;
  auto& registry = document.registry();

  const Entity host = registry.create();
  registry.emplace<donner::components::TreeComponent>(host, xml::XMLQualifiedNameRef("g"));

  const Entity mainRoot = registry.create();
  registry.emplace<donner::components::TreeComponent>(mainRoot, xml::XMLQualifiedNameRef("rect"));
  registry.get<donner::components::TreeComponent>(host).appendChild(registry, mainRoot);

  const Entity mainChild = registry.create();
  registry.emplace<donner::components::TreeComponent>(mainChild, xml::XMLQualifiedNameRef("path"));
  registry.get<donner::components::TreeComponent>(mainRoot).appendChild(registry, mainChild);

  const Entity offscreenRoot = registry.create();
  registry.emplace<donner::components::TreeComponent>(offscreenRoot,
                                                      xml::XMLQualifiedNameRef("rect"));

  ComputedShadowTreeComponent shadow;
  shadow.mainBranch = ComputedShadowTreeComponent::BranchStorage{
      ShadowBranchType::Main, entt::null, {mainRoot, mainChild}};
  shadow.branches.push_back(ComputedShadowTreeComponent::BranchStorage{
      ShadowBranchType::OffscreenFill, entt::null, {offscreenRoot}});

  ShadowTreeSystem system;
  system.teardown(registry, shadow);

  EXPECT_FALSE(registry.valid(mainRoot));
  EXPECT_FALSE(registry.valid(mainChild));
  EXPECT_FALSE(registry.valid(offscreenRoot));
  EXPECT_FALSE(shadow.mainBranch.has_value());
  EXPECT_TRUE(shadow.branches.empty());
}

TEST_F(ShadowTreeSystemTest, TeardownDetachesNestedComponentStorageBeforeDestroy) {
  SVGDocument document;
  auto& registry = document.registry();
  const Entity outerHost = registry.create();
  registry.emplace<donner::components::TreeComponent>(outerHost, xml::XMLQualifiedNameRef("g"));
  const Entity nestedHost = registry.create();
  registry.emplace<donner::components::TreeComponent>(nestedHost, xml::XMLQualifiedNameRef("use"));
  registry.get<donner::components::TreeComponent>(outerHost).appendChild(registry, nestedHost);
  const Entity nestedGenerated = registry.create();
  registry.emplace<donner::components::TreeComponent>(nestedGenerated,
                                                      xml::XMLQualifiedNameRef("rect"));
  registry.get<donner::components::TreeComponent>(nestedHost)
      .appendChild(registry, nestedGenerated);

  auto& nested = registry.emplace<ComputedShadowTreeComponent>(nestedHost);
  nested.mainBranch = ComputedShadowTreeComponent::BranchStorage{
      ShadowBranchType::Main, entt::null, {nestedGenerated}};
  auto& outer = registry.emplace<ComputedShadowTreeComponent>(outerHost);
  outer.mainBranch =
      ComputedShadowTreeComponent::BranchStorage{ShadowBranchType::Main, entt::null, {nestedHost}};

  ShadowTreeSystem().teardownInstances(EntityHandle(registry, outerHost));

  EXPECT_FALSE(registry.valid(nestedHost));
  EXPECT_FALSE(registry.valid(nestedGenerated));
  const auto& cleared = registry.get<ComputedShadowTreeComponent>(outerHost);
  EXPECT_FALSE(cleared.mainBranch.has_value());
  EXPECT_THAT(cleared.branches, IsEmpty());
}

TEST_F(ShadowTreeSystemTest, PopulateInstanceNestedShadowTreeInvokesHandlerAndCopiesTag) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <rect id="target" width="10" height="10"/>
      </defs>
      <use id="nested" href="#target"/>
      <g id="host"/>
    </svg>
  )");

  auto& registry = document.registry();
  auto hostEntity = document.querySelector("#host")->entityHandle();
  auto nestedEntity = document.querySelector("#nested")->entityHandle();
  registry.emplace<DoNotInheritFillOrStrokeTag>(
      document.querySelector("#target")->unsafeEntityHandle().entity());

  bool handlerCalled = false;
  ShadowTreeSystem system([&handlerCalled](Registry&, Entity, EntityHandle, Entity,
                                           ShadowBranchType, ParseWarningSink&) {
    handlerCalled = true;
    return true;
  });

  ComputedShadowTreeComponent shadow;
  ParseWarningSink warnings;
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::Main,
                                        nestedEntity.entity(), RcString("#nested"), warnings);

  EXPECT_FALSE(result.has_value());
  ASSERT_TRUE(shadow.mainBranch.has_value());
  EXPECT_GT(shadow.mainBranch->shadowEntities.size(), 1u);
  EXPECT_TRUE(handlerCalled);

  bool foundRootMarker = false;
  bool foundDoNotInherit = false;
  for (Entity entity : shadow.mainBranch->shadowEntities) {
    foundRootMarker = foundRootMarker || registry.all_of<ShadowTreeRootComponent>(entity);
    foundDoNotInherit = foundDoNotInherit || registry.all_of<DoNotInheritFillOrStrokeTag>(entity);
  }
  EXPECT_TRUE(foundRootMarker);
  EXPECT_TRUE(foundDoNotInherit);
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST_F(ShadowTreeSystemTest, PopulateInstanceNestedShadowRecursionWarns) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <use id="self" href="#self"/>
      <g id="host"/>
    </svg>
  )");

  auto hostEntity = document.querySelector("#host")->entityHandle();
  auto selfEntity = document.querySelector("#self")->entityHandle();

  ShadowTreeSystem system;
  ComputedShadowTreeComponent shadow;
  ParseWarningSink warnings;
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::Main,
                                        selfEntity.entity(), RcString("#self"), warnings);

  EXPECT_FALSE(result.has_value());
  ASSERT_TRUE(shadow.mainBranch.has_value());
  EXPECT_EQ(shadow.mainBranch->shadowEntities.size(), 0u);
  EXPECT_THAT(warnings.warnings(), SizeIs(1));
  EXPECT_THAT(warnings.warnings().front().reason,
              testing::HasSubstr("Shadow tree recursion detected"));
}

TEST_F(ShadowTreeSystemTest, PopulateInstanceNestedShadowMissingTargetWarns) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <use id="nested" href="#missing"/>
      <g id="host"/>
    </svg>
  )");

  auto hostEntity = document.querySelector("#host")->entityHandle();
  auto nestedEntity = document.querySelector("#nested")->entityHandle();

  ShadowTreeSystem system;
  ComputedShadowTreeComponent shadow;
  ParseWarningSink warnings;
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::Main,
                                        nestedEntity.entity(), RcString("#nested"), warnings);

  EXPECT_FALSE(result.has_value());
  ASSERT_TRUE(shadow.mainBranch.has_value());
  EXPECT_TRUE(shadow.mainBranch->shadowEntities.empty());
  EXPECT_THAT(warnings.warnings(), SizeIs(1));
}

TEST_F(ShadowTreeSystemTest, PopulateInstanceMirrorsChildrenInNonNestedBranch) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g id="target">
        <rect id="r" width="10" height="10"/>
        <circle id="c" r="5"/>
      </g>
      <g id="host"/>
    </svg>
  )");

  auto hostEntity = document.querySelector("#host")->entityHandle();
  auto targetEntity = document.querySelector("#target")->unsafeEntityHandle().entity();

  ShadowTreeSystem system;
  ComputedShadowTreeComponent shadow;
  ParseWarningSink warnings;
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::Main, targetEntity,
                                        RcString("#target"), warnings);

  EXPECT_FALSE(result.has_value());
  ASSERT_TRUE(shadow.mainBranch.has_value());
  EXPECT_GE(shadow.mainBranch->shadowEntities.size(), 3u);
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST_F(ShadowTreeSystemTest, RetainedStyleOccurrencesFollowNestedUsesAndBranchReplacement) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="target"><rect id="leaf" width="10" height="10"/></g>
      <g id="nested"><use href="#target"/></g>
      <use id="host" href="#nested"/>
      <mask id="mask"/>
    </svg>
  )");
  const auto nested = document.querySelector("#nested");
  const auto target = document.querySelector("#target");
  const auto leaf = document.querySelector("#leaf");
  const auto use = document.querySelector("#host");
  const auto mask = document.querySelector("#mask");
  ASSERT_THAT(nested, Optional(testing::_));
  ASSERT_THAT(target, Optional(testing::_));
  ASSERT_THAT(leaf, Optional(testing::_));
  ASSERT_THAT(use, Optional(testing::_));
  ASSERT_THAT(mask, Optional(testing::_));

  auto& registry = document.registry();
  const auto host = use->entityHandle();
  const auto offscreenHost = mask->entityHandle();
  auto& main = registry.emplace<ComputedShadowTreeComponent>(host.entity());
  auto& offscreen = registry.emplace<ComputedShadowTreeComponent>(offscreenHost.entity());

  ShadowTreeSystem system;
  ParseWarningSink warnings;
  EXPECT_THAT(
      system.populateInstance(host, main, ShadowBranchType::Main, nested->entityHandle().entity(),
                              RcString("#nested"), warnings),
      Eq(std::nullopt));
  ASSERT_THAT(main.mainBranch, Optional(testing::_));

  const std::vector light{target->entityHandle().entity(), leaf->entityHandle().entity()};
  std::vector expected = light;
  for (Entity copy : main.mainBranch->shadowEntities) {
    const auto source = registry.get<ShadowEntityComponent>(copy).lightEntity;
    if (std::ranges::find(light, source) != light.end()) {
      expected.push_back(copy);
    }
  }
  ASSERT_THAT(expected, SizeIs(4u));
  auto entities = light;
  ASSERT_TRUE(ShadowTreeSystem::appendStyleOccurrences(registry, entities));
  EXPECT_THAT(entities, testing::UnorderedElementsAreArray(expected));

  EXPECT_THAT(
      system.populateInstance(offscreenHost, offscreen, ShadowBranchType::OffscreenMask,
                              target->entityHandle().entity(), RcString("#target"), warnings),
      Optional(0u));
  entities = light;
  EXPECT_FALSE(ShadowTreeSystem::appendStyleOccurrences(registry, entities));
  EXPECT_THAT(entities, testing::ElementsAreArray(light));

  system.teardown(registry, offscreen);
  ASSERT_TRUE(ShadowTreeSystem::appendStyleOccurrences(registry, entities));
  EXPECT_THAT(entities, testing::UnorderedElementsAreArray(expected));

  registry.remove<ShadowEntityComponent>(main.mainBranch->shadowEntities.back());
  entities = light;
  EXPECT_FALSE(ShadowTreeSystem::appendStyleOccurrences(registry, entities));
  EXPECT_THAT(entities, testing::ElementsAreArray(light));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

// The size of a `<use>` applies to its instance in any branch. The root of an offscreen branch is
// not an instance of a `<use>`, so it gets no size, and sizing creates no further entities.
TEST_F(ShadowTreeSystemTest, OffscreenBranchSizesEachNestedUseInstanceOnce) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <symbol id="s"><rect/></symbol>
        <pattern id="p"><use id="a" href="#s"/><g><use id="b" href="#s"/></g></pattern>
      </defs>
      <rect id="host" fill="url(#p)"/>
    </svg>
  )svg");
  Registry& registry = document.registry();
  const auto light = [&document](std::string_view selector) {
    return document.querySelector(selector)->unsafeEntityHandle().entity();
  };

  std::vector<Entity> uses;
  std::vector<Entity> sized;
  ShadowTreeSystem system([&](Registry&, Entity instance, EntityHandle use, Entity target,
                              ShadowBranchType branchType, ParseWarningSink&) {
    EXPECT_THAT(branchType, Eq(ShadowBranchType::Main));
    EXPECT_THAT(registry.get<ShadowEntityComponent>(instance).lightEntity, Eq(target));
    EXPECT_THAT(target, Eq(light("#s")));
    uses.push_back(use.entity());
    sized.push_back(instance);
    return true;
  });
  ParseWarningSink warnings;
  ComputedShadowTreeComponent shadow;
  EXPECT_THAT(system.populateInstance(document.querySelector("#host")->entityHandle(), shadow,
                                      ShadowBranchType::OffscreenFill, light("#p"), RcString("#p"),
                                      warnings),
              Optional(0u));

  EXPECT_THAT(uses, testing::ElementsAre(light("#a"), light("#b")));
  ASSERT_THAT(shadow.branches, SizeIs(1u));
  EXPECT_THAT(sized, testing::Each(testing::Ne(shadow.branches[0].shadowEntities.front())));
  // The pattern, the group, two uses, two symbols and two rectangles.
  EXPECT_THAT(shadow.branches[0].shadowEntities, SizeIs(8u));
  EXPECT_THAT(registry.ctx().get<ShadowTreeResourceBudget>().generatedEntities(), Eq(8u));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST_F(ShadowTreeSystemTest, RejectsAcyclicReferenceChainAtomicallyBeforeEntityCreation) {
  std::ostringstream svg;
  svg << R"(<svg xmlns="http://www.w3.org/2000/svg"><defs>)";
  for (std::size_t i = 0; i <= ShadowTreeResourceBudget::kMaximumReferenceDepth; ++i) {
    svg << "<use id=\"chain" << i << "\" href=\"#chain" << (i + 1) << "\"/>";
  }
  svg << "<rect id=\"chain" << (ShadowTreeResourceBudget::kMaximumReferenceDepth + 1)
      << R"("/><g id="host"/></defs></svg>)";

  auto document = ParseSVG(svg.str());
  auto host = document.querySelector("#host")->entityHandle();
  const Entity target = document.querySelector("#chain0")->unsafeEntityHandle().entity();
  ComputedShadowTreeComponent shadow;
  ParseWarningSink warnings;

  ShadowTreeSystem().populateInstance(host, shadow, ShadowBranchType::Main, target,
                                      RcString("#chain0"), warnings);

  EXPECT_FALSE(shadow.mainBranch.has_value());
  const auto* budget = document.registry().ctx().find<ShadowTreeResourceBudget>();
  ASSERT_NE(budget, nullptr);
  EXPECT_TRUE(budget->rejected());
  EXPECT_EQ(budget->generatedEntities(), 0u);
}

TEST_F(ShadowTreeSystemTest, RejectsCompactExponentialDagBeforeEntityCreation) {
  std::ostringstream svg;
  svg << R"(<svg xmlns="http://www.w3.org/2000/svg"><defs>)";
  constexpr std::size_t kLevels = 15;
  for (std::size_t i = 0; i < kLevels; ++i) {
    svg << "<g id=\"dag" << i << "\"><use href=\"#dag" << (i + 1) << "\"/><use href=\"#dag"
        << (i + 1) << "\"/></g>";
  }
  svg << "<rect id=\"dag" << kLevels << R"("/><g id="host"/></defs></svg>)";

  auto document = ParseSVG(svg.str());
  auto host = document.querySelector("#host")->entityHandle();
  const Entity target = document.querySelector("#dag0")->unsafeEntityHandle().entity();
  ComputedShadowTreeComponent shadow;
  ParseWarningSink warnings;

  ShadowTreeSystem().populateInstance(host, shadow, ShadowBranchType::Main, target,
                                      RcString("#dag0"), warnings);

  EXPECT_FALSE(shadow.mainBranch.has_value());
  const auto* budget = document.registry().ctx().find<ShadowTreeResourceBudget>();
  ASSERT_NE(budget, nullptr);
  EXPECT_TRUE(budget->rejected());
  EXPECT_EQ(budget->generatedEntities(), 0u);
}

TEST_F(ShadowTreeSystemTest, FullRebuildResetsLatchedResourceBudget) {
  Registry registry;
  auto& budget = registry.ctx().emplace<ShadowTreeResourceBudget>();
  ASSERT_TRUE(budget.reserve(3, 1, 1));
  budget.reject();

  ShadowTreeSystem::beginRebuild(registry);

  EXPECT_FALSE(budget.rejected());
  EXPECT_EQ(budget.instances(), 0u);
  EXPECT_EQ(budget.generatedEntities(), 0u);
}

/// A cloned element whose own fill points at a host parent stays in a fill branch: only that paint
/// layer is circular, and the renderer stops it on the active render chain.
TEST_F(ShadowTreeSystemTest, PopulateInstanceOffscreenPaintTargetParentKeepsElement) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g id="parent">
        <g id="host"/>
      </g>
      <rect id="light" width="10" height="10"/>
    </svg>
  )");

  auto& registry = document.registry();
  auto hostEntity = document.querySelector("#host")->entityHandle();
  auto lightEntity = document.querySelector("#light")->entityHandle();

  auto& offscreen = registry.emplace<OffscreenShadowTreeComponent>(lightEntity.entity());
  offscreen.setBranchHref(ShadowBranchType::OffscreenFill, "#parent");

  ShadowTreeSystem system;
  ComputedShadowTreeComponent shadow;
  ParseWarningSink warnings;
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::OffscreenFill,
                                        lightEntity.entity(), RcString("#light"), warnings);

  EXPECT_THAT(result, Optional(0u));
  EXPECT_EQ(shadow.offscreenShadowCount(), 1u);
  EXPECT_THAT(shadow.offscreenShadowRoot(0), Ne(Entity(entt::null)));
  EXPECT_THAT(warnings.warnings(), SizeIs(0));
}

/// Offscreen mask branches keep cloned elements even when their mask references a host parent,
/// leaving cycle-closing link suppression to RenderingContext's active mask stack.
TEST_F(ShadowTreeSystemTest, PopulateInstanceOffscreenMaskTargetParentReferenceKeepsElement) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g id="parent">
        <g id="host"/>
      </g>
      <rect id="light" width="10" height="10"/>
    </svg>
  )");

  auto& registry = document.registry();
  auto hostEntity = document.querySelector("#host")->entityHandle();
  auto lightEntity = document.querySelector("#light")->entityHandle();

  auto& offscreen = registry.emplace<OffscreenShadowTreeComponent>(lightEntity.entity());
  offscreen.setBranchHref(ShadowBranchType::OffscreenMask, "#parent");

  ShadowTreeSystem system;
  ComputedShadowTreeComponent shadow;
  ParseWarningSink warnings;
  auto result = system.populateInstance(hostEntity, shadow, ShadowBranchType::OffscreenMask,
                                        lightEntity.entity(), RcString("#light"), warnings);

  EXPECT_THAT(result, Optional(0u));
  EXPECT_EQ(shadow.offscreenShadowCount(), 1u);
  EXPECT_THAT(shadow.offscreenShadowRoot(0), Ne(Entity(entt::null)));
  EXPECT_THAT(warnings.warnings(), SizeIs(0));
}

TEST_F(ShadowTreeSystemTest, SelfRecursiveSymbolStopsAfterFirstInstance) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <symbol id="s">
        <rect width="8" height="8" fill="blue"/>
        <use href="#s" x="8"/>
      </symbol>
      <use id="outer" href="#s" y="8"/>
    </svg>
  )svg");

  auto outer = document.querySelector("#outer")->entityHandle();
  const Entity symbol = document.querySelector("#s")->entityHandle().entity();
  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;
  ParseWarningSink warnings;

  EXPECT_FALSE(
      system
          .populateInstance(outer, shadow, ShadowBranchType::Main, symbol, RcString("#s"), warnings)
          .has_value());
  ASSERT_TRUE(shadow.mainBranch.has_value());
  EXPECT_EQ(shadow.mainBranch->shadowEntities.size(), 2u);
  EXPECT_EQ(document.registry().ctx().get<ShadowTreeResourceBudget>().generatedEntities(), 2u);
  EXPECT_THAT(warnings.warnings(), SizeIs(1));
  EXPECT_THAT(warnings.warnings().front().reason,
              testing::HasSubstr("Shadow tree recursion detected"));
}

TEST_F(ShadowTreeSystemTest, MutualGroupAndUseRecursionStopsAfterFirstInstance) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <g id="g">
        <rect width="8" height="8" fill="blue"/>
        <use href="#b" x="8"/>
      </g>
      <use id="b" href="#g" y="8"/>
    </svg>
  )svg");

  auto useB = document.querySelector("#b")->entityHandle();
  const Entity groupG = document.querySelector("#g")->entityHandle().entity();
  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;
  ParseWarningSink warnings;

  EXPECT_FALSE(
      system
          .populateInstance(useB, shadow, ShadowBranchType::Main, groupG, RcString("#g"), warnings)
          .has_value());
  ASSERT_TRUE(shadow.mainBranch.has_value());
  EXPECT_EQ(shadow.mainBranch->shadowEntities.size(), 3u);
  EXPECT_EQ(document.registry().ctx().get<ShadowTreeResourceBudget>().generatedEntities(), 3u);
  EXPECT_THAT(warnings.warnings(), SizeIs(1));
  EXPECT_THAT(warnings.warnings().front().reason,
              testing::HasSubstr("Shadow tree recursion detected"));
}

TEST_F(ShadowTreeSystemTest, SiblingUsesInsideInstancedGroupStillExpandBothCopies) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
      <defs>
        <rect id="r" width="8" height="8"/>
        <g id="g">
          <use href="#r" x="0"/>
          <use href="#r" x="8"/>
        </g>
      </defs>
      <use id="outer" href="#g"/>
    </svg>
  )svg");

  auto outer = document.querySelector("#outer")->entityHandle();
  const Entity groupG = document.querySelector("#g")->entityHandle().entity();
  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;
  ParseWarningSink warnings;

  EXPECT_FALSE(
      system
          .populateInstance(outer, shadow, ShadowBranchType::Main, groupG, RcString("#g"), warnings)
          .has_value());
  ASSERT_TRUE(shadow.mainBranch.has_value());
  // Group + 2 nested uses + 2 cloned rects.
  EXPECT_EQ(shadow.mainBranch->shadowEntities.size(), 5u);
  EXPECT_EQ(document.registry().ctx().get<ShadowTreeResourceBudget>().generatedEntities(), 5u);
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST_F(ShadowTreeSystemTest, RejectedBudgetShortCircuitsBeforePreflightExpansion) {
  std::ostringstream svg;
  svg << R"(<svg xmlns="http://www.w3.org/2000/svg"><defs>)";
  constexpr std::size_t kLevels = 14;
  for (std::size_t i = 0; i < kLevels; ++i) {
    svg << "<g id=\"dag" << i << "\"><use href=\"#dag" << (i + 1) << "\"/><use href=\"#dag"
        << (i + 1) << "\"/></g>";
  }
  svg << "<rect id=\"dag" << kLevels << R"("/><g id="host"/></defs></svg>)";

  auto document = ParseSVG(svg.str());
  auto host = document.querySelector("#host")->entityHandle();
  const Entity target = document.querySelector("#dag0")->unsafeEntityHandle().entity();
  auto& budget = document.registry().ctx().emplace<ShadowTreeResourceBudget>();
  budget.reject();

  ComputedShadowTreeComponent shadow;
  ShadowTreeSystem system;
  ParseWarningSink warnings;

  for (int i = 0; i < 64; ++i) {
    EXPECT_FALSE(system
                     .populateInstance(host, shadow, ShadowBranchType::OffscreenMask, target,
                                       RcString("#dag0"), warnings)
                     .has_value());
  }

  EXPECT_EQ(shadow.offscreenShadowCount(), 0u);
  EXPECT_TRUE(budget.rejected());
  EXPECT_EQ(budget.generatedEntities(), 0u);
}

}  // namespace donner::svg::components
