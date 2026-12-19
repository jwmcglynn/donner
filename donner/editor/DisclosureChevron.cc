#include "donner/editor/DisclosureChevron.h"

#include "donner/editor/EmbeddedSvgIcon.h"
#include "embed_resources/EditorIcons.h"

namespace donner::editor {

std::vector<EmbeddedSvgIconRequest> DisclosureChevronPrewarmRequests() {
  return {
      {embedded::kEditorChevronSvg, kDisclosureChevronRasterSizePx, /*tintableMask=*/true},
      {embedded::kEditorChevronDownSvg, kDisclosureChevronRasterSizePx, /*tintableMask=*/true},
  };
}

EmbeddedSvgIconRasterPtr CachedDisclosureChevronRaster(bool expanded) {
  static std::weak_ptr<const EmbeddedSvgIconRaster> collapsedCache;
  static std::weak_ptr<const EmbeddedSvgIconRaster> expandedCache;
  std::weak_ptr<const EmbeddedSvgIconRaster>& cached = expanded ? expandedCache : collapsedCache;
  if (EmbeddedSvgIconRasterPtr raster = cached.lock()) {
    return raster;
  }
  EmbeddedSvgIconRasterPtr raster = RenderEmbeddedSvgIconRaster(
      expanded ? embedded::kEditorChevronDownSvg : embedded::kEditorChevronSvg,
      kDisclosureChevronRasterSizePx, /*tintableMask=*/true);
  cached = raster;
  return raster;
}

int DisclosureChevronTextureVariant(bool expanded) {
  return expanded ? 1 : 0;
}

void DrawDisclosureChevron(ImDrawList* drawList, ImTextureID texture, const Vector2d& uvTopLeft,
                           const Vector2d& uvBottomRight, const ImVec2& center, float sizePx,
                           ImU32 tint) {
  if (texture == 0) {
    return;
  }

  const float half = sizePx * 0.5f;
  const ImVec2 topLeft(center.x - half, center.y - half);
  const ImVec2 bottomRight(center.x + half, center.y + half);
  const ImVec2 uvTopLeftVec(static_cast<float>(uvTopLeft.x), static_cast<float>(uvTopLeft.y));
  const ImVec2 uvBottomRightVec(static_cast<float>(uvBottomRight.x),
                                static_cast<float>(uvBottomRight.y));
  drawList->AddImage(texture, topLeft, bottomRight, uvTopLeftVec, uvBottomRightVec, tint);
}

}  // namespace donner::editor
