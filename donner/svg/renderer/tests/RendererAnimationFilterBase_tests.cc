/// @file
/// An animated filter value is presented without replacing the authored one: getters and typed
/// state keep the authored value, edits during playback change it, and it returns afterwards.
#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGFEBlendElement.h"
#include "donner/svg/SVGFECompositeElement.h"
#include "donner/svg/SVGFEGaussianBlurElement.h"
#include "donner/svg/SVGFEMergeNodeElement.h"
#include "donner/svg/SVGFEOffsetElement.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg {
namespace {

using testing::_;
using testing::ElementsAre;
using testing::FieldsAre;
using testing::Optional;

/// A 2x2 solid red PNG as a data URI.
constexpr std::string_view kRedImageDataUri =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAEElEQVR4nGP4z8AARAwQCgAf7gP9i18U1AAAAABJRU5E"
    "rkJggg==";

/// A 16x16 document whose rect is filtered by a red flood `red`, a blue flood `blue` and then
/// \p primitives, followed by \p animation.
SVGDocument FilterDocument(std::string_view primitives, std::string_view animation = {}) {
  return instantiateSubtree(
      "<defs><filter id='f' filterUnits='userSpaceOnUse' x='0' y='0' width='16' height='16' "
      "color-interpolation-filters='sRGB'><feFlood flood-color='red' result='red'/>"
      "<feFlood flood-color='blue' result='blue'/>" +
          std::string(primitives) +
          "</filter></defs><rect x='4' y='4' width='8' height='8' fill='#804020' "
          "filter='url(#f)'/>" +
          std::string(animation),
      parser::SVGParser::Options(), Vector2i(16, 16));
}

/// A `<set>` of \p attribute on `#p` to \p value during the first second.
std::string SetFor1s(std::string_view attribute, std::string_view value) {
  return "<set href='#p' attributeName='" + std::string(attribute) + "' to='" + std::string(value) +
         "' dur='1s'/>";
}

/// \p primitives with its `@` placeholder replaced by \p attribute set to \p value.
std::string WithAttribute(std::string primitives, std::string_view attribute,
                          std::string_view value) {
  return primitives.replace(primitives.find('@'), 1,
                            std::string(attribute) + "='" + std::string(value) + "'");
}

/// Draws \p document at \p time with \p renderer, which keeps its caches between calls.
RendererBitmap DrawAt(RendererInterface& renderer, SVGDocument& document, double time) {
  document.setTime(time);
  renderer.draw(document);
  return SnapshotActiveFrame(renderer);
}

/// Renders a document authored with \p primitives.
RendererBitmap RenderAuthored(std::string_view primitives) {
  SVGDocument document = FilterDocument(primitives);
  return RenderDocumentWithActiveBackend(document);
}

/// Requires \p actual and \p expected to be comparable and to differ in at least one pixel.
void ExpectPixelsDiffer(const RendererBitmap& actual, const RendererBitmap& expected,
                        std::string_view label) {
  SCOPED_TRACE(label);
  int mismatchedPixels = -1;
  EXPECT_NONFATAL_FAILURE(
      editor::tests::CompareBitmapToBitmap(
          actual, expected, label, editor::tests::PixelmatchIdentityParams(), &mismatchedPixels),
      "pixels differ");
  EXPECT_GT(mismatchedPixels, 0);
}

/// The element `#p` of \p document.
SVGElement Target(SVGDocument& document) {
  std::optional<SVGElement> target = document.querySelector("#p");
  UTILS_RELEASE_ASSERT(target.has_value());
  return *target;
}

/// The typed component \p T of `#p`.
template <typename T>
const T& TargetComponent(SVGDocument& document UTILS_LIFETIME_BOUND) {
  return Target(document).entityHandle().get<T>();
}

/// One animatable filter attribute, with values that render differently from \c base.
struct AttributeCase {
  std::string name;        //!< Test name.
  std::string primitives;  //!< Primitives with target `#p` and `@` in place of the attribute.
  std::string attribute;   //!< The animated attribute.
  std::string base;        //!< Authored value, different from the attribute's initial value.
  std::string animated;    //!< Value set by the animation.
  /// Value set during playback. An invalid one gives the attribute its initial value.
  std::string edited = "bogus";
};

void PrintTo(const AttributeCase& value, std::ostream* os) {
  *os << value.name;
}

class RendererAnimationFilterBase : public testing::TestWithParam<AttributeCase> {};

// One renderer draws every frame, so a filter result cached for another time would be visible.
TEST_P(RendererAnimationFilterBase, PresentsTheAnimatedValueAndKeepsTheAuthoredOne) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }
  const AttributeCase& item = GetParam();
  const std::string basePrimitives = WithAttribute(item.primitives, item.attribute, item.base);
  const RendererBitmap base = RenderAuthored(basePrimitives);
  const RendererBitmap animated =
      RenderAuthored(WithAttribute(item.primitives, item.attribute, item.animated));
  ExpectPixelsDiffer(base, animated, item.name + "_base_differs_from_animated");

  SVGDocument document = FilterDocument(basePrimitives, SetFor1s(item.attribute, item.animated));
  const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  for (const double time : {0.5, 2.0, 0.5}) {
    SCOPED_TRACE(time);
    editor::tests::CompareBitmapToBitmap(DrawAt(*renderer, document, time),
                                         time < 1 ? animated : base,
                                         item.name + (time < 1 ? "_animated" : "_restored"),
                                         editor::tests::PixelmatchIdentityParams());
    EXPECT_THAT(Target(document).getAttribute(xml::XMLQualifiedNameRef(item.attribute)),
                Optional(testing::Eq(RcString(item.base))));
  }
}

