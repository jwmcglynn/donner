#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/tests/EditorShellTestFixture.h"

namespace donner::editor {

void RunFullFrameSmokeCoversPanelSourceAndContextMenuStates(double contentScale) {
  gui::EditorWindow window = MakeHiddenWindow(contentScale);
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(640, 480), contentScale);

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);

  // INVARIANT: Exercise DockSpace with a full frame so its layout rebuild includes the debugger
  // node.
  EditorShellTestAccess::SetShowCompositorDebugPanel(shell, true);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_TRUE(shell.valid());

  EditorShellTestAccess::SetDockLayoutLocked(shell, false);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::DockLayoutLocked(shell));

  EditorShellTestAccess::RequestDockLayoutReset(shell);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::DockLayoutResetRequested(shell));

  EditorShellTestAccess::SetSourcePaneVisible(shell, false);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));

  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  EditorShellTestAccess::UpdateSourceFocusView(shell, /*scrollToSelection=*/true);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));

  EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(12.0, 14.0));
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuOpenRequested(shell));
}

TEST(EditorShellTest, FullFrameSmokeCoversPanelSourceAndContextMenuStates) {
  RunFullFrameSmokeCoversPanelSourceAndContextMenuStates(kTestContentScale);
}

TEST(EditorShellTest, IntrinsicSizeDocumentInitializesViewportWithoutViewBox) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kIntrinsicSizeSvg, "intrinsic.svg"));
  ASSERT_TRUE(shell.valid());

  window.beginFrame();
  EditorShellTestAccess::RenderRenderPane(
      shell, Vector2d(0.0, 0.0), Vector2d(320.0, 200.0),
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  window.endFrame();

  const ViewportState viewport = shell.viewportForReadback();
  EXPECT_GT(viewport.documentViewBox.width(), 100.0);
  EXPECT_GT(viewport.documentViewBox.height(), 50.0);
}

TEST(EditorShellTest, SelectionReadbackAndIdleWakeReflectSourceState) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EXPECT_FALSE(shell.nextIdleWakeSeconds().has_value());
  EXPECT_FALSE(shell.selectedElementLabelForReadback().has_value());

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EXPECT_EQ(shell.selectedElementLabelForReadback(), "<rect> #target");
  EXPECT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  ASSERT_FALSE(EditorShellTestAccess::Source(shell).getSelectedText().empty());

  const std::vector<SourceByteRange> ranges =
      EditorShellTestAccess::SourceHoverRangesForElements(shell, {*target});
  ASSERT_FALSE(ranges.empty());
  EditorShellTestAccess::RevealSourceRange(shell, ranges.front());

  const std::optional<float> idleWake = shell.nextIdleWakeSeconds();
  ASSERT_TRUE(idleWake.has_value());
  EXPECT_GE(*idleWake, 0.0f);
}

TEST(EditorShellTest, LayerInspectorReadbackIncludesSelectedStyleAndPathDiagnostics) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kDiagnosticSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <path id="target" d="M 10 12 L 50 12 L 50 36 Z" style="fill: #010203; stroke: #040506"/>
</svg>
)svg";
  EditorShell shell(window, OptionsWithSource(kDiagnosticSvg, "diagnostics.svg"));
  ASSERT_TRUE(shell.valid());
  RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  (void)target->getComputedStyle();
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  const tests::HangGuard initialRenderGuard;
  ASSERT_TRUE(coordinator.renderWorker().waitUntilNoRenderInFlightForTesting(
      initialRenderGuard.deadline()));
  RunShellFrame(window, shell);
  EXPECT_EQ(coordinator.documentCanvasCommitTotal(), 0u);
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().canvasSize(),
            Vector2i(120, 80));
  const tests::HangGuard rebuildGuard;
  ASSERT_THAT(
      coordinator.renderWorker().waitUntilNoRenderInFlightForTesting(rebuildGuard.deadline()),
      testing::IsTrue());
  RunShellFrame(window, shell);

  const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();

  ASSERT_TRUE(status.selectedStyleAttribute.has_value());
  EXPECT_NE(status.selectedStyleAttribute->find("fill: #010203"), std::string::npos);
  ASSERT_TRUE(status.selectedLocalStyleFill.has_value());
  EXPECT_FALSE(status.selectedLocalStyleFill->empty());
  ASSERT_TRUE(status.selectedComputedFill.has_value());
  EXPECT_FALSE(status.selectedComputedFill->empty());
  ASSERT_TRUE(status.selectedRenderingInstanceFill.has_value());
  EXPECT_FALSE(status.selectedRenderingInstanceFill->empty());
  ASSERT_TRUE(status.selectedPathDataAttribute.has_value());
  EXPECT_EQ(*status.selectedPathDataAttribute, "M 10 12 L 50 12 L 50 36 Z");

  // INVARIANT: A canvas commit drops the rendering instance before the replacement render.
  EditorShellTestAccess::App(shell).document().document().setCanvasSize(480, 320);
  const LayerInspectorStatusReadback afterCommit = shell.layerInspectorStatusForReadback();
  EXPECT_THAT(afterCommit.selectedRenderingInstanceFill, testing::Eq(std::nullopt));
  EXPECT_THAT(afterCommit.selectedStyleAttribute,
              testing::Optional(testing::Eq("fill: #010203; stroke: #040506")));
  EXPECT_THAT(afterCommit.selectedLocalStyleFill,
              testing::Optional(testing::Eq("PaintServer(solid rgba(1, 2, 3, 255))")));
  EXPECT_THAT(afterCommit.selectedComputedFill,
              testing::Optional(testing::Eq("PaintServer(solid rgba(1, 2, 3, 255))")));
  EXPECT_THAT(afterCommit.selectedPathDataAttribute,
              testing::Optional(testing::Eq("M 10 12 L 50 12 L 50 36 Z")));
}

TEST(EditorShellTest, ReplayActionsSwitchToolsAndIgnoreUnknownToolNames) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "pen",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "text",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "select",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "unsupported",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::CommitPenPath,
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
}

TEST(EditorShellTest, ChromeRetainsRasterRevisionWhileLiveDocumentAdvances) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  const std::uint64_t presentedVersion = HoldRasterWhileLiveDocumentAdvances(window, shell);
  ASSERT_GT(presentedVersion, 0u) << "The gate only engages once a render has been presented.";
  ASSERT_TRUE(EditorShellTestAccess::ImmediateChromePlanProduced(shell));
  ASSERT_EQ(EditorShellTestAccess::ImmediateOverlayDocumentVersion(shell),
            std::optional<std::uint64_t>(presentedVersion));
  ASSERT_GT(app.document().currentFrameVersion(), presentedVersion);

  // INVARIANT: Leaving Pen removes the live-geometry allowance. Without a drag projection,
  // frame-version gating must suppress chrome until matching pixels exist.
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "select",
                                           });
  RunShellFrame(window, shell);

  ASSERT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell), presentedVersion)
      << "Withheld results should have kept the presented version pinned across the frame.";
  EXPECT_EQ(EditorShellTestAccess::ImmediateOverlayDocumentVersion(shell), presentedVersion);
  EXPECT_TRUE(EditorShellTestAccess::ImmediateChromePlanProduced(shell))
      << "A suppressed overlay refresh must not take the chrome pass with it: without a plan the "
         "frame presents document pixels with no chrome drawn over them, and the selection "
         "outline, bounds and handles blink out until the worker catches up.";
  EXPECT_EQ(EditorShellTestAccess::SelectionChromePathCount(shell), 1u)
      << "The retained chrome should still outline the selected element.";
}

TEST(EditorShellTest, DeselectionDropsChromeWhileRetainingRaster) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  const std::uint64_t presentedVersion = HoldRasterWhileLiveDocumentAdvances(window, shell);
  ASSERT_GT(presentedVersion, 0u);
  ASSERT_EQ(EditorShellTestAccess::SelectionChromePathCount(shell), 1u);

  // INVARIANT: Retained geometry may trail live state, but deselection must clear stale chrome.
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "select",
                                           });
  app.clearSelection();
  ASSERT_GT(app.document().currentFrameVersion(), presentedVersion)
      << "The Pen frame must leave the chrome captured ahead of the presented pixels.";
  RunShellFrame(window, shell);

  ASSERT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell), presentedVersion);
  EXPECT_EQ(EditorShellTestAccess::SelectionChromePathCount(shell), 0u)
      << "Chrome captured for the old selection must not survive the deselect just because the "
         "overlay refresh is otherwise suppressed.";
}

TEST(EditorShellTest, ReplayActionSelectCommitsDraftPenPath) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "pen",
                                           });
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(25.0, 16.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(25.0, 16.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "select",
                                           });

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, PenEscapeAfterToolSwitchDiscardsSingleAnchorDraft) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);

  DriveGlobalShortcut(shell, {ImGuiKey_V});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});

  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, SwitchingAwayFromPenDiscardsSingleAnchorDraft) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_V});

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, OptionSuppressesEveryToolShortcut) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  for (ImGuiKey key : {ImGuiKey_P, ImGuiKey_T, ImGuiKey_I}) {
    SCOPED_TRACE(ImGui::GetKeyName(key));
    DriveGlobalShortcut(shell, {ImGuiMod_Alt, key});
    EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  }

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_T});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_I});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsEyedropper(shell));
}

