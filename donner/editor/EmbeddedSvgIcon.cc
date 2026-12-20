#include "donner/editor/EmbeddedSvgIcon.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "donner/base/Length.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/editor/SerialRenderer.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::editor {
namespace {

std::string_view StringViewFromSpan(std::span<const unsigned char> bytes) {
  return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void NormalizeIconBitmapToTintableAlphaMask(svg::RendererBitmap* bitmap) {
  if (bitmap == nullptr || bitmap->empty()) {
    return;
  }

  for (int y = 0; y < bitmap->dimensions.y; ++y) {
    unsigned char* row = bitmap->pixels.data() + static_cast<std::size_t>(y) * bitmap->rowBytes;
    for (int x = 0; x < bitmap->dimensions.x; ++x) {
      unsigned char* pixel = row + static_cast<std::size_t>(x) * 4u;
      const unsigned char alpha = pixel[3];
      pixel[0] = alpha;
      pixel[1] = alpha;
      pixel[2] = alpha;
    }
  }
  bitmap->alphaType = svg::AlphaType::Premultiplied;
}

/// One shared renderer for all embedded-icon rasterization, created on first
/// use. Icons render lazily from UI-thread panel code only. Constructing a
/// fresh renderer per icon is disproportionately expensive on GPU backends -
/// each construction stands up a full WebGPU instance/adapter/device - and
/// showed up as a stream of duplicate "[Geode/wgpu-native] Adapter:" logs at
/// editor startup.
struct SharedIconRendererState {
  svg::RendererInterface* configuredRenderer = nullptr;
  std::unique_ptr<svg::Renderer> fallbackRenderer;
};

SharedIconRendererState& SharedIconRendererStateInstance() {
  static SharedIconRendererState state;
  return state;
}

svg::RendererInterface& SharedIconRenderer() {
  SharedIconRendererState& state = SharedIconRendererStateInstance();
  if (state.configuredRenderer != nullptr) {
    return *state.configuredRenderer;
  }
  if (state.fallbackRenderer == nullptr) {
    state.fallbackRenderer = std::make_unique<svg::Renderer>(CreateSerialRenderer());
  }
  return *state.fallbackRenderer;
}

/// Parse an embedded icon and size its root viewport to the requested square.
std::optional<svg::SVGDocument> ParseEmbeddedSvgIcon(std::span<const unsigned char> svgBytes,
                                                     int outputSizePx) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parseResult = svg::parser::SVGParser::ParseSVG(StringViewFromSpan(svgBytes), warnings);
  if (parseResult.hasError()) {
    return std::nullopt;
  }

  svg::SVGDocument document = std::move(parseResult.result());
  svg::SVGSVGElement root = document.svgElement();
  root.setWidth(Lengthd(outputSizePx, Lengthd::Unit::Px));
  root.setHeight(Lengthd(outputSizePx, Lengthd::Unit::Px));
  return document;
}

/// Identifies rasterization by content without retaining encoded resource bytes.
struct PrewarmedIconKey {
  std::string digest;
  std::size_t size = 0;
  int outputSizePx = 0;
  bool tintableMask = true;

