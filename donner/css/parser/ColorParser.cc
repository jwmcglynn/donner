#include "donner/css/parser/ColorParser.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

#include "donner/base/MathUtils.h"
#include "donner/base/StringUtils.h"
#include "donner/css/parser/CssMathParser.h"
#include "donner/css/parser/details/ComponentValueParser.h"
#include "donner/css/parser/details/Tokenizer.h"

namespace donner::css::parser {

namespace {

std::span<const css::ComponentValue> trimWhitespace(
    std::span<const css::ComponentValue> components) {
  while (!components.empty() && components.front().isToken<Token::Whitespace>()) {
    components = components.subspan(1);
  }

  while (!components.empty() && components.back().isToken<Token::Whitespace>()) {
    components = components.subspan(0, components.size() - 1);
  }

  return components;
}

class FunctionParameterParser {
public:
  explicit FunctionParameterParser(const RcString& functionName,
                                   std::span<const css::ComponentValue> components)
      : functionName_(functionName), components_(components) {
    advance();
  }

  ParseResult<css::Token> next() {
    if (next_) {
      auto result = std::move(next_.value());
      next_.reset();
      advance();
      return result;
    } else {
      return ParseDiagnostic::Error(
          RcString("Unexpected EOF when parsing function '" + functionName_ + "'"), lastOffset_);
    }
  }

  template <typename TokenType>
  ParseResult<TokenType> nextAs() {
    auto result = next();
    if (result.hasError()) {
      return std::move(result.error());
    }

    const auto& resultToken = result.result();
    if (resultToken.is<TokenType>()) {
      return resultToken.get<TokenType>();
    } else {
      return ParseDiagnostic::Error(
          RcString("Unexpected token when parsing function '" + functionName_ + "'"),
          resultToken.offset());
    }
  }

  /// @return true if a comma was found and skipped.
  bool trySkipComma() {
    const bool foundComma =
        next_ && next_.value().hasResult() && next_.value().result().is<Token::Comma>();
    if (foundComma) {
      next_.reset();
      advance();
    }
    return foundComma;
  }

  std::optional<ParseDiagnostic> requireComma() {
    if (!trySkipComma()) {
      return ParseDiagnostic::Error(
          RcString("Missing comma when parsing function '" + functionName_ + "'"), lastOffset_);
    }

    return std::nullopt;
  }

  /// @return true if a slash was skipped.
  std::optional<ParseDiagnostic> requireSlash() {
    if (next_ && next_.value().hasResult()) {
      const auto& nextResult = next_.value().result();
      if (nextResult.is<Token::Delim>() && nextResult.get<Token::Delim>().value == '/') {
        next_.reset();
        advance();
        return std::nullopt;
      }
    }

    return ParseDiagnostic::Error(
        RcString("Missing delimiter for alpha when parsing function '" + functionName_ + "'"),
        lastOffset_);
  }

  std::optional<ParseDiagnostic> requireEOF() {
    if (!isEOF()) {
      return ParseDiagnostic::Error(
          RcString("Additional tokens when parsing function '" + functionName_ + "'"), lastOffset_);
    }

    return std::nullopt;
  }

