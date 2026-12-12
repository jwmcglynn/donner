#include "donner/editor/ShapeTool.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <tuple>

#include "donner/base/Box.h"
#include "donner/base/FormatNumber.h"
#include "donner/base/Utils.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGEllipseElement.h"
#include "donner/svg/SVGLineElement.h"
#include "donner/svg/SVGRectElement.h"

namespace donner::editor {

namespace {

/// `delta` with its shorter axis stretched to the longer one, keeping both signs.
Vector2d SquareDelta(const Vector2d& delta) {
  const double side = std::max(std::abs(delta.x), std::abs(delta.y));
  return Vector2d(std::copysign(side, delta.x), std::copysign(side, delta.y));
}

/// `delta` projected onto the nearest direction at a multiple of 45 degrees. Computed per octant
/// rather than with trigonometry so the result is exact: an axis keeps one component, and a
/// diagonal gives both components the mean magnitude.
Vector2d DeltaAt45DegreeStep(const Vector2d& delta) {
  const double ax = std::abs(delta.x);
  const double ay = std::abs(delta.y);
  // tan(22.5 degrees): below it the nearest direction is the axis, not the diagonal.
  const double kTanHalfStep = std::numbers::sqrt2 - 1.0;
  if (ay <= ax * kTanHalfStep) {
    return Vector2d(delta.x, 0.0);
  }
  if (ax <= ay * kTanHalfStep) {
    return Vector2d(0.0, delta.y);
  }
  const double mean = (ax + ay) * 0.5;
  return Vector2d(std::copysign(mean, delta.x), std::copysign(mean, delta.y));
}

/// The box a Rectangle or Ellipse drag fills, as a corner and a size so that a Shift drag's two
/// sides stay exactly equal (a box's corner difference can differ between axes by rounding).
struct DragBox {
  Vector2d topLeft;
  Vector2d size;
};

DragBox DragBoxFor(const Vector2d& start, const Vector2d& end, const MouseModifiers& modifiers) {
  const Vector2d delta = modifiers.shift ? SquareDelta(end - start) : end - start;
  const Vector2d extent(std::abs(delta.x), std::abs(delta.y));
  const Vector2d far = start + delta;
  const Vector2d near = modifiers.option ? start - delta : start;
  return DragBox{.topLeft = Vector2d(std::min(near.x, far.x), std::min(near.y, far.y)),
                 .size = modifiers.option ? extent * 2.0 : extent};
}

svg::SVGElement CreateElement(svg::SVGDocument& document, svg::ElementType type) {
  switch (type) {
    case svg::ElementType::Circle: return svg::SVGCircleElement::Create(document);
    case svg::ElementType::Ellipse: return svg::SVGEllipseElement::Create(document);
    case svg::ElementType::Line: return svg::SVGLineElement::Create(document);
    default: return svg::SVGRectElement::Create(document);
  }
}

/// Write \p geometry's attributes on \p element, which must already have its element type.
void SetGeometryAttributes(svg::SVGElement& element, const ShapeTool::Geometry& geometry) {
  for (const auto& [name, value] : geometry.attributes) {
    element.setAttribute(std::string_view(name), donner::detail::FormatNumberForSVG(value));
  }
}

/// Inline paint for a new element, in the form the pen writes: the active fill (unless the
/// element has no interior to fill), stroke and stroke width.
std::string PaintStyle(const ActivePaintStyle& paint, bool withFill) {
  std::string style = withFill ? "fill: " + paint.fill + "; " : std::string();
  return style + "stroke: " + paint.stroke +
         "; stroke-width: " + std::string(paint.strokeWidth.toRcString());
}

bool IsFinite(const Vector2d& point) {
  return std::isfinite(point.x) && std::isfinite(point.y);
}

bool IsFinite(const ShapeTool::Geometry& geometry) {
  return std::all_of(geometry.attributes.begin(), geometry.attributes.end(),
                     [](const std::pair<std::string, double>& attribute) {
                       return std::isfinite(attribute.second);
                     });
}

/// Whether \p geometry is finite and has extent: a rectangle or ellipse with area, a circle with a
/// radius, or a line with length.
bool IsDrawable(const ShapeTool::Geometry& geometry) {
  const auto& values = geometry.attributes;
  if (values.size() < 3 || !IsFinite(geometry)) {
    return false;
  }
  switch (geometry.type) {
    case svg::ElementType::Circle: return values[2].second > 0.0;
    case svg::ElementType::Line:
      return values.size() == 4 &&
             (values[0].second != values[2].second || values[1].second != values[3].second);
    default: return values.size() == 4 && values[2].second > 0.0 && values[3].second > 0.0;
  }
}

/// The place an element named \p name takes when inserted into \p parent before \p reference (or
/// last), for finding it again after a reparse before its own place can be read from the tree.
std::optional<AttributeWritebackTarget> InsertedChildPlace(
    const svg::SVGElement& parent, const std::optional<svg::SVGElement>& reference,
    const xml::XMLQualifiedName& name) {
  std::optional<AttributeWritebackTarget> place = captureAttributeWritebackTarget(parent);
  if (!place.has_value()) {
    return std::nullopt;
  }
  const std::size_t index =
      parent.withReadAccess([&parent, &reference](svg::DocumentReadAccess&, EntityHandle) {
        std::size_t count = 0;
        for (std::optional<svg::SVGElement> child = parent.firstChild();
             child.has_value() && child != reference; child = child->nextSibling()) {
          ++count;
        }
        return count;
      });
  place->elementPath.push_back(
      AttributeWritebackPathSegment{.elementChildIndex = index, .qualifiedName = name});
  place->elementId.reset();
  return place;
}

std::string_view UndoLabel(ShapeKind kind) {
  switch (kind) {
    case ShapeKind::Rectangle: return "Draw rectangle";
    case ShapeKind::Ellipse: return "Draw ellipse";
    case ShapeKind::Line: return "Draw line";
  }
  UTILS_UNREACHABLE();
}

}  // namespace

std::ostream& operator<<(std::ostream& os, ShapeKind kind) {
  switch (kind) {
    case ShapeKind::Rectangle: return os << "ShapeKind::Rectangle";
    case ShapeKind::Ellipse: return os << "ShapeKind::Ellipse";
    case ShapeKind::Line: return os << "ShapeKind::Line";
  }
  UTILS_UNREACHABLE();
}

ShapeTool::ShapeTool(ShapeKind kind) : kind_(kind) {}

ShapeTool::Geometry ShapeTool::GeometryFor(ShapeKind kind, const Vector2d& start,
                                           const Vector2d& end, const MouseModifiers& modifiers) {
  if (kind == ShapeKind::Line) {
    const Vector2d lineEnd = modifiers.shift ? start + DeltaAt45DegreeStep(end - start) : end;
    return Geometry{
        .type = svg::ElementType::Line,
        .attributes = {{"x1", start.x}, {"y1", start.y}, {"x2", lineEnd.x}, {"y2", lineEnd.y}}};
  }

  const DragBox box = DragBoxFor(start, end, modifiers);
  if (kind == ShapeKind::Rectangle) {
    return Geometry{.type = svg::ElementType::Rect,
                    .attributes = {{"x", box.topLeft.x},
                                   {"y", box.topLeft.y},
                                   {"width", box.size.x},
                                   {"height", box.size.y}}};
  }

  const Vector2d radius = box.size * 0.5;
  const Vector2d center = box.topLeft + radius;
  if (radius.x == radius.y) {
    return Geometry{.type = svg::ElementType::Circle,
                    .attributes = {{"cx", center.x}, {"cy", center.y}, {"r", radius.x}}};
  }
  return Geometry{
      .type = svg::ElementType::Ellipse,
      .attributes = {{"cx", center.x}, {"cy", center.y}, {"rx", radius.x}, {"ry", radius.y}}};
}

Path ShapeTool::PathFor(const Geometry& geometry) {
  std::array<double, 4> values{};
  for (std::size_t i = 0; i < geometry.attributes.size() && i < values.size(); ++i) {
    values[i] = geometry.attributes[i].second;
  }
  PathBuilder builder;
  switch (geometry.type) {
    case svg::ElementType::Line:
      builder.moveTo(Vector2d(values[0], values[1])).lineTo(Vector2d(values[2], values[3]));
      break;
    case svg::ElementType::Circle:
      builder.addCircle(Vector2d(values[0], values[1]), values[2]);
      break;
    case svg::ElementType::Ellipse:
      builder.addEllipse(Box2d(Vector2d(values[0] - values[2], values[1] - values[3]),
                               Vector2d(values[0] + values[2], values[1] + values[3])));
      break;
    default: builder.addRect(Box2d::FromXYWH(values[0], values[1], values[2], values[3])); break;
  }
  return builder.build();
}

void ShapeTool::onMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                            MouseModifiers modifiers) {
  // A press while a drag is still in progress (its release was missed) finishes that shape first.
  std::ignore = finishDraft(editor);
  reset();
  if (!editor.hasDocument() || !IsFinite(documentPoint) || !editor.insertionTarget().has_value()) {
    return;
  }
  pressed_ = true;
  startDocument_ = documentPoint;
  pointerDocument_ = documentPoint;
  modifiers_ = modifiers;
  for (const svg::SVGElement& selected : editor.selectedElements()) {
    if (std::optional<AttributeWritebackTarget> place = captureAttributeWritebackTarget(selected)) {
      selectionBefore_.push_back(std::move(*place));
    }
  }
}

