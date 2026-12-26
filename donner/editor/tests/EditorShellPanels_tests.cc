#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/tests/EditorShellTestFixture.h"

namespace donner::editor {

TEST(EditorShellTest, GlobalShortcutsDeleteUndoRedoAndReorderSelection) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kStackedSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <rect id="back" x="0" y="0" width="10" height="10"/>
  <rect id="middle" x="20" y="0" width="10" height="10"/>
  <rect id="front" x="40" y="0" width="10" height="10"/>
</svg>
)svg";
  EditorShell shell(window, OptionsWithSource(kStackedSvg, "stacked.svg"));
  ASSERT_TRUE(shell.valid());

  auto middle = EditorShellTestAccess::App(shell).document().document().querySelector("#middle");
  ASSERT_TRUE(middle.has_value());
  EditorShellTestAccess::App(shell).setSelection(*middle);

  const std::string beforeForward(EditorShellTestAccess::App(shell).document().document().source());
  DriveGlobalShortcut(shell, {ImGuiKey_RightBracket}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  const std::string afterForward(EditorShellTestAccess::App(shell).document().document().source());
  EXPECT_NE(afterForward, beforeForward);

  DriveGlobalShortcut(shell, {ImGuiKey_LeftBracket}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  const std::string afterBackward(EditorShellTestAccess::App(shell).document().document().source());
  EXPECT_NE(afterBackward, afterForward);

  DriveGlobalShortcut(shell, {ImGuiKey_RightBracket}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_LeftBracket}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));

  middle = EditorShellTestAccess::App(shell).document().document().querySelector("#middle");
  ASSERT_TRUE(middle.has_value());
  EditorShellTestAccess::App(shell).setSelection(*middle);
  DriveGlobalShortcut(shell, {ImGuiKey_Delete});
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#middle"));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().document().querySelector("#middle"));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#middle"));

  middle = EditorShellTestAccess::App(shell).document().document().querySelector("#front");
  ASSERT_TRUE(middle.has_value());
  EditorShellTestAccess::App(shell).setSelection(*middle);
  DriveGlobalShortcut(shell, {ImGuiKey_Backspace});
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#front"));
}

TEST(EditorShellTest, MenuActionsRouteCanvasClipboardHistorySelectionAndViewState) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  MenuBarActions actions;
  actions.copy = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  ASSERT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_NE(EditorShellTestAccess::ShapeClipboardText(shell).find("target"), std::string::npos);

  actions = MenuBarActions{};
  actions.cut = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));

  actions = MenuBarActions{};
  actions.undo = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));

  actions = MenuBarActions{};
  actions.redo = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));

  actions = MenuBarActions{};
  actions.revertFile = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));

  actions = MenuBarActions{};
  actions.paste = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted"));

  actions = MenuBarActions{};
  actions.pasteInFront = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted2"));

  actions = MenuBarActions{};
  actions.selectAllCanvas = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_GT(EditorShellTestAccess::App(shell).selectedElements().size(), 1u);

  actions = MenuBarActions{};
  actions.deselectAllCanvas = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_FALSE(EditorShellTestAccess::App(shell).hasSelection());

  actions = MenuBarActions{};
  actions.selectAll = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getSelectedText(),
            EditorShellTestAccess::Source(shell).getText());

  actions = MenuBarActions{};
  actions.deselectAll = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).getSelectedText().empty());

  auto label = EditorShellTestAccess::App(shell).document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  EditorShellTestAccess::App(shell).setSelection(*label);
  actions = MenuBarActions{};
  actions.convertTextToOutlines = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(
      EditorShellTestAccess::App(shell).document().document().querySelector("#label_outlines"));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  const bool sourceFocusBefore = EditorShellTestAccess::SourceFocusMode(shell);
  const bool compositorDebugBefore = EditorShellTestAccess::ShowCompositorDebugPanel(shell);
  const PerfOverlayMode perfOverlayBefore = EditorShellTestAccess::GetPerfOverlayMode(shell);
  ASSERT_EQ(perfOverlayBefore, PerfOverlayMode::Off);

  actions = MenuBarActions{};
  actions.zoomIn = true;
  actions.zoomOut = true;
  actions.actualSize = true;
  actions.toggleSourceFocusMode = true;
  actions.toggleCompositorDebugPanel = true;
  actions.setPerfOverlayMode = true;
  actions.perfOverlayMode = PerfOverlayMode::FullGraph;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);

  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
  EXPECT_NE(EditorShellTestAccess::SourceFocusMode(shell), sourceFocusBefore);
  EXPECT_NE(EditorShellTestAccess::ShowCompositorDebugPanel(shell), compositorDebugBefore);
  EXPECT_EQ(EditorShellTestAccess::GetPerfOverlayMode(shell), PerfOverlayMode::FullGraph);
}

TEST(EditorShellTest, SourceFocusedMenuUndoAndRedoKeepDocumentHistoryUntouched) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  TextEditor& source = EditorShellTestAccess::Source(shell);
  const std::string original = source.getText();
  source.setSelection(Coordinates(0, 0), Coordinates(0, 0));
  source.insertText(" ");
  ASSERT_NE(source.getText(), original);
  ASSERT_TRUE(source.canUndo());

  MenuBarActions actions;
  actions.undo = true;
  EditorShellTestAccess::ApplyMenuHistoryActions(shell, actions, /*sourcePaneFocused=*/true);
  EXPECT_EQ(source.getText(), original);
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 0u);

  actions = MenuBarActions{};
  actions.redo = true;
  EditorShellTestAccess::ApplyMenuHistoryActions(shell, actions, /*sourcePaneFocused=*/true);
  EXPECT_NE(source.getText(), original);
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 0u);
}

TEST(EditorShellTest, MenuActionsRouteDialogAndExportRequestsWithoutCurrentPath) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShellOptions options;
  options.initialSource = std::string(kInitialSvg);
  EditorShell shell(window, std::move(options));
  ASSERT_TRUE(shell.valid());

  MenuBarActions actions;
  actions.openAbout = true;
  actions.openFile = true;
  actions.saveFile = true;
  actions.saveFileAs = true;
  actions.exportViewportSvg = true;
  actions.exportViewportSvgWithOverlay = true;
  actions.quit = true;
  actions.undo = true;
  actions.redo = true;

  EditorShellTestAccess::ApplyMenuActions(shell, actions);

  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExportOverlay(shell));
  EXPECT_TRUE(shell.valid());
}

TEST(EditorShellTest, ShapeClipboardCopyCutAndPasteUseCanvasSelection) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  EXPECT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_NE(EditorShellTestAccess::ShapeClipboardText(shell).find("target"), std::string::npos);

  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("target_pasted"),
            std::string_view::npos);

  auto pasted =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted");
  ASSERT_TRUE(pasted.has_value());
  EditorShellTestAccess::App(shell).setSelection(*pasted);
  EditorShellTestAccess::CutSelectedShapesToClipboard(shell);
  EXPECT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source().find("target_pasted"),
            std::string_view::npos);

  EditorShellTestAccess::ClearShapeClipboard(shell);
  const std::string_view sourceBeforeNullClipboardPaste =
      EditorShellTestAccess::App(shell).document().document().source();
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  EXPECT_FALSE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/true);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(),
            sourceBeforeNullClipboardPaste);
}

TEST(EditorShellTest, ShapeClipboardRejectsMalformedAndPastesIntoSelectedGroup) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kGroupedSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <g id="group"><circle id="inside" cx="12" cy="12" r="4"/></g>
  <rect id="target" x="10" y="12" width="40" height="24" fill="#3366cc"/>
</svg>
)svg";
  EditorShell shell(window, OptionsWithSource(kGroupedSvg, "grouped.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  EditorShellTestAccess::SetShapeClipboardText(shell, "<rect");
  const std::string_view sourceBeforeMalformedPaste =
      EditorShellTestAccess::App(shell).document().document().source();
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(),
            sourceBeforeMalformedPaste);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  auto group = EditorShellTestAccess::App(shell).document().document().querySelector("#group");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(group.has_value());

  EditorShellTestAccess::App(shell).setSelection(*target);
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  ASSERT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));

  EditorShellTestAccess::App(shell).setSelection(*group);
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  const std::string_view source = EditorShellTestAccess::App(shell).document().document().source();
  const std::size_t groupOffset = source.find(R"(id="group")");
  const std::size_t pastedOffset = source.find(R"(id="target_pasted")");
  const std::size_t groupCloseOffset = source.find("</g>");
  ASSERT_NE(groupOffset, std::string_view::npos);
  ASSERT_NE(pastedOffset, std::string_view::npos);
  ASSERT_NE(groupCloseOffset, std::string_view::npos);
  EXPECT_GT(pastedOffset, groupOffset);
  EXPECT_LT(pastedOffset, groupCloseOffset);
}

