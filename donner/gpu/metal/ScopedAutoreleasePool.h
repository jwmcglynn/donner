#pragma once
/// @file
/// \c donner::gpu::metal::ScopedAutoreleasePool - an autorelease pool bound to a C++ scope.

#include <Foundation/Foundation.hpp>

namespace donner::gpu::metal {

/**
 * Collects the objects autoreleased on this thread while it is alive, and releases them when it
 * goes out of scope. A returned value is constructed before the pool drains, so a function may
 * return anything that owns what it refers to.
 *
 * Pools nest per thread, so this lives only in automatic storage.
 */
class ScopedAutoreleasePool {
public:
  /// Pushes a pool on the calling thread.
  ScopedAutoreleasePool() : pool_(NS::AutoreleasePool::alloc()->init()) {}
  /// Drains the pool.
  ~ScopedAutoreleasePool() { pool_->release(); }

  ScopedAutoreleasePool(const ScopedAutoreleasePool&) = delete;
  ScopedAutoreleasePool& operator=(const ScopedAutoreleasePool&) = delete;
  static void* operator new(size_t) = delete;

private:
  NS::AutoreleasePool* pool_;
};

}  // namespace donner::gpu::metal
