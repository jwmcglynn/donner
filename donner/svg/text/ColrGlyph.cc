#include "donner/svg/text/ColrGlyph.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

#include "donner/base/MathUtils.h"

namespace donner::svg {
namespace {

constexpr std::size_t kMaximumColrLayers = 1024;
constexpr std::size_t kMaximumColrV1Depth = 16;
constexpr std::size_t kMaximumColrV1Visits = 4096;
constexpr std::uint16_t kForegroundPaletteIndex = 0xFFFFu;

std::optional<std::size_t> CheckedAdd(std::size_t lhs, std::size_t rhs) {
  return rhs <= std::numeric_limits<std::size_t>::max() - lhs ? std::optional(lhs + rhs)
                                                              : std::nullopt;
}

std::optional<std::size_t> CheckedMul(std::size_t lhs, std::size_t rhs) {
  return lhs == 0u || rhs <= std::numeric_limits<std::size_t>::max() / lhs
             ? std::optional(lhs * rhs)
             : std::nullopt;
}

bool IsFiniteTransform(const Transform2d& destFromSource) {
  for (const double value : destFromSource.data) {
    if (!std::isfinite(value)) {
      return false;
    }
  }
  return true;
}

class Reader {
public:
  explicit Reader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

  std::optional<std::uint8_t> u8(std::size_t offset) const {
    return offset < bytes_.size() ? std::optional(bytes_[offset]) : std::nullopt;
  }

  std::optional<std::uint16_t> u16(std::size_t offset) const {
    if (offset > bytes_.size() || bytes_.size() - offset < 2u) {
      return std::nullopt;
    }
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes_[offset]) << 8) |
                                      bytes_[offset + 1u]);
  }

  std::optional<std::int16_t> i16(std::size_t offset) const {
    const auto value = u16(offset);
    return value ? std::optional(static_cast<std::int16_t>(*value)) : std::nullopt;
  }

  std::optional<std::uint32_t> u24(std::size_t offset) const {
    if (offset > bytes_.size() || bytes_.size() - offset < 3u) {
      return std::nullopt;
    }
    return (static_cast<std::uint32_t>(bytes_[offset]) << 16) |
           (static_cast<std::uint32_t>(bytes_[offset + 1u]) << 8) |
           static_cast<std::uint32_t>(bytes_[offset + 2u]);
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

  std::optional<std::int32_t> i32(std::size_t offset) const {
    const auto value = u32(offset);
    return value ? std::optional(static_cast<std::int32_t>(*value)) : std::nullopt;
  }

  std::optional<double> f2dot14(std::size_t offset) const {
    const auto raw = i16(offset);
    return raw ? std::optional(static_cast<double>(*raw) / 16384.0) : std::nullopt;
  }

  std::optional<double> fixed16dot16(std::size_t offset) const {
    const auto raw = i32(offset);
    return raw ? std::optional(static_cast<double>(*raw) / 65536.0) : std::nullopt;
  }

  std::size_t size() const { return bytes_.size(); }

private:
  std::span<const std::uint8_t> bytes_;
};

struct CpalPalette {
  std::span<const std::uint8_t> table;
  std::uint16_t numPaletteEntries = 0;
  std::uint32_t colorRecordsOffset = 0;
  std::uint16_t palette0Start = 0;

  std::optional<css::RGBA> colorAt(std::uint16_t paletteIndex, double alphaScale = 1.0) const {
    if (paletteIndex >= numPaletteEntries) {
      return std::nullopt;
    }
    const auto recordIndex =
        CheckedAdd(static_cast<std::size_t>(palette0Start), static_cast<std::size_t>(paletteIndex));
    const auto recordBytes = recordIndex ? CheckedMul(*recordIndex, 4u) : std::nullopt;
    const auto byteOffset =
        recordBytes ? CheckedAdd(static_cast<std::size_t>(colorRecordsOffset), *recordBytes)
                    : std::nullopt;
    if (!byteOffset || *byteOffset > table.size() || table.size() - *byteOffset < 4u) {
      return std::nullopt;
    }
    // CPAL ColorRecord order is BGRA.
    const std::uint8_t b = table[*byteOffset];
    const std::uint8_t g = table[*byteOffset + 1u];
    const std::uint8_t r = table[*byteOffset + 2u];
    const std::uint8_t a = table[*byteOffset + 3u];
    const double scaledAlpha =
        std::clamp(static_cast<double>(a) * std::clamp(alphaScale, 0.0, 1.0), 0.0, 255.0);
    return css::RGBA(r, g, b, static_cast<std::uint8_t>(std::lround(scaledAlpha)));
  }
};

