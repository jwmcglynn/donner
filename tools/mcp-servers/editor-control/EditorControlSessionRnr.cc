/// @file
/// EditorControlSession .rnr tools: recording MCP-driven gestures, replaying
/// .rnr files (headless and GL-readback modes), and presented-frame diff
/// diagnostics.

#include <fcntl.h>
#include <pixelmatch/pixelmatch.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/FileUtils.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/editor/PresentationRenderScheduler.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/editor/SelectionTransformHandles.h"
#include "donner/editor/ViewportState.h"
#include "donner/editor/repro/GlRnrReplay.h"
#include "donner/editor/repro/ReplayResourceBudget.h"
#include "donner/editor/repro/ReproFile.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "nlohmann/json.hpp"
#include "tools/mcp-servers/editor-control/EditorControlSessionGlReadback.h"
#include "tools/mcp-servers/editor-control/EditorControlSessionInternal.h"

namespace donner::editor::mcp {

namespace {

using nlohmann::json;

constexpr float kDisplayDiffPixelmatchThreshold = 0.02f;
constexpr bool kDisplayDiffPixelmatchIncludeAa = false;

bool NearlyEqual(double a, double b) {
  return std::abs(a - b) <= 1e-9;
}

Vector2d ReplayDocumentPoint(const repro::ReproFrame& frame, const ViewportState& viewport) {
  if (frame.mouseDocX && frame.mouseDocY) {
    return Vector2d(*frame.mouseDocX, *frame.mouseDocY);
  }
  return viewport.screenToDocument(Vector2d(frame.mouseX, frame.mouseY));
}

MouseModifiers ReplayModifiers(const repro::ReproFrame& frame, const ViewportState& viewport) {
  return MouseModifiers{
      .shift = (frame.modifiers & 2) != 0,
      .option = (frame.modifiers & 4) != 0,
      .pixelsPerDocUnit = viewport.pixelsPerDocUnit(),
  };
}

bool IsLeftButtonTransition(const repro::ReproEvent& event) {
  return event.mouseButton == 0 && (event.kind == repro::ReproEvent::Kind::MouseDown ||
                                    event.kind == repro::ReproEvent::Kind::MouseUp);
}

void ApplyReproViewport(ViewportState* viewport, const repro::ReproViewport& reproViewport) {
  viewport->paneOrigin = Vector2d(reproViewport.paneOriginX, reproViewport.paneOriginY);
  viewport->paneSize = Vector2d(reproViewport.paneSizeW, reproViewport.paneSizeH);
  viewport->devicePixelRatio = reproViewport.devicePixelRatio;
  viewport->zoom = reproViewport.zoom;
  viewport->panDocPoint = Vector2d(reproViewport.panDocX, reproViewport.panDocY);
  viewport->panScreenPoint = Vector2d(reproViewport.panScreenX, reproViewport.panScreenY);
  viewport->documentViewBox = Box2d::FromXYWH(reproViewport.viewBoxX, reproViewport.viewBoxY,
                                              reproViewport.viewBoxW, reproViewport.viewBoxH);
}

bool ReproViewportMatches(const ViewportState& viewport,
                          const repro::ReproViewport& reproViewport) {
  return NearlyEqual(viewport.paneOrigin.x, reproViewport.paneOriginX) &&
         NearlyEqual(viewport.paneOrigin.y, reproViewport.paneOriginY) &&
         NearlyEqual(viewport.paneSize.x, reproViewport.paneSizeW) &&
         NearlyEqual(viewport.paneSize.y, reproViewport.paneSizeH) &&
         NearlyEqual(viewport.devicePixelRatio, reproViewport.devicePixelRatio) &&
         NearlyEqual(viewport.zoom, reproViewport.zoom) &&
         NearlyEqual(viewport.panDocPoint.x, reproViewport.panDocX) &&
         NearlyEqual(viewport.panDocPoint.y, reproViewport.panDocY) &&
         NearlyEqual(viewport.panScreenPoint.x, reproViewport.panScreenX) &&
         NearlyEqual(viewport.panScreenPoint.y, reproViewport.panScreenY) &&
         NearlyEqual(viewport.documentViewBox.topLeft.x, reproViewport.viewBoxX) &&
         NearlyEqual(viewport.documentViewBox.topLeft.y, reproViewport.viewBoxY) &&
         NearlyEqual(viewport.documentViewBox.size().x, reproViewport.viewBoxW) &&
         NearlyEqual(viewport.documentViewBox.size().y, reproViewport.viewBoxH);
}

bool CanPixelmatchBitmaps(const svg::RendererBitmap& actual, const svg::RendererBitmap& expected) {
  if (actual.dimensions != expected.dimensions || actual.dimensions.x <= 0 ||
      actual.dimensions.y <= 0) {
    return false;
  }

  const std::size_t actualRowBytes = BitmapRowBytes(actual);
  const std::size_t expectedRowBytes = BitmapRowBytes(expected);
  return actualRowBytes == expectedRowBytes && actualRowBytes % 4u == 0u &&
         actual.pixels.size() == actualRowBytes * static_cast<std::size_t>(actual.dimensions.y) &&
         expected.pixels.size() ==
             expectedRowBytes * static_cast<std::size_t>(expected.dimensions.y);
}

json BitmapDiffSummary(const std::optional<svg::RendererBitmap>& actual,
                       const svg::RendererBitmap& expected) {
  if (!actual.has_value() || actual->empty() || expected.empty()) {
    return json{
        {"available", false},
        {"actual_bitmap", actual.has_value() ? BitmapSummary(*actual) : json(nullptr)},
        {"expected_bitmap", BitmapSummary(expected)},
    };
  }

  const svg::RendererBitmap& actualBitmap = *actual;
  if (!CanPixelmatchBitmaps(actualBitmap, expected)) {
    return json{
        {"available", false},
        {"actual_bitmap", BitmapSummary(actualBitmap)},
        {"expected_bitmap", BitmapSummary(expected)},
        {"dimension_mismatch", actualBitmap.dimensions != expected.dimensions},
        {"comparison", "pixelmatch"},
        {"pixelmatch_threshold", kDisplayDiffPixelmatchThreshold},
        {"pixelmatch_include_anti_aliasing", kDisplayDiffPixelmatchIncludeAa},
        {"pixelmatch_error", "bitmap layout is not compatible with pixelmatch"},
    };
  }

  std::vector<std::uint8_t> diffImage(actualBitmap.pixels.size(), 0u);
  pixelmatch::Options options;
  options.threshold = kDisplayDiffPixelmatchThreshold;
  options.includeAA = kDisplayDiffPixelmatchIncludeAa;
  const std::size_t rowBytes = BitmapRowBytes(actualBitmap);
  const int mismatchedPixels = pixelmatch::pixelmatch(
      expected.pixels, actualBitmap.pixels, diffImage, actualBitmap.dimensions.x,
      actualBitmap.dimensions.y, rowBytes / 4u, options);

  return json{
      {"available", true},
      {"actual_bitmap", BitmapSummary(actualBitmap)},
      {"expected_bitmap", BitmapSummary(expected)},
      {"dimension_mismatch", false},
      {"compared_pixels", static_cast<std::uint64_t>(actualBitmap.dimensions.x) *
                              static_cast<std::uint64_t>(actualBitmap.dimensions.y)},
      {"comparison", "pixelmatch"},
      {"pixelmatch_threshold", kDisplayDiffPixelmatchThreshold},
      {"pixelmatch_include_anti_aliasing", kDisplayDiffPixelmatchIncludeAa},
      {"differing_pixels", mismatchedPixels},
  };
}

std::filesystem::path DiagnosticOutputDir() {
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR"); dir != nullptr) {
    return std::filesystem::path(dir);
  }
  return std::filesystem::temp_directory_path();
}

std::string SanitizeArtifactLabel(std::string_view label) {
  std::string out;
  out.reserve(label.size());
  for (const char c : label) {
    out.push_back(c == '/' || c == '\\' || c == ':' || c == ' ' ? '_' : c);
  }
  return out;
}

bool WriteBitmapPng(const svg::RendererBitmap& bitmap, const std::filesystem::path& path) {
  if (bitmap.empty() || bitmap.rowBytes % 4u != 0u ||
      bitmap.rowBytes != static_cast<std::size_t>(bitmap.dimensions.x) * 4u) {
    return false;
  }

  return svg::RendererImageIO::writeRgbaPixelsToPngFile(path.string().c_str(), bitmap.pixels,
                                                        bitmap.dimensions.x, bitmap.dimensions.y,
                                                        bitmap.rowBytes / 4u);
}

svg::RendererBitmap BuildDiffBitmap(const svg::RendererBitmap& actual,
                                    const svg::RendererBitmap& expected) {
  svg::RendererBitmap diff;
  if (!CanPixelmatchBitmaps(actual, expected)) {
    return diff;
  }

  const std::size_t rowBytes = BitmapRowBytes(actual);
  diff.dimensions = actual.dimensions;
  diff.rowBytes = rowBytes;
  diff.alphaType = svg::AlphaType::Premultiplied;
  diff.pixels.resize(static_cast<std::size_t>(diff.dimensions.y) * diff.rowBytes, 0u);

  pixelmatch::Options options;
  options.threshold = kDisplayDiffPixelmatchThreshold;
  options.includeAA = kDisplayDiffPixelmatchIncludeAa;
  static_cast<void>(pixelmatch::pixelmatch(expected.pixels, actual.pixels, diff.pixels,
                                           actual.dimensions.x, actual.dimensions.y, rowBytes / 4u,
                                           options));
  return diff;
}

void AddBitmapDiffArtifacts(json* diff, const std::optional<svg::RendererBitmap>& actual,
                            const svg::RendererBitmap& expected, std::string_view label) {
  if (!actual.has_value() || actual->empty() || expected.empty() ||
      !diff->value("available", false)) {
    return;
  }
  if (diff->value("differing_pixels", 0) == 0) {
    return;
  }

  const std::filesystem::path outDir = DiagnosticOutputDir();
  std::error_code ec;
  std::filesystem::create_directories(outDir, ec);
  const std::string artifactLabel = SanitizeArtifactLabel(label);
  const std::filesystem::path actualPath = outDir / ("actual_" + artifactLabel + ".png");
  const std::filesystem::path expectedPath = outDir / ("expected_" + artifactLabel + ".png");
  const std::filesystem::path diffPath = outDir / ("diff_" + artifactLabel + ".png");
  const svg::RendererBitmap diffBitmap = BuildDiffBitmap(*actual, expected);

  (*diff)["artifacts"] = json{
      {"actual", WriteBitmapPng(*actual, actualPath) ? json(actualPath.string()) : json(nullptr)},
      {"expected",
       WriteBitmapPng(expected, expectedPath) ? json(expectedPath.string()) : json(nullptr)},
      {"diff", WriteBitmapPng(diffBitmap, diffPath) ? json(diffPath.string()) : json(nullptr)},
  };
}

std::optional<std::vector<uint8_t>> ReadBinaryFile(const std::filesystem::path& path) {
  FileReadResult result = ReadFileBounded(path, ToolCallResult::kMaximumCaptureSourceBytes);
  if (auto* contents = std::get_if<std::string>(&result)) {
    return std::vector<uint8_t>(contents->begin(), contents->end());
  }
  return std::nullopt;
}

std::optional<std::string> ReadTextFile(const std::filesystem::path& path) {
  FileReadResult result = ReadFileBounded(path, svg::parser::SVGParser::kDefaultMaximumInputSize);
  if (auto* contents = std::get_if<std::string>(&result)) {
    return std::move(*contents);
  }
  return std::nullopt;
}

int AttachPngFile(ToolCallResult* out, const std::string& label, const std::filesystem::path& path,
                  bool embedBase64, json* metadata) {
  std::optional<std::vector<uint8_t>> bytes = ReadBinaryFile(path);
  if (!bytes.has_value()) {
    (*metadata)["png_attached"] = false;
    return -1;
  }

  return AttachPngBytes(out, label, *bytes, embedBase64, metadata);
}

bool ReadGlReplayTimingOptions(const json& arguments, int* timeoutMs, int* holdStartFrame,
                               int* holdEndFrame, std::string* error) {
  return ReadOptionalInt(arguments, "gl_timeout_ms", 120000, timeoutMs, error) &&
         ReadOptionalInt(arguments, "gl_worker_document_hold_start_frame", -1, holdStartFrame,
                         error) &&
         ReadOptionalInt(arguments, "gl_worker_document_hold_end_frame", -1, holdEndFrame, error);
}

struct GlReplayRequest {
  std::string rnrPath;
  std::string svgPathOverride;
  std::string crop;
  std::string outputDir;
  bool includeImages = true;
  bool visible = false;
  bool pace = true;
  bool driveDocumentInput = false;
  bool sourcePaneVisible = false;
  int captureFrame = -1;
  int captureLeftMouseDown = 0;
  int maxFrame = -1;
  int timeoutMs = 120000;
  int workerDocumentHoldStartFrame = -1;
  int workerDocumentHoldEndFrame = -1;
  EditorControlSession::CaptureOptions capture;
};

ToolCallResult ReplayGlRnr(const GlReplayRequest& request) {
  const std::optional<repro::GlRnrReplayCropMode> cropMode =
      repro::ParseGlRnrReplayCropMode(request.crop);
  if (!cropMode.has_value()) {
    return MakeErrorResult("gl_crop must be one of: full, render-pane, document-canvas");
  }
  if (request.captureFrame < -1) {
    return MakeErrorResult("gl_capture_frame must be non-negative");
  }
  if (request.captureLeftMouseDown < 0) {
    return MakeErrorResult("gl_capture_left_mousedown must be positive");
  }
  if (request.maxFrame < -1) {
    return MakeErrorResult("gl_max_frame must be non-negative");
  }
  if (request.timeoutMs <= 0 || request.timeoutMs > kMaximumGlReplayTimeoutMs) {
    return MakeErrorResult("gl_timeout_ms exceeds the GL replay timeout limit");
  }

  if ((request.workerDocumentHoldStartFrame != -1 || request.workerDocumentHoldEndFrame != -1) &&
      (request.workerDocumentHoldStartFrame < 0 ||
       request.workerDocumentHoldEndFrame <= request.workerDocumentHoldStartFrame)) {
    return MakeErrorResult("document-access hold requires an increasing frame range");
  }

  repro::GlRnrReplayOptions replayOptions;
  replayOptions.rnrPath = std::filesystem::path(request.rnrPath);
  if (!request.svgPathOverride.empty()) {
    replayOptions.svgPathOverride = std::filesystem::path(request.svgPathOverride);
  }
  replayOptions.outputDir = request.outputDir.empty() ? (DiagnosticOutputDir() / "gl_rnr_replay")
                                                      : std::filesystem::path(request.outputDir);
  if (request.captureFrame >= 0) {
    replayOptions.captureFrames.insert(static_cast<std::uint64_t>(request.captureFrame));
    if (request.maxFrame < 0) {
      replayOptions.maxFrame = static_cast<std::uint64_t>(request.captureFrame);
    }
  }
  if (request.captureLeftMouseDown > 0) {
    replayOptions.captureLeftMouseDownOrdinal = request.captureLeftMouseDown;
  }
  if (request.maxFrame >= 0) {
    replayOptions.maxFrame = static_cast<std::uint64_t>(request.maxFrame);
  }
  replayOptions.cropMode = *cropMode;
  replayOptions.pace = request.pace;
  replayOptions.visible = request.visible;
  replayOptions.driveDocumentSpaceInput = request.driveDocumentInput;
  replayOptions.sourcePaneVisible = request.sourcePaneVisible;
  replayOptions.workerDocumentAccessHoldStartFrame = request.workerDocumentHoldStartFrame;
  replayOptions.workerDocumentAccessHoldEndFrame = request.workerDocumentHoldEndFrame;

  std::string error;
  GlReadbackRunner glReadbackRunner = GlReadbackRunner::InProcess;
  if (!SelectGlReadbackRunner(&glReadbackRunner, &error)) {
    return MakeErrorResult(error);
  }

  repro::GlRnrReplayResult replayResult;
  switch (glReadbackRunner) {
    case GlReadbackRunner::InProcess:
      if (!repro::RunGlRnrReplay(replayOptions, &replayResult, &error)) {
        return MakeErrorResult(error);
      }
      break;
    case GlReadbackRunner::BazelRun:
      if (!RunBazelGlRnrReplay(replayOptions, std::chrono::milliseconds(request.timeoutMs),
                               &replayResult, &error)) {
        return MakeErrorResult(error);
      }
      break;
  }

  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"mode", "gl_readback"},
      {"gl_readback_runner", GlReadbackRunnerName(glReadbackRunner)},
      {"rnr_path", request.rnrPath},
      {"svg_path", request.svgPathOverride.empty() ? json(nullptr) : json(request.svgPathOverride)},
      {"output_dir", replayOptions.outputDir.string()},
      {"crop", request.crop},
      {"gl_drive_document_input", replayOptions.driveDocumentSpaceInput},
      {"gl_source_pane_visible", replayOptions.sourcePaneVisible},
      {"capture_count", replayResult.captures.size()},
      {"captures", json::array()},
  };
  for (const repro::GlRnrReplayCapture& captureResult : replayResult.captures) {
    json captureJson{
        {"frame_index", captureResult.frameIndex},
        {"reason", captureResult.reason},
        {"path", captureResult.path.string()},
    };
    if (request.includeImages) {
      AttachPngFile(&out,
                    "replay_rnr_gl_frame_" + std::to_string(captureResult.frameIndex) + "_" +
                        captureResult.reason,
                    captureResult.path, request.capture.embedPngBase64, &captureJson);
    }
    out.body["captures"].push_back(std::move(captureJson));
  }
  out.body["attached_image_count"] = out.images.size();
  return out;
}

