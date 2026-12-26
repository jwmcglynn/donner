#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <latch>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/base/RcStringOrRef.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/TreeMutationContext.h"
#include "donner/css/Color.h"
#include "donner/css/FontFace.h"
#include "donner/svg/SVGAnimationElement.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGClipPathElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGEllipseElement.h"
#include "donner/svg/SVGFEColorMatrixElement.h"
#include "donner/svg/SVGFEConvolveMatrixElement.h"
#include "donner/svg/SVGFEFuncRElement.h"
#include "donner/svg/SVGFEGaussianBlurElement.h"
#include "donner/svg/SVGFEImageElement.h"
#include "donner/svg/SVGFEOffsetElement.h"
#include "donner/svg/SVGFilterElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGLength.h"
#include "donner/svg/SVGLineElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGMPathElement.h"
#include "donner/svg/SVGMarkerElement.h"
#include "donner/svg/SVGMaskElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGPolylineElement.h"
#include "donner/svg/SVGRadialGradientElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGStopElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGSymbolElement.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGTextPathElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/core/TransformFunction.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"

namespace donner::svg {
namespace {

template <typename Element, typename Callback>
auto ReadElement(Element element, Callback callback) {
  return element.withReadAccess(
      [&](DocumentReadAccess&, EntityHandle) { return callback(element); });
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesDocumentLevelWrites) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kThreadCount = 8;
  constexpr int kIterations = 25;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);
  for (int threadIndex = 0; threadIndex < kThreadCount; ++threadIndex) {
    threads.emplace_back([document, threadIndex]() mutable {
      for (int iteration = 0; iteration < kIterations; ++iteration) {
        const int size = 100 + threadIndex * kIterations + iteration;
        document.setCanvasSize(size, size);
      }
    });
  }

  for (std::thread& thread : threads) {
    thread.join();
  }

  EXPECT_GE(document.handle()->revision(),
            initialRevision + static_cast<std::uint64_t>(kThreadCount * kIterations));
  EXPECT_GT(document.canvasSize().x, 0);
  EXPECT_GT(document.canvasSize().y, 0);
}

/// Under ThreadSanitizer this finds a write in the getters, which only hold read access.
TEST(SVGDocumentConcurrencyTests, ConditionalProcessingListsAllowConcurrentReaders) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect requiredExtensions="urn:a urn:b"
          systemLanguage="en, de"/></svg>)",
      warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  const SVGRectElement rect = document.querySelector("rect")->cast<SVGRectElement>();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::latch start(2);
  std::vector<std::thread> threads;
  for (int i = 0; i < 2; ++i) {
    threads.emplace_back([rect, &start] {
      start.arrive_and_wait();
      EXPECT_THAT(rect.requiredExtensions(),
                  HoldsValue(testing::Optional(testing::ElementsAre("urn:a", "urn:b"))));
      EXPECT_THAT(rect.systemLanguage(),
                  HoldsValue(testing::Optional(testing::ElementsAre("en", "de"))));
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
}

/// A registry-context entry of its own type per \p Index, so a writer adding many of them makes the
/// context's map grow and move its entries.
template <int Index>
struct WriterContextEntry {
  int value = Index;
};

/// Adds one \ref WriterContextEntry per index to \p registry's context.
template <int... Indices>
void AddWriterContextEntries(Registry& registry,
                             std::integer_sequence<int, Indices...> /*indices*/) {
  (registry.ctx().emplace<WriterContextEntry<Indices>>(), ...);
}

/// The editor reads a document's source on its UI thread without document access while a render
/// worker, holding write access, prepares the same document and adds to its registry context.
TEST(SVGDocumentConcurrencyTests, SourceReadsNeedNoAccessWhileAWriterReshapesTheRegistry) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect width="4" height="4"/></svg>)", warnings);
  ASSERT_FALSE(parsed.hasError()) << parsed.error().reason;
  SVGDocument document = std::move(parsed.result());
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const std::string expectedSource(document.source());
  const std::uint64_t expectedVersion = document.sourceVersion();
  ASSERT_TRUE(document.hasSourceStore());
  ASSERT_FALSE(expectedSource.empty());

  std::atomic<bool> readerStarted = false;
  std::atomic<bool> writerDone = false;
  std::thread writer([document, &readerStarted, &writerDone]() mutable {
    while (!readerStarted.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    document.withWriteAccess([](DocumentWriteAccess& access) {
      AddWriterContextEntries(access.registry(), std::make_integer_sequence<int, 64>{});
    });
    writerDone.store(true, std::memory_order_release);
  });

  int mismatches = 0;
  readerStarted.store(true, std::memory_order_release);
  do {
    if (!document.hasSourceStore() || document.source() != expectedSource ||
        document.sourceVersion() != expectedVersion) {
      ++mismatches;
    }
  } while (!writerDone.load(std::memory_order_acquire));
  writer.join();

  EXPECT_EQ(mismatches, 0);
}

TEST(SVGDocumentConcurrencyTests, AccessGuardsExposeRegistry) {
  SVGDocument document;
  DocumentReadAccess readAccess = document.readAccess();

  EXPECT_EQ(&readAccess.registry(), &document.registry());
}

TEST(SVGDocumentConcurrencyTests, TryReadAccessDoesNotWaitForConcurrentWriter) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::atomic<bool> writerHasAccess = false;
  std::atomic<bool> releaseWriter = false;
  std::thread writer([document, &writerHasAccess, &releaseWriter]() mutable {
    DocumentWriteAccess writeAccess = document.writeAccess();
    writerHasAccess.store(true, std::memory_order_release);
    while (!releaseWriter.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });

  while (!writerHasAccess.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  std::optional<DocumentReadAccess> blockedRead = document.tryReadAccess();
  EXPECT_FALSE(blockedRead.has_value());

  releaseWriter.store(true, std::memory_order_release);
  writer.join();

  std::optional<DocumentReadAccess> availableRead = document.tryReadAccess();
  ASSERT_TRUE(availableRead.has_value());
  EXPECT_EQ(&availableRead->registry(), &document.unsafeRegistry());
}

TEST(SVGDocumentConcurrencyTests, AccessDiagnosticsTrackConcurrentDomLocks) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  {
    DocumentReadAccess readAccess = document.readAccess();
    DocumentAccessDiagnostics diagnostics = document.handle()->accessDiagnostics();
    EXPECT_EQ(diagnostics.readAccesses, 1u);
    EXPECT_EQ(diagnostics.readLocksAcquired, 1u);
    EXPECT_EQ(diagnostics.reentrantReadAccesses, 0u);
    EXPECT_EQ(diagnostics.activeReadLocks, 1u);
    EXPECT_FALSE(diagnostics.writeLockHeld);
  }

  DocumentAccessDiagnostics diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 0u);
  EXPECT_GT(diagnostics.totalReadLockHeldNs, 0u);
  EXPECT_GT(diagnostics.maxReadLockHeldNs, 0u);
  EXPECT_GE(diagnostics.totalReadLockHeldNs, diagnostics.maxReadLockHeldNs);

  document.setCanvasSize(16, 16);
  diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.writeAccesses, 1u);
  EXPECT_EQ(diagnostics.writeLocksAcquired, 1u);
  EXPECT_EQ(diagnostics.reentrantWriteAccesses, 0u);
  EXPECT_FALSE(diagnostics.writeLockHeld);
  EXPECT_GT(diagnostics.totalWriteLockHeldNs, 0u);
  EXPECT_GT(diagnostics.maxWriteLockHeldNs, 0u);
  EXPECT_GE(diagnostics.totalWriteLockHeldNs, diagnostics.maxWriteLockHeldNs);

  document.withWriteAccess([&document](DocumentWriteAccess&) {
    DocumentAccessDiagnostics duringWrite = document.handle()->accessDiagnostics();
    EXPECT_EQ(duringWrite.writeAccesses, 2u);
    EXPECT_EQ(duringWrite.writeLocksAcquired, 2u);
    EXPECT_TRUE(duringWrite.writeLockHeld);

    DocumentReadAccess nestedRead = document.readAccess();
    DocumentAccessDiagnostics duringNestedRead = document.handle()->accessDiagnostics();
    EXPECT_EQ(duringNestedRead.readAccesses, 2u);
    EXPECT_EQ(duringNestedRead.readLocksAcquired, 1u);
    EXPECT_EQ(duringNestedRead.reentrantReadAccesses, 1u);
    EXPECT_EQ(duringNestedRead.activeReadLocks, 0u);

    document.setCanvasSize(32, 32);
    DocumentAccessDiagnostics afterNestedWrite = document.handle()->accessDiagnostics();
    EXPECT_EQ(afterNestedWrite.writeAccesses, 3u);
    EXPECT_EQ(afterNestedWrite.writeLocksAcquired, 2u);
    EXPECT_EQ(afterNestedWrite.reentrantWriteAccesses, 1u);
    EXPECT_TRUE(afterNestedWrite.writeLockHeld);
  });

  diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 0u);
  EXPECT_FALSE(diagnostics.writeLockHeld);
  EXPECT_GE(diagnostics.totalWriteLockHeldNs, diagnostics.maxWriteLockHeldNs);
  EXPECT_GE(diagnostics.totalReadLockHeldNs, diagnostics.maxReadLockHeldNs);

  document.handle()->resetAccessDiagnostics();
  diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.readAccesses, 0u);
  EXPECT_EQ(diagnostics.writeAccesses, 0u);
  EXPECT_EQ(diagnostics.readLocksAcquired, 0u);
  EXPECT_EQ(diagnostics.writeLocksAcquired, 0u);
  EXPECT_EQ(diagnostics.totalReadLockHeldNs, 0u);
  EXPECT_EQ(diagnostics.totalWriteLockHeldNs, 0u);
  EXPECT_EQ(diagnostics.maxReadLockHeldNs, 0u);
  EXPECT_EQ(diagnostics.maxWriteLockHeldNs, 0u);
  EXPECT_EQ(diagnostics.activeReadLocks, 0u);
  EXPECT_FALSE(diagnostics.writeLockHeld);
}

