#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/svg/core/FontStretch.h"
#include "donner/svg/core/FontStyle.h"

namespace donner::svg {

/**
 * Where a font family in the \ref donner::svg::FontCatalog "FontCatalog" originates.
 *
 * The picker groups families by source, and resolution prefers `Bundled` over `System`
 * (see \ref donner::svg::FontCatalog "FontCatalog" and \ref donner::svg::FontManager
 * "FontManager").
 */
enum class FontSource {
  Bundled,  //!< Bundled with the build (curated fonts supplied by the application package).
  System,   //!< Discovered from the host OS (CoreText on macOS; none on other platforms).
};

/// Whether the bytes of a `src` entry of an `@font-face` rule can be used as a font.
enum class FontSourceVerdict {
  Font,      ///< The bytes load as a font.
  NotAFont,  ///< The bytes do not load as a font in this build.
  Unknown,   ///< A font limit is used up, so the bytes could not be checked.
};

/// Ostream output operator for \ref FontSourceVerdict.
inline std::ostream& operator<<(std::ostream& os, FontSourceVerdict verdict) {
  switch (verdict) {
    case FontSourceVerdict::Font: return os << "Font";
    case FontSourceVerdict::NotAFont: return os << "NotAFont";
    case FontSourceVerdict::Unknown: return os << "Unknown";
  }
  return os << "FontSourceVerdict(" << static_cast<int>(verdict) << ")";
}

/**
 * Coarse style bucket for a font family, used to give the picker variety and (later) to inform
 * generic-family fallback. Best-effort: `Unknown` is used when a provider cannot classify a
 * family.
 */
enum class FontCategory {
  SansSerif,
  Serif,
  Monospace,
  Display,
  Handwriting,
  Unknown,
};

/// One entry in the font catalog: a family name plus how it was discovered and classified.
struct FontFamilyInfo {
  std::string family;                             //!< Display name and CSS `font-family` match key.
  FontSource source = FontSource::Bundled;        //!< Origin (bundled vs system).
  FontCategory category = FontCategory::Unknown;  //!< Best-effort style bucket.

  /// Equality (used by tests).
  bool operator==(const FontFamilyInfo& other) const {
    return family == other.family && source == other.source && category == other.category;
  }
};

/**
 * Which face inside a family a `font-family` lookup wants, taken from the element's computed CSS
 * font properties.
 *
 * A family is a *set* of faces, not one file: "Helvetica" covers Regular, Bold, Oblique, and Bold
 * Oblique. Providers must honour this or `font-weight: bold` silently renders as regular.
 *
 * @see https://www.w3.org/TR/css-fonts-4/#font-matching-algorithm
 */
struct FontFaceRequest {
  int weight = 400;                           //!< CSS `font-weight`, 100-900 (700 = bold).
  FontStyle style = FontStyle::Normal;        //!< CSS `font-style`.
  FontStretch stretch = FontStretch::Normal;  //!< CSS `font-stretch`.

  /// Equality comparison.
  bool operator==(const FontFaceRequest& other) const = default;
};

/// Ostream output operator, so test failures print the requested face instead of an opaque struct.
inline std::ostream& operator<<(std::ostream& os, const FontFaceRequest& request) {
  return os << "FontFaceRequest(weight=" << request.weight << ", style=" << request.style
            << ", stretch=" << request.stretch << ")";
}

/// Encoded file format, independently of transport and consumer decoding state.
enum class FontFileFormat { Unknown, Sfnt, Woff2 };

/// Availability of encoded bytes. Looking this up never starts a request.
enum class FontAssetState { Unavailable, Absent, Queued, Fetching, Ready, Failed };

/// Nonblocking metadata for a face. Empty contentId preserves legacy synchronous providers.
struct FontFaceAvailability {
  /// Current availability of the shared encoded bytes.
  FontAssetState state = FontAssetState::Unavailable;
  /// Encoded file format, independent of transport state.
  FontFileFormat format = FontFileFormat::Unknown;
  /// Opaque encoded-content identity; empty for legacy synchronous providers.
  std::string contentId;
  /// Generation of the encoded content for cache invalidation.
  uint64_t contentGeneration = 0;
  /// Expected encoded payload length in bytes.
  size_t encodedBytes = 0;
  /// Expected decoded font payload length in bytes.
  size_t decodedBytes = 0;

