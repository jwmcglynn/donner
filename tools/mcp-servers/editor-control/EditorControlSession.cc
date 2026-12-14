#include "tools/mcp-servers/editor-control/EditorControlSession.h"

#include <fcntl.h>
#include <pixelmatch/pixelmatch.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/css/CSS.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/LayersPanel.h"
#include "donner/editor/PresentationRenderScheduler.h"
#include "donner/editor/PresentedFrameComposer.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/editor/SelectionTransformHandles.h"
#include "donner/editor/TextPatch.h"
#include "donner/editor/repro/GlRnrReplay.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/compositor/ScopedCompositorHint.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "tools/mcp-servers/editor-control/EditorControlSessionInternal.h"

namespace donner::editor::mcp {
namespace {

using nlohmann::json;

json ElementJson(const svg::SVGElement& element) {
  const Entity entity = element.entity();
  return element.withReadAccess([&element, entity](svg::DocumentReadAccess&, EntityHandle) {
    return json{
        {"entity", EntityToJsonValue(entity)},
        {"tag", element.tagName().toString()},
        {"id", std::string(element.id())},
        {"class", std::string(element.className())},
    };
  });
}

}  // namespace

EditorControlSession::EditorControlSession(EditorControlSessionOptions options)
    : selectTool_(std::make_unique<SelectTool>()), options_(options) {}

EditorControlSession::~EditorControlSession() = default;

namespace {

json AgentToolList() {
  return json::array({
      {
          {"name", "document"},
          {"description",
           "Load, save, read, revision-guarded patch, undo, or redo the live SVG document."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"op",
                     {{"type", "string"},
                      {"enum", json::array({"load_file", "load_svg", "save", "get_source",
                                            "patch_source", "undo", "redo"})}}},
                    {"path", {{"type", "string"}}},
                    {"svg_source", {{"type", "string"}}},
                    {"expected_source_revision", {{"type", "integer"}, {"minimum", 0}}},
                    {"replace_source", {{"type", "string"}}},
                    {"edits",
                     {{"type", "array"},
                      {"items",
                       {{"type", "object"},
                        {"properties",
                         {
                             {"offset", {{"type", "integer"}, {"minimum", 0}}},
                             {"delete_count", {{"type", "integer"}, {"minimum", 0}}},
                             {"insert", {{"type", "string"}}},
                         }},
                        {"required", json::array({"offset"})}}}}},
                    {"offset", {{"type", "integer"}, {"minimum", 0}}},
                    {"length", {{"type", "integer"}, {"minimum", 0}}},
                    {"canvas_width", {{"type", "integer"}, {"minimum", 1}}},
                    {"canvas_height", {{"type", "integer"}, {"minimum", 1}}},
                    {"render_after_load", {{"type", "boolean"}}},
                }},
               {"required", json::array({"op"})},
           }},
      },
      {
          {"name", "inspect"},
          {"description",
           "Inspect DOM summary, CSS selector matches, point hit-test stack, or vector "
           "cleanliness."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"op",
                     {{"type", "string"},
                      {"enum", json::array({"summary", "selector", "pick", "cleanliness"})}}},
                    {"selector", {{"type", "string"}}},
                    {"x", {{"type", "number"}}},
                    {"y", {{"type", "number"}}},
                    {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 256}}},
                }},
               {"required", json::array({"op"})},
           }},
      },
      {
          {"name", "mutate"},
          {"description",
           "Apply an atomic revision-guarded batch of DOM edits (select, set_attrs, set_styles, "
           "insert, delete, transform, group, ungroup, reorder, pathfinder) as one undo step."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"expected_source_revision", {{"type", "integer"}, {"minimum", 0}}},
                    {"label", {{"type", "string"}}},
                    {"ops",
                     {{"type", "array"},
                      {"minItems", 1},
                      {"maxItems", 128},
                      {"items",
                       {{"type", "object"},
                        {"properties",
                         {
                             {"op",
                              {{"type", "string"},
                               {"enum", json::array({"select", "set_attrs", "set_styles", "insert",
                                                     "delete", "transform", "group", "ungroup",
                                                     "reorder", "pathfinder"})}}},
                         }},
                        {"required", json::array({"op"})}}}}},
                }},
               {"required", json::array({"ops"})},
           }},
      },
      {
          {"name", "animate"},
          {"description",
           "Inspect or author SMIL keyframes, discrete cel tracks, portable bone rigs, artwork "
           "binding, and skeletal IK poses."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"op",
                     {{"type", "string"},
                      {"enum", json::array({"inspect", "seek", "set_keyframe", "rig_bone",
                                            "bind_artwork", "pose_ik"})}}},
                    {"selector", {{"type", "string"}}},
                    {"frame", {{"type", "integer"}, {"minimum", 0}, {"maximum", 48}}},
                    {"time_seconds", {{"type", "number"}, {"minimum", 0}}},
                    {"channel",
                     {{"type", "string"},
                      {"enum", json::array({"position", "rotation", "drawing"})}}},
                    {"x", {{"type", "number"}}},
                    {"y", {{"type", "number"}}},
                    {"angle_deg", {{"type", "number"}}},
                    {"drawing_ref", {{"type", "string"}}},
                    {"curve", {{"description", "Preset name or [x1,y1,x2,y2]."}}},
                    {"start_x", {{"type", "number"}}},
                    {"start_y", {{"type", "number"}}},
                    {"end_x", {{"type", "number"}}},
                    {"end_y", {{"type", "number"}}},
                    {"parent_bone", {{"type", "string"}}},
                    {"bind_selectors", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                    {"bone_selector", {{"type", "string"}}},
                    {"target_x", {{"type", "number"}}},
                    {"target_y", {{"type", "number"}}},
                }},
               {"required", json::array({"op"})},
           }},
      },
      {
          {"name", "render"},
          {"description",
           "Render one frame or a multi-timestamp strip, optionally saving PNGs and computing "
           "pixelmatch reference diffs with worst-tile SVG element attribution."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"time_seconds", {{"type", "number"}, {"minimum", 0}}},
                    {"times_seconds",
                     {{"type", "array"}, {"maxItems", 64}, {"items", {{"type", "number"}}}}},
                    {"canvas_width", {{"type", "integer"}, {"minimum", 1}}},
                    {"canvas_height", {{"type", "integer"}, {"minimum", 1}}},
                    {"include_image", {{"type", "boolean"}}},
                    {"output_png_path", {{"type", "string"}}},
                    {"reference_png_path", {{"type", "string"}}},
                    {"diff_png_path", {{"type", "string"}}},
                    {"tile_size", {{"type", "integer"}, {"minimum", 8}, {"maximum", 512}}},
                    {"top_tiles", {{"type", "integer"}, {"minimum", 1}, {"maximum", 32}}},
                    {"threshold", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
                }},
           }},
      },
  });
}

}  // namespace

