#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/tests/EditorShellTestFixture.h"

namespace donner::editor {

svg::RendererBitmap CropDocumentRect(const svg::RendererBitmap& bitmap,
                                     const ViewportState& viewport, double framebufferScale,
                                     const Box2d& documentRect) {
  svg::RendererBitmap crop;
  if (bitmap.empty() || !std::isfinite(framebufferScale) || framebufferScale <= 0.0) {
    return crop;
  }
  const Vector2d screenMin = viewport.documentToScreen(documentRect.topLeft);
  const Vector2d screenMax = viewport.documentToScreen(documentRect.bottomRight);
  // INVARIANT: Convert logical coordinates using the readback's actual framebuffer scale. The
  // OS window scale and viewport DPR can differ from the test framebuffer.
  const Vector2d physicalMin = screenMin * framebufferScale;
  const Vector2d physicalMax = screenMax * framebufferScale;
  if (!std::isfinite(physicalMin.x) || !std::isfinite(physicalMin.y) ||
      !std::isfinite(physicalMax.x) || !std::isfinite(physicalMax.y)) {
    return crop;
  }
  const auto clippedPixel = [](double position, int limit) {
    return static_cast<int>(std::lround(std::clamp(position, 0.0, static_cast<double>(limit))));
  };
  const int x = clippedPixel(physicalMin.x, bitmap.dimensions.x);
  const int y = clippedPixel(physicalMin.y, bitmap.dimensions.y);
  const int right = clippedPixel(physicalMax.x, bitmap.dimensions.x);
  const int bottom = clippedPixel(physicalMax.y, bitmap.dimensions.y);
  if (right <= x || bottom <= y) {
    return crop;
  }
  crop.dimensions = Vector2i(right - x, bottom - y);
  crop.rowBytes = static_cast<std::size_t>(right - x) * 4u;
  crop.alphaType = bitmap.alphaType;
  crop.pixels.resize(crop.rowBytes * static_cast<std::size_t>(bottom - y));
  for (int row = 0; row < bottom - y; ++row) {
    std::memcpy(crop.pixels.data() + static_cast<std::size_t>(row) * crop.rowBytes,
                bitmap.pixels.data() + static_cast<std::size_t>(y + row) * bitmap.rowBytes +
                    static_cast<std::size_t>(x) * 4u,
                crop.rowBytes);
  }
  return crop;
}

/// Return @p options for a hidden test window that emulates @p contentScale regardless of the host
/// display.
gui::EditorWindowOptions TestWindowOptions(gui::EditorWindowOptions options, double contentScale) {
  options.visible = false;
  options.offscreen = true;
  options.offscreenContentScale = contentScale;
  return options;
}

/// Assert that @p window, created for a @p logicalSize UI, renders at @p contentScale, so a silent
/// fallback to the host display's scale fails the test instead of quietly changing what it covers.
void ExpectTestWindowScale(const gui::EditorWindow& window, const Vector2i& logicalSize,
                           double contentScale) {
  EXPECT_DOUBLE_EQ(window.displayScale(), contentScale);
  EXPECT_DOUBLE_EQ(window.contentScale().x, contentScale);
  EXPECT_EQ(window.framebufferSize(),
            Vector2i(static_cast<int>(std::lround(logicalSize.x * contentScale)),
                     static_cast<int>(std::lround(logicalSize.y * contentScale))));
}

namespace {

struct ReusableHiddenWindowDefaults {
  bool trickleEventQueue = true;
  bool macOSXBehaviors = false;
  int nativeWindowWidth = 0;
  int nativeWindowHeight = 0;
};

/// Restores the hidden window's native size if a caller resized it directly.
void RestoreNativeWindowSize(GLFWwindow* handle, const ReusableHiddenWindowDefaults& defaults) {
  if (handle == nullptr || defaults.nativeWindowWidth <= 0 || defaults.nativeWindowHeight <= 0) {
    return;
  }
  int currentWidth = 0;
  int currentHeight = 0;
  glfwGetWindowSize(handle, &currentWidth, &currentHeight);
  if (currentWidth != defaults.nativeWindowWidth || currentHeight != defaults.nativeWindowHeight) {
    glfwSetWindowSize(handle, defaults.nativeWindowWidth, defaults.nativeWindowHeight);
  }
}

/// Closes any open ImGui popups left behind by the previous test outside an active frame.
void CloseOpenImGuiPopups(ImGuiContext* context, ImGuiIO& io, ImGuiRuntimeRenderer* uiRenderer) {
  if (context->OpenPopupStack.empty() || context->WithinFrameScope) {
    return;
  }
  if (io.DeltaTime <= 0.0f) {
    io.DeltaTime = 1.0f / 60.0f;
  }
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
    if (uiRenderer != nullptr) {
      (void)uiRenderer->buildFontAtlas(*io.Fonts);
    }
  }
  ImGui::NewFrame();
  ImGui::ClosePopupToLevel(0, /*restore_focus_to_window_under_popup=*/false);
  ImGui::Render();
}

/// Resets per-test window callbacks and ImGui input/focus/popup state before reusing a window.
void ResetReusableHiddenWindow(gui::EditorWindow& window,
                               const ReusableHiddenWindowOptions& options,
                               const ReusableHiddenWindowDefaults& defaults,
                               ImGuiRuntimeRenderer* uiRenderer) {
  window.setWgpuUnderlayRenderCallback({});
  window.setWgpuDirectRenderCallback({});
  window.setPresentationCompletionProbeForTesting({});
  window.forceUiPassFailureForTesting(false);
  window.setFramebufferReadbackBudgetForTesting({});
  window.clearLastFullyPresentedDocumentFrame();
  if (window.rawHandle() != nullptr) {
    glfwSetWindowShouldClose(window.rawHandle(), GLFW_FALSE);
    RestoreNativeWindowSize(window.rawHandle(), defaults);
  }
  ImGuiContext* context = ImGui::GetCurrentContext();
  if (context == nullptr) {
    return;
  }
  ImGuiIO& io = ImGui::GetIO();
  io.ClearEventsQueue();
  io.ClearInputKeys();
  io.ClearInputMouse();
  io.WantTextInput = false;
  io.ConfigMacOSXBehaviors = defaults.macOSXBehaviors;
  io.ConfigInputTrickleEventQueue = defaults.trickleEventQueue;
  io.DisplaySize = ImVec2(static_cast<float>(options.width), static_cast<float>(options.height));
  ImGui::ClearActiveID();
  ImGui::FocusWindow(nullptr);
  CloseOpenImGuiPopups(context, io, uiRenderer);
}

/// Owns the process-scoped reusable hidden window and destroys it during gtest teardown.
class ReusableHiddenWindowEnvironment final : public testing::Environment {
public:
  gui::EditorWindow& acquire(const ReusableHiddenWindowOptions& options) {
    if (!isHealthy() || !(options_ == options)) {
      recreate(options);
    } else {
      restoreGlobals();
      ResetReusableHiddenWindow(*window_, options, defaults_, uiRenderer_);
    }
    return *window_;
  }

