#include "donner/editor/SelectTool.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "donner/base/RcString.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/LockState.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/editor/SelectionTransformHandles.h"
#include "donner/editor/UndoTimeline.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/internal/TransientTransform.h"

namespace donner::editor {

namespace {

constexpr double kDragThresholdDocUnits = 1.0;
constexpr double kDragThresholdSq = kDragThresholdDocUnits * kDragThresholdDocUnits;
constexpr double kMinScaleDenominator = 1e-9;
constexpr double kRedragHitSlopScreenPx = 2.0;

bool IsFinite(double value) {
  return std::isfinite(value);
}

bool IsFinite(const Transform2d& candidateDocumentFromDocument) {
  for (double value : candidateDocumentFromDocument.data) {
    if (!IsFinite(value)) {
      return false;
    }
  }
  return true;
}

Vector2d CenterOf(const Box2d& box) {
  return (box.topLeft + box.bottomRight) * 0.5;
}

/// The entity \p element names, read under document access. Called when a gesture starts, so the
/// drag preview can name its elements without resolving them against the registry later.
Entity EntityOf(const svg::SVGElement& element) {
  return element.withReadAccess(
      [](svg::DocumentReadAccess&, EntityHandle handle) { return handle.entity(); });
}

Transform2d DocumentFromParentTransform(const svg::SVGElement& element) {
  const std::optional<svg::SVGElement> parent = element.parentElement();
  if (!parent.has_value()) {
    return Transform2d();
  }

  return parent->isa<svg::SVGGraphicsElement>()
             ? parent->cast<svg::SVGGraphicsElement>().elementFromWorld()
             : Transform2d();
}

std::optional<Transform2d> ResizeTransform(const Box2d& startBounds,
                                           SelectionTransformCorner corner,
                                           const Vector2d& documentPoint, bool preserveAspectRatio,
                                           bool resizeFromCenter) {
  const Vector2d center = CenterOf(startBounds);
  const Vector2d startCorner = SelectionTransformCornerPoint(startBounds, corner);
  const Vector2d anchor =
      resizeFromCenter
          ? center
          : SelectionTransformCornerPoint(startBounds, OppositeSelectionTransformCorner(corner));
  const Vector2d startVector = startCorner - anchor;
  const Vector2d currentVector = documentPoint - anchor;
  if (std::abs(startVector.x) < kMinScaleDenominator ||
      std::abs(startVector.y) < kMinScaleDenominator) {
    return std::nullopt;
  }

  double scaleX = currentVector.x / startVector.x;
  double scaleY = currentVector.y / startVector.y;
  if (preserveAspectRatio) {
    const double uniformScale = std::abs(scaleX) >= std::abs(scaleY) ? scaleX : scaleY;
    scaleX = uniformScale;
    scaleY = uniformScale;
  }

  const Transform2d resizedDocumentFromStartDocument =
      TransformDocumentAroundPoint(anchor, Transform2d::Scale(scaleX, scaleY));
  if (!IsFinite(resizedDocumentFromStartDocument)) {
    return std::nullopt;
  }
  return resizedDocumentFromStartDocument;
}

std::optional<Transform2d> RotateTransform(const Vector2d& center, double startAngleRadians,
                                           const Vector2d& documentPoint) {
  const double angleDelta = AngleFromCenter(center, documentPoint) - startAngleRadians;
  const Transform2d rotatedDocumentFromStartDocument =
      TransformDocumentAroundPoint(center, Transform2d::Rotate(angleDelta));
  if (!IsFinite(rotatedDocumentFromStartDocument)) {
    return std::nullopt;
  }
  return rotatedDocumentFromStartDocument;
}

// Root groups are layers. Select the outermost group inside the current layer or edit scope.
svg::SVGElement GroupSelectionTarget(const svg::SVGElement& hit, const svg::SVGElement& root,
                                     const std::optional<svg::SVGElement>& scope,
                                     bool rootGroupsAreLayers = true) {
  const svg::SVGElement boundary = scope.value_or(root);
  if (hit == boundary) {
    return hit;
  }
  svg::SVGElement target = hit;
  for (auto parent = hit.parentElement(); parent && *parent != boundary;
       parent = parent->parentElement()) {
    if (parent->tryType() != svg::ElementType::G) {
      continue;
    }
    if (rootGroupsAreLayers && !scope && parent->parentElement() == root) {
      break;
    }
    target = *parent;
  }
  return target;
}

std::vector<Box2d> SelectionBoundsForEditor(const EditorApp& editor,
                                            std::span<const svg::SVGElement> selection) {
  const auto instanceFromSource = editor.focusedInstanceFromSource();
  if (editor.focusedUse()) {
    return SnapshotSelectionWorldBoundsForUse(
        selection, editor.focusedUse()->cast<svg::SVGGraphicsElement>(), instanceFromSource);
  }
  return SnapshotSelectionWorldBounds(selection);
}

/// True when \p selection is one element other than the document root. The root's bounds cover the
/// whole canvas, so re-dragging it from a press inside them would keep every click on the root and
/// no child could be selected from the canvas.
/// @param editor Editor owning the document.
/// @param selection Current selection.
bool IsSingleNonRootSelection(EditorApp& editor, std::span<const svg::SVGElement> selection) {
  return selection.size() == 1 && selection.front() != editor.document().document().svgElement();
}

bool SelectedElementContainsHit(const svg::SVGElement& selected, const svg::SVGElement& hit) {
  if (selected == hit) {
    return true;
  }
  for (const svg::SVGGeometryElement& geometry : CollectRenderableGeometry(selected)) {
    if (geometry == hit) {
      return true;
    }
  }
  for (const svg::SVGTextElement& text : CollectRenderableTextRoots(selected)) {
    if (text == hit) {
      return true;
    }
  }
  for (const svg::SVGImageElement& image : CollectRenderableImages(selected)) {
    if (image == hit) {
      return true;
    }
  }
  return false;
}

struct InlineStyleTransformBaseline {
  bool writesToInlineStyle = false;
  bool writesImportantInlineStyle = false;
  std::optional<RcString> sourceStyleAttributeValue;
};

InlineStyleTransformBaseline CaptureInlineStyleTransformBaseline(const svg::SVGElement& element) {
  const svg::internal::CssTransformCascade transformCascade =
      svg::internal::ClassifyCssCascadedTransform(element);
  const std::optional<RcString> sourceStyleAttributeValue = element.withReadAccess(
      [&element](svg::DocumentReadAccess&, EntityHandle) { return element.getAttribute("style"); });
  return InlineStyleTransformBaseline{
      .writesToInlineStyle = transformCascade != svg::internal::CssTransformCascade::None,
      .writesImportantInlineStyle =
          transformCascade == svg::internal::CssTransformCascade::Important,
      .sourceStyleAttributeValue = sourceStyleAttributeValue,
  };
}

}  // namespace

bool SelectTool::tryStartRedragOnSelected(EditorApp& editor, const Vector2d& documentPoint,
                                          MouseModifiers modifiers,
                                          std::span<const Box2d> selectionBoundsDoc,
                                          std::span<const Box2d> occludingBoundsDoc) {
  const auto& currentSelection = editor.selectedElements();
  if (!canStartSelectedRedrag(editor, modifiers, currentSelection)) {
    return false;
  }
  // Bounds are caller-supplied so this path is race-safe during a
  // busy render. EditorShell passes the pre-snapshotted bounds from
  // `SelectionBoundsCache::displayedBoundsDoc` (no live registry read);
  // `onMouseDown` passes a freshly-computed live snapshot (its caller has
  // already gated on `!isBusy()`).
  const double hitSlopDoc =
      modifiers.pixelsPerDocUnit > 0.0 ? kRedragHitSlopScreenPx / modifiers.pixelsPerDocUnit : 0.0;
  if (selectionBoundsDoc.empty() ||
      !selectionBoundsDoc.front().inflatedBy(hitSlopDoc).contains(documentPoint) ||
      !currentSelection.front().isa<svg::SVGGraphicsElement>()) {
    return false;
  }
  for (const Box2d& occludingBounds : occludingBoundsDoc) {
    if (occludingBounds.contains(documentPoint)) {
      return false;
    }
  }

  // Reuse the currently-selected element as the drag target.
  const svg::SVGElement element = currentSelection.front();
  if (IsLocked(element)) {
    return false;
  }
  const bool isGraphics =
      element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
        return element.isa<svg::SVGGraphicsElement>();
      });
  if (!isGraphics) {
    return false;
  }
  const svg::SVGGraphicsElement graphicsElement =
      element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
        return element.cast<svg::SVGGraphicsElement>();
      });
  const Transform2d primaryStartTransform = graphicsElement.transform();
  const auto primaryWritebackTarget = captureAttributeWritebackTarget(element);
  const std::optional<RcString> sourceTransformAttributeValue =
      element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
        return element.getAttribute("transform");
      });
  const InlineStyleTransformBaseline inlineStyle = CaptureInlineStyleTransformBaseline(element);

  // Reset any in-progress drag/marquee state before starting the new one
  // - mirrors `onMouseDown`'s prologue. A previous mouse-down without
  // a matching mouse-up means the user dragged off the window or a
  // tool switch happened mid-drag.
  dragState_.reset();
  marqueeState_.reset();

  dragState_ = DragState{
      .primary =
          PerElementDrag{
              .element = element,
              .entity = EntityOf(element),
              .startTransform = primaryStartTransform,
              .currentTransform = primaryStartTransform,
              .documentFromParent = DocumentFromParentTransform(element),
              .startDocumentFromElement = graphicsElement.elementFromWorld(),
              .writebackTarget = primaryWritebackTarget,
              .sourceTransformAttributeValue = sourceTransformAttributeValue,
              .writesToInlineStyle = inlineStyle.writesToInlineStyle,
              .writesImportantInlineStyle = inlineStyle.writesImportantInlineStyle,
              .sourceStyleAttributeValue = inlineStyle.sourceStyleAttributeValue,
          },
      .extras = {},
      .startDocumentPoint = documentPoint,
      .startBoundsDoc = CombinedSelectionBounds(selectionBoundsDoc),
      .generation = nextDragGeneration_++,
      .contentIdentity =
          PresentationIdentity{
              .documentGeneration = editor.document().documentGeneration(),
              .documentRevision = editor.document().document().handle()->revision(),
              .version = editor.document().currentFrameVersion(),
              .geometryRevision = editor.document().nonTransformRevision(),
              .fontResourceRevision = editor.document().fontResourceRevision()},
      .currentDocumentPoint = documentPoint,
      .committedDocumentPoint = documentPoint,
  };
  return true;
}

