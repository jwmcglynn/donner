#include <cmath>
#include <type_traits>
#include <variant>

#include "donner/base/Utils.h"
#include "donner/css/parser/ColorParser.h"

namespace donner::css::parser {

namespace {

void AssertColorFinite(const Color& color) {
  std::visit(
      [](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, RGBA> || std::is_same_v<T, Color::CurrentColor>) {
          (void)value;
        } else if constexpr (std::is_same_v<T, HSLA>) {
          UTILS_RELEASE_ASSERT(std::isfinite(value.hDeg));
          UTILS_RELEASE_ASSERT(std::isfinite(value.s));
          UTILS_RELEASE_ASSERT(std::isfinite(value.l));
        } else {
          static_assert(sizeof(T) == 0, "Unhandled Color::Type alternative");
        }
      },
      color.value);

  if (!color.isCurrentColor()) {
    (void)color.asRGBA();
  }
  (void)color.resolve(RGBA::RGB(0, 0, 0), 1.0f);
}

}  // namespace

/// Fuzzer entry point, see https://llvm.org/docs/LibFuzzer.html
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  auto result = ColorParser::ParseString(
      std::string_view(reinterpret_cast<const char*>(data),  // NOLINT: intentional cast
                       size));
  if (result.hasResult()) {
    AssertColorFinite(result.result());
  }

  return 0;
}

}  // namespace donner::css::parser
