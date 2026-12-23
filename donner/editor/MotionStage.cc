#define IMGUI_DEFINE_MATH_OPERATORS
#include <algorithm>
#include <cmath>
#include <locale>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "donner/base/MathUtils.h"
#include "donner/editor/EditorShell.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/MotionKinematics.h"
#include "donner/svg/SVGGraphicsElement.h"

namespace donner::editor {
namespace {

constexpr double kDegreesToRadians = MathConstants<double>::kPi / 180.0;
constexpr double kRadiansToDegrees = 180.0 / MathConstants<double>::kPi;

Vector2d BoneOrigin(const MotionHandle& handle) {
  return handle.capturedDocumentFromElement.transformPosition(Vector2d::Zero());
}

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
      .tip = capturedDocumentFromElement.transformPosition(Vector2d(24.0, 0.0)),
      .channel = layer.channel,
      .ikBendSign = layer.ikBendSign,
      .ancestors = {},
  };
  for (auto parent = layer.target.parentElement(); parent; parent = parent->parentElement()) {
    handle.ancestors.push_back(*parent);
  }
  return handle;
}

void ApplyBoneEndAttribute(MotionHandle& handle) {
  const auto attr = handle.target.getAttribute("data-donner-bone-end");
  if (!attr) {
    return;
  }
  std::istringstream input(attr->str());
  input.imbue(std::locale::classic());
  double x = 0.0;
  double y = 0.0;
  if (input >> x >> y && std::isfinite(x) && std::isfinite(y)) {
    handle.tip = handle.capturedDocumentFromElement.transformPosition(Vector2d(x, y));
  }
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
  for (auto& handle : handles) {
    if (handle.bounds) {
      handle.tip = (handle.bounds->topLeft + handle.bounds->bottomRight) * 0.5;
    }
    ApplyBoneEndAttribute(handle);
  }
}

void LinkJoints(std::vector<MotionHandle>& handles) {
  for (const auto& child : handles) {
    if (!child.isRotation()) {
      continue;
    }
    for (auto parent = child.target.parentElement(); parent; parent = parent->parentElement()) {
      const auto it = std::find_if(handles.begin(), handles.end(), [&](const auto& h) {
        return h.isRotation() && h.target == *parent;
      });
      if (it != handles.end()) {
        if (!it->target.getAttribute("data-donner-bone-end")) {
          it->tip = BoneOrigin(child);
        }
        break;
      }
    }
  }
}

void KeepTargetRig(std::vector<MotionHandle>& handles,
                   const std::optional<svg::SVGElement>& target) {
  std::unordered_set<Entity> joints;
  for (const auto& handle : handles) {
    if (handle.isRotation()) {
      joints.insert(handle.entity);
    }
  }
  const auto rootOf = [&](const MotionHandle& handle) {
    svg::SVGElement result = handle.target;
    if (handle.isRotation()) {
      for (const auto& ancestor : handle.ancestors) {
        if (joints.contains(ancestor.entityHandle().entity())) {
          result = ancestor;
        }
      }
    }
    return result;
  };
  const auto chosen =
      std::ranges::find_if(handles, [&](const auto& h) { return h.target == target; });
  if (chosen == handles.end()) {
    handles.clear();
    return;
  }
  const svg::SVGElement owner = rootOf(*chosen);
  std::vector<MotionHandle> connected;
  for (const auto& handle : handles) {
    if (rootOf(handle) == owner) {
      connected.push_back(handle);
    }
  }
  handles = std::move(connected);
}

double SegmentDistance(const Vector2d& p, const Vector2d& a, const Vector2d& b) {
  const Vector2d d = b - a;
  const double lengthSq = d.dot(d);
  const double t = lengthSq > 0.0 ? std::clamp((p - a).dot(d) / lengthSq, 0.0, 1.0) : 0.0;
  return p.distance(a + d * t);
}

ImVec2 StageScreen(const ViewportState& view, const Vector2d& point) {
  const Vector2d screen = view.documentToScreen(point);
  return {static_cast<float>(screen.x), static_cast<float>(screen.y)};
}

