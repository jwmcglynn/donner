#include "donner/editor/tests/TextEditorTestFixture.h"

namespace donner::editor {

using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::Gt;
using ::testing::IsEmpty;

// ============================================================================
// CURSOR MOVEMENT TESTS
// ============================================================================

TEST_F(TextEditorTests, CursorStartsAtOrigin) {
  editor.setText("Hello");
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0)) << "Cursor should start at (0, 0)";
}

TEST_F(TextEditorTests, MoveRightAdvancesCursor) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 0));
  editor.moveRight(1, false, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 1))
      << "moveRight should advance cursor by 1 column";
}

TEST_F(TextEditorTests, KeyboardNavigationMarksCursorPositionChanged) {
  editor.setText("Hello\nWorld");
  RenderEditorFrame();

  editor.moveDown(1, false);
  EXPECT_TRUE(editor.isCursorPositionChanged());
}

TEST_F(TextEditorTests, MouseClickMarksCursorPositionChangedByMouse) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame();

  const ImVec2 clickPos =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/6);

  RenderEditorFrameWithMouse(clickPos, false);
  RenderEditorFrameWithMouse(clickPos, true);

  EXPECT_TRUE(editor.isCursorPositionChanged());
  EXPECT_TRUE(editor.didMouseChangeCursorPosition());
  EXPECT_NE(editor.getCursorPosition(), Coordinates(0, 0));
}

TEST_F(TextEditorTests, HoveredTextPositionTracksMouseWithoutMovingCursor) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame();

  const ImVec2 hoverPos =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/6);
  RenderEditorFrameWithMouse(hoverPos, false);

  ASSERT_TRUE(editor.hoveredTextPosition().has_value());
  EXPECT_EQ(*editor.hoveredTextPosition(), Coordinates(0, 6));
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0));
  EXPECT_FALSE(editor.isCursorPositionChanged());
  EXPECT_FALSE(editor.didMouseChangeCursorPosition());
}

TEST_F(TextEditorTests, HoveredTextPositionRejectsOutOfTextAndHiddenPlaceholderRows) {
  editor.setText("root\nhidden-a\nhidden-b\ntarget");
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 3, .endLine = 4}},
      .hidden = {LineRange{.startLine = 1, .endLine = 3}},
  });

  RenderEditorFrame(ImVec2(300.0f, 160.0f));
  ASSERT_TRUE(VisualLineIsFocusHiddenPlaceholder(1));

  RenderEditorFrameWithMouse(ScreenPointAtVisualTextOffset(/*visualIndex=*/1, 1),
                             /*mouseDown=*/false, ImVec2(300.0f, 160.0f));
  EXPECT_FALSE(editor.hoveredTextPosition().has_value());

  editor.clearFocusPartition();
  editor.setWordWrapEnabled(false);
  RenderEditorFrame(ImVec2(300.0f, 160.0f));

  const ImVec2 leftOfText =
      ScreenPointAtUnwrappedVisualLine(/*visualLine=*/0, /*columnPixels=*/-TextStart() - 4.0f);
  RenderEditorFrameWithMouse(leftOfText, /*mouseDown=*/false, ImVec2(300.0f, 160.0f));
  EXPECT_FALSE(editor.hoveredTextPosition().has_value());

  ImVec2 belowText = ScreenPointAtUnwrappedVisualLine(/*visualLine=*/0, /*columnPixels=*/20.0f);
  belowText.y += 500.0f;
  RenderEditorFrameWithMouse(belowText, /*mouseDown=*/false, ImVec2(300.0f, 160.0f));
  EXPECT_FALSE(editor.hoveredTextPosition().has_value());
}

// A byte that cannot start a UTF-8 sequence (a stray continuation byte or 0xF8-0xFF) still
// advances text layout, drawing and hit testing by one byte, so rendering it terminates.
TEST_F(TextEditorTests, RendersAndHitTestsBytesThatCannotStartASequence) {
  editor.setText("a\377b\200c");
  for (const bool wrap : {false, true}) {
    SCOPED_TRACE(wrap ? "word wrap" : "no word wrap");
    editor.setWordWrapEnabled(wrap);
    RenderEditorFrame(ImVec2(300.0f, 160.0f));

    const ImVec2 pastLineEnd =
        ScreenPointAtUnwrappedVisualLine(/*visualLine=*/0, /*columnPixels=*/200.0f);
    RenderEditorFrameWithMouse(pastLineEnd, /*mouseDown=*/false, ImVec2(300.0f, 160.0f));
    EXPECT_EQ(editor.getText(), "a\377b\200c");
  }
}

TEST_F(TextEditorTests, HoverSourceRangesAreClampedAndDeduplicated) {
  editor.setText("abcdef");

  EXPECT_TRUE(editor.setHoverSourceRanges({
      SourceByteRange{.start = 2, .end = 5},
      SourceByteRange{.start = 2, .end = 5},
      SourceByteRange{.start = 5, .end = 100},
      SourceByteRange{.start = 4, .end = 4},
  }));

  EXPECT_THAT(editor.hoverSourceRanges(),
              ElementsAre(SourceByteRangeIs(2, 5), SourceByteRangeIs(5, 6)));

  EXPECT_FALSE(editor.setHoverSourceRanges(editor.hoverSourceRanges()));
  EXPECT_TRUE(editor.clearHoverSourceRanges());
  EXPECT_TRUE(editor.hoverSourceRanges().empty());
}

TEST_F(TextEditorTests, SourceStyleDecorationsAreClampedAndCleared) {
  editor.setText("abcdef");

  EXPECT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 7,
          .range = SourceByteRange{.start = 4, .end = 4},
          .ineffective = true,
      },
      TextEditor::SourceStyleDecoration{
          .id = 2,
          .range = SourceByteRange{.start = 5, .end = 100},
          .showChip = true,
          .chipCount = -4,
          .tooltip = "unused selector",
      },
      TextEditor::SourceStyleDecoration{
          .id = 1,
          .range = SourceByteRange{.start = 2, .end = 5},
          .ineffective = true,
          .tooltip = "fill is overridden",
      },
  }));

  EXPECT_THAT(editor.sourceStyleDecorations(),
              ElementsAre(SourceStyleDecorationIs(1, SourceByteRange{.start = 2, .end = 5},
                                                  /*ineffective=*/true, /*showChip=*/false,
                                                  /*chipCount=*/0, "fill is overridden"),
                          SourceStyleDecorationIs(2, SourceByteRange{.start = 5, .end = 6},
                                                  /*ineffective=*/false, /*showChip=*/true,
                                                  /*chipCount=*/0, "unused selector")));

  EXPECT_FALSE(editor.setSourceStyleDecorations(editor.sourceStyleDecorations()));
  EXPECT_TRUE(editor.clearSourceStyleDecorations());
  EXPECT_TRUE(editor.sourceStyleDecorations().empty());
}

TEST_F(TextEditorTests, SourceStyleDecorationsSortByEndThenId) {
  editor.setText("abcdef");

  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 4,
          .range = SourceByteRange{.start = 0, .end = 5},
      },
      TextEditor::SourceStyleDecoration{
          .id = 3,
          .range = SourceByteRange{.start = 0, .end = 3},
      },
      TextEditor::SourceStyleDecoration{
          .id = 1,
          .range = SourceByteRange{.start = 0, .end = 3},
          .chipRange = SourceByteRange{.start = 5, .end = 5},
      },
      TextEditor::SourceStyleDecoration{
          .id = 2,
          .range = SourceByteRange{.start = 0, .end = 3},
      },
  }));

  EXPECT_THAT(editor.sourceStyleDecorations(),
              ElementsAre(SourceStyleDecorationIs(1, SourceByteRange{.start = 0, .end = 3},
                                                  /*ineffective=*/false, /*showChip=*/false,
                                                  /*chipCount=*/0),
                          SourceStyleDecorationIs(2, SourceByteRange{.start = 0, .end = 3},
                                                  /*ineffective=*/false, /*showChip=*/false,
                                                  /*chipCount=*/0),
                          SourceStyleDecorationIs(3, SourceByteRange{.start = 0, .end = 3},
                                                  /*ineffective=*/false, /*showChip=*/false,
                                                  /*chipCount=*/0),
                          SourceStyleDecorationIs(4, SourceByteRange{.start = 0, .end = 5},
                                                  /*ineffective=*/false, /*showChip=*/false,
                                                  /*chipCount=*/0)));
}

TEST_F(TextEditorTests, IneffectiveStyleLookupSkipsEffectiveDecorationsAtSameOffset) {
  editor.setText("abcdef");
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 1,
          .range = SourceByteRange{.start = 0, .end = 4},
          .ineffective = false,
      },
      TextEditor::SourceStyleDecoration{
          .id = 2,
          .range = SourceByteRange{.start = 1, .end = 3},
          .ineffective = true,
      },
  }));

  EXPECT_FALSE(IsByteOffsetInIneffectiveStyleDecoration(0));
  EXPECT_TRUE(IsByteOffsetInIneffectiveStyleDecoration(1));
  EXPECT_TRUE(IsByteOffsetInIneffectiveStyleDecoration(2));
  EXPECT_FALSE(IsByteOffsetInIneffectiveStyleDecoration(3));
}