TEST(EditorShellTest, SamplePickerAppearsBeforeGeneratingThumbnailsAcrossFrames) {
  // INVARIANT: Make all cards visible before counting every thumbnail; hidden slots are lazy.
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner complete sample picker test",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  const std::size_t sampleCount = GetEditorSampleCatalog().size();
  ASSERT_GT(sampleCount, 0u);

  // INVARIANT: Submitting the first picker frame alone must not rasterize previews. Startup
  // must show the carousel before sample raster work can delay it.
  EditorShellTestAccess::CaptureSampleThumbnailPixelsForTesting(shell);
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailCursor(shell), 0u);

  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  ASSERT_EQ(EditorShellTestAccess::VisibleSamplePreviewCount(shell), sampleCount);
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailCursor(shell), 0u);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), 0u);

  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), 0u);

  // INVARIANT: A real picker frame must schedule the first preview. Once visibility is known,
  // redrawing the whole window while waiting competes with the worker for GPU time.
  ASSERT_TRUE(tests::WaitUntil([&] {
    shell.prepareFrame();
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
    return EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell) > 0u;
  }));

  std::size_t previousGeneratedCount = EditorShellTestAccess::SampleThumbnailGeneratedCount(shell);
  ASSERT_LE(previousGeneratedCount, 1u);
  const bool allGenerated = tests::WaitUntil([&] {
    EditorShellTestAccess::PumpPickerPreviews(window, shell);
    const auto count = EditorShellTestAccess::SampleThumbnailGeneratedCount(shell);
    EXPECT_LE(count, previousGeneratedCount + 1u)
        << "Only one bounded worker slot may publish a thumbnail at a time";
    previousGeneratedCount = count;
    return count == sampleCount;
  });
  const SampleThumbnailRenderStats thumbnailStats =
      EditorShellTestAccess::SampleThumbnailStats(shell);
  ASSERT_THAT(allGenerated, testing::IsTrue())
      << "Generated " << previousGeneratedCount << " of " << sampleCount
      << " previews; stats=" << testing::PrintToString(thumbnailStats)
      << ", admission=" << window.presentationAdmissionSequence()
      << ", completedAdmission=" << window.completedPresentationAdmissionSequence()
      << ", previewAdmission="
      << testing::PrintToString(EditorShellTestAccess::SampleThumbnailPresentationAdmission(shell))
      << ", registrationsPending="
      << testing::PrintToString(EditorShellTestAccess::SampleThumbnailRegistrationsPending(shell))
      << ", registrationsFailed="
      << testing::PrintToString(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell));

  EXPECT_THAT(EditorShellTestAccess::ShowSamplePicker(shell), testing::IsTrue());
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailSlotCount(shell), sampleCount);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailCursor(shell), sampleCount);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), sampleCount);

  // INVARIANT: Count differences at the identity threshold. Every pair must differ visibly.
  auto signalParams = tests::PixelmatchIdentityParams();
  signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  std::vector<svg::RendererBitmap> capturedThumbnails;
  capturedThumbnails.reserve(sampleCount);
  for (std::size_t index = 0; index < sampleCount; ++index) {
    std::optional<svg::RendererBitmap> bitmap =
        EditorShellTestAccess::SampleThumbnailBitmap(shell, index);
    ASSERT_THAT(bitmap, testing::Optional(testing::_))
        << "Missing catalog thumbnail at index " << index;
    ASSERT_THAT(bitmap->empty(), testing::IsFalse())
        << "Empty catalog thumbnail at index " << index;
    capturedThumbnails.push_back(std::move(*bitmap));
    for (std::size_t other = 0; other < index; ++other) {
      int changedPixels = -1;
      tests::CompareBitmapToBitmap(capturedThumbnails.back(), capturedThumbnails[other],
                                   std::format("picker_{}_{}", index, other), signalParams,
                                   &changedPixels);
      EXPECT_GT(changedPixels, 0) << "Samples " << index << " and " << other
                                  << " reused the same preview pixels";
    }
  }

  shell.prepareFrame();
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailCursor(shell), sampleCount);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), sampleCount);
}

TEST(EditorShellTest, TerminalSampleThumbnailFailuresSettleTheVisibleCard) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());

  for (const SampleThumbnailRenderOutcome outcome :
       {SampleThumbnailRenderOutcome::ParseError,
        SampleThumbnailRenderOutcome::RendererUnavailable}) {
    SCOPED_TRACE(testing::PrintToString(outcome));
    EditorShell shell(window, OptionsWithSource(kInitialSvg));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    EditorShellTestAccess::BeginSampleThumbnailResult(shell, 0u);
    EditorShellTestAccess::HandleSampleThumbnailResult(
        shell, SampleThumbnailRenderResult{
                   .kind = AuxiliaryPreviewKind::Sample, .key = 0u, .outcome = outcome});

    EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
                testing::ElementsAre(true, false, false, false, false, false));
    EXPECT_THAT(EditorShellTestAccess::SampleThumbnailLaneDrained(shell), testing::IsTrue());
  }
}

TEST(EditorShellTest, SampleThumbnailRecoveryRegistersOneCardPerFrame) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());

  std::shared_ptr<const svg::RendererTextureSnapshot> snapshot =
      EditorShellTestAccess::RenderProbeThumbnail(shell);
  ASSERT_THAT(snapshot, testing::NotNull());
  ImGuiRuntimeRenderer* original = CurrentImGuiRuntimeRenderer();
  ASSERT_THAT(original, testing::NotNull());
  struct RestoreUiRenderer {
    ImGuiRuntimeRenderer* original;
    ~RestoreUiRenderer() { original->install(); }
  } restore{original};

  original->uninstall();
  for (const std::size_t index : {0u, 1u}) {
    EditorShellTestAccess::BeginSampleThumbnailResult(shell, index);
    EditorShellTestAccess::HandleSampleThumbnailResult(
        shell, SampleThumbnailRenderResult{.kind = AuxiliaryPreviewKind::Sample,
                                           .key = index,
                                           .outcome = SampleThumbnailRenderOutcome::Rendered,
                                           .textureSnapshot = snapshot});
    const SamplePickerThumbnail refused =
        EditorShellTestAccess::SampleThumbnailForCard(shell, index);
    EXPECT_THAT(refused.texture, testing::Eq(ImTextureID{0}));
  }
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
              testing::ElementsAre(true, true, false, false, false, false));

  original->install();
  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), testing::Eq(1u))
      << "one picker frame may bind only one newly recovered card";
}

TEST(EditorShellTest, SampleThumbnailRegistrationRecoversAcrossUiRendererGenerations) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());

  std::shared_ptr<const svg::RendererTextureSnapshot> snapshot =
      EditorShellTestAccess::RenderProbeThumbnail(shell);
  ASSERT_THAT(snapshot, testing::NotNull());
  ImGuiRuntimeRenderer* original = CurrentImGuiRuntimeRenderer();
  ASSERT_THAT(original, testing::NotNull());
  struct RestoreUiRenderer {
    ImGuiRuntimeRenderer* original;
    ~RestoreUiRenderer() {
      if (ImGuiRuntimeRenderer* current = CurrentImGuiRuntimeRenderer();
          current != nullptr && current != original) {
        current->uninstall();
      }
      original->install();
    }
  } restore{original};

  EditorShellTestAccess::BeginSampleThumbnailResult(shell, 0u);
  EditorShellTestAccess::HandleSampleThumbnailResult(
      shell, SampleThumbnailRenderResult{.kind = AuxiliaryPreviewKind::Sample,
                                         .key = 0u,
                                         .outcome = SampleThumbnailRenderOutcome::Rendered,
                                         .textureSnapshot = snapshot});

  original->uninstall();
  const SamplePickerThumbnail refused = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  EXPECT_THAT(refused.texture, testing::Eq(ImTextureID{0}));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
              testing::ElementsAre(true, false, false, false, false, false));
  const SamplePickerThumbnail repeated = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  EXPECT_THAT(repeated.texture, testing::Eq(ImTextureID{0}));

  original->install();
  const SamplePickerThumbnail recovered = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  ASSERT_THAT(recovered.texture, testing::Ne(ImTextureID{0}));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
              testing::Each(false));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), testing::Eq(1u));
  EXPECT_THAT(
      original->registry().lookup(UiTextureId::FromImTextureId(recovered.texture)).hasResult(),
      testing::IsTrue());

  window.beginFrame();
  ImGui::GetForegroundDrawList()->AddImage(recovered.texture, ImVec2(8.0f, 8.0f),
                                           ImVec2(24.0f, 24.0f));
  window.endFrame();
  const std::size_t retainedBeforeReplacement = original->retainedTextureBackingCountForTest();

  original->uninstall();
  auto replacementRegistry = std::make_unique<UiTextureRegistry>(original->device());
  auto created = ImGuiRuntimeRenderer::Create(original->device(), *replacementRegistry,
                                              gpu::TextureFormat::RGBA8Unorm);
  ASSERT_THAT(created.hasError(), testing::IsFalse());
  std::unique_ptr<ImGuiRuntimeRenderer> replacement = std::move(created).result();
  replacement->install();
  const SamplePickerThumbnail replaced = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  ASSERT_THAT(replaced.texture, testing::Ne(ImTextureID{0}));
  EXPECT_THAT(
      replacementRegistry->lookup(UiTextureId::FromImTextureId(replaced.texture)).hasResult(),
      testing::IsTrue());
  EXPECT_THAT(original->retainedTextureBackingCountForTest(),
              testing::Eq(retainedBeforeReplacement + 1u))
      << "the captured renderer must own the retired backing after replacement";
  const std::size_t registrations = replacementRegistry->liveCount();
  const SamplePickerThumbnail retained = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  EXPECT_THAT(retained.texture, testing::Eq(replaced.texture));
  EXPECT_THAT(replacementRegistry->liveCount(), testing::Eq(registrations));
}

