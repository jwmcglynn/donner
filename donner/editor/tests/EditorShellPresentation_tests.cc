#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/tests/EditorShellTestFixture.h"

namespace donner::editor {

namespace {

ImGuiWindow* ActiveSourceCompletionWindow() {
  for (ImGuiWindow* item : ImGui::GetCurrentContext()->Windows) {
    if (item->Active && !item->Hidden &&
        std::string_view(item->Name).starts_with("TextEditorAutocomplete##")) {
      return item;
    }
  }
  return nullptr;
}

svg::RendererBitmap CropSuggestionWindow(const svg::RendererBitmap& image, ImRect bounds,
                                         ImVec2 displaySize) {
  const auto pixel = [](float coordinate, float display, int extent) {
    return std::clamp(static_cast<int>(coordinate * extent / display), 0, extent);
  };
  const Vector2i origin(pixel(bounds.Min.x, displaySize.x, image.dimensions.x),
                        pixel(bounds.Min.y, displaySize.y, image.dimensions.y));
  const Vector2i limit(pixel(bounds.Max.x, displaySize.x, image.dimensions.x),
                       pixel(bounds.Max.y, displaySize.y, image.dimensions.y));
  return tests::CropBitmap(image, origin, limit - origin);
}

}  // namespace

TEST(EditorShellTest, SvgAndCssSourcePaletteScreenshot) {
  constexpr std::string_view kSource = R"SVG(<svg xmlns="http://www.w3.org/2000/svg"
     class="aurora" viewBox="0 0 480 240">
  <style>
    @import url("palette.css") layer(base);

    .aurora {
      --glow: #76e6c5;
      --edge: #ffab85;
    }

    .ribbon {
      fill: url(#spectrum);
      stroke: var(--edge);
      stroke-width: 3px;
      stroke-dasharray: 8px 4px;
      stroke-dashoffset: 2px;
      stroke-dashoffset: calc(12px - 10px);
    }
  </style>

  <defs>
    <linearGradient id="spectrum" x2="100%" y2="100%">
      <stop offset="0%" stop-color="#7068df"/>
      <stop offset="100%" stop-color="var(--glow)"/>
    </linearGradient>
  </defs>
  <g transform="translate(20 16)">
    <path class="ribbon" d="M0 116 Q96 12 210 80 T440 50 L440 170 Q180 92 0 180 Z"/>
  </g>
</svg>)SVG";
  constexpr int kWidth = 760;
  constexpr int kHeight = 475;
  gui::EditorWindow window(TestWindowOptions({
      .title = "SVG and CSS source palette",
      .initialWidth = kWidth,
      .initialHeight = kHeight,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  TextEditor& editor = EditorShellTestAccess::Source(shell);
  editor.setText(kSource);
  editor.setShowWhitespaces(false);
  editor.setCursorPosition(Coordinates(0, 0));
  const auto paint = [&] {
    window.beginFrame();
    EditorShellTestAccess::RenderSourcePane(shell, 0, kHeight, kWidth, window.editorFonts().code);
  };
  paint();
  window.endFrame();
  paint();
  const auto pixels = window.endFrameAndReadPixels();
  ASSERT_FALSE(pixels.empty());
  EXPECT_THAT(editor.getText(), testing::Eq(kSource));
  WriteEditorScreenshot(pixels, "svg_css_source_palette.png");
}

TEST(EditorShellTest, CssSourceColoringAndCompletionScreenshot) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "CSS source coloring and completion screenshot",
      .initialWidth = 900,
      .initialHeight = 640,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  ImGui::GetIO().ConfigInputTrickleEventQueue = false;
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  constexpr std::string_view kCssLine = ".card { fill: n }";
  constexpr std::string_view kSource = R"(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .card { fill: n }
  </style>
  <rect class="card" width="80" height="60" style="stroke: #222"/>
</svg>)";
  source.setText(kSource);
  // INVARIANT: Include the source line's four-space indent when placing the cursor.
  source.setCursorPosition(Coordinates(2, static_cast<int>(kCssLine.find("fill: n") + 7 + 4)));
  source.setActiveAutocomplete(true);

  const auto drawSource = [&] {
    if (ImGuiWindow* sourceWindow = FindSourceEditorWindow()) {
      ImGui::FocusWindow(sourceWindow);
    }
    EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 640.0f, 680.0f, window.editorFonts().code);
  };
  window.beginFrame();
  drawSource();
  window.endFrame();
  ASSERT_NE(FindSourceEditorWindow(), nullptr);
  ImGui::FocusWindow(FindSourceEditorWindow());
  ImGui::GetIO().AddInputCharacter('o');
  window.beginFrame();
  drawSource();
  window.endFrame();
  window.beginFrame();
  drawSource();
  ASSERT_TRUE(source.isAutocompleteOpen());
  window.endFrame();
  ExpectPresentationSlot(window);
  window.beginFrame();
  drawSource();
  const ImGuiWindow* popup = ActiveSourceCompletionWindow();
  ASSERT_THAT(popup, testing::NotNull());
  const ImRect bounds = popup->Rect();
  const ImVec2 displaySize = ImGui::GetIO().DisplaySize;
  const svg::RendererBitmap screenshot = window.endFrameAndReadPixels();
  ASSERT_FALSE(screenshot.empty());

  // INVARIANT: Draw the reference suggestion explicitly above the editor so the comparison
  // detects a popup hidden by ordinary focus ordering.
  window.beginFrame();
  drawSource();
  ImGuiWindow* referenceWindow = ActiveSourceCompletionWindow();
  ASSERT_THAT(referenceWindow, testing::NotNull());
  ImGui::BringWindowToDisplayFront(referenceWindow);
  const auto reference = window.endFrameAndReadPixels();
  ASSERT_THAT(reference.dimensions, testing::Eq(screenshot.dimensions));
  tests::CompareBitmapToBitmap(CropSuggestionWindow(screenshot, bounds, displaySize),
                               CropSuggestionWindow(reference, bounds, displaySize),
                               "css_source_completion_visible", tests::PixelmatchIdentityParams());

  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
  window.beginFrame();
  drawSource();
  window.endFrame();
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
  window.beginFrame();
  drawSource();
  ASSERT_FALSE(source.isAutocompleteOpen());
  window.endFrame();
  EXPECT_THAT(source.getText(), testing::HasSubstr("fill: no"));
  WriteEditorScreenshot(screenshot, "css_source_coloring_completion.png");
}

TEST(EditorShellTest, SampledFillChangesSelectedStylesInOneUndoAndDefaultsNewText) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="first" x="2" y="2" width="20" height="20" fill="red"/>
<rect id="second" x="30" y="2" width="20" height="20" fill="blue"/>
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

  EditorShellTestAccess::ApplySampledColor(shell, /*stroke=*/false, css::RGBA(51, 102, 153, 128));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq("#33669980"));
  EXPECT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(*first->getAttribute("style")), testing::HasSubstr("fill: #33669980"));
  EXPECT_THAT(std::string(*second->getAttribute("style")), testing::HasSubstr("fill: #33669980"));
  ASSERT_THAT(app.undoTimeline().nextUndoLabel(), testing::Optional(testing::_));
  EXPECT_THAT(*app.undoTimeline().nextUndoLabel(), testing::Eq("Sample document color"));
  app.undo();
  app.flushFrame();
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(app.selectedElements()[0].id()), testing::Eq("first"));
  EXPECT_THAT(std::string(app.selectedElements()[1].id()), testing::Eq("second"));
  app.redo();
  app.flushFrame();
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(app.selectedElements()[0].id()), testing::Eq("first"));
  EXPECT_THAT(std::string(app.selectedElements()[1].id()), testing::Eq("second"));
}

TEST(EditorShellTest, StrokeTargetUpdatesAuthoringDefaultWithoutDocumentUndo) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  const std::string before(shell.documentSourceForReadback().value_or(""));
  ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/true), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::EyedropperTargetsStroke(shell), testing::Eq(true));
  EditorShellTestAccess::ApplySampledColor(shell, /*stroke=*/true, css::RGBA(17, 34, 51, 255));
  EditorShellTestAccess::CancelEyedropper(shell, /*restorePreviousTool=*/true);
  EXPECT_THAT(EditorShellTestAccess::App(shell).activePaintStyle().stroke, testing::Eq("#112233"));
  EXPECT_THAT(shell.documentSourceForReadback(), testing::Optional(testing::Eq(before)));
  EXPECT_THAT(EditorShellTestAccess::App(shell).canUndo(), testing::Eq(false));
}

TEST(EditorShellTest, EyedropperSamplesDonnerTextAndShowsEdgeLoupe) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Eyedropper integration test",
      .initialWidth = 1600,
      .initialHeight = 900,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kTextSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="240" height="120">
