#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/tests/EditorShellTestFixture.h"

namespace donner::editor {

TEST(EditorShellTest, ActiveDragDefersSidebarRefreshWakesUntilRelease) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(
                                R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
        <rect id="box" x="8" y="8" width="24" height="24" fill="red"/>
      </svg>)"));
  ASSERT_TRUE(shell.valid());
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));

  auto rect = EditorShellTestAccess::App(shell).document().document().querySelector("#box");
  ASSERT_TRUE(rect.has_value());
  EditorShellTestAccess::App(shell).setSelection(*rect);

  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  window.endFrame();
  const auto inspections = EditorShellTestAccess::LayerThumbnailCacheInspections(shell);
  ASSERT_GT(inspections, 0u);
  const auto refreshCount = EditorShellTestAccess::LayerThumbnailRefreshCount(shell);

  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(shell, Vector2d(16.0, 16.0),
                                                            Box2d::FromXYWH(8.0, 8.0, 24.0, 24.0)));
  ASSERT_TRUE(EditorShellTestAccess::SelectToolIsDragging(shell));
  EditorShellTestAccess::SetSidebarSnapshotRefreshPending(shell, true);

  for (int frame = 0; frame < 3; ++frame) {
    SCOPED_TRACE(frame);
    window.beginFrame();
    const auto wakeSerial = window.wakeEventLoopRequestSerialForTesting();
    EditorShellTestAccess::RenderSidebars(shell);
    EXPECT_EQ(window.wakeEventLoopRequestSerialForTesting(), wakeSerial);
    EXPECT_EQ(EditorShellTestAccess::LayerThumbnailCacheInspections(shell), inspections);
    EXPECT_EQ(EditorShellTestAccess::LayerThumbnailRefreshCount(shell), refreshCount);
    EXPECT_TRUE(EditorShellTestAccess::SidebarSnapshotRefreshPending(shell));
    window.endFrame();
  }

  ASSERT_TRUE(EditorShellTestAccess::MoveSelectedShapeDrag(shell, Vector2d(20.0, 20.0)));
  EditorShellTestAccess::EndSelectedShapeDrag(shell, Vector2d(20.0, 20.0));
  ASSERT_FALSE(EditorShellTestAccess::SelectToolIsDragging(shell));

  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EXPECT_GT(EditorShellTestAccess::LayerThumbnailCacheInspections(shell), inspections);
  EXPECT_GT(EditorShellTestAccess::LayerThumbnailRefreshCount(shell), refreshCount);
  window.endFrame();
}

TEST(EditorShellTest, AnimationPreviewDefersFontPreviewWorkUntilEditIsRestored) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::PrepareSingleFontPreviewRequest(shell, "Bebas Neue");
  const auto requested = EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.0);
  ASSERT_TRUE(EditorShellTestAccess::IsAnimationPreview(shell));
  ASSERT_FALSE(EditorShellTestAccess::AnimationResetPending(shell));
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), requested);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);
  EditorShellTestAccess::SetAnimationPreview(shell, false);
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), requested);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  EXPECT_GT(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), requested);
}

TEST(EditorShellTest, AnimationPreviewCancelsAndPreservesActiveFontPreview) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)"));
  ASSERT_TRUE(shell.valid());
  auto& worker = EditorShellTestAccess::Coordinator(shell).renderWorker();
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::seconds(5));
  EditorShellTestAccess::PrepareSingleFontPreviewRequest(shell, "Bebas Neue");
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  for (const tests::HangGuard guard;
       guard.active() && !worker.sampleThumbnailRenderStats().active;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(worker.sampleThumbnailRenderStats().active);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);
  for (const tests::HangGuard guard;
       guard.active() && worker.sampleThumbnailRenderStats().active;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_FALSE(worker.sampleThumbnailRenderStats().active);
  EXPECT_EQ(worker.sampleThumbnailRenderStats().cancelled, 1u);
  EXPECT_EQ(EditorShellTestAccess::CachedFontPreviewCount(shell), 0u);
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds(0));
  EditorShellTestAccess::SetAnimationPreview(shell, false);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  FormatBarFontPreview preview;
  for (const tests::HangGuard guard; guard.active() && !preview.available();) {
    EditorShellTestAccess::AdvanceVisiblePreviews(shell);
    preview = EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue");
    if (!preview.available()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  EXPECT_TRUE(preview.available()) << "Returning to Edit must resume the cancelled font preview";
}

TEST(EditorShellTest, TextFormatBarPrewarmsCatalogFamilyInItsOwnFace) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)"));
  ASSERT_TRUE(shell.valid());
  EXPECT_EQ(EditorShellTestAccess::CachedFontPreviewCount(shell), 0u)
      << "Background previews must leave construction responsive";

  EditorShellTestAccess::RequestFontPreviews(shell, {"Bebas Neue"});
  FormatBarFontPreview preview;
  for (const tests::HangGuard guard; guard.active() && !preview.available();) {
    EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
    preview = EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue");
    if (!preview.available()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  EXPECT_TRUE(preview.available());
  EXPECT_EQ(EditorShellTestAccess::CachedFontPreviewCount(shell), 1u);
  EXPECT_EQ(preview.width, 196.0f);
  EXPECT_EQ(preview.height, 24.0f);
}

TEST(EditorShellTest, FontPreviewWarmsFromDiskBeforeWorkerRender) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  const auto cachePath =
      std::filesystem::temp_directory_path() /
      ("donner-preview-warm-" + std::to_string(reinterpret_cast<std::uintptr_t>(&window)));
  std::filesystem::create_directories(cachePath);
  auto options = OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  options.editorBuildInfo = "test-build\ntest-commit\n";
  options.fontPreviewCachePath = cachePath.string();
  {
    EditorShell shell(window, options);
    ASSERT_TRUE(shell.valid());
    EditorShellTestAccess::RequestFontPreviews(shell, {"Bebas Neue"});
    FormatBarFontPreview preview;
    for (const tests::HangGuard guard; guard.active() && !preview.available();) {
      EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
      preview = EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue");
      if (!preview.available()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    }
    ASSERT_TRUE(preview.available());
    const auto dependencies = EditorShellTestAccess::FontPreviewDependencies(shell, "Bebas Neue");
    ASSERT_EQ(dependencies.size(), 1u);
    EXPECT_EQ(dependencies.front().family, "bebas neue");
    EXPECT_FALSE(dependencies.front().availability.contentId.empty());
  }
  std::size_t svgCount = 0;
  for (const auto& entry : std::filesystem::directory_iterator(cachePath)) {
    if (entry.path().extension() == ".svg") {
      ++svgCount;
    }
  }
  EXPECT_EQ(svgCount, 1u);

  {
    EditorShell shell(window, options);
    ASSERT_TRUE(shell.valid());
    EditorShellTestAccess::RequestFontPreviews(shell, {"Bebas Neue"});
    EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
    EXPECT_EQ(EditorShellTestAccess::CachedFontPreviewCount(shell), 1u);
    EXPECT_TRUE(EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue").available());
  }
  std::filesystem::remove_all(cachePath);
}

TEST(EditorShellTest, PrivateUiRenderHelpersCoverPaneToolbarAndPanelStates) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImTextureID fontTextureBeforeSecondShell = 0;
  // INVARIANT: Run the collapsed-pane frame before ending the first shell and opening the
  // invalid document in the same window.
  {
    EditorShell shell(window, OptionsWithSource(kReferencedSvg));
    ASSERT_TRUE(shell.valid());
    auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
    ASSERT_TRUE(target.has_value());
    EditorShellTestAccess::App(shell).setSelection(*target);
    EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

    if (!ImGui::GetIO().Fonts->IsBuilt()) {
      ImGui::GetIO().Fonts->Build();
    }
    window.beginFrame();
    ImGuiIO& io = ImGui::GetIO();
    ASSERT_FALSE(io.Fonts->Fonts.empty());
    EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f, /*paneHeight=*/180.0f,
                                            /*paneWidth=*/260.0f, io.Fonts->Fonts[0]);

    ImGui::SetNextWindowPos(ImVec2(280.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(340.0f, 220.0f), ImGuiCond_Always);
    ImGui::Begin("EditorShellPrivateUiHost", nullptr, kHostFlags);
    EditorShellTestAccess::RenderFillStrokeToolbarWidget(shell);
    EditorShellTestAccess::RenderLayerPanelContents(shell);
    ImGui::End();

    EditorShellTestAccess::RenderSourcePaneSplitter(shell, /*windowWidth=*/640.0f,
                                                    /*paneOriginY=*/0.0f, /*paneHeight=*/220.0f,
                                                    /*sourcePaneWidth=*/260.0f);
    window.endFrame();
    fontTextureBeforeSecondShell = ImGui::GetIO().Fonts->TexID;
    ASSERT_NE(fontTextureBeforeSecondShell, 0u);

    EditorShellTestAccess::SetSourcePaneVisible(shell, false);
    EditorShellTestAccess::SetSourceFocusMode(shell, true);

    if (!ImGui::GetIO().Fonts->IsBuilt()) {
      ImGui::GetIO().Fonts->Build();
    }
    window.beginFrame();
    EditorShellTestAccess::RenderSourcePaneSplitter(shell, /*windowWidth=*/640.0f,
                                                    /*paneOriginY=*/0.0f, /*paneHeight=*/220.0f,
                                                    /*sourcePaneWidth=*/0.0f);
    window.endFrame();

    EXPECT_TRUE(shell.valid());
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>"));
  ASSERT_TRUE(invalidShell.valid());
  EXPECT_EQ(ImGui::GetIO().Fonts->TexID, fontTextureBeforeSecondShell)
      << "A second shell sharing the ImGui context must reuse its font atlas.";

  if (!ImGui::GetIO().Fonts->IsBuilt()) {
    ImGui::GetIO().Fonts->Build();
  }
  window.beginFrame();
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(240.0f, 80.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellInvalidToolbarHost", nullptr, kHostFlags);
  EditorShellTestAccess::RenderFillStrokeToolbarWidget(invalidShell);
  EditorShellTestAccess::RenderLayerPanelContents(invalidShell);
  ImGui::End();
  window.endFrame();

  EXPECT_TRUE(invalidShell.valid());
}

TEST(EditorShellTest, SecondShellReusesAtlasFontsWithoutRenaming) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: The atlas belongs to the window, so font pointers remain valid after the first
  // shell ends. Construct the second shell only after releasing the shared render device.
  ImFontAtlas& atlas = *ImGui::GetIO().Fonts;
  int fontCount = 0;
  ImFont* codeFont = nullptr;
  ImFont* uiBoldFont = nullptr;
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg));
    ASSERT_TRUE(shell.valid());
    fontCount = atlas.Fonts.size();
    ASSERT_GT(fontCount, 0);
    codeFont = EditorShellTestAccess::CodeFont(shell);
    ASSERT_NE(codeFont, nullptr);
    uiBoldFont = EditorShellTestAccess::UiBoldFont(shell);
  }

  EditorShell second(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(second.valid());
  EXPECT_EQ(atlas.Fonts.size(), fontCount)
      << "A second shell must reuse the atlas fonts, not insert duplicates";
  EXPECT_EQ(EditorShellTestAccess::CodeFont(second), codeFont);
  EXPECT_EQ(EditorShellTestAccess::UiBoldFont(second), uiBoldFont);

  for (ImFont* font : atlas.Fonts) {
    ASSERT_NE(font, nullptr);
    ASSERT_NE(font->ConfigData, nullptr);
    for (int i = 0; i < font->ConfigDataCount; ++i) {
      const std::string name = font->ConfigData[i].Name;
      EXPECT_EQ(name.find("Donner"), std::string::npos)
          << "Editor fonts must keep their original ImGui names, found: " << name;
    }
  }

  ASSERT_EQ(codeFont->ConfigDataCount, 2);
  EXPECT_TRUE(codeFont->ConfigData[1].MergeMode)
      << "The code font must keep its merged symbol range";
}

