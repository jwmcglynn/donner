#include "donner/editor/tests/TextEditorTestFixture.h"

namespace donner::editor {

using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::Gt;
using ::testing::IsEmpty;

// ============================================================================
// RENDERED SOURCE VIEW TESTS
// ============================================================================

TEST_F(TextEditorTests, RenderBuildsWrappedVisualRowsForLongXmlLine) {
  editor.setText(R"(  <rect id="target" x="10" y="20" width="30" height="40" fill="red"/>)");

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  ASSERT_GT(VisualLineCount(), 1);
  const int continuationIndex = FirstContinuationVisualLineForLine(0);
  ASSERT_NE(continuationIndex, -1);
  EXPECT_TRUE(VisualLineIsContinuation(continuationIndex));
  EXPECT_EQ(VisualLineIndentColumns(continuationIndex), 8);
  EXPECT_FALSE(editor.isImGuiChildIgnored());
  EXPECT_TRUE(editor.wordWrapEnabled());
  EXPECT_FLOAT_EQ(LastScrollX(), 0.0f);
}

TEST_F(TextEditorTests, InlineSettingsSetExpectedEditorState) {
  editor.setSmartIndent(false);
  editor.setAutoIndentOnPaste(true);
  editor.setHighlightLine(false);
  editor.setCompleteBraces(false);
  editor.setFunctionDeclarationTooltip(false);
  editor.setActiveAutocomplete(true);
  editor.setScrollbarMarkers(true);
  editor.setSidebarVisible(false);
  editor.setFoldEnabled(true);
  editor.setWordWrapEnabled(false);
  editor.setUIScale(1.25f);
  editor.setUIFontSize(14.0f);

  EXPECT_TRUE(AutoIndentOnPasteEnabled());
  EXPECT_FALSE(HighlightLineEnabled());
  EXPECT_FALSE(FunctionDeclarationTooltipEnabled());
  EXPECT_TRUE(ScrollbarMarkersEnabled());
  EXPECT_FALSE(SidebarVisible());
  EXPECT_TRUE(FoldEnabled());
  EXPECT_FALSE(editor.wordWrapEnabled());
  EXPECT_FLOAT_EQ(UiScale(), 1.25f);
  EXPECT_FLOAT_EQ(UiFontSize(), 14.0f);
}

TEST_F(TextEditorTests, WrappedHitTestingMapsContinuationRowToLogicalColumn) {
  editor.setText(R"(  <rect id="target" x="10" y="20" width="30" height="40" fill="red"/>)");

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  const int continuationIndex = FirstContinuationVisualLineForLine(0);
  ASSERT_NE(continuationIndex, -1);
  ASSERT_GT(VisualLineEndColumn(continuationIndex), VisualLineStartColumn(continuationIndex) + 2);

  const Coordinates hit = CoordinatesAtVisualTextOffset(continuationIndex, 2);

  EXPECT_EQ(hit, Coordinates(0, VisualLineStartColumn(continuationIndex) + 2));
}

TEST_F(TextEditorTests, FocusPartitionHidesLinesFromRenderedVisualLayout) {
  editor.setText("root\nhidden-a\nhidden-b\ntarget\nclose");
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 3, .endLine = 4}},
      .dimmed = {LineRange{.startLine = 0, .endLine = 1}, LineRange{.startLine = 4, .endLine = 5}},
      .hidden = {LineRange{.startLine = 1, .endLine = 3}},
  });

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  EXPECT_THAT(VisualLineLogicalLines(), ElementsAre(0, 1, 3, 4));
  ASSERT_GE(VisualLineCount(), 3);
  EXPECT_TRUE(VisualLineIsFocusHiddenPlaceholder(1));
  EXPECT_EQ(VisualLineHiddenRange(1), (LineRange{.startLine = 1, .endLine = 3}));
  EXPECT_EQ(CoordinatesAtVisualTextOffset(2, 2), Coordinates(3, 2));
}

TEST_F(TextEditorTests, FocusPartitionDirectPredicatesCoverOverlapAndExpansion) {
  const LineRange hiddenRange{.startLine = 4, .endLine = 5};

  EXPECT_FALSE(IsLineHiddenByFocusDirect(4));
  EXPECT_FALSE(IsLineReferenceColoredByFocusDirect(1));
  EXPECT_FALSE(IsLineDimmedByFocusDirect(3));
  EXPECT_FALSE(IsLineExpandedHiddenByFocusDirect(4));
  EXPECT_FALSE(FocusHiddenRangeForLineDirect(4).has_value());
  EXPECT_FALSE(IsFocusHiddenRangeExpandedDirect(hiddenRange));

  const FocusPartition partition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 1},
                    LineRange{.startLine = 2, .endLine = 3}},
      .referenceColor = {LineRange{.startLine = 1, .endLine = 3}},
      .dimmed = {LineRange{.startLine = 3, .endLine = 5}},
      .hidden = {hiddenRange},
  };
  editor.setFocusPartition(partition);

  EXPECT_FALSE(IsLineHiddenByFocusDirect(3));
  EXPECT_TRUE(IsLineHiddenByFocusDirect(4));
  EXPECT_TRUE(IsLineReferenceColoredByFocusDirect(1));
  EXPECT_FALSE(IsLineReferenceColoredByFocusDirect(2));
  EXPECT_TRUE(IsLineDimmedByFocusDirect(3));
  EXPECT_FALSE(IsLineDimmedByFocusDirect(2));
  EXPECT_EQ(FocusHiddenRangeForLineDirect(4), hiddenRange);
  EXPECT_FALSE(FocusHiddenRangeForLineDirect(5).has_value());

  ExpandFocusHiddenRangeDirect(LineRange{.startLine = 5, .endLine = 5});
  EXPECT_THAT(ExpandedFocusHiddenRanges(), IsEmpty());

  ExpandFocusHiddenRangeDirect(hiddenRange);
  EXPECT_THAT(ExpandedFocusHiddenRanges(), ElementsAre(LineRangeIs(4, 5)));
  EXPECT_TRUE(IsFocusHiddenRangeExpandedDirect(hiddenRange));
  EXPECT_TRUE(IsLineExpandedHiddenByFocusDirect(4));
  EXPECT_FALSE(IsLineHiddenByFocusDirect(4));
  EXPECT_TRUE(IsLineDimmedByFocusDirect(4));

  ExpandFocusHiddenRangeDirect(hiddenRange);
  EXPECT_THAT(ExpandedFocusHiddenRanges(), ElementsAre(LineRangeIs(4, 5)));

  editor.setFocusPartition(partition);
  EXPECT_THAT(ExpandedFocusHiddenRanges(), ElementsAre(LineRangeIs(4, 5)));

  FocusPartition changed = partition;
  changed.hidden = {LineRange{.startLine = 4, .endLine = 6}};
  editor.setFocusPartition(changed);
  EXPECT_THAT(ExpandedFocusHiddenRanges(), IsEmpty());
}

TEST_F(TextEditorTests, ClickingFocusHiddenPlaceholderExpandsRangeWithoutMovingCursor) {
  editor.setText("root\nhidden-a\nhidden-b\ntarget\nclose");
  const FocusPartition partition{
      .fullColor = {LineRange{.startLine = 3, .endLine = 4}},
      .dimmed = {LineRange{.startLine = 0, .endLine = 1}, LineRange{.startLine = 4, .endLine = 5}},
      .hidden = {LineRange{.startLine = 1, .endLine = 3}},
  };
  editor.setFocusPartition(partition);
  editor.setCursorPosition(Coordinates(3, 0));

  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  ASSERT_TRUE(VisualLineIsFocusHiddenPlaceholder(1));

  const ImVec2 clickPos =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/1, /*visualColumnOffset=*/1);
  RenderEditorFrameWithMouse(clickPos, false, ImVec2(300.0f, 180.0f));
  RenderEditorFrameWithMouse(clickPos, true, ImVec2(300.0f, 180.0f));

  EXPECT_THAT(VisualLineLogicalLines(), ElementsAre(0, 1, 2, 3, 4));
  EXPECT_FALSE(VisualLineIsFocusHiddenPlaceholder(1));
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(3, 0));
  EXPECT_FALSE(editor.isCursorPositionChanged());

  editor.setFocusPartition(partition);
  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  EXPECT_THAT(VisualLineLogicalLines(), ElementsAre(0, 1, 2, 3, 4));
}

TEST_F(TextEditorTests, FocusHiddenPlaceholderExpansionRejectsInvalidRows) {
  editor.setText("root\nhidden\ntarget");
  EXPECT_FALSE(TryExpandFocusHiddenPlaceholderAtDirect(ImVec2(0.0f, 0.0f)));

  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 2, .endLine = 3}},
      .hidden = {LineRange{.startLine = 1, .endLine = 2}},
  });
  RenderEditorFrame(ImVec2(300.0f, 160.0f));
  ASSERT_TRUE(VisualLineIsFocusHiddenPlaceholder(1));

  EXPECT_FALSE(TryExpandFocusHiddenPlaceholderAtDirect(
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/1)));

  ImVec2 above = ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/1);
  above.y -= CharacterAdvanceY() * 2.0f;
  EXPECT_FALSE(TryExpandFocusHiddenPlaceholderAtDirect(above));

  ImVec2 below = ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/1);
  below.y += CharacterAdvanceY() * 20.0f;
  EXPECT_FALSE(TryExpandFocusHiddenPlaceholderAtDirect(below));

  EXPECT_TRUE(TryExpandFocusHiddenPlaceholderAtDirect(
      ScreenPointAtVisualTextOffset(/*visualIndex=*/1, /*visualColumnOffset=*/1)));
  EXPECT_EQ(ExpandedFocusHiddenRanges(),
            (std::vector<LineRange>{LineRange{.startLine = 1, .endLine = 2}}));
}

TEST_F(TextEditorTests, AuthoredReferenceEndpointsResolveTabsAndMultibyteText) {
  editor.setText("\t漢é var(--Ink)\n漢\t--Ink: red");
  editor.setSourceFocusPartition(FocusPartition{
      .referenceLinks = {{{0, 11}, {1, 4}}},
  });
  EXPECT_THAT(ActiveFocusPartition().referenceLinks,
              ElementsAre(FocusReferenceLinkIs({0, 9}, {1, 2})));
}

TEST_F(TextEditorTests, AuthoredReferencesRetainOrderAcrossSharedAndUnsortedEndpoints) {
  editor.setText("漢\talpha beta\nλ gamma");
  editor.setSourceFocusPartition(FocusPartition{
      .referenceLinks = {{{1, 3}, {0, 10}}, {{0, 10}, {0, 4}}, {{0, 4}, {1, 3}}},
  });
  EXPECT_THAT(
      ActiveFocusPartition().referenceLinks,
      ElementsAre(FocusReferenceLinkIs({1, 2}, {0, 8}), FocusReferenceLinkIs({0, 8}, {0, 2}),
                  FocusReferenceLinkIs({0, 2}, {1, 2})));
}

TEST_F(TextEditorTests, CursorInsideFocusRangeTracksVisibleFocusBrightnessLines) {
  editor.setText("root\nreference\ntarget\nclosing\nhidden");
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 2, .endLine = 3}},
      .referenceColor = {LineRange{.startLine = 1, .endLine = 2}},
      .dimmed = {LineRange{.startLine = 0, .endLine = 1}, LineRange{.startLine = 3, .endLine = 4}},
      .hidden = {LineRange{.startLine = 4, .endLine = 5}},
  });

  editor.setCursorPosition(Coordinates(2, 1));
  EXPECT_TRUE(editor.isCursorInsideFocusRange());

  editor.setCursorPosition(Coordinates(0, 0));
  EXPECT_TRUE(editor.isCursorInsideFocusRange());

  editor.setCursorPosition(Coordinates(1, 0));
  EXPECT_TRUE(editor.isCursorInsideFocusRange());

  editor.setCursorPosition(Coordinates(4, 0));
  EXPECT_FALSE(editor.isCursorInsideFocusRange());

  editor.clearFocusPartition();
  editor.setCursorPosition(Coordinates(2, 1));
  EXPECT_FALSE(editor.isCursorInsideFocusRange());
}

