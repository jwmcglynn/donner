#include "donner/css/parser/ColorParser.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>
#include <utility>

#include "donner/base/MathUtils.h"
#include "donner/base/StringUtils.h"
#include "donner/css/ColorSpace.h"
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

  /// @return true if the `none` keyword, a missing component, was found and skipped.
  bool trySkipNone() {
    const bool foundNone = next_ && next_.value().hasResult() &&
                           next_.value().result().is<Token::Ident>() &&
                           next_.value().result().get<Token::Ident>().value.equalsLowercase("none");
    if (foundNone) {
      next_.reset();
      advance();
    }
    return foundNone;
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

/// The color space of a Lab-like function and the numbers that 100% stands for.
struct LabRanges {
  ColorSpace space;
  double lightness;  ///< 100% lightness, also the largest valid lightness.
  double axis;       ///< 100% of a, b or chroma.
};

/// A Lab-like color function.
struct LabFunction {
  std::string_view name;  ///< Lowercase function name, a string literal.
  bool isPolar;           ///< True if the function takes chroma and hue instead of a and b.
  LabRanges ranges;
};

constexpr std::array<LabFunction, 4> kLabFunctions = {{
    {"lab", false, {ColorSpace::Lab, 100.0, 125.0}},
    {"lch", true, {ColorSpace::Lab, 100.0, 150.0}},
    {"oklab", false, {ColorSpace::Oklab, 1.0, 0.4}},
    {"oklch", true, {ColorSpace::Oklab, 1.0, 0.4}},
}};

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
      return parseFunction(component.get<css::Function>());
    } else {
      return ParseDiagnostic::Error("Unexpected block when parsing color",
                                    component.sourceOffset());
    }
  }

  ParseResult<Color> parseFunction(const css::Function& f) {
    const RcString& name = f.name;

    if (name.equalsLowercase("rgb") || name.equalsLowercase("rgba")) {
      return parseRgb(name, f.values);
    } else if (name.equalsLowercase("hsl") || name.equalsLowercase("hsla")) {
      return parseHsl(name, f.values);
    } else if (name.equalsLowercase("hwb")) {
      return parseHwb(name, f.values);
    } else if (name.equalsLowercase("color")) {
      return parseColorFunction(name, f.values);
    } else if (name.equalsLowercase("device-cmyk")) {
      return parseDeviceCmyk(name, f.values);
    }

    for (const LabFunction& function : kLabFunctions) {
      if (name.equalsLowercase(function.name)) {
        return function.isPolar ? parseLch(name, f.values, function.ranges)
                                : parseLab(name, f.values, function.ranges);
      }
    }

    return ParseDiagnostic::Error(RcString("Unsupported color function '" + name + "'"),
                                  f.sourceOffset);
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

    // A comma after the first component selects the legacy syntax.
    const bool redIsNone = rgbParams.trySkipNone();
    std::optional<Token> firstToken;
    if (!redIsNone) {
      auto firstTokenResult = rgbParams.next();
      if (firstTokenResult.hasError()) {
        return std::move(firstTokenResult.error());
      }
      firstToken = std::move(firstTokenResult.result());
      if (!firstToken->is<Token::Number>() && !firstToken->is<Token::Percentage>()) {
        return unexpectedTokenError(functionName, *firstToken);
      }
    }

    const bool isLegacy = rgbParams.trySkipComma();
    if (isLegacy && redIsNone) {
      return noneInLegacySyntaxError(functionName);
    }

    auto rgbResult = !isLegacy ? parseModernGreenBlue(functionName, firstToken, rgbParams)
                     : firstToken->is<Token::Number>()
                         ? parseLegacyGreenBlueAs<Token::Number>(*firstToken, rgbParams)
                         : parseLegacyGreenBlueAs<Token::Percentage>(*firstToken, rgbParams);
    if (rgbResult.hasError()) {
      return std::move(rgbResult.error());
    }

    const RGBA rgb = rgbResult.result();
    auto alphaResult = tryParseOptionalAlpha(rgbParams, isLegacy);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    return Color(RGBA(rgb.r, rgb.g, rgb.b, alphaResult.result()));
  }

  /// Parses the remaining channels of the legacy syntax, which must all have the type of the first.
  template <typename TokenType>
  ParseResult<RGBA> parseLegacyGreenBlueAs(const Token& firstToken,
                                           FunctionParameterParser& rgbParams) {
    auto greenResult = rgbParams.nextAs<TokenType>();
    if (greenResult.hasError()) {
      return std::move(greenResult.error());
    }

    if (auto error = rgbParams.requireComma()) {
      return std::move(error.value());
    }

    auto blueResult = rgbParams.nextAs<TokenType>();
    if (blueResult.hasError()) {
      return std::move(blueResult.error());
    }

    const auto channel = [](const TokenType& token) {
      return std::is_same_v<TokenType, Token::Number> ? RoundToChannel(token.value)
                                                      : percentageToChannel(token.value);
    };
    return RGBA::RGB(channel(firstToken.get<TokenType>()), channel(greenResult.result()),
                     channel(blueResult.result()));
  }

  /// Parses the remaining channels of the modern syntax. An empty \p firstToken is `none`.
  ParseResult<RGBA> parseModernGreenBlue(const RcString& functionName,
                                         const std::optional<Token>& firstToken,
                                         FunctionParameterParser& rgbParams) {
    uint8_t red = 0;
    if (firstToken) {
      red = firstToken->is<Token::Number>()
                ? RoundToChannel(firstToken->get<Token::Number>().value)
                : percentageToChannel(firstToken->get<Token::Percentage>().value);
    }

    auto greenResult = parseModernComponent(functionName, rgbParams, 255.0);
    if (greenResult.hasError()) {
      return std::move(greenResult.error());
    }

    auto blueResult = parseModernComponent(functionName, rgbParams, 255.0);
    if (blueResult.hasError()) {
      return std::move(blueResult.error());
    }

    return RGBA::RGB(red, RoundToChannel(greenResult.result()),
                     RoundToChannel(blueResult.result()));
  }

  /**
   * Parses one component of the modern syntax: a number, a percentage or `none`, which is zero when
   * it is drawn.
   *
   * @param functionName Name of the color function, for diagnostics.
   * @param params Remaining parameters.
   * @param percentageRange The number that 100% stands for.
   */
  ParseResult<double> parseModernComponent(const RcString& functionName,
                                           FunctionParameterParser& params,
                                           double percentageRange) {
    if (params.trySkipNone()) {
      return 0.0;
    }

    auto result = params.next();
    if (result.hasError()) {
      return std::move(result.error());
    }

    const Token& token = result.result();
    if (token.is<Token::Number>()) {
      return token.get<Token::Number>().value;
    } else if (token.is<Token::Percentage>()) {
      return token.get<Token::Percentage>().value / 100.0 * percentageRange;
    }
    return unexpectedTokenError(functionName, token);
  }

  // Returns the hue in degrees if set.
  // Based on https://www.w3.org/TR/css-color-4/#hue-syntax and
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

  /// Parses a hue of the modern syntax, which may also be `none`.
  ParseResult<double> parseModernHue(FunctionParameterParser& params) {
    return params.trySkipNone() ? ParseResult<double>(0.0) : parseHue(params);
  }

  ParseResult<Color> parseHsl(const RcString& functionName,
                              std::span<const css::ComponentValue> components) {
    FunctionParameterParser hslParams(functionName, components);

    const bool hueIsNone = hslParams.trySkipNone();
    ParseResult<double> hueResult = hueIsNone ? ParseResult<double>(0.0) : parseHue(hslParams);
    if (hueResult.hasError()) {
      return std::move(hueResult.error());
    }

    // A comma after the first component selects the legacy syntax.
    const bool isLegacy = hslParams.trySkipComma();
    if (isLegacy && hueIsNone) {
      return noneInLegacySyntaxError(functionName);
    }

    auto saturationResult = parseHslPercentage(functionName, hslParams, isLegacy);
    if (saturationResult.hasError()) {
      return std::move(saturationResult.error());
    }

    if (isLegacy) {
      if (auto error = hslParams.requireComma()) {
        return std::move(error.value());
      }
    }

    auto lightnessResult = parseHslPercentage(functionName, hslParams, isLegacy);
    if (lightnessResult.hasError()) {
      return std::move(lightnessResult.error());
    }

    auto alphaResult = tryParseOptionalAlpha(hslParams, isLegacy);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    return Color(HslToRGBA(normalizeAngleDegrees(hueResult.result()),
                           clampUnitInterval(saturationResult.result() / 100.0),
                           clampUnitInterval(lightnessResult.result() / 100.0),
                           alphaResult.result()));
  }

  /// Parses the saturation or lightness of `hsl()`, from 0 to 100. The legacy syntax only accepts a
  /// percentage.
  ParseResult<double> parseHslPercentage(const RcString& functionName,
                                         FunctionParameterParser& params, bool isLegacy) {
    if (!isLegacy) {
      return parseModernComponent(functionName, params, 100.0);
    }

    auto result = params.nextAs<Token::Percentage>();
    if (result.hasError()) {
      return std::move(result.error());
    }
    return result.result().value;
  }

  ParseResult<uint8_t> tryParseOptionalAlpha(FunctionParameterParser& params, bool isLegacy) {
    if (params.isEOF()) {
      return 0xFF;
    }

    // Parse alpha, but first skip either a comma if commas are used, or a '/' if not.
    if (auto error = (isLegacy ? params.requireComma() : params.requireSlash())) {
      return std::move(error.value());
    }

    if (!isLegacy && params.trySkipNone()) {
      if (auto error = params.requireEOF()) {
        return std::move(error.value());
      }
      return 0;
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

    ParseResult<double> hueResult = parseModernHue(hwbParams);
    if (hueResult.hasError()) {
      return std::move(hueResult.error());
    }

    auto whitenessResult = parseModernComponent(functionName, hwbParams, 100.0);
    if (whitenessResult.hasError()) {
      return std::move(whitenessResult.error());
    }

    auto blacknessResult = parseModernComponent(functionName, hwbParams, 100.0);
    if (blacknessResult.hasError()) {
      return std::move(blacknessResult.error());
    }

    const RGBA rgb = hwbToRgb(normalizeAngleDegrees(hueResult.result()),
                              clampUnitInterval(whitenessResult.result() / 100.0),
                              clampUnitInterval(blacknessResult.result() / 100.0));
    auto alphaResult = tryParseOptionalAlpha(hwbParams, /*isLegacy=*/false);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    return Color(RGBA(rgb.r, rgb.g, rgb.b, alphaResult.result()));
  }

  /// Parses `lab()` or `oklab()`.
  ParseResult<Color> parseLab(const RcString& functionName,
                              std::span<const css::ComponentValue> components,
                              const LabRanges& ranges) {
    FunctionParameterParser params(functionName, components);

    auto lightnessResult = parseModernComponent(functionName, params, ranges.lightness);
    if (lightnessResult.hasError()) {
      return std::move(lightnessResult.error());
    }

    auto aResult = parseModernComponent(functionName, params, ranges.axis);
    if (aResult.hasError()) {
      return std::move(aResult.error());
    }

    auto bResult = parseModernComponent(functionName, params, ranges.axis);
    if (bResult.hasError()) {
      return std::move(bResult.error());
    }

    auto alphaResult = tryParseOptionalAlpha(params, /*isLegacy=*/false);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    return Color(ColorToSRGB(ranges.space,
                             {clampRange(lightnessResult.result(), 0.0, ranges.lightness),
                              aResult.result(), bResult.result()},
                             alphaResult.result()));
  }

  /// Parses `lch()` or `oklch()`.
  ParseResult<Color> parseLch(const RcString& functionName,
                              std::span<const css::ComponentValue> components,
                              const LabRanges& ranges) {
    FunctionParameterParser params(functionName, components);

    auto lightnessResult = parseModernComponent(functionName, params, ranges.lightness);
    if (lightnessResult.hasError()) {
      return std::move(lightnessResult.error());
    }

    auto chromaResult = parseModernComponent(functionName, params, ranges.axis);
    if (chromaResult.hasError()) {
      return std::move(chromaResult.error());
    }

    auto hueResult = parseModernHue(params);
    if (hueResult.hasError()) {
      return std::move(hueResult.error());
    }

    auto alphaResult = tryParseOptionalAlpha(params, /*isLegacy=*/false);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    const double chroma = clampRange(chromaResult.result(), 0.0, kMaxColorComponent);
    const double hueRadians =
        normalizeAngleDegrees(hueResult.result()) * MathConstants<double>::kDegToRad;
    return Color(ColorToSRGB(ranges.space,
                             {clampRange(lightnessResult.result(), 0.0, ranges.lightness),
                              chroma * std::cos(hueRadians), chroma * std::sin(hueRadians)},
                             alphaResult.result()));
  }

  ParseResult<Color> parseColorFunction(const RcString& functionName,
                                        std::span<const css::ComponentValue> components) {
    FunctionParameterParser params(functionName, components);

    auto spaceResult = params.next();
    if (spaceResult.hasError()) {
      return std::move(spaceResult.error());
    }

    const Token& spaceToken = spaceResult.result();
    if (!spaceToken.is<Token::Ident>()) {
      return unexpectedTokenError(functionName, spaceToken);
    }

    const RcString& spaceName = spaceToken.get<Token::Ident>().value;
    const std::optional<ColorSpace> space = PredefinedColorSpaceByName(spaceName);
    if (!space) {
      return ParseDiagnostic::Error(RcString("Unknown color space '" + spaceName + "'"),
                                    spaceToken.offset());
    }

    ColorComponents channels;
    for (double& channel : channels) {
      auto channelResult = parseModernComponent(functionName, params, 1.0);
      if (channelResult.hasError()) {
        return std::move(channelResult.error());
      }
      channel = channelResult.result();
    }

    auto alphaResult = tryParseOptionalAlpha(params, /*isLegacy=*/false);
    if (alphaResult.hasError()) {
      return std::move(alphaResult.error());
    }

    return Color(ColorToSRGB(*space, channels, alphaResult.result()));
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
  static ParseDiagnostic noneInLegacySyntaxError(const RcString& functionName) {
    return ParseDiagnostic::Error(
        RcString("'none' is not allowed with commas in function '" + functionName + "'"),
        FileOffset::Offset(0));
  }

  ParseDiagnostic unexpectedTokenError(const RcString& functionName, const Token& token) {
    return ParseDiagnostic::Error(
        RcString("Unexpected token when parsing function '" + functionName + "'"), token.offset());
  }

  /// Converts HWB (hue in [0, 360), white and black in [0, 1]) to sRGB, per
  /// https://www.w3.org/TR/css-color-4/#hwb-to-rgb.
  static RGBA hwbToRgb(double hue, double white, double black) {
    if (white + black >= 1.0) {
      const uint8_t gray = RoundToChannel((white / (white + black)) * 255.0);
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
    return RGBA::RGB(RoundToChannel(r * 255.0), RoundToChannel(g * 255.0),
                     RoundToChannel(b * 255.0));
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

  static uint8_t percentageToChannel(double number) {
    // Convert 100 -> 255.
    return RoundToChannel(number / 100.0 * 255.0);
  }

  static uint8_t numberToAlpha(double number) {
    // Like RoundToChannel, except in the range of [0, 1].
    return RoundToChannel(number * 255.0);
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
