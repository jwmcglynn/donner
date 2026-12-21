#pragma once
/// @file

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"

namespace donner::svg::components {

/** Owns computed-filter structural reservations and shared raster payload admission. */
class ComputedFilterResourceBudget {
public:
  /// Default ceiling for retained computed-filter structures and shared image pixels.
  static constexpr std::size_t kMaximumBytes = 16 * 1024 * 1024;

  /// Per-document computed-filter memory ceiling.
  struct Limits {
    /// Maximum retained bytes across structural reservations and live shared images.
    std::size_t maximumBytes = kMaximumBytes;
  };

  /// Create a budget with the default local limit and optional shared family budget.
  /// @param family Shared document resource budget, or null for local accounting only.
  explicit ComputedFilterResourceBudget(
      std::shared_ptr<DocumentResourceFamilyBudget> family = nullptr)
      : family_(std::move(family)) {}

  /// Create a budget with a caller-selected local limit and optional shared family budget.
  /// @param family Shared document resource budget, or null for local accounting only.
  /// @param limits Local retained-byte limit.
  ComputedFilterResourceBudget(std::shared_ptr<DocumentResourceFamilyBudget> family, Limits limits)
      : family_(std::move(family)), limits_(limits) {}
  ~ComputedFilterResourceBudget() { releaseFamilyBytes(structuralBytes_); }

  ComputedFilterResourceBudget(const ComputedFilterResourceBudget&) = delete;
  ComputedFilterResourceBudget& operator=(const ComputedFilterResourceBudget&) = delete;
  /// Transfer reservations and accounting without releasing the family's retained bytes.
  /// @param other Budget whose reservations are moved into this object.
  ComputedFilterResourceBudget(ComputedFilterResourceBudget&& other) noexcept
      : family_(std::move(other.family_)),
        structuralBytes_(other.structuralBytes_),
        sharedImageBytes_(
            std::exchange(other.sharedImageBytes_, std::make_shared<std::atomic<std::size_t>>(0))),
        sharedImageMaterializations_(other.sharedImageMaterializations_),
        sharedImageComparedBytes_(other.sharedImageComparedBytes_),
        rejected_(other.rejected_),
        limits_(other.limits_),
        reservations_(std::move(other.reservations_)),
        sharedImages_(std::move(other.sharedImages_)),
        nextSharedImagePruneThreshold_(other.nextSharedImagePruneThreshold_),
        lookupProbes_(other.lookupProbes_) {
    other.structuralBytes_ = 0;
  }
  ComputedFilterResourceBudget& operator=(ComputedFilterResourceBudget&&) = delete;

  /// Set the structural reservation for one entity; a smaller value releases the difference.
  /// @param entity Owner of the computed filter structure.
  /// @param bytes New retained structural-byte reservation for this entity.
  /// @return False if an increase exceeds either the local or shared family limit.
  bool reserve(Entity entity, std::size_t bytes) {
    const std::size_t previous = reservedBytes(entity);
    if (bytes <= previous) {
      const std::size_t released = previous - bytes;
      structuralBytes_ -= released;
      setReservation(entity, bytes);
      releaseFamilyBytes(released);
      return true;
    }
    if (rejected_) {
      return false;
    }

    const std::size_t additional = bytes - previous;
    if (!canReserveLocal(additional) ||
        (family_ &&
         !family_->reserve(DocumentResourceFamilyBudget::Kind::ComputedFilter, additional))) {
      rejected_ = true;
      return false;
    }
    structuralBytes_ += additional;
    setReservation(entity, bytes);
    return true;
  }

  /// Release an entity's structural reservation.
  /// @param entity Owner whose structural reservation is removed.
  void release(Entity entity) {
    recordReservationLookup(entity);
    if (const auto it = reservations_.find(entity); it != reservations_.end()) {
      const std::size_t bytes = it->second;
      reservations_.erase(it);
      structuralBytes_ -= bytes;
      releaseFamilyBytes(bytes);
    }
  }