TEST_F(TextEditorTests, ExternalSourceEditQueuesRenderedFlashDecoration) {
  editor.setText("<svg></svg>");
  editor.resetTextChanged();

  editor.applyExternalSourceEdit(5, 0, "<g/>");
  RenderEditorFrame(ImVec2(300.0f, 120.0f));

  ASSERT_TRUE(HasActiveSourceFlash());
  const std::vector<ActiveFlash> flashes = ActiveSourceFlashes();
  EXPECT_THAT(flashes, ElementsAre(ActiveFlashIs(5, 9, Gt(0.0f))));
}

TEST_F(TextEditorTests, ExternalSourceEditInsideSelectionExtendsSelection) {
  constexpr std::string_view kSource =
      R"(<svg><rect id="r1" x="0" y="0" width="10" height="10"/></svg>)";
  constexpr std::string_view kInserted = " transform=\"translate(5)\"";
  editor.setText(kSource);
  editor.resetTextChanged();

  const std::size_t selectionStart = kSource.find("<rect");
  ASSERT_NE(selectionStart, std::string_view::npos);
  const std::size_t selectionEnd = kSource.find("/>", selectionStart);
  ASSERT_NE(selectionEnd, std::string_view::npos);
  const std::size_t selectedSourceEnd = selectionEnd + 2;
  editor.setSelection(editor.getCoordinatesAtByteOffset(selectionStart),
                      editor.getCoordinatesAtByteOffset(selectedSourceEnd));
  editor.setCursorPosition(editor.getCoordinatesAtByteOffset(selectionStart));

  editor.applyExternalSourceEdit(selectionEnd, 0, kInserted);

  EXPECT_EQ(
      editor.getSelectedText(),
      R"expected(<rect id="r1" x="0" y="0" width="10" height="10" transform="translate(5)"/>)expected");
  EXPECT_EQ(editor.getCursorPosition(), editor.getCoordinatesAtByteOffset(selectionStart));
}

TEST_F(TextEditorTests, ExternalSourceEditInsideReverseSelectionExtendsSelection) {
  constexpr std::string_view kSource =
      R"(<svg><rect id="r1" x="0" y="0" width="10" height="10"/></svg>)";
  constexpr std::string_view kInserted = " transform=\"translate(5)\"";
  editor.setText(kSource);
  editor.resetTextChanged();

  const std::size_t selectionStart = kSource.find("<rect");
  ASSERT_NE(selectionStart, std::string_view::npos);
  const std::size_t selectionEnd = kSource.find("/>", selectionStart);
  ASSERT_NE(selectionEnd, std::string_view::npos);
  const std::size_t selectedSourceEnd = selectionEnd + 2;
  editor.setSelection(editor.getCoordinatesAtByteOffset(selectedSourceEnd),
                      editor.getCoordinatesAtByteOffset(selectionStart));

  editor.applyExternalSourceEdit(selectionEnd, 0, kInserted);

  EXPECT_EQ(
      editor.getSelectedText(),
      R"expected(<rect id="r1" x="0" y="0" width="10" height="10" transform="translate(5)"/>)expected");
}

TEST_F(TextEditorTests, SourceFocusModeContextMenuStateAndToggleRequestAreConsumable) {
  editor.setSourceFocusModeContextMenu(true);

  EXPECT_TRUE(SourceFocusModeContextMenuVisible());
  EXPECT_TRUE(SourceFocusModeContextMenuChecked());
  EXPECT_FALSE(editor.takeSourceFocusModeContextMenuToggleRequest());

  RequestSourceFocusModeContextMenuToggle();
  EXPECT_TRUE(editor.takeSourceFocusModeContextMenuToggleRequest());
  EXPECT_FALSE(editor.takeSourceFocusModeContextMenuToggleRequest());

  editor.clearSourceFocusModeContextMenu();
  EXPECT_FALSE(SourceFocusModeContextMenuVisible());
}

TEST_F(TextEditorTests, FocusReferenceConnectorsUseCatenaryRopesBetweenEndpoints) {
  editor.setText(
      "  <defs>\n"
      "    <linearGradient id=\"grad\"/>\n"
      "  </defs>\n"
      "  <rect fill=\"url(#grad)\"/>\n"
      "  <circle stroke=\"url(#grad)\"/>\n");
  const FocusReferenceLink rectLink{
      .from = SourcePoint{.line = 3, .column = 19},
      .to = SourcePoint{.line = 1, .column = 4},
  };
  const FocusReferenceLink circleLink{
      .from = SourcePoint{.line = 4, .column = 23},
      .to = SourcePoint{.line = 1, .column = 4},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 5}},
      .referenceLinks = {rectLink, circleLink},
  });

  RenderEditorFrame(ImVec2(520.0f, 180.0f));

  auto rectLayout = FocusReferenceLayout(rectLink, 0);
  auto circleLayout = FocusReferenceLayout(circleLink, 1);
  ASSERT_TRUE(rectLayout.has_value());
  ASSERT_TRUE(circleLayout.has_value());

  const float baselineY = TextBaselineOffsetY();
  const ImVec2 rectSourceTop = ScreenPointAtCoordinates(Coordinates(3, 19));
  const ImVec2 gradientTargetTop = ScreenPointAtCoordinates(Coordinates(1, 4));
  const ImVec2 rectReferenceStart = ScreenPointAtCoordinates(Coordinates(3, 18));
  const ImVec2 rectReferenceEnd = ScreenPointAtCoordinates(Coordinates(3, 23));
  EXPECT_TRUE(rectLayout->hasSourceUnderline);
  EXPECT_FLOAT_EQ(rectLayout->sourceUnderline.start.x, rectReferenceStart.x);
  EXPECT_FLOAT_EQ(rectLayout->sourceUnderline.end.x, rectReferenceEnd.x);
  EXPECT_FLOAT_EQ(rectLayout->start.x,
                  (rectLayout->sourceUnderline.start.x + rectLayout->sourceUnderline.end.x) * 0.5f);
  EXPECT_FLOAT_EQ(rectLayout->start.y, rectLayout->sourceUnderline.start.y);
  EXPECT_GT(rectLayout->start.y, rectSourceTop.y + baselineY);
  EXPECT_FLOAT_EQ(rectLayout->tip.y, gradientTargetTop.y + baselineY);

  EXPECT_NE(rectLayout->color, circleLayout->color);
  const float alpha = ImGui::ColorConvertU32ToFloat4(rectLayout->color).w;
  EXPECT_GE(alpha, 0.45f);
  EXPECT_LE(alpha, 0.55f);

  EXPECT_TRUE(FocusReferenceRopePathIsBezier(rectLink));
  const FrameCostBreakdown::SourceRopes& ropeCost = editor.lastSourceRopeCost();
  EXPECT_EQ(ropeCost.candidateCount, 2);
  EXPECT_EQ(ropeCost.laidOutCount, 2);
  EXPECT_EQ(ropeCost.drawnCount, 2);
  EXPECT_EQ(ropeCost.activeStateCount, 2);
  EXPECT_GE(ropeCost.layoutMs, 0.0);
  EXPECT_GE(ropeCost.updateMs, 0.0);
  EXPECT_GE(ropeCost.drawMs, 0.0);
  const std::optional<Box2d> rectBounds = FocusReferenceRopeBounds(rectLink);
  ASSERT_TRUE(rectBounds.has_value());
  EXPECT_LE(rectBounds->bottomRight.x, std::max(rectLayout->start.x, rectLayout->tip.x) + 3.0f)
      << "Catenary rope should hang between endpoints instead of routing through a right lane";
  EXPECT_GT(rectBounds->bottomRight.y, std::max(rectLayout->start.y, rectLayout->tip.y));
  ASSERT_TRUE(editor.nextRopeAnimationWakeSeconds().has_value());
  EXPECT_FLOAT_EQ(*editor.nextRopeAnimationWakeSeconds(), 1.0f / 60.0f);
}

TEST_F(TextEditorTests, FocusReferenceRopeOptionsUseDenseFastRopeTuning) {
  const RopeSimulationOptions options = FocusReferenceRopeOptions();

  EXPECT_GE(options.segmentCount, 28);
  EXPECT_GE(options.constraintIterations, 10);
  EXPECT_GE(options.gravityPxPerSec2, 180.0);
  EXPECT_LE(options.scrollResponse, 0.01);
  EXPECT_LE(options.maxScrollImpulsePx, 0.8);
  EXPECT_GE(options.catenarySlackRatio, 0.18);
  EXPECT_GE(options.catenaryMinSlackPx, 30.0);
  EXPECT_GE(options.catenaryMaxSlackPx, 120.0);
  EXPECT_LE(options.initialImpulsePx, 0.25);
  EXPECT_LE(options.settleRestDistanceThresholdPx, 0.45);
  EXPECT_LT(options.overdueDamping, options.damping);
  EXPECT_LE(options.overdueDampingRampSeconds, 1.5);
  EXPECT_GE(options.catenaryRestoringForcePerSec2, 600.0);
  EXPECT_EQ(options.endpointImpulse, 0.0);
  EXPECT_EQ(options.maxEndpointImpulsePx, 0.0);
  EXPECT_LE(options.endpointMotionVelocityRetention, 0.25);
  EXPECT_GE(options.endpointCatenaryBlend, 0.15);
}

TEST_F(TextEditorTests, FocusReferenceConnectorLayoutRejectsHiddenEndpoints) {
  editor.setText("from\nto\nvisible");

  const FocusReferenceLink hiddenSource{
      .from = SourcePoint{.line = 0, .column = 0},
      .to = SourcePoint{.line = 2, .column = 0},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 2, .endLine = 3}},
      .hidden = {LineRange{.startLine = 0, .endLine = 1}},
      .referenceLinks = {hiddenSource},
  });
  RenderEditorFrame(ImVec2(360.0f, 140.0f));
  EXPECT_FALSE(FocusReferenceLayout(hiddenSource, 0).has_value());

  const FocusReferenceLink hiddenTarget{
      .from = SourcePoint{.line = 0, .column = 0},
      .to = SourcePoint{.line = 1, .column = 0},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 1}},
      .hidden = {LineRange{.startLine = 1, .endLine = 2}},
      .referenceLinks = {hiddenTarget},
  });
  RenderEditorFrame(ImVec2(360.0f, 140.0f));
  EXPECT_FALSE(FocusReferenceLayout(hiddenTarget, 0).has_value());
}

TEST_F(TextEditorTests, FocusReferenceSourceUnderlineHandlesReferenceCharactersAndPunctuation) {
  const std::string source = "\nfill:url(#foo-bar.baz:50%) !";
  editor.setText(source);
  RenderEditorFrame(ImVec2(420.0f, 140.0f));

  EXPECT_FALSE(FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 0, .column = 0}));

  const int percentColumn = static_cast<int>(source.find('%') - source.find('\n') - 1);
  const int closeParenColumn = static_cast<int>(source.find(')') - source.find('\n') - 1);
  ASSERT_GE(percentColumn, 0);
  ASSERT_GE(closeParenColumn, 0);

  const auto percentUnderline =
      FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 1, .column = percentColumn});
  const auto closeParenUnderline =
      FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 1, .column = closeParenColumn});
  ASSERT_TRUE(percentUnderline.has_value());
  ASSERT_TRUE(closeParenUnderline.has_value());
  EXPECT_FLOAT_EQ(closeParenUnderline->start.x, percentUnderline->start.x);
  EXPECT_FLOAT_EQ(closeParenUnderline->end.x, percentUnderline->end.x);

  const auto bangUnderline =
      FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 1, .column = closeParenColumn + 2});
  ASSERT_TRUE(bangUnderline.has_value());
  EXPECT_LT(bangUnderline->start.x, bangUnderline->end.x);
}

std::string LongFocusReferenceSource() {
  std::ostringstream source;
  source << "  <defs>\n"
         << "    <linearGradient id=\"grad\"/>\n"
         << "  </defs>\n"
         << "  <rect fill=\"url(#grad)\"/>\n";
  for (int i = 0; i < 80; ++i) {
    source << "  <!-- filler " << i << " -->\n";
  }
  source << "  <circle stroke=\"url(#grad)\"/>\n";
  return source.str();
}