void FillBoneLayer(ImDrawList* draw, const LegacyBoneScreenGeometry::Layer& layer, ImU32 color) {
  const ImVec2 start{static_cast<float>(layer.startCenter.x),
                     static_cast<float>(layer.startCenter.y)};
  const ImVec2 end{static_cast<float>(layer.endCenter.x), static_cast<float>(layer.endCenter.y)};
  if (layer.hasShaft) {
    draw->AddQuadFilled(
        {static_cast<float>(layer.shaftQuad[0].x), static_cast<float>(layer.shaftQuad[0].y)},
        {static_cast<float>(layer.shaftQuad[1].x), static_cast<float>(layer.shaftQuad[1].y)},
        {static_cast<float>(layer.shaftQuad[2].x), static_cast<float>(layer.shaftQuad[2].y)},
        {static_cast<float>(layer.shaftQuad[3].x), static_cast<float>(layer.shaftQuad[3].y)},
        color);
  }
  draw->AddCircleFilled(start, static_cast<float>(layer.startRadius), color, 20);
  draw->AddCircleFilled(end, static_cast<float>(layer.endRadius), color, 16);
}

void DrawLegacyBone(const ViewportState& view, const Vector2d& baseDoc, const Vector2d& tipDoc,
                    bool selected, bool isLeafTip) {
  auto* draw = ImGui::GetWindowDrawList();
  const Vector2d startScreen = view.documentToScreen(baseDoc);
  const Vector2d endScreen = view.documentToScreen(tipDoc);
  const LegacyBoneScreenGeometry geom = BuildLegacyBoneGeometry(startScreen, endScreen, 1.0);

  // Outer white halo border, then royal blue (unselected) or red (selected) fill, plus green
  // endpoint ring for IK/endpoint affordance.
  constexpr ImU32 kBorderWhite = IM_COL32(255, 255, 255, 255);
  constexpr ImU32 kBoneBlue = IM_COL32(48, 97, 255, 255);
  constexpr ImU32 kBoneRed = IM_COL32(255, 48, 48, 255);
  constexpr ImU32 kEndpointGreen = IM_COL32(0, 210, 80, 255);

  FillBoneLayer(draw, geom.outerBorder, kBorderWhite);
  FillBoneLayer(draw, geom.innerFill, selected ? kBoneRed : kBoneBlue);
  draw->AddCircle({static_cast<float>(endScreen.x), static_cast<float>(endScreen.y)},
                  isLeafTip || selected ? 7.5f : 5.5f, kEndpointGreen, 20, 1.8f);
}

void DrawMotionBox(const ViewportState& view, const Box2d& bounds,
                   const Transform2d& documentFromCapturedDocument, bool movable) {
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
  if (!movable) {
    return;
  }
  const ImVec2 center = (a + c) * 0.5f;
  draw->AddCircleFilled(center, 7.0f, theme.surfaceCanvas);
  draw->AddLine(center - ImVec2(5.0f, 0.0f), center + ImVec2(5.0f, 0.0f), theme.accentDefault,
                2.0f);
  draw->AddLine(center - ImVec2(0.0f, 5.0f), center + ImVec2(0.0f, 5.0f), theme.accentDefault,
                2.0f);
}

struct StagePickResult {
  MotionHandle handle;
  bool isIkTip = false;
};

std::optional<StagePickResult> PickStageControl(const std::vector<MotionHandle>& handles,
                                                const Vector2d& point, double tolerance) {
  // Prioritize grabbing a bone's green IK endpoint ring first.
  const MotionHandle* tipResult = nullptr;
  double bestTipDist = tolerance;
  for (const auto& handle : handles) {
    if (!handle.isRotation()) {
      continue;
    }
    const double dist = point.distance(handle.tip);
    if (dist < bestTipDist) {
      bestTipDist = dist;
      tipResult = &handle;
    }
  }
  if (tipResult) {
    return StagePickResult{*tipResult, true};
  }

  const MotionHandle* result = nullptr;
  for (const auto& handle : handles) {
    if (!handle.isRotation() && !handle.bounds) {
      continue;
    }
    const double dist =
        handle.isRotation()
            ? SegmentDistance(point, BoneOrigin(handle), handle.tip)
            : point.distance((handle.bounds->topLeft + handle.bounds->bottomRight) * 0.5);
    if (dist < tolerance) {
      result = &handle;
      tolerance = dist;
    }
  }
  if (result) {
    return StagePickResult{*result, false};
  }
  return std::nullopt;
}