TEST(EditorShellTest, CancelledSampleThumbnailRemainsEligibleForRetry) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::BeginSampleThumbnailResult(shell, 0u);
  EditorShellTestAccess::HandleSampleThumbnailResult(
      shell, SampleThumbnailRenderResult{.kind = AuxiliaryPreviewKind::Sample,
                                         .key = 0u,
                                         .outcome = SampleThumbnailRenderOutcome::Cancelled});

  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
              testing::Each(false));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailLaneDrained(shell), testing::IsFalse());
}

TEST(EditorShellTest, InputFramesAdmitNoSamplePreview) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sample picker input admission test",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  RunShellFrame(window, shell);
  ASSERT_THAT(EditorShellTestAccess::VisibleSamplePreviewCount(shell),
              testing::Eq(GetEditorSampleCatalog().size()));

  // INVARIANT: A frame that consumes input submits no preview, so a press cannot queue background
  // GPU work ahead of the document it opens. The worker's own request counter is the evidence.
  for (int frame = 0; frame < 64; ++frame) {
    ImGui::GetIO().AddMousePosEvent(2.0f + static_cast<float>(frame % 2), 2.0f);
    ASSERT_THAT(window.hasQueuedInputEvents(), testing::IsTrue());
    shell.prepareFrame();
    RunShellFrame(window, shell);
    const SampleThumbnailRenderStats stats = EditorShellTestAccess::SampleThumbnailStats(shell);
    ASSERT_THAT(stats.requested, testing::Eq(0u))
        << "input frame " << frame
        << " submitted a preview; stats=" << testing::PrintToString(stats);
  }

  const SampleThumbnailRenderStats idleStats = EditorShellTestAccess::SampleThumbnailStats(shell);
  ASSERT_THAT(idleStats,
              testing::AllOf(
                  testing::Field("active", &SampleThumbnailRenderStats::active, false),
                  testing::Field("pending", &SampleThumbnailRenderStats::pending, false),
                  testing::Field("resultReady", &SampleThumbnailRenderStats::resultReady, false)));
  ASSERT_THAT(EditorShellTestAccess::SampleThumbnailPresentationAdmission(shell),
              testing::Eq(std::nullopt));
  ASSERT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::_))
      << "the last input frame deferred visible previews with no other preview wake outstanding";

  // Model the demand-driven loop by treating a requested idle timer as due and otherwise
  // requiring a new wake before drawing another frame.
  std::uint64_t consumedWake = window.wakeEventLoopRequestSerialForTesting();
  const bool settledWithoutInput = tests::WaitUntil([&] {
    window.pollIdleGpu();
    const std::uint64_t wake = window.wakeEventLoopRequestSerialForTesting();
    if (wake != consumedWake || shell.nextIdleWakeSeconds().has_value()) {
      consumedWake = wake;
      shell.prepareFrame();
      RunShellFrame(window, shell);
    }
    return EditorShellTestAccess::SampleThumbnailLaneDrained(shell);
  });
  ASSERT_THAT(settledWithoutInput, testing::IsTrue())
      << "preview stats="
      << testing::PrintToString(EditorShellTestAccess::SampleThumbnailStats(shell));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell),
              testing::Eq(GetEditorSampleCatalog().size()));
}

TEST(EditorShellTest, CompletedPreviewHoldsAdmissionUntilItsCardRegisters) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sample picker completed preview admission test",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& worker = EditorShellTestAccess::Coordinator(shell).renderWorker();
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  const bool submitted = tests::WaitUntil([&] {
    shell.prepareFrame();
    RunShellFrame(window, shell);
    return worker.sampleThumbnailRenderStats().requested > 0u;
  });
  ASSERT_THAT(submitted, testing::IsTrue());
  const bool finished =
      tests::WaitUntil([&] { return worker.sampleThumbnailRenderStats().resultReady; });
  ASSERT_THAT(finished, testing::IsTrue());
  ASSERT_THAT(
      worker.sampleThumbnailRenderStats(),
      testing::AllOf(testing::Field("requested", &SampleThumbnailRenderStats::requested, 1u),
                     testing::Field("rendered", &SampleThumbnailRenderStats::rendered, 1u)));

  // The result is consumed after this frame's cards were drawn, so its card is not registered yet.
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  EXPECT_THAT(worker.sampleThumbnailRenderStats(),
              testing::Field("requested", &SampleThumbnailRenderStats::requested, 1u))
      << "a finished preview must reach its card before the next preview is submitted";

  // Once frames register the card and its presentation completes, the next preview is admitted.
  const bool admittedNext = tests::WaitUntil([&] {
    shell.prepareFrame();
    RunShellFrame(window, shell);
    return worker.sampleThumbnailRenderStats().requested >= 2u;
  });
  EXPECT_THAT(admittedNext, testing::IsTrue())
      << "stats=" << testing::PrintToString(worker.sampleThumbnailRenderStats());
}

TEST(EditorShellTest, InputFramesLeaveActiveSamplePreviewRunning) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sample picker active preview input test",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& worker = EditorShellTestAccess::Coordinator(shell).renderWorker();
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  // The delay only holds the preview on the worker across the input frame; nothing asserts on it.
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::seconds(2));
  const bool started = tests::WaitUntil([&] {
    shell.prepareFrame();
    RunShellFrame(window, shell);
    return worker.sampleThumbnailRenderStats().active;
  });
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds(0));
  ASSERT_THAT(started, testing::IsTrue())
      << "stats=" << testing::PrintToString(worker.sampleThumbnailRenderStats());
  const std::uint64_t cancelledBefore = worker.sampleThumbnailRenderStats().cancelled;

  ImGui::GetIO().AddMousePosEvent(2.0f, 2.0f);
  ASSERT_THAT(window.hasQueuedInputEvents(), testing::IsTrue());
  shell.prepareFrame();
  RunShellFrame(window, shell);

  const bool finished =
      tests::WaitUntil([&] { return !worker.sampleThumbnailRenderStats().active; });
  ASSERT_THAT(finished, testing::IsTrue());
  const SampleThumbnailRenderStats stats = worker.sampleThumbnailRenderStats();
  EXPECT_THAT(
      stats,
      testing::AllOf(
          testing::Field("cancelled", &SampleThumbnailRenderStats::cancelled, cancelledBefore),
          testing::Field("resultReady", &SampleThumbnailRenderStats::resultReady, true)))
      << "pointer motion must not cancel a preview that is already on the worker";
}

TEST(EditorShellTest, GeodeSplashSampleClickPublishesFirstDocumentFrame) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Geode Splash sample load regression",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShellOptions options = OptionsWithSource(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400" viewBox="0 0 640 400"/>)");
  options.showWelcome = true;
  EditorShell shell(window, options);
  ASSERT_TRUE(shell.valid());

  shell.prepareFrame();
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EditorShellTestAccess::QueueSampleLoad(shell, "geode-splash");
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  ASSERT_EQ(EditorShellTestAccess::ActiveSampleId(shell), "geode-splash");
  ASSERT_TRUE(EditorShellTestAccess::SamplePresentationPending(shell));

  bool displayed = false;
  for (const tests::HangGuard guard; guard.active();) {
    shell.prepareFrame();
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
    if (!EditorShellTestAccess::SamplePresentationPending(shell) &&
        EditorShellTestAccess::DisplayedDocVersion(shell) ==
            EditorShellTestAccess::App(shell).document().currentFrameVersion()) {
      displayed = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_TRUE(displayed) << "sample frame did not present: rendererBusy="
                         << EditorShellTestAccess::RendererBusy(shell)
                         << ", version=" << EditorShellTestAccess::DisplayedDocVersion(shell)
                         << ", pending=" << EditorShellTestAccess::SamplePresentationPending(shell);
}

TEST(EditorShellTest, MainDocumentRenderTakesPriorityOverNewCarouselThumbnailWork) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  // INVARIANT: Drain the initial render before testing thumbnail and foreground priority so
  // unrelated work cannot satisfy the worker-busy assertion.
  for (const tests::HangGuard guard;
       guard.active() && (EditorShellTestAccess::RendererBusy(shell) ||
                          EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));) {
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));

  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  ASSERT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), 0u);

  // INVARIANT: Thumbnail startup must not prevent a foreground request from entering the
  // worker's busy state or rasterize synchronously in the UI pass.
  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(75));
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  EXPECT_TRUE(EditorShellTestAccess::RendererBusy(shell));
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), 0u);
  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(0));
}