<text id="donner" x="10" y="75" font-family="sans-serif" font-size="48"
 style="fill:#53c4f1">Donner</text></svg>)";
  EditorShell shell(window, OptionsWithSource(kTextSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/false), testing::Eq(true));

  const DocumentPixelCapture* capture = WaitForDocumentPixelCapture(window, shell);
  ASSERT_NE(capture, nullptr) << "The composed worker readback never reached the live canvas.";

  const ViewportState& viewport = shell.viewportForReadback();
  const Vector2d textScreen = viewport.documentToScreen(Vector2d(18.0, 55.0));
  const std::optional<Vector2i> pixel =
      DocumentPixelIndexAtScreenPoint(viewport, capture->identity.rasterViewport, textScreen);
  ASSERT_THAT(pixel, testing::Optional(testing::_));
  const std::optional<css::RGBA> color = ReadDocumentPixel(capture->bitmap, *pixel);
  ASSERT_THAT(color, testing::Optional(testing::_));
  EXPECT_EQ(color->r, 0x53);
  EXPECT_EQ(color->g, 0xc4);
  EXPECT_EQ(color->b, 0xf1);
  EXPECT_GE(color->a, 240)
      << "The sampled glyph point should remain nearly opaque across GPU antialiasing variants";

  const Vector2d edgeScreen = viewport.documentToScreen(Vector2d(2.0, 2.0));
  const std::optional<Vector2i> edgePixel =
      DocumentPixelIndexAtScreenPoint(viewport, capture->identity.rasterViewport, edgeScreen);
  ASSERT_THAT(edgePixel, testing::Optional(testing::_));
  EXPECT_THAT(edgePixel->x, testing::Lt(5));
  EXPECT_THAT(edgePixel->y, testing::Lt(5));
  const svg::RendererBitmap screenshot = CaptureFrameWithMouse(
      window, shell, ImVec2(static_cast<float>(edgeScreen.x), static_cast<float>(edgeScreen.y)));
  WriteEditorScreenshot(screenshot, "eyedropper_loupe_document_edge.png");
  const ImVec2 textMouse(static_cast<float>(textScreen.x), static_cast<float>(textScreen.y));
  RunFrameWithMouse(window, shell, textMouse, false);
  RunFrameWithMouse(window, shell, textMouse, true);
  RunFrameWithMouse(window, shell, textMouse, false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::App(shell).activePaintStyle().fill, testing::Eq("#53c4f1"));

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  MouseModifiers modifiers;
  modifiers.doubleClick = true;
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 108.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
      .modifiers = modifiers,
  });
  RunShellFrame(window, shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 108.0),
      .leftMouseReleased = true,
  });
  RunShellFrame(window, shell);
  ImGui::GetIO().AddInputCharactersUTF8("SVG");
  RunShellFrame(window, shell);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunShellFrame(window, shell);
  ASSERT_THAT(EditorShellTestAccess::App(shell).selectedElements(), testing::SizeIs(1));
  const svg::SVGElement& newText = EditorShellTestAccess::App(shell).selectedElements().front();
  EXPECT_THAT(newText.type(), testing::Eq(svg::ElementType::Text));
  EXPECT_THAT(std::string(newText.id()), testing::Ne("donner"));
  const std::string newTextContent =
      newText.withReadAccess([&newText](svg::DocumentReadAccess&, EntityHandle) {
        return std::string(newText.cast<svg::SVGTextElement>().textContent());
      });
  EXPECT_THAT(newTextContent, testing::Eq("SVG"));
  ASSERT_THAT(newText.getAttribute("style"), testing::Optional(testing::_));
  EXPECT_THAT(std::string(*newText.getAttribute("style")), testing::HasSubstr("fill: #53c4f1"));
  const std::optional<svg::SVGElement> originalDonner =
      EditorShellTestAccess::App(shell).document().document().querySelector("#donner");
  ASSERT_THAT(originalDonner, testing::Optional(testing::_));
  const std::string originalContent =
      originalDonner->withReadAccess([&originalDonner](svg::DocumentReadAccess&, EntityHandle) {
        return std::string(originalDonner->cast<svg::SVGTextElement>().textContent());
      });
  EXPECT_THAT(originalContent, testing::Eq("Donner"));
}

namespace {

/// Source with enough lines before and after a resource that a focus partition computed against
/// stale line numbers lands on unrelated markup.
std::string SourceFocusInsertionSvg() {
  std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"240\" height=\"160\">\n"
      "<defs>\n";
  for (int i = 0; i < 6; ++i) {
    source += "<linearGradient id=\"gradient-" + std::to_string(i) + "\">\n";
    source += "<stop offset=\"0\" stop-color=\"red\"/>\n";
    source += "<stop offset=\"1\" stop-color=\"blue\"/>\n";
    source += "</linearGradient>\n";
  }
  source += "</defs>\n";
  for (int i = 0; i < 24; ++i) {
    source += "<rect id=\"filler-" + std::to_string(i) + "\" x=\"" + std::to_string(200 + i) +
              "\" y=\"150\" width=\"1\" height=\"1\"/>\n";
  }
  source += "</svg>\n";
  return source;
}

int LineAtOffset(std::string_view text, std::size_t offset) {
  return static_cast<int>(std::count(text.begin(), text.begin() + offset, '\n'));
}

/// Describe which source lines the active focus partition keeps visible.
std::string DescribeFocusLines(const TextEditor& source) {
  const std::string text = source.getText();
  std::string description;
  const int lineCount = LineAtOffset(text, text.size()) + 1;
  std::size_t lineStart = 0;
  for (int line = 0; line < lineCount; ++line) {
    const std::size_t lineEnd = std::min(text.find('\n', lineStart), text.size());
    description +=
        source.isPositionInsideFocusRange(Coordinates(line, 0)) ? "  shown " : " folded ";
    description += std::to_string(line) + ": " + text.substr(lineStart, lineEnd - lineStart);
    description += "\n";
    lineStart = lineEnd + 1;
  }
  return description;
}

/// Run frames until the render worker is idle and every queued writeback reached the source pane.
void SettleShellFrames(gui::EditorWindow& window, EditorShell& shell) {
  const tests::HangGuard guard;
  for (int attempt = 0; attempt < 6; ++attempt) {
    RunShellFrame(window, shell);
    ASSERT_TRUE(
        shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline()));
  }
  RunShellFrame(window, shell);
}

/// Expect the focused source view to show the whole selected element, and to fold unrelated
/// filler markup.
void ExpectFocusShowsSelectedElement(EditorShell& shell, std::string_view contentMarker,
                                     std::string_view closeTag) {
  EditorApp& app = EditorShellTestAccess::App(shell);
  const TextEditor& source = EditorShellTestAccess::Source(shell);
  const std::string text = source.getText();
  ASSERT_EQ(text, internal::CanonicalizeForTextEditor(app.document().document().source()))
      << "the source pane must mirror the document before focus is checked";
  ASSERT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));
  ASSERT_TRUE(source.hasFocusPartition()) << DescribeFocusLines(source);

  const std::size_t markerOffset = text.find(contentMarker);
  ASSERT_NE(markerOffset, std::string::npos) << text;
  const std::size_t openOffset = text.rfind('<', markerOffset);
  ASSERT_NE(openOffset, std::string::npos);
  // INVARIANT: A selected node may still be self-closing; its source ends at the first closing
  // form.
  const std::size_t closeOffset =
      std::min(text.find(closeTag, markerOffset), text.find("/>", markerOffset));
  ASSERT_NE(closeOffset, std::string::npos) << text;
  const int openLine = LineAtOffset(text, openOffset);
  const int closeLine = LineAtOffset(text, closeOffset);
  for (int line = openLine; line <= closeLine; ++line) {
    EXPECT_TRUE(source.isPositionInsideFocusRange(Coordinates(line, 0)))
        << "selected element line " << line << " is folded away\n"
        << DescribeFocusLines(source);
  }

  const std::size_t fillerOffset = text.find("id=\"filler-12\"");
  ASSERT_NE(fillerOffset, std::string::npos);
  EXPECT_FALSE(source.isPositionInsideFocusRange(Coordinates(LineAtOffset(text, fillerOffset), 0)))
      << "unrelated markup should stay folded\n"
      << DescribeFocusLines(source);
}

}  // namespace

TEST(EditorShellTest, SourceFocusRevealsNewTextWhileCreatingAndTyping) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-new-text.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));
  SettleShellFrames(window, shell);

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  MouseModifiers doubleClick;
  doubleClick.doubleClick = true;
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 60.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
      .modifiers = doubleClick,
  });
  RunShellFrame(window, shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 60.0),
      .leftMouseReleased = true,
  });
  SettleShellFrames(window, shell);

  ASSERT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  ASSERT_THAT(EditorShellTestAccess::App(shell).selectedElements(), testing::SizeIs(1));
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().front().type(),
            svg::ElementType::Text);
  {
    SCOPED_TRACE("after creating the text element");
    ExpectFocusShowsSelectedElement(shell, "x=\"20\" y=\"60\"", "</text>");
  }

  for (const char* typed : {"S", "V", "G"}) {
    ImGui::GetIO().AddInputCharactersUTF8(typed);
    SettleShellFrames(window, shell);
    SCOPED_TRACE(std::string("after typing ") + typed);
    ExpectFocusShowsSelectedElement(shell, "x=\"20\" y=\"60\"", "</text>");
  }
  EXPECT_NE(EditorShellTestAccess::Source(shell).getText().find("SVG</text>"), std::string::npos);
}

TEST(EditorShellTest, DisablingSourceFocusClearsPendingEditPartitionImmediately) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  for (const bool flushBeforeDisable : {false, true}) {
    SCOPED_TRACE(flushBeforeDisable ? "writeback awaiting source pane" : "queued insertion");
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "focus-disable.svg"));
    ASSERT_THAT(shell.valid(), testing::Eq(true));
    EditorApp& app = EditorShellTestAccess::App(shell);
    auto target = app.document().document().querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    app.setSelection(*target);
    EditorShellTestAccess::SetSourceFocusMode(shell, true);
    TextEditor& source = EditorShellTestAccess::Source(shell);
    ASSERT_THAT(source.hasFocusPartition(), testing::Eq(true));

    svg::SVGDocument& document = app.document().document();
    svg::SVGRectElement inserted = svg::SVGRectElement::Create(document);
    inserted.setAttribute("id", "inserted");
    app.applyMutation(EditorCommand::InsertElementCommand(document.svgElement(), inserted));
    if (flushBeforeDisable) {
      ASSERT_THAT(app.flushFrame(), testing::Eq(true));
      ASSERT_THAT(app.document().hasUnmirroredSourceDeltas(), testing::Eq(true));
    } else {
      ASSERT_THAT(app.document().hasPendingMutations(), testing::Eq(true));
    }
    const std::string beforeText = source.getText();
    const auto beforeVersion = app.document().currentFrameVersion();
    const bool beforePending = app.document().hasPendingMutations();
    const bool beforeUnmirrored = app.document().hasUnmirroredSourceDeltas();

    EditorShellTestAccess::SetSourceFocusMode(shell, false);
    EXPECT_THAT(EditorShellTestAccess::SourceFocusMode(shell), testing::Eq(false));
    EXPECT_THAT(source.hasFocusPartition(), testing::Eq(false));
    EXPECT_THAT(source.getText(), testing::Eq(beforeText));
    EXPECT_THAT(app.document().currentFrameVersion(), testing::Eq(beforeVersion));
    EXPECT_THAT(app.document().hasPendingMutations(), testing::Eq(beforePending));
    EXPECT_THAT(app.document().hasUnmirroredSourceDeltas(), testing::Eq(beforeUnmirrored));
  }
}

