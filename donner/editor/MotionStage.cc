#define IMGUI_DEFINE_MATH_OPERATORS
#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "donner/editor/EditorShell.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/svg/SVGGraphicsElement.h"

namespace donner::editor {
namespace {

std::optional<MotionHandle> BuildHandle(const MotionLayer& layer) {
  if (!layer.target.isa<svg::SVGGraphicsElement>() || !layer.keys || layer.locked) {
    return std::nullopt;
  }
  // `SVGGraphicsElement::elementFromWorld()` returns the world-from-element transform.
  const Transform2d capturedDocumentFromElement =
      layer.target.cast<svg::SVGGraphicsElement>().elementFromWorld();
  if (!std::isfinite(capturedDocumentFromElement.determinant()) ||
      std::abs(capturedDocumentFromElement.determinant()) < 1e-10) {
    return std::nullopt;
  }
  const Entity entity = layer.target.withReadAccess(
      [](svg::DocumentReadAccess&, EntityHandle handle) { return handle.entity(); });
  MotionHandle handle{
      .target = layer.target,
      .entity = entity,
      .capturedDocumentFromElement = capturedDocumentFromElement,
      .bounds = std::nullopt,
      .ancestors = {},
  };
  for (auto parent = layer.target.parentElement(); parent; parent = parent->parentElement()) {
    handle.ancestors.push_back(*parent);
  }
  return handle;
}

void SetHandleBounds(std::vector<MotionHandle>& handles,
                     const svg::DonnerController::HitTestSnapshot& snapshot) {
  std::unordered_map<Entity, std::size_t> owners;
  for (std::size_t i = 0; i < handles.size(); ++i) {
    owners.emplace(handles[i].entity, i);
  }
  snapshot.visitTargetBounds([&](const svg::SVGGraphicsElement& hit, const Box2d& box) {
    for (std::optional<svg::SVGElement> node = hit; node; node = node->parentElement()) {
      const auto it = owners.find(node->entityHandle().entity());
      if (it == owners.end()) {
        continue;
      }
      auto& bounds = handles[it->second].bounds;
      if (bounds) {
        bounds->addBox(box);
      } else {
        bounds = box;
      }
    }
  });
}

ImVec2 StageScreen(const ViewportState& view, const Vector2d& point) {
  const Vector2d screen = view.documentToScreen(point);
  return {static_cast<float>(screen.x), static_cast<float>(screen.y)};
}

void DrawMotionBox(const ViewportState& view, const Box2d& bounds,
                   const Transform2d& documentFromCapturedDocument) {
  const auto& theme = EditorTheme::Active();
  auto* draw = ImGui::GetWindowDrawList();
  const auto at = [&](Vector2d p) {
    return StageScreen(view, documentFromCapturedDocument.transformPosition(p));
  };
  const ImVec2 a = at(bounds.topLeft);
  const ImVec2 b = at({bounds.bottomRight.x, bounds.topLeft.y});
  const ImVec2 c = at(bounds.bottomRight);
  const ImVec2 e = at({bounds.topLeft.x, bounds.bottomRight.y});
  draw->AddQuad(a, b, c, e, WithAlpha(theme.surfaceCanvas, 200), 3.5f);
  draw->AddQuad(a, b, c, e, theme.accentDefault, 1.5f);
  for (const ImVec2 corner : {a, b, c, e}) {
    draw->AddCircleFilled(corner, 3.0f, theme.accentDefault);
  }
  const ImVec2 center = (a + c) * 0.5f;
  draw->AddCircleFilled(center, 7.0f, theme.surfaceCanvas);
  draw->AddLine(center - ImVec2(5.0f, 0.0f), center + ImVec2(5.0f, 0.0f), theme.accentDefault,
                2.0f);
  draw->AddLine(center - ImVec2(0.0f, 5.0f), center + ImVec2(0.0f, 5.0f), theme.accentDefault,
                2.0f);
}

std::optional<MotionHandle> PickStageControl(const std::vector<MotionHandle>& handles,
                                             Vector2d point, double tolerance) {
  const MotionHandle* result = nullptr;
  for (const auto& handle : handles) {
    if (!handle.bounds) {
      continue;
    }
    const Vector2d center = (handle.bounds->topLeft + handle.bounds->bottomRight) * 0.5;
    const double distance = point.distance(center);
    if (distance < tolerance) {
      result = &handle;
      tolerance = distance;
    }
  }
  if (result) {
    return *result;
  }
  return std::nullopt;
}

bool IsPlainStagePress(bool eligible) {
  const auto& io = ImGui::GetIO();
  return eligible && ImGui::IsMouseClicked(0) && !io.KeyShift && !io.KeyAlt && !io.KeySuper &&
         !io.KeyCtrl;
}

bool HitDraft(const std::optional<MotionStageGesture>& prior, const Vector2d& point) {
  return prior && prior->moved && !prior->held && prior->handle.bounds &&
         prior->documentFromCapturedDocument.transformBox(*prior->handle.bounds).contains(point);
}

Transform2d DisplayedDocumentFromCapturedDocument(
    const MotionHandle& handle, const std::optional<MotionStageGesture>& gesture) {
  if (!gesture) {
    return {};
  }
  if (gesture->handle.target == handle.target ||
      std::ranges::find(handle.ancestors, gesture->handle.target) != handle.ancestors.end()) {
    return gesture->documentFromCapturedDocument;
  }
  return {};
}

}  // namespace

void EditorShell::clearMotionGesture() {
  if (motionGesture_) {
    motionDraftFrame_ = -1;
  }
  selectTool_.setMotionPosePreview(std::nullopt);
  motionGesture_.reset();
  motionPress_.reset();
}

void EditorShell::leaveMotionTarget() {
  clearMotionGesture();
  motionPoseActive_ = false;
  motionSelectionToSync_ = false;
  motionRecording_ = false;
  motionHandles_.clear();
  motionHandleTarget_.reset();
}

void EditorShell::selectMotionTarget(svg::SVGElement target) {
  clearMotionGesture();
  motionPoseActive_ = true;
  motionTarget_ = target;
  motionCanvasSelection_ = app_.selectedElement();
  motionSelectionToSync_ = motionCanvasSelection_ != target;
  motionDraftFrame_ = -1;
  motionEditNotice_.clear();
}

void EditorShell::syncMotionSelection() {
  if (!motionSelectionToSync_ || !motionTarget_) {
    return;
  }
  if (app_.selectedElement() != motionCanvasSelection_) {
    leaveMotionTarget();
    return;
  }
  if (auto access = app_.document().document().tryWriteAccess()) {
    app_.setSelection(*motionTarget_);
    motionCanvasSelection_ = app_.selectedElement();
    motionSelectionToSync_ = false;
  } else {
    window_.wakeEventLoop();
  }
}

void EditorShell::refreshMotionHandles() {
  if (!posingMotionTarget() || !motionPaused_ || !app_.hasDocument()) {
    return;
  }
  auto& doc = app_.document().document();
  const auto version = app_.document().currentFrameVersion();
  const auto frame = renderCoordinator_.framePresentation();
  const auto capture = frame ? frame->identity().version : 0u;
  if (capture == motionHandleCapture_ && version == motionHandleVersion_ &&
      motionTarget_ == motionHandleTarget_ && !motionTracksDirty_) {
    return;
  }
  if (auto access = doc.tryWriteAccess()) {
    (void)activeMotionLayer();
    motionHits_ = svg::DonnerController(doc).captureHitTest();
    rebuildMotionHandles();
    motionHandleCapture_ = capture;
    motionHandleVersion_ = version;
    motionHandleTarget_ = motionTarget_;
  }
}

void EditorShell::rebuildMotionHandles() {
  motionHandles_.clear();
  for (const auto& layer : motionLayers_) {
    if (layer.target != motionTarget_) {
      continue;
    }
    if (auto handle = BuildHandle(layer)) {
      motionHandles_.push_back(std::move(*handle));
    }
  }
  if (motionHits_) {
    SetHandleBounds(motionHandles_, *motionHits_);
  }
}

bool EditorShell::stageSetKeyShortcut() const {
  return !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F6, false);
}