json EditorControlSession::toolList(ToolProfile profile) {
  json tools = AgentToolList();
  if (profile == ToolProfile::Agent) {
    return tools;
  }
  json legacy = json::array({
      {
          {"name", "load_document"},
          {"description", "Load an SVG file into the headless Donner editor session."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"svg_path", {{"type", "string"}, {"description", "Path to an SVG file."}}},
                    {"canvas_width", {{"type", "integer"}, {"minimum", 1}}},
                    {"canvas_height", {{"type", "integer"}, {"minimum", 1}}},
                    {"device_pixel_ratio", {{"type", "number"}, {"default", 1.0}}},
                    {"render_after_load", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"svg_path"})},
           }},
      },
      {
          {"name", "load_svg"},
          {"description", "Load SVG source bytes directly into the headless editor session."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"svg_source", {{"type", "string"}, {"description", "Complete SVG XML."}}},
                    {"source_path", {{"type", "string"}}},
                    {"canvas_width", {{"type", "integer"}, {"minimum", 1}}},
                    {"canvas_height", {{"type", "integer"}, {"minimum", 1}}},
                    {"device_pixel_ratio", {{"type", "number"}, {"default", 1.0}}},
                    {"render_after_load", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"svg_source"})},
           }},
      },
      {
          {"name", "get_svg_source"},
          {"description",
           "Return the editable SVG source draft currently owned by the headless editor session. "
           "The draft includes the source writeback of every gesture completed by an earlier "
           "tool call."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"offset", {{"type", "integer"}, {"minimum", 0}, {"default", 0}}},
                    {"length", {{"type", "integer"}, {"minimum", 0}}},
                }},
           }},
      },
      {
          {"name", "edit_svg_source"},
          {"description",
           "Apply incremental text edits to the editable SVG source draft, then parse and "
           "optionally render the result when the draft is valid."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"replace_source",
                     {{"type", "string"},
                      {"description", "Optional complete replacement for the SVG draft."}}},
                    {"source_path", {{"type", "string"}}},
                    {"expected_source_revision",
                     {{"type", "integer"},
                      {"minimum", 0},
                      {"description",
                       "Optional guard: reject the edit if the source draft has changed."}}},
                    {"edits",
                     {{"type", "array"},
                      {"items",
                       {{"type", "object"},
                        {"properties",
                         {
                             {"offset", {{"type", "integer"}, {"minimum", 0}}},
                             {"delete_count",
                              {{"type", "integer"}, {"minimum", 0}, {"default", 0}}},
                             {"insert", {{"type", "string"}, {"default", ""}}},
                         }},
                        {"required", json::array({"offset"})}}}}},
                    {"dispatch",
                     {{"type", "string"},
                      {"enum", json::array({"reload", "source_pane"})},
                      {"default", "reload"},
                      {"description",
                       "'reload' parses the whole draft. 'source_pane' applies each edit as one "
                       "source-pane keystroke through the editor's incremental source sync; "
                       "source_path "
                       "must remain unchanged."}}},
                    {"allow_parse_failure", {{"type", "boolean"}, {"default", true}}},
                    {"render_after_edit", {{"type", "boolean"}, {"default", true}}},
                    {"canvas_width", {{"type", "integer"}, {"minimum", 1}}},
                    {"canvas_height", {{"type", "integer"}, {"minimum", 1}}},
                    {"device_pixel_ratio", {{"type", "number"}, {"default", 1.0}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", true}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
           }},
      },
      {
          {"name", "select_by_selector"},
          {"description",
           "Select the first element matching a CSS selector, in document order starting with the "
           "root <svg> (for example `:root`)."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"selector", {{"type", "string"}}},
                    {"render", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"selector"})},
           }},
      },
      {
          {"name", "click_layer_button"},
          {"description",
           "Find a Layers-panel row by CSS selector and click one of its row buttons through the "
           "same shared handler used by the UI."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"selector", {{"type", "string"}}},
                    {"button",
                     {{"type", "string"},
                      {"enum", json::array({"visibility", "lock"})},
                      {"default", "visibility"}}},
                    {"render_after_click", {{"type", "boolean"}, {"default", true}}},
                    {"include_display_before_render", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", true}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"include_display_frame", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"selector"})},
           }},
      },
      {
          {"name", "layer_command"},
          {"description",
           "Run a Layers-panel edit through the same LayersPanel handlers as its footer buttons, "
           "row context menu and Delete key. `add_layer` adds an empty layer above the layer "
           "holding `selector`'s element, or when `selector` is omitted above the layer holding "
           "the current selection (on top when nothing is selected), and selects it. `delete` "
           "and `duplicate` select `selector`'s element first. A locked element, or a locked "
           "layer parent for `add_layer`, is refused (`status` \"refused_locked\"). `add_layer` "
           "and `duplicate` are refused (`status` \"refused\" with a `reason`) when the document "
           "is too large to check that a new id is unused. Deleting an "
           "element other objects reference "
           "returns `status` \"needs_confirmation\" with the dependent count and changes nothing "
           "unless `confirm_dependents` is true. Each applied edit is one undo step."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"action",
                     {{"type", "string"},
                      {"enum", json::array({"add_layer", "delete", "duplicate"})}}},
                    {"selector", {{"type", "string"}}},
                    {"confirm_dependents", {{"type", "boolean"}, {"default", false}}},
                    {"render", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"action"})},
           }},
      },
      {
          {"name", "paint_command"},
          {"description",
           "Edit fill or stroke paint through the same handlers as the toolbar fill and stroke "
           "popup. Every element `selector` matches, at most 256, is selected first. `set_type` "
           "sets the paint "
           "type (`none`, `solid`, `linear`, `radial`); a new gradient fades the current color to "
           "white, or to black when the color is light, and each selected object gets its own. "
           "`add_stop` adds a stop at `offset`, `move_stop` moves stop `index` to `offset`, "
           "`remove_stop` removes stop `index` (a gradient keeps two), and `stop_color` sets stop "
           "`index`'s `color` and/or `opacity`; a color's alpha becomes the stop opacity. Stop "
           "and gradient edits need every selected object to show the same gradient. A gradient "
           "that objects outside the selection also "
           "use is copied first, so they do not change. `status` is \"applied\", \"no_change\", "
           "\"read_only\" (see `paint.read_only_reason`) or \"invalid_request\". Each applied "
           "edit is one undo step."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"action",
                     {{"type", "string"},
                      {"enum", json::array({"set_type", "add_stop", "move_stop", "remove_stop",
                                            "stop_color"})}}},
                    {"selector", {{"type", "string"}}},
                    {"property",
                     {{"type", "string"},
                      {"enum", json::array({"fill", "stroke"})},
                      {"default", "fill"}}},
                    {"type",
                     {{"type", "string"},
                      {"enum", json::array({"none", "solid", "linear", "radial"})}}},
                    {"index", {{"type", "integer"}, {"minimum", 0}}},
                    {"offset", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
                    {"color", {{"type", "string"}, {"description", "CSS color, e.g. #ff0000."}}},
                    {"opacity", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
                    {"render", {{"type", "boolean"}, {"default", false}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"include_display_frame", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"action", "selector"})},
           }},
      },
      {
          {"name", "history"},
          {"description",
           "Undo or redo one entry of the editor's undo timeline through the same EditorApp path "
           "as Edit > Undo / Redo and the canvas Cmd+Z / Cmd+Shift+Z shortcuts. `applied` "
           "reports that an entry was consumed; compare the source to see what changed."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"action", {{"type", "string"}, {"enum", json::array({"undo", "redo"})}}},
                    {"render_after", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"action"})},
           }},
      },
      {
          {"name", "set_active_tool"},
          {"description",
           "Set the active headless canvas tool. Recorded .rnr sessions store this as a semantic "
           "action so replay dispatches later pointer frames through the same tool."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"tool",
                     {{"type", "string"},
                      {"enum", ReplayToolNamesJson()},
                      {"description", "Canvas tool to activate."}}},
                }},
               {"required", json::array({"tool"})},
           }},
      },
      {
          {"name", "pointer_gesture"},
          {"description",
           "Dispatch a recorded click, double-click, or drag through the active canvas tool. "
           "Idle tail frames make timed chrome such as caret blink replayable. The reported "
           "source includes the gesture's writeback."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"start_x", {{"type", "number"}}},
                    {"start_y", {{"type", "number"}}},
                    {"end_x", {{"type", "number"}}},
                    {"end_y", {{"type", "number"}}},
                    {"frames", {{"type", "integer"}, {"minimum", 1}, {"maximum", kMaxDragFrames}}},
                    {"click_count",
                     {{"type", "integer"}, {"minimum", 1}, {"maximum", 2}, {"default", 1}}},
                    {"shift", {{"type", "boolean"}, {"default", false}}},
                    {"option", {{"type", "boolean"}, {"default", false}}},
                    {"idle_frames",
                     {{"type", "integer"},
                      {"minimum", 0},
                      {"maximum", kMaxDragFrames},
                      {"default", 0}}},
                    {"render_after_gesture", {{"type", "boolean"}, {"default", false}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"start_x", "start_y"})},
           }},
      },
      {
          {"name", "set_style_property"},
          {"description",
           "Set active fill/stroke paint and merge the same CSS style property into the current "
           "selection when one exists."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"property",
                     {{"type", "string"},
                      {"description", "CSS property name, usually fill or stroke."}}},
                    {"value",
                     {{"type", "string"}, {"description", "CSS property value, e.g. #ff0000."}}},
                    {"render_after_set", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"property", "value"})},
           }},
      },
      {
          {"name", "pen_path"},
          {"description",
           "Create a path by dispatching document-space clicks through PenTool. The tool records "
           "the active-tool action and per-click frames into an active .rnr recording."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"points",
                     {{"type", "array"},
                      {"items",
                       {{"type", "object"},
                        {"properties",
                         {
                             {"x", {{"type", "number"}}},
                             {"y", {{"type", "number"}}},
                         }},
                        {"required", json::array({"x", "y"})}}},
                      {"minItems", 1},
                      {"maxItems", kMaximumPenPathPoints}}},
                    {"close", {{"type", "boolean"}, {"default", false}}},
                    {"commit_open", {{"type", "boolean"}, {"default", true}}},
                    {"render_after_path", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"points"})},
           }},
      },
      {
          {"name", "drag_selector"},
          {"description",
           "Find an element by CSS selector and synthesize click-and-drag frames through "
           "SelectTool."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"selector", {{"type", "string"}}},
                    {"delta_x", {{"type", "number"}, {"default", 16.0}}},
                    {"delta_y", {{"type", "number"}, {"default", 0.0}}},
                    {"frames", {{"type", "integer"}, {"minimum", 1}, {"maximum", kMaxDragFrames}}},
                    {"selection_mode",
                     {{"type", "string"},
                      {"enum", json::array({"hit_test", "direct"})},
                      {"default", "direct"}}},
                    {"render_mouse_down", {{"type", "boolean"}, {"default", true}}},
                    {"release", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", true}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"include_display_frame", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"selector"})},
           }},
      },
      {
          {"name", "transform_selector"},
          {"description",
           "Find an element by CSS selector and synthesize selection transform-handle drag "
           "frames through SelectTool. Use mode='scale'/'resize' for corner scale handles or "
           "mode='rotate' for the rotate ring."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"selector", {{"type", "string"}}},
                    {"mode",
                     {{"type", "string"},
                      {"enum", json::array({"scale", "resize", "rotate"})},
                      {"default", "scale"}}},
                    {"corner",
                     {{"type", "string"},
                      {"enum",
                       json::array({"top_left", "top_right", "bottom_right", "bottom_left"})},
                      {"default", "bottom_right"}}},
                    {"delta_x", {{"type", "number"}, {"default", 16.0}}},
                    {"delta_y", {{"type", "number"}, {"default", 0.0}}},
                    {"frames", {{"type", "integer"}, {"minimum", 1}, {"maximum", kMaxDragFrames}}},
                    {"shift", {{"type", "boolean"}, {"default", false}}},
                    {"option", {{"type", "boolean"}, {"default", false}}},
                    {"pixels_per_doc_unit",
                     {{"type", "number"},
                      {"description",
                       "Optional override for screen-pixel-stable transform handle hit testing."}}},
                    {"render_mouse_down", {{"type", "boolean"}, {"default", true}}},
                    {"release", {{"type", "boolean"}, {"default", true}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", true}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"include_display_frame", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"selector"})},
           }},
      },
      {
          {"name", "render_frame"},
          {"description", "Render the current editor state and return split compositor tiles."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"include_final_frame", {{"type", "boolean"}, {"default", true}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
           }},
      },
      {
          {"name", "session_state"},
          {"description",
           "Return selection, canvas, and compositor diagnostics. Completed gesture writebacks "
           "are applied first, so the source and dirty state include the last gesture."},
          {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
      },
      {
          {"name", "inspector_state"},
          {"description",
           "Return the Inspector panel's model for the current selection: whether a single "
           "element is inspected, its title, the document-space bounds behind the Position and "
           "Size fields (null when the Inspector has none), and its transform."},
          {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
      },
      {
          {"name", "start_rnr_recording"},
          {"description", "Start recording subsequent MCP-driven editor gestures to an .rnr file."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"output_path", {{"type", "string"}}},
                    {"svg_path", {{"type", "string"}}},
                    {"window_width", {{"type", "integer"}, {"minimum", 1}}},
                    {"window_height", {{"type", "integer"}, {"minimum", 1}}},
                    {"display_scale", {{"type", "number"}, {"default", 1.0}}},
                    {"frame_delta_ms", {{"type", "number"}, {"default", 16.6666667}}},
                }},
           }},
      },
      {
          {"name", "stop_rnr_recording"},
          {"description", "Stop the active .rnr recording and optionally write it to disk."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"output_path", {{"type", "string"}}},
                    {"write_file", {{"type", "boolean"}, {"default", true}}},
                }},
           }},
      },
      {
          {"name", "rnr_recording_state"},
          {"description", "Return the current .rnr recording state."},
          {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
      },
      {
          {"name", "replay_rnr"},
          {"description", "Replay an .rnr file through the headless editor session."},
          {"inputSchema",
           {
               {"type", "object"},
               {"properties",
                {
                    {"rnr_path", {{"type", "string"}}},
                    {"svg_path", {{"type", "string"}}},
                    {"render_each_frame", {{"type", "boolean"}, {"default", true}}},
                    {"simulate_editor_shell_frame_loop", {{"type", "boolean"}, {"default", false}}},
                    {"gl_readback", {{"type", "boolean"}, {"default", false}}},
                    {"gl_capture_frame", {{"type", "integer"}, {"minimum", 0}}},
                    {"gl_capture_left_mousedown", {{"type", "integer"}, {"minimum", 1}}},
                    {"gl_max_frame", {{"type", "integer"}, {"minimum", 0}}},
                    {"gl_crop",
                     {{"type", "string"},
                      {"enum", json::array({"full", "render-pane", "document-canvas"})},
                      {"default", "full"}}},
                    {"gl_output_dir", {{"type", "string"}}},
                    {"gl_visible", {{"type", "boolean"}, {"default", false}}},
                    {"gl_pace", {{"type", "boolean"}, {"default", true}}},
                    {"gl_worker_document_hold_start_frame", {{"type", "integer"}, {"minimum", 0}}},
                    {"gl_worker_document_hold_end_frame", {{"type", "integer"}, {"minimum", 1}}},
                    {"gl_drive_document_input", {{"type", "boolean"}, {"default", false}}},
                    {"gl_source_pane_visible", {{"type", "boolean"}, {"default", false}}},
                    {"gl_timeout_ms",
                     {{"type", "integer"},
                      {"minimum", 1},
                      {"maximum", kMaximumGlReplayTimeoutMs},
                      {"default", 120000}}},
                    {"include_gl_images", {{"type", "boolean"}, {"default", true}}},
                    {"include_frame_results", {{"type", "boolean"}, {"default", true}}},
                    {"max_frame_results",
                     {{"type", "integer"},
                      {"minimum", 0},
                      {"maximum", kMaximumRetainedReplayFrameResults},
                      {"default", kMaximumRetainedReplayFrameResults}}},
                    {"stop_after_mouse_ups", {{"type", "integer"}, {"minimum", 0}}},
                    {"include_display_diff", {{"type", "boolean"}, {"default", false}}},
                    {"include_final_frame", {{"type", "boolean"}, {"default", false}}},
                    {"include_tile_images", {{"type", "boolean"}, {"default", false}}},
                    {"embed_png_base64", {{"type", "boolean"}, {"default", false}}},
                }},
               {"required", json::array({"rnr_path"})},
           }},
      },
  });
  for (auto& tool : legacy) {
    tools.push_back(std::move(tool));
  }
  return tools;
}

