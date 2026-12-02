#pragma once
/// @file
/// Clang Thread Safety Analysis attribute macros for Donner mutexes, locks, and guarded state.

/**
 * \def DONNER_THREAD_ANNOTATION_ATTRIBUTE__(x)
 *
 * Expands to `__attribute__((x))` under Clang, and to nothing on other compilers.
 */
#if defined(__clang__) && !defined(DOXYGEN_SHOULD_SKIP_THIS) && defined(__has_attribute)
#if __has_attribute(capability)
#define DONNER_THREAD_ANNOTATION_ATTRIBUTE__(x) __attribute__((x))
#else
#define DONNER_THREAD_ANNOTATION_ATTRIBUTE__(x)
#endif
#else
#define DONNER_THREAD_ANNOTATION_ATTRIBUTE__(x)
#endif

/// Declares that a class represents a named thread-safety capability (for example `"mutex"`).
#define DONNER_CAPABILITY(x) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(capability(x))

/// Declares that a class is an RAII scoped guard that acquires and releases a capability.
#define DONNER_SCOPED_CAPABILITY DONNER_THREAD_ANNOTATION_ATTRIBUTE__(scoped_lockable)

/// Declares that a data member is protected by the given capability.
#define DONNER_GUARDED_BY(x) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(guarded_by(x))

/// Declares that the data pointed to by a pointer or smart pointer is protected by the capability.
#define DONNER_PT_GUARDED_BY(x) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(pt_guarded_by(x))

/// Declares lock acquisition ordering: this capability must be acquired before the given ones.
#define DONNER_ACQUIRED_BEFORE(...) \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(acquired_before(__VA_ARGS__))

/// Declares lock acquisition ordering: this capability must be acquired after the given ones.
#define DONNER_ACQUIRED_AFTER(...) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(acquired_after(__VA_ARGS__))

/// Declares that the calling thread must hold the given capabilities exclusively.
#define DONNER_REQUIRES(...) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(requires_capability(__VA_ARGS__))

/// Declares that the calling thread must hold the given capabilities in shared or exclusive mode.
#define DONNER_REQUIRES_SHARED(...) \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(requires_shared_capability(__VA_ARGS__))

/// Declares that a function acquires the given capabilities exclusively and does not release them.
#define DONNER_ACQUIRE(...) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(acquire_capability(__VA_ARGS__))

/// Declares that a function acquires the given capabilities in shared mode.
#define DONNER_ACQUIRE_SHARED(...) \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(acquire_shared_capability(__VA_ARGS__))

/// Declares that a function releases the given exclusive capabilities.
#define DONNER_RELEASE(...) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(release_capability(__VA_ARGS__))

/// Declares that a function releases the given shared capabilities.
#define DONNER_RELEASE_SHARED(...) \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(release_shared_capability(__VA_ARGS__))

/// Declares that a function releases the given capabilities regardless of exclusive or shared mode.
#define DONNER_RELEASE_GENERIC(...) \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(release_generic_capability(__VA_ARGS__))

/// Declares that a function attempts to acquire capabilities exclusively and returns success.
#define DONNER_TRY_ACQUIRE(...) \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(try_acquire_capability(__VA_ARGS__))

/// Declares that a function attempts to acquire capabilities in shared mode and returns success.
#define DONNER_TRY_ACQUIRE_SHARED(...) \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(try_acquire_shared_capability(__VA_ARGS__))

/// Declares that the calling thread must not hold any of the given capabilities.
#define DONNER_EXCLUDES(...) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(locks_excluded(__VA_ARGS__))

/// Declares that a function dynamically asserts that the given exclusive capability is held.
#define DONNER_ASSERT_CAPABILITY(x) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(assert_capability(x))

/// Declares that a function dynamically asserts that the given shared capability is held.
#define DONNER_ASSERT_SHARED_CAPABILITY(x) \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(assert_shared_capability(x))

/// Declares that a function returns a reference or pointer to the given capability.
#define DONNER_RETURN_CAPABILITY(x) DONNER_THREAD_ANNOTATION_ATTRIBUTE__(lock_returned(x))

/// Disables Clang Thread Safety Analysis for the annotated function body.
#define DONNER_NO_THREAD_SAFETY_ANALYSIS \
  DONNER_THREAD_ANNOTATION_ATTRIBUTE__(no_thread_safety_analysis)
