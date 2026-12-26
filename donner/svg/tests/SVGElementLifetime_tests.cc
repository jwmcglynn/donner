#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLWriter.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/components/GeometryPreparationResourceBudget.h"
#include "donner/svg/components/NodeLifetimeCollector.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::svg {
namespace {

using components::NodeLifetimeComponent;
using testing::ElementsAre;
using testing::Eq;
using testing::IsEmpty;
using testing::Ne;
using testing::SizeIs;

bool DetachedQueueContains(const SVGDocument& document, Entity entity) {
  const auto& roots = document.handle()->detachedNodeState().detachedRoots;
  return std::find(roots.begin(), roots.end(), entity) != roots.end();
}

const NodeLifetimeComponent& LifetimeOf(const SVGElement& element) {
  return element.entityHandle().get<NodeLifetimeComponent>();
}

TEST(DocumentStateTests, DetachedNodeStateQueuesUniqueNonNullRoots) {
  Registry registry;
  const Entity first = registry.create();
  const Entity second = registry.create();

  DetachedNodeState state;
  state.queueDetachedRoot(entt::null);
  EXPECT_TRUE(state.detachedRoots.empty());

  state.queueDetachedRoot(first);
  state.queueDetachedRoot(first);
  state.queueDetachedRoot(second);
  ASSERT_EQ(state.detachedRoots.size(), 2u);
  EXPECT_EQ(state.detachedRoots[0], first);
  EXPECT_EQ(state.detachedRoots[1], second);

  state.removeDetachedRoot(entt::null);
  ASSERT_EQ(state.detachedRoots.size(), 2u);

  state.removeDetachedRoot(first);
  ASSERT_EQ(state.detachedRoots.size(), 1u);
  EXPECT_EQ(state.detachedRoots[0], second);

  state.removeDetachedRoot(first);
  ASSERT_EQ(state.detachedRoots.size(), 1u);
  EXPECT_EQ(state.detachedRoots[0], second);
}

TEST(DocumentStateTests, DetachedNodeDiagnosticsReflectPublicState) {
  Registry registry;
  const Entity queued = registry.create();
  const Entity collected = registry.create();
  const Entity retainedByHandle = registry.create();
  const Entity retainedByEpoch = registry.create();

  DetachedNodeState state;
  state.detachedRoots.push_back(queued);
  state.lastCollectedRoots.push_back(collected);
  state.lastRetainedByPublicHandles.push_back(retainedByHandle);
  state.lastRetainedBySnapshotOrObserverEpochs.push_back(retainedByEpoch);
  state.maxRetainedSnapshotOrObserverEpoch = 7;
  state.isCollecting = true;

  const DetachedNodeDiagnostics diagnostics = state.diagnostics();
  EXPECT_EQ(diagnostics.queuedDetachedRoots, 1u);
  EXPECT_EQ(diagnostics.retainedByPublicHandlesInLastPass, 1u);
  EXPECT_EQ(diagnostics.retainedBySnapshotOrObserverEpochs, 1u);
  EXPECT_EQ(diagnostics.maxRetainedSnapshotOrObserverEpoch, 7u);
  EXPECT_EQ(diagnostics.collectedInLastPass, 1u);
  EXPECT_TRUE(diagnostics.isCollecting);
}

TEST(DocumentStateTests, DetachedNodeCollectionDeferralMoveTransfersOwnership) {
  DocumentState state;

  {
    DetachedNodeCollectionDeferral deferral = state.deferDetachedNodeCollection();
    EXPECT_TRUE(state.hasActiveDetachedNodeCollectionDeferral());
    EXPECT_EQ(deferral.epoch(), 1u);

    DetachedNodeCollectionDeferral moved(std::move(deferral));
    EXPECT_TRUE(state.hasActiveDetachedNodeCollectionDeferral());
    EXPECT_EQ(moved.epoch(), 1u);
  }

  EXPECT_FALSE(state.hasActiveDetachedNodeCollectionDeferral());
  EXPECT_EQ(state.activeDetachedNodeCollectionEpoch(), 1u);
}

TEST(DocumentStateTests, MutationBatchCoalescesNestedRevisionBumps) {
  DocumentState state;

  {
    DocumentMutationBatch outer(state);
    state.bumpMutationRevision();
    {
      DocumentMutationBatch inner(state);
      state.bumpMutationRevision();
    }
    EXPECT_EQ(state.revision(), 0u);
  }

  EXPECT_EQ(state.revision(), 1u);
  DocumentMutationLogSnapshot snapshot = state.mutationRecordsSince(0);
  ASSERT_EQ(snapshot.records.size(), 1u);
  EXPECT_EQ(snapshot.records[0].sequence, 1u);
  EXPECT_EQ(snapshot.records[0].revision, 1u);
  EXPECT_EQ(snapshot.latestSequence, 1u);
  EXPECT_FALSE(snapshot.missedRecords);

  { DocumentMutationBatch autoCommit(state, /* commitOnScopeExit */ true); }

  EXPECT_EQ(state.revision(), 2u);
  snapshot = state.mutationRecordsSince(1);
  ASSERT_EQ(snapshot.records.size(), 1u);
  EXPECT_EQ(snapshot.records[0].sequence, 2u);
  EXPECT_EQ(snapshot.records[0].revision, 2u);

  for (int i = 0; i < 4097; ++i) {
    state.bumpMutationRevision();
  }

  snapshot = state.mutationRecordsSince(0);
  EXPECT_EQ(snapshot.latestSequence, 4099u);
  EXPECT_TRUE(snapshot.missedRecords);
  EXPECT_EQ(snapshot.records.size(), 4096u);
}

TEST(SVGElementLifetimeTests, CopiesAndMovesTrackExternalReferences) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  EXPECT_EQ(LifetimeOf(rect).externalRefCount(), 1u);