  void clearCurrentContextIfOwned() {
    // INVARIANT: Detach the cached context between tests because ImGui::CreateContext() in a
    // subsequent fresh EditorWindow only updates the current context when it is null.
    if (imguiContext_ != nullptr && ImGui::GetCurrentContext() == imguiContext_) {
      ImGui::SetCurrentContext(nullptr);
    }
  }

  void TearDown() override { destroy(); }

private:
  bool isHealthy() const {
    if (!window_.has_value() || !window_->valid()) {
      return false;
    }
    const auto primary = window_->geodeDevice();
    const auto framebuffer = window_->geodeFramebufferDevice();
    const bool primaryOk = primary == nullptr || !primary->isDeviceLost();
    const bool framebufferOk = framebuffer == nullptr || !framebuffer->isDeviceLost();
    return primaryOk && framebufferOk;
  }

  void restoreGlobals() const {
    // INVARIANT: Intervening MakeHiddenWindow() tests create and destroy their own ImGui
    // context and runtime UI renderer, clearing both globals before this window is reused.
    ImGui::SetCurrentContext(imguiContext_);
    if (uiRenderer_ != nullptr) {
      uiRenderer_->install();
    }
  }

  void destroy() {
    if (!window_.has_value()) {
      return;
    }
    restoreGlobals();
    window_.reset();
    imguiContext_ = nullptr;
    uiRenderer_ = nullptr;
  }

