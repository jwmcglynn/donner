#pragma once
/// @file

#include <algorithm>
#include <string>
#include <string_view>

#include "donner/base/Utils.h"

namespace donner::svg::parser {

/**
 * The text of an attribute with a CSS grammar, with every CSS comment replaced by spaces, so that a
 * parser that does not know comments can read it. An unterminated comment runs to the end.
 *
 * Only for grammars without functions and strings, where a comment separates tokens as white space
 * does. Offsets in \ref text match the attribute, so they can be used in diagnostics.
 *
 * See https://www.w3.org/TR/2026/CR-SVG2-20261006/types.html#syntax.
 */
class CssAttributeText {
public:
  /// Reads \p value, which must outlive this object.
  explicit CssAttributeText(std::string_view value UTILS_LIFETIME_BOUND) : value_(value) {
    size_t start = value.find("/*");
    if (start == std::string_view::npos) {
      return;
    }

    blanked_ = value;
    while (start != std::string_view::npos) {
      const size_t close = value.find("*/", start + 2);
      const size_t end = close == std::string_view::npos ? value.size() : close + 2;
      std::fill(blanked_.begin() + start, blanked_.begin() + end, ' ');
      start = value.find("/*", end);
    }
  }

  /// The attribute text without comments.
  std::string_view text() const UTILS_LIFETIME_BOUND {
    return blanked_.empty() ? value_ : std::string_view(blanked_);
  }

private:
  std::string_view value_;
  std::string blanked_;  ///< Copy of the value without comments, empty if it has none.
};

}  // namespace donner::svg::parser
