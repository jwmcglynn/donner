#include "donner/editor/EditorApp.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/FormatNumber.h"
#include "donner/base/PathOps.h"
#include "donner/base/StringUtils.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/base/xml/XMLEscape.h"
#include "donner/css/CSS.h"
#include "donner/css/Declaration.h"
#include "donner/css/Serialize.h"
#include "donner/css/parser/details/Tokenizer.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/LockState.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/editor/TextPatch.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/SVGAnimationQuery.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/core/Stroke.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {

namespace {

std::string EscapedPaintReference(std::string_view href) {
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string result = "url(";
  for (const unsigned char character : href) {
    if (character <= 0x20 || character == 0x7f) {
      result.push_back('\\');
      result.push_back(kHex[character >> 4]);
      result.push_back(kHex[character & 0xf]);
      result.push_back(' ');
    } else {
      if (character == '"' || character == '\'' || character == '(' || character == ')' ||
          character == '\\') {
        result.push_back('\\');
      }
      result.push_back(static_cast<char>(character));
    }
  }
  result.push_back(')');
  return result;
}

std::string AuthoringPaintValue(const svg::PaintServer& paint, const css::RGBA& currentColor) {
  if (paint.is<svg::PaintServer::None>()) {
    return "none";
  }
  if (paint.is<svg::PaintServer::Solid>()) {
    return paint.get<svg::PaintServer::Solid>().color.resolve(currentColor, 1.0f).toHexString();
  }
  if (paint.is<svg::PaintServer::ContextFill>()) {
    return "context-fill";
  }
  if (paint.is<svg::PaintServer::ContextStroke>()) {
    return "context-stroke";
  }
  const auto& reference = paint.get<svg::PaintServer::ElementReference>();
  std::string result = EscapedPaintReference(reference.reference.href);
  if (reference.fallback.has_value()) {
    result += " " + reference.fallback->resolve(currentColor, 1.0f).toHexString();
  }
  return result;
}

/// AABB-vs-AABB intersection test. Returns true if the two boxes
/// overlap by any non-zero amount, including edge-touching contact.
/// Used by `hitTestRect` to decide which elements a marquee covers.
bool BoxesIntersect(const Box2d& a, const Box2d& b) {
  return a.topLeft.x <= b.bottomRight.x && a.bottomRight.x >= b.topLeft.x &&
         a.topLeft.y <= b.bottomRight.y && a.bottomRight.y >= b.topLeft.y;
}

Path RectPath(const Box2d& box) {
  return PathBuilder()
      .moveTo(box.topLeft)
      .lineTo(Vector2d(box.bottomRight.x, box.topLeft.y))
      .lineTo(box.bottomRight)
      .lineTo(Vector2d(box.topLeft.x, box.bottomRight.y))
      .closePath()
      .build();
}

std::array<Vector2d, 4> BoxCorners(const Box2d& box) {
  return {
      box.topLeft,
      Vector2d(box.bottomRight.x, box.topLeft.y),
      box.bottomRight,
      Vector2d(box.topLeft.x, box.bottomRight.y),
  };
}

LineCap ToLineCap(svg::StrokeLinecap cap) {
  switch (cap) {
    case svg::StrokeLinecap::Butt: return LineCap::Butt;
    case svg::StrokeLinecap::Round: return LineCap::Round;
    case svg::StrokeLinecap::Square: return LineCap::Square;
  }
  return LineCap::Butt;
}

LineJoin ToLineJoin(svg::StrokeLinejoin join) {
  switch (join) {
    case svg::StrokeLinejoin::Miter: return LineJoin::Miter;
    case svg::StrokeLinejoin::MiterClip: return LineJoin::MiterClip;
    case svg::StrokeLinejoin::Round: return LineJoin::Round;
    case svg::StrokeLinejoin::Bevel: return LineJoin::Bevel;
    case svg::StrokeLinejoin::Arcs: return LineJoin::Miter;
  }
  return LineJoin::Miter;
}

bool PathEndpointIntersectsRect(const Path& path, const Transform2d& documentFromPath,
                                const Box2d& documentRect) {
  bool intersects = false;
  path.forEach([&](Path::Verb /*verb*/, std::span<const Vector2d> points) {
    if (points.empty()) {
      return;
    }

    if (documentRect.contains(documentFromPath.transformPosition(points.back()))) {
      intersects = true;
    }
  });
  return intersects;
}

int CountRectCornersInsidePath(const Path& path, FillRule fillRule,
                               const Transform2d& documentFromPath, const Box2d& documentRect) {
  if (std::abs(documentFromPath.determinant()) < 1e-12) {
    return 0;
  }

  const Transform2d pathFromDocument = documentFromPath.inverse();
  int insideCount = 0;
  for (const Vector2d& corner : BoxCorners(documentRect)) {
    if (path.isInside(pathFromDocument.transformPosition(corner), fillRule)) {
      ++insideCount;
    }
  }
  return insideCount;
}

bool FilledPathIntersectsRect(const Path& path, FillRule fillRule,
                              const Transform2d& documentFromPath, const Box2d& documentRect) {
  if (PathEndpointIntersectsRect(path, documentFromPath, documentRect)) {
    return true;
  }

  const int insideCornerCount =
      CountRectCornersInsidePath(path, fillRule, documentFromPath, documentRect);
  if (insideCornerCount == 4) {
    // The marquee is fully inside this filled shape. Do not select large containing geometry
    // (backgrounds/glows) unless its own boundary or vertices enter the marquee.
    return false;
  }
  if (insideCornerCount > 0) {
    return true;
  }

  const std::array<PathBooleanInput, 2> inputs = {
      PathBooleanInput{
          .path = path,
          .fillRule = fillRule,
          .outputFromPath = documentFromPath,
      },
      PathBooleanInput{
          .path = RectPath(documentRect),
          .fillRule = FillRule::NonZero,
          .outputFromPath = Transform2d(),
      },
  };
  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Intersect, inputs);
  return result.status == PathBooleanStatus::Ok;
}

bool IsElementOrDescendant(const svg::SVGElement& ancestor, const svg::SVGElement& element) {
  for (std::optional<svg::SVGElement> current = element; current.has_value();
       current = current->parentElement()) {
    if (*current == ancestor) {
      return true;
    }
  }
  return false;
}

bool IsStructuralMoveContainer(const svg::SVGElement& element) {
  const std::string tagName(element.tagName().name);
  constexpr std::array<std::string_view, 10> kContainerTags = {
      "svg", "g", "defs", "symbol", "a", "marker", "mask", "pattern", "clipPath", "switch",
  };
  return std::find(kContainerTags.begin(), kContainerTags.end(), tagName) != kContainerTags.end();
}

bool GeometryIntersectsRect(const svg::SVGGeometryElement& geometry, const Box2d& documentRect) {
  std::optional<Box2d> bounds = geometry.worldBounds();
  if (!bounds.has_value()) {
    return false;
  }

  const auto style = geometry.getComputedStyle();
  const double strokeWidth = style.strokeWidth.get().value().value;
  const bool hasStroke =
      strokeWidth > 0.0 && !style.stroke.get().value().is<svg::PaintServer::None>();
  const Box2d interactionBounds =
      hasStroke ? bounds->inflatedBy(strokeWidth * style.strokeMiterlimit.get().value()) : *bounds;
  if (!BoxesIntersect(interactionBounds, documentRect)) {
    return false;
  }

  std::optional<Path> spline = geometry.computedSpline();
  if (!spline.has_value() || spline->empty()) {
    return false;
  }

  const Transform2d documentFromGeometry = geometry.elementFromWorld();
  if (!style.fill.get().value().is<svg::PaintServer::None>() &&
      FilledPathIntersectsRect(*spline, style.fillRule.get().value(), documentFromGeometry,
                               documentRect)) {
    return true;
  }

  if (hasStroke) {
    StrokeStyle strokeStyle;
    strokeStyle.width = strokeWidth;
    strokeStyle.cap = ToLineCap(style.strokeLinecap.get().value());
    strokeStyle.join = ToLineJoin(style.strokeLinejoin.get().value());
    strokeStyle.miterLimit = style.strokeMiterlimit.get().value();
    // Hit testing is a document-space predicate: the result is intersected
    // against a document-space rect and never rasterized, so the flattening
    // tolerance belongs in path-local units and must not follow the view zoom
    // (that would make marquee hits depend on the zoom level).
    const Path strokePath = spline->strokeToFill(strokeStyle, Path::kLocalFlattenTolerance);
    return FilledPathIntersectsRect(strokePath, FillRule::NonZero, documentFromGeometry,
                                    documentRect);
  }

  return false;
}

/// Depth-first walk of the SVG tree rooted at `node`, invoking
/// `visit(geometry)` on every `SVGGeometryElement` encountered. Used
/// by `hitTestRect` so marquee selection lives entirely on top of
/// the public DOM API - no ECS reach-through.
template <typename Visitor>
void ForEachGeometryElement(const svg::SVGElement& node, Visitor& visit) {
  if (node.isa<svg::SVGGeometryElement>()) {
    visit(node.cast<svg::SVGGeometryElement>());
  }
  for (auto child = node.firstChild(); child.has_value(); child = child->nextSibling()) {
    ForEachGeometryElement(*child, visit);
  }
}

/// Depth-first SVG tree walk in paint order, including non-geometry containers.
template <typename Visitor>
void ForEachElement(const svg::SVGElement& node, Visitor& visit) {
  visit(node);
  for (auto child = node.firstChild(); child.has_value(); child = child->nextSibling()) {
    ForEachElement(*child, visit);
  }
}

/// Whether the laid-out ink bounds of text root @p text intersect
/// @p documentRect. The local ink box is transformed to document space and
/// tested conservatively as an axis-aligned box, matching the pointer
/// contract for selecting text (any point inside the glyph extents hits).
bool TextIntersectsRect(const svg::SVGTextElement& text, const Box2d& documentRect) {
  const Box2d inkLocal = text.inkBoundingBox();
  if (inkLocal.isEmpty()) {
    return false;
  }
  const Transform2d documentFromText = text.elementFromWorld();
  Box2d inkDoc(documentFromText.transformPosition(inkLocal.topLeft),
               documentFromText.transformPosition(inkLocal.topLeft));
  for (const Vector2d& corner : BoxCorners(inkLocal)) {
    inkDoc.addPoint(documentFromText.transformPosition(corner));
  }
  return BoxesIntersect(inkDoc, documentRect);
}

bool ImageIntersectsRect(const svg::SVGImageElement& image, const Box2d& documentRect) {
  const std::optional<Box2d> localBounds = ImageLocalFrameBounds(image);
  if (!localBounds.has_value() || localBounds->isEmpty()) {
    return false;
  }
  const Transform2d documentFromImage = image.elementFromWorld();
  if (!BoxesIntersect(documentFromImage.transformBox(*localBounds), documentRect)) {
    return false;
  }
  return FilledPathIntersectsRect(RectPath(*localBounds), FillRule::NonZero, documentFromImage,
                                  documentRect);
}

