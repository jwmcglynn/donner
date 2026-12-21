#include "donner/svg/SVGViewElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGUnknownElement.h"
#include "donner/svg/core/PreserveAspectRatio.h"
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
  EXPECT_THAT(view->type(), Eq(ElementType::View));
  EXPECT_THAT(view->tryCast<SVGViewElement>(), Ne(std::nullopt));
}

/// @test `SVGViewElement` derives from `SVGElement`, not `SVGGraphicsElement`, per the IDL.
TEST(SVGViewElementTests, IsNotAGraphicsElement) {
  auto view = instantiateSubtreeElement(R"(<view viewBox="0 0 10 10" />)");

  EXPECT_THAT(view->tryCast<SVGGraphicsElement>(), Eq(std::nullopt));
}

/// @test A `<view>` without attributes has no viewBox and the initial `xMidYMid meet`.
TEST(SVGViewElementTests, Defaults) {
  auto view = instantiateSubtreeElementAs<SVGViewElement>("<view />");

  EXPECT_THAT(view->viewBox(), Eq(std::nullopt));
  EXPECT_THAT(view->preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMidYMid,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

/// @test `viewBox` and `preserveAspectRatio` are parsed into typed values.
TEST(SVGViewElementTests, ParsesViewBoxAndPreserveAspectRatio) {
  auto view = instantiateSubtreeElementAs<SVGViewElement>(
      R"(<view viewBox="10 20 30 40" preserveAspectRatio="xMinYMax slice" />)");

  EXPECT_THAT(view->viewBox(), testing::Optional(Eq(Box2d::FromXYWH(10.0, 20.0, 30.0, 40.0))));
  EXPECT_THAT(view->preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMax,
                                     PreserveAspectRatio::MeetOrSlice::Slice}));
}

/// @test Invalid values fall back to no viewBox and the initial preserveAspectRatio.
TEST(SVGViewElementTests, InvalidValuesFallBack) {
  auto view = instantiateSubtreeElementAs<SVGViewElement>(
      R"(<view viewBox="0 0 -1" preserveAspectRatio="sideways" />)");

  EXPECT_THAT(view->viewBox(), Eq(std::nullopt));
  EXPECT_THAT(view->preserveAspectRatio(), Eq(PreserveAspectRatio()));
}

/// @test The setters update the values the getters return, for a view created through the DOM.
TEST(SVGViewElementTests, SetViewBoxAndPreserveAspectRatio) {
  SVGDocument document;
  SVGViewElement view = SVGViewElement::Create(document);
  EXPECT_THAT(view.type(), Eq(ElementType::View));
  EXPECT_EQ(view.tagName(), "view");

  const Box2d viewBox = Box2d::FromXYWH(1.0, 2.0, 11.0, 22.0);
  view.setViewBox(viewBox);
  view.setPreserveAspectRatio(PreserveAspectRatio::None());

  EXPECT_THAT(view.viewBox(), testing::Optional(Eq(viewBox)));
  EXPECT_THAT(view.preserveAspectRatio(), Eq(PreserveAspectRatio::None()));

  view.setViewBox(std::nullopt);
  EXPECT_THAT(view.viewBox(), Eq(std::nullopt));
}

/// @test Editing or removing the attributes by name updates the typed values.
TEST(SVGViewElementTests, AttributeEditsUpdateTypedValues) {
  auto view = instantiateSubtreeElementAs<SVGViewElement>(R"(<view viewBox="0 0 10 10" />)");

  view->setAttribute("viewBox", "5 5 20 20");
  view->setAttribute("preserveAspectRatio", "xMaxYMid meet");

  EXPECT_THAT(view->viewBox(), testing::Optional(Eq(Box2d::FromXYWH(5.0, 5.0, 20.0, 20.0))));
  EXPECT_THAT(view->preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMaxYMid,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));

  view->removeAttribute("viewBox");
  view->removeAttribute("preserveAspectRatio");

  EXPECT_THAT(view->viewBox(), Eq(std::nullopt));
  EXPECT_THAT(view->preserveAspectRatio(), Eq(PreserveAspectRatio()));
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
