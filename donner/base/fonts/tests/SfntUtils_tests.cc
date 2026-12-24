#include "donner/base/fonts/SfntUtils.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/fonts/CffOutlineComplexity.h"

namespace donner::fonts {
namespace {

void WriteBe16(std::vector<uint8_t>* data, size_t offset, uint16_t value) {
  (*data)[offset] = static_cast<uint8_t>(value >> 8);
  (*data)[offset + 1] = static_cast<uint8_t>(value);
}

void WriteBe32(std::vector<uint8_t>* data, size_t offset, uint32_t value) {
  (*data)[offset] = static_cast<uint8_t>(value >> 24);
  (*data)[offset + 1] = static_cast<uint8_t>(value >> 16);
  (*data)[offset + 2] = static_cast<uint8_t>(value >> 8);
  (*data)[offset + 3] = static_cast<uint8_t>(value);
}

struct TableSpec {
  std::string_view tag;
  std::vector<uint8_t> bytes;
};

std::vector<uint8_t> MakeSfnt(std::vector<TableSpec> tables, uint32_t magic = 0x00010000) {
  const size_t directorySize = 12 + tables.size() * 16;
  std::vector<uint8_t> result(directorySize, 0);
  WriteBe32(&result, 0, magic);
  WriteBe16(&result, 4, static_cast<uint16_t>(tables.size()));

  size_t dataOffset = directorySize;
  for (size_t i = 0; i < tables.size(); ++i) {
    dataOffset = (dataOffset + 3) & ~size_t{3};
    result.resize(dataOffset + tables[i].bytes.size());
    const size_t recordOffset = 12 + i * 16;
    EXPECT_EQ(tables[i].tag.size(), 4u);
    std::copy(tables[i].tag.begin(), tables[i].tag.end(), result.begin() + recordOffset);
    WriteBe32(&result, recordOffset + 8, static_cast<uint32_t>(dataOffset));
    WriteBe32(&result, recordOffset + 12, static_cast<uint32_t>(tables[i].bytes.size()));
    std::copy(tables[i].bytes.begin(), tables[i].bytes.end(), result.begin() + dataOffset);
    dataOffset += tables[i].bytes.size();
  }
  return result;
}

uint8_t EncodeSmallInteger(size_t value) {
  EXPECT_LE(value, 107u);
  return static_cast<uint8_t>(value + 139);
}

std::vector<uint8_t> EncodeDictInteger(size_t value) {
  if (value <= 107) {
    return {EncodeSmallInteger(value)};
  }
  if (value <= 32767) {
    return {28, static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
  }
  EXPECT_LE(value, uint32_t{0x7FFFFFFF});
  return {29, static_cast<uint8_t>(value >> 24), static_cast<uint8_t>(value >> 16),
          static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
}

void AppendIndexOffset(std::vector<uint8_t>* result, size_t offset, uint8_t offsetSize) {
  for (uint8_t byte = offsetSize; byte != 0; --byte) {
    result->push_back(static_cast<uint8_t>(offset >> ((byte - 1) * 8)));
  }
}

std::vector<uint8_t> MakeCffIndex(const std::vector<std::vector<uint8_t>>& objects, bool cff2) {
  std::vector<uint8_t> result(cff2 ? 4u : 2u, 0);
  if (cff2) {
    WriteBe32(&result, 0, static_cast<uint32_t>(objects.size()));
  } else {
    WriteBe16(&result, 0, static_cast<uint16_t>(objects.size()));
  }
  if (objects.empty()) {
    return result;
  }

  size_t dataSize = 0;
  for (const std::vector<uint8_t>& object : objects) {
    dataSize += object.size();
  }
  const size_t finalOffset = dataSize + 1;
  const uint8_t offsetSize =
      finalOffset <= 0xFF ? 1 : (finalOffset <= 0xFFFF ? 2 : (finalOffset <= 0xFFFFFF ? 3 : 4));
  result.push_back(offsetSize);
  size_t offset = 1;
  for (const std::vector<uint8_t>& object : objects) {
    AppendIndexOffset(&result, offset, offsetSize);
    offset += object.size();
  }
  AppendIndexOffset(&result, offset, offsetSize);
  for (const std::vector<uint8_t>& object : objects) {
    result.insert(result.end(), object.begin(), object.end());
  }
  return result;
}

std::vector<uint8_t> MakeCff1WithSubrs(std::vector<uint8_t> charString,
                                       std::vector<std::vector<uint8_t>> localSubrs,
                                       std::vector<std::vector<uint8_t>> globalSubrs = {},
                                       std::vector<uint8_t> topDictPrefix = {}) {
  const std::vector<uint8_t> nameIndex = MakeCffIndex({{'A'}}, false);
  const std::vector<uint8_t> stringIndex = MakeCffIndex({}, false);
  const std::vector<uint8_t> globalIndex = MakeCffIndex(globalSubrs, false);
  const std::vector<uint8_t> localIndex = MakeCffIndex(localSubrs, false);
  const std::vector<uint8_t> charStrings = MakeCffIndex({std::move(charString)}, false);

  std::vector<uint8_t> topDict;
  std::vector<uint8_t> topIndex;
  std::vector<uint8_t> privateDict;
  size_t previousPrivateOffset = std::numeric_limits<size_t>::max();
  for (int iteration = 0; iteration < 8; ++iteration) {
    topIndex = MakeCffIndex({topDict}, false);
    const size_t privateOffset =
        4 + nameIndex.size() + topIndex.size() + stringIndex.size() + globalIndex.size();
    privateDict.clear();
    if (!localSubrs.empty()) {
      privateDict = EncodeDictInteger(2);
      privateDict.push_back(19);
    }
    const size_t charStringsOffset =
        privateOffset + privateDict.size() + (localSubrs.empty() ? 0 : localIndex.size());

    std::vector<uint8_t> nextTop = topDictPrefix;
    const std::vector<uint8_t> encodedCharStrings = EncodeDictInteger(charStringsOffset);
    nextTop.insert(nextTop.end(), encodedCharStrings.begin(), encodedCharStrings.end());
    nextTop.push_back(17);
    if (!privateDict.empty()) {
      const std::vector<uint8_t> privateSize = EncodeDictInteger(privateDict.size());
      const std::vector<uint8_t> encodedPrivateOffset = EncodeDictInteger(privateOffset);
      nextTop.insert(nextTop.end(), privateSize.begin(), privateSize.end());
      nextTop.insert(nextTop.end(), encodedPrivateOffset.begin(), encodedPrivateOffset.end());
      nextTop.push_back(18);
    }
    if (nextTop == topDict && privateOffset == previousPrivateOffset) {
      break;
    }
    topDict = std::move(nextTop);
    previousPrivateOffset = privateOffset;
  }
  topIndex = MakeCffIndex({topDict}, false);

  std::vector<uint8_t> result{1, 0, 4, 4};
  result.insert(result.end(), nameIndex.begin(), nameIndex.end());
  result.insert(result.end(), topIndex.begin(), topIndex.end());
  result.insert(result.end(), stringIndex.begin(), stringIndex.end());
  result.insert(result.end(), globalIndex.begin(), globalIndex.end());
  result.insert(result.end(), privateDict.begin(), privateDict.end());
  if (!localSubrs.empty()) {
    result.insert(result.end(), localIndex.begin(), localIndex.end());
  }
  result.insert(result.end(), charStrings.begin(), charStrings.end());
  return result;
}

// CFF1 UnderlinePosition (escaped operator 12 3) is real-valued metadata. Keep it before the
// required offsets so the ordinary layout loop fixes those offsets after the prefix is inserted.
std::vector<uint8_t> MakeCff1WithRealUnderlinePosition(std::vector<uint8_t> bcdBytes) {
  std::vector<uint8_t> prefix{30};  // BCD real-number operand.
  prefix.insert(prefix.end(), bcdBytes.begin(), bcdBytes.end());
  prefix.insert(prefix.end(), {12, 3});  // UnderlinePosition.
  return MakeCff1WithSubrs({14}, {}, {}, std::move(prefix));
}

std::vector<uint8_t> MakeCff1WithCharsetData(
    const std::vector<std::vector<uint8_t>>& charStrings, const std::vector<uint8_t>& charset,
    const std::vector<std::vector<uint8_t>>& localSubrs = {},
    std::optional<size_t> predefinedCharset = std::nullopt) {
  EXPECT_FALSE(charStrings.empty());
  const std::vector<uint8_t> nameIndex = MakeCffIndex({{'A'}}, false);
  const std::vector<uint8_t> stringIndex = MakeCffIndex({}, false);
  const std::vector<uint8_t> globalIndex = MakeCffIndex({}, false);
  const std::vector<uint8_t> localIndex = MakeCffIndex(localSubrs, false);
  const std::vector<uint8_t> encodedCharStrings = MakeCffIndex(charStrings, false);

  std::vector<uint8_t> topDict;
  std::vector<uint8_t> topIndex;
  std::vector<uint8_t> privateDict;
  for (int iteration = 0; iteration < 8; ++iteration) {
    topIndex = MakeCffIndex({topDict}, false);
    const size_t privateOffset =
        4 + nameIndex.size() + topIndex.size() + stringIndex.size() + globalIndex.size();
    privateDict.clear();
    if (!localSubrs.empty()) {
      privateDict = EncodeDictInteger(2);
      privateDict.push_back(19);
    }
    const size_t charStringsOffset =
        privateOffset + privateDict.size() + (localSubrs.empty() ? 0 : localIndex.size());

    const size_t charsetOffset = charStringsOffset + encodedCharStrings.size();
    std::vector<uint8_t> nextTop = EncodeDictInteger(predefinedCharset.value_or(charsetOffset));
    nextTop.push_back(15);
    const std::vector<uint8_t> encodedCharStringsOffset = EncodeDictInteger(charStringsOffset);
    nextTop.insert(nextTop.end(), encodedCharStringsOffset.begin(), encodedCharStringsOffset.end());
    nextTop.push_back(17);
    if (!privateDict.empty()) {
      const std::vector<uint8_t> privateSize = EncodeDictInteger(privateDict.size());
      const std::vector<uint8_t> encodedPrivateOffset = EncodeDictInteger(privateOffset);
      nextTop.insert(nextTop.end(), privateSize.begin(), privateSize.end());
      nextTop.insert(nextTop.end(), encodedPrivateOffset.begin(), encodedPrivateOffset.end());
      nextTop.push_back(18);
    }
    if (nextTop == topDict) {
      break;
    }
    topDict = std::move(nextTop);
  }
  topIndex = MakeCffIndex({topDict}, false);

  std::vector<uint8_t> result{1, 0, 4, 4};
  const auto append = [&](const std::vector<uint8_t>& section) {
    result.insert(result.end(), section.begin(), section.end());
  };
  append(nameIndex);
  append(topIndex);
  append(stringIndex);
  append(globalIndex);
  append(privateDict);
  if (!localSubrs.empty()) {
    result.insert(result.end(), localIndex.begin(), localIndex.end());
  }
  result.insert(result.end(), encodedCharStrings.begin(), encodedCharStrings.end());
  // Leave the charset last so truncated ranges cannot consume bytes from another structure.
  append(charset);
  return result;
}

std::vector<uint8_t> MakeCff1WithCharset(std::vector<std::vector<uint8_t>> charStrings,
                                         std::vector<uint16_t> charsetSids,
                                         std::vector<std::vector<uint8_t>> localSubrs = {}) {
  EXPECT_EQ(charStrings.size(), charsetSids.size());
  if (charsetSids.empty()) {
    ADD_FAILURE() << "The charset fixture needs its .notdef entry";
    return {};
  }
  EXPECT_EQ(charsetSids.front(), 0u);
  std::vector<uint8_t> charset{0};
  for (size_t glyph = 1; glyph < charsetSids.size(); ++glyph) {
    charset.push_back(static_cast<uint8_t>(charsetSids[glyph] >> 8));
    charset.push_back(static_cast<uint8_t>(charsetSids[glyph]));
  }
  return MakeCff1WithCharsetData(charStrings, charset, localSubrs);
}

std::vector<uint8_t> MakeCff1SeacChain(size_t depth, std::vector<uint8_t> leaf,
                                       std::vector<std::vector<uint8_t>> localSubrs = {}) {
  std::vector<std::vector<uint8_t>> charStrings{{14}, std::move(leaf)};
  std::vector<uint16_t> charsetSids{0, 34};
  for (size_t level = 1; level <= depth; ++level) {
    const uint8_t previousCode = static_cast<uint8_t>(64 + level);
    const uint8_t encodedPreviousCode = static_cast<uint8_t>(previousCode + 139);
    charStrings.push_back({139, 139, encodedPreviousCode, encodedPreviousCode, 14});
    charsetSids.push_back(static_cast<uint16_t>(34 + level));
  }
  return MakeCff1WithCharset(std::move(charStrings), std::move(charsetSids), std::move(localSubrs));
}

std::vector<uint8_t> MakeCff2WithCharString(std::vector<uint8_t> charString,
                                            std::vector<std::vector<uint8_t>> globalSubrs = {}) {
  const std::vector<uint8_t> globalIndex = MakeCffIndex(globalSubrs, true);
  const std::vector<uint8_t> charStrings = MakeCffIndex({std::move(charString)}, true);
  const std::vector<uint8_t> fdArray = MakeCffIndex({{139, 139, 18}}, true);

  std::vector<uint8_t> topDict;
  for (int iteration = 0; iteration < 8; ++iteration) {
    const size_t charStringsOffset = 5 + topDict.size() + globalIndex.size();
    const size_t fdArrayOffset = charStringsOffset + charStrings.size();
    std::vector<uint8_t> nextTop = EncodeDictInteger(charStringsOffset);
    nextTop.push_back(17);
    const std::vector<uint8_t> encodedFdArrayOffset = EncodeDictInteger(fdArrayOffset);
    nextTop.insert(nextTop.end(), encodedFdArrayOffset.begin(), encodedFdArrayOffset.end());
    nextTop.push_back(12);
    nextTop.push_back(36);
    if (nextTop == topDict) {
      break;
    }
    topDict = std::move(nextTop);
  }

  std::vector<uint8_t> result{2, 0, 5, 0, static_cast<uint8_t>(topDict.size())};
  result.insert(result.end(), topDict.begin(), topDict.end());
  result.insert(result.end(), globalIndex.begin(), globalIndex.end());
  result.insert(result.end(), charStrings.begin(), charStrings.end());
  result.insert(result.end(), fdArray.begin(), fdArray.end());
  return result;
}

std::vector<std::vector<uint8_t>> MakeCffLocalSubrBlocks(bool cff2, size_t fdCount) {
  std::vector<std::vector<uint8_t>> blocks;
  for (size_t fd = 0; fd < fdCount; ++fd) {
    std::vector<uint8_t> subroutine{139, 139, 21};
    for (size_t line = 0; line <= fd; ++line) {
      if (line % 2 == 0) {
        subroutine.insert(subroutine.end(), {149, 139, 5});
      } else {
        subroutine.insert(subroutine.end(), {139, 149, 5});
      }
    }
    subroutine.push_back(11);
    const auto subrIndex = MakeCffIndex({subroutine}, cff2);
    std::vector<uint8_t> block{141, 19};  // Local Subrs INDEX follows this two-byte Private DICT.
    block.insert(block.end(), subrIndex.begin(), subrIndex.end());
    blocks.push_back(std::move(block));
  }
  return blocks;
}

std::vector<uint8_t> MakeCffFontDictIndex(const std::vector<std::vector<uint8_t>>& privateBlocks,
                                          bool cff2, size_t privateOffset) {
  std::vector<std::vector<uint8_t>> dictionaries;
  for (const auto& block : privateBlocks) {
    std::vector<uint8_t> dictionary = EncodeDictInteger(2);
    const auto offset = EncodeDictInteger(privateOffset);
    dictionary.insert(dictionary.end(), offset.begin(), offset.end());
    dictionary.push_back(18);
    dictionaries.push_back(std::move(dictionary));
    privateOffset += block.size();
  }
  return MakeCffIndex(dictionaries, cff2);
}

std::vector<uint8_t> MakeCffWithFdSelect(bool cff2, size_t glyphCount, size_t fdCount,
                                         const std::vector<uint8_t>& fdSelect) {
  EXPECT_GT(glyphCount, 0u);
  EXPECT_GT(fdCount, 1u);
  const std::vector<uint8_t> nameIndex = MakeCffIndex({{'A'}}, false);
  const std::vector<uint8_t> stringIndex =
      MakeCffIndex({{'A', 'd', 'o', 'b', 'e'}, {'I', 'd', 'e', 'n', 't', 'i', 't', 'y'}}, false);
  const std::vector<uint8_t> globalIndex = MakeCffIndex({}, cff2);
  std::vector<uint8_t> program{32, 10};
  if (!cff2) {
    program.push_back(14);
  }
  const std::vector<uint8_t> charStrings =
      MakeCffIndex(std::vector<std::vector<uint8_t>>(glyphCount, program), cff2);
  const auto privateBlocks = MakeCffLocalSubrBlocks(cff2, fdCount);
  size_t privateBytes = 0;
  for (const auto& block : privateBlocks) {
    privateBytes += block.size();
  }
  std::vector<uint8_t> fdArray = MakeCffFontDictIndex(privateBlocks, cff2, 0);
  std::vector<uint8_t> charset{0};
  for (size_t glyph = 1; glyph < glyphCount; ++glyph) {
    charset.push_back(static_cast<uint8_t>(glyph >> 8));
    charset.push_back(static_cast<uint8_t>(glyph));
  }

  std::vector<uint8_t> topDict;
  bool converged = false;
  for (int iteration = 0; iteration < 8; ++iteration) {
    const size_t prefixSize =
        cff2 ? 5 + topDict.size()
             : 4 + nameIndex.size() + MakeCffIndex({topDict}, false).size() + stringIndex.size();
    const size_t charStringsOffset = prefixSize + globalIndex.size();
    const size_t fdArrayOffset = charStringsOffset + charStrings.size();
    const size_t privateOffset = fdArrayOffset + fdArray.size();
    const size_t charsetOffset = privateOffset + privateBytes;
    const size_t fdSelectOffset = charsetOffset + (cff2 ? 0 : charset.size());
    const auto nextFdArray = MakeCffFontDictIndex(privateBlocks, cff2, privateOffset);
    std::vector<uint8_t> nextTop;
    if (!cff2) {
      nextTop = EncodeDictInteger(391);
      const auto ordering = EncodeDictInteger(392);
      nextTop.insert(nextTop.end(), ordering.begin(), ordering.end());
      nextTop.insert(nextTop.end(), {139, 12, 30});  // Adobe-Identity-0 ROS.
      const auto encodedCharsetOffset = EncodeDictInteger(charsetOffset);
      nextTop.insert(nextTop.end(), encodedCharsetOffset.begin(), encodedCharsetOffset.end());
      nextTop.push_back(15);
    }
    const auto encodedCharStringsOffset = EncodeDictInteger(charStringsOffset);
    nextTop.insert(nextTop.end(), encodedCharStringsOffset.begin(), encodedCharStringsOffset.end());
    nextTop.push_back(17);
    const auto encodedFdArrayOffset = EncodeDictInteger(fdArrayOffset);
    nextTop.insert(nextTop.end(), encodedFdArrayOffset.begin(), encodedFdArrayOffset.end());
    nextTop.insert(nextTop.end(), {12, 36});
    const auto encodedFdSelectOffset = EncodeDictInteger(fdSelectOffset);
    nextTop.insert(nextTop.end(), encodedFdSelectOffset.begin(), encodedFdSelectOffset.end());
    nextTop.insert(nextTop.end(), {12, 37});
    if (nextTop == topDict && nextFdArray == fdArray) {
      converged = true;
      break;
    }
    topDict = std::move(nextTop);
    fdArray = nextFdArray;
  }
  EXPECT_TRUE(converged);
  EXPECT_LE(topDict.size(), 255u);

  std::vector<uint8_t> result;
  if (cff2) {
    result = {2, 0, 5, 0, static_cast<uint8_t>(topDict.size())};
    result.insert(result.end(), topDict.begin(), topDict.end());
  } else {
    result = {1, 0, 4, 4};
    result.insert(result.end(), nameIndex.begin(), nameIndex.end());
    const auto topIndex = MakeCffIndex({topDict}, false);
    result.insert(result.end(), topIndex.begin(), topIndex.end());
    result.insert(result.end(), stringIndex.begin(), stringIndex.end());
  }
  result.insert(result.end(), globalIndex.begin(), globalIndex.end());
  result.insert(result.end(), charStrings.begin(), charStrings.end());
  result.insert(result.end(), fdArray.begin(), fdArray.end());
  for (const auto& block : privateBlocks) {
    result.insert(result.end(), block.begin(), block.end());
  }
  if (!cff2) {
    result.insert(result.end(), charset.begin(), charset.end());
  }
  // Keep FDSelect last so truncated cases cannot consume bytes from a following structure.
  result.insert(result.end(), fdSelect.begin(), fdSelect.end());
  return result;
}

std::vector<uint8_t> MakeCff2WithFdSelect(size_t glyphCount, size_t fdCount,
                                          const std::vector<uint8_t>& fdSelect) {
  return MakeCffWithFdSelect(true, glyphCount, fdCount, fdSelect);
}

std::vector<uint8_t> MakeCff1() {
  constexpr size_t kCharStringsOffset = 21;
  return {
      1,   0,   4,  4,              // Header.
      0,   1,   1,  1,   2,   'A',  // Name INDEX.
      0,   1,   1,  1,   3,   EncodeSmallInteger(kCharStringsOffset),
      17,                    // Top DICT INDEX.
      0,   0,                // String INDEX.
      0,   0,                // Global Subr INDEX.
      0,   1,   1,  1,   8,  // CharStrings INDEX.
      139, 139, 21, 149, 139, 5,
      14,  // Move, line, endchar.
  };
}

std::vector<uint8_t> MakeCff2(bool variableCharString = false) {
  constexpr size_t kCharStringsOffset = 14;
  constexpr size_t kFdArrayOffset = 27;
  std::vector<uint8_t> result = {
      2,
      0,
      5,
      0,
      5,  // Header.
      EncodeSmallInteger(kCharStringsOffset),
      17,  // CharStrings.
      EncodeSmallInteger(kFdArrayOffset),
      12,
      36,  // FDArray.
      0,
      0,
      0,
      0,  // Global Subr INDEX.
      0,
      0,
      0,
      1,
      1,
      1,
      7,  // CharStrings INDEX.
      139,
      139,
      21,
      149,
      139,
      5,  // Move and line.
      0,
      0,
      0,
      1,
      1,
      1,
      4,
      139,
      176,
      18,  // FDArray and empty Private.
  };
  if (variableCharString) {
    result[26] = 16;  // Replace rlineto with the unsupported CFF2 blend operator.
  }
  return result;
}

std::vector<uint8_t> MakeCffSfnt(std::string_view tag, std::vector<uint8_t> cff,
                                 size_t glyphCount = 1) {
  std::vector<uint8_t> maxp(6, 0);
  WriteBe16(&maxp, 4, static_cast<uint16_t>(glyphCount));
  return MakeSfnt({{tag, std::move(cff)}, {"maxp", std::move(maxp)}}, 0x4F54544F);
}

std::vector<uint8_t> CompoundGlyph(std::span<const uint16_t> dependencies) {
  std::vector<uint8_t> glyph(10, 0);
  WriteBe16(&glyph, 0, 0xFFFF);
  for (size_t i = 0; i < dependencies.size(); ++i) {
    const size_t offset = glyph.size();
    glyph.resize(offset + 6);
    const uint16_t flags =
        static_cast<uint16_t>(0x0002 | (i + 1 < dependencies.size() ? 0x0020 : 0));
    WriteBe16(&glyph, offset, flags);
    WriteBe16(&glyph, offset + 2, dependencies[i]);
  }
  return glyph;
}

std::vector<uint8_t> SimpleGlyph(size_t pointCount) {
  EXPECT_GT(pointCount, 0u);
  EXPECT_LE(pointCount, 65536u);
  std::vector<uint8_t> glyph(14, 0);
  WriteBe16(&glyph, 0, 1);
  WriteBe16(&glyph, 10, static_cast<uint16_t>(pointCount - 1));

  // All points are on-curve at (0, 0), encoded in bounded repeat runs with no coordinate bytes.
  size_t remaining = pointCount;
  while (remaining != 0) {
    const size_t runLength = std::min(remaining, size_t{256});
    glyph.push_back(runLength == 1 ? 0x31 : 0x39);
    if (runLength != 1) {
      glyph.push_back(static_cast<uint8_t>(runLength - 1));
    }
    remaining -= runLength;
  }
  return glyph;
}

std::vector<uint8_t> MakeTrueType(std::vector<std::vector<uint8_t>> glyphs) {
  std::vector<uint8_t> head(54, 0);
  WriteBe16(&head, 50, 1);
  std::vector<uint8_t> maxp(6, 0);
  WriteBe16(&maxp, 4, static_cast<uint16_t>(glyphs.size()));

  std::vector<uint8_t> loca((glyphs.size() + 1) * 4, 0);
  std::vector<uint8_t> glyf;
  for (size_t i = 0; i < glyphs.size(); ++i) {
    WriteBe32(&loca, i * 4, static_cast<uint32_t>(glyf.size()));
    glyf.insert(glyf.end(), glyphs[i].begin(), glyphs[i].end());
  }
  WriteBe32(&loca, glyphs.size() * 4, static_cast<uint32_t>(glyf.size()));
  return MakeSfnt({{"maxp", std::move(maxp)},
                   {"glyf", std::move(glyf)},
                   {"head", std::move(head)},
                   {"loca", std::move(loca)}});
}

std::vector<uint8_t> MakeDependencyChain(size_t depth) {
  std::vector<std::vector<uint8_t>> glyphs(depth, std::vector<uint8_t>(10, 0));
  for (size_t i = 0; i + 1 < depth; ++i) {
    const uint16_t child = static_cast<uint16_t>(i + 1);
    glyphs[i] = CompoundGlyph({&child, 1});
  }
  return MakeTrueType(std::move(glyphs));
}

std::vector<uint8_t> MakeSharedTail(bool appendTooDeepRoot) {
  const size_t tailDepth = kMaximumCompoundGlyphDepth - 1;
  std::vector<std::vector<uint8_t>> glyphs(tailDepth, std::vector<uint8_t>(10, 0));
  for (size_t i = 0; i + 1 < tailDepth; ++i) {
    const uint16_t child = static_cast<uint16_t>(i + 1);
    glyphs[i] = CompoundGlyph({&child, 1});
  }

  const uint16_t tail = 0;
  glyphs.push_back(CompoundGlyph({&tail, 1}));
  glyphs.push_back(CompoundGlyph({&tail, 1}));
  if (appendTooDeepRoot) {
    const uint16_t completedDepth32Root = static_cast<uint16_t>(tailDepth);
    glyphs.push_back(CompoundGlyph({&completedDepth32Root, 1}));
  }
  return MakeTrueType(std::move(glyphs));
}

uint64_t RepeatedComponentWork(size_t componentCount, size_t childPoints) {
  const uint64_t childVertices = childPoints + 2;
  const uint64_t childWork = childVertices + 4 * childPoints;
  const uint64_t components = componentCount;
  return 1 + components * (childWork + childVertices + 1) +
         childVertices * components * (components + 1) / 2;
}

TEST(SfntUtils, TableChecksumSumsBigEndianWordsWithZeroPadding) {
  const std::vector<uint8_t> table = {0x00, 0x01, 0x02, 0x03, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x01};
  // 0x00010203 + 0xFFFFFFFF + 0x80010000, modulo 2^32.
  constexpr uint32_t kExpected = 0x80020202u;
  EXPECT_EQ(SfntTableChecksum(table), kExpected);
  EXPECT_EQ(SfntTableChecksum({}), 0u);
  EXPECT_EQ(SfntTableChecksum(std::span<const uint8_t>(table).first(3)), 0x00010200u);

  for (const size_t split : {size_t{0}, size_t{4}, size_t{8}}) {
    SCOPED_TRACE(split);
    const std::span<const uint8_t> bytes(table);
    EXPECT_EQ(SfntTableChecksum(bytes.subspan(split), SfntTableChecksum(bytes.first(split))),
              kExpected)
        << "chunk sums must compose when every chunk but the last is whole words";
  }

  std::vector<uint8_t> large((size_t{1} << 20) + 6);
  for (size_t i = 0; i < large.size(); ++i) {
    large[i] = static_cast<uint8_t>(i * 7u + 3u);
  }
  const std::span<const uint8_t> largeBytes(large);
  const size_t megabyte = size_t{1} << 20;
  EXPECT_EQ(SfntTableChecksum(largeBytes.subspan(megabyte),
                              SfntTableChecksum(largeBytes.first(megabyte))),
            SfntTableChecksum(largeBytes))
      << "a megabyte chunk boundary must compose like any other whole-word split";
}

TEST(SfntUtils, SortsDirectoryForBoundedLookup) {
  const std::vector<uint8_t> data = MakeSfnt({{"name", {1}}, {"head", {2, 3}}});
  auto font = SfntFont::Validate(data);
  ASSERT_TRUE(font.has_value());
  EXPECT_EQ(font->numTables(), 2u);
  EXPECT_THAT(font->findTable(data, "head"),
              testing::Optional(testing::ElementsAre(uint8_t{2}, uint8_t{3})));
  EXPECT_EQ(font->findTable(data, "cmap"), std::nullopt);
}

TEST(SfntUtils, RetainsPerGlyphComplexityIndependentOfSourceBytes) {
  std::vector<uint8_t> data = MakeTrueType({SimpleGlyph(3)});
  auto font = SfntFont::Validate(data);
  ASSERT_TRUE(font.has_value());
  data.clear();

  const auto complexity = font->glyphOutlineComplexity(0);
  ASSERT_TRUE(complexity.has_value());
  EXPECT_EQ(complexity->maximumVertices, 5u);
  EXPECT_EQ(complexity->work, 17u);
  EXPECT_FALSE(font->glyphOutlineComplexity(1).has_value());
}

TEST(SfntUtils, RejectsTableCountAboveExplicitCap) {
  std::vector<uint8_t> data(12 + (kMaximumSfntTables + 1) * 16, 0);
  WriteBe32(&data, 0, 0x00010000);
  WriteBe16(&data, 4, static_cast<uint16_t>(kMaximumSfntTables + 1));
  EXPECT_FALSE(SfntFont::Validate(data).has_value());
}

TEST(SfntUtils, RejectsDuplicateAndOutOfBoundsTables) {
  EXPECT_FALSE(SfntFont::Validate(MakeSfnt({{"name", {}}, {"name", {}}})).has_value());

  std::vector<uint8_t> outOfBounds = MakeSfnt({{"name", {1}}});
  WriteBe32(&outOfBounds, 20, 0xFFFFFFF0);
  WriteBe32(&outOfBounds, 24, 0x40);
  EXPECT_FALSE(SfntFont::Validate(outOfBounds).has_value());
}

TEST(SfntUtils, ReportsTablesThatOverlapTheDirectory) {
  constexpr size_t kSecondOffsetField = 12 + 16 + 8;
  constexpr size_t kDirectoryEnd = 12 + 2 * 16;
  std::vector<uint8_t> data = MakeSfnt({{"head", {1, 2, 3, 4}}, {"name", {5}}});
  const auto followsDirectory = [&](size_t offset, uint32_t length) {
    WriteBe32(&data, kSecondOffsetField, static_cast<uint32_t>(offset));
    WriteBe32(&data, kSecondOffsetField + 4, length);
    const auto font = SfntFont::Validate(data);
    return font && font->tablesFollowDirectory();
  };
  EXPECT_THAT(followsDirectory(kDirectoryEnd, 1), testing::IsTrue());
  EXPECT_THAT(followsDirectory(kDirectoryEnd - 1, 1), testing::IsFalse());
  EXPECT_THAT(followsDirectory(0, 1), testing::IsFalse());
  EXPECT_THAT(followsDirectory(0, 0), testing::IsTrue()) << "An empty table has no data";
}

TEST(SfntUtils, RejectsSelfAndTwoNodeCompoundCycles) {
  const uint16_t self = 0;
  EXPECT_FALSE(SfntFont::Validate(MakeTrueType({CompoundGlyph({&self, 1})})).has_value());

  const uint16_t one = 1;
  const uint16_t zero = 0;
  EXPECT_FALSE(
      SfntFont::Validate(MakeTrueType({CompoundGlyph({&one, 1}), CompoundGlyph({&zero, 1})}))
          .has_value());
}

TEST(SfntUtils, AcceptsDepth32AndRejectsDepth33) {
  EXPECT_TRUE(SfntFont::Validate(MakeDependencyChain(kMaximumCompoundGlyphDepth)).has_value());
  EXPECT_FALSE(SfntFont::Validate(MakeDependencyChain(kMaximumCompoundGlyphDepth + 1)).has_value());
}

TEST(SfntUtils, IncludesCompletedSharedTailInMemoizedDepth) {
  EXPECT_TRUE(SfntFont::Validate(MakeSharedTail(false)).has_value());
  EXPECT_FALSE(SfntFont::Validate(MakeSharedTail(true)).has_value());
}

TEST(SfntUtils, RejectsComponentRecordWorkAboveCap) {
  std::vector<uint16_t> dependencies(kMaximumCompoundComponentRecords, 1);
  EXPECT_TRUE(
      SfntFont::Validate(MakeTrueType({CompoundGlyph(dependencies), std::vector<uint8_t>(10, 0)}))
          .has_value());

  dependencies.push_back(1);
  EXPECT_FALSE(
      SfntFont::Validate(MakeTrueType({CompoundGlyph(dependencies), std::vector<uint8_t>(10, 0)}))
          .has_value());
}

TEST(SfntUtils, CapsRepeatedMultipointDecodeAndPrefixCopyWork) {
  constexpr size_t kChildPoints = 64;
  size_t acceptedComponents = 0;
  while (acceptedComponents < kMaximumCompoundComponentRecords &&
         RepeatedComponentWork(acceptedComponents + 1, kChildPoints) <= kMaximumGlyphOutlineWork) {
    ++acceptedComponents;
  }
  ASSERT_GT(acceptedComponents, 0u);
  ASSERT_LT(acceptedComponents, kMaximumCompoundComponentRecords);

  std::vector<uint16_t> dependencies(acceptedComponents, 1);
  EXPECT_TRUE(
      SfntFont::Validate(MakeTrueType({CompoundGlyph(dependencies), SimpleGlyph(kChildPoints)}))
          .has_value());

  dependencies.push_back(1);
  EXPECT_FALSE(
      SfntFont::Validate(MakeTrueType({CompoundGlyph(dependencies), SimpleGlyph(kChildPoints)}))
          .has_value());
}

TEST(SfntUtils, CapsNestedSharedOutlineExpansion) {
  constexpr size_t kLeafPoints = 64;
  std::vector<std::vector<uint8_t>> glyphs;
  glyphs.push_back(SimpleGlyph(kLeafPoints));

  uint64_t vertices = kLeafPoints + 2;
  uint64_t work = vertices + 4 * kLeafPoints;
  while (glyphs.size() < kMaximumCompoundGlyphDepth) {
    const uint64_t nextVertices = vertices * 2;
    const uint64_t nextWork = 2 * work + 5 * vertices + 3;
    if (nextVertices > kMaximumExpandedGlyphVertices || nextWork > kMaximumGlyphOutlineWork) {
      break;
    }
    const uint16_t sharedChild = static_cast<uint16_t>(glyphs.size() - 1);
    const std::array<uint16_t, 2> dependencies{sharedChild, sharedChild};
    glyphs.push_back(CompoundGlyph(dependencies));
    vertices = nextVertices;
    work = nextWork;
  }
  ASSERT_GT(glyphs.size(), 1u);
  EXPECT_TRUE(SfntFont::Validate(MakeTrueType(glyphs)).has_value());

  const uint16_t sharedChild = static_cast<uint16_t>(glyphs.size() - 1);
  const std::array<uint16_t, 2> dependencies{sharedChild, sharedChild};
  glyphs.push_back(CompoundGlyph(dependencies));
  EXPECT_FALSE(SfntFont::Validate(MakeTrueType(std::move(glyphs))).has_value());
}

TEST(SfntUtils, RejectsMalformedCompoundRecords) {
  std::vector<uint8_t> truncated(12, 0);
  WriteBe16(&truncated, 0, 0xFFFF);
  EXPECT_FALSE(SfntFont::Validate(MakeTrueType({truncated})).has_value());

  const uint16_t child = 1;
  std::vector<uint8_t> pointMatching = CompoundGlyph({&child, 1});
  WriteBe16(&pointMatching, 10, 0);
  EXPECT_FALSE(
      SfntFont::Validate(MakeTrueType({pointMatching, std::vector<uint8_t>(10, 0)})).has_value());

  std::vector<uint8_t> conflictingTransforms = CompoundGlyph({&child, 1});
  WriteBe16(&conflictingTransforms, 10, 0x0002 | 0x0008 | 0x0040);
  EXPECT_FALSE(
      SfntFont::Validate(MakeTrueType({conflictingTransforms, std::vector<uint8_t>(10, 0)}))
          .has_value());

  const uint16_t outOfRange = 2;
  EXPECT_FALSE(SfntFont::Validate(
                   MakeTrueType({CompoundGlyph({&outOfRange, 1}), std::vector<uint8_t>(10, 0)}))
                   .has_value());

  std::vector<uint8_t> reservedFlag = CompoundGlyph({&child, 1});
  WriteBe16(&reservedFlag, 10, 0x0002 | 0x0010);
  EXPECT_FALSE(
      SfntFont::Validate(MakeTrueType({reservedFlag, std::vector<uint8_t>(10, 0)})).has_value());
}

TEST(SfntUtils, RejectsNonMonotonicLoca) {
  std::vector<uint8_t> reversedLoca = MakeTrueType({std::vector<uint8_t>(10, 0)});
  auto indexed = SfntFont::Validate(reversedLoca);
  ASSERT_TRUE(indexed.has_value());
  const auto loca = indexed->findTable(reversedLoca, "loca");
  ASSERT_TRUE(loca.has_value());
  const size_t locaOffset = static_cast<size_t>(loca->data() - reversedLoca.data());
  WriteBe32(&reversedLoca, locaOffset, 12);
  WriteBe32(&reversedLoca, locaOffset + 4, 10);
  EXPECT_FALSE(SfntFont::Validate(reversedLoca).has_value());
}

TEST(SfntUtils, RejectsMalformedSimpleGlyphRecords) {
  std::vector<uint8_t> missingPointFlags(14, 0);
  WriteBe16(&missingPointFlags, 0, 1);
  WriteBe16(&missingPointFlags, 10, 0);
  WriteBe16(&missingPointFlags, 12, 0);
  EXPECT_FALSE(SfntFont::Validate(MakeTrueType({missingPointFlags})).has_value());
}

TEST(SfntUtils, CffUsesBoundedDirectoryWithoutTrueTypeDependencyIndex) {
  const std::vector<uint8_t> data = MakeSfnt({{"CFF ", {0}}});
  auto font = SfntFont::Validate(data);
  ASSERT_TRUE(font.has_value());
  EXPECT_EQ(font->numGlyphs(), 0u);
  EXPECT_EQ(font->retainedBytes(), sizeof(SfntFont::TableRecord));
}

TEST(SfntUtils, RetainsCff1PerGlyphComplexity) {
  const std::vector<uint8_t> data = MakeCffSfnt("CFF ", MakeCff1());
  const auto font = SfntFont::Validate(data);
  ASSERT_TRUE(font.has_value());

  const auto complexity = font->glyphOutlineComplexity(0);
  ASSERT_TRUE(complexity.has_value());
  EXPECT_EQ(complexity->maximumVertices, 3u);
  EXPECT_GT(complexity->work, 0u);
}

TEST(SfntUtils, RetainsNonVariableCff2ComplexityAndFailsClosedForBlend) {
  const std::vector<uint8_t> staticData = MakeCffSfnt("CFF2", MakeCff2());
  const auto staticFont = SfntFont::Validate(staticData);
  ASSERT_TRUE(staticFont.has_value());
  EXPECT_TRUE(staticFont->glyphOutlineComplexity(0).has_value());

  const std::vector<uint8_t> variableData = MakeCffSfnt("CFF2", MakeCff2(true));
  const auto variableFont = SfntFont::Validate(variableData);
  ASSERT_TRUE(variableFont.has_value());
  EXPECT_FALSE(variableFont->glyphOutlineComplexity(0).has_value());
}

TEST(SfntUtils, Cff2GlobalSubroutineReturnCompletesTheCaller) {
  const std::vector<uint8_t> cff =
      MakeCff2WithCharString({32, 29}, {{139, 139, 21, 149, 139, 5, 11}});
  const CffOutlineValidationResult result = ValidateCffOutlineComplexities(cff, true, 1);

  ASSERT_EQ(result.status, CffOutlineValidationStatus::Complete);
  ASSERT_EQ(result.glyphs.size(), 1u);
  EXPECT_EQ(result.glyphs.front().maximumVertices, 3u);
}

TEST(SfntUtils, CffLocalSubroutineEndcharTerminatesEveryCallFrame) {
  const std::vector<uint8_t> cff = MakeCff1WithSubrs({32, 10}, {{139, 139, 21, 149, 139, 5, 14}});
  const CffOutlineValidationResult result = ValidateCffOutlineComplexities(cff, false, 1);

  ASSERT_EQ(result.status, CffOutlineValidationStatus::Complete);
  ASSERT_EQ(result.glyphs.size(), 1u);
  EXPECT_EQ(result.glyphs.front().maximumVertices, 3u);
}

TEST(SfntUtils, CffReportsActualWorkAndStopsAtCallerBudget) {
  const std::vector<uint8_t> cff = MakeCff1();
  const CffOutlineValidationResult complete = ValidateCffOutlineComplexities(cff, false, 1);
  ASSERT_EQ(complete.status, CffOutlineValidationStatus::Complete);
  EXPECT_GT(complete.work, 1u);

  const CffOutlineValidationResult limited = ValidateCffOutlineComplexities(cff, false, 1, 1);
  EXPECT_EQ(limited.status, CffOutlineValidationStatus::WorkLimitExceeded);
  EXPECT_EQ(limited.work, 1u);
  EXPECT_THAT(limited.glyphs, testing::IsEmpty());
}

TEST(SfntUtils, Cff1AcceptsWellFormedRealValuedTopDictMetadata) {
  struct Case {
    std::string_view name;
    std::vector<uint8_t> bcd;
  };
  const std::vector<Case> cases{
      {"fraction", {0x1A, 0x2F}},                       // 1.2
      {"negative exponent", {0xE2, 0xA5, 0xC3, 0xFF}},  // -2.5E-3
      {"positive exponent", {0x1B, 0x2F}},              // 1E+2
      {"leading decimal", {0xA5, 0xFF}},                // .5
      {"zero before decimal", {0x0A, 0x1F}},            // 0.1
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const CffOutlineValidationResult result =
        ValidateCffOutlineComplexities(MakeCff1WithRealUnderlinePosition(testCase.bcd), false, 1);
    EXPECT_EQ(result.status, CffOutlineValidationStatus::Complete);
    EXPECT_EQ(result.glyphs.size(), 1u);
  }
}

TEST(SfntUtils, Cff1RejectsMalformedRealValuedTopDictMetadata) {
  struct Case {
    std::string_view name;
    std::vector<uint8_t> bcd;
  };
  const std::vector<Case> cases{
      {"repeated decimal point", {0x1A, 0xAF}},  {"sign after digit", {0x1E, 0xFF}},
      {"exponent without digits", {0x1B, 0xFF}}, {"reserved nibble", {0x1D, 0xFF}},
      {"malformed terminator", {0xF0}},          {"nonfinite exponent", {0x1B, 0x99, 0x99, 0xFF}},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const CffOutlineValidationResult result =
        ValidateCffOutlineComplexities(MakeCff1WithRealUnderlinePosition(testCase.bcd), false, 1);
    EXPECT_EQ(result.status, CffOutlineValidationStatus::Invalid);
    EXPECT_THAT(result.glyphs, testing::IsEmpty());
  }
}

TEST(SfntUtils, Cff1LegacyEndcharCompositeAggregatesRenderableComponents) {
  const std::vector<uint8_t> base{139, 139, 21, 149, 139, 5, 14};
  const std::vector<uint8_t> accent{139, 139, 21, 139, 149, 5, 14};
  const std::vector<uint8_t> cff =
      MakeCff1WithCharset({{14}, base, accent, {139, 139, 204, 247, 86, 14}}, {0, 34, 125, 150});
  const CffOutlineValidationResult result = ValidateCffOutlineComplexities(cff, false, 4);

  ASSERT_EQ(result.status, CffOutlineValidationStatus::Complete);
  ASSERT_EQ(result.glyphs.size(), 4u);
  EXPECT_EQ(result.glyphs[3].maximumVertices,
            result.glyphs[1].maximumVertices + result.glyphs[2].maximumVertices);
  EXPECT_GT(result.glyphs[3].work, result.glyphs[1].work + result.glyphs[2].work);

  const auto font = SfntFont::Validate(MakeCffSfnt("CFF ", cff, 4));
  ASSERT_TRUE(font.has_value());
  EXPECT_EQ(font->numGlyphs(), 4u);
  EXPECT_TRUE(font->glyphOutlineComplexity(3).has_value());
}

TEST(SfntUtils, CffCharsetFormatsResolveTheNamedCompositeComponents) {
  struct Case {
    const char* name;
    std::vector<uint8_t> charset;
  };
  const std::vector<Case> cases{
      {"format 0", {0, 0, 34, 0, 35, 0, 150}},
      {"format 1 contiguous", {1, 0, 34, 2}},
      // Keep A and B in separate ranges so resolving the composite observes the second range.
      {"format 1 separate ranges", {1, 0, 34, 0, 0, 35, 0, 0, 150, 0}},
      {"format 2 contiguous", {2, 0, 34, 0, 2}},
      {"format 2 separate ranges", {2, 0, 34, 0, 0, 0, 35, 0, 0, 0, 150, 0, 0}},
  };
  const std::vector<std::vector<uint8_t>> programs{
      {14},
      {139, 139, 21, 149, 139, 5, 14},
      {139, 139, 21, 139, 149, 5, 14},
      {139, 139, 204, 205, 14},  // Legacy composite of StandardEncoding A and B (SIDs 34 and 35).
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const auto bytes = MakeCff1WithCharsetData(programs, testCase.charset);
    const auto result = ValidateCffOutlineComplexities(bytes, false, programs.size());
    ASSERT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Complete));
    EXPECT_THAT(
        result.glyphs,
        testing::ElementsAre(testing::Field(&CffGlyphOutlineComplexity::maximumVertices, 0u),
                             testing::Field(&CffGlyphOutlineComplexity::maximumVertices, 3u),
                             testing::Field(&CffGlyphOutlineComplexity::maximumVertices, 3u),
                             testing::Field(&CffGlyphOutlineComplexity::maximumVertices, 6u)));
    const auto font = SfntFont::Validate(MakeCffSfnt("CFF ", bytes, 4));
    ASSERT_THAT(font.has_value(), testing::IsTrue());
    ASSERT_THAT(font->glyphOutlineComplexity(3).has_value(), testing::IsTrue());
    EXPECT_THAT(font->glyphOutlineComplexity(3)->maximumVertices, testing::Eq(6u));
  }
}

TEST(SfntUtils, CffCharsetRejectsTruncatedAndOverflowingRangesWithoutPartialGlyphs) {
  struct Case {
    const char* name;
    std::vector<uint8_t> charset;
  };
  const std::vector<Case> cases{
      {"missing format", {}},
      {"unsupported format", {3}},
      {"truncated format 0", {0, 0, 34, 0}},
      {"truncated format 1", {1, 0}},
      {"truncated format 2", {2, 0, 34, 0}},
      {"format 1 exceeds glyph count", {1, 0, 34, 2}},
      {"format 2 exceeds glyph count", {2, 0, 34, 0, 2}},
      {"format 1 SID overflow", {1, 255, 255, 1}},
      {"format 2 SID overflow", {2, 255, 255, 0, 1}},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const auto result = ValidateCffOutlineComplexities(
        MakeCff1WithCharsetData({{14}, {14}, {14}}, testCase.charset), false, 3);
    EXPECT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Invalid));
    EXPECT_THAT(result.glyphs, testing::IsEmpty());
  }
}