TEST_F(TextEditorTests, SourceStyleDecorationsStrikeRangesWithoutRenderingHiddenChips) {
  editor.setText("fill: red;");
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 11,
          .range = SourceByteRange{.start = 0, .end = 4},
          .ineffective = true,
          .showChip = false,
          .chipCount = 5,
          .tooltip = "fill is overridden",
      },
  }));

  EXPECT_TRUE(IsByteOffsetInIneffectiveStyleDecoration(0));
  EXPECT_TRUE(IsByteOffsetInIneffectiveStyleDecoration(3));
  EXPECT_FALSE(IsByteOffsetInIneffectiveStyleDecoration(4));

  RenderEditorFrame(ImVec2(360.0f, 120.0f));
  EXPECT_EQ(SourceStyleChipHitRectCount(), 0u);
}

TEST_F(TextEditorTests, IneffectiveSourceStyleDecorationShowsTooltipOnSourceHover) {
  editor.setText("fill: red;");
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 12,
          .range = SourceByteRange{.start = 0, .end = 4},
          .ineffective = true,
          .tooltip = "fill is overridden",
      },
  }));

  RenderEditorFrame(ImVec2(360.0f, 120.0f));
  RenderEditorFrameWithMouse(ScreenPointAtVisualTextOffset(/*visualIndex=*/0, 2),
                             /*mouseDown=*/false, ImVec2(360.0f, 120.0f));

  EXPECT_GT(WindowCountContaining("##Tooltip"), 0);
}

TEST_F(TextEditorTests, SourceStyleDecorationChipClickIsConsumable) {
  editor.setText(".cls { fill: red; }\n");
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 42,
          .range = SourceByteRange{.start = 7, .end = 16},
          .showChip = true,
          .chipCount = 3,
          .tooltip = "3 matched elements",
      },
  }));

  RenderEditorFrame(ImVec2(420.0f, 120.0f));
  ASSERT_EQ(SourceStyleChipHitRectCount(), 1u);
  const ImVec2 chipCenter = SourceStyleChipHitRectCenter(0);

  RenderEditorFrameWithMouse(chipCenter, true, ImVec2(420.0f, 120.0f));

  EXPECT_EQ(editor.takeClickedSourceStyleChipId(), std::optional<std::size_t>(42));
  EXPECT_EQ(editor.takeClickedSourceStyleChipId(), std::nullopt);
}

TEST_F(TextEditorTests, SourceStyleDecorationChipUsesChipRangeAnchor) {
  editor.setText(".hit {\n  fill: red;\n}\n");
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 84,
          .range = SourceByteRange{.start = 9, .end = 19},
          .chipRange = SourceByteRange{.start = 0, .end = 4},
          .showChip = true,
          .chipCount = 2,
          .tooltip = "fill is overridden",
          .chipTooltip = "Selector matches 2 elements",
      },
  }));

  RenderEditorFrame(ImVec2(420.0f, 120.0f));
  ASSERT_EQ(SourceStyleChipHitRectCount(), 1u);

  const float selectorLineCenterY =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/4).y;
  const float propertyLineCenterY =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/1, /*visualColumnOffset=*/12).y;
  const float chipCenterY = SourceStyleChipHitRectCenter(0).y;
  EXPECT_LT(std::abs(chipCenterY - selectorLineCenterY),
            std::abs(chipCenterY - propertyLineCenterY));
  EXPECT_EQ(SourceStyleChipHitRectTooltip(0), "Selector matches 2 elements");
}

TEST_F(TextEditorTests, SourceStyleDecorationOverflowMarkerHasTooltipAndIsNotClickable) {
  editor.setText("<linearGradient id=\"paint\">\n");
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 85,
          .range = SourceByteRange{.start = 0, .end = 27},
          .chipRange = SourceByteRange{.start = 0, .end = 27},
          .showChip = true,
          .chipCount = 6,
          .showOverflowMarker = true,
          .chipTooltip = "Referenced 6 times",
          .overflowTooltip = "Too many reverse refs to draw lines",
      },
  }));

  RenderEditorFrame(ImVec2(520.0f, 120.0f));
  ASSERT_EQ(SourceStyleChipHitRectCount(), 2u);
  EXPECT_LT(SourceStyleChipHitRectCenter(0).x, SourceStyleChipHitRectCenter(1).x);
  EXPECT_EQ(SourceStyleChipHitRectTooltip(0), "Referenced 6 times");
  EXPECT_EQ(SourceStyleChipHitRectTooltip(1), "Too many reverse refs to draw lines");

  RenderEditorFrameWithMouse(SourceStyleChipHitRectCenter(1), true, ImVec2(520.0f, 120.0f));
  EXPECT_EQ(editor.takeClickedSourceStyleChipId(), std::nullopt);
}

TEST_F(TextEditorTests, HoveringSourceStyleChipSuppressesRangeTooltip) {
  editor.setText("fill: red;");
  SetRawSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 21,
          .range = SourceByteRange{.start = 0, .end = 4},
          .ineffective = true,
          .tooltip = "range tooltip",
      },
  });
  SetSingleSourceStyleChipHitRect(/*id=*/21, ImVec2(-100.0f, -100.0f), ImVec2(1000.0f, 1000.0f),
                                  "chip tooltip");

  RenderSourceStyleDecorationTooltipDirect(ImVec2(16.0f, 16.0f), Coordinates(0, 2));

  EXPECT_EQ(SourceStyleChipHitRectCount(), 1u);
}

TEST_F(TextEditorTests, RemapFocusMetadataNoOpLeavesExistingRanges) {
  editor.setText("abcdef");
  SetRawHoverSourceRanges({SourceByteRange{.start = 1, .end = 4}});
  SetRawSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 3,
          .range = SourceByteRange{.start = 2, .end = 5},
          .chipRange = SourceByteRange{.start = 1, .end = 2},
          .showChip = true,
      },
  });

  RemapFocusMetadataForSourceEdit(SourceEditIntent{});

  EXPECT_THAT(editor.hoverSourceRanges(), ElementsAre(SourceByteRangeIs(1, 4)));
  EXPECT_THAT(editor.sourceStyleDecorations(),
              ElementsAre(SourceStyleDecorationIs(3, SourceByteRange{.start = 2, .end = 5},
                                                  /*ineffective=*/false, /*showChip=*/true,
                                                  /*chipCount=*/0, "",
                                                  SourceByteRange{.start = 1, .end = 2})));
}

TEST_F(TextEditorTests, RemapFocusMetadataMapsRangesAndFocusPartitionAfterEdit) {
  editor.setText("aWXYZdef\nsecond\nthird");
  SetRawHoverSourceRanges({
      SourceByteRange{.start = 0, .end = 1},
      SourceByteRange{.start = 3, .end = 9},
      SourceByteRange{.start = 1, .end = 3},
  });
  SetRawSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 9,
          .range = SourceByteRange{.start = 3, .end = 9},
          .chipRange = SourceByteRange{.start = 1, .end = 3},
          .showChip = true,
      },
  });
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 2}},
      .referenceColor = {LineRange{.startLine = 1, .endLine = 3}},
      .dimmed = {LineRange{.startLine = 2, .endLine = 3}},
      .hidden = {LineRange{.startLine = 1, .endLine = 2}},
      .referenceLinks =
          {
              FocusReferenceLink{
                  .from = SourcePoint{.line = 0, .column = 3},
                  .to = SourcePoint{.line = 2, .column = 0},
              },
          },
  });

  SourceEditIntent intent;
  intent.offset = 1;
  intent.removedLength = 2;
  intent.replacement = "WXYZ";
  intent.start = SourceEditPoint{.line = 0, .column = 1};
  intent.removedEnd = SourceEditPoint{.line = 0, .column = 3};
  intent.replacementEnd = SourceEditPoint{.line = 0, .column = 5};

  RemapFocusMetadataForSourceEdit(intent);

  EXPECT_THAT(editor.hoverSourceRanges(),
              ElementsAre(SourceByteRangeIs(0, 5), SourceByteRangeIs(5, 11)));
  EXPECT_THAT(editor.sourceStyleDecorations(),
              ElementsAre(SourceStyleDecorationIs(9, SourceByteRange{.start = 5, .end = 11},
                                                  /*ineffective=*/false, /*showChip=*/true,
                                                  /*chipCount=*/0, "",
                                                  SourceByteRange{.start = 5, .end = 5})));
  EXPECT_TRUE(editor.hasFocusPartition());
  EXPECT_THAT(ActiveFocusPartition().referenceLinks,
              ElementsAre(FocusReferenceLinkIs(SourcePoint{.line = 0, .column = 5},
                                               SourcePoint{.line = 2, .column = 0})));
}