  bool operator==(const PrewarmedIconKey&) const = default;
};

struct PrewarmedIconKeyHash {
  std::size_t operator()(const PrewarmedIconKey& key) const {
    std::size_t hash = std::hash<std::string>()(key.digest);
    hash = hash * 31u + std::hash<std::size_t>()(key.size);
    hash = hash * 31u + std::hash<int>()(key.outputSizePx);
    return hash * 31u + (key.tintableMask ? 1u : 0u);
  }
};

PrewarmedIconKey KeyForBytes(std::span<const unsigned char> bytes, int outputSizePx,
                             bool tintableMask) {
  return PrewarmedIconKey{ResourceSha256(bytes), bytes.size(), outputSizePx, tintableMask};
}

/// Maximum atlas row width in device pixels.
constexpr int kIconAtlasMaxWidthPx = 1024;
/// Transparent texels separating linearly sampled atlas regions.
constexpr int kIconAtlasGutterPx = 1;

bool ValidIconInput(std::span<const unsigned char> bytes, int outputSizePx) {
  return outputSizePx > 0 && outputSizePx <= kIconAtlasMaxWidthPx - 2 * kIconAtlasGutterPx &&
         !bytes.empty() && bytes.size() <= svg::parser::SVGParser::kDefaultMaximumInputSize;
}

using PrewarmedIconMap =
    std::unordered_map<PrewarmedIconKey, EmbeddedSvgIconRasterPtr, PrewarmedIconKeyHash>;

PrewarmedIconMap& PrewarmedIcons() {
  static PrewarmedIconMap icons;
  return icons;
}

/// Icons rasterized per atlas pass, which bounds peak memory during prewarm.
///
/// A pass has to hold every one of its documents alive until its frame ends:
/// the GPU backend keeps each document's resident geometry and bind groups in
/// components on that document's own registry and consumes them when the frame
/// is submitted (see `donner/svg/renderer/geode/GeodeResidentPathComponent.h`),
/// so releasing a document early draws blank tiles. Peak heap therefore scales
/// with the pass size, and the cost per in-flight document is large: prewarming
/// the editor's fourteen boot icons in one pass measured a 101.5 MB Wasm boot
/// heap high-water, against under 32 MB when they are rasterized a few at a
/// time. On Safari that difference is fatal rather than merely wasteful,
/// because the boot heap has to fit in `INITIAL_MEMORY` - growing the shared
/// memory traps a pooled pthread.
///
/// GPU passes retain one atlas texture without reading it back. Re-measure the boot high-water
/// before raising this document batch bound.
constexpr std::size_t kIconsPerAtlasPass = 4;

/// Copy one square tile out of the atlas into a tightly-packed bitmap.
svg::RendererBitmap SliceAtlasTile(const svg::RendererBitmap& atlas, Vector2i originPx,
                                   int sizePx) {
  svg::RendererBitmap tile;
  tile.dimensions = Vector2i(sizePx, sizePx);
  tile.rowBytes = static_cast<std::size_t>(sizePx) * 4u;
  tile.alphaType = atlas.alphaType;
  tile.pixels.resize(tile.rowBytes * static_cast<std::size_t>(sizePx));

  for (int y = 0; y < sizePx; ++y) {
    const unsigned char* source = atlas.pixels.data() +
                                  static_cast<std::size_t>(originPx.y + y) * atlas.rowBytes +
                                  static_cast<std::size_t>(originPx.x) * 4u;
    unsigned char* destination = tile.pixels.data() + static_cast<std::size_t>(y) * tile.rowBytes;
    std::copy_n(source, tile.rowBytes, destination);
  }
  return tile;
}

EmbeddedSvgIconRasterPtr MakeBitmapRaster(svg::RendererBitmap bitmap, int sizePx,
                                          bool tintableMask) {
  if (bitmap.empty()) {
    return nullptr;
  }
  if (tintableMask) {
    NormalizeIconBitmapToTintableAlphaMask(&bitmap);
  }
  return std::make_shared<EmbeddedSvgIconRaster>(EmbeddedSvgIconRaster{
      .bitmap = std::move(bitmap),
      .dimensionsPx = Vector2i(sizePx, sizePx),
      .tintableMask = tintableMask,
  });
}

EmbeddedSvgIconRasterPtr RenderEmbeddedSvgIconRasterUncached(
    std::span<const unsigned char> svgBytes, int outputSizePx, bool tintableMask) {
  std::optional<svg::SVGDocument> document = ParseEmbeddedSvgIcon(svgBytes, outputSizePx);
  if (!document.has_value()) {
    return nullptr;
  }

  svg::RendererInterface& renderer = SharedIconRenderer();
  renderer.draw(*document);
  if (renderer.supportsTextureSnapshotCompositing()) {
    std::shared_ptr<const svg::RendererTextureSnapshot> texture = renderer.takeTextureSnapshot();
    if (texture == nullptr || texture->dimensions().x < outputSizePx ||
        texture->dimensions().y < outputSizePx) {
      return nullptr;
    }
    return std::make_shared<EmbeddedSvgIconRaster>(EmbeddedSvgIconRaster{
        .textureSnapshot = std::move(texture),
        .dimensionsPx = Vector2i(outputSizePx, outputSizePx),
        .tintableMask = tintableMask,
    });
  }
  return MakeBitmapRaster(renderer.takeSnapshot(), outputSizePx, tintableMask);
}

std::optional<svg::RendererBitmap> MaterializeIconBitmap(const EmbeddedSvgIconRasterPtr& raster) {
  if (raster == nullptr || raster->empty()) {
    return std::nullopt;
  }
  if (!raster->bitmap.empty()) {
    return raster->bitmap;
  }
  const svg::RendererBitmap atlas = raster->textureSnapshot->takeSnapshot();
  if (atlas.empty() || atlas.dimensions.x < raster->atlasOriginPx.x + raster->dimensionsPx.x ||
      atlas.dimensions.y < raster->atlasOriginPx.y + raster->dimensionsPx.y) {
    return std::nullopt;
  }
  svg::RendererBitmap bitmap = SliceAtlasTile(atlas, raster->atlasOriginPx, raster->dimensionsPx.x);
  if (raster->tintableMask) {
    NormalizeIconBitmapToTintableAlphaMask(&bitmap);
  }
  return bitmap;
}

struct IconAtlasSlot {
  std::size_t requestIndex = 0;
  Vector2i originPx = Vector2i::Zero();
  int sizePx = 0;
};

struct PreparedIconAtlasPass {
  std::vector<svg::SVGDocument> documents;
  std::vector<IconAtlasSlot> slots;
  std::vector<svg::AtlasDocumentPlacement> placements;
  Vector2i sizePx = Vector2i::Zero();
};

PreparedIconAtlasPass PrepareIconAtlasPass(std::span<const EmbeddedSvgIconRequest> requests,
                                           std::size_t firstIndex, std::size_t lastIndex) {
  PreparedIconAtlasPass pass;
  const std::size_t passSize = lastIndex - firstIndex;
  pass.documents.reserve(passSize);
  pass.slots.reserve(passSize);

  int cursorX = 0;
  int cursorY = 0;
  int rowHeightPx = 0;
  int atlasWidthPx = 0;
  for (std::size_t i = firstIndex; i < lastIndex; ++i) {
    const EmbeddedSvgIconRequest& request = requests[i];
    if (!ValidIconInput(request.svgBytes.bytes(), request.outputSizePx)) {
      continue;
    }

    std::optional<svg::SVGDocument> document =
        ParseEmbeddedSvgIcon(request.svgBytes, request.outputSizePx);
    if (!document.has_value()) {
      continue;
    }

    const int slotExtentPx = request.outputSizePx + kIconAtlasGutterPx * 2;
    if (cursorX > 0 && cursorX + slotExtentPx > kIconAtlasMaxWidthPx) {
      cursorY += rowHeightPx;
      cursorX = 0;
      rowHeightPx = 0;
    }

    pass.slots.push_back(
        IconAtlasSlot{i, Vector2i(cursorX + kIconAtlasGutterPx, cursorY + kIconAtlasGutterPx),
                      request.outputSizePx});
    pass.documents.push_back(std::move(*document));

    cursorX += slotExtentPx;
    rowHeightPx = std::max(rowHeightPx, slotExtentPx);
    atlasWidthPx = std::max(atlasWidthPx, cursorX);
  }

  pass.placements.reserve(pass.slots.size());
  for (std::size_t slotIndex = 0; slotIndex < pass.slots.size(); ++slotIndex) {
    pass.placements.push_back(
        svg::AtlasDocumentPlacement{&pass.documents[slotIndex], pass.slots[slotIndex].originPx});
  }
  pass.sizePx = Vector2i(atlasWidthPx, cursorY + rowHeightPx);
  return pass;
}

void PublishGpuIconAtlas(const svg::RendererImage& atlas, std::span<const IconAtlasSlot> slots,
                         std::span<const EmbeddedSvgIconRequest> requests,
                         std::vector<EmbeddedSvgIconRasterPtr>& results) {
  for (const IconAtlasSlot& slot : slots) {
    results[slot.requestIndex] = std::make_shared<EmbeddedSvgIconRaster>(EmbeddedSvgIconRaster{
        .textureSnapshot = atlas.textureSnapshot(),
        .atlasOriginPx = slot.originPx,
        .dimensionsPx = Vector2i(slot.sizePx, slot.sizePx),
        .tintableMask = requests[slot.requestIndex].tintableMask,
    });
  }
}

void PublishBitmapIconAtlas(const svg::RendererImage& atlas, std::span<const IconAtlasSlot> slots,
                            std::span<const EmbeddedSvgIconRequest> requests,
                            std::vector<EmbeddedSvgIconRasterPtr>& results) {
  const svg::RendererBitmap& atlasBitmap = atlas.bitmap();
  if (atlasBitmap.empty()) {
    return;
  }
  for (const IconAtlasSlot& slot : slots) {
    svg::RendererBitmap tile = SliceAtlasTile(atlasBitmap, slot.originPx, slot.sizePx);
    if (requests[slot.requestIndex].tintableMask) {
      NormalizeIconBitmapToTintableAlphaMask(&tile);
    }
    results[slot.requestIndex] = std::make_shared<EmbeddedSvgIconRaster>(EmbeddedSvgIconRaster{
        .bitmap = std::move(tile),
        .dimensionsPx = Vector2i(slot.sizePx, slot.sizePx),
        .tintableMask = requests[slot.requestIndex].tintableMask,
    });
  }
}

/// Rasterize one atlas pass while every source document stays alive through capture.
void RenderEmbeddedSvgIconAtlasPass(std::span<const EmbeddedSvgIconRequest> requests,
                                    std::size_t firstIndex, std::size_t lastIndex,
                                    std::vector<EmbeddedSvgIconRasterPtr>& results) {
  PreparedIconAtlasPass pass = PrepareIconAtlasPass(requests, firstIndex, lastIndex);
  if (pass.slots.empty()) {
    return;
  }
  svg::RendererImage atlas =
      svg::RenderDocumentsToAtlasImage(SharedIconRenderer(), pass.placements, pass.sizePx);
  if (atlas.dimensions().x < pass.sizePx.x || atlas.dimensions().y < pass.sizePx.y) {
    return;
  }
  if (atlas.textureSnapshot() != nullptr) {
    PublishGpuIconAtlas(atlas, pass.slots, requests, results);
  } else {
    PublishBitmapIconAtlas(atlas, pass.slots, requests, results);
  }
}

}  // namespace

