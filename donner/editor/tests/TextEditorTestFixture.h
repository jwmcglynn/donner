#pragma once
/// @file

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <ostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/editor/DocumentSyncController.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/SelectTool.h"
#include "donner/editor/StructuredCssEdit.h"
#include "donner/editor/TextEditor.h"

// ImGui internals drive the simulated mouse and keyboard input.
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/XmlAutocomplete.h"

namespace donner::editor {

inline void PrintTo(const SourceByteRange& range, std::ostream* os) {
  *os << "SourceByteRange{start=" << range.start << ", end=" << range.end << "}";
}

inline void PrintTo(const SourcePoint& point, std::ostream* os) {
  *os << "SourcePoint{line=" << point.line << ", column=" << point.column << "}";
}

inline void PrintTo(const Coordinates& coords, std::ostream* os) {
  *os << "Coordinates{line=" << coords.line << ", column=" << coords.column << "}";
}

inline void PrintTo(SourceEditIntentKind kind, std::ostream* os) {
  switch (kind) {
    case SourceEditIntentKind::Unknown: *os << "Unknown"; return;
    case SourceEditIntentKind::Insert: *os << "Insert"; return;
    case SourceEditIntentKind::Delete: *os << "Delete"; return;
    case SourceEditIntentKind::Replace: *os << "Replace"; return;
    case SourceEditIntentKind::Undo: *os << "Undo"; return;
    case SourceEditIntentKind::Redo: *os << "Redo"; return;
  }

  *os << "SourceEditIntentKind(" << static_cast<int>(kind) << ")";
}

namespace text_editor_test_support {

using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::Gt;
using ::testing::IsEmpty;

inline auto SourceByteRangeIs(std::size_t start, std::size_t end) {
  return AllOf(Field("start", &SourceByteRange::start, start),
               Field("end", &SourceByteRange::end, end));
}

inline auto SourcePointIs(SourcePoint expected) {
  return AllOf(Field("line", &SourcePoint::line, expected.line),
               Field("column", &SourcePoint::column, expected.column));
}

inline auto LineRangeIs(int startLine, int endLine) {
  return AllOf(Field("startLine", &LineRange::startLine, startLine),
               Field("endLine", &LineRange::endLine, endLine));
}

inline auto FocusReferenceLinkIs(SourcePoint from, SourcePoint to) {
  return AllOf(Field("from", &FocusReferenceLink::from, SourcePointIs(from)),
               Field("to", &FocusReferenceLink::to, SourcePointIs(to)));
}

inline auto ActiveFlashIs(std::size_t start, std::size_t end, auto intensityMatcher = Gt(0.0f)) {
  return AllOf(Field("byteRange", &ActiveFlash::byteRange, SourceByteRangeIs(start, end)),
               Field("intensity", &ActiveFlash::intensity, intensityMatcher));
}

inline auto SourceEditIntentIs(std::size_t offset, std::size_t removedLength,
                               std::string_view replacement, SourceEditIntentKind kind) {
  return AllOf(Field("offset", &SourceEditIntent::offset, offset),
               Field("removedLength", &SourceEditIntent::removedLength, removedLength),
               Field("replacement", &SourceEditIntent::replacement, std::string(replacement)),
               Field("kind", &SourceEditIntent::kind, kind));
}

inline auto SourceStyleDecorationIs(std::size_t id, SourceByteRange range, bool ineffective,
                                    bool showChip, int chipCount, std::string_view tooltip = "",
                                    std::optional<SourceByteRange> chipRange = std::nullopt) {
  const SourceByteRange expectedChipRange = chipRange.value_or(range);

  return AllOf(Field("id", &TextEditor::SourceStyleDecoration::id, id),
               Field("range", &TextEditor::SourceStyleDecoration::range,
                     SourceByteRangeIs(range.start, range.end)),
               Field("chipRange", &TextEditor::SourceStyleDecoration::chipRange,
                     SourceByteRangeIs(expectedChipRange.start, expectedChipRange.end)),
               Field("ineffective", &TextEditor::SourceStyleDecoration::ineffective, ineffective),
               Field("showChip", &TextEditor::SourceStyleDecoration::showChip, showChip),
               Field("chipCount", &TextEditor::SourceStyleDecoration::chipCount, chipCount),
               Field("tooltip", &TextEditor::SourceStyleDecoration::tooltip, std::string(tooltip)));
}

inline std::vector<int> CoordinateColumnWidths(const std::vector<Coordinates>& starts,
                                               const std::vector<Coordinates>& ends) {
  std::vector<int> widths;
  widths.reserve(std::min(starts.size(), ends.size()));
  for (std::size_t index = 0; index < starts.size() && index < ends.size(); ++index) {
    widths.push_back(ends[index].column - starts[index].column);
  }

  return widths;
}

/// In-memory clipboard backing for the test ImGui context. ImGui's default
/// clipboard handler can fall back to a host service (window-server pasteboard)
/// that is absent under sandboxed / remote test execution, which left `copy()`
/// / `paste()` round-trips empty on RE workers. Backing the context's clipboard
/// with a plain string makes the round-trip deterministic on every host.
inline std::string& TestClipboardStorage() {
  static std::string storage;
  return storage;
}

}  // namespace text_editor_test_support

using text_editor_test_support::ActiveFlashIs;
using text_editor_test_support::CoordinateColumnWidths;
using text_editor_test_support::FocusReferenceLinkIs;
using text_editor_test_support::LineRangeIs;
using text_editor_test_support::SourceByteRangeIs;
using text_editor_test_support::SourceEditIntentIs;
using text_editor_test_support::SourcePointIs;
using text_editor_test_support::SourceStyleDecorationIs;
using text_editor_test_support::TestClipboardStorage;

/// Fixture for `TextEditor` tests. Creates a per-test ImGui context so
/// calls that route through ImGui's clipboard (`copy()`, `cut()`,
/// `paste()`, `GetClipboardText()`) don't crash. The context is
/// destroyed in TearDown so each test starts fresh.
class TextEditorTests : public ::testing::Test {
protected:
  void SetUp() override {
    IMGUI_CHECKVERSION();
    imguiContext_ = ImGui::CreateContext();
    // ImGui needs a valid font atlas even for non-rendering operations
    // (clipboard, input processing). Build a default atlas so functions
    // that query glyph metrics don't crash.
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800, 600);
    // ImGui defaults ConfigMacOSXBehaviors to true on Apple, which remaps shortcut chords from
    // Ctrl to Cmd (Super). Force it off so the Ctrl-based shortcut tests below exercise the same
    // modifier on every host OS instead of failing on macOS runners.
    io.ConfigMacOSXBehaviors = false;
    io.Fonts->Build();

