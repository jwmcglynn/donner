#pragma once

#include <concepts>
#include <functional>
#include <limits>

#include "donner/css/Declaration.h"
#include "donner/css/Token.h"
#include "donner/css/parser/details/Common.h"
#include "donner/css/parser/details/ComponentValueParser.h"

namespace donner::css::parser::details {

template <typename T, typename U>
concept DecayedSameAs = std::is_same_v<std::decay_t<T>, U>;

template <typename T, typename ItemType>
concept DeclarationTokenizerItem = requires(T t, ParseMode parseMode) {
  { t.value } -> DecayedSameAs<ItemType>;
  { t.offset() } -> std::same_as<FileOffset>;
  { t.asComponentValue(parseMode) } -> std::same_as<ComponentValue>;
};

template <typename T>
concept DeclarationTokenizer = requires(T t) {
  { t.next() } -> DeclarationTokenizerItem<typename T::ItemType>;
  { t.isEOF() } -> std::same_as<bool>;
};

template <TokenizerLike<Token> T>
struct DeclarationTokenTokenizer {
  struct Item {
    Token value;
    std::reference_wrapper<T> tokenizer;
    ComponentValueParsingBudget* aggregateBudget = nullptr;

    Item(Token&& value, T& tokenizer, ComponentValueParsingBudget* aggregateBudget)
        : value(std::move(value)), tokenizer(tokenizer), aggregateBudget(aggregateBudget) {}

    // Default copy and move.
    Item(Item&&) noexcept = default;
    Item& operator=(Item&&) noexcept = default;

    Item(const Item& other) = default;
    Item& operator=(const Item& other) = default;

    template <typename TokenType>
    bool isToken() const {
      return value.is<TokenType>();
    }

    FileOffset offset() const { return value.offset(); }

    ComponentValue asComponentValue(ParseMode parseMode = ParseMode::Keep) {
      ComponentValueParsingContext parsingContext(aggregateBudget);
      return consumeComponentValue(tokenizer.get(), std::move(value), parseMode, parsingContext);
    }
  };

  using ItemType = Token;

  explicit DeclarationTokenTokenizer(T& tokenizer,
                                     ComponentValueParsingBudget* aggregateBudget = nullptr)
      : tokenizer_(tokenizer), aggregateBudget_(aggregateBudget) {}

  bool isEOF() const { return tokenizer_.isEOF(); }
  Item next() { return Item(tokenizer_.next(), tokenizer_, aggregateBudget_); }

private:
  T& tokenizer_;
  ComponentValueParsingBudget* aggregateBudget_ = nullptr;
};

template <TokenizerLike<ComponentValue> T>
struct DeclarationComponentValueTokenizer {
  struct Item {
    ComponentValue value;

    template <typename TokenType>
    bool isToken() const {
      return value.isToken<TokenType>();
    }

    FileOffset offset() const { return value.sourceOffset(); }

    ComponentValue asComponentValue(ParseMode parseMode = ParseMode::Keep) {
      return std::move(value);
    }
  };

  using ItemType = ComponentValue;

  explicit DeclarationComponentValueTokenizer(T& tokenizer) : tokenizer_(tokenizer) {}

