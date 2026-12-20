#include "donner/editor/ToolbarIconSet.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>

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

/// Artwork and texture cache key of one icon.
struct ToolbarIconEntry {
  const PackagedResource* svg;     ///< Embedded SVG artwork.
  std::uint64_t textureKeyOffset;  ///< Offset of the icon's texture key from the toolbar base.
};

/// Every icon's entry, indexed by enum value. A new icon takes the next unused key offset.
constexpr ToolbarIconEntry kIconEntries[] = {
    {&embedded::kToolSelectIconSvg, 1u},     {&embedded::kToolDirectSelectIconSvg, 5u},
    {&embedded::kToolPenIconSvg, 2u},        {&embedded::kToolTextIconSvg, 3u},
    {&embedded::kToolEyedropperIconSvg, 4u}, {&embedded::kToolBoneIconSvg, 6u},
    {&embedded::kPaintNoneIconSvg, 7u},      {&embedded::kPaintSolidIconSvg, 8u},
    {&embedded::kPaintLinearIconSvg, 9u},    {&embedded::kPaintRadialIconSvg, 10u},
    {&embedded::kToolRectangleIconSvg, 11u}, {&embedded::kToolEllipseIconSvg, 12u},
    {&embedded::kToolLineIconSvg, 13u},
};
static_assert(std::size(kIconEntries) == kToolbarIcons.size(),
              "every toolbar icon needs a row in kIconEntries");

}  // namespace

ResourceLease ToolbarIconSvg(ToolbarIcon icon) {
  const std::size_t index = static_cast<std::size_t>(icon);
  return index < std::size(kIconEntries) ? *kIconEntries[index].svg : embedded::kToolSelectIconSvg;
}

std::uint64_t ToolbarIconTextureKey(ToolbarIcon icon) {
  constexpr std::uint64_t kIconTextureKeyBase = 0xf700000000000000ull;
  const std::size_t index = static_cast<std::size_t>(icon);
  return kIconTextureKeyBase +
         (index < std::size(kIconEntries) ? kIconEntries[index].textureKeyOffset : 0u);
}

std::vector<EmbeddedSvgIconRequest> ToolbarIconPrewarmRequests() {
  std::vector<EmbeddedSvgIconRequest> requests;
  requests.reserve(kToolbarIcons.size());
  for (const ToolbarIcon icon : kToolbarIcons) {
    requests.push_back({ToolbarIconSvg(icon), kToolbarIconRasterSizePx, /*tintableMask=*/false});
  }
  return requests;
}

EmbeddedSvgIconRasterPtr CachedToolbarIconRaster(ToolbarIcon icon) {
  static std::array<std::weak_ptr<const EmbeddedSvgIconRaster>, kToolbarIcons.size()> cached;
  std::weak_ptr<const EmbeddedSvgIconRaster>& entry = cached[static_cast<std::size_t>(icon)];
  if (EmbeddedSvgIconRasterPtr raster = entry.lock()) {
    return raster;
  }
  EmbeddedSvgIconRasterPtr raster = RenderEmbeddedSvgIconRaster(
      ToolbarIconSvg(icon), kToolbarIconRasterSizePx, /*tintableMask=*/false);
  entry = raster;
  return raster;
}

void DrawToolbarIcon(ToolbarIcon icon, const ImVec2& min, const ImVec2& max, ImU32 tintColor,
                     const ToolbarIconTextureProvider& provider) {
  if (!provider) {
    return;
  }

  const EmbeddedSvgIconRasterPtr raster = CachedToolbarIconRaster(icon);
  if (raster == nullptr) {
    return;
  }

  const ToolbarIconTexture iconTexture = provider(ToolbarIconTextureKey(icon), *raster);
  if (iconTexture.texture == 0) {
    return;
  }

  const float centerX = (min.x + max.x) * 0.5f;
  const float centerY = (min.y + max.y) * 0.5f;
  const float half = kToolbarIconDisplaySize * 0.5f;
  const ImVec2 iconMin(centerX - half, centerY - half);
  const ImVec2 iconMax(centerX + half, centerY + half);
  const ImVec2 uvTopLeft(static_cast<float>(iconTexture.uvTopLeft.x),
                         static_cast<float>(iconTexture.uvTopLeft.y));
  const ImVec2 uvBottomRight(static_cast<float>(iconTexture.uvBottomRight.x),
                             static_cast<float>(iconTexture.uvBottomRight.y));
  ImGui::GetWindowDrawList()->AddImage(iconTexture.texture, iconMin, iconMax, uvTopLeft,
                                       uvBottomRight, tintColor);
}

}  // namespace donner::editor
