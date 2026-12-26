#include "donner/editor/tests/TextEditorTestFixture.h"

namespace donner::editor {

using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::Gt;
using ::testing::IsEmpty;

// ============================================================================
// COORDINATE SYSTEM & EDGE CASE TESTS
// ============================================================================

TEST_F(TextEditorTests, SetTextClearsBuffer) {
  editor.setText("Hello");
  editor.setText("World");
  EXPECT_EQ(editor.getText(), "World") << "setText should replace entire buffer";
}

TEST_F(TextEditorTests, EmptyBufferHasSingleLine) {
  TextEditor emptyEditor;
  EXPECT_EQ(emptyEditor.getText(), "") << "Empty editor should have no text";
}

TEST_F(TextEditorTests, GetTextReturnsExactBuffer) {
  std::string content = "Hello\nWorld\nTest";
  editor.setText(content);
  EXPECT_EQ(editor.getText(), content) << "getText should return exact buffer content";
}

TEST_F(TextEditorTests, SelectionNormalizedIfStartAfterEnd) {
  editor.setText("Hello world");
  // Pass the bounds in reverse order - `setSelection` should
  // normalize them so `start <= end` and the resulting selection
  // covers the same character range as if they'd been in order.
  editor.setSelection(Coordinates(0, 8), Coordinates(0, 2));
  // Half-open range [2, 8) over "Hello world" = "llo wo".
  EXPECT_EQ(editor.getSelectedText(), "llo wo") << "setSelection should normalize reversed ranges";
}

TEST_F(TextEditorTests, MultipleDeletesRemoveChars) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.delete_();
  editor.delete_();
  editor.delete_();
  EXPECT_EQ(editor.getText(), "He") << "Multiple deletes should remove multiple characters";
}

TEST_F(TextEditorTests, InsertAfterUndoDoesNotClearRedo) {
  editor.setText("A");
  // Drop the cursor at the end of "A" before inserting so the
  // following inserts append rather than prepending. `setText`
  // leaves the cursor at (0, 0).
  editor.setCursorPosition(Coordinates(0, 1));
  editor.insertText("B");
  editor.insertText("C");
  EXPECT_EQ(editor.getText(), "ABC");
  editor.undo();
  editor.undo();
  EXPECT_EQ(editor.getText(), "A");
  EXPECT_TRUE(editor.canRedo()) << "Should be able to redo after undo";
  // Now insert new text - this should clear redo
  editor.insertText("X");
  EXPECT_FALSE(editor.canRedo()) << "New edit should clear redo history";
}

// ============================================================================
// HOME/END TESTS
// ============================================================================

TEST_F(TextEditorTests, HomeOnSecondLineMovesToStartOfLine) {
  editor.setText("Line1\nLine2");
  editor.setCursorPosition(Coordinates(1, 3));
  editor.moveHome(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 0))
      << "moveHome should move to column 0 of current line";
}

TEST_F(TextEditorTests, EndOnFirstLineMovesToEndOfLine) {
  editor.setText("Line1\nLine2");
  editor.setCursorPosition(Coordinates(0, 1));
  editor.moveEnd(false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5))
      << "moveEnd should move to end of current line";
}

// ============================================================================
// SELECTION WITH MOVEMENT TESTS
// ============================================================================

TEST_F(TextEditorTests, ShiftHomeSelectsToLineStart) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 3));
  editor.moveHome(true);  // select=true
  EXPECT_EQ(editor.getSelectedText(), "Hel")
      << "Shift+Home should select from cursor to line start";
}

TEST_F(TextEditorTests, ShiftEndSelectsToLineEnd) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.moveEnd(true);  // select=true
  EXPECT_EQ(editor.getSelectedText(), "llo") << "Shift+End should select from cursor to line end";
}

TEST_F(TextEditorTests, ShiftUpSelectsMultipleLinesUp) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(2, 1));
  editor.moveUp(1, true);  // select=true
  EXPECT_TRUE(editor.hasSelection()) << "Shift+Up should create selection";
}

TEST_F(TextEditorTests, ShiftDownSelectsMultipleLinesDown) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(0, 1));
  editor.moveDown(1, true);  // select=true
  EXPECT_TRUE(editor.hasSelection()) << "Shift+Down should create selection";
}

TEST_F(TextEditorTests, ShiftCtrlEndSelectsToDocumentEnd) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.moveBottom(true);  // select=true to document end
  EXPECT_TRUE(editor.hasSelection()) << "Shift+Ctrl+End should create selection to document end";
}

TEST_F(TextEditorTests, ShiftCtrlHomeSelectsToDocumentStart) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(2, 2));
  editor.moveTop(true);  // select=true to document start
  EXPECT_TRUE(editor.hasSelection()) << "Shift+Ctrl+Home should create selection to document start";
}

TEST_F(TextEditorTests, MultiLineDeleteAcrossLines) {
  editor.setText("Line1\nLine2\nLine3");
  // Select cols 2..4 across lines 0..2 (half-open). That covers
  // "ne1\nLine2\nLine" - the trailing 4 chars on line 0, all of
  // line 1, and the leading 4 chars on line 2. Replacing it with
  // empty text should leave "Li" + "3" = "Li3".
  editor.setSelection(Coordinates(0, 2), Coordinates(2, 4));
  editor.insertText("");
  EXPECT_EQ(editor.getText(), "Li3") << "Replacing multi-line selection should join remaining text";
}

TEST_F(TextEditorTests, CopyMultipleLines) {
  editor.setText("Line1\nLine2\nLine3");
  editor.setSelection(Coordinates(0, 0), Coordinates(2, 5));
  editor.copy();
  const char* clipboard = ImGui::GetClipboardText();
  EXPECT_STREQ(clipboard, "Line1\nLine2\nLine3") << "copy should handle multi-line selections";
}

TEST_F(TextEditorTests, InsertMultipleCharactersInSequence) {
  editor.setText("");
  editor.insertText("H");
  editor.insertText("e");
  editor.insertText("l");
  editor.insertText("l");
  editor.insertText("o");
  EXPECT_EQ(editor.getText(), "Hello") << "Sequential character insertions should build word";
}

TEST_F(TextEditorTests, GetSelectedTextWithoutSelection) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 2));
  std::string selected = editor.getSelectedText();
  EXPECT_EQ(selected, "") << "getSelectedText without selection should return empty string";
}

TEST_F(TextEditorTests, MoveRightMultipleTimes) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 0));
  editor.moveRight(5, false, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5))
      << "moveRight(5) should move cursor 5 columns";
}

TEST_F(TextEditorTests, MoveLeftMultipleTimes) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 4));
  editor.moveLeft(3, false, false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 1))
      << "moveLeft(3) should move cursor 3 columns";
}

TEST_F(TextEditorTests, SelectionPreservesAfterMove) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  EXPECT_EQ(editor.getSelectedText(), "Hello");
  // Move cursor - selection should remain
  editor.moveRight(2, false, false);
  EXPECT_EQ(editor.getSelectedText(), "Hello")
      << "Selection should be preserved after non-selection move";
}

TEST_F(TextEditorTests, DeleteMultipleSelectionsSuccessively) {
  editor.setText("ABCDEFGH");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 2));
  editor.insertText("");  // Delete "AB"
  EXPECT_EQ(editor.getText(), "CDEFGH");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 2));
  editor.insertText("");  // Delete "CD"
  EXPECT_EQ(editor.getText(), "EFGH") << "Successive deletions should work correctly";
}

TEST_F(TextEditorTests, UndoMultipleOperations) {
  editor.setText("A");
  // Position cursor at end of "A" so the following inserts append
  // rather than prepending. (`setText` leaves the cursor at the
  // start of the buffer.)
  editor.setCursorPosition(Coordinates(0, 1));
  editor.insertText("B");
  editor.insertText("C");
  editor.insertText("D");
  EXPECT_EQ(editor.getText(), "ABCD");
  // Three insertText calls → three undo entries; `undo(4)` walks
  // them all and stops at the start of the undo buffer.
  editor.undo(4);
  EXPECT_EQ(editor.getText(), "A") << "undo(4) should revert to 'A'";
}

TEST_F(TextEditorTests, RedoAfterMultipleUndos) {
  editor.setText("X");
  editor.setCursorPosition(Coordinates(0, 1));
  editor.insertText("Y");
  editor.insertText("Z");
  editor.undo(2);
  EXPECT_EQ(editor.getText(), "X");
  editor.redo(1);
  EXPECT_EQ(editor.getText(), "XY") << "redo(1) should restore one operation";
}

TEST_F(TextEditorTests, SetSelectionOnMultipleLines) {
  editor.setText("AAA\nBBB\nCCC");
  editor.setSelection(Coordinates(0, 1), Coordinates(2, 2));
  std::string selected = editor.getSelectedText();
  EXPECT_EQ(selected, "AA\nBBB\nCC") << "setSelection should correctly span multiple lines";
}

TEST_F(TextEditorTests, CursorStaysInBoundsAfterDelete) {
  editor.setText("AB");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.delete_();
  // Cursor should remain at valid position (column 2 is at end of "AB")
  Coordinates pos = editor.getCursorPosition();
  EXPECT_LE(pos.column, 2) << "Cursor should stay in valid bounds after delete";
}

TEST_F(TextEditorTests, EmptyLineHandling) {
  editor.setText("A\n\nC");
  EXPECT_EQ(editor.getText(), "A\n\nC");
  editor.setCursorPosition(Coordinates(1, 0));
  editor.insertText("B");
  EXPECT_EQ(editor.getText(), "A\nB\nC") << "insertText on empty line should add character";
}

TEST_F(TextEditorTests, SelectWordAtLineEnd) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 4));
  editor.selectWordUnderCursor();
  // Should select "Hello" (the word containing position 4)
  EXPECT_EQ(editor.getSelectedText(), "Hello")
      << "selectWordUnderCursor at line end should select the word";
}

TEST_F(TextEditorTests, SelectAllOnMultilineDocument) {
  std::string content = "Line1\nLine2\nLine3";
  editor.setText(content);
  editor.selectAll();
  EXPECT_EQ(editor.getSelectedText(), content)
      << "selectAll should select entire multi-line document";
}

// ============================================================================
// KEYBOARD INPUT THROUGH THE FULL RENDER PATH
//
// These tests drive `handleKeyboardInputs()` / `executeAction()` /
// `handleCharacterInput()` by injecting ImGui key + character events and
// rendering a frame with keyboard handling enabled, mirroring how the live
// editor processes input. The `Shortcut::matches()` matcher requires a fresh
// up→down key transition, so each test releases keys via `ResetKeyboardState`
// before pressing them.
// ============================================================================

TEST_F(TextEditorTests, TypedCharacterFlowsThroughRenderIntoBuffer) {
  editor.setText("");
  editor.setCursorPosition(Coordinates(0, 0));

  RenderEditorFrameWithKeyboard(/*keys=*/{}, /*characters=*/"Hi");

  EXPECT_EQ(editor.getText(), "Hi")
      << "Characters from InputQueueCharacters should be inserted via the render path";
}

TEST_F(TextEditorTests, ArrowRightKeyMovesCursorThroughRenderPath) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 0));

  ResetKeyboardState({ImGuiKey_RightArrow});
  RenderEditorFrameWithKeyboard({ImGuiKey_RightArrow});

  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 1))
      << "RightArrow routed through handleKeyboardInputs should advance the cursor";
}

TEST_F(TextEditorTests, ShiftDownArrowSelectsThroughRenderPath) {
  // Note: `executeAction` only wires the vertical select shortcuts
  // (`SelectUp`/`SelectDown`); the horizontal `SelectLeft`/`SelectRight`
  // entries fall through to `default:` and are intentionally no-ops on the
  // keyboard path. Exercise the wired vertical case here.
  editor.setText("Line1\nLine2");
  editor.setCursorPosition(Coordinates(0, 2));

  ResetKeyboardState({ImGuiKey_DownArrow}, /*ctrl=*/false, /*shift=*/true);
  RenderEditorFrameWithKeyboard({ImGuiKey_DownArrow}, /*characters=*/"", /*ctrl=*/false,
                                /*shift=*/true);

  EXPECT_TRUE(editor.hasSelection()) << "Shift+Down should extend the selection";
  EXPECT_EQ(editor.getSelectedText(), "ne1\nLi");
}

