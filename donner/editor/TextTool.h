#pragma once
/// @file
///
/// `TextTool` is the editor's text-authoring tool, following the standard
/// design-tool contract: a click on existing text opens an in-canvas editing
/// session on that element with the caret at the clicked character, a
/// click-drag on empty canvas draws a text box, and a double-click on empty
/// canvas starts point text (a plain click on empty canvas creates nothing -
/// it only commits any active session). Typing, Enter (hard line break),
/// Backspace/Delete, and caret movement edit the live `<text>` element
/// through the DOM mutation seam; box text wraps greedily to the box width
/// using the engine's measured character geometry. Cmd/Ctrl+B/I/U toggle
/// bold, italic, and underline at the caret or over a selected range.
/// Escape, clicking away, or switching tools commits the session as a single
/// undoable operation (an
/// empty session on a newly created element deletes it, leaving the document
/// unchanged; emptying an existing element deletes it as an undoable edit).

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/editor/PresentationPose.h"
#include "donner/editor/SelectionTransformHandles.h"
#include "donner/editor/Tool.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGTextElement.h"

namespace donner::svg {
class SVGDocument;
class SVGTSpanElement;
}  // namespace donner::svg

namespace donner::editor {

/// In-canvas text authoring with a live caret.
class TextTool final : public Tool {
public:
  /// Default `font-family` attribute applied to new text.
  static constexpr std::string_view kDefaultFontFamily = "sans-serif";
  /// Default `font-size` attribute applied to new text (document units).
  static constexpr double kDefaultFontSize = 32.0;
  /// Default fill applied to new text, written as `style="fill: ..."`.
  static constexpr std::string_view kDefaultFill = "black";
  /// Line height as a multiple of font size for wrapped/multi-line text.
  static constexpr double kLineHeightFactor = 1.2;
  /// Minimum drag extent (document units, at zoom 1) that turns a click into
  /// a text-box drag instead of point text.
  static constexpr double kBoxDragScreenTolerance = 4.0;
  /// Minimum height of a newly created text box (document units). The first
  /// baseline sits one default font size below the box top, so a shorter box
  /// would leave the baseline outside the frame.
  static constexpr double kMinBoxHeight = kDefaultFontSize;
  /// Caret blink cadence: visible for this long, then hidden for the same,
  /// repeating. The phase resets to visible on every caret-affecting edit so
  /// the caret never blinks away right after input.
  static constexpr double kCaretBlinkHalfPeriodSeconds = 0.5;
  /// Point-text frames fade out over this interval after text input.
  static constexpr double kPointFrameFadeSeconds = 0.18;

  /// Caret movement gestures.
  enum class CaretMove {
    Left,
    Right,
    Up,
    Down,
    LineStart,
    LineEnd,
  };

  /// Caret + frame chrome for the active editing session, in document space.
  struct EditingChrome {
    /// Source revision and text subject held while measuring this geometry.
    PresentationIdentity sourceIdentity;
    Vector2i canvasSize = Vector2i::Zero();
    Entity subject = entt::null;
    /// Caret line endpoints (top, bottom).
    Vector2d caretTopDoc;
    Vector2d caretBottomDoc;
    /// Session frame corners (local TL, TR, BR, BL mapped through the text's
    /// transform): the authored box for box text, the laid-out ink bounds for
    /// point text. An ORIENTED quad - after a rotate it stays aligned to the
    /// text's rotation, never the axis-aligned envelope. Absent when the
    /// session has no frame yet (empty point text).
    std::optional<std::array<Vector2d, 4>> frameCornersDoc;
    /// Opacity for the point-text frame and handles. Box-text frames remain
    /// fully opaque. New point text starts at zero, pointer movement reveals
    /// it, and text input fades it back to zero.
    float frameOpacity = 1.0f;
    /// Highlight quads for the active text range, one continuous oriented
    /// fragment per display line in document space. Empty for a collapsed caret.
    std::vector<std::array<Vector2d, 4>> selectionQuadsDoc;
  };

  /// Normalized logical text range, with `start` inclusive and `end`
  /// exclusive. Newline code points participate in the logical range even
  /// though they do not produce highlight geometry.
  struct SelectionRange {
    std::size_t start = 0;  //!< Inclusive start of the logical text range.
    std::size_t end = 0;    //!< Exclusive end of the logical text range.

    /// Compare all members for value equality.
    /// @param other Value to compare.
    bool operator==(const SelectionRange& other) const = default;
  };

  /// Effective B/I/U formatting for the active typing position.
  struct ActiveStyle {
    bool bold = false;
    bool italic = false;
    bool underline = false;
  };

