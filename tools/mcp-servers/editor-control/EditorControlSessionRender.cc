/// @file
/// EditorControlSession render tools and diagnostics: driving the async
/// renderer for captured frames, the headless texture cache that mirrors the
/// editor's presented-frame composition, and compositor/session state JSON.

#include <pixelmatch/pixelmatch.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/PresentationRenderScheduler.h"
#include "donner/editor/PresentedFrameComposer.h"
#include "donner/editor/TransformSyntaxPreserving.h"
#include "donner/editor/ViewportState.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/compositor/ScopedCompositorHint.h"
#include "donner/svg/internal/RenderingDiagnostics.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "nlohmann/json.hpp"
#include "stb/stb_image.h"
#include "tools/mcp-servers/editor-control/EditorControlSessionInternal.h"

namespace donner::editor::mcp {

namespace {

using nlohmann::json;

std::optional<SelectTool::ActiveDragPreview> DragPreviewFromRenderRequest(
    const std::optional<RenderRequest::DragPreview>& preview) {
  if (!preview.has_value() || preview->entity == entt::null) {
    return std::nullopt;
  }

  return SelectTool::ActiveDragPreview{
      .entity = preview->entity,
      .extraEntities = preview->extraEntities,
      .translation = preview->translation,
      .documentFromCachedDocument = preview->documentFromCachedDocument,
      .dragGeneration = preview->dragGeneration,
  };
}

std::string CompositeTileKindName(
    svg::compositor::CompositorController::CompositeTileSnapshot::Kind kind) {
  using Kind = svg::compositor::CompositorController::CompositeTileSnapshot::Kind;
  switch (kind) {
    case Kind::Background: return "background";
    case Kind::Foreground: return "foreground";
    case Kind::Segment: return "segment";
    case Kind::Layer: return "layer";
  }
  return "unknown";
}

std::string PromoteRefusalReasonName(
    svg::compositor::CompositorController::PromoteRefusalReason reason) {
  using Reason = svg::compositor::CompositorController::PromoteRefusalReason;
  switch (reason) {
    case Reason::None: return "none";
    case Reason::InvalidEntity: return "invalid_entity";
    case Reason::LayerLimit: return "layer_limit";
    case Reason::MemoryLimit: return "memory_limit";
    case Reason::DescendantPromoted: return "descendant_promoted";
  }
  return "unknown";
}

json CompositeTileSnapshotJson(
    const svg::compositor::CompositorController::CompositeTileSnapshot& tile, int index) {
  return json{
      {"index", index},
      {"kind", CompositeTileKindName(tile.kind)},
      {"id", tile.id},
      {"label", tile.label},
      {"bitmap_dims", VectorToJson(tile.bitmapDims)},
      {"generation", tile.generation},
      {"last_rasterize_ms", tile.lastRasterizeMs},
      {"has_valid_bitmap", tile.hasValidBitmap},
      {"is_drag_target", tile.isDragTarget},
      {"span_range_label", tile.spanRangeLabel},
      {"immediate", tile.immediate},
      {"visible", tile.visible},
      {"thumbnail_dims", VectorToJson(tile.thumbnailDims)},
      {"thumbnail_bytes", tile.thumbnailPixels.size()},
  };
}

}  // namespace

void EditorControlSession::HeadlessTextureCache::reset() {
  tileTextures_.clear();
  tiles_.clear();
}

void EditorControlSession::HeadlessTextureCache::uploadComposited(
    const RenderResult::CompositedPreview& preview) {
  std::unordered_set<std::string> liveIds;
  liveIds.reserve(preview.tiles.size());

  tiles_.clear();
  tiles_.reserve(preview.tiles.size());

  for (const RenderResult::CompositedTile& tile : preview.tiles) {
    svg::RendererBitmap textureReadback;
    const svg::RendererBitmap* payload = &tile.bitmap;
    if (payload->empty() && tile.textureSnapshot != nullptr) {
      textureReadback = tile.textureSnapshot->takeSnapshot();
      payload = &textureReadback;
    }

    const bool reusingExistingTexture = payload->empty();
    if (reusingExistingTexture) {
      const auto cachedIt = tileTextures_.find(tile.id);
      if (cachedIt == tileTextures_.end()) {
        continue;
      }

      liveIds.insert(tile.id);
      DisplayTileView view;
      view.kind = cachedIt->second.kind;
      view.layerEntity = tile.layerEntity;
      view.id = tile.id;
      view.generation = cachedIt->second.generation;
      view.bitmapDimsPx = cachedIt->second.bitmapDimsPx;
      view.canvasOffsetDoc = tile.canvasOffsetDoc;
      view.bitmapDimsDoc = tile.bitmapDimsDoc;
      view.dragTranslationDoc = tile.dragTranslationDoc;
      view.documentFromCachedDocument = tile.documentFromCachedDocument;
      view.isDragTarget = tile.isDragTarget;
      view.reusedPreviousTexture = true;
      view.contentHash = cachedIt->second.contentHash;
      tiles_.push_back(std::move(view));
      continue;
    }

    liveIds.insert(tile.id);

    CachedTextureEntry& entry = tileTextures_[tile.id];
    const bool needsUpload = entry.bitmap.empty() || entry.generation != tile.generation ||
                             entry.bitmapDimsPx != payload->dimensions;
    if (needsUpload) {
      entry.generation = tile.generation;
      entry.bitmapDimsPx = payload->dimensions;
      entry.contentHash = BitmapContentHash(*payload).value_or("");
      entry.bitmap = *payload;
    }
    entry.kind = tile.kind;

    DisplayTileView view;
    view.kind = tile.kind;
    view.layerEntity = tile.layerEntity;
    view.id = tile.id;
    view.generation = tile.generation;
    view.bitmapDimsPx = payload->dimensions;
    view.canvasOffsetDoc = tile.canvasOffsetDoc;
    view.bitmapDimsDoc = tile.bitmapDimsDoc;
    view.dragTranslationDoc = tile.dragTranslationDoc;
    view.documentFromCachedDocument = tile.documentFromCachedDocument;
    view.isDragTarget = tile.isDragTarget;
    view.reusedPreviousTexture = !needsUpload;
    view.contentHash = entry.contentHash;
    tiles_.push_back(std::move(view));
  }

  for (auto it = tileTextures_.begin(); it != tileTextures_.end();) {
    if (liveIds.find(it->first) == liveIds.end()) {
      it = tileTextures_.erase(it);
    } else {
      ++it;
    }
  }
}

std::optional<svg::RendererBitmap> EditorControlSession::HeadlessTextureCache::composeDisplayFrame(
    const DisplayFrameSnapshot& display, const Box2d& viewBox, const Vector2i& canvasSize) const {
  if (display.path != "tiles" || canvasSize.x <= 0 || canvasSize.y <= 0 ||
      viewBox.size().x <= 0.0 || viewBox.size().y <= 0.0) {
    return std::nullopt;
  }

  svg::Renderer renderer;
  renderer.beginFrame(svg::RenderViewport{
      .size = Vector2d(static_cast<double>(canvasSize.x), static_cast<double>(canvasSize.y)),
      .devicePixelRatio = 1.0,
  });

  const double pixelsPerDocX = static_cast<double>(canvasSize.x) / viewBox.size().x;
  const double pixelsPerDocY = static_cast<double>(canvasSize.y) / viewBox.size().y;
  const Transform2d canvasPixelsFromCanvasTransform =
      Transform2d::Translate(-viewBox.topLeft) *
      Transform2d::Scale(Vector2d(pixelsPerDocX, pixelsPerDocY));
  for (const DisplayTileView& tile : display.tiles) {
    const auto tileIt = tileTextures_.find(tile.id);
    if (tileIt == tileTextures_.end() || tileIt->second.bitmap.empty()) {
      continue;
    }

    const std::optional<PresentedTileQuad> tileQuad = ComputePresentedTileQuad(
        PresentedGeometryFromDisplayTile(tile), canvasPixelsFromCanvasTransform, std::nullopt);
    if (!tileQuad.has_value()) {
      continue;
    }
    const svg::RendererBitmap& bitmap = tileIt->second.bitmap;
    const std::optional<Transform2d> canvasPixelsFromTexture =
        ComputePresentedOutputFromTextureTransform(*tileQuad, bitmap.dimensions);
    if (!canvasPixelsFromTexture.has_value()) {
      continue;
    }

    renderer.setTransform(*canvasPixelsFromTexture);
    renderer.drawBitmap(
        bitmap, svg::ImageParams{
                    .targetRect =
                        Box2d(Vector2d::Zero(), Vector2d(static_cast<double>(bitmap.dimensions.x),
                                                         static_cast<double>(bitmap.dimensions.y))),
                });
  }

  renderer.endFrame();
  return renderer.takeSnapshot();
}

ToolCallResult EditorControlSession::renderFrameTool(const json& arguments) {
  std::string error;
  if (!ensureDocumentLoaded(&error)) {
    return MakeErrorResult(error);
  }
  (void)drainPendingWritebacks();

  ToolCallResult out;
  CaptureOptions capture;
  if (!ReadCaptureOptions(arguments, true, &capture, &error)) {
    return MakeErrorResult(error);
  }
  std::vector<CapturedRenderResult> renderResults;
  if (!renderCurrentFrame(&renderResults, &error)) {
    return MakeErrorResult(error);
  }
  out.body = json{
      {"ok", true},
      {"source", sourceStateJson()},
      {"selection", selectedElementJson()},
      {"stages", RenderResultsJson(renderResults, &out, capture, "render_frame")},
  };
  out.body["attached_image_count"] = out.images.size();
  return out;
}

ToolCallResult EditorControlSession::inspectorState(const json&) {
  std::string error;
  if (!ensureDocumentLoaded(&error)) {
    return MakeErrorResult(error);
  }
  (void)drainPendingWritebacks();
  if (!waitUntilIdle(&error)) {
    return MakeErrorResult(error);
  }
  // The editor refreshes the sidebar only while the render worker is idle; mirror that.
  inspector_.refreshSnapshot(app_);
  const std::optional<Box2d>& bounds = inspector_.inspectorBoundsForTesting();
  const std::optional<Transform2d>& parentFromEntity = inspector_.inspectorTransformForTesting();

  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"selection", selectedElementJson()},
      {"has_selection", inspector_.inspectorHasSelectionForTesting()},
      {"title", std::string(inspector_.inspectorTitleForTesting())},
      {"bounds_doc", bounds.has_value() ? BoxToJson(*bounds) : json(nullptr)},
      {"transform",
       parentFromEntity.has_value() ? TransformToJson(*parentFromEntity) : json(nullptr)},
  };
  return out;
}