TEST_F(TextEditorTests, EnterKeyInsertsNewlineThroughRenderPath) {
  // Drives the keyboard NewLine path through the full render loop with the default
  // smartIndent enabled. This previously crashed via a use-after-realloc in
  // TextEditorCore::handleNewLine (a Line& held across insertLine) - now fixed.
  editor.setText("  AB");                       // leading indent so smart indent runs
  editor.setCursorPosition(Coordinates(0, 4));  // end of "  AB"

  ResetKeyboardState({ImGuiKey_Enter});
  RenderEditorFrameWithKeyboard({ImGuiKey_Enter});

  EXPECT_EQ(editor.getText(), "  AB\n  ")
      << "Enter should split the line at the cursor and auto-indent the new line";
}

TEST_F(TextEditorTests, BackspaceKeyDeletesThroughRenderPath) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));

  ResetKeyboardState({ImGuiKey_Backspace});
  RenderEditorFrameWithKeyboard({ImGuiKey_Backspace});

  EXPECT_EQ(editor.getText(), "Hell") << "Backspace should delete the character before the cursor";
}

TEST_F(TextEditorTests, DeleteKeyDeletesForwardThroughRenderPath) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 0));

  ResetKeyboardState({ImGuiKey_Delete});
  RenderEditorFrameWithKeyboard({ImGuiKey_Delete});

  EXPECT_EQ(editor.getText(), "ello") << "Delete should remove the character at the cursor";
}

TEST_F(TextEditorTests, TabKeyInsertsTabCharacterThroughRenderPath) {
  editor.setText("");
  // setText runs indentation detection, so configure tab-vs-space behavior
  // afterwards. With hard tabs the Indent shortcut inserts a single '\t'.
  editor.setInsertSpaces(false);
  editor.setCursorPosition(Coordinates(0, 0));

  ResetKeyboardState({ImGuiKey_Tab});
  RenderEditorFrameWithKeyboard({ImGuiKey_Tab});

  EXPECT_EQ(editor.getText(), "\t")
      << "Tab with no selection and hard tabs should insert a tab character";
}

TEST_F(TextEditorTests, TabKeyInsertsSpacesWhenSoftTabsThroughRenderPath) {
  editor.setText("");
  editor.setInsertSpaces(true);
  editor.setTabSize(4);
  editor.setCursorPosition(Coordinates(0, 0));

  ResetKeyboardState({ImGuiKey_Tab});
  RenderEditorFrameWithKeyboard({ImGuiKey_Tab});

  EXPECT_EQ(editor.getText(), "    ")
      << "Tab with no selection and soft tabs should insert tab-sized spaces";
}

TEST_F(TextEditorTests, CtrlAUndoRedoThroughRenderPath) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 0));

  ResetKeyboardState({ImGuiKey_A}, /*ctrl=*/true);
  RenderEditorFrameWithKeyboard({ImGuiKey_A}, /*characters=*/"", /*ctrl=*/true);

  EXPECT_EQ(editor.getSelectedText(), "Hello world")
      << "Ctrl+A through the render path should select all";
}

TEST_F(TextEditorTests, CtrlCAndCtrlVRoundTripThroughRenderPath) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 5));
  editor.setCursorPosition(Coordinates(0, 5));

  ResetKeyboardState({ImGuiKey_C}, /*ctrl=*/true);
  RenderEditorFrameWithKeyboard({ImGuiKey_C}, /*characters=*/"", /*ctrl=*/true);
  EXPECT_STREQ(ImGui::GetClipboardText(), "Hello")
      << "Ctrl+C through the render path should copy the selection";

  editor.setSelection(Coordinates(0, 0), Coordinates(0, 0));
  editor.setCursorPosition(Coordinates(0, 11));
  ResetKeyboardState({ImGuiKey_V}, /*ctrl=*/true);
  RenderEditorFrameWithKeyboard({ImGuiKey_V}, /*characters=*/"", /*ctrl=*/true);
  EXPECT_EQ(editor.getText(), "Hello worldHello")
      << "Ctrl+V through the render path should paste at the cursor";
}

TEST_F(TextEditorTests, CtrlXCutsSelectionThroughRenderPath) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 6));
  editor.setCursorPosition(Coordinates(0, 6));

  ResetKeyboardState({ImGuiKey_X}, /*ctrl=*/true);
  RenderEditorFrameWithKeyboard({ImGuiKey_X}, /*characters=*/"", /*ctrl=*/true);

  EXPECT_EQ(editor.getText(), "world") << "Ctrl+X through the render path should cut the selection";
}

TEST_F(TextEditorTests, CtrlZUndoThroughRenderPath) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  EnterCharacter('!');
  ASSERT_EQ(editor.getText(), "Hello!");

  ResetKeyboardState({ImGuiKey_Z}, /*ctrl=*/true);
  RenderEditorFrameWithKeyboard({ImGuiKey_Z}, /*characters=*/"", /*ctrl=*/true);

  EXPECT_EQ(editor.getText(), "Hello") << "Ctrl+Z through the render path should undo";
}

TEST_F(TextEditorTests, HeldCtrlVAcrossLongFramePastesOnce) {
  editor.setText("");
  ImGui::SetClipboardText("XYZ");

  PressAndHoldAcrossLongFrame(ImGuiKey_V, /*ctrl=*/true);

  EXPECT_EQ(editor.getText(), "XYZ");
}

TEST_F(TextEditorTests, HeldReboundPasteAcrossLongFramePastesOnce) {
  // The once-per-press policy belongs to the paste action, not to Ctrl+V.
  editor.setShortcut(TextEditor::ShortcutId::Paste, Shortcut(ImGuiKey_B, ShortcutModifier::Ctrl));
  editor.setText("");
  ImGui::SetClipboardText("XYZ");

  PressAndHoldAcrossLongFrame(ImGuiKey_B, /*ctrl=*/true);

  EXPECT_EQ(editor.getText(), "XYZ");
}

// A repeated cut finds an empty selection and does nothing, so this case guards the single cut
// rather than reproducing the repeat.
TEST_F(TextEditorTests, HeldCtrlXAcrossLongFrameCutsOnce) {
  editor.setText("Hello world");
  editor.setSelection(Coordinates(0, 0), Coordinates(0, 6));
  editor.setCursorPosition(Coordinates(0, 6));
  ImGui::SetClipboardText("");

  PressAndHoldAcrossLongFrame(ImGuiKey_X, /*ctrl=*/true);

  EXPECT_EQ(editor.getText(), "world");
  EXPECT_STREQ(ImGui::GetClipboardText(), "Hello ");
}

TEST_F(TextEditorTests, HeldCtrlZAcrossLongFrameUndoesOnce) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  EnterCharacter('!');
  EnterCharacter('?');
  ASSERT_EQ(editor.getText(), "Hello!?");

  PressAndHoldAcrossLongFrame(ImGuiKey_Z, /*ctrl=*/true);

  EXPECT_EQ(editor.getText(), "Hello!");
}

TEST_F(TextEditorTests, HeldCtrlYAcrossLongFrameRedoesOnce) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  EnterCharacter('!');
  EnterCharacter('?');
  editor.undo();
  editor.undo();
  ASSERT_EQ(editor.getText(), "Hello");

  PressAndHoldAcrossLongFrame(ImGuiKey_Y, /*ctrl=*/true);

  EXPECT_EQ(editor.getText(), "Hello!");
}

// Cmd+Shift+Z is the Edit menu's advertised Redo chord (ImGui reports Cmd as Ctrl on macOS), so
// it must redo in the source pane as well as on the canvas. Ctrl+Y stays as an alias.
TEST_F(TextEditorTests, CtrlShiftZRedoesThroughRenderPath) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  EnterCharacter('!');
  editor.undo();
  ASSERT_EQ(editor.getText(), "Hello");

  ResetKeyboardState({ImGuiKey_Z}, /*ctrl=*/true, /*shift=*/true);
  RenderEditorFrameWithKeyboard({ImGuiKey_Z}, /*characters=*/"", /*ctrl=*/true, /*shift=*/true);

  EXPECT_EQ(editor.getText(), "Hello!") << "Ctrl+Shift+Z through the render path should redo";
}

TEST_F(TextEditorTests, HeldCtrlShiftZAcrossLongFrameRedoesOnce) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  EnterCharacter('!');
  EnterCharacter('?');
  editor.undo();
  editor.undo();
  ASSERT_EQ(editor.getText(), "Hello");

  PressAndHoldAcrossLongFrame(ImGuiKey_Z, /*ctrl=*/true, /*shift=*/true);

  EXPECT_EQ(editor.getText(), "Hello!");
}

TEST_F(TextEditorTests, CtrlShiftZWithNothingToRedoKeepsText) {
  editor.setText("Hello");
  editor.setCursorPosition(Coordinates(0, 5));
  EnterCharacter('!');
  ASSERT_EQ(editor.getText(), "Hello!");

  ResetKeyboardState({ImGuiKey_Z}, /*ctrl=*/true, /*shift=*/true);
  RenderEditorFrameWithKeyboard({ImGuiKey_Z}, /*characters=*/"", /*ctrl=*/true, /*shift=*/true);

  EXPECT_EQ(editor.getText(), "Hello!") << "Ctrl+Shift+Z must not undo";
}

TEST_F(TextEditorTests, HeldRightArrowAcrossLongFrameKeepsRepeating) {
  editor.setText("abcdef");
  editor.setCursorPosition(Coordinates(0, 0));

  PressAndHoldAcrossLongFrame(ImGuiKey_RightArrow, /*ctrl=*/false);

  // The press moves one column and the held long frame repeats once more.
  EXPECT_THAT(editor.getCursorPosition(),
              ::testing::AllOf(::testing::Field("line", &Coordinates::line, 0),
                               ::testing::Field("column", &Coordinates::column, 2)));
}

TEST_F(TextEditorTests, HeldBackspaceAcrossLongFrameKeepsRepeating) {
  editor.setText("abcdef");
  editor.setCursorPosition(Coordinates(0, 6));

  PressAndHoldAcrossLongFrame(ImGuiKey_Backspace, /*ctrl=*/false);

  // Deleting one character at a time repeats like typing does: the press and one repeat.
  EXPECT_EQ(editor.getText(), "abcd");
}

TEST_F(TextEditorTests, HeldShiftRightAcrossLongFrameKeepsExtendingSelection) {
  editor.setText("abcdef");
  editor.setCursorPosition(Coordinates(0, 0));

  PressAndHoldAcrossLongFrame(ImGuiKey_RightArrow, /*ctrl=*/false, /*shift=*/true);

  EXPECT_EQ(editor.getSelectedText(), "ab");
}

TEST_F(TextEditorTests, HeldOptionRightAcrossLongFrameKeepsMovingByWord) {
  editor.setText("one two three");
  editor.setCursorPosition(Coordinates(0, 0));

  PressAndHoldAcrossLongFrame(ImGuiKey_RightArrow, /*ctrl=*/false, /*shift=*/false, /*alt=*/true);

  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 7));
}

// ============================================================================
// SOURCE NAVIGATION KEYS
//
// macOS text-editing conventions: Home/End and Command+Left/Right move to the line start and end,
// Option+Left/Right move by word, Command+Up/Down move to the document start and end, and Shift
// extends the selection for each of them.
// ============================================================================

constexpr std::string_view kNavigationText = "<svg>\n  <ellipse id=\"e\"/>\n</svg>";

struct NavigationKeyCase {
  std::string_view name;
  ImGuiKey key;
  bool command = false;
  bool shift = false;
  bool option = false;
  Coordinates expectedCursor;
  std::string_view expectedSelection;
};