  bool isEOF() const { return !next_; }

private:
  void advance() {
    while (!components_.empty()) {
      const css::ComponentValue& component(components_.front());
      if (component.is<Token>()) {
        const auto& token = component.get<Token>();
        lastOffset_ = token.offset();

        if (token.is<Token::Whitespace>()) {
          // Skip.
          components_ = components_.subspan(1);
        } else {
          next_ = std::move(token);
          components_ = components_.subspan(1);
          break;
        }

      } else if (IsMathFunction(component)) {
        lastOffset_ = component.sourceOffset();
        components_ = components_.subspan(1);
        const size_t tokenOffset = lastOffset_.offset.value_or(0);
        if (auto numOrPct = ParseMathNumberOrPercentage(component, false);
            numOrPct.hasResult() && numOrPct.result().isConstant()) {
          if (numOrPct.result().isPercentage) {
            next_ = Token(
                Token::Percentage(numOrPct.result().constantValue, RcString(), NumberType::Number),
                tokenOffset);
          } else {
            next_ = Token(
                Token::Number(numOrPct.result().constantValue, RcString(), NumberType::Number),
                tokenOffset);
          }
          break;
        }
        if (auto angle = ParseMathAngleRadians(component);
            angle.hasResult() && angle.result().isConstant()) {
          next_ = Token(Token::Dimension(angle.result().constantValue, RcString("rad"),
                                         std::nullopt, RcString(), NumberType::Number),
                        tokenOffset);
          break;
        }
        next_ = ParseDiagnostic::Error(
            RcString("Invalid math expression when parsing function '" + functionName_ + "'"),
            lastOffset_);
        break;
      } else {
        next_ = ParseDiagnostic::Error(
            RcString("Unexpected token when parsing function '" + functionName_ + "'"),
            component.sourceOffset());
        break;
      }
    }
  }

  RcString functionName_;
  std::span<const css::ComponentValue> components_;
  std::optional<ParseResult<css::Token>> next_;
  FileOffset lastOffset_ = FileOffset::Offset(0);
};

class ColorParserImpl {
public:
  ColorParserImpl(std::span<const css::ComponentValue> components)
      : components_(trimWhitespace(components)) {}

  ParseResult<Color> parseColor() {
    if (components_.empty()) {
      return ParseDiagnostic::Error("No color found", FileOffset::Offset(0));
    } else if (components_.size() != 1) {
      return ParseDiagnostic::Error("Expected a single color", components_.front().sourceOffset());
    }

    const auto& component = components_.front();

    if (component.is<Token>()) {
      auto token = std::move(component.get<Token>());
      if (token.is<Token::Hash>()) {
        return parseHash(token.get<Token::Hash>().name);
      } else if (token.is<Token::Ident>()) {
        auto ident = std::move(token.get<Token::Ident>());

        // Comparisons are case-insensitive, convert token to lowercase.
        const std::string name = StringUtils::ToLowerAscii(ident.value);

        // TODO: <system-color>
        if (auto color = Color::ByName(name)) {
          return color.value();
        } else {
          return ParseDiagnostic::Error(RcString("Invalid color '" + name + "'"), token.offset());
        }

      } else {
        return ParseDiagnostic::Error("Unexpected token when parsing color", token.offset());
      }
    } else if (component.is<css::Function>()) {
      const auto& f = component.get<css::Function>();
      const RcString& name = f.name;

      if (name.equalsLowercase("rgb") || name.equalsLowercase("rgba")) {
        return parseRgb(name, f.values);
      } else if (name.equalsLowercase("hsl") || name.equalsLowercase("hsla")) {
        return parseHsl(name, f.values);
      } else if (name.equalsLowercase("hwb")) {
        return parseHwb(name, f.values);
      } else if (name.equalsLowercase("lab")) {
        return parseLab(name, f.values);
      } else if (name.equalsLowercase("lch")) {
        return parseLch(name, f.values);
      } else if (name.equalsLowercase("color")) {
        return parseColorFunction(name, f.values);
      } else if (name.equalsLowercase("device-cmyk")) {
        return parseDeviceCmyk(name, f.values);
      } else {
        return ParseDiagnostic::Error(RcString("Unsupported color function '" + name + "'"),
                                      f.sourceOffset);
      }

    } else {
      return ParseDiagnostic::Error("Unexpected block when parsing color",
                                    component.sourceOffset());
    }
  }

