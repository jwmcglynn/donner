#pragma once
/// @file
/// @hideincludedbygraph
// This high-fan-in foundation has no useful page-sized reverse include graph.

#include <cassert>
#include <cstdio>
#include <cstdlib>

#if defined(NDEBUG) && defined(__EMSCRIPTEN__)
#include <emscripten/console.h>

#include "donner/base/FatalAbort.h"
#endif

#ifndef DOXYGEN_SHOULD_SKIP_THIS

#ifndef __has_cpp_attribute
#define __has_cpp_attribute(x) 0
#endif

#ifndef __has_attribute
#define __has_attribute(x) 0
#endif

#ifndef __has_builtin
#define __has_builtin(x) 0
#endif

#endif  // DOXYGEN_SHOULD_SKIP_THIS

/**
 * \def UTILS_PREDICT_TRUE(x)
 *
 * A hint to the compiler that the expression \p x is likely to evaluate to true.
 *
 * @param x The expression to evaluate.
 */

/**
 * \def UTILS_PREDICT_FALSE(x)
 *
 * A hint to the compiler that the expression \p x is likely to evaluate to false.
 *
 * @param x The expression to evaluate.
 */

#if __has_builtin(__builtin_expect) || (defined(__GNUC__) && !defined(__clang__))
#define UTILS_PREDICT_TRUE(x) (__builtin_expect((x), true))
#define UTILS_PREDICT_FALSE(x) (__builtin_expect(!!(x), false))
#else
#define UTILS_PREDICT_TRUE(x) (x)
#define UTILS_PREDICT_FALSE(x) (x)
#endif

/**
 * \def UTILS_UNREACHABLE()
 *
 * A hint to the compiler that the code following this macro is unreachable.
 */

#if __has_builtin(__builtin_unreachable)
#define UTILS_UNREACHABLE() __builtin_unreachable()
#else
#define UTILS_UNREACHABLE()
#endif

/**
 * \def UTILS_LIFETIME_BOUND
 *
 * Marks a returned reference/pointer/view (or a parameter) as aliasing storage owned by the
 * object, so the compiler can diagnose binding it to a longer-lived variable (Clang's
 * `-Wdangling` / clang-tidy's `clang-diagnostic-dangling`). Clang and MSVC support the
 * attribute; GCC has no equivalent, so it expands to nothing there.
 */

#if defined(__clang__) && !defined(DOXYGEN_SHOULD_SKIP_THIS)
#define UTILS_LIFETIME_BOUND [[clang::lifetimebound]]
#elif defined(_MSC_VER) && !defined(DOXYGEN_SHOULD_SKIP_THIS)
#define UTILS_LIFETIME_BOUND [[msvc::lifetimebound]]
#else
#define UTILS_LIFETIME_BOUND
#endif

/**
 * \def UTILS_NOINLINE
 *
 * Marks a function or function template so the compiler does not inline it into callers.
 * Useful for cold slow paths and for keeping large dispatcher functions split below
 * WebAssembly browser tier-compiler function-body limits.
 */
#if __has_cpp_attribute(gnu::noinline)
#define UTILS_NOINLINE [[gnu::noinline]]
#elif __has_cpp_attribute(msvc::noinline)
#define UTILS_NOINLINE [[msvc::noinline]]
#elif defined(__clang__) || defined(__GNUC__)
#define UTILS_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define UTILS_NOINLINE __declspec(noinline)
#else
#define UTILS_NOINLINE
#endif

/**
 * \def UTILS_RELEASE_ASSERT(x)
 *
 * An assert that evaluates on both release and debug builds.
 *
 * Asserts that \a x is true in release builds, stopping execution with an `abort`. On debug builds,
 * falls back to an `assert`.
 *
 * @param x The expression to evaluate.
 */

/**
 * \def UTILS_RELEASE_ASSERT_MSG(x, msg)
 *
 * An assert that evaluates on both release and debug builds and errors with the provided \p msg.
 *
 * Asserts that \a x is true in release builds, stopping execution with an `abort`. On debug builds,
 * falls back to an `assert`.
 *
 * @param x The expression to evaluate.
 * @param msg A message to print if the assertion fails.
 */

#ifdef NDEBUG
namespace donner::details {

#if defined(__GNUC__) || defined(__clang__)
#define DONNER_COLD_NOINLINE __attribute__((cold, noinline))
#else
#define DONNER_COLD_NOINLINE
#endif

[[noreturn]] DONNER_COLD_NOINLINE inline void ReleaseAssertFailed(const char* expr) {
#ifdef __EMSCRIPTEN__
  char message[384];
  std::snprintf(message, sizeof(message), "[donner-fatal] UTILS_RELEASE_ASSERT failed: %s",
                expr != nullptr ? expr : "");
  emscripten_err(message);
  ::donner::FatalAbort("release-assert");
#else
  std::fprintf(stderr, "Error: UTILS_RELEASE_ASSERT failed: %s\n", expr);
  std::abort();
#endif
}

[[noreturn]] DONNER_COLD_NOINLINE inline void ReleaseAssertMsgFailed(const char* expr,
                                                                     const char* msg) {
#ifdef __EMSCRIPTEN__
  char message[384];
  std::snprintf(message, sizeof(message), "[donner-fatal] UTILS_RELEASE_ASSERT failed: %s, %s",
                expr != nullptr ? expr : "", msg != nullptr ? msg : "");
  emscripten_err(message);
  ::donner::FatalAbort("release-assert");
#else
  std::fprintf(stderr, "Error: UTILS_RELEASE_ASSERT failed: %s, %s\n", expr, msg);
  std::abort();
#endif
}

#undef DONNER_COLD_NOINLINE

}  // namespace donner::details

#define UTILS_RELEASE_ASSERT(x)                   \
  do {                                            \
    if (UTILS_PREDICT_FALSE(!(x))) {              \
      ::donner::details::ReleaseAssertFailed(#x); \
    }                                             \
  } while (false)

#define UTILS_RELEASE_ASSERT_MSG(x, msg)                    \
  do {                                                      \
    if (UTILS_PREDICT_FALSE(!static_cast<bool>(x))) {       \
      ::donner::details::ReleaseAssertMsgFailed(#x, (msg)); \
    }                                                       \
  } while (false)
#else
#define UTILS_RELEASE_ASSERT(x) assert(x)
#define UTILS_RELEASE_ASSERT_MSG(x, msg) assert((x) && (msg))
#endif

/**
 * \def UTILS_EXCEPTIONS_ENABLED()
 *
 * Returns true if exceptions are enabled, false otherwise.
 */
/**
 * \def UTILS_UNUSED(x)
 *
 * Suppresses unused-variable warnings for \p x.
 *
 * @param x The variable to mark as intentionally unused.
 */
#define UTILS_UNUSED(x) (void)(x)

#if defined(__cpp_exceptions) && __cpp_exceptions == 199711
#define UTILS_EXCEPTIONS_ENABLED() true
#else
#define UTILS_EXCEPTIONS_ENABLED() false
#endif