  /**
   * Compare two face-availability snapshots.
   * @param other Snapshot to compare.
   * @return True when every availability field matches.
   */
  bool operator==(const FontFaceAvailability& other) const = default;
};

/// State of one consumer's resolution, distinct from the availability of shared encoded bytes.
enum class FontFaceLoadState { WaitingForBytes, WaitingForAdmission, Resolving, Loaded, Failed };

/// What can make a deferred face eligible again. Consumer budgets are independent of the shared
/// catalog decode slot; releasing another consumer's slot cannot repair retained-byte pressure.
enum class FontFaceWaitReason { None, SharedDecodeSlot, RetainedBudget };

/// Copyable dependency record suitable for handing off before a temporary document is destroyed.
struct FontFaceDependency {
  /// Requested CSS family name.
  std::string family;
  /// Requested weight, style, and stretch.
  FontFaceRequest request;
  /// Shared encoded-byte availability observed for this request.
  FontFaceAvailability availability;
  /// Current resolution state for this consumer.
  FontFaceLoadState state = FontFaceLoadState::WaitingForBytes;
  /// Reason admission is deferred or failed, if one applies.
  FontFaceWaitReason waitReason = FontFaceWaitReason::None;
  /// Consumer retained-budget revision used to recheck eligibility.
  uint64_t consumerBudgetRevision = 0;

  /**
   * Compare two consumer dependency snapshots.
   * @param other Dependency to compare.
   * @return True when every dependency field matches.
   */
  bool operator==(const FontFaceDependency& other) const = default;
};

/// Diagnostic output for dependency-bearing test failures and application logs.
inline std::ostream& operator<<(std::ostream& os, const FontFaceAvailability& availability) {
  return os << "FontFaceAvailability(state=" << static_cast<int>(availability.state)
            << ", format=" << static_cast<int>(availability.format)
            << ", contentId=" << availability.contentId
            << ", generation=" << availability.contentGeneration
            << ", encodedBytes=" << availability.encodedBytes
            << ", decodedBytes=" << availability.decodedBytes << ")";
}

/**
 * Print a dependency for diagnostic output.
 * @param os Stream receiving the diagnostic.
 * @param dependency Dependency to print.
 * @return The output stream.
 */
inline std::ostream& operator<<(std::ostream& os, const FontFaceDependency& dependency) {
  return os << "FontFaceDependency(family=" << dependency.family << ", " << dependency.request
            << ", " << dependency.availability << ", state=" << static_cast<int>(dependency.state)
            << ", waitReason=" << static_cast<int>(dependency.waitReason)
            << ", budgetRevision=" << dependency.consumerBudgetRevision << ")";
}

/// A reservation stays alive through the provider copy, decoder, and transfer into retained data.
class FontFaceLoadReservation {
public:
  virtual ~FontFaceLoadReservation() = default;
};

/// Nonblocking admission result. Synchronous custom providers need no reservation by default.
struct FontFaceAdmission {
  FontFaceLoadState state = FontFaceLoadState::Resolving;
  std::unique_ptr<FontFaceLoadReservation> reservation;
  FontFaceWaitReason waitReason = FontFaceWaitReason::None;
};

/**
 * Interface implemented by each font source (embedded, system) and by the aggregate \ref
 * donner::svg::FontCatalog "FontCatalog". Lets \ref donner::svg::FontManager "FontManager" resolve
 * a `font-family` name against providers without depending on the (potentially large) embedded font
 * bytes: the core engine sees only this interface, and the editor injects a concrete catalog.
 *
 * All lookups by family name are case-insensitive.
 */
class FontFamilyProvider {
public:
  virtual ~FontFamilyProvider() = default;