EmbeddedSvgIconCacheStats GetEmbeddedSvgIconCacheStats() {
  EmbeddedSvgIconCacheStats stats;
  std::unordered_set<const svg::RendererTextureSnapshot*> atlases;
  for (const auto& [key, raster] : PrewarmedIcons()) {
    (void)key;
    if (raster == nullptr) {
      continue;
    }
    ++stats.entries;
    stats.cpuBytes += raster->bitmap.pixels.size();
    if (raster->textureSnapshot != nullptr &&
        atlases.insert(raster->textureSnapshot.get()).second) {
      const Vector2i dimensions = raster->textureSnapshot->dimensions();
      if (dimensions.x > 0 && dimensions.y > 0) {
        stats.gpuBytes += static_cast<std::uint64_t>(dimensions.x) *
                          static_cast<std::uint64_t>(dimensions.y) * 4u;
      }
    }
  }
  stats.gpuAtlases = atlases.size();
  return stats;
}

void ConfigureEmbeddedSvgIconRenderer(svg::RendererInterface& renderer) {
  SharedIconRendererState& state = SharedIconRendererStateInstance();
  if (state.configuredRenderer == &renderer) {
    return;
  }
  PrewarmedIcons().clear();
  state.fallbackRenderer.reset();
  state.configuredRenderer = &renderer;
}