TEST(SfntUtils, CffPredefinedCharsetsAcceptTheirLastGlyphAndRejectTheNext) {
  struct Case {
    const char* name;
    size_t selector;
    size_t glyphCount;
  };
  const std::array cases{Case{"ISOAdobe", 0, 229}, Case{"Expert", 1, 166},
                         Case{"ExpertSubset", 2, 87}};
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const auto exact = ValidateCffOutlineComplexities(
        MakeCff1WithCharsetData(std::vector<std::vector<uint8_t>>(testCase.glyphCount, {14}), {},
                                {}, testCase.selector),
        false, testCase.glyphCount);
    ASSERT_THAT(exact.status, testing::Eq(CffOutlineValidationStatus::Complete));
    EXPECT_THAT(exact.glyphs, testing::SizeIs(testCase.glyphCount));
    EXPECT_THAT(exact.glyphs,
                testing::Each(testing::Field(&CffGlyphOutlineComplexity::maximumVertices, 0u)));
    const size_t extraGlyph = testCase.glyphCount + 1;
    const auto excessive = ValidateCffOutlineComplexities(
        MakeCff1WithCharsetData(std::vector<std::vector<uint8_t>>(extraGlyph, {14}), {}, {},
                                testCase.selector),
        false, extraGlyph);
    EXPECT_THAT(excessive.status, testing::Eq(CffOutlineValidationStatus::Invalid));
    EXPECT_THAT(excessive.glyphs, testing::IsEmpty());
  }
}

