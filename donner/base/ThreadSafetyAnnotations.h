#pragma once
/// @file
/// Clang Thread Safety Analysis attribute macros for Donner mutexes, locks, and guarded state.

#if defined(__clang__) && !defined(DOXYGEN_SHOULD_SKIP_THIS) && defined(__has_attribute)
#if __has_attribute(capability)
#define DONNER_HAS_THREAD_SAFETY_ANALYSIS__ 1
#endif
#endif

#if defined(DONNER_HAS_THREAD_SAFETY_ANALYSIS__)

/// Declares that a class represents a named thread-safety capability (for example `"mutex"`).
#define DONNER_CAPABILITY(x) __attribute__((capability(x)))

/// Declares that a class is an RAII scoped guard that acquires and releases a capability.
#define DONNER_SCOPED_CAPABILITY __attribute__((scoped_lockable))

/// Declares that a data member is protected by the given capability.
#define DONNER_GUARDED_BY(x) __attribute__((guarded_by(x)))

/// Declares that the data pointed to by a pointer or smart pointer is protected by the capability.
#define DONNER_PT_GUARDED_BY(x) __attribute__((pt_guarded_by(x)))

/// Declares lock acquisition ordering: this capability must be acquired before the given ones.
#define DONNER_ACQUIRED_BEFORE(...) __attribute__((acquired_before(__VA_ARGS__)))

/// Declares lock acquisition ordering: this capability must be acquired after the given ones.
#define DONNER_ACQUIRED_AFTER(...) __attribute__((acquired_after(__VA_ARGS__)))

/// Declares that the calling thread must hold the given capabilities exclusively.
#define DONNER_REQUIRES(...) __attribute__((requires_capability(__VA_ARGS__)))

/// Declares that the calling thread must hold the given capabilities in shared or exclusive mode.
#define DONNER_REQUIRES_SHARED(...) __attribute__((requires_shared_capability(__VA_ARGS__)))

/// Declares that a function acquires the given capabilities exclusively and does not release them.
#define DONNER_ACQUIRE(...) __attribute__((acquire_capability(__VA_ARGS__)))

/// Declares that a function acquires the given capabilities in shared mode.
#define DONNER_ACQUIRE_SHARED(...) __attribute__((acquire_shared_capability(__VA_ARGS__)))

/// Declares that a function releases the given exclusive capabilities.
#define DONNER_RELEASE(...) __attribute__((release_capability(__VA_ARGS__)))

/// Declares that a function releases the given shared capabilities.
#define DONNER_RELEASE_SHARED(...) __attribute__((release_shared_capability(__VA_ARGS__)))

/// Declares that a function releases the given capabilities regardless of exclusive or shared mode.
#define DONNER_RELEASE_GENERIC(...) __attribute__((release_generic_capability(__VA_ARGS__)))

/// Declares that a function attempts to acquire capabilities exclusively and returns success.
#define DONNER_TRY_ACQUIRE(...) __attribute__((try_acquire_capability(__VA_ARGS__)))

/// Declares that a function attempts to acquire capabilities in shared mode and returns success.
#define DONNER_TRY_ACQUIRE_SHARED(...) __attribute__((try_acquire_shared_capability(__VA_ARGS__)))

/// Declares that the calling thread must not hold any of the given capabilities.
#define DONNER_EXCLUDES(...) __attribute__((locks_excluded(__VA_ARGS__)))

/// Declares that a function dynamically asserts that the given exclusive capability is held.
#define DONNER_ASSERT_CAPABILITY(x) __attribute__((assert_capability(x)))

/// Declares that a function dynamically asserts that the given shared capability is held.
#define DONNER_ASSERT_SHARED_CAPABILITY(x) __attribute__((assert_shared_capability(x)))

/// Declares that a function returns a reference or pointer to the given capability.
#define DONNER_RETURN_CAPABILITY(x) __attribute__((lock_returned(x)))

/// Disables Clang Thread Safety Analysis for the annotated function body.
#define DONNER_NO_THREAD_SAFETY_ANALYSIS __attribute__((no_thread_safety_analysis))

#else

/// Declares that a class represents a named thread-safety capability (for example `"mutex"`).
#define DONNER_CAPABILITY(x)

/// Declares that a class is an RAII scoped guard that acquires and releases a capability.
#define DONNER_SCOPED_CAPABILITY

/// Declares that a data member is protected by the given capability.
#define DONNER_GUARDED_BY(x)

/// Declares that the data pointed to by a pointer or smart pointer is protected by the capability.
#define DONNER_PT_GUARDED_BY(x)

/// Declares lock acquisition ordering: this capability must be acquired before the given ones.
#define DONNER_ACQUIRED_BEFORE(...)

/// Declares lock acquisition ordering: this capability must be acquired after the given ones.
#define DONNER_ACQUIRED_AFTER(...)

/// Declares that the calling thread must hold the given capabilities exclusively.
#define DONNER_REQUIRES(...)

/// Declares that the calling thread must hold the given capabilities in shared or exclusive mode.
#define DONNER_REQUIRES_SHARED(...)

/// Declares that a function acquires the given capabilities exclusively and does not release them.
#define DONNER_ACQUIRE(...)

/// Declares that a function acquires the given capabilities in shared mode.
#define DONNER_ACQUIRE_SHARED(...)

/// Declares that a function releases the given exclusive capabilities.
#define DONNER_RELEASE(...)

/// Declares that a function releases the given shared capabilities.
#define DONNER_RELEASE_SHARED(...)

/// Declares that a function releases the given capabilities regardless of exclusive or shared mode.
#define DONNER_RELEASE_GENERIC(...)

/// Declares that a function attempts to acquire capabilities exclusively and returns success.
#define DONNER_TRY_ACQUIRE(...)

/// Declares that a function attempts to acquire capabilities in shared mode and returns success.
#define DONNER_TRY_ACQUIRE_SHARED(...)

/// Declares that the calling thread must not hold any of the given capabilities.
#define DONNER_EXCLUDES(...)

/// Declares that a function dynamically asserts that the given exclusive capability is held.
#define DONNER_ASSERT_CAPABILITY(x)

/// Declares that a function dynamically asserts that the given shared capability is held.
#define DONNER_ASSERT_SHARED_CAPABILITY(x)

/// Declares that a function returns a reference or pointer to the given capability.
#define DONNER_RETURN_CAPABILITY(x)

/// Disables Clang Thread Safety Analysis for the annotated function body.
#define DONNER_NO_THREAD_SAFETY_ANALYSIS

#endif

#undef DONNER_HAS_THREAD_SAFETY_ANALYSIS__
