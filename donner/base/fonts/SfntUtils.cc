#include "donner/base/fonts/SfntUtils.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "donner/base/fonts/CffOutlineComplexity.h"

namespace donner::fonts {

namespace {

constexpr uint32_t kSfntTrueType = 0x00010000;
constexpr uint32_t kSfntCff = 0x4F54544F;    // "OTTO"
constexpr uint32_t kSfntApple = 0x74727565;  // "true"
constexpr uint32_t kSfntType1 = 0x74797031;  // "typ1"

constexpr uint16_t kArg1And2AreWords = 0x0001;
constexpr uint16_t kArgsAreXyValues = 0x0002;
constexpr uint16_t kWeHaveAScale = 0x0008;
constexpr uint16_t kMoreComponents = 0x0020;
constexpr uint16_t kWeHaveAnXAndYScale = 0x0040;
constexpr uint16_t kWeHaveATwoByTwo = 0x0080;
constexpr uint16_t kWeHaveInstructions = 0x0100;
constexpr uint16_t kScaledComponentOffset = 0x0800;
constexpr uint16_t kUnscaledComponentOffset = 0x1000;
constexpr uint16_t kKnownCompoundFlags = 0x1FEF;

static_assert(kMaximumCompoundGlyphDepth <= std::numeric_limits<uint8_t>::max());
static_assert(kMaximumExpandedGlyphVertices <= std::numeric_limits<uint32_t>::max());
static_assert(kMaximumGlyphOutlineWork <= std::numeric_limits<uint32_t>::max());

struct DependencyRange {
  uint32_t begin = 0;
  uint32_t count = 0;
};

struct DfsFrame {
  uint16_t glyph = 0;
  uint32_t nextDependency = 0;
};

struct GlyphComplexity {
  uint32_t vertices = 0;
  uint32_t work = 1;
  uint8_t depth = 1;
};

bool IsSfntMagic(uint32_t magic) {
  return magic == kSfntTrueType || magic == kSfntCff || magic == kSfntApple || magic == kSfntType1;
}

bool HasBytes(std::span<const uint8_t> data, size_t offset, size_t length) {
  return offset <= data.size() && length <= data.size() - offset;
}

bool AddWithin(size_t value, size_t increment, size_t limit, size_t* result) {
  if (value > limit || increment > limit - value) {
    return false;
  }
  *result = value + increment;
  return true;
}

bool ValidateSimpleGlyph(std::span<const uint8_t> glyph, uint16_t contourCount, size_t* totalPoints,
                         GlyphComplexity* complexity) {
  const size_t endpointBytes = static_cast<size_t>(contourCount) * 2;
  if (!HasBytes(glyph, 10, endpointBytes + 2)) {
    return false;
  }

  uint16_t previousEndpoint = 0;
  for (size_t i = 0; i < contourCount; ++i) {
    const uint16_t endpoint = ReadBe16(glyph.data() + 10 + i * 2);
    if (i != 0 && endpoint <= previousEndpoint) {
      return false;
    }
    previousEndpoint = endpoint;
  }

  const size_t pointCount = static_cast<size_t>(previousEndpoint) + 1;
  if (!AddWithin(*totalPoints, pointCount, kMaximumSimpleGlyphPoints, totalPoints)) {
    return false;
  }

  size_t cursor = 10 + endpointBytes;
  const size_t instructionLength = ReadBe16(glyph.data() + cursor);
  cursor += 2;
  if (!HasBytes(glyph, cursor, instructionLength)) {
    return false;
  }
  cursor += instructionLength;

  size_t decodedPoints = 0;
  size_t coordinateBytes = 0;
  while (decodedPoints < pointCount) {
    if (!HasBytes(glyph, cursor, 1)) {
      return false;
    }
    const uint8_t flags = glyph[cursor++];
    size_t runLength = 1;
    if ((flags & 0x08) != 0) {
      if (!HasBytes(glyph, cursor, 1)) {
        return false;
      }
      runLength += glyph[cursor++];
    }
    if (runLength > pointCount - decodedPoints) {
      return false;
    }

    const size_t xBytesPerPoint = (flags & 0x02) != 0 ? 1 : ((flags & 0x10) != 0 ? 0 : 2);
    const size_t yBytesPerPoint = (flags & 0x04) != 0 ? 1 : ((flags & 0x20) != 0 ? 0 : 2);
    const size_t bytesPerPoint = xBytesPerPoint + yBytesPerPoint;
    if (bytesPerPoint != 0 &&
        runLength > (std::numeric_limits<size_t>::max() - coordinateBytes) / bytesPerPoint) {
      return false;
    }
    coordinateBytes += runLength * bytesPerPoint;
    decodedPoints += runLength;
  }

  if (!HasBytes(glyph, cursor, coordinateBytes)) {
    return false;
  }

  // stb allocates n + 2 * contours vertices for a simple glyph. Its decode makes three passes
  // over the points followed by one conversion pass; include the allocation/output bound as a
  // fifth unit of work so both CPU and memory are explicitly capped.
  size_t maximumVertices = 0;
  if (!AddWithin(pointCount, static_cast<size_t>(contourCount) * 2, kMaximumExpandedGlyphVertices,
                 &maximumVertices)) {
    return false;
  }
  size_t work = maximumVertices;
  for (int pass = 0; pass < 4; ++pass) {
    if (!AddWithin(work, pointCount, kMaximumGlyphOutlineWork, &work)) {
      return false;
    }
  }
  *complexity =
      GlyphComplexity{static_cast<uint32_t>(maximumVertices), static_cast<uint32_t>(work), 1};
  return true;
}

bool ParseCompoundGlyph(std::span<const uint8_t> glyph, size_t numGlyphs,
                        std::vector<uint16_t>* dependencies, size_t* totalComponents) {
  size_t cursor = 10;
  uint16_t flags = 0;
  bool hasInstructions = false;
  do {
    if (!HasBytes(glyph, cursor, 4) || *totalComponents >= kMaximumCompoundComponentRecords) {
      return false;
    }

    flags = ReadBe16(glyph.data() + cursor);
    const uint16_t dependency = ReadBe16(glyph.data() + cursor + 2);
    cursor += 4;
    ++*totalComponents;

    if ((flags & ~kKnownCompoundFlags) != 0 || (flags & kArgsAreXyValues) == 0 ||
        dependency >= numGlyphs ||
        ((flags & kScaledComponentOffset) != 0 && (flags & kUnscaledComponentOffset) != 0)) {
      return false;
    }

    const unsigned int transformKinds = ((flags & kWeHaveAScale) != 0 ? 1u : 0u) +
                                        ((flags & kWeHaveAnXAndYScale) != 0 ? 1u : 0u) +
                                        ((flags & kWeHaveATwoByTwo) != 0 ? 1u : 0u);
    if (transformKinds > 1) {
      return false;
    }

    size_t payloadBytes = (flags & kArg1And2AreWords) != 0 ? 4 : 2;
    if ((flags & kWeHaveAScale) != 0) {
      payloadBytes += 2;
    } else if ((flags & kWeHaveAnXAndYScale) != 0) {
      payloadBytes += 4;
    } else if ((flags & kWeHaveATwoByTwo) != 0) {
      payloadBytes += 8;
    }
    if (!HasBytes(glyph, cursor, payloadBytes)) {
      return false;
    }
    cursor += payloadBytes;
    dependencies->push_back(dependency);
    hasInstructions = hasInstructions || (flags & kWeHaveInstructions) != 0;
  } while ((flags & kMoreComponents) != 0);

  if (hasInstructions) {
    if (!HasBytes(glyph, cursor, 2)) {
      return false;
    }
    const size_t instructionLength = ReadBe16(glyph.data() + cursor);
    cursor += 2;
    if (!HasBytes(glyph, cursor, instructionLength)) {
      return false;
    }
  }
  return true;
}

bool ValidateDependencyGraph(std::span<const DependencyRange> ranges,
                             std::span<const uint16_t> dependencies,
                             std::span<GlyphComplexity> complexities) {
  std::vector<uint8_t> colors(ranges.size(), 0);
  std::array<DfsFrame, kMaximumCompoundGlyphDepth> stack{};

  // Empty and simple glyphs have no dependency range and already carry their parsed complexity.
  // Mark them complete so a compound parent consumes that memoized value instead of overwriting it
  // with the no-dependency defaults during DFS finalization.
  for (size_t glyph = 0; glyph < ranges.size(); ++glyph) {
    if (ranges[glyph].count == 0) {
      colors[glyph] = 2;
    }
  }

  for (size_t root = 0; root < ranges.size(); ++root) {
    if (colors[root] != 0) {
      continue;
    }

    size_t depth = 1;
    stack[0] = DfsFrame{static_cast<uint16_t>(root), 0};
    colors[root] = 1;
    while (depth != 0) {
      DfsFrame& frame = stack[depth - 1];
      const DependencyRange range = ranges[frame.glyph];
      if (frame.nextDependency < range.count) {
        const uint16_t child = dependencies[range.begin + frame.nextDependency++];
        if (colors[child] == 1) {
          return false;
        }
        if (colors[child] == 0) {
          if (depth >= kMaximumCompoundGlyphDepth) {
            return false;
          }
          colors[child] = 1;
          stack[depth++] = DfsFrame{child, 0};
        }
        continue;
      }

      size_t longestDepth = 1;
      size_t vertices = 0;
      size_t work = 1;
      for (size_t i = 0; i < range.count; ++i) {
        const uint16_t child = dependencies[range.begin + i];
        const GlyphComplexity childComplexity = complexities[child];

        // Memoized depth is required even for an already-black/shared child: physical DFS stack
        // depth alone misses a new parent attached to a previously completed depth-32 tail.
        const size_t childDepth = static_cast<size_t>(childComplexity.depth) + 1;
        longestDepth = std::max(longestDepth, childDepth);
        if (longestDepth > kMaximumCompoundGlyphDepth) {
          return false;
        }

        size_t newVertices = 0;
        if (!AddWithin(vertices, childComplexity.vertices, kMaximumExpandedGlyphVertices,
                       &newVertices)) {
          return false;
        }

        // stb recursively decodes the child for every component occurrence, transforms every
        // child vertex, then allocates and copies the entire accumulated prefix plus that child.
        // Applying the memoized child cost for every dependency also captures nested/shared DAG
        // multiplication without recursively traversing it here.
        if (!AddWithin(work, childComplexity.work, kMaximumGlyphOutlineWork, &work) ||
            !AddWithin(work, childComplexity.vertices, kMaximumGlyphOutlineWork, &work) ||
            !AddWithin(work, newVertices, kMaximumGlyphOutlineWork, &work) ||
            !AddWithin(work, 1, kMaximumGlyphOutlineWork, &work)) {
          return false;
        }
        vertices = newVertices;
      }
      complexities[frame.glyph] =
          GlyphComplexity{static_cast<uint32_t>(vertices), static_cast<uint32_t>(work),
                          static_cast<uint8_t>(longestDepth)};
      colors[frame.glyph] = 2;
      --depth;
    }
  }
  return true;
}

struct ParsedTableDirectory {
  std::unique_ptr<SfntFont::TableRecord[]> tables;
  size_t count = 0;
};

std::optional<size_t> ReadTableCount(std::span<const uint8_t> data) {
  if (data.size() < 12 || !IsSfntMagic(ReadBe32(data.data()))) {
    return std::nullopt;
  }
  const size_t count = ReadBe16(data.data() + 4);
  if (count > kMaximumSfntTables || count > (data.size() - 12) / 16) {
    return std::nullopt;
  }
  return count;
}

std::optional<ParsedTableDirectory> LoadTableDirectory(std::span<const uint8_t> data,
                                                       size_t count) {
  ParsedTableDirectory directory;
  directory.count = count;
  if (count != 0) {
    directory.tables = std::make_unique<SfntFont::TableRecord[]>(count);
  }
  for (size_t index = 0; index < count; ++index) {
    const size_t recordOffset = 12 + index * 16;
    const uint32_t tableOffset = ReadBe32(data.data() + recordOffset + 8);
    const uint32_t tableLength = ReadBe32(data.data() + recordOffset + 12);
    if (!HasBytes(data, tableOffset, tableLength)) {
      return std::nullopt;
    }
    directory.tables[index] =
        SfntFont::TableRecord{ReadBe32(data.data() + recordOffset), tableOffset, tableLength};
  }
  return directory;
}

bool SortAndValidateUniqueTables(ParsedTableDirectory& directory) {
  if (directory.count > 1) {
    std::sort(directory.tables.get(), directory.tables.get() + directory.count,
              [](const SfntFont::TableRecord& lhs, const SfntFont::TableRecord& rhs) {
                return lhs.tag < rhs.tag;
              });
  }
  for (size_t index = 1; index < directory.count; ++index) {
    if (directory.tables[index - 1].tag == directory.tables[index].tag) {
      return false;
    }
  }
  return true;
}

std::optional<ParsedTableDirectory> ParseTableDirectory(std::span<const uint8_t> data) {
  const std::optional<size_t> count = ReadTableCount(data);
  if (!count.has_value()) {
    return std::nullopt;
  }
  std::optional<ParsedTableDirectory> directory = LoadTableDirectory(data, *count);
  if (!directory.has_value() || !SortAndValidateUniqueTables(*directory)) {
    return std::nullopt;
  }
  return directory;
}

struct TrueTypeMetadata {
  std::span<const uint8_t> head;
  std::span<const uint8_t> maxp;
  std::span<const uint8_t> loca;
};

std::optional<TrueTypeMetadata> FindTrueTypeMetadata(const SfntFont& font,
                                                     std::span<const uint8_t> data) {
  const auto head = font.findTable(data, "head");
  const auto maxp = font.findTable(data, "maxp");
  const auto loca = font.findTable(data, "loca");
  if (!head || head->size() < 54 || !maxp || maxp->size() < 6 || !loca) {
    return std::nullopt;
  }
  return TrueTypeMetadata{*head, *maxp, *loca};
}

struct ParsedLocaIndex {
  std::unique_ptr<uint32_t[]> offsets;
  size_t numGlyphs = 0;
};

std::optional<ParsedLocaIndex> ParseLocaIndex(const TrueTypeMetadata& metadata,
                                              std::span<const uint8_t> glyf) {
  const int16_t format = static_cast<int16_t>(ReadBe16(metadata.head.data() + 50));
  if (format != 0 && format != 1) {
    return std::nullopt;
  }
  ParsedLocaIndex index;
  index.numGlyphs = ReadBe16(metadata.maxp.data() + 4);
  const size_t count = index.numGlyphs + 1;
  const size_t entrySize = format == 0 ? 2 : 4;
  if (count > metadata.loca.size() / entrySize) {
    return std::nullopt;
  }
  index.offsets = std::make_unique<uint32_t[]>(count);

  uint32_t previousOffset = 0;
  for (size_t entry = 0; entry < count; ++entry) {
    const uint32_t offset =
        format == 0 ? static_cast<uint32_t>(ReadBe16(metadata.loca.data() + entry * 2)) * 2
                    : ReadBe32(metadata.loca.data() + entry * 4);
    if (offset < previousOffset || offset > glyf.size()) {
      return std::nullopt;
    }
    index.offsets[entry] = offset;
    previousOffset = offset;
  }
  return index;
}

bool ValidateGlyph(size_t glyphIndex, std::span<const uint8_t> glyf,
                   std::span<const uint32_t> offsets, std::vector<DependencyRange>& ranges,
                   std::vector<GlyphComplexity>& complexities, std::vector<uint16_t>& dependencies,
                   size_t& totalComponents, size_t& totalPoints) {
  const size_t start = offsets[glyphIndex];
  const size_t end = offsets[glyphIndex + 1];
  if (start == end) {
    return true;
  }
  const std::span<const uint8_t> glyph = glyf.subspan(start, end - start);
  if (glyph.size() < 10) {
    return false;
  }

  const int16_t contourCount = static_cast<int16_t>(ReadBe16(glyph.data()));
  if (contourCount >= 0) {
    return contourCount == 0 || ValidateSimpleGlyph(glyph, static_cast<uint16_t>(contourCount),
                                                    &totalPoints, &complexities[glyphIndex]);
  }
  if (contourCount != -1) {
    return false;
  }

  const size_t dependencyStart = dependencies.size();
  if (!ParseCompoundGlyph(glyph, complexities.size(), &dependencies, &totalComponents)) {
    return false;
  }
  ranges[glyphIndex] =
      DependencyRange{static_cast<uint32_t>(dependencyStart),
                      static_cast<uint32_t>(dependencies.size() - dependencyStart)};
  return true;
}

std::optional<std::vector<GlyphComplexity>> ValidateGlyphOutlines(std::span<const uint8_t> glyf,
                                                                  std::span<const uint32_t> offsets,
                                                                  size_t numGlyphs) {
  std::vector<DependencyRange> ranges(numGlyphs);
  std::vector<GlyphComplexity> complexities(numGlyphs);
  std::vector<uint16_t> dependencies;
  dependencies.reserve(std::min(glyf.size() / 4, kMaximumCompoundComponentRecords));
  size_t totalComponents = 0;
  size_t totalPoints = 0;
  for (size_t glyph = 0; glyph < numGlyphs; ++glyph) {
    if (!ValidateGlyph(glyph, glyf, offsets, ranges, complexities, dependencies, totalComponents,
                       totalPoints)) {
      return std::nullopt;
    }
  }
  if (!ValidateDependencyGraph(ranges, dependencies, complexities)) {
    return std::nullopt;
  }
  return complexities;
}

struct CffComplexityIndex {
  std::unique_ptr<SfntFont::GlyphOutlineComplexity[]> glyphs;
  std::size_t count = 0;
};

std::optional<CffComplexityIndex> BuildCffComplexityIndex(const SfntFont& font,
                                                          std::span<const uint8_t> data,
                                                          std::span<const uint8_t> cff, bool isCff2,
                                                          const SfntValidationOptions& options,
                                                          SfntValidationMetrics* metrics) {
  const auto maxp = font.findTable(data, "maxp");
  if (!maxp.has_value() || maxp->size() < 6 || (isCff2 && font.hasTable("fvar"))) {
    return std::nullopt;
  }
  const std::size_t expectedGlyphs = ReadBe16(maxp->data() + 4);
  const CffOutlineValidationResult validated =
      ValidateCffOutlineComplexities(cff, isCff2, expectedGlyphs, options.maximumCffValidationWork);
  if (metrics) {
    metrics->cffValidationWork = validated.work;
    metrics->cffWorkLimitExceeded =
        validated.status == CffOutlineValidationStatus::WorkLimitExceeded;
  }
  if (validated.status != CffOutlineValidationStatus::Complete ||
      validated.glyphs.size() != expectedGlyphs) {
    return std::nullopt;
  }

  CffComplexityIndex index;
  index.count = expectedGlyphs;
  if (index.count != 0) {
    index.glyphs = std::make_unique<SfntFont::GlyphOutlineComplexity[]>(index.count);
    for (std::size_t glyph = 0; glyph < index.count; ++glyph) {
      index.glyphs[glyph] = {
          .maximumVertices = validated.glyphs[glyph].maximumVertices,
          .work = validated.glyphs[glyph].work,
      };
    }
  }
  return index;
}

void ResetValidationMetrics(SfntValidationMetrics* metrics) {
  if (metrics) {
    *metrics = {};
  }
}

}  // namespace

uint32_t SfntTag(std::string_view tag) {
  if (tag.size() != 4) {
    return 0;
  }
  return (static_cast<uint32_t>(static_cast<uint8_t>(tag[0])) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(tag[1])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(tag[2])) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(tag[3]));
}

