#include "donner/css/parser/DeclarationListParser.h"

#include <cassert>
#include <optional>
#include <span>

#include "donner/css/parser/details/Subparsers.h"
#include "donner/css/parser/details/Tokenizer.h"

namespace donner::css::parser {

namespace {

using details::consumeComponentValue;
using details::consumeDeclaration;
using details::ParseMode;

template <typename T>
class SubTokenizer {
public:
  SubTokenizer(std::span<T> elements) : elements_(elements) {}

  T next() {
    assert(!elements_.empty());

    T result(std::move(elements_.front()));
    elements_ = elements_.subspan(1);
    return result;
  }

  bool isEOF() const { return elements_.empty(); }

private:
  std::span<T> elements_;
};

template <typename T>
class TokenizerConvertToToken {
public:
  explicit TokenizerConvertToToken(T& tokenizer) : tokenizer_(tokenizer) {}

  Token next() { return tokenizer_.next().value; }
  bool isEOF() const { return tokenizer_.isEOF(); }

private:
  T& tokenizer_;
};

template <details::DeclarationTokenizer T>
struct ParseUntilSemicolonOrEOF {
  using Item = typename T::Item;
  using ItemType = typename T::ItemType;

  explicit ParseUntilSemicolonOrEOF(T& tokenizer)
      : tokenizer_(tokenizer), next_(tokenizer_.next()) {}

  ~ParseUntilSemicolonOrEOF() {
    while (!isEOF()) {
      (void)next();
    }
  }

  ItemType next() {
    assert(!isEOF());

    ItemType result(std::move(next_.value));
    if (!tokenizer_.isEOF()) {
      next_ = std::move(tokenizer_.next());
    } else {
      eof_ = true;
    }
    return result;
  }

  bool isEOF() const {
    return eof_ || next_.template isToken<Token::Semicolon>() || nextEndsInput();
  }

  std::optional<std::size_t> terminatorOffset() const {
    return !eof_ && next_.template isToken<Token::Semicolon>() ? next_.offset().offset
                                                               : std::nullopt;
  }

private:
  bool nextEndsInput() const {
    if constexpr (std::is_same_v<ItemType, Token>) {
      return details::isEndOfInput(next_.value);
    } else {
      return false;  // Component values do not hold the end of the input.
    }
  }

  T& tokenizer_;
  Item next_;
  bool eof_ = false;
};

template <details::DeclarationTokenizer T>
std::optional<Declaration> parseDeclarationGeneric(
    T& tokenizer, Token&& token, details::ComponentValueParsingBudget* aggregateBudget = nullptr,
    std::optional<std::size_t>* terminator = nullptr) {
  if (token.is<Token::Ident>()) {
    // <ident-token>: Initialize a temporary list initially filled with the current input token.
    Token::Ident ident = std::move(token.get<Token::Ident>());

    // A declaration list ends when it reaches a <semicolon-token> or <EOF-token>.
    if (tokenizer.isEOF()) {
      return std::nullopt;
    }
    ParseUntilSemicolonOrEOF<T> declarationInputTokenizer(tokenizer);
    if constexpr (std::is_same_v<typename T::ItemType, Token>) {
      auto result = consumeDeclaration(declarationInputTokenizer, std::move(ident), token.offset(),
                                       aggregateBudget);
      if (terminator) {
        *terminator = declarationInputTokenizer.terminatorOffset();
      }
      return result;
    } else {
      return consumeDeclaration(declarationInputTokenizer, std::move(ident), token.offset());
    }
  } else {
    // anything else: This is a parse error. Reconsume the current input token. As long as the
    // next input token is anything other than a <semicolon-token> or <EOF-token>, consume a
    // component value and throw away the returned value.
    if constexpr (std::is_same_v<typename T::ItemType, Token>) {
      // Only consume if we're parsing tokens, not ComponentValues which already did this.
      TokenizerConvertToToken tokenizerConvertToToken(tokenizer);
      details::ComponentValueParsingContext parsingContext(aggregateBudget);

      std::ignore = consumeComponentValue(tokenizerConvertToToken, std::move(token),
                                          ParseMode::Discard, parsingContext);
      if (aggregateBudget != nullptr && aggregateBudget->resourceLimitExceeded()) {
        return std::nullopt;
      }
    }

    while (!tokenizer.isEOF()) {
      auto subToken = tokenizer.next();
      if (subToken.template isToken<Token::Semicolon>()) {
        break;
      }

      std::ignore = subToken.asComponentValue(ParseMode::Discard);
      if (aggregateBudget != nullptr && aggregateBudget->resourceLimitExceeded()) {
        return std::nullopt;
      }
    }

    return std::nullopt;
  }
}

bool IsBetweenDeclarations(const Token& token) {
  return token.is<Token::Whitespace>() || token.is<Token::Semicolon>() ||
         details::isEndOfInput(token);
}

class DeclarationListParserImpl {
public:
  DeclarationListParserImpl(std::string_view str,
                            DeclarationListParser::SecurityStats* securityStats)
      : tokenizer_(str), securityStats_(securityStats) {}