TEST(EditorShellTest, TeardownKeepsFontProviderUntilTextThumbnailWorkerStopsAndDetachesWake) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const svg::FontFamilyProvider* previousProvider = svg::FontManager::DefaultFontProvider();
  auto shell = std::make_unique<EditorShell>(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell->valid());
  const svg::FontFamilyProvider* shellProvider = &shell->fontCatalog();
  ASSERT_EQ(svg::FontManager::DefaultFontProvider(), shellProvider);

  const EditorSample* textSample = FindEditorSample("text-style");
  ASSERT_NE(textSample, nullptr);
  svg::Renderer thumbnailRoot;

  std::mutex wakeMutex;
  std::condition_variable wakeCv;
  bool wakeEntered = false;
  bool releaseWake = false;
  std::atomic<int> wakeCount{0};
  shell->renderWorkerForReplay().setWakeCallback([&] {
    wakeCount.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock<std::mutex> lock(wakeMutex);
    wakeEntered = true;
    wakeCv.notify_all();
    wakeCv.wait(lock, [&] { return releaseWake; });
  });
  ASSERT_TRUE(shell->renderWorkerForReplay().requestSampleThumbnail(SampleThumbnailRenderRequest{
      .key = 91u,
      .source = std::string(textSample->source),
      .dimensions = Vector2i(192, 120),
      .nativeRenderer = &thumbnailRoot,
  }));

  {
    std::unique_lock<std::mutex> lock(wakeMutex);
    ASSERT_TRUE(wakeCv.wait_for(lock, std::chrono::seconds(5), [&] { return wakeEntered; }))
        << "Expected the text thumbnail worker to reach its completion wake";
  }

  std::atomic<bool> destroyStarted{false};
  std::atomic<bool> destroyFinished{false};
  std::thread destroyer([&] {
    destroyStarted.store(true, std::memory_order_release);
    shell.reset();
    destroyFinished.store(true, std::memory_order_release);
  });
  while (!destroyStarted.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  // INVARIANT: A worker blocked in its copied wake still borrows the FontCatalog. Keep the
  // provider installed until teardown joins that worker.
  const auto providerDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  while (svg::FontManager::DefaultFontProvider() == shellProvider &&
         std::chrono::steady_clock::now() < providerDeadline) {
    std::this_thread::yield();
  }
  EXPECT_EQ(svg::FontManager::DefaultFontProvider(), shellProvider)
      << "EditorShell detached/destroyed its font provider before RenderWorker joined";
  EXPECT_FALSE(destroyFinished.load(std::memory_order_acquire));

  {
    std::lock_guard<std::mutex> lock(wakeMutex);
    releaseWake = true;
  }
  wakeCv.notify_all();
  destroyer.join();

  EXPECT_TRUE(destroyFinished.load(std::memory_order_acquire));
  EXPECT_EQ(svg::FontManager::DefaultFontProvider(), previousProvider);
  const int wakesAfterTeardown = wakeCount.load(std::memory_order_relaxed);
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  EXPECT_EQ(wakeCount.load(std::memory_order_relaxed), wakesAfterTeardown)
      << "A copied renderer wake callback ran after EditorShell teardown completed";
}

// INVARIANT: Capture at desktop working size with a selection so the Layers footer includes
// both New Layer and Delete controls in layers-panel.png.
TEST(EditorShellTest, LayersPanelFooterRendersInsideTheDockedPanel) {
  gui::EditorWindow window(TestWindowOptions({.title = "Layers panel footer",
                                              .initialWidth = 1280,
                                              .initialHeight = 800,
                                              .forceOffscreenRenderTarget = true,
                                              .enableFramebufferReadback = true},
                                             kTestContentScale));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kLayeredSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg"
      viewBox="0 0 200 120" width="200" height="120">
    <g id="background"><rect width="200" height="120" fill="#20304a"/></g>
    <g id="artwork">
      <circle id="sun" cx="150" cy="35" r="18" fill="#f2c14e"/>
      <path id="hill" d="M0 120 C60 60 120 60 200 110 L200 120 Z" fill="#3fb984"/>
    </g>
    <rect id="frame" x="4" y="4" width="192" height="112" fill="none" stroke="#f1f2f4"/>
  </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kLayeredSvg));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> sun = app.document().document().querySelector("#sun");
  ASSERT_TRUE(sun.has_value());
  app.setSelection(*sun);
  RunIdleFramesToQuiescence(window, shell, 4);

  const ImGuiWindow* layers = ImGui::FindWindowByName(kLayersWindowName);
  ASSERT_NE(layers, nullptr);
  ASSERT_GT(EditorShellTestAccess::VisibleLayerRowCount(shell), 0u);
  const std::optional<LayersPanel::FooterLayout>& footer =
      EditorShellTestAccess::LayersFooterLayout(shell);
  ASSERT_TRUE(footer.has_value());
  EXPECT_TRUE(footer->addLayerEnabled);
  EXPECT_TRUE(footer->deleteEnabled) << "a selected shape can be deleted";
  for (const Box2d& button : {footer->addLayerButton, footer->deleteButton}) {
    EXPECT_GE(button.topLeft.x, layers->Pos.x);
    EXPECT_GE(button.topLeft.y, layers->Pos.y);
    EXPECT_LE(button.bottomRight.x, layers->Pos.x + layers->Size.x);
    EXPECT_LE(button.bottomRight.y, layers->Pos.y + layers->Size.y)
        << "the footer is pinned inside the panel";
  }

  if (const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const svg::RendererBitmap frame = CaptureShellFrame(window, shell);
    ASSERT_FALSE(frame.empty());
    const double scale = frame.dimensions.x / static_cast<double>(ImGui::GetIO().DisplaySize.x);
    const int x0 = std::clamp(static_cast<int>(layers->Pos.x * scale), 0, frame.dimensions.x);
    const int y0 = std::clamp(static_cast<int>(layers->Pos.y * scale), 0, frame.dimensions.y);
    const int x1 = std::clamp(static_cast<int>((layers->Pos.x + layers->Size.x) * scale), x0,
                              frame.dimensions.x);
    const int y1 = std::clamp(static_cast<int>((layers->Pos.y + layers->Size.y) * scale), y0,
                              frame.dimensions.y);
    std::vector<uint8_t> panelPixels;
    panelPixels.reserve(static_cast<std::size_t>(x1 - x0) * static_cast<std::size_t>(y1 - y0) * 4u);
    for (int y = y0; y < y1; ++y) {
      const uint8_t* row = frame.pixels.data() + static_cast<std::size_t>(y) * frame.rowBytes;
      panelPixels.insert(panelPixels.end(), row + static_cast<std::size_t>(x0) * 4u,
                         row + static_cast<std::size_t>(x1) * 4u);
    }
    const auto file = std::filesystem::path(directory) / "layers-panel.png";
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(file.c_str(), panelPixels, x1 - x0,
                                                               y1 - y0));
  }
}

/// Window options large enough for the docked Layers panel to draw.
gui::EditorWindowOptions LayersPanelWindowOptions(const char* title) {
  return TestWindowOptions({.title = title,
                            .initialWidth = 1280,
                            .initialHeight = 800,
                            .forceOffscreenRenderTarget = true,
                            .enableFramebufferReadback = true},
                           kTestContentScale);
}

/// Press and release @p key over two shell frames with the docked Layers window focused, as a
/// click on the panel's blank area leaves it. Returns whether the panel reported keyboard focus
/// on the press frame.
bool PressKeyWithLayersPanelFocused(gui::EditorWindow& window, EditorShell& shell, ImGuiKey key) {
  const auto focusLayers = [] {
    if (ImGuiWindow* layers = ImGui::FindWindowByName(kLayersWindowName)) {
      ImGui::FocusWindow(layers);
    }
  };
  focusLayers();
  ImGui::GetIO().AddKeyEvent(key, true);
  RunShellFrame(window, shell);
  const bool panelFocused = EditorShellTestAccess::Layers(shell).hasKeyboardFocus();
  focusLayers();
  ImGui::GetIO().AddKeyEvent(key, false);
  RunShellFrame(window, shell);
  return panelFocused;
}

