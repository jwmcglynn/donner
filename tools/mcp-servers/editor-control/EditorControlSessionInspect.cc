/// @file
/// Compact `inspect` MCP tool: DOM summary, CSS selector query, point hit-test
/// stack (`xrayHits`), and vector cleanliness audit (rejecting embedded rasters).

#include <algorithm>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/StringUtils.h"
#include "donner/base/Vector2.h"
#include "donner/editor/MotionAuthoring.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "nlohmann/json.hpp"
#include "tools/mcp-servers/editor-control/EditorControlSessionInternal.h"

namespace donner::editor::mcp {
namespace {

using nlohmann::json;

struct CleanlinessStats {
  std::size_t elementCount = 0;
  std::size_t pathCount = 0;
  std::size_t totalPathVerbs = 0;
  std::size_t namedGroupCount = 0;
  std::size_t unnamedPathCount = 0;
  std::size_t embeddedRasterCount = 0;
};

bool HasEmbeddedRasterHref(const svg::SVGElement& element) {
  for (const auto* attr : {"href", "src"}) {
    if (const auto value = element.getAttribute(attr)) {
      const std::string lowered = StringUtils::ToLowerAscii(value->str());
      if (lowered.find("data:image/") != std::string::npos) {
        return true;
      }
    }
  }
  if (const auto xlink = element.getAttribute(xml::XMLQualifiedNameRef("xlink", "href"))) {
    const std::string lowered = StringUtils::ToLowerAscii(xlink->str());
    if (lowered.find("data:image/") != std::string::npos) {
      return true;
    }
  }
  return false;
}

CleanlinessStats AuditDocumentCleanliness(svg::SVGDocument& document) {
  CleanlinessStats stats;
  document.withReadAccess([&](svg::DocumentReadAccess&) {
    std::vector<svg::SVGElement> stack{document.svgElement()};
    while (!stack.empty()) {
      svg::SVGElement current = stack.back();
      stack.pop_back();
      ++stats.elementCount;

      const svg::ElementType type = current.type();
      if (type == svg::ElementType::Image || HasEmbeddedRasterHref(current)) {
        ++stats.embeddedRasterCount;
      }
      if (type == svg::ElementType::G && !current.id().empty()) {
        ++stats.namedGroupCount;
      }
      if (type == svg::ElementType::Path) {
        ++stats.pathCount;
        if (current.id().empty()) {
          ++stats.unnamedPathCount;
        }
        if (const auto geom = current.tryCast<svg::SVGGeometryElement>()) {
          if (const auto spline = geom->computedSpline()) {
            stats.totalPathVerbs += spline->commands().size();
          }
        }
      }

      for (auto child = current.lastChild(); child; child = child->previousSibling()) {
        stack.push_back(*child);
      }
    }
  });
  return stats;
}

json InspectElementDetails(const svg::SVGElement& element, const std::optional<Box2d>& bounds) {
  json attrs = json::object();
  element.withReadAccess([&](svg::DocumentReadAccess&, EntityHandle) {
    for (const auto* name : {"transform", "fill", "stroke", "stroke-width", "opacity", "d", "href",
                             "data-donner-bone-end", "data-donner-locked"}) {
      if (const auto val = element.getAttribute(name)) {
        attrs[name] = val->str();
      }
    }
  });
  return json{
      {"entity", EntityToJsonValue(element.entity())},
      {"tag", element.tagName().toString()},
      {"id", std::string(element.id())},
      {"class", std::string(element.className())},
      {"world_bounds", bounds.has_value() ? BoxToJson(*bounds) : json(nullptr)},
      {"attrs", std::move(attrs)},
  };
}

ToolCallResult BuildSummaryResult(EditorApp& app, int canvasWidth, int canvasHeight,
                                  double currentTimeSeconds, const json& selection,
                                  const json& sourceState) {
  svg::SVGDocument& document = app.document().document();
  const CleanlinessStats stats = AuditDocumentCleanliness(document);
  const std::vector<MotionLayer> layers = CollectMotionLayers(document, app.selectedElement());
  const std::vector<BoneJointInfo> bones = CollectBoneJoints(document);
  const Box2d viewBox =
      DocumentViewBoxOr(document, Box2d::FromXYWH(0, 0, kDefaultCanvasWidth, kDefaultCanvasHeight));
  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"canvas", {{"width", canvasWidth}, {"height", canvasHeight}}},
      {"document_view_box", BoxToJson(viewBox)},
      {"current_time_seconds", currentTimeSeconds},
      {"element_count", stats.elementCount},
      {"path_count", stats.pathCount},
      {"named_group_count", stats.namedGroupCount},
      {"embedded_raster_count", stats.embeddedRasterCount},
      {"clean_vector", stats.embeddedRasterCount == 0u},
      {"motion_track_count", layers.size()},
      {"bone_count", bones.size()},
      {"selection_count", app.selectedElements().size()},
      {"selection", selection},
      {"source", sourceState},
  };
  return out;
}