TEST_F(TextEditorTests, NavigationKeysMoveAndExtendFromInsideAWord) {
  // Every case starts with the caret inside `<el|lipse`.
  const NavigationKeyCase cases[] = {
      {"Home", ImGuiKey_Home, false, false, false, Coordinates(1, 0), ""},
      {"End", ImGuiKey_End, false, false, false, Coordinates(1, 19), ""},
      {"Shift+Home", ImGuiKey_Home, false, true, false, Coordinates(1, 0), "  <el"},
      {"Shift+End", ImGuiKey_End, false, true, false, Coordinates(1, 19), "lipse id=\"e\"/>"},
      {"Shift+Left", ImGuiKey_LeftArrow, false, true, false, Coordinates(1, 4), "l"},
      {"Shift+Right", ImGuiKey_RightArrow, false, true, false, Coordinates(1, 6), "l"},
      {"Option+Left", ImGuiKey_LeftArrow, false, false, true, Coordinates(1, 3), ""},
      {"Option+Right", ImGuiKey_RightArrow, false, false, true, Coordinates(1, 10), ""},
      {"Option+Shift+Left", ImGuiKey_LeftArrow, false, true, true, Coordinates(1, 3), "el"},
      {"Option+Shift+Right", ImGuiKey_RightArrow, false, true, true, Coordinates(1, 10), "lipse"},
      {"Command+Left", ImGuiKey_LeftArrow, true, false, false, Coordinates(1, 0), ""},
      {"Command+Right", ImGuiKey_RightArrow, true, false, false, Coordinates(1, 19), ""},
      {"Command+Shift+Left", ImGuiKey_LeftArrow, true, true, false, Coordinates(1, 0), "  <el"},
      {"Command+Shift+Right", ImGuiKey_RightArrow, true, true, false, Coordinates(1, 19),
       "lipse id=\"e\"/>"},
      {"Command+Up", ImGuiKey_UpArrow, true, false, false, Coordinates(0, 0), ""},
      {"Command+Down", ImGuiKey_DownArrow, true, false, false, Coordinates(2, 6), ""},
      {"Command+Shift+Up", ImGuiKey_UpArrow, true, true, false, Coordinates(0, 0), "<svg>\n  <el"},
      {"Command+Shift+Down", ImGuiKey_DownArrow, true, true, false, Coordinates(2, 6),
       "lipse id=\"e\"/>\n</svg>"},
      {"Command+Home", ImGuiKey_Home, true, false, false, Coordinates(0, 0), ""},
      {"Command+End", ImGuiKey_End, true, false, false, Coordinates(2, 6), ""},
      {"Page Down", ImGuiKey_PageDown, false, false, false, Coordinates(2, 5), ""},
      {"Shift+Page Up", ImGuiKey_PageUp, false, true, false, Coordinates(0, 5), "\n  <el"},
  };

  for (const NavigationKeyCase& navigation : cases) {
    SCOPED_TRACE(navigation.name);
    editor.setText(kNavigationText);
    editor.setCursorPosition(Coordinates(1, 5));
    editor.clearSelection();

    PressKey(navigation.key, navigation.command, navigation.shift, navigation.option);

    EXPECT_EQ(editor.getCursorPosition(), navigation.expectedCursor);
    EXPECT_EQ(editor.getSelectedText(), navigation.expectedSelection);
    EXPECT_EQ(editor.getText(), kNavigationText);
  }
}

// Page Down and Page Up move by the visible page, not a single line.
TEST_F(TextEditorTests, PageKeysMoveByTheVisiblePage) {
  std::string text;
  for (int line = 0; line < 60; ++line) {
    text += "line\n";
  }
  editor.setText(text);
  editor.setCursorPosition(Coordinates(0, 0));

  PressKey(ImGuiKey_PageDown);
  const int pageLine = editor.getCursorPosition().line;
  EXPECT_THAT(pageLine, ::testing::AllOf(::testing::Gt(1), ::testing::Lt(60)));

  PressKey(ImGuiKey_PageDown, /*command=*/false, /*shift=*/true);
  EXPECT_EQ(editor.getCursorPosition().line, std::min(2 * pageLine, 60));
  PressKey(ImGuiKey_PageUp);
  EXPECT_EQ(editor.getCursorPosition().line, std::min(2 * pageLine, 60) - pageLine);
}

// With soft wrapping, a page is a page of visual rows: Page Down moves within a long wrapped line
// instead of skipping whole source lines.
TEST_F(TextEditorTests, PageKeysMoveByVisualRowsWhenWrapped) {
  std::string longLine;
  for (int word = 0; word < 400; ++word) {
    longLine += "word ";
  }
  editor.setWordWrapEnabled(true);
  editor.setText(longLine + "\nlast");
  editor.setCursorPosition(Coordinates(0, 0));

  PressKey(ImGuiKey_PageDown);
  const Coordinates afterDown = editor.getCursorPosition();
  EXPECT_EQ(afterDown.line, 0);
  EXPECT_THAT(afterDown.column, ::testing::AllOf(::testing::Gt(0), ::testing::Lt(2000)));

  PressKey(ImGuiKey_PageUp, /*command=*/false, /*shift=*/true);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0));
  EXPECT_EQ(editor.getSelectedText(), longLine.substr(0, afterDown.column));
}

// A line with no spaces wraps inside the word, where a row starts at the previous row's last
// column; Page Down must still land on the new row.
TEST_F(TextEditorTests, PageKeysMoveByVisualRowsWhenWrappedInsideAWord) {
  const std::string longWord(2000, 'x');
  editor.setWordWrapEnabled(true);
  editor.setText(longWord + "\nlast");
  editor.setCursorPosition(Coordinates(0, 0));

  PressKey(ImGuiKey_PageDown);
  const Coordinates afterDown = editor.getCursorPosition();
  EXPECT_EQ(afterDown.line, 0);
  EXPECT_THAT(afterDown.column, ::testing::AllOf(::testing::Gt(0), ::testing::Lt(2000)));

  PressKey(ImGuiKey_PageDown);
  EXPECT_THAT(editor.getCursorPosition().column, ::testing::Gt(afterDown.column));
}

// The reported sequence: each navigation key is followed by a typed digit, which must land where
// the key moved the caret.
TEST_F(TextEditorTests, TypingAfterNavigationKeysLandsAtTheNewCaret) {
  editor.setText("<svg>\n  <ellipse id=\"e\"/>\n  <rect/>\n</svg>");
  editor.setCursorPosition(Coordinates(1, 5));

  PressKey(ImGuiKey_Home);
  TypeText("1");
  for (int i = 0; i < 3; ++i) {
    PressKey(ImGuiKey_RightArrow, /*command=*/false, /*shift=*/true);
  }
  TypeText("2");
  PressKey(ImGuiKey_RightArrow, /*command=*/false, /*shift=*/false, /*option=*/true);
  TypeText("3");
  PressKey(ImGuiKey_RightArrow, /*command=*/true);
  TypeText("4");
  PressKey(ImGuiKey_DownArrow);
  TypeText("5");

  EXPECT_EQ(editor.getText(), "<svg>\n12ellipse3 id=\"e\"/>4\n  <rect/>5\n</svg>");
}

// With macOS behaviors enabled, ImGui reports the Command key as `io.KeyCtrl`; this drives the key
// the way a Mac keyboard delivers it rather than through the remapped modifier.
TEST_F(TextEditorTests, MacCommandKeyMovesToLineEnd) {
  ImGuiIO& io = ImGui::GetIO();
  io.ConfigMacOSXBehaviors = true;
  editor.setText(kNavigationText);
  editor.setCursorPosition(Coordinates(1, 5));
  ResetKeyboardState({ImGuiKey_RightArrow});

  io.AddKeyEvent(ImGuiMod_Super, true);
  RenderEditorFrameWithKeyboard({ImGuiKey_RightArrow});
  io.AddKeyEvent(ImGuiMod_Super, false);
  ResetKeyboardState({ImGuiKey_RightArrow});

  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 19));
  EXPECT_EQ(editor.getText(), kNavigationText);
}

// ============================================================================
// RENDER-PATH OPTION TOGGLES
//
// Each test flips a render-affecting option and renders a frame, exercising
// the corresponding draw branch (whitespace dots/arrows, line numbers,
// scrollbar markers, error markers, fold markers, the non-wrapped renderLine
// path, custom palettes) without a GPU backend.
// ============================================================================

TEST_F(TextEditorTests, ShowWhitespacesRendersWithoutCrash) {
  editor.setShowWhitespaces(true);
  EXPECT_TRUE(editor.isShowingWhitespaces());
  editor.setText("a\tb c\n  indented");

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  EXPECT_GT(VisualLineCount(), 0) << "Whitespace rendering should produce visual rows";
}

TEST_F(TextEditorTests, LineNumbersDisabledStillRenders) {
  editor.setShowLineNumbers(false);
  editor.setText("Line1\nLine2\nLine3");

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  EXPECT_EQ(editor.getTextStart(), 3.0f)
      << "getTextStart should report the no-line-number offset when disabled";
}

TEST_F(TextEditorTests, LineNumbersEnabledRenders) {
  editor.setShowLineNumbers(true);
  editor.setText("Line1\nLine2\nLine3");

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  EXPECT_EQ(editor.getTextStart(), 7.0f)
      << "getTextStart should report the line-number offset when enabled";
}

TEST_F(TextEditorTests, NonWrappedRenderPathDrawsLines) {
  editor.setWordWrapEnabled(false);
  EXPECT_FALSE(editor.wordWrapEnabled());
  editor.setText("Line1\nLine2\nLine3");
  editor.setCursorPosition(Coordinates(1, 0));

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  // With wrapping off the visual layout mirrors logical lines one-for-one.
  EXPECT_THAT(VisualLineLogicalLines(), ElementsAre(0, 1, 2));
}

TEST_F(TextEditorTests, ScrollbarMarkersRenderWithChangesAndErrors) {
  editor.setScrollbarMarkers(true);
  std::ostringstream source;
  for (int i = 0; i < 80; ++i) {
    source << "line" << i << "\n";
  }
  editor.setText(source.str());
  editor.setErrorMarkers(ErrorMarkers{{3, "boom"}, {10, "kaboom"}});
  editor.setCursorPosition(Coordinates(20, 0));
  // Produce a change-tracking entry so renderScrollbarChanges has work.
  EnterCharacter('x');

  RenderEditorFrame(ImVec2(240.0f, 120.0f));
  RenderEditorFrame(ImVec2(240.0f, 120.0f));

  EXPECT_GT(VisualLineCount(), 0) << "Scrollbar marker rendering should not disturb layout";
}

TEST_F(TextEditorTests, ErrorMarkersRenderLineBackground) {
  editor.setText("first\nsecond\nthird");
  editor.setErrorMarkers(ErrorMarkers{{2, "syntax error"}});
  editor.setCursorPosition(Coordinates(1, 0));

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  EXPECT_GT(VisualLineCount(), 0);
}

TEST_F(TextEditorTests, SourceDiagnosticsPreferNarrowestRangeAtByteOffset) {
  editor.setText("abcdef");
  ASSERT_TRUE(editor.setSourceDiagnostics({
      SourceDiagnostic{.id = 1, .range = {1, 5}, .message = "wide"},
      SourceDiagnostic{.id = 2, .range = {2, 4}, .message = "narrow"},
  }));

  EXPECT_EQ(editor.sourceDiagnosticAtByteOffset(3), 2u);
  EXPECT_EQ(editor.sourceDiagnosticAtByteOffset(5), std::nullopt);
}

TEST_F(TextEditorTests, SourceDiagnosticsTrackSourceEditsAndValidateActiveId) {
  editor.setText("abcdef");
  ASSERT_TRUE(editor.setSourceDiagnostics({
      SourceDiagnostic{.id = 7, .range = {2, 4}, .line = 1, .column = 2, .message = "issue"},
  }));
  EXPECT_TRUE(editor.setActiveSourceDiagnosticId(7));
  EXPECT_EQ(editor.activeSourceDiagnosticId(), 7u);

  editor.setCursorPosition(Coordinates(0, 0));
  editor.insertText("XX");

  ASSERT_EQ(editor.sourceDiagnostics().size(), 1u);
  EXPECT_EQ(editor.sourceDiagnostics().front().range, (SourceByteRange{4, 6}));
  EXPECT_EQ(editor.sourceDiagnostics().front().column, 4u);
  EXPECT_EQ(editor.sourceDiagnostics().front().endLine, 1u);
  EXPECT_EQ(editor.sourceDiagnostics().front().endColumn, 6u);
  EXPECT_FALSE(editor.setActiveSourceDiagnosticId(99));
  EXPECT_EQ(editor.activeSourceDiagnosticId(), std::nullopt);
}