bool SelectTool::canStartSelectedRedrag(EditorApp& editor, MouseModifiers modifiers,
                                        std::span<const svg::SVGElement> selection) const {
  if (editor.focusedUse() || modifiers.shift || modifiers.doubleClick ||
      !IsSingleNonRootSelection(editor, selection)) {
    return false;
  }
  const auto& selected = selection.front();
  return directSelection_ ? selected.tryType() != svg::ElementType::G
                          : selectionTarget(editor, selected) == selected;
}

svg::SVGElement SelectTool::selectionTarget(const EditorApp& editor,
                                            const svg::SVGElement& hit) const {
  if (directSelection_) {
    return hit;
  }
  const auto& document = editor.document().document();
  return document.withReadAccess([&](svg::DocumentReadAccess&) {
    return GroupSelectionTarget(hit, document.svgElement(), editor.editingScope());
  });
}

bool SelectTool::clickHitsCurrentSelection(EditorApp& editor, const Vector2d& documentPoint,
                                           double pixelsPerDocUnit) const {
  const auto& currentSelection = editor.selectedElements();
  if (currentSelection.empty()) {
    return false;
  }

  const std::optional<svg::SVGGraphicsElement> hit =
      editor.hitTest(documentPoint, pixelsPerDocUnit);
  if (!hit.has_value()) {
    return false;
  }

  const svg::SVGElement hitElement = selectionTarget(editor, *hit);
  for (const svg::SVGElement& selected : currentSelection) {
    if (!IsLocked(selected) && SelectedElementContainsHit(selected, hitElement)) {
      return true;
    }
  }

  return false;
}

