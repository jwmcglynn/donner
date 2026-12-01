#pragma once
/// @file

#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "donner/base/EcsRegistry_fwd.h"
#include "donner/base/RcString.h"
#include "donner/svg/SVGDocumentHandle.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/resources/ImageResource.h"

namespace donner::svg {
class GifFrameDecoder;
}  // namespace donner::svg

namespace donner::svg::components {

/// Optional decoded-animation cache hook invoked before a family-budget reservation.
struct DecodedImageCacheReclaimer {
  /// Reclaim inactive decoded images until requiredBytes can be admitted, when possible.
  using Callback = void (*)(Registry& registry, std::size_t requiredBytes);
  Callback callback = nullptr;  ///< Registered inactive-image reclamation callback.
};

/// A decoded image waiting for enough recoverable document-family capacity.
struct DeferredDecodedImageComponent {
  RcString href;                  ///< Image reference whose decode was deferred.
  std::size_t requiredBytes = 0;  ///< Exact decoded RGBA bytes required for admission.
};

/**
 * Parameters for the \ref xml_image element.
 */
struct ImageComponent {
  /// URI to the image resource, which can either be a file path, URL, or data URL (e.g.
  /// "data:image/png;base64,...").
  RcString href;
};

/// Owns a decoded-raster reservation from a shared document-family budget.
class DecodedImageReservation {
public:
  /// Reserve bytes before decoding or copying pixels; null means admission was refused.
  /// @param family Shared budget owning the reservation.
  /// @param bytes Maximum decoded bytes to reserve.
  static std::shared_ptr<DecodedImageReservation> Create(
      std::shared_ptr<DocumentResourceFamilyBudget> family, std::size_t bytes) {
    if (!family || !family->reserve(DocumentResourceFamilyBudget::Kind::DecodedImage, bytes)) {
      return nullptr;
    }
    return std::shared_ptr<DecodedImageReservation>(
        new DecodedImageReservation(std::move(family), bytes));
  }

  /**
   * Reserve bytes when they fit, without latching the family budget on a refusal; see
   * DocumentResourceFamilyBudget::tryReserve. Null means the bytes do not fit.
   * @param family Shared budget owning the reservation.
   * @param bytes Bytes to reserve.
   */
  static std::shared_ptr<DecodedImageReservation> TryCreate(
      std::shared_ptr<DocumentResourceFamilyBudget> family, std::size_t bytes) {
    if (!family || !family->tryReserve(DocumentResourceFamilyBudget::Kind::DecodedImage, bytes)) {
      return nullptr;
    }
    return std::shared_ptr<DecodedImageReservation>(
        new DecodedImageReservation(std::move(family), bytes));
  }

  ~DecodedImageReservation() {
    family_->release(DocumentResourceFamilyBudget::Kind::DecodedImage, bytes_);
  }
  DecodedImageReservation(const DecodedImageReservation&) = delete;
  DecodedImageReservation& operator=(const DecodedImageReservation&) = delete;

  /// Release unused decoder allowance after the actual pixel buffer is known.
  /// @param bytes Actual retained pixel count in bytes; must not exceed the reservation.
  void shrinkTo(std::size_t bytes) {
    assert(bytes <= bytes_);
    family_->release(DocumentResourceFamilyBudget::Kind::DecodedImage, bytes_ - bytes);
    bytes_ = bytes;
  }

  /// Reserve independent storage for a deep copy of the owned pixels.
  std::shared_ptr<DecodedImageReservation> duplicate() const { return Create(family_, bytes_); }

  /// Reserve independent storage when it fits, without latching the family budget on refusal.
  std::shared_ptr<DecodedImageReservation> duplicateNonLatching() const {
    return TryCreate(family_, bytes_);
  }

  /// Shared document-family budget backing this reservation.
  const std::shared_ptr<DocumentResourceFamilyBudget>& family() const { return family_; }

private:
  DecodedImageReservation(std::shared_ptr<DocumentResourceFamilyBudget> family, std::size_t bytes)
      : family_(std::move(family)), bytes_(bytes) {}
  std::shared_ptr<DocumentResourceFamilyBudget> family_;
  std::size_t bytes_;
};

/**
 * Per-element playback state for an animated GIF `<image>`, owned by \ref LoadedImageComponent.
 * The incremental decoder is created lazily on the first draw past frame 0 and destroyed before
 * releasing its document-family byte reservation.
 */
struct GifPlaybackState {
  GifPlaybackState();
  ~GifPlaybackState();
  GifPlaybackState(const GifPlaybackState&) = delete;
  GifPlaybackState& operator=(const GifPlaybackState&) = delete;
  GifPlaybackState(GifPlaybackState&&) noexcept;
  GifPlaybackState& operator=(GifPlaybackState&&) noexcept;

