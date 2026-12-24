#include "tools/mcp-servers/editor-control/EditorControlSession.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "donner/base/tests/RunfileGate.h"
#include "donner/base/tests/ScopedCommaDecimalGlobalLocale.h"
#include "donner/base/tests/TestTempDir.h"
#include "donner/editor/repro/ReplayResourceBudget.h"
#include "donner/editor/repro/ReproFile.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/renderer/Renderer.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "nlohmann/json.hpp"
#include "tools/mcp-servers/editor-control/EditorControlMcpProtocol.h"
#include "tools/mcp-servers/editor-control/EditorControlSessionGlReadback.h"
#include "tools/mcp-servers/editor-control/EditorControlSessionInternal.h"

namespace donner::editor::mcp {

struct EditorControlSessionTestAccess {
  static EditorApp& app(EditorControlSession& session) { return session.app_; }
  static PenTool& penTool(EditorControlSession& session) { return session.penTool_; }
  static ShapeTool& rectangleTool(EditorControlSession& session) { return session.rectangleTool_; }
  static void replayMouseDown(EditorControlSession& session, const Vector2d& point) {
    session.replayMouseDown(point, MouseModifiers{});
  }
  static void replayMouseMove(EditorControlSession& session, const Vector2d& point,
                              MouseModifiers modifiers) {
    session.replayMouseMove(point, /*buttonHeld=*/true, modifiers);
  }
  static void replayMouseUp(EditorControlSession& session, const Vector2d& point,
                            MouseModifiers modifiers = {}) {
    session.replayMouseUp(point, modifiers);
  }
  static RenderWorker& renderWorker(EditorControlSession& session) { return session.renderWorker_; }
  static void setLayerScanLimits(EditorControlSession& session, const DependentScanLimits& limits) {
    session.layerScanLimits_ = limits;
  }
};

TEST(EditorControlSessionTest, MetadataOnlyTileKeepsMovableLayerOwnership) {
  EditorControlSession::HeadlessTextureCache cache;
  RenderResult::CompositedPreview preview;
  RenderResult::CompositedTile tile;
  tile.id = "selected";
  tile.kind = RenderResult::CompositedTile::Kind::Layer;
  tile.layerEntity = Entity(42);
  tile.generation = 1;
  tile.bitmap.dimensions = Vector2i(1, 1);
  tile.bitmap.rowBytes = 4;
  tile.bitmap.pixels = {255, 0, 0, 255};
  tile.bitmapDimsPx = Vector2i(1, 1);
  tile.bitmapDimsDoc = Vector2d(1, 1);
  preview.tiles.push_back(tile);
  cache.uploadComposited(preview);
  ASSERT_EQ(cache.tiles().size(), 1u);
  ASSERT_EQ(cache.tiles().front().layerEntity, tile.layerEntity);

  preview.tiles.front().bitmap = {};
  preview.tiles.front().documentFromCachedDocument = Transform2d::Translate(Vector2d(3, 4));
  cache.uploadComposited(preview);
  ASSERT_EQ(cache.tiles().size(), 1u);
  EXPECT_TRUE(cache.tiles().front().reusedPreviousTexture);
  EXPECT_EQ(cache.tiles().front().layerEntity, tile.layerEntity);
  EXPECT_EQ(cache.tiles().front().documentFromCachedDocument,
            preview.tiles.front().documentFromCachedDocument);
}
namespace {

// INVARIANT: Prefer Bazel's TEST_TMPDIR so file renames work in the execution sandbox.
std::filesystem::path TestScratchDir() {
  if (const char* testTmpDir = std::getenv("TEST_TMPDIR");
      testTmpDir != nullptr && testTmpDir[0] != '\0') {
    return std::filesystem::path(testTmpDir);
  }
  return std::filesystem::temp_directory_path();
}

using nlohmann::json;
using ::testing::ElementsAreArray;

using donner::TestTempDir;

json ReadSourceState(EditorControlSession* session) {
  const ToolCallResult source =
      session->handleToolCall("get_svg_source", json{{"offset", 0}, {"length", 0}});
  EXPECT_FALSE(source.isError) << source.body.dump(2);
  return source.body.value("source", json::object());
}

constexpr std::string_view kFilteredScene = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 80" width="120" height="80">
  <defs>
    <filter id="blur" x="-20%" y="-20%" width="140%" height="140%">
      <feGaussianBlur in="SourceGraphic" stdDeviation="4"/>
    </filter>
  </defs>
  <rect width="120" height="80" fill="white"/>
  <g id="glow" filter="url(#blur)">
    <circle cx="70" cy="40" r="18" fill="red"/>
  </g>
  <rect id="target" x="20" y="25" width="20" height="20" fill="blue"/>
</svg>
)svg";

std::string TileSignature(const json& tile) {
  std::string result = tile.value("kind", "");
  result += ":";
  result += tile.value("id", "");
  if (tile.value("is_drag_target", false)) {
    result += "*";
  }
  return result;
}

std::vector<std::string> PreviewTileSignature(const json& preview) {
  std::vector<std::string> signature;
  if (preview.is_null()) {
    return signature;
  }

  const json& tiles = preview["tiles"];
  signature.reserve(tiles.size());
  for (const json& tile : tiles) {
    signature.push_back(TileSignature(tile));
  }
  return signature;
}

Vector2d TransformJsonPoint(const json& transformJson, const Vector2d& point) {
  const json& matrix = transformJson["matrix"];
  return Vector2d(matrix[0].get<double>() * point.x + matrix[2].get<double>() * point.y +
                      matrix[4].get<double>(),
                  matrix[1].get<double>() * point.x + matrix[3].get<double>() * point.y +
                      matrix[5].get<double>());
}

void ExpectNearTransformJson(std::string_view label, const json& actual, const json& expected) {
  ASSERT_TRUE(actual["matrix"].is_array()) << label << " actual=" << actual.dump(2);
  ASSERT_TRUE(expected["matrix"].is_array()) << label << " expected=" << expected.dump(2);
  ASSERT_EQ(actual["matrix"].size(), 6u) << label << " actual=" << actual.dump(2);
  ASSERT_EQ(expected["matrix"].size(), 6u) << label << " expected=" << expected.dump(2);

  for (std::size_t i = 0; i < 6; ++i) {
    EXPECT_NEAR(actual["matrix"][i].get<double>(), expected["matrix"][i].get<double>(), 1e-6)
        << label << " matrix index " << i << " actual=" << actual.dump(2)
        << " expected=" << expected.dump(2);
  }
}

MATCHER_P(HasPreviewTileSignature, expected, "") {
  const std::vector<std::string> actual = PreviewTileSignature(arg);
  if (actual != expected) {
    *result_listener << "actual signature=" << json(actual).dump();
    return false;
  }
  return true;
}

std::vector<std::string> StageTileSignature(const json& stage, std::string_view previewKey) {
  const std::string key(previewKey);
  if (!stage.contains(key) || stage[key].is_null()) {
    return {};
  }

  return PreviewTileSignature(stage[key]);
}

std::vector<std::vector<std::string>> DragTileSignatures(const ToolCallResult& drag,
                                                         std::string_view previewKey,
                                                         bool includeRelease,
                                                         bool includeEmptySignatures) {
  std::vector<std::vector<std::string>> signatures;

  const auto collectStages = [&](const json& stages) {
    for (const json& stage : stages) {
      std::vector<std::string> signature = StageTileSignature(stage, previewKey);
      if (!signature.empty() || includeEmptySignatures) {
        signatures.push_back(std::move(signature));
      }
    }
  };

  for (const json& frame : drag.body["frames"]) {
    collectStages(frame["stages"]);
  }
  if (includeRelease && drag.body.contains("release")) {
    collectStages(drag.body["release"]["stages"]);
  }

  return signatures;
}

void ExpectEveryStageHasTileOrder(std::string_view label, const ToolCallResult& drag,
                                  std::string_view previewKey, bool includeRelease,
                                  bool includeEmptySignatures,
                                  const std::vector<std::string>& expected) {
  const std::vector<std::vector<std::string>> signatures =
      DragTileSignatures(drag, previewKey, includeRelease, includeEmptySignatures);
  ASSERT_FALSE(signatures.empty()) << label;
  for (size_t i = 0; i < signatures.size(); ++i) {
    EXPECT_THAT(signatures[i], ElementsAreArray(expected)) << label << " stage " << i;
  }
}

void ExpectBeforeRenderDisplayHandoff(
    std::string_view label, const ToolCallResult& drag,
    const std::vector<std::string>& expectedAfterFirstRender,
    const std::optional<std::vector<std::string>>& expectedBeforeFirstRender = std::nullopt) {
  const json& frames = drag.body["frames"];
  ASSERT_GE(frames.size(), 2) << label;

  const json& firstDisplay = frames[0]["display_before_render"];
  if (expectedBeforeFirstRender.has_value()) {
    EXPECT_EQ(firstDisplay.value("path", ""), "tiles") << label;
    EXPECT_THAT(firstDisplay, HasPreviewTileSignature(*expectedBeforeFirstRender)) << label;
  } else {
    const std::string path = firstDisplay.value("path", "");
    EXPECT_TRUE(path == "tiles" || path == "empty") << label << " path=" << path;
  }

  for (size_t i = 1; i < frames.size(); ++i) {
    const json& display = frames[i]["display_before_render"];
    EXPECT_EQ(display.value("path", ""), "tiles") << label << " frame " << i;
    EXPECT_THAT(display, HasPreviewTileSignature(expectedAfterFirstRender))
        << label << " frame " << i;
  }
}

TEST(EditorControlSessionTest, ToolListExposesSelectorDragAndRenderTools) {
  const json tools = EditorControlSession::toolList();

  const json* replayTool = nullptr;
  auto hasTool = [&](std::string_view name) {
    for (const json& tool : tools) {
      if (tool.value("name", "") == name) {
        if (name == "replay_rnr") {
          replayTool = &tool;
        }
        return true;
      }
    }
    return false;
  };

  EXPECT_TRUE(hasTool("select_by_selector"));
  EXPECT_TRUE(hasTool("click_layer_button"));
  EXPECT_TRUE(hasTool("layer_command"));
  EXPECT_TRUE(hasTool("paint_command"));
  EXPECT_TRUE(hasTool("history"));
  EXPECT_TRUE(hasTool("drag_selector"));
  EXPECT_TRUE(hasTool("transform_selector"));
  EXPECT_TRUE(hasTool("pointer_gesture"));
  EXPECT_TRUE(hasTool("render_frame"));
  EXPECT_TRUE(hasTool("inspector_state"));
  EXPECT_TRUE(hasTool("get_svg_source"));
  EXPECT_TRUE(hasTool("edit_svg_source"));
  EXPECT_TRUE(hasTool("set_active_tool"));
  EXPECT_TRUE(hasTool("set_style_property"));
  EXPECT_TRUE(hasTool("pen_path"));
  EXPECT_TRUE(hasTool("start_rnr_recording"));
  EXPECT_TRUE(hasTool("stop_rnr_recording"));
  EXPECT_TRUE(hasTool("replay_rnr"));
  ASSERT_NE(replayTool, nullptr);
  EXPECT_TRUE((*replayTool)["inputSchema"]["properties"].contains("gl_drive_document_input"));
  EXPECT_TRUE((*replayTool)["inputSchema"]["properties"].contains("gl_source_pane_visible"));
  const auto editTool = std::ranges::find_if(
      tools, [](const json& tool) { return tool.value("name", "") == "edit_svg_source"; });
  ASSERT_NE(editTool, tools.end());
  EXPECT_TRUE((*editTool)["inputSchema"]["properties"].contains("dispatch"));
}

// INVARIANT: Keep replay tool names stable for clients and saved recordings.
TEST(EditorControlSessionTest, SetActiveToolSchemaPinsReplayToolNames) {
  const json tools = EditorControlSession::toolList();
  const auto setTool = std::ranges::find_if(
      tools, [](const json& tool) { return tool.value("name", "") == "set_active_tool"; });
  ASSERT_NE(setTool, tools.end());
  EXPECT_EQ((*setTool)["inputSchema"]["properties"]["tool"]["enum"],
            json::array({"select", "pen", "text", "rectangle", "ellipse", "line"}));
}

TEST(EditorControlSessionTest, SetActiveToolRejectsToolsWithoutAReplayName) {
  EditorControlSession session;
  const ToolCallResult load = session.handleToolCall(
      "load_svg",
      json{{"svg_source", R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10"/>)svg"},
           {"canvas_width", 10},
           {"canvas_height", 10},
           {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  const ToolCallResult rejected =
      session.handleToolCall("set_active_tool", json{{"tool", "eyedropper"}});
  EXPECT_TRUE(rejected.isError) << rejected.body.dump(2);
  EXPECT_EQ(rejected.body.value("error", ""),
            "tool must be 'select', 'pen', 'text', 'rectangle', 'ellipse', or 'line'");

  const ToolCallResult accepted = session.handleToolCall("set_active_tool", json{{"tool", "pen"}});
  EXPECT_TRUE(accepted.body.value("ok", false)) << accepted.body.dump(2);
  EXPECT_EQ(accepted.body.value("tool", ""), "pen");
}

TEST(EditorControlSessionTest, SwitchingAwayFromPenDiscardsSingleAnchorDraft) {
  EditorControlSession session;
  const ToolCallResult load = session.handleToolCall(
      "load_svg",
      json{
          {"svg_source",
           R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 80"><rect id="r" x="50" y="50" width="20" height="20"/></svg>)svg"},
          {"canvas_width", 80},
          {"canvas_height", 80},
          {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ASSERT_TRUE(
      session.handleToolCall("set_active_tool", json{{"tool", "pen"}}).body.value("ok", false));
  const ToolCallResult click =
      session.handleToolCall("pointer_gesture", json{{"start_x", 20.0}, {"start_y", 20.0}});
  ASSERT_TRUE(click.body.value("ok", false)) << click.body.dump(2);
  const ToolCallResult drafted = session.handleToolCall("get_svg_source", json::object());
  ASSERT_NE(drafted.body.value("text", "").find("<path"), std::string::npos)
      << drafted.body.dump(2);

  ASSERT_TRUE(
      session.handleToolCall("set_active_tool", json{{"tool", "select"}}).body.value("ok", false));

  const ToolCallResult source = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(source.body.value("ok", false)) << source.body.dump(2);
  EXPECT_EQ(source.body.value("text", "").find("<path"), std::string::npos)
      << source.body.value("text", "");
}

TEST(EditorControlSessionTest, SetStylePropertyStrokeWidthSkipsLeadingWhitespace) {
  EditorControlSession session;
  const ToolCallResult load = session.handleToolCall(
      "load_svg",
      json{{"svg_source", R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10"/>)svg"},
           {"canvas_width", 10},
           {"canvas_height", 10},
           {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  const ToolCallResult changed = session.handleToolCall(
      "set_style_property",
      json{{"property", "stroke-width"}, {"value", " 2.5px"}, {"render_after_set", false}});
  ASSERT_TRUE(changed.body.value("ok", false)) << changed.body.dump(2);
  EXPECT_EQ(EditorControlSessionTestAccess::app(session).activePaintStyle().strokeWidth,
            Lengthd(2.5));
}

TEST(EditorControlSessionTest, CatalogFontFamilyMutationChangesRenderedGlyphs) {
  constexpr std::string_view kScene = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 300 100">
  <text id="label" x="10" y="60" font-size="48">Font selection</text>
</svg>)svg";

  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                              {"canvas_width", 300},
                                              {"canvas_height", 100},
                                              {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  const ToolCallResult selected =
      session.handleToolCall("select_by_selector", json{{"selector", "#label"}, {"render", true}});
  ASSERT_TRUE(selected.body.value("ok", false)) << selected.body.dump(2);
  const ToolCallResult changed = session.handleToolCall(
      "set_style_property",
      json{{"property", "font-family"}, {"value", "Bebas Neue"}, {"render_after_set", true}});
  ASSERT_TRUE(changed.body.value("ok", false)) << changed.body.dump(2);

  ASSERT_FALSE(selected.body["render_stages"].empty());
  ASSERT_FALSE(changed.body["render_stages"].empty());
  const json& selectedTiles = selected.body["render_stages"].back()["display_preview"]["tiles"];
  const json& changedTiles = changed.body["render_stages"].back()["display_preview"]["tiles"];
  ASSERT_TRUE(selectedTiles.is_array()) << selected.body.dump(2);
  ASSERT_TRUE(changedTiles.is_array()) << changed.body.dump(2);
  ASSERT_FALSE(selectedTiles.empty()) << selected.body.dump(2);
  ASSERT_FALSE(changedTiles.empty()) << changed.body.dump(2);

  std::vector<std::string> selectedHashes;
  for (const json& tile : selectedTiles) {
    ASSERT_TRUE(tile["content_hash"].is_string()) << tile.dump(2);
    selectedHashes.push_back(tile["content_hash"].get<std::string>());
  }
  std::vector<std::string> changedHashes;
  for (const json& tile : changedTiles) {
    ASSERT_TRUE(tile["content_hash"].is_string()) << tile.dump(2);
    changedHashes.push_back(tile["content_hash"].get<std::string>());
  }
  EXPECT_NE(selectedHashes, changedHashes);
  EXPECT_TRUE(changed.body.value("queued_selection_mutation", false));
  EXPECT_TRUE(changed.body.value("flushed_mutation", false));

  const ToolCallResult source = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(source.body.value("ok", false));
  EXPECT_NE(source.body.value("text", "").find("font-family: Bebas Neue"), std::string::npos);
}

constexpr std::string_view kLayerCommandScene =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <g id="art"><rect id="Target" width="10" height="10" fill="red"/></g>
  <use id="Clone" href="#Target" x="20"/>
  <rect id="Free" x="30" width="5" height="5" fill="blue"/>
</svg>)svg";

void LoadLayerCommandScene(EditorControlSession& session,
                           std::string_view scene = kLayerCommandScene) {
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(scene)},
                                                                {"canvas_width", 40},
                                                                {"canvas_height", 20},
                                                                {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);
}

/// Append a 60 Hz frame with the pointer at document point (\p docX, \p docY) to \p replay.
repro::ReproFrame& AppendReplayFrame(repro::ReproFile& replay, double docX, double docY,
                                     bool leftHeld) {
  repro::ReproFrame& frame = replay.frames.emplace_back();
  frame.index = replay.frames.size() - 1;
  frame.timestampSeconds = static_cast<double>(frame.index) / 60.0;
  frame.deltaMs = 1000.0 / 60.0;
  frame.mouseDocX = docX;
  frame.mouseDocY = docY;
  frame.mouseButtonMask = leftHeld ? 1 : 0;
  return frame;
}

std::string SessionSource(EditorControlSession& session) {
  ToolCallResult source = session.handleToolCall("get_svg_source", json::object());
  EXPECT_TRUE(source.body.value("ok", false)) << source.body.dump(2);
  return source.body.value("text", "");
}

/// One shape tool drag through `pointer_gesture`, and the element and attributes it must leave in
/// the source.
struct ShapeGestureCase {
  std::string_view tool;
  bool shift = false;
  std::vector<std::string> expectedSource;
};

// The shape tools are selectable by their replay names and draw through `pointer_gesture`, one
// undo step per shape.
TEST(EditorControlSessionTest, PointerGestureDrawsShapesWithTheShapeTools) {
  const std::vector<ShapeGestureCase> cases = {
      {.tool = "rectangle",
       .expectedSource = {"<rect ", R"( x="10")", R"( y="10")", R"( width="30")",
                          R"( height="20")"}},
      {.tool = "ellipse",
       .shift = true,
       .expectedSource = {"<circle ", R"( cx="25")", R"( cy="25")", R"( r="15")"}},
      {.tool = "line",
       .shift = true,
       .expectedSource = {"<line ", R"( x1="10")", R"( y1="10")", R"( x2="35")", R"( y2="35")"}}};
  for (const ShapeGestureCase& testCase : cases) {
    SCOPED_TRACE(testCase.tool);
    EditorControlSession session;
    const ToolCallResult load = session.handleToolCall(
        "load_svg", json{{"svg_source",
                          R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 80"/>)svg"},
                         {"canvas_width", 80},
                         {"canvas_height", 80},
                         {"render_after_load", false}});
    ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);
    const std::string sourceBefore = SessionSource(session);

    const ToolCallResult tool =
        session.handleToolCall("set_active_tool", json{{"tool", testCase.tool}});
    ASSERT_TRUE(tool.body.value("ok", false)) << tool.body.dump(2);
    const ToolCallResult drag =
        session.handleToolCall("pointer_gesture", json{{"start_x", 10.0},
                                                       {"start_y", 10.0},
                                                       {"end_x", 40.0},
                                                       {"end_y", 30.0},
                                                       {"frames", 4},
                                                       {"shift", testCase.shift}});
    ASSERT_TRUE(drag.body.value("ok", false)) << drag.body.dump(2);
    EXPECT_EQ(drag.body.value("active_tool", ""), testCase.tool);
    const std::string drawn = SessionSource(session);
    for (const std::string& expected : testCase.expectedSource) {
      EXPECT_THAT(drawn, testing::HasSubstr(expected));
    }

    ToolCallResult undo = session.handleToolCall("history", json{{"action", "undo"}});
    ASSERT_TRUE(undo.body.value("ok", false)) << undo.body.dump(2);
    EXPECT_EQ(SessionSource(session), sourceBefore) << "one undo step removes the whole shape";
  }
}

/// An empty 80x80 document for the shape and pen tool tests.
constexpr std::string_view kEmptyShapeScene =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 80"/>)svg";

// A gesture has no later frame, so a release that finds the document held by another thread
// waits for it within the call and still leaves the finished shape with its undo step.
TEST(EditorControlSessionTest, GestureReleaseWaitsForAHeldDocument) {
  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kEmptyShapeScene)},
                                              {"canvas_width", 80},
                                              {"canvas_height", 80},
                                              {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);
  const ToolCallResult tool =
      session.handleToolCall("set_active_tool", json{{"tool", "rectangle"}});
  ASSERT_TRUE(tool.body.value("ok", false)) << tool.body.dump(2);
  EditorApp& app = EditorControlSessionTestAccess::app(session);
  svg::SVGDocument& document = app.document().document();
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  EditorControlSessionTestAccess::replayMouseDown(session, Vector2d(10, 10));

  // The reader holds the document until a writer has been waiting for it (the release call
  // blocking on it), or until the call returns without waiting. The lock prefers writers, so a
  // waiting writer shows as a probe that cannot take read access; it must keep failing for a while,
  // since the release's non-blocking attempt sets the same state for an instant.
  std::promise<void> held;
  std::atomic<bool> callReturned = false;
  std::atomic<bool> writerWaited = false;
  std::thread reader([&] {
    const svg::DocumentReadAccess access = document.readAccess();
    held.set_value();
    std::optional<std::chrono::steady_clock::time_point> blockedSince;
    while (!callReturned.load()) {
      const bool readable = std::async(std::launch::async, [&document] {
                              return document.tryReadAccess().has_value();
                            }).get();
      const auto now = std::chrono::steady_clock::now();
      if (readable) {
        blockedSince.reset();
      } else if (!blockedSince.has_value()) {
        blockedSince = now;
      } else if (now - *blockedSince >= std::chrono::milliseconds(20)) {
        writerWaited = true;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  held.get_future().wait();
  EditorControlSessionTestAccess::replayMouseUp(session, Vector2d(40, 30));
  callReturned = true;
  const bool releasedInCall =
      !EditorControlSessionTestAccess::rectangleTool(session).hasActiveDrag();
  reader.join();
  (void)app.flushFrame();

  EXPECT_TRUE(writerWaited) << "the release waited for the reader";
  EXPECT_TRUE(releasedInCall) << "nothing would retry a release left pending";
  EXPECT_THAT(
      std::string(document.source()),
      testing::AllOf(testing::HasSubstr(R"( width="30")"), testing::HasSubstr(R"( height="20")")));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
}

// Shift let go in the release frame ends a replayed shape drag without it: the release frame's
// modifiers reach the tool before the drag ends.
TEST(EditorControlSessionTest, ReplayedShapeReleaseUsesTheReleaseFrameModifiers) {
  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kEmptyShapeScene)},
                                              {"canvas_width", 80},
                                              {"canvas_height", 80},
                                              {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);
  const ToolCallResult tool =
      session.handleToolCall("set_active_tool", json{{"tool", "rectangle"}});
  ASSERT_TRUE(tool.body.value("ok", false)) << tool.body.dump(2);
  EditorApp& app = EditorControlSessionTestAccess::app(session);

  EditorControlSessionTestAccess::replayMouseDown(session, Vector2d(10, 10));
  EditorControlSessionTestAccess::replayMouseMove(session, Vector2d(40, 30),
                                                  MouseModifiers{.shift = true});
  (void)app.flushFrame();
  ASSERT_THAT(
      std::string(app.document().document().source()),
      testing::AllOf(testing::HasSubstr(R"( width="30")"), testing::HasSubstr(R"( height="30")")))
      << "Shift held during the drag draws a square";
  EditorControlSessionTestAccess::replayMouseUp(session, Vector2d(40, 30), MouseModifiers{});
  (void)app.flushFrame();

  EXPECT_THAT(
      std::string(app.document().document().source()),
      testing::AllOf(testing::HasSubstr(R"( width="30")"), testing::HasSubstr(R"( height="20")")))
      << "the release frame has no Shift, so the drag ends as a 30 by 20 rectangle";
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

// Undo while a pen draft is open finishes the draft first, so the undo removes the whole path.
TEST(EditorControlSessionTest, HistoryUndoFinishesAnOpenPenDraftFirst) {
  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kEmptyShapeScene)},
                                              {"canvas_width", 80},
                                              {"canvas_height", 80},
                                              {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);
  const std::string before = SessionSource(session);
  const ToolCallResult pen = session.handleToolCall(
      "pen_path",
      json{
          {"points", json::array({json{{"x", 10.0}, {"y", 10.0}}, json{{"x", 70.0}, {"y", 10.0}}})},
          {"commit_open", false},
          {"render_after_path", false}});
  ASSERT_TRUE(pen.body.value("ok", false)) << pen.body.dump(2);
  ASSERT_TRUE(EditorControlSessionTestAccess::penTool(session).isDrafting());

  const ToolCallResult undo =
      session.handleToolCall("history", json{{"action", "undo"}, {"render_after", false}});
  ASSERT_TRUE(undo.body.value("ok", false)) << undo.body.dump(2);

  EXPECT_TRUE(undo.body.value("applied", false)) << undo.body.dump(2);
  EXPECT_FALSE(EditorControlSessionTestAccess::penTool(session).isDrafting());
  EXPECT_EQ(SessionSource(session), before);
}

TEST(EditorControlSessionTest, LayerCommandAddsALayerAboveTheSelectorsLayer) {
  EditorControlSession session;
  LoadLayerCommandScene(session);

  ToolCallResult add = session.handleToolCall(
      "layer_command", json{{"action", "add_layer"}, {"selector", "#Target"}, {"render", false}});
  ASSERT_TRUE(add.body.value("ok", false)) << add.body.dump(2);
  EXPECT_EQ(add.body.value("status", ""), "applied");
  EXPECT_TRUE(add.body.value("mutation_queued", false));
  EXPECT_EQ(add.body["selected_ids"], json::array({"layer-2"}));
  const std::string source = SessionSource(session);
  const std::size_t art = source.find(R"(id="art")");
  const std::size_t layer = source.find(R"(<g id="layer-2")");
  const std::size_t clone = source.find(R"(id="Clone")");
  ASSERT_NE(layer, std::string::npos) << source;
  EXPECT_LT(art, layer);
  EXPECT_LT(layer, clone) << "the new layer sits directly above the selector's layer";

  ToolCallResult undo = session.handleToolCall("history", json{{"action", "undo"}});
  ASSERT_TRUE(undo.body.value("ok", false)) << undo.body.dump(2);
  EXPECT_EQ(SessionSource(session).find("layer-2"), std::string::npos);
}

TEST(EditorControlSessionTest, LayerCommandDeleteAsksBeforeDeletingAReferencedElement) {
  EditorControlSession session;
  LoadLayerCommandScene(session);
  const std::string sourceBefore = SessionSource(session);

  ToolCallResult ask = session.handleToolCall(
      "layer_command", json{{"action", "delete"}, {"selector", "#Target"}, {"render", false}});
  ASSERT_TRUE(ask.body.value("ok", false)) << ask.body.dump(2);
  EXPECT_EQ(ask.body.value("status", ""), "needs_confirmation");
  EXPECT_FALSE(ask.body.value("mutation_queued", true));
  ASSERT_TRUE(ask.body["dependents"].is_object()) << ask.body.dump(2);
  EXPECT_EQ(ask.body["dependents"].value("count", 0), 1);
  EXPECT_TRUE(ask.body["dependents"].value("complete", false));
  EXPECT_EQ(SessionSource(session), sourceBefore);

  ToolCallResult confirmed =
      session.handleToolCall("layer_command", json{{"action", "delete"},
                                                   {"selector", "#Target"},
                                                   {"confirm_dependents", true},
                                                   {"render", false}});
  ASSERT_TRUE(confirmed.body.value("ok", false)) << confirmed.body.dump(2);
  EXPECT_EQ(confirmed.body.value("status", ""), "applied");
  EXPECT_EQ(SessionSource(session).find(R"(id="Target")"), std::string::npos);

  ToolCallResult undo = session.handleToolCall("history", json{{"action", "undo"}});
  ASSERT_TRUE(undo.body.value("ok", false)) << undo.body.dump(2);
  EXPECT_EQ(SessionSource(session), sourceBefore) << "one undo restores the delete";
}

TEST(EditorControlSessionTest, LayerCommandDeletesAndDuplicatesBySelector) {
  EditorControlSession session;
  LoadLayerCommandScene(session);

  ToolCallResult duplicate = session.handleToolCall(
      "layer_command", json{{"action", "duplicate"}, {"selector", "#art"}, {"render", false}});
  ASSERT_TRUE(duplicate.body.value("ok", false)) << duplicate.body.dump(2);
  EXPECT_EQ(duplicate.body.value("status", ""), "applied");
  EXPECT_EQ(duplicate.body["selected_ids"], json::array({"art_copy"}));
  const std::string duplicated = SessionSource(session);
  EXPECT_NE(duplicated.find(R"(id="Target_copy")"), std::string::npos) << duplicated;
  EXPECT_LT(duplicated.find(R"(id="art")"), duplicated.find(R"(id="art_copy")"));

  ToolCallResult remove = session.handleToolCall(
      "layer_command", json{{"action", "delete"}, {"selector", "#Free"}, {"render", true}});
  ASSERT_TRUE(remove.body.value("ok", false)) << remove.body.dump(2);
  EXPECT_EQ(remove.body.value("status", ""), "applied");
  EXPECT_TRUE(remove.body["dependents"].is_null());
  EXPECT_TRUE(remove.body["render_stages"].is_array()) << remove.body.dump(2);
  EXPECT_EQ(SessionSource(session).find(R"(id="Free")"), std::string::npos);
}

TEST(EditorControlSessionTest, LayerCommandRefusesLockedElements) {
  EditorControlSession session;
  LoadLayerCommandScene(session);
  ToolCallResult lock = session.handleToolCall(
      "click_layer_button",
      json{{"selector", "#Free"}, {"button", "lock"}, {"render_after_click", false}});
  ASSERT_TRUE(lock.body.value("ok", false)) << lock.body.dump(2);
  const std::string sourceBefore = SessionSource(session);

  for (const char* action : {"delete", "duplicate"}) {
    ToolCallResult refused = session.handleToolCall(
        "layer_command", json{{"action", action}, {"selector", "#Free"}, {"render", false}});
    ASSERT_TRUE(refused.body.value("ok", false)) << refused.body.dump(2);
    EXPECT_EQ(refused.body.value("status", ""), "refused_locked") << action;
    EXPECT_EQ(refused.body.value("locked_element_id", ""), "Free") << action;
    EXPECT_FALSE(refused.body.value("mutation_queued", true)) << action;
  }
  EXPECT_EQ(SessionSource(session), sourceBefore);
}

TEST(EditorControlSessionTest, LayerCommandAddLayerWithoutASelectorKeepsTheSelection) {
  EditorControlSession session;
  LoadLayerCommandScene(session);
  ToolCallResult select = session.handleToolCall("select_by_selector",
                                                 json{{"selector", "#Target"}, {"render", false}});
  ASSERT_TRUE(select.body.value("ok", false)) << select.body.dump(2);

  ToolCallResult add =
      session.handleToolCall("layer_command", json{{"action", "add_layer"}, {"render", false}});
  ASSERT_TRUE(add.body.value("ok", false)) << add.body.dump(2);
  EXPECT_EQ(add.body.value("status", ""), "applied");
  const std::string source = SessionSource(session);
  const std::size_t art = source.find(R"(id="art")");
  const std::size_t layer = source.find(R"(<g id="layer-2")");
  const std::size_t clone = source.find(R"(id="Clone")");
  ASSERT_NE(layer, std::string::npos) << source;
  EXPECT_LT(art, layer);
  EXPECT_LT(layer, clone) << "like the New Layer button, the layer lands above the selection";
}

TEST(EditorControlSessionTest, LayerCommandAddLayerRefusesALockedRoot) {
  EditorControlSession session;
  LoadLayerCommandScene(session, R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="Root"
      data-donner-locked="true" viewBox="0 0 40 20">
  <rect id="A" width="10" height="10"/>
</svg>)svg");
  const std::string sourceBefore = SessionSource(session);

  ToolCallResult add =
      session.handleToolCall("layer_command", json{{"action", "add_layer"}, {"render", false}});
  ASSERT_TRUE(add.body.value("ok", false)) << add.body.dump(2);
  EXPECT_EQ(add.body.value("status", ""), "refused_locked");
  EXPECT_EQ(add.body.value("locked_element_id", ""), "Root");
  EXPECT_FALSE(add.body.value("mutation_queued", true));
  EXPECT_EQ(SessionSource(session), sourceBefore);
}

TEST(EditorControlSessionTest, LayerCommandDeleteEndsAnOpenPenDraftBeforeDeleting) {
  EditorControlSession session;
  LoadLayerCommandScene(session);
  ToolCallResult pen = session.handleToolCall(
      "pen_path",
      json{{"points", json::array({json{{"x", 2.0}, {"y", 12.0}}, json{{"x", 14.0}, {"y", 18.0}}})},
           {"commit_open", false},
           {"render_after_path", false}});
  ASSERT_TRUE(pen.body.value("ok", false)) << pen.body.dump(2);
  ASSERT_TRUE(EditorControlSessionTestAccess::penTool(session).isDrafting());

  // INVARIANT: End the draft before deleting and recheck the selection after the draft commits.
  ToolCallResult del = session.handleToolCall(
      "layer_command", json{{"action", "delete"}, {"selector", "path"}, {"render", false}});
  ASSERT_TRUE(del.body.value("ok", false)) << del.body.dump(2);
  EXPECT_FALSE(EditorControlSessionTestAccess::penTool(session).isDrafting())
      << "the draft never outlives the element it holds";
  EXPECT_EQ(del.body.value("status", ""), "applied");
  EXPECT_EQ(SessionSource(session).find("<path"), std::string::npos) << SessionSource(session);

  ToolCallResult undo = session.handleToolCall("history", json{{"action", "undo"}});
  ASSERT_TRUE(undo.body.value("ok", false)) << undo.body.dump(2);
  EXPECT_NE(SessionSource(session).find("<path"), std::string::npos)
      << "undoing the delete restores the committed path; the draft's commit is its own step";
}

TEST(EditorControlSessionTest, LayerCommandReportsWhyAddLayerAndDuplicateAreRefused) {
  EditorControlSession session;
  LoadLayerCommandScene(session);
  EditorControlSessionTestAccess::setLayerScanLimits(session, {.maxElements = 1});
  const std::string sourceBefore = SessionSource(session);

  for (const json& arguments :
       {json{{"action", "add_layer"}, {"render", false}},
        json{{"action", "duplicate"}, {"selector", "#Free"}, {"render", false}}}) {
    ToolCallResult refused = session.handleToolCall("layer_command", arguments);
    ASSERT_TRUE(refused.body.value("ok", false)) << refused.body.dump(2);
    EXPECT_EQ(refused.body.value("status", ""), "refused") << arguments.dump();
    EXPECT_THAT(refused.body.value("reason", ""), ::testing::HasSubstr("too large"))
        << arguments.dump();
    EXPECT_FALSE(refused.body.value("mutation_queued", true));
  }
  EXPECT_EQ(SessionSource(session), sourceBefore);
}

TEST(EditorControlSessionTest, LayerCommandRejectsBadArguments) {
  EditorControlSession session;
  LoadLayerCommandScene(session);

  EXPECT_FALSE(
      session.handleToolCall("layer_command", json{{"action", "explode"}}).body.value("ok", true));
  EXPECT_FALSE(
      session.handleToolCall("layer_command", json{{"action", "delete"}}).body.value("ok", true))
      << "delete needs a selector";
  EXPECT_FALSE(
      session.handleToolCall("layer_command", json{{"action", "duplicate"}, {"selector", "#nope"}})
          .body.value("ok", true));
}

constexpr std::string_view kPaintCommandScene =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <defs><linearGradient id="shared"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
  <rect id="A" width="10" height="10" fill="url(#shared)"/>
  <rect id="B" x="12" width="10" height="10" fill="url(#shared)"/>
  <rect id="C" x="24" width="10" height="10" fill="green"/>
</svg>)svg";

std::vector<double> ReportedOffsets(const ToolCallResult& result) {
  std::vector<double> offsets;
  for (const json& stop : result.body["paint"]["stops"]) {
    offsets.push_back(stop.value("offset", -1.0));
  }
  return offsets;
}

TEST(EditorControlSessionTest, PaintCommandDrivesTypeAndStopEditsWithOneUndoStepEach) {
  EditorControlSession session;
  LoadLayerCommandScene(session, kPaintCommandScene);

  ToolCallResult linear = session.handleToolCall(
      "paint_command", json{{"action", "set_type"}, {"selector", "#C"}, {"type", "linear"}});
  ASSERT_TRUE(linear.body.value("ok", false)) << linear.body.dump(2);
  EXPECT_EQ(linear.body.value("status", ""), "applied");
  EXPECT_EQ(linear.body.value("undo_steps_added", 0), 1);
  EXPECT_EQ(linear.body["paint"].value("kind", ""), "LinearGradient");
  EXPECT_EQ(linear.body["paint"].value("gradient_id", ""), "C-fill");
  EXPECT_EQ(linear.body["paint"]["stops"][0].value("color", ""), "#008000");
  EXPECT_EQ(linear.body["paint"]["stops"][1].value("color", ""), "#ffffff");

  ToolCallResult add = session.handleToolCall(
      "paint_command", json{{"action", "add_stop"}, {"selector", "#C"}, {"offset", 0.25}});
  EXPECT_EQ(add.body.value("status", ""), "applied") << add.body.dump(2);
  EXPECT_EQ(add.body.value("undo_steps_added", 0), 1);
  EXPECT_THAT(ReportedOffsets(add), testing::ElementsAre(0.0, 0.25, 1.0));

  ToolCallResult move = session.handleToolCall(
      "paint_command",
      json{{"action", "move_stop"}, {"selector", "#C"}, {"index", 1}, {"offset", 0.75}});
  EXPECT_EQ(move.body.value("status", ""), "applied") << move.body.dump(2);
  EXPECT_THAT(ReportedOffsets(move), testing::ElementsAre(0.0, 0.75, 1.0));

  ToolCallResult color = session.handleToolCall("paint_command", json{{"action", "stop_color"},
                                                                      {"selector", "#C"},
                                                                      {"index", 1},
                                                                      {"color", "#0000ff"},
                                                                      {"opacity", 0.5}});
  EXPECT_EQ(color.body.value("status", ""), "applied") << color.body.dump(2);
  EXPECT_EQ(color.body.value("undo_steps_added", 0), 1) << "color and opacity are one step";
  EXPECT_EQ(color.body["paint"]["stops"][1].value("color", ""), "#0000ff");
  EXPECT_EQ(color.body["paint"]["stops"][1].value("opacity", 0.0), 0.5);

  ToolCallResult remove = session.handleToolCall(
      "paint_command", json{{"action", "remove_stop"}, {"selector", "#C"}, {"index", 1}});
  EXPECT_EQ(remove.body.value("status", ""), "applied") << remove.body.dump(2);
  EXPECT_THAT(ReportedOffsets(remove), testing::ElementsAre(0.0, 1.0));

  ToolCallResult belowMinimum = session.handleToolCall(
      "paint_command", json{{"action", "remove_stop"}, {"selector", "#C"}, {"index", 0}});
  EXPECT_EQ(belowMinimum.body.value("status", ""), "invalid_request");
  EXPECT_EQ(belowMinimum.body.value("undo_steps_added", -1), 0);

  for (int step = 0; step < 5; ++step) {
    ASSERT_TRUE(
        session.handleToolCall("history", json{{"action", "undo"}}).body.value("ok", false));
  }
  EXPECT_EQ(SessionSource(session), std::string(kPaintCommandScene));
}

TEST(EditorControlSessionTest, PaintCommandForksASharedGradientForOneOfItsUsers) {
  EditorControlSession session;
  LoadLayerCommandScene(session, kPaintCommandScene);

  ToolCallResult one = session.handleToolCall(
      "paint_command",
      json{{"action", "stop_color"}, {"selector", "#A"}, {"index", 0}, {"color", "green"}});
  EXPECT_EQ(one.body.value("status", ""), "applied") << one.body.dump(2);
  EXPECT_EQ(one.body["paint"].value("gradient_id", ""), "A-fill");
  std::string source = SessionSource(session);
  EXPECT_NE(source.find(R"svg(id="B" x="12" width="10" height="10" fill="url(#shared)")svg"),
            std::string::npos)
      << source;

  ToolCallResult both = session.handleToolCall(
      "paint_command", json{{"action", "add_stop"}, {"selector", "#B"}, {"offset", 0.5}});
  EXPECT_EQ(both.body["paint"].value("gradient_id", ""), "shared") << both.body.dump(2);

  // INVARIANT: A shared stop edit requires both shapes to reference the same gradient.
  const std::string before = SessionSource(session);
  ToolCallResult different = session.handleToolCall(
      "paint_command", json{{"action", "add_stop"}, {"selector", "#A, #B"}, {"offset", 0.25}});
  EXPECT_EQ(different.body.value("status", ""), "invalid_request") << different.body.dump(2);
  EXPECT_EQ(SessionSource(session), before);
}

TEST(EditorControlSessionTest, PaintCommandRejectsBadArguments) {
  EditorControlSession session;
  LoadLayerCommandScene(session, kPaintCommandScene);
  const auto call = [&](json arguments) {
    return session.handleToolCall("paint_command", std::move(arguments)).body.value("ok", true);
  };
  EXPECT_FALSE(call(json{{"action", "paint"}, {"selector", "#A"}}));
  EXPECT_FALSE(call(json{{"action", "set_type"}, {"selector", "#A"}, {"type", "conic"}}));
  EXPECT_FALSE(call(json{{"action", "add_stop"}, {"selector", "#A"}}))
      << "add_stop needs an offset";
  EXPECT_FALSE(call(json{{"action", "move_stop"}, {"selector", "#A"}, {"offset", 0.5}}))
      << "move_stop needs an index";
  EXPECT_FALSE(call(json{{"action", "stop_color"}, {"selector", "#A"}, {"index", 0}}));
  EXPECT_FALSE(
      call(json{{"action", "stop_color"}, {"selector", "#A"}, {"index", 0}, {"color", "nope"}}));
  EXPECT_FALSE(call(json{{"action", "add_stop"}, {"selector", "#nope"}, {"offset", 0.5}}));
  EXPECT_FALSE(call(
      json{{"action", "add_stop"}, {"selector", "#A"}, {"offset", 0.5}, {"property", "color"}}));
}

TEST(EditorControlSessionTest, PaintCommandReportsStopOffsetsAsWritten) {
  EditorControlSession session;
  LoadLayerCommandScene(session, kPaintCommandScene);
  ASSERT_TRUE(
      session
          .handleToolCall("paint_command",
                          json{{"action", "set_type"}, {"selector", "#C"}, {"type", "linear"}})
          .body.value("ok", false));
  ToolCallResult move = session.handleToolCall(
      "paint_command",
      json{{"action", "move_stop"}, {"selector", "#C"}, {"index", 0}, {"offset", 0.3}});
  EXPECT_EQ(move.body.value("status", ""), "applied") << move.body.dump(2);
  EXPECT_THAT(ReportedOffsets(move), testing::ElementsAre(0.3, 1.0));
  EXPECT_THAT(SessionSource(session), testing::HasSubstr(R"svg(offset="0.3")svg"));
}

TEST(EditorControlSessionTest, PaintCommandKeepsAColorsAlphaAsStopOpacity) {
  EditorControlSession session;
  LoadLayerCommandScene(session, kPaintCommandScene);
  const auto stopColor = [&](json extra) {
    json arguments{{"action", "stop_color"}, {"selector", "#A, #B"}, {"index", 0}};
    arguments.update(extra);
    return session.handleToolCall("paint_command", std::move(arguments));
  };

  ToolCallResult translucent = stopColor(json{{"color", "#0000ff80"}});
  EXPECT_EQ(translucent.body.value("status", ""), "applied") << translucent.body.dump(2);
  EXPECT_EQ(translucent.body["paint"]["stops"][0].value("color", ""), "#0000ff");
  EXPECT_THAT(translucent.body["paint"]["stops"][0].value("opacity", 0.0),
              testing::DoubleNear(128.0 / 255.0, 1e-3));

  const std::string before = SessionSource(session);
  EXPECT_FALSE(stopColor(json{{"color", "#00ff0080"}, {"opacity", 0.5}}).body.value("ok", true))
      << "an alpha and an opacity are two answers to one question";
  EXPECT_FALSE(stopColor(json{{"color", "green"}, {"opacity", -0.5}}).body.value("ok", true));
  EXPECT_FALSE(stopColor(json{{"opacity", -0.5}}).body.value("ok", true));
  EXPECT_EQ(SessionSource(session), before);
}

TEST(EditorControlSessionTest, PaintCommandRejectsASelectorWithTooManyMatches) {
  std::string scene = R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">)svg";
  for (int i = 0; i < 257; ++i) {
    scene += R"svg(<rect width="1" height="1" fill="green"/>)svg";
  }
  scene += "</svg>";
  EditorControlSession session;
  LoadLayerCommandScene(session, scene);
  ToolCallResult result = session.handleToolCall(
      "paint_command", json{{"action", "set_type"}, {"selector", "rect"}, {"type", "none"}});
  EXPECT_FALSE(result.body.value("ok", true)) << result.body.dump(2);
  EXPECT_THAT(result.body.dump(), testing::HasSubstr("256"));
  EXPECT_EQ(SessionSource(session), scene);
}

TEST(EditorControlSessionTest, ClickLayerVisibilityButtonCapturesImmediateAndSettledFrames) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <rect id="Background" width="40" height="20" fill="red"/>
  <rect id="Foreground" x="12" y="4" width="16" height="12" fill="blue"/>
</svg>)svg";

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 40},
                                                                {"canvas_height", 20},
                                                                {"render_after_load", true}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult click =
      session.handleToolCall("click_layer_button", json{{"selector", "#Background"},
                                                        {"button", "visibility"},
                                                        {"include_display_before_render", true},
                                                        {"include_final_frame", true},
                                                        {"include_display_frame", true}});

  ASSERT_TRUE(click.body.value("ok", false)) << click.body.dump(2);
  EXPECT_TRUE(click.body.value("mutation_queued", false));
  EXPECT_TRUE(click.body["before"].value("visible", false));
  ASSERT_TRUE(click.body["after"].is_object()) << click.body.dump(2);
  EXPECT_FALSE(click.body["after"].value("visible", true));
  EXPECT_EQ(click.body["display_before_render"].value("path", ""), "tiles");
  EXPECT_GT(click.body["display_before_render"].value("tile_count", 0), 0);
  EXPECT_TRUE(click.body["display_before_render_bitmap"].is_object()) << click.body.dump(2);
  ASSERT_TRUE(click.body["render_stages"].is_array()) << click.body.dump(2);
  ASSERT_FALSE(click.body["render_stages"].empty()) << click.body.dump(2);
  EXPECT_GT(click.body.value("attached_image_count", 0), 0);

  ToolCallResult source = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(source.body.value("ok", false)) << source.body.dump(2);
  EXPECT_NE(source.body.value("text", "").find(R"(display="none")"), std::string::npos);
}

// INVARIANT: The eye toggle edits display. The row still reflects authored visibility.
TEST(EditorControlSessionTest, ClickLayerVisibilityButtonCannotRevealVisibilityHiddenElement) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <rect id="Background" width="40" height="20" fill="red"/>
  <rect id="Hidden" visibility="hidden" x="12" y="4" width="16" height="12" fill="blue"/>
</svg>)svg";

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 40},
                                                                {"canvas_height", 20},
                                                                {"render_after_load", true}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult click =
      session.handleToolCall("click_layer_button", json{{"selector", "#Hidden"},
                                                        {"button", "visibility"},
                                                        {"include_display_before_render", false},
                                                        {"include_final_frame", false},
                                                        {"include_display_frame", false}});

  ASSERT_TRUE(click.body.value("ok", false)) << click.body.dump(2);
  EXPECT_FALSE(click.body["before"].value("visible", true))
      << "an element hidden by `visibility` starts with a closed eye";
  ASSERT_TRUE(click.body["after"].is_object()) << click.body.dump(2);
  EXPECT_FALSE(click.body["after"].value("visible", true))
      << "Show writes `display`; it cannot clear a `visibility` hide, so the eye stays closed";

  ToolCallResult source = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(source.body.value("ok", false)) << source.body.dump(2);
  EXPECT_NE(source.body.value("text", "").find(R"(display="inline")"), std::string::npos)
      << "the click still wrote the `display` attribute it owns";
}

TEST(EditorControlSessionTest, HidingSplashBackgroundDropsGhostPixelsFromSettledFrame) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", splashFile.contents},
                                                                {"canvas_width", 892},
                                                                {"canvas_height", 512},
                                                                {"render_after_load", true}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult click =
      session.handleToolCall("click_layer_button", json{{"selector", "#Background"},
                                                        {"button", "visibility"},
                                                        {"include_display_before_render", true},
                                                        {"include_final_frame", true},
                                                        {"include_display_frame", true}});