std::optional<std::string> ValidateRecordingOptions(int windowWidth, int windowHeight,
                                                    double displayScale, double frameDeltaMs,
                                                    std::string_view svgPath) {
  const double physicalWidth = static_cast<double>(windowWidth) * displayScale;
  const double physicalHeight = static_cast<double>(windowHeight) * displayScale;
  if (windowWidth <= 0 || windowWidth > repro::kMaximumReproDimension || windowHeight <= 0 ||
      windowHeight > repro::kMaximumReproDimension || !std::isfinite(displayScale) ||
      displayScale <= 0.0 || displayScale > repro::kMaximumReproDevicePixelRatio ||
      !std::isfinite(physicalWidth) || !std::isfinite(physicalHeight) || physicalWidth <= 0.0 ||
      physicalHeight <= 0.0 || physicalWidth > repro::kMaximumReproPixelDimension ||
      physicalHeight > repro::kMaximumReproPixelDimension ||
      physicalWidth * physicalHeight > static_cast<double>(repro::kMaximumReproPixels)) {
    return "recording window and display scale exceed the pixel surface budget";
  }
  if (!std::isfinite(frameDeltaMs) || frameDeltaMs <= 0.0 ||
      frameDeltaMs > repro::kMaximumReproDeltaMilliseconds) {
    return "frame_delta_ms must be finite and within the replay timing limit";
  }
  if (svgPath.size() > repro::kMaximumReproSvgPathBytes ||
      svgPath.find('\0') != std::string_view::npos) {
    return "svg_path exceeds the replay metadata path limit";
  }
  return std::nullopt;
}

