#include "donner/svg/resources/SystemFontProvider.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "donner/base/MathUtils.h"
#include "donner/base/fonts/SfntUtils.h"

namespace donner::svg {

std::optional<size_t> SystemFontProvider::ComputeBoundedSfntSize(std::span<const size_t> tableSizes,
                                                                 size_t maximumSfntBytes) {
  if (tableSizes.empty() || tableSizes.size() > fonts::kMaximumSfntTables) {
    return std::nullopt;
  }

  const size_t effectiveMax =
      std::min<size_t>(maximumSfntBytes, std::numeric_limits<uint32_t>::max());
  const size_t headerSize = 12u + tableSizes.size() * 16u;
  if (headerSize > effectiveMax) {
    return std::nullopt;
  }

  size_t totalSize = headerSize;
  for (const size_t tableSize : tableSizes) {
    if (tableSize > std::numeric_limits<size_t>::max() - 3u ||
        tableSize > std::numeric_limits<uint32_t>::max()) {
      return std::nullopt;
    }
    const size_t paddedLen = (tableSize + 3u) & ~size_t{3};
    if (paddedLen > effectiveMax - totalSize) {
      return std::nullopt;
    }
    totalSize += paddedLen;
  }

  return totalSize;
}

}  // namespace donner::svg

#ifdef __APPLE__

#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>

#include <cmath>
#include <cstring>
#include <iterator>

#include "donner/base/StringUtils.h"

namespace donner::svg {

namespace {

/// RAII wrapper that CFRelease()s a CoreFoundation object on scope exit.
template <typename T>
class CFRef {
public:
  explicit CFRef(T ref) : ref_(ref) {}
  ~CFRef() {
    if (ref_ != nullptr) {
      CFRelease(ref_);
    }
  }
  CFRef(const CFRef&) = delete;
  CFRef& operator=(const CFRef&) = delete;
  T get() const { return ref_; }
  explicit operator bool() const { return ref_ != nullptr; }

private:
  T ref_;
};

/// Convert a CFStringRef to a UTF-8 std::string.
std::string cfStringToUtf8(CFStringRef str) {
  if (str == nullptr) {
    return {};
  }
  const CFIndex length = CFStringGetLength(str);
  const CFIndex maxSize = CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8) + 1;
  std::string out(static_cast<size_t>(maxSize), '\0');
  if (CFStringGetCString(str, out.data(), maxSize, kCFStringEncodingUTF8)) {
    out.resize(std::strlen(out.c_str()));
    return out;
  }
  return {};
}

void writeBE32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[3] = static_cast<uint8_t>(v & 0xFF);
}

void writeBE16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[1] = static_cast<uint8_t>(v & 0xFF);
}

/// Bytes summed between interruption checks. System fonts reach hundreds of megabytes, so one table
/// can otherwise hold the loading thread for seconds.
constexpr size_t kChecksumChunkBytes = size_t{1} << 20;

/// Checksum of \p data, polling \ref ScopedFontLoadInterruption between chunks.
std::optional<uint32_t> InterruptibleTableChecksum(std::span<const uint8_t> data) {
  uint32_t checksum = 0;
  for (size_t offset = 0; offset < data.size(); offset += kChecksumChunkBytes) {
    if (ScopedFontLoadInterruption::Requested()) {
      return std::nullopt;
    }
    checksum = fonts::SfntTableChecksum(
        data.subspan(offset, std::min(kChecksumChunkBytes, data.size() - offset)), checksum);
  }
  return checksum;
}

struct MaterializedTable {
  uint32_t tag = 0;
  std::vector<uint8_t> data;
};

struct MaterializedTables {
  std::vector<MaterializedTable> tables;
  std::vector<size_t> tableSizes;
  bool hasCff = false;
};

