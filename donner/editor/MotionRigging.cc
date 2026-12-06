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
#include "donner/svg/SVGAnimateTransformElement.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGSVGElement.h"

namespace donner::editor {
namespace {

constexpr double kMinBoneLengthScreenPx = 5.0;
constexpr double kBoneTipSnapRadiusPx = 12.0;
constexpr double kBackgroundCoverageThreshold = 0.85;
constexpr double kSegmentHitPaddingDoc = 2.0;
constexpr ImU32 kBoneSnapRingColor = IM_COL32(0, 210, 80, 255);

std::string FormatPair(double x, double y) {
  std::ostringstream stream;
  stream.imbue(std::locale::classic());
  stream << std::fixed << std::setprecision(2) << x << ' ' << y;
  return stream.str();
}

std::string FormatTranslate(double x, double y) {
  return "translate(" + FormatPair(x, y) + ")";
}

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

std::optional<svg::SVGElement> FindInnerOffsetGroup(const svg::SVGElement& bone) {
  for (auto child = bone.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == svg::ElementType::G) {
      return *child;
    }
  }
  return std::nullopt;
}

void CollectExistingIds(const svg::SVGElement& element, std::unordered_set<std::string>& ids) {
  if (!element.id().empty()) {
    ids.insert(element.id().str());
  }
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    CollectExistingIds(*child, ids);
  }
}

std::string AllocateBoneId(const svg::SVGElement& root) {
  std::unordered_set<std::string> existingIds;
  CollectExistingIds(root, existingIds);
  for (int index = 1; index < 10000; ++index) {
    std::string candidate = "Bone" + std::to_string(index);
    if (!existingIds.contains(candidate)) {
      return candidate;
    }
  }
  return "BoneNew";
}

bool SegmentIntersectsBox(const Vector2d& a, const Vector2d& b, const Box2d& box) {
  const Box2d expanded(box.topLeft - Vector2d(kSegmentHitPaddingDoc, kSegmentHitPaddingDoc),
                       box.bottomRight + Vector2d(kSegmentHitPaddingDoc, kSegmentHitPaddingDoc));
  double tMin = 0.0;
  double tMax = 1.0;
  const Vector2d delta = b - a;
  const double origins[2] = {a.x, a.y};
  const double dirs[2] = {delta.x, delta.y};
  const double mins[2] = {expanded.topLeft.x, expanded.topLeft.y};
  const double maxs[2] = {expanded.bottomRight.x, expanded.bottomRight.y};
  for (int axis = 0; axis < 2; ++axis) {
    if (std::abs(dirs[axis]) < 1e-9) {
      if (origins[axis] < mins[axis] || origins[axis] > maxs[axis]) {
        return false;
      }
      continue;
    }
    double t1 = (mins[axis] - origins[axis]) / dirs[axis];
    double t2 = (maxs[axis] - origins[axis]) / dirs[axis];
    if (t1 > t2) {
      std::swap(t1, t2);
    }
    tMin = std::max(tMin, t1);
    tMax = std::min(tMax, t2);
    if (tMin > tMax) {
      return false;
    }
  }
  return true;
}

double ComputeCanvasArea(const svg::SVGSVGElement& rootSvg) {
  if (const auto viewBox = rootSvg.viewBox()) {
    const Vector2d size = viewBox->size();
    return std::max(0.0, size.x * size.y);
  }
  return 0.0;
}

std::unordered_map<Entity, Box2d> CollectDirectChildWorldBounds(
    const svg::DonnerController::HitTestSnapshot& snapshot,
    const svg::SVGElement& searchContainer) {
  std::unordered_map<Entity, Box2d> boundsByChild;
  snapshot.visitTargetBounds([&](const svg::SVGElement& element, const Box2d& box) {
    for (std::optional<svg::SVGElement> current = element; current;
         current = current->parentElement()) {
      if (current->parentElement() == searchContainer) {
        const Entity entity = current->entityHandle().entity();
        if (auto it = boundsByChild.find(entity); it != boundsByChild.end()) {
          it->second.addBox(box);
        } else {
          boundsByChild.emplace(entity, box);
        }
        break;
      }
    }
  });
  return boundsByChild;
}

bool IsAutoBindCandidate(const svg::SVGElement& child, const std::optional<Box2d>& bounds,
                         double canvasArea) {
  if (!child.isa<svg::SVGGraphicsElement>() || child.type() == svg::ElementType::Defs ||
      IsLocked(child) || ContainsBoneSubtree(child) || !bounds) {
    return false;
  }
  if (canvasArea > 0.0) {
    const Vector2d size = bounds->size();
    if (size.x * size.y >= canvasArea * kBackgroundCoverageThreshold) {
      return false;
    }
  }
  return true;
}