std::optional<std::size_t> RecordingPixelsPerFrame(const repro::ReproMetadata& metadata) {
  const double physicalWidthValue =
      std::ceil(static_cast<double>(metadata.windowWidth) * metadata.displayScale);
  const double physicalHeightValue =
      std::ceil(static_cast<double>(metadata.windowHeight) * metadata.displayScale);
  if (!std::isfinite(physicalWidthValue) || !std::isfinite(physicalHeightValue) ||
      physicalWidthValue <= 0.0 || physicalHeightValue <= 0.0 ||
      physicalWidthValue > static_cast<double>(std::numeric_limits<std::size_t>::max()) ||
      physicalHeightValue > static_cast<double>(std::numeric_limits<std::size_t>::max())) {
    return std::nullopt;
  }
  const std::size_t physicalWidth = static_cast<std::size_t>(physicalWidthValue);
  const std::size_t physicalHeight = static_cast<std::size_t>(physicalHeightValue);
  if (physicalHeight > std::numeric_limits<std::size_t>::max() / physicalWidth) {
    return std::nullopt;
  }
  return physicalWidth * physicalHeight;
}

struct ResolvedReplaySvgSource {
  std::filesystem::path displayPath;
  std::string contents;
  bool usedEmbeddedSource = false;
};

bool ResolveReplaySvgSource(const std::filesystem::path& rnrPath, std::string_view svgPathOverride,
                            const repro::ReproMetadata& metadata, ResolvedReplaySvgSource* out,
                            std::string* error) {
  if (!svgPathOverride.empty()) {
    out->displayPath = std::filesystem::path(svgPathOverride);
    std::optional<std::string> source = ReadTextFile(out->displayPath);
    if (!source.has_value()) {
      *error = "failed to open SVG for .rnr replay: " + out->displayPath.string();
      return false;
    }
    out->contents = std::move(*source);
    out->usedEmbeddedSource = false;
    return true;
  }

  if (metadata.svgSource.has_value()) {
    out->displayPath = !metadata.svgBasename.empty()
                           ? std::filesystem::path(metadata.svgBasename)
                           : std::filesystem::path(metadata.svgPath).filename();
    if (out->displayPath.empty()) {
      out->displayPath = "embedded.svg";
    }
    out->contents = *metadata.svgSource;
    out->usedEmbeddedSource = true;
    return true;
  }

  std::optional<repro::ReproSvgFile> svgFile = repro::ReadReproSvgFile(rnrPath, metadata.svgPath);
  if (!svgFile.has_value()) {
    *error = "failed to safely open replay-relative SVG: " + metadata.svgPath;
    return false;
  }
  out->displayPath = std::move(svgFile->path);
  out->contents = std::move(svgFile->contents);
  out->usedEmbeddedSource = false;
  return true;
}

std::string_view ReproEventKindName(repro::ReproEvent::Kind kind) {
  switch (kind) {
    case repro::ReproEvent::Kind::MouseDown: return "mdown";
    case repro::ReproEvent::Kind::MouseUp: return "mup";
    case repro::ReproEvent::Kind::KeyDown: return "kdown";
    case repro::ReproEvent::Kind::KeyUp: return "kup";
    case repro::ReproEvent::Kind::Char: return "char";
    case repro::ReproEvent::Kind::Wheel: return "wheel";
    case repro::ReproEvent::Kind::Resize: return "resize";
    case repro::ReproEvent::Kind::Focus: return "focus";
  }

  return "unknown";
}

json ReproEventsJson(std::span<const repro::ReproEvent> events) {
  json out = json::array();
  for (const repro::ReproEvent& event : events) {
    json eventJson{
        {"kind", ReproEventKindName(event.kind)},
        {"mouse_button", event.mouseButton},
        {"key", event.key},
        {"modifiers", event.modifiers},
    };
    if (event.hit.has_value()) {
      eventJson["hit"] = json{
          {"id", event.hit->id},
          {"tag", event.hit->tag},
          {"doc_order_index", event.hit->docOrderIndex},
          {"empty", event.hit->empty},
      };
    } else {
      eventJson["hit"] = nullptr;
    }
    out.push_back(std::move(eventJson));
  }

  return out;
}

std::string_view ReproActionKindName(repro::ReproAction::Kind kind) {
  switch (kind) {
    case repro::ReproAction::Kind::SetActiveTool: return "active_tool";
    case repro::ReproAction::Kind::SetStyleProperty: return "style";
    case repro::ReproAction::Kind::CommitPenPath: return "commit_pen_path";
  }

  return "unknown";
}

json ReproActionsJson(std::span<const repro::ReproAction> actions) {
  json out = json::array();
  for (const repro::ReproAction& action : actions) {
    json actionJson{
        {"kind", ReproActionKindName(action.kind)},
    };
    if (!action.tool.empty()) {
      actionJson["tool"] = action.tool;
    }
    if (!action.propertyName.empty()) {
      actionJson["property"] = action.propertyName;
      actionJson["value"] = action.propertyValue;
    }
    out.push_back(std::move(actionJson));
  }
  return out;
}

}  // namespace

