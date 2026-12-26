#include "donner/css/Declaration.h"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

#include "donner/base/StringUtils.h"
#include "donner/base/VectorMap.h"

namespace donner::css {

RcString NormalizePropertyName(RcString name) {
  const std::string_view view(name);
  if (view.starts_with("--") ||
      std::ranges::none_of(view, [](char ch) { return StringUtils::ToLowerAscii(ch) != ch; })) {
    return name;
  }
  return RcString(StringUtils::ToLowerAscii(view));
}

DeclarationOrAtRule::DeclarationOrAtRule(DeclarationOrAtRule::Type&& value)
    : value(std::move(value)) {}

bool DeclarationOrAtRule::operator==(const DeclarationOrAtRule& other) const {
  return value == other.value;
}

namespace {
std::optional<SourceRange> AuthoredSpan(FileOffset origin, std::size_t begin, std::size_t end) {
  if (!origin.offset || !end || begin > end ||
      end > std::numeric_limits<std::size_t>::max() - *origin.offset) {
    return std::nullopt;
  }
  return SourceRange{FileOffset::Offset(*origin.offset + begin),
                     FileOffset::Offset(*origin.offset + end)};
}
}  // namespace

std::optional<SourceRange> Declaration::authoredNameRange() const {
  return AuthoredSpan(sourceOffset, 0, nameSourceByteLength);
}
std::optional<SourceRange> Declaration::authoredDeclarationRange() const {
  return AuthoredSpan(sourceOffset, 0, authored.end);
}
std::optional<SourceRange> Declaration::authoredPriorityRange() const {
  return important && authored.importantStart
             ? AuthoredSpan(sourceOffset, authored.importantStart, authored.end)
             : std::nullopt;
}
std::optional<SourceRange> Declaration::authoredValueRange() const {
  if (!authored.end) {
    return std::nullopt;
  }
  if (values.empty()) {
    return AuthoredSpan(sourceOffset, authored.colonEnd, authored.colonEnd);
  }
  const auto begin = values.front().authoredRange();
  const auto end = values.back().authoredRange();
  if (!begin || !end) {
    return std::nullopt;
  }
  return SourceRange{begin->start, end->end};
}

std::string Declaration::toCssText() const {
  std::string result = std::string(name) + ":";
  for (size_t i = 0; i < values.size(); ++i) {
    const std::string text = values[i].toCssText();
    // Ensure there's a space after the colon if the first value doesn't start with whitespace.
    if (i == 0 && !text.empty() && text[0] != ' ') {
      result += ' ';
    }
    result += text;
  }
  if (important) {
    result += " !important";
  }
  return result;
}

std::ostream& operator<<(std::ostream& os, const Declaration& declaration) {
  os << "  " << declaration.name << ":";
  for (const auto& value : declaration.values) {
    os << " " << value;
  }
  if (declaration.important) {
    os << " !important";
  }
  return os;
}

namespace {

bool ReplacesStyleDeclaration(const Declaration& previous, const Declaration& next) {
  const bool respectsImportance = std::string_view(next.name).starts_with("--") ||
                                  next.variableReferences == VariableReferences::Valid ||
                                  previous.variableReferences == VariableReferences::Valid;
  return next.important || !previous.important || !respectsImportance;
}

using StyleUpdateIndex = VectorMap<RcString, size_t>;

StyleUpdateIndex SelectStyleUpdates(std::span<const Declaration> updates) {
  StyleUpdateIndex updateIndexByName;
  updateIndexByName.reserve(updates.size());
  for (size_t i = 0; i < updates.size(); ++i) {
    if (updates[i].variableReferences == VariableReferences::Invalid) {
      continue;
    }
    // Custom properties and ordinary variable values retain importance before source order.
    const auto [it, inserted] =
        updateIndexByName.tryEmplace(NormalizePropertyName(updates[i].name), i);
    if (!inserted && ReplacesStyleDeclaration(updates[it->second], updates[i])) {
      it->second = i;
    }
  }

  return updateIndexByName;
}

std::optional<char> RecoveredStringQuote(const Declaration& declaration, std::string_view spelling,
                                         const Token& stringToken) {
  const auto declarationOffset = declaration.sourceOffset.offset;
  const auto stringOffset = stringToken.offset().offset;
  if (!declarationOffset || !stringOffset || *stringOffset < *declarationOffset) {
    return std::nullopt;
  }
  const std::size_t localOffset = *stringOffset - *declarationOffset;
  if (localOffset >= spelling.size() ||
      (spelling[localOffset] != '\'' && spelling[localOffset] != '"')) {
    return std::nullopt;
  }
  return spelling[localOffset];
}

bool HasDanglingEscape(std::string_view spelling) {
  const auto lastOther = spelling.find_last_not_of('\\');
  const auto start = lastOther == std::string_view::npos ? 0 : lastOther + 1;
  return (spelling.size() - start) % 2 != 0;
}

bool CloseRecoveredString(std::span<const ComponentValue> values, const Declaration& declaration,
                          std::string_view spelling, StyleDeclarationEofClosure& result) {
  if (values.size() < 2) {
    return false;
  }
  const auto* stringToken = std::get_if<Token>(&values[values.size() - 2].value);
  const auto quote =
      stringToken ? RecoveredStringQuote(declaration, spelling, *stringToken) : std::nullopt;
  if (!quote) {
    return false;
  }
  if (HasDanglingEscape(spelling)) {
    result.removeTrailingEscape = true;
  }
  result.suffix += *quote;
  return true;
}

// At EOF the name scanner decodes an incomplete escape as U+FFFD. Spell it explicitly
// before a following semicolon or implicit closer can become the escaped character.
bool FinishUnterminatedEscape(const Token* token, std::string_view spelling,
                              StyleDeclarationEofClosure& result) {
  if (!token || !HasDanglingEscape(spelling)) {
    return false;
  }
  if (const auto* delim = token->tryGet<Token::Delim>(); delim && delim->value == '\\') {
    result.suffix += '\n';  // Preserve a standalone reverse-solidus delimiter as an invalid escape.
  } else {
    result.suffix += "fffd";
  }
  return true;
}

bool CloseRecoveredToken(std::span<const ComponentValue> values, const Declaration& declaration,
                         std::string_view spelling, StyleDeclarationEofClosure& result) {
  const auto* token = std::get_if<Token>(&values.back().value);
  const auto* error = token ? token->tryGet<Token::ErrorToken>() : nullptr;
  if (!error) {
    const bool repaired = FinishUnterminatedEscape(token, spelling, result);
    const auto* badUrl = token ? token->tryGet<Token::BadUrl>() : nullptr;
    if (badUrl && badUrl->closedAtEof) {
      result.suffix += ')';
      return true;
    }
    return repaired;
  }
  switch (error->type) {
    case Token::ErrorToken::Type::EofInComment: return false;  // See AuthoredLayout::endsInComment.
    case Token::ErrorToken::Type::EofInUrl:
      if (HasDanglingEscape(spelling)) {
        result.suffix += "fffd";
      }
      result.suffix += ')';
      return true;
    case Token::ErrorToken::Type::EofInString:
      return CloseRecoveredString(values, declaration, spelling, result);
  }
  return false;
}

// EOF recovery can implicitly close a token, then every unterminated parent around it. Repair the
// trailing chain before another declaration is appended; explicitly terminated structures stay
// byte-for-byte authored.
bool CloseRecoveredConstructs(std::span<const ComponentValue> values,
                              const Declaration& declaration, std::string_view spelling,
                              StyleDeclarationEofClosure& result) {
  if (values.empty()) {
    return false;
  }
  const auto& value = values.back().value;
  if (std::holds_alternative<Token>(value)) {
    // A token before a comment is complete.
    return !declaration.authored.endsInComment &&
           CloseRecoveredToken(values, declaration, spelling, result);
  }
  if (const auto* function = std::get_if<Function>(&value)) {
    bool repaired = CloseRecoveredConstructs(function->values, declaration, spelling, result);
    if (function->closedAtEof) {
      result.suffix += ')';
      repaired = true;
    }
    return repaired;
  }
  const auto& block = std::get<SimpleBlock>(value);
  bool repaired = CloseRecoveredConstructs(block.values, declaration, spelling, result);
  if (block.closedAtEof) {
    if (block.associatedToken == Token::indexOf<Token::CurlyBracket>()) {
      result.suffix += '}';
    } else if (block.associatedToken == Token::indexOf<Token::SquareBracket>()) {
      result.suffix += ']';
    } else {
      result.suffix += ')';
    }
    repaired = true;
  }
  return repaired;
}

}  // namespace

StyleDeclarationEofClosure closeStyleDeclarationAtEof(const Declaration& declaration,
                                                      std::string_view spelling) {
  StyleDeclarationEofClosure closure;
  if (declaration.authored.endsInComment) {
    closure.suffix = "*/";
  }
  CloseRecoveredConstructs(declaration.values, declaration, spelling, closure);
  return closure;
}

std::string mergeStyleDeclarations(std::span<const Declaration> existing,
                                   std::span<const Declaration> updates,
                                   std::span<const std::string_view> existingSpellings,
                                   std::span<const std::string_view> updateSpellings) {
  const auto updateIndexByName = SelectStyleUpdates(updates);

  std::string result;
  const Declaration* precedingAuthored = nullptr;
  std::string_view precedingSpelling;
  const auto append = [&](const Declaration& declaration,
                          std::span<const std::string_view> spellings, std::size_t i) {
    if (precedingAuthored) {
      const auto closure = closeStyleDeclarationAtEof(*precedingAuthored, precedingSpelling);
      if (closure.removeTrailingEscape) {
        result.pop_back();
      }
      result += closure.suffix;
    }
    if (!result.empty()) {
      result += "; ";
    }
    if (i < spellings.size()) {
      result += spellings[i];
      precedingAuthored = &declaration;
      precedingSpelling = spellings[i];
    } else {
      result += declaration.toCssText();
      precedingAuthored = nullptr;
      precedingSpelling = {};
    }
  };
  for (std::size_t i = 0; i < existing.size(); ++i) {
    const auto& decl = existing[i];
    const auto* update = updateIndexByName.find(NormalizePropertyName(decl.name));
    if (update == updateIndexByName.end() ||
        !ReplacesStyleDeclaration(decl, updates[update->second])) {
      append(decl, existingSpellings, i);
    }
  }

  // Emit the selected occurrences in source order.
  for (size_t i = 0; i < updates.size(); ++i) {
    const RcString key = NormalizePropertyName(updates[i].name);
    const auto* selected = updateIndexByName.find(key);
    if (selected != updateIndexByName.end() && selected->second == i) {
      append(updates[i], updateSpellings, i);
    }
  }

  return result;
}

}  // namespace donner::css