  ASSERT_TRUE(click.body.value("ok", false)) << click.body.dump(2);
  ASSERT_TRUE(click.body["after"].is_object()) << click.body.dump(2);
  EXPECT_FALSE(click.body["after"].value("visible", true));
  ASSERT_TRUE(click.body["display_before_render_bitmap"]["alpha"].is_object())
      << click.body.dump(2);
  EXPECT_EQ(click.body["display_before_render_bitmap"]["alpha"]["corner_samples"]["top_left"]["a"],
            255)
      << "The immediate display capture documents the confirmed stale pre-render frame.";

  ASSERT_TRUE(click.body["render_stages"].is_array()) << click.body.dump(2);
  ASSERT_FALSE(click.body["render_stages"].empty()) << click.body.dump(2);
  const json& finalBitmap = click.body["render_stages"].back()["bitmap"];
  ASSERT_TRUE(finalBitmap["alpha"].is_object()) << click.body.dump(2);
  EXPECT_EQ(finalBitmap["alpha"]["corner_samples"]["top_left"]["a"], 0)
      << "After #Background is hidden and the render settles, the splash corner should be "
         "transparent instead of retaining the old full-canvas background tile.";
  EXPECT_GT(finalBitmap["alpha"].value("transparent_pixels", 0u), 0u) << finalBitmap.dump(2);