TEST(SVGDocumentConcurrencyTests, WithAccessHelpersScopeRegistryAccessAndBatchRevisions) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  const Registry* registry =
      document.withReadAccess([&document](DocumentReadAccess& access) -> const Registry* {
        EXPECT_EQ(&access.registry(), &document.registry());
        return &document.registry();
      });
  EXPECT_EQ(registry, &document.unsafeRegistry());

  const std::uint64_t initialRevision = document.handle()->revision();
  document.withWriteAccess([](DocumentWriteAccess&) {});
  EXPECT_EQ(document.handle()->revision(), initialRevision);

  document.withWriteAccess([&document, rect](DocumentWriteAccess& access) mutable {
    EXPECT_EQ(&access.registry(), &document.registry());
    rect.setX(Lengthd(10));
    rect.setY(Lengthd(20));
    document.setCanvasSize(32, 32);
  });

  EXPECT_EQ(document.handle()->revision(), initialRevision + 1);
  EXPECT_EQ(document.canvasSize(), Vector2i(32, 32));
  EXPECT_EQ(ReadElement(rect, [](auto rect) { return rect.x(); }), Lengthd(10));

  const std::uint64_t typedMutationRevision = document.handle()->revision();
  document.withWriteAccess([&document, rect](SVGDocumentMutation& mutation) mutable {
    EXPECT_EQ(&mutation.access().registry(), &document.registry());
    mutation.setAttribute(rect, "data-x", "30");
    mutation.setAttribute(rect, "data-y", "40");
    mutation.removeAttribute(rect, "data-y");
    mutation.setCanvasSize(64, 64);
  });

  EXPECT_EQ(document.handle()->revision(), typedMutationRevision + 1);
  EXPECT_EQ(document.canvasSize(), Vector2i(64, 64));
  EXPECT_EQ(ReadElement(rect, [](auto rect) { return rect.getAttribute("data-x"); }),
            RcString("30"));
  EXPECT_FALSE(ReadElement(rect, [](auto rect) { return rect.hasAttribute("data-y"); }));
}

TEST(SVGDocumentConcurrencyTests, MutationLogRecordsCommittedRevisions) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  const std::uint64_t initialRevision = document.handle()->revision();
  const std::uint64_t initialSequence = document.handle()->mutationSequence();

  document.withWriteAccess([](DocumentWriteAccess&) {});
  DocumentMutationLogSnapshot snapshot = document.handle()->mutationRecordsSince(initialSequence);
  EXPECT_TRUE(snapshot.records.empty());
  EXPECT_EQ(snapshot.latestSequence, initialSequence);
  EXPECT_FALSE(snapshot.missedRecords);

  document.withWriteAccess([rect](SVGDocumentMutation& mutation) mutable {
    mutation.setAttribute(rect, "data-a", "1");
    mutation.setAttribute(rect, "data-b", "2");
  });

  snapshot = document.handle()->mutationRecordsSince(initialSequence);
  ASSERT_EQ(snapshot.records.size(), 1u);
  EXPECT_EQ(snapshot.records.front().sequence, initialSequence + 1);
  EXPECT_EQ(snapshot.records.front().revision, initialRevision + 1);
  EXPECT_EQ(snapshot.latestSequence, initialSequence + 1);
  EXPECT_FALSE(snapshot.missedRecords);

  rect.setX(Lengthd(12));

  DocumentMutationLogSnapshot secondSnapshot =
      document.handle()->mutationRecordsSince(snapshot.latestSequence);
  ASSERT_EQ(secondSnapshot.records.size(), 1u);
  EXPECT_EQ(secondSnapshot.records.front().sequence, initialSequence + 2);
  EXPECT_EQ(secondSnapshot.records.front().revision, initialRevision + 2);
  EXPECT_EQ(secondSnapshot.latestSequence, initialSequence + 2);
  EXPECT_FALSE(secondSnapshot.missedRecords);
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomAllowsLegacyRawAccessInsideGuards) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  const Registry* registry = document.withReadAccess(
      [&document](DocumentReadAccess&) -> const Registry* { return &document.registry(); });
  EXPECT_EQ(registry, &document.unsafeRegistry());

  const bool legacyEntityHandleMatchesScopedHandle =
      rect.withReadAccess([rect](DocumentReadAccess&, EntityHandle scopedHandle) mutable {
        EntityHandle legacyHandle = rect.entityHandle();
        return legacyHandle.valid() && legacyHandle.registry() == scopedHandle.registry() &&
               legacyHandle.entity() == scopedHandle.entity();
      });
  EXPECT_TRUE(legacyEntityHandleMatchesScopedHandle);

  EXPECT_EQ(rect.unsafeEntityHandle().registry(), &document.unsafeRegistry());
  EXPECT_TRUE(rect.unsafeEntityHandle().valid());
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomPublicReadAccessorsAcquireAccessImplicitly) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setId("target");
  rect.setAttribute("fill", "red");
  document.svgElement().appendChild(rect);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  SVGSVGElement root = document.svgElement();
  std::optional<SVGElement> child = root.firstChild();

  ASSERT_TRUE(child.has_value());
  EXPECT_TRUE(child->isa<SVGRectElement>());
  EXPECT_EQ(child->id(), "target");
  EXPECT_EQ(child->getAttribute("fill"), "red");
  EXPECT_FALSE(child->nextSibling().has_value());
  EXPECT_TRUE(child->parentElement().has_value());
  EXPECT_EQ(child->attributes().size(), 2u);
}

TEST(SVGDocumentConcurrencyTests, LazyComputedQueryUpgradesAndRestoresOuterReadAccess) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  const Transform2d parentFromRect = Transform2d::Translate(Vector2d(12.0, 34.0));
  rect.setTransform(parentFromRect);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  document.withReadAccess([&](DocumentReadAccess&) {
    EXPECT_TRUE(document.handle()->currentThreadHasAccess());
    EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());

    EXPECT_EQ(rect.transform().translation(), parentFromRect.translation());

    EXPECT_TRUE(document.handle()->currentThreadHasAccess());
    EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
    const DocumentAccessDiagnostics diagnostics = document.handle()->accessDiagnostics();
    EXPECT_EQ(diagnostics.activeReadLocks, 1u);
    EXPECT_FALSE(diagnostics.writeLockHeld);
  });

  const DocumentAccessDiagnostics diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 0u);
  EXPECT_FALSE(diagnostics.writeLockHeld);
}

TEST(SVGDocumentConcurrencyTests, TryUpgradeConvertsSoleReaderAndRestoresReadAccess) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  DocumentReadAccess readAccess = document.readAccess();
  std::optional<DocumentWriteAccess> writeAccess = readAccess.tryUpgrade();

  ASSERT_TRUE(writeAccess.has_value());
  EXPECT_TRUE(document.handle()->currentThreadHasWriteAccess());
  DocumentAccessDiagnostics diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 0u);
  EXPECT_TRUE(diagnostics.writeLockHeld);

  writeAccess.reset();

  EXPECT_TRUE(document.handle()->currentThreadHasAccess());
  EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 1u);
  EXPECT_FALSE(diagnostics.writeLockHeld);
}

