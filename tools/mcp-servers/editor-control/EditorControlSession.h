#pragma once
/// @file

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "donner/base/ParseDiagnostic.h"
#include "donner/editor/CompositedPresentation.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/ElementDependents.h"
#include "donner/editor/PenTool.h"
#include "donner/editor/RenderWorker.h"
#include "donner/editor/SelectTool.h"
#include "donner/editor/ShapeTool.h"
#include "donner/editor/SidebarPresenter.h"
#include "donner/editor/SourceEditIntent.h"
#include "donner/editor/TextFormatBarPresenter.h"
#include "donner/editor/TextTool.h"
#include "donner/editor/ToolDescriptor.h"
#include "donner/editor/ViewportState.h"
#include "donner/editor/repro/ReproFile.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/resources/FontCatalog.h"
#include "nlohmann/json.hpp"

namespace donner::editor::mcp {

/// PNG image content returned alongside a tool's JSON text payload.
struct EncodedImage {
  std::string label;
  std::string mimeType;
  std::string dataBase64;
};

/// Result of an editor-control tool call.
struct ToolCallResult {
  /// Maximum encoded image bytes retained by one MCP tool response.
  static constexpr std::size_t kMaximumCaptureBytes = 32 * 1024 * 1024;
  /// Maximum image items retained by one MCP tool response.
  static constexpr std::size_t kMaximumCaptureItems = 32;
  /// Maximum raw bitmap bytes encoded for one attachment.
  static constexpr std::size_t kMaximumCaptureSourceBytes = 24 * 1024 * 1024;

  nlohmann::json body;
  std::vector<EncodedImage> images;
  bool isError = false;
  std::size_t retainedCaptureBytes = 0;
  bool captureBudgetExceeded = false;
};

/// Tool-schema profile advertised by `tools/list`.
enum class ToolProfile : std::uint8_t {
  /// Compact 5-tool agent profile (`document`, `inspect`, `mutate`, `animate`, `render`).
  Agent,
  /// Full 27-tool profile including granular editor and RNR replay diagnostics.
  Full,
};

/// Session construction options.
struct EditorControlSessionOptions {
  /// Permit reading/writing files on the local filesystem. Set false in fuzzers.
  bool allowFilesystemIo = true;
};

/// Headless editor session exposed through the editor-control MCP server.
class EditorControlSession final {
public:
  explicit EditorControlSession(EditorControlSessionOptions options = {});
  ~EditorControlSession();

  EditorControlSession(const EditorControlSession&) = delete;
  EditorControlSession& operator=(const EditorControlSession&) = delete;
  EditorControlSession(EditorControlSession&&) = delete;
  EditorControlSession& operator=(EditorControlSession&&) = delete;

  /// Return MCP tool definitions supported by this server for @p profile.
  static nlohmann::json toolList(ToolProfile profile = ToolProfile::Full);

  /**
   * Dispatch one MCP tool call into the instrumented editor session.
   *
   * @param name Tool name from \ref toolList.
   * @param arguments JSON argument object supplied by the MCP client.
   * @return JSON payload plus any PNG images requested by the call.
   */
  ToolCallResult handleToolCall(std::string_view name, const nlohmann::json& arguments);

  /// Image capture switches shared by render-oriented MCP tools.
  struct CaptureOptions {
    /// Attach the final frame as an MCP PNG image.
    bool includeFinalFrame = false;
    /// Attach each split compositor tile as an MCP PNG image.
    bool includeTileImages = false;
    /// Attach the composed display frame as an MCP PNG image.
    bool includeDisplayFrame = false;
    /// Also embed PNG base64 in the JSON text payload.
    bool embedPngBase64 = false;
  };

  /// Document-load options shared by `load_document` and `load_svg`.
  struct LoadOptions {
    /// Requested canvas width in device pixels; 0 derives it from the SVG viewBox.
    int canvasWidth = 0;
    /// Requested canvas height in device pixels; 0 derives it from the SVG viewBox.
    int canvasHeight = 0;
    /// Device pixel ratio recorded in the session diagnostics.
    double devicePixelRatio = 1.0;
    /// Whether to render an initial frame after load.
    bool renderAfterLoad = true;
    /// Initial render capture settings.
    CaptureOptions captureOptions;
  };