void ShapeTool::onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld) {
  if (buttonHeld) {
    onMouseDrag(editor, documentPoint, modifiers_);
  }
}

void ShapeTool::onMouseDrag(EditorApp& editor, const Vector2d& documentPoint,
                            const MouseModifiers& modifiers) {
  if (!pressed_ || releasePending_ || !IsFinite(documentPoint)) {
    return;
  }
  if (modifiers.space) {
    startDocument_ += documentPoint - pointerDocument_;
  }
  pointerDocument_ = documentPoint;
  // Hit-test scale comes from the press; the per-frame modifiers carry the keys.
  const double pixelsPerDocUnit = modifiers_.pixelsPerDocUnit;
  modifiers_ = modifiers;
  modifiers_.pixelsPerDocUnit = pixelsPerDocUnit;
  std::ignore = applyDrag(editor, /*mayBlock=*/false);
}

void ShapeTool::onMouseUp(EditorApp& editor, const Vector2d& documentPoint) {
  if (!pressed_) {
    return;
  }
  if (!releasePending_ && IsFinite(documentPoint)) {
    if (modifiers_.space) {
      startDocument_ += documentPoint - pointerDocument_;
    }
    pointerDocument_ = documentPoint;
  }
  releasePending_ = true;
  completeRelease(editor, /*mayBlock=*/false);
}