void ResetEmbeddedSvgIconRenderer(const svg::RendererInterface& expectedRenderer) {
  SharedIconRendererState& state = SharedIconRendererStateInstance();
  if (state.configuredRenderer == &expectedRenderer) {
    state.configuredRenderer = nullptr;
    PrewarmedIcons().clear();
  }
}

EmbeddedSvgIconRasterPtr RenderEmbeddedSvgIconRaster(std::span<const unsigned char> svgBytes,
                                                     int outputSizePx, bool tintableMask) {
  if (!ValidIconInput(svgBytes, outputSizePx)) {
    return nullptr;
  }
  const PrewarmedIconKey key = KeyForBytes(svgBytes, outputSizePx, tintableMask);
  PrewarmedIconMap& cached = PrewarmedIcons();
  if (const auto found = cached.find(key); found != cached.end()) {
    return found->second;
  }
  EmbeddedSvgIconRasterPtr raster =
      RenderEmbeddedSvgIconRasterUncached(svgBytes, outputSizePx, tintableMask);
  if (raster != nullptr) {
    cached.insert_or_assign(key, raster);
  }
  return raster;
}

std::optional<svg::RendererBitmap> RenderEmbeddedSvgIcon(std::span<const unsigned char> svgBytes,
                                                         int outputSizePx) {
  return MaterializeIconBitmap(
      RenderEmbeddedSvgIconRaster(svgBytes, outputSizePx, /*tintableMask=*/true));
}

