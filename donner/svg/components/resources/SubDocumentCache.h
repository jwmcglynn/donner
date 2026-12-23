#pragma once
/// @file

#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "donner/base/ParseDiagnostic.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/svg/SVGDocumentHandle.h"

namespace donner::svg::components {

class SubDocumentAdmission;

/**
 * Cache for parsed SVG sub-documents referenced by `<image>` or `<use>` elements.
 *
 * Default sub-document parsing uses \ref ProcessingMode::SecureStatic, which blocks external
 * fetching. Nested data resources also pass shared family admission and bounded cycle checks.
 *
 * This stores \ref SVGDocumentHandle values, which are the same shared internal state used by
 * \ref SVGDocument's by-value facade.
 */
class SubDocumentCache {
public:
  /// Local admission ceilings, also tightening the family when bound to a resource registry.
  /// Entity and parsed-payload admission snapshots include the original root.
  struct Limits {
    size_t maximumDocuments = 64;                 ///< Distinct cached documents.
    size_t maximumParseAttempts = 128;            ///< Parse attempts, including failures.
    size_t maximumAggregateEntities = 32 * 1024;  ///< Root plus cached sub-document entities.
    size_t maximumAggregatePayloadBytes =
        64 * 1024 * 1024;  ///< Root plus cached parsed-payload bytes.
  };

  /// Observed cache size, parse work, and admission failures.
  struct SecurityStats {
    size_t parseAttempts = 0;      ///< Parse attempts charged to this cache.
    size_t documents = 0;          ///< Successfully cached sub-documents.
    size_t entities = 0;           ///< Aggregate entities in cached sub-documents.
    size_t payloadBytes = 0;       ///< Aggregate retained parsed-payload bytes.
    size_t negativeCacheHits = 0;  ///< Negative-cache or reject-all short-circuits.
    bool rejected = false;         ///< Whether an admission limit rejected a request.
  };

  /**
   * Callback type for parsing SVG content into a document. Called by \ref getOrParse when the URL
   * is not cached. Should return an \ref SVGDocumentHandle on success, or `std::nullopt` on
   * failure.
   */
  using ParseCallback = std::function<std::optional<SVGDocumentHandle>(
      const std::vector<uint8_t>& svgContent, ParseWarningSink& warningSink)>;

  /// Constructor.
  SubDocumentCache() = default;
  /// Create a cache with caller-selected document and parse limits.
  /// @param limits Admission limits for referenced sub-documents.
  explicit SubDocumentCache(Limits limits) : limits_(limits) {}

  /// Destructor.
  ~SubDocumentCache() = default;

  // Non-copyable, movable.
  SubDocumentCache(const SubDocumentCache&) = delete;
  SubDocumentCache& operator=(const SubDocumentCache&) = delete;
  /// Move constructor.
  SubDocumentCache(SubDocumentCache&&) = default;
  /// Move assignment operator.
  SubDocumentCache& operator=(SubDocumentCache&&) = default;

  /**
   * Get a previously cached sub-document, or parse and cache a new one from raw SVG bytes.
   *
   * If the URL is already being loaded (circular reference), returns `std::nullopt`.
   *
   * @param resolvedUrl The resolved URL used as the cache key.
   * @param svgContent Raw SVG document bytes to parse if not already cached.
   * @param parseCallback Callback to parse SVG content into a document.
   * @param warningSink Sink to collect parse warnings.
   * @return Cached document-state handle, or `std::nullopt` on failure.
   */
  std::optional<SVGDocumentHandle> getOrParse(const RcString& resolvedUrl,
                                              const std::vector<uint8_t>& svgContent,
                                              const ParseCallback& parseCallback,
                                              ParseWarningSink& warningSink);

  /**
   * Get a previously cached sub-document by URL.
   *
   * @param resolvedUrl The resolved URL to look up.
   * @return Cached document-state handle, or `std::nullopt` if not found.
   */
  std::optional<SVGDocumentHandle> get(const RcString& resolvedUrl) const;

  /// Return true if a document is cached for the URL, without checking whether it may be used.
  bool contains(const RcString& resolvedUrl) const { return cache_.contains(resolvedUrl); }

  /// Record a failed fetch or parse so the URL is not retried.
  void rememberFailure(const RcString& resolvedUrl);

  /// Return true when the URL has a negative cache entry.
  bool isRejected(const RcString& resolvedUrl) const;

  /// Clear failed-URL entries when the application replaces its resource loader.
  void clearFailures();

  /// Returns true if the given URL is currently being loaded (for recursion detection).
  bool isLoading(const RcString& resolvedUrl) const;

  /// Returns the number of cached sub-documents.
  size_t size() const { return cache_.size(); }

  /// Include root-document entities in the aggregate retained-node envelope.
  void setRootEntityCount(size_t count) { rootEntityCount_ = count; }

  /// Include root-document parsed payload in the aggregate retained-payload envelope.
  void setRootPayloadBytes(size_t count) { rootPayloadBytes_ = count; }

  /// Bind production resource admission to this registry and its requesting families.
  /// @param registry Registry owning this cache.
  bool bindFamily(Registry& registry);

  /// Current parse, cache, and rejection counters.
  const SecurityStats& securityStats() const { return securityStats_; }

  /// \ref SubDocumentAdmission::fingerprint of \p document, or empty when unbound.
  /// @param document A document this cache admitted.
  std::vector<uint64_t> admissionFingerprint(const SVGDocumentHandle& document) const;

  /// Number of times an already cached document was re-admitted to the resource family, which
  /// walks its whole retained resource graph.
  size_t cachedDocumentAdmissions() const { return cachedDocumentAdmissions_; }

private:
  friend class SubDocumentAdmission;
  std::shared_ptr<SubDocumentAdmission> admission_;
  bool familyBound_ = false;

  static constexpr size_t kMaximumRejectedEntries = 256;

  bool acceptsCachedDocument(const SVGDocumentHandle& document) const;
  bool admissionAvailable() const;
  bool candidateFits(size_t entityCount, size_t payloadBytes) const;

  /// Cached sub-documents keyed by resolved URL.
  std::unordered_map<RcString, SVGDocumentHandle> cache_;

  /// URLs currently being loaded, used to detect circular references.
  std::unordered_set<RcString> loading_;

  /// URLs whose fetch or parse failed.
  std::unordered_set<RcString> rejected_;

  /// True after the bounded negative cache fills, rejecting every uncached URL.
  bool rejectAll_ = false;

  Limits limits_;
  SecurityStats securityStats_;
  size_t rootEntityCount_ = 0;
  size_t rootPayloadBytes_ = 0;
  mutable size_t cachedDocumentAdmissions_ = 0;
};

}  // namespace donner::svg::components