bool ValidCpalBounds(std::size_t tableSize, std::uint16_t numEntries, std::uint16_t numPalettes,
                     std::uint16_t numRecords, std::uint32_t recordsOffset,
                     std::uint16_t palette0Start) {
  const auto endIndex =
      CheckedAdd(static_cast<std::size_t>(palette0Start), static_cast<std::size_t>(numEntries));
  const auto recordsBytes = CheckedMul(static_cast<std::size_t>(numRecords), 4u);
  return numEntries > 0u && numPalettes > 0u && endIndex && *endIndex <= numRecords &&
         recordsBytes && recordsOffset <= tableSize && *recordsBytes <= tableSize - recordsOffset;
}

std::optional<CpalPalette> ReadCpalPalette0(std::span<const std::uint8_t> cpalBytes) {
  if (cpalBytes.size() < 14u) {
    return std::nullopt;
  }
  const Reader r(cpalBytes);
  const std::uint16_t version = *r.u16(0);
  const std::uint16_t numEntries = *r.u16(2);
  const std::uint16_t numPalettes = *r.u16(4);
  const std::uint16_t numRecords = *r.u16(6);
  const std::uint32_t recordsOffset = *r.u32(8);
  const std::uint16_t palette0Start = *r.u16(12);
  if (version > 1u || !ValidCpalBounds(cpalBytes.size(), numEntries, numPalettes, numRecords,
                                       recordsOffset, palette0Start)) {
    return std::nullopt;
  }
  return CpalPalette{cpalBytes, numEntries, recordsOffset, palette0Start};
}

std::optional<std::size_t> BinarySearchGlyphRecord(const Reader& colr, std::size_t tableOffset,
                                                   std::size_t count, std::size_t stride,
                                                   std::uint16_t glyphId) {
  std::size_t lo = 0;
  std::size_t hi = count;
  while (lo < hi) {
    const std::size_t mid = lo + (hi - lo) / 2u;
    const auto scaled = CheckedMul(mid, stride);
    const auto entryOff = scaled ? CheckedAdd(tableOffset, *scaled) : std::nullopt;
    const auto midGlyph = entryOff ? colr.u16(*entryOff) : std::nullopt;
    if (!midGlyph) {
      return std::nullopt;
    }
    if (*midGlyph == glyphId) {
      return mid;
    }
    if (*midGlyph < glyphId) {
      lo = mid + 1u;
    } else {
      hi = mid;
    }
  }
  return std::nullopt;
}

std::optional<std::vector<ColrGlyphLayer>> ReadColrV0Layers(
    const Reader& colr, const CpalPalette& cpal, std::size_t layerRecordsOffset,
    std::uint16_t firstLayer, std::uint16_t numLayers, std::uint16_t numGlyphs) {
  std::vector<ColrGlyphLayer> layers;
  layers.reserve(numLayers);
  for (std::uint16_t i = 0; i < numLayers; ++i) {
    const auto idx = CheckedAdd(static_cast<std::size_t>(firstLayer), i);
    const auto bytes = idx ? CheckedMul(*idx, 4u) : std::nullopt;
    const auto layerOffset = bytes ? CheckedAdd(layerRecordsOffset, *bytes) : std::nullopt;
    if (!layerOffset) {
      return std::nullopt;
    }
    const auto layerGlyph = colr.u16(*layerOffset);
    const auto paletteIndex = colr.u16(*layerOffset + 2u);
    if (!layerGlyph || !paletteIndex || *layerGlyph >= numGlyphs) {
      return std::nullopt;
    }
    std::optional<css::RGBA> color;
    if (*paletteIndex != kForegroundPaletteIndex) {
      color = cpal.colorAt(*paletteIndex);
      if (!color) {
        return std::nullopt;
      }
    }
    layers.push_back(ColrGlyphLayer{static_cast<int>(*layerGlyph), color, 1.0, Transform2d()});
  }
  return layers;
}