TEST(EditorShellTest, SourceFocusWaitsForInsertedElementToReachSourcePane) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: Select the inserted element while source still lacks it. Cover both queued insertion
  // and finished mutation with deferred writeback.
  for (const bool flushBeforeHighlight : {false, true}) {
    SCOPED_TRACE(flushBeforeHighlight ? "flushed, writeback pending" : "insertion still queued");
    EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-insert.svg"));
    ASSERT_TRUE(shell.valid());
    SettleShellFrames(window, shell);

    EditorApp& app = EditorShellTestAccess::App(shell);
    svg::SVGDocument& document = app.document().document();
    svg::SVGRectElement inserted = svg::SVGRectElement::Create(document);
    inserted.setAttribute("id", "inserted");
    inserted.setAttribute("width", "5");
    inserted.setAttribute("height", "5");
    app.applyMutation(EditorCommand::InsertElementCommand(document.svgElement(), inserted));
    app.setSelection(inserted);
    if (flushBeforeHighlight) {
      ASSERT_TRUE(app.flushFrame());
    }
    EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell);

    SettleShellFrames(window, shell);
    ExpectFocusShowsSelectedElement(shell, "id=\"inserted\"", "/>");
  }
}

TEST(EditorShellTest, SourceFocusRevealsNewPenPath) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-pen.svg"));
  ASSERT_TRUE(shell.valid());
  SettleShellFrames(window, shell);

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  for (const Vector2d& point : {Vector2d(20.0, 60.0), Vector2d(100.0, 60.0)}) {
    shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
        .documentPoint = point,
        .leftMouseDown = true,
        .leftMousePressed = true,
    });
    RunShellFrame(window, shell);
    shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
        .documentPoint = point,
        .leftMouseReleased = true,
    });
    SettleShellFrames(window, shell);
  }

  ASSERT_THAT(EditorShellTestAccess::App(shell).selectedElements(), testing::SizeIs(1));
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().front().type(),
            svg::ElementType::Path);
  ExpectFocusShowsSelectedElement(shell, "<path", "/>");
}

TEST(EditorShellTest, SourceFocusRevealsPastedShape) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-paste.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);
  SettleShellFrames(window, shell);

  EditorApp& app = EditorShellTestAccess::App(shell);
  std::optional<svg::SVGElement> source = app.document().document().querySelector("#filler-3");
  ASSERT_TRUE(source.has_value());
  app.setSelection(*source);
  SettleShellFrames(window, shell);
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  ASSERT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));

  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  SettleShellFrames(window, shell);

  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1));
  EXPECT_EQ(std::string(app.selectedElements().front().id()), "filler-3_pasted");
  ExpectFocusShowsSelectedElement(shell, "id=\"filler-3_pasted\"", "/>");
}

TEST(EditorShellTest, SourceFocusFollowsSelectedElementMovedByDocumentEdit) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  struct SourceMovingEdit {
    const char* name;
    std::function<void(EditorShell&)> apply;
  };
  const std::vector<SourceMovingEdit> edits = {
      {"Bring to Front shortcut",
       [](EditorShell& shell) {
         DriveGlobalShortcut(shell, {ImGuiKey_RightBracket}, /*ctrl=*/true, /*shift=*/true);
       }},
      {"Send Backward shortcut",
       [](EditorShell& shell) {
         DriveGlobalShortcut(shell, {ImGuiKey_LeftBracket}, /*ctrl=*/true);
       }},
      {"sibling above deleted",
       [](EditorShell& shell) {
         EditorApp& app = EditorShellTestAccess::App(shell);
         std::optional<svg::SVGElement> sibling =
             app.document().document().querySelector("#filler-1");
         ASSERT_THAT(sibling, testing::Optional(testing::_));
         app.applyMutation(EditorCommand::DeleteElementCommand(*sibling));
       }},
  };

  for (const SourceMovingEdit& edit : edits) {
    SCOPED_TRACE(edit.name);
    EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-move.svg"));
    ASSERT_TRUE(shell.valid());
    SettleShellFrames(window, shell);

    EditorApp& app = EditorShellTestAccess::App(shell);
    std::optional<svg::SVGElement> target = app.document().document().querySelector("#filler-3");
    ASSERT_THAT(target, testing::Optional(testing::_));
    app.setSelection(*target);
    SettleShellFrames(window, shell);
    {
      SCOPED_TRACE("before the edit");
      ExpectFocusShowsSelectedElement(shell, "id=\"filler-3\"", "/>");
    }

    const std::string sourceBefore(app.document().document().source());
    edit.apply(shell);
    SettleShellFrames(window, shell);

    ASSERT_NE(std::string(app.document().document().source()), sourceBefore);
    ASSERT_THAT(app.selectedElements(), testing::ElementsAre(*target));
    ExpectFocusShowsSelectedElement(shell, "id=\"filler-3\"", "/>");
    EXPECT_THAT(
        EditorShellTestAccess::Source(shell).getSelectedText(),
        testing::AllOf(testing::StartsWith("<rect id=\"filler-3\""), testing::EndsWith("/>")))
        << "the source selection highlight should cover the moved element";
  }
}

TEST(EditorShellTest, SourceFocusFollowsZOrderAfterTypingThatChangedNothing) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-retype.svg"));
  ASSERT_TRUE(shell.valid());
  SettleShellFrames(window, shell);

  // INVARIANT: A reported typed edit that leaves source unchanged must not consume the later
  // document edit's focus scroll.
  TextEditor& source = EditorShellTestAccess::Source(shell);
  const std::size_t retypedOffset = source.getText().find("<rect id=\"filler-1\"");
  ASSERT_NE(retypedOffset, std::string::npos);
  source.setSelection(source.getCoordinatesAtByteOffset(retypedOffset),
                      source.getCoordinatesAtByteOffset(retypedOffset + 1u));
  source.resetTextChanged();
  source.insertText("<");
  ASSERT_TRUE(source.isTextChanged());
  window.beginFrame();
  ImGuiIO& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f, /*paneHeight=*/180.0f,
                                          /*paneWidth=*/260.0f, io.Fonts->Fonts[0]);
  window.endFrame();
  SettleShellFrames(window, shell);

  EditorApp& app = EditorShellTestAccess::App(shell);
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#filler-3");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  SettleShellFrames(window, shell);
  DriveGlobalShortcut(shell, {ImGuiKey_RightBracket}, /*ctrl=*/true, /*shift=*/true);
  SettleShellFrames(window, shell);

  ExpectFocusShowsSelectedElement(shell, "id=\"filler-3\"", "/>");
  EXPECT_THAT(source.getSelectedText(),
              testing::AllOf(testing::StartsWith("<rect id=\"filler-3\""), testing::EndsWith("/>")))
      << "the source selection highlight should follow the moved element";
}

namespace {

/// Synthesizes a persisted ImGui .ini dock layout saved before the animation mode header window
/// existed.
std::string BuildLegacyPreAnimationDockIni() {
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGuiContext* tempContext = ImGui::CreateContext();
  ImGui::SetCurrentContext(tempContext);
  ImGuiIO& io = ImGui::GetIO();
  io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
  io.DisplaySize = ImVec2(1400.0f, 900.0f);
  io.DeltaTime = 1.0f / 60.0f;
  io.IniFilename = nullptr;
  io.Fonts->Build();

  const ImGuiID dockspaceId = EditorDockSpaceId();
  for (int frame = 0; frame < 2; ++frame) {
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##dock_host", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
                     ImGuiWindowFlags_NoDocking);
    if (frame == 0) {
      EditorDockLayoutParams params;
      params.size = io.DisplaySize;
      params.includeCompositorDebug = false;
      BuildDefaultDockLayout(dockspaceId, params);
    }
    ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), EditorDockSpaceFlags(/*locked=*/true));
    ImGui::End();
    ImGui::Begin(kRenderPaneWindowName);
    ImGui::End();
    ImGui::Begin(kLayersWindowName);
    ImGui::End();
    ImGui::Begin(kInspectorWindowName);
    ImGui::End();
    ImGui::Render();
  }

  std::size_t iniSize = 0;
  const char* savedIni = ImGui::SaveIniSettingsToMemory(&iniSize);
  const std::string iniText = savedIni != nullptr ? std::string(savedIni, iniSize) : std::string();
  ImGui::DestroyContext(tempContext);
  ImGui::SetCurrentContext(previous);
  return iniText;
}

/// Synthesizes a persisted .ini layout where the docked animation mode header is narrower than its
/// horizontal window padding (11.2px < 16px) so GetContentRegionAvail().x is non-positive.
std::string BuildZeroContentWidthAnimationModeIni() {
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGuiContext* tempContext = ImGui::CreateContext();
  ImGui::SetCurrentContext(tempContext);
  ImGuiIO& io = ImGui::GetIO();
  io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
  io.DisplaySize = ImVec2(1400.0f, 900.0f);
  io.DeltaTime = 1.0f / 60.0f;
  io.IniFilename = nullptr;
  io.Fonts->Build();

  const ImGuiID dockspaceId = EditorDockSpaceId();
  for (int frame = 0; frame < 3; ++frame) {
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##dock_host", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
                     ImGuiWindowFlags_NoDocking);
    if (frame == 0) {
      EditorDockLayoutParams params;
      params.size = io.DisplaySize;
      params.rightColumnRatio = 0.008f;
      params.includeCompositorDebug = false;
      BuildDefaultDockLayout(dockspaceId, params);
    }
    EnsureAnimationModeDock(dockspaceId, 40.0f);
    ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), EditorDockSpaceFlags(/*locked=*/true));
    ImGui::End();
    ImGui::Begin(kRenderPaneWindowName);
    ImGui::End();
    ImGui::Begin(kAnimationModeWindowName);
    ImGui::End();
    ImGui::Begin(kLayersWindowName);
    ImGui::End();
    ImGui::Begin(kInspectorWindowName);
    ImGui::End();
    ImGui::Render();
  }

  std::size_t iniSize = 0;
  const char* savedIni = ImGui::SaveIniSettingsToMemory(&iniSize);
  const std::string iniText = savedIni != nullptr ? std::string(savedIni, iniSize) : std::string();
  ImGui::DestroyContext(tempContext);
  ImGui::SetCurrentContext(previous);
  return iniText;
}

}  // namespace

TEST(EditorShellTest, PersistedPreAnimationDockIniDoesNotCrashOnFirstFrame) {
  const std::filesystem::path iniPath = TempPathForTest("legacy_dock.ini");
  WriteTextFile(iniPath, BuildLegacyPreAnimationDockIni());

  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell legacy ini test",
      .initialWidth = 1400,
      .initialHeight = 900,
      .imguiIniPath = iniPath.string(),
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
    EXPECT_TRUE(shell.valid());
    EXPECT_GT(EditorShellTestAccess::AnimationControlRect(shell).width(), 0.0);
  }
}

