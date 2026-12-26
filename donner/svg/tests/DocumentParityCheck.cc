#include "donner/svg/tests/DocumentParityCheck.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/FormatNumber.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/renderer/tests/ComputedStyleSnapshot.h"

namespace donner::svg::tests {
namespace {

using xml::XMLAttributeSourceLocation;
using xml::XMLNode;
using xml::XMLQualifiedName;
using xml::XMLQualifiedNameRef;

struct SVGElementAccessor : public SVGElement {
  static std::optional<SVGElement> TryFromEntity(EntityHandle handle) {
    if (!handle.valid() || !handle.all_of<components::ElementTypeComponent>()) {
      return std::nullopt;
    }
    return CreateFromEntityHandle(handle);
  }
};

void Record(ParityReport& report, ParityMismatchCategory category, std::string path,
            std::string detail) {
  report.mismatches.push_back(ParityMismatch{
      .category = category,
      .path = std::move(path),
      .detail = std::move(detail),
  });
}

std::string FormatRange(const std::optional<SourceRange>& range) {
  if (!range) {
    return "<none>";
  }
  std::ostringstream os;
  os << "[" << range->start.offset.value_or(0) << "," << range->end.offset.value_or(0) << ")";
  return os.str();
}

std::string FormatAttrLocation(const std::optional<XMLAttributeSourceLocation>& loc) {
  if (!loc) {
    return "<none>";
  }
  std::ostringstream os;
  os << "full=" << FormatRange(loc->fullRange) << " val=" << FormatRange(loc->valueRange)
     << " quote=" << loc->quote;
  return os.str();
}

bool RangeInBounds(const std::optional<SourceRange>& range, std::size_t sourceSize) {
  if (!range) {
    return true;
  }
  if (!range->start.offset || !range->end.offset) {
    return false;
  }
  return *range->start.offset <= *range->end.offset && *range->end.offset <= sourceSize;
}

bool RangesHaveSameByteOffsets(const std::optional<SourceRange>& a,
                               const std::optional<SourceRange>& b) {
  if (a.has_value() != b.has_value()) {
    return false;
  }
  if (!a) {
    return true;
  }
  return a->start.offset == b->start.offset && a->end.offset == b->end.offset;
}

/// Logical child entry for tree and text comparison: consecutive `Data` nodes are coalesced into
/// one run because DOM insertions can leave adjacent text nodes that serialize identically to one.
struct LogicalChild {
  XMLNode::Type type = XMLNode::Type::Data;
  std::vector<XMLNode> rawNodes;
  std::string coalescedText;
};

void CheckChildTreeLinks(const XMLNode& parent, const XMLNode& child,
                         const std::optional<XMLNode>& prev, const std::string& path,
                         ParityReport& report) {
  if (child.parentElement() != parent) {
    Record(report, ParityMismatchCategory::Tree, path,
           "child parentElement() does not point back to parent");
  }
  if (child.previousSibling() != prev) {
    Record(report, ParityMismatchCategory::Tree, path,
           "child previousSibling() disagrees with forward sibling chain");
  }
}

void AppendOrCoalesceChild(const XMLNode& child, std::vector<LogicalChild>& result) {
  if (child.type() == XMLNode::Type::Data && !result.empty() &&
      result.back().type == XMLNode::Type::Data) {
    result.back().rawNodes.push_back(child);
    if (const auto val = child.value()) {
      result.back().coalescedText.append(val->str());
    }
    return;
  }

  LogicalChild entry;
  entry.type = child.type();
  entry.rawNodes.push_back(child);
  if (const auto val = child.value()) {
    entry.coalescedText = val->str();
  }
  result.push_back(std::move(entry));
}

std::vector<LogicalChild> CollectLogicalChildren(const XMLNode& parent, const std::string& path,
                                                 ParityReport& report, bool checkLinks) {
  std::vector<LogicalChild> result;
  std::optional<XMLNode> prev;
  for (std::optional<XMLNode> child = parent.firstChild(); child; child = child->nextSibling()) {
    if (checkLinks) {
      CheckChildTreeLinks(parent, *child, prev, path, report);
    }
    prev = child;
    AppendOrCoalesceChild(*child, result);
  }
  if (checkLinks && parent.lastChild() != prev) {
    Record(report, ParityMismatchCategory::Tree, path,
           "parent lastChild() disagrees with final sibling in chain");
  }
  return result;
}

std::vector<std::pair<std::string, std::string>> SortedXmlAttributes(const XMLNode& node) {
  std::vector<std::pair<std::string, std::string>> attrs;
  for (const XMLQualifiedNameRef& name : node.attributes()) {
    const auto val = node.getAttribute(name);
    attrs.emplace_back(name.toString(), val ? val->str() : std::string("<missing>"));
  }
  std::sort(attrs.begin(), attrs.end());
  return attrs;
}

std::vector<std::pair<std::string, std::string>> SortedSvgAttributes(const SVGElement& element) {
  std::vector<std::pair<std::string, std::string>> attrs;
  for (const XMLQualifiedNameRef& name : element.attributes()) {
    const auto val = element.getAttribute(name);
    attrs.emplace_back(name.toString(), val ? val->str() : std::string("<missing>"));
  }
  std::sort(attrs.begin(), attrs.end());
  return attrs;
}

std::string FormatAttrList(const std::vector<std::pair<std::string, std::string>>& attrs) {
  std::ostringstream os;
  os << "{";
  for (std::size_t i = 0; i < attrs.size(); ++i) {
    if (i > 0) {
      os << ", ";
    }
    os << attrs[i].first << "=\"" << attrs[i].second << "\"";
  }
  os << "}";
  return os.str();
}

std::string FormatOptRcString(const std::optional<RcString>& value) {
  return value ? value->str() : std::string("<none>");
}

std::string FormatLength(const Lengthd& value) {
  return value.toRcString().str();
}

std::string FormatOptLength(const std::optional<Lengthd>& value) {
  return value ? FormatLength(*value) : std::string("<none>");
}

std::string FormatTransform(const Transform2d& t) {
  std::ostringstream os;
  os << "matrix(";
  for (std::size_t i = 0; i < 6; ++i) {
    if (i > 0) {
      os << " ";
    }
    os << donner::detail::FormatNumberForSVG(t.data[i]);
  }
  os << ")";
  return os.str();
}

std::string FormatOptElementType(const std::optional<ElementType>& type) {
  return type ? std::to_string(static_cast<int>(*type)) : std::string("<none>");
}

void CompareXmlElementIdentity(const XMLNode& editedNode, const XMLNode& freshNode,
                               const std::string& path, ParityReport& report) {
  const XMLQualifiedName editedTag = editedNode.tagName();
  const XMLQualifiedName freshTag = freshNode.tagName();
  if (editedTag != freshTag) {
    Record(report, ParityMismatchCategory::Tree, path,
           "tagName mismatch: edited=" + editedTag.toString() + " fresh=" + freshTag.toString());
  }

  const auto editedNs = editedNode.getNamespaceUri(editedTag.namespacePrefix);
  const auto freshNs = freshNode.getNamespaceUri(freshTag.namespacePrefix);
  if (editedNs != freshNs) {
    Record(report, ParityMismatchCategory::Tree, path,
           "namespace URI mismatch: edited=" + FormatOptRcString(editedNs) +
               " fresh=" + FormatOptRcString(freshNs));
  }

  const auto editedXmlAttrs = SortedXmlAttributes(editedNode);
  const auto freshXmlAttrs = SortedXmlAttributes(freshNode);
  if (editedXmlAttrs != freshXmlAttrs) {
    Record(report, ParityMismatchCategory::Tree, path,
           "XML attributes mismatch: edited=" + FormatAttrList(editedXmlAttrs) +
               " fresh=" + FormatAttrList(freshXmlAttrs));
  }
}

void CompareSvgElementIdentity(const XMLNode& editedNode, const XMLNode& freshNode,
                               const std::string& path, ParityReport& report) {
  const std::optional<SVGElement> editedEl =
      SVGElementAccessor::TryFromEntity(editedNode.entityHandle());
  const std::optional<SVGElement> freshEl =
      SVGElementAccessor::TryFromEntity(freshNode.entityHandle());
  const std::optional<ElementType> editedType = editedEl ? editedEl->tryType() : std::nullopt;
  const std::optional<ElementType> freshType = freshEl ? freshEl->tryType() : std::nullopt;
  if (editedType != freshType) {
    Record(report, ParityMismatchCategory::Tree, path,
           "SVG ElementType mismatch: edited=" + FormatOptElementType(editedType) +
               " fresh=" + FormatOptElementType(freshType));
    return;
  }
  if (!editedEl || !freshEl) {
    return;
  }

  if (editedEl->id() != freshEl->id()) {
    Record(report, ParityMismatchCategory::Tree, path,
           "SVGElement::id() mismatch: edited=\"" + editedEl->id().str() + "\" fresh=\"" +
               freshEl->id().str() + "\"");
  }
  if (editedEl->className() != freshEl->className()) {
    Record(report, ParityMismatchCategory::Tree, path,
           "SVGElement::className() mismatch: edited=\"" + editedEl->className().str() +
               "\" fresh=\"" + freshEl->className().str() + "\"");
  }
  const auto editedSvgAttrs = SortedSvgAttributes(*editedEl);
  const auto freshSvgAttrs = SortedSvgAttributes(*freshEl);
  if (editedSvgAttrs != freshSvgAttrs) {
    Record(report, ParityMismatchCategory::Tree, path,
           "SVGElement attributes mismatch: edited=" + FormatAttrList(editedSvgAttrs) +
               " fresh=" + FormatAttrList(freshSvgAttrs));
  }
}

void CompareElementTreeIdentity(const XMLNode& editedNode, const XMLNode& freshNode,
                                const std::string& path, ParityReport& report) {
  CompareXmlElementIdentity(editedNode, freshNode, path, report);
  CompareSvgElementIdentity(editedNode, freshNode, path, report);
}

void CompareElementTextProjection(const SVGElement& editedEl, const SVGElement& freshEl,
                                  const std::string& path, ParityReport& report) {
  const RcString editedText = editedEl.textContent();
  const RcString freshText = freshEl.textContent();
  if (editedText != freshText) {
    Record(report, ParityMismatchCategory::Text, path,
           "SVGElement::textContent() mismatch: edited=\"" + editedText.str() + "\" fresh=\"" +
               freshText.str() + "\"");
  }
  if (editedEl.isa<SVGStyleElement>() && freshEl.isa<SVGStyleElement>()) {
    const RcString editedContents = editedEl.cast<SVGStyleElement>().contents();
    const RcString freshContents = freshEl.cast<SVGStyleElement>().contents();
    if (editedContents != freshContents) {
      Record(report, ParityMismatchCategory::Text, path,
             "SVGStyleElement::contents() mismatch: edited=\"" + editedContents.str() +
                 "\" fresh=\"" + freshContents.str() + "\"");
    }
  }
}

void AppendBasicShapeTypedSummary(const SVGElement& el, std::ostringstream& os) {
  if (el.isa<SVGRectElement>()) {
    const auto r = el.cast<SVGRectElement>();
    os << " rect(x=" << FormatLength(r.x()) << ",y=" << FormatLength(r.y())
       << ",w=" << FormatLength(r.width()) << ",h=" << FormatLength(r.height())
       << ",rx=" << FormatOptLength(r.rx()) << ",ry=" << FormatOptLength(r.ry()) << ")";
  } else if (el.isa<SVGCircleElement>()) {
    const auto c = el.cast<SVGCircleElement>();
    os << " circle(cx=" << FormatLength(c.cx()) << ",cy=" << FormatLength(c.cy())
       << ",r=" << FormatLength(c.r()) << ")";
  } else if (el.isa<SVGEllipseElement>()) {
    const auto e = el.cast<SVGEllipseElement>();
    os << " ellipse(cx=" << FormatLength(e.cx()) << ",cy=" << FormatLength(e.cy())
       << ",rx=" << FormatOptLength(e.rx()) << ",ry=" << FormatOptLength(e.ry()) << ")";
  }
}

std::string FormatPointsList(const std::vector<Vector2d>& points) {
  std::ostringstream os;
  os << "[";
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (i > 0) {
      os << " ";
    }
    os << donner::detail::FormatNumberForSVG(points[i].x) << ","
       << donner::detail::FormatNumberForSVG(points[i].y);
  }
  os << "]";
  return os.str();
}

void AppendPathAndPolyTypedSummary(const SVGElement& el, std::ostringstream& os) {
  if (el.isa<SVGLineElement>()) {
    const auto l = el.cast<SVGLineElement>();
    os << " line(x1=" << FormatLength(l.x1()) << ",y1=" << FormatLength(l.y1())
       << ",x2=" << FormatLength(l.x2()) << ",y2=" << FormatLength(l.y2()) << ")";
  } else if (el.isa<SVGPathElement>()) {
    const auto p = el.cast<SVGPathElement>();
    const auto* comp = el.entityHandle().try_get<components::PathComponent>();
    const std::string splineText =
        comp && comp->splineOverride ? comp->splineOverride->toSVGPathData().str() : "<none>";
    os << " path(d=" << p.d().str() << ",splineOverride=" << splineText << ")";
  } else if (el.isa<SVGPolygonElement>()) {
    os << " polygon(points=" << FormatPointsList(el.cast<SVGPolygonElement>().points()) << ")";
  } else if (el.isa<SVGPolylineElement>()) {
    os << " polyline(points=" << FormatPointsList(el.cast<SVGPolylineElement>().points()) << ")";
  }
}

void AppendShapeTypedSummary(const SVGElement& el, std::ostringstream& os) {
  AppendBasicShapeTypedSummary(el, os);
  AppendPathAndPolyTypedSummary(el, os);
}

std::string FormatOptBox(const std::optional<Box2d>& value) {
  if (!value) {
    return "<none>";
  }
  return "[" + donner::detail::FormatNumberForSVG(value->topLeft.x) + "," +
         donner::detail::FormatNumberForSVG(value->topLeft.y) + "," +
         donner::detail::FormatNumberForSVG(value->bottomRight.x) + "," +
         donner::detail::FormatNumberForSVG(value->bottomRight.y) + "]";
}

std::string FormatOptDouble(const std::optional<double>& value) {
  return value ? donner::detail::FormatNumberForSVG(*value) : std::string("<none>");
}

std::string FormatMarkerOrient(const MarkerOrient& orient) {
  if (orient.type() == MarkerOrient::Type::Angle) {
    return "angle(" +
           donner::detail::FormatNumberForSVG(orient.computeAngleRadians(Vector2d(1.0, 0.0))) + ")";
  }
  return "type=" + std::to_string(static_cast<int>(orient.type()));
}

std::string FormatLengthList(const SmallVector<Lengthd, 1>& list) {
  std::ostringstream os;
  os << "[";
  for (std::size_t i = 0; i < list.size(); ++i) {
    if (i > 0) {
      os << " ";
    }
    os << FormatLength(list[i]);
  }
  os << "]";
  return os.str();
}

std::string FormatDoubleList(const SmallVector<double, 1>& list) {
  std::ostringstream os;
  os << "[";
  for (std::size_t i = 0; i < list.size(); ++i) {
    if (i > 0) {
      os << " ";
    }
    os << donner::detail::FormatNumberForSVG(list[i]);
  }
  os << "]";
  return os.str();
}

void AppendGradientTypedSummary(const SVGElement& el, std::ostringstream& os) {
  if (el.isa<SVGGradientElement>()) {
    const auto g = el.cast<SVGGradientElement>();
    os << " gradient(units=" << static_cast<int>(g.gradientUnits())
       << ",spread=" << static_cast<int>(g.spreadMethod())
       << ",transform=" << FormatTransform(g.gradientTransform())
       << ",href=" << FormatOptRcString(g.href()) << ")";
  }
  if (el.isa<SVGLinearGradientElement>()) {
    const auto lg = el.cast<SVGLinearGradientElement>();
    os << " linearGradient(x1=" << FormatOptLength(lg.x1()) << ",y1=" << FormatOptLength(lg.y1())
       << ",x2=" << FormatOptLength(lg.x2()) << ",y2=" << FormatOptLength(lg.y2()) << ")";
  } else if (el.isa<SVGRadialGradientElement>()) {
    const auto rg = el.cast<SVGRadialGradientElement>();
    os << " radialGradient(cx=" << FormatOptLength(rg.cx()) << ",cy=" << FormatOptLength(rg.cy())
       << ",r=" << FormatOptLength(rg.r()) << ",fx=" << FormatOptLength(rg.fx())
       << ",fy=" << FormatOptLength(rg.fy()) << ",fr=" << FormatOptLength(rg.fr()) << ")";
  }
}

void AppendPaintServerTypedSummary(const SVGElement& el, std::ostringstream& os) {
  AppendGradientTypedSummary(el, os);
  if (el.isa<SVGPatternElement>()) {
    const auto p = el.cast<SVGPatternElement>();
    os << " pattern(x=" << FormatLength(p.x()) << ",y=" << FormatLength(p.y())
       << ",w=" << FormatOptLength(p.width()) << ",h=" << FormatOptLength(p.height())
       << ",units=" << static_cast<int>(p.patternUnits())
       << ",contentUnits=" << static_cast<int>(p.patternContentUnits())
       << ",transform=" << FormatTransform(p.patternTransform())
       << ",viewBox=" << FormatOptBox(p.viewBox()) << ",par=" << p.preserveAspectRatio()
       << ",href=" << FormatOptRcString(p.href()) << ")";
  } else if (el.isa<SVGStopElement>()) {
    const auto s = el.cast<SVGStopElement>();
    os << " stop(offset=" << donner::detail::FormatNumberForSVG(s.offset())
       << ",color=" << s.stopColor()
       << ",opacity=" << donner::detail::FormatNumberForSVG(s.stopOpacity()) << ")";
  } else if (el.isa<SVGMarkerElement>()) {
    const auto m = el.cast<SVGMarkerElement>();
    os << " marker(mw=" << FormatLength(m.markerWidth()) << ",mh=" << FormatLength(m.markerHeight())
       << ",refX=" << FormatLength(m.refX()) << ",refY=" << FormatLength(m.refY())
       << ",units=" << static_cast<int>(m.markerUnits())
       << ",orient=" << FormatMarkerOrient(m.orient()) << ",viewBox=" << FormatOptBox(m.viewBox())
       << ",par=" << m.preserveAspectRatio() << ")";
  }
}

void AppendViewportTypedSummary(const SVGElement& el, std::ostringstream& os) {
  if (el.isa<SVGSVGElement>()) {
    const auto s = el.cast<SVGSVGElement>();
    os << " svg(x=" << FormatLength(s.x()) << ",y=" << FormatLength(s.y())
       << ",w=" << FormatOptLength(s.width()) << ",h=" << FormatOptLength(s.height())
       << ",viewBox=" << FormatOptBox(s.viewBox()) << ",par=" << s.preserveAspectRatio() << ")";
  } else if (el.isa<SVGSymbolElement>()) {
    const auto s = el.cast<SVGSymbolElement>();
    os << " symbol(x=" << FormatLength(s.x()) << ",y=" << FormatLength(s.y())
       << ",w=" << FormatOptLength(s.width()) << ",h=" << FormatOptLength(s.height())
       << ",refX=" << FormatLength(s.refX()) << ",refY=" << FormatLength(s.refY())
       << ",viewBox=" << FormatOptBox(s.viewBox()) << ",par=" << s.preserveAspectRatio() << ")";
  } else if (el.isa<SVGViewElement>()) {
    const auto v = el.cast<SVGViewElement>();
    os << " view(viewBox=" << FormatOptBox(v.viewBox())
       << ",hasPar=" << el.entityHandle().all_of<components::PreserveAspectRatioComponent>()
       << ",par=" << v.preserveAspectRatio() << ")";
  }
}

void AppendUseStyleImageTypedSummary(const SVGElement& el, std::ostringstream& os) {
  if (el.isa<SVGUseElement>()) {
    const auto u = el.cast<SVGUseElement>();
    os << " use(href=" << u.href().str() << ",x=" << FormatLength(u.x())
       << ",y=" << FormatLength(u.y()) << ",w=" << FormatOptLength(u.width())
       << ",h=" << FormatOptLength(u.height()) << ")";
  } else if (el.isa<SVGStyleElement>()) {
    const auto s = el.cast<SVGStyleElement>();
    os << " style(isCss=" << s.isCssType() << ",media=" << s.media().str()
       << ",title=" << s.title().str() << ")";
  } else if (el.isa<SVGImageElement>()) {
    const auto i = el.cast<SVGImageElement>();
    os << " image(href=" << i.href().str() << ",x=" << FormatLength(i.x())
       << ",y=" << FormatLength(i.y()) << ",w=" << FormatOptLength(i.width())
       << ",h=" << FormatOptLength(i.height()) << ",par=" << i.preserveAspectRatio() << ")";
  }
}

void AppendClipMaskForeignTypedSummary(const SVGElement& el, std::ostringstream& os) {
  if (el.isa<SVGForeignObjectElement>()) {
    const auto f = el.cast<SVGForeignObjectElement>();
    os << " foreignObject(x=" << FormatLength(f.x()) << ",y=" << FormatLength(f.y())
       << ",w=" << FormatOptLength(f.width()) << ",h=" << FormatOptLength(f.height()) << ")";
  } else if (el.isa<SVGClipPathElement>()) {
    const auto c = el.cast<SVGClipPathElement>();
    os << " clipPath(units=" << static_cast<int>(c.clipPathUnits()) << ")";
  } else if (el.isa<SVGMaskElement>()) {
    const auto m = el.cast<SVGMaskElement>();
    os << " mask(x=" << FormatOptLength(m.x()) << ",y=" << FormatOptLength(m.y())
       << ",w=" << FormatOptLength(m.width()) << ",h=" << FormatOptLength(m.height())
       << ",units=" << static_cast<int>(m.maskUnits())
       << ",contentUnits=" << static_cast<int>(m.maskContentUnits()) << ")";
  }
}

void AppendTextAndLinkTypedSummary(const SVGElement& el, std::ostringstream& os) {
  if (el.isa<SVGTextContentElement>()) {
    const auto t = el.cast<SVGTextContentElement>();
    os << " textContent(len=" << FormatOptLength(t.textLength())
       << ",adjust=" << static_cast<int>(t.lengthAdjust()) << ")";
  }
  if (el.isa<SVGTextPositioningElement>()) {
    const auto t = el.cast<SVGTextPositioningElement>();
    os << " textPos(x=" << FormatLengthList(t.xList()) << ",y=" << FormatLengthList(t.yList())
       << ",dx=" << FormatLengthList(t.dxList()) << ",dy=" << FormatLengthList(t.dyList())
       << ",r=" << FormatDoubleList(t.rotateList()) << ")";
  }
  if (el.isa<SVGTextPathElement>()) {
    const auto tp = el.cast<SVGTextPathElement>();
    os << " textPath(href=" << FormatOptRcString(tp.href())
       << ",startOffset=" << FormatOptLength(tp.startOffset())
       << ",method=" << static_cast<int>(tp.method())
       << ",spacing=" << static_cast<int>(tp.spacing()) << ",side=" << static_cast<int>(tp.side())
       << ")";
  }
  if (el.isa<SVGAElement>()) {
    const auto a = el.cast<SVGAElement>();
    os << " a(href=" << FormatOptRcString(a.href()) << ",target=" << FormatOptRcString(a.target())
       << ")";
  } else if (el.isa<SVGMPathElement>()) {
    const auto m = el.cast<SVGMPathElement>();
    os << " mpath(href=" << FormatOptRcString(m.href()) << ")";
  }
}

void AppendFilterTypedSummary(const SVGElement& el, std::ostringstream& os) {
  if (const auto* prim = el.entityHandle().try_get<components::FilterPrimitiveComponent>()) {
    os << " filterPrim(x=" << FormatOptLength(prim->x) << ",y=" << FormatOptLength(prim->y)
       << ",w=" << FormatOptLength(prim->width) << ",h=" << FormatOptLength(prim->height)
       << ",result=" << FormatOptRcString(prim->result) << ")";
  }
  if (el.isa<SVGFilterElement>()) {
    const auto f = el.cast<SVGFilterElement>();
    os << " filter(x=" << FormatLength(f.x()) << ",y=" << FormatLength(f.y())
       << ",w=" << FormatLength(f.width()) << ",h=" << FormatLength(f.height())
       << ",units=" << static_cast<int>(f.filterUnits())
       << ",primUnits=" << static_cast<int>(f.primitiveUnits())
       << ",href=" << FormatOptRcString(f.href()) << ")";
  } else if (el.isa<SVGFEOffsetElement>()) {
    const auto f = el.cast<SVGFEOffsetElement>();
    os << " feOffset(dx=" << donner::detail::FormatNumberForSVG(f.dx())
       << ",dy=" << donner::detail::FormatNumberForSVG(f.dy()) << ")";
  } else if (el.isa<SVGFEGaussianBlurElement>()) {
    const auto f = el.cast<SVGFEGaussianBlurElement>();
    os << " feGaussianBlur(sx=" << donner::detail::FormatNumberForSVG(f.stdDeviationX())
       << ",sy=" << donner::detail::FormatNumberForSVG(f.stdDeviationY()) << ")";
  } else if (el.isa<SVGFEBlendElement>()) {
    const auto f = el.cast<SVGFEBlendElement>();
    os << " feBlend(in1=" << FormatOptRcString(f.in1()) << ",in2=" << FormatOptRcString(f.in2())
       << ",mode=" << static_cast<int>(f.mode()) << ")";
  } else if (el.isa<SVGFECompositeElement>()) {
    const auto f = el.cast<SVGFECompositeElement>();
    os << " feComposite(in1=" << FormatOptRcString(f.in1()) << ",in2=" << FormatOptRcString(f.in2())
       << ",op=" << static_cast<int>(f.compositeOperator())
       << ",k1=" << donner::detail::FormatNumberForSVG(f.k1())
       << ",k2=" << donner::detail::FormatNumberForSVG(f.k2())
       << ",k3=" << donner::detail::FormatNumberForSVG(f.k3())
       << ",k4=" << donner::detail::FormatNumberForSVG(f.k4()) << ")";
  }
}

void AppendResourceTypedSummary(const SVGElement& el, std::ostringstream& os) {
  AppendPaintServerTypedSummary(el, os);
  AppendViewportTypedSummary(el, os);
  AppendUseStyleImageTypedSummary(el, os);
  AppendClipMaskForeignTypedSummary(el, os);
  AppendTextAndLinkTypedSummary(el, os);
  AppendFilterTypedSummary(el, os);
}

std::string CaptureTypedElementSummary(const SVGElement& el) {
  std::ostringstream os;
  os << "type=" << static_cast<int>(el.type());
  if (el.isa<SVGGraphicsElement>()) {
    os << " transform=" << FormatTransform(el.cast<SVGGraphicsElement>().transform());
  }
  if (el.isa<SVGGeometryElement>()) {
    os << " pathLength=" << FormatOptDouble(el.cast<SVGGeometryElement>().pathLength());
  }
  AppendShapeTypedSummary(el, os);
  AppendResourceTypedSummary(el, os);
  return os.str();
}

void CompareElementTypedGetters(const XMLNode& editedNode, const XMLNode& freshNode,
                                const std::string& path, ParityReport& report) {
  const std::optional<SVGElement> editedEl =
      SVGElementAccessor::TryFromEntity(editedNode.entityHandle());
  const std::optional<SVGElement> freshEl =
      SVGElementAccessor::TryFromEntity(freshNode.entityHandle());
  if (!editedEl || !freshEl || editedEl->tryType() != freshEl->tryType()) {
    return;
  }
  const std::string editedSummary = CaptureTypedElementSummary(*editedEl);
  const std::string freshSummary = CaptureTypedElementSummary(*freshEl);
  if (editedSummary != freshSummary) {
    Record(report, ParityMismatchCategory::TypedState, path,
           "typed getters mismatch: edited=[" + editedSummary + "] fresh=[" + freshSummary + "]");
  }
}

void CompareElementAttributePositions(const XMLNode& editedNode, const XMLNode& freshNode,
                                      std::size_t sourceSize, const std::string& path,
                                      ParityReport& report) {
  for (const XMLQualifiedNameRef& attr : freshNode.attributes()) {
    const auto editedLoc = editedNode.getAttributeSourceLocation(attr);
    const auto freshLoc = freshNode.getAttributeSourceLocation(attr);
    if (editedLoc && (!RangeInBounds(editedLoc->fullRange, sourceSize) ||
                      !RangeInBounds(editedLoc->valueRange, sourceSize))) {
      Record(report, ParityMismatchCategory::NodePositions, path + "/@" + attr.toString(),
             "attribute source range out of bounds: " + FormatAttrLocation(editedLoc));
      continue;
    }
    const bool same =
        editedLoc.has_value() == freshLoc.has_value() &&
        (!editedLoc || (RangesHaveSameByteOffsets(editedLoc->fullRange, freshLoc->fullRange) &&
                        RangesHaveSameByteOffsets(editedLoc->valueRange, freshLoc->valueRange) &&
                        editedLoc->quote == freshLoc->quote));
    if (!same) {
      Record(report, ParityMismatchCategory::NodePositions, path + "/@" + attr.toString(),
             "attribute position mismatch: edited=" + FormatAttrLocation(editedLoc) +
                 " fresh=" + FormatAttrLocation(freshLoc));
    }
  }
}

void CompareNamedRange(std::string_view label, const std::optional<SourceRange>& eRange,
                       const std::optional<SourceRange>& fRange, std::size_t sourceSize,
                       const std::string& path, ParityReport& report) {
  if (!RangeInBounds(eRange, sourceSize)) {
    Record(report, ParityMismatchCategory::NodePositions, path,
           std::string(label) + " out of bounds: " + FormatRange(eRange));
    return;
  }
  if (!RangesHaveSameByteOffsets(eRange, fRange)) {
    Record(report, ParityMismatchCategory::NodePositions, path,
           std::string(label) + " mismatch: edited=" + FormatRange(eRange) +
               " fresh=" + FormatRange(fRange));
  }
}

void CompareCoalescedDataNodePositions(const LogicalChild& editedEntry,
                                       const LogicalChild& freshEntry, std::size_t sourceSize,
                                       const std::string& path, ParityReport& report) {
  // Adjacent coalesced Data nodes: verify their raw ranges form a contiguous union equal to fresh.
  const auto freshLoc = freshEntry.rawNodes.front().getNodeLocation();
  if (!freshLoc) {
    return;
  }
  std::optional<std::size_t> expectedStart = freshLoc->start.offset;
  for (const XMLNode& piece : editedEntry.rawNodes) {
    const auto loc = piece.getNodeLocation();
    if (!loc || !RangeInBounds(loc, sourceSize) || loc->start.offset != expectedStart) {
      Record(report, ParityMismatchCategory::NodePositions, path,
             "coalesced Data node ranges are non-contiguous or out of bounds");
      return;
    }
    expectedStart = loc->end.offset;
  }
  if (expectedStart != freshLoc->end.offset) {
    Record(report, ParityMismatchCategory::NodePositions, path,
           "coalesced Data node end offset disagrees with fresh parse");
  }
}

void CompareSingleNodePositions(const LogicalChild& editedEntry, const LogicalChild& freshEntry,
                                std::size_t sourceSize, const std::string& path,
                                ParityReport& report) {
  if (editedEntry.rawNodes.size() != 1 || freshEntry.rawNodes.size() != 1) {
    CompareCoalescedDataNodePositions(editedEntry, freshEntry, sourceSize, path, report);
    return;
  }

  const XMLNode& editedNode = editedEntry.rawNodes.front();
  const XMLNode& freshNode = freshEntry.rawNodes.front();
  CompareNamedRange("nodeLocation", editedNode.getNodeLocation(), freshNode.getNodeLocation(),
                    sourceSize, path, report);
  CompareNamedRange("openingTagLocation", editedNode.getOpeningTagLocation(),
                    freshNode.getOpeningTagLocation(), sourceSize, path, report);
  CompareNamedRange("closingTagLocation", editedNode.getClosingTagLocation(),
                    freshNode.getClosingTagLocation(), sourceSize, path, report);
  CompareNamedRange("valueLocation", editedNode.getValueLocation(), freshNode.getValueLocation(),
                    sourceSize, path, report);
  if (editedEntry.type == XMLNode::Type::Element) {
    CompareElementAttributePositions(editedNode, freshNode, sourceSize, path, report);
  }
}

std::string FormatLogicalChildPath(const std::string& parentPath, const LogicalChild& child,
                                   std::size_t index) {
  std::string childPath = parentPath + "/";
  if (child.type == XMLNode::Type::Element) {
    childPath += child.rawNodes.front().tagName().toString();
  } else {
    std::ostringstream os;
    os << child.type;
    childPath += os.str();
  }
  childPath += "[" + std::to_string(index) + "]";
  return childPath;
}

void CompareSubtree(const XMLNode& editedParent, const XMLNode& freshParent,
                    const std::string& path, std::size_t sourceSize,
                    const DocumentParityOptions& options, ParityReport& report);

void CompareElementChildEntry(const XMLNode& eNode, const XMLNode& fNode,
                              const std::string& childPath, std::size_t sourceSize,
                              const DocumentParityOptions& options, ParityReport& report) {
  if (options.checkTree) {
    CompareElementTreeIdentity(eNode, fNode, childPath, report);
  }
  if (options.checkText) {
    const std::optional<SVGElement> eEl = SVGElementAccessor::TryFromEntity(eNode.entityHandle());
    const std::optional<SVGElement> fEl = SVGElementAccessor::TryFromEntity(fNode.entityHandle());
    if (eEl && fEl && eEl->tryType() && fEl->tryType()) {
      CompareElementTextProjection(*eEl, *fEl, childPath, report);
    }
  }
  if (options.checkTypedState) {
    CompareElementTypedGetters(eNode, fNode, childPath, report);
  }
  CompareSubtree(eNode, fNode, childPath, sourceSize, options, report);
}

void CompareLogicalChildEntry(const LogicalChild& e, const LogicalChild& f,
                              const std::string& childPath, std::size_t sourceSize,
                              const DocumentParityOptions& options, ParityReport& report) {
  if (e.type != f.type) {
    if (options.checkTree) {
      std::ostringstream os;
      os << "node type mismatch: edited=" << e.type << " fresh=" << f.type;
      Record(report, ParityMismatchCategory::Tree, childPath, os.str());
    }
    return;
  }

  if (options.checkNodePositions) {
    CompareSingleNodePositions(e, f, sourceSize, childPath, report);
  }

  if (e.type == XMLNode::Type::Element) {
    CompareElementChildEntry(e.rawNodes.front(), f.rawNodes.front(), childPath, sourceSize, options,
                             report);
  } else if (options.checkText && e.coalescedText != f.coalescedText) {
    Record(
        report, ParityMismatchCategory::Text, childPath,
        "node text mismatch: edited=\"" + e.coalescedText + "\" fresh=\"" + f.coalescedText + "\"");
  }
}

void CompareSubtree(const XMLNode& editedParent, const XMLNode& freshParent,
                    const std::string& path, std::size_t sourceSize,
                    const DocumentParityOptions& options, ParityReport& report) {
  const auto editedChildren = CollectLogicalChildren(editedParent, path, report, options.checkTree);
  const auto freshChildren = CollectLogicalChildren(freshParent, path, report, false);

  if (options.checkTree && editedChildren.size() != freshChildren.size()) {
    Record(report, ParityMismatchCategory::Tree, path,
           "child count mismatch: edited=" + std::to_string(editedChildren.size()) +
               " fresh=" + std::to_string(freshChildren.size()));
    return;
  }

  const std::size_t count = std::min(editedChildren.size(), freshChildren.size());
  for (std::size_t i = 0; i < count; ++i) {
    const std::string childPath = FormatLogicalChildPath(path, editedChildren[i], i);
    CompareLogicalChildEntry(editedChildren[i], freshChildren[i], childPath, sourceSize, options,
                             report);
  }
}

void PrepareRenderTree(SVGDocument& document) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  Registry& registry = document.registry();
  if (!registry.ctx().contains<components::RenderingContext>()) {
    registry.ctx().emplace<components::RenderingContext>(registry);
  }
  registry.ctx().get<components::RenderingContext>().instantiateRenderTree(false, warnings);
}