bool AppendTableWithinBudget(uint32_t tag, CFDataRef tableData, size_t* runningSfntBytes,
                             MaterializedTables* out) {
  const CFIndex len = CFDataGetLength(tableData);
  if (len < 0) {
    return false;
  }
  const size_t tableLen = static_cast<size_t>(len);
  if (tableLen > std::numeric_limits<size_t>::max() - 3u ||
      tableLen > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  const size_t paddedLen = (tableLen + 3u) & ~size_t{3};
  if (paddedLen > SystemFontProvider::kMaximumMaterializedSfntBytes - 16u ||
      16u + paddedLen > SystemFontProvider::kMaximumMaterializedSfntBytes - *runningSfntBytes) {
    return false;
  }
  *runningSfntBytes += 16u + paddedLen;
  out->tableSizes.push_back(tableLen);

  MaterializedTable table;
  table.tag = tag;
  table.data.resize(tableLen);
  if (tableLen > 0) {
    std::memcpy(table.data.data(), CFDataGetBytePtr(tableData), tableLen);
  }
  if (tag == 0x43464620u /* 'CFF ' */) {
    out->hasCff = true;
  }
  out->tables.push_back(std::move(table));
  return true;
}

std::optional<MaterializedTables> CopyBoundedCTFontTables(CTFontRef font) {
  CFRef<CFArrayRef> tags(CTFontCopyAvailableTables(font, kCTFontTableOptionNoOptions));
  if (!tags) {
    return std::nullopt;
  }
  const CFIndex numTablesSigned = CFArrayGetCount(tags.get());
  if (numTablesSigned <= 0 || static_cast<size_t>(numTablesSigned) > fonts::kMaximumSfntTables) {
    return std::nullopt;
  }

  MaterializedTables result;
  result.tables.reserve(static_cast<size_t>(numTablesSigned));
  result.tableSizes.reserve(static_cast<size_t>(numTablesSigned));

  size_t runningSfntBytes = 12u;
  for (CFIndex i = 0; i < numTablesSigned; ++i) {
    if (ScopedFontLoadInterruption::Requested()) {
      return std::nullopt;
    }
    const auto tag =
        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(CFArrayGetValueAtIndex(tags.get(), i)));
    CFRef<CFDataRef> tableData(
        CTFontCopyTable(font, static_cast<CTFontTableTag>(tag), kCTFontTableOptionNoOptions));
    if (!tableData) {
      continue;
    }
    if (!AppendTableWithinBudget(tag, tableData.get(), &runningSfntBytes, &result)) {
      return std::nullopt;
    }
  }
  if (result.tables.empty()) {
    return std::nullopt;
  }
  return result;
}

std::vector<uint8_t> SerializeSfntTables(const MaterializedTables& materialized, size_t totalSize) {
  const uint16_t realNumTables = static_cast<uint16_t>(materialized.tables.size());
  uint16_t searchRange = 1;
  uint16_t entrySelector = 0;
  while (searchRange * 2 <= realNumTables) {
    searchRange *= 2;
    entrySelector++;
  }
  searchRange *= 16;
  const uint16_t rangeShift = realNumTables * 16 - searchRange;

  const size_t headerSize = 12u + static_cast<size_t>(realNumTables) * 16u;
  std::vector<uint8_t> sfnt(totalSize, 0);
  uint8_t* out = sfnt.data();
  writeBE32(out, materialized.hasCff ? 0x4F54544Fu /* OTTO */ : 0x00010000u);
  writeBE16(out + 4, realNumTables);
  writeBE16(out + 6, searchRange);
  writeBE16(out + 8, entrySelector);
  writeBE16(out + 10, rangeShift);

  uint32_t dataOffset = static_cast<uint32_t>(headerSize);
  uint8_t* dir = out + 12;
  for (const MaterializedTable& table : materialized.tables) {
    const std::optional<uint32_t> checksum = InterruptibleTableChecksum(table.data);
    if (!checksum.has_value()) {
      return {};
    }
    const size_t paddedLen = (table.data.size() + 3) & ~size_t{3};
    writeBE32(dir, table.tag);
    writeBE32(dir + 4, *checksum);
    writeBE32(dir + 8, dataOffset);
    writeBE32(dir + 12, static_cast<uint32_t>(table.data.size()));
    dir += 16;

    if (!table.data.empty()) {
      std::memcpy(out + dataOffset, table.data.data(), table.data.size());
    }
    dataOffset += static_cast<uint32_t>(paddedLen);
  }
  return sfnt;
}

/// Reconstruct a flat sfnt byte stream from a CTFont's tables. This works for fonts backed by
/// `.ttc`/`.dfont` collections, where reading the file bytes directly would not yield a single
/// usable font. Returns empty on failure or when \ref ScopedFontLoadInterruption asks it to stop.
std::vector<uint8_t> buildSfntFromCTFont(CTFontRef font) {
  const std::optional<MaterializedTables> materialized = CopyBoundedCTFontTables(font);
  if (!materialized.has_value() || ScopedFontLoadInterruption::Requested()) {
    return {};
  }
  const std::optional<size_t> totalSize =
      SystemFontProvider::ComputeBoundedSfntSize(materialized->tableSizes);
  if (!totalSize.has_value()) {
    return {};
  }
  return SerializeSfntTables(*materialized, *totalSize);
}

