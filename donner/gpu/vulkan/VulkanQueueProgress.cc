#include "donner/gpu/vulkan/VulkanQueueProgress.h"

#include <algorithm>
#include <format>
#include <utility>

namespace donner::gpu::vulkan {

std::ostream& operator<<(std::ostream& os, const VulkanQueueProgressMarker& marker) {
  return os << "queue#" << marker.queueOrdinal << " device=" << marker.deviceId
            << " serial=" << marker.submissionSerial
            << " command_buffer=" << marker.commandBufferIndex;
}

VulkanQueueProgress::VulkanQueueProgress(const VulkanApi& api, VkDevice device)
    : api_(api), device_(device), lastProgress_(std::chrono::steady_clock::now()) {}

VulkanQueueProgress::~VulkanQueueProgress() {
  for (VkEvent event : free_) {
    api_.vkDestroyEvent(device_, event, nullptr);
  }
  for (const PendingEvent& pending : pending_) {
    api_.vkDestroyEvent(device_, pending.event, nullptr);
  }
}

Result<VkEvent> VulkanQueueProgress::acquire() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!free_.empty()) {
    const VkEvent event = free_.back();
    free_.pop_back();
    return event;
  }
  VkEventCreateInfo info = {};
  info.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
  VkEvent event = VK_NULL_HANDLE;
  if (const VkResult result = api_.vkCreateEvent(device_, &info, nullptr, &event);
      result != VK_SUCCESS) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("vkCreateEvent failed with {}", VkResultToString(result))};
  }
  return event;
}

void VulkanQueueProgress::releaseUnsubmitted(std::span<const VkEvent> events) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (VkEvent event : events) {
    // Reset in case the queue ran the work anyway: a submission the driver reported lost is
    // drained before its objects come back, and that work may have set its events.
    (void)api_.vkResetEvent(device_, event);
    free_.push_back(event);
  }
}

void VulkanQueueProgress::noteSubmitted(std::span<const VkEvent> events, uint64_t deviceId,
                                        uint64_t submissionSerial) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (pending_.empty()) {
    // Nothing tracked was outstanding, so a stall in this work is measured from now rather than
    // from progress long before it. Work that sets no event starts the clock too: it is still
    // work a wait may be waiting for.
    noteProgressLocked();
  }
  for (std::size_t index = 0; index < events.size(); ++index) {
    pending_.push_back(PendingEvent{
        events[index], VulkanQueueProgressMarker{nextQueueOrdinal_++, deviceId, submissionSerial,
                                                 static_cast<uint32_t>(index)}});
  }
}

void VulkanQueueProgress::retire(std::span<const VkEvent> events,
                                 VulkanQueueRetirement retirement) {
  if (events.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  for (VkEvent event : events) {
    const std::optional<VulkanQueueProgressMarker> marker = removePendingLocked(event);
    if (marker && retirement == VulkanQueueRetirement::Completed) {
      noteCompletedLocked(PendingEvent{event, *marker});
    } else if (marker) {
      if (!lastLossRetired_ || marker->queueOrdinal > lastLossRetired_->queueOrdinal) {
        lastLossRetired_ = *marker;
      }
      ++lossRetiredCount_;
    }
    // The submission that set it has completed, so no pending command buffer refers to it.
    (void)api_.vkResetEvent(device_, event);
    free_.push_back(event);
  }
}

std::chrono::steady_clock::time_point VulkanQueueProgress::observe() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (size_t i = 0; i < pending_.size();) {
    if (api_.vkGetEventStatus(device_, pending_[i].event) == VK_EVENT_SET) {
      noteCompletedLocked(pending_[i]);
      pending_[i] = pending_.back();
      pending_.pop_back();
    } else {
      ++i;
    }
  }
  return lastProgress_;
}

VulkanQueueProgressSnapshot VulkanQueueProgress::snapshot() {
  (void)observe();
  std::lock_guard<std::mutex> lock(mutex_);
  const auto first = std::ranges::min_element(
      pending_, {}, [](const PendingEvent& pending) { return pending.marker.queueOrdinal; });
  return VulkanQueueProgressSnapshot{
      .lastCompleted = lastCompleted_,
      .firstPending = first != pending_.end()
                          ? std::optional<VulkanQueueProgressMarker>(first->marker)
                          : std::nullopt,
      .lastLossRetired = lastLossRetired_,
      .pendingCount = pending_.size(),
      .lossRetiredCount = lossRetiredCount_,
  };
}

void VulkanQueueProgress::noteCompletedLocked(const PendingEvent& pending) {
  if (!lastCompleted_ || pending.marker.queueOrdinal > lastCompleted_->queueOrdinal) {
    lastCompleted_ = pending.marker;
  }
  noteProgressLocked();
}

std::optional<VulkanQueueProgressMarker> VulkanQueueProgress::removePendingLocked(VkEvent event) {
  const auto found = std::ranges::find(pending_, event, &PendingEvent::event);
  if (found == pending_.end()) {
    return std::nullopt;
  }
  const VulkanQueueProgressMarker marker = found->marker;
  *found = pending_.back();
  pending_.pop_back();
  return marker;
}

std::chrono::steady_clock::time_point VulkanQueueProgress::now() {
  std::lock_guard<std::mutex> lock(mutex_);
  return nowLocked();
}

void VulkanQueueProgress::setClockForTest(
    std::function<std::chrono::steady_clock::time_point()> clock) {
  std::lock_guard<std::mutex> lock(mutex_);
  clockForTest_ = std::move(clock);
  noteProgressLocked();
}