bool IsNonRenderedContainer(svg::ElementType type) {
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

/// Depth-first walk of the SVG tree rooted at `node`, invoking
/// `visit(element)` on every selectable leaf: geometry elements, `<text>`
/// roots (tspans select through their text root), and `<image>` elements.
/// Shared by `hitTestRect` and `selectableElements` so marquee selection
/// and "Select All" agree.
template <typename Visitor>
void ForEachSelectableElement(const svg::SVGElement& node, Visitor& visit) {
  if (IsNonRenderedContainer(node.type())) {
    return;
  }
  if (node.isa<svg::SVGGeometryElement>() || node.isa<svg::SVGTextElement>() ||
      node.isa<svg::SVGImageElement>()) {
    visit(node.cast<svg::SVGGraphicsElement>());
  }
  for (auto child = node.firstChild(); child.has_value(); child = child->nextSibling()) {
    ForEachSelectableElement(*child, visit);
  }
}

std::optional<std::string> MergeStyleProperty(std::string_view existingStyle,
                                              std::string_view propertyName,
                                              std::string_view propertyValue) {
  const std::string update = std::string(propertyName) + ": " + std::string(propertyValue);
  std::vector<css::Declaration> updateDeclarations = css::CSS::ParseStyleAttribute(update);
  if (updateDeclarations.empty()) {
    return std::nullopt;
  }

  const std::vector<css::Declaration> existingDeclarations =
      css::CSS::ParseStyleAttribute(existingStyle);
  return css::mergeStyleDeclarations(existingDeclarations, updateDeclarations);
}

struct PathOperationSelection {
  std::vector<PathBooleanInput> inputs;
};

struct CompoundPathSplit {
  std::vector<Path> components;
};

std::vector<svg::SVGElement> SortSelectionByPaintOrder(const svg::SVGDocument& document,
                                                       std::span<const svg::SVGElement> selection) {
  std::vector<svg::SVGElement> result;
  result.reserve(selection.size());

  auto visit = [&](const svg::SVGElement& element) {
    if (std::find(selection.begin(), selection.end(), element) != selection.end()) {
      result.push_back(element);
    }
  };
  ForEachElement(document.svgElement(), visit);
  return result;
}

PathOperationSelection CollectPathOperationSelection(std::span<const svg::SVGElement> selection) {
  PathOperationSelection result;
  result.inputs.reserve(selection.size());

  for (const svg::SVGElement& element : selection) {
    if (!element.isa<svg::SVGGeometryElement>()) {
      continue;
    }

    const svg::SVGGeometryElement geometry = element.cast<svg::SVGGeometryElement>();
    std::optional<Path> spline = geometry.computedSpline();
    if (!spline.has_value() || spline->empty()) {
      continue;
    }

    const Transform2d documentFromElement = geometry.elementFromWorld();
    result.inputs.push_back(PathBooleanInput{
        .path = std::move(*spline),
        .fillRule = geometry.getComputedStyle().fillRule.get().value(),
        .outputFromPath = documentFromElement,
    });
  }

  return result;
}

PathBooleanOp BooleanOpForEditorOperation(PathOperationKind operation) {
  switch (operation) {
    case PathOperationKind::Union: return PathBooleanOp::Union;
    case PathOperationKind::Intersect: return PathBooleanOp::Intersect;
    case PathOperationKind::SubtractFront: return PathBooleanOp::Difference;
    case PathOperationKind::SubtractBack: return PathBooleanOp::Difference;
    case PathOperationKind::Exclude: return PathBooleanOp::Xor;
  }
  return PathBooleanOp::Union;
}

PathBooleanOptions EditorPathBooleanOptions() {
  return PathBooleanOptions{
      .geometricTolerance = 1e-3,
      .maxCurveCount = 20000,
      .maxIntersections = 20000,
      .maxOutputCommands = 8192,
  };
}

std::vector<PathBooleanInput> InputsForEditorOperation(PathOperationKind operation,
                                                       const PathOperationSelection& selection) {
  if (operation != PathOperationKind::SubtractBack || selection.inputs.empty()) {
    return selection.inputs;
  }

  std::vector<PathBooleanInput> inputs;
  inputs.reserve(selection.inputs.size());
  inputs.push_back(selection.inputs.back());
  inputs.insert(inputs.end(), selection.inputs.begin(), selection.inputs.end() - 1);
  return inputs;
}

Path CombineBooleanPaths(std::span<const Path> paths) {
  PathBuilder builder;
  for (const Path& path : paths) {
    builder.addPath(path);
  }
  return builder.build();
}

Path TransformPath(const Path& path, const Transform2d& outputFromPath) {
  PathBuilder builder;
  const std::span<const Vector2d> points = path.points();
  for (const Path::Command& command : path.commands()) {
    switch (command.verb) {
      case Path::Verb::MoveTo:
        builder.moveTo(outputFromPath.transformPosition(points[command.pointIndex]));
        break;
      case Path::Verb::LineTo:
        builder.lineTo(outputFromPath.transformPosition(points[command.pointIndex]));
        break;
      case Path::Verb::QuadTo:
        builder.quadTo(outputFromPath.transformPosition(points[command.pointIndex]),
                       outputFromPath.transformPosition(points[command.pointIndex + 1]));
        break;
      case Path::Verb::CurveTo:
        builder.curveTo(outputFromPath.transformPosition(points[command.pointIndex]),
                        outputFromPath.transformPosition(points[command.pointIndex + 1]),
                        outputFromPath.transformPosition(points[command.pointIndex + 2]));
        break;
      case Path::Verb::ClosePath: builder.closePath(); break;
    }
  }
  return builder.build();
}

svg::SVGElement BaseElementForPathOperation(PathOperationKind operation,
                                            std::span<const svg::SVGElement> selection) {
  switch (operation) {
    case PathOperationKind::SubtractFront: return selection.front();
    case PathOperationKind::Union:
    case PathOperationKind::Intersect:
    case PathOperationKind::SubtractBack:
    case PathOperationKind::Exclude: return selection.back();
  }
  return selection.front();
}

std::optional<Box2d> InputUnionBounds(const PathOperationSelection& selection) {
  std::optional<Box2d> bounds;
  for (const PathBooleanInput& input : selection.inputs) {
    const Box2d inputBounds = input.path.transformedBounds(input.outputFromPath);
    if (bounds.has_value()) {
      bounds->addBox(inputBounds);
    } else {
      bounds = inputBounds;
    }
  }
  return bounds;
}

std::optional<Box2d> InputIntersectionBounds(const PathOperationSelection& selection) {
  std::optional<Box2d> bounds;
  for (const PathBooleanInput& input : selection.inputs) {
    const Box2d inputBounds = input.path.transformedBounds(input.outputFromPath);
    if (!bounds.has_value()) {
      bounds = inputBounds;
      continue;
    }

    bounds->topLeft.x = std::max(bounds->topLeft.x, inputBounds.topLeft.x);
    bounds->topLeft.y = std::max(bounds->topLeft.y, inputBounds.topLeft.y);
    bounds->bottomRight.x = std::min(bounds->bottomRight.x, inputBounds.bottomRight.x);
    bounds->bottomRight.y = std::min(bounds->bottomRight.y, inputBounds.bottomRight.y);
    if (bounds->width() <= 0.0 || bounds->height() <= 0.0) {
      return std::nullopt;
    }
  }
  return bounds;
}

bool BoxContainsBox(const Box2d& outer, const Box2d& inner, double tolerance) {
  return inner.topLeft.x >= outer.topLeft.x - tolerance &&
         inner.topLeft.y >= outer.topLeft.y - tolerance &&
         inner.bottomRight.x <= outer.bottomRight.x + tolerance &&
         inner.bottomRight.y <= outer.bottomRight.y + tolerance;
}

bool IsCopiedUnbundleAttribute(const xml::XMLQualifiedNameRef& name) {
  return name != xml::XMLQualifiedNameRef("d") && name != xml::XMLQualifiedNameRef("id");
}

std::vector<xml::XMLQualifiedName> CopiedAttributeNames(const svg::SVGElement& source) {
  std::vector<xml::XMLQualifiedName> result;
  source.withReadAccess([&source, &result](const svg::DocumentReadAccess&, EntityHandle) {
    const SmallVector<xml::XMLQualifiedNameRef, 10> names = source.attributes();
    result.reserve(names.size());
    for (const xml::XMLQualifiedNameRef& name : names) {
      if (!IsCopiedUnbundleAttribute(name)) {
        continue;
      }
      result.emplace_back(RcString(name.namespacePrefix), RcString(name.name));
    }
  });
  return result;
}

void CopyUnbundleAttributes(const svg::SVGElement& source, svg::SVGPathElement& target) {
  for (const xml::XMLQualifiedName& name : CopiedAttributeNames(source)) {
    const xml::XMLQualifiedNameRef nameRef(name);
    std::optional<RcString> value = source.getAttribute(nameRef);
    if (value.has_value()) {
      target.setAttribute(nameRef, std::string_view(*value));
    }
  }
}

void AppendCommandToBuilder(PathBuilder& builder, Path::Verb verb,
                            std::span<const Vector2d> points) {
  switch (verb) {
    case Path::Verb::MoveTo: builder.moveTo(points[0]); break;
    case Path::Verb::LineTo: builder.lineTo(points[0]); break;
    case Path::Verb::QuadTo: builder.quadTo(points[0], points[1]); break;
    case Path::Verb::CurveTo: builder.curveTo(points[0], points[1], points[2]); break;
    case Path::Verb::ClosePath: builder.closePath(); break;
  }
}

std::vector<Path> ExtractCompoundPathContours(const Path& path) {
  std::vector<Path> contours;
  PathBuilder builder;
  bool activeContour = false;
  bool contourHasSegment = false;

  const auto flushContour = [&]() {
    if (!activeContour || !contourHasSegment) {
      builder = PathBuilder();
      activeContour = false;
      contourHasSegment = false;
      return;
    }

    contours.push_back(builder.build());
    activeContour = false;
    contourHasSegment = false;
  };

  path.forEach([&](Path::Verb verb, std::span<const Vector2d> points) {
    if (verb == Path::Verb::MoveTo) {
      flushContour();
      builder.moveTo(points[0]);
      activeContour = true;
      return;
    }

    if (!activeContour) {
      return;
    }

    AppendCommandToBuilder(builder, verb, points);
    if (verb != Path::Verb::ClosePath) {
      contourHasSegment = true;
    }
  });
  flushContour();

  return contours;
}

CompoundPathSplit SplitCompoundPathIntoContours(const Path& path) {
  return CompoundPathSplit{
      .components = ExtractCompoundPathContours(path),
  };
}

std::optional<svg::SVGElement> ResolveCompoundPathUnbundleTarget(
    const EditorApp& app, std::optional<svg::SVGElement> target) {
  if (target.has_value()) {
    return target;
  }

  if (app.selectedElements().size() == 1u) {
    return app.selectedElements().front();
  }

  return std::nullopt;
}

bool PathOperationResultFitsInputBounds(const Path& result,
                                        const PathOperationSelection& selection) {
  const std::optional<Box2d> inputBounds = InputUnionBounds(selection);
  if (!inputBounds.has_value()) {
    return false;
  }
  constexpr double kResultBoundsTolerance = 0.5;
  return BoxContainsBox(*inputBounds, result.bounds(), kResultBoundsTolerance);
}

void CopyPathOperationStyle(const svg::SVGElement& source, svg::SVGPathElement& target) {
  constexpr std::array<const char*, 8> kCopiedAttributes = {
      "class",        "fill",           "fill-opacity", "stroke",
      "stroke-width", "stroke-opacity", "opacity",      "fill-rule",
  };

  for (const char* name : kCopiedAttributes) {
    if (std::optional<RcString> value = source.getAttribute(name); value.has_value()) {
      target.setAttribute(name, std::string_view(*value));
    }
  }
}

std::vector<AttributeWritebackTarget> CaptureSelectionTargets(
    std::span<const svg::SVGElement> selection) {
  std::vector<AttributeWritebackTarget> targets;
  targets.reserve(selection.size());
  for (const svg::SVGElement& element : selection) {
    if (std::optional<AttributeWritebackTarget> target = captureAttributeWritebackTarget(element);
        target.has_value()) {
      targets.push_back(std::move(*target));
    }
  }
  return targets;
}

// Rehydrate a snapshot's target element against the live document.
//
// - If the snapshot never captured a `writebackTarget` (the element had no
//   XML node backing at capture time), there is nothing to rehydrate against;
//   trust the originally captured element - this is the common case for
//   snapshots that never survive a reparse.
// - If a `writebackTarget` was captured but the document has since been
//   reparsed (or is momentarily absent) such that the target no longer
//   resolves, return `std::nullopt` rather than silently falling back to the
//   pre-reparse `snapshot.element`. That handle may still be a technically
//   live reference into an orphaned pre-reparse document (kept alive only by
//   this snapshot's own reference), so applying a mutation - or worse,
//   computing a fresh writeback target - against it risks writing a
//   correctly-shaped but wrongly-targeted patch into the live source text.
std::optional<svg::SVGElement> ResolveSnapshotElement(AsyncSVGDocument& document,
                                                      const UndoSnapshot& snapshot) {
  if (!snapshot.writebackTarget.has_value()) {
    return snapshot.element;
  }

  if (!document.hasDocument()) {
    return std::nullopt;
  }

  return resolveAttributeWritebackTarget(document.document(), *snapshot.writebackTarget);
}

void ApplyTimelineSnapshot(EditorApp& app, AsyncSVGDocument& document,
                           const UndoSnapshot& snapshot) {
  if (snapshot.kind == UndoSnapshot::Kind::DocumentSource) {
    app.restoreSelectionAfterNextDocumentReplace(snapshot.selectionTargets);
    app.applyMutation(EditorCommand::ReplaceDocumentCommand(snapshot.documentSource,
                                                            /*preserveUndoOnReparse=*/true));
    return;
  }

  const std::optional<svg::SVGElement> liveElement = ResolveSnapshotElement(document, snapshot);
  if (!liveElement.has_value()) {
    // Rehydration was attempted (the snapshot carried a `writebackTarget`)
    // but failed - a structural edit since this entry was captured means
    // the target no longer resolves in the live document. There is nothing
    // safe to replay this entry against; skip it gracefully instead of
    // dereferencing the stale pre-reparse handle. Extras (grouped
    // multi-element gestures) are independent snapshots, so still give each
    // of them a chance to resolve on their own.
    for (const UndoSnapshot& extra : snapshot.extras) {
      ApplyTimelineSnapshot(app, document, extra);
    }
    return;
  }

  if (snapshot.kind == UndoSnapshot::Kind::Attribute) {
    if (snapshot.attributeName == kLockedAttributeName && snapshot.attributeValue.has_value()) {
      // Locking deselects the layer, whether by the toggle or by replaying it.
      app.deselectElementAndDescendants(*liveElement);
    }
    if (snapshot.attributeValue.has_value()) {
      app.applyMutation(EditorCommand::SetAttributeCommand(*liveElement, snapshot.attributeName,
                                                           *snapshot.attributeValue));
    } else {
      app.applyMutation(
          EditorCommand::RemoveAttributeCommand(*liveElement, snapshot.attributeName));
    }
    for (const UndoSnapshot& extra : snapshot.extras) {
      ApplyTimelineSnapshot(app, document, extra);
    }
    return;
  }

  // Route the restored transform through the command queue so every
  // DOM write - tool drags, text-pane re-parse, and undo - goes through
  // the same mutation seam. The queue coalesces with any pending
  // commands and applies on the next `flushFrame()`.
  app.applyMutation(EditorCommand::SetTransformCommand(*liveElement, snapshot.transform));

  // Capture the source-text writeback target BEFORE the command drains
  // so the path-based target resolves against the in-sync document.
  // The writeback will be applied by `main.cc` after `flushFrame()`
  // lands the undone transform on the element - at that point the
  // transform the user sees on the canvas and the `transform=` value
  // in the source must agree. Without this the DOM reverts but the
  // source keeps the post-drag text, and the next edit lands on the
  // wrong baseline.
  if (snapshot.writebackTarget.has_value()) {
    app.enqueueTransformWriteback(EditorApp::CompletedTransformWriteback{
        .target = *snapshot.writebackTarget,
        .transform = snapshot.transform,
        .sourceTransformAttributeValue = snapshot.sourceTransformAttributeValue,
        .restoreSourceTransformAttributeValue = snapshot.restoreSourceTransformAttributeValue});
  } else if (auto target = captureAttributeWritebackTarget(*liveElement); target.has_value()) {
    app.enqueueTransformWriteback(EditorApp::CompletedTransformWriteback{
        .target = std::move(*target),
        .transform = snapshot.transform,
        .sourceTransformAttributeValue = snapshot.sourceTransformAttributeValue,
        .restoreSourceTransformAttributeValue = snapshot.restoreSourceTransformAttributeValue});
  }

  for (const UndoSnapshot& extra : snapshot.extras) {
    ApplyTimelineSnapshot(app, document, extra);
  }
}

/// Whether an attribute's value can be a bare `#id` reference: only `href`, with or without a
/// namespace prefix. Elsewhere a whole value such as `#abc` is a color or foreign data.
bool IsHrefAttribute(const xml::XMLQualifiedNameRef& name) {
  return name.name.str() == "href";
}

/// Whether the block of the at-rule named @p name holds rules (conditional group rules and
/// keyframes) rather than declarations (for example `@font-face` or `@page`).
bool AtRuleHoldsRules(const RcString& name) {
  constexpr std::array<std::string_view, 10> kRuleHoldingAtRules = {
      "media",         "supports", "layer",          "container", "document",
      "-moz-document", "scope",    "starting-style", "keyframes", "-webkit-keyframes"};
  return std::ranges::any_of(kRuleHoldingAtRules,
                             [&](std::string_view rule) { return name.equalsLowercase(rule); });
}

/// What a piece of CSS text is: a whole stylesheet (a `<style>` element's text) or a value or
/// declaration list (an attribute value, including an inline `style`).
enum class CssTextKind : std::uint8_t { Stylesheet, DeclarationList };

/// Rewrites references to an element id in CSS text, locating them with the CSS tokenizer: id
/// selectors (hash tokens in stylesheet selector position, including inside conditional group
/// rules like `@media`), `url(#id)` url tokens, and `url("#id")` functions with one string
/// argument. The tokenizer decides case-insensitive `url`, escapes, strings, comments and bad urls;
/// hash tokens in declarations are colors and are left alone. Only the located token spans are
/// replaced, so the rest of the text is preserved byte for byte.
class CssIdReferenceRewriter {
public:
  /// @param text CSS text to rewrite.
  /// @param oldId Id whose references are repointed.
  /// @param newId Replacement id.
  /// @param kind Whether @p text is a stylesheet or a value / declaration list.
  CssIdReferenceRewriter(std::string_view text, std::string_view oldId, std::string_view newId,
                         CssTextKind kind)
      : text_(text), oldUrl_("#" + std::string(oldId)), oldId_(oldId), newId_(newId), kind_(kind) {}

  /// Returns the rewritten text if any reference was found, otherwise `std::nullopt`.
  std::optional<std::string> run() {
    css::parser::details::Tokenizer tokenizer(text_);
    for (css::Token token = tokenizer.next(); !token.is<css::Token::EofToken>();
         token = tokenizer.next()) {
      urlValueRange_ = tokenizer.urlValueRange();
      visit(token, token.offset().offset.value_or(text_.size()), tokenizer.endOffset());
    }
    if (!changed_) {
      return std::nullopt;
    }
    out_.append(text_.substr(copiedUpTo_));
    return std::move(out_);
  }

private:
  /// Whether hash tokens in the current prelude are selectors: a qualified rule's prelude or
  /// `@scope (...)`.
  bool preludeHoldsSelectors() const {
    return !preludeIsAtRule_ || preludeAtRuleName_.equalsLowercase("scope");
  }

  /// Whether the scan is in selector/prelude position rather than inside declarations.
  bool inSelectorPosition() const {
    return kind_ == CssTextKind::Stylesheet &&
           (blockHoldsRules_.empty() || blockHoldsRules_.back());
  }

  void visit(const css::Token& token, std::size_t start, std::size_t end) {
    if (token.is<css::Token::Whitespace>()) {
      return;
    }
    if (continuesUrlFunction(token, start, end)) {
      return;
    }
    if (token.is<css::Token::CurlyBracket>() || token.is<css::Token::CloseCurlyBracket>() ||
        token.is<css::Token::Semicolon>()) {
      visitBlockPunctuation(token);
      return;
    }
    notePreludeStart(token);
    visitReferenceCandidate(token, start, end);
  }

  void visitReferenceCandidate(const css::Token& token, std::size_t start, std::size_t end) {
    if (inSelectorPosition()) {
      // A hash in an at-rule prelude (`@supports (fill: #abc)`) is a value, not a selector,
      // except in `@scope`, whose prelude is a selector list.
      if (preludeHoldsSelectors() && token.is<css::Token::Hash>() &&
          token.get<css::Token::Hash>().name == oldId_) {
        replace(start + 1, end, css::SerializeIdentifier(newId_));
      }
      return;
    }
    if (token.is<css::Token::Url>() && token.get<css::Token::Url>().value == oldUrl_) {
      replace(urlValueRange_.first, urlValueRange_.second,
              css::SerializeUrlTokenValue("#" + std::string(newId_)));
    } else if (token.is<css::Token::Function>() &&
               token.get<css::Token::Function>().name.equalsLowercase("url")) {
      urlFunction_ = UrlFunctionState::ExpectString;
    }
  }

  /// Advances a `url(` function token's argument match; returns true if @p token was consumed.
  bool continuesUrlFunction(const css::Token& token, std::size_t start, std::size_t end) {
    const UrlFunctionState state = std::exchange(urlFunction_, UrlFunctionState::None);
    if (state == UrlFunctionState::ExpectString && token.is<css::Token::String>()) {
      if (token.get<css::Token::String>().value == oldUrl_) {
        urlString_ = std::make_pair(start, end);
        urlFunction_ = UrlFunctionState::ExpectClose;
      }
      return true;
    }
    if (state == UrlFunctionState::ExpectClose && token.is<css::Token::CloseParenthesis>()) {
      // The string token spans its opening and closing quote; only the contents change.
      const char quote = text_[urlString_.first];
      replace(urlString_.first + 1, urlString_.second - 1,
              css::SerializeStringContents("#" + std::string(newId_), quote));
      return true;
    }
    return false;
  }

  void visitBlockPunctuation(const css::Token& token) {
    if (token.is<css::Token::CurlyBracket>()) {
      // Conditional group rules and @keyframes hold rules; every other block holds declarations.
      blockHoldsRules_.push_back(inSelectorPosition() && preludeIsAtRule_ &&
                                 AtRuleHoldsRules(preludeAtRuleName_));
    } else if (token.is<css::Token::CloseCurlyBracket>() && !blockHoldsRules_.empty()) {
      blockHoldsRules_.pop_back();
    }
    preludeIsAtRule_ = false;
    preludeSeenToken_ = false;
  }

  void notePreludeStart(const css::Token& token) {
    if (!preludeSeenToken_) {
      preludeSeenToken_ = true;
      preludeIsAtRule_ = token.is<css::Token::AtKeyword>();
      preludeAtRuleName_ = preludeIsAtRule_ ? token.get<css::Token::AtKeyword>().value : RcString();
    }
  }

  /// Copies the text up to @p start, then @p replacement in place of `[start, end)`.
  void replace(std::size_t start, std::size_t end, const std::string& replacement) {
    out_.append(text_.substr(copiedUpTo_, start - copiedUpTo_));
    out_.append(replacement);
    copiedUpTo_ = end;
    changed_ = true;
  }

  /// Progress through a `url(` function token looking for a single `"#oldId"` string argument.
  enum class UrlFunctionState : std::uint8_t { None, ExpectString, ExpectClose };

  std::string_view text_;
  std::string oldUrl_;
  std::string_view oldId_;
  std::string_view newId_;
  CssTextKind kind_;
  std::string out_;
  std::size_t copiedUpTo_ = 0;
  bool changed_ = false;
  UrlFunctionState urlFunction_ = UrlFunctionState::None;
  std::pair<std::size_t, std::size_t> urlString_;
  /// Value range of the url token being visited, from the tokenizer.
  std::pair<std::size_t, std::size_t> urlValueRange_;
  /// Open blocks: `true` = holds nested rules (an at-rule body such as `@media { ... }`), so hash
  /// tokens inside it are back in selector position; `false` = a declaration block.
  std::vector<bool> blockHoldsRules_;
  bool preludeIsAtRule_ = false;
  RcString preludeAtRuleName_;
  bool preludeSeenToken_ = false;
};

/// Repoints references to @p oldId in the value of attribute @p name. The value is read as CSS, so
/// strings and comments are not references; an `href` value of exactly `#oldId` also counts.
/// Returns the rewritten value if anything changed, otherwise `std::nullopt`.
std::optional<std::string> RewriteIdReferenceInAttribute(const xml::XMLQualifiedNameRef& name,
                                                         std::string_view value,
                                                         std::string_view oldId,
                                                         std::string_view newId) {
  if (IsHrefAttribute(name) && value.size() == oldId.size() + 1u && value.front() == '#' &&
      value.substr(1) == oldId) {
    return "#" + std::string(newId);
  }
  return CssIdReferenceRewriter(value, oldId, newId, CssTextKind::DeclarationList).run();
}

/// Whether the value of attribute @p name references @p id. Rewriting the id to itself reports the
/// reference without changing the value.
bool AttributeReferencesId(const xml::XMLQualifiedNameRef& name, std::string_view value,
                           std::string_view id) {
  return RewriteIdReferenceInAttribute(name, value, id, id).has_value();
}

/// Depth-first list of every element in the document tree rooted at @p root.
void CollectElements(const svg::SVGElement& root, std::vector<svg::SVGElement>& out) {
  out.push_back(root);
  for (std::optional<svg::SVGElement> child = root.firstChild(); child.has_value();
       child = child->nextSibling()) {
    CollectElements(*child, out);
  }
}

/// Whether @p element type contributes to the rendered paint order (i.e. is not
/// a non-rendered resource container such as `<defs>` / gradients / `<style>`).
/// Used by the tree-aware Bring-to-Front / Send-to-Back "already at the extreme"
/// checks so a trailing `<defs>` does not count as "something paints after me".
bool ArrangeElementPaints(const svg::SVGElement& element) {
  const std::optional<svg::ElementType> type = element.tryType();
  if (!type.has_value()) {
    return false;
  }
  switch (*type) {
    case svg::ElementType::Defs:
    case svg::ElementType::LinearGradient:
    case svg::ElementType::RadialGradient:
    case svg::ElementType::Pattern:
    case svg::ElementType::Filter:
    case svg::ElementType::ClipPath:
    case svg::ElementType::Mask:
    case svg::ElementType::Marker:
    case svg::ElementType::Symbol:
    case svg::ElementType::Style:
    case svg::ElementType::Stop: return false;
    default: return true;
  }
}

/// Whether any element in the document under @p root points at one of @p ids through an
/// attribute, such as `<use href="#layer">`. A reference to a group makes the group's child list
/// observable somewhere else in the document.
bool AnyElementReferencesId(const svg::SVGElement& root, std::span<const RcString> ids) {
  std::vector<svg::SVGElement> all;
  CollectElements(root, all);
  for (const svg::SVGElement& element : all) {
    for (const xml::XMLQualifiedNameRef& attrName : element.attributes()) {
      const std::optional<RcString> value = element.getAttribute(attrName);
      // Every reference contains a '#', possibly escaped (`url(\23 a)`); one check per value
      // decides it for every id.
      if (!value.has_value() || value->str().find_first_of("#\\") == std::string_view::npos) {
        continue;
      }

      for (const RcString& id : ids) {
        if (AttributeReferencesId(attrName, value->str(), id.str())) {
          return true;
        }
      }
    }
  }

  return false;
}

/// Whether an author stylesheet rule styles @p element. The user agent stylesheet is excluded: it
/// applies to every document and carries no author intent.
bool HasAuthorStyleRule(const svg::SVGElement& element) {
  const std::vector<svg::SVGMatchedStyleRule> rules = svg::CollectMatchedStyleRules(element);
  return std::any_of(rules.begin(), rules.end(), [](const svg::SVGMatchedStyleRule& rule) {
    return !rule.isUserAgentStylesheet;
  });
}

/// A `<g>` whose attributes alone say a child can be lifted out of it: it carries only structural
/// attributes (an `id` and the editor lock marker). Any transform, paint, style/class,
/// clip/mask/filter, opacity, or visibility attribute means the child inherits state from the
/// group, so lifting it out would silently change the rendering - we refuse to cross such a group.
/// The `id` is only structural once \ref CanLiftToRoot establishes that nothing depends on it.
bool IsLiftableStructuralGroup(const svg::SVGElement& element) {
  if (element.tryType() != svg::ElementType::G) {
    return false;
  }
  constexpr std::string_view kIdAttr = "id";
  for (const xml::XMLQualifiedNameRef& attr : element.attributes()) {
    if (!attr.namespacePrefix.empty()) {
      return false;  // A namespaced attribute is not one of the two we allow.
    }
    if (attr.name == kIdAttr || attr.name == kLockedAttributeName) {
      continue;
    }
    return false;
  }
  return true;
}

/// Whether @p element can be losslessly lifted out to @p root: every ancestor strictly between it
/// and the root is a `<g>` that nothing in @p document depends on, and the chain terminates at the
/// root.
///
/// Ancestry independence has to be established, not assumed, so every crossed group must pass all
/// of these:
/// - It carries structural attributes only (`id` and the editor lock marker), so the child
///   inherits no transform, paint, clip, opacity, or visibility from it.
/// - No author stylesheet rule styles it: `#layer { opacity: 0.5 }` is inherited state that lives
///   in the stylesheet rather than on the element.
/// - Nothing references its id from an attribute, since a `<use>` instance of the group renders
///   whichever children the group holds.
/// - No animation targets it, since an animation element inside the group animates the group by
///   default and a child moved out stops inheriting the animated value.
///
/// One document-wide condition applies on top of those: no author selector may match on tree
/// position, because `#layer rect` stops matching the moment the child leaves `#layer` and
/// `svg > rect` starts matching the moment it arrives at the root.
///
/// Known limits: a `url(#id)` reference written inside a `<style>` rule is not counted, since a
/// `<g>` is not a valid CSS resource target; and the selector test fails closed on pseudo-classes
/// it does not recognize, so such a document keeps every arrange operation inside the parent.
bool CanLiftToRoot(const svg::SVGDocument& document, const svg::SVGElement& element,
                   const svg::SVGElement& root) {
  std::vector<RcString> crossedGroupIds;
  std::optional<svg::SVGElement> cur = element.parentElement();
  while (cur.has_value() && *cur != root) {
    if (!IsLiftableStructuralGroup(*cur) || HasAuthorStyleRule(*cur) ||
        svg::IsAnimationTarget(*cur)) {
      return false;
    }
    if (const RcString id = cur->id(); !id.empty()) {
      crossedGroupIds.push_back(id);
    }
    cur = cur->parentElement();
  }

  if (!cur.has_value() || *cur != root) {
    return false;
  }
  if (svg::AuthorStyleDependsOnTreePosition(document)) {
    return false;
  }

  return crossedGroupIds.empty() || !AnyElementReferencesId(document.svgElement(), crossedGroupIds);
}

/// Whether any painting element is stacked after @p element anywhere in the
/// document paint order (walks later siblings at every level up to @p root).
bool HasLaterPaintingElement(const svg::SVGElement& element, const svg::SVGElement& root) {
  for (svg::SVGElement cur = element; cur != root;) {
    for (std::optional<svg::SVGElement> sib = cur.nextSibling(); sib.has_value();
         sib = sib->nextSibling()) {
      if (ArrangeElementPaints(*sib)) {
        return true;
      }
    }
    const std::optional<svg::SVGElement> parent = cur.parentElement();
    if (!parent.has_value()) {
      break;
    }
    cur = *parent;
  }
  return false;
}

/// Whether any painting element is stacked before @p element anywhere in the
/// document paint order (walks earlier siblings at every level up to @p root).
bool HasEarlierPaintingElement(const svg::SVGElement& element, const svg::SVGElement& root) {
  for (svg::SVGElement cur = element; cur != root;) {
    for (std::optional<svg::SVGElement> sib = cur.previousSibling(); sib.has_value();
         sib = sib->previousSibling()) {
      if (ArrangeElementPaints(*sib)) {
        return true;
      }
    }
    const std::optional<svg::SVGElement> parent = cur.parentElement();
    if (!parent.has_value()) {
      break;
    }
    cur = *parent;
  }
  return false;
}

/// Elements of a selection split into those a delete removes and those it keeps.
struct DeletionPartition {
  std::vector<svg::SVGElement> deletable;  //!< Elements the delete removes.
  std::vector<svg::SVGElement> kept;       //!< Locked elements and the document root.
};

/// Split \p selection for a delete: locked elements and \p documentRoot are kept.
DeletionPartition PartitionSelectionForDeletion(std::span<const svg::SVGElement> selection,
                                                const svg::SVGElement& documentRoot) {
  DeletionPartition partition;
  partition.deletable.reserve(selection.size());
  for (const svg::SVGElement& element : selection) {
    if (IsLocked(element) || element == documentRoot) {
      partition.kept.push_back(element);
    } else {
      partition.deletable.push_back(element);
    }
  }
  return partition;
}

/// The entity behind \p element, for membership sets.
Entity EntityOf(const svg::SVGElement& element) {
  return element.entity();
}

/// Number of ancestors between \p element and the document root.
int ElementDepth(const svg::SVGElement& element) {
  int depth = 0;
  for (std::optional<svg::SVGElement> parent = element.parentElement(); parent.has_value();
       parent = parent->parentElement()) {
    ++depth;
  }
  return depth;
}

/// The ancestors of \p elements below \p scopeRoot, each once, deepest first.
std::vector<svg::SVGElement> AncestorsDeepestFirst(std::span<const svg::SVGElement> elements,
                                                   const svg::SVGElement& scopeRoot) {
  std::unordered_set<Entity> visited;
  std::vector<std::pair<int, svg::SVGElement>> ancestors;
  for (const svg::SVGElement& element : elements) {
    for (std::optional<svg::SVGElement> parent = element.parentElement();
         parent.has_value() && *parent != scopeRoot; parent = parent->parentElement()) {
      if (!visited.insert(EntityOf(*parent)).second) {
        break;  // The rest of this chain was already collected.
      }
      ancestors.emplace_back(ElementDepth(*parent), *parent);
    }
  }
  std::stable_sort(ancestors.begin(), ancestors.end(),
                   [](const auto& lhs, const auto& rhs) { return lhs.first > rhs.first; });

  std::vector<svg::SVGElement> result;
  result.reserve(ancestors.size());
  for (const auto& [depth, ancestor] : ancestors) {
    result.push_back(ancestor);
  }
  return result;
}

/// True when \p group is an unlocked `<g>` that has child elements, all of them in \p deleted.
bool IsEmptiedGroup(const svg::SVGElement& group, const std::unordered_set<Entity>& deleted) {
  if (group.tryType() != svg::ElementType::G || IsLocked(group) ||
      !group.firstChild().has_value()) {
    return false;
  }
  for (std::optional<svg::SVGElement> child = group.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (!deleted.contains(EntityOf(*child))) {
      return false;
    }
  }
  return true;
}

/// True when an ancestor of \p element is in \p deleted.
bool HasDeletedAncestor(const svg::SVGElement& element, const std::unordered_set<Entity>& deleted) {
  for (std::optional<svg::SVGElement> parent = element.parentElement(); parent.has_value();
       parent = parent->parentElement()) {
    if (deleted.contains(EntityOf(*parent))) {
      return true;
    }
  }
  return false;
}

/**
 * Extend \p deletable with the `<g>` groups that deleting it leaves with no child elements, below
 * \p scopeRoot, so a delete never leaves an empty wrapper behind. A group that keeps any child,
 * including a locked one, or that was already empty, stays. The result drops every element whose
 * ancestor is also deleted: removing the ancestor removes it, and its own source removal would
 * overlap the ancestor's.
 */
std::vector<svg::SVGElement> WithEmptiedGroups(std::vector<svg::SVGElement> deletable,
                                               const svg::SVGElement& scopeRoot) {
  std::unordered_set<Entity> deleted;
  for (const svg::SVGElement& element : deletable) {
    deleted.insert(EntityOf(element));
  }

  // Deepest first, so a nested group is decided before its parent.
  for (const svg::SVGElement& group : AncestorsDeepestFirst(deletable, scopeRoot)) {
    if (!deleted.contains(EntityOf(group)) && IsEmptiedGroup(group, deleted)) {
      deleted.insert(EntityOf(group));
      deletable.push_back(group);
    }
  }

  std::erase_if(deletable, [&deleted](const svg::SVGElement& element) {
    return HasDeletedAncestor(element, deleted);
  });
  return deletable;
}

}  // namespace