ToolCallResult EditorControlSession::startRnrRecording(const json& arguments) {
  std::string error;
  if (!ensureDocumentLoaded(&error)) {
    return MakeErrorResult(error);
  }
  (void)drainPendingWritebacks();
  if (rnrRecording_.active) {
    return MakeErrorResult("an .rnr recording is already active");
  }

  std::string outputPath;
  std::string svgPath;
  int windowWidth = canvasWidth_;
  int windowHeight = canvasHeight_;
  double displayScale = devicePixelRatio_;
  double frameDeltaMs = 1000.0 / 60.0;
  if (!ReadOptionalString(arguments, "output_path", "", &outputPath, &error) ||
      !ReadOptionalString(arguments, "svg_path", currentSourcePath_, &svgPath, &error) ||
      !ReadOptionalInt(arguments, "window_width", canvasWidth_, &windowWidth, &error) ||
      !ReadOptionalInt(arguments, "window_height", canvasHeight_, &windowHeight, &error) ||
      !ReadOptionalDouble(arguments, "display_scale", devicePixelRatio_, &displayScale, &error) ||
      !ReadOptionalDouble(arguments, "frame_delta_ms", 1000.0 / 60.0, &frameDeltaMs, &error)) {
    return MakeErrorResult(error);
  }
  if (const std::optional<std::string> validationError = ValidateRecordingOptions(
          windowWidth, windowHeight, displayScale, frameDeltaMs, svgPath)) {
    return MakeErrorResult(*validationError);
  }
  if (svgPath.empty() || svgPath == "<memory>") {
    svgPath = "embedded.svg";
  }

  rnrRecording_ = RnrRecordingState{};
  rnrRecording_.active = true;
  if (!outputPath.empty()) {
    rnrRecording_.outputPath = std::filesystem::path(outputPath);
  }
  rnrRecording_.frameDeltaMs = frameDeltaMs;
  rnrRecording_.file.metadata.svgPath = svgPath;
  rnrRecording_.file.metadata.svgBasename = std::filesystem::path(svgPath).filename().string();
  rnrRecording_.file.metadata.svgContentHash = ReproContentHash(currentSourceText_);
  rnrRecording_.file.metadata.svgSource = currentSourceText_;
  rnrRecording_.file.metadata.windowWidth = windowWidth;
  rnrRecording_.file.metadata.windowHeight = windowHeight;
  rnrRecording_.file.metadata.displayScale = displayScale;

  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"active", true},
      {"output_path", outputPath.empty() ? nullptr : json(outputPath)},
      {"svg_path", rnrRecording_.file.metadata.svgPath},
      {"svg_basename", rnrRecording_.file.metadata.svgBasename},
      {"svg_hash", rnrRecording_.file.metadata.svgContentHash},
      {"embedded_svg_source", rnrRecording_.file.metadata.svgSource.has_value()},
      {"frame_count", rnrRecording_.file.frames.size()},
  };
  return out;
}

ToolCallResult EditorControlSession::stopRnrRecording(const json& arguments) {
  if (!rnrRecording_.active) {
    return MakeErrorResult("no .rnr recording is active");
  }

  std::string error;
  std::string outputPath;
  bool writeFile = true;
  if (!ReadOptionalString(arguments, "output_path", "", &outputPath, &error) ||
      !ReadOptionalBool(arguments, "write_file", true, &writeFile, &error)) {
    return MakeErrorResult(error);
  }

  std::optional<std::filesystem::path> path = rnrRecording_.outputPath;
  if (!outputPath.empty()) {
    path = std::filesystem::path(outputPath);
  }

  const std::size_t frameCount = rnrRecording_.file.frames.size();
  bool wroteFile = false;
  if (writeFile) {
    if (!path.has_value()) {
      return MakeErrorResult(
          "stop_rnr_recording requires output_path when the recording was "
          "started without one");
    }
    if (!repro::WriteReproFile(*path, rnrRecording_.file)) {
      return MakeErrorResult("failed to write .rnr file: " + path->string());
    }
    wroteFile = true;
  }

  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"active", false},
      {"frame_count", frameCount},
      {"wrote_file", wroteFile},
      {"output_path", path.has_value() ? json(path->string()) : nullptr},
  };
  rnrRecording_ = RnrRecordingState{};
  return out;
}

ToolCallResult EditorControlSession::rnrRecordingState(const json&) const {
  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"active", rnrRecording_.active},
      {"frame_count", rnrRecording_.file.frames.size()},
      {"output_path",
       rnrRecording_.outputPath.has_value() ? json(rnrRecording_.outputPath->string()) : nullptr},
      {"svg_path", rnrRecording_.file.metadata.svgPath},
      {"svg_basename", rnrRecording_.file.metadata.svgBasename},
      {"svg_hash", rnrRecording_.file.metadata.svgContentHash},
      {"embedded_svg_source", rnrRecording_.file.metadata.svgSource.has_value()},
  };
  return out;
}