TEST_F(TextEditorTests, RemapFocusMetadataHandlesInsertionAtRangeBoundary) {
  editor.setText("abXYZ\ncd\nef");
  SetRawHoverSourceRanges({
      SourceByteRange{.start = 2, .end = 3},
      SourceByteRange{.start = 0, .end = 1},
  });
  SetRawSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 12,
          .range = SourceByteRange{.start = 2, .end = 4},
          .chipRange = SourceByteRange{.start = 2, .end = 2},
          .showChip = true,
      },
  });
  SetRawFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 1}},
      .referenceLinks =
          {
              FocusReferenceLink{
                  .from = SourcePoint{.line = 0, .column = 2},
                  .to = SourcePoint{.line = 1, .column = 0},
              },
          },
  });

  SourceEditIntent intent;
  intent.offset = 2;
  intent.removedLength = 0;
  intent.replacement = "XYZ";
  intent.start = SourceEditPoint{.line = 0, .column = 2};
  intent.removedEnd = SourceEditPoint{.line = 0, .column = 2};
  intent.replacementEnd = SourceEditPoint{.line = 0, .column = 5};

  RemapFocusMetadataForSourceEdit(intent);

  EXPECT_THAT(editor.hoverSourceRanges(),
              ElementsAre(SourceByteRangeIs(5, 6), SourceByteRangeIs(0, 1)));
  EXPECT_THAT(editor.sourceStyleDecorations(),
              ElementsAre(SourceStyleDecorationIs(12, SourceByteRange{.start = 5, .end = 7},
                                                  /*ineffective=*/false, /*showChip=*/true,
                                                  /*chipCount=*/0, "",
                                                  SourceByteRange{.start = 5, .end = 5})));
  EXPECT_THAT(ActiveFocusPartition().referenceLinks,
              ElementsAre(FocusReferenceLinkIs(SourcePoint{.line = 0, .column = 5},
                                               SourcePoint{.line = 1, .column = 0})));
}

TEST_F(TextEditorTests, RemapFocusMetadataHandlesShrinkingDeletionAndRawInvalidRanges) {
  editor.setText("ab\ncd\nef");
  SetRawHoverSourceRanges({
      SourceByteRange{.start = 7, .end = 9},
      SourceByteRange{.start = 8, .end = 4},
  });
  SetRawFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 2, .endLine = 1}},
      .hidden = {LineRange{.startLine = 0, .endLine = 3}},
      .referenceLinks =
          {
              FocusReferenceLink{
                  .from = SourcePoint{.line = 0, .column = 3},
                  .to = SourcePoint{.line = 2, .column = 0},
              },
          },
  });

  SourceEditIntent intent;
  intent.offset = 2;
  intent.removedLength = 3;
  intent.replacement = "";
  intent.start = SourceEditPoint{.line = 0, .column = 2};
  intent.removedEnd = SourceEditPoint{.line = 0, .column = 5};
  intent.replacementEnd = SourceEditPoint{.line = 0, .column = 2};

  RemapFocusMetadataForSourceEdit(intent);

  EXPECT_THAT(editor.hoverSourceRanges(), ElementsAre(SourceByteRangeIs(4, 6)));
  EXPECT_THAT(ActiveFocusPartition().fullColor, IsEmpty());
  EXPECT_THAT(ActiveFocusPartition().referenceLinks,
              ElementsAre(FocusReferenceLinkIs(SourcePoint{.line = 0, .column = 2},
                                               SourcePoint{.line = 2, .column = 0})));
}

TEST_F(TextEditorTests, ContentUpdateHookRunsForShellEdits) {
  int updateCount = 0;
  editor.onContentUpdate = [&updateCount](TextEditor*) { ++updateCount; };
  editor.setText("alpha");
  editor.setCursorPosition(Coordinates(0, 5));

  editor.insertText("!");

  EXPECT_EQ(editor.getText(), "alpha!");
  EXPECT_GE(updateCount, 1);
}

TEST_F(TextEditorTests, PrivateShellForwardersDelegateToCore) {
  editor.setText("alpha beta\ngamma");

  EXPECT_EQ(TextRange(Coordinates(0, 0), Coordinates(0, 5)), "alpha");
  EXPECT_EQ(SanitizeCoordinates(Coordinates(99, 99)), Coordinates(1, 5));

  Coordinates advanced(0, 0);
  AdvanceCoordinates(advanced);
  EXPECT_EQ(advanced, Coordinates(0, 1));

  EXPECT_EQ(FindWordStartDirect(Coordinates(0, 8)), Coordinates(0, 6));
  EXPECT_EQ(FindWordEndDirect(Coordinates(0, 6)), Coordinates(0, 10));
  EXPECT_EQ(FindNextWordDirect(Coordinates(0, 0)), Coordinates(0, 6));
  EXPECT_TRUE(IsOnWordBoundaryDirect(Coordinates(0, 5)));
  EXPECT_FALSE(IsOnWordBoundaryDirect(Coordinates(0, 2)));

  Coordinates insertAt(0, 5);
  EXPECT_EQ(InsertTextAtDirect(insertAt, " inserted"), 0);
  EXPECT_EQ(editor.getText(), "alpha inserted beta\ngamma");
  EXPECT_EQ(insertAt, Coordinates(0, 14));

  DeleteRangeDirect(Coordinates(0, 5), Coordinates(0, 14));
  EXPECT_EQ(editor.getText(), "alpha beta\ngamma");

  InsertLineDirect(1, 2);
  EXPECT_EQ(editor.getText(), "alpha beta\nga\nmma");
  RemoveLineDirect(1);
  EXPECT_EQ(editor.getText(), "alpha beta\nmma");
  RemoveLineDirect(0, 1);
  EXPECT_EQ(editor.getText(), "");
}

TEST_F(TextEditorTests, EditingForwardersDelegateToCore) {
  editor.setText("ab\ncd");
  editor.setCursorPosition(Coordinates(0, 2));
  UndoRecord lineJoinUndo;
  editor.handleEndOfLineDelete(Coordinates(0, 2), lineJoinUndo);
  EXPECT_EQ(editor.getText(), "abcd");
  EXPECT_EQ(lineJoinUndo.removed, "\n");
  EXPECT_EQ(lineJoinUndo.removedStart, Coordinates(0, 2));
  EXPECT_EQ(lineJoinUndo.removedEnd, Coordinates(1, 0));

  editor.setText("abcd");
  editor.setCursorPosition(Coordinates(0, 1));
  UndoRecord characterDeleteUndo;
  editor.handleMidLineDelete(Coordinates(0, 1), characterDeleteUndo);
  EXPECT_EQ(editor.getText(), "acd");
  EXPECT_EQ(characterDeleteUndo.removed, "b");

  editor.setSelection(Coordinates(0, 1), Coordinates(0, 2));
  DeleteSelectionDirect();
  EXPECT_EQ(editor.getText(), "ad");
  EXPECT_FALSE(editor.hasSelection());

  editor.setText("line0\nline1\nline2\nline3");
  std::vector<Coordinates> folds = {Coordinates(0, 0), Coordinates(3, 0)};
  RemoveFoldsDirect(folds, Coordinates(1, 0), Coordinates(2, 100000));
  EXPECT_THAT(folds, ElementsAre(Coordinates(0, 0), Coordinates(1, 0)));

  ConfigureFoldState({Coordinates(0, 0), Coordinates(3, 0)}, {Coordinates(0, 1), Coordinates(3, 1)},
                     {false, false}, {0, 1});
  RemoveFoldsDirect(Coordinates(1, 0), Coordinates(2, 100000));
  EXPECT_THAT(FoldBeginDirect(), ElementsAre(Coordinates(0, 0), Coordinates(1, 0)));
  EXPECT_THAT(FoldEndDirect(), ElementsAre(Coordinates(0, 1), Coordinates(1, 1)));

  editor.setScrollbarMarkers(true);
  editor.setCursorPosition(Coordinates(1, 0));
  UpdateChangeTrackingDirect();
  EXPECT_THAT(ChangedLinesDirect(), ElementsAre(1));

  editor.setShortcut(TextEditor::ShortcutId::MoveUp, Shortcut(ImGuiKey_W, ShortcutModifier::Ctrl));
  EXPECT_THAT(ShortcutForDirect(TextEditor::ShortcutId::MoveUp),
              ElementsAre(AllOf(Field("key1", &Shortcut::key1, ImGuiKey_W),
                                Field("modifiers", &Shortcut::modifiers, ShortcutModifier::Ctrl)),
                          Field("key1", &Shortcut::key1, ImGuiKey_None)));

  editor.setColorizerEnabled(false);
  editor.colorize(0, -1);
  editor.colorizeRange(0, 1);

  editor.setText("  alpha\n    beta");
  editor.setTabSize(8);
  editor.setInsertSpaces(false);
  DetectIndentationStyleDirect();
  EXPECT_TRUE(editor.getInsertSpaces());
  EXPECT_EQ(editor.getTabSize(), 2);
}

