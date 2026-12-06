#define IMGUI_DEFINE_MATH_OPERATORS
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "donner/editor/EditorCommand.h"
#include "donner/editor/EditorShell.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/LockState.h"
#include "donner/editor/MotionAuthoring.h"
#include "donner/svg/SVGAnimateTransformElement.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGSVGElement.h"

namespace donner::editor {
namespace {

constexpr double kMinBoneLengthScreenPx = 5.0;
constexpr double kBoneTipSnapRadiusPx = 12.0;
constexpr ImU32 kBoneSnapRingColor = IM_COL32(0, 210, 80, 255);

bool IsBoneElement(const svg::SVGElement& element) {
  if (element.getAttribute("data-donner-bone-end").has_value()) {
    return true;
  }
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == svg::ElementType::AnimateTransform) {
      const auto channel = child->getAttribute("data-donner-motion");
      if (channel && *channel == "rotation") {
        return true;
      }
    }
  }
  return false;
}

bool ContainsBoneSubtree(const svg::SVGElement& element) {
  if (IsBoneElement(element)) {
    return true;
  }
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    if (ContainsBoneSubtree(*child)) {
      return true;
    }
  }
  return false;
}

bool IsAncestorOf(const svg::SVGElement& candidateAncestor, const svg::SVGElement& node) {
  for (std::optional<svg::SVGElement> current = node; current; current = current->parentElement()) {
    if (*current == candidateAncestor) {
      return true;
    }
  }
  return false;
}

std::optional<std::pair<svg::SVGElement, Vector2d>> FindSnapBoneTip(
    const std::vector<MotionHandle>& handles, const ViewportState& view, const Vector2d& mouseDoc) {
  const Vector2d mouseScreen = view.documentToScreen(mouseDoc);
  double bestDistance = kBoneTipSnapRadiusPx;
  std::optional<std::pair<svg::SVGElement, Vector2d>> best;
  for (const auto& handle : handles) {
    if (!handle.isRotation() || IsLocked(handle.target)) {
      continue;
    }
    const Vector2d tipScreen = view.documentToScreen(handle.tip);
    const double distance = mouseScreen.distance(tipScreen);
    if (distance <= bestDistance) {
      bestDistance = distance;
      best = std::make_pair(handle.target, handle.tip);
    }
  }
  return best;
}

bool HasChildBone(const std::vector<MotionHandle>& handles, const MotionHandle& bone) {
  for (const auto& other : handles) {
    if (other.isRotation() && other.target != bone.target &&
        std::ranges::find(other.ancestors, bone.target) != other.ancestors.end()) {
      return true;
    }
  }
  return false;
}

bool IsPlainLeftPress(bool eligible) {
  const ImGuiIO& io = ImGui::GetIO();
  return eligible && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !io.KeyShift && !io.KeyAlt &&
         !io.KeyCtrl && !io.KeySuper;
}

bool IsEligibleSiblingBindElement(const svg::SVGElement& elem, const svg::SVGElement& container,
                                  const svg::SVGElement& bone) {
  return elem.parentElement() == container && elem.isa<svg::SVGGraphicsElement>() &&
         !IsLocked(elem) && !IsAncestorOf(elem, bone) && !IsAncestorOf(bone, elem) &&
         !ContainsBoneSubtree(elem);
}

std::vector<svg::SVGElement> CollectBindableSiblings(const std::vector<svg::SVGElement>& selection,
                                                     const svg::SVGElement& bone) {
  const auto outerWrapper = bone.parentElement();
  const auto container = outerWrapper ? outerWrapper->parentElement() : std::nullopt;
  if (!container) {
    return {};
  }
  std::vector<svg::SVGElement> result;
  for (const auto& elem : selection) {
    if (IsEligibleSiblingBindElement(elem, *container, bone)) {
      result.push_back(elem);
    }
  }
  return result;
}

void UpdateBoneRigHover(const std::optional<std::pair<svg::SVGElement, Vector2d>>& snap,
                        std::optional<svg::SVGElement>& hoverParent, Vector2d& hoverTipDoc) {
  if (snap) {
    hoverParent = snap->first;
    hoverTipDoc = snap->second;
  } else {
    hoverParent.reset();
    hoverTipDoc = Vector2d::Zero();
  }
}

}  // namespace

void EditorShell::clearBoneRigDraft() {
  boneRigDraft_.reset();
  boneRigHoverParent_.reset();
}