/// Start an in-canvas text session on `#label` the way a double click with the Select tool does.
void BeginTextSessionOnLabel(EditorShell& shell) {
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> label = app.document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  svg::SVGTextElement labelText = label->cast<svg::SVGTextElement>();
  const Box2d extent =
      labelText.withWriteAccess([&labelText](svg::DocumentWriteAccess&, EntityHandle) {
        return ValueOrTestFailure(labelText.getExtentOfChar(2u));
      });
  MouseModifiers modifiers;
  modifiers.doubleClick = true;
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = extent.topLeft + extent.size() * 0.5,
      .leftMouseDown = true,
      .leftMousePressed = true,
      .modifiers = modifiers,
      .hitElementId = std::string("label"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
}

/// Place a pen anchor at @p documentPoint with a click.
void ClickPenAnchor(EditorShell& shell, const Vector2d& documentPoint) {
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = documentPoint,
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = documentPoint,
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
}

enum class PenFocusDraftKind { Fresh, Reopened };

std::string PenFocusChangeSvg(PenFocusDraftKind kind, bool pathInDefinition) {
  const std::string path =
      kind == PenFocusDraftKind::Reopened
          ? (pathInDefinition
                 ? R"svg(<path id="subject" d="M 10 10 L 20 10" fill="none" stroke="black"/>)svg"
                 : R"svg(<path id="subject" d="M 10 70 L 20 70" fill="none" stroke="black"/>)svg")
          : "";
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">)svg"
         R"svg(<defs><g id="tile"><rect width="5" height="5" fill="blue"/>)svg" +
         (pathInDefinition ? path : "") +
         R"svg(</g></defs>)svg"
         R"svg(<use id="instance" href="#tile" transform="translate(60 30)"/>)svg" +
         (pathInDefinition ? "" : path) + "</svg>";
}

class EditorShellPenFocusChangeTest : public ::testing::TestWithParam<PenFocusDraftKind> {};

TEST_P(EditorShellPenFocusChangeTest, BreadcrumbFinishesDraftBeforeLeavingFocusedInstance) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(PenFocusChangeSvg(GetParam(), true)));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> instance =
      app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Optional(testing::_));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  const std::string before(app.document().document().source());

  if (GetParam() == PenFocusDraftKind::Fresh) {
    ClickPenAnchor(shell, Vector2d(70.0, 40.0));
    ClickPenAnchor(shell, Vector2d(90.0, 40.0));
  } else {
    const std::optional<svg::SVGElement> subject =
        app.document().document().querySelector("#subject");
    ASSERT_THAT(subject, testing::Optional(testing::_));
    app.setSelection(*subject);
    ClickPenAnchor(shell, Vector2d(80.0, 40.0));
    ClickPenAnchor(shell, Vector2d(80.0, 60.0));
  }
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  ASSERT_TRUE(EditorShellTestAccess::ExitEditingScope(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_THAT(app.focusedUse(), testing::Eq(std::nullopt));
  EXPECT_THAT(app.editingScope(), testing::Eq(std::nullopt));
  ASSERT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  const std::optional<svg::SVGElement> committed = app.document().document().querySelector(
      GetParam() == PenFocusDraftKind::Fresh ? "#tile > path" : "#subject");
  ASSERT_THAT(committed, testing::Optional(testing::_));
  EXPECT_THAT(std::string(committed->cast<svg::SVGPathElement>().d()),
              testing::Eq(GetParam() == PenFocusDraftKind::Fresh ? "M 10 10 L 30 10"
                                                                 : "M 10 10 L 20 10 L 20 30"));
  const std::string afterFocusChange(app.document().document().source());

  ClickPenAnchor(shell, Vector2d(5.0, 5.0));
  ClickPenAnchor(shell, Vector2d(25.0, 5.0));
  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  ASSERT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1u));
  EXPECT_THAT(app.selectedElements().front().parentElement(),
              testing::Optional(app.document().document().svgElement()));
  EXPECT_THAT(std::string(app.selectedElements().front().cast<svg::SVGPathElement>().d()),
              testing::Eq("M 5 5 L 25 5"));
  ASSERT_THAT(app.undoTimeline().entryCount(), testing::Eq(2u));

  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(afterFocusChange));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
}

TEST_P(EditorShellPenFocusChangeTest, PaintDefinitionFinishesDraftBeforeEnteringFocusedInstance) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(PenFocusChangeSvg(GetParam(), false)));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  const std::string before(app.document().document().source());

  if (GetParam() == PenFocusDraftKind::Fresh) {
    ClickPenAnchor(shell, Vector2d(10.0, 70.0));
    ClickPenAnchor(shell, Vector2d(30.0, 70.0));
  } else {
    const std::optional<svg::SVGElement> subject =
        app.document().document().querySelector("#subject");
    ASSERT_THAT(subject, testing::Optional(testing::_));
    app.setSelection(*subject);
    ClickPenAnchor(shell, Vector2d(20.0, 70.0));
    ClickPenAnchor(shell, Vector2d(40.0, 70.0));
  }
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  const std::optional<svg::SVGElement> instance =
      app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Optional(testing::_));
  app.setSelection(*instance);
  EditorShellTestAccess::RefreshPaintPopup(shell, PaintProperty::Fill);
  ASSERT_THAT(EditorShellTestAccess::PaintPopup(shell).readOnlyAction(),
              testing::Eq(PaintReadOnlyAction::EditDefinition));

  ASSERT_TRUE(EditorShellTestAccess::EditPaintDefinition(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_THAT(app.focusedUse(), testing::Optional(*instance));
  ASSERT_THAT(app.editingScope(), testing::Optional(testing::_));
  EXPECT_THAT(app.editingScope()->id(), testing::Eq("tile"));
  ASSERT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  const std::optional<svg::SVGElement> committed = app.document().document().querySelector(
      GetParam() == PenFocusDraftKind::Fresh ? "path" : "#subject");
  ASSERT_THAT(committed, testing::Optional(testing::_));
  EXPECT_THAT(std::string(committed->cast<svg::SVGPathElement>().d()),
              testing::Eq(GetParam() == PenFocusDraftKind::Fresh ? "M 10 70 L 30 70"
                                                                 : "M 10 70 L 20 70 L 40 70"));
  const std::string afterFocusChange(app.document().document().source());

  ClickPenAnchor(shell, Vector2d(70.0, 40.0));
  ClickPenAnchor(shell, Vector2d(90.0, 40.0));
  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  ASSERT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1u));
  const std::optional<svg::SVGElement> parent = app.selectedElements().front().parentElement();
  ASSERT_THAT(parent, testing::Optional(testing::_));
  EXPECT_THAT(parent->id(), testing::Eq("tile"));
  EXPECT_THAT(std::string(app.selectedElements().front().cast<svg::SVGPathElement>().d()),
              testing::Eq("M 10 10 L 30 10"));
  ASSERT_THAT(app.undoTimeline().entryCount(), testing::Eq(2u));

  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(afterFocusChange));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
}

INSTANTIATE_TEST_SUITE_P(DraftKinds, EditorShellPenFocusChangeTest,
                         testing::Values(PenFocusDraftKind::Fresh, PenFocusDraftKind::Reopened),
                         [](const testing::TestParamInfo<PenFocusDraftKind>& info) {
                           return info.param == PenFocusDraftKind::Fresh ? "Fresh" : "Reopened";
                         });

TEST(EditorShellTest, BackspaceInATextSessionWithTheLayersPanelFocusedOnlyEditsTheText) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers key owner: text session"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-text-session-key.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginTextSessionOnLabel(shell);
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  const std::string before(app.document().document().source());

  EXPECT_TRUE(PressKeyWithLayersPanelFocused(window, shell, ImGuiKey_Backspace))
      << "the scenario needs the Layers panel to hold keyboard focus";
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_TRUE(app.document().document().querySelector("#label").has_value())
      << "Backspace belongs to the text session; the panel must not delete the element under edit";
  EXPECT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  EXPECT_NE(std::string(app.document().document().source()), before)
      << "the text session handles the key";
}

TEST(EditorShellTest, BackspaceInAPenDraftWithTheLayersPanelFocusedOnlyRemovesTheLastAnchor) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers key owner: pen draft"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-pen-draft-key.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  ClickPenAnchor(shell, Vector2d(12.0, 18.0));
  ClickPenAnchor(shell, Vector2d(60.0, 40.0));
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  const svg::SVGElement draft = app.selectedElements().front();

  EXPECT_TRUE(PressKeyWithLayersPanelFocused(window, shell, ImGuiKey_Backspace))
      << "the scenario needs the Layers panel to hold keyboard focus";
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell))
      << "Backspace removes the last anchor and the draft continues";
  EXPECT_TRUE(draft.parentElement().has_value()) << "the panel must not also delete the draft path";
}

TEST(EditorShellTest, DeleteWithTheLayersPanelFocusedSkipsTheCanvasDeleteShortcut) {
  constexpr std::string_view kLockedMixSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg"
      viewBox="0 0 120 80" width="120" height="80">
    <rect id="locked" x="4" y="4" width="40" height="30" data-donner-locked="true"/>
    <rect id="unlocked" x="60" y="4" width="40" height="30"/>
  </svg>)svg";
  gui::EditorWindow window(LayersPanelWindowOptions("Layers key owner: canvas shortcut"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kLockedMixSvg, "layers-canvas-shortcut.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> locked = app.document().document().querySelector("#locked");
  const std::optional<svg::SVGElement> unlocked =
      app.document().document().querySelector("#unlocked");
  ASSERT_TRUE(locked.has_value());
  ASSERT_TRUE(unlocked.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*locked, *unlocked});
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_TRUE(PressKeyWithLayersPanelFocused(window, shell, ImGuiKey_Delete))
      << "the scenario needs the Layers panel to hold keyboard focus";
  RunIdleFramesToQuiescence(window, shell, 2);

  // INVARIANT: Only the panel refuses the entire delete for a mixed locked selection. If the
  // canvas handles the key too, the unlocked elements disappear.
  EXPECT_TRUE(app.document().document().querySelector("#locked").has_value());
  EXPECT_TRUE(app.document().document().querySelector("#unlocked").has_value())
      << "the canvas Delete shortcut must stand down while the Layers panel has focus";
}

// INVARIANT: Drive the shared footer and row-delete entry point with session hooks installed.
// A live session defers deletion until after the Layers draw.
TEST(EditorShellTest, LayersDeleteDuringATextSessionCommitsTheSessionBeforeDeleting) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers delete: text session"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-delete-text-session.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginTextSessionOnLabel(shell);
  ASSERT_EQ(app.selectedElements().size(), 1u);
  ASSERT_EQ(app.selectedElements().front().id(), "label");

  EXPECT_EQ(EditorShellTestAccess::Layers(shell).requestDeleteSelection(app),
            LayersPanel::DeleteRequestResult::DeferredUntilToolSessionEnds);
  EXPECT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell)) << "nothing ends mid-render";
  RunShellFrame(window, shell);
  EXPECT_FALSE(EditorShellTestAccess::TextToolIsEditing(shell))
      << "the session ends through its commit path before the delete";
  RunIdleFramesToQuiescence(window, shell, 2);
  EXPECT_FALSE(app.document().document().querySelector("#label").has_value());
}