bool SelectTool::clickHitsImmediatelySelectableElement(EditorApp& editor,
                                                       const Vector2d& documentPoint,
                                                       double pixelsPerDocUnit) const {
  const std::optional<svg::SVGGraphicsElement> hit =
      editor.hitTest(documentPoint, pixelsPerDocUnit);
  return hit.has_value() && !IsLocked(*hit);
}

bool SelectTool::handleFocusDoubleClick(EditorApp& editor,
                                        const std::optional<svg::SVGElement>& hit) {
  if (!hit) {
    return editor.exitGroupEdit();
  }
  if (IsLocked(*hit)) {
    return false;
  }
  svg::SVGElement target = selectionTarget(editor, *hit);
  if (target.tryType() == svg::ElementType::Use) {
    return editor.enterUseEdit(target);
  }
  if (!directSelection_ && target == *hit && !editor.editingScope()) {
    // Single clicks select artwork within a layer. Double-click can isolate the layer itself.
    const auto& doc = editor.document().document();
    target = doc.withReadAccess([&](svg::DocumentReadAccess&) {
      return GroupSelectionTarget(*hit, doc.svgElement(), std::nullopt,
                                  /*rootGroupsAreLayers=*/false);
    });
  }
  if (target.tryType() != svg::ElementType::G || !editor.enterGroupEdit(target)) {
    return false;
  }
  editor.setSelection(selectionTarget(editor, *hit));
  return true;
}