  ParseResult<Color> parseHash(std::string_view value) {
    if (!std::all_of(value.begin(), value.end(),
                     [](unsigned char ch) { return std::isxdigit(ch); })) {
      return ParseDiagnostic::Error(RcString("'#" + std::string(value) + "' is not a hex number"),
                                    FileOffset::Offset(0));
    }

    if (value.size() == 3) {
      return Color(RGBA::RGB(fromHex(value[0]) * 17,  //
                             fromHex(value[1]) * 17,  //
                             fromHex(value[2]) * 17));
    } else if (value.size() == 4) {
      return Color(RGBA(fromHex(value[0]) * 17,  //
                        fromHex(value[1]) * 17,  //
                        fromHex(value[2]) * 17,  //
                        fromHex(value[3]) * 17));
    } else if (value.size() == 6) {
      return Color(RGBA::RGB(fromHex(value[0]) * 16 + fromHex(value[1]),  //
                             fromHex(value[2]) * 16 + fromHex(value[3]),  //
                             fromHex(value[4]) * 16 + fromHex(value[5])));
    } else if (value.size() == 8) {
      return Color(RGBA(fromHex(value[0]) * 16 + fromHex(value[1]),  //
                        fromHex(value[2]) * 16 + fromHex(value[3]),  //
                        fromHex(value[4]) * 16 + fromHex(value[5]),  //
                        fromHex(value[6]) * 16 + fromHex(value[7])));
    } else {
      return ParseDiagnostic::Error(RcString("'#" + std::string(value) + "' is not a color"),
                                    FileOffset::Offset(0));
    }
  }

  ParseResult<Color> parseRgb(const RcString& functionName,
                              std::span<const css::ComponentValue> components) {
    FunctionParameterParser rgbParams(functionName, components);

    auto firstTokenResult = rgbParams.next();
    if (firstTokenResult.hasError()) {
      return std::move(firstTokenResult.error());
    }

    auto firstToken = std::move(firstTokenResult.result());
    const bool requiresCommas = rgbParams.trySkipComma();
    if (!firstToken.is<Token::Number>() && !firstToken.is<Token::Percentage>()) {
      return unexpectedTokenError(functionName, firstToken);
    }

    // Parse the RGB components first.
    auto rgbResult =
        firstToken.is<Token::Number>()
            ? parseGreenBlueAs<Token::Number>(firstToken, rgbParams, requiresCommas)
            : parseGreenBlueAs<Token::Percentage>(firstToken, rgbParams, requiresCommas);
    if (rgbResult.hasError()) {
      return std::move(rgbResult.error());
    }

    const RGBA rgb = rgbResult.result();
    auto alphaResult = tryParseOptionalAlpha(rgbParams, requiresCommas);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    return Color(RGBA(rgb.r, rgb.g, rgb.b, alphaResult.result()));
  }

  template <typename TokenType>
  ParseResult<RGBA> parseGreenBlueAs(const Token& firstToken, FunctionParameterParser& rgbParams,
                                     bool requiresCommas) {
    const double red = firstToken.get<TokenType>().value;

    auto greenResult = rgbParams.nextAs<TokenType>();
    if (greenResult.hasError()) {
      return std::move(greenResult.error());
    }

    if (requiresCommas) {
      if (auto error = rgbParams.requireComma()) {
        return std::move(error.value());
      }
    }

    auto blueResult = rgbParams.nextAs<TokenType>();
    if (blueResult.hasError()) {
      return std::move(blueResult.error());
    }

    if constexpr (std::is_same_v<TokenType, Token::Number>) {
      return RGBA::RGB(numberToChannel(red), numberToChannel(greenResult.result().value),
                       numberToChannel(blueResult.result().value));
    } else {
      return RGBA::RGB(percentageToChannel(red), percentageToChannel(greenResult.result().value),
                       percentageToChannel(blueResult.result().value));
    }
  }

