#pragma once
/// @file
///
/// Toolbar tool icons, rendered from embedded two-tone SVG art through Donner.
/// Black cores and white halos are preserved so the toolbar and OS cursors use
/// one contrast system on every surface (see `donner/editor/art/STYLE.md`).

#include <cstdint>
#include <functional>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/ToolbarIcon.h"

namespace donner::editor {

/// An icon texture plus the valid CPU-upload or atlas-region UV range.
struct ToolbarIconTexture {
  ImTextureID texture = 0;                      ///< ImGui texture handle.
  Vector2d uvTopLeft = Vector2d::Zero();        ///< Top-left valid payload UV.
  Vector2d uvBottomRight = Vector2d(1.0, 1.0);  ///< Bottom-right valid payload UV.
};

/// Registers a Donner-rendered icon raster with the UI texture cache.
using ToolbarIconTextureProvider =
    std::function<ToolbarIconTexture(std::uint64_t stableId, const EmbeddedSvgIconRaster& raster)>;

/// Embedded SVG source bytes for @p icon.
[[nodiscard]] ResourceLease ToolbarIconSvg(ToolbarIcon icon);

/// Stable texture-cache key for @p icon.
[[nodiscard]] std::uint64_t ToolbarIconTextureKey(ToolbarIcon icon);

/// Backend-native cached raster used by the live editor presentation path.
[[nodiscard]] EmbeddedSvgIconRasterPtr CachedToolbarIconRaster(ToolbarIcon icon);

/// Every toolbar icon rasterization, for the shell's startup prewarm batch.
/// The palette is on screen from the first frame, so all of these are paid
/// during boot whether or not they are prewarmed.
[[nodiscard]] std::vector<EmbeddedSvgIconRequest> ToolbarIconPrewarmRequests();

/// Draw @p icon centered within the button rect `[min, max]`, tinted with
/// @p tintColor. No-op when @p provider is null or the icon can't be uploaded
/// (e.g. headless tests with no GL context), leaving the button blank rather
/// than crashing.
void DrawToolbarIcon(ToolbarIcon icon, const ImVec2& min, const ImVec2& max, ImU32 tintColor,
                     const ToolbarIconTextureProvider& provider);

}  // namespace donner::editor
