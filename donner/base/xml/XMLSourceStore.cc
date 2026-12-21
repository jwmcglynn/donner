#include "donner/base/xml/XMLSourceStore.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace donner::xml {

namespace {

void SaturatingIncrement(std::uint64_t& value) {
  if (value != std::numeric_limits<std::uint64_t>::max()) {
    ++value;
  }
}

void SaturatingAdd(std::uint64_t& value, std::size_t amount) {
  const std::uint64_t unsignedAmount = static_cast<std::uint64_t>(amount);
  if (unsignedAmount > std::numeric_limits<std::uint64_t>::max() - value) {
    value = std::numeric_limits<std::uint64_t>::max();
  } else {
    value += unsignedAmount;
  }
}

bool IsContinuationByte(unsigned char byte) {
  return (byte & 0xC0U) == 0x80U;
}

int Utf8SequenceLength(unsigned char lead) {
  if ((lead & 0x80U) == 0x00U) {
    return 1;
  }
  if ((lead & 0xE0U) == 0xC0U) {
    return 2;
  }
  if ((lead & 0xF0U) == 0xE0U) {
    return 3;
  }
  if ((lead & 0xF8U) == 0xF0U) {
    return 4;
  }
  return 0;
}

std::int32_t DecodeUtf8(const unsigned char* bytes, int length) {
  for (int i = 1; i < length; ++i) {
    if (!IsContinuationByte(bytes[i])) {
      return -1;
    }
  }

  std::int32_t codepoint = 0;
  switch (length) {
    case 1: codepoint = static_cast<std::int32_t>(bytes[0] & 0x7FU); break;
    case 2:
      codepoint = ((static_cast<std::int32_t>(bytes[0]) & 0x1F) << 6) |
                  (static_cast<std::int32_t>(bytes[1]) & 0x3F);
      break;
    case 3:
      codepoint = ((static_cast<std::int32_t>(bytes[0]) & 0x0F) << 12) |
                  ((static_cast<std::int32_t>(bytes[1]) & 0x3F) << 6) |
                  (static_cast<std::int32_t>(bytes[2]) & 0x3F);
      break;
    case 4:
      codepoint = ((static_cast<std::int32_t>(bytes[0]) & 0x07) << 18) |
                  ((static_cast<std::int32_t>(bytes[1]) & 0x3F) << 12) |
                  ((static_cast<std::int32_t>(bytes[2]) & 0x3F) << 6) |
                  (static_cast<std::int32_t>(bytes[3]) & 0x3F);
      break;
    default: return -1;
  }

  if ((length == 2 && codepoint < 0x80) || (length == 3 && codepoint < 0x800) ||
      (length == 4 && codepoint < 0x10000)) {
    return -1;
  }
  if (codepoint > 0x10FFFF) {
    return -1;
  }
  if (codepoint >= 0xD800 && codepoint <= 0xDFFF) {
    return -1;
  }
  return codepoint;
}

bool IsValidXmlSourceCodepoint(std::int32_t codepoint) {
  if (codepoint <= 0) {
    return false;
  }
  if (codepoint < 0x20 && codepoint != 0x09 && codepoint != 0x0A && codepoint != 0x0D) {
    return false;
  }
  if (codepoint == 0xFFFE || codepoint == 0xFFFF) {
    return false;
  }
  return true;
}

bool ReplacementRangeIsValid(std::size_t sourceSize, std::size_t offset, std::size_t length) {
  return offset <= sourceSize && length <= sourceSize - offset;
}

bool ReplacementFitsLimit(std::size_t sourceSize, std::size_t removedLength,
                          std::size_t insertedLength, std::size_t maximumSourceSize) {
  const std::size_t retainedSourceSize = sourceSize - removedLength;
  return retainedSourceSize <= maximumSourceSize &&
         insertedLength <= maximumSourceSize - retainedSourceSize;
}

template <typename AnchorT>
bool UpdateAnchorForReplacement(AnchorT& anchor, std::size_t offset, std::size_t removedLength,
                                std::size_t end, std::size_t insertedLength) {
  if (removedLength == 0) {
    if (anchor.offset > offset ||
        (anchor.offset == offset && anchor.bias == SourceAnchorBias::After)) {
      anchor.offset += insertedLength;
    }
    return false;
  }
  if (anchor.offset < offset) {
    return false;
  }
  if (anchor.offset > end) {
    anchor.offset = anchor.offset - removedLength + insertedLength;
    return false;
  }
  if (anchor.offset == offset || anchor.offset == end) {
    anchor.offset = anchor.bias == SourceAnchorBias::After ? offset + insertedLength : offset;
    return false;
  }
  return true;
}

template <typename AnchorVecT, typename RetireCallbackT>
void UpdateAnchorsForReplacement(AnchorVecT& anchors, std::size_t offset, std::size_t removedLength,
                                 std::size_t insertedLength, RetireCallbackT&& retireCallback) {
  const std::size_t end = offset + removedLength;
  std::size_t write = 0;
  for (std::size_t read = 0; read < anchors.size(); ++read) {
    if (anchors[read].anchor.retired) {
      continue;
    }
    if (UpdateAnchorForReplacement(anchors[read].anchor, offset, removedLength, end,
                                   insertedLength)) {
      retireCallback();
    } else {
      if (write != read) {
        anchors[write] = anchors[read];
      }
      ++write;
    }
  }
  anchors.resize(write);
}

template <typename AnchorVecT, typename RetireCallbackT>
void UpdateAnchorsForRemovals(AnchorVecT& anchors, std::span<const SourceEditRange> nonEmptyRanges,
                              std::span<const std::size_t> prefixRemoved,
                              RetireCallbackT&& retireCallback) {
  const std::size_t rangeCount = nonEmptyRanges.size();
  std::size_t write = 0;
  for (std::size_t read = 0; read < anchors.size(); ++read) {
    if (anchors[read].anchor.retired) {
      continue;
    }
    auto& anchor = anchors[read].anchor;
    const auto it = std::lower_bound(
        nonEmptyRanges.begin(), nonEmptyRanges.end(), anchor.offset,
        [](const SourceEditRange& range, std::size_t offset) { return range.end < offset; });
    if (it == nonEmptyRanges.end()) {
      anchor.offset -= prefixRemoved[rangeCount];
    } else {
      const std::size_t index = static_cast<std::size_t>(it - nonEmptyRanges.begin());
      if (anchor.offset <= it->start) {
        anchor.offset -= prefixRemoved[index];
      } else if (anchor.offset == it->end) {
        anchor.offset -= prefixRemoved[index + 1];
      } else {
        retireCallback();
        continue;
      }
    }
    if (write != read) {
      anchors[write] = anchors[read];
    }
    ++write;
  }
  anchors.resize(write);
}

std::string RebuildSourceWithoutRanges(std::string_view source,
                                       std::span<const SourceEditRange> ranges,
                                       std::size_t totalRemoved) {
  std::string rebuilt;
  rebuilt.reserve(source.size() - totalRemoved);
  std::size_t cursor = 0;
  for (const SourceEditRange& range : ranges) {
    if (range.start > cursor) {
      rebuilt.append(source.data() + cursor, range.start - cursor);
    }
    cursor = range.end;
  }
  if (cursor < source.size()) {
    rebuilt.append(source.data() + cursor, source.size() - cursor);
  }
  return rebuilt;
}

std::vector<XMLSourceDelta> BuildRemovalDeltas(std::span<const SourceEditRange> ranges,
                                               std::uint64_t sourceVersion) {
  std::vector<XMLSourceDelta> deltas;
  deltas.reserve(ranges.size());
  std::size_t removedSoFar = 0;
  for (const SourceEditRange& range : ranges) {
    const std::size_t length = range.end - range.start;
    deltas.push_back(XMLSourceDelta{
        .offset = range.start - removedSoFar,
        .removedLength = length,
        .insertedLength = 0,
        .sourceVersion = sourceVersion,
    });
    removedSoFar += length;
  }
  return deltas;
}

template <typename AnchorVecT, typename RetireCallbackT>
void ApplyAnchorRemovals(AnchorVecT& anchors, std::span<const SourceEditRange> ranges,
                         RetireCallbackT&& retireCallback) {
  std::vector<SourceEditRange> nonEmptyRanges;
  nonEmptyRanges.reserve(ranges.size());
  std::vector<std::size_t> prefixRemoved;
  prefixRemoved.reserve(ranges.size() + 1);
  prefixRemoved.push_back(0);
  for (const SourceEditRange& range : ranges) {
    if (range.start < range.end) {
      nonEmptyRanges.push_back(range);
      prefixRemoved.push_back(prefixRemoved.back() + (range.end - range.start));
    }
  }
  UpdateAnchorsForRemovals(anchors, nonEmptyRanges, prefixRemoved,
                           std::forward<RetireCallbackT>(retireCallback));
}

template <typename BoundaryFn>
std::optional<std::size_t> ValidateRemovalRanges(std::span<const SourceEditRange> ranges,
                                                 std::size_t sourceSize,
                                                 const BoundaryFn& isBoundary) {
  std::size_t totalRemoved = 0;
  for (std::size_t i = 0; i < ranges.size(); ++i) {
    const SourceEditRange& range = ranges[i];
    if (range.start > range.end || range.end > sourceSize) {
      return std::nullopt;
    }
    if (i > 0 && ranges[i - 1].end > range.start) {
      return std::nullopt;
    }
    if (!isBoundary(range.start) || !isBoundary(range.end)) {
      return std::nullopt;
    }
    totalRemoved += range.end - range.start;
  }
  return totalRemoved;
}

void CountAnchorProbe(std::uint64_t* probeCounter) {
  if (probeCounter != nullptr) {
    ++(*probeCounter);
  }
}

bool IsOutOfAnchorIdBounds(std::uint32_t id, std::uint32_t nextAnchorId) {
  return id == 0 || (nextAnchorId != 0 && id >= nextAnchorId);
}

template <typename IterT>
IterT LowerBoundAnchorRange(IterT begin, IterT end, std::uint32_t id, std::uint64_t* probeCounter) {
  const auto it =
      std::lower_bound(begin, end, id, [probeCounter](const auto& entry, std::uint32_t value) {
        CountAnchorProbe(probeCounter);
        return entry.id < value;
      });
  return (it != end && it->id == id) ? it : end;
}

template <typename AnchorVecT>
auto FindAnchorEntry(AnchorVecT& anchors, std::uint32_t nextAnchorId, std::uint32_t id,
                     std::uint64_t* probeCounter = nullptr) {
  if (IsOutOfAnchorIdBounds(id, nextAnchorId) || anchors.empty()) {
    return anchors.end();
  }

  const std::size_t directIndex = static_cast<std::size_t>(id - 1);
  if (directIndex >= anchors.size()) {
    return LowerBoundAnchorRange(anchors.begin(), anchors.end(), id, probeCounter);
  }

  CountAnchorProbe(probeCounter);
  if (anchors[directIndex].id == id) {
    return anchors.begin() + static_cast<std::ptrdiff_t>(directIndex);
  }
  // Entries are appended with strictly increasing ids starting at 1 and compacted in order, so
  // `anchors[i].id >= i + 1` always holds and any match for `id` lies before `directIndex`.
  assert(anchors[directIndex].id > id);
  const auto searchEnd = anchors.begin() + static_cast<std::ptrdiff_t>(directIndex);
  const auto it = LowerBoundAnchorRange(anchors.begin(), searchEnd, id, probeCounter);
  return it != searchEnd ? it : anchors.end();
}

}  // namespace

