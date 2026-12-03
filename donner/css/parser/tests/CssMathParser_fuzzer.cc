#include <cstddef>
#include <cstdint>
#include <string_view>

#include "donner/css/parser/CssMathParser.h"
#include "donner/css/parser/ValueParser.h"

namespace donner::css::parser {

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string_view input(reinterpret_cast<const char*>(data), size);
  const auto components = ValueParser::Parse(input);
  if (components.size() != 1 || !IsMathFunction(components.front())) {
    return 0;
  }

  const Box2d viewBox(Vector2d::Zero(), Vector2d(200.0, 100.0));
  FontMetrics metrics;
  metrics.fontSize = 16.0;
  metrics.lhPx = 20.0;

  if (auto len = ParseMathLength(components.front(), true, true); len.hasResult()) {
    (void)len.result().toPixels(viewBox, metrics, Lengthd::Extent::X);
  }
  if (auto num = ParseMathNumberOrPercentage(components.front(), true); num.hasResult()) {
    (void)num.result().evaluate(viewBox, metrics);
  }
  if (auto angle = ParseMathAngleRadians(components.front()); angle.hasResult()) {
    (void)angle.result().evaluate(viewBox, metrics);
  }
  (void)ParseMathInteger(components.front());
  return 0;
}

}  // namespace donner::css::parser