  ASSERT_TRUE(click.body.contains("display_after_render")) << click.body.dump(2);
  ASSERT_TRUE(click.body.contains("display_after_render_bitmap")) << click.body.dump(2);
  const json& displayAfterBitmap = click.body.at("display_after_render_bitmap");
  ASSERT_TRUE(displayAfterBitmap.at("alpha").is_object()) << click.body.dump(2);
  EXPECT_EQ(displayAfterBitmap.at("alpha").at("corner_samples").at("top_left").at("a"), 0)
      << "The presented frame after hiding #Background must match the settled render. A nonzero "
         "corner alpha here is a stale texture/cache pixel, even when the renderer bitmap is "
         "already transparent.";
  EXPECT_GT(displayAfterBitmap.at("alpha").value("transparent_pixels", 0u), 0u)
      << displayAfterBitmap.dump(2);
}

TEST(EditorControlSessionTest, DraggingSplashBackgroundDropsGhostPixelsFromPresentedFrame) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", splashFile.contents},
                                                                {"canvas_width", 892},
                                                                {"canvas_height", 512},
                                                                {"render_after_load", true}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  // INVARIANT: A locked layer cannot be dragged, so unlock the splash background first.
  ToolCallResult unlock =
      session.handleToolCall("click_layer_button", json{{"selector", "#Background"},
                                                        {"button", "lock"},
                                                        {"include_display_before_render", false},
                                                        {"include_final_frame", false},
                                                        {"include_display_frame", false}});
  ASSERT_TRUE(unlock.body.value("ok", false)) << unlock.body.dump(2);
  ASSERT_EQ(unlock.body["after"].value("locked", true), false) << unlock.body.dump(2);

  ToolCallResult drag =
      session.handleToolCall("drag_selector", json{{"selector", "#Background"},
                                                   {"delta_x", 96.0},
                                                   {"delta_y", 0.0},
                                                   {"frames", 1},
                                                   {"release", false},
                                                   {"include_final_frame", false},
                                                   {"include_display_frame", true}});

  ASSERT_TRUE(drag.body.value("ok", false)) << drag.body.dump(2);
  ASSERT_TRUE(drag.body["frames"].is_array()) << drag.body.dump(2);
  ASSERT_GE(drag.body["frames"].size(), 2u) << drag.body.dump(2);
  const json& moveFrame = drag.body["frames"][1];
  ASSERT_EQ(moveFrame.value("label", ""), "move_1") << moveFrame.dump(2);
  ASSERT_TRUE(moveFrame.contains("display_before_render_bitmap")) << moveFrame.dump(2);
  const json& beforeBitmap = moveFrame.at("display_before_render_bitmap");
  ASSERT_TRUE(beforeBitmap.is_object() && beforeBitmap.contains("alpha")) << moveFrame.dump(2);
  const json& beforeAlpha = beforeBitmap.at("alpha");
  ASSERT_TRUE(beforeAlpha.is_object()) << moveFrame.dump(2);
  EXPECT_EQ(beforeAlpha.at("corner_samples").at("top_left").at("a"), 0)
      << "The immediate held-drag display capture should expose transparent canvas at the old "
         "left edge before the next render result lands.";
  ASSERT_TRUE(moveFrame.contains("display_after_render_bitmap")) << moveFrame.dump(2);
  const json& afterBitmap = moveFrame.at("display_after_render_bitmap");
  ASSERT_TRUE(afterBitmap.is_object() && afterBitmap.contains("alpha")) << moveFrame.dump(2);
  const json& afterAlpha = afterBitmap.at("alpha");
  ASSERT_TRUE(afterAlpha.is_object()) << moveFrame.dump(2);
  EXPECT_EQ(afterAlpha.at("corner_samples").at("top_left").at("a"), 0)
      << "After #Background moves right during an active drag, the presented frame should expose "
         "transparent canvas at the old left edge instead of keeping stale background pixels.";
  EXPECT_GT(afterAlpha.value("transparent_pixels", 0u), 0u) << afterBitmap.dump(2);
}

// INVARIANT: The tool and Edit menu share the same undo stack.
TEST(EditorControlSessionTest, HistoryUndoesAndRedoesDragThroughEditorTimeline) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="60">
  <rect id="target" x="10" y="10" width="20" height="20" fill="red"/>
</svg>)svg";

  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                              {"canvas_width", 100},
                                              {"canvas_height", 60},
                                              {"render_after_load", false}});
  ASSERT_FALSE(load.isError) << load.body.dump(2);
  const auto sourceText = [&session]() {
    return session.handleToolCall("get_svg_source", json::object()).body.value("text", "");
  };

  const ToolCallResult nothingToUndo =
      session.handleToolCall("history", json{{"action", "undo"}, {"render_after", false}});
  ASSERT_FALSE(nothingToUndo.isError) << nothingToUndo.body.dump(2);
  EXPECT_FALSE(nothingToUndo.body.value("applied", true)) << nothingToUndo.body.dump(2);

  const ToolCallResult drag =
      session.handleToolCall("drag_selector", json{{"selector", "#target"},
                                                   {"delta_x", 20.0},
                                                   {"delta_y", 0.0},
                                                   {"frames", 2},
                                                   {"render_mouse_down", false},
                                                   {"include_final_frame", false}});
  ASSERT_FALSE(drag.isError) << drag.body.dump(2);
  ASSERT_FALSE(
      session.handleToolCall("select_by_selector", json{{"selector", "#target"}, {"render", false}})
          .isError);
  const std::string dragged = sourceText();
  ASSERT_THAT(dragged, testing::HasSubstr("transform="));

  const ToolCallResult undo =
      session.handleToolCall("history", json{{"action", "undo"}, {"render_after", true}});
  ASSERT_FALSE(undo.isError) << undo.body.dump(2);
  EXPECT_TRUE(undo.body.value("applied", false)) << undo.body.dump(2);
  EXPECT_TRUE(undo.body.value("can_redo", false)) << undo.body.dump(2);
  EXPECT_THAT(sourceText(), testing::Not(testing::HasSubstr("transform=")));

  const ToolCallResult redo =
      session.handleToolCall("history", json{{"action", "redo"}, {"render_after", false}});
  ASSERT_FALSE(redo.isError) << redo.body.dump(2);
  EXPECT_TRUE(redo.body.value("applied", false)) << redo.body.dump(2);
  EXPECT_EQ(sourceText(), dragged);

  EXPECT_TRUE(session.handleToolCall("history", json{{"action", "sideways"}}).isError);
}

// INVARIANT: Undoing a visibility edit must preserve the preceding drag.
TEST(EditorControlSessionTest, UndoAfterLayerVisibilityClickRestoresOnlyTheToggle) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="260" height="180">
  <rect id="r" x="10" y="10" width="70" height="50" fill="#2f6fed"/>
  <circle id="c" cx="130" cy="35" r="25" fill="#f0b429"/>
</svg>)svg";

  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                              {"canvas_width", 260},
                                              {"canvas_height", 180},
                                              {"render_after_load", false}});
  ASSERT_FALSE(load.isError) << load.body.dump(2);
  const auto sourceText = [&session]() {
    return session.handleToolCall("get_svg_source", json::object()).body.value("text", "");
  };

  const ToolCallResult drag =
      session.handleToolCall("drag_selector", json{{"selector", "#r"},
                                                   {"delta_x", 20.0},
                                                   {"delta_y", 10.0},
                                                   {"frames", 2},
                                                   {"render_mouse_down", false},
                                                   {"include_final_frame", false}});
  ASSERT_FALSE(drag.isError) << drag.body.dump(2);
  const ToolCallResult hide =
      session.handleToolCall("click_layer_button", json{{"selector", "#c"},
                                                        {"button", "visibility"},
                                                        {"render_after_click", false},
                                                        {"include_display_before_render", false},
                                                        {"include_final_frame", false}});
  ASSERT_FALSE(hide.isError) << hide.body.dump(2);
  const std::string hidden = sourceText();
  ASSERT_THAT(hidden, testing::HasSubstr(R"(display="none")"));
  ASSERT_THAT(hidden, testing::HasSubstr("transform="));

  const ToolCallResult undo =
      session.handleToolCall("history", json{{"action", "undo"}, {"render_after", false}});
  ASSERT_FALSE(undo.isError) << undo.body.dump(2);
  EXPECT_TRUE(undo.body.value("applied", false)) << undo.body.dump(2);
  const std::string undone = sourceText();
  EXPECT_THAT(undone, testing::Not(testing::HasSubstr(R"(display="none")")))
      << "undo must restore the hidden layer:\n"
      << undone;
  EXPECT_THAT(undone, testing::HasSubstr("transform="))
      << "undo must leave the earlier drag applied:\n"
      << undone;
}

TEST(EditorControlSessionTest, InspectorStateReportsTheInspectorGeometryForTheSelection) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 80">
  <rect id="target" x="10" y="20" width="100" height="50" fill="red"/>
  <text id="label" x="10" y="60" font-size="12">Hi</text>
</svg>)svg";

  EditorControlSession session;
  EXPECT_TRUE(session.handleToolCall("inspector_state", json::object()).isError)
      << "inspector_state requires a loaded document";
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 120},
                                                                {"canvas_height", 80},
                                                                {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult none = session.handleToolCall("inspector_state", json::object());
  ASSERT_FALSE(none.isError) << none.body.dump(2);
  EXPECT_THAT(none.body["has_selection"], testing::Eq(json(false)));
  EXPECT_THAT(none.body["bounds_doc"], testing::Eq(json(nullptr)));

  ToolCallResult select = session.handleToolCall("select_by_selector",
                                                 json{{"selector", "#target"}, {"render", false}});
  ASSERT_TRUE(select.body.value("ok", false)) << select.body.dump(2);

  ToolCallResult inspector = session.handleToolCall("inspector_state", json::object());
  ASSERT_FALSE(inspector.isError) << inspector.body.dump(2);
  EXPECT_THAT(inspector.body["has_selection"], testing::Eq(json(true)));
  EXPECT_THAT(inspector.body.value("title", ""), testing::HasSubstr("rect id=\"target\""));
  EXPECT_THAT(inspector.body["bounds_doc"]["top_left"], testing::Eq(json{{"x", 10.0}, {"y", 20.0}}))
      << inspector.body.dump(2);
  EXPECT_THAT(inspector.body["bounds_doc"]["size"], testing::Eq(json{{"x", 100.0}, {"y", 50.0}}))
      << inspector.body.dump(2);
  EXPECT_THAT(inspector.body["transform"], testing::Not(testing::Eq(json(nullptr))));

  ToolCallResult selectText =
      session.handleToolCall("select_by_selector", json{{"selector", "#label"}, {"render", false}});
  ASSERT_TRUE(selectText.body.value("ok", false)) << selectText.body.dump(2);
  ToolCallResult textInspector = session.handleToolCall("inspector_state", json::object());
  ASSERT_FALSE(textInspector.isError) << textInspector.body.dump(2);
  const json& textBody = textInspector.body;
  ASSERT_TRUE(textBody["bounds_doc"].is_object()) << textBody.dump(2);
  const json& textSize = textBody["bounds_doc"]["size"];
  EXPECT_THAT(textSize.value("x", 0.0), testing::Gt(0.0)) << textBody.dump(2);
  EXPECT_THAT(textSize.value("y", 0.0), testing::Gt(0.0)) << textBody.dump(2);
}

TEST(EditorControlSessionTest, SelectBySelectorReportsTextFormatBarState) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 80">
  <rect id="r" width="10" height="10"/>
  <text id="t" x="10" y="40" font-family="Fira Code" font-size="24" font-weight="bold">Hi</text>
</svg>)svg";

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 120},
                                                                {"canvas_height", 80},
                                                                {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult rect =
      session.handleToolCall("select_by_selector", json{{"selector", "#r"}, {"render", false}});
  ASSERT_TRUE(rect.body.value("ok", false)) << rect.body.dump(2);
  EXPECT_THAT(rect.body["text_format"], testing::Eq(json(nullptr)));

  ToolCallResult text =
      session.handleToolCall("select_by_selector", json{{"selector", "#t"}, {"render", false}});
  ASSERT_TRUE(text.body.value("ok", false)) << text.body.dump(2);
  EXPECT_THAT(text.body["text_format"], testing::Eq(json{{"font_family", "Fira Code"},
                                                         {"font_size", 24.0},
                                                         {"bold", true},
                                                         {"italic", false},
                                                         {"underline", false}}))
      << text.body.dump(2);
}

TEST(EditorControlSessionTest, InvalidToolCallReturnsErrorResult) {
  EditorControlSession session;

  ToolCallResult result = session.handleToolCall("drag_selector", json::object());

  EXPECT_TRUE(result.isError);
  EXPECT_TRUE(result.body["error"].is_string());
}

TEST(EditorControlSessionTest, EditsSvgSourceRangeAndRendersPreview) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <rect id="target" width="40" height="20" fill="red"/>
</svg>)svg";

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 40},
                                                                {"canvas_height", 20},
                                                                {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult source = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(source.body.value("ok", false)) << source.body.dump(2);
  const std::string text = source.body.value("text", "");
  const std::size_t fillOffset = text.find("red");
  ASSERT_NE(fillOffset, std::string::npos);
  const std::uint64_t revision =
      source.body["source"].value("source_revision", static_cast<std::uint64_t>(0));

  ToolCallResult edit = session.handleToolCall(
      "edit_svg_source",
      json{{"expected_source_revision", revision},
           {"edits",
            json::array({json{{"offset", fillOffset}, {"delete_count", 3}, {"insert", "blue"}}})},
           {"canvas_width", 40},
           {"canvas_height", 20},
           {"include_final_frame", true}});
  ASSERT_TRUE(edit.body.value("ok", false)) << edit.body.dump(2);
  EXPECT_TRUE(edit.body.value("parsed", false));
  EXPECT_FALSE(edit.body.value("preview_stale", true));
  EXPECT_FALSE(edit.images.empty());

  ToolCallResult editedSource = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(editedSource.body.value("ok", false)) << editedSource.body.dump(2);
  EXPECT_NE(editedSource.body.value("text", "").find("fill=\"blue\""), std::string::npos);
}

// INVARIANT: Source-pane keystrokes use incremental sync to preserve element identity.
TEST(EditorControlSessionTest, SourcePaneDispatchEditsDocumentIncrementally) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <rect id="target" width="40" height="20" fill="red"/>
</svg>)svg";

  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                              {"canvas_width", 40},
                                              {"canvas_height", 20},
                                              {"render_after_load", false}});
  ASSERT_FALSE(load.isError) << load.body.dump(2);
  const auto selectTarget = [&session]() {
    return session.handleToolCall("select_by_selector",
                                  json{{"selector", "#target"}, {"render", false}});
  };
  const ToolCallResult before = selectTarget();
  ASSERT_FALSE(before.isError) << before.body.dump(2);

  const std::string text =
      session.handleToolCall("get_svg_source", json::object()).body.value("text", "");
  const std::size_t fillOffset = text.find("red");
  ASSERT_NE(fillOffset, std::string::npos);
  const ToolCallResult edit = session.handleToolCall(
      "edit_svg_source",
      json{{"dispatch", "source_pane"},
           {"edits",
            json::array({json{{"offset", fillOffset}, {"delete_count", 3}, {"insert", "blue"}}})},
           {"render_after_edit", true}});
  ASSERT_FALSE(edit.isError) << edit.body.dump(2);
  EXPECT_TRUE(edit.body.value("document_matches_draft", false)) << edit.body.dump(2);
  EXPECT_TRUE(edit.body["source_diagnostic"].is_null()) << edit.body.dump(2);
  EXPECT_FALSE(edit.body["source"].value("preview_stale", true)) << edit.body.dump(2);

  const ToolCallResult after = selectTarget();
  ASSERT_FALSE(after.isError) << after.body.dump(2);
  EXPECT_EQ(after.body["selection"]["entity"], before.body["selection"]["entity"])
      << "an attribute keystroke must edit the element in place";
  EXPECT_THAT(session.handleToolCall("get_svg_source", json::object()).body.value("text", ""),
              testing::HasSubstr(R"(fill="blue")"));

  EXPECT_TRUE(session
                  .handleToolCall("edit_svg_source",
                                  json{{"dispatch", "source_pane"}, {"replace_source", "<svg/>"}})
                  .isError);
  const std::uint64_t revisionBefore = session.handleToolCall("get_svg_source", json::object())
                                           .body["source"]
                                           .value("source_revision", static_cast<std::uint64_t>(0));
  EXPECT_TRUE(
      session
          .handleToolCall("edit_svg_source",
                          json{{"dispatch", "source_pane"},
                               {"allow_parse_failure", false},
                               {"edits", json::array({json{{"offset", 0}, {"insert", "x"}}})}})
          .isError)
      << "source_pane keeps malformed keystrokes, so it refuses allow_parse_failure: false";
  EXPECT_EQ(session.handleToolCall("get_svg_source", json::object())
                .body["source"]
                .value("source_revision", static_cast<std::uint64_t>(0)),
            revisionBefore);
}

