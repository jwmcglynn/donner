#include "donner/editor/PenTool.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/Path.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/UndoTimeline.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGSVGElement.h"

namespace donner::editor {

namespace {

// Close the contour when a click lands within this many logical (screen)
// pixels of the first anchor.
constexpr double kClosePointScreenTolerance = 6.0;

// Anchor/control-point hit tolerance in logical (screen) pixels - slightly
// larger than the drawn anchor (5 px) and control point (4 px) chrome so the
// targets stay grabbable at every zoom.
constexpr double kPointHitScreenTolerance = 6.0;

// Constrain `documentPoint` to the nearest 45-degree direction around
// `origin` by projecting it onto that direction - the cursor's travel along
// the constrained axis is preserved, matching standard design-tool Shift
// behavior.
Vector2d ConstrainTo45Degrees(const Vector2d& origin, const Vector2d& documentPoint) {
  const Vector2d delta = documentPoint - origin;
  const double length = std::hypot(delta.x, delta.y);
  if (length <= 1e-9) {
    return documentPoint;
  }

  constexpr double kStep = MathConstants<double>::kPi / 4.0;
  const int octant =
      static_cast<int>(((std::lround(std::atan2(delta.y, delta.x) / kStep) % 8) + 8) % 8);
  // Integer direction vectors keep axis/diagonal projections numerically exact
  // (no cos/sin round-off leaking into serialized path data).
  static constexpr std::array<Vector2d, 8> kDirections = {
      Vector2d(1.0, 0.0),  Vector2d(1.0, 1.0),   Vector2d(0.0, 1.0),  Vector2d(-1.0, 1.0),
      Vector2d(-1.0, 0.0), Vector2d(-1.0, -1.0), Vector2d(0.0, -1.0), Vector2d(1.0, -1.0),
  };
  const Vector2d direction = kDirections[static_cast<std::size_t>(octant)];
  return origin + direction * (delta.dot(direction) / direction.dot(direction));
}

bool PreviewPointFinite(const Vector2d& point) {
  return std::isfinite(point.x) && std::isfinite(point.y);
}

/// Hit-test parameters for path chrome that \p documentFromLocal places in the document.
EditablePathHitParams PointHitParams(const Transform2d& documentFromLocal,
                                     const MouseModifiers& modifiers) {
  return EditablePathHitParams{.documentFromLocal = documentFromLocal,
                               .pixelsPerDocUnit = modifiers.pixelsPerDocUnit,
                               .tolerancePixels = kPointHitScreenTolerance};
}

/// Whether pointer positions can be mapped back through \p documentFromLocal.
bool IsInvertible(const Transform2d& documentFromLocal) {
  const auto allFinite = [](const auto& coefficients) {
    return std::ranges::all_of(coefficients, [](double value) { return std::isfinite(value); });
  };
  const double determinant = documentFromLocal.determinant();
  return determinant != 0.0 && std::isfinite(determinant) && allFinite(documentFromLocal.data) &&
         allFinite(documentFromLocal.inverse().data);
}

}  // namespace

void PenTool::onMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                          MouseModifiers modifiers) {
  if (!editor.document().hasDocument()) {
    cancel();
    return;
  }

  flushPendingDrag(editor);
  dragPressDocumentPoint_ = documentPoint;
  if (activePath_.has_value()) {
    pressOnDraft(editor, documentPoint, modifiers);
    return;
  }

  if (std::optional<SelectedPath> selected = stateForSelectedPath(editor);
      selected.has_value() &&
      pressOnSelectedPath(editor, std::move(*selected), documentPoint, modifiers)) {
    return;
  }

  if (modifiers.command) {
    return;  // Point-edit only: never start a new path with Cmd/Ctrl held.
  }

  // A click that misses the selected path's points and segments starts a fresh
  // path. Only a click on the selected path's open endpoint (handled above)
  // resumes drafting it, so a just-committed path is never extended by an
  // unrelated click.
  startNewPath(editor, documentPoint);
}

void PenTool::pressOnDraft(EditorApp& editor, const Vector2d& documentPoint,
                           const MouseModifiers& modifiers) {
  const EditablePathHitParams hitParams = draftHitParams(modifiers);
  // Close-path wins over point editing for the first anchor - unless
  // Cmd/Ctrl explicitly restricts the gesture to point editing.
  if (!modifiers.command && shouldCloseAt(documentPoint, modifiers)) {
    closePath(editor, documentPoint, hitParams.toleranceDocument());
    return;
  }

  if (std::optional<EditablePointHit> hit = draft_.hitTestPoints(documentPoint, hitParams)) {
    beginPointDrag(*hit);
    // Alt/Option-click (no drag) on any anchor toggles corner/smooth;
    // otherwise a click (no drag) on the draft's last anchor retracts its
    // outgoing handle. Both resolve on mouse-up if no movement happened.
    pendingConvertAnchor_ = modifiers.option && hit->part == EditablePathPart::Anchor;
    pendingRetractLastAnchor_ =
        !pendingConvertAnchor_ && !editingExistingPath_ && isLastAnchorOfActiveSubpath(*hit);
    return;
  }

  if (modifiers.command) {
    return;  // Point-edit only: a miss never places an anchor.
  }

  if (std::optional<EditableSegmentHit> segmentHit =
          draft_.hitTestSegments(documentPoint, hitParams)) {
    // Clicking ON an existing segment inserts an anchor at the hit point,
    // splitting the segment without changing the rendered shape.
    insertAnchorAndDrag(editor, *segmentHit);
    return;
  }

  appendLine(editor, toLocal(constrainedPoint(documentPoint, modifiers)));
}