bool IsPlainStagePress(bool eligible) {
  const auto& io = ImGui::GetIO();
  return eligible && ImGui::IsMouseClicked(0) && !io.KeyShift && !io.KeyAlt && !io.KeySuper &&
         !io.KeyCtrl;
}

bool HitDraft(const std::optional<MotionStageGesture>& prior, const Vector2d& point) {
  return prior && prior->moved && !prior->held && !prior->isIk && prior->handle.bounds &&
         prior->documentFromCapturedDocument.transformBox(*prior->handle.bounds).contains(point);
}

Transform2d DisplayedDocumentFromCapturedDocument(
    const MotionHandle& handle, const std::optional<MotionStageGesture>& gesture) {
  if (!gesture) {
    return {};
  }
  if (gesture->isIk && !gesture->ikChain.empty()) {
    for (auto it = gesture->ikChain.rbegin(); it != gesture->ikChain.rend(); ++it) {
      if (it->handle.target == handle.target ||
          std::ranges::find(handle.ancestors, it->handle.target) != handle.ancestors.end()) {
        return it->documentFromCapturedDocument;
      }
    }
    return {};
  }
  if (gesture->handle.target == handle.target ||
      std::ranges::find(handle.ancestors, gesture->handle.target) != handle.ancestors.end()) {
    return gesture->documentFromCapturedDocument;
  }
  return {};
}

std::vector<MotionHandle> BuildAncestorBoneChain(const std::vector<MotionHandle>& handles,
                                                 const MotionHandle& tipHandle) {
  std::vector<MotionHandle> chain;
  chain.push_back(tipHandle);
  for (const auto& ancestor : tipHandle.ancestors) {
    const auto it = std::find_if(handles.begin(), handles.end(), [&](const auto& h) {
      return h.isRotation() && h.target == ancestor;
    });
    if (it != handles.end()) {
      chain.push_back(*it);
    }
  }
  std::reverse(chain.begin(), chain.end());
  return chain;
}

std::vector<Vector2d> ComputeRestJointPositions(const std::vector<MotionIkChainEntry>& chain) {
  std::vector<Vector2d> restJoints;
  restJoints.reserve(chain.size() + 1u);
  if (chain.empty()) {
    return restJoints;
  }
  restJoints.push_back(BoneOrigin(chain.front().handle));
  double cumulativeDeg = 0.0;
  for (std::size_t i = 0; i < chain.size(); ++i) {
    cumulativeDeg += static_cast<double>(chain[i].startPose.x);
    const Vector2d curStart = BoneOrigin(chain[i].handle);
    const Vector2d curEnd =
        (i + 1u < chain.size()) ? BoneOrigin(chain[i + 1u].handle) : chain[i].handle.tip;
    const Vector2d restSeg =
        Transform2d::Rotate(-cumulativeDeg * kDegreesToRadians).transformVector(curEnd - curStart);
    restJoints.push_back(restJoints.back() + restSeg);
  }
  return restJoints;
}

bool HasChildRotationBone(const std::vector<MotionHandle>& handles, const MotionHandle& bone) {
  return std::any_of(handles.begin(), handles.end(), [&](const MotionHandle& candidate) {
    return candidate.isRotation() && candidate.target != bone.target &&
           std::ranges::find(candidate.ancestors, bone.target) != candidate.ancestors.end();
  });
}

