#include "donner/editor/ShapeTool.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <tuple>

#include "donner/base/Box.h"
#include "donner/base/FormatNumber.h"
#include "donner/base/Utils.h"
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
  reset();
  if (!editor.hasDocument()) {
    return;
  }
  pressed_ = true;
  startDocument_ = documentPoint;
  pointerDocument_ = documentPoint;
  modifiers_ = modifiers;
}

void ShapeTool::onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld) {
  if (buttonHeld) {
    onMouseDrag(editor, documentPoint, modifiers_);
  }
}

void ShapeTool::onMouseDrag(EditorApp& editor, const Vector2d& documentPoint,
                            const MouseModifiers& modifiers) {
  if (!pressed_) {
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

  if (!element_.has_value()) {
    const double dragPixels = (pointerDocument_ - startDocument_).length() * pixelsPerDocUnit;
    if (dragPixels < kMinimumDragPixels || !createElement(editor)) {
      return;
    }
  }
  writeGeometry(editor);
}

void ShapeTool::onMouseUp(EditorApp& editor, const Vector2d& documentPoint) {
  if (!pressed_) {
    return;
  }
  onMouseDrag(editor, documentPoint, modifiers_);
  if (element_.has_value() && sourceBefore_.has_value()) {
    editor.recordDocumentSourceUndoOnNextFlush(std::string(UndoLabel(kind_)), *element_,
                                               *sourceBefore_);
  }
  reset();
}

bool ShapeTool::finishDraft(EditorApp& editor) {
  if (!pressed_) {
    return false;
  }
  const bool created = element_.has_value();
  onMouseUp(editor, pointerDocument_);
  return created;
}

ToolKeyResult ShapeTool::onKeyDown(EditorApp& editor, ToolKey key) {
  if (!pressed_ || key != ToolKey::Escape) {
    return pressed_ ? ToolKeyResult::Handled : ToolKeyResult::Ignored;
  }
  if (!element_.has_value()) {
    reset();
    return ToolKeyResult::Handled;
  }
  refreshElement(editor);
  editor.clearSelection();
  editor.applyMutation(EditorCommand::DeleteElementCommand(*element_));
  reset();
  return ToolKeyResult::HandledWithMutation;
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
  if (!element_.has_value() || editor.selectedElements().size() != 1u ||
      editor.selectedElements().front().entity() != element_->entity()) {
    return nullptr;
  }
  return std::make_shared<const Path>(PathFor(currentGeometry()));
}

bool ShapeTool::createElement(EditorApp& editor) {
  const std::optional<InsertionTarget> target = editor.insertionTarget();
  if (!target.has_value()) {
    return false;
  }
  svg::SVGDocument& document = editor.document().document();
  if (document.hasSourceStore()) {
    sourceBefore_ = std::string(document.source());
  }
  editor.rememberSelectionPaint();
  parentFromDocument_ = target->documentFromParent.inverse();

  const Geometry geometry = currentGeometry();
  svg::SVGElement element = CreateElement(document, geometry.type);
  SetGeometryAttributes(element, geometry);
  element.setAttribute("style", PaintStyle(editor.activePaintStyle(),
                                           /*withFill=*/geometry.type != svg::ElementType::Line));
  editor.applyMutation(
      EditorCommand::InsertElementCommand(target->parent, element, target->referenceElement));
  editor.setSelection(element);
  element_ = element;
  insertParent_ = target->parent;
  insertReference_ = target->referenceElement;
  writtenGeometry_ = geometry;
  return true;
}

void ShapeTool::writeGeometry(EditorApp& editor) {
  const Geometry geometry = currentGeometry();
  if (geometry == writtenGeometry_) {
    return;
  }
  refreshElement(editor);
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
      // The insertion is still queued, so the element has no place in the tree yet: put the
      // replacement where the insertion was headed.
      parent = insertParent_;
      next = insertReference_;
    }
    svg::SVGElement replacement = CreateElement(editor.document().document(), geometry.type);
    SetGeometryAttributes(replacement, geometry);
    if (style.has_value()) {
      replacement.setAttribute("style", *style);
    }
    editor.applyMutation(EditorCommand::DeleteElementCommand(*element_));
    if (parent.has_value()) {
      editor.applyMutation(EditorCommand::InsertElementCommand(*parent, replacement, next));
    }
    editor.setSelection(replacement);
    element_ = replacement;
  } else {
    for (const auto& [name, value] : geometry.attributes) {
      editor.applyMutation(EditorCommand::SetAttributeCommand(
          *element_, name, donner::detail::FormatNumberForSVG(value)));
    }
  }
  writtenGeometry_ = geometry;
}

void ShapeTool::refreshElement(const EditorApp& editor) {
  // A source writeback reparse replaces the document after each flush, leaving the cached handle
  // naming an element of the previous document. The editor re-resolves the selection, which the
  // drag keeps on the shape.
  if (editor.selectedElements().size() != 1u) {
    return;
  }
  const svg::SVGElement& selected = editor.selectedElements().front();
  const bool sameType =
      selected.withReadAccess([&selected, this](svg::DocumentReadAccess&, EntityHandle) {
        return selected.tryType() == writtenGeometry_.type;
      });
  if (sameType) {
    element_ = selected;
  }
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
  element_.reset();
  writtenGeometry_ = Geometry{};
  parentFromDocument_ = Transform2d();
  sourceBefore_.reset();
  insertParent_.reset();
  insertReference_.reset();
}

}  // namespace donner::editor
