#pragma once
/// @file
/// Single-thread exclusive-use check for \ref donner::gpu::Device and its backends.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

#if !defined(NDEBUG) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define DONNER_GPU_CHECK_EXCLUSIVE_USE 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define DONNER_GPU_CHECK_EXCLUSIVE_USE 1
#endif
#endif

#if defined(DONNER_GPU_CHECK_EXCLUSIVE_USE) && defined(__EMSCRIPTEN__)
#include <emscripten/console.h>

#include "donner/base/FatalAbort.h"
#endif

namespace donner::gpu::details {

/**
 * Enforces a runtime device's thread affinity: a \ref donner::gpu::Device may move between
 * threads, but only one thread may be inside it at a time. Its tables (slot records, deferred
 * destructions, in-flight submissions, pending writes) are unsynchronized, so two threads inside
 * one device corrupt them, and the damage surfaces much later and far from the cause, typically as
 * a heap-corruption abort in the allocator.
 *
 * Each owner-thread entry point holds a \ref Scope for its duration; a second thread that reaches
 * one while another thread is inside aborts there and names the scope and entry point. Reentry on
 * the owning thread (for example a base \ref donner::gpu::Device entry point calling a backend
 * hook, or a backend entry point calling back into the base device) is allowed and tracked by
 * nesting depth.
 *
 * Checked in debug and sanitizer builds only. It costs two atomic operations per outermost entry
 * point and catches only overlapping use, never an orderly handoff between threads.
 */
class ExclusiveUseCheck {
public:
  /// Whether this build checks that one thread at a time is inside a device.
#ifdef DONNER_GPU_CHECK_EXCLUSIVE_USE
  static constexpr bool kEnabled = true;
#else
  static constexpr bool kEnabled = false;
#endif

  /// Leaves the device when destroyed. Returned by \ref enter.
  class [[nodiscard]] Scope {
  public:
    /// Holds no claim.
    Scope() noexcept = default;
#ifdef DONNER_GPU_CHECK_EXCLUSIVE_USE
    ~Scope() noexcept {
      if (check_ != nullptr && --check_->depth_ == 0) {
        check_->owner_.store(std::thread::id(), std::memory_order_release);
      }
    }
#else
    ~Scope() noexcept = default;
#endif

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    Scope(Scope&&) = delete;
    Scope& operator=(Scope&&) = delete;

  private:
    friend class ExclusiveUseCheck;
#ifdef DONNER_GPU_CHECK_EXCLUSIVE_USE
    explicit Scope(ExclusiveUseCheck* check) noexcept : check_(check) {}

    ExclusiveUseCheck* check_ = nullptr;  //!< Claimed check, or null when unchecked.
#endif
  };

  /// Enters the device on the calling thread, aborting if another thread is inside it.
  /// @param scopeName Class or component name reported on a violation.
  /// @param entryPoint Name of the entry point reported on a violation.
  Scope enter([[maybe_unused]] const char* scopeName,
              [[maybe_unused]] const char* entryPoint) noexcept {
#ifdef DONNER_GPU_CHECK_EXCLUSIVE_USE
    const std::thread::id self = std::this_thread::get_id();
    std::thread::id expected;
    if (!owner_.compare_exchange_strong(expected, self, std::memory_order_acquire) &&
        expected != self) {
#ifdef __EMSCRIPTEN__
      char message[384];
      std::snprintf(
          message, sizeof(message),
          "[donner-fatal] %s::%s entered from a second thread while another thread is inside "
          "the device. A runtime device is used from one thread at a time.",
          scopeName != nullptr ? scopeName : "", entryPoint != nullptr ? entryPoint : "");
      emscripten_err(message);
      ::donner::FatalAbort("gpu.exclusive-use");
#else
      std::fprintf(stderr,
                   "%s::%s entered from a second thread while another thread is inside the "
                   "device. A runtime device is used from one thread at a time.\n",
                   scopeName, entryPoint);
      std::abort();
#endif
    }
    ++depth_;
    return Scope(this);
#else
    return Scope();
#endif
  }

private:
#ifdef DONNER_GPU_CHECK_EXCLUSIVE_USE
  std::atomic<std::thread::id> owner_;  //!< Thread inside the device, or the empty id.
  int depth_ = 0;                       //!< Nested entries by \ref owner_; read only by it.
#endif
};

}  // namespace donner::gpu::details