bool ShapeTool::finishDraft(EditorApp& editor) {
  if (!pressed_) {
    return false;
  }
  const bool created = element_.has_value();
  releasePending_ = true;
  completeRelease(editor, /*mayBlock=*/true);
  return created;
}

ToolKeyResult ShapeTool::onKeyDown(EditorApp& editor, ToolKey key) {
  if (!pressed_ || key != ToolKey::Escape) {
    return pressed_ ? ToolKeyResult::Handled : ToolKeyResult::Ignored;
  }
  const bool created = element_.has_value();
  if (created) {
    removeShape(editor);
  }
  reset();
  return created ? ToolKeyResult::HandledWithMutation : ToolKeyResult::Handled;
}

void ShapeTool::cancel() {
  reset();
}

std::optional<EditorCursor> ShapeTool::hoverCursor(const EditorApp& editor,
                                                   const Vector2d& documentPoint,
                                                   const MouseModifiers& modifiers) const {
  (void)editor;
  (void)documentPoint;
  (void)modifiers;
  return EditorCursor::Crosshair;
}

std::shared_ptr<const Path> ShapeTool::livePreviewGeometry(const EditorApp& editor) const {
  if (!element_.has_value() || editor.selectedElements().size() != 1u) {
    return nullptr;
  }
  // In the element's own document the handle identifies it; after a reparse, the selection must
  // be the drawn element by place, type and geometry.
  const svg::SVGElement& selected = editor.selectedElements().front();
  const bool drawn = editor.document().documentGeneration() == generation_
                         ? selected == *element_
                         : isDrawnElement(selected);
  return drawn ? std::make_shared<const Path>(PathFor(currentGeometry())) : nullptr;
}