EditorApp::EditorApp() = default;

bool EditorApp::loadFromString(std::string_view svgBytes) {
  selection_.clear();
  editingScope_.reset();
  refreshFirstSelectionCache();
  controller_.reset();
  undoTimeline_.clear();
  pendingTransformWritebacks_.clear();
  pendingElementRemoveWritebacks_.clear();
  pendingDocumentSourceUndo_.reset();
  pendingSelectionAfterFlush_.reset();
  pendingReplacementSelectionAfterFlush_.reset();
  pendingSelectionRestoreTargets_.reset();
  const bool result = document_.loadFromString(svgBytes);
  // A successful load resets the dirty state - the in-memory document
  // now matches the last-loaded bytes. `setCurrentFilePath` should be
  // called separately by the caller if the bytes came from a file.
  if (result) {
    hiddenElementAuthorDisplay_.clear();
    hiddenElementDisplayPrunedVersion_ = document_.currentFrameVersion();
    isDirty_ = false;
  }
  return result;
}

void EditorApp::restoreSelectionAfterNextDocumentReplace(
    std::vector<AttributeWritebackTarget> targets) {
  pendingSelectionRestoreTargets_ = std::move(targets);
}

bool EditorApp::revertToCleanSource() {
  const std::string source(cleanSourceText_);
  if (source.empty()) {
    return false;
  }

  if (!loadFromString(source)) {
    return false;
  }

  setCleanSourceText(source);
  return true;
}