// An edit made during playback shows once the animation ends, as in a document that was never
// animated.
TEST_P(RendererAnimationFilterBase, EditDuringPlaybackMatchesTheAuthoredMarkup) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }
  const AttributeCase& item = GetParam();
  const std::string basePrimitives = WithAttribute(item.primitives, item.attribute, item.base);
  const RendererBitmap animated =
      RenderAuthored(WithAttribute(item.primitives, item.attribute, item.animated));
  const RendererBitmap edited =
      RenderAuthored(WithAttribute(item.primitives, item.attribute, item.edited));
  ExpectPixelsDiffer(RenderAuthored(basePrimitives), edited,
                     item.name + "_base_differs_from_edited");

  SVGDocument document = FilterDocument(basePrimitives, SetFor1s(item.attribute, item.animated));
  const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  (void)DrawAt(*renderer, document, 0.5);
  Target(document).setAttribute(xml::XMLQualifiedNameRef(item.attribute), item.edited);
  editor::tests::CompareBitmapToBitmap(DrawAt(*renderer, document, 0.5), animated,
                                       item.name + "_edited_while_animated",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(DrawAt(*renderer, document, 2), edited,
                                       item.name + "_edited_after_animation",
                                       editor::tests::PixelmatchIdentityParams());
}

std::vector<AttributeCase> AttributeCases() {
  const auto transfer = [](std::string_view function) {
    return "<feComponentTransfer in='SourceGraphic'>" + std::string(function) +
           "</feComponentTransfer>";
  };
  const auto diffuse = [](std::string_view light) {
    return "<feDiffuseLighting in='SourceGraphic' surfaceScale='5'>" + std::string(light) +
           "</feDiffuseLighting>";
  };
  const auto diffuseWith = [](std::string_view attributes) {
    return "<feDiffuseLighting id='p' in='SourceGraphic' " + std::string(attributes) +
           "><feDistantLight azimuth='45' elevation='45'/></feDiffuseLighting>";
  };
  const auto specularWith = [](std::string_view attributes) {
    return "<feSpecularLighting id='p' in='SourceGraphic' " + std::string(attributes) +
           "><feDistantLight azimuth='45' elevation='45'/></feSpecularLighting>";
  };
  const auto spot = [&](std::string_view attributes) {
    return diffuse("<feSpotLight id='p' " + std::string(attributes) + "/>");
  };
  const std::string arithmetic =
      "<feComposite id='p' in='SourceGraphic' in2='blue' operator='arithmetic' ";
  // Moves the source graphic to the region's top-left corner, so edge modes change the result.
  const std::string corner = "<feOffset in='SourceGraphic' dx='-4' dy='-4'/>";
  const std::string target =
      "<feConvolveMatrix id='p' in='SourceGraphic' kernelMatrix='1 0 0 0 0 0 0 0 0' ";
  const std::string displacement = "<feDisplacementMap id='p' in='SourceGraphic' in2='red' ";
  return {
      {"BlendMode", "<feBlend id='p' in='SourceGraphic' in2='blue' @/>", "mode", "multiply",
       "screen"},
      {"MatrixType", "<feColorMatrix id='p' in='SourceGraphic' values='90' @/>", "type",
       "hueRotate", "luminanceToAlpha", "matrix"},
      {"MatrixValues", "<feColorMatrix id='p' in='SourceGraphic' type='saturate' @/>", "values",
       ".3", ".8", ".5"},
      {"FunctionType", transfer("<feFuncA id='p' slope='.5' amplitude='.25' @/>"), "type", "linear",
       "gamma"},
      {"FunctionTable", transfer("<feFuncR id='p' type='table' @/>"), "tableValues", "0 0", "1 1"},
      {"FunctionSlope", transfer("<feFuncR id='p' type='linear' @/>"), "slope", ".25", ".75"},
      {"FunctionIntercept", transfer("<feFuncB id='p' type='linear' @/>"), "intercept", ".5",
       ".25"},
      {"FunctionAmplitude", transfer("<feFuncR id='p' type='gamma' @/>"), "amplitude", ".5", ".25"},
      {"FunctionExponent", transfer("<feFuncR id='p' type='gamma' @/>"), "exponent", "3", "2"},
      {"FunctionOffset", transfer("<feFuncG id='p' type='gamma' @/>"), "offset", ".5", ".25"},
      {"CompositeOperator", "<feComposite id='p' in='SourceGraphic' in2='blue' @/>", "operator",
       "xor", "out"},
      {"CompositeK1", arithmetic + "k2='.5' k3='.5' @/>", "k1", "1", ".5"},
      {"CompositeK2", arithmetic + "k3='.5' @/>", "k2", ".5", ".25"},
      {"CompositeK3", arithmetic + "k2='.5' @/>", "k3", ".5", ".25"},
      {"CompositeK4", arithmetic + "k2='.5' @/>", "k4", ".25", ".5"},
      {"ConvolveOrder",
       "<feConvolveMatrix id='p' in='SourceGraphic' kernelMatrix='2' divisor='1' @/>", "order", "1",
       "3"},
      {"ConvolveKernel", "<feConvolveMatrix id='p' in='SourceGraphic' @/>", "kernelMatrix",
       "0 0 0 0 0 0 0 0 1", "1 0 0 0 0 0 0 0 0"},
      {"ConvolveDivisor",
       "<feConvolveMatrix id='p' in='SourceGraphic' kernelMatrix='1 1 1 1 1 1 1 1 1' @/>",
       "divisor", "18", "36"},
      {"ConvolveBias",
       "<feConvolveMatrix id='p' in='SourceGraphic' kernelMatrix='0 0 0 0 1 0 0 0 0' @/>", "bias",
       ".5", ".25"},
      {"ConvolveTargetX", target + "targetY='0' @/>", "targetX", "0", "2"},
      {"ConvolveTargetY", target + "targetX='0' @/>", "targetY", "0", "2"},
      {"ConvolveEdgeMode", corner + "<feConvolveMatrix id='p' kernelMatrix='0 0 0 0 0 0 0 0 1' @/>",
       "edgeMode", "none", "duplicate"},
      {"ConvolvePreserveAlpha",
       "<feConvolveMatrix id='p' in='SourceGraphic' kernelMatrix='0 0 0 0 .5 0 0 0 0' "
       "divisor='1' @/>",
       "preserveAlpha", "true", "false"},
      {"DiffuseSurfaceScale", diffuseWith("diffuseConstant='.5' @"), "surfaceScale", "5", "10"},
      {"DiffuseConstant", diffuseWith("surfaceScale='5' @"), "diffuseConstant", ".5", ".25"},
      {"SpecularSurfaceScale", specularWith("specularExponent='8' @"), "surfaceScale", "5", "10"},
      {"SpecularConstant", specularWith("specularExponent='8' @"), "specularConstant", ".5", ".25"},
      {"SpecularExponent", specularWith("surfaceScale='5' @"), "specularExponent", "8", "4"},
      {"DistantAzimuth", diffuse("<feDistantLight id='p' elevation='30' @/>"), "azimuth", "90",
       "180"},
      {"DistantElevation", diffuse("<feDistantLight id='p' azimuth='90' @/>"), "elevation", "30",
       "60"},
      {"PointX", diffuse("<fePointLight id='p' y='8' z='2' @/>"), "x", "8", "12"},
      {"PointY", diffuse("<fePointLight id='p' x='8' z='2' @/>"), "y", "8", "12"},
      {"PointZ", diffuse("<fePointLight id='p' x='8' y='8' @/>"), "z", "2", "10"},
      {"SpotX", spot("y='8' z='12' pointsAtX='4' pointsAtY='8' @"), "x", "8", "12"},
      {"SpotY", spot("x='8' z='12' pointsAtX='4' pointsAtY='8' @"), "y", "8", "12"},
      {"SpotZ", spot("x='8' y='8' pointsAtX='4' pointsAtY='8' pointsAtZ='-8' @"), "z", "12", "6"},
      {"SpotPointsAtX", spot("x='8' y='8' z='12' pointsAtY='8' specularExponent='4' @"),
       "pointsAtX", "4", "12"},
      {"SpotPointsAtY", spot("x='8' y='8' z='12' pointsAtX='8' specularExponent='4' @"),
       "pointsAtY", "4", "12"},
      {"SpotPointsAtZ", spot("x='8' y='8' z='12' pointsAtX='4' specularExponent='4' @"),
       "pointsAtZ", "-8", "6"},
      {"SpotExponent", spot("x='8' y='8' z='12' pointsAtX='4' pointsAtY='8' @"), "specularExponent",
       "4", "16"},
      {"SpotConeAngle", spot("x='8' y='8' z='12' pointsAtX='8' pointsAtY='8' @"),
       "limitingConeAngle", "15", "5"},
      {"DisplacementScale", displacement + "@/>", "scale", "8", "4"},
      {"DisplacementXChannel", displacement + "scale='8' yChannelSelector='B' @/>",
       "xChannelSelector", "B", "R"},
      {"DisplacementYChannel", displacement + "scale='8' xChannelSelector='B' @/>",
       "yChannelSelector", "B", "R"},
      {"ShadowDx", "<feDropShadow id='p' in='SourceGraphic' stdDeviation='0' @/>", "dx", "-3", "4"},
      {"ShadowDy", "<feDropShadow id='p' in='SourceGraphic' stdDeviation='0' @/>", "dy", "-3", "4"},
      {"ShadowDeviation", "<feDropShadow id='p' in='SourceGraphic' @/>", "stdDeviation", "0", "1"},
      {"BlurDeviation", "<feGaussianBlur id='p' in='SourceGraphic' @/>", "stdDeviation", "3", "1",
       "2"},
      {"BlurEdgeMode", corner + "<feGaussianBlur id='p' stdDeviation='2' @/>", "edgeMode", "wrap",
       "duplicate"},
      {"OffsetDx", "<feOffset id='p' in='SourceGraphic' @/>", "dx", "3", "-2"},
      {"OffsetDy", "<feOffset id='p' in='SourceGraphic' @/>", "dy", "3", "-2"},
      {"MorphologyOperator", "<feMorphology id='p' in='SourceGraphic' radius='1' @/>", "operator",
       "dilate", "erode"},
      {"MorphologyRadius", "<feMorphology id='p' in='SourceGraphic' operator='dilate' @/>",
       "radius", "1", "2"},
      {"TurbulenceFrequency", "<feTurbulence id='p' @/>", "baseFrequency", ".3", ".1"},
      {"TurbulenceOctaves", "<feTurbulence id='p' baseFrequency='.1' @/>", "numOctaves", "2", "3"},
      {"TurbulenceSeed", "<feTurbulence id='p' baseFrequency='.3' @/>", "seed", "3", "5"},
      {"TurbulenceStitch", "<feTurbulence id='p' baseFrequency='.13 .17' @/>", "stitchTiles",
       "stitch", "noStitch"},
      {"TurbulenceType", "<feTurbulence id='p' baseFrequency='.3' @/>", "type", "fractalNoise",
       "turbulence"},
      {"ImageAspect",
       "<feImage id='p' href='" + std::string(kRedImageDataUri) + "' width='16' height='8' @/>",
       "preserveAspectRatio", "none", "xMinYMin meet"},
      {"MergeInput", "<feMerge><feMergeNode in='SourceGraphic'/><feMergeNode id='p' @/></feMerge>",
       "in", "red", "SourceGraphic"},
  };
}