std::string FormatRenderInstanceTargets(const std::array<std::string, 8>& refs) {
  static constexpr std::array<std::string_view, 8> kRefNames = {
      "fill", "stroke", "clip", "mask", "markerStart", "markerMid", "markerEnd", "filter",
  };
  std::ostringstream os;
  bool first = true;
  for (std::size_t i = 0; i < refs.size(); ++i) {
    if (refs[i].empty()) {
      continue;
    }
    if (!first) {
      os << ", ";
    }
    os << kRefNames[i] << "=" << refs[i];
    first = false;
  }
  return os.str();
}

std::string FormatRenderInstance(const components::PositionedRenderInstance& instance) {
  std::ostringstream os;
  os << "{pos=" << std::get<0>(instance) << ", drawOrder=" << std::get<1>(instance)
     << ", visible=" << (std::get<2>(instance) ? "true" : "false")
     << ", isolatedLayer=" << (std::get<3>(instance) ? "true" : "false")
     << ", subtreeEnd=" << std::get<4>(instance)
     << ", transform=" << FormatTransform(std::get<5>(instance)) << ", refs=["
     << FormatRenderInstanceTargets(std::get<6>(instance)) << "]}";
  return os.str();
}

std::string FormatPositionedStylesDiff(
    const std::vector<components::PositionedStyle>& editedStyles,
    const std::vector<components::PositionedStyle>& freshStyles) {
  std::ostringstream os;
  os << "PositionedStyles mismatch (edited count=" << editedStyles.size()
     << ", fresh count=" << freshStyles.size() << ")";
  const std::size_t commonSize = std::min(editedStyles.size(), freshStyles.size());
  for (std::size_t i = 0; i < commonSize; ++i) {
    if (!(editedStyles[i] == freshStyles[i])) {
      os << "; first diff at [" << i << "]: actual=" << editedStyles[i]
         << " expected=" << freshStyles[i];
      return os.str();
    }
  }
  if (editedStyles.size() > commonSize) {
    os << "; extra actual[" << commonSize << "]=" << editedStyles[commonSize];
  } else if (freshStyles.size() > commonSize) {
    os << "; missing expected[" << commonSize << "]=" << freshStyles[commonSize];
  }
  return os.str();
}