  {
    SVGElement copy = rect;
    EXPECT_EQ(LifetimeOf(rect).externalRefCount(), 2u);

    {
      SVGElement moved = std::move(copy);
      EXPECT_EQ(LifetimeOf(rect).externalRefCount(), 2u);
      EXPECT_EQ(moved, rect);
    }

    EXPECT_EQ(LifetimeOf(rect).externalRefCount(), 1u);
  }

  EXPECT_EQ(LifetimeOf(rect).externalRefCount(), 1u);
}

TEST(SVGElementLifetimeTests, AssignmentReleasesPreviousReference) {
  SVGDocument document;
  SVGRectElement first = SVGRectElement::Create(document);
  SVGRectElement second = SVGRectElement::Create(document);
  EXPECT_EQ(LifetimeOf(first).externalRefCount(), 1u);
  EXPECT_EQ(LifetimeOf(second).externalRefCount(), 1u);

  SVGElement assigned = first;
  EXPECT_EQ(LifetimeOf(first).externalRefCount(), 2u);
  EXPECT_EQ(LifetimeOf(second).externalRefCount(), 1u);

  assigned = second;

  EXPECT_EQ(LifetimeOf(first).externalRefCount(), 1u);
  EXPECT_EQ(LifetimeOf(second).externalRefCount(), 2u);
}

TEST(SVGElementLifetimeTests, HeldElementKeepsDocumentStorageAlive) {
  std::optional<SVGRectElement> retained;

  {
    SVGDocument document;
    retained.emplace(SVGRectElement::Create(document));
    EXPECT_EQ(LifetimeOf(*retained).externalRefCount(), 1u);
  }

  ASSERT_TRUE(retained.has_value());
  EXPECT_TRUE(retained->entityHandle().valid());
  EXPECT_EQ(LifetimeOf(*retained).externalRefCount(), 1u);
}

TEST(SVGElementLifetimeTests, DetachedElementStillTracksExternalReferences) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  SVGRectElement rect = SVGRectElement::Create(document);
  root.appendChild(rect);

  root.removeChild(rect);

  EXPECT_FALSE(LifetimeOf(rect).isAttached());
  EXPECT_EQ(LifetimeOf(rect).externalRefCount(), 1u);
  rect.setAttribute("data-state", "detached");
  EXPECT_TRUE(rect.hasAttribute("data-state"));

  {
    SVGElement copy = rect;
    EXPECT_EQ(LifetimeOf(rect).externalRefCount(), 2u);
  }

  EXPECT_EQ(LifetimeOf(rect).externalRefCount(), 1u);
}

TEST(SVGElementLifetimeTests, DetachedElementCollectedAfterLastHandleIsReleased) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  std::optional<SVGRectElement> rect;
  rect.emplace(SVGRectElement::Create(document));
  const Entity rectEntity = rect->unsafeEntityHandle().entity();
  root.appendChild(*rect);

  root.removeChild(*rect);

  EXPECT_TRUE(document.registry().valid(rectEntity));

  rect.reset();

  EXPECT_FALSE(document.registry().valid(rectEntity));
}

TEST(SVGElementLifetimeTests, DetachedPayloadAndGeometryStayChargedUntilEntityDestruction) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="target" data-value="payload"/></svg>)",
      warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  SVGSVGElement root = document.svgElement();
  std::optional<SVGElement> rect = document.querySelector("#target");
  ASSERT_TRUE(rect.has_value());
  const Entity entity = rect->unsafeEntityHandle().entity();

  auto& payloadBudget = document.registry().ctx().get<components::ParsedPayloadResourceBudget>();
  auto& geometryBudget =
      document.registry().ctx().emplace<components::GeometryPreparationResourceBudget>();
  const std::size_t payloadBeforeRemoval = payloadBudget.securityStats().retainedBytes;
  ASSERT_GT(payloadBeforeRemoval, 0u);
  ASSERT_TRUE(geometryBudget.reserve(entity, 128));

  root.removeChild(*rect);
  EXPECT_TRUE(document.registry().valid(entity));
  EXPECT_EQ(payloadBudget.securityStats().retainedBytes, payloadBeforeRemoval);
  EXPECT_EQ(geometryBudget.retainedBytes(), 128u);

  rect.reset();
  EXPECT_FALSE(document.registry().valid(entity));
  EXPECT_LT(payloadBudget.securityStats().retainedBytes, payloadBeforeRemoval);
  EXPECT_EQ(geometryBudget.retainedBytes(), 0u);
}

TEST(SVGElementLifetimeTests, DetachedElementReleasedInsideConcurrentReadUsesUpgrade) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  std::optional<SVGRectElement> rect;
  rect.emplace(SVGRectElement::Create(document));
  const Entity rectEntity = rect->unsafeEntityHandle().entity();
  root.appendChild(*rect);
  root.removeChild(*rect);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  document.withReadAccess([&](DocumentReadAccess& access) {
    rect.reset();
    EXPECT_FALSE(access.registry().valid(rectEntity));
    EXPECT_TRUE(document.handle()->currentThreadHasAccess());
    EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  });
}