bool EditorApp::flushFrame() {
  std::optional<svg::SVGDocument> documentBeforeFlush;
  std::vector<AttributeWritebackTarget> selectionTargets;
  if (document_.hasDocument()) {
    documentBeforeFlush = document_.document();
    selectionTargets.reserve(selection_.size());
    for (const auto& element : selection_) {
      if (auto target = captureAttributeWritebackTarget(element); target.has_value()) {
        selectionTargets.push_back(std::move(*target));
      }
    }
  }

  const bool appliedCommands = document_.flushFrame();
  const auto& documentFlush = document_.lastFlushResult();
  isDirty_ |= appliedCommands && (!documentFlush.rolledBackReplacementBatch ||
                                  documentFlush.hadPriorAppliedCommandsOnRollback);
  pruneHiddenElementDisplayCache();

  if (!appliedCommands) {
    // A no-op flush still consumes a deferred source-undo entry: a tool that
    // flushes per keystroke (a text session) reaches its commit with nothing
    // queued, and the entry itself compares before/after source.
    consumePendingDocumentSourceUndo();
    pendingReplacementSelectionAfterFlush_.reset();
    return false;
  }

  const bool documentReplaced =
      reconcileDocumentReplacement(documentBeforeFlush, selectionTargets, documentFlush);
  restorePendingSelectionTargets();

  if (pendingSelectionAfterFlush_.has_value()) {
    setSelection(std::move(*pendingSelectionAfterFlush_));
    pendingSelectionAfterFlush_.reset();
  } else if (!documentFlush.pastedElements.empty()) {
    setSelection(documentFlush.pastedElements);
  }

  resolvePendingReplacementSelection(documentReplaced);

  consumePendingDocumentSourceUndo();

  return true;
}