void SelectTool::onMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                             MouseModifiers modifiers) {
  // Reset any in-progress drag/marquee - a previous mouse-down without
  // a matching mouse-up means the user dragged off the window or a
  // tool switch happened mid-drag. Either way, abandon the old gesture
  // silently.
  dragState_.reset();
  marqueeState_.reset();

  const auto isGraphicsElement = [](const svg::SVGElement& element) {
    return element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
      return element.isa<svg::SVGGraphicsElement>();
    });
  };
  const auto instanceFromSource = editor.focusedInstanceFromSource();
  const auto makeDragParticipant = [&](const svg::SVGElement& element) {
    const svg::SVGGraphicsElement graphicsElement =
        element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
          return element.cast<svg::SVGGraphicsElement>();
        });
    const Transform2d startTransform = graphicsElement.transform();
    const std::optional<RcString> sourceTransformAttributeValue =
        element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
          return element.getAttribute("transform");
        });
    const InlineStyleTransformBaseline inlineStyle = CaptureInlineStyleTransformBaseline(element);
    return PerElementDrag{
        .element = element,
        .entity = EntityOf(element),
        .startTransform = startTransform,
        .currentTransform = startTransform,
        .documentFromParent = DocumentFromParentTransform(element) * instanceFromSource,
        .startDocumentFromElement = graphicsElement.elementFromWorld() * instanceFromSource,
        .writebackTarget = captureAttributeWritebackTarget(element),
        .sourceTransformAttributeValue = sourceTransformAttributeValue,
        .writesToInlineStyle = inlineStyle.writesToInlineStyle,
        .writesImportantInlineStyle = inlineStyle.writesImportantInlineStyle,
        .sourceStyleAttributeValue = inlineStyle.sourceStyleAttributeValue,
    };
  };

  const auto selectedBoundsDoc = SelectionBoundsForEditor(editor, editor.selectedElements());
  if (!modifiers.doubleClick && !selectedBoundsDoc.empty() && !editor.selectedElements().empty()) {
    const SelectionTransformHandleIntent handleIntent = HitTestSelectionTransformHandles(
        selectedBoundsDoc, documentPoint, modifiers.pixelsPerDocUnit,
        /*includeRotate=*/!modifiers.shift);
    if (handleIntent.kind != SelectionTransformHandleKind::None) {
      const auto& selection = editor.selectedElements();
      const bool allGraphics = std::all_of(selection.begin(), selection.end(), isGraphicsElement);
      if (allGraphics) {
        std::vector<PerElementDrag> extras;
        extras.reserve(selection.size() - 1);
        for (std::size_t i = 1; i < selection.size(); ++i) {
          extras.push_back(makeDragParticipant(selection[i]));
        }

        const Box2d startBounds = CombinedSelectionBounds(selectedBoundsDoc);
        const Vector2d center = CenterOf(startBounds);
        dragState_ = DragState{
            .primary = makeDragParticipant(selection.front()),
            .extras = std::move(extras),
            .gestureKind = handleIntent.kind == SelectionTransformHandleKind::Resize
                               ? DragState::GestureKind::Resize
                               : DragState::GestureKind::Rotate,
            .corner = handleIntent.corner,
            .startDocumentPoint = documentPoint,
            .startBoundsDoc = startBounds,
            .centerDocumentPoint = center,
            .startAngleRadians = AngleFromCenter(center, documentPoint),
            .generation = nextDragGeneration_++,
            .contentIdentity =
                PresentationIdentity{
                    .documentGeneration = editor.document().documentGeneration(),
                    .documentRevision = editor.document().document().handle()->revision(),
                    .version = editor.document().currentFrameVersion(),
                    .geometryRevision = editor.document().nonTransformRevision(),
                    .fontResourceRevision = editor.document().fontResourceRevision()},
            .currentDocumentPoint = documentPoint,
            .committedDocumentPoint = documentPoint,
        };
        return;
      }
    }
  }

  const auto hit = editor.hitTest(documentPoint, modifiers.pixelsPerDocUnit);
  if (modifiers.doubleClick && handleFocusDoubleClick(editor, hit)) {
    return;
  }

  // Snapshot-safe fallback for clicks inside the selected element's
  // bbox that miss its geometric path: clicking on the transparent
  // interior of a `<g filter>`, between strokes, etc. Only fires when
  // hitTest returned null AND not shift - when hitTest DOES return a
  // hit, the click might be on a different element (deselect /
  // re-select); we never want to hijack that.
  //
  // The race-safe variant (`tryStartRedragOnSelected`) is exposed
  // publicly so EditorShell can run it before `!isBusy()` for the
  // mid-render re-drag case - but on this code path the caller has
  // already gated on `!isBusy()`, so a live `SnapshotSelectionWorldBounds`
  // call is race-free.
  if (!hit.has_value()) {
    const auto liveBoundsDoc = SelectionBoundsForEditor(editor, editor.selectedElements());
    if (tryStartRedragOnSelected(editor, documentPoint, modifiers, liveBoundsDoc)) {
      return;
    }
  }

  // Click on empty space → start a marquee. Presses that start on the
  // selected shape are handled by the drag paths above; starting away
  // from the selection should still allow a fresh non-additive marquee.
  if (!hit.has_value()) {
    if (!modifiers.shift) {
      // Plain click on empty space clears the selection up-front so
      // the user gets immediate visual feedback even if the drag
      // never grows past zero pixels (i.e. a quick miss-click).
      editor.clearSelection();
    }
    marqueeState_ = MarqueeState{
        .startDocumentPoint = documentPoint,
        .currentDocumentPoint = documentPoint,
        .additive = modifiers.shift,
    };
    return;
  }

  const svg::SVGElement element = selectionTarget(editor, *hit);
  if (modifiers.shift) {
    if (IsLocked(*hit)) {
      requestLockedRejectionFlash(*hit);
      return;
    }
    editor.toggleInSelection(element);
    return;
  }

  // Locked elements (or elements inside a locked group) can't be selected or dragged. Treat the
  // rejected plain click like any other non-select canvas click: clear the current selection, then
  // flash the rejected element's outline red as feedback.
  if (IsLocked(*hit)) {
    editor.clearSelection();
    requestLockedRejectionFlash(*hit);
    return;
  }

  // If the element is already in the current multi-selection, preserve
  // the selection and drag ALL selected elements in lockstep - classic
  // design-tool behavior (grab any item in the group, the group moves).
  // Otherwise replace the selection with just this element and drag it
  // alone.
  const auto& currentSelection = editor.selectedElements();
  const bool elementAlreadySelected =
      std::any_of(currentSelection.begin(), currentSelection.end(),
                  [&element](const svg::SVGElement& selected) { return selected == element; });
  const bool isMultiDrag = elementAlreadySelected && currentSelection.size() > 1;

  std::vector<Box2d> dragStartBoundsDoc;
  std::vector<PerElementDrag> extras;
  if (isMultiDrag) {
    dragStartBoundsDoc.assign(selectedBoundsDoc.begin(), selectedBoundsDoc.end());
    extras.reserve(currentSelection.size() - 1);
    for (const svg::SVGElement& selected : currentSelection) {
      if (selected == element) {
        continue;  // primary handled separately
      }
      extras.push_back(makeDragParticipant(selected));
    }
  } else {
    const std::array<svg::SVGElement, 1> startSelection{element};
    dragStartBoundsDoc = SelectionBoundsForEditor(editor, startSelection);
    editor.setSelection(element);
  }

  dragState_ = DragState{
      .primary = makeDragParticipant(element),
      .extras = std::move(extras),
      .startDocumentPoint = documentPoint,
      .startBoundsDoc = CombinedSelectionBounds(dragStartBoundsDoc),
      .generation = nextDragGeneration_++,
      .contentIdentity =
          PresentationIdentity{
              .documentGeneration = editor.document().documentGeneration(),
              .documentRevision = editor.document().document().handle()->revision(),
              .version = editor.document().currentFrameVersion(),
              .geometryRevision = editor.document().nonTransformRevision(),
              .fontResourceRevision = editor.document().fontResourceRevision()},
      .currentDocumentPoint = documentPoint,
      .committedDocumentPoint = documentPoint,
  };
}