TEST(EditorShellTest, PenAndTypeShortcutsClearTheBoneDraft) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  for (ImGuiKey key : {ImGuiKey_P, ImGuiKey_T}) {
    SCOPED_TRACE(ImGui::GetKeyName(key));
    DriveGlobalShortcut(shell, {ImGuiKey_B});
    ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsBone(shell));
    EditorShellTestAccess::SeedBoneRigDraft(shell);
    ASSERT_TRUE(EditorShellTestAccess::HasBoneRigDraft(shell));

    DriveGlobalShortcut(shell, {key});

    EXPECT_FALSE(EditorShellTestAccess::ActiveToolIsBone(shell));
    EXPECT_FALSE(EditorShellTestAccess::HasBoneRigDraft(shell));
  }
}

TEST(EditorShellTest, CursorSetAppliesToolTableCursorsByIdentity) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RotateCursorSet& cursorSet = EditorShellTestAccess::CursorSet(shell);
#ifndef __EMSCRIPTEN__
  const tests::HangGuard guard;
  while (!cursorSet.valid() && guard.active()) {
    RunShellFrame(window, shell);
  }
#endif
  ASSERT_TRUE(cursorSet.valid());

  for (EditorCursor cursor : kEditorCursors) {
    SCOPED_TRACE(static_cast<int>(cursor));
    cursorSet.clearIfActive();
    const bool tableCursor = cursor == EditorCursor::Select ||
                             cursor == EditorCursor::DirectSelect || cursor == EditorCursor::Text ||
                             cursor == EditorCursor::Crosshair;
    EXPECT_EQ(cursorSet.setCursor(cursor), tableCursor);
    if (tableCursor) {
      ASSERT_TRUE(cursorSet.activeCursor().has_value());
      EXPECT_EQ(cursorSet.activeCursor()->kind, cursor);
    } else {
      EXPECT_FALSE(cursorSet.activeCursor().has_value());
    }
  }
  cursorSet.clearIfActive();

  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    if (descriptor.defaultCursor.has_value()) {
      SCOPED_TRACE(descriptor.displayName);
      EXPECT_TRUE(cursorSet.setCursor(*descriptor.defaultCursor));
    }
  }
  cursorSet.clearIfActive();
}

TEST(EditorShellTest, ReplayActionCommitPenPathCommitsDraftPathInPlace) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "pen",
                                           });
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(8.0, 9.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(8.0, 9.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(28.0, 19.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(28.0, 19.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::CommitPenPath,
                                           });

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, ReplayStyleActionsUpdateSelectionAndActivePaintFallbacks) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "fill",
                                               .propertyValue = "#010203",
                                           });
  (void)EditorShellTestAccess::App(shell).flushFrame();
  target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(target->getAttribute("style").has_value());
  EXPECT_NE(target->getAttribute("style")->str().find("fill: #010203"), std::string::npos);

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "stroke",
                                               .propertyValue = "#040506",
                                           });
  (void)EditorShellTestAccess::App(shell).flushFrame();
  target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(target->getAttribute("style").has_value());
  EXPECT_NE(target->getAttribute("style")->str().find("stroke: #040506"), std::string::npos);

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "stroke-width",
                                               .propertyValue = "7.5",
                                           });
  (void)EditorShellTestAccess::App(shell).flushFrame();
  target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(target->getAttribute("style").has_value());
  EXPECT_NE(target->getAttribute("style")->str().find("stroke-width: 7.5"), std::string::npos);

  EditorShellTestAccess::App(shell).clearSelection();
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "stroke-width",
                                               .propertyValue = "not-a-number",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().queue().empty());
}

TEST(EditorShellTest, ConstructsFromSvgPathAndKeepsInvalidSourceEditable) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::filesystem::path validPath = TempPathForTest("valid.svg");
  WriteTextFile(validPath, kInitialSvg);

  // INVARIANT: End the first shell before reusing its window and render device.
  {
    EditorShellOptions pathOptions;
    pathOptions.svgPath = validPath.string();
    EditorShell pathShell(window, std::move(pathOptions));

    ASSERT_TRUE(pathShell.valid());
    EXPECT_TRUE(EditorShellTestAccess::App(pathShell).hasDocument());
    ASSERT_TRUE(EditorShellTestAccess::App(pathShell).currentFilePath().has_value());
    EXPECT_EQ(*EditorShellTestAccess::App(pathShell).currentFilePath(), validPath.string());
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));

  EXPECT_TRUE(invalidShell.valid());
  EXPECT_FALSE(EditorShellTestAccess::App(invalidShell).hasDocument());
  EXPECT_EQ(EditorShellTestAccess::Source(invalidShell).getText(), "<svg><rect></svg>");
}

/// SVG source with more elements than the parser accepts, optionally pretty-printed.
std::string SvgOverTheElementLimit(bool prettyPrinted = false) {
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)";
  for (int i = 0; i < 65'600; ++i) {
    source += prettyPrinted ? "\n  " : "";
    source += R"(<rect width="1" height="1"/>)";
  }
  return source + "</svg>";
}

TEST(EditorShellTest, DocumentThatFailsToLoadShowsANoticeOnTheCanvas) {
  struct Case {
    const char* name;
    std::string source;
  };
  for (const Case& item : {Case{"over-element-limit", SvgOverTheElementLimit()},
                           Case{"pretty-printed-over-limit", SvgOverTheElementLimit(true)},
                           Case{"malformed", "<svg><rect></svg>"}}) {
    SCOPED_TRACE(item.name);
    gui::EditorWindow window(TestWindowOptions(
        {.title = "Load failure", .initialWidth = 1280, .initialHeight = 700}, 1.0));
    ASSERT_TRUE(window.valid());
    EditorShell shell(window, OptionsWithSource(item.source, "broken.svg"));
    ASSERT_FALSE(EditorShellTestAccess::App(shell).hasDocument());
    ASSERT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));

    const ImGuiWindow* notice = nullptr;
    for (const tests::HangGuard guard; notice == nullptr && guard.active();) {
      RunShellFrame(window, shell);
      notice = ImGui::FindWindowByName("###canvas_load_failure");
      if (notice != nullptr && !notice->WasActive) {
        notice = nullptr;
      }
    }
    ASSERT_NE(notice, nullptr) << "the canvas is blank with no explanation";
    const ViewportState& viewport = shell.viewportForReadback();
    const Box2d pane(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize);
    const Box2d noticeRect =
        Box2d::FromXYWH(notice->Pos.x, notice->Pos.y, notice->Size.x, notice->Size.y);
    EXPECT_TRUE(pane.contains(noticeRect.topLeft) && pane.contains(noticeRect.bottomRight))
        << "notice " << noticeRect << " is not inside the canvas " << pane;
  }
}

TEST(EditorShellTest, LoadFailureNoticeShowsTheProblemInTheSourcePane) {
  gui::EditorWindow window(TestWindowOptions(
      {.title = "Load failure", .initialWidth = 1280, .initialHeight = 700}, 1.0));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource("<svg>\n  <rect>\n</svg>", "broken.svg"));
  // INVARIANT: The auto-sized notice settles after measuring the first frame; aim its button
  // only after that first measurement.
  std::optional<Box2d> button;
  std::optional<Box2d> previousButton;
  for (const tests::HangGuard guard;
       (!button.has_value() || button != previousButton) && guard.active();) {
    previousButton = button;
    RunShellFrame(window, shell);
    button = EditorShellTestAccess::LoadFailureRevealButtonRect(shell);
  }
  ASSERT_THAT(button, testing::Ne(std::nullopt));
  ASSERT_EQ(button, previousButton) << "the notice never settled";
  const Vector2d center = (button->topLeft + button->bottomRight) * 0.5;
  for (const bool down : {false, true, false}) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(center.x), static_cast<float>(center.y));
    ImGui::GetIO().AddMouseButtonEvent(0, down);
    RunShellFrame(window, shell);
  }
  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
  const TextEditor& source = EditorShellTestAccess::Source(shell);
  const auto& diagnostics = source.sourceDiagnostics();
  const auto error =
      std::ranges::find(diagnostics, DiagnosticSeverity::Error, &SourceDiagnostic::severity);
  ASSERT_NE(error, diagnostics.end());
  EXPECT_THAT(source.getSelectedText(),
              testing::Eq(std::string_view("<svg>\n  <rect>\n</svg>")
                              .substr(error->range.start, error->range.end - error->range.start)));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).hasDocument());
}

