#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/tests/EditorShellTestFixture.h"

namespace donner::editor {

/// \p text with every whitespace character removed.
std::string WithoutWhitespace(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (std::isspace(static_cast<unsigned char>(c)) == 0) {
      out.push_back(c);
    }
  }
  return out;
}

/// Apply one replayed pointer step in document space, then let the renderer settle.
void ApplyReplayPointer(EditorShell& shell, const EditorShellDocumentReplayInput& input) {
  shell.queueDocumentSpaceReplayInputForTesting(input);
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
}

// A replayed rectangle drag creates one element and one undo step; Escape during a second drag
// leaves the document unchanged.
TEST(EditorShellTest, ShapeDragCreatesOneUndoableElementAndEscapeCancels) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string before(app.document().document().source());

  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(60, 20), .leftMouseDown = true, .leftMousePressed = true});
  for (const Vector2d& point : {Vector2d(80, 35), Vector2d(100, 50)}) {
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseDown = true});
  }
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});

  const std::string drawn(app.document().document().source());
  EXPECT_THAT(
      drawn,
      testing::AllOf(testing::HasSubstr(R"( x="60")"), testing::HasSubstr(R"( y="20")"),
                     testing::HasSubstr(R"( width="40")"), testing::HasSubstr(R"( height="30")")));
  ASSERT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Rectangle);

  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(10, 10), .leftMouseDown = true, .leftMousePressed = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(40, 40), .leftMouseDown = true});
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(40, 40), .leftMouseReleased = true});
  // Removing the element leaves the blank line its insertion indented, as every element delete
  // does, so compare the source without whitespace.
  EXPECT_EQ(WithoutWhitespace(app.document().document().source()), WithoutWhitespace(drawn));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);

  app.undo();
  app.flushFrame();
  EXPECT_EQ(std::string(app.document().document().source()), before);
}

/// Press the rectangle tool at document (60, 20) and drag it to (100, 50) with replayed input.
void BeginReplayedRectangleDrag(EditorShell& shell) {
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(60, 20), .leftMouseDown = true, .leftMousePressed = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseDown = true});
  ASSERT_TRUE(EditorShellTestAccess::ToolDragActive(shell));
}

// Undo during a shape drag finishes the shape first, so it undoes the shape, and the rest of the
// drag writes nothing.
TEST(EditorShellTest, UndoDuringAShapeDragUndoesTheFinishedShape) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string before(app.document().document().source());

  BeginReplayedRectangleDrag(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(110, 70), .leftMouseDown = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(110, 70), .leftMouseReleased = true});
  app.flushFrame();

  EXPECT_EQ(std::string(app.document().document().source()), before);
  ASSERT_TRUE(app.canRedo());
  app.redo();
  app.flushFrame();
  EXPECT_THAT(
      std::string(app.document().document().source()),
      testing::AllOf(testing::HasSubstr(R"( width="40")"), testing::HasSubstr(R"( height="30")")));
}

// Cut during a shape drag finishes the shape first and cuts it, and the rest of the drag does not
// bring it back.
TEST(EditorShellTest, CutDuringAShapeDragCutsTheFinishedShape) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string before(app.document().document().source());

  BeginReplayedRectangleDrag(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_X}, /*ctrl=*/true);
  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_THAT(EditorShellTestAccess::ShapeClipboardText(shell),
              testing::HasSubstr(R"( width="40")"));
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(110, 70), .leftMouseDown = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(110, 70), .leftMouseReleased = true});
  app.flushFrame();

  EXPECT_EQ(WithoutWhitespace(app.document().document().source()), WithoutWhitespace(before));
  EXPECT_EQ(app.undoTimeline().entryCount(), 2u) << "the shape, then the cut";
}

// Undo while the pen is drafting a resumed path ends the pen session through its normal finish
// first, so undo removes the whole session and redo brings it back, and the draft does not write
// into the restored document.
TEST(EditorShellTest, UndoWhileThePenDraftsAResumedPathUndoesTheWholeSession) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)"
                        R"(<path id="p" d="M 10 20 L 50 20" fill="none" stroke="black"/></svg>)"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string before(app.document().document().source());
  app.setSelection(*app.document().document().querySelector("#p"));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  const auto click = [&shell](const Vector2d& point) {
    ApplyReplayPointer(shell,
                       {.documentPoint = point, .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseReleased = true});
  };
  click(Vector2d(50, 20));
  ASSERT_TRUE(EditorShellTestAccess::PenIsDrafting(shell)) << "the endpoint resumes the path";
  click(Vector2d(50, 60));
  click(Vector2d(80, 60));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  app.flushFrame();

  EXPECT_FALSE(EditorShellTestAccess::PenIsDrafting(shell));
  EXPECT_EQ(std::string(app.document().document().source()), before);
  ASSERT_TRUE(app.canRedo()) << "the session is one undone step";
  app.redo();
  app.flushFrame();
  EXPECT_THAT(app.document().document().querySelector("#p")->getAttribute("d"),
              testing::Optional(testing::Eq(RcString("M 10 20 L 50 20 L 50 60 L 80 60"))));
}

// Redo during a shape drag does nothing: finishing the shape would record an undo step and so
// clear the very redo history the press asked for.
TEST(EditorShellTest, RedoDuringAShapeDragDoesNothing) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginReplayedRectangleDrag(shell);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  app.flushFrame();
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  app.flushFrame();
  ASSERT_TRUE(app.canRedo());

  BeginReplayedRectangleDrag(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true, /*shift=*/true);

  EXPECT_TRUE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_TRUE(app.canRedo());
}

// Redo while the pen drafts does nothing, for the same reason.
TEST(EditorShellTest, RedoWhileThePenDraftsDoesNothing) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)"
                        R"(<path id="p" d="M 10 20 L 50 20" fill="none" stroke="black"/></svg>)"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(*app.document().document().querySelector("#p"));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  const auto click = [&shell](const Vector2d& point) {
    ApplyReplayPointer(shell,
                       {.documentPoint = point, .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseReleased = true});
  };
  click(Vector2d(50, 20));
  click(Vector2d(50, 60));
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  app.flushFrame();
  ASSERT_TRUE(app.canRedo());

  app.setSelection(*app.document().document().querySelector("#p"));
  click(Vector2d(50, 20));
  click(Vector2d(80, 60));
  ASSERT_TRUE(EditorShellTestAccess::PenIsDrafting(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true, /*shift=*/true);

  EXPECT_TRUE(EditorShellTestAccess::PenIsDrafting(shell));
  EXPECT_TRUE(app.canRedo());
}

// Undo with a one-anchor pen draft discards the draft, which records nothing, and that is all the
// press does: the earlier, unrelated entry stays.
TEST(EditorShellTest, UndoWithAOneAnchorPenDraftOnlyDiscardsTheDraft) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginReplayedRectangleDrag(shell);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  app.flushFrame();
  const std::string drawn(app.document().document().source());

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(5, 75), .leftMouseDown = true, .leftMousePressed = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(5, 75), .leftMouseReleased = true});
  ASSERT_TRUE(EditorShellTestAccess::PenIsDrafting(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  app.flushFrame();

  EXPECT_FALSE(EditorShellTestAccess::PenIsDrafting(shell));
  // Removing the path leaves the blank line its insertion indented, as every element delete does.
  EXPECT_EQ(WithoutWhitespace(app.document().document().source()), WithoutWhitespace(drawn));
  EXPECT_FALSE(app.canRedo());
}

// A shape drag in a document with CRLF line endings and tabs, with the source pane open and clean,
// runs through full frames to the last pointer position: the source sync of its own edits never
// replaces the document, which would end the drag.
TEST(EditorShellTest, ShapeDragInACrlfTabbedDocumentFollowsThePointerToTheEnd) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"120\" height=\"80\" "
                        "viewBox=\"0 0 120 80\">\r\n\t<rect id=\"target\" x=\"10\" y=\"12\" "
                        "width=\"40\" height=\"24\" fill=\"#3366cc\"/>\r\n</svg>\r\n"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  RunIdleFramesToQuiescence(window, shell, 3);
  ASSERT_FALSE(EditorShellTestAccess::SourceTextSyncPending(shell)) << "the pane starts clean";
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  const std::size_t history = app.undoTimeline().entryCount();
  const std::uint64_t generation = app.document().documentGeneration();
  const auto frame = [&](const Vector2d& documentPoint, bool down) {
    const Vector2d screen = shell.viewportForReadback().documentToScreen(documentPoint);
    RunFrameWithMouse(window, shell,
                      ImVec2(static_cast<float>(screen.x), static_cast<float>(screen.y)), down);
  };

  frame(Vector2d(60, 20), false);
  frame(Vector2d(60, 20), true);
  for (const Vector2d& point :
       {Vector2d(70, 25), Vector2d(80, 35), Vector2d(90, 45), Vector2d(100, 50)}) {
    frame(point, true);
    ASSERT_TRUE(EditorShellTestAccess::ToolDragActive(shell)) << "the drag ended early";
  }
  frame(Vector2d(100, 50), false);
  RunIdleFramesToQuiescence(window, shell, 3);

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_EQ(app.document().documentGeneration(), generation) << "no reparse during the drag";
  const std::string source(app.document().document().source());
  EXPECT_THAT(
      source,
      testing::AllOf(testing::HasSubstr(R"( x="60")"), testing::HasSubstr(R"( y="20")"),
                     testing::HasSubstr(R"( width="40")"), testing::HasSubstr(R"( height="30")")));
  EXPECT_EQ(app.undoTimeline().entryCount(), history + 1);
}

