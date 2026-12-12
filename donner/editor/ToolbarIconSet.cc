#include "donner/editor/ToolbarIconSet.h"

#include <array>
#include <cstddef>

#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/ToolIconsSvg.h"

namespace donner::editor {
namespace {

/// Raster size for toolbar artwork. Icons display at 20 logical px, so 80 px
/// gives exact 4:1 and 2:1 downsampling at the common 1x and 2x scales.
constexpr int kToolbarIconRasterSizePx = 80;

/// Icon display size inside the button, in logical px.
constexpr float kToolbarIconDisplaySize = 20.0f;

/// Whether `kToolbarIcons` lists every icon at the index of its enum value.
constexpr bool IconsListedInEnumOrder() {
  for (std::size_t index = 0; index < kToolbarIcons.size(); ++index) {
    if (static_cast<std::size_t>(kToolbarIcons[index]) != index) {
      return false;
    }
  }
  return true;
}
static_assert(IconsListedInEnumOrder(), "the bitmap cache indexes kToolbarIcons by enum value");

}  // namespace

ResourceLease ToolbarIconSvg(ToolbarIcon icon) {
  switch (icon) {
    case ToolbarIcon::Select: return embedded::kToolSelectIconSvg;
    case ToolbarIcon::DirectSelect: return embedded::kToolDirectSelectIconSvg;
    case ToolbarIcon::Pen: return embedded::kToolPenIconSvg;
    case ToolbarIcon::Text: return embedded::kToolTextIconSvg;
    case ToolbarIcon::Eyedropper: return embedded::kToolEyedropperIconSvg;
    case ToolbarIcon::Bone: return embedded::kToolBoneIconSvg;
    case ToolbarIcon::PaintNone: return embedded::kPaintNoneIconSvg;
    case ToolbarIcon::PaintSolid: return embedded::kPaintSolidIconSvg;
    case ToolbarIcon::PaintLinear: return embedded::kPaintLinearIconSvg;
    case ToolbarIcon::PaintRadial: return embedded::kPaintRadialIconSvg;
    case ToolbarIcon::Rectangle: return embedded::kToolRectangleIconSvg;
    case ToolbarIcon::Ellipse: return embedded::kToolEllipseIconSvg;
    case ToolbarIcon::Line: return embedded::kToolLineIconSvg;
  }
  return embedded::kToolSelectIconSvg;
}

std::uint64_t ToolbarIconTextureKey(ToolbarIcon icon) {
  constexpr std::uint64_t kIconTextureKeyBase = 0xf700000000000000ull;
  switch (icon) {
    case ToolbarIcon::Select: return kIconTextureKeyBase + 1u;
    case ToolbarIcon::DirectSelect: return kIconTextureKeyBase + 5u;
    case ToolbarIcon::Pen: return kIconTextureKeyBase + 2u;
    case ToolbarIcon::Text: return kIconTextureKeyBase + 3u;
    case ToolbarIcon::Eyedropper: return kIconTextureKeyBase + 4u;
    case ToolbarIcon::Bone: return kIconTextureKeyBase + 6u;
    case ToolbarIcon::PaintNone: return kIconTextureKeyBase + 7u;
    case ToolbarIcon::PaintSolid: return kIconTextureKeyBase + 8u;
    case ToolbarIcon::PaintLinear: return kIconTextureKeyBase + 9u;
    case ToolbarIcon::PaintRadial: return kIconTextureKeyBase + 10u;
    case ToolbarIcon::Rectangle: return kIconTextureKeyBase + 11u;
    case ToolbarIcon::Ellipse: return kIconTextureKeyBase + 12u;
    case ToolbarIcon::Line: return kIconTextureKeyBase + 13u;
  }
  return kIconTextureKeyBase;
}

std::vector<EmbeddedSvgIconRequest> ToolbarIconPrewarmRequests() {
  std::vector<EmbeddedSvgIconRequest> requests;
  requests.reserve(kToolbarIcons.size());
  for (const ToolbarIcon icon : kToolbarIcons) {
    requests.push_back({ToolbarIconSvg(icon), kToolbarIconRasterSizePx, /*tintableMask=*/false});
  }
  return requests;
}

const std::optional<svg::RendererBitmap>& CachedToolbarIconBitmap(ToolbarIcon icon) {
  // Rendered once, on first use, for the process lifetime.
  static const std::array<std::optional<svg::RendererBitmap>, kToolbarIcons.size()> bitmaps = [] {
    std::array<std::optional<svg::RendererBitmap>, kToolbarIcons.size()> rendered;
    for (const ToolbarIcon each : kToolbarIcons) {
      rendered[static_cast<std::size_t>(each)] =
          RenderEmbeddedSvgArtwork(ToolbarIconSvg(each), kToolbarIconRasterSizePx);
    }
    return rendered;
  }();
  return bitmaps[static_cast<std::size_t>(icon)];
}

void DrawToolbarIcon(ToolbarIcon icon, const ImVec2& min, const ImVec2& max, ImU32 tintColor,
                     const ToolbarIconTextureProvider& provider) {
  if (!provider) {
    return;
  }

  const std::optional<svg::RendererBitmap>& bitmap = CachedToolbarIconBitmap(icon);
  if (!bitmap.has_value()) {
    return;
  }

  const ToolbarIconTexture iconTexture = provider(ToolbarIconTextureKey(icon), *bitmap);
  if (iconTexture.texture == 0) {
    return;
  }

  const float centerX = (min.x + max.x) * 0.5f;
  const float centerY = (min.y + max.y) * 0.5f;
  const float half = kToolbarIconDisplaySize * 0.5f;
  const ImVec2 iconMin(centerX - half, centerY - half);
  const ImVec2 iconMax(centerX + half, centerY + half);
  const ImVec2 uvTopLeft(0.0f, 0.0f);
  const ImVec2 uvBottomRight(static_cast<float>(iconTexture.uvBottomRight.x),
                             static_cast<float>(iconTexture.uvBottomRight.y));
  ImGui::GetWindowDrawList()->AddImage(iconTexture.texture, iconMin, iconMax, uvTopLeft,
                                       uvBottomRight, tintColor);
}

}  // namespace donner::editor