// INVARIANT: The constructor must not submit to the worker-owned device. UI-device submits
// also come from icon rasterization, so they cannot identify cursor work alone.
TEST(EditorShellTest, CursorRasterizationUsesOnlyTheUiDevice) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ASSERT_NE(window.geodeDevice(), nullptr);
  ASSERT_NE(window.geodeFramebufferDevice(), nullptr);
  const std::uint64_t primaryBefore = window.geodeDevice()->runtimeDevice().lastSubmittedSerial();

  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg));
    ASSERT_TRUE(shell.valid());
#ifndef __EMSCRIPTEN__
    ASSERT_THAT(EditorShellTestAccess::RotateCursorSetValid(shell), testing::IsFalse());
    // Complete a UI-only frame. Running the document renderer here would legitimately
    // advance the worker device and make this ownership test ambiguous.
    window.beginFrame();
    window.endFrame();
    const tests::HangGuard guard;
    while (!window.lastFullyPresentedDocumentFrame().has_value() && guard.active()) {
      window.pollIdleGpu();
    }
    ASSERT_THAT(window.lastFullyPresentedDocumentFrame(), testing::Optional(testing::_));
    EditorShellTestAccess::InitializeDeferredNativeCursors(shell);
    EXPECT_THAT(EditorShellTestAccess::RotateCursorSetValid(shell), testing::IsFalse());
    EditorShellTestAccess::InitializeDeferredNativeCursors(shell);
    EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 1);
#endif
    ASSERT_TRUE(EditorShellTestAccess::RotateCursorSetValid(shell));
  }

  EXPECT_EQ(window.geodeDevice()->runtimeDevice().lastSubmittedSerial(), primaryBefore)
      << "cursor setup rendered on the render worker's device from the UI thread";
}

#ifndef __EMSCRIPTEN__
// The editor application asks for the filter programs ahead of the first filter: the window's
// context has them once the shell exists, and the render worker's gets them while the worker is
// idle. A shell that was not asked leaves both contexts without them.
TEST(EditorShellTest, FilterProgramsArePreparedOnlyWhenAsked) {
  for (const bool prepare : {false, true}) {
    SCOPED_TRACE(prepare ? "asked" : "default");
    gui::EditorWindow& window = AcquireReusableHiddenWindow();
    if (!window.valid()) {
      GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
    }
    EditorShellOptions options = OptionsWithSource(kInitialSvg);
    options.prepareFilterPrograms = prepare;
    EditorShell shell(window, std::move(options));
    ASSERT_TRUE(shell.valid());
    EXPECT_EQ(window.geodeDevice()->filterEngineIfBuilt(), nullptr)
        << "the worker rendered nothing yet";
    EXPECT_EQ(window.geodeFramebufferDevice()->filterEngineIfBuilt() != nullptr, prepare);

    ASSERT_NO_FATAL_FAILURE(RunIdleFramesToQuiescence(window, shell, 3));
    for (const tests::HangGuard guard;
         prepare && window.geodeDevice()->filterEngineIfBuilt() == nullptr && guard.active();) {
      RunShellFrame(window, shell);
    }
    EXPECT_EQ(window.geodeDevice()->filterEngineIfBuilt() != nullptr, prepare);
    EXPECT_EQ(window.geodeFramebufferDevice()->filterEngineIfBuilt() != nullptr, prepare);
  }
}

// Closing the editor while the worker still builds the programs must not wait for all of them or
// fail.
TEST(EditorShellTest, ClosingWhileFilterProgramsAreBuiltIsClean) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  std::atomic<bool> stepStarted{false};
  std::promise<void> closing;
  std::shared_future<void> closingStarted = closing.get_future().share();
  {
    EditorShellOptions options = OptionsWithSource(kInitialSvg);
    options.prepareFilterPrograms = true;
    EditorShell shell(window, std::move(options));
    ASSERT_TRUE(shell.valid());
    // The step the option installs, held until the shell is about to close.
    EditorShellTestAccess::Coordinator(shell).renderWorker().setIdleWarmup(
        [context = window.geodeDevice(), &stepStarted, closingStarted] {
          stepStarted.store(true, std::memory_order_release);
          closingStarted.wait();
          return context->buildFilterEngineStep();
        });
    for (const tests::HangGuard guard;
         !stepStarted.load(std::memory_order_acquire) && guard.active();) {
      RunShellFrame(window, shell);
    }
    EXPECT_TRUE(stepStarted.load(std::memory_order_acquire))
        << "Premise: the worker must be building a program when the shell closes";
    closing.set_value();
  }
  EXPECT_FALSE(window.geodeDevice()->isDeviceLost());

  // The next shell on the window finds the context usable and completes what the first one left.
  (void)window.geodeDevice()->filterEngine();
  EXPECT_NE(window.geodeDevice()->filterEngineIfBuilt(), nullptr);
  EditorShell next(window, OptionsWithSource(kInitialSvg));
  EXPECT_TRUE(next.valid());
  ASSERT_NO_FATAL_FAILURE(RunIdleFramesToQuiescence(window, next, 1));
}
#endif

// INVARIANT: Two live shells would drive a single window's render device from two threads.
// Reject the second construction before corruption and allow reuse after shutdown.
TEST(EditorShellDeathTest, SecondLiveShellOverOneWindowAborts) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EXPECT_FALSE(window.hasAttachedShell());
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg));
    ASSERT_TRUE(shell.valid());
    EXPECT_TRUE(window.hasAttachedShell());
    EXPECT_DEATH(
        { EditorShell second(window, OptionsWithSource(kInitialSvg)); },
        "hosts at most one live EditorShell");
  }
  EXPECT_FALSE(window.hasAttachedShell());

  EditorShell next(window, OptionsWithSource(kInitialSvg));
  EXPECT_TRUE(next.valid());
  EXPECT_TRUE(window.hasAttachedShell());
}

TEST(EditorShellTest, SourcePaneSplitterDragCollapsesPane) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);

  const Box2d sourceRect = RenderSourcePaneSplitterFrame(
      window, shell, /*sourcePaneWidth=*/260.0f, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  const ImVec2 sourceCenter(
      static_cast<float>((sourceRect.topLeft.x + sourceRect.bottomRight.x) * 0.5),
      static_cast<float>((sourceRect.topLeft.y + sourceRect.bottomRight.y) * 0.5));
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f, sourceCenter,
                                /*mouseDown=*/true);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f,
                                ImVec2(sourceCenter.x - 120.0f, sourceCenter.y),
                                /*mouseDown=*/true);

  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
}

TEST(EditorShellTest, SourcePaneSplitterDragExpandsVisiblePane) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourcePaneWidth(shell, 260.0f);
  const Box2d sourceRect = RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f,
                                                         ImVec2(-100.0f, -100.0f),
                                                         /*mouseDown=*/false,
                                                         /*windowWidth=*/1000.0f);
  const ImVec2 sourceCenter(
      static_cast<float>((sourceRect.topLeft.x + sourceRect.bottomRight.x) * 0.5),
      static_cast<float>((sourceRect.topLeft.y + sourceRect.bottomRight.y) * 0.5));
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f, sourceCenter,
                                /*mouseDown=*/true, /*windowWidth=*/1000.0f);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f,
                                ImVec2(sourceCenter.x + 80.0f, sourceCenter.y),
                                /*mouseDown=*/true, /*windowWidth=*/1000.0f);

  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
  EXPECT_GT(EditorShellTestAccess::SourcePaneWidth(shell), 260.0f);
}

TEST(EditorShellTest, SourcePaneRevealRailOpensOnClick) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));

  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/0.0f, ImVec2(-100.0f, -100.0f),
                                /*mouseDown=*/false);
  const ImVec2 center(16.0f, 110.0f);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/0.0f, center,
                                /*mouseDown=*/false);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/0.0f, center,
                                /*mouseDown=*/true);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/0.0f, center,
                                /*mouseDown=*/false);

  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
}

TEST(EditorShellTest, FillStrokeToolbarMouseHitTestingCoversChipsSwatchesAndTooltips) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kPaintToolbarSvg, "paint_toolbar.svg"));
  ASSERT_TRUE(shell.valid());
  svg::SVGDocument& document = EditorShellTestAccess::App(shell).document().document();

  auto selectById = [&](std::string_view id) {
    std::optional<svg::SVGElement> element = document.querySelector("#" + std::string(id));
    ASSERT_TRUE(element.has_value()) << id;
    EditorShellTestAccess::App(shell).setSelection(*element);
  };

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  constexpr ImVec2 kStrokeChip(98.0f, 72.0f);
  constexpr ImVec2 kFillChip(98.0f, 49.0f);
  constexpr ImVec2 kStrokeSwatchOnly(57.0f, 76.0f);
  constexpr ImVec2 kFillSwatchOnly(28.0f, 48.0f);
  constexpr ImVec2 kWidgetBackground(88.0f, 80.0f);

  selectById("local");
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  EditorShellTestAccess::SetSourcePaneVisible(shell, false);
  ClickToolbar(window, shell, kCursor, kFillChip);
  ClickToolbar(window, shell, kCursor, kStrokeChip);
  RenderToolbarFrame(window, shell, kCursor, kStrokeChip, /*mouseDown=*/false);
  ClickToolbar(window, shell, kCursor, kFillSwatchOnly);
  ClickToolbar(window, shell, kCursor, kStrokeSwatchOnly);
  ClickToolbar(window, shell, kCursor, kWidgetBackground);

  for (std::string_view id : {"missing", "contextual", "styled-none-attribute", "external"}) {
    selectById(id);
    RenderToolbarFrame(window, shell, kCursor, kFillChip, /*mouseDown=*/false);
  }

  EXPECT_TRUE(shell.valid());
}