/// Load a source with the pane open, apply one source-pane edit, then type a second edit that the
/// typing throttle still holds back (no frame has run since).
void TypeHeldBackSourceEdit(gui::EditorWindow& window, EditorShell& shell) {
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  RunIdleFramesToQuiescence(window, shell, 2);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  std::string text = source.getText();
  ASSERT_THAT(text, testing::HasSubstr("#3366cc"));
  const std::size_t fill = text.find("#3366cc");
  text.replace(fill, 7, "#00aa00");
  source.setText(text);
  RunIdleFramesToQuiescence(window, shell, 2);
  text.replace(fill, 7, "#aa0000");
  source.setText(text);
  ASSERT_TRUE(EditorShellTestAccess::SourceTextSyncPending(shell));
}

// Text typed in the source pane but held back by the typing throttle is applied before a shape
// drag starts, so undoing the shape keeps the text edit.
TEST(EditorShellTest, ShapeDragAppliesHeldBackSourceTextFirst) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_NO_FATAL_FAILURE(TypeHeldBackSourceEdit(window, shell));

  BeginReplayedRectangleDrag(shell);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::AllOf(testing::HasSubstr("#aa0000"), testing::HasSubstr(R"( height="30")")));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  RunIdleFramesToQuiescence(window, shell, 2);
  const std::string source(app.document().document().source());
  EXPECT_THAT(source, testing::HasSubstr("#aa0000")) << "the text edit survives the undo";
  EXPECT_THAT(source, testing::Not(testing::HasSubstr(R"( height="30")")));
}

// The same for a pen path, whose session captures the document when it starts.
TEST(EditorShellTest, PenPathAppliesHeldBackSourceTextFirst) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_NO_FATAL_FAILURE(TypeHeldBackSourceEdit(window, shell));

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  for (const Vector2d& point : {Vector2d(60, 20), Vector2d(100, 50)}) {
    ApplyReplayPointer(shell,
                       {.documentPoint = point, .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseReleased = true});
  }
  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::AllOf(testing::HasSubstr("#aa0000"), testing::HasSubstr("<path")));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  RunIdleFramesToQuiescence(window, shell, 2);
  const std::string source(app.document().document().source());
  EXPECT_THAT(source, testing::HasSubstr("#aa0000")) << "the text edit survives the undo";
  EXPECT_THAT(source, testing::Not(testing::HasSubstr("<path")));
}

/// Open an undo gesture holding one applied fill edit on #target, as a paint popup slider leaves
/// it when the slider is released while the renderer is busy and its end waits for an idle frame.
void OpenDeferredPaintGesture(gui::EditorWindow& window, EditorShell& shell) {
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  app.beginUndoGesture("Fill color");
  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#00aa00"));
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_TRUE(app.undoGestureOpen());
}

/// Whether #target carries the fill the deferred paint gesture applied.
bool TargetHasGestureFill(EditorApp& app) {
  const auto target = app.document().document().querySelector("#target");
  const auto style = target.has_value() ? target->getAttribute("style") : std::nullopt;
  return style.has_value() && std::string(*style).find("#00aa00") != std::string::npos;
}

/// Undo once with the shortcut and settle.
void UndoOnce(gui::EditorWindow& window, EditorShell& shell) {
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  RunIdleFramesToQuiescence(window, shell, 2);
}

// A shape drawn while a paint gesture's end is still deferred gets its own undo step: the press
// records the gesture first, so one undo removes only the shape.
TEST(EditorShellTest, ShapeDragDuringADeferredPaintGestureIsItsOwnUndoStep) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_NO_FATAL_FAILURE(OpenDeferredPaintGesture(window, shell));

  BeginReplayedRectangleDrag(shell);
  EXPECT_FALSE(app.undoGestureOpen());
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr(R"( height="30")"));

  UndoOnce(window, shell);
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::Not(testing::HasSubstr(R"( height="30")")));
  EXPECT_TRUE(TargetHasGestureFill(app)) << "the paint change is a separate step";
  UndoOnce(window, shell);
  EXPECT_FALSE(TargetHasGestureFill(app));
}

// The same for a pen path started while a paint gesture's end is deferred.
TEST(EditorShellTest, PenPathDuringADeferredPaintGestureIsItsOwnUndoStep) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_NO_FATAL_FAILURE(OpenDeferredPaintGesture(window, shell));

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  for (const Vector2d& point : {Vector2d(60, 20), Vector2d(100, 50)}) {
    ApplyReplayPointer(shell,
                       {.documentPoint = point, .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseReleased = true});
  }
  EXPECT_FALSE(app.undoGestureOpen());
  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_THAT(std::string(app.document().document().source()), testing::HasSubstr("<path"));

  UndoOnce(window, shell);
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::Not(testing::HasSubstr("<path")));
  EXPECT_TRUE(TargetHasGestureFill(app)) << "the paint change is a separate step";
  UndoOnce(window, shell);
  EXPECT_FALSE(TargetHasGestureFill(app));
}

/// Render one canvas frame with the pointer at \p documentPoint and the left button \p down.
void ShapeCanvasFrame(gui::EditorWindow& window, EditorShell& shell, const Vector2d& documentPoint,
                      bool down) {
  RenderPaneMouseFrame(window, shell, documentPoint, down, Vector2d(0, 0), Vector2d(640, 480));
}

/// Press the rectangle tool at document (60, 20) and drag it to (100, 50) with live pointer
/// frames.
void BeginLiveRectangleDrag(gui::EditorWindow& window, EditorShell& shell) {
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ShapeCanvasFrame(window, shell, Vector2d(60, 20), false);
  ShapeCanvasFrame(window, shell, Vector2d(60, 20), true);
  for (const Vector2d& point : {Vector2d(80, 35), Vector2d(100, 50), Vector2d(100, 50)}) {
    ShapeCanvasFrame(window, shell, point, true);
  }
  ASSERT_TRUE(EditorShellTestAccess::ToolDragActive(shell));
}

