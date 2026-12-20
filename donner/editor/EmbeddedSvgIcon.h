#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "donner/base/PackagedResource.h"
#include "donner/svg/renderer/RendererInterface.h"

namespace donner::editor {

/// Backend-native embedded-icon raster, optionally one region of a shared GPU atlas.
struct EmbeddedSvgIconRaster {
  std::shared_ptr<const svg::RendererTextureSnapshot> textureSnapshot;  ///< GPU atlas owner.
  svg::RendererBitmap bitmap;                 ///< Software pixels; empty for a GPU-resident icon.
  Vector2i atlasOriginPx = Vector2i::Zero();  ///< Tile origin in the atlas.
  Vector2i dimensionsPx = Vector2i::Zero();   ///< Tile dimensions in device pixels.
  bool tintableMask = true;  ///< Sample alpha as a tintable white mask at presentation.

  /// Whether neither backend form contains a usable tile.
  [[nodiscard]] bool empty() const {
    return dimensionsPx.x <= 0 || dimensionsPx.y <= 0 ||
           (textureSnapshot == nullptr && bitmap.empty());
  }

  /// Normalized top-left sampling coordinate within the retained atlas.
  [[nodiscard]] Vector2d uvTopLeft() const {
    if (textureSnapshot == nullptr) {
      return Vector2d::Zero();
    }
    const Vector2i atlas = textureSnapshot->dimensions();
    return atlas.x > 0 && atlas.y > 0 ? Vector2d(static_cast<double>(atlasOriginPx.x) / atlas.x,
                                                 static_cast<double>(atlasOriginPx.y) / atlas.y)
                                      : Vector2d::Zero();
  }

