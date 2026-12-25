#include "donner/svg/text/CbdtGlyph.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "donner/svg/resources/FontManager.h"
#include "donner/svg/resources/RasterImageDecoder.h"
#include "donner/svg/text/BitmapGlyphUtils.h"

namespace donner::svg {
namespace {

constexpr std::uint32_t kMaximumCbdtStrikes = 64;
constexpr std::uint32_t kMaximumIndexSubtables = 1024;

class Reader {
public:
  explicit Reader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

  std::optional<std::uint8_t> u8(std::size_t offset) const {
    return offset < bytes_.size() ? std::optional(bytes_[offset]) : std::nullopt;
  }

  std::optional<std::int8_t> i8(std::size_t offset) const {
    const auto v = u8(offset);
    return v ? std::optional(static_cast<std::int8_t>(*v)) : std::nullopt;
  }

  std::optional<std::uint16_t> u16(std::size_t offset) const {
    if (offset > bytes_.size() || bytes_.size() - offset < 2) {
      return std::nullopt;
    }
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes_[offset]) << 8) |
                                      bytes_[offset + 1]);
  }

  std::optional<std::uint32_t> u32(std::size_t offset) const {
    const auto high = u16(offset);
    const auto low = u16(offset + 2);
    return high && low ? std::optional((static_cast<std::uint32_t>(*high) << 16) | *low)
                       : std::nullopt;
  }

  std::optional<std::span<const std::uint8_t>> span(std::size_t offset, std::size_t length) const {
    return offset <= bytes_.size() && length <= bytes_.size() - offset
               ? std::optional(bytes_.subspan(offset, length))
               : std::nullopt;
  }

  std::size_t size() const { return bytes_.size(); }

private:
  std::span<const std::uint8_t> bytes_;
};

struct CbdtRecord {
  int strikeIndex = -1;
  std::uint8_t ppemY = 0;
  std::int8_t bearingX = 0;
  std::int8_t bearingY = 0;
  std::span<const std::uint8_t> png;
  details::RasterImageInfo image;
};

struct GlyphDataSlice {
  std::size_t start = 0;
  std::size_t end = 0;
  std::optional<std::int8_t> subtableBearingX;
  std::optional<std::int8_t> subtableBearingY;
};

std::optional<GlyphDataSlice> ResolveFormat1Or3Slice(const Reader& cblc, std::size_t subtableOffset,
                                                     bool wideOffsets,
                                                     std::uint32_t imageDataOffset,
                                                     std::size_t glyphOrdinal) {
  const std::size_t stride = wideOffsets ? 4u : 2u;
  const std::size_t offPos = subtableOffset + 8u + glyphOrdinal * stride;
  const auto relStart =
      wideOffsets ? cblc.u32(offPos) : std::optional<std::uint32_t>(cblc.u16(offPos).value_or(0u));
  const auto relEnd = wideOffsets
                          ? cblc.u32(offPos + 4u)
                          : std::optional<std::uint32_t>(cblc.u16(offPos + 2u).value_or(0u));
  if (offPos + stride * 2u > cblc.size() || !relStart || !relEnd || *relEnd <= *relStart) {
    return std::nullopt;
  }
  return GlyphDataSlice{static_cast<std::size_t>(imageDataOffset) + *relStart,
                        static_cast<std::size_t>(imageDataOffset) + *relEnd, std::nullopt,
                        std::nullopt};
}

std::optional<GlyphDataSlice> ResolveFormat2Slice(const Reader& cblc, std::size_t subtableOffset,
                                                  std::uint32_t imageDataOffset,
                                                  std::size_t glyphOrdinal) {
  const auto imageSize = cblc.u32(subtableOffset + 8u);
  const auto bx = cblc.i8(subtableOffset + 14u);
  const auto by = cblc.i8(subtableOffset + 15u);
  if (!imageSize || *imageSize == 0u || !bx || !by) {
    return std::nullopt;
  }
  const std::size_t start = static_cast<std::size_t>(imageDataOffset) + glyphOrdinal * *imageSize;
  return GlyphDataSlice{start, start + *imageSize, *bx, *by};
}

