#include "donner/editor/CapturedPresentation.h"

#include <unordered_map>
#include <utility>

#include "donner/editor/SelectionAabb.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/internal/PresentedRootViewport.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {
namespace {

bool HasFixedAncestor(const svg::SVGElement& element) {
  for (auto parent = element.parentElement(); parent.has_value();
       parent = parent->parentElement()) {
    const auto& style = parent->getComputedStyle();
    const auto filters = style.filter.get();
    if (style.clipPath.getStoredValue() != nullptr || style.mask.get().has_value() ||
        (filters.has_value() && !filters->empty())) {
      return true;
    }
  }
  return false;
}

bool PathBoundsCoverFrame(const svg::SVGElement& element) {
  if (!CollectRenderableTextRoots(element).empty() || !CollectRenderableImages(element).empty()) {
    return false;
  }
  const auto geometry = CollectRenderableGeometry(element);
  if (geometry.empty()) {
    return false;
  }
  for (const auto& leaf : geometry) {
    const auto& style = leaf.getComputedStyle();
    if (!style.stroke.get().value().is<svg::PaintServer::None>() ||
        style.markerStart.get().has_value() || style.markerMid.get().has_value() ||
        style.markerEnd.get().has_value()) {
      return false;
    }
  }
  return true;
}

bool HasUnboundedPaintEffect(const svg::SVGElement& element) {
  const auto& style = element.getComputedStyle();
  const auto filters = style.filter.get();
  return style.clipPath.getStoredValue() != nullptr || style.mask.get().has_value() ||
         (filters.has_value() && !filters->empty()) || style.markerStart.get().has_value() ||
         style.markerMid.get().has_value() || style.markerEnd.get().has_value();
}

bool IsNonPaintedElement(svg::ElementType type) {
  switch (type) {
    case svg::ElementType::Defs:
    case svg::ElementType::Style:
    case svg::ElementType::Metadata:
    case svg::ElementType::Title:
    case svg::ElementType::Desc: return true;
    default: return false;
  }
}

bool IsModelledContainer(svg::ElementType type) {
  switch (type) {
    case svg::ElementType::G:
    case svg::ElementType::A:
    case svg::ElementType::Text:
    case svg::ElementType::TSpan:
    case svg::ElementType::TextPath: return true;
    default: return false;
  }
}

bool HasUnmodelledPaint(const svg::SVGElement& element) {
  if (HasUnboundedPaintEffect(element)) {
    return true;
  }
  if (element.isa<svg::SVGGeometryElement>() || IsNonPaintedElement(element.type())) {
    return false;
  }
  if (!IsModelledContainer(element.type())) {
    return true;
  }
  for (auto child = element.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (HasUnmodelledPaint(*child)) {
      return true;
    }
  }
  return false;
}

std::vector<Box2d> PaintBounds(const svg::SVGElement& element, bool& bounded) {
  std::vector<Box2d> boxes;
  bounded = !HasUnmodelledPaint(element);
  for (const auto& geometry : CollectRenderableGeometry(element)) {
    bounded &= !HasUnboundedPaintEffect(geometry);
    if (const auto box = GeometryWorldFrameBounds(geometry)) {
      boxes.push_back(*box);
    }
  }
  for (const auto& text : CollectRenderableTextRoots(element)) {
    bounded &= !HasUnboundedPaintEffect(text);
    if (const auto box = TextWorldInkBounds(text)) {
      Box2d coverage = *box;
      if (const auto frame = TextWorldFrameBounds(text)) {
        coverage.addBox(*frame);
      }
      boxes.push_back(coverage);
    }
  }
  for (const auto& image : CollectRenderableImages(element)) {
    bounded &= !HasUnboundedPaintEffect(image);
    if (const auto box = ImageWorldFrameBounds(image)) {
      boxes.push_back(*box);
    }
  }
  return boxes;
}

bool IsNonRenderedHoverContainer(svg::ElementType type) {
  switch (type) {
    case svg::ElementType::Defs:
    case svg::ElementType::ClipPath:
    case svg::ElementType::Mask:
    case svg::ElementType::Filter:
    case svg::ElementType::Pattern:
    case svg::ElementType::LinearGradient:
    case svg::ElementType::RadialGradient:
    case svg::ElementType::Symbol:
    case svg::ElementType::Marker:
    case svg::ElementType::Style: return true;
    default: return false;
  }
}

bool IsRenderableHoverLeaf(const svg::SVGElement& element, svg::ElementType type) {
  return element.isa<svg::SVGGeometryElement>() || type == svg::ElementType::Text ||
         type == svg::ElementType::Image || type == svg::ElementType::Use;
}

bool IsCoveredByHoverAncestor(const svg::SVGElement& element, Entity owner,
                              const std::unordered_map<Entity, Entity>& hoverOwnerByEntity) {
  for (auto parent = element.parentElement(); parent.has_value();
       parent = parent->parentElement()) {
    const auto found = hoverOwnerByEntity.find(parent->entity());
    if (found != hoverOwnerByEntity.end() && found->second == owner) {
      return true;
    }
  }
  return false;
}

bool IsDifferentOwnerHoverRoot(const svg::SVGElement& node, Entity currentOwner,
                               const std::unordered_map<Entity, Entity>& hoverOwnerByEntity) {
  const auto found = hoverOwnerByEntity.find(node.entity());
  return found != hoverOwnerByEntity.end() && found->second != currentOwner;
}

struct HoverSubtreeScanResult {
  bool truncated = false;
  bool hadOverlap = false;
};

void PushChildrenReversed(const svg::SVGElement& node, std::vector<svg::SVGElement>& stack,
                          std::vector<svg::SVGElement>& children) {
  children.clear();
  for (auto child = node.firstChild(); child.has_value(); child = child->nextSibling()) {
    children.push_back(*child);
  }
  for (auto it = children.rbegin(); it != children.rend(); ++it) {
    stack.push_back(*it);
  }
}

bool ChargeHoverLeaf(const svg::SVGElement& node, std::unordered_set<Entity>& visitedHoverLeaves,
                     std::size_t& remainingGeometryBudget, HoverSubtreeScanResult& scan,
                     std::vector<svg::SVGElement>& collectedLeaves) {
  if (!visitedHoverLeaves.insert(node.entity()).second) {
    scan.hadOverlap = true;
    return true;
  }
  if (remainingGeometryBudget == 0) {
    scan.truncated = true;
    return false;
  }
  --remainingGeometryBudget;
  // Only childless leaves are safe to pass to OverlayRenderer::captureChromeSnapshot on a
  // truncated/split fallback path without re-expanding an unbounded child subtree.
  if (!node.firstChild().has_value()) {
    collectedLeaves.push_back(node);
  }
  return true;
}

HoverSubtreeScanResult CollectBoundedHoverLeaves(
    const svg::SVGElement& root, Entity owner,
    const std::unordered_map<Entity, Entity>& hoverOwnerByEntity,
    std::unordered_set<Entity>& visitedHoverLeaves, std::size_t& remainingGeometryBudget,
    std::size_t& remainingTraversalBudget, std::vector<svg::SVGElement>& collectedLeaves) {
  HoverSubtreeScanResult scan;
  std::vector<svg::SVGElement> stack{root};
  std::vector<svg::SVGElement> children;
  collectedLeaves.clear();

  while (!stack.empty()) {
    if (remainingTraversalBudget == 0) {
      scan.truncated = true;
      break;
    }
    --remainingTraversalBudget;

    const svg::SVGElement node = stack.back();
    stack.pop_back();
    if (node != root && IsDifferentOwnerHoverRoot(node, owner, hoverOwnerByEntity)) {
      scan.hadOverlap = true;
      continue;
    }

    const std::optional<svg::ElementType> type = node.tryType();
    if (!type.has_value() || IsNonRenderedHoverContainer(*type)) {
      continue;
    }

    if (IsRenderableHoverLeaf(node, *type) &&
        !ChargeHoverLeaf(node, visitedHoverLeaves, remainingGeometryBudget, scan,
                         collectedLeaves)) {
      break;
    }

    // Descend even under renderable leaf types: SelectionAabb collects geometry below
    // <text>/<image>/<use> and <use> bounds below geometry/text/image elements.
    PushChildrenReversed(node, stack, children);
  }

  return scan;
}

std::optional<CapturedPresentation::Adornment> BuildSourceHoverAdornment(
    const svg::SVGElement& element, Entity owner, const HoverSubtreeScanResult& scan,
    std::span<const svg::SVGElement> collectedLeaves) {
  if (!scan.truncated && !scan.hadOverlap) {
    const std::array hovered{element};
    return CapturedPresentation::Adornment{
        .subject = element.entity(),
        .owner = owner,
        .chrome = OverlayRenderer::captureChromeSnapshot({}, std::nullopt, Transform2d(),
                                                         std::nullopt, hovered)};
  }
  if (!collectedLeaves.empty()) {
    return CapturedPresentation::Adornment{
        .subject = element.entity(),
        .owner = owner,
        .chrome = OverlayRenderer::captureChromeSnapshot({}, std::nullopt, Transform2d(),
                                                         std::nullopt, collectedLeaves)};
  }
  return std::nullopt;
}

}  // namespace

