/// @file
/// Implementation of EditorShell's direct-to-framebuffer presentation seam.

#include "donner/editor/EditorShellPresentation.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <utility>

#include "donner/editor/RenderPanePresenter.h"
#include "donner/editor/TracyWrapper.h"

namespace donner::editor {

#ifdef DONNER_EDITOR_WGPU
namespace {

double ElapsedMs(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
      .count();
}

}  // namespace
#endif

PresentedFrameTileGeometry PresentedGeometryFromTileView(const GlTextureCache::TileView& tile) {
  PresentedFrameTileGeometry geometry{
      .canvasOffsetDoc = tile.canvasOffsetDoc,
      .bitmapDimsDoc = tile.bitmapDimsDoc,
      .dragTranslationDoc = tile.dragTranslationDoc,
      .documentFromCachedDocument = tile.documentFromCachedDocument,
      .isDragTarget = tile.isDragTarget,
  };
  return geometry;
}

#ifdef DONNER_EDITOR_WGPU

namespace {

Box2d FramebufferClipFromScreenBox(const Box2d& screenBox,
                                   const Vector2d& framebufferFromLogicalScale) {
  return RoundOutwardToWholePixels(Box2d(screenBox.topLeft * framebufferFromLogicalScale,
                                         screenBox.bottomRight * framebufferFromLogicalScale));
}

/// Push a clip in framebuffer pixels. A clip is composed with the current transform, and drawing a
/// tile leaves its texture transform active, so the transform is reset first.
void PushFramebufferClip(svg::RendererGeode& renderer, const Box2d& clipRect) {
  svg::ResolvedClip clip;
  clip.clipRect = clipRect;
  renderer.setTransform(Transform2d());
  renderer.pushClip(clip);
}

/// Draw the overview tiles of \p frame beside its active raster.
/// @param drawTile Draws one tile and returns whether it did.
/// @param cost Receives the number of overview tiles drawn and the time taken.
/// @return The clip that is left for the active tiles.
template <typename DrawTile>
Box2d DrawOverviewBesideActiveTiles(svg::RendererGeode& renderer, const FramePresentation& frame,
                                    const Box2d& framebufferClipRect,
                                    const Transform2d& framebufferFromDocument,
                                    const DrawTile& drawTile,
                                    FrameCostBreakdown::DirectPresentation& cost) {
  if (frame.overviewTiles().empty()) {
    return framebufferClipRect;
  }
  const auto start = std::chrono::steady_clock::now();
  const PresentedOverviewSplit split = SplitClipForOverview(
      framebufferClipRect, framebufferFromDocument.transformBox(frame.rasterDocumentRect()));
  for (const Box2d& overviewClipRect : split.overviewClips) {
    PushFramebufferClip(renderer, overviewClipRect);
    for (const GlTextureCache::TileView& tile : frame.overviewTiles()) {
      if (drawTile(tile)) {
        ++cost.overviewTileDrawCount;
      }
    }
    renderer.popClip();
  }
  cost.overviewTilesMs = ElapsedMs(start);
  return split.activeClip;
}

}  // namespace

FrameCostBreakdown::DirectPresentation DrawDocumentPresentationToFramebuffer(
    FramebufferCheckerboardRenderer& checkerboard, svg::RendererGeode& renderer,
    const gui::EditorWindowWgpuRenderTarget& target, const FramePresentation& frame) {
  if (!frame.documentClipRect().has_value()) {
    return {};
  }
  const auto& imageClipRect = *frame.documentClipRect();

  FrameCostBreakdown::DirectPresentation cost;
  const auto totalStart = std::chrono::steady_clock::now();
  if (!target.texture.isValid() || target.framebufferSizePx.x <= 0 ||
      target.framebufferSizePx.y <= 0) {
    return cost;
  }

  svg::RenderViewport renderViewport;
  renderViewport.size = Vector2d(static_cast<double>(target.framebufferSizePx.x),
                                 static_cast<double>(target.framebufferSizePx.y));
  renderViewport.devicePixelRatio = 1.0;

  const auto checkerboardStart = std::chrono::steady_clock::now();
  cost.checkerboardDrawCount =
      checkerboard.draw(target, imageClipRect, target.framebufferFromLogicalScale);
  cost.checkerboardMs = ElapsedMs(checkerboardStart);

  renderer.setTargetTexture(target.texture);
  renderer.setPreserveTargetOnBeginFrame(true);
  renderer.beginFrame(renderViewport);

  const Transform2d framebufferFromDocument =
      frame.framebufferFromDocument(target.framebufferFromLogicalScale);
  const Box2d framebufferClipRect =
      FramebufferClipFromScreenBox(imageClipRect, target.framebufferFromLogicalScale);

  const auto computeTileQuad = [&](const GlTextureCache::TileView& tile) {
    if (tile.textureSnapshot == nullptr) {
      return std::optional<PresentedTileQuad>();
    }

    const std::optional<PresentedTileQuad> tileQuad = ComputePresentedTileQuad(
        PresentedGeometryFromTileView(tile), framebufferFromDocument, std::nullopt);
    if (!tileQuad.has_value() ||
        !PresentedTileQuadIntersectsScreenRect(*tileQuad, framebufferClipRect)) {
      return std::optional<PresentedTileQuad>();
    }
    return tileQuad;
  };
  const auto drawTile = [&](const GlTextureCache::TileView& tile) {
    const std::optional<PresentedTileQuad> tileQuad = computeTileQuad(tile);
    if (!tileQuad.has_value()) {
      return false;
    }

    const Vector2i textureSizePx = tile.textureSnapshot->dimensions();
    const std::optional<Transform2d> framebufferFromTexture =
        ComputePresentedOutputFromTextureTransform(*tileQuad, textureSizePx);
    if (!framebufferFromTexture.has_value()) {
      return false;
    }

    renderer.setTransform(*framebufferFromTexture);
    const Box2d targetRect(Vector2d::Zero(), Vector2d(static_cast<double>(textureSizePx.x),
                                                      static_cast<double>(textureSizePx.y)));
    renderer.drawTextureSnapshot(*tile.textureSnapshot, targetRect, tile.opacity);
    return true;
  };

  const Box2d activeClipRect = DrawOverviewBesideActiveTiles(
      renderer, frame, framebufferClipRect, framebufferFromDocument, drawTile, cost);
  const auto activeTilesStart = std::chrono::steady_clock::now();
  PushFramebufferClip(renderer, activeClipRect);
  bool replacementPaintDrawn = false;
  for (const GlTextureCache::TileView& tile : frame.tiles()) {
    if (frame.replacementPaint().has_value() &&
        tile.layerEntity == frame.replacementPaint()->livePathPreview->entity) {
      if (!replacementPaintDrawn) {
        auto paint = *frame.replacementPaint();
        paint.canvasFromDoc = framebufferFromDocument;
        OverlayRenderer::drawChromeFromSnapshot(renderer, paint);
        replacementPaintDrawn = true;
      }
      continue;
    }
    if (drawTile(tile)) {
      ++cost.activeTileDrawCount;
    }
  }
  cost.activeTilesMs = ElapsedMs(activeTilesStart);

  renderer.popClip();
  const auto rendererEndFrameStart = std::chrono::steady_clock::now();
  renderer.endFrame();
  cost.rendererEndFrameMs = ElapsedMs(rendererEndFrameStart);
  renderer.clearTargetTexture();
  cost.totalMs = ElapsedMs(totalStart);
  return cost;
}

double DrawImmediateChromeToFramebuffer(svg::RendererGeode& renderer,
                                        const gui::EditorWindowWgpuRenderTarget& target,
                                        const FramePresentation& frame) {
  const auto& paneClipRect = frame.paneClipRect();
  const auto& snapshot = frame.chrome();

  const auto start = std::chrono::steady_clock::now();
  if (!target.texture.isValid() || target.framebufferSizePx.x <= 0 ||
      target.framebufferSizePx.y <= 0) {
    return 0.0;
  }

  svg::RenderViewport renderViewport;
  renderViewport.size = Vector2d(static_cast<double>(target.framebufferSizePx.x),
                                 static_cast<double>(target.framebufferSizePx.y));
  renderViewport.devicePixelRatio = 1.0;

  renderer.setTargetTexture(target.texture);
  renderer.setPreserveTargetOnBeginFrame(true);
  renderer.beginFrame(renderViewport);

  svg::ResolvedClip clip;
  clip.clipRect = FramebufferClipFromScreenBox(paneClipRect, target.framebufferFromLogicalScale);
  renderer.setTransform(Transform2d());
  renderer.pushClip(clip);

  OverlayRenderer::drawChromeFromSnapshot(renderer, [&] {
    auto placed = snapshot;
    placed.canvasFromDoc = frame.framebufferFromDocument(target.framebufferFromLogicalScale);
    return placed;
  }());

  renderer.popClip();
  renderer.endFrame();
  renderer.clearTargetTexture();
  return ElapsedMs(start);
}

FramebufferCheckerboardRenderer::FramebufferCheckerboardRenderer(
    std::shared_ptr<geode::GeodeDevice> device)
    : device_(std::move(device)) {}

std::optional<geode::CheckerboardScissorPx>
FramebufferCheckerboardRenderer::ScissorRectFromScreenBox(
    const Box2d& screenBox, const Vector2d& framebufferFromLogicalScale,
    const Vector2i& framebufferSizePx) {
  if (framebufferFromLogicalScale.x <= 0.0 || framebufferFromLogicalScale.y <= 0.0 ||
      framebufferSizePx.x <= 0 || framebufferSizePx.y <= 0) {
    return std::nullopt;
  }

  const double maxX = static_cast<double>(framebufferSizePx.x);
  const double maxY = static_cast<double>(framebufferSizePx.y);
  const double left =
      std::clamp(std::floor(screenBox.topLeft.x * framebufferFromLogicalScale.x), 0.0, maxX);
  const double top =
      std::clamp(std::floor(screenBox.topLeft.y * framebufferFromLogicalScale.y), 0.0, maxY);
  const double right =
      std::clamp(std::ceil(screenBox.bottomRight.x * framebufferFromLogicalScale.x), 0.0, maxX);
  const double bottom =
      std::clamp(std::ceil(screenBox.bottomRight.y * framebufferFromLogicalScale.y), 0.0, maxY);
  if (left >= right || top >= bottom) {
    return std::nullopt;
  }

  return geode::CheckerboardScissorPx{
      .x = static_cast<std::uint32_t>(left),
      .y = static_cast<std::uint32_t>(top),
      .width = static_cast<std::uint32_t>(right - left),
      .height = static_cast<std::uint32_t>(bottom - top),
  };
}

int FramebufferCheckerboardRenderer::draw(const gui::EditorWindowWgpuRenderTarget& target,
                                          const Box2d& imageClipRect,
                                          const Vector2d& framebufferFromLogicalScale) {
  if (device_ == nullptr || !target.texture.isValid()) {
    return 0;
  }

  const std::optional<geode::CheckerboardScissorPx> scissor = ScissorRectFromScreenBox(
      imageClipRect, framebufferFromLogicalScale, target.framebufferSizePx);
  if (!scissor.has_value()) {
    return 0;
  }

  // Appearance comes from the shared checkerboard constants, not from local
  // literals, so every surface that shows the checkerboard lands on identical
  // cells for the same document.
  static_assert(kFramebufferCheckerboardSize == geode::kTransparencyCheckerboardCellLogicalPx);
  geode::CheckerboardUnderlayParams params;
  params.devicePixelRatio = framebufferFromLogicalScale.x;
  params.cellSizeLogicalPx = kFramebufferCheckerboardSize;
  // The window framebuffer *is* the anchor: the pattern is fixed to the window
  // and the document slides over it, so the target's own origin is the anchor.
  params.originOffsetPx = Vector2d::Zero();
  params.scissorPx = scissor;

  gpu::Result<gpu::TextureDescriptor> descriptor =
      device_->runtimeDevice().textureDescriptor(target.texture);
  if (descriptor.hasError()) {
    return 0;
  }
  const Vector2i attachmentSizePx(static_cast<int>(descriptor.result().size.width),
                                  static_cast<int>(descriptor.result().size.height));
  if (attachmentSizePx != target.framebufferSizePx) {
    return 0;
  }

  // The document tiles are drawn on top of this in the same frame, so the
  // checkerboard overwrites the scissored region rather than blending under it.
  return checkerboardPass_.draw(*device_, target.texture, attachmentSizePx, params,
                                geode::GeodeCheckerboardPipeline::BlendMode::Replace)
             ? 1
             : 0;
}

#endif

}  // namespace donner::editor
