#include "donner/editor/SelectionAabb.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "donner/base/Path.h"
#include "donner/base/Transform.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/core/NonScalingStroke.h"
#include "donner/svg/core/Stroke.h"
#include "donner/svg/core/VectorEffect.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {

namespace {

/// Subtree roots whose descendants are never part of the rendered tree
/// (resource-only containers, CSS stylesheets, etc.). Skipping them
/// prevents chrome from decorating hidden shapes that belong to
/// paint-servers or clip/mask definitions.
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

bool HasLiveSvgTreeComponents(const svg::SVGElement& element) {
  return xml::XMLNode::TryCast(element.entityHandle()).has_value() && element.tryType().has_value();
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
    case svg::StrokeLinejoin::Miter:
    case svg::StrokeLinejoin::Arcs: return LineJoin::Miter;
    case svg::StrokeLinejoin::MiterClip: return LineJoin::MiterClip;
    case svg::StrokeLinejoin::Round: return LineJoin::Round;
    case svg::StrokeLinejoin::Bevel: return LineJoin::Bevel;
  }
  return LineJoin::Miter;
}

/// Serializes \p identifier as a CSS identifier, per CSS Syntax Level 3 "serialize an
/// identifier".
///
/// An SVG id is an arbitrary string, but a selector gives several characters meaning: `pat.a`
/// parses as id `pat` with class `a`, and `1foo` is not a parseable identifier at all. Every
/// character outside `[A-Za-z0-9_-]` and the non-ASCII range is emitted as a hex escape, as is a
/// leading digit (or a digit after a leading hyphen), which makes the result parse back to exactly
/// the input string.
std::string SerializeCssIdentifier(std::string_view identifier) {
  const auto appendHexEscape = [](std::string& out, unsigned char c) {
    char buffer[8] = {};
    std::snprintf(buffer, sizeof(buffer), "\\%x ", c);
    out += buffer;
  };

  std::string result;
  result.reserve(identifier.size());
  for (size_t i = 0; i < identifier.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(identifier[i]);
    const bool isDigit = c >= '0' && c <= '9';
    const bool bare = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isDigit || c == '_' ||
                      c == '-' || c >= 0x80;
    const bool leadingDigit = isDigit && (i == 0 || (i == 1 && identifier[0] == '-'));
    if (bare && !leadingDigit) {
      result += static_cast<char>(c);
    } else {
      appendHexEscape(result, c);
    }
  }

  return result;
}

/// Returns whether a `<pattern>` paints \p style's stroke, which keeps the stroke in local space
/// even under an anisotropic CTM. Same-document references only: an external reference cannot be
/// resolved here, and is treated as not a pattern.
bool StrokeIsPatternPainted(const svg::PropertyRegistry& style, svg::SVGElement element) {
  const svg::PaintServer stroke = style.stroke.get().value();
  const auto* reference = std::get_if<svg::PaintServer::ElementReference>(&stroke.value);
  if (reference == nullptr || reference->reference.isExternal()) {
    return false;
  }

  const std::string_view fragment = reference->reference.fragment();
  if (fragment.empty()) {
    return false;
  }

  const std::optional<svg::SVGElement> target =
      element.ownerDocument().querySelector("#" + SerializeCssIdentifier(fragment));
  return target.has_value() && target->tryType() == svg::ElementType::Pattern;
}

/// Resolves how \p element's stroke is realized under \p documentFromElement. @see
/// donner::svg::NonScalingStrokeMode.
svg::NonScalingStrokeMode ElementStrokeMode(const svg::PropertyRegistry& style,
                                            const svg::SVGElement& element,
                                            const Transform2d& documentFromElement,
                                            bool geometryMustStayLocal) {
  return svg::ResolveNonScalingStrokeMode(
      style.vectorEffect.getOr(svg::VectorEffect::None), documentFromElement,
      geometryMustStayLocal || StrokeIsPatternPainted(style, element));
}

std::optional<svg::SVGElement> SafeFirstChild(const svg::SVGElement& element) {
  if (!HasLiveSvgTreeComponents(element)) {
    return std::nullopt;
  }

  return element.firstChild();
}

std::optional<svg::SVGElement> SafeNextSibling(const svg::SVGElement& element) {
  if (!xml::XMLNode::TryCast(element.entityHandle()).has_value()) {
    return std::nullopt;
  }

  return element.nextSibling();
}

void CollectRenderableGeometryImpl(const svg::SVGElement& root,
                                   std::vector<svg::SVGGeometryElement>& out,
                                   bool allowDefinitionRoot = false) {
  if (!HasLiveSvgTreeComponents(root)) {
    return;
  }

  if (IsNonRenderedContainer(root.type()) &&
      !(allowDefinitionRoot && root.type() == svg::ElementType::Symbol)) {
    return;
  }
  if (root.isa<svg::SVGGeometryElement>()) {
    out.push_back(root.cast<svg::SVGGeometryElement>());
    // Geometry elements have no graphical children worth descending into
    // for outline purposes - stop here.
    return;
  }
  for (auto child = SafeFirstChild(root); child.has_value();) {
    svg::SVGElement current = *child;
    child = SafeNextSibling(current);
    CollectRenderableGeometryImpl(current, out);
  }
}