bool PenTool::pressOnSelectedPath(EditorApp& editor, SelectedPath selected,
                                  const Vector2d& documentPoint, const MouseModifiers& modifiers) {
  const EditablePathHitParams hitParams = PointHitParams(selected.documentFromLocal, modifiers);
  if (std::optional<EditablePointHit> hit = selected.path.hitTestPoints(documentPoint, hitParams)) {
    beginEditingSelectedPath(editor, std::move(selected), hit->anchor.subpath);
    beginPointDrag(*hit);
    // Alt/Option-click (no drag) toggles corner/smooth; a plain click (no
    // drag) on an open subpath's end resumes drafting from it.
    pendingConvertAnchor_ = modifiers.option && hit->part == EditablePathPart::Anchor;
    pendingResumeDraft_ = !pendingConvertAnchor_ && !contour().closed && !modifiers.command &&
                          isLastAnchorOfActiveSubpath(*hit);
    return true;
  }

  if (modifiers.command) {
    return false;
  }

  const std::optional<EditableSegmentHit> segmentHit =
      selected.path.hitTestSegments(documentPoint, hitParams);
  if (!segmentHit.has_value()) {
    return false;
  }
  // Clicking ON a segment of the selected committed path inserts an anchor at
  // the hit point as a self-contained point-edit session.
  beginEditingSelectedPath(editor, std::move(selected), segmentHit->from.subpath);
  insertAnchorAndDrag(editor, *segmentHit);
  return true;
}

void PenTool::insertAnchorAndDrag(EditorApp& editor, const EditableSegmentHit& hit) {
  const EditableAnchorRef inserted = draft_.insertAnchor(hit);
  rebuildActivePathData();
  commitActivePathData(editor);
  beginPointDrag(EditablePointHit{.anchor = inserted});
}

bool PenTool::isLastAnchorOfActiveSubpath(const EditablePointHit& hit) const {
  return hit.part == EditablePathPart::Anchor && hit.anchor.subpath == activeSubpath_ &&
         hit.anchor.anchor + 1u == contour().anchors.size();
}

void PenTool::setDocumentFromLocal(const Transform2d& documentFromLocal) {
  documentFromLocal_ = documentFromLocal;
  // An exact identity keeps untransformed paths free of inverse round-off.
  localFromDocument_ = documentFromLocal.isIdentity() ? Transform2d() : documentFromLocal.inverse();
}

Vector2d PenTool::toLocal(const Vector2d& documentPoint) const {
  return localFromDocument_.transformPosition(documentPoint);
}

Vector2d PenTool::toDocument(const Vector2d& point) const {
  return documentFromLocal_.transformPosition(point);
}

EditablePathHitParams PenTool::draftHitParams(const MouseModifiers& modifiers) const {
  return PointHitParams(documentFromLocal_, modifiers);
}

EditablePath PenTool::EmptyDraft() {
  return EditablePath(std::vector<EditableSubpath>(1));
}

PenTool::DragMode PenTool::DragModeFor(EditablePathPart part) {
  switch (part) {
    case EditablePathPart::Anchor: return DragMode::MoveAnchor;
    case EditablePathPart::InHandle: return DragMode::MoveInHandle;
    case EditablePathPart::OutHandle: return DragMode::MoveOutHandle;
  }
  return DragMode::None;
}

void PenTool::beginEditingSelectedPath(EditorApp& editor, SelectedPath selected,
                                       std::size_t subpath) {
  // The point-edit session finalizes into one undoable command on mouse-up.
  beginPenSession(editor);
  activePath_ = selected.element;
  sessionUndoAnchor_ = selected.element;
  sessionCreatedPath_ = false;
  editingExistingPath_ = true;
  draft_ = std::move(selected.path);
  activeSubpath_ = subpath;
  sessionStartAnchorCount_ = contour().anchors.size();
  setDocumentFromLocal(selected.documentFromLocal);
  startPoint_ = contour().anchors.front().point;
  currentPoint_ = contour().anchors.back().point;
  rebuildActivePathData();
}

void PenTool::onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld) {
  onMouseMove(editor, documentPoint, buttonHeld, MouseModifiers{});
}

bool PenTool::shouldSampleDragAt(const Vector2d& documentPoint) const {
  return dragMode_ == DragMode::NewAnchorHandles || draggedAnchorChanged_ ||
         !AreCoincident(documentPoint, dragPressDocumentPoint_);
}

void PenTool::onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld,
                          MouseModifiers modifiers, bool deferCommit) {
  if (!buttonHeld || dragMode_ == DragMode::None || !shouldSampleDragAt(documentPoint)) {
    return;
  }

  if (pendingDragRelease_.has_value()) {
    return;
  }
  lastDragModifiers_ = modifiers;
  const bool changed = dragMode_ == DragMode::NewAnchorHandles
                           ? updateDraggedAnchor(documentPoint, /*breakSymmetry=*/modifiers.option,
                                                 /*constrainAngle=*/modifiers.shift)
                           : updatePointDrag(documentPoint, modifiers);
  if (changed) {
    if (!pendingDragCommit_) {
      pendingDragSelection_ = editor.selectedElement();
      pendingDragGeneration_ = editor.document().documentGeneration();
    }
    pendingDragCommit_ = true;
  }
  if (!deferCommit) {
    flushPendingDrag(editor);
  }
}