/**
 * Map a CSS `font-weight` (100-900) onto CoreText's normalized `kCTFontWeightTrait` scale, where
 * -1 is thinnest, 0 is regular and 1 is heaviest. The anchors are the ones Apple documents for the
 * `NSFontWeight*` constants.
 */
double NormalizedWeight(int cssWeight) {
  struct Anchor {
    int css;
    double normalized;
  };
  static constexpr Anchor kAnchors[] = {{100, -0.80}, {200, -0.60}, {300, -0.40},
                                        {400, 0.00},  {500, 0.23},  {600, 0.30},
                                        {700, 0.40},  {800, 0.56},  {900, 0.62}};

  if (cssWeight <= kAnchors[0].css) {
    return kAnchors[0].normalized;
  }
  for (size_t i = 1; i < std::size(kAnchors); ++i) {
    if (cssWeight <= kAnchors[i].css) {
      const Anchor& low = kAnchors[i - 1];
      const Anchor& high = kAnchors[i];
      const double t = static_cast<double>(cssWeight - low.css) / (high.css - low.css);
      return low.normalized + t * (high.normalized - low.normalized);
    }
  }
  return kAnchors[std::size(kAnchors) - 1].normalized;
}

/// Map \ref FontStretch (1-9, 5 = normal) onto CoreText's normalized `kCTFontWidthTrait` scale.
double NormalizedWidth(FontStretch stretch) {
  return (static_cast<double>(static_cast<uint8_t>(stretch)) - 5.0) / 4.0;
}

/// Read a numeric entry out of a CoreText traits dictionary, or \p fallback when absent.
double TraitNumber(CFDictionaryRef traits, CFStringRef key, double fallback) {
  const auto number = static_cast<CFNumberRef>(CFDictionaryGetValue(traits, key));
  if (number == nullptr) {
    return fallback;
  }
  double value = fallback;
  if (!CFNumberGetValue(number, kCFNumberDoubleType, &value)) {
    return fallback;
  }
  return value;
}

/**
 * Pick the face within \p familyDescriptor that best matches \p request.
 *
 * Scoring follows the CSS font-matching priority (style, then stretch, then weight) with the same
 * penalty scale as the `@font-face` matcher in \ref FontManager, so document-provided and
 * system-provided families rank their faces the same way.
 *
 * @param familyDescriptor Descriptor carrying only the family name.
 * @param request Face to prefer.
 * @return A retained descriptor for the best face, or nullptr when the family cannot be expanded
 *   (the caller then falls back to the family default).
 * @see https://www.w3.org/TR/css-fonts-4/#font-style-matching
 */
CTFontDescriptorRef BestFaceInFamily(CTFontDescriptorRef familyDescriptor,
                                     const FontFaceRequest& request) {
  CFRef<CFSetRef> mandatory([] {
    const void* keys[] = {kCTFontFamilyNameAttribute};
    return CFSetCreate(kCFAllocatorDefault, keys, 1, &kCFTypeSetCallBacks);
  }());
  if (!mandatory) {
    return nullptr;
  }

  CFRef<CFArrayRef> faces(
      CTFontDescriptorCreateMatchingFontDescriptors(familyDescriptor, mandatory.get()));
  if (!faces) {
    return nullptr;
  }

  const double wantWeight = NormalizedWeight(request.weight);
  const double wantWidth = NormalizedWidth(request.stretch);
  const bool wantSlanted = request.style != FontStyle::Normal;

  CTFontDescriptorRef best = nullptr;
  double bestScore = std::numeric_limits<double>::max();

  const CFIndex count = CFArrayGetCount(faces.get());
  for (CFIndex i = 0; i < count; ++i) {
    const auto face = static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(faces.get(), i));
    CFRef<CFDictionaryRef> traits(
        static_cast<CFDictionaryRef>(CTFontDescriptorCopyAttribute(face, kCTFontTraitsAttribute)));
    if (!traits) {
      continue;
    }

    const auto symbolic =
        static_cast<uint32_t>(TraitNumber(traits.get(), kCTFontSymbolicTrait, 0.0));
    const bool isSlanted = (symbolic & kCTFontTraitItalic) != 0;

    double score = 0.0;
    if (isSlanted != wantSlanted) {
      score += 10000.0;
    }
    score += std::abs(TraitNumber(traits.get(), kCTFontWidthTrait, 0.0) - wantWidth) * 1000.0;
    score += std::abs(TraitNumber(traits.get(), kCTFontWeightTrait, 0.0) - wantWeight) * 100.0;

    if (score < bestScore) {
      bestScore = score;
      best = face;
    }
  }

  return best != nullptr ? static_cast<CTFontDescriptorRef>(CFRetain(best)) : nullptr;
}

}  // namespace

