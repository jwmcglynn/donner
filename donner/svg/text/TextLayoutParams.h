#pragma once
/// @file

#include <optional>

#include "donner/base/Box.h"
#include "donner/base/Length.h"
#include "donner/base/RcString.h"
#include "donner/base/RelativeLengthMetrics.h"
#include "donner/base/SmallVector.h"
#include "donner/svg/core/Direction.h"
#include "donner/svg/core/FontKerning.h"
#include "donner/svg/core/LengthAdjust.h"
#include "donner/svg/core/TextAnchor.h"
#include "donner/svg/core/WritingMode.h"

namespace donner::svg {

/**
 * Layout-only parameters consumed by TextEngine.
 *
 * Baseline alignment (`dominant-baseline` / `alignment-baseline`) is resolved per span into
 * \ref donner::svg::components::ComputedTextComponent::TextSpan::alignmentBaseline rather than
 * carried here, since each span may resolve a different baseline.
 */
struct TextLayoutParams {
  SmallVector<RcString, 1> fontFamilies;
  Lengthd fontSize;
  Box2d viewBox;
  FontMetrics fontMetrics;
  TextAnchor textAnchor = TextAnchor::Start;
  WritingMode writingMode = WritingMode::HorizontalTb;
  FontKerning fontKerning = FontKerning::Auto;
  std::optional<double> fontSizeAdjust;
  double letterSpacingPx = 0.0;
  double wordSpacingPx = 0.0;
  std::optional<Lengthd> textLength;
  LengthAdjust lengthAdjust = LengthAdjust::Default;

  /// SVG2 `inline-size` measure in pixels. When greater than 0 (and the writing mode is
  /// horizontal or vertical), the engine wraps glyph runs to this measure, producing stacked
  /// lines. 0 means no wrapping area (ordinary single-line SVG text).
  /// @see https://www.w3.org/TR/SVG2/text.html#InlineSizeProperty
  double inlineSizePx = 0.0;

  /// Signed CSS first-line start margin in pixels. Used only with a positive inlineSizePx;
  /// percentages resolve against the own-area measure before layout; em computes in style.
  /// Does not affect text paths.
  double textIndentPx = 0.0;

  // Later fields go last so positional initializers of the earlier fields stay valid.

  /// `direction` of the `<text>` element, the base direction of its bidi paragraphs.
  Direction direction = Direction::Ltr;
  /// Whether the `<text>` element's own `unicode-bidi` overrides every character to `direction`
  /// (`bidi-override` or `isolate-override`).
  bool bidiOverride = false;
  /// Whether the `<text>` element's own `unicode-bidi` is `plaintext`: each paragraph takes its
  /// base direction from its first strong character instead of `direction`.
  bool bidiPlaintext = false;
  /// Resolved CSS `line-height` in pixels when explicitly specified (not `normal`).
  /// When set (including `0.0`), inline-size wrapping uses this exact line advance instead of
  /// falling back to the font's normal line-height metrics.
  std::optional<double> lineHeightPx;
};

}  // namespace donner::svg