TEST_F(TextEditorTests, DirectCoordinateConversionHandlesTabsAndMouseAdjustment) {
  editor.setWordWrapEnabled(false);
  editor.setText("\tabc\nz");

  RenderEditorFrame(ImVec2(320.0f, 120.0f));

  const ImVec2 beforeTabMidpoint = ScreenPointAtUnwrappedVisualLine(0, 1.0f);
  EXPECT_EQ(ScreenPosToCoordinatesDirect(beforeTabMidpoint), Coordinates(0, 0));
  EXPECT_EQ(MousePosToCoordinatesDirect(beforeTabMidpoint), Coordinates(0, 0));

  const ImVec2 tabLinePoint = ScreenPointAtCoordinates(Coordinates(0, 1));
  EXPECT_EQ(ScreenPosToCoordinatesDirect(tabLinePoint).line, 0);
  EXPECT_GE(ScreenPosToCoordinatesDirect(tabLinePoint).column, 1);

  const Coordinates mouseCoords = MousePosToCoordinatesDirect(tabLinePoint);
  EXPECT_EQ(mouseCoords.line, 0);
  EXPECT_GE(mouseCoords.column, 0);

  const ImVec2 belowText(tabLinePoint.x, tabLinePoint.y + 500.0f);
  EXPECT_EQ(ScreenPosToCoordinatesDirect(belowText).line, 1);
  EXPECT_EQ(MousePosToCoordinatesDirect(belowText).line, 1);
}

TEST_F(TextEditorTests, DirectCoordinateConversionHandlesUtf8GlyphWidths) {
  editor.setWordWrapEnabled(false);
  editor.setText("\xC3\xA9x");

  RenderEditorFrame(ImVec2(320.0f, 120.0f));

  const ImVec2 afterFirstGlyph = ScreenPointAtCoordinates(Coordinates(0, 1));
  EXPECT_EQ(ScreenPosToCoordinatesDirect(afterFirstGlyph), Coordinates(0, 2));
  EXPECT_EQ(MousePosToCoordinatesDirect(afterFirstGlyph), Coordinates(0, 2));
}

TEST_F(TextEditorTests, WrappedMouseCoordinatesUseVisualLineMapping) {
  editor.setText(R"(  <rect id="target" x="10" y="20" width="30" height="40" fill="red"/>)");

  RenderEditorFrame(ImVec2(180.0f, 120.0f));

  const int continuationIndex = FirstContinuationVisualLineForLine(0);
  ASSERT_NE(continuationIndex, -1);
  ASSERT_GT(VisualLineEndColumn(continuationIndex), VisualLineStartColumn(continuationIndex) + 3);

  const ImVec2 continuationPoint =
      ScreenPointAtVisualTextOffset(continuationIndex, /*visualColumnOffset=*/3);

  EXPECT_EQ(MousePosToCoordinatesDirect(continuationPoint),
            Coordinates(0, VisualLineStartColumn(continuationIndex) + 3));
}

TEST_F(TextEditorTests, FindFirstDirectSkipsSubstringMatchesAndInvalidStarts) {
  editor.setText("alpha beta alphabet\nbeta");

  EXPECT_EQ(FindFirstDirect("beta", Coordinates(0, 0)), Coordinates(0, 6));
  EXPECT_EQ(FindFirstDirect("beta", Coordinates(0, 7)), Coordinates(1, 0));
  EXPECT_EQ(FindFirstDirect("delta", Coordinates(0, 0)), Coordinates(2, 0));
  EXPECT_EQ(FindFirstDirect("alpha", Coordinates(99, 0)), Coordinates(2, 0));
}

TEST_F(TextEditorTests, VisualLineHelpersHandleCacheEmptyLayoutAndFallbacks) {
  editor.setText("alpha\nbeta\ngamma");
  RenderEditorFrame(ImVec2(320.0f, 140.0f));

  RebuildVisualLinesDirect(ImVec2(320.0f, 140.0f));
  const int visualLineCount = VisualLineCount();
  RebuildVisualLinesDirect(ImVec2(320.0f, 140.0f));
  EXPECT_EQ(VisualLineCount(), visualLineCount);

  ClearVisualLinesDirect();
  EXPECT_EQ(VisualLineIndexForCoordinates(Coordinates(3, 0)), 3);
  EXPECT_EQ(VisualScreenPosToCoordinatesDirect(ImVec2(12.0f, 18.0f)), Coordinates(0, 0));

  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 2, .endLine = 3}},
      .hidden = {LineRange{.startLine = 1, .endLine = 2}},
  });
  RenderEditorFrame(ImVec2(320.0f, 140.0f));
  ASSERT_TRUE(VisualLineIsFocusHiddenPlaceholder(1));

  EXPECT_EQ(VisualLineIndexForCoordinates(Coordinates(1, 99)), 1);

  const ImVec2 farLeft =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/2, /*visualColumnOffset=*/-100);
  EXPECT_EQ(VisualScreenPosToCoordinatesDirect(farLeft), Coordinates(2, 0));
}

TEST_F(TextEditorTests, VisibleSelectionEndAndScrollHelpersCoverBoundaryCases) {
  editor.setText("alpha\nbeta");

  editor.setSelection(Coordinates(0, 2), Coordinates(1, 0));
  EXPECT_EQ(VisibleSelectionEndCoordinatesDirect(), Coordinates(0, 5));

  editor.setSelection(Coordinates(0, 1), Coordinates(0, 4));
  EXPECT_EQ(VisibleSelectionEndCoordinatesDirect(), Coordinates(0, 3));

  SetScrollViewportHeight(37.0f);
  EXPECT_FLOAT_EQ(VisibleTextRegionHeightDirect(), 37.0f);
  EXPECT_FLOAT_EQ(VisibleTextRegionHeightInChild(ImVec2(240.0f, 64.0f)), 64.0f);

  editor.setCursorPosition(Coordinates(1, 0));
  ScrollCoordinatesRangeIntoViewDirect(Coordinates(1, 0), Coordinates(1, 2));
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 0));
}

TEST_F(TextEditorTests, HandleScrollingOutsideRenderKeepsPendingScrollRequest) {
  editor.setText("alpha\nbeta");

  HandleScrollingOutsideRenderDirect();
  EXPECT_FALSE(ScrollToCursorRequested());

  RequestCursorScroll();
  HandleScrollingOutsideRenderDirect();
  EXPECT_TRUE(ScrollToCursorRequested());
}

TEST_F(TextEditorTests, WrappedScrollHelpersUseVisualLineRanges) {
  editor.setText("alpha beta gamma delta epsilon zeta eta theta iota kappa lambda");
  editor.setWordWrapEnabled(true);
  RenderEditorFrame(ImVec2(140.0f, 80.0f));
  RebuildVisualLinesDirect(ImVec2(140.0f, 80.0f));
  ASSERT_GT(VisualLineCount(), 1);

  const float scrollTarget = ScrollRangeIntoViewDirectInChild(
      Coordinates(0, 45), Coordinates(0, 55), 0.0f, ImVec2(140.0f, CharacterAdvanceY() * 2.0f));
  EXPECT_GT(scrollTarget, 0.0f);

  editor.setCursorPosition(Coordinates(0, 55));
  const float cursorScrollTarget =
      EnsureCursorVisibleDirectInChild(0.0f, ImVec2(140.0f, CharacterAdvanceY() * 2.0f));
  EXPECT_GT(cursorScrollTarget, 0.0f);
}

TEST_F(TextEditorTests, FocusPartitionScrollHelpersUseVisualLineRangesWithoutWordWrap) {
  editor.setWordWrapEnabled(false);
  editor.setText("alpha\nhidden one\nhidden two\nvisible tail");
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 1},
                    LineRange{.startLine = 3, .endLine = 4}},
      .hidden = {LineRange{.startLine = 1, .endLine = 3}},
  });
  RenderEditorFrame(ImVec2(220.0f, 80.0f));
  ASSERT_GT(VisualLineCount(), 1);

  const float rangeTarget = ScrollRangeIntoViewDirectInChild(Coordinates(3, 0), Coordinates(3, 8),
                                                             /*initialScrollY=*/0.0f,
                                                             ImVec2(220.0f, CharacterAdvanceY()));
  EXPECT_GT(rangeTarget, 0.0f);

  editor.setCursorPosition(Coordinates(3, 4));
  const float cursorTarget =
      EnsureCursorVisibleDirectInChild(0.0f, ImVec2(220.0f, CharacterAdvanceY()));
  EXPECT_GT(cursorTarget, 0.0f);
}

TEST_F(TextEditorTests, UnchangedSourceFramesReuseVisualLayout) {
  editor.setText(std::string(100000, 'x'));
  RenderEditorFrame();
  RenderEditorFrame();
  const std::size_t builds = VisualLayoutBuildCount();
  for (int i = 0; i < 5; ++i) {
    editor.clearFocusPartition();
    RenderEditorFrame();
  }
  EXPECT_EQ(VisualLayoutBuildCount(), builds);
}

TEST_F(TextEditorTests, CachedVisualLayoutTracksContentWidthAndWrapChanges) {
  editor.setText("short");
  RenderEditorFrame();
  EXPECT_EQ(VisualLineCount(), 1);
  editor.setText(std::string(200, 'x'));
  RenderEditorFrame();
  const int narrowLines = VisualLineCount();
  EXPECT_GT(narrowLines, 1);
  RenderEditorFrame(ImVec2(500.0f, 180.0f));
  EXPECT_LT(VisualLineCount(), narrowLines);
  editor.setWordWrapEnabled(false);
  RenderEditorFrame();
  EXPECT_EQ(VisualLineCount(), 1);
  editor.applyExternalSourceEdit(0, 200, "one\ntwo");
  RenderEditorFrame();
  EXPECT_EQ(VisualLineCount(), 2);
}