bool EditorApp::reconcileDocumentReplacement(
    const std::optional<svg::SVGDocument>& documentBeforeFlush,
    const std::vector<AttributeWritebackTarget>& selectionTargets,
    const AsyncSVGDocument::FlushResult& documentFlush) {
  const bool documentReplaced = documentBeforeFlush.has_value() && document_.hasDocument() &&
                                !(*documentBeforeFlush == document_.document());
  if (!documentReplaced) {
    return false;
  }
  editingScope_.reset();
  std::vector<svg::SVGElement> remappedSelection;
  remappedSelection.reserve(selectionTargets.size());
  for (const auto& target : selectionTargets) {
    if (auto element = resolveAttributeWritebackTarget(document_.document(), target);
        element.has_value()) {
      remappedSelection.push_back(*element);
    }
  }
  selection_ = std::move(remappedSelection);
  refreshFirstSelectionCache();
  controller_.reset();
  controllerVersion_ = 0;
  if (!(documentFlush.replacedDocument && documentFlush.preserveUndoOnReparse)) {
    undoTimeline_.clear();
  }
  return true;
}

void EditorApp::restorePendingSelectionTargets() {
  if (!pendingSelectionRestoreTargets_.has_value() || !document_.hasDocument()) {
    return;
  }
  std::vector<svg::SVGElement> restoredSelection;
  restoredSelection.reserve(pendingSelectionRestoreTargets_->size());
  for (const AttributeWritebackTarget& target : *pendingSelectionRestoreTargets_) {
    if (auto element = resolveAttributeWritebackTarget(document_.document(), target);
        element.has_value()) {
      restoredSelection.push_back(*element);
    }
  }
  selection_ = std::move(restoredSelection);
  refreshFirstSelectionCache();
  controller_.reset();
  controllerVersion_ = 0;
  pendingSelectionRestoreTargets_.reset();
}

void EditorApp::resolvePendingReplacementSelection(bool documentReplaced) {
  if (!pendingReplacementSelectionAfterFlush_.has_value()) {
    return;
  }
  if (!documentReplaced) {
    std::vector<svg::SVGElement> resolved;
    resolved.reserve(pendingReplacementSelectionAfterFlush_->size());
    for (const auto& [original, replacement] : *pendingReplacementSelectionAfterFlush_) {
      if (original.parentElement().has_value()) {
        resolved.push_back(original);
      } else if (replacement.parentElement().has_value()) {
        resolved.push_back(replacement);
      }
    }
    setSelection(std::move(resolved));
  }
  pendingReplacementSelectionAfterFlush_.reset();
}

void EditorApp::consumePendingDocumentSourceUndo() {
  if (!pendingDocumentSourceUndo_.has_value()) {
    return;
  }
  if (document_.hasDocument() && document_.document().hasSourceStore()) {
    std::string sourceAfter(document_.document().source());
    if (sourceAfter != pendingDocumentSourceUndo_->before.documentSource) {
      UndoSnapshot after =
          captureDocumentSourceSnapshot(pendingDocumentSourceUndo_->before.element, sourceAfter);
      after.selectionTargets = CaptureSelectionTargets(selection_);
      undoTimeline_.record(pendingDocumentSourceUndo_->label,
                           std::move(pendingDocumentSourceUndo_->before), std::move(after));
    }
  }
  pendingDocumentSourceUndo_.reset();
}

void EditorApp::pruneHiddenElementDisplayCache() {
  // Elements detach through applied commands (deletes, replacements), a
  // document replacement, and incremental structured source edits that bypass
  // the queue; all of them advance the frame version. Prune only when it moved
  // since the last prune, skipping frames with no document change.
  if (!document_.hasDocument() ||
      document_.currentFrameVersion() == hiddenElementDisplayPrunedVersion_) {
    return;
  }
  hiddenElementDisplayPrunedVersion_ = document_.currentFrameVersion();

  if (hiddenElementAuthorDisplay_.empty()) {
    return;
  }

  // The live root is the attachment test: walking a cached handle to its
  // topmost ancestor must land on the current document's <svg>. Otherwise the
  // entry belongs to a detached subtree or to a replaced document (whose root
  // compares unequal by document identity).
  const svg::SVGElement root = document_.document().svgElement();
  std::erase_if(hiddenElementAuthorDisplay_, [&root](const auto& entry) {
    if (entry.first.entity() == entt::null ||
        !entry.first.withReadAccess(
            [](svg::DocumentReadAccess&, EntityHandle handle) { return handle.valid(); })) {
      return true;  // Empty or stale handle: no document state worth retaining.
    }

    std::optional<svg::SVGElement> current = entry.first;
    while (current.has_value()) {
      const std::optional<svg::SVGElement> parent = current->parentElement();
      if (!parent.has_value()) {
        break;
      }
      current = parent;
    }

    return !current.has_value() || *current != root;
  });
}

bool EditorApp::deleteSelectionWithUndo(std::string_view /*currentSourceText*/) {
  if (selection_.empty()) {
    return false;
  }

  // Locked elements and the document root are protected from deletion. Filter
  // them out before ANY delete side effect - source undo, selection change, or
  // DOM removal.
  DeletionPartition partition =
      PartitionSelectionForDeletion(selection_, document_.document().svgElement());
  std::vector<svg::SVGElement> lockedSelection = std::move(partition.kept);
  if (partition.deletable.empty()) {
    return false;
  }
  const std::size_t deletedObjectCount = partition.deletable.size();
  std::vector<svg::SVGElement> selected = WithEmptiedGroups(
      std::move(partition.deletable), editingScope_.value_or(document_.document().svgElement()));
  if (document_.document().hasSourceStore()) {
    const char* label = deletedObjectCount == 1u ? "Delete element" : "Delete elements";
    recordDocumentSourceUndoOnNextFlush(label, selected.front(),
                                        std::string(document_.document().source()));
  }

  // Locked elements and the document root survive the delete and stay selected.
  if (lockedSelection.empty()) {
    setSelection(std::nullopt);
  } else {
    setSelection(std::move(lockedSelection));
  }
  for (const auto& element : selected) {
    applyMutation(EditorCommand::DeleteElementCommand(element));
  }

  return true;
}

bool EditorApp::reorderSelectedElement(ZOrder direction) {
  if (selection_.size() != 1u) {
    return false;
  }
  svg::SVGElement element = selection_.front();
  if (IsLocked(element)) {
    return false;  // Locked elements (or descendants of a locked group) don't move.
  }
  const std::optional<svg::SVGElement> parentOpt = element.parentElement();
  if (!parentOpt.has_value()) {
    return false;  // The document root has no siblings to reorder among.
  }
  const svg::SVGElement parent = *parentOpt;

  // Tree-aware Bring to Front / Send to Back. A naive sibling swap only reaches
  // the front/back of the element's *own* group, so for a nested element "Bring
  // to Front" appeared to do nothing (or left it behind other groups) - the
  // "does not do what it says" report. When the element is nested inside groups
  // that nothing depends on, lift it out to the document root so it lands at
  // the absolute front/back of the whole paint-order tree. We only lift when
  // `CanLiftToRoot` establishes that the crossed groups contribute no inherited
  // state and that no stylesheet selector or reference observes the ancestry;
  // otherwise we fall through to the within-parent sibling reorder below, which
  // never moves the element across an ancestor.
  const svg::SVGElement root = editingScope_.value_or(document_.document().svgElement());
  if (parent != root && (direction == ZOrder::BringToFront || direction == ZOrder::SendToBack) &&
      CanLiftToRoot(document_.document(), element, root)) {
    if (direction == ZOrder::BringToFront) {
      if (!HasLaterPaintingElement(element, root)) {
        return false;  // Already the front-most painted element in the document.
      }
      return applyElementMove(element, root, std::nullopt, "Bring to front");
    }
    if (!HasEarlierPaintingElement(element, root)) {
      return false;  // Already the back-most painted element in the document.
    }
    return applyElementMove(element, root, root.firstChild(), "Send to back");
  }

  // Compute the insert-before reference sibling for the requested move.
  // `std::nullopt` reference means "append" (move to the last sibling). SVG
  // paints in document order, so the last sibling is on top.
  std::optional<svg::SVGElement> referenceElement;
  bool moves = false;
  switch (direction) {
    case ZOrder::BringToFront:
      moves = element.nextSibling().has_value();  // no-op if already last.
      referenceElement = std::nullopt;
      break;
    case ZOrder::SendToBack: {
      const std::optional<svg::SVGElement> first = parent.firstChild();
      moves = first.has_value() && *first != element;  // no-op if already first.
      referenceElement = first;
      break;
    }
    case ZOrder::BringForward:
      if (const std::optional<svg::SVGElement> next = element.nextSibling(); next.has_value()) {
        referenceElement = next->nextSibling();  // move after `next` (nullopt -> append).
        moves = true;
      }
      break;
    case ZOrder::SendBackward:
      if (const std::optional<svg::SVGElement> prev = element.previousSibling(); prev.has_value()) {
        referenceElement = prev;  // move before the previous sibling.
        moves = true;
      }
      break;
  }
  if (!moves) {
    return false;
  }

  return applyElementMove(element, parent, referenceElement, "Reorder element");
}