TEST(SVGElementLifetimeTests, DetachedElementReleaseDefersWhenReadUpgradeIsContended) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  std::optional<SVGRectElement> rect;
  rect.emplace(SVGRectElement::Create(document));
  const Entity rectEntity = rect->unsafeEntityHandle().entity();
  root.appendChild(*rect);
  root.removeChild(*rect);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::atomic<bool> competingReaderReady = false;
  std::atomic<bool> releaseCompetingReader = false;
  document.withReadAccess([&](DocumentReadAccess& access) {
    std::thread competingReader(
        [document, &competingReaderReady, &releaseCompetingReader]() mutable {
          DocumentReadAccess competingAccess = document.readAccess();
          competingReaderReady.store(true, std::memory_order_release);
          while (!releaseCompetingReader.load(std::memory_order_acquire)) {
            std::this_thread::yield();
          }
        });

    while (!competingReaderReady.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }

    rect.reset();
    EXPECT_TRUE(access.registry().valid(rectEntity));
    EXPECT_TRUE(DetachedQueueContains(document, rectEntity));

    releaseCompetingReader.store(true, std::memory_order_release);
    competingReader.join();
  });

  document.withWriteAccess([&](DocumentWriteAccess& access) {
    components::NodeLifetimeCollector::Collect(access.registry());
  });
  document.withReadAccess(
      [&](DocumentReadAccess& access) { EXPECT_FALSE(access.registry().valid(rectEntity)); });
}

TEST(SVGElementLifetimeTests, DetachedRootsAreQueuedInDocumentState) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  std::optional<SVGRectElement> rect;
  rect.emplace(SVGRectElement::Create(document));
  const Entity rectEntity = rect->unsafeEntityHandle().entity();
  root.appendChild(*rect);

  root.removeChild(*rect);

  EXPECT_TRUE(DetachedQueueContains(document, rectEntity));

  rect.reset();

  EXPECT_FALSE(DetachedQueueContains(document, rectEntity));
  EXPECT_FALSE(document.registry().valid(rectEntity));
}

TEST(SVGElementLifetimeTests, DetachedNodeDiagnosticsTrackRetainedAndCollectedRoots) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  std::optional<SVGRectElement> rect;
  rect.emplace(SVGRectElement::Create(document));
  std::optional<SVGElement> rectCopy;
  rectCopy.emplace(*rect);
  const Entity rectEntity = rect->unsafeEntityHandle().entity();
  root.appendChild(*rect);

  root.removeChild(*rect);

  DetachedNodeDiagnostics diagnostics =
      components::NodeLifetimeCollector::Diagnostics(document.registry());
  EXPECT_EQ(diagnostics.queuedDetachedRoots, 1u);
  EXPECT_EQ(diagnostics.retainedByPublicHandles, 1u);
  EXPECT_EQ(diagnostics.retainedByPublicHandlesInLastPass, 1u);
  EXPECT_EQ(diagnostics.maxPublicHandlesOnRetainedRoot, 2u);
  EXPECT_EQ(diagnostics.retainedBySnapshotOrObserverEpochs, 0u);
  EXPECT_EQ(diagnostics.maxRetainedSnapshotOrObserverEpoch, 0u);
  EXPECT_EQ(diagnostics.collectedInLastPass, 0u);
  EXPECT_FALSE(diagnostics.isCollecting);
  EXPECT_TRUE(document.registry().valid(rectEntity));

  rectCopy.reset();

  diagnostics = components::NodeLifetimeCollector::Diagnostics(document.registry());
  EXPECT_EQ(diagnostics.queuedDetachedRoots, 1u);
  EXPECT_EQ(diagnostics.retainedByPublicHandles, 1u);
  EXPECT_EQ(diagnostics.retainedByPublicHandlesInLastPass, 1u);
  EXPECT_EQ(diagnostics.maxPublicHandlesOnRetainedRoot, 1u);
  EXPECT_EQ(diagnostics.collectedInLastPass, 0u);
  EXPECT_TRUE(document.registry().valid(rectEntity));

  rect.reset();

  diagnostics = components::NodeLifetimeCollector::Diagnostics(document.registry());
  EXPECT_EQ(diagnostics.queuedDetachedRoots, 0u);
  EXPECT_EQ(diagnostics.retainedByPublicHandles, 0u);
  EXPECT_EQ(diagnostics.retainedByPublicHandlesInLastPass, 0u);
  EXPECT_EQ(diagnostics.maxPublicHandlesOnRetainedRoot, 0u);
  EXPECT_EQ(diagnostics.collectedInLastPass, 1u);
  EXPECT_FALSE(diagnostics.isCollecting);
  EXPECT_FALSE(document.registry().valid(rectEntity));
}

TEST(SVGElementLifetimeTests, CollectionDeferralRetainsDetachedRootsUntilGuardExits) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  std::optional<SVGRectElement> rect;
  rect.emplace(SVGRectElement::Create(document));
  const Entity rectEntity = rect->unsafeEntityHandle().entity();
  root.appendChild(*rect);

  {
    DetachedNodeCollectionDeferral deferral = document.handle()->deferDetachedNodeCollection();

    root.removeChild(*rect);
    rect.reset();

    DetachedNodeDiagnostics diagnostics =
        components::NodeLifetimeCollector::Diagnostics(document.registry());
    EXPECT_EQ(diagnostics.queuedDetachedRoots, 1u);
    EXPECT_EQ(diagnostics.retainedByPublicHandles, 0u);
    EXPECT_EQ(diagnostics.retainedByPublicHandlesInLastPass, 0u);
    EXPECT_EQ(diagnostics.retainedBySnapshotOrObserverEpochs, 1u);
    EXPECT_EQ(diagnostics.maxRetainedSnapshotOrObserverEpoch, deferral.epoch());
    EXPECT_EQ(diagnostics.collectedInLastPass, 0u);
    EXPECT_TRUE(document.registry().valid(rectEntity));
  }

  components::NodeLifetimeCollector::Collect(document.registry());

  DetachedNodeDiagnostics diagnostics =
      components::NodeLifetimeCollector::Diagnostics(document.registry());
  EXPECT_EQ(diagnostics.queuedDetachedRoots, 0u);
  EXPECT_EQ(diagnostics.retainedBySnapshotOrObserverEpochs, 0u);
  EXPECT_EQ(diagnostics.maxRetainedSnapshotOrObserverEpoch, 0u);
  EXPECT_EQ(diagnostics.collectedInLastPass, 1u);
  EXPECT_FALSE(document.registry().valid(rectEntity));
}