uint32_t SfntTableChecksum(std::span<const uint8_t> data, uint32_t initial) {
  uint32_t checksum = initial;
  const size_t wholeWordBytes = data.size() & ~size_t{3};
  const uint8_t* bytes = data.data();
  for (size_t offset = 0; offset < wholeWordBytes; offset += 4) {
    checksum += ReadBe32(bytes + offset);
  }
  if (wholeWordBytes < data.size()) {
    uint8_t lastWord[4] = {0, 0, 0, 0};
    std::memcpy(lastWord, bytes + wholeWordBytes, data.size() - wholeWordBytes);
    checksum += ReadBe32(lastWord);
  }
  return checksum;
}

SfntFont::SfntFont() = default;
SfntFont::~SfntFont() = default;
SfntFont::SfntFont(SfntFont&&) noexcept = default;
SfntFont& SfntFont::operator=(SfntFont&&) noexcept = default;

std::optional<SfntFont> SfntFont::Validate(std::span<const uint8_t> data,
                                           const SfntValidationOptions& options,
                                           SfntValidationMetrics* metrics) {
  ResetValidationMetrics(metrics);
  std::optional<ParsedTableDirectory> directory = ParseTableDirectory(data);
  if (!directory.has_value()) {
    return std::nullopt;
  }

  SfntFont font;
  font.numTables_ = directory->count;
  font.tables_ = std::move(directory->tables);
  const auto glyf = font.findTable(data, "glyf");
  const auto cff1 = font.findTable(data, "CFF ");
  const auto cff2 = font.findTable(data, "CFF2");
  const std::size_t outlineTableCount = static_cast<std::size_t>(glyf.has_value()) +
                                        static_cast<std::size_t>(cff1.has_value()) +
                                        static_cast<std::size_t>(cff2.has_value());
  if (outlineTableCount != 1) {
    return font;
  }
  if (!glyf.has_value()) {
    if (auto cffIndex = BuildCffComplexityIndex(font, data, cff2.has_value() ? *cff2 : *cff1,
                                                cff2.has_value(), options, metrics)) {
      font.numGlyphs_ = cffIndex->count;
      font.glyphComplexities_ = std::move(cffIndex->glyphs);
    }
    return font;
  }

  const std::optional<TrueTypeMetadata> metadata = FindTrueTypeMetadata(font, data);
  if (!metadata.has_value()) {
    return std::nullopt;
  }
  std::optional<ParsedLocaIndex> loca = ParseLocaIndex(*metadata, *glyf);
  if (!loca.has_value()) {
    return std::nullopt;
  }

  std::optional<std::vector<GlyphComplexity>> complexities = ValidateGlyphOutlines(
      *glyf, std::span<const uint32_t>(loca->offsets.get(), loca->numGlyphs + 1), loca->numGlyphs);
  if (!complexities.has_value()) {
    return std::nullopt;
  }

  font.numGlyphs_ = loca->numGlyphs;
  font.glyphOffsets_ = std::move(loca->offsets);
  if (font.numGlyphs_ != 0) {
    font.glyphComplexities_ = std::make_unique<SfntFont::GlyphOutlineComplexity[]>(font.numGlyphs_);
    for (size_t glyph = 0; glyph < font.numGlyphs_; ++glyph) {
      font.glyphComplexities_[glyph] = {
          .maximumVertices = (*complexities)[glyph].vertices,
          .work = (*complexities)[glyph].work,
      };
    }
  }
  return font;
}