TEST(SVGDocumentConcurrencyTests, TryUpgradeFailsImmediatelyAndRetainsReadUnderContention) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  DocumentReadAccess readAccess = document.readAccess();
  std::atomic<bool> competingReaderReady = false;
  std::atomic<bool> releaseCompetingReader = false;
  std::thread competingReader([document, &competingReaderReady, &releaseCompetingReader]() mutable {
    DocumentReadAccess access = document.readAccess();
    competingReaderReady.store(true, std::memory_order_release);
    while (!releaseCompetingReader.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });

  while (!competingReaderReady.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  std::optional<DocumentWriteAccess> writeAccess = readAccess.tryUpgrade();
  EXPECT_FALSE(writeAccess.has_value());
  EXPECT_TRUE(document.handle()->currentThreadHasAccess());
  EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  DocumentAccessDiagnostics diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 2u);
  EXPECT_FALSE(diagnostics.writeLockHeld);

  releaseCompetingReader.store(true, std::memory_order_release);
  competingReader.join();

  diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 1u);
  EXPECT_FALSE(diagnostics.writeLockHeld);
}

TEST(SVGDocumentConcurrencyTests, TryWriteAccessFailsWithoutWaitingWhileWorkerOwnsDocument) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::atomic<bool> competingWriterReady = false;
  std::atomic<bool> releaseCompetingWriter = false;
  std::thread competingWriter([document, &competingWriterReady, &releaseCompetingWriter]() mutable {
    DocumentWriteAccess access = document.writeAccess();
    competingWriterReady.store(true, std::memory_order_release);
    while (!releaseCompetingWriter.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });

  while (!competingWriterReady.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  // The worker keeps the document until this returns, so an attempt that waits never finishes.
  std::optional<DocumentWriteAccess> writeAccess = document.tryWriteAccess();
  EXPECT_FALSE(writeAccess.has_value());

  releaseCompetingWriter.store(true, std::memory_order_release);
  competingWriter.join();

  std::optional<DocumentWriteAccess> writeAccessAfterRelease = document.tryWriteAccess();
  EXPECT_TRUE(writeAccessAfterRelease.has_value());
}

TEST(SVGDocumentConcurrencyTests, TryDowngradeAtomicallyConvertsWriteToReadAccess) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  DocumentWriteAccess writeAccess = document.writeAccess();
  std::optional<DocumentReadAccess> readAccess = std::move(writeAccess).tryDowngrade();

  ASSERT_TRUE(readAccess.has_value());
  EXPECT_TRUE(document.handle()->currentThreadHasAccess());
  EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  DocumentAccessDiagnostics diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 1u);
  EXPECT_FALSE(diagnostics.writeLockHeld);

  readAccess.reset();

  diagnostics = document.handle()->accessDiagnostics();
  EXPECT_EQ(diagnostics.activeReadLocks, 0u);
  EXPECT_FALSE(diagnostics.writeLockHeld);
}

TEST(SVGDocumentConcurrencyTests, TryDowngradeRetainsWriterWhenReentrantWriteIsActive) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  DocumentWriteAccess outerWrite = document.writeAccess();
  {
    DocumentWriteAccess innerWrite = document.writeAccess();
    std::optional<DocumentReadAccess> readAccess = std::move(innerWrite).tryDowngrade();
    EXPECT_FALSE(readAccess.has_value());
    EXPECT_TRUE(document.handle()->currentThreadHasWriteAccess());
    EXPECT_TRUE(document.handle()->accessDiagnostics().writeLockHeld);
  }

  std::optional<DocumentReadAccess> readAccess = std::move(outerWrite).tryDowngrade();
  ASSERT_TRUE(readAccess.has_value());
  EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  EXPECT_EQ(document.handle()->accessDiagnostics().activeReadLocks, 1u);
}

TEST(SVGDocumentConcurrencyTests, TryDowngradeRetainsWriterWhenNestedReadIsActive) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  DocumentWriteAccess writeAccess = document.writeAccess();
  {
    DocumentReadAccess nestedRead = document.readAccess();
    std::optional<DocumentReadAccess> downgradedRead = std::move(writeAccess).tryDowngrade();
    EXPECT_FALSE(downgradedRead.has_value());
    EXPECT_TRUE(document.handle()->currentThreadHasWriteAccess());
    EXPECT_TRUE(document.handle()->accessDiagnostics().writeLockHeld);
  }

  std::optional<DocumentReadAccess> readAccess = std::move(writeAccess).tryDowngrade();
  ASSERT_TRUE(readAccess.has_value());
  EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  EXPECT_EQ(document.handle()->accessDiagnostics().activeReadLocks, 1u);
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesElementHandleCopies) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kThreadCount = 8;
  constexpr int kIterations = 100;
  std::atomic<bool> sawInvalidHandle = false;

  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);
  for (int threadIndex = 0; threadIndex < kThreadCount; ++threadIndex) {
    threads.emplace_back([rect, &sawInvalidHandle]() {
      for (int iteration = 0; iteration < kIterations; ++iteration) {
        SVGElement copy = rect;
        const bool isValid = copy.withReadAccess(
            [](DocumentReadAccess&, EntityHandle handle) { return handle.valid(); });
        if (!isValid) {
          sawInvalidHandle.store(true, std::memory_order_relaxed);
        }
      }
    });
  }

  for (std::thread& thread : threads) {
    thread.join();
  }

  EXPECT_FALSE(sawInvalidHandle.load(std::memory_order_relaxed));
  EXPECT_TRUE(
      rect.withReadAccess([](DocumentReadAccess&, EntityHandle handle) { return handle.valid(); }));
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesBaseTreeMutations) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();

  constexpr int kChildCount = 16;
  std::vector<SVGRectElement> children;
  children.reserve(kChildCount);
  for (int index = 0; index < kChildCount; ++index) {
    children.push_back(SVGRectElement::Create(document));
  }

  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::vector<std::thread> threads;
  threads.reserve(kChildCount);
  for (int index = 0; index < kChildCount; ++index) {
    threads.emplace_back([root, child = children[index]]() mutable { root.appendChild(child); });
  }

  for (std::thread& thread : threads) {
    thread.join();
  }

  const int observedChildren = ReadElement(root, [](auto root) {
    int result = 0;
    for (std::optional<SVGElement> child = root.firstChild(); child; child = child->nextSibling()) {
      ++result;
    }
    return result;
  });

  EXPECT_EQ(observedChildren, kChildCount);
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesDerivedGeometrySetters) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kThreadCount = 8;
  constexpr int kIterations = 100;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);
  for (int threadIndex = 0; threadIndex < kThreadCount; ++threadIndex) {
    threads.emplace_back([rect, threadIndex]() mutable {
      for (int iteration = 0; iteration < kIterations; ++iteration) {
        rect.setX(Lengthd(threadIndex * kIterations + iteration));
        (void)ReadElement(rect, [](auto rect) { return rect.x(); });
      }
    });
  }

  for (std::thread& thread : threads) {
    thread.join();
  }

  EXPECT_GE(document.handle()->revision(),
            initialRevision + static_cast<std::uint64_t>(kThreadCount * kIterations));
  EXPECT_TRUE(
      rect.withReadAccess([](DocumentReadAccess&, EntityHandle handle) { return handle.valid(); }));
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesPathLineAndTransformSetters) {
  SVGDocument document;
  SVGPathElement path = SVGPathElement::Create(document);
  SVGLineElement line = SVGLineElement::Create(document);
  SVGRectElement rect = SVGRectElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kIterations = 100;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::thread pathThread([path]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      path.setD(RcString("M 0 0 L 1 1"));
      (void)ReadElement(path, [](auto path) { return path.d(); });
    }
  });

  std::thread lineThread([line]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      line.setX1(Lengthd(iteration));
      (void)ReadElement(line, [](auto line) { return line.x1(); });
    }
  });

  std::thread transformThread([rect]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      rect.setTransform(Transform2d::Translate(Vector2d(iteration, iteration)));
      (void)rect.transform();
    }
  });

  std::thread transformListThread([rect]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      EXPECT_TRUE(rect.setTransformList({TransformFunction::Rotate(iteration, Vector2d(1, 2))}));
      (void)rect.transformList();
    }
  });

  pathThread.join();
  lineThread.join();
  transformThread.join();
  transformListThread.join();

  EXPECT_GE(document.handle()->revision(), initialRevision + 4u * kIterations);
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesStyleLineAndPolySetters) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  SVGLineElement line = SVGLineElement::Create(document);
  SVGPolygonElement polygon = SVGPolygonElement::Create(document);
  SVGPolylineElement polyline = SVGPolylineElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kIterations = 100;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::thread styleThread([style]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      style.setType("text/css");
      style.setContents("rect { fill: red; }");
      (void)ReadElement(style, [](auto style) { return style.isCssType(); });
    }
  });

  std::thread lineThread([line]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      line.setX1(Lengthd(iteration));
      line.setY2(Lengthd(iteration + 1));
      ReadElement(line, [](auto line) {
        (void)line.x1();
        (void)line.y2();
      });
    }
  });

  std::thread polyThread([polygon, polyline]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      polygon.setPoints({Vector2d(iteration, 0.0), Vector2d(1.0, iteration), Vector2d(2.0, 2.0)});
      polyline.setPoints({Vector2d(0.0, iteration), Vector2d(iteration, 1.0)});
      (void)ReadElement(polygon, [](auto polygon) { return polygon.points().size(); });
      (void)ReadElement(polyline, [](auto polyline) { return polyline.points().size(); });
    }
  });

  styleThread.join();
  lineThread.join();
  polyThread.join();

  EXPECT_GE(document.handle()->revision(), initialRevision + 6u * kIterations);
  EXPECT_TRUE(ReadElement(style, [](auto style) { return style.isCssType(); }));
  EXPECT_EQ(ReadElement(polygon, [](auto polygon) { return polygon.points().size(); }), 3u);
  EXPECT_EQ(ReadElement(polyline, [](auto polyline) { return polyline.points().size(); }), 2u);
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesGradientAndStopSetters) {
  SVGDocument document;
  SVGLinearGradientElement linear = SVGLinearGradientElement::Create(document);
  SVGRadialGradientElement radial = SVGRadialGradientElement::Create(document);
  SVGStopElement stop = SVGStopElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kIterations = 100;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::thread linearThread([linear]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      linear.setX1(Lengthd(iteration));
      linear.setGradientTransform(Transform2d::Translate(Vector2d(iteration, iteration)));
      (void)ReadElement(linear, [](auto linear) { return linear.x1(); });
      (void)linear.gradientTransform();
    }
  });

  std::thread radialThread([radial]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      radial.setR(Lengthd(iteration + 1));
      radial.setFr(Lengthd(iteration));
      ReadElement(radial, [](auto radial) {
        (void)radial.r();
        (void)radial.fr();
      });
    }
  });

  std::thread stopThread([stop]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      stop.setOffset(static_cast<float>(iteration % 100) / 100.0f);
      stop.setStopColor(css::Color(css::RGBA(iteration % 255, 0, 255, 255)));
      stop.setStopOpacity(static_cast<double>(iteration % 100) / 100.0);
      (void)stop.computedStopOpacity();
    }
  });

  linearThread.join();
  radialThread.join();
  stopThread.join();

  EXPECT_GE(document.handle()->revision(), initialRevision + 7u * kIterations);
  EXPECT_TRUE(ReadElement(linear, [](auto linear) { return linear.x1().has_value(); }));
  EXPECT_TRUE(ReadElement(radial, [](auto radial) { return radial.r().has_value(); }));
  EXPECT_GE(ReadElement(stop, [](auto stop) { return stop.stopOpacity(); }), 0.0);
}