XMLSourceStore::XMLSourceStore(std::string source, std::size_t maximumSourceSize,
                               std::uint64_t initialSourceVersion)
    : XMLSourceStore(std::move(source), ResourceLimits{.maximumSourceSize = maximumSourceSize},
                     initialSourceVersion) {}

XMLSourceStore::XMLSourceStore(std::string source, ResourceLimits limits,
                               std::uint64_t initialSourceVersion)
    : source_(std::move(source)), resourceLimits_(limits), sourceVersion_(initialSourceVersion) {
  resourceLimits_.maximumSourceSize = std::max(resourceLimits_.maximumSourceSize, source_.size());
}

XMLSourceStore::ResourceStats XMLSourceStore::resourceStats() const {
  return ResourceStats{
      .liveAnchorCount = liveAnchorCount_,
      .peakLiveAnchorCount = peakLiveAnchorCount_,
      .totalCreatedAnchors = totalCreatedAnchors_,
      .totalRetiredAnchors = totalRetiredAnchors_,
      .totalAnchorUpdateWork = totalAnchorUpdateWork_,
      .lastAnchorUpdateWork = lastAnchorUpdateWork_,
      .anchorUpdateWorkRejections = anchorUpdateWorkRejections_,
  };
}

bool XMLSourceStore::setResourceLimits(ResourceLimits limits) {
  if (limits.maximumSourceSize < source_.size() ||
      limits.maximumLiveAnchorCount < liveAnchorCount_) {
    return false;
  }

  resourceLimits_ = limits;
  return true;
}