TEST(EditorShellTest, LayersDeleteRefusedForALockedSelectionLeavesTheTextSessionOpen) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers delete: refused in a session"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-delete-refused-session.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginTextSessionOnLabel(shell);
  ASSERT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  const std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setElementLocked(*target, true);
  ASSERT_TRUE(app.flushFrame());
  app.setSelection(*target);

  EXPECT_EQ(EditorShellTestAccess::Layers(shell).requestDeleteSelection(app),
            LayersPanel::DeleteRequestResult::RefusedLocked);
  RunShellFrame(window, shell);
  EXPECT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell))
      << "a refused delete does not commit the session";
  EXPECT_TRUE(app.document().document().querySelector("#target").has_value());
}

TEST(EditorShellTest, LayersDeleteDuringASingleAnchorPenDraftOnlyDiscardsTheDraft) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers delete: pen draft"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-delete-pen-draft.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ClickPenAnchor(shell, Vector2d(12.0, 18.0));
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  EXPECT_EQ(EditorShellTestAccess::Layers(shell).requestDeleteSelection(app),
            LayersPanel::DeleteRequestResult::DeferredUntilToolSessionEnds);
  EXPECT_EQ(EditorShellTestAccess::Layers(shell).finishDeferredDelete(app),
            LayersPanel::DeleteRequestResult::NothingToDelete);
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  RunIdleFramesToQuiescence(window, shell, 2);
  svg::SVGDocument& document = app.document().document();
  EXPECT_FALSE(document.querySelector("path").has_value()) << "the draft path is discarded";
  for (const char* selector : {"#background", "#target", "#label"}) {
    EXPECT_TRUE(document.querySelector(selector).has_value()) << selector << " is kept";
  }
}

TEST(EditorShellTest, PendingEndOfFrameRenderDoesNotStarveSidebarSnapshotRefresh) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));
  ASSERT_EQ(EditorShellTestAccess::VisibleLayerRowCount(shell), 0u);

  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  window.endFrame();

  EXPECT_GT(EditorShellTestAccess::VisibleLayerRowCount(shell), 0u);
}

TEST(EditorShellTest, SamplePickerRendersDiscardConfirmationForDirtyDocument) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  // INVARIANT: Make the document dirty to exercise discard confirmation rather than direct replace.
  EditorShellTestAccess::Source(shell).setText("<svg>unsaved edits</svg>");
  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));

  for (int frame = 0; frame < 3; ++frame) {
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
  }

  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoadNeedsConfirmation(shell));
  EXPECT_EQ(EditorShellTestAccess::PendingSampleLoad(shell), "basic-shapes");
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));
}

namespace {

enum class HistoryAvailability {
  None,
  UndoOnly,
  RedoOnly,
  UndoAndRedo,
};

HistoryAvailability CurrentHistoryAvailability(const EditorApp& app) {
  if (app.canUndo()) {
    return app.canRedo() ? HistoryAvailability::UndoAndRedo : HistoryAvailability::UndoOnly;
  }
  return app.canRedo() ? HistoryAvailability::RedoOnly : HistoryAvailability::None;
}

bool RunFramesUntilHistoryState(gui::EditorWindow& window, EditorShell& shell,
                                HistoryAvailability expectedAvailability) {
  for (const tests::HangGuard guard; guard.active();) {
    if (CurrentHistoryAvailability(EditorShellTestAccess::App(shell)) == expectedAvailability) {
      return true;
    }
    RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

/// Center of the Nth compact top-bar button (Open, Undo, Redo, Layers,
/// Inspector), derived from the same layout math as renderCompactTopBar.
ImVec2 CompactTopBarButtonCenter(const gui::EditorWindow& window, const EditorShell& shell,
                                 int buttonIndex) {
  const EditorAdaptiveUiLayout& layout = EditorShellTestAccess::AdaptiveUiLayout(shell);
  const float targetSize = std::max(44.0f, layout.toolButtonSize);
  constexpr float kButtonGap = 4.0f;
  const int buttonCount = EditorShellTestAccess::CanUseRecordingControls(shell) ? 6 : 5;
  const float controlsWidth = targetSize * buttonCount + kButtonGap * (buttonCount - 1);
  const float controlsX =
      std::max(8.0f, static_cast<float>(window.windowSize().x) - controlsWidth - 8.0f);
  const float x = controlsX + static_cast<float>(buttonIndex) * (targetSize + kButtonGap);
  return ImVec2(x + targetSize * 0.5f, 4.0f + targetSize * 0.5f);
}

}  // namespace

TEST(EditorShellTest, CompactTopBarButtonsToggleSheetsAndSamplePicker) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  // INVARIANT: Keep the test window under the compact height threshold so it uses the five-button
  // bar.
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  EXPECT_FALSE(EditorShellTestAccess::CompactPanelVisible(shell));

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 3));
  EXPECT_TRUE(EditorShellTestAccess::CompactPanelVisible(shell));
  EXPECT_FALSE(EditorShellTestAccess::CompactInspectorSheet(shell));

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 4));
  EXPECT_TRUE(EditorShellTestAccess::CompactPanelVisible(shell));
  EXPECT_TRUE(EditorShellTestAccess::CompactInspectorSheet(shell));

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 4));
  EXPECT_FALSE(EditorShellTestAccess::CompactPanelVisible(shell));

  EXPECT_FALSE(EditorShellTestAccess::ShowSamplePicker(shell));
  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 0));
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
}

TEST(EditorShellTest, CompactUndoRedoButtonsDriveDocumentHistory) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  ASSERT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  ASSERT_TRUE(EditorShellTestAccess::App(shell).canUndo());

  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(200));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  ASSERT_TRUE(shell.renderWorkerForReplay().isBusy());

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 1));
  ASSERT_TRUE(RunFramesUntilHistoryState(window, shell, HistoryAvailability::RedoOnly));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).canUndo());
  EXPECT_TRUE(EditorShellTestAccess::App(shell).canRedo());

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 2));
  ASSERT_TRUE(RunFramesUntilHistoryState(window, shell, HistoryAvailability::UndoOnly));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).canUndo());
  EXPECT_FALSE(EditorShellTestAccess::App(shell).canRedo());
}

/// A drawing whose only shape cannot be pasted again, because its fill names a missing element.
constexpr std::string_view kUnpastableSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <rect id="target" fill="url(#gone) red" width="40" height="24"/>
</svg>
)svg";

/// Cut the shape of \ref kUnpastableSvg and paste it, which is refused.
void CutAndPasteUnpastableShape(gui::EditorWindow& window, EditorShell& shell) {
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.setSelection(*target);
  EditorShellTestAccess::CutSelectedShapesToClipboard(shell);
  ASSERT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  ASSERT_FALSE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
}

bool IsDialogShown(const char* name) {
  const ImGuiWindow* dialog = ImGui::FindWindowByName(name);
  return dialog != nullptr && dialog->Active && !dialog->Hidden;
}

/// Run frames until the dialog \p name is drawn.
bool RunFramesUntilDialogShown(gui::EditorWindow& window, EditorShell& shell, const char* name) {
  for (const tests::HangGuard guard; guard.active();) {
    RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
    if (IsDialogShown(name)) {
      return true;
    }
  }
  return false;
}

/// Click the button at the bottom left of the dialog \p name.
void ClickFirstDialogButton(gui::EditorWindow& window, EditorShell& shell, const char* name) {
  const ImGuiWindow* dialog = ImGui::FindWindowByName(name);
  ASSERT_THAT(dialog, testing::NotNull());
  ClickAt(window, shell,
          ImVec2(dialog->Pos.x + dialog->WindowPadding.x + 8.0f,
                 dialog->Pos.y + dialog->Size.y - dialog->WindowPadding.y - 8.0f));
}

/// Draw only the paste message in one frame and return its text. ImGui hands a logged window to the
/// clipboard function when the window ends; this one keeps the system clipboard out of it.
std::string PasteErrorText(gui::EditorWindow& window, EditorShell& shell) {
  static std::string text;
  text.clear();
  window.beginFrame();
  ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
  const auto setClipboardText = std::exchange(
      platform.Platform_SetClipboardTextFn, [](ImGuiContext*, const char* value) { text = value; });
  ImGui::LogToClipboard();
  EditorShellTestAccess::RenderPasteError(shell);
  ImGui::LogFinish();
  platform.Platform_SetClipboardTextFn = setClipboardText;
  window.endFrame();
  return text;
}