TEST(EditorShellTest, LoadFailureNoticeNamesTheElementLimitOrTheParseError) {
  EXPECT_EQ(
      internal::DocumentLoadFailureNoticeFor("Maximum element count exceeded", 4097),
      (internal::DocumentLoadFailureNotice{
          .title = "This document is too large to open",
          .detail = "The editor loads up to 65,536 elements, text runs and comments, and this "
                    "file passes that limit at line 4,097."}));
  EXPECT_EQ(
      internal::DocumentLoadFailureNoticeFor("Maximum element count exceeded", std::nullopt).detail,
      "The editor loads up to 65,536 elements, text runs and comments.");
  EXPECT_EQ(internal::DocumentLoadFailureNoticeFor("Mismatched closing tag", 3),
            (internal::DocumentLoadFailureNotice{.title = "This document could not be opened",
                                                 .detail = "Mismatched closing tag on line 3."}));
  EXPECT_EQ(internal::DocumentLoadFailureNoticeFor("", std::nullopt).detail,
            "The SVG could not be parsed.");
}

TEST(EditorShellTest, OpenSaveAndRevertUpdateDocumentAndSourceState) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  std::string error;
  {
    EditorShell invalidSaveShell(window, OptionsWithSource("<svg><rect></svg>", "broken-save.svg"));
    ASSERT_TRUE(invalidSaveShell.valid());
    EXPECT_FALSE(EditorShellTestAccess::TrySavePath(invalidSaveShell, "ignored.svg", &error));
    EXPECT_EQ(error, "No SVG document is loaded.");
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::SetShowSamplePicker(shell, true);

  error.clear();
  EXPECT_FALSE(
      EditorShellTestAccess::TryOpenPath(shell, TempPathForTest("missing.svg").string(), &error));
  EXPECT_EQ(error, "Could not open file.");
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));

  const std::filesystem::path invalidPath = TempPathForTest("invalid.svg");
  WriteTextFile(invalidPath, "<svg><rect></svg>");
  error.clear();
  EXPECT_FALSE(EditorShellTestAccess::TryOpenPath(shell, invalidPath.string(), &error));
  EXPECT_EQ(error, "Failed to parse SVG.");

  const std::filesystem::path openPath = TempPathForTest("opened.svg");
  constexpr std::string_view kOpenedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="opened"/></svg>)svg";
  WriteTextFile(openPath, kOpenedSvg);
  error.clear();
  EXPECT_TRUE(EditorShellTestAccess::TryOpenPath(shell, openPath.string(), &error)) << error;
  EXPECT_TRUE(EditorShellTestAccess::App(shell).hasDocument());
  EXPECT_NE(EditorShellTestAccess::Source(shell).getText().find("opened"), std::string::npos);
  EXPECT_FALSE(EditorShellTestAccess::ShowSamplePicker(shell));

  error.clear();
  EXPECT_FALSE(EditorShellTestAccess::TrySavePath(shell, "", &error));
  EXPECT_EQ(error, "Choose a file path.");

  const std::filesystem::path savePath = TempPathForTest("saved.svg");
  error.clear();
  EXPECT_TRUE(EditorShellTestAccess::TrySavePath(shell, savePath.string(), &error)) << error;
  EXPECT_NE(ReadTextFile(savePath).find("opened"), std::string::npos);
  EXPECT_FALSE(EditorShellTestAccess::App(shell).isDirty());

  error.clear();
  EXPECT_FALSE(EditorShellTestAccess::TrySavePath(
      shell, TempPathForTest("missing_directory/saved.svg").string(), &error));
  EXPECT_FALSE(error.empty());

  EditorShellTestAccess::Source(shell).setText("<svg>dirty</svg>");
  EditorShellTestAccess::App(shell).markDirty();
  EditorShellTestAccess::RequestRevert(shell);

  EXPECT_FALSE(EditorShellTestAccess::App(shell).isDirty());
  EXPECT_NE(EditorShellTestAccess::Source(shell).getText().find("opened"), std::string::npos);
}

TEST(EditorShellTest, GroupDispatchFlushesAtomicallyAndDeferredSampleWaitsForQueuedEdits) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kGroupableSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a"/><circle id="b"/>
  </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kGroupableSvg, "groupable.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const svg::SVGElement a = *app.document().document().querySelector("#a");
  const svg::SVGElement b = *app.document().document().querySelector("#b");
  app.setSelection(std::vector<svg::SVGElement>{a, b});

  ASSERT_TRUE(EditorShellTestAccess::TryApplyGroupOperation(shell, /*ungroup=*/false));
  EXPECT_FALSE(app.document().hasPendingMutations());
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().tryType(), svg::ElementType::G);

  ASSERT_TRUE(EditorShellTestAccess::TryApplyGroupOperation(shell, /*ungroup=*/true));
  EXPECT_FALSE(app.document().hasPendingMutations());
  ASSERT_EQ(app.selectedElements().size(), 2u);

  ASSERT_TRUE(app.groupSelection());
  ASSERT_TRUE(app.document().hasPendingMutations());
  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  EXPECT_EQ(EditorShellTestAccess::PendingSampleLoad(shell), "basic-shapes");
  EXPECT_FALSE(app.document().document().querySelector("polygon").has_value());

  ASSERT_TRUE(app.flushFrame());
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoadNeedsConfirmation(shell));
  EXPECT_EQ(EditorShellTestAccess::PendingSampleLoad(shell), "basic-shapes");
  EditorShellTestAccess::ConfirmPendingSampleLoadDiscard(shell);
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
  EXPECT_TRUE(app.document().document().querySelector("polygon").has_value());
  EXPECT_FALSE(app.currentFilePath().has_value());
}

TEST(EditorShellTest, SampleLoadRequiresConfirmationForPendingSourceEdits) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::Source(shell).setText("<svg>unsaved</svg>");
  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");

  EditorShellTestAccess::ProcessPendingSampleLoad(shell);

  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoadNeedsConfirmation(shell));
  EXPECT_EQ(EditorShellTestAccess::PendingSampleLoad(shell), "basic-shapes");
  EXPECT_FALSE(
      EditorShellTestAccess::App(shell).document().document().querySelector("polygon").has_value());

  EditorShellTestAccess::ConfirmPendingSampleLoadDiscard(shell);
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);

  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
  EXPECT_TRUE(
      EditorShellTestAccess::App(shell).document().document().querySelector("polygon").has_value());
}

TEST(EditorShellTest, NewerFileAndRevertRequestsCancelDeferredSampleReplacement) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");

  const std::filesystem::path openPath = TempPathForTest("sample-cancel-open.svg");
  constexpr std::string_view kOpenedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="newer-file"/></svg>)svg";
  WriteTextFile(openPath, kOpenedSvg);
  std::string error;
  ASSERT_TRUE(EditorShellTestAccess::TryOpenPath(shell, openPath.string(), &error)) << error;
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
  EXPECT_TRUE(EditorShellTestAccess::App(shell)
                  .document()
                  .document()
                  .querySelector("#newer-file")
                  .has_value());

  EditorShellTestAccess::QueueSampleLoad(shell, "gradients-clip");
  EditorShellTestAccess::Source(shell).setText("<svg>dirty</svg>");
  EditorShellTestAccess::App(shell).markDirty();
  EditorShellTestAccess::RequestRevert(shell);
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
  EXPECT_TRUE(EditorShellTestAccess::App(shell)
                  .document()
                  .document()
                  .querySelector("#newer-file")
                  .has_value());
}

TEST(EditorShellTest, OpeningDocumentClearsBufferedCanvasPress) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(-500, 1000));
  const auto path = TempPathForTest("open-clears-pending-press.svg");
  WriteTextFile(path, kInitialSvg);
  std::string error;
  ASSERT_TRUE(EditorShellTestAccess::TryOpenPath(shell, path.string(), &error)) << error;
  EXPECT_FALSE(EditorShellTestAccess::HasPendingClick(shell));
}

TEST(EditorShellTest, OpeningDocumentDiscardsThePreviousDocumentDrag) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(30, 24), Box2d(Vector2d(10, 12), Vector2d(50, 36))));
  const auto path = TempPathForTest("open-clears-drag.svg");
  WriteTextFile(path, kInitialSvg);
  std::string error;
  ASSERT_TRUE(EditorShellTestAccess::TryOpenPath(shell, path.string(), &error)) << error;
  EXPECT_FALSE(EditorShellTestAccess::SelectToolIsDragging(shell));
  EXPECT_FALSE(app.isDirty());
}

TEST(EditorShellTest, ReturningFromFileDialogDiscardsQueuedAndHeldInput) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  ImGuiIO& io = ImGui::GetIO();
  io.MouseDown[0] = true;
  io.MouseClicked[0] = true;
  io.MouseDragMaxDistanceSqr[0] = 1000000.0f;
  io.AddMouseButtonEvent(0, true);
  io.AddKeyEvent(ImGuiMod_Ctrl, true);
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(-500, 1000));
  EditorShellTestAccess::ResetFileDialogInput(shell);
  EXPECT_FALSE(io.MouseDown[0]);
  EXPECT_FALSE(io.MouseClicked[0]);
  EXPECT_FALSE(EditorShellTestAccess::HasPendingClick(shell));
  window.beginFrame();
  EXPECT_FALSE(ImGui::IsMouseDown(0));
  EXPECT_FALSE(ImGui::IsMouseDragging(0));
  EXPECT_FALSE(io.KeyCtrl);
  window.endFrame();
}

