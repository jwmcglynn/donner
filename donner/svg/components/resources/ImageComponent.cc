#include "donner/svg/components/resources/ImageComponent.h"

#include <utility>

#include "donner/svg/resources/GifAnimation.h"

namespace donner::svg::components {

GifPlaybackState::GifPlaybackState() = default;

GifPlaybackState::~GifPlaybackState() {
  resetDecoder();
}

GifPlaybackState::GifPlaybackState(GifPlaybackState&&) noexcept = default;

GifPlaybackState& GifPlaybackState::operator=(GifPlaybackState&& other) noexcept {
  if (this != &other) {
    resetDecoder();
    familyBudget = std::move(other.familyBudget);
    decoderReservation = std::move(other.decoderReservation);
    decoder = std::move(other.decoder);
    playableFrameCount = other.playableFrameCount;
    displayedFrame = other.displayedFrame;
    caughtUp = other.caughtUp;
    decoderRefused = other.decoderRefused;
  }
  return *this;
}

void GifPlaybackState::resetDecoder() {
  decoder.reset();
  decoderReservation.reset();
}

LoadedImageComponent::LoadedImageComponent() : revision_(NextRevision()) {}

LoadedImageComponent::LoadedImageComponent(
    ImageResource loadedImage, std::shared_ptr<DecodedImageReservation> reservation,
    std::shared_ptr<DecodedImageReservation> animationReservation,
    std::shared_ptr<DocumentResourceFamilyBudget> familyBudget)
    : image(std::move(loadedImage)),
      revision_(NextRevision()),
      reservation_(std::move(reservation)),
      animationReservation_(std::move(animationReservation)) {
  playback_.familyBudget = std::move(familyBudget);
  if (!playback_.familyBudget && reservation_) {
    playback_.familyBudget = reservation_->family();
  }
  if (image && image->animation) {
    playback_.playableFrameCount = image->animation->frames().size();
  }
}

LoadedImageComponent::~LoadedImageComponent() {
  playback_.resetDecoder();
  image.reset();
  animationReservation_.reset();
  reservation_.reset();
}

LoadedImageComponent::LoadedImageComponent(const LoadedImageComponent& other)
    : revision_(other.revision_) {
  if (other.reservation_) {
    reservation_ = other.reservation_->duplicate();
    if (!reservation_) {
      return;
    }
  }
  image = other.image;
  playback_.familyBudget = other.playback_.familyBudget;
  playback_.displayedFrame = other.playback_.displayedFrame;
  if (other.animationReservation_) {
    animationReservation_ = other.animationReservation_->duplicateNonLatching();
    if (!animationReservation_ && image) {
      image->animation.reset();
    }
  }
  if (image && image->animation) {
    playback_.playableFrameCount = other.playback_.playableFrameCount > 0
                                       ? other.playback_.playableFrameCount
                                       : image->animation->frames().size();
  }
}

LoadedImageComponent& LoadedImageComponent::operator=(const LoadedImageComponent& other) {
  if (this != &other) {
    LoadedImageComponent copy(other);
    *this = std::move(copy);
  }
  return *this;
}

LoadedImageComponent::LoadedImageComponent(LoadedImageComponent&& other) noexcept = default;

LoadedImageComponent& LoadedImageComponent::operator=(LoadedImageComponent&& other) noexcept {
  if (this != &other) {
    playback_.resetDecoder();
    image.reset();
    animationReservation_.reset();
    reservation_.reset();

    revision_ = other.revision_;
    reservation_ = std::move(other.reservation_);
    animationReservation_ = std::move(other.animationReservation_);
    image = std::move(other.image);
    playback_ = std::move(other.playback_);
  }
  return *this;
}

}  // namespace donner::svg::components
