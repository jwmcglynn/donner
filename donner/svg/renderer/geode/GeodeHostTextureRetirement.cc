#include "donner/svg/renderer/geode/GeodeHostTextureRetirement.h"

#include <algorithm>
#include <utility>

namespace donner::geode {

gpu::Texture HostTextureLease::reclaimTexture() {
  if (!retired()) {
    return gpu::Texture();
  }
  std::lock_guard lock(mutex_);
  return std::move(texture_);
}

std::shared_ptr<HostTextureLoan> GeodeHostTextureRetirement::Lend(
    const std::shared_ptr<GeodeHostTextureRetirement>& self, gpu::Texture texture,
    std::shared_ptr<HostTextureLease> lease) {
  auto loan = std::make_shared<HostTextureLoan>();
  loan->texture = std::move(texture);
  loan->lease = std::move(lease);
  loan->retirement = self;
  std::lock_guard lock(self->mutex_);
  std::erase_if(self->live_,
                [](const std::weak_ptr<HostTextureLoan>& live) { return live.expired(); });
  self->live_.push_back(loan);
  return loan;
}

void GeodeHostTextureRetirement::release(std::shared_ptr<HostTextureLoan> loan) {
  std::lock_guard lock(mutex_);
  if (!loan->lease->retired()) {
    released_.push_back(std::move(loan));
  }
}

void GeodeHostTextureRetirement::retireCompleted(uint64_t lastSubmittedSerial,
                                                 uint64_t completedSerial) {
  std::lock_guard lock(mutex_);
  // Every submission that sampled a released loan was made before it was released, so it is at or
  // before the last submission now.
  for (std::shared_ptr<HostTextureLoan>& loan : released_) {
    fenced_.push_back(Fenced{std::move(loan), lastSubmittedSerial});
  }
  released_.clear();
  std::erase_if(fenced_, [&](Fenced& fenced) {
    if (fenced.serial > completedSerial) {
      return false;
    }
    finishLocked(*fenced.loan);
    return true;
  });
}

void GeodeHostTextureRetirement::retireAll() {
  std::lock_guard lock(mutex_);
  for (const std::weak_ptr<HostTextureLoan>& live : live_) {
    if (std::shared_ptr<HostTextureLoan> loan = live.lock()) {
      finishLocked(*loan);
    }
  }
  live_.clear();
  for (const std::shared_ptr<HostTextureLoan>& loan : released_) {
    finishLocked(*loan);
  }
  released_.clear();
  for (const Fenced& fenced : fenced_) {
    finishLocked(*fenced.loan);
  }
  fenced_.clear();
}

void GeodeHostTextureRetirement::notifyRetired() {
  std::vector<std::shared_ptr<HostTextureLease>> leases;
  {
    std::lock_guard lock(mutex_);
    leases.swap(toNotify_);
  }
  for (const std::shared_ptr<HostTextureLease>& lease : leases) {
    std::function<void()> onRetired;
    {
      std::lock_guard leaseLock(lease->mutex_);
      onRetired = std::exchange(lease->onRetired_, {});
    }
    if (onRetired) {
      onRetired();
    }
  }
}

bool GeodeHostTextureRetirement::hasPending() const {
  std::lock_guard lock(mutex_);
  return !released_.empty() || !fenced_.empty() || !toNotify_.empty();
}

bool GeodeHostTextureRetirement::hasAwaitingSubmissions() const {
  std::lock_guard lock(mutex_);
  return !released_.empty() || !fenced_.empty();
}

GeodeHostTextureRetirement::Counts GeodeHostTextureRetirement::countsForTesting() const {
  std::lock_guard lock(mutex_);
  const auto outstanding = static_cast<std::size_t>(
      std::count_if(live_.begin(), live_.end(), [](const std::weak_ptr<HostTextureLoan>& weak) {
        const std::shared_ptr<HostTextureLoan> loan = weak.lock();
        return loan != nullptr && !loan->lease->retired();
      }));
  return Counts{outstanding, released_.size() + fenced_.size(), toNotify_.size()};
}

void GeodeHostTextureRetirement::finishLocked(HostTextureLoan& loan) {
  HostTextureLease& lease = *loan.lease;
  if (lease.retired()) {
    return;
  }
  {
    std::lock_guard leaseLock(lease.mutex_);
    lease.texture_ = std::move(loan.texture);
  }
  lease.retired_.store(true, std::memory_order_release);
  toNotify_.push_back(loan.lease);
}

}  // namespace donner::geode