INSTANTIATE_TEST_SUITE_P(Attributes, RendererAnimationFilterBase,
                         testing::ValuesIn(AttributeCases()),
                         [](const testing::TestParamInfo<AttributeCase>& info) {
                           return info.param.name;
                         });

/// Frames sampled from one interpolated attribute by a single renderer.
struct SampledCase {
  std::string name;        //!< Test name.
  std::string primitives;  //!< Primitives with target `#p` and `@` in place of the attribute.
  std::string attribute;   //!< Attribute animated from 0 to 4 over four seconds.
};

void PrintTo(const SampledCase& value, std::ostream* os) {
  *os << value.name;
}

class RendererAnimationFilterFrames : public testing::TestWithParam<SampledCase> {};

TEST_P(RendererAnimationFilterFrames, EachFrameUsesItsOwnSampledValue) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }
  const SampledCase& item = GetParam();
  SVGDocument document = FilterDocument(
      WithAttribute(item.primitives, item.attribute, "5"),
      "<animate href='#p' attributeName='" + item.attribute + "' from='0' to='4' dur='4s'/>");
  const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  RendererBitmap previous;
  for (const int time : {1, 2, 3, 2, 5}) {
    SCOPED_TRACE(time);
    const RendererBitmap expected =
        RenderAuthored(WithAttribute(item.primitives, item.attribute, std::to_string(time)));
    if (!previous.empty()) {
      ExpectPixelsDiffer(previous, expected, item.name + "_frames_differ");
    }
    editor::tests::CompareBitmapToBitmap(DrawAt(*renderer, document, time), expected,
                                         item.name + "_at_" + std::to_string(time),
                                         editor::tests::PixelmatchIdentityParams());
    previous = expected;
  }
}