struct PaintSwapFallbackCase {
  const char* name;
  const char* value;
  const char* reference = "#missing";
};

class PaintSwapFallbackTest : public testing::TestWithParam<PaintSwapFallbackCase> {};

TEST_P(PaintSwapFallbackTest, ToolbarSwapPreservesPaintAndSourceRoundTrip) {
  const PaintSwapFallbackCase testCase = GetParam();
  const auto sourceFor = [](std::string_view fill, std::string_view stroke) {
    return std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" )") +
           R"(color="#336699"><defs><linearGradient id="paint">)" +
           R"(<stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/>)" +
           R"(</linearGradient></defs><rect id="target" x="12" y="12" width="40" height="40" )" +
           R"(stroke-width="4" fill=")" + std::string(fill) + R"(" stroke=")" +
           std::string(stroke) + R"("/></svg>)";
  };
  const std::string referencedPaint =
      std::string("url(") + testCase.reference + ")" +
      (std::string_view(testCase.value).empty() ? "" : std::string(" ") + testCase.value);
  const std::string initialSource = sourceFor(referencedPaint, "blue");
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(initialSource, "paint_fallback.svg"));
  ASSERT_EQ(shell.valid(), true);
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.setSelection(*target);
  svg::Renderer actualRenderer;
  actualRenderer.draw(document);
  const svg::RendererBitmap before = actualRenderer.takeSnapshot();
  const svg::PaintServer initialFill = target->getComputedStyle().fill.get().value();
  const svg::PaintServer initialStroke = target->getComputedStyle().stroke.get().value();

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  const auto layout = internal::ComputeFillStrokeWidgetLayout(kCursor, ImVec2(138.0f, 70.0f));
  const ImVec2 swapCenter((layout.swapMin.x + layout.swapMax.x) * 0.5f,
                          (layout.swapMin.y + layout.swapMax.y) * 0.5f);
  ClickToolbar(window, shell, kCursor, swapCenter);
  actualRenderer.draw(document);
  EXPECT_THAT(target->getComputedStyle().fill.get(), testing::Optional(initialStroke));
  EXPECT_THAT(target->getComputedStyle().stroke.get(), testing::Optional(initialFill));

  EditorApp expected;
  ASSERT_EQ(expected.loadFromString(sourceFor("blue", referencedPaint)), true);
  svg::Renderer expectedRenderer;
  expectedRenderer.draw(expected.document().document());
  tests::CompareBitmapToBitmap(actualRenderer.takeSnapshot(), expectedRenderer.takeSnapshot(),
                               std::string("paint_swap_") + testCase.name,
                               tests::PixelmatchIdentityParams());

  EditorApp roundTrip;
  ASSERT_EQ(roundTrip.loadFromString(document.source()), true);
  const auto reparsed = roundTrip.document().document().querySelector("#target");
  ASSERT_THAT(reparsed, testing::Ne(std::nullopt));
  EXPECT_THAT(reparsed->getComputedStyle().fill.get(), testing::Optional(initialStroke));
  EXPECT_THAT(reparsed->getComputedStyle().stroke.get(), testing::Optional(initialFill));

  ClickToolbar(window, shell, kCursor, swapCenter);
  actualRenderer.draw(document);
  EXPECT_THAT(target->getComputedStyle().fill.get(), testing::Optional(initialFill));
  EXPECT_THAT(target->getComputedStyle().stroke.get(), testing::Optional(initialStroke));
  tests::CompareBitmapToBitmap(actualRenderer.takeSnapshot(), before,
                               std::string("paint_swap_back_") + testCase.name,
                               tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(
    UnresolvedPaint, PaintSwapFallbackTest,
    testing::Values(PaintSwapFallbackCase{"red", "red"},
                    PaintSwapFallbackCase{"alpha", "#33669980"},
                    PaintSwapFallbackCase{"displayP3", "color(display-p3 0 1 0)"},
                    PaintSwapFallbackCase{"currentColor", "currentColor"},
                    PaintSwapFallbackCase{"none", "none"},
                    PaintSwapFallbackCase{"referenceOnly", "", "#paint"}),
    [](const testing::TestParamInfo<PaintSwapFallbackCase>& info) { return info.param.name; });

TEST(EditorShellTest, ToolbarShowsTheCurrentColorOfTheSelectedElement) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" color="#c81e5a">
<rect id="target" width="40" height="40" color="#2864d2" fill="currentColor"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource, "toolbar_current_color.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  constexpr ImU32 kOwnColor = IM_COL32(0x28, 0x64, 0xd2, 255);
  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100, -100), /*mouseDown=*/false);
  EXPECT_THAT(DrawDataContainsColor(kOwnColor), testing::IsFalse());

  app.setSelection(*target);
  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100, -100), /*mouseDown=*/false);
  EXPECT_THAT(DrawDataContainsColor(kOwnColor), testing::IsTrue());
}

struct SwapAuthoredColorCase {
  std::string name;
  std::string attributes;      //!< Paint of the element before the swap.
  std::string expectedFill;    //!< Declaration after the swap.
  std::string expectedStroke;  //!< Declaration after the swap.
};

std::ostream& operator<<(std::ostream& os, const SwapAuthoredColorCase& testCase) {
  return os << testCase.attributes << " -> " << testCase.expectedFill << "; "
            << testCase.expectedStroke;
}

class SwapAuthoredColorTest : public testing::TestWithParam<SwapAuthoredColorCase> {};

TEST_P(SwapAuthoredColorTest, ToolbarSwapKeepsAuthoredColors) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  const std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="12" y="12" width="40" height="40" )svg" +
      GetParam().attributes + "/>\n</svg>";
  EditorShell shell(window, OptionsWithSource(source, "paint_swap_authored_color.svg"));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const std::string before(document.source());
  app.setSelection(*target);

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  const auto layout = internal::ComputeFillStrokeWidgetLayout(kCursor, ImVec2(138.0f, 70.0f));
  const ImVec2 swapCenter((layout.swapMin.x + layout.swapMax.x) * 0.5f,
                          (layout.swapMin.y + layout.swapMax.y) * 0.5f);
  RenderToolbarFrame(window, shell, kCursor, swapCenter, /*mouseDown=*/false);
  EXPECT_THAT(document.source(), testing::Eq(before)) << "showing a swatch must not edit a color";

  ClickToolbar(window, shell, kCursor, swapCenter);
  EXPECT_THAT(target->getAttribute("style"),
              testing::Optional(testing::ResultOf(
                  [](const RcString& style) { return std::string(style); },
                  testing::AllOf(testing::HasSubstr(GetParam().expectedFill),
                                 testing::HasSubstr(GetParam().expectedStroke)))));

  app.undo();
  app.flushFrame();
  EXPECT_THAT(document.source(), testing::Eq(before));
}

INSTANTIATE_TEST_SUITE_P(
    AuthoredColor, SwapAuthoredColorTest,
    testing::Values(SwapAuthoredColorCase{"WideGamut",
                                          R"svg(fill="oklch(0.7 40% 150deg / 0.5)"
                                 style="stroke: color(display-p3 0 1 none)")svg",
                                          "fill: color(display-p3 0 1 none)",
                                          "stroke: oklch(0.7 40% 150deg / 0.5)"},
                    // Without the comment, the first two numbers would join into one.
                    SwapAuthoredColorCase{"CommentBetweenNumbers",
                                          R"svg(fill="rgb(255/**/0 0)" stroke="blue")svg",
                                          "fill: blue", "stroke: #ff0000"}),
    [](const testing::TestParamInfo<SwapAuthoredColorCase>& info) { return info.param.name; });

TEST(EditorShellTest, FillStrokeSwapAppearanceDoesNotTrackWorkerBusyState) {
  for (const bool preview : {false, true}) {
    SCOPED_TRACE(preview);
    gui::EditorWindow& window = AcquireReusableHiddenWindow();
    ASSERT_THAT(window.valid(), testing::IsTrue());
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "animation_toolbar.svg"));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0, 0, 120, 80));
    EditorShellTestAccess::SetAnimationPreview(shell, preview);
    constexpr ImVec2 kCursor(20.0f, 40.0f);
    constexpr ImU32 kEnabledSwap = IM_COL32(215, 222, 232, 255);
    constexpr ImU32 kDisabledSwap = IM_COL32(120, 126, 134, 255);
    const auto checkAppearance = [&] {
      EXPECT_THAT(DrawDataContainsColor(kEnabledSwap), testing::Eq(!preview));
      EXPECT_THAT(DrawDataContainsColor(kDisabledSwap), testing::Eq(preview));
    };
    RenderToolbarFrame(window, shell, kCursor, ImVec2(-100, -100), false);
    checkAppearance();
    RenderWorker& renderer = shell.renderWorkerForReplay();
    renderer.setReplayDocumentAccessBlockedForTesting(true);
    EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(0));
    ASSERT_THAT(renderer.isBusy(), testing::IsTrue());
    RenderToolbarFrame(window, shell, kCursor, ImVec2(-100, -100), false);
    checkAppearance();
    renderer.setReplayDocumentAccessBlockedForTesting(false);
    renderer.cancelInFlight();
    ASSERT_THAT(tests::WaitForNoRenderInFlight(renderer), testing::IsTrue());
    std::ignore = renderer.pollResult();
    RenderToolbarFrame(window, shell, kCursor, ImVec2(-100, -100), false);
    checkAppearance();
  }
}

TEST(EditorShellTest, FillStrokeToolbarKeepsChosenPaintVisibleWhileRendererIsBusy) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  std::optional<svg::SVGElement> target =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  constexpr std::string_view kDifferentAuthoringFill = "#ff00aa";
  EditorShellTestAccess::App(shell).setActiveFill(kDifferentAuthoringFill);
  constexpr ImVec2 kCursor(20.0f, 40.0f);
  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  const std::uint64_t liveSelectionReadsBeforeHandoff =
      EditorShellTestAccess::ToolbarLiveSelectionIdentityReads(shell);
  RenderWorker& renderer =
      EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(500));
  ASSERT_TRUE(renderer.isBusy());

  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  EXPECT_EQ(EditorShellTestAccess::ToolbarLiveSelectionIdentityReads(shell),
            liveSelectionReadsBeforeHandoff)
      << "A busy toolbar frame must reuse the pre-handoff selection identity without resolving "
         "the worker-owned registry";
  EXPECT_TRUE(DrawDataContainsColor(IM_COL32(0x33, 0x66, 0xcc, 0xff)))
      << "The selected element's fill swatch must not change while its render is in flight";
  EXPECT_FALSE(DrawDataContainsColor(IM_COL32(0xff, 0x00, 0xaa, 0xff)))
      << "A busy frame must not replace the selected fill with the authoring fill";

  renderer.cancelInFlight();
  EXPECT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  std::ignore = renderer.pollResult();
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(0));
}