std::vector<svg::SVGElement> CollectSelectedBindTargets(
    const std::vector<svg::SVGElement>& selection, const svg::SVGElement& searchContainer,
    const svg::SVGElement& parentContainer) {
  std::vector<svg::SVGElement> result;
  for (const auto& elem : selection) {
    if (elem.parentElement() == searchContainer && elem.isa<svg::SVGGraphicsElement>() &&
        !IsLocked(elem) && !IsAncestorOf(elem, parentContainer) && !ContainsBoneSubtree(elem)) {
      result.push_back(elem);
    }
  }
  return result;
}

std::vector<svg::SVGElement> CollectSegmentBindTargets(
    const svg::DonnerController::HitTestSnapshot& snapshot, const svg::SVGElement& searchContainer,
    const svg::SVGElement& parentContainer, const Vector2d& startDoc, const Vector2d& endDoc,
    double canvasArea) {
  const auto boundsByChild = CollectDirectChildWorldBounds(snapshot, searchContainer);
  std::vector<svg::SVGElement> result;
  for (auto child = searchContainer.firstChild(); child; child = child->nextSibling()) {
    const auto it = boundsByChild.find(child->entityHandle().entity());
    const std::optional<Box2d> bounds =
        it != boundsByChild.end() ? std::optional<Box2d>(it->second) : std::nullopt;
    if (!IsAutoBindCandidate(*child, bounds, canvasArea) || IsAncestorOf(*child, parentContainer)) {
      continue;
    }
    if (SegmentIntersectsBox(startDoc, endDoc, *bounds)) {
      result.push_back(*child);
    }
  }
  return result;
}