std::optional<svg::SVGElement> CapturedPresentation::findAttachedElement(svg::SVGDocument& document,
                                                                         Entity entity) {
  Registry& registry = document.unsafeRegistry();
  if (entity == entt::null || !registry.valid(entity)) {
    return std::nullopt;
  }
  svg::SVGElement element(EntityHandle(registry, entity));
  if (!element.tryType().has_value()) {
    return std::nullopt;
  }
  svg::SVGElement root = element;
  while (const auto parent = root.parentElement()) {
    root = *parent;
  }
  return root == document.svgElement() ? std::optional<svg::SVGElement>(element) : std::nullopt;
}

void CapturedPresentation::capturePose(const svg::SVGElement& element) {
  const Entity entity = element.entity();
  if (element.isa<svg::SVGGraphicsElement>()) {
    trackedPoses_[entity] = PresentationPose{
        .entity = entity,
        .documentFromElement = element.cast<svg::SVGGraphicsElement>().elementFromWorld()};
  }
  bool boundedPaint = true;
  trackedPaintBounds_[entity] = PaintBounds(element, boundedPaint);
  if (!boundedPaint || HasFixedAncestor(element)) {
    rasterBound_.insert(entity);
  }
}

std::optional<PresentationPose> CapturedPresentation::pose(Entity entity) const {
  const auto found = trackedPoses_.find(entity);
  return found != trackedPoses_.end() ? std::optional<PresentationPose>(found->second)
                                      : std::nullopt;
}

