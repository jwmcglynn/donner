#pragma once
/// @file

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>

#include "donner/base/EcsRegistry_fwd.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"

namespace donner::svg::components {

/** Bounds dynamic payload retained while parsing one untrusted SVG document. */
class ParsedPayloadResourceBudget {
public:
  /// Independently attributed parsed payload categories.
  enum class Category {
    Attribute,      ///< Parsed XML attribute representations.
    Stylesheet,     ///< Parsed stylesheet representations.
    ProjectedText,  ///< SVG text projected from the XML tree.
  };

  /// Local ceiling for all retained parsed payloads.
  struct Limits {
    /// Maximum aggregate bytes retained across payload categories.
    std::size_t maximumRetainedBytes = 64 * 1024 * 1024;
  };

  /// Current category bytes and cumulative admission failures.
  struct SecurityStats {
    std::size_t retainedBytes = 0;         ///< Aggregate payload bytes currently reserved.
    std::size_t attributeBytes = 0;        ///< Bytes attributed to XML attributes.
    std::size_t stylesheetBytes = 0;       ///< Bytes attributed to stylesheets.
    std::size_t projectedTextBytes = 0;    ///< Bytes attributed to projected SVG text.
    std::size_t rejectedReservations = 0;  ///< Number of failed or unrepresentable requests.
    bool rejected = false;                 ///< Whether any request was rejected.
  };

  ParsedPayloadResourceBudget() = default;
  /// Current local retained-byte ceiling for recovery-policy checks.
  std::size_t maximumRetainedBytes() const { return limits_.maximumRetainedBytes; }

  /// Owning identity of the shared family envelope used by this local budget.
  std::shared_ptr<DocumentResourceFamilyBudget> familyBudget() const { return family_; }

  /// Create a payload budget with a local ceiling and optional shared family budget.
  /// @param limits Local retained-byte limit.
  /// @param family Shared document resource budget, or null for local accounting only.
  explicit ParsedPayloadResourceBudget(
      Limits limits, std::shared_ptr<DocumentResourceFamilyBudget> family = nullptr)
      : limits_(limits), family_(std::move(family)) {}
  ~ParsedPayloadResourceBudget() {
    if (family_) {
      family_->release(DocumentResourceFamilyBudget::Kind::ParsedPayload, stats_.retainedBytes);
    }
  }

  ParsedPayloadResourceBudget(const ParsedPayloadResourceBudget&) = delete;
  ParsedPayloadResourceBudget& operator=(const ParsedPayloadResourceBudget&) = delete;
  /// Transfer reservations without releasing the shared family's retained bytes.
  /// @param other Budget whose reservations are moved into this object.
  ParsedPayloadResourceBudget(ParsedPayloadResourceBudget&& other) noexcept
      : limits_(other.limits_),
        stats_(other.stats_),
        family_(std::move(other.family_)),
        reservations_(std::move(other.reservations_)) {
    other.stats_.retainedBytes = 0;
    other.stats_.attributeBytes = 0;
    other.stats_.stylesheetBytes = 0;
    other.stats_.projectedTextBytes = 0;
  }
  ParsedPayloadResourceBudget& operator=(ParsedPayloadResourceBudget&&) = delete;

  /// Return whether replacing one entity/category reservation would fit the local envelope.
  bool canReserve(Entity entity, std::size_t bytes, Category category) const {
    const std::size_t index = static_cast<std::size_t>(category);
    if (index >= reservations_.size()) {
      return false;
    }
    const std::size_t previous = reservedBytes(reservations_[index], entity);
    if (previous > stats_.retainedBytes) {
      return false;
    }
    const std::size_t retainedWithoutPrevious = stats_.retainedBytes - previous;
    if (retainedWithoutPrevious > limits_.maximumRetainedBytes ||
        bytes > limits_.maximumRetainedBytes - retainedWithoutPrevious) {
      return false;
    }
    if (bytes <= previous) {
      return true;
    }
    const std::size_t additional = bytes - previous;
    return family_ == nullptr ||
           family_->canReserve(DocumentResourceFamilyBudget::Kind::ParsedPayload, additional);
  }

