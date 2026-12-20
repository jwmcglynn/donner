#include "donner/svg/text/SbixGlyph.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "donner/svg/resources/FontManager.h"
#include "donner/svg/resources/RasterImageDecoder.h"
#include "donner/svg/text/BitmapGlyphUtils.h"

namespace donner::svg {
namespace {

class Reader {
public:
  explicit Reader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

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

  std::optional<std::int16_t> i16(std::size_t offset) const {
    const auto value = u16(offset);
    return value ? std::optional(static_cast<std::int16_t>(*value)) : std::nullopt;
  }

  bool tag(std::size_t offset, std::string_view value) const {
    return value.size() == 4 && offset <= bytes_.size() && bytes_.size() - offset >= 4 &&
           std::equal(value.begin(), value.end(), bytes_.begin() + offset);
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

struct Strike {
  std::size_t offset = 0;
  std::size_t end = 0;
  std::uint16_t ppem = 0;
  int index = -1;
};

struct GlyphRecord {
  Strike strike;
  std::int16_t originX = 0;
  std::int16_t originY = 0;
  std::span<const std::uint8_t> png;
  details::RasterImageInfo image;
};

struct GlyphHeader {
  std::pair<std::size_t, std::size_t> range;
  std::int16_t originX = 0;
  std::int16_t originY = 0;
};

struct ParsedGlyphRecord {
  GlyphHeader header;
  std::optional<std::uint16_t> duplicate;
  std::span<const std::uint8_t> png;
  details::RasterImageInfo image;
};

struct SbixFont {
  std::span<const std::uint8_t> table;
  std::uint16_t numGlyphs = 0;
  std::uint16_t unitsPerEm = 0;
};

std::optional<std::uint16_t> NumGlyphs(const FontManager& manager, FontHandle font) {
  const auto maxp = manager.sfntTable(font, "maxp");
  return maxp && maxp->size() >= 6 ? Reader(*maxp).u16(4) : std::nullopt;
}

bool ValidGlyphRequest(const FontManager& manager, FontHandle font, int glyphIndex,
                       float requestedScale) {
  return font && manager.isTrustedFont(font) && manager.isValidatedFont(font) && glyphIndex >= 0 &&
         glyphIndex <= std::numeric_limits<std::uint16_t>::max() && std::isfinite(requestedScale) &&
         requestedScale > 0.0f;
}

std::optional<SbixFont> ReadSbixFont(const FontManager& manager, FontHandle font) {
  const auto sbix = manager.sfntTable(font, "sbix");
  const auto numGlyphs = NumGlyphs(manager, font);
  const auto head = manager.sfntTable(font, "head");
  const auto unitsPerEm = head && head->size() >= 20 ? Reader(*head).u16(18) : std::nullopt;
  if (!sbix || !numGlyphs || !unitsPerEm || *unitsPerEm == 0) {
    return std::nullopt;
  }
  return SbixFont{*sbix, *numGlyphs, *unitsPerEm};
}

bool SupportedSbixHeader(const std::optional<std::uint16_t>& version,
                         const std::optional<std::uint16_t>& flags,
                         const std::optional<std::uint32_t>& count) {
  constexpr std::size_t kMaximumStrikes = 256;
  return version && *version == 1 && flags && (*flags & 1u) != 0 && (*flags & ~3u) == 0 &&
         (*flags & 2u) == 0 && count && *count != 0 && *count <= kMaximumStrikes;
}

bool ValidStrikeBounds(const std::optional<std::uint32_t>& offset,
                       const std::optional<std::uint32_t>& next, std::size_t directoryEnd,
                       std::size_t tableSize) {
  return offset && next && *offset >= directoryEnd && *next > *offset && *next <= tableSize;
}

bool SupportedStrikePpem(const std::optional<std::uint16_t>& ppem) {
  return ppem && *ppem != 0 && *ppem <= details::kMaximumBitmapGlyphDimension;
}

std::vector<Strike> Strikes(const Reader& sbix) {
  const auto version = sbix.u16(0);
  const auto flags = sbix.u16(2);
  const auto count = sbix.u32(4);
  if (!SupportedSbixHeader(version, flags, count)) {
    return {};
  }
  if (sbix.size() > std::numeric_limits<std::uint32_t>::max()) {
    return {};
  }
  const std::size_t directoryEnd = 8u + static_cast<std::size_t>(*count) * 4u;
  if (directoryEnd > sbix.size()) {
    return {};
  }
  std::vector<Strike> strikes;
  strikes.reserve(*count);
  for (std::size_t i = 0; i < *count; ++i) {
    const auto offset = sbix.u32(8u + i * 4u);
    const auto next =
        i + 1u < *count ? sbix.u32(8u + (i + 1u) * 4u) : std::optional<std::uint32_t>(sbix.size());
    if (!ValidStrikeBounds(offset, next, directoryEnd, sbix.size())) {
      return {};
    }
    const auto ppem = sbix.u16(*offset);
    if (!SupportedStrikePpem(ppem) || !sbix.u16(*offset + 2u)) {
      continue;
    }
    strikes.push_back({*offset, *next, *ppem, static_cast<int>(i)});
  }
  return strikes;
}

std::optional<std::pair<std::size_t, std::size_t>> GlyphRange(const Reader& sbix,
                                                              const Strike& strike,
                                                              std::uint16_t numGlyphs,
                                                              std::uint16_t glyph) {
  const std::size_t offsets = strike.offset + 4u;
  const std::size_t offsetBytes = (static_cast<std::size_t>(numGlyphs) + 1u) * 4u;
  if (offsets > strike.end || offsetBytes > strike.end - offsets) {
    return std::nullopt;
  }
  const auto start = sbix.u32(offsets + static_cast<std::size_t>(glyph) * 4u);
  const auto end = sbix.u32(offsets + (static_cast<std::size_t>(glyph) + 1u) * 4u);
  const std::size_t strikeLength = strike.end - strike.offset;
  if (!start || !end || *start > *end || *end > strikeLength || *start < 4u + offsetBytes) {
    return std::nullopt;
  }
  return std::pair(strike.offset + *start, strike.offset + *end);
}

std::optional<GlyphHeader> ReadGlyphHeader(const Reader& sbix, const Strike& strike,
                                           std::uint16_t numGlyphs, std::uint16_t glyph) {
  const auto range = GlyphRange(sbix, strike, numGlyphs, glyph);
  if (!range || range->first == range->second || range->second - range->first < 8u) {
    return std::nullopt;
  }
  const auto x = sbix.i16(range->first);
  const auto y = sbix.i16(range->first + 2u);
  if (!x || !y) {
    return std::nullopt;
  }
  return GlyphHeader{*range, *x, *y};
}

std::optional<ParsedGlyphRecord> ReadPngGlyph(const Reader& sbix, const GlyphHeader& header) {
  if (!sbix.tag(header.range.first + 4u, "png ")) {
    return std::nullopt;
  }
  const std::size_t dataOffset = header.range.first + 8u;
  const std::size_t dataLength = header.range.second - dataOffset;
  if (dataLength == 0 || dataLength > details::kMaximumBitmapGlyphBytes) {
    return std::nullopt;
  }
  const auto png = sbix.span(dataOffset, dataLength);
  constexpr std::array<std::uint8_t, 8> kPngSignature = {0x89, 0x50, 0x4e, 0x47,
                                                         0x0d, 0x0a, 0x1a, 0x0a};
  if (!png || png->size() < kPngSignature.size() ||
      !std::equal(kPngSignature.begin(), kPngSignature.end(), png->begin())) {
    return std::nullopt;
  }
  const auto image = details::InspectRasterImage(*png, details::kMaximumBitmapGlyphBytes);
  if (!image || image->width > details::kMaximumBitmapGlyphDimension ||
      image->height > details::kMaximumBitmapGlyphDimension ||
      image->rgbaBytes > details::kMaximumBitmapGlyphBytes) {
    return std::nullopt;
  }
  return ParsedGlyphRecord{header, std::nullopt, *png, *image};
}

std::optional<ParsedGlyphRecord> ReadGlyphRecord(const Reader& sbix, const Strike& strike,
                                                 std::uint16_t numGlyphs, std::uint16_t glyph) {
  const auto header = ReadGlyphHeader(sbix, strike, numGlyphs, glyph);
  if (!header) {
    return std::nullopt;
  }
  if (!sbix.tag(header->range.first + 4u, "dupe")) {
    return ReadPngGlyph(sbix, *header);
  }
  const auto target = sbix.u16(header->range.first + 8u);
  if (!target || header->range.second - header->range.first != 10u) {
    return std::nullopt;
  }
  return ParsedGlyphRecord{*header, *target, {}, {}};
}

std::optional<GlyphRecord> ResolveGlyphRecord(const Reader& sbix, const Strike& strike,
                                              std::uint16_t numGlyphs, std::uint16_t glyph) {
  constexpr std::size_t kMaximumDupeDepth = 32;
  std::array<std::uint16_t, kMaximumDupeDepth> visited{};
  std::size_t depth = 0;
  std::int16_t originX = 0;
  std::int16_t originY = 0;
  while (depth < visited.size()) {
    if (glyph >= numGlyphs ||
        std::find(visited.begin(), visited.begin() + depth, glyph) != visited.begin() + depth) {
      return std::nullopt;
    }
    visited[depth++] = glyph;
    const auto record = ReadGlyphRecord(sbix, strike, numGlyphs, glyph);
    if (!record) {
      return std::nullopt;
    }
    if (depth == 1u) {
      originX = record->header.originX;
      originY = record->header.originY;
    }
    if (record->duplicate) {
      glyph = *record->duplicate;
      continue;
    }
    return GlyphRecord{strike, originX, originY, record->png, record->image};
  }
  return std::nullopt;
}

std::optional<std::uint32_t> LocaOffset(const Reader& loca, std::size_t index, bool longOffsets) {
  if (longOffsets) {
    return loca.u32(index * 4u);
  }
  const auto value = loca.u16(index * 2u);
  return value ? std::optional<std::uint32_t>(static_cast<std::uint32_t>(*value) * 2u)
               : std::nullopt;
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> GlyphLocation(
    std::span<const std::uint8_t> loca, std::span<const std::uint8_t> head, std::uint16_t glyph,
    std::size_t glyfSize) {
  if (head.size() < 52u) {
    return std::nullopt;
  }
  const auto indexToLocFormat = Reader(head).i16(50u);
  if (!indexToLocFormat || (*indexToLocFormat != 0 && *indexToLocFormat != 1)) {
    return std::nullopt;
  }
  const Reader locaReader(loca);
  const auto start = LocaOffset(locaReader, glyph, *indexToLocFormat == 1);
  const auto end =
      LocaOffset(locaReader, static_cast<std::size_t>(glyph) + 1u, *indexToLocFormat == 1);
  if (!start || !end || *start > *end || *end > glyfSize) {
    return std::nullopt;
  }
  return std::pair(*start, *end);
}

std::optional<Vector2d> GlyphContourOrigin(const FontManager& manager, FontHandle font,
                                           std::uint16_t glyph) {
  const auto glyf = manager.sfntTable(font, "glyf");
  const auto loca = manager.sfntTable(font, "loca");
  const auto head = manager.sfntTable(font, "head");
  if (!glyf) {
    return Vector2d::Zero();
  }
  if (!loca || !head) {
    return std::nullopt;
  }
  const auto location = GlyphLocation(*loca, *head, glyph, glyf->size());
  if (!location) {
    return std::nullopt;
  }
  const auto [start, end] = *location;
  if (start == end) {
    return Vector2d::Zero();
  }
  if (end - start < 10u) {
    return std::nullopt;
  }
  const Reader glyfReader(*glyf);
  const auto contours = glyfReader.i16(start);
  const auto xMin = glyfReader.i16(start + 2u);
  const auto yMin = glyfReader.i16(start + 4u);
  if (!contours || !xMin || !yMin) {
    return std::nullopt;
  }
  return *contours == 0 ? std::optional(Vector2d::Zero()) : std::optional(Vector2d(*xMin, *yMin));
}

std::optional<GlyphRecord> SelectGlyphRecord(const FontManager& manager, FontHandle font,
                                             int glyphIndex, float requestedScale) {
  if (!ValidGlyphRequest(manager, font, glyphIndex, requestedScale)) {
    return std::nullopt;
  }
  const auto sbix = ReadSbixFont(manager, font);
  if (!sbix || glyphIndex >= sbix->numGlyphs) {
    return std::nullopt;
  }
  std::optional<GlyphRecord> best;
  for (const Strike& strike : Strikes(Reader(sbix->table))) {
    const auto candidate = ResolveGlyphRecord(Reader(sbix->table), strike, sbix->numGlyphs,
                                              static_cast<std::uint16_t>(glyphIndex));
    if (!candidate) {
      continue;
    }
    // Match the established color-bitmap backend: retain the highest-resolution supported
    // strike and downsample it to the requested size. This avoids magnifying a lower-resolution
    // strike and matches the reference behavior of CFF+sbix fonts.
    if (!best || strike.ppem > best->strike.ppem) {
      best = candidate;
    }
  }
  return best;
}

void Premultiply(std::vector<std::uint8_t>& rgba) {
  for (std::size_t i = 0; i + 3u < rgba.size(); i += 4u) {
    const std::uint16_t alpha = rgba[i + 3u];
    for (std::size_t channel = 0; channel < 3u; ++channel) {
      rgba[i + channel] = static_cast<std::uint8_t>(
          (static_cast<std::uint16_t>(rgba[i + channel]) * alpha + 127u) / 255u);
    }
  }
}

}  // namespace

std::optional<TextBackend::BitmapGlyphMetrics> SbixGlyphMetrics(const FontManager& manager,
                                                                FontHandle font, int glyphIndex,
                                                                float requestedScale) {
  const auto record = SelectGlyphRecord(manager, font, glyphIndex, requestedScale);
  const auto head = manager.sfntTable(font, "head");
  const auto unitsPerEm = head && head->size() >= 20 ? Reader(*head).u16(18) : std::nullopt;
  if (!record || !unitsPerEm || *unitsPerEm == 0) {
    return std::nullopt;
  }
  const double nativePixelsPerDesignUnit = static_cast<double>(record->strike.ppem) / *unitsPerEm;
  const auto contour = GlyphContourOrigin(manager, font, static_cast<std::uint16_t>(glyphIndex));
  if (!contour) {
    return std::nullopt;
  }
  const double left = contour->x * nativePixelsPerDesignUnit + record->originX;
  const double bottom = contour->y * nativePixelsPerDesignUnit + record->originY;
  const double bitmapScale =
      static_cast<double>(requestedScale) * *unitsPerEm / static_cast<double>(record->strike.ppem);
  return TextBackend::BitmapGlyphMetrics{
      .font = font,
      .glyphIndex = glyphIndex,
      .selectedStrikeIndex = record->strike.index,
      .width = record->image.width,
      .height = record->image.height,
      .rgbaBytes = record->image.rgbaBytes,
      .bearingX = left * bitmapScale,
      .bearingY = (bottom + record->image.height) * bitmapScale,
      .scale = bitmapScale,
      .requestedScale = requestedScale,
  };
}

std::optional<TextBackend::BitmapGlyph> DecodeSbixGlyph(
    const FontManager& manager, FontHandle font, int glyphIndex, float requestedScale,
    const TextBackend::BitmapGlyphMetrics& admitted, std::size_t maximumRgbaBytes) {
  const auto current = SbixGlyphMetrics(manager, font, glyphIndex, requestedScale);
  const auto record = SelectGlyphRecord(manager, font, glyphIndex, requestedScale);
  if (!current || *current != admitted || !record || current->rgbaBytes > maximumRgbaBytes) {
    return std::nullopt;
  }
  const details::RasterImageInfo imageInfo{current->width, current->height, current->rgbaBytes};
  auto image = details::DecodeRasterImage(record->png, imageInfo, maximumRgbaBytes);
  if (!image) {
    return std::nullopt;
  }
  Premultiply(image->data);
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