void CollectRenderableTextRootsImpl(const svg::SVGElement& root,
                                    std::vector<svg::SVGTextElement>& out,
                                    bool allowDefinitionRoot = false) {
  if (!HasLiveSvgTreeComponents(root)) {
    return;
  }

  if (IsNonRenderedContainer(root.type()) &&
      !(allowDefinitionRoot && root.type() == svg::ElementType::Symbol)) {
    return;
  }
  if (root.isa<svg::SVGTextElement>()) {
    out.push_back(root.cast<svg::SVGTextElement>());
    // Text content (tspans) contributes chrome through its root - stop here.
    return;
  }
  if (root.isa<svg::SVGGeometryElement>() || root.isa<svg::SVGImageElement>()) {
    return;
  }
  for (auto child = SafeFirstChild(root); child.has_value();) {
    svg::SVGElement current = *child;
    child = SafeNextSibling(current);
    CollectRenderableTextRootsImpl(current, out);
  }
}

void CollectRenderableImagesImpl(const svg::SVGElement& root,
                                 std::vector<svg::SVGImageElement>& out,
                                 bool allowDefinitionRoot = false) {
  if (!HasLiveSvgTreeComponents(root)) {
    return;
  }

  if (IsNonRenderedContainer(root.type()) &&
      !(allowDefinitionRoot && root.type() == svg::ElementType::Symbol)) {
    return;
  }
  if (root.isa<svg::SVGImageElement>()) {
    out.push_back(root.cast<svg::SVGImageElement>());
    return;
  }
  if (root.isa<svg::SVGGeometryElement>() || root.isa<svg::SVGTextElement>()) {
    return;
  }
  for (auto child = SafeFirstChild(root); child.has_value();) {
    svg::SVGElement current = *child;
    child = SafeNextSibling(current);
    CollectRenderableImagesImpl(current, out);
  }
}

/// Parse @p name as a plain SVG number, or nullopt when absent/malformed.
std::optional<double> ParseNumericAttribute(const svg::SVGElement& element, std::string_view name) {
  const std::optional<RcString> value = element.getAttribute(name);
  if (!value.has_value()) {
    return std::nullopt;
  }
  const auto result = ::donner::parser::NumberParser::Parse(std::string_view(*value));
  if (result.hasError()) {
    return std::nullopt;
  }
  return result.result().number;
}

/// Document-space AABB covering @p localRect mapped through @p text's
/// element transform, corner by corner.
Box2d TextWorldAabbOfLocalRect(const svg::SVGTextElement& text, const Box2d& localRect) {
  const Transform2d documentFromText = text.elementFromWorld();
  const std::array<Vector2d, 4> corners = {
      localRect.topLeft, Vector2d(localRect.bottomRight.x, localRect.topLeft.y),
      localRect.bottomRight, Vector2d(localRect.topLeft.x, localRect.bottomRight.y)};
  Box2d worldRect = Box2d::CreateEmpty(documentFromText.transformPosition(corners[0]));
  for (std::size_t i = 1; i < corners.size(); ++i) {
    worldRect.addPoint(documentFromText.transformPosition(corners[i]));
  }
  return worldRect;
}

template <typename Visitor>
void VisitRenderableUsesImpl(const svg::SVGElement& node, Visitor&& visitor) {
  if (!HasLiveSvgTreeComponents(node) || IsNonRenderedContainer(node.type())) {
    return;
  }
  if (node.isa<svg::SVGUseElement>()) {
    visitor(node);
    return;
  }
  for (auto child = SafeFirstChild(node); child; child = SafeNextSibling(*child)) {
    VisitRenderableUsesImpl(*child, visitor);
  }
}

/// Merge the document-space bounds of every renderable leaf (geometry world
/// bounds + text frame bounds) in @p root's subtree into @p merged.
void MergeRenderableWorldBounds(const svg::SVGElement& root, std::optional<Box2d>& merged) {
  const auto mergeBox = [&](const std::optional<Box2d>& box) {
    if (box) {
      merged = merged ? Box2d::Union(*merged, *box) : *box;
    }
  };
  for (const auto& geometry : CollectRenderableGeometry(root)) {
    mergeBox(GeometryWorldFrameBounds(geometry));
  }
  for (const auto& text : CollectRenderableTextRoots(root)) {
    mergeBox(TextWorldFrameBounds(text));
  }
  for (const auto& image : CollectRenderableImages(root)) {
    mergeBox(ImageWorldFrameBounds(image));
  }
  for (const Box2d& bounds : CollectRenderableUseBounds(root)) {
    mergeBox(bounds);
  }
}

bool AppendRenderableLeafBounds(const svg::SVGElement& element, bool collect,
                                std::vector<Box2d>& out) {
  std::optional<Box2d> bounds;
  if (element.isa<svg::SVGGeometryElement>()) {
    if (collect) {
      bounds = GeometryWorldFrameBounds(element.cast<svg::SVGGeometryElement>());
    }
  } else if (element.isa<svg::SVGTextElement>()) {
    if (collect) {
      bounds = TextWorldFrameBounds(element.cast<svg::SVGTextElement>());
    }
  } else if (element.isa<svg::SVGImageElement>()) {
    if (collect) {
      bounds = ImageWorldFrameBounds(element.cast<svg::SVGImageElement>());
    }
  } else if (const auto use = element.tryCast<svg::SVGUseElement>()) {
    if (collect) {
      bounds = use->worldBounds();
    }
  } else {
    return false;
  }
  if (bounds.has_value()) {
    out.push_back(*bounds);
  }
  return true;
}

