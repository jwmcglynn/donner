#pragma once
/// @file
///
/// `ShapeTool` draws an ordinary SVG primitive (`<rect>`, `<circle>` or `<ellipse>`, `<line>`) by
/// dragging on the canvas. One class serves the Rectangle, Ellipse and Line tools, chosen by
/// \ref donner::editor::ShapeKind.

#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/Path.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/Tool.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/SVGElement.h"

namespace donner::editor {

/// The primitive a \ref ShapeTool draws.
enum class ShapeKind : std::uint8_t {
  Rectangle,  ///< `<rect>`, dragged corner to corner.
  Ellipse,    ///< `<circle>` when the radii are equal, else `<ellipse>`, dragged by its bounds.
  Line,       ///< `<line>`, dragged from end to end.
};

/// Ostream output operator for \ref ShapeKind, for test diagnostics.
std::ostream& operator<<(std::ostream& os, ShapeKind kind);

/**
 * Creates a shape by dragging. The drag goes from the press point to the pointer:
 * - Rectangle and Ellipse fill the box between the two points. Shift makes the box square, and
 *   Option draws from the press point as the center.
 * - Line runs between the two points. Shift constrains it to 45-degree steps.
 * - Holding Space moves the shape with the pointer instead of resizing it.
 *
 * A press where \ref EditorApp::insertionTarget offers no container starts nothing. A drag shorter
 * than \ref kMinimumDragPixels screen pixels, or one with no extent (a rectangle or ellipse along
 * one axis), creates nothing. Past that, the tool inserts the real element at the insertion
 * target, painted with the active fill, stroke and stroke width (a line gets no fill), selects it,
 * and updates its geometry on every frame of the drag. Coordinates are written in the parent's
 * user space, so a shape drawn inside a transformed group lands under the pointer. Release records
 * one undo step for the whole drag, or removes a shape left without extent; Escape during the drag
 * removes the shape, leaves no document change and no undo entry, and restores the selection the
 * drag started from.
 *
 * The tool writes only to the element it created, found again by its own place in the tree after
 * the document is reparsed; it never takes the selection for its shape. When that element is gone
 * (cut, deleted or replaced with the document), the drag ends. Pointer positions that are not
 * finite are ignored. A drag frame does not wait while another thread (the renderer) holds the
 * document: the frame's writes, and a release, wait for a later frame.
 */
class ShapeTool : public Tool {
public:
  /// Shortest drag, in screen pixels, that creates a shape.
  static constexpr double kMinimumDragPixels = 3.0;

  /// Geometry attributes of the element being drawn, in the parent's user space.
  struct Geometry {
    svg::ElementType type = svg::ElementType::Rect;  //!< Element that represents the shape.
    /// Attribute name and value pairs, in the order they are written.
    std::vector<std::pair<std::string, double>> attributes;

    /// Equality, so unchanged geometry is not rewritten.
    bool operator==(const Geometry&) const = default;
  };

  /// @param kind Primitive this tool draws.
  explicit ShapeTool(ShapeKind kind);

  /// The primitive this tool draws.
  [[nodiscard]] ShapeKind kind() const { return kind_; }

  /// Start a drag at `documentPoint`, first finishing a drag still in progress. Nothing is created
  /// until the drag passes \ref kMinimumDragPixels; nothing starts when there is no insertion
  /// target.
  void onMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                   MouseModifiers modifiers) override;