  /**
   * Return one immutable copy of a loaded image, shared by every graph using the same source.
   *
   * The family reservation is captured by the allocation's deleter, so accounting remains live
   * until the final computed graph or render snapshot releases the pixels.
   *
   * @param sourceEntity Entity that owns the decoded image.
   * @param sourceRevision Monotonic identity of the decoded image payload.
   * @param sourcePixels Decoded straight-alpha RGBA pixels.
   * @return Shared immutable pixels, or null when admission fails.
   */
  std::shared_ptr<const std::vector<std::uint8_t>> shareImage(
      Entity sourceEntity, std::uint64_t sourceRevision,
      const std::vector<std::uint8_t>& sourcePixels) {
    if (sourcePixels.empty()) {
      return nullptr;
    }

    const SharedImageKey key{sourceEntity, sourceRevision, sourcePixels.size()};
    if (auto existing = lockSharedImage(key)) {
      return existing;
    }

    const std::size_t bytes = sourcePixels.size();
    if (rejected_ || !canReserveLocal(bytes) ||
        (family_ && !family_->reserve(DocumentResourceFamilyBudget::Kind::ComputedFilter, bytes))) {
      rejected_ = true;
      return nullptr;
    }

    auto pixels = makeSharedPixels(std::vector<std::uint8_t>(sourcePixels));
    upsertSharedImage(key, pixels);
    return pixels;
  }

  /**
   * Adopt a transient renderer-produced image after reserving its full retained lifetime.
   *
   * @param sourcePixels Tightly packed straight-alpha RGBA pixels.
   * @return Shared immutable pixels, or null when admission fails.
   */
  std::shared_ptr<const std::vector<std::uint8_t>> adoptImage(
      std::vector<std::uint8_t>&& sourcePixels) {
    if (sourcePixels.empty()) {
      return nullptr;
    }

    const std::size_t bytes = sourcePixels.size();
    if (rejected_ || !canReserveLocal(bytes) ||
        (family_ && !family_->reserve(DocumentResourceFamilyBudget::Kind::ComputedFilter, bytes))) {
      rejected_ = true;
      return nullptr;
    }

    return makeSharedPixels(std::move(sourcePixels));
  }

  /**
   * Admit a transient renderer-produced image that lives outside this budget, such as a GPU
   * texture, under the same limits as \ref adoptImage.
   *
   * @param bytes Bytes the image occupies, charged until the returned token is released.
   * @return Token that holds the charge, or null when admission fails.
   */
  std::shared_ptr<const void> admitExternalImage(std::size_t bytes) {
    if (bytes == 0 || rejected_ || !canReserveLocal(bytes) ||
        (family_ && !family_->reserve(DocumentResourceFamilyBudget::Kind::ComputedFilter, bytes))) {
      rejected_ = true;
      return nullptr;
    }
    ++sharedImageMaterializations_;
    return std::make_shared<FamilyReservation>(family_, sharedImageBytes_, bytes);
  }

  /// Current structural bytes plus live shared image bytes retained by this budget.
  std::size_t retainedBytes() const { return structuralBytes_ + currentSharedImageBytes(); }
  /// Number of shared image payloads materialized through this budget.
  std::size_t sharedImageMaterializations() const { return sharedImageMaterializations_; }
  /// Reserved diagnostic counter for shared-image byte comparisons; currently remains zero.
  std::size_t sharedImageComparedBytes() const { return sharedImageComparedBytes_; }
  /// Whether an admission exceeded a local or shared resource limit.
  bool rejected() const { return rejected_; }
  /// Configured local retained-byte limit.
  const Limits& limits() const { return limits_; }

  /// Reservation and shared-image entries examined by budget lookups so far, so tests can check
  /// that per-filter lookup cost does not grow linearly with the document.
  [[nodiscard]] std::uint64_t lookupProbesForTesting() const { return lookupProbes_; }

private:
  static constexpr std::size_t kInitialSharedImagePruneThreshold = 64;

  struct FamilyReservation {
    FamilyReservation(std::shared_ptr<DocumentResourceFamilyBudget> family,
                      std::shared_ptr<std::atomic<std::size_t>> localSharedBytes, std::size_t bytes)
        : family(std::move(family)), localSharedBytes(std::move(localSharedBytes)), bytes(bytes) {
      if (this->localSharedBytes) {
        this->localSharedBytes->fetch_add(bytes, std::memory_order_relaxed);
      }
    }
    ~FamilyReservation() {
      if (localSharedBytes) {
        localSharedBytes->fetch_sub(bytes, std::memory_order_relaxed);
      }
      if (family) {
        family->release(DocumentResourceFamilyBudget::Kind::ComputedFilter, bytes);
      }
    }
    std::shared_ptr<DocumentResourceFamilyBudget> family;
    std::shared_ptr<std::atomic<std::size_t>> localSharedBytes;
    std::size_t bytes = 0;
  };

  struct SharedImageKey {
    Entity entity = entt::null;
    std::uint64_t revision = 0;
    std::size_t size = 0;
    bool operator==(const SharedImageKey&) const = default;
  };

