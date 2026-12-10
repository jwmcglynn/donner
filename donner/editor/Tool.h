#pragma once
/// @file
///
/// `Tool` is the abstract interface for editor pointer tools (Select,
/// future Path, future Node-edit, etc.). Tools observe the editor state via
/// the `EditorApp&` parameter and produce DOM mutations exclusively by
/// calling `EditorApp::applyMutation()` - they never touch the DOM directly.
///
/// Coordinates passed to tool methods are in **document space** (the same
/// coordinate system as the SVG canvas). Coordinate translation from
/// screen space happens at the main-loop layer using
/// `donner::editor::ViewportState`, so tools are insulated from the
/// viewport / pan / zoom state.

#include <cstdint>
#include <optional>
#include <ostream>

#include "donner/base/Path.h"
#include "donner/base/Utils.h"
#include "donner/base/Vector2.h"

namespace donner::editor {

class EditorApp;

/// Modifier-key state captured at the moment a mouse event was
/// dispatched. Tools use this for shift-add-to-selection, alt-clone,
/// etc. Default-constructed = no modifiers, which keeps existing
/// callsites that don't care about modifiers source-compatible.
struct MouseModifiers {
  /// Shift held - used by `SelectTool` to toggle/extend selection
  /// rather than replacing it, and by `PenTool` for 45-degree constraints.
  bool shift = false;
  /// Option/Alt held - used by transform handles to resize from center and
  /// by `PenTool` to break smooth-handle coupling.
  bool option = false;
  /// Cmd (macOS) / Ctrl held - used by `PenTool` to restrict a gesture to
  /// point editing (drag anchors/handles only, never place anchors).
  bool command = false;
  /// True when this mouse-down is the second click of a double-click - used
  /// by `TextTool` to start point text on empty canvas.
  bool doubleClick = false;
  /// Current viewport scale used for screen-pixel-stable hit testing.
  double pixelsPerDocUnit = 1.0;
};

/// Keys the editor offers to the active tool before applying its own shortcut for the key.
enum class ToolKey : std::uint8_t {
  Enter,   ///< Return or keypad Enter.
  Escape,  ///< Escape.
  Delete,  ///< Delete or Backspace.
};

/// Ostream output operator for \ref ToolKey, for test diagnostics.
inline std::ostream& operator<<(std::ostream& os, ToolKey key) {
  switch (key) {
    case ToolKey::Enter: return os << "ToolKey::Enter";
    case ToolKey::Escape: return os << "ToolKey::Escape";
    case ToolKey::Delete: return os << "ToolKey::Delete";
  }
  UTILS_UNREACHABLE();
}

/// Outcome of \ref Tool::onKeyDown.
enum class ToolKeyResult : std::uint8_t {
  Ignored,              ///< Not consumed; the editor applies its own handling for the key.
  Handled,              ///< Consumed without queuing a document mutation.
  HandledWithMutation,  ///< Consumed; the editor flushes the queued mutation and its overlay.
};

/// Ostream output operator for \ref ToolKeyResult, for test diagnostics.
inline std::ostream& operator<<(std::ostream& os, ToolKeyResult result) {
  switch (result) {
    case ToolKeyResult::Ignored: return os << "ToolKeyResult::Ignored";
    case ToolKeyResult::Handled: return os << "ToolKeyResult::Handled";
    case ToolKeyResult::HandledWithMutation: return os << "ToolKeyResult::HandledWithMutation";
  }
  UTILS_UNREACHABLE();
}

/// Transient on-canvas feedback a tool asks the editor to draw through Donner's overlay
/// renderer, in document coordinates. Previews never mutate the document.
struct ToolPreview {
  /// Outline of what the next click would create, if any.
  std::optional<Path> path;
  /// Point to highlight as the target of the next click, if any (for example the anchor a click
  /// would close the path on).
  std::optional<Vector2d> targetPoint;
};

/// Abstract editor pointer tool. Implementations are stateless across
/// document load (the editor recreates them on document change is fine
/// since `Tool` instances are cheap), but may carry per-drag state.
///
/// Beyond the pointer events, the editor queries the active tool through hooks whose default
/// implementations do nothing: \ref onKeyDown, \ref ownsKeyboard, \ref cancel and \ref preview.
class Tool {
public:
  Tool() = default;
  virtual ~Tool() = default;

  Tool(const Tool&) = delete;
  Tool& operator=(const Tool&) = delete;
  Tool(Tool&&) = delete;
  Tool& operator=(Tool&&) = delete;

  /// Mouse button (left) was pressed at `documentPoint`. `modifiers`
  /// captures the modifier-key state at the moment of the press;
  /// implementations that don't care can ignore it. Default arguments
  /// on virtuals are banned by the style guide, so callers that don't
  /// need modifier state should pass `MouseModifiers{}` explicitly.
  virtual void onMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                           MouseModifiers modifiers) = 0;

  /// Mouse moved to `documentPoint`. `buttonHeld` is true while the left
  /// button is down - i.e., this is a drag continuation rather than a
  /// hover.
  virtual void onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld) = 0;

  /// Mouse button was released at `documentPoint`.
  virtual void onMouseUp(EditorApp& editor, const Vector2d& documentPoint) = 0;

  /// A key was pressed while this tool is active, before the editor applies its own handling for
  /// that key.
  ///
  /// @param editor Editor state and mutation queue.
  /// @param key The pressed key.
  /// @return Whether the tool consumed the key, and whether it queued a document mutation.
  virtual ToolKeyResult onKeyDown(EditorApp& editor, ToolKey key) {
    (void)editor;
    (void)key;
    return ToolKeyResult::Ignored;
  }

  /// Whether the tool has a live session, such as a text edit or an unfinished pen path, that
  /// owns the keyboard's edit keys (Delete, Backspace, Enter, Escape and the arrows). While it
  /// does, no other part of the editor may act on those keys.
  [[nodiscard]] virtual bool ownsKeyboard() const { return false; }

  /// Abandon any in-progress gesture without touching the document. The editor calls this when
  /// the document is replaced, so no gesture state outlives the document it referred to.
  virtual void cancel() {}

  /// Hover preview for the pointer at `documentPoint` while no button is held, or nullopt to
  /// show none.
  ///
  /// @param documentPoint Pointer location in SVG document coordinates.
  /// @param modifiers Modifier-key state for the hover.
  [[nodiscard]] virtual std::optional<ToolPreview> preview(const Vector2d& documentPoint,
                                                           const MouseModifiers& modifiers) const {
    (void)documentPoint;
    (void)modifiers;
    return std::nullopt;
  }
};

}  // namespace donner::editor
