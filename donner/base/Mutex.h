#pragma once
/// @file
/// The lock, condition-variable, and once-flag types of Donner's own shared state.

#include <mutex>  // std::lock_guard, std::unique_lock, and std::mutex when threaded
#include <tuple>
#include <utility>

#include "donner/base/ThreadSafetyAnnotations.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/Utils.h"

#if DONNER_THREADING_ENABLED
#include <cassert>
#include <chrono>
#include <condition_variable>
#endif

namespace donner {

#if DONNER_THREADING_ENABLED

/**
 * Thread-safety-annotated exclusive mutex wrapping `std::mutex`.
 *
 * Satisfies the C++ *Lockable* requirements so `std::lock_guard`, `std::unique_lock`, and
 * \ref LockGuard all work on it, while carrying Clang Thread Safety Analysis capability
 * annotations regardless of standard library implementation.
 */
class DONNER_CAPABILITY("mutex") Mutex {
public:
  /// Create an unlocked mutex.
  constexpr Mutex() noexcept = default;
  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  /// Acquire exclusive ownership of the mutex, blocking until available.
  void lock() DONNER_ACQUIRE() { mutex_.lock(); }

  /// Attempt to acquire exclusive ownership without blocking.
  [[nodiscard]] bool try_lock() DONNER_TRY_ACQUIRE(true) { return mutex_.try_lock(); }

  /// Release exclusive ownership of the mutex.
  void unlock() DONNER_RELEASE() { mutex_.unlock(); }

  /// Access the underlying `std::mutex` for interop with standard synchronization primitives.
  std::mutex& native() noexcept UTILS_LIFETIME_BOUND { return mutex_; }

private:
  friend class ConditionVariable;

  std::mutex mutex_;
};

/**
 * Condition variable paired with \ref Mutex, forwarding directly to `std::condition_variable`
 * without `std::condition_variable_any` overhead.
 */
class ConditionVariable {
public:
  /// Create a condition variable.
  ConditionVariable() = default;
  ConditionVariable(const ConditionVariable&) = delete;
  ConditionVariable& operator=(const ConditionVariable&) = delete;

  /// Wake one waiting thread.
  void notify_one() noexcept { cv_.notify_one(); }

  /// Wake all waiting threads.
  void notify_all() noexcept { cv_.notify_all(); }

  /// Block until notified while temporarily releasing \p lock.
  void wait(std::unique_lock<Mutex>& lock) {
    AdoptStdLock adopted(lock);
    cv_.wait(adopted.inner);
  }

  /// Block until \p predicate returns true while temporarily releasing \p lock.
  template <typename Predicate>
  void wait(std::unique_lock<Mutex>& lock, Predicate predicate) {
    AdoptStdLock adopted(lock);
    cv_.wait(adopted.inner, std::move(predicate));
  }

  /// Block until notified or \p duration elapses.
  template <typename Rep, typename Period>
  std::cv_status wait_for(std::unique_lock<Mutex>& lock,
                          const std::chrono::duration<Rep, Period>& duration) {
    AdoptStdLock adopted(lock);
    return cv_.wait_for(adopted.inner, duration);
  }

  /// Block until \p predicate returns true or \p duration elapses.
  template <typename Rep, typename Period, typename Predicate>
  bool wait_for(std::unique_lock<Mutex>& lock, const std::chrono::duration<Rep, Period>& duration,
                Predicate predicate) {
    AdoptStdLock adopted(lock);
    return cv_.wait_for(adopted.inner, duration, std::move(predicate));
  }

  /// Block until notified or \p timePoint is reached.
  template <typename Clock, typename Duration>
  std::cv_status wait_until(std::unique_lock<Mutex>& lock,
                            const std::chrono::time_point<Clock, Duration>& timePoint) {
    AdoptStdLock adopted(lock);
    return cv_.wait_until(adopted.inner, timePoint);
  }