  struct SharedImageKeyHash {
    std::size_t operator()(const SharedImageKey& key) const noexcept {
      std::size_t hash = std::hash<Entity>{}(key.entity);
      hash ^= std::hash<std::uint64_t>{}(key.revision) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
      hash ^= std::hash<std::size_t>{}(key.size) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
      return hash;
    }
  };

  using Reservations = std::unordered_map<Entity, std::size_t>;
  using SharedImages =
      std::unordered_map<SharedImageKey, std::weak_ptr<const std::vector<std::uint8_t>>,
                         SharedImageKeyHash>;

  std::size_t currentSharedImageBytes() const {
    return sharedImageBytes_ ? sharedImageBytes_->load(std::memory_order_relaxed) : 0;
  }

  void recordReservationLookup(Entity entity) const {
    if (reservations_.bucket_count() != 0) {
      lookupProbes_ += reservations_.bucket_size(reservations_.bucket(entity));
    }
  }

  std::size_t reservedBytes(Entity entity) const {
    recordReservationLookup(entity);
    const auto it = reservations_.find(entity);
    return it != reservations_.end() ? it->second : 0;
  }

  void setReservation(Entity entity, std::size_t bytes) {
    recordReservationLookup(entity);
    if (bytes == 0) {
      reservations_.erase(entity);
    } else {
      reservations_.insert_or_assign(entity, bytes);
    }
  }

  std::shared_ptr<const std::vector<std::uint8_t>> lockSharedImage(const SharedImageKey& key) {
    if (sharedImages_.bucket_count() != 0) {
      lookupProbes_ += sharedImages_.bucket_size(sharedImages_.bucket(key));
    }
    const auto it = sharedImages_.find(key);
    if (it == sharedImages_.end()) {
      return nullptr;
    }
    if (std::shared_ptr<const std::vector<std::uint8_t>> pixels = it->second.lock()) {
      return pixels;
    }
    sharedImages_.erase(it);
    return nullptr;
  }

  void upsertSharedImage(const SharedImageKey& key,
                         const std::shared_ptr<const std::vector<std::uint8_t>>& pixels) {
    if (sharedImages_.size() >= nextSharedImagePruneThreshold_) {
      std::erase_if(sharedImages_, [this](const auto& entry) {
        ++lookupProbes_;
        return entry.second.expired();
      });
      nextSharedImagePruneThreshold_ =
          std::max<std::size_t>(kInitialSharedImagePruneThreshold, sharedImages_.size() * 2);
    }
    if (sharedImages_.bucket_count() != 0) {
      lookupProbes_ += sharedImages_.bucket_size(sharedImages_.bucket(key));
    }
    sharedImages_.insert_or_assign(key, pixels);
  }

  bool canReserveLocal(std::size_t additional) const {
    const std::size_t retained = retainedBytes();
    return retained <= limits_.maximumBytes && additional <= limits_.maximumBytes - retained;
  }

  std::shared_ptr<const std::vector<std::uint8_t>> makeSharedPixels(
      std::vector<std::uint8_t>&& sourcePixels) {
    const std::size_t bytes = sourcePixels.size();
    auto familyReservation = std::make_shared<FamilyReservation>(family_, sharedImageBytes_, bytes);
    auto pixels = std::shared_ptr<const std::vector<std::uint8_t>>(
        new std::vector<std::uint8_t>(std::move(sourcePixels)),
        [reservation =
             std::move(familyReservation)](const std::vector<std::uint8_t>* value) mutable {
          delete value;
          reservation.reset();
        });
    ++sharedImageMaterializations_;
    return pixels;
  }

  void releaseFamilyBytes(std::size_t bytes) {
    if (family_) {
      family_->release(DocumentResourceFamilyBudget::Kind::ComputedFilter, bytes);
    }
  }

  std::shared_ptr<DocumentResourceFamilyBudget> family_;
  std::size_t structuralBytes_ = 0;
  std::shared_ptr<std::atomic<std::size_t>> sharedImageBytes_ =
      std::make_shared<std::atomic<std::size_t>>(0);
  std::size_t sharedImageMaterializations_ = 0;
  std::size_t sharedImageComparedBytes_ = 0;
  bool rejected_ = false;
  Limits limits_;
  Reservations reservations_;
  SharedImages sharedImages_;
  std::size_t nextSharedImagePruneThreshold_ = kInitialSharedImagePruneThreshold;
  mutable std::uint64_t lookupProbes_ = 0;
};

}  // namespace donner::svg::components
