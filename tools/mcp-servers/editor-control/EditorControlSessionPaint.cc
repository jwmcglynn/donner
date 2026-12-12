/// @file
/// `paint_command`: the fill and stroke popup's paint type and gradient stop edits, through the
/// same `PaintPopupController` the editor's popup drives.

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/editor/PaintPopupController.h"
#include "tools/mcp-servers/editor-control/EditorControlSession.h"
#include "tools/mcp-servers/editor-control/EditorControlSessionInternal.h"

namespace donner::editor::mcp {
namespace {

using nlohmann::json;

/// Most elements one `paint_command` selector may select.
constexpr std::size_t kMaxPaintSelectorMatches = 256;

/// Parsed `paint_command` arguments.
struct PaintCommandArguments {
  std::string action;
  std::string selector;
  std::string property;
  std::string type;
  int index = -1;
  double offset = -1.0;
  std::string color;
  std::optional<double> opacity;
  bool render = false;
  EditorControlSession::CaptureOptions capture;
};

/// Paint type named by @p type, if it is one.
std::optional<PaintKind> PaintKindNamed(std::string_view type) {
  constexpr std::array<std::pair<std::string_view, PaintKind>, 4> kTypes = {{
      {"none", PaintKind::None},
      {"solid", PaintKind::Solid},
      {"linear", PaintKind::LinearGradient},
      {"radial", PaintKind::RadialGradient},
  }};
  for (const auto& [name, kind] : kTypes) {
    if (name == type) {
      return kind;
    }
  }
  return std::nullopt;
}

/// What a `paint_command` action needs besides the selector.
struct PaintActionSpec {
  std::string_view name;  ///< Action name.
  bool needsIndex;        ///< Whether the action names a stop by index.
  bool needsOffset;       ///< Whether the action takes a stop offset.
};

constexpr std::array<PaintActionSpec, 5> kPaintActions = {{
    {"set_type", false, false},
    {"add_stop", false, true},
    {"move_stop", true, true},
    {"remove_stop", true, false},
    {"stop_color", true, false},
}};

/// The argument @p spec's action needs that @p args lacks, if any.
std::optional<std::string> MissingActionArgument(const PaintActionSpec& spec,
                                                 const PaintCommandArguments& args) {
  if (spec.name == "set_type" && !PaintKindNamed(args.type).has_value()) {
    return std::string("set_type needs type 'none', 'solid', 'linear' or 'radial'");
  }
  if (spec.needsIndex && args.index < 0) {
    return args.action + " needs a stop index";
  }
  if (spec.needsOffset && (args.offset < 0.0 || args.offset > 1.0)) {
    return args.action + " needs an offset in [0, 1]";
  }
  if (spec.name == "stop_color" && args.color.empty() && !args.opacity.has_value()) {
    return std::string("stop_color needs a color, an opacity, or both");
  }
  return std::nullopt;
}

/// Read the action, target and render arguments into @p out.
bool ReadPaintTargetArguments(const json& arguments, PaintCommandArguments* out,
                              std::string* error) {
  return ReadRequiredString(arguments, "action", &out->action, error) &&
         ReadRequiredString(arguments, "selector", &out->selector, error) &&
         ReadOptionalString(arguments, "property", "fill", &out->property, error) &&
         ReadOptionalBool(arguments, "render", false, &out->render, error) &&
         ReadCaptureOptions(arguments, false, &out->capture, error);
}

/// Read the optional `opacity` argument into @p out.
bool ReadOpacityArgument(const json& arguments, PaintCommandArguments* out, std::string* error) {
  if (!arguments.contains("opacity")) {
    return true;
  }
  double opacity = 0.0;
  if (!ReadOptionalDouble(arguments, "opacity", 0.0, &opacity, error)) {
    return false;
  }
  out->opacity = opacity;
  return true;
}

/// Read the paint type and stop arguments into @p out.
bool ReadPaintEditArguments(const json& arguments, PaintCommandArguments* out, std::string* error) {
  return ReadOptionalString(arguments, "type", "", &out->type, error) &&
         ReadOptionalInt(arguments, "index", -1, &out->index, error) &&
         ReadOptionalDouble(arguments, "offset", -1.0, &out->offset, error) &&
         ReadOptionalString(arguments, "color", "", &out->color, error) &&
         ReadOpacityArgument(arguments, out, error);
}

/// Read and validate `paint_command` arguments into @p out. Returns the error message on failure.
std::optional<std::string> ReadPaintCommandArguments(const json& arguments,
                                                     PaintCommandArguments* out) {
  std::string error;
  if (!ReadPaintTargetArguments(arguments, out, &error) ||
      !ReadPaintEditArguments(arguments, out, &error)) {
    return error;
  }
  const auto spec =
      std::ranges::find(kPaintActions, std::string_view(out->action), &PaintActionSpec::name);
  if (spec == kPaintActions.end()) {
    return std::string(
        "action must be 'set_type', 'add_stop', 'move_stop', 'remove_stop' or 'stop_color'");
  }
  if (out->property != "fill" && out->property != "stroke") {
    return std::string("property must be 'fill' or 'stroke'");
  }
  if (out->opacity.has_value() && (*out->opacity < 0.0 || *out->opacity > 1.0)) {
    return std::string("opacity must be in [0, 1]");
  }
  return MissingActionArgument(*spec, *out);
}

/**
 * Parse @p args' stop color, rejecting `currentColor`. A color's alpha becomes the stop opacity,
 * since a stop color is opaque; giving both an alpha and an opacity is an error.
 *
 * @param args Arguments; their opacity is set from the color's alpha.
 * @param color Receives the parsed color.
 * @return The error message on failure.
 */
std::optional<std::string> ReadStopColor(PaintCommandArguments& args,
                                         std::optional<css::RGBA>* color) {
  if (args.color.empty()) {
    return std::nullopt;
  }
  const std::optional<css::Color> parsed = ParseAuthoredColor(args.color);
  if (!parsed.has_value() || parsed->isCurrentColor()) {
    return "color is not a CSS color: " + args.color;
  }
  *color = parsed->asRGBA();
  if ((*color)->a != 0xFF) {
    if (args.opacity.has_value()) {
      return std::string("give a stop's opacity either as the color's alpha or as opacity");
    }
    args.opacity = static_cast<double>((*color)->a) / 255.0;
  }
  return std::nullopt;
}

/// Set the selected stop's color and opacity, as the popup's stop controls do in one gesture.
PaintEditResult ApplyStopColor(EditorApp& app, PaintPopupController& popup,
                               const PaintCommandArguments& args, const css::RGBA* color) {
  popup.beginContinuousEdit(app, "Change stop color");
  PaintEditResult result = PaintEditResult::NoChange;
  if (color != nullptr) {
    result = popup.setSelectedStopColor(app, *color);
    app.flushFrame();
    popup.refresh(app, popup.property());
  }
  const bool colorFailed =
      result == PaintEditResult::ReadOnly || result == PaintEditResult::InvalidRequest;
  if (args.opacity.has_value() && !colorFailed) {
    const PaintEditResult opacityResult = popup.setSelectedStopOpacity(app, *args.opacity);
    result = opacityResult == PaintEditResult::NoChange ? result : opacityResult;
    app.flushFrame();
  }
  popup.endContinuousEdit(app);
  return result;
}

/// Run @p args through @p popup for @p app's selection.
PaintEditResult RunPaintAction(EditorApp& app, PaintPopupController& popup,
                               const PaintCommandArguments& args, const css::RGBA* color) {
  const auto index = static_cast<std::size_t>(std::max(args.index, 0));
  if (args.action == "set_type") {
    return popup.setPaintType(app, *PaintKindNamed(args.type));
  }
  if (args.action == "add_stop") {
    return popup.addStop(app, args.offset);
  }
  if (args.action == "remove_stop") {
    return popup.removeStop(app, index);
  }
  popup.selectStop(index);
  if (popup.selectedStop() != index) {
    return PaintEditResult::InvalidRequest;
  }
  if (args.action == "move_stop") {
    return popup.setSelectedStopOffset(app, args.offset);
  }
  return ApplyStopColor(app, popup, args, color);
}

std::string_view StatusFor(PaintEditResult result) {
  switch (result) {
    case PaintEditResult::Applied: return "applied";
    case PaintEditResult::NoChange: return "no_change";
    case PaintEditResult::ReadOnly: return "read_only";
    case PaintEditResult::InvalidRequest: return "invalid_request";
  }
  return "invalid_request";
}

template <typename T>
std::string Streamed(const T& value) {
  std::ostringstream out;
  out << value;
  return out.str();
}

/// The popup's view of the selection's paint.
json PaintStateJson(const PaintPopupController& popup) {
  json stops = json::array();
  if (popup.gradient().has_value()) {
    for (const GradientStopDescription& stop : popup.gradient()->stops) {
      stops.push_back(json{
          {"offset", stop.offset}, {"color", stop.color.toHexString()}, {"opacity", stop.opacity}});
    }
  }
  const TargetPaint& paint = popup.description().paint;
  return json{
      {"kind", Streamed(popup.kind())},
      {"read_only_reason",
       paint.readOnlyReason.has_value() ? json(Streamed(*paint.readOnlyReason)) : json(nullptr)},
      {"gradient_id", popup.gradient().has_value()
                          ? json(std::string(popup.gradient()->gradient.id().str()))
                          : json(nullptr)},
      {"stops", std::move(stops)},
      {"selected_stop",
       popup.selectedStop().has_value() ? json(*popup.selectedStop()) : json(nullptr)},
  };
}

}  // namespace

ToolCallResult EditorControlSession::paintCommand(const json& arguments) {
  std::string error;
  if (!ensureDocumentLoaded(&error)) {
    return MakeErrorResult(error);
  }
  (void)drainPendingWritebacks();

  PaintCommandArguments args;
  if (const std::optional<std::string> argumentError =
          ReadPaintCommandArguments(arguments, &args)) {
    return MakeErrorResult(*argumentError);
  }
  std::optional<css::RGBA> color;
  if (const std::optional<std::string> colorError = ReadStopColor(args, &color)) {
    return MakeErrorResult(*colorError);
  }
  // Every match is selected, as a shift-click multi-selection would be.
  std::vector<svg::SVGElement> targets =
      querySelectorAll(args.selector, kMaxPaintSelectorMatches + 1u);
  if (targets.empty()) {
    return MakeErrorResult("selector did not match an element: " + args.selector);
  }
  if (targets.size() > kMaxPaintSelectorMatches) {
    return MakeErrorResult("selector matched more than " +
                           std::to_string(kMaxPaintSelectorMatches) +
                           " elements: " + args.selector);
  }
  app_.setSelection(std::move(targets));

  const std::size_t undoBefore = app_.undoTimeline().entryCount();
  PaintPopupController popup;
  popup.refresh(app_, args.property == "fill" ? PaintProperty::Fill : PaintProperty::Stroke);
  const PaintEditResult result =
      RunPaintAction(app_, popup, args, color.has_value() ? &*color : nullptr);
  app_.flushFrame();
  syncSourceTextFromDocumentIfChanged();
  popup.refresh(app_, popup.property());

  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"action", args.action},
      {"selector", args.selector},
      {"property", args.property},
      {"status", StatusFor(result)},
      {"undo_steps_added", static_cast<std::int64_t>(app_.undoTimeline().entryCount()) -
                               static_cast<std::int64_t>(undoBefore)},
      {"paint", PaintStateJson(popup)},
      {"source", sourceStateJson()},
  };
  if (args.render) {
    std::vector<CapturedRenderResult> renderResults;
    if (!renderCurrentFrame(&renderResults, &error)) {
      return MakeErrorResult(error);
    }
    out.body["render_stages"] =
        RenderResultsJson(renderResults, &out, args.capture, "paint_command");
  }
  out.body["attached_image_count"] = out.images.size();
  return out;
}

}  // namespace donner::editor::mcp