  void recreate(const ReusableHiddenWindowOptions& options) {
    destroy();
    options_ = options;
    window_.emplace(TestWindowOptions(
        {
            .title = "Donner EditorShell reusable test",
            .initialWidth = options.width,
            .initialHeight = options.height,
            .forceOffscreenRenderTarget = options.forceOffscreenRenderTarget,
            .enableFramebufferReadback = options.enableFramebufferReadback,
        },
        options.contentScale));
    captureDefaults();
  }

  void captureDefaults() {
    imguiContext_ = ImGui::GetCurrentContext();
    uiRenderer_ = CurrentImGuiRuntimeRenderer();
    defaults_ = ReusableHiddenWindowDefaults{};
    if (imguiContext_ != nullptr) {
      const ImGuiIO& io = ImGui::GetIO();
      defaults_.trickleEventQueue = io.ConfigInputTrickleEventQueue;
      defaults_.macOSXBehaviors = io.ConfigMacOSXBehaviors;
    }
    if (window_->rawHandle() != nullptr) {
      glfwGetWindowSize(window_->rawHandle(), &defaults_.nativeWindowWidth,
                        &defaults_.nativeWindowHeight);
    }
  }

  std::optional<gui::EditorWindow> window_;
  ImGuiContext* imguiContext_ = nullptr;
  ImGuiRuntimeRenderer* uiRenderer_ = nullptr;
  ReusableHiddenWindowOptions options_;
  ReusableHiddenWindowDefaults defaults_;
};

class ReusableHiddenWindowTestListener final : public testing::EmptyTestEventListener {
public:
  explicit ReusableHiddenWindowTestListener(ReusableHiddenWindowEnvironment* environment)
      : environment_(environment) {}

  void OnTestEnd(const testing::TestInfo&) override {
    if (environment_ != nullptr) {
      environment_->clearCurrentContextIfOwned();
    }
  }

private:
  ReusableHiddenWindowEnvironment* environment_ = nullptr;
};

ReusableHiddenWindowEnvironment& GetReusableHiddenWindowEnvironment() {
  static ReusableHiddenWindowEnvironment* environment = [] {
    auto* instance = new ReusableHiddenWindowEnvironment();
    testing::AddGlobalTestEnvironment(instance);
    testing::UnitTest::GetInstance()->listeners().Append(
        new ReusableHiddenWindowTestListener(instance));
    return instance;
  }();
  return *environment;
}

}  // namespace

gui::EditorWindow& AcquireReusableHiddenWindow(const ReusableHiddenWindowOptions& options) {
  return GetReusableHiddenWindowEnvironment().acquire(options);
}

/// Creates the hidden window that hosts a test's shells.
///
/// A window hosts at most one live EditorShell, as in the shipped editor: each shell's async
/// render worker owns the window's render device, so two live shells would use that device from
/// two threads. Tests that need several shells construct them one after another, ending each
/// shell's scope before the next shell is constructed.
gui::EditorWindow MakeHiddenWindow(double contentScale) {
  return gui::EditorWindow(TestWindowOptions(
      {
          .title = "Donner EditorShell test",
          .initialWidth = 640,
          .initialHeight = 480,
      },
      contentScale));
}

std::filesystem::path TempPathForTest(std::string_view suffix) {
  const testing::TestInfo* testInfo = testing::UnitTest::GetInstance()->current_test_info();
  const std::string testName = testInfo != nullptr ? testInfo->name() : "unknown";
  const char* testTmpDir = std::getenv("TEST_TMPDIR");
  const std::filesystem::path writableTempDirectory = testTmpDir != nullptr && testTmpDir[0] != '\0'
                                                          ? std::filesystem::path(testTmpDir)
                                                          : std::filesystem::temp_directory_path();
  return writableTempDirectory / ("donner_editor_shell_" + testName + "_" + std::string(suffix));
}