std::optional<svg::RendererBitmap> RenderEmbeddedSvgArtwork(std::span<const unsigned char> svgBytes,
                                                            int outputSizePx) {
  return MaterializeIconBitmap(
      RenderEmbeddedSvgIconRaster(svgBytes, outputSizePx, /*tintableMask=*/false));
}

std::vector<EmbeddedSvgIconRasterPtr> RenderEmbeddedSvgIconRasterBatch(
    std::span<const EmbeddedSvgIconRequest> requests) {
  std::vector<EmbeddedSvgIconRasterPtr> results(requests.size());
  for (std::size_t firstIndex = 0; firstIndex < requests.size(); firstIndex += kIconsPerAtlasPass) {
    RenderEmbeddedSvgIconAtlasPass(
        requests, firstIndex, std::min(firstIndex + kIconsPerAtlasPass, requests.size()), results);
  }
  return results;
}

std::vector<std::optional<svg::RendererBitmap>> RenderEmbeddedSvgIconBatch(
    std::span<const EmbeddedSvgIconRequest> requests) {
  std::vector<std::optional<svg::RendererBitmap>> results(requests.size());
  const std::vector<EmbeddedSvgIconRasterPtr> rasters = RenderEmbeddedSvgIconRasterBatch(requests);
  std::unordered_map<const svg::RendererTextureSnapshot*, svg::RendererBitmap> atlasReadbacks;
  for (std::size_t i = 0; i < rasters.size(); ++i) {
    const EmbeddedSvgIconRasterPtr& raster = rasters[i];
    if (raster == nullptr || raster->empty()) {
      continue;
    }
    if (!raster->bitmap.empty()) {
      results[i] = raster->bitmap;
      continue;
    }
    auto [atlas, inserted] = atlasReadbacks.try_emplace(raster->textureSnapshot.get());
    if (inserted) {
      atlas->second = raster->textureSnapshot->takeSnapshot();
    }
    if (atlas->second.empty() ||
        atlas->second.dimensions.x < raster->atlasOriginPx.x + raster->dimensionsPx.x ||
        atlas->second.dimensions.y < raster->atlasOriginPx.y + raster->dimensionsPx.y) {
      continue;
    }
    svg::RendererBitmap bitmap =
        SliceAtlasTile(atlas->second, raster->atlasOriginPx, raster->dimensionsPx.x);
    if (raster->tintableMask) {
      NormalizeIconBitmapToTintableAlphaMask(&bitmap);
    }
    results[i] = std::move(bitmap);
  }
  return results;
}

void PrewarmEmbeddedSvgIcons(std::span<const EmbeddedSvgIconRequest> requests) {
  PrewarmedIconMap& prewarmed = PrewarmedIcons();

  // Distinct rasterizations only: several affordances share one asset (the
  // subtract-front and subtract-back buttons draw the same Bootstrap glyph),
  // and an already-prewarmed icon needs no second tile.
  std::vector<EmbeddedSvgIconRequest> uniqueRequests;
  std::vector<PrewarmedIconKey> uniqueKeys;
  uniqueRequests.reserve(requests.size());
  uniqueKeys.reserve(requests.size());
  for (const EmbeddedSvgIconRequest& request : requests) {
    if (!ValidIconInput(request.svgBytes.bytes(), request.outputSizePx)) {
      continue;
    }
    const PrewarmedIconKey key =
        KeyForBytes(request.svgBytes.bytes(), request.outputSizePx, request.tintableMask);
    if (prewarmed.contains(key) ||
        std::find(uniqueKeys.begin(), uniqueKeys.end(), key) != uniqueKeys.end()) {
      continue;
    }
    uniqueKeys.push_back(key);
    uniqueRequests.push_back(request);
  }

  std::vector<EmbeddedSvgIconRasterPtr> rasters = RenderEmbeddedSvgIconRasterBatch(uniqueRequests);
  for (std::size_t i = 0; i < rasters.size(); ++i) {
    if (rasters[i] != nullptr) {
      prewarmed.insert_or_assign(uniqueKeys[i], std::move(rasters[i]));
    }
  }
}

}  // namespace donner::editor