struct ColrV0Header {
  std::uint16_t numBase = 0;
  std::uint32_t baseOff = 0;
  std::uint32_t layerOff = 0;
  std::uint16_t numLayerRecords = 0;
};

std::optional<ColrV0Header> ReadColrV0Header(const Reader& colr) {
  if (colr.size() < 14u) {
    return std::nullopt;
  }
  const ColrV0Header hdr{*colr.u16(2), *colr.u32(4), *colr.u32(8), *colr.u16(12)};
  const bool baseOk = hdr.numBase > 0u && hdr.baseOff <= colr.size() &&
                      hdr.numBase <= (colr.size() - hdr.baseOff) / 6u;
  const bool layerOk =
      hdr.layerOff <= colr.size() && hdr.numLayerRecords <= (colr.size() - hdr.layerOff) / 4u;
  return baseOk && layerOk ? std::optional(hdr) : std::nullopt;
}

std::optional<std::vector<ColrGlyphLayer>> QueryColrV0(const Reader& colr, const CpalPalette& cpal,
                                                       std::uint16_t glyphId,
                                                       std::uint16_t numGlyphs) {
  const auto hdr = ReadColrV0Header(colr);
  if (!hdr) {
    return std::nullopt;
  }
  const auto found = BinarySearchGlyphRecord(colr, hdr->baseOff, hdr->numBase, 6u, glyphId);
  if (!found) {
    return std::nullopt;
  }
  const auto recOff = CheckedAdd(hdr->baseOff, *found * 6u);
  if (!recOff) {
    return std::nullopt;
  }
  const auto firstLayer = colr.u16(*recOff + 2u);
  const auto numLayers = colr.u16(*recOff + 4u);
  if (!firstLayer || !numLayers || *numLayers == 0u || *numLayers > kMaximumColrLayers ||
      *firstLayer > hdr->numLayerRecords || *numLayers > hdr->numLayerRecords - *firstLayer) {
    return std::nullopt;
  }
  return ReadColrV0Layers(colr, cpal, hdr->layerOff, *firstLayer, *numLayers, numGlyphs);
}

struct ColrV1Context {
  const Reader& colr;
  const CpalPalette& cpal;
  std::uint32_t baseGlyphListOffset = 0;
  std::uint32_t layerListOffset = 0;
  std::uint16_t numGlyphs = 0;
  std::vector<ColrGlyphLayer> layers;
  std::unordered_set<std::size_t> activeOffsets;
  std::size_t visitedPaints = 0;

  std::optional<std::size_t> findBasePaintOffset(std::uint16_t glyphId) const {
    if (baseGlyphListOffset == 0u || baseGlyphListOffset > colr.size() ||
        colr.size() - baseGlyphListOffset < 4u) {
      return std::nullopt;
    }
    const auto numRecords = colr.u32(baseGlyphListOffset);
    const std::size_t listStart = static_cast<std::size_t>(baseGlyphListOffset) + 4u;
    if (!numRecords || *numRecords == 0u || *numRecords > 65536u ||
        *numRecords > (colr.size() - listStart) / 6u) {
      return std::nullopt;
    }
    const auto found = BinarySearchGlyphRecord(colr, listStart, *numRecords, 6u, glyphId);
    const auto paintRel = found ? colr.u32(listStart + *found * 6u + 2u) : std::nullopt;
    return paintRel && *paintRel <= colr.size() - baseGlyphListOffset
               ? std::optional(static_cast<std::size_t>(baseGlyphListOffset) + *paintRel)
               : std::nullopt;
  }