std::optional<MotionHandle> FindLayerHandleForHit(
    const std::vector<MotionLayer>& layers, const std::vector<MotionHandle>& handles,
    const std::optional<svg::SVGElement>& motionTarget, const svg::SVGElement& hit) {
  for (std::optional<svg::SVGElement> owner = hit; owner; owner = owner->parentElement()) {
    const auto it = std::find_if(layers.begin(), layers.end(), [&](const auto& row) {
      return row.target == *owner && (row.authored || row.target == motionTarget);
    });
    if (it == layers.end()) {
      continue;
    }
    const auto shown = std::find_if(handles.begin(), handles.end(),
                                    [&](const auto& h) { return h.target == it->target; });
    return shown != handles.end() ? std::optional(*shown) : BuildHandle(*it);
  }
  return std::nullopt;
}

void PopulateIkChain(MotionStageGesture& gesture, const std::vector<MotionHandle>& handles,
                     const std::vector<MotionLayer>& layers, int motionFrame) {
  for (const auto& chainHandle : BuildAncestorBoneChain(handles, gesture.handle)) {
    const auto it = std::find_if(layers.begin(), layers.end(),
                                 [&](const auto& l) { return l.target == chainHandle.target; });
    if (it == layers.end() || !it->keys) {
      continue;
    }
    const MotionPose pose = SampleMotionPose(*it->keys, motionFrame);
    gesture.ikChain.push_back(MotionIkChainEntry{
        .handle = chainHandle,
        .layer = *it,
        .startPose = pose,
        .currentPose = pose,
        .documentFromCapturedDocument = Transform2d(),
    });
  }
  gesture.ikRestJoints = ComputeRestJointPositions(gesture.ikChain);
}

MotionStageGesture CreateMotionGestureState(const MotionHandle& handle, const MotionLayer& active,
                                            const std::optional<MotionStageGesture>& previous,
                                            const Vector2d& point, bool isIkTip, int motionFrame,
                                            std::uint64_t generation, std::uint64_t sourceVersion) {
  const bool continuing =
      !isIkTip && previous && previous->handle.target == handle.target && previous->moved;
  const MotionPose start =
      continuing ? previous->value : SampleMotionPose(*active.keys, motionFrame);
  const Transform2d initialDocumentFromCapturedDocument =
      continuing ? previous->documentFromCapturedDocument : Transform2d();
  return MotionStageGesture{
      .handle = handle,
      .start = start,
      .value = start,
      .press = point,
      .initialDocumentFromCapturedDocument = initialDocumentFromCapturedDocument,
      .documentFromCapturedDocument = initialDocumentFromCapturedDocument,
      .generation = generation,
      .sourceVersion = sourceVersion,
      .held = true,
      .moved = continuing,
      .isIk = isIkTip,
      .ikChain = {},
      .ikRestJoints = {},
      .ikBendSign = handle.ikBendSign,
  };
}

std::vector<std::pair<MotionLayer, MotionPose>> CollectIkBatchUpdates(
    const MotionStageGesture& gesture, bool recording, int motionFrame) {
  if (gesture.ikChain.empty()) {
    return {};
  }
  const auto& tipEntry = gesture.ikChain.back();
  const bool shouldCommit = recording || (tipEntry.layer.authored && tipEntry.layer.keys &&
                                          tipEntry.layer.keys->contains(motionFrame));
  if (!shouldCommit) {
    return {};
  }
  std::vector<std::pair<MotionLayer, MotionPose>> batch;
  batch.reserve(gesture.ikChain.size());
  for (const auto& entry : gesture.ikChain) {
    batch.emplace_back(entry.layer, entry.currentPose);
  }
  return batch;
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
  const bool needsHandles = (posingMotionTarget() && motionPaused_) || activeTool_ == ToolId::Bone;
  if (!needsHandles || !app_.hasDocument()) {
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
    if (!layer.isRotation() && layer.target != motionTarget_) {
      continue;
    }
    if (auto handle = BuildHandle(layer)) {
      motionHandles_.push_back(std::move(*handle));
    }
  }
  if (activeTool_ != ToolId::Bone) {
    KeepTargetRig(motionHandles_, motionTarget_);
  }
  if (motionHits_) {
    SetHandleBounds(motionHandles_, *motionHits_);
  }
  LinkJoints(motionHandles_);
}