INSTANTIATE_TEST_SUITE_P(
    Attributes, RendererAnimationFilterFrames,
    testing::Values(
        SampledCase{"ShadowDx", "<feDropShadow id='p' in='SourceGraphic' stdDeviation='0' @/>",
                    "dx"},
        SampledCase{"OffsetDx", "<feOffset id='p' in='SourceGraphic' @/>", "dx"},
        SampledCase{"MorphologyRadius",
                    "<feMorphology id='p' in='SourceGraphic' operator='dilate' @/>", "radius"},
        SampledCase{"TurbulenceSeed", "<feTurbulence id='p' baseFrequency='.3' @/>", "seed"},
        SampledCase{"LightHeight",
                    "<feDiffuseLighting in='SourceGraphic'><fePointLight id='p' x='8' y='8' "
                    "@/></feDiffuseLighting>",
                    "z"}),
    [](const testing::TestParamInfo<SampledCase>& info) { return info.param.name; });

TEST(RendererAnimationFilterGetters, ReturnTheAuthoredValueAtEveryTime) {
  SVGDocument document = instantiateSubtree(
      R"svg(<filter id="f">
        <feOffset id="offset" dx="1" dy="2"><set attributeName="dx" to="5" dur="2s"/>
          <set attributeName="dy" to="6" dur="2s"/></feOffset>
        <feGaussianBlur id="blur" stdDeviation="1 2">
          <set attributeName="stdDeviation" to="5" dur="2s"/></feGaussianBlur>
        <feBlend id="blend" mode="screen"><set attributeName="mode" to="multiply" dur="2s"/>
          </feBlend>
        <feComposite id="composite" operator="arithmetic" k1=".1" k2=".2" k3=".3" k4=".4">
          <set attributeName="operator" to="xor" dur="2s"/>
          <set attributeName="k1" to="5" dur="2s"/><set attributeName="k2" to="5" dur="2s"/>
          <set attributeName="k3" to="5" dur="2s"/><set attributeName="k4" to="5" dur="2s"/>
        </feComposite>
        <feMerge><feMergeNode id="node" in="SourceAlpha">
          <set attributeName="in" to="SourceGraphic" dur="2s"/></feMergeNode></feMerge>
      </filter><rect width="9" height="9" filter="url(#f)"/>)svg",
      parser::SVGParser::Options(), Vector2i(20, 20));
  const auto expectAuthored = [&] {
    const auto offset = document.querySelector("#offset")->cast<SVGFEOffsetElement>();
    EXPECT_THAT(std::vector({offset.dx(), offset.dy()}), ElementsAre(1, 2));
    const auto blur = document.querySelector("#blur")->cast<SVGFEGaussianBlurElement>();
    EXPECT_THAT(std::vector({blur.stdDeviationX(), blur.stdDeviationY()}), ElementsAre(1, 2));
    EXPECT_EQ(document.querySelector("#blend")->cast<SVGFEBlendElement>().mode(),
              MixBlendMode::Screen);
    const auto composite = document.querySelector("#composite")->cast<SVGFECompositeElement>();
    EXPECT_EQ(composite.compositeOperator(), CompositeOperator::Arithmetic);
    EXPECT_THAT(std::vector({composite.k1(), composite.k2(), composite.k3(), composite.k4()}),
                ElementsAre(.1, .2, .3, .4));
    EXPECT_THAT(document.querySelector("#node")->cast<SVGFEMergeNodeElement>().in1(),
                Optional(testing::Eq(RcString("SourceAlpha"))));
  };
  expectAuthored();
  for (const double time : {1.0, 3.0, 1.0}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    expectAuthored();
    (void)RenderDocumentWithActiveBackend(document);
    expectAuthored();
  }
}