  // Returns the hue in degrees if set.
  // Based on https://www.w3.org/TR/2021/WD-css-color-4-20210601/#hue-syntax and
  // https://www.w3.org/TR/css-values-3/#angles
  ParseResult<double> parseHue(FunctionParameterParser& params) {
    auto angleResult = params.next();
    if (angleResult.hasError()) {
      return std::move(angleResult.error());
    }

    auto angleToken = std::move(angleResult.result());
    if (angleToken.is<Token::Number>()) {
      return angleToken.get<Token::Number>().value;
    } else if (angleToken.is<Token::Dimension>()) {
      // TODO: Factor this out into a DimensionUtils or Angle type.
      const auto& dimension = angleToken.get<Token::Dimension>();
      const RcString suffix = dimension.suffixString;

      if (suffix.equalsLowercase("deg")) {
        return dimension.value;
      } else if (suffix.equalsLowercase("grad")) {
        return dimension.value / 400.0 * 360.0;
      } else if (suffix.equalsLowercase("rad")) {
        return dimension.value * MathConstants<double>::kRadToDeg;
      } else if (suffix.equalsLowercase("turn")) {
        return dimension.value * 360.0;
      } else {
        return ParseDiagnostic::Error(
            RcString("Angle has unexpected dimension '" + dimension.suffixString + "'"),
            angleToken.offset());
      }
    }

    return ParseDiagnostic::Error("Unexpected token when parsing angle", angleToken.offset());
  }

  ParseResult<Color> parseHsl(const RcString& functionName,
                              std::span<const css::ComponentValue> components) {
    FunctionParameterParser hslParams(functionName, components);

    ParseResult<double> hueResult = parseHue(hslParams);
    if (hueResult.hasError()) {
      return std::move(hueResult.error());
    }

    const bool requiresCommas = hslParams.trySkipComma();

    // Parse the RGB components first.
    auto saturationResult = hslParams.nextAs<Token::Percentage>();
    if (saturationResult.hasError()) {
      return std::move(saturationResult.error());
    }

    if (requiresCommas) {
      if (auto error = hslParams.requireComma()) {
        return std::move(error.value());
      }
    }

    auto lightnessResult = hslParams.nextAs<Token::Percentage>();
    if (lightnessResult.hasError()) {
      return std::move(lightnessResult.error());
    }

    float hueDegrees = static_cast<float>(normalizeAngleDegrees(hueResult.result()));
    if (hueDegrees >= 360.0f) {
      hueDegrees = 0.0f;
    }
    HSLA hsl = HSLA::HSL(
        hueDegrees, static_cast<float>(clampUnitInterval(saturationResult.result().value / 100.0)),
        static_cast<float>(clampUnitInterval(lightnessResult.result().value / 100.0)));
    auto alphaResult = tryParseOptionalAlpha(hslParams, requiresCommas);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    hsl.a = alphaResult.result();

    return Color(hsl);
  }

  ParseResult<uint8_t> tryParseOptionalAlpha(FunctionParameterParser& params, bool requiresCommas) {
    if (params.isEOF()) {
      return 0xFF;
    }

    // Parse alpha, but first skip either a comma if commas are used, or a '/' if not.
    if (auto error = (requiresCommas ? params.requireComma() : params.requireSlash())) {
      return std::move(error.value());
    }

    auto alphaResult = parseAlpha(params);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    if (auto error = params.requireEOF()) {
      return std::move(error.value());
    }

    return alphaResult.result();
  }

  ParseResult<Color> parseHwb(const RcString& functionName,
                              std::span<const css::ComponentValue> components) {
    FunctionParameterParser hwbParams(functionName, components);

    ParseResult<double> hueResult = parseHue(hwbParams);
    if (hueResult.hasError()) {
      return std::move(hueResult.error());
    }

    const bool requiresCommas = hwbParams.trySkipComma();

    auto whitenessResult = hwbParams.nextAs<Token::Percentage>();
    if (whitenessResult.hasError()) {
      return std::move(whitenessResult.error());
    }

    if (requiresCommas) {
      if (auto error = hwbParams.requireComma()) {
        return std::move(error.value());
      }
    }

    auto blacknessResult = hwbParams.nextAs<Token::Percentage>();
    if (blacknessResult.hasError()) {
      return std::move(blacknessResult.error());
    }

    const RGBA rgb = hwbToRgb(normalizeAngleDegrees(hueResult.result()),
                              clampUnitInterval(whitenessResult.result().value / 100.0),
                              clampUnitInterval(blacknessResult.result().value / 100.0));
    auto alphaResult = tryParseOptionalAlpha(hwbParams, requiresCommas);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    return Color(RGBA(rgb.r, rgb.g, rgb.b, alphaResult.result()));
  }