Entity CapturedPresentation::adornmentOwner(const svg::SVGElement& element) const {
  for (std::optional<svg::SVGElement> ancestor = element; ancestor.has_value();
       ancestor = ancestor->parentElement()) {
    const Entity entity = ancestor->entity();
    if (independentlyMovable_.contains(entity)) {
      return entity;
    }
  }
  return entt::null;
}

void CapturedPresentation::captureAdornments(
    std::span<const svg::SVGElement> sourceHover,
    const std::optional<LockedRejectionFlashInput>& lockedFlash) {
  std::vector<std::pair<svg::SVGElement, Entity>> uniqueHover;
  uniqueHover.reserve(sourceHover.size());
  std::unordered_map<Entity, Entity> hoverOwnerByEntity;
  hoverOwnerByEntity.reserve(sourceHover.size());
  for (const auto& element : sourceHover) {
    const Entity entity = element.entity();
    if (!hoverOwnerByEntity.contains(entity)) {
      const Entity owner = adornmentOwner(element);
      hoverOwnerByEntity.emplace(entity, owner);
      uniqueHover.emplace_back(element, owner);
    }
  }

  std::size_t sourceHoverAdornments = 0;
  std::size_t remainingGeometryBudget = kMaxSourceHoverGeometryItems;
  std::size_t remainingTraversalBudget = kMaxSourceHoverTraversalNodes;
  std::unordered_set<Entity> visitedHoverLeaves;
  std::vector<svg::SVGElement> collectedLeaves;

  for (const auto& [element, owner] : uniqueHover) {
    if (sourceHoverAdornments >= kMaxSourceHoverAdornments || remainingGeometryBudget == 0 ||
        remainingTraversalBudget == 0) {
      break;
    }
    if (IsCoveredByHoverAncestor(element, owner, hoverOwnerByEntity)) {
      continue;
    }

    const HoverSubtreeScanResult scan = CollectBoundedHoverLeaves(
        element, owner, hoverOwnerByEntity, visitedHoverLeaves, remainingGeometryBudget,
        remainingTraversalBudget, collectedLeaves);
    if (auto adornment = BuildSourceHoverAdornment(element, owner, scan, collectedLeaves)) {
      adornments_.push_back(std::move(*adornment));
      ++sourceHoverAdornments;
    }
  }

  if (lockedFlash.has_value()) {
    adornments_.push_back(
        Adornment{.subject = lockedFlash->element.entity(),
                  .owner = adornmentOwner(lockedFlash->element),
                  .lockedFlash = true,
                  .chrome = OverlayRenderer::captureChromeSnapshot(
                      {}, std::nullopt, Transform2d(), std::nullopt, {}, std::nullopt,
                      SelectionChromeDetail::Full, Transform2d(), lockedFlash)});
  }
}