/// One typed setter called on `#p` while its attribute is animated.
struct SetterCase {
  std::string name;        //!< Test name.
  std::string primitives;  //!< Primitives with target `#p` and `@` in place of the attribute.
  std::string attribute;   //!< The animated attribute.
  std::string base;        //!< Authored value before the call.
  std::string animated;    //!< Value set by the animation.
  std::string edited;      //!< The attribute value the setter writes.
  std::function<void(SVGElement&)> apply;  //!< Calls the setter.
};

void PrintTo(const SetterCase& value, std::ostream* os) {
  *os << value.name;
}

class RendererAnimationFilterSetter : public testing::TestWithParam<SetterCase> {};

TEST_P(RendererAnimationFilterSetter, ChangesTheAuthoredValueDuringPlayback) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }
  const SetterCase& item = GetParam();
  const auto authored = [&](std::string_view value) {
    return WithAttribute(item.primitives, item.attribute, value);
  };
  const RendererBitmap edited = RenderAuthored(authored(item.edited));
  ExpectPixelsDiffer(RenderAuthored(authored(item.base)), edited,
                     item.name + "_base_differs_from_edited");

  SVGDocument document =
      FilterDocument(authored(item.base), SetFor1s(item.attribute, item.animated));
  const std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  (void)DrawAt(*renderer, document, 0.5);
  SVGElement target = Target(document);
  item.apply(target);
  editor::tests::CompareBitmapToBitmap(
      DrawAt(*renderer, document, 0.5), RenderAuthored(authored(item.animated)),
      item.name + "_set_while_animated", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(DrawAt(*renderer, document, 2), edited,
                                       item.name + "_set_after_animation",
                                       editor::tests::PixelmatchIdentityParams());
}