TEST(EditorShellTest, ReplayCostEstimatesReadTheDocumentWhileTheWorkerRendersIt) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  RenderWorker& renderer =
      EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(20));
  ASSERT_TRUE(renderer.isBusy());

  // INVARIANT: Replay's per-frame estimator reads the document while the worker can prepare it.
  // It must take the same document guard as other readers.
  int estimates = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  do {
    const repro::ReplayInputFrameCost cost =
        shell.estimateReplayInputCostForTesting(repro::ReproFrame{});
    EXPECT_TRUE(cost.valid);
    ++estimates;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  } while (!renderer.waitUntilNoRenderInFlightForTesting(std::chrono::steady_clock::now()) &&
           std::chrono::steady_clock::now() < deadline);

  EXPECT_THAT(estimates, testing::Gt(0));
  EXPECT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  std::ignore = renderer.pollResult();
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(0));
}

TEST(EditorShellTest, FillStrokeToolbarStaysVisuallyStableDuringShapeDrag) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  std::optional<svg::SVGElement> target =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(20.0, 20.0), Box2d::FromXYWH(10.0, 12.0, 40.0, 24.0)));

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  constexpr ImU32 kEnabledSwap = IM_COL32(215, 222, 232, 255);
  constexpr ImU32 kDisabledSwap = IM_COL32(120, 126, 134, 255);
  const auto expectStableDragChrome = [&]() {
    EXPECT_TRUE(DrawDataContainsColor(kDisabledSwap));
    EXPECT_FALSE(DrawDataContainsColor(kEnabledSwap));
    EXPECT_TRUE(DrawDataContainsColor(IM_COL32(255, 0, 0, 255))) << "Fill swatch changed";
    EXPECT_TRUE(DrawDataContainsColor(IM_COL32(0, 0, 255, 255))) << "Stroke swatch changed";
  };

  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  expectStableDragChrome();
}

TEST(EditorShellTest, FillStrokeToolbarCapturesNewSelectionBeforeFreezingShapeDrag) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window,
                    OptionsWithSource(kPaintSnapshotSelectionChangeSvg, "paint_selection.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  svg::SVGDocument& document = EditorShellTestAccess::App(shell).document().document();
  std::optional<svg::SVGElement> first = document.querySelector("#first");
  std::optional<svg::SVGElement> second = document.querySelector("#second");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  EditorShellTestAccess::App(shell).setSelection(*first);
  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  ASSERT_TRUE(DrawDataContainsColor(IM_COL32(255, 0, 0, 255)));

  EditorShellTestAccess::App(shell).setSelection(*second);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(75.0, 20.0), Box2d::FromXYWH(65.0, 12.0, 40.0, 24.0)));
  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);

  EXPECT_TRUE(DrawDataContainsColor(IM_COL32(0, 0, 255, 255)))
      << "The drag must freeze the newly selected element's fill";
  EXPECT_FALSE(DrawDataContainsColor(IM_COL32(255, 0, 0, 255)))
      << "The drag must not replay the previous selection's fill";
}

TEST(EditorShellTest, ToolPaletteSelectCommitsOpenPenPath) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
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

  constexpr ImVec2 kPaneOrigin(20.0f, 30.0f);
  constexpr ImVec2 kContentRegion(400.0f, 260.0f);
  const Box2d palette =
      EditorShellTestAccess::ToolPaletteScreenRect(shell, kPaneOrigin, kContentRegion);
  const ImVec2 selectCenter(static_cast<float>(palette.topLeft.x + 20.0),
                            static_cast<float>(palette.topLeft.y + 20.0));

  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion,
                         ImVec2(selectCenter.x, selectCenter.y), /*mouseDown=*/false);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, selectCenter,
                         /*mouseDown=*/false);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, selectCenter,
                         /*mouseDown=*/true);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, selectCenter,
                         /*mouseDown=*/false);

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, HighlightSelectionSourceHandlesTextOriginAndClearedSelection) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  EditorShellTestAccess::SetSourceSelectionOriginatedInText(shell, true);
  EditorShellTestAccess::App(shell).setSelection(*target);

  EXPECT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  EXPECT_FALSE(EditorShellTestAccess::SourceSelectionOriginatedInText(shell));
  EXPECT_FALSE(EditorShellTestAccess::PreserveSourceEditFocusCursor(shell));
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).hasFocusPartition());

  EXPECT_FALSE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));

  EditorShellTestAccess::App(shell).clearSelection();
  EXPECT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  EXPECT_FALSE(EditorShellTestAccess::Source(shell).hasFocusPartition());
}

TEST(EditorShellTest, HighlightSelectionSourceClearsStalePreserveFlag) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  ASSERT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));

  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  EditorShellTestAccess::SetPreserveSourceEditFocusCursor(shell, true);

  EXPECT_FALSE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  EXPECT_FALSE(EditorShellTestAccess::PreserveSourceEditFocusCursor(shell));
}

TEST(EditorShellTest, ReferenceHighlightActiveAndChipRectUseSelectionBoundsCache) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  ASSERT_GT(EditorShellTestAccess::DisplayedSelectionBoundsCount(shell), 0u);
  EditorShellTestAccess::RefreshReferenceHighlightSummaryIfNeeded(shell);

  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightElements(shell).empty());
  EditorShellTestAccess::SetReferenceHighlightActive(shell, true);
  EXPECT_EQ(EditorShellTestAccess::ReferenceHighlightElements(shell).size(), 2u);
  EXPECT_EQ(EditorShellTestAccess::CombinedSourcePreviewElements(shell).size(), 2u);

  const std::optional<Box2d> chipRect =
      EditorShellTestAccess::ReferenceHighlightChipScreenRect(shell, "refs 2");
  ASSERT_TRUE(chipRect.has_value());
  EXPECT_GT(chipRect->width(), 0.0);
  EXPECT_GT(chipRect->height(), 0.0);
  EXPECT_GE(chipRect->topLeft.x, shell.viewportForReadback().imageScreenRect().topLeft.x);
  EXPECT_GE(chipRect->topLeft.y, shell.viewportForReadback().imageScreenRect().topLeft.y);
}

TEST(EditorShellTest, ReferenceHighlightChipRendersHoverAndClickStates) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  ASSERT_GT(EditorShellTestAccess::DisplayedSelectionBoundsCount(shell), 0u);
  EditorShellTestAccess::RefreshReferenceHighlightSummaryIfNeeded(shell);

  const std::optional<Box2d> chipRect =
      EditorShellTestAccess::ReferenceHighlightChipScreenRect(shell, "-> 2");
  ASSERT_TRUE(chipRect.has_value());
  const ImVec2 chipCenter(
      static_cast<float>((chipRect->topLeft.x + chipRect->bottomRight.x) * 0.5),
      static_cast<float>((chipRect->topLeft.y + chipRect->bottomRight.y) * 0.5));

  RenderReferenceHighlightChipFrame(window, shell, chipCenter, /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightChipHovered(shell));
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightActive(shell));

  RenderReferenceHighlightChipFrame(window, shell, chipCenter, /*mouseDown=*/true);
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightActive(shell));
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightElements(shell).empty());

  RenderReferenceHighlightChipFrame(window, shell, ImVec2(-100.0f, -100.0f),
                                    /*mouseDown=*/false);
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightChipHovered(shell));
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightActive(shell));
}

namespace {

bool DrawDataContainsPositionChip(EditorShell& shell, const Box2d& documentBounds,
                                  const ViewportState& viewport) {
  const std::string label = internal::SelectionPositionChipLabel(documentBounds);
  const auto rect = EditorShellTestAccess::SelectionSizeChipScreenRect(
      shell, label, viewport.documentToScreen(documentBounds.topLeft));
  if (!rect.has_value() || ImGui::GetDrawData() == nullptr) {
    return false;
  }
  ImFont* font = EditorShellTestAccess::SelectionChipFont(shell);
  ImDrawList expected(ImGui::GetDrawListSharedData());
  expected._ResetForNewFrame();
  expected.PushClipRectFullScreen();
  expected.PushTextureID(font->ContainerAtlas->TexID);
  expected.AddText(font, std::max(13.0f, ImGui::GetFontSize() - 2.0f),
                   ImVec2(static_cast<float>(rect->topLeft.x) + 6.0f,
                          static_cast<float>(rect->topLeft.y) + 3.0f),
                   IM_COL32_WHITE, label.c_str());
  expected.PopTextureID();
  expected.PopClipRect();
  if (expected.VtxBuffer.empty()) {
    return false;
  }
  const auto sameGlyphVertex = [](const ImDrawVert& actual, const ImDrawVert& reference) {
    return actual.pos.x == reference.pos.x && actual.pos.y == reference.pos.y &&
           actual.uv.x == reference.uv.x && actual.uv.y == reference.uv.y;
  };
  const ImDrawData& actual = *ImGui::GetDrawData();
  for (int index = 0; index < actual.CmdListsCount; ++index) {
    const auto& vertices = actual.CmdLists[index]->VtxBuffer;
    if (std::search(vertices.begin(), vertices.end(), expected.VtxBuffer.begin(),
                    expected.VtxBuffer.end(), sameGlyphVertex) != vertices.end()) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST(EditorShellTest, TextMovePositionChipTracksPresentedBoundsWhileWorkerIsHeld) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Text move coordinate chip",
      .initialWidth = 960,
      .initialHeight = 720,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  ASSERT_THAT(window.valid(), testing::Eq(true));
  EditorShell shell(window, OptionsWithSource(
                                R"(<svg xmlns="http://www.w3.org/2000/svg" width="480" height="320">
        <rect width="480" height="320" fill="white"/>
        <text id="target" x="90" y="130" font-size="30">Move this text</text>
      </svg>)"));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(frame, nullptr);
  ASSERT_THAT(frame->selectionBounds(), testing::Not(testing::IsEmpty()));
  const Box2d originalBounds = CombinedSelectionBounds(frame->selectionBounds());
  const Vector2d start = (originalBounds.topLeft + originalBounds.bottomRight) * 0.5;
  const auto capture = [&](const Vector2d& point, bool pressed, std::string_view name) {
    shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
        .documentPoint = point, .leftMouseDown = true, .leftMousePressed = pressed});
    const svg::RendererBitmap bitmap = CaptureShellFrame(window, shell);
    const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    if (directory != nullptr && !name.empty()) {
      const auto path = std::filesystem::path(directory) / name;
      EXPECT_THAT(svg::RendererImageIO::writeRgbaPixelsToPngFile(
                      path.string().c_str(), bitmap.pixels, bitmap.dimensions.x,
                      bitmap.dimensions.y, bitmap.rowBytes / 4u),
                  testing::Eq(true));
    }
  };
  EditorShellTestAccess::HoldRenderResultsForPolls(shell, 64);
  capture(start, true, {});
  bool sawRetainedRaster = false;
  for (const Vector2d delta : {Vector2d(20.0, 12.0), Vector2d(40.0, 24.0), Vector2d(60.0, 36.0)}) {
    capture(start + delta, false, "text-drag-held.png");
    frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    ASSERT_NE(frame, nullptr);
    ASSERT_THAT(frame->selectionBounds(), testing::Not(testing::IsEmpty()));
    ASSERT_THAT(shell.layerInspectorStatusForReadback().activeDragPreview,
                testing::Optional(testing::_));
    sawRetainedRaster |= !frame->followsPointer();
    const Box2d bounds = CombinedSelectionBounds(frame->selectionBounds());
    EXPECT_THAT(DrawDataContainsPositionChip(shell, bounds, frame->viewport()), testing::Eq(true))
        << "The actual chip glyphs must show " << internal::SelectionPositionChipLabel(bounds)
        << " at the same bounds as the presented text; followsPointer=" << frame->followsPointer();
  }
  EXPECT_THAT(sawRetainedRaster, testing::Eq(true))
      << "The regression must exercise held text pixels, rather than only an affine tile preview";
  EXPECT_GT(shell.renderWorkerForReplay().replayResultHoldPollCountForTesting(), 0u)
      << "A real worker result must be held during the observed motion frames";
  shell.renderWorkerForReplay().releaseReplayResultHoldForTesting();
  bool advanced = false;
  for (const tests::HangGuard guard; guard.active();) {
    capture(start + Vector2d(60.0, 36.0), false, {});
    if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline())) {
      break;
    }
    frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame != nullptr && !frame->selectionBounds().empty()) {
      const Box2d bounds = CombinedSelectionBounds(frame->selectionBounds());
      if (bounds.topLeft.x > originalBounds.topLeft.x + 50.0) {
        capture(start + Vector2d(60.0, 36.0), false, "text-drag-accepted.png");
        frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
        const Box2d acceptedBounds = CombinedSelectionBounds(frame->selectionBounds());
        EXPECT_THAT(DrawDataContainsPositionChip(shell, acceptedBounds, frame->viewport()),
                    testing::Eq(true));
        advanced = true;
        break;
      }
    }
  }
  EXPECT_THAT(advanced, testing::Eq(true))
      << "Accepted text pixels must advance the chip coordinates";
}