TEST_F(TextEditorTests, CachedVisualLayoutTracksSelectedIndentation) {
  editor.setText("one\ntwo");
  editor.setWordWrapEnabled(false);
  editor.setTabSize(4);
  editor.setInsertSpaces(true);
  RenderEditorFrame();
  editor.setSelection(Coordinates(0, 0), Coordinates(1, 3));
  EnterCharacter('\t');
  RenderEditorFrame();
  EXPECT_EQ(VisualLineEndColumn(0), 7);
  EXPECT_EQ(VisualLineEndColumn(1), 7);
  EnterCharacter('\t', true);
  RenderEditorFrame();
  EXPECT_EQ(VisualLineEndColumn(0), 3);
  EXPECT_EQ(VisualLineEndColumn(1), 3);
}

TEST_F(TextEditorTests, CachedVisualLayoutTracksFocusChanges) {
  editor.setText("one\ntwo\nthree\nfour");
  RenderEditorFrame();
  EXPECT_EQ(VisualLineCount(), 4);
  const FocusPartition partition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 1},
                    LineRange{.startLine = 3, .endLine = 4}},
      .hidden = {LineRange{.startLine = 1, .endLine = 3}},
  };
  editor.setFocusPartition(partition);
  RenderEditorFrame();
  EXPECT_EQ(VisualLineCount(), 3);
  EXPECT_TRUE(VisualLineIsFocusHiddenPlaceholder(1));
  const std::size_t builds = VisualLayoutBuildCount();
  editor.setFocusPartition(partition);
  RenderEditorFrame();
  EXPECT_EQ(VisualLayoutBuildCount(), builds);
  editor.clearFocusPartition();
  RenderEditorFrame();
  EXPECT_EQ(VisualLineCount(), 4);
}

TEST_F(TextEditorTests, WrappedCursorUsesVisualLineColumn) {
  editor.setText("alpha beta gamma delta epsilon zeta eta theta");
  editor.setWordWrapEnabled(true);
  RenderEditorFrame(ImVec2(140.0f, 80.0f));
  RebuildVisualLinesDirect(ImVec2(140.0f, 80.0f));
  ASSERT_GT(VisualLineCount(), 1);

  editor.setCursorPosition(Coordinates(0, 24));
  EXPECT_GT(
      RenderCursorDirectInChild(ImVec2(0.0f, 0.0f), ImVec2(140.0f, CharacterAdvanceY() * 2.0f)), 0);
}

TEST_F(TextEditorTests, FocusPartitionCursorUsesVisualLineColumnWithoutWordWrap) {
  editor.setWordWrapEnabled(false);
  editor.setText("alpha\nhidden one\nhidden two\nvisible tail");
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 1},
                    LineRange{.startLine = 3, .endLine = 4}},
      .hidden = {LineRange{.startLine = 1, .endLine = 3}},
  });
  RenderEditorFrame(ImVec2(220.0f, 80.0f));
  ASSERT_GT(VisualLineCount(), 1);

  editor.setCursorPosition(Coordinates(3, 7));
  EXPECT_GT(RenderCursorDirectInChild(ImVec2(0.0f, CharacterAdvanceY()),
                                      ImVec2(220.0f, CharacterAdvanceY() * 2.0f)),
            0);
}

TEST_F(TextEditorTests, TextDistanceHandlesTruncatedUtf8GlyphBytes) {
  editor.setWordWrapEnabled(false);
  editor.setText(std::string("a\xF0\x9F", 3));
  RenderEditorFrame(ImVec2(320.0f, 120.0f));

  EXPECT_GT(TextDistanceToLineStartDirect(Coordinates(0, 2)),
            TextDistanceToLineStartDirect(Coordinates(0, 1)));
}

TEST_F(TextEditorTests, FoldedScreenPositionMapsPastCollapsedRegion) {
  editor.setWordWrapEnabled(false);
  editor.setText("zero\none\ntwo\nthree");
  RenderEditorFrame(ImVec2(320.0f, 160.0f));

  ConfigureFoldState({Coordinates(0, 0)}, {Coordinates(2, 0)}, {true}, {0});

  const ImVec2 secondVisibleLine = ScreenPointAtUnwrappedVisualLine(1, 40.0f);
  EXPECT_EQ(ScreenPosToCoordinatesDirect(secondVisibleLine).line, 3);
  EXPECT_EQ(MousePosToCoordinatesDirect(secondVisibleLine).line, 3);
}

TEST_F(TextEditorTests, FoldedScreenPositionIgnoresInvalidFoldConnection) {
  editor.setWordWrapEnabled(false);
  editor.setText("zero\none\ntwo");
  RenderEditorFrame(ImVec2(320.0f, 120.0f));

  ConfigureFoldState({Coordinates(0, 0)}, {Coordinates(2, 0)}, {true}, {-1});

  const ImVec2 secondVisibleLine = ScreenPointAtUnwrappedVisualLine(1, 40.0f);
  EXPECT_EQ(ScreenPosToCoordinatesDirect(secondVisibleLine).line, 1);
}

TEST_F(TextEditorTests, FoldedScreenPositionIgnoresOutOfRangeFoldMetadata) {
  editor.setWordWrapEnabled(false);
  editor.setText("zero\none\ntwo");
  RenderEditorFrame(ImVec2(320.0f, 120.0f));

  ConfigureFoldState({Coordinates(0, 0)}, {Coordinates(2, 0)}, {true}, {7});

  const ImVec2 secondVisibleLine = ScreenPointAtUnwrappedVisualLine(1, 40.0f);
  EXPECT_EQ(ScreenPosToCoordinatesDirect(secondVisibleLine).line, 1);

  ConfigureFoldState({Coordinates(0, 0), Coordinates(1, 0)}, {Coordinates(2, 0)}, {false}, {0});
  const ImVec2 thirdVisibleLine = ScreenPointAtUnwrappedVisualLine(2, 40.0f);
  EXPECT_EQ(MousePosToCoordinatesDirect(thirdVisibleLine).line, 2);
}

TEST_F(TextEditorTests, HoveredTextPositionRejectsDegenerateCharacterAdvance) {
  editor.setWordWrapEnabled(false);
  editor.setText("alpha");
  RenderEditorFrame(ImVec2(320.0f, 120.0f));

  SetCharAdvanceForTesting(ImVec2(0.0f, CharacterAdvanceY()));
  UpdateHoveredTextPositionDirect(ImVec2(TextStart() + 20.0f, 20.0f));

  EXPECT_FALSE(HoveredTextPosition().has_value());
}

TEST_F(TextEditorTests, CharacterInputSkipsControlCharactersAndTracksLetters) {
  editor.setText("");

  const std::array<ImWchar, 5> characters = {0, 1, 'a', '.', '\n'};
  const auto [keepAutocompleteOpen, hasWrittenLetter] = HandleCharacterInputDirect(characters);

  EXPECT_FALSE(keepAutocompleteOpen);
  EXPECT_TRUE(hasWrittenLetter);
  EXPECT_EQ(editor.getText(), "a.\n");
}

TEST_F(TextEditorTests, CharacterInputLeavesLetterFlagClearForDigitsAndPunctuation) {
  editor.setText("");

  const std::array<ImWchar, 2> characters = {'1', '_'};
  const auto [keepAutocompleteOpen, hasWrittenLetter] = HandleCharacterInputDirect(characters);

  EXPECT_FALSE(keepAutocompleteOpen);
  EXPECT_FALSE(hasWrittenLetter);
  EXPECT_EQ(editor.getText(), "1_");
}

TEST_F(TextEditorTests, SnippetTypingPropagatesRepeatedPlaceholderText) {
  ActivateSnippetEditing(R"(<{$1:rect}>{$1}</{$1}>)");

  const std::array<ImWchar, 1> characters = {'x'};
  const auto [keepAutocompleteOpen, hasWrittenLetter] = HandleCharacterInputDirect(characters);

  EXPECT_FALSE(keepAutocompleteOpen);
  EXPECT_TRUE(hasWrittenLetter);
  EXPECT_EQ(editor.getText(), "<x>x</x>");
  EXPECT_THAT(CoordinateColumnWidths(SnippetStarts(), SnippetEnds()), ElementsAre(1, 1, 1));
}

TEST_F(TextEditorTests, AutocompleteSelectReplacesProviderRange) {
  editor.setText("alpha beta gamma");
  OpenAutocompleteReplacement(/*replaceStart=*/6, /*replaceEnd=*/10, "replacement");

  AutocompleteSelectDirect();

  EXPECT_EQ(editor.getText(), "alpha replacement gamma");
  EXPECT_FALSE(AutocompleteOpened());
  EXPECT_FALSE(AutocompleteReplacementActive());
}

TEST_F(TextEditorTests, AutocompleteSelectOutOfRangeLeavesPopupOpen) {
  editor.setText("alpha");
  OpenAutocompleteWithSuggestions({"beta"});
  SetAutocompleteIndex(9);

  AutocompleteSelectDirect();

  EXPECT_EQ(editor.getText(), "alpha");
  EXPECT_TRUE(AutocompleteOpened());
}