std::optional<SourceAnchorId> XMLSourceStore::createAnchor(std::size_t offset,
                                                           SourceAnchorBias bias) {
  if (!isBoundary(offset) || liveAnchorCount_ >= resourceLimits_.maximumLiveAnchorCount ||
      nextAnchorId_ == 0) {
    return std::nullopt;
  }

  const SourceAnchorId id{nextAnchorId_++};
  anchors_.push_back(AnchorEntry{
      .id = id.value,
      .anchor =
          Anchor{
              .offset = offset,
              .bias = bias,
              .retired = false,
          },
  });
  ++liveAnchorCount_;
  recordCreatedAnchor();
  return id;
}

std::optional<SourceAnchorSpan> XMLSourceStore::createSpan(std::size_t start, std::size_t end,
                                                           SourceAnchorBias startBias,
                                                           SourceAnchorBias endBias) {
  if (end < start) {
    return std::nullopt;
  }

  std::optional<SourceAnchorId> startAnchor = createAnchor(start, startBias);
  if (!startAnchor.has_value()) {
    return std::nullopt;
  }

  std::optional<SourceAnchorId> endAnchor = createAnchor(end, endBias);
  if (!endAnchor.has_value()) {
    invalidateAnchor(*startAnchor);
    return std::nullopt;
  }

  return SourceAnchorSpan{
      .start = *startAnchor,
      .end = *endAnchor,
  };
}