std::string SaggingFocusReferenceSource() {
  std::ostringstream source;
  for (int line = 0; line < 64; ++line) {
    if (line == 36) {
      source << "target\n";
    } else if (line == 37) {
      source << std::string(90, ' ') << "fill:url(#target)\n";
    } else {
      source << "<!-- filler " << line << " -->\n";
    }
  }
  return source.str();
}

TEST_F(TextEditorTests, FocusReferenceRopesRenderAcrossViewportWithBothEndpointsOffscreen) {
  editor.setText(LongFocusReferenceSource());
  editor.resetTextChanged();

  const FocusReferenceLink crossingLink{
      .from = SourcePoint{.line = 84, .column = 23},
      .to = SourcePoint{.line = 1, .column = 6},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 85}},
      .referenceLinks = {crossingLink},
  });

  constexpr ImVec2 kEditorSize(520.0f, 120.0f);
  RenderEditorFrame(kEditorSize);
  editor.selectAndFocus(Coordinates(42, 2), Coordinates(42, 10));
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);

  EXPECT_GT(LastScrollY(), 0.0f);
  const FrameCostBreakdown::SourceRopes& ropeCost = editor.lastSourceRopeCost();
  EXPECT_EQ(ropeCost.candidateCount, 1);
  EXPECT_EQ(ropeCost.laidOutCount, 1);
  EXPECT_EQ(ropeCost.culledCount, 0);
  EXPECT_EQ(ropeCost.drawnCount, 1);
  EXPECT_EQ(ropeCost.activeStateCount, 1);
  EXPECT_NE(FocusReferenceRope(crossingLink), nullptr);
}

TEST_F(TextEditorTests, FocusReferenceRopesRenderWhenSameSideCatenarySagsIntoViewport) {
  editor.setWordWrapEnabled(false);
  editor.setText(SaggingFocusReferenceSource());
  editor.resetTextChanged();

  const FocusReferenceLink saggingLink{
      .from = SourcePoint{.line = 37, .column = 101},
      .to = SourcePoint{.line = 36, .column = 0},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 64}},
      .referenceLinks = {saggingLink},
  });

  constexpr ImVec2 kEditorSize(520.0f, 120.0f);
  RenderEditorFrame(kEditorSize);
  editor.selectAndFocus(Coordinates(55, 0), Coordinates(55, 6));
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);

  EXPECT_GT(LastScrollY(), 0.0f);
  const auto layout = FocusReferenceLayout(saggingLink, 0);
  ASSERT_TRUE(layout.has_value());
  EXPECT_LT(std::max(layout->start.y, layout->tip.y), FocusReferenceClipTop() - 48.0f)
      << "startY=" << layout->start.y << " tipY=" << layout->tip.y
      << " clipTop=" << FocusReferenceClipTop() << " scrollY=" << LastScrollY();
  const std::optional<Box2d> restCatenaryBounds = FocusReferenceRestCatenaryBounds(saggingLink, 0);
  ASSERT_TRUE(restCatenaryBounds.has_value());
  EXPECT_GT(restCatenaryBounds->bottomRight.y, FocusReferenceClipTop());
  const FrameCostBreakdown::SourceRopes& ropeCost = editor.lastSourceRopeCost();
  EXPECT_EQ(ropeCost.candidateCount, 1);
  EXPECT_EQ(ropeCost.laidOutCount, 1);
  EXPECT_EQ(ropeCost.culledCount, 0);
  EXPECT_EQ(ropeCost.drawnCount, 1);
  EXPECT_EQ(ropeCost.activeStateCount, 1);
  EXPECT_NE(FocusReferenceRope(saggingLink), nullptr);
}

TEST_F(TextEditorTests, FocusReferenceRopesDoNotCountOffscreenRoutesAgainstAnimatedCap) {
  editor.setWordWrapEnabled(false);
  editor.setText(SaggingFocusReferenceSource());
  editor.resetTextChanged();

  std::vector<FocusReferenceLink> links;
  links.reserve(65);
  for (int column = 0; column < 64; ++column) {
    links.push_back(FocusReferenceLink{
        .from = SourcePoint{.line = 36, .column = column},
        .to = SourcePoint{.line = 36, .column = 0},
    });
  }
  const FocusReferenceLink saggingLink{
      .from = SourcePoint{.line = 37, .column = 101},
      .to = SourcePoint{.line = 36, .column = 0},
  };
  links.push_back(saggingLink);
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 64}},
      .referenceLinks = std::move(links),
  });

  constexpr ImVec2 kEditorSize(520.0f, 120.0f);
  RenderEditorFrame(kEditorSize);
  editor.selectAndFocus(Coordinates(55, 0), Coordinates(55, 6));
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);

  const FrameCostBreakdown::SourceRopes& ropeCost = editor.lastSourceRopeCost();
  EXPECT_EQ(ropeCost.candidateCount, 65);
  EXPECT_EQ(ropeCost.laidOutCount, 65);
  EXPECT_EQ(ropeCost.culledCount, 64);
  EXPECT_EQ(ropeCost.drawnCount, 1);
  EXPECT_EQ(ropeCost.activeStateCount, 1);
  EXPECT_NE(FocusReferenceRope(saggingLink), nullptr);
}

TEST_F(TextEditorTests, FocusReferenceLayoutWorkIsBoundedPerFrame) {
  const std::size_t linkCount = kMaximumFocusReferenceLayoutsPerFrame + 32u;
  editor.setWordWrapEnabled(false);
  editor.setText(std::string(linkCount * 2u + 1u, 'x'));
  editor.resetTextChanged();

  std::vector<FocusReferenceLink> links;
  links.reserve(linkCount);
  for (std::size_t i = 0; i < linkCount; ++i) {
    links.push_back(FocusReferenceLink{
        .from = SourcePoint{.line = 0, .column = static_cast<int>(i * 2u)},
        .to = SourcePoint{.line = 0, .column = 0},
    });
  }
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 1}},
      .referenceLinks = std::move(links),
  });

  RenderEditorFrame(ImVec2(760.0f, 160.0f));

  const FrameCostBreakdown::SourceRopes& ropeCost = editor.lastSourceRopeCost();
  EXPECT_EQ(ropeCost.candidateCount, static_cast<int>(linkCount));
  EXPECT_EQ(ropeCost.laidOutCount, static_cast<int>(kMaximumFocusReferenceLayoutsPerFrame));
  EXPECT_LE(ropeCost.drawnCount, static_cast<int>(kMaximumFocusReferenceLayoutsPerFrame));
}

TEST_F(TextEditorTests, FocusReferenceRopesClipToScrolledSourceViewport) {
  editor.setText(LongFocusReferenceSource());
  editor.resetTextChanged();

  const FocusReferenceLink scrolledLink{
      .from = SourcePoint{.line = 84, .column = 23},
      .to = SourcePoint{.line = 1, .column = 6},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 85}},
      .referenceLinks = {scrolledLink},
  });

  constexpr ImVec2 kEditorSize(520.0f, 120.0f);
  RenderEditorFrame(kEditorSize);
  editor.selectAndFocus(Coordinates(84, 2), Coordinates(84, 10));
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);

  EXPECT_GT(LastScrollY(), 0.0f);
  const FrameCostBreakdown::SourceRopes& ropeCost = editor.lastSourceRopeCost();
  EXPECT_EQ(ropeCost.candidateCount, 1);
  EXPECT_EQ(ropeCost.laidOutCount, 1);
  EXPECT_EQ(ropeCost.culledCount, 0);
  EXPECT_EQ(ropeCost.drawnCount, 1);
  EXPECT_EQ(ropeCost.activeStateCount, 1);
  EXPECT_NE(FocusReferenceRope(scrolledLink), nullptr);
}

TEST_F(TextEditorTests, FocusReferenceRopesCullRoutesEntirelyBelowViewport) {
  editor.setText(LongFocusReferenceSource());
  editor.resetTextChanged();

  const FocusReferenceLink belowViewport{
      .from = SourcePoint{.line = 84, .column = 23},
      .to = SourcePoint{.line = 83, .column = 4},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 85}},
      .referenceLinks = {belowViewport},
  });

  RenderEditorFrame(ImVec2(520.0f, 120.0f));

  const FrameCostBreakdown::SourceRopes& ropeCost = editor.lastSourceRopeCost();
  EXPECT_EQ(ropeCost.candidateCount, 1);
  EXPECT_EQ(ropeCost.laidOutCount, 1);
  EXPECT_EQ(ropeCost.culledCount, 1);
  EXPECT_EQ(ropeCost.drawnCount, 0);
  EXPECT_EQ(ropeCost.activeStateCount, 0);
  EXPECT_EQ(FocusReferenceRope(belowViewport), nullptr);
}

TEST_F(TextEditorTests, FocusReferenceRopesUseStaticConnectorsAfterAnimatedCap) {
  constexpr int kLinkCount = 66;
  std::ostringstream source;
  source << "  <defs>\n"
         << "    <linearGradient id=\"grad\"/>\n"
         << "  </defs>\n";

  std::vector<FocusReferenceLink> links;
  links.reserve(kLinkCount);
  for (int i = 0; i < kLinkCount; ++i) {
    source << "  <rect fill=\"url(#grad)\"/>\n";
    links.push_back(FocusReferenceLink{
        .from = SourcePoint{.line = 3 + i, .column = 19},
        .to = SourcePoint{.line = 1, .column = 6},
    });
  }
  editor.setText(source.str());
  editor.resetTextChanged();
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = kLinkCount + 3}},
      .referenceLinks = links,
  });

  RenderEditorFrame(ImVec2(760.0f, 1600.0f));

  const FrameCostBreakdown::SourceRopes& ropeCost = editor.lastSourceRopeCost();
  EXPECT_EQ(ropeCost.candidateCount, kLinkCount);
  EXPECT_EQ(ropeCost.culledCount, 0);
  EXPECT_EQ(ropeCost.drawnCount, kLinkCount);
  EXPECT_EQ(ropeCost.staticDrawnCount, 2);
  EXPECT_EQ(ropeCost.activeStateCount, 64);
}

TEST_F(TextEditorTests, FocusReferenceConnectorTerminatesOnClosestSourceStyleChipEdge) {
  editor.setText(
      "<linearGradient id=\"paint\"> padding padding padding\n"
      "<rect fill=\"url(#paint)\"/>\n");
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 94,
          .range = SourceByteRange{.start = 0, .end = 27},
          .chipRange = SourceByteRange{.start = 0, .end = 27},
          .showChip = true,
          .chipCount = 1,
          .chipKind = TextEditor::SourceStyleChipKind::ReferenceCount,
          .chipTooltip = "Referenced 1 time",
      },
  }));

  const FocusReferenceLink link{
      .from = SourcePoint{.line = 1, .column = 17},
      .to = SourcePoint{.line = 0, .column = 27},
  };
  const FocusReferenceLink rightLink{
      .from = SourcePoint{.line = 0, .column = 45},
      .to = SourcePoint{.line = 0, .column = 27},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 2}},
      .referenceLinks = {link, rightLink},
  });

  RenderEditorFrame(ImVec2(520.0f, 140.0f));
  ASSERT_EQ(SourceStyleChipHitRectCount(), 1u);

  const auto layout = FocusReferenceLayout(link, 0);
  ASSERT_TRUE(layout.has_value());
  EXPECT_FALSE(layout->hasSourceStyleChip);
  EXPECT_TRUE(layout->hasSourceUnderline);

  const ImVec2 chipMin = SourceStyleChipHitRectMin(0);
  const ImVec2 chipMax = SourceStyleChipHitRectMax(0);
  EXPECT_FLOAT_EQ(layout->tip.x, (chipMin.x + chipMax.x) * 0.5f);
  EXPECT_FLOAT_EQ(layout->tip.y, chipMax.y);
  ExpectFocusReferenceArrowMatchesTangent(link);

  const auto rightLayout = FocusReferenceLayout(rightLink, 1);
  ASSERT_TRUE(rightLayout.has_value());
  EXPECT_FLOAT_EQ(rightLayout->tip.x, chipMax.x);
  EXPECT_FLOAT_EQ(rightLayout->tip.y, (chipMin.y + chipMax.y) * 0.5f);
  ExpectFocusReferenceArrowMatchesTangent(rightLink);
}