void PenTool::flushPendingDrag(EditorApp& editor) {
  if (!pendingDragCommit_ && !pendingDragRelease_.has_value()) {
    return;
  }
  if (pendingDragGeneration_ != editor.document().documentGeneration() ||
      pendingDragSelection_ != editor.selectedElement()) {
    cancel();
    return;
  }
  if (pendingDragCommit_) {
    pendingDragCommit_ = false;
    commitActivePathData(editor);
    if (dragMode_ == DragMode::NewAnchorHandles) {
      draggedAnchorChanged_ = false;
    }
  }
  if (const auto release = std::exchange(pendingDragRelease_, std::nullopt)) {
    onMouseUp(editor, *release);
  }
}

void PenTool::deferMouseUp(EditorApp& editor, const Vector2d& documentPoint) {
  if (pendingDragRelease_.has_value()) {
    return;
  }
  onMouseMove(editor, documentPoint, true, lastDragModifiers_, true);
  if (!pendingDragCommit_) {
    pendingDragSelection_ = editor.selectedElement();
    pendingDragGeneration_ = editor.document().documentGeneration();
  }
  pendingDragRelease_ = documentPoint;
}

std::shared_ptr<const Path> PenTool::previewPathForSelection(const EditorApp& editor) const {
  if (!editor.hasDocument() || !activePath_.has_value() ||
      std::optional<svg::SVGElement>(*activePath_) != editor.selectedElement() ||
      ((pendingDragCommit_ || pendingDragRelease_.has_value()) &&
       (pendingDragGeneration_ != editor.document().documentGeneration() ||
        pendingDragSelection_ != editor.selectedElement()))) {
    return nullptr;
  }
  return previewPath();
}

void PenTool::appendPreviewSegment(PathBuilder& builder, const EditableAnchor& previous,
                                   const EditableAnchor& current) const {
  if (!PreviewPointFinite(current.point) ||
      !PreviewPointFinite(previous.outHandle.value_or(previous.point)) ||
      !PreviewPointFinite(current.inHandle.value_or(current.point))) {
    builder.rejectRemainingCommands();
    return;
  }
  if (EditablePath::IsCubicSegment(previous, current)) {
    builder.curveTo(previous.outHandle.value_or(previous.point),
                    current.inHandle.value_or(current.point), current.point);
  } else {
    builder.lineTo(current.point);
  }
}

void PenTool::appendPreviewClosingSegment(PathBuilder& builder,
                                          const EditableSubpath& subpath) const {
  const std::vector<EditableAnchor>& anchors = subpath.anchors;
  if (anchors.size() > 1 && EditablePath::IsCubicSegment(anchors.back(), anchors.front())) {
    ++previewWork_;
    appendPreviewSegment(builder, anchors.back(), anchors.front());
  }
  builder.closePath();
}

std::shared_ptr<const Path> PenTool::previewPath() const {
  if (!activePath_.has_value()) {
    return nullptr;
  }
  if (!previewDirty_) {
    return previewGeometry_;
  }
  previewDirty_ = false;
  previewGeometry_.reset();
  std::size_t anchorCount = 0;
  for (const EditableSubpath& subpath : draft_.subpaths()) {
    anchorCount += subpath.anchors.size();
  }
  if (anchorCount == 0u || anchorCount > kMaximumPreviewPoints) {
    return nullptr;
  }
  PathBuilder builder(kMaximumPreviewPoints);
  for (const EditableSubpath& subpath : draft_.subpaths()) {
    if (!appendPreviewSubpath(builder, subpath)) {
      return nullptr;
    }
  }
  if (!builder.exceededMaximumPoints()) {
    previewGeometry_ = std::make_shared<const Path>(builder.build());
  }
  return previewGeometry_;
}

bool PenTool::appendPreviewSubpath(PathBuilder& builder, const EditableSubpath& subpath) const {
  const std::vector<EditableAnchor>& anchors = subpath.anchors;
  if (anchors.empty()) {
    return true;
  }
  ++previewWork_;
  if (!PreviewPointFinite(anchors.front().point)) {
    return false;
  }
  builder.moveTo(anchors.front().point);
  for (std::size_t i = 1; i < anchors.size(); ++i) {
    ++previewWork_;
    appendPreviewSegment(builder, anchors[i - 1], anchors[i]);
    if (builder.exceededMaximumPoints()) {
      return false;
    }
  }
  if (subpath.closed) {
    appendPreviewClosingSegment(builder, subpath);
  }
  return true;
}