TEST(EditorShellTest, FirstSelectionClickAfterDialogDoesNotMoveTheShape) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  const std::string before(app.document().document().source());
  ImGuiIO& io = ImGui::GetIO();
  io.MouseDown[0] = true;
  io.MouseClickedPos[0] = ImVec2(-500, -500);
  io.MouseDragMaxDistanceSqr[0] = 1000000.0f;
  EditorShellTestAccess::ResetFileDialogInput(shell);
  RenderPaneMouseFrame(window, shell, Vector2d(30, 24), false);
  RenderPaneMouseFrame(window, shell, Vector2d(30, 24), true);
  RenderPaneMouseFrame(window, shell, Vector2d(30, 24), false);
  RunShellFrame(window, shell);
  EXPECT_EQ(app.document().document().source(), before);
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(EditorShellTestAccess::SelectToolIsDragging(shell));
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(30, 24), Box2d(Vector2d(10, 12), Vector2d(50, 36))));
  EditorShellTestAccess::MoveSelectedShapeDrag(shell, Vector2d(40, 30));
  EditorShellTestAccess::EndSelectedShapeDrag(shell, Vector2d(40, 30));
  std::string error;
  const auto path = TempPathForTest("post-dialog-drag.svg");
  bool saved = false;
  for (const tests::HangGuard guard; !saved && guard.active();) {
    RunShellFrame(window, shell);
    saved = EditorShellTestAccess::TrySavePath(shell, path.string(), &error);
  }
  ASSERT_TRUE(saved) << error;
  EXPECT_NE(app.document().document().source(), before);
  EditorShellTestAccess::RequestUndo(shell);
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    const auto restored = app.document().document().querySelector("#target");
    if (restored && !restored->getAttribute("transform").has_value() &&
        EditorShellTestAccess::PendingHistoryActionCount(shell) == 0) {
      break;
    }
  }
  const auto restored = app.document().document().querySelector("#target");
  ASSERT_THAT(restored, testing::Optional(testing::_));
  EXPECT_THAT(restored->getAttribute("transform"), testing::Eq(std::nullopt));
}

TEST(EditorShellTest, BrowserSaveCompletionUsesCanonicalCleanBaseline) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::StageBrowserSave(shell);
  EditorShellTestAccess::CompleteBrowserSave(shell);
  EXPECT_FALSE(EditorShellTestAccess::App(shell).isDirty());
  EXPECT_EQ(EditorShellTestAccess::App(shell).cleanSourceText(),
            EditorShellTestAccess::Source(shell).getText());
}

TEST(EditorShellTest, BrowserSaveCompletionDoesNotRenameAReplacementDocument) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "old.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::StageBrowserSave(shell);
  const auto path = TempPathForTest("replacement.svg");
  WriteTextFile(path, kInitialSvg);
  std::string error;
  ASSERT_TRUE(EditorShellTestAccess::TryOpenPath(shell, path.string(), &error)) << error;
  EditorShellTestAccess::CompleteBrowserSave(shell);
  EXPECT_THAT(EditorShellTestAccess::App(shell).currentFilePath(),
              testing::Optional(path.string()));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).isDirty());
}

TEST(EditorShellTest, BrowserDownloadDoesNotClaimThatPendingEditsReachedDisk) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "original.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.markDirty();
  EditorShellTestAccess::StageBrowserSave(shell);
  EditorShellTestAccess::CompleteBrowserSave(shell, BrowserFileDialog::Status::Downloaded);
  EXPECT_TRUE(app.isDirty());
  EXPECT_THAT(app.currentFilePath(), testing::Optional(testing::StrEq("original.svg")));
}

TEST(EditorShellTest, BrowserSaveCompletionTracksRevertOfSameFile) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "saved.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "x", "31"));
  ASSERT_TRUE(app.flushFrame());
  EditorShellTestAccess::StageBrowserSave(shell);
  EditorShellTestAccess::RequestRevert(shell);
  ASSERT_FALSE(app.isDirty());
  EditorShellTestAccess::CompleteBrowserSave(shell);
  EXPECT_TRUE(app.isDirty());
  EXPECT_NE(app.cleanSourceText(), EditorShellTestAccess::Source(shell).getText());
}

TEST(EditorShellTest, BrowserSaveCompletionPreservesNewEditsAndPointerGesture) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  EditorShellTestAccess::StageBrowserSave(shell);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(30, 24), Box2d(Vector2d(10, 12), Vector2d(50, 36))));
  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "x", "31"));
  EditorShellTestAccess::CompleteBrowserSave(shell);
  EXPECT_TRUE(app.isDirty());
  EXPECT_TRUE(app.document().hasPendingMutations());
  EXPECT_TRUE(EditorShellTestAccess::SelectToolIsDragging(shell));
  EXPECT_THAT(app.currentFilePath(), testing::Optional(testing::StrEq("saved.svg")));
}

TEST(EditorShellTest, RevertRequestIgnoresGuardStates) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: End each shell before creating the next because they share the window's render
  // device.
  {
    EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
    ASSERT_TRUE(invalidShell.valid());
    EditorShellTestAccess::RequestRevert(invalidShell);
    EXPECT_FALSE(EditorShellTestAccess::App(invalidShell).hasDocument());
  }

  {
    EditorShell cleanShell(window, OptionsWithSource(kInitialSvg, "clean.svg"));
    ASSERT_TRUE(cleanShell.valid());
    const std::string cleanSource = EditorShellTestAccess::Source(cleanShell).getText();
    EditorShellTestAccess::RequestRevert(cleanShell);
    EXPECT_EQ(EditorShellTestAccess::Source(cleanShell).getText(), cleanSource);
    EXPECT_FALSE(EditorShellTestAccess::App(cleanShell).isDirty());
  }

  EditorShell dirtyWithoutCleanSource(window, OptionsWithSource(kInitialSvg, "dirty.svg"));
  ASSERT_TRUE(dirtyWithoutCleanSource.valid());
  EditorShellTestAccess::Source(dirtyWithoutCleanSource).setText("<svg>dirty</svg>");
  EditorShellTestAccess::App(dirtyWithoutCleanSource).setCleanSourceText("");
  EditorShellTestAccess::App(dirtyWithoutCleanSource).markDirty();

  EditorShellTestAccess::RequestRevert(dirtyWithoutCleanSource);

  EXPECT_EQ(EditorShellTestAccess::Source(dirtyWithoutCleanSource).getText(), "<svg>dirty</svg>");
  EXPECT_TRUE(EditorShellTestAccess::App(dirtyWithoutCleanSource).isDirty());
}

TEST(EditorShellTest, DiagnosticSaveHonorsShellAuthorityAndHostDestination) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  const std::filesystem::path sentinel = TempPathForTest("diagnostic-sentinel.jsonl");
  const std::filesystem::path destination = TempPathForTest("diagnostic-output.jsonl");
  {
    std::ofstream output(sentinel);
    output << "dummy user data";
    ASSERT_TRUE(output.good());
  }
  std::error_code error;
  std::filesystem::remove(destination, error);
  ASSERT_FALSE(error) << error.message();
  {
    EditorShellOptions options = OptionsWithSource(kInitialSvg);
    options.allowFileSystemActions = false;
    options.diagnosticTelemetryOutputPath = destination.string();
    EditorShell shell(window, std::move(options));
    ASSERT_TRUE(shell.valid());
    CompositorDebugPanel& panel = EditorShellTestAccess::DiagnosticPanel(shell);
    CompositorDebugPanelTestAccess::setTelemetryPath(panel, sentinel.string());
    EXPECT_FALSE(CompositorDebugPanelTestAccess::saveTelemetry(panel));
    EXPECT_FALSE(std::filesystem::exists(destination));
  }
  {
    EditorShellOptions options = OptionsWithSource(kInitialSvg);
    options.diagnosticTelemetryOutputPath = destination.string();
    EditorShell shell(window, std::move(options));
    ASSERT_TRUE(shell.valid());
    CompositorDebugPanel& panel = EditorShellTestAccess::DiagnosticPanel(shell);
    CompositorDebugPanelTestAccess::setTelemetryPath(panel, sentinel.string());
    ASSERT_TRUE(CompositorDebugPanelTestAccess::saveTelemetry(panel));
    EXPECT_TRUE(std::filesystem::exists(destination));
  }
  std::ifstream victim(sentinel);
  const std::string after((std::istreambuf_iterator<char>(victim)),
                          std::istreambuf_iterator<char>());
  EXPECT_EQ(after, "dummy user data");
  victim.close();
  std::filesystem::remove(sentinel, error);
  EXPECT_FALSE(error) << error.message();
  std::filesystem::remove(destination, error);
  EXPECT_FALSE(error) << error.message();
}