void CollectStationaryBounds(const svg::SVGElement& node, std::span<const svg::SVGElement> moving,
                             std::vector<Box2d>& out) {
  if (!HasLiveSvgTreeComponents(node) || IsNonRenderedContainer(node.type()) ||
      std::ranges::find(moving, node) != moving.end()) {
    return;
  }
  if (AppendRenderableLeafBounds(node, /*collect=*/true, out)) {
    return;
  }
  for (auto child = SafeFirstChild(node); child; child = SafeNextSibling(*child)) {
    CollectStationaryBounds(*child, moving, out);
  }
}

void CollectStationaryElements(const svg::SVGElement& node, std::span<const svg::SVGElement> moving,
                               std::vector<svg::SVGElement>& out) {
  if (!HasLiveSvgTreeComponents(node) || IsNonRenderedContainer(node.type()) ||
      std::ranges::find(moving, node) != moving.end()) {
    return;
  }
  if (node.isa<svg::SVGGeometryElement>() || node.isa<svg::SVGTextElement>() ||
      node.isa<svg::SVGImageElement>() || node.isa<svg::SVGUseElement>()) {
    out.push_back(node);
    return;
  }
  for (auto child = SafeFirstChild(node); child; child = SafeNextSibling(*child)) {
    CollectStationaryElements(*child, moving, out);
  }
}

void CollectLaterRenderableBoundsImpl(const svg::SVGElement& root, const svg::SVGElement& selected,
                                      bool& afterSelected, std::vector<Box2d>& out) {
  if (!HasLiveSvgTreeComponents(root) || IsNonRenderedContainer(root.type())) {
    return;
  }
  if (root == selected) {
    afterSelected = true;
    return;
  }
  if (AppendRenderableLeafBounds(root, afterSelected, out)) {
    return;
  }

  for (auto child = SafeFirstChild(root); child.has_value();) {
    svg::SVGElement current = *child;
    child = SafeNextSibling(current);
    CollectLaterRenderableBoundsImpl(current, selected, afterSelected, out);
  }
}

}  // namespace

std::vector<svg::SVGGeometryElement> CollectRenderableGeometry(const svg::SVGElement& root) {
  std::vector<svg::SVGGeometryElement> out;
  root.withReadAccess([&out, &root](svg::DocumentReadAccess&, EntityHandle) {
    CollectRenderableGeometryImpl(root, out);
  });
  return out;
}

std::vector<svg::SVGTextElement> CollectRenderableTextRoots(const svg::SVGElement& root) {
  std::vector<svg::SVGTextElement> out;
  root.withReadAccess([&out, &root](svg::DocumentReadAccess&, EntityHandle) {
    CollectRenderableTextRootsImpl(root, out);
  });
  return out;
}

std::vector<svg::SVGImageElement> CollectRenderableImages(const svg::SVGElement& root) {
  std::vector<svg::SVGImageElement> out;
  root.withReadAccess([&out, &root](svg::DocumentReadAccess&, EntityHandle) {
    CollectRenderableImagesImpl(root, out);
  });
  return out;
}

std::vector<Box2d> CollectRenderableUseBounds(const svg::SVGElement& root) {
  std::vector<Box2d> out;
  root.withWriteAccess([&](svg::DocumentWriteAccess&, EntityHandle) {
    VisitRenderableUsesImpl(root, [&](const svg::SVGElement& element) {
      if (const auto bounds = element.cast<svg::SVGUseElement>().worldBounds()) {
        out.push_back(*bounds);
      }
    });
  });
  return out;
}

std::optional<Box2d> ImageLocalFrameBounds(const svg::SVGImageElement& image) {
  const Transform2d worldFromImage = image.elementFromWorld();
  const double det = worldFromImage.determinant();
  if (!std::isfinite(det) || det == 0.0) {
    return std::nullopt;
  }
  return image.computedBounds();
}

std::optional<Box2d> ImageWorldFrameBounds(const svg::SVGImageElement& image) {
  return image.worldBounds();
}

std::optional<Box2d> GeometryWorldFrameBounds(const svg::SVGGeometryElement& geometry) {
  std::optional<Box2d> result = geometry.worldBounds();
  const svg::PropertyRegistry style = geometry.getComputedStyle();
  if (style.stroke.get().value().is<svg::PaintServer::None>()) {
    return result;
  }

  const Transform2d documentFromGeometry = geometry.elementFromWorld();
  const svg::NonScalingStrokeMode strokeMode =
      ElementStrokeMode(style, geometry, documentFromGeometry, /*geometryMustStayLocal=*/false);
  const double strokeWidth =
      svg::EffectiveStrokeWidth(geometry.computedStrokeWidth(), strokeMode, documentFromGeometry);
  if (strokeWidth <= 0.0) {
    return result;
  }

  const std::optional<Path> spline = geometry.computedSpline();
  if (!spline.has_value() || spline->empty()) {
    return result;
  }

  StrokeStyle strokeStyle;
  strokeStyle.width = strokeWidth;
  strokeStyle.cap = ToLineCap(style.strokeLinecap.get().value());
  strokeStyle.join = ToLineJoin(style.strokeLinejoin.get().value());
  strokeStyle.miterLimit = style.strokeMiterlimit.get().value();

  // A host-space stroke is expanded after the element transform is applied, so its outline has to
  // be built from the document-space centerline; expanding in local space and transforming the
  // outline would rescale the width anisotropically and report the wrong bounds.
  const bool strokeInDocumentSpace = strokeMode == svg::NonScalingStrokeMode::HostSpace;
  const Path strokeSource =
      strokeInDocumentSpace ? spline->transformed(documentFromGeometry) : *spline;

  // World-space ink bounds are a document-space quantity, not a rasterization:
  // the outline is only used for its bounding box, so a path-local tolerance is
  // correct and keeps the reported bounds independent of the view zoom.
  const Path strokeOutline = strokeSource.strokeToFill(strokeStyle, Path::kLocalFlattenTolerance);
  if (strokeOutline.empty()) {
    return result;
  }

  const Box2d strokeBounds = strokeInDocumentSpace
                                 ? strokeOutline.bounds()
                                 : strokeOutline.transformedBounds(documentFromGeometry);
  if (result.has_value()) {
    result->addBox(strokeBounds);
  } else {
    result = strokeBounds;
  }
  return result;
}