bool ShapeTool::applyDrag(EditorApp& editor, bool mayBlock) {
  // Hold write access for the whole frame, or skip the frame while the renderer holds the
  // document. A blocking caller takes access per call instead.
  const std::optional<svg::DocumentWriteAccess> access =
      mayBlock ? std::nullopt : editor.document().document().tryWriteAccess();
  if (!mayBlock && !access.has_value()) {
    return false;
  }
  if (!element_.has_value()) {
    const double dragPixels =
        (pointerDocument_ - startDocument_).length() * modifiers_.pixelsPerDocUnit;
    if (!(dragPixels >= kMinimumDragPixels) || !createElement(editor)) {
      return true;
    }
  }
  writeGeometry(editor);
  return true;
}

void ShapeTool::completeRelease(EditorApp& editor, bool mayBlock) {
  if (!applyDrag(editor, mayBlock)) {
    return;
  }
  if (element_.has_value()) {
    if (!IsDrawable(writtenGeometry_)) {
      removeShape(editor);
    } else if (sourceBefore_.has_value() && refreshElement(editor)) {
      editor.recordDocumentSourceUndoOnNextFlush(std::string(UndoLabel(kind_)), *element_,
                                                 *sourceBefore_);
    }
  }
  reset();
}

bool ShapeTool::createElement(EditorApp& editor) {
  const std::optional<InsertionTarget> target = editor.insertionTarget();
  if (!target.has_value()) {
    return false;
  }
  parentFromDocument_ = target->documentFromParent.inverse();
  const Geometry geometry = currentGeometry();
  if (!IsDrawable(geometry)) {
    parentFromDocument_ = Transform2d();
    return false;
  }
  svg::SVGDocument& document = editor.document().document();
  if (document.hasSourceStore()) {
    sourceBefore_ = std::string(document.source());
  }
  editor.rememberSelectionPaint();

  svg::SVGElement element = CreateElement(document, geometry.type);
  SetGeometryAttributes(element, geometry);
  element.setAttribute("style", PaintStyle(editor.activePaintStyle(),
                                           /*withFill=*/geometry.type != svg::ElementType::Line));
  place_ = InsertedChildPlace(target->parent, target->referenceElement, element.tagName());
  editor.applyMutation(
      EditorCommand::InsertElementCommand(target->parent, element, target->referenceElement));
  editor.setSelection(element);
  element_ = element;
  generation_ = editor.document().documentGeneration();
  insertionFlushed_ = false;
  insertParent_ = target->parent;
  insertReference_ = target->referenceElement;
  writtenGeometry_ = geometry;
  return true;
}

void ShapeTool::writeGeometry(EditorApp& editor) {
  const Geometry geometry = currentGeometry();
  if (geometry == writtenGeometry_ || !IsFinite(geometry)) {
    return;
  }
  if (!refreshElement(editor)) {
    // The shape is gone, so the drag has nothing left to draw.
    reset();
    return;
  }
  if (geometry.type != writtenGeometry_.type) {
    // A circle and an ellipse are different elements: swap in the other one at the same place,
    // keeping its paint.
    const svg::SVGElement current = *element_;
    auto [parent, next, style] =
        current.withReadAccess([&current](svg::DocumentReadAccess&, EntityHandle) {
          return std::tuple(current.parentElement(), current.nextSibling(),
                            current.getAttribute("style"));
        });
    if (!parent.has_value()) {
      // The insertion is still queued (refreshElement found it so), so the element has no place in
      // the tree yet: put the replacement where the insertion was headed.
      parent = insertParent_;
      next = insertReference_;
    }
    svg::SVGElement replacement = CreateElement(editor.document().document(), geometry.type);
    SetGeometryAttributes(replacement, geometry);
    if (style.has_value()) {
      replacement.setAttribute("style", *style);
    }
    editor.applyMutation(EditorCommand::DeleteElementCommand(*element_));
    editor.applyMutation(EditorCommand::InsertElementCommand(*parent, replacement, next));
    editor.setSelection(replacement);
    element_ = replacement;
    insertionFlushed_ = false;
    if (place_.has_value()) {
      place_->elementPath.back().qualifiedName = replacement.tagName();
    }
  } else {
    for (const auto& [name, value] : geometry.attributes) {
      editor.applyMutation(EditorCommand::SetAttributeCommand(
          *element_, name, donner::detail::FormatNumberForSVG(value)));
    }
  }
  writtenGeometry_ = geometry;
}