TEST_F(TextEditorTests, AutocompleteNavigateClampsAtBothEnds) {
  OpenAutocompleteWithSuggestions({"alpha", "beta"});

  AutocompleteNavigateDirect(/*up=*/true);
  EXPECT_EQ(AutocompleteIndex(), 0);

  AutocompleteNavigateDirect(/*up=*/false);
  EXPECT_EQ(AutocompleteIndex(), 1);
  AutocompleteNavigateDirect(/*up=*/false);
  EXPECT_EQ(AutocompleteIndex(), 1);
}

TEST_F(TextEditorTests, ExecuteActionDirectCoversAutocompleteCases) {
  editor.setText("");
  OpenAutocompleteWithSuggestions({"alpha", "beta"});

  bool keepAutocompleteOpen = false;
  ExecuteActionDirect(TextEditor::ShortcutId::AutocompleteDown, keepAutocompleteOpen);
  EXPECT_TRUE(keepAutocompleteOpen);
  EXPECT_EQ(AutocompleteIndex(), 1);

  keepAutocompleteOpen = false;
  ExecuteActionDirect(TextEditor::ShortcutId::AutocompleteUp, keepAutocompleteOpen);
  EXPECT_TRUE(keepAutocompleteOpen);
  EXPECT_EQ(AutocompleteIndex(), 0);

  keepAutocompleteOpen = true;
  ExecuteActionDirect(TextEditor::ShortcutId::AutocompleteSelectActive, keepAutocompleteOpen);
  EXPECT_FALSE(keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "alpha");
  EXPECT_FALSE(AutocompleteOpened());

  editor.setText("");
  OpenAutocompleteWithSuggestions({"gamma"});
  keepAutocompleteOpen = true;
  ExecuteActionDirect(TextEditor::ShortcutId::AutocompleteSelect, keepAutocompleteOpen);
  EXPECT_FALSE(keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "gamma");
  EXPECT_FALSE(AutocompleteOpened());
}

TEST_F(TextEditorTests, AddUndoWrapperFeedsCoreUndoStack) {
  editor.setText("abc");
  AddUndoRecordForInsertedText("b", Coordinates(0, 1), Coordinates(0, 2));

  ASSERT_TRUE(editor.canUndo());
  editor.undo();

  EXPECT_EQ(editor.getText(), "ac");
}

TEST_F(TextEditorTests, ExecuteActionDirectCoversNavigationAndEditingCases) {
  bool keepAutocompleteOpen = false;

  editor.setText("a\nb\nc");
  editor.setCursorPosition(Coordinates(1, 0));
  ExecuteActionDirect(TextEditor::ShortcutId::MoveUp, keepAutocompleteOpen);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0));
  ExecuteActionDirect(TextEditor::ShortcutId::MoveDown, keepAutocompleteOpen);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 0));
  ExecuteActionDirect(TextEditor::ShortcutId::MoveRight, keepAutocompleteOpen);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 1));
  ExecuteActionDirect(TextEditor::ShortcutId::MoveLeft, keepAutocompleteOpen);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 0));

  ExecuteActionDirect(TextEditor::ShortcutId::SelectDown, keepAutocompleteOpen);
  EXPECT_EQ(editor.getSelectedText(), "b\n");
  ExecuteActionDirect(TextEditor::ShortcutId::SelectUp, keepAutocompleteOpen);
  EXPECT_FALSE(editor.hasSelection());

  editor.setText("abc");
  editor.setCursorPosition(Coordinates(0, 1));
  ExecuteActionDirect(TextEditor::ShortcutId::ForwardDelete, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "ac");

  editor.setText("abc");
  editor.setCursorPosition(Coordinates(0, 2));
  ExecuteActionDirect(TextEditor::ShortcutId::BackwardDelete, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "ac");

  editor.setText("abc");
  editor.setCursorPosition(Coordinates(0, 0));
  ExecuteActionDirect(TextEditor::ShortcutId::SelectAll, keepAutocompleteOpen);
  EXPECT_EQ(editor.getSelectedText(), "abc");

  editor.setText("ab");
  editor.setCursorPosition(Coordinates(0, 1));
  editor.setSelection(Coordinates(0, 1), Coordinates(0, 1));
  ExecuteActionDirect(TextEditor::ShortcutId::NewLine, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "a\nb");

  editor.setText("");
  editor.setInsertSpaces(false);
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 0));
  ExecuteActionDirect(TextEditor::ShortcutId::Indent, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "\t");

  editor.setText("ab");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 2));
  ExecuteActionDirect(TextEditor::ShortcutId::Indent, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "ab");

  editor.setText("abc");
  AddUndoRecordForInsertedText("b", Coordinates(0, 1), Coordinates(0, 2));
  ExecuteActionDirect(TextEditor::ShortcutId::Undo, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "ac");
  ExecuteActionDirect(TextEditor::ShortcutId::Redo, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "abc");
}

TEST_F(TextEditorTests, ExecuteActionDirectCoversAliasesClipboardAndDefaultCases) {
  bool keepAutocompleteOpen = false;

  editor.setText("abc");
  editor.setCursorPosition(Coordinates(0, 1));
  ExecuteActionDirect(TextEditor::ShortcutId::DeleteRight, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "ac");

  editor.setText("abc");
  editor.setCursorPosition(Coordinates(0, 2));
  ExecuteActionDirect(TextEditor::ShortcutId::DeleteLeft, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "ac");

  editor.setText("copy paste");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 4));
  ExecuteActionDirect(TextEditor::ShortcutId::Copy, keepAutocompleteOpen);
  EXPECT_STREQ(ImGui::GetClipboardText(), "copy");

  editor.setSelection(Coordinates(0, 5), Coordinates(0, 10));
  ExecuteActionDirect(TextEditor::ShortcutId::Cut, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "copy ");
  EXPECT_STREQ(ImGui::GetClipboardText(), "paste");

  editor.setCursorPosition(Coordinates(0, 5));
  ExecuteActionDirect(TextEditor::ShortcutId::Paste, keepAutocompleteOpen);
  EXPECT_EQ(editor.getText(), "copy paste");

  const TextEditor::ShortcutId defaultOnlyActions[] = {
      TextEditor::ShortcutId::ForwardDeleteWord, TextEditor::ShortcutId::BackwardDeleteWord,
      TextEditor::ShortcutId::Unindent,          TextEditor::ShortcutId::Find,
      TextEditor::ShortcutId::Replace,           TextEditor::ShortcutId::FindNext,
      TextEditor::ShortcutId::DuplicateLine,     TextEditor::ShortcutId::CommentLines,
      TextEditor::ShortcutId::UncommentLines,    TextEditor::ShortcutId::Count,
  };

  for (TextEditor::ShortcutId action : defaultOnlyActions) {
    SCOPED_TRACE(static_cast<int>(action));
    ExecuteActionDirect(action, keepAutocompleteOpen);
  }
  EXPECT_EQ(editor.getText(), "copy paste");
}

TEST_F(TextEditorTests, UpdateFoldedLinesAccountsForConnectedAndInvalidFolds) {
  editor.setText("zero\none\ntwo\nthree\nfour\nfive");

  ConfigureFoldState({Coordinates(0, 0), Coordinates(2, 0), Coordinates(3, 0)},
                     {Coordinates(2, 0), Coordinates(5, 0), Coordinates(4, 0)}, {true, true, true},
                     {-1, 99, 2});
  UpdateFoldedLinesDirect(/*currentLine=*/5, /*totalLines=*/6);
  EXPECT_EQ(FoldedLines(), 1);

  ConfigureFoldState({Coordinates(0, 0)}, {Coordinates(3, 0)}, {true}, {0});
  UpdateFoldedLinesDirect(/*currentLine=*/1, /*totalLines=*/6);
  EXPECT_EQ(FoldedLines(), 3);

  UpdateFoldedLinesDirect(/*currentLine=*/0, /*totalLines=*/6);
  EXPECT_EQ(FoldedLines(), 0);
}

TEST_F(TextEditorTests, CalculateFoldsSortsAndPairsNestedFoldEndpoints) {
  editor.setText("{\n  {\n  }\n}\n");
  ConfigureFoldEndpointsForCalculation({Coordinates(1, 2), Coordinates(0, 0)},
                                       {Coordinates(3, 0), Coordinates(2, 2)});

  CalculateFoldsDirect(/*currentLine=*/3, /*totalLines=*/4);

  EXPECT_EQ(FoldConnections(), (std::vector<int>{1, 0}));
  EXPECT_EQ(FoldStates(), (std::vector<bool>{false, false}));
}

TEST_F(TextEditorTests, CalculateFoldsLeavesUnmatchedBeginDisconnected) {
  editor.setText("{\n");
  ConfigureFoldEndpointsForCalculation({Coordinates(0, 0)}, {});

  CalculateFoldsDirect(/*currentLine=*/0, /*totalLines=*/2);

  EXPECT_THAT(FoldConnections(), ElementsAre(-1));
  EXPECT_THAT(FoldStates(), ElementsAre(false));
}

TEST_F(TextEditorTests, MoveLeftRetractsCursor) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.moveLeft(1, false, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 1))
      << "moveLeft should move cursor back by 1 column";
}