/// Under ThreadSanitizer this finds a write in the getters, which only hold read access.
TEST(SVGDocumentConcurrencyTests, FilterNumberListsAllowConcurrentReaders) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg">
    <filter>
      <feColorMatrix values="1 2"/>
      <feConvolveMatrix kernelMatrix="3 4"/>
      <feComponentTransfer><feFuncR tableValues="5 6"/></feComponentTransfer>
    </filter></svg>)",
                                            warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  const auto matrix = document.querySelector("feColorMatrix")->cast<SVGFEColorMatrixElement>();
  const auto convolve =
      document.querySelector("feConvolveMatrix")->cast<SVGFEConvolveMatrixElement>();
  const auto function = document.querySelector("feFuncR")->cast<SVGFEFuncRElement>();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::latch start(2);
  std::vector<std::thread> threads;
  for (int i = 0; i < 2; ++i) {
    threads.emplace_back([&] {
      start.arrive_and_wait();
      for (int iteration = 0; iteration < 100; ++iteration) {
        EXPECT_THAT(matrix.values().value(), testing::ElementsAre(1.0, 2.0));
        EXPECT_THAT(convolve.kernelMatrix().value(), testing::ElementsAre(3.0, 4.0));
        EXPECT_THAT(function.tableValues().value(), testing::ElementsAre(5.0, 6.0));
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesFilterAndPrimitiveSetters) {
  SVGDocument document;
  SVGFilterElement filter = SVGFilterElement::Create(document);
  SVGFEGaussianBlurElement blur = SVGFEGaussianBlurElement::Create(document);
  SVGFEOffsetElement offset = SVGFEOffsetElement::Create(document);
  filter.appendChild(blur);
  filter.appendChild(offset);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kIterations = 100;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::thread filterThread([filter]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      filter.setX(Lengthd(iteration));
      filter.setFilterUnits(iteration % 2 == 0 ? FilterUnits::UserSpaceOnUse
                                               : FilterUnits::ObjectBoundingBox);
      filter.setPrimitiveUnits(iteration % 2 == 0 ? PrimitiveUnits::UserSpaceOnUse
                                                  : PrimitiveUnits::ObjectBoundingBox);
      ReadElement(filter, [](auto filter) {
        (void)filter.x();
        (void)filter.filterUnits();
        (void)filter.primitiveUnits();
      });
    }
  });

  std::thread primitiveRegionThread([offset]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      offset.setX(Lengthd(iteration));
      offset.setResult(RcStringOrRef("offsetOut"));
      ReadElement(offset, [](auto offset) {
        (void)offset.x();
        (void)offset.result();
      });
    }
  });

  std::thread blurThread([blur]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      blur.setStdDeviation(iteration, iteration + 1);
      ReadElement(blur, [](auto blur) {
        (void)blur.stdDeviationX();
        (void)blur.stdDeviationY();
      });
    }
  });

  std::thread offsetThread([offset]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      offset.setOffset(iteration, -iteration);
      ReadElement(offset, [](auto offset) {
        (void)offset.dx();
        (void)offset.dy();
      });
    }
  });

  filterThread.join();
  primitiveRegionThread.join();
  blurThread.join();
  offsetThread.join();

  EXPECT_GE(document.handle()->revision(), initialRevision + 7u * kIterations);
  EXPECT_TRUE(ReadElement(offset, [](auto offset) { return offset.result().has_value(); }));
  EXPECT_GE(ReadElement(blur, [](auto blur) { return blur.stdDeviationY(); }), 0.0);
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesResourceElementSetters) {
  SVGDocument document;
  SVGPatternElement pattern = SVGPatternElement::Create(document);
  SVGMarkerElement marker = SVGMarkerElement::Create(document);
  SVGMaskElement mask = SVGMaskElement::Create(document);
  SVGSymbolElement symbol = SVGSymbolElement::Create(document);
  SVGImageElement image = SVGImageElement::Create(document);
  SVGUseElement use = SVGUseElement::Create(document);
  SVGClipPathElement clipPath = SVGClipPathElement::Create(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kIterations = 100;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::thread patternThread([pattern]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      pattern.setX(Lengthd(iteration));
      pattern.setPatternUnits(iteration % 2 == 0 ? PatternUnits::UserSpaceOnUse
                                                 : PatternUnits::ObjectBoundingBox);
      pattern.setPatternTransform(Transform2d::Translate(Vector2d(iteration, iteration)));
      pattern.setHref(RcStringOrRef("#basePattern"));
      ReadElement(pattern, [](auto pattern) {
        (void)pattern.x();
        (void)pattern.patternUnits();
      });
      (void)pattern.patternTransform();
    }
  });

  std::thread markerMaskThread([marker, mask, clipPath]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      marker.setMarkerWidth(Lengthd(iteration + 1.0));
      marker.setRefX(Lengthd(iteration));
      marker.setOrient(MarkerOrient::AngleDegrees(iteration));
      mask.setX(Lengthd(iteration));
      mask.setMaskUnits(iteration % 2 == 0 ? MaskUnits::UserSpaceOnUse
                                           : MaskUnits::ObjectBoundingBox);
      clipPath.setClipPathUnits(iteration % 2 == 0 ? ClipPathUnits::UserSpaceOnUse
                                                   : ClipPathUnits::ObjectBoundingBox);
      (void)ReadElement(marker, [](auto marker) { return marker.markerWidth(); });
      (void)ReadElement(mask, [](auto mask) { return mask.x(); });
      (void)ReadElement(clipPath, [](auto clipPath) { return clipPath.clipPathUnits(); });
    }
  });

  std::thread imageUseSymbolThread([image, use, symbol]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      image.setHref(RcStringOrRef("texture.png"));
      image.setX(Lengthd(iteration));
      use.setHref(RcString("#symbol"));
      use.setX(Lengthd(iteration));
      symbol.setX(Lengthd(iteration));
      symbol.setRefX(Lengthd(iteration));
      (void)ReadElement(image, [](auto image) { return image.href(); });
      (void)ReadElement(use, [](auto use) { return use.href(); });
      (void)ReadElement(symbol, [](auto symbol) { return symbol.refX(); });
    }
  });

  patternThread.join();
  markerMaskThread.join();
  imageUseSymbolThread.join();

  EXPECT_GE(document.handle()->revision(), initialRevision + 16u * kIterations);
  std::optional<RcString> patternHref =
      ReadElement(pattern, [](auto pattern) { return pattern.href(); });
  ASSERT_TRUE(patternHref.has_value());
  EXPECT_EQ(patternHref.value(), "#basePattern");
  EXPECT_EQ(ReadElement(image, [](auto image) { return image.href(); }), "texture.png");
  EXPECT_EQ(ReadElement(use, [](auto use) { return use.href(); }), "#symbol");
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomSerializesTextSetters) {
  SVGDocument document;
  SVGTextElement text = SVGTextElement::Create(document);
  SVGTSpanElement tspan = SVGTSpanElement::Create(document);
  SVGTextPathElement textPath = SVGTextPathElement::Create(document);
  text.appendChild(tspan);
  text.appendChild(textPath);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr int kIterations = 100;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::thread textThread([text]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      text.setX(Lengthd(iteration));
      text.setTextLength(Lengthd(iteration + 1));
      text.setLengthAdjust(iteration % 2 == 0 ? LengthAdjust::Spacing
                                              : LengthAdjust::SpacingAndGlyphs);
      text.appendText("x");
      ReadElement(text, [](auto text) {
        (void)text.x();
        (void)text.textLength();
        (void)text.textContent();
      });
    }
  });

  std::thread tspanThread([tspan]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      tspan.setDx(Lengthd(iteration));
      tspan.setDy(Lengthd(iteration + 1));
      tspan.setRotate(iteration);
      ReadElement(tspan, [](auto tspan) {
        (void)tspan.dx();
        (void)tspan.dy();
        (void)tspan.rotateList();
      });
    }
  });

  std::thread textPathThread([textPath]() mutable {
    for (int iteration = 0; iteration < kIterations; ++iteration) {
      textPath.setHref(RcStringOrRef("#path"));
      textPath.setStartOffset(Lengthd(iteration));
      textPath.appendText("p");
      ReadElement(textPath, [](auto textPath) {
        (void)textPath.href();
        (void)textPath.startOffset();
        (void)textPath.textContent();
      });
    }
  });

  textThread.join();
  tspanThread.join();
  textPathThread.join();

  EXPECT_GE(document.handle()->revision(), initialRevision + 10u * kIterations);
  EXPECT_FALSE(ReadElement(text, [](auto text) { return text.textContent().empty(); }));
  EXPECT_FALSE(ReadElement(textPath, [](auto textPath) { return textPath.textContent().empty(); }));
}