std::string FormatRenderInstancesDiff(
    const std::vector<components::PositionedRenderInstance>& editedInstances,
    const std::vector<components::PositionedRenderInstance>& freshInstances) {
  std::ostringstream os;
  os << "PositionedRenderInstances mismatch (edited count=" << editedInstances.size()
     << ", fresh count=" << freshInstances.size() << ")";
  const std::size_t commonSize = std::min(editedInstances.size(), freshInstances.size());
  for (std::size_t i = 0; i < commonSize; ++i) {
    if (editedInstances[i] != freshInstances[i]) {
      os << "; first diff at [" << i << "]: actual=" << FormatRenderInstance(editedInstances[i])
         << " expected=" << FormatRenderInstance(freshInstances[i]);
      return os.str();
    }
  }
  if (editedInstances.size() > commonSize) {
    os << "; extra actual[" << commonSize
       << "]=" << FormatRenderInstance(editedInstances[commonSize]);
  } else if (freshInstances.size() > commonSize) {
    os << "; missing expected[" << commonSize
       << "]=" << FormatRenderInstance(freshInstances[commonSize]);
  }
  return os.str();
}

void ComparePreparedRenderState(SVGDocument& edited, SVGDocument& fresh, ParityReport& report) {
  PrepareRenderTree(edited);
  PrepareRenderTree(fresh);

  const auto editedStyles = components::PositionedStyles(edited);
  const auto freshStyles = components::PositionedStyles(fresh);
  if (editedStyles != freshStyles) {
    Record(report, ParityMismatchCategory::TypedState, "render/styles",
           FormatPositionedStylesDiff(editedStyles, freshStyles));
  }

  const auto editedInstances = components::PositionedRenderInstances(edited);
  const auto freshInstances = components::PositionedRenderInstances(fresh);
  if (editedInstances != freshInstances) {
    Record(report, ParityMismatchCategory::TypedState, "render/instances",
           FormatRenderInstancesDiff(editedInstances, freshInstances));
  }
}