TEST(SfntUtils, Cff1SeacRejectsMissingComponentsAndCycles) {
  const std::vector<uint8_t> missing =
      MakeCff1WithCharset({{14}, {14}, {14}, {139, 139, 204, 247, 86, 14}}, {0, 34, 126, 150});
  EXPECT_EQ(ValidateCffOutlineComplexities(missing, false, 4).status,
            CffOutlineValidationStatus::Invalid);

  const std::vector<uint8_t> cycle = MakeCff1WithCharset({{14}, {139, 139, 204, 139, 14}}, {0, 34});
  EXPECT_EQ(ValidateCffOutlineComplexities(cycle, false, 2).status,
            CffOutlineValidationStatus::Invalid);
}

TEST(SfntUtils, Cff1SeacEnforcesComponentDepthPointAndWorkCaps) {
  const std::vector<uint8_t> leaf{139, 139, 21, 149, 139, 5, 14};
  const CffOutlineValidationResult maximumDepth =
      ValidateCffOutlineComplexities(MakeCff1SeacChain(10, leaf), false, 12);
  ASSERT_EQ(maximumDepth.status, CffOutlineValidationStatus::Complete);
  const CffOutlineValidationResult excessiveDepth =
      ValidateCffOutlineComplexities(MakeCff1SeacChain(11, leaf), false, 13);
  EXPECT_EQ(excessiveDepth.status, CffOutlineValidationStatus::Invalid);
  EXPECT_EQ(excessiveDepth.componentResolutionWork, maximumDepth.componentResolutionWork);

  std::vector<uint8_t> pointLeaf{139, 139, 21};
  for (size_t batch = 0; batch < 100; ++batch) {
    pointLeaf.insert(pointLeaf.end(), 48, 139);
    pointLeaf.push_back(6);
  }
  pointLeaf.push_back(14);
  EXPECT_EQ(
      ValidateCffOutlineComplexities(MakeCff1SeacChain(8, std::move(pointLeaf)), false, 10).status,
      CffOutlineValidationStatus::Invalid);

  std::vector<uint8_t> expensiveSubr;
  for (size_t operation = 0; operation < 5000; ++operation) {
    expensiveSubr.insert(expensiveSubr.end(), {139, 12, 18});
  }
  expensiveSubr.push_back(11);
  std::vector<uint8_t> workLeaf{139, 139, 21};
  for (size_t call = 0; call < 400; ++call) {
    workLeaf.insert(workLeaf.end(), {32, 10});
  }
  workLeaf.push_back(14);
  EXPECT_EQ(ValidateCffOutlineComplexities(
                MakeCff1SeacChain(2, std::move(workLeaf), {std::move(expensiveSubr)}), false, 4)
                .status,
            CffOutlineValidationStatus::Invalid);
}