  bool readLayerListRange(std::size_t paintOffset, std::uint8_t& numLayers,
                          std::uint32_t& firstLayer, std::uint32_t& totalLayers) const {
    if (layerListOffset == 0u || layerListOffset > colr.size() ||
        colr.size() - layerListOffset < 4u) {
      return false;
    }
    const auto count = colr.u8(paintOffset + 1u);
    const auto first = colr.u32(paintOffset + 2u);
    const auto total = colr.u32(layerListOffset);
    if (!count || *count == 0u || !first || !total) {
      return false;
    }
    numLayers = *count;
    firstLayer = *first;
    totalLayers = *total;
    return firstLayer <= totalLayers && numLayers <= totalLayers - firstLayer;
  }

  bool evalLayerEntry(std::uint32_t layerIndex, const Transform2d& glyphFromPaint,
                      std::size_t depth) {
    const std::size_t arrayStart = static_cast<std::size_t>(layerListOffset) + 4u;
    const auto entryDelta = CheckedMul(static_cast<std::size_t>(layerIndex), 4u);
    const auto entryOff = entryDelta ? CheckedAdd(arrayStart, *entryDelta) : std::nullopt;
    const auto rel = entryOff ? colr.u32(*entryOff) : std::nullopt;
    if (!rel || *rel > colr.size() - layerListOffset) {
      return false;
    }
    return evaluatePaint(static_cast<std::size_t>(layerListOffset) + *rel, glyphFromPaint,
                         std::nullopt, depth + 1u);
  }

  bool evalLayers(std::size_t paintOffset, const Transform2d& glyphFromPaint, std::size_t depth) {
    std::uint8_t numLayers = 0;
    std::uint32_t firstLayer = 0;
    std::uint32_t totalLayers = 0;
    if (!readLayerListRange(paintOffset, numLayers, firstLayer, totalLayers)) {
      return false;
    }
    for (std::uint8_t i = 0; i < numLayers; ++i) {
      const auto layerIndex = CheckedAdd(static_cast<std::size_t>(firstLayer), i);
      if (!layerIndex ||
          !evalLayerEntry(static_cast<std::uint32_t>(*layerIndex), glyphFromPaint, depth)) {
        return false;
      }
    }
    return true;
  }

  bool evalSolid(std::size_t paintOffset, const Transform2d& glyphFromPaint,
                 std::optional<std::uint16_t> pendingGlyph) {
    const auto paletteIndex = colr.u16(paintOffset + 1u);
    const auto alpha = colr.f2dot14(paintOffset + 3u);
    if (!pendingGlyph || !paletteIndex || !alpha || layers.size() >= kMaximumColrLayers) {
      return false;
    }
    std::optional<css::RGBA> color;
    double foregroundAlpha = 1.0;
    if (*paletteIndex != kForegroundPaletteIndex) {
      color = cpal.colorAt(*paletteIndex, *alpha);
      if (!color) {
        return false;
      }
    } else {
      foregroundAlpha = std::clamp(*alpha, 0.0, 1.0);
    }
    layers.push_back(
        ColrGlyphLayer{static_cast<int>(*pendingGlyph), color, foregroundAlpha, glyphFromPaint});
    return true;
  }

  bool evalTransform(std::size_t paintOffset, const Transform2d& glyphFromPaint,
                     std::optional<std::uint16_t> pendingGlyph, std::size_t depth) {
    const auto rel = colr.u24(paintOffset + 1u);
    const auto affRel = colr.u24(paintOffset + 4u);
    if (!rel || !affRel || *rel > colr.size() - paintOffset ||
        *affRel > colr.size() - paintOffset) {
      return false;
    }
    const std::size_t aff = paintOffset + *affRel;
    if (colr.size() - aff < 24u) {
      return false;
    }
    Transform2d paintFromChild;
    paintFromChild.data[0] = *colr.fixed16dot16(aff);
    paintFromChild.data[1] = *colr.fixed16dot16(aff + 4u);
    paintFromChild.data[2] = *colr.fixed16dot16(aff + 8u);
    paintFromChild.data[3] = *colr.fixed16dot16(aff + 12u);
    paintFromChild.data[4] = *colr.fixed16dot16(aff + 16u);
    paintFromChild.data[5] = *colr.fixed16dot16(aff + 20u);
    const Transform2d glyphFromChild = paintFromChild * glyphFromPaint;
    if (!IsFiniteTransform(paintFromChild) || !IsFiniteTransform(glyphFromChild)) {
      return false;
    }
    return evaluatePaint(paintOffset + *rel, glyphFromChild, pendingGlyph, depth + 1u);
  }