ToolCallResult EditorControlSession::handleToolCall(std::string_view name, const json& arguments) {
  if (!arguments.is_object()) {
    return MakeErrorResult("tool arguments must be a JSON object");
  }
  if (!options_.allowFilesystemIo && (name == "load_document" || name == "start_rnr_recording" ||
                                      name == "stop_rnr_recording" || name == "replay_rnr")) {
    return MakeErrorResult("filesystem I/O is disabled in this session");
  }

  using Handler = ToolCallResult (*)(EditorControlSession&, const json&);
  static constexpr auto kHandlers = std::to_array<std::pair<std::string_view, Handler>>({
      {"document", [](EditorControlSession& s, const json& a) { return s.documentTool(a); }},
      {"inspect", [](EditorControlSession& s, const json& a) { return s.inspectTool(a); }},
      {"mutate", [](EditorControlSession& s, const json& a) { return s.mutateTool(a); }},
      {"animate", [](EditorControlSession& s, const json& a) { return s.animateTool(a); }},
      {"render", [](EditorControlSession& s, const json& a) { return s.renderTool(a); }},
      {"load_document", [](EditorControlSession& s, const json& a) { return s.loadDocument(a); }},
      {"load_svg", [](EditorControlSession& s, const json& a) { return s.loadSvg(a); }},
      {"get_svg_source", [](EditorControlSession& s, const json& a) { return s.getSvgSource(a); }},
      {"edit_svg_source",
       [](EditorControlSession& s, const json& a) { return s.editSvgSource(a); }},
      {"select_by_selector",
       [](EditorControlSession& s, const json& a) { return s.selectBySelector(a); }},
      {"click_layer_button",
       [](EditorControlSession& s, const json& a) { return s.clickLayerButton(a); }},
      {"layer_command", [](EditorControlSession& s, const json& a) { return s.layerCommand(a); }},
      {"paint_command", [](EditorControlSession& s, const json& a) { return s.paintCommand(a); }},
      {"history", [](EditorControlSession& s, const json& a) { return s.historyAction(a); }},
      {"set_active_tool",
       [](EditorControlSession& s, const json& a) { return s.setActiveTool(a); }},
      {"set_style_property",
       [](EditorControlSession& s, const json& a) { return s.setStyleProperty(a); }},
      {"pen_path", [](EditorControlSession& s, const json& a) { return s.penPath(a); }},
      {"drag_selector", [](EditorControlSession& s, const json& a) { return s.dragSelector(a); }},
      {"transform_selector",
       [](EditorControlSession& s, const json& a) { return s.transformSelector(a); }},
      {"pointer_gesture",
       [](EditorControlSession& s, const json& a) { return s.pointerGesture(a); }},
      {"render_frame", [](EditorControlSession& s, const json& a) { return s.renderFrameTool(a); }},
      {"inspector_state",
       [](EditorControlSession& s, const json& a) { return s.inspectorState(a); }},
      {"session_state", [](EditorControlSession& s, const json& a) { return s.sessionState(a); }},
      {"start_rnr_recording",
       [](EditorControlSession& s, const json& a) { return s.startRnrRecording(a); }},
      {"stop_rnr_recording",
       [](EditorControlSession& s, const json& a) { return s.stopRnrRecording(a); }},
      {"rnr_recording_state",
       [](EditorControlSession& s, const json& a) { return s.rnrRecordingState(a); }},
      {"replay_rnr", [](EditorControlSession& s, const json& a) { return s.replayRnr(a); }},
  });
  for (const auto& [toolName, handler] : kHandlers) {
    if (toolName == name) {
      return handler(*this, arguments);
    }
  }

  return MakeErrorResult("unknown tool: " + std::string(name));
}