ToolCallResult EditorControlSession::sessionState(const json&) {
  (void)drainPendingWritebacks();

  ToolCallResult out;
  out.body = json{
      {"ok", true},
      {"has_document", app_.hasDocument()},
      {"canvas", {{"width", canvasWidth_}, {"height", canvasHeight_}}},
      {"device_pixel_ratio", devicePixelRatio_},
      {"source", sourceStateJson()},
      {"selection", selectedElementJson()},
      {"worker_compositor_entity", EntityToJsonValue(renderWorker_.workerCompositorEntity())},
  };

  const auto state = renderWorker_.compositorState();
  out.body["compositor_state"] = json{
      {"active_hints_count", state.activeHintsCount},
      {"layer_count", state.layerCount},
      {"split_path_active", state.splitPathActive},
      {"split_static_layers_entity", EntityToJsonValue(state.splitStaticLayersEntity)},
      {"canvas_size", VectorToJson(state.canvasSize)},
      {"last_promote_refusal_reason", PromoteRefusalReasonName(state.lastPromoteRefusalReason)},
      {"last_promote_refusal_entity", EntityToJsonValue(state.lastPromoteRefusalEntity)},
  };

  if (app_.hasDocument()) {
    const svg::SVGDocument& document = app_.document().document();
    const auto diagnostics = svg::internal::CaptureRenderingDiagnostics(document);
    json dirtyEntities = json::array();
    for (const auto& dirty : diagnostics.dirtyEntities) {
      dirtyEntities.push_back(json{
          {"entity", EntityToJsonValue(dirty.entity)},
          {"flags", dirty.flags},
          {"names", dirty.names},
      });
    }
    json renderTreeState = nullptr;
    if (diagnostics.state.has_value()) {
      renderTreeState = json{
          {"has_been_built", diagnostics.state->hasBeenBuilt},
          {"needs_full_rebuild", diagnostics.state->needsFullRebuild},
          {"needs_full_style_recompute", diagnostics.state->needsFullStyleRecompute},
      };
    }
    out.body["render_tree"] = json{
        {"dirty_count", diagnostics.dirtyCount},
        {"dirty_entities", std::move(dirtyEntities)},
        {"state", std::move(renderTreeState)},
        {"truncated", diagnostics.dirtyCount > diagnostics.dirtyEntities.size()},
    };
    json renderInstances = json::array();
    for (const auto& instance : diagnostics.instances) {
      json styleJson = nullptr;
      if (instance.style.has_value()) {
        styleJson = json{
            {"display", instance.style->displayNone ? "none" : "other"},
            {"visibility", instance.style->visibility},
        };
      }
      renderInstances.push_back(json{
          {"entity", EntityToJsonValue(instance.entity)},
          {"label", instance.label},
          {"data_entity", EntityToJsonValue(instance.dataEntity)},
          {"data_label", instance.dataLabel},
          {"draw_order", instance.drawOrder},
          {"visible", instance.visible},
          {"style", std::move(styleJson)},
      });
    }
    out.body["render_instances"] = std::move(renderInstances);
    out.body["render_instances_count"] = diagnostics.instanceCount;
    out.body["render_instances_truncated"] =
        diagnostics.instanceCount > diagnostics.instances.size();
  } else {
    out.body["render_tree"] = nullptr;
    out.body["render_instances"] = json::array();
    out.body["render_instances_count"] = 0;
    out.body["render_instances_truncated"] = false;
  }

  json compositeTiles = json::array();
  int index = 0;
  for (const auto& tile : renderWorker_.compositorCompositeTiles()) {
    compositeTiles.push_back(CompositeTileSnapshotJson(tile, index++));
  }
  out.body["composite_tiles"] = std::move(compositeTiles);
  return out;
}