TEST_F(TextEditorTests, ReferenceRopeRetainsGeometryWithoutStaleCountInteraction) {
  const std::string source =
      "<!-- lead -->\n<linearGradient id=\"paint\"/>\n<rect fill=\"url(#paint)\"/>\n";
  editor.setText(source);
  const std::size_t headerStart = source.find("<linearGradient");
  const std::size_t headerEnd = source.find("/>", headerStart) + 2;
  const auto from = editor.getCoordinatesAtByteOffset(source.find("#paint") + 1);
  const auto to = editor.getCoordinatesAtByteOffset(headerEnd);
  const FocusReferenceLink link{
      .from = SourcePoint{.line = from.line, .column = from.column},
      .to = SourcePoint{.line = to.line, .column = to.column},
  };
  editor.setSourceStyleDecorations({TextEditor::SourceStyleDecoration{
      .id = 94,
      .range = SourceByteRange{.start = headerStart, .end = headerEnd},
      .chipRange = SourceByteRange{.start = headerStart, .end = headerEnd},
      .showChip = true,
      .chipCount = 2,
      .chipKind = TextEditor::SourceStyleChipKind::ReferenceCount,
      .chipTooltip = "Referenced 2 times",
  }});
  editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 4}},
                                          .referenceLinks = {link}});
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto before = FocusReferenceLayout(link, 0);
  ASSERT_THAT(before, testing::Ne(std::nullopt));
  ASSERT_EQ(SourceStyleChipHitRectCount(), 1u);
  const ImVec2 formerChipCenter = SourceStyleChipHitRectCenter(0);
  RenderEditorFrameWithMouse(formerChipCenter, false, ImVec2(640.0f, 200.0f));
  EXPECT_THAT(GImGui->Windows, testing::Contains(testing::Truly([](const ImGuiWindow* window) {
                return window->Active && (window->Flags & ImGuiWindowFlags_Tooltip);
              })));
  editor.clearSourceStyleDecorations();
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto after = FocusReferenceLayout(link, 0);
  ASSERT_THAT(after, testing::Ne(std::nullopt));
  EXPECT_FLOAT_EQ(after->tip.x, before->tip.x);
  EXPECT_FLOAT_EQ(after->tip.y, before->tip.y);
  EXPECT_EQ(SourceStyleChipHitRectCount(), 0u);
  EXPECT_THAT(editor.takeClickedSourceStyleChipId(), testing::Eq(std::nullopt));
  RenderEditorFrameWithMouse(formerChipCenter, true, ImVec2(640.0f, 200.0f));
  EXPECT_THAT(editor.takeClickedSourceStyleChipId(), testing::Eq(std::nullopt));
  EXPECT_THAT(GImGui->Windows,
              testing::Not(testing::Contains(testing::Truly([](const ImGuiWindow* window) {
                return window->Active && (window->Flags & ImGuiWindowFlags_Tooltip);
              }))));
  RenderEditorFrameWithMouse(formerChipCenter, false, ImVec2(640.0f, 200.0f));
  EXPECT_THAT(editor.takeClickedSourceStyleChipId(), testing::Eq(std::nullopt));
  editor.applyExternalSourceEdit(source.rfind("/>"), 0, " transform=\"translate(2 3)\"");
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto moved = FocusReferenceLayout(link, 0);
  ASSERT_THAT(moved, testing::Ne(std::nullopt));
  EXPECT_FLOAT_EQ(moved->tip.x, before->tip.x);
  EXPECT_FLOAT_EQ(moved->tip.y, before->tip.y);

  editor.applyExternalSourceEdit(0, 0, "\n");
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto remappedLink = FocusReferenceLinks().front();
  const auto remapped = FocusReferenceLayout(remappedLink, 0);
  ASSERT_THAT(remapped, testing::Ne(std::nullopt));
  EXPECT_FLOAT_EQ(remapped->tip.x, before->tip.x);
  EXPECT_GT(remapped->tip.y, before->tip.y);

  // A target-header boundary insertion invalidates the visual descriptor too.
  editor.applyExternalSourceEdit(headerStart + 1, 0, " ");
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto invalidatedLink = FocusReferenceLinks().front();
  const auto invalidated = FocusReferenceLayout(invalidatedLink, 0);
  ASSERT_THAT(invalidated, testing::Ne(std::nullopt));
  const FocusPartition partition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 5}},
      .referenceLinks = FocusReferenceLinks(),
  };
  editor.clearFocusPartition();
  editor.setFocusPartition(partition);
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto uncached = FocusReferenceLayout(invalidatedLink, 0);
  ASSERT_THAT(uncached, testing::Ne(std::nullopt));
  EXPECT_FLOAT_EQ(invalidated->tip.x, uncached->tip.x);
  EXPECT_FLOAT_EQ(invalidated->tip.y, uncached->tip.y);
}

TEST_F(TextEditorTests, ReferenceRopeVisualAnchorInvalidatesSourceIdentityChanges) {
  const std::string source =
      "<!-- lead -->\n<linearGradient id=\"paint\"/>\n<rect fill=\"url(#paint)\"/>\n";
  const std::size_t headerStart = source.find("<linearGradient");
  const std::size_t headerEnd = source.find("/>", headerStart) + 2;
  const std::size_t sourceToken = source.find("url(#paint)");
  const std::array<std::pair<std::size_t, std::size_t>, 8> edits = {{
      {source.find("paint"), 1},
      {sourceToken + 5, 1},
      {sourceToken, 0},
      {sourceToken + 11, 0},
      {headerStart, headerEnd - headerStart},
      {headerEnd, 0},
      {source.size() + 1, 0},
      {source.size() + 2, 0},
  }};
  for (const auto [offset, length] : edits) {
    SCOPED_TRACE(offset);
    editor.setText(source);
    const auto from = editor.getCoordinatesAtByteOffset(source.find("#paint") + 1);
    const auto to = editor.getCoordinatesAtByteOffset(headerEnd);
    const FocusReferenceLink link{
        .from = SourcePoint{.line = from.line, .column = from.column},
        .to = SourcePoint{.line = to.line, .column = to.column},
    };
    editor.setSourceStyleDecorations({TextEditor::SourceStyleDecoration{
        .id = 94,
        .range = SourceByteRange{.start = headerStart, .end = headerEnd},
        .chipRange = SourceByteRange{.start = headerStart, .end = headerEnd},
        .showChip = true,
        .chipCount = 2,
        .chipKind = TextEditor::SourceStyleChipKind::ReferenceCount,
    }});
    editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 4}},
                                            .referenceLinks = {link}});
    RenderEditorFrame(ImVec2(640.0f, 200.0f));
    editor.clearSourceStyleDecorations();
    if (offset == source.size() + 1) {
      editor.setText(source);
    } else if (offset == source.size() + 2) {
      editor.clearFocusPartition();
      editor.setFocusPartition(FocusPartition{
          .fullColor = {LineRange{.startLine = 0, .endLine = 4}}, .referenceLinks = {link}});
    } else {
      editor.applyExternalSourceEdit(offset, length, "x");
    }
    RenderEditorFrame(ImVec2(640.0f, 200.0f));
    const auto remapped = FocusReferenceLinks().front();
    const auto invalidated = FocusReferenceLayout(remapped, 0);
    ASSERT_THAT(invalidated, testing::Ne(std::nullopt));
    editor.clearFocusPartition();
    editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 4}},
                                            .referenceLinks = {remapped}});
    RenderEditorFrame(ImVec2(640.0f, 200.0f));
    const auto uncached = FocusReferenceLayout(remapped, 0);
    ASSERT_THAT(uncached, testing::Ne(std::nullopt));
    EXPECT_FLOAT_EQ(invalidated->tip.x, uncached->tip.x);
    EXPECT_FLOAT_EQ(invalidated->tip.y, uncached->tip.y);
    EXPECT_EQ(SourceStyleChipHitRectCount(), 0u);
    EXPECT_THAT(editor.takeClickedSourceStyleChipId(), testing::Eq(std::nullopt));
  }
}

TEST_F(TextEditorTests, ReferenceRopeAttributeScanSharesBoundedWorkBudget) {
  struct ScanCase {
    std::size_t before;
    std::size_t after;
    std::size_t assignmentWhitespace;
    bool retained;
  };
  const std::size_t limit = ReferenceAttributeScanLimit();
  const std::array<ScanCase, 5> cases = {{
      {100, 100, 0, true},
      {limit + 32, 0, 0, false},
      {0, limit + 32, 0, false},
      {0, 0, limit + 32, false},
      {160, 160, 0, false},
  }};
  for (const auto& item : cases) {
    SCOPED_TRACE(item.before);
    SCOPED_TRACE(item.after);
    SCOPED_TRACE(item.assignmentWhitespace);
    const std::string header = "<linearGradient id=\"paint\"/>";
    const std::string attribute = "<rect fill=" + std::string(item.assignmentWhitespace, ' ') +
                                  "\"" + std::string(item.before, ' ') + "url(#paint)" +
                                  std::string(item.after, ' ') + "\"/>";
    editor.setText(header + "\n" + attribute + "\n");
    const int tokenStart = static_cast<int>(attribute.find("#paint"));
    const auto scan = ReferenceAttributeScan(1, tokenStart, tokenStart + 6);
    EXPECT_THAT(scan.examined, testing::Le(limit));
    EXPECT_THAT(scan.range.end > scan.range.start, testing::Eq(item.retained));
    if (!item.retained) {
      EXPECT_THAT(scan.examined, testing::Eq(limit));
    }
    const FocusReferenceLink link{
        .from = SourcePoint{.line = 1, .column = tokenStart + 1},
        .to = SourcePoint{.line = 0, .column = static_cast<int>(header.size())},
    };
    editor.setSourceStyleDecorations({TextEditor::SourceStyleDecoration{
        .id = 94,
        .range = SourceByteRange{.start = 0, .end = header.size()},
        .chipRange = SourceByteRange{.start = 0, .end = header.size()},
        .showChip = true,
        .chipCount = 2,
        .chipKind = TextEditor::SourceStyleChipKind::ReferenceCount,
    }});
    editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 3}},
                                            .referenceLinks = {link}});
    RenderEditorFrame(ImVec2(640.0f, 200.0f));
    const auto before = FocusReferenceLayout(link, 0);
    ASSERT_THAT(before, testing::Optional(testing::_));
    editor.clearSourceStyleDecorations();
    RenderEditorFrame(ImVec2(640.0f, 200.0f));
    const auto after = FocusReferenceLayout(link, 0);
    ASSERT_THAT(after, testing::Optional(testing::_));
    if (item.retained) {
      EXPECT_THAT(after->tip.x, testing::FloatEq(before->tip.x));
      EXPECT_THAT(after->tip.y, testing::FloatEq(before->tip.y));
    } else {
      EXPECT_THAT(after->tip.x, testing::Not(testing::FloatEq(before->tip.x)));
    }
  }
}

TEST_F(TextEditorTests, ReferenceRopeAttributeRangesAvoidLongVisualColumnPrefixes) {
  const std::string leadingLine = "<!-- heading -->\n";
  std::string line = "<rect data-padding=\"" + std::string(64 * 1024, ' ') + "\t\xc3\xa9\"";
  std::vector<std::pair<std::size_t, std::size_t>> values;
  for (int index = 0; index < 256; ++index) {
    line += " data-ref-" + std::to_string(index) + "=\"";
    const std::size_t start = line.size();
    line += "url(#paint)";
    values.emplace_back(start, line.size());
    line += '"';
  }
  line += "/>";
  editor.setText(leadingLine + line + "\n");
  std::size_t totalExamined = 0;
  for (const auto [start, end] : values) {
    SCOPED_TRACE(start);
    const auto scan =
        ReferenceAttributeScan(1, static_cast<int>(start + 4), static_cast<int>(end - 1));
    EXPECT_THAT(scan.range.start, testing::Eq(leadingLine.size() + start));
    EXPECT_THAT(scan.range.end, testing::Eq(leadingLine.size() + end));
    EXPECT_THAT(scan.examined, testing::Le(ReferenceAttributeScanLimit()));
    totalExamined += scan.examined;
  }
  EXPECT_THAT(totalExamined, testing::Le(values.size() * ReferenceAttributeScanLimit()));
}