/// Holds read access to a document on another thread, as the renderer does while it draws, until
/// \ref release, or, when asked, until a writer has been waiting for it.
class DocumentReadHolder {
public:
  /// @param document Document to hold.
  /// @param releaseForAWaitingWriter Let go once a writer has waited 20 ms, and record that.
  DocumentReadHolder(svg::SVGDocument& document, bool releaseForAWaitingWriter)
      : thread_([&document, releaseForAWaitingWriter, this] {
          const svg::DocumentReadAccess access = document.readAccess();
          held_.set_value();
          // The lock prefers writers, so a waiting writer shows as a probe that cannot read. It
          // must keep failing for a while: a non-blocking write attempt sets that state briefly.
          std::optional<std::chrono::steady_clock::time_point> blockedSince;
          while (!releaseRequested_.load()) {
            if (releaseForAWaitingWriter) {
              const bool readable = std::async(std::launch::async, [&document] {
                                      return document.tryReadAccess().has_value();
                                    }).get();
              const auto now = std::chrono::steady_clock::now();
              if (readable) {
                blockedSince.reset();
              } else if (!blockedSince.has_value()) {
                blockedSince = now;
              } else if (now - *blockedSince >= std::chrono::milliseconds(20)) {
                writerWaited_ = true;
                return;
              }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }) {
    held_.get_future().wait();
  }
  ~DocumentReadHolder() { release(); }
  DocumentReadHolder(const DocumentReadHolder&) = delete;
  DocumentReadHolder& operator=(const DocumentReadHolder&) = delete;

  /// Let the document go and wait for the thread to end.
  void release() {
    releaseRequested_ = true;
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  /// Whether a writer waited for this holder, which then let go.
  [[nodiscard]] bool writerWaited() const { return writerWaited_.load(); }

private:
  std::promise<void> held_;
  std::atomic<bool> releaseRequested_ = false;
  std::atomic<bool> writerWaited_ = false;
  std::thread thread_;
};

// A shape drag pressed and released while another thread holds the document is buffered whole.
// Its press reaches the tool later, and the tool still gets the drag's end and the modifiers
// held at the release, here Shift for a square.
TEST(EditorShellTest, ShapeDragReleasedBeforeThePressIsDeliveredKeepsItsEnd) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ShapeCanvasFrame(window, shell, Vector2d(60, 20), false);

  {
    app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
    // A frame that blocked on the held document would wait forever, so the holder lets go for a
    // waiting writer and records it, and the test fails at once instead of at the timeout.
    DocumentReadHolder holder(app.document().document(), /*releaseForAWaitingWriter=*/true);
    ShapeCanvasFrame(window, shell, Vector2d(60, 20), true);
    ShapeCanvasFrame(window, shell, Vector2d(80, 35), true);
    RenderPaneMouseFrame(window, shell, Vector2d(100, 50), /*mouseDown=*/false, Vector2d(0, 0),
                         Vector2d(640, 480), /*shift=*/true);
    EXPECT_FALSE(holder.writerWaited()) << "no frame may block on a document another thread holds";
    ASSERT_FALSE(EditorShellTestAccess::ToolDragActive(shell)) << "the press must stay buffered";
  }
  for (int frame = 0; frame < 3; ++frame) {
    ShapeCanvasFrame(window, shell, Vector2d(100, 50), false);
  }
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"re(<rect height="40" [^>]*width="40" x="60" )re"))
      << "a 40 by 30 drag with Shift held at the release draws a 40 square";
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

// Shift let go in the same frame as the button ends the drag without it: the release frame's keys
// and pointer reach the tool before the drag ends.
TEST(EditorShellTest, ShapeDragReleasedWithShiftInOneFrameUsesTheReleaseFrameKeys) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ShapeCanvasFrame(window, shell, Vector2d(60, 20), false);
  // Apply each frame's queued key, pointer and button events together, as one host frame does;
  // the frame helper lets go of Shift after each frame.
  ImGuiIO& io = ImGui::GetIO();
  const bool trickle = io.ConfigInputTrickleEventQueue;
  io.ConfigInputTrickleEventQueue = false;
  for (const Vector2d& point : {Vector2d(60, 20), Vector2d(80, 35), Vector2d(100, 50)}) {
    RenderPaneMouseFrame(window, shell, point, /*mouseDown=*/true, Vector2d(0, 0),
                         Vector2d(640, 480), /*shift=*/true);
  }
  ASSERT_TRUE(EditorShellTestAccess::ToolDragActive(shell));

  RenderPaneMouseFrame(window, shell, Vector2d(100, 50), /*mouseDown=*/false, Vector2d(0, 0),
                       Vector2d(640, 480), /*shift=*/false);
  io.ConfigInputTrickleEventQueue = trickle;
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"re(<rect height="30" [^>]*width="40" x="60" )re"))
      << "the release frame has no Shift, so the drag ends as a 40 by 30 rectangle";
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

// A replayed release delivers its own modifiers too.
TEST(EditorShellTest, ReplayedShapeReleaseUsesTheReleaseFrameModifiers) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  const MouseModifiers shift{.shift = true};
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 20),
                             .leftMouseDown = true,
                             .leftMousePressed = true,
                             .modifiers = shift});
  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(100, 50), .leftMouseDown = true, .modifiers = shift});
  (void)app.flushFrame();
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"re(<rect height="40" [^>]*width="40" x="60" )re"))
      << "Shift held during the drag draws a square";

  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"re(<rect height="30" [^>]*width="40" x="60" )re"))
      << "the release frame has no Shift, so the drag ends as a 40 by 30 rectangle";
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

// A frame that finds the button up ends the drag even when no release event arrived, so the
// shape keeps its undo step and the tool is not left dragging.
TEST(EditorShellTest, ShapeDragEndsWhenTheButtonReleaseIsMissed) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);

  BeginLiveRectangleDrag(window, shell);
  // Drop the held button without a release event, as when the window misses the button-up.
  ImGui::GetIO().ClearInputMouse();
  ShapeCanvasFrame(window, shell, Vector2d(100, 50), false);
  ShapeCanvasFrame(window, shell, Vector2d(100, 50), false);
  app.flushFrame();

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
}

// Returning from a file dialog mid-drag finishes the shape rather than leaving the tool dragging.
TEST(EditorShellTest, FileDialogInputResetFinishesAShapeDrag) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);

  BeginReplayedRectangleDrag(shell);
  EditorShellTestAccess::ResetFileDialogInput(shell);
  app.flushFrame();

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
}

// A drag frame whose pointer and keys did not change asks for no new frame.
TEST(EditorShellTest, UnchangedShapeDragFrameRequestsNoRender) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  BeginReplayedRectangleDrag(shell);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  shell.queueDocumentSpaceReplayInputForTesting(
      {.documentPoint = Vector2d(100, 50), .leftMouseDown = true});
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  EXPECT_FALSE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
}

// A shape or pen press where no container accepts new artwork flashes the refusing container, as
// other refused edits do.
TEST(EditorShellTest, DrawingToolPressWithNoInsertionTargetFlashesTheLock) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  for (const ImGuiKey toolKey : {ImGuiKey_M, ImGuiKey_P}) {
    SCOPED_TRACE(ImGui::GetKeyName(toolKey));
    EditorShell shell(window, OptionsWithSource(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" data-donner-locked="true">
  <rect id="background" width="120" height="80" fill="#ffffff"/>
</svg>)svg"));
    ASSERT_TRUE(shell.valid());
    EditorApp& app = EditorShellTestAccess::App(shell);
    const std::string before(app.document().document().source());

    DriveGlobalShortcut(shell, {toolKey});
    ApplyReplayPointer(
        shell,
        {.documentPoint = Vector2d(60, 20), .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 20), .leftMouseReleased = true});

    const std::optional<svg::SVGElement> flashed =
        EditorShellTestAccess::LockedRejectionFlashElement(shell);
    EXPECT_THAT(flashed, testing::Optional(app.document().document().svgElement()));
    EXPECT_EQ(std::string(app.document().document().source()), before);
  }
}