std::chrono::steady_clock::time_point VulkanQueueProgress::nowLocked() const {
  return clockForTest_ ? clockForTest_() : std::chrono::steady_clock::now();
}

void VulkanQueueProgress::noteProgressLocked() {
  lastProgress_ = nowLocked();
}

std::ostream& operator<<(std::ostream& os, FenceProgressWaitEnd value) {
  switch (value) {
    case FenceProgressWaitEnd::Signalled: return os << "Signalled";
    case FenceProgressWaitEnd::Stalled: return os << "Stalled";
    case FenceProgressWaitEnd::RootLost: return os << "RootLost";
    case FenceProgressWaitEnd::Failed: return os << "Failed";
  }
  return os << "Unknown";
}

namespace {

using Clock = std::chrono::steady_clock;

/// Longest single native wait between looks for progress and for a declared loss.
constexpr std::chrono::nanoseconds kStepInterval = std::chrono::milliseconds(10);

/// One native wait for every fence in \p fences, for up to \p timeout.
/// @param api Entry points. @param device Device the fences belong to.
/// @param fences Fences to wait for. @param timeout Longest to wait.
VkResult WaitForAllFences(const VulkanApi& api, VkDevice device, std::span<const VkFence> fences,
                          std::chrono::nanoseconds timeout) {
  return api.vkWaitForFences(device, static_cast<uint32_t>(fences.size()), fences.data(), VK_TRUE,
                             static_cast<uint64_t>(timeout.count()));
}

/// How a wait ends on a native result that is not a timeout. @param result Native result.
FenceProgressWaitEnd EndForAnsweredWait(VkResult result) {
  return result == VK_SUCCESS ? FenceProgressWaitEnd::Signalled : FenceProgressWaitEnd::Failed;
}

/// Whether a loss has been declared over the root. @param rootLoss Loss condition, or null.
bool RootDeclaredLost(const DeviceLostState* rootLoss) {
  return rootLoss != nullptr && rootLoss->lost.load(std::memory_order_acquire);
}

/// Time left before the queue has gone \p stallBound without progress, or zero once it has.
/// Looks for progress first. Without a progress record, the bound runs from \p waitStart.
/// @param progress Progress of the queue, or null. @param waitStart When the wait began.
/// @param stallBound Longest the queue may go without progress.
std::chrono::nanoseconds TimeUntilStalled(VulkanQueueProgress* progress,
                                          Clock::time_point waitStart, Clock::duration stallBound) {
  const Clock::time_point progressAt = progress != nullptr ? progress->observe() : waitStart;
  const Clock::time_point now = progress != nullptr ? progress->now() : Clock::now();
  return std::max(
      std::chrono::nanoseconds::zero(),
      std::chrono::duration_cast<std::chrono::nanoseconds>(progressAt + stallBound - now));
}

/// Waits for \p fences in steps of at most \ref kStepInterval, looking for progress and for a
/// declared loss between steps; see \ref WaitForFencesWhileQueueProgresses.
FenceProgressWait WaitInSteps(const VulkanApi& api, VkDevice device,
                              std::span<const VkFence> fences, VulkanQueueProgress* progress,
                              const DeviceLostState* rootLoss, Clock::duration stallBound,
                              const std::function<void()>& stepHook) {
  const Clock::time_point waitStart = Clock::now();
  for (;;) {
    const std::chrono::nanoseconds remaining = TimeUntilStalled(progress, waitStart, stallBound);
    // A step of zero still asks once, so a fence that has signalled is never reported stalled.
    const std::chrono::nanoseconds step = std::min(remaining, kStepInterval);
    const VkResult result = WaitForAllFences(api, device, fences, step);
    if (result != VK_TIMEOUT) {
      return {EndForAnsweredWait(result), result};
    }
    if (stepHook) {
      stepHook();
    }
    if (RootDeclaredLost(rootLoss)) {
      return {FenceProgressWaitEnd::RootLost, result};
    }
    // When the bound ran out on this step, look once more: progress seen during it moves the
    // deadline, and only a queue that has still not progressed is stalled.
    if (remaining <= step &&
        TimeUntilStalled(progress, waitStart, stallBound) == std::chrono::nanoseconds::zero()) {
      return {FenceProgressWaitEnd::Stalled, result};
    }
  }
}

}  // namespace

FenceProgressWait WaitForFencesWhileQueueProgresses(const VulkanApi& api, VkDevice device,
                                                    std::span<const VkFence> fences,
                                                    VulkanQueueProgress* progress,
                                                    const DeviceLostState* rootLoss,
                                                    std::chrono::steady_clock::duration stallBound,
                                                    const std::function<void()>& stepHook) {
  if (fences.empty()) {
    return {FenceProgressWaitEnd::Signalled, VK_SUCCESS};
  }
  const Clock::duration bound = std::max(stallBound, Clock::duration::zero());
  if (progress != nullptr || rootLoss != nullptr) {
    return WaitInSteps(api, device, fences, progress, rootLoss, bound, stepHook);
  }
  // Nothing to look at between steps, so one wait for the whole bound does the same.
  const VkResult result = WaitForAllFences(api, device, fences, bound);
  return {result == VK_TIMEOUT ? FenceProgressWaitEnd::Stalled : EndForAnsweredWait(result),
          result};
}

}  // namespace donner::gpu::vulkan