ToolCallResult EditorControlSession::replayRnr(const json& arguments) {
  std::string error;
  std::string rnrPathString;
  std::string svgPathOverride;
  bool renderEachFrame = true;
  bool simulateEditorShellFrameLoop = false;
  bool glReadback = false;
  bool includeGlImages = true;
  bool glVisible = false;
  bool glPace = true;
  bool glDriveDocumentInput = false;
  bool glSourcePaneVisible = false;
  int glCaptureFrame = -1;
  int glCaptureLeftMouseDown = 0;
  int glMaxFrame = -1;
  int glTimeoutMs = 120000;
  int glWorkerDocumentHoldStartFrame = -1;
  int glWorkerDocumentHoldEndFrame = -1;
  std::string glCrop = "full";
  std::string glOutputDir;
  bool includeFrameResults = true;
  bool includeDisplayDiff = false;
  int maxFrameResults = kMaximumRetainedReplayFrameResults;
  int stopAfterMouseUps = 0;
  CaptureOptions capture;
  if (!ReadRequiredString(arguments, "rnr_path", &rnrPathString, &error) ||
      !ReadOptionalString(arguments, "svg_path", "", &svgPathOverride, &error) ||
      !ReadOptionalBool(arguments, "render_each_frame", true, &renderEachFrame, &error) ||
      !ReadOptionalBool(arguments, "simulate_editor_shell_frame_loop", false,
                        &simulateEditorShellFrameLoop, &error) ||
      !ReadOptionalBool(arguments, "gl_readback", false, &glReadback, &error) ||
      !ReadOptionalBool(arguments, "include_gl_images", true, &includeGlImages, &error) ||
      !ReadOptionalBool(arguments, "gl_visible", false, &glVisible, &error) ||
      !ReadOptionalBool(arguments, "gl_pace", true, &glPace, &error) ||
      !ReadOptionalBool(arguments, "gl_drive_document_input", false, &glDriveDocumentInput,
                        &error) ||
      !ReadOptionalBool(arguments, "gl_source_pane_visible", false, &glSourcePaneVisible, &error) ||
      !ReadOptionalInt(arguments, "gl_capture_frame", -1, &glCaptureFrame, &error) ||
      !ReadOptionalInt(arguments, "gl_capture_left_mousedown", 0, &glCaptureLeftMouseDown,
                       &error) ||
      !ReadOptionalInt(arguments, "gl_max_frame", -1, &glMaxFrame, &error) ||
      !ReadGlReplayTimingOptions(arguments, &glTimeoutMs, &glWorkerDocumentHoldStartFrame,
                                 &glWorkerDocumentHoldEndFrame, &error) ||
      !ReadOptionalString(arguments, "gl_crop", "full", &glCrop, &error) ||
      !ReadOptionalString(arguments, "gl_output_dir", "", &glOutputDir, &error) ||
      !ReadOptionalBool(arguments, "include_frame_results", true, &includeFrameResults, &error) ||
      !ReadOptionalBool(arguments, "include_display_diff", false, &includeDisplayDiff, &error) ||
      !ReadOptionalInt(arguments, "max_frame_results", kMaximumRetainedReplayFrameResults,
                       &maxFrameResults, &error) ||
      !ReadOptionalInt(arguments, "stop_after_mouse_ups", 0, &stopAfterMouseUps, &error) ||
      !ReadCaptureOptions(arguments, false, &capture, &error)) {
    return MakeErrorResult(error);
  }
  if (maxFrameResults < 0 || maxFrameResults > kMaximumRetainedReplayFrameResults) {
    return MakeErrorResult("max_frame_results exceeds the replay response limit");
  }

  if (glReadback) {
    return ReplayGlRnr(GlReplayRequest{
        .rnrPath = rnrPathString,
        .svgPathOverride = svgPathOverride,
        .crop = glCrop,
        .outputDir = glOutputDir,
        .includeImages = includeGlImages,
        .visible = glVisible,
        .pace = glPace,
        .driveDocumentInput = glDriveDocumentInput,
        .sourcePaneVisible = glSourcePaneVisible,
        .captureFrame = glCaptureFrame,
        .captureLeftMouseDown = glCaptureLeftMouseDown,
        .maxFrame = glMaxFrame,
        .timeoutMs = glTimeoutMs,
        .workerDocumentHoldStartFrame = glWorkerDocumentHoldStartFrame,
        .workerDocumentHoldEndFrame = glWorkerDocumentHoldEndFrame,
        .capture = capture,
    });
  }
  const std::filesystem::path rnrPath(rnrPathString);
  std::optional<repro::ReproFile> replay = repro::ReadReproFile(rnrPath);
  if (!replay.has_value()) {
    return MakeErrorResult("failed to read .rnr file: " + rnrPathString);
  }

  ResolvedReplaySvgSource resolvedSvg;
  if (!ResolveReplaySvgSource(rnrPath, svgPathOverride, replay->metadata, &resolvedSvg, &error)) {
    return MakeErrorResult(error);
  }
  const std::filesystem::path& svgDisplayPath = resolvedSvg.displayPath;
  const std::string& initialSource = resolvedSvg.contents;
  const bool usedEmbeddedSvgSource = resolvedSvg.usedEmbeddedSource;

  LoadOptions loadOptions;
  loadOptions.canvasWidth =
      replay->metadata.windowWidth > 0 ? replay->metadata.windowWidth : kDefaultCanvasWidth;
  loadOptions.canvasHeight =
      replay->metadata.windowHeight > 0 ? replay->metadata.windowHeight : kDefaultCanvasHeight;
  loadOptions.devicePixelRatio =
      replay->metadata.displayScale > 0.0 ? replay->metadata.displayScale : 1.0;
  loadOptions.renderAfterLoad = false;
  ToolCallResult load = loadSvgSource(initialSource, loadOptions, svgDisplayPath.string());
  if (load.isError || !load.body.value("ok", false)) {
    return load;
  }

  ViewportState viewport;
  viewport.devicePixelRatio = loadOptions.devicePixelRatio;
  viewport.paneOrigin = Vector2d::Zero();
  viewport.paneSize = Vector2d(static_cast<double>(loadOptions.canvasWidth),
                               static_cast<double>(loadOptions.canvasHeight));
  viewport.documentViewBox = DocumentViewBoxOr(
      app_.document().document(),
      Box2d::FromXYWH(0.0, 0.0, loadOptions.canvasWidth, loadOptions.canvasHeight));
  viewport.resetTo100Percent();
  for (const repro::ReproFrame& frame : replay->frames) {
    if (frame.viewport.has_value()) {
      ApplyReproViewport(&viewport, *frame.viewport);
      break;
    }
  }
  (void)syncCanvasSize(viewport);
  app_.flushFrame();

  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"rnr_path", rnrPathString},
      {"svg_path", svgDisplayPath.string()},
      {"embedded_svg_source", usedEmbeddedSvgSource},
      {"svg_hash", replay->metadata.svgContentHash},
      {"frame_count", replay->frames.size()},
      {"rendered_frame_count", 0},
      {"mouse_up_count", 0},
      {"stopped_early", false},
      {"frames", json::array()},
  };

  repro::ReplayExecutionResourceBudget executionBudget;
  repro::ReplayHeldMutationKeyState heldMutationKeys;
  const auto reserveFrame = [&](const repro::ReproFrame& frame) {
    const Vector2i frameSize = viewport.desiredCanvasSize();
    if (frameSize.x <= 0 || frameSize.y <= 0) {
      error =
          "replay frame has an invalid pixel surface before frame " + std::to_string(frame.index);
      return false;
    }
    const std::size_t width = static_cast<std::size_t>(frameSize.x);
    const std::size_t height = static_cast<std::size_t>(frameSize.y);
    if (height > std::numeric_limits<std::size_t>::max() / width ||
        !executionBudget.reserveFrame(width * height)) {
      error = "replay execution frame budget exceeded before frame " + std::to_string(frame.index);
      return false;
    }
    return true;
  };
  const auto reserveAction = [&](const repro::ReproFrame& frame, const repro::ReproAction& action) {
    const std::size_t selectedElementCount = app_.selectedElements().size();
    const repro::ReplaySemanticActionCost cost = repro::EstimateReplaySemanticActionCost(
        action, currentSourceText_.size(), selectedElementCount);
    if (!executionBudget.reserveAction(cost)) {
      error = "replay semantic action resource budget exceeded before frame " +
              std::to_string(frame.index);
      return false;
    }
    return true;
  };
  const auto reserveInput = [&](const repro::ReproFrame& frame, std::size_t elementCount) {
    const std::size_t selectedElementCount = app_.selectedElements().size();
    const std::size_t heldRepeatSourceRewriteUnits = heldMutationKeys.advanceFrame(frame);
    const repro::ReplayInputFrameCost cost =
        repro::EstimateReplayInputFrameCost(frame, currentSourceText_.size(), selectedElementCount,
                                            elementCount, heldRepeatSourceRewriteUnits);
    if (!executionBudget.reserveInput(cost)) {
      error = "replay input mutation resource budget exceeded before frame " +
              std::to_string(frame.index);
      return false;
    }
    return true;
  };

  const auto dispatchActions = [&](const repro::ReproFrame& frame) {
    for (const auto& action : frame.actions) {
      if (!reserveAction(frame, action)) {
        return false;
      }
      if (!applyReproAction(action, &error)) {
        error = "action failed while replaying .rnr frame " + std::to_string(frame.index) + ": " +
                error;
        return false;
      }
    }
    if (!frame.actions.empty()) {
      (void)app_.flushFrame();
      syncSourceTextFromDocumentIfChanged();
    }
    return true;
  };

  int mouseUpCount = 0;
  int leftMouseDownCount = 0;
  const auto dispatchButtons = [&](const repro::ReproFrame& frame, const Vector2d& mouseDoc,
                                   MouseModifiers modifiers) {
    bool dispatched = false;
    for (const auto& event : frame.events) {
      if (!IsLeftButtonTransition(event)) {
        continue;
      }
      if (event.kind == repro::ReproEvent::Kind::MouseDown) {
        replayMouseDown(mouseDoc, modifiers);
        ++leftMouseDownCount;
      } else {
        replayMouseUp(mouseDoc, modifiers);
        ++mouseUpCount;
      }
      dispatched = true;
    }
    return dispatched;
  };

  if (simulateEditorShellFrameLoop) {
    out.body["mode"] = "editor_shell_frame_loop";

    bool leftButtonHeld = false;
    int processedFrameCount = 0;
    int skippedIdleFrameCount = 0;
    int renderedFrameCount = 0;
    int storedFrameResults = 0;
    PresentationRenderScheduler renderScheduler;

    // INVARIANT: The worker can hold document write access until cancellation settles.
    // Busy frames must use the values captured before submission, including for input budgets.
    std::size_t submittedElementCount = 0;
    Box2d presentedViewBox = viewport.documentViewBox;
    Vector2i presentedCanvasSize = viewport.desiredCanvasSize();
    json presentedSelection = nullptr;

    const auto pollRenderResult = [&]() {
      std::optional<RenderResult> result = renderWorker_.pollResult();
      if (!result.has_value()) {
        return false;
      }

      recordDisplayFrame(*result);
      renderScheduler.noteRenderCompleted(result->version, renderWorker_.lastDocumentCanvasSize(),
                                          result->rasterViewport);
      ++renderedFrameCount;
      return true;
    };

    const auto maybeRequestGuiRender = [&](bool storeFrame) {
      if (renderWorker_.isBusyOrHasUnpolledResult() || !app_.hasDocument()) {
        return false;
      }

      (void)syncCanvasSize(viewport);
      (void)app_.flushFrame();

      const auto& document = app_.document().document();
      const Vector2i currentCanvasSize = document.canvasSize();
      if (storeFrame) {
        presentedCanvasSize = currentCanvasSize;
        presentedViewBox =
            DocumentViewBoxOr(document, Box2d::FromXYWH(0.0, 0.0, canvasWidth_, canvasHeight_));
        presentedSelection = selectedElementJson();
      }
      if (viewport.paneSize.x <= 0.0 || viewport.paneSize.y <= 0.0) {
        return false;
      }

      const EditorRasterViewport currentRasterViewport = viewport.rasterViewport();
      const std::uint64_t currentVersion = app_.document().currentFrameVersion();
      const std::optional<SelectTool::ActiveDragPreview> dragPreview =
          selectTool_->activeDragPreview();
      const Entity selectedEntity = SelectedGraphicsEntity(app_);
      const PresentationRenderScheduleDecision schedule = renderScheduler.evaluate(
          displayPresentation_, PresentationRenderScheduleInput{
                                    .selectedEntity = selectedEntity,
                                    .activeDragPreview = dragPreview,
                                    .currentVersion = currentVersion,
                                    .currentCanvasSize = currentCanvasSize,
                                    .currentRasterViewport = currentRasterViewport,
                                });
      if (!schedule.shouldRequestRender()) {
        return false;
      }

      RenderRequest request(renderer_, app_.document().document());
      request.captureCpuSnapshot = true;
      request.version = currentVersion;
      request.rasterViewport = currentRasterViewport;
      request.documentGeneration = app_.document().documentGeneration();
      request.selectedElements = app_.selectedElements();
      request.geometryRevision = app_.document().nonTransformRevision();
      request.fontResourceRevision = app_.document().fontResourceRevision();
      request.structuralRemap = app_.document().consumePendingStructuralRemap();
      if (app_.selectedElement().has_value()) {
        request.selection = *app_.selectedElement();
      }
      request.selectedEntity = selectedEntity;
      if (schedule.dragPreview.has_value()) {
        request.dragPreview = *schedule.dragPreview;
      }
      submittedElementCount = document.elementCount();
      renderWorker_.requestRender(request);
      return true;
    };

    const auto replayStart = std::chrono::steady_clock::now();
    // INVARIANT: Every input handoff and the final drain share one deadline.
    const auto workerWaitDeadline = replayStart + kWorkerWaitLimit;

    for (const repro::ReproFrame& frame : replay->frames) {
      const auto targetTime =
          replayStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(frame.timestampSeconds));
      while (std::chrono::steady_clock::now() < targetTime) {
        (void)pollRenderResult();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }

      ++processedFrameCount;
      const bool polledAtFrameStart = pollRenderResult();
      if (frame.viewport.has_value()) {
        ApplyReproViewport(&viewport, *frame.viewport);
      }
      if (!reserveFrame(frame)) {
        return MakeErrorResult(error);
      }

      const bool nowHeld = (frame.mouseButtonMask & 1) != 0;
      const bool heldAcrossFrames = nowHeld && leftButtonHeld;
      const bool hasInput = !frame.actions.empty() ||
                            std::ranges::any_of(frame.events, IsLeftButtonTransition) ||
                            (heldAcrossFrames && replayPointerIsDragging());

      // INVARIANT: A recorded input frame must finish before advancing. Dropping a release or
      // action during cancellation can leave a gesture open or reorder a source mutation.
      const bool cancelledForInput = hasInput && renderWorker_.isBusy();
      if (cancelledForInput) {
        renderWorker_.cancelInFlight();
        if (!waitUntilIdle(&error, workerWaitDeadline)) {
          return MakeErrorResult(error + " before replay frame " + std::to_string(frame.index));
        }
      }
      if (!renderWorker_.isBusy()) {
        (void)drainPendingWritebacks();
        if (hasInput) {
          (void)syncCanvasSize(viewport);
        }
        (void)app_.flushFrame();
      }

      const Vector2d mouseDoc = ReplayDocumentPoint(frame, viewport);
      if (!dispatchActions(frame)) {
        return MakeErrorResult(error);
      }
      const auto elementCount = renderWorker_.isBusy() ? submittedElementCount
                                                       : app_.document().document().elementCount();
      if (!reserveInput(frame, elementCount)) {
        return MakeErrorResult(error);
      }

      const MouseModifiers modifiers = ReplayModifiers(frame, viewport);
      const int previousMouseDownCount = leftMouseDownCount;
      dispatchButtons(frame, mouseDoc, modifiers);
      if (heldAcrossFrames && replayPointerIsDragging()) {
        replayMouseMove(mouseDoc, /*buttonHeld=*/true, modifiers);
      }
      if (hasInput) {
        (void)app_.flushFrame();
      }

      leftButtonHeld = nowHeld;
      const bool storeFrame = includeFrameResults && storedFrameResults < maxFrameResults;
      const bool requested = maybeRequestGuiRender(storeFrame);
      if (storeFrame) {
        const DisplayFrameSnapshot presentedFrame = currentDisplayFrame();
        const auto presentedBitmap = displayTextures_.composeDisplayFrame(
            presentedFrame, presentedViewBox, presentedCanvasSize);

        json frameJson{
            {"frame_index", frame.index},
            {"mouse_doc", VectorToJson(mouseDoc)},
            {"actions", ReproActionsJson(frame.actions)},
            {"events", ReproEventsJson(frame.events)},
            {"had_action", !frame.actions.empty()},
            {"left_mouse_down_ordinal",
             leftMouseDownCount > previousMouseDownCount ? leftMouseDownCount : 0},
            {"worker_busy_after_frame", renderWorker_.isBusy()},
            {"pending_click",
             leftMouseDownCount > 0
                 ? json{{"left_mouse_down_ordinal", leftMouseDownCount}, {"dispatched", true}}
                 : json(nullptr)},
            {"polled_render_result_at_frame_start", polledAtFrameStart},
            {"pre_input_render_requested", !hasInput && requested},
            {"post_input_render_requested", hasInput && requested},
            {"cancelled_render_for_pending_click", cancelledForInput},
            {"selection", presentedSelection},
            {"presented_frame", DisplayFrameJson(presentedFrame)},
            {"presented_frame_bitmap",
             presentedBitmap.has_value() ? BitmapSummary(*presentedBitmap) : json(nullptr)},
        };

        out.body["frames"].push_back(std::move(frameJson));
        ++storedFrameResults;
      }

      if (stopAfterMouseUps > 0 && mouseUpCount >= stopAfterMouseUps) {
        out.body["stopped_early"] = true;
        break;
      }
    }

    if (!waitUntilIdle(&error, workerWaitDeadline)) {
      return MakeErrorResult(error);
    }
    (void)drainPendingWritebacks();
    (void)app_.flushFrame();
    // A drawing tool edits the document without a writeback, so read its source back here, as the
    // direct loop does each frame; otherwise `get_svg_source` returns the text from before replay.
    syncSourceTextFromDocumentIfChanged();

    out.body["processed_frame_count"] = processedFrameCount;
    out.body["skipped_idle_frame_count"] = skippedIdleFrameCount;
    out.body["rendered_frame_count"] = renderedFrameCount;
    out.body["stored_frame_result_count"] = storedFrameResults;
    out.body["mouse_up_count"] = mouseUpCount;
    out.body["left_mouse_down_count"] = leftMouseDownCount;
    out.body["final_selection"] = selectedElementJson();
    out.body["attached_image_count"] = out.images.size();
    return out;
  }

  bool leftButtonHeld = false;
  int processedFrameCount = 0;
  int skippedIdleFrameCount = 0;
  int renderedFrameCount = 0;
  int storedFrameResults = 0;
  for (const repro::ReproFrame& frame : replay->frames) {
    bool frameNeedsRender = drainPendingWritebacks();
    const bool nowHeld = (frame.mouseButtonMask & 1) != 0;
    const bool viewportUnchanged =
        !frame.viewport.has_value() || ReproViewportMatches(viewport, *frame.viewport);
    if (frame.viewport.has_value()) {
      ApplyReproViewport(&viewport, *frame.viewport);
      frameNeedsRender |= syncCanvasSize(viewport);
    }
    if (!reserveFrame(frame)) {
      return MakeErrorResult(error);
    }

    if (!frameNeedsRender && !nowHeld && !leftButtonHeld && frame.actions.empty() &&
        frame.events.empty() && viewportUnchanged) {
      if (!reserveInput(frame, app_.document().document().elementCount())) {
        return MakeErrorResult(error);
      }
      ++skippedIdleFrameCount;
      continue;
    }
    ++processedFrameCount;

    const Vector2d mouseDoc = ReplayDocumentPoint(frame, viewport);
    if (!dispatchActions(frame) ||
        !reserveInput(frame, app_.document().document().elementCount())) {
      return MakeErrorResult(error);
    }
    frameNeedsRender |= !frame.actions.empty();
    const MouseModifiers modifiers = ReplayModifiers(frame, viewport);
    frameNeedsRender |= dispatchButtons(frame, mouseDoc, modifiers);

    if (nowHeld && leftButtonHeld) {
      replayMouseMove(mouseDoc, /*buttonHeld=*/true, modifiers);
      frameNeedsRender = true;
    }
    leftButtonHeld = nowHeld;
    frameNeedsRender |= app_.flushFrame();
    syncSourceTextFromDocumentIfChanged();

    if (renderEachFrame && frameNeedsRender) {
      const DisplayFrameSnapshot displayBeforeRender = currentDisplayFrame();
      const Box2d viewBox = DocumentViewBoxOr(
          app_.document().document(), Box2d::FromXYWH(0.0, 0.0, canvasWidth_, canvasHeight_));
      const std::optional<svg::RendererBitmap> displayBeforeRenderBitmap =
          includeDisplayDiff
              ? displayTextures_.composeDisplayFrame(displayBeforeRender, viewBox,
                                                     app_.document().document().canvasSize())
              : std::nullopt;
      std::vector<CapturedRenderResult> renderResults;
      if (!renderCurrentFrame(&renderResults, &error)) {
        return MakeErrorResult("render failed while replaying .rnr frame " +
                               std::to_string(frame.index) + ": " + error);
      }
      ++renderedFrameCount;
      if (includeFrameResults && storedFrameResults < maxFrameResults) {
        const DisplayFrameSnapshot* finalDisplayFrame = nullptr;
        for (const CapturedRenderResult& result : renderResults) {
          finalDisplayFrame = &result.displayFrame;
        }
        std::optional<svg::RendererBitmap> finalDisplayBitmap;
        if (finalDisplayFrame != nullptr) {
          finalDisplayBitmap = displayTextures_.composeDisplayFrame(
              *finalDisplayFrame, viewBox, app_.document().document().canvasSize());
        }

        json frameJson{
            {"frame_index", frame.index},
            {"mouse_doc", VectorToJson(mouseDoc)},
            {"actions", ReproActionsJson(frame.actions)},
            {"events", ReproEventsJson(frame.events)},
            {"selection", selectedElementJson()},
            {"display_before_render", DisplayFrameJson(displayBeforeRender)},
            {"eventual_final_presented_frame",
             finalDisplayFrame != nullptr ? DisplayFrameJson(*finalDisplayFrame) : json(nullptr)},
            {"eventual_final_presented_frame_bitmap",
             finalDisplayBitmap.has_value() ? BitmapSummary(*finalDisplayBitmap) : json(nullptr)},
            {"stages", RenderResultsJson(renderResults, &out, capture,
                                         "replay_rnr/frame_" + std::to_string(frame.index))},
        };
        if (includeDisplayDiff && finalDisplayBitmap.has_value()) {
          json diff = BitmapDiffSummary(displayBeforeRenderBitmap, *finalDisplayBitmap);
          AddBitmapDiffArtifacts(
              &diff, displayBeforeRenderBitmap, *finalDisplayBitmap,
              "replay_rnr_frame_" + std::to_string(frame.index) + "_display_before_render");
          frameJson["display_before_render_diff_from_final"] = std::move(diff);
        }
        out.body["frames"].push_back(std::move(frameJson));
        ++storedFrameResults;
      }
    }

    if (stopAfterMouseUps > 0 && mouseUpCount >= stopAfterMouseUps) {
      out.body["stopped_early"] = true;
      break;
    }
  }

  if (!renderEachFrame) {
    std::vector<CapturedRenderResult> renderResults;
    if (!renderCurrentFrame(&renderResults, &error)) {
      return MakeErrorResult("final render failed after .rnr replay: " + error);
    }
    ++renderedFrameCount;
    if (includeFrameResults && storedFrameResults < maxFrameResults) {
      out.body["frames"].push_back(json{
          {"frame_index", nullptr},
          {"mouse_doc", nullptr},
          {"selection", selectedElementJson()},
          {"stages", RenderResultsJson(renderResults, &out, capture, "replay_rnr/final")},
      });
    }
  }

  out.body["processed_frame_count"] = processedFrameCount;
  out.body["skipped_idle_frame_count"] = skippedIdleFrameCount;
  out.body["rendered_frame_count"] = renderedFrameCount;
  out.body["stored_frame_result_count"] = storedFrameResults;
  out.body["mouse_up_count"] = mouseUpCount;
  out.body["final_selection"] = selectedElementJson();
  out.body["attached_image_count"] = out.images.size();
  return out;
}

