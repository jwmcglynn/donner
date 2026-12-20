#pragma once
/// @file
/// Inline callback budget and pulse renewal state machine for the browser GPU owner.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "donner/gpu/browser/BrowserGpuTaskQueue.h"

namespace donner::gpu::browser {

/**
 * One pending, non-owning completion request for the shared browser queue. The browser checks
 * liveness and outstanding work on the supplied logical device. A second device must retry
 * instead of overwriting the first request with a handle that may already have gone idle.
 */
class BrowserGpuCompletionRequest {
public:
  /**
   * Posts a notification if the slot is free, or shares an existing request for the same device.
   *
   * @param logicalDevice Nonzero browser logical-device identifier.
   * @param notify Posts the owner callback. Returning false guarantees no callback was posted.
   * @return True when this device has a pending or already delivered request.
   */
  template <typename Notify>
  [[nodiscard]] bool request(std::uint32_t logicalDevice, Notify&& notify) {
    if (logicalDevice == 0) {
      return false;
    }
    std::uint32_t expected = 0;
    if (!device_.compare_exchange_strong(expected, logicalDevice, std::memory_order_acq_rel)) {
      return expected == logicalDevice;
    }
    if (notify()) {
      return true;
    }
    device_.store(0, std::memory_order_release);
    return false;
  }

  /// Claims the pending device on the owner or returns zero when there is no work.
  [[nodiscard]] std::uint32_t take() { return device_.exchange(0, std::memory_order_acq_rel); }

  /// Whether a notification is posted or waiting in the owner queue.
  [[nodiscard]] bool pending() const { return device_.load(std::memory_order_acquire) != 0; }

private:
  std::atomic<std::uint32_t> device_{0};
};

/**
 * Owner-thread dispatch queue enforcing the inline callback budget and pulse renewal.
 *
 * Newly enqueued requests run inline only when the FIFO was empty, no batch or canvas frame is
 * active, and the current epoch has not reached \ref kMaximumInlineCalls or
 * \ref kMaximumInlineMs. Once either limit is reached, later requests stay queued until the next
 * owner pulse resets the budget and drains them in FIFO order.
 */
class BrowserGpuOwnerInlineBudget {
public:
  /// Maximum inline callbacks started within one budget epoch before deferring to a pulse.
  static constexpr std::size_t kMaximumInlineCalls = 32;
  /// Maximum accumulated inline callback time (milliseconds) before deferring to a pulse.
  static constexpr double kMaximumInlineMs = 2.0;

  /// Result of running a detached batch from the ready FIFO.
  struct BatchResult {
    std::size_t count = 0;   //!< Callbacks executed in this batch.
    double elapsedMs = 0.0;  //!< Wall time spent executing the batch, in milliseconds.
  };

  /// Result of enqueuing one request and attempting inline dispatch.
  struct EnqueueResult {
    bool ranInline = false;      //!< Whether the inline dispatch path ran.
    std::size_t count = 0;       //!< Callbacks executed inline (0 when refused).
    double elapsedMs = 0.0;      //!< Elapsed inline batch time in milliseconds.
    std::size_t epochCalls = 0;  //!< Total inline calls executed in the current epoch.
  };

  /// Result of handling one owner pulse notification.
  struct PulseResult {
    bool executed = false;   //!< True when the pulse renewed the budget and drained the FIFO.
    std::size_t count = 0;   //!< Callbacks executed by this pulse.
    double elapsedMs = 0.0;  //!< Elapsed pulse batch time in milliseconds.
  };

  /// Enqueue \p task, ensure a future budget-renewing pulse is scheduled, and run inline if the
  /// current epoch budget allows it.
  template <typename NowMs, typename SchedulePulse>
  EnqueueResult enqueue(BrowserGpuTask& task, NowMs&& nowMs, SchedulePulse&& schedulePulse) {
    const bool wasEmpty = ready_.empty();
    ready_.enqueue(task);
    // Keep this future pulse even if inline work empties the FIFO: only it renews the budget.
    requestPulse(schedulePulse);
    if (!canDispatchInline(wasEmpty)) {
      return {};
    }
    processingBatch_ = true;
    const BatchResult batch = executeReadyBatch(/*beforeFrame=*/false, nowMs, schedulePulse);
    inlineCalls_ += batch.count;
    inlineMs_ += std::max(0.0, batch.elapsedMs);
    processingBatch_ = false;
    return EnqueueResult{
        .ranInline = true,
        .count = batch.count,
        .elapsedMs = batch.elapsedMs,
        .epochCalls = inlineCalls_,
    };
  }