std::optional<MotionHandle> EditorShell::pickMotionHandle(const Vector2d& point) {
  const double tolerance = 10.0 / interactionController_.viewport().pixelsPerDocUnit();
  if (auto pick = PickStageControl(motionHandles_, point, tolerance)) {
    return pick->handle;
  }
  const double hitScale = pointerHitTestScale();
  auto hit = motionHits_ && !app_.editingScope()
                 ? motionHits_->findIntersecting(point,
                                                 EditorApp::StrokeHitToleranceDocument(hitScale))
                 : std::nullopt;
  if (!hit) {
    hit = app_.hitTest(point, hitScale);
  }
  if (!hit) {
    return std::nullopt;
  }
  if (auto existing = FindLayerHandleForHit(motionLayers_, motionHandles_, motionTarget_, *hit)) {
    return existing;
  }
  auto fresh = BuildHandle(SnapshotMotionLayer(*hit));
  if (!fresh || !motionHits_) {
    return fresh;
  }
  std::vector<MotionHandle> single{*fresh};
  SetHandleBounds(single, *motionHits_);
  return single.front();
}

void EditorShell::beginMotionGesture(Vector2d point) {
  auto& doc = app_.document().document();
  auto access = doc.tryWriteAccess();
  if (!access) {
    window_.wakeEventLoop();
    return;
  }
  motionPress_.reset();
  const auto previous = motionGesture_;
  const double tolerance = 10.0 / interactionController_.viewport().pixelsPerDocUnit();
  const auto stagePick = PickStageControl(motionHandles_, point, tolerance);
  const bool isIkTip = stagePick.has_value() && stagePick->isIkTip;
  auto handle = HitDraft(previous, point)
                    ? std::optional(previous->handle)
                    : (stagePick ? std::optional(stagePick->handle) : pickMotionHandle(point));
  clearMotionGesture();
  if (!handle) {
    app_.clearSelection();
    motionTarget_.reset();
    motionTracksDirty_ = true;
    return;
  }
  app_.setSelection(handle->target);
  motionCanvasSelection_ = handle->target;
  selectMotionTarget(handle->target);
  motionTracksDirty_ = true;
  const auto* active = activeMotionLayer();
  if (!active || !active->keys || active->isDrawing()) {
    return;
  }
  MotionStageGesture gesture =
      CreateMotionGestureState(*handle, *active, previous, point, isIkTip, motionFrame_,
                               selectTool_.reserveMotionGesture(), doc.sourceVersion());
  if (isIkTip) {
    PopulateIkChain(gesture, motionHandles_, motionLayers_, motionFrame_);
  }
  motionOffset_[0] = gesture.start.x;
  motionOffset_[1] = gesture.start.y;
  motionGesture_ = std::move(gesture);
  motionDraftFrame_ = motionFrame_;
}

void EditorShell::publishMotionGesture(const Vector2d& point) {
  const auto& gesture = *motionGesture_;
  const auto& doc = app_.document();
  SelectTool::ActiveDragPreview preview{
      .entity = gesture.handle.entity,
      .extraEntities = {},
      .translation = gesture.documentFromCapturedDocument.translation(),
      .pointerDocumentPoint = point,
      .mouseDown = gesture.held,
      .documentFromCachedDocument = gesture.documentFromCapturedDocument,
      .dragGeneration = gesture.generation,
      .contentIdentity =
          {
              .documentGeneration = doc.documentGeneration(),
              .version = doc.currentFrameVersion(),
              .geometryRevision = doc.nonTransformRevision(),
              .fontResourceRevision = doc.fontResourceRevision(),
          },
      .poses = {},
      .startPoses = {},
  };
  if (gesture.isIk && !gesture.ikChain.empty()) {
    preview.entity = gesture.ikChain.front().handle.entity;
    preview.documentFromCachedDocument = gesture.ikChain.front().documentFromCapturedDocument;
    preview.translation = preview.documentFromCachedDocument.translation();
    for (std::size_t i = 0; i < gesture.ikChain.size(); ++i) {
      const auto& entry = gesture.ikChain[i];
      if (i > 0u) {
        preview.extraEntities.push_back(entry.handle.entity);
      }
      preview.poses.push_back({.entity = entry.handle.entity,
                               .documentFromElement = entry.handle.capturedDocumentFromElement *
                                                      entry.documentFromCapturedDocument});
      preview.startPoses.push_back(
          {.entity = entry.handle.entity,
           .documentFromElement = entry.handle.capturedDocumentFromElement});
    }
  } else {
    preview.poses.push_back({.entity = gesture.handle.entity,
                             .documentFromElement = gesture.handle.capturedDocumentFromElement *
                                                    gesture.documentFromCapturedDocument});
    preview.startPoses.push_back(
        {.entity = gesture.handle.entity,
         .documentFromElement = gesture.handle.capturedDocumentFromElement});
  }
  selectTool_.setMotionPosePreview(std::move(preview));
}