  struct DisplayTileView {
    RenderResult::CompositedTile::Kind kind = RenderResult::CompositedTile::Kind::Segment;
    Entity layerEntity = entt::null;
    std::string id;
    std::uint64_t generation = 0;
    Vector2i bitmapDimsPx = Vector2i::Zero();
    Vector2d canvasOffsetDoc = Vector2d::Zero();
    Vector2d bitmapDimsDoc = Vector2d::Zero();
    Vector2d dragTranslationDoc = Vector2d::Zero();
    Transform2d documentFromCachedDocument = Transform2d();
    bool isDragTarget = false;
    bool reusedPreviousTexture = false;
    std::string contentHash;
  };

  struct DisplayFrameSnapshot {
    std::string path;
    bool hasCachedTiles = false;
    Entity cachedEntity = entt::null;
    Entity displayedEntity = entt::null;
    bool hasActiveDragPreview = false;
    std::optional<SelectTool::ActiveDragPreview> activeDragPreview;
    std::optional<SelectTool::ActiveDragPreview> displayedDragPreview;
    std::vector<DisplayTileView> tiles;
  };

  struct CapturedRenderResult {
    RenderResult renderResult;
    DisplayFrameSnapshot displayFrame;
    std::optional<svg::RendererBitmap> presentedBitmap;
  };

private:
  friend struct EditorControlSessionTestAccess;
  ToolCallResult documentTool(const nlohmann::json& arguments);
  ToolCallResult inspectTool(const nlohmann::json& arguments);
  ToolCallResult mutateTool(const nlohmann::json& arguments);
  ToolCallResult animateTool(const nlohmann::json& arguments);
  ToolCallResult renderTool(const nlohmann::json& arguments);
  ToolCallResult loadDocument(const nlohmann::json& arguments);
  ToolCallResult loadSvg(const nlohmann::json& arguments);
  ToolCallResult getSvgSource(const nlohmann::json& arguments);
  ToolCallResult editSvgSource(const nlohmann::json& arguments);
  ToolCallResult selectBySelector(const nlohmann::json& arguments);
  ToolCallResult clickLayerButton(const nlohmann::json& arguments);
  ToolCallResult layerCommand(const nlohmann::json& arguments);
  ToolCallResult paintCommand(const nlohmann::json& arguments);
  ToolCallResult historyAction(const nlohmann::json& arguments);
  ToolCallResult setActiveTool(const nlohmann::json& arguments);
  ToolCallResult setStyleProperty(const nlohmann::json& arguments);
  ToolCallResult penPath(const nlohmann::json& arguments);
  ToolCallResult dragSelector(const nlohmann::json& arguments);
  ToolCallResult transformSelector(const nlohmann::json& arguments);
  ToolCallResult pointerGesture(const nlohmann::json& arguments);
  ToolCallResult renderFrameTool(const nlohmann::json& arguments);
  ToolCallResult sessionState(const nlohmann::json& arguments);
  ToolCallResult inspectorState(const nlohmann::json& arguments);
  ToolCallResult startRnrRecording(const nlohmann::json& arguments);
  ToolCallResult stopRnrRecording(const nlohmann::json& arguments);
  ToolCallResult replayRnr(const nlohmann::json& arguments);
  ToolCallResult rnrRecordingState(const nlohmann::json& arguments) const;

  ToolCallResult loadSvgSource(std::string_view source, const LoadOptions& options,
                               std::string_view sourcePath);
  /// Why `edit_svg_source` cannot use `dispatch: source_pane` for this request, if it cannot.
  [[nodiscard]] std::optional<std::string> sourcePaneDispatchError(
      bool replaceSource, bool edits, bool allowParseFailure, std::string_view sourcePath) const;
  /// Apply the requested canvas size and device pixel ratio to the loaded document.
  void applyCanvasOptions(const LoadOptions& options);
  /// Mark the preview current after source-pane edits, or keep it stale with the pending reason.
  void recordSourcePanePreviewState(bool documentMatchesDraft,
                                    const std::optional<ParseDiagnostic>& sourceDiagnostic,
                                    const std::optional<ParseDiagnostic>& parseDiagnostic);
  /// Apply `edit_svg_source` edits one at a time through the source pane's incremental dispatch.
  ToolCallResult dispatchSourcePaneEdits(const std::vector<SourceEditIntent>& intents,
                                         const LoadOptions& options);
  [[nodiscard]] bool loadCurrentSourceText(const LoadOptions& options, std::string_view sourcePath,
                                           bool resetRenderVersion, nlohmann::json* loadInfo,
                                           std::string* error);
  void installFontCatalogOnDocument();
  [[nodiscard]] nlohmann::json sourceStateJson() const;

public:
  /// CPU mirror of the editor's tile presentation cache, exposed for focused composition tests.
  class HeadlessTextureCache {
  public:
    void reset();
    void uploadComposited(const RenderResult::CompositedPreview& preview);