// INVARIANT: Undo repairs the source diagnostic without replacing unaffected siblings.
TEST(EditorControlSessionTest, SourcePaneTagRenameUndoRestoresElement) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="260" height="180">
  <rect id="r" x="10" y="10" width="70" height="50" fill="#2f6fed"/>
  <ellipse id="e" cx="210" cy="35" rx="35" ry="22" fill="#35a16b"/>
</svg>)svg";

  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                              {"canvas_width", 260},
                                              {"canvas_height", 180},
                                              {"render_after_load", false}});
  ASSERT_FALSE(load.isError) << load.body.dump(2);
  const auto select = [&session](std::string_view selector) {
    return session.handleToolCall("select_by_selector",
                                  json{{"selector", selector}, {"render", false}});
  };
  const ToolCallResult rectBefore = select("#r");
  ASSERT_FALSE(rectBefore.isError) << rectBefore.body.dump(2);

  const std::size_t insertOffset = std::string_view(kScene).find("lipse");
  ASSERT_NE(insertOffset, std::string_view::npos);
  const ToolCallResult typed = session.handleToolCall(
      "edit_svg_source",
      json{{"dispatch", "source_pane"},
           {"edits", json::array({json{{"offset", insertOffset}, {"insert", "X"}}})},
           {"render_after_edit", false}});
  ASSERT_FALSE(typed.isError) << typed.body.dump(2);
  EXPECT_TRUE(typed.body["source_diagnostic"].is_null()) << typed.body.dump(2);

  const ToolCallResult undone = session.handleToolCall(
      "edit_svg_source",
      json{{"dispatch", "source_pane"},
           {"edits", json::array({json{{"offset", insertOffset}, {"delete_count", 1}}})},
           {"render_after_edit", true}});
  ASSERT_FALSE(undone.isError) << undone.body.dump(2);
  EXPECT_TRUE(undone.body.value("document_matches_draft", false)) << undone.body.dump(2);
  EXPECT_TRUE(undone.body["source_diagnostic"].is_null()) << undone.body.dump(2);
  for (const ToolCallResult* keystroke : {&typed, &undone}) {
    EXPECT_FALSE(keystroke->body["edits"][0].value("document_replace_queued", true))
        << keystroke->body.dump(2);
  }

  const ToolCallResult ellipse = select("#e");
  ASSERT_FALSE(ellipse.isError) << ellipse.body.dump(2);
  EXPECT_EQ(ellipse.body["selection"].value("tag", ""), "ellipse") << ellipse.body.dump(2);
  EXPECT_TRUE(ellipse.body["selection_bounds_doc"].is_object()) << ellipse.body.dump(2);
  const ToolCallResult rectAfter = select("#r");
  ASSERT_FALSE(rectAfter.isError) << rectAfter.body.dump(2);
  EXPECT_EQ(rectAfter.body["selection"]["entity"], rectBefore.body["selection"]["entity"])
      << "the edits must not reparse the document";
}

// INVARIANT: Retain the last valid DOM and mark the preview stale until the source is repaired.
TEST(EditorControlSessionTest, SourcePaneMalformedEditKeepsPreviewStale) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20"><g id="group"><rect width="40" height="20"/></g></svg>)svg";
  EditorControlSession session;
  ASSERT_FALSE(session
                   .handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                    {"render_after_load", false}})
                   .isError);
  const std::size_t tagOffset = std::string_view(kScene).find("<g id") + 1;

  const ToolCallResult broken = session.handleToolCall(
      "edit_svg_source",
      json{{"dispatch", "source_pane"},
           {"edits",
            json::array({json{{"offset", tagOffset}, {"delete_count", 1}, {"insert", "a"}}})},
           {"render_after_edit", false}});
  ASSERT_FALSE(broken.isError) << broken.body.dump(2);
  EXPECT_FALSE(broken.body["source_diagnostic"].is_null()) << broken.body.dump(2);
  EXPECT_TRUE(broken.body["source"].value("preview_stale", false)) << broken.body.dump(2);

  const ToolCallResult repaired = session.handleToolCall(
      "edit_svg_source",
      json{{"dispatch", "source_pane"},
           {"edits",
            json::array({json{{"offset", tagOffset}, {"delete_count", 1}, {"insert", "g"}}})},
           {"render_after_edit", false}});
  ASSERT_FALSE(repaired.isError) << repaired.body.dump(2);
  EXPECT_TRUE(repaired.body["source_diagnostic"].is_null()) << repaired.body.dump(2);
  EXPECT_FALSE(repaired.body["source"].value("preview_stale", true)) << repaired.body.dump(2);
}

TEST(EditorControlSessionTest, SourcePaneSvgProjectionFailureKeepsPreviewStale) {
  constexpr std::string_view kScene =
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 40 20'><g/></svg>";
  constexpr std::string_view kInvalidStyle = "<style><rect/></style>";
  EditorControlSession session;
  const ToolCallResult loaded = session.handleToolCall(
      "load_svg", json{{"svg_source", std::string(kScene)}, {"render_after_load", false}});
  ASSERT_FALSE(loaded.isError) << loaded.body.dump(2);
  const std::size_t offset = kScene.find("<g/>");
  ASSERT_NE(offset, std::string_view::npos);
  const auto edit = [&session, offset](std::size_t count, std::string_view replacement) {
    return session.handleToolCall(
        "edit_svg_source",
        json{{"dispatch", "source_pane"},
             {"edits", json::array({json{
                           {"offset", offset}, {"delete_count", count}, {"insert", replacement}}})},
             {"render_after_edit", false}});
  };

  const ToolCallResult broken = edit(4, kInvalidStyle);
  ASSERT_FALSE(broken.isError) << broken.body.dump(2);
  EXPECT_TRUE(broken.body["source_diagnostic"].is_null()) << broken.body.dump(2);
  ASSERT_TRUE(broken.body["parse_diagnostic"].is_string()) << broken.body.dump(2);
  EXPECT_TRUE(broken.body["source"].value("preview_stale", false)) << broken.body.dump(2);
  EXPECT_EQ(broken.body["source"]["last_parse_error"], broken.body["parse_diagnostic"]);
  EXPECT_EQ(broken.body["source"]["loaded_source_revision"],
            loaded.body["source"]["loaded_source_revision"]);

  const ToolCallResult repaired = edit(kInvalidStyle.size(), "<g/>");
  ASSERT_FALSE(repaired.isError) << repaired.body.dump(2);
  EXPECT_TRUE(repaired.body["parse_diagnostic"].is_null()) << repaired.body.dump(2);
  EXPECT_FALSE(repaired.body["source"].value("preview_stale", true)) << repaired.body.dump(2);
  EXPECT_TRUE(repaired.body["source"]["last_parse_error"].is_null());
  EXPECT_EQ(repaired.body["source"]["loaded_source_revision"],
            repaired.body["source"]["source_revision"]);
}

TEST(EditorControlSessionTest, SourcePaneDispatchRejectsPathChangesBeforeEditingTheDraft) {
  constexpr std::string_view kScene =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect fill="red"/></svg>)";
  for (const std::string& replacementPath : {std::string("renamed.svg"), std::string()}) {
    EditorControlSession session;
    ASSERT_FALSE(session
                     .handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                      {"source_path", "original.svg"},
                                                      {"render_after_load", false}})
                     .isError);
    ASSERT_FALSE(
        session.handleToolCall("select_by_selector", json{{"selector", "rect"}, {"render", false}})
            .isError);
    EditorApp& app = EditorControlSessionTestAccess::app(session);
    const auto selected = app.selectedElements();
    const bool wasDirty = app.isDirty();
    const auto filePath = app.currentFilePath();
    const auto before = session.handleToolCall("get_svg_source", json::object());
    ASSERT_FALSE(before.isError);
    const json edits = json::array(
        {json{{"offset", kScene.find("red")}, {"delete_count", 3}, {"insert", "blue"}}});
    const auto rejected =
        session.handleToolCall("edit_svg_source", json{{"dispatch", "source_pane"},
                                                       {"source_path", replacementPath},
                                                       {"edits", edits},
                                                       {"render_after_edit", false}});
    EXPECT_TRUE(rejected.isError) << rejected.body.dump(2);
    const auto unchanged = session.handleToolCall("get_svg_source", json::object());
    EXPECT_THAT(unchanged.body, testing::Eq(before.body));
    EXPECT_THAT(app.selectedElements(), testing::ElementsAreArray(selected));
    EXPECT_EQ(app.isDirty(), wasDirty);
    EXPECT_THAT(app.currentFilePath(), testing::Eq(filePath));
    const auto accepted =
        session.handleToolCall("edit_svg_source", json{{"dispatch", "source_pane"},
                                                       {"source_path", "original.svg"},
                                                       {"edits", edits},
                                                       {"render_after_edit", false}});
    ASSERT_FALSE(accepted.isError) << accepted.body.dump(2);
    EXPECT_EQ(accepted.body["source"]["source_path"], "original.svg");
    EXPECT_GT(accepted.body["source"]["source_revision"], before.body["source"]["source_revision"]);
    EXPECT_THAT(session.handleToolCall("get_svg_source", json::object()).body.value("text", ""),
                testing::HasSubstr("blue"));
    const auto omitted = session.handleToolCall(
        "edit_svg_source",
        json{{"dispatch", "source_pane"},
             {"edits",
              json::array(
                  {json{{"offset", kScene.find("red")}, {"delete_count", 4}, {"insert", "red"}}})},
             {"render_after_edit", false}});
    ASSERT_FALSE(omitted.isError) << omitted.body.dump(2);
    EXPECT_EQ(omitted.body["source"]["source_path"], "original.svg");
  }
}

TEST(EditorControlSessionTest, SourcePaneDispatchAppliesCanvasOverrides) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20"><rect width="40" height="20" fill="red"/></svg>)svg";
  EditorControlSession session;
  ASSERT_FALSE(session
                   .handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                    {"canvas_width", 40},
                                                    {"canvas_height", 20},
                                                    {"render_after_load", false}})
                   .isError);
  const std::size_t fillOffset = std::string_view(kScene).find("red");

  const ToolCallResult edit = session.handleToolCall(
      "edit_svg_source",
      json{{"dispatch", "source_pane"},
           {"edits",
            json::array({json{{"offset", fillOffset}, {"delete_count", 3}, {"insert", "blue"}}})},
           {"canvas_width", 80},
           {"canvas_height", 40},
           {"render_after_edit", false}});
  ASSERT_FALSE(edit.isError) << edit.body.dump(2);

  const ToolCallResult state = session.handleToolCall("session_state", json::object());
  ASSERT_FALSE(state.isError) << state.body.dump(2);
  EXPECT_EQ(state.body["canvas"], (json{{"width", 80}, {"height", 40}})) << state.body.dump(2);
}

TEST(EditorControlSessionTest, InvalidSvgSourceEditKeepsDraftAndStalePreview) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <rect id="target" width="40" height="20" fill="red"/>
</svg>)svg";
  constexpr std::string_view kFixedScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <circle id="target" cx="20" cy="10" r="8" fill="white" stroke="black"/>
</svg>)svg";

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 40},
                                                                {"canvas_height", 20},
                                                                {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);
  const std::uint64_t initialRevision =
      load.body["source"].value("source_revision", static_cast<std::uint64_t>(0));

  ToolCallResult invalid = session.handleToolCall(
      "edit_svg_source", json{{"expected_source_revision", initialRevision},
                              {"replace_source", "<svg xmlns=\"http://www.w3.org/2000/svg\">"},
                              {"render_after_edit", true}});
  ASSERT_TRUE(invalid.body.value("ok", false)) << invalid.body.dump(2);
  EXPECT_FALSE(invalid.body.value("parsed", true));
  EXPECT_TRUE(invalid.body.value("preview_stale", false));
  EXPECT_TRUE(invalid.body["parse_error"].is_string());
  EXPECT_TRUE(invalid.images.empty());

  ToolCallResult staleGuard =
      session.handleToolCall("edit_svg_source", json{{"expected_source_revision", initialRevision},
                                                     {"replace_source", std::string(kFixedScene)}});
  EXPECT_TRUE(staleGuard.isError);

  ToolCallResult draft = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(draft.body.value("ok", false)) << draft.body.dump(2);
  EXPECT_EQ(draft.body.value("text", ""), "<svg xmlns=\"http://www.w3.org/2000/svg\">");
  EXPECT_TRUE(draft.body["source"].value("preview_stale", false));

  const std::uint64_t draftRevision =
      draft.body["source"].value("source_revision", static_cast<std::uint64_t>(0));
  ToolCallResult fixed =
      session.handleToolCall("edit_svg_source", json{{"expected_source_revision", draftRevision},
                                                     {"replace_source", std::string(kFixedScene)},
                                                     {"render_after_edit", false}});
  ASSERT_TRUE(fixed.body.value("ok", false)) << fixed.body.dump(2);
  EXPECT_TRUE(fixed.body.value("parsed", false));
  EXPECT_FALSE(fixed.body["source"].value("preview_stale", true));
}

TEST(EditorControlSessionTest, PreDragRenderUsesLayeredCompositedTiles) {
  EditorControlSession session;

  ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kFilteredScene)},
                                              {"canvas_width", 120},
                                              {"canvas_height", 80},
                                              {"render_after_load", true}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);
  ASSERT_TRUE(load.body.contains("render_stages"));
  ASSERT_FALSE(load.body["render_stages"].empty());

  const json& stage = load.body["render_stages"].back();
  ASSERT_FALSE(stage["composited_preview"].is_null());
  EXPECT_EQ(stage["composited_preview"].value("tile_count", 0), 3);
  ASSERT_EQ(stage["composited_preview"]["tiles"].size(), 3u);
  EXPECT_TRUE(std::ranges::any_of(stage["composited_preview"]["tiles"], [](const json& tile) {
    return tile.value("kind", "") == "layer";
  }));
  EXPECT_FALSE(std::ranges::any_of(stage["composited_preview"]["tiles"], [](const json& tile) {
    return tile.value("id", "") == "full-canvas";
  }));

  const json& display = stage["display_preview"];
  EXPECT_EQ(display.value("path", ""), "tiles");
  EXPECT_EQ(display.value("tile_count", 0), 3);
  ASSERT_EQ(display["tiles"].size(), 3u);
  EXPECT_FALSE(std::ranges::any_of(
      display["tiles"], [](const json& tile) { return tile.value("id", "") == "full-canvas"; }));
}

TEST(EditorControlSessionTest, MovingTheOnlyShapeOffTheCanvasClearsTheDisplayedTiles) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 40 20">
  <rect id="target" x="10" y="4" width="8" height="8" fill="red"/>
</svg>)svg";
  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                              {"canvas_width", 40},
                                              {"canvas_height", 20},
                                              {"render_after_load", true}});
  ASSERT_FALSE(load.isError) << load.body.dump(2);
  ASSERT_FALSE(load.body["render_stages"].empty()) << load.body.dump(2);
  ASSERT_GT(load.body["render_stages"].back()["display_preview"].value("tile_count", 0), 0)
      << load.body.dump(2);

  const ToolCallResult edit = session.handleToolCall(
      "edit_svg_source", json{{"dispatch", "source_pane"},
                              {"edits", json::array({json{{"offset", kScene.find("10\" y")},
                                                          {"delete_count", 2},
                                                          {"insert", "5000"}}})},
                              {"render_after_edit", true}});
  ASSERT_FALSE(edit.isError) << edit.body.dump(2);
  ASSERT_FALSE(edit.body["render_stages"].empty()) << edit.body.dump(2);
  const json& display = edit.body["render_stages"].back()["display_preview"];
  EXPECT_EQ(display.value("path", ""), "empty") << edit.body.dump(2);
  EXPECT_EQ(display.value("tile_count", -1), 0) << edit.body.dump(2);
}

TEST(EditorControlSessionTest, SelectsBySelectorAndDragsThroughCompositedPreview) {
  EditorControlSession session;

  ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kFilteredScene)},
                                              {"canvas_width", 120},
                                              {"canvas_height", 80},
                                              {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false));

  ToolCallResult select =
      session.handleToolCall("select_by_selector", json{{"selector", "#target"}, {"render", true}});
  ASSERT_TRUE(select.body.value("ok", false));
  ASSERT_EQ(select.body["selection"].value("id", ""), "target");
  ASSERT_TRUE(select.body.contains("render_stages"));

  ToolCallResult drag =
      session.handleToolCall("drag_selector", json{{"selector", "#target"},
                                                   {"delta_x", 12.0},
                                                   {"delta_y", 3.0},
                                                   {"frames", 3},
                                                   {"include_final_frame", true}});
  ASSERT_TRUE(drag.body.value("ok", false));
  EXPECT_EQ(drag.body["final_selection"].value("id", ""), "target");
  EXPECT_FALSE(drag.images.empty());

  const json& firstMoveStages = drag.body["frames"][1]["stages"];
  ASSERT_FALSE(firstMoveStages.empty());
  bool sawCompositedPreview = false;
  for (const json& stage : firstMoveStages) {
    if (!stage["composited_preview"].is_null()) {
      sawCompositedPreview = true;
      EXPECT_GT(stage["composited_preview"].value("tile_count", 0), 0);
      for (const json& tile : stage["composited_preview"]["tiles"]) {
        ASSERT_TRUE(tile["bitmap"].contains("content_hash"));
        if (!tile["bitmap"].value("empty", true)) {
          EXPECT_TRUE(tile["bitmap"]["content_hash"].is_string());
        }
      }
      for (const json& tile : stage["display_preview"]["tiles"]) {
        EXPECT_TRUE(tile.contains("content_hash"));
        EXPECT_TRUE(tile["content_hash"].is_string());
      }
    }
  }
  EXPECT_TRUE(sawCompositedPreview);
}

TEST(EditorControlSessionTest, DocumentDragMovesWorldBoundsByTheRequestedDelta) {
  constexpr std::array<std::string_view, 2> kScenes = {
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">
<rect id="target" x="20" y="30" width="40" height="20" fill="red"/></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">
<g transform="translate(40 20) rotate(30) scale(1.5 0.75)">
<rect id="target" x="20" y="30" width="40" height="20" fill="red"/></g></svg>)svg",
  };

  for (const std::string_view source : kScenes) {
    SCOPED_TRACE(source);
    EditorControlSession session;
    const ToolCallResult load =
        session.handleToolCall("load_svg", json{{"svg_source", source},
                                                {"canvas_width", 300},
                                                {"canvas_height", 200},
                                                {"render_after_load", false}});
    ASSERT_FALSE(load.isError) << load.body.dump(2);
    const auto bounds = [&session]() {
      return session.handleToolCall("select_by_selector",
                                    json{{"selector", "#target"}, {"render", false}});
    };
    const ToolCallResult before = bounds();
    ASSERT_FALSE(before.isError) << before.body.dump(2);
    ASSERT_TRUE(before.body["selection_bounds_doc"].is_object());

    const ToolCallResult drag =
        session.handleToolCall("drag_selector", json{{"selector", "#target"},
                                                     {"delta_x", 50.0},
                                                     {"delta_y", 30.0},
                                                     {"frames", 2},
                                                     {"render_mouse_down", false},
                                                     {"include_final_frame", false}});
    ASSERT_FALSE(drag.isError) << drag.body.dump(2);
    const ToolCallResult after = bounds();
    ASSERT_FALSE(after.isError) << after.body.dump(2);
    ASSERT_TRUE(after.body["selection_bounds_doc"].is_object());

    const json& initial = before.body["selection_bounds_doc"]["center"];
    const json& final = after.body["selection_bounds_doc"]["center"];
    // INVARIANT: An ancestor scale can magnify six-decimal transform writeback rounding.
    constexpr double kWritebackTolerance = 1e-5;
    EXPECT_NEAR(final["x"].get<double>() - initial["x"].get<double>(), 50.0, kWritebackTolerance)
        << before.body.dump(2) << after.body.dump(2);
    EXPECT_NEAR(final["y"].get<double>() - initial["y"].get<double>(), 30.0, kWritebackTolerance)
        << before.body.dump(2) << after.body.dump(2);
  }
}

TEST(EditorControlSessionTest, DragWritebackSerializesTransformLikeTheEditor) {
  // INVARIANT: The session serializer preserves the authored translate/rotate list.
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">
<rect id="target" width="20" height="20" fill="red"
      transform="translate(10 10) rotate(30)"/></svg>)svg";

  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", kScene},
                                              {"canvas_width", 300},
                                              {"canvas_height", 200},
                                              {"render_after_load", false}});
  ASSERT_FALSE(load.isError) << load.body.dump(2);
  const ToolCallResult drag =
      session.handleToolCall("drag_selector", json{{"selector", "#target"},
                                                   {"delta_x", 50.0},
                                                   {"delta_y", 30.0},
                                                   {"frames", 2},
                                                   {"render_mouse_down", false},
                                                   {"include_final_frame", false}});
  ASSERT_FALSE(drag.isError) << drag.body.dump(2);
  const ToolCallResult tool = session.handleToolCall("set_active_tool", json{{"tool", "select"}});
  ASSERT_FALSE(tool.isError) << tool.body.dump(2);

  const ToolCallResult source = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(source.body.value("ok", false)) << source.body.dump(2);
  EXPECT_THAT(source.body.value("text", ""),
              testing::HasSubstr(R"svg(transform="translate(60 40) rotate(30)")svg"));
}