void ShapeTool::removeShape(EditorApp& editor) {
  if (!refreshElement(editor)) {
    return;
  }
  editor.clearSelection();
  editor.applyMutation(EditorCommand::DeleteElementCommand(*element_));
  // Resolved after the removal applies, when the tree is back to its shape before the drag.
  editor.restoreSelectionAfterNextDocumentReplace(selectionBefore_);
}

bool ShapeTool::refreshElement(EditorApp& editor) {
  if (!element_.has_value()) {
    return false;
  }
  const std::uint64_t generation = editor.document().documentGeneration();
  if (generation == generation_) {
    const svg::SVGElement current = *element_;
    const bool inTree = current.withReadAccess([&current](svg::DocumentReadAccess&, EntityHandle) {
      return current.parentElement().has_value();
    });
    if (inTree) {
      if (!insertionFlushed_) {
        insertionFlushed_ = true;
        if (std::optional<AttributeWritebackTarget> place =
                captureAttributeWritebackTarget(current)) {
          place_ = std::move(place);
        }
      }
      return true;
    }
    // Out of the tree: still on its way in while the insertion is queued, otherwise removed.
    return !insertionFlushed_ && editor.document().hasPendingMutations();
  }

  // A reparse replaced the document, and the cached handle names an element of the previous one.
  // Find the element again by its own place, never through the selection.
  if (!place_.has_value()) {
    return false;
  }
  const std::optional<svg::SVGElement> found =
      resolveAttributeWritebackTarget(editor.document().document(), *place_);
  if (!found.has_value() || !isDrawnElement(*found)) {
    return false;
  }
  element_ = *found;
  generation_ = generation;
  insertionFlushed_ = true;
  return true;
}

bool ShapeTool::isDrawnElement(const svg::SVGElement& candidate) const {
  if (!place_.has_value()) {
    return false;
  }
  const bool sameShape =
      candidate.withReadAccess([&candidate, this](svg::DocumentReadAccess&, EntityHandle) {
        if (candidate.tryType() != writtenGeometry_.type) {
          return false;
        }
        return std::all_of(writtenGeometry_.attributes.begin(), writtenGeometry_.attributes.end(),
                           [&candidate](const std::pair<std::string, double>& attribute) {
                             const std::optional<RcString> value =
                                 candidate.getAttribute(std::string_view(attribute.first));
                             return value.has_value() &&
                                    value->str() ==
                                        donner::detail::FormatNumberForSVG(attribute.second);
                           });
      });
  if (!sameShape) {
    return false;
  }
  const std::optional<AttributeWritebackTarget> place = captureAttributeWritebackTarget(candidate);
  return place.has_value() && place->elementPath == place_->elementPath;
}

ShapeTool::Geometry ShapeTool::currentGeometry() const {
  Vector2d pointer = pointerDocument_;
  MouseModifiers modifiers = modifiers_;
  if (kind_ == ShapeKind::Line && modifiers.shift) {
    // Constrain the line on screen, in document space, before mapping it into a parent user space
    // that may be rotated.
    pointer = startDocument_ + DeltaAt45DegreeStep(pointerDocument_ - startDocument_);
    modifiers.shift = false;
  }
  return GeometryFor(kind_, parentFromDocument_.transformPosition(startDocument_),
                     parentFromDocument_.transformPosition(pointer), modifiers);
}

void ShapeTool::reset() {
  pressed_ = false;
  releasePending_ = false;
  element_.reset();
  writtenGeometry_ = Geometry{};
  parentFromDocument_ = Transform2d();
  sourceBefore_.reset();
  insertParent_.reset();
  insertReference_.reset();
  place_.reset();
  generation_ = 0;
  insertionFlushed_ = false;
  selectionBefore_.clear();
}

}  // namespace donner::editor