  std::vector<DeclarationOrAtRule> parse() {
    std::vector<DeclarationOrAtRule> result;

    while (!tokenizer_.isEOF()) {
      if (result.size() >= DeclarationListParser::kMaximumDeclarations) {
        if (securityStats_) {
          securityStats_->rejected = true;
        }
        break;
      }
      auto token = tokenizer_.next();

      if (token.is<Token::AtKeyword>()) {
        // <at-keyword-token>: Reconsume the current input token. Consume an at-rule. Append the
        // returned rule to the list of declarations.
        auto atRule = consumeAtRule(tokenizer_, std::move(token.get<Token::AtKeyword>()),
                                    ParseMode::Keep, &aggregateBudget_);
        if (!aggregateBudget_.resourceLimitExceeded()) {
          result.emplace_back(std::move(atRule));
        }
      } else if (IsBetweenDeclarations(token)) {
        // Skip.
      } else {
        details::DeclarationTokenTokenizer declarationTokenizer(tokenizer_, &aggregateBudget_);
        auto maybeDeclaration =
            parseDeclarationGeneric(declarationTokenizer, std::move(token), &aggregateBudget_);

        if (!aggregateBudget_.resourceLimitExceeded() && maybeDeclaration.has_value()) {
          result.emplace_back(std::move(maybeDeclaration.value()));
        } else if (!aggregateBudget_.resourceLimitExceeded()) {
          result.emplace_back(InvalidRule());
        }
      }
      if (aggregateBudget_.resourceLimitExceeded()) {
        if (securityStats_) {
          securityStats_->rejected = true;
        }
        break;
      }
    }

    if (securityStats_) {
      securityStats_->declarations = result.size();
      securityStats_->componentValues = aggregateBudget_.componentValues();
    }
    return result;
  }

  std::vector<Declaration> parseDeclarations(std::string_view source,
                                             std::vector<std::string_view>* spellings) {
    if (spellings) {
      spellings->clear();
    }
    std::vector<Declaration> result;

    while (!tokenizer_.isEOF()) {
      if (result.size() >= DeclarationListParser::kMaximumDeclarations) {
        if (securityStats_) {
          securityStats_->rejected = true;
        }
        break;
      }
      auto token = tokenizer_.next();

      if (token.is<Token::AtKeyword>()) {
        // <at-keyword-token>: Reconsume the current input token. Consume an at-rule. Append the
        // returned rule to the list of declarations.
        // In this case we ignore the result since only declarations are desired.
        std::ignore = consumeAtRule(tokenizer_, std::move(token.get<Token::AtKeyword>()),
                                    ParseMode::Discard, &aggregateBudget_);
      } else if (IsBetweenDeclarations(token)) {
        // Skip.
      } else {
        appendAuthoredDeclaration(std::move(token), source, spellings, result);
      }
      if (aggregateBudget_.resourceLimitExceeded()) {
        if (securityStats_) {
          securityStats_->rejected = true;
        }
        break;
      }
    }

    if (securityStats_) {
      securityStats_->declarations = result.size();
      securityStats_->componentValues = aggregateBudget_.componentValues();
    }
    return result;
  }

private:
  void appendAuthoredDeclaration(Token token, std::string_view source,
                                 std::vector<std::string_view>* spellings,
                                 std::vector<Declaration>& result) {
    details::DeclarationTokenTokenizer declarationTokenizer(tokenizer_, &aggregateBudget_);

    std::optional<std::size_t> terminator;
    auto maybeDeclaration =
        parseDeclarationGeneric(declarationTokenizer, std::move(token), &aggregateBudget_,
                                spellings ? &terminator : nullptr);
    if (maybeDeclaration.has_value()) {
      if (tokenizer_.endedInComment()) {
        maybeDeclaration->authored.endsInComment = true;
        maybeDeclaration->authored.end = 0;  // An incomplete declaration has no editable range.
      }
      if (spellings) {
        const auto start = *maybeDeclaration->sourceOffset.offset;
        spellings->push_back(source.substr(start, terminator.value_or(source.size()) - start));
      }
      result.emplace_back(std::move(maybeDeclaration.value()));
    }
  }

