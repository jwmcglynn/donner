#pragma once

#include <concepts>
#include <cstddef>
#include <functional>

#include "donner/css/Declaration.h"
#include "donner/css/Token.h"
#include "donner/css/parser/details/Common.h"
#include "donner/css/parser/details/Tokenizer.h"

namespace donner::css::parser::details {

enum class WhitespaceHandling { Keep, TrimLeadingAndTrailing };

struct ComponentValueParsingBudget {
  static constexpr std::size_t kMaximumComponentValues = 64 * 1024;

  [[nodiscard]] bool reserveValue() {
    if (resourceLimitExceeded_ || componentValues_ >= kMaximumComponentValues) {
      resourceLimitExceeded_ = true;
      return false;
    }
    ++componentValues_;
    return true;
  }

  [[nodiscard]] std::size_t componentValues() const { return componentValues_; }
  [[nodiscard]] bool resourceLimitExceeded() const { return resourceLimitExceeded_; }
  void reject() { resourceLimitExceeded_ = true; }

private:
  std::size_t componentValues_ = 0;
  bool resourceLimitExceeded_ = false;
};

struct ComponentValueParsingContext {
  explicit ComponentValueParsingContext(ComponentValueParsingBudget* aggregateBudget = nullptr)
      : aggregateBudget_(aggregateBudget) {}

  static constexpr std::size_t kMaximumComponentValues = 16 * 1024;

  struct RecursionGuard {
    explicit RecursionGuard(ComponentValueParsingContext& context) : context_(context) {
      ++context_.depth_;
    }
    ~RecursionGuard() { --context_.depth_; }

    // No copying or moving.
    RecursionGuard(const RecursionGuard&) = delete;
    RecursionGuard& operator=(const RecursionGuard&) = delete;
    RecursionGuard(RecursionGuard&&) = delete;
    RecursionGuard& operator=(RecursionGuard&&) = delete;

  private:
    ComponentValueParsingContext& context_;
  };

  [[nodiscard]] RecursionGuard addLevel() { return RecursionGuard(*this); }

  static constexpr int kMaximumNestingDepth = 64;

  [[nodiscard]] bool hitLimit() const { return depth_ > kMaximumNestingDepth; }

  [[nodiscard]] bool reserveValue() {
    if (resourceLimitExceeded_ || componentValues_ >= kMaximumComponentValues) {
      if (aggregateBudget_ != nullptr) {
        aggregateBudget_->reject();
      }
      resourceLimitExceeded_ = true;
      return false;
    }
    if (aggregateBudget_ != nullptr && !aggregateBudget_->reserveValue()) {
      resourceLimitExceeded_ = true;
      return false;
    }
    ++componentValues_;
    return true;
  }

