#include <gtest/gtest.h>

#include <cstdlib>
#include <string_view>
#include <thread>

namespace donner {
namespace {

#if defined(__has_feature)
#define DONNER_HAS_FEATURE(x) __has_feature(x)
#else
#define DONNER_HAS_FEATURE(x) 0
#endif

#if defined(__SANITIZE_ADDRESS__) || DONNER_HAS_FEATURE(address_sanitizer)
#define DONNER_ASAN_ENABLED 1
#else
#define DONNER_ASAN_ENABLED 0
#endif

#if defined(__SANITIZE_THREAD__) || DONNER_HAS_FEATURE(thread_sanitizer)
#define DONNER_TSAN_ENABLED 1
#else
#define DONNER_TSAN_ENABLED 0
#endif

#if DONNER_ASAN_ENABLED
[[noreturn]] void TriggerPlantedUseAfterFree() {
  int* volatile slot = new int(42);
  delete slot;
  // Read through the volatile pointer so optimization cannot elide the freed heap access.
  volatile int value = *slot;
  (void)value;
  std::_Exit(0);
}
#endif

#if DONNER_TSAN_ENABLED
[[noreturn]] void TriggerPlantedDataRace() {
  int shared = 0;

  // Both threads are spawned before either is joined, so there is no happens-before edge
  // between their writes regardless of scheduling order.
  std::thread first([&]() { shared = 1; });
  std::thread second([&]() { shared = 2; });
  first.join();
  second.join();

  volatile int sink = shared;
  (void)sink;
  std::_Exit(0);
}
#endif

TEST(SanitizerSymbolizerTest, ReportsFileAndLineFrames) {
#if DONNER_ASAN_ENABLED
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  const char* symbolizer = std::getenv("ASAN_SYMBOLIZER_PATH");
  if (symbolizer != nullptr && symbolizer[0] != '\0') {
    // Sanitizer CI variants resolve the runfiles placeholder to an absolute path in the launcher.
    EXPECT_EQ(symbolizer[0], '/') << "ASAN_SYMBOLIZER_PATH was not resolved: " << symbolizer;
    EXPECT_DEATH(TriggerPlantedUseAfterFree(), R"(SanitizerSymbolizer_tests\.cc:[0-9]+)");
  } else {
    EXPECT_DEATH(TriggerPlantedUseAfterFree(), "AddressSanitizer: heap-use-after-free");
  }
#elif DONNER_TSAN_ENABLED
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  const char* tsanOptions = std::getenv("TSAN_OPTIONS");
  const std::string_view options = tsanOptions != nullptr ? tsanOptions : "";
  constexpr std::string_view kKey = "external_symbolizer_path=";
  const size_t pos = options.find(kKey);
  if (pos != std::string_view::npos) {
    const std::string_view value = options.substr(pos + kKey.size());
    EXPECT_TRUE(!value.empty() && value[0] == '/')
        << "TSAN_OPTIONS external_symbolizer_path was not resolved: " << options;
    EXPECT_DEATH(TriggerPlantedDataRace(), R"(SanitizerSymbolizer_tests\.cc:[0-9]+)");
  } else {
    EXPECT_DEATH(TriggerPlantedDataRace(), "ThreadSanitizer: data race");
  }
#else
  GTEST_SKIP() << "Sanitizer symbolizer check runs under ASan/TSan variants.";
#endif
}

}  // namespace
}  // namespace donner