std::optional<std::size_t> XMLSourceStore::resolveAnchor(SourceAnchorId id) const {
  const Anchor* anchor = findAnchor(id);
  if (anchor == nullptr) {
    return std::nullopt;
  }

  return anchor->offset;
}

std::optional<ResolvedSourceSpan> XMLSourceStore::resolveSpan(SourceAnchorSpan span) const {
  std::optional<std::size_t> start = resolveAnchor(span.start);
  std::optional<std::size_t> end = resolveAnchor(span.end);
  if (!start.has_value() || !end.has_value() || *end < *start) {
    return std::nullopt;
  }

  return ResolvedSourceSpan{
      .start = *start,
      .end = *end,
  };
}

void XMLSourceStore::invalidateAnchor(SourceAnchorId id) {
  if (!id.isValid()) {
    return;
  }

  const auto it = FindAnchorEntry(anchors_, nextAnchorId_, id.value, &anchorRetirementWork_);
  if (it != anchors_.end() && !it->anchor.retired) {
    ++anchorRetirementWork_;
    it->anchor.retired = true;
    assert(liveAnchorCount_ > 0);
    --liveAnchorCount_;
    recordRetiredAnchor();
    if (shouldCompactRetiredAnchors()) {
      compactRetiredAnchors();
    }
  }
}