void PenTool::onMouseUp(EditorApp& editor, const Vector2d& documentPoint) {
  onMouseMove(editor, documentPoint, true, lastDragModifiers_, true);
  flushPendingDrag(editor);
  switch (dragMode_) {
    case DragMode::None: return;

    case DragMode::NewAnchorHandles: {
      const bool changed =
          updateDraggedAnchor(documentPoint, /*breakSymmetry=*/lastDragModifiers_.option,
                              /*constrainAngle=*/lastDragModifiers_.shift);
      dragMode_ = DragMode::None;
      if (changed || draggedAnchorChanged_) {
        commitActivePathData(editor);
      }
      draggedAnchorChanged_ = false;
      if (pendingFinalizeOnRelease_) {
        // The drag was shaping the closing anchor's handles after a
        // close-path click; releasing the button ends the session.
        pendingFinalizeOnRelease_ = false;
        finalize(editor);
      }
      return;
    }

    case DragMode::MoveAnchor:
    case DragMode::MoveInHandle:
    case DragMode::MoveOutHandle: {
      const bool moved = draggedAnchorChanged_;
      dragMode_ = DragMode::None;
      draggedAnchorChanged_ = false;

      if (!moved && pendingResumeDraft_) {
        // Click on the open endpoint of a selected path: resume drafting from
        // it without adding an anchor. The point-edit session becomes a
        // regular append session (finalized on close/commit, not here).
        pendingResumeDraft_ = false;
        pendingRetractLastAnchor_ = false;
        editingExistingPath_ = false;
        currentPoint_ = contour().anchors.back().point;
        return;
      }

      if (!moved && pendingConvertAnchor_ && draft_.contains(dragAnchor_)) {
        toggleAnchorSmoothness(dragAnchor_);
        rebuildActivePathData();
        commitActivePathData(editor);
      } else if (!moved && pendingRetractLastAnchor_ && !contour().anchors.empty()) {
        // Retract only the OUTGOING handle: the segment into the anchor keeps
        // its curvature; the next segment starts straight.
        EditableAnchor& last = contour().anchors.back();
        if (last.hasOutHandle()) {
          last.outHandle.reset();
          rebuildActivePathData();
          commitActivePathData(editor);
        }
      }
      pendingResumeDraft_ = false;
      pendingRetractLastAnchor_ = false;
      pendingConvertAnchor_ = false;

      if (editingExistingPath_) {
        // Point edits on a committed path are self-contained sessions: one
        // undoable command per drag, then back to the not-drafting state.
        editingExistingPath_ = false;
        finalize(editor);
      }
      return;
    }
  }
}

void PenTool::cancel(EditorApp& editor) {
  // Escape/abort must leave the document AND the undo stack exactly as they
  // were before the pen session began. The session created exactly one new
  // `<path>` element (`activePath_`), so removing it restores the original
  // document without rewriting any existing geometry. DeleteElement is a soft
  // delete routed through the mutation seam: it detaches the element next flush
  // and records no undo entry, so the undo stack stays untouched.
  std::optional<svg::SVGElement> createdPath;
  if (sessionCreatedPath_ && activePath_.has_value()) {
    createdPath = *activePath_;
  }

  if (createdPath.has_value()) {
    editor.setSelection(std::nullopt);
    editor.applyMutation(EditorCommand::DeleteElementCommand(*createdPath));
  }

  cancel();
}

void PenTool::cancel() {
  activePath_.reset();
  draft_ = EmptyDraft();
  activeSubpath_ = 0;
  setDocumentFromLocal(Transform2d());
  startPoint_ = Vector2d::Zero();
  currentPoint_ = Vector2d::Zero();
  activePathData_.clear();
  pathDataDirty_ = false;
  previewDirty_ = true;
  previewGeometry_.reset();
  lastDragModifiers_ = {};
  pendingDragCommit_ = false;
  pendingDragRelease_.reset();
  pendingDragSelection_.reset();
  pendingDragGeneration_ = 0;
  dragMode_ = DragMode::None;
  draggedAnchorChanged_ = false;
  dragAnchor_ = {};
  dragStartAnchor_ = EditableAnchor{};
  dragStartAnchorSmooth_ = false;
  editingExistingPath_ = false;
  pendingRetractLastAnchor_ = false;
  pendingResumeDraft_ = false;
  pendingConvertAnchor_ = false;
  pendingFinalizeOnRelease_ = false;
  sessionBeforeSource_.reset();
  sessionUndoAnchor_.reset();
  sessionCreatedPath_ = false;
  sessionWrotePath_ = false;
  sessionStartAnchorCount_ = 0;
}

std::optional<PenTool::SelectedPath> PenTool::stateForSelectedPath(const EditorApp& editor) const {
  const std::vector<svg::SVGElement>& selection = editor.selectedElements();
  if (selection.size() != 1u) {
    return std::nullopt;
  }

  // §concurrent-dom: `isa`, `cast`, `SVGPathElement::d()` and `elementFromWorld()`
  // each resolve the selected element's EntityHandle, a raw ECS access. The live
  // editor keeps the document in ThreadingMode::ConcurrentDom, which requires the
  // calling thread to hold an access scope keyed to that element's own document
  // state; without it SVGElement's scoped-access release assert aborts the editor.
  // Scope the whole inspection off the selected element itself, with the write
  // scope the transform query needs (the OverlayRenderer idiom).
  const svg::SVGElement element = selection.front();
  // Selection stays inside the editing scope, so while a shared definition is edited through a
  // `<use>` instance the path is part of that definition, drawn on the canvas through the
  // instance's placement (identity otherwise), as new artwork is in `EditorApp::insertionTarget`.
  const Transform2d instanceFromSource = editor.focusedInstanceFromSource();
  std::optional<SelectedPath> selected = element.withWriteAccess(
      [&element, &instanceFromSource](svg::DocumentWriteAccess&,
                                      EntityHandle) -> std::optional<SelectedPath> {
        if (!element.isa<svg::SVGPathElement>()) {
          return std::nullopt;
        }
        const svg::SVGPathElement pathElement = element.cast<svg::SVGPathElement>();
        std::optional<EditablePath> path = EditablePath::Parse(std::string_view(pathElement.d()));
        if (!path.has_value()) {
          return std::nullopt;
        }
        return SelectedPath{
            .element = pathElement,
            .path = std::move(*path),
            .documentFromLocal = pathElement.elementFromWorld() * instanceFromSource};
      });
  if (!selected.has_value() || !IsInvertible(selected->documentFromLocal)) {
    return std::nullopt;
  }
  return selected;
}