std::optional<Transform2d> DocumentFromContainer(const svg::SVGElement& container) {
  if (container.type() == svg::ElementType::SVG) {
    return Transform2d();
  }
  if (!container.isa<svg::SVGGraphicsElement>()) {
    return std::nullopt;
  }
  const Transform2d documentFromContainer =
      container.cast<svg::SVGGraphicsElement>().elementFromWorld();
  const double det = documentFromContainer.determinant();
  if (!std::isfinite(det) || std::abs(det) < 1e-10) {
    return std::nullopt;
  }
  return documentFromContainer;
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

svg::SVGAnimateTransformElement CreateBoneRotationTrack(svg::SVGDocument& doc) {
  auto track = svg::SVGAnimateTransformElement::Create(doc);
  track.setAttribute("data-donner-motion", "rotation");
  track.setAttribute("attributeName", "transform");
  track.setAttribute("type", "rotate");
  track.setAttribute("additive", "sum");
  track.setAttribute("dur", "2s");
  track.setAttribute("calcMode", "spline");
  track.setAttribute("fill", "freeze");
  track.setAttribute("values", "0;0");
  track.setAttribute("keyTimes", "0;1");
  track.setAttribute("keySplines", "0.333333 0 0.666667 1");
  return track;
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

bool AreFinitePoints(const Vector2d& a, const Vector2d& b) {
  return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(b.x) && std::isfinite(b.y);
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

svg::SVGElement ResolveBoneParentContainer(svg::SVGDocument& doc,
                                           const std::optional<svg::SVGElement>& parentBone,
                                           const std::optional<svg::SVGElement>& editingScope) {
  if (parentBone) {
    return FindInnerOffsetGroup(*parentBone).value_or(*parentBone);
  }
  return editingScope.value_or(svg::SVGElement(doc.svgElement()));
}

svg::SVGGElement QueueBoneRigCommands(EditorApp& app, svg::SVGDocument& doc,
                                      const svg::SVGElement& parentContainer,
                                      const std::optional<svg::SVGElement>& referenceBefore,
                                      const Vector2d& startLocal, const Vector2d& deltaLocal,
                                      const std::vector<svg::SVGElement>& boundTargets) {
  const std::string boneId = AllocateBoneId(doc.svgElement());
  auto outerGroup = svg::SVGGElement::Create(doc);
  outerGroup.setAttribute("transform", FormatTranslate(startLocal.x, startLocal.y));
  auto boneGroup = svg::SVGGElement::Create(doc);
  boneGroup.setAttribute("id", boneId);
  boneGroup.setAttribute("data-donner-bone-end", FormatPair(deltaLocal.x, deltaLocal.y));
  auto track = CreateBoneRotationTrack(doc);
  auto innerOffsetGroup = svg::SVGGElement::Create(doc);
  innerOffsetGroup.setAttribute("transform", FormatTranslate(-startLocal.x, -startLocal.y));

  app.recordDocumentSourceUndoOnNextFlush("Create bone", parentContainer, std::string(doc.source()),
                                          false);
  app.applyMutation(
      EditorCommand::InsertElementCommand(parentContainer, outerGroup, referenceBefore));
  app.applyMutation(EditorCommand::InsertElementCommand(outerGroup, boneGroup));
  app.applyMutation(EditorCommand::InsertElementCommand(boneGroup, track));
  app.applyMutation(EditorCommand::InsertElementCommand(boneGroup, innerOffsetGroup));
  for (const auto& elem : boundTargets) {
    app.applyMutation(EditorCommand::InsertElementCommand(innerOffsetGroup, elem));
  }
  return boneGroup;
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
  const auto& view = interactionController_.viewport();
  const Vector2d mouseDoc = view.screenToDocument({ImGui::GetMousePos().x, ImGui::GetMousePos().y});
  const auto snap = FindSnapBoneTip(motionHandles_, view, mouseDoc);
  boneRigHoverParent_ = snap ? std::optional<svg::SVGElement>(snap->first) : std::nullopt;
  boneRigHoverTipDoc_ = snap ? snap->second : Vector2d::Zero();

  if (IsPlainLeftPress(eligible)) {
    boneRigDraft_ = BoneRigDraft{
        .startDoc = snap ? snap->second : mouseDoc,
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
    if (view.documentToScreen(finished.startDoc).distance(view.documentToScreen(finished.endDoc)) >=
        kMinBoneLengthScreenPx) {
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
  if (!app_.hasDocument() || !AreFinitePoints(startDoc, endDoc)) {
    return false;
  }
  auto& doc = app_.document().document();
  auto access = doc.tryWriteAccess();
  if (!access) {
    window_.wakeEventLoop();
    return false;
  }
  const svg::SVGElement parentContainer =
      ResolveBoneParentContainer(doc, parentBone, app_.editingScope());
  const auto documentFromContainer = DocumentFromContainer(parentContainer);
  if (IsLocked(parentContainer) || !documentFromContainer) {
    return false;
  }
  const Transform2d containerFromDocument = documentFromContainer->inverse();
  const Vector2d startLocal = containerFromDocument.transformPosition(startDoc);
  const Vector2d deltaLocal = containerFromDocument.transformPosition(endDoc) - startLocal;
  if (!AreFinitePoints(startLocal, deltaLocal) || deltaLocal.length() < 1e-4) {
    return false;
  }

  const svg::SVGElement searchContainer =
      app_.editingScope().value_or(svg::SVGElement(doc.svgElement()));
  std::vector<svg::SVGElement> boundTargets =
      CollectSelectedBindTargets(app_.selectedElements(), searchContainer, parentContainer);
  if (boundTargets.empty()) {
    const auto snapshot = svg::DonnerController(doc).captureHitTest();
    boundTargets = CollectSegmentBindTargets(*snapshot, searchContainer, parentContainer, startDoc,
                                             endDoc, ComputeCanvasArea(doc.svgElement()));
  }
  const std::optional<svg::SVGElement> referenceBefore =
      (!boundTargets.empty() && boundTargets.front().parentElement() == parentContainer)
          ? std::optional<svg::SVGElement>(boundTargets.front())
          : std::nullopt;

  const svg::SVGGElement boneGroup = QueueBoneRigCommands(
      app_, doc, parentContainer, referenceBefore, startLocal, deltaLocal, boundTargets);
  motionTracksDirty_ = true;
  motionHandleVersion_ = 0;
  motionTarget_ = boneGroup;
  motionPoseActive_ = true;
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
  auto& doc = app_.document().document();
  auto access = doc.tryWriteAccess();
  if (!access) {
    window_.wakeEventLoop();
    return false;
  }
  const auto innerOffsetGroup = FindInnerOffsetGroup(bone);
  const auto toBind = CollectBindableSiblings(app_.selectedElements(), bone);
  if (!innerOffsetGroup || toBind.empty()) {
    return false;
  }
  app_.recordDocumentSourceUndoOnNextFlush("Bind artwork to bone", bone, std::string(doc.source()),
                                           false);
  for (const auto& elem : toBind) {
    app_.applyMutation(EditorCommand::InsertElementCommand(*innerOffsetGroup, elem));
  }
  motionTracksDirty_ = true;
  motionHandleVersion_ = 0;
  window_.wakeEventLoop();
  return true;
}

}  // namespace donner::editor
