#pragma once
/// @file
///
/// `TextInspectorPanel` renders text-specific property controls in the editor
/// inspector area. It is shown only when the selection is exactly one
/// `<text>` element. Content edits are debounced into a single undoable
/// command (committed on focus loss or after a short idle), while the
/// style/position attributes are written through the SetAttribute mutation
/// seam.

#include <array>
#include <optional>
#include <string>
#include <string_view>

#include "donner/svg/SVGElement.h"

namespace donner::svg {
class FontCatalog;
}  // namespace donner::svg

namespace donner::editor {

class EditorApp;

/// Inspector section for a single selected `<text>` element.
class TextInspectorPanel {
public:
  /// Idle delay (seconds) after the last content keystroke before the pending
  /// content edit is committed as one undo entry.
  static constexpr double kContentCommitIdleSeconds = 0.5;

  /**
   * Render the Text section if the selection is exactly one `<text>` element.
   *
   * @param liveApp Live editor app for queuing mutations, or null while the
   *   renderer owns the document (renders nothing).
   * @param nowSeconds Monotonic time in seconds, used for content-edit
   *   debouncing. Pass `ImGui::GetTime()` from the shell.
   * @param fontCatalog Optional font catalog used to annotate the free-text
   *   font-family field with how it resolves (Embedded / System / Public Sans
   *   fallback). Pass null to skip the annotation.
   * @return true if a document mutation was queued this frame.
   */
  bool render(EditorApp* liveApp, double nowSeconds, const svg::FontCatalog* fontCatalog = nullptr);

private:
  /// Text of one field. An edit writes the whole value back, so it is never shortened.
  struct TextField {
    std::string text;
    bool active = false;   ///< The field had the keyboard focus when it was last drawn.
    bool changed = false;  ///< The user changed the text, and it is not written yet.
  };

  /// Forget edits in progress, for a newly selected element.
  void resetEdits();

  /// Fill the text fields from \p text, except a field that has the keyboard focus or a change that
  /// is not written yet.
  void refillIdleFields(const svg::SVGElement& text);

  /// Commit a pending debounced content edit, if any, as one SetTextContent
  /// command. An edit that changes nothing, or that would replace child elements, is dropped.
  /// Returns true if a command was queued.
  bool commitPendingContent(EditorApp& liveApp);

  /// Drop the typing in the attribute fields if Escape is pressed in a frame that does not draw
  /// them.
  void dropAttributeEditsOnEscape();

  /**
   * Draw the content field. A pause in the typing or the loss of the focus writes it, as one undo
   * entry. The field is read-only if \p text has child elements.
   *
   * @param liveApp Live editor app for queuing mutations.
   * @param text Element that the field shows.
   * @param nowSeconds Current time.
   * @return true if a document mutation was queued.
   */
  bool renderContentField(EditorApp& liveApp, const svg::SVGElement& text, double nowSeconds);

  /**
   * Draw the text field of an attribute, and write its change once the field has lost the keyboard
   * focus, also when it lost it in a frame that did not draw the panel. Escape drops the change.
   *
   * @param liveApp Live editor app for queuing mutations.
   * @param title Label of the field.
   * @param field Field to draw.
   * @param flags ImGui flags for the input.
   * @param undoLabel Label of the undo entry.
   * @param attrName Name of the attribute.
   * @return true if a document mutation was queued.
   */
  bool renderAttributeField(EditorApp& liveApp, const char* title, TextField& field, int flags,
                            std::string_view undoLabel, std::string_view attrName);

  /// Commit any in-progress color picker drag as a single undo entry.
  bool commitPendingColorEdits(EditorApp& liveApp);

  /// Element that the fields show.
  std::optional<svg::SVGElement> trackedElement_;

  TextField content_;
  TextField fontFamily_;
  TextField fontSize_;
  TextField strokeWidth_;

  std::array<float, 4> fillColor_{0.0f, 0.0f, 0.0f, 1.0f};
  std::array<float, 4> strokeColor_{0.0f, 0.0f, 0.0f, 1.0f};

  /// Captured pre-drag SVG source for coalescing Fill/Stroke color drags into one undo entry.
  std::optional<std::string> fillDragBeforeSource_;
  std::optional<std::string> strokeDragBeforeSource_;

  /// Time of the last content keystroke, for debouncing.
  double contentLastEditSeconds_ = 0.0;
};

}  // namespace donner::editor