TEST(EditorShellTest, XrayClickPicksFrontAndHoldCanPickThroughAGroup) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "X-ray Selection",
      .initialWidth = 1050,
      .initialHeight = 740,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  ASSERT_TRUE(window.valid());
  EditorShell shell(
      window,
      OptionsWithSource(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="220" viewBox="0 0 300 220">
    <g><g><rect id="base" x="30" y="40" width="190" height="150" rx="12" fill="#455372"/>
    <circle id="disc" cx="175" cy="100" r="65" fill="#a26954"/></g></g></svg>)svg"));
  for (int i = 0; i < 5; ++i) {
    RunFrameWithMouse(window, shell, ImVec2(-10, -10), false);
    ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  }
  ImGui::GetIO().AddKeyEvent(ImGuiKey_A, true);
  RunFrameWithMouse(window, shell, ImVec2(-10, -10), false);
  ImGui::GetIO().AddKeyEvent(ImGuiKey_A, false);
  const auto at = [&](double x, double y) {
    const auto p = shell.viewportForReadback().documentToScreen(Vector2d(x, y));
    return ImVec2(p.x, p.y);
  };
  const ImVec2 overlap = at(155, 110);
  RunFrameWithMouse(window, shell, overlap, false);
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsDirectSelect(shell));
  WriteEditorScreenshot(CaptureFrameWithMouse(window, shell, overlap), "xray-hover.png");
  ASSERT_EQ(EditorShellTestAccess::XrayCandidateCount(shell), 2u) << overlap.x << "," << overlap.y;
  EXPECT_TRUE(EditorShellTestAccess::XrayMatchesIdentityOffset(shell, 0, 0));
  EXPECT_FALSE(EditorShellTestAccess::XrayMatchesIdentityOffset(shell, 0, 1));
  EXPECT_FALSE(EditorShellTestAccess::XrayMatchesIdentityOffset(shell, 1, 0));
  ClickAt(window, shell, overlap);
  EXPECT_EQ(shell.selectedElementLabelForReadback(), "<circle> #disc");
  const ImVec2 hold = at(178, 117);
  RunFrameWithMouse(window, shell, hold, true);
  // INVARIANT: Advance through the press deadline on the test clock without a host timing
  // dependency.
  ImGui::GetIO().MouseDownDuration[0] = 0.36f;
  const ImVec2 holdJitter(hold.x + 1.0f, hold.y);
  RunFrameWithMouse(window, shell, holdJitter, true);
  RunFrameWithMouse(window, shell, holdJitter, false);
  const auto first = CurrentPopupFirstButtonCenter();
  ASSERT_TRUE(first.has_value());
  const ImVec2 backRow(first->x, first->y + ImGui::GetTextLineHeightWithSpacing() +
                                     ImGui::GetFrameHeightWithSpacing() +
                                     ImGui::GetStyle().ItemSpacing.y);
  WriteEditorScreenshot(CaptureFrameWithMouse(window, shell, backRow), "xray-picker.png");
  ClickAt(window, shell, backRow);
  EXPECT_EQ(shell.selectedElementLabelForReadback(), "<rect> #base");
  EXPECT_FALSE(CurrentPopupFirstButtonCenter().has_value());

  ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
  ClickAt(window, shell, overlap);
  ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
  RunFrameWithMouse(window, shell, overlap, false);
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().size(), 2u);
}

TEST(EditorShellTest, ToolbarEyedropperButtonArmsWithoutSamplingItsActivationClick) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  const ImVec2 paneOrigin(0.0f, 0.0f);
  const ImVec2 contentRegion(640.0f, 480.0f);
  const ImVec2 eyedropperCenter =
      ToolbarSlotCenter(shell, paneOrigin, contentRegion, ToolbarSlot::Eyedropper);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter,
                         /*mouseDown=*/false);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter,
                         /*mouseDown=*/true);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(false));
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter,
                         /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
}

TEST(EditorShellTest, StrokeColorPopupEyedropperButtonTargetsStroke) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kStrokeSwatch(57.0f, 76.0f);
  ClickToolbar(window, shell, kWidgetCursor, kStrokeSwatch);
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  ClickToolbar(window, shell, kWidgetCursor, kStrokeSwatch);
  // INVARIANT: The pointer must land below the paint type row to activate the eyedropper.
  const std::optional<ImVec2> popupButton = CurrentPopupFirstButtonCenter();
  ASSERT_THAT(popupButton, testing::Optional(testing::_));
  const ImVec2 pickButton(popupButton->x, popupButton->y + internal::kPaintTypeButtonSize +
                                              ImGui::GetStyle().ItemSpacing.y);
  RenderToolbarFrame(window, shell, kWidgetCursor, pickButton, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kWidgetCursor, pickButton, /*mouseDown=*/true);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(false));
  RenderToolbarFrame(window, shell, kWidgetCursor, pickButton, /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::EyedropperTargetsStroke(shell), testing::Eq(true));
}

TEST(EditorShellTest, ActivePaintSwatchRoutesToolbarAndShortcutWithoutChangingSource) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="4" y="4" width="40" height="40" fill="red" stroke="blue"/>
</svg>)";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  const std::string sourceBefore(app.document().document().source());
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kStrokeOnly(57.0f, 76.0f);
  constexpr ImVec2 kFillOnly(28.0f, 48.0f);

  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(false));
  ClickToolbar(window, shell, kWidgetCursor, kStrokeOnly);
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  EXPECT_THAT(CurrentPopupFirstButtonCenter(), testing::Eq(std::nullopt));
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(sourceBefore));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));

  const ImVec2 paneOrigin(0.0f, 0.0f);
  const ImVec2 contentRegion(640.0f, 480.0f);
  const ImVec2 eyedropperCenter =
      ToolbarSlotCenter(shell, paneOrigin, contentRegion, ToolbarSlot::Eyedropper);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter, false);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter, true);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter, false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::EyedropperTargetsStroke(shell), testing::Eq(true));

  ClickToolbar(window, shell, kWidgetCursor, kFillOnly);
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(false));
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(false));
  EXPECT_THAT(EditorShellTestAccess::EyedropperCaptureEnabled(shell), testing::Eq(false));
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(sourceBefore));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));

  DriveGlobalShortcut(shell, {ImGuiKey_I});
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::EyedropperTargetsStroke(shell), testing::Eq(false));
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(false));
}

TEST(EditorShellTest, SingleNoneControlClearsActiveSelectedStrokeWithOneUndo) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="first" x="4" y="4" width="20" height="20" fill="red" stroke="blue"/>
<rect id="second" x="30" y="4" width="20" height="20" fill="green" stroke="black"/>
</svg>)";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Optional(testing::_));
  ASSERT_THAT(second, testing::Optional(testing::_));
  app.setSelection(std::vector<svg::SVGElement>{*first, *second});
  const std::string before(document.source());
  const std::string fillBefore = app.activePaintStyle().fill;
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  ClickToolbar(window, shell, kWidgetCursor, ImVec2(57.0f, 76.0f));
  ASSERT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  ClickToolbar(window, shell, kWidgetCursor, ImVec2(76.0f, 73.0f));
  EXPECT_THAT(app.activePaintStyle().stroke, testing::Eq("none"));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq(fillBefore));
  EXPECT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(document.source()), testing::Ne(before));
  EXPECT_THAT(std::string(*first->getAttribute("style")), testing::HasSubstr("stroke: none"));
  EXPECT_THAT(std::string(*second->getAttribute("style")), testing::HasSubstr("stroke: none"));
  ASSERT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Set stroke to none")));
  app.undo();
  app.flushFrame();
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(app.selectedElements()[0].id()), testing::Eq("first"));
  EXPECT_THAT(std::string(app.selectedElements()[1].id()), testing::Eq("second"));
  app.redo();
  app.flushFrame();
  EXPECT_THAT(std::string(document.source()), testing::Ne(before));
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
}

/// A point \p offset into the saturation and value square of the solid color picker of the open
/// paint popup, below the paint type row and the Pick from document button.
std::optional<ImVec2> SolidPaintPickerPoint(const ImVec2& offset) {
  ImGuiContext* context = ImGui::GetCurrentContext();
  if (context == nullptr || context->OpenPopupStack.empty() ||
      context->OpenPopupStack.back().Window == nullptr) {
    return std::nullopt;
  }
  const ImGuiWindow* popup = context->OpenPopupStack.back().Window;
  const float rowsAbove = internal::kPaintTypeButtonSize + ImGui::GetStyle().ItemSpacing.y +
                          ImGui::GetFrameHeightWithSpacing();
  return ImVec2(popup->DC.CursorStartPos.x + offset.x,
                popup->DC.CursorStartPos.y + rowsAbove + offset.y);
}