TEST(EditorShellTest, SaveRequestsUseCurrentPathAndFallbackToSaveAs) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::filesystem::path savePath = TempPathForTest("request_save.svg");
  // INVARIANT: End the first shell before reusing its window and render device.
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg, savePath.string()));
    ASSERT_TRUE(shell.valid());

    EditorShellTestAccess::RequestSave(shell);
    EXPECT_TRUE(std::filesystem::exists(savePath));
    EXPECT_NE(ReadTextFile(savePath).find("target"), std::string::npos);
  }

  EditorShell untitledShell(window, OptionsWithSource(kInitialSvg, ""));
  ASSERT_TRUE(untitledShell.valid());
  EditorShellTestAccess::App(untitledShell).setCurrentFilePath("");
  EditorShellTestAccess::RequestSaveAs(untitledShell, "choose a path");
  EditorShellTestAccess::RequestSave(untitledShell);
  EXPECT_TRUE(untitledShell.valid());
}

TEST(EditorShellTest, NativeViewportExportRetainsChosenPathUntilRendererIsReady) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "source.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  const std::filesystem::path exportPath = TempPathForTest("native_deferred_viewport.svg");
  std::filesystem::remove(exportPath);

  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  ASSERT_TRUE(EditorShellTestAccess::SaveFileModalRequested(shell));
  EditorShellTestAccess::QueueNativeSaveSelection(shell, exportPath.string());
  ASSERT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
  RenderWorker& renderer =
      EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(500));
  ASSERT_TRUE(renderer.isBusy());

  std::string error;
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Deferred);
  EXPECT_THAT(EditorShellTestAccess::PendingNativeSavePath(shell),
              testing::Optional(exportPath.string()));
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
  EXPECT_FALSE(std::filesystem::exists(exportPath));

  renderer.cancelInFlight();
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  std::ignore = renderer.pollResult();
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(0));

  error.clear();
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Saved)
      << error;
  EXPECT_FALSE(EditorShellTestAccess::PendingNativeSavePath(shell).has_value());
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
  ASSERT_TRUE(std::filesystem::exists(exportPath));
  EXPECT_NE(ReadTextFile(exportPath).find("target"), std::string::npos);
}

TEST(EditorShellTest, NativeViewportExportReportsPermanentErrorWithoutImGuiSaveDialog) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "source.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  const std::filesystem::path invalidPath =
      TempPathForTest("native_save_missing_directory/viewport.svg");
  EditorShellTestAccess::QueueNativeSaveSelection(shell, invalidPath.string());

  std::string error;
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Failed);
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(EditorShellTestAccess::PendingNativeSavePath(shell).has_value());
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
}

TEST(EditorShellTest, NativeViewportExportTimesOutWithoutReopeningImGuiSaveDialog) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "source.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  EditorShellTestAccess::QueueNativeSaveSelection(shell, TempPathForTest("timed_out.svg").string());
  EditorShellTestAccess::ExpirePendingNativeSave(shell);

  std::string error;
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Failed);
  EXPECT_THAT(error, testing::HasSubstr("timed out"));
  EXPECT_FALSE(EditorShellTestAccess::PendingNativeSavePath(shell).has_value());
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
}

TEST(EditorShellTest, ViewportSvgExportRequestsAndWritesCroppedSvg) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::filesystem::path exportPath = TempPathForTest("viewport.svg");
  std::string error;
  {
    EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
    ASSERT_TRUE(invalidShell.valid());
    EditorShellTestAccess::RequestExportViewportSvg(invalidShell, /*includeOverlay=*/false);
    EXPECT_FALSE(EditorShellTestAccess::TryExportViewportSvgToPath(invalidShell,
                                                                   exportPath.string(), &error));
    EXPECT_EQ(error, "No document is open to export.");
  }

  const std::filesystem::path sourcePath = TempPathForTest("source.svg");
  EditorShell shell(window, OptionsWithSource(kInitialSvg, sourcePath.string()));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExportOverlay(shell));

  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/true, "try again");
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExportOverlay(shell));

  error.clear();
  EXPECT_TRUE(EditorShellTestAccess::TryExportViewportSvgToPath(shell, exportPath.string(), &error))
      << error;
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExportOverlay(shell));
  const std::string exported = ReadTextFile(exportPath);
  EXPECT_NE(exported.find("<svg"), std::string::npos);
  EXPECT_NE(exported.find("target"), std::string::npos);

  error.clear();
  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  EXPECT_FALSE(EditorShellTestAccess::TryExportViewportSvgToPath(
      shell, TempPathForTest("missing_directory/viewport.svg").string(), &error));
  EXPECT_FALSE(error.empty());
}

TEST(EditorShellTest, SessionExportPreservesDocumentPathAndDirtyState) {
  gui::EditorWindow window(TestWindowOptions({.title = "Session recording toolbar",
                                              .initialWidth = 800,
                                              .initialHeight = 600,
                                              .forceOffscreenRenderTarget = true,
                                              .enableFramebufferReadback = true},
                                             kTestContentScale));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "source.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  RunShellFrame(window, shell);
  EditorShellTestAccess::OpenRecordingToolbar(shell);
  RunShellFrame(window, shell);
  RunShellFrame(window, shell);
  ASSERT_FALSE(EditorShellTestAccess::SessionHasFrame(shell));
  const auto* toolbar = ImGui::FindWindowByName("##session_recording_toolbar");
  ASSERT_NE(toolbar, nullptr);
  const Box2d art = SessionSvgRecording::CaptureRegion(shell.viewportForReadback(), {});
  EXPECT_NEAR(toolbar->Pos.x, art.topLeft.x, 1.0);
  ASSERT_LE(toolbar->Pos.y + toolbar->Size.y, art.topLeft.y);
  if (const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto frame = CaptureShellFrame(window, shell);
    const auto file = std::filesystem::path(directory) / "recording-toolbar.png";
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
        file.c_str(), frame.pixels, frame.dimensions.x, frame.dimensions.y, frame.rowBytes / 4));
  }
  ClickAt(window, shell, {toolbar->Pos.x + toolbar->Size.x - 24, toolbar->Pos.y + 20});
  RunShellFrame(window, shell);
  EXPECT_FALSE(toolbar->Active);
  EditorShellTestAccess::OpenRecordingToolbar(shell);
  RunShellFrame(window, shell);
  ClickAt(window, shell, ImVec2(toolbar->Pos.x + 24, toolbar->Pos.y + 20));
  ASSERT_TRUE(EditorShellTestAccess::CountingDown(shell));
  EXPECT_FALSE(EditorShellTestAccess::SessionHasFrame(shell));
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
  RunShellFrame(window, shell);
  EXPECT_FALSE(EditorShellTestAccess::CountingDown(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
  RunShellFrame(window, shell);
  ClickAt(window, shell, ImVec2(toolbar->Pos.x + 24, toolbar->Pos.y + 20));
  ASSERT_TRUE(tests::WaitUntil([&] {
    window.pollIdleGpu();
    RunShellFrame(window, shell);
    return EditorShellTestAccess::SessionHasFrame(shell);
  }));
  ASSERT_TRUE(EditorShellTestAccess::ArmEyedropper(shell, false));
  const auto center = (art.topLeft + art.bottomRight) * 0.5;
  ImGui::GetIO().AddMousePosEvent(center.x, center.y);
  ASSERT_TRUE(tests::WaitUntil([&] {
    RunShellFrame(window, shell);
    return EditorShellTestAccess::RecordedLoupe(shell);
  }));
  if (const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto frame = CaptureShellFrame(window, shell);
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
        (std::filesystem::path(directory) / "recording-active.png").c_str(), frame.pixels,
        frame.dimensions.x, frame.dimensions.y, frame.rowBytes / 4));
  }
  app.markDirty();
  RunShellFrame(window, shell);
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
  RunShellFrame(window, shell);
  ASSERT_TRUE(EditorShellTestAccess::SaveFileModalRequested(shell));

  std::string error;
  const auto exportPath = TempPathForTest("session.svg");
  EditorShellTestAccess::QueueNativeSaveSelection(shell, exportPath.string());
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Saved)
      << error;
  const std::string recording = ReadTextFile(exportPath);
  EXPECT_THAT(recording, testing::Not(testing::HasSubstr("<image")));
  EXPECT_THAT(recording, testing::HasSubstr("id=\"artwork0\""));
  EXPECT_THAT(recording, testing::Not(testing::HasSubstr("data:image/png")));
  EXPECT_TRUE(app.isDirty());
  EXPECT_THAT(app.currentFilePath(), testing::Optional(testing::StrEq("source.svg")));
}

TEST(EditorShellTest, ViewportSvgExportRequestUsesUntitledDocument) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, ""));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::App(shell).setCurrentFilePath("");

  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);

  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExportOverlay(shell));
}