void SelectTool::requestLockedRejectionFlash(const svg::SVGElement& element) {
  // Flash the entire locked layer, not just the clicked leaf: clicking a
  // `<rect>` inside a locked `<g>` should outline (and highlight in the Layers
  // panel) the whole `<g>` that actually carries the lock. Resolve to the
  // locked ancestor; fall back to the clicked element if - somehow - it isn't
  // locked (both call sites gate on `IsLocked` first, so this is belt-and-
  // suspenders).
  lockedFlashElement_ = LockedAncestor(element).value_or(element);
  lockedFlashRemainingSeconds_ = kLockedRejectionFlashSeconds;
}

void SelectTool::tickLockedRejectionFlash(float deltaSeconds) {
  if (lockedFlashRemainingSeconds_ <= 0.0f) {
    return;
  }
  lockedFlashRemainingSeconds_ -= deltaSeconds;
  if (lockedFlashRemainingSeconds_ <= 0.0f) {
    lockedFlashRemainingSeconds_ = 0.0f;
    lockedFlashElement_.reset();
  }
}

std::optional<SelectTool::LockedRejectionFlash> SelectTool::lockedRejectionFlash() const {
  if (!lockedFlashElement_.has_value() || lockedFlashRemainingSeconds_ <= 0.0f) {
    return std::nullopt;
  }
  return LockedRejectionFlash{
      .element = *lockedFlashElement_,
      .intensity = lockedFlashRemainingSeconds_ / kLockedRejectionFlashSeconds,
  };
}

std::optional<Transform2d> SelectTool::documentFromStartDocumentForPointer(
    const DragState& state, const Vector2d& deltaDocument, const Vector2d& documentPoint,
    MouseModifiers modifiers) {
  switch (state.gestureKind) {
    case DragState::GestureKind::Move: return Transform2d::Translate(deltaDocument);
    case DragState::GestureKind::Resize:
      return ResizeTransform(state.startBoundsDoc, state.corner, documentPoint, modifiers.shift,
                             modifiers.option);
    case DragState::GestureKind::Rotate:
      return RotateTransform(state.centerDocumentPoint, state.startAngleRadians, documentPoint);
  }
  return std::nullopt;
}

std::optional<Transform2d> SelectTool::parentFromEntityAfterDocumentGesture(
    const PerElementDrag& participant, const Transform2d& documentFromStartDocument) {
  const double determinant = participant.documentFromParent.determinant();
  if (!IsFinite(determinant) || determinant == 0.0) {
    return std::nullopt;
  }

  const Transform2d parentFromDocument = participant.documentFromParent.inverse();
  if (!IsFinite(parentFromDocument)) {
    return std::nullopt;
  }

  Transform2d parentFromEntity;
  if (documentFromStartDocument.isTranslation()) {
    const Vector2d translationParent =
        parentFromDocument.transformVector(documentFromStartDocument.translation());
    parentFromEntity = participant.startTransform * Transform2d::Translate(translationParent);
  } else {
    parentFromEntity = participant.startTransform * participant.documentFromParent *
                       documentFromStartDocument * parentFromDocument;
  }
  return IsFinite(parentFromEntity) ? std::optional<Transform2d>(parentFromEntity) : std::nullopt;
}

std::optional<SelectTool::ParentFromEntityTransforms>
SelectTool::parentFromEntityTransformsAfterDocumentGesture(
    const DragState& state, const Transform2d& documentFromStartDocument) {
  const std::optional<Transform2d> primary =
      parentFromEntityAfterDocumentGesture(state.primary, documentFromStartDocument);
  if (!primary.has_value()) {
    return std::nullopt;
  }

  ParentFromEntityTransforms result{.primary = *primary};
  result.extras.reserve(state.extras.size());
  for (const PerElementDrag& extra : state.extras) {
    const std::optional<Transform2d> converted =
        parentFromEntityAfterDocumentGesture(extra, documentFromStartDocument);
    if (!converted.has_value()) {
      return std::nullopt;
    }
    result.extras.push_back(*converted);
  }
  return result;
}