TEST_F(TextEditorTests, MoveRightAtLineEndWrapsToNextLine) {
  editor.setText("Hello\nWorld");
  editor.setCursorPosition(Coordinates(0, 5));  // End of "Hello"
  editor.moveRight(1, false, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 0))
      << "moveRight at line end should wrap to start of next line";
}

TEST_F(TextEditorTests, MoveLeftAtLineStartWrapsToEndOfPreviousLine) {
  editor.setText("Hello\nWorld");
  editor.setCursorPosition(Coordinates(1, 0));  // Start of "World"
  editor.moveLeft(1, false, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5))
      << "moveLeft at line start should wrap to end of previous line";
}

TEST_F(TextEditorTests, MoveUpAdvancesLineUp) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(2, 2));
  editor.moveUp(1, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 2))
      << "moveUp should move cursor up by 1 line";
}

TEST_F(TextEditorTests, MoveDownAdvancesLineDown) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.moveDown(1, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 2))
      << "moveDown should move cursor down by 1 line";
}

TEST_F(TextEditorTests, MoveUpOnFirstLineStaysAtFirstLine) {
  editor.setText("Line1\nLine2");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.moveUp(1, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 2))
      << "moveUp on first line should not change position";
}

TEST_F(TextEditorTests, MoveDownOnLastLineStaysAtLastLine) {
  editor.setText("Line1\nLine2");
  editor.setCursorPosition(Coordinates(1, 2));
  editor.moveDown(1, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 2))
      << "moveDown on last line should not change position";
}

TEST_F(TextEditorTests, MoveHomeSetsColumnToZero) {
  editor.setText("Line1");
  editor.setCursorPosition(Coordinates(0, 3));
  editor.moveHome(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0))
      << "moveHome should move cursor to column 0 of current line";
}

TEST_F(TextEditorTests, MoveEndSetsColumnToLineEnd) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 1));
  editor.moveEnd(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5))
      << "moveEnd should move cursor to end of current line";
}

TEST_F(TextEditorTests, MoveTopJumpsToDocumentStart) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(2, 3));
  editor.moveTop(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0))
      << "moveTop should move cursor to (0, 0)";
}

TEST_F(TextEditorTests, MoveBottomJumpsToDocumentEnd) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(0, 0));
  editor.moveBottom(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(2, 5))
      << "moveBottom should move cursor to the end of the last line";
}

TEST_F(TextEditorTests, PublicEditingWrappersForwardToCore) {
  editor.setText("alpha\n\tbeta gamma");
  editor.setTabSize(4);
  editor.setCursorPosition(Coordinates(1, 4));

  EXPECT_EQ(editor.getCorrectCursorPosition(), Coordinates(1, 1));

  editor.moveLeft(1, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 3));
  editor.moveRight(2, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 5));
  editor.moveHome(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 0));
  editor.moveEnd(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 12));
  editor.moveUp(1, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5));
  editor.moveDown(1, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 12));
  editor.moveTop(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0));
  editor.moveBottom(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 12));

  editor.setCursorPosition(Coordinates(0, 1));
  editor.selectWordUnderCursor();
  EXPECT_EQ(editor.getSelectedText(), "alpha");
  editor.clearSelection();
  EXPECT_FALSE(editor.hasSelection());

  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  DeleteSelectionDirect();
  EXPECT_EQ(editor.getText(), "\n\tbeta gamma");

  editor.insertText("start");
  EXPECT_EQ(editor.getText(), "start\n\tbeta gamma");
  editor.setCursorPosition(Coordinates(0, 0));
  editor.delete_();
  EXPECT_EQ(editor.getText(), "tart\n\tbeta gamma");
  BackspaceDirect();
  EXPECT_EQ(editor.getText(), "tart\n\tbeta gamma");

  editor.setShortcut(TextEditor::ShortcutId::MoveUp, Shortcut(ImGuiKey_W, ShortcutModifier::Ctrl));
  EXPECT_THAT(ShortcutForDirect(TextEditor::ShortcutId::MoveUp),
              ElementsAre(AllOf(Field("key1", &Shortcut::key1, ImGuiKey_W),
                                Field("modifiers", &Shortcut::modifiers, ShortcutModifier::Ctrl)),
                          Field("key1", &Shortcut::key1, ImGuiKey_None)));
}

// ============================================================================
// SELECTION TESTS
// ============================================================================

TEST_F(TextEditorTests, SelectAllSelectsEntireBuffer) {
  editor.setText("Hello world");
  editor.selectAll();
  EXPECT_EQ(editor.getSelectedText(), "Hello world")
      << "selectAll should select entire buffer content";
}

TEST_F(TextEditorTests, ClearSelectionCollapsesActiveSelection) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  editor.setCursorPosition(Coordinates(0, 5));
  ASSERT_TRUE(editor.hasSelection()) << "precondition: a selection exists";

  editor.clearSelection();

  EXPECT_FALSE(editor.hasSelection())
      << "clearSelection should collapse the active text selection to the caret";
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5))
      << "clearSelection should leave the cursor where it was";
}

TEST_F(TextEditorTests, ClearSelectionIsNoOpWhenEmpty) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 3));
  ASSERT_FALSE(editor.hasSelection()) << "precondition: no selection";

  editor.clearSelection();

  EXPECT_FALSE(editor.hasSelection()) << "clearSelection should be a no-op with no selection";
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 3))
      << "clearSelection should not move the cursor when there is nothing to clear";
}

TEST_F(TextEditorTests, ShiftRightExpandsSelection) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 0));
  editor.moveRight(1, true, false);  // select=true
  EXPECT_TRUE(editor.hasSelection()) << "Should have selection after Shift+Right";
  EXPECT_EQ(editor.getSelectedText(), "H") << "Selection should contain single character 'H'";
}

TEST_F(TextEditorTests, ShiftLeftContractsSelection) {
  editor.setText("Hello");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 3));
  // `setSelection` doesn't move the cursor, so put it explicitly at
  // the selection's end before contracting - `moveLeft(_, select)`
  // grows/shrinks relative to the cursor position, not the
  // selection bounds.
  editor.setCursorPosition(Coordinates(0, 3));
  editor.moveLeft(1, true, false);
  // After contracting left, selection should be from (0,0) to (0,2)
  EXPECT_EQ(editor.getSelectedText(), "He") << "Selection should be contracted to 'He'";
}

TEST_F(TextEditorTests, SelectionStartAndEnd) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  EXPECT_EQ(editor.getSelectedText(), "Hello") << "setSelection should select specified range";
}

TEST_F(TextEditorTests, VisibleSelectionEndBacksUpFromExclusiveMultilineEnd) {
  editor.setText("abc\ndef");

  editor.setCursorPosition(Coordinates(0, 1));
  EXPECT_EQ(VisibleSelectionEndCoordinatesDirect(), Coordinates(0, 0));

  editor.setSelection(Coordinates(0, 1), Coordinates(0, 3));
  EXPECT_EQ(VisibleSelectionEndCoordinatesDirect(), Coordinates(0, 2));

  editor.setSelection(Coordinates(0, 1), Coordinates(1, 0));
  EXPECT_EQ(VisibleSelectionEndCoordinatesDirect(), Coordinates(0, 3));
}

TEST_F(TextEditorTests, HasSelectionReturnsFalseWhenNoSelection) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 0));
  EXPECT_FALSE(editor.hasSelection())
      << "hasSelection should return false after setCursorPosition clears selection";
}

TEST_F(TextEditorTests, SetSelectionStartPreservesEnd) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  editor.setSelectionStart(Coordinates(0, 2));
  // Selection should now span from (0, 2) to (0, 5)
  EXPECT_EQ(editor.getSelectedText(), "llo")
      << "setSelectionStart should adjust start while preserving end";
}

TEST_F(TextEditorTests, SetSelectionEndPreservesStart) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  editor.setSelectionEnd(Coordinates(0, 8));
  // Selection should now span from (0, 0) to (0, 8)
  EXPECT_EQ(editor.getSelectedText(), "Hello wo")
      << "setSelectionEnd should adjust end while preserving start";
}

// ============================================================================
// INSERTION & DELETION TESTS
// ============================================================================

TEST_F(TextEditorTests, InsertTextAddsCharacters) {
  editor.setText("");
  editor.insertText("Hello");
  EXPECT_EQ(editor.getText(), "Hello") << "insertText should add text to buffer";
}

TEST_F(TextEditorTests, DeleteDeletesCharacterAtCursor) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 1));
  editor.delete_();
  EXPECT_EQ(editor.getText(), "Hllo") << "delete should remove character at cursor";
}

TEST_F(TextEditorTests, DeleteAtLineEndMergesWithNextLine) {
  editor.setText("Hello\nWorld");
  editor.setCursorPosition(Coordinates(0, 5));
  editor.delete_();
  EXPECT_EQ(editor.getText(), "HelloWorld") << "delete at line end should merge with next line";
}

TEST_F(TextEditorTests, DeleteOnLastCharacterOfLastLineDoesNothing) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  editor.delete_();
  EXPECT_EQ(editor.getText(), "Hello") << "delete on last character should not delete";
}