std::optional<Box2d> TextWorldInkBounds(const svg::SVGTextElement& text) {
  const Box2d inkLocal = text.inkBoundingBox();
  if (inkLocal.isEmpty()) {
    return std::nullopt;
  }

  return TextWorldAabbOfLocalRect(text, inkLocal);
}

std::optional<Box2d> AuthoredTextBoxLocal(const svg::SVGTextElement& text) {
  const std::optional<double> boxWidth = ParseNumericAttribute(text, "data-donner-text-box-width");
  const std::optional<double> boxHeight =
      ParseNumericAttribute(text, "data-donner-text-box-height");
  if (!boxWidth.has_value() || !boxHeight.has_value()) {
    return std::nullopt;
  }

  // Legacy box text derives the frame origin from the first baseline. Newer
  // text stores its frame origin independently so a top-edge resize does not
  // move the text baseline. 16 is the CSS `font-size` initial value.
  const double fontSize = ParseNumericAttribute(text, "font-size").value_or(16.0);
  const Vector2d legacyTopLeft(ParseNumericAttribute(text, "x").value_or(0.0),
                               ParseNumericAttribute(text, "y").value_or(0.0) - fontSize);
  const Vector2d topLeft(
      ParseNumericAttribute(text, "data-donner-text-box-x").value_or(legacyTopLeft.x),
      ParseNumericAttribute(text, "data-donner-text-box-y").value_or(legacyTopLeft.y));
  return Box2d(topLeft, topLeft + Vector2d(*boxWidth, *boxHeight));
}

std::optional<Box2d> TextOccurrenceFrameLocal(
    const svg::SVGTextElement& text,
    const svg::DonnerController::TextOccurrenceGeometry& occurrence,
    const Transform2d& documentFromText) {
  std::optional<Box2d> frame = AuthoredTextBoxLocal(text);
  if (!frame && !occurrence.frame.isEmpty()) {
    frame = occurrence.frame;
  }
  if (!frame) {
    return std::nullopt;
  }
  if (!occurrence.strokePainted || occurrence.inkBounds.isEmpty()) {
    return frame;
  }
  const svg::NonScalingStrokeMode mode = svg::ResolveNonScalingStrokeMode(
      occurrence.vectorEffect, documentFromText, /*geometryMustStayLocal=*/true);
  const double width = svg::EffectiveStrokeWidth(occurrence.strokeWidth, mode, documentFromText);
  const double padding = svg::StrokeCullHalfExtent(
      width, occurrence.strokeLinecap, occurrence.strokeLinejoin, occurrence.strokeMiterlimit);
  if (width > 0.0 && std::isfinite(padding)) {
    frame->addBox(occurrence.inkBounds.inflatedBy(padding));
  }
  return frame;
}

std::optional<Box2d> TextWorldFrameBounds(const svg::SVGTextElement& text) {
  std::optional<Box2d> frameLocal = AuthoredTextBoxLocal(text);
  if (!frameLocal.has_value()) {
    const Box2d objectLocal = text.objectBoundingBox();
    if (objectLocal.isEmpty()) {
      return std::nullopt;
    }
    frameLocal = objectLocal;
  }

  const svg::PropertyRegistry style = text.getComputedStyle();
  if (!style.stroke.get().value().is<svg::PaintServer::None>()) {
    // A text stroke expands glyph outlines in local space, so it never reaches host space.
    const Transform2d documentFromText = text.elementFromWorld();
    const double strokeWidth = svg::EffectiveStrokeWidth(
        text.computedStrokeWidth(),
        ElementStrokeMode(style, text, documentFromText, /*geometryMustStayLocal=*/true),
        documentFromText);
    if (strokeWidth > 0.0) {
      const Box2d inkLocal = text.inkBoundingBox();
      if (!inkLocal.isEmpty()) {
        const double padding = svg::StrokeCullHalfExtent(
            strokeWidth, style.strokeLinecap.get().value(), style.strokeLinejoin.get().value(),
            style.strokeMiterlimit.get().value());
        if (std::isfinite(padding)) {
          frameLocal->addBox(inkLocal.inflatedBy(padding));
        }
      }
    }
  }

  return TextWorldAabbOfLocalRect(text, *frameLocal);
}

