#include "donner/css/parser/StylesheetParser.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "donner/base/StringUtils.h"
#include "donner/base/Utils.h"
#include "donner/base/VectorMap.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/encoding/UrlDecode.h"
#include "donner/base/parser/DataUrlParser.h"
#include "donner/css/FontFace.h"
#include "donner/css/parser/ConditionParser.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/css/parser/RuleParser.h"
#include "donner/css/parser/SelectorParser.h"

#if defined(__clang__) && defined(__APPLE__) && defined(__OPTIMIZE__)
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer) && \
    !__has_feature(undefined_behavior_sanitizer)
#define DONNER_APPLE_LAYER_PARSER_MINSIZE 1
#endif
#endif

namespace donner::css::parser {

namespace {

std::optional<std::size_t> ComponentSourceOffset(const ComponentValue& component) {
  if (const Token* token = std::get_if<Token>(&component.value)) {
    return token->offset().offset;
  } else if (const Function* function = std::get_if<Function>(&component.value)) {
    return function->sourceOffset.offset;
  } else if (const SimpleBlock* block = std::get_if<SimpleBlock>(&component.value)) {
    return block->sourceOffset.offset;
  }

  return std::nullopt;
}

/// CSS whitespace: space, tab and newline, where carriage return and form feed are newlines after
/// input preprocessing (https://www.w3.org/TR/css-syntax-3/#whitespace). Vertical tab is not
/// whitespace.
bool IsCssWhitespace(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f';
}

std::size_t TrimStart(std::string_view str, std::size_t start, std::size_t end) {
  while (start < end && IsCssWhitespace(str[start])) {
    ++start;
  }
  return start;
}

std::size_t TrimEnd(std::string_view str, std::size_t start, std::size_t end) {
  while (end > start && IsCssWhitespace(str[end - 1])) {
    --end;
  }
  return end;
}

SourceRange MakeSourceRange(std::size_t start, std::size_t end) {
  return SourceRange{.start = FileOffset::Offset(start), .end = FileOffset::Offset(end)};
}

std::size_t FindMatchingRuleEnd(std::string_view str, std::size_t openBraceOffset) {
  if (openBraceOffset >= str.size() || str[openBraceOffset] != '{') {
    return openBraceOffset;
  }

  int curlyDepth = 0;
  char quote = '\0';
  bool inComment = false;
  for (std::size_t i = openBraceOffset; i < str.size(); ++i) {
    const char ch = str[i];
    const char next = i + 1 < str.size() ? str[i + 1] : '\0';

    if (inComment) {
      if (ch == '*' && next == '/') {
        inComment = false;
        ++i;
      }
      continue;
    }

    if (quote != '\0') {
      if (ch == '\\' && next != '\0') {
        ++i;
      } else if (ch == quote) {
        quote = '\0';
      }
      continue;
    }

    if (ch == '/' && next == '*') {
      inComment = true;
      ++i;
    } else if (ch == '\'' || ch == '"') {
      quote = ch;
    } else if (ch == '{') {
      ++curlyDepth;
    } else if (ch == '}') {
      --curlyDepth;
      if (curlyDepth == 0) {
        return i + 1;
      }
    }
  }

  return str.size();
}

std::vector<SourceRange> SplitSelectorEntryRanges(std::string_view str, std::size_t start,
                                                  std::size_t end, std::size_t expectedEntryCount) {
  std::vector<SourceRange> result;
  std::size_t entryStart = start;
  int parenDepth = 0;
  int squareDepth = 0;
  char quote = '\0';
  bool inComment = false;

  for (std::size_t i = start; i < end; ++i) {
    const char ch = str[i];
    const char next = i + 1 < str.size() ? str[i + 1] : '\0';

    if (inComment) {
      if (ch == '*' && next == '/') {
        inComment = false;
        ++i;
      }
      continue;
    }

    if (quote != '\0') {
      if (ch == '\\' && next != '\0') {
        ++i;
      } else if (ch == quote) {
        quote = '\0';
      }
      continue;
    }

    if (ch == '/' && next == '*') {
      inComment = true;
      ++i;
    } else if (ch == '\'' || ch == '"') {
      quote = ch;
    } else if (ch == '(') {
      ++parenDepth;
    } else if (ch == ')' && parenDepth > 0) {
      --parenDepth;
    } else if (ch == '[') {
      ++squareDepth;
    } else if (ch == ']' && squareDepth > 0) {
      --squareDepth;
    } else if (ch == ',' && parenDepth == 0 && squareDepth == 0) {
      const std::size_t trimmedStart = TrimStart(str, entryStart, i);
      const std::size_t trimmedEnd = TrimEnd(str, trimmedStart, i);
      result.push_back(MakeSourceRange(trimmedStart, trimmedEnd));
      entryStart = i + 1;
    }
  }

  const std::size_t trimmedStart = TrimStart(str, entryStart, end);
  const std::size_t trimmedEnd = TrimEnd(str, trimmedStart, end);
  result.push_back(MakeSourceRange(trimmedStart, trimmedEnd));

  if (result.size() != expectedEntryCount) {
    result.assign(expectedEntryCount, MakeSourceRange(start, end));
  }

  return result;
}

void PopulateSelectorRuleSourceRanges(std::string_view str, const QualifiedRule& qualifiedRule,
                                      SelectorRule* selectorRule) {
  std::optional<std::size_t> blockStart = qualifiedRule.block.sourceOffset.offset;
  if (!blockStart.has_value()) {
    return;
  }

  std::size_t selectorStart = *blockStart;
  for (const ComponentValue& component : qualifiedRule.prelude) {
    if (std::optional<std::size_t> offset = ComponentSourceOffset(component)) {
      selectorStart = std::min(selectorStart, *offset);
    }
  }

  selectorStart = TrimStart(str, selectorStart, *blockStart);
  const std::size_t selectorEnd = TrimEnd(str, selectorStart, *blockStart);
  const std::size_t ruleEnd = FindMatchingRuleEnd(str, *blockStart);

  selectorRule->blockClosedAtEof = qualifiedRule.block.closedAtEof;
  selectorRule->selectorSourceRange = MakeSourceRange(selectorStart, selectorEnd);
  selectorRule->ruleSourceRange = MakeSourceRange(selectorStart, ruleEnd);
  selectorRule->selectorEntrySourceRanges = SplitSelectorEntryRanges(
      str, selectorStart, selectorEnd, selectorRule->selector.entries.size());
}

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

/**
 * Try to parse a `url()` function into either a data URL or an external URL.
 *
 * @param url The URL to parse.
 * @return The decoded data or the external URL, or \c std::nullopt if the URL is empty or invalid.
 */
std::optional<FontFaceSource> TryParseFontFaceSourceFromUrl(std::string_view url) {
  using donner::parser::DataUrlParser;
  using donner::parser::DataUrlParserError;

  // A data URL is only recognized without the white space in front of it.
  std::string storage;
  url = StripUrlWhitespace(url, storage);
  if (url.empty()) {
    return std::nullopt;
  }

  std::variant<DataUrlParser::Result, DataUrlParserError> maybeParsedUrl =
      DataUrlParser::Parse(url);

  if (std::holds_alternative<DataUrlParserError>(maybeParsedUrl)) {
    return std::nullopt;
  }

  DataUrlParser::Result& parsedUrl = std::get<DataUrlParser::Result>(maybeParsedUrl);

  if (parsedUrl.kind == DataUrlParser::Result::Kind::Data) {
    FontFaceSource source;
    source.kind = FontFaceSource::Kind::Data;
    source.payload = std::make_shared<const std::vector<uint8_t>>(
        std::move(std::get<std::vector<uint8_t>>(parsedUrl.payload)));
    source.formatHint = parsedUrl.mimeType;
    return source;
  } else if (parsedUrl.kind == DataUrlParser::Result::Kind::ExternalUrl) {
    FontFaceSource source;
    source.kind = FontFaceSource::Kind::Url;
    source.payload = std::get<RcString>(parsedUrl.payload);

    return source;
  }

  return std::nullopt;
}

bool ChargeDeclarations(Stylesheet::SecurityStats& stylesheetStats,
                        const DeclarationListParser::SecurityStats& declarationStats,
                        std::size_t declarationCount) {
  stylesheetStats.rejected |= declarationStats.rejected;
  if (declarationCount > Stylesheet::kMaximumDeclarations - stylesheetStats.declarations) {
    stylesheetStats.rejected = true;
    return false;
  }
  stylesheetStats.declarations += declarationCount;
  return true;
}

/// Remove the white space in front of the first component that is not white space.
std::span<const ComponentValue> SkipLeadingSpace(std::span<const ComponentValue> values) {
  while (!values.empty() && values.front().isToken<Token::Whitespace>()) {
    values = values.subspan(1);
  }
  return values;
}

std::optional<RcString> FirstFunctionString(const Function& function) {
  const std::span<const ComponentValue> values = SkipLeadingSpace(function.values);
  if (values.empty()) {
    return std::nullopt;
  }
  const Token* token = std::get_if<Token>(&values.front().value);
  if (!token) {
    return std::nullopt;
  }
  if (token->is<Token::Ident>()) {
    return token->get<Token::Ident>().value;
  }
  if (token->is<Token::String>()) {
    return token->get<Token::String>().value;
  }
  if (token->is<Token::Url>()) {
    return token->get<Token::Url>().value;
  }
  return std::nullopt;
}

void ApplyFontFaceHints(std::span<const ComponentValue> items, FontFaceSource& source) {
  for (const ComponentValue& component : items) {
    const Function* function = std::get_if<Function>(&component.value);
    if (!function) {
      continue;
    }
    if (function->name.equalsLowercase("format")) {
      if (const auto hint = FirstFunctionString(*function)) {
        source.formatHint = *hint;
      }
      continue;
    }
    if (!function->name.equalsLowercase("tech")) {
      continue;
    }
    for (const ComponentValue& value : function->values) {
      if (const Token* token = std::get_if<Token>(&value.value)) {
        if (token->is<Token::Ident>()) {
          source.techHints.push_back(token->get<Token::Ident>().value);
        } else if (token->is<Token::String>()) {
          source.techHints.push_back(token->get<Token::String>().value);
        }
      }
    }
  }
}

std::optional<FontFaceSource> ParseFontFaceSourceItem(std::span<const ComponentValue> items) {
  if (items.empty()) {
    return std::nullopt;
  }

  std::optional<FontFaceSource> source;
  if (const Function* function = std::get_if<Function>(&items.front().value)) {
    const auto value = FirstFunctionString(*function);
    if (value && function->name.equalsLowercase("local")) {
      source = FontFaceSource{FontFaceSource::Kind::Local, *value, "", {}};
    } else if (value && function->name.equalsLowercase("url")) {
      source = TryParseFontFaceSourceFromUrl(*value);
    }
  } else if (const Token* token = std::get_if<Token>(&items.front().value);
             token && token->is<Token::Url>()) {
    source = TryParseFontFaceSourceFromUrl(token->get<Token::Url>().value);
  }

  if (source) {
    ApplyFontFaceHints(items.subspan(1), *source);
  }
  return source;
}

void AppendFontFaceSources(std::span<const ComponentValue> values, FontFace& fontFace) {
  std::size_t itemStart = 0;
  for (std::size_t i = 0; i <= values.size(); ++i) {
    const bool atEnd = i == values.size();
    const Token* token = atEnd ? nullptr : std::get_if<Token>(&values[i].value);
    if (!atEnd && (!token || !token->is<Token::Comma>())) {
      continue;
    }
    if (auto source =
            ParseFontFaceSourceItem(SkipLeadingSpace(values.subspan(itemStart, i - itemStart)))) {
      fontFace.sources.push_back(std::move(*source));
    }
    itemStart = i + 1;
  }
}

std::optional<int> ParseFontFaceWeight(const ComponentValue& value) {
  if (const auto* ident = value.tryGetToken<Token::Ident>()) {
    if (ident->value.equalsLowercase("normal")) {
      return 400;
    }
    if (ident->value.equalsLowercase("bold")) {
      return 700;
    }
  } else if (const auto* number = value.tryGetToken<Token::Number>()) {
    if (number->value >= 1 && number->value <= 1000 && std::trunc(number->value) == number->value) {
      return static_cast<int>(number->value);
    }
  }
  return std::nullopt;
}

template <std::size_t N>
std::optional<int> ParseFontFaceKeyword(const ComponentValue& value,
                                        const std::array<std::string_view, N>& keywords,
                                        int firstValue) {
  if (const auto* ident = value.tryGetToken<Token::Ident>()) {
    for (std::size_t i = 0; i < keywords.size(); ++i) {
      if (ident->value.equalsLowercase(keywords[i])) {
        return firstValue + static_cast<int>(i);
      }
    }
  }
  return std::nullopt;
}

void ApplyFontFaceWeight(std::span<const ComponentValue> values, FontFace& fontFace) {
  std::array<const ComponentValue*, 2> endpoints{};
  std::size_t count = 0;
  for (const ComponentValue& value : values) {
    if (value.isToken<Token::Whitespace>()) {
      continue;
    }
    if (count == endpoints.size()) {
      return;
    }
    endpoints[count++] = &value;
  }
  if (count == 0) {
    return;
  }
  const auto first = ParseFontFaceWeight(*endpoints.front());
  const auto last = ParseFontFaceWeight(*endpoints[count - 1]);
  if (!first || !last) {
    return;
  }
  fontFace.fontWeight = std::min(*first, *last);
  fontFace.fontWeightMaximum = count == 2 ? std::optional(std::max(*first, *last)) : std::nullopt;
  fontFace.fontWeightDeclared = true;
}

struct ParsedFontFaceWidth {
  double percentage;
  std::optional<int> keyword;
};

std::optional<ParsedFontFaceWidth> ParseFontFaceWidth(const ComponentValue& value) {
  if (const auto* percentage = value.tryGetToken<Token::Percentage>()) {
    if (std::isfinite(percentage->value) && percentage->value >= 0) {
      return ParsedFontFaceWidth{percentage->value, std::nullopt};
    }
  }
  constexpr std::array<std::string_view, 9> kWidths = {
      "ultra-condensed", "extra-condensed", "condensed",      "semi-condensed", "normal",
      "semi-expanded",   "expanded",        "extra-expanded", "ultra-expanded"};
  if (const auto keyword = ParseFontFaceKeyword(value, kWidths, 1)) {
    return ParsedFontFaceWidth{FontFace::FontStretchPercentage(*keyword), *keyword};
  }
  return std::nullopt;
}

void ApplyFontFaceWidth(std::span<const ComponentValue> values, FontFace& fontFace) {
  std::array<const ComponentValue*, 2> endpoints{};
  std::size_t count = 0;
  for (const ComponentValue& value : values) {
    if (value.isToken<Token::Whitespace>()) {
      continue;
    }
    if (count == endpoints.size()) {
      return;
    }
    endpoints[count++] = &value;
  }
  if (count == 0) {
    return;
  }
  const auto first = ParseFontFaceWidth(*endpoints.front());
  const auto last = ParseFontFaceWidth(*endpoints[count - 1]);
  if (!first || !last) {
    return;
  }
  fontFace.fontStretch = first->keyword.value_or(5);
  fontFace.fontStretchPercentRange =
      count == 1 && first->keyword
          ? std::nullopt
          : std::optional(std::pair{std::min(first->percentage, last->percentage),
                                    std::max(first->percentage, last->percentage)});
  fontFace.fontStretchDeclared = true;
}

std::optional<uint32_t> ParseHexCodepoint(std::string_view hex) {
  if (hex.empty() || hex.size() > 6) {
    return std::nullopt;
  }
  uint32_t value = 0;
  for (const char ch : hex) {
    uint32_t digit = 0;
    if (ch >= '0' && ch <= '9') {
      digit = static_cast<uint32_t>(ch - '0');
    } else if (ch >= 'a' && ch <= 'f') {
      digit = static_cast<uint32_t>(10 + (ch - 'a'));
    } else if (ch >= 'A' && ch <= 'F') {
      digit = static_cast<uint32_t>(10 + (ch - 'A'));
    } else {
      return std::nullopt;
    }
    value = (value << 4) | digit;
  }
  return value;
}

bool AppendUnicodeRangeToken(const ComponentValue& item, std::string& body) {
  if (const auto* delim = item.tryGetToken<Token::Delim>()) {
    if (delim->value != '+' && delim->value != '-' && delim->value != '?') {
      return false;
    }
    body.push_back(delim->value);
    return true;
  }
  if (const auto* ident = item.tryGetToken<Token::Ident>()) {
    body.append(ident->value);
    return true;
  }
  if (const auto* number = item.tryGetToken<Token::Number>()) {
    if (std::string_view(number->valueString).find('.') != std::string_view::npos) {
      return false;
    }
    body.append(number->valueString);
    return true;
  }
  if (const auto* dim = item.tryGetToken<Token::Dimension>()) {
    if (std::string_view(dim->valueString).find('.') != std::string_view::npos) {
      return false;
    }
    body.append(dim->valueString);
    body.append(dim->suffixString);
    return true;
  }
  return false;
}

std::optional<UnicodeRange> ParseWildcardUnicodeRange(std::string_view spec, std::size_t qPos) {
  constexpr uint32_t kMaxUnicodeCodepoint = 0x10FFFF;
  if (spec.size() > 6) {
    return std::nullopt;
  }
  if (spec.substr(qPos).find_first_not_of('?') != std::string_view::npos) {
    return std::nullopt;
  }
  std::string minHex(spec);
  std::string maxHex(spec);
  std::fill(minHex.begin() + static_cast<std::ptrdiff_t>(qPos), minHex.end(), '0');
  std::fill(maxHex.begin() + static_cast<std::ptrdiff_t>(qPos), maxHex.end(), 'F');
  const auto start = ParseHexCodepoint(minHex);
  const auto end = ParseHexCodepoint(maxHex);
  if (!start || !end || *start > kMaxUnicodeCodepoint) {
    return std::nullopt;
  }
  return UnicodeRange{*start, std::min(*end, kMaxUnicodeCodepoint)};
}

std::optional<UnicodeRange> ParseDashUnicodeRange(std::string_view spec, std::size_t dashPos) {
  constexpr uint32_t kMaxUnicodeCodepoint = 0x10FFFF;
  const auto start = ParseHexCodepoint(spec.substr(0, dashPos));
  const auto end = ParseHexCodepoint(spec.substr(dashPos + 1));
  if (!start || !end || *start > *end || *end > kMaxUnicodeCodepoint) {
    return std::nullopt;
  }
  return UnicodeRange{*start, *end};
}

std::optional<UnicodeRange> ParseUnicodeRangeBody(std::string_view body) {
  constexpr uint32_t kMaxUnicodeCodepoint = 0x10FFFF;
  if (body.size() < 2 || body.front() != '+') {
    return std::nullopt;
  }
  const std::string_view spec = body.substr(1);
  if (const std::size_t qPos = spec.find('?'); qPos != std::string_view::npos) {
    return ParseWildcardUnicodeRange(spec, qPos);
  }
  if (const std::size_t dashPos = spec.find('-'); dashPos != std::string_view::npos) {
    return ParseDashUnicodeRange(spec, dashPos);
  }
  const auto single = ParseHexCodepoint(spec);
  return single && *single <= kMaxUnicodeCodepoint ? std::optional(UnicodeRange{*single, *single})
                                                   : std::nullopt;
}

std::optional<UnicodeRange> ParseUnicodeRangeItem(std::span<const ComponentValue> values) {
  values = SkipLeadingSpace(values);
  while (!values.empty() && values.back().isToken<Token::Whitespace>()) {
    values = values.first(values.size() - 1);
  }
  if (values.size() < 2) {
    return std::nullopt;
  }
  const auto* prefix = values.front().tryGetToken<Token::Ident>();
  if (!prefix || !prefix->value.equalsLowercase("u")) {
    return std::nullopt;
  }
  std::string body;
  for (const ComponentValue& item : values.subspan(1)) {
    if (!AppendUnicodeRangeToken(item, body)) {
      return std::nullopt;
    }
  }
  return ParseUnicodeRangeBody(body);
}

void ApplyFontFaceUnicodeRange(std::span<const ComponentValue> values, FontFace& fontFace) {
  std::vector<UnicodeRange> parsed;
  std::size_t itemStart = 0;
  for (std::size_t i = 0; i <= values.size(); ++i) {
    const bool atEnd = i == values.size();
    const Token* token = atEnd ? nullptr : std::get_if<Token>(&values[i].value);
    if (!atEnd && (!token || !token->is<Token::Comma>())) {
      continue;
    }
    auto item = ParseUnicodeRangeItem(values.subspan(itemStart, i - itemStart));
    if (!item) {
      return;
    }
    parsed.push_back(*item);
    itemStart = i + 1;
  }
  if (!parsed.empty()) {
    fontFace.unicodeRange = std::move(parsed);
  }
}

void ApplyFontFaceDisplay(std::span<const ComponentValue> values, FontFace& fontFace) {
  values = SkipLeadingSpace(values);
  while (!values.empty() && values.back().isToken<Token::Whitespace>()) {
    values = values.first(values.size() - 1);
  }
  if (values.size() != 1) {
    return;
  }
  constexpr std::array<std::string_view, 5> kDisplays = {"auto", "block", "swap", "fallback",
                                                         "optional"};
  if (const auto display = ParseFontFaceKeyword(values.front(), kDisplays, 0)) {
    fontFace.fontDisplay = static_cast<FontDisplay>(*display);
  }
}

void ApplyFontFaceMatchingDescriptor(FontFaceDescriptor descriptor, const Declaration& declaration,
                                     FontFace& fontFace) {
  if (declaration.important) {
    return;
  }
  if (descriptor == FontFaceDescriptor::Weight) {
    ApplyFontFaceWeight(declaration.values, fontFace);
    return;
  }
  if (descriptor == FontFaceDescriptor::Width) {
    ApplyFontFaceWidth(declaration.values, fontFace);
    return;
  }
  if (descriptor == FontFaceDescriptor::UnicodeRange) {
    ApplyFontFaceUnicodeRange(declaration.values, fontFace);
    return;
  }
  if (descriptor == FontFaceDescriptor::Display) {
    ApplyFontFaceDisplay(declaration.values, fontFace);
    return;
  }
  if (declaration.values.size() != 1) {
    return;
  }
  const ComponentValue& value = declaration.values.front();
  if (descriptor == FontFaceDescriptor::Style) {
    constexpr std::array<std::string_view, 3> kStyles = {"normal", "italic", "oblique"};
    if (const auto style = ParseFontFaceKeyword(value, kStyles, 0)) {
      fontFace.fontStyle = *style;
    }
  }
}

bool IsReservedFontFaceFamilyIdent(const RcString& ident) {
  constexpr std::array<std::string_view, 6> kReserved = {"inherit", "initial",      "unset",
                                                         "revert",  "revert-layer", "default"};
  return std::ranges::any_of(
      kReserved, [&](std::string_view keyword) { return ident.equalsLowercase(keyword); });
}

bool IsGenericFontFamilyKeyword(std::string_view ident) {
  constexpr std::array<std::string_view, 13> kGenerics = {
      "serif",     "sans-serif", "cursive",       "fantasy",      "monospace",
      "system-ui", "ui-serif",   "ui-sans-serif", "ui-monospace", "ui-rounded",
      "math",      "emoji",      "fangsong"};
  return std::ranges::any_of(kGenerics, [&](std::string_view keyword) {
    return StringUtils::EqualsLowercase(ident, keyword);
  });
}

std::optional<RcString> ParseUnquotedFontFaceFamilyName(std::span<const ComponentValue> values) {
  std::string name;
  std::size_t identCount = 0;
  for (const ComponentValue& value : values) {
    if (value.isToken<Token::Whitespace>()) {
      continue;
    }
    const auto* ident = value.tryGetToken<Token::Ident>();
    if (!ident || IsReservedFontFaceFamilyIdent(ident->value)) {
      return std::nullopt;
    }
    if (!name.empty()) {
      name.push_back(' ');
    }
    name.append(ident->value);
    ++identCount;
  }
  if (identCount == 0 || (identCount == 1 && IsGenericFontFamilyKeyword(name))) {
    return std::nullopt;
  }
  return RcString(name);
}

std::optional<RcString> ParseFontFaceFamilyName(std::span<const ComponentValue> values) {
  while (!values.empty() && values.front().isToken<Token::Whitespace>()) {
    values = values.subspan(1);
  }
  while (!values.empty() && values.back().isToken<Token::Whitespace>()) {
    values = values.first(values.size() - 1);
  }
  if (values.empty()) {
    return std::nullopt;
  }
  if (const auto* quoted = values.front().tryGetToken<Token::String>()) {
    return (values.size() == 1 && !quoted->value.empty()) ? std::optional<RcString>(quoted->value)
                                                          : std::nullopt;
  }
  return ParseUnquotedFontFaceFamilyName(values);
}

std::optional<FontFace> BuildFontFace(std::span<const Declaration> declarations) {
  FontFace fontFace;
  for (const Declaration& declaration : declarations) {
    const auto descriptor = IdentifyFontFaceDescriptor(declaration.name);
    if (descriptor == FontFaceDescriptor::Family) {
      if (!declaration.important) {
        if (auto family = ParseFontFaceFamilyName(declaration.values)) {
          fontFace.familyName = std::move(*family);
        }
      }
    } else if (descriptor == FontFaceDescriptor::Source) {
      AppendFontFaceSources(declaration.values, fontFace);
    } else {
      ApplyFontFaceMatchingDescriptor(descriptor, declaration, fontFace);
    }
  }
  if (fontFace.familyName.empty() || fontFace.sources.empty()) {
    return std::nullopt;
  }
  return fontFace;
}

std::size_t CountSelectorNodes(const Selector& selector, std::size_t limit) {
  std::size_t count = 0;
  for (const ComplexSelector& complex : selector.entries) {
    for (const ComplexSelector::Entry& entry : complex.entries) {
      for (const CompoundSelector::Entry& simple : entry.compoundSelector.entries) {
        if (++count > limit) {
          return count;
        }
        if (const auto* pseudo = std::get_if<PseudoClassSelector>(&simple);
            pseudo && pseudo->selector) {
          count += CountSelectorNodes(*pseudo->selector, limit - count);
          if (count > limit) {
            return count;
          }
        }
      }
    }
  }
  return count;
}

PseudoClassSelector MakeParentIsPseudo(const Selector& parent) {
  PseudoClassSelector pseudo(RcString("is"));
  pseudo.argsIfFunction.emplace();
  Selector validParent;
  for (const ComplexSelector& entry : parent.entries) {
    if (entry.isValid()) {
      validParent.entries.push_back(entry);
    }
  }
  pseudo.selector = std::make_unique<Selector>(std::move(validParent));
  return pseudo;
}

bool ComplexSelectorContainsNesting(const ComplexSelector& complex) {
  for (const ComplexSelector::Entry& entry : complex.entries) {
    for (const CompoundSelector::Entry& simple : entry.compoundSelector.entries) {
      if (std::holds_alternative<NestingSelector>(simple)) {
        return true;
      }
      if (const auto* pseudo = std::get_if<PseudoClassSelector>(&simple);
          pseudo && pseudo->selector) {
        for (const ComplexSelector& sub : pseudo->selector->entries) {
          if (ComplexSelectorContainsNesting(sub)) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

bool SubstituteNestingInComplex(ComplexSelector& complex, const Selector& parent,
                                std::size_t parentNodes, std::size_t& remainingNodes) {
  for (ComplexSelector::Entry& entry : complex.entries) {
    for (CompoundSelector::Entry& simple : entry.compoundSelector.entries) {
      if (std::holds_alternative<NestingSelector>(simple)) {
        if (parentNodes > remainingNodes) {
          return false;
        }
        remainingNodes -= parentNodes;
        simple = MakeParentIsPseudo(parent);
      } else if (auto* pseudo = std::get_if<PseudoClassSelector>(&simple);
                 pseudo && pseudo->selector) {
        for (ComplexSelector& sub : pseudo->selector->entries) {
          if (!SubstituteNestingInComplex(sub, parent, parentNodes, remainingNodes)) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

std::optional<Selector> ResolveNestedSelector(const Selector& nested, const Selector& parent) {
  const std::size_t limit = Stylesheet::kMaximumExpandedSelectorNodes;
  const std::size_t parentNodes = CountSelectorNodes(parent, limit);
  const std::size_t nestedNodes = CountSelectorNodes(nested, limit);
  if (parentNodes > limit || nestedNodes > limit) {
    return std::nullopt;
  }

  std::size_t remainingNodes = limit - nestedNodes;
  Selector resolved;
  resolved.entries.reserve(nested.entries.size());
  for (ComplexSelector complex : nested.entries) {
    const bool hasLeadingCombinator =
        !complex.entries.empty() && complex.entries.front().combinator != Combinator::Descendant;
    const bool hasNesting = ComplexSelectorContainsNesting(complex);
    if (hasNesting && !SubstituteNestingInComplex(complex, parent, parentNodes, remainingNodes)) {
      return std::nullopt;
    }
    if (hasLeadingCombinator || !hasNesting) {
      if (parentNodes > remainingNodes) {
        return std::nullopt;
      }
      remainingNodes -= parentNodes;
      CompoundSelector parentCompound;
      parentCompound.entries.emplace_back(MakeParentIsPseudo(parent));
      complex.entries.insert(
          complex.entries.begin(),
          ComplexSelector::Entry{Combinator::Descendant, std::move(parentCompound)});
    }
    resolved.entries.push_back(std::move(complex));
  }
  return resolved;
}

std::optional<FontFace> ParseFontFaceRule(AtRule& atRule,
                                          Stylesheet::SecurityStats& securityStats) {
  if (!atRule.name.equalsLowercase("font-face") || !atRule.block) {
    return std::nullopt;
  }
  DeclarationListParser::SecurityStats declarationStats;
  std::vector<Declaration> declarations =
      DeclarationListParser::ParseRuleDeclarations(atRule.block->values, &declarationStats);
  if (!ChargeDeclarations(securityStats, declarationStats, declarations.size())) {
    return std::nullopt;
  }
  return BuildFontFace(declarations);
}

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute pop
#endif

void WarnAt(const AtRule& atRule, ParseWarningSink& warningSink, const char* reason) {
  warningSink.add([&] { return ParseDiagnostic::Warning(reason, atRule.sourceOffset); });
}

/// How an `@import` prelude is interpreted; see \ref ParseImportPrelude.
enum class ImportPreludeKind : std::uint8_t {
  Retained,         ///< Retained, subject to its media query list.
  Invalid,          ///< Malformed; dropped.
  InvalidSupports,  ///< The `supports()` condition is malformed; dropped.
  NotSupported,     ///< The `supports()` condition is false; dropped.
};

using LayerPath = std::vector<RcString>;

struct ParsedImportPrelude {
  ImportPreludeKind kind = ImportPreludeKind::Invalid;
  RcString url;
  std::optional<LayerPath> layer;         //!< An empty path denotes a fresh anonymous layer.
  std::span<const ComponentValue> media;  //!< Media query list, viewing the rule's prelude.
};

bool IsWhitespaceComponent(const ComponentValue& value) {
  return value.isToken<Token::Whitespace>();
}

std::span<const ComponentValue> TrimLayerWhitespace(std::span<const ComponentValue> values) {
  while (!values.empty() && IsWhitespaceComponent(values.front())) {
    values = values.subspan(1);
  }
  while (!values.empty() && IsWhitespaceComponent(values.back())) {
    values = values.first(values.size() - 1);
  }
  return values;
}

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

bool IsLayerIdent(const RcString& name) {
  constexpr std::array<std::string_view, 5> kReserved{"initial", "inherit", "unset", "revert",
                                                      "revert-layer"};
  return !name.empty() && std::ranges::none_of(kReserved, [&](std::string_view keyword) {
    return name.equalsLowercase(keyword);
  });
}

std::optional<LayerPath> ParseLayerPath(std::span<const ComponentValue> values) {
  values = TrimLayerWhitespace(values);
  if (values.empty() || values.size() % 2 == 0) {
    return std::nullopt;
  }
  LayerPath result;
  for (std::size_t i = 0; i < values.size(); i += 2) {
    const auto* ident = values[i].tryGetToken<Token::Ident>();
    if (!ident || !IsLayerIdent(ident->value)) {
      return std::nullopt;
    }
    if (i != 0) {
      const auto* dot = values[i - 1].tryGetToken<Token::Delim>();
      if (!dot || dot->value != '.') {
        return std::nullopt;
      }
    }
    result.push_back(ident->value);
  }
  return result;
}

std::optional<std::vector<LayerPath>> ParseLayerNames(std::span<const ComponentValue> values) {
  std::vector<LayerPath> result;
  for (;;) {
    const auto comma = std::ranges::find_if(
        values, [](const ComponentValue& value) { return value.isToken<Token::Comma>(); });
    const auto length = static_cast<std::size_t>(comma - values.begin());
    auto path = ParseLayerPath(values.first(length));
    if (!path) {
      return std::nullopt;
    }
    result.push_back(std::move(*path));
    if (comma == values.end()) {
      return result;
    }
    values = values.subspan(length + 1);
  }
}

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute pop
#endif

/// The URL of an `@import` target: a `<string>`, an unquoted `url()` token, or `url(<string>)`.
std::optional<RcString> ImportTargetUrl(const ComponentValue& value) {
  if (const auto* string = value.tryGetToken<Token::String>()) {
    return string->value;
  }
  if (const auto* url = value.tryGetToken<Token::Url>()) {
    return url->value;
  }
  const auto* function = std::get_if<Function>(&value.value);
  if (function == nullptr || !function->name.equalsLowercase("url")) {
    return std::nullopt;
  }
  std::optional<RcString> result;
  for (const ComponentValue& argument : function->values) {
    if (IsWhitespaceComponent(argument)) {
      continue;
    }
    const auto* string = argument.tryGetToken<Token::String>();
    if (string == nullptr || result.has_value()) {
      return std::nullopt;
    }
    result = string->value;
  }
  return result;
}

bool IsNamedComponent(const ComponentValue& value, std::string_view name) {
  if (const auto* ident = value.tryGetToken<Token::Ident>()) {
    return ident->value.equalsLowercase(name);
  }
  const auto* function = std::get_if<Function>(&value.value);
  return function != nullptr && function->name.equalsLowercase(name);
}

/// Take a leading `layer` or `layer(<name>)` from the import conditions. An invalid `layer()` is
/// left in the media query list, which it keeps from matching.
void TakeImportLayer(ParsedImportPrelude& parsed) {
  if (parsed.media.empty() || !IsNamedComponent(parsed.media.front(), "layer")) {
    return;
  }
  const auto* function = std::get_if<Function>(&parsed.media.front().value);
  parsed.layer = function ? ParseLayerPath(function->values) : LayerPath();
  if (parsed.layer) {
    parsed.media = TrimLayerWhitespace(parsed.media.subspan(1));
  }
}

/// Take a leading `supports(...)` from the import conditions, returning how it affects the import.
ImportPreludeKind TakeImportSupports(SupportsDeclarationFn supportsDeclaration,
                                     ParsedImportPrelude& parsed) {
  const auto* function =
      parsed.media.empty() ? nullptr : std::get_if<Function>(&parsed.media.front().value);
  if (!function || !function->name.equalsLowercase("supports")) {
    return ImportPreludeKind::Retained;
  }
  const auto supported = EvaluateImportSupports(function->values, supportsDeclaration);
  if (!supported) {
    return ImportPreludeKind::InvalidSupports;
  }
  parsed.media = TrimLayerWhitespace(parsed.media.subspan(1));
  return *supported ? ImportPreludeKind::Retained : ImportPreludeKind::NotSupported;
}

/// Parse the import conditions following the URL, per the CSS Cascade 5 `@import` grammar:
/// `[ layer | layer(<name>) ]? [ supports(...) ]? <media-query-list>?`.
void ParseImportConditions(std::span<const ComponentValue> conditions,
                           SupportsDeclarationFn supportsDeclaration, ParsedImportPrelude& parsed) {
  parsed.media = TrimLayerWhitespace(conditions);
  TakeImportLayer(parsed);
  parsed.kind = TakeImportSupports(supportsDeclaration, parsed);
  if (parsed.kind == ImportPreludeKind::Retained &&
      std::ranges::any_of(parsed.media, [](const ComponentValue& value) {
        return value.isToken<Token::String>() || value.isToken<Token::Url>();
      })) {
    parsed.kind = ImportPreludeKind::Invalid;
  }
}

ParsedImportPrelude ParseImportPrelude(const AtRule& atRule UTILS_LIFETIME_BOUND,
                                       SupportsDeclarationFn supportsDeclaration) {
  if (atRule.block.has_value()) {
    return {};
  }
  const std::span<const ComponentValue> prelude = atRule.prelude;
  std::size_t index = 0;
  while (index < prelude.size() && IsWhitespaceComponent(prelude[index])) {
    ++index;
  }
  if (index == prelude.size()) {
    return {};
  }
  std::optional<RcString> url = ImportTargetUrl(prelude[index]);
  if (!url.has_value() || url->empty()) {
    return {};
  }
  ParsedImportPrelude result;
  result.url = std::move(*url);
  ParseImportConditions(prelude.subspan(index + 1), supportsDeclaration, result);
  return result;
}

/// The warning for an import that is dropped, or null for one that needs no warning.
const char* InvalidImportReason(ImportPreludeKind kind) {
  switch (kind) {
    case ImportPreludeKind::Retained:
    case ImportPreludeKind::NotSupported: return nullptr;
    case ImportPreludeKind::Invalid:
      return "CSS @import requires a single non-empty URL or string; this import is ignored";
    case ImportPreludeKind::InvalidSupports:
      return "Invalid CSS @import supports() condition; this import is ignored";
  }
  UTILS_UNREACHABLE();
}

/**
 * Whether an at-rule ends the leading section in which `@import` is valid. `@charset` is consumed
 * before rule parsing, and unknown or malformed at-rules are invalid and therefore dropped without
 * effect. Layer and conditional rules have their own handling.
 */
bool AtRuleEndsImportSection(const AtRule& atRule) {
  if (atRule.name.equalsLowercase("namespace")) {
    return !atRule.block.has_value();
  }
  // The remaining known at-rules are valid only with a block.
  if (!atRule.block.has_value()) {
    return false;
  }
  constexpr std::array<std::string_view, 11> kBlockAtRules = {"font-face",
                                                              "keyframes",
                                                              "page",
                                                              "counter-style",
                                                              "property",
                                                              "container",
                                                              "font-feature-values",
                                                              "font-palette-values",
                                                              "scope",
                                                              "starting-style",
                                                              "view-transition"};
  return std::any_of(kBlockAtRules.begin(), kBlockAtRules.end(),
                     [&](std::string_view name) { return atRule.name.equalsLowercase(name); });
}

/// Where a rule is nested.
struct RuleContext {
  LayerId layer = kUnlayered;              //!< Enclosing cascade layer.
  ConditionId condition = kUnconditional;  //!< Innermost enclosing media condition.
  std::size_t nestingDepth = 0;            //!< Style-rule nesting depth.
};

/// Mutable state threaded through top-level rules and the bodies of layer and conditional rules.
struct StylesheetParseState {
  explicit StylesheetParseState(const StylesheetParserOptions& options) : options(options) {}

  const StylesheetParserOptions& options;
  std::vector<ConditionalStylesheetContent::Condition> conditions;
  std::vector<SelectorRule> selectorRules;
  std::vector<FontFace> fontFaces;
  std::vector<ConditionId> fontFaceConditions;
  std::vector<ImportRule> imports;
  StylesheetLayers layers;
  VectorMap<std::pair<LayerId, RcString>, LayerId> namedLayers;
  Stylesheet::SecurityStats securityStats;
  std::optional<RcString> defaultNamespace;
  VectorMap<RcString, RcString> namespacePrefixes;
  std::size_t nestedRulesRemaining = 0;
  bool importsAllowed = true;
  bool namespacesAllowed = true;
  bool sawImport = false;
};

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

void RecordLayerEvent(StylesheetParseState& state, LayerEvent event) {
  if (state.layers.events.empty()) {
    // Plain import-only sheets can keep the order implicit in imports(). Once a layer needs
    // an explicit stream, record those earlier import positions too.
    for (std::size_t i = 0; i < state.imports.size(); ++i) {
      state.layers.events.push_back({LayerEvent::Kind::Import, static_cast<std::uint32_t>(i)});
    }
  }
  state.layers.events.push_back(event);
}

std::size_t LayerDepth(const StylesheetLayers& layers, LayerId parent) {
  std::size_t depth = 0;
  for (; parent != kUnlayered; parent = layers.nodes[parent].parent) {
    ++depth;
  }
  return depth;
}

std::optional<LayerId> AddLayerSegment(StylesheetParseState& state, LayerId parent,
                                       const RcString& name) {
  const auto key = std::pair(parent, name);
  if (!name.empty()) {
    if (const auto* existing = state.namedLayers.find(key); existing != state.namedLayers.end()) {
      return existing->second;
    }
  }
  if (state.layers.nodes.size() == Stylesheet::kMaximumLayers) {
    return std::nullopt;
  }
  const LayerId layer = static_cast<LayerId>(state.layers.nodes.size());
  state.layers.nodes.push_back({parent, name});
  if (!name.empty()) {
    state.namedLayers.tryEmplace(key, layer);
  }
  return layer;
}

std::optional<LayerId> AddLayerPath(StylesheetParseState& state, LayerId parent,
                                    const LayerPath& path) {
  const std::size_t depth = LayerDepth(state.layers, parent);
  if (std::max<std::size_t>(1, path.size()) > Stylesheet::kMaximumLayerDepth - depth) {
    return std::nullopt;
  }
  if (path.empty()) {
    return AddLayerSegment(state, parent, RcString());
  }
  for (const auto& name : path) {
    const auto layer = AddLayerSegment(state, parent, name);
    if (!layer) {
      return std::nullopt;
    }
    parent = *layer;
  }
  return parent;
}

void UndoNewLayers(StylesheetParseState& state, std::size_t checkpoint) {
  state.layers.nodes.resize(checkpoint);
  while (!state.namedLayers.empty() && state.namedLayers.back().second >= checkpoint) {
    state.namedLayers.popBack();
  }
}

void WarnLayerLimit(const AtRule& atRule, ParseWarningSink& warningSink) {
  WarnAt(atRule, warningSink, "CSS cascade layer limit exceeded; this rule is ignored");
}

/// Record the media query list of \p atRule, returning its identity. The list is dropped and \p
/// parent returned if it always matches. The limits on rules bound the number of conditions.
ConditionId AddCondition(const AtRule& atRule, std::span<const ComponentValue> query,
                         ConditionId parent, StylesheetParseState& state,
                         ParseWarningSink& warningSink) {
  query = TrimLayerWhitespace(query);
  if (query.empty() || (query.size() == 1 && IsNamedComponent(query.front(), "all") &&
                        query.front().isToken<Token::Ident>())) {
    return parent;
  }
  if (EvaluateMediaQueryList(query, state.options.media).hasUnknownPart) {
    WarnAt(atRule, warningSink,
           "CSS media query has an invalid or unsupported part, which never matches");
  }
  UTILS_RELEASE_ASSERT(state.conditions.size() < kUnconditional);
  state.conditions.push_back({.parent = parent, .query = {query.begin(), query.end()}});
  return static_cast<ConditionId>(state.conditions.size() - 1);
}

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute pop
#endif

void HandleImportRule(const AtRule& atRule, StylesheetParseState& state,
                      ParseWarningSink& warningSink) {
  state.securityStats.hasImportRule = true;
  if (!state.importsAllowed) {
    WarnAt(atRule, warningSink, "CSS @import must precede all other rules; this import is ignored");
    return;
  }
  ParsedImportPrelude parsed = ParseImportPrelude(atRule, state.options.supportsDeclaration);
  state.sawImport |= parsed.kind != ImportPreludeKind::Invalid;
  if (parsed.kind != ImportPreludeKind::Retained) {
    if (const char* reason = InvalidImportReason(parsed.kind)) {
      WarnAt(atRule, warningSink, reason);
    }
    return;
  }
  LayerId layer = kUnlayered;
  if (parsed.layer) {
    const auto checkpoint = state.layers.nodes.size();
    if (const auto id = AddLayerPath(state, kUnlayered, *parsed.layer)) {
      layer = *id;
    } else {
      UndoNewLayers(state, checkpoint);
      WarnLayerLimit(atRule, warningSink);
      return;
    }
  }
  if (!state.layers.nodes.empty()) {
    RecordLayerEvent(state,
                     {LayerEvent::Kind::Import, static_cast<std::uint32_t>(state.imports.size())});
  }
  state.imports.push_back(ImportRule{
      .url = std::move(parsed.url),
      .sourceOffset = atRule.sourceOffset,
      .layer = layer,
      .condition = AddCondition(atRule, parsed.media, kUnconditional, state, warningSink)});
}

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

SimpleBlock* CurlyBlock(ComponentValue& value) {
  auto* block = std::get_if<SimpleBlock>(&value.value);
  return block && block->associatedToken == Token::indexOf<Token::CurlyBracket>() ? block : nullptr;
}

AtRule TakeNestedAtRule(std::span<ComponentValue> values, std::size_t& index,
                        const Token::AtKeyword& keyword) {
  AtRule rule(keyword.value);
  rule.sourceOffset = values[index++].sourceOffset();
  while (index < values.size()) {
    auto& component = values[index++];
    if (component.isToken<Token::Semicolon>()) {
      break;
    }
    if (auto* block = CurlyBlock(component)) {
      rule.block = std::move(*block);
      break;
    }
    rule.prelude.push_back(std::move(component));
  }
  return rule;
}

std::optional<QualifiedRule> TakeNestedQualifiedRule(std::span<ComponentValue> values,
                                                     std::size_t& index) {
  std::vector<ComponentValue> prelude;
  while (index < values.size()) {
    auto& component = values[index++];
    if (auto* block = CurlyBlock(component)) {
      return QualifiedRule(std::move(prelude), std::move(*block));
    }
    prelude.push_back(std::move(component));
  }
  return std::nullopt;
}

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute pop
#endif

void HandleRule(std::string_view source, Rule& rule, StylesheetParseState& state,
                ParseWarningSink& warningSink, RuleContext context);

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

void HandleNestedRules(std::string_view source, SimpleBlock& block, StylesheetParseState& state,
                       ParseWarningSink& warningSink, RuleContext context) {
  std::span<ComponentValue> values(block.values);
  for (std::size_t i = 0; i < values.size() && !state.securityStats.rejected;) {
    if (IsWhitespaceComponent(values[i])) {
      ++i;
      continue;
    }
    if (state.nestedRulesRemaining == 0) {
      state.securityStats.rejected = true;
      return;
    }
    --state.nestedRulesRemaining;
    if (const auto* keyword = values[i].tryGetToken<Token::AtKeyword>()) {
      Rule rule(TakeNestedAtRule(values, i, *keyword));
      HandleRule(source, rule, state, warningSink, context);
    } else if (auto qualified = TakeNestedQualifiedRule(values, i)) {
      Rule rule(std::move(*qualified));
      HandleRule(source, rule, state, warningSink, context);
    }
  }
}

std::optional<std::vector<LayerPath>> ParseLayerRuleNames(const AtRule& rule) {
  if (!rule.block) {
    return ParseLayerNames(rule.prelude);
  }
  if (TrimLayerWhitespace(rule.prelude).empty()) {
    return std::vector<LayerPath>(1);
  }
  auto path = ParseLayerPath(rule.prelude);
  if (!path) {
    return std::nullopt;
  }
  std::vector<LayerPath> names;
  names.push_back(std::move(*path));
  return names;
}

std::optional<std::vector<LayerId>> AddLayerDeclaration(StylesheetParseState& state, LayerId parent,
                                                        std::span<const LayerPath> names) {
  const std::size_t checkpoint = state.layers.nodes.size();
  std::vector<LayerId> ids;
  for (const auto& path : names) {
    const auto layer = AddLayerPath(state, parent, path);
    if (!layer) {
      UndoNewLayers(state, checkpoint);
      return std::nullopt;
    }
    ids.push_back(*layer);
  }
  return ids;
}

void HandleLayerRule(std::string_view source, AtRule& rule, StylesheetParseState& state,
                     ParseWarningSink& warningSink, RuleContext context) {
  const auto names = ParseLayerRuleNames(rule);
  if (!names) {
    WarnAt(rule, warningSink, "Invalid CSS cascade layer name");
    return;
  }
  if (rule.block || state.sawImport) {
    state.importsAllowed = false;
  }
  if (rule.block) {
    state.namespacesAllowed = false;
  }
  const auto ids = AddLayerDeclaration(state, context.layer, *names);
  if (!ids) {
    WarnLayerLimit(rule, warningSink);
    return;
  }
  const auto kind = rule.block ? LayerEvent::Kind::Block : LayerEvent::Kind::Statement;
  for (LayerId layer : *ids) {
    RecordLayerEvent(state, {kind, layer, context.condition});
  }
  if (rule.block) {
    HandleNestedRules(source, *rule.block, state, warningSink, {ids->front(), context.condition});
  }
}

void HandleMediaRule(std::string_view source, AtRule& rule, StylesheetParseState& state,
                     ParseWarningSink& warningSink, RuleContext context) {
  state.securityStats.hasConditionalRule = true;
  if (!rule.block) {
    return;
  }
  state.importsAllowed = false;
  state.namespacesAllowed = false;
  context.condition = AddCondition(rule, rule.prelude, context.condition, state, warningSink);
  HandleNestedRules(source, *rule.block, state, warningSink, context);
}

void HandleSupportsRule(std::string_view source, AtRule& rule, StylesheetParseState& state,
                        ParseWarningSink& warningSink, RuleContext context) {
  state.securityStats.hasConditionalRule = true;
  if (!rule.block) {
    return;
  }
  const auto supported = EvaluateSupportsCondition(rule.prelude, state.options.supportsDeclaration);
  if (!supported) {
    WarnAt(rule, warningSink, "Invalid CSS @supports condition; this rule is ignored");
    return;
  }
  state.importsAllowed = false;
  state.namespacesAllowed = false;
  if (*supported) {
    HandleNestedRules(source, *rule.block, state, warningSink, context);
  }
}

void HandleFontFaceRule(AtRule& rule, StylesheetParseState& state, RuleContext context) {
  auto fontFace = ParseFontFaceRule(rule, state.securityStats);
  if (!fontFace) {
    return;
  }
  auto& faceLayers = state.layers.fontFaceLayers;
  if (!faceLayers.empty() || context.layer != kUnlayered) {
    faceLayers.resize(state.fontFaces.size(), kUnlayered);
    faceLayers.push_back(context.layer);
  }
  state.fontFaces.push_back(std::move(*fontFace));
  state.fontFaceConditions.push_back(context.condition);
  state.namespacesAllowed = false;
  ++state.securityStats.rules;
}

void SkipWhitespaceComponents(std::span<const ComponentValue> values, std::size_t& index) {
  while (index < values.size() && IsWhitespaceComponent(values[index])) {
    ++index;
  }
}

std::optional<RcString> ExtractUrlFunctionString(const Function& fn) {
  std::size_t index = 0;
  SkipWhitespaceComponents(fn.values, index);
  if (index >= fn.values.size() || !fn.values[index].isToken<Token::String>()) {
    return std::nullopt;
  }
  const RcString uri = fn.values[index].get<Token>().get<Token::String>().value;
  ++index;
  SkipWhitespaceComponents(fn.values, index);
  return index == fn.values.size() ? std::optional<RcString>(uri) : std::nullopt;
}

std::optional<RcString> ExtractNamespaceUri(const ComponentValue& value) {
  if (value.isToken<Token::String>()) {
    return value.get<Token>().get<Token::String>().value;
  }
  if (value.isToken<Token::Url>()) {
    return value.get<Token>().get<Token::Url>().value;
  }
  if (const auto* fn = std::get_if<Function>(&value.value); fn && fn->name.equalsLowercase("url")) {
    return ExtractUrlFunctionString(*fn);
  }
  return std::nullopt;
}

struct ParsedNamespacePrelude {
  std::optional<RcString> prefix;
  RcString uri;
};

std::optional<ParsedNamespacePrelude> ParseNamespacePrelude(const AtRule& atRule,
                                                            ParseWarningSink& warningSink) {
  std::size_t index = 0;
  SkipWhitespaceComponents(atRule.prelude, index);
  if (index >= atRule.prelude.size()) {
    WarnAt(atRule, warningSink, "Invalid CSS @namespace rule; missing namespace URI");
    return std::nullopt;
  }
  std::optional<RcString> prefix;
  if (atRule.prelude[index].isToken<Token::Ident>()) {
    prefix = atRule.prelude[index].get<Token>().get<Token::Ident>().value;
    ++index;
    SkipWhitespaceComponents(atRule.prelude, index);
    if (index >= atRule.prelude.size()) {
      WarnAt(atRule, warningSink, "Invalid CSS @namespace rule; missing namespace URI");
      return std::nullopt;
    }
  }
  std::optional<RcString> uri = ExtractNamespaceUri(atRule.prelude[index]);
  if (!uri.has_value()) {
    WarnAt(atRule, warningSink, "Invalid CSS @namespace rule; expected string or url()");
    return std::nullopt;
  }
  ++index;
  SkipWhitespaceComponents(atRule.prelude, index);
  if (index != atRule.prelude.size()) {
    WarnAt(atRule, warningSink, "Invalid CSS @namespace rule; unexpected trailing tokens");
    return std::nullopt;
  }
  return ParsedNamespacePrelude{std::move(prefix), std::move(*uri)};
}

void StoreNamespaceDeclaration(const AtRule& atRule, ParsedNamespacePrelude prelude,
                               StylesheetParseState& state, ParseWarningSink& warningSink) {
  constexpr std::size_t kMaximumNamespaceDeclarations = 256;
  if (!prelude.prefix.has_value()) {
    state.defaultNamespace = std::move(prelude.uri);
    return;
  }
  if (state.namespacePrefixes.size() >= kMaximumNamespaceDeclarations &&
      state.namespacePrefixes.find(*prelude.prefix) == state.namespacePrefixes.end()) {
    WarnAt(atRule, warningSink, "CSS @namespace declaration limit exceeded");
    return;
  }
  state.namespacePrefixes.insertOrAssign(*prelude.prefix, std::move(prelude.uri));
}

void HandleNamespaceRule(AtRule& atRule, StylesheetParseState& state,
                         ParseWarningSink& warningSink) {
  state.securityStats.hasNamespaceRule = true;
  if (atRule.block.has_value()) {
    WarnAt(atRule, warningSink, "Invalid CSS @namespace rule; unexpected block");
    return;
  }
  state.importsAllowed = false;
  if (!state.namespacesAllowed) {
    WarnAt(atRule, warningSink, "CSS @namespace rule must precede style rules");
    return;
  }
  if (auto prelude = ParseNamespacePrelude(atRule, warningSink)) {
    StoreNamespaceDeclaration(atRule, std::move(*prelude), state, warningSink);
  }
}

bool HasTypeOrNestingSelector(const CompoundSelector& compound) {
  for (const CompoundSelector::Entry& simple : compound.entries) {
    if (std::holds_alternative<TypeSelector>(simple) ||
        std::holds_alternative<NestingSelector>(simple)) {
      return true;
    }
  }
  return false;
}

bool IsSubjectNamespaceExemptPseudo(const PseudoClassSelector& pseudo) {
  return pseudo.ident.equalsLowercase("is") || pseudo.ident.equalsLowercase("where") ||
         pseudo.ident.equalsLowercase("not");
}

bool ResolveComplexSelectorNamespaces(ComplexSelector& complex, const StylesheetParseState& state,
                                      bool exemptSubjectDefaultNamespace = false);

bool ResolveSelectorNamespaces(Selector& selector, const StylesheetParseState& state,
                               bool exemptSubjectDefaultNamespace = false) {
  for (ComplexSelector& complex : selector.entries) {
    if (!ResolveComplexSelectorNamespaces(complex, state, exemptSubjectDefaultNamespace)) {
      return false;
    }
  }
  return true;
}

bool ResolveTypeSelectorNamespace(TypeSelector& type, const StylesheetParseState& state) {
  switch (type.namespaceMatch) {
    case TypeNamespaceMatch::Unprefixed:
      if (state.defaultNamespace.has_value()) {
        type.namespaceUri = *state.defaultNamespace;
      }
      return true;
    case TypeNamespaceMatch::None: type.namespaceUri = RcString(""); return true;
    case TypeNamespaceMatch::Any: return true;
    case TypeNamespaceMatch::Prefixed: {
      if (const auto* found = state.namespacePrefixes.find(type.matcher.namespacePrefix);
          found != state.namespacePrefixes.end()) {
        type.namespaceUri = found->second;
        return true;
      }
      return false;
    }
  }
  return false;
}

bool ResolveAttributeSelectorNamespace(AttributeSelector& attribute,
                                       const StylesheetParseState& state) {
  const RcString& prefix = attribute.name.name.namespacePrefix;
  if (prefix.empty() || prefix == "*") {
    return true;
  }
  if (const auto* found = state.namespacePrefixes.find(prefix);
      found != state.namespacePrefixes.end()) {
    attribute.namespaceUri = found->second;
    return true;
  }
  return false;
}

bool ResolvePseudoClassSelectorNamespace(PseudoClassSelector& pseudo,
                                         const StylesheetParseState& state) {
  if (!pseudo.selector) {
    return true;
  }
  const bool exemptSubject = IsSubjectNamespaceExemptPseudo(pseudo);
  const bool isForgiving =
      pseudo.ident.equalsLowercase("is") || pseudo.ident.equalsLowercase("where");
  if (isForgiving) {
    std::erase_if(pseudo.selector->entries, [&](ComplexSelector& nested) {
      return !ResolveComplexSelectorNamespaces(nested, state, exemptSubject);
    });
    return true;
  }
  return ResolveSelectorNamespaces(*pseudo.selector, state, exemptSubject);
}

bool ResolveSimpleSelectorNamespaces(CompoundSelector::Entry& simple,
                                     const StylesheetParseState& state) {
  if (auto* type = std::get_if<TypeSelector>(&simple)) {
    return ResolveTypeSelectorNamespace(*type, state);
  }
  if (auto* attribute = std::get_if<AttributeSelector>(&simple)) {
    return ResolveAttributeSelectorNamespace(*attribute, state);
  }
  if (auto* pseudo = std::get_if<PseudoClassSelector>(&simple)) {
    return ResolvePseudoClassSelectorNamespace(*pseudo, state);
  }
  return true;
}

bool ResolveComplexSelectorNamespaces(ComplexSelector& complex, const StylesheetParseState& state,
                                      bool exemptSubjectDefaultNamespace) {
  for (std::size_t i = 0; i < complex.entries.size(); ++i) {
    CompoundSelector& compound = complex.entries[i].compoundSelector;
    for (CompoundSelector::Entry& simple : compound.entries) {
      if (!ResolveSimpleSelectorNamespaces(simple, state)) {
        return false;
      }
    }
    const bool isSubject = i + 1 == complex.entries.size();
    if (state.defaultNamespace.has_value() && !(exemptSubjectDefaultNamespace && isSubject) &&
        !HasTypeOrNestingSelector(compound)) {
      TypeSelector implicitUniversal(xml::XMLQualifiedName(RcString(""), RcString("*")),
                                     TypeNamespaceMatch::Unprefixed);
      implicitUniversal.namespaceUri = *state.defaultNamespace;
      compound.entries.insert(compound.entries.begin(), std::move(implicitUniversal));
    }
  }
  return true;
}

void HandleAtRule(std::string_view source, AtRule& atRule, StylesheetParseState& state,
                  ParseWarningSink& warningSink, RuleContext context) {
  if (atRule.name.equalsLowercase("import")) {
    HandleImportRule(atRule, state, warningSink);
  } else if (atRule.name.equalsLowercase("namespace")) {
    HandleNamespaceRule(atRule, state, warningSink);
  } else if (atRule.name.equalsLowercase("layer")) {
    HandleLayerRule(source, atRule, state, warningSink, context);
  } else if (atRule.name.equalsLowercase("media")) {
    HandleMediaRule(source, atRule, state, warningSink, context);
  } else if (atRule.name.equalsLowercase("supports")) {
    HandleSupportsRule(source, atRule, state, warningSink, context);
  } else {
    if (AtRuleEndsImportSection(atRule)) {
      state.importsAllowed = false;
    }
    HandleFontFaceRule(atRule, state, context);
  }
}

void HandleStyleBlockContents(std::string_view source, const Selector& selector, SimpleBlock& block,
                              const QualifiedRule* sourceRule, StylesheetParseState& state,
                              ParseWarningSink& warningSink, RuleContext context);

void EmitStyleDeclarations(std::string_view source, const Selector& selector,
                           std::vector<Declaration>& pendingDeclarations,
                           const QualifiedRule* sourceRule, bool& emittedFirst,
                           StylesheetParseState& state, RuleContext context) {
  if (pendingDeclarations.empty()) {
    return;
  }
  if (!ChargeDeclarations(state.securityStats, {}, pendingDeclarations.size())) {
    pendingDeclarations.clear();
    return;
  }
  SelectorRule selectorRule;
  selectorRule.selector = selector;
  selectorRule.declarations = std::move(pendingDeclarations);
  pendingDeclarations.clear();
  selectorRule.layer = context.layer;
  selectorRule.condition = context.condition;
  if (sourceRule != nullptr && !emittedFirst) {
    PopulateSelectorRuleSourceRanges(source, *sourceRule, &selectorRule);
    emittedFirst = true;
  }
  state.selectorRules.push_back(std::move(selectorRule));
  ++state.securityStats.rules;
}

void HandleNestedStyleMediaRule(std::string_view source, const Selector& parentSelector,
                                AtRule& rule, StylesheetParseState& state,
                                ParseWarningSink& warningSink, RuleContext context) {
  state.securityStats.hasConditionalRule = true;
  if (!rule.block) {
    return;
  }
  RuleContext childContext = context;
  childContext.condition = AddCondition(rule, rule.prelude, context.condition, state, warningSink);
  childContext.nestingDepth = context.nestingDepth + 1;
  HandleStyleBlockContents(source, parentSelector, *rule.block, nullptr, state, warningSink,
                           childContext);
}

void HandleNestedStyleSupportsRule(std::string_view source, const Selector& parentSelector,
                                   AtRule& rule, StylesheetParseState& state,
                                   ParseWarningSink& warningSink, RuleContext context) {
  state.securityStats.hasConditionalRule = true;
  if (!rule.block) {
    return;
  }
  const auto supported = EvaluateSupportsCondition(rule.prelude, state.options.supportsDeclaration);
  if (!supported) {
    WarnAt(rule, warningSink, "Invalid CSS @supports condition; this rule is ignored");
    return;
  }
  if (*supported) {
    RuleContext childContext = context;
    childContext.nestingDepth = context.nestingDepth + 1;
    HandleStyleBlockContents(source, parentSelector, *rule.block, nullptr, state, warningSink,
                             childContext);
  }
}

void HandleNestedStyleLayerRule(std::string_view source, const Selector& parentSelector,
                                AtRule& rule, StylesheetParseState& state,
                                ParseWarningSink& warningSink, RuleContext context) {
  const auto names = ParseLayerRuleNames(rule);
  if (!names) {
    WarnAt(rule, warningSink, "Invalid CSS cascade layer name");
    return;
  }
  const auto ids = AddLayerDeclaration(state, context.layer, *names);
  if (!ids) {
    WarnLayerLimit(rule, warningSink);
    return;
  }
  const auto kind = rule.block ? LayerEvent::Kind::Block : LayerEvent::Kind::Statement;
  for (LayerId layer : *ids) {
    RecordLayerEvent(state, {kind, layer, context.condition});
  }
  if (rule.block) {
    HandleStyleBlockContents(source, parentSelector, *rule.block, nullptr, state, warningSink,
                             {ids->front(), context.condition, context.nestingDepth + 1});
  }
}

void HandleNestedStyleAtRule(std::string_view source, const Selector& parentSelector, AtRule& rule,
                             StylesheetParseState& state, ParseWarningSink& warningSink,
                             RuleContext context) {
  if (rule.name.equalsLowercase("media")) {
    HandleNestedStyleMediaRule(source, parentSelector, rule, state, warningSink, context);
  } else if (rule.name.equalsLowercase("supports")) {
    HandleNestedStyleSupportsRule(source, parentSelector, rule, state, warningSink, context);
  } else if (rule.name.equalsLowercase("layer")) {
    HandleNestedStyleLayerRule(source, parentSelector, rule, state, warningSink, context);
  }
}

bool ConsumeNestedRuleBudget(StylesheetParseState& state, RuleContext context) {
  if (state.nestedRulesRemaining == 0 ||
      context.nestingDepth + 1 >= Stylesheet::kMaximumNestingDepth) {
    state.securityStats.rejected = true;
    return false;
  }
  --state.nestedRulesRemaining;
  return true;
}

void EmitPlainStyleRule(std::string_view source, const Selector& selector,
                        std::vector<BlockContentsItem>& items,
                        const DeclarationListParser::SecurityStats& declarationStats,
                        const QualifiedRule& sourceRule, StylesheetParseState& state,
                        RuleContext context) {
  std::vector<Declaration> declarations;
  declarations.reserve(items.size());
  for (BlockContentsItem& item : items) {
    declarations.push_back(std::move(std::get<Declaration>(item.value)));
  }
  if (!ChargeDeclarations(state.securityStats, declarationStats, declarations.size())) {
    return;
  }
  SelectorRule selectorRule;
  selectorRule.selector = selector;
  selectorRule.declarations = std::move(declarations);
  selectorRule.layer = context.layer;
  selectorRule.condition = context.condition;
  PopulateSelectorRuleSourceRanges(source, sourceRule, &selectorRule);
  state.selectorRules.push_back(std::move(selectorRule));
  ++state.securityStats.rules;
}

void HandleNestedQualifiedRule(std::string_view source, const Selector& parentSelector,
                               QualifiedRule& nestedQualified, StylesheetParseState& state,
                               ParseWarningSink& warningSink, RuleContext context) {
  if (!ConsumeNestedRuleBudget(state, context)) {
    return;
  }
  auto nestedSelector = SelectorParser::ParseRelativeComponents(nestedQualified.prelude);
  if (nestedSelector.hasError()) {
    warningSink.add(std::move(nestedSelector.error()));
    return;
  }
  if (!ResolveSelectorNamespaces(nestedSelector.result(), state)) {
    const FileOffset offset = nestedQualified.prelude.empty()
                                  ? nestedQualified.block.sourceOffset
                                  : nestedQualified.prelude.front().sourceOffset();
    warningSink.add([&] {
      return ParseDiagnostic::Warning("Invalid selector: undeclared namespace prefix", offset);
    });
    return;
  }
  auto resolved = ResolveNestedSelector(nestedSelector.result(), parentSelector);
  if (!resolved) {
    state.securityStats.rejected = true;
    return;
  }
  HandleStyleBlockContents(source, *resolved, nestedQualified.block, nullptr, state, warningSink,
                           {context.layer, context.condition, context.nestingDepth + 1});
}

void DispatchNestedStyleItem(std::string_view source, const Selector& selector,
                             BlockContentsItem& item, StylesheetParseState& state,
                             ParseWarningSink& warningSink, RuleContext context) {
  if (auto* nestedQualified = std::get_if<QualifiedRule>(&item.value)) {
    HandleNestedQualifiedRule(source, selector, *nestedQualified, state, warningSink, context);
  } else if (auto* nestedAtRule = std::get_if<AtRule>(&item.value);
             nestedAtRule && ConsumeNestedRuleBudget(state, context)) {
    HandleNestedStyleAtRule(source, selector, *nestedAtRule, state, warningSink, context);
  }
}

void HandleStyleBlockContents(std::string_view source, const Selector& selector, SimpleBlock& block,
                              const QualifiedRule* sourceRule, StylesheetParseState& state,
                              ParseWarningSink& warningSink, RuleContext context) {
  DeclarationListParser::SecurityStats declarationStats;
  std::vector<BlockContentsItem> items =
      DeclarationListParser::ParseBlockContents(block.values, &declarationStats);
  if (declarationStats.rejected) {
    state.securityStats.rejected = true;
    return;
  }

  const bool hasNestedItems = std::ranges::any_of(items, [](const BlockContentsItem& item) {
    return !std::holds_alternative<Declaration>(item.value);
  });
  if (!hasNestedItems && sourceRule != nullptr) {
    EmitPlainStyleRule(source, selector, items, declarationStats, *sourceRule, state, context);
    return;
  }

  state.securityStats.hasNestedRule |= hasNestedItems;
  std::vector<Declaration> pendingDeclarations;
  bool emittedFirst = false;
  for (BlockContentsItem& item : items) {
    if (state.securityStats.rejected) {
      break;
    }
    if (auto* decl = std::get_if<Declaration>(&item.value)) {
      pendingDeclarations.push_back(std::move(*decl));
      continue;
    }
    EmitStyleDeclarations(source, selector, pendingDeclarations, sourceRule, emittedFirst, state,
                          context);
    if (!state.securityStats.rejected) {
      DispatchNestedStyleItem(source, selector, item, state, warningSink, context);
    }
  }
  EmitStyleDeclarations(source, selector, pendingDeclarations, sourceRule, emittedFirst, state,
                        context);
}

void HandleRule(std::string_view source, Rule& rule, StylesheetParseState& state,
                ParseWarningSink& warningSink, RuleContext context) {
  if (auto* qualified = std::get_if<QualifiedRule>(&rule.value)) {
    auto selectorResult = SelectorParser::ParseComponents(qualified->prelude);
    if (selectorResult.hasError()) {
      warningSink.add(std::move(selectorResult.error()));
      return;
    }
    if (!ResolveSelectorNamespaces(selectorResult.result(), state)) {
      const FileOffset offset = qualified->prelude.empty()
                                    ? qualified->block.sourceOffset
                                    : qualified->prelude.front().sourceOffset();
      warningSink.add([&] {
        return ParseDiagnostic::Warning("Invalid selector: undeclared namespace prefix", offset);
      });
      return;
    }
    state.importsAllowed = false;
    state.namespacesAllowed = false;
    HandleStyleBlockContents(source, selectorResult.result(), qualified->block, qualified, state,
                             warningSink, context);
  } else if (auto* atRule = std::get_if<AtRule>(&rule.value)) {
    HandleAtRule(source, *atRule, state, warningSink, context);
  }
}

#if defined(DONNER_APPLE_LAYER_PARSER_MINSIZE)
#pragma clang attribute pop
#undef DONNER_APPLE_LAYER_PARSER_MINSIZE
#endif

}  // namespace

namespace {

Stylesheet ParseStylesheetRules(std::string_view str, std::span<Rule> rules,
                                const RuleParser::SecurityStats& ruleStats,
                                ParseWarningSink& warningSink,
                                const StylesheetParserOptions& options) {
  StylesheetParseState state(options);
  state.securityStats.rejected = ruleStats.rejected;
  state.securityStats.componentValues = ruleStats.componentValues;
  state.securityStats.rawRules = ruleStats.rules;

  state.nestedRulesRemaining = RuleParser::kMaximumRules - rules.size();
  for (Rule& rule : rules) {
    HandleRule(str, rule, state, warningSink, RuleContext{});
    if (state.securityStats.rejected) {
      break;
    }
  }
  auto layers = state.layers.nodes.empty()
                    ? nullptr
                    : std::make_shared<const StylesheetLayers>(std::move(state.layers));
  if (state.conditions.empty()) {
    return Stylesheet(std::move(state.selectorRules), std::move(state.fontFaces),
                      std::move(state.imports), state.securityStats, std::move(layers));
  }
  auto content = std::make_shared<ConditionalStylesheetContent>();
  content->conditions = std::move(state.conditions);
  content->rules = std::move(state.selectorRules);
  content->fontFaces = std::move(state.fontFaces);
  content->fontFaceConditions = std::move(state.fontFaceConditions);
  content->imports = std::move(state.imports);
  content->layers = std::move(layers);
  Stylesheet result(std::move(content), state.securityStats);
  StylesheetParser::ApplyMediaEnvironment(result, options.media);
  return result;
}

}  // namespace

Stylesheet StylesheetParser::Parse(std::string_view str, ParseWarningSink& warningSink,
                                   const StylesheetParserOptions& options) {
  RuleParser::SecurityStats ruleStats;
  auto rules = RuleParser::ParseStylesheet(str, &ruleStats);
  return ParseStylesheetRules(str, rules, ruleStats, warningSink, options);
}

bool StylesheetParser::ApplyMediaEnvironment(Stylesheet& stylesheet,
                                             const MediaEnvironment& environment) {
  return stylesheet.selectConditions([&](std::span<const ComponentValue> query) {
    return EvaluateMediaQueryList(query, environment).matches;
  });
}

namespace {

constexpr std::size_t kMaximumEditWindowBytes = 64 * 1024;
constexpr std::size_t kMaximumEditWindowRules = 8;

struct ParsedEditWindow {
  Stylesheet stylesheet;
  std::size_t rawRules = 0;
};

constexpr std::string_view kBoundaryRule = "#boundary{}";

/// A following rule is recognized only if the tokenizer and rule parser have resynchronized.
bool HasVerifiedBoundary(std::span<const Rule> raw, std::size_t textSize) {
  if (raw.empty() || !std::ranges::all_of(raw, [](const Rule& rule) {
        return std::holds_alternative<QualifiedRule>(rule.value);
      })) {
    return false;
  }
  const auto& boundary = std::get<QualifiedRule>(raw.back().value);
  return boundary.prelude.size() == 1 &&
         ComponentSourceOffset(boundary.prelude.front()) == textSize &&
         boundary.block.sourceOffset.offset == textSize + kBoundaryRule.size() - 2;
}

std::optional<std::size_t> UpdatedCount(std::size_t total, std::size_t before, std::size_t after,
                                        std::size_t maximum) {
  if (total > maximum) {
    return std::nullopt;
  }
  if (before > after) {
    return before - after <= total ? std::optional(total - (before - after)) : std::nullopt;
  }
  return after - before <= maximum - total ? std::optional(total + (after - before)) : std::nullopt;
}

struct RuleOffsetChange {
  std::size_t from;
  std::size_t to;
  bool valid = true;

  void apply(FileOffset& value) {
    if (value.offset) {
      if (*value.offset < from ||
          *value.offset - from > std::numeric_limits<std::size_t>::max() - to) {
        valid = false;
        return;
      }
      value.offset = to + (*value.offset - from);
    }
  }

  void apply(SourceRange& range) {
    apply(range.start);
    apply(range.end);
  }

  void apply(ComponentValue& value) {
    std::visit(
        [&](auto& node) {
          if constexpr (std::is_same_v<std::remove_cvref_t<decltype(node)>, Token>) {
            auto offset = node.offset();
            apply(offset);
            node.setSourceOffset(*offset.offset);
          } else {
            apply(node.sourceOffset);
            for (auto& child : node.values) {
              apply(child);
            }
          }
        },
        value.value);
  }

  void applySelector(Selector& selector) {
    for (auto& chain : selector.entries) {
      for (auto& entry : chain.entries) {
        for (auto& simple : entry.compoundSelector.entries) {
          applyPseudo(simple);
        }
      }
    }
  }

  void applyPseudo(CompoundSelector::Entry& simple) {
    if (auto* pseudo = std::get_if<PseudoClassSelector>(&simple)) {
      applyArguments(pseudo->argsIfFunction);
      if (pseudo->selector) {
        applySelector(*pseudo->selector);
      }
    } else if (auto* pseudo = std::get_if<PseudoElementSelector>(&simple)) {
      applyArguments(pseudo->argsIfFunction);
    }
  }

  void applyArguments(std::optional<std::vector<ComponentValue>>& values) {
    if (values) {
      for (auto& value : *values) {
        apply(value);
      }
    }
  }

  void apply(SelectorRule& rule) {
    if (from == to) {
      return;
    }
    applySelector(rule.selector);
    apply(rule.ruleSourceRange);
    apply(rule.selectorSourceRange);
    for (auto& range : rule.selectorEntrySourceRanges) {
      apply(range);
    }
    for (auto& declaration : rule.declarations) {
      apply(declaration.sourceOffset);
      apply(declaration.sourceRange);
      for (auto& value : declaration.values) {
        apply(value);
      }
    }
  }
};

bool ReanchorQualifiedEditRules(std::span<Rule> raw, std::size_t start) {
  RuleOffsetChange anchor{0, start};
  for (auto& rule : raw) {
    auto& qualified = std::get<QualifiedRule>(rule.value);
    for (auto& value : qualified.prelude) {
      anchor.apply(value);
    }
    anchor.apply(qualified.block.sourceOffset);
    for (auto& value : qualified.block.values) {
      anchor.apply(value);
    }
  }
  return anchor.valid;
}

std::optional<ParsedEditWindow> ParseEditWindow(std::string_view source, std::size_t start,
                                                std::size_t end) {
  const std::string_view text = source.substr(start, end - start);
  if (text.size() > kMaximumEditWindowBytes || text.starts_with("@charset")) {
    return std::nullopt;
  }
  std::string withBoundary(text);
  withBoundary.append(kBoundaryRule);
  RuleParser::SecurityStats stats;
  auto raw = RuleParser::ParseStylesheet(withBoundary, &stats);
  if (stats.rejected || !HasVerifiedBoundary(raw, text.size())) {
    return std::nullopt;
  }
  raw.pop_back();
  const std::size_t count = raw.size();
  if (!ReanchorQualifiedEditRules(raw, start)) {
    return std::nullopt;
  }
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  // Compute typed source ranges with the same complete source view as the full parser.
  // The window holds only qualified rules, which no option affects.
  Stylesheet parsed = ParseStylesheetRules(source, raw, stats, warnings, {});
  if (parsed.securityStats().rejected || parsed.rules().size() != count) {
    return std::nullopt;
  }
  for (const auto& rule : parsed.rules()) {
    if (!rule.ruleSourceRange.end.offset || *rule.ruleSourceRange.end.offset > end) {
      return std::nullopt;
    }
  }
  return ParsedEditWindow{std::move(parsed), count};
}

struct RuleWindow {
  std::size_t first;
  std::size_t last;
  std::size_t start;
  std::size_t end;
};

bool HasVerifiedRuleRanges(std::span<const SelectorRule> rules) {
  std::size_t previousEnd = 0;
  for (const auto& rule : rules) {
    const auto& range = rule.ruleSourceRange;
    if (!range.start.offset || !range.end.offset || *range.start.offset < previousEnd ||
        *range.end.offset <= *range.start.offset) {
      return false;
    }
    previousEnd = *range.end.offset;
  }
  return true;
}

std::optional<RuleWindow> LocateEditWindow(std::span<const SelectorRule> rules, std::size_t start,
                                           std::size_t end) {
  if (rules.empty() || !HasVerifiedRuleRanges(rules)) {
    return std::nullopt;
  }
  std::size_t first = 0;
  while (first + 1 < rules.size() && *rules[first].ruleSourceRange.end.offset < start) {
    ++first;
  }
  if (first && start <= *rules[first].ruleSourceRange.start.offset) {
    --first;
  }
  std::size_t last = first;
  while (last + 1 < rules.size() && end > *rules[last].ruleSourceRange.end.offset) {
    ++last;
  }
  const std::size_t ruleStart = *rules[first].ruleSourceRange.start.offset;
  // A prefix edit may be inside a comment. Begin at the sheet boundary until a retained rule
  // provides a verified token boundary.
  return RuleWindow{first, last, start < ruleStart ? 0 : ruleStart,
                    std::max(end, *rules[last].ruleSourceRange.end.offset)};
}

bool MatchesOldBoundaries(const ParsedEditWindow& before, std::span<const SelectorRule> previous) {
  const auto rules = before.stylesheet.rules();
  if (before.rawRules != previous.size() || rules.size() != previous.size()) {
    return false;
  }
  for (std::size_t i = 0; i < previous.size(); ++i) {
    if (rules[i].blockClosedAtEof != previous[i].blockClosedAtEof ||
        rules[i].ruleSourceRange != previous[i].ruleSourceRange ||
        rules[i].selectorSourceRange != previous[i].selectorSourceRange ||
        rules[i].selectorEntrySourceRanges != previous[i].selectorEntrySourceRanges ||
        rules[i].declarations != previous[i].declarations) {
      return false;
    }
  }
  return true;
}

std::optional<Stylesheet> SpliceEditWindow(const Stylesheet& old, RuleWindow window,
                                           const ParsedEditWindow& before, ParsedEditWindow after,
                                           std::size_t newEnd) {
  const auto& oldStats = old.securityStats();
  const auto rawCount =
      UpdatedCount(oldStats.rawRules, before.rawRules, after.rawRules, RuleParser::kMaximumRules);
  // At the raw-rule limit, a full parse can still reject trailing input, including trivia.
  if (!rawCount || *rawCount == RuleParser::kMaximumRules) {
    return std::nullopt;
  }
  const auto& beforeStats = before.stylesheet.securityStats();
  const auto& afterStats = after.stylesheet.securityStats();
  const auto declarations = UpdatedCount(oldStats.declarations, beforeStats.declarations,
                                         afterStats.declarations, Stylesheet::kMaximumDeclarations);
  const auto components =
      UpdatedCount(oldStats.componentValues, beforeStats.componentValues,
                   afterStats.componentValues, RuleParser::kMaximumComponentValues);
  if (!declarations || !components) {
    return std::nullopt;
  }
  const auto oldRules = old.rules();
  std::vector<SelectorRule> rules;
  rules.reserve(oldRules.size() - (window.last + 1 - window.first) +
                after.stylesheet.rules().size());
  rules.insert(rules.end(), oldRules.begin(), oldRules.begin() + window.first);
  rules.insert(rules.end(), after.stylesheet.rules().begin(), after.stylesheet.rules().end());
  for (const auto& unchanged : oldRules.subspan(window.last + 1)) {
    RuleOffsetChange relocation{window.end, newEnd};
    relocation.apply(rules.emplace_back(unchanged));
    if (!relocation.valid) {
      return std::nullopt;
    }
  }
  const Stylesheet::SecurityStats stats{.rules = rules.size(),
                                        .declarations = *declarations,
                                        .componentValues = *components,
                                        .rawRules = *rawCount};
  return Stylesheet(std::move(rules), {}, stats);
}

bool IsWholeTextEdit(std::string_view before, std::string_view after,
                     StylesheetParser::TextEdit edit) {
  return edit.offset <= before.size() && edit.offset <= after.size() &&
         edit.removedLength <= before.size() - edit.offset &&
         edit.insertedLength <= after.size() - edit.offset &&
         before.substr(0, edit.offset) == after.substr(0, edit.offset) &&
         before.substr(edit.offset + edit.removedLength) ==
             after.substr(edit.offset + edit.insertedLength);
}

bool CanReparseQualifiedEdit(const Stylesheet& old, std::string_view before, std::string_view after,
                             StylesheetParser::TextEdit edit) {
  return !old.securityStats().rejected && !old.securityStats().hasImportRule &&
         !old.securityStats().hasConditionalRule && !old.securityStats().hasNestedRule &&
         !old.securityStats().hasNamespaceRule && !old.layers() && old.imports().empty() &&
         old.fontFaces().empty() && !before.starts_with("@charset") &&
         !after.starts_with("@charset") && IsWholeTextEdit(before, after, edit);
}

std::optional<std::size_t> VerifiedWindowEnd(std::span<const SelectorRule> rules, RuleWindow window,
                                             std::size_t requiredEnd, std::size_t textSize) {
  auto end = rules[window.last].ruleSourceRange.end.offset;
  if (end && window.last + 1 == rules.size()) {
    *end = std::max(*end, requiredEnd);
  }
  if (!end || *end < requiredEnd || *end > textSize || *end < window.start ||
      *end - window.start > kMaximumEditWindowBytes) {
    return std::nullopt;
  }
  return end;
}

}  // namespace

std::optional<Stylesheet> StylesheetParser::TryReparseTextEdit(const Stylesheet& old,
                                                               std::string_view before,
                                                               std::string_view after,
                                                               TextEdit edit,
                                                               EditedRuleWindow* changed) {
  if (!CanReparseQualifiedEdit(old, before, after, edit)) {
    return std::nullopt;
  }
  const auto rules = old.rules();
  auto found = LocateEditWindow(rules, edit.offset, edit.offset + edit.removedLength);
  if (!found) {
    return std::nullopt;
  }
  RuleWindow window = *found;
  while (window.last < rules.size() && window.last - window.first < kMaximumEditWindowRules) {
    const auto end =
        VerifiedWindowEnd(rules, window, edit.offset + edit.removedLength, before.size());
    if (!end) {
      return std::nullopt;
    }
    window.end = *end;
    const std::size_t newEnd = window.end - edit.removedLength + edit.insertedLength;
    const auto replacement = ParseEditWindow(after, window.start, newEnd);
    if (replacement) {
      const auto previous = ParseEditWindow(before, window.start, window.end);
      if (!previous ||
          !MatchesOldBoundaries(*previous,
                                rules.subspan(window.first, window.last + 1 - window.first))) {
        return std::nullopt;
      }
      auto updated = SpliceEditWindow(old, window, *previous, *replacement, newEnd);
      if (updated && changed) {
        *changed = {window.first, window.last - window.first + 1, window.first,
                    replacement->stylesheet.rules().size()};
      }
      return updated;
    }
    ++window.last;
  }
  return std::nullopt;
}

}  // namespace donner::css::parser