Vector2d PenTool::constrainedPoint(const Vector2d& documentPoint,
                                   const MouseModifiers& modifiers) const {
  if (!modifiers.shift || contour().anchors.empty()) {
    return documentPoint;
  }

  return ConstrainTo45Degrees(toDocument(currentPoint_), documentPoint);
}

bool PenTool::shouldCloseAt(const Vector2d& documentPoint, const MouseModifiers& modifiers) const {
  if (contour().anchors.size() < 3u) {
    return false;
  }

  const double pixelsPerDocUnit = std::max(modifiers.pixelsPerDocUnit, 0.000001);
  const double toleranceDoc = kClosePointScreenTolerance / pixelsPerDocUnit;
  const Vector2d startDocument = toDocument(startPoint_);
  const double distance =
      std::hypot(documentPoint.x - startDocument.x, documentPoint.y - startDocument.y);
  return distance <= toleranceDoc;
}

void PenTool::startNewPath(EditorApp& editor, const Vector2d& documentPoint) {
  const std::optional<InsertionTarget> target = editor.insertionTarget();
  if (!target.has_value()) {
    return;
  }
  svg::SVGDocument& document = editor.document().document();

  // Capture the source baseline BEFORE queueing the first insert so the whole
  // pen session can later collapse into one undoable command.
  beginPenSession(editor);
  editor.rememberSelectionPaint();

  svg::SVGPathElement path = svg::SVGPathElement::Create(document);
  draft_ = EmptyDraft();
  activeSubpath_ = 0;
  // The new path's coordinates are its parent's user space, mapped like any existing path's.
  setDocumentFromLocal(target->documentFromParent);
  const Vector2d point = toLocal(documentPoint);
  contour().anchors.push_back(EditableAnchor{.point = point});
  rebuildActivePathData();
  path.setAttribute("d", activePathData());
  const ActivePaintStyle& paintStyle = editor.activePaintStyle();
  // Emit paint as a single inline `style` attribute (style="fill: ...; stroke: ...;
  // stroke-width: ...") rather than individual presentation attributes, so new
  // geometry round-trips through the source pane as CSS style like the rest of
  // the showcase content.
  path.setAttribute("style",
                    "fill: " + paintStyle.fill + "; stroke: " + paintStyle.stroke +
                        "; stroke-width: " + std::string(paintStyle.strokeWidth.toRcString()));

  startPoint_ = point;
  currentPoint_ = point;
  activePath_ = path;
  sessionUndoAnchor_ = path;
  sessionCreatedPath_ = true;
  beginDragLastAnchor();

  editor.applyMutation(
      EditorCommand::InsertElementCommand(target->parent, path, target->referenceElement));
  editor.setSelection(path);
}

const std::string& PenTool::activePathData() const {
  if (pathDataDirty_) {
    activePathData_ = draft_.toPathData();
    pathDataDirty_ = false;
    ++serializationCount_;
  }
  return activePathData_;
}

void PenTool::rebuildActivePathData() {
  pathDataDirty_ = true;
  previewDirty_ = true;
}

void PenTool::beginDragLastAnchor() {
  lastDragModifiers_ = {};
  const std::size_t anchorCount = contour().anchors.size();
  dragMode_ = anchorCount == 0u ? DragMode::None : DragMode::NewAnchorHandles;
  draggedAnchorChanged_ = false;
  dragAnchor_ = EditableAnchorRef{.subpath = activeSubpath_,
                                  .anchor = anchorCount == 0u ? 0u : anchorCount - 1u};
}

bool PenTool::updateDraggedAnchor(const Vector2d& documentPoint, bool breakSymmetry,
                                  bool constrainAngle) {
  if (dragMode_ != DragMode::NewAnchorHandles || !draft_.contains(dragAnchor_)) {
    return false;
  }

  // A close-path click that stays within its own hit tolerance is a plain
  // click, not a handle-shaping drag.
  if (pendingFinalizeOnRelease_ && !draggedAnchorChanged_ &&
      std::hypot(documentPoint.x - closeClickPoint_.x, documentPoint.y - closeClickPoint_.y) <=
          closeClickToleranceDoc_) {
    return false;
  }

  EditableAnchor& anchor = draft_.anchor(dragAnchor_);
  const Vector2d target =
      toLocal(constrainAngle ? ConstrainTo45Degrees(toDocument(anchor.point), documentPoint)
                             : documentPoint);
  const Vector2d delta = target - anchor.point;
  if (std::hypot(delta.x, delta.y) <= 1e-9) {
    return false;
  }

  // The outgoing handle always follows the mouse. With symmetry (default) the
  // incoming handle mirrors it through the anchor for a smooth node; Alt/Option
  // breaks that link so the incoming handle keeps whatever value it already had
  // (its previous segment's tangent) - the anchor becomes a corner with
  // mismatched handles. The first anchor only has an incoming segment to
  // mirror into once the contour is closed.
  EditableAnchor next{
      .point = anchor.point, .inHandle = anchor.inHandle, .outHandle = anchor.point + delta};
  if ((dragAnchor_.anchor > 0u || contour().closed) && !breakSymmetry) {
    next.inHandle = anchor.point - delta;
  }
  if (anchor.isCoincidentWith(next)) {
    return false;
  }

  anchor = next;
  draggedAnchorChanged_ = true;
  rebuildActivePathData();
  return true;
}