  /// Normalized bottom-right sampling coordinate within the retained atlas.
  [[nodiscard]] Vector2d uvBottomRight() const {
    if (textureSnapshot == nullptr) {
      return Vector2d(1.0, 1.0);
    }
    const Vector2i atlas = textureSnapshot->dimensions();
    return atlas.x > 0 && atlas.y > 0
               ? Vector2d(static_cast<double>(atlasOriginPx.x + dimensionsPx.x) / atlas.x,
                          static_cast<double>(atlasOriginPx.y + dimensionsPx.y) / atlas.y)
               : Vector2d::Zero();
  }
};

using EmbeddedSvgIconRasterPtr = std::shared_ptr<const EmbeddedSvgIconRaster>;

/// Retained embedded-icon cache residency without forcing a texture readback.
struct EmbeddedSvgIconCacheStats {
  std::size_t entries = 0;     ///< Cached icon identities.
  std::size_t gpuAtlases = 0;  ///< Distinct retained atlas snapshots.
  std::uint64_t gpuBytes = 0;  ///< Logical bytes of those atlas textures.
  std::uint64_t cpuBytes = 0;  ///< Retained software bitmap payload bytes.
};

/// Inspect current icon cache residency without materializing GPU pixels.
[[nodiscard]] EmbeddedSvgIconCacheStats GetEmbeddedSvgIconCacheStats();

/**
 * One embedded-SVG rasterization, for the batched atlas path.
 *
 * @see RenderEmbeddedSvgIconBatch
 */
struct EmbeddedSvgIconRequest {
  /// Owns source bytes until this request and any in-flight batch copies retire.
  ResourceLease svgBytes;
  /// Square output bitmap size in device pixels.
  int outputSizePx = 0;
  /// True to normalize to a tintable white alpha mask (\ref donner::editor::RenderEmbeddedSvgIcon
  /// "RenderEmbeddedSvgIcon" semantics), false to preserve authored colors (\ref
  /// RenderEmbeddedSvgArtwork).
  bool tintableMask = true;
};

/**
 * Use an editor-owned renderer for subsequent embedded-SVG rasterization.
 *
 * The editor calls this before its first UI frame so icon rendering reuses the
 * already-created backend/device instead of creating a second headless device.
 * The renderer must outlive the matching reset call.
 */
void ConfigureEmbeddedSvgIconRenderer(svg::RendererInterface& renderer);

/**
 * Stop using the configured renderer before its owner is destroyed.
 *
 * The reset is ignored when another editor has since installed a different
 * renderer, which keeps overlapping editor lifetimes safe.
 */
void ResetEmbeddedSvgIconRenderer(const svg::RendererInterface& expectedRenderer);

/// Render or reuse an embedded SVG in the backend-native form used by the editor UI.
[[nodiscard]] EmbeddedSvgIconRasterPtr RenderEmbeddedSvgIconRaster(
    std::span<const unsigned char> svgBytes, int outputSizePx, bool tintableMask);
[[nodiscard]] inline EmbeddedSvgIconRasterPtr RenderEmbeddedSvgIconRaster(ResourceLease bytes,
                                                                          int outputSizePx,
                                                                          bool tintableMask) {
  return RenderEmbeddedSvgIconRaster(static_cast<std::span<const uint8_t>>(bytes), outputSizePx,
                                     tintableMask);
}
[[nodiscard]] inline EmbeddedSvgIconRasterPtr RenderEmbeddedSvgIconRaster(
    const PackagedResource& resource, int outputSizePx, bool tintableMask) {
  return RenderEmbeddedSvgIconRaster(ResourceLease(resource), outputSizePx, tintableMask);
}

/// Render a batch in backend-native form, sharing atlas snapshots across GPU-resident tiles.
[[nodiscard]] std::vector<EmbeddedSvgIconRasterPtr> RenderEmbeddedSvgIconRasterBatch(
    std::span<const EmbeddedSvgIconRequest> requests);

/**
 * Render an embedded SVG icon resource into a tintable CPU-readable RGBA bitmap.
 *
 * The source SVG is parsed and rasterized through Donner. The returned bitmap
 * is normalized to a white premultiplied-alpha mask so callers can tint it with
 * the current ImGui text color when displaying the resulting texture.
 *
 * @param svgBytes Embedded SVG source bytes.
 * @param outputSizePx Square output bitmap size in device pixels.
 * This explicit CPU API may read back a GPU-resident cached raster. Live editor presentation uses
 * \ref RenderEmbeddedSvgIconRaster instead.
 * @return Rendered icon bitmap, or `std::nullopt` if parsing/rendering fails.
 */
[[nodiscard]] std::optional<svg::RendererBitmap> RenderEmbeddedSvgIcon(
    std::span<const unsigned char> svgBytes, int outputSizePx);
[[nodiscard]] inline std::optional<svg::RendererBitmap> RenderEmbeddedSvgIcon(ResourceLease bytes,
                                                                              int outputSizePx) {
  return RenderEmbeddedSvgIcon(static_cast<std::span<const uint8_t>>(bytes), outputSizePx);
}
[[nodiscard]] inline std::optional<svg::RendererBitmap> RenderEmbeddedSvgIcon(
    const PackagedResource& resource, int outputSizePx) {
  return RenderEmbeddedSvgIcon(ResourceLease(resource), outputSizePx);
}

/**
 * Render embedded SVG artwork while preserving its authored RGBA colors.
 *
 * Use this for small multi-color assets such as the editor's black-core,
 * white-halo tool icons. Single-color affordances should continue to use
 * \ref donner::editor::RenderEmbeddedSvgIcon "RenderEmbeddedSvgIcon" so ImGui can tint their alpha
 * mask.
 *
 * @param svgBytes Embedded SVG source bytes.
 * @param outputSizePx Square output bitmap size in device pixels.
 * @return Rendered artwork, or `std::nullopt` if parsing/rendering fails.
 */
[[nodiscard]] std::optional<svg::RendererBitmap> RenderEmbeddedSvgArtwork(
    std::span<const unsigned char> svgBytes, int outputSizePx);
[[nodiscard]] inline std::optional<svg::RendererBitmap> RenderEmbeddedSvgArtwork(
    ResourceLease bytes, int outputSizePx) {
  return RenderEmbeddedSvgArtwork(static_cast<std::span<const uint8_t>>(bytes), outputSizePx);
}
[[nodiscard]] inline std::optional<svg::RendererBitmap> RenderEmbeddedSvgArtwork(
    const PackagedResource& resource, int outputSizePx) {
  return RenderEmbeddedSvgArtwork(ResourceLease(resource), outputSizePx);
}

/**
 * Rasterize a set of embedded icons and return CPU-readable tiles.
 *
 * This compatibility API explicitly materializes backend-native atlas regions. Live editor
 * presentation uses \ref RenderEmbeddedSvgIconRasterBatch and retains the GPU snapshot.
 *
 * @param requests Icons to rasterize.
 * @return One entry per request, in request order. Entries are `std::nullopt`
 *   for requests that failed to parse or render.
 */
[[nodiscard]] std::vector<std::optional<svg::RendererBitmap>> RenderEmbeddedSvgIconBatch(
    std::span<const EmbeddedSvgIconRequest> requests);

/**
 * Rasterize icons up front so matching live calls reuse their backend-native atlas regions.
 *
 * The editor's first UI frame draws every affordance icon it shows, and each
 * one used to pay its own GPU readback while the frame was blocked on it. Snapshot-capable
 * backends now retain a shared GPU atlas; software retains sliced bitmaps. Source bytes may be
 * released after this call returns.
 *
 * Requests that fail are simply not cached, so the matching single-icon call
 * still falls back to its own rasterization.
 *
 * @param requests Icons to rasterize and cache.
 */
void PrewarmEmbeddedSvgIcons(std::span<const EmbeddedSvgIconRequest> requests);

}  // namespace donner::editor