TEST_F(TextEditorTests, SourceDiagnosticsTrackExternalSourceEdits) {
  editor.setText("abcdef");
  ASSERT_TRUE(editor.setSourceDiagnostics({
      SourceDiagnostic{.id = 7, .range = {2, 4}, .line = 1, .column = 2, .message = "issue"},
  }));
  EXPECT_TRUE(editor.setActiveSourceDiagnosticId(7));

  // External edit inserts "XX" at offset 0, shifting diagnostic by 2 (issue #1205).
  editor.applyExternalSourceEdit(0, 0, "XX");

  ASSERT_EQ(editor.sourceDiagnostics().size(), 1u);
  EXPECT_EQ(editor.sourceDiagnostics().front().range, (SourceByteRange{4, 6}));
  EXPECT_EQ(editor.sourceDiagnostics().front().line, 1u);
  EXPECT_EQ(editor.sourceDiagnostics().front().column, 4u);
  EXPECT_EQ(editor.sourceDiagnostics().front().endLine, 1u);
  EXPECT_EQ(editor.sourceDiagnostics().front().endColumn, 6u);
  EXPECT_EQ(editor.activeSourceDiagnosticId(), 7u);

  // External edit that overlaps diagnostic range invalidates it.
  editor.applyExternalSourceEdit(3, 3, "");

  EXPECT_TRUE(editor.sourceDiagnostics().empty());
  EXPECT_EQ(editor.activeSourceDiagnosticId(), std::nullopt);
}

TEST_F(TextEditorTests, SourceDiagnosticsTrackExternalEditsAcrossEarlierSpan) {
  // Reproduce acceptance: diagnostic after an earlier changed span.
  editor.setText("<svg><g><rect/></g></svg>");
  // Place diagnostic on "rect" (offset around 8).
  const std::size_t rectOffset = editor.getText().find("rect");
  ASSERT_NE(rectOffset, std::string::npos);
  ASSERT_TRUE(editor.setSourceDiagnostics({
      SourceDiagnostic{.id = 9,
                       .range = {rectOffset, rectOffset + 4},
                       .line = 1,
                       .column = rectOffset,
                       .message = "error rect"},
  }));
  EXPECT_TRUE(editor.setActiveSourceDiagnosticId(9));

  // External edit inserts attribute earlier, changing earlier span.
  editor.applyExternalSourceEdit(5, 0, " data-x=\"1\"");

  ASSERT_EQ(editor.sourceDiagnostics().size(), 1u);
  const std::size_t expectedOffset = rectOffset + std::string_view(" data-x=\"1\"").size();
  EXPECT_EQ(editor.sourceDiagnostics().front().range.start, expectedOffset);
  EXPECT_EQ(editor.activeSourceDiagnosticId(), 9u);
  // Navigating to diagnostic should land at remapped offset.
  EXPECT_EQ(editor.sourceDiagnosticAtByteOffset(expectedOffset + 1), 9u);
}

TEST_F(TextEditorTests, HoveringErrorMarkerRendersTooltip) {
  editor.setText("first\nsecond\nthird");
  editor.setErrorMarkers(ErrorMarkers{{2, "syntax error"}});
  editor.setCursorPosition(Coordinates(0, 0));

  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  const ImVec2 errorLinePoint =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/1, /*visualColumnOffset=*/1);

  RenderEditorFrameWithMouse(errorLinePoint, /*mouseDown=*/false, ImVec2(300.0f, 180.0f));

  EXPECT_GT(WindowCountContaining("##Tooltip"), 0);
}

TEST_F(TextEditorTests, ErrorMarkerRendererSkipsLinesWithoutMarkers) {
  editor.setText("first\nsecond");
  editor.setErrorMarkers(ErrorMarkers{{2, "syntax error"}});

  const int addedVertices =
      RenderErrorMarkersDirect(/*lineNo=*/0, ImVec2(20.0f, 20.0f), ImVec2(180.0f, 38.0f));

  EXPECT_EQ(addedVertices, 0);
}

TEST_F(TextEditorTests, ErrorMarkerRendererShowsTooltipWhenHovered) {
  editor.setText("first\nsecond");
  editor.setErrorMarkers(ErrorMarkers{{1, "syntax error"}});

  (void)RenderErrorMarkersDirect(/*lineNo=*/0, ImVec2(20.0f, 20.0f), ImVec2(180.0f, 38.0f),
                                 ImVec2(60.0f, 28.0f));

  EXPECT_GT(WindowCountContaining("##Tooltip"), 0);
}

TEST_F(TextEditorTests, HighlightedLinesRender) {
  editor.setWordWrapEnabled(false);
  editor.setText("one\ntwo\nthree");
  editor.setHighlightedLines({1});

  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  EXPECT_GT(VisualLineCount(), 0);

  editor.clearHighlightedLines();
  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  EXPECT_GT(VisualLineCount(), 0);
}

TEST_F(TextEditorTests, FoldMarkersRenderForBracedBlock) {
  editor.setWordWrapEnabled(false);
  editor.setFoldEnabled(true);
  editor.setText("{\n  child\n}\ntrailing");

  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  EXPECT_GT(VisualLineCount(), 0) << "Folded-document rendering should not disturb layout";
}

TEST_F(TextEditorTests, DirectFoldMarkerRenderingTogglesFoldAndDrawsConnections) {
  editor.setWordWrapEnabled(false);
  editor.setFoldEnabled(true);
  editor.setText("{\n  {\n  }\n}\n");
  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  ConfigureFoldState({Coordinates(0, 0), Coordinates(1, 2)}, {Coordinates(3, 0), Coordinates(2, 2)},
                     {false, false}, {0, 1});

  const ImVec2 lineStart(24.0f, 28.0f);
  const ImVec2 foldCenter = FoldButtonCenterForLineStart(lineStart);
  RenderFoldMarkerDirect(/*lineNo=*/0, lineStart, foldCenter, /*mouseDown=*/false);
  RenderFoldMarkerDirect(/*lineNo=*/0, lineStart, foldCenter, /*mouseDown=*/true);

  EXPECT_TRUE(FoldState(0));

  RenderFoldMarkerDirect(/*lineNo=*/0, lineStart, foldCenter, /*mouseDown=*/false);
  const ImVec2 offscreenMouse(700.0f, 500.0f);
  RenderFoldMarkerDirect(/*lineNo=*/1, ImVec2(lineStart.x, lineStart.y + CharacterAdvanceY()),
                         offscreenMouse, /*mouseDown=*/false);
  RenderFoldMarkerDirect(/*lineNo=*/2,
                         ImVec2(lineStart.x, lineStart.y + 2.0f * CharacterAdvanceY()),
                         offscreenMouse, /*mouseDown=*/false);
  RenderFoldMarkerDirect(/*lineNo=*/3,
                         ImVec2(lineStart.x, lineStart.y + 3.0f * CharacterAdvanceY()),
                         offscreenMouse, /*mouseDown=*/false);
}

TEST_F(TextEditorTests, DarkPaletteUsesGraphiteDesignLanguage) {
  const TextEditor::Palette& palette = TextEditor::getDarkPalette();
  EXPECT_EQ(palette[static_cast<int>(ColorIndex::Background)], 0xff191615u);
  EXPECT_EQ(palette[static_cast<int>(ColorIndex::Keyword)], 0xff9399ffu);
  EXPECT_EQ(palette[static_cast<int>(ColorIndex::String)], 0xffa5dda8u);
  EXPECT_EQ(palette[static_cast<int>(ColorIndex::ErrorMessage)], 0xff6a61f0u);
  EXPECT_NE(palette[static_cast<int>(ColorIndex::Default)],
            palette[static_cast<int>(ColorIndex::Comment)]);
}

TEST_F(TextEditorTests, CustomPaletteIsAppliedThroughRender) {
  TextEditor::Palette palette = TextEditor::getDarkPalette();
  palette[static_cast<int>(ColorIndex::Background)] = 0xff123456;
  editor.setPalette(palette);
  editor.setText("colored");

  RenderEditorFrame(ImVec2(300.0f, 180.0f));

  EXPECT_EQ(editor.getPalette()[static_cast<int>(ColorIndex::Background)], 0xff123456u);
}

TEST_F(TextEditorTests, ColorizerDisabledRenders) {
  editor.setColorizerEnabled(false);
  EXPECT_FALSE(editor.isColorizerEnabled());
  editor.setText("<rect x=\"10\"/>");

  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  EXPECT_GT(VisualLineCount(), 0);

  editor.setColorizerEnabled(true);
  EXPECT_TRUE(editor.isColorizerEnabled());
  RenderEditorFrame(ImVec2(300.0f, 180.0f));
  EXPECT_GT(VisualLineCount(), 0);
}

// ============================================================================
// FIND / REPLACE
// ============================================================================

TEST_F(TextEditorTests, ProcessFindSelectsMatchAndMovesCursor) {
  editor.setText("alpha beta gamma beta");
  editor.setCursorPosition(Coordinates(0, 0));

  // `findNext=true` skips the `ImGui::SetKeyboardFocusHere` call, which can
  // only run inside an active ImGui frame; the located selection/cursor is the
  // same as the initial-find path.
  editor.processFind("beta", /*findNext=*/true);

  EXPECT_EQ(editor.getSelectedText(), "beta") << "processFind should select the first match";
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 10))
      << "processFind should move the cursor to the end of the match";
}

TEST_F(TextEditorTests, ProcessFindMapsBothUtf8ByteOffsetsToVisualColumns) {
  editor.setText("é\tAß\n\tBeta. é\tAß\n\tBeta.");
  editor.setCursorPosition(Coordinates(0, 0));
  for (int expectedLine : {1, 2, 1}) {
    editor.processFind("aß\n\tbeta", true);
    EXPECT_EQ(editor.getSelectedText(), "Aß\n\tBeta");
    EXPECT_EQ(editor.getCursorPosition().line, expectedLine);
  }
}

TEST_F(TextEditorTests, ProcessFindRefreshesAfterEditsUndoAndDocumentReplacement) {
  editor.setText("first");
  editor.processFind("FIRST", true);
  editor.insertText("second");
  editor.setCursorPosition(Coordinates(0, 0));
  editor.processFind("SECOND", true);
  EXPECT_EQ(editor.getSelectedText(), "second");
  editor.undo();
  editor.setCursorPosition(Coordinates(0, 0));
  editor.processFind("FIRST", true);
  EXPECT_EQ(editor.getSelectedText(), "first");
  editor.setText("third");
  editor.processFind("THIRD", true);
  EXPECT_EQ(editor.getSelectedText(), "third");
}

TEST_F(TextEditorTests, ProcessFindInitialOutsideFrameDoesNotCrash) {
  editor.setText("alpha beta gamma beta");
  editor.setCursorPosition(Coordinates(0, 0));

  // Regression: the initial-find path (findNext=false) called
  // `ImGui::SetKeyboardFocusHere(-1)` unconditionally. Outside an active ImGui
  // frame (the fixture has a context but has not called NewFrame) that
  // dereferences a null current window and segfaults. The find/select logic
  // must still run; only the focus side-effect is frame-scoped.
  editor.processFind("beta", /*findNext=*/false);

  EXPECT_EQ(editor.getSelectedText(), "beta");
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 10));
}

TEST_F(TextEditorTests, ProcessFindInitialInsideFrameRestoresKeyboardFocusSafely) {
  editor.setText("alpha beta gamma beta");
  editor.setCursorPosition(Coordinates(0, 0));

  ImGui::NewFrame();
  ImGui::Begin("ProcessFindFocusWindow");
  editor.processFind("beta", /*findNext=*/false);
  ImGui::End();
  ImGui::Render();

  EXPECT_EQ(editor.getSelectedText(), "beta");
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 10));
}

TEST_F(TextEditorTests, ProcessFindNextAdvancesPastCurrentMatch) {
  editor.setText("beta and beta again");
  editor.setCursorPosition(Coordinates(0, 5));

  editor.processFind("beta", /*findNext=*/true);

  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 13))
      << "find-next should locate the match after the cursor";
}

TEST_F(TextEditorTests, ProcessFindWrapsAroundWhenNoMatchAhead) {
  editor.setText("target trailing");
  editor.setCursorPosition(Coordinates(0, 10));

  editor.processFind("target", /*findNext=*/true);

  EXPECT_EQ(editor.getSelectedText(), "target")
      << "processFind should wrap to the document start when nothing matches ahead";
}