TEST(EditorShellTest, ZeroContentWidthAnimationModePanelSkipsSegmentsWithoutCrashing) {
  const std::filesystem::path iniPath = TempPathForTest("narrow_mode_panel.ini");
  WriteTextFile(iniPath, BuildZeroContentWidthAnimationModeIni());

  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell narrow mode panel test",
      .initialWidth = 1400,
      .initialHeight = 900,
      .imguiIniPath = iniPath.string(),
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RunShellFrame(window, shell);
  EXPECT_TRUE(shell.valid());
  EXPECT_DOUBLE_EQ(EditorShellTestAccess::AnimationControlRect(shell).width(), 0.0);
}

TEST(EditorShellTest, InteractionIdleStatsStayBusyWhileWorkerHasUnpolledResult) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell unpolled worker idle stats test",
      .initialWidth = 1280,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  for (int frame = 0; frame < 4; ++frame) {
    RunShellFrame(window, shell);
  }
  auto& coordinator = EditorShellTestAccess::Coordinator(shell);
  ASSERT_THAT(tests::WaitForNoRenderInFlight(coordinator.renderWorker()), testing::IsTrue());
  (void)coordinator.renderWorker().pollResult();
  ASSERT_THAT(EditorShellTestAccess::InteractionWorkerBusyForStats(shell), testing::IsFalse());

  auto& app = EditorShellTestAccess::App(shell);
  RenderRequest request(coordinator.renderer(), app.document().document());
  request.version = app.document().currentFrameVersion();
  request.documentGeneration = app.document().documentGeneration();
  request.rasterViewport.outputSizePx = Vector2i(128, 128);
  coordinator.renderWorker().requestRender(request);
  ASSERT_THAT(tests::WaitForNoRenderInFlight(coordinator.renderWorker()), testing::IsTrue());

  ASSERT_THAT(coordinator.renderWorker().hasUnpolledResult(), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::InteractionWorkerBusyForStats(shell), testing::IsTrue());

  ASSERT_THAT(coordinator.renderWorker().pollResult(), testing::Optional(testing::_));
  EXPECT_THAT(EditorShellTestAccess::InteractionWorkerBusyForStats(shell), testing::IsFalse());
}

TEST(EditorShellTest, InteractionIdleStatsReportPendingWorkForMutationsAndSettle) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell pending render idle stats test",
      .initialWidth = 1280,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  ASSERT_THAT(OpenAndLatchInitialView(window, shell), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 2);
  auto& coordinator = EditorShellTestAccess::Coordinator(shell);
  auto& app = EditorShellTestAccess::App(shell);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  RunShellFrame(window, shell);
  ASSERT_THAT(EditorShellTestAccess::ViewportInitialized(shell), testing::IsTrue());
  ASSERT_THAT(app.document().hasPendingMutations(), testing::IsFalse());
  ASSERT_THAT(coordinator.presentationRefreshPending(), testing::IsFalse());
  ASSERT_THAT(coordinator.compositedPresentation().isWaitingForFullRender(), testing::IsFalse());
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsFalse());

  auto rect = app.document().document().querySelector("#target");
  ASSERT_THAT(rect, testing::Optional(testing::_));
  app.applyMutation(EditorCommand::SetTransformCommand(*rect, Transform2d::Translate(10.0, 5.0)));
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsTrue());
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::Eq(0.0f)));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());

  SelectTool::ActiveDragPreview settlePreview;
  settlePreview.entity = rect->entity();
  settlePreview.translation = Vector2d(10.0, 5.0);
  settlePreview.documentFromCachedDocument = Transform2d::Translate(10.0, 5.0);
  settlePreview.dragGeneration = 1;
  coordinator.compositedPresentation().beginSettling(settlePreview,
                                                     app.document().currentFrameVersion() + 1);
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsTrue());

  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsFalse());

  coordinator.compositedPresentation().beginSettling(std::nullopt, 0);
  RunShellFrame(window, shell);
  coordinator.requestPresentationRefresh();
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsTrue());

  RunIdleFramesToQuiescence(window, shell, 2);
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsFalse());
}

TEST(EditorShellTest, NextKeyRepeatWakeSecondsTracksHeldKeysAndIgnoresLoneModifiers) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell key repeat wake test",
      .initialWidth = 800,
      .initialHeight = 600,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RunShellFrame(window, shell);

  ImGuiIO& io = ImGui::GetIO();
  io.KeyRepeatDelay = 0.275f;
  io.KeyRepeatRate = 0.05f;
  io.AddFocusEvent(true);
  EXPECT_THAT(shell.nextKeyRepeatWakeSeconds(), testing::Eq(std::nullopt));

  io.AddKeyEvent(ImGuiKey_LeftCtrl, true);
  RunShellFrame(window, shell);
  EXPECT_THAT(shell.nextKeyRepeatWakeSeconds(), testing::Eq(std::nullopt));

  io.AddKeyEvent(ImGuiKey_V, true);
  RunShellFrame(window, shell);
  const std::optional<float> initialWake = shell.nextKeyRepeatWakeSeconds();
  EXPECT_THAT(initialWake, testing::Optional(testing::FloatNear(0.276f, 0.01f)));
  ASSERT_TRUE(initialWake.has_value());
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::Le(*initialWake + 1e-4f)));

  io.KeysData[ImGuiKey_V - ImGuiKey_KeysData_OFFSET].DownDuration = 0.29f;
  EXPECT_THAT(shell.nextKeyRepeatWakeSeconds(),
              testing::Optional(testing::FloatNear(0.036f, 0.005f)));

  io.AddKeyEvent(ImGuiKey_V, false);
  io.AddKeyEvent(ImGuiKey_LeftCtrl, false);
  RunShellFrame(window, shell);
  EXPECT_THAT(shell.nextKeyRepeatWakeSeconds(), testing::Eq(std::nullopt));
}

namespace {

void WriteMotionScreenshotIfRequested(const svg::RendererBitmap& bitmap,
                                      std::string_view filename) {
  if (bitmap.empty()) {
    return;
  }
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto path = std::filesystem::path(dir) / filename;
    (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(path.string().c_str(), bitmap.pixels,
                                                         bitmap.dimensions.x, bitmap.dimensions.y,
                                                         bitmap.rowBytes / 4u);
  }
}

void ClickScreenPoint(gui::EditorWindow& window, EditorShell& shell, ImVec2 point) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(point.x, point.y);
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
  RunIdleFramesToQuiescence(window, shell, 4);
}

void DragStageDocumentPoints(gui::EditorWindow& window, EditorShell& shell, Vector2d startDoc,
                             Vector2d endDoc) {
  const auto& viewport = shell.viewportForReadback();
  const Vector2d startScreen = viewport.documentToScreen(startDoc);
  const Vector2d endScreen = viewport.documentToScreen(endDoc);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(static_cast<float>(startScreen.x), static_cast<float>(startScreen.y));
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
  RunShellFrame(window, shell);
  for (int step = 1; step <= 4; ++step) {
    const double t = static_cast<double>(step) / 4.0;
    const Vector2d pos = startScreen + (endScreen - startScreen) * t;
    io.AddMousePosEvent(static_cast<float>(pos.x), static_cast<float>(pos.y));
    RunShellFrame(window, shell);
  }
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
  RunIdleFramesToQuiescence(window, shell, 6);
}

constexpr std::string_view kTwoKeyArtworkSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="240" height="140" viewBox="0 0 240 140"><rect width="240" height="140" fill="#ffffff"/><g id="badge" transform="translate(24 32)"><rect width="40" height="40" fill="#1d6fd8"/></g></svg>)svg";

}  // namespace

TEST(EditorShellTest, WindowMenuTogglesTimelineAndPreservesNormalSelection) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell timeline toggle test",
      .initialWidth = 1280,
      .initialHeight = 800,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kTwoKeyArtworkSvg, "timeline-toggle.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 4);

  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsFalse());
  EditorShellTestAccess::ToggleMotionTimeline(shell);
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsFalse());

  auto badge = EditorShellTestAccess::App(shell).document().document().querySelector("#badge");
  ASSERT_THAT(badge, testing::Ne(std::nullopt));
  EditorShellTestAccess::App(shell).setSelection(*badge);
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::App(shell).selectedElement(), testing::Optional(*badge));

  const Box2d actionRect = EditorShellTestAccess::MotionActionRect(shell);
  ASSERT_THAT(actionRect.width(), testing::Gt(0.0));
  ClickScreenPoint(
      window, shell,
      ImVec2(static_cast<float>((actionRect.topLeft.x + actionRect.bottomRight.x) * 0.5),
             static_cast<float>((actionRect.topLeft.y + actionRect.bottomRight.y) * 0.5)));
  EXPECT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());

  EditorShellTestAccess::ToggleMotionTimeline(shell);
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsFalse());
  EXPECT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsFalse());
}