    [[nodiscard]] const std::vector<DisplayTileView>& tiles() const { return tiles_; }
    [[nodiscard]] std::optional<svg::RendererBitmap> composeDisplayFrame(
        const DisplayFrameSnapshot& display, const Box2d& viewBox,
        const Vector2i& canvasSize) const;

  private:
    struct CachedTextureEntry {
      RenderResult::CompositedTile::Kind kind = RenderResult::CompositedTile::Kind::Segment;
      std::uint64_t generation = 0;
      Vector2i bitmapDimsPx = Vector2i::Zero();
      std::string contentHash;
      svg::RendererBitmap bitmap;
    };

    std::unordered_map<std::string, CachedTextureEntry> tileTextures_;
    std::vector<DisplayTileView> tiles_;
  };

private:
  [[nodiscard]] bool renderCurrentFrame(std::vector<CapturedRenderResult>* results,
                                        std::string* error);
  [[nodiscard]] std::optional<svg::RendererBitmap> composeDisplayFrameBitmap(
      const DisplayFrameSnapshot& display) const;
  DisplayFrameSnapshot recordDisplayFrame(const RenderResult& result);
  [[nodiscard]] DisplayFrameSnapshot currentDisplayFrame() const;
  void appendRnrFrame(const Vector2d& documentPoint, int mouseButtonMask, int modifierMask,
                      std::vector<repro::ReproEvent> events);
  void appendRnrActionFrame(repro::ReproAction action);
  [[nodiscard]] repro::ReproViewport currentReproViewport() const;
  [[nodiscard]] Vector2d currentRecordingScreenPoint(const Vector2d& documentPoint) const;
  [[nodiscard]] bool syncCanvasSize(const ViewportState& viewport);
  /**
   * Apply every completed gesture writeback to the document and refresh the source draft.
   *
   * Every tool calls this before it reads, reports or records source state, so the source it
   * observes includes every gesture completed by an earlier tool call.
   *
   * @return True if a writeback changed the document.
   */
  [[nodiscard]] bool drainPendingWritebacks();
  /// Undo or redo one timeline entry and flush it, as the shell does; false if none applied.
  bool applyHistoryAction(bool undo);
  void syncSourceTextFromDocumentIfChanged();
  [[nodiscard]] bool setActiveToolForReplay(std::string_view tool, std::string* error);
  /// Finish an open pen draft as a tool switch does, flushing any change.
  void endPenDraft();
  /// The active tool's `Tool` object when replays drive it only through the `Tool` interface (the
  /// shape tools), or null for the selection, pen and text tools, which have dedicated handling.
  [[nodiscard]] const Tool* genericReplayTool() const;
  /// Mutable access to \ref genericReplayTool.
  [[nodiscard]] Tool* genericReplayTool();
  /// Whether a press the replay delivered started a drag that wants the pointer each frame.
  [[nodiscard]] bool replayPointerIsDragging() const;
  /// Finish the creation session of the active generic tool as a tool switch does, flushing any
  /// change.
  void finishGenericToolDraft();
  /// Commit an open text session as a tool switch does, flushing any change.
  void commitTextSession();
  /// Whether a pen draft, a shape drag or a text session is open.
  [[nodiscard]] bool toolSessionIsLive() const;
  /// End any open pen draft, shape drag and text session, as the editor does before a Layers
  /// delete.
  void endLiveToolSession();
  [[nodiscard]] bool applyStylePropertyForReplay(std::string_view propertyName,
                                                 std::string_view propertyValue);
  [[nodiscard]] bool applyReproAction(const repro::ReproAction& action, std::string* error);
  void replayMouseDown(const Vector2d& documentPoint, MouseModifiers modifiers);
  /**
   * Start a plain select-tool press the way EditorShell first dispatches it, before hit testing: a
   * press inside the single selected element's bounds, off its transform handles and outside the
   * bounds of elements painted after it, re-drags the selection. The shell's later drag-intent
   * retry for a press over later-painted bounds is not modeled.
   *
   * @param documentPoint Press position in document coordinates.
   * @param modifiers Press modifiers.
   * @return True if the press started a re-drag of the selection.
   */
  [[nodiscard]] bool tryStartSelectedBoundsRedrag(const Vector2d& documentPoint,
                                                  MouseModifiers modifiers);
  void replayMouseMove(const Vector2d& documentPoint, bool buttonHeld, MouseModifiers modifiers);
  /// Release the replayed pointer at @p documentPoint with the release frame's @p modifiers.
  void replayMouseUp(const Vector2d& documentPoint, MouseModifiers modifiers);
  [[nodiscard]] std::optional<svg::SVGElement> querySelector(std::string_view selector);
  [[nodiscard]] std::vector<svg::SVGElement> querySelectorAll(std::string_view selector,
                                                              std::size_t limit);
  [[nodiscard]] std::optional<Box2d> elementWorldBounds(const svg::SVGElement& element) const;
  [[nodiscard]] nlohmann::json selectedElementJson() const;
  /// Text format bar state for a single selected `<text>`, read from its computed style (computing
  /// it if the renderer has not), or null for any other selection.
  [[nodiscard]] nlohmann::json textFormatJson() const;