void EditorControlSession::appendRnrFrame(const Vector2d& documentPoint, int mouseButtonMask,
                                          int modifierMask, std::vector<repro::ReproEvent> events) {
  if (!rnrRecording_.active || !recordingCanAppendFrames(1)) {
    return;
  }

  const Vector2d screenPoint = currentRecordingScreenPoint(documentPoint);
  repro::ReproFrame frame;
  frame.index = rnrRecording_.nextFrameIndex++;
  frame.timestampSeconds = rnrRecording_.timestampSeconds;
  frame.deltaMs = rnrRecording_.frameDeltaMs;
  frame.mouseX = screenPoint.x;
  frame.mouseY = screenPoint.y;
  frame.mouseDocX = documentPoint.x;
  frame.mouseDocY = documentPoint.y;
  frame.mouseButtonMask = mouseButtonMask;
  frame.modifiers = modifierMask;
  frame.viewport = currentReproViewport();
  frame.events = std::move(events);
  rnrRecording_.file.frames.push_back(std::move(frame));
  rnrRecording_.timestampSeconds += rnrRecording_.frameDeltaMs / 1000.0;
}

void EditorControlSession::appendRnrActionFrame(repro::ReproAction action) {
  if (!rnrRecording_.active || !recordingCanAppendFrames(1)) {
    return;
  }

  const repro::ReproViewport viewport = currentReproViewport();
  const Vector2d documentPoint(viewport.panDocX, viewport.panDocY);
  const Vector2d screenPoint = currentRecordingScreenPoint(documentPoint);

  repro::ReproFrame frame;
  frame.index = rnrRecording_.nextFrameIndex++;
  frame.timestampSeconds = rnrRecording_.timestampSeconds;
  frame.deltaMs = rnrRecording_.frameDeltaMs;
  frame.mouseX = screenPoint.x;
  frame.mouseY = screenPoint.y;
  frame.mouseDocX = documentPoint.x;
  frame.mouseDocY = documentPoint.y;
  frame.mouseButtonMask = 0;
  frame.modifiers = 0;
  frame.viewport = viewport;
  frame.actions.push_back(std::move(action));
  rnrRecording_.file.frames.push_back(std::move(frame));
  rnrRecording_.timestampSeconds += rnrRecording_.frameDeltaMs / 1000.0;
}