TEST(SVGElementLifetimeTests, CollectorKeepsDocumentRootMovedIntoDetachedSubtree) {
  SVGDocument document;
  const Entity rootEntity = document.svgElement().entityHandle().entity();
  const Vector2i sizeBefore = document.canvasSize();
  {
    SVGGElement group = SVGGElement::Create(document);
    document.svgElement().appendChild(group);
    group.remove();
    // Moving the root under the detached group detaches the root along with it.
    group.appendChild(document.svgElement());
  }

  components::NodeLifetimeCollector::Collect(document.registry());

  EXPECT_TRUE(document.registry().valid(rootEntity));
  EXPECT_THAT(document.canvasSize(), Vector2Eq(sizeBefore.x, sizeBefore.y));
}

TEST(SVGElementLifetimeTests, CollectorKeepsDocumentRootRemovedThroughXmlDocument) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="20"><rect/></svg>)", disabled);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();
  const Entity rootEntity = document.svgElement().entityHandle().entity();
  {
    std::optional<xml::XMLNode> rootNode =
        xml::XMLNode::TryCast(document.svgElement().entityHandle());
    ASSERT_THAT(rootNode,
                testing::Optional(testing::ResultOf(
                    "tag name", [](const xml::XMLNode& node) { return node.tagName().name.str(); },
                    testing::Eq("svg"))));
    (void)document.xmlDocument().removeNode(*rootNode);
  }

  components::NodeLifetimeCollector::Collect(document.registry());

  EXPECT_TRUE(document.registry().valid(rootEntity));
  EXPECT_THAT(document.canvasSize(), Vector2Eq(10, 20));
}

TEST(SVGElementLifetimeTests, RepeatedCreateRemoveReinsertCyclesCollectDetachedNodes) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();

  for (int cycle = 0; cycle < 64; ++cycle) {
    std::optional<SVGRectElement> rect;
    rect.emplace(SVGRectElement::Create(document));
    const Entity rectEntity = rect->unsafeEntityHandle().entity();

    root.appendChild(*rect);
    root.removeChild(*rect);
    EXPECT_TRUE(DetachedQueueContains(document, rectEntity));
    EXPECT_TRUE(document.registry().valid(rectEntity));

    root.appendChild(*rect);
    EXPECT_FALSE(DetachedQueueContains(document, rectEntity));
    EXPECT_TRUE(document.registry().valid(rectEntity));

    root.removeChild(*rect);
    rect.reset();

    DetachedNodeDiagnostics diagnostics =
        components::NodeLifetimeCollector::Diagnostics(document.registry());
    EXPECT_EQ(diagnostics.queuedDetachedRoots, 0u);
    EXPECT_EQ(diagnostics.retainedByPublicHandles, 0u);
    EXPECT_EQ(diagnostics.collectedInLastPass, 1u);
    EXPECT_FALSE(document.registry().valid(rectEntity));
  }
}

TEST(SVGElementLifetimeTests, DescendantHandleKeepsDetachedSubtreeAlive) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  std::optional<SVGGElement> group;
  std::optional<SVGRectElement> rect;
  group.emplace(SVGGElement::Create(document));
  rect.emplace(SVGRectElement::Create(document));
  const Entity groupEntity = group->unsafeEntityHandle().entity();
  const Entity rectEntity = rect->unsafeEntityHandle().entity();
  root.appendChild(*group);
  group->appendChild(*rect);

  root.removeChild(*group);
  group.reset();

  DetachedNodeDiagnostics diagnostics =
      components::NodeLifetimeCollector::Diagnostics(document.registry());
  EXPECT_EQ(diagnostics.queuedDetachedRoots, 1u);
  EXPECT_EQ(diagnostics.retainedByPublicHandles, 1u);
  EXPECT_EQ(diagnostics.retainedByPublicHandlesInLastPass, 1u);
  EXPECT_EQ(diagnostics.maxPublicHandlesOnRetainedRoot, 1u);
  EXPECT_TRUE(document.registry().valid(groupEntity));
  EXPECT_TRUE(document.registry().valid(rectEntity));

  rect.reset();

  diagnostics = components::NodeLifetimeCollector::Diagnostics(document.registry());
  EXPECT_EQ(diagnostics.queuedDetachedRoots, 0u);
  EXPECT_EQ(diagnostics.retainedByPublicHandles, 0u);
  EXPECT_EQ(diagnostics.retainedByPublicHandlesInLastPass, 0u);
  EXPECT_EQ(diagnostics.maxPublicHandlesOnRetainedRoot, 0u);
  EXPECT_EQ(diagnostics.collectedInLastPass, 1u);
  EXPECT_FALSE(document.registry().valid(groupEntity));
  EXPECT_FALSE(document.registry().valid(rectEntity));
}

TEST(SVGElementLifetimeTests, ReattachedElementIsNotCollectedWhenHandleIsReleased) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  std::optional<SVGRectElement> rect;
  rect.emplace(SVGRectElement::Create(document));
  const Entity rectEntity = rect->unsafeEntityHandle().entity();
  root.appendChild(*rect);
  root.removeChild(*rect);

  root.appendChild(*rect);
  rect.reset();

  EXPECT_TRUE(document.registry().valid(rectEntity));
}