TEST(EditorShellTest, SolidColorPickerDragIsOneUndoStep) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="4" y="4" width="40" height="40" fill="red"/>
</svg>)";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  const std::string before(document.source());
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kFillSwatch(28.0f, 48.0f);
  ClickToolbar(window, shell, kWidgetCursor, kFillSwatch);
  RenderToolbarFrame(window, shell, kWidgetCursor, kFillSwatch, /*mouseDown=*/false);

  const std::optional<ImVec2> start = SolidPaintPickerPoint(ImVec2(30.0f, 30.0f));
  ASSERT_THAT(start, testing::Ne(std::nullopt));
  RenderToolbarFrame(window, shell, kWidgetCursor, *start, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kWidgetCursor, *start, /*mouseDown=*/true);
  for (int step = 1; step <= 4; ++step) {
    const ImVec2 point(start->x + 8.0f * step, start->y + 6.0f * step);
    RenderToolbarFrame(window, shell, kWidgetCursor, point, /*mouseDown=*/true);
  }
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u));
  const ImVec2 end(start->x + 32.0f, start->y + 24.0f);
  RenderToolbarFrame(window, shell, kWidgetCursor, end, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kWidgetCursor, end, /*mouseDown=*/false);

  EXPECT_THAT(std::string(document.source()), testing::Ne(before));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Change fill color")));
  app.undo();
  app.flushFrame();
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
}

/// Center of paint type button @p index (None, Solid, Linear, Radial) in the open paint popup.
std::optional<ImVec2> PaintTypeButtonCenter(int index) {
  ImGuiContext* context = ImGui::GetCurrentContext();
  if (context == nullptr || context->OpenPopupStack.empty() ||
      context->OpenPopupStack.back().Window == nullptr) {
    return std::nullopt;
  }
  const ImGuiWindow* popup = context->OpenPopupStack.back().Window;
  const float step = internal::kPaintTypeButtonSize + ImGui::GetStyle().ItemSpacing.x;
  return ImVec2(popup->DC.CursorStartPos.x + step * static_cast<float>(index) +
                    internal::kPaintTypeButtonSize * 0.5f,
                popup->DC.CursorStartPos.y + internal::kPaintTypeButtonSize * 0.5f);
}

/// A point on the gradient ramp at @p offset, or in the stop marker band below it.
ImVec2 RampPoint(const EditorShell& shell, double offset, bool markerBand) {
  const Box2d ramp = EditorShellTestAccess::PaintRampRect(shell);
  const double y = markerBand ? ramp.bottomRight.y - internal::kGradientStopBandHeight * 0.5
                              : ramp.topLeft.y + internal::kGradientRampHeight * 0.5;
  return ImVec2(static_cast<float>(ramp.topLeft.x + offset * internal::kGradientRampWidth),
                static_cast<float>(y));
}

/// Press at @p from, move through @p steps frames to @p to, and release there.
void DragInToolbarPopup(gui::EditorWindow& window, EditorShell& shell, const ImVec2& cursor,
                        const ImVec2& from, const ImVec2& to, int steps = 4) {
  RenderToolbarFrame(window, shell, cursor, from, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, cursor, from, /*mouseDown=*/true);
  for (int step = 1; step <= steps; ++step) {
    const float t = static_cast<float>(step) / static_cast<float>(steps);
    RenderToolbarFrame(window, shell, cursor,
                       ImVec2(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t),
                       /*mouseDown=*/true);
  }
  RenderToolbarFrame(window, shell, cursor, to, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, cursor, to, /*mouseDown=*/false);
}

std::vector<double> PopupStopOffsets(const EditorShell& shell) {
  std::vector<double> offsets;
  const auto& gradient = EditorShellTestAccess::PaintPopup(shell).gradient();
  if (gradient.has_value()) {
    for (const GradientStopDescription& stop : gradient->stops) {
      offsets.push_back(stop.offset);
    }
  }
  return offsets;
}

TEST(EditorShellTest, PaintPopupEditsAGradientWithOneUndoStepPerGesture) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="4" y="4" width="40" height="40" fill="red"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  const std::string before(document.source());
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kFillSwatch(28.0f, 48.0f);
  ClickToolbar(window, shell, kWidgetCursor, kFillSwatch);
  RenderToolbarFrame(window, shell, kWidgetCursor, kFillSwatch, /*mouseDown=*/false);
  const auto undoCount = [&] { return app.undoTimeline().entryCount(); };

  const std::optional<ImVec2> linear = PaintTypeButtonCenter(2);
  ASSERT_THAT(linear, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kWidgetCursor, *linear);
  EXPECT_THAT(undoCount(), testing::Eq(1u));
  EXPECT_THAT(std::string(*target->getAttribute("style")),
              testing::HasSubstr("fill: url(#target-fill)"));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::LinearGradient));
  RenderToolbarFrame(window, shell, kWidgetCursor, kFillSwatch, /*mouseDown=*/false);

  ClickToolbar(window, shell, kWidgetCursor, RampPoint(shell, 0.5, /*markerBand=*/false));
  EXPECT_THAT(undoCount(), testing::Eq(2u));
  EXPECT_THAT(PopupStopOffsets(shell),
              testing::Pointwise(testing::DoubleNear(0.01), {0.0, 0.5, 1.0}));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).selectedStop(), testing::Optional(1u));

  DragInToolbarPopup(window, shell, kWidgetCursor, RampPoint(shell, 0.5, /*markerBand=*/true),
                     RampPoint(shell, 0.75, /*markerBand=*/true));
  EXPECT_THAT(undoCount(), testing::Eq(3u));
  EXPECT_THAT(PopupStopOffsets(shell),
              testing::Pointwise(testing::DoubleNear(0.01), {0.0, 0.75, 1.0}));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq(kMoveGradientStopLabel)));

  const ImVec2 grab = RampPoint(shell, 0.75, /*markerBand=*/true);
  DragInToolbarPopup(window, shell, kWidgetCursor, grab, ImVec2(grab.x, grab.y + 60.0f));
  EXPECT_THAT(undoCount(), testing::Eq(4u));
  EXPECT_THAT(PopupStopOffsets(shell), testing::Pointwise(testing::DoubleNear(0.01), {0.0, 1.0}));

  const std::optional<ImVec2> solid = PaintTypeButtonCenter(1);
  ASSERT_THAT(solid, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kWidgetCursor, *solid);
  EXPECT_THAT(undoCount(), testing::Eq(5u));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(), testing::Eq(PaintKind::Solid));
  EXPECT_THAT(std::string(document.source()), testing::Not(testing::HasSubstr("Gradient")));

  for (int step = 0; step < 5; ++step) {
    app.undo();
    app.flushFrame();
  }
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
}

TEST(EditorShellTest, PaintPopupMixedSelectionAppliesTheChosenTypeToAll) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
<rect id="a" x="4" y="4" width="20" height="20" fill="url(#g)"/>
<rect id="b" x="30" y="4" width="20" height="20" fill="blue"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  app.setSelection(
      std::vector<svg::SVGElement>{*document.querySelector("#a"), *document.querySelector("#b")});
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kFillSwatch(28.0f, 48.0f);
  ClickToolbar(window, shell, kWidgetCursor, kFillSwatch);
  RenderToolbarFrame(window, shell, kWidgetCursor, kFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(), testing::Eq(PaintKind::Mixed));

  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kWidgetCursor, *radial);
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::RadialGradient));
  EXPECT_THAT(std::string(*document.querySelector("#a")->getAttribute("style")),
              testing::HasSubstr("fill: url(#a-fill)"));
  EXPECT_THAT(std::string(*document.querySelector("#b")->getAttribute("style")),
              testing::HasSubstr("fill: url(#b-fill)"));
}