void PenTool::beginPointDrag(const EditablePointHit& hit) {
  lastDragModifiers_ = {};
  dragMode_ = DragModeFor(hit.part);
  dragAnchor_ = hit.anchor;
  dragStartAnchor_ = draft_.anchor(hit.anchor);
  draggedAnchorChanged_ = false;
  pendingRetractLastAnchor_ = false;
  pendingResumeDraft_ = false;

  // Smoothness at drag start decides handle coupling for the whole drag.
  dragStartAnchorSmooth_ = dragStartAnchor_.isSmooth();
}

bool PenTool::updatePointDrag(const Vector2d& documentPoint, const MouseModifiers& modifiers) {
  if (!draft_.contains(dragAnchor_)) {
    return false;
  }

  bool changed = false;
  if (dragMode_ == DragMode::MoveAnchor) {
    const Vector2d target = toLocal(
        modifiers.shift ? ConstrainTo45Degrees(toDocument(dragStartAnchor_.point), documentPoint)
                        : documentPoint);
    changed = draft_.moveAnchor(dragAnchor_, dragStartAnchor_, target - dragStartAnchor_.point);
  } else {
    const Vector2d anchorPoint = draft_.anchor(dragAnchor_).point;
    const Vector2d target =
        toLocal(modifiers.shift ? ConstrainTo45Degrees(toDocument(anchorPoint), documentPoint)
                                : documentPoint);
    const bool movingOut = dragMode_ == DragMode::MoveOutHandle;
    const std::optional<Vector2d>& startOpposite =
        movingOut ? dragStartAnchor_.inHandle : dragStartAnchor_.outHandle;

    // Aligned coupling: a smooth anchor keeps its handles collinear - the
    // opposite handle rotates with the drag while preserving its own length.
    // Alt/Option breaks the coupling so only the grabbed handle moves.
    std::optional<double> coupledOppositeLength;
    if (dragStartAnchorSmooth_ && !modifiers.option && startOpposite.has_value()) {
      coupledOppositeLength = std::hypot(startOpposite->x - dragStartAnchor_.point.x,
                                         startOpposite->y - dragStartAnchor_.point.y);
    }
    changed =
        draft_.moveHandle(dragAnchor_, movingOut ? EditableHandleSide::Out : EditableHandleSide::In,
                          target, coupledOppositeLength);
  }

  if (!changed) {
    return false;
  }
  draggedAnchorChanged_ = true;
  rebuildActivePathData();
  return true;
}

void PenTool::commitActivePathData(EditorApp& editor) {
  if (!activePath_.has_value()) {
    return;
  }

  // Re-resolve the active path against the live document before writing.
  //
  // A reparse can replace the document mid-session: the source sync queues one
  // when the source pane's text still differs from the document source after
  // the pen's edits are mirrored into it (DocumentSyncController), and a
  // source-pane edit does too. With a clean pane the mirrored edits leave the
  // document in place, so this is not every mutation. Such a reparse swaps
  // `document_` for a fresh one, which makes the entity handle cached in
  // `activePath_` (and in `sessionUndoAnchor_`) stale: it names an element in
  // the *previous* document, whose XML node has no source range in the new
  // source store. Queueing `SetAttribute("d")` against that stale handle makes
  // `setElementAttribute` fail to locate the element's source span and
  // re-serialize the `<path>` at the end of the document -- AFTER the root
  // `</svg>` -- so the shape never renders (the user-reported Pen bug).
  //
  // The editor keeps the *selection* fresh across that reparse (it re-resolves
  // selection targets against the new document), and the pen keeps its active
  // path as the sole selection. Adopt that fresh handle so the geometry write
  // and undo anchor target a valid, source-backed element -- exactly the path
  // that already works for the per-click commits.
  if (editor.selectedElements().size() == 1u) {
    // §concurrent-dom: `isa`/`cast` resolve the element's EntityHandle (a raw ECS
    // read). The live editor keeps the document in ThreadingMode::ConcurrentDom,
    // which requires a read-access scope keyed to the element's own document
    // state; scope the inspection off the selected element itself (the same
    // idiom the rest of PenTool uses) so the access marker matches.
    const svg::SVGElement selected = editor.selectedElements().front();
    const std::optional<svg::SVGPathElement> freshPath = selected.withReadAccess(
        [&selected](svg::DocumentReadAccess&, EntityHandle) -> std::optional<svg::SVGPathElement> {
          if (!selected.isa<svg::SVGPathElement>()) {
            return std::nullopt;
          }
          return selected.cast<svg::SVGPathElement>();
        });
    if (freshPath.has_value()) {
      activePath_ = *freshPath;
      if (sessionUndoAnchor_.has_value()) {
        sessionUndoAnchor_ = *freshPath;
      }
    }
  }

  editor.applyMutation(EditorCommand::SetAttributeCommand(*activePath_, "d", activePathData()));
  sessionWrotePath_ = true;
  editor.setSelection(*activePath_);
}

