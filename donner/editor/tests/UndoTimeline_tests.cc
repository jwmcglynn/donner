#include "donner/editor/UndoTimeline.h"

#include <cstdint>

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::editor {
namespace {

constexpr std::string_view kTrivialSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
         <rect id="r1" x="10" y="10" width="20" height="20" fill="red"/>
       </svg>)";

svg::SVGDocument ParseOrDie() {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  auto result = svg::parser::SVGParser::ParseSVG(kTrivialSvg, sink);
  EXPECT_FALSE(result.hasError());
  return std::move(result.result());
}

svg::SVGElement FirstRect(svg::SVGDocument& doc) {
  auto element = doc.querySelector("#r1");
  EXPECT_TRUE(element.has_value());
  return *element;
}

TEST(UndoTimelineTest, EmptyByDefault) {
  UndoTimeline timeline;
  EXPECT_FALSE(timeline.canUndo());
  EXPECT_EQ(timeline.entryCount(), 0u);
  EXPECT_FALSE(timeline.undo().has_value());
}

TEST(UndoTimelineTest, CaptureSnapshotRoundTripsThroughApply) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);
  auto graphics = rect.cast<svg::SVGGraphicsElement>();

  // Initial transform is identity; capture it.
  const UndoSnapshot initial = captureTransformSnapshot(rect);

  // Move the element.
  const Transform2d moved = Transform2d::Translate(Vector2d(50.0, 70.0));
  graphics.setTransform(moved);
  EXPECT_DOUBLE_EQ(graphics.transform().data[4], 50.0);
  EXPECT_DOUBLE_EQ(graphics.transform().data[5], 70.0);

  // Applying the initial snapshot must round-trip us back.
  applySnapshot(initial);
  EXPECT_DOUBLE_EQ(graphics.transform().data[4], 0.0);
  EXPECT_DOUBLE_EQ(graphics.transform().data[5], 0.0);
}

TEST(UndoTimelineTest, RecordAppendsAnEntry) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);

  UndoTimeline timeline;

  UndoSnapshot before{.element = rect, .transform = Transform2d()};
  UndoSnapshot after{.element = rect, .transform = Transform2d::Translate(Vector2d(10, 0))};

  timeline.record("Move", before, after);

  EXPECT_EQ(timeline.entryCount(), 1u);
  EXPECT_TRUE(timeline.canUndo());
  ASSERT_TRUE(timeline.nextUndoLabel().has_value());
  EXPECT_EQ(*timeline.nextUndoLabel(), "Move");
}

TEST(UndoTimelineTest, UndoRestoresBeforeStateAndAppendsUndoEntry) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);
  auto graphics = rect.cast<svg::SVGGraphicsElement>();

  UndoTimeline timeline;

  const Transform2d startXform = graphics.transform();
  const Transform2d movedXform = Transform2d::Translate(Vector2d(25, 40));

  // Move the element and record the drag.
  graphics.setTransform(movedXform);
  timeline.record("Move", UndoSnapshot{.element = rect, .transform = startXform},
                  UndoSnapshot{.element = rect, .transform = movedXform});

  // Undo should restore the start state and leave the timeline with two
  // entries (original + undo).
  auto restored = timeline.undo();
  ASSERT_TRUE(restored.has_value());
  applySnapshot(*restored);

  EXPECT_DOUBLE_EQ(graphics.transform().data[4], startXform.data[4]);
  EXPECT_DOUBLE_EQ(graphics.transform().data[5], startXform.data[5]);
  EXPECT_EQ(timeline.entryCount(), 2u);
  EXPECT_TRUE(timeline.canRedo());
}

// The revision changes with every change to the history and with nothing else.
TEST(UndoTimelineTest, RevisionChangesWithTheHistory) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);
  UndoTimeline timeline;
  const UndoSnapshot snapshot{.element = rect, .transform = Transform2d()};
  std::uint64_t revision = timeline.revision();
  const auto changed = [&timeline, &revision] {
    const bool different = timeline.revision() != revision;
    revision = timeline.revision();
    return different;
  };

  EXPECT_THAT(timeline.undo(), testing::Eq(std::nullopt));
  EXPECT_FALSE(changed()) << "nothing to undo";
  timeline.record("Move", snapshot, snapshot);
  EXPECT_TRUE(changed()) << "record";
  ASSERT_THAT(timeline.undo(), testing::Ne(std::nullopt));
  EXPECT_TRUE(changed()) << "undo";
  ASSERT_THAT(timeline.redo(), testing::Ne(std::nullopt));
  EXPECT_TRUE(changed()) << "redo";
  timeline.beginTransaction("Edit", snapshot);
  EXPECT_FALSE(changed()) << "an open transaction";
  timeline.commitTransaction(snapshot);
  EXPECT_TRUE(changed()) << "commit";
  timeline.clear();
  EXPECT_TRUE(changed()) << "clear";
}

TEST(UndoTimelineTest, RedoRestoresMostRecentUndo) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);
  auto graphics = rect.cast<svg::SVGGraphicsElement>();

  UndoTimeline timeline;

  const Transform2d a = graphics.transform();
  const Transform2d b = Transform2d::Translate(Vector2d(30, 50));

  graphics.setTransform(b);
  timeline.record("Move", UndoSnapshot{.element = rect, .transform = a},
                  UndoSnapshot{.element = rect, .transform = b});
  EXPECT_FALSE(timeline.canRedo());

  auto undone = timeline.undo();
  ASSERT_TRUE(undone.has_value());
  applySnapshot(*undone);
  ASSERT_TRUE(timeline.canRedo());

  auto redone = timeline.redo();
  ASSERT_TRUE(redone.has_value());
  applySnapshot(*redone);
  EXPECT_DOUBLE_EQ(graphics.transform().data[4], b.data[4]);
  EXPECT_DOUBLE_EQ(graphics.transform().data[5], b.data[5]);
  EXPECT_FALSE(timeline.canRedo());
}