TEST(EditorControlSessionTest, ScreenSpaceReplayConvertsDragDistanceByViewportZoom) {
  constexpr std::string_view kScene = R"svg(<svg xmlns="http://www.w3.org/2000/svg"
    width="300" height="200"><rect id="target" x="20" y="30" width="40" height="20"/>
</svg>)svg";
  repro::ReproViewport viewport;
  viewport.paneSizeW = 300;
  viewport.paneSizeH = 200;
  viewport.zoom = 1.15;
  viewport.panDocX = 150;
  viewport.panDocY = 100;
  viewport.panScreenX = 150;
  viewport.panScreenY = 100;
  viewport.viewBoxW = 300;
  viewport.viewBoxH = 200;

  for (const double dpr : {1.0, 2.0}) {
    for (const bool documentInput : {false, true}) {
      SCOPED_TRACE(dpr);
      SCOPED_TRACE(documentInput);
      viewport.devicePixelRatio = dpr;
      repro::ReproFile replay;
      replay.metadata.svgPath = "drag_distance.svg";
      replay.metadata.svgSource = std::string(kScene);
      replay.metadata.windowWidth = 300;
      replay.metadata.windowHeight = 200;
      replay.metadata.displayScale = dpr;
      constexpr std::array<double, 4> kScreenX = {23.5, 48.5, 73.5, 73.5};
      constexpr std::array<double, 4> kScreenY = {31.0, 46.0, 61.0, 61.0};
      constexpr std::array<double, 4> kDocumentX = {40.0, 65.0, 90.0, 90.0};
      constexpr std::array<double, 4> kDocumentY = {40.0, 55.0, 70.0, 70.0};
      for (std::uint64_t index = 0; index < kScreenX.size(); ++index) {
        repro::ReproFrame frame;
        frame.index = index;
        frame.timestampSeconds = static_cast<double>(index) / 60.0;
        frame.deltaMs = 1000.0 / 60.0;
        frame.mouseX = kScreenX[index];
        frame.mouseY = kScreenY[index];
        frame.mouseButtonMask = index < 3 ? 1 : 0;
        frame.viewport = viewport;
        if (documentInput) {
          frame.mouseDocX = kDocumentX[index];
          frame.mouseDocY = kDocumentY[index];
        }
        if (index == 0) {
          repro::ReproEvent down;
          down.kind = repro::ReproEvent::Kind::MouseDown;
          down.hit = repro::ReproHit{.id = "target", .tag = "rect"};
          frame.events.push_back(std::move(down));
        } else if (index == 3) {
          frame.events.push_back({.kind = repro::ReproEvent::Kind::MouseUp});
        }
        replay.frames.push_back(std::move(frame));
      }

      const std::filesystem::path path =
          TestScratchDir() / ("drag_distance_" + std::to_string(static_cast<int>(dpr)) +
                              (documentInput ? "_doc.rnr" : "_screen.rnr"));
      ASSERT_TRUE(repro::WriteReproFile(path, replay));
      EditorControlSession session;
      const ToolCallResult result =
          session.handleToolCall("replay_rnr", json{{"rnr_path", path.string()},
                                                    {"render_each_frame", false},
                                                    {"include_frame_results", false}});
      std::string replayError;
      if (result.isError) {
        replayError = result.body.value("error", std::string("missing replay error detail"));
        const std::string replayPath = path.string();
        const std::string redactedPath = "<test .rnr path>";
        for (std::size_t offset = replayError.find(replayPath); offset != std::string::npos;
             offset = replayError.find(replayPath, offset + redactedPath.size())) {
          replayError.replace(offset, replayPath.size(), redactedPath);
        }
      }
      ASSERT_FALSE(result.isError) << "drag replay failed: " << replayError;
      const ToolCallResult selection = session.handleToolCall(
          "select_by_selector", json{{"selector", "#target"}, {"render", false}});
      ASSERT_FALSE(selection.isError) << selection.body.dump(2);
      const json& center = selection.body["selection_bounds_doc"]["center"];
      const double expectedX = documentInput ? 90.0 : 40.0 + 50.0 / viewport.zoom;
      const double expectedY = documentInput ? 70.0 : 40.0 + 30.0 / viewport.zoom;
      EXPECT_NEAR(center["x"].get<double>(), expectedX, 1e-6) << selection.body.dump(2);
      EXPECT_NEAR(center["y"].get<double>(), expectedY, 1e-6) << selection.body.dump(2);
    }
  }
}

TEST(EditorControlSessionTest, TransformSelectorResizesThroughHandleAndExposesAffinePreview) {
  constexpr std::string_view kScene = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 80" width="100" height="80">
  <rect width="100" height="80" fill="white"/>
  <rect id="target" x="20" y="20" width="40" height="20" fill="blue"/>
</svg>
)svg";

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 100},
                                                                {"canvas_height", 80},
                                                                {"render_after_load", true}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult resize =
      session.handleToolCall("transform_selector", json{{"selector", "#target"},
                                                        {"mode", "scale"},
                                                        {"corner", "bottom_right"},
                                                        {"delta_x", 20.0},
                                                        {"delta_y", 10.0},
                                                        {"frames", 2},
                                                        {"release", false},
                                                        {"include_final_frame", false}});
  ASSERT_TRUE(resize.body.value("ok", false)) << resize.body.dump(2);
  EXPECT_EQ(resize.body.value("gesture_kind", ""), "resize");
  EXPECT_EQ(resize.body.value("corner", ""), "bottom_right");

  const json& lastFrame = resize.body["frames"].back();
  ASSERT_TRUE(lastFrame["active_gesture_preview"].is_object()) << lastFrame.dump(2);
  EXPECT_EQ(lastFrame["active_gesture_preview"].value("kind", ""), "resize");
  const json& activePreview = lastFrame["display_before_render"]["active_drag_preview"];
  ASSERT_TRUE(activePreview.is_object()) << lastFrame.dump(2);
  ASSERT_TRUE(activePreview["document_from_cached_document"].is_object()) << activePreview.dump(2);
  EXPECT_FALSE(activePreview["document_from_cached_document"].value("is_translation", true));

  const Vector2d anchoredCorner =
      TransformJsonPoint(activePreview["document_from_cached_document"], Vector2d(20.0, 20.0));
  const Vector2d activeCorner =
      TransformJsonPoint(activePreview["document_from_cached_document"], Vector2d(60.0, 40.0));
  EXPECT_NEAR(anchoredCorner.x, 20.0, 1e-6);
  EXPECT_NEAR(anchoredCorner.y, 20.0, 1e-6);
  EXPECT_NEAR(activeCorner.x, 80.0, 1e-6);
  EXPECT_NEAR(activeCorner.y, 50.0, 1e-6);

  bool sawAffinePresentationTile = false;
  for (const json& tile : lastFrame["display_before_render"]["tiles"]) {
    if (!tile.value("is_drag_target", false)) {
      continue;
    }
    ASSERT_TRUE(tile["effective_document_from_cached_document"].is_object()) << tile.dump(2);
    EXPECT_FALSE(tile["effective_document_from_cached_document"].value("is_translation", true));
    sawAffinePresentationTile = true;
  }
  EXPECT_TRUE(sawAffinePresentationTile) << lastFrame["display_before_render"].dump(2);
}

TEST(EditorControlSessionTest, LargeScaleDragKeepsPresentedTileTransformAlignedWithHandle) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  EditorControlSession session;
  ASSERT_TRUE(session
                  .handleToolCall("load_svg", json{{"svg_source", splashFile.contents},
                                                   {"canvas_width", 892},
                                                   {"canvas_height", 512},
                                                   {"render_after_load", true}})
                  .body.value("ok", false));

  ToolCallResult select = session.handleToolCall("select_by_selector",
                                                 json{{"selector", "#Donner_D"}, {"render", true}});
  ASSERT_TRUE(select.body.value("ok", false)) << select.body.dump(2);
  ASSERT_TRUE(select.body["selection_bounds_doc"].is_object()) << select.body.dump(2);
  const json& bounds = select.body["selection_bounds_doc"];
  const double deltaX = bounds["size"].value("x", 0.0) * 2.0;
  const double deltaY = bounds["size"].value("y", 0.0) * 2.0;

  ToolCallResult scale =
      session.handleToolCall("transform_selector", json{{"selector", "#Donner_D"},
                                                        {"mode", "scale"},
                                                        {"corner", "bottom_right"},
                                                        {"delta_x", deltaX},
                                                        {"delta_y", deltaY},
                                                        {"frames", 8},
                                                        {"release", false},
                                                        {"include_final_frame", false}});
  ASSERT_TRUE(scale.body.value("ok", false)) << scale.body.dump(2);

  bool sawRecapturedDragTargetTile = false;
  for (const json& frame : scale.body["frames"]) {
    SCOPED_TRACE(frame.value("label", ""));
    const json& display = frame["display_before_render"];
    ASSERT_TRUE(display["active_drag_preview"].is_object()) << display.dump(2);
    const json& activeTransform = display["active_drag_preview"]["document_from_cached_document"];

    for (const json& tile : display["tiles"]) {
      if (!tile.value("is_drag_target", false)) {
        continue;
      }

      if (!tile["document_from_cached_document"].value("is_identity", true)) {
        sawRecapturedDragTargetTile = true;
      }
      ExpectNearTransformJson("effective drag-target tile transform",
                              tile["effective_document_from_cached_document"], activeTransform);
    }
  }

  EXPECT_TRUE(sawRecapturedDragTargetTile) << scale.body.dump(2);
}

TEST(EditorControlSessionTest, TransformSelectorRotatesThroughHandleAndExposesAffinePreview) {
  constexpr std::string_view kScene = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 80" width="80" height="80">
  <rect width="80" height="80" fill="white"/>
  <rect id="target" x="20" y="20" width="20" height="20" fill="blue"/>
</svg>
)svg";

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 80},
                                                                {"canvas_height", 80},
                                                                {"render_after_load", true}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult rotate =
      session.handleToolCall("transform_selector", json{{"selector", "#target"},
                                                        {"mode", "rotate"},
                                                        {"corner", "top_right"},
                                                        {"delta_x", 0.0},
                                                        {"delta_y", 48.0},
                                                        {"frames", 2},
                                                        {"release", false},
                                                        {"include_final_frame", true}});
  ASSERT_TRUE(rotate.body.value("ok", false)) << rotate.body.dump(2);
  EXPECT_EQ(rotate.body.value("gesture_kind", ""), "rotate");
  EXPECT_EQ(rotate.body.value("corner", ""), "top_right");

  const json& lastFrame = rotate.body["frames"].back();
  ASSERT_TRUE(lastFrame["active_gesture_preview"].is_object()) << lastFrame.dump(2);
  EXPECT_EQ(lastFrame["active_gesture_preview"].value("kind", ""), "rotate");
  const json& activePreview = lastFrame["display_before_render"]["active_drag_preview"];
  ASSERT_TRUE(activePreview.is_object()) << lastFrame.dump(2);
  ASSERT_TRUE(activePreview["document_from_cached_document"].is_object()) << activePreview.dump(2);
  EXPECT_FALSE(activePreview["document_from_cached_document"].value("is_translation", true));

  const Vector2d center =
      TransformJsonPoint(activePreview["document_from_cached_document"], Vector2d(30.0, 30.0));
  const Vector2d topRight =
      TransformJsonPoint(activePreview["document_from_cached_document"], Vector2d(40.0, 20.0));
  EXPECT_NEAR(center.x, 30.0, 1e-6);
  EXPECT_NEAR(center.y, 30.0, 1e-6);
  EXPECT_NEAR(topRight.x, 40.0, 1e-6);
  EXPECT_NEAR(topRight.y, 40.0, 1e-6);

  ASSERT_TRUE(lastFrame["stages"].is_array()) << lastFrame.dump(2);
  ASSERT_FALSE(lastFrame["stages"].empty()) << lastFrame.dump(2);
  const json& finalBitmap = lastFrame["stages"].back()["bitmap"];
  ASSERT_TRUE(finalBitmap["dimensions"].is_object()) << finalBitmap.dump(2);
  EXPECT_GT(finalBitmap["dimensions"].value("x", 0), 0) << finalBitmap.dump(2);
  EXPECT_GT(finalBitmap["dimensions"].value("y", 0), 0) << finalBitmap.dump(2);
  EXPECT_TRUE(finalBitmap.value("png_attached", false)) << finalBitmap.dump(2);
}

TEST(EditorControlSessionTest, HeadlessTileCompositionPreservesAffinePlacementAndAlpha) {
  const auto makeBitmap = [](Vector2i dimensions, std::size_t rowBytes,
                             std::initializer_list<std::array<std::uint8_t, 4>> pixels) {
    svg::RendererBitmap bitmap;
    bitmap.dimensions = dimensions;
    bitmap.rowBytes = rowBytes;
    bitmap.alphaType = svg::AlphaType::Unpremultiplied;
    bitmap.pixels.resize(static_cast<std::size_t>(dimensions.y) * rowBytes, 0xa5u);
    auto pixel = pixels.begin();
    for (int y = 0; y < dimensions.y; ++y) {
      for (int x = 0; x < dimensions.x; ++x, ++pixel) {
        const std::size_t offset =
            static_cast<std::size_t>(y) * rowBytes + static_cast<std::size_t>(x) * 4u;
        std::copy(pixel->begin(), pixel->end(), bitmap.pixels.begin() + offset);
      }
    }
    return bitmap;
  };

  const svg::RendererBitmap rotatedBitmap =
      makeBitmap(Vector2i(2, 3), 12u,
                 {std::array<std::uint8_t, 4>{255u, 0u, 0u, 255u},
                  std::array<std::uint8_t, 4>{0u, 0u, 255u, 128u},
                  std::array<std::uint8_t, 4>{255u, 255u, 0u, 255u},
                  std::array<std::uint8_t, 4>{0u, 255u, 255u, 192u},
                  std::array<std::uint8_t, 4>{255u, 0u, 255u, 64u},
                  std::array<std::uint8_t, 4>{0u, 0u, 0u, 255u}});
  const svg::RendererBitmap overlappingBitmap =
      makeBitmap(Vector2i(2, 2), 8u,
                 {std::array<std::uint8_t, 4>{255u, 128u, 0u, 128u},
                  std::array<std::uint8_t, 4>{64u, 0u, 128u, 255u},
                  std::array<std::uint8_t, 4>{0u, 255u, 0u, 96u},
                  std::array<std::uint8_t, 4>{255u, 255u, 255u, 192u}});

  Transform2d documentFromRotatedTexture(Transform2d::uninitialized);
  documentFromRotatedTexture.data[0] = 0.0;
  documentFromRotatedTexture.data[1] = 1.0;
  documentFromRotatedTexture.data[2] = -1.0;
  documentFromRotatedTexture.data[3] = 0.0;
  documentFromRotatedTexture.data[4] = 3.0;
  documentFromRotatedTexture.data[5] = 0.0;

  RenderResult::CompositedPreview preview;
  preview.tiles = {
      RenderResult::CompositedTile{
          .id = "rotated",
          .generation = 1u,
          .bitmap = rotatedBitmap,
          .bitmapDimsPx = rotatedBitmap.dimensions,
          .rasterCanvasSize = Vector2i(8, 8),
          .canvasOffsetDoc = Vector2d(1.0, 1.0),
          .bitmapDimsDoc = Vector2d(2.0, 3.0),
          .documentFromCachedDocument = documentFromRotatedTexture,
      },
      RenderResult::CompositedTile{
          .id = "overlap",
          .generation = 1u,
          .bitmap = overlappingBitmap,
          .bitmapDimsPx = overlappingBitmap.dimensions,
          .rasterCanvasSize = Vector2i(8, 8),
          .canvasOffsetDoc = Vector2d(0.0, 2.0),
          .bitmapDimsDoc = Vector2d(2.0, 2.0),
      },
  };

  EditorControlSession::HeadlessTextureCache cache;
  cache.uploadComposited(preview);
  EditorControlSession::DisplayFrameSnapshot display{
      .path = "tiles",
      .hasCachedTiles = true,
      .tiles = cache.tiles(),
  };
  const std::optional<svg::RendererBitmap> actual =
      cache.composeDisplayFrame(display, Box2d::FromXYWH(0.0, 0.0, 8.0, 8.0), Vector2i(8, 8));
  ASSERT_TRUE(actual.has_value());

  svg::Renderer reference;
  reference.beginFrame(svg::RenderViewport{
      .size = Vector2d(8.0, 8.0),
      .devicePixelRatio = 1.0,
  });
  Transform2d outputFromRotatedTexture(Transform2d::uninitialized);
  outputFromRotatedTexture.data[0] = 0.0;
  outputFromRotatedTexture.data[1] = 1.0;
  outputFromRotatedTexture.data[2] = -1.0;
  outputFromRotatedTexture.data[3] = 0.0;
  outputFromRotatedTexture.data[4] = 2.0;
  outputFromRotatedTexture.data[5] = 1.0;
  reference.setTransform(outputFromRotatedTexture);
  reference.drawBitmap(rotatedBitmap, svg::ImageParams{
                                          .targetRect = Box2d::FromXYWH(0.0, 0.0, 2.0, 3.0),
                                      });
  reference.setTransform(Transform2d::Translate(0.0, 2.0));
  reference.drawBitmap(overlappingBitmap, svg::ImageParams{
                                              .targetRect = Box2d::FromXYWH(0.0, 0.0, 2.0, 2.0),
                                          });
  reference.endFrame();
  const svg::RendererBitmap expected = reference.takeSnapshot();

  tests::CompareBitmapToBitmap(*actual, expected, "headless_affine_tile_composition",
                               tests::PixelmatchIdentityParams());
}

TEST(EditorControlSessionTest, SplashOThenRDragKeepsStableSplitLayerPaintOrder) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  EditorControlSession session;
  ASSERT_TRUE(session
                  .handleToolCall("load_svg", json{{"svg_source", splashFile.contents},
                                                   {"canvas_width", 892},
                                                   {"canvas_height", 512},
                                                   {"render_after_load", true}})
                  .body.value("ok", false));

  ToolCallResult oDrag =
      session.handleToolCall("drag_selector", json{{"selector", "#Donner path.cls-82"},
                                                   {"delta_x", 8.0},
                                                   {"frames", 4},
                                                   {"include_final_frame", false}});
  ASSERT_TRUE(oDrag.body.value("ok", false));

  ToolCallResult rDrag =
      session.handleToolCall("drag_selector", json{{"selector", "#Donner path.cls-86"},
                                                   {"delta_x", 8.0},
                                                   {"frames", 4},
                                                   {"include_final_frame", false}});
  ASSERT_TRUE(rDrag.body.value("ok", false));

  const std::vector<std::string> expectedODragOrder = {
      "segment:638",
      "layer:9223372036854776446",
      "segment:2740189135502",
      "layer:9223372036854776462*",
      "segment:2808908612254",
      "layer:9223372036854776478",
      "layer:9223372036854776483",
      "segment:2899102925606",
      "layer:9223372036854776614",
      "layer:9223372036854776616",
      "layer:9223372036854776621",
      "segment:3491808412477",
      "layer:9223372036854776637",
      "segment:3560527888384",
  };
  const std::vector<std::string> expectedRDragOrder = {
      "segment:638",
      "layer:9223372036854776446",
      "segment:2740189135502",
      "layer:9223372036854776462",
      "segment:2808908612246",
      "layer:9223372036854776470*",
      "segment:2843268350622",
      "layer:9223372036854776478",
      "layer:9223372036854776483",
      "segment:2899102925606",
      "layer:9223372036854776614",
      "layer:9223372036854776616",
      "layer:9223372036854776621",
      "segment:3491808412477",
      "layer:9223372036854776637",
      "segment:3560527888384",
  };

  ExpectEveryStageHasTileOrder("O drag worker", oDrag, "composited_preview",
                               /*includeRelease=*/true, /*includeEmptySignatures=*/false,
                               expectedODragOrder);
  ExpectEveryStageHasTileOrder("R drag after O drag worker", rDrag, "composited_preview",
                               /*includeRelease=*/true, /*includeEmptySignatures=*/false,
                               expectedRDragOrder);
  ExpectEveryStageHasTileOrder("O drag displayed", oDrag, "display_preview",
                               /*includeRelease=*/false, /*includeEmptySignatures=*/true,
                               expectedODragOrder);
  ExpectEveryStageHasTileOrder("R drag after O drag displayed", rDrag, "display_preview",
                               /*includeRelease=*/false, /*includeEmptySignatures=*/true,
                               expectedRDragOrder);
  ExpectBeforeRenderDisplayHandoff("O drag before render", oDrag, expectedODragOrder);
  ExpectBeforeRenderDisplayHandoff("R drag after O drag before render", rDrag, expectedRDragOrder);
}

TEST(EditorControlSessionTest, RecordsAndReplaysRnrFromSelectorDrag) {
  const std::filesystem::path tempDir = TestTempDir();
  const std::filesystem::path svgPath = tempDir / "donner_editor_control_rnr_roundtrip.svg";
  const std::filesystem::path rnrPath = tempDir / "donner_editor_control_rnr_roundtrip.rnr";
  {
    std::ofstream svg(svgPath, std::ios::binary);
    ASSERT_TRUE(svg.is_open());
    svg << kFilteredScene;
  }

  EditorControlSession session;
  ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kFilteredScene)},
                                              {"source_path", svgPath.string()},
                                              {"canvas_width", 120},
                                              {"canvas_height", 80},
                                              {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false));

  ToolCallResult start = session.handleToolCall(
      "start_rnr_recording",
      json{{"output_path", rnrPath.string()}, {"svg_path", svgPath.string()}});
  ASSERT_TRUE(start.body.value("ok", false));

  ToolCallResult drag =
      session.handleToolCall("drag_selector", json{{"selector", "#target"},
                                                   {"delta_x", 12.0},
                                                   {"delta_y", 3.0},
                                                   {"frames", 2},
                                                   {"include_final_frame", false}});
  ASSERT_TRUE(drag.body.value("ok", false));

  ToolCallResult stop = session.handleToolCall("stop_rnr_recording", json::object());
  ASSERT_TRUE(stop.body.value("ok", false));
  EXPECT_EQ(stop.body.value("frame_count", 0), 4);

  std::optional<repro::ReproFile> recorded = repro::ReadReproFile(rnrPath);
  ASSERT_TRUE(recorded.has_value());
  EXPECT_EQ(recorded->metadata.svgBasename, svgPath.filename().string());
  EXPECT_TRUE(recorded->metadata.svgContentHash.starts_with("fnv1a64:"));
  ASSERT_TRUE(recorded->metadata.svgSource.has_value());
  EXPECT_EQ(*recorded->metadata.svgSource, kFilteredScene);
  ASSERT_EQ(recorded->frames.size(), 4u);
  ASSERT_EQ(recorded->frames.front().events.size(), 1u);
  EXPECT_EQ(recorded->frames.front().events.front().kind, repro::ReproEvent::Kind::MouseDown);
  ASSERT_EQ(recorded->frames.back().events.size(), 1u);
  EXPECT_EQ(recorded->frames.back().events.front().kind, repro::ReproEvent::Kind::MouseUp);

  const std::filesystem::path idleRnrPath =
      tempDir / "donner_editor_control_rnr_roundtrip_with_idle.rnr";
  repro::ReproFile recordedWithIdle = *recorded;
  ASSERT_FALSE(recordedWithIdle.frames.empty());
  repro::ReproFrame idleFrame = recordedWithIdle.frames.front();
  idleFrame.index = 1000;
  idleFrame.mouseButtonMask = 0;
  idleFrame.events.clear();
  recordedWithIdle.frames.insert(recordedWithIdle.frames.begin(), 2, idleFrame);
  ASSERT_TRUE(repro::WriteReproFile(idleRnrPath, recordedWithIdle));
  std::error_code removeError;
  std::filesystem::remove(svgPath, removeError);

  ToolCallResult replay =
      session.handleToolCall("replay_rnr", json{{"rnr_path", idleRnrPath.string()},
                                                {"include_frame_results", true},
                                                {"include_display_diff", true},
                                                {"max_frame_results", 10},
                                                {"include_final_frame", false}});
  ASSERT_TRUE(replay.body.value("ok", false));
  EXPECT_TRUE(replay.body.value("embedded_svg_source", false));
  EXPECT_EQ(replay.body.value("mouse_up_count", 0), 1);
  EXPECT_EQ(replay.body.value("processed_frame_count", 0), 4);
  EXPECT_EQ(replay.body.value("skipped_idle_frame_count", 0), 2);
  EXPECT_GT(replay.body.value("rendered_frame_count", 0), 0);
  ASSERT_TRUE(replay.body["final_selection"].is_object());
  EXPECT_EQ(replay.body["final_selection"].value("id", ""), "target");
  ASSERT_FALSE(replay.body["frames"].empty());
  EXPECT_TRUE(replay.body["frames"].front().contains("display_before_render"));
  EXPECT_TRUE(replay.body["frames"].front().contains("display_before_render_diff_from_final"));
  ASSERT_TRUE(recorded->frames.front().mouseDocX.has_value());
  ASSERT_TRUE(recorded->frames.front().mouseDocY.has_value());
  const Vector2d initialPointer(*recorded->frames.front().mouseDocX,
                                *recorded->frames.front().mouseDocY);
  bool sawActiveTileDisplay = false;
  bool sawFirstMove = false;
  bool sawFinalMove = false;
  for (const json& frame : replay.body["frames"]) {
    const json& beforeRender = frame["display_before_render"];
    if (beforeRender.value("path", "") == "tiles" &&
        beforeRender.value("has_active_drag_preview", false)) {
      sawActiveTileDisplay = true;
      const json& diff = frame["display_before_render_diff_from_final"];
      ASSERT_TRUE(diff.value("available", false));
      for (const json& tile : beforeRender["tiles"]) {
        if (!tile.value("is_drag_target", false)) {
          continue;
        }
        const Vector2d cachedCenter(tile["canvas_offset_doc"].value("x", 0.0) +
                                        tile["bitmap_dims_doc"].value("x", 0.0) * 0.5,
                                    tile["canvas_offset_doc"].value("y", 0.0) +
                                        tile["bitmap_dims_doc"].value("y", 0.0) * 0.5);
        const Vector2d paintedCenter =
            TransformJsonPoint(tile["effective_document_from_cached_document"], cachedCenter);
        const Vector2d pointer(frame["mouse_doc"].value("x", 0.0),
                               frame["mouse_doc"].value("y", 0.0));
        const Vector2d expectedCenter = Vector2d(30.0, 35.0) + pointer - initialPointer;
        EXPECT_NEAR(paintedCenter.x, expectedCenter.x, 1e-6) << beforeRender.dump(2);
        EXPECT_NEAR(paintedCenter.y, expectedCenter.y, 1e-6) << beforeRender.dump(2);
        sawFirstMove |= expectedCenter == Vector2d(36.0, 36.5);
        sawFinalMove |= expectedCenter == Vector2d(42.0, 38.0);
      }
    }
    for (const json& stage : frame["stages"]) {
      if (stage["composited_preview"].is_null()) {
        continue;
      }
      for (const json& tile : stage["composited_preview"]["tiles"]) {
        EXPECT_TRUE(tile["bitmap"].contains("content_hash"));
      }
    }
  }
  EXPECT_TRUE(sawActiveTileDisplay);
  EXPECT_TRUE(sawFirstMove);
  EXPECT_TRUE(sawFinalMove);
}