TEST(EditorShellTest, DiagnosticsLoggingHonorsEnvironmentTargets) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  FrameCostBreakdown frameCost;
  frameCost.overlay.captureMs = 2.0;
  frameCost.compositedUpload.uploadMs = 3.0;
  frameCost.compositedRender.cachedMs = 4.0;

  unsetenv("DONNER_EDITOR_RESOURCE_LOG");
  unsetenv("DONNER_EDITOR_FRAME_MISS_LOG");
  EditorShellTestAccess::MaybeLogResourceDiagnostics(shell, frameCost);
  EXPECT_EQ(EditorShellTestAccess::ResourceDiagnosticsFrame(shell), 0u);

  setenv("DONNER_EDITOR_RESOURCE_LOG", "1", /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogResourceDiagnostics(shell, frameCost);
  EXPECT_EQ(EditorShellTestAccess::ResourceDiagnosticsFrame(shell), 1u);
  EditorShellTestAccess::MaybeLogResourceDiagnostics(shell, frameCost);
  EXPECT_EQ(EditorShellTestAccess::ResourceDiagnosticsFrame(shell), 2u);
  for (int frame = 3; frame <= 60; ++frame) {
    EditorShellTestAccess::MaybeLogResourceDiagnostics(shell, frameCost);
  }
  EXPECT_EQ(EditorShellTestAccess::ResourceDiagnosticsFrame(shell), 60u);
  unsetenv("DONNER_EDITOR_RESOURCE_LOG");

  const std::filesystem::path telemetryPath = TempPathForTest("frame_miss.jsonl");
  std::filesystem::remove(telemetryPath);
  setenv("DONNER_EDITOR_FRAME_MISS_LOG", telemetryPath.string().c_str(), /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_FALSE(std::filesystem::exists(telemetryPath));

  EditorShellTestAccess::NoteFrameDelta(shell, 25.0f);
  setenv("DONNER_EDITOR_FRAME_MISS_LOG", "false", /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_FALSE(std::filesystem::exists(telemetryPath));

  setenv("DONNER_EDITOR_FRAME_MISS_LOG", telemetryPath.string().c_str(), /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_NE(ReadTextFile(telemetryPath).find("frame_budget_miss"), std::string::npos);

  for (std::string_view stderrTarget : {"", "1", "true", "stderr"}) {
    setenv("DONNER_EDITOR_FRAME_MISS_LOG", std::string(stderrTarget).c_str(), /*overwrite=*/1);
    EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
    EXPECT_FALSE(EditorShellTestAccess::FrameMissTelemetryWriteErrorLogged(shell));
  }

  setenv("DONNER_EDITOR_FRAME_MISS_LOG", "0", /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_FALSE(EditorShellTestAccess::FrameMissTelemetryWriteErrorLogged(shell));

  unsetenv("DONNER_EDITOR_FRAME_MISS_LOG");
  setenv("DONNER_EDITOR_RESOURCE_LOG", "1", /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_FALSE(EditorShellTestAccess::FrameMissTelemetryWriteErrorLogged(shell));
  unsetenv("DONNER_EDITOR_RESOURCE_LOG");

  const std::filesystem::path badTelemetryPath =
      TempPathForTest("missing_directory/frame_miss.jsonl");
  setenv("DONNER_EDITOR_FRAME_MISS_LOG", badTelemetryPath.string().c_str(), /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_TRUE(EditorShellTestAccess::FrameMissTelemetryWriteErrorLogged(shell));
  unsetenv("DONNER_EDITOR_FRAME_MISS_LOG");
}

TEST(EditorShellTest, SourceFocusAndStyleDecorationsTrackSelectionAndDirtySource) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EXPECT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).hasFocusPartition());

  EXPECT_TRUE(WaitForStyleSourceDecorations(shell));
  EXPECT_GT(EditorShellTestAccess::StyleSourceContributionCount(shell), 0u);
  EXPECT_GT(EditorShellTestAccess::Source(shell).sourceStyleDecorations().size(), 0u);

  const std::size_t contributionCount = EditorShellTestAccess::StyleSourceContributionCount(shell);
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_EQ(EditorShellTestAccess::StyleSourceContributionCount(shell), contributionCount);

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setSelection(Coordinates(0, 0), Coordinates(0, 0));
  source.insertText(" ");
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_FALSE(EditorShellTestAccess::StyleSourceDecorationsValid(shell));
  EXPECT_TRUE(source.sourceStyleDecorations().empty());
}

TEST(EditorShellTest, SourceStyleAnnotationAdoptionDoesNotWaitForDocumentWriter) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& document = EditorShellTestAccess::App(shell).document().document();
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  EditorShellTestAccess::StageReadyStyleAnnotationsForCurrentSource(shell);

  std::promise<void> acquired;
  std::promise<void> release;
  auto released = release.get_future();
  bool writerDeadlineExpired = false;
  std::thread writer([&] {
    auto access = document.writeAccess();
    acquired.set_value();
    writerDeadlineExpired = released.wait_for(std::chrono::seconds(2)) != std::future_status::ready;
  });
  acquired.get_future().wait();
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  const bool adoptedBeforeRelease = EditorShellTestAccess::StyleSourceDecorationsValid(shell);
  release.set_value();
  writer.join();

  EXPECT_THAT(writerDeadlineExpired, testing::IsFalse())
      << "source annotation adoption blocked behind the document writer";
  EXPECT_THAT(adoptedBeforeRelease, testing::IsFalse());
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_THAT(EditorShellTestAccess::StyleSourceDecorationsValid(shell), testing::IsTrue())
      << "the ready annotation result must survive deferral";
}

TEST(EditorShellTest, StaleTransformAnnotationResultKeepsRefreshPending) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const std::uint64_t revision = app.document().nonTransformRevision();
  EditorShellTestAccess::StageReadyStyleAnnotationsForCurrentSource(shell);
  const std::uint64_t sourceVersion = app.document().document().sourceVersion();
  app.applyMutation(
      EditorCommand::SetTransformCommand(*target, Transform2d::Translate(Vector2d(1, 0))));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());
  EXPECT_THAT(app.document().nonTransformRevision(), testing::Eq(revision));
  const auto writeback =
      app.document().document().setElementAttribute(*target, "transform", "translate(1)");
  ASSERT_THAT(writeback.applied, testing::IsTrue());
  EXPECT_THAT(app.document().document().sourceVersion(), testing::Gt(sourceVersion));
  EXPECT_THAT(app.document().nonTransformRevision(), testing::Eq(revision));
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setText(internal::CanonicalizeForTextEditor(app.document().document().source()));
  source.resetTextChanged();
  source.beginSourceStyleDecorationRefresh(app.document().documentGeneration(), revision);
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_THAT(source.setSourceStyleDecorations({}), testing::IsTrue())
      << "Discarding only an obsolete transform-source result must keep the refresh pending";

  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "id", "changed-target"));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());
  EXPECT_THAT(app.document().nonTransformRevision(), testing::Gt(revision));
}

TEST(EditorShellTest, SourceStyleDecorationsDiscardReplacedDocumentResult) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_TRUE(WaitForStyleSourceDecorations(shell));
  ASSERT_GT(EditorShellTestAccess::StyleSourceContributionCount(shell), 0u);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).document().loadFromString(kStyledSvg));
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setText(internal::CanonicalizeForTextEditor(kStyledSvg));
  source.resetTextChanged();
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_FALSE(EditorShellTestAccess::StyleSourceDecorationsValid(shell));
  EXPECT_TRUE(source.sourceStyleDecorations().empty());

  constexpr std::string_view kReplacementSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg">
  <g id="replacement"/>
</svg>
)svg";
  ASSERT_TRUE(EditorShellTestAccess::App(shell).document().loadFromString(kReplacementSvg));
  source.setText(internal::CanonicalizeForTextEditor(kReplacementSvg));
  source.resetTextChanged();

  ASSERT_TRUE(WaitForStyleSourceDecorations(shell));
  EXPECT_EQ(EditorShellTestAccess::StyleSourceDecorationDocumentGeneration(shell),
            EditorShellTestAccess::App(shell).document().documentGeneration());
  EXPECT_EQ(EditorShellTestAccess::StyleSourceContributionCount(shell), 0u);
  EXPECT_TRUE(source.sourceStyleDecorations().empty());
}

TEST(EditorShellTest, ValidStyleSourceEditRequestsCanvasRenderWithoutCanvasClick) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_THAT(shell.valid(), testing::Eq(true));

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.resetTextChanged();
  const std::size_t declarationOffset = source.getText().find("fill: red");
  ASSERT_THAT(declarationOffset, testing::Ne(std::string::npos));
  const std::size_t colorOffset = declarationOffset + 6u;
  source.setSelection(source.getCoordinatesAtByteOffset(colorOffset),
                      source.getCoordinatesAtByteOffset(colorOffset + 3u));
  source.insertText("blue");
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  const std::uint64_t versionBefore =
      EditorShellTestAccess::App(shell).document().currentFrameVersion();

  window.beginFrame();
  ImGuiIO& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f, /*paneHeight=*/180.0f,
                                          /*paneWidth=*/260.0f, io.Fonts->Fonts[0]);
  window.endFrame();

  EXPECT_THAT(EditorShellTestAccess::App(shell).document().currentFrameVersion(),
              testing::Gt(versionBefore));
  const auto target =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  EXPECT_THAT(target->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer(
                  svg::PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF))))));
  EXPECT_THAT(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell), testing::Eq(true));

  RunShellFrame(window, shell);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::DisplayedDocVersion(shell),
              testing::Eq(EditorShellTestAccess::App(shell).document().currentFrameVersion()));
}