  /// Block until \p predicate returns true or \p timePoint is reached.
  template <typename Clock, typename Duration, typename Predicate>
  bool wait_until(std::unique_lock<Mutex>& lock,
                  const std::chrono::time_point<Clock, Duration>& timePoint, Predicate predicate) {
    AdoptStdLock adopted(lock);
    return cv_.wait_until(adopted.inner, timePoint, std::move(predicate));
  }

private:
  struct AdoptStdLock {
    std::unique_lock<std::mutex> inner;

    explicit AdoptStdLock(std::unique_lock<Mutex>& lock)
        : inner(adoptMutex(lock), std::adopt_lock) {}

    ~AdoptStdLock() { std::ignore = inner.release(); }

  private:
    static std::mutex& adoptMutex(std::unique_lock<Mutex>& lock) {
      assert(lock.mutex() != nullptr && lock.owns_lock());
      return lock.mutex()->mutex_;
    }
  };

  std::condition_variable cv_;
};

/// A standard once flag, for \ref CallOnce.
using OnceFlag = std::once_flag;

/// Runs \p callable once per \p flag, as `std::call_once`.
template <typename Callable>
void CallOnce(OnceFlag& flag, Callable&& callable) {
  std::call_once(flag, std::forward<Callable>(callable));
}

#else

/**
 * With threading compiled out, a lock that does nothing. That is correct only while no Donner
 * code starts a thread, which is what compiling threading out promises: the scheduler and render
 * worker run work inline, while Geode always builds with threads. It satisfies the standard
 * Lockable requirements, so `std::lock_guard`, `std::unique_lock`, and \ref LockGuard work on it,
 * and it is constant-initialized and trivially destructible, so a function-local static one needs
 * no guard and registers no destructor.
 */
class DONNER_CAPABILITY("mutex") Mutex {
public:
  /// Create a no-op mutex.
  constexpr Mutex() noexcept = default;
  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  /// No-op exclusive lock annotated for Clang Thread Safety Analysis.
  void lock() DONNER_ACQUIRE() {}

  /// No-op try-lock that always succeeds.
  [[nodiscard]] bool try_lock() DONNER_TRY_ACQUIRE(true) { return true; }

  /// No-op unlock annotated for Clang Thread Safety Analysis.
  void unlock() DONNER_RELEASE() {}
};

/// With threading compiled out, a plain flag, for \ref CallOnce.
class OnceFlag {
public:
  /// Create an unset once flag.
  constexpr OnceFlag() = default;
  OnceFlag(const OnceFlag&) = delete;
  OnceFlag& operator=(const OnceFlag&) = delete;

private:
  template <typename Callable>
  friend void CallOnce(OnceFlag& flag, Callable&& callable);

  bool done_ = false;
};

/// Runs \p callable the first time it is called for \p flag. The flag is set only after
/// \p callable returns, as `std::call_once` does. As with `std::call_once`, \p callable must not
/// call CallOnce on the same flag.
template <typename Callable>
void CallOnce(OnceFlag& flag, Callable&& callable) {
  if (!flag.done_) {
    std::forward<Callable>(callable)();
    flag.done_ = true;
  }
}

#endif

/**
 * Scoped RAII lock guard annotated with `DONNER_SCOPED_CAPABILITY` for Clang Thread Safety
 * Analysis across both `libc++` and `libstdc++`, and in both threaded and single-threaded builds.
 */
template <typename MutexType = Mutex>
class DONNER_SCOPED_CAPABILITY LockGuard {
public:
  /// Acquire \p mutex for the lifetime of this guard.
  explicit LockGuard(MutexType& mutex) DONNER_ACQUIRE(mutex) : mutex_(mutex) { mutex_.lock(); }

  /// Release the held mutex.
  ~LockGuard() DONNER_RELEASE() { mutex_.unlock(); }

  LockGuard(const LockGuard&) = delete;
  LockGuard& operator=(const LockGuard&) = delete;

private:
  MutexType& mutex_;
};

template <typename MutexType>
LockGuard(MutexType&) -> LockGuard<MutexType>;

}  // namespace donner