void PenTool::appendLine(EditorApp& editor, const Vector2d& point) {
  if (!activePath_.has_value()) {
    return;
  }

  contour().anchors.push_back(EditableAnchor{.point = point});
  currentPoint_ = point;
  rebuildActivePathData();
  commitActivePathData(editor);
  beginDragLastAnchor();
}

void PenTool::closePath(EditorApp& editor, const Vector2d& clickPoint, double toleranceDoc) {
  if (!activePath_.has_value()) {
    return;
  }

  contour().closed = true;
  rebuildActivePathData();
  commitActivePathData(editor);

  // Keep the session alive through the (still-held) close click: dragging
  // shapes the closing anchor's mirrored handles, and mouse-up finalizes.
  // A click that never leaves the hit tolerance around its own down-point
  // finalizes with the anchor untouched (the close click may land up to the
  // tolerance away from the exact anchor, which must not read as a drag).
  dragMode_ = DragMode::NewAnchorHandles;
  dragAnchor_ = EditableAnchorRef{.subpath = activeSubpath_};
  draggedAnchorChanged_ = false;
  pendingFinalizeOnRelease_ = true;
  closeClickPoint_ = clickPoint;
  closeClickToleranceDoc_ = toleranceDoc;
}

std::optional<Path> PenTool::previewSegmentPath(const Vector2d& documentPoint,
                                                const MouseModifiers& modifiers) const {
  if (!activePath_.has_value() || editingExistingPath_ || dragMode_ != DragMode::None ||
      contour().anchors.empty() || contour().closed) {
    return std::nullopt;
  }

  const EditableAnchor& last = contour().anchors.back();
  const Vector2d target = shouldCloseAt(documentPoint, modifiers)
                              ? startPoint_
                              : toLocal(constrainedPoint(documentPoint, modifiers));
  PathBuilder builder;
  builder.moveTo(last.point);
  if (last.hasOutHandle()) {
    builder.curveTo(*last.outHandle, target, target);
  } else {
    builder.lineTo(target);
  }
  return builder.build().transformed(documentFromLocal_);
}

PenHoverIntent PenTool::draftHoverIntent(const Vector2d& documentPoint,
                                         const MouseModifiers& modifiers,
                                         const EditablePathHitParams& hitParams) const {
  if (!modifiers.command && shouldCloseAt(documentPoint, modifiers)) {
    return PenHoverIntent::ClosePath;
  }
  if (draft_.hitTestPoints(documentPoint, hitParams)) {
    return PenHoverIntent::DragAnchor;
  }
  // Cmd/Ctrl restricts the gesture to point editing, so a miss does nothing;
  // the plain nib is the honest cursor for "this click will not land".
  if (!modifiers.command && draft_.hitTestSegments(documentPoint, hitParams)) {
    return PenHoverIntent::InsertAnchor;
  }
  return PenHoverIntent::PlaceAnchor;
}

PenHoverIntent PenTool::hoverIntentAt(const EditorApp& editor, const Vector2d& documentPoint,
                                      const MouseModifiers& modifiers) const {
  if (!editor.document().hasDocument()) {
    return PenHoverIntent::PlaceAnchor;
  }

  if (isDraggingAnchor()) {
    return PenHoverIntent::DragAnchor;
  }

  if (activePath_.has_value()) {
    return draftHoverIntent(documentPoint, modifiers, draftHitParams(modifiers));
  }

  const std::optional<SelectedPath> selected = stateForSelectedPath(editor);
  if (!selected.has_value()) {
    return PenHoverIntent::PlaceAnchor;
  }

  const EditablePathHitParams hitParams = PointHitParams(selected->documentFromLocal, modifiers);
  if (selected->path.hitTestPoints(documentPoint, hitParams)) {
    return PenHoverIntent::DragAnchor;
  }
  if (!modifiers.command && selected->path.hitTestSegments(documentPoint, hitParams)) {
    return PenHoverIntent::InsertAnchor;
  }
  return PenHoverIntent::PlaceAnchor;
}

bool PenTool::wouldCloseAt(const Vector2d& documentPoint, const MouseModifiers& modifiers) const {
  return activePath_.has_value() && !editingExistingPath_ && !contour().closed &&
         shouldCloseAt(documentPoint, modifiers);
}

void PenTool::toggleAnchorSmoothness(const EditableAnchorRef& ref) {
  if (draft_.anchor(ref).hasHandles()) {
    draft_.convertToCorner(ref);
  } else {
    draft_.convertToSmooth(ref);
  }
}

bool PenTool::removeLastAnchor(EditorApp& editor) {
  if (!activePath_.has_value() || editingExistingPath_ || dragMode_ != DragMode::None) {
    return false;
  }

  const std::size_t anchorCount = contour().anchors.size();
  if (anchorCount <= 1u) {
    endShortDraft(editor);
    return true;
  }

  draft_.removeAnchor(EditableAnchorRef{.subpath = activeSubpath_, .anchor = anchorCount - 1u});
  currentPoint_ = contour().anchors.back().point;
  rebuildActivePathData();
  commitActivePathData(editor);
  return true;
}