TEST(EditorShellTest, PaintKeysSwitchSwapDefaultAndClearPaint) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)" stroke="green"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  const std::string before(document.source());

  DriveGlobalShortcut(shell, {ImGuiKey_X});
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  DriveGlobalShortcut(shell, {ImGuiKey_X});
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(false));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));

  DriveGlobalShortcut(shell, {ImGuiKey_Slash});
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Set fill to none")));
  EXPECT_THAT(std::string(*target->getAttribute("style")), testing::HasSubstr("fill: none"));
  EXPECT_THAT(document.querySelector("#g"), testing::Eq(std::nullopt));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq("none"));

  DriveGlobalShortcut(shell, {ImGuiKey_X}, /*ctrl=*/false, /*shift=*/true);
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Swap fill and stroke")));
  EXPECT_THAT(std::string(*target->getAttribute("style")), testing::HasSubstr("stroke: none"));

  DriveGlobalShortcut(shell, {ImGuiKey_D});
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Default fill and stroke")));
  EXPECT_THAT(std::string(*target->getAttribute("style")), testing::HasSubstr("fill: #ffffff"));
  EXPECT_THAT(std::string(*target->getAttribute("style")), testing::HasSubstr("stroke: #000000"));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq("#ffffff"));
  EXPECT_THAT(app.activePaintStyle().stroke, testing::Eq("#000000"));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(3u));

  for (int step = 0; step < 3; ++step) {
    app.undo();
    app.flushFrame();
  }
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
}

bool DrawDataContainsTexture(ImTextureID texture) {
  const ImDrawData* drawData = ImGui::GetDrawData();
  if (drawData == nullptr) {
    return false;
  }
  for (int listIndex = 0; listIndex < drawData->CmdListsCount; ++listIndex) {
    for (const ImDrawCmd& command : drawData->CmdLists[listIndex]->CmdBuffer) {
      if (command.GetTexID() == texture) {
        return true;
      }
    }
  }
  return false;
}

/// A rectangle filled with a two-stop gradient, alone in the document.
constexpr std::string_view kGradientTargetSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="0.5" stop-color="green"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)"/>
</svg>)svg";

/// A rectangle filled with a gradient that has no stop markers.
constexpr std::string_view kEmptyGradientTargetSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"/></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)"/>
</svg>)svg";

constexpr ImVec2 kPaintWidgetCursor(20.0f, 40.0f);
constexpr ImVec2 kPaintFillSwatch(28.0f, 48.0f);

/// Select #target and open the fill popup on it.
void OpenFillPopupOnTarget(gui::EditorWindow& window, EditorShell& shell) {
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  ClickToolbar(window, shell, kPaintWidgetCursor, kPaintFillSwatch);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
}

/// End a render started by `EditorShellTestAccess::BeginHeldRender` and drop its result.
void ReleaseHeldRender(RenderWorker& renderer) {
  renderer.setReplayDocumentAccessBlockedForTesting(false);
  renderer.cancelInFlight();
  EXPECT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  std::ignore = renderer.pollResult();
}

/// Open the fill popup on #target and hold a render, so popup edits wait for the renderer.
RenderWorker& OpenFillPopupBehindAHeldRender(gui::EditorWindow& window, EditorShell& shell) {
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  OpenFillPopupOnTarget(window, shell);
  RenderWorker& renderer = EditorShellTestAccess::BeginHeldRender(shell);
  EXPECT_TRUE(renderer.isBusy());
  // INVARIANT: The popup must observe a busy frame before the next edit can be deferred.
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  return renderer;
}

TEST(EditorShellTest, PaintPopupDefersEditsWhileTheRendererOwnsTheDocument) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::string before(app.document().document().source());
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));

  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);
  ASSERT_TRUE(renderer.isBusy()) << "the click must land while the renderer owns the document";
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::LinearGradient));

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::RadialGradient));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

TEST(EditorShellTest, PaintPopupEmptyRampAddAndMoveDoesNotReportAChangedPaint) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kEmptyGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  OpenFillPopupOnTarget(window, shell);

  const ImVec2 press = RampPoint(shell, 0.25, /*markerBand=*/false);
  const ImVec2 move = RampPoint(shell, 0.75, /*markerBand=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, press, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, press, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, move, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, move, /*mouseDown=*/false);
  app.flushFrame();

  EXPECT_THAT(PopupStopOffsets(shell), testing::Pointwise(testing::DoubleNear(1e-6), {0.25}));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell), testing::IsEmpty());
}

TEST(EditorShellTest, PaintPopupDeferredEmptyRampAddAndMoveDoesNotReportAChangedPaint) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kEmptyGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);

  const ImVec2 press = RampPoint(shell, 0.25, /*markerBand=*/false);
  const ImVec2 move = RampPoint(shell, 0.75, /*markerBand=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, press, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, press, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, move, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, move, /*mouseDown=*/false);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();

  EXPECT_THAT(PopupStopOffsets(shell), testing::Pointwise(testing::DoubleNear(1e-6), {0.25}));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell), testing::IsEmpty());
}

/// Two rectangles: #target filled with a three-stop gradient, #other with a solid color.
constexpr std::string_view kGradientAndSolidSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="0.5" stop-color="green"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)"/>
<rect id="other" x="48" y="4" width="12" height="12" fill="orange"/>
</svg>)svg";

TEST(EditorShellTest, PaintPopupDropsADeferredEditWhenTheSelectionChanges) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientAndSolidSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::string before(app.document().document().source());
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);

  const auto other = app.document().document().querySelector("#other");
  ASSERT_THAT(other, testing::Optional(testing::_));
  app.setSelection(*other);
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u));
}

TEST(EditorShellTest, PaintPopupDropsADeferredEditWhenItCloses) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::string before(app.document().document().source());
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);

  ImGui::NewFrame();
  ImGui::ClosePopupToLevel(0, /*restore_focus_to_window_under_popup=*/false);
  ImGui::Render();
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
}

TEST(EditorShellTest, PaintPopupRunsEveryDeferredDiscreteEdit) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  ClickToolbar(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.25, /*markerBand=*/false));
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  const PaintPopupController& popup = EditorShellTestAccess::PaintPopup(shell);
  EXPECT_THAT(popup.kind(), testing::Eq(PaintKind::RadialGradient));
  ASSERT_THAT(popup.gradient(), testing::Ne(std::nullopt));
  EXPECT_THAT(popup.gradient()->stops, testing::SizeIs(4u));
}

TEST(EditorShellTest, PaintPopupDeferredStopDragReadsTheCurrentStops) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  OpenFillPopupOnTarget(window, shell);

  const ImVec2 grab = RampPoint(shell, 0.01, /*markerBand=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PaintPopup(shell).draggingStop());

  // INVARIANT: Insert before the first drag move so a stale stop index would move the wrong stop.
  RenderWorker& renderer = EditorShellTestAccess::BeginHeldRender(shell);
  ASSERT_TRUE(renderer.isBusy());
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.4, true), true);
  ASSERT_THAT(AddGradientStop(app, PaintProperty::Fill, 0.3),
              testing::Eq(PaintEditResult::Applied));
  app.flushFrame();
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.4, true), true);

  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.9, true), true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.9, true), false);
  app.flushFrame();
  const std::string source(app.document().document().source());
  EXPECT_THAT(source, testing::ContainsRegex(R"(offset="0\.3[0-9]*" stop-color=)"));
  EXPECT_THAT(source, testing::ContainsRegex(R"(offset="0\.9[0-9]*" stop-color="red")"));
}

TEST(EditorShellTest, PaintPopupQueuesStopMovesBehindADeferredRampPress) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);

  const ImVec2 grab = RampPoint(shell, 0.01, /*markerBand=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.8, /*markerBand=*/true),
                     /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.8, /*markerBand=*/true),
                     /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).draggingStop(), testing::IsFalse());

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();

  EXPECT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"(offset="0\.8[0-9]*" stop-color="red")"));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).draggingStop(), testing::IsFalse());
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

