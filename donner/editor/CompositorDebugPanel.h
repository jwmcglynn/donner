#pragma once
/// @file
///
/// Read-only diagnostic panel that exposes the live compositor's
/// composite state - every tile (background, foreground, segments,
/// layers) the renderer blits to produce the final frame, displayed
/// in paint order with a thumbnail per tile.
///
/// The "comprehensive composite" view replaces the earlier separate
/// per-layer / per-segment / split-bitmap tables.

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Vector2.h"
#include "donner/editor/GlTextureCache.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/LayerInspectorDiagnostics.h"

// The browser tier is Geode-only, so the OpenGL debug-texture path is desktop-only.
#ifdef DONNER_EDITOR_WGPU
#include "donner/editor/gui/UiTextureRegistration.h"
#else
#include "glad/glad.h"
#endif

#include "donner/svg/compositor/CompositorController.h"

namespace donner::geode {
class GeodeDevice;
}  // namespace donner::geode

namespace donner::editor {

/// Stateful - owns one preview resource per active composite tile (keyed on
/// `CompositeTileSnapshot::id`). OpenGL builds upload CPU thumbnail pixels into
/// small GL textures. WebGPU builds keep backend texture snapshots alive and
/// pass their texture views directly to ImGui, avoiding thumbnail readback.
/// Construct and destroy on the presentation thread.
class CompositorDebugPanel {
public:
  /// Create a diagnostic panel using the supplied GPU device when present.
  /// @param geodeDevice Shared device for retaining GPU thumbnail resources, or null.
  /// @param fileAccess Host filesystem authority for diagnostic exports.
  explicit CompositorDebugPanel(std::shared_ptr<::donner::geode::GeodeDevice> geodeDevice = nullptr,
                                CompositorTelemetryFileAccess fileAccess = {});
  ~CompositorDebugPanel();

  CompositorDebugPanel(const CompositorDebugPanel&) = delete;
  CompositorDebugPanel& operator=(const CompositorDebugPanel&) = delete;
  CompositorDebugPanel(CompositorDebugPanel&&) = delete;
  CompositorDebugPanel& operator=(CompositorDebugPanel&&) = delete;

  /// Render the panel into the current ImGui window. Must be called
  /// inside an `ImGui::Begin(...) / End()` pair AND on the GL thread.
  ///
  /// @param tiles Unified paint-order tile list from
  ///   `RenderWorker::compositorCompositeTiles`. Each entry produces
  ///   one row with an inline thumbnail.
  /// @param state Compositor-wide diagnostic state (active-hints
  ///   count, split-path active flag, drag-target entity, canvas
  ///   size). Rendered as a state header so the operator can spot
  ///   mismatches between expected and actual compositor state.
  /// @param workerCompositorEntity The worker's view of the
  ///   currently-promoted entity.
  /// @param viewportZoom Editor viewport's `zoom`.
  /// @param viewportDpr Editor viewport's `devicePixelRatio`.
  /// @param viewportDesiredCanvas What the viewport's
  ///   `desiredCanvasSize()` currently returns.
  /// @param documentCanvas What `SVGDocument::canvasSize()` currently
  ///   returns - the committed canvas size the worker rendered at.
  ///   Compare against `viewportDesiredCanvas` (commit pipeline) and
  ///   `state.canvasSize` (compositor rasterize freshness).
  /// @param coverageDiagnostics Active bounded-raster and overview-infill presentation coverage.
  /// @param fastPath Fast-path counters rendered as a summary line
  ///   above the table.
  /// @param renderStats Renderer counters shown beside compositor diagnostics.
  void render(std::span<const svg::compositor::CompositorController::CompositeTileSnapshot> tiles,
              const svg::compositor::CompositorController::StateSnapshot& state,
              Entity workerCompositorEntity, double viewportZoom, double viewportDpr,
              const Vector2i& viewportDesiredCanvas, const Vector2i& documentCanvas,
              const PresentationCoverageDiagnostics& coverageDiagnostics,
              const svg::compositor::CompositorController::FastPathCounters& fastPath,
              const svg::compositor::CompositorController::RenderFrameStats& renderStats);

  /// Advance one UI presentation frame for backend texture retirement.
  void advancePresentationFrame();

private:
  friend struct CompositorDebugPanelTestAccess;

  /// Execute the same host-authorized export action as the diagnostic Save button.
  bool saveHeuristicTelemetry();

  CompositorTelemetryFileAccess telemetryFileAccess_;

#ifdef DONNER_EDITOR_WGPU
  using ThumbnailTextureHandle = ImTextureID;
#else
  using ThumbnailTextureHandle = GLuint;
#endif

  struct ThumbnailTexture {
    ThumbnailTextureHandle texture = 0;
    std::shared_ptr<const svg::RendererTextureSnapshot> textureSnapshot;
#ifdef DONNER_EDITOR_WGPU
    std::shared_ptr<svg::RendererGeodeTextureSnapshot> uploadedTexture;
#endif
    std::uint64_t uploadedGeneration = 0;
    int width = 0;
    int height = 0;
  };

