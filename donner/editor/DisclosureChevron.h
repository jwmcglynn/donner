#pragma once
/// @file
/// Shared tree-disclosure chevron used by both the inspector tree and the
/// LayersPanel so the two trees present one consistent disclosure style.
///
/// The chevron art is editor-authored SVG (donner/editor/icons/chevron.svg and
/// chevron-down.svg), Donner-rendered to a tintable white mask via
/// `RenderEmbeddedSvgIcon`. Two axis-aligned assets (right for collapsed, down
/// for expanded) are used so the mask can be blitted with the sanctioned
/// `AddImage` path rather than a rotated quad.

#include <vector>

#include "donner/base/Vector2.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/ImGuiIncludes.h"

namespace donner::editor {

/// Raster size (device px) for the shared chevron masks. Rendered once each and
/// scaled down at draw time.
inline constexpr int kDisclosureChevronRasterSizePx = 32;

/// Backend-native chevron raster used by live UI presentation.
[[nodiscard]] EmbeddedSvgIconRasterPtr CachedDisclosureChevronRaster(bool expanded);

/// Stable texture-cache key suffix (0 collapsed, 1 expanded) so callers upload
/// and reuse the two chevron masks as distinct textures.
[[nodiscard]] int DisclosureChevronTextureVariant(bool expanded);

/// Both chevron rasterizations, for the shell's startup prewarm batch. The two
/// masks are cached together on first use, so a tree row of either state pays
/// for both.
[[nodiscard]] std::vector<EmbeddedSvgIconRequest> DisclosureChevronPrewarmRequests();

/// Blit an already-uploaded chevron @p texture centered at @p center within a
/// @p sizePx square, tinted @p tint. The texture's valid payload UV range is supplied explicitly.
void DrawDisclosureChevron(ImDrawList* drawList, ImTextureID texture, const Vector2d& uvTopLeft,
                           const Vector2d& uvBottomRight, const ImVec2& center, float sizePx,
                           ImU32 tint);

}  // namespace donner::editor
