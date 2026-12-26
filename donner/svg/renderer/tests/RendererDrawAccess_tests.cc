/**
 * @file Tests of the document access that `draw()` takes. The caller needs none, a caller that
 * already holds access keeps it, and a concurrent-DOM frame is replayed without any.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <latch>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererTinySkia.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg {
namespace {

constexpr std::string_view kRedRect = R"(<rect width="9" height="9" fill="red"/>)";
constexpr std::string_view kBlueRect = R"(<rect width="9" height="9" fill="blue"/>)";
constexpr std::string_view kWideRect = R"(<rect width="14" height="9" fill="red"/>)";

/// What a single-threaded document with \p fragment draws.
RendererBitmap Reference(std::string_view fragment) {
  SVGDocument document = instantiateSubtree(fragment);
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

class RendererDrawAccessTest : public testing::TestWithParam<ThreadingMode> {
protected:
  /// A document with \p fragment in the threading mode under test.
  static SVGDocument MakeDocument(std::string_view fragment) {
    SVGDocument document = instantiateSubtree(fragment);
    document.setThreadingMode(GetParam());
    return document;
  }

  /// Whether the document tracks access at all in the threading mode under test.
  static bool TracksAccess() { return GetParam() == ThreadingMode::ConcurrentDom; }
};

TEST_P(RendererDrawAccessTest, CallerNeedsNoAccess) {
  SVGDocument document = MakeDocument(kRedRect);
  Renderer renderer;
  renderer.draw(document);
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kRedRect),
                                       "draw_without_access",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererDrawAccessTest, CallerWithAWarningSinkNeedsNoAccess) {
  SVGDocument document = MakeDocument(kRedRect);
  Renderer renderer;
  ParseWarningSink warnings;
  renderer.draw(document, warnings);
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kRedRect),
                                       "draw_with_warning_sink_without_access",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererDrawAccessTest, LaterDrawShowsAChangedOutline) {
  SVGDocument document = MakeDocument(kRedRect);
  std::optional<SVGElement> rect = document.querySelector("rect");
  ASSERT_THAT(rect, testing::Ne(std::nullopt));
  Renderer renderer;
  renderer.draw(document);
  rect->setAttribute("width", "14");
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kWideRect),
                                       "draw_after_outline_change",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererDrawAccessTest, CallerKeepsItsWriteAccess) {
  SVGDocument document = MakeDocument(kRedRect);
  Renderer renderer;
  {
    const DocumentWriteAccess access = document.writeAccess();
    renderer.draw(document);
    EXPECT_EQ(document.handle()->currentThreadHasWriteAccess(), TracksAccess());
  }
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kRedRect),
                                       "draw_under_write_access",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererDrawAccessTest, OnlyReaderKeepsItsReadAccess) {
  SVGDocument document = MakeDocument(kRedRect);
  Renderer renderer;
  {
    const DocumentReadAccess access = document.readAccess();
    renderer.draw(document);
    EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
    EXPECT_EQ(document.handle()->currentThreadHasAccess(), TracksAccess());
  }
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kRedRect),
                                       "draw_under_read_access",
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(ThreadingModes, RendererDrawAccessTest,
                         testing::Values(ThreadingMode::SingleThreaded,
                                         ThreadingMode::ConcurrentDom),
                         [](const testing::TestParamInfo<ThreadingMode>& info) {
                           return info.param == ThreadingMode::ConcurrentDom ? "ConcurrentDom"
                                                                             : "SingleThreaded";
                         });

/// Records whether the drawing thread holds document access when a frame starts. If it does not,
/// changes the document from another thread there and waits for that change.
class MutateAtFrameStart : public RendererTinySkia {
public:
  MutateAtFrameStart(SVGDocument& document, SVGElement element)
      : document_(document), element_(std::move(element)) {}

  void beginFrame(const RenderViewport& viewport) override {
    ++frames;
    heldAccess = document_.handle()->currentThreadHasAccess();
    if (!heldAccess) {
      std::thread([this] { element_.setAttribute("fill", "blue"); }).join();
    }
    RendererTinySkia::beginFrame(viewport);
  }

  int frames = 0;           ///< Frames begun.
  bool heldAccess = false;  ///< Whether the drawing thread held document access at frame start.

private:
  SVGDocument& document_;
  SVGElement element_;
};

TEST(RendererDrawAccessConcurrentTest, FrameIsReplayedWithoutDocumentAccess) {
  SVGDocument expectedDocument = instantiateSubtree(kRedRect);
  RendererTinySkia reference;
  reference.draw(expectedDocument);

  for (const bool retained : {false, true}) {
    SCOPED_TRACE(testing::Message() << "retained spans " << retained);
    SVGDocument document = instantiateSubtree(kRedRect);
    std::optional<SVGElement> rect = document.querySelector("rect");
    ASSERT_THAT(rect, testing::Ne(std::nullopt));
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    MutateAtFrameStart renderer(document, *rect);
    renderer.setRetainedSpansEnabled(retained);
    renderer.draw(document);

    EXPECT_EQ(renderer.frames, 1);
    EXPECT_FALSE(renderer.heldAccess);
    EXPECT_THAT(rect->getAttribute("fill"), testing::Optional(RcString("blue")));
    editor::tests::CompareBitmapToBitmap(
        renderer.takeSnapshot(), reference.takeSnapshot(),
        std::string("draw_replayed_without_access_") + (retained ? "retained" : "plain"),
        editor::tests::PixelmatchIdentityParams());
  }
}

/// Read access that cannot be upgraded aborts the draw with a message that names the cause.
TEST(RendererDrawAccessDeathTest, ReadAccessNextToAnotherReaderAborts) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  SVGDocument document = instantiateSubtree(kRedRect);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  EXPECT_DEATH(
      {
        std::latch otherReads(1);
        std::latch drawn(1);
        std::thread other([&] {
          const DocumentReadAccess access = document.readAccess();
          otherReads.count_down();
          drawn.wait();
        });
        otherReads.wait();
        const DocumentReadAccess access = document.readAccess();
        Renderer renderer;
        renderer.draw(document);
        drawn.count_down();
        other.join();
      },
      "Cannot implicitly upgrade document read access");
}

/// Two threads draw one document while a third changes its fill. The changes start once both have
/// drawn a frame, and both go on drawing during the changes. Every frame shows the document before
/// or after a change, and a later draw shows the last change.
TEST(RendererDrawAccessConcurrentTest, SeveralThreadsDrawAndChangeOneDocument) {
  constexpr int kChanges = 20;
  // The document lock is not fair, so the drawing threads must not wait for the changes forever.
  constexpr int kMaxFrames = 200;
  const RendererBitmap red = Reference(kRedRect);
  const RendererBitmap blue = Reference(kBlueRect);

  SVGDocument document = instantiateSubtree(kRedRect);
  std::optional<SVGElement> rect = document.querySelector("rect");
  ASSERT_THAT(rect, testing::Ne(std::nullopt));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::latch bothDrewAFrame(2);
  std::atomic<bool> changesDone = false;
  std::vector<RendererBitmap> frames[2];
  const auto drawFrames = [&](std::vector<RendererBitmap>& out) {
    Renderer renderer;
    renderer.draw(document);
    out.push_back(renderer.takeSnapshot());
    bothDrewAFrame.count_down();
    for (int i = 0; i < kMaxFrames && !changesDone.load(std::memory_order_acquire); ++i) {
      renderer.draw(document);
      out.push_back(renderer.takeSnapshot());
    }
  };
  std::thread first(drawFrames, std::ref(frames[0]));
  std::thread second(drawFrames, std::ref(frames[1]));
  std::thread writer([&] {
    bothDrewAFrame.wait();
    for (int i = 0; i < kChanges; ++i) {
      rect->setAttribute("fill", i % 2 == 0 ? "red" : "blue");
    }
    changesDone.store(true, std::memory_order_release);
  });
  first.join();
  second.join();
  writer.join();

  for (const std::vector<RendererBitmap>& threadFrames : frames) {
    for (const RendererBitmap& frame : threadFrames) {
      ASSERT_FALSE(frame.pixels.empty());
      const bool isBlue = frame.pixels[2] > frame.pixels[0];
      editor::tests::CompareBitmapToBitmap(frame, isBlue ? blue : red, "frame_during_changes",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }

  Renderer renderer;
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), blue, "frame_after_changes",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererDrawAccessConcurrentTest, AtlasRenderInOppositeOrdersDoesNotDeadlock) {
  auto makeDoc = [](std::string_view fragment) {
    SVGDocument document = instantiateSubtree(fragment, {}, Vector2i(16, 16));
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    return document;
  };

  struct SharedState {
    std::array<SVGDocument, 4> docs;
    SVGDocument* docLow = nullptr;
    SVGDocument* docMid1 = nullptr;
    SVGDocument* docMid2 = nullptr;
    SVGDocument* docHigh = nullptr;
    std::array<AtlasDocumentPlacement, 3> order1{};
    std::array<AtlasDocumentPlacement, 3> order2{};
    std::promise<RendererBitmap> p1;
    std::promise<RendererBitmap> p2;
    std::latch started{2};
  };

  auto state = std::make_shared<SharedState>();
  state->docs = {makeDoc(R"(<rect width="16" height="16" fill="red"/>)"),
                 makeDoc(R"(<rect width="16" height="16" fill="blue"/>)"),
                 makeDoc(R"(<rect width="16" height="16" fill="green"/>)"),
                 makeDoc(R"(<rect width="16" height="16" fill="yellow"/>)")};
  std::array<SVGDocument*, 4> sortedDocs = {&state->docs[0], &state->docs[1], &state->docs[2],
                                            &state->docs[3]};
  std::sort(sortedDocs.begin(), sortedDocs.end(),
            [](const SVGDocument* lhs, const SVGDocument* rhs) {
              return std::less<const DocumentState*>{}(lhs->handle().get(), rhs->handle().get());
            });
  state->docLow = sortedDocs[0];
  state->docMid1 = sortedDocs[1];
  state->docMid2 = sortedDocs[2];
  state->docHigh = sortedDocs[3];

  state->order1 = {{{state->docLow, Vector2i(0, 0)},
                    {state->docMid1, Vector2i(16, 0)},
                    {state->docHigh, Vector2i(32, 0)}}};
  state->order2 = {{{state->docHigh, Vector2i(0, 0)},
                    {state->docMid2, Vector2i(16, 0)},
                    {state->docLow, Vector2i(32, 0)}}};

  Renderer refRenderer1;
  const RendererBitmap expected1 =
      RenderDocumentsToAtlasBitmap(refRenderer1, state->order1, Vector2i(48, 16));
  Renderer refRenderer2;
  const RendererBitmap expected2 =
      RenderDocumentsToAtlasBitmap(refRenderer2, state->order2, Vector2i(48, 16));

  const std::uint64_t lowBefore = state->docLow->handle()->accessDiagnostics().writeLocksAcquired;

  std::future<RendererBitmap> f1 = state->p1.get_future();
  std::future<RendererBitmap> f2 = state->p2.get_future();
  std::thread t1;
  std::thread t2;

  {
    const DocumentReadAccess holdMid1 = state->docMid1->readAccess();
    const DocumentReadAccess holdMid2 = state->docMid2->readAccess();

    t1 = std::thread([state] {
      Renderer renderer;
      state->started.count_down();
      state->p1.set_value(RenderDocumentsToAtlasBitmap(renderer, state->order1, Vector2i(48, 16)));
    });
    t2 = std::thread([state] {
      Renderer renderer;
      state->started.count_down();
      state->p2.set_value(RenderDocumentsToAtlasBitmap(renderer, state->order2, Vector2i(48, 16)));
    });
    state->started.wait();

    // Wait for a thread to lock docLow and block on a reader guard before releasing.
    bool lowLocked = false;
    const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < waitDeadline) {
      lowLocked = state->docLow->handle()->accessDiagnostics().writeLocksAcquired > lowBefore;
      if (lowLocked) {
        break;
      }
      std::this_thread::yield();
    }
    EXPECT_TRUE(lowLocked) << "thread 1 did not acquire docLow before releasing reader guards";
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  const bool done1 = f1.wait_until(deadline) == std::future_status::ready;
  const bool done2 = f2.wait_until(deadline) == std::future_status::ready;
  EXPECT_TRUE(done1) << "atlas thread 1 deadlocked";
  EXPECT_TRUE(done2) << "atlas thread 2 deadlocked";
  if (!done1 || !done2) {
    // Shared state is owned by shared_ptr, so detaching on a deadlock regression cannot UAF.
    if (done1) {
      t1.join();
    } else {
      t1.detach();
    }
    if (done2) {
      t2.join();
    } else {
      t2.detach();
    }
    return;
  }

  t1.join();
  t2.join();
  editor::tests::CompareBitmapToBitmap(f1.get(), expected1, "atlas_order1",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(f2.get(), expected2, "atlas_order2",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererDrawAccessConcurrentTest, AtlasRenderDuplicateAndOppositeOrderSequentialForTsan) {
  auto makeDoc = [](std::string_view fragment) {
    SVGDocument document = instantiateSubtree(fragment, {}, Vector2i(16, 16));
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    return document;
  };
  SVGDocument docA = makeDoc(R"(<rect width="16" height="16" fill="red"/>)");
  SVGDocument docB = makeDoc(R"(<rect width="16" height="16" fill="blue"/>)");
  SVGDocument docACopy = docA;

  const AtlasDocumentPlacement orderAB[] = {{&docA, Vector2i(0, 0)}, {&docB, Vector2i(16, 0)}};
  const AtlasDocumentPlacement orderBA[] = {{&docB, Vector2i(0, 0)}, {&docA, Vector2i(16, 0)}};
  const AtlasDocumentPlacement orderAA[] = {{&docA, Vector2i(0, 0)}, {&docA, Vector2i(16, 0)}};
  const AtlasDocumentPlacement orderAliased[] = {{&docA, Vector2i(0, 0)},
                                                 {&docACopy, Vector2i(16, 0)}};

  Renderer r1;
  std::thread t1(
      [&] { EXPECT_FALSE(RenderDocumentsToAtlasBitmap(r1, orderAB, Vector2i(32, 16)).empty()); });
  t1.join();

  Renderer r2;
  std::thread t2(
      [&] { EXPECT_FALSE(RenderDocumentsToAtlasBitmap(r2, orderBA, Vector2i(32, 16)).empty()); });
  t2.join();

  Renderer r3;
  EXPECT_FALSE(RenderDocumentsToAtlasBitmap(r3, orderAA, Vector2i(32, 16)).empty());

  const std::uint64_t locksBefore = docA.handle()->accessDiagnostics().writeLocksAcquired;
  Renderer r4;
  EXPECT_FALSE(RenderDocumentsToAtlasBitmap(r4, orderAliased, Vector2i(32, 16)).empty());
  EXPECT_EQ(docA.handle()->accessDiagnostics().writeLocksAcquired - locksBefore, 1u);
}

TEST(RendererDrawAccessConcurrentTest, AtlasRenderReleasesMultipleDocumentWriteLocks) {
  auto makeDoc = [](std::string_view fragment) {
    SVGDocument document = instantiateSubtree(fragment, {}, Vector2i(16, 16));
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    return document;
  };
  std::array<SVGDocument, 3> docs = {
      makeDoc(R"(<rect width="16" height="16" fill="red"/>)"),
      makeDoc(R"(<rect width="16" height="16" fill="green"/>)"),
      makeDoc(R"(<rect width="16" height="16" fill="blue"/>)"),
  };
  const AtlasDocumentPlacement placements[] = {
      {&docs[0], Vector2i(0, 0)},
      {&docs[1], Vector2i(16, 0)},
      {&docs[2], Vector2i(32, 0)},
  };

  Renderer renderer;
  const RendererBitmap bitmap =
      RenderDocumentsToAtlasBitmap(renderer, placements, Vector2i(48, 16));
  EXPECT_FALSE(bitmap.empty());
  EXPECT_EQ(bitmap.dimensions, Vector2i(48, 16));
  for (std::size_t i = 0; i < docs.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_FALSE(docs[i].handle()->currentThreadHasWriteAccess());
    EXPECT_FALSE(docs[i].handle()->accessDiagnostics().writeLockHeld);
  }
}

}  // namespace
}  // namespace donner::svg