TEST(EditorControlSessionTest, RecordsInMemoryRnrWithEmbeddedSource) {
  const std::filesystem::path tempDir = TestTempDir();
  const std::filesystem::path rnrPath = tempDir / "donner_editor_control_rnr_memory.rnr";

  EditorControlSession session;
  ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kFilteredScene)},
                                              {"canvas_width", 120},
                                              {"canvas_height", 80},
                                              {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false));

  ToolCallResult start =
      session.handleToolCall("start_rnr_recording", json{{"output_path", rnrPath.string()}});
  ASSERT_TRUE(start.body.value("ok", false)) << start.body.dump(2);
  EXPECT_EQ(start.body.value("svg_path", ""), "embedded.svg");
  EXPECT_TRUE(start.body.value("embedded_svg_source", false));

  ToolCallResult stop = session.handleToolCall("stop_rnr_recording", json::object());
  ASSERT_TRUE(stop.body.value("ok", false));

  std::optional<repro::ReproFile> recorded = repro::ReadReproFile(rnrPath);
  ASSERT_TRUE(recorded.has_value());
  EXPECT_EQ(recorded->metadata.svgPath, "embedded.svg");
  EXPECT_EQ(recorded->metadata.svgBasename, "embedded.svg");
  EXPECT_TRUE(recorded->metadata.svgContentHash.starts_with("fnv1a64:"));
  ASSERT_TRUE(recorded->metadata.svgSource.has_value());
  EXPECT_EQ(*recorded->metadata.svgSource, kFilteredScene);

  ToolCallResult replay = session.handleToolCall(
      "replay_rnr", json{{"rnr_path", rnrPath.string()}, {"include_frame_results", false}});
  ASSERT_TRUE(replay.body.value("ok", false)) << replay.body.dump(2);
  EXPECT_TRUE(replay.body.value("embedded_svg_source", false));

  std::error_code removeError;
  std::filesystem::remove(rnrPath, removeError);
}

TEST(EditorControlSessionTest, PointerGestureSelectsAndEditsPointerEventsNoneText) {
  constexpr std::string_view scene = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 80">
      <rect id="background" width="120" height="80" fill="#ccc"/>
      <g pointer-events="none">
        <text id="label" x="10" y="40" font-family="sans-serif" font-size="24">Hello</text>
      </g>
    </svg>)svg";
  for (const std::string tool : {"select", "text"}) {
    SCOPED_TRACE(tool);
    EditorControlSession session;
    const auto load = session.handleToolCall("load_svg", json{{"svg_source", scene},
                                                              {"canvas_width", 120},
                                                              {"canvas_height", 80},
                                                              {"render_after_load", false}});
    ASSERT_THAT(load.body.value("ok", false), testing::IsTrue()) << load.body.dump(2);
    const auto activated = session.handleToolCall("set_active_tool", json{{"tool", tool}});
    ASSERT_THAT(activated.body.value("ok", false), testing::IsTrue()) << activated.body.dump(2);
    const auto gesture =
        session.handleToolCall("pointer_gesture", json{{"start_x", 18.0}, {"start_y", 34.0}});
    ASSERT_THAT(gesture.body.value("ok", false), testing::IsTrue()) << gesture.body.dump(2);
    ASSERT_THAT(gesture.body["selection"].is_object(), testing::IsTrue()) << gesture.body.dump(2);
    EXPECT_THAT(gesture.body["selection"].value("id", ""), testing::Eq("label"));
    EXPECT_THAT(gesture.body.value("text_editing", false), testing::Eq(tool == "text"));
  }
}

constexpr std::string_view kShapesScene =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="260" height="180" viewBox="0 0 260 180">
  <rect id="bg" width="260" height="180" fill="#f7f8fa"/>
  <circle id="c" cx="130" cy="35" r="25" fill="#f0b429"/>
  <rect id="r" x="10" y="10" width="70" height="50" fill="#2f6fed"/>
</svg>)svg";

void LoadShapesScene(EditorControlSession& session) {
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kShapesScene)},
                                              {"canvas_width", 260},
                                              {"canvas_height", 180},
                                              {"render_after_load", false}});
  ASSERT_THAT(load.body.value("ok", false), testing::IsTrue()) << load.body.dump(2);
}

json SelectBySelector(EditorControlSession& session, std::string_view selector) {
  const ToolCallResult select = session.handleToolCall(
      "select_by_selector", json{{"selector", std::string(selector)}, {"render", false}});
  EXPECT_THAT(select.body.value("ok", false), testing::IsTrue()) << select.body.dump(2);
  return select.body["selection"];
}

TEST(EditorControlSessionTest, SelectBySelectorMatchesTheDocumentRootFirst) {
  EditorControlSession session;
  LoadShapesScene(session);

  EXPECT_THAT(SelectBySelector(session, ":root").value("tag", ""), testing::Eq("svg"));
  EXPECT_THAT(SelectBySelector(session, "svg").value("tag", ""), testing::Eq("svg"));
  EXPECT_THAT(SelectBySelector(session, "rect").value("id", ""), testing::Eq("bg"));
  EXPECT_THAT(SelectBySelector(session, "#c").value("id", ""), testing::Eq("c"));
}

// INVARIANT: A press in the selected circle's bounds can re-drag it before a background hit.
TEST(EditorControlSessionTest, PointerGesturePressInsideSelectedBoundsKeepsSelection) {
  EditorControlSession session;
  LoadShapesScene(session);
  ASSERT_THAT(SelectBySelector(session, "#c").value("id", ""), testing::Eq("c"));

  const ToolCallResult gesture =
      session.handleToolCall("pointer_gesture", json{{"start_x", 110.0}, {"start_y", 15.0}});

  ASSERT_THAT(gesture.body.value("ok", false), testing::IsTrue()) << gesture.body.dump(2);
  EXPECT_THAT(gesture.body["selection"].value("id", ""), testing::Eq("c")) << gesture.body.dump(2);
}

// INVARIANT: The selected root's canvas-wide bounds must not intercept a click on a shape.
TEST(EditorControlSessionTest, ClickOnShapeWhileRootIsSelectedSelectsTheShape) {
  EditorControlSession session;
  LoadShapesScene(session);
  ASSERT_THAT(SelectBySelector(session, ":root").value("tag", ""), testing::Eq("svg"));

  const ToolCallResult gesture =
      session.handleToolCall("pointer_gesture", json{{"start_x", 130.0}, {"start_y", 35.0}});

  ASSERT_THAT(gesture.body.value("ok", false), testing::IsTrue()) << gesture.body.dump(2);
  EXPECT_THAT(gesture.body["selection"].value("id", ""), testing::Eq("c")) << gesture.body.dump(2);
}

TEST(EditorControlSessionTest, RecordsTextToolPointerGestureWithIdleTail) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 80">
  <text id="label" x="10" y="40" font-family="sans-serif" font-size="24">Hello</text>
</svg>)svg";
  const std::filesystem::path rnrPath = TestScratchDir() / "text_pointer_gesture.rnr";

  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                              {"canvas_width", 120},
                                              {"canvas_height", 80},
                                              {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  const ToolCallResult start = session.handleToolCall(
      "start_rnr_recording", json{{"output_path", rnrPath.string()}, {"frame_delta_ms", 600.0}});
  ASSERT_TRUE(start.body.value("ok", false)) << start.body.dump(2);

  const ToolCallResult setTool = session.handleToolCall("set_active_tool", json{{"tool", "text"}});
  ASSERT_TRUE(setTool.body.value("ok", false)) << setTool.body.dump(2);

  const ToolCallResult gesture = session.handleToolCall(
      "pointer_gesture", json{{"start_x", 18.0}, {"start_y", 34.0}, {"idle_frames", 1}});
  ASSERT_TRUE(gesture.body.value("ok", false)) << gesture.body.dump(2);
  EXPECT_EQ(gesture.body.value("active_tool", ""), "text");
  EXPECT_TRUE(gesture.body.value("text_editing", false));
  EXPECT_EQ(gesture.body.value("idle_frames", 0), 1);

  const ToolCallResult stop = session.handleToolCall("stop_rnr_recording", json::object());
  ASSERT_TRUE(stop.body.value("ok", false)) << stop.body.dump(2);

  const std::optional<repro::ReproFile> recorded = repro::ReadReproFile(rnrPath);
  ASSERT_TRUE(recorded.has_value());
  ASSERT_EQ(recorded->frames.size(), 4u);
  ASSERT_THAT(recorded->frames.front().actions, testing::SizeIs(1u));
  EXPECT_EQ(recorded->frames.front().actions.front().tool, "text");
  EXPECT_THAT(recorded->frames[1].events,
              testing::ElementsAre(
                  testing::Field(&repro::ReproEvent::kind, repro::ReproEvent::Kind::MouseDown)));
  EXPECT_THAT(recorded->frames[2].events,
              testing::ElementsAre(
                  testing::Field(&repro::ReproEvent::kind, repro::ReproEvent::Kind::MouseUp)));
  EXPECT_TRUE(recorded->frames[3].events.empty());

  const ToolCallResult reload = session.handleToolCall(
      "load_svg", json{{"svg_source", R"(<svg xmlns="http://www.w3.org/2000/svg"/>)"},
                       {"render_after_load", false}});
  ASSERT_TRUE(reload.body.value("ok", false)) << reload.body.dump(2);
  ASSERT_TRUE(
      session.handleToolCall("set_active_tool", json{{"tool", "text"}}).body.value("ok", false));
  const ToolCallResult emptyClick =
      session.handleToolCall("pointer_gesture", json{{"start_x", 100.0}, {"start_y", 70.0}});
  ASSERT_TRUE(emptyClick.body.value("ok", false)) << emptyClick.body.dump(2);
  EXPECT_FALSE(emptyClick.body.value("text_editing", true));
}

TEST(EditorControlSessionTest, RecordsAndReplaysPenPathPaintActions) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 80" width="80" height="80">
</svg>)svg";
  const std::filesystem::path tempDir = TestScratchDir();
  const std::filesystem::path rnrPath = tempDir / "donner_editor_control_pen_paint.rnr";

  EditorControlSession session;
  ToolCallResult load = session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                                {"canvas_width", 80},
                                                                {"canvas_height", 80},
                                                                {"render_after_load", false}});
  ASSERT_TRUE(load.body.value("ok", false)) << load.body.dump(2);

  ToolCallResult start =
      session.handleToolCall("start_rnr_recording", json{{"output_path", rnrPath.string()}});
  ASSERT_TRUE(start.body.value("ok", false)) << start.body.dump(2);

  ToolCallResult tool = session.handleToolCall("set_active_tool", json{{"tool", "pen"}});
  ASSERT_TRUE(tool.body.value("ok", false)) << tool.body.dump(2);

  ToolCallResult fill = session.handleToolCall(
      "set_style_property",
      json{{"property", "fill"}, {"value", "#ff0000"}, {"render_after_set", false}});
  ASSERT_TRUE(fill.body.value("ok", false)) << fill.body.dump(2);
  EXPECT_FALSE(fill.body.value("queued_selection_mutation", true));

  ToolCallResult pen =
      session.handleToolCall("pen_path", json{{"points", json::array({
                                                             json{{"x", 10.0}, {"y", 10.0}},
                                                             json{{"x", 70.0}, {"y", 10.0}},
                                                             json{{"x", 40.0}, {"y", 70.0}},
                                                         })},
                                              {"close", true},
                                              {"include_final_frame", true}});
  ASSERT_TRUE(pen.body.value("ok", false)) << pen.body.dump(2);
  ASSERT_TRUE(pen.body["selection"].is_object()) << pen.body.dump(2);

  ToolCallResult stop = session.handleToolCall("stop_rnr_recording", json::object());
  ASSERT_TRUE(stop.body.value("ok", false)) << stop.body.dump(2);
  EXPECT_GT(stop.body.value("frame_count", 0), 0);

  std::optional<repro::ReproFile> recorded = repro::ReadReproFile(rnrPath);
  ASSERT_TRUE(recorded.has_value());
  bool sawPenToolAction = false;
  bool sawFillAction = false;
  for (const repro::ReproFrame& frame : recorded->frames) {
    for (const repro::ReproAction& action : frame.actions) {
      if (action.kind == repro::ReproAction::Kind::SetActiveTool && action.tool == "pen") {
        sawPenToolAction = true;
      }
      if (action.kind == repro::ReproAction::Kind::SetStyleProperty &&
          action.propertyName == "fill" && action.propertyValue == "#ff0000") {
        sawFillAction = true;
      }
    }
  }
  EXPECT_TRUE(sawPenToolAction);
  EXPECT_TRUE(sawFillAction);

  EditorControlSession replaySession;
  ToolCallResult replay =
      replaySession.handleToolCall("replay_rnr", json{{"rnr_path", rnrPath.string()},
                                                      {"render_each_frame", false},
                                                      {"include_frame_results", false}});
  ASSERT_TRUE(replay.body.value("ok", false)) << replay.body.dump(2);

  ToolCallResult source = replaySession.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(source.body.value("ok", false)) << source.body.dump(2);
  const std::string text = source.body.value("text", "");
  EXPECT_NE(text.find("<path"), std::string::npos) << text;
  EXPECT_NE(text.find("fill: #ff0000"), std::string::npos) << text;
  EXPECT_NE(text.find(" Z"), std::string::npos) << text;

  std::error_code removeError;
  std::filesystem::remove(rnrPath, removeError);
}

TEST(EditorControlSessionTest, ChangingFillOnNewPenPathUpdatesSettledFrame) {
  constexpr std::string_view kScene =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 80" width="80" height="80">
</svg>)svg";

  EditorControlSession session;
  ASSERT_TRUE(session
                  .handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                                   {"canvas_width", 80},
                                                   {"canvas_height", 80},
                                                   {"render_after_load", false}})
                  .body.value("ok", false));

  ASSERT_TRUE(
      session.handleToolCall("set_active_tool", json{{"tool", "pen"}}).body.value("ok", false));
  ASSERT_TRUE(session
                  .handleToolCall(
                      "set_style_property",
                      json{{"property", "fill"}, {"value", "none"}, {"render_after_set", false}})
                  .body.value("ok", false));
  ASSERT_TRUE(session
                  .handleToolCall(
                      "set_style_property",
                      json{{"property", "stroke"}, {"value", "none"}, {"render_after_set", false}})
                  .body.value("ok", false));

  ToolCallResult pen =
      session.handleToolCall("pen_path", json{{"points", json::array({
                                                             json{{"x", 10.0}, {"y", 10.0}},
                                                             json{{"x", 70.0}, {"y", 10.0}},
                                                             json{{"x", 40.0}, {"y", 70.0}},
                                                         })},
                                              {"close", true},
                                              {"include_final_frame", true}});
  ASSERT_TRUE(pen.body.value("ok", false)) << pen.body.dump(2);
  ASSERT_TRUE(pen.body["render_stages"].is_array()) << pen.body.dump(2);
  const json& beforeBitmap = pen.body["render_stages"].back()["bitmap"];
  ASSERT_TRUE(beforeBitmap["alpha"].is_object()) << beforeBitmap.dump(2);
  EXPECT_EQ(beforeBitmap["alpha"]["center_sample"]["a"], 0) << beforeBitmap.dump(2);

  ToolCallResult fill = session.handleToolCall(
      "set_style_property",
      json{{"property", "fill"}, {"value", "#ff0000"}, {"include_final_frame", true}});
  ASSERT_TRUE(fill.body.value("ok", false)) << fill.body.dump(2);
  ASSERT_TRUE(fill.body["render_stages"].is_array()) << fill.body.dump(2);
  const json& afterBitmap = fill.body["render_stages"].back()["bitmap"];
  ASSERT_TRUE(afterBitmap["alpha"].is_object()) << afterBitmap.dump(2);
  const json& center = afterBitmap["alpha"]["center_sample"];
  EXPECT_GT(center.value("r", 0), 220) << afterBitmap.dump(2);
  EXPECT_LT(center.value("g", 255), 40) << afterBitmap.dump(2);
  EXPECT_LT(center.value("b", 255), 40) << afterBitmap.dump(2);
  EXPECT_GT(center.value("a", 0), 220) << afterBitmap.dump(2);

  ToolCallResult source = session.handleToolCall("get_svg_source", json::object());
  ASSERT_TRUE(source.body.value("ok", false)) << source.body.dump(2);
  EXPECT_NE(source.body.value("text", "").find("fill: #ff0000"), std::string::npos);
}

TEST(EditorControlSessionTest, RejectsPenPathPointAmplificationTransactionally) {
  EditorControlSession session;
  ASSERT_TRUE(session
                  .handleToolCall("load_svg",
                                  json{{"svg_source", "<svg xmlns='http://www.w3.org/2000/svg'/>"},
                                       {"render_after_load", false}})
                  .body.value("ok", false));
  const json sourceBefore = ReadSourceState(&session);

  json points = json::array();
  for (std::size_t i = 0; i <= kMaximumPenPathPoints; ++i) {
    points.push_back(json{{"x", static_cast<double>(i)}, {"y", 0.0}});
  }
  const ToolCallResult result = session.handleToolCall(
      "pen_path", json{{"points", std::move(points)}, {"render_after_path", false}});

  EXPECT_TRUE(result.isError) << result.body.dump(2);
  EXPECT_THAT(result.body.value("error", ""), ::testing::HasSubstr("maximum pen path point count"));
  EXPECT_EQ(ReadSourceState(&session), sourceBefore);
}

TEST(EditorControlSessionTest, BoundsCaptureItemsAndBytesBeforeEncoding) {
  ToolCallResult itemLimited;
  for (std::size_t i = 0; i < ToolCallResult::kMaximumCaptureItems; ++i) {
    json metadata;
    EXPECT_EQ(AttachPngBytes(&itemLimited, "image", std::array<uint8_t, 1>{0}, false, &metadata),
              static_cast<int>(i));
  }
  json itemMetadata;
  EXPECT_EQ(
      AttachPngBytes(&itemLimited, "overflow", std::array<uint8_t, 1>{0}, false, &itemMetadata),
      -1);
  EXPECT_TRUE(itemLimited.captureBudgetExceeded);
  EXPECT_EQ(itemLimited.images.size(), ToolCallResult::kMaximumCaptureItems);

  ToolCallResult byteLimited;
  const std::vector<uint8_t> oversizedPng(ToolCallResult::kMaximumCaptureSourceBytes + 1u, 0u);
  json byteMetadata;
  EXPECT_EQ(AttachPngBytes(&byteLimited, "oversized", oversizedPng, false, &byteMetadata), -1);
  EXPECT_TRUE(byteLimited.captureBudgetExceeded);
  EXPECT_TRUE(byteLimited.images.empty());
}

TEST(EditorControlSessionTest, RejectsExcessiveGlReplayTimeoutBeforeLaunchingHelper) {
  EditorControlSession session;
  const ToolCallResult result =
      session.handleToolCall("replay_rnr", json{{"rnr_path", "missing.rnr"},
                                                {"gl_readback", true},
                                                {"gl_timeout_ms", kMaximumGlReplayTimeoutMs + 1}});

  EXPECT_TRUE(result.isError);
  EXPECT_THAT(result.body.value("error", ""), ::testing::HasSubstr("timeout limit"));
}

TEST(EditorControlSessionTest, RejectsExcessiveReplayFrameResultsBeforeReadingFile) {
  EditorControlSession session;
  const ToolCallResult result = session.handleToolCall(
      "replay_rnr", json{{"rnr_path", "missing.rnr"},
                         {"max_frame_results", kMaximumRetainedReplayFrameResults + 1}});

  EXPECT_TRUE(result.isError);
  EXPECT_THAT(result.body.value("error", ""), ::testing::HasSubstr("response limit"));
}