  bool isEOF() const { return tokenizer_.isEOF(); }
  Item next() { return Item{tokenizer_.next()}; }

private:
  T& tokenizer_;
};

inline std::size_t RelativeDeclarationOffset(FileOffset name, FileOffset point,
                                             std::size_t width = 0) {
  if (!name.offset || !point.offset || *point.offset < *name.offset ||
      width > std::numeric_limits<std::size_t>::max() - *point.offset) {
    return 0;
  }
  return *point.offset - *name.offset + width;
}

inline void RecordAuthoredComponent(Declaration& declaration, const ComponentValue& component,
                                    std::size_t& bangStart) {
  const auto span = component.authoredRange();
  declaration.authored.end = declaration.authored.end && span
                                 ? RelativeDeclarationOffset(declaration.sourceOffset, span->end)
                                 : 0;
  const auto* token = std::get_if<Token>(&component.value);
  const auto* delim = token ? token->tryGet<Token::Delim>() : nullptr;
  if (delim && delim->value == '!') {
    bangStart = RelativeDeclarationOffset(declaration.sourceOffset, token->offset());
  }
}

/// Consume a declaration, per https://www.w3.org/TR/css-syntax-3/#consume-declaration
template <DeclarationTokenizer T>
std::optional<Declaration> consumeDeclarationGeneric(
    T& tokenizer, Token::Ident&& ident, const FileOffset& offset,
    ComponentValueParsingBudget* aggregateBudget = nullptr) {
  std::size_t colonEnd = 0;
  {
    bool hadColon = false;

    while (!tokenizer.isEOF() && !hadColon) {
      typename T::Item item = tokenizer.next();

      if (item.template isToken<Token::Whitespace>()) {
        // While the next input token is a <whitespace-token>, consume the next input token.
        continue;
      } else if (!item.template isToken<Token::Colon>()) {
        // If the next input token is anything other than a <colon-token>, this is a parse error.
        // Return nothing.
        return std::nullopt;
      } else {
        hadColon = true;
        colonEnd = RelativeDeclarationOffset(offset, item.offset(), 1);
      }
    }

    if (!hadColon) {
      return std::nullopt;
    }
  }

  Declaration declaration(NormalizePropertyName(std::move(ident.value)), {}, offset);
  declaration.nameSourceByteLength = ident.sourceByteLength;
  declaration.authored.colonEnd = colonEnd;
  declaration.authored.end = colonEnd;
  std::size_t bangStart = 0;

  bool lastWasImportantBang = false;
  bool hitNonWhitespace = false;
  int trailingWhitespace = 0;
  // Offset of the last non-whitespace token we consumed into the declaration. This is
  // used to populate `declaration.sourceRange.end` as a best-effort hint for editors
  // that want to splice into the declaration span - see Declaration.h for the exact
  // contract. Starts at the name's offset so a declaration with no values at all has
  // a zero-length range pinned at its name.
  FileOffset lastConsumedNonWhitespaceOffset = offset;

  while (!tokenizer.isEOF()) {
    typename T::Item token = tokenizer.next();

    if (token.template isToken<Token::Whitespace>()) {
      // While the next input token is a <whitespace-token>, consume the next input token.
      if (hitNonWhitespace) {
        ComponentValue componentValue = token.asComponentValue();
        if (aggregateBudget != nullptr && aggregateBudget->resourceLimitExceeded()) {
          return std::nullopt;
        }
        declaration.values.emplace_back(std::move(componentValue));
        ++trailingWhitespace;
      }
    } else {
      hitNonWhitespace = true;
      const FileOffset tokenOffset = token.offset();

      // As long as the next input token is anything other than an <EOF-token>, consume a
      // component value and append it to the declaration's value.
      auto componentValue = token.asComponentValue();
      if (aggregateBudget != nullptr && aggregateBudget->resourceLimitExceeded()) {
        return std::nullopt;
      }

      RecordAuthoredComponent(declaration, componentValue, bangStart);
      // Scan for important.
      if (Token* valueToken = std::get_if<Token>(&componentValue.value)) {
        if (lastWasImportantBang && valueToken->is<Token::Ident>() &&
            valueToken->get<Token::Ident>().value.equalsLowercase("important")) {
          declaration.important = true;
          declaration.authored.importantStart = bangStart;
          lastWasImportantBang = false;
        } else {
          lastWasImportantBang =
              (valueToken->is<Token::Delim>() && valueToken->get<Token::Delim>().value == '!');
          if (!lastWasImportantBang || declaration.important) {
            trailingWhitespace = 0;
            lastConsumedNonWhitespaceOffset = tokenOffset;
          }
          declaration.important = false;
        }
      } else {
        lastWasImportantBang = false;
        declaration.important = false;
        trailingWhitespace = 0;
        lastConsumedNonWhitespaceOffset = tokenOffset;
      }

      declaration.values.emplace_back(std::move(componentValue));
    }
  }

  if (declaration.important) {
    assert(declaration.values.size() >= 2);
    declaration.values.pop_back();
    declaration.values.pop_back();
  }

  while (trailingWhitespace > 0) {
    --trailingWhitespace;
    declaration.values.pop_back();
  }

  declaration.sourceRange = SourceRange{offset, lastConsumedNonWhitespaceOffset};
  if (aggregateBudget != nullptr && aggregateBudget->resourceLimitExceeded()) {
    return std::nullopt;
  }
  declaration.sourceByteSize = declaration.toCssText().size();
  declaration.variableReferences = InspectVariableReferences(declaration.values);
  return declaration;
}

/// Consume a declaration, per https://www.w3.org/TR/css-syntax-3/#consume-declaration
template <TokenizerLike<Token> T>
std::optional<Declaration> consumeDeclaration(
    T& tokenizer, Token::Ident&& ident, const FileOffset& offset,
    ComponentValueParsingBudget* aggregateBudget = nullptr) {
  DeclarationTokenTokenizer declarationTokenizer(tokenizer, aggregateBudget);
  return consumeDeclarationGeneric(declarationTokenizer, std::move(ident), offset, aggregateBudget);
}

/// Consume a declaration, starting with an partially parsed set of ComponentValues.
template <TokenizerLike<ComponentValue> T>
std::optional<Declaration> consumeDeclaration(T& tokenizer, Token::Ident&& ident,
                                              const FileOffset& offset) {
  DeclarationComponentValueTokenizer declarationTokenizer(tokenizer);
  return consumeDeclarationGeneric(declarationTokenizer, std::move(ident), offset);
}

}  // namespace donner::css::parser::details