  std::optional<Transform2d> readSimpleTransform(std::uint8_t format,
                                                 std::size_t paintOffset) const {
    if (format == 14u) {
      const auto dx = colr.i16(paintOffset + 4u);
      const auto dy = colr.i16(paintOffset + 6u);
      return dx && dy ? std::optional(Transform2d::Translate(Vector2d(*dx, *dy))) : std::nullopt;
    }
    if (format == 16u) {
      const auto sx = colr.f2dot14(paintOffset + 4u);
      const auto sy = colr.f2dot14(paintOffset + 6u);
      return sx && sy ? std::optional(Transform2d::Scale(Vector2d(*sx, *sy))) : std::nullopt;
    }
    const auto halfTurns = colr.f2dot14(paintOffset + 4u);
    return halfTurns ? std::optional(Transform2d::Rotate(*halfTurns * MathConstants<double>::kPi))
                     : std::nullopt;
  }

  bool evalSimpleTransform(std::uint8_t format, std::size_t paintOffset,
                           const Transform2d& glyphFromPaint,
                           std::optional<std::uint16_t> pendingGlyph, std::size_t depth) {
    const auto rel = colr.u24(paintOffset + 1u);
    const auto paintFromChild = rel && *rel <= colr.size() - paintOffset
                                    ? readSimpleTransform(format, paintOffset)
                                    : std::nullopt;
    if (!paintFromChild) {
      return false;
    }
    const Transform2d glyphFromChild = *paintFromChild * glyphFromPaint;
    if (!IsFiniteTransform(*paintFromChild) || !IsFiniteTransform(glyphFromChild)) {
      return false;
    }
    return evaluatePaint(paintOffset + *rel, glyphFromChild, pendingGlyph, depth + 1u);
  }

  bool evalGlyphOrRef(std::uint8_t format, std::size_t paintOffset,
                      const Transform2d& glyphFromPaint, std::size_t depth) {
    if (format == 10u) {
      const auto rel = colr.u24(paintOffset + 1u);
      const auto glyphId = colr.u16(paintOffset + 4u);
      if (!rel || !glyphId || *glyphId >= numGlyphs || *rel > colr.size() - paintOffset) {
        return false;
      }
      return evaluatePaint(paintOffset + *rel, glyphFromPaint, *glyphId, depth + 1u);
    }
    const auto glyphId = colr.u16(paintOffset + 1u);
    const auto sub = glyphId && *glyphId < numGlyphs ? findBasePaintOffset(*glyphId) : std::nullopt;
    return sub && evaluatePaint(*sub, glyphFromPaint, std::nullopt, depth + 1u);
  }

  bool dispatchTransform(std::uint8_t format, std::size_t paintOffset,
                         const Transform2d& glyphFromPaint, std::size_t depth) {
    if (format == 12u) {
      return evalTransform(paintOffset, glyphFromPaint, std::nullopt, depth);
    }
    if (format == 14u || format == 16u || format == 24u) {
      return evalSimpleTransform(format, paintOffset, glyphFromPaint, std::nullopt, depth);
    }
    return false;
  }

  bool dispatchPaint(std::uint8_t format, std::size_t paintOffset,
                     const Transform2d& glyphFromPaint, std::optional<std::uint16_t> pendingGlyph,
                     std::size_t depth) {
    if (format == 2u) {
      return evalSolid(paintOffset, glyphFromPaint, pendingGlyph);
    }
    if (pendingGlyph) {
      return false;
    }
    if (format == 1u) {
      return evalLayers(paintOffset, glyphFromPaint, depth);
    }
    if (format == 10u || format == 11u) {
      return evalGlyphOrRef(format, paintOffset, glyphFromPaint, depth);
    }
    return dispatchTransform(format, paintOffset, glyphFromPaint, depth);
  }