TEST(SfntUtils, CffSubroutinesShareOperandsAndHintState) {
  const std::vector<uint8_t> cff =
      MakeCff1WithSubrs({32, 10, 19, 0x80, 33, 10, 21, 149, 139, 5, 14}, {
                                                                             {139, 149, 1, 11},
                                                                             {139, 139, 11},
                                                                         });
  const CffOutlineValidationResult result = ValidateCffOutlineComplexities(cff, false, 1);

  ASSERT_EQ(result.status, CffOutlineValidationStatus::Complete);
  ASSERT_EQ(result.glyphs.size(), 1u);
  EXPECT_EQ(result.glyphs.front().maximumVertices, 3u);
}

TEST(SfntUtils, CffRejectsTruncatedHintMasksAndRecursiveSubroutines) {
  const std::vector<uint8_t> truncatedMask = MakeCff1WithSubrs({32, 10, 19}, {{139, 149, 1, 11}});
  EXPECT_EQ(ValidateCffOutlineComplexities(truncatedMask, false, 1).status,
            CffOutlineValidationStatus::Invalid);

  const std::vector<uint8_t> recursive = MakeCff1WithSubrs({32, 10}, {{32, 10, 11}});
  EXPECT_EQ(ValidateCffOutlineComplexities(recursive, false, 1).status,
            CffOutlineValidationStatus::Invalid);
}