TEST(SVGElementLifetimeTests, DetachedElementDoesNotResolveByReferenceWhileHeld) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setId("target");
  root.appendChild(rect);

  EXPECT_TRUE(Reference("#target").resolve(document.registry()).has_value());
  EXPECT_TRUE(Reference("external.svg#target").resolveFragment(document.registry()).has_value());

  root.removeChild(rect);

  EXPECT_FALSE(Reference("#target").resolve(document.registry()).has_value());
  EXPECT_FALSE(Reference("external.svg#target").resolveFragment(document.registry()).has_value());

  root.appendChild(rect);

  EXPECT_TRUE(Reference("#target").resolve(document.registry()).has_value());
  EXPECT_TRUE(Reference("external.svg#target").resolveFragment(document.registry()).has_value());
}

TEST(SVGElementLifetimeTests, DetachedDuplicateIdDoesNotMaskAttachedReference) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();
  SVGRectElement detached = SVGRectElement::Create(document);
  SVGRectElement attached = SVGRectElement::Create(document);
  detached.setId("target");
  attached.setId("target");
  root.appendChild(detached);
  root.appendChild(attached);

  root.removeChild(detached);

  const std::optional<ResolvedReference> resolved =
      Reference("#target").resolve(document.registry());
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(resolved->handle.entity(), attached.unsafeEntityHandle().entity());
}

TEST(SVGElementLifetimeTests, XmlNodeRemoveUsesLifetimeAwareSvgMutation) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto maybeDocument = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="target"/></svg>)", warnings);
  ASSERT_FALSE(maybeDocument.hasError());

  SVGDocument document = std::move(maybeDocument.result());
  std::optional<SVGElement> retained = document.querySelector("#target");
  ASSERT_TRUE(retained.has_value());
  const Entity rectEntity = retained->unsafeEntityHandle().entity();
  std::optional<xml::XMLNode> retainedNode = xml::XMLNode::TryCast(retained->entityHandle());
  ASSERT_TRUE(retainedNode.has_value());

  retainedNode->remove();

  EXPECT_FALSE(LifetimeOf(*retained).isAttached());
  EXPECT_FALSE(document.querySelector("#target").has_value());
  EXPECT_TRUE(document.registry().valid(rectEntity));

  retained.reset();

  EXPECT_FALSE(document.registry().valid(rectEntity));
}

TEST(SVGElementLifetimeTests, XmlNodeAppendChildReattachesDetachedSvgSubtree) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto maybeDocument = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="parent"><rect id="target"/></g></svg>)",
      warnings);
  ASSERT_FALSE(maybeDocument.hasError());

  SVGDocument document = std::move(maybeDocument.result());
  std::optional<SVGElement> parent = document.querySelector("#parent");
  std::optional<SVGElement> retained = document.querySelector("#target");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(retained.has_value());
  std::optional<xml::XMLNode> parentNode = xml::XMLNode::TryCast(parent->entityHandle());
  std::optional<xml::XMLNode> retainedNode = xml::XMLNode::TryCast(retained->entityHandle());
  ASSERT_TRUE(parentNode.has_value());
  ASSERT_TRUE(retainedNode.has_value());

  retained->remove();
  ASSERT_FALSE(LifetimeOf(*retained).isAttached());

  parentNode->appendChild(*retainedNode);

  EXPECT_TRUE(LifetimeOf(*retained).isAttached());
  EXPECT_TRUE(document.querySelector("#target").has_value());
}

SVGDocument DocumentWithTwoRects() {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  return parser::SVGParser::ParseSVG(
             R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="g"><rect id="a"/><rect id="b"/></g></svg>)",
             warnings)
      .result();
}

/// Replace \p from with \p to in the source, through the XML document instead of the SVG document.
xml::ApplySourceEditResult EditThroughXml(SVGDocument& document, std::string_view from,
                                          std::string_view to) {
  const std::size_t start = document.source().find(from);
  return document.xmlDocument().applySourceEdit(xml::XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + from.size())},
      .replacement = to,
      .sourceVersion = document.sourceVersion()});
}

/// Serialized children of the `<g>` element in the XML tree.
std::vector<std::string> GroupChildren(const SVGDocument& document) {
  std::vector<std::string> result;
  const xml::XMLNode group = document.xmlDocument().root().firstChild()->firstChild().value();
  for (std::optional<xml::XMLNode> child = group.firstChild(); child;
       child = child->nextSibling()) {
    result.emplace_back(xml::WriteXmlNode(*child).value());
  }
  return result;
}

TEST(SVGElementLifetimeTests, XmlSourceEditRemovesOneChildAndReusesTheOther) {
  SVGDocument document = DocumentWithTwoRects();
  const Entity reused = document.querySelector("#b")->unsafeEntityHandle().entity();

  const xml::ApplySourceEditResult result = EditThroughXml(document, R"(<rect id="a"/>)", "");

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(GroupChildren(document), ElementsAre(R"(<rect id="b"/>)"));
  EXPECT_THAT(document.querySelector("#b")->unsafeEntityHandle().entity(), Eq(reused));
}

TEST(SVGElementLifetimeTests, XmlSourceEditReplacesChildrenAndReusesOne) {
  SVGDocument document = DocumentWithTwoRects();

  const xml::ApplySourceEditResult result = EditThroughXml(
      document, R"(<rect id="a"/><rect id="b"/>)", R"(<rect id="b"/><path id="c"/>)");

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(GroupChildren(document), ElementsAre(R"(<rect id="b"/>)", R"(<path id="c"/>)"));
}

TEST(SVGElementLifetimeTests, XmlSourceEditReordersChildren) {
  SVGDocument document = DocumentWithTwoRects();

  const xml::ApplySourceEditResult result = EditThroughXml(
      document, R"(<rect id="a"/><rect id="b"/>)", R"(<rect id="b"/><rect id="a"/>)");

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(GroupChildren(document), ElementsAre(R"(<rect id="b"/>)", R"(<rect id="a"/>)"));
}