  ParseResult<double> parseLabLightness(const RcString& functionName,
                                        FunctionParameterParser& params) {
    auto lightnessResult = params.next();
    if (lightnessResult.hasError()) {
      return std::move(lightnessResult.error());
    }
    if (lightnessResult.result().is<Token::Percentage>()) {
      return clampRange(lightnessResult.result().get<Token::Percentage>().value, 0.0, 100.0);
    }
    if (lightnessResult.result().is<Token::Number>()) {
      return clampRange(lightnessResult.result().get<Token::Number>().value, 0.0, 100.0);
    }
    return unexpectedTokenError(functionName, lightnessResult.result());
  }

  ParseResult<double> parseLabAxis(const RcString& functionName, FunctionParameterParser& params) {
    auto axisResult = params.next();
    if (axisResult.hasError()) {
      return std::move(axisResult.error());
    }
    if (axisResult.result().is<Token::Percentage>()) {
      return clampRange(axisResult.result().get<Token::Percentage>().value / 100.0 * 125.0, -125.0,
                        125.0);
    }
    if (axisResult.result().is<Token::Number>()) {
      return clampRange(axisResult.result().get<Token::Number>().value,
                        std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max());
    }
    return unexpectedTokenError(functionName, axisResult.result());
  }

  ParseResult<double> parseLchChroma(const RcString& functionName,
                                     FunctionParameterParser& params) {
    auto chromaResult = params.next();
    if (chromaResult.hasError()) {
      return std::move(chromaResult.error());
    }
    if (chromaResult.result().is<Token::Percentage>()) {
      return clampRange(chromaResult.result().get<Token::Percentage>().value / 100.0 * 150.0, 0.0,
                        150.0);
    }
    if (chromaResult.result().is<Token::Number>()) {
      return clampRange(chromaResult.result().get<Token::Number>().value, 0.0,
                        std::numeric_limits<double>::max());
    }
    return unexpectedTokenError(functionName, chromaResult.result());
  }

  ParseResult<double> parseOptionalSlashAlphaUnit(FunctionParameterParser& params) {
    double alpha = 1.0;
    if (!params.isEOF()) {
      if (auto error = params.requireSlash()) {
        return std::move(error.value());
      }
      auto alphaResult = parseAlpha(params);
      if (alphaResult.hasError()) {
        return std::move(alphaResult.error());
      }
      alpha = alphaResult.result() / 255.0;
    }
    if (auto error = params.requireEOF()) {
      return std::move(error.value());
    }
    return alpha;
  }

  ParseResult<Color> parseLab(const RcString& functionName,
                              std::span<const css::ComponentValue> components) {
    FunctionParameterParser labParams(functionName, components);

    auto lightnessResult = parseLabLightness(functionName, labParams);
    if (lightnessResult.hasError()) {
      return std::move(lightnessResult.error());
    }

    auto aResult = parseLabAxis(functionName, labParams);
    if (aResult.hasError()) {
      return std::move(aResult.error());
    }

    auto bResult = parseLabAxis(functionName, labParams);
    if (bResult.hasError()) {
      return std::move(bResult.error());
    }

    auto alphaResult = parseOptionalSlashAlphaUnit(labParams);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    return Color(labToSRGB(lightnessResult.result(), aResult.result(), bResult.result(),
                           alphaResult.result()));
  }

