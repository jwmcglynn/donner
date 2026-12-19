#pragma once
/// @file
/// Headless state and actions of the fill and stroke paint popup: the paint type row, the gradient
/// ramp with its stops, and the gradient options. The ImGui popup and the editor-control server
/// both drive it, so they share one path to the paint editing operations in
/// `PaintServerEditing.h`.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/css/Color.h"
#include "donner/editor/PaintServerEditing.h"

namespace donner::editor {

class EditorApp;

/// Distance below the ramp, in logical pixels, past which a dragged stop is removed on release.
inline constexpr float kGradientStopDetachDistance = 24.0f;

/// Undo label of a stop drag.
inline constexpr std::string_view kMoveGradientStopLabel = "Move gradient stop";

/// Undo label of a stop drag that ended with the stop pulled off the ramp.
inline constexpr std::string_view kRemoveGradientStopLabel = "Remove gradient stop";

/**
 * Text that explains why a paint is read-only, for display in the popup.
 *
 * @param reason Read-only reason.
 */
[[nodiscard]] std::string_view PaintReadOnlyReasonText(PaintReadOnlyReason reason);

/**
 * SVG source of the popup's gradient ramp preview: \p stops as a left-to-right linear gradient
 * over a transparency checkerboard. The ramp element has the id `ramp`.
 *
 * @param stops Stops to show, in order.
 * @param size Size of the preview in logical pixels.
 */
[[nodiscard]] std::string GradientRampPreviewSvg(std::span<const GradientStopDescription> stops,
                                                 Vector2d size);

/// Action the popup offers for a read-only paint.
enum class PaintReadOnlyAction : std::uint8_t {
  None,            ///< Nothing can make the paint editable from here.
  EditDefinition,  ///< Open the `<use>` definition that owns the paint.
  MakeLocalCopy,   ///< Fork the gradient into a local, editable copy.
};

/**
 * Popup state for one paint property of the editor selection.
 *
 * Every mutating call queues commands through the paint editing operations and returns their
 * result; the caller flushes the editor (`EditorApp::flushFrame` or the shell's equivalent) before
 * the next call, since each operation reads the applied document. Calls that span frames, such as
 * a stop drag or a slider drag, hold an undo gesture so the whole interaction is one undo step.
 */
class PaintPopupController {
public:
  /**
   * Re-read the selection's paint for \p property. Keeps the selected stop when it still exists
   * and the selection is unchanged. Drops a drag or continuous edit whose undo gesture was ended
   * elsewhere, and ends the gesture of a drag whose stop no longer exists.
   *
   * @param app Editor whose selection is shown.
   * @param property Active paint property.
   */
  void refresh(EditorApp& app, PaintProperty property);

  /// Paint described by the last \ref refresh.
  [[nodiscard]] const SelectionPaintDescription& description() const { return description_; }

  /// Property described by the last \ref refresh.
  [[nodiscard]] PaintProperty property() const { return property_; }

  /// Paint kind shown by the type row; \ref PaintKind::Mixed and \ref PaintKind::ReadOnly light no
  /// button.
  [[nodiscard]] PaintKind kind() const { return description_.paint.kind; }

  /// The gradient shown by the ramp, absent for solid, none, mixed and most read-only paints.
  [[nodiscard]] const std::optional<GradientDescription>& gradient() const {
    return description_.gradient;
  }

  /// Whether the ramp, stop and gradient controls may edit the shown gradient: every selected
  /// object shows the same gradient. Objects that show different gradients share no stops, so
  /// only the paint type applies to them together.
  [[nodiscard]] bool gradientEditable() const;

  /// Action offered for a read-only paint.
  [[nodiscard]] PaintReadOnlyAction readOnlyAction() const;

  /// Index of the selected stop, if any.
  [[nodiscard]] std::optional<std::size_t> selectedStop() const { return selectedStop_; }

  /**
   * Select stop \p index, or clear the stop selection.
   *
   * @param index Stop index in document order, or \c std::nullopt.
   */
  void selectStop(std::optional<std::size_t> index);

  /**
   * Set the paint type of the selection; one undo step.
   *
   * @param app Editor whose selection is edited.
   * @param kind None, Solid, LinearGradient or RadialGradient.
   */
  PaintEditResult setPaintType(EditorApp& app, PaintKind kind);

  /**
   * Add a stop at \p offset, colored like the ramp there, and select it; one undo step.
   *
   * @param app Editor whose selection is edited.
   * @param offset Offset in [0, 1].
   */
  PaintEditResult addStop(EditorApp& app, double offset);

  /**
   * Start dragging stop \p index: selects it and opens the drag's undo gesture.
   *
   * @param app Editor whose selection is edited.
   * @param index Stop index in document order.
   * @return False when the index is out of range or the gradient is not editable.
   */
  bool beginStopDrag(EditorApp& app, std::size_t index);