bool EditorControlSession::drainPendingWritebacks() {
  std::vector<EditorApp::CompletedTransformWriteback> transformWritebacks;
  if (auto completed = selectTool_->consumeCompletedDragWriteback(); completed.has_value()) {
    transformWritebacks.push_back(EditorApp::CompletedTransformWriteback{
        .target = std::move(completed->target),
        .transform = completed->transform,
        .sourceTransformAttributeValue = std::move(completed->sourceTransformAttributeValue),
    });
    for (auto& extra : completed->extras) {
      transformWritebacks.push_back(EditorApp::CompletedTransformWriteback{
          .target = std::move(extra.target),
          .transform = extra.transform,
          .sourceTransformAttributeValue = std::move(extra.sourceTransformAttributeValue),
      });
    }
  }
  for (auto& completed : app_.consumeTransformWritebacks()) {
    transformWritebacks.push_back(std::move(completed));
  }

  bool changed = false;
  if (app_.hasDocument() && app_.document().document().hasSourceStore()) {
    svg::SVGDocument& document = app_.document().document();
    for (const EditorApp::CompletedTransformWriteback& writeback : transformWritebacks) {
      std::optional<svg::SVGElement> element =
          resolveAttributeWritebackTarget(document, writeback.target);
      if (!element.has_value()) {
        continue;
      }

      if (writeback.restoreSourceTransformAttributeValue) {
        if (writeback.sourceTransformAttributeValue.has_value()) {
          (void)document.setElementAttribute(*element, "transform",
                                             *writeback.sourceTransformAttributeValue);
        } else {
          (void)document.removeElementAttribute(*element, "transform");
        }
      } else {
        const RcString serialized = serializeTransformForWriteback(
            writeback.sourceTransformAttributeValue, writeback.transform);
        if (std::string_view(serialized).empty()) {
          (void)document.removeElementAttribute(*element, "transform");
        } else {
          (void)document.setElementAttribute(*element, "transform", serialized);
        }
      }
      changed = true;
    }
  }

  const std::vector<EditorApp::CompletedElementRemoveWriteback> elementRemoveWritebacks =
      app_.consumeElementRemoveWritebacks();
  changed = changed || !elementRemoveWritebacks.empty();
  if (changed && app_.hasDocument()) {
    syncSourceTextFromDocumentIfChanged();
  }
  return changed;
}