bool CapturedPresentation::captureSelected(svg::SVGDocument& document,
                                           std::span<const svg::SVGElement> selection,
                                           const std::optional<svg::SVGElement>& livePath) {
  for (const auto& element : selection) {
    if (!element.belongsToRegistry(&document.unsafeRegistry())) {
      return false;
    }
    const EntityHandle handle = element.unsafeEntityHandle();
    if (!handle.valid()) {
      return false;
    }
    const Entity entity = handle.entity();
    selection_.push_back(entity);
    capturePose(element);
    if (const auto capturedPose = pose(entity)) {
      poses_.push_back(*capturedPose);
    }
    const std::array selected{element};
    objects_.push_back(
        Object{.entity = entity,
               .chrome = OverlayRenderer::captureChromeSnapshot(
                   selected, std::nullopt, Transform2d(), std::nullopt, {}, std::nullopt,
                   SelectionChromeDetail::Complete, Transform2d(), std::nullopt, 1.0,
                   livePath == std::optional(element) ? livePath : std::nullopt),
               .pathBoundsCoverFrame = PathBoundsCoverFrame(element),
               .paintBoundsDoc = paintBounds(entity)});
  }
  for (const auto& element : selection) {
    for (auto parent = element.parentElement(); parent.has_value();
         parent = parent->parentElement()) {
      if (std::ranges::find(selection_, parent->entity()) != selection_.end()) {
        affinePreviewAllowed_ = false;
      }
    }
  }
  return true;
}

void CapturedPresentation::captureTracked(svg::SVGDocument& document,
                                          std::span<const Entity> tracked) {
  for (Entity entity : tracked) {
    if (trackedPoses_.contains(entity)) {
      continue;
    }
    const auto element = findAttachedElement(document, entity);
    if (element.has_value()) {
      capturePose(*element);
    } else {
      absent_.insert(entity);
    }
  }
}

void CapturedPresentation::captureValidatedAdornments(
    svg::SVGDocument& document, std::span<const svg::SVGElement> sourceHover,
    const std::optional<LockedRejectionFlashInput>& lockedFlash) {
  std::vector<svg::SVGElement> validHover;
  for (const auto& hovered : sourceHover) {
    if (hovered.belongsToRegistry(&document.unsafeRegistry()) &&
        hovered.unsafeEntityHandle().valid()) {
      validHover.push_back(hovered);
    }
  }
  auto validFlash = lockedFlash;
  if (validFlash.has_value() &&
      (!validFlash->element.belongsToRegistry(&document.unsafeRegistry()) ||
       !validFlash->element.unsafeEntityHandle().valid())) {
    validFlash.reset();
  }
  captureAdornments(validHover, validFlash);
}

std::shared_ptr<const CapturedPresentation> CapturedPresentation::Capture(
    svg::SVGDocument& document, PresentationIdentity identity,
    std::span<const svg::SVGElement> selection, std::span<const Entity> tracked,
    std::span<const Entity> independentlyMovable, std::span<const svg::SVGElement> sourceHover,
    const std::optional<LockedRejectionFlashInput>& lockedFlash,
    const std::optional<svg::SVGElement>& livePath, const std::optional<TextEditing>& textEditing,
    bool capturePointerTargets) {
  const auto access = document.writeAccess();
  auto snapshot = std::shared_ptr<CapturedPresentation>(new CapturedPresentation());
  snapshot->independentlyMovable_.insert(independentlyMovable.begin(), independentlyMovable.end());
  snapshot->canvasSize_ = document.canvasSize();
  const std::optional<Box2d> presentedViewBox = svg::internal::PresentedRootViewBox(document);
  snapshot->documentOrigin_ =
      (presentedViewBox && !presentedViewBox->isEmpty()) ? presentedViewBox->topLeft : Vector2d();
  if (!snapshot->captureSelected(document, selection, livePath)) {
    return nullptr;
  }
  if (capturePointerTargets) {
    snapshot->pointerTargets_ = svg::DonnerController(document).captureHitTest();
  }
  snapshot->captureTracked(document, tracked);
  snapshot->captureValidatedAdornments(document, sourceHover, lockedFlash);
  identity.documentRevision = document.handle()->revision();
  snapshot->identity_ = identity;
  if (textEditing.has_value() && textEditing->identity.sameScene(identity) &&
      textEditing->canvasSize == snapshot->canvasSize_) {
    snapshot->textEditing_ = textEditing;
  }
  return snapshot;
}

}  // namespace donner::editor