void WriteTextFile(const std::filesystem::path& path, std::string_view text) {
  std::ofstream output(path);
  ASSERT_TRUE(output.good()) << "Could not open " << path;
  output << text;
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream input(path);
  std::string result((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  return result;
}

EditorShellOptions OptionsWithSource(std::string_view source, std::string_view path) {
  EditorShellOptions options;
  options.initialSource = std::string(source);
  options.initialPath = std::string(path);
  return options;
}

void RunShellFrame(gui::EditorWindow& window, EditorShell& shell) {
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
}

/// Polls outstanding UI submissions until the window can admit another frame, or the hang guard
/// expires. Returns `Pending` only on expiry.
gui::EditorWindow::PresentationProgress WaitForPresentationSlot(gui::EditorWindow& window) {
  auto progress = window.pollDeferredPresentation();
  for (const tests::HangGuard guard;
       progress == gui::EditorWindow::PresentationProgress::Pending && guard.active();) {
    window.waitEventsTimeout(0.001);
    progress = window.pollDeferredPresentation();
  }
  return progress;
}

/// Waits until the next frame will be admitted. The window refuses a frame, and a readback of it
/// returns no pixels, while three earlier UI submissions are still running on the GPU; frames
/// without a readback do not wait for their own submission.
void ExpectPresentationSlot(gui::EditorWindow& window) {
  EXPECT_THAT(WaitForPresentationSlot(window),
              testing::AnyOf(testing::Eq(gui::EditorWindow::PresentationProgress::Idle),
                             testing::Eq(gui::EditorWindow::PresentationProgress::Ready)))
      << "Earlier UI submissions did not complete within the hang guard";
}

/// Runs one shell frame and reads back its framebuffer once the window can admit the frame.
/// @param contentOnly Whether the frame omits editor chrome, see
///   EditorShell::setContentOnlyCaptureForNextFrameForReplay.
svg::RendererBitmap CaptureShellFrame(gui::EditorWindow& window, EditorShell& shell,
                                      bool contentOnly) {
  ExpectPresentationSlot(window);
  if (contentOnly) {
    shell.setContentOnlyCaptureForNextFrameForReplay(true);
  }
  window.beginFrame();
  shell.runFrame();
  return window.endFrameAndReadPixels();
}

/**
 * Runs idle frames (no input, no document edit). After each one it waits until the render worker
 * has nothing in flight, so the next frame consumes whatever the previous one posted. A final frame
 * consumes the last result.
 *
 * Callers judge the frames by the coordinator's counters afterwards, so a frame that fails to post
 * is caught at once by frame state, not by a deadline. A caller keeps unrelated work, such as
 * background font previews, off the worker, so each wait covers only the render its frame posted.
 * The wait's bound, shared by every frame of one call, is a hang guard, not a latency budget.
 *
 * Once a wait has failed, later calls in the same case return at once, so a hang costs the case one
 * guard window.
 *
 * @param window Hidden window driving the frames.
 * @param shell Shell under test.
 * @param frames Idle frames to run before the final consuming frame.
 */
void RunIdleFramesToQuiescence(gui::EditorWindow& window, EditorShell& shell, int frames) {
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  RenderWorker& renderer = EditorShellTestAccess::Coordinator(shell).renderWorker();
  const tests::HangGuard guard;
  for (int frame = 0; frame < frames; ++frame) {
    RunShellFrame(window, shell);
    ASSERT_TRUE(renderer.waitUntilNoRenderInFlightForTesting(guard.deadline()))
        << "idle frame " << frame << " of " << frames
        << " still had a render in flight when the hang guard expired (request still queued: "
        << renderer.hasPendingRenderForTesting() << ")";
  }
  RunShellFrame(window, shell);
}

void RunFramesUntilDisplayedSelectionBounds(gui::EditorWindow& window, EditorShell& shell) {
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (EditorShellTestAccess::DisplayedSelectionBoundsCount(shell) > 0u) {
      return;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

/// Hold raster results while a live style edit advances the document.
/// @param window Hidden window driving frames.
/// @param shell Shell whose target is already selected.
/// @return Version of the retained raster/geometry pair.
std::uint64_t HoldRasterWhileLiveDocumentAdvances(gui::EditorWindow& window, EditorShell& shell) {
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  EditorShellTestAccess::HoldRenderResultsForPolls(shell, 64);

  const std::uint64_t presentedVersion = EditorShellTestAccess::DisplayedDocVersion(shell);
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "pen",
                                           });
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "fill",
                                               .propertyValue = "#010203",
                                           });
  (void)EditorShellTestAccess::App(shell).flushFrame();
  RunShellFrame(window, shell);
  return presentedVersion;
}