  ParseResult<Color> parseLch(const RcString& functionName,
                              std::span<const css::ComponentValue> components) {
    FunctionParameterParser lchParams(functionName, components);

    auto lightnessResult = parseLabLightness(functionName, lchParams);
    if (lightnessResult.hasError()) {
      return std::move(lightnessResult.error());
    }

    auto chromaResult = parseLchChroma(functionName, lchParams);
    if (chromaResult.hasError()) {
      return std::move(chromaResult.error());
    }

    auto hueResult = parseHue(lchParams);
    if (hueResult.hasError()) {
      return std::move(hueResult.error());
    }

    auto alphaResult = parseOptionalSlashAlphaUnit(lchParams);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    double a = 0.0;
    double b = 0.0;
    lchToLab(lightnessResult.result(), chromaResult.result(),
             normalizeAngleDegrees(hueResult.result()), a, b);
    return Color(labToSRGB(lightnessResult.result(), a, b, alphaResult.result()));
  }

  void lchToLab(double L, double C, double H_deg, double& a, double& b) {
    const double H_rad = H_deg * MathConstants<double>::kDegToRad;
    a = C * cos(H_rad);
    b = C * sin(H_rad);
  }

  ParseResult<Color> parseColorFunction(const RcString& functionName,
                                        std::span<const css::ComponentValue> components) {
    return ParseDiagnostic::Error("Not implemented", FileOffset::Offset(0));
  }

  ParseResult<Color> parseDeviceCmyk(const RcString& functionName,
                                     std::span<const css::ComponentValue> components) {
    return ParseDiagnostic::Error("Not implemented", FileOffset::Offset(0));
  }

  ParseResult<uint8_t> parseAlpha(FunctionParameterParser& params) {
    auto alphaResult = params.next();
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    auto alphaToken = std::move(alphaResult.result());
    if (alphaToken.is<Token::Number>()) {
      return numberToAlpha(alphaToken.get<Token::Number>().value);
    } else if (alphaToken.is<Token::Percentage>()) {
      return percentageToChannel(alphaToken.get<Token::Percentage>().value);
    } else {
      return ParseDiagnostic::Error("Unexpected alpha value", alphaToken.offset());
    }
  }

private:
  ParseDiagnostic unexpectedTokenError(const RcString& functionName, const Token& token) {
    return ParseDiagnostic::Error(
        RcString("Unexpected token when parsing function '" + functionName + "'"), token.offset());
  }

  /// Converts HWB (hue in [0, 360), white and black in [0, 1]) to sRGB, per
  /// https://www.w3.org/TR/css-color-4/#hwb-to-rgb.
  static RGBA hwbToRgb(double hue, double white, double black) {
    if (white + black >= 1.0) {
      const uint8_t gray = numberToChannel((white / (white + black)) * 255.0);
      return RGBA::RGB(gray, gray, gray);
    }

    auto pureHueChannel = [&](double n) {
      const double k = std::fmod(n + hue / 30.0, 12.0);
      return 0.5 - 0.5 * Max(-1.0, Min(k - 3.0, 9.0 - k, 1.0));
    };

    const double scale = 1.0 - white - black;
    const double r = pureHueChannel(0.0) * scale + white;
    const double g = pureHueChannel(8.0) * scale + white;
    const double b = pureHueChannel(4.0) * scale + white;
    return RGBA::RGB(numberToChannel(r * 255.0), numberToChannel(g * 255.0),
                     numberToChannel(b * 255.0));
  }

  static double clampRange(double value, double low, double high) {
    if (std::isnan(value)) {
      return std::clamp(0.0, low, high);
    }
    return std::clamp(value, low, high);
  }

  static double clampUnitInterval(double value) { return clampRange(value, 0.0, 1.0); }

  static double normalizeAngleDegrees(double angleDegrees) {
    // Beyond 2^53 turns, IEEE-754 double spacing exceeds 360deg; clamp out-of-range angles to a
    // multiple of 360deg per CSS Values 4 section 5.
    constexpr double kMaxPeriodicAngleDegrees = 360.0 * 9007199254740992.0;
    if (!std::isfinite(angleDegrees) || std::abs(angleDegrees) >= kMaxPeriodicAngleDegrees) {
      return 0.0;
    }

    double normalized = std::fmod(angleDegrees, 360.0);
    if (normalized < 0.0) {
      normalized += 360.0;
    }
    if (normalized >= 360.0 || normalized == 0.0) {
      return 0.0;
    }
    return normalized;
  }