void SelectTool::refreshCommittedDragPose(const EditorApp& editor) {
  const std::uint64_t documentFrameVersion = editor.document().currentFrameVersion();
  if (!editor.document().hasPendingMutations() ||
      documentFrameVersion != dragState_->committedDocumentFrameVersion) {
    dragState_->committedDocumentDelta = dragState_->currentDocumentDelta;
    dragState_->committedDocumentPoint = dragState_->currentDocumentPoint;
    dragState_->committedDocumentFromStartDocument = dragState_->currentDocumentFromStartDocument;
    dragState_->committedDocumentFrameVersion = documentFrameVersion;
  }
}

void SelectTool::onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld) {
  onMouseMove(editor, documentPoint, buttonHeld, MouseModifiers{});
}

void SelectTool::onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld,
                             MouseModifiers modifiers) {
  if (!buttonHeld) {
    return;
  }

  // Marquee drag: just update the current point. The overlay re-render
  // picks the new rect up via `marqueeRect()` next frame.
  if (marqueeState_.has_value()) {
    marqueeState_->currentDocumentPoint = documentPoint;
    return;
  }

  if (!dragState_.has_value()) {
    return;
  }

  const Vector2d deltaDoc = documentPoint - dragState_->startDocumentPoint;

  // Drag threshold: swallow sub-pixel jitter so a click that accidentally
  // moves 0.0001 document units between mouse-down and mouse-up doesn't
  // latch `hasMoved` and fire a near-identity writeback. The threshold is
  // checked against the squared delta magnitude in document units; once
  // the drag has actually moved past it the element tracks the cursor
  // exactly from that point on.
  if (!dragState_->hasMoved && deltaDoc.lengthSquared() < kDragThresholdSq) {
    return;
  }

  const std::optional<Transform2d> documentFromStartDocument =
      documentFromStartDocumentForPointer(*dragState_, deltaDoc, documentPoint, modifiers);
  if (!documentFromStartDocument.has_value()) {
    return;
  }

  const std::optional<ParentFromEntityTransforms> parentFromEntityTransforms =
      parentFromEntityTransformsAfterDocumentGesture(*dragState_, *documentFromStartDocument);
  if (!parentFromEntityTransforms.has_value()) {
    return;
  }

  refreshCommittedDragPose(editor);

  const bool unchangedPose = dragState_->hasMoved && dragState_->currentDocumentFromStartDocument ==
                                                         *documentFromStartDocument;
  dragState_->currentDocumentDelta = deltaDoc;
  dragState_->currentDocumentPoint = documentPoint;
  dragState_->currentDocumentFromStartDocument = *documentFromStartDocument;
  dragState_->primary.currentTransform = parentFromEntityTransforms->primary;
  dragState_->hasMoved = true;
  if (unchangedPose) {
    return;
  }

  // A changed resolved pose updates the DOM while retained pixels can reuse their raster.
  editor.applyMutation(EditorCommand::SetTransformCommand(dragState_->primary.element,
                                                          parentFromEntityTransforms->primary));
  for (std::size_t i = 0; i < dragState_->extras.size(); ++i) {
    auto& extra = dragState_->extras[i];
    extra.currentTransform = parentFromEntityTransforms->extras[i];
    editor.applyMutation(EditorCommand::SetTransformCommand(extra.element, extra.currentTransform));
  }
}

void SelectTool::beginMarquee(EditorApp& editor, const Vector2d& documentPoint, bool additive) {
  dragState_.reset();
  marqueeState_.reset();
  if (!additive) {
    editor.clearSelection();
  }
  marqueeState_ = MarqueeState{
      .startDocumentPoint = documentPoint,
      .currentDocumentPoint = documentPoint,
      .additive = additive,
  };
}

void SelectTool::finishMarquee(EditorApp& editor) {
  // Snapshot what we need from the marquee state *before* clearing
  // it, so the rest of this branch can read clean values without
  // tripping over a reset optional.
  const Box2d rect = *marqueeRect();
  const bool additive = marqueeState_->additive;
  marqueeState_.reset();

  auto hits = editor.hitTestRect(rect);
  std::vector<svg::SVGElement> hitsAsElements;
  hitsAsElements.reserve(hits.size());
  for (const auto& hit : hits) {
    if (IsLocked(hit)) {
      continue;
    }
    const auto target = selectionTarget(editor, hit);
    if (!IsLocked(target) &&
        std::find(hitsAsElements.begin(), hitsAsElements.end(), target) == hitsAsElements.end()) {
      hitsAsElements.push_back(target);
    }
  }

  if (additive) {
    // Shift+marquee appends to the existing selection. Use
    // `addToSelection` so duplicates collapse silently - a marquee
    // that re-grabs an already-selected element shouldn't toggle
    // it off.
    for (const auto& element : hitsAsElements) {
      editor.addToSelection(element);
    }
  } else {
    editor.setSelection(std::move(hitsAsElements));
  }
}