  /// Atomically replace one entity/category reservation.
  bool reserve(Entity entity, std::size_t bytes, Category category) {
    if (!canReserve(entity, bytes, category)) {
      recordRejection();
      return false;
    }

    const std::size_t index = static_cast<std::size_t>(category);
    auto& categoryReservations = reservations_[index];
    const std::size_t previous = reservedBytes(categoryReservations, entity);
    if (bytes > previous) {
      const std::size_t additional = bytes - previous;
      if (family_ &&
          !family_->reserve(DocumentResourceFamilyBudget::Kind::ParsedPayload, additional)) {
        recordRejection();
        return false;
      }
      stats_.retainedBytes += additional;
      categoryBytes(category) += additional;
    } else {
      const std::size_t released = previous - bytes;
      stats_.retainedBytes -= released;
      categoryBytes(category) -= released;
      if (family_) {
        family_->release(DocumentResourceFamilyBudget::Kind::ParsedPayload, released);
      }
    }

    if (bytes == 0) {
      categoryReservations.erase(entity);
    } else {
      categoryReservations.insert_or_assign(entity, bytes);
    }
    return true;
  }

  /// Release every parsed-payload reservation owned by one entity.
  void release(Entity entity) {
    for (std::size_t index = 0; index < reservations_.size(); ++index) {
      auto& categoryReservations = reservations_[index];
      if (auto it = categoryReservations.find(entity); it != categoryReservations.end()) {
        const std::size_t bytes = it->second;
        stats_.retainedBytes -= bytes;
        categoryBytes(static_cast<Category>(index)) -= bytes;
        if (family_) {
          family_->release(DocumentResourceFamilyBudget::Kind::ParsedPayload, bytes);
        }
        categoryReservations.erase(it);
      }
    }
  }

  /// Add an unowned reservation for callers whose payload has no document entity.
  bool reserve(std::size_t bytes, Category category) {
    if (stats_.retainedBytes > limits_.maximumRetainedBytes ||
        bytes > limits_.maximumRetainedBytes - stats_.retainedBytes ||
        (family_ && !family_->reserve(DocumentResourceFamilyBudget::Kind::ParsedPayload, bytes))) {
      ++stats_.rejectedReservations;
      stats_.rejected = true;
      return false;
    }

    stats_.retainedBytes += bytes;
    switch (category) {
      case Category::Attribute: stats_.attributeBytes += bytes; break;
      case Category::Stylesheet: stats_.stylesheetBytes += bytes; break;
      case Category::ProjectedText: stats_.projectedTextBytes += bytes; break;
    }
    return true;
  }

  /// Record a rejected representation whose size cannot safely be expressed or retained.
  void recordRejection() {
    ++stats_.rejectedReservations;
    stats_.rejected = true;
  }

  /// Current category accounting and cumulative rejection state.
  const SecurityStats& securityStats() const { return stats_; }

  /// Reservation entries examined by reservation lookups so far, so a test can check that the
  /// lookup cost per element does not grow with the document.
  [[nodiscard]] std::uint64_t lookupProbesForTesting() const { return lookupProbes_; }

  /// Estimate dynamic representation bytes retained by parsed SVG attributes.
  static std::optional<std::size_t> estimateAttributeBytes(std::size_t sourceBytes,
                                                           std::size_t attributeCount) {
    constexpr std::size_t kBytesPerSourceByte = 64;
    constexpr std::size_t kBytesPerAttribute = 128;
    constexpr std::size_t kMaximum = std::numeric_limits<std::size_t>::max();
    if (sourceBytes > kMaximum / kBytesPerSourceByte) {
      return std::nullopt;
    }
    const std::size_t valueBytes = sourceBytes * kBytesPerSourceByte;
    if (attributeCount > (kMaximum - valueBytes) / kBytesPerAttribute) {
      return std::nullopt;
    }
    return valueBytes + attributeCount * kBytesPerAttribute;
  }