bool SystemFontProvider::isSupported() {
  return true;
}

const std::vector<std::string>& SystemFontProvider::enumeratedFamilies() const {
  CallOnce(enumeratedOnce_, [this]() {
    CFRef<CFArrayRef> names(CTFontManagerCopyAvailableFontFamilyNames());
    if (!names) {
      return;
    }
    const CFIndex count = CFArrayGetCount(names.get());
    familyNames_.reserve(static_cast<size_t>(count));
    for (CFIndex i = 0; i < count; ++i) {
      const auto name = static_cast<CFStringRef>(CFArrayGetValueAtIndex(names.get(), i));
      std::string utf8 = cfStringToUtf8(name);
      // Skip hidden/system-only families (their names begin with a dot, e.g. ".SF NS").
      if (utf8.empty() || utf8.front() == '.') {
        continue;
      }
      familyNames_.push_back(std::move(utf8));
    }
    donner::CompactSort(familyNames_.begin(), familyNames_.end());
    familyNamesLower_.reserve(familyNames_.size());
    for (const std::string& name : familyNames_) {
      familyNamesLower_.insert(StringUtils::ToLowerAscii(name));
    }
  });
  return familyNames_;
}

std::vector<FontFamilyInfo> SystemFontProvider::families() const {
  std::vector<FontFamilyInfo> result;
  for (const std::string& name : enumeratedFamilies()) {
    result.push_back(FontFamilyInfo{name, FontSource::System, FontCategory::Unknown});
  }
  return result;
}

bool SystemFontProvider::hasFamily(std::string_view family) const {
  enumeratedFamilies();
  return familyNamesLower_.count(StringUtils::ToLowerAscii(family)) != 0;
}

std::vector<uint8_t> SystemFontProvider::loadFamilyData(std::string_view family,
                                                        const FontFaceRequest& request) const {
  // Guard against CoreText silently substituting a fallback font for an unknown family name.
  if (!hasFamily(family)) {
    return {};
  }

  const std::string familyStr(family);
  CFRef<CFStringRef> cfFamily(
      CFStringCreateWithCString(kCFAllocatorDefault, familyStr.c_str(), kCFStringEncodingUTF8));
  if (!cfFamily) {
    return {};
  }

  const void* keys[] = {kCTFontFamilyNameAttribute};
  const void* values[] = {cfFamily.get()};
  CFRef<CFDictionaryRef> attrs(CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks));
  if (!attrs) {
    return {};
  }
  CFRef<CTFontDescriptorRef> desc(CTFontDescriptorCreateWithAttributes(attrs.get()));
  if (!desc) {
    return {};
  }

  // Expand the family into its individual faces and pick the one matching `request`. Building a
  // font straight from the family-only descriptor always yields the family's default (regular
  // upright) face, which is what makes bold and italic render as regular.
  CFRef<CTFontDescriptorRef> best(BestFaceInFamily(desc.get(), request));
  CFRef<CTFontRef> font(
      CTFontCreateWithFontDescriptor(best ? best.get() : desc.get(), 0.0, nullptr));
  if (!font) {
    return {};
  }
  return buildSfntFromCTFont(font.get());
}

}  // namespace donner::svg

#else  // !__APPLE__

namespace donner::svg {

// Stub for non-Apple platforms: no system font enumeration.

bool SystemFontProvider::isSupported() {
  return false;
}

const std::vector<std::string>& SystemFontProvider::enumeratedFamilies() const {
  CallOnce(enumeratedOnce_, []() {});
  return familyNames_;
}

std::vector<FontFamilyInfo> SystemFontProvider::families() const {
  return {};
}

bool SystemFontProvider::hasFamily(std::string_view /*family*/) const {
  return false;
}

std::vector<uint8_t> SystemFontProvider::loadFamilyData(std::string_view /*family*/,
                                                        const FontFaceRequest& /*request*/) const {
  return {};
}

}  // namespace donner::svg

#endif  // __APPLE__
