#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <ostream>
#include <string>
#include <tuple>
#include <vector>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

namespace donner::svg {
namespace {

TEST(RendererAnimationStyleBase, PaintContextUsesSampledInstanceStyles) {
  struct Case {
    const char* name;
    const char* animated;
    const char* expected;
  };
  for (const Case item : {
           Case{"same-frame-current-color",
                "<rect width='16' height='16' color='black'>"
                "<animate attributeName='fill' from='currentColor' to='blue' dur='2s'/>"
                "<set attributeName='color' to='red'/></rect>",
                "<rect width='16' height='16' fill='#800080'/>"},
           Case{"stroke-sampled-current-color",
                "<path d='M0 8H16' stroke-width='16' color='black'>"
                "<animate attributeName='stroke' from='currentColor' to='blue' dur='2s'/>"
                "<set attributeName='color' to='red'/></path>",
                "<rect width='16' height='16' fill='#800080'/>"},
           Case{"sampled-parent-declared-after-child",
                "<g color='black'><rect width='16' height='16'>"
                "<animate attributeName='fill' from='currentColor' to='blue' dur='2s'/>"
                "</rect><set attributeName='color' to='red'/></g>",
                "<rect width='16' height='16' fill='#800080'/>"},
           Case{"important-current-color",
                "<rect width='16' height='16' style='color:lime!important'>"
                "<animate attributeName='fill' from='currentColor' to='blue' dur='2s'/>"
                "<set attributeName='color' to='red'/></rect>",
                "<rect width='16' height='16' fill='#008080'/>"},
           Case{"important-fill",
                "<rect width='16' height='16' style='fill:yellow!important'>"
                "<animate attributeName='fill' from='currentColor' to='blue' dur='2s'/>"
                "<set attributeName='color' to='red'/></rect>",
                "<rect width='16' height='16' fill='yellow'/>"},
           Case{"shadow-instance-colors",
                "<defs><rect id='shape' width='8' height='16'>"
                "<animate attributeName='fill' from='currentColor' to='black' dur='2s'/>"
                "</rect></defs><use href='#shape' color='red'/>"
                "<use href='#shape' x='8' color='blue'/>"
                "<use href='#shape' x='16' color='red'/>",
                "<rect width='8' height='16' fill='#800000'/>"
                "<rect x='8' width='8' height='16' fill='#000080'/>"
                "<rect x='16' width='8' height='16' fill='#800000'/>"},
           Case{"color-current-color-parent",
                "<g color='red'><rect width='16' height='16' color='lime' fill='currentColor'>"
                "<animate attributeName='color' from='currentColor' to='blue' dur='2s'/>"
                "</rect></g>",
                "<rect width='16' height='16' fill='#800080'/>"},
           Case{"lower-inherited-paint",
                "<g fill='red'><rect width='16' height='16' fill='lime'>"
                "<set attributeName='fill' to='inherit'/>"
                "<animate attributeName='fill' to='black' dur='2s'/></rect></g>",
                "<rect width='16' height='16' fill='#800000'/>"},
           Case{"lower-unset-paint",
                "<g fill='red'><rect width='16' height='16' fill='lime'>"
                "<set attributeName='fill' to='unset'/>"
                "<animate attributeName='fill' to='black' dur='2s'/></rect></g>",
                "<rect width='16' height='16' fill='#800000'/>"},
           Case{"explicit-child-paint",
                "<g><set attributeName='fill' to='red'/>"
                "<set attributeName='stroke' to='red'/><set attributeName='color' to='red'/>"
                "<rect width='8' height='8' fill='blue' stroke='none'/>"
                "<path d='M8 4H16' stroke='blue' stroke-width='8'/>"
                "<rect y='8' width='16' height='8' color='blue' fill='currentColor' "
                "stroke='none'/></g>",
                "<rect width='16' height='16' fill='blue'/>"},
           Case{"sampled-interpolation-mode",
                "<rect width='16' height='16' color-interpolation='sRGB'>"
                "<animate attributeName='fill' from='black' to='white' dur='2s'/>"
                "<set attributeName='color-interpolation' to='linearRGB'/></rect>",
                "<rect width='16' height='16' fill='#bcbcbc'/>"},
           Case{"contextual-url-fallback",
                "<rect width='16' height='16' color='black' fill='url(#missing) currentColor'>"
                "<animate attributeName='fill' to='none' calcMode='discrete' dur='4s'/>"
                "<set attributeName='color' to='red'/></rect>",
                "<rect width='16' height='16' fill='red'/>"},
       }) {
    SCOPED_TRACE(item.name);
    auto document =
        instantiateSubtree(item.animated, parser::SVGParser::Options(), Vector2i(24, 16));
    auto expected =
        instantiateSubtree(item.expected, parser::SVGParser::Options(), Vector2i(24, 16));
    const std::string source(document.source());
    document.setTime(1);
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                         RenderDocumentWithActiveBackend(expected), item.name,
                                         editor::tests::PixelmatchIdentityParams());
    document.setTime(0.5);
    std::ignore = RenderDocumentWithActiveBackend(document);
    document.setTime(1);
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        std::string(item.name) + "-resampled", editor::tests::PixelmatchIdentityParams());
    EXPECT_EQ(document.source(), source);
  }
}