TEST(SVGDocumentConcurrencyTests, ConcurrentDomStressHasDeterministicFinalState) {
  SVGDocument document;
  SVGSVGElement root = document.svgElement();

  constexpr int kThreadCount = 8;
  constexpr int kIterations = 75;
  std::vector<SVGRectElement> rects;
  rects.reserve(kThreadCount);
  for (int index = 0; index < kThreadCount; ++index) {
    rects.push_back(SVGRectElement::Create(document));
    root.appendChild(rects.back());
  }

  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::atomic<bool> start = false;
  std::atomic<int> completedWriters = 0;
  std::atomic<bool> sawInvalidRead = false;
  const std::uint64_t initialRevision = document.handle()->revision();

  std::vector<std::thread> writers;
  writers.reserve(kThreadCount);
  for (int index = 0; index < kThreadCount; ++index) {
    writers.emplace_back([rect = rects[index], index, &start, &completedWriters]() mutable {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      for (int iteration = 0; iteration < kIterations; ++iteration) {
        rect.setX(Lengthd(index * 1000 + iteration));
        rect.setY(Lengthd(iteration));
        ReadElement(rect, [](auto rect) {
          (void)rect.x();
          (void)rect.y();
        });
      }

      completedWriters.fetch_add(1, std::memory_order_release);
    });
  }

  std::thread reader([rects, &start, &completedWriters, &sawInvalidRead]() mutable {
    while (!start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }

    while (completedWriters.load(std::memory_order_acquire) < kThreadCount) {
      for (SVGRectElement& rect : rects) {
        const bool valid = rect.withReadAccess(
            [](DocumentReadAccess&, EntityHandle handle) { return handle.valid(); });
        if (!valid) {
          sawInvalidRead.store(true, std::memory_order_relaxed);
        }
        ReadElement(rect, [](auto rect) {
          (void)rect.x();
          (void)rect.y();
        });
      }
    }
  });

  start.store(true, std::memory_order_release);

  for (std::thread& writer : writers) {
    writer.join();
  }
  reader.join();

  EXPECT_FALSE(sawInvalidRead.load(std::memory_order_relaxed));
  EXPECT_GE(document.handle()->revision(),
            initialRevision + static_cast<std::uint64_t>(kThreadCount * kIterations * 2));

  for (int index = 0; index < kThreadCount; ++index) {
    EXPECT_EQ(ReadElement(rects[index], [](auto rect) { return rect.x(); }),
              Lengthd(index * 1000 + kIterations - 1));
    EXPECT_EQ(ReadElement(rects[index], [](auto rect) { return rect.y(); }),
              Lengthd(kIterations - 1));
  }
}

// Regression test for the codex-flagged P1 self-deadlock in `ElementAnchor::release()`. When the
// last public handle to a *detached* `SVGElement` destructs *inside* a `withReadAccess` callback
// (a perfectly-normal API pattern: a detached element local going out of scope while the calling
// thread holds a read guard), the destructor's release() path used to unconditionally acquire
// `documentHandle_->write()`. In ConcurrentDom the writer drains all readers without supporting a
// read→write upgrade, so it would wait on the calling thread's own held read - hanging forever.
// The fix bails when the thread holds read-but-not-write (the opportunistic detached-node Collect
// happens on the next periodic Collect pass instead). If the deadlock regresses, this test hangs
// the entire `donner_svg_concurrency_tests` target until its bazel timeout fires.
TEST(SVGDocumentConcurrencyTests, ReleaseOfDetachedHandleInsideReadAccessDoesNotSelfDeadlock) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.remove();  // mark the element detached so release() takes the cleanup path
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  document.withReadAccess([&rect](DocumentReadAccess&) {
    // The last public handle is moved into the read-access scope; when `moved` destructs at the end
    // of this lambda the calling thread still holds the read guard. Without the fix this hangs.
    SVGRectElement moved = std::move(rect);
    (void)moved;
  });

  SUCCEED();  // reaching this line means release() did not self-deadlock
}