void SelectTool::onMouseUp(EditorApp& editor, const Vector2d& /*documentPoint*/) {
  // Marquee resolution: convert the rect to a selection set. The tool
  // can only ever be in one of {drag, marquee} at a time, so both
  // branches are independent.
  if (marqueeState_) {
    finishMarquee(editor);
    return;
  }

  if (!dragState_.has_value()) {
    return;
  }

  // Record a single undo entry for the whole drag, but only if the
  // element actually moved - a click that never saw a mouse-move event
  // is a no-op for undo purposes. `onMouseMove` has already been
  // applying `SetTransformCommand` every frame, so the DOM is already
  // at the final position; we only need to record the undo snapshot
  // and latch the writeback target here.
  if (dragState_->hasMoved) {
    const bool multiElement = !dragState_->extras.empty();
    const char* undoLabel = multiElement ? "Move elements" : "Move element";
    switch (dragState_->gestureKind) {
      case DragState::GestureKind::Move:
        undoLabel = multiElement ? "Move elements" : "Move element";
        break;
      case DragState::GestureKind::Resize:
        undoLabel = multiElement ? "Resize elements" : "Resize element";
        break;
      case DragState::GestureKind::Rotate:
        undoLabel = multiElement ? "Rotate elements" : "Rotate element";
        break;
    }
    UndoSnapshot before{
        .element = dragState_->primary.element,
        .transform = dragState_->primary.startTransform,
        .writebackTarget = dragState_->primary.writebackTarget,
        .sourceTransformAttributeValue = dragState_->primary.sourceTransformAttributeValue,
        .restoreSourceTransformAttributeValue = true,
        .writesToInlineStyle = dragState_->primary.writesToInlineStyle,
        .writesImportantInlineStyle = dragState_->primary.writesImportantInlineStyle,
        .sourceStyleAttributeValue = dragState_->primary.sourceStyleAttributeValue,
        .restoreSourceStyleAttributeValue = true};
    // The forward ("after") snapshot carries the author's original bytes too so
    // redo re-derives the same syntax-preserving writeback (restore stays
    // false: this is a forward apply, not a verbatim restore).
    UndoSnapshot after{
        .element = dragState_->primary.element,
        .transform = dragState_->primary.currentTransform,
        .writebackTarget = dragState_->primary.writebackTarget,
        .sourceTransformAttributeValue = dragState_->primary.sourceTransformAttributeValue,
        .writesToInlineStyle = dragState_->primary.writesToInlineStyle,
        .writesImportantInlineStyle = dragState_->primary.writesImportantInlineStyle,
        .sourceStyleAttributeValue = dragState_->primary.sourceStyleAttributeValue};
    before.extras.reserve(dragState_->extras.size());
    after.extras.reserve(dragState_->extras.size());
    for (const auto& extra : dragState_->extras) {
      before.extras.push_back(
          UndoSnapshot{.element = extra.element,
                       .transform = extra.startTransform,
                       .writebackTarget = extra.writebackTarget,
                       .sourceTransformAttributeValue = extra.sourceTransformAttributeValue,
                       .restoreSourceTransformAttributeValue = true,
                       .writesToInlineStyle = extra.writesToInlineStyle,
                       .writesImportantInlineStyle = extra.writesImportantInlineStyle,
                       .sourceStyleAttributeValue = extra.sourceStyleAttributeValue,
                       .restoreSourceStyleAttributeValue = true});
      after.extras.push_back(
          UndoSnapshot{.element = extra.element,
                       .transform = extra.currentTransform,
                       .writebackTarget = extra.writebackTarget,
                       .sourceTransformAttributeValue = extra.sourceTransformAttributeValue,
                       .writesToInlineStyle = extra.writesToInlineStyle,
                       .writesImportantInlineStyle = extra.writesImportantInlineStyle,
                       .sourceStyleAttributeValue = extra.sourceStyleAttributeValue});
    }
    editor.undoTimeline().record(undoLabel, std::move(before), std::move(after));

    if (dragState_->primary.writebackTarget.has_value()) {
      std::vector<CompletedDragWriteback> extraWritebacks;
      extraWritebacks.reserve(dragState_->extras.size());
      for (const auto& extra : dragState_->extras) {
        if (extra.writebackTarget.has_value()) {
          extraWritebacks.push_back(CompletedDragWriteback{
              .target = *extra.writebackTarget,
              .transform = extra.currentTransform,
              .sourceTransformAttributeValue = extra.sourceTransformAttributeValue,
              .writesToInlineStyle = extra.writesToInlineStyle,
              .writesImportantInlineStyle = extra.writesImportantInlineStyle,
              .sourceStyleAttributeValue = extra.sourceStyleAttributeValue,
          });
        }
      }
      completedDragWriteback_ = CompletedDragWriteback{
          .target = *dragState_->primary.writebackTarget,
          .transform = dragState_->primary.currentTransform,
          .sourceTransformAttributeValue = dragState_->primary.sourceTransformAttributeValue,
          .writesToInlineStyle = dragState_->primary.writesToInlineStyle,
          .writesImportantInlineStyle = dragState_->primary.writesImportantInlineStyle,
          .sourceStyleAttributeValue = dragState_->primary.sourceStyleAttributeValue,
          .extras = std::move(extraWritebacks),
      };
    }
  }

  dragState_.reset();
}