TEST_F(TextEditorTests, ProcessReplaceAllReplacesEveryOccurrence) {
  editor.setText("red red red");

  editor.processReplace("red", "blue", /*replaceAll=*/true);

  EXPECT_EQ(editor.getText(), "blue blue blue")
      << "replaceAll should replace every occurrence in the buffer";
}

TEST_F(TextEditorTests, ProcessReplaceSingleWrapsWhenNoMatchAhead) {
  editor.setText("red blue red");
  editor.setCursorPosition(Coordinates(0, 11));

  editor.processReplace("red", "green", /*replaceAll=*/false);

  EXPECT_EQ(editor.getText(), "green blue red")
      << "single replace should wrap to the first match when none remains after replaceIndex";
}

TEST_F(TextEditorTests, ProcessReplaceSingleAdvancesReplaceIndex) {
  editor.setText("red blue red");

  editor.processReplace("red", "green", /*replaceAll=*/false);
  editor.processReplace("red", "green", /*replaceAll=*/false);

  EXPECT_EQ(editor.getText(), "green blue green")
      << "single replace should continue after the previous replacement";
}

TEST_F(TextEditorTests, ProcessReplaceSingleNoMatchLeavesTextUnchanged) {
  editor.setText("unchanged");

  editor.processReplace("missing", "X", /*replaceAll=*/false);

  EXPECT_EQ(editor.getText(), "unchanged")
      << "single replace should be a no-op when the term is absent";
}

TEST_F(TextEditorTests, ProcessReplaceWithEmptyFindIsNoOp) {
  editor.setText("unchanged");

  editor.processReplace("", "X", /*replaceAll=*/true);

  EXPECT_EQ(editor.getText(), "unchanged")
      << "processReplace with an empty find term should make no edits";
}

TEST_F(TextEditorTests, FindDialogRendersAndClosesOnEscape) {
  editor.setText("alpha beta");

  // Prime the child window with the dialog closed, then open it and show it.
  RenderEditorFrameWithFont(ImVec2(320.0f, 180.0f));
  SetFindOpened(true, /*justOpened=*/true);
  RenderEditorFrameWithFont(ImVec2(320.0f, 180.0f));
  EXPECT_TRUE(FindOpened()) << "Find dialog should stay open while rendering";

  // Escape was never pressed before, so a single down-transition frame is a
  // fresh `IsKeyPressed`; the keyboard render helper pushes an editor font so
  // the dialog's pop/push font balance holds.
  RenderEditorFrameWithKeyboard({ImGuiKey_Escape}, /*characters=*/"", /*ctrl=*/false,
                                /*shift=*/false, /*alt=*/false, ImVec2(320.0f, 180.0f));

  EXPECT_FALSE(FindOpened()) << "Escape should dismiss the find dialog";
}

TEST_F(TextEditorTests, ReplaceDialogRendersExpandedRow) {
  editor.setText("red red");
  SetFindOpened(true);
  SetReplaceOpened(true);

  RenderEditorFrameWithFont(ImVec2(360.0f, 200.0f));

  EXPECT_TRUE(FindOpened());
  EXPECT_TRUE(ReplaceOpened()) << "Replace row should render when expanded";
}

TEST_F(TextEditorTests, FunctionTooltipRendersAndClosesOnEscape) {
  editor.setText("drawShape()");
  RenderEditorFrameWithFont(ImVec2(360.0f, 180.0f));
  OpenFunctionTooltipDirect("void drawShape()", Coordinates(0, 0));

  RenderEditorFrameWithFont(ImVec2(360.0f, 180.0f));

  EXPECT_TRUE(FunctionTooltipOpen());
  EXPECT_GT(WindowCountContaining("FunctionTooltip"), 0);

  ResetKeyboardState({ImGuiKey_Escape}, /*ctrl=*/false, /*shift=*/false, /*alt=*/false,
                     ImVec2(360.0f, 180.0f));
  RenderEditorFrameWithKeyboard({ImGuiKey_Escape}, /*characters=*/"", /*ctrl=*/false,
                                /*shift=*/false, /*alt=*/false, ImVec2(360.0f, 180.0f));

  EXPECT_FALSE(FunctionTooltipOpen());
}

TEST_F(TextEditorTests, HandleFunctionTooltipHonorsDisabledStateAndOpeningParen) {
  editor.setText("draw(");
  editor.setCursorPosition(Coordinates(0, 4));

  editor.setFunctionDeclarationTooltip(false);
  HandleFunctionTooltipDirect('(', editor.getCursorPosition());
  EXPECT_FALSE(FunctionTooltipOpen());

  editor.setFunctionDeclarationTooltip(true);
  HandleFunctionTooltipDirect('(', editor.getCursorPosition());
  EXPECT_TRUE(FunctionTooltipOpen());
  EXPECT_FALSE(FunctionTooltipDeclaration().empty());
}

TEST_F(TextEditorTests, HandleFunctionTooltipCommaFindsNearestOpenCall) {
  editor.setText("outer(inner(a, b), c)");
  editor.setCursorPosition(Coordinates(0, 16));
  editor.setFunctionDeclarationTooltip(true);

  HandleFunctionTooltipDirect(',', editor.getCursorPosition());

  EXPECT_TRUE(FunctionTooltipOpen());
  EXPECT_FALSE(FunctionTooltipDeclaration().empty());
}

TEST_F(TextEditorTests, HandleFunctionTooltipCommaIgnoresClosedNestedCall) {
  editor.setText("outer(inner(a), b)");
  editor.setCursorPosition(Coordinates(0, 15));
  editor.setFunctionDeclarationTooltip(true);

  HandleFunctionTooltipDirect(',', editor.getCursorPosition());

  EXPECT_TRUE(FunctionTooltipOpen());
  EXPECT_FALSE(FunctionTooltipDeclaration().empty());
}

// ============================================================================
// AUTOCOMPLETE NAVIGATION & SELECTION THROUGH THE RENDER PATH
// ============================================================================

TEST_F(TextEditorTests, AutocompleteDownArrowNavigatesThroughRenderPath) {
  editor.setText("ab");
  editor.setCursorPosition(Coordinates(0, 2));
  OpenAutocompleteWithSuggestions({"alpha", "beta"});

  ResetKeyboardState({ImGuiKey_DownArrow});
  RenderEditorFrameWithKeyboard({ImGuiKey_DownArrow});

  EXPECT_EQ(AutocompleteIndex(), 1) << "DownArrow should advance the autocomplete selection";
  EXPECT_TRUE(AutocompleteOpened()) << "Navigating should keep the popup open";
}

TEST_F(TextEditorTests, AutocompleteEnterInsertsSelectionThroughRenderPath) {
  editor.setText("al");
  editor.setCursorPosition(Coordinates(0, 2));
  OpenAutocompleteWithSuggestions({"pha"});
  SetAutocompleteSwitched(true);

  ResetKeyboardState({ImGuiKey_Enter});
  RenderEditorFrameWithKeyboard({ImGuiKey_Enter});

  EXPECT_EQ(editor.getText(), "alpha")
      << "Enter on an active autocomplete entry should insert the suggestion";
  EXPECT_FALSE(AutocompleteOpened()) << "Selecting a suggestion should close the popup";
}

TEST_F(TextEditorTests, AutocompletePopupClosesOnEscapeThroughRenderPath) {
  editor.setText("al");
  editor.setCursorPosition(Coordinates(0, 2));
  OpenAutocompleteWithSuggestions({"alpha"});

  RenderEditorFrameWithFont(ImVec2(320.0f, 180.0f));
  EXPECT_TRUE(AutocompleteOpened());

  ResetKeyboardState({ImGuiKey_Escape}, /*ctrl=*/false, /*shift=*/false, /*alt=*/false,
                     ImVec2(320.0f, 180.0f));
  RenderEditorFrameWithKeyboard({ImGuiKey_Escape}, /*characters=*/"", /*ctrl=*/false,
                                /*shift=*/false, /*alt=*/false, ImVec2(320.0f, 180.0f));

  EXPECT_FALSE(AutocompleteOpened());
}

TEST_F(TextEditorTests, KeyboardInputBuildsPendingAutocompleteThroughRenderPath) {
  editor.setText("ap");
  editor.setCursorPosition(Coordinates(0, 2));
  editor.setLanguageDefinition(TextEditor::LanguageDefinition{});
  editor.addAutocompleteEntry("apple", "apple entry", "apple()");
  RequestAutocompleteBuildOnNextKeyboardFrame();

  RenderEditorFrameWithKeyboard({});

  EXPECT_TRUE(AutocompleteOpened());
  EXPECT_EQ(AutocompleteSuggestionCount(), 1);
  EXPECT_EQ(AutocompleteSuggestion(0).first, RcString("apple entry"));
}

TEST_F(TextEditorTests, TypedLetterClosesAutocompleteAndFunctionTooltipThroughRenderPath) {
  editor.setText("");
  OpenAutocompleteWithSuggestions({"alpha"});
  OpenFunctionTooltipDirect("fn(value)", Coordinates(0, 0));

  RenderEditorFrameWithKeyboard({}, "a");

  EXPECT_FALSE(AutocompleteOpened());
  EXPECT_FALSE(FunctionTooltipOpen());
}

// ============================================================================
// MOUSE INTERACTION VARIANTS
// ============================================================================

TEST_F(TextEditorTests, DoubleClickSelectsWordThroughRenderPath) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame();

  const ImVec2 clickPos =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/2);
  RenderEditorFrameWithMouse(clickPos, false);
  RenderEditorFrameWithMouse(clickPos, true);
  // Second press within the double-click window triggers word selection.
  RenderEditorFrameWithMouse(clickPos, false);
  RenderEditorFrameWithMouse(clickPos, true);

  EXPECT_EQ(editor.getSelectedText(), "Hello")
      << "A double click in the text area should select the word under the cursor";
}

TEST_F(TextEditorTests, TripleClickSelectsLineThroughRenderPath) {
  editor.setText("Hello world\nsecond line");
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame();

  const ImVec2 clickPos =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/2);
  RenderEditorFrameWithMouse(clickPos, false);
  RenderEditorFrameWithMouse(clickPos, true);
  RenderEditorFrameWithMouse(clickPos, false);
  RenderEditorFrameWithMouse(clickPos, true);
  RenderEditorFrameWithMouse(clickPos, false);
  RenderEditorFrameWithMouse(clickPos, true);

  EXPECT_NE(editor.getSelectedText().find("Hello world"), std::string::npos)
      << "A triple click should promote the mouse selection to line mode";
}

TEST_F(TextEditorTests, ClickingLineNumberMarginDoesNotMoveCursorThroughRenderPath) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 5));
  RenderEditorFrame();

  const ImVec2 marginPoint =
      ScreenPointAtUnwrappedVisualLine(/*visualLine=*/0, /*columnPixels=*/-TextStart() + 1.0f);
  RenderEditorFrameWithMouse(marginPoint, false);
  RenderEditorFrameWithMouse(marginPoint, true);

  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5));
}

TEST_F(TextEditorTests, GutterHandleDragPublishesSourceMoveGestureWithoutEditingText) {
  editor.setText("one\ntwo\nthree");
  editor.resetTextChanged();
  RenderEditorFrame();

  const ImVec2 handle = SourceGutterHandlePoint(/*visualIndex=*/0);
  const ImVec2 target = ScreenPointAtVisualTextOffset(/*visualIndex=*/2,
                                                      /*visualColumnOffset=*/1);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/false);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/true);

  EXPECT_EQ(editor.takeSourceGutterDragStartedLine(), 0);
  ASSERT_TRUE(editor.sourceGutterDragTarget().has_value());
  EXPECT_EQ(editor.sourceGutterDragTarget()->line, 0);

  RenderEditorFrameWithMouse(target, /*mouseDown=*/true);
  ASSERT_TRUE(editor.sourceGutterDragTarget().has_value());
  EXPECT_EQ(editor.sourceGutterDragTarget()->line, 2);

  RenderEditorFrameWithMouse(target, /*mouseDown=*/false);
  const std::optional<Coordinates> drop = editor.takeSourceGutterDropTarget();
  ASSERT_TRUE(drop.has_value());
  EXPECT_EQ(drop->line, 2);
  EXPECT_EQ(editor.getText(), "one\ntwo\nthree");
  EXPECT_FALSE(editor.isTextChanged());
}