TEST(EditorShellTest, SelectionChipBoundsIgnoreUnpresentedGestureIntent) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  ASSERT_GT(EditorShellTestAccess::DisplayedSelectionBoundsCount(shell), 0u);

  const std::optional<Vector2d> baseAnchor =
      EditorShellTestAccess::SelectionChipAnchorScreen(shell);
  ASSERT_TRUE(baseAnchor.has_value());

  SelectTool::ActiveGesturePreview movePreview{
      .kind = SelectTool::ActiveGestureKind::Move,
      .startBoundsDoc = Box2d::FromXYWH(10.0, 12.0, 40.0, 24.0),
      .documentFromStartDocument = Transform2d::Translate(Vector2d(5.0, 7.0)),
  };
  const std::optional<Vector2d> moveAnchor =
      EditorShellTestAccess::SelectionChipAnchorScreen(shell, movePreview);
  const std::optional<Box2d> moveScreenBounds =
      EditorShellTestAccess::SelectionChipScreenBounds(shell, movePreview);
  ASSERT_TRUE(moveAnchor.has_value());
  ASSERT_TRUE(moveScreenBounds.has_value());
  EXPECT_THAT(*moveAnchor, testing::Eq(*baseAnchor));
  EXPECT_GT(moveScreenBounds->width(), 0.0);
  EXPECT_GT(moveScreenBounds->height(), 0.0);

  SelectTool::ActiveGesturePreview rotatePreview = movePreview;
  rotatePreview.kind = SelectTool::ActiveGestureKind::Rotate;
  rotatePreview.documentFromStartDocument = Transform2d::Rotate(0.25);
  const std::optional<Vector2d> rotateAnchor =
      EditorShellTestAccess::SelectionChipAnchorScreen(shell, rotatePreview);
  ASSERT_TRUE(rotateAnchor.has_value());
  EXPECT_THAT(*rotateAnchor, testing::Eq(*moveAnchor));

  const SelectionTransformHandleIntent resizeIntent{
      .kind = SelectionTransformHandleKind::Resize,
      .corner = SelectionTransformCorner::TopLeft,
  };
  RenderSelectionSizeChipFrame(window, shell, resizeIntent, std::nullopt);
  RenderSelectionSizeChipFrame(window, shell, SelectionTransformHandleIntent{}, movePreview);
  RenderSelectionSizeChipFrame(window, shell, SelectionTransformHandleIntent{}, rotatePreview);
  EXPECT_TRUE(shell.valid());

  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(app.document().document().svgElement());
  EXPECT_THAT(EditorShellTestAccess::SelectionChipAnchorScreen(shell), testing::Eq(std::nullopt))
      << "A retained frame for another selection must not supply chip coordinates";
  app.clearSelection();
  EXPECT_THAT(EditorShellTestAccess::SelectionChipAnchorScreen(shell), testing::Eq(std::nullopt));
  app.setSelection(*target);
  EXPECT_THAT(EditorShellTestAccess::SelectionChipAnchorScreen(shell),
              testing::Optional(testing::_));
  ASSERT_THAT(app.loadFromString(kInitialSvg), testing::Eq(true));
  const auto replacement = app.document().document().querySelector("#target");
  ASSERT_THAT(replacement, testing::Optional(testing::_));
  app.setSelection(*replacement);
  EXPECT_THAT(EditorShellTestAccess::SelectionChipAnchorScreen(shell), testing::Eq(std::nullopt))
      << "Reused entity identifiers from a new document must not reuse the old frame's chip";
}

TEST(EditorShellTest, SourceHoverRangeGuardsRejectEmptyNoDocumentAndDirtySource) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: Put the foreign element in a plain EditorApp so the empty shell has no document
  // and the window still owns only one active render worker.
  {
    EditorApp foreignApp;
    ASSERT_TRUE(foreignApp.loadFromString(kStyledSvg));
    auto foreignTarget = foreignApp.document().document().querySelector("#target");
    ASSERT_TRUE(foreignTarget.has_value());

    EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
    ASSERT_TRUE(invalidShell.valid());
    EXPECT_TRUE(EditorShellTestAccess::SourceHoverRangesForElements(invalidShell, {*foreignTarget})
                    .empty());
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  EXPECT_TRUE(EditorShellTestAccess::SourceHoverRangesForElements(shell, {}).empty());

  EditorShellTestAccess::Source(shell).insertText(" ");
  EXPECT_TRUE(EditorShellTestAccess::SourceHoverRangesForElements(shell, {*target}).empty());
}

TEST(EditorShellTest, SourcePaneVisibilityNoOpsWhenAlreadyMatching) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  ASSERT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
  EditorShellTestAccess::SetSourcePaneVisible(shell, false);
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));

  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
}

TEST(EditorShellTest, SelectAllCanvasAndTextSelectionPreconditions) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: End the first shell before reusing its window and render device.
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
    ASSERT_TRUE(shell.valid());

    EXPECT_TRUE(EditorShellTestAccess::CanvasHasSelectableElements(shell));
    EditorShellTestAccess::SelectAllCanvasElements(shell);
    EXPECT_GT(EditorShellTestAccess::App(shell).selectedElements().size(), 1u);
    EXPECT_FALSE(EditorShellTestAccess::SelectionIsAllText(shell));

    auto label = EditorShellTestAccess::App(shell).document().document().querySelector("#label");
    ASSERT_TRUE(label.has_value());
    EditorShellTestAccess::App(shell).setSelection(*label);
    EXPECT_TRUE(EditorShellTestAccess::SelectionIsAllText(shell));

    EditorShellTestAccess::App(shell).clearSelection();
    EXPECT_FALSE(EditorShellTestAccess::SelectionIsAllText(shell));
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
  ASSERT_TRUE(invalidShell.valid());
  EXPECT_FALSE(EditorShellTestAccess::CanvasHasSelectableElements(invalidShell));
  EditorShellTestAccess::SelectAllCanvasElements(invalidShell);
  EXPECT_TRUE(EditorShellTestAccess::App(invalidShell).selectedElements().empty());
}

TEST(EditorShellTest, InspectorTextInputKeepsSelectAllFromChangingCanvasSelection) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  DriveGlobalShortcut(shell, {ImGuiKey_A}, /*ctrl=*/false, /*shift=*/false, /*super=*/true,
                      /*textInputActive=*/true);

  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1));
  EXPECT_THAT(app.selectedElement()->id(), testing::Eq("target"));
}

TEST(EditorShellTest, ConvertSelectedTextToOutlinesGuardsNonTextSelection) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  const std::string sourceBefore(EditorShellTestAccess::App(shell).document().document().source());

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(), sourceBefore);
  EXPECT_TRUE(EditorShellTestAccess::LastConvertTextError(shell).empty());
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));
}

TEST(EditorShellTest, ConvertSelectedTextToOutlinesReplacesTextWithPathGroup) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  auto label = EditorShellTestAccess::App(shell).document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  EditorShellTestAccess::App(shell).setSelection(*label);

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));

  svg::SVGDocument& document = EditorShellTestAccess::App(shell).document().document();
  EXPECT_FALSE(document.querySelector("#label").has_value());
  ASSERT_TRUE(document.querySelector("#label_outlines").has_value());
  EXPECT_TRUE(document.querySelector("#label_outlines_0").has_value());
  EXPECT_NE(document.source().find(R"(id="label_outlines")"), std::string_view::npos);
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().size(), 1u);
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().front().id(), "label_outlines");
  EXPECT_TRUE(EditorShellTestAccess::LastConvertTextError(shell).empty());
}

