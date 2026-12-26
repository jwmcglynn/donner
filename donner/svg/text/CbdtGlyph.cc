#include "donner/svg/text/CbdtGlyph.h"

#include <algorithm>
#include <array>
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
constexpr std::array<std::uint8_t, 8> kPngSignature = {
    0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au,
};

std::optional<std::size_t> CheckedAdd(std::size_t lhs, std::size_t rhs) {
  return rhs <= std::numeric_limits<std::size_t>::max() - lhs ? std::optional(lhs + rhs)
                                                              : std::nullopt;
}

std::optional<std::size_t> CheckedMul(std::size_t lhs, std::size_t rhs) {
  return lhs == 0u || rhs <= std::numeric_limits<std::size_t>::max() / lhs
             ? std::optional(lhs * rhs)
             : std::nullopt;
}

bool HasPngSignature(std::span<const std::uint8_t> bytes) {
  return bytes.size() >= kPngSignature.size() &&
         std::equal(kPngSignature.begin(), kPngSignature.end(), bytes.begin());
}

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
    if (offset > bytes_.size() || bytes_.size() - offset < 2u) {
      return std::nullopt;
    }
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes_[offset]) << 8) |
                                      bytes_[offset + 1u]);
  }

  std::optional<std::uint32_t> u32(std::size_t offset) const {
    if (offset > bytes_.size() || bytes_.size() - offset < 4u) {
      return std::nullopt;
    }
    const auto high = u16(offset);
    const auto low = u16(offset + 2u);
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

std::optional<std::uint32_t> ReadRelativeGlyphOffset(const Reader& cblc, std::size_t pos,
                                                     bool wideOffsets) {
  if (wideOffsets) {
    return cblc.u32(pos);
  }
  const auto narrow = cblc.u16(pos);
  return narrow ? std::optional<std::uint32_t>(*narrow) : std::nullopt;
}

std::optional<GlyphDataSlice> MakeAbsoluteGlyphSlice(std::uint32_t imageDataOffset,
                                                     std::optional<std::uint32_t> relStart,
                                                     std::optional<std::uint32_t> relEnd) {
  if (!relStart || !relEnd || *relEnd <= *relStart) {
    return std::nullopt;
  }
  const auto start = CheckedAdd(static_cast<std::size_t>(imageDataOffset), *relStart);
  const auto end = CheckedAdd(static_cast<std::size_t>(imageDataOffset), *relEnd);
  return start && end ? std::optional(GlyphDataSlice{*start, *end, std::nullopt, std::nullopt})
                      : std::nullopt;
}

std::optional<GlyphDataSlice> ResolveFormat1Or3Slice(const Reader& cblc, std::size_t subtableOffset,
                                                     bool wideOffsets,
                                                     std::uint32_t imageDataOffset,
                                                     std::size_t glyphOrdinal) {
  const std::size_t stride = wideOffsets ? 4u : 2u;
  const auto headerEnd = CheckedAdd(subtableOffset, 8u);
  const auto entryDelta = CheckedMul(glyphOrdinal, stride);
  const auto offPos = headerEnd && entryDelta ? CheckedAdd(*headerEnd, *entryDelta) : std::nullopt;
  const auto nextPos = offPos ? CheckedAdd(*offPos, stride) : std::nullopt;
  if (!offPos || !nextPos) {
    return std::nullopt;
  }
  return MakeAbsoluteGlyphSlice(imageDataOffset,
                                ReadRelativeGlyphOffset(cblc, *offPos, wideOffsets),
                                ReadRelativeGlyphOffset(cblc, *nextPos, wideOffsets));
}

std::optional<GlyphDataSlice> ResolveFormat2Slice(const Reader& cblc, std::size_t subtableOffset,
                                                  std::uint32_t imageDataOffset,
                                                  std::size_t glyphOrdinal) {
  // IndexSubTableFormat2: header (8) + imageSize (4) + BigGlyphMetrics (8) = 20 bytes.
  if (subtableOffset > cblc.size() || cblc.size() - subtableOffset < 20u) {
    return std::nullopt;
  }
  const auto imageSize = cblc.u32(subtableOffset + 8u);
  const auto bx = cblc.i8(subtableOffset + 14u);
  const auto by = cblc.i8(subtableOffset + 15u);
  if (!imageSize || *imageSize == 0u || !bx || !by) {
    return std::nullopt;
  }
  const auto delta = CheckedMul(glyphOrdinal, static_cast<std::size_t>(*imageSize));
  const auto start =
      delta ? CheckedAdd(static_cast<std::size_t>(imageDataOffset), *delta) : std::nullopt;
  const auto end = start ? CheckedAdd(*start, static_cast<std::size_t>(*imageSize)) : std::nullopt;
  if (!start || !end) {
    return std::nullopt;
  }
  return GlyphDataSlice{*start, *end, *bx, *by};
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
  const std::size_t sliceSize = slice.end - slice.start;
  const std::size_t minBytes = imageFormat == 17u ? 9u : imageFormat == 18u ? 12u : 4u;
  if (sliceSize < minBytes) {
    return std::nullopt;
  }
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

std::optional<std::span<const std::uint8_t>> SliceCbdtPngBytes(const Reader& cbdt,
                                                               const GlyphDataSlice& slice,
                                                               std::size_t pngLenOffset) {
  const auto pngLen = cbdt.u32(pngLenOffset);
  const auto pngStart = CheckedAdd(pngLenOffset, 4u);
  if (!pngLen || *pngLen == 0u || !pngStart || *pngStart > slice.end ||
      *pngLen > slice.end - *pngStart) {
    return std::nullopt;
  }
  const auto pngSpan = cbdt.span(*pngStart, *pngLen);
  return pngSpan && HasPngSignature(*pngSpan) ? pngSpan : std::nullopt;
}

std::optional<CbdtRecord> InspectCbdtPngRecord(const Reader& cbdt, const GlyphDataSlice& slice,
                                               const PngBearingHeader& header, int strikeIndex,
                                               std::uint8_t ppemY) {
  const auto pngSpan = SliceCbdtPngBytes(cbdt, slice, header.pngLenOffset);
  if (!pngSpan) {
    return std::nullopt;
  }
  const auto info = details::InspectRasterImage(*pngSpan, details::kMaximumBitmapGlyphBytes);
  const int maxDim = static_cast<int>(details::kMaximumBitmapGlyphDimension);
  if (!info || info->width <= 0 || info->height <= 0 || info->width > maxDim ||
      info->height > maxDim) {
    return std::nullopt;
  }
  return CbdtRecord{strikeIndex, ppemY, header.bearingX, header.bearingY, *pngSpan, *info};
}

struct IndexSubtableHeader {
  std::uint16_t indexFormat = 0;
  std::uint16_t imageFormat = 0;
  std::uint32_t imageDataOffset = 0;
};

std::optional<IndexSubtableHeader> ReadIndexSubtableHeader(const Reader& cblc,
                                                           std::size_t subtableOffset) {
  if (subtableOffset > cblc.size() || cblc.size() - subtableOffset < 8u) {
    return std::nullopt;
  }
  const auto indexFormat = cblc.u16(subtableOffset);
  const auto imageFormat = cblc.u16(subtableOffset + 2u);
  const auto imageDataOffset = cblc.u32(subtableOffset + 4u);
  if (!indexFormat || !imageFormat || !imageDataOffset || *imageFormat < 17u ||
      *imageFormat > 19u) {
    return std::nullopt;
  }
  return IndexSubtableHeader{*indexFormat, *imageFormat, *imageDataOffset};
}

std::optional<CbdtRecord> ExtractGlyphFromSubtable(const Reader& cblc, const Reader& cbdt,
                                                   std::size_t subtableOffset,
                                                   std::uint16_t firstGlyph, std::uint16_t glyphId,
                                                   int strikeIndex, std::uint8_t ppemY) {
  const auto hdr = ReadIndexSubtableHeader(cblc, subtableOffset);
  if (!hdr) {
    return std::nullopt;
  }
  const auto slice =
      ResolveIndexSubtableSlice(cblc, subtableOffset, hdr->indexFormat, hdr->imageDataOffset,
                                static_cast<std::size_t>(glyphId - firstGlyph));
  if (!slice || slice->end > cbdt.size() || slice->end <= slice->start) {
    return std::nullopt;
  }
  const auto header = ReadCbdtBearingHeader(cbdt, hdr->imageFormat, *slice);
  return header ? InspectCbdtPngRecord(cbdt, *slice, *header, strikeIndex, ppemY) : std::nullopt;
}

struct StrikeDescriptor {
  std::uint32_t arrayOffset = 0;
  std::uint32_t numSubtables = 0;
  std::uint8_t ppemY = 0;
};

std::optional<StrikeDescriptor> ReadStrikeForGlyph(const Reader& cblc, std::size_t sizeOffset,
                                                   std::uint16_t glyphId) {
  if (sizeOffset > cblc.size() || cblc.size() - sizeOffset < 48u) {
    return std::nullopt;
  }
  const std::uint32_t arrayOffset = *cblc.u32(sizeOffset);
  const std::uint32_t numSubtables = *cblc.u32(sizeOffset + 8u);
  const std::uint16_t startGlyph = *cblc.u16(sizeOffset + 40u);
  const std::uint16_t endGlyph = *cblc.u16(sizeOffset + 42u);
  const std::uint8_t ppemY = *cblc.u8(sizeOffset + 45u);
  const std::uint8_t bitDepth = *cblc.u8(sizeOffset + 46u);
  const bool arrayBoundsOk =
      arrayOffset <= cblc.size() && numSubtables <= (cblc.size() - arrayOffset) / 8u;
  const bool valid = arrayBoundsOk && numSubtables <= kMaximumIndexSubtables && ppemY > 0u &&
                     bitDepth == 32u && glyphId >= startGlyph && glyphId <= endGlyph;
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
      const auto subtableOffset = CheckedAdd(static_cast<std::size_t>(strike->arrayOffset),
                                             static_cast<std::size_t>(*addOffset));
      if (!subtableOffset) {
        return std::nullopt;
      }
      return ExtractGlyphFromSubtable(cblc, cbdt, *subtableOffset, *firstGlyph, glyphId,
                                      strikeIndex, strike->ppemY);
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

bool IsBetterStrike(std::uint8_t candidatePpem, std::uint8_t bestPpem, double targetPpem) {
  const bool candidateCovers = static_cast<double>(candidatePpem) >= targetPpem;
  const bool bestCovers = static_cast<double>(bestPpem) >= targetPpem;
  if (candidateCovers != bestCovers) {
    return candidateCovers;
  }
  return candidateCovers ? candidatePpem < bestPpem : candidatePpem > bestPpem;
}

struct SelectedCbdt {
  CbdtRecord record;
  std::uint16_t unitsPerEm = 0;
};

struct CbdtFontInputs {
  std::span<const std::uint8_t> cblc;
  std::span<const std::uint8_t> cbdt;
  std::uint16_t unitsPerEm = 0;
  std::uint32_t numSizes = 0;
};

std::optional<CbdtFontInputs> ReadCbdtFontInputs(const FontManager& manager, FontHandle font,
                                                 int glyphIndex, float requestedScale) {
  if (!ValidCbdtRequest(manager, font, glyphIndex, requestedScale)) {
    return std::nullopt;
  }
  const auto cblcBytes = manager.sfntTable(font, "CBLC");
  const auto cbdtBytes = manager.sfntTable(font, "CBDT");
  const auto head = manager.sfntTable(font, "head");
  const auto unitsPerEm = head && head->size() >= 20u ? Reader(*head).u16(18) : std::nullopt;
  std::uint32_t numSizes = 0;
  if (!cblcBytes || !cbdtBytes || !unitsPerEm || *unitsPerEm == 0u ||
      !ValidCbdtHeaders(Reader(*cblcBytes), Reader(*cbdtBytes), numSizes)) {
    return std::nullopt;
  }
  return CbdtFontInputs{*cblcBytes, *cbdtBytes, *unitsPerEm, numSizes};
}

std::optional<SelectedCbdt> SelectCbdtRecord(const FontManager& manager, FontHandle font,
                                             int glyphIndex, float requestedScale) {
  const auto inputs = ReadCbdtFontInputs(manager, font, glyphIndex, requestedScale);
  if (!inputs) {
    return std::nullopt;
  }
  const Reader cblc(inputs->cblc);
  const Reader cbdt(inputs->cbdt);
  const auto glyphId = static_cast<std::uint16_t>(glyphIndex);
  const double targetPpem =
      static_cast<double>(requestedScale) * static_cast<double>(inputs->unitsPerEm);
  std::optional<CbdtRecord> best;
  for (std::uint32_t strikeIdx = 0; strikeIdx < inputs->numSizes; ++strikeIdx) {
    const std::size_t sizeOffset = 8u + static_cast<std::size_t>(strikeIdx) * 48u;
    if (auto candidate =
            SearchStrikeSubtables(cblc, cbdt, sizeOffset, glyphId, static_cast<int>(strikeIdx))) {
      if (!best || IsBetterStrike(candidate->ppemY, best->ppemY, targetPpem)) {
        best = candidate;
      }
    }
  }
  return best ? std::optional(SelectedCbdt{*best, inputs->unitsPerEm}) : std::nullopt;
}

std::optional<TextBackend::BitmapGlyphMetrics> MetricsFromSelected(FontHandle font, int glyphIndex,
                                                                   float requestedScale,
                                                                   const SelectedCbdt& selected) {
  const double bitmapScale = static_cast<double>(requestedScale) *
                             static_cast<double>(selected.unitsPerEm) /
                             static_cast<double>(selected.record.ppemY);
  if (!std::isfinite(bitmapScale) || bitmapScale <= 0.0) {
    return std::nullopt;
  }
  return TextBackend::BitmapGlyphMetrics{
      .font = font,
      .glyphIndex = glyphIndex,
      .selectedStrikeIndex = selected.record.strikeIndex,
      .width = selected.record.image.width,
      .height = selected.record.image.height,
      .rgbaBytes = selected.record.image.rgbaBytes,
      .bearingX = static_cast<double>(selected.record.bearingX) * bitmapScale,
      .bearingY = static_cast<double>(selected.record.bearingY) * bitmapScale,
      .scale = bitmapScale,
      .requestedScale = requestedScale,
  };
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
  const auto selected = SelectCbdtRecord(manager, font, glyphIndex, requestedScale);
  return selected ? MetricsFromSelected(font, glyphIndex, requestedScale, *selected) : std::nullopt;
}

std::optional<TextBackend::BitmapGlyph> DecodeCbdtGlyph(
    const FontManager& manager, FontHandle font, int glyphIndex, float requestedScale,
    const TextBackend::BitmapGlyphMetrics& admitted, std::size_t maximumRgbaBytes) {
  const auto selected = SelectCbdtRecord(manager, font, glyphIndex, requestedScale);
  const auto current =
      selected ? MetricsFromSelected(font, glyphIndex, requestedScale, *selected) : std::nullopt;
  if (!current || *current != admitted || current->rgbaBytes > maximumRgbaBytes) {
    return std::nullopt;
  }
  const details::RasterImageInfo imageInfo{current->width, current->height, current->rgbaBytes};
  auto image = details::DecodeRasterImage(selected->record.png, imageInfo, maximumRgbaBytes);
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