TEST_F(TextEditorTests, GutterDragMovesNonAdjacentCssRulesWithOneUndo) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>
rect {fill:red;}
/* keep this comment */
circle {fill:blue;}
ellipse {fill:green;}
</style>
</svg>)svg";
  editor.setWordWrapEnabled(false);
  editor.setText(authored);
  const std::string original = editor.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  RenderEditorFrame();

  const ImVec2 handle = SourceGutterHandlePoint(/*visualIndex=*/2);
  const ImVec2 destination = ScreenPointAtVisualTextOffset(/*visualIndex=*/5,
                                                           /*visualColumnOffset=*/1);
  RenderEditorFrameWithMouse(handle, false);
  RenderEditorFrameWithMouse(handle, true);
  const auto started = editor.takeSourceGutterDragStartedLine();
  ASSERT_THAT(started, testing::Optional(2));
  RenderEditorFrameWithMouse(destination, true);
  RenderEditorFrameWithMouse(destination, false);
  const auto drop = editor.takeSourceGutterDropTarget();
  ASSERT_THAT(drop, testing::Optional(testing::_));
  const auto from = FindStructuredCssTarget(
      app, original, editor.getByteOffsetAtCoordinates(Coordinates{*started, 0}));
  const auto to = FindStructuredCssTarget(
      app, original, editor.getByteOffsetAtCoordinates(Coordinates{drop->line, 0}));
  ASSERT_THAT(from, testing::Optional(testing::_));
  ASSERT_THAT(to, testing::Optional(testing::_));
  ASSERT_TRUE(MoveStructuredCss(app, sync, editor, *from, *to, /*after=*/true));
  EXPECT_THAT(
      editor.getText(),
      testing::HasSubstr(
          "/* keep this comment */\ncircle {fill:blue;}\nellipse {fill:green;}\nrect {fill:red;}"));
  EXPECT_FALSE(editor.hasPendingSourceEditIntents());
  EXPECT_EQ(app.document().document().source(), editor.getText());
  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  SelectTool selection;
  sync.applyPendingWritebacks(app, selection, editor);
  EXPECT_FALSE(app.canUndo());
  EXPECT_EQ(editor.getText(), original);
  EXPECT_FALSE(editor.canUndo());
}

TEST_F(TextEditorTests, GutterHandleDropUsesCurrentReleasePosition) {
  editor.setText("one\ntwo\nthree");
  RenderEditorFrame();

  const ImVec2 handle = SourceGutterHandlePoint(/*visualIndex=*/0);
  const ImVec2 release = ScreenPointAtVisualTextOffset(/*visualIndex=*/2,
                                                       /*visualColumnOffset=*/1);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/false);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/true);
  ASSERT_EQ(editor.takeSourceGutterDragStartedLine(), 0);

  // Move and release without a preceding held frame at the destination.
  RenderEditorFrameWithMouse(release, /*mouseDown=*/false);

  const std::optional<Coordinates> drop = editor.takeSourceGutterDropTarget();
  ASSERT_TRUE(drop.has_value());
  EXPECT_EQ(drop->line, 2);
}

TEST_F(TextEditorTests, StructuralMoveDecorationClampsToSourceAndRenders) {
  editor.setText("<svg><rect/></svg>");

  EXPECT_TRUE(editor.setSourceStructuralMoveDecoration(TextEditor::SourceStructuralMoveDecoration{
      .elementRange = SourceByteRange{.start = 5, .end = 999},
      .insertionOffset = 999,
      .valid = true,
      .message = "Move before rect",
  }));
  ASSERT_TRUE(editor.sourceStructuralMoveDecoration().has_value());
  EXPECT_EQ(editor.sourceStructuralMoveDecoration()->elementRange,
            (SourceByteRange{.start = 5, .end = 18}));
  EXPECT_EQ(editor.sourceStructuralMoveDecoration()->insertionOffset, 18u);

  RenderEditorFrame();

  EXPECT_TRUE(editor.setSourceStructuralMoveDecoration(std::nullopt));
  EXPECT_FALSE(editor.sourceStructuralMoveDecoration().has_value());
}

TEST_F(TextEditorTests, CancellingGutterDragClearsPendingGestureState) {
  editor.setText("one\ntwo");
  RenderEditorFrame();

  const ImVec2 handle = SourceGutterHandlePoint(/*visualIndex=*/0);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/false);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/true);
  ASSERT_TRUE(editor.sourceGutterDragTarget().has_value());

  editor.cancelSourceGutterDrag();

  EXPECT_FALSE(editor.takeSourceGutterDragStartedLine().has_value());
  EXPECT_FALSE(editor.sourceGutterDragTarget().has_value());
  EXPECT_FALSE(editor.takeSourceGutterDropTarget().has_value());
  EXPECT_TRUE(editor.takeSourceGutterDragCancelled());
}

TEST_F(TextEditorTests, AltAndShiftHoverDoNotMoveCursorThroughRenderPath) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame();

  const ImVec2 textPoint =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/6);

  RenderEditorFrameWithMouse(textPoint, /*mouseDown=*/false, ImVec2(240.0f, 180.0f),
                             /*ctrl=*/false, /*shift=*/false, /*alt=*/true);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0));
  EXPECT_FALSE(editor.didMouseChangeCursorPosition());

  RenderEditorFrameWithMouse(textPoint, /*mouseDown=*/false, ImVec2(240.0f, 180.0f),
                             /*ctrl=*/false, /*shift=*/true, /*alt=*/false);
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0));
  EXPECT_FALSE(editor.didMouseChangeCursorPosition());
}

TEST_F(TextEditorTests, CtrlClickSelectsWordThroughRenderPath) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame();

  const ImVec2 clickPos =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/7);
  RenderEditorFrameWithMouse(clickPos, /*mouseDown=*/false);
  RenderEditorFrameWithMouse(clickPos, /*mouseDown=*/true, ImVec2(240.0f, 180.0f),
                             /*ctrl=*/true);

  EXPECT_EQ(editor.getSelectedText(), "world");
  EXPECT_TRUE(editor.didMouseChangeCursorPosition());
}

TEST_F(TextEditorTests, MouseDragExtendsSelectionThroughRenderPath) {
  editor.setText("Hello world");
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame();

  const ImVec2 start = ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/0);
  const ImVec2 end = ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/5);

  RenderEditorFrameWithMouse(start, false);
  RenderEditorFrameWithMouse(start, true);
  RenderEditorFrameWithMouse(end, true);  // drag with button held

  EXPECT_TRUE(editor.hasSelection()) << "Dragging the mouse should create a selection";
}

TEST_F(TextEditorTests, MouseDragNearBottomAutoscrollsThroughRenderPath) {
  editor.setText("line0\nline1\nline2\nline3\nline4\nline5\nline6\nline7\nline8\nline9\n");
  editor.setCursorPosition(Coordinates(0, 0));
  const ImVec2 editorSize(240.0f, 80.0f);
  RenderEditorFrame(editorSize);

  const ImVec2 start = ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/0);
  const ImVec2 bottomEdge(start.x + 20.0f, start.y + 54.0f);

  RenderEditorFrameWithMouse(start, /*mouseDown=*/false, editorSize);
  RenderEditorFrameWithMouse(start, /*mouseDown=*/true, editorSize);
  RenderEditorFrameWithMouse(bottomEdge, /*mouseDown=*/true, editorSize);

  EXPECT_TRUE(editor.hasSelection());
}

TEST_F(TextEditorTests, GutterDragCancelsOnEscapeKey) {
  editor.setText("one\ntwo\nthree");
  RenderEditorFrame();

  const ImVec2 handle = SourceGutterHandlePoint(/*visualIndex=*/0);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/false);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/true);
  ASSERT_EQ(editor.takeSourceGutterDragStartedLine(), 0);
  ASSERT_TRUE(editor.sourceGutterDragTarget().has_value());

  // Escape while the drag button is still held abandons the gesture.
  RenderEditorFrameWithInputs(handle, /*leftDown=*/true, /*rightDown=*/false,
                              /*escapePressed=*/true);

  EXPECT_TRUE(editor.takeSourceGutterDragCancelled());
  EXPECT_FALSE(editor.sourceGutterDragTarget().has_value());
  EXPECT_FALSE(editor.takeSourceGutterDropTarget().has_value());
  EXPECT_EQ(editor.getText(), "one\ntwo\nthree");
}

TEST_F(TextEditorTests, GutterDragCancelsOnRightClick) {
  editor.setText("one\ntwo\nthree");
  RenderEditorFrame();

  const ImVec2 handle = SourceGutterHandlePoint(/*visualIndex=*/0);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/false);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/true);
  ASSERT_EQ(editor.takeSourceGutterDragStartedLine(), 0);

  // A right-click mid-drag abandons the gesture without dropping.
  RenderEditorFrameWithInputs(handle, /*leftDown=*/true, /*rightDown=*/true);

  EXPECT_TRUE(editor.takeSourceGutterDragCancelled());
  EXPECT_FALSE(editor.sourceGutterDragTarget().has_value());
  EXPECT_FALSE(editor.takeSourceGutterDropTarget().has_value());
}

TEST_F(TextEditorTests, GutterDragCancelsWhenReleasedOutsideWindow) {
  editor.setText("one\ntwo\nthree");
  RenderEditorFrame();

  const ImVec2 handle = SourceGutterHandlePoint(/*visualIndex=*/0);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/false);
  RenderEditorFrameWithMouse(handle, /*mouseDown=*/true);
  ASSERT_EQ(editor.takeSourceGutterDragStartedLine(), 0);

  // Drag far outside the editor window, then release there: the gesture
  // cancels instead of dropping at a bogus position.
  const ImVec2 outside(780.0f, 580.0f);
  RenderEditorFrameWithInputs(outside, /*leftDown=*/true, /*rightDown=*/false);
  RenderEditorFrameWithInputs(outside, /*leftDown=*/false, /*rightDown=*/false);

  EXPECT_TRUE(editor.takeSourceGutterDragCancelled());
  EXPECT_FALSE(editor.sourceGutterDragTarget().has_value());
  EXPECT_FALSE(editor.takeSourceGutterDropTarget().has_value());
  EXPECT_EQ(editor.getText(), "one\ntwo\nthree");
}

TEST_F(TextEditorTests, SourceDiagnosticTooltipRendersOnHover) {
  editor.setText("<svg><rect/></svg>");
  ASSERT_TRUE(editor.setSourceDiagnostics({
      SourceDiagnostic{.id = 11,
                       .severity = DiagnosticSeverity::Error,
                       .range = {5, 12},
                       .line = 1,
                       .column = 5,
                       .endLine = 1,
                       .endColumn = 12,
                       .message = "rect is unclosed"},
  }));
  RenderEditorFrame();

  // Baseline frame: mouse away from the diagnostic, no tooltip.
  const ImVec2 away = ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/1);
  RenderEditorFrameWithMouse(away, /*mouseDown=*/false);
  EXPECT_FALSE(editor.hoveredSourceDiagnosticId().has_value());
  const ImDrawData* baseline = ImGui::GetDrawData();
  ASSERT_NE(baseline, nullptr);
  const int baselineWindows = baseline->CmdListsCount;

  // Hovering inside the diagnostic range shows the severity tooltip.
  const ImVec2 hover = ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/7);
  RenderEditorFrameWithMouse(hover, /*mouseDown=*/false);
  EXPECT_EQ(editor.hoveredSourceDiagnosticId(), 11u);
  RenderEditorFrameWithMouse(hover, /*mouseDown=*/false);
  const ImDrawData* hovered = ImGui::GetDrawData();
  ASSERT_NE(hovered, nullptr);
  EXPECT_GT(hovered->CmdListsCount, baselineWindows)
      << "Hovering a diagnostic must open its tooltip window.";
}

TEST_F(TextEditorTests, RightClickInTextMovesCursorToClickPosition) {
  editor.setText("hello world");
  editor.setCursorPosition(Coordinates(0, 0));
  RenderEditorFrame();

  // Right-clicking inside the text area (the context-menu gesture) moves the
  // caret to the clicked position before the popup opens, so a subsequent
  // Cut/Copy/Paste acts on the intended spot.
  const ImVec2 textPoint =
      ScreenPointAtVisualTextOffset(/*visualIndex=*/0, /*visualColumnOffset=*/6);
  RenderEditorFrameWithInputs(textPoint, /*leftDown=*/false, /*rightDown=*/false);
  RenderEditorFrameWithInputs(textPoint, /*leftDown=*/false, /*rightDown=*/true);

  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 6))
      << "A right-click over text must reposition the caret to the click point.";
  EXPECT_EQ(editor.getText(), "hello world") << "A right-click must not modify the text.";
}