TEST(SfntUtils, CffAcceptsTenSubroutineFramesAndRejectsEleven) {
  const auto makeDepth = [](size_t depth) {
    std::vector<std::vector<uint8_t>> subrs(depth);
    for (size_t index = 0; index + 1 < depth; ++index) {
      subrs[index] = {static_cast<uint8_t>(33 + index), 10};
    }
    subrs.back() = {139, 139, 21, 149, 139, 5, 14};
    return MakeCff1WithSubrs({32, 10}, std::move(subrs));
  };

  EXPECT_EQ(ValidateCffOutlineComplexities(makeDepth(10), false, 1).status,
            CffOutlineValidationStatus::Complete);
  EXPECT_EQ(ValidateCffOutlineComplexities(makeDepth(11), false, 1).status,
            CffOutlineValidationStatus::Invalid);
}

TEST(SfntUtils, CffEnforcesVersionSpecificOperandStackCaps) {
  const auto makeLines = [](size_t operands, bool cff2) {
    std::vector<uint8_t> charString{139, 139, 21};
    charString.insert(charString.end(), operands, 139);
    charString.push_back(6);
    if (!cff2) {
      charString.push_back(14);
    }
    return charString;
  };

  EXPECT_EQ(
      ValidateCffOutlineComplexities(MakeCff1WithSubrs(makeLines(48, false), {}), false, 1).status,
      CffOutlineValidationStatus::Complete);
  EXPECT_EQ(
      ValidateCffOutlineComplexities(MakeCff1WithSubrs(makeLines(49, false), {}), false, 1).status,
      CffOutlineValidationStatus::Invalid);
  EXPECT_EQ(
      ValidateCffOutlineComplexities(MakeCff2WithCharString(makeLines(513, true)), true, 1).status,
      CffOutlineValidationStatus::Complete);
  EXPECT_EQ(
      ValidateCffOutlineComplexities(MakeCff2WithCharString(makeLines(514, true)), true, 1).status,
      CffOutlineValidationStatus::Invalid);
}

