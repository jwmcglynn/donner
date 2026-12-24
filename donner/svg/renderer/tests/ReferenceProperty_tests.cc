/// @file
/// The `none | <url>` grammar of `marker-start`, `marker-mid`, `marker-end`, the `marker` shorthand
/// and `mask`: `none` cancels an inherited or cascaded reference, a quoted `url("#m")` equals
/// `url(#m)`, and a value with trailing tokens is invalid. Each document renders like one authored
/// with the effective value, both when parsed and when the value is set at runtime.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg {
namespace {

using testing::Optional;

/// Marker `#m` draws a red square and marker `#n` a blue bar, both centered on each vertex; mask
/// `#k` keeps the left half of the canvas.
constexpr std::string_view kDefs =
    "<defs><marker id='m' markerUnits='userSpaceOnUse' markerWidth='4' markerHeight='4' refX='2' "
    "refY='2'><rect width='4' height='4' fill='red'/></marker><marker id='n' "
    "markerUnits='userSpaceOnUse' markerWidth='4' markerHeight='4' refX='2' refY='2'><rect "
    "width='1' height='4' fill='blue'/></marker><mask id='k' maskUnits='userSpaceOnUse' x='0' "
    "y='0' "
    "width='16' height='16'><rect width='8' height='16' fill='white'/></mask></defs>";

/// A three-vertex path with \p attributes, inside a group with \p groupAttributes.
std::string Path(std::string_view groupAttributes, std::string_view attributes) {
  return std::string(kDefs) + "<g " + std::string(groupAttributes) +
         "><path id='p' d='M3 3 L8 13 L13 3' fill='none' stroke='black' " +
         std::string(attributes) + "/></g>";
}

/// A blue rect with \p attributes, after a stylesheet \p css.
std::string Rect(std::string_view css, std::string_view attributes) {
  return std::string(kDefs) + (css.empty() ? "" : "<style>" + std::string(css) + "</style>") +
         "<rect id='p' x='2' y='2' width='12' height='12' fill='blue' " + std::string(attributes) +
         "/>";
}

/// A document as authored, and the document authored with the value that takes effect.
struct ParseCase {
  const char* name;      //!< Label for the comparison outputs.
  std::string body;      //!< Document content as authored.
  std::string expected;  //!< Document content with the effective value.
};

void PrintTo(const ParseCase& value, std::ostream* os) {
  *os << value.name;
}

class ReferencePropertyParseTest : public testing::TestWithParam<ParseCase> {};

TEST_P(ReferencePropertyParseTest, RendersTheEffectiveValue) {
  const ParseCase& item = GetParam();
  SVGDocument document = instantiateSubtree(item.body);
  SVGDocument expected = instantiateSubtree(item.expected);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                       RenderDocumentWithActiveBackend(expected), item.name,
                                       editor::tests::PixelmatchIdentityParams());
}

std::vector<ParseCase> ParseCases() {
  std::vector<ParseCase> cases;
  for (const std::string property : {"marker-start", "marker-mid", "marker-end"}) {
    const std::string url = property + "='url(#m)'";
    cases.push_back({"none-cancels-inherited", Path(url, property + "='none'"), Path("", "")});
    cases.push_back({"quoted-url", Path("", property + "='url(\"#m\")'"), Path("", url)});
    cases.push_back({"single-quoted-url-in-style",
                     Path("", "style=\"" + property + ": url('#m')\""), Path("", url)});
    cases.push_back(
        {"trailing-tokens-apply-initial", Path(url, property + "='url(#n) junk'"), Path("", "")});
  }
  cases.push_back({"shorthand-none-cancels-inherited",
                   Path("style='marker: url(#m)'", "style='marker: none'"), Path("", "")});
  cases.push_back({"shorthand-quoted-url", Path("", "style='marker: url(\"#m\")'"),
                   Path("", "style='marker: url(#m)'")});
  cases.push_back({"mask-none-cancels-cascaded",
                   Rect("rect { mask: url(#k) }", "style='mask: none'"), Rect("", "")});
  cases.push_back({"mask-quoted-url", Rect("", "mask='url(\"#k\")'"), Rect("", "mask='url(#k)'")});
  // The rest of a valid `<mask-layer>` value is accepted and not rendered; the first reference
  // applies.
  cases.push_back({"mask-layer-list-keeps-first-reference",
                   Rect("", "style='mask: url(#k) no-repeat alpha, none'"),
                   Rect("", "mask='url(#k)'")});
  cases.push_back({"mask-trailing-tokens-ignored",
                   Rect("rect { mask: url(#k) }", "style='mask: url(#k) junk; mask: none junk'"),
                   Rect("", "mask='url(#k)'")});
  return cases;
}

std::string ParseCaseName(const testing::TestParamInfo<ParseCase>& info) {
  std::string name = std::to_string(info.index) + "_" + info.param.name;
  for (char& c : name) {
    if (c == '-') {
      c = '_';
    }
  }
  return name;
}

INSTANTIATE_TEST_SUITE_P(Values, ReferencePropertyParseTest, testing::ValuesIn(ParseCases()),
                         ParseCaseName);

/// How a runtime edit sets `none`.
enum class Route {
  Attribute,  //!< `setAttribute` of the presentation attribute.
  Style,      //!< `setAttribute("style", ...)`.
};

std::ostream& operator<<(std::ostream& os, Route route) {
  return os << (route == Route::Attribute ? "Attribute" : "Style");
}

class ReferencePropertyNoneEditTest
    : public testing::TestWithParam<std::tuple<const char*, Route, bool>> {};

// Setting a marker property to `none` at runtime removes its markers, before and after a first
// render, like a document whose path has no marker property.
TEST_P(ReferencePropertyNoneEditTest, NoneRemovesTheMarkers) {
  const auto& [property, route, renderFirst] = GetParam();
  SVGDocument document = instantiateSubtree(Path("", std::string(property) + "='url(#m)'"));
  if (renderFirst) {
    (void)RenderDocumentWithActiveBackend(document);
  }
  std::optional<SVGElement> path = document.querySelector("#p");
  ASSERT_THAT(path, Optional(testing::_));
  if (route == Route::Attribute) {
    path->setAttribute(property, "none");
  } else {
    path->setAttribute("style", std::string(property) + ": none");
  }

  SVGDocument expected = instantiateSubtree(Path("", ""));
  std::ostringstream label;
  label << property << "-" << route << (renderFirst ? "-after-render" : "-before-render");
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                       RenderDocumentWithActiveBackend(expected), label.str(),
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(
    Edits, ReferencePropertyNoneEditTest,
    testing::Combine(testing::Values("marker-start", "marker-mid", "marker-end"),
                     testing::Values(Route::Attribute, Route::Style), testing::Bool()),
    [](const testing::TestParamInfo<std::tuple<const char*, Route, bool>>& info) {
      std::ostringstream name;
      name << std::get<0>(info.param) << "_" << std::get<1>(info.param)
           << (std::get<2>(info.param) ? "_AfterRender" : "_BeforeRender");
      std::string result = name.str();
      for (char& c : result) {
        if (c == '-') {
          c = '_';
        }
      }
      return result;
    });

}  // namespace
}  // namespace donner::svg