TEST_F(TextEditorTests, InsertTextWithSelection) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  editor.insertText("Hi");
  EXPECT_EQ(editor.getText(), "Hi world") << "insertText with selection should replace selection";
}

// ============================================================================
// UNDO/REDO TESTS
//
// IMPORTANT: `editor.insertText()` is a raw-primitive that does NOT record
// undo entries - only the user-facing path (`enterCharacter`, `backspace`,
// `delete_`, `cut`, `paste`) records undo. These tests exercise the real
// user-facing path. If a future refactor makes `insertText` participate in
// the undo system, additional tests for that direct-API case should be
// added separately.
// ============================================================================

TEST_F(TextEditorTests, UndoReversesInsertion) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  editor.enterCharacter('!', /*shift=*/false);
  EXPECT_EQ(editor.getText(), "Hello!");
  editor.undo();
  EXPECT_EQ(editor.getText(), "Hello") << "undo should revert insertion";
}

TEST_F(TextEditorTests, UndoReversesDeletion) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 2));
  // `delete_()` removes the character at the cursor (column 2 = first
  // 'l'), so "Hello" → "Helo". Previously this test expected "Hllo",
  // which is what *backspace* would produce.
  editor.delete_();
  EXPECT_EQ(editor.getText(), "Helo");
  editor.undo();
  EXPECT_EQ(editor.getText(), "Hello") << "undo should revert deletion";
}

TEST_F(TextEditorTests, RedoRestoresAfterUndo) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  editor.enterCharacter('!', /*shift=*/false);
  editor.undo();
  editor.redo();
  EXPECT_EQ(editor.getText(), "Hello!") << "redo should restore undone change";
}

TEST_F(TextEditorTests, MultipleUndoStepsBackthrough) {
  editor.setText("H");
  editor.setCursorPosition(Coordinates(0, 1));
  editor.enterCharacter('e', /*shift=*/false);
  editor.enterCharacter('l', /*shift=*/false);
  editor.enterCharacter('l', /*shift=*/false);
  editor.enterCharacter('o', /*shift=*/false);
  EXPECT_EQ(editor.getText(), "Hello");
  editor.undo(3);
  EXPECT_EQ(editor.getText(), "He") << "undo(3) should step back 3 operations";
}

TEST_F(TextEditorTests, RedoIsClearedAfterNewEdit) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  editor.enterCharacter('!', /*shift=*/false);
  editor.undo();
  EXPECT_TRUE(editor.canRedo()) << "Should be able to redo after undo";
  editor.enterCharacter('?', /*shift=*/false);
  EXPECT_FALSE(editor.canRedo()) << "redo should be cleared after new edit";
}

TEST_F(TextEditorTests, CanUndoReturnsFalseAtStart) {
  editor.setText("Hello");
  EXPECT_FALSE(editor.canUndo()) << "canUndo should return false with no undo history";
}

TEST_F(TextEditorTests, CanUndoReturnsTrueAfterEdit) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  editor.enterCharacter('!', /*shift=*/false);
  EXPECT_TRUE(editor.canUndo()) << "canUndo should return true after edit";
}

// ============================================================================
// DOUBLE-CLICK WORD SELECTION TESTS
// ============================================================================

TEST_F(TextEditorTests, SelectWordUnderCursorSelectsWord) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 2));  // Inside "Hello"
  editor.selectWordUnderCursor();
  EXPECT_EQ(editor.getSelectedText(), "Hello") << "selectWordUnderCursor should select entire word";
}

TEST_F(TextEditorTests, SelectWordAtPunctuation) {
  editor.setText("Hello, world");
  editor.setCursorPosition(Coordinates(0, 5));  // On the comma
  editor.selectWordUnderCursor();
  // Comma is a punctuation token, so it should be selected as a single unit
  EXPECT_EQ(editor.getSelectedText(), ",")
      << "selectWordUnderCursor on punctuation should select punctuation run";
}

TEST_F(TextEditorTests, SelectWordOnWhitespace) {
  editor.setText("Hello  world");
  editor.setCursorPosition(Coordinates(0, 6));  // On the space
  editor.selectWordUnderCursor();
  // Should select the whitespace run
  EXPECT_EQ(editor.getSelectedText(), "  ")
      << "selectWordUnderCursor on whitespace should select whitespace run";
}

// ============================================================================
// MULTI-LINE EDITING TESTS
// ============================================================================

TEST_F(TextEditorTests, PasteMultiLineText) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  editor.insertText("!\nWorld");
  EXPECT_EQ(editor.getText(), "Hello!\nWorld") << "insertText should handle multi-line text";
}

TEST_F(TextEditorTests, SelectionSpanningMultipleLines) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setSelection(Coordinates(0, 2), Coordinates(2, 2));
  EXPECT_EQ(editor.getSelectedText(), "ne1\nLine2\nLi")
      << "setSelection should select across multiple lines";
}

TEST_F(TextEditorTests, InsertNewlineAtLineStart) {
  editor.setText("Hello\nWorld");
  editor.setCursorPosition(Coordinates(1, 0));
  editor.insertText("\n");
  EXPECT_EQ(editor.getText(), "Hello\n\nWorld") << "insertText newline should split line";
}

// ============================================================================
// CLIPBOARD TESTS
// ============================================================================

TEST_F(TextEditorTests, CopyWithSelection) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  editor.copy();
  const char* clipboard = ImGui::GetClipboardText();
  EXPECT_STREQ(clipboard, "Hello") << "copy with selection should copy selected text";
}

TEST_F(TextEditorTests, CopyWithoutSelectionCopiesLine) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.copy();
  const char* clipboard = ImGui::GetClipboardText();
  EXPECT_STREQ(clipboard, "Hello") << "copy without selection should copy entire line";
}

TEST_F(TextEditorTests, CutWithSelection) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  editor.cut();
  EXPECT_EQ(editor.getText(), " world") << "cut should remove selected text and copy to clipboard";
  const char* clipboard = ImGui::GetClipboardText();
  EXPECT_STREQ(clipboard, "Hello");
}

TEST_F(TextEditorTests, CutCapturesDeleteIntentAndUndoRestoresText) {
  editor.setText("Hello world");
  editor.resetTextChanged();
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));

  editor.cut();

  std::vector<SourceEditIntent> intents = editor.takePendingSourceEditIntents();
  EXPECT_THAT(intents, ElementsAre(SourceEditIntentIs(0u, 5u, "", SourceEditIntentKind::Delete)));

  editor.undo();
  EXPECT_EQ(editor.getText(), "Hello world");
}

TEST_F(TextEditorTests, CutWithoutSelectionDoesNothing) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.cut();
  EXPECT_EQ(editor.getText(), "Hello") << "cut without selection should not delete";
}

TEST_F(TextEditorTests, PasteInsertsClipboardText) {
  editor.setText("Hello");
  editor.resetTextChanged();
  ImGui::SetClipboardText(" world");
  editor.setCursorPosition(Coordinates(0, 5));
  editor.paste();
  EXPECT_EQ(editor.getText(), "Hello world") << "paste should insert clipboard text at cursor";

  std::vector<SourceEditIntent> intents = editor.takePendingSourceEditIntents();
  EXPECT_THAT(intents,
              ElementsAre(SourceEditIntentIs(5u, 0u, " world", SourceEditIntentKind::Insert)));
}

TEST_F(TextEditorTests, PasteWithSelectionReplacesSelection) {
  editor.setText("Hello world");
  editor.resetTextChanged();
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  ImGui::SetClipboardText("Hi");
  editor.paste();
  EXPECT_EQ(editor.getText(), "Hi world") << "paste with selection should replace selection";

  std::vector<SourceEditIntent> intents = editor.takePendingSourceEditIntents();
  EXPECT_THAT(intents,
              ElementsAre(SourceEditIntentIs(0u, 5u, "Hi", SourceEditIntentKind::Replace)));

  editor.undo();
  EXPECT_EQ(editor.getText(), "Hello world");
}

TEST_F(TextEditorTests, PasteWithEmptyOrUnavailableClipboardIsNoOp) {
  editor.setText("Hello");
  editor.resetTextChanged();
  editor.setCursorPosition(Coordinates(0, 5));

  ImGui::SetClipboardText("");
  editor.paste();
  EXPECT_EQ(editor.getText(), "Hello");
  EXPECT_TRUE(editor.takePendingSourceEditIntents().empty());

  ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
  platformIo.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* { return nullptr; };
  editor.paste();
  EXPECT_EQ(editor.getText(), "Hello");
  EXPECT_TRUE(editor.takePendingSourceEditIntents().empty());
}

TEST_F(TextEditorTests, ProcessReplaceCapturesReplaceIntentAndUndoRestoresText) {
  editor.setText("red blue red");
  editor.resetTextChanged();

  editor.processReplace("red", "green");

  EXPECT_EQ(editor.getText(), "green blue red");
  std::vector<SourceEditIntent> intents = editor.takePendingSourceEditIntents();
  EXPECT_THAT(intents,
              ElementsAre(SourceEditIntentIs(0u, 3u, "green", SourceEditIntentKind::Replace)));

  editor.undo();
  EXPECT_EQ(editor.getText(), "red blue red");
}

}  // namespace donner::editor