TEST(SfntUtils, CffEnforcesExpandedPointAndExecutionWorkCaps) {
  std::vector<uint8_t> lineSubr(48, 139);
  lineSubr.push_back(6);
  lineSubr.push_back(11);
  const size_t acceptedCalls = (kMaximumExpandedGlyphVertices - 2) / 48;
  const auto repeatedCalls = [](size_t count) {
    std::vector<uint8_t> charString{139, 139, 21};
    for (size_t call = 0; call < count; ++call) {
      charString.push_back(32);
      charString.push_back(10);
    }
    charString.push_back(14);
    return charString;
  };
  EXPECT_EQ(ValidateCffOutlineComplexities(
                MakeCff1WithSubrs(repeatedCalls(acceptedCalls), {lineSubr}), false, 1)
                .status,
            CffOutlineValidationStatus::Complete);
  EXPECT_EQ(ValidateCffOutlineComplexities(
                MakeCff1WithSubrs(repeatedCalls(acceptedCalls + 1), {lineSubr}), false, 1)
                .status,
            CffOutlineValidationStatus::Invalid);

  std::vector<uint8_t> expensiveSubr;
  expensiveSubr.reserve(65535);
  for (size_t operation = 0; operation < 21844; ++operation) {
    expensiveSubr.insert(expensiveSubr.end(), {139, 12, 18});
  }
  expensiveSubr.push_back(11);
  EXPECT_EQ(ValidateCffOutlineComplexities(MakeCff1WithSubrs(repeatedCalls(256), {expensiveSubr}),
                                           false, 1)
                .status,
            CffOutlineValidationStatus::Complete);
  EXPECT_EQ(ValidateCffOutlineComplexities(
                MakeCff1WithSubrs(repeatedCalls(257), {std::move(expensiveSubr)}), false, 1)
                .status,
            CffOutlineValidationStatus::Invalid);
}

TEST(SfntUtils, CffCharStringCountMustMatchMaxp) {
  std::vector<uint8_t> maxp(6, 0);
  WriteBe16(&maxp, 4, 2);
  const std::vector<uint8_t> data =
      MakeSfnt({{"CFF ", MakeCff1()}, {"maxp", std::move(maxp)}}, 0x4F54544F);
  const auto font = SfntFont::Validate(data);

  ASSERT_TRUE(font.has_value());
  EXPECT_EQ(font->numGlyphs(), 0u);
  EXPECT_FALSE(font->glyphOutlineComplexity(0).has_value());
}

TEST(SfntUtils, VariableCff2AndCompetingOutlineTablesFailClosed) {
  std::vector<uint8_t> maxp(6, 0);
  WriteBe16(&maxp, 4, 1);
  const std::vector<uint8_t> variableCff2 =
      MakeSfnt({{"CFF2", MakeCff2()}, {"fvar", {}}, {"maxp", maxp}}, 0x4F54544F);
  const auto variableFont = SfntFont::Validate(variableCff2);
  ASSERT_TRUE(variableFont.has_value());
  EXPECT_FALSE(variableFont->glyphOutlineComplexity(0).has_value());

  std::vector<uint8_t> head(54, 0);
  WriteBe16(&head, 50, 1);
  const std::vector<uint8_t> competing = MakeSfnt({{"CFF ", MakeCff1()},
                                                   {"glyf", {}},
                                                   {"head", std::move(head)},
                                                   {"loca", std::vector<uint8_t>(8, 0)},
                                                   {"maxp", std::move(maxp)}},
                                                  0x4F54544F);
  const auto competingFont = SfntFont::Validate(competing);
  ASSERT_TRUE(competingFont.has_value());
  EXPECT_FALSE(competingFont->glyphOutlineComplexity(0).has_value());
}

TEST(SfntUtils, ReportsExactRetainedIndexBytes) {
  const std::vector<uint8_t> data = MakeTrueType({std::vector<uint8_t>(10, 0), {}});
  auto font = SfntFont::Validate(data);
  ASSERT_TRUE(font.has_value());
  EXPECT_EQ(font->retainedBytes(), 4 * sizeof(SfntFont::TableRecord) + 3 * sizeof(uint32_t) +
                                       2 * sizeof(SfntFont::GlyphOutlineComplexity));
}

}  // namespace
/// Route an expression's 0/1 result to local subroutines with distinct outline costs.
std::vector<uint8_t> CffExpressionGlyph(std::vector<uint8_t> expression) {
  // -107 add callsubr endchar: Type2's local-subroutine bias is107 for this tiny INDEX.
  expression.insert(expression.end(), {32, 12, 10, 10, 14});
  return MakeCff1WithSubrs(std::move(expression), {
                                                      {139, 139, 21, 149, 139, 5, 11},
                                                      {139, 139, 21, 149, 139, 149, 139, 5, 11},
                                                  });
}

TEST(SfntUtils, CffArithmeticSelectsTheProvenSubroutineCost) {
  struct Case {
    const char* name;
    std::vector<uint8_t> expression;
    uint32_t selected;
  };
  const std::vector<Case> cases{
      {"add", {141, 138, 12, 10}, 1},     {"subtract", {142, 141, 12, 11}, 1},
      {"divide", {143, 143, 12, 12}, 1},  {"multiply", {140, 140, 12, 24}, 1},
      {"and-true", {141, 142, 12, 3}, 1}, {"and-false", {139, 142, 12, 3}, 0},
      {"or-true", {139, 140, 12, 4}, 1},  {"or-false", {139, 139, 12, 4}, 0},
      {"equal", {142, 142, 12, 15}, 1},   {"unequal", {142, 141, 12, 15}, 0},
      {"not-zero", {139, 12, 5}, 1},      {"not-nonzero", {142, 12, 5}, 0},
      {"abs", {138, 12, 9}, 1},           {"negate", {138, 12, 14}, 1},
      {"sqrt", {140, 12, 26}, 1},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.name);
    const auto result =
        ValidateCffOutlineComplexities(CffExpressionGlyph(item.expression), false, 1);
    ASSERT_EQ(result.status, CffOutlineValidationStatus::Complete);
    ASSERT_EQ(result.glyphs.size(), 1u);
    EXPECT_EQ(result.glyphs.front().maximumVertices, 3u + item.selected);
    EXPECT_GT(result.glyphs.front().work, 0u);
  }
}

TEST(SfntUtils, CffStackAndTransientOperationsPreserveSubroutineSelection) {
  struct Case {
    const char* name;
    std::vector<uint8_t> expression;
    uint32_t selected;
  };
  const std::vector<Case> cases{
      {"put-get-last-slot", {140, 170, 12, 20, 170, 12, 21}, 1},
      {"dup-subtract", {140, 12, 27, 12, 11}, 0},
      {"exchange-subtract", {139, 140, 12, 28, 12, 11}, 1},
      {"index-copy-top", {140, 139, 12, 29, 12, 11}, 0},
      {"drop", {140, 142, 12, 18}, 1},
      {"roll-forward", {139, 140, 141, 140, 12, 30, 12, 11}, 1},
      {"roll-backward", {139, 140, 141, 138, 12, 30, 12, 11}, 1},
      {"roll-zero-count", {140, 139, 140, 12, 30}, 1},
      {"ifelse-first", {140, 139, 141, 142, 12, 22}, 1},
      {"ifelse-second", {140, 139, 142, 141, 12, 22}, 0},
      {"ifelse-equal", {140, 139, 142, 142, 12, 22}, 1},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.name);
    const auto table = CffExpressionGlyph(item.expression);
    const auto result = ValidateCffOutlineComplexities(table, false, 1);
    ASSERT_EQ(result.status, CffOutlineValidationStatus::Complete);
    ASSERT_EQ(result.glyphs.size(), 1u);
    EXPECT_EQ(result.glyphs.front().maximumVertices, 3u + item.selected);
    // Exercise each operation under the caller's exact measured work limit too.
    EXPECT_EQ(ValidateCffOutlineComplexities(table, false, 1, result.work).status,
              CffOutlineValidationStatus::Complete);
    EXPECT_EQ(ValidateCffOutlineComplexities(table, false, 1, result.work - 1).status,
              CffOutlineValidationStatus::WorkLimitExceeded);
  }
}

TEST(SfntUtils, CffRejectsUnprovenSubroutineTargetsAndArithmeticFaults) {
  const std::vector<std::vector<uint8_t>> expressions{
      {140, 139, 12, 12},               // Divide by zero.
      {138, 12, 26},                    // Square root of a negative value.
      {12, 23},                         // Random cannot prove a subroutine index.
      {12, 23, 140, 12, 10},            // Unknown arithmetic stays unknown.
      {12, 23, 12, 9},                  // Unknown unary arithmetic stays unknown.
      {140, 139, 12, 23, 140, 12, 22},  // Unknown ifelse condition cannot choose a branch.
      {140, 171, 12, 20},               // Transient put index32 is outside the array.
      {171, 12, 21},                    // Transient get index32 is outside the array.
      {140, 141, 12, 29},               // index2 exceeds a one-value stack.
      {140, 141, 140, 12, 30},          // roll2 exceeds a one-value stack.
      {140, 138, 140, 12, 30},          // Negative roll count.
      {140, 140, 141, 12, 12, 12, 20},  // Fractional transient index.
  };
  for (const auto& expression : expressions) {
    EXPECT_EQ(ValidateCffOutlineComplexities(CffExpressionGlyph(expression), false, 1).status,
              CffOutlineValidationStatus::Invalid);
  }
}

TEST(SfntUtils, CffEscapedOperatorsRejectOperandUnderflow) {
  for (uint8_t op : {3, 4, 5, 9, 10, 11, 12, 14, 15, 18, 20, 21, 22, 24, 26, 27, 28, 29, 30}) {
    SCOPED_TRACE(int(op));
    EXPECT_EQ(ValidateCffOutlineComplexities(MakeCff1WithSubrs({12, op, 14}, {}), false, 1).status,
              CffOutlineValidationStatus::Invalid);
  }
}

TEST(SfntUtils, CffCurveAndLineFamiliesHaveExactExpansionBounds) {
  struct Case {
    uint8_t op;
    uint8_t operands;
    uint32_t vertices;
    bool escaped = false;
  };
  const std::vector<Case> cases{
      {5, 2, 3},        {6, 3, 5},         {7, 2, 4},        {8, 6, 5},
      {24, 8, 6},       {25, 8, 6},        {26, 4, 5},       {26, 5, 5},
      {27, 4, 5},       {27, 5, 5},        {30, 4, 5},       {31, 5, 5},
      {34, 7, 8, true}, {35, 13, 8, true}, {36, 9, 8, true}, {37, 11, 8, true},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(int(item.op));
    std::vector<uint8_t> program{139, 139, 21};  // Open a contour at the origin.
    program.insert(program.end(), item.operands, 139);
    if (item.escaped) {
      program.push_back(12);
    }
    program.push_back(item.op);
    program.push_back(14);
    const auto result = ValidateCffOutlineComplexities(MakeCff1WithSubrs(program, {}), false, 1);
    ASSERT_EQ(result.status, CffOutlineValidationStatus::Complete);
    ASSERT_EQ(result.glyphs.size(), 1u);
    EXPECT_EQ(result.glyphs.front().maximumVertices, item.vertices);
    program.erase(program.begin(), program.begin() + 3);
    EXPECT_EQ(ValidateCffOutlineComplexities(MakeCff1WithSubrs(program, {}), false, 1).status,
              CffOutlineValidationStatus::Invalid)
        << "Drawing requires a preceding moveto";
  }
}