std::vector<SetterCase> SetterCases() {
  const std::string composite = "<feComposite id='p' in='SourceGraphic' in2='blue' ";
  const auto coefficient = [&](std::string name, std::string attribute, std::string others,
                               void (SVGFECompositeElement::*set)(double)) {
    return SetterCase{std::move(name),
                      composite + "operator='arithmetic' " + others + " @/>",
                      std::move(attribute),
                      ".5",
                      ".25",
                      ".75",
                      [set](SVGElement& p) { (p.cast<SVGFECompositeElement>().*set)(0.75); }};
  };
  return {
      {"BlendMode", "<feBlend id='p' in='SourceGraphic' in2='blue' @/>", "mode", "multiply",
       "screen", "difference",
       [](SVGElement& p) { p.cast<SVGFEBlendElement>().setMode(MixBlendMode::Difference); }},
      {"CompositeOperator", composite + "@/>", "operator", "xor", "out", "in",
       [](SVGElement& p) {
         p.cast<SVGFECompositeElement>().setCompositeOperator(CompositeOperator::In);
       }},
      coefficient("CompositeK1", "k1", "k2='.25' k3='.25'", &SVGFECompositeElement::setK1),
      coefficient("CompositeK2", "k2", "", &SVGFECompositeElement::setK2),
      coefficient("CompositeK3", "k3", "", &SVGFECompositeElement::setK3),
      coefficient("CompositeK4", "k4", "", &SVGFECompositeElement::setK4),
      {"MergeInput", "<feMerge><feMergeNode in='SourceGraphic'/><feMergeNode id='p' @/></feMerge>",
       "in", "red", "SourceGraphic", "blue",
       [](SVGElement& p) { p.cast<SVGFEMergeNodeElement>().setIn1("blue"); }},
      {"OffsetDx", "<feOffset id='p' in='SourceGraphic' @/>", "dx", "3", "-2", "1",
       [](SVGElement& p) { p.cast<SVGFEOffsetElement>().setOffset(1, 0); }},
      {"BlurDeviation", "<feGaussianBlur id='p' in='SourceGraphic' @/>", "stdDeviation", "3", "1",
       "2", [](SVGElement& p) { p.cast<SVGFEGaussianBlurElement>().setStdDeviation(2, 2); }},
  };
}

INSTANTIATE_TEST_SUITE_P(Setters, RendererAnimationFilterSetter, testing::ValuesIn(SetterCases()),
                         [](const testing::TestParamInfo<SetterCase>& info) {
                           return info.param.name;
                         });

/// Renders \p primitives while `#p` has each attribute in \p animations set to the paired value.
SVGDocument RenderAnimated(
    std::string_view primitives,
    const std::vector<std::pair<std::string_view, std::string_view>>& animations) {
  std::string markup;
  for (const auto& [attribute, value] : animations) {
    markup += SetFor1s(attribute, value);
  }
  SVGDocument document = FilterDocument(primitives, markup);
  document.setTime(0.5);
  (void)RenderDocumentWithActiveBackend(document);
  return document;
}