void EditorShell::discardStaleMotionGesture(std::uint64_t version) {
  if (motionGesture_ && motionGesture_->sourceVersion != version) {
    clearMotionGesture();
  }
}

std::optional<MotionHandle> EditorShell::pickMotionHandle(const Vector2d& point) {
  const double tolerance = 9.0 / interactionController_.viewport().pixelsPerDocUnit();
  if (auto picked = PickStageControl(motionHandles_, point, tolerance)) {
    return picked;
  }
  if (HitDraft(motionGesture_, point)) {
    return motionGesture_->handle;
  }
  if (motionHits_) {
    if (const auto hit = motionHits_->findIntersecting(point)) {
      for (std::optional<svg::SVGElement> current = hit; current;
           current = current->parentElement()) {
        const auto it = std::ranges::find_if(
            motionHandles_, [&](const auto& handle) { return handle.target == *current; });
        if (it != motionHandles_.end()) {
          return *it;
        }
      }
    }
  }
  return std::nullopt;
}

void EditorShell::beginMotionGesture(Vector2d point) {
  if (motionGesture_ && motionGesture_->held) {
    return;
  }
  const auto picked = pickMotionHandle(point);
  if (!picked) {
    motionPress_.reset();
    return;
  }
  const auto* layer = activeMotionLayer();
  if (!layer || layer->target != picked->target || !layer->keys) {
    motionPress_.reset();
    return;
  }
  const bool resumeDraft =
      motionGesture_ && !motionGesture_->held && motionGesture_->handle.target == picked->target;
  const MotionPose startPose =
      resumeDraft ? motionGesture_->value : SampleMotionPose(*layer->keys, motionFrame_);
  const Transform2d initialDocumentFromCaptured =
      resumeDraft ? motionGesture_->documentFromCapturedDocument : Transform2d{};
  const std::uint64_t generation =
      resumeDraft ? motionGesture_->generation : selectTool_.reserveMotionGesture();
  motionGesture_ = MotionStageGesture{
      .handle = *picked,
      .start = startPose,
      .value = startPose,
      .press = point,
      .initialDocumentFromCapturedDocument = initialDocumentFromCaptured,
      .documentFromCapturedDocument = initialDocumentFromCaptured,
      .generation = generation,
      .sourceVersion = app_.document().document().sourceVersion(),
      .held = true,
      .moved = resumeDraft && motionGesture_->moved,
  };
  motionPress_.reset();
}

