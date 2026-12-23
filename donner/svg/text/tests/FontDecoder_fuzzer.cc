#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/fonts/SfntUtils.h"
#include "donner/base/tests/Runfiles.h"
#ifdef DONNER_TEXT_FULL
#include "donner/svg/text/TextBackendFull.h"
#else
#include "donner/svg/text/TextBackendSimple.h"
#endif
#include "donner/svg/core/FontVariant.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/OpenTypeVariations.h"

namespace donner::svg {
namespace {

#ifdef DONNER_TEXT_FULL
using FuzzTextBackend = TextBackendFull;
#else
using FuzzTextBackend = TextBackendSimple;
#endif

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

std::vector<uint8_t> LoadTrustedBitmapSeed() {
  const std::string path = Runfiles::instance().Rlocation(
      "donner/svg/text/tests/font_decoder_corpus/bitmap_emoji_subset.ttf");
  std::ifstream file(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                              std::istreambuf_iterator<char>());
}

/// The corpus Noto Sans face, whose GSUB table has an smcp feature, read once.
const std::vector<uint8_t>& NativeSmallCapsSeed() {
  static const std::vector<uint8_t> bytes = [] {
    const std::string path =
        Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/NotoSans-Regular.ttf");
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                                std::istreambuf_iterator<char>());
  }();
  return bytes;
}

/// The small-caps seed with each three-byte group of \p mutations (a big-endian position, taken
/// modulo the table size, and an XOR mask) applied inside its GSUB table only, so the trusted face
/// keeps loading and every mutation reaches the GSUB reader.
std::vector<uint8_t> MutateSmallCapsSeed(std::span<const uint8_t> mutations) {
  std::vector<uint8_t> bytes = NativeSmallCapsSeed();
  const auto gsub = fonts::FindSfntTable(bytes, "GSUB");
  if (!gsub || gsub->empty()) {
    return bytes;
  }
  const size_t offset = static_cast<size_t>(gsub->data() - bytes.data());
  for (size_t i = 0; i + 3 <= mutations.size(); i += 3) {
    const size_t position = ((size_t{mutations[i]} << 8) | mutations[i + 1]) % gsub->size();
    bytes[offset + position] ^= mutations[i + 2];
  }
  return bytes;
}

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
    for (size_t j = 0; j < 4; ++j) {
      result[recordOffset + j] = static_cast<uint8_t>(tables[i].tag[j]);
    }
    WriteBe32(&result, recordOffset + 8, static_cast<uint32_t>(dataOffset));
    WriteBe32(&result, recordOffset + 12, static_cast<uint32_t>(tables[i].bytes.size()));
    for (size_t j = 0; j < tables[i].bytes.size(); ++j) {
      result[dataOffset + j] = tables[i].bytes[j];
    }
    dataOffset += tables[i].bytes.size();
  }
  return result;
}

/// The variable fixture with a `cvt ` table, a `cvar` table that varies it, and \p copies more
/// copies of its last named instance.
std::vector<uint8_t> MakeVariableSeed(size_t copies) {
  std::ifstream file(Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/"
                                                    "case-scoped/text/font-variation-settings/"
                                                    "RobotoFlex.subset.ttf"),
                     std::ios::binary);
  const std::vector<uint8_t> source((std::istreambuf_iterator<char>(file)),
                                    std::istreambuf_iterator<char>());
  constexpr std::array<std::string_view, 17> kTables = {
      "GDEF", "GPOS", "GSUB", "HVAR", "MVAR", "OS/2", "avar", "cmap", "fvar",
      "glyf", "gvar", "head", "hhea", "hmtx", "loca", "maxp", "post"};
  constexpr size_t kAxisCount = 13;
  constexpr size_t kPeakSize = kAxisCount * 2;
  std::vector<uint8_t> cvar(12 + kPeakSize, 0);
  WriteBe16(&cvar, 0, 1);
  WriteBe16(&cvar, 4, 1);  // One tuple.
  WriteBe16(&cvar, 6, static_cast<uint16_t>(cvar.size()));
  WriteBe16(&cvar, 8, 4);
  WriteBe16(&cvar, 10, 0xa000);  // Embedded peak and own point list.
  WriteBe16(&cvar, 14, 0xc000);  // The lightest weight.
  cvar.insert(cvar.end(), {0, 1, 16, 16});
  std::vector<TableSpec> tables = {{"cvar", std::move(cvar)}, {"cvt ", {0, 100, 0, 100}}};
  for (const std::string_view tag : kTables) {
    if (const auto table = fonts::FindSfntTable(source, tag)) {
      tables.push_back({tag, std::vector<uint8_t>(table->begin(), table->end())});
    }
  }
  for (TableSpec& table : tables) {
    if (table.tag == "fvar") {
      const size_t size = size_t{table.bytes[14]} << 8 | table.bytes[15];
      const std::vector<uint8_t> instance(table.bytes.end() - static_cast<ptrdiff_t>(size),
                                          table.bytes.end());
      const size_t count = (size_t{table.bytes[12]} << 8 | table.bytes[13]) + copies;
      WriteBe16(&table.bytes, 12, static_cast<uint16_t>(count));
      for (size_t copy = 0; copy < copies; ++copy) {
        table.bytes.insert(table.bytes.end(), instance.begin(), instance.end());
      }
    }
  }
  std::sort(tables.begin(), tables.end(),
            [](const TableSpec& a, const TableSpec& b) { return a.tag < b.tag; });
  return MakeSfnt(std::move(tables));
}