TEST(EditorShellTest, ConvertSelectedTextToOutlinesCapacityRefusalPreservesText) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  auto& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto label = document.querySelector("#label");
  ASSERT_THAT(label, testing::Ne(std::nullopt));
  app.setSelection(*label);
  const std::string sourceBefore(document.source());
  document.xmlDocument().setSourceEditTreeLimits(0, 128);

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  EXPECT_THAT(document.source(), testing::Eq(sourceBefore));
  EXPECT_THAT(document.querySelector("#label"), testing::Optional(testing::Eq(*label)));
  EXPECT_THAT(document.querySelector("#label_outlines"), testing::Eq(std::nullopt));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*label));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));
  EXPECT_THAT(app.isDirty(), testing::Eq(false));
  EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
}

TEST(EditorShellTest, ConvertMultipleTextElementsToOutlinesUsesOneUndoEntry) {
  constexpr std::string_view source = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="180" height="90">
  <text id="first" x="10" y="30">First</text>
  <text id="second" x="10" y="65">Second</text>
</svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(source, "multiple-text.svg"));
  ASSERT_EQ(shell.valid(), true);
  auto& app = EditorShellTestAccess::App(shell);
  auto& document = app.document().document();
  svg::Renderer renderer;
  renderer.draw(document);
  app.setSelection({*document.querySelector("#first"), *document.querySelector("#second")});
  const std::string sourceBefore(document.source());

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  ASSERT_THAT(EditorShellTestAccess::LastConvertTextError(shell), testing::IsEmpty());
  ASSERT_EQ(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell), true);
  EXPECT_EQ(document.querySelector("text").has_value(), false);
  EXPECT_EQ(document.querySelector("#first_outlines").has_value(), true);
  EXPECT_EQ(document.querySelector("#second_outlines").has_value(), true);
  EXPECT_THAT(app.selectedElements(), testing::SizeIs(2));
  ASSERT_EQ(app.canUndo(), true);

  app.undo();
  ASSERT_EQ(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell), true);
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_EQ(app.canUndo(), false);
}

TEST(EditorShellTest, ConvertMultipleTextOutlinesCapacityRefusalRollsBackSelection) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><text id="first">ABC</text><text id="second">ABC</text></svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(source, "multiple-text.svg"));
  ASSERT_TRUE(shell.valid());
  auto& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  svg::Renderer renderer;
  renderer.draw(document);
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  app.setSelection({*first, *second});
  const std::string sourceBefore(document.source());
  document.xmlDocument().setSourceEditTreeLimits(10, 128);

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  EXPECT_THAT(document.source(), testing::Eq(sourceBefore));
  EXPECT_THAT(document.querySelector("#first"), testing::Optional(testing::Eq(*first)));
  EXPECT_THAT(document.querySelector("#second"), testing::Optional(testing::Eq(*second)));
  EXPECT_THAT(document.querySelector("#first_outlines"), testing::Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#second_outlines"), testing::Eq(std::nullopt));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*first, *second));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));
  EXPECT_THAT(app.isDirty(), testing::Eq(false));
}

TEST(EditorShellTest, RenderPaneDeferredEmptyClickStartsMarqueeAfterHold) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(400.0, 300.0));
  EditorShellTestAccess::SetPendingSelectClickStartSeconds(shell, -1.0);

  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  io.AddMousePosEvent(-50.0f, -50.0f);
  io.AddMouseButtonEvent(0, true);

  window.beginFrame();
  EditorShellTestAccess::RenderRenderPane(
      shell, Vector2d(0.0, 0.0), Vector2d(320.0, 220.0),
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  window.endFrame();

  EXPECT_FALSE(EditorShellTestAccess::HasPendingClick(shell));
  EXPECT_TRUE(EditorShellTestAccess::SelectToolIsMarqueeing(shell));
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  io.AddMouseButtonEvent(0, false);
  window.beginFrame();
  window.endFrame();
}

// INVARIANT: The selected root spans the canvas. Allowing it to use selected-bounds re-drag
// would intercept every click intended to select artwork.
TEST(EditorShellTest, RenderPaneClickSelectsChildWhileRootIsSelected) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(app.document().document().svgElement());

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(30.0, 24.0));
  RenderPaneMouseFrame(window, shell, Vector2d(30.0, 24.0), /*mouseDown=*/false);

  EXPECT_THAT(app.selectedElement(),
              testing::Optional(
                  testing::Property("id", &svg::SVGElement::id, testing::Eq(RcString("target")))));
}

TEST(EditorShellTest, RenderPaneTextToolPlainClickCreatesNothing) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  const std::string sourceBefore(EditorShellTestAccess::App(shell).document().document().source());

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(24.0, 34.0));
  RenderPaneMouseFrame(window, shell, Vector2d(24.0, 34.0), /*mouseDown=*/false);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(), sourceBefore);
}

TEST(EditorShellTest, RenderPaneTextToolDoubleClickCreatesTextSession) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));

  MouseModifiers doubleClick;
  doubleClick.doubleClick = true;
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(24.0, 34.0), doubleClick);
  RenderPaneMouseFrame(window, shell, Vector2d(24.0, 34.0), /*mouseDown=*/false,
                       /*renderPaneOrigin=*/Vector2d(20.0, 30.0),
                       /*renderPaneSize=*/Vector2d(400.0, 260.0), /*shift=*/false,
                       /*option=*/false, /*command=*/false, /*doubleClick=*/true);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  const std::string_view source = EditorShellTestAccess::App(shell).document().document().source();
  EXPECT_NE(source.find(R"(x="24")"), std::string_view::npos);
  EXPECT_NE(source.find(R"(y="34")"), std::string_view::npos);
  EXPECT_NE(source.find(R"(<text)"), std::string_view::npos);
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
}

TEST(EditorShellTest, RenderPanePenToolClickDragAndCommitOpenPath) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(12.0, 18.0));
  RenderPaneMouseFrame(window, shell, Vector2d(18.0, 24.0), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolActivePathData(shell).empty());

  MouseModifiers constrainedClick;
  constrainedClick.shift = true;
  constrainedClick.pixelsPerDocUnit = shell.viewportForReadback().pixelsPerDocUnit();
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(42.0, 24.0), constrainedClick);
  RenderPaneMouseFrame(window, shell, Vector2d(42.0, 24.0), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, RenderPanePenToolDragsAnchorAndCommitsOnDoubleClick) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(12.0, 18.0));
  RenderPaneMouseFrame(window, shell, Vector2d(12.0, 18.0), /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));

  RenderPaneMouseFrame(window, shell, Vector2d(22.0, 28.0), /*mouseDown=*/true);
  EXPECT_TRUE(EditorShellTestAccess::PenDragFlushedThisFrame(shell));
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));

  RenderPaneMouseFrame(window, shell, Vector2d(22.0, 28.0), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(42.0, 24.0));
  RenderPaneMouseFrame(window, shell, Vector2d(42.0, 24.0), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  RenderPaneMouseFrame(window, shell, Vector2d(42.0, 24.0), /*mouseDown=*/true,
                       Vector2d(20.0, 30.0), Vector2d(400.0, 260.0),
                       /*shift=*/false, /*option=*/false, /*command=*/false,
                       /*doubleClick=*/true);
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, GlobalShortcutDeleteWhilePenDraftingRemovesAnchorBeforeCanvasDelete) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 18.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 18.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_Delete});

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).hasDocument());
}

TEST(EditorShellTest, StructuredCssGutterMovesANonAdjacentRuleAndUndoRestoresSource) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>
rect {fill:red;}
/* keep */
circle {fill:blue;}
ellipse {fill:green;}
</style>
</svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(authored, "rules.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setWordWrapEnabled(false);
  const auto original = source.getText();
  ImGuiIO& io = ImGui::GetIO();
  io.ConfigInputTrickleEventQueue = false;
  const auto frame = [&](const ImVec2& mouse, bool down) {
    io.AddMousePosEvent(mouse.x, mouse.y);
    io.AddMouseButtonEvent(0, down);
    window.beginFrame();
    EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 400.0f, 500.0f, window.editorFonts().code);
    window.endFrame();
  };
  frame({10.0f, 10.0f}, false);
  ASSERT_NE(FindSourceEditorWindow(), nullptr);
  const auto from = EditorShellTestAccess::SourceLinePoint(shell, 2, /*gutter=*/true);
  const auto to = EditorShellTestAccess::SourceLinePoint(shell, 5, /*gutter=*/false);
  frame(from, false);
  frame(from, true);
  frame(to, true);
  frame(to, false);
  frame(to, false);
  EXPECT_THAT(source.getText(),
              testing::HasSubstr(
                  "/* keep */\ncircle {fill:blue;}\nellipse {fill:green;}\nrect {fill:red;}"));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).canUndo());
  EditorShellTestAccess::UndoStructuredCss(shell);
  frame(to, false);
  EXPECT_EQ(source.getText(), original);
  EXPECT_FALSE(source.canUndo());
}

namespace {

ImVec2 RenderStructuredCssInspectorFrame(gui::EditorWindow& window, EditorShell& shell,
                                         ImVec2 mouse, bool pressed) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, pressed);
  window.beginFrame();
  ImGui::SetNextWindowPos({20.0f, 20.0f}, ImGuiCond_Always);
  ImGui::SetNextWindowSize({220.0f, 100.0f}, ImGuiCond_Always);
  ImGui::Begin("Structured CSS inspector fixture", nullptr,
               ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
  EditorShellTestAccess::RenderStructuredCssInspector(shell);
  const ImVec2 min = ImGui::GetItemRectMin();
  const ImVec2 max = ImGui::GetItemRectMax();
  ImGui::End();
  window.endFrame();
  return {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f};
}

std::optional<ImVec2> FindInspectorMenuItem(gui::EditorWindow& window, EditorShell& shell,
                                            const char* label) {
  const ImGuiContext& context = *ImGui::GetCurrentContext();
  if (context.OpenPopupStack.empty() || context.OpenPopupStack.back().Window == nullptr) {
    ADD_FAILURE() << "The CSS source button did not open an Inspector popup";
    return std::nullopt;
  }
  ImGuiWindow* popup = context.OpenPopupStack.back().Window;
  const ImGuiID item = ImHashStr("", 0, popup->GetID(label));
  const auto rect = popup->InnerRect;
  const float x = rect.Min.x + rect.GetWidth() / 3.0f;
  for (float y = rect.Min.y + 1.0f; y < rect.Max.y; y += 2.0f) {
    const ImVec2 pointer{x, y};
    std::ignore = RenderStructuredCssInspectorFrame(window, shell, pointer, false);
    if (context.HoveredId == item) {
      return pointer;
    }
  }
  ADD_FAILURE() << "Inspector menu item was not hoverable: " << label << " in " << rect.GetWidth()
                << " x " << rect.GetHeight() << " popup";
  return std::nullopt;
}

