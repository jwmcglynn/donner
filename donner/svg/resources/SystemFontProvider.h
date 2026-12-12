#pragma once
/// @file

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>

#include "donner/base/Mutex.h"
#include "donner/svg/resources/FontCatalogTypes.h"

namespace donner::svg {

/**
 * \ref FontFamilyProvider backed by the host operating system's installed fonts.
 *
 * On macOS this enumerates families via CoreText (`CTFontManagerCopyAvailableFontFamilyNames`) and
 * materializes a flat sfnt byte stream on demand by reconstructing the font's tables through
 * CoreText (which works even for `.ttc`/`.dfont` members). Faces within a family are scored against
 * the requested weight/style/stretch, so bold and italic resolve to the real designed face. All
 * families report \ref FontSource::System.
 *
 * On non-Apple platforms this is a stub: it enumerates nothing and loads nothing, so the catalog
 * still compiles and behaves (embedded fonts only).
 */
class SystemFontProvider : public FontFamilyProvider {
public:
  SystemFontProvider() = default;

  std::vector<FontFamilyInfo> families() const override;
  bool hasFamily(std::string_view family) const override;
  FontFaceAvailability availability(std::string_view family,
                                    const FontFaceRequest&) const override {
    return {.state = hasFamily(family) ? FontAssetState::Ready : FontAssetState::Unavailable,
            .format = FontFileFormat::Sfnt};
  }
  std::vector<uint8_t> loadFamilyData(std::string_view family,
                                      const FontFaceRequest& request) const override;

  /// Returns true if this build enumerates real system fonts (i.e. macOS), false for the stub.
  static bool isSupported();

  /// Maximum materialized sfnt byte size for one installed system font face (64 MiB, matching
  /// FontManager's default loaded-font budget and WOFF/WOFF2 sfnt ceilings).
  static constexpr size_t kMaximumMaterializedSfntBytes = 64u * 1024u * 1024u;

  /**
   * Compute the total 4-byte-aligned sfnt byte size for a set of table lengths, returning
   * `std::nullopt` if the table list is empty, exceeds `fonts::kMaximumSfntTables`, overflows
   * `size_t` or `uint32_t` sfnt offsets/lengths, or exceeds @p maximumSfntBytes.
   */
  static std::optional<size_t> ComputeBoundedSfntSize(
      std::span<const size_t> tableSizes, size_t maximumSfntBytes = kMaximumMaterializedSfntBytes);

private:
  /// Lazily enumerate + cache the system family names (canonical, display-cased).
  const std::vector<std::string>& enumeratedFamilies() const;

  mutable OnceFlag enumeratedOnce_;
  mutable std::vector<std::string> familyNames_;

  /// Lowercased copies of \ref familyNames_, built in the same enumeration, so \ref hasFamily is a
  /// hash lookup rather than a scan of every installed family. Text layout asks once per
  /// unresolved family per span, and the installed-family count is set by the host, not the
  /// document.
  mutable std::unordered_set<std::string> familyNamesLower_;
};

}  // namespace donner::svg
