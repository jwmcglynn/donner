#include "donner/editor/PaintPopupController.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <numbers>
#include <utility>

#include "donner/editor/EditorApp.h"

namespace donner::editor {
namespace {

/// The first selected element whose paint is read-only for \p reason.
std::optional<svg::SVGElement> FirstElementReadOnlyFor(const TargetPaint& paint,
                                                       PaintReadOnlyReason reason) {
  for (const ElementPaint& element : paint.elements) {
    if (element.kind == PaintKind::ReadOnly && element.readOnlyReason == reason) {
      return element.element;
    }
  }
  return std::nullopt;
}

/// Whether a local copy can make every read-only element of \p paint editable.
bool LocalCopyResolvesReadOnly(const TargetPaint& paint) {
  return std::all_of(paint.elements.begin(), paint.elements.end(), [](const ElementPaint& element) {
    return element.kind != PaintKind::ReadOnly || IsLocallyCopyable(element);
  });
}

/// Whether the selection's fill or stroke is read-only.
bool SelectionPaintReadOnly(EditorApp& app) {
  return ClassifySelectionPaint(app, PaintProperty::Fill).kind == PaintKind::ReadOnly ||
         ClassifySelectionPaint(app, PaintProperty::Stroke).kind == PaintKind::ReadOnly;
}

}  // namespace

std::string_view PaintReadOnlyReasonText(PaintReadOnlyReason reason) {
  switch (reason) {
    case PaintReadOnlyReason::ImportantStyleRule:
      return "A stylesheet rule marked !important sets this paint.";
    case PaintReadOnlyReason::UseDefinition:
      return "This paint belongs to a shared definition used by every instance.";
    case PaintReadOnlyReason::ExternalReference:
      return "This gradient uses a template from another document.";
    case PaintReadOnlyReason::UsersUnknown:
      return "This gradient's other users could not all be found.";
    case PaintReadOnlyReason::UnsupportedPaint:
      return "This paint is not a gradient the editor can change.";
  }
  return "This paint cannot be edited.";
}

std::string GradientRampPreviewSvg(std::span<const GradientStopDescription> stops, Vector2d size) {
  const std::string width = std::format("{}", size.x);
  const std::string height = std::format("{}", size.y);
  std::string svg = std::format(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {0} {1}" width="{0}" height="{1}">)svg"
      R"svg(<defs><pattern id="checker" width="8" height="8" patternUnits="userSpaceOnUse">)svg"
      R"svg(<rect width="8" height="8" fill="#ffffff"/><rect width="4" height="4" fill="#c8c8c8"/>)svg"
      R"svg(<rect x="4" y="4" width="4" height="4" fill="#c8c8c8"/></pattern>)svg"
      R"svg(<linearGradient id="stops">)svg",
      width, height);
  for (const GradientStopDescription& stop : stops) {
    const double opacity = stop.opacity * static_cast<double>(stop.color.a) / 255.0;
    svg += std::format(
        R"svg(<stop offset="{}" stop-color="{}" stop-opacity="{}"/>)svg", stop.offset,
        css::RGBA::RGB(stop.color.r, stop.color.g, stop.color.b).toHexString(), opacity);
  }
  svg += std::format(
      R"svg(</linearGradient></defs><rect width="{0}" height="{1}" fill="url(#checker)"/>)svg"
      R"svg(<rect id="ramp" width="{0}" height="{1}" fill="url(#stops)"/></svg>)svg",
      width, height);
  return svg;
}

void PaintPopupController::refresh(EditorApp& app, PaintProperty property) {
  const bool propertyChanged = property_ != property;
  property_ = property;
  description_ = DescribeSelectionPaint(app, property);
  const bool selectionChanged = app.selectedElements() != shownSelection_;
  if (selectionChanged) {
    shownSelection_ = app.selectedElements();
    selectedStop_.reset();
  }
  reconcileStopIdentities(selectionChanged || propertyChanged);
  const std::size_t stopCount = description_.gradient ? description_.gradient->stops.size() : 0u;
  if (selectedStop_.has_value() && *selectedStop_ >= stopCount) {
    selectedStop_.reset();
  }
  // A drag belongs to the objects it started on, so other objects have none of its stops.
  dropStaleGestures(app, selectionChanged ? 0u : stopCount);
  if (selectionChanged && continuousEdit_) {
    // So does a slider edit; the slider starts no other until it is released.
    continuousEdit_ = false;
    droppedControl_ = continuousControl_;
    endOwnGesture(app);
  }
}

void PaintPopupController::dropStaleGestures(EditorApp& app, std::size_t stopCount) {
  if (!drag_.has_value() && !continuousEdit_) {
    return;
  }
  // Undo, redo and document loads end the gesture this popup opened.
  if (app.undoGestureId() != gestureId_) {
    drag_.reset();
    continuousEdit_ = false;
    return;
  }
  if (drag_.has_value() && drag_->index >= stopCount) {
    // The dragged stop is gone; its moves so far are one undo step.
    drag_.reset();
    endOwnGesture(app);
  }
}

void PaintPopupController::joinGesture(EditorApp& app, std::string label) {
  if (gestureId_ != 0u && app.undoGestureId() == gestureId_) {
    return;
  }
  openedGesture_ = !app.undoGestureOpen();
  app.beginUndoGesture(std::move(label));
  gestureId_ = app.undoGestureId();
}

void PaintPopupController::endOwnGesture(EditorApp& app) {
  if (openedGesture_ && app.undoGestureId() == gestureId_) {
    app.endUndoGesture();
  }
}

bool PaintPopupController::gradientEditable() const {
  const PaintKind shown = kind();
  return description_.gradient.has_value() && description_.paint.sharedGradient.has_value() &&
         (shown == PaintKind::LinearGradient || shown == PaintKind::RadialGradient);
}

PaintEditResult PaintPopupController::editGradient(const std::function<PaintEditResult()>& edit) {
  return gradientEditable() ? edit() : PaintEditResult::InvalidRequest;
}

PaintReadOnlyAction PaintPopupController::readOnlyAction() const {
  if (kind() != PaintKind::ReadOnly) {
    return PaintReadOnlyAction::None;
  }
  const TargetPaint& paint = description_.paint;
  if (FirstElementReadOnlyFor(paint, PaintReadOnlyReason::UseDefinition).has_value() &&
      paint.elements.size() == 1u) {
    return PaintReadOnlyAction::EditDefinition;
  }
  if (description_.canAllocateIds && LocalCopyResolvesReadOnly(paint)) {
    return PaintReadOnlyAction::MakeLocalCopy;
  }
  return PaintReadOnlyAction::None;
}

void PaintPopupController::selectStop(std::optional<std::size_t> index) {
  const std::size_t stopCount = gradientEditable() ? description_.gradient->stops.size() : 0u;
  selectedStop_ = index.has_value() && *index < stopCount ? index : std::nullopt;
}

PaintEditResult PaintPopupController::setPaintType(EditorApp& app, PaintKind kind) {
  PendingStopRemap remap = identityStopRemap();
  return retainStopRemap(SetPaintType(app, property_, kind), std::move(remap));
}

PaintEditResult PaintPopupController::addStop(EditorApp& app, double offset) {
  const double clamped = std::clamp(offset, 0.0, 1.0);
  PendingStopRemap remap = identityStopRemap();
  const PaintEditResult result =
      editGradient([&] { return AddGradientStop(app, property_, clamped); });
  if (result == PaintEditResult::Applied) {
    // The new stop goes before the first stop with a greater offset.
    const auto& stops = description_.gradient->stops;
    selectedStop_ = static_cast<std::size_t>(std::count_if(
        stops.begin(), stops.end(),
        [clamped](const GradientStopDescription& stop) { return stop.offset <= clamped; }));
    for (std::optional<std::size_t>& index : remap.currentIndices) {
      if (index.has_value() && *index >= *selectedStop_) {
        ++*index;
      }
    }
    ++remap.currentStopCount;
    pendingStopRemap_ = std::move(remap);
  }
  return result;
}

std::size_t PaintPopupController::indexAfterMove(std::size_t index, double offset) const {
  // The moved stop goes before the first other stop with a greater offset.
  const auto& stops = description_.gradient->stops;
  std::size_t result = 0;
  for (std::size_t i = 0; i < stops.size(); ++i) {
    if (i != index && stops[i].offset <= offset) {
      ++result;
    }
  }
  return result;
}

bool PaintPopupController::beginStopDrag(EditorApp& app, std::size_t index) {
  if (!gradientEditable() || index >= description_.gradient->stops.size()) {
    return false;
  }
  selectedStop_ = index;
  drag_ = StopDrag{.index = index};
  joinGesture(app, std::string(kMoveGradientStopLabel));
  return true;
}

PaintEditResult PaintPopupController::dragStop(EditorApp& app, double offset, bool detached) {
  if (!drag_.has_value() || !description_.gradient.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  // A gradient keeps at least two stops, so with two the stop cannot be pulled off.
  drag_->detached = detached && description_.gradient->stops.size() > 2u;
  if (detached) {
    return PaintEditResult::NoChange;
  }
  const double clamped = std::clamp(offset, 0.0, 1.0);
  PendingStopRemap remap = moveStopRemap(drag_->index, clamped);
  const PaintEditResult result =
      editGradient([&] { return MoveGradientStop(app, property_, drag_->index, clamped); });
  if (result == PaintEditResult::Applied) {
    drag_->index = indexAfterMove(drag_->index, clamped);
    selectedStop_ = drag_->index;
    pendingStopRemap_ = std::move(remap);
  }
  return result;
}

PaintEditResult PaintPopupController::endStopDrag(EditorApp& app) {
  if (!drag_.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  const StopDrag drag = *drag_;
  drag_.reset();
  if (app.undoGestureId() != gestureId_) {
    // Undo, redo or a document load already ended the drag's gesture.
    return PaintEditResult::InvalidRequest;
  }
  PaintEditResult result = PaintEditResult::NoChange;
  if (drag.detached) {
    // The removal belongs to the same undo step as the moves before it.
    if (openedGesture_) {
      app.relabelUndoGesture(std::string(kRemoveGradientStopLabel));
    }
    PendingStopRemap remap = identityStopRemap();
    if (drag.index < remap.currentIndices.size()) {
      remap.currentIndices[drag.index].reset();
      for (std::optional<std::size_t>& index : remap.currentIndices) {
        if (index.has_value() && *index > drag.index) {
          --*index;
        }
      }
      --remap.currentStopCount;
    }
    result = editGradient([&] { return RemoveGradientStop(app, property_, drag.index); });
    if (result == PaintEditResult::Applied) {
      selectedStop_.reset();
      pendingStopRemap_ = std::move(remap);
    }
  }
  endOwnGesture(app);
  return result;
}

PaintEditResult PaintPopupController::removeStop(EditorApp& app, std::size_t index) {
  PendingStopRemap remap = identityStopRemap();
  if (index < remap.currentIndices.size()) {
    remap.currentIndices[index].reset();
    for (std::optional<std::size_t>& current : remap.currentIndices) {
      if (current.has_value() && *current > index) {
        --*current;
      }
    }
    --remap.currentStopCount;
  }
  const PaintEditResult result =
      editGradient([&] { return RemoveGradientStop(app, property_, index); });
  if (result == PaintEditResult::Applied) {
    selectedStop_.reset();
    pendingStopRemap_ = std::move(remap);
  }
  return result;
}

bool PaintPopupController::beginContinuousEdit(EditorApp& app, std::string label,
                                               std::uint32_t control) {
  if (droppedControl_ == control) {
    return false;
  }
  if (!continuousEdit_) {
    continuousEdit_ = true;
    continuousControl_ = control;
    joinGesture(app, std::move(label));
  }
  return true;
}

void PaintPopupController::endContinuousEdit(EditorApp& app) {
  droppedControl_.reset();
  if (!continuousEdit_) {
    return;
  }
  continuousEdit_ = false;
  endOwnGesture(app);
}

void PaintPopupController::releaseDroppedControl(std::uint32_t activeControl) {
  if (droppedControl_ != activeControl) {
    droppedControl_.reset();
  }
}

PaintEditResult PaintPopupController::setSelectedStopColor(EditorApp& app, css::RGBA color) {
  if (!selectedStop_.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  return setStopColor(app, description_.gradient->stops[*selectedStop_], color);
}

PaintEditResult PaintPopupController::setSelectedStopOpacity(EditorApp& app, double opacity) {
  if (!selectedStop_.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  return setStopOpacity(app, description_.gradient->stops[*selectedStop_], opacity);
}

PaintEditResult PaintPopupController::setSelectedStopOffset(EditorApp& app, double offset) {
  if (!selectedStop_.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  return setStopOffset(app, description_.gradient->stops[*selectedStop_], offset);
}

PaintEditResult PaintPopupController::setStopColor(EditorApp& app,
                                                   const GradientStopDescription& stop,
                                                   css::RGBA color) {
  const std::optional<std::size_t> index = stopIndex(stop);
  if (!index.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  PendingStopRemap remap = identityStopRemap();
  const PaintEditResult result =
      editGradient([&] { return SetGradientStopColor(app, property_, *index, color); });
  return retainStopRemap(result, std::move(remap));
}

PaintEditResult PaintPopupController::setStopOpacity(EditorApp& app,
                                                     const GradientStopDescription& stop,
                                                     double opacity) {
  const std::optional<std::size_t> index = stopIndex(stop);
  if (!index.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  PendingStopRemap remap = identityStopRemap();
  const PaintEditResult result =
      editGradient([&] { return SetGradientStopOpacity(app, property_, *index, opacity); });
  return retainStopRemap(result, std::move(remap));
}

PaintEditResult PaintPopupController::setStopOffset(EditorApp& app,
                                                    const GradientStopDescription& stop,
                                                    double offset) {
  const std::optional<std::size_t> index = stopIndex(stop);
  if (!index.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  const double clamped = std::clamp(offset, 0.0, 1.0);
  PendingStopRemap remap = moveStopRemap(*index, clamped);
  const PaintEditResult result =
      editGradient([&] { return MoveGradientStop(app, property_, *index, clamped); });
  if (result == PaintEditResult::Applied) {
    if (selectedStop_ && *selectedStop_ < remap.currentIndices.size()) {
      selectedStop_ = remap.currentIndices[*selectedStop_];
    }
    pendingStopRemap_ = std::move(remap);
  }
  return result;
}

std::optional<std::size_t> PaintPopupController::stopIndex(
    const GradientStopDescription& stop) const {
  if (!gradientEditable() || stop.editIdentity == 0) {
    return std::nullopt;
  }
  const auto found = std::ranges::find(stopIdentities_, stop.editIdentity);
  return found == stopIdentities_.end() ? std::nullopt
                                        : std::optional<std::size_t>(static_cast<std::size_t>(
                                              found - stopIdentities_.begin()));
}

void PaintPopupController::reconcileStopIdentities(bool selectionChanged) {
  bool appliedRemap = false;
  if (selectionChanged || !description_.gradient.has_value()) {
    stopIdentities_.clear();
    stopElements_.clear();
    pendingStopRemap_.reset();
  } else if (pendingStopRemap_) {
    applyStopRemap(*pendingStopRemap_);
    pendingStopRemap_.reset();
    appliedRemap = true;
  }
  if (!description_.gradient.has_value()) {
    return;
  }
  const std::size_t stopCount = description_.gradient->stops.size();
  std::vector<svg::SVGElement> currentElements;
  currentElements.reserve(stopCount);
  for (const GradientStopDescription& stop : description_.gradient->stops) {
    if (!stop.element.has_value()) {
      stopIdentities_.clear();
      stopElements_.clear();
      return;
    }
    currentElements.push_back(*stop.element);
  }
  if (!appliedRemap && !stopElements_.empty() && stopElements_ != currentElements) {
    stopIdentities_.clear();
  }
  assignStopIdentities();
  stopElements_ = std::move(currentElements);
}

void PaintPopupController::assignStopIdentities() {
  const std::size_t stopCount = description_.gradient->stops.size();
  if (stopIdentities_.size() != stopCount) {
    stopIdentities_.assign(stopCount, 0);
  }
  for (std::size_t i = 0; i < stopCount; ++i) {
    if (stopIdentities_[i] == 0) {
      stopIdentities_[i] = ++nextStopIdentity_;
    }
    description_.gradient->stops[i].editIdentity = stopIdentities_[i];
  }
}

void PaintPopupController::applyStopRemap(const PendingStopRemap& remap) {
  if (description_.gradient->stops.size() != remap.currentStopCount ||
      remap.currentIndices.size() != remap.priorIdentities.size()) {
    stopIdentities_.clear();
    return;
  }
  std::vector<std::uint64_t> current(remap.currentStopCount, 0);
  for (std::size_t i = 0; i < remap.priorIdentities.size(); ++i) {
    if (!remap.currentIndices[i].has_value() || *remap.currentIndices[i] >= current.size()) {
      continue;
    }
    current[*remap.currentIndices[i]] = remap.priorIdentities[i];
  }
  stopIdentities_ = std::move(current);
}

PaintPopupController::PendingStopRemap PaintPopupController::identityStopRemap() const {
  PendingStopRemap remap;
  if (!description_.gradient.has_value() ||
      stopIdentities_.size() != description_.gradient->stops.size()) {
    return remap;
  }
  remap.currentStopCount = stopIdentities_.size();
  remap.priorIdentities = stopIdentities_;
  remap.currentIndices.reserve(remap.currentStopCount);
  for (std::size_t i = 0; i < remap.currentStopCount; ++i) {
    remap.currentIndices.push_back(i);
  }
  return remap;
}

PaintPopupController::PendingStopRemap PaintPopupController::moveStopRemap(std::size_t index,
                                                                           double offset) const {
  PendingStopRemap remap = identityStopRemap();
  if (index >= remap.currentIndices.size()) {
    return remap;
  }
  const std::size_t movedIndex = indexAfterMove(index, offset);
  for (std::size_t i = 0; i < remap.currentIndices.size(); ++i) {
    if (i == index) {
      remap.currentIndices[i] = movedIndex;
    } else if (index < i && movedIndex >= i) {
      --*remap.currentIndices[i];
    } else if (index > i && movedIndex <= i) {
      ++*remap.currentIndices[i];
    }
  }
  return remap;
}

PaintEditResult PaintPopupController::retainStopRemap(PaintEditResult result,
                                                      PendingStopRemap remap) {
  if (result == PaintEditResult::Applied) {
    pendingStopRemap_ = std::move(remap);
  }
  return result;
}

PaintEditResult PaintPopupController::reverse(EditorApp& app) {
  PendingStopRemap remap = identityStopRemap();
  for (std::optional<std::size_t>& index : remap.currentIndices) {
    if (index.has_value()) {
      *index = remap.currentStopCount - 1u - *index;
    }
  }
  const PaintEditResult result = editGradient([&] { return ReverseGradient(app, property_); });
  if (result == PaintEditResult::Applied && selectedStop_.has_value()) {
    selectedStop_ = description_.gradient->stops.size() - 1u - *selectedStop_;
  }
  return retainStopRemap(result, std::move(remap));
}

std::optional<double> PaintPopupController::linearAngleDegrees() const {
  if (!gradientEditable() || !description_.gradient->linearEndpoints.has_value()) {
    return std::nullopt;
  }
  const auto& [start, end] = *description_.gradient->linearEndpoints;
  const Vector2d direction = end - start;
  if (direction.lengthSquared() == 0.0) {
    return 0.0;
  }
  return std::atan2(direction.y, direction.x) * 180.0 / std::numbers::pi;
}

PaintEditResult PaintPopupController::setLinearAngle(EditorApp& app, double degrees) {
  if (!linearAngleDegrees().has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  const auto& [start, end] = *description_.gradient->linearEndpoints;
  const Vector2d middle = (start + end) * 0.5;
  const double halfLength = (end - start).length() * 0.5;
  const double radians = degrees * std::numbers::pi / 180.0;
  const Vector2d half(std::cos(radians) * halfLength, std::sin(radians) * halfLength);
  PendingStopRemap remap = identityStopRemap();
  return retainStopRemap(SetLinearGradientEndpoints(app, property_, middle - half, middle + half),
                         std::move(remap));
}

PaintEditResult PaintPopupController::setSpreadMethod(EditorApp& app,
                                                      svg::GradientSpreadMethod spreadMethod) {
  PendingStopRemap remap = identityStopRemap();
  return retainStopRemap(
      editGradient([&] { return SetGradientSpreadMethod(app, property_, spreadMethod); }),
      std::move(remap));
}

PaintEditResult PaintPopupController::setRadialFocalPoint(EditorApp& app,
                                                          std::optional<Vector2d> focal) {
  if (!gradientEditable() || !description_.gradient->radialGeometry.has_value()) {
    return PaintEditResult::InvalidRequest;
  }
  RadialGradientGeometry geometry = *description_.gradient->radialGeometry;
  geometry.focal = focal;
  PendingStopRemap remap = identityStopRemap();
  return retainStopRemap(SetRadialGradientGeometry(app, property_, geometry), std::move(remap));
}

PaintEditResult PaintPopupController::makeLocalCopy(EditorApp& app) {
  PendingStopRemap remap = identityStopRemap();
  return retainStopRemap(MakeLocalGradientCopy(app, property_), std::move(remap));
}

bool PaintPopupController::editDefinition(EditorApp& app) {
  const std::optional<svg::SVGElement> instance =
      FirstElementReadOnlyFor(description_.paint, PaintReadOnlyReason::UseDefinition);
  return instance.has_value() && app.enterUseEdit(*instance);
}

PaintEditResult PaintPopupController::applyDefaultPaint(EditorApp& app,
                                                        const std::function<void()>& flush) {
  const bool editsSelection = app.hasSelection() && app.hasDocument();
  // Queued edits are not applied yet, so the paint cannot be classified; the style is set directly.
  if (editsSelection && !app.document().hasPendingMutations() && SelectionPaintReadOnly(app)) {
    return PaintEditResult::ReadOnly;
  }
  app.setActiveFill("#ffffff");
  app.setActiveStroke("#000000");
  if (!editsSelection) {
    return PaintEditResult::NoChange;
  }
  app.beginUndoGesture("Default fill and stroke");
  for (const PaintProperty property : {PaintProperty::Fill, PaintProperty::Stroke}) {
    // Switching a gradient to solid paint first removes the gradient if this was its last user.
    if (SetPaintType(app, property, PaintKind::Solid) == PaintEditResult::Applied) {
      flush();
    }
  }
  const std::array<std::pair<std::string_view, std::string_view>, 2> defaults{
      {{"fill", "#ffffff"}, {"stroke", "#000000"}}};
  const bool queued = app.setStylePropertiesOnSelection(defaults);
  if (queued) {
    flush();
  }
  app.endUndoGesture();
  return queued ? PaintEditResult::Applied : PaintEditResult::NoChange;
}

}  // namespace donner::editor
