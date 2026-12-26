#include "donner/css/ColorSpace.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "donner/base/StringUtils.h"
#include "donner/base/Utils.h"

namespace donner::css {

namespace {

using Matrix3 = std::array<std::array<double, 3>, 3>;

// The matrices and transfer functions are those of the CSS Color 4 sample code,
// https://www.w3.org/TR/css-color-4/#color-conversion-code.

constexpr Matrix3 kXyzD65FromLinearSRGB = {{
    {506752.0 / 1228815.0, 87881.0 / 245763.0, 12673.0 / 70218.0},
    {87098.0 / 409605.0, 175762.0 / 245763.0, 12673.0 / 175545.0},
    {7918.0 / 409605.0, 87881.0 / 737289.0, 1001167.0 / 1053270.0},
}};

constexpr Matrix3 kLinearSRGBFromXyzD65 = {{
    {12831.0 / 3959.0, -329.0 / 214.0, -1974.0 / 3959.0},
    {-851781.0 / 878810.0, 1648619.0 / 878810.0, 36519.0 / 878810.0},
    {705.0 / 12673.0, -2585.0 / 12673.0, 705.0 / 667.0},
}};

constexpr Matrix3 kXyzD65FromLinearDisplayP3 = {{
    {608311.0 / 1250200.0, 189793.0 / 714400.0, 198249.0 / 1000160.0},
    {35783.0 / 156275.0, 247089.0 / 357200.0, 198249.0 / 2500400.0},
    {0.0, 32229.0 / 714400.0, 5220557.0 / 5000800.0},
}};

constexpr Matrix3 kXyzD65FromLinearA98RGB = {{
    {573536.0 / 994567.0, 263643.0 / 1420810.0, 187206.0 / 994567.0},
    {591459.0 / 1989134.0, 6239551.0 / 9945670.0, 374412.0 / 4972835.0},
    {53769.0 / 1989134.0, 351524.0 / 4972835.0, 4929758.0 / 4972835.0},
}};

constexpr Matrix3 kXyzD50FromLinearProPhotoRGB = {{
    {0.79776664490064230, 0.13518129740053308, 0.03134773412839220},
    {0.28807482881940130, 0.71183523424187300, 0.00008993693872564},
    {0.0, 0.0, 0.82510460251046020},
}};

constexpr Matrix3 kXyzD65FromLinearRec2020 = {{
    {63426534.0 / 99577255.0, 20160776.0 / 139408157.0, 47086771.0 / 278816314.0},
    {26158966.0 / 99577255.0, 472592308.0 / 697040785.0, 8267143.0 / 139408157.0},
    {0.0, 19567812.0 / 697040785.0, 295819943.0 / 278816314.0},
}};

/// Bradford chromatic adaptation.
constexpr Matrix3 kXyzD65FromXyzD50 = {{
    {0.955473421488075, -0.02309845494876471, 0.06325924320057072},
    {-0.0283697093338637, 1.0099953980813041, 0.021041441191917323},
    {0.012314014864481998, -0.020507649298898964, 1.330365926242124},
}};

constexpr Matrix3 kLmsFromXyzD65 = {{
    {0.8190224379967030, 0.3619062600528904, -0.1288737815209879},
    {0.0329836539323885, 0.9292868615863434, 0.0361446663506424},
    {0.0481771893596242, 0.2642395317527308, 0.6335478284694309},
}};

constexpr Matrix3 kOklabFromCubeRootLms = {{
    {0.2104542683093140, 0.7936177747023054, -0.0040720430116193},
    {1.9779985324311684, -2.4285922420485799, 0.4505937096174110},
    {0.0259040424655478, 0.7827717124575296, -0.8086757549230774},
}};

constexpr Matrix3 kXyzD65FromLms = {{
    {1.2268798758459243, -0.5578149944602171, 0.2813910456659647},
    {-0.0405757452148008, 1.1122868032803170, -0.0717110580655164},
    {-0.0763729366746601, -0.4214933324022432, 1.5869240198367816},
}};

constexpr Matrix3 kCubeRootLmsFromOklab = {{
    {1.0, 0.3963377773761749, 0.2158037573099136},
    {1.0, -0.1055613458156586, -0.0638541728258133},
    {1.0, -0.0894841775298119, -1.2914855480194092},
}};

ColorComponents Multiply(const Matrix3& matrix, const ColorComponents& value) {
  ColorComponents result;
  for (size_t row = 0; row < 3; ++row) {
    result[row] = matrix[row][0] * value[0] + matrix[row][1] * value[1] + matrix[row][2] * value[2];
  }
  return result;
}

template <typename Fn>
ColorComponents Map(const ColorComponents& value, const Fn& fn) {
  return {fn(value[0]), fn(value[1]), fn(value[2])};
}

/// The transfer functions extend to negative values by reflection.
double SignedPow(double value, double exponent) {
  return std::copysign(std::pow(std::abs(value), exponent), value);
}

double DecodeSRGB(double value) {
  if (std::abs(value) <= 0.04045) {
    return value / 12.92;
  }
  return std::copysign(std::pow((std::abs(value) + 0.055) / 1.055, 2.4), value);
}

/// @param value Linear channel in [0, 1].
double EncodeSRGB(double value) {
  return value > 0.0031308 ? 1.055 * std::pow(value, 1.0 / 2.4) - 0.055 : 12.92 * value;
}

double DecodeProPhotoRGB(double value) {
  return std::abs(value) <= 16.0 / 512.0 ? value / 16.0 : SignedPow(value, 1.8);
}

ColorComponents LabToXyzD50(const ColorComponents& lab) {
  constexpr double kKappa = 24389.0 / 27.0;     // 29^3 / 3^3
  constexpr double kEpsilon = 216.0 / 24389.0;  // 6^3 / 29^3
  constexpr double kWhiteX = 0.3457 / 0.3585;
  constexpr double kWhiteZ = (1.0 - 0.3457 - 0.3585) / 0.3585;

  const auto decode = [](double f) {
    const double cube = f * f * f;
    return cube > kEpsilon ? cube : (116.0 * f - 16.0) / kKappa;
  };

  const double fy = (lab[0] + 16.0) / 116.0;
  return {decode(fy + lab[1] / 500.0) * kWhiteX, decode(fy), decode(fy - lab[2] / 200.0) * kWhiteZ};
}

ColorComponents OklabToXyzD65(const ColorComponents& oklab) {
  return Multiply(kXyzD65FromLms, Map(Multiply(kCubeRootLmsFromOklab, oklab),
                                      [](double value) { return value * value * value; }));
}

/// @param space One of the RGB color spaces.
ColorComponents RgbToXyzD65(ColorSpace space, const ColorComponents& rgb) {
  switch (space) {
    case ColorSpace::SRGB: return Multiply(kXyzD65FromLinearSRGB, Map(rgb, DecodeSRGB));
    case ColorSpace::SRGBLinear: return Multiply(kXyzD65FromLinearSRGB, rgb);
    case ColorSpace::DisplayP3: return Multiply(kXyzD65FromLinearDisplayP3, Map(rgb, DecodeSRGB));
    case ColorSpace::DisplayP3Linear: return Multiply(kXyzD65FromLinearDisplayP3, rgb);
    case ColorSpace::A98RGB:
      return Multiply(kXyzD65FromLinearA98RGB,
                      Map(rgb, [](double channel) { return SignedPow(channel, 563.0 / 256.0); }));
    case ColorSpace::ProPhotoRGB:
      return Multiply(kXyzD65FromXyzD50,
                      Multiply(kXyzD50FromLinearProPhotoRGB, Map(rgb, DecodeProPhotoRGB)));
    case ColorSpace::Rec2020:
      return Multiply(kXyzD65FromLinearRec2020,
                      Map(rgb, [](double channel) { return SignedPow(channel, 2.4); }));
    default: UTILS_UNREACHABLE();
  }
}

double SanitizeComponent(double value) {
  return std::isnan(value) ? 0.0 : std::clamp(value, -kMaxColorComponent, kMaxColorComponent);
}

bool IsInUnitGamut(const ColorComponents& rgb) {
  return std::all_of(rgb.begin(), rgb.end(),
                     [](double value) { return value >= 0.0 && value <= 1.0; });
}

ColorComponents ClipToUnitGamut(const ColorComponents& rgb) {
  return Map(rgb, [](double value) { return std::clamp(value, 0.0, 1.0); });
}

double DeltaEOK(const ColorComponents& a, const ColorComponents& b) {
  return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

/// Maps a color into the sRGB gamut and returns linear sRGB in [0, 1], per
/// https://www.w3.org/TR/css-color-4/#css-gamut-mapping.
ColorComponents GamutMapToLinearSRGB(const ColorComponents& xyzD65) {
  constexpr double kJustNoticeableDifference = 0.02;
  constexpr double kEpsilon = 0.0001;

  const ColorComponents origin = XyzD65ToOklab(xyzD65);
  if (origin[0] >= 1.0) {
    return {1.0, 1.0, 1.0};
  }
  if (origin[0] <= 0.0) {
    return {0.0, 0.0, 0.0};
  }

  const ColorComponents linear = Multiply(kLinearSRGBFromXyzD65, xyzD65);
  if (IsInUnitGamut(linear)) {
    return linear;
  }

  const auto clippedDifference = [](const ColorComponents& clipped, const ColorComponents& oklab) {
    return DeltaEOK(XyzD65ToOklab(Multiply(kXyzD65FromLinearSRGB, clipped)), oklab);
  };

  ColorComponents clipped = ClipToUnitGamut(linear);
  if (clippedDifference(clipped, origin) < kJustNoticeableDifference) {
    return clipped;
  }

  const double originChroma = std::hypot(origin[1], origin[2]);
  double minChroma = 0.0;
  // The most colorful sRGB color has a chroma below 0.33, so the result is always below 1. Starting
  // there bounds the number of steps for any input.
  double maxChroma = std::min(originChroma, 1.0);
  bool minInGamut = true;
  while (maxChroma - minChroma > kEpsilon) {
    const double chroma = (minChroma + maxChroma) / 2.0;
    const double scale = chroma / originChroma;
    const ColorComponents current = {origin[0], origin[1] * scale, origin[2] * scale};
    const ColorComponents currentLinear = Multiply(kLinearSRGBFromXyzD65, OklabToXyzD65(current));
    if (minInGamut && IsInUnitGamut(currentLinear)) {
      minChroma = chroma;
      continue;
    }

    clipped = ClipToUnitGamut(currentLinear);
    const double difference = clippedDifference(clipped, current);
    if (difference >= kJustNoticeableDifference) {
      maxChroma = chroma;
    } else if (kJustNoticeableDifference - difference < kEpsilon) {
      return clipped;
    } else {
      minInGamut = false;
      minChroma = chroma;
    }
  }
  return clipped;
}

}  // namespace

std::optional<ColorSpace> PredefinedColorSpaceByName(std::string_view name) {
  static constexpr std::array<std::pair<std::string_view, ColorSpace>, 10> kColorSpaces = {{
      {"srgb", ColorSpace::SRGB},
      {"srgb-linear", ColorSpace::SRGBLinear},
      {"display-p3", ColorSpace::DisplayP3},
      {"display-p3-linear", ColorSpace::DisplayP3Linear},
      {"a98-rgb", ColorSpace::A98RGB},
      {"prophoto-rgb", ColorSpace::ProPhotoRGB},
      {"rec2020", ColorSpace::Rec2020},
      {"xyz", ColorSpace::XYZD65},
      {"xyz-d50", ColorSpace::XYZD50},
      {"xyz-d65", ColorSpace::XYZD65},
  }};
  for (const auto& [spaceName, space] : kColorSpaces) {
    if (StringUtils::EqualsLowercase(name, spaceName)) {
      return space;
    }
  }
  return std::nullopt;
}

ColorComponents ColorToXyzD65(ColorSpace space, const ColorComponents& components) {
  const ColorComponents value = Map(components, SanitizeComponent);
  switch (space) {
    case ColorSpace::XYZD50: return Multiply(kXyzD65FromXyzD50, value);
    case ColorSpace::XYZD65: return value;
    case ColorSpace::Lab: return Multiply(kXyzD65FromXyzD50, LabToXyzD50(value));
    case ColorSpace::Oklab: return OklabToXyzD65(value);
    default: return RgbToXyzD65(space, value);
  }
}

ColorComponents XyzD65ToOklab(const ColorComponents& xyz) {
  return Multiply(kOklabFromCubeRootLms, Map(Multiply(kLmsFromXyzD65, xyz),
                                             [](double value) { return std::cbrt(value); }));
}

RGBA ColorToSRGB(ColorSpace space, const ColorComponents& components, uint8_t alpha) {
  // Lab and Oklab colors with a lightness of 0% are black and those with 100% are white, whatever
  // their hue and chroma are. Gamut mapping alone does not do it for Lab, whose lightness differs
  // from the Oklab lightness: https://www.w3.org/TR/css-color-4/#specifying-lab-lch.
  if (space == ColorSpace::Lab || space == ColorSpace::Oklab) {
    const double whiteLightness = space == ColorSpace::Lab ? 100.0 : 1.0;
    if (components[0] >= whiteLightness) {
      return RGBA(255, 255, 255, alpha);
    }
    if (!(components[0] > 0.0)) {
      return RGBA(0, 0, 0, alpha);
    }
  }

  const ColorComponents linear = GamutMapToLinearSRGB(ColorToXyzD65(space, components));
  const auto channel = [](double value) { return RoundToChannel(EncodeSRGB(value) * 255.0); };
  return RGBA(channel(linear[0]), channel(linear[1]), channel(linear[2]), alpha);
}

}  // namespace donner::css