  [[nodiscard]] bool ensureDocumentLoaded(std::string* error) const;
  static constexpr auto kWorkerWaitLimit = std::chrono::seconds(60);
  [[nodiscard]] bool waitUntilIdle(std::string* error);
  [[nodiscard]] bool waitUntilIdle(std::string* error,
                                   std::chrono::steady_clock::time_point deadline);

  /// Same catalog used by EditorShell, declared first so render workers cannot
  /// outlive the provider they resolve family changes through.
  svg::FontCatalog fontCatalog_;
  EditorApp app_;
  std::unique_ptr<SelectTool> selectTool_;
  PenTool penTool_;
  TextTool textTool_;
  ShapeTool rectangleTool_{ShapeKind::Rectangle};
  ShapeTool ellipseTool_{ShapeKind::Ellipse};
  ShapeTool lineTool_{ShapeKind::Line};
  /// Inspector model refreshed by `inspector_state`, so the reported geometry is the same snapshot
  /// the editor sidebar renders.
  SidebarPresenter inspector_;
  /// Active canvas tool; always one with a \ref ToolDescriptor::replayName.
  ToolId activeReplayTool_ = ToolId::Select;
  /// Work limits for `layer_command`'s reference scans (dependent counts and new ids).
  DependentScanLimits layerScanLimits_;
  svg::Renderer renderer_;
  RenderWorker renderWorker_;
  CompositedPresentation displayPresentation_;
  HeadlessTextureCache displayTextures_;
  struct RnrRecordingState {
    bool active = false;
    std::optional<std::filesystem::path> outputPath;
    repro::ReproFile file;
    std::uint64_t nextFrameIndex = 0;
    double timestampSeconds = 0.0;
    double frameDeltaMs = 1000.0 / 60.0;
  };

  RnrRecordingState rnrRecording_;
  [[nodiscard]] bool recordingCanAppendFrames(std::size_t frameCount) const;
  EditorControlSessionOptions options_;
  double currentTimeSeconds_ = 0.0;
  std::string currentSourcePath_;
  std::string currentSourceText_;
  std::uint64_t sourceRevision_ = 0;
  std::uint64_t loadedSourceRevision_ = 0;
  std::optional<std::string> lastParseError_;
  std::uint64_t nextRenderVersion_ = 1;
  int canvasWidth_ = 0;
  int canvasHeight_ = 0;
  double devicePixelRatio_ = 1.0;
};

}  // namespace donner::editor::mcp