bool WaitForStyleSourceDecorations(EditorShell& shell) {
  const tests::HangGuard guard;
  do {
    EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
    if (EditorShellTestAccess::StyleSourceDecorationsValid(shell)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  } while (guard.active());

  return false;
}

ImGuiWindow* FindSourceEditorWindow() {
  for (ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
    if (std::string_view(window->Name).find("Source/##source") != std::string_view::npos) {
      return window;
    }
  }
  return nullptr;
}

float SourceEditorContentHeight() {
  const ImGuiWindow* window = FindSourceEditorWindow();
  return window != nullptr ? window->DC.CursorMaxPos.y - window->DC.CursorStartPos.y : 0.0f;
}

namespace {

void SetShortcutKeyEvents(ImGuiIO& io, const std::vector<ImGuiKey>& keys, bool ctrl, bool shift,
                          bool super, bool pressed) {
  if (pressed) {
    if (ctrl) {
      io.AddKeyEvent(ImGuiMod_Ctrl, true);
    }
    if (shift) {
      io.AddKeyEvent(ImGuiMod_Shift, true);
    }
    if (super) {
      io.AddKeyEvent(ImGuiMod_Super, true);
    }
    for (ImGuiKey key : keys) {
      io.AddKeyEvent(key, true);
    }
    return;
  }
  for (ImGuiKey key : keys) {
    io.AddKeyEvent(key, false);
  }
  if (super) {
    io.AddKeyEvent(ImGuiMod_Super, false);
  }
  if (shift) {
    io.AddKeyEvent(ImGuiMod_Shift, false);
  }
  if (ctrl) {
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
  }
}

}  // namespace

void DriveGlobalShortcut(EditorShell& shell, const std::vector<ImGuiKey>& keys, bool ctrl,
                         bool shift, bool super, bool textInputActive,
                         const std::function<void()>& renderUi) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  io.ConfigMacOSXBehaviors = false;
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  SetShortcutKeyEvents(io, keys, ctrl, shift, super, /*pressed=*/true);

  ImGui::NewFrame();
  if (renderUi) {
    renderUi();
  }
  if (textInputActive) {
    io.WantTextInput = true;
  }
  EditorShellTestAccess::HandleGlobalShortcuts(shell);
  ImGui::Render();

  SetShortcutKeyEvents(io, keys, ctrl, shift, super, /*pressed=*/false);
  ImGui::NewFrame();
  if (renderUi) {
    renderUi();
  }
  ImGui::Render();
}