  /// List the families this provider can supply.
  virtual std::vector<FontFamilyInfo> families() const = 0;

  /**
   * Returns true if \p family is available.
   *
   * Matching must be case-insensitive: callers fold family names when they index them, so a
   * provider that compared case-sensitively would disagree with its own caller about which
   * families exist.
   *
   * It must also answer in constant or logarithmic time. Text layout asks once per unresolved
   * family per span, and the number of families a provider holds is set by the host rather than by
   * the document, so a linear scan of the provider's list turns one layout into work proportional
   * to spans times families times installed fonts. Providers that enumerate a list should build a
   * folded index alongside it rather than scanning it per call, and must not perform I/O or
   * re-enumerate the underlying font source here.
   *
   * @param family Font family name to test.
   * @return True when this provider can supply the family.
   */
  virtual bool hasFamily(std::string_view family) const = 0;

  /// Metadata only; the default preserves existing synchronous/system/custom providers.
  virtual FontFaceAvailability availability(std::string_view family, const FontFaceRequest&) const {
    return {.state = hasFamily(family) ? FontAssetState::Ready : FontAssetState::Unavailable};
  }

  /// Acquire product-wide copy/decode admission without blocking. Does not fetch missing bytes.
  virtual FontFaceAdmission tryAcquireFace(std::string_view, const FontFaceRequest&) const {
    return {};
  }

  /**
   * Load encoded font-file bytes (sfnt, or WOFF2 in a full-text consumer) for the face of \p family
   * that best matches \p request, or an empty vector if the family is unavailable.
   *
   * Providers that only hold a single file per family return it for every request, which means
   * bold and italic render as regular for those families - see \ref EmbeddedFontProvider.
   *
   * The returned bytes are suitable for `FontManager::loadFontData()` when its feature tier
   * supports that format. They are not necessarily raw sfnt and must not be passed directly to
   * an SFNT-only consumer such as an ImGui TTF loader.
   *
   * A synchronous provider whose load cost grows with the font's size should poll \ref
   * ScopedFontLoadInterruption::Requested and may return an empty vector once it is true.
   *
   * @param family Family name to load (case-insensitive).
   * @param request Face within the family to prefer.
   */
  virtual std::vector<uint8_t> loadFamilyData(std::string_view family,
                                              const FontFaceRequest& request) const = 0;
};

/**
 * Lets the calling thread abandon provider font loads that are no longer wanted.
 *
 * Background work, such as rendering a font preview, installs one for its duration so that a
 * foreground render can preempt it even while it is inside a long \ref
 * FontFamilyProvider::loadFamilyData call. Install it only around work whose output is discarded
 * once the scope reports an interruption: an interrupted load resolves to a fallback face that
 * is not cached. An inner scope replaces the outer one until it ends.
 */
class ScopedFontLoadInterruption {
public:
  /**
   * Install \p interrupted as this thread's interruption check.
   *
   * @param interrupted Returns true once loads on this thread should stop; called only on this
   *   thread, while this scope is the innermost one.
   */
  explicit ScopedFontLoadInterruption(std::function<bool()> interrupted)
      : interrupted_(std::move(interrupted)), previous_(current_) {
    current_ = this;
  }

  /// Restore the enclosing scope, if any.
  ~ScopedFontLoadInterruption() { current_ = previous_; }

  ScopedFontLoadInterruption(const ScopedFontLoadInterruption&) = delete;
  ScopedFontLoadInterruption& operator=(const ScopedFontLoadInterruption&) = delete;

  /// Whether the innermost scope on this thread asks loads to stop. @return False with no scope.
  static bool Requested() {
    return current_ != nullptr && current_->interrupted_ && current_->interrupted_();
  }

private:
  static inline thread_local ScopedFontLoadInterruption* current_ = nullptr;
  std::function<bool()> interrupted_;
  ScopedFontLoadInterruption* previous_;
};

}  // namespace donner::svg