TEST(RendererAnimationFilterTypedState, ColorPrimitivesKeepTheAuthoredValues) {
  using components::FEColorMatrixComponent;
  using components::FEFuncComponent;
  SVGDocument blend = RenderAnimated("<feBlend id='p' mode='screen'/>", {{"mode", "multiply"}});
  EXPECT_EQ(TargetComponent<components::FEBlendComponent>(blend).mode, MixBlendMode::Screen);

  SVGDocument matrix = RenderAnimated("<feColorMatrix id='p' type='saturate' values='.25'/>",
                                      {{"type", "hueRotate"}, {"values", "90"}});
  EXPECT_THAT(TargetComponent<FEColorMatrixComponent>(matrix),
              FieldsAre(FEColorMatrixComponent::Type::Saturate, ElementsAre(.25)));

  SVGDocument function = RenderAnimated(
      "<feComponentTransfer><feFuncG id='p' type='linear' tableValues='0 1' slope='2' "
      "intercept='3' amplitude='4' exponent='5' offset='6'/></feComponentTransfer>",
      {{"type", "gamma"},
       {"tableValues", "1 0"},
       {"slope", "9"},
       {"intercept", "9"},
       {"amplitude", "9"},
       {"exponent", "9"},
       {"offset", "9"}});
  EXPECT_THAT(TargetComponent<FEFuncComponent>(function),
              FieldsAre(FEFuncComponent::Channel::G, FEFuncComponent::FuncType::Linear,
                        ElementsAre(0, 1), 2, 3, 4, 5, 6));

  SVGDocument composite =
      RenderAnimated("<feComposite id='p' operator='xor' k1='1' k2='2' k3='3' k4='4'/>",
                     {{"operator", "in"}, {"k1", "9"}, {"k2", "9"}, {"k3", "9"}, {"k4", "9"}});
  EXPECT_THAT(TargetComponent<components::FECompositeComponent>(composite),
              FieldsAre(CompositeOperator::Xor, 1, 2, 3, 4));
}

TEST(RendererAnimationFilterTypedState, SamplingPrimitivesKeepTheAuthoredValues) {
  using components::FEConvolveMatrixComponent;
  using components::FEDisplacementMapComponent;
  using components::FEMorphologyComponent;
  using components::FETurbulenceComponent;
  SVGDocument convolve = RenderAnimated(
      "<feConvolveMatrix id='p' order='2 1' kernelMatrix='1 2' divisor='3' bias='4' targetX='1' "
      "targetY='0' edgeMode='wrap' preserveAlpha='true'/>",
      {{"order", "1"},
       {"kernelMatrix", "9"},
       {"divisor", "9"},
       {"bias", "9"},
       {"targetX", "0"},
       {"targetY", "9"},
       {"edgeMode", "none"},
       {"preserveAlpha", "false"}});
  EXPECT_THAT(
      TargetComponent<FEConvolveMatrixComponent>(convolve),
      FieldsAre(2, 1, ElementsAre(1, 2), Optional(3.0), 4, Optional(1), Optional(0),
                FEConvolveMatrixComponent::EdgeMode::Wrap, testing::Eq(std::nullopt), true, false));

  SVGDocument overLimit = RenderAnimated(
      "<feConvolveMatrix id='p' order='2' kernelMatrix='1 2 3 4'/>", {{"order", "1000"}});
  EXPECT_THAT(TargetComponent<FEConvolveMatrixComponent>(overLimit),
              FieldsAre(2, 2, ElementsAre(1, 2, 3, 4), testing::Eq(std::nullopt), 0,
                        testing::Eq(std::nullopt), testing::Eq(std::nullopt),
                        FEConvolveMatrixComponent::EdgeMode::Duplicate, testing::Eq(std::nullopt),
                        false, false));

  SVGDocument morphology = RenderAnimated("<feMorphology id='p' operator='dilate' radius='1 2'/>",
                                          {{"operator", "erode"}, {"radius", "3"}});
  EXPECT_THAT(TargetComponent<FEMorphologyComponent>(morphology),
              FieldsAre(FEMorphologyComponent::Operator::Dilate, 1, 2));

  SVGDocument displacement = RenderAnimated(
      "<feDisplacementMap id='p' scale='1' xChannelSelector='R' yChannelSelector='G'/>",
      {{"scale", "9"}, {"xChannelSelector", "B"}, {"yChannelSelector", "A"}});
  EXPECT_THAT(
      TargetComponent<FEDisplacementMapComponent>(displacement),
      FieldsAre(1, FEDisplacementMapComponent::Channel::R, FEDisplacementMapComponent::Channel::G));

  SVGDocument turbulence = RenderAnimated(
      "<feTurbulence id='p' type='fractalNoise' baseFrequency='.1 .2' numOctaves='2' seed='3' "
      "stitchTiles='stitch'/>",
      {{"type", "turbulence"},
       {"baseFrequency", ".5"},
       {"numOctaves", "4"},
       {"seed", "9"},
       {"stitchTiles", "noStitch"}});
  EXPECT_THAT(TargetComponent<FETurbulenceComponent>(turbulence),
              FieldsAre(FETurbulenceComponent::Type::FractalNoise, .1, .2, 2, 3, true));
}