TEST(SVGDocumentConcurrencyTests, ElementEntityIdDoesNotTouchRegistryDuringConcurrentPoolCreation) {
  struct TagA {};
  struct TagB {};
  struct TagC {};
  struct TagD {};

  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.svgElement().appendChild(rect);
  const Entity expectedEntity = rect.unsafeEntityHandle().entity();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::atomic<bool> start = false;
  std::atomic<bool> writerDone = false;
  std::thread writer([&]() {
    while (!start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    DocumentWriteAccess access = document.writeAccess();
    (void)access;
    Registry& registry = document.registry();
    registry.emplace<TagA>(expectedEntity);
    registry.emplace<TagB>(expectedEntity);
    registry.emplace<TagC>(expectedEntity);
    registry.emplace<TagD>(expectedEntity);
    writerDone.store(true, std::memory_order_release);
  });

  start.store(true, std::memory_order_release);
  int iterations = 0;
  while (!writerDone.load(std::memory_order_acquire) || iterations < 64) {
    EXPECT_EQ(rect.entity(), expectedEntity);
    ++iterations;
  }
  writer.join();
}

TEST(SVGDocumentConcurrencyTests, ElementBelongsToRegistryMatchesOwningDocumentOnly) {
  SVGDocument doc1;
  SVGDocument doc2;
  SVGRectElement rect1 = SVGRectElement::Create(doc1);
  SVGRectElement rect2 = SVGRectElement::Create(doc2);

  EXPECT_TRUE(rect1.belongsToRegistry(&doc1.unsafeRegistry()));
  EXPECT_FALSE(rect1.belongsToRegistry(&doc2.unsafeRegistry()));
  EXPECT_FALSE(rect1.belongsToRegistry(nullptr));

  EXPECT_TRUE(rect2.belongsToRegistry(&doc2.unsafeRegistry()));
  EXPECT_FALSE(rect2.belongsToRegistry(&doc1.unsafeRegistry()));
  EXPECT_FALSE(rect2.belongsToRegistry(nullptr));
}

TEST(SVGDocumentConcurrencyTests, CanvasSizeSucceedsUnderContendedReadAccess) {
  SVGDocument document;
  document.svgElement().setWidth(Lengthd(10, Lengthd::Unit::Ex));
  document.svgElement().setHeight(Lengthd(5, Lengthd::Unit::Ex));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  DocumentReadAccess outerRead = document.readAccess();
  std::atomic<bool> competingReaderReady = false;
  std::atomic<bool> releaseCompetingReader = false;
  std::thread competingReader([document, &competingReaderReady, &releaseCompetingReader]() mutable {
    DocumentReadAccess competingRead = document.readAccess();
    (void)competingRead;
    competingReaderReady.store(true, std::memory_order_release);
    while (!releaseCompetingReader.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });

  while (!competingReaderReady.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  // Must not abort by attempting an implicit read->write upgrade under contention.
  const Vector2i size = document.canvasSize();
  EXPECT_THAT(size, testing::AllOf(testing::Field(&Vector2i::x, testing::Gt(0)),
                                   testing::Field(&Vector2i::y, testing::Gt(0))));
  EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());

  releaseCompetingReader.store(true, std::memory_order_release);
  competingReader.join();
}

TEST(SVGDocumentConcurrencyTests, PreparedCanvasSizeSupportsConcurrentDoubleRead) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>svg { width:100px; height:50px }</style>
    </svg>
  )svg",
                                            warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed).result();
  document.setCanvasSize(200, 200);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  DocumentReadAccess outerRead = document.readAccess();
  std::atomic<int> ready = 0;
  std::atomic<bool> start = false;
  Vector2i first, second;
  auto read = [&](Vector2i& output) {
    ready.fetch_add(1, std::memory_order_release);
    while (!start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    output = document.canvasSize();
  };
  std::thread firstReader(read, std::ref(first));
  std::thread secondReader(read, std::ref(second));
  while (ready.load(std::memory_order_acquire) != 2) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);
  firstReader.join();
  secondReader.join();

  EXPECT_EQ(first, Vector2i(200, 100));
  EXPECT_EQ(second, Vector2i(200, 100));
}

/// Document in concurrent mode with an animation of `#r` that begins at 2s and lasts 3s.
SVGDocument ParseConcurrentAnimation() {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
        <g><rect id="r"><set id="a" attributeName="x" to="1" begin="2s" dur="3s"/></rect></g>
      </svg>)svg",
      sink);
  EXPECT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed).result();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  return document;
}

/// Run \p callback in a read scope on this thread while a second thread also holds read access.
template <typename Callback>
void WithTwoReaders(SVGDocument document, Callback&& callback) {
  std::promise<void> otherIsReading;
  std::promise<void> release;
  std::thread other([&] {
    DocumentReadAccess access = document.readAccess();
    otherIsReading.set_value();
    release.get_future().wait();
  });
  otherIsReading.get_future().wait();
  document.withReadAccess([&](auto&) { callback(); });
  release.set_value();
  other.join();
}

TEST(SVGDocumentConcurrencyTests, AnimationClockAndDurationAllowOtherReaders) {
  SVGDocument document = ParseConcurrentAnimation();
  auto animation = document.querySelector("#a")->cast<SVGAnimationElement>();
  document.setTime(1);

  WithTwoReaders(document, [&] {
    EXPECT_THAT(animation.getCurrentTime(), testing::Eq(1.0));
    EXPECT_THAT(animation.getSimpleDuration(), testing::Optional(3.0));
  });

  animation.setAttribute("dur", "4s");
  WithTwoReaders(document,
                 [&] { EXPECT_THAT(animation.getSimpleDuration(), testing::Optional(4.0)); });
}

TEST(SVGDocumentConcurrencyDeathTest, AnimationTargetAndStartTimeRejectOtherReaders) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  SVGDocument document = ParseConcurrentAnimation();
  const auto animation = document.querySelector("#a")->cast<SVGAnimationElement>();

  EXPECT_DEATH(WithTwoReaders(document, [&] { (void)animation.targetElement(); }),
               "Cannot implicitly upgrade document read access");
  EXPECT_DEATH(WithTwoReaders(document, [&] { (void)animation.getStartTime(); }),
               "Cannot implicitly upgrade document read access");
}

TEST(SVGDocumentConcurrencyTests, AnimationQueriesFromSeveralThreads) {
  SVGDocument document = ParseConcurrentAnimation();
  const auto animation = document.querySelector("#a")->cast<SVGAnimationElement>();

  std::promise<void> start;
  const std::shared_future<void> started = start.get_future().share();
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&animation, started] {
      started.wait();
      for (int iteration = 0; iteration < 50; ++iteration) {
        const std::optional<SVGElement> target = animation.targetElement();
        ASSERT_THAT(target, testing::Ne(std::nullopt));
        EXPECT_THAT(target->id(), testing::Eq("r"));
        EXPECT_THAT(animation.getStartTime(), testing::Optional(2.0));
        EXPECT_THAT(animation.getSimpleDuration(), testing::Optional(3.0));
      }
    });
  }
  start.set_value();
  for (std::thread& thread : threads) {
    thread.join();
  }
}

class MockResourceLoader : public ResourceLoaderInterface {
public:
  using Result = std::variant<std::vector<uint8_t>, ResourceLoaderError>;
  MOCK_METHOD(Result, fetchExternalResource, (std::string_view url), (override));
};

/// A template, because SVGRectElement hides the getter of the base class.
template <typename ElementType>
double SplineWidth(const ElementType& element) {
  const std::optional<Path> spline = element.computedSpline();
  return spline ? spline->bounds().width() : 0.0;
}

double RectWidth(const SVGElement& element) {
  const auto rect = element.cast<SVGRectElement>();
  (void)rect.computedRx();
  return SplineWidth(rect);
}

double CircleWidth(const SVGElement& element) {
  const auto circle = element.cast<SVGCircleElement>();
  (void)circle.computedR();
  return SplineWidth(circle);
}

double EllipseWidth(const SVGElement& element) {
  const auto ellipse = element.cast<SVGEllipseElement>();
  (void)ellipse.computedCx();
  return SplineWidth(ellipse);
}

double ImageWidth(const SVGElement& element) {
  const auto image = element.cast<SVGImageElement>();
  (void)image.worldBounds();
  const std::optional<Box2d> bounds = image.computedBounds();
  return bounds ? bounds->width() : 0.0;
}

double LineWidth(const SVGElement& element) {
  return SplineWidth(element.cast<SVGLineElement>());
}

double HalfViewportWidth(const SVGElement& element) {
  const Expected<double, DomError> width =
      LengthToUserUnits(element, Lengthd(50, Lengthd::Unit::Percent), Lengthd::Extent::X);
  EXPECT_THAT(width, HoldsValue(testing::_));
  return width.value_or(0.0);
}

std::vector<uint8_t> AhemBytes() {
  std::ifstream file(
      Runfiles::instance().Rlocation("third_party/web-platform-tests/fonts/Ahem.ttf"),
      std::ios::binary);
  EXPECT_THAT(file.good(), testing::IsTrue());
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

/// Mark the sources of all font faces as trusted. The simple text backend uses no others.
void TrustFontSources(SVGDocument& document) {
  document.registry().view<components::StylesheetComponent>().each([](auto& sheet) {
    sheet.stylesheet.editFontFaces([](css::FontFace& face) {
      for (css::FontFaceSource& source : face.sources) {
        source.trusted = true;
      }
    });
  });
}

/// All views refer to string literals.
struct FontQueryCase {
  std::string_view name;
  std::string_view element;                    ///< Element `#a`, half as wide as its viewport.
  double (*width)(const SVGElement& element);  ///< Width reported by the getters of `#a`.
};

void PrintTo(const FontQueryCase& testCase, std::ostream* os) {
  *os << testCase.name;
}

/// Font queries that hold write access, so that they must not call the application.
class SVGConcurrentFontQueryTest : public testing::TestWithParam<FontQueryCase> {
protected:
  /// Parse \p content and the element of the case, inside a viewport of 10ex by 10ex.
  static SVGDocument Parse(const std::string& content,
                           std::unique_ptr<ResourceLoaderInterface> loader = nullptr) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    SVGDocument::Settings settings;
    settings.resourceLoader = std::move(loader);
    auto result = parser::SVGParser::ParseSVG(
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200" font-size="20">)" +
            content + R"(<svg width="10ex" height="10ex">)" + std::string(GetParam().element) +
            "</svg></svg>",
        warnings, parser::SVGParser::Options(), std::move(settings));
    EXPECT_THAT(result, NoParseError());
    return std::move(result).result();
  }

  static double Width(SVGDocument& document) {
    return document.withWriteAccess([&](DocumentWriteAccess&) {
      return GetParam().width(document.querySelector("#a").value());
    });
  }
};