std::vector<Box2d> SnapshotSelectionWorldBounds(std::span<const svg::SVGElement> selection) {
  std::vector<Box2d> bounds;
  bounds.reserve(selection.size());
  for (const auto& element : selection) {
    // Expand each selection entry to its renderable leaves and union their
    // world bounds. For a plain geometry selection this is a single-element
    // collection that reduces to stroke-aware geometry bounds; a `<text>` root
    // reduces to its full frame; for a `<g filter>` it unions every descendant shape and
    // text run so the AABB envelopes the visible group.
    std::optional<Box2d> merged;
    element.withWriteAccess([&element, &merged](svg::DocumentWriteAccess&, EntityHandle) {
      MergeRenderableWorldBounds(element, merged);
    });
    if (merged.has_value()) {
      bounds.push_back(*merged);
    }
  }

  return bounds;
}

namespace {

struct HostStroke {
  Path centerlineInDocument;
  Path centerlineLocal;
  Transform2d documentFromGeometry;
  bool mustStayLocal;
  StrokeStyle style;
};
struct TextStroke {
  Box2d frameLocal;
  Box2d inkLocal;
  Transform2d documentFromText;
  double width;
  svg::StrokeLinecap cap;
  svg::StrokeLinejoin join;
  double miterLimit;
  bool nonScaling;
};
struct GeometryFrame {
  Path fillLocal;
  Path strokeLocal;
  Transform2d documentFromGeometry;
};
struct ImageFrame {
  Box2d frameLocal;
  Transform2d documentFromImage;
};
struct Leaf {
  Box2d bounds;
  std::optional<HostStroke> hostStroke;
  std::optional<TextStroke> textStroke;
  std::optional<GeometryFrame> geometryFrame;
  std::optional<ImageFrame> imageFrame;
};

struct ResolvedGeometryStroke {
  bool painted;
  double width;
  svg::VectorEffect vectorEffect;
  svg::StrokeLinecap cap;
  svg::StrokeLinejoin join;
  double miterLimit;
};

ResolvedGeometryStroke ResolveGeometryStroke(
    const svg::SVGGeometryElement& geometry, const svg::PropertyRegistry& style,
    const svg::DonnerController::OccurrenceComputedStyle* occurrence) {
  if (occurrence != nullptr) {
    return {occurrence->strokePainted, occurrence->strokeWidth,    occurrence->vectorEffect,
            occurrence->strokeLinecap, occurrence->strokeLinejoin, occurrence->strokeMiterlimit};
  }
  const bool strokePainted = !style.stroke.get().value().is<svg::PaintServer::None>();
  return {strokePainted,
          strokePainted ? geometry.computedStrokeWidth() : 0.0,
          style.vectorEffect.get().value(),
          style.strokeLinecap.get().value(),
          style.strokeLinejoin.get().value(),
          style.strokeMiterlimit.get().value()};
}

std::optional<Box2d> GeometryCaptureBounds(
    const svg::SVGGeometryElement& geometry, const std::optional<Path>& spline,
    const svg::DonnerController::OccurrenceComputedStyle* occurrence) {
  if (auto bounds = GeometryWorldFrameBounds(geometry)) {
    return bounds;
  }
  if (occurrence != nullptr && spline.has_value() && !spline->empty()) {
    return spline->transformedBounds(geometry.elementFromWorld());
  }
  return std::nullopt;
}

struct CapturedGeometryPath {
  std::optional<Path> spline;
  Transform2d documentFromGeometry;
  std::optional<Box2d> bounds;
};

CapturedGeometryPath ResolveCapturedGeometryPath(
    const svg::SVGGeometryElement& geometry,
    const svg::DonnerController::OccurrenceComputedStyle* occurrenceStyle,
    const svg::DonnerController::OccurrenceGeometry* occurrenceGeometry) {
  if (occurrenceGeometry != nullptr) {
    return CapturedGeometryPath{
        occurrenceGeometry->pathLocal, occurrenceGeometry->worldFromGeometry,
        occurrenceGeometry->pathLocal.transformedBounds(occurrenceGeometry->worldFromGeometry)};
  }
  const std::optional<Path> spline = geometry.computedSpline();
  return CapturedGeometryPath{spline, geometry.elementFromWorld(),
                              GeometryCaptureBounds(geometry, spline, occurrenceStyle)};
}

std::optional<Leaf> CaptureGeometryResizeLeaf(
    const svg::SVGGeometryElement& geometry, bool includeOrdinaryBounds,
    const svg::DonnerController::OccurrenceComputedStyle* occurrenceStyle = nullptr,
    const svg::DonnerController::OccurrenceGeometry* occurrenceGeometry = nullptr) {
  const CapturedGeometryPath captured =
      ResolveCapturedGeometryPath(geometry, occurrenceStyle, occurrenceGeometry);
  if (!captured.bounds.has_value()) {
    return std::nullopt;
  }
  Leaf leaf{*captured.bounds, std::nullopt, std::nullopt, std::nullopt};
  const svg::PropertyRegistry& style = geometry.getComputedStyle();
  const ResolvedGeometryStroke stroke = ResolveGeometryStroke(geometry, style, occurrenceStyle);
  if (stroke.painted && stroke.vectorEffect == svg::VectorEffect::NonScalingStroke) {
    if (captured.spline.has_value() && !captured.spline->empty()) {
      StrokeStyle strokeStyle;
      strokeStyle.width = stroke.width;
      strokeStyle.cap = ToLineCap(stroke.cap);
      strokeStyle.join = ToLineJoin(stroke.join);
      strokeStyle.miterLimit = stroke.miterLimit;
      leaf.hostStroke = HostStroke{captured.spline->transformed(captured.documentFromGeometry),
                                   *captured.spline, captured.documentFromGeometry,
                                   StrokeIsPatternPainted(style, geometry), strokeStyle};
    }
  }
  if (includeOrdinaryBounds && !leaf.hostStroke.has_value()) {
    if (captured.spline.has_value()) {
      Path outline;
      if (stroke.painted) {
        StrokeStyle strokeStyle;
        strokeStyle.width = stroke.width;
        strokeStyle.cap = ToLineCap(stroke.cap);
        strokeStyle.join = ToLineJoin(stroke.join);
        strokeStyle.miterLimit = stroke.miterLimit;
        outline = captured.spline->strokeToFill(strokeStyle, Path::kLocalFlattenTolerance);
      }
      leaf.geometryFrame =
          GeometryFrame{*captured.spline, std::move(outline), captured.documentFromGeometry};
    }
  }
  return leaf;
}

std::optional<Leaf> CaptureTextResizeLeaf(const svg::SVGTextElement& text,
                                          bool includeOrdinaryBounds) {
  const auto bounds = TextWorldFrameBounds(text);
  if (!bounds.has_value()) {
    return std::nullopt;
  }
  Leaf leaf{*bounds, std::nullopt, std::nullopt, std::nullopt};
  const auto style = text.getComputedStyle();
  const bool hasStroke = !style.stroke.get().value().is<svg::PaintServer::None>();
  if (includeOrdinaryBounds ||
      (hasStroke && style.vectorEffect.get().value() == svg::VectorEffect::NonScalingStroke)) {
    leaf.textStroke =
        TextStroke{AuthoredTextBoxLocal(text).value_or(text.objectBoundingBox()),
                   text.inkBoundingBox(),
                   text.elementFromWorld(),
                   hasStroke ? text.computedStrokeWidth() : 0.0,
                   style.strokeLinecap.get().value(),
                   style.strokeLinejoin.get().value(),
                   style.strokeMiterlimit.get().value(),
                   style.vectorEffect.get().value() == svg::VectorEffect::NonScalingStroke};
  }
  return leaf;
}

Box2d GeometryResizeBounds(const HostStroke& stroke, const Transform2d& documentFromStartDocument) {
  const Transform2d documentFromGeometry = stroke.documentFromGeometry * documentFromStartDocument;
  const Path centerline = stroke.centerlineInDocument.transformed(documentFromStartDocument);
  Box2d bounds = centerline.bounds();
  StrokeStyle style = stroke.style;
  style.width =
      svg::EffectiveStrokeWidth(style.width,
                                stroke.mustStayLocal ? svg::NonScalingStrokeMode::ScaledLocal
                                                     : svg::NonScalingStrokeMode::HostSpace,
                                documentFromGeometry);
  const Path outline = (stroke.mustStayLocal ? stroke.centerlineLocal : centerline)
                           .strokeToFill(style, Path::kLocalFlattenTolerance);
  if (!outline.empty()) {
    bounds.addBox(stroke.mustStayLocal ? outline.transformedBounds(documentFromGeometry)
                                       : outline.bounds());
  }
  return bounds;
}

Box2d TextResizeBounds(const TextStroke& stroke, const Transform2d& documentFromStartDocument) {
  const Transform2d documentFromText = stroke.documentFromText * documentFromStartDocument;
  Box2d frame = stroke.frameLocal;
  const double width =
      svg::EffectiveStrokeWidth(stroke.width,
                                stroke.nonScaling ? svg::NonScalingStrokeMode::ScaledLocal
                                                  : svg::NonScalingStrokeMode::Scaling,
                                documentFromText);
  const double padding =
      svg::StrokeCullHalfExtent(width, stroke.cap, stroke.join, stroke.miterLimit);
  if (!stroke.inkLocal.isEmpty() && width > 0.0 && std::isfinite(padding)) {
    frame.addBox(stroke.inkLocal.inflatedBy(padding));
  }
  return documentFromText.transformBox(frame);
}

Box2d ResizeLeafBounds(const Leaf& leaf, const Transform2d& documentFromStartDocument) {
  if (leaf.hostStroke.has_value()) {
    return GeometryResizeBounds(*leaf.hostStroke, documentFromStartDocument);
  }
  if (leaf.textStroke.has_value()) {
    return TextResizeBounds(*leaf.textStroke, documentFromStartDocument);
  }
  if (leaf.geometryFrame.has_value()) {
    const GeometryFrame& frame = *leaf.geometryFrame;
    const Transform2d documentFromGeometry = frame.documentFromGeometry * documentFromStartDocument;
    Box2d bounds = frame.fillLocal.transformedBounds(documentFromGeometry);
    if (!frame.strokeLocal.empty()) {
      bounds.addBox(frame.strokeLocal.transformedBounds(documentFromGeometry));
    }
    return bounds;
  }
  if (leaf.imageFrame.has_value()) {
    const ImageFrame& frame = *leaf.imageFrame;
    return (frame.documentFromImage * documentFromStartDocument).transformBox(frame.frameLocal);
  }
  return documentFromStartDocument.transformBox(leaf.bounds);
}

std::optional<Leaf> CaptureImageResizeLeaf(const svg::SVGImageElement& image,
                                           bool includeOrdinaryBounds) {
  const auto bounds = ImageWorldFrameBounds(image);
  if (!bounds.has_value()) {
    return std::nullopt;
  }
  Leaf leaf{*bounds, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
  if (includeOrdinaryBounds) {
    if (const auto local = ImageLocalFrameBounds(image); local.has_value()) {
      leaf.imageFrame = ImageFrame{*local, image.elementFromWorld()};
    }
  }
  return leaf;
}

}  // namespace

std::function<std::optional<Box2d>(const Transform2d&)> CaptureSelectionBoundsAfterAxisScale(
    const svg::SVGElement& root, bool includeOrdinaryBounds) {
  std::vector<Leaf> leaves;
  root.withWriteAccess([&](svg::DocumentWriteAccess&, EntityHandle) {
    for (const auto& geometry : CollectRenderableGeometry(root)) {
      if (auto leaf = CaptureGeometryResizeLeaf(geometry, includeOrdinaryBounds);
          leaf.has_value()) {
        leaves.push_back(std::move(*leaf));
      }
    }
    for (const auto& text : CollectRenderableTextRoots(root)) {
      if (auto leaf = CaptureTextResizeLeaf(text, includeOrdinaryBounds); leaf.has_value()) {
        leaves.push_back(std::move(*leaf));
      }
    }
    for (const auto& image : CollectRenderableImages(root)) {
      if (auto leaf = CaptureImageResizeLeaf(image, includeOrdinaryBounds); leaf.has_value()) {
        leaves.push_back(std::move(*leaf));
      }
    }
    for (const Box2d& useBounds : CollectRenderableUseBounds(root)) {
      leaves.push_back(Leaf{useBounds, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    }
  });
  if (!includeOrdinaryBounds && std::ranges::none_of(leaves, [](const Leaf& leaf) {
        return leaf.hostStroke.has_value() || leaf.textStroke.has_value();
      })) {
    return {};
  }
  return [leaves = std::move(leaves)](const Transform2d& documentFromStartDocument) {
    std::optional<Box2d> merged;
    for (const Leaf& leaf : leaves) {
      const Box2d bounds = ResizeLeafBounds(leaf, documentFromStartDocument);
      if (merged.has_value()) {
        merged->addBox(bounds);
      } else {
        merged = bounds;
      }
    }
    return merged;
  };
}

std::vector<Box2d> SnapshotSelectionWorldBoundsTransformed(
    std::span<const svg::SVGElement> selection, const Transform2d& documentFromSourceDocument) {
  std::vector<Box2d> result;
  result.reserve(selection.size());
  for (const svg::SVGElement& element : selection) {
    const auto evaluate =
        CaptureSelectionBoundsAfterAxisScale(element, /*includeOrdinaryBounds=*/true);
    if (const auto bounds = evaluate(documentFromSourceDocument)) {
      result.push_back(*bounds);
    }
  }
  return result;
}

std::optional<Box2d> OccurrenceGeometryBounds(svg::DonnerController& controller,
                                              const svg::SVGGraphicsElement& use,
                                              const svg::SVGElement& selected) {
  std::vector<svg::SVGGeometryElement> geometries;
  CollectRenderableGeometryImpl(selected, geometries, /*allowDefinitionRoot=*/true);
  std::vector<svg::SVGElement> elements(geometries.begin(), geometries.end());
  const auto occurrenceGeometries = controller.occurrenceGeometries(use, elements);
  std::optional<Box2d> merged;
  for (std::size_t i = 0; i < geometries.size(); ++i) {
    for (const auto& occurrence : occurrenceGeometries[i]) {
      const auto leaf = CaptureGeometryResizeLeaf(geometries[i], /*includeOrdinaryBounds=*/true,
                                                  &occurrence.style, &occurrence);
      if (!leaf) {
        continue;
      }
      const Box2d bounds = ResizeLeafBounds(*leaf, Transform2d());
      merged = merged ? std::make_optional(Box2d::Union(*merged, bounds)) : bounds;
    }
  }
  return merged;
}

std::vector<Box2d> SnapshotSelectionWorldBoundsForUse(
    std::span<const svg::SVGElement> selection, svg::SVGGraphicsElement use,
    const Transform2d& documentFromSourceDocument) {
  svg::DonnerController controller(use.ownerDocument());
  std::vector<Box2d> result;
  result.reserve(selection.size());
  for (const svg::SVGElement& selected : selection) {
    std::optional<Box2d> merged;
    const auto merge = [&](const std::optional<Box2d>& bounds) {
      if (bounds) {
        merged = merged ? std::make_optional(Box2d::Union(*merged, *bounds)) : bounds;
      }
    };
    merge(OccurrenceGeometryBounds(controller, use, selected));
    std::vector<svg::SVGTextElement> textRoots;
    CollectRenderableTextRootsImpl(selected, textRoots, /*allowDefinitionRoot=*/true);
    for (const svg::SVGTextElement& text : textRoots) {
      if (const auto occurrence = controller.textOccurrenceGeometry(use, text); occurrence) {
        const Transform2d documentFromText = text.elementFromWorld() * documentFromSourceDocument;
        if (const auto frame = TextOccurrenceFrameLocal(text, *occurrence, documentFromText)) {
          merge(documentFromText.transformBox(*frame));
        }
      }
    }
    std::vector<svg::SVGImageElement> images;
    CollectRenderableImagesImpl(selected, images, /*allowDefinitionRoot=*/true);
    for (const svg::SVGImageElement& image : images) {
      merge(CaptureSelectionBoundsAfterAxisScale(
          image, /*includeOrdinaryBounds=*/true)(documentFromSourceDocument));
    }
    std::vector<svg::SVGElement> nestedUses;
    selected.withReadAccess([&](svg::DocumentReadAccess&, EntityHandle) {
      VisitRenderableUsesImpl(
          selected, [&](const svg::SVGElement& element) { nestedUses.push_back(element); });
    });
    for (const auto& bounds : controller.occurrenceWorldBounds(use, nestedUses)) {
      merge(bounds);
    }
    if (merged) {
      result.push_back(*merged);
    }
  }
  return result;
}

Path SnapshotXrayOutlineForOccurrence(svg::SVGGraphicsElement use, const svg::SVGElement& selected,
                                      const Transform2d& documentFromSourceDocument) {
  svg::DonnerController controller(use.ownerDocument());
  const std::span<const svg::SVGElement> selection(&selected, 1);
  const auto occurrences = controller.occurrenceGeometries(use, selection);
  PathBuilder outline;
  if (!occurrences.front().empty()) {
    for (const auto& rendered : occurrences.front()) {
      outline.addPath(rendered.pathLocal.transformed(rendered.worldFromGeometry));
    }
  } else {
    for (const auto& box :
         SnapshotSelectionWorldBoundsForUse(selection, use, documentFromSourceDocument)) {
      outline.addRect(box);
    }
  }
  return outline.build();
}

Path SnapshotXrayOutlineForUse(svg::SVGUseElement use) {
  if (const auto reference = use.instanceReference()) {
    return SnapshotXrayOutlineForOccurrence(use.cast<svg::SVGGraphicsElement>(), reference->source,
                                            reference->instanceFromSource);
  }
  return {};
}

std::vector<Box2d> SnapshotSelectionOccludingWorldBounds(
    std::span<const svg::SVGElement> selection) {
  if (selection.size() != 1u) {
    return {};
  }

  svg::SVGElement selected = selection.front();
  return selected.withWriteAccess(
      [&selected](svg::DocumentWriteAccess&, EntityHandle) -> std::vector<Box2d> {
        if (!HasLiveSvgTreeComponents(selected)) {
          return {};
        }

        const svg::SVGElement root = selected.ownerDocument().svgElement();
        std::vector<Box2d> laterBounds;
        bool afterSelected = false;
        CollectLaterRenderableBoundsImpl(root, selected, afterSelected, laterBounds);
        return laterBounds;
      });
}

std::optional<Box2d> SnapshotStationaryScopeBounds(const svg::SVGElement& scope,
                                                   std::span<const svg::SVGElement> moving) {
  std::vector<Box2d> bounds;
  scope.withWriteAccess([&](svg::DocumentWriteAccess&, EntityHandle) {
    CollectStationaryBounds(scope, moving, bounds);
  });
  if (bounds.empty()) {
    return std::nullopt;
  }
  Box2d combined = bounds.front();
  for (const auto& box : std::span(bounds).subspan(1)) {
    combined.addBox(box);
  }
  return combined;
}

std::vector<std::optional<Box2d>> SnapshotStationaryScopeBoundsForUse(
    const svg::SVGElement& scope, std::span<const svg::SVGElement> moving,
    const svg::SVGGraphicsElement& use) {
  std::vector<svg::SVGElement> elements;
  scope.withReadAccess([&](svg::DocumentReadAccess&, EntityHandle) {
    CollectStationaryElements(scope, moving, elements);
  });
  svg::SVGElement scopeHandle = scope;
  return svg::DonnerController(scopeHandle.ownerDocument())
      .sharedOccurrenceWorldBounds(use, elements);
}

void PromoteSelectionBoundsIfReady(SelectionBoundsCache& cache, std::uint64_t displayedDocVersion) {
  if (cache.pendingVersion != displayedDocVersion) {
    return;
  }

  cache.displayedBoundsDoc = cache.pendingBoundsDoc;
  cache.displayedOccludingBoundsDoc = cache.pendingOccludingBoundsDoc;
  cache.pendingBoundsDoc.clear();
  cache.pendingOccludingBoundsDoc.clear();
  cache.pendingVersion = 0;
}

void RefreshSelectionBoundsCache(SelectionBoundsCache& cache,
                                 std::span<const svg::SVGElement> selection,
                                 std::uint64_t currentDocVersion,
                                 std::uint64_t displayedDocVersion) {
  cache.lastSelection.assign(selection.begin(), selection.end());
  cache.lastRefreshVersion = currentDocVersion;
  cache.pendingBoundsDoc = SnapshotSelectionWorldBounds(selection);
  cache.pendingOccludingBoundsDoc = SnapshotSelectionOccludingWorldBounds(selection);
  cache.pendingVersion = currentDocVersion;

  if (selection.empty()) {
    cache.displayedBoundsDoc.clear();
    cache.displayedOccludingBoundsDoc.clear();
  }

  PromoteSelectionBoundsIfReady(cache, displayedDocVersion);
}

}  // namespace donner::editor