TEST(SfntUtils, Cff2DoesNotAcceptCff1ArithmeticExtensions) {
  for (const std::vector<uint8_t>& program :
       {std::vector<uint8_t>{140, 140, 12, 10}, std::vector<uint8_t>{140, 170, 12, 20},
        std::vector<uint8_t>{12, 23}}) {
    EXPECT_EQ(ValidateCffOutlineComplexities(MakeCff2WithCharString(program), true, 1).status,
              CffOutlineValidationStatus::Invalid);
  }
}

TEST(SfntUtils, CffAcceptsSupportedFontDictSelectionFormats) {
  struct Case {
    const char* name;
    bool cff2;
    std::vector<uint8_t> selection;
    std::array<uint32_t, 3> expectedVertices;
  };
  const std::vector<Case> cases{
      {"CFF1 format 0", false, {0, 0, 1, 0}, {3, 4, 3}},
      {"CFF1 format 3", false, {3, 0, 2, 0, 0, 0, 0, 1, 1, 0, 3}, {3, 4, 4}},
      {"CFF2 format 0", true, {0, 0, 1, 0}, {3, 4, 3}},
      {"CFF2 format 3", true, {3, 0, 2, 0, 0, 0, 0, 1, 1, 0, 3}, {3, 4, 4}},
      {"CFF2 format 4",
       true,
       {4, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 3},
       {3, 4, 4}},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const auto result = ValidateCffOutlineComplexities(
        MakeCffWithFdSelect(testCase.cff2, 3, 2, testCase.selection), testCase.cff2, 3);
    ASSERT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Complete));
    EXPECT_THAT(result.glyphs,
                testing::ElementsAre(testing::Field(&CffGlyphOutlineComplexity::maximumVertices,
                                                    testCase.expectedVertices[0]),
                                     testing::Field(&CffGlyphOutlineComplexity::maximumVertices,
                                                    testCase.expectedVertices[1]),
                                     testing::Field(&CffGlyphOutlineComplexity::maximumVertices,
                                                    testCase.expectedVertices[2])));
  }
}

TEST(SfntUtils, Cff2FontDictSelectionRejectsMalformedTablesWithoutPartialGlyphs) {
  struct Case {
    const char* name;
    std::vector<uint8_t> selection;
  };
  const std::vector<Case> cases{
      {"missing format", {}},
      {"unsupported format", {1}},
      {"short format 0 array", {0, 0, 1}},
      {"format 0 dictionary out of range", {0, 0, 2, 0}},
      {"short format 3 count", {3, 0}},
      {"no format 3 ranges", {3, 0, 0}},
      {"too many format 3 ranges", {3, 0, 4}},
      {"missing format 3 sentinel", {3, 0, 2, 0, 0, 0, 0, 1, 1}},
      {"first glyph is not zero", {3, 0, 1, 0, 1, 0, 0, 3}},
      {"duplicate range start", {3, 0, 2, 0, 0, 0, 0, 0, 1, 0, 3}},
      {"descending range starts", {3, 0, 3, 0, 0, 0, 0, 2, 1, 0, 1, 0, 0, 3}},
      {"format 3 dictionary out of range", {3, 0, 1, 0, 0, 2, 0, 3}},
      {"sentinel below glyph count", {3, 0, 1, 0, 0, 0, 0, 2}},
      {"sentinel above glyph count", {3, 0, 1, 0, 0, 0, 0, 4}},
      {"short format 4 count", {4, 0, 0, 0}},
      {"no format 4 ranges", {4, 0, 0, 0, 0}},
      {"too many format 4 ranges", {4, 0, 0, 0, 4}},
      {"short format 4 range", {4, 0, 0, 0, 1, 0, 0, 0, 0}},
      {"format 4 dictionary out of range", {4, 0, 0, 0, 1, 0, 0, 0, 0, 0, 2, 0, 0, 0, 3}},
      {"format 4 sentinel mismatch", {4, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2}},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const auto result =
        ValidateCffOutlineComplexities(MakeCff2WithFdSelect(3, 2, testCase.selection), true, 3);
    EXPECT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Invalid));
    EXPECT_THAT(result.glyphs, testing::IsEmpty());
  }
}

TEST(SfntUtils, Cff1CidDoesNotAcceptCff2FontDictSelectionFormat4) {
  const std::vector<uint8_t> format4{4, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 3};
  const auto result =
      ValidateCffOutlineComplexities(MakeCffWithFdSelect(false, 3, 2, format4), false, 3);
  EXPECT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Invalid));
  EXPECT_THAT(result.glyphs, testing::IsEmpty());
}

TEST(SfntUtils, CffInsufficientWorkBudgetsNeverReturnPartialGlyphs) {
  struct Case {
    const char* name;
    bool cff2;
    std::vector<uint32_t> expectedVertices;
    std::vector<uint8_t> bytes;
  };
  const std::vector<Case> cases{
      {"CFF1 local subroutine",
       false,
       {3},
       MakeCff1WithSubrs({32, 10, 14}, {{139, 139, 21, 149, 139, 5, 11}})},
      {"CFF1 CID format 0", false, {3, 4, 3}, MakeCffWithFdSelect(false, 3, 2, {0, 0, 1, 0})},
      {"CFF2 format 3",
       true,
       {3, 4, 4},
       MakeCff2WithFdSelect(3, 2, {3, 0, 2, 0, 0, 0, 0, 1, 1, 0, 3})},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const auto complete = ValidateCffOutlineComplexities(testCase.bytes, testCase.cff2,
                                                         testCase.expectedVertices.size());
    ASSERT_THAT(complete.status, testing::Eq(CffOutlineValidationStatus::Complete));
    ASSERT_THAT(complete.work, testing::AllOf(testing::Gt(0u), testing::Lt(1024u)));
    for (size_t budget = 0; budget < complete.work; ++budget) {
      SCOPED_TRACE(budget);
      const auto limited = ValidateCffOutlineComplexities(testCase.bytes, testCase.cff2,
                                                          testCase.expectedVertices.size(), budget);
      EXPECT_THAT(limited.status, testing::Eq(CffOutlineValidationStatus::WorkLimitExceeded));
      EXPECT_THAT(limited.work, testing::Le(budget));
      EXPECT_THAT(limited.glyphs, testing::IsEmpty());
    }
    const auto exact = ValidateCffOutlineComplexities(
        testCase.bytes, testCase.cff2, testCase.expectedVertices.size(), complete.work);
    ASSERT_THAT(exact.status, testing::Eq(CffOutlineValidationStatus::Complete));
    EXPECT_THAT(exact.work, testing::Eq(complete.work));
    ASSERT_THAT(exact.glyphs, testing::SizeIs(testCase.expectedVertices.size()));
    for (size_t glyph = 0; glyph < testCase.expectedVertices.size(); ++glyph) {
      SCOPED_TRACE(glyph);
      EXPECT_THAT(exact.glyphs[glyph].maximumVertices,
                  testing::Eq(testCase.expectedVertices[glyph]));
    }
  }
}

TEST(SfntUtils, Cff2FdSelectRejectsRangeStartsAboveTheGlyphCount) {
  // The sentinel is only read after every range has been filled, so a range starting above the
  // glyph count fills past the end of the glyph-to-FD mapping before anything rejects it. Both
  // crafted starts are bounded: 65535 for format 3 and 65536 for format 4.
  const std::vector<uint8_t> wellFormed =
      MakeCff2WithFdSelect(2, 2, {3, 0, 2, 0, 0, 0, 0, 1, 1, 0, 2});
  ASSERT_EQ(ValidateCffOutlineComplexities(wellFormed, true, 2).status,
            CffOutlineValidationStatus::Complete)
      << "This shape must parse, otherwise the rejections below prove nothing";

  const std::vector<uint8_t> format3 =
      MakeCff2WithFdSelect(2, 2, {3, 0, 2, 0, 0, 0, 0xFF, 0xFF, 1, 0, 2});
  EXPECT_EQ(ValidateCffOutlineComplexities(format3, true, 2).status,
            CffOutlineValidationStatus::Invalid);

  const std::vector<uint8_t> format4 =
      MakeCff2WithFdSelect(2, 2, {4, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 2});
  EXPECT_EQ(ValidateCffOutlineComplexities(format4, true, 2).status,
            CffOutlineValidationStatus::Invalid);
}

TEST(SfntUtils, CffRejectsEveryTruncatedPrefixWithoutPublishingPartialGlyphs) {
  struct Case {
    const char* name;
    std::vector<uint8_t> table;
    bool cff2;
    uint32_t vertices;
  };
  const std::vector<Case> cases = {
      {"CFF1", MakeCff1(), false, 3},
      {"CFF1 local and global subroutines",
       MakeCff1WithSubrs({139, 139, 21, 32, 10, 32, 29, 14}, {{149, 139, 5, 11}},
                         {{139, 149, 5, 11}}),
       false, 4},
      {"CFF2", MakeCff2(), true, 3},
  };
  for (const Case& item : cases) {
    SCOPED_TRACE(item.name);
    const auto complete = ValidateCffOutlineComplexities(item.table, item.cff2, 1);
    ASSERT_EQ(complete.status, CffOutlineValidationStatus::Complete);
    ASSERT_THAT(complete.glyphs, testing::SizeIs(1));
    EXPECT_EQ(complete.glyphs[0].maximumVertices, item.vertices);
    for (size_t length = 0; length < item.table.size(); ++length) {
      SCOPED_TRACE(length);
      const auto truncated = ValidateCffOutlineComplexities(
          std::span<const uint8_t>(item.table).first(length), item.cff2, 1);
      EXPECT_EQ(truncated.status, CffOutlineValidationStatus::Invalid);
      EXPECT_THAT(truncated.glyphs, testing::IsEmpty());
    }
  }
}

TEST(SfntUtils, CffRejectsMalformedIndexOffsetEncodings) {
  struct Mutation {
    const char* name;
    size_t offset;
    uint8_t byte;
    bool cff2 = false;
  };
  const Mutation mutations[] = {
      {"zero offset size", 6, 0},
      {"oversized offset size", 6, 5},
      {"zero first offset", 7, 0},
      {"first offset must be one", 7, 2},
      {"zero final offset", 8, 0},
      {"offset beyond the table", 8, 255},
      {"count exceeds available offsets", 4, 255},
      {"CFF2 count exceeds the supported limit", 14, 1, true},
  };
  for (const Mutation& mutation : mutations) {
    SCOPED_TRACE(mutation.name);
    auto table = mutation.cff2 ? MakeCff2() : MakeCff1();
    table[mutation.offset] = mutation.byte;
    const auto result = ValidateCffOutlineComplexities(table, mutation.cff2, 1);
    EXPECT_EQ(result.status, CffOutlineValidationStatus::Invalid);
    EXPECT_THAT(result.glyphs, testing::IsEmpty());
  }
}