TEST(EditorShellTest, DrawsInheritedCssVariableAndPaintServerRopesInSourcePane) {
  constexpr std::string_view svg =
      R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 80">
<defs><linearGradient id="spectrum"><stop stop-color="gold"/></linearGradient></defs>
<g style="--Ink: indigo">
  <rect id="tile" width="70" height="70"
        fill="url(#spectrum)" stroke="var(--Ink)"/>
</g>
</svg>)SVG";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(svg, "reference-ropes.svg"));
  ASSERT_TRUE(shell.valid());
  auto& app = EditorShellTestAccess::App(shell);
  const auto tile = app.document().document().querySelector("#tile");
  ASSERT_THAT(tile, testing::Optional(testing::_));
  std::ignore = tile->getComputedStyle();
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  app.setSelection(*tile);
  EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell);
  window.beginFrame();
  auto& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 440.0f, 600.0f, io.Fonts->Fonts[0]);
  window.endFrame();
  const auto& ropes = EditorShellTestAccess::Source(shell).lastSourceRopeCost();
  EXPECT_EQ(ropes.candidateCount, 2);
  EXPECT_EQ(ropes.drawnCount, 2);
}

TEST(EditorShellTest, UseIsolationKeepsTheDefinitionAndBacklinkRopesInSourceFocus) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <g id="shared"><rect id="inside" width="30" height="30"/></g>
      </defs>
      <use id="first" x="10" y="20" href="#shared"/>
      <use id="second" x="100" y="20" href="#shared"/>
    </svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  const auto first = app.document().document().querySelector("#first");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*first));
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell);
  window.beginFrame();
  auto& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 440.0f, 600.0f, io.Fonts->Fonts[0]);
  window.endFrame();

  const auto& text = EditorShellTestAccess::Source(shell);
  EXPECT_TRUE(text.hasFocusPartition());
  EXPECT_GE(text.lastSourceRopeCost().candidateCount, 2);
  EXPECT_GE(text.lastSourceRopeCost().drawnCount, 2);
}

TEST(EditorShellTest, TypingStylesheetColorKeepsSourceFocusAndReferenceRopes) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_THAT(shell.valid(), testing::Eq(true));

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.resetTextChanged();
  const std::size_t declarationOffset = source.getText().find("fill: red");
  ASSERT_THAT(declarationOffset, testing::Ne(std::string::npos));
  const std::size_t colorOffset = declarationOffset + 6u;
  source.setCursorPosition(source.getCoordinatesAtByteOffset(colorOffset));
  std::optional<StyleFocus> styleFocus =
      EditorShellTestAccess::StyleFocusAtSourceOffset(shell, colorOffset);
  ASSERT_THAT(styleFocus, testing::Optional(testing::_));
  ASSERT_THAT(styleFocus->partition.referenceLinks.empty(), testing::Eq(false));
  EditorShellTestAccess::ApplyStyleFocus(shell, std::move(*styleFocus));
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  ASSERT_THAT(source.hasFocusPartition(), testing::Eq(true));

  source.setSelection(source.getCoordinatesAtByteOffset(colorOffset),
                      source.getCoordinatesAtByteOffset(colorOffset + 3u));
  for (const char ch : std::string_view("blue")) {
    source.insertText(std::string(1, ch));
    window.beginFrame();
    ImGuiIO& io = ImGui::GetIO();
    if (!io.Fonts->IsBuilt()) {
      io.Fonts->Build();
    }
    EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f,
                                            /*paneHeight=*/180.0f, /*paneWidth=*/260.0f,
                                            io.Fonts->Fonts[0]);
    window.endFrame();
    RunShellFrame(window, shell);
  }

  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::DisplayedDocVersion(shell),
              testing::Eq(EditorShellTestAccess::App(shell).document().currentFrameVersion()));
  EXPECT_THAT(source.getText(), testing::HasSubstr("fill: blue"));
  EXPECT_THAT(std::string(EditorShellTestAccess::App(shell).document().document().source()),
              testing::HasSubstr("fill: blue"));
  const std::optional<svg::SVGElement> targetAfter =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_THAT(targetAfter, testing::Optional(testing::_));
  EXPECT_THAT(targetAfter->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer(
                  svg::PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))))));
  EXPECT_THAT(source.hasFocusPartition(), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::SourceFocusOriginatedInStyle(shell), testing::Eq(true));
  EXPECT_THAT(source.isTextChanged(), testing::Eq(false));
  EXPECT_THAT(EditorShellTestAccess::App(shell).document().hasPendingMutations(),
              testing::Eq(false));
  const std::size_t cursorOffset = source.getByteOffsetAtCoordinates(source.getCursorPosition());
  EXPECT_THAT(cursorOffset,
              testing::AllOf(testing::Ge(colorOffset), testing::Le(colorOffset + 4u)));
  EXPECT_THAT(EditorShellTestAccess::StyleFocusAtSourceOffset(shell, cursorOffset),
              testing::Optional(testing::_));
  const std::optional<StyleFocus> focusAfter =
      EditorShellTestAccess::StyleFocusAtSourceCursor(shell);
  ASSERT_THAT(focusAfter, testing::Optional(testing::_));
  EXPECT_THAT(focusAfter->partition.referenceLinks.empty(), testing::Eq(false));
}

TEST(EditorShellTest, SelectedSplashStylesheetEditPresentsWithoutCanvasClick) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  const EditorSample* splash = FindEditorSample("donner-splash");
  ASSERT_NE(splash, nullptr);
  std::string sourceText(splash->source);
  const std::size_t ruleOffset = sourceText.find(".cls-5 {");
  ASSERT_NE(ruleOffset, std::string::npos);
  const std::size_t originalColorOffset = sourceText.find("url(#linear-gradient)", ruleOffset);
  ASSERT_NE(originalColorOffset, std::string::npos);
  sourceText.replace(originalColorOffset, std::string_view("url(#linear-gradient)").size(), "red");

  EditorShell shell(window, OptionsWithSource(sourceText, "donner_splash.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> letter =
      app.document().document().querySelector("#Donner_D");
  ASSERT_THAT(letter, testing::Optional(testing::_));
  app.setSelection(*letter);

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.resetTextChanged();
  const std::size_t declarationOffset = source.getText().find("fill: red", ruleOffset);
  ASSERT_NE(declarationOffset, std::string::npos);
  const std::size_t colorOffset = declarationOffset + 6u;
  source.setCursorPosition(source.getCoordinatesAtByteOffset(colorOffset));
  std::optional<StyleFocus> styleFocus =
      EditorShellTestAccess::StyleFocusAtSourceOffset(shell, colorOffset);
  ASSERT_THAT(styleFocus, testing::Optional(testing::_));
  EditorShellTestAccess::ApplyStyleFocus(shell, std::move(*styleFocus));
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  source.setSelection(source.getCoordinatesAtByteOffset(colorOffset),
                      source.getCoordinatesAtByteOffset(colorOffset + 3u));
  source.insertText("green");
  const std::uint64_t before = app.document().currentFrameVersion();

  window.beginFrame();
  ImGuiIO& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f, /*paneHeight=*/180.0f,
                                          /*paneWidth=*/260.0f, io.Fonts->Fonts[0]);
  window.endFrame();
  EXPECT_GT(app.document().currentFrameVersion(), before);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (EditorShellTestAccess::DisplayedDocVersion(shell) == app.document().currentFrameVersion()) {
      break;
    }
    ASSERT_TRUE(
        shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline()));
  }
  EXPECT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell),
            app.document().currentFrameVersion());
  const std::optional<svg::SVGElement> updatedLetter =
      app.document().document().querySelector("#Donner_D");
  ASSERT_THAT(updatedLetter, testing::Optional(testing::_));
  EXPECT_THAT(updatedLetter->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer(
                  svg::PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));
}

TEST(EditorShellTest, StyleFocusCursorAndPartitionGuards) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());

  const std::string sourceText = EditorShellTestAccess::Source(shell).getText();
  const std::size_t fillOffset = sourceText.find("fill");
  ASSERT_NE(fillOffset, std::string::npos);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setCursorPosition(source.getCoordinatesAtByteOffset(fillOffset));

  std::optional<StyleFocus> cursorFocus = EditorShellTestAccess::StyleFocusAtSourceCursor(shell);
  ASSERT_TRUE(cursorFocus.has_value());
  EXPECT_FALSE(cursorFocus->impactedElements.empty());

  EXPECT_FALSE(EditorShellTestAccess::StyleFocusAtSourceOffset(shell, 1).has_value());

  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  EditorShellTestAccess::ApplySourcePartition(
      shell, FocusPartition{
                 .fullColor = {{.startLine = 1, .endLine = 2}},
                 .referenceColor = {{.startLine = 2, .endLine = 3}},
                 .dimmed = {{.startLine = 0, .endLine = 1}},
                 .hidden = {{.startLine = 3, .endLine = 4}},
             });
  EXPECT_TRUE(source.hasFocusPartition());

  source.insertText(" ");
  EXPECT_FALSE(EditorShellTestAccess::StyleFocusAtSourceCursor(shell).has_value());
}