void RenderToolbarFrame(gui::EditorWindow& window, EditorShell& shell, const ImVec2& cursor,
                        const ImVec2& mouse, bool mouseDown) {
  (void)window;
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  ImGui::NewFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(220.0f, 100.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellToolbarMouseHost", nullptr, kHostFlags);
  ImGui::SetCursorScreenPos(cursor);
  EditorShellTestAccess::RenderFillStrokeToolbarWidget(shell);
  ImGui::End();
  ImGui::Render();
}

bool DrawDataContainsColor(ImU32 color) {
  const ImDrawData* drawData = ImGui::GetDrawData();
  if (drawData == nullptr) {
    return false;
  }
  for (int listIndex = 0; listIndex < drawData->CmdListsCount; ++listIndex) {
    const ImDrawList* drawList = drawData->CmdLists[listIndex];
    for (const ImDrawVert& vertex : drawList->VtxBuffer) {
      if (vertex.col == color) {
        return true;
      }
    }
  }
  return false;
}

void ClickToolbar(gui::EditorWindow& window, EditorShell& shell, const ImVec2& cursor,
                  const ImVec2& mouse) {
  RenderToolbarFrame(window, shell, cursor, mouse, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, cursor, mouse, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, cursor, mouse, /*mouseDown=*/false);
}

std::optional<ImVec2> CurrentPopupFirstButtonCenter() {
  ImGuiContext* context = ImGui::GetCurrentContext();
  if (context == nullptr || context->OpenPopupStack.empty() ||
      context->OpenPopupStack.back().Window == nullptr) {
    return std::nullopt;
  }
  const ImGuiWindow* popup = context->OpenPopupStack.back().Window;
  return ImVec2(popup->DC.CursorStartPos.x + 45.0f,
                popup->DC.CursorStartPos.y + ImGui::GetFrameHeight() * 0.5f);
}

void RenderToolPaletteFrame(gui::EditorWindow& window, EditorShell& shell, const ImVec2& paneOrigin,
                            const ImVec2& contentRegion, const ImVec2& mouse, bool mouseDown,
                            const char* capture) {
  if (capture) {
    // INVARIANT: Wait before queuing input so event polling cannot interleave with the test click.
    ExpectPresentationSlot(window);
  }
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellToolPaletteMouseHost", nullptr, kHostFlags);
  EditorShellTestAccess::RenderToolPalette(shell, paneOrigin, contentRegion);
  ImGui::End();
  if (capture) {
    const auto bitmap = window.endFrameAndReadPixels();
    ASSERT_FALSE(bitmap.empty());
    if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
      const auto path = std::filesystem::path(dir) / capture;
      (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(path.string().c_str(), bitmap.pixels,
                                                           bitmap.dimensions.x, bitmap.dimensions.y,
                                                           bitmap.rowBytes / 4u);
    }
  } else {
    window.endFrame();
  }
}

/// Screen center of \p slot's button in the tool palette laid out for \p paneOrigin and
/// \p contentRegion.
ImVec2 ToolbarSlotCenter(EditorShell& shell, const ImVec2& paneOrigin, const ImVec2& contentRegion,
                         ToolbarSlot slot) {
  const Box2d palette =
      EditorShellTestAccess::ToolPaletteScreenRect(shell, paneOrigin, contentRegion);
  const float buttonSize = EditorShellTestAccess::AdaptiveUiLayout(shell).toolButtonSize;
  const float index = static_cast<float>(slot);
  return ImVec2(static_cast<float>(palette.topLeft.x) + 8.0f + index * (buttonSize + 4.0f) +
                    buttonSize * 0.5f,
                static_cast<float>((palette.topLeft.y + palette.bottomRight.y) * 0.5));
}

void RenderPaneMouseFrame(gui::EditorWindow& window, EditorShell& shell,
                          const Vector2d& documentPoint, bool mouseDown,
                          const Vector2d& renderPaneOrigin, const Vector2d& renderPaneSize,
                          bool shift, bool option, bool command, bool doubleClick) {
  const Vector2d screenPoint = shell.viewportForReadback().documentToScreen(documentPoint);

  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  io.AddKeyEvent(ImGuiMod_Shift, shift);
  io.AddKeyEvent(ImGuiMod_Alt, option);
  io.AddKeyEvent(ImGuiMod_Ctrl, command);
  io.AddMousePosEvent(static_cast<float>(screenPoint.x), static_cast<float>(screenPoint.y));
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  if (doubleClick) {
    io.MouseClickedCount[0] = 2;
  }
  EditorShellTestAccess::RenderRenderPane(
      shell, renderPaneOrigin, renderPaneSize,
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  window.endFrame();

  io.AddKeyEvent(ImGuiMod_Ctrl, false);
  io.AddKeyEvent(ImGuiMod_Alt, false);
  io.AddKeyEvent(ImGuiMod_Shift, false);
}

void RenderContextMenuFrame(gui::EditorWindow& window, EditorShell& shell) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }

  window.beginFrame();
  ImGui::SetNextWindowPos(ImVec2(20.0f, 20.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(220.0f, 120.0f), ImGuiCond_Always);
  ImGui::Begin(
      "EditorShellContextMenuHost", nullptr,
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  EditorShellTestAccess::RenderRenderPaneContextMenu(shell);
  ImGui::End();
  window.endFrame();
}

Box2d RenderSourcePaneSplitterFrame(gui::EditorWindow& window, EditorShell& shell,
                                    float sourcePaneWidth, const ImVec2& mouse, bool mouseDown,
                                    float windowWidth) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  EditorShellTestAccess::RenderSourcePaneSplitter(shell, windowWidth, /*paneOriginY=*/0.0f,
                                                  /*paneHeight=*/220.0f, sourcePaneWidth);
  const ImVec2 itemMin = ImGui::GetItemRectMin();
  const ImVec2 itemMax = ImGui::GetItemRectMax();
  window.endFrame();
  return Box2d(Vector2d(itemMin.x, itemMin.y), Vector2d(itemMax.x, itemMax.y));
}

void RenderReferenceHighlightChipFrame(gui::EditorWindow& window, EditorShell& shell,
                                       const ImVec2& mouse, bool mouseDown) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellReferenceChipHost", nullptr, kHostFlags);
  EditorShellTestAccess::RenderReferenceHighlightChip(shell);
  ImGui::End();
  window.endFrame();
}

