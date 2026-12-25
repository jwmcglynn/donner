/// @file
/// Compact `mutate` MCP tool: atomic revision-guarded DOM mutation batches
/// (`select`, `set_attrs`, `set_styles`, `insert`, `delete`, `transform`,
/// `group`, `ungroup`, `reorder`, `pathfinder`) recorded as a single undo step.

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/StringUtils.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/LockState.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGClipPathElement.h"
#include "donner/svg/SVGDefsElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGEllipseElement.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGLineElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGMaskElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGPolylineElement.h"
#include "donner/svg/SVGRadialGradientElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStopElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "nlohmann/json.hpp"
#include "tools/mcp-servers/editor-control/EditorControlSessionInternal.h"

namespace donner::editor::mcp {
namespace {

using nlohmann::json;

constexpr std::size_t kMaxMutateOps = 128;

bool IsUnsafeAttribute(std::string_view name, std::string_view value) {
  const std::string lowerName = StringUtils::ToLowerAscii(std::string(name));
  if (lowerName.size() >= 2u && lowerName[0] == 'o' && lowerName[1] == 'n') {
    return true;
  }
  if (lowerName == "href" || lowerName == "xlink:href" || lowerName == "src") {
    std::string_view trimmed = value;
    while (!trimmed.empty() && StringUtils::IsAsciiWhitespace(trimmed.front())) {
      trimmed.remove_prefix(1);
    }
    return trimmed.empty() || trimmed.front() != '#';
  }
  return false;
}

template <typename T>
svg::SVGElement CreateElementOf(svg::SVGDocument& doc) {
  return T::Create(doc);
}

std::optional<svg::SVGElement> CreateTypedSvgElement(svg::SVGDocument& doc, std::string_view tag) {
  using Factory = svg::SVGElement (*)(svg::SVGDocument&);
  static constexpr auto kFactories = std::to_array<std::pair<std::string_view, Factory>>({
      {"g", &CreateElementOf<svg::SVGGElement>},
      {"path", &CreateElementOf<svg::SVGPathElement>},
      {"rect", &CreateElementOf<svg::SVGRectElement>},
      {"circle", &CreateElementOf<svg::SVGCircleElement>},
      {"ellipse", &CreateElementOf<svg::SVGEllipseElement>},
      {"line", &CreateElementOf<svg::SVGLineElement>},
      {"polyline", &CreateElementOf<svg::SVGPolylineElement>},
      {"polygon", &CreateElementOf<svg::SVGPolygonElement>},
      {"text", &CreateElementOf<svg::SVGTextElement>},
      {"tspan", &CreateElementOf<svg::SVGTSpanElement>},
      {"defs", &CreateElementOf<svg::SVGDefsElement>},
      {"use", &CreateElementOf<svg::SVGUseElement>},
      {"linearGradient", &CreateElementOf<svg::SVGLinearGradientElement>},
      {"radialGradient", &CreateElementOf<svg::SVGRadialGradientElement>},
      {"stop", &CreateElementOf<svg::SVGStopElement>},
      {"clipPath", &CreateElementOf<svg::SVGClipPathElement>},
      {"mask", &CreateElementOf<svg::SVGMaskElement>},
      {"style", &CreateElementOf<svg::SVGStyleElement>},
  });
  for (const auto& [name, factory] : kFactories) {
    if (name == tag) {
      return factory(doc);
    }
  }
  return std::nullopt;
}

std::optional<PathOperationKind> ParsePathfinderKind(std::string_view kind) {
  static constexpr auto kKinds = std::to_array<std::pair<std::string_view, PathOperationKind>>({
      {"union", PathOperationKind::Union},
      {"intersect", PathOperationKind::Intersect},
      {"subtract_front", PathOperationKind::SubtractFront},
      {"subtract_back", PathOperationKind::SubtractBack},
      {"exclude", PathOperationKind::Exclude},
  });
  for (const auto& [name, value] : kKinds) {
    if (name == kind) {
      return value;
    }
  }
  return std::nullopt;
}

std::optional<EditorApp::ZOrder> ParseZOrder(std::string_view direction) {
  static constexpr auto kOrders = std::to_array<std::pair<std::string_view, EditorApp::ZOrder>>({
      {"front", EditorApp::ZOrder::BringToFront},
      {"forward", EditorApp::ZOrder::BringForward},
      {"backward", EditorApp::ZOrder::SendBackward},
      {"back", EditorApp::ZOrder::SendToBack},
  });
  for (const auto& [name, value] : kOrders) {
    if (name == direction) {
      return value;
    }
  }
  return std::nullopt;
}

bool ApplyAttributesToElement(EditorApp& app, const svg::SVGElement& elem, const json& attrs,
                              bool directOnNewElement, std::string* error) {
  if (!attrs.is_object()) {
    *error = "attrs must be an object";
    return false;
  }
  svg::SVGElement mutableElem = elem;
  for (const auto& [key, val] : attrs.items()) {
    if (val.is_null()) {
      if (directOnNewElement) {
        mutableElem.removeAttribute(std::string_view(key));
      } else {
        app.applyMutation(EditorCommand::RemoveAttributeCommand(elem, key));
      }
      continue;
    }
    if (!val.is_string()) {
      *error = "attribute value must be a string or null: " + key;
      return false;
    }
    const std::string value = val.get<std::string>();
    if (IsUnsafeAttribute(key, value)) {
      *error = "disallowed attribute or external/script href: " + key;
      return false;
    }
    if (directOnNewElement) {
      if (!mutableElem.setAttribute(std::string_view(key), value)) {
        *error = "invalid attribute name: " + key;
        return false;
      }
    } else {
      app.applyMutation(EditorCommand::SetAttributeCommand(elem, key, value));
    }
  }
  return true;
}

bool ApplyStylesOnSelection(EditorApp& app, const json& styles, std::string* error) {
  if (!styles.is_object()) {
    *error = "styles must be an object";
    return false;
  }
  std::vector<std::pair<std::string, std::string>> owned;
  for (const auto& [prop, val] : styles.items()) {
    if (!val.is_string()) {
      *error = "style value must be a string: " + prop;
      return false;
    }
    owned.emplace_back(prop, val.get<std::string>());
  }
  std::vector<std::pair<std::string_view, std::string_view>> views;
  views.reserve(owned.size());
  for (const auto& [k, v] : owned) {
    views.emplace_back(k, v);
  }
  if (!app.setStylePropertiesOnSelection(views)) {
    *error = "failed to apply style properties";
    return false;
  }
  return true;
}

struct MutateContext {
  EditorApp& app;
  std::function<std::optional<svg::SVGElement>(std::string_view)> query;
  bool queuedNonStructural = false;
};

bool ResolveTargets(MutateContext& ctx, const json& opObj, std::vector<svg::SVGElement>* out,
                    std::string* error) {
  if (opObj.contains("selectors") && opObj["selectors"].is_array()) {
    for (const json& sel : opObj["selectors"]) {
      if (!sel.is_string()) {
        *error = "selectors entries must be strings";
        return false;
      }
      const auto elem = ctx.query(sel.get<std::string>());
      if (!elem) {
        *error = "selector matched no element: " + sel.get<std::string>();
        return false;
      }
      out->push_back(*elem);
    }
    return !out->empty();
  }
  if (opObj.contains("selector") && opObj["selector"].is_string()) {
    const auto elem = ctx.query(opObj["selector"].get<std::string>());
    if (!elem) {
      *error = "selector matched no element: " + opObj["selector"].get<std::string>();
      return false;
    }
    out->push_back(*elem);
    return true;
  }
  *out = ctx.app.selectedElements();
  if (out->empty()) {
    *error = "operation requires selector(s) or an active selection";
    return false;
  }
  return true;
}

bool OpSelect(MutateContext& ctx, const json& opObj, std::string* error) {
  bool clear = false;
  if (!ReadOptionalBool(opObj, "clear", false, &clear, error)) {
    return false;
  }
  if (clear) {
    ctx.app.clearSelection();
    return true;
  }
  std::vector<svg::SVGElement> targets;
  if (!ResolveTargets(ctx, opObj, &targets, error)) {
    return false;
  }
  ctx.app.setSelection(std::move(targets));
  return true;
}

bool OpSetAttrs(MutateContext& ctx, const json& opObj, std::string* error) {
  std::vector<svg::SVGElement> targets;
  if (!ResolveTargets(ctx, opObj, &targets, error) || !opObj.contains("attrs")) {
    if (error->empty()) {
      *error = "set_attrs requires attrs object";
    }
    return false;
  }
  for (const svg::SVGElement& target : targets) {
    if (IsLocked(target)) {
      *error = "target element is locked";
      return false;
    }
    if (!ApplyAttributesToElement(ctx.app, target, opObj["attrs"], false, error)) {
      return false;
    }
  }
  ctx.queuedNonStructural = true;
  return true;
}

bool OpSetStyles(MutateContext& ctx, const json& opObj, std::string* error) {
  std::vector<svg::SVGElement> targets;
  if (!ResolveTargets(ctx, opObj, &targets, error) || !opObj.contains("styles")) {
    if (error->empty()) {
      *error = "set_styles requires styles object";
    }
    return false;
  }
  ctx.app.setSelection(targets);
  if (!ApplyStylesOnSelection(ctx.app, opObj["styles"], error)) {
    return false;
  }
  ctx.queuedNonStructural = true;
  return true;
}

bool ResolveOptionalBeforeSibling(MutateContext& ctx, const json& opObj,
                                  std::optional<svg::SVGElement>* out, std::string* error) {
  if (!opObj.contains("before_selector") || !opObj["before_selector"].is_string()) {
    return true;
  }
  *out = ctx.query(opObj["before_selector"].get<std::string>());
  if (!out->has_value()) {
    *error = "before_selector matched no element";
    return false;
  }
  return true;
}

bool ConfigureInsertedElement(EditorApp& app, svg::SVGElement* created, const json& opObj,
                              std::string* error) {
  if (opObj.contains("attrs") &&
      !ApplyAttributesToElement(app, *created, opObj["attrs"], true, error)) {
    return false;
  }
  return true;
}

void QueueOptionalTextContent(EditorApp& app, const svg::SVGElement& elem, const json& opObj) {
  if (opObj.contains("text") && opObj["text"].is_string()) {
    app.applyMutation(EditorCommand::SetTextContentCommand(elem, opObj["text"].get<std::string>()));
  }
}

std::optional<svg::SVGElement> ResolveUnlockedInsertParent(MutateContext& ctx,
                                                           std::string_view parentSelector,
                                                           std::string* error) {
  const auto parent = ctx.query(parentSelector);
  if (!parent) {
    *error = "parent_selector matched no element: " + std::string(parentSelector);
    return std::nullopt;
  }
  if (IsLocked(*parent)) {
    *error = "parent_selector target is locked";
    return std::nullopt;
  }
  return parent;
}

bool OpInsert(MutateContext& ctx, const json& opObj, std::string* error) {
  std::string tag;
  std::string parentSelector;
  if (!ReadRequiredString(opObj, "tag", &tag, error) ||
      !ReadOptionalString(opObj, "parent_selector", "svg", &parentSelector, error)) {
    return false;
  }
  const auto parent = ResolveUnlockedInsertParent(ctx, parentSelector, error);
  if (!parent) {
    return false;
  }
  auto created = CreateTypedSvgElement(ctx.app.document().document(), tag);
  if (!created) {
    *error = "unsupported or disallowed SVG tag for insert: " + tag;
    return false;
  }
  std::optional<svg::SVGElement> beforeElem;
  if (!ConfigureInsertedElement(ctx.app, &*created, opObj, error) ||
      !ResolveOptionalBeforeSibling(ctx, opObj, &beforeElem, error)) {
    return false;
  }
  ctx.app.applyMutation(EditorCommand::InsertElementCommand(*parent, *created, beforeElem));
  QueueOptionalTextContent(ctx.app, *created, opObj);
  ctx.app.flushFrame();
  ctx.app.setSelection(*created);
  if (opObj.contains("styles") && !ApplyStylesOnSelection(ctx.app, opObj["styles"], error)) {
    return false;
  }
  ctx.queuedNonStructural = true;
  return true;
}

bool OpDelete(MutateContext& ctx, const json& opObj, std::string* error) {
  std::vector<svg::SVGElement> targets;
  if (!ResolveTargets(ctx, opObj, &targets, error)) {
    return false;
  }
  for (const svg::SVGElement& target : targets) {
    if (IsLocked(target)) {
      *error = "target element is locked";
      return false;
    }
    ctx.app.applyMutation(EditorCommand::DeleteElementCommand(target));
  }
  ctx.app.clearSelection();
  ctx.queuedNonStructural = true;
  return true;
}

bool OpTransform(MutateContext& ctx, const json& opObj, std::string* error) {
  std::vector<svg::SVGElement> targets;
  double tx = 0.0;
  double ty = 0.0;
  double rotateDeg = 0.0;
  double sx = 1.0;
  double sy = 1.0;
  if (!ResolveTargets(ctx, opObj, &targets, error) ||
      !ReadOptionalDouble(opObj, "translate_x", 0.0, &tx, error) ||
      !ReadOptionalDouble(opObj, "translate_y", 0.0, &ty, error) ||
      !ReadOptionalDouble(opObj, "rotate_deg", 0.0, &rotateDeg, error) ||
      !ReadOptionalDouble(opObj, "scale_x", 1.0, &sx, error) ||
      !ReadOptionalDouble(opObj, "scale_y", 1.0, &sy, error)) {
    return false;
  }
  const Transform2d stepFromCurrent =
      Transform2d::Scale({sx, sy}) *
      Transform2d::Rotate(rotateDeg * MathConstants<double>::kDegToRad) *
      Transform2d::Translate({tx, ty});
  for (const svg::SVGElement& target : targets) {
    const auto graphics = target.tryCast<svg::SVGGraphicsElement>();
    if (!graphics || IsLocked(target)) {
      *error = "transform target must be an unlocked graphics element";
      return false;
    }
    const Transform2d nextParentFromElement = graphics->transform() * stepFromCurrent;
    ctx.app.applyMutation(EditorCommand::SetTransformCommand(target, nextParentFromElement));
  }
  ctx.queuedNonStructural = true;
  return true;
}

void AssignOptionalIdToSelected(EditorApp& app, const json& opObj) {
  if (opObj.contains("id") && opObj["id"].is_string() && app.selectedElement()) {
    app.applyMutation(EditorCommand::SetAttributeCommand(*app.selectedElement(), "id",
                                                         opObj["id"].get<std::string>()));
    app.flushFrame();
  }
}

bool OpGroup(MutateContext& ctx, const json& opObj, std::string* error) {
  std::vector<svg::SVGElement> targets;
  if (!ResolveTargets(ctx, opObj, &targets, error)) {
    return false;
  }
  ctx.app.setSelection(targets);
  if (!ctx.app.groupSelection()) {
    *error = "groupSelection refused for current targets";
    return false;
  }
  ctx.app.flushFrame();
  AssignOptionalIdToSelected(ctx.app, opObj);
  return true;
}

bool OpUngroup(MutateContext& ctx, const json& opObj, std::string* error) {
  std::vector<svg::SVGElement> targets;
  if (!ResolveTargets(ctx, opObj, &targets, error)) {
    return false;
  }
  ctx.app.setSelection(targets);
  if (!ctx.app.ungroupSelection()) {
    *error = "ungroupSelection refused for current target";
    return false;
  }
  ctx.app.flushFrame();
  return true;
}

bool OpReorder(MutateContext& ctx, const json& opObj, std::string* error) {
  std::vector<svg::SVGElement> targets;
  std::string direction;
  if (!ResolveTargets(ctx, opObj, &targets, error) ||
      !ReadRequiredString(opObj, "direction", &direction, error)) {
    return false;
  }
  const auto zOrder = ParseZOrder(direction);
  if (!zOrder) {
    *error = "direction must be front, forward, backward, or back";
    return false;
  }
  ctx.app.setSelection(targets);
  if (!ctx.app.reorderSelectedElement(*zOrder)) {
    *error = "reorder refused for current selection";
    return false;
  }
  ctx.app.flushFrame();
  return true;
}

bool OpPathfinder(MutateContext& ctx, const json& opObj, std::string* error) {
  std::vector<svg::SVGElement> targets;
  std::string kindStr;
  if (!ResolveTargets(ctx, opObj, &targets, error) ||
      !ReadRequiredString(opObj, "kind", &kindStr, error)) {
    return false;
  }
  ctx.app.setSelection(targets);
  if (kindStr == "unbundle") {
    if (!ctx.app.unbundleCompoundPath()) {
      *error = "unbundleCompoundPath refused for current selection";
      return false;
    }
  } else {
    const auto kind = ParsePathfinderKind(kindStr);
    if (!kind || !ctx.app.applyPathOperation(*kind)) {
      *error = "pathfinder operation refused for current selection: " + kindStr;
      return false;
    }
  }
  ctx.app.flushFrame();
  AssignOptionalIdToSelected(ctx.app, opObj);
  return true;
}

bool DispatchMutateOp(MutateContext& ctx, const json& opObj, std::string* error) {
  if (!opObj.is_object()) {
    *error = "each op must be an object";
    return false;
  }
  std::string op;
  if (!ReadRequiredString(opObj, "op", &op, error)) {
    return false;
  }
  using OpFn = bool (*)(MutateContext&, const json&, std::string*);
  static constexpr auto kOps = std::to_array<std::pair<std::string_view, OpFn>>({
      {"select", &OpSelect},
      {"set_attrs", &OpSetAttrs},
      {"set_styles", &OpSetStyles},
      {"insert", &OpInsert},
      {"delete", &OpDelete},
      {"transform", &OpTransform},
      {"group", &OpGroup},
      {"ungroup", &OpUngroup},
      {"reorder", &OpReorder},
      {"pathfinder", &OpPathfinder},
  });
  for (const auto& [name, fn] : kOps) {
    if (name == op) {
      return fn(ctx, opObj, error);
    }
  }
  *error = "unknown mutate op: " + op;
  return false;
}

bool CheckExpectedRevision(const json& arguments, std::uint64_t currentRevision,
                           std::string* error) {
  if (!arguments.contains("expected_source_revision") ||
      arguments["expected_source_revision"].is_null()) {
    return true;
  }
  std::uint64_t expectedRev = 0;
  if (!ReadOptionalUint64(arguments, "expected_source_revision", 0, &expectedRev, error)) {
    return false;
  }
  if (expectedRev != currentRevision) {
    *error = "source revision conflict: expected " + std::to_string(expectedRev) +
             " but current revision is " + std::to_string(currentRevision);
    return false;
  }
  return true;
}

const json* ValidateMutateOps(const json& arguments, std::string* error) {
  const auto opsIt = arguments.find("ops");
  if (opsIt == arguments.end() || !opsIt->is_array() || opsIt->empty() ||
      opsIt->size() > kMaxMutateOps) {
    *error = "ops must be a non-empty array of at most 128 operations";
    return nullptr;
  }
  return &*opsIt;
}

void FinalizeMutateUndo(EditorApp& app, const std::string& label, const std::string& beforeSource,
                        const std::string& afterSource, std::size_t beforeUndoCount) {
  if (afterSource != beforeSource && app.undoTimeline().entryCount() == beforeUndoCount) {
    const svg::SVGElement root = app.document().document().svgElement();
    app.undoTimeline().record(label, captureDocumentSourceSnapshot(root, beforeSource),
                              captureDocumentSourceSnapshot(root, afterSource));
  }
}

}  // namespace

ToolCallResult EditorControlSession::mutateTool(const json& arguments) {
  std::string error;
  if (!ensureDocumentLoaded(&error)) {
    return MakeErrorResult(error);
  }
  (void)drainPendingWritebacks();
  if (!waitUntilIdle(&error) || !CheckExpectedRevision(arguments, sourceRevision_, &error)) {
    return MakeErrorResult(error);
  }
  const json* ops = ValidateMutateOps(arguments, &error);
  std::string label;
  if (ops == nullptr || !ReadOptionalString(arguments, "label", "MCP mutate", &label, &error)) {
    return MakeErrorResult(error);
  }

  const std::string beforeSource = currentSourceText_;
  const std::uint64_t beforeRevision = sourceRevision_;
  const std::string beforePath = currentSourcePath_;
  const std::size_t beforeUndoCount = app_.undoTimeline().entryCount();

  MutateContext ctx{
      .app = app_,
      .query = [this](std::string_view sel) { return querySelector(sel); },
  };
  for (const json& opObj : *ops) {
    if (!DispatchMutateOp(ctx, opObj, &error)) {
      currentSourceText_ = beforeSource;
      sourceRevision_ = beforeRevision;
      LoadOptions restoreOpts{
          .canvasWidth = canvasWidth_,
          .canvasHeight = canvasHeight_,
          .devicePixelRatio = devicePixelRatio_,
          .renderAfterLoad = false,
      };
      json ignoredInfo;
      std::string ignoredErr;
      (void)loadCurrentSourceText(restoreOpts, beforePath, false, &ignoredInfo, &ignoredErr);
      return MakeErrorResult(error);
    }
  }

  if (ctx.queuedNonStructural && app_.undoTimeline().entryCount() == beforeUndoCount) {
    app_.recordDocumentSourceUndoOnNextFlush(label, app_.document().document().svgElement(),
                                             beforeSource, false);
  }
  app_.flushFrame();
  syncSourceTextFromDocumentIfChanged();
  FinalizeMutateUndo(app_, label, beforeSource, currentSourceText_, beforeUndoCount);

  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"applied_ops", ops->size()},
      {"selection_count", app_.selectedElements().size()},
      {"selection", selectedElementJson()},
      {"source", sourceStateJson()},
  };
  return out;
}

}  // namespace donner::editor::mcp