const SfntFont::TableRecord* SfntFont::findRecord(uint32_t tag) const {
  if (numTables_ == 0) {
    return nullptr;
  }
  const TableRecord* const begin = tables_.get();
  const TableRecord* const end = begin + numTables_;
  const TableRecord* const found = std::lower_bound(
      begin, end, tag,
      [](const TableRecord& record, uint32_t value) { return record.tag < value; });
  return found != end && found->tag == tag ? found : nullptr;
}

std::optional<std::span<const uint8_t>> SfntFont::findTable(std::span<const uint8_t> data,
                                                            std::string_view tag) const {
  if (tag.size() != 4) {
    return std::nullopt;
  }
  const TableRecord* const record = findRecord(SfntTag(tag));
  if (!record || !HasBytes(data, record->offset, record->length)) {
    return std::nullopt;
  }
  return data.subspan(record->offset, record->length);
}

bool SfntFont::hasTable(std::string_view tag) const {
  return tag.size() == 4 && findRecord(SfntTag(tag)) != nullptr;
}

bool SfntFont::tablesFollowDirectory() const {
  const size_t directoryEnd = 12 + numTables_ * 16;
  return std::all_of(tables_.get(), tables_.get() + numTables_,
                     [directoryEnd](const TableRecord& table) {
                       return table.length == 0 || table.offset >= directoryEnd;
                     });
}

std::optional<SfntFont::GlyphOutlineComplexity> SfntFont::glyphOutlineComplexity(
    size_t glyphIndex) const {
  if (!glyphComplexities_ || glyphIndex >= numGlyphs_) {
    return std::nullopt;
  }
  return glyphComplexities_[glyphIndex];
}

size_t SfntFont::retainedBytes() const {
  return numTables_ * sizeof(TableRecord) +
         (glyphOffsets_ ? (numGlyphs_ + 1) * sizeof(uint32_t) : 0) +
         (glyphComplexities_ ? numGlyphs_ * sizeof(GlyphOutlineComplexity) : 0);
}

bool ValidateSfnt(std::span<const uint8_t> data) {
  return SfntFont::Validate(data).has_value();
}

std::optional<std::span<const uint8_t>> FindSfntTable(std::span<const uint8_t> data,
                                                      std::string_view tag) {
  if (tag.size() != 4) {
    return std::nullopt;
  }
  auto font = SfntFont::Validate(data);
  return font ? font->findTable(data, tag) : std::nullopt;
}

}  // namespace donner::fonts