  /**
   * Move the dragged stop to \p offset. While \p detached, the stop keeps its last offset and is
   * removed when the drag ends, if the gradient has more than two stops.
   *
   * @param app Editor whose selection is edited.
   * @param offset Offset under the pointer, clamped to [0, 1].
   * @param detached Whether the pointer is pulled away from the ramp.
   */
  PaintEditResult dragStop(EditorApp& app, double offset, bool detached);

  /**
   * End the stop drag, removing the stop when it ended detached. The drag's edits are one undo
   * step.
   *
   * @param app Editor whose selection is edited.
   */
  PaintEditResult endStopDrag(EditorApp& app);

  /// Whether a stop drag is in progress.
  [[nodiscard]] bool draggingStop() const { return drag_.has_value(); }

  /// Whether the dragged stop is pulled off the ramp and will be removed on release; never for a
  /// gradient with two stops.
  [[nodiscard]] bool dragDetached() const { return drag_.has_value() && drag_->detached; }

  /**
   * Remove stop \p index; a gradient keeps at least two stops. One undo step.
   *
   * @param app Editor whose selection is edited.
   * @param index Stop index in document order.
   */
  PaintEditResult removeStop(EditorApp& app, std::size_t index);

  /**
   * Open an undo gesture for a control that edits over several frames, such as a color picker or
   * a slider being dragged. No-op when one is open. A selection change ends the edit, and the
   * control may not edit again until \ref endContinuousEdit reports it released.
   *
   * @param app Editor whose selection is edited.
   * @param label Undo label.
   * @param control Id of the control, such as its ImGui id, or 0 when there is none.
   * @return False when the control's edit was ended by a selection change and it must not edit.
   */
  bool beginContinuousEdit(EditorApp& app, std::string label, std::uint32_t control = 0);

  /// Close the gesture opened by \ref beginContinuousEdit, once its control is released.
  void endContinuousEdit(EditorApp& app);

  /// Whether a continuous edit is open.
  [[nodiscard]] bool continuousEditOpen() const { return continuousEdit_; }

  /// Whether a selection change ended a continuous edit whose control is still held.
  [[nodiscard]] bool continuousEditDropped() const { return droppedControl_.has_value(); }

  /// Let the control whose edit a selection change ended edit again once it is released.
  /// @param activeControl Id of the control now held, or 0 when none is.
  void releaseDroppedControl(std::uint32_t activeControl);

  /**
   * Set the selected stop's color; its alpha is ignored.
   *
   * @param app Editor whose selection is edited.
   * @param color New color.
   */
  PaintEditResult setSelectedStopColor(EditorApp& app, css::RGBA color);

  /**
   * Set the selected stop's opacity.
   *
   * @param app Editor whose selection is edited.
   * @param opacity Opacity in [0, 1].
   */
  PaintEditResult setSelectedStopOpacity(EditorApp& app, double opacity);

  /**
   * Move the selected stop to \p offset, keeping it selected as it passes its neighbors.
   *
   * @param app Editor whose selection is edited.
   * @param offset Offset in [0, 1].
   */
  PaintEditResult setSelectedStopOffset(EditorApp& app, double offset);

  /**
   * Set the color of effective @p stop without changing stop selection.
   *
   * @param app Editor whose selection is edited.
   * @param stop Effective stop description from \ref gradient.
   * @param color New color.
   */
  PaintEditResult setStopColor(EditorApp& app, const GradientStopDescription& stop,
                               css::RGBA color);

  /**
   * Set the opacity of effective @p stop without changing stop selection.
   *
   * @param app Editor whose selection is edited.
   * @param stop Effective stop description from \ref gradient.
   * @param opacity Opacity in [0, 1].
   */
  PaintEditResult setStopOpacity(EditorApp& app, const GradientStopDescription& stop,
                                 double opacity);

  /**
   * Move effective @p stop, following it only when it is still selected.
   *
   * @param app Editor whose selection is edited.
   * @param stop Effective stop description from \ref gradient.
   * @param offset Offset in [0, 1].
   */
  PaintEditResult setStopOffset(EditorApp& app, const GradientStopDescription& stop, double offset);

  /// Reverse the stops; one undo step. Keeps the same stop selected.
  PaintEditResult reverse(EditorApp& app);

  /**
   * Angle of the shown linear gradient's vector in degrees, measured in its own units from the
   * positive x axis toward positive y, or \c std::nullopt for other paints and for endpoints that
   * depend on the viewport.
   */
  [[nodiscard]] std::optional<double> linearAngleDegrees() const;

  /**
   * Rotate the linear gradient's vector about its midpoint to \p degrees, keeping its length.
   *
   * @param app Editor whose selection is edited.
   * @param degrees New angle, as \ref linearAngleDegrees measures it.
   */
  PaintEditResult setLinearAngle(EditorApp& app, double degrees);

  /**
   * Set the spread method; one undo step.
   *
   * @param app Editor whose selection is edited.
   * @param spreadMethod New spread method.
   */
  PaintEditResult setSpreadMethod(EditorApp& app, svg::GradientSpreadMethod spreadMethod);