bool EditorControlSession::syncCanvasSize(const ViewportState& viewport) {
  if (!app_.hasDocument()) {
    return false;
  }

  const Vector2i desired = viewport.desiredCanvasSize();
  const Vector2i current = app_.document().document().canvasSize();
  if (desired == current) {
    return false;
  }

  app_.document().document().setCanvasSize(desired.x, desired.y);
  canvasWidth_ = desired.x;
  canvasHeight_ = desired.y;
  devicePixelRatio_ = viewport.devicePixelRatio;
  return true;
}

void EditorControlSession::syncSourceTextFromDocumentIfChanged() {
  if (!app_.hasDocument() || !app_.document().document().hasSourceStore()) {
    return;
  }

  const std::string sourceAfter(app_.document().document().source());
  if (sourceAfter == currentSourceText_) {
    return;
  }

  currentSourceText_ = sourceAfter;
  ++sourceRevision_;
  loadedSourceRevision_ = sourceRevision_;
  lastParseError_.reset();
}

std::optional<svg::SVGElement> EditorControlSession::querySelector(std::string_view selector) {
  svg::SVGDocument& document = app_.document().document();
  // INVARIANT: Test the root first because the document query searches only its descendants.
  if (const std::optional<css::Selector> parsed = css::CSS::ParseSelector(selector);
      parsed.has_value()) {
    const svg::SVGElement root = document.svgElement();
    const bool rootMatches = document.withReadAccess(
        [&parsed, &root](svg::DocumentReadAccess&) { return parsed->matches(root).matched; });
    if (rootMatches) {
      return root;
    }
  }
  return document.querySelector(selector);
}