  [[nodiscard]] bool resourceLimitExceeded() const { return resourceLimitExceeded_; }

private:
  int depth_ = 0;
  std::size_t componentValues_ = 0;
  bool resourceLimitExceeded_ = false;
  ComponentValueParsingBudget* aggregateBudget_ = nullptr;
};

[[maybe_unused]] static inline TokenIndex simpleBlockEnding(TokenIndex startTokenIndex) {
  if (startTokenIndex == Token::indexOf<Token::CurlyBracket>()) {
    return Token::indexOf<Token::CloseCurlyBracket>();
  } else if (startTokenIndex == Token::indexOf<Token::SquareBracket>()) {
    return Token::indexOf<Token::CloseSquareBracket>();
  } else if (startTokenIndex == Token::indexOf<Token::Parenthesis>()) {
    return Token::indexOf<Token::CloseParenthesis>();
  } else {
    UTILS_UNREACHABLE();
  }
}

/// Whether \p token ends the input. A comment that is never closed runs to the end of the input,
/// see https://www.w3.org/TR/css-syntax-3/#consume-comment, so it does too.
inline bool isEndOfInput(const Token& token) {
  const auto* error = token.tryGet<Token::ErrorToken>();
  return token.is<Token::EofToken>() ||
         (error && error->type == Token::ErrorToken::Type::EofInComment);
}

// Forward declarations.
template <TokenizerLike<Token> T>
Function consumeFunction(T& tokenizer, Token::Function&& functionToken, const FileOffset& offset,
                         ParseMode mode, ComponentValueParsingContext& parsingContext);
template <TokenizerLike<Token> T>
SimpleBlock consumeSimpleBlock(T& tokenizer, Token&& firstToken, ParseMode mode,
                               ComponentValueParsingContext& parsingContext);

/// Consume a component value, per https://www.w3.org/TR/css-syntax-3/#consume-component-value
template <TokenizerLike<Token> T>
ComponentValue consumeComponentValue(T& tokenizer, Token&& token, ParseMode mode,
                                     ComponentValueParsingContext& parsingContext) {
  if (!parsingContext.reserveValue()) {
    return ComponentValue(std::move(token));
  }
  if (token.is<Token::CurlyBracket>() || token.is<Token::SquareBracket>() ||
      token.is<Token::Parenthesis>()) {
    // If the current input token is a <{-token>, <[-token>, or <(-token>, consume a simple
    // block and return it.
    return ComponentValue(consumeSimpleBlock(tokenizer, std::move(token), mode, parsingContext));
  } else if (token.is<Token::Function>()) {
    // Otherwise, if the current input token is a <function-token>, consume a function and
    // return it.
    return ComponentValue(consumeFunction(tokenizer, std::move(token.get<Token::Function>()),
                                          token.offset(), mode, parsingContext));
  } else {
    return ComponentValue(token);
  }
}

/// Parse a list of component values, per
/// https://www.w3.org/TR/css-syntax-3/#parse-list-of-component-values
template <TokenizerLike<Token> T>
std::vector<ComponentValue> parseListOfComponentValues(
    T& tokenizer, WhitespaceHandling whitespace = WhitespaceHandling::Keep) {
  std::vector<ComponentValue> result;
  ComponentValueParsingContext parsingContext;

  while (!tokenizer.isEOF()) {
    Token token = tokenizer.next();
    if (whitespace == WhitespaceHandling::TrimLeadingAndTrailing && result.empty() &&
        token.is<Token::Whitespace>()) {
      continue;
    }

    if (!isEndOfInput(token)) {
      ComponentValue value =
          consumeComponentValue(tokenizer, std::move(token), ParseMode::Keep, parsingContext);
      if (!parsingContext.resourceLimitExceeded()) {
        result.emplace_back(std::move(value));
      }
    }
  }

  if (whitespace == WhitespaceHandling::TrimLeadingAndTrailing) {
    while (!result.empty() && result.back().isToken<Token::Whitespace>()) {
      result.pop_back();
    }
  }

  return result;
}

/// Consume a simple block, per https://www.w3.org/TR/css-syntax-3/#consume-simple-block
template <TokenizerLike<Token> T>
SimpleBlock consumeSimpleBlock(T& tokenizer, Token&& firstToken, ParseMode mode,
                               ComponentValueParsingContext& parsingContext) {
  const TokenIndex endingTokenIndex = simpleBlockEnding(firstToken.tokenIndex());
  SimpleBlock result(firstToken.tokenIndex(), firstToken.offset());

  while (!tokenizer.isEOF()) {
    auto token = tokenizer.next();
    if (isEndOfInput(token)) {
      break;
    }
    if (token.tokenIndex() == endingTokenIndex) {
      if (token.sourceByteLength() && result.sourceOffset.offset && token.offset().offset) {
        result.sourceByteLength =
            *token.offset().offset - *result.sourceOffset.offset + token.sourceByteLength();
      }
      return result;
    } else {
      auto recursionGuard = parsingContext.addLevel();
      if (parsingContext.hitLimit()) {
        // This is a parse error, we hit our recursion limit.
        // TODO: Propagate this error.
        return result;
      }

      // anything else: Reconsume the current input token. Consume a component value and append
      // it to the value of the block.
      auto component = consumeComponentValue(tokenizer, std::move(token), mode, parsingContext);
      if (mode == ParseMode::Keep && !parsingContext.resourceLimitExceeded()) {
        result.values.emplace_back(std::move(component));
      }
    }
  }

  // <EOF-token>: This is a parse error. Return the block.
  result.closedAtEof = true;
  return result;
}

/// Consume a function, per https://www.w3.org/TR/css-syntax-3/#consume-function
template <TokenizerLike<Token> T>
Function consumeFunction(T& tokenizer, Token::Function&& functionToken, const FileOffset& offset,
                         ParseMode mode, ComponentValueParsingContext& parsingContext) {
  Function result(std::move(functionToken.name), offset);

  while (!tokenizer.isEOF()) {
    Token token = tokenizer.next();
    if (isEndOfInput(token)) {
      break;
    }
    if (token.is<Token::CloseParenthesis>()) {
      if (token.sourceByteLength() && result.sourceOffset.offset && token.offset().offset) {
        result.sourceByteLength =
            *token.offset().offset - *result.sourceOffset.offset + token.sourceByteLength();
      }
      return result;
    } else {
      auto recursionGuard = parsingContext.addLevel();
      if (parsingContext.hitLimit()) {
        // This is a parse error, we hit our recursion limit.
        // TODO: Propagate this error.
        return result;
      }

      // anything else: Reconsume the current input token. Consume a component value and append
      // the returned value to the function's value.
      auto componentValue =
          consumeComponentValue(tokenizer, std::move(token), mode, parsingContext);

      if (mode == ParseMode::Keep && !parsingContext.resourceLimitExceeded()) {
        result.values.emplace_back(std::move(componentValue));
      }
    }
  }

  // <EOF-token>: This is a parse error. Return the function.
  result.closedAtEof = true;
  return result;
}

/// Consume an at-rule, per https://www.w3.org/TR/css-syntax-3/#consume-at-rule
template <TokenizerLike<Token> T>
AtRule consumeAtRule(T& tokenizer, Token::AtKeyword&& atKeyword, ParseMode mode,
                     ComponentValueParsingBudget* aggregateBudget = nullptr) {
  AtRule result(std::move(atKeyword.value));
  ComponentValueParsingContext parsingContext(aggregateBudget);

  while (!tokenizer.isEOF()) {
    Token token = tokenizer.next();
    if (isEndOfInput(token)) {
      break;
    }

    if (token.template is<Token::Semicolon>()) {
      // Return the at-rule.
      return result;
    } else if (token.template is<Token::CurlyBracket>()) {
      // <{-token>: Consume a simple block and assign it to the at-rule's block. Return the
      // at-rule.
      result.block = consumeSimpleBlock(tokenizer, std::move(token), mode, parsingContext);
      return result;
    } else {
      // anything else: Reconsume the current input token. Consume a component value. Append the
      // returned value to the at-rule's prelude.
      auto component = consumeComponentValue(tokenizer, std::move(token), mode, parsingContext);

      if (mode == ParseMode::Keep && !parsingContext.resourceLimitExceeded()) {
        result.prelude.emplace_back(std::move(component));
      }
    }
  }

  // <EOF-token>: This is a parse error. Return the at-rule.
  return result;
}

}  // namespace donner::css::parser::details