TEST(SVGElementLifetimeTests, XmlSourceEditRemovesAllChildren) {
  SVGDocument document = DocumentWithTwoRects();

  const xml::ApplySourceEditResult result =
      EditThroughXml(document, R"(<rect id="a"/><rect id="b"/>)", "");

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(GroupChildren(document), IsEmpty());
}

TEST(SVGElementLifetimeTests, XmlSourceEditRenamesElement) {
  SVGDocument document = DocumentWithTwoRects();

  const xml::ApplySourceEditResult result =
      EditThroughXml(document, R"(<rect id="a"/>)", R"(<path id="a"/>)");

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(GroupChildren(document), ElementsAre(R"(<path id="a"/>)", R"(<rect id="b"/>)"));
}

TEST(SVGElementLifetimeTests, XmlSourceEditFreesRemovedNodesOnTheNextEdit) {
  SVGDocument document = DocumentWithTwoRects();
  const Entity removed = document.querySelector("#a")->unsafeEntityHandle().entity();

  (void)EditThroughXml(document, R"(<rect id="a"/>)", "");
  EXPECT_TRUE(document.registry().valid(removed));

  (void)EditThroughXml(document, R"(<rect id="b"/>)", "");
  EXPECT_FALSE(document.registry().valid(removed));
}

// The reparse of the moved source keeps whitespace that the first parse dropped, so the move
// rebuilds the children and reuses the one with an id.
TEST(SVGElementLifetimeTests, XmlInsertNodeMovesElementAndReusesItsChild) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  SVGDocument document =
      parser::SVGParser::ParseSVG(
          "<svg xmlns=\"http://www.w3.org/2000/svg\"><g id=\"target\"/><g id=\"moved\">\n    "
          "<rect id=\"child\"/>\n  </g></svg>",
          warnings)
          .result();
  const Entity child = document.querySelector("#child")->unsafeEntityHandle().entity();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const xml::XMLNode target = xmlDocument.root().firstChild()->firstChild().value();

  const xml::ApplySourceEditResult result =
      xmlDocument.insertNode(target, target.nextSibling().value());

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_THAT(document.querySelector("#target > #moved > #child"), Ne(std::nullopt));
  EXPECT_THAT(document.querySelector("#child")->unsafeEntityHandle().entity(), Eq(child));
}

/// Remove the element \p source through the XML document and return its node from the result.
xml::XMLNode RemoveThroughXml(SVGDocument& document, std::string_view source) {
  const xml::ApplySourceEditResult result = EditThroughXml(document, source, "");
  const auto removed = std::find_if(result.mutations.begin(), result.mutations.end(),
                                    [](const xml::XMLMutation& mutation) {
                                      return mutation.kind == xml::XMLMutation::Kind::NodeRemoved;
                                    });
  UTILS_RELEASE_ASSERT(removed != result.mutations.end());
  return removed->node;
}

TEST(SVGElementLifetimeTests, XmlInsertNodeInsertsNodeThatAnEditRemoved) {
  SVGDocument document = DocumentWithTwoRects();
  const xml::XMLNode removed = RemoveThroughXml(document, R"(<rect id="a"/>)");
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const xml::XMLNode group = xmlDocument.root().firstChild()->firstChild().value();

  const xml::ApplySourceEditResult result = xmlDocument.insertNode(group, removed);

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(GroupChildren(document), ElementsAre(R"(<rect id="b"/>)", R"(<rect id="a"/>)"));
}

TEST(SVGElementLifetimeTests, XmlInsertNodeRefusesParentThatAnEditRemoved) {
  SVGDocument document = DocumentWithTwoRects();
  const xml::XMLNode removed = RemoveThroughXml(document, R"(<rect id="a"/>)");
  xml::XMLDocument xmlDocument = document.xmlDocument();

  const xml::ApplySourceEditResult result =
      xmlDocument.insertNode(removed, xml::XMLNode::CreateElementNode(xmlDocument, "title"));

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Ne(std::nullopt));
  EXPECT_THAT(GroupChildren(document), ElementsAre(R"(<rect id="b"/>)"));
}

// A move drops the children that the source does not have. They must not add up over many moves.
TEST(SVGElementLifetimeTests, XmlInsertNodeFreesTheChildrenThatItDrops) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  SVGDocument document = parser::SVGParser::ParseSVG(
                             "<svg xmlns=\"http://www.w3.org/2000/svg\"><g id=\"target\"/>"
                             "<g id=\"moved\">\n    <rect/>\n  </g></svg>",
                             warnings)
                             .result();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const xml::XMLNode target = xmlDocument.root().firstChild()->firstChild().value();
  xml::XMLNode moved = target.nextSibling().value();
  const Entity kept = document.querySelector("rect")->unsafeEntityHandle().entity();
  const xml::XMLNode treeOnly = xml::XMLNode::CreateElementNode(xmlDocument, "path");
  moved.appendChild(treeOnly);
  const Entity dropped = treeOnly.entityHandle().entity();

  EXPECT_TRUE(xmlDocument.insertNode(target, moved).applied);

  EXPECT_FALSE(document.registry().valid(dropped));
  EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, IsEmpty());
  ASSERT_THAT(document.querySelector("#target > #moved > rect"), Ne(std::nullopt));
  EXPECT_THAT(document.querySelector("rect")->unsafeEntityHandle().entity(), Eq(kept));
}

// The only reader can get write access, so nodes do not add up over the edits of one read scope.
TEST(SVGElementLifetimeTests, XmlSourceEditInsideTheOnlyReadAccessFreesRemovedNodes) {
  SVGDocument document = DocumentWithTwoRects();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const Entity removed = document.querySelector("#a")->unsafeEntityHandle().entity();

  document.withReadAccess([&](DocumentReadAccess& access) {
    EXPECT_TRUE(EditThroughXml(document, R"(<rect id="a"/>)", "").applied);
    EXPECT_TRUE(EditThroughXml(document, R"(<rect id="b"/>)", "").applied);

    EXPECT_FALSE(access.registry().valid(removed));
    EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, SizeIs(1));
    EXPECT_TRUE(document.handle()->currentThreadHasAccess());
    EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  });
}

