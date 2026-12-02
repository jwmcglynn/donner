#include <gtest/gtest.h>

#include <cmath>
#include <fstream>
#include <numbers>
#include <sstream>
#include <string>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"

namespace donner::svg {
namespace {

std::string LoadOpticalPillFixture() {
  std::ifstream file("donner/svg/renderer/testdata/regressions/optical_pill_button.svg");
  EXPECT_TRUE(file.is_open()) << "Failed to open optical_pill_button.svg fixture";
  std::ostringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

SVGDocument ParseFixture(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError()) << (parsed.hasError() ? parsed.error().reason.str() : "");
  return std::move(parsed.result());
}

std::string ReplaceOnce(std::string text, std::string_view from, std::string_view to) {
  const size_t pos = text.find(from);
  EXPECT_NE(pos, std::string::npos) << "Did not find substring: " << from;
  if (pos != std::string::npos) {
    text.replace(pos, from.size(), to);
  }
  return text;
}

TEST(OpticalPillButtonTest, LeadingInset8pxUsesCapHeightMaxBranchAndRenders) {
  const std::string source = LoadOpticalPillFixture();
  SVGDocument doc = ParseFixture(source);

  const RendererBitmap bitmap = RenderDocumentWithActiveBackend(doc);

  // Roboto-Regular-UI.ttf: unitsPerEm=2048, sCapHeight=1456 -> 1cap at 16px = 11.375px.
  // 1lh = 20px, --inset = 8px, --space = 16px.
  constexpr double kInset = 8.0;
  constexpr double kSpace = 16.0;
  constexpr double kLh = 20.0;
  constexpr double kCap = 1456.0 / 2048.0 * 16.0;  // 11.375
  constexpr double kRadius = kInset + 0.5 * kLh;   // 18.0
  // max(8, 16 - (20 - 11.375)/2) = max(8, 11.6875) = 11.6875 (RHS branch).
  constexpr double kIconGap = kSpace - (kLh - kCap) / 2.0;
  static_assert(kIconGap > kInset);
  const double kTextEnd = kSpace + kRadius * (1.0 - std::numbers::pi / 4.0);

  auto label = doc.querySelector("#label");
  ASSERT_TRUE(label.has_value());
  const double labelAdvance = label->cast<SVGTextElement>().getComputedTextLength();
  if (ActiveRendererSupportsFeature(RendererBackendFeature::TextFull)) {
    EXPECT_NEAR(labelAdvance, 63.6016, 0.25);
  } else if (ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    EXPECT_GT(labelAdvance, 50.0);
  } else {
    EXPECT_DOUBLE_EQ(labelAdvance, 0.0);
  }

  const double expectedWidth = kInset + kLh + kIconGap + 63.6016 + kTextEnd;
  const double expectedHeight = kRadius * 2.0;  // 36.0

  EXPECT_EQ(doc.canvasSize(), Vector2i(static_cast<int>(std::round(expectedWidth)),
                                       static_cast<int>(std::round(expectedHeight))));
  EXPECT_EQ(bitmap.dimensions, doc.canvasSize());
  EXPECT_FALSE(bitmap.empty());

  auto pill = doc.querySelector("#pill");
  ASSERT_TRUE(pill.has_value());
  const auto pillBounds = pill->cast<SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(pillBounds.has_value());
  if (ActiveRendererSupportsFeature(RendererBackendFeature::TextFull)) {
    EXPECT_NEAR(pillBounds->width(), expectedWidth, 0.05);
  } else {
    // Without full HarfBuzz/FreeType OS/2 metrics, 1cap falls back (~0.1px width diff).
    EXPECT_NEAR(pillBounds->width(), expectedWidth, 0.15);
  }
  EXPECT_NEAR(pillBounds->height(), expectedHeight, 0.05);

  // #icon-disc has r=12 inside #icon scaled by (1lh / 24px) = 20/24 -> 20x20 box centered at
  // (18, 18).
  auto iconDisc = doc.querySelector("#icon-disc");
  ASSERT_TRUE(iconDisc.has_value());
  const auto iconBounds = iconDisc->cast<SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(iconBounds.has_value());
  EXPECT_NEAR(iconBounds->topLeft.x, 8.0, 0.05);
  EXPECT_NEAR(iconBounds->topLeft.y, 8.0, 0.05);
  EXPECT_NEAR(iconBounds->width(), 20.0, 0.05);
  EXPECT_NEAR(iconBounds->height(), 20.0, 0.05);
}

TEST(OpticalPillButtonTest, IncreasingInsetTo12pxSwitchesMaxBranch) {
  const std::string source =
      ReplaceOnce(LoadOpticalPillFixture(), "--inset: 8px;", "--inset: 12px;");
  SVGDocument doc = ParseFixture(source);

  std::ignore = RenderDocumentWithActiveBackend(doc);

  constexpr double kInset = 12.0;
  constexpr double kSpace = 16.0;
  constexpr double kLh = 20.0;
  constexpr double kRadius = kInset + 0.5 * kLh;  // 22.0
  // max(12, 11.6875) = 12.0 (LHS branch).
  constexpr double kIconGap = kInset;
  const double kTextEnd = kSpace + kRadius * (1.0 - std::numbers::pi / 4.0);
  const double expectedWidth = kInset + kLh + kIconGap + 63.6016 + kTextEnd;
  const double expectedHeight = kRadius * 2.0;  // 44.0

  auto pill = doc.querySelector("#pill");
  ASSERT_TRUE(pill.has_value());
  const auto pillBounds = pill->cast<SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(pillBounds.has_value());
  EXPECT_NEAR(pillBounds->width(), expectedWidth, 0.05);
  EXPECT_NEAR(pillBounds->height(), expectedHeight, 0.05);

  auto iconDisc = doc.querySelector("#icon-disc");
  ASSERT_TRUE(iconDisc.has_value());
  const auto iconBounds = iconDisc->cast<SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(iconBounds.has_value());
  EXPECT_NEAR(iconBounds->topLeft.x, 12.0, 0.05);
  EXPECT_NEAR(iconBounds->topLeft.y, 12.0, 0.05);
  EXPECT_NEAR(iconBounds->width(), 20.0, 0.05);
  EXPECT_NEAR(iconBounds->height(), 20.0, 0.05);
}

TEST(OpticalPillButtonTest, TrailingAndNoneVariantsAdjustLayoutAndVisibility) {
  const std::string trailingSource =
      ReplaceOnce(LoadOpticalPillFixture(), R"(data-icon="leading")", R"(data-icon="trailing")");
  SVGDocument trailingDoc = ParseFixture(trailingSource);
  std::ignore = RenderDocumentWithActiveBackend(trailingDoc);

  const auto trailingPill =
      trailingDoc.querySelector("#pill")->cast<SVGGeometryElement>().worldBounds();
  const auto trailingIcon =
      trailingDoc.querySelector("#icon-disc")->cast<SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(trailingPill.has_value());
  ASSERT_TRUE(trailingIcon.has_value());
  // Trailing icon center is pillWidth - 18 -> left edge is pillWidth - 28.
  EXPECT_NEAR(trailingIcon->topLeft.x, trailingPill->width() - 28.0, 0.05);
  EXPECT_NEAR(trailingIcon->topLeft.y, 8.0, 0.05);

  const std::string noneSource =
      ReplaceOnce(LoadOpticalPillFixture(), R"(data-icon="leading")", R"(data-icon="none")");
  SVGDocument noneDoc = ParseFixture(noneSource);
  std::ignore = RenderDocumentWithActiveBackend(noneDoc);

  const double kTextEnd = 16.0 + 18.0 * (1.0 - std::numbers::pi / 4.0);
  const double expectedNoneWidth = kTextEnd * 2.0 + 63.6016;
  const auto nonePill = noneDoc.querySelector("#pill")->cast<SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(nonePill.has_value());
  EXPECT_NEAR(nonePill->width(), expectedNoneWidth, 0.05);
  EXPECT_LT(nonePill->width(), trailingPill->width());
  EXPECT_EQ(noneDoc.querySelector("#icon")->getComputedStyle().display.get(), Display::None);
}

TEST(OpticalPillButtonTest, InvalidDimensionalMathFallsBackToEarlierValidDeclaration) {
  SVGDocument doc = ParseFixture(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
      <style>
        #box {
          width: 48px;
          width: calc(10px + 20deg);
          height: 24px;
        }
      </style>
      <rect id="box" x="0" y="0"/>
    </svg>
  )svg");
  std::ignore = RenderDocumentWithActiveBackend(doc);
  const auto bounds = doc.querySelector("#box")->cast<SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(bounds.has_value());
  EXPECT_NEAR(bounds->width(), 48.0, 1e-3);
  EXPECT_NEAR(bounds->height(), 24.0, 1e-3);
}

}  // namespace
}  // namespace donner::svg