void CompareDocumentRevision(const SVGDocument& edited, std::uint64_t beforeRevision,
                             const DocumentParityOptions& options, ParityReport& report) {
  if (!options.checkRevision) {
    return;
  }
  const std::uint64_t afterRevision = edited.handle()->revision();
  if (options.expectMutation && afterRevision <= beforeRevision) {
    Record(report, ParityMismatchCategory::Revision, "document",
           "expected revision > " + std::to_string(beforeRevision) + ", got " +
               std::to_string(afterRevision));
  } else if (!options.expectMutation && afterRevision != beforeRevision) {
    Record(report, ParityMismatchCategory::Revision, "document",
           "expected unchanged revision " + std::to_string(beforeRevision) + ", got " +
               std::to_string(afterRevision));
  }
}

bool CanCompareNodePositions(const SVGDocument& edited, const SVGDocument& fresh) {
  return edited.hasSourceStore() && fresh.hasSourceStore() &&
         !edited.xmlDocument().sourceDiagnostic().has_value();
}

}  // namespace

std::ostream& operator<<(std::ostream& os, ParityMismatchCategory category) {
  switch (category) {
    case ParityMismatchCategory::SourceParse: return os << "SourceParse";
    case ParityMismatchCategory::Tree: return os << "Tree";
    case ParityMismatchCategory::Text: return os << "Text";
    case ParityMismatchCategory::TypedState: return os << "TypedState";
    case ParityMismatchCategory::NodePositions: return os << "NodePositions";
    case ParityMismatchCategory::Revision: return os << "Revision";
  }
  return os;
}