TEST(RendererAnimationStyleBase, InvalidPaintEndpointsPreserveLowerLayers) {
  struct Case {
    const char* name;
    const char* operands;
    double time;
    const char* expected;
  };
  for (const Case item : {
           Case{"invalid-later-endpoint", "from='blue' to='not-a-color'", 0.5, "red"},
           Case{"invalid-later-keyframe", "values='blue;lime;not-a-color'", 0.5, "red"},
           Case{"ignored-operands-with-values",
                "values='red;blue' from='not-a-color' by='not-a-color'", 1, "#800080"},
           Case{"ignored-by-with-to", "from='red' to='blue' by='not-a-color'", 1, "#800080"},
       }) {
    SCOPED_TRACE(item.name);
    auto document = instantiateSubtree(
        "<rect width='16' height='16' fill='black'>"
        "<set attributeName='fill' to='red'/>"
        "<animate attributeName='fill' " +
            std::string(item.operands) + " dur='2s'/></rect>",
        parser::SVGParser::Options(), Vector2i(16, 16));
    auto expected = instantiateSubtree(
        "<rect width='16' height='16' fill='" + std::string(item.expected) + "'/>",
        parser::SVGParser::Options(), Vector2i(16, 16));
    document.setTime(item.time);
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                         RenderDocumentWithActiveBackend(expected), item.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, ResourceColorsUseSampledCurrentColor) {
  struct Case {
    const char* name;
    const char* animated;
    const char* expected;
  };
  for (const Case item : {
           Case{"animated-stop-current-color",
                "<defs><linearGradient id='g'><stop color='black'>"
                "<animate attributeName='stop-color' from='currentColor' to='blue' dur='2s'/>"
                "<set attributeName='color' to='red'/></stop></linearGradient></defs>"
                "<rect width='16' height='16' fill='url(#g)'/>",
                "<rect width='16' height='16' fill='#800080'/>"},
           Case{"important-stop-color",
                "<defs><linearGradient id='g'><stop style='stop-color:yellow!important'>"
                "<animate attributeName='stop-color' from='currentColor' to='blue' dur='2s'/>"
                "<set attributeName='color' to='red'/></stop></linearGradient></defs>"
                "<rect width='16' height='16' fill='url(#g)'/>",
                "<rect width='16' height='16' fill='yellow'/>"},
           Case{"animated-flood-current-color",
                "<defs><filter id='f'><feFlood color='black'>"
                "<animate attributeName='flood-color' from='currentColor' to='blue' dur='2s'/>"
                "<set attributeName='color' to='red'/></feFlood></filter></defs>"
                "<rect width='16' height='16' filter='url(#f)'/>",
                "<rect width='16' height='16' fill='#800080'/>"},
       }) {
    SCOPED_TRACE(item.name);
    auto document =
        instantiateSubtree(item.animated, parser::SVGParser::Options(), Vector2i(16, 16));
    auto expected =
        instantiateSubtree(item.expected, parser::SVGParser::Options(), Vector2i(16, 16));
    document.setTime(1);
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                         RenderDocumentWithActiveBackend(expected), item.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, ResourcePaintPreservesComponentBasesAndTypedPriority) {
  for (const bool flood : {false, true}) {
    for (const std::string declaration : {"", "red", "red !important"}) {
      for (const bool typed : {false, true}) {
        SCOPED_TRACE(flood);
        SCOPED_TRACE(declaration);
        SCOPED_TRACE(typed);
        const std::string attribute = flood ? "flood-color" : "stop-color";
        const std::string source =
            flood ? "<defs><filter id='f'><feFlood id='r' flood-color='blue'/>"
                    "</filter></defs><rect width='16' height='16' filter='url(#f)'/>"
                  : "<defs><linearGradient id='g'><stop id='r' stop-color='blue'/>"
                    "</linearGradient></defs><rect width='16' height='16' fill='url(#g)'/>";
        const std::string style =
            declaration.empty() ? "" : "<style>#r {" + attribute + ":" + declaration + ";}</style>";
        auto document = instantiateSubtree(source + style + "<animate href='#r' attributeName='" +
                                               attribute + "' to='black' dur='2s'/>",
                                           parser::SVGParser::Options(), Vector2i(16, 16));
        if (typed) {
          auto target = document.querySelector("#r")->entityHandle();
          auto& color = flood ? target.get<components::FEFloodComponent>().floodColor
                              : target.get<components::StopComponent>().properties.stopColor;
          color.set(css::Color(css::RGBA::RGB(255, 255, 0)), css::Specificity::Override());
        }
        const std::string sourceBefore(document.source());
        for (const double time : {1.0, 3.0, 1.0}) {
          SCOPED_TRACE(time);
          const bool active = time < 2;
          const char* color = typed                             ? "yellow"
                              : declaration == "red !important" ? "red"
                              : declaration.empty()             ? (active ? "#000080" : "blue")
                                                                : (active ? "#800000" : "red");
          auto expected =
              instantiateSubtree("<rect width='16' height='16' fill='" + std::string(color) + "'/>",
                                 parser::SVGParser::Options(), Vector2i(16, 16));
          document.setTime(time);
          editor::tests::CompareBitmapToBitmap(
              RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
              "resource-paint-cascade", editor::tests::PixelmatchIdentityParams());
          EXPECT_EQ(document.source(), sourceBefore);
        }
      }
    }
  }
}

TEST(RendererAnimationStyleBase, AnimatedLightingColorMatchesStaticLighting) {
  for (const std::string primitive : {"feDiffuseLighting", "feSpecularLighting"}) {
    SCOPED_TRACE(primitive);
    const std::string prefix =
        "<defs><filter id='f' x='0' y='0' width='1' height='1'><" + primitive;
    const std::string suffix = "<feDistantLight azimuth='0' elevation='90'/></" + primitive +
                               "></filter></defs><rect width='16' height='16' filter='url(#f)'/>";
    auto document = instantiateSubtree(
        prefix +
            " lighting-color='black'>"
            "<animate attributeName='lighting-color' from='red' to='blue' dur='2s'/>" +
            suffix,
        parser::SVGParser::Options(), Vector2i(16, 16));
    auto expected = instantiateSubtree(prefix + " lighting-color='#800080'>" + suffix,
                                       parser::SVGParser::Options(), Vector2i(16, 16));
    const auto expectedBitmap = RenderDocumentWithActiveBackend(expected);
    EXPECT_THAT(test::PixelAt(expectedBitmap, 8, 8),
                test::Rgba(testing::Gt(0), 0, testing::Gt(0), testing::Gt(0)));
    document.setTime(1);
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document), expectedBitmap,
                                         "animated-" + primitive + "-color",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, LightingColorRespectsContextPriorityAndStyleRemoval) {
  struct Case {
    const char* name;
    const char* attributes;
    const char* animation;
    const char* activeColor;
    const char* baseColor;
    bool typed = false;
  };
  for (const std::string primitive : {"feDiffuseLighting", "feSpecularLighting"}) {
    for (const Case item : {
             Case{
                 "current-color", "color='black' lighting-color='lime'",
                 "<set attributeName='color' to='red'/>"
                 "<animate attributeName='lighting-color' from='currentColor' to='blue' dur='2s'/>",
                 "#800080", "lime"},
             Case{"initial-white", "",
                  "<animate attributeName='lighting-color' to='black' dur='2s'/>", "#808080",
                  "white"},
             Case{"explicit-inherit", "lighting-color='inherit'",
                  "<animate attributeName='lighting-color' to='black' dur='2s'/>", "#800000",
                  "red"},
             Case{"important", "style='lighting-color:yellow!important'",
                  "<animate attributeName='lighting-color' from='red' to='blue' dur='2s'/>",
                  "yellow", "yellow"},
             Case{"typed", "lighting-color='red'",
                  "<animate attributeName='lighting-color' to='black' dur='2s'/>", "yellow",
                  "yellow", true},
         }) {
      SCOPED_TRACE(primitive);
      SCOPED_TRACE(item.name);
      const std::string prefix =
          "<defs><filter id='f' x='0' y='0' width='1' height='1' lighting-color='red'><" +
          primitive + " id='r' ";
      const std::string suffix = "<feDistantLight azimuth='0' elevation='90'/></" + primitive +
                                 "></filter></defs><rect width='16' height='16' filter='url(#f)'/>";
      auto document = instantiateSubtree(prefix + item.attributes + ">" + item.animation + suffix,
                                         parser::SVGParser::Options(), Vector2i(16, 16));
      if (item.typed) {
        auto target = document.querySelector("#r")->entityHandle();
        auto& color = primitive == "feDiffuseLighting"
                          ? target.get<components::FEDiffuseLightingComponent>().lightingColor
                          : target.get<components::FESpecularLightingComponent>().lightingColor;
        color.set(css::Color(css::RGBA::RGB(255, 255, 0)), css::Specificity::Override());
      }
      const std::string source(document.source());
      for (const double time : {1.0, 3.0, 1.0}) {
        SCOPED_TRACE(time);
        auto expected =
            instantiateSubtree(prefix + "lighting-color='" +
                                   (time < 2 ? item.activeColor : item.baseColor) + "'>" + suffix,
                               parser::SVGParser::Options(), Vector2i(16, 16));
        document.setTime(time);
        editor::tests::CompareBitmapToBitmap(
            RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
            "lighting-cascade", editor::tests::PixelmatchIdentityParams());
        EXPECT_EQ(document.source(), source);
      }
      if (std::string_view(item.name) == "important") {
        document.querySelector("#r")->removeAttribute("style");
        auto expected = instantiateSubtree(prefix + "lighting-color='#800080'>" + suffix,
                                           parser::SVGParser::Options(), Vector2i(16, 16));
        editor::tests::CompareBitmapToBitmap(
            RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
            "lighting-inline-style-removed", editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

TEST(RendererAnimationStyleBase, ScalarPercentagesIgnoreViewportSize) {
  struct Case {
    const char* attribute;
    const char* source;
  };
  for (const Case item : {
           Case{"opacity", "<rect id='r' width='16' height='16' fill='red'/>"},
           Case{"fill-opacity", "<rect id='r' width='16' height='16' fill='red'/>"},
           Case{"stroke-opacity", "<path id='r' d='M0 8H16' stroke='red' stroke-width='8'/>"},
           Case{"stop-opacity",
                "<defs><linearGradient id='g'><stop id='r' "
                "stop-color='red'/></linearGradient></defs><rect width='16' height='16' "
                "fill='url(#g)'/>"},
           Case{"offset",
                "<defs><linearGradient id='g'><stop id='r' stop-color='red'/><stop offset='1' "
                "stop-color='blue'/></linearGradient></defs><rect width='16' height='16' "
                "fill='url(#g)'/>"},
           Case{"flood-opacity",
                "<defs><filter id='f'><feFlood id='r' flood-color='red'/></filter></defs><rect "
                "width='16' height='16' filter='url(#f)'/>"},
       }) {
    for (const int size : {16, 64}) {
      SCOPED_TRACE(item.attribute);
      SCOPED_TRACE(size);
      const std::string animation = "<animate href='#r' attributeName='" +
                                    std::string(item.attribute) + "' from='100%' to='0' dur='2s'/>";
      auto document = instantiateSubtree(std::string(item.source) + animation,
                                         parser::SVGParser::Options(), Vector2i(size, size));
      std::string expectedSource = item.source;
      expectedSource.insert(expectedSource.find("id='r'"), std::string(item.attribute) + "='0.5' ");
      auto expected =
          instantiateSubtree(expectedSource, parser::SVGParser::Options(), Vector2i(size, size));
      document.setTime(1);
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
          "scalar-percentage-context", editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST(RendererAnimationStyleBase, ToOnlyResourceOpacityStartsAtOne) {
  for (const bool flood : {false, true}) {
    SCOPED_TRACE(flood);
    const std::string attribute = flood ? "flood-opacity" : "stop-opacity";
    const std::string source =
        flood ? "<defs><filter id='f'><feFlood id='r' flood-color='red'/></filter></defs><rect "
                "width='16' height='16' filter='url(#f)'/>"
              : "<defs><linearGradient id='g'><stop id='r' "
                "stop-color='red'/></linearGradient></defs><rect width='16' height='16' "
                "fill='url(#g)'/>";
    auto document = instantiateSubtree(
        source + "<animate href='#r' attributeName='" + attribute + "' to='0' dur='2s'/>",
        parser::SVGParser::Options(), Vector2i(16, 16));
    std::string expectedSource = source;
    expectedSource.insert(expectedSource.find("id='r'"), attribute + "='0.5' ");
    auto expected =
        instantiateSubtree(expectedSource, parser::SVGParser::Options(), Vector2i(16, 16));
    document.setTime(1);
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "resource-opacity-default", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, NumericOperandsCannotLaunderLengthUnits) {
  struct Case {
    const char* attribute;
    const char* source;
  };
  for (const Case item : {
           Case{"stroke-miterlimit",
                "<path id='r' d='M4 28L16 4L28 28' fill='none' stroke='red' stroke-width='6' "
                "stroke-miterlimit='4'/>"},
           Case{"slope",
                "<defs><filter id='f'><feComponentTransfer><feFuncR id='r' "
                "type='linear'/></feComponentTransfer></filter></defs><rect x='8' y='8' width='16' "
                "height='16' fill='#800000' filter='url(#f)'/>"},
           Case{"stdDeviation",
                "<defs><filter id='f'><feGaussianBlur id='r'/></filter></defs><rect x='8' y='8' "
                "width='16' height='16' fill='red' filter='url(#f)'/>"},
       }) {
    SCOPED_TRACE(item.attribute);
    auto document =
        instantiateSubtree(std::string(item.source) + "<animate href='#r' attributeName='" +
                               item.attribute + "' from='1px' to='3' dur='2s'/>",
                           parser::SVGParser::Options(), Vector2i(32, 32));
    auto expected = instantiateSubtree(item.source, parser::SVGParser::Options(), Vector2i(32, 32));
    document.setTime(1);
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "numeric-unit-rejection", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, ScalarCompositionUsesDimensionlessOperands) {
  struct Case {
    const char* animation;
    const char* expected;
    double time = 1;
  };
  for (const Case item : {
           Case{"values='100%;0.5;0' calcMode='paced'", "0.5"},
           Case{"by='-50%'", "0"},
           Case{"from='0' to='50%' additive='sum'", "0.5"},
           Case{"from='0' to='25%' accumulate='sum' repeatCount='3'", "0.375", 3},
           Case{"values='100%;0' from='1px' to='invalid' by='invalid'", "0.5"},
           Case{"values='INITIAL;0' calcMode='discrete'", "0", 1.5},
           Case{"values='InHeRiT;0' calcMode='discrete'", "0", 1.5},
           Case{"values='UnSeT;0' calcMode='discrete'", "0", 1.5},
           Case{"values='100%;0;1px'", "0.25"},
           Case{"from='1px' by='3'", "0.25"},
       }) {
    SCOPED_TRACE(item.animation);
    auto document = instantiateSubtree(std::string("<rect width='16' height='16' opacity='0.25'>") +
                                           "<animate attributeName='opacity' dur='2s' " +
                                           item.animation + "/></rect>",
                                       parser::SVGParser::Options(), Vector2i(16, 16));
    auto expected = instantiateSubtree(
        std::string("<rect width='16' height='16' opacity='") + item.expected + "'/>",
        parser::SVGParser::Options(), Vector2i(16, 16));
    document.setTime(item.time);
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "scalar-composition", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, LowerInitialOpacityIsResolvedBeforeToOnlyInterpolation) {
  auto document = instantiateSubtree(
      "<rect width='16' height='16' opacity='0.2'><set attributeName='opacity' to='INITIAL' "
      "dur='2s'/>"
      "<animate attributeName='opacity' to='0' dur='2s'/></rect>",
      parser::SVGParser::Options(), Vector2i(16, 16));
  auto expected = instantiateSubtree("<rect width='16' height='16' opacity='0.5'/>",
                                     parser::SVGParser::Options(), Vector2i(16, 16));
  document.setTime(1);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "scalar-lower-initial", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, ResourceOpacityPreservesStylesAndTypedPriority) {
  for (const bool flood : {false, true}) {
    for (const bool important : {false, true}) {
      for (const bool typed : {false, true}) {
        SCOPED_TRACE(flood);
        SCOPED_TRACE(important);
        SCOPED_TRACE(typed);
        const std::string attribute = flood ? "flood-opacity" : "stop-opacity";
        const std::string source =
            flood ? "<defs><filter id='f'><feFlood id='r' flood-color='red' "
                    "flood-opacity='0.8'/></filter></defs><rect width='16' height='16' "
                    "filter='url(#f)'/>"
                  : "<defs><linearGradient id='g'><stop id='r' stop-color='red' "
                    "stop-opacity='0.8'/></linearGradient></defs><rect width='16' height='16' "
                    "fill='url(#g)'/>";
        auto document = instantiateSubtree(
            source + "<style>#r {" + attribute + ":0.6" + (important ? " !important" : "") +
                ";}</style><animate href='#r' attributeName='" + attribute + "' to='0' dur='2s'/>",
            parser::SVGParser::Options(), Vector2i(16, 16));
        if (typed) {
          auto target = document.querySelector("#r")->entityHandle();
          auto& opacity = flood ? target.get<components::FEFloodComponent>().floodOpacity
                                : target.get<components::StopComponent>().properties.stopOpacity;
          opacity.set(0.9, css::Specificity::Override());
        }
        std::string expectedSource = source;
        const auto offset = expectedSource.find(attribute + "='0.8'");
        ASSERT_NE(offset, std::string::npos);
        expectedSource.replace(offset, attribute.size() + 6,
                               attribute + "='" +
                                   (typed       ? "0.9"
                                    : important ? "0.6"
                                                : "0.3") +
                                   "'");
        auto expected =
            instantiateSubtree(expectedSource, parser::SVGParser::Options(), Vector2i(16, 16));
        document.setTime(1);
        editor::tests::CompareBitmapToBitmap(
            RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
            "resource-opacity-cascade", editor::tests::PixelmatchIdentityParams());
        document.setTime(3);
        EXPECT_THAT(document.querySelector("#r")->getAttribute(attribute.c_str()),
                    testing::Optional(RcString("0.8")));
      }
    }
  }
}

TEST(RendererAnimationStyleBase, InheritedScalarLayersUseTheSampledParent) {
  for (const std::string attribute : {"opacity", "fill-opacity"}) {
    for (const bool important : {false, true}) {
      for (const std::string keyword : {"inherit", "unset"}) {
        SCOPED_TRACE(attribute);
        SCOPED_TRACE(important);
        SCOPED_TRACE(keyword);
        const std::string parentValue = important ? "0.6" : "0.4";
        const std::string childValue = attribute == "opacity" && keyword == "unset" ? "0.5"
                                       : important                                  ? "0.3"
                                                                                    : "0.2";
        auto document = instantiateSubtree(
            "<g id='parent' style='" + attribute + ":" + (important ? "0.6!important" : "0.8") +
                "'><rect id='r' width='16' height='16' " + attribute +
                "='0.9'/></g>"
                "<set href='#r' attributeName='" +
                attribute + "' to='" + keyword +
                "' dur='2s'/>"
                "<animate href='#r' attributeName='" +
                attribute +
                "' to='0' dur='2s'/>"
                "<animate href='#parent' attributeName='" +
                attribute + "' from='0.2' to='0.6' dur='2s'/>",
            parser::SVGParser::Options(), Vector2i(16, 16));
        auto expected = instantiateSubtree("<g " + attribute + "='" + parentValue +
                                               "'><rect width='16' height='16' " + attribute +
                                               "='" + childValue + "'/></g>",
                                           parser::SVGParser::Options(), Vector2i(16, 16));
        document.setTime(1);
        editor::tests::CompareBitmapToBitmap(
            RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
            "scalar-parent-keyword", editor::tests::PixelmatchIdentityParams());
      }
    }
  }
}

TEST(RendererAnimationStyleBase, InheritedScalarLayersUseEachShadowParent) {
  auto document = instantiateSubtree(
      "<defs><rect id='shape' width='16' height='16' fill='red' fill-opacity='0.9'>"
      "<set attributeName='fill-opacity' to='inherit' dur='2s'/>"
      "<animate attributeName='fill-opacity' to='0' dur='2s'/></rect></defs>"
      "<use href='#shape' fill-opacity='0.4'/><use href='#shape' x='16' fill-opacity='0.8'/>",
      parser::SVGParser::Options(), Vector2i(32, 16));
  auto expected = instantiateSubtree(
      "<rect width='16' height='16' fill='red' fill-opacity='0.2'/>"
      "<rect x='16' width='16' height='16' fill='red' fill-opacity='0.4'/>",
      parser::SVGParser::Options(), Vector2i(32, 16));
  document.setTime(1);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "scalar-shadow-parent", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, ResourceOpacityInheritsTheSampledParentValue) {
  for (const bool flood : {false, true}) {
    SCOPED_TRACE(flood);
    const std::string attribute = flood ? "flood-opacity" : "stop-opacity";
    const std::string source =
        flood ? "<defs><filter id='parent' style='flood-opacity:0.8'><feFlood id='r' "
                "flood-color='red'/></filter></defs><rect width='16' height='16' "
                "filter='url(#parent)'/>"
              : "<defs><linearGradient id='parent' style='stop-opacity:0.8'><stop id='r' "
                "stop-color='red'/></linearGradient></defs><rect width='16' height='16' "
                "fill='url(#parent)'/>";
    auto document = instantiateSubtree(source + "<set href='#r' attributeName='" + attribute +
                                           "' to='inherit' dur='2s'/>"
                                           "<animate href='#r' attributeName='" +
                                           attribute +
                                           "' to='0' dur='2s'/>"
                                           "<animate href='#parent' attributeName='" +
                                           attribute + "' from='0.2' to='0.6' dur='2s'/>",
                                       parser::SVGParser::Options(), Vector2i(16, 16));
    std::string reference = source;
    reference.insert(reference.find("id='r'"), attribute + "='0.2' ");
    auto expected = instantiateSubtree(reference, parser::SVGParser::Options(), Vector2i(16, 16));
    document.setTime(1);
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "resource-opacity-parent", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, ScalarStackDoesNotClampIntermediateLayers) {
  auto document = instantiateSubtree(
      "<rect width='16' height='16' opacity='0.2'><set attributeName='opacity' to='2' dur='2s'/>"
      "<animate attributeName='opacity' to='0' dur='2s'/></rect>",
      parser::SVGParser::Options(), Vector2i(16, 16));
  auto expected = instantiateSubtree("<rect width='16' height='16'/>", parser::SVGParser::Options(),
                                     Vector2i(16, 16));
  document.setTime(1);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "scalar-unclamped-stack", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, InheritedScalarStacksRestoreAfterSeekingAndSourceRemoval) {
  auto document = instantiateSubtree(
      "<g fill-opacity='0.6'><rect width='16' height='16' fill-opacity='0.8'>"
      "<set id='lower' attributeName='fill-opacity' to='inherit' dur='2s'/>"
      "<animate id='upper' attributeName='fill-opacity' to='0' dur='2s'/></rect></g>",
      parser::SVGParser::Options(), Vector2i(16, 16));
  for (const double time : {1.0, 3.0, 1.0}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    auto expected = instantiateSubtree(std::string("<rect width='16' height='16' fill-opacity='") +
                                           (time == 1 ? "0.3" : "0.8") + "'/>",
                                       parser::SVGParser::Options(), Vector2i(16, 16));
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "scalar-inherit-seeking", editor::tests::PixelmatchIdentityParams());
  }
  for (const std::string id : {"#upper", "#lower"}) {
    SCOPED_TRACE(id);
    const auto animation = document.querySelector(id);
    ASSERT_THAT(animation, testing::Optional(testing::_));
    ASSERT_THAT(document.removeElement(*animation).applied, testing::IsTrue());
    auto expected = instantiateSubtree(std::string("<rect width='16' height='16' fill-opacity='") +
                                           (id == "#upper" ? "0.6" : "0.8") + "'/>",
                                       parser::SVGParser::Options(), Vector2i(16, 16));
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "scalar-inherit-source-removal", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, ScalarInheritanceUsesTheParentsFinalClampedValue) {
  auto document = instantiateSubtree(
      "<g id='parent' opacity='0.2'><rect id='r' width='16' height='16'/></g>"
      "<set href='#r' attributeName='opacity' to='inherit' dur='2s'/>"
      "<animate href='#r' attributeName='opacity' to='0' dur='2s'/>"
      "<set href='#parent' attributeName='opacity' to='2' dur='2s'/>",
      parser::SVGParser::Options(), Vector2i(16, 16));
  auto expected = instantiateSubtree("<rect width='16' height='16' opacity='0.5'/>",
                                     parser::SVGParser::Options(), Vector2i(16, 16));
  document.setTime(1);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "scalar-parent-final-clamp", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, FontSizeUsesTheSampledParentFontContext) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  for (const bool animatedParent : {false, true}) {
    for (const std::string_view from : {"200%", "2em"}) {
      SCOPED_TRACE(animatedParent);
      SCOPED_TRACE(from);
      const std::string source =
          "<g id='parent' font-size='12'><text id='label' x='0' y='30' font-size='24'>H</text></g>";
      auto document = instantiateSubtree(
          source + "<animate href='#label' attributeName='font-size' from='" + std::string(from) +
              "' to='12px' dur='2s'/>" +
              (animatedParent ? "<animate href='#parent' attributeName='font-size' from='12' "
                                "to='20' dur='2s'/>"
                              : ""),
          parser::SVGParser::Options(), Vector2i(96, 48));
      auto expected = instantiateSubtree(std::string("<text x='0' y='30' font-size='") +
                                             (animatedParent ? "22" : "18") + "'>H</text>",
                                         parser::SVGParser::Options(), Vector2i(96, 48));
      document.setTime(1);
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
          "font-size-parent-context", editor::tests::PixelmatchIdentityParams());
      auto restored = instantiateSubtree(source, parser::SVGParser::Options(), Vector2i(96, 48));
      document.setTime(3);
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(restored),
          "font-size-parent-context-restored", editor::tests::PixelmatchIdentityParams());
    }
  }
}
TEST(RendererAnimationStyleBase, FontStackPreservesKeywordsPrecedenceAndCascade) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  struct Case {
    const char* name;
    const char* style;
    const char* animation;
    int expected;
  };
  for (const Case item : {
           Case{"negative-by", "",
                "<animate href='#label' attributeName='font-size' by='-4' dur='2s'/>", 6},
           Case{"negative-from-by", "",
                "<animate href='#label' attributeName='font-size' from='20' by='-4' dur='2s'/>",
                18},
           Case{"negative-relative-by", "",
                "<animate href='#label' attributeName='font-size' by=' -0.2em ' dur='2s'/>", 6},
           Case{"negative-additive", "",
                "<animate href='#label' attributeName='font-size' values='-4;0' additive='sum' "
                "dur='2s'/>",
                6},
           Case{"to-only-child-base", "",
                "<animate href='#label' attributeName='font-size' to='12px' dur='2s'/>"
                "<set href='#parent' attributeName='font-size' to='20px' dur='2s'/>",
                10},
           Case{"values-precedence", "",
                "<animate href='#label' attributeName='font-size' values='12px;20px' "
                "from='invalid' to='invalid' by='invalid' dur='2s'/>",
                16},
           Case{"inherit-additive", "",
                "<set href='#label' attributeName='font-size' to='inherit' dur='2s'/>"
                "<animate href='#label' attributeName='font-size' from='0' to='4' "
                "additive='sum' dur='2s'/>",
                22},
           Case{"initial-to-only", "",
                "<set href='#label' attributeName='font-size' to='initial' dur='2s'/>"
                "<animate href='#label' attributeName='font-size' to='20' dur='2s'/>",
                16},
           Case{"important", "style='font-size:18px !important'",
                "<animate href='#label' attributeName='font-size' from='12' to='20' dur='2s'/>",
                18},
           Case{"negative", "", "<set href='#label' attributeName='font-size' to='-4' dur='2s'/>",
                8},
       }) {
    SCOPED_TRACE(item.name);
    auto document = instantiateSubtree(
        std::string("<g id='parent' font-size='20'><text id='label' x='0' y='30' font-size='8' ") +
            item.style + ">H</text></g>" + item.animation,
        parser::SVGParser::Options(), Vector2i(96, 48));
    auto expected = instantiateSubtree(
        "<text x='0' y='30' font-size='" + std::to_string(item.expected) + "'>H</text>",
        parser::SVGParser::Options(), Vector2i(96, 48));
    document.setTime(1);
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                         RenderDocumentWithActiveBackend(expected), item.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, SharedTextResolvesFontAnimationPerShadowParent) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = instantiateSubtree(
      "<defs><text id='label' y='30' fill='red'>H<animate attributeName='font-size' from='100%' "
      "to='2em' dur='2s'/></text></defs><use href='#label' font-size='12'/>"
      "<use href='#label' x='48' font-size='20'/>",
      parser::SVGParser::Options(), Vector2i(96, 48));
  auto expected = instantiateSubtree(
      "<text y='30' fill='red' font-size='18'>H</text><text x='48' y='30' fill='red' "
      "font-size='30'>H</text>",
      parser::SVGParser::Options(), Vector2i(96, 48));
  document.setTime(1);
  const auto actual = RenderDocumentWithActiveBackend(document);
  const auto label = document.querySelector("#label")->entityHandle().entity();
  std::vector<double> sizes;
  for (const auto entity :
       document.registry()
           .view<components::ShadowEntityComponent, components::ComputedStyleComponent>()) {
    if (document.registry().get<components::ShadowEntityComponent>(entity).lightEntity == label) {
      sizes.push_back(document.registry()
                          .get<components::ComputedStyleComponent>(entity)
                          .properties()
                          ->fontSize.get()
                          .value()
                          .value);
    }
  }
  std::sort(sizes.begin(), sizes.end());
  EXPECT_THAT(sizes, testing::ElementsAre(18, 30));
  editor::tests::CompareBitmapToBitmap(actual, RenderDocumentWithActiveBackend(expected),
                                       "shadow-parent-font-context",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, AnimatedParentKeepsRelativeSpanFontsAndBaselines) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = instantiateSubtree(
      "<defs><text id='label' y='30' fill='red' text-decoration='underline'>"
      "<tspan font-size='50%' baseline-shift='0.25em'>Hi</tspan>"
      "<animate attributeName='font-size' from='100%' to='2em' dur='2s'/></text></defs>"
      "<use href='#label' font-size='12'/><use href='#label' x='48' font-size='20'/>",
      parser::SVGParser::Options(), Vector2i(96, 48));
  auto expected = instantiateSubtree(
      "<g fill='red' text-decoration='underline'><text y='30' font-size='18'>"
      "<tspan font-size='9' baseline-shift='0.25em'>Hi</tspan></text>"
      "<text x='48' y='30' font-size='30'><tspan font-size='15' baseline-shift='0.25em'>Hi</tspan>"
      "</text></g>",
      parser::SVGParser::Options(), Vector2i(96, 48));
  document.setTime(1);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "animated-parent-relative-span-font", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, ShadowBaselineKeywordsDoNotLeakBetweenInstances) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = instantiateSubtree(
      "<style>.sub {--shift:sub;} .shift {baseline-shift:var(--shift, baseline);}</style>"
      "<defs><text id='label' y='30' "
      "font-size='20'><tspan class='shift'>H</tspan></text></defs>"
      "<use href='#label' class='sub'/><use href='#label' x='40'/>"
      "<use href='#label' class='sub' x='80'/>",
      parser::SVGParser::Options(), Vector2i(120, 48));
  auto expected = instantiateSubtree(
      "<text y='30' font-size='20'><tspan baseline-shift='sub'>H</tspan></text>"
      "<text x='40' y='30' font-size='20'>H</text>"
      "<text x='80' y='30' font-size='20'><tspan baseline-shift='sub'>H</tspan></text>",
      parser::SVGParser::Options(), Vector2i(120, 48));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "shadow-baseline-keyword-order", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, MissingSpanStyleKeepsTextRootBaselineFallback) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = instantiateSubtree(
      "<text id='root' y='30' font-size='20' baseline-shift='super'>"
      "<tspan id='span'>H</tspan></text>",
      parser::SVGParser::Options(), Vector2i(48, 48));
  (void)RenderDocumentWithActiveBackend(document);
  auto root = document.querySelector("#root")->entityHandle();
  auto span = document.querySelector("#span")->entityHandle();
  document.registry().remove<components::ComputedStyleComponent>(span.entity());
  auto& text = root.get<components::ComputedTextComponent>();
  document.registry().ctx().get<TextEngine>().resolvePerSpanLayoutStyles(root, text);
  using Span = components::ComputedTextComponent::TextSpan;
  ASSERT_THAT(text.spans, testing::Contains(testing::Field(&Span::sourceEntity, span.entity())));
  const auto found = std::find_if(text.spans.begin(), text.spans.end(), [&](const Span& value) {
    return value.sourceEntity == span.entity();
  });
  EXPECT_THAT(found->baselineShift, testing::Eq(Lengthd(0)));
  EXPECT_THAT(found->baselineShiftKeyword, testing::Eq(Span::BaselineShiftKeyword::Length));
  EXPECT_THAT(found->ancestorBaselineShifts, testing::IsEmpty());
}

TEST(RendererAnimationStyleBase, FontOverrideKeepsTypedPriority) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = instantiateSubtree(
      "<text id='label' y='30'>H<animate attributeName='font-size' from='12' to='24' "
      "dur='2s'/></text>",
      parser::SVGParser::Options(), Vector2i(64, 48));
  document.querySelector("#label")
      ->entityHandle()
      .get_or_emplace<components::StyleComponent>()
      .editProperties([&](PropertyRegistry& properties) {
        properties.fontSize.set(Lengthd(20), css::Specificity::Override());
      });
  auto expected = instantiateSubtree("<text y='30' font-size='20'>H</text>",
                                     parser::SVGParser::Options(), Vector2i(64, 48));
  document.setTime(1);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "font-typed-priority", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, ShadowFontDrawsIgnorePrewarmedLightGeometry) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  auto document = instantiateSubtree(
      "<text id='label' y='30' fill='red'>H<animate attributeName='font-size' from='100%' "
      "to='2em' dur='2s'/></text><use href='#label' y='50' font-size='12'/>"
      "<use href='#label' x='48' y='50' font-size='20'/>"
      "<use href='#label' x='96' y='50' font-size='12'/>",
      parser::SVGParser::Options(), Vector2i(144, 96));
  auto expected = instantiateSubtree(
      "<g fill='red'><text y='30' font-size='18'>H</text><text y='80' font-size='18'>H</text>"
      "<text x='48' y='80' font-size='30'>H</text><text x='96' y='80' font-size='18'>H</text></g>",
      parser::SVGParser::Options(), Vector2i(144, 96));
  document.setTime(1);
  (void)RenderDocumentWithActiveBackend(document);
  auto label = document.querySelector("#label")->entityHandle();
  document.registry().ctx().get<TextEngine>().ensureComputedTextGeometryComponent(label);
  for (int redraw = 0; redraw < 2; ++redraw) {
    SCOPED_TRACE(redraw);
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "shadow-font-cache-order", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, RepeatedFontRecipesShareOneWorkAllowance) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  std::string values = "16";
  for (int i = 1; i < 512; ++i) {
    values += ";16";
  }
  std::string source =
      "<defs><g id='font' font-size='8'><animate attributeName='font-size' "
      "values='" +
      values + "' dur='2s'/></g></defs>";
  for (int i = 0; i < 100; ++i) {
    source += "<use href='#font'/>";
  }
  auto document = instantiateSubtree(source, parser::SVGParser::Options(), Vector2i(16, 16));
  document.setTime(1);
  (void)RenderDocumentWithActiveBackend(document);
  EXPECT_EQ(document.registry()
                .ctx()
                .get<components::AnimationResourceBudget>()
                .remainingContextualWork(),
            0);
  const auto target = document.querySelector("#font")->entityHandle().entity();
  std::vector<double> sizes;
  for (const auto entity :
       document.registry()
           .view<components::ShadowEntityComponent, components::ComputedStyleComponent>()) {
    if (document.registry().get<components::ShadowEntityComponent>(entity).lightEntity == target) {
      sizes.push_back(document.registry()
                          .get<components::ComputedStyleComponent>(entity)
                          .properties()
                          ->fontSize.get()
                          .value()
                          .value);
    }
  }
  EXPECT_THAT(sizes, testing::SizeIs(100));
  EXPECT_THAT(sizes, testing::Each(testing::AnyOf(8, 16)));
  EXPECT_THAT(sizes, testing::Contains(8));
  EXPECT_THAT(sizes, testing::Contains(16));
}

TEST(RendererAnimationStyleBase, ToOnlyPaintKeepsStylesheetReferenceAndFallback) {
  for (const std::string_view paint : {"url('#g')", "url('#quoted\"g')", "url('#missing') red"}) {
    SCOPED_TRACE(paint);
    const std::string base =
        "<defs><linearGradient id='g'><stop stop-color='red'/><stop offset='1' "
        "stop-color='blue'/></linearGradient><linearGradient id='quoted\"g' href='#g'/></defs>"
        "<style>#r { fill:" +
        std::string(paint) + "; }</style><rect id='r' width='16' height='16'/>";
    auto document =
        instantiateSubtree(base + "<animate href='#r' attributeName='fill' to='green' dur='2s'/>",
                           parser::SVGParser::Options(), Vector2i(16, 16));
    auto expected = instantiateSubtree(base, parser::SVGParser::Options(), Vector2i(16, 16));
    document.setTime(0.5);
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "stylesheet-paint-base", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, ToOnlyDashListUsesStylesheetValue) {
  auto document = instantiateSubtree(
      "<style>#p {stroke-dasharray:2 2;}</style><path id='p' d='M0 8H16' stroke='black'>"
      "<animate attributeName='stroke-dasharray' to='6 2' dur='2s'/></path>",
      parser::SVGParser::Options(), Vector2i(16, 16));
  auto expected = instantiateSubtree("<path d='M0 8H16' stroke='black' stroke-dasharray='4 2'/>",
                                     parser::SVGParser::Options(), Vector2i(16, 16));
  document.setTime(1);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "stylesheet-dash-base", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, NoneDashListRemainsDiscrete) {
  auto document = instantiateSubtree(
      "<path d='M0 8H16' stroke='black'>"
      "<animate attributeName='stroke-dasharray' to='4' dur='2s'/></path>",
      parser::SVGParser::Options(), Vector2i(16, 16));
  auto expected = instantiateSubtree("<path d='M0 8H16' stroke='black'/>",
                                     parser::SVGParser::Options(), Vector2i(16, 16));
  document.setTime(0.5);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(document),
                                       RenderDocumentWithActiveBackend(expected), "none-dash-base",
                                       editor::tests::PixelmatchIdentityParams());
}

/// A drawing with animations, and one without that is the same at 1 second.
struct FontUnitCase {
  std::string name;
  std::string animated;
  std::string expected;

  friend std::ostream& operator<<(std::ostream& os, const FontUnitCase& item) {
    return os << item.name;
  }
};

class RendererAnimationFontUnits : public testing::TestWithParam<FontUnitCase> {};

/// Lengths in font-relative units use the font of the element while an animation adds to them.
TEST_P(RendererAnimationFontUnits, DrawsLikeTheStaticValue) {
  const auto draw = [](const std::string& source) {
    auto document = instantiateSubtree(source, parser::SVGParser::Options(), Vector2i(100, 100));
    document.setTime(1.0);
    return RenderDocumentWithActiveBackend(document);
  };
  editor::tests::CompareBitmapToBitmap(draw(GetParam().animated), draw(GetParam().expected),
                                       GetParam().name, editor::tests::PixelmatchIdentityParams());
}

std::string FontUnitCaseName(const testing::TestParamInfo<FontUnitCase>& info) {
  return info.param.name;
}

/// A line with \p attributes and \p children, at a font size of 40.
std::string FontUnitLine(const std::string& attributes, const std::string& children = "") {
  return "<path d='M0 50H100' stroke='black' font-size='40' " + attributes + ">" + children +
         "</path>";
}

std::string AnimateBy(const std::string& attribute, const std::string& by) {
  return "<animate attributeName='" + attribute + "' by='" + by + "' dur='2s'/>";
}

/// Adding zero to a length changes nothing.
std::vector<FontUnitCase> FontUnitByZeroCases() {
  std::vector<FontUnitCase> cases;
  for (const std::string unit :
       {"em", "ex", "ch", "cap", "ic", "lh", "rem", "rex", "rch", "rcap", "ric", "rlh"}) {
    const std::string width = "stroke-width='1" + unit + "'";
    cases.push_back({"StrokeWidth_" + unit, FontUnitLine(width, AnimateBy("stroke-width", "0")),
                     FontUnitLine(width)});
  }
  const std::string offset = "stroke-width='10' stroke-dasharray='50 100' stroke-dashoffset='1ch'";
  const std::string array = "stroke-width='10' stroke-dasharray='1ch 5 1ex'";
  const std::string rect = "<rect width='100%' height='10'/>";
  const std::string svg = "<svg width='1ch' height='100' font-size='40'>";
  const std::string use =
      "<symbol id='s'>" + rect + "</symbol><use href='#s' width='1ch' height='100' font-size='40'>";
  const std::string letters = "<text y='50' font-size='20' letter-spacing='1ch'>II";
  const std::string words = "<text y='50' font-size='20' word-spacing='1ch'>I I";
  cases.push_back({"DashOffset", FontUnitLine(offset, AnimateBy("stroke-dashoffset", "0")),
                   FontUnitLine(offset)});
  cases.push_back({"DashArray", FontUnitLine(array, AnimateBy("stroke-dasharray", "0 0 0")),
                   FontUnitLine(array)});
  cases.push_back(
      {"SvgWidth", svg + AnimateBy("width", "0") + rect + "</svg>", svg + rect + "</svg>"});
  const std::string box = "<svg x='1ch' y='1ex' width='50' height='1ch' font-size='40'>";
  const std::string fill = "<rect width='100%' height='100%'/></svg>";
  cases.push_back(
      {"SvgPositionAndHeight",
       box + AnimateBy("x", "0") + AnimateBy("y", "0") + AnimateBy("height", "0") + fill,
       box + fill});
  cases.push_back({"UseWidth", use + AnimateBy("width", "0") + "</use>", use + "</use>"});
  cases.push_back({"LetterSpacing", letters + AnimateBy("letter-spacing", "0") + "</text>",
                   letters + "</text>"});
  cases.push_back(
      {"WordSpacing", words + AnimateBy("word-spacing", "0") + "</text>", words + "</text>"});
  return cases;
}

INSTANTIATE_TEST_SUITE_P(ByZero, RendererAnimationFontUnits,
                         testing::ValuesIn(FontUnitByZeroCases()), FontUnitCaseName);

std::vector<FontUnitCase> FontUnitValueCases() {
  const auto animate = [](const std::string& values) {
    return FontUnitLine("", "<animate attributeName='stroke-width' " + values + "/>");
  };
  const std::string ch = "stroke-width='1ch'";
  return {
      {"ByNumber", FontUnitLine(ch, AnimateBy("stroke-width", "4")),
       FontUnitLine("stroke-width='calc(1ch + 2px)'")},
      {"ByChOnNumber", FontUnitLine("stroke-width='4'", AnimateBy("stroke-width", "1ch")),
       FontUnitLine("stroke-width='calc(4px + 0.5ch)'")},
      {"FromChToNumber", animate("from='1ch' to='4' dur='4s'"),
       FontUnitLine("stroke-width='calc(0.75ch + 1px)'")},
      {"ValuesInTwoFontUnits", animate("values='1ch;1ex;4' dur='4s'"),
       FontUnitLine("stroke-width='calc(0.5ch + 0.5ex)'")},
      {"ByNumberOnAWrittenSum",
       FontUnitLine("stroke-width='calc(1ch + 2px)'", AnimateBy("stroke-width", "4")),
       FontUnitLine("stroke-width='calc(1ch + 4px)'")},
      {"FromAWrittenSum", animate("from='calc(1ch + 4px)' to='0' dur='2s'"),
       FontUnitLine("stroke-width='calc(0.5ch + 2px)'")},
      // `calc()` cannot add a number to a length, so this animation is discrete.
      {"NumberInAWrittenSum", animate("from='calc(0 + 1ch)' to='10' dur='2s'"),
       FontUnitLine("stroke-width='10'")},
      {"SameUnitStaysOneLength", animate("from='1ch' to='2ch' dur='2s'"),
       FontUnitLine("stroke-width='1.5ch'")},
      {"LayersAddUp",
       FontUnitLine(ch, AnimateBy("stroke-width", "2") + AnimateBy("stroke-width", "1ex") +
                            AnimateBy("stroke-width", "4mm")),
       FontUnitLine("stroke-width='calc(1ch + 1px + 0.5ex + 2mm)'")},
      // The third iteration has added two complete ones to its half.
      {"Accumulates",
       animate("from='0' to='0.25ch' dur='0.4s' accumulate='sum' repeatCount='indefinite'"),
       FontUnitLine("stroke-width='0.625ch'")},
      {"NegativeSumIsZero", FontUnitLine(ch, AnimateBy("stroke-width", "-200")), ""},
      {"DashArrayItems",
       FontUnitLine("stroke-width='10' stroke-dasharray='1ch 5'",
                    AnimateBy("stroke-dasharray", "4 1ex")),
       FontUnitLine("stroke-width='10' stroke-dasharray='calc(1ch + 2px) calc(5px + 0.5ex)'")},
      {"NegativeDashArrayItemsAreZero",
       FontUnitLine("stroke-width='10' stroke-dasharray='1ch 5'",
                    AnimateBy("stroke-dasharray", "-200 -20")),
       FontUnitLine("stroke-width='10' stroke-dasharray='0 0'")},
      {"NegativeDashArrayItemBesideASum",
       FontUnitLine("stroke-width='10' stroke-dasharray='1ch 5 9 30'",
                    AnimateBy("stroke-dasharray", "4 -20 0 0")),
       FontUnitLine("stroke-width='10' stroke-dasharray='calc(1ch + 2px) 0 9 30'")},
  };
}

INSTANTIATE_TEST_SUITE_P(Values, RendererAnimationFontUnits,
                         testing::ValuesIn(FontUnitValueCases()), FontUnitCaseName);

std::vector<FontUnitCase> FontUnitAnimatedFontCases() {
  const std::string ch = "stroke-width='1ch'";
  const std::string by = AnimateBy("stroke-width", "4");
  const std::string larger = "<set attributeName='font-size' to='80'/>";
  const std::string largerLine =
      "<path d='M0 50H100' stroke='black' font-size='80' stroke-width='calc(1ch + 2px)'/>";
  const std::string byEm = "stroke-width='0.5em'";
  const std::string largerEmLine = "<path d='M0 50H100' stroke='black' stroke-width='42'/>";
  return {
      {"SizeOfTheElement", FontUnitLine(ch, by + larger), largerLine},
      {"SizeOfTheElementFirst", FontUnitLine(ch, larger + by), largerLine},
      {"SizeOfTheParent",
       "<g font-size='40'>" + larger + "<path d='M0 50H100' stroke='black' stroke-width='1ch'>" +
           by + "</path></g>",
       largerLine},
      {"SizeOfTheElementInEm", FontUnitLine(byEm, by + larger), largerEmLine},
      {"SizeOfTheParentInEm",
       "<g font-size='40'>" + larger + "<path d='M0 50H100' stroke='black' " + byEm + ">" + by +
           "</path></g>",
       largerEmLine},
      {"FamilyOfTheElement",
       FontUnitLine(ch, by + "<set attributeName='font-family' to='monospace'/>"),
       FontUnitLine("stroke-width='calc(1ch + 2px)' font-family='monospace'")},
      {"SizeOfEachInstance",
       "<defs><path id='p' d='M0 0H100' stroke='black' stroke-width='1ch'>" + by +
           "</path></defs><use href='#p' y='25' font-size='20'/>"
           "<use href='#p' y='70' font-size='40'/>",
       "<g stroke='black'>"
       "<path d='M0 25H100' font-size='20' stroke-width='calc(1ch + 2px)'/>"
       "<path d='M0 70H100' font-size='40' stroke-width='calc(1ch + 2px)'/></g>"},
      {"SizeOfEachInstanceInEm",
       "<defs><path id='p' d='M0 0H100' stroke='black' stroke-width='0.5em'>" + by +
           "</path></defs><use href='#p' y='25' font-size='20'/>"
           "<use href='#p' y='70' font-size='40'/>",
       "<g stroke='black'><path d='M0 25H100' stroke-width='12'/>"
       "<path d='M0 70H100' stroke-width='22'/></g>"},
  };
}

INSTANTIATE_TEST_SUITE_P(AnimatedFont, RendererAnimationFontUnits,
                         testing::ValuesIn(FontUnitAnimatedFontCases()), FontUnitCaseName);

/// A child with a smaller font inherits the length of the animated element, not its `em` unit.
std::vector<FontUnitCase> FontUnitInheritedCases() {
  // The child is a line at a font size of 20 in a group at 40.
  const auto inherited = [](const std::string& attributes, const std::string& animation) {
    return "<g font-size='40' stroke='black' " + attributes + "><animate " + animation +
           " dur='2s'/><path d='M0 50H100' font-size='20'/></g>";
  };
  const auto line = [](const std::string& attributes) {
    return "<path d='M0 50H100' stroke='black' " + attributes + "/>";
  };
  const auto letters = [](const std::string& attributes, const std::string& animation) {
    return "<text y='50' font-size='40' " + attributes + ">" + animation +
           "<tspan font-size='20'>I II I</tspan></text>";
  };
  const auto fromEm = [](const std::string& attribute) {
    return "<animate attributeName='" + attribute + "' from='0.5em' to='10' dur='2s'/>";
  };
  return {
      {"StrokeWidth", inherited("", "attributeName='stroke-width' from='1em' to='20'"),
       line("stroke-width='30'")},
      {"StrokeWidthByZero", inherited("stroke-width='1em'", "attributeName='stroke-width' by='0'"),
       line("stroke-width='40'")},
      {"StrokeWidthInOneUnit", inherited("", "attributeName='stroke-width' from='1em' to='2em'"),
       line("stroke-width='60'")},
      {"DashArray",
       inherited("stroke-width='10'", "attributeName='stroke-dasharray' from='1em 5' to='20 5'"),
       line("stroke-width='10' stroke-dasharray='30 5'")},
      {"DashOffset",
       inherited("stroke-width='10' stroke-dasharray='50'",
                 "attributeName='stroke-dashoffset' from='1em' to='20'"),
       line("stroke-width='10' stroke-dasharray='50' stroke-dashoffset='30'")},
      {"LetterSpacing", letters("", fromEm("letter-spacing")), letters("letter-spacing='15'", "")},
      {"WordSpacing", letters("", fromEm("word-spacing")), letters("word-spacing='15'", "")},
  };
}

INSTANTIATE_TEST_SUITE_P(Inherited, RendererAnimationFontUnits,
                         testing::ValuesIn(FontUnitInheritedCases()), FontUnitCaseName);

/// A new font size of the animated element reaches a child that inherits the length.
TEST(RendererAnimationFontUnitsEdit, FontSizeOfTheAnimatedElement) {
  auto document = instantiateSubtree(
      "<g id='g' font-size='40' stroke='black'><animate attributeName='stroke-width' from='1em' "
      "to='20' dur='2s'/><path d='M0 50H100' font-size='20'/></g>",
      parser::SVGParser::Options(), Vector2i(100, 100));
  document.setTime(1.0);
  const auto drawsWidth = [&](const std::string& width) {
    auto expected =
        instantiateSubtree("<path d='M0 50H100' stroke='black' stroke-width='" + width + "'/>",
                           parser::SVGParser::Options(), Vector2i(100, 100));
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "edited_font_size_" + width, editor::tests::PixelmatchIdentityParams());
  };
  drawsWidth("30");
  document.querySelector("#g")->setAttribute("font-size", "60");
  drawsWidth("40");
}

TEST(RendererAnimationFontUnitsEdit, InactiveAndEndedAnimationStillResolveInheritedLength) {
  auto document = instantiateSubtree(
      "<g font-size='40' stroke='black' stroke-width='1em'>"
      "<animate attributeName='stroke-width' by='10' begin='10s' dur='1s'/>"
      "<path d='M0 50H100' font-size='20'/></g>",
      parser::SVGParser::Options(), Vector2i(100, 100));
  const auto drawsWidth = [&](double time, const std::string& width) {
    SCOPED_TRACE(time);
    document.setTime(time);
    auto expected =
        instantiateSubtree("<path d='M0 50H100' stroke='black' stroke-width='" + width + "'/>",
                           parser::SVGParser::Options(), Vector2i(100, 100));
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "inactive_inherited_length_" + width, editor::tests::PixelmatchIdentityParams());
  };
  drawsWidth(0.0, "40");
  drawsWidth(10.5, "45");
  drawsWidth(12.0, "40");
}

TEST(RendererAnimationFontUnitsEdit, InactiveHrefAnimationStillResolvesInheritedLength) {
  auto document = instantiateSubtree(
      "<g id='g' font-size='40' stroke='black' stroke-width='1em'>"
      "<path d='M0 50H100' font-size='20'/></g>"
      "<animate href='#g' attributeName='stroke-width' by='10' begin='10s' dur='1s'/>",
      parser::SVGParser::Options(), Vector2i(100, 100));
  document.setTime(0.0);
  auto expected = instantiateSubtree("<path d='M0 50H100' stroke='black' stroke-width='40'/>",
                                     parser::SVGParser::Options(), Vector2i(100, 100));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "inactive_href_inherited_length", editor::tests::PixelmatchIdentityParams());
}

/// A path whose `path-length` comes from a style while `pathLength` is animated.
struct AnimatedPathLengthCase {
  std::string name;
  std::string style;       ///< `style` attribute of the path.
  std::string animations;  ///< Animation elements inside the path.
  double time;
  std::string expected;  ///< `path-length` that draws the same.
  std::string pathAttributes = "";
  std::string sheet = "";          ///< Style sheet of the document.
  std::string parent = "";         ///< `style` attribute of the parent.
  std::string expectedInUse = "";  ///< `path-length` for the `<use>` copy, if it differs.
};

std::ostream& operator<<(std::ostream& os, const AnimatedPathLengthCase& testCase) {
  return os << testCase.name;
}

// The animated attribute is above normal style rules in the cascade and below `!important`.
TEST(RendererAnimationStyleBase, AnimatedPathLengthReplacesStyle) {
  const std::string style = "path-length: 16px";
  const std::string set = "<set attributeName='pathLength' to='4' dur='2s'/>";
  const std::string fromTo = "<animate attributeName='pathLength' from='4' to='8' dur='2s'/>";
  const std::string by = "<animate attributeName='pathLength' by='4' dur='2s'/>";
  const std::string toOnly = "<animate attributeName='pathLength' to='4' dur='2s'/>";
  const std::vector<AnimatedPathLengthCase> cases = {
      {"from_to", style, fromTo, 1, "6px"},
      {"from_to_over_rule", "", fromTo, 1, "6px", "", "#p { path-length: 16px }"},
      {"set", style, set, 1, "4px"},
      {"after_end", style, set, 3, "16px"},
      {"before_begin", style, "<set attributeName='pathLength' to='4' begin='1s' dur='2s'/>", 0.5,
       "16px"},
      {"freeze", style,
       "<animate attributeName='pathLength' from='4' to='8' dur='1s' fill='freeze'/>", 3, "8px"},
      {"zero", style, "<set attributeName='pathLength' to='0' dur='2s'/>", 1, "0px"},
      {"negative_is_ignored", style, "<set attributeName='pathLength' to='-4' dur='2s'/>", 1,
       "16px"},
      {"variable_is_ignored", "--x: 4px; " + style,
       "<set attributeName='pathLength' to='var(--x)' dur='2s'/>", 1, "16px"},
      {"unit_is_ignored", style, "<set attributeName='pathLength' to='4px' dur='2s'/>", 1, "16px"},
      {"style_with_variable", "--x: 16px; path-length: var(--x)", set, 1, "4px"},
      {"to_starts_at_variable", "--x: 16px; path-length: var(--x)", toOnly, 1, "10px"},
      {"to_starts_at_style", style, toOnly, 1, "10px"},
      {"by_adds_to_style", "path-length: 4px", by, 1, "6px"},
      {"by_adds_to_em", "font-size: 4px; path-length: 1em", by, 1, "6px"},
      {"by_adds_to_style_not_attribute", "path-length: 4px", by, 1, "6px", "pathLength='12'"},
      {"by_with_none", "path-length: none", by, 1, "2px", "pathLength='12'"},
      {"additive_sum", "path-length: 4px",
       "<animate attributeName='pathLength' from='2' to='4' dur='2s' additive='sum'/>", 1, "7px"},
      {"by_adds_to_lower_animation", style, set + by, 1, "6px"},
      {"none", "path-length: none", set, 1, "4px"},
      {"inherited", "path-length: inherit", set, 1, "4px", "", "", style},
      {"to_starts_at_inherited", "path-length: inherit", toOnly, 1, "10px", "", "", style, "2px"},
      {"by_adds_to_calc", "font-size: 2px; path-length: calc(1em + 2px)", by, 1, "6px"},
      {"spaces", style, "<set attributeName='pathLength' to=' 4 ' dur='2s'/>", 1, "4px"},
      {"important", "path-length: 16px !important", set, 1, "16px"},
      {"important_rule", "", set, 1, "16px", "", "#p { path-length: 16px !important }"},
      {"important_none", "path-length: none !important", set, 1, "none"},
  };
  const auto documentWith = [](const AnimatedPathLengthCase& testCase, bool useCopy) {
    // The styled group is the direct parent of the path, because the property is not inherited.
    const std::string group =
        "<g style='" + testCase.parent +
        "'><path id='p' d='M0 8H16' stroke='black' stroke-width='6' stroke-dasharray='1 1' " +
        testCase.pathAttributes + " style='" + testCase.style + "'>" + testCase.animations +
        "</path></g>";
    return instantiateSubtree("<style>" + testCase.sheet + "</style>" +
                                  (useCopy ? "<defs>" + group + "</defs><use href='#p'/>" : group),
                              parser::SVGParser::Options(), Vector2i(16, 16));
  };
  for (const AnimatedPathLengthCase& testCase : cases) {
    SCOPED_TRACE(testCase);
    for (const bool useCopy : {false, true}) {
      SCOPED_TRACE(useCopy ? "use" : "path");
      const bool differsInUse = useCopy && !testCase.expectedInUse.empty();
      auto expected = documentWith(
          {.style = "path-length: " + (differsInUse ? testCase.expectedInUse : testCase.expected)},
          false);
      const RendererBitmap expectedBitmap = RenderDocumentWithActiveBackend(expected);
      auto document = documentWith(testCase, useCopy);
      // An earlier frame must not become the base value of this one.
      document.setTime(testCase.time / 2);
      std::ignore = RenderDocumentWithActiveBackend(document);
      document.setTime(testCase.time);
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithActiveBackend(document), expectedBitmap,
          "animated_path_length_" + testCase.name + (useCopy ? "_use" : ""),
          editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// Draws \p animated at one second and expects the drawing of \p expected.
void ExpectDrawsLike(std::string_view animated, std::string_view expected, std::string_view name) {
  auto document = instantiateSubtree(animated, parser::SVGParser::Options(), Vector2i(16, 16));
  auto reference = instantiateSubtree(expected, parser::SVGParser::Options(), Vector2i(16, 16));
  document.setTime(1);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(reference),
      std::string(name), editor::tests::PixelmatchIdentityParams());
}

// Each `<use>` copy has its own font size, so the value beneath the animation differs.
TEST(RendererAnimationStyleBase, AnimatedPathLengthStartsAtTheStyleOfEachUse) {
  const auto documentWith = [](std::string_view pathStyle, std::string_view animation,
                               std::string_view first, std::string_view second) {
    return "<defs><path id='p' d='M0 0H16' stroke='black' stroke-width='6' stroke-dasharray='1 1'" +
           std::string(pathStyle) + ">" + std::string(animation) + "</path></defs><use href='#p' " +
           "y='4' style='" + std::string(first) + "'/><use href='#p' y='12' style='" +
           std::string(second) + "'/>";
  };
  const std::string expected =
      "<g stroke='black' stroke-width='6' stroke-dasharray='1 1'>"
      "<path d='M0 4H16' style='path-length: 6px'/>"
      "<path d='M0 12H16' style='path-length: 10px'/></g>";
  const std::string by = "<animate attributeName='pathLength' by='4' dur='2s'/>";
  ExpectDrawsLike(documentWith(" style='path-length: 1em'", by, "font-size: 4px", "font-size: 8px"),
                  expected, "animated_path_length_em_per_use");
  ExpectDrawsLike(
      documentWith(" style='path-length: inherit'", by, "path-length: 4px", "path-length: 8px"),
      expected, "animated_path_length_inherit_per_use");
  ExpectDrawsLike(documentWith(" style='path-length: var(--x)'", by, "--x: 4px", "--x: 8px"),
                  expected, "animated_path_length_variable_per_use");
}

TEST(RendererAnimationStyleBase, AnimatedPathLengthAppliesToEveryShape) {
  const std::string start =
      "<g fill='none' stroke='black' stroke-width='2' stroke-dasharray='1 1'>";
  for (const std::string_view shape :
       {"<path d='M2 2H14V14H2Z'", "<rect x='2' y='2' width='12' height='12'",
        "<circle cx='8' cy='8' r='6'", "<ellipse cx='8' cy='8' rx='6' ry='4'",
        "<line x1='2' y1='8' x2='14' y2='8'", "<polyline points='2,2 14,2 14,14'",
        "<polygon points='2,2 14,2 14,14'"}) {
    SCOPED_TRACE(shape);
    const std::string opening = start + std::string(shape);
    ExpectDrawsLike(opening +
                        " style='path-length: 16px'><set attributeName='pathLength' to='4' "
                        "dur='2s'/></" +
                        std::string(shape.substr(1, shape.find(' ') - 1)) + "></g>",
                    opening + " style='path-length: 4px'/></g>", "animated_path_length_shape");
  }
}

// `pathLength` is an attribute of shapes only, so it does not give a group a `path-length`.
TEST(RendererAnimationStyleBase, AnimatedPathLengthDoesNotApplyToGroup) {
  const std::string path =
      "<path d='M0 8H16' stroke='black' stroke-width='6' stroke-dasharray='1 1' "
      "style='path-length: inherit'/></g>";
  ExpectDrawsLike(
      "<g style='path-length: 16px'><set attributeName='pathLength' to='4' dur='2s'/>" + path,
      "<g style='path-length: 16px'>" + path, "animated_path_length_group");
}

TEST(RendererAnimationStyleBase, AnimatedPathLengthFollowsStyleEdit) {
  const auto documentWith = [](std::string_view style, std::string_view animation) {
    return instantiateSubtree(
        "<path id='p' d='M0 8H16' stroke='black' stroke-width='6' stroke-dasharray='1 1' style='" +
            std::string(style) + "'>" + std::string(animation) + "</path>",
        parser::SVGParser::Options(), Vector2i(16, 16));
  };
  auto document =
      documentWith("path-length: 4px", "<animate attributeName='pathLength' by='4' dur='2s'/>");
  auto path = document.querySelector("#p");
  ASSERT_THAT(path, testing::Ne(std::nullopt));
  document.setTime(1);
  for (const auto& [style, pathLength] : {std::pair<std::string, std::string>{"4px", "6px"},
                                          {"8px", "10px"},
                                          {"12px !important", "12px"}}) {
    SCOPED_TRACE(style);
    path->setStyle("path-length: " + style);
    auto expected = documentWith("path-length: " + pathLength, "");
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "animated_path_length_style_edit", editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, AnimatedPathLengthFollowsAttributeEdit) {
  const auto documentWith = [](std::string_view attribute, std::string_view animation) {
    return instantiateSubtree(
        "<path id='p' d='M0 8H16' stroke='black' stroke-width='6' stroke-dasharray='1 1' " +
            std::string(attribute) + ">" + std::string(animation) + "</path>",
        parser::SVGParser::Options(), Vector2i(16, 16));
  };
  auto document =
      documentWith("pathLength='4'", "<animate attributeName='pathLength' by='4' dur='2s'/>");
  auto path = document.querySelector("#p");
  ASSERT_THAT(path, testing::Ne(std::nullopt));
  document.setTime(1);
  const auto expectPathLength = [&](std::string_view pathLength) {
    SCOPED_TRACE(pathLength);
    auto expected = documentWith("pathLength='" + std::string(pathLength) + "'", "");
    editor::tests::CompareBitmapToBitmap(
        RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
        "animated_path_length_attribute_edit", editor::tests::PixelmatchIdentityParams());
  };
  expectPathLength("6");
  path->setAttribute("pathLength", "8");
  expectPathLength("10");
  path->removeAttribute("pathLength");
  expectPathLength("2");
}

TEST(RendererAnimationStyleBase, RemovedPathLengthAnimationRestoresStyle) {
  const auto documentWith = [](std::string_view animation) {
    return instantiateSubtree(
        "<path d='M0 8H16' stroke='black' stroke-width='6' stroke-dasharray='1 1' "
        "style='path-length: 4px'>" +
            std::string(animation) + "</path>",
        parser::SVGParser::Options(), Vector2i(16, 16));
  };
  auto document = documentWith("<set id='a' attributeName='pathLength' to='8'/>");
  auto expected = documentWith("");
  document.setTime(1);
  std::ignore = RenderDocumentWithActiveBackend(document);
  auto animation = document.querySelector("#a");
  ASSERT_THAT(animation, testing::Ne(std::nullopt));
  animation->remove();
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "removed_path_length_animation", editor::tests::PixelmatchIdentityParams());
}

TEST(RendererAnimationStyleBase, AnimatedPathLengthReplacesStyleForTextPath) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto documentWith = [](std::string_view style, std::string_view animation) {
    return instantiateSubtree("<defs><path id='p' d='M0 12H16' style='path-length: " +
                                  std::string(style) + "'>" + std::string(animation) +
                                  "</path></defs><text font-size='8'><textPath href='#p' "
                                  "startOffset='8'>H</textPath></text>",
                              parser::SVGParser::Options(), Vector2i(16, 16));
  };
  const std::string set = "<set attributeName='pathLength' to='32' begin='1s' dur='1s'/>";
  auto document = documentWith("16px", set);
  auto spaces =
      documentWith("16px", "<set attributeName='pathLength' to=' 32 ' begin='1s' dur='1s'/>");
  auto important = documentWith("16px !important", set);
  auto styled = documentWith("16px", "");
  auto animated = documentWith("32px", "");
  const RendererBitmap styledBitmap = RenderDocumentWithActiveBackend(styled);
  const RendererBitmap animatedBitmap = RenderDocumentWithActiveBackend(animated);
  // The first frame caches the text layout before the path length changes.
  for (const double time : {0.5, 1.5, 2.5, 1.5}) {
    SCOPED_TRACE(time);
    for (SVGDocument* current : {&document, &spaces}) {
      SCOPED_TRACE(current == &spaces ? "with spaces" : "without spaces");
      current->setTime(time);
      editor::tests::CompareBitmapToBitmap(
          RenderDocumentWithActiveBackend(*current), time == 1.5 ? animatedBitmap : styledBitmap,
          "animated_path_length_text", editor::tests::PixelmatchIdentityParams());
    }
    important.setTime(time);
    editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(important), styledBitmap,
                                         "animated_path_length_text_important",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererAnimationStyleBase, AnimatedPathLengthToOnlyPreservesCombinedUnderlier) {
  // Base 4 + frozen by(-20) = -16, to(8) at t=2s interpolates to -4, + frozen by(10) = 6.
  auto document = instantiateSubtree(
      "<path d='M10 50H110' pathLength='4' stroke='black' stroke-width='10' "
      "stroke-dasharray='2 2'>"
      "<animate attributeName='pathLength' by='-20' dur='1s' fill='freeze'/>"
      "<animate attributeName='pathLength' to='8' begin='1s' dur='2s'/>"
      "<animate attributeName='pathLength' by='10' begin='1s' dur='1s' fill='freeze'/>"
      "</path>",
      parser::SVGParser::Options(), Vector2i(120, 100));
  auto expected = instantiateSubtree(
      "<path d='M10 50H110' style='path-length: 6px' stroke='black' stroke-width='10' "
      "stroke-dasharray='2 2'/>",
      parser::SVGParser::Options(), Vector2i(120, 100));
  document.setTime(2.0);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(document), RenderDocumentWithActiveBackend(expected),
      "animated_path_length_combined_to_underlier", editor::tests::PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::svg