  static uint8_t numberToChannel(double number) {
    return static_cast<uint8_t>(clampRange(Round(number), 0.0, 255.0));
  }

  static uint8_t percentageToChannel(double number) {
    // Convert 100 -> 255.
    return numberToChannel(number * 2.55);
  }

  static uint8_t numberToAlpha(double number) {
    // Like numberToChannel, except in the range of [0, 1].
    return static_cast<uint8_t>(clampRange(Round(number * 255.0), 0.0, 255.0));
  }

  static unsigned int fromHex(unsigned char ch) {
    assert(std::isxdigit(static_cast<unsigned char>(ch)));

    if (ch >= 'a' && ch <= 'f') {
      return 10 + ch - 'a';
    } else if (ch >= 'A' && ch <= 'F') {
      return 10 + ch - 'A';
    } else {
      return ch - '0';
    }
  }

  // Helper function to convert Lab to sRGB
  RGBA labToSRGB(double L, double a, double b, double alpha) {
    // Convert Lab to XYZ (D50)
    double X_D50, Y_D50, Z_D50;
    labToXYZ(L, a, b, X_D50, Y_D50, Z_D50);

    // Adapt XYZ from D50 to D65
    double X_D65, Y_D65, Z_D65;
    adaptD50toD65(X_D50, Y_D50, Z_D50, X_D65, Y_D65, Z_D65);

    // Convert XYZ (D65) to linear sRGB
    double r_lin, g_lin, b_lin;
    xyzToLinearRGB(X_D65, Y_D65, Z_D65, r_lin, g_lin, b_lin);

    // Convert linear sRGB to sRGB
    const uint8_t R = linearToSRGB(r_lin);
    const uint8_t G = linearToSRGB(g_lin);
    const uint8_t B = linearToSRGB(b_lin);

    return RGBA(R, G, B, static_cast<uint8_t>(alpha * 255.0));
  }

  // Convert Lab to XYZ
  void labToXYZ(double L, double a, double b, double& X, double& Y, double& Z) {
    // Normalize L*, a*, b*
    constexpr double kKappa = 24389.0 / 27.0;     // 29^3 / 3^3
    constexpr double kEpsilon = 216.0 / 24389.0;  // 6^3 / 29^3
    constexpr double kCbrtEpsilon = 6.0 / 29.0;

    const double fy = (L + 16.0) / 116.0;
    const double fx = fy + (a / 500.0);
    const double fz = fy - (b / 200.0);

    const double yr = L > (kKappa * kEpsilon) ? pow(fy, 3) : L / kKappa;

    // When both nonlinear branch outputs fit within IEEE-754 double range with headroom for the
    // D50->D65 and XYZ->sRGB matrix multiplications, evaluate directly with zero rescaling.
    constexpr double kMaxUnscaledCubicInput = 1e100;
    constexpr double kMinUnscaledLinearInput = -1e300;
    double xr = 0.0;
    double yrScaled = yr;
    double zr = 0.0;
    if (fx >= kMinUnscaledLinearInput && fx <= kMaxUnscaledCubicInput &&
        fz >= kMinUnscaledLinearInput && fz <= kMaxUnscaledCubicInput) {
      xr = fx > kCbrtEpsilon ? (fx * fx * fx) : (116.0 * fx - 16.0) / kKappa;
      zr = fz > kCbrtEpsilon ? (fz * fz * fz) : (116.0 * fz - 16.0) / kKappa;
    } else {
      // Downstream D50->D65 and XYZ->linear-sRGB stages are linear in (X, Y, Z) before clamping to
      // [0, 1]. Evaluate the nonlinear Lab branches in (mantissa, exponent) form and rescale
      // (xr, yr, zr) together by a shared power of two so their relative nonlinear contributions
      // are preserved without overflowing double.
      const auto evalBranchMantissaExp = [](double f) -> std::pair<double, int> {
        if (f > kCbrtEpsilon) {
          int exp = 0;
          const double mantissa = std::frexp(f, &exp);
          int cubedExp = 0;
          const double cubedMantissa = std::frexp(mantissa * mantissa * mantissa, &cubedExp);
          return {cubedMantissa, 3 * exp + cubedExp};
        }
        const double linear = (116.0 / kKappa) * f - (16.0 / kKappa);
        int exp = 0;
        const double mantissa = std::frexp(linear, &exp);
        return {mantissa, exp};
      };

      const auto [xMantissa, xExp] = evalBranchMantissaExp(fx);
      int yExp = 0;
      const double yMantissa = std::frexp(yr, &yExp);
      const auto [zMantissa, zExp] = evalBranchMantissaExp(fz);

      constexpr int kTargetMaxExponent = 900;
      const int maxExp = std::max({xExp, yExp, zExp});
      const int shift = std::max(0, maxExp - kTargetMaxExponent);
      xr = std::ldexp(xMantissa, xExp - shift);
      yrScaled = std::ldexp(yMantissa, yExp - shift);
      zr = std::ldexp(zMantissa, zExp - shift);
    }

    // Reference white D50
    constexpr double Xn = 0.96422;  // Xn, Yn, Zn for D50
    constexpr double Yn = 1.0;
    constexpr double Zn = 0.82521;

    X = xr * Xn;
    Y = yrScaled * Yn;
    Z = zr * Zn;
  }