  /// Destroy the incremental decoder while its family-budget reservation is still held.
  void resetDecoder();

  std::shared_ptr<DocumentResourceFamilyBudget> familyBudget;
  std::shared_ptr<DecodedImageReservation> decoderReservation;
  std::unique_ptr<GifFrameDecoder> decoder;
  std::size_t playableFrameCount = 0;
  std::size_t displayedFrame = 0;
  bool caughtUp = true;
  bool decoderRefused = false;
};

/**
 * Loaded raster image resource, created from a \ref ImageComponent when the href references a
 * raster image (PNG, JPEG, GIF).
 */
struct LoadedImageComponent {
  LoadedImageComponent();
  /// Store a decoded image with a fresh revision for cache invalidation.
  /// @param loadedImage Decoded image payload to own.
  /// @param reservation Optional shared-family reservation acquired before decoding.
  /// @param animationReservation Optional non-latching reservation for animated-GIF index bytes.
  /// @param familyBudget Optional shared family budget for lazy incremental decoder allocation.
  explicit LoadedImageComponent(
      ImageResource loadedImage, std::shared_ptr<DecodedImageReservation> reservation = nullptr,
      std::shared_ptr<DecodedImageReservation> animationReservation = nullptr,
      std::shared_ptr<DocumentResourceFamilyBudget> familyBudget = nullptr);

  /// Destroy playback decoder and pixel storage while their reservations are still held.
  ~LoadedImageComponent();

  /// Copy pixels only after reserving independent storage; refused copies contain no image.
  /// @param other Image to copy, including its existing family-budget policy.
  LoadedImageComponent(const LoadedImageComponent& other);
  /// Replace the image with a separately budgeted copy.
  /// @param other Image to copy.
  LoadedImageComponent& operator=(const LoadedImageComponent& other);
  /// Transfer pixels and their reservations without an additional charge.
  /// @param other Image whose storage is transferred.
  LoadedImageComponent(LoadedImageComponent&& other) noexcept;
  /// Replace pixels by transferring their existing reservations.
  /// @param other Image whose storage is transferred.
  LoadedImageComponent& operator=(LoadedImageComponent&& other) noexcept;

  /// Monotonic identity for the current decoded image payload.
  std::uint64_t revision() const { return revision_; }

  /// Mark a direct mutation of the decoded image payload.
  void markImageModified() { revision_ = NextRevision(); }

  /// Mutable access to animated-GIF playback state for this image element.
  GifPlaybackState& gifPlayback() { return playback_; }
  /// Read-only access to animated-GIF playback state for this image element.
  const GifPlaybackState& gifPlayback() const { return playback_; }

  std::optional<ImageResource> image;  //!< Loaded image resource.

private:
  static std::uint64_t NextRevision() {
    static std::atomic<std::uint64_t> nextRevision{1};
    return nextRevision.fetch_add(1, std::memory_order_relaxed);
  }

  std::uint64_t revision_ = 0;
  std::shared_ptr<DecodedImageReservation> reservation_;
  std::shared_ptr<DecodedImageReservation> animationReservation_;
  GifPlaybackState playback_;
};

/**
 * Loaded SVG sub-document, created from a \ref ImageComponent when the href references an SVG
 * file (`image/svg+xml`). Stores the shared internal document handle used by \ref SVGDocument.
 */
struct LoadedSVGImageComponent {
  SVGDocumentHandle subDocument;  //!< Parsed external SVG sub-document handle.
};

/**
 * Loaded external SVG sub-document referenced by a `<use>` element. When a `<use>` element's
 * href points to an external SVG file, the document is loaded via \ref SubDocumentCache and
 * stored here as an \ref SVGDocumentHandle for rendering as a nested sub-document.
 */
struct ExternalUseComponent {
  SVGDocumentHandle subDocument;  //!< Parsed external SVG sub-document handle.

  /// Fragment identifier within the external document (e.g., "elementId" from
  /// "file.svg#elementId"). Empty if the whole document is referenced.
  RcString fragment;
};

}  // namespace donner::svg::components