std::optional<GlyphDataSlice> ResolveIndexSubtableSlice(const Reader& cblc,
                                                        std::size_t subtableOffset,
                                                        std::uint16_t indexFormat,
                                                        std::uint32_t imageDataOffset,
                                                        std::size_t glyphOrdinal) {
  if (indexFormat == 1u || indexFormat == 3u) {
    return ResolveFormat1Or3Slice(cblc, subtableOffset, indexFormat == 1u, imageDataOffset,
                                  glyphOrdinal);
  }
  return indexFormat == 2u
             ? ResolveFormat2Slice(cblc, subtableOffset, imageDataOffset, glyphOrdinal)
             : std::nullopt;
}

struct PngBearingHeader {
  std::int8_t bearingX = 0;
  std::int8_t bearingY = 0;
  std::size_t pngLenOffset = 0;
};

std::optional<PngBearingHeader> ReadCbdtBearingHeader(const Reader& cbdt, std::uint16_t imageFormat,
                                                      const GlyphDataSlice& slice) {
  if (imageFormat == 17u || imageFormat == 18u) {
    const auto bx = cbdt.i8(slice.start + 2u);
    const auto by = cbdt.i8(slice.start + 3u);
    if (!bx || !by) {
      return std::nullopt;
    }
    return PngBearingHeader{*bx, *by, slice.start + (imageFormat == 17u ? 5u : 8u)};
  }
  if (!slice.subtableBearingX || !slice.subtableBearingY) {
    return std::nullopt;
  }
  return PngBearingHeader{*slice.subtableBearingX, *slice.subtableBearingY, slice.start};
}

std::optional<CbdtRecord> InspectCbdtPngRecord(const Reader& cbdt, const GlyphDataSlice& slice,
                                               const PngBearingHeader& header, int strikeIndex,
                                               std::uint8_t ppemY) {
  const auto pngLen = cbdt.u32(header.pngLenOffset);
  const std::size_t pngStart = header.pngLenOffset + 4u;
  if (!pngLen || *pngLen == 0u || pngStart > slice.end || *pngLen > slice.end - pngStart) {
    return std::nullopt;
  }
  const auto pngSpan = cbdt.span(pngStart, *pngLen);
  const auto info = pngSpan
                        ? details::InspectRasterImage(*pngSpan, details::kMaximumBitmapGlyphBytes)
                        : std::nullopt;
  const int maxDim = static_cast<int>(details::kMaximumBitmapGlyphDimension);
  if (!info || info->width <= 0 || info->height <= 0 || info->width > maxDim ||
      info->height > maxDim) {
    return std::nullopt;
  }
  return CbdtRecord{strikeIndex, ppemY, header.bearingX, header.bearingY, *pngSpan, *info};
}

std::optional<CbdtRecord> ExtractGlyphFromSubtable(const Reader& cblc, const Reader& cbdt,
                                                   std::size_t subtableOffset,
                                                   std::uint16_t firstGlyph, std::uint16_t glyphId,
                                                   int strikeIndex, std::uint8_t ppemY) {
  const auto indexFormat = cblc.u16(subtableOffset);
  const auto imageFormat = cblc.u16(subtableOffset + 2u);
  const auto imageDataOffset = cblc.u32(subtableOffset + 4u);
  if (!indexFormat || !imageFormat || !imageDataOffset || *imageFormat < 17u ||
      *imageFormat > 19u) {
    return std::nullopt;
  }
  const auto slice = ResolveIndexSubtableSlice(cblc, subtableOffset, *indexFormat, *imageDataOffset,
                                               static_cast<std::size_t>(glyphId - firstGlyph));
  if (!slice || slice->end > cbdt.size() || slice->end <= slice->start) {
    return std::nullopt;
  }
  const auto header = ReadCbdtBearingHeader(cbdt, *imageFormat, *slice);
  return header ? InspectCbdtPngRecord(cbdt, *slice, *header, strikeIndex, ppemY) : std::nullopt;
}