  bool evaluatePaint(std::size_t paintOffset, const Transform2d& glyphFromPaint,
                     std::optional<std::uint16_t> pendingGlyph, std::size_t depth) {
    if (++visitedPaints > kMaximumColrV1Visits || depth > kMaximumColrV1Depth ||
        paintOffset >= colr.size() || layers.size() >= kMaximumColrLayers ||
        !activeOffsets.insert(paintOffset).second) {
      return false;
    }
    struct ScopeGuard {
      std::unordered_set<std::size_t>& set;
      std::size_t value;
      ~ScopeGuard() { set.erase(value); }
    } guard{activeOffsets, paintOffset};

    const auto format = colr.u8(paintOffset);
    return format && dispatchPaint(*format, paintOffset, glyphFromPaint, pendingGlyph, depth);
  }
};

std::optional<std::vector<ColrGlyphLayer>> QueryColrV1(const Reader& colr, const CpalPalette& cpal,
                                                       std::uint16_t glyphId,
                                                       std::uint16_t numGlyphs) {
  const auto baseGlyphListOffset = colr.u32(14);
  const auto layerListOffset = colr.u32(18);
  const auto clipListOffset = colr.u32(22);
  if (!baseGlyphListOffset || !layerListOffset || !clipListOffset || *baseGlyphListOffset == 0u ||
      *clipListOffset != 0u) {
    return std::nullopt;
  }
  ColrV1Context ctx{colr, cpal, *baseGlyphListOffset, *layerListOffset, numGlyphs, {}, {}, 0};
  const auto paintOffset = ctx.findBasePaintOffset(glyphId);
  if (!paintOffset || !ctx.evaluatePaint(*paintOffset, Transform2d(), std::nullopt, 0) ||
      ctx.layers.empty()) {
    return std::nullopt;
  }
  return ctx.layers;
}

struct ColrFontTables {
  std::span<const std::uint8_t> colr;
  CpalPalette cpal;
  std::uint16_t numGlyphs = 0;
};

bool ValidColrQuery(const FontManager& manager, FontHandle font, int glyphIndex) {
  return font && manager.isValidatedFont(font) && glyphIndex >= 0 &&
         glyphIndex <= std::numeric_limits<std::uint16_t>::max();
}

std::optional<ColrFontTables> ReadColrFontTables(const FontManager& manager, FontHandle font,
                                                 int glyphIndex) {
  if (!ValidColrQuery(manager, font, glyphIndex)) {
    return std::nullopt;
  }
  const auto colrBytes = manager.sfntTable(font, "COLR");
  const auto cpalBytes = manager.sfntTable(font, "CPAL");
  const auto maxpBytes = manager.sfntTable(font, "maxp");
  if (!colrBytes || !cpalBytes || !maxpBytes || colrBytes->size() < 14u || maxpBytes->size() < 6u) {
    return std::nullopt;
  }
  const std::uint16_t numGlyphs = *Reader(*maxpBytes).u16(4);
  const auto cpal = ReadCpalPalette0(*cpalBytes);
  return cpal && glyphIndex < numGlyphs
             ? std::optional(ColrFontTables{*colrBytes, *cpal, numGlyphs})
             : std::nullopt;
}

}  // namespace

std::optional<std::vector<ColrGlyphLayer>> QueryColrGlyphLayers(const FontManager& manager,
                                                                FontHandle font, int glyphIndex) {
  const auto tables = ReadColrFontTables(manager, font, glyphIndex);
  if (!tables) {
    return std::nullopt;
  }
  const Reader colr(tables->colr);
  const std::uint16_t version = *colr.u16(0);
  const auto glyphId = static_cast<std::uint16_t>(glyphIndex);
  if (version == 1u && colr.size() >= 34u) {
    if (auto v1Layers = QueryColrV1(colr, tables->cpal, glyphId, tables->numGlyphs)) {
      return v1Layers;
    }
  }
  return version <= 1u ? QueryColrV0(colr, tables->cpal, glyphId, tables->numGlyphs) : std::nullopt;
}

}  // namespace donner::svg
