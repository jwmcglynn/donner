#include "donner/css/ColorSpace.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <string_view>
#include <vector>

using testing::DoubleNear;
using testing::Each;
using testing::ElementsAre;
using testing::Eq;
using testing::Optional;
using testing::ResultOf;

namespace donner::css {

namespace {

auto ComponentsNear(const ColorComponents& expected, double tolerance) {
  return ElementsAre(DoubleNear(expected[0], tolerance), DoubleNear(expected[1], tolerance),
                     DoubleNear(expected[2], tolerance));
}

}  // namespace

TEST(ColorSpace, PredefinedColorSpaceByName) {
  EXPECT_THAT(PredefinedColorSpaceByName("srgb"), Optional(ColorSpace::SRGB));
  EXPECT_THAT(PredefinedColorSpaceByName("srgb-linear"), Optional(ColorSpace::SRGBLinear));
  EXPECT_THAT(PredefinedColorSpaceByName("display-p3"), Optional(ColorSpace::DisplayP3));
  EXPECT_THAT(PredefinedColorSpaceByName("display-p3-linear"),
              Optional(ColorSpace::DisplayP3Linear));
  EXPECT_THAT(PredefinedColorSpaceByName("a98-rgb"), Optional(ColorSpace::A98RGB));
  EXPECT_THAT(PredefinedColorSpaceByName("prophoto-rgb"), Optional(ColorSpace::ProPhotoRGB));
  EXPECT_THAT(PredefinedColorSpaceByName("rec2020"), Optional(ColorSpace::Rec2020));
  EXPECT_THAT(PredefinedColorSpaceByName("xyz"), Optional(ColorSpace::XYZD65));
  EXPECT_THAT(PredefinedColorSpaceByName("xyz-d50"), Optional(ColorSpace::XYZD50));
  EXPECT_THAT(PredefinedColorSpaceByName("xyz-d65"), Optional(ColorSpace::XYZD65));
  EXPECT_THAT(PredefinedColorSpaceByName("Display-P3"), Optional(ColorSpace::DisplayP3));

  EXPECT_THAT(PredefinedColorSpaceByName(""), Eq(std::nullopt));
  EXPECT_THAT(PredefinedColorSpaceByName("lab"), Eq(std::nullopt));
  EXPECT_THAT(PredefinedColorSpaceByName("srgb "), Eq(std::nullopt));
}

// CSS Color 4 publishes #7654CD in each of these spaces.
TEST(ColorSpace, PublishedEquivalentsOfOneColorConvertToTheSameXyz) {
  const auto isExpected = ComponentsNear({0.216595, 0.1459994, 0.594365}, 1e-5);
  EXPECT_THAT(ColorToXyzD65(ColorSpace::SRGB, {0.4627451, 0.3294118, 0.8039216}), isExpected);
  EXPECT_THAT(ColorToXyzD65(ColorSpace::Lab, {44.35772, 36.0479, -58.9859}), isExpected);
  EXPECT_THAT(ColorToXyzD65(ColorSpace::Oklab, {0.5443237, 0.0681665, -0.1656703}), isExpected);
  EXPECT_THAT(ColorToXyzD65(ColorSpace::XYZD50, {0.2004941, 0.140872, 0.4470838}), isExpected);
  EXPECT_THAT(ColorToXyzD65(ColorSpace::XYZD65, {0.216595, 0.1459994, 0.594365}), isExpected);
}

// Values from web-platform-tests svg/painting/reftests/paint-fill-*.svg, all equal to #339377.
TEST(ColorSpace, WebPlatformTestsEquivalentsConvertToTheSameOklab) {
  const auto isExpected = ComponentsNear({0.6, -0.09848081, 0.01736487}, 2e-5);
  const auto toOklab = [](ColorSpace space, const ColorComponents& components) {
    return XyzD65ToOklab(ColorToXyzD65(space, components));
  };
  EXPECT_THAT(toOklab(ColorSpace::SRGB, {0.198349, 0.577612, 0.46663}), isExpected);
  EXPECT_THAT(toOklab(ColorSpace::SRGBLinear, {0.0325927, 0.293038, 0.1844439}), isExpected);
  EXPECT_THAT(toOklab(ColorSpace::DisplayP3, {0.3110533, 0.5697676, 0.4727867}), isExpected);
  EXPECT_THAT(toOklab(ColorSpace::A98RGB, {0.3616266, 0.5722774, 0.4687185}), isExpected);
  EXPECT_THAT(toOklab(ColorSpace::ProPhotoRGB, {0.3353498, 0.4775274, 0.4028578}), isExpected);
  EXPECT_THAT(toOklab(ColorSpace::Rec2020, {0.4203502, 0.5829114, 0.5022449}), isExpected);
  EXPECT_THAT(toOklab(ColorSpace::XYZD50, {0.1534665, 0.2285077, 0.1606136}), isExpected);
  EXPECT_THAT(toOklab(ColorSpace::XYZD65, {0.1515153, 0.2298175, 0.2108785}), isExpected);
  EXPECT_THAT(toOklab(ColorSpace::Oklab, {0.60000008, -0.09848081, 0.01736487}), isExpected);
}

// CSS Color 4: color(display-p3 0.591 0.123 0.264) is color(display-p3-linear 0.3081 0.014 0.0567).
TEST(ColorSpace, DisplayP3LinearIsDecodedDisplayP3) {
  const ColorComponents encoded = ColorToXyzD65(ColorSpace::DisplayP3, {0.591, 0.123, 0.264});
  EXPECT_THAT(ColorToXyzD65(ColorSpace::DisplayP3Linear, {0.3081, 0.014, 0.0567}),
              ComponentsNear(encoded, 1e-4));
}

TEST(ColorSpace, WhiteOfEverySpaceIsD65White) {
  const auto isWhite = ComponentsNear({0.9504559, 1.0, 1.0890578}, 1e-6);
  for (ColorSpace space : {ColorSpace::SRGB, ColorSpace::SRGBLinear, ColorSpace::DisplayP3,
                           ColorSpace::DisplayP3Linear, ColorSpace::A98RGB, ColorSpace::ProPhotoRGB,
                           ColorSpace::Rec2020}) {
    SCOPED_TRACE(static_cast<int>(space));
    EXPECT_THAT(ColorToXyzD65(space, {1.0, 1.0, 1.0}), isWhite);
    EXPECT_THAT(ColorToSRGB(space, {1.0, 1.0, 1.0}, 255), Eq(RGBA(255, 255, 255, 255)));
    EXPECT_THAT(ColorToSRGB(space, {0.0, 0.0, 0.0}, 255), Eq(RGBA(0, 0, 0, 255)));
  }
  EXPECT_THAT(ColorToXyzD65(ColorSpace::XYZD50, {0.9642957, 1.0, 0.8251046}), isWhite);
  EXPECT_THAT(ColorToXyzD65(ColorSpace::Lab, {100.0, 0.0, 0.0}), isWhite);
  EXPECT_THAT(ColorToXyzD65(ColorSpace::Oklab, {1.0, 0.0, 0.0}), isWhite);
}

// Transfer functions reflect negative values instead of clamping them.
TEST(ColorSpace, OutOfRangeValuesAreNotClamped) {
  for (ColorSpace space : {ColorSpace::SRGB, ColorSpace::DisplayP3, ColorSpace::A98RGB,
                           ColorSpace::ProPhotoRGB, ColorSpace::Rec2020}) {
    SCOPED_TRACE(static_cast<int>(space));
    const ColorComponents positive = ColorToXyzD65(space, {1.5, 0.75, 0.01});
    EXPECT_THAT(ColorToXyzD65(space, {-1.5, -0.75, -0.01}),
                ComponentsNear({-positive[0], -positive[1], -positive[2]}, 1e-12));
  }
}

TEST(ColorSpace, EverySRGBGraySurvivesConversion) {
  for (int gray = 0; gray <= 255; ++gray) {
    SCOPED_TRACE(gray);
    const double value = gray / 255.0;
    const auto channel = static_cast<uint8_t>(gray);
    EXPECT_THAT(ColorToSRGB(ColorSpace::SRGB, {value, value, value}, 7),
                Eq(RGBA(channel, channel, channel, 7)));
  }
}

TEST(ColorSpace, HalfwayChannelsRoundTowardsPositiveInfinity) {
  EXPECT_THAT(ColorToSRGB(ColorSpace::SRGB, {0.5, 0.5, 0.5}, 255), Eq(RGBA(128, 128, 128, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::DisplayP3, {0.5, 0.5, 0.5}, 255),
              Eq(RGBA(128, 128, 128, 255)));
}

TEST(ColorSpace, InGamutColorsAreNotMapped) {
  EXPECT_THAT(ColorToSRGB(ColorSpace::SRGB, {0.4627451, 0.3294118, 0.8039216}, 255),
              Eq(RGBA(0x76, 0x54, 0xCD, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::SRGB, {1.0, 0.0, 0.0}, 255), Eq(RGBA(255, 0, 0, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::SRGB, {0.0, 1.0, 1.0}, 255), Eq(RGBA(0, 255, 255, 255)));
}

// Within one just noticeable difference of the gamut, the clipped color is the result.
TEST(ColorSpace, SlightlyOutOfGamutColorsAreClipped) {
  // CSS Color 4 names these as the OkLCh forms of sRGB blue and yellow.
  const auto oklch = [](double lightness, double chroma, double degrees) {
    const double radians = degrees * std::acos(-1.0) / 180.0;
    return ColorToSRGB(ColorSpace::Oklab,
                       {lightness, chroma * std::cos(radians), chroma * std::sin(radians)}, 255);
  };
  EXPECT_THAT(oklch(0.452, 0.313, 264.1), Eq(RGBA(1, 0, 255, 255)));
  EXPECT_THAT(oklch(0.968, 0.211, 109.8), Eq(RGBA(255, 255, 1, 255)));
}

// Per-channel clipping would return (0, 255, 0), (255, 0, 0) and (255, 0, 118).
TEST(ColorSpace, OutOfGamutColorsReduceChroma) {
  EXPECT_THAT(ColorToSRGB(ColorSpace::DisplayP3, {0.0, 1.0, 0.0}, 255), Eq(RGBA(0, 251, 41, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::Rec2020, {1.0, 0.0, 0.0}, 255), Eq(RGBA(255, 73, 79, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::Oklab, {0.6, 0.4, 0.0}, 255), Eq(RGBA(237, 0, 122, 255)));
}

TEST(ColorSpace, GamutMappingKeepsLightnessAndHue) {
  for (int degrees = 0; degrees < 360; degrees += 15) {
    SCOPED_TRACE(degrees);
    const double radians = degrees * std::acos(-1.0) / 180.0;
    const RGBA mapped = ColorToSRGB(ColorSpace::Oklab,
                                    {0.6, 0.4 * std::cos(radians), 0.4 * std::sin(radians)}, 255);
    const ColorComponents oklab = XyzD65ToOklab(
        ColorToXyzD65(ColorSpace::SRGB, {mapped.r / 255.0, mapped.g / 255.0, mapped.b / 255.0}));
    // The mapped color is within one just noticeable difference, 0.02, of the constant lightness
    // and hue line. 8-bit rounding adds up to 0.003.
    EXPECT_THAT(oklab[0], DoubleNear(0.6, 0.023));
    EXPECT_THAT(oklab[1] * std::sin(radians) - oklab[2] * std::cos(radians),
                DoubleNear(0.0, 0.023));
  }
}

TEST(ColorSpace, LightnessOutOfRangeIsWhiteOrBlack) {
  EXPECT_THAT(ColorToSRGB(ColorSpace::Oklab, {1.0, 0.2, 0.2}, 128), Eq(RGBA(255, 255, 255, 128)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::Oklab, {0.0, 0.2, 0.2}, 128), Eq(RGBA(0, 0, 0, 128)));
  // Chromas for which a round trip through XYZ loses the exact lightness.
  EXPECT_THAT(ColorToSRGB(ColorSpace::Oklab, {1.0, 55.0, 95.0}, 255), Eq(RGBA(255, 255, 255, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::Oklab, {0.0, 55.0, 95.0}, 255), Eq(RGBA(0, 0, 0, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::Lab, {100.0, -98.5, -17.4}, 255),
              Eq(RGBA(255, 255, 255, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::Lab, {0.0, 100.0, -100.0}, 255), Eq(RGBA(0, 0, 0, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::SRGB, {2.0, 2.0, 2.0}, 255), Eq(RGBA(255, 255, 255, 255)));
  EXPECT_THAT(ColorToSRGB(ColorSpace::SRGB, {-1.0, -1.0, -1.0}, 255), Eq(RGBA(0, 0, 0, 255)));
}

TEST(ColorSpace, ExtremeValuesStayFinite) {
  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
  constexpr double kMax = std::numeric_limits<double>::max();
  const auto isFinite = Each(ResultOf([](double value) { return std::isfinite(value); }, true));

  const std::vector<double> extremes = {kInfinity, -kInfinity, kNan, kMax, -kMax, 0.5};
  for (int space = 0; space <= static_cast<int>(ColorSpace::Oklab); ++space) {
    for (double first : extremes) {
      for (double second : extremes) {
        for (double third : extremes) {
          SCOPED_TRACE(testing::Message()
                       << space << ": " << first << " " << second << " " << third);
          const ColorComponents xyz =
              ColorToXyzD65(static_cast<ColorSpace>(space), {first, second, third});
          EXPECT_THAT(xyz, isFinite);
          EXPECT_THAT(XyzD65ToOklab(xyz), isFinite);
          EXPECT_THAT(ColorToSRGB(static_cast<ColorSpace>(space), {first, second, third}, 9).a,
                      Eq(9));
        }
      }
    }
  }
  EXPECT_THAT(ColorToSRGB(ColorSpace::SRGB, {kNan, kNan, kNan}, 255), Eq(RGBA(0, 0, 0, 255)));
}

}  // namespace donner::css