void EditorShell::publishMotionGesture(const Vector2d& point) {
  const auto& gesture = *motionGesture_;
  const auto& doc = app_.document().document();
  const Entity entity = gesture.handle.entity;
  SelectTool::ActiveDragPreview preview{
      .entities = {entity},
      .translation = point - gesture.press,
      .interactionKind = SelectTool::ActiveDragPreview::InteractionKind::Translate,
      .dragGeneration = gesture.generation,
      .documentGeneration = app_.document().documentGeneration(),
      .documentVersion = app_.document().currentFrameVersion(),
      .sourceVersion = doc.sourceVersion(),
      .styleRevision = doc.styleRevision(),
      .fontResourceRevision = doc.fontResourceRevision(),
      .poses = {{.entity = entity,
                 .documentFromElement = gesture.handle.capturedDocumentFromElement *
                                        gesture.documentFromCapturedDocument}},
      .startPoses = {{.entity = entity,
                      .documentFromElement = gesture.handle.capturedDocumentFromElement}},
  };
  selectTool_.setMotionPosePreview(std::move(preview));
}

void EditorShell::updateMotionGesture(const Vector2d& point) {
  auto& gesture = *motionGesture_;
  if (!gesture.moved &&
      point.distance(gesture.press) * interactionController_.viewport().pixelsPerDocUnit() < 2.0) {
    return;
  }
  const Transform2d documentFromElement =
      gesture.handle.capturedDocumentFromElement * gesture.initialDocumentFromCapturedDocument;
  const Transform2d elementFromDocument = documentFromElement.inverse();
  const Vector2d documentOffset = point - gesture.press;
  const Vector2d localOffset = elementFromDocument.transformVector(documentOffset);
  gesture.value.x = gesture.start.x + static_cast<float>(localOffset.x);
  gesture.value.y = gesture.start.y + static_cast<float>(localOffset.y);
  gesture.documentFromCapturedDocument =
      gesture.initialDocumentFromCapturedDocument * Transform2d::Translate(documentOffset);
  gesture.moved = true;
  motionDraftFrame_ = motionFrame_;
  motionOffset_[0] = gesture.value.x;
  motionOffset_[1] = gesture.value.y;
  publishMotionGesture(point);
  window_.wakeEventLoop();
}