std::optional<XMLSourceDelta> XMLSourceStore::replace(std::size_t offset, std::size_t length,
                                                      std::string_view replacement) {
  if (sourceVersion_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::nullopt;
  }
  if (!ReplacementRangeIsValid(source_.size(), offset, length)) {
    return std::nullopt;
  }
  if (!ReplacementFitsLimit(source_.size(), length, replacement.size(),
                            resourceLimits_.maximumSourceSize)) {
    return std::nullopt;
  }

  const std::size_t end = offset + length;
  if (!isBoundary(offset) || !isBoundary(end) || !IsValidUtf8(replacement)) {
    return std::nullopt;
  }

  lastAnchorUpdateWork_ = 0;
  if (liveAnchorCount_ > resourceLimits_.maximumAnchorUpdateWorkPerEdit) {
    SaturatingIncrement(anchorUpdateWorkRejections_);
    return std::nullopt;
  }

  source_.replace(offset, length, replacement);
  ++sourceVersion_;

  const std::size_t insertedLength = replacement.size();
  const std::size_t anchorUpdateWork = liveAnchorCount_;
  UpdateAnchorsForReplacement(anchors_, offset, length, insertedLength, [this]() {
    assert(liveAnchorCount_ > 0);
    --liveAnchorCount_;
    recordRetiredAnchor();
  });
  assert(anchors_.size() == liveAnchorCount_);
  maybeShrinkAnchorCapacity();
  lastAnchorUpdateWork_ = anchorUpdateWork;
  SaturatingAdd(totalAnchorUpdateWork_, anchorUpdateWork);

  return XMLSourceDelta{
      .offset = offset,
      .removedLength = length,
      .insertedLength = insertedLength,
      .sourceVersion = sourceVersion_,
  };
}

std::optional<std::vector<XMLSourceDelta>> XMLSourceStore::removeRanges(
    std::span<const SourceEditRange> ranges) {
  if (ranges.empty()) {
    return std::vector<XMLSourceDelta>{};
  }
  if (sourceVersion_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::nullopt;
  }

  const std::optional<std::size_t> totalRemoved = ValidateRemovalRanges(
      ranges, source_.size(), [this](std::size_t offset) { return isBoundary(offset); });
  if (!totalRemoved.has_value()) {
    return std::nullopt;
  }

  lastAnchorUpdateWork_ = 0;
  if (liveAnchorCount_ > resourceLimits_.maximumAnchorUpdateWorkPerEdit) {
    SaturatingIncrement(anchorUpdateWorkRejections_);
    return std::nullopt;
  }

  if (*totalRemoved > 0) {
    source_ = RebuildSourceWithoutRanges(source_, ranges, *totalRemoved);
  }
  ++sourceVersion_;

  const std::size_t anchorUpdateWork = liveAnchorCount_;
  if (*totalRemoved > 0 && !anchors_.empty()) {
    ApplyAnchorRemovals(anchors_, ranges, [this]() {
      assert(liveAnchorCount_ > 0);
      --liveAnchorCount_;
      recordRetiredAnchor();
    });
    assert(anchors_.size() == liveAnchorCount_);
    maybeShrinkAnchorCapacity();
  }
  lastAnchorUpdateWork_ = anchorUpdateWork;
  SaturatingAdd(totalAnchorUpdateWork_, anchorUpdateWork);

  return BuildRemovalDeltas(ranges, sourceVersion_);
}

FileOffset XMLSourceStore::resolveLineInfo(FileOffset offset) const {
  if (!offset.offset.has_value()) {
    return offset;
  }

  if (!lineOffsets_.has_value() || lineOffsetsVersion_ != sourceVersion_) {
    lineOffsets_.emplace(std::string_view(source_));
    lineOffsetsVersion_ = sourceVersion_;
  }

  return lineOffsets_->fileOffset(offset.offset.value());
}