void EditorShell::updateMotionGesture(const Vector2d& point) {
  auto& gesture = *motionGesture_;
  if (!gesture.moved &&
      point.distance(gesture.press) * interactionController_.viewport().pixelsPerDocUnit() < 2.0) {
    return;
  }
  if (gesture.isIk && !gesture.ikChain.empty() &&
      gesture.ikRestJoints.size() == gesture.ikChain.size() + 1u) {
    const std::vector<double> solvedDegrees =
        SolveChainIk(gesture.ikRestJoints, point, gesture.ikBendSign);
    Transform2d cumulativeDocumentFromCapturedDocument;
    for (std::size_t i = 0; i < gesture.ikChain.size() && i < solvedDegrees.size(); ++i) {
      auto& entry = gesture.ikChain[i];
      entry.currentPose.x = static_cast<float>(solvedDegrees[i]);
      const double deltaRad =
          (solvedDegrees[i] - static_cast<double>(entry.startPose.x)) * kDegreesToRadians;
      const Transform2d documentFromElement =
          entry.handle.capturedDocumentFromElement * cumulativeDocumentFromCapturedDocument;
      const Transform2d rotatedDocumentFromDocument =
          documentFromElement.inverse() * Transform2d::Rotate(deltaRad) * documentFromElement;
      cumulativeDocumentFromCapturedDocument =
          cumulativeDocumentFromCapturedDocument * rotatedDocumentFromDocument;
      entry.documentFromCapturedDocument = cumulativeDocumentFromCapturedDocument;
    }
    gesture.value = gesture.ikChain.back().currentPose;
    gesture.documentFromCapturedDocument = gesture.ikChain.back().documentFromCapturedDocument;
  } else {
    const Transform2d documentFromElement =
        gesture.handle.capturedDocumentFromElement * gesture.initialDocumentFromCapturedDocument;
    const Transform2d elementFromDocument = documentFromElement.inverse();
    if (gesture.handle.isRotation()) {
      const Vector2d a = elementFromDocument.transformPosition(gesture.press);
      const Vector2d b = elementFromDocument.transformPosition(point);
      if (a.length() < 1e-6 || b.length() < 1e-6) {
        return;
      }
      const double angle = std::atan2(a.x * b.y - a.y * b.x, a.dot(b));
      gesture.value.x = gesture.start.x + static_cast<float>(angle * kRadiansToDegrees);
      gesture.documentFromCapturedDocument = gesture.initialDocumentFromCapturedDocument *
                                             elementFromDocument * Transform2d::Rotate(angle) *
                                             documentFromElement;
    } else {
      const Vector2d deltaDoc = point - gesture.press;
      const Vector2d offsetLocal = elementFromDocument.transformVector(deltaDoc);
      gesture.value.x = gesture.start.x + static_cast<float>(offsetLocal.x);
      gesture.value.y = gesture.start.y + static_cast<float>(offsetLocal.y);
      gesture.documentFromCapturedDocument =
          gesture.initialDocumentFromCapturedDocument * Transform2d::Translate(deltaDoc);
    }
  }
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
  if (gesture.isIk) {
    if (auto batch = CollectIkBatchUpdates(gesture, motionRecording_, motionFrame_);
        !batch.empty()) {
      commitMotionBatch(std::move(batch));
    }
    return;
  }
  const MotionPose finalPose = gesture.value;
  const auto target = gesture.handle.target;
  const auto* layer = activeMotionLayer();
  if (layer && layer->target == target && layer->keys &&
      (motionRecording_ || (layer->authored && layer->keys->contains(motionFrame_)))) {
    commitMotionPose(*layer, finalPose, false);
  }
}