TEST(EditorControlSessionTest, ReplayUsesBoundedFrameResultDefault) {
  const std::filesystem::path rnrPath = TestTempDir() / "mcp_replay_default_results.rnr";
  repro::ReproFile replay;
  replay.metadata.svgPath = "embedded.svg";
  replay.metadata.svgSource = "<svg xmlns='http://www.w3.org/2000/svg'/>";
  replay.metadata.windowWidth = 32;
  replay.metadata.windowHeight = 32;
  replay.metadata.displayScale = 1.0;
  replay.frames.push_back(repro::ReproFrame{});
  ASSERT_TRUE(repro::WriteReproFile(rnrPath, replay));

  for (const bool simulateShellLoop : {false, true}) {
    EditorControlSession session;
    const ToolCallResult result = session.handleToolCall(
        "replay_rnr", json{{"rnr_path", rnrPath.string()},
                           {"render_each_frame", false},
                           {"simulate_editor_shell_frame_loop", simulateShellLoop},
                           {"include_frame_results", false}});

    ASSERT_FALSE(result.isError) << result.body.dump(2);
    EXPECT_TRUE(result.body.value("ok", false)) << result.body.dump(2);
    EXPECT_TRUE(result.body.at("frames").empty());
    EXPECT_EQ(result.body.at("stored_frame_result_count"), 0);
  }
}

TEST(EditorControlSessionTest, BoundsGlReplayHelperOutputBeforeRetention) {
  std::string output(kMaximumGlReplayProcessOutputBytes - 1u, 'a');
  EXPECT_FALSE(AppendBoundedGlReplayProcessOutput(&output, "bc"));
  EXPECT_EQ(output.size(), kMaximumGlReplayProcessOutputBytes);
  EXPECT_EQ(output.back(), 'b');
}

TEST(EditorControlSessionTest, ClosesGlReplayOutputPipeAtRetentionLimit) {
  int pipeFds[2] = {-1, -1};
  ASSERT_EQ(::pipe(pipeFds), 0);
  ASSERT_NE(::fcntl(pipeFds[0], F_SETFL, O_NONBLOCK), -1);
  ASSERT_EQ(::write(pipeFds[1], "bc", 2), 2);

  std::string output(kMaximumGlReplayProcessOutputBytes - 1u, 'a');
  bool isOpen = true;
  bool outputLimitExceeded = false;
  ReadAvailableGlReplayProcessOutput(pipeFds[0], &output, &isOpen, &outputLimitExceeded);

  EXPECT_TRUE(outputLimitExceeded);
  EXPECT_FALSE(isOpen);
  EXPECT_EQ(output.size(), kMaximumGlReplayProcessOutputBytes);
  EXPECT_EQ(::fcntl(pipeFds[0], F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  ::close(pipeFds[1]);
}

TEST(EditorControlSessionTest, AppliesExecutionFrameBudgetToEveryMcpReplayMode) {
  const std::filesystem::path tempDir = TestTempDir();
  const std::filesystem::path rnrPath = tempDir / "mcp_replay_frame_budget.rnr";
  repro::ReproFile replay;
  replay.metadata.svgPath = "embedded.svg";
  replay.metadata.svgSource = "<svg xmlns='http://www.w3.org/2000/svg'/>";
  replay.metadata.windowWidth = 1024;
  replay.metadata.windowHeight = 1024;
  replay.metadata.displayScale = 1.0;
  for (std::size_t i = 0;
       i <= repro::ReplayExecutionResourceBudget::kMaximumPixelFrames / (1024u * 1024u); ++i) {
    repro::ReproFrame frame;
    frame.index = i;
    replay.frames.push_back(std::move(frame));
  }
  ASSERT_TRUE(repro::WriteReproFile(rnrPath, replay));

  for (const bool simulateShellLoop : {false, true}) {
    EditorControlSession session;
    const ToolCallResult result = session.handleToolCall(
        "replay_rnr", json{{"rnr_path", rnrPath.string()},
                           {"render_each_frame", false},
                           {"simulate_editor_shell_frame_loop", simulateShellLoop},
                           {"include_frame_results", false}});
    EXPECT_TRUE(result.isError) << result.body.dump(2);
    EXPECT_THAT(result.body.value("error", ""), ::testing::HasSubstr("execution frame budget"));
  }
}

TEST(EditorControlSessionTest, RecordingAdmissionRejectsUnreplayableDurationTransactionally) {
  EditorControlSession session;
  ASSERT_TRUE(session
                  .handleToolCall("load_svg",
                                  json{{"svg_source", "<svg xmlns='http://www.w3.org/2000/svg'/>"},
                                       {"render_after_load", false}})
                  .body.value("ok", false));
  ASSERT_TRUE(session
                  .handleToolCall("start_rnr_recording",
                                  json{{"frame_delta_ms", 5000.0}, {"write_file", false}})
                  .body.value("ok", false));
  ASSERT_TRUE(session
                  .handleToolCall("pointer_gesture",
                                  json{{"start_x", 0.0}, {"start_y", 0.0}, {"click_count", 2}})
                  .body.value("ok", false));
  const ToolCallResult stateBefore = session.handleToolCall("rnr_recording_state", json::object());
  ASSERT_EQ(stateBefore.body.value("frame_count", 0u), 4u);

  const ToolCallResult rejected = session.handleToolCall(
      "pointer_gesture", json{{"start_x", 0.0}, {"start_y", 0.0}, {"click_count", 2}});
  EXPECT_TRUE(rejected.isError);
  EXPECT_THAT(rejected.body.value("error", ""), ::testing::HasSubstr("recording frame budget"));
  const ToolCallResult stateAfter = session.handleToolCall("rnr_recording_state", json::object());
  EXPECT_EQ(stateAfter.body.value("frame_count", 0u), 4u);
}

TEST(EditorControlSessionTest, RecordingAdmissionEnforcesAggregatePixelFrames) {
  EditorControlSession session;
  ASSERT_TRUE(session
                  .handleToolCall("load_svg",
                                  json{{"svg_source", "<svg xmlns='http://www.w3.org/2000/svg'/>"},
                                       {"render_after_load", false}})
                  .body.value("ok", false));
  ASSERT_TRUE(session
                  .handleToolCall("start_rnr_recording", json{{"window_width", 8192},
                                                              {"window_height", 2048},
                                                              {"display_scale", 1.0},
                                                              {"frame_delta_ms", 1.0}})
                  .body.value("ok", false));
  const json doubleClick = {{"start_x", 0.0}, {"start_y", 0.0}, {"click_count", 2}};
  ASSERT_TRUE(session.handleToolCall("pointer_gesture", doubleClick).body.value("ok", false));
  ASSERT_TRUE(session.handleToolCall("pointer_gesture", doubleClick).body.value("ok", false));
  ASSERT_EQ(
      session.handleToolCall("rnr_recording_state", json::object()).body.value("frame_count", 0u),
      8u);

  const ToolCallResult rejected = session.handleToolCall("pointer_gesture", doubleClick);
  EXPECT_TRUE(rejected.isError);
  EXPECT_THAT(rejected.body.value("error", ""), ::testing::HasSubstr("recording frame budget"));
  EXPECT_EQ(
      session.handleToolCall("rnr_recording_state", json::object()).body.value("frame_count", 0u),
      8u);
}

constexpr std::string_view kGestureWritebackScene =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="300" viewBox="0 0 400 300">
  <rect id="bg" width="400" height="300" fill="#eeeeee"/>
  <g id="outer" transform="translate(40 30) rotate(10)">
    <rect id="inner-a" x="10" y="10" width="80" height="60" fill="#2f6fed"/>
  </g>
  <rect id="free" x="250" y="180" width="100" height="80" fill="#35a16b"/>
</svg>)svg";

std::string ElementStartTag(std::string_view source, std::string_view id) {
  const std::string idAttribute = "id=\"" + std::string(id) + "\"";
  const std::size_t idPos = source.find(idAttribute);
  if (idPos == std::string_view::npos) {
    return {};
  }
  const std::size_t start = source.rfind('<', idPos);
  const std::size_t end = source.find('>', idPos);
  if (start == std::string_view::npos || end == std::string_view::npos) {
    return {};
  }
  return std::string(source.substr(start, end - start + 1));
}

json ReadSourceText(EditorControlSession* session) {
  const ToolCallResult source = session->handleToolCall("get_svg_source", json::object());
  EXPECT_FALSE(source.isError) << source.body.dump(2);
  return source.body;
}

void LoadGestureWritebackScene(EditorControlSession* session) {
  const ToolCallResult load =
      session->handleToolCall("load_svg", json{{"svg_source", std::string(kGestureWritebackScene)},
                                               {"canvas_width", 800},
                                               {"canvas_height", 600},
                                               {"render_after_load", false}});
  ASSERT_FALSE(load.isError) << load.body.dump(2);
}

// INVARIANT: The gesture publishes its writeback once, before the first source read.
void ExpectFirstReadReflectsGesture(EditorControlSession* session, const json& sourceBefore,
                                    std::string_view elementId) {
  const json afterGesture = ReadSourceText(session);
  EXPECT_THAT(ElementStartTag(afterGesture.value("text", ""), elementId),
              ::testing::HasSubstr("transform=\""))
      << afterGesture.dump(2);
  EXPECT_EQ(afterGesture["source"].value("source_revision", 0u),
            sourceBefore.value("source_revision", 0u) + 1u)
      << afterGesture.dump(2);
  EXPECT_FALSE(afterGesture["source"].value("preview_stale", true)) << afterGesture.dump(2);

  const ToolCallResult render =
      session->handleToolCall("render_frame", json{{"include_final_frame", false}});
  ASSERT_FALSE(render.isError) << render.body.dump(2);
  EXPECT_EQ(render.body["source"], afterGesture["source"]);
  EXPECT_EQ(ReadSourceText(session)["source"], afterGesture["source"]);
}

TEST(EditorControlSessionTest, GetSvgSourceReflectsCompletedDrag) {
  EditorControlSession session;
  ASSERT_NO_FATAL_FAILURE(LoadGestureWritebackScene(&session));
  const json sourceBefore = ReadSourceState(&session);

  const ToolCallResult drag =
      session.handleToolCall("drag_selector", json{{"selector", "#inner-a"},
                                                   {"delta_x", 23.5},
                                                   {"delta_y", 11.25},
                                                   {"frames", 6},
                                                   {"selection_mode", "hit_test"}});
  ASSERT_FALSE(drag.isError) << drag.body.dump(2);
  ExpectFirstReadReflectsGesture(&session, sourceBefore, "inner-a");
}

TEST(EditorControlSessionTest, GetSvgSourceReflectsCompletedTransformHandleDrag) {
  EditorControlSession session;
  ASSERT_NO_FATAL_FAILURE(LoadGestureWritebackScene(&session));
  const ToolCallResult select =
      session.handleToolCall("select_by_selector", json{{"selector", "#free"}, {"render", false}});
  ASSERT_FALSE(select.isError) << select.body.dump(2);
  const json sourceBefore = ReadSourceState(&session);

  const ToolCallResult scale =
      session.handleToolCall("transform_selector", json{{"selector", "#free"},
                                                        {"mode", "scale"},
                                                        {"corner", "bottom_right"},
                                                        {"delta_x", 20.0},
                                                        {"delta_y", 10.0},
                                                        {"frames", 2}});
  ASSERT_FALSE(scale.isError) << scale.body.dump(2);
  ExpectFirstReadReflectsGesture(&session, sourceBefore, "free");
}

TEST(EditorControlSessionTest, SessionStateReportsSourceAfterCompletedDrag) {
  EditorControlSession session;
  ASSERT_NO_FATAL_FAILURE(LoadGestureWritebackScene(&session));
  const json sourceBefore = ReadSourceState(&session);

  const ToolCallResult drag = session.handleToolCall(
      "drag_selector", json{{"selector", "#free"}, {"delta_x", 12.0}, {"frames", 2}});
  ASSERT_FALSE(drag.isError) << drag.body.dump(2);

  const ToolCallResult state = session.handleToolCall("session_state", json::object());
  ASSERT_FALSE(state.isError) << state.body.dump(2);
  EXPECT_EQ(state.body["source"].value("source_revision", 0u),
            sourceBefore.value("source_revision", 0u) + 1u)
      << state.body.dump(2);
  EXPECT_EQ(ReadSourceState(&session), state.body["source"]);
  EXPECT_THAT(ElementStartTag(ReadSourceText(&session).value("text", ""), "free"),
              ::testing::HasSubstr("transform=\""));
}

TEST(EditorControlSessionTest, EditSvgSourceAcceptsRevisionReadAfterCompletedDrag) {
  EditorControlSession session;
  ASSERT_NO_FATAL_FAILURE(LoadGestureWritebackScene(&session));

  const ToolCallResult drag = session.handleToolCall(
      "drag_selector", json{{"selector", "#free"}, {"delta_x", 12.0}, {"frames", 2}});
  ASSERT_FALSE(drag.isError) << drag.body.dump(2);

  const json read = ReadSourceText(&session);
  const ToolCallResult edit = session.handleToolCall(
      "edit_svg_source",
      json{{"expected_source_revision", read["source"].value("source_revision", 0u)},
           {"replace_source", read.value("text", "")},
           {"render_after_edit", false}});
  EXPECT_FALSE(edit.isError) << edit.body.dump(2);
}

TEST(EditorControlSessionTest, StartRnrRecordingEmbedsSourceAfterCompletedDrag) {
  EditorControlSession session;
  ASSERT_NO_FATAL_FAILURE(LoadGestureWritebackScene(&session));
  const json sourceBefore = ReadSourceState(&session);

  const ToolCallResult drag = session.handleToolCall(
      "drag_selector", json{{"selector", "#free"}, {"delta_x", 12.0}, {"frames", 2}});
  ASSERT_FALSE(drag.isError) << drag.body.dump(2);

  const ToolCallResult start = session.handleToolCall("start_rnr_recording", json::object());
  ASSERT_FALSE(start.isError) << start.body.dump(2);
  EXPECT_NE(start.body.value("svg_hash", ""), sourceBefore.value("source_hash", ""))
      << start.body.dump(2);
  EXPECT_EQ(start.body.value("svg_hash", ""), ReadSourceState(&session).value("source_hash", ""))
      << start.body.dump(2);

  const ToolCallResult stop =
      session.handleToolCall("stop_rnr_recording", json{{"write_file", false}});
  EXPECT_FALSE(stop.isError) << stop.body.dump(2);
}

TEST(EditorControlSessionTest, PointerGestureDragReportsSourceWithItsWriteback) {
  EditorControlSession session;
  ASSERT_NO_FATAL_FAILURE(LoadGestureWritebackScene(&session));
  const json sourceBefore = ReadSourceState(&session);

  const ToolCallResult gesture = session.handleToolCall(
      "pointer_gesture",
      json{{"start_x", 300.0}, {"start_y", 220.0}, {"end_x", 320.0}, {"end_y", 230.0}});
  ASSERT_FALSE(gesture.isError) << gesture.body.dump(2);
  EXPECT_EQ(gesture.body["source"].value("source_revision", 0u),
            sourceBefore.value("source_revision", 0u) + 1u)
      << gesture.body.dump(2);

  const json afterGesture = ReadSourceText(&session);
  EXPECT_EQ(afterGesture["source"], gesture.body["source"]);
  EXPECT_THAT(ElementStartTag(afterGesture.value("text", ""), "free"),
              ::testing::HasSubstr("transform=\"translate(20"))
      << afterGesture.dump(2);
}

TEST(EditorControlSessionTest, GroupedUndoDrainsAllTransformWritebacksAndPreservesSourceSyntax) {
  constexpr std::string_view kScene = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 300 200">
  <rect id="r1" x="0" y="0" width="20" height="20" transform="translate(10, 20)" fill="red"/>
  <rect id="r2" x="0" y="0" width="20" height="20" transform="translate(30, 40)" fill="green"/>
  <rect id="r3" x="60" y="60" width="20" height="20" fill="blue"/>
</svg>)svg";

  EditorControlSession session;
  const ToolCallResult load =
      session.handleToolCall("load_svg", json{{"svg_source", std::string(kScene)},
                                              {"canvas_width", 300},
                                              {"canvas_height", 200},
                                              {"render_after_load", false}});
  ASSERT_FALSE(load.isError) << load.body.dump(2);

  EditorApp& app = EditorControlSessionTestAccess::app(session);
  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  auto r3 = app.document().document().querySelector("#r3");
  ASSERT_THAT(r1, ::testing::Optional(::testing::_));
  ASSERT_THAT(r2, ::testing::Optional(::testing::_));
  ASSERT_THAT(r3, ::testing::Optional(::testing::_));
  app.setSelection({*r1, *r2, *r3});

  const ToolCallResult drag = session.handleToolCall(
      "pointer_gesture",
      json{{"start_x", 20.0}, {"start_y", 30.0}, {"end_x", 35.0}, {"end_y", 35.0}});
  ASSERT_FALSE(drag.isError) << drag.body.dump(2);

  const json afterDrag = ReadSourceText(&session);
  EXPECT_THAT(ElementStartTag(afterDrag.value("text", ""), "r1"),
              ::testing::HasSubstr(R"svg(transform="translate(25, 25)")svg"))
      << afterDrag.dump(2);
  EXPECT_THAT(ElementStartTag(afterDrag.value("text", ""), "r2"),
              ::testing::HasSubstr(R"svg(transform="translate(45, 45)")svg"))
      << afterDrag.dump(2);
  EXPECT_THAT(ElementStartTag(afterDrag.value("text", ""), "r3"),
              ::testing::HasSubstr(R"svg(transform="translate(15, 5)")svg"))
      << afterDrag.dump(2);

  // INVARIANT: One grouped undo drains writebacks for every participant.
  const ToolCallResult undo =
      session.handleToolCall("history", json{{"action", "undo"}, {"render_after", false}});
  ASSERT_FALSE(undo.isError) << undo.body.dump(2);
  EXPECT_TRUE(undo.body.value("applied", false)) << undo.body.dump(2);
  EXPECT_THAT(app.consumeTransformWritebacks(), ::testing::IsEmpty());

  const json afterUndo = ReadSourceText(&session);
  EXPECT_EQ(afterUndo["source"], undo.body["source"]);
  EXPECT_THAT(ElementStartTag(afterUndo.value("text", ""), "r1"),
              ::testing::HasSubstr(R"svg(transform="translate(10, 20)")svg"))
      << afterUndo.dump(2);
  EXPECT_THAT(ElementStartTag(afterUndo.value("text", ""), "r2"),
              ::testing::HasSubstr(R"svg(transform="translate(30, 40)")svg"))
      << afterUndo.dump(2);
  EXPECT_THAT(ElementStartTag(afterUndo.value("text", ""), "r3"),
              ::testing::Not(::testing::HasSubstr("transform=")))
      << afterUndo.dump(2);

  const ToolCallResult redo =
      session.handleToolCall("history", json{{"action", "redo"}, {"render_after", false}});
  ASSERT_FALSE(redo.isError) << redo.body.dump(2);
  EXPECT_TRUE(redo.body.value("applied", false)) << redo.body.dump(2);
  EXPECT_THAT(app.consumeTransformWritebacks(), ::testing::IsEmpty());

  const json afterRedo = ReadSourceText(&session);
  EXPECT_EQ(afterRedo["source"], redo.body["source"]);
  EXPECT_THAT(ElementStartTag(afterRedo.value("text", ""), "r1"),
              ::testing::HasSubstr(R"svg(transform="translate(25, 25)")svg"))
      << afterRedo.dump(2);
  EXPECT_THAT(ElementStartTag(afterRedo.value("text", ""), "r2"),
              ::testing::HasSubstr(R"svg(transform="translate(45, 45)")svg"))
      << afterRedo.dump(2);
  EXPECT_THAT(ElementStartTag(afterRedo.value("text", ""), "r3"),
              ::testing::HasSubstr(R"svg(transform="translate(15, 5)")svg"))
      << afterRedo.dump(2);
}

TEST(EditorControlSessionTest, CollapsedPaneReportsSelectionWithoutRequestingARender) {
  const auto path = TestTempDir() / "collapsed_pane.rnr";
  repro::ReproFile replay;
  replay.metadata.svgPath = "collapsed.svg";
  replay.metadata.svgSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
        <rect id="target" width="100" height="100"/>
      </svg>)svg";
  auto& frame = replay.frames.emplace_back();
  frame.viewport = repro::ReproViewport{.viewBoxW = 100.0, .viewBoxH = 100.0};
  frame.mouseDocX = 50.0;
  frame.mouseDocY = 50.0;
  frame.events.push_back({.kind = repro::ReproEvent::Kind::MouseDown, .mouseButton = 0});
  frame.events.push_back({.kind = repro::ReproEvent::Kind::MouseUp, .mouseButton = 0});
  ASSERT_TRUE(repro::WriteReproFile(path, replay));

  EditorControlSession session;
  const auto result = session.handleToolCall(
      "replay_rnr", json{{"rnr_path", path.string()}, {"simulate_editor_shell_frame_loop", true}});
  ASSERT_FALSE(result.isError) << result.body.dump(2);
  ASSERT_THAT(result.body.at("frames"), ::testing::SizeIs(1)) << result.body.dump(2);
  const auto& reported = result.body.at("frames").at(0);
  EXPECT_EQ(reported.at("pre_input_render_requested"), false);
  EXPECT_EQ(reported.at("post_input_render_requested"), false);
  ASSERT_TRUE(reported.at("selection").is_object()) << reported.dump(2);
  EXPECT_EQ(reported.at("selection").at("id"), "target");
  EXPECT_EQ(result.body.at("final_selection"), reported.at("selection"));
}