std::optional<SelectTool::ActiveDragPreview> SelectTool::activeDragPreview() const {
  if (!dragState_.has_value()) {
    return motionPosePreview_;
  }

  // The entities were captured when the gesture started. The preview is read every frame on the UI
  // thread without document access, while the render worker may be adding storage to the registry,
  // so it must not resolve the elements here.
  std::vector<Entity> extraEntities;
  extraEntities.reserve(dragState_->extras.size());
  for (const PerElementDrag& extra : dragState_->extras) {
    extraEntities.push_back(extra.entity);
  }

  ActiveDragPreview result{
      .entity = dragState_->primary.entity,
      .extraEntities = std::move(extraEntities),
      .translation = dragState_->currentDocumentDelta,
      .pointerDocumentPoint = dragState_->currentDocumentPoint,
      .documentFromCachedDocument = dragState_->currentDocumentFromStartDocument,
      .dragGeneration = dragState_->generation,
      .contentIdentity = dragState_->contentIdentity,
      .poses = {},
      .startPoses = {}};
  const auto appendPose = [&](const PerElementDrag& participant) {
    result.startPoses.push_back(PresentationPose{
        .entity = participant.entity, .documentFromElement = participant.startDocumentFromElement});
    result.poses.push_back(PresentationPose{
        .entity = participant.entity,
        .documentFromElement =
            participant.startDocumentFromElement * dragState_->currentDocumentFromStartDocument});
  };
  appendPose(dragState_->primary);
  for (const auto& extra : dragState_->extras) {
    appendPose(extra);
  }
  return result;
}

std::optional<SelectTool::ActiveDragPreview> SelectTool::documentDragPreview(
    const EditorApp& editor) const {
  std::optional<ActiveDragPreview> preview = activeDragPreview();
  if (!preview.has_value() || !editor.document().hasPendingMutations() ||
      editor.document().currentFrameVersion() != dragState_->committedDocumentFrameVersion) {
    return preview;
  }

  preview->translation = dragState_->committedDocumentDelta;
  preview->pointerDocumentPoint = dragState_->committedDocumentPoint;
  preview->documentFromCachedDocument = dragState_->committedDocumentFromStartDocument;
  preview->poses.clear();
  preview->poses.push_back(
      PresentationPose{.entity = dragState_->primary.entity,
                       .documentFromElement = dragState_->primary.startDocumentFromElement *
                                              dragState_->committedDocumentFromStartDocument});
  for (const auto& extra : dragState_->extras) {
    preview->poses.push_back(PresentationPose{
        .entity = extra.entity,
        .documentFromElement =
            extra.startDocumentFromElement * dragState_->committedDocumentFromStartDocument});
  }
  return preview;
}

std::optional<SelectTool::ActiveGesturePreview> SelectTool::activeGesturePreview() const {
  if (!dragState_.has_value()) {
    return std::nullopt;
  }

  ActiveGestureKind kind = ActiveGestureKind::Move;
  switch (dragState_->gestureKind) {
    case DragState::GestureKind::Move: kind = ActiveGestureKind::Move; break;
    case DragState::GestureKind::Resize: kind = ActiveGestureKind::Resize; break;
    case DragState::GestureKind::Rotate: kind = ActiveGestureKind::Rotate; break;
  }

  return ActiveGesturePreview{
      .kind = kind,
      .corner = dragState_->corner,
      .startBoundsDoc = dragState_->startBoundsDoc,
      .documentFromStartDocument = dragState_->currentDocumentFromStartDocument,
      .currentDocumentDelta = dragState_->currentDocumentDelta,
      .hasMoved = dragState_->hasMoved,
  };
}

std::optional<SelectTool::ActiveTransformBoundsPreview> SelectTool::activeTransformBoundsPreview()
    const {
  if (!dragState_.has_value() || !dragState_->hasMoved) {
    return std::nullopt;
  }

  return ActiveTransformBoundsPreview{
      .startBoundsDoc = dragState_->startBoundsDoc,
      .documentFromStartDocument = dragState_->currentDocumentFromStartDocument,
  };
}

std::optional<Box2d> SelectTool::marqueeRect() const {
  if (!marqueeState_.has_value()) {
    return std::nullopt;
  }
  // Build a Box2d from the two end-points, normalizing so topLeft has
  // the smaller (x, y). `Box2d`'s constructor doesn't normalize, so a
  // marquee dragged up-and-left would otherwise produce an inverted
  // box that AABB intersection tests reject.
  const Vector2d a = marqueeState_->startDocumentPoint;
  const Vector2d b = marqueeState_->currentDocumentPoint;
  return Box2d(Vector2d(std::min(a.x, b.x), std::min(a.y, b.y)),
               Vector2d(std::max(a.x, b.x), std::max(a.y, b.y)));
}

}  // namespace donner::editor