TEST(EditorShellTest, TwoKeyPositionWorkflowScrubsPlaysUndoesSavesAndReopens) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell two-key position workflow",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  std::string savedSvg;
  {
    auto options = OptionsWithSource(kTwoKeyArtworkSvg, "two-key-badge.svg");
    options.showTimeline = true;
    EditorShell shell(window, std::move(options));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, shell, 6);

    auto badge = EditorShellTestAccess::App(shell).document().document().querySelector("#badge");
    ASSERT_THAT(badge, testing::Ne(std::nullopt));
    EditorShellTestAccess::App(shell).setSelection(*badge);
    RunIdleFramesToQuiescence(window, shell, 4);

    const Box2d actionRect = EditorShellTestAccess::MotionActionRect(shell);
    ASSERT_THAT(actionRect.width(), testing::Gt(0.0));
    ClickScreenPoint(
        window, shell,
        ImVec2(static_cast<float>((actionRect.topLeft.x + actionRect.bottomRight.x) * 0.5),
               static_cast<float>((actionRect.topLeft.y + actionRect.bottomRight.y) * 0.5)));
    ASSERT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());

    EditorShellTestAccess::SeekMotionFrame(shell, 48);
    RunIdleFramesToQuiescence(window, shell, 4);
    EditorShellTestAccess::SetMotionRecording(shell, true);

    const auto& handlesAtEnd = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(handlesAtEnd, testing::SizeIs(1u));
    ASSERT_THAT(handlesAtEnd.front().bounds, testing::Ne(std::nullopt));
    const Vector2d startCenter =
        (handlesAtEnd.front().bounds->topLeft + handlesAtEnd.front().bounds->bottomRight) * 0.5;
    DragStageDocumentPoints(window, shell, startCenter, startCenter + Vector2d(80.0, 20.0));
    WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell),
                                     "timeline-two-key-authoring.png");

    const auto track = badge->querySelector("animateTransform");
    ASSERT_THAT(track, testing::Ne(std::nullopt));
    EXPECT_THAT(track->getAttribute("data-donner-motion"),
                testing::Optional(testing::Eq(RcString("position"))));
    EXPECT_THAT(track->getAttribute("fill"), testing::Optional(testing::Eq(RcString("freeze"))));
    EXPECT_THAT(track->getAttribute("additive"), testing::Optional(testing::Eq(RcString("sum"))));
    EXPECT_THAT(track->getAttribute("keyTimes"), testing::Optional(testing::Eq(RcString("0;1"))));

    // INVARIANT: The midpoint applies half the recorded offset to the authored translation,
    // so the expected position is the base (24, 32) plus (40, 10).
    EditorShellTestAccess::SeekMotionFrame(shell, 24);
    RunIdleFramesToQuiescence(window, shell, 6);
    WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell),
                                     "timeline-scrub-inbetween.png");
    const auto& midHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(midHandles, testing::SizeIs(1u));
    EXPECT_THAT(midHandles.front().capturedDocumentFromElement.translation().x,
                testing::DoubleNear(64.0, 2.0));
    EXPECT_THAT(midHandles.front().capturedDocumentFromElement.translation().y,
                testing::DoubleNear(42.0, 2.0));

    EditorShellTestAccess::SeekMotionFrame(shell, 0);
    RunIdleFramesToQuiescence(window, shell, 4);
    EditorShellTestAccess::ToggleMotionPlayback(shell);
    RunIdleFramesToQuiescence(window, shell, 4);
    EditorShellTestAccess::ToggleMotionPlayback(shell);
    RunIdleFramesToQuiescence(window, shell, 4);

    EditorShellTestAccess::SeekMotionFrame(shell, 48);
    RunIdleFramesToQuiescence(window, shell, 6);
    const auto& endHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(endHandles, testing::SizeIs(1u));
    ASSERT_THAT(endHandles.front().bounds, testing::Ne(std::nullopt));
    const Vector2d endCenter =
        (endHandles.front().bounds->topLeft + endHandles.front().bounds->bottomRight) * 0.5;
    DragStageDocumentPoints(window, shell, endCenter, endCenter + Vector2d(0.0, 20.0));
    const auto& modifiedHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(modifiedHandles, testing::SizeIs(1u));
    EXPECT_THAT(modifiedHandles.front().capturedDocumentFromElement.translation().y,
                testing::DoubleNear(72.0, 2.0));

    EditorShellTestAccess::RequestUndo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EditorShellTestAccess::SeekMotionFrame(shell, 48);
    RunIdleFramesToQuiescence(window, shell, 6);
    ASSERT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());
    const auto& undoneHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(undoneHandles, testing::SizeIs(1u));
    EXPECT_THAT(undoneHandles.front().capturedDocumentFromElement.translation().y,
                testing::DoubleNear(52.0, 2.0));

    EditorShellTestAccess::RequestRedo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EditorShellTestAccess::SeekMotionFrame(shell, 48);
    RunIdleFramesToQuiescence(window, shell, 6);
    ASSERT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());
    const auto& redoneHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(redoneHandles, testing::SizeIs(1u));
    EXPECT_THAT(redoneHandles.front().capturedDocumentFromElement.translation().y,
                testing::DoubleNear(72.0, 2.0));

    savedSvg = std::string(EditorShellTestAccess::App(shell).document().document().source());
    EXPECT_THAT(savedSvg, testing::HasSubstr("transform=\"translate(24 32)\""));
    EXPECT_THAT(savedSvg, testing::HasSubstr("<animateTransform"));
    EXPECT_THAT(savedSvg, testing::HasSubstr("data-donner-motion=\"position\""));
  }

  auto reopenOptions = OptionsWithSource(savedSvg, "two-key-badge-reopened.svg");
  reopenOptions.showTimeline = true;
  EditorShell reopened(window, std::move(reopenOptions));
  ASSERT_THAT(reopened.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, reopened, 6);

  auto reopenedBadge =
      EditorShellTestAccess::App(reopened).document().document().querySelector("#badge");
  ASSERT_THAT(reopenedBadge, testing::Ne(std::nullopt));
  EditorShellTestAccess::App(reopened).setSelection(*reopenedBadge);
  RunIdleFramesToQuiescence(window, reopened, 4);
  const Box2d reopenedAction = EditorShellTestAccess::MotionActionRect(reopened);
  ASSERT_THAT(reopenedAction.width(), testing::Gt(0.0));
  ClickScreenPoint(
      window, reopened,
      ImVec2(static_cast<float>((reopenedAction.topLeft.x + reopenedAction.bottomRight.x) * 0.5),
             static_cast<float>((reopenedAction.topLeft.y + reopenedAction.bottomRight.y) * 0.5)));

  EditorShellTestAccess::SeekMotionFrame(reopened, 24);
  RunIdleFramesToQuiescence(window, reopened, 6);
  WriteMotionScreenshotIfRequested(CaptureShellFrame(window, reopened), "timeline-reopened.png");
  const auto& reopenedMidHandles = EditorShellTestAccess::StageHandles(reopened);
  ASSERT_THAT(reopenedMidHandles, testing::SizeIs(1u));
  EXPECT_THAT(reopenedMidHandles.front().capturedDocumentFromElement.translation().x,
              testing::DoubleNear(64.0, 2.0));
  EXPECT_THAT(reopenedMidHandles.front().capturedDocumentFromElement.translation().y,
              testing::DoubleNear(52.0, 2.0));

  EditorShellTestAccess::SetAnimationPreview(reopened, true);
  RunIdleFramesToQuiescence(window, reopened, 4);
  EditorShellTestAccess::SetAnimationPreview(reopened, false);
  RunIdleFramesToQuiescence(window, reopened, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(reopened), testing::IsTrue());
}

TEST(EditorShellTest, SkeletalIkChainDragsWristCommitsKeysUndoesSavesAndReopens) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell skeletal IK workflow",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kTwoBoneRigSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="180" viewBox="0 0 240 180">
  <rect width="240" height="180" fill="#eef3f7"/>
  <rect x="60" y="60" width="36" height="72" rx="8" fill="#22a559"/>
  <g transform="translate(96 80)">
    <g id="Shoulder" data-donner-bone-end="44 8">
      <animateTransform data-donner-motion="rotation" attributeName="transform" type="rotate"
                        additive="sum" dur="2s" calcMode="spline" fill="freeze"
                        values="0;0" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
      <g transform="translate(-96 -80)">
        <rect x="92" y="74" width="52" height="16" rx="6" fill="#f0c8a0"/>
        <g transform="translate(140 88)">
          <g id="Elbow" data-donner-bone-end="36 -16" data-donner-ik-bend="positive">
            <animateTransform data-donner-motion="rotation" attributeName="transform" type="rotate"
                              additive="sum" dur="2s" calcMode="spline" fill="freeze"
                              values="0;0" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
            <g transform="translate(-140 -88)">
              <rect x="136" y="72" width="44" height="14" rx="6" fill="#e2b488"/>
              <circle cx="176" cy="72" r="9" fill="#3b82f6"/>
            </g>
          </g>
        </g>
      </g>
    </g>
  </g>