TEST_F(TextEditorTests, ReferenceRopeAttributeRangesWorkBeyondLine4096) {
  const std::string line = "<rect fill=\"url(#paint)\"/>";
  const int tokenStart = static_cast<int>(line.find("#paint"));
  for (const std::size_t precedingLines : {std::size_t{4096}, std::size_t{5000}}) {
    SCOPED_TRACE(precedingLines);
    editor.setText(std::string(precedingLines, '\n') + line);
    const auto scan =
        ReferenceAttributeScan(static_cast<int>(precedingLines), tokenStart, tokenStart + 6);
    EXPECT_THAT(scan.range.start, testing::Eq(precedingLines + line.find("url(#paint)")));
    EXPECT_THAT(scan.range.end,
                testing::Eq(precedingLines + line.find('"', line.find("url(#paint)"))));
    EXPECT_THAT(scan.examined, testing::Gt(0u));
  }
}

TEST_F(TextEditorTests, ReferenceRopeRetainsVisualAnchorAcrossRangeOnlyFocusRefresh) {
  const std::string header = "<linearGradient id=\"paint\"/>";
  const std::string reference = "<rect fill=\"url(#paint)\"/>";
  editor.setText(header + "\n" + reference + "\n");
  const FocusReferenceLink link{
      .from = SourcePoint{.line = 1, .column = static_cast<int>(reference.find("#paint") + 1)},
      .to = SourcePoint{.line = 0, .column = static_cast<int>(header.size())},
  };
  ASSERT_THAT(editor.setSourceStyleDecorations({TextEditor::SourceStyleDecoration{
                  .id = 94,
                  .range = SourceByteRange{.start = 0, .end = header.size()},
                  .chipRange = SourceByteRange{.start = 0, .end = header.size()},
                  .showChip = true,
                  .chipCount = 2,
                  .chipKind = TextEditor::SourceStyleChipKind::ReferenceCount,
              }}),
              testing::IsTrue());
  editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 3}},
                                          .referenceLinks = {link}});
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto before = FocusReferenceLayout(link, 0);
  ASSERT_THAT(before, testing::Optional(testing::_));
  editor.clearSourceStyleDecorations();
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 2}},
      .referenceColor = {LineRange{.startLine = 0, .endLine = 1}},
      .dimmed = {LineRange{.startLine = 2, .endLine = 3}},
      .referenceLinks = {link},
  });
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto after = FocusReferenceLayout(link, 0);
  ASSERT_THAT(after, testing::Optional(testing::_));
  EXPECT_THAT(after->tip.x, testing::FloatEq(before->tip.x));
  EXPECT_THAT(after->tip.y, testing::FloatEq(before->tip.y));
  EXPECT_THAT(SourceStyleChipHitRectCount(), testing::Eq(0u));
  EXPECT_THAT(editor.takeClickedSourceStyleChipId(), testing::Eq(std::nullopt));

  FocusReferenceLink changed = link;
  ++changed.from.column;
  editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 3}},
                                          .referenceLinks = {changed}});
  editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 3}},
                                          .referenceLinks = {link}});
  RenderEditorFrame(ImVec2(640.0f, 200.0f));
  const auto changedIdentity = FocusReferenceLayout(link, 0);
  ASSERT_THAT(changedIdentity, testing::Optional(testing::_));
  EXPECT_THAT(changedIdentity->tip.x, testing::Not(testing::FloatEq(before->tip.x)));
}

TEST_F(TextEditorTests, PendingReferenceChipRetainsPaintWithoutRetainingInteractions) {
  const std::string header = "<linearGradient id=\"paint\"/>";
  const std::string reference = "<rect fill=\"url(#paint)\" stroke=\"url(#paint)\"/>";
  editor.setText(header + "\n" + reference + "\n");
  const FocusReferenceLink first{
      .from = SourcePoint{.line = 1, .column = static_cast<int>(reference.find("#paint") + 1)},
      .to = SourcePoint{.line = 0, .column = static_cast<int>(header.size())},
  };
  FocusReferenceLink second = first;
  second.from.column = static_cast<int>(reference.rfind("#paint") + 1);
  const TextEditor::SourceStyleDecoration decoration{
      .id = 94,
      .range = SourceByteRange{.start = 0, .end = header.size()},
      .chipRange = SourceByteRange{.start = 0, .end = header.size()},
      .showChip = true,
      .chipCount = 2,
      .chipKind = TextEditor::SourceStyleChipKind::ReferenceCount,
      .chipTooltip = "Referenced 2 times",
  };
  editor.beginSourceStyleDecorationRefresh(1, 0);
  editor.setSourceStyleDecorations({decoration});
  editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 3}},
                                          .referenceLinks = {first, second}});
  RenderEditorFrame(ImVec2(640, 200));
  ASSERT_THAT(SourceStyleChipHitRectCount(), testing::Eq(1u));
  const ImVec2 min = SourceStyleChipHitRectMin(0);
  const ImVec2 max = SourceStyleChipHitRectMax(0);
  ASSERT_THAT(ChipGlyphCount(min, max, '2'), testing::Eq(1));

  editor.beginSourceStyleDecorationRefresh(1, 0);
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '2'), testing::Eq(1));
  EXPECT_THAT(SourceStyleChipHitRectCount(), testing::Eq(0u));
  const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
  RenderEditorFrameWithMouse(center, true, ImVec2(640, 200));
  EXPECT_THAT(editor.takeClickedSourceStyleChipId(), testing::Eq(std::nullopt));
  RenderEditorFrameWithMouse(center, false, ImVec2(640, 200));
  editor.setSourceStyleDecorations({});
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '2'), testing::Eq(0));
  editor.beginSourceStyleDecorationRefresh(1, 0);
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '2'), testing::Eq(0));

  editor.setSourceStyleDecorations({decoration});
  RenderEditorFrame(ImVec2(640, 200));
  editor.beginSourceStyleDecorationRefresh(1, 1);
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '2'), testing::Eq(0));
  editor.setSourceStyleDecorations({decoration});
  RenderEditorFrame(ImVec2(640, 200));
  editor.beginSourceStyleDecorationRefresh(2, 1);
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '2'), testing::Eq(0));
  TextEditor::SourceStyleDecoration zero = decoration;
  zero.chipCount = 0;
  editor.setSourceStyleDecorations({zero});
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '0'), testing::Eq(1));
  editor.beginSourceStyleDecorationRefresh(2, 1);
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '0'), testing::Eq(1));
  editor.clearSourceStyleDecorations();
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '0'), testing::Eq(0));

  editor.setSourceStyleDecorations({decoration});
  RenderEditorFrame(ImVec2(640, 200));
  editor.beginSourceStyleDecorationRefresh(2, 1);
  editor.applyExternalSourceEdit(header.find("paint"), 5, "other");
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '2'), testing::Eq(0));

  editor.setText(header + "\n" + reference + "\n");
  editor.setSourceStyleDecorations({decoration});
  editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 3}},
                                          .referenceLinks = {first, second}});
  RenderEditorFrame(ImVec2(640, 200));
  editor.beginSourceStyleDecorationRefresh(2, 1);
  editor.applyExternalSourceEdit(header.size() + 1 + reference.find("#paint"), 6, "#other");
  RenderEditorFrame(ImVec2(640, 200));
  EXPECT_THAT(ChipGlyphCount(min, max, '2'), testing::Eq(0));
}

TEST_F(TextEditorTests, FocusReferenceConnectorTargetsSelectorChipByRangeStart) {
  editor.setText(
      ".hit { fill: red; }\n"
      "\n"
      "\n"
      "<rect class=\"hit\"/>\n");
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 95,
          .range = SourceByteRange{.start = 7, .end = 16},
          .chipRange = SourceByteRange{.start = 0, .end = 4},
          .showChip = true,
          .chipCount = 1,
          .chipTooltip = "Selector matches 1 element",
      },
  }));

  const FocusReferenceLink link{
      .from = SourcePoint{.line = 3, .column = 13},
      .to = SourcePoint{.line = 0, .column = 0},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 4}},
      .referenceLinks = {link},
  });

  RenderEditorFrame(ImVec2(360.0f, 120.0f));
  ASSERT_EQ(SourceStyleChipHitRectCount(), 1u);

  const auto layout = FocusReferenceLayout(link, 0);
  ASSERT_TRUE(layout.has_value());

  const ImVec2 chipMin = SourceStyleChipHitRectMin(0);
  const ImVec2 chipMax = SourceStyleChipHitRectMax(0);
  EXPECT_FLOAT_EQ(layout->tip.x, (chipMin.x + chipMax.x) * 0.5f);
  EXPECT_FLOAT_EQ(layout->tip.y, chipMax.y);
  EXPECT_TRUE(layout->hasSourceStyleChip);
  EXPECT_FALSE(layout->hasSourceUnderline);
  EXPECT_GT(layout->sourceStyleChip.min.x,
            ScreenPointAtCoordinates(Coordinates(3, LineMaxColumn(3))).x);
  EXPECT_GT(layout->sourceStyleChip.min.y, layout->tip.y);
  EXPECT_FLOAT_EQ(layout->start.x, layout->sourceStyleChip.min.x);
  EXPECT_FLOAT_EQ(layout->start.y,
                  (layout->sourceStyleChip.min.y + layout->sourceStyleChip.max.y) * 0.5f);
  ExpectFocusReferenceArrowMatchesTangent(link);
}

TEST_F(TextEditorTests, SelectorRopeEndpointsStayAtChipsDuringAnnotationRefresh) {
  editor.setText(".hit { fill: red; }\n\n\n<rect class=\"hit\"/>\n");
  editor.beginSourceStyleDecorationRefresh(1, 0);
  editor.setSourceStyleDecorations({TextEditor::SourceStyleDecoration{
      .id = 95,
      .range = SourceByteRange{.start = 7, .end = 16},
      .chipRange = SourceByteRange{.start = 0, .end = 4},
      .showChip = true,
      .chipCount = 1,
  }});
  const FocusReferenceLink link{.from = SourcePoint{.line = 3, .column = 13},
                                .to = SourcePoint{.line = 0, .column = 0}};
  editor.setFocusPartition(FocusPartition{.fullColor = {LineRange{.startLine = 0, .endLine = 4}},
                                          .referenceLinks = {link}});
  RenderEditorFrame(ImVec2(360, 120));
  const auto before = FocusReferenceLayout(link, 0);
  ASSERT_THAT(before, testing::Optional(testing::_));
  ASSERT_TRUE(before->hasSourceStyleChip);
  editor.beginSourceStyleDecorationRefresh(1, 0);
  RenderEditorFrame(ImVec2(360, 120));
  const auto pending = FocusReferenceLayout(link, 0);
  ASSERT_THAT(pending, testing::Optional(testing::_));
  EXPECT_FLOAT_EQ(pending->start.x, before->start.x);
  EXPECT_FLOAT_EQ(pending->start.y, before->start.y);
  EXPECT_FLOAT_EQ(pending->tip.x, before->tip.x);
  EXPECT_FLOAT_EQ(pending->tip.y, before->tip.y);
  EXPECT_EQ(SourceStyleChipHitRectCount(), 0u);
}

TEST_F(TextEditorTests, FocusReferenceSourceUnderlineHandlesDelimitersAndInvalidPositions) {
  editor.setText("fill=\"url(#grad)\";\n\n");
  RenderEditorFrame(ImVec2(420.0f, 120.0f));

  EXPECT_EQ(FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 9, .column = 0}), std::nullopt);
  EXPECT_EQ(FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 1, .column = 0}), std::nullopt);

  const auto underline = FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 0, .column = 15});

  ASSERT_TRUE(underline.has_value());
  EXPECT_FLOAT_EQ(underline->start.x, ScreenPointAtCoordinates(Coordinates(0, 10)).x);
  EXPECT_FLOAT_EQ(underline->end.x, ScreenPointAtCoordinates(Coordinates(0, 15)).x);
  EXPECT_GT(underline->end.x, underline->start.x);
}