TEST_P(SVGConcurrentFontQueryTest, PendingImagesStayPending) {
  SVGDocument plain = Parse("");
  const double expected = Width(plain);
  ASSERT_THAT(expected, testing::Gt(0));

  for (const std::string_view href :
       {"pending.png", "data:image/svg+xml;utf8,%3Csvg%20xmlns='http://www.w3.org/2000/svg'/%3E"}) {
    SCOPED_TRACE(href);
    SVGDocument document =
        Parse(R"(<image width="1" height="1" href=")" + std::string(href) + R"("/>)",
              std::make_unique<testing::StrictMock<MockResourceLoader>>());
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    EXPECT_THAT(Width(document), testing::DoubleNear(expected, 1e-6));
  }
}

TEST_P(SVGConcurrentFontQueryTest, PendingFontIsUsedAfterALaterLoad) {
  // Without font data an ex is half an em. In Ahem it is 0.8 em.
  constexpr double kWidthWithoutFont = 50;
  constexpr double kWidthWithFont = 80;

  auto ownedLoader = std::make_unique<testing::StrictMock<MockResourceLoader>>();
  MockResourceLoader& loader = *ownedLoader;
  SVGDocument document = Parse(
      "<style>@font-face { font-family: Pending; src: url(pending.ttf) } "
      "svg { font-family: Pending }</style>",
      std::move(ownedLoader));
  TrustFontSources(document);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  EXPECT_THAT(Width(document), testing::DoubleNear(kWidthWithoutFont, 1e-6));
  EXPECT_THAT(Width(document), testing::DoubleNear(kWidthWithoutFont, 1e-6));

  EXPECT_CALL(loader, fetchExternalResource(testing::Eq("pending.ttf")))
      .WillOnce(testing::Return(AhemBytes()));
  document.setThreadingMode(ThreadingMode::SingleThreaded);
  EXPECT_THAT(Width(document), testing::DoubleNear(kWidthWithFont, 1e-6));

  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  EXPECT_THAT(Width(document), testing::DoubleNear(kWidthWithFont, 1e-6));
}

TEST_P(SVGConcurrentFontQueryTest, InlineFontIgnoresWhiteSpaceBeforeItsUrl) {
  const std::string ahem = "data:font/ttf;base64," + EncodeBase64Data(AhemBytes());
  const auto widthWith = [](const std::string& url, ThreadingMode mode) {
    SVGDocument document = Parse("<style>@font-face { font-family: Inline; src: url(\"" + url +
                                     "\") } svg { font-family: Inline }</style>",
                                 std::make_unique<testing::StrictMock<MockResourceLoader>>());
    TrustFontSources(document);
    document.setThreadingMode(mode);
    return Width(document);
  };
  for (const ThreadingMode mode : {ThreadingMode::SingleThreaded, ThreadingMode::ConcurrentDom}) {
    SCOPED_TRACE(mode == ThreadingMode::ConcurrentDom ? "concurrent" : "single threaded");
    {
      SCOPED_TRACE("Ahem");
      EXPECT_THAT(widthWith(ahem, mode), testing::DoubleNear(80, 1e-6));
      EXPECT_THAT(widthWith(" " + ahem, mode), testing::DoubleNear(80, 1e-6));
    }
    {
      SCOPED_TRACE("short URL of an unusable font");
      const std::string shortUrl = "data:font/ttf;base64,dGVzdA==";
      EXPECT_THAT(widthWith(" " + shortUrl, mode),
                  testing::DoubleNear(widthWith(shortUrl, mode), 1e-6));
    }
  }
}

TEST_P(SVGConcurrentFontQueryTest, FontAfterAMissingLocalFontIsUsed) {
  const std::string url = "url(\"data:font/ttf;base64," + EncodeBase64Data(AhemBytes()) + "\")";
  for (const std::string_view separator : {",", ", ", ",\n  "}) {
    SCOPED_TRACE(testing::Message() << "separator '" << separator << "'");
    SVGDocument document =
        Parse("<style>@font-face { font-family: Inline; src: local(Missing)" +
              std::string(separator) + url + " } svg { font-family: Inline }</style>");
    TrustFontSources(document);
    EXPECT_THAT(Width(document), testing::DoubleNear(80, 1e-6));
  }
}

/// A document that uses one font face with the `src` list \p list.
SVGDocument ParseWithFontList(SVGDocument (*parse)(const std::string&,
                                                   std::unique_ptr<ResourceLoaderInterface>),
                              const std::string& list,
                              std::unique_ptr<ResourceLoaderInterface> loader) {
  SVGDocument document = parse("<style>@font-face { font-family: Listed; src: " + list +
                                   " } svg { font-family: Listed }</style>",
                               std::move(loader));
  TrustFontSources(document);
  return document;
}

TEST_P(SVGConcurrentFontQueryTest, InlineFontBeforeAnExternalOneIsUsedAtOnce) {
  const std::string ahem = "url(\"data:font/ttf;base64," + EncodeBase64Data(AhemBytes()) + "\")";
  for (const ThreadingMode mode : {ThreadingMode::ConcurrentDom, ThreadingMode::SingleThreaded}) {
    for (const std::string_view separator : {",", ", "}) {
      SCOPED_TRACE(testing::Message() << "separator '" << separator << "'");
      // The strict mock fails on every request.
      SVGDocument document =
          ParseWithFontList(&Parse, ahem + std::string(separator) + "url(later.ttf)",
                            std::make_unique<testing::StrictMock<MockResourceLoader>>());
      document.setThreadingMode(mode);
      EXPECT_THAT(Width(document), testing::DoubleNear(80, 1e-6));
      EXPECT_THAT(Width(document), testing::DoubleNear(80, 1e-6));
    }
  }
}

TEST_P(SVGConcurrentFontQueryTest, ExternalFontAfterUnusableDataWaitsForALaterLoad) {
  auto ownedLoader = std::make_unique<testing::StrictMock<MockResourceLoader>>();
  MockResourceLoader& loader = *ownedLoader;
  SVGDocument document = ParseWithFontList(
      &Parse, "url(\"data:font/ttf;base64,dGVzdA==\"), url(next.ttf), url(last.ttf)",
      std::move(ownedLoader));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  EXPECT_THAT(Width(document), testing::DoubleNear(50, 1e-6));
  EXPECT_THAT(Width(document), testing::DoubleNear(50, 1e-6));

  EXPECT_CALL(loader, fetchExternalResource(testing::Eq("next.ttf")))
      .WillOnce(testing::Return(AhemBytes()));
  document.setThreadingMode(ThreadingMode::SingleThreaded);
  EXPECT_THAT(Width(document), testing::DoubleNear(80, 1e-6));

  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  EXPECT_THAT(Width(document), testing::DoubleNear(80, 1e-6));
}

TEST_P(SVGConcurrentFontQueryTest, FirstQueriesOfTwoThreadsAgree) {
  SVGDocument plain = Parse("");
  const double expected = Width(plain);

  SVGDocument document = Parse(R"(<image width="1" height="1" href="pending.png"/>)",
                               std::make_unique<testing::StrictMock<MockResourceLoader>>());
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  std::latch start(2);
  const auto query = [&start, document]() mutable {
    start.arrive_and_wait();
    return Width(document);
  };
  std::future<double> first = std::async(std::launch::async, query);
  std::future<double> second = std::async(std::launch::async, query);
  EXPECT_THAT(first.get(), testing::DoubleNear(expected, 1e-6));
  EXPECT_THAT(second.get(), testing::DoubleNear(expected, 1e-6));
}