  /// Upload (or refresh) the thumbnail texture for one tile. Returns
  /// the GL texture name (0 when the tile has no thumbnail).
  ThumbnailTextureHandle uploadThumbnail(
      const svg::compositor::CompositorController::CompositeTileSnapshot& tile);

  /// Release whatever preview resource was published for \p id, so a tile with nothing
  /// presentable shows no preview instead of the one it last had.
  /// @param id Composite tile identifier.
  void dropThumbnailRegistration(const std::string& id);

  /// Returns what \p id already published, for a refused upload that left it untouched. An entry
  /// that never published anything is discarded rather than left empty.
  /// @param id Composite tile identifier.
  ThumbnailTextureHandle keepPreviousThumbnail(const std::string& id);

  /// Free textures for tiles absent from the current snapshot.
  void evictAbsentTiles(
      std::span<const svg::compositor::CompositorController::CompositeTileSnapshot> tiles);

  /// Record newly-observed segment heuristic samples into the bounded telemetry history.
  void recordHeuristicTelemetrySamples(
      std::span<const svg::compositor::CompositorController::CompositeTileSnapshot> tiles,
      const CompositorHeuristicTelemetryContext& context);

  /// Return the current telemetry history as a JSONL payload.
  [[nodiscard]] std::string heuristicTelemetryHistoryJson() const;

  /// Compute the ImGui tint color for a tile preview. GPU texture snapshots carry unattenuated
  /// pixels with deferred root opacity in `tile.opacity`, whereas CPU thumbnails already have
  /// opacity baked into `tile.thumbnailPixels`.
  /// @param tile Composite tile being previewed.
  [[nodiscard]] static ImVec4 previewTintForTile(
      const svg::compositor::CompositorController::CompositeTileSnapshot& tile);

  struct HeuristicTelemetryHistoryEntry {
    std::string key;
    std::string jsonLine;
  };

#ifdef DONNER_EDITOR_WGPU
  struct RetiredSnapshot {
    ThumbnailTextureHandle texture = 0;
    std::shared_ptr<const svg::RendererTextureSnapshot> snapshot;
    std::shared_ptr<svg::RendererGeodeTextureSnapshot> uploadedTexture;
  };

  using RetiredSnapshotBatch = std::vector<RetiredSnapshot>;

  /// Registers \p textureSnapshot's runtime texture and returns the identifier UI draw data
  /// carries for it, or zero when it has none.
  /// @param textureSnapshot Snapshot whose runtime texture is registered.
  ThumbnailTextureHandle registerSnapshotTexture(
      const svg::RendererTextureSnapshot* textureSnapshot);

  /// Publishes a tile's backend texture snapshot, reusing the registration it already has when
  /// the snapshot is unchanged.
  /// @param tile Composite tile carrying a backend texture snapshot.
  ThumbnailTextureHandle publishSnapshotThumbnail(
      const svg::compositor::CompositorController::CompositeTileSnapshot& tile);

  /// Uploads a tile's CPU thumbnail into a fresh runtime texture and publishes it, keeping the
  /// previous preview when the upload is refused.
  /// @param tile Composite tile carrying CPU thumbnail pixels.
  ThumbnailTextureHandle publishCpuThumbnail(
      const svg::compositor::CompositorController::CompositeTileSnapshot& tile);

  std::shared_ptr<svg::RendererGeodeTextureSnapshot> uploadThumbnailPixelsToRuntime(
      const std::vector<uint8_t>& pixels, const Vector2i& dimensions);
  static RetiredSnapshot RetireSnapshot(
      ThumbnailTextureHandle texture, std::shared_ptr<const svg::RendererTextureSnapshot> snapshot,
      std::shared_ptr<svg::RendererGeodeTextureSnapshot> uploadedTexture);
  /// Retires \p texture's registration and drops the runtime handles that backed it. Runs at the
  /// same frame boundary the panel already released a retired snapshot at.
  /// @param texture Identifier to retire.
  [[gnu::noinline]] void releaseImGuiTexture(ThumbnailTextureHandle texture);

  void retireSnapshots(RetiredSnapshotBatch snapshots);

  std::shared_ptr<::donner::geode::GeodeDevice> geodeDevice_;
  std::unordered_map<ImTextureID, UiTextureBacking> registeredBackings_;
#endif

  std::array<char, 4096> telemetryPathBuffer_{};
  std::string telemetryStatus_;
  std::deque<HeuristicTelemetryHistoryEntry> telemetryHistory_;
  std::unordered_set<std::string> telemetryHistoryKeys_;
  std::uint64_t telemetrySequence_ = 0;
  std::unordered_map<std::string, ThumbnailTexture> textures_;
#ifdef DONNER_EDITOR_WGPU
  RetiredSnapshotBatch pendingRetiredSnapshots_;
  std::deque<RetiredSnapshotBatch> retiredSnapshotFrames_;
#endif
};

}  // namespace donner::editor