std::optional<EditingScopeBreadcrumbItem> RenderEditingScopeBreadcrumbFrame(
    gui::EditorWindow& window, EditorShell& shell, const char* expectedLabel, const ImVec2& mouse,
    bool mouseDown) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_Always);
  ImGui::Begin(
      "EditorShellBreadcrumbHost", nullptr,
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  // INVARIANT: Use a zero-ID item to distinguish no scope chip from a submitted button.
  ImGui::Dummy(ImVec2(1.0f, 1.0f));
  EditorShellTestAccess::RenderEditingScopeBreadcrumb(shell);
  std::optional<EditingScopeBreadcrumbItem> item;
  if (ImGui::GetCurrentContext()->LastItemData.ID != 0) {
    item = EditingScopeBreadcrumbItem{ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()),
                                      ImGui::GetCurrentContext()->LastItemData.ID,
                                      ImGui::GetID(expectedLabel), ImGui::IsItemHovered()};
  }
  ImGui::End();
  window.endFrame();
  return item;
}

void RenderSelectionSizeChipFrame(
    gui::EditorWindow& window, EditorShell& shell,
    const SelectionTransformHandleIntent& hoverTransformIntent,
    const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }

  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellSelectionChipHost", nullptr, kHostFlags);
  EditorShellTestAccess::RenderSelectionSizeChip(shell, hoverTransformIntent, activeGesturePreview);
  ImGui::End();
  window.endFrame();
}