TEST(EditorShellTest, RefusedPasteAfterCutShowsTheReason) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kUnpastableSvg, "missing.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_NO_FATAL_FAILURE(CutAndPasteUnpastableShape(window, shell));
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(0.0f));

  // The first frame only measures the message, so it has to ask for the second one.
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::NextPasteErrorWake(shell), testing::Optional(0.0f));
  EXPECT_THAT(PasteErrorText(window, shell),
              testing::AllOf(testing::HasSubstr("missing element '#gone'"),
                             testing::HasSubstr("If you cut these shapes from this document, Undo "
                                                "can bring them back, after any later edits.")));
  EXPECT_TRUE(IsDialogShown("Paste Failed"));
  EXPECT_THAT(EditorShellTestAccess::NextPasteErrorWake(shell), testing::Eq(std::nullopt));

  ASSERT_NO_FATAL_FAILURE(ClickFirstDialogButton(window, shell, "Paste Failed"));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_FALSE(IsDialogShown("Paste Failed"));

  EditorApp& app = EditorShellTestAccess::App(shell);
  app.undo();
  std::ignore = app.flushFrame();
  EXPECT_THAT(app.document().document().querySelector("#target"), testing::Ne(std::nullopt));
}

struct OtherDialogCase {
  std::string_view testName;
  const char* dialog;
  void (*open)(EditorShell& shell);

  friend std::ostream& operator<<(std::ostream& os, const OtherDialogCase& test) {
    return os << test.testName;
  }
};

class RefusedPasteWaitsTest : public testing::TestWithParam<OtherDialogCase> {};

TEST_P(RefusedPasteWaitsTest, ForTheOtherDialog) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kUnpastableSvg, "missing.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_NO_FATAL_FAILURE(CutAndPasteUnpastableShape(window, shell));
  GetParam().open(shell);

  ASSERT_TRUE(RunFramesUntilDialogShown(window, shell, GetParam().dialog));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_TRUE(IsDialogShown(GetParam().dialog));
  EXPECT_FALSE(IsDialogShown("Paste Failed"));
  EXPECT_THAT(EditorShellTestAccess::NextPasteErrorWake(shell), testing::Eq(std::nullopt));

  ASSERT_NO_FATAL_FAILURE(ClickFirstDialogButton(window, shell, GetParam().dialog));
  ASSERT_TRUE(RunFramesUntilDialogShown(window, shell, "Paste Failed"));
  EXPECT_FALSE(IsDialogShown(GetParam().dialog));

  ASSERT_NO_FATAL_FAILURE(ClickFirstDialogButton(window, shell, "Paste Failed"));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_FALSE(IsDialogShown("Paste Failed"));
  EXPECT_FALSE(IsDialogShown(GetParam().dialog));
}

INSTANTIATE_TEST_SUITE_P(
    Dialogs, RefusedPasteWaitsTest,
    testing::Values(OtherDialogCase{"RecordingNotice", "Session Recording",
                                    [](EditorShell& shell) {
                                      EditorShellTestAccess::SetSessionRecordingNotice(
                                          shell, "The recording reached its limit.");
                                    }},
                    OtherDialogCase{"DiscardChanges", "Discard changes?",
                                    [](EditorShell& shell) {
                                      EditorShellTestAccess::RequestNewDocument(shell);
                                    }}),
    [](const auto& info) { return std::string(info.param.testName); });

TEST(EditorShellTest, DeferredHistoryPreservesRepeatedCommands) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  for (int i = 0; i < 2; ++i) {
    EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
    ASSERT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  }

  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(200));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(shell.renderWorkerForReplay().isBusy());

  EditorShellTestAccess::RequestUndo(shell);
  EditorShellTestAccess::RequestUndo(shell);
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 2u);
  ASSERT_TRUE(RunFramesUntilHistoryState(window, shell, HistoryAvailability::RedoOnly));
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 0u);

  ASSERT_TRUE(shell.renderWorkerForReplay().isBusy());
  EditorShellTestAccess::RequestRedo(shell);
  EditorShellTestAccess::RequestRedo(shell);
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 2u);
  ASSERT_TRUE(RunFramesUntilHistoryState(window, shell, HistoryAvailability::UndoOnly));
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 0u);
}

TEST(EditorShellTest, CompactSheetHeaderCloseButtonHidesPanel) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  EditorShellTestAccess::SetCompactPanelVisible(shell, true);
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::CompactPanelVisible(shell));

  // INVARIANT: Aim for the header-height close control at the sheet's top-right content corner.
  // Its invisible hit box is inside the window padding.
  const EditorAdaptiveUiLayout& layout = EditorShellTestAccess::AdaptiveUiLayout(shell);
  const float headerHeight = std::max(44.0f, layout.toolButtonSize);
  const ImVec2 closeCenter(layout.panelX + layout.panelWidth - 8.0f - headerHeight * 0.5f,
                           layout.panelY + 8.0f + headerHeight * 0.5f);
  ClickAt(window, shell, closeCenter);
  EXPECT_FALSE(EditorShellTestAccess::CompactPanelVisible(shell))
      << "Clicking the sheet header's close button must hide the compact panel.";
}

TEST(EditorShellTest, ToolbarSwapUpdatesEverySelectedElementInOneUndoStep) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)"
      R"(<rect id="first" x="4" y="4" width="24" height="24" style="opacity: 0.5" )"
      R"(fill="red" stroke="blue" stroke-width="2"/>)"
      R"(<rect id="second" x="36" y="4" width="24" height="24" )"
      R"(fill="green" stroke="black" stroke-width="2"/>)"
      R"(</svg>)";
  EditorShell shell(window, OptionsWithSource(source, "paint_swap_multi.svg"));
  ASSERT_EQ(shell.valid(), true);
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  app.setSelection(std::vector<svg::SVGElement>{*first, *second});
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(2));
  const svg::PaintServer firstFill = first->getComputedStyle().fill.get().value();
  const svg::PaintServer firstStroke = first->getComputedStyle().stroke.get().value();
  const std::string before(document.source());

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  const auto layout = internal::ComputeFillStrokeWidgetLayout(kCursor, ImVec2(138.0f, 70.0f));
  const ImVec2 swapCenter((layout.swapMin.x + layout.swapMax.x) * 0.5f,
                          (layout.swapMin.y + layout.swapMax.y) * 0.5f);
  ClickToolbar(window, shell, kCursor, swapCenter);

  for (const svg::SVGElement& element : app.selectedElements()) {
    EXPECT_THAT(element.getComputedStyle().fill.get(), testing::Optional(firstStroke));
    EXPECT_THAT(element.getComputedStyle().stroke.get(), testing::Optional(firstFill));
  }
  const auto firstStyle = first->getAttribute("style");
  ASSERT_TRUE(firstStyle.has_value());
  EXPECT_THAT(std::string(*firstStyle), testing::HasSubstr("opacity: 0.5"));
  const std::string afterFirstSwap(document.source());
  EXPECT_NE(afterFirstSwap, before);
  ASSERT_TRUE(app.canUndo());
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Swap fill and stroke");

  ClickToolbar(window, shell, kCursor, swapCenter);
  for (const svg::SVGElement& element : app.selectedElements()) {
    EXPECT_THAT(element.getComputedStyle().fill.get(), testing::Optional(firstFill));
    EXPECT_THAT(element.getComputedStyle().stroke.get(), testing::Optional(firstStroke));
  }
  const std::string afterSecondSwap(document.source());
  EXPECT_NE(afterSecondSwap, afterFirstSwap);

  app.undo();
  app.flushFrame();
  EXPECT_EQ(document.source(), afterFirstSwap);
  app.undo();
  app.flushFrame();
  EXPECT_EQ(document.source(), before);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(document.source(), afterFirstSwap);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(document.source(), afterSecondSwap);
}

TEST(EditorShellTest, EyedropperShortcutRespectsTextInputAndRestoresPreviousTool) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));

  DriveGlobalShortcut(shell, {ImGuiKey_I}, /*ctrl=*/false, /*shift=*/false, /*super=*/false,
                      /*textInputActive=*/true);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::Eq(true));
  ImGui::GetIO().WantTextInput = false;
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  DriveGlobalShortcut(shell, {ImGuiKey_I});
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsPen(shell), testing::Eq(true));

  DriveGlobalShortcut(shell, {ImGuiKey_I});
  DriveGlobalShortcut(shell, {ImGuiKey_V});
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::Eq(true));
}

TEST(EditorShellTest, ReplayToolSwitchCancelsEyedropperCapture) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  for (const std::string_view tool : {"pen", "text", "select"}) {
    ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/false), testing::Eq(true));
    ASSERT_THAT(EditorShellTestAccess::EyedropperCaptureEnabled(shell), testing::Eq(true));
    EditorShellTestAccess::ApplyReplayAction(shell,
                                             repro::ReproAction{
                                                 .kind = repro::ReproAction::Kind::SetActiveTool,
                                                 .tool = std::string(tool),
                                             });
    EXPECT_THAT(EditorShellTestAccess::EyedropperCaptureEnabled(shell), testing::Eq(false));
    EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(false));
  }
}

TEST(EditorShellTest, DeferredRenderRegistersWarmupReleaseWake) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  std::atomic<int> wakes = 0;
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto& renderer = shell.renderWorkerForReplay();
  renderer.setWakeCallback([&] { ++wakes; });
  renderer.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::ApplyDeferredRenderRequest(shell);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
  EXPECT_EQ(wakes.load(), 0);
  renderer.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakes.load(), 1)
      << "The shell must register its retained render demand before waiting for warmup.";
}