  /// Handle an owner pulse: renew the inline budget and drain all queued tasks in FIFO order.
  template <typename NowMs, typename SchedulePulse>
  PulseResult pulse(NowMs&& nowMs, SchedulePulse&& schedulePulse) {
    pulseScheduled_ = false;
    if (canvasFrameActive_) {
      pulseDeferredByCanvasFrame_ = true;
      return {};
    }
    if (processingBatch_) {
      requestPulse(schedulePulse);
      return {};
    }
    pulseDeferredByCanvasFrame_ = false;
    inlineCalls_ = 0;
    inlineMs_ = 0.0;
    processingBatch_ = true;
    const BatchResult batch = executeReadyBatch(/*beforeFrame=*/false, nowMs, schedulePulse);
    processingBatch_ = false;
    return PulseResult{
        .executed = true,
        .count = batch.count,
        .elapsedMs = batch.elapsedMs,
    };
  }

  /// Execute one detached batch from the ready FIFO, rescheduling a pulse if work remains.
  template <typename NowMs, typename SchedulePulse>
  BatchResult executeReadyBatch(bool beforeFrame, NowMs&& nowMs, SchedulePulse&& schedulePulse) {
    const double started = nowMs();
    const std::size_t count = beforeFrame ? ready_.executeBatchWhile([&](std::size_t admitted) {
      return admitted < kMaximumInlineCalls && nowMs() - started < kMaximumInlineMs;
    })
                                          : ready_.executeBatch();
    const double elapsedMs = nowMs() - started;
    if (!ready_.empty()) {
      requestPulse(schedulePulse);
    }
    return BatchResult{.count = count, .elapsedMs = elapsedMs};
  }

  /// Update whether a canvas frame is active; schedules a pulse on exit when work or a deferred
  /// pulse is waiting.
  template <typename SchedulePulse>
  void setCanvasFrameActive(bool active, SchedulePulse&& schedulePulse) {
    canvasFrameActive_ = active;
    const bool deferredPulse = !active && pulseDeferredByCanvasFrame_;
    if (!active) {
      pulseDeferredByCanvasFrame_ = false;
    }
    if (!active && (!ready_.empty() || deferredPulse)) {
      requestPulse(schedulePulse);
    }
  }

  /// Clear pulse flags during owner shutdown.
  void resetPulseState() {
    pulseScheduled_ = false;
    pulseDeferredByCanvasFrame_ = false;
  }

  /// Set whether the owner is currently executing a batch (for wait/pre-frame pumps).
  void setProcessingBatch(bool active) { processingBatch_ = active; }

  /// Whether the ready FIFO is empty.
  [[nodiscard]] bool empty() const { return ready_.empty(); }
  /// Whether a batch is currently executing.
  [[nodiscard]] bool processingBatch() const { return processingBatch_; }
  /// Whether a canvas frame is active.
  [[nodiscard]] bool canvasFrameActive() const { return canvasFrameActive_; }
  /// Whether a pulse is currently scheduled.
  [[nodiscard]] bool pulseScheduled() const { return pulseScheduled_; }
  /// Number of inline calls started in the current budget epoch.
  [[nodiscard]] std::size_t inlineCalls() const { return inlineCalls_; }
  /// Accumulated inline callback duration (milliseconds) in the current budget epoch.
  [[nodiscard]] double inlineMs() const { return inlineMs_; }

private:
  [[nodiscard]] bool canDispatchInline(bool wasEmpty) const {
    return wasEmpty && !processingBatch_ && !canvasFrameActive_ &&
           inlineCalls_ < kMaximumInlineCalls && inlineMs_ < kMaximumInlineMs;
  }

  template <typename SchedulePulse>
  void requestPulse(SchedulePulse&& schedulePulse) {
    if (!pulseScheduled_ && !canvasFrameActive_) {
      pulseScheduled_ = true;
      schedulePulse();
    }
  }

  BrowserGpuTaskQueue ready_;
  bool processingBatch_ = false;
  bool pulseScheduled_ = false;
  bool pulseDeferredByCanvasFrame_ = false;
  bool canvasFrameActive_ = false;
  std::size_t inlineCalls_ = 0;
  double inlineMs_ = 0.0;
};

}  // namespace donner::gpu::browser