TEST(EditorShellTest, PaintPopupKeepsDeferredEditsQueuedWhenTheRendererTurnsBusy) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  // INVARIANT: Start rendering between applying the first queued edit and flushing it.
  EditorShellTestAccess::RunPaintPopupEdit(
      shell,
      [&] {
        ASSERT_THAT(AddGradientStop(app, PaintProperty::Fill, 0.25),
                    testing::Eq(PaintEditResult::Applied));
        EditorShellTestAccess::BeginHeldRender(shell);
        EditorShellTestAccess::FlushPaintPopupEdit(shell);
      },
      /*valueControl=*/0);
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  ASSERT_TRUE(renderer.isBusy());
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  const PaintPopupController& popup = EditorShellTestAccess::PaintPopup(shell);
  EXPECT_THAT(popup.kind(), testing::Eq(PaintKind::RadialGradient));
  ASSERT_THAT(popup.gradient(), testing::Ne(std::nullopt));
  EXPECT_THAT(popup.gradient()->stops, testing::SizeIs(4u));
}

/// Number of gradient stops in the document source.
std::size_t SourceStopCount(EditorApp& app) {
  const std::string source(app.document().document().source());
  std::size_t count = 0;
  for (std::size_t at = source.find("<stop"); at != std::string::npos;
       at = source.find("<stop", at + 1)) {
    ++count;
  }
  return count;
}

// A stop dragged off the ramp and released while the renderer is busy defers its removal. A
// shape press before the renderer is idle still removes it, inside the stop drag's undo step,
// and the shape is a separate step.
TEST(EditorShellTest, ShapePressFinishesADeferredStopRemovalFirst) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  // Pick the rectangle tool first: tool shortcuts do not fire while the popup is open.
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  OpenFillPopupOnTarget(window, shell);
  ASSERT_THAT(SourceStopCount(app), testing::Eq(3u));

  // Drag the green stop off the ramp while the renderer is idle.
  const ImVec2 grab = RampPoint(shell, 0.5, /*markerBand=*/true);
  const ImVec2 off(grab.x, grab.y + 60.0f);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PaintPopup(shell).dragDetached());

  // Release it while the renderer is busy, so the removal waits.
  RenderWorker& renderer = EditorShellTestAccess::BeginHeldRender(shell);
  ASSERT_TRUE(renderer.isBusy());
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/false);
  ASSERT_TRUE(app.undoGestureOpen());
  ASSERT_THAT(SourceStopCount(app), testing::Eq(3u));

  // Press the rectangle tool on the canvas before the renderer is idle, with another thread
  // reading the document as a drawing renderer does: the press waits for it.
  {
    svg::SVGDocument& document = app.document().document();
    document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
    DocumentReadHolder reader(document, /*releaseForAWaitingWriter=*/true);
    shell.queueDocumentSpaceReplayInputForTesting(
        {.documentPoint = Vector2d(46, 6), .leftMouseDown = true, .leftMousePressed = true});
    EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
    reader.release();
    EXPECT_TRUE(reader.writerWaited()) << "the press waited for the reading thread";
  }
  EXPECT_FALSE(app.undoGestureOpen());
  ReleaseHeldRender(renderer);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 30), .leftMouseDown = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 30), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr(R"( height="24")"));
  EXPECT_THAT(SourceStopCount(app), testing::Eq(2u)) << "the stop dragged off is removed";

  UndoOnce(window, shell);
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::Not(testing::HasSubstr(R"( height="24")")));
  EXPECT_THAT(SourceStopCount(app), testing::Eq(2u)) << "the removal is not the shape's step";
  UndoOnce(window, shell);
  EXPECT_THAT(SourceStopCount(app), testing::Eq(3u));
}

// When the stop removal still cannot run at the shape press, because edits keep queueing, the
// press records the gesture with what landed and the popup says the rest was not applied. The
// removal's later end then edits nothing, rather than the drawn shape, and the shape stays its own
// undo step.
TEST(EditorShellTest, ShapePressDropsPopupWorkThatCannotRunWithANotice) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  OpenFillPopupOnTarget(window, shell);
  ASSERT_THAT(SourceStopCount(app), testing::Eq(3u));

  // Drag the green stop off the ramp, and release it while the renderer is busy.
  const ImVec2 grab = RampPoint(shell, 0.5, /*markerBand=*/true);
  const ImVec2 off(grab.x, grab.y + 60.0f);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PaintPopup(shell).dragDetached());
  RenderWorker& renderer = EditorShellTestAccess::BeginHeldRender(shell);
  ASSERT_TRUE(renderer.isBusy());
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/false);
  ASSERT_TRUE(app.undoGestureOpen());

  // An edit is queued and the forced run gets no flush rounds, so its gesture end stays deferred.
  const std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "data-queued", "1"));
  EditorShellTestAccess::SetForcedPaintPopupFlushRounds(shell, 0);
  shell.queueDocumentSpaceReplayInputForTesting(
      {.documentPoint = Vector2d(46, 6), .leftMouseDown = true, .leftMousePressed = true});
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  EditorShellTestAccess::SetForcedPaintPopupFlushRounds(shell, 4);
  EXPECT_FALSE(app.undoGestureOpen()) << "the press records the gesture with what landed";
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell),
              testing::HasSubstr("Some edits were not applied"));

  ReleaseHeldRender(renderer);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 30), .leftMouseDown = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 30), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_FALSE(EditorShellTestAccess::PaintPopup(shell).draggingStop());
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr(R"( height="24")"));
  EXPECT_THAT(SourceStopCount(app), testing::Eq(3u))
      << "the dropped removal edits neither the target nor the drawn shape";

  UndoOnce(window, shell);
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::Not(testing::HasSubstr(R"( height="24")")))
      << "the shape is its own step";
  EXPECT_THAT(SourceStopCount(app), testing::Eq(3u));
}

TEST(EditorShellTest, PaintPopupQueuesANewEditBehindWaitingOnes) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  std::vector<std::string> ran;
  EditorShellTestAccess::RunPaintPopupEdit(
      shell,
      [&] {
        ran.push_back("first");
        ASSERT_THAT(AddGradientStop(app, PaintProperty::Fill, 0.25),
                    testing::Eq(PaintEditResult::Applied));
        EditorShellTestAccess::BeginHeldRender(shell);
        EditorShellTestAccess::FlushPaintPopupEdit(shell);
      },
      /*valueControl=*/0);
  EditorShellTestAccess::RunPaintPopupEdit(shell, [&] { ran.push_back("second"); }, 0);
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  ASSERT_THAT(ran, testing::ElementsAre("first"));

  // INVARIANT: A new edit in this frame must not overtake the queued edit.
  EditorShellTestAccess::RunPaintPopupEdit(shell, [&] { ran.push_back("third"); }, 0);
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(ran, testing::ElementsAre("first", "second", "third"));
}

TEST(EditorShellTest, PaintPopupDeferredRampPressAfterASwitchToSolidDoesNothing) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::optional<ImVec2> solid = PaintTypeButtonCenter(1);
  ASSERT_THAT(solid, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *solid);
  ClickToolbar(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.25, /*markerBand=*/false));

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(), testing::Eq(PaintKind::Solid));
  EXPECT_FALSE(EditorShellTestAccess::PaintPopup(shell).draggingStop());
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

/// A rectangle filled with a solid color, alone in the document.
constexpr std::string_view kSolidTargetSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="4" y="4" width="40" height="40" fill="orange"/>
</svg>)svg";

TEST(EditorShellTest, PaintPopupDeferredPickerColorAfterASwitchToAGradientDoesNothing) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kSolidTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::optional<ImVec2> linear = PaintTypeButtonCenter(2);
  ASSERT_THAT(linear, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *linear);
  const std::optional<ImVec2> picker = SolidPaintPickerPoint(ImVec2(30.0f, 30.0f));
  ASSERT_THAT(picker, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *picker);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::LinearGradient));
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr("fill: url(#target-fill)"));
}

TEST(EditorShellTest, PaintPopupFullQueuePreservesValuesAndRefusesOverflow) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  std::vector<int> ran;
  for (int control = 1; control <= 16; ++control) {
    EditorShellTestAccess::RunPaintPopupEdit(
        shell, [&ran, control] { ran.push_back(control); }, static_cast<ImGuiID>(control));
  }
  EditorShellTestAccess::RunPaintPopupEdit(shell, [&ran] { ran.push_back(0); }, 0);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(ran, testing::SizeIs(16u));
  EXPECT_THAT(ran, testing::ElementsAre(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16));
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell), testing::Not(testing::IsEmpty()));
}

