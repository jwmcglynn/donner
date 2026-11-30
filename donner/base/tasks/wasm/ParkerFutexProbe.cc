/// @file
/// Checks, in a threaded WebAssembly module, that a parker sleeps and wakes through the futex.
///
/// The module wraps `emscripten_futex_wait` and `emscripten_futex_wake` at link time and counts
/// the calls on one parker's word. A partner thread parks; once it is inside the futex wait, the
/// main thread makes its condition true and unparks it, which must wake it through the futex: the
/// word sees exactly one wait and one wake. A ping-pong then checks that both directions keep
/// working. The process prints the counts and exits with a nonzero status on any failure.
///
/// Every thread here turns off cancellation first. Emscripten splits the futex wait of a cancelable
/// thread into short slices that re-compare the word, which would turn a lost wake into a slow
/// poll that still finishes.

#include <emscripten/threading.h>
#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>

#include "donner/base/tasks/Parker.h"
#include "donner/base/tests/StallGuard.h"

extern "C" int __real_emscripten_futex_wait(volatile void* address, uint32_t value,
                                            double maxWaitMs);
extern "C" int __real_emscripten_futex_wake(volatile void* address, int count);

namespace {

using donner::tasks::Parker;

std::atomic<const volatile void*> gWatched{nullptr};
std::atomic<int> gWaits{0};
std::atomic<int> gWakes{0};

/// Makes the calling thread's futex waits single uninterrupted waits.
void DisableCancellation() {
  int previous = 0;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous);
}

/// Fails the probe with a message.
int Fail(const char* what) {
  std::fprintf(stderr, "parker futex probe failed: %s\n", what);
  return 1;
}

/// Polls \p condition under the hang guard.
template <typename Condition>
bool PollUntil(Condition condition) {
  const donner::tests::HangGuard guard;
  while (guard.active()) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(donner::tests::kPollInterval);
  }
  return condition();
}

}  // namespace

extern "C" int __wrap_emscripten_futex_wait(volatile void* address, uint32_t value,
                                            double maxWaitMs) {
  if (address == gWatched.load(std::memory_order_relaxed)) {
    gWaits.fetch_add(1, std::memory_order_relaxed);
  }
  return __real_emscripten_futex_wait(address, value, maxWaitMs);
}

extern "C" int __wrap_emscripten_futex_wake(volatile void* address, int count) {
  if (address == gWatched.load(std::memory_order_relaxed)) {
    gWakes.fetch_add(1, std::memory_order_relaxed);
  }
  return __real_emscripten_futex_wake(address, count);
}

int main() {
  DisableCancellation();
  // The parker's word is its only member, so its address is the word's.
  static_assert(sizeof(Parker<>) == sizeof(std::int32_t));
  Parker<> parker;
  std::atomic<bool> ready{false};
  gWatched.store(&parker, std::memory_order_relaxed);

  std::atomic<bool> partnerWoke{false};
  std::thread partner([&] {
    DisableCancellation();
    parker.parkUntil([&] { return ready.load(std::memory_order_acquire); });
    partnerWoke.store(true, std::memory_order_release);
  });
  if (!PollUntil([] { return gWaits.load(std::memory_order_relaxed) > 0; })) {
    partner.detach();
    return Fail("the parked thread never entered the futex wait");
  }
  ready.store(true, std::memory_order_release);
  if (!parker.unpark()) {
    partner.detach();
    return Fail("the unpark did not see the sleeper's waiting bit");
  }
  if (!PollUntil([&] { return partnerWoke.load(std::memory_order_acquire); })) {
    partner.detach();
    return Fail("the unparked thread did not wake");
  }
  partner.join();
  const int waits = gWaits.load(std::memory_order_relaxed);
  const int wakes = gWakes.load(std::memory_order_relaxed);
  if (waits != 1 || wakes != 1) {
    std::fprintf(stderr, "waits=%d wakes=%d\n", waits, wakes);
    return Fail("the parker did not sleep once and wake once through the futex");
  }

  // Both directions, many times: each side parks until the other hands it the turn.
  constexpr int kRounds = 500;
  Parker<> mainParker;
  Parker<> partnerParker;
  std::atomic<int> turn{0};
  std::thread pong([&] {
    DisableCancellation();
    for (int round = 0; round < kRounds; ++round) {
      partnerParker.parkUntil(
          [&] { return turn.load(std::memory_order_acquire) == 2 * round + 1; });
      turn.store(2 * round + 2, std::memory_order_release);
      mainParker.unpark();
    }
  });
  for (int round = 0; round < kRounds; ++round) {
    turn.store(2 * round + 1, std::memory_order_release);
    partnerParker.unpark();
    mainParker.parkUntil([&] { return turn.load(std::memory_order_acquire) == 2 * round + 2; });
  }
  pong.join();

  std::printf("PARKER waits=%d wakes=%d rounds=%d\n", waits, wakes, kRounds);
  return 0;
}