TEST(RendererAnimationFilterTypedState, ShadowImageAndMergeKeepTheAuthoredValues) {
  SVGDocument shadow = RenderAnimated("<feDropShadow id='p' dx='3' dy='4' stdDeviation='1 5'/>",
                                      {{"dx", "9"}, {"dy", "9"}, {"stdDeviation", "2"}});
  EXPECT_THAT(TargetComponent<components::FEDropShadowComponent>(shadow),
              FieldsAre(3, 4, 1, 5, _, _));

  SVGDocument image = RenderAnimated("<feImage id='p' preserveAspectRatio='none'/>",
                                     {{"preserveAspectRatio", "xMinYMin slice"}});
  EXPECT_THAT(TargetComponent<components::FEImageComponent>(image).preserveAspectRatio,
              FieldsAre(PreserveAspectRatio::Align::None, PreserveAspectRatio::MeetOrSlice::Meet));

  SVGDocument merge =
      RenderAnimated("<feMerge><feMergeNode id='p' in='red'/></feMerge>", {{"in", "blue"}});
  EXPECT_THAT(TargetComponent<components::FEMergeNodeComponent>(merge).in,
              Optional(testing::Eq(components::FilterInput::FromAttribute("red"))));
}

TEST(RendererAnimationFilterTypedState, LightingKeepsTheAuthoredValues) {
  using components::LightSourceComponent;
  SVGDocument diffuse = RenderAnimated(
      "<feDiffuseLighting id='p' surfaceScale='2' diffuseConstant='3'><feDistantLight/>"
      "</feDiffuseLighting>",
      {{"surfaceScale", "9"}, {"diffuseConstant", "9"}});
  EXPECT_THAT(TargetComponent<components::FEDiffuseLightingComponent>(diffuse), FieldsAre(2, 3, _));

  SVGDocument specular = RenderAnimated(
      "<feSpecularLighting id='p' surfaceScale='2' specularConstant='3' specularExponent='4'>"
      "<feDistantLight/></feSpecularLighting>",
      {{"surfaceScale", "9"}, {"specularConstant", "9"}, {"specularExponent", "9"}});
  EXPECT_THAT(TargetComponent<components::FESpecularLightingComponent>(specular),
              FieldsAre(2, 3, 4, _));

  SVGDocument distant = RenderAnimated(
      "<feDiffuseLighting><feDistantLight id='p' azimuth='10' elevation='20'/>"
      "</feDiffuseLighting>",
      {{"azimuth", "90"}, {"elevation", "90"}});
  EXPECT_THAT(TargetComponent<LightSourceComponent>(distant),
              FieldsAre(LightSourceComponent::Type::Distant, 10, 20, _, _, _, _, _, _, _, _));

  SVGDocument point = RenderAnimated(
      "<feDiffuseLighting><fePointLight id='p' x='1' y='2' z='3'/></feDiffuseLighting>",
      {{"x", "9"}, {"y", "9"}, {"z", "9"}});
  EXPECT_THAT(TargetComponent<LightSourceComponent>(point),
              FieldsAre(LightSourceComponent::Type::Point, _, _, 1, 2, 3, _, _, _, _, _));

  SVGDocument spot = RenderAnimated(
      "<feDiffuseLighting><feSpotLight id='p' x='1' y='2' z='3' pointsAtX='4' pointsAtY='5' "
      "pointsAtZ='6' specularExponent='7' limitingConeAngle='8'/></feDiffuseLighting>",
      {{"x", "9"},
       {"y", "9"},
       {"z", "9"},
       {"pointsAtX", "9"},
       {"pointsAtY", "9"},
       {"pointsAtZ", "9"},
       {"specularExponent", "9"},
       {"limitingConeAngle", "9"}});
  EXPECT_THAT(
      TargetComponent<LightSourceComponent>(spot),
      FieldsAre(LightSourceComponent::Type::Spot, _, _, 1, 2, 3, 4, 5, 6, 7, Optional(8.0)));
}

}  // namespace
}  // namespace donner::svg