TEST_F(TextEditorTests, FocusReferenceSourceUnderlineCoversNonAsciiIds) {
  // "caf\303\251" is "cafe" with an acute accent: one column per character, two bytes for the
  // accented one.
  editor.setText("fill=\"url(#caf\303\251)\";\n");
  RenderEditorFrame(ImVec2(420.0f, 120.0f));

  const auto underline = FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 0, .column = 10});

  using Underline = decltype(underline)::value_type;
  EXPECT_THAT(underline,
              testing::Optional(AllOf(
                  Field("start", &Underline::start,
                        Field("x", &ImVec2::x,
                              testing::FloatEq(ScreenPointAtCoordinates(Coordinates(0, 10)).x))),
                  Field("end", &Underline::end,
                        Field("x", &ImVec2::x,
                              testing::FloatEq(ScreenPointAtCoordinates(Coordinates(0, 15)).x))))));
}

TEST_F(TextEditorTests, FocusReferenceSourceUnderlineSanitizesExtremeColumns) {
  editor.setText("fill=\"url(#grad)\";\n");
  RenderEditorFrame(ImVec2(420.0f, 120.0f));

  const auto negativeUnderline =
      FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 0, .column = -3});
  ASSERT_TRUE(negativeUnderline.has_value());
  EXPECT_FLOAT_EQ(negativeUnderline->start.x, ScreenPointAtCoordinates(Coordinates(0, 0)).x);
  EXPECT_FLOAT_EQ(negativeUnderline->end.x, ScreenPointAtCoordinates(Coordinates(0, 4)).x);

  const auto underline = FocusReferenceSourceUnderlineDirect(SourcePoint{.line = 0, .column = 999});
  ASSERT_TRUE(underline.has_value());
  EXPECT_LT(underline->start.x, underline->end.x);
  EXPECT_LE(underline->end.x, ScreenPointAtCoordinates(Coordinates(0, LineMaxColumn(0))).x);
}

TEST_F(TextEditorTests, FocusReferenceConnectorLayoutFallsBackToRawCoordinateEndpoints) {
  editor.setText("\n\n");
  const FocusReferenceLink link{
      .from = SourcePoint{.line = 0, .column = 0},
      .to = SourcePoint{.line = 1, .column = 0},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 2}},
      .referenceLinks = {link},
  });

  RenderEditorFrame(ImVec2(300.0f, 120.0f));

  const auto layout = FocusReferenceLayout(link, 0);
  ASSERT_TRUE(layout.has_value());
  EXPECT_FALSE(layout->hasSourceUnderline);
  EXPECT_FALSE(layout->hasSourceStyleChip);
  EXPECT_FLOAT_EQ(layout->start.x,
                  ScreenPointAtCoordinates(Coordinates(0, 0)).x + CharacterAdvanceX() * 0.5f);
  EXPECT_FLOAT_EQ(layout->tip.x, ScreenPointAtCoordinates(Coordinates(1, 0)).x - 2.0f);
  EXPECT_GT(layout->start.y, ScreenPointAtCoordinates(Coordinates(0, 0)).y);
  EXPECT_GT(layout->tip.y, ScreenPointAtCoordinates(Coordinates(1, 0)).y);
}

TEST_F(TextEditorTests, TypingRemapsFocusReferenceRopeEndpointsImmediately) {
  const std::string source =
      "<linearGradient id=\"grad\"/>\n"
      "<rect fill=\"url(#grad)\"/>\n";
  editor.setText(source);
  ASSERT_TRUE(editor.setSourceStyleDecorations({
      TextEditor::SourceStyleDecoration{
          .id = 96,
          .range = SourceByteRange{.start = 0, .end = 27},
          .chipRange = SourceByteRange{.start = 0, .end = 27},
          .showChip = true,
          .chipCount = 1,
          .chipTooltip = "Referenced 1 time",
      },
  }));

  const FocusReferenceLink link{
      .from = SourcePoint{.line = 1, .column = 17},
      .to = SourcePoint{.line = 0, .column = 27},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 2}},
      .referenceLinks = {link},
  });

  RenderEditorFrame(ImVec2(420.0f, 140.0f));
  const auto beforeLayout = FocusReferenceLayout(link, 0);
  ASSERT_TRUE(beforeLayout.has_value());
  const std::vector<Vector2d> beforePoints = FocusReferenceRopePoints(link);
  ASSERT_FALSE(beforePoints.empty());

  constexpr std::string_view kInsertedLine = "<!-- live -->\n";
  editor.setCursorPosition(Coordinates(0, 0));
  editor.insertText(kInsertedLine);

  const FocusReferenceLink remappedLink{
      .from = SourcePoint{.line = 2, .column = 17},
      .to = SourcePoint{.line = 1, .column = 27},
  };
  EXPECT_THAT(FocusReferenceLinks(), ElementsAre(remappedLink));
  EXPECT_THAT(
      editor.sourceStyleDecorations(),
      ElementsAre(SourceStyleDecorationIs(
          96, SourceByteRange{.start = kInsertedLine.size(), .end = kInsertedLine.size() + 27u},
          /*ineffective=*/false, /*showChip=*/true, /*chipCount=*/1, "",
          SourceByteRange{.start = kInsertedLine.size(), .end = kInsertedLine.size() + 27u})));
  EXPECT_EQ(FocusReferenceRope(link), nullptr);
  EXPECT_NE(FocusReferenceRope(remappedLink), nullptr);

  RenderEditorFrame(ImVec2(420.0f, 160.0f));
  const auto afterLayout = FocusReferenceLayout(remappedLink, 0);
  ASSERT_TRUE(afterLayout.has_value());
  EXPECT_GT(afterLayout->start.y, beforeLayout->start.y);
  EXPECT_GT(afterLayout->tip.y, beforeLayout->tip.y);

  const std::vector<Vector2d> afterPoints = FocusReferenceRopePoints(remappedLink);
  ASSERT_EQ(afterPoints.size(), beforePoints.size());
  EXPECT_GT(afterPoints[afterPoints.size() / 2u].y, beforePoints[beforePoints.size() / 2u].y);
}

TEST_F(TextEditorTests, ReferenceOnlyFocusPartitionLeavesAllLinesVisible) {
  editor.setText(
      "  <defs>\n"
      "    <linearGradient id=\"grad\"/>\n"
      "  </defs>\n"
      "  <rect fill=\"url(#grad)\"/>\n");
  const FocusReferenceLink link{
      .from = SourcePoint{.line = 3, .column = 19},
      .to = SourcePoint{.line = 1, .column = 4},
  };
  editor.setFocusPartition(FocusPartition{
      .referenceLinks = {link},
  });

  RenderEditorFrame(ImVec2(520.0f, 180.0f));

  EXPECT_THAT(VisualLineLogicalLines(), ElementsAre(0, 1, 2, 3));
  EXPECT_TRUE(FocusReferenceLayout(link, 0).has_value());
}

TEST_F(TextEditorTests, FocusReferenceRopeHitTestDetectsMouseNearConnector) {
  editor.setText(
      "  <defs>\n"
      "    <linearGradient id=\"grad\"/>\n"
      "  </defs>\n"
      "  <rect fill=\"url(#grad)\"/>\n");
  const FocusReferenceLink link{
      .from = SourcePoint{.line = 3, .column = 19},
      .to = SourcePoint{.line = 1, .column = 4},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 4}},
      .referenceLinks = {link},
  });

  RenderEditorFrame(ImVec2(520.0f, 180.0f));

  const std::optional<ImVec2> midpoint = FocusReferenceRopeMidpoint(link);
  ASSERT_TRUE(midpoint.has_value());
  EXPECT_TRUE(FocusReferenceRopeHit(link, *midpoint));
}

TEST_F(TextEditorTests, CanvasScrollFrameDoesNotApplyFocusReferenceRopeScrollImpulse) {
  editor.setText(
      "  <defs>\n"
      "    <linearGradient id=\"grad\"/>\n"
      "  </defs>\n"
      "  <rect fill=\"url(#grad)\"/>\n");
  const FocusReferenceLink link{
      .from = SourcePoint{.line = 3, .column = 19},
      .to = SourcePoint{.line = 1, .column = 4},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 4}},
      .referenceLinks = {link},
  });

  RenderEditorFrame(ImVec2(520.0f, 180.0f));
  ResetFocusReferenceRopeToSettledCatenary(link, 0, /*previousScrollY=*/-40.0f);
  const std::vector<Vector2d> before = FocusReferenceRopePoints(link);

  RenderEditorFrameWithMouse(ImVec2(760.0f, 560.0f), /*mouseDown=*/false, ImVec2(520.0f, 180.0f));

  EXPECT_EQ(FocusReferenceRopePoints(link), before);
}

TEST_F(TextEditorTests, HoveredFocusReferenceRopeGetsInteractiveStateAndFreezes) {
  editor.setText(
      "  <defs>\n"
      "    <linearGradient id=\"grad\"/>\n"
      "  </defs>\n"
      "  <rect fill=\"url(#grad)\"/>\n");
  const FocusReferenceLink link{
      .from = SourcePoint{.line = 3, .column = 19},
      .to = SourcePoint{.line = 1, .column = 4},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 4}},
      .referenceLinks = {link},
  });

  RenderEditorFrame(ImVec2(520.0f, 180.0f));
  const std::optional<ImVec2> midpoint = FocusReferenceRopeMidpoint(link);
  ASSERT_TRUE(midpoint.has_value());
  const std::vector<Vector2d> beforeHover = FocusReferenceRopePoints(link);

  RenderEditorFrameWithMouse(*midpoint, /*mouseDown=*/false, ImVec2(520.0f, 180.0f));

  EXPECT_TRUE(FocusReferenceRopeHovered(link));
  EXPECT_EQ(FocusReferenceRopePoints(link), beforeHover);
  EXPECT_FALSE(editor.nextRopeAnimationWakeSeconds().has_value());
}

TEST_F(TextEditorTests, ClickingFocusReferenceRopeMovesCursorToDefinition) {
  editor.setText(
      "  <defs>\n"
      "    <linearGradient id=\"grad\"/>\n"
      "  </defs>\n"
      "  <rect fill=\"url(#grad)\"/>\n");
  const FocusReferenceLink link{
      .from = SourcePoint{.line = 3, .column = 19},
      .to = SourcePoint{.line = 1, .column = 4},
  };
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 1, .endLine = 4}},
      .referenceLinks = {link},
  });
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame(ImVec2(520.0f, 180.0f));
  const std::optional<ImVec2> midpoint = FocusReferenceRopeMidpoint(link);
  ASSERT_TRUE(midpoint.has_value());

  RenderEditorFrameWithMouse(*midpoint, /*mouseDown=*/false, ImVec2(520.0f, 180.0f));
  RenderEditorFrameWithMouse(*midpoint, /*mouseDown=*/true, ImVec2(520.0f, 180.0f));

  EXPECT_EQ(editor.getCursorPosition(), Coordinates(link.to.line, link.to.column));
  EXPECT_FALSE(editor.hasSelection());
  EXPECT_TRUE(editor.isCursorPositionChanged());
  EXPECT_TRUE(editor.didMouseChangeCursorPosition());
}

TEST_F(TextEditorTests, SelectAndFocusScrollsToWrappedVisualCursorLine) {
  editor.setText(
      "  <rect id=\"target\" x=\"10\" y=\"20\" width=\"30\" height=\"40\" "
      "fill=\"red\" stroke=\"blue\" opacity=\"0.5\" transform=\"translate(1 2)\"/>\n");

  RenderEditorFrame(ImVec2(240.0f, 80.0f));

  const Coordinates targetStart(0, 96);
  const int targetVisualLine = VisualLineIndexForCoordinates(targetStart);
  ASSERT_GT(targetVisualLine, 0);

  editor.selectAndFocus(targetStart, Coordinates(0, 108));
  RenderEditorFrame(ImVec2(240.0f, 80.0f));
  RenderEditorFrame(ImVec2(240.0f, 80.0f));

  EXPECT_GT(LastScrollY(), 0.0f);
}

