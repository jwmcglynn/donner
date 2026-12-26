

#pragma once
/// @file

#include <string_view>

namespace donner::svg {

/// The user agent stylesheet to be used by default on all SVG documents.
/// @see https://www.w3.org/TR/SVG2/styling.html#UAStyleSheet
constexpr std::string_view kUserAgentStylesheet = R"(
@namespace url(http://www.w3.org/2000/svg);
@namespace xml url(http://www.w3.org/XML/1998/namespace);

*|style { display: none !important; }
*|symbol { display: none !important; }

svg:not(:root), image, marker, pattern, symbol { overflow: hidden; }

*:not(svg),
*:not(foreignObject) > svg {
  transform-origin: 0 0;
}

a:link, a:visited {
  cursor: pointer;
}
)";

/// The user agent stylesheet for OpenType `SVG ` table glyph documents, adding the OpenType SVG
/// profile rules on top of \ref kUserAgentStylesheet.
constexpr std::string_view kOpenTypeSvgGlyphUserAgentStylesheet = R"(
@namespace url(http://www.w3.org/2000/svg);
@namespace xml url(http://www.w3.org/XML/1998/namespace);

*|style { display: none !important; }
*|symbol { display: none !important; }

svg:not(:root), image, marker, pattern, symbol { overflow: hidden; }

*:not(svg),
*:not(foreignObject) > svg {
  transform-origin: 0 0;
}

a:link, a:visited {
  cursor: pointer;
}

text, foreignObject {
  display: none !important;
}

:root {
  fill: context-fill;
  stroke: context-stroke;
}
)";

}  // namespace donner::svg
