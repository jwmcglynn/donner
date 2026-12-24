/**
 * @file Tests of the document access that `draw()` takes. The caller needs none, a caller that
 * already holds access keeps it, and a concurrent-DOM frame is replayed without any.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <functional>
#include <latch>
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

}  // namespace
}  // namespace donner::svg
