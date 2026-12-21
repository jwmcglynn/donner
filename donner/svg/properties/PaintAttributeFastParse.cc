#include "donner/svg/properties/PaintAttributeFastParse.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

#include "donner/base/StringUtils.h"

namespace donner::svg::parser {
namespace {

constexpr std::pair<std::string_view, FastPaintServerKind> kFastPaintKeywords[] = {
    {"none", FastPaintServerKind::None},
    {"context-fill", FastPaintServerKind::ContextFill},
    {"context-stroke", FastPaintServerKind::ContextStroke},
};

bool IsCssWhitespace(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f';
}

std::string_view TrimCssWhitespace(std::string_view value) {
  while (!value.empty() && IsCssWhitespace(value.front())) {
    value.remove_prefix(1);
  }
  while (!value.empty() && IsCssWhitespace(value.back())) {
    value.remove_suffix(1);
  }
  return value;
}

bool IsPlainAsciiIdent(std::string_view value) {
  if (value.empty() || !StringUtils::IsAsciiAlpha(value.front())) {
    return false;
  }
  for (const char ch : value) {
    if (!StringUtils::IsAsciiAlpha(ch) && ch != '-') {
      return false;
    }
  }
  return true;
}

int HexDigitValue(char ch) {
  if (ch >= '0' && ch <= '9') {
    return ch - '0';
  }
  if (ch >= 'a' && ch <= 'f') {
    return 10 + (ch - 'a');
  }
  if (ch >= 'A' && ch <= 'F') {
    return 10 + (ch - 'A');
  }
  return -1;
}

bool IsHexColorDigitCount(std::size_t count) {
  return count == 3 || count == 4 || count == 6 || count == 8;
}

std::optional<css::Color> TryParseHexColorFast(std::string_view value) {
  if (!value.starts_with('#')) {
    return std::nullopt;
  }
  const std::string_view digits = value.substr(1);
  if (!IsHexColorDigitCount(digits.size())) {
    return std::nullopt;
  }
  std::array<std::uint8_t, 8> nibbles{0, 0, 0, 0xF, 0, 0, 0xF, 0xF};
  for (std::size_t i = 0; i < digits.size(); ++i) {
    const int nibble = HexDigitValue(digits[i]);
    if (nibble < 0) {
      return std::nullopt;
    }
    nibbles[i] = static_cast<std::uint8_t>(nibble);
  }
  if (digits.size() <= 4) {
    return css::Color(css::RGBA(
        static_cast<std::uint8_t>(nibbles[0] * 17), static_cast<std::uint8_t>(nibbles[1] * 17),
        static_cast<std::uint8_t>(nibbles[2] * 17), static_cast<std::uint8_t>(nibbles[3] * 17)));
  }
  const auto byteAt = [&nibbles](std::size_t index) -> std::uint8_t {
    return static_cast<std::uint8_t>(nibbles[index] * 16 + nibbles[index + 1]);
  };
  return css::Color(css::RGBA(byteAt(0), byteAt(2), byteAt(4), byteAt(6)));
}

std::optional<css::Color> TryParseNamedColorFast(std::string_view value) {
  std::array<char, 32> lower{};
  if (value.size() > lower.size() || !IsPlainAsciiIdent(value)) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < value.size(); ++i) {
    lower[i] = StringUtils::ToLowerAscii(value[i]);
  }
  return css::Color::ByName(std::string_view(lower.data(), value.size()));
}

std::optional<css::Color> TryParseSimpleColorFast(std::string_view value) {
  if (value.starts_with('#')) {
    return TryParseHexColorFast(value);
  }
  return TryParseNamedColorFast(value);
}

bool IsUnquotedAsciiUrlByte(char ch) {
  const auto byte = static_cast<unsigned char>(ch);
  if (byte < 0x21 || byte > 0x7E) {
    return false;
  }
  return ch != '"' && ch != '\'' && ch != '(' && ch != ')' && ch != '\\';
}

std::optional<FastParsedPaintServer> TryParseUnquotedUrlPaintFast(std::string_view trimmed) {
  if (!StringUtils::StartsWith<StringComparison::IgnoreCase>(trimmed, std::string_view("url("))) {
    return std::nullopt;
  }
  const std::string_view afterOpen = trimmed.substr(4);
  const std::size_t closeParen = afterOpen.find(')');
  if (closeParen == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view innerUrl = TrimCssWhitespace(afterOpen.substr(0, closeParen));
  if (innerUrl.empty() || !std::ranges::all_of(innerUrl, IsUnquotedAsciiUrlByte)) {
    return std::nullopt;
  }
  const std::string_view remainder = TrimCssWhitespace(afterOpen.substr(closeParen + 1));
  if (remainder.empty() || StringUtils::EqualsLowercase(remainder, std::string_view("none"))) {
    return FastParsedPaintServer{
        .kind = FastPaintServerKind::ElementReference,
        .referenceHref = innerUrl,
    };
  }
  if (const std::optional<css::Color> fallback = TryParseSimpleColorFast(remainder)) {
    return FastParsedPaintServer{
        .kind = FastPaintServerKind::ElementReference,
        .referenceHref = innerUrl,
        .fallback = *fallback,
    };
  }
  return std::nullopt;
}

bool ContainsCommentOrEscape(std::string_view value) {
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '\\' || (value[i] == '/' && i + 1 < value.size() && value[i + 1] == '*')) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::optional<FastParsedPaintServer> TryParsePaintServerFast(std::string_view value) {
  if (ContainsCommentOrEscape(value)) {
    return std::nullopt;
  }
  const std::string_view trimmed = TrimCssWhitespace(value);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  if (IsPlainAsciiIdent(trimmed)) {
    for (const auto& [keyword, kind] : kFastPaintKeywords) {
      if (StringUtils::EqualsLowercase(trimmed, keyword)) {
        return FastParsedPaintServer{.kind = kind};
      }
    }
    if (const std::optional<css::Color> color = TryParseNamedColorFast(trimmed)) {
      return FastParsedPaintServer{.kind = FastPaintServerKind::Solid, .color = *color};
    }
    return std::nullopt;
  }
  if (const std::optional<css::Color> hexColor = TryParseHexColorFast(trimmed)) {
    return FastParsedPaintServer{.kind = FastPaintServerKind::Solid, .color = *hexColor};
  }
  return TryParseUnquotedUrlPaintFast(trimmed);
}

}  // namespace donner::svg::parser