  /// Drag-to-create preview chrome (document space): the live box being
  /// dragged out, the first text baseline it would create (one default font
  /// size below the box top, clamped into the box), and an I-beam marker at
  /// the future caret position. Distinct from the selection marquee so the
  /// gesture reads as "creating a text box".
  struct DragPreviewChrome {
    /// The live drag rectangle.
    Box2d boxDoc;
    /// First-baseline segment endpoints (left, right - inset from the frame).
    Vector2d baselineStartDoc;
    Vector2d baselineEndDoc;
    /// I-beam bar endpoints at the future caret position (top, bottom).
    Vector2d ibeamTopDoc;
    Vector2d ibeamBottomDoc;
  };

  /// Begin a gesture: a press on the session frame's transform handles
  /// starts a frame resize (reflow - glyphs never scale) or a rotate; a
  /// click inside the session's text moves the caret (clicks inside the
  /// frame but off every glyph land the caret at the end); otherwise commit
  /// any active session, then either open an editing session on the
  /// existing `<text>` under the click (caret at the clicked character) or
  /// start a box drag on empty canvas.
  void onMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                   MouseModifiers modifiers) override;

  /// Extend the box drag or the active frame gesture.
  void onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld) override;

  /// Finish the gesture: a drag creates box text and a double-click places
  /// point text, opening the editing session with the caret at the start; a
  /// plain click on empty canvas creates nothing. Releasing a frame gesture
  /// keeps the editing session open.
  void onMouseUp(EditorApp& editor, const Vector2d& documentPoint) override;

  /// True while an in-canvas editing session (with caret) is active.
  [[nodiscard]] bool isEditing() const { return state_ == State::Editing; }

  /// A text editing session owns the edit keys, which act on its text.
  [[nodiscard]] bool ownsKeyboard() const override { return isEditing(); }
  /// True while a text-box drag is in progress.
  [[nodiscard]] bool isDraggingBox() const { return state_ == State::DraggingBox; }
  /// True while a frame handle gesture (frame resize or rotate) is active.
  /// The editing session stays open underneath it.
  [[nodiscard]] bool isAdjustingFrame() const { return frameGesture_ != FrameGesture::None; }
  /// True while the active frame gesture is a rotate (subset of
  /// `isAdjustingFrame`); drives the rotate cursor during the drag.
  [[nodiscard]] bool isRotatingFrame() const { return frameGesture_ == FrameGesture::Rotate; }
  /// True while the active frame gesture is a resize.
  [[nodiscard]] bool isResizingFrame() const { return frameGesture_ == FrameGesture::Resize; }
  /// True while a pointer gesture is extending a text selection.
  [[nodiscard]] bool isSelectingText() const { return selectingText_; }
  /// Corner of the active frame gesture, for cursor feedback.
  [[nodiscard]] SelectionTransformCorner frameCorner() const { return frameCorner_; }

  /// Hit-test the session frame's transform handles at @p documentPoint for
  /// hover cursor feedback: `Resize` over a corner handle, `Rotate` in the
  /// ring outside it, `None` elsewhere or when no session is editing. The
  /// test runs in the text's local space, so on a rotated frame the handle
  /// zones track the ORIENTED corners, not the axis-aligned envelope. Reads
  /// the session's computed ink bounds for point text - call only while the
  /// async render worker is idle. Hidden point-text chrome is not hit-testable.
  [[nodiscard]] SelectionTransformHandleIntent frameHandleIntentAt(const Vector2d& documentPoint,
                                                                   double pixelsPerDocUnit,
                                                                   bool includeRotate) const;
  /// The box being dragged, for drag-preview chrome.
  [[nodiscard]] const std::optional<Box2d>& dragBoxDoc() const { return dragBoxDoc_; }
  /// Text-box drag preview chrome (frame + first baseline + I-beam marker),
  /// or nullopt when no box drag has produced a live rectangle yet.
  [[nodiscard]] std::optional<DragPreviewChrome> dragPreviewChrome() const;

  /// Reveal point-text frame chrome after pointer movement. Box-text frames
  /// are always visible, so this is a no-op for them.
  void notifyPointerMoved(const Vector2d& documentPoint);

  /// Insert one code point at the caret.
  void insertCodepoint(EditorApp& editor, char32_t codepoint);
  /// Insert a frame's queued code points with one DOM synchronization.
  ///
  /// ImGui may deliver multiple characters in one input frame (paste, key
  /// repeat, or an input method). Batching them avoids rebuilding and flushing
  /// the text subtree once per code point.
  void insertCodepoints(EditorApp& editor, std::span<const char32_t> codepoints);
  /// Insert a hard line break at the caret.
  void insertNewline(EditorApp& editor);
  /// Delete the code point before the caret.
  void backspace(EditorApp& editor);
  /// Delete the code point after the caret.
  void deleteForward(EditorApp& editor);
  /// Move the caret, optionally extending the active range from its anchor.
  void moveCaret(EditorApp& editor, CaretMove move, bool extendSelection = false);
  /// Select the full logical contents of the active session.
  void selectAll();

  /// Toggle bold for subsequent typing or the selected character range.
  void toggleBold(EditorApp& editor);
  /// Toggle italic for subsequent typing or the selected character range.
  void toggleItalic(EditorApp& editor);
  /// Toggle underline for subsequent typing or the selected character range.
  void toggleUnderline(EditorApp& editor);
  /// Formatting shown by the toolbar while this tool owns the caret.
  [[nodiscard]] ActiveStyle activeStyle() const;

  /// Commit the active session as one undoable operation. An empty session
  /// deletes the created element, restoring the pre-session document and
  /// selection.
  ///
  /// @return true if a session was committed (or discarded-as-empty).
  bool commit(EditorApp& editor);

  /// Reset tool state without touching the document (tool destruction).
  void cancel() override;

  /// Caret + frame chrome for the active session, or nullopt when not
  /// editing. Reads the element's computed character geometry - call only
  /// while the async render worker is idle.
  [[nodiscard]] std::optional<EditingChrome> editingChrome(EditorApp& editor) const;

  /// Pure blink-phase math: true while the caret is in a visible half-period
  /// at @p secondsSincePhaseReset since the last caret-affecting edit.
  [[nodiscard]] static bool CaretBlinkVisibleAtPhase(double secondsSincePhaseReset);
  /// Pure blink-phase math: seconds from @p secondsSincePhaseReset until the
  /// caret's visibility next flips. Always in (0, kCaretBlinkHalfPeriodSeconds].
  [[nodiscard]] static double SecondsUntilCaretBlinkFlip(double secondsSincePhaseReset);

  /// True while the blinking caret is currently in its visible phase. Always
  /// true right after a caret-affecting edit (typing, caret movement, session
  /// open) because those reset the blink phase.
  [[nodiscard]] bool caretBlinkVisible() const;
  /// Seconds until the caret's blink phase next flips, or nullopt when no
  /// editing session is active. Feeds the shell's idle-wake schedule so blink
  /// redraws happen via overlay-chrome recapture only - the timed wake never
  /// forces a full-scene re-render.
  [[nodiscard]] std::optional<float> nextCaretBlinkWakeSeconds() const;
  /// Wake cadence while a point-text frame is fading after input.
  [[nodiscard]] std::optional<float> nextPointFrameFadeWakeSeconds() const;

  /// Logical content of the active session (hard breaks as '\n'); for tests.
  [[nodiscard]] const std::u32string& sessionContent() const { return content_; }
  /// Caret position in code points; for tests.
  [[nodiscard]] std::size_t caretIndex() const { return caretIndex_; }
  /// Active normalized text range, or nullopt for a collapsed caret.
  [[nodiscard]] std::optional<SelectionRange> selectionRange() const;