TEST_F(TextEditorTests, SourceDiagnosticsNormalizeRangesAndRecognizeAnUnchangedSnapshot) {
  editor.setText("first\nsecond");
  const SourceDiagnostic shortWarning{.id = 9,
                                      .severity = DiagnosticSeverity::Warning,
                                      .range = {6, 8},
                                      .message = "short warning"};
  const SourceDiagnostic shortError{.id = 2, .range = {6, 8}, .message = "short error"};
  const SourceDiagnostic wide{.id = 1, .range = {6, 99}, .message = "wide"};
  EXPECT_TRUE(editor.setSourceDiagnostics(
      {wide, shortWarning, shortError, SourceDiagnostic{.id = 4, .range = {99, 100}}}));
  EXPECT_THAT(editor.sourceDiagnostics(),
              ::testing::UnorderedElementsAre(
                  AllOf(Field("id", &SourceDiagnostic::id, 2u),
                        Field("range", &SourceDiagnostic::range, SourceByteRangeIs(6, 8)),
                        Field("line", &SourceDiagnostic::line, 2u),
                        Field("column", &SourceDiagnostic::column, 0u),
                        Field("endColumn", &SourceDiagnostic::endColumn, 2u)),
                  Field("id", &SourceDiagnostic::id, 9u),
                  AllOf(Field("id", &SourceDiagnostic::id, 1u),
                        Field("range", &SourceDiagnostic::range, SourceByteRangeIs(6, 12)),
                        Field("endColumn", &SourceDiagnostic::endColumn, 6u))));
  EXPECT_FALSE(editor.setSourceDiagnostics(
      {wide, shortWarning, shortError, SourceDiagnostic{.id = 4, .range = {99, 100}}}));
  EXPECT_THAT(editor.sourceDiagnosticAtByteOffset(6), ::testing::Optional(2u));
  EXPECT_THAT(editor.sourceDiagnosticAtByteOffset(8), ::testing::Optional(1u));
  EXPECT_EQ(editor.sourceDiagnosticAtByteOffset(12), std::nullopt);
}

TEST_F(TextEditorTests, SourceDiagnosticErrorWinsEqualWidthWarning) {
  editor.setText("abcdef");
  EXPECT_TRUE(editor.setSourceDiagnostics({
      SourceDiagnostic{.id = 1, .severity = DiagnosticSeverity::Warning, .range = {1, 5}},
      SourceDiagnostic{.id = 2, .range = {1, 5}},
      SourceDiagnostic{.id = 3, .severity = DiagnosticSeverity::Warning, .range = {2, 4}},
  }));
  EXPECT_THAT(editor.sourceDiagnosticAtByteOffset(1), ::testing::Optional(2u));
  EXPECT_THAT(editor.sourceDiagnosticAtByteOffset(2), ::testing::Optional(3u));
  EXPECT_EQ(editor.sourceDiagnosticAtByteOffset(0), std::nullopt);
  EXPECT_EQ(editor.sourceDiagnosticAtByteOffset(5), std::nullopt);
}

TEST_F(TextEditorTests, ReplacingDiagnosticsClearsOnlyMissingActiveId) {
  editor.setText("abcdef");
  const SourceDiagnostic first{.id = 1, .range = {0, 2}};
  const SourceDiagnostic second{.id = 2, .range = {3, 5}};
  ASSERT_TRUE(editor.setSourceDiagnostics({first, second}));
  ASSERT_TRUE(editor.setActiveSourceDiagnosticId(2));
  EXPECT_TRUE(editor.setSourceDiagnostics({second}));
  EXPECT_THAT(editor.activeSourceDiagnosticId(), ::testing::Optional(2u));
  EXPECT_TRUE(editor.setSourceDiagnostics({first}));
  EXPECT_EQ(editor.activeSourceDiagnosticId(), std::nullopt);
  EXPECT_FALSE(editor.setActiveSourceDiagnosticId(std::nullopt));
  EXPECT_TRUE(editor.setActiveSourceDiagnosticId(1));
  EXPECT_TRUE(editor.setActiveSourceDiagnosticId(1));
  EXPECT_TRUE(editor.setActiveSourceDiagnosticId(std::nullopt));
  EXPECT_FALSE(editor.setActiveSourceDiagnosticId(std::nullopt));
}

TEST_F(TextEditorTests, StructuralMoveDecorationNormalizesThenDetectsNoChange) {
  editor.setText("<svg/>");
  const TextEditor::SourceStructuralMoveDecoration decoration{
      .elementRange = {1, 100}, .insertionOffset = 100, .valid = true, .message = "move"};
  EXPECT_TRUE(editor.setSourceStructuralMoveDecoration(decoration));
  EXPECT_THAT(editor.sourceStructuralMoveDecoration(),
              ::testing::Optional(AllOf(
                  Field("elementRange", &TextEditor::SourceStructuralMoveDecoration::elementRange,
                        SourceByteRangeIs(1, 6)),
                  Field("insertionOffset",
                        &TextEditor::SourceStructuralMoveDecoration::insertionOffset, 6u),
                  Field("valid", &TextEditor::SourceStructuralMoveDecoration::valid, true),
                  Field("message", &TextEditor::SourceStructuralMoveDecoration::message, "move"))));
  EXPECT_FALSE(editor.setSourceStructuralMoveDecoration(decoration));
  EXPECT_TRUE(editor.setSourceStructuralMoveDecoration(
      TextEditor::SourceStructuralMoveDecoration{.elementRange = {99, 100}}));
  EXPECT_EQ(editor.sourceStructuralMoveDecoration(), std::nullopt);
  EXPECT_FALSE(editor.setSourceStructuralMoveDecoration(std::nullopt));
}

TEST_F(TextEditorTests, PublicSourceEditsRemapHoverAndStyleRangesThroughUndo) {
  editor.setText("alpha beta");
  ASSERT_TRUE(editor.setHoverSourceRanges({{6, 10}}));
  ASSERT_TRUE(editor.setSourceStyleDecorations({TextEditor::SourceStyleDecoration{
      .id = 7, .range = {6, 10}, .chipRange = {6, 10}, .ineffective = true}}));
  editor.setCursorPosition(Coordinates(0, 0));
  editor.insertText("new ");
  EXPECT_EQ(editor.getText(), "new alpha beta");
  EXPECT_THAT(editor.hoverSourceRanges(), ElementsAre(SourceByteRangeIs(10, 14)));
  EXPECT_THAT(editor.sourceStyleDecorations(),
              ElementsAre(SourceStyleDecorationIs(7, {10, 14}, true, false, 0, "",
                                                  SourceByteRange{10, 14})));
  editor.undo();
  EXPECT_EQ(editor.getText(), "alpha beta");
  EXPECT_THAT(editor.hoverSourceRanges(), ElementsAre(SourceByteRangeIs(6, 10)));
  EXPECT_THAT(
      editor.sourceStyleDecorations(),
      ElementsAre(SourceStyleDecorationIs(7, {6, 10}, true, false, 0, "", SourceByteRange{6, 10})));
  editor.redo();
  EXPECT_THAT(editor.hoverSourceRanges(), ElementsAre(SourceByteRangeIs(10, 14)));
}

TEST_F(TextEditorTests, ProcessFindAdvancesAcrossLinesAndWrapsCaseInsensitively) {
  editor.setText("One\ntwo ONE\nlast one");
  editor.setCursorPosition(Coordinates(1, 0));
  editor.processFind("one", true);
  EXPECT_EQ(editor.getSelectedText(), "ONE");
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 7));
  editor.processFind("ONE", true);
  EXPECT_EQ(editor.getSelectedText(), "one");
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(2, 8));
  editor.processFind("one", true);
  EXPECT_EQ(editor.getSelectedText(), "One");
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 3));
}

TEST_F(TextEditorTests, ProcessReplaceAllTracksChangingMultilineOffsetsAndUndo) {
  editor.setText("first red\nred last\nred");
  editor.processReplace("red", "blue", true);
  EXPECT_EQ(editor.getText(), "first blue\nblue last\nblue");
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(2, 4));
  editor.undo(3);
  EXPECT_EQ(editor.getText(), "first red\nred last\nred");
  editor.redo(3);
  EXPECT_EQ(editor.getText(), "first blue\nblue last\nblue");
}

TEST_F(TextEditorTests, CustomTwoKeyShortcutRequiresBothKeys) {
  editor.setText("one\ntwo\nthree");
  editor.setCursorPosition(Coordinates(1, 1));
  editor.setShortcut(TextEditor::ShortcutId::MoveUp, Shortcut(ImGuiKey_F7, ImGuiKey_F8));
  ResetKeyboardState({ImGuiKey_F7, ImGuiKey_F8});
  RenderEditorFrameWithKeyboard({ImGuiKey_F7});
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 1));
  EXPECT_EQ(editor.getText(), "one\ntwo\nthree");
  ResetKeyboardState({ImGuiKey_F7, ImGuiKey_F8});
  RenderEditorFrameWithKeyboard({ImGuiKey_F8});
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 1));
  EXPECT_EQ(editor.getText(), "one\ntwo\nthree");
  ResetKeyboardState({ImGuiKey_F7, ImGuiKey_F8});
  RenderEditorFrameWithKeyboard({ImGuiKey_F7, ImGuiKey_F8});
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 1));
  EXPECT_EQ(editor.getText(), "one\ntwo\nthree");
}

TEST_F(TextEditorTests, PublicAutocompleteProviderNavigatesUpWithoutMovingSourceCursor) {
  editor.setText("valu");
  editor.setCursorPosition(Coordinates(0, 4));
  editor.setActiveAutocomplete(true);
  editor.setAutocompleteProvider([](const TextEditor::AutocompleteRequest& request)
                                     -> std::optional<TextEditor::AutocompleteResponse> {
    EXPECT_EQ(request.source, "value");
    EXPECT_EQ(request.cursorOffset, 5u);
    return TextEditor::AutocompleteResponse{
        .replaceStartOffset = 0,
        .replaceEndOffset = 5,
        .suggestions = {{RcString("first"), RcString("alpha")},
                        {RcString("second"), RcString("beta")}}};
  });
  RenderEditorFrameWithKeyboard({}, "e");
  RenderEditorFrameWithKeyboard({});
  ResetKeyboardState({ImGuiKey_DownArrow});
  RenderEditorFrameWithKeyboard({ImGuiKey_DownArrow});
  EXPECT_EQ(AutocompleteIndex(), 1) << "DownArrow must advance the suggestion selection";
  ResetKeyboardState({ImGuiKey_UpArrow});
  RenderEditorFrameWithKeyboard({ImGuiKey_UpArrow});
  EXPECT_EQ(AutocompleteIndex(), 0) << "UpArrow must return to the first suggestion";
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5));
  EXPECT_EQ(editor.getSelectedText(), "");
  ResetKeyboardState({ImGuiKey_Enter});
  RenderEditorFrameWithKeyboard({ImGuiKey_Enter});
  EXPECT_EQ(editor.getText(), "alpha");
  editor.undo();
  EXPECT_EQ(editor.getText(), "value");
  editor.undo();
  EXPECT_EQ(editor.getText(), "valu");
}

