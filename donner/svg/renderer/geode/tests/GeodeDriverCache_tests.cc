/// @file
/// Checks that a Geode test target gets the private driver cache of
/// build_defs/private_driver_cache.sh, and that the Vulkan driver uses it.

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "donner/svg/renderer/geode/GeodeDevice.h"

namespace donner::geode {
namespace {

TEST(GeodeDriverCacheTest, TheDriverKeepsItsCacheInThePrivateDirectory) {
  // The launcher script leaves the test unchanged under the same condition.
  if (const char* disable = std::getenv("MESA_SHADER_CACHE_DISABLE");
      disable != nullptr && *disable != '\0') {
    GTEST_SKIP() << "The caller set MESA_SHADER_CACHE_DISABLE, so there is no private cache";
  }

  const char* directory = std::getenv("MESA_SHADER_CACHE_DIR");
  std::error_code error;
  if (directory == nullptr && (access("/dev/shm", W_OK | X_OK) != 0 ||
                               std::filesystem::space("/dev/shm", error).available < 32u << 20)) {
    GTEST_SKIP() << "No room in /dev/shm, so the test keeps the driver's default cache";
  }
  ASSERT_THAT(directory, testing::NotNull()) << "The test launcher did not set a private cache";

  ASSERT_THAT(GeodeDevice::CreateHeadless(), testing::NotNull());

  std::vector<std::string> names;
  for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end;
       it.increment(error)) {
    names.push_back(it->path().filename().string());
  }
  EXPECT_THAT(names, testing::Contains(testing::StartsWith("mesa_shader_cache")))
      << "The driver did not open its cache in " << directory << ": " << error.message();
}

}  // namespace
}  // namespace donner::geode