bool EditorControlSession::renderCurrentFrame(std::vector<CapturedRenderResult>* results,
                                              std::string* error) {
  results->clear();
  if (!ensureDocumentLoaded(error)) {
    return false;
  }

  const std::optional<SelectTool::ActiveDragPreview> activePreview =
      selectTool_->activeDragPreview();
  const Entity selectedEntity = SelectedGraphicsEntity(app_);
  displayPresentation_.clearSettlingIfSelectionChanged(selectedEntity, activePreview.has_value());

  RenderRequest request(renderer_, app_.document().document());
  request.captureCpuSnapshot = true;
  request.version = nextRenderVersion_++;
  request.documentGeneration = app_.document().documentGeneration();
  request.selectedElements = app_.selectedElements();
  request.geometryRevision = app_.document().nonTransformRevision();
  request.fontResourceRevision = app_.document().fontResourceRevision();
  request.structuralRemap = app_.document().consumePendingStructuralRemap();

  if (app_.selectedElement().has_value()) {
    request.selection = *app_.selectedElement();
    request.selectedEntity = selectedEntity;
  }

  if (activePreview.has_value()) {
    request.dragPreview = RenderRequest::DragPreview{
        .entity = activePreview->entity,
        .extraEntities = activePreview->extraEntities,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
        .translation = activePreview->translation,
        .documentFromCachedDocument = activePreview->documentFromCachedDocument,
        .dragGeneration = activePreview->dragGeneration,
    };
  } else if (request.selectedEntity != entt::null) {
    request.dragPreview = RenderRequest::DragPreview{
        .entity = request.selectedEntity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
  }

  renderWorker_.requestRender(request);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (std::chrono::steady_clock::now() < deadline) {
    if (auto result = renderWorker_.pollResult(); result.has_value()) {
      DisplayFrameSnapshot displayFrame = recordDisplayFrame(*result);
      std::optional<svg::RendererBitmap> presentedBitmap = composeDisplayFrameBitmap(displayFrame);
      results->push_back(CapturedRenderResult{
          .renderResult = std::move(*result),
          .displayFrame = std::move(displayFrame),
          .presentedBitmap = std::move(presentedBitmap),
      });
      // A completed render can leave a deferred first-frame cache warmup queued on the
      // worker. That warmup traverses the document from the worker thread, while the next
      // tool call mutates the DOM from this thread through `EditorApp::flushFrame()`, which
      // applies queued commands without taking document write access. The interactive shell
      // absorbs the deferred work in its idle frame loop and gates every flush on
      // `!isBusy()`; this session has no such loop, so a tool call must not return while
      // speculative worker work is still walking the registry.
      const auto warmupDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
      while (renderWorker_.isBusy() && std::chrono::steady_clock::now() < warmupDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (renderWorker_.isBusy()) {
        *error = "timed out waiting for the deferred compositor warmup to settle";
        return false;
      }
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  *error = "timed out waiting for async render result";
  return false;
}

std::optional<svg::RendererBitmap> EditorControlSession::composeDisplayFrameBitmap(
    const DisplayFrameSnapshot& display) const {
  const Box2d fallback = Box2d::FromXYWH(0.0, 0.0, canvasWidth_, canvasHeight_);
  const Box2d viewBox = DocumentViewBoxOr(app_.document().document(), fallback);
  return displayTextures_.composeDisplayFrame(display, viewBox,
                                              Vector2i(canvasWidth_, canvasHeight_));
}

EditorControlSession::DisplayFrameSnapshot EditorControlSession::recordDisplayFrame(
    const RenderResult& result) {
  if (result.compositedPreview.has_value() && result.compositedPreview->valid()) {
    displayTextures_.uploadComposited(*result.compositedPreview);
    displayPresentation_.noteCachedTextures(
        result.compositedPreview->entity, result.version, app_.document().document().canvasSize(),
        DragPreviewFromRenderRequest(result.compositedPreview->representedDragPreview),
        result.capturedPresentation);
  }

  return currentDisplayFrame();
}

EditorControlSession::DisplayFrameSnapshot EditorControlSession::currentDisplayFrame() const {
  const std::optional<SelectTool::ActiveDragPreview> activePreview =
      selectTool_->activeDragPreview();
  const std::optional<SelectTool::ActiveDragPreview> displayedPreview =
      displayPresentation_.presentationPreview(activePreview);
  const CompositedPresentation::DiagnosticsSnapshot presentation =
      displayPresentation_.diagnostics();

  DisplayFrameSnapshot frame;
  frame.hasCachedTiles = presentation.hasCachedTextures;
  frame.cachedEntity = presentation.cachedEntity;
  frame.hasActiveDragPreview = activePreview.has_value();
  frame.activeDragPreview = activePreview;
  frame.displayedDragPreview = displayedPreview;
  frame.displayedEntity = displayedPreview.has_value() ? displayedPreview->entity : entt::null;
  if (!displayTextures_.tiles().empty()) {
    frame.path = "tiles";
    frame.tiles = displayTextures_.tiles();
  } else {
    frame.path = "empty";
  }

  const auto capture = displayPresentation_.capturedPresentation();
  if (capture != nullptr && activePreview.has_value() &&
      capture->identity().sameContent(activePreview->contentIdentity)) {
    const auto presentedDocumentFromCapturedDocument =
        ResolvePresentationTransform(capture->poses(), activePreview->poses);
    const bool allMovable = std::ranges::all_of(capture->selection(), [&](Entity entity) {
      return capture->canProject(entity) && std::ranges::any_of(frame.tiles, [&](const auto& tile) {
               return tile.layerEntity == entity;
             });
    });
    if (presentedDocumentFromCapturedDocument.has_value() && allMovable) {
      for (auto& tile : frame.tiles) {
        if (std::ranges::find(capture->selection(), tile.layerEntity) !=
            capture->selection().end()) {
          tile.documentFromCachedDocument =
              tile.documentFromCachedDocument * *presentedDocumentFromCapturedDocument;
          tile.dragTranslationDoc = tile.documentFromCachedDocument.translation();
        }
      }
    }
  }
  return frame;
}

namespace {

struct DecodedRgbaImage {
  int width = 0;
  int height = 0;
  std::vector<std::uint8_t> pixels;
};

std::optional<DecodedRgbaImage> LoadRgbaPngFile(const std::string& path, std::string* error) {
  int width = 0;
  int height = 0;
  int channels = 0;
  unsigned char* data = stbi_load(path.c_str(), &width, &height, &channels, 4);
  if (data == nullptr || width <= 0 || height <= 0) {
    *error = "failed to decode reference PNG: " + path;
    return std::nullopt;
  }
  DecodedRgbaImage image;
  image.width = width;
  image.height = height;
  const std::size_t byteCount =
      static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
  image.pixels.assign(data, data + byteCount);
  stbi_image_free(data);
  return image;
}

std::vector<std::uint8_t> PackTightRgba(const svg::RendererBitmap& bitmap) {
  const std::size_t w = static_cast<std::size_t>(bitmap.dimensions.x);
  const std::size_t h = static_cast<std::size_t>(bitmap.dimensions.y);
  const std::size_t tightRow = w * 4u;
  std::vector<std::uint8_t> packed(tightRow * h);
  for (std::size_t y = 0; y < h; ++y) {
    const auto* src = bitmap.pixels.data() + y * bitmap.rowBytes;
    std::copy(src, src + tightRow, packed.data() + y * tightRow);
  }
  return packed;
}

std::string ElementSelectorLabel(const svg::SVGElement& element) {
  return element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
    if (!element.id().empty()) {
      return "#" + std::string(element.id());
    }
    std::string label = element.tagName().toString();
    if (!element.className().empty()) {
      label += "." + std::string(element.className());
    }
    return label;
  });
}

bool BoxesOverlap(const Box2d& a, const Box2d& b) {
  return a.topLeft.x <= b.bottomRight.x && a.bottomRight.x >= b.topLeft.x &&
         a.topLeft.y <= b.bottomRight.y && a.bottomRight.y >= b.topLeft.y;
}

struct TileScore {
  int tx = 0;
  int ty = 0;
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
  int diffPixels = 0;
  double diffPercent = 0.0;
};

int ScoreSingleTile(const std::vector<std::uint8_t>& refPixels,
                    const std::vector<std::uint8_t>& actPixels, int imgWidth, int x0, int y0, int w,
                    int h, const pixelmatch::Options& options) {
  const std::size_t tileBytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
  std::vector<std::uint8_t> refTile(tileBytes);
  std::vector<std::uint8_t> actTile(tileBytes);
  std::vector<std::uint8_t> diffTile(tileBytes, 0);
  const std::size_t rowBytes = static_cast<std::size_t>(w) * 4u;
  for (int row = 0; row < h; ++row) {
    const std::size_t srcOffset =
        (static_cast<std::size_t>(y0 + row) * static_cast<std::size_t>(imgWidth) +
         static_cast<std::size_t>(x0)) *
        4u;
    const std::size_t dstOffset = static_cast<std::size_t>(row) * rowBytes;
    std::copy(refPixels.data() + srcOffset, refPixels.data() + srcOffset + rowBytes,
              refTile.data() + dstOffset);
    std::copy(actPixels.data() + srcOffset, actPixels.data() + srcOffset + rowBytes,
              actTile.data() + dstOffset);
  }
  return pixelmatch::pixelmatch(refTile, actTile, diffTile, w, h, static_cast<std::size_t>(w),
                                options);
}

std::vector<TileScore> ScoreTiles(const std::vector<std::uint8_t>& refPixels,
                                  const std::vector<std::uint8_t>& actPixels, int width, int height,
                                  int tileSize, const pixelmatch::Options& options) {
  std::vector<TileScore> tiles;
  const int step = std::clamp(tileSize, 8, 512);
  for (int ty = 0; ty * step < height; ++ty) {
    const int y0 = ty * step;
    const int h = std::min(step, height - y0);
    for (int tx = 0; tx * step < width; ++tx) {
      const int x0 = tx * step;
      const int w = std::min(step, width - x0);
      const int diff = ScoreSingleTile(refPixels, actPixels, width, x0, y0, w, h, options);
      if (diff > 0) {
        const double pct = 100.0 * static_cast<double>(diff) / static_cast<double>(w * h);
        tiles.push_back(TileScore{tx, ty, x0, y0, w, h, diff, pct});
      }
    }
  }
  std::ranges::sort(
      tiles, [](const TileScore& a, const TileScore& b) { return a.diffPixels > b.diffPixels; });
  return tiles;
}

json AttributeWorstTiles(svg::SVGDocument& document, const std::vector<TileScore>& tiles, int width,
                         int height, int topTiles) {
  const std::size_t limit =
      std::min(tiles.size(), static_cast<std::size_t>(std::clamp(topTiles, 1, 32)));
  const Box2d viewBox = DocumentViewBoxOr(document, Box2d::FromXYWH(0.0, 0.0, width, height));
  const double docPerPxX = viewBox.width() / std::max(1, width);
  const double docPerPxY = viewBox.height() / std::max(1, height);
  const auto hitSnapshot = svg::DonnerController(document).captureHitTest();

  json worstTiles = json::array();
  for (std::size_t i = 0; i < limit; ++i) {
    const TileScore& tile = tiles[i];
    const Box2d tileDocBox = Box2d::FromXYWH(viewBox.topLeft.x + tile.x * docPerPxX,
                                             viewBox.topLeft.y + tile.y * docPerPxY,
                                             tile.w * docPerPxX, tile.h * docPerPxY);
    std::vector<std::string> contributors;
    std::unordered_set<std::string> seen;
    if (hitSnapshot) {
      hitSnapshot->visitTargetBounds([&](const svg::SVGElement& elem, const Box2d& elemBox) {
        if (BoxesOverlap(tileDocBox, elemBox)) {
          const std::string label = ElementSelectorLabel(elem);
          if (seen.insert(label).second && contributors.size() < 8u) {
            contributors.push_back(label);
          }
        }
      });
    }
    worstTiles.push_back(json{
        {"tx", tile.tx},
        {"ty", tile.ty},
        {"x", tile.x},
        {"y", tile.y},
        {"w", tile.w},
        {"h", tile.h},
        {"differing_pixels", tile.diffPixels},
        {"diff_pixel_percent", tile.diffPercent},
        {"contributors", std::move(contributors)},
    });
  }
  return worstTiles;
}

json ComputePixelmatchTileComparison(svg::SVGDocument& document, const svg::RendererBitmap& actual,
                                     const DecodedRgbaImage& reference, double threshold,
                                     int tileSize, int topTiles, const std::string& diffPngPath,
                                     bool allowFilesystemIo, std::string* error) {
  const int width = actual.dimensions.x;
  const int height = actual.dimensions.y;
  if (width != reference.width || height != reference.height) {
    *error = "reference PNG dimensions (" + std::to_string(reference.width) + "x" +
             std::to_string(reference.height) + ") do not match rendered frame (" +
             std::to_string(width) + "x" + std::to_string(height) + ")";
    return json();
  }
  const std::vector<std::uint8_t> actualTight = PackTightRgba(actual);
  std::vector<std::uint8_t> diffRgba(actualTight.size(), 0);
  pixelmatch::Options options;
  options.threshold = threshold;
  options.includeAA = false;

  const int totalDiff = pixelmatch::pixelmatch(reference.pixels, actualTight, diffRgba, width,
                                               height, static_cast<std::size_t>(width), options);
  if (totalDiff < 0) {
    *error = "pixelmatch rejected image buffers";
    return json();
  }
  if (!diffPngPath.empty() && allowFilesystemIo) {
    (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(diffPngPath.c_str(), diffRgba, width,
                                                         height, static_cast<std::size_t>(width));
  }
  const std::vector<TileScore> tiles =
      ScoreTiles(reference.pixels, actualTight, width, height, tileSize, options);
  const double totalPixels = static_cast<double>(width) * static_cast<double>(height);
  return json{
      {"differing_pixels", totalDiff},
      {"total_pixels", width * height},
      {"diff_pixel_percent", 100.0 * static_cast<double>(totalDiff) / std::max(1.0, totalPixels)},
      {"threshold", threshold},
      {"worst_tiles", AttributeWorstTiles(document, tiles, width, height, topTiles)},
  };
}

struct RenderToolOptions {
  int reqW = 0;
  int reqH = 0;
  std::string outputPngPath;
  std::string referencePngPath;
  std::string diffPngPath;
  int tileSize = 64;
  int topTiles = 5;
  double threshold = 0.1;
  bool includeImage = false;
  std::vector<double> times;
};

bool IsValidNonNegativeTime(const json& entry, double* valueOut) {
  if (!entry.is_number()) {
    return false;
  }
  const double value = entry.get<double>();
  if (!std::isfinite(value) || value < 0.0) {
    return false;
  }
  *valueOut = value;
  return true;
}

bool ParseRenderTimes(const json& arguments, double currentTimeSeconds, std::vector<double>* out,
                      std::string* error) {
  const auto it = arguments.find("times_seconds");
  if (it != arguments.end() && it->is_array()) {
    if (it->empty() || it->size() > 64u) {
      *error = "times_seconds must contain 1..64 timestamps";
      return false;
    }
    for (const json& entry : *it) {
      double value = 0.0;
      if (!IsValidNonNegativeTime(entry, &value)) {
        *error = "times_seconds entries must be non-negative numbers";
        return false;
      }
      out->push_back(value);
    }
    return true;
  }
  double t = currentTimeSeconds;
  if (!ReadOptionalDouble(arguments, "time_seconds", currentTimeSeconds, &t, error)) {
    return false;
  }
  if (!std::isfinite(t) || t < 0.0) {
    *error = "time_seconds must be a non-negative number";
    return false;
  }
  out->push_back(t);
  return true;
}

bool ReadRenderPathOptions(const json& arguments, bool allowFilesystemIo, RenderToolOptions* out,
                           std::string* error) {
  if (!ReadOptionalString(arguments, "output_png_path", "", &out->outputPngPath, error) ||
      !ReadOptionalString(arguments, "reference_png_path", "", &out->referencePngPath, error) ||
      !ReadOptionalString(arguments, "diff_png_path", "", &out->diffPngPath, error)) {
    return false;
  }
  const bool usesFiles =
      !out->outputPngPath.empty() || !out->referencePngPath.empty() || !out->diffPngPath.empty();
  if (usesFiles && !allowFilesystemIo) {
    *error = "filesystem I/O is disabled in this session";
    return false;
  }
  return true;
}

constexpr int kMaxRenderCanvasDimension = 8192;

bool ValidateRenderNumericBounds(const RenderToolOptions& opts, std::string* error) {
  if (opts.reqW < 0 || opts.reqW > kMaxRenderCanvasDimension || opts.reqH < 0 ||
      opts.reqH > kMaxRenderCanvasDimension) {
    *error = "canvas_width and canvas_height must be within [1, 8192]";
    return false;
  }
  if (!std::isfinite(opts.threshold) || opts.threshold < 0.0 || opts.threshold > 1.0) {
    *error = "threshold must be a finite number in [0.0, 1.0]";
    return false;
  }
  return true;
}

bool ReadRenderNumericOptions(const json& arguments, RenderToolOptions* out, std::string* error) {
  if (!ReadOptionalInt(arguments, "canvas_width", 0, &out->reqW, error) ||
      !ReadOptionalInt(arguments, "canvas_height", 0, &out->reqH, error) ||
      !ReadOptionalInt(arguments, "tile_size", 64, &out->tileSize, error) ||
      !ReadOptionalInt(arguments, "top_tiles", 5, &out->topTiles, error) ||
      !ReadOptionalDouble(arguments, "threshold", 0.1, &out->threshold, error)) {
    return false;
  }
  return ValidateRenderNumericBounds(*out, error);
}

bool ParseRenderToolOptions(const json& arguments, double currentTimeSeconds,
                            bool allowFilesystemIo, RenderToolOptions* out, std::string* error) {
  if (!ReadRenderNumericOptions(arguments, out, error) ||
      !ReadRenderPathOptions(arguments, allowFilesystemIo, out, error) ||
      !ParseRenderTimes(arguments, currentTimeSeconds, &out->times, error)) {
    return false;
  }
  const bool defaultInclude =
      out->times.size() == 1u && out->outputPngPath.empty() && out->referencePngPath.empty();
  return ReadOptionalBool(arguments, "include_image", defaultInclude, &out->includeImage, error);
}

bool FinalizeSingleRenderedFrame(svg::SVGDocument& document, const svg::RendererBitmap& bitmap,
                                 const RenderToolOptions& opts,
                                 const std::optional<DecodedRgbaImage>& referenceImage,
                                 bool allowFilesystemIo, std::size_t frameIndex,
                                 ToolCallResult* out, json* frameJson, std::string* error) {
  if (!opts.outputPngPath.empty() && opts.times.size() == 1u) {
    const bool wrote = svg::RendererImageIO::writeRgbaPixelsToPngFile(
        opts.outputPngPath.c_str(), bitmap.pixels, bitmap.dimensions.x, bitmap.dimensions.y,
        bitmap.rowBytes / 4u);
    if (!wrote) {
      *error = "failed to write output PNG: " + opts.outputPngPath;
      return false;
    }
    (*frameJson)["output_png_path"] = opts.outputPngPath;
  }
  if (opts.includeImage) {
    json imageMeta;
    (void)AttachBitmapImage(out, "render_" + std::to_string(frameIndex), bitmap, false, &imageMeta);
    (*frameJson)["image"] = std::move(imageMeta);
  }
  if (referenceImage.has_value() && opts.times.size() == 1u) {
    json comparison = ComputePixelmatchTileComparison(document, bitmap, *referenceImage,
                                                      opts.threshold, opts.tileSize, opts.topTiles,
                                                      opts.diffPngPath, allowFilesystemIo, error);
    if (!error->empty()) {
      return false;
    }
    (*frameJson)["comparison"] = std::move(comparison);
  }
  return true;
}

bool LoadOptionalReferenceImage(const std::string& path, std::optional<DecodedRgbaImage>* out,
                                std::string* error) {
  if (path.empty()) {
    return true;
  }
  *out = LoadRgbaPngFile(path, error);
  return out->has_value();
}

void ApplyOptionalCanvasSize(svg::SVGDocument& document, int reqW, int reqH, int* canvasWidth,
                             int* canvasHeight) {
  if (reqW > 0 && reqH > 0) {
    *canvasWidth = reqW;
    *canvasHeight = reqH;
    document.setCanvasSize(*canvasWidth, *canvasHeight);
  }
}

}  // namespace

ToolCallResult EditorControlSession::renderTool(const json& arguments) {
  std::string error;
  if (!ensureDocumentLoaded(&error)) {
    return MakeErrorResult(error);
  }
  (void)drainPendingWritebacks();
  RenderToolOptions opts;
  std::optional<DecodedRgbaImage> referenceImage;
  if (!waitUntilIdle(&error) ||
      !ParseRenderToolOptions(arguments, currentTimeSeconds_, options_.allowFilesystemIo, &opts,
                              &error) ||
      !LoadOptionalReferenceImage(opts.referencePngPath, &referenceImage, &error)) {
    return MakeErrorResult(error);
  }
  ApplyOptionalCanvasSize(app_.document().document(), opts.reqW, opts.reqH, &canvasWidth_,
                          &canvasHeight_);

  ToolCallResult out;
  json framesJson = json::array();
  for (std::size_t i = 0; i < opts.times.size(); ++i) {
    const double t = opts.times[i];
    (void)app_.document().setAnimationTime(t);
    currentTimeSeconds_ = t;
    std::vector<CapturedRenderResult> renderResults;
    if (!renderCurrentFrame(&renderResults, &error) || renderResults.empty()) {
      return MakeErrorResult(error.empty() ? "render produced an empty frame" : error);
    }
    const svg::RendererBitmap& bitmap = renderResults.back().renderResult.bitmap;
    json frameJson{{"time_seconds", t}, {"bitmap", BitmapSummary(bitmap)}};
    if (!FinalizeSingleRenderedFrame(app_.document().document(), bitmap, opts, referenceImage,
                                     options_.allowFilesystemIo, i, &out, &frameJson, &error)) {
      return MakeErrorResult(error);
    }
    framesJson.push_back(std::move(frameJson));
  }

  out.body = json{
      {"ok", true},
      {"canvas", {{"width", canvasWidth_}, {"height", canvasHeight_}}},
      {"frame_count", framesJson.size()},
      {"frames", std::move(framesJson)},
      {"attached_image_count", out.images.size()},
      {"source", sourceStateJson()},
  };
  return out;
}

}  // namespace donner::editor::mcp