  /// Continue the drag with the modifiers of the most recent \ref onMouseDrag or press; hover is
  /// ignored.
  void onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld) override;

  /// Resize the shape to `documentPoint`, or move it with Space held, creating it once the drag
  /// passes \ref kMinimumDragPixels.
  void onMouseDrag(EditorApp& editor, const Vector2d& documentPoint,
                   const MouseModifiers& modifiers) override;

  /// Finish the drag, recording one undo step when a shape was created. While another thread holds
  /// the document the release waits: \ref hasActiveDrag stays true, and the next call completes it
  /// at this call's position.
  void onMouseUp(EditorApp& editor, const Vector2d& documentPoint) override;

  /// Escape during a drag removes the shape and restores the selection from before the drag. Other
  /// keys are consumed while the drag is in progress.
  ToolKeyResult onKeyDown(EditorApp& editor, ToolKey key) override;

  /// A drag owns the edit keys, so Delete cannot remove the shape mid-drag.
  [[nodiscard]] bool ownsKeyboard() const override { return pressed_; }

  /// Forget the drag without touching the document, as when the document is replaced.
  void cancel() override;

  /// True from the press until release or Escape.
  [[nodiscard]] bool hasActiveDrag() const override { return pressed_; }

  /// The crosshair, everywhere on the canvas.
  [[nodiscard]] std::optional<EditorCursor> hoverCursor(
      const EditorApp& editor, const Vector2d& documentPoint,
      const MouseModifiers& modifiers) const override;

  /// Commit a shape whose drag is still in progress, as a release at the last pointer position
  /// would.
  bool finishDraft(EditorApp& editor) override;

  /// True while the shape being drawn exists.
  [[nodiscard]] bool drawsLivePreview() const override { return element_.has_value(); }

  /// The shape's outline at the latest pointer position, in its own user space, while the drawn
  /// element is the sole selection.
  [[nodiscard]] std::shared_ptr<const Path> livePreviewGeometry(
      const EditorApp& editor) const override;

  /**
   * Geometry of a shape dragged from `start` to `end`, both in the parent's user space.
   *
   * @param kind Primitive to draw.
   * @param start Press point, the fixed corner or end, or the center with Option.
   * @param end Pointer position.
   * @param modifiers Shift constrains, Option draws from the center (Rectangle and Ellipse).
   */
  [[nodiscard]] static Geometry GeometryFor(ShapeKind kind, const Vector2d& start,
                                            const Vector2d& end, const MouseModifiers& modifiers);

  /// The outline of `geometry`, in the same user space.
  [[nodiscard]] static Path PathFor(const Geometry& geometry);

private:
  /// Create or update the shape for the current drag state. Without \p mayBlock, returns false
  /// and changes nothing while another thread holds the document.
  bool applyDrag(EditorApp& editor, bool mayBlock);
  /// Complete a release requested by \ref onMouseUp or \ref finishDraft, unless the document is
  /// held and \p mayBlock is false.
  void completeRelease(EditorApp& editor, bool mayBlock);
  /// Insert the shape at the editor's insertion target. Returns false when there is no target or
  /// the shape has no extent yet.
  bool createElement(EditorApp& editor);
  /// Queue writes for geometry that changed since the last write, replacing the element when the
  /// shape needs a different element type.
  void writeGeometry(EditorApp& editor);
  /// Remove the shape and restore the selection from before the drag.
  void removeShape(EditorApp& editor);
  /// Bring \ref element_ up to date with the current document. Returns false when the drawn
  /// element no longer exists.
  bool refreshElement(EditorApp& editor);
  /// Whether \p candidate is the drawn element: at its place in the tree, with its element type and
  /// last written geometry.
  [[nodiscard]] bool isDrawnElement(const svg::SVGElement& candidate) const;
  /// The geometry for the current drag state.
  [[nodiscard]] Geometry currentGeometry() const;
  /// Forget the drag state.
  void reset();

  ShapeKind kind_;
  bool pressed_ = false;
  /// Drag origin in document space; Space moves it with the pointer.
  Vector2d startDocument_ = Vector2d::Zero();
  /// Latest pointer position in document space.
  Vector2d pointerDocument_ = Vector2d::Zero();
  MouseModifiers modifiers_;
  /// The element being drawn, once the drag has created it.
  std::optional<svg::SVGElement> element_;
  /// Geometry last queued for \ref element_.
  Geometry writtenGeometry_;
  /// Maps document space into the user space of the element's parent.
  Transform2d parentFromDocument_;
  /// Document source before the shape was inserted, for the undo step.
  std::optional<std::string> sourceBefore_;
  /// Where the element was inserted: its parent and the child it went before. A circle and ellipse
  /// swap uses these while the insertion is still queued, when the element has no parent yet.
  std::optional<svg::SVGElement> insertParent_;
  std::optional<svg::SVGElement> insertReference_;
  /// The element's place in the tree, to find it again in a reparsed document.
  std::optional<AttributeWritebackTarget> place_;
  /// Document generation \ref element_ belongs to.
  std::uint64_t generation_ = 0;
  /// True once the element's insertion has been applied to the document.
  bool insertionFlushed_ = false;
  /// True once a release was requested; it completes when the document is free.
  bool releasePending_ = false;
  /// The selection when the drag started, restored when the shape is removed.
  std::vector<AttributeWritebackTarget> selectionBefore_;
};

}  // namespace donner::editor