void ClickStructuredCssInspectorItem(gui::EditorWindow& window, EditorShell& shell,
                                     const char* item) {
  const ImVec2 button = RenderStructuredCssInspectorFrame(window, shell, {5.0f, 5.0f}, false);
  std::ignore = RenderStructuredCssInspectorFrame(window, shell, button, false);
  std::ignore = RenderStructuredCssInspectorFrame(window, shell, button, true);
  for (int i = 0; i < 4; ++i) {
    std::ignore = RenderStructuredCssInspectorFrame(window, shell, button, false);
  }
  const auto position = FindInspectorMenuItem(window, shell, item);
  ASSERT_THAT(position, testing::Optional(testing::_)) << item;
  std::ignore = RenderStructuredCssInspectorFrame(window, shell, *position, true);
  std::ignore = RenderStructuredCssInspectorFrame(window, shell, *position, false);
}

}  // namespace

TEST(EditorShellTest, StructuredCssInspectorClickMovesEncodedRuleAndUndoRestoresPaint) {
  constexpr std::string_view authored =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="30" height="30">
<style>
rect { --label:'A &amp; B'; fill:red; }
/* separator */
rect { fill:blue; }
</style>
<rect id="target" width="30" height="30"/>
</svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(authored, "rules.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  ImGui::GetIO().ConfigInputTrickleEventQueue = false;
  TextEditor& source = EditorShellTestAccess::Source(shell);
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
  const std::string original = source.getText();
  source.setCursorPosition(source.getCoordinatesAtByteOffset(original.find("rect { --label")));
  ClickStructuredCssInspectorItem(window, shell, "Mark CSS item to move");
  source.setCursorPosition(source.getCoordinatesAtByteOffset(original.find("rect { fill:blue")));
  ClickStructuredCssInspectorItem(window, shell, "Move marked item after");
  EXPECT_THAT(source.getText(),
              testing::HasSubstr(
                  "rect { fill:blue; }\n/* separator */\nrect { --label:'A &amp; B'; fill:red; }"));

  auto& app = EditorShellTestAccess::App(shell);
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
  ASSERT_EQ(app.document().document().source(), source.getText());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  EXPECT_THAT(target->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
  RunShellFrame(window, shell);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunShellFrame(window, shell);
  EXPECT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell),
            app.document().currentFrameVersion());

  EditorShellTestAccess::UndoStructuredCss(shell);
  EXPECT_EQ(source.getText(), original);
  EXPECT_EQ(app.document().document().source(), original);
  EXPECT_FALSE(source.canUndo());
  const auto restored = app.document().document().querySelector("#target");
  ASSERT_THAT(restored, testing::Optional(testing::_));
  EXPECT_THAT(restored->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)))));
}

TEST(EditorShellTest, SourceFontShortcutsResizeTextAndPreserveCanvasZoomAndSelection) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  ImGui::GetIO().ConfigInputTrickleEventQueue = false;
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setWordWrapEnabled(false);
  source.selectAndFocus({1, 0}, {1, 4});
  const auto drawSource = [&] {
    if (ImGuiWindow* sourceWindow = FindSourceEditorWindow()) {
      ImGui::FocusWindow(sourceWindow);
    }
    EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 400.0f, 500.0f, window.editorFonts().code);
  };
  const auto renderSource = [&] {
    window.beginFrame();
    drawSource();
    window.endFrame();
    return SourceEditorContentHeight();
  };
  renderSource();
  ASSERT_NE(FindSourceEditorWindow(), nullptr);
  ImGui::FocusWindow(FindSourceEditorWindow());
  const float originalHeight = renderSource();
  ASSERT_GT(originalHeight, 0.0f);
  ASSERT_TRUE(source.isFocused());
  const std::string selectedText = source.getSelectedText();
  ASSERT_FALSE(selectedText.empty());
  const double canvasZoom = shell.viewportForReadback().zoom;

  DriveGlobalShortcut(shell, {ImGuiKey_Equal}, false, true, true, false, drawSource);
  const float enlargedHeight = renderSource();
  EXPECT_GT(enlargedHeight, originalHeight);
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, canvasZoom);
  EXPECT_EQ(source.getSelectedText(), selectedText);

  DriveGlobalShortcut(shell, {ImGuiKey_Minus}, false, false, true, false, drawSource);
  EXPECT_NEAR(renderSource(), originalHeight, 0.01f);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadSubtract}, true, false, false, false, drawSource);
  EXPECT_LT(renderSource(), originalHeight);
  DriveGlobalShortcut(shell, {ImGuiKey_0}, false, false, true, false, drawSource);
  EXPECT_NEAR(renderSource(), originalHeight, 0.01f);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadAdd}, true, false, false, false, drawSource);
  EXPECT_GT(renderSource(), originalHeight);
  DriveGlobalShortcut(shell, {ImGuiKey_0}, true, false, false, false, drawSource);
  EXPECT_NEAR(renderSource(), originalHeight, 0.01f);
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, canvasZoom);
  EXPECT_EQ(source.getSelectedText(), selectedText);
}

TEST(EditorShellTest, SourceFontMenuActionsResizeTextClampAndReset) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setWordWrapEnabled(false);
  const auto renderSource = [&] {
    window.beginFrame();
    EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 400.0f, 500.0f, window.editorFonts().code);
    window.endFrame();
    return SourceEditorContentHeight();
  };
  const float originalHeight = renderSource();
  const double canvasZoom = shell.viewportForReadback().zoom;
  MenuBarActions actions;
  actions.increaseSourceFontSize = true;
  for (int i = 0; i < 30; ++i) {
    EditorShellTestAccess::ApplyMenuActions(shell, actions);
  }
  EXPECT_NEAR(renderSource(), originalHeight * 3.0f, 0.01f);
  actions = {};
  actions.decreaseSourceFontSize = true;
  for (int i = 0; i < 30; ++i) {
    EditorShellTestAccess::ApplyMenuActions(shell, actions);
  }
  EXPECT_NEAR(renderSource(), originalHeight * 0.5f, 0.01f);
  actions = {};
  actions.resetSourceFontSize = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_NEAR(renderSource(), originalHeight, 0.01f);
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, canvasZoom);
  EXPECT_FLOAT_EQ(window.editorFonts().code->Scale, 1.0f);
}

MATCHER_P(LiesWithin, outer, "lies within " + testing::PrintToString(outer)) {
  constexpr double kTolerance = 1e-6;
  return arg.topLeft.x >= outer.topLeft.x - kTolerance &&
         arg.topLeft.y >= outer.topLeft.y - kTolerance &&
         arg.bottomRight.x <= outer.bottomRight.x + kTolerance &&
         arg.bottomRight.y <= outer.bottomRight.y + kTolerance;
}

/// Screen rectangle of the render pane.
Box2d PaneScreenRect(const ViewportState& viewport) {
  return Box2d(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize);
}

gui::EditorWindow MakeQaSizedWindow() {
  return gui::EditorWindow(
      TestWindowOptions({.title = "Zoom to fit", .initialWidth = 1280, .initialHeight = 700}, 1.0));
}

constexpr std::string_view kSmallArtboardSvg = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
    <rect width="200" height="100" fill="#2f6fed"/>
  </svg>)svg";

TEST(EditorShellTest, DocumentLargerThanTheCanvasOpensFittedToIt) {
  gui::EditorWindow window = MakeQaSizedWindow();
  ASSERT_TRUE(window.valid());
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  ASSERT_TRUE(OpenAndLatchInitialView(window, shell));

  const ViewportState& viewport = shell.viewportForReadback();
  const Box2d artboard = viewport.imageScreenRect();
  const Box2d pane = PaneScreenRect(viewport);
  EXPECT_THAT(viewport.zoom, testing::Lt(1.0));
  EXPECT_THAT(artboard, LiesWithin(pane)) << "the artboard opened cropped";
  EXPECT_THAT(artboard.topLeft.y,
              testing::Ge(EditorShellTestAccess::ToolPaletteRect(shell).bottomRight.y))
      << "the tool palette covers the top of the fitted artboard";
  EXPECT_THAT(std::max(artboard.width() / pane.width(), artboard.height() / pane.height()),
              testing::Gt(0.75))
      << "a fitted artboard fills the canvas on its limiting axis";
}

/// Press Cmd (Ctrl) plus \p key through real shell frames, as the keyboard delivers it.
void PressCommandShortcutInFrames(gui::EditorWindow& window, EditorShell& shell, ImGuiKey key) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddKeyEvent(ImGuiMod_Ctrl, true);
  io.AddKeyEvent(key, true);
  RunShellFrame(window, shell);
  io.AddKeyEvent(key, false);
  io.AddKeyEvent(ImGuiMod_Ctrl, false);
  RunShellFrame(window, shell);
}

TEST(EditorShellTest, ZoomToFitMatchesTheViewALargeDocumentOpensIn) {
  gui::EditorWindow window = MakeQaSizedWindow();
  ASSERT_TRUE(window.valid());
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  ASSERT_TRUE(OpenAndLatchInitialView(window, shell));
  RunShellFrame(window, shell);
  const ViewportState opened = shell.viewportForReadback();
  ASSERT_THAT(opened.zoom, testing::Lt(1.0));

  PressCommandShortcutInFrames(window, shell, ImGuiKey_1);
  ASSERT_DOUBLE_EQ(shell.viewportForReadback().zoom, 1.0);
  PressCommandShortcutInFrames(window, shell, ImGuiKey_0);
  const ViewportState fitted = shell.viewportForReadback();
  EXPECT_DOUBLE_EQ(fitted.zoom, opened.zoom);
  EXPECT_EQ(fitted.imageScreenRect(), opened.imageScreenRect());
}

TEST(EditorShellTest, DocumentThatFitsOpensAtActualSize) {
  gui::EditorWindow window = MakeQaSizedWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kSmallArtboardSvg));
  ASSERT_TRUE(OpenAndLatchInitialView(window, shell));
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, 1.0);
}

TEST(EditorShellTest, ZoomToFitAndActualSizeShortcuts) {
  gui::EditorWindow window = MakeQaSizedWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kSmallArtboardSvg));
  ASSERT_TRUE(OpenAndLatchInitialView(window, shell));
  const Box2d pane = PaneScreenRect(shell.viewportForReadback());

  DriveGlobalShortcut(shell, {ImGuiKey_0}, /*ctrl=*/true);
  RunShellFrame(window, shell);
  const ViewportState fitted = shell.viewportForReadback();
  EXPECT_THAT(fitted.zoom, testing::Gt(2.0)) << "Cmd+0 must enlarge a small artboard to fit";
  EXPECT_THAT(fitted.imageScreenRect(), LiesWithin(pane));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_1}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, 1.0);
}