struct StrikeDescriptor {
  std::uint32_t arrayOffset = 0;
  std::uint32_t numSubtables = 0;
  std::uint8_t ppemY = 0;
};

std::optional<StrikeDescriptor> ReadStrikeForGlyph(const Reader& cblc, std::size_t sizeOffset,
                                                   std::uint16_t glyphId) {
  if (sizeOffset + 48u > cblc.size()) {
    return std::nullopt;
  }
  const std::uint32_t arrayOffset = *cblc.u32(sizeOffset);
  const std::uint32_t numSubtables = *cblc.u32(sizeOffset + 8u);
  const std::uint16_t startGlyph = *cblc.u16(sizeOffset + 40u);
  const std::uint16_t endGlyph = *cblc.u16(sizeOffset + 42u);
  const std::uint8_t ppemY = *cblc.u8(sizeOffset + 45u);
  const std::uint8_t bitDepth = *cblc.u8(sizeOffset + 46u);
  const bool valid = numSubtables <= kMaximumIndexSubtables && ppemY > 0u && bitDepth == 32u &&
                     glyphId >= startGlyph && glyphId <= endGlyph;
  return valid ? std::optional(StrikeDescriptor{arrayOffset, numSubtables, ppemY}) : std::nullopt;
}

std::optional<CbdtRecord> SearchStrikeSubtables(const Reader& cblc, const Reader& cbdt,
                                                std::size_t sizeOffset, std::uint16_t glyphId,
                                                int strikeIndex) {
  const auto strike = ReadStrikeForGlyph(cblc, sizeOffset, glyphId);
  if (!strike) {
    return std::nullopt;
  }
  for (std::uint32_t sub = 0; sub < strike->numSubtables; ++sub) {
    const std::size_t entryOff =
        static_cast<std::size_t>(strike->arrayOffset) + static_cast<std::size_t>(sub) * 8u;
    const auto firstGlyph = cblc.u16(entryOff);
    const auto lastGlyph = cblc.u16(entryOff + 2u);
    const auto addOffset = cblc.u32(entryOff + 4u);
    if (firstGlyph && lastGlyph && addOffset && glyphId >= *firstGlyph && glyphId <= *lastGlyph) {
      const std::size_t subtableOffset =
          static_cast<std::size_t>(strike->arrayOffset) + static_cast<std::size_t>(*addOffset);
      return ExtractGlyphFromSubtable(cblc, cbdt, subtableOffset, *firstGlyph, glyphId, strikeIndex,
                                      strike->ppemY);
    }
  }
  return std::nullopt;
}

bool ValidCbdtHeaders(const Reader& cblc, const Reader& cbdt, std::uint32_t& numSizes) {
  const auto sizes = cblc.u32(4);
  if (cblc.u16(0) != 3u || cblc.u16(2) != 0u || cbdt.u16(0) != 3u || cbdt.u16(2) != 0u || !sizes ||
      *sizes == 0u || *sizes > kMaximumCbdtStrikes) {
    return false;
  }
  numSizes = *sizes;
  return true;
}

bool ValidCbdtRequest(const FontManager& manager, FontHandle font, int glyphIndex,
                      float requestedScale) {
  return font && manager.isValidatedFont(font) && glyphIndex >= 0 &&
         glyphIndex <= std::numeric_limits<std::uint16_t>::max() && std::isfinite(requestedScale) &&
         requestedScale > 0.0f;
}

