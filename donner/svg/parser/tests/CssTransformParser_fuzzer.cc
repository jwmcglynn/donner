#include <array>
#include <cmath>
#include <string_view>

#include "donner/base/Utils.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/parser/CssTransformParser.h"

namespace donner::svg::parser {

/// Fuzzer entry point, see https://llvm.org/docs/LibFuzzer.html
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  // NOLINTNEXTLINE: Allow reinterpret_cast
  const std::string_view input(reinterpret_cast<const char*>(data), size);

  // Tokenize the fuzzed string the same way the CSS "transform" property value would be
  // tokenized before reaching CssTransformParser, e.g. "rotate(45deg) translate(1px, 2px)".
  std::vector<css::ComponentValue> components = css::parser::ValueParser::Parse(input);

  auto result = CssTransformParser::Parse(components);
  if (!result.hasResult()) {
    return 0;
  }

  const CssTransform& cssTransform = result.result();
  // A successfully parsed transform must be finite.
  UTILS_RELEASE_ASSERT(cssTransform.isFinite());

  const std::array<Box2d, 4> kReferenceBoxes = {
      Box2d::FromXYWH(0.0, 0.0, 0.0, 0.0),
      Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0),
      Box2d::FromXYWH(-50.0, -25.0, 800.0, 600.0),
      Box2d::FromXYWH(0.0, 0.0, 1e150, 1e150),
  };

  FontMetrics zeroMetrics = FontMetrics::DefaultsWithFontSize(0.0);
  zeroMetrics.lhPx = 0.0;
  zeroMetrics.rootLhPx = 0.0;
  zeroMetrics.viewportSize = Vector2d(0.0, 0.0);

  FontMetrics largeMetrics = FontMetrics::DefaultsWithFontSize(1e150);
  largeMetrics.lhPx = 1e150;
  largeMetrics.rootLhPx = 1e150;
  largeMetrics.viewportSize = Vector2d(1e150, 1e150);

  const std::array<FontMetrics, 3> kFontMetricsCases = {
      FontMetrics(),
      zeroMetrics,
      largeMetrics,
  };

  for (const Box2d& referenceBox : kReferenceBoxes) {
    for (const FontMetrics& fontMetrics : kFontMetricsCases) {
      const Transform2d parentFromLocal = cssTransform.compute(referenceBox, fontMetrics);
      for (const double entry : parentFromLocal.data) {
        UTILS_RELEASE_ASSERT(std::isfinite(entry));
      }
      if (const std::optional<Transform2d> maybeParentFromLocal =
              cssTransform.tryCompute(referenceBox, fontMetrics)) {
        for (const double entry : maybeParentFromLocal->data) {
          UTILS_RELEASE_ASSERT(std::isfinite(entry));
        }
      }
    }
  }

  return 0;
}

}  // namespace donner::svg::parser