</svg>)svg";

  std::string savedSvg;
  {
    auto options = OptionsWithSource(kTwoBoneRigSvg, "two-bone-ik.svg");
    options.showTimeline = true;
    EditorShell shell(window, std::move(options));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, shell, 6);

    auto elbow = EditorShellTestAccess::App(shell).document().document().querySelector("#Elbow");
    ASSERT_THAT(elbow, testing::Ne(std::nullopt));
    EditorShellTestAccess::App(shell).setSelection(*elbow);
    RunIdleFramesToQuiescence(window, shell, 4);

    const Box2d actionRect = EditorShellTestAccess::MotionActionRect(shell);
    ASSERT_THAT(actionRect.width(), testing::Gt(0.0));
    ClickScreenPoint(
        window, shell,
        ImVec2(static_cast<float>((actionRect.topLeft.x + actionRect.bottomRight.x) * 0.5),
               static_cast<float>((actionRect.topLeft.y + actionRect.bottomRight.y) * 0.5)));
    ASSERT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());
    EditorShellTestAccess::SetMotionRecording(shell, true);

    EditorShellTestAccess::SeekMotionFrame(shell, 24);
    RunIdleFramesToQuiescence(window, shell, 6);

    const auto& handles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(handles, testing::SizeIs(2u));
    const auto elbowHandle = std::find_if(handles.begin(), handles.end(),
                                          [&](const auto& h) { return h.target.id() == "Elbow"; });
    ASSERT_THAT(elbowHandle, testing::Ne(handles.end()));

    const Vector2d startTip = elbowHandle->tip;
    const Vector2d targetGoal(154.0, 44.0);
    DragStageDocumentPoints(window, shell, startTip, targetGoal);
    RunIdleFramesToQuiescence(window, shell, 6);
    WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell), "skeleton-ik-posed.png");

    const auto& posedHandles = EditorShellTestAccess::StageHandles(shell);
    const auto posedElbow = std::find_if(posedHandles.begin(), posedHandles.end(),
                                         [&](const auto& h) { return h.target.id() == "Elbow"; });
    ASSERT_THAT(posedElbow, testing::Ne(posedHandles.end()));
    EXPECT_THAT(posedElbow->tip.x, testing::DoubleNear(targetGoal.x, 3.0));
    EXPECT_THAT(posedElbow->tip.y, testing::DoubleNear(targetGoal.y, 3.0));

    auto shoulderTrack = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Shoulder > animateTransform");
    auto elbowTrack = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Elbow > animateTransform");
    ASSERT_THAT(shoulderTrack, testing::Ne(std::nullopt));
    ASSERT_THAT(elbowTrack, testing::Ne(std::nullopt));
    EXPECT_THAT(shoulderTrack->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;0.5;1"))));
    EXPECT_THAT(elbowTrack->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;0.5;1"))));

    EditorShellTestAccess::RequestUndo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    auto undoneElbowTrack = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Elbow > animateTransform");
    ASSERT_THAT(undoneElbowTrack, testing::Ne(std::nullopt));
    EXPECT_THAT(undoneElbowTrack->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;1"))));

    EditorShellTestAccess::RequestRedo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    savedSvg = std::string(EditorShellTestAccess::App(shell).document().document().source());
  }

  auto reopenOptions = OptionsWithSource(savedSvg, "two-bone-ik-reopened.svg");
  reopenOptions.showTimeline = true;
  EditorShell reopened(window, std::move(reopenOptions));
  ASSERT_THAT(reopened.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, reopened, 6);
  auto reopenedElbow =
      EditorShellTestAccess::App(reopened).document().document().querySelector("#Elbow");
  ASSERT_THAT(reopenedElbow, testing::Ne(std::nullopt));
  EditorShellTestAccess::App(reopened).setSelection(*reopenedElbow);
  RunIdleFramesToQuiescence(window, reopened, 4);
  const Box2d reopenedAction = EditorShellTestAccess::MotionActionRect(reopened);
  ASSERT_THAT(reopenedAction.width(), testing::Gt(0.0));
  ClickScreenPoint(
      window, reopened,
      ImVec2(static_cast<float>((reopenedAction.topLeft.x + reopenedAction.bottomRight.x) * 0.5),
             static_cast<float>((reopenedAction.topLeft.y + reopenedAction.bottomRight.y) * 0.5)));
  EditorShellTestAccess::SeekMotionFrame(reopened, 24);
  RunIdleFramesToQuiescence(window, reopened, 6);
  const auto& reopenedHandles = EditorShellTestAccess::StageHandles(reopened);
  const auto reopenedElbowHandle =
      std::find_if(reopenedHandles.begin(), reopenedHandles.end(),
                   [&](const auto& h) { return h.target.id() == "Elbow"; });
  ASSERT_THAT(reopenedElbowHandle, testing::Ne(reopenedHandles.end()));
  EXPECT_THAT(reopenedElbowHandle->tip.x, testing::DoubleNear(154.0, 3.0));
  EXPECT_THAT(reopenedElbowHandle->tip.y, testing::DoubleNear(44.0, 3.0));
}

/// A reference to a drawing in \ref DrawingCelListTest. The URL refers to a string literal.
struct DrawingCelListCase {
  std::string_view name;
  std::string_view url;
  std::vector<int> rowsFromEnd;  //!< Rows drawn as selected, counted from the last one.

  friend std::ostream& operator<<(std::ostream& os, const DrawingCelListCase& test) {
    return os << test.name;
  }
};

class DrawingCelListTest : public testing::TestWithParam<DrawingCelListCase> {};

TEST_P(DrawingCelListTest, SelectsTheReferencedDrawing) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow({
      .width = 1280,
      .height = 800,
      .contentScale = kTestContentScale,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // The first drawing's id is too long to be referenced.
  const std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="120">
    <defs><g id=")svg" + std::string(svg::Reference::kMaximumHrefBytes, 'x') +
                             R"svg("/><g id="cel"/><g id="a b"/><g id="A"/><g id="%41"/></defs>
    <use id="target" href="#cel"><animate data-donner-motion="drawing" attributeName="href"
      calcMode="discrete" dur="2s" fill="freeze" keyTimes="0;0.5" values=")svg" +
                             std::string(GetParam().url) + ";#cel\"/></use></svg>";
  auto options = OptionsWithSource(source, "cel-list.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  // Opening the timeline in the first frame resets its target.
  RunIdleFramesToQuiescence(window, shell, 4);
  const auto use = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_THAT(use, testing::Ne(std::nullopt));
  EditorShellTestAccess::SelectMotionTarget(shell, *use);
  RunIdleFramesToQuiescence(window, shell, 2);

  ImGuiWindow* timeline = ImGui::FindWindowByName("Motion timeline");
  ASSERT_THAT(timeline, testing::NotNull());
  ImGui::ActivateItemByID(timeline->GetID("##drawing_cel"));
  RunIdleFramesToQuiescence(window, shell, 3);
  EXPECT_THAT(tests::SelectedPopupRowsFromEnd(), testing::ElementsAreArray(GetParam().rowsFromEnd));
}

INSTANTIATE_TEST_SUITE_P(References, DrawingCelListTest,
                         testing::Values(DrawingCelListCase{"Plain", "#cel", {3}},
                                         DrawingCelListCase{"Encoded", "#%63el", {3}},
                                         DrawingCelListCase{"PlainSpace", "#a b", {2}},
                                         DrawingCelListCase{"EncodedSpace", "#a%20b", {2}},
                                         DrawingCelListCase{"DecodesToAnotherId", "#%41", {1}},
                                         DrawingCelListCase{"IdWithAnEscape", "#%2541", {0}},
                                         DrawingCelListCase{"NamesNoId", "#%00", {}}),
                         [](const testing::TestParamInfo<DrawingCelListCase>& testInfo) {
                           return std::string(testInfo.param.name);
                         });

TEST(EditorShellTest, DrawingCelTrackSnapshotsAndSamplesDiscreteUseHref) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell drawing cel track",
      .initialWidth = 1280,
      .initialHeight = 800,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kCelSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="160" height="120" viewBox="0 0 160 120">
  <defs>
    <g id="cel-idle"><circle cx="80" cy="60" r="24" fill="#facc15"/></g>
    <g id="cel-attack"><rect x="52" y="36" width="56" height="48" rx="8" fill="#ef4444"/></g>
  </defs>
  <use id="character" href="#cel-idle">
    <animate data-donner-motion="drawing" attributeName="href" calcMode="discrete"
             dur="2s" fill="freeze" values="#cel-idle;#cel-attack;#cel-idle" keyTimes="0;0.25;0.75"/>
  </use>
</svg>)svg";

  auto options = OptionsWithSource(kCelSvg, "cel-track.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 4);

  auto character =
      EditorShellTestAccess::App(shell).document().document().querySelector("#character");
  ASSERT_THAT(character, testing::Ne(std::nullopt));
  const MotionLayer layer = SnapshotMotionLayer(*character);
  EXPECT_THAT(layer.isDrawing(), testing::IsTrue());
  ASSERT_THAT(layer.keys, testing::Ne(std::nullopt));
  EXPECT_THAT(SampleMotionPose(*layer.keys, 0).ref, testing::StrEq("#cel-idle"));
  EXPECT_THAT(SampleMotionPose(*layer.keys, 12).ref, testing::StrEq("#cel-attack"));
  EXPECT_THAT(SampleMotionPose(*layer.keys, 36).ref, testing::StrEq("#cel-idle"));
}

TEST(EditorShellTest, BoneToolRigsUnriggedSvgPosesWithIkSavesAndReopens) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell bone tool rig new svg",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kUnriggedSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="200" viewBox="0 0 240 200">
  <rect id="bg" width="240" height="200" fill="#f1f5f9"/>
  <rect id="torso" x="56" y="76" width="38" height="72" rx="10" fill="#16a34a"/>
  <rect id="upper-arm" x="92" y="78" width="20" height="50" rx="10" fill="#f4b689"/>
  <rect id="forearm" x="93" y="132" width="18" height="48" rx="9" fill="#eab38f"/>
</svg>)svg";

  std::string savedSvg;
  {
    auto options = OptionsWithSource(kUnriggedSvg, "unrigged-character.svg");
    options.showTimeline = true;
    EditorShell shell(window, std::move(options));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, shell, 6);

    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_B, true);
    RunShellFrame(window, shell);
    io.AddKeyEvent(ImGuiKey_B, false);
    RunIdleFramesToQuiescence(window, shell, 4);
    EXPECT_THAT(EditorShellTestAccess::ActiveToolIsBone(shell), testing::IsTrue());
    EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsTrue());
    EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(0));

    DragStageDocumentPoints(window, shell, Vector2d(102.0, 86.0), Vector2d(102.0, 130.0));
    RunIdleFramesToQuiescence(window, shell, 6);
    ASSERT_THAT(EditorShellTestAccess::App(shell).document().document().querySelector("#Bone1"),
                testing::Ne(std::nullopt));

    DragStageDocumentPoints(window, shell, Vector2d(103.0, 131.0), Vector2d(102.0, 174.0));
    RunIdleFramesToQuiescence(window, shell, 6);
    ASSERT_THAT(
        EditorShellTestAccess::App(shell).document().document().querySelector("#Bone1 #Bone2"),
        testing::Ne(std::nullopt));
    ASSERT_THAT(
        EditorShellTestAccess::App(shell).document().document().querySelector("#Bone1 #upper-arm"),
        testing::Ne(std::nullopt));
    ASSERT_THAT(
        EditorShellTestAccess::App(shell).document().document().querySelector("#Bone2 #forearm"),
        testing::Ne(std::nullopt));
    ASSERT_THAT(EditorShellTestAccess::App(shell).document().document().querySelector("svg > #bg"),
                testing::Ne(std::nullopt));
    ASSERT_THAT(
        EditorShellTestAccess::App(shell).document().document().querySelector("svg > #torso"),
        testing::Ne(std::nullopt));

    io.AddKeyEvent(ImGuiKey_V, true);
    RunShellFrame(window, shell);
    io.AddKeyEvent(ImGuiKey_V, false);
    RunIdleFramesToQuiescence(window, shell, 4);
    EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::IsTrue());

    EditorShellTestAccess::SeekMotionFrame(shell, 24);
    EditorShellTestAccess::SetMotionRecording(shell, true);
    RunIdleFramesToQuiescence(window, shell, 6);

    const auto& initialHandles = EditorShellTestAccess::StageHandles(shell);
    const auto bone2Handle = std::find_if(initialHandles.begin(), initialHandles.end(),
                                          [&](const auto& h) { return h.target.id() == "Bone2"; });
    ASSERT_THAT(bone2Handle, testing::Ne(initialHandles.end()));
    const Vector2d wristStart = bone2Handle->tip;
    const Vector2d wristGoal(154.0, 126.0);
    DragStageDocumentPoints(window, shell, wristStart, wristGoal);
    RunIdleFramesToQuiescence(window, shell, 8);
    WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell),
                                     "bone-tool-rigged-new-svg.png");

    const auto& posedHandles = EditorShellTestAccess::StageHandles(shell);
    const auto posedBone2 = std::find_if(posedHandles.begin(), posedHandles.end(),
                                         [&](const auto& h) { return h.target.id() == "Bone2"; });
    ASSERT_THAT(posedBone2, testing::Ne(posedHandles.end()));
    EXPECT_THAT(posedBone2->tip.x, testing::DoubleNear(wristGoal.x, 3.0));
    EXPECT_THAT(posedBone2->tip.y, testing::DoubleNear(wristGoal.y, 3.0));

    auto bone1Track = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Bone1 > animateTransform");
    auto bone2Track = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Bone2 > animateTransform");
    ASSERT_THAT(bone1Track, testing::Ne(std::nullopt));
    ASSERT_THAT(bone2Track, testing::Ne(std::nullopt));
    EXPECT_THAT(bone1Track->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;0.5;1"))));
    EXPECT_THAT(bone2Track->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;0.5;1"))));

    EditorShellTestAccess::RequestUndo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EXPECT_THAT(EditorShellTestAccess::App(shell)
                    .document()
                    .document()
                    .querySelector("#Bone2 > animateTransform")
                    ->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;1"))));
    EditorShellTestAccess::RequestUndo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EXPECT_THAT(EditorShellTestAccess::App(shell).document().document().querySelector("#Bone2"),
                testing::Eq(std::nullopt));
    EditorShellTestAccess::RequestRedo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EditorShellTestAccess::RequestRedo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);

    savedSvg = std::string(EditorShellTestAccess::App(shell).document().document().source());
  }

  auto reopenOptions = OptionsWithSource(savedSvg, "rigged-character-reopened.svg");
  reopenOptions.showTimeline = true;
  EditorShell reopened(window, std::move(reopenOptions));
  ASSERT_THAT(reopened.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, reopened, 6);
  auto reopenedBone2 =
      EditorShellTestAccess::App(reopened).document().document().querySelector("#Bone2");
  ASSERT_THAT(reopenedBone2, testing::Ne(std::nullopt));
  EditorShellTestAccess::App(reopened).setSelection(*reopenedBone2);
  RunIdleFramesToQuiescence(window, reopened, 4);
  const Box2d reopenedAction = EditorShellTestAccess::MotionActionRect(reopened);
  ASSERT_THAT(reopenedAction.width(), testing::Gt(0.0));
  ClickScreenPoint(
      window, reopened,
      ImVec2(static_cast<float>((reopenedAction.topLeft.x + reopenedAction.bottomRight.x) * 0.5),
             static_cast<float>((reopenedAction.topLeft.y + reopenedAction.bottomRight.y) * 0.5)));
  EditorShellTestAccess::SeekMotionFrame(reopened, 24);
  RunIdleFramesToQuiescence(window, reopened, 6);
  const auto& reopenedHandles = EditorShellTestAccess::StageHandles(reopened);
  const auto reopenedBone2Handle =
      std::find_if(reopenedHandles.begin(), reopenedHandles.end(),
                   [&](const auto& h) { return h.target.id() == "Bone2"; });
  ASSERT_THAT(reopenedBone2Handle, testing::Ne(reopenedHandles.end()));
  EXPECT_THAT(reopenedBone2Handle->tip.x, testing::DoubleNear(154.0, 3.0));
  EXPECT_THAT(reopenedBone2Handle->tip.y, testing::DoubleNear(126.0, 3.0));
}