std::ostream& operator<<(std::ostream& os, const ParityMismatch& mismatch) {
  return os << "[" << mismatch.category << "] " << mismatch.path << ": " << mismatch.detail;
}

bool ParityReport::hasCategory(ParityMismatchCategory category) const {
  return std::any_of(mismatches.begin(), mismatches.end(),
                     [category](const ParityMismatch& m) { return m.category == category; });
}

std::ostream& operator<<(std::ostream& os, const ParityReport& report) {
  if (report.ok()) {
    return os << "ParityReport(OK)";
  }
  os << "ParityReport(" << report.mismatches.size() << " mismatches):\n";
  for (const ParityMismatch& m : report.mismatches) {
    os << "  " << m << "\n";
  }
  return os;
}

ParityReport CompareDocumentsParity(SVGDocument& edited, SVGDocument& fresh,
                                    std::uint64_t beforeRevision,
                                    const DocumentParityOptions& options) {
  ParityReport report;
  CompareDocumentRevision(edited, beforeRevision, options, report);

  const std::size_t sourceSize = edited.hasSourceStore() ? edited.source().size() : 0;
  DocumentParityOptions subtreeOptions = options;
  if (!CanCompareNodePositions(edited, fresh)) {
    subtreeOptions.checkNodePositions = false;
  }
  CompareSubtree(edited.xmlDocument().root(), fresh.xmlDocument().root(), "", sourceSize,
                 subtreeOptions, report);

  if (options.checkTypedState && options.checkPreparedRenderState) {
    ComparePreparedRenderState(edited, fresh, report);
  }
  return report;
}

ParityReport CompareEditedDocumentToFreshParse(SVGDocument& edited, std::uint64_t beforeRevision,
                                               const DocumentParityOptions& options) {
  ParityReport report;
  if (!edited.hasSourceStore()) {
    Record(report, ParityMismatchCategory::SourceParse, "document",
           "edited document has no source store to reparse");
    return report;
  }

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(edited.source(), warnings, options.parseOptions);
  if (parsed.hasError()) {
    std::ostringstream os;
    os << "fresh parse of edited.source() failed: " << parsed.error()
       << " (source=" << edited.source() << ")";
    Record(report, ParityMismatchCategory::SourceParse, "document", os.str());
    return report;
  }

  SVGDocument fresh = std::move(parsed.result());
  if (const auto overrideSize = edited.canvasSizeOverride()) {
    fresh.setCanvasSize(overrideSize->x, overrideSize->y);
  }
  fresh.setTime(edited.currentTime());
  return CompareDocumentsParity(edited, fresh, beforeRevision, options);
}

}  // namespace donner::svg::tests