  void adaptD50toD65(double X_D50, double Y_D50, double Z_D50, double& X_D65, double& Y_D65,
                     double& Z_D65) {
    // Bradford transformation matrix
    const double M[3][3] = {{0.9554734527042182, -0.0230985368742614, 0.0632593086610217},
                            {-0.0283697069632081, 1.0099954580058226, 0.0210413989669430},
                            {0.0123140016883199, -0.0205076964334771, 1.3303659908427779}};

    X_D65 = M[0][0] * X_D50 + M[0][1] * Y_D50 + M[0][2] * Z_D50;
    Y_D65 = M[1][0] * X_D50 + M[1][1] * Y_D50 + M[1][2] * Z_D50;
    Z_D65 = M[2][0] * X_D50 + M[2][1] * Y_D50 + M[2][2] * Z_D50;
  }

  // Convert XYZ to linear RGB
  void xyzToLinearRGB(double X, double Y, double Z, double& r, double& g, double& b) {
    // sRGB conversion matrix (D65)
    r = 3.2404542 * X - 1.5371385 * Y - 0.4985314 * Z;
    g = -0.9692660 * X + 1.8760108 * Y + 0.0415560 * Z;
    b = 0.0556434 * X - 0.2040259 * Y + 1.0572252 * Z;
  }

  // Convert linear RGB to sRGB
  uint8_t linearToSRGB(double value) {
    double v = value <= 0.0031308 ? 12.92 * value : 1.055 * pow(value, 1.0 / 2.4) - 0.055;

    // Ensure the value is within [0,1]
    v = Clamp(v, 0.0, 1.0);
    return static_cast<uint8_t>(Round(v * 255.0));
  }

  std::span<const css::ComponentValue> components_;
};

}  // namespace

ParseResult<Color> ColorParser::Parse(std::span<const css::ComponentValue> components) {
  ColorParserImpl parser(components);
  return parser.parseColor();
}

ParseResult<Color> ColorParser::ParseString(std::string_view str) {
  details::Tokenizer tokenizer(str);
  const std::vector<ComponentValue> componentValues =
      details::parseListOfComponentValues(tokenizer);
  ColorParserImpl parser(componentValues);
  return parser.parseColor();
}

}  // namespace donner::css::parser