TEST(EditorShellTest, RenderContextMenuOpenStoresPointAndHitElement) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: End the first shell before reusing its window and render device.
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
    ASSERT_TRUE(shell.valid());

    EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(12.0, 14.0));

    EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuOpenRequested(shell));
    ASSERT_TRUE(EditorShellTestAccess::RenderContextMenuDocumentPoint(shell).has_value());
    EXPECT_EQ(*EditorShellTestAccess::RenderContextMenuDocumentPoint(shell), Vector2d(12.0, 14.0));
    EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
  ASSERT_TRUE(invalidShell.valid());
  EditorShellTestAccess::OpenRenderPaneContextMenu(invalidShell, Vector2d(1.0, 1.0));
  EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuOpenRequested(invalidShell));
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuHasHitElement(invalidShell));
}

TEST(EditorShellTest, TouchLayoutDoublesTheContextMenuStrokeTolerance) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <line x1="10" y1="50" x2="90" y2="50" stroke="black" stroke-width="1"/>
</svg>)svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 6);
  ASSERT_TRUE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());

  const double pixel = 1.0 / shell.viewportForReadback().pixelsPerDocUnit();
  EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(50, 50.5 + 3.8 * pixel));
  EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));
  EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(50, 50.5 + 4.2 * pixel));
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));
}

TEST(EditorShellTest, RenderContextMenuRendersHitEmptyAndNoDocumentStates) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
    ASSERT_TRUE(shell.valid());
    EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(12.0, 14.0));
    RenderContextMenuFrame(window, shell);
    EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuOpenRequested(shell));
    EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));

    EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(400.0, 300.0));
    RenderContextMenuFrame(window, shell);
    EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuOpenRequested(shell));
    EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
  ASSERT_TRUE(invalidShell.valid());
  EditorShellTestAccess::OpenRenderPaneContextMenu(invalidShell, Vector2d(1.0, 1.0));
  RenderContextMenuFrame(window, invalidShell);
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuOpenRequested(invalidShell));
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuHasHitElement(invalidShell));
}

TEST(EditorShellTest, DocumentSpaceReplayInputSelectsHitElementAndHandlesGuards) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  {
    EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
    ASSERT_TRUE(invalidShell.valid());
    invalidShell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
        .documentPoint = Vector2d(12.0, 14.0),
        .hitElementId = std::string("target"),
    });
    EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(invalidShell);
    EXPECT_TRUE(EditorShellTestAccess::App(invalidShell).selectedElements().empty());
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  EXPECT_TRUE(EditorShellTestAccess::App(shell).selectedElements().empty());

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 14.0),
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 14.0),
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 30.0),
      .hitElementId = std::string(),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
}

TEST(EditorShellTest, DocumentSpaceReplayInputRoutesSelectPressAndRelease) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 14.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(24.0, 22.0),
      .leftMouseDown = true,
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 14.0),
      .leftMouseReleased = true,
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
}

void RunFullDesktopFrameLoopPresentsShapeDragBeforeMouseUp(double contentScale) {
  gui::EditorWindow window(TestWindowOptions(
      {
          .title = "Donner full desktop drag regression",
          .initialWidth = 1200,
          .initialHeight = 800,
      },
      contentScale));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(1200, 800), contentScale);

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  std::optional<svg::SVGElement> target =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_THAT(target, ::testing::Optional(::testing::_));
  // INVARIANT: Prime the selected-layer cache before measuring pointer rebasing. The test
  // must isolate presentation of promoted pixels from worker capture timing.
  EditorShellTestAccess::App(shell).setSelection(*target);
  const auto runFrameWithMouse = [&](const ImVec2& mouse, bool mouseDown) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(mouse.x, mouse.y);
    io.AddMouseButtonEvent(0, mouseDown);
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
  };
  const tests::HangGuard prewarmGuard;
  for (int frame = 0; prewarmGuard.active(); ++frame) {
    runFrameWithMouse(ImVec2(-20.0f, -20.0f), /*mouseDown=*/false);
    if (!EditorShellTestAccess::RendererBusy(shell) && frame >= 2) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_THAT(shell.layerInspectorStatusForReadback().displayedDragPreview,
              ::testing::Optional(::testing::_))
      << "The drag assertion requires a promoted selected-layer cache";

  const auto screenPoint = [&](const Vector2d& documentPoint) {
    const Vector2d screen = shell.viewportForReadback().documentToScreen(documentPoint);
    return ImVec2(static_cast<float>(screen.x), static_cast<float>(screen.y));
  };
  runFrameWithMouse(screenPoint(Vector2d(20.0, 20.0)), /*mouseDown=*/false);
  runFrameWithMouse(screenPoint(Vector2d(20.0, 20.0)), /*mouseDown=*/true);
  runFrameWithMouse(screenPoint(Vector2d(25.0, 23.0)), /*mouseDown=*/true);
  runFrameWithMouse(screenPoint(Vector2d(35.0, 28.0)), /*mouseDown=*/true);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value())
      << "pendingClick=" << EditorShellTestAccess::HasPendingClick(shell)
      << " rendererBusy=" << EditorShellTestAccess::RendererBusy(shell);
  ASSERT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
  EXPECT_THAT(EditorShellTestAccess::SelectionChromePathCount(shell), ::testing::Gt(0u))
      << "The held drag must present the selected path alongside its bounds.";
  const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
  ASSERT_TRUE(status.activeDragPreview.has_value())
      << "The full desktop frame loop must retain a live drag preview";
  EXPECT_EQ(status.activeDragPreview->translation, Vector2d(15.0, 8.0));
  ASSERT_TRUE(status.displayedDragPreview.has_value())
      << "A promoted drag tile must retain the worker epoch its pixels represent";
  constexpr Vector2d kTargetProbePoint(10.0, 12.0);
  const Vector2d expectedLiveProbe =
      status.activeDragPreview->documentFromCachedDocument.transformPosition(kTargetProbePoint);
  const bool hasLiveDragTile =
      std::ranges::any_of(status.tiles, [&](const LayerInspectorStatusReadback::Tile& tile) {
        if (!tile.isDragTarget) {
          return false;
        }
        const Vector2d presentedProbe =
            tile.presentedDocumentFromCachedDocument.transformPosition(kTargetProbePoint);
        return std::abs(presentedProbe.x - expectedLiveProbe.x) < 1e-6 &&
               std::abs(presentedProbe.y - expectedLiveProbe.y) < 1e-6;
      });
  std::ostringstream tileDiagnostics;
  for (const LayerInspectorStatusReadback::Tile& tile : status.tiles) {
    tileDiagnostics << "\n  id=" << tile.id << " dragTarget=" << tile.isDragTarget
                    << " cachedTranslation=(" << tile.documentFromCachedDocument.data[4] << ", "
                    << tile.documentFromCachedDocument.data[5] << ") presentedTranslation=("
                    << tile.presentedDocumentFromCachedDocument.data[4] << ", "
                    << tile.presentedDocumentFromCachedDocument.data[5] << ")";
  }
  EXPECT_TRUE(hasLiveDragTile)
      << "At least one cached shape tile must rebase its represented worker epoch onto the live "
         "drag transform before mouse-up; tiles:"
      << tileDiagnostics.str();

  runFrameWithMouse(screenPoint(Vector2d(35.0, 28.0)), /*mouseDown=*/false);
}

TEST(EditorShellTest, FullDesktopFrameLoopPresentsShapeDragBeforeMouseUp) {
  RunFullDesktopFrameLoopPresentsShapeDragBeforeMouseUp(kTestContentScale);
}

// INVARIANT: Keep a 1x smoke cross-section so the forced 2x suite cannot hide 1x startup,
// held-drag presentation, and pane or overlay failures.
TEST(EditorShell1xSmokeTest, HiddenWindowShellConstructsAndRunsFrames) {
  RunHiddenWindowShellConstructsAndRunsFrames(/*contentScale=*/1.0);
}

TEST(EditorShell1xSmokeTest, FullDesktopFrameLoopPresentsShapeDragBeforeMouseUp) {
  RunFullDesktopFrameLoopPresentsShapeDragBeforeMouseUp(/*contentScale=*/1.0);
}

TEST(EditorShell1xSmokeTest, FullFrameSmokeCoversPanelSourceAndContextMenuStates) {
  RunFullFrameSmokeCoversPanelSourceAndContextMenuStates(/*contentScale=*/1.0);
}

}  // namespace donner::editor