INSTANTIATE_TEST_SUITE_P(
    Elements, SVGConcurrentFontQueryTest,
    testing::Values(
        FontQueryCase{"rect", R"(<rect id="a" width="50%" height="1"/>)", &RectWidth},
        FontQueryCase{"circle", R"(<circle id="a" r="25%"/>)", &CircleWidth},
        FontQueryCase{"ellipse", R"(<ellipse id="a" rx="25%" ry="1"/>)", &EllipseWidth},
        FontQueryCase{"image", R"(<image id="a" width="50%" height="1"/>)", &ImageWidth},
        FontQueryCase{"line", R"(<line id="a" x2="50%"/>)", &LineWidth},
        FontQueryCase{"font_size_in_ex", R"(<rect id="a" font-size="1ex" width="5em" height="1"/>)",
                      &RectWidth},
        FontQueryCase{"length", R"(<g id="a"/>)", &HalfViewportWidth}),
    [](const testing::TestParamInfo<FontQueryCase>& info) { return std::string(info.param.name); });

// Starts a reader when the element is in the tree but not built yet. The reader has to wait.
TEST(SVGDocumentConcurrencyTests, ReaderNeverSeesAnInsertedXmlElementBeforeItIsBuilt) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  SVGDocument document =
      parser::SVGParser::ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)", sink).result();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode root = xml::XMLNode::TryCast(document.svgElement().unsafeEntityHandle()).value();
  const xml::XMLNode rect = xml::XMLNode::CreateElementNode(xmlDocument, "rect");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::thread reader;
  std::promise<bool> isBuilt;
  std::future<bool> isBuiltFuture = isBuilt.get_future();
  auto& context = document.unsafeRegistry().ctx().get<donner::components::TreeMutationContext>();
  context.directChange = [&, next = context.directChange](const std::function<void()>& change,
                                                          const xml::XMLMutation& mutation) {
    next(
        [&] {
          change();
          reader = std::thread(
              [&] { isBuilt.set_value(document.svgElement().firstChild().has_value()); });
          // Without the lock, the reader finishes here. With it, this wait always times out.
          (void)isBuiltFuture.wait_for(std::chrono::milliseconds(100));
        },
        mutation);
  };
  root.appendChild(rect);
  ASSERT_TRUE(reader.joinable());
  reader.join();
  EXPECT_TRUE(isBuiltFuture.get());
}

TEST(SVGDocumentConcurrencyTests, XLinkHrefAccessorsHoldReadGuardWithoutOuterAccess) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  SVGDocument document = parser::SVGParser::ParseSVG(
                             R"(<svg xmlns="http://www.w3.org/2000/svg"
                                     xmlns:xl="http://www.w3.org/1999/xlink">
                                  <filter id="f">
                                    <feImage id="fe-xlink" xl:href="#a"/>
                                    <feImage id="fe-empty"/>
                                  </filter>
                                  <animateMotion>
                                    <mpath id="mp-xlink" xl:href="#p"/>
                                    <mpath id="mp-empty"/>
                                  </animateMotion>
                                </svg>)",
                             sink)
                             .result();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  const auto feXlink = document.querySelector("#fe-xlink")->cast<SVGFEImageElement>();
  const auto feEmpty = document.querySelector("#fe-empty")->cast<SVGFEImageElement>();
  const auto mpXlink = document.querySelector("#mp-xlink")->cast<SVGMPathElement>();
  const auto mpEmpty = document.querySelector("#mp-empty")->cast<SVGMPathElement>();

  EXPECT_EQ(feXlink.href(), "#a");
  EXPECT_EQ(feEmpty.href(), "");
  EXPECT_EQ(mpXlink.href(), std::optional<RcString>("#p"));
  EXPECT_EQ(mpEmpty.href(), std::nullopt);
}

TEST(SVGDocumentConcurrencyTests, TextGettersLoadExternalFontOutsideWriteAccess) {
  class RecordingLoader : public ResourceLoaderInterface {
  public:
    RecordingLoader(std::vector<uint8_t> fontBytes, std::function<void(std::string_view)> onFetch)
        : fontBytes_(std::move(fontBytes)), onFetch_(std::move(onFetch)) {}

    std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
        std::string_view url) override {
      onFetch_(url);
      if (url == "external.ttf") {
        return fontBytes_;
      }
      return ResourceLoaderError::NotFound;
    }

  private:
    std::vector<uint8_t> fontBytes_;
    std::function<void(std::string_view)> onFetch_;
  };

  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="80">
      <style>@font-face { font-family: ExternalAhem; src: url(external.ttf); }</style>
      <image width="2" height="2" href="pending.png"/>
      <text x="10" y="40" font-family="ExternalAhem" font-size="20">iiii</text>
    </svg>
  )svg";

  const std::vector<uint8_t> ahem = AhemBytes();
  auto parseWith = [&](std::unique_ptr<ResourceLoaderInterface> loader, ThreadingMode mode) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    SVGDocument::Settings settings;
    settings.resourceLoader = std::move(loader);
    auto parsed = parser::SVGParser::ParseSVG(kSource, warnings, parser::SVGParser::Options(),
                                              std::move(settings));
    EXPECT_THAT(parsed, NoParseError());
    SVGDocument doc = std::move(parsed.result());
    TrustFontSources(doc);
    doc.setThreadingMode(mode);
    return doc;
  };

  // Single-threaded reference length with the external Ahem font loaded.
  SVGDocument reference =
      parseWith(std::make_unique<RecordingLoader>(ahem, [](std::string_view) {}),
                ThreadingMode::SingleThreaded);
  const double expectedLength =
      reference.querySelector("text")->cast<SVGTextElement>().getComputedTextLength();
  ASSERT_GT(expectedLength, 0.0);

  // ConcurrentDom with no outer access held: text getters must load external.ttf outside write
  // access, match the single-threaded length, and not trigger a fetch for unrelated pending.png.
  std::atomic<bool> sawFontFetch = false;
  std::atomic<bool> sawWriteAccess = false;
  std::atomic<bool> sawImageFetch = false;
  SVGDocument document;
  auto loader = std::make_unique<RecordingLoader>(ahem, [&](std::string_view url) {
    if (document.handle()->currentThreadHasWriteAccess()) {
      sawWriteAccess.store(true, std::memory_order_relaxed);
    }
    if (url == "external.ttf") {
      sawFontFetch.store(true, std::memory_order_relaxed);
    } else if (url == "pending.png") {
      sawImageFetch.store(true, std::memory_order_relaxed);
    }
  });
  document = parseWith(std::move(loader), ThreadingMode::ConcurrentDom);

  SVGTextElement text = document.querySelector("text")->cast<SVGTextElement>();
  EXPECT_DOUBLE_EQ(text.getComputedTextLength(), expectedLength)
      << "ConcurrentDom text getter must load and apply external.ttf";
  EXPECT_EQ(text.getNumberOfChars(), 4);
  EXPECT_THAT(text.getSubStringLength(0, 2), HoldsValue(testing::_));
  EXPECT_FALSE(text.inkBoundingBox().isEmpty());
  EXPECT_TRUE(sawFontFetch.load(std::memory_order_relaxed))
      << "Expected external.ttf fetch during ConcurrentDom text getter";
  EXPECT_FALSE(sawWriteAccess.load(std::memory_order_relaxed))
      << "ResourceLoader must never run while document write access is held";
  EXPECT_FALSE(sawImageFetch.load(std::memory_order_relaxed))
      << "Text getters must not fetch unrelated external images";

  // Verify convertToPath() also works cleanly on a fresh ConcurrentDom document.
  std::atomic<bool> pathSawFontFetch = false;
  std::atomic<bool> pathSawWriteAccess = false;
  SVGDocument pathDoc;
  auto pathLoader = std::make_unique<RecordingLoader>(ahem, [&](std::string_view url) {
    if (pathDoc.handle()->currentThreadHasWriteAccess()) {
      pathSawWriteAccess.store(true, std::memory_order_relaxed);
    }
    if (url == "external.ttf") {
      pathSawFontFetch.store(true, std::memory_order_relaxed);
    }
  });
  pathDoc = parseWith(std::move(pathLoader), ThreadingMode::ConcurrentDom);
  SVGTextElement pathText = pathDoc.querySelector("text")->cast<SVGTextElement>();
  EXPECT_FALSE(pathText.convertToPath().empty())
      << "convertToPath() must return outlines after loading external.ttf";
  EXPECT_TRUE(pathSawFontFetch.load(std::memory_order_relaxed));
  EXPECT_FALSE(pathSawWriteAccess.load(std::memory_order_relaxed));
}

}  // namespace
}  // namespace donner::svg