/// A variable font with too many named instances, whose `avar` table starts at the directory record
/// that the limits would edit.
std::vector<uint8_t> MakeSeedWithTableInDirectory() {
  std::vector<uint8_t> bytes = MakeVariableSeed(1024);
  const auto record = [&](std::string_view tag) {
    size_t offset = 12;
    while (offset + 16 < bytes.size() && !std::equal(tag.begin(), tag.end(), &bytes[offset])) {
      offset += 16;
    }
    return offset;
  };
  WriteBe32(&bytes, record("avar") + 8, static_cast<uint32_t>(record("fvar")));
  return bytes;
}

/// Returns the variable face that \p selector names, or null when it names none. 'V' is the plain
/// face, 'I' has as many named instances as a document font may have, and 'O' has a table in the
/// directory.
const std::vector<uint8_t>* FindVariableSeed(uint8_t selector) {
  static const std::vector<uint8_t> kVariable = MakeVariableSeed(0);
  static const std::vector<uint8_t> kManyInstances = MakeVariableSeed(1004);
  static const std::vector<uint8_t> kTableInDirectory = MakeSeedWithTableInDirectory();
  switch (selector) {
    case 'V': return &kVariable;
    case 'I': return &kManyInstances;
    case 'O': return &kTableInDirectory;
    default: return nullptr;
  }
}

/// The variable \p seed with each four-byte group of \p mutations (a table selector, a big-endian
/// position modulo the table size, and an XOR mask) applied inside its variation, GDEF and GPOS
/// tables only, so the face keeps loading and mutations reach those readers.
std::vector<uint8_t> MutateVariableSeed(const std::vector<uint8_t>& seed,
                                        std::span<const uint8_t> mutations) {
  constexpr std::array<const char*, 8> kTables = {"GPOS", "GDEF", "HVAR", "avar",
                                                  "fvar", "gvar", "MVAR", "cvar"};
  std::vector<uint8_t> bytes = seed;
  for (size_t i = 0; i + 4 <= mutations.size(); i += 4) {
    const auto table = fonts::FindSfntTable(seed, kTables[mutations[i] % kTables.size()]);
    if (table && !table->empty()) {
      const size_t offset = static_cast<size_t>(table->data() - seed.data());
      const size_t position = ((size_t{mutations[i + 1]} << 8) | mutations[i + 2]) % table->size();
      bytes[offset + position] ^= mutations[i + 3];
    }
  }
  return bytes;
}

std::vector<uint8_t> CompoundGlyph(std::span<const uint16_t> dependencies) {
  std::vector<uint8_t> glyph(10, 0);
  WriteBe16(&glyph, 0, 0xFFFF);
  for (size_t i = 0; i < dependencies.size(); ++i) {
    const size_t offset = glyph.size();
    glyph.resize(offset + 6);
    WriteBe16(&glyph, offset,
              static_cast<uint16_t>(0x0002 | (i + 1 < dependencies.size() ? 0x0020 : 0)));
    WriteBe16(&glyph, offset + 2, dependencies[i]);
  }
  return glyph;
}