private:
  std::optional<svg::DocumentWriteAccess> tryEditingAccess(EditorApp& editor) const;
  enum class State {
    Idle,         //!< No session.
    DraggingBox,  //!< Mouse held, dragging out a text box.
    Editing,      //!< In-canvas editing session with caret.
  };

  /// Create the session `<text>` element (point or box) and enter Editing.
  void beginEditingSession(EditorApp& editor, const Vector2d& originDoc,
                           const std::optional<Box2d>& boxDoc);
  /// Open an editing session on an existing `<text>` element: reconstruct the
  /// logical content from its DOM children and place the caret at the clicked
  /// line position (@p documentPoint), or at the end when the click misses the
  /// text's line cells.
  void beginEditingSessionForExisting(EditorApp& editor, const svg::SVGTextElement& text,
                                      const Vector2d& documentPoint);
  void loadExistingTextContentAndStyles(const svg::SVGTextElement& text);
  void loadExistingTextGeometry(const svg::SVGTextElement& text);
  [[nodiscard]] bool handleEditingMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                                            MouseModifiers modifiers);
  void placeCaretFromPointer(std::size_t index, bool extendSelection);
  /// Caret index nearest @p documentPoint inside the session's text line
  /// cells, or nullopt when a click misses every line cell. When
  /// @p clampToNearestLine is true, points outside the line bounds clamp to
  /// the nearest caret position for continuous pointer selection.
  [[nodiscard]] std::optional<std::size_t> caretIndexAtPoint(const Vector2d& documentPoint,
                                                             bool clampToNearestLine = false) const;
  [[nodiscard]] std::optional<svg::DonnerController::TextOccurrenceGeometry>
  textOccurrenceGeometry() const;
  /// Delete the active text range and collapse the caret to its start.
  /// Returns true when content was removed.
  bool deleteSelection();
  /// Apply a B/I/U bit to the selection or the active typing style.
  void toggleStyle(EditorApp& editor, unsigned char bit);
  void clearInheritedUnderline(EditorApp& editor);
  /// Derive typing style from text adjacent to the caret after navigation.
  void updateActiveStyleFromCaret();
  /// The session frame in the text's local space: the authored box for box
  /// text, or the font em-box bounds for point text. Nullopt when no glyph
  /// geometry exists and no box is authored.
  [[nodiscard]] std::optional<Box2d> sessionFrameLocal() const;
  /// The frame currently presented for interaction: occurrence geometry while editing a focused
  /// use, otherwise the authored session frame.
  [[nodiscard]] std::optional<Box2d> visibleSessionFrameLocal() const;
  [[nodiscard]] std::optional<Box2d> visibleSessionFrameLocal(
      const std::optional<svg::DonnerController::TextOccurrenceGeometry>& occurrence) const;
  /// Frame eligible for resize/rotate handles. Hidden point frames still participate in caret
  /// placement but never begin a transform gesture.
  [[nodiscard]] std::optional<Box2d> interactiveSessionFrameLocal() const;
  [[nodiscard]] SelectionTransformHandleIntent frameHandleIntentAtFrame(
      const Vector2d& documentPoint, double pixelsPerDocUnit, bool includeRotate,
      const Box2d& frameLocal) const;
  /// Start a frame resize/rotate when @p documentPoint lands on the session
  /// frame's transform handles. Returns true when a gesture began.
  bool beginFrameGestureAtPoint(const Vector2d& documentPoint, MouseModifiers modifiers);
  /// Advance the active frame gesture to @p documentPoint: resize rewrites
  /// only the UI-thread preview; rotate sets the element transform.
  void updateFrameGesture(EditorApp& editor, const Vector2d& documentPoint);
  /// Commit the current resize preview to DOM attributes and rewrap once.
  void commitFrameResize(EditorApp& editor);
  /// Rebuild the element's content from `content_` (single text node for one
  /// line; one `<tspan>` per line otherwise), wrapping box text to the box
  /// width using measured character advances. Flushes so subsequent
  /// character-geometry reads see the new content.
  void syncContentToDom(EditorApp& editor);
  void rebuildDomFromLines(EditorApp& editor, const std::vector<std::u32string>& lines);
  void appendStyledLine(EditorApp& editor, svg::SVGDocument& document,
                        const std::vector<std::u32string>& lines, std::size_t lineIndex,
                        std::size_t logicalOffset, double lineHeight);
  void appendStyleRun(EditorApp& editor, svg::SVGDocument& document,
                      const std::vector<std::u32string>& lines, std::size_t lineIndex,
                      const std::u32string& visible, std::size_t runStart, std::size_t runEnd,
                      unsigned char style, double lineHeight);
  void applyStyleRunAttributes(svg::SVGTSpanElement& tspan, unsigned char style) const;
  /// Greedy-wrap `content_` into display lines: hard breaks always split;
  /// box text also splits at word boundaries when the measured line width
  /// exceeds the box. Returns the caret's (line, column) as a side effect of
  /// the display-line structure.
  [[nodiscard]] std::vector<std::u32string> displayLines(EditorApp& editor) const;
  /// Measured widths for each code point of `content_` (excluding '\n'),
  /// from the flushed element's character geometry; empty when unavailable.
  [[nodiscard]] std::vector<double> measureCharacterWidths(EditorApp& editor) const;
  /// Map the caret index into (displayLine, column) against `lines`.
  [[nodiscard]] std::pair<std::size_t, std::size_t> caretLineColumn(
      const std::vector<std::u32string>& lines) const;
  /// Record the pre-session source baseline for the single session undo.
  void beginSessionUndo(EditorApp& editor);
  /// Restart the caret blink phase (caret becomes visible immediately).
  /// Called on every caret-affecting edit.
  void resetCaretBlinkPhase() { caretBlinkPhaseStart_ = std::chrono::steady_clock::now(); }
  /// Start fading point-text frame chrome after a content edit.
  void hidePointFrameAfterTyping();
  /// Current point-frame opacity, including an in-progress fade.
  [[nodiscard]] float pointFrameOpacity() const;

  /// Active frame handle gesture (session stays in Editing underneath).
  enum class FrameGesture {
    None,    //!< No frame gesture.
    Resize,  //!< Corner handle drag resizes the frame (reflow, never scale).
    Rotate,  //!< Rotate ring drag rotates the element.
  };

  State state_ = State::Idle;
  FrameGesture frameGesture_ = FrameGesture::None;
  /// Grabbed corner for a frame resize.
  SelectionTransformCorner frameCorner_ = SelectionTransformCorner::BottomRight;
  /// Frame rect (text-local space) captured at frame-gesture start.
  Box2d frameStartLocal_ = Box2d(Vector2d::Zero(), Vector2d::Zero());
  /// `documentFromText_` captured at frame-gesture start; the live value
  /// changes under a rotate.
  Transform2d frameStartDocumentFromText_;
  /// Element transform captured at rotate start.
  Transform2d rotateStartTransform_;
  /// Pointer angle around the frame center at rotate start (radians).
  double rotateStartAngleRadians_ = 0.0;
  /// Frame center (document space) the rotate pivots around.
  Vector2d rotateCenterDoc_ = Vector2d::Zero();
  /// The session's `<text>` element (valid in Editing).
  std::optional<svg::SVGTextElement> sessionText_;
  EditorApp* sessionEditor_ = nullptr;  //!< Editor owning the active synchronous session.
  /// True when the session created its `<text>` element (a click-away with
  /// empty content silently deletes it); false when the session edits an
  /// existing element (emptying it deletes it as an undoable edit).
  bool createdBySession_ = true;
  /// Maps the session text's local coordinates (where the `x`/`y`
  /// attributes, character geometry, and box dimensions live) into document
  /// space. Identity for elements the session creates; the element's
  /// `elementFromWorld()` when editing existing (possibly transformed) text.
  Transform2d documentFromText_;
  /// Box frame for box text (text-local space); absent for point text.
  std::optional<Box2d> boxText_;
  /// Live drag rectangle while in DraggingBox.
  std::optional<Box2d> dragBoxDoc_;
  Vector2d dragStartDoc_ = Vector2d::Zero();
  double dragToleranceDoc_ = kBoxDragScreenTolerance;
  /// True when the buffered mouse-down was a double-click: releasing without
  /// a box drag places point text instead of doing nothing.
  bool pendingDoubleClick_ = false;
  /// Text origin in the session text's local space: `x` attribute and
  /// first-line baseline `y` attribute.
  Vector2d originText_ = Vector2d::Zero();
  /// Logical content with '\n' hard breaks, in code points.
  std::u32string content_;
  /// Effective B/I/U bits per code point, including hard breaks.
  std::vector<unsigned char> characterStyles_;
  /// Formatting inherited from the root <text> element.
  unsigned char baseStyle_ = 0;
  /// Formatting applied to newly inserted characters.
  unsigned char activeStyle_ = 0;
  /// Caret position in code points (0..content_.size()).
  std::size_t caretIndex_ = 0;
  /// Fixed end of an active range. The moving end is `caretIndex_`.
  std::optional<std::size_t> selectionAnchorIndex_;
  /// Pointer-down is extending a range inside the active session.
  bool selectingText_ = false;
  /// Font size in document units (drives baseline offset and line height).
  double fontSize_ = kDefaultFontSize;
  /// Cached per-code-point widths from the last sync, for wrapping.
  std::vector<double> cachedCharWidths_;
  /// Pre-session source for the single finalize undo entry.
  std::optional<std::string> sessionBeforeSource_;
  /// Selection to restore when an empty session is discarded.
  std::vector<svg::SVGElement> previousSelection_;
  /// Start of the current caret blink phase; reset on every caret-affecting
  /// edit so the caret is visible immediately after input.
  std::chrono::steady_clock::time_point caretBlinkPhaseStart_{};
  /// Point text starts with hidden frame chrome. Pointer movement reveals it;
  /// typing starts a short fade back to hidden.
  bool pointFrameVisible_ = false;
  std::optional<std::chrono::steady_clock::time_point> pointFrameFadeStart_;
  /// Pointer position that opened or last revealed a point-text session.
  /// Prevents placement-gesture mouse delta from revealing the frame in the
  /// same frame the session starts.
  std::optional<Vector2d> pointFramePointerAnchorDoc_;
};

}  // namespace donner::editor