  /**
   * Set the radial gradient's focal point, keeping its center and radius, or remove it.
   *
   * @param app Editor whose selection is edited.
   * @param focal New focal point in the gradient's units, or \c std::nullopt for the center.
   */
  PaintEditResult setRadialFocalPoint(EditorApp& app, std::optional<Vector2d> focal);

  /// Fork a read-only gradient into an editable local copy; one undo step.
  PaintEditResult makeLocalCopy(EditorApp& app);

  /**
   * Open the `<use>` definition that owns the selection's paint, as the canvas does when the
   * instance is double-clicked.
   *
   * @param app Editor whose selection is a `<use>` instance.
   * @return True when the definition was opened.
   */
  bool editDefinition(EditorApp& app);

  /**
   * Restore the default paint: white fill and black stroke for new elements and for the selection,
   * switching gradients to solid paint first so that unused gradients are removed. One undo step.
   * Refused, with nothing changed, when the selection's fill or stroke is read-only.
   *
   * @param app Editor whose selection is edited.
   * @param flush Applies queued edits; called between the steps of the edit.
   * @return Applied when the selection changed, ReadOnly when refused, else NoChange.
   */
  PaintEditResult applyDefaultPaint(EditorApp& app, const std::function<void()>& flush);

private:
  /// The stop drag in progress.
  struct StopDrag {
    std::size_t index = 0;  ///< Current index of the dragged stop.
    bool detached = false;  ///< Whether the pointer is pulled off the ramp.
  };

  /// Prior stop identities and their indices after one queued edit flushes.
  struct PendingStopRemap {
    std::vector<std::uint64_t> priorIdentities;  ///< Logical identities before the edit.
    /// Post-edit index of each prior identity; no value for a removed stop.
    std::vector<std::optional<std::size_t>> currentIndices;
    std::size_t currentStopCount = 0;  ///< Expected post-edit stop count.
  };

  /// Forget a drag or continuous edit whose gesture ended elsewhere; end the drag of a stop that
  /// is gone. \p stopCount is the number of shown stops.
  void dropStaleGestures(EditorApp& app, std::size_t stopCount);

  /// Join the editor's undo gesture for a drag or continuous edit, opening one labeled \p label
  /// when none is open. A gesture opened elsewhere is joined but left for its owner to end.
  void joinGesture(EditorApp& app, std::string label);

  /// End the joined undo gesture if this popup opened it and it is still open.
  void endOwnGesture(EditorApp& app);

  /// Run \p edit when the shown gradient is editable, else refuse it.
  PaintEditResult editGradient(const std::function<PaintEditResult()>& edit);

  /// Index that stop \p index takes after moving to \p offset among the shown stops.
  [[nodiscard]] std::size_t indexAfterMove(std::size_t index, double offset) const;

  /// Current index of effective @p stop, or no index after an unrelated gradient change.
  [[nodiscard]] std::optional<std::size_t> stopIndex(const GradientStopDescription& stop) const;

  /// Reconcile stop elements after a queued insertion copied or reordered the gradient.
  void reconcileStopIdentities(bool selectionChanged);

  /// Assign fresh identities to new stops and expose every identity on the current gradient.
  void assignStopIdentities();

  /// Carry queued stop identities through the just-applied popup edit.
  void applyStopRemap(const PendingStopRemap& remap);

  /// Identity stop remap for the gradient currently described by the popup.
  [[nodiscard]] PendingStopRemap identityStopRemap() const;

  /// Remap for moving stop @p index to @p offset.
  [[nodiscard]] PendingStopRemap moveStopRemap(std::size_t index, double offset) const;

  /// Retain @p remap only when @p result applied a gradient edit.
  PaintEditResult retainStopRemap(PaintEditResult result, PendingStopRemap remap);

  SelectionPaintDescription description_;
  PaintProperty property_ = PaintProperty::Fill;
  std::optional<std::size_t> selectedStop_;
  std::optional<StopDrag> drag_;
  bool continuousEdit_ = false;
  /// Control of the open continuous edit, see \ref beginContinuousEdit.
  std::uint32_t continuousControl_ = 0;
  /// Control whose continuous edit a selection change ended while it was held.
  std::optional<std::uint32_t> droppedControl_;
  /// Undo gesture joined by the drag or continuous edit, see `EditorApp::undoGestureId`.
  std::uint64_t gestureId_ = 0;
  /// Whether this popup opened that gesture, and so ends it.
  bool openedGesture_ = false;
  /// Selection the selected stop belongs to.
  std::vector<svg::SVGElement> shownSelection_;
  /// Logical identities aligned with the currently described stops; bounded by their count.
  std::vector<std::uint64_t> stopIdentities_;
  /// DOM identities aligned with \ref stopIdentities_, detecting unrelated reconstruction.
  std::vector<svg::SVGElement> stopElements_;
  /// Monotonic source for nonzero logical stop identities.
  std::uint64_t nextStopIdentity_ = 0;
  /// Stop identities to reconcile after an applied edit's queued commands flush.
  std::optional<PendingStopRemap> pendingStopRemap_;
};

}  // namespace donner::editor