TEST(EditorShellTest, PaintPopupFullQueueRefusesADiscreteEditWithANotice) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  int ran = 0;
  for (int edit = 0; edit < 17; ++edit) {
    EditorShellTestAccess::RunPaintPopupEdit(shell, [&ran] { ++ran; }, 0);
  }
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell), testing::Not(testing::IsEmpty()));

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(ran, testing::Eq(16));
}

TEST(EditorShellTest, PaintPopupClosedAfterItsDraggedStopDisappearsLeavesNoGestureOpen) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  OpenFillPopupOnTarget(window, shell);

  const ImVec2 grab = RampPoint(shell, 0.99, /*markerBand=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PaintPopup(shell).draggingStop());

  ASSERT_THAT(RemoveGradientStop(app, PaintProperty::Fill, 2),
              testing::Eq(PaintEditResult::Applied));
  app.flushFrame();
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  EXPECT_FALSE(EditorShellTestAccess::PaintPopup(shell).draggingStop());

  // INVARIANT: Keep the button held so closing the popup must end the gesture.
  ImGui::GetIO().AddMouseButtonEvent(0, true);
  ImGui::NewFrame();
  ImGui::ClosePopupToLevel(0, /*restore_focus_to_window_under_popup=*/false);
  ImGui::Render();
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_FALSE(app.undoGestureOpen());
}

TEST(EditorShellTest, PaintKeysRefuseReadOnlyPaintWithoutChangingAnything) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<style>#locked { fill: orange !important }</style>
<rect id="locked" x="4" y="4" width="40" height="40" stroke="green"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  app.setSelection(*document.querySelector("#locked"));
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  const std::string before(document.source());
  const ActivePaintStyle paintBefore = app.activePaintStyle();

  for (const ImGuiKey key : {ImGuiKey_D, ImGuiKey_Slash}) {
    DriveGlobalShortcut(shell, {key});
    app.flushFrame();
    EXPECT_THAT(std::string(document.source()), testing::Eq(before)) << ImGui::GetKeyName(key);
    EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u)) << ImGui::GetKeyName(key);
    EXPECT_THAT(app.activePaintStyle().fill, testing::Eq(paintBefore.fill))
        << ImGui::GetKeyName(key);
    EXPECT_THAT(app.activePaintStyle().stroke, testing::Eq(paintBefore.stroke))
        << ImGui::GetKeyName(key);
  }
}

TEST(EditorShellTest, NoneKeyClearsPaintWhileOtherEditsAreQueued) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  app.setSelection(*document.querySelector("#target"));
  ASSERT_TRUE(app.setStylePropertyOnSelection("opacity", "0.5"));
  ASSERT_TRUE(app.document().hasPendingMutations());

  DriveGlobalShortcut(shell, {ImGuiKey_Slash});
  app.flushFrame();
  const std::string style(*document.querySelector("#target")->getAttribute("style"));
  EXPECT_THAT(style, testing::HasSubstr("fill: none"));
  EXPECT_THAT(style, testing::HasSubstr("opacity: 0.5"));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq("none"));
}

/// Capture a frame of the toolbar paint widget and its open popup. The host window matches
/// \ref RenderToolbarFrame, since a popup belongs to the window that opened it.
svg::RendererBitmap CapturePaintPopupFrame(gui::EditorWindow& window, EditorShell& shell,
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
  ImGui::Begin("EditorShellToolbarMouseHost", nullptr, kHostFlags);
  ImGui::SetCursorScreenPos(cursor);
  EditorShellTestAccess::RenderFillStrokeToolbarWidget(shell);
  ImGui::End();
  return window.endFrameAndReadPixels();
}

/// Render popup frames until the gradient ramp preview from the render worker has landed.
bool SettleGradientRampPreview(gui::EditorWindow& window, EditorShell& shell,
                               const ImVec2& cursor) {
  return tests::WaitUntil([&] {
    RenderToolbarFrame(window, shell, cursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
    EditorShellTestAccess::PollAuxiliaryPreviewResult(shell);
    return EditorShellTestAccess::GradientRampPreviewSettled(shell);
  });
}

TEST(EditorShellTest, GradientRampKeepsItsLastPreviewUntilTheNextLands) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  OpenFillPopupOnTarget(window, shell);
  ASSERT_TRUE(SettleGradientRampPreview(window, shell, kPaintWidgetCursor));
  const ImTextureID settled = EditorShellTestAccess::GradientRampPreviewTexture(shell);
  ASSERT_NE(settled, ImTextureID{});
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(DrawDataContainsTexture(settled));

  ASSERT_THAT(SetGradientStopColor(app, PaintProperty::Fill, 1, css::RGBA(0, 0, 0, 255)),
              testing::Eq(PaintEditResult::Applied));
  app.flushFrame();
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::GradientRampPreviewInFlight(shell));
  EXPECT_TRUE(DrawDataContainsTexture(settled));
}

TEST(EditorShellTest, GradientRampDoesNotRetryAFailedPreview) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  OpenFillPopupOnTarget(window, shell);
  ASSERT_TRUE(EditorShellTestAccess::GradientRampPreviewInFlight(shell));
  EditorShellTestAccess::FailGradientRampPreview(shell);

  // INVARIANT: Consume the failed request before checking for unintended retries.
  RenderWorker& renderer = EditorShellTestAccess::Renderer(shell);
  ASSERT_TRUE(tests::WaitUntil([&] { return renderer.pollSampleThumbnailResult().has_value(); }));
  for (int frame = 0; frame < 3; ++frame) {
    RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f),
                       /*mouseDown=*/false);
    EXPECT_FALSE(EditorShellTestAccess::GradientRampPreviewInFlight(shell)) << "frame " << frame;
  }
}

TEST(EditorShellTest, PaintPopupScreenshots) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Paint popup screenshots",
      .initialWidth = 640,
      .initialHeight = 480,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<style>#locked { fill: orange !important }</style>
<defs><linearGradient id="g"><stop offset="0" stop-color="#e0306a"/><stop offset="0.6" stop-color="#f6c343" stop-opacity="0.7"/><stop offset="1" stop-color="#2464d8"/></linearGradient></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)"/>
<rect id="locked" x="48" y="4" width="10" height="10"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  app.setSelection(*document.querySelector("#target"));
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kFillSwatch(28.0f, 48.0f);
  ClickToolbar(window, shell, kWidgetCursor, kFillSwatch);
  ASSERT_TRUE(SettleGradientRampPreview(window, shell, kWidgetCursor));
  ClickToolbar(window, shell, kWidgetCursor, RampPoint(shell, 0.6, /*markerBand=*/true));
  ASSERT_THAT(EditorShellTestAccess::PaintPopup(shell).selectedStop(), testing::Optional(1u));
  WriteEditorScreenshot(CapturePaintPopupFrame(window, shell, kWidgetCursor),
                        "paint_popup_linear.png");

  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kWidgetCursor, *radial);
  ASSERT_TRUE(SettleGradientRampPreview(window, shell, kWidgetCursor));
  WriteEditorScreenshot(CapturePaintPopupFrame(window, shell, kWidgetCursor),
                        "paint_popup_radial.png");

  app.setSelection(*document.querySelector("#locked"));
  RenderToolbarFrame(window, shell, kWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(), testing::Eq(PaintKind::ReadOnly));
  WriteEditorScreenshot(CapturePaintPopupFrame(window, shell, kWidgetCursor),
                        "paint_popup_read_only.png");
}

TEST(EditorShellTest, FillAndStrokeForegroundWidgetScreenshots) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Fill and Stroke foreground screenshots",
      .initialWidth = 640,
      .initialHeight = 480,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  WriteEditorScreenshot(CapturePaintWidgetFrame(window, shell, kWidgetCursor),
                        "fill_stroke_fill_active.png");
  ClickToolbar(window, shell, kWidgetCursor, ImVec2(57.0f, 76.0f));
  ASSERT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  WriteEditorScreenshot(CapturePaintWidgetFrame(window, shell, kWidgetCursor),
                        "fill_stroke_stroke_active.png");
}

}  // namespace donner::editor
