#pragma once
/// @file
/// Whether Donner is built with threading.

/**
 * \def DONNER_THREADING_ENABLED
 *
 * 1 when Donner is built with threading, 0 when it is compiled out: with the build setting
 * `//donner/base:threading` set to false (which defines `DONNER_THREADING_DISABLED`), or in an
 * Emscripten build without pthreads (`__EMSCRIPTEN_PTHREADS__` undefined). With threading compiled
 * out the task scheduler runs every task inline on the calling thread and starts no threads.
 */
#if defined(DONNER_THREADING_DISABLED) || \
    (defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__))
#define DONNER_THREADING_ENABLED 0
#else
#define DONNER_THREADING_ENABLED 1
#endif

namespace donner {

/// \ref DONNER_THREADING_ENABLED as a constant, for `if constexpr` and tests.
inline constexpr bool kThreadingEnabled = DONNER_THREADING_ENABLED != 0;

}  // namespace donner