std::vector<svg::SVGElement> EditorControlSession::querySelectorAll(std::string_view selector,
                                                                    std::size_t limit) {
  std::vector<svg::SVGElement> matches;
  if (limit == 0u || !app_.hasDocument()) {
    return matches;
  }
  const std::optional<css::Selector> parsed = css::CSS::ParseSelector(selector);
  if (!parsed.has_value()) {
    return matches;
  }
  svg::SVGDocument& document = app_.document().document();
  document.withReadAccess([&](svg::DocumentReadAccess&) {
    std::vector<svg::SVGElement> stack{document.svgElement()};
    while (!stack.empty() && matches.size() < limit) {
      svg::SVGElement current = stack.back();
      stack.pop_back();
      if (parsed->matches(current).matched) {
        matches.push_back(current);
      }
      for (auto child = current.lastChild(); child; child = child->previousSibling()) {
        stack.push_back(*child);
      }
    }
  });
  return matches;
}

std::optional<Box2d> EditorControlSession::elementWorldBounds(
    const svg::SVGElement& element) const {
  const std::array<svg::SVGElement, 1> selection{element};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));
  return bounds.empty() ? std::nullopt : std::optional<Box2d>(bounds.front());
}

json EditorControlSession::selectedElementJson() const {
  if (!app_.selectedElement().has_value()) {
    return nullptr;
  }
  return ElementJson(*app_.selectedElement());
}