  /// Estimate dynamic bytes retained for projected text or stylesheet source content.
  static std::optional<std::size_t> estimateProjectedContentBytes(std::size_t contentBytes,
                                                                  std::size_t chunkCount) {
    constexpr std::size_t kEstimatedBytesPerChunk = 64;
    constexpr std::size_t kMaximum = std::numeric_limits<std::size_t>::max();
    if (chunkCount > kMaximum / kEstimatedBytesPerChunk) {
      return std::nullopt;
    }
    const std::size_t chunkBytes = chunkCount * kEstimatedBytesPerChunk;
    if (contentBytes > kMaximum - chunkBytes) {
      return std::nullopt;
    }
    return contentBytes + chunkBytes;
  }

  /// Estimate total retained payload bytes for a parsed stylesheet and its selector caches.
  static std::optional<std::size_t> estimateStylesheetBytes(std::size_t projectedSourceBytes,
                                                            std::size_t componentValues,
                                                            std::size_t declarations,
                                                            std::size_t rules,
                                                            std::size_t selectorCacheBytes) {
    constexpr std::size_t kEstimatedBytesPerComponentValue = 64;
    constexpr std::size_t kEstimatedBytesPerDeclaration = 128;
    constexpr std::size_t kEstimatedBytesPerRule = 128;
    constexpr std::size_t kMaximum = std::numeric_limits<std::size_t>::max();
    if (componentValues > kMaximum / kEstimatedBytesPerComponentValue ||
        declarations > kMaximum / kEstimatedBytesPerDeclaration ||
        rules > kMaximum / kEstimatedBytesPerRule) {
      return std::nullopt;
    }
    std::size_t total = projectedSourceBytes;
    const auto addChecked = [&](std::size_t value) {
      if (value > kMaximum - total) {
        return false;
      }
      total += value;
      return true;
    };
    if (!addChecked(componentValues * kEstimatedBytesPerComponentValue) ||
        !addChecked(declarations * kEstimatedBytesPerDeclaration) ||
        !addChecked(rules * kEstimatedBytesPerRule) || !addChecked(selectorCacheBytes)) {
      return std::nullopt;
    }
    return total;
  }

  /// Conservative pre-parse bound for raw CSS plus all parser-retained representations.
  static std::optional<std::size_t> estimateStylesheetPreflightBytes(
      std::size_t sourceBytes, std::size_t projectedSourceBytes) {
    // Every retained component value, declaration, and rule needs at least one source byte, but a
    // single string token may contain most of a stylesheet (notably an embedded font data URL).
    // The CSS parser independently caps those structural objects, so cap their conservative
    // representation allowance rather than multiplying opaque payload bytes without bound.
    constexpr std::size_t kMaximumRepresentationBytesPerSourceByte = 512;
    constexpr std::size_t kMaximumParsedRepresentationBytes = 8 * 1024 * 1024;
    constexpr std::size_t kMaximum = std::numeric_limits<std::size_t>::max();
    const std::size_t representationBytes =
        sourceBytes > kMaximumParsedRepresentationBytes / kMaximumRepresentationBytesPerSourceByte
            ? kMaximumParsedRepresentationBytes
            : sourceBytes * kMaximumRepresentationBytesPerSourceByte;
    if (projectedSourceBytes > kMaximum - representationBytes) {
      return std::nullopt;
    }
    return projectedSourceBytes + representationBytes;
  }

private:
  /// One reservation per element with parsed attributes, so lookups must not scan the table.
  using Reservations = std::unordered_map<Entity, std::size_t>;

  std::size_t reservedBytes(const Reservations& reservations, Entity entity) const {
    if (reservations.bucket_count() != 0) {
      lookupProbes_ += reservations.bucket_size(reservations.bucket(entity));
    }
    const auto it = reservations.find(entity);
    return it != reservations.end() ? it->second : 0;
  }

  std::size_t& categoryBytes(Category category) {
    switch (category) {
      case Category::Attribute: return stats_.attributeBytes;
      case Category::Stylesheet: return stats_.stylesheetBytes;
      case Category::ProjectedText: return stats_.projectedTextBytes;
    }
    return stats_.retainedBytes;
  }

  Limits limits_;
  SecurityStats stats_;
  std::shared_ptr<DocumentResourceFamilyBudget> family_;
  std::array<Reservations, 3> reservations_;
  mutable std::uint64_t lookupProbes_ = 0;
};

}  // namespace donner::svg::components
