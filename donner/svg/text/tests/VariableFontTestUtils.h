#pragma once

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/svg/core/FontVariationSettings.h"
#include "donner/svg/text/TextBackend.h"

namespace donner::svg::tests {

struct VariableGlyphMetrics {
  int glyph;
  double advance;
  double left;
  double bottom;
  double right;
  double top;
};

inline void ExpectVariableMetrics(TextBackend& backend, FontHandle font, std::string_view text,
                                  std::uint32_t tag, double value,
                                  std::span<const VariableGlyphMetrics> expected) {
  SCOPED_TRACE(text);
  FontVariationSettings settings;
  ASSERT_THAT(settings.set(0x6f70737au, 40.0), testing::IsTrue());  // opsz
  ASSERT_THAT(settings.set(tag, value), testing::IsTrue());

  constexpr float kFontSize = 40.0f;
  constexpr double kUnitsPerPixel = 2048.0 / kFontSize;
  const auto run =
      backend.shapeRunWithVariations(font, kFontSize, text, 0, text.size(), false,
                                     TextOrientation::Mixed, FontVariant::Normal, false, settings);
  ASSERT_THAT(run.glyphs, testing::SizeIs(expected.size()));
  for (std::size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE(i);
    const auto& actual = run.glyphs[i];
    const auto& metric = expected[i];
    ASSERT_THAT(actual.glyphIndex, testing::Eq(metric.glyph));

    // HarfBuzz includes pair positioning in the previous advance. The simple shaper
    // records it before the next glyph. Compare the resulting displacement in font units.
    const double kern = i + 1 < expected.size() ? run.glyphs[i + 1].xKern : 0.0;
    EXPECT_THAT((actual.xAdvance + kern) * kUnitsPerPixel,
                testing::DoubleNear(metric.advance, 1.0));

    const Path outline =
        backend.glyphOutlineWithVariations(font, actual.glyphIndex, 1.0f, true, settings);
    ASSERT_THAT(outline.commands(), testing::Not(testing::IsEmpty()));
    const auto bounds = outline.bounds();
    // FreeType produces 26.6 coordinates. Compare with one grid unit of the fontTools
    // bounds, reflecting the font's upward Y axis into SVG coordinates.
    constexpr double kGridUnit = 1.0 / 64.0;
    EXPECT_THAT(bounds.topLeft, Vector2Eq(testing::DoubleNear(metric.left, kGridUnit),
                                          testing::DoubleNear(-metric.top, kGridUnit)));
    EXPECT_THAT(bounds.bottomRight, Vector2Eq(testing::DoubleNear(metric.right, kGridUnit),
                                              testing::DoubleNear(-metric.bottom, kGridUnit)));
  }
}

// Independent RobotoFlex.subset.ttf reference at opsz=40. Glyph IDs and integer advances
// come from hb-shape --no-glyph-names. Bounds are from the fontTools 4.53 BoundsPen on
// each static instance, with the remaining axes pinned at their declared defaults.
inline void ExpectRobotoFlexMetrics(TextBackend& backend, FontHandle font) {
  constexpr VariableGlyphMetrics kThin[] = {
      {53, 1040, 16.5830, 0, 1023.1025, 1456},
      {73, 1003, 138.5171, 0, 875.4067, 1493.6172},
      {74, 330, 119.2852, 0, 211.5386, 1370.8110},
      {79, 1003, 138.5171, 0, 874.4663, 998.8896},
  };
  constexpr VariableGlyphMetrics kGrade[] = {
      {40, 1255, 119.6362, -24.7021, 1146.1431, 1480.7021},
      {83, 580, 142.1064, 0, 599.5449, 1003.5918},
      {66, 987, 92.1064, -16.2915, 871.9834, 1003.5918},
      {69, 1047, 86.6362, -20, 891.4536, 1493.6172},
      {70, 962, 92.6362, -24.7021, 887.3345, 1003.5918},
  };
  ExpectVariableMetrics(backend, font, "Thin", 0x77676874u, 100.0, kThin);     // wght
  ExpectVariableMetrics(backend, font, "Grade", 0x47524144u, -200.0, kGrade);  // GRAD
}

}  // namespace donner::svg::tests
