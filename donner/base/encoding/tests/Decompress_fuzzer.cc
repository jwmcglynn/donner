#include <cstddef>
#include <cstdint>
#include <string_view>

#include "donner/base/Utils.h"
#include "donner/base/encoding/Decompress.h"

namespace donner {

namespace {

/// Upper bound on decompressed bytes allocated per fuzzer iteration, chosen well above the 16 KiB
/// streaming chunk size while preventing unbounded memory growth on adversarial inputs.
constexpr size_t kFuzzMaxOutputBytes = 256 * 1024;

}  // namespace

/// Fuzzer entry point, see https://llvm.org/docs/LibFuzzer.html
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string_view strView(reinterpret_cast<const char*>(data), size);

  // Fuzz raw Gzip streams directly so raw 0x1f 0x8b seed files exercise multi-chunk decompression.
  auto resultGzipRaw = Decompress::Gzip(strView, kFuzzMaxOutputBytes);
  if (resultGzipRaw.hasResult()) {
    UTILS_RELEASE_ASSERT(resultGzipRaw.result().size() <= kFuzzMaxOutputBytes);
  }

  // Fuzz caller-bounded Gzip decompression with a decoupled 16-bit limit crossing chunk boundaries.
  if (size > 2) {
    const size_t callerLimit = static_cast<size_t>(data[0]) | (static_cast<size_t>(data[1]) << 8);
    auto resultGzipBounded = Decompress::Gzip(strView.substr(2), callerLimit);
    if (resultGzipBounded.hasResult()) {
      UTILS_RELEASE_ASSERT(resultGzipBounded.result().size() <= callerLimit);
    }
  }

  // Fuzz Zlib decompression with a decoupled 32-bit expected output size and assert the contract.
  if (size > 4) {
    const uint32_t rawExpectedSize =
        static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
        (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
    const size_t expectedSize = rawExpectedSize % (kFuzzMaxOutputBytes + 1);
    auto resultZlib = Decompress::Zlib(strView.substr(4), expectedSize);
    if (resultZlib.hasResult()) {
      UTILS_RELEASE_ASSERT(resultZlib.result().size() == expectedSize);
    }
  }

  return 0;
}

}  // namespace donner
