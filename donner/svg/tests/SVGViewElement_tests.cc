#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGUnknownElement.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::Eq;
using testing::Ne;

namespace donner::svg {

/// @test A `<view>` element parses to a known element type, not an unknown element.
TEST(SVGViewElementTests, RecognizedElementType) {
  auto view = instantiateSubtreeElement(R"(<view id="v" viewBox="0 0 10 10" />)");

  EXPECT_THAT(view->type(), Ne(ElementType::Unknown));
  EXPECT_THAT(view->tryCast<SVGUnknownElement>(), Eq(std::nullopt));
  EXPECT_EQ(view->tagName(), "view");
}

/// @test `SVGViewElement` derives from `SVGElement`, not `SVGGraphicsElement`, per the IDL.
TEST(SVGViewElementTests, IsNotAGraphicsElement) {
  auto view = instantiateSubtreeElement(R"(<view viewBox="0 0 10 10" />)");

  EXPECT_THAT(view->tryCast<SVGGraphicsElement>(), Eq(std::nullopt));
}

/// @test A `<view>` element, with a viewBox and children, changes no pixels.
TEST(SVGViewElementTests, NotRenderedChangesNoPixels) {
  const AsciiImage withView = RendererTestUtils::renderToAsciiImage(R"(
    <svg width="16" height="16">
      <rect x="4" y="4" width="8" height="8" fill="white"/>
      <view id="zoom" viewBox="4 4 8 8" preserveAspectRatio="none">
        <title>Zoomed</title>
        <circle cx="8" cy="8" r="6" fill="white"/>
      </view>
    </svg>
  )");

  const AsciiImage withoutView = RendererTestUtils::renderToAsciiImage(R"(
    <svg width="16" height="16">
      <rect x="4" y="4" width="8" height="8" fill="white"/>
    </svg>
  )");

  EXPECT_EQ(withView.generated, withoutView.generated);
}

}  // namespace donner::svg
