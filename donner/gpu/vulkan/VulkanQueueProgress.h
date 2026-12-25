#pragma once
/// @file
/// \c donner::gpu::vulkan::VulkanQueueProgress - when the one queue every runtime device over a
/// Vulkan root submits to last finished work, and fence waits that give up only when it stops.

#include <vulkan/vulkan.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <ostream>
#include <span>
#include <vector>

#include "donner/gpu/DeviceLost.h"
#include "donner/gpu/GpuResult.h"
#include "donner/gpu/vulkan/VulkanLoader.h"

namespace donner::gpu::vulkan {

/// Identity of one command buffer in the shared Vulkan queue's accepted order.
struct VulkanQueueProgressMarker {
  uint64_t queueOrdinal = 0;        ///< Root-wide command-buffer order, starting at one.
  uint64_t deviceId = 0;            ///< Process-unique runtime device, or zero for internal work.
  uint64_t submissionSerial = 0;    ///< Runtime submission serial, or zero for internal work.
  uint32_t commandBufferIndex = 0;  ///< Zero-based index within that submission.

  bool operator==(const VulkanQueueProgressMarker&) const = default;
};

/// Ostream output operator. @param os Output stream. @param marker Marker to print.
std::ostream& operator<<(std::ostream& os, const VulkanQueueProgressMarker& marker);

/// Bounded evidence of normally completed, pending, and loss-retired queue work.
struct VulkanQueueProgressSnapshot {
  /// Highest queue ordinal observed to complete normally.
  std::optional<VulkanQueueProgressMarker> lastCompleted;
  /// Oldest submitted event lacking normal-completion observation or retirement.
  std::optional<VulkanQueueProgressMarker> firstPending;
  /// Highest queue ordinal retired after loss without normal completion evidence.
  std::optional<VulkanQueueProgressMarker> lastLossRetired;
  /// Submitted events lacking normal-completion observation or retirement.
  std::size_t pendingCount = 0;
  uint64_t lossRetiredCount = 0;  ///< Events removed without normal completion evidence.
};

/// Why accepted queue work is safe to stop tracking.
enum class VulkanQueueRetirement : uint8_t {
  Completed,   ///< Its event was set or its fence completed normally.
  DeviceLost,  ///< Loss proves the work cannot execute again, not that it completed.
};

/**
 * When the one queue every runtime device over a Vulkan root submits to last made progress.
 *
 * Work on that queue completes in order, so a submission completes only after everything queued
 * ahead of it, other devices' work included. A wait for it therefore judges a hang by whether the
 * queue is still finishing work, not by a budget for the whole backlog, and not by its own
 * device's completions alone, which a sibling's long work ahead of it would hold back.
 *
 * Each ordinary command buffer and staged texture upload a runtime device submits ends by setting
 * an event taken from here, and an event seen set is a command buffer finished. The queue last
 * made progress when an event was last seen set, or when work was submitted while none of the
 * tracked work was outstanding, which starts the clock. That includes work that sets no event,
 * such as a swapchain's frame handover, so a wait for it is not judged by progress from long
 * before it was submitted. A single command buffer that runs longer than a wait's bound is
 * therefore indistinguishable from a hang. Work that sets no event never counts as outstanding,
 * though: each submission made while only such work is outstanding starts the clock again, so a
 * hang in it is caught up to one bound after the last such submission rather than after the hang
 * began.
 *
 * Progress is timed when it is seen, not when it happened: an event is seen when a wait or
 * \ref observe looks, or when its submission completes and its device gives it back. Command
 * buffers that finished while nothing looked therefore count as progress at the next look, and
 * the first wait after such a stretch can run for up to its whole bound from that look even when
 * the queue stopped earlier. A wait that keeps looking sees each one within a step.
 *
 * Events are pooled. Observing an event set removes it from pending evidence, but its submission
 * retains the event until fence retirement returns it to the pool. Every event is destroyed with
 * this object, which the root destroys before its device. Thread-safe: each device over the root
 * reaches it from its own thread.
 */
class VulkanQueueProgress {
public:
  /**
   * @param api Entry points of the root's device; outlives this object.
   * @param device The root's device; outlives this object.
   */
  VulkanQueueProgress(const VulkanApi& api, VkDevice device);

  /// Destroys every event. No submission that sets one may still be pending.
  ~VulkanQueueProgress();

  VulkanQueueProgress(const VulkanQueueProgress&) = delete;
  VulkanQueueProgress& operator=(const VulkanQueueProgress&) = delete;
  VulkanQueueProgress(VulkanQueueProgress&&) = delete;
  VulkanQueueProgress& operator=(VulkanQueueProgress&&) = delete;

  /// An unset event for a command buffer being encoded to set as it finishes.
  Result<VkEvent> acquire();

  /// Takes back events whose command buffers the queue did not accept, or ran only before a
  /// reported device loss was drained.
  /// @param events Events from \ref acquire that no pending command buffer refers to.
  void releaseUnsubmitted(std::span<const VkEvent> events);

  /// Records that the queue accepted work whose command buffers set \p events, which may be none.
  /// Work accepted while none of the tracked work was outstanding starts the progress clock,
  /// whether or not it sets events. Call under the queue lock, so work is noted in queue order.
  /// @param events Events the accepted command buffers set, from \ref acquire.
  /// @param deviceId Runtime device identity, or zero for internal work.
  /// @param submissionSerial Runtime serial, or zero for internal work.
  void noteSubmitted(std::span<const VkEvent> events, uint64_t deviceId = 0,
                     uint64_t submissionSerial = 0);