// A thread that holds read access beside another reader cannot get write access.
TEST(SVGElementLifetimeTests, XmlAttributeEditUnderSharedReadAccessKeepsRemovedNodes) {
  SVGDocument document = DocumentWithTwoRects();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  (void)EditThroughXml(document, R"(<rect id="a"/>)", "");

  std::promise<void> otherReads;
  std::promise<void> done;
  std::thread otherReader([&] {
    document.withReadAccess([&](DocumentReadAccess&) {
      otherReads.set_value();
      done.get_future().wait();
    });
  });
  otherReads.get_future().wait();
  document.withReadAccess([&](DocumentReadAccess&) {
    EXPECT_TRUE(EditThroughXml(document, R"("b")", R"("c")").applied);
    EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, SizeIs(1));
  });
  done.set_value();
  otherReader.join();
}

SVGDocument ParseSource(std::string_view source, const parser::SVGParser::Options& options = {}) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  return parser::SVGParser::ParseSVG(source, warnings, options).result();
}

Entity FindEntity(SVGDocument& document, std::string_view selector) {
  return document.querySelector(selector)->unsafeEntityHandle().entity();
}

// The move removes the child before it puts it back, because the reparse adds the whitespace.
TEST(SVGElementLifetimeTests, XmlInsertNodeMovesElementAndKeepsItsChildWithoutId) {
  SVGDocument document = ParseSource(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="target"/><g id="moved"> <rect/> </g></svg>)");
  const Entity child = FindEntity(document, "rect");
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const xml::XMLNode target = xmlDocument.root().firstChild()->firstChild().value();

  EXPECT_TRUE(xmlDocument.insertNode(target, target.nextSibling().value()).applied);

  ASSERT_THAT(document.querySelector("#target > #moved > rect"), Ne(std::nullopt));
  EXPECT_THAT(FindEntity(document, "rect"), Eq(child));
  EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, IsEmpty());
}

TEST(SVGElementLifetimeTests, XmlSourceEditRenamesElementAndKeepsItsChildWithoutId) {
  SVGDocument document =
      ParseSource(R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="e"> <rect/> </g></svg>)");
  const Entity child = FindEntity(document, "rect");
  const Entity renamed = FindEntity(document, "#e");

  // The closing tag alone does not parse, so only the second edit renames the element.
  (void)EditThroughXml(document, "/g", "/a");
  const xml::ApplySourceEditResult result = EditThroughXml(document, "g id", "a id");

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_THAT(document.querySelector("a > rect"), Ne(std::nullopt));
  EXPECT_THAT(FindEntity(document, "rect"), Eq(child));
  EXPECT_TRUE(document.registry().valid(renamed)) << "The result names the removed element";

  EXPECT_TRUE(EditThroughXml(document, R"("e")", R"("f")").applied);
  EXPECT_FALSE(document.registry().valid(renamed));
  EXPECT_THAT(FindEntity(document, "rect"), Eq(child));
}

// The document has as many nodes as it can have. Nodes that an earlier edit removed must not count.
TEST(SVGElementLifetimeTests, XmlSourceEditAtTheNodeLimitFreesTheNodesOfEarlierEdits) {
  parser::SVGParser::Options options;
  options.maximumTreeNodes = 4;
  SVGDocument document = ParseSource(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g><rect id="a"/><circle/></g></svg>)", options);
  const Entity kept = FindEntity(document, "circle");

  EXPECT_THAT(EditThroughXml(document, R"(<rect id="a"/>)", R"(<path id="b"/>)").diagnostic,
              Eq(std::nullopt));
  EXPECT_THAT(EditThroughXml(document, R"(<path id="b"/>)", R"(<rect id="c"/>)").diagnostic,
              Eq(std::nullopt));

  const std::string source(document.source());
  const xml::ApplySourceEditResult refused =
      EditThroughXml(document, R"(<rect id="c"/>)", R"(<path id="d"/><path id="e"/>)");
  EXPECT_FALSE(refused.applied);
  EXPECT_TRUE(refused.limitExceeded);
  EXPECT_THAT(document.source(), Eq(source));
  EXPECT_THAT(GroupChildren(document), ElementsAre(R"(<rect id="c"/>)", "<circle/>"));
  EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, IsEmpty());
  EXPECT_FALSE(document.handle()->hasActiveDetachedNodeCollectionDeferral());

  EXPECT_THAT(EditThroughXml(document, R"(<rect id="c"/>)", R"(<path id="d"/>)").diagnostic,
              Eq(std::nullopt));
  EXPECT_THAT(FindEntity(document, "circle"), Eq(kept));
}

TEST(SVGElementLifetimeTests, XmlInsertNodeRefusedAtTheDepthLimitKeepsTheNode) {
  parser::SVGParser::Options options;
  options.maximumTreeDepth = 3;
  SVGDocument document = ParseSource(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g><g id="deep"/></g><g id="a"><rect/></g></svg>)",
      options);
  const Entity child = FindEntity(document, "rect");
  const xml::XMLNode removed = RemoveThroughXml(document, R"(<g id="a"><rect/></g>)");
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const xml::XMLNode root = xmlDocument.root().firstChild().value();
  const std::string source(document.source());

  const xml::ApplySourceEditResult refused =
      xmlDocument.insertNode(root.firstChild()->firstChild().value(), removed);
  EXPECT_FALSE(refused.applied);
  EXPECT_THAT(refused.diagnostic, ParseErrorIs(testing::HasSubstr("tree-depth limit")));
  EXPECT_THAT(document.source(), Eq(source));
  ASSERT_TRUE(document.registry().valid(child));
  EXPECT_FALSE(document.handle()->hasActiveDetachedNodeCollectionDeferral());

  EXPECT_THAT(xmlDocument.insertNode(root, removed).diagnostic, Eq(std::nullopt));
  EXPECT_THAT(FindEntity(document, "svg > #a > rect"), Eq(child));
  EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, IsEmpty());
}