  details::Tokenizer tokenizer_;
  details::ComponentValueParsingBudget aggregateBudget_;
  DeclarationListParser::SecurityStats* securityStats_;
};

}  // namespace

void RejectDeclarationList(DeclarationListParser::SecurityStats* securityStats) {
  if (securityStats) {
    securityStats->rejected = true;
  }
}

void RecordDeclarationStats(DeclarationListParser::SecurityStats* securityStats,
                            std::size_t declarations, std::size_t componentValues) {
  if (securityStats) {
    securityStats->declarations = declarations;
    securityStats->componentValues = componentValues;
  }
}

std::vector<DeclarationOrAtRule> DeclarationListParser::Parse(std::string_view str,
                                                              SecurityStats* securityStats) {
  DeclarationListParserImpl parser(str, securityStats);
  return parser.parse();
}

std::vector<Declaration> DeclarationListParser::ParseOnlyDeclarations(
    std::string_view str, SecurityStats* securityStats,
    std::vector<std::string_view>* authoredSpellings) {
  DeclarationListParserImpl parser(str, securityStats);
  return parser.parseDeclarations(str, authoredSpellings);
}

std::vector<Declaration> DeclarationListParser::ParseRuleDeclarations(
    std::span<ComponentValue> components, SecurityStats* securityStats) {
  std::vector<Declaration> result;
  if (components.size() > kMaximumComponentValues) {
    RecordDeclarationStats(securityStats, 0, kMaximumComponentValues);
    RejectDeclarationList(securityStats);
    return result;
  }
  if (components.empty()) {
    return result;
  }

  SubTokenizer<ComponentValue> tokenizer(components);
  details::DeclarationComponentValueTokenizer declarationTokenizer(tokenizer);

  while (!declarationTokenizer.isEOF()) {
    if (result.size() >= DeclarationListParser::kMaximumDeclarations) {
      RejectDeclarationList(securityStats);
      break;
    }
    auto token = declarationTokenizer.next();

    if (token.template isToken<Token::Whitespace>() || token.template isToken<Token::Semicolon>()) {
      // Skip.
    } else if (Token* innerToken = std::get_if<Token>(&token.value.value)) {
      auto maybeDeclaration = parseDeclarationGeneric(declarationTokenizer, std::move(*innerToken));
      if (maybeDeclaration.has_value()) {
        result.emplace_back(std::move(maybeDeclaration.value()));
      }
    } else {
      // Discard malformed declaration starting with a function or simple block up to ';'.
      while (!declarationTokenizer.isEOF()) {
        auto skipped = declarationTokenizer.next();
        if (skipped.template isToken<Token::Semicolon>()) {
          break;
        }
      }
    }

    // Note that this does not need to handle AtRules, since those are parsed by the RuleParser
    // before this is called.
  }

  RecordDeclarationStats(securityStats, result.size(), components.size());
  return result;
}

namespace {

SimpleBlock* AsCurlyBlock(ComponentValue& value) {
  auto* block = std::get_if<SimpleBlock>(&value.value);
  return block && block->associatedToken == Token::indexOf<Token::CurlyBracket>() ? block : nullptr;
}

const SimpleBlock* AsCurlyBlock(const ComponentValue& value) {
  const auto* block = std::get_if<SimpleBlock>(&value.value);
  return block && block->associatedToken == Token::indexOf<Token::CurlyBracket>() ? block : nullptr;
}

/// Checks whether a valid nested declaration starts at \p index in \p components, per CSS Syntax 3
/// `#consume-declaration` with nested=true. On success, sets \p valueEnd to the index of the
/// terminating semicolon or components.size().
bool CanStartNestedDeclaration(std::span<const ComponentValue> components, std::size_t index,
                               std::size_t& valueEnd) {
  const auto* ident = components[index].tryGetToken<Token::Ident>();
  if (!ident) {
    return false;
  }

  std::size_t scan = index + 1;
  while (scan < components.size() && components[scan].isToken<Token::Whitespace>()) {
    ++scan;
  }
  if (scan >= components.size() || !components[scan].isToken<Token::Colon>()) {
    return false;
  }

  const bool isCustomProperty = std::string_view(ident->value).starts_with("--");
  std::size_t end = scan + 1;
  while (end < components.size() && !components[end].isToken<Token::Semicolon>()) {
    if (!isCustomProperty && AsCurlyBlock(components[end]) != nullptr) {
      return false;
    }
    ++end;
  }

  valueEnd = end;
  return true;
}

AtRule ConsumeBlockAtRule(std::span<ComponentValue> components, std::size_t& index,
                          const Token::AtKeyword& keyword) {
  AtRule rule(keyword.value);
  rule.sourceOffset = components[index].sourceOffset();
  ++index;
  while (index < components.size()) {
    ComponentValue& component = components[index++];
    if (component.isToken<Token::Semicolon>()) {
      break;
    }
    if (SimpleBlock* block = AsCurlyBlock(component)) {
      rule.block = std::move(*block);
      break;
    }
    rule.prelude.push_back(std::move(component));
  }
  return rule;
}

std::optional<QualifiedRule> ConsumeNestedQualifiedRule(std::span<ComponentValue> components,
                                                        std::size_t& index) {
  std::vector<ComponentValue> prelude;
  while (index < components.size()) {
    ComponentValue& component = components[index++];
    if (component.isToken<Token::Semicolon>()) {
      return std::nullopt;
    }
    if (SimpleBlock* block = AsCurlyBlock(component)) {
      return QualifiedRule(std::move(prelude), std::move(*block));
    }
    prelude.push_back(std::move(component));
  }
  return std::nullopt;
}

}  // namespace

std::vector<BlockContentsItem> DeclarationListParser::ParseBlockContents(
    std::string_view str, SecurityStats* securityStats) {
  details::Tokenizer tokenizer(str);
  details::ComponentValueParsingBudget aggregateBudget;
  std::vector<ComponentValue> components;

  while (!tokenizer.isEOF()) {
    Token token = tokenizer.next();
    if (details::isEndOfInput(token)) {
      break;
    }
    details::ComponentValueParsingContext parsingContext(&aggregateBudget);
    ComponentValue value =
        consumeComponentValue(tokenizer, std::move(token), ParseMode::Keep, parsingContext);
    if (aggregateBudget.resourceLimitExceeded()) {
      RecordDeclarationStats(securityStats, 0, aggregateBudget.componentValues());
      RejectDeclarationList(securityStats);
      return {};
    }
    components.emplace_back(std::move(value));
  }

  auto result = ParseBlockContents(components, securityStats);
  if (securityStats) {
    securityStats->componentValues = aggregateBudget.componentValues();
  }
  return result;
}

std::vector<BlockContentsItem> DeclarationListParser::ParseBlockContents(
    std::span<ComponentValue> components, SecurityStats* securityStats) {
  std::vector<BlockContentsItem> result;
  if (components.size() > kMaximumComponentValues) {
    RecordDeclarationStats(securityStats, 0, kMaximumComponentValues);
    RejectDeclarationList(securityStats);
    return result;
  }

  std::size_t index = 0;
  while (index < components.size()) {
    if (components[index].isToken<Token::Whitespace>() ||
        components[index].isToken<Token::Semicolon>()) {
      ++index;
      continue;
    }
    if (result.size() >= kMaximumDeclarations) {
      RejectDeclarationList(securityStats);
      break;
    }
    if (const auto* keyword = components[index].tryGetToken<Token::AtKeyword>()) {
      result.emplace_back(ConsumeBlockAtRule(components, index, *keyword));
      continue;
    }

    std::size_t valueEnd = 0;
    if (CanStartNestedDeclaration(components, index, valueEnd)) {
      Token& identToken = std::get<Token>(components[index].value);
      const FileOffset offset = identToken.offset();
      Token::Ident ident = std::move(identToken.get<Token::Ident>());
      SubTokenizer<ComponentValue> subTokenizer(
          components.subspan(index + 1, valueEnd - index - 1));
      auto maybeDeclaration = consumeDeclaration(subTokenizer, std::move(ident), offset);
      index = valueEnd < components.size() ? valueEnd + 1 : valueEnd;
      if (maybeDeclaration.has_value()) {
        result.emplace_back(std::move(*maybeDeclaration));
      }
      continue;
    }

    if (auto maybeQualifiedRule = ConsumeNestedQualifiedRule(components, index)) {
      result.emplace_back(std::move(*maybeQualifiedRule));
    }
  }

  RecordDeclarationStats(securityStats, result.size(), components.size());
  return result;
}

}  // namespace donner::css::parser