TEST(EditorShellTest, ViewportDeadlineRegistersWarmupWakeWithoutPendingRenderRequest) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  std::atomic<int> wakes = 0;
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto& renderer = shell.renderWorkerForReplay();
  renderer.setWakeCallback([&] { ++wakes; });
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::ExpireViewportSettleWake(shell);
  renderer.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  EXPECT_TRUE(EditorShellTestAccess::Coordinator(shell).hasPendingViewportSettle());
  EXPECT_EQ(EditorShellTestAccess::ViewportRenderWake(shell), std::nullopt);
  EXPECT_EQ(EditorShellTestAccess::ViewportRenderWake(shell), std::nullopt);
  EXPECT_FALSE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
  EXPECT_EQ(wakes.load(), 0);
  renderer.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakes.load(), 1)
      << "Hiding the deadline behind warmup must register one wake before the host parks.";
  EXPECT_THAT(EditorShellTestAccess::ViewportRenderWake(shell),
              testing::Optional(testing::Eq(0.0f)));
  EditorShellTestAccess::QueueIdleRenderRefresh(shell);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
}

TEST(EditorShellTest, IdleViewportSettleWakeQueuesRenderAndWaitsBehindPicker) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::ExpireViewportSettleWake(shell);
  ASSERT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::Eq(0.0f)));
  EditorShellTestAccess::QueueIdleRenderRefresh(shell);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  EXPECT_EQ(EditorShellTestAccess::ViewportRenderWake(shell), std::nullopt);
  EditorShellTestAccess::SetShowSamplePicker(shell, false);
  EXPECT_THAT(EditorShellTestAccess::ViewportRenderWake(shell),
              testing::Optional(testing::Eq(0.0f)));
}

TEST(EditorShellTest, IdleOverviewInfillQueuesRenderRefresh) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::PrepareZoomedOverviewInfillWithoutOverview(shell);
  ASSERT_THAT(EditorShellTestAccess::NeedsOverviewInfill(shell), testing::IsTrue());
  EditorShellTestAccess::QueueIdleRenderRefresh(shell);
  EXPECT_THAT(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell), testing::IsTrue());
}

TEST(EditorShellTest, IdleEyedropperArmingAndCanvasCommitWakeDispatchRender) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);

  ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/false), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell), testing::Eq(true))
      << "Arming on an idle canvas must submit the first capture without another input event.";
  const DocumentPixelCapture* capture = WaitForDocumentPixelCapture(window, shell);
  ASSERT_NE(capture, nullptr) << "The idle arm did not produce a document pixel capture.";

  // INVARIANT: Simulate the next idle frame with the one-shot capture flag already consumed.
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  ASSERT_THAT(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell), testing::Eq(false));
  EditorShellTestAccess::SetExpiredEyedropperCanvasCommitWake(shell);
  ASSERT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::Eq(0.0f)));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  EXPECT_THAT(EditorShellTestAccess::EyedropperCanvasCommitWakePending(shell), testing::Eq(false))
      << "A timer-driven idle frame must reach RenderCoordinator::maybeRequestRender.";
  shell.renderWorkerForReplay().cancelInFlight();
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
}

TEST(EditorShellTest, CancelledIdleEyedropperCaptureRepostsThroughShellFrame) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/false), testing::Eq(true));
  const DocumentPixelCapture* capture = WaitForDocumentPixelCapture(window, shell);
  ASSERT_NE(capture, nullptr);

  EditorShellTestAccess::RestartEyedropperCapture(shell);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(500));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_THAT(EditorShellTestAccess::EyedropperCaptureRequestPending(shell), testing::Eq(true));
  ASSERT_THAT(EditorShellTestAccess::RendererBusy(shell), testing::Eq(true));

  shell.renderWorkerForReplay().cancelInFlight();
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  EXPECT_THAT(EditorShellTestAccess::RendererBusy(shell), testing::Eq(true))
      << "A cancelled same-identity capture must repost from the completion-woken shell frame.";
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  EXPECT_NE(EditorShellTestAccess::PixelCapture(shell), nullptr);
}

TEST(EditorShellTest, ToolPaletteButtonsReachTheCenteredBottomEdge) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));

  constexpr ImVec2 kPaneOrigin(0.0f, 0.0f);
  constexpr ImVec2 kContentRegion(640.0f, 480.0f);
  const Box2d palette =
      EditorShellTestAccess::ToolPaletteScreenRect(shell, kPaneOrigin, kContentRegion);
  const float buttonSize = EditorShellTestAccess::AdaptiveUiLayout(shell).toolButtonSize;
  ASSERT_THAT(buttonSize, testing::Lt(44.0f));
  const float paletteCenterY =
      (static_cast<float>(palette.topLeft.y) + static_cast<float>(palette.bottomRight.y)) * 0.5f;
  const float penButtonCenterX =
      static_cast<float>(palette.topLeft.x) + 8.0f + (buttonSize + 4.0f) + buttonSize * 0.5f;
  const ImVec2 abovePenButton(penButtonCenterX, paletteCenterY - buttonSize * 0.5f - 2.0f);
  const ImVec2 penButtonNearBottom(penButtonCenterX, paletteCenterY + buttonSize * 0.5f - 2.0f);

  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, abovePenButton, false);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, abovePenButton, true);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, abovePenButton, false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::Eq(true));

  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, penButtonNearBottom, false);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, penButtonNearBottom, true);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, penButtonNearBottom, false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsPen(shell), testing::Eq(true));
}

TEST(EditorShellTest, SelectionFlyoutSwitchesBetweenBothArrows) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Selection tool flyout",
      .initialWidth = 640,
      .initialHeight = 480,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  const ImVec2 origin(0, 0);
  const ImVec2 region(640, 480);
  const Box2d palette = EditorShellTestAccess::ToolPaletteScreenRect(shell, origin, region);
  const float size = EditorShellTestAccess::AdaptiveUiLayout(shell).toolButtonSize;
  const ImVec2 corner(
      static_cast<float>(palette.topLeft.x) + 8.0f + size - 5.0f,
      static_cast<float>((palette.topLeft.y + palette.bottomRight.y) * 0.5) + size * 0.5f - 5.0f);
  const auto click = [&](const ImVec2& position) {
    for (bool down : {false, true, false}) {
      RenderToolPaletteFrame(window, shell, origin, region, position, down);
    }
  };

  RenderToolPaletteFrame(window, shell, origin, region, ImVec2(-100, -100), false);
  click(corner);
  RenderToolPaletteFrame(window, shell, origin, region, corner, false, "selection-flyout.png");
  auto first = CurrentPopupFirstButtonCenter();
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  click(ImVec2(first->x, first->y + size + ImGui::GetStyle().ItemSpacing.y));
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsDirectSelect(shell));
  EXPECT_THAT(CurrentPopupFirstButtonCenter(), testing::Eq(std::nullopt));

  click(corner);
  RenderToolPaletteFrame(window, shell, origin, region, corner, false);
  first = CurrentPopupFirstButtonCenter();
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  click(*first);
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
}

TEST(EditorShellTest, ShapeToolShortcutsActivateEachShapeTool) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_M});
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Rectangle);
  DriveGlobalShortcut(shell, {ImGuiKey_L});
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Ellipse);
  DriveGlobalShortcut(shell, {ImGuiKey_Backslash});
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Line);
  DriveGlobalShortcut(shell, {ImGuiMod_Alt, ImGuiKey_M});
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Line)
      << "Option suppresses the shape shortcuts like every other tool shortcut";
}

// The shape slot shows the shape tool used last, and its flyout chooses among all three.
TEST(EditorShellTest, ShapeSlotShowsTheLastUsedToolAndItsFlyoutSwitchesTools) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Shape tool flyout",
      .initialWidth = 640,
      .initialHeight = 480,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  const ImVec2 origin(0, 0);
  const ImVec2 region(640, 480);
  const float size = EditorShellTestAccess::AdaptiveUiLayout(shell).toolButtonSize;
  const ImVec2 center = ToolbarSlotCenter(shell, origin, region, ToolbarSlot::Shape);
  const ImVec2 corner(center.x + size * 0.5f - 5.0f, center.y + size * 0.5f - 5.0f);
  const auto click = [&](const ImVec2& position) {
    for (bool down : {false, true, false}) {
      RenderToolPaletteFrame(window, shell, origin, region, position, down);
    }
  };
  RenderToolPaletteFrame(window, shell, origin, region, ImVec2(-100, -100), false);

  click(center);
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Rectangle)
      << "the slot starts on its first tool";
  DriveGlobalShortcut(shell, {ImGuiKey_Backslash});
  DriveGlobalShortcut(shell, {ImGuiKey_V});
  RenderToolPaletteFrame(window, shell, origin, region, ImVec2(-100, -100), false);
  ASSERT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Select);
  click(center);
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Line)
      << "the slot shows and activates the shape tool used last";

  click(corner);
  RenderToolPaletteFrame(window, shell, origin, region, corner, false, "shape-flyout.png");
  const std::optional<ImVec2> first = CurrentPopupFirstButtonCenter();
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  click(ImVec2(first->x, first->y + size + ImGui::GetStyle().ItemSpacing.y));
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Ellipse);
  EXPECT_THAT(CurrentPopupFirstButtonCenter(), testing::Eq(std::nullopt));
}

}  // namespace donner::editor