bool PenTool::commitOpenPath(EditorApp& editor) {
  // Enter / double-click / tool-switch commit of an in-progress open path.
  if (!activePath_.has_value() || !canCommitActiveSubpath()) {
    return false;
  }

  // A drag may still be shaping the final anchor's handles - or an existing
  // point - when commit fires.
  if (dragMode_ != DragMode::None) {
    dragMode_ = DragMode::None;
    if (draggedAnchorChanged_) {
      commitActivePathData(editor);
    }
    draggedAnchorChanged_ = false;
  }

  // A point-edit session on a committed path must not rewrite the path's
  // closed/open state - only the edited points - and a commit that lands
  // mid-close-drag keeps the just-closed contour closed. Finalize as-is.
  if (!editingExistingPath_ && !pendingFinalizeOnRelease_) {
    contour().closed = false;
  }
  pendingFinalizeOnRelease_ = false;
  // A resumed path that was never changed keeps its authored text and records no undo step.
  if (sessionCreatedPath_ || sessionWrotePath_ || pendingDragCommit_) {
    rebuildActivePathData();
    commitActivePathData(editor);
  }
  finalize(editor);
  return true;
}

void PenTool::beginPenSession(EditorApp& editor) {
  if (sessionBeforeSource_.has_value()) {
    return;  // Session already open - keep the original baseline.
  }
  if (editor.document().hasDocument() && editor.document().document().hasSourceStore()) {
    sessionBeforeSource_ = std::string(editor.document().document().source());
  }
}

void PenTool::finalize(EditorApp& editor) {
  // Defer one DocumentSource undo entry spanning the whole pen session
  // (baseline source -> finalized source) to the editor's next flushFrame().
  // The just-committed `SetAttribute` geometry is still queued; recording the
  // undo on the normal flush path keeps the source-sync writeback intact and
  // lets the entire pen session collapse into a single undoable command. Undo
  // therefore removes the whole pen path in one step, and redo restores it.
  // A session that wrote nothing leaves the pending undo slot to any other edit using it.
  if ((sessionCreatedPath_ || sessionWrotePath_) && sessionBeforeSource_.has_value() &&
      sessionUndoAnchor_.has_value()) {
    editor.recordDocumentSourceUndoOnNextFlush("Pen path", *sessionUndoAnchor_,
                                               *sessionBeforeSource_);
  }

  // Clear local draft state without rolling back the document - the queued
  // geometry is the committed path. (cancel() with no editor only resets the
  // tool's own fields.)
  cancel();
}

ToolKeyResult PenTool::onKeyDown(EditorApp& editor, ToolKey key) {
  // The keys this tool handles are exactly the ones it owns while a draft is live.
  if (!ownsKeyboard()) {
    return ToolKeyResult::Ignored;
  }
  switch (key) {
    case ToolKey::Enter:
      // Enter commits the in-progress open path without closing it.
      commitOpenPath(editor);
      return ToolKeyResult::HandledWithMutation;
    case ToolKey::Escape:
      // Escape commits like Enter, and undo is the discard mechanism; a draft too short to commit
      // is discarded.
      finishDraft(editor);
      return ToolKeyResult::HandledWithMutation;
    case ToolKey::Delete:
      // The draft path is the selection, so the key must not fall through to delete-selection.
      return removeLastAnchor(editor) ? ToolKeyResult::HandledWithMutation : ToolKeyResult::Handled;
  }
  return ToolKeyResult::Ignored;
}

bool PenTool::finishDraft(EditorApp& editor) {
  if (commitOpenPath(editor)) {
    return true;
  }
  if (!isDrafting()) {
    return false;
  }
  endShortDraft(editor);
  return true;
}

bool PenTool::canCommitActiveSubpath() const {
  // A new path needs at least one real segment; a lone anchor is not a path. An existing path's
  // lone anchor commits as it is, unless this session shortened that subpath to it.
  const std::size_t anchorCount = contour().anchors.size();
  return anchorCount >= 2u || (!sessionCreatedPath_ && sessionStartAnchorCount_ <= anchorCount);
}

void PenTool::endShortDraft(EditorApp& editor) {
  if (sessionCreatedPath_) {
    cancel(editor);
    return;
  }
  // A one-anchor subpath draws nothing; drop it when the path has others to keep.
  if (draft_.subpaths().size() > 1u) {
    draft_.subpaths().erase(draft_.subpaths().begin() +
                            static_cast<std::ptrdiff_t>(activeSubpath_));
    activeSubpath_ = 0;
    rebuildActivePathData();
    commitActivePathData(editor);
  }
  finalize(editor);
}

std::optional<ToolPreview> PenTool::preview(const Vector2d& documentPoint,
                                            const MouseModifiers& modifiers) const {
  if (!isDrafting() || isDraggingAnchor()) {
    return std::nullopt;
  }
  return ToolPreview{
      .path = previewSegmentPath(documentPoint, modifiers),
      .targetPoint = wouldCloseAt(documentPoint, modifiers)
                         ? std::make_optional(toDocument(startPoint_))
                         : std::nullopt,
  };
}

}  // namespace donner::editor