std::vector<uint8_t> SimpleGlyph(size_t pointCount) {
  std::vector<uint8_t> glyph(14, 0);
  WriteBe16(&glyph, 0, 1);
  WriteBe16(&glyph, 10, static_cast<uint16_t>(pointCount - 1));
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

std::vector<uint8_t> EmptyCmap() {
  std::vector<uint8_t> cmap(28, 0);
  WriteBe16(&cmap, 2, 1);
  WriteBe16(&cmap, 4, 3);
  WriteBe16(&cmap, 6, 10);
  WriteBe32(&cmap, 8, 12);
  WriteBe16(&cmap, 12, 12);
  WriteBe32(&cmap, 16, 16);
  return cmap;
}

std::vector<uint8_t> MakeTrueType(std::vector<std::vector<uint8_t>> glyphs) {
  std::vector<uint8_t> head(54, 0);
  WriteBe16(&head, 18, 1000);
  WriteBe16(&head, 50, 1);
  std::vector<uint8_t> maxp(6, 0);
  WriteBe32(&maxp, 0, 0x00005000);
  WriteBe16(&maxp, 4, static_cast<uint16_t>(glyphs.size()));
  std::vector<uint8_t> hhea(36, 0);
  WriteBe16(&hhea, 4, 800);
  WriteBe16(&hhea, 6, static_cast<uint16_t>(-200));
  WriteBe16(&hhea, 34, static_cast<uint16_t>(glyphs.size()));
  std::vector<uint8_t> hmtx(glyphs.size() * 4, 0);

  std::vector<uint8_t> loca((glyphs.size() + 1) * 4, 0);
  std::vector<uint8_t> glyf;
  for (size_t i = 0; i < glyphs.size(); ++i) {
    WriteBe32(&loca, i * 4, static_cast<uint32_t>(glyf.size()));
    glyf.insert(glyf.end(), glyphs[i].begin(), glyphs[i].end());
  }
  WriteBe32(&loca, glyphs.size() * 4, static_cast<uint32_t>(glyf.size()));

  return MakeSfnt({{"cmap", EmptyCmap()},
                   {"glyf", std::move(glyf)},
                   {"head", std::move(head)},
                   {"hhea", std::move(hhea)},
                   {"hmtx", std::move(hmtx)},
                   {"loca", std::move(loca)},
                   {"maxp", std::move(maxp)}});
}

std::vector<uint8_t> MakeDependencyChain(size_t depth) {
  std::vector<std::vector<uint8_t>> glyphs(depth, std::vector<uint8_t>(10, 0));
  for (size_t i = 0; i + 1 < depth; ++i) {
    const uint16_t child = static_cast<uint16_t>(i + 1);
    glyphs[i] = CompoundGlyph({&child, 1});
  }
  return MakeTrueType(std::move(glyphs));
}

struct StructuredFont {
  std::vector<uint8_t> bytes;
  int outlineGlyph = 0;
};

StructuredFont MakeSharedTail(bool appendTooDeepRoot) {
  const size_t tailDepth = fonts::kMaximumCompoundGlyphDepth - 1;
  std::vector<std::vector<uint8_t>> glyphs(tailDepth, std::vector<uint8_t>(10, 0));
  glyphs.back() = SimpleGlyph(1);
  for (size_t i = 0; i + 1 < tailDepth; ++i) {
    const uint16_t child = static_cast<uint16_t>(i + 1);
    glyphs[i] = CompoundGlyph({&child, 1});
  }

  const uint16_t tail = 0;
  glyphs.push_back(CompoundGlyph({&tail, 1}));
  glyphs.push_back(CompoundGlyph({&tail, 1}));
  int outlineGlyph = static_cast<int>(glyphs.size() - 1);
  if (appendTooDeepRoot) {
    const uint16_t completedDepth32Root = static_cast<uint16_t>(tailDepth);
    glyphs.push_back(CompoundGlyph({&completedDepth32Root, 1}));
    outlineGlyph = static_cast<int>(glyphs.size() - 1);
  }
  return {MakeTrueType(std::move(glyphs)), outlineGlyph};
}

uint64_t RepeatedComponentWork(size_t componentCount, size_t childPoints) {
  const uint64_t childVertices = childPoints + 2;
  const uint64_t childWork = childVertices + 4 * childPoints;
  const uint64_t components = componentCount;
  return 1 + components * (childWork + childVertices + 1) +
         childVertices * components * (components + 1) / 2;
}

StructuredFont MakeRepeatedWorkFont(bool aboveCap) {
  constexpr size_t kChildPoints = 64;
  size_t componentCount = 0;
  while (componentCount < fonts::kMaximumCompoundComponentRecords &&
         RepeatedComponentWork(componentCount + 1, kChildPoints) <=
             fonts::kMaximumGlyphOutlineWork) {
    ++componentCount;
  }
  componentCount += aboveCap ? 1 : 0;
  std::vector<uint16_t> dependencies(componentCount, 1);
  return {MakeTrueType({CompoundGlyph(dependencies), SimpleGlyph(kChildPoints)}), 0};
}

StructuredFont MakeNestedSharedWorkFont(bool aboveCap) {
  constexpr size_t kLeafPoints = 64;
  std::vector<std::vector<uint8_t>> glyphs{SimpleGlyph(kLeafPoints)};
  uint64_t vertices = kLeafPoints + 2;
  uint64_t work = vertices + 4 * kLeafPoints;
  while (glyphs.size() < fonts::kMaximumCompoundGlyphDepth) {
    const uint64_t nextVertices = vertices * 2;
    const uint64_t nextWork = 2 * work + 5 * vertices + 3;
    if (nextVertices > fonts::kMaximumExpandedGlyphVertices ||
        nextWork > fonts::kMaximumGlyphOutlineWork) {
      break;
    }
    const uint16_t sharedChild = static_cast<uint16_t>(glyphs.size() - 1);
    const std::array<uint16_t, 2> dependencies{sharedChild, sharedChild};
    glyphs.push_back(CompoundGlyph(dependencies));
    vertices = nextVertices;
    work = nextWork;
  }
  if (aboveCap) {
    const uint16_t sharedChild = static_cast<uint16_t>(glyphs.size() - 1);
    const std::array<uint16_t, 2> dependencies{sharedChild, sharedChild};
    glyphs.push_back(CompoundGlyph(dependencies));
  }
  const int outlineGlyph = static_cast<int>(glyphs.size() - 1);
  return {MakeTrueType(std::move(glyphs)), outlineGlyph};
}

StructuredFont MakeMalformedFinalCff() {
  std::vector<uint8_t> head(54, 0);
  WriteBe16(&head, 18, 1000);
  std::vector<uint8_t> hhea(36, 0);
  WriteBe16(&hhea, 4, 800);
  WriteBe16(&hhea, 6, static_cast<uint16_t>(-200));
  WriteBe16(&hhea, 34, 1);
  std::vector<uint8_t> maxp(6, 0);
  WriteBe16(&maxp, 4, 1);
  return {MakeSfnt({{"cmap", EmptyCmap()},
                    {"head", std::move(head)},
                    {"hhea", std::move(hhea)},
                    {"hmtx", std::vector<uint8_t>(4, 0)},
                    {"maxp", std::move(maxp)},
                    {"CFF ", {1, 0, 4, 4}}},
                   0x4F54544F),
          0};
}

StructuredFont MakeStructuredFont(uint8_t selector) {
  switch (selector) {
    case 'S': {
      const uint16_t self = 0;
      return {MakeTrueType({CompoundGlyph({&self, 1})}), 0};
    }
    case 'D': return {MakeDependencyChain(fonts::kMaximumCompoundGlyphDepth), 0};
    case 'E': return {MakeDependencyChain(fonts::kMaximumCompoundGlyphDepth + 1), 0};
    case 'W': {
      std::vector<uint16_t> dependencies(fonts::kMaximumCompoundComponentRecords + 1, 1);
      return {MakeTrueType({CompoundGlyph(dependencies), std::vector<uint8_t>(10, 0)}), 0};
    }
    case 'T': {
      std::vector<uint8_t> data(12 + (fonts::kMaximumSfntTables + 1) * 16, 0);
      WriteBe32(&data, 0, 0x00010000);
      WriteBe16(&data, 4, static_cast<uint16_t>(fonts::kMaximumSfntTables + 1));
      return {std::move(data), 0};
    }
    case 'A': return {MakeDependencyChain(1), 0};
    case 'B': return {MakeSfnt({TableSpec{"CBDT", std::vector<uint8_t>(4, 0)}}), 0};
    case 'H': return MakeSharedTail(false);
    case 'J': return MakeSharedTail(true);
    case 'R': return MakeRepeatedWorkFont(false);
    case 'X': return MakeRepeatedWorkFont(true);
    case 'M': return MakeNestedSharedWorkFont(false);
    case 'N': return MakeNestedSharedWorkFont(true);
    default: return {};
  }
}

void ExerciseBitmapAdmission(const TextBackend& backend, FontHandle font, int glyphIndex,
                             float scale) {
  const auto metrics = backend.bitmapGlyphMetrics(font, glyphIndex, scale);
  if (!metrics) {
    return;
  }
  if (backend.bitmapGlyph(font, glyphIndex, scale, *metrics, 0).has_value()) {
    std::abort();
  }
  auto forged = *metrics;
  forged.rgbaBytes ^= 1u;
  if (backend.bitmapGlyph(font, glyphIndex, scale, forged, metrics->rgbaBytes).has_value()) {
    std::abort();
  }
  (void)backend.bitmapGlyph(font, glyphIndex, scale, *metrics, metrics->rgbaBytes);
}

/// Shapes, measures, kerns and decodes at one variation instance, with one layout allowance.
void ExerciseVariations(const FuzzTextBackend& backend, FontHandle font, int outlineGlyph,
                        const FontVariationSettings& variations) {
  constexpr std::string_view kText = "AVz";
  TextBackend::VariationWork layout;
  for (const bool vertical : {false, true}) {
    const TextBackend::ShapedRun shaped = backend.shapeRunWithVariations(
        font, 16.0f, kText, 0, kText.size(), vertical, TextOrientation::Upright,
        FontVariant::Normal, false, {variations, &layout});
    for (const TextBackend::ShapedGlyph& glyph : shaped.glyphs) {
      (void)backend.variableGlyphOutlineComplexity(font, glyph.glyphIndex, variations);
      (void)backend.glyphOutlineWithVariations(font, glyph.glyphIndex, 1.0f, true, variations);
    }
  }
  (void)backend.crossSpanKernWithVariations(font, 16.0f, font, 16.0f, 'A', 'V', false,
                                            TextOrientation::Mixed, nullptr, {variations, &layout});
  (void)backend.variableGlyphOutlineComplexity(font, outlineGlyph, variations);
  (void)backend.glyphOutlineWithVariations(font, outlineGlyph, 1.0f, true, variations);
}

void ExerciseLoadedFont(FontManager& fontManager, Registry& registry, FontHandle font,
                        int outlineGlyph = 0) {
  FuzzTextBackend backend(fontManager, registry);
  (void)backend.fontVMetrics(font);
  (void)backend.scaleForPixelHeight(font, 16.0f);
  (void)backend.scaleForEmToPixels(font, 16.0f);
  (void)backend.underlineMetrics(font);
  (void)backend.strikeoutMetrics(font);
  (void)backend.subSuperMetrics(font);
  (void)backend.isBitmapOnly(font);
  (void)backend.hasSmallCapsFeature(font);
  (void)backend.bitmapGlyph(font, outlineGlyph, 1.0f);
  ExerciseBitmapAdmission(backend, font, outlineGlyph, 1.0f);

  // Exercise the selected compound root directly even when cmap has no mapping for it. The
  // shared-tail seed deliberately selects a high glyph index at the exact depth-32 boundary.
  (void)backend.glyphOutline(font, outlineGlyph, 1.0f);
  FontVariationSettings variations;
  (void)variations.set(0x47524144u, -200.0);
  (void)variations.set(0x6f70737au, 40.0);
  (void)variations.set(0x77676874u, 100.0);
  (void)DecodeVariableTrueTypeOutline(fontManager, font, outlineGlyph, 1.0f, variations);
  (void)VariableHorizontalAdvanceDelta(fontManager, font, outlineGlyph, variations);
  (void)CoherentVariablePairAdvanceAdjustment(fontManager, font, 0, outlineGlyph, variations);
  ExerciseVariations(backend, font, outlineGlyph, variations);

  constexpr std::string_view kText = "Az\xF0\x9F\x98\x81";
  (void)backend.shapeRun(font, 16.0f, kText, 0, kText.size(), false, FontVariant::SmallCaps, false);
  const TextBackend::ShapedRun shaped =
      backend.shapeRun(font, 16.0f, kText, 0, kText.size(), false, FontVariant::Normal, false);
  constexpr size_t kMaximumDecodedGlyphs = 8;
  size_t decodedGlyphs = 0;
  for (const TextBackend::ShapedGlyph& glyph : shaped.glyphs) {
    if (decodedGlyphs++ == kMaximumDecodedGlyphs) {
      break;
    }
    (void)backend.glyphOutline(font, glyph.glyphIndex, 1.0f);
    (void)backend.bitmapGlyph(font, glyph.glyphIndex, 1.0f);
    ExerciseBitmapAdmission(backend, font, glyph.glyphIndex, 1.0f);
  }
  (void)backend.crossSpanKern(font, 16.0f, font, 16.0f, 'A', 'z', false);
}

/// Loads and exercises \p bytes, which come from the variable face that \p selector names.
void ExerciseVariableSeed(uint8_t selector, std::span<const uint8_t> bytes) {
  // The simple tier reads only trusted faces; the full tier bounds untrusted ones.
  for (const FontDataTrust trust : {FontDataTrust::Trusted, FontDataTrust::Untrusted}) {
    if (selector == 'O' && trust == FontDataTrust::Trusted) {
      continue;  // Only document fonts reject a table in the directory.
    }
    Registry registry;
    FontManager fontManager(registry);
    if (const FontHandle font = fontManager.loadFontData(bytes, trust)) {
      ExerciseLoadedFont(fontManager, registry, font, 1);
    }
  }
}

void ExerciseAccounting(std::span<const uint8_t> fontBytes) {
  auto sfnt = fonts::SfntFont::Validate(fontBytes);
  if (!sfnt) {
    return;
  }
  const size_t charge = fontBytes.size() + sfnt->retainedBytes();
  Registry registry;
  FontManager fontManager(registry, charge, 1);
  const FontHandle first = fontManager.loadFontData(fontBytes, FontDataTrust::Trusted);
  if (!first) {
    return;
  }
  (void)fontManager.loadFontData(fontBytes, FontDataTrust::Trusted);
  registry.destroy(first.entity());
  const FontHandle replacement = fontManager.loadFontData(fontBytes, FontDataTrust::Trusted);
  if (replacement) {
    ExerciseLoadedFont(fontManager, registry, replacement);
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  // Single-byte corpus seeds select trusted synthetic fonts. The malformed CFF sentinel and every
  // arbitrary input remain untrusted document-equivalent bytes.
  constexpr std::string_view kMalformedFinalCffSeed = "MALFORMED_FINAL_CFF\n";
  constexpr std::string_view kZeroLengthTableSeed = "ZERO_LENGTH_SFNT_TABLES\n";
  StructuredFont structured;
  std::span<const uint8_t> fontBytes(data, size);
  FontDataTrust trust = FontDataTrust::Untrusted;
  const bool isStructuredSeed = size == 1 || (size == 2 && data[1] == '\n');
  const bool isMalformedFinalCffSeed =
      size == kMalformedFinalCffSeed.size() &&
      std::equal(kMalformedFinalCffSeed.begin(), kMalformedFinalCffSeed.end(), data);
  const bool isZeroLengthTableSeed =
      size == kZeroLengthTableSeed.size() &&
      std::equal(kZeroLengthTableSeed.begin(), kZeroLengthTableSeed.end(), data);
  const bool isTrustedBitmapMutationSeed = size >= 1 && data[0] == 'Y';
  const bool isTrustedBitmapOracle =
      isTrustedBitmapMutationSeed && (size == 1 || (size == 2 && data[1] == '\n'));
  // 'G' selects the trusted small-caps face with the remaining bytes as GSUB mutations; the
  // unmutated seed must report its smcp feature.
  const bool isTrustedSmallCapsSeed = size >= 1 && data[0] == 'G';
  // A variable face takes the remaining bytes as mutations of its variation tables.
  if (const std::vector<uint8_t>* seed = size >= 1 ? FindVariableSeed(data[0]) : nullptr) {
    ExerciseVariableSeed(
        data[0], MutateVariableSeed(*seed, std::span<const uint8_t>(data, size).subspan(1)));
    return 0;
  }
  const bool isTrustedSmallCapsOracle = isTrustedSmallCapsSeed && isStructuredSeed;
  if (isTrustedSmallCapsSeed) {
    structured.bytes = MutateSmallCapsSeed(std::span<const uint8_t>(data, size).subspan(1));
    fontBytes = structured.bytes;
    trust = FontDataTrust::Trusted;
  } else if (isTrustedBitmapMutationSeed) {
    structured.bytes = LoadTrustedBitmapSeed();
    const size_t mutationEnd = isTrustedBitmapOracle ? 1 : size;
    for (size_t index = 1; index < mutationEnd && !structured.bytes.empty(); ++index) {
      structured.bytes[(index - 1) % structured.bytes.size()] ^= data[index];
    }
    fontBytes = structured.bytes;
    trust = FontDataTrust::Trusted;
  } else if (isZeroLengthTableSeed) {
    structured.bytes =
        MakeSfnt({TableSpec{"cmap", {}}, TableSpec{"glyf", {}}, TableSpec{"head", {}},
                  TableSpec{"hhea", {}}, TableSpec{"hmtx", {}}, TableSpec{"loca", {}}});
    fontBytes = structured.bytes;
  } else if (isMalformedFinalCffSeed) {
    structured = MakeMalformedFinalCff();
    fontBytes = structured.bytes;
  } else if (isStructuredSeed) {
    structured = MakeStructuredFont(data[0]);
    if (!structured.bytes.empty()) {
      fontBytes = structured.bytes;
      if (data[0] != 'B') {
        trust = FontDataTrust::Trusted;
      }
    }
  }

  if (isStructuredSeed && data[0] == 'A') {
    ExerciseAccounting(fontBytes);
    return 0;
  }

  Registry registry;
  FontManager fontManager(registry);
  const FontHandle font = fontManager.loadFontData(fontBytes, trust);
  if (isTrustedSmallCapsOracle &&
      (!font || !FuzzTextBackend(fontManager, registry).hasSmallCapsFeature(font))) {
    std::abort();
  }
#ifdef DONNER_TEXT_FULL
  if (isTrustedBitmapOracle) {
    if (!font || !fontManager.isTrustedFont(font)) {
      std::abort();
    }
    FuzzTextBackend backend(fontManager, registry);
    constexpr std::string_view kEmoji = "\xF0\x9F\x98\x81";
    const TextBackend::ShapedRun shaped =
        backend.shapeRun(font, 32.0f, kEmoji, 0, kEmoji.size(), false, FontVariant::Normal, false);
    if (shaped.glyphs.empty()) {
      std::abort();
    }
    const float scale = backend.scaleForEmToPixels(font, 32.0f);
    if (!backend.bitmapGlyph(font, shaped.glyphs.front().glyphIndex, scale).has_value()) {
      std::abort();
    }
    ExerciseBitmapAdmission(backend, font, shaped.glyphs.front().glyphIndex, scale);
    return 0;
  }
#endif
  if (font) {
    if (isStructuredSeed && data[0] == 'B') {
      FuzzTextBackend backend(fontManager, registry);
      bool admitsBitmapDecoder = backend.bitmapGlyph(font, 0, 1.0f).has_value();
#ifdef DONNER_TEXT_FULL
      // Full uses this renderer-facing predicate as an additional bitmap decoder capability gate;
      // Simple uses it only to classify fonts that lack vector outline tables.
      admitsBitmapDecoder = admitsBitmapDecoder || backend.isBitmapOnly(font);
#endif
      if (fontManager.isTrustedFont(font) || admitsBitmapDecoder) {
        std::abort();
      }
      return 0;
    }
    ExerciseLoadedFont(fontManager, registry, font, structured.outlineGlyph);
  }
  return 0;
}

}  // namespace donner::svg
