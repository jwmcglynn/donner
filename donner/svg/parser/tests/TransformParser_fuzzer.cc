#include <cmath>
#include <cstdlib>
#include <string_view>

#include "donner/svg/parser/TransformParser.h"

namespace donner::svg::parser {

/// Fuzzer entry point, see https://llvm.org/docs/LibFuzzer.html
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string_view input(reinterpret_cast<const char*>(data),  // NOLINT: Intentional cast
                               size);
  auto result = TransformParser::Parse(input);
  // A successfully parsed transform must be finite.
  if (result.hasResult()) {
    for (double value : result.result().data) {
      if (!std::isfinite(value)) {
        std::abort();
      }
    }
  }

  // Both entry points accept the same strings, and a parsed list survives being written back.
  auto list = TransformParser::ParseList(input);
  if (list.hasResult() != result.hasResult()) {
    std::abort();
  }
  if (list.hasResult()) {
    auto reparsed = TransformParser::ParseList(TransformFunction::Serialize(list.result()));
    if (!reparsed.hasResult() || reparsed.result() != list.result()) {
      std::abort();
    }
  }

  return 0;
}

}  // namespace donner::svg::parser