TEST(SfntUtils, CffCharStringNumberEncodingsRequireAllOperandBytes) {
  const std::vector<std::vector<uint8_t>> truncatedOperands = {
      {28},        {28, 0},          {247}, {250}, {251}, {254}, {255}, {255, 0},
      {255, 0, 1}, {255, 0, 1, 128}, {12},
  };
  for (const auto& operand : truncatedOperands) {
    SCOPED_TRACE(testing::PrintToString(operand));
    const auto result = ValidateCffOutlineComplexities(MakeCff1WithSubrs(operand, {}), false, 1);
    EXPECT_EQ(result.status, CffOutlineValidationStatus::Invalid);
    EXPECT_THAT(result.glyphs, testing::IsEmpty());
  }
  const std::vector<uint8_t> program = {28, 0, 100, 255, 0, 1, 128, 0, 21, 247, 0, 251, 0, 5, 14};
  const auto complete = ValidateCffOutlineComplexities(MakeCff1WithSubrs(program, {}), false, 1);
  ASSERT_EQ(complete.status, CffOutlineValidationStatus::Complete);
  ASSERT_THAT(complete.glyphs, testing::SizeIs(1));
  EXPECT_EQ(complete.glyphs[0].maximumVertices, 3u);
}

MATCHER_P(CffCompleteWithVertices, expectedVertices,
          "completes with one glyph bounded by " + testing::PrintToString(expectedVertices) +
              " vertices") {
  return testing::ExplainMatchResult(
      testing::AllOf(
          testing::Field("status", &CffOutlineValidationResult::status,
                         testing::Eq(CffOutlineValidationStatus::Complete)),
          testing::Field("work", &CffOutlineValidationResult::work, testing::Gt(0u)),
          testing::Field("glyphs", &CffOutlineValidationResult::glyphs,
                         testing::ElementsAre(testing::Field(
                             "maximumVertices", &CffGlyphOutlineComplexity::maximumVertices,
                             testing::Eq(expectedVertices))))),
      arg, result_listener);
}

TEST(SfntUtils, CffSubroutineBiasTransitionsSelectTheFirstAndLastObjects) {
  struct BiasCase {
    std::size_t count;
    int32_t bias;
  };
  for (const BiasCase item :
       {BiasCase{1239, 107}, BiasCase{1240, 1131}, BiasCase{33899, 1131}, BiasCase{33900, 32768}}) {
    SCOPED_TRACE(item.count);
    std::vector<std::vector<uint8_t>> subrs(item.count, {11});
    subrs.front() = {149, 139, 5, 11};
    subrs.back() = {149, 139, 5, 149, 139, 5, 11};
    for (const bool global : {false, true}) {
      SCOPED_TRACE(global);
      std::vector<uint8_t> program{139, 139, 21};
      for (const int32_t object : {0, static_cast<int32_t>(item.count - 1)}) {
        const uint16_t encoded = static_cast<uint16_t>(object - item.bias);
        program.insert(program.end(), {28, static_cast<uint8_t>(encoded >> 8),
                                       static_cast<uint8_t>(encoded), uint8_t(global ? 29 : 10)});
      }
      program.push_back(14);
      const auto table =
          global ? MakeCff1WithSubrs(program, {}, subrs) : MakeCff1WithSubrs(program, subrs);
      const auto result = ValidateCffOutlineComplexities(table, false, 1);
      EXPECT_THAT(result, CffCompleteWithVertices(5u));
    }
  }
}

TEST(SfntUtils, Cff1OptionalWidthsAndContourClosuresPreserveOutlineCosts) {
  struct ProgramCase {
    const char* name;
    std::vector<uint8_t> program;
    uint32_t vertices;
  };
  const ProgramCase cases[] = {
      {"space width", {248, 136, 14}, 0},
      {"horizontal move width", {248, 136, 139, 22, 149, 139, 5, 14}, 3},
      {"vertical move width", {248, 136, 139, 4, 149, 139, 5, 14}, 3},
      {"relative move width", {248, 136, 139, 139, 21, 149, 139, 5, 14}, 3},
      {"horizontal stem width", {248, 136, 139, 149, 1, 139, 139, 21, 149, 139, 5, 14}, 3},
      {"vertical stem width", {248, 136, 139, 149, 3, 139, 139, 21, 149, 139, 5, 14}, 3},
      {"two contours", {139, 139, 21, 149, 139, 5, 149, 139, 21, 149, 139, 5, 14}, 6},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.name);
    EXPECT_THAT(ValidateCffOutlineComplexities(MakeCff1WithSubrs(item.program, {}), false, 1),
                CffCompleteWithVertices(item.vertices));
  }
}

TEST(SfntUtils, Cff2EmptyNonPrintingGlyphRequiresNoCharStringOrOutlineStorage) {
  const auto result = ValidateCffOutlineComplexities(MakeCff2WithCharString({}), true, 1);
  EXPECT_THAT(result, CffCompleteWithVertices(0u));
  ASSERT_THAT(result.glyphs, testing::SizeIs(1));
  EXPECT_THAT(result.glyphs[0].work, testing::Eq(0u));
}

TEST(SfntUtils, Cff1StemHintsAtTheFormatLimitDoNotAddOutlineVertices) {
  for (const std::size_t hintCount : {96u, 97u}) {
    SCOPED_TRACE(hintCount);
    std::vector<uint8_t> program;
    for (std::size_t start = 0; start < hintCount; start += 24) {
      const std::size_t count = std::min(std::size_t{24}, hintCount - start);
      for (std::size_t hint = 0; hint < count; ++hint) {
        program.push_back(EncodeSmallInteger(hint == 0 ? start : 0));
        program.push_back(140);
      }
      program.push_back(18);
    }
    program.push_back(19);
    program.insert(program.end(), (hintCount + 7) / 8, 0xff);
    if (hintCount % 8 != 0) {
      program.back() = uint8_t(0xff << (8 - hintCount % 8));
    }
    program.insert(program.end(), {139, 139, 21, 149, 139, 5, 14});
    const auto result = ValidateCffOutlineComplexities(MakeCff1WithSubrs(program, {}), false, 1);
    if (hintCount == 96) {
      EXPECT_THAT(result, CffCompleteWithVertices(3u));
    } else {
      EXPECT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Invalid));
      EXPECT_THAT(result.glyphs, testing::IsEmpty());
    }
  }
}

TEST(SfntUtils, CffDrawingOperatorsRejectOnlyTheirMalformedOperandCounts) {
  struct OperatorCase {
    uint8_t op;
    uint8_t operands;
    bool escaped = false;
  };
  const OperatorCase cases[] = {
      {5, 1},         {5, 3},         {8, 5},        {8, 7},         {24, 7},        {24, 9},
      {25, 7},        {25, 9},        {26, 3},       {26, 6},        {27, 3},        {27, 6},
      {30, 3},        {30, 6},        {31, 3},       {31, 6},        {34, 6, true},  {34, 8, true},
      {35, 12, true}, {35, 14, true}, {36, 8, true}, {36, 10, true}, {37, 10, true}, {37, 12, true},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(int(item.op));
    SCOPED_TRACE(int(item.operands));
    std::vector<uint8_t> program{139, 139, 21};
    program.insert(program.end(), item.operands, 139);
    if (item.escaped) {
      program.push_back(12);
    }
    program.insert(program.end(), {item.op, 14});
    const auto result = ValidateCffOutlineComplexities(MakeCff1WithSubrs(program, {}), false, 1);
    EXPECT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Invalid));
    EXPECT_THAT(result.glyphs, testing::IsEmpty());
  }
}

TEST(SfntUtils, Cff1ExplicitType2AndExtendedHeadersRetainTheSameGlyph) {
  EXPECT_THAT(
      ValidateCffOutlineComplexities(
          MakeCff1WithSubrs({139, 139, 21, 149, 139, 5, 14}, {}, {}, {141, 12, 6}), false, 1),
      CffCompleteWithVertices(3u));
  for (const std::size_t padding : {1u, 4u, 32u}) {
    SCOPED_TRACE(padding);
    auto table = MakeCff1();
    table.insert(table.begin() + 4, padding, 0);
    table[2] = static_cast<uint8_t>(4 + padding);
    table[15 + padding] = EncodeSmallInteger(21 + padding);
    EXPECT_THAT(ValidateCffOutlineComplexities(table, false, 1), CffCompleteWithVertices(3u));
  }
}

TEST(SfntUtils, CffMalformedHeadersAndImpossibleSfntGlyphCountsPublishNoGlyphs) {
  struct HeaderCase {
    std::size_t offset;
    uint8_t byte;
    bool cff2 = false;
  };
  const HeaderCase cases[] = {
      {0, 0}, {0, 2},       {2, 0},       {2, 3},       {2, 255},       {3, 0},
      {3, 5}, {0, 1, true}, {2, 0, true}, {2, 4, true}, {2, 255, true}, {3, 255, true},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.offset);
    SCOPED_TRACE(int(item.byte));
    auto table = item.cff2 ? MakeCff2() : MakeCff1();
    table[item.offset] = item.byte;
    const auto result = ValidateCffOutlineComplexities(table, item.cff2, 1);
    EXPECT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Invalid));
    EXPECT_THAT(result.glyphs, testing::IsEmpty());
  }
  for (const std::size_t glyphCount : {0u, 65536u}) {
    SCOPED_TRACE(glyphCount);
    const auto result = ValidateCffOutlineComplexities(MakeCff1(), false, glyphCount);
    EXPECT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::Invalid));
    EXPECT_THAT(result.work, testing::Eq(0u));
    EXPECT_THAT(result.glyphs, testing::IsEmpty());
  }
}

/// A one-axis CFF2 variation store with one region and no item delta rows.
std::vector<uint8_t> MakeCff2WithVariationStore() {
  const auto globals = MakeCffIndex({}, true);
  const auto chars = MakeCffIndex({{139, 15, 139, 139, 21, 149, 139, 5}}, true);
  const auto fontDicts = MakeCffIndex({{139, 139, 18}}, true);
  const std::vector<uint8_t> store{
      0, 30,  // Length of the ItemVariationStore.
      0, 1,  0, 0,    0, 12,   0, 1, 0, 0, 0, 22, 0, 1, 0,
      1, 0,  0, 0x40, 0, 0x40, 0, 0, 0, 0, 0, 0,  1, 0, 0,
  };
  std::vector<uint8_t> top;
  for (int iteration = 0; iteration < 8; ++iteration) {
    const std::size_t charOffset = 5 + top.size() + globals.size();
    const std::size_t dictOffset = charOffset + chars.size();
    const std::size_t storeOffset = dictOffset + fontDicts.size();
    auto next = EncodeDictInteger(charOffset);
    next.push_back(17);
    const auto append = [&](std::size_t value, std::initializer_list<uint8_t> op) {
      const auto encoded = EncodeDictInteger(value);
      next.insert(next.end(), encoded.begin(), encoded.end());
      next.insert(next.end(), op.begin(), op.end());
    };
    append(dictOffset, {12, 36});
    append(storeOffset, {24});
    if (next == top) {
      break;
    }
    top = std::move(next);
  }
  std::vector<uint8_t> table{2, 0, 5, 0, static_cast<uint8_t>(top.size())};
  for (const auto& section : {top, globals, chars, fontDicts, store}) {
    table.insert(table.end(), section.begin(), section.end());
  }
  return table;
}

TEST(SfntUtils, Cff2VariationStoreIsARecognizedUnsupportedProfile) {
  const auto result = ValidateCffOutlineComplexities(MakeCff2WithVariationStore(), true, 1);
  EXPECT_THAT(result.status, testing::Eq(CffOutlineValidationStatus::UnsupportedVariation));
  EXPECT_THAT(result.work, testing::Gt(0u));
  EXPECT_THAT(result.glyphs, testing::IsEmpty());
}

}  // namespace donner::fonts