TEST_F(TextEditorTests, SelectAndFocusScrollsEntireSelectionIntoView) {
  std::ostringstream source;
  for (int i = 0; i < 80; ++i) {
    source << "line" << i << "\n";
  }
  editor.setText(source.str());

  constexpr ImVec2 kEditorSize(240.0f, 180.0f);
  RenderEditorFrame(kEditorSize);

  editor.selectAndFocus(Coordinates(40, 0), Coordinates(45, 6));
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);

  const int firstVisible = static_cast<int>(std::floor(LastScrollY() / CharacterAdvanceY()));
  const int lastVisible =
      firstVisible +
      std::max(1, static_cast<int>(std::floor(LastScrollViewportHeight() / CharacterAdvanceY()))) -
      1;
  EXPECT_LE(firstVisible, 40) << "scrollY=" << LastScrollY() << " charY=" << CharacterAdvanceY()
                              << " viewportY=" << LastScrollViewportHeight();
  EXPECT_GE(lastVisible, 45) << "firstVisible=" << firstVisible << " scrollY=" << LastScrollY()
                             << " charY=" << CharacterAdvanceY()
                             << " viewportY=" << LastScrollViewportHeight();
}

TEST_F(TextEditorTests, HandleScrollingDirectScrollsWrappedSelectionRange) {
  editor.setText(
      "  <rect id=\"target\" x=\"10\" y=\"20\" width=\"30\" height=\"40\" "
      "fill=\"red\" stroke=\"blue\" opacity=\"0.5\" transform=\"translate(1 2)\"/>\n");
  RenderEditorFrame(ImVec2(220.0f, 80.0f));

  editor.selectAndFocus(Coordinates(0, 88), Coordinates(0, 116));

  const float scrollTargetY = HandleScrollingDirect(/*initialScrollY=*/0.0f);

  EXPECT_GT(scrollTargetY, 0.0f);
  EXPECT_FALSE(ScrollToCursorRequested());
  EXPECT_FALSE(ScrollSelectionIntoViewRequested());
}

TEST_F(TextEditorTests, HandleScrollingDirectScrollsWrappedCursorAboveAndBelowViewport) {
  editor.setText(
      "  <rect id=\"target\" x=\"10\" y=\"20\" width=\"30\" height=\"40\" "
      "fill=\"red\" stroke=\"blue\" opacity=\"0.5\" transform=\"translate(1 2)\"/>\n");
  RenderEditorFrame(ImVec2(220.0f, 80.0f));

  const Coordinates wrappedTail(0, 112);
  ASSERT_GT(VisualLineIndexForCoordinates(wrappedTail), 0);
  editor.setCursorPosition(wrappedTail);
  RequestCursorScroll();
  const float scrollTargetBelow = HandleScrollingDirect(/*initialScrollY=*/0.0f);

  EXPECT_GT(scrollTargetBelow, 0.0f);
  EXPECT_FALSE(ScrollToCursorRequested());

  editor.setCursorPosition(Coordinates(0, 0));
  RequestCursorScroll();
  const float scrolledDownY = 3.0f * CharacterAdvanceY();
  const float scrollTargetAbove = HandleScrollingDirect(scrolledDownY);

  EXPECT_LT(scrollTargetAbove, scrolledDownY);
  EXPECT_FALSE(ScrollToCursorRequested());
}

TEST_F(TextEditorTests, HandleScrollingDirectScrollsUnwrappedCursorAboveAndBelowViewport) {
  editor.setWordWrapEnabled(false);
  std::ostringstream source;
  for (int i = 0; i < 80; ++i) {
    source << "line" << i << "\n";
  }
  editor.setText(source.str());
  RenderEditorFrame(ImVec2(240.0f, 80.0f));

  editor.setCursorPosition(Coordinates(40, 0));
  RequestCursorScroll();
  const float scrollTargetBelow = HandleScrollingDirect(/*initialScrollY=*/0.0f);

  EXPECT_GT(scrollTargetBelow, 0.0f);
  EXPECT_FALSE(ScrollToCursorRequested());

  const float scrolledDownY = 30.0f * CharacterAdvanceY();
  editor.setCursorPosition(Coordinates(2, 0));
  RequestCursorScroll();
  const float scrollTargetAbove = HandleScrollingDirect(scrolledDownY);

  EXPECT_LT(scrollTargetAbove, scrolledDownY);
  EXPECT_FALSE(ScrollToCursorRequested());
}

TEST_F(TextEditorTests, ScrollRangeIntoViewHandlesDirectWrappedAndUnwrappedBranches) {
  std::ostringstream source;
  for (int i = 0; i < 80; ++i) {
    source << "line" << i << "\n";
  }
  editor.setText(source.str());
  RenderEditorFrame(ImVec2(240.0f, 80.0f));

  const float hugeSelectionTarget = ScrollRangeIntoViewDirectInChild(
      Coordinates(10, 0), Coordinates(40, 0), /*initialScrollY=*/0.0f);
  EXPECT_GT(hugeSelectionTarget, 0.0f);

  const float scrolledDownY = 30.0f * CharacterAdvanceY();
  const float aboveViewportTarget =
      ScrollRangeIntoViewDirectInChild(Coordinates(2, 0), Coordinates(3, 0), scrolledDownY);
  EXPECT_LT(aboveViewportTarget, scrolledDownY);

  const float belowViewportTarget = ScrollRangeIntoViewDirectInChild(
      Coordinates(35, 0), Coordinates(35, 4), /*initialScrollY=*/0.0f);
  EXPECT_GT(belowViewportTarget, 0.0f);

  editor.setText(
      "  <rect id=\"target\" x=\"10\" y=\"20\" width=\"30\" height=\"40\" "
      "fill=\"red\" stroke=\"blue\" opacity=\"0.5\" transform=\"translate(1 2)\"/>\n");
  RenderEditorFrame(ImVec2(220.0f, 80.0f));
  const Coordinates wrappedTail(0, 112);
  ASSERT_GT(VisualLineIndexForCoordinates(wrappedTail), 0);

  const float wrappedTarget = ScrollRangeIntoViewDirectInChild(
      Coordinates(0, 0), wrappedTail, /*initialScrollY=*/0.0f, ImVec2(220.0f, 80.0f));
  EXPECT_GE(wrappedTarget, 0.0f);
}

TEST_F(TextEditorTests, VisualCoordinatesClampWrappedRowsAtHorizontalAndVerticalExtremes) {
  editor.setText(
      "  <rect id=\"target\" x=\"10\" y=\"20\" width=\"30\" height=\"40\" "
      "fill=\"red\" stroke=\"blue\" opacity=\"0.5\" transform=\"translate(1 2)\"/>\n"
      "tail");
  RenderEditorFrame(ImVec2(220.0f, 80.0f));

  const int continuationIndex = FirstContinuationVisualLineForLine(0);
  ASSERT_NE(continuationIndex, -1);
  const ImVec2 farRight = ScreenPointAtVisualTextOffset(continuationIndex, 400);
  EXPECT_EQ(VisualScreenPosToCoordinatesDirect(farRight),
            Coordinates(0, VisualLineEndColumn(continuationIndex)));

  ImVec2 farAbove = farRight;
  farAbove.y -= 500.0f;
  EXPECT_EQ(VisualScreenPosToCoordinatesDirect(farAbove).line, 0);

  ImVec2 farBelow = farRight;
  farBelow.y += 500.0f;
  EXPECT_EQ(VisualScreenPosToCoordinatesDirect(farBelow).line, 1);
}

TEST_F(TextEditorTests, RenderSelectionBranchesCoverUnwrappedAndWrappedLineRanges) {
  editor.setWordWrapEnabled(false);
  editor.setText("alpha\nbeta\ngamma");
  editor.setSelection(Coordinates(0, 2), Coordinates(2, 3));
  RenderEditorFrame(ImVec2(320.0f, 120.0f));
  EXPECT_EQ(editor.getSelectedText(), "pha\nbeta\ngam");

  editor.setWordWrapEnabled(true);
  editor.setText(
      "  <rect id=\"target\" x=\"10\" y=\"20\" width=\"30\" height=\"40\" "
      "fill=\"red\" stroke=\"blue\" opacity=\"0.5\" transform=\"translate(1 2)\"/>\n"
      "after");
  RenderEditorFrame(ImVec2(220.0f, 80.0f));
  const int continuationIndex = FirstContinuationVisualLineForLine(0);
  ASSERT_NE(continuationIndex, -1);
  editor.setSelection(Coordinates(0, 4), Coordinates(1, 3));
  RenderEditorFrame(ImVec2(220.0f, 80.0f));
  EXPECT_TRUE(editor.hasSelection());
}

TEST_F(TextEditorTests, TypingOnTopVisibleLineDoesNotNudgeScrollUp) {
  std::ostringstream source;
  for (int i = 0; i < 80; ++i) {
    source << "line" << i << "\n";
  }
  editor.setText(source.str());

  constexpr ImVec2 kEditorSize(240.0f, 80.0f);
  RenderEditorFrame(kEditorSize);
  editor.selectAndFocus(Coordinates(40, 0), Coordinates(40, 0));
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);

  const int topVisibleLine = static_cast<int>(std::floor(LastScrollY() / CharacterAdvanceY()));
  editor.setCursorPosition(Coordinates(topVisibleLine, 0));
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);
  const float beforeTypingScrollY = LastScrollY();

  EnterCharacter('x');
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);

  EXPECT_GE(LastScrollY() + 0.5f, beforeTypingScrollY);
}

TEST_F(TextEditorTests, AutocompletePopupDoesNotPerturbEditorScroll) {
  std::ostringstream source;
  for (int i = 0; i < 80; ++i) {
    source << "<path id=\"line" << i << "\" class=\"cls-" << i << "\"/>\n";
  }
  editor.setText(source.str());

  constexpr ImVec2 kEditorSize(240.0f, 80.0f);
  RenderEditorFrame(kEditorSize);
  editor.selectAndFocus(Coordinates(40, 8), Coordinates(40, 8));
  RenderEditorFrame(kEditorSize);
  RenderEditorFrame(kEditorSize);

  const float beforePopupScrollY = LastScrollY();
  OpenAutocompleteAtCursor("style");
  RenderEditorFrame(kEditorSize);
  const float afterOpenScrollY = LastScrollY();

  ReplaceAutocompleteSuggestion("stroke");
  RenderEditorFrame(kEditorSize);
  const float afterSuggestionChangeScrollY = LastScrollY();

  EXPECT_NEAR(afterOpenScrollY, beforePopupScrollY, 0.5f);
  EXPECT_NEAR(afterSuggestionChangeScrollY, beforePopupScrollY, 0.5f);
  EXPECT_EQ(AutocompleteChildWindowCount(), 0);
  EXPECT_EQ(AutocompleteTopLevelWindowCount(), 1);
}

TEST_F(TextEditorTests, AutocompleteParseSnippetReplacesRepeatedPlaceholders) {
  const RcString parsed =
      ParseAutocompleteSnippet(R"(<{$1:rect} id="{$2:name}">{$1}</{$1}>)", Coordinates(3, 4));

  EXPECT_EQ(std::string(std::string_view(parsed)), R"(<rect id="name">rect</rect>)");
  EXPECT_TRUE(IsSnippet());
  EXPECT_EQ(SnippetIds(), (std::vector<int>{1, 2, 1, 1}));
  EXPECT_EQ(SnippetHighlights(), (std::vector<bool>{true, true, false, false}));
  EXPECT_THAT(SnippetStarts(), ElementsAre(Coordinates(3, 5), Coordinates(3, 14),
                                           Coordinates(3, 20), Coordinates(3, 26)));
  EXPECT_THAT(SnippetEnds(), ElementsAre(Coordinates(3, 9), Coordinates(3, 18), Coordinates(3, 24),
                                         Coordinates(3, 30)));
}

TEST_F(TextEditorTests, AutocompleteParseSnippetWithoutTagsClearsSnippetState) {
  ASSERT_FALSE(ParseAutocompleteSnippet("{$1:value}").empty());
  ASSERT_TRUE(IsSnippet());

  const RcString parsed = ParseAutocompleteSnippet("plain text");

  EXPECT_EQ(std::string(std::string_view(parsed)), "plain text");
  EXPECT_FALSE(IsSnippet());
  EXPECT_TRUE(SnippetStarts().empty());
  EXPECT_TRUE(SnippetEnds().empty());
  EXPECT_TRUE(SnippetIds().empty());
  EXPECT_TRUE(SnippetHighlights().empty());
}