bool EditorShell::ordinaryCanvasPress(bool eligible, bool selectToolActive) {
  const ImVec2 mouse = ImGui::GetMousePos();
  if (const auto timelineRect = canvasTimelineControlScreenRect();
      timelineRect && timelineRect->contains(Vector2d(mouse.x, mouse.y))) {
    return false;
  }
  if (activeTool_ == ToolId::Bone) {
    (void)handleBoneRigPointer(eligible);
    return false;
  }
  const bool handled = handleMotionStagePointer(eligible && selectToolActive);
  return !handled && eligible && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

bool EditorShell::showStandardCanvasChrome() const {
  const bool motionHandles =
      (posingMotionTarget() && activeTool_ == ToolId::Select) || activeTool_ == ToolId::Bone;
  return previewAllowsEditing(!contentOnlyCaptureThisFrame_ && !showSamplePicker_ &&
                              !motionHandles);
}

bool EditorShell::hitActiveMotionTarget(const Vector2d& point) const {
  const double tolerance = 10.0 / interactionController_.viewport().pixelsPerDocUnit();
  if (HitDraft(motionGesture_, point) || PickStageControl(motionHandles_, point, tolerance)) {
    return true;
  }
  const auto hit =
      motionHits_ ? motionHits_->findIntersecting(
                        point, EditorApp::StrokeHitToleranceDocument(pointerHitTestScale()))
                  : std::nullopt;
  for (std::optional<svg::SVGElement> element = hit; element; element = element->parentElement()) {
    if (element == motionTarget_) {
      return true;
    }
  }
  return false;
}

bool EditorShell::acceptsMotionStageInput() const {
  return posingMotionTarget() && motionPaused_ && activeTool_ == ToolId::Select &&
         !ImGui::IsKeyPressed(ImGuiKey_Escape);
}

namespace {

void SetHandCursorIf(bool active) {
  if (active) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  }
}

}  // namespace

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
    const double tolerance = 10.0 / interactionController_.viewport().pixelsPerDocUnit();
    SetHandCursorIf(eligible && PickStageControl(motionHandles_, point, tolerance).has_value());
    return press || motionPress_.has_value();
  }
  ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  updateMotionGesture(point);
  if (!ImGui::IsMouseDown(0)) {
    finishMotionGesture();
  }
  return true;
}

void EditorShell::drawLegacyBoneOverlay(const Vector2d& baseDoc, const Vector2d& tipDoc,
                                        bool active, bool showEndRing) const {
  DrawLegacyBone(interactionController_.viewport(), baseDoc, tipDoc, active, showEndRing);
}

void EditorShell::drawMotionStageHandles() {
  if (contentOnlyCaptureThisFrame_) {
    return;
  }
  if (activeTool_ == ToolId::Bone) {
    drawBoneRigOverlay();
    return;
  }
  if (!posingMotionTarget() || !motionPaused_) {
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
    const Transform2d documentFromCapturedDocument =
        DisplayedDocumentFromCapturedDocument(handle, motionGesture_);
    if (selected && handle.bounds && !handle.isRotation()) {
      DrawMotionBox(view, *handle.bounds, documentFromCapturedDocument, true);
    }
    if (handle.isRotation() && showMotionRig_) {
      const Vector2d baseDoc = documentFromCapturedDocument.transformPosition(BoneOrigin(handle));
      const Vector2d tipDoc = documentFromCapturedDocument.transformPosition(handle.tip);
      const bool isLeaf = !HasChildRotationBone(motionHandles_, handle);
      DrawLegacyBone(view, baseDoc, tipDoc, selected, isLeaf);
    }
  }
  draw->PopClipRect();
}

}  // namespace donner::editor