bool EditorControlSession::recordingCanAppendFrames(std::size_t frameCount) const {
  if (!rnrRecording_.active || frameCount == 0) {
    return true;
  }
  if (rnrRecording_.file.frames.size() > repro::kMaximumReproPlaybackFrames ||
      frameCount > repro::kMaximumReproPlaybackFrames - rnrRecording_.file.frames.size()) {
    return false;
  }
  const std::optional<std::size_t> pixelsPerFrame =
      RecordingPixelsPerFrame(rnrRecording_.file.metadata);
  if (!pixelsPerFrame.has_value()) {
    return false;
  }
  const std::size_t maximumPixelFrames =
      std::min(repro::kMaximumParsedReproPixelFrames,
               repro::ReplayExecutionResourceBudget::kMaximumPixelFrames);
  const std::size_t totalFrames = rnrRecording_.file.frames.size() + frameCount;
  if (*pixelsPerFrame > maximumPixelFrames / totalFrames) {
    return false;
  }
  const double lastTimestamp =
      rnrRecording_.timestampSeconds +
      static_cast<double>(frameCount - 1u) * rnrRecording_.frameDeltaMs / 1000.0;
  return std::isfinite(lastTimestamp) && lastTimestamp <= repro::kMaximumReproDurationSeconds;
}