bool XMLSourceStore::isBoundary(std::size_t offset) const {
  if (offset > source_.size()) {
    return false;
  }
  return offset == source_.size() ||
         !IsContinuationByte(static_cast<unsigned char>(source_[offset]));
}

bool XMLSourceStore::IsValidUtf8(std::string_view value) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(value.data());
  std::size_t i = 0;
  while (i < value.size()) {
    const int length = Utf8SequenceLength(bytes[i]);
    if (length == 0 || i + static_cast<std::size_t>(length) > value.size()) {
      return false;
    }
    const std::int32_t codepoint = DecodeUtf8(bytes + i, length);
    if (!IsValidXmlSourceCodepoint(codepoint)) {
      return false;
    }
    i += static_cast<std::size_t>(length);
  }
  return true;
}

XMLSourceStore::Anchor* XMLSourceStore::findAnchor(SourceAnchorId id) {
  const auto it = FindAnchorEntry(anchors_, nextAnchorId_, id.value);
  return (it != anchors_.end() && !it->anchor.retired) ? &it->anchor : nullptr;
}

const XMLSourceStore::Anchor* XMLSourceStore::findAnchor(SourceAnchorId id) const {
  const auto it = FindAnchorEntry(anchors_, nextAnchorId_, id.value);
  return (it != anchors_.end() && !it->anchor.retired) ? &it->anchor : nullptr;
}

bool XMLSourceStore::shouldCompactRetiredAnchors() const {
  if (liveAnchorCount_ == 0) {
    return !anchors_.empty();
  }
  constexpr std::size_t kMinimumCompactionThreshold = 64;
  const std::size_t retiredCount = anchors_.size() - liveAnchorCount_;
  return anchors_.size() >= kMinimumCompactionThreshold && retiredCount > liveAnchorCount_;
}

void XMLSourceStore::compactRetiredAnchors() {
  constexpr std::size_t kMinimumShrinkCapacity = 256;
  if (liveAnchorCount_ == 0) {
    anchors_.clear();
    if (anchors_.capacity() > kMinimumShrinkCapacity) {
      std::vector<AnchorEntry>().swap(anchors_);
    }
    return;
  }

  anchorRetirementWork_ += anchors_.size();
  if (anchors_.capacity() > kMinimumShrinkCapacity && liveAnchorCount_ <= anchors_.capacity() / 4) {
    std::vector<AnchorEntry> compacted;
    compacted.reserve(std::max<std::size_t>(liveAnchorCount_ * 2, 64));
    for (const AnchorEntry& entry : anchors_) {
      if (!entry.anchor.retired) {
        compacted.push_back(entry);
      }
    }
    anchors_.swap(compacted);
  } else {
    std::erase_if(anchors_, [](const AnchorEntry& entry) { return entry.anchor.retired; });
  }
  assert(anchors_.size() == liveAnchorCount_);
}

void XMLSourceStore::maybeShrinkAnchorCapacity() {
  constexpr std::size_t kMinimumShrinkCapacity = 256;
  if (anchors_.capacity() > kMinimumShrinkCapacity && anchors_.size() <= anchors_.capacity() / 4) {
    std::vector<AnchorEntry> compacted;
    if (!anchors_.empty()) {
      compacted.reserve(std::max<std::size_t>(anchors_.size() * 2, 64));
      compacted.assign(anchors_.begin(), anchors_.end());
    }
    anchors_.swap(compacted);
  }
}

void XMLSourceStore::recordCreatedAnchor() {
  SaturatingIncrement(totalCreatedAnchors_);
  peakLiveAnchorCount_ = std::max(peakLiveAnchorCount_, liveAnchorCount_);
}

void XMLSourceStore::recordRetiredAnchor() {
  SaturatingIncrement(totalRetiredAnchors_);
}

}  // namespace donner::xml