bool EditorApp::reorderElementBeforeSibling(svg::SVGElement element,
                                            std::optional<svg::SVGElement> referenceSibling) {
  if (IsLocked(element)) {
    return false;  // Locked elements (or descendants of a locked group) don't move.
  }
  const std::optional<svg::SVGElement> parentOpt = element.parentElement();
  if (!parentOpt.has_value()) {
    return false;  // The document root has no siblings to reorder among.
  }
  const svg::SVGElement parent = *parentOpt;

  if (referenceSibling.has_value()) {
    if (*referenceSibling == element) {
      return false;  // Inserting before yourself is a no-op.
    }
    const std::optional<svg::SVGElement> refParent = referenceSibling->parentElement();
    if (!refParent.has_value() || *refParent != parent) {
      return false;  // Cross-parent moves are unsupported here.
    }
  }
  // No-op when the element already sits immediately before the reference (or is
  // already the last child when appending).
  if (element.nextSibling() == referenceSibling) {
    return false;
  }

  return applyElementMove(element, parent, referenceSibling, "Reorder element");
}

bool EditorApp::moveElementBefore(svg::SVGElement element, svg::SVGElement parent,
                                  std::optional<svg::SVGElement> referenceElement,
                                  std::string_view undoLabel) {
  if (!document_.hasDocument()) {
    return false;
  }
  const svg::SVGElement root = document_.document().svgElement();
  if (element == root || !IsElementOrDescendant(root, element) ||
      !IsElementOrDescendant(root, parent) || IsElementOrDescendant(element, parent) ||
      !IsStructuralMoveContainer(parent) || IsLocked(element) || IsLocked(parent)) {
    return false;
  }

  if (referenceElement.has_value()) {
    if (*referenceElement == element || referenceElement->parentElement() != parent) {
      return false;
    }
  }

  if (element.parentElement() == parent && element.nextSibling() == referenceElement) {
    return false;
  }

  return applyElementMove(element, parent, referenceElement, undoLabel);
}

GroupOperationAvailability EditorApp::groupSelectionAvailability() const {
  if (!document_.hasDocument()) {
    return {.reason = "No SVG document is loaded"};
  }
  if (document_.hasPendingMutations()) {
    return {.reason = "Document edits are still applying"};
  }
  if (!document_.document().hasSourceStore()) {
    return {.reason = "Grouping requires source-backed elements"};
  }
  if (selection_.size() < 2u) {
    return {.reason = "Select at least two adjacent elements"};
  }

  const std::optional<svg::SVGElement> parent = selection_.front().parentElement();
  if (!parent.has_value() || !IsStructuralMoveContainer(*parent) || IsLocked(*parent)) {
    return {.reason = "Selected elements need an editable container"};
  }
  for (const svg::SVGElement& element : selection_) {
    if (element.parentElement() != parent || IsLocked(element)) {
      return {.reason = "Select unlocked elements with the same parent"};
    }
  }

  bool insideSelection = false;
  bool passedSelection = false;
  std::size_t selectedChildCount = 0;
  for (std::optional<svg::SVGElement> child = parent->firstChild(); child.has_value();
       child = child->nextSibling()) {
    const bool selected =
        std::find(selection_.begin(), selection_.end(), *child) != selection_.end();
    if (selected) {
      if (passedSelection) {
        return {.reason = "Selected elements must be adjacent"};
      }
      insideSelection = true;
      ++selectedChildCount;
    } else if (insideSelection) {
      passedSelection = true;
    }
  }
  if (selectedChildCount != selection_.size()) {
    return {.reason = "Selection includes detached elements"};
  }
  return {.canApply = true};
}

bool EditorApp::groupSelection() {
  if (!groupSelectionAvailability().canApply) {
    return false;
  }

  svg::SVGDocument& document = document_.document();
  const svg::SVGElement parent = *selection_.front().parentElement();
  std::vector<svg::SVGElement> orderedSelection;
  orderedSelection.reserve(selection_.size());
  for (std::optional<svg::SVGElement> child = parent.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (std::find(selection_.begin(), selection_.end(), *child) != selection_.end()) {
      orderedSelection.push_back(*child);
    }
  }
  if (orderedSelection.size() != selection_.size()) {
    return false;
  }

  svg::SVGGElement group = svg::SVGGElement::Create(document);
  recordDocumentSourceUndoOnNextFlush("Group", orderedSelection.front(),
                                      std::string(document.source()));
  applyMutation(EditorCommand::InsertElementCommand(parent, group, orderedSelection.front()));
  for (const svg::SVGElement& element : orderedSelection) {
    applyMutation(EditorCommand::InsertElementCommand(group, element));
  }
  pendingSelectionAfterFlush_ = std::vector<svg::SVGElement>{group};
  return true;
}

GroupOperationAvailability EditorApp::ungroupSelectionAvailability() const {
  if (!document_.hasDocument()) {
    return {.reason = "No SVG document is loaded"};
  }
  if (document_.hasPendingMutations()) {
    return {.reason = "Document edits are still applying"};
  }
  if (!document_.document().hasSourceStore()) {
    return {.reason = "Ungrouping requires a source-backed group"};
  }
  if (selection_.size() != 1u || selection_.front().tryType() != svg::ElementType::G) {
    return {.reason = "Select one group"};
  }

  const svg::SVGElement group = selection_.front();
  const std::optional<svg::SVGElement> parent = group.parentElement();
  if (!parent.has_value() || IsLocked(group) || IsLocked(*parent)) {
    return {.reason = "Select an unlocked attached group"};
  }
  if (!group.attributes().empty()) {
    return {.reason = "Remove group attributes before ungrouping"};
  }
  if (!group.firstChild().has_value()) {
    return {.reason = "The selected group is empty"};
  }
  return {.canApply = true};
}

bool EditorApp::ungroupSelection() {
  if (!ungroupSelectionAvailability().canApply) {
    return false;
  }

  svg::SVGDocument& document = document_.document();
  const svg::SVGElement group = selection_.front();
  const svg::SVGElement parent = *group.parentElement();
  std::vector<svg::SVGElement> children;
  for (std::optional<svg::SVGElement> child = group.firstChild(); child.has_value();
       child = child->nextSibling()) {
    children.push_back(*child);
  }
  if (children.empty()) {
    return false;
  }

  recordDocumentSourceUndoOnNextFlush("Ungroup", group, std::string(document.source()));
  for (const svg::SVGElement& child : children) {
    applyMutation(EditorCommand::InsertElementCommand(parent, child, group));
  }
  applyMutation(EditorCommand::DeleteElementCommand(group));
  pendingSelectionAfterFlush_ = children;
  return true;
}

bool EditorApp::applyElementMove(svg::SVGElement element, svg::SVGElement parent,
                                 std::optional<svg::SVGElement> referenceElement,
                                 std::string_view undoLabel) {
  svg::SVGDocument& doc = document_.document();
  if (doc.hasSourceStore()) {
    UndoSnapshot before = captureDocumentSourceSnapshot(element, doc.source());
    before.selectionTargets = CaptureSelectionTargets(selection_);
    pendingDocumentSourceUndo_ = PendingDocumentSourceUndo{
        .label = std::string(undoLabel),
        .before = std::move(before),
    };
  }

  // A pure DOM move: `insertElement` re-parents/repositions the already-attached
  // element, and the structured-editing reflection rewrites the source from the
  // DOM change. No source-text surgery (CLAUDE.md "DOM-Level Editing Only").
  applyMutation(EditorCommand::InsertElementCommand(parent, element, referenceElement));
  return true;
}

bool EditorApp::renameSelectedElement(std::string_view newId) {
  if (selection_.size() != 1u) {
    return false;
  }
  svg::SVGElement element = selection_.front();
  if (IsLocked(element)) {
    return false;
  }
  const std::string oldId(element.id().str());
  const std::string newIdStr(newId);
  if (newIdStr.empty() || newIdStr == oldId) {
    return false;
  }
  // Refuse an id the XML writer cannot store (C0 controls, invalid UTF-8) before any reference
  // is rewritten, so a rename is never partial.
  if (!xml::EscapeAttributeValue(newIdStr).has_value()) {
    return false;
  }

  svg::SVGDocument& doc = document_.document();
  // Reject a collision with a DIFFERENT element (renaming to your own id is the
  // no-op above; an empty oldId means nothing references it yet, which is fine).
  if (const std::optional<svg::SVGElement> existing =
          doc.querySelector("#" + css::SerializeIdentifier(newIdStr));
      existing.has_value() && *existing != element) {
    return false;
  }

  // Collect every reference that must be repointed, DOM-level: walk all elements
  // and every attribute value, rewriting `url(#oldId)` / `href="#oldId"`. Only
  // meaningful when the element already had an id for things to reference.
  struct PendingAttr {
    svg::SVGElement element;
    std::string namespacePrefix;
    std::string name;
    std::string value;
  };
  struct PendingStyle {
    svg::SVGStyleElement element;
    std::string text;
  };
  std::vector<PendingAttr> referenceUpdates;
  std::vector<PendingStyle> styleUpdates;
  if (!oldId.empty()) {
    std::vector<svg::SVGElement> all;
    CollectElements(doc.svgElement(), all);
    for (const svg::SVGElement& candidate : all) {
      for (const xml::XMLQualifiedNameRef& attrName : candidate.attributes()) {
        const std::optional<RcString> attrValue = candidate.getAttribute(attrName);
        if (!attrValue.has_value()) {
          continue;
        }
        if (std::optional<std::string> rewritten =
                RewriteIdReferenceInAttribute(attrName, attrValue->str(), oldId, newIdStr);
            rewritten.has_value()) {
          referenceUpdates.push_back(PendingAttr{
              .element = candidate,
              .namespacePrefix = std::string(attrName.namespacePrefix.str()),
              .name = std::string(attrName.name.str()),
              .value = std::move(*rewritten),
          });
        }
      }

      // Repoint `#oldId` CSS id selectors inside any `<style>` element's text
      // content (DOM-level: read the live stylesheet text, rewrite the selector
      // tokens, and write it back via a SetTextContent command).
      if (candidate.isa<svg::SVGStyleElement>()) {
        svg::SVGStyleElement style = candidate.cast<svg::SVGStyleElement>();
        if (std::optional<std::string> rewritten =
                CssIdReferenceRewriter(style.textContent().str(), oldId, newIdStr,
                                       CssTextKind::Stylesheet)
                    .run();
            rewritten.has_value()) {
          styleUpdates.push_back(PendingStyle{
              .element = style,
              .text = std::move(*rewritten),
          });
        }
      }
    }
  }

  if (doc.hasSourceStore()) {
    UndoSnapshot before = captureDocumentSourceSnapshot(element, doc.source());
    before.selectionTargets = CaptureSelectionTargets(selection_);
    pendingDocumentSourceUndo_ = PendingDocumentSourceUndo{
        .label = "Rename element",
        .before = std::move(before),
    };
  }

  applyMutation(EditorCommand::SetAttributeCommand(element, "id", newIdStr));
  for (PendingAttr& update : referenceUpdates) {
    applyMutation(EditorCommand::SetPrefixedAttributeCommand(
        update.element, std::move(update.namespacePrefix), std::move(update.name),
        std::move(update.value)));
  }
  for (PendingStyle& update : styleUpdates) {
    applyMutation(EditorCommand::SetTextContentCommand(update.element, std::move(update.text)));
  }
  return true;
}