void EditorShell::finishMotionGesture() {
  auto& gesture = *motionGesture_;
  if (!gesture.moved) {
    clearMotionGesture();
    return;
  }
  gesture.held = false;
  const MotionPose finalPose = gesture.value;
  const auto target = gesture.handle.target;
  const auto* layer = activeMotionLayer();
  if (layer && layer->target == target && layer->keys &&
      (motionRecording_ || (layer->authored && layer->keys->contains(motionFrame_)))) {
    commitMotionPose(*layer, finalPose, false);
  }
}

bool EditorShell::ordinaryCanvasPress(bool eligible, bool selectToolActive) {
  const bool handled = handleMotionStagePointer(eligible && selectToolActive);
  return !handled && eligible && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

bool EditorShell::showStandardCanvasChrome() const {
  const bool motionHandles = posingMotionTarget() && activeTool_ == ActiveTool::Select;
  return previewAllowsEditing(!contentOnlyCaptureThisFrame_ && !showSamplePicker_ &&
                              !motionHandles);
}

bool EditorShell::hitActiveMotionTarget(const Vector2d& point) const {
  const double tolerance = 9.0 / interactionController_.viewport().pixelsPerDocUnit();
  if (HitDraft(motionGesture_, point) || PickStageControl(motionHandles_, point, tolerance)) {
    return true;
  }
  const auto hit = motionHits_ ? motionHits_->findIntersecting(point) : std::nullopt;
  for (std::optional<svg::SVGElement> element = hit; element; element = element->parentElement()) {
    if (element == motionTarget_) {
      return true;
    }
  }
  return false;
}

bool EditorShell::acceptsMotionStageInput() const {
  return posingMotionTarget() && motionPaused_ && activeTool_ == ActiveTool::Select &&
         !ImGui::IsKeyPressed(ImGuiKey_Escape);
}

bool EditorShell::handleMotionStagePointer(bool eligible) {
  if (!acceptsMotionStageInput()) {
    clearMotionGesture();
    return false;
  }
  refreshMotionHandles();
  const ImVec2 mouse = ImGui::GetMousePos();
  const Vector2d point = interactionController_.viewport().screenToDocument({mouse.x, mouse.y});
  const bool press = IsPlainStagePress(eligible);
  if (press && !hitActiveMotionTarget(point)) {
    leaveMotionTarget();
    return false;
  }
  if (press) {
    motionPress_ = point;
  }
  if (motionPress_) {
    beginMotionGesture(*motionPress_);
  }
  if (!motionGesture_ || !motionGesture_->held) {
    return press || motionPress_.has_value();
  }
  updateMotionGesture(point);
  if (!ImGui::IsMouseDown(0)) {
    finishMotionGesture();
  }
  return true;
}

void EditorShell::drawMotionStageHandles() {
  if (!posingMotionTarget() || !motionPaused_ || contentOnlyCaptureThisFrame_) {
    return;
  }
  const auto& view = interactionController_.viewport();
  auto* draw = ImGui::GetWindowDrawList();
  draw->PushClipRect({static_cast<float>(view.paneOrigin.x), static_cast<float>(view.paneOrigin.y)},
                     {static_cast<float>(view.paneOrigin.x + view.paneSize.x),
                      static_cast<float>(view.paneOrigin.y + view.paneSize.y)},
                     true);
  for (const auto& handle : motionHandles_) {
    const bool selected = handle.target == motionTarget_;
    if (selected && handle.bounds) {
      DrawMotionBox(view, *handle.bounds,
                    DisplayedDocumentFromCapturedDocument(handle, motionGesture_));
    }
  }
  draw->PopClipRect();
}

}  // namespace donner::editor