TEST(UndoTimelineTest, UndoOfUndoReappliesTheOriginalMove) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);
  auto graphics = rect.cast<svg::SVGGraphicsElement>();

  UndoTimeline timeline;

  const Transform2d a = graphics.transform();
  const Transform2d b = Transform2d::Translate(Vector2d(30, 50));

  graphics.setTransform(b);
  timeline.record("Move", UndoSnapshot{.element = rect, .transform = a},
                  UndoSnapshot{.element = rect, .transform = b});

  // Undo: back to `a`.
  {
    auto restored = timeline.undo();
    ASSERT_TRUE(restored.has_value());
    applySnapshot(*restored);
    EXPECT_DOUBLE_EQ(graphics.transform().data[4], a.data[4]);
  }

  // Break the chain and start a new one: the new chain walks back through
  // the undo entry we just appended, and undoing it re-applies `b`.
  timeline.breakUndoChain();
  {
    auto restored = timeline.undo();
    ASSERT_TRUE(restored.has_value());
    applySnapshot(*restored);
    EXPECT_DOUBLE_EQ(graphics.transform().data[4], b.data[4]);
    EXPECT_DOUBLE_EQ(graphics.transform().data[5], b.data[5]);
  }
}

TEST(UndoTimelineTest, TransactionBeginCommitAppendsEntry) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);

  UndoTimeline timeline;

  EXPECT_FALSE(timeline.inTransaction());
  timeline.beginTransaction("Drag", UndoSnapshot{.element = rect, .transform = Transform2d()});
  EXPECT_TRUE(timeline.inTransaction());

  timeline.commitTransaction(
      UndoSnapshot{.element = rect, .transform = Transform2d::Translate(Vector2d(10, 0))});

  EXPECT_FALSE(timeline.inTransaction());
  EXPECT_EQ(timeline.entryCount(), 1u);
}

TEST(UndoTimelineTest, NestedTransactionKeepsOutermostEntry) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);

  UndoTimeline timeline;
  timeline.beginTransaction("Outer", UndoSnapshot{.element = rect, .transform = Transform2d()});
  timeline.beginTransaction(
      "Inner",
      UndoSnapshot{.element = rect, .transform = Transform2d::Translate(Vector2d(5.0, 0.0))});

  timeline.commitTransaction(
      UndoSnapshot{.element = rect, .transform = Transform2d::Translate(Vector2d(10.0, 0.0))});

  ASSERT_TRUE(timeline.nextUndoLabel().has_value());
  EXPECT_EQ(*timeline.nextUndoLabel(), "Outer");
  EXPECT_EQ(timeline.entryCount(), 1u);
}

TEST(UndoTimelineTest, CommitWithoutTransactionIsNoOp) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);

  UndoTimeline timeline;
  timeline.commitTransaction(UndoSnapshot{.element = rect, .transform = Transform2d()});

  EXPECT_FALSE(timeline.inTransaction());
  EXPECT_EQ(timeline.entryCount(), 0u);
  EXPECT_FALSE(timeline.canUndo());
}

TEST(UndoTimelineTest, AbortTransactionLeavesNoEntry) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);

  UndoTimeline timeline;

  timeline.beginTransaction("Drag", UndoSnapshot{.element = rect, .transform = Transform2d()});
  timeline.abortTransaction();

  EXPECT_FALSE(timeline.inTransaction());
  EXPECT_EQ(timeline.entryCount(), 0u);
  EXPECT_FALSE(timeline.canUndo());
}

TEST(UndoTimelineTest, NextUndoLabelTracksUndoChainCursor) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);

  UndoTimeline timeline;
  timeline.record(
      "A", UndoSnapshot{.element = rect, .transform = Transform2d()},
      UndoSnapshot{.element = rect, .transform = Transform2d::Translate(Vector2d(1.0, 0.0))});
  timeline.record(
      "B", UndoSnapshot{.element = rect, .transform = Transform2d::Translate(Vector2d(1.0, 0.0))},
      UndoSnapshot{.element = rect, .transform = Transform2d::Translate(Vector2d(2.0, 0.0))});

  ASSERT_TRUE(timeline.nextUndoLabel().has_value());
  EXPECT_EQ(*timeline.nextUndoLabel(), "B");
  ASSERT_TRUE(timeline.undo().has_value());
  ASSERT_TRUE(timeline.nextUndoLabel().has_value());
  EXPECT_EQ(*timeline.nextUndoLabel(), "A");
  ASSERT_TRUE(timeline.undo().has_value());
  EXPECT_FALSE(timeline.nextUndoLabel().has_value());
}

TEST(UndoTimelineTest, ClearResetsEverything) {
  auto doc = ParseOrDie();
  auto rect = FirstRect(doc);

  UndoTimeline timeline;
  timeline.record("A", UndoSnapshot{.element = rect, .transform = Transform2d()},
                  UndoSnapshot{.element = rect, .transform = Transform2d()});
  timeline.record("B", UndoSnapshot{.element = rect, .transform = Transform2d()},
                  UndoSnapshot{.element = rect, .transform = Transform2d()});
  EXPECT_EQ(timeline.entryCount(), 2u);

  timeline.clear();
  EXPECT_EQ(timeline.entryCount(), 0u);
  EXPECT_FALSE(timeline.canUndo());
}

}  // namespace
}  // namespace donner::editor