repro::ReproViewport EditorControlSession::currentReproViewport() const {
  const Box2d fallback = Box2d::FromXYWH(0.0, 0.0, canvasWidth_, canvasHeight_);
  const Box2d viewBox =
      app_.hasDocument() ? DocumentViewBoxOr(app_.document().document(), fallback) : fallback;
  const Vector2d viewBoxSize = viewBox.size();
  const double deviceScaleX =
      viewBoxSize.x > 0.0 ? static_cast<double>(canvasWidth_) / viewBoxSize.x : 1.0;
  const double zoom = devicePixelRatio_ > 0.0 ? deviceScaleX / devicePixelRatio_ : deviceScaleX;
  const Vector2d paneSize(viewBoxSize.x * zoom, viewBoxSize.y * zoom);
  const Vector2d panDoc = (viewBox.topLeft + viewBox.bottomRight) * 0.5;
  const Vector2d panScreen = paneSize * 0.5;

  repro::ReproViewport viewport;
  viewport.paneOriginX = 0.0;
  viewport.paneOriginY = 0.0;
  viewport.paneSizeW = paneSize.x;
  viewport.paneSizeH = paneSize.y;
  viewport.devicePixelRatio = devicePixelRatio_;
  viewport.zoom = zoom;
  viewport.panDocX = panDoc.x;
  viewport.panDocY = panDoc.y;
  viewport.panScreenX = panScreen.x;
  viewport.panScreenY = panScreen.y;
  viewport.viewBoxX = viewBox.topLeft.x;
  viewport.viewBoxY = viewBox.topLeft.y;
  viewport.viewBoxW = viewBox.width();
  viewport.viewBoxH = viewBox.height();
  return viewport;
}

Vector2d EditorControlSession::currentRecordingScreenPoint(const Vector2d& documentPoint) const {
  const repro::ReproViewport viewport = currentReproViewport();
  const Vector2d panDoc(viewport.panDocX, viewport.panDocY);
  const Vector2d panScreen(viewport.panScreenX, viewport.panScreenY);
  return panScreen + (documentPoint - panDoc) * viewport.zoom;
}

bool EditorControlSession::setActiveToolForReplay(std::string_view tool, std::string* error) {
  const std::optional<ToolId> next = ToolIdForReplayName(tool);
  if (!next.has_value()) {
    *error = "tool must be " + ReplayToolNameListText();
    return false;
  }
  // INVARIANT: Finalize the old tool before switching so its draft does not outlive it.
  if (*next != activeReplayTool_) {
    finishGenericToolDraft();
  }
  if (*next != ToolId::Pen && activeReplayTool_ == ToolId::Pen) {
    endPenDraft();
  }
  if (*next != ToolId::Text && activeReplayTool_ == ToolId::Text) {
    commitTextSession();
  }
  activeReplayTool_ = *next;
  return true;
}

void EditorControlSession::endPenDraft() {
  if (penTool_.finishDraft(app_)) {
    (void)app_.flushFrame();
    syncSourceTextFromDocumentIfChanged();
  }
}

const Tool* EditorControlSession::genericReplayTool() const {
  switch (activeReplayTool_) {
    case ToolId::Rectangle: return &rectangleTool_;
    case ToolId::Ellipse: return &ellipseTool_;
    case ToolId::Line: return &lineTool_;
    default: return nullptr;
  }
}

Tool* EditorControlSession::genericReplayTool() {
  return const_cast<Tool*>(std::as_const(*this).genericReplayTool());
}

bool EditorControlSession::replayPointerIsDragging() const {
  const Tool* const tool = genericReplayTool();
  return selectTool_->isDragging() || penTool_.isDraggingAnchor() ||
         (tool != nullptr && tool->hasActiveDrag());
}

void EditorControlSession::finishGenericToolDraft() {
  Tool* const tool = genericReplayTool();
  if (tool != nullptr && tool->finishDraft(app_)) {
    (void)app_.flushFrame();
    syncSourceTextFromDocumentIfChanged();
  }
}

void EditorControlSession::commitTextSession() {
  if (textTool_.commit(app_)) {
    (void)app_.flushFrame();
    syncSourceTextFromDocumentIfChanged();
  }
}

bool EditorControlSession::toolSessionIsLive() const {
  const Tool* const tool = genericReplayTool();
  return penTool_.ownsKeyboard() || textTool_.ownsKeyboard() ||
         (tool != nullptr && tool->ownsKeyboard());
}

void EditorControlSession::endLiveToolSession() {
  finishGenericToolDraft();
  endPenDraft();
  commitTextSession();
}

bool EditorControlSession::applyStylePropertyForReplay(std::string_view propertyName,
                                                       std::string_view propertyValue) {
  if (propertyName == "fill") {
    app_.setActiveFill(propertyValue);
  } else if (propertyName == "stroke") {
    app_.setActiveStroke(propertyValue);
  } else if (propertyName == "stroke-width") {
    (void)app_.setActiveStrokeWidthFromText(propertyValue);
  }

  return app_.setStylePropertyOnSelection(propertyName, propertyValue);
}

bool EditorControlSession::applyReproAction(const repro::ReproAction& action, std::string* error) {
  switch (action.kind) {
    case repro::ReproAction::Kind::SetActiveTool: return setActiveToolForReplay(action.tool, error);
    case repro::ReproAction::Kind::SetStyleProperty:
      std::ignore = applyStylePropertyForReplay(action.propertyName, action.propertyValue);
      return true;
    case repro::ReproAction::Kind::CommitPenPath:
      std::ignore = penTool_.commitOpenPath(app_);
      return true;
  }

  *error = "unknown replay action";
  return false;
}

void EditorControlSession::replayMouseDown(const Vector2d& documentPoint,
                                           MouseModifiers modifiers) {
  if (Tool* tool = genericReplayTool()) {
    tool->onMouseDown(app_, documentPoint, modifiers);
  } else if (activeReplayTool_ == ToolId::Pen) {
    penTool_.onMouseDown(app_, documentPoint, modifiers);
  } else if (activeReplayTool_ == ToolId::Text) {
    textTool_.onMouseDown(app_, documentPoint, modifiers);
  } else if (!tryStartSelectedBoundsRedrag(documentPoint, modifiers)) {
    selectTool_->onMouseDown(app_, documentPoint, modifiers);
  }
}

bool EditorControlSession::tryStartSelectedBoundsRedrag(const Vector2d& documentPoint,
                                                        MouseModifiers modifiers) {
  if (modifiers.shift || modifiers.doubleClick) {
    return false;
  }

  const std::span<const svg::SVGElement> selection(app_.selectedElements());
  const std::vector<Box2d> selectionBoundsDoc = SnapshotSelectionWorldBounds(selection);
  if (selectionBoundsDoc.empty()) {
    return false;
  }
  const SelectionTransformHandleIntent handleIntent = HitTestSelectionTransformHandles(
      selectionBoundsDoc, documentPoint, modifiers.pixelsPerDocUnit, /*includeRotate=*/true);
  if (handleIntent.kind != SelectionTransformHandleKind::None) {
    return false;
  }

  const std::vector<Box2d> occludingBoundsDoc = SnapshotSelectionOccludingWorldBounds(selection);
  return selectTool_->tryStartRedragOnSelected(app_, documentPoint, modifiers, selectionBoundsDoc,
                                               occludingBoundsDoc);
}

void EditorControlSession::replayMouseMove(const Vector2d& documentPoint, bool buttonHeld,
                                           MouseModifiers modifiers) {
  if (Tool* tool = genericReplayTool()) {
    if (buttonHeld && tool->hasActiveDrag()) {
      tool->onMouseDrag(app_, documentPoint, modifiers);
    }
  } else if (activeReplayTool_ == ToolId::Pen) {
    penTool_.onMouseMove(app_, documentPoint, buttonHeld, modifiers);
  } else if (activeReplayTool_ == ToolId::Text) {
    textTool_.onMouseMove(app_, documentPoint, buttonHeld);
  } else {
    selectTool_->onMouseMove(app_, documentPoint, buttonHeld, modifiers);
  }
}

void EditorControlSession::replayMouseUp(const Vector2d& documentPoint, MouseModifiers modifiers) {
  if (Tool* tool = genericReplayTool()) {
    // The release frame's modifiers apply to the drag's end, as a live release does.
    if (tool->hasActiveDrag()) {
      tool->onMouseDrag(app_, documentPoint, modifiers);
    }
    tool->onMouseUp(app_, documentPoint);
    // A release that found the document held stays pending for a later frame, and automation
    // has none, so finish it here. That waits for the reader, which holds the document for at
    // most one render; retrying instead could still give up with the shape half drawn.
    if (tool->hasActiveDrag() && tool->finishDraft(app_)) {
      (void)app_.flushFrame();
    }
  } else if (activeReplayTool_ == ToolId::Pen) {
    penTool_.onMouseUp(app_, documentPoint);
  } else if (activeReplayTool_ == ToolId::Text) {
    textTool_.onMouseUp(app_, documentPoint);
  } else {
    selectTool_->onMouseUp(app_, documentPoint);
  }
}

}  // namespace donner::editor::mcp