ToolCallResult BuildCleanlinessResult(svg::SVGDocument& document) {
  const CleanlinessStats stats = AuditDocumentCleanliness(document);
  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"element_count", stats.elementCount},
      {"path_count", stats.pathCount},
      {"total_path_verbs", stats.totalPathVerbs},
      {"named_group_count", stats.namedGroupCount},
      {"unnamed_path_count", stats.unnamedPathCount},
      {"embedded_raster_count", stats.embeddedRasterCount},
      {"clean", stats.embeddedRasterCount == 0u},
  };
  return out;
}

bool ReadPickPoint(const json& arguments, Vector2d* pointOut, std::string* error) {
  if (!arguments.contains("x") || !arguments.contains("y")) {
    *error = "pick requires numeric x and y";
    return false;
  }
  return ReadOptionalDouble(arguments, "x", 0.0, &pointOut->x, error) &&
         ReadOptionalDouble(arguments, "y", 0.0, &pointOut->y, error);
}

ToolCallResult HandleInspectSelector(
    const json& arguments,
    const std::function<std::vector<svg::SVGElement>(std::string_view, std::size_t)>& queryAll,
    const std::function<std::optional<Box2d>(const svg::SVGElement&)>& boundsFn) {
  std::string error;
  std::string selector;
  int limit = 64;
  if (!ReadRequiredString(arguments, "selector", &selector, &error) ||
      !ReadOptionalInt(arguments, "limit", 64, &limit, &error)) {
    return MakeErrorResult(error);
  }
  json items = json::array();
  for (const svg::SVGElement& elem :
       queryAll(selector, static_cast<std::size_t>(std::clamp(limit, 1, 256)))) {
    items.push_back(InspectElementDetails(elem, boundsFn(elem)));
  }
  ToolCallResult out;
  out.body = json{
      {"ok", true}, {"selector", selector}, {"match_count", items.size()}, {"elements", items}};
  return out;
}

ToolCallResult HandleInspectPick(
    EditorApp& app, const json& arguments,
    const std::function<std::optional<Box2d>(const svg::SVGElement&)>& boundsFn) {
  std::string error;
  Vector2d point;
  if (!ReadPickPoint(arguments, &point, &error)) {
    return MakeErrorResult(error);
  }
  json items = json::array();
  for (const svg::SVGElement& elem : app.xrayHits(point)) {
    items.push_back(InspectElementDetails(elem, boundsFn(elem)));
  }
  ToolCallResult out;
  out.body = json{
      {"ok", true}, {"point", VectorToJson(point)}, {"hit_count", items.size()}, {"hits", items}};
  return out;
}

}  // namespace

ToolCallResult EditorControlSession::inspectTool(const json& arguments) {
  std::string error;
  std::string op;
  if (!ReadRequiredString(arguments, "op", &op, &error) || !ensureDocumentLoaded(&error)) {
    return MakeErrorResult(error);
  }
  (void)drainPendingWritebacks();

  if (op == "summary") {
    return BuildSummaryResult(app_, canvasWidth_, canvasHeight_, currentTimeSeconds_,
                              selectedElementJson(), sourceStateJson());
  }
  if (op == "cleanliness") {
    return BuildCleanlinessResult(app_.document().document());
  }
  auto boundsFn = [this](const svg::SVGElement& elem) { return elementWorldBounds(elem); };
  if (op == "selector") {
    return HandleInspectSelector(
        arguments, [this](std::string_view s, std::size_t n) { return querySelectorAll(s, n); },
        boundsFn);
  }
  if (op == "pick") {
    return HandleInspectPick(app_, arguments, boundsFn);
  }
  return MakeErrorResult("unknown inspect op: " + op);
}

}  // namespace donner::editor::mcp