void EditorApp::setSelection(std::optional<svg::SVGElement> element) {
  selection_.clear();
  if (element.has_value() && isElementInEditingScope(*element)) {
    selection_.push_back(std::move(*element));
  }
  refreshFirstSelectionCache();
}

void EditorApp::setSelection(std::vector<svg::SVGElement> elements) {
  std::erase_if(elements, [this](const svg::SVGElement& element) {
    return !isElementInEditingScope(element);
  });
  selection_ = std::move(elements);
  refreshFirstSelectionCache();
}

bool IsLockGatedCommand(const EditorCommand& command) {
  // Only geometry-changing / destructive mutations are gated. A SetTransform or
  // DeleteElement targeting a locked element (or a descendant of a locked
  // group, via `IsLocked`'s ancestor walk) is dropped. Visibility/lock
  // attribute toggles flow through SetAttribute and are intentionally never
  // gated, so a locked layer can still be shown/hidden and unlocked.
  switch (command.kind) {
    case EditorCommand::Kind::SetTransform:
    case EditorCommand::Kind::DeleteElement:
      return command.element.has_value() && IsLocked(*command.element);
    case EditorCommand::Kind::ReplaceElements:
      return std::any_of(command.replacements.begin(), command.replacements.end(),
                         [](const EditorCommand::ElementReplacement& replacement) {
                           return IsLocked(replacement.original);
                         });
    default: return false;
  }
}

void EditorApp::recordAttributeToggleUndo(std::string_view label, const svg::SVGElement& element,
                                          std::string_view attributeName,
                                          std::optional<std::string> valueAfter) {
  // The live attribute is current: toggles come from UI clicks, and each frame flushes its queue.
  std::optional<std::string> valueBefore;
  if (const std::optional<RcString> current = element.getAttribute(attributeName);
      current.has_value()) {
    valueBefore = std::string(current->str());
  }
  if (valueBefore == valueAfter) {
    return;
  }
  undoTimeline_.record(label, captureAttributeSnapshot(element, attributeName, valueBefore),
                       captureAttributeSnapshot(element, attributeName, std::move(valueAfter)));
}

void EditorApp::setElementVisible(svg::SVGElement element, bool visible) {
  const auto entryIt =
      std::find_if(hiddenElementAuthorDisplay_.begin(), hiddenElementAuthorDisplay_.end(),
                   [&element](const auto& entry) { return entry.first == element; });

  if (!visible) {
    // Capture the author's `display` value (if any) BEFORE clobbering it, so
    // the matching Show can restore it later instead of forcing
    // `display="inline"` over e.g. an authored `display="block"`. Replace any
    // stale entry from a previous hide/show cycle for this element.
    std::optional<RcString> authorDisplay = element.getAttribute("display");
    std::optional<std::string> capturedValue =
        authorDisplay.has_value() ? std::optional<std::string>(std::string(*authorDisplay))
                                  : std::nullopt;
    if (entryIt != hiddenElementAuthorDisplay_.end()) {
      entryIt->second = std::move(capturedValue);
    } else {
      hiddenElementAuthorDisplay_.emplace_back(element, std::move(capturedValue));
    }
    recordAttributeToggleUndo("Hide layer", element, "display", "none");
    applyMutation(EditorCommand::SetAttributeCommand(element, "display", "none"));
    return;
  }

  // Showing: restore the captured author value when it is a genuine,
  // non-`none` override we clobbered - this is the common "author wrote
  // display=block" case the round trip must preserve. When there is no
  // captured entry (this element was never hidden through this toggle this
  // session) or the captured value was itself absent/`"none"` (restoring it
  // literally would leave the element hidden, defeating the Show action),
  // fall back to writing a definitively-visible `display="inline"`. The entry is kept: Show is
  // undoable, and the Show after an undone Show must restore the same author value.
  if (entryIt != hiddenElementAuthorDisplay_.end()) {
    const std::optional<std::string> authorDisplay = entryIt->second;
    if (authorDisplay.has_value() && *authorDisplay != "none") {
      recordAttributeToggleUndo("Show layer", element, "display", *authorDisplay);
      applyMutation(EditorCommand::SetAttributeCommand(element, "display", *authorDisplay));
      return;
    }
  }

  recordAttributeToggleUndo("Show layer", element, "display", "inline");
  applyMutation(EditorCommand::SetAttributeCommand(element, "display", "inline"));
}

void EditorApp::deselectElementAndDescendants(svg::SVGElement element) {
  const std::size_t previousSelectionSize = selection_.size();
  std::erase_if(selection_, [&element](const svg::SVGElement& selected) {
    return IsElementOrDescendant(element, selected);
  });
  if (selection_.size() != previousSelectionSize) {
    refreshFirstSelectionCache();
  }
}

void EditorApp::setElementLocked(const svg::SVGElement& element, bool locked) {
  // Toggle the `data-donner-locked` marker. Locking writes `"true"`; unlocking
  // *removes* the attribute entirely (rather than leaving `data-donner-locked
  // ="false"` behind), so an unlocked element looks the same as one that was
  // never locked. This mutation is never lock-gated (see `IsLockGatedCommand`)
  // so a locked layer can always be unlocked.

  // Copy first: `element` may alias the selection storage that the erase below mutates.
  const svg::SVGElement target = element;
  if (locked) {
    deselectElementAndDescendants(target);
    recordAttributeToggleUndo("Lock layer", target, kLockedAttributeName,
                              std::string(kLockedAttributeValue));
    applyMutation(EditorCommand::SetAttributeCommand(target, std::string(kLockedAttributeName),
                                                     std::string(kLockedAttributeValue)));
  } else {
    recordAttributeToggleUndo("Unlock layer", target, kLockedAttributeName, std::nullopt);
    applyMutation(EditorCommand::RemoveAttributeCommand(target, std::string(kLockedAttributeName)));
  }
}

void EditorApp::toggleInSelection(const svg::SVGElement& element) {
  // SVGElement equality compares the underlying entt handle, so a
  // linear scan is correct (and fine for the typical N ≤ 100 case).
  for (auto it = selection_.begin(); it != selection_.end(); ++it) {
    if (*it == element) {
      selection_.erase(it);
      refreshFirstSelectionCache();
      return;
    }
  }
  if (!isElementInEditingScope(element)) {
    return;
  }
  selection_.push_back(element);
  refreshFirstSelectionCache();
}

void EditorApp::addToSelection(const svg::SVGElement& element) {
  if (!isElementInEditingScope(element)) {
    return;
  }
  for (const auto& existing : selection_) {
    if (existing == element) {
      return;
    }
  }
  selection_.push_back(element);
  refreshFirstSelectionCache();
}

bool EditorApp::enterGroupEdit(svg::SVGElement group) {
  if (!document_.hasDocument() || group.tryType() != svg::ElementType::G || IsLocked(group)) {
    return false;
  }
  const svg::SVGElement root = document_.document().svgElement();
  if (!IsElementOrDescendant(root, group) ||
      (editingScope_.has_value() && !IsElementOrDescendant(*editingScope_, group)) ||
      editingScope_ == group) {
    return false;
  }

  editingScope_ = group;
  clearSelection();
  return true;
}

bool EditorApp::exitGroupEdit() {
  if (!editingScope_.has_value()) {
    return false;
  }
  const svg::SVGElement exited = *editingScope_;
  std::optional<svg::SVGElement> parent = exited.parentElement();
  editingScope_.reset();
  while (parent.has_value() && parent->tryType() != svg::ElementType::G) {
    parent = parent->parentElement();
  }
  if (parent.has_value()) {
    editingScope_ = parent;
  }
  setSelection(exited);
  return true;
}

bool EditorApp::isElementInEditingScope(const svg::SVGElement& element) const {
  return !editingScope_.has_value() ||
         (*editingScope_ != element && IsElementOrDescendant(*editingScope_, element));
}

bool EditorApp::setAttributeOnSelection(std::string_view attrName, std::string_view attrValue) {
  if (selection_.empty()) {
    return false;
  }

  for (const svg::SVGElement& element : selection_) {
    applyMutation(
        EditorCommand::SetAttributeCommand(element, std::string(attrName), std::string(attrValue)));
  }
  return true;
}

bool EditorApp::setStylePropertyOnSelection(std::string_view propertyName,
                                            std::string_view propertyValue) {
  const std::pair<std::string_view, std::string_view> property{propertyName, propertyValue};
  return setStylePropertiesOnSelection(std::span(&property, 1));
}

bool EditorApp::setStylePropertiesOnSelection(
    std::span<const std::pair<std::string_view, std::string_view>> properties) {
  if (selection_.empty() || properties.empty()) {
    return false;
  }

  bool queuedMutation = false;
  for (const svg::SVGElement& element : selection_) {
    std::optional<std::string> mergedStyle = document_.queue().pendingStyleAttribute(element);
    if (!mergedStyle.has_value()) {
      const std::optional<RcString> styleAttribute = element.getAttribute("style");
      mergedStyle = styleAttribute ? std::string(*styleAttribute) : std::string();
    }
    for (const auto& [name, value] : properties) {
      mergedStyle = MergeStyleProperty(*mergedStyle, name, value);
      if (!mergedStyle) {
        break;
      }
    }
    if (mergedStyle) {
      applyMutation(EditorCommand::SetAttributeCommand(element, "style", *mergedStyle));
      queuedMutation = true;
    }
  }
  return queuedMutation;
}

bool EditorApp::setStrokeWidthOnSelection(double strokeWidth) {
  const double clampedStrokeWidth = std::max(0.0, strokeWidth);
  return setStylePropertyOnSelection("stroke-width",
                                     donner::detail::FormatNumberForSVG(clampedStrokeWidth));
}

void EditorApp::setActiveStrokeWidth(double strokeWidth) {
  activePaintStyle_.strokeWidth = Lengthd(std::max(0.0, strokeWidth));
}

bool EditorApp::setActiveStrokeWidthFromText(std::string_view value) {
  // Whitespace before the number is not part of the value, as in CSS.
  const auto strokeWidth = parser::NumberParser::Parse(StringUtils::TrimWhitespace(value));
  if (!strokeWidth.hasResult()) {
    return false;
  }
  setActiveStrokeWidth(strokeWidth.result().number);
  return true;
}

PathOperationAvailability EditorApp::pathOperationAvailability(PathOperationKind operation) const {
  if (!document_.hasDocument()) {
    return {.canApply = false, .reason = "No SVG document is loaded"};
  }

  if (document_.hasPendingMutations()) {
    return {.canApply = false, .reason = "Document edits are still applying"};
  }

  if (selection_.size() < 2u) {
    return {.canApply = false, .reason = "Select at least two path-convertible elements"};
  }

  const std::vector<svg::SVGElement> selected =
      SortSelectionByPaintOrder(document_.document(), selection_);
  if (selected.size() != selection_.size()) {
    return {.canApply = false, .reason = "Selection includes detached geometry"};
  }

  const PathOperationSelection pathSelection = CollectPathOperationSelection(selected);
  if (pathSelection.inputs.size() != selection_.size()) {
    return {.canApply = false, .reason = "Selection includes unsupported or empty geometry"};
  }

  if (operation == PathOperationKind::Intersect &&
      !InputIntersectionBounds(pathSelection).has_value()) {
    return {.canApply = false, .reason = "Selected path bounds do not overlap"};
  }

  return {.canApply = true};
}