TEST_F(TextEditorTests, BuildSuggestionsUsesStructuredProviderReplacementRange) {
  editor.setText("alpha beta gamma");
  editor.setCursorPosition(Coordinates(0, 8));
  editor.setAutocompleteProvider([](const TextEditor::AutocompleteRequest& request)
                                     -> std::optional<TextEditor::AutocompleteResponse> {
    EXPECT_EQ(request.source, "alpha beta gamma");
    EXPECT_EQ(request.cursorOffset, 8u);
    TextEditor::AutocompleteResponse response;
    response.replaceStartOffset = 6;
    response.replaceEndOffset = 10;
    response.suggestions.push_back(
        TextEditor::AutocompleteSuggestion{RcString("beta item"), RcString("replacement")});
    response.suggestions.push_back(
        TextEditor::AutocompleteSuggestion{RcString("beta item 2"), RcString("replacement2")});
    return response;
  });

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);

  EXPECT_TRUE(keepAutocompleteOpen);
  EXPECT_TRUE(AutocompleteOpened());
  EXPECT_TRUE(AutocompleteReplacementActive());
  EXPECT_EQ(AutocompleteReplacementStartOffset(), 6u);
  EXPECT_EQ(AutocompleteReplacementEndOffset(), 10u);
  EXPECT_EQ(AutocompletePosition(), Coordinates(0, 6));
  ASSERT_EQ(AutocompleteSuggestionCount(), 2);
  EXPECT_EQ(AutocompleteSuggestion(0).first, RcString("beta item"));
  EXPECT_EQ(AutocompleteSuggestion(0).second, RcString("replacement"));
}

TEST_F(TextEditorTests, CssCompletionSelectionReplacesTheTokenizerRangeAndIsUndoable) {
  constexpr std::string_view kSource = R"(<svg><rect style="fill: no"/></svg>)";
  editor.setText(kSource);
  editor.setCursorPosition(Coordinates(0, static_cast<int>(kSource.find("no") + 2)));
  editor.setAutocompleteProvider([](const TextEditor::AutocompleteRequest& request)
                                     -> std::optional<TextEditor::AutocompleteResponse> {
    const XmlAutocompleteContext context =
        DetectXmlAutocompleteContext(request.source, request.cursorOffset);
    constexpr std::array<std::string_view, 2> keywords{"none", "nonzero"};
    TextEditor::AutocompleteResponse response{
        .replaceStartOffset = context.replaceStartOffset,
        .replaceEndOffset = context.replaceEndOffset,
    };
    for (const auto& suggestion :
         BuildXmlAutocompleteSuggestions(context, {.propertyKeywords = keywords})) {
      response.suggestions.push_back(
          {RcString(suggestion.displayText), RcString(suggestion.insertText)});
    }
    return response;
  });

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);
  ASSERT_TRUE(AutocompleteOpened());
  ASSERT_THAT(AutocompleteSuggestions(),
              ElementsAre(testing::Pair(RcString("none"), RcString("none")),
                          testing::Pair(RcString("nonzero"), RcString("nonzero"))));
  AutocompleteSelectDirect();

  EXPECT_EQ(editor.getText(), R"(<svg><rect style="fill: none"/></svg>)");
  editor.undo();
  EXPECT_EQ(editor.getText(), R"(<svg><rect style="fill: no"/></svg>)");
}

TEST_F(TextEditorTests, CssSelectorCompletionReplacesALoneClassMarkerAndIsUndoable) {
  constexpr std::string_view kSource = "<svg><style>.</style></svg>";
  editor.setText(kSource);
  editor.setCursorPosition(Coordinates(0, static_cast<int>(kSource.find('.') + 1)));
  editor.setAutocompleteProvider([](const TextEditor::AutocompleteRequest& request)
                                     -> std::optional<TextEditor::AutocompleteResponse> {
    const XmlAutocompleteContext context =
        DetectXmlAutocompleteContext(request.source, request.cursorOffset);
    static const std::vector<std::string> classes{"card"};
    TextEditor::AutocompleteResponse response{
        .replaceStartOffset = context.replaceStartOffset,
        .replaceEndOffset = context.replaceEndOffset,
    };
    for (const auto& suggestion :
         BuildXmlAutocompleteSuggestions(context, {.classNames = classes})) {
      response.suggestions.push_back(
          {RcString(suggestion.displayText), RcString(suggestion.insertText)});
    }
    return response;
  });

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);
  ASSERT_TRUE(AutocompleteOpened());
  AutocompleteSelectDirect();
  EXPECT_EQ(editor.getText(), "<svg><style>.card</style></svg>");
  editor.undo();
  EXPECT_EQ(editor.getText(), kSource);
}

TEST_F(TextEditorTests, CssValueCompletionPreservesEarlierXmlEntitySourceAndIsUndoable) {
  constexpr std::string_view kSource =
      R"(<svg><rect style="font-family:&quot;serif&quot;; display:no"/></svg>)";
  editor.setText(kSource);
  editor.setCursorPosition(Coordinates(0, static_cast<int>(kSource.find("no\"") + 2)));
  editor.setAutocompleteProvider([](const TextEditor::AutocompleteRequest& request)
                                     -> std::optional<TextEditor::AutocompleteResponse> {
    const XmlAutocompleteContext context =
        DetectXmlAutocompleteContext(request.source, request.cursorOffset);
    TextEditor::AutocompleteResponse response{
        .replaceStartOffset = context.replaceStartOffset,
        .replaceEndOffset = context.replaceEndOffset,
    };
    for (const auto& suggestion : BuildXmlAutocompleteSuggestions(context)) {
      response.suggestions.push_back(
          {RcString(suggestion.displayText), RcString(suggestion.insertText)});
    }
    return response;
  });

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);
  ASSERT_TRUE(AutocompleteOpened());
  AutocompleteSelectDirect();
  EXPECT_EQ(editor.getText(),
            R"(<svg><rect style="font-family:&quot;serif&quot;; display:none"/></svg>)");
  editor.undo();
  EXPECT_EQ(editor.getText(), kSource);
}

TEST_F(TextEditorTests, BuildSuggestionsProviderEmptyResponseSuppressesFallback) {
  editor.setText("alpha beta gamma");
  editor.setCursorPosition(Coordinates(0, 8));
  editor.addAutocompleteEntry("beta", "fallback beta", "fallback");
  editor.setAutocompleteProvider([](const TextEditor::AutocompleteRequest&)
                                     -> std::optional<TextEditor::AutocompleteResponse> {
    return TextEditor::AutocompleteResponse{};
  });

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);

  EXPECT_FALSE(keepAutocompleteOpen);
  EXPECT_FALSE(AutocompleteOpened());
  EXPECT_FALSE(AutocompleteReplacementActive());
  EXPECT_EQ(AutocompleteSuggestionCount(), 0);
}

TEST_F(TextEditorTests, BuildSuggestionsFallsBackToStoredEntriesInMatchOrder) {
  editor.setText("ap");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.setLanguageDefinition(TextEditor::LanguageDefinition{});
  editor.addAutocompleteEntry("snapple", "snapple entry", "snapple()");
  editor.addAutocompleteEntry("apple", "apple entry", "apple()");
  editor.addAutocompleteEntry("apricot", "apricot entry", "apricot()");

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);

  EXPECT_TRUE(keepAutocompleteOpen);
  EXPECT_TRUE(AutocompleteOpened());
  ASSERT_EQ(AutocompleteSuggestionCount(), 3);
  EXPECT_EQ(AutocompleteSuggestion(0).first, RcString("apple entry"));
  EXPECT_EQ(AutocompleteSuggestion(1).first, RcString("apricot entry"));
  EXPECT_EQ(AutocompleteSuggestion(2).first, RcString("snapple entry"));
  EXPECT_EQ(AutocompletePosition(), Coordinates(0, 0));
}

TEST_F(TextEditorTests, BuildSuggestionsIgnoresWordsWithoutLetters) {
  editor.setText("123");
  editor.setCursorPosition(Coordinates(0, 3));
  editor.addAutocompleteEntry("123", "numeric", "numeric");

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);

  EXPECT_FALSE(keepAutocompleteOpen);
  EXPECT_FALSE(AutocompleteOpened());
  EXPECT_EQ(AutocompleteSuggestionCount(), 0);
}

TEST_F(TextEditorTests, BuildSuggestionsAcceptsUppercaseWords) {
  editor.setText("AP");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.setLanguageDefinition(TextEditor::LanguageDefinition{});
  editor.addAutocompleteEntry("APEX", "upper", "APEX()");

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);

  EXPECT_TRUE(keepAutocompleteOpen);
  EXPECT_TRUE(AutocompleteOpened());
  ASSERT_EQ(AutocompleteSuggestionCount(), 1);
  EXPECT_EQ(AutocompleteSuggestion(0).first, RcString("upper"));
}

TEST_F(TextEditorTests, DefaultSvgSetupHighlightsAndEdits) {
  EXPECT_EQ(editor.getLanguageDefinition().name, RcString("SVG"));
  editor.setText("<rect/>");
  EXPECT_EQ(FirstLineSyntaxColor(1), ColorIndex::Keyword);
  editor.setCursorPosition(Coordinates(0, 7));
  EnterCharacter(' ');
  EXPECT_EQ(editor.getText(), "<rect/> ");
  editor.undo();
  EXPECT_EQ(editor.getText(), "<rect/>");
}

TEST_F(TextEditorTests, CustomTokenizerRemainsAvailableBeforeSwitchingBackToSvg) {
  TextEditor::LanguageDefinition language;
  language.tokenize = [](const char* begin, const char* end, const char*& tokenBegin,
                         const char*& tokenEnd, ColorIndex& color) {
    if (begin == end || (*begin != '@' && (*begin < '0' || *begin > '9'))) {
      return false;
    }
    tokenBegin = begin;
    tokenEnd = begin + 1;
    color = *begin == '@' ? ColorIndex::UserType : ColorIndex::Number;
    return true;
  };
  editor.setLanguageDefinition(language);
  editor.setText("12@");
  EXPECT_EQ(FirstLineSyntaxColor(0), ColorIndex::Number);
  EXPECT_EQ(FirstLineSyntaxColor(1), ColorIndex::Number);
  EXPECT_EQ(FirstLineSyntaxColor(2), ColorIndex::UserType);
  editor.setSvgLanguageDefinition();
  EXPECT_EQ(FirstLineSyntaxColor(2), ColorIndex::Default);
  editor.setText("<rect/>");
  EXPECT_EQ(FirstLineSyntaxColor(1), ColorIndex::Keyword);
}

TEST_F(TextEditorTests, BuildSuggestionsIncludesLanguageKeywords) {
  editor.setText("str");
  editor.setCursorPosition(Coordinates(0, 3));
  TextEditor::LanguageDefinition language;
  language.keywords.insert("stroke");
  language.keywords.insert("fill");
  editor.setLanguageDefinition(language);

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);

  EXPECT_TRUE(keepAutocompleteOpen);
  EXPECT_TRUE(AutocompleteOpened());
  ASSERT_EQ(AutocompleteSuggestionCount(), 1);
  EXPECT_EQ(AutocompleteSuggestion(0).first, RcString("stroke"));
  EXPECT_EQ(AutocompleteSuggestion(0).second, RcString("stroke"));
}

TEST_F(TextEditorTests, BuildSuggestionsIncludesLanguageIdentifiers) {
  editor.setText("paint");
  editor.setCursorPosition(Coordinates(0, 5));
  TextEditor::LanguageDefinition language;
  language.identifiers.emplace("paintServer", TextEditor::Identifier("gradient declaration"));
  language.identifiers.emplace("clipPath", TextEditor::Identifier("clip declaration"));
  editor.setLanguageDefinition(language);

  bool keepAutocompleteOpen = false;
  BuildSuggestions(&keepAutocompleteOpen);

  EXPECT_TRUE(keepAutocompleteOpen);
  EXPECT_TRUE(AutocompleteOpened());
  ASSERT_EQ(AutocompleteSuggestionCount(), 1);
  EXPECT_EQ(AutocompleteSuggestion(0).first, RcString("paintServer"));
  EXPECT_EQ(AutocompleteSuggestion(0).second, RcString("paintServer"));
}

}  // namespace donner::editor