json EditorControlSession::textFormatJson() const {
  const std::vector<svg::SVGElement>& selection = app_.selectedElements();
  if (selection.size() != 1u || selection.front().type() != svg::ElementType::Text) {
    return nullptr;
  }
  FormatBarState state;
  ReadTextFormatState(selection.front(), &state);
  return json{
      {"font_family", state.fontFamily},
      {"font_size", state.hasFontSize ? json(state.fontSize) : json(nullptr)},
      {"bold", state.bold},
      {"italic", state.italic},
      {"underline", state.underline},
  };
}

bool EditorControlSession::ensureDocumentLoaded(std::string* error) const {
  if (!app_.hasDocument()) {
    *error = "no SVG document loaded";
    return false;
  }
  return true;
}

bool EditorControlSession::waitUntilIdle(std::string* error) {
  return waitUntilIdle(error, std::chrono::steady_clock::now() + kWorkerWaitLimit);
}

bool EditorControlSession::waitUntilIdle(std::string* error,
                                         std::chrono::steady_clock::time_point deadline) {
  while (renderWorker_.isBusy() && std::chrono::steady_clock::now() < deadline) {
    (void)renderWorker_.pollResult();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  while (renderWorker_.pollResult().has_value()) {}
  if (renderWorker_.isBusy()) {
    *error = "timed out waiting for render worker to go idle";
    return false;
  }
  return true;
}

}  // namespace donner::editor::mcp
