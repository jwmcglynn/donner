#include "donner/svg/components/resources/GifPlayback.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/core/ProcessingMode.h"
#include "donner/svg/resources/GifAnimation.h"

namespace donner::svg::components {
namespace {

struct PlayableTimingSummary {
  std::uint64_t cycleDurationMs = 0;
  std::uint64_t prefixBeforeLastMs = 0;
  std::optional<std::uint64_t> finalHoldStartMs;
};

std::uint64_t SaturatingMul(std::uint64_t a, std::uint64_t b) {
  if (a == 0 || b == 0) {
    return 0;
  }
  if (a > std::numeric_limits<std::uint64_t>::max() / b) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return a * b;
}

std::uint64_t SaturatingAdd(std::uint64_t a, std::uint64_t b) {
  if (a > std::numeric_limits<std::uint64_t>::max() - b) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return a + b;
}

PlayableTimingSummary SummarizePlayableTiming(const GifAnimation& animation,
                                              std::size_t playableFrameCount) {
  PlayableTimingSummary summary;
  const auto& frames = animation.frames();
  const std::size_t count = std::min(playableFrameCount, frames.size());
  for (std::size_t i = 0; i < count; ++i) {
    if (i + 1 == count) {
      summary.prefixBeforeLastMs = summary.cycleDurationMs;
    }
    summary.cycleDurationMs = SaturatingAdd(summary.cycleDurationMs, frames[i].delayMs);
  }

  const std::optional<std::uint16_t> loopCount = animation.loopCount();
  if (loopCount.has_value() && *loopCount == 0) {
    return summary;
  }

  const std::uint64_t completedCycles =
      loopCount.has_value() ? static_cast<std::uint64_t>(*loopCount) : 0u;
  summary.finalHoldStartMs = SaturatingAdd(SaturatingMul(completedCycles, summary.cycleDurationMs),
                                           summary.prefixBeforeLastMs);
  return summary;
}

bool IsSecureStaticMode(const Registry& registry) {
  const auto* resources = registry.ctx().find<ResourceManagerContext>();
  return resources != nullptr && resources->processingMode() == ProcessingMode::SecureStatic;
}

bool IsAttachedImageEntity(const Registry& registry, Entity entity) {
  return IsEntityAttachedToDocument(registry, entity);
}

bool CanAnimateLoadedImage(const LoadedImageComponent& loaded) {
  return loaded.image.has_value() && loaded.image->animation != nullptr &&
         loaded.gifPlayback().playableFrameCount > 1 && !loaded.gifPlayback().decoderRefused;
}

bool EnsureDecoderReady(const std::shared_ptr<const GifAnimation>& animation,
                        GifPlaybackState& playback) {
  if (playback.decoder) {
    return true;
  }
  if (playback.decoderRefused) {
    return false;
  }

  std::shared_ptr<DecodedImageReservation> reservation;
  auto decoder = GifFrameDecoder::Create(animation, [&](std::size_t bytes) {
    if (!playback.familyBudget) {
      return true;
    }
    reservation = DecodedImageReservation::TryCreate(playback.familyBudget, bytes);
    return reservation != nullptr;
  });
  if (!decoder) {
    playback.decoderRefused = true;
    playback.caughtUp = true;
    return false;
  }

  playback.decoderReservation = std::move(reservation);
  playback.decoder = std::move(decoder);
  return true;
}

bool PositionDecoderAtOrBefore(GifFrameDecoder& decoder, std::size_t targetFrame,
                               std::size_t canvasBytes, std::size_t& decodedBytesThisDraw) {
  if (!decoder.currentFrame().has_value()) {
    if (!decoder.advance()) {
      return false;
    }
    decodedBytesThisDraw += canvasBytes;
    return true;
  }

  if (targetFrame < *decoder.currentFrame()) {
    decoder.restart();
    if (!decoder.advance()) {
      return false;
    }
    decodedBytesThisDraw += canvasBytes;
  }
  return true;
}

bool ShouldStopCatchUp(const GifFrameDecoder& decoder, std::size_t displayedFrame,
                       std::size_t decodedBytesThisDraw, std::size_t canvasBytes,
                       std::size_t maxDecodeBytesPerDraw) {
  if (decodedBytesThisDraw == 0 || *decoder.currentFrame() == displayedFrame) {
    return false;
  }
  return decodedBytesThisDraw > maxDecodeBytesPerDraw ||
         canvasBytes > maxDecodeBytesPerDraw - decodedBytesThisDraw;
}

void ApplyDecodedFrame(Registry& registry, Entity entity, std::size_t reachedFrame,
                       const std::vector<std::uint8_t>& canvas, bool markContentFrameDirty) {
  registry.patch<LoadedImageComponent>(entity, [&](LoadedImageComponent& comp) {
    if (comp.image && comp.image->data.size() == canvas.size()) {
      std::copy(canvas.begin(), canvas.end(), comp.image->data.begin());
    }
    comp.gifPlayback().displayedFrame = reachedFrame;
    comp.markImageModified();
  });
  if (markContentFrameDirty) {
    registry.get_or_emplace<DirtyFlagsComponent>(entity).mark(DirtyFlagsComponent::ContentFrame);
  }
}

bool AdvanceSingleImage(Registry& registry, Entity entity, double seconds,
                        std::size_t maxDecodeBytesPerDraw, bool markContentFrameDirty) {
  auto& loaded = registry.get<LoadedImageComponent>(entity);
  if (!CanAnimateLoadedImage(loaded)) {
    return false;
  }

  const std::shared_ptr<const GifAnimation> animation = loaded.image->animation;
  GifPlaybackState& playback = loaded.gifPlayback();
  std::size_t targetFrame = SelectGifFrame(*animation, playback.playableFrameCount, seconds);
  if (targetFrame == playback.displayedFrame) {
    playback.caughtUp = true;
    return false;
  }

  if (!EnsureDecoderReady(animation, playback)) {
    return false;
  }

  const std::size_t canvasBytes = loaded.image->data.size();
  std::size_t decodedBytesThisDraw = 0;
  if (!PositionDecoderAtOrBefore(*playback.decoder, targetFrame, canvasBytes,
                                 decodedBytesThisDraw)) {
    playback.playableFrameCount = std::max<std::size_t>(1, playback.decoder->playableFrameCount());
    playback.caughtUp = true;
    return false;
  }

  while (*playback.decoder->currentFrame() < targetFrame) {
    if (ShouldStopCatchUp(*playback.decoder, playback.displayedFrame, decodedBytesThisDraw,
                          canvasBytes, maxDecodeBytesPerDraw)) {
      break;
    }
    if (!playback.decoder->advance()) {
      playback.playableFrameCount =
          std::max<std::size_t>(1, playback.decoder->playableFrameCount());
      targetFrame = SelectGifFrame(*animation, playback.playableFrameCount, seconds);
      break;
    }
    decodedBytesThisDraw += canvasBytes;
  }

  const std::size_t reachedFrame = *playback.decoder->currentFrame();
  playback.caughtUp = (reachedFrame == targetFrame);
  if (reachedFrame == playback.displayedFrame) {
    return false;
  }

  ApplyDecodedFrame(registry, entity, reachedFrame, playback.decoder->canvas(),
                    markContentFrameDirty);
  return true;
}

}  // namespace

std::uint64_t ElapsedGifMilliseconds(double seconds) {
  if (!(seconds > 0.0) || !std::isfinite(seconds)) {
    return 0;
  }

  constexpr double kMaxExactDoubleMsSeconds = static_cast<double>(1ULL << 52) / 1000.0;
  if (seconds >= kMaxExactDoubleMsSeconds) {
    constexpr double kMaxUint64MsSeconds =
        static_cast<double>(std::numeric_limits<std::uint64_t>::max()) / 1000.0;
    if (seconds >= kMaxUint64MsSeconds) {
      return std::numeric_limits<std::uint64_t>::max();
    }
    return static_cast<std::uint64_t>(seconds * 1000.0);
  }

  std::uint64_t ms = static_cast<std::uint64_t>(std::floor(seconds * 1000.0));
  if (static_cast<double>(ms + 1) / 1000.0 <= seconds) {
    ++ms;
  } else if (ms > 0 && static_cast<double>(ms) / 1000.0 > seconds) {
    --ms;
  }
  return ms;
}

std::size_t SelectGifFrame(const GifAnimation& animation, std::size_t playableFrameCount,
                           double seconds) {
  const auto& frames = animation.frames();
  const std::size_t count = std::min(playableFrameCount, frames.size());
  if (count <= 1) {
    return 0;
  }

  const PlayableTimingSummary summary = SummarizePlayableTiming(animation, count);
  if (summary.cycleDurationMs == 0) {
    return 0;
  }

  const std::uint64_t elapsedMs = ElapsedGifMilliseconds(seconds);
  if (summary.finalHoldStartMs.has_value() && elapsedMs >= *summary.finalHoldStartMs) {
    return count - 1;
  }

  const std::uint64_t offsetInCycle = elapsedMs % summary.cycleDurationMs;
  std::uint64_t cumulativeMs = 0;
  for (std::size_t i = 0; i < count; ++i) {
    cumulativeMs += frames[i].delayMs;
    if (offsetInCycle < cumulativeMs) {
      return i;
    }
  }
  return count - 1;
}

std::optional<double> NextGifFrameTime(const GifAnimation& animation,
                                       std::size_t playableFrameCount, double seconds) {
  const auto& frames = animation.frames();
  const std::size_t count = std::min(playableFrameCount, frames.size());
  if (count <= 1) {
    return std::nullopt;
  }

  const PlayableTimingSummary summary = SummarizePlayableTiming(animation, count);
  if (summary.cycleDurationMs == 0) {
    return std::nullopt;
  }

  const std::uint64_t elapsedMs = ElapsedGifMilliseconds(seconds);
  if (summary.finalHoldStartMs.has_value() && elapsedMs >= *summary.finalHoldStartMs) {
    return std::nullopt;
  }

  const std::uint64_t cycleIndex = elapsedMs / summary.cycleDurationMs;
  const std::uint64_t offsetInCycle = elapsedMs % summary.cycleDurationMs;
  std::uint64_t cumulativeMs = 0;
  for (std::size_t i = 0; i < count; ++i) {
    cumulativeMs += frames[i].delayMs;
    if (offsetInCycle < cumulativeMs) {
      const std::uint64_t nextBoundaryMs =
          SaturatingAdd(SaturatingMul(cycleIndex, summary.cycleDurationMs), cumulativeMs);
      double nextSeconds = static_cast<double>(nextBoundaryMs) / 1000.0;
      if (std::isfinite(seconds) && nextSeconds <= seconds) {
        nextSeconds = std::nextafter(seconds, std::numeric_limits<double>::infinity());
      }
      return nextSeconds;
    }
  }
  return std::nullopt;
}

void MarkAnimatedImagesAtTime(Registry& registry, double seconds) {
  if (IsSecureStaticMode(registry)) {
    return;
  }

  for (auto view = registry.view<LoadedImageComponent>(); auto entity : view) {
    if (!IsAttachedImageEntity(registry, entity)) {
      continue;
    }
    const auto& loaded = view.get<LoadedImageComponent>(entity);
    if (!CanAnimateLoadedImage(loaded)) {
      continue;
    }
    const GifPlaybackState& playback = loaded.gifPlayback();
    const std::size_t targetFrame =
        SelectGifFrame(*loaded.image->animation, playback.playableFrameCount, seconds);
    if (!playback.caughtUp || targetFrame != playback.displayedFrame) {
      registry.get_or_emplace<DirtyFlagsComponent>(entity).mark(DirtyFlagsComponent::ContentFrame);
    }
  }
}

void RestartAnimatedImages(Registry& registry) {
  if (IsSecureStaticMode(registry)) {
    return;
  }

  for (auto view = registry.view<LoadedImageComponent>(); auto entity : view) {
    if (!IsAttachedImageEntity(registry, entity)) {
      continue;
    }
    auto& loaded = view.get<LoadedImageComponent>(entity);
    if (!CanAnimateLoadedImage(loaded)) {
      continue;
    }
    if (loaded.gifPlayback().displayedFrame != 0) {
      registry.get_or_emplace<DirtyFlagsComponent>(entity).mark(DirtyFlagsComponent::ContentFrame);
    } else {
      loaded.gifPlayback().caughtUp = true;
    }
  }
}

bool AdvanceAnimatedImagesForDraw(Registry& registry, double seconds,
                                  std::size_t maxDecodeBytesPerDraw, bool markContentFrameDirty) {
  if (IsSecureStaticMode(registry)) {
    return false;
  }

  bool anyChanged = false;
  for (auto view = registry.view<LoadedImageComponent>(); auto entity : view) {
    if (!IsAttachedImageEntity(registry, entity)) {
      continue;
    }
    if (AdvanceSingleImage(registry, entity, seconds, maxDecodeBytesPerDraw,
                           markContentFrameDirty)) {
      anyChanged = true;
    }
  }
  return anyChanged;
}

void ReMarkUncaughtAnimatedImages(Registry& registry) {
  if (IsSecureStaticMode(registry)) {
    return;
  }

  for (auto view = registry.view<LoadedImageComponent>(); auto entity : view) {
    if (!IsAttachedImageEntity(registry, entity)) {
      continue;
    }
    const auto& loaded = view.get<LoadedImageComponent>(entity);
    if (CanAnimateLoadedImage(loaded) && !loaded.gifPlayback().caughtUp) {
      registry.get_or_emplace<DirtyFlagsComponent>(entity).mark(DirtyFlagsComponent::ContentFrame);
    }
  }
}

std::optional<double> NextAnimatedImageFrameTime(const Registry& registry, double seconds) {
  if (IsSecureStaticMode(registry)) {
    return std::nullopt;
  }

  std::optional<double> earliest;
  for (auto view = registry.view<const LoadedImageComponent>(); auto entity : view) {
    if (!IsAttachedImageEntity(registry, entity)) {
      continue;
    }
    const auto& loaded = view.get<const LoadedImageComponent>(entity);
    if (!CanAnimateLoadedImage(loaded)) {
      continue;
    }
    if (!loaded.gifPlayback().caughtUp) {
      return seconds;
    }
    const std::optional<double> candidate = NextGifFrameTime(
        *loaded.image->animation, loaded.gifPlayback().playableFrameCount, seconds);
    if (candidate.has_value() && (!earliest.has_value() || *candidate < *earliest)) {
      earliest = *candidate;
    }
  }
  return earliest;
}

}  // namespace donner::svg::components