bool EditorShell::handleBoneRigPointer(bool eligible) {
  if (!app_.hasDocument() || animationPreview_) {
    clearBoneRigDraft();
    return false;
  }
  refreshMotionHandles();
  if (eligible) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  }
  const auto& view = interactionController_.viewport();
  const Vector2d mouseDoc = view.screenToDocument({ImGui::GetMousePos().x, ImGui::GetMousePos().y});
  UpdateBoneRigHover(FindSnapBoneTip(motionHandles_, view, mouseDoc), boneRigHoverParent_,
                     boneRigHoverTipDoc_);

  if (IsPlainLeftPress(eligible)) {
    boneRigDraft_ = BoneRigDraft{
        .startDoc = boneRigHoverParent_ ? boneRigHoverTipDoc_ : mouseDoc,
        .endDoc = mouseDoc,
        .parentBone = boneRigHoverParent_,
        .active = true,
    };
    return true;
  }
  if (!boneRigDraft_ || !boneRigDraft_->active) {
    return false;
  }
  boneRigDraft_->endDoc = mouseDoc;
  if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
    const BoneRigDraft finished = *boneRigDraft_;
    boneRigDraft_.reset();
    const double dragLen =
        view.documentToScreen(finished.startDoc).distance(view.documentToScreen(finished.endDoc));
    if (dragLen >= kMinBoneLengthScreenPx) {
      (void)commitNewBone(finished.startDoc, finished.endDoc, finished.parentBone);
    }
  }
  return true;
}

void EditorShell::drawBoneRigOverlay() {
  const auto& view = interactionController_.viewport();
  auto* draw = ImGui::GetWindowDrawList();
  draw->PushClipRect({static_cast<float>(view.paneOrigin.x), static_cast<float>(view.paneOrigin.y)},
                     {static_cast<float>(view.paneOrigin.x + view.paneSize.x),
                      static_cast<float>(view.paneOrigin.y + view.paneSize.y)},
                     true);
  for (const auto& handle : motionHandles_) {
    if (!handle.isRotation()) {
      continue;
    }
    const Vector2d baseDoc = handle.capturedDocumentFromElement.transformPosition(Vector2d::Zero());
    const bool selected = handle.target == motionTarget_;
    drawLegacyBoneOverlay(baseDoc, handle.tip, selected, !HasChildBone(motionHandles_, handle));
  }
  if (boneRigHoverParent_ && !boneRigDraft_) {
    const Vector2d snapScreen = view.documentToScreen(boneRigHoverTipDoc_);
    draw->AddCircle({static_cast<float>(snapScreen.x), static_cast<float>(snapScreen.y)}, 9.5f,
                    kBoneSnapRingColor, 20, 2.5f);
  }
  if (boneRigDraft_ && boneRigDraft_->active) {
    drawLegacyBoneOverlay(boneRigDraft_->startDoc, boneRigDraft_->endDoc, true, true);
  }
  draw->PopClipRect();
}

bool EditorShell::commitNewBone(const Vector2d& startDoc, const Vector2d& endDoc,
                                const std::optional<svg::SVGElement>& parentBone) {
  if (!app_.hasDocument()) {
    return false;
  }
  auto access = app_.document().document().tryWriteAccess();
  if (!access) {
    window_.wakeEventLoop();
    return false;
  }
  const CreateBoneRigResult result = CreateBoneRig(app_, startDoc, endDoc, parentBone,
                                                   app_.selectedElements(), app_.editingScope());
  if (!result.ok || !result.boneElement) {
    return false;
  }
  motionTracksDirty_ = true;
  motionHandleVersion_ = 0;
  motionTarget_ = *result.boneElement;
  motionPoseActive_ = true;
  motionRecording_ = true;
  motionSelectionToSync_ = false;
  window_.wakeEventLoop();
  return true;
}

bool EditorShell::canBindSelectionToBone(const svg::SVGElement& bone) const {
  if (!app_.hasDocument() || IsLocked(bone)) {
    return false;
  }
  return !CollectBindableSiblings(app_.selectedElements(), bone).empty();
}

bool EditorShell::bindSelectionToBone(const svg::SVGElement& bone) {
  if (!app_.hasDocument() || IsLocked(bone)) {
    return false;
  }
  auto access = app_.document().document().tryWriteAccess();
  if (!access) {
    window_.wakeEventLoop();
    return false;
  }
  const auto toBind = CollectBindableSiblings(app_.selectedElements(), bone);
  if (toBind.empty() || !BindElementsToBone(app_, bone, toBind)) {
    return false;
  }
  motionTracksDirty_ = true;
  motionHandleVersion_ = 0;
  window_.wakeEventLoop();
  return true;
}

}  // namespace donner::editor