namespace {

void DragScreenPoints(gui::EditorWindow& window, EditorShell& shell, ImVec2 start, ImVec2 end) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(start.x, start.y);
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(0, true);
  RunShellFrame(window, shell);
  io.AddMousePosEvent((start.x + end.x) * 0.5f, (start.y + end.y) * 0.5f);
  RunShellFrame(window, shell);
  io.AddMousePosEvent(end.x, end.y);
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(0, false);
  RunIdleFramesToQuiescence(window, shell, 6);
}

ImVec2 MotionSheetPoint(float windowWidth, float dockTop, int rowIndex, int frame) {
  const float gutter = std::clamp(windowWidth * 0.20f, 108.0f, 220.0f);
  const float first = gutter + 12.0f;
  const float last = windowWidth - 16.0f;
  const float x = first + (last - first) * static_cast<float>(frame) / 48.0f;
  const float y = dockTop + 46.0f + 28.0f + static_cast<float>(rowIndex) * 32.0f + 15.0f;
  return ImVec2(x, y);
}

}  // namespace

TEST(EditorShellTest, CanvasTimelinePillShowsForAnimatedSvgReopensAfterCloseAndLoopsPlayback) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell timeline pill and loop playback",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  {
    EditorShell staticShell(window, OptionsWithSource(kTwoKeyArtworkSvg, "static-badge.svg"));
    ASSERT_THAT(staticShell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, staticShell, 4);
    EXPECT_THAT(EditorShellTestAccess::CanvasTimelineControlRect(staticShell),
                testing::Eq(std::nullopt));
  }

  constexpr std::string_view kAnimatedBadgeSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="160" viewBox="0 0 240 160">
  <rect width="240" height="160" fill="#f8fafc"/>
  <g id="badge" transform="translate(24 32)">
    <rect width="48" height="48" rx="10" fill="#2563eb"/>
    <animateTransform data-donner-motion="position" attributeName="transform" type="translate"
                      additive="sum" dur="2s" fill="freeze" calcMode="spline"
                      values="0 0;120 12" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
  </g>
</svg>)svg";

  EditorShell shell(window, OptionsWithSource(kAnimatedBadgeSvg, "animated-badge.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);

  const std::optional<Box2d> pillRect = EditorShellTestAccess::CanvasTimelineControlRect(shell);
  ASSERT_THAT(pillRect, testing::Ne(std::nullopt));
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsFalse());
  WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell), "ux-timeline-pill-closed.png");

  ClickScreenPoint(
      window, shell,
      ImVec2(static_cast<float>((pillRect->topLeft.x + pillRect->bottomRight.x) * 0.5),
             static_cast<float>((pillRect->topLeft.y + pillRect->bottomRight.y) * 0.5)));
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::CanvasTimelineControlRect(shell), testing::Eq(std::nullopt));

  EXPECT_THAT(EditorShellTestAccess::MotionLoop(shell), testing::IsTrue());
  EditorShellTestAccess::ToggleMotionPlayback(shell);
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::MotionPaused(shell), testing::IsFalse());
  EditorShellTestAccess::SetPreviewClockForTesting(shell, 0.0, 2.05);
  EditorShellTestAccess::TickMotionPreviewForTesting(shell, 2.05);
  EXPECT_THAT(EditorShellTestAccess::MotionPaused(shell), testing::IsFalse());
  EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(0));

  EditorShellTestAccess::SetMotionLoop(shell, false);
  EditorShellTestAccess::SetPreviewClockForTesting(shell, 0.0, 2.05);
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::MotionPaused(shell), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(48));
}

TEST(EditorShellTest, InBetweenTweenCurveEditAndUnclippedCurvePopup) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell in-between tween curve editor",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kAnimatedBadgeSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="160" viewBox="0 0 240 160">
  <rect width="240" height="160" fill="#f8fafc"/>
  <g id="badge" transform="translate(24 32)">
    <rect width="48" height="48" rx="10" fill="#2563eb"/>
    <animateTransform data-donner-motion="position" attributeName="transform" type="translate"
                      additive="sum" dur="2s" fill="freeze" calcMode="spline"
                      values="0 0;120 12" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
  </g>
</svg>)svg";

  auto options = OptionsWithSource(kAnimatedBadgeSvg, "tween-edit.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);

  auto badge = EditorShellTestAccess::App(shell).document().document().querySelector("#badge");
  ASSERT_THAT(badge, testing::Ne(std::nullopt));
  EditorShellTestAccess::SelectMotionTarget(shell, *badge);
  EditorShellTestAccess::SeekMotionFrame(shell, 24);
  RunIdleFramesToQuiescence(window, shell, 6);

  // INVARIANT: The coordinate probe targets the Tween control in the motion inspector bar.
  const float easeButtonX = 1280.0f - 151.0f + 60.0f;
  const float inspectorY = 800.0f - 49.0f + 24.0f;
  ClickScreenPoint(window, shell, ImVec2(easeButtonX, inspectorY));
  RunIdleFramesToQuiescence(window, shell, 4);
  WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell), "ux-curve-popup.png");

  // INVARIANT: These coordinates target the fourth preset, Ease out, and the popup's Apply action.
  const float popupLeft = std::clamp(1280.0f - 151.0f, 4.0f, 1280.0f - 284.0f);
  const float popupTop = (800.0f - 49.0f + 10.0f - 8.0f) - 234.0f;
  const float presetY = popupTop + 162.0f;
  ClickScreenPoint(window, shell, ImVec2(popupLeft + 16.0f + 150.0f + 20.0f, presetY));
  RunShellFrame(window, shell);
  ClickScreenPoint(window, shell, ImVec2(popupLeft + 16.0f + 244.0f - 20.0f, presetY + 44.0f));
  RunIdleFramesToQuiescence(window, shell, 6);

  EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(24));
  const auto track = badge->querySelector("animateTransform");
  ASSERT_THAT(track, testing::Ne(std::nullopt));
  EXPECT_THAT(track->getAttribute("keySplines"),
              testing::Optional(testing::Eq(RcString("0 0 0.58 1"))));
}