std::optional<CbdtRecord> SelectCbdtRecord(const FontManager& manager, FontHandle font,
                                           int glyphIndex, float requestedScale) {
  if (!ValidCbdtRequest(manager, font, glyphIndex, requestedScale)) {
    return std::nullopt;
  }
  const auto cblcBytes = manager.sfntTable(font, "CBLC");
  const auto cbdtBytes = manager.sfntTable(font, "CBDT");
  std::uint32_t numSizes = 0;
  if (!cblcBytes || !cbdtBytes ||
      !ValidCbdtHeaders(Reader(*cblcBytes), Reader(*cbdtBytes), numSizes)) {
    return std::nullopt;
  }
  const Reader cblc(*cblcBytes);
  const Reader cbdt(*cbdtBytes);
  const auto glyphId = static_cast<std::uint16_t>(glyphIndex);
  std::optional<CbdtRecord> best;
  for (std::uint32_t strikeIdx = 0; strikeIdx < numSizes; ++strikeIdx) {
    const std::size_t sizeOffset = 8u + static_cast<std::size_t>(strikeIdx) * 48u;
    if (auto candidate =
            SearchStrikeSubtables(cblc, cbdt, sizeOffset, glyphId, static_cast<int>(strikeIdx))) {
      if (!best || candidate->ppemY > best->ppemY) {
        best = candidate;
      }
    }
  }
  return best;
}

void PremultiplyRgba(std::vector<std::uint8_t>& rgba) {
  for (std::size_t i = 0; i + 3u < rgba.size(); i += 4u) {
    const std::uint16_t alpha = rgba[i + 3u];
    for (std::size_t channel = 0; channel < 3u; ++channel) {
      rgba[i + channel] = static_cast<std::uint8_t>(
          (static_cast<std::uint16_t>(rgba[i + channel]) * alpha + 127u) / 255u);
    }
  }
}

}  // namespace

std::optional<TextBackend::BitmapGlyphMetrics> CbdtGlyphMetrics(const FontManager& manager,
                                                                FontHandle font, int glyphIndex,
                                                                float requestedScale) {
  const auto record = SelectCbdtRecord(manager, font, glyphIndex, requestedScale);
  const auto head = manager.sfntTable(font, "head");
  const auto unitsPerEm = head && head->size() >= 20u ? Reader(*head).u16(18) : std::nullopt;
  if (!record || !unitsPerEm || *unitsPerEm == 0u) {
    return std::nullopt;
  }
  const double bitmapScale =
      static_cast<double>(requestedScale) * *unitsPerEm / static_cast<double>(record->ppemY);
  if (!std::isfinite(bitmapScale) || bitmapScale <= 0.0) {
    return std::nullopt;
  }
  return TextBackend::BitmapGlyphMetrics{
      .font = font,
      .glyphIndex = glyphIndex,
      .selectedStrikeIndex = record->strikeIndex,
      .width = record->image.width,
      .height = record->image.height,
      .rgbaBytes = record->image.rgbaBytes,
      .bearingX = static_cast<double>(record->bearingX) * bitmapScale,
      .bearingY = static_cast<double>(record->bearingY) * bitmapScale,
      .scale = bitmapScale,
      .requestedScale = requestedScale,
  };
}

std::optional<TextBackend::BitmapGlyph> DecodeCbdtGlyph(
    const FontManager& manager, FontHandle font, int glyphIndex, float requestedScale,
    const TextBackend::BitmapGlyphMetrics& admitted, std::size_t maximumRgbaBytes) {
  const auto current = CbdtGlyphMetrics(manager, font, glyphIndex, requestedScale);
  const auto record = SelectCbdtRecord(manager, font, glyphIndex, requestedScale);
  if (!current || *current != admitted || !record || current->rgbaBytes > maximumRgbaBytes) {
    return std::nullopt;
  }
  const details::RasterImageInfo imageInfo{current->width, current->height, current->rgbaBytes};
  auto image = details::DecodeRasterImage(record->png, imageInfo, maximumRgbaBytes);
  if (!image) {
    return std::nullopt;
  }
  PremultiplyRgba(image->data);
  return TextBackend::BitmapGlyph{
      .rgbaPixels = std::move(image->data),
      .width = current->width,
      .height = current->height,
      .bearingX = current->bearingX,
      .bearingY = current->bearingY,
      .scale = current->scale,
  };
}

}  // namespace donner::svg
