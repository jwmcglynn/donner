#include "donner/svg/renderer/tests/TestRendererOptions.h"

#ifdef DONNER_TEST_RENDERER_OPTIONS_GEODE
#include <cstddef>
#include <memory>
#include <utility>

#include "donner/svg/renderer/HeadlessDevicePool.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/tests/SharedGeodeTestDevice.h"
#endif

namespace donner::svg::test {

#ifdef DONNER_TEST_RENDERER_OPTIONS_GEODE
namespace {

/// Most idle devices kept, as in the production pool.
constexpr std::size_t kMaxIdleDevices = 4;

using DevicePool = details::HeadlessDevicePool<geode::GeodeDevice>;

DevicePool& TestDevicePool() {
  // Never destroyed, as in production: a lease keeps a pointer to the pool it returns to.
  static auto* pool = new DevicePool(
      [] { return std::shared_ptr<geode::GeodeDevice>(geode::CreateTestGeodeDevice()); },
      kMaxIdleDevices);
  return *pool;
}

}  // namespace
#endif

RendererOptions TestRendererOptions(RendererOptions options) {
#ifdef DONNER_TEST_RENDERER_OPTIONS_GEODE
  if (!options.geodeDevice.has_value()) {
    std::shared_ptr<geode::GeodeDevice> device = TestDevicePool().acquire();
    if (device != nullptr) {
      // The bound shrinks as the run nears its timeout, so a reused device takes the current one.
      geode::ConfigureTestGeodeDeviceBudgets(*device);
    }
    options.geodeDevice = std::move(device);
  }
#endif
  return options;
}

}  // namespace donner::svg::test