    // Route the context's clipboard through an in-memory string so copy/paste
    // are deterministic and host-independent (see TestClipboardStorage). Start
    // each test with an empty clipboard.
    TestClipboardStorage().clear();
    ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
    platformIo.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
      TestClipboardStorage() = text != nullptr ? text : "";
    };
    platformIo.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* {
      return TestClipboardStorage().c_str();
    };
  }

  ColorIndex FirstLineSyntaxColor(std::size_t index) {
    editor.core_.colorizeRange(0, 1);
    return editor.core_.buffer().getLineGlyphs(0)[index].colorIndex;
  }

  void TearDown() override {
    if (imguiContext_ != nullptr) {
      ImGui::DestroyContext(imguiContext_);
      imguiContext_ = nullptr;
    }
  }

  void RenderEditorFrame(const ImVec2& editorSize = ImVec2(240.0f, 180.0f)) {
    editor.setHandleKeyboardInputs(false);
    editor.setHandleMouseInputs(false);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800.0f, 600.0f);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(editorSize.x + 40.0f, editorSize.y + 40.0f), ImGuiCond_Always);
    ImGui::Begin(
        "TextEditorTestWindow", nullptr,
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    editor.render("##editor", editorSize);
    ImGui::End();
    ImGui::Render();
  }

  void RenderEditorFrameWithMouse(const ImVec2& mousePos, bool mouseDown,
                                  const ImVec2& editorSize = ImVec2(240.0f, 180.0f),
                                  bool ctrl = false, bool shift = false, bool alt = false) {
    editor.setHandleKeyboardInputs(false);
    editor.setHandleMouseInputs(true);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800.0f, 600.0f);
    io.AddKeyEvent(ImGuiMod_Ctrl, ctrl);
    io.AddKeyEvent(ImGuiMod_Shift, shift);
    io.AddKeyEvent(ImGuiMod_Alt, alt);
    io.AddMousePosEvent(mousePos.x, mousePos.y);
    io.AddMouseButtonEvent(0, mouseDown);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(editorSize.x + 40.0f, editorSize.y + 40.0f), ImGuiCond_Always);
    ImGui::Begin(
        "TextEditorTestWindow", nullptr,
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    editor.render("##editor", editorSize);
    ImGui::End();
    ImGui::Render();
  }

  /// Full-control input frame: mouse position, left/right button state, and an
  /// optional Escape press. Used by gutter-drag cancellation and context-menu
  /// tests that need inputs the simpler helpers cannot express.
  void RenderEditorFrameWithInputs(const ImVec2& mousePos, bool leftDown, bool rightDown,
                                   bool escapePressed = false,
                                   const ImVec2& editorSize = ImVec2(240.0f, 180.0f)) {
    editor.setHandleKeyboardInputs(false);
    editor.setHandleMouseInputs(true);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800.0f, 600.0f);
    io.AddMousePosEvent(mousePos.x, mousePos.y);
    io.AddMouseButtonEvent(0, leftDown);
    io.AddMouseButtonEvent(1, rightDown);
    io.AddKeyEvent(ImGuiKey_Escape, escapePressed);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(editorSize.x + 40.0f, editorSize.y + 40.0f), ImGuiCond_Always);
    ImGui::Begin(
        "TextEditorTestWindow", nullptr,
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    editor.render("##editor", editorSize);
    ImGui::End();
    ImGui::Render();
  }

  std::vector<ImDrawVert> SourceVerticesForVisualLine(int line) const {
    const ImVec2 center = ScreenPointAtVisualTextOffset(line, 0);
    const float top = center.y - CharacterAdvanceY() * 0.5f;
    const float bottom = top + CharacterAdvanceY();
    std::vector<ImDrawVert> vertices;
    const ImDrawData* data = ImGui::GetDrawData();
    for (const ImDrawList* list : data->CmdLists) {
      for (const ImDrawVert& vertex : list->VtxBuffer) {
        if (vertex.pos.x >= center.x && vertex.pos.y >= top && vertex.pos.y <= bottom) {
          vertices.push_back(vertex);
        }
      }
    }
    return vertices;
  }

  // Drives one render frame with keyboard input handling enabled, injecting
  // the supplied modifier state, key presses, and typed characters. ImGui
  // reports `IsKeyPressed` on the frame a key transitions from up→down, so
  // each key is released first (via `ResetKeyboardState`) and pressed here so
  // the editor's shortcut matcher (`Shortcut::matches`) sees a fresh press.
  void RenderEditorFrameWithKeyboard(const std::vector<ImGuiKey>& keys,
                                     std::string_view characters = "", bool ctrl = false,
                                     bool shift = false, bool alt = false,
                                     const ImVec2& editorSize = ImVec2(240.0f, 180.0f)) {
    EnsureEditorChildWindow(editorSize);
    editor.setHandleKeyboardInputs(true);
    editor.setHandleMouseInputs(false);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800.0f, 600.0f);
    if (ctrl) {
      io.AddKeyEvent(ImGuiMod_Ctrl, true);
    }
    if (shift) {
      io.AddKeyEvent(ImGuiMod_Shift, true);
    }
    if (alt) {
      io.AddKeyEvent(ImGuiMod_Alt, true);
    }
    for (ImGuiKey key : keys) {
      io.AddKeyEvent(key, true);
    }
    for (char c : characters) {
      io.AddInputCharacter(static_cast<unsigned int>(static_cast<unsigned char>(c)));
    }

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(editorSize.x + 40.0f, editorSize.y + 40.0f), ImGuiCond_Always);
    ImGui::Begin(
        "TextEditorTestWindow", nullptr,
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    FocusEditorChildWindow();
    // Match the live editor, which always has a font on the stack; the
    // find/replace dialog branch pops and re-pushes it.
    ImGui::PushFont(io.Fonts->Fonts[0]);
    editor.render("##editor", editorSize);
    ImGui::PopFont();
    ImGui::End();
    ImGui::Render();
  }

  // Renders a frame that releases every modifier and key fed in the previous
  // keyboard frame so the next `IsKeyPressed` query observes a clean
  // up→down transition.
  void ResetKeyboardState(const std::vector<ImGuiKey>& keys, bool ctrl = false, bool shift = false,
                          bool alt = false, const ImVec2& editorSize = ImVec2(240.0f, 180.0f)) {
    EnsureEditorChildWindow(editorSize);
    editor.setHandleKeyboardInputs(true);
    editor.setHandleMouseInputs(false);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800.0f, 600.0f);
    for (ImGuiKey key : keys) {
      io.AddKeyEvent(key, false);
    }
    if (ctrl) {
      io.AddKeyEvent(ImGuiMod_Ctrl, false);
    }
    if (shift) {
      io.AddKeyEvent(ImGuiMod_Shift, false);
    }
    if (alt) {
      io.AddKeyEvent(ImGuiMod_Alt, false);
    }

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(editorSize.x + 40.0f, editorSize.y + 40.0f), ImGuiCond_Always);
    ImGui::Begin(
        "TextEditorTestWindow", nullptr,
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    FocusEditorChildWindow();
    editor.render("##editor", editorSize);
    ImGui::End();
    ImGui::Render();
  }

  // Renders a keyboard-handling frame that adds no input events, so every key pressed in an
  // earlier frame stays held, and that lasts `deltaSeconds`. The editor draws frames only on
  // events, so one frame can last longer than ImGui's key-repeat delay while a key is down.
  void RenderHeldKeyFrame(float deltaSeconds) {
    ImGuiIO& io = ImGui::GetIO();
    // Pin ImGui's repeat timing so a held frame of `deltaSeconds` repeats exactly once.
    io.KeyRepeatDelay = kKeyRepeatDelaySeconds;
    io.KeyRepeatRate = kKeyRepeatRateSeconds;
    const float previousDeltaTime = io.DeltaTime;
    io.DeltaTime = deltaSeconds;
    RenderEditorFrameWithKeyboard({});
    io.DeltaTime = previousDeltaTime;
  }

  // Presses `key` with the given modifiers for one frame, then holds it through a frame longer
  // than the key-repeat delay, then releases it.
  void PressAndHoldAcrossLongFrame(ImGuiKey key, bool ctrl, bool shift = false, bool alt = false) {
    ResetKeyboardState({key}, ctrl, shift, alt);
    RenderEditorFrameWithKeyboard({key}, /*characters=*/"", ctrl, shift, alt);
    RenderHeldKeyFrame(kLongFrameSeconds);
    ResetKeyboardState({key}, ctrl, shift, alt);
  }

  // Presses and releases `key` with the given modifiers through the keyboard render path. ImGui
  // reports a held macOS Command key as `io.KeyCtrl`, so `command` drives that modifier.
  void PressKey(ImGuiKey key, bool command = false, bool shift = false, bool option = false) {
    ResetKeyboardState({key}, command, shift, option);
    RenderEditorFrameWithKeyboard({key}, /*characters=*/"", command, shift, option);
    ResetKeyboardState({key}, command, shift, option);
  }

  // Types `text` through the keyboard render path.
  void TypeText(std::string_view text) { RenderEditorFrameWithKeyboard({}, text); }

  /// ImGui's default key-repeat delay and rate.
  static constexpr float kKeyRepeatDelaySeconds = 0.275f;
  static constexpr float kKeyRepeatRateSeconds = 0.05f;
  /// A frame comfortably longer than the key-repeat delay.
  static constexpr float kLongFrameSeconds = 0.4f;

  // True if the editor's `BeginChild` window has been created in a prior frame.
  [[nodiscard]] bool EditorChildWindowExists() const {
    const ImGuiContext* context = ImGui::GetCurrentContext();
    if (context == nullptr) {
      return false;
    }
    for (ImGuiWindow* window : context->Windows) {
      const std::string_view name(window->Name);
      if (name.find("##editor") != std::string_view::npos &&
          (window->Flags & ImGuiWindowFlags_ChildWindow) != 0) {
        return true;
      }
    }
    return false;
  }

  // Renders one input-free frame so the editor's child window exists and can be
  // focused on the following keyboard frame.
  void EnsureEditorChildWindow(const ImVec2& editorSize) {
    if (EditorChildWindowExists()) {
      return;
    }
    RenderEditorFrame(editorSize);
  }

  // Focuses the editor's child window so `handleKeyboardInputs()` sees
  // `ImGui::IsWindowFocused()` as true. The editor builds its content inside a
  // `BeginChild("##editor", ...)` whose ImGui name is
  // "<parent>/##editor_<hash>"; the window object persists across frames once
  // created, so focusing it by name before `editor.render()` re-begins the
  // child makes the child the active nav window for that frame.
  void FocusEditorChildWindow() {
    const ImGuiContext* context = ImGui::GetCurrentContext();
    if (context == nullptr) {
      return;
    }
    for (ImGuiWindow* window : context->Windows) {
      const std::string_view name(window->Name);
      if (name.find("##editor") != std::string_view::npos &&
          (window->Flags & ImGuiWindowFlags_ChildWindow) != 0) {
        ImGui::FocusWindow(window);
        return;
      }
    }
  }

  // Renders one frame with an editor font pushed on the ImGui font stack. The
  // find/replace dialog branch in `render()` unconditionally pops the editor
  // font and pushes it back, so it requires a font to already be on the stack
  // (the live editor always pushes one before `render()`).
  void RenderEditorFrameWithFont(const ImVec2& editorSize = ImVec2(320.0f, 180.0f)) {
    editor.setHandleKeyboardInputs(false);
    editor.setHandleMouseInputs(false);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800.0f, 600.0f);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(editorSize.x + 40.0f, editorSize.y + 40.0f), ImGuiCond_Always);
    ImGui::Begin(
        "TextEditorTestWindow", nullptr,
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushFont(io.Fonts->Fonts[0]);
    editor.render("##editor", editorSize);
    ImGui::PopFont();
    ImGui::End();
    ImGui::Render();
  }

  void SetFindOpened(bool opened, bool justOpened = false) {
    editor.findOpened_ = opened;
    editor.findJustOpened_ = justOpened;
  }

  void SetReplaceOpened(bool opened) { editor.replaceOpened_ = opened; }

  [[nodiscard]] bool FindOpened() const { return editor.findOpened_; }
  [[nodiscard]] bool ReplaceOpened() const { return editor.replaceOpened_; }
  [[nodiscard]] bool AutocompleteOpened() const { return editor.autocompleteOpened_; }
  [[nodiscard]] int AutocompleteIndex() const { return editor.autocompleteIndex_; }
  [[nodiscard]] const auto& AutocompleteSuggestions() const {
    return editor.autocompleteSuggestions_;
  }
  [[nodiscard]] int AutocompleteSuggestionCount() const {
    return static_cast<int>(editor.autocompleteSuggestions_.size());
  }
  void SetAutocompleteSwitched(bool value) { editor.autocompleteSwitched_ = value; }
  void BuildSuggestions(bool* keepAutocompleteOpen = nullptr) {
    editor.buildSuggestions(keepAutocompleteOpen);
  }
  [[nodiscard]] bool AutocompleteReplacementActive() const {
    return editor.autocompleteReplacementActive_;
  }
  [[nodiscard]] std::size_t AutocompleteReplacementStartOffset() const {
    return editor.autocompleteReplacementStartOffset_;
  }
  [[nodiscard]] std::size_t AutocompleteReplacementEndOffset() const {
    return editor.autocompleteReplacementEndOffset_;
  }
  [[nodiscard]] Coordinates AutocompletePosition() const { return editor.autocompletePosition_; }
  [[nodiscard]] std::pair<RcString, RcString> AutocompleteSuggestion(int index) const {
    return editor.autocompleteSuggestions_[index];
  }
  [[nodiscard]] RcString ParseAutocompleteSnippet(std::string_view snippet,
                                                  Coordinates start = Coordinates(0, 0)) {
    return editor.autocompleteParseSnippet(snippet, start);
  }
  [[nodiscard]] bool IsSnippet() const { return editor.isSnippet_; }
  [[nodiscard]] const std::vector<Coordinates>& SnippetStarts() const {
    return editor.snippetTagStart_;
  }
  [[nodiscard]] const std::vector<Coordinates>& SnippetEnds() const {
    return editor.snippetTagEnd_;
  }
  [[nodiscard]] const std::vector<int>& SnippetIds() const { return editor.snippetTagId_; }
  [[nodiscard]] const std::vector<bool>& SnippetHighlights() const {
    return editor.snippetTagHighlight_;
  }

  // Opens the autocomplete popup with the provided (display == insert)
  // suggestions, anchored at the current cursor.
  void OpenAutocompleteWithSuggestions(const std::vector<std::string>& suggestions) {
    editor.autocompleteOpened_ = true;
    editor.autocompleteSuggestions_.clear();
    for (const std::string& suggestion : suggestions) {
      editor.autocompleteSuggestions_.emplace_back(RcString(suggestion), RcString(suggestion));
    }
    editor.autocompleteIndex_ = 0;
    editor.autocompletePosition_ = editor.getCursorPosition();
  }

  void RequestAutocompleteBuildOnNextKeyboardFrame() {
    editor.requestAutocomplete_ = true;
    editor.readyForAutocomplete_ = true;
  }

  [[nodiscard]] std::size_t VisualLayoutBuildCount() const {
    return editor.visualLayoutBuildCount_;
  }

  [[nodiscard]] int VisualLineCount() const { return static_cast<int>(editor.visualLines_.size()); }

  [[nodiscard]] int VisualLineStartColumn(int visualIndex) const {
    return editor.visualLines_[visualIndex].startColumn;
  }

  [[nodiscard]] int VisualLineEndColumn(int visualIndex) const {
    return editor.visualLines_[visualIndex].endColumn;
  }

  [[nodiscard]] int VisualLineIndentColumns(int visualIndex) const {
    return editor.visualLines_[visualIndex].indentColumns;
  }

  [[nodiscard]] bool VisualLineIsContinuation(int visualIndex) const {
    return editor.visualLines_[visualIndex].continuation;
  }

  [[nodiscard]] bool VisualLineIsFocusHiddenPlaceholder(int visualIndex) const {
    return editor.visualLines_[visualIndex].focusHiddenPlaceholder;
  }

  [[nodiscard]] LineRange VisualLineHiddenRange(int visualIndex) const {
    return editor.visualLines_[visualIndex].hiddenRange;
  }

  [[nodiscard]] bool HighlightLineEnabled() const { return editor.highlightLine_; }
  [[nodiscard]] bool SidebarVisible() const { return editor.sidebar_; }
  [[nodiscard]] bool FoldEnabled() const { return editor.foldEnabled_; }
  [[nodiscard]] bool FunctionDeclarationTooltipEnabled() const {
    return editor.functionDeclarationTooltipEnabled_;
  }
  [[nodiscard]] float UiScale() const { return editor.uiScale_; }
  [[nodiscard]] float UiFontSize() const { return editor.uiFontSize_; }
  [[nodiscard]] bool ScrollbarMarkersEnabled() const { return editor.scrollbarMarkers_; }
  [[nodiscard]] bool AutoIndentOnPasteEnabled() const { return editor.autoIndentOnPaste_; }

  void RequestSourceFocusModeContextMenuToggle() {
    editor.sourceFocusModeContextMenuToggleRequested_ = true;
  }

  [[nodiscard]] bool SourceFocusModeContextMenuVisible() const {
    return editor.sourceFocusModeContextMenuVisible_;
  }

  [[nodiscard]] bool SourceFocusModeContextMenuChecked() const {
    return editor.sourceFocusModeContextMenuChecked_;
  }

  [[nodiscard]] std::vector<int> VisualLineLogicalLines() const {
    std::vector<int> lines;
    lines.reserve(editor.visualLines_.size());
    for (const auto& visualLine : editor.visualLines_) {
      lines.push_back(visualLine.lineNo);
    }
    return lines;
  }

  [[nodiscard]] int FirstContinuationVisualLineForLine(int lineNo) const {
    for (int i = 0; i < static_cast<int>(editor.visualLines_.size()); ++i) {
      const auto& visualLine = editor.visualLines_[i];
      if (visualLine.lineNo == lineNo && visualLine.continuation) {
        return i;
      }
    }
    return -1;
  }

  [[nodiscard]] int VisualLineIndexForCoordinates(const Coordinates& position) const {
    return editor.visualLineIndexForCoordinates(position);
  }

  [[nodiscard]] float LastScrollY() const { return editor.lastScroll_; }
  [[nodiscard]] float FocusReferenceClipTop() const {
    return editor.uiCursorPos_.y + editor.lastScroll_;
  }
  [[nodiscard]] float LastScrollX() const { return editor.lastScrollX_; }
  [[nodiscard]] float LastScrollViewportHeight() const { return editor.scrollViewportHeight_; }
  [[nodiscard]] float CharacterAdvanceX() const { return editor.charAdvance_.x; }
  [[nodiscard]] float CharacterAdvanceY() const { return editor.charAdvance_.y; }
  [[nodiscard]] float TextStart() const { return editor.textStart_; }
  void EnterCharacter(ImWchar character, bool shift = false) {
    editor.enterCharacter(character, shift);
  }

  void OpenAutocompleteAtCursor(std::string_view displayText) {
    editor.autocompleteOpened_ = true;
    editor.autocompleteSuggestions_.clear();
    editor.autocompleteSuggestions_.emplace_back(RcString(displayText), RcString(displayText));
    editor.autocompleteIndex_ = 0;
    editor.autocompletePosition_ = editor.getCursorPosition();
  }

  void ReplaceAutocompleteSuggestion(std::string_view displayText) {
    ASSERT_FALSE(editor.autocompleteSuggestions_.empty());
    editor.autocompleteSuggestions_[0] = {RcString(displayText), RcString(displayText)};
  }

  [[nodiscard]] int AutocompleteChildWindowCount() const {
    const ImGuiContext* context = ImGui::GetCurrentContext();
    if (context == nullptr) {
      return 0;
    }

    int childWindowCount = 0;
    for (ImGuiWindow* window : context->Windows) {
      const std::string_view name(window->Name);
      if ((name.find("Autocomplete") != std::string_view::npos ||
           name.find("autocompl") != std::string_view::npos) &&
          (window->Flags & ImGuiWindowFlags_ChildWindow) != 0) {
        ++childWindowCount;
      }
    }
    return childWindowCount;
  }

  [[nodiscard]] int AutocompleteTopLevelWindowCount() const {
    const ImGuiContext* context = ImGui::GetCurrentContext();
    if (context == nullptr) {
      return 0;
    }

    int topLevelWindowCount = 0;
    for (ImGuiWindow* window : context->Windows) {
      const std::string_view name(window->Name);
      if ((name.find("Autocomplete") != std::string_view::npos ||
           name.find("autocompl") != std::string_view::npos) &&
          (window->Flags & ImGuiWindowFlags_ChildWindow) == 0) {
        ++topLevelWindowCount;
      }
    }
    return topLevelWindowCount;
  }

  [[nodiscard]] Coordinates CoordinatesAtVisualTextOffset(int visualIndex,
                                                          int visualColumnOffset) const {
    const auto& visualLine = editor.visualLines_[visualIndex];
    const ImVec2 screenPos{
        editor.uiCursorPos_.x + editor.textStart_ +
            static_cast<float>(visualLine.indentColumns + visualColumnOffset) *
                editor.charAdvance_.x,
        editor.uiCursorPos_.y + static_cast<float>(visualIndex) * editor.charAdvance_.y +
            editor.charAdvance_.y * 0.5f,
    };
    return editor.screenPosToCoordinates(screenPos);
  }

  [[nodiscard]] ImVec2 ScreenPointAtVisualTextOffset(int visualIndex,
                                                     int visualColumnOffset) const {
    const auto& visualLine = editor.visualLines_[visualIndex];
    return ImVec2{
        editor.uiCursorPos_.x + editor.textStart_ +
            static_cast<float>(visualLine.indentColumns + visualColumnOffset) *
                editor.charAdvance_.x,
        editor.uiCursorPos_.y + static_cast<float>(visualIndex) * editor.charAdvance_.y +
            editor.charAdvance_.y * 0.5f,
    };
  }

  [[nodiscard]] ImVec2 SourceGutterHandlePoint(int visualIndex) const {
    return ImVec2{
        editor.uiCursorPos_.x + editor.textStart_ - 8.0f * editor.uiScale_,
        editor.uiCursorPos_.y + static_cast<float>(visualIndex) * editor.charAdvance_.y +
            editor.charAdvance_.y * 0.5f,
    };
  }

  [[nodiscard]] int LineMaxColumn(int line) const { return editor.text_.getLineMaxColumn(line); }

  [[nodiscard]] bool HasActiveSourceFlash() const {
    return editor.nextFlashWakeSeconds().has_value() &&
           !editor.flashDecorations_.activeBackgrounds(FlashDecorations::Clock::now()).empty();
  }

  [[nodiscard]] std::optional<TextEditor::FocusReferenceConnectorLayout> FocusReferenceLayout(
      const FocusReferenceLink& link, int linkIndex) const {
    return editor.focusReferenceConnectorLayout(link, linkIndex);
  }

  [[nodiscard]] std::optional<TextEditor::FocusReferenceSourceUnderline>
  FocusReferenceSourceUnderlineDirect(const SourcePoint& source) const {
    return editor.focusReferenceSourceUnderline(source);
  }

  [[nodiscard]] std::vector<FocusReferenceLink> FocusReferenceLinks() const {
    return editor.focusPartition_.referenceLinks;
  }

  [[nodiscard]] RopeSimulationOptions FocusReferenceRopeOptions() const {
    return editor.focusReferenceRopeOptions();
  }

  [[nodiscard]] const TextEditor::FocusReferenceRopeState* FocusReferenceRope(
      const FocusReferenceLink& link) const {
    const auto it = editor.focusReferenceRopes_.find(link);
    return it == editor.focusReferenceRopes_.end() ? nullptr : &it->second;
  }

  [[nodiscard]] bool FocusReferenceRopeHit(const FocusReferenceLink& link,
                                           const ImVec2& point) const {
    const TextEditor::FocusReferenceRopeState* rope = FocusReferenceRope(link);
    return rope != nullptr && editor.isFocusReferenceRopeHit(
                                  rope->path, point, std::max(7.0f * editor.uiScale_, 5.0f));
  }

  [[nodiscard]] bool FocusReferenceRopeHovered(const FocusReferenceLink& link) const {
    const TextEditor::FocusReferenceRopeState* rope = FocusReferenceRope(link);
    return rope != nullptr && rope->hovered;
  }

  void ExpectFocusReferenceArrowMatchesTangent(const FocusReferenceLink& link) const {
    const TextEditor::FocusReferenceRopeState* rope = FocusReferenceRope(link);
    ASSERT_NE(rope, nullptr);
    EXPECT_EQ(rope->arrowDirection, rope->rope.endTangent());
  }

  [[nodiscard]] bool FocusReferenceRopePathIsBezier(const FocusReferenceLink& link) const {
    const TextEditor::FocusReferenceRopeState* rope = FocusReferenceRope(link);
    return rope != nullptr && !rope->path.empty() && !rope->path.commands().empty() &&
           rope->path.commands().back().verb == Path::Verb::QuadTo;
  }

  [[nodiscard]] std::optional<Box2d> FocusReferenceRopeBounds(
      const FocusReferenceLink& link) const {
    const TextEditor::FocusReferenceRopeState* rope = FocusReferenceRope(link);
    if (rope == nullptr || rope->path.empty()) {
      return std::nullopt;
    }

    return rope->path.bounds();
  }

  [[nodiscard]] std::optional<Box2d> FocusReferenceRestCatenaryBounds(
      const FocusReferenceLink& link, int linkIndex) const {
    const auto layout = FocusReferenceLayout(link, linkIndex);
    if (!layout.has_value()) {
      return std::nullopt;
    }

    const RopeSimulationOptions options = editor.focusReferenceRopeOptions();
    RopeSimulation rope;
    rope.resetCatenary(Vector2d(layout->start.x, layout->start.y),
                       Vector2d(layout->tip.x, layout->tip.y), options);
    return rope.toPath(options).bounds();
  }

  [[nodiscard]] std::vector<Vector2d> FocusReferenceRopePoints(
      const FocusReferenceLink& link) const {
    const TextEditor::FocusReferenceRopeState* rope = FocusReferenceRope(link);
    if (rope == nullptr) {
      return {};
    }

    return std::vector<Vector2d>(rope->rope.points().begin(), rope->rope.points().end());
  }

  void ResetFocusReferenceRopeToSettledCatenary(const FocusReferenceLink& link, int linkIndex,
                                                float previousScrollY) {
    const std::optional<TextEditor::FocusReferenceConnectorLayout> layout =
        FocusReferenceLayout(link, linkIndex);
    ASSERT_TRUE(layout.has_value());

    TextEditor::FocusReferenceRopeState& rope = editor.focusReferenceRopes_[link];
    const RopeSimulationOptions options = editor.focusReferenceRopeOptions();
    const Vector2d start(layout->start.x, layout->start.y);
    const Vector2d tip(layout->tip.x, layout->tip.y);
    rope.rope.resetCatenary(start, tip, options);
    rope.path = rope.rope.toPath(options);
    rope.chordLength = start.distance(tip);
    rope.hovered = false;
    rope.initialized = true;
    rope.lastFrameSeen = editor.focusReferenceRopeFrame_;
    editor.lastFocusReferenceRopeScrollY_ = previousScrollY;
  }

  [[nodiscard]] std::optional<ImVec2> FocusReferenceRopeMidpoint(
      const FocusReferenceLink& link) const {
    const TextEditor::FocusReferenceRopeState* rope = FocusReferenceRope(link);
    if (rope == nullptr || rope->path.empty()) {
      return std::nullopt;
    }

    const Path::PointOnPath point = rope->path.pointAtArcLength(rope->path.pathLength() * 0.5);
    return ImVec2(static_cast<float>(point.point.x), static_cast<float>(point.point.y));
  }

  [[nodiscard]] ImVec2 ScreenPointAtCoordinates(const Coordinates& position) const {
    return editor.coordinatesToScreenPos(position);
  }

  [[nodiscard]] ImVec2 ScreenPointAtUnwrappedVisualLine(int visualLine, float columnPixels) const {
    return ImVec2(
        editor.uiCursorPos_.x + editor.textStart_ + columnPixels,
        editor.uiCursorPos_.y + (static_cast<float>(visualLine) + 0.5f) * editor.charAdvance_.y);
  }

  [[nodiscard]] float TextBaselineOffsetY() const {
    const ImFont* font = ImGui::GetFont();
    if (font == nullptr || font->FontSize <= 0.0f) {
      return ImGui::GetTextLineHeight();
    }

    return font->Ascent * (ImGui::GetFontSize() / font->FontSize);
  }

  [[nodiscard]] std::vector<ActiveFlash> ActiveSourceFlashes() const {
    return editor.flashDecorations_.activeBackgrounds(FlashDecorations::Clock::now());
  }

  [[nodiscard]] bool IsByteOffsetInIneffectiveStyleDecoration(std::size_t byteOffset) const {
    return editor.isByteOffsetInIneffectiveStyleDecoration(byteOffset);
  }

  void SetSingleSourceStyleChipHitRect(std::size_t id, const ImVec2& min, const ImVec2& max,
                                       std::string tooltip = "") {
    editor.sourceStyleChipHitRects_ = {TextEditor::SourceStyleChipHitRect{
        .id = id,
        .min = min,
        .max = max,
        .tooltip = std::move(tooltip),
    }};
  }

  void RenderSourceStyleDecorationTooltipDirect(const ImVec2& mousePos,
                                                std::optional<Coordinates> hoveredTextPosition) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(mousePos.x, mousePos.y);
    RunFrameWithChild("##source_style_tooltip_host", ImVec2(260.0f, 120.0f),
                      [&](ImGuiWindow*, ImDrawList*) {
                        editor.hoveredTextPosition_ = hoveredTextPosition;
                        editor.renderSourceStyleDecorationTooltip();
                      });
  }

  [[nodiscard]] int RenderErrorMarkersDirect(int lineNo, const ImVec2& start, const ImVec2& end,
                                             std::optional<ImVec2> mousePos = std::nullopt) {
    ImGuiIO& io = ImGui::GetIO();
    if (mousePos.has_value()) {
      io.AddMousePosEvent(mousePos->x, mousePos->y);
    }

    int addedVertices = 0;
    RunFrameWithChild("##error_marker_host", ImVec2(260.0f, 120.0f),
                      [&](ImGuiWindow*, ImDrawList* drawList) {
                        const int before = drawList->VtxBuffer.Size;
                        editor.renderErrorMarkers(lineNo, start, end, drawList);
                        addedVertices = drawList->VtxBuffer.Size - before;
                      });
    return addedVertices;
  }

  [[nodiscard]] auto ReferenceAttributeScan(int lineIndex, int startIndex, int endIndex) const {
    return editor.scanReferenceAttributeValue(lineIndex, startIndex, endIndex);
  }
  [[nodiscard]] static constexpr std::size_t ReferenceAttributeScanLimit() {
    return TextEditor::ReferenceAttributeScanBudget::kMaximumExamined;
  }

  int ChipGlyphCount(ImVec2 min, ImVec2 max, ImWchar character) const {
    const ImFontGlyph* glyph = ImGui::GetFont()->FindGlyph(character);
    if (glyph == nullptr) {
      return 0;
    }
    int count = 0;
    for (const ImDrawList* list : ImGui::GetDrawData()->CmdLists) {
      for (const ImDrawVert& vertex : list->VtxBuffer) {
        if (vertex.uv.x == glyph->U0 && vertex.uv.y == glyph->V0 && vertex.pos.x >= min.x &&
            vertex.pos.x <= max.x && vertex.pos.y >= min.y && vertex.pos.y <= max.y) {
          ++count;
        }
      }
    }
    return count;
  }

  [[nodiscard]] std::size_t SourceStyleChipHitRectCount() const {
    return editor.sourceStyleChipHitRects_.size();
  }

  [[nodiscard]] ImVec2 SourceStyleChipHitRectCenter(std::size_t index) const {
    const auto& hitRect = editor.sourceStyleChipHitRects_[index];
    return ImVec2((hitRect.min.x + hitRect.max.x) * 0.5f, (hitRect.min.y + hitRect.max.y) * 0.5f);
  }

  [[nodiscard]] ImVec2 SourceStyleChipHitRectMin(std::size_t index) const {
    return editor.sourceStyleChipHitRects_[index].min;
  }

  [[nodiscard]] ImVec2 SourceStyleChipHitRectMax(std::size_t index) const {
    return editor.sourceStyleChipHitRects_[index].max;
  }

  [[nodiscard]] std::string SourceStyleChipHitRectTooltip(std::size_t index) const {
    return editor.sourceStyleChipHitRects_[index].tooltip;
  }

  void SetRawHoverSourceRanges(std::vector<SourceByteRange> ranges) {
    editor.hoverSourceRanges_ = std::move(ranges);
  }

  void SetRawSourceStyleDecorations(std::vector<TextEditor::SourceStyleDecoration> decorations) {
    editor.sourceStyleDecorations_ = std::move(decorations);
  }

  void RemapFocusMetadataForSourceEdit(const SourceEditIntent& intent) {
    editor.remapFocusMetadataForSourceEdit(intent);
  }

  [[nodiscard]] const FocusPartition& ActiveFocusPartition() const {
    return editor.focusPartition_;
  }

  [[nodiscard]] const std::vector<LineRange>& ExpandedFocusHiddenRanges() const {
    return editor.expandedFocusHiddenRanges_;
  }

  void SetRawFocusPartition(FocusPartition partition, bool active = true) {
    editor.focusPartition_ = std::move(partition);
    editor.focusPartitionActive_ = active;
  }

  [[nodiscard]] bool IsLineHiddenByFocusDirect(int lineNo) const {
    return editor.isLineHiddenByFocus(lineNo);
  }

  [[nodiscard]] bool IsLineReferenceColoredByFocusDirect(int lineNo) const {
    return editor.isLineReferenceColoredByFocus(lineNo);
  }

  [[nodiscard]] bool IsLineDimmedByFocusDirect(int lineNo) const {
    return editor.isLineDimmedByFocus(lineNo);
  }

  [[nodiscard]] bool IsLineExpandedHiddenByFocusDirect(int lineNo) const {
    return editor.isLineExpandedHiddenByFocus(lineNo);
  }

  [[nodiscard]] std::optional<LineRange> FocusHiddenRangeForLineDirect(int lineNo) const {
    return editor.focusHiddenRangeForLine(lineNo);
  }

  [[nodiscard]] bool IsFocusHiddenRangeExpandedDirect(LineRange range) const {
    return editor.isFocusHiddenRangeExpanded(range);
  }

  void ExpandFocusHiddenRangeDirect(LineRange range) { editor.expandFocusHiddenRange(range); }

  [[nodiscard]] bool TryExpandFocusHiddenPlaceholderAtDirect(const ImVec2& position) {
    return editor.tryExpandFocusHiddenPlaceholderAt(position);
  }

  void RebuildVisualLinesDirect(const ImVec2& contentSize) {
    editor.rebuildVisualLines(contentSize);
  }

  void ClearVisualLinesDirect() { editor.visualLines_.clear(); }

  [[nodiscard]] Coordinates VisibleSelectionEndCoordinatesDirect() const {
    return editor.visibleSelectionEndCoordinates();
  }

  [[nodiscard]] float VisibleTextRegionHeightDirect() const {
    return editor.visibleTextRegionHeight();
  }

  void SetScrollViewportHeight(float height) { editor.scrollViewportHeight_ = height; }

  void ScrollCoordinatesRangeIntoViewDirect(const Coordinates& start, const Coordinates& end) {
    editor.scrollCoordinatesRangeIntoView(start, end);
  }

  [[nodiscard]] std::string TextRange(const Coordinates& start, const Coordinates& end) const {
    return editor.getText(start, end);
  }

  [[nodiscard]] Coordinates SanitizeCoordinates(const Coordinates& value) const {
    return editor.sanitizeCoordinates(value);
  }

  void AdvanceCoordinates(Coordinates& coordinates) const { editor.advance(coordinates); }

  void DeleteRangeDirect(const Coordinates& start, const Coordinates& end) {
    editor.deleteRange(start, end);
  }

  void DeleteSelectionDirect() { editor.deleteSelection(); }

  void BackspaceDirect() { editor.backspace(); }

  int InsertTextAtDirect(Coordinates& where, std::string_view text, bool indent = false) {
    return editor.insertTextAt(where, text, indent);
  }

  void RemoveLineDirect(int start, int end) { editor.removeLine(start, end); }

  void RemoveLineDirect(int index) { editor.removeLine(index); }

  void InsertLineDirect(int index, int column) { editor.insertLine(index, column); }

  void RemoveFoldsDirect(const Coordinates& start, const Coordinates& end) {
    editor.removeFolds(start, end);
  }

  void RemoveFoldsDirect(std::vector<Coordinates>& folds, const Coordinates& start,
                         const Coordinates& end) {
    editor.removeFolds(folds, start, end);
  }

  [[nodiscard]] const std::vector<Coordinates>& FoldBeginDirect() const {
    return editor.foldBegin_;
  }

  [[nodiscard]] const std::vector<Coordinates>& FoldEndDirect() const { return editor.foldEnd_; }

  void UpdateChangeTrackingDirect() { editor.updateChangeTracking(); }

  [[nodiscard]] const std::vector<int>& ChangedLinesDirect() const { return editor.changedLines_; }

  [[nodiscard]] const TextEditor::ShortcutBindings& ShortcutForDirect(
      TextEditor::ShortcutId id) const {
    return editor.shortcuts_[static_cast<std::size_t>(id)];
  }

  void DetectIndentationStyleDirect() { editor.detectIndentationStyle(); }

  [[nodiscard]] Coordinates FindWordStartDirect(const Coordinates& from) const {
    return editor.findWordStart(from);
  }

  [[nodiscard]] Coordinates FindWordEndDirect(const Coordinates& from) const {
    return editor.findWordEnd(from);
  }

  [[nodiscard]] Coordinates FindNextWordDirect(const Coordinates& from) const {
    return editor.findNextWord(from);
  }

  [[nodiscard]] bool IsOnWordBoundaryDirect(const Coordinates& at) const {
    return editor.isOnWordBoundary(at);
  }

  [[nodiscard]] Coordinates ScreenPosToCoordinatesDirect(const ImVec2& position) const {
    return editor.screenPosToCoordinates(position);
  }

  [[nodiscard]] Coordinates MousePosToCoordinatesDirect(const ImVec2& position) const {
    return editor.mousePosToCoordinates(position);
  }

  [[nodiscard]] Coordinates VisualScreenPosToCoordinatesDirect(const ImVec2& position) const {
    return editor.visualScreenPosToCoordinates(position);
  }

  [[nodiscard]] Coordinates FindFirstDirect(std::string_view searchText,
                                            const Coordinates& start) const {
    return editor.findFirst(searchText, start);
  }

  [[nodiscard]] std::optional<Coordinates> HoveredTextPosition() const {
    return editor.hoveredTextPosition_;
  }

  void SetCharAdvanceForTesting(const ImVec2& value) { editor.charAdvance_ = value; }

  void UpdateHoveredTextPositionDirect(const ImVec2& mousePos, bool leftDown = false,
                                       bool rightDown = false,
                                       const ImVec2& childSize = ImVec2(240.0f, 100.0f)) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(mousePos.x, mousePos.y);
    io.AddMouseButtonEvent(0, leftDown);
    io.AddMouseButtonEvent(1, rightDown);
    RunFrameWithChild("##hover_host", childSize,
                      [&](ImGuiWindow*, ImDrawList*) { editor.updateHoveredTextPosition(); });
    io.AddMouseButtonEvent(1, false);
    io.AddMouseButtonEvent(0, false);
  }

  void OpenAutocompleteReplacement(std::size_t replaceStart, std::size_t replaceEnd,
                                   std::string_view insertText) {
    editor.autocompleteOpened_ = true;
    editor.autocompleteSuggestions_.clear();
    editor.autocompleteSuggestions_.emplace_back(RcString(insertText), RcString(insertText));
    editor.autocompleteIndex_ = 0;
    editor.autocompletePosition_ = editor.getCoordinatesAtByteOffset(replaceStart);
    editor.autocompleteReplacementActive_ = true;
    editor.autocompleteReplacementStartOffset_ = replaceStart;
    editor.autocompleteReplacementEndOffset_ = replaceEnd;
  }

  void SetAutocompleteIndex(int index) { editor.autocompleteIndex_ = index; }

  void AutocompleteSelectDirect() { editor.autocompleteSelect(); }

  void AutocompleteNavigateDirect(bool up) { editor.autocompleteNavigate(up); }

  void ExecuteActionDirect(TextEditor::ShortcutId actionId, bool& keepAutocompleteOpen,
                           bool shift = false, bool ctrl = false) {
    editor.executeAction(actionId, keepAutocompleteOpen, shift, ctrl);
  }

  void AddUndoRecordForInsertedText(std::string_view added, const Coordinates& start,
                                    const Coordinates& end) {
    EditorState before = editor.state_;
    before.cursorPosition = start;
    before.selectionStart = start;
    before.selectionEnd = start;

    EditorState after = editor.state_;
    after.cursorPosition = end;
    after.selectionStart = end;
    after.selectionEnd = end;

    UndoRecord record(added, start, end, "", start, start, before, after);
    editor.addUndo(record);
  }

  void ConfigureFoldState(std::vector<Coordinates> foldBegin, std::vector<Coordinates> foldEnd,
                          std::vector<bool> fold, std::vector<int> foldConnection) {
    editor.foldEnabled_ = true;
    editor.foldBegin_ = std::move(foldBegin);
    editor.foldEnd_ = std::move(foldEnd);
    editor.fold_ = std::move(fold);
    editor.foldConnection_ = std::move(foldConnection);
  }

  void ConfigureFoldEndpointsForCalculation(std::vector<Coordinates> foldBegin,
                                            std::vector<Coordinates> foldEnd) {
    editor.foldEnabled_ = true;
    editor.foldBegin_ = std::move(foldBegin);
    editor.foldEnd_ = std::move(foldEnd);
    editor.fold_.clear();
    editor.foldConnection_.clear();
    editor.foldSorted_ = false;
    editor.foldLastIteration_ = 0;
  }

  void CalculateFoldsDirect(int currentLine, int totalLines) {
    editor.foldLastIteration_ = 0;
    editor.calculateFolds(currentLine, totalLines);
  }

  void UpdateFoldedLinesDirect(int currentLine, int totalLines) {
    editor.updateFoldedLines(currentLine, totalLines);
  }

  [[nodiscard]] std::vector<int> FoldConnections() const { return editor.foldConnection_; }
  [[nodiscard]] std::vector<bool> FoldStates() const { return editor.fold_; }
  [[nodiscard]] int FoldedLines() const { return editor.foldedLines_; }

  std::pair<bool, bool> HandleCharacterInputDirect(std::span<const ImWchar> characters,
                                                   bool shift = false) {
    ImGuiIO& io = ImGui::GetIO();
    io.InputQueueCharacters.resize(0);
    for (ImWchar character : characters) {
      io.InputQueueCharacters.push_back(character);
    }

    bool keepAutocompleteOpen = false;
    bool hasWrittenLetter = false;
    editor.handleCharacterInput(io, shift, keepAutocompleteOpen, hasWrittenLetter);
    io.InputQueueCharacters.resize(0);
    return {keepAutocompleteOpen, hasWrittenLetter};
  }

  void ActivateSnippetEditing(std::string_view snippetSource) {
    const RcString snippet = ParseAutocompleteSnippet(snippetSource);
    editor.setText(std::string(std::string_view(snippet)));
    ASSERT_FALSE(editor.snippetTagStart_.empty());
    editor.isSnippet_ = true;
    editor.snippetTagSelected_ = 0;
    editor.snippetTagLength_ = 0;
    editor.snippetTagPreviousLength_ =
        editor.snippetTagEnd_[0].column - editor.snippetTagStart_[0].column;
    editor.setSelection(editor.snippetTagStart_[0], editor.snippetTagEnd_[0]);
    editor.setCursorPosition(editor.snippetTagEnd_[0]);
  }

  template <typename Func>
  void RunFrameWithChild(std::string_view childName, const ImVec2& childSize, Func&& func) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800.0f, 600.0f);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(childSize.x + 40.0f, childSize.y + 40.0f), ImGuiCond_Always);
    ImGui::Begin(
        "TextEditorDirectTestWindow", nullptr,
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::BeginChild(std::string(childName).c_str(), childSize, false);
    func(ImGui::GetCurrentWindow(), ImGui::GetWindowDrawList());
    ImGui::EndChild();
    ImGui::End();
    ImGui::Render();
  }

  [[nodiscard]] float HandleScrollingDirect(float initialScrollY,
                                            const ImVec2& childSize = ImVec2(240.0f, 80.0f)) {
    float scrollTargetY = 0.0f;
    RunFrameWithChild("##scroll_host", childSize, [&](ImGuiWindow* window, ImDrawList*) {
      window->Scroll.y = initialScrollY;
      editor.scrollViewportHeight_ = childSize.y;
      editor.withinRender_ = true;
      editor.handleScrolling();
      editor.withinRender_ = false;
      scrollTargetY = window->ScrollTarget.y;
    });
    return scrollTargetY;
  }

  [[nodiscard]] float ScrollRangeIntoViewDirectInChild(const Coordinates& start,
                                                       const Coordinates& end, float initialScrollY,
                                                       const ImVec2& childSize = ImVec2(240.0f,
                                                                                        80.0f)) {
    float scrollTargetY = 0.0f;
    RunFrameWithChild("##scroll_range_host", childSize, [&](ImGuiWindow* window, ImDrawList*) {
      window->Scroll.y = initialScrollY;
      editor.scrollViewportHeight_ = childSize.y;
      editor.withinRender_ = true;
      editor.scrollCoordinatesRangeIntoView(start, end);
      editor.withinRender_ = false;
      scrollTargetY = window->ScrollTarget.y;
    });
    return scrollTargetY;
  }

  [[nodiscard]] float EnsureCursorVisibleDirectInChild(float initialScrollY,
                                                       const ImVec2& childSize = ImVec2(240.0f,
                                                                                        80.0f)) {
    float scrollTargetY = 0.0f;
    RunFrameWithChild("##ensure_cursor_host", childSize, [&](ImGuiWindow* window, ImDrawList*) {
      window->Scroll.y = initialScrollY;
      editor.scrollViewportHeight_ = childSize.y;
      editor.withinRender_ = true;
      editor.ensureCursorVisible();
      editor.withinRender_ = false;
      scrollTargetY = window->ScrollTarget.y;
    });
    return scrollTargetY;
  }

  [[nodiscard]] int RenderCursorDirectInChild(const ImVec2& lineStart,
                                              const ImVec2& childSize = ImVec2(240.0f, 80.0f)) {
    int addedVertices = 0;
    RunFrameWithChild("##cursor_host", childSize, [&](ImGuiWindow* window, ImDrawList* drawList) {
      ImGui::FocusWindow(window);
      const int before = drawList->VtxBuffer.Size;
      editor.textChanged_ = true;
      editor.renderCursor(lineStart, drawList);
      editor.textChanged_ = false;
      addedVertices = drawList->VtxBuffer.Size - before;
    });
    return addedVertices;
  }

  [[nodiscard]] float TextDistanceToLineStartDirect(const Coordinates& coordinates) {
    return editor.getTextDistanceToLineStart(coordinates);
  }

  [[nodiscard]] bool ScrollToCursorRequested() const { return editor.scrollToCursor_; }
  [[nodiscard]] bool ScrollSelectionIntoViewRequested() const {
    return editor.scrollSelectionIntoView_;
  }

  void RequestCursorScroll(bool selectionIntoView = false) {
    editor.scrollToCursor_ = true;
    editor.scrollSelectionIntoView_ = selectionIntoView;
  }

  void HandleScrollingOutsideRenderDirect() {
    editor.withinRender_ = false;
    editor.handleScrolling();
  }

  [[nodiscard]] float VisibleTextRegionHeightInChild(const ImVec2& childSize = ImVec2(240.0f,
                                                                                      80.0f)) {
    float height = 0.0f;
    RunFrameWithChild("##visible_region_height_host", childSize, [&](ImGuiWindow*, ImDrawList*) {
      editor.scrollViewportHeight_ = 0.0f;
      height = editor.visibleTextRegionHeight();
    });
    return height;
  }

  [[nodiscard]] ImVec2 FoldButtonCenterForLineStart(const ImVec2& lineStart) const {
    const float spaceSize =
        ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, -1.0f, " ").x;
    const float fontSize = ImGui::GetFontSize();
    const float startX = lineStart.x + editor.textStart_ - spaceSize * 2.0f + 4.0f;
    const float startY = lineStart.y + (fontSize - spaceSize) / 2.0f;
    const ImVec2 min(startX, startY + 2.0f);
    const ImVec2 max(min.x + spaceSize, min.y + spaceSize);
    return ImVec2((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
  }

  void RenderFoldMarkerDirect(int lineNo, const ImVec2& lineStart, const ImVec2& mousePos,
                              bool mouseDown) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(mousePos.x, mousePos.y);
    io.AddMouseButtonEvent(0, mouseDown);
    RunFrameWithChild("##fold_host", ImVec2(260.0f, 120.0f),
                      [&](ImGuiWindow* window, ImDrawList* drawList) {
                        window->Scroll.x = 0.0f;
                        editor.renderFoldMarkers(lineNo, lineStart, drawList);
                      });
  }

  [[nodiscard]] bool FoldState(int index) const { return editor.fold_[index]; }

  void OpenFunctionTooltipDirect(std::string_view declaration, const Coordinates& coords) {
    editor.openFunctionDeclarationTooltip(declaration, coords);
  }

  void HandleFunctionTooltipDirect(ImWchar character, const Coordinates& coords) {
    editor.handleFunctionTooltip(character, coords);
  }

  [[nodiscard]] bool FunctionTooltipOpen() const { return editor.functionDeclarationTooltip_; }

  [[nodiscard]] std::string FunctionTooltipDeclaration() const {
    return editor.functionDeclaration_;
  }

  [[nodiscard]] int WindowCountContaining(std::string_view text) const {
    const ImGuiContext* context = ImGui::GetCurrentContext();
    if (context == nullptr) {
      return 0;
    }

    int count = 0;
    for (ImGuiWindow* window : context->Windows) {
      if (std::string_view(window->Name).find(text) != std::string_view::npos) {
        ++count;
      }
    }
    return count;
  }

  ImGuiContext* imguiContext_ = nullptr;
  TextEditor editor;
};

}  // namespace donner::editor