constexpr const char* kFreedNodeMessage = "XMLNode used after its node was freed";

/// XMLNode of an element that was removed and freed.
xml::XMLNode FreedXmlNode(SVGDocument& document) {
  std::optional<SVGElement> element = document.querySelector("#a");
  const xml::XMLNode node = xml::XMLNode::TryCast(element->entityHandle()).value();
  element->remove();
  element.reset();
  return node;
}

TEST(SVGElementLifetimeDeathTest, FreedXmlNodeStopsWithMessage) {
  SVGDocument document = DocumentWithTwoRects();
  xml::XMLNode node = FreedXmlNode(document);
  xml::XMLNode group = document.xmlDocument().root().firstChild()->firstChild().value();
  const xml::XMLNode other = group.firstChild().value();

  EXPECT_DEATH((void)node.type(), kFreedNodeMessage);
  EXPECT_DEATH((void)node.tagName(), kFreedNodeMessage);
  EXPECT_DEATH((void)node.value(), kFreedNodeMessage);
  EXPECT_DEATH((void)node.getAttribute("id"), kFreedNodeMessage);
  EXPECT_DEATH((void)node.parentElement(), kFreedNodeMessage);
  EXPECT_DEATH(node.setAttribute("id", "c"), kFreedNodeMessage);
  EXPECT_DEATH(node.remove(), kFreedNodeMessage);
  EXPECT_DEATH(group.appendChild(node), kFreedNodeMessage);
  EXPECT_DEATH(group.insertBefore(other, node), kFreedNodeMessage);
  EXPECT_DEATH(group.replaceChild(other, node), kFreedNodeMessage);
  EXPECT_DEATH((void)document.xmlDocument().removeNode(node), kFreedNodeMessage);
}

TEST(SVGElementLifetimeDeathTest, InsertionWithAFreedXmlNodeStopsWithMessage) {
  SVGDocument document = DocumentWithTwoRects();
  xml::XMLNode node = FreedXmlNode(document);
  xml::XMLNode group = document.xmlDocument().root().firstChild()->firstChild().value();
  const xml::XMLNode other = group.firstChild().value();

  EXPECT_DEATH(group.insertBefore(node, other), kFreedNodeMessage);
  EXPECT_DEATH(group.replaceChild(node, other), kFreedNodeMessage);
  EXPECT_DEATH(node.appendChild(other), kFreedNodeMessage);
  EXPECT_DEATH(node.insertBefore(other, std::nullopt), kFreedNodeMessage);
  EXPECT_DEATH(node.replaceChild(other, other), kFreedNodeMessage);

  // An XMLNode that was moved from refers to no node.
  const xml::XMLNode movedTo = std::move(node);
  EXPECT_DEATH(group.appendChild(node), kFreedNodeMessage);
  EXPECT_DEATH((void)node.parentElement(), kFreedNodeMessage);
  EXPECT_DEATH((void)node.firstChild(), kFreedNodeMessage);
  EXPECT_DEATH((void)node.lastChild(), kFreedNodeMessage);
  EXPECT_DEATH((void)node.previousSibling(), kFreedNodeMessage);
  EXPECT_DEATH((void)node.nextSibling(), kFreedNodeMessage);
}

TEST(SVGElementLifetimeDeathTest, FreedXmlNodeDoesNotReachTheNodeThatTookItsPlace) {
  SVGDocument document = DocumentWithTwoRects();
  const xml::XMLNode node = FreedXmlNode(document);
  const Entity freed = node.entityHandle().entity();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const xml::XMLNode added = xml::XMLNode::CreateElementNode(xmlDocument, "other");
  ASSERT_THAT(entt::to_entity(added.entityHandle().entity()), Eq(entt::to_entity(freed)));

  EXPECT_DEATH((void)node.tagName(), kFreedNodeMessage);
}

TEST(SVGElementLifetimeDeathTest, XmlNodeCannotBeCreatedOnAFreedEntity) {
  SVGDocument document = DocumentWithTwoRects();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const EntityHandle freed = FreedXmlNode(document).entityHandle();

  EXPECT_DEATH((void)xml::XMLNode::CreateElementNodeOn(xmlDocument, freed, "rect"),
               "Cannot create XMLNode on an entity that was freed");
}

TEST(SVGElementLifetimeTests, RemoveNodesSkipsAFreedXmlNode) {
  SVGDocument document = DocumentWithTwoRects();
  const std::array nodes{FreedXmlNode(document)};
  const std::string source(document.source());

  EXPECT_THAT(document.xmlDocument().removeNodes(nodes).diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), Eq(source));
  xml::XMLDocument withoutSource;
  EXPECT_THAT(withoutSource.removeNodes(nodes).diagnostic, Eq(std::nullopt));
}

TEST(SVGElementLifetimeTests, FreedXmlNodeCanBeCopiedAndCompared) {
  SVGDocument document = DocumentWithTwoRects();
  const xml::XMLNode node = FreedXmlNode(document);
  const xml::XMLNode group = document.xmlDocument().root().firstChild()->firstChild().value();

  const xml::XMLNode copy = node;

  EXPECT_THAT(copy, Eq(node));
  EXPECT_THAT(copy, Ne(group));
}

}  // namespace
}  // namespace donner::svg