TEST(EditorShellTest, CanvasZoomControlClickPreservesLegacyReplayBehavior) {
  for (const bool legacy : {true, false}) {
    SCOPED_TRACE(legacy ? "legacy recording" : "current editor");
    gui::EditorWindow window = MakeQaSizedWindow();
    ASSERT_TRUE(window.valid());
    EditorShellOptions options = OptionsWithSource(kSmallArtboardSvg);
    options.useLegacyCanvasZoomControls = legacy;
    EditorShell shell(window, options);
    ASSERT_TRUE(OpenAndLatchInitialView(window, shell));
    PressCommandShortcutInFrames(window, shell, ImGuiKey_Equal);
    const double zoomed = shell.viewportForReadback().zoom;
    ASSERT_THAT(zoomed, testing::Gt(1.0));
    const Box2d control = EditorShellTestAccess::CanvasZoomControlRect(shell);
    const Vector2d center = (control.topLeft + control.bottomRight) * 0.5;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(static_cast<float>(center.x), static_cast<float>(center.y));
    RunShellFrame(window, shell);
    io.AddMouseButtonEvent(0, true);
    RunShellFrame(window, shell);
    io.AddMouseButtonEvent(0, false);
    RunShellFrame(window, shell);

    EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, legacy ? 1.0 : zoomed);
    EXPECT_EQ(!ImGui::GetCurrentContext()->OpenPopupStack.empty(), !legacy);
  }
}

TEST(EditorShellTest, GlobalShortcutsSwitchToolsZoomAndSourceFocus) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_T});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_V});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  const bool sourceFocusBefore = EditorShellTestAccess::SourceFocusMode(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Enter}, /*ctrl=*/true);
  EXPECT_NE(EditorShellTestAccess::SourceFocusMode(shell), sourceFocusBefore);

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Equal}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Minus}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_Equal}, /*ctrl=*/true);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_0}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadAdd}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadSubtract}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  const bool sourceFocusBeforeKeypadEnter = EditorShellTestAccess::SourceFocusMode(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadEnter}, /*ctrl=*/true);
  EXPECT_NE(EditorShellTestAccess::SourceFocusMode(shell), sourceFocusBeforeKeypadEnter);
}

TEST(EditorShellTest, EscapeExitsGroupEditEvenWhenSelectionIsActive) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kGroupSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g id="scope"><rect id="leaf" x="10" y="10" width="40" height="40"/></g>
      </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kGroupSvg, "group.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const svg::SVGElement scope = *app.document().document().querySelector("#scope");
  const svg::SVGElement leaf = *app.document().document().querySelector("#leaf");
  ASSERT_TRUE(app.enterGroupEdit(scope));
  app.setSelection(leaf);
  ASSERT_TRUE(app.hasSelection());

  DriveGlobalShortcut(shell, {ImGuiKey_Escape});

  EXPECT_FALSE(app.editingScope().has_value());
  EXPECT_EQ(app.selectedElement(), std::optional<svg::SVGElement>(scope));
}

TEST(EditorShellTest, EditingScopeBreadcrumbMouseClicksExitOneNestedLevelAtATime) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kNestedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g id="outer"><g id="inner"><rect id="leaf" width="40" height="40"/></g></g>
      </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kNestedSvg, "nested.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto outer = app.document().document().querySelector("#outer");
  const auto inner = app.document().document().querySelector("#inner");
  const auto leaf = app.document().document().querySelector("#leaf");
  ASSERT_TRUE(outer.has_value());
  ASSERT_TRUE(inner.has_value());
  ASSERT_TRUE(leaf.has_value());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 120.0));
  const std::string originalSource = EditorShellTestAccess::Source(shell).getText();
  const auto generation = app.document().documentGeneration();
  EXPECT_FALSE(RenderEditingScopeBreadcrumbFrame(window, shell, "unused").has_value());
  ASSERT_TRUE(app.enterGroupEdit(*outer));
  ASSERT_TRUE(app.enterGroupEdit(*inner));
  app.setSelection(*leaf);

  const auto innerItem =
      RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  inner###exit_group_edit");
  ASSERT_TRUE(innerItem.has_value());
  EXPECT_EQ(innerItem->id, innerItem->expectedLabelId);
  const ImVec2 innerCenter = innerItem->rect.GetCenter();
  const auto hovered = RenderEditingScopeBreadcrumbFrame(
      window, shell, "<  Group  /  inner###exit_group_edit", innerCenter);
  ASSERT_TRUE(hovered.has_value());
  EXPECT_TRUE(hovered->hovered);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  inner###exit_group_edit",
                                    innerCenter,
                                    /*mouseDown=*/true);
  EXPECT_THAT(app.editingScope(), testing::Optional(*inner));
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  inner###exit_group_edit",
                                    innerCenter);
  EXPECT_THAT(app.editingScope(), testing::Optional(*outer));
  EXPECT_THAT(app.selectedElement(), testing::Optional(*inner));
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getText(), originalSource);

  const auto outerItem =
      RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  outer###exit_group_edit");
  ASSERT_TRUE(outerItem.has_value());
  EXPECT_EQ(outerItem->id, outerItem->expectedLabelId);
  const ImVec2 outerCenter = outerItem->rect.GetCenter();
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  outer###exit_group_edit",
                                    outerCenter);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  outer###exit_group_edit",
                                    outerCenter,
                                    /*mouseDown=*/true);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  outer###exit_group_edit",
                                    outerCenter);
  EXPECT_FALSE(app.editingScope().has_value());
  EXPECT_THAT(app.selectedElement(), testing::Optional(*outer));
  EXPECT_FALSE(RenderEditingScopeBreadcrumbFrame(window, shell, "unused").has_value());
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getText(), originalSource);
  EXPECT_EQ(app.document().document().source(), originalSource);
  EXPECT_EQ(app.document().documentGeneration(), generation);
  EXPECT_THAT(inner->parentElement(), testing::Optional(*outer));
  EXPECT_THAT(leaf->parentElement(), testing::Optional(*inner));
}

TEST(EditorShellTest, EditingScopeBreadcrumbAnonymousGroupUsesClickableFallbackLabel) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kAnonymousSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g><rect id="leaf" width="40" height="40"/></g>
      </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kAnonymousSvg, "anonymous.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto leaf = app.document().document().querySelector("#leaf");
  ASSERT_TRUE(leaf.has_value());
  const auto group = leaf->parentElement();
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(group->id().empty());
  ASSERT_TRUE(app.enterGroupEdit(*group));
  app.setSelection(*leaf);
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 120.0));
  const std::string originalSource = EditorShellTestAccess::Source(shell).getText();

  const auto item = RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group###exit_group_edit");
  ASSERT_TRUE(item.has_value());
  EXPECT_EQ(item->id, item->expectedLabelId);
  const ImVec2 center = item->rect.GetCenter();
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group###exit_group_edit", center);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group###exit_group_edit", center,
                                    /*mouseDown=*/true);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group###exit_group_edit", center);
  EXPECT_FALSE(app.editingScope().has_value());
  EXPECT_THAT(app.selectedElement(), testing::Optional(*group));
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getText(), originalSource);
  EXPECT_EQ(app.document().document().source(), originalSource);
  EXPECT_THAT(leaf->parentElement(), testing::Optional(*group));
}

TEST(EditorShellTest, EditingScopeBreadcrumbOutsideClickPreservesScopeAndSelection) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kGroupSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g id="scope"><rect id="leaf" width="40" height="40"/></g>
      </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kGroupSvg, "outside.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto scope = app.document().document().querySelector("#scope");
  const auto leaf = app.document().document().querySelector("#leaf");
  ASSERT_TRUE(scope.has_value());
  ASSERT_TRUE(leaf.has_value());
  ASSERT_TRUE(app.enterGroupEdit(*scope));
  app.setSelection(*leaf);
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 120.0));
  const std::string originalSource = EditorShellTestAccess::Source(shell).getText();

  const auto item =
      RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  scope###exit_group_edit");
  ASSERT_TRUE(item.has_value());
  const ImVec2 outside = item->rect.Max + ImVec2(20.0f, 20.0f);
  const auto hovered = RenderEditingScopeBreadcrumbFrame(
      window, shell, "<  Group  /  scope###exit_group_edit", outside);
  ASSERT_TRUE(hovered.has_value());
  EXPECT_FALSE(hovered->hovered);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  scope###exit_group_edit", outside,
                                    /*mouseDown=*/true);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  scope###exit_group_edit", outside);
  EXPECT_THAT(app.editingScope(), testing::Optional(*scope));
  EXPECT_THAT(app.selectedElement(), testing::Optional(*leaf));
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getText(), originalSource);
  EXPECT_EQ(app.document().document().source(), originalSource);
}

TEST(EditorShellTest, GlobalShortcutsRouteFileDialogsSaveAndQuit) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::filesystem::path savePath = TempPathForTest("shortcut_save.svg");
  std::filesystem::remove(savePath);
  EditorShell shell(window, OptionsWithSource(kInitialSvg, savePath.string()));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_O}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::OpenFileModalRequested(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_S}, /*ctrl=*/true);
  ASSERT_TRUE(std::filesystem::exists(savePath));
  EXPECT_NE(ReadTextFile(savePath).find("target"), std::string::npos);

  DriveGlobalShortcut(shell, {ImGuiKey_S}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_TRUE(EditorShellTestAccess::SaveFileModalRequested(shell));

  glfwSetWindowShouldClose(window.rawHandle(), GLFW_FALSE);
  DriveGlobalShortcut(shell, {ImGuiKey_Q}, /*ctrl=*/true);
  EXPECT_NE(glfwWindowShouldClose(window.rawHandle()), 0);
}

TEST(EditorShellTest, GlobalShortcutsRouteCanvasSelectionAndShapeClipboard) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  DriveGlobalShortcut(shell, {ImGuiKey_A}, /*ctrl=*/true);
  EXPECT_GT(EditorShellTestAccess::App(shell).selectedElements().size(), 1u);

  DriveGlobalShortcut(shell, {ImGuiKey_A}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_FALSE(EditorShellTestAccess::App(shell).hasSelection());

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  DriveGlobalShortcut(shell, {ImGuiKey_C}, /*ctrl=*/true);
  ASSERT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_NE(EditorShellTestAccess::ShapeClipboardText(shell).find("target"), std::string::npos);

  DriveGlobalShortcut(shell, {ImGuiKey_V}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("target_pasted"),
            std::string_view::npos);

  DriveGlobalShortcut(shell, {ImGuiKey_F}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("target_pasted2"),
            std::string_view::npos);

  auto pasted =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted");
  ASSERT_TRUE(pasted.has_value());
  EditorShellTestAccess::App(shell).setSelection(*pasted);
  DriveGlobalShortcut(shell, {ImGuiKey_X}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted"));
}

}  // namespace donner::editor
