#include "donner/base/VectorMap.h"

#include <cstring>
#include <limits>
#include <new>

#include "donner/base/Utils.h"

namespace donner::detail {

void GrowVectorBuffer(void*& data, std::size_t size, std::size_t& capacity, std::size_t minCapacity,
                      std::size_t elemSize, std::size_t elemAlign, VectorRelocateFn relocate) {
  std::size_t newCapacity = capacity == 0 ? 4 : capacity * 2;
  if (newCapacity < minCapacity) {
    newCapacity = minCapacity;
  }
  UTILS_RELEASE_ASSERT(elemSize > 0);
  UTILS_RELEASE_ASSERT(newCapacity <= std::numeric_limits<std::size_t>::max() / elemSize);

  void* newData = ::operator new(newCapacity * elemSize, std::align_val_t{elemAlign});
  if (data != nullptr) {
    if (size > 0) {
      if (relocate != nullptr) {
        relocate(newData, data, size);
      } else {
        std::memcpy(newData, data, size * elemSize);
      }
    }
    ::operator delete(data, std::align_val_t{elemAlign});
  }
  data = newData;
  capacity = newCapacity;
}

void FreeVectorBuffer(void*& data, std::size_t& size, std::size_t& capacity, std::size_t elemAlign,
                      VectorDestroyFn destroy) noexcept {
  if (data == nullptr) {
    return;
  }
  if (destroy != nullptr && size > 0) {
    destroy(data, size);
  }
  ::operator delete(data, std::align_val_t{elemAlign});
  data = nullptr;
  size = 0;
  capacity = 0;
}

}  // namespace donner::detail