void RunHiddenWindowShellConstructsAndRunsFrames(double contentScale) {
  gui::EditorWindow window = MakeHiddenWindow(contentScale);
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(640, 480), contentScale);

  {
    EditorShell emptyShell(window, EditorShellOptions{});
    EXPECT_FALSE(emptyShell.valid());
  }

  EditorShellOptions options;
  options.initialSource = std::string(kInitialSvg);
  options.initialPath = "memory.svg";
  options.editorNoticeText = "test notice";
  EditorShell shell(window, std::move(options));

  ASSERT_TRUE(shell.valid());
  EXPECT_FALSE(shell.selectedElementLabelForReadback().has_value());

  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  const EditorAdaptiveUiLayout& adaptiveLayout = EditorShellTestAccess::AdaptiveUiLayout(shell);
  EXPECT_TRUE(adaptiveLayout.compactTouch());
  EXPECT_FLOAT_EQ(adaptiveLayout.topBarHeight, 52.0f);
  EXPECT_FLOAT_EQ(adaptiveLayout.toolButtonSize, 44.0f);
  EXPECT_FALSE(adaptiveLayout.showPaintControls);
  EXPECT_FALSE(adaptiveLayout.showTextFormatBar);
  EXPECT_FALSE(adaptiveLayout.showCanvasScrollbars);

  const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
  EXPECT_GE(status.viewportDesiredCanvas.x, 0);
  EXPECT_GE(status.viewportDesiredCanvas.y, 0);
  EXPECT_FALSE(shell.selectedElementLabelForReadback().has_value());

  shell.setContentOnlyCaptureForNextFrameForReplay(true);
  shell.overrideViewportForReplay(shell.viewportForReadback());

  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  EXPECT_TRUE(shell.valid());
}

double PreviewSteadyClockSeconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool OpenAndLatchInitialView(gui::EditorWindow& window, EditorShell& shell) {
  for (const tests::HangGuard guard;
       !EditorShellTestAccess::ViewportInitialized(shell) && guard.active();) {
    RunShellFrame(window, shell);
  }
  return EditorShellTestAccess::ViewportInitialized(shell);
}

void RunFrameWithMouse(gui::EditorWindow& window, EditorShell& shell, const ImVec2& mouse,
                       bool mouseDown) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
}

const DocumentPixelCapture* WaitForDocumentPixelCapture(gui::EditorWindow& window,
                                                        EditorShell& shell) {
  for (const tests::HangGuard guard; guard.active();) {
    RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
    if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline())) {
      return nullptr;
    }
    RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
    if (const DocumentPixelCapture* capture = EditorShellTestAccess::PixelCapture(shell)) {
      return capture;
    }
    // INVARIANT: Let the wall-clock debounce mature before input. A fixed count of fast frames
    // does not ensure the canvas commit is due.
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  return nullptr;
}

svg::RendererBitmap CaptureFrameWithMouse(gui::EditorWindow& window, EditorShell& shell,
                                          const ImVec2& mouse) {
  // INVARIANT: Wait before queuing input so event polling cannot interleave with the test click.
  ExpectPresentationSlot(window);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, false);
  window.beginFrame();
  shell.runFrame();
  return window.endFrameAndReadPixels();
}

void WriteEditorScreenshot(const svg::RendererBitmap& bitmap, std::string_view name) {
  const char* outputDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
  ASSERT_NE(outputDir, nullptr);
  ASSERT_FALSE(bitmap.empty());
  const std::filesystem::path path = std::filesystem::path(outputDir) / name;
  EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
      path.string().c_str(), bitmap.pixels, bitmap.dimensions.x, bitmap.dimensions.y,
      bitmap.rowBytes / 4u));
}

svg::RendererBitmap CapturePaintWidgetFrame(gui::EditorWindow& window, EditorShell& shell,
                                            const ImVec2& cursor) {
  ExpectPresentationSlot(window);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(-1.0f, -1.0f);
  io.AddMouseButtonEvent(0, false);
  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(220.0f, 100.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellPaintWidgetCaptureHost", nullptr, kHostFlags);
  ImGui::SetCursorScreenPos(cursor);
  EditorShellTestAccess::RenderFillStrokeToolbarWidget(shell);
  ImGui::End();
  return window.endFrameAndReadPixels();
}

/// Hover, press, and release at @p pos; ImGui buttons fire on release.
void ClickAt(gui::EditorWindow& window, EditorShell& shell, const ImVec2& pos) {
  RunFrameWithMouse(window, shell, pos, /*mouseDown=*/false);
  RunFrameWithMouse(window, shell, pos, /*mouseDown=*/true);
  RunFrameWithMouse(window, shell, pos, /*mouseDown=*/false);
}

}  // namespace donner::editor