bool EditorApp::applyPathOperation(PathOperationKind operation) {
  const PathOperationAvailability availability = pathOperationAvailability(operation);
  if (!availability.canApply) {
    return false;
  }

  svg::SVGDocument& document = document_.document();
  const std::vector<svg::SVGElement> selected = SortSelectionByPaintOrder(document, selection_);
  if (selected.size() != selection_.size()) {
    return false;
  }

  const PathOperationSelection pathSelection = CollectPathOperationSelection(selected);
  const std::vector<PathBooleanInput> booleanInputs =
      InputsForEditorOperation(operation, pathSelection);
  const PathBooleanResult booleanResult = ApplyPathBoolean(
      BooleanOpForEditorOperation(operation), booleanInputs, EditorPathBooleanOptions());
  if (booleanResult.status != PathBooleanStatus::Ok || booleanResult.paths.empty()) {
    return false;
  }

  const Path resultDocumentSpline = CombineBooleanPaths(booleanResult.paths);
  if (resultDocumentSpline.empty()) {
    return false;
  }
  if (!PathOperationResultFitsInputBounds(resultDocumentSpline, pathSelection)) {
    return false;
  }

  const svg::SVGElement baseElement = BaseElementForPathOperation(operation, selected);
  svg::SVGElement parent = baseElement.parentElement().value_or(document.svgElement());
  Transform2d parentFromDocument;
  if (parent.isa<svg::SVGGraphicsElement>()) {
    const Transform2d documentFromParent =
        parent.cast<svg::SVGGraphicsElement>().elementFromWorld();
    parentFromDocument = documentFromParent.inverse();
  }

  const Path resultSpline = TransformPath(resultDocumentSpline, parentFromDocument);
  const RcString resultPathData = resultSpline.toSVGPathData();
  svg::SVGPathElement resultPath = svg::SVGPathElement::Create(document);
  resultPath.setAttribute("d", std::string_view(resultPathData));
  CopyPathOperationStyle(baseElement, resultPath);

  if (document.hasSourceStore()) {
    UndoSnapshot before = captureDocumentSourceSnapshot(baseElement, document.source());
    before.selectionTargets = CaptureSelectionTargets(selected);
    pendingDocumentSourceUndo_ = PendingDocumentSourceUndo{
        .label = "Path operation",
        .before = std::move(before),
    };
  }

  std::optional<svg::SVGElement> referenceElement;
  if (const std::optional<svg::SVGElement> selectedParent = baseElement.parentElement();
      selectedParent.has_value() && *selectedParent == parent) {
    referenceElement = baseElement;
  }

  applyMutation(EditorCommand::InsertElementCommand(parent, resultPath, referenceElement));
  for (const svg::SVGElement& element : selected) {
    applyMutation(EditorCommand::DeleteElementCommand(element));
  }
  setSelection(resultPath);
  return true;
}

PathOperationAvailability EditorApp::compoundPathUnbundleAvailability(
    std::optional<svg::SVGElement> target) const {
  if (!document_.hasDocument()) {
    return {.canApply = false, .reason = "No SVG document is loaded"};
  }

  if (document_.hasPendingMutations()) {
    return {.canApply = false, .reason = "Document edits are still applying"};
  }

  std::optional<svg::SVGElement> resolvedTarget = ResolveCompoundPathUnbundleTarget(*this, target);
  if (!resolvedTarget.has_value()) {
    return {.canApply = false, .reason = "Select one compound path"};
  }

  if (!resolvedTarget->isa<svg::SVGPathElement>()) {
    return {.canApply = false, .reason = "Target is not a path"};
  }

  if (!resolvedTarget->parentElement().has_value()) {
    return {.canApply = false, .reason = "Target path is detached"};
  }

  const svg::SVGPathElement pathElement = resolvedTarget->cast<svg::SVGPathElement>();
  const std::optional<Path> spline = pathElement.computedSpline();
  if (!spline.has_value() || spline->empty()) {
    return {.canApply = false, .reason = "Path has no geometry"};
  }

  const CompoundPathSplit split = SplitCompoundPathIntoContours(*spline);
  if (split.components.size() < 2u) {
    return {.canApply = false, .reason = "Path has one contour"};
  }

  return {.canApply = true};
}

bool EditorApp::unbundleCompoundPath(std::optional<svg::SVGElement> target) {
  const PathOperationAvailability availability = compoundPathUnbundleAvailability(target);
  if (!availability.canApply) {
    return false;
  }

  svg::SVGDocument& document = document_.document();
  std::optional<svg::SVGElement> resolvedTarget = ResolveCompoundPathUnbundleTarget(*this, target);
  if (!resolvedTarget.has_value() || !resolvedTarget->isa<svg::SVGPathElement>()) {
    return false;
  }

  const svg::SVGPathElement sourcePath = resolvedTarget->cast<svg::SVGPathElement>();
  const std::optional<Path> sourceSpline = sourcePath.computedSpline();
  if (!sourceSpline.has_value()) {
    return false;
  }

  const CompoundPathSplit split = SplitCompoundPathIntoContours(*sourceSpline);
  if (split.components.size() < 2u) {
    return false;
  }

  svg::SVGElement parent = sourcePath.parentElement().value_or(document.svgElement());
  std::vector<svg::SVGElement> replacementSelection;
  replacementSelection.reserve(split.components.size());

  if (document.hasSourceStore()) {
    UndoSnapshot before = captureDocumentSourceSnapshot(sourcePath, document.source());
    const std::array<svg::SVGElement, 1> sourceSelection = {sourcePath};
    before.selectionTargets = CaptureSelectionTargets(sourceSelection);
    pendingDocumentSourceUndo_ = PendingDocumentSourceUndo{
        .label = "Unbundle compound path",
        .before = std::move(before),
    };
  }

  for (const Path& component : split.components) {
    svg::SVGPathElement replacement = svg::SVGPathElement::Create(document);
    const RcString pathData = component.toSVGPathData();
    replacement.setAttribute("d", std::string_view(pathData));
    CopyUnbundleAttributes(sourcePath, replacement);
    replacementSelection.push_back(replacement);
    applyMutation(EditorCommand::InsertElementCommand(parent, replacement, sourcePath));
  }
  applyMutation(EditorCommand::DeleteElementCommand(sourcePath));

  setSelection(std::move(replacementSelection));
  return true;
}

void EditorApp::recordDocumentSourceUndoOnNextFlush(std::string label,
                                                    svg::SVGElement anchorElement,
                                                    std::string beforeSource,
                                                    bool preserveSelection) {
  pendingDocumentSourceUndo_ = PendingDocumentSourceUndo{
      .label = std::move(label),
      .before = captureDocumentSourceSnapshot(anchorElement, beforeSource),
  };
  if (preserveSelection) {
    pendingDocumentSourceUndo_->before.selectionTargets = CaptureSelectionTargets(selection_);
  }
}

void EditorApp::refreshFirstSelectionCache() {
  if (selection_.empty()) {
    cachedFirstSelection_.reset();
  } else {
    cachedFirstSelection_ = selection_.front();
    rememberSelectionPaint();
  }
}

void EditorApp::rememberSelectionPaint() {
  if (selection_.empty()) {
    return;
  }
  const svg::SVGElement& selected = selection_.front();
  selected.withWriteAccess([this, &selected](svg::DocumentWriteAccess&, EntityHandle) {
    if (!selected.isa<svg::SVGGraphicsElement>()) {
      return;
    }
    const svg::PropertyRegistry& style = selected.getComputedStyle();
    const css::RGBA currentColor = style.color.get().value().resolve(css::RGBA(0, 0, 0, 255), 1.0f);
    activePaintStyle_.fill = AuthoringPaintValue(style.fill.get().value(), currentColor);
    activePaintStyle_.stroke = AuthoringPaintValue(style.stroke.get().value(), currentColor);
    activePaintStyle_.strokeWidth = style.strokeWidth.get().value();
  });
}

void EditorApp::undo() {
  auto snapshot = undoTimeline_.undo();
  if (!snapshot.has_value()) {
    return;
  }

  if (snapshot->kind == UndoSnapshot::Kind::DocumentSource) {
    pendingTransformWritebacks_.clear();
    pendingElementRemoveWritebacks_.clear();
  }
  ApplyTimelineSnapshot(*this, document_, *snapshot);
}

void EditorApp::redo() {
  auto snapshot = undoTimeline_.redo();
  if (!snapshot.has_value()) {
    return;
  }

  if (snapshot->kind == UndoSnapshot::Kind::DocumentSource) {
    pendingTransformWritebacks_.clear();
    pendingElementRemoveWritebacks_.clear();
  }
  ApplyTimelineSnapshot(*this, document_, *snapshot);
}

std::optional<svg::SVGGraphicsElement> EditorApp::hitTest(const Vector2d& documentPoint) {
  if (!document_.hasDocument()) {
    return std::nullopt;
  }

  // Rebuild the DonnerController whenever the document version advances
  // past the version we built it for. The controller copies the SVGDocument
  // handle (which internally shares the registry), so reconstruction is
  // cheap relative to a full re-parse.
  const auto currentVersion = document_.currentFrameVersion();
  if (!controller_.has_value() || controllerVersion_ != currentVersion) {
    controller_.emplace(document_.document());
    controllerVersion_ = currentVersion;
  }

  if (!editingScope_.has_value()) {
    return controller_->findIntersecting(documentPoint, svg::HitTestMode::EditorSelection);
  }
  for (const svg::SVGGraphicsElement& hit :
       controller_->findAllIntersecting(documentPoint, svg::HitTestMode::EditorSelection)) {
    if (isElementInEditingScope(hit)) {
      return hit;
    }
  }
  return std::nullopt;
}

std::vector<svg::SVGGraphicsElement> EditorApp::hitTestRect(const Box2d& documentRect) {
  std::vector<svg::SVGGraphicsElement> hits;
  if (!document_.hasDocument()) {
    return hits;
  }

  // Walk the live document and collect every geometry element whose filled or stroked path
  // intersects the marquee rect. We don't go through `DonnerController` because it's point-only;
  // the linear walk is simple and fine for typical editor workloads.
  //
  // §concurrent-dom: the editor keeps the live document in ConcurrentDom, so this UI-thread walk
  // needs a scoped access guard or its DOM reads (isa / firstChild / nextSibling) trip the
  // `ElementAnchor` release assertion. GeometryIntersectsRect() calls worldBounds(), which lazily
  // computes shape state under *write* access, so the whole traversal takes one coarse write guard.
  svg::SVGDocument doc = document_.document();
  doc.withWriteAccess([&](svg::DocumentWriteAccess&) {
    const svg::SVGElement root = editingScope_.value_or(doc.svgElement());
    auto visit = [&](const svg::SVGGraphicsElement& element) {
      if (element.isa<svg::SVGGeometryElement>()) {
        if (GeometryIntersectsRect(element.cast<svg::SVGGeometryElement>(), documentRect)) {
          hits.push_back(element);
        }
      } else if (element.isa<svg::SVGTextElement>()) {
        if (TextIntersectsRect(element.cast<svg::SVGTextElement>(), documentRect)) {
          hits.push_back(element);
        }
      } else if (element.isa<svg::SVGImageElement>()) {
        if (ImageIntersectsRect(element.cast<svg::SVGImageElement>(), documentRect)) {
          hits.push_back(element);
        }
      }
    };
    ForEachSelectableElement(root, visit);
  });
  return hits;
}

std::vector<svg::SVGElement> EditorApp::selectableElements() {
  std::vector<svg::SVGElement> selectable;
  if (!document_.hasDocument()) {
    return selectable;
  }

  // Mirror `hitTestRect`'s traversal exactly so the "Select All" set and marquee selection agree
  // on what is selectable: every geometry element and `<text>` root in the tree, in document
  // order. Non-selectable nodes (`<defs>`, gradients, plain containers, XML text nodes) are
  // skipped by `ForEachSelectableElement`.
  //
  // §concurrent-dom: like `hitTestRect`, the DOM reads (isa / firstChild / nextSibling) need a
  // scoped access guard against the live ConcurrentDom document.
  svg::SVGDocument doc = document_.document();
  doc.withWriteAccess([&](svg::DocumentWriteAccess&) {
    const svg::SVGElement root = editingScope_.value_or(doc.svgElement());
    auto visit = [&](const svg::SVGGraphicsElement& element) { selectable.emplace_back(element); };
    ForEachSelectableElement(root, visit);
  });
  return selectable;
}

}  // namespace donner::editor