TEST(EditorShellTest, MotionStageHitsThinLinesWithPointerTolerance) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell motion stage tolerance",
      .initialWidth = 1280,
      .initialHeight = 800,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  auto options = OptionsWithSource(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="160" viewBox="0 0 240 160">
  <g id="rule">
    <line x1="10" y1="80" x2="230" y2="80" stroke="black" stroke-width="1"/>
    <animateTransform data-donner-motion="position" attributeName="transform" type="translate"
                      additive="sum" dur="2s" fill="freeze" calcMode="spline"
                      values="0 0;0 12" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
  </g>
</svg>)svg",
                                   "rule.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);
  const auto rule = EditorShellTestAccess::App(shell).document().document().querySelector("#rule");
  ASSERT_THAT(rule, testing::Ne(std::nullopt));
  EditorShellTestAccess::SelectMotionTarget(shell, *rule);
  EditorShellTestAccess::SeekMotionFrame(shell, 0);
  RunIdleFramesToQuiescence(window, shell, 6);

  // Far enough from the line's center and the origin that no stage control is under the pointer.
  const double pixel = 1.0 / shell.viewportForReadback().pixelsPerDocUnit();
  const double paintedEdge = 80.5;
  EXPECT_THAT(EditorShellTestAccess::HitsActiveMotionTarget(
                  shell, Vector2d(200, paintedEdge + 1.8 * pixel)),
              testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::HitsActiveMotionTarget(
                  shell, Vector2d(200, paintedEdge + 2.2 * pixel)),
              testing::IsFalse());
}

TEST(EditorShellTest, KeyframeClickSnapDragRetimeDeleteAndUndo) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell keyframe retime delete and undo",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kThreeKeySvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="160" viewBox="0 0 240 160">
  <rect width="240" height="160" fill="#f8fafc"/>
  <g id="badge" transform="translate(24 32)">
    <rect width="48" height="48" rx="10" fill="#2563eb"/>
    <animateTransform data-donner-motion="position" attributeName="transform" type="translate"
                      additive="sum" dur="2s" fill="freeze" calcMode="spline"
                      values="0 0;60 20;120 0" keyTimes="0;0.25;1"
                      keySplines="0.333333 0 0.666667 1;0.333333 0 0.666667 1"/>
  </g>
</svg>)svg";

  auto options = OptionsWithSource(kThreeKeySvg, "retime-delete.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);

  const float dockTop = EditorShellTestAccess::MotionDockTop(shell);
  ASSERT_THAT(dockTop, testing::Gt(0.0f));

  const ImVec2 key12 = MotionSheetPoint(1280.0f, dockTop, 0, 12);
  const ImVec2 key24 = MotionSheetPoint(1280.0f, dockTop, 0, 24);
  DragScreenPoints(window, shell, key12, key24);
  EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(24));

  auto track = EditorShellTestAccess::App(shell).document().document().querySelector(
      "#badge > animateTransform");
  ASSERT_THAT(track, testing::Ne(std::nullopt));
  EXPECT_THAT(track->getAttribute("keyTimes"), testing::Optional(testing::Eq(RcString("0;0.5;1"))));

  ImGuiIO& io = ImGui::GetIO();
  io.AddKeyEvent(ImGuiKey_Delete, true);
  RunShellFrame(window, shell);
  io.AddKeyEvent(ImGuiKey_Delete, false);
  RunIdleFramesToQuiescence(window, shell, 6);

  track = EditorShellTestAccess::App(shell).document().document().querySelector(
      "#badge > animateTransform");
  ASSERT_THAT(track, testing::Ne(std::nullopt));
  EXPECT_THAT(track->getAttribute("keyTimes"), testing::Optional(testing::Eq(RcString("0;1"))));

  EditorShellTestAccess::RequestUndo(shell);
  RunIdleFramesToQuiescence(window, shell, 6);
  track = EditorShellTestAccess::App(shell).document().document().querySelector(
      "#badge > animateTransform");
  ASSERT_THAT(track, testing::Ne(std::nullopt));
  EXPECT_THAT(track->getAttribute("keyTimes"), testing::Optional(testing::Eq(RcString("0;0.5;1"))));
}

TEST(EditorShellTest, AutoKeyPersistsAcrossBonesDraftRevertAndCelExposureSpans) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell auto-key persistence cel spans and draft revert",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kCharacterSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="200" viewBox="0 0 240 200">
  <defs>
    <g id="cel-idle"><circle cx="52" cy="54" r="14" fill="#fde68a"/></g>
    <g id="cel-windup"><circle cx="52" cy="54" r="14" fill="#fbbf24"/></g>
    <g id="cel-strike"><circle cx="52" cy="54" r="14" fill="#f97316"/></g>
  </defs>
  <rect width="240" height="200" fill="#f1f5f9"/>
  <use id="head" href="#cel-idle">
    <animate data-donner-motion="drawing" attributeName="href" calcMode="discrete"
             dur="2s" fill="freeze" values="#cel-idle;#cel-windup;#cel-strike"
             keyTimes="0;0.25;0.625"/>
  </use>
  <g transform="translate(100 84)">
    <g id="Shoulder" data-donner-bone-end="0 44">
      <animateTransform data-donner-motion="rotation" attributeName="transform" type="rotate"
                        additive="sum" dur="2s" fill="freeze" calcMode="spline"
                        values="0;0;-25" keyTimes="0;0.375;1"
                        keySplines="1 0 1 0;0.333333 0 0.666667 1"/>
      <g transform="translate(-100 -84)">
        <rect x="92" y="80" width="16" height="48" rx="8" fill="#60a5fa"/>
      </g>
      <g transform="translate(0 44)">
        <g id="Elbow" data-donner-bone-end="0 42">
          <animateTransform data-donner-motion="rotation" attributeName="transform" type="rotate"
                            additive="sum" dur="2s" fill="freeze" calcMode="spline"
                            values="0;-30" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
          <g transform="translate(-100 -128)">
            <rect x="93" y="126" width="14" height="44" rx="7" fill="#3b82f6"/>
          </g>
        </g>
      </g>
    </g>
  </g>
</svg>)svg";

  auto options = OptionsWithSource(kCharacterSvg, "character-spans.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);

  auto shoulder =
      EditorShellTestAccess::App(shell).document().document().querySelector("#Shoulder");
  auto elbow = EditorShellTestAccess::App(shell).document().document().querySelector("#Elbow");
  ASSERT_THAT(shoulder, testing::Ne(std::nullopt));
  ASSERT_THAT(elbow, testing::Ne(std::nullopt));

  EditorShellTestAccess::SelectMotionTarget(shell, *shoulder);
  EditorShellTestAccess::SetMotionRecording(shell, true);
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorShellTestAccess::SelectMotionTarget(shell, *elbow);
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionRecording(shell), testing::IsTrue());

  EditorShellTestAccess::SetMotionRecording(shell, false);
  EditorShellTestAccess::SeekMotionFrame(shell, 24);
  RunIdleFramesToQuiescence(window, shell, 6);
  const auto& handles = EditorShellTestAccess::StageHandles(shell);
  const auto elbowHandle = std::find_if(handles.begin(), handles.end(),
                                        [](const auto& h) { return h.target.id() == "Elbow"; });
  ASSERT_THAT(elbowHandle, testing::Ne(handles.end()));
  DragStageDocumentPoints(window, shell, elbowHandle->tip, Vector2d(150.0, 118.0));
  RunIdleFramesToQuiescence(window, shell, 4);
  WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell), "ux-cel-and-draft-pose.png");

  const auto elbowTrack = EditorShellTestAccess::App(shell).document().document().querySelector(
      "#Elbow > animateTransform");
  ASSERT_THAT(elbowTrack, testing::Ne(std::nullopt));
  EXPECT_THAT(elbowTrack->getAttribute("keyTimes"),
              testing::Optional(testing::Eq(RcString("0;1"))));
}

constexpr std::string_view kInlineSvgImageSource =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
  <image id="image" width="16" height="16"
         href="data:image/svg+xml;utf8,%3Csvg%20xmlns='http://www.w3.org/2000/svg'%20width='4'%20height='4'%3E%3Crect%20width='4'%20height='4'%20fill='green'/%3E%3C/svg%3E"/>
  <path id="path" d="M20 20h20v20h-20z"/>
</svg>)svg";

TEST(EditorShellTest, OpensAndSelectsInADocumentWithAnInlineSvgImage) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  EditorShell shell(window, OptionsWithSource(kInlineSvgImageSource));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 3);

  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(app.document().document().querySelector("#path"));
  RunIdleFramesToQuiescence(window, shell, 2);
  const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
}

TEST(EditorShellTest, AcceptsAnInlineSvgImageFromAnEditAfterTheFirstRender) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"/>)"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 2);

  EditorApp& app = EditorShellTestAccess::App(shell);
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(std::string(kInlineSvgImageSource)));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 3);
  const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
}

TEST(EditorShellTest, OpensDocumentsWithInlineSvgImagesThatDoNotLoad) {
  std::string tooLarge = "%3Csvg%20xmlns='http://www.w3.org/2000/svg'%3E";
  for (int i = 0; i < 70000; ++i) {
    tooLarge += "%3Cg/%3E";
  }
  tooLarge += "%3C/svg%3E";
  for (const std::string& image :
       {std::string("%3Csvg%20xmlns='http://www.w3.org/2000/svg'%3E"), tooLarge}) {
    SCOPED_TRACE(image.size());
    gui::EditorWindow& window = AcquireReusableHiddenWindow();
    EditorShell shell(
        window,
        OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)"
                          R"(<image width="16" height="16" href="data:image/svg+xml;utf8,)" +
                          image + R"("/><path id="path" d="M20 20h20v20h-20z"/></svg>)"));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, shell, 3);
    EditorApp& app = EditorShellTestAccess::App(shell);
    const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
    ASSERT_THAT(hit, testing::Ne(std::nullopt));
    EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
  }
}

TEST(EditorShellTest, AcceptsAnInlineSvgImageLoadedBeforeTheFirstRender) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  EditorShell shell(window, OptionsWithSource(kInlineSvgImageSource));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_THAT(app.document().document().threadingMode(),
              testing::Eq(svg::ThreadingMode::SingleThreaded));
  svg::Renderer renderer;
  renderer.draw(app.document().document());
  RunIdleFramesToQuiescence(window, shell, 3);
  EXPECT_THAT(app.document().document().threadingMode(),
              testing::Eq(svg::ThreadingMode::ConcurrentDom));
  const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
}

TEST(EditorShellTest, ReplacesASelectedDocumentWithOneThatHasAnInlineSvgImage) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  EditorShell shell(
      window, OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" )"
                                R"(height="64"><path id="path" d="M20 20h20v20h-20z"/></svg>)"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 2);
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(app.document().document().querySelector("#path"));
  RunIdleFramesToQuiescence(window, shell, 2);
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(std::string(kInlineSvgImageSource)));
  RunIdleFramesToQuiescence(window, shell, 3);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
}
}  // namespace donner::editor