  /// Takes back accepted events, recording normal completion separately from loss retirement.
  /// @param events Events the retired command buffers set.
  /// @param retirement Why their native objects are safe to release.
  void retire(std::span<const VkEvent> events,
              VulkanQueueRetirement retirement = VulkanQueueRetirement::Completed);

  /// Looks for events set since the last look, and returns when the queue last made progress.
  std::chrono::steady_clock::time_point observe();

  /// The time progress is stamped with and a stall is judged by: the steady clock, or the clock
  /// from \ref setClockForTest.
  std::chrono::steady_clock::time_point now();

  /// Replaces the steady clock, and restarts the time since the last progress on the new clock.
  /// Call while no work is outstanding and nothing waits; test seam.
  /// @param clock Returns the current time. Called with this object's lock held, on any thread.
  void setClockForTest(std::function<std::chrono::steady_clock::time_point()> clock);

  /// Current bounded progress evidence. Looks for newly set events first.
  VulkanQueueProgressSnapshot snapshot();

private:
  /// The time by \ref now. Requires \ref mutex_.
  std::chrono::steady_clock::time_point nowLocked() const;

  /// Records the current time as the queue's last progress. Requires \ref mutex_.
  void noteProgressLocked();

  /// One accepted command buffer whose event has not been observed set or retired.
  struct PendingEvent {
    VkEvent event = VK_NULL_HANDLE;
    VulkanQueueProgressMarker marker;
  };

  /// Records normal completion evidence for \p pending. Requires the mutex.
  void noteCompletedLocked(const PendingEvent& pending);

  /// Removes \p event and returns its marker, or nullopt when already observed or retired.
  std::optional<VulkanQueueProgressMarker> removePendingLocked(VkEvent event);

  const VulkanApi& api_;               //!< Entry points of the root's device.
  VkDevice device_;                    //!< The root's device.
  std::mutex mutex_;                   //!< Guards everything below, and host access to every event.
  std::vector<VkEvent> free_;          //!< Unset events ready for another command buffer.
  std::vector<PendingEvent> pending_;  //!< Submitted events not yet returned to the pool.
  uint64_t nextQueueOrdinal_ = 1;      //!< Next accepted command buffer's root-wide identity.
  std::optional<VulkanQueueProgressMarker> lastCompleted_;
  std::optional<VulkanQueueProgressMarker> lastLossRetired_;
  uint64_t lossRetiredCount_ = 0;
  /// Replaces the steady clock when set; see \ref setClockForTest.
  std::function<std::chrono::steady_clock::time_point()> clockForTest_;
  std::chrono::steady_clock::time_point lastProgress_;  //!< When the queue last made progress.
};

/// How a fence wait bounded by queue progress ended, as
/// \ref donner::gpu::vulkan::WaitForFencesWhileQueueProgresses "WaitForFencesWhileQueueProgresses"
/// reports it.
enum class FenceProgressWaitEnd : uint8_t {
  Signalled,  //!< Every fence signalled.
  Stalled,    //!< The queue made no progress for the bound.
  RootLost,   //!< A device over the root declared the root lost first.
  Failed,     //!< The wait itself failed; \ref FenceProgressWait::result says how.
};

/// Ostream output operator. @param os Output stream. @param value Value to output.
std::ostream& operator<<(std::ostream& os, FenceProgressWaitEnd value);

/// How a fence wait bounded by queue progress ended, with the native result of its last step.
struct FenceProgressWait {
  FenceProgressWaitEnd end = FenceProgressWaitEnd::Stalled;  //!< How the wait ended.
  VkResult result = VK_TIMEOUT;                              //!< Native result of the last step.
};

/**
 * Waits for every one of \p fences to signal, giving up once the queue they are on has made no
 * progress for \p stallBound.
 *
 * The bound runs from the queue's last progress, which can predate the wait, so a new wait on a
 * queue that was already seen to stop does not restart it; progress no one had looked for yet is
 * timed by this wait's first look (see
 * \ref donner::gpu::vulkan::VulkanQueueProgress "VulkanQueueProgress"). Without a progress record
 * the whole wait is bounded by \p stallBound instead. Waits in steps of at most 10 ms, looking for
 * progress and for a loss declared over the root between them; with neither to look for, it waits
 * once for the whole bound. Records nothing: each caller decides what its outcome means.
 *
 * @param api Entry points of the fences' device.
 * @param device Device the fences belong to.
 * @param fences Fences to wait for, all of them.
 * @param progress Progress of the queue the fences' work is on, or null when none is tracked.
 * @param rootLoss Loss condition that ends the wait once declared, or null for a wait that has to
 *   prove the fence signalled whatever was declared, as teardown does.
 * @param stallBound Longest the queue may go without progress.
 * @param stepHook Run after every step that ends with the fence unsignalled; test seam.
 */
FenceProgressWait WaitForFencesWhileQueueProgresses(const VulkanApi& api, VkDevice device,
                                                    std::span<const VkFence> fences,
                                                    VulkanQueueProgress* progress,
                                                    const DeviceLostState* rootLoss,
                                                    std::chrono::steady_clock::duration stallBound,
                                                    const std::function<void()>& stepHook = {});

}  // namespace donner::gpu::vulkan
