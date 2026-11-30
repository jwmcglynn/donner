#pragma once
/// @file
/// The lock and once-flag types of Donner's own shared state.

#include <mutex>  // std::lock_guard, std::unique_lock, and std::mutex when threaded
#include <utility>

#include "donner/base/ThreadingConfig.h"

namespace donner {

#if DONNER_THREADING_ENABLED

/// A standard mutex.
using Mutex = std::mutex;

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
 * code starts a thread, which is what compiling threading out promises: the scheduler runs work
 * inline, and the editor libraries that start threads of their own are incompatible with the
 * compiled-out build. It satisfies the standard Lockable requirements, so `std::lock_guard` and
 * `std::unique_lock` work on it, and it is constant-initialized and trivially destructible, so a
 * function-local static one needs no guard and registers no destructor.
 */
class Mutex {
public:
  constexpr Mutex() = default;
  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  void lock() {}
  [[nodiscard]] bool try_lock() { return true; }
  void unlock() {}
};

/// With threading compiled out, a plain flag, for \ref CallOnce.
class OnceFlag {
public:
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

}  // namespace donner