TEST(EditorControlSessionTest, ShellFrameLoopReplayPreservesStyleEditAcrossDragWriteback) {
  const std::filesystem::path rnrPath = TestTempDir() / "shell_loop_style_and_drag.rnr";
  repro::ReproFile replay;
  replay.metadata.svgPath = "style_and_drag.svg";
  replay.metadata.svgSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
  <rect id="bg" x="0" y="0" width="200" height="200" fill="#eeeeee"/>
  <rect id="target" x="20" y="20" width="60" height="60" fill="#ff0000"/>
</svg>)svg";
  replay.metadata.windowWidth = 200;
  replay.metadata.windowHeight = 200;
  replay.metadata.displayScale = 1.0;

  const auto addFrame = [&](double docX, double docY, bool leftHeld) -> repro::ReproFrame& {
    return AppendReplayFrame(replay, docX, docY, leftHeld);
  };

  // INVARIANT: The idle frame starts a render before the press. The short timeline lets the
  // worker-delay seam force a cancellation handoff without waiting for idle padding frames.
  addFrame(50.0, 50.0, /*leftHeld=*/false);
  addFrame(50.0, 50.0, /*leftHeld=*/true)
      .events.push_back({.kind = repro::ReproEvent::Kind::MouseDown, .mouseButton = 0});
  addFrame(50.0, 50.0, /*leftHeld=*/false)
      .events.push_back({.kind = repro::ReproEvent::Kind::MouseUp, .mouseButton = 0});
  addFrame(50.0, 50.0, /*leftHeld=*/false)
      .actions.push_back({.kind = repro::ReproAction::Kind::SetStyleProperty,
                          .propertyName = "fill",
                          .propertyValue = "#00ff00"});
  addFrame(50.0, 50.0, /*leftHeld=*/true)
      .events.push_back({.kind = repro::ReproEvent::Kind::MouseDown, .mouseButton = 0});
  addFrame(80.0, 65.0, /*leftHeld=*/true);
  addFrame(80.0, 65.0, /*leftHeld=*/false)
      .events.push_back({.kind = repro::ReproEvent::Kind::MouseUp, .mouseButton = 0});
  addFrame(80.0, 65.0, /*leftHeld=*/false);
  ASSERT_TRUE(repro::WriteReproFile(rnrPath, replay));

  EditorControlSession session;
  RenderWorker& worker = EditorControlSessionTestAccess::renderWorker(session);
  // INVARIANT: Keep even a completed result pending through the first 60 Hz input interval
  // so a descheduled test thread cannot miss the cancellation path.
  if (worker.mode() == RenderThreadMode::Dedicated) {
    worker.setReplayResultHoldFramesForTesting(32);
  }
  worker.setReplayRenderDelayForTesting(std::chrono::milliseconds(100));
  worker.setReplayRenderDelayIgnoresCancellationForTesting(true);
  const ToolCallResult result =
      session.handleToolCall("replay_rnr", json{{"rnr_path", rnrPath.string()},
                                                {"simulate_editor_shell_frame_loop", true},
                                                {"max_frame_results", 7},
                                                {"stop_after_mouse_ups", 2}});
  ASSERT_FALSE(result.isError) << result.body.dump(2);
  EXPECT_EQ(result.body.at("left_mouse_down_count"), 2) << result.body.dump(2);
  EXPECT_EQ(result.body.at("mouse_up_count"), 2) << result.body.dump(2);
  EXPECT_EQ(result.body.at("stopped_early"), true) << result.body.dump(2);
  EXPECT_EQ(result.body.at("processed_frame_count"), 7) << result.body.dump(2);
  const json& frames = result.body.at("frames");
  ASSERT_THAT(frames, ::testing::SizeIs(7)) << result.body.dump(2);
  EXPECT_EQ(frames.at(0).at("pre_input_render_requested"), true);
  ASSERT_TRUE(frames.at(1).at("pending_click").is_object()) << frames.at(1).dump(2);
  EXPECT_EQ(frames.at(1).at("pending_click").at("dispatched"), true);
  EXPECT_EQ(frames.at(1).at("cancelled_render_for_pending_click"),
            worker.mode() == RenderThreadMode::Dedicated)
      << result.body.dump(2);
  EXPECT_EQ(frames.at(3).at("had_action"), true) << result.body.dump(2);
  ASSERT_TRUE(result.body.at("final_selection").is_object()) << result.body.dump(2);
  EXPECT_EQ(result.body.at("final_selection").value("id", ""), "target") << result.body.dump(2);

  // INVARIANT: A successful replay leaves no drag writebacks for the next tool call.
  EditorApp& app = EditorControlSessionTestAccess::app(session);
  EXPECT_THAT(app.consumeTransformWritebacks(), ::testing::IsEmpty());

  const json afterReplay = ReadSourceText(&session);
  const std::string targetTag = ElementStartTag(afterReplay.value("text", ""), "target");
  EXPECT_THAT(targetTag, ::testing::HasSubstr("#00ff00")) << afterReplay.dump(2);
  EXPECT_THAT(targetTag, ::testing::HasSubstr(R"svg(transform="translate(30, 15)")svg"))
      << afterReplay.dump(2);

  // INVARIANT: Drag undo must preserve the preceding style edit.
  const ToolCallResult undo =
      session.handleToolCall("history", json{{"action", "undo"}, {"render_after", false}});
  ASSERT_FALSE(undo.isError) << undo.body.dump(2);
  EXPECT_TRUE(undo.body.value("applied", false)) << undo.body.dump(2);
  const json afterUndo = ReadSourceText(&session);
  const std::string targetTagAfterUndo = ElementStartTag(afterUndo.value("text", ""), "target");
  EXPECT_THAT(targetTagAfterUndo, ::testing::HasSubstr("#00ff00")) << afterUndo.dump(2);
  EXPECT_THAT(targetTagAfterUndo, ::testing::Not(::testing::HasSubstr("transform=")))
      << afterUndo.dump(2);
}

// A recorded rectangle drag ends with the modifiers of its release frame, in both replay loops:
// held frames drive the shape tool's drag, and the release frame's keys reach it. Shift held while
// dragging and let go at the release gives a rectangle; Shift pressed only at the release gives a
// square.
TEST(EditorControlSessionTest, ReplayedRectangleDragUsesTheReleaseFrameModifiers) {
  struct ReleaseCase {
    bool shiftWhileDragging;
    bool shiftAtRelease;
    std::string_view height;
  };
  for (const ReleaseCase& testCase :
       {ReleaseCase{true, false, R"( height="20")"}, ReleaseCase{false, true, R"( height="30")"}}) {
    const std::filesystem::path rnrPath = TestTempDir() / "replayed_rectangle_release.rnr";
    repro::ReproFile replay;
    replay.metadata.svgPath = "empty.svg";
    replay.metadata.svgSource = std::string(kEmptyShapeScene);
    replay.metadata.windowWidth = 80;
    replay.metadata.windowHeight = 80;
    replay.metadata.displayScale = 1.0;
    constexpr int kShift = 2;
    AppendReplayFrame(replay, 10.0, 10.0, /*leftHeld=*/false)
        .actions.push_back({.kind = repro::ReproAction::Kind::SetActiveTool, .tool = "rectangle"});
    AppendReplayFrame(replay, 10.0, 10.0, /*leftHeld=*/true)
        .events.push_back({.kind = repro::ReproEvent::Kind::MouseDown, .mouseButton = 0});
    AppendReplayFrame(replay, 30.0, 25.0, /*leftHeld=*/true).modifiers =
        testCase.shiftWhileDragging ? kShift : 0;
    AppendReplayFrame(replay, 40.0, 30.0, /*leftHeld=*/true).modifiers =
        testCase.shiftWhileDragging ? kShift : 0;
    repro::ReproFrame& release = AppendReplayFrame(replay, 40.0, 30.0, /*leftHeld=*/false);
    release.events.push_back({.kind = repro::ReproEvent::Kind::MouseUp, .mouseButton = 0});
    release.modifiers = testCase.shiftAtRelease ? kShift : 0;
    AppendReplayFrame(replay, 40.0, 30.0, /*leftHeld=*/false);
    ASSERT_TRUE(repro::WriteReproFile(rnrPath, replay));

    for (const bool simulateShellLoop : {false, true}) {
      SCOPED_TRACE(testing::Message()
                   << (simulateShellLoop ? "editor shell frame loop" : "direct loop")
                   << ", Shift at release " << testCase.shiftAtRelease);
      EditorControlSession session;
      const ToolCallResult result = session.handleToolCall(
          "replay_rnr", json{{"rnr_path", rnrPath.string()},
                             {"simulate_editor_shell_frame_loop", simulateShellLoop},
                             {"include_frame_results", true},
                             {"max_frame_results", 6}});
      ASSERT_FALSE(result.isError) << result.body.dump(2);
      EXPECT_THAT(result.body.value("mouse_up_count", 0), testing::Eq(1)) << result.body.dump(2);
      if (simulateShellLoop) {
        // Each held frame moves the drag, so it is input that renders the new geometry.
        const json& frames = result.body.at("frames");
        ASSERT_THAT(frames, testing::SizeIs(6)) << result.body.dump(2);
        for (const std::size_t held : {std::size_t{2}, std::size_t{3}}) {
          EXPECT_THAT(frames.at(held).value("post_input_render_requested", false),
                      testing::IsTrue())
              << "held frame " << held << ": " << frames.at(held).dump(2);
        }
      }

      EXPECT_THAT(SessionSource(session),
                  testing::AllOf(testing::HasSubstr(R"( x="10")"), testing::HasSubstr(R"( y="10")"),
                                 testing::HasSubstr(R"( width="30")"),
                                 testing::HasSubstr(std::string(testCase.height))))
          << "the release frame's Shift decides between the rectangle and the square";
      EXPECT_THAT(EditorControlSessionTestAccess::app(session).undoTimeline().entryCount(),
                  testing::Eq(1u));
    }
  }
}

// INVARIANT: Locale digit grouping must never change a recorded content hash.
TEST(EditorControlSessionInternalTest, ContentHashesIgnoreTheGlobalLocale) {
  svg::RendererBitmap bitmap;
  bitmap.dimensions = Vector2i(1, 1);
  bitmap.pixels = {1, 2, 3, 4};
  bitmap.rowBytes = 4;
  const std::optional<std::string> expectedBitmapHash = BitmapContentHash(bitmap);
  ASSERT_THAT(expectedBitmapHash, ::testing::Optional(::testing::MatchesRegex("0x[0-9a-f]{16}")));

  const ScopedCommaDecimalGlobalLocale locale;
  // INVARIANT: FNV-1a's empty-input hash is its offset basis.
  EXPECT_EQ(ReproContentHash(""), "fnv1a64:cbf29ce484222325");
  EXPECT_THAT(BitmapContentHash(bitmap), ::testing::Optional(::testing::Eq(*expectedBitmapHash)));
}

TEST(EditorControlMcpProtocolTest, SupportsJsonLinesAndContentLengthFramingAndLimits) {
  EditorControlSessionOptions opts;
  opts.allowFilesystemIo = false;
  EditorControlSession session(opts);

  const std::string jsonLinesIn =
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}})"
      "\n"
      R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
      "\n"
      R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})"
      "\n";
  std::istringstream inLines(jsonLinesIn);
  std::ostringstream outLines;
  ProcessMcpStream(inLines, outLines, session, McpServerConfig{.profile = ToolProfile::Agent});

  std::istringstream parseLines(outLines.str());
  std::string line1;
  std::string line2;
  ASSERT_TRUE(std::getline(parseLines, line1));
  ASSERT_TRUE(std::getline(parseLines, line2));
  const json initResp = json::parse(line1);
  const json listResp = json::parse(line2);
  EXPECT_EQ(initResp.at("result").at("protocolVersion"), "2025-03-26");
  EXPECT_EQ(initResp.at("result").at("serverInfo").at("version"), "0.9.0");
  ASSERT_EQ(listResp.at("result").at("tools").size(), 5u);

  // INVARIANT: Preserve Content-Length framing for existing clients.
  const std::string pingBody = R"({"jsonrpc":"2.0","id":3,"method":"ping"})";
  const std::string clIn =
      "Content-Length: " + std::to_string(pingBody.size()) + "\r\n\r\n" + pingBody;
  std::istringstream inCl(clIn);
  std::ostringstream outCl;
  ProcessMcpStream(inCl, outCl, session);
  EXPECT_THAT(outCl.str(), ::testing::StartsWith("Content-Length: "));
  EXPECT_THAT(outCl.str(), ::testing::HasSubstr(R"("id":3)"));

  std::string deep(80, '[');
  deep += std::string(80, ']');
  std::istringstream inDeep(deep + "\n");
  EXPECT_FALSE(ReadMcpMessage(inDeep, 65536, 32).has_value());
}

TEST(EditorControlMcpProtocolTest, DefersSessionConstructionUntilToolCall) {
  std::optional<EditorControlSession> session;

  // INVARIANT: Metadata-only traffic must not start a renderer session.
  const std::string metadataIn =
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}})"
      "\n"
      R"({"jsonrpc":"2.0","id":2,"method":"ping"})"
      "\n"
      R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})"
      "\n";
  std::istringstream inMeta(metadataIn);
  std::ostringstream outMeta;
  ProcessMcpStream(inMeta, outMeta, session, McpServerConfig{.profile = ToolProfile::Agent});
  EXPECT_FALSE(session.has_value());

  const std::string toolCallIn =
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"inspect","arguments":{"op":"cleanliness"}}})"
      "\n";
  std::istringstream inCall(toolCallIn);
  std::ostringstream outCall;
  ProcessMcpStream(inCall, outCall, session, McpServerConfig{.profile = ToolProfile::Agent});
  EXPECT_TRUE(session.has_value());
  EXPECT_THAT(outCall.str(), ::testing::HasSubstr(R"("id":4)"));
}

TEST(EditorControlAgentToolsTest, DocumentInspectMutatePathfinderAndUndo) {
  EditorControlSession session;
  const std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 120">
    <g id="parts">
      <rect id="plate" x="10" y="10" width="100" height="100" fill="#2563eb"/>
      <circle id="bore" cx="60" cy="60" r="24" fill="#ef4444"/>
    </g>
  </svg>)svg";

  const ToolCallResult loaded = session.handleToolCall(
      "document", json{{"op", "load_svg"}, {"svg_source", svg}, {"render_after_load", false}});
  ASSERT_FALSE(loaded.isError) << loaded.body.dump(2);
  const std::uint64_t rev0 = loaded.body.at("source").at("source_revision").get<std::uint64_t>();

  const ToolCallResult clean = session.handleToolCall("inspect", json{{"op", "cleanliness"}});
  ASSERT_FALSE(clean.isError) << clean.body.dump(2);
  EXPECT_TRUE(clean.body.value("clean", false));
  EXPECT_EQ(clean.body.value("named_group_count", 0), 1);
  EXPECT_EQ(clean.body.value("embedded_raster_count", 1), 0);

  const ToolCallResult conflict = session.handleToolCall(
      "mutate", json{{"expected_source_revision", rev0 + 99},
                     {"ops", json::array({{{"op", "set_attrs"},
                                           {"selector", "#plate"},
                                           {"attrs", {{"fill", "#000000"}}}}})}});
  EXPECT_TRUE(conflict.isError);

  // INVARIANT: Reject an event handler without partially modifying the document.
  const ToolCallResult unsafe = session.handleToolCall(
      "mutate", json{{"ops", json::array({{{"op", "set_attrs"},
                                           {"selector", "#plate"},
                                           {"attrs", {{"onclick", "alert(1)"}}}}})}});
  EXPECT_TRUE(unsafe.isError);

  const ToolCallResult invalidName = session.handleToolCall(
      "mutate",
      json{{"ops", json::array({{{"op", "insert"}, {"tag", "rect"}, {"attrs", {{"a b", "v"}}}}})}});
  EXPECT_TRUE(invalidName.isError);
  EXPECT_THAT(invalidName.body.dump(), testing::HasSubstr("invalid attribute name: a b"));

  const ToolCallResult punched = session.handleToolCall(
      "mutate", json{{"expected_source_revision", rev0},
                     {"label", "Punch center bore"},
                     {"ops", json::array({{{"op", "pathfinder"},
                                           {"selectors", json::array({"#plate", "#bore"})},
                                           {"kind", "subtract_front"},
                                           {"id", "flange"}}})}});
  ASSERT_FALSE(punched.isError) << punched.body.dump(2);

  const ToolCallResult foundFlange =
      session.handleToolCall("inspect", json{{"op", "selector"}, {"selector", "#flange"}});
  ASSERT_FALSE(foundFlange.isError) << foundFlange.body.dump(2);
  EXPECT_EQ(foundFlange.body.value("match_count", 0), 1);

  const ToolCallResult undone =
      session.handleToolCall("document", json{{"op", "undo"}, {"render_after", false}});
  ASSERT_FALSE(undone.isError) << undone.body.dump(2);
  const ToolCallResult plateBack =
      session.handleToolCall("inspect", json{{"op", "selector"}, {"selector", "#plate"}});
  EXPECT_EQ(plateBack.body.value("match_count", 0), 1);
}

TEST(EditorControlAgentToolsTest, CleanlinessFlagsEmbeddedBase64Raster) {
  EditorControlSession session;
  const std::string dirtySvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32">
        <image id="raster" width="32" height="32" href="data:image/png;base64,AAAA"/>
      </svg>)svg";
  ASSERT_FALSE(session
                   .handleToolCall("document", json{{"op", "load_svg"},
                                                    {"svg_source", dirtySvg},
                                                    {"render_after_load", false}})
                   .isError);
  const ToolCallResult clean = session.handleToolCall("inspect", json{{"op", "cleanliness"}});
  ASSERT_FALSE(clean.isError);
  EXPECT_FALSE(clean.body.value("clean", true));
  EXPECT_GE(clean.body.value("embedded_raster_count", 0), 1);
}

TEST(EditorControlAgentToolsTest, AnimateRigBoneSolveIkKeyframesAndMultiFrameRender) {
  EditorControlSession session;
  const std::string unrigged = R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
    <rect id="bg" x="0" y="0" width="200" height="200" fill="#0f172a"/>
    <rect id="upper_arm" x="80" y="92" width="40" height="16" rx="8" fill="#60a5fa"/>
    <rect id="forearm" x="120" y="92" width="40" height="16" rx="8" fill="#93c5fd"/>
  </svg>)svg";

  ASSERT_FALSE(session
                   .handleToolCall("document", json{{"op", "load_svg"},
                                                    {"svg_source", unrigged},
                                                    {"canvas_width", 100},
                                                    {"canvas_height", 100},
                                                    {"render_after_load", false}})
                   .isError);

  const ToolCallResult bone1 =
      session.handleToolCall("animate", json{{"op", "rig_bone"},
                                             {"start_x", 80.0},
                                             {"start_y", 100.0},
                                             {"end_x", 120.0},
                                             {"end_y", 100.0},
                                             {"bind_selectors", json::array({"#upper_arm"})}});
  ASSERT_FALSE(bone1.isError) << bone1.body.dump(2);
  const std::string bone1Id = bone1.body.at("bone_id").get<std::string>();

  const ToolCallResult bone2 =
      session.handleToolCall("animate", json{{"op", "rig_bone"},
                                             {"start_x", 120.0},
                                             {"start_y", 100.0},
                                             {"end_x", 160.0},
                                             {"end_y", 100.0},
                                             {"parent_bone", "#" + bone1Id},
                                             {"bind_selectors", json::array({"#forearm"})}});
  ASSERT_FALSE(bone2.isError) << bone2.body.dump(2);
  const std::string bone2Id = bone2.body.at("bone_id").get<std::string>();

  const ToolCallResult ik = session.handleToolCall("animate", json{{"op", "pose_ik"},
                                                                   {"bone_selector", "#" + bone2Id},
                                                                   {"frame", 24},
                                                                   {"target_x", 115.0},
                                                                   {"target_y", 45.0}});
  ASSERT_FALSE(ik.isError) << ik.body.dump(2);
  EXPECT_EQ(ik.body.at("bone_angles_deg").size(), 2u);

  const ToolCallResult strip = session.handleToolCall(
      "render", json{{"times_seconds", json::array({0.0, 1.0})}, {"include_image", false}});
  ASSERT_FALSE(strip.isError) << strip.body.dump(2);
  ASSERT_EQ(strip.body.at("frames").size(), 2u);
  const std::string hash0 = strip.body.at("frames")[0].at("bitmap").value("content_hash", "");
  const std::string hash1 = strip.body.at("frames")[1].at("bitmap").value("content_hash", "");
  EXPECT_FALSE(hash0.empty());
  EXPECT_NE(hash0, hash1);
}

/// The reported document viewBox is the one in the last rendered frame.
TEST(EditorControlAgentToolsTest, SummaryReportsTheAnimatedViewBox) {
  EditorControlSession session;
  const std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10">
        <set attributeName="viewBox" to="0 0 100 100" dur="2s"/>
        <rect x="50" y="50" width="20" height="20"/></svg>)svg";
  ASSERT_FALSE(session
                   .handleToolCall("document", json{{"op", "load_svg"},
                                                    {"svg_source", source},
                                                    {"canvas_width", 100},
                                                    {"canvas_height", 100},
                                                    {"render_after_load", false}})
                   .isError);
  const auto viewBoxWidthAt = [&session](double seconds) {
    const ToolCallResult frame = session.handleToolCall(
        "render", json{{"times_seconds", json::array({seconds})}, {"include_image", false}});
    EXPECT_FALSE(frame.isError) << frame.body.dump(2);
    const ToolCallResult summary = session.handleToolCall("inspect", json{{"op", "summary"}});
    EXPECT_FALSE(summary.isError) << summary.body.dump(2);
    return summary.body.at("document_view_box").at("size").at("x").get<double>();
  };
  EXPECT_EQ(viewBoxWidthAt(1.0), 100.0);
  EXPECT_EQ(viewBoxWidthAt(3.0), 10.0);
}

TEST(EditorControlAgentToolsTest, RenderPixelmatchDiffAttributesWorstTileContributors) {
  const std::filesystem::path tempDir =
      std::filesystem::temp_directory_path() / "donner_mcp_render_diff_test";
  std::filesystem::create_directories(tempDir);
  const std::filesystem::path refPath = tempDir / "ref.png";

  EditorControlSession session;
  const std::string referenceSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128">
    <rect id="bg" x="0" y="0" width="128" height="128" fill="#ffffff"/>
    <rect id="badge" x="8" y="8" width="48" height="48" fill="#16a34a"/>
  </svg>)svg";
  ASSERT_FALSE(session
                   .handleToolCall("document", json{{"op", "load_svg"},
                                                    {"svg_source", referenceSvg},
                                                    {"canvas_width", 128},
                                                    {"canvas_height", 128},
                                                    {"render_after_load", false}})
                   .isError);
  ASSERT_FALSE(session
                   .handleToolCall("render", json{{"output_png_path", refPath.string()},
                                                  {"include_image", false}})
                   .isError);

  ASSERT_FALSE(session
                   .handleToolCall("mutate",
                                   json{{"ops", json::array({{{"op", "set_attrs"},
                                                              {"selector", "#badge"},
                                                              {"attrs", {{"fill", "#dc2626"}}}}})}})
                   .isError);

  const ToolCallResult diffRes =
      session.handleToolCall("render", json{{"reference_png_path", refPath.string()},
                                            {"tile_size", 64},
                                            {"top_tiles", 3},
                                            {"include_image", false}});
  ASSERT_FALSE(diffRes.isError) << diffRes.body.dump(2);
  const json& comp = diffRes.body.at("frames")[0].at("comparison");
  EXPECT_GT(comp.value("differing_pixels", 0), 1000);
  ASSERT_FALSE(comp.at("worst_tiles").empty());
  const json& worst = comp.at("worst_tiles")[0];
  EXPECT_EQ(worst.value("tx", -1), 0);
  EXPECT_EQ(worst.value("ty", -1), 0);
  bool foundBadge = false;
  for (const json& c : worst.at("contributors")) {
    if (c.get<std::string>() == "#badge") {
      foundBadge = true;
    }
  }
  EXPECT_TRUE(foundBadge) << worst.dump(2);

  EditorControlSessionOptions restrictedOpts;
  restrictedOpts.allowFilesystemIo = false;
  EditorControlSession restricted(restrictedOpts);
  EXPECT_TRUE(
      restricted.handleToolCall("document", json{{"op", "load_file"}, {"path", refPath.string()}})
          .isError);

  std::filesystem::remove_all(tempDir);
}

}  // namespace
}  // namespace donner::editor::mcp