TEST_F(TextEditorTests, ReferenceColoredSourcePreservesTextGeometryIncludingWhitespace) {
  editor.setText("\nX\t X");
  editor.setShowLineNumbers(false);
  editor.setHighlightLine(false);
  editor.setColorizerEnabled(false);
  RenderEditorFrame();
  const std::vector<ImDrawVert> baseline = SourceVerticesForVisualLine(1);
  ASSERT_THAT(baseline, ::testing::Not(IsEmpty()));
  editor.setFocusPartition(FocusPartition{.referenceColor = {{1, 2}}});
  RenderEditorFrame();
  const std::vector<ImDrawVert> reference = SourceVerticesForVisualLine(1);
  ASSERT_EQ(reference.size(), baseline.size());
  for (std::size_t index = 0; index < baseline.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_THAT(
        reference[index],
        AllOf(Field("pos", &ImDrawVert::pos,
                    AllOf(Field("x", &ImVec2::x, ::testing::FloatEq(baseline[index].pos.x)),
                          Field("y", &ImVec2::y, ::testing::FloatEq(baseline[index].pos.y)))),
              Field("uv", &ImDrawVert::uv,
                    AllOf(Field("x", &ImVec2::x, ::testing::FloatEq(baseline[index].uv.x)),
                          Field("y", &ImVec2::y, ::testing::FloatEq(baseline[index].uv.y))))));
    const float baselineAlpha = ImGui::ColorConvertU32ToFloat4(baseline[index].col).w;
    const float referenceAlpha = ImGui::ColorConvertU32ToFloat4(reference[index].col).w;
    if (baselineAlpha > 0.0f) {
      EXPECT_LT(referenceAlpha, baselineAlpha);
    } else {
      EXPECT_EQ(referenceAlpha, 0.0f);
    }
  }
  EXPECT_EQ(editor.getText(), "\nX\t X");
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 0));
  EXPECT_THAT(editor.takePendingSourceEditIntents(), IsEmpty());
}

TEST_F(TextEditorTests, DimmedSourcePreservesGeometryAndDesaturatesWhitespaceAndText) {
  editor.setText("\nX\t X");
  editor.setShowLineNumbers(false);
  editor.setHighlightLine(false);
  editor.setColorizerEnabled(false);
  RenderEditorFrame();
  const std::vector<ImDrawVert> baseline = SourceVerticesForVisualLine(1);
  ASSERT_THAT(baseline, ::testing::Not(IsEmpty()));
  editor.setFocusPartition(FocusPartition{.dimmed = {{1, 2}}});
  RenderEditorFrame();
  const std::vector<ImDrawVert> dimmed = SourceVerticesForVisualLine(1);
  ASSERT_EQ(dimmed.size(), baseline.size());
  for (std::size_t index = 0; index < baseline.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_THAT(dimmed[index].pos,
                AllOf(Field("x", &ImVec2::x, ::testing::FloatEq(baseline[index].pos.x)),
                      Field("y", &ImVec2::y, ::testing::FloatEq(baseline[index].pos.y))));
    const ImVec4 color = ImGui::ColorConvertU32ToFloat4(dimmed[index].col);
    EXPECT_THAT((std::array<float, 3>{color.x, color.y, color.z}),
                ElementsAre(color.x, color.x, color.x));
    const float baselineAlpha = ImGui::ColorConvertU32ToFloat4(baseline[index].col).w;
    if (baselineAlpha > 0.0f) {
      EXPECT_LT(color.w, baselineAlpha);
    } else {
      EXPECT_EQ(color.w, 0.0f);
    }
  }
  editor.clearFocusPartition();
  RenderEditorFrame();
  const std::vector<ImDrawVert> restored = SourceVerticesForVisualLine(1);
  ASSERT_EQ(restored.size(), baseline.size());
  for (std::size_t index = 0; index < baseline.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(restored[index].col, baseline[index].col);
  }
  EXPECT_EQ(editor.getText(), "\nX\t X");
}

TEST_F(TextEditorTests, PublicSourceEditCancelsAnActiveGutterDragAndPreview) {
  editor.setText("one\ntwo\nthree");
  RenderEditorFrame();
  const ImVec2 handle = SourceGutterHandlePoint(0);
  RenderEditorFrameWithMouse(handle, false);
  RenderEditorFrameWithMouse(handle, true);
  ASSERT_THAT(editor.takeSourceGutterDragStartedLine(), ::testing::Optional(0));
  ASSERT_TRUE(editor.setSourceStructuralMoveDecoration(
      TextEditor::SourceStructuralMoveDecoration{.elementRange = {0, 3}, .insertionOffset = 8}));
  editor.applyExternalSourceEdit(0, 0, "new\n");
  EXPECT_EQ(editor.getText(), "new\none\ntwo\nthree");
  EXPECT_TRUE(editor.takeSourceGutterDragCancelled());
  EXPECT_FALSE(editor.takeSourceGutterDragCancelled());
  EXPECT_EQ(editor.sourceGutterDragTarget(), std::nullopt);
  EXPECT_EQ(editor.takeSourceGutterDropTarget(), std::nullopt);
  EXPECT_EQ(editor.sourceStructuralMoveDecoration(), std::nullopt);
  EXPECT_THAT(editor.takePendingSourceEditIntents(), IsEmpty());
}

TEST_F(TextEditorTests, PublicAutocompleteSuppressesSourceNavigationWhilePopupIsOpen) {
  editor.setText("first\nvalu");
  editor.setCursorPosition(Coordinates(1, 4));
  editor.setActiveAutocomplete(true);
  editor.setAutocompleteProvider([](const TextEditor::AutocompleteRequest&)
                                     -> std::optional<TextEditor::AutocompleteResponse> {
    return TextEditor::AutocompleteResponse{
        .replaceStartOffset = 6,
        .replaceEndOffset = 11,
        .suggestions = {{RcString("first"), RcString("alpha")},
                        {RcString("second"), RcString("beta")}}};
  });
  RenderEditorFrameWithKeyboard({}, "e");
  RenderEditorFrameWithKeyboard({});
  editor.setShortcut(TextEditor::ShortcutId::MoveUp, Shortcut(ImGuiKey_F7));
  ResetKeyboardState({ImGuiKey_F7});
  RenderEditorFrameWithKeyboard({ImGuiKey_F7});
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(1, 5));
  EXPECT_EQ(editor.getText(), "first\nvalue");
  editor.setShortcut(TextEditor::ShortcutId::AutocompleteSelect, Shortcut(ImGuiKey_F8));
  ResetKeyboardState({ImGuiKey_F8});
  RenderEditorFrameWithKeyboard({ImGuiKey_F8});
  EXPECT_EQ(editor.getText(), "first\nalpha");
  ResetKeyboardState({ImGuiKey_F7});
  RenderEditorFrameWithKeyboard({ImGuiKey_F7});
  EXPECT_EQ(editor.getCursorPosition(), Coordinates(0, 5));
}

TEST_F(TextEditorTests, FocusPartitionIndexedLookupsHandleThousandsOfDisjointRanges) {
  constexpr int kRangeCount = 2000;
  constexpr int kTotalLines = kRangeCount * 4;
  std::string text;
  text.reserve(static_cast<std::size_t>(kTotalLines) * 8);
  for (int line = 0; line < kTotalLines; ++line) {
    text += "line\n";
  }
  editor.setText(text);

  FocusPartition partition;
  partition.fullColor.reserve(kRangeCount);
  partition.referenceColor.reserve(kRangeCount);
  partition.dimmed.reserve(kRangeCount);
  partition.hidden.reserve(kRangeCount);
  for (int i = 0; i < kRangeCount; ++i) {
    const int base = i * 4;
    partition.fullColor.push_back(LineRange{.startLine = base, .endLine = base + 1});
    partition.referenceColor.push_back(LineRange{.startLine = base + 1, .endLine = base + 2});
    partition.dimmed.push_back(LineRange{.startLine = base + 2, .endLine = base + 3});
    partition.hidden.push_back(LineRange{.startLine = base + 3, .endLine = base + 4});
  }
  editor.setFocusPartition(partition);

  // Expand several ranges out of order to verify sorted disjoint insertion.
  ExpandFocusHiddenRangeDirect(LineRange{.startLine = 1500 * 4 + 3, .endLine = 1500 * 4 + 4});
  ExpandFocusHiddenRangeDirect(LineRange{.startLine = 500 * 4 + 3, .endLine = 500 * 4 + 4});
  ExpandFocusHiddenRangeDirect(LineRange{.startLine = 1000 * 4 + 3, .endLine = 1000 * 4 + 4});

  EXPECT_THAT(ExpandedFocusHiddenRanges(), ElementsAre(LineRangeIs(500 * 4 + 3, 500 * 4 + 4),
                                                       LineRangeIs(1000 * 4 + 3, 1000 * 4 + 4),
                                                       LineRangeIs(1500 * 4 + 3, 1500 * 4 + 4)));

  for (int i = 0; i < kRangeCount; ++i) {
    const int base = i * 4;
    EXPECT_FALSE(IsLineHiddenByFocusDirect(base));
    EXPECT_FALSE(IsLineReferenceColoredByFocusDirect(base));
    EXPECT_FALSE(IsLineDimmedByFocusDirect(base));

    EXPECT_TRUE(IsLineReferenceColoredByFocusDirect(base + 1));
    EXPECT_FALSE(IsLineDimmedByFocusDirect(base + 1));

    EXPECT_TRUE(IsLineDimmedByFocusDirect(base + 2));
    EXPECT_FALSE(IsLineHiddenByFocusDirect(base + 2));

    const bool expanded = (i == 500 || i == 1000 || i == 1500);
    EXPECT_EQ(IsLineHiddenByFocusDirect(base + 3), !expanded);
    EXPECT_EQ(IsLineExpandedHiddenByFocusDirect(base + 3), expanded);
    EXPECT_EQ(IsLineDimmedByFocusDirect(base + 3), expanded);
    EXPECT_THAT(FocusHiddenRangeForLineDirect(base + 3),
                testing::Optional(LineRangeIs(base + 3, base + 4)));
  }

  RenderEditorFrame(ImVec2(400.0f, 300.0f));
  EXPECT_TRUE(VisualLineIsFocusHiddenPlaceholder(3));
  EXPECT_FALSE(VisualLineIsFocusHiddenPlaceholder(500 * 4 + 3));
  EXPECT_FALSE(VisualLineIsFocusHiddenPlaceholder(1000 * 4 + 3));
  EXPECT_FALSE(VisualLineIsFocusHiddenPlaceholder(1500 * 4 + 3));
  EXPECT_TRUE(VisualLineIsFocusHiddenPlaceholder(1999 * 4 + 3));
}

TEST_F(TextEditorTests, DeletingLineBetweenExpandedAndCollapsedHiddenRangesPreservesExpandedLines) {
  const std::string initial = "line0\nline1\nline2\nline3\nline4\nline5\nline6";
  editor.setText(initial);
  editor.setFocusPartition(FocusPartition{
      .fullColor = {LineRange{.startLine = 0, .endLine = 1},
                    LineRange{.startLine = 3, .endLine = 4},
                    LineRange{.startLine = 6, .endLine = 7}},
      .hidden = {LineRange{.startLine = 1, .endLine = 3}, LineRange{.startLine = 4, .endLine = 6}},
  });

  ExpandFocusHiddenRangeDirect(LineRange{.startLine = 1, .endLine = 3});
  ASSERT_TRUE(IsFocusHiddenRangeExpandedDirect(LineRange{.startLine = 1, .endLine = 3}));

  // Delete "line3\n", merging the remapped hidden ranges [1, 3) and [3, 5) into [1, 5) while
  // expandedFocusHiddenRanges_ remains [1, 3).
  const std::size_t line3Offset = initial.find("line3\n");
  ASSERT_NE(line3Offset, std::string::npos);
  editor.applyExternalSourceEdit(line3Offset, 6, "");

  EXPECT_FALSE(IsLineHiddenByFocusDirect(1));
  EXPECT_FALSE(IsLineHiddenByFocusDirect(2));
  EXPECT_TRUE(IsLineHiddenByFocusDirect(3));
  EXPECT_TRUE(IsLineHiddenByFocusDirect(4));
  EXPECT_THAT(FocusHiddenRangeForLineDirect(3), testing::Optional(LineRangeIs(1, 5)));
  EXPECT_THAT(FocusHiddenRangeForLineDirect(5), testing::Eq(std::nullopt));

  RenderEditorFrame(ImVec2(400.0f, 300.0f));
  EXPECT_THAT(VisualLineLogicalLines(), ElementsAre(0, 1, 2, 3, 5));
  EXPECT_FALSE(VisualLineIsFocusHiddenPlaceholder(1));
  EXPECT_FALSE(VisualLineIsFocusHiddenPlaceholder(2));
  EXPECT_TRUE(VisualLineIsFocusHiddenPlaceholder(3));
  EXPECT_FALSE(VisualLineIsFocusHiddenPlaceholder(4));
}

}  // namespace donner::editor
