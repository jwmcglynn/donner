#pragma once
/// @file

#include <concepts>
#include <cstddef>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "donner/base/ParseDiagnostic.h"
#include "donner/css/ComponentValue.h"
#include "donner/css/parser/details/ComponentValueParser.h"
#include "donner/css/parser/details/Tokenizer.h"

namespace donner::svg::parser {

/**
 * Concept requiring a type to be invocable with a \ref css::ComponentValue and its source text, and
 * return void, or a bool that is false to stop. Used to constrain the callback function for
 * ListParser.
 */
template <typename F>
concept ListParserItemCallback =
    std::invocable<F, const css::ComponentValue&, std::string_view> &&
    (std::same_as<std::invoke_result_t<F, const css::ComponentValue&, std::string_view>, void> ||
     std::same_as<std::invoke_result_t<F, const css::ComponentValue&, std::string_view>, bool>);

/**
 * Parses an attribute whose SVG 2 grammar is a CSS list such as `[ <number>+ ]#`: items separated
 * by a comma, whitespace, or both. It calls a provided function for each item found in the list.
 *
 * An item is one CSS component value (https://www.w3.org/TR/css-syntax-3/#component-value), so:
 * - A function such as `calc(1px + 2px)` is one item.
 * - Items need no separator when CSS reads them as separate tokens, as in `10-5`.
 * - Comments are ignored. An unclosed comment runs to the end of the list.
 *
 * Invalid syntax (returns an error):
 * - Empty items (e.g., `item1,,item2`)
 * - Trailing commas (e.g., `item1, item2,`)
 * - Leading commas (e.g., `, item1`)
 *
 * Example Usage:
 * ```cpp
 * std::vector<std::string_view> items;
 * const auto error = ListParser::Parse(
 *     "item1 item2, item3", [&](const css::ComponentValue& item, std::string_view source) {
 *       items.push_back(source);
 *     });
 * // error will be std::nullopt, items will contain {"item1", "item2", "item3"}
 * ```
 */
class ListParser {
public:
  /// Maximum items delivered to a caller from one untrusted list attribute.
  static constexpr size_t kMaximumItems = 16 * 1024;

  /**
   * Parses the comma-or-space separated list from the given \c std::string_view.
   *
   * @tparam Fn Type of the function to call for each list item, with signature
   * `void(const css::ComponentValue&, std::string_view)`. It may return `bool` instead; false ends
   * the parse with success, and the rest of \p value is not read.
   * @param value The string_view containing the list to parse.
   * @param fn The function to call for each parsed item, with the item and its text in \p value.
   * @return std::nullopt on success, or a ParseDiagnostic containing the reason and position of the
   * error on failure.
   */
  template <ListParserItemCallback Fn>
  static std::optional<ParseDiagnostic> Parse(std::string_view value, Fn fn) {
    css::parser::details::Tokenizer tokenizer(value);
    std::optional<FileOffset> pendingComma;
    size_t itemCount = 0;

    while (!tokenizer.isEOF()) {
      css::Token token = tokenizer.next();
      if (token.is<css::Token::Whitespace>() || css::parser::details::isEndOfInput(token)) {
        continue;
      }

      const FileOffset offset = token.offset();
      if (token.is<css::Token::Comma>()) {
        if (itemCount == 0 || pendingComma) {
          return ParseDiagnostic::Error("Unexpected comma, expected list item", offset);
        }
        pendingComma = offset;
        continue;
      }

      if (itemCount >= kMaximumItems) {
        return ParseDiagnostic::Error("List item limit exceeded", offset);
      }

      // Each item has its own budget, since one for the whole value would cut a long list short.
      css::parser::details::ComponentValueParsingContext context;
      const css::ComponentValue item = css::parser::details::consumeComponentValue(
          tokenizer, std::move(token), css::parser::details::ParseMode::Keep, context);
      if (context.resourceLimitExceeded()) {
        return ParseDiagnostic::Error("List item is too complex", offset);
      }

      pendingComma.reset();
      ++itemCount;
      if (!Deliver(
              fn, item,
              value.substr(offset.offset.value(), tokenizer.endOffset() - offset.offset.value()))) {
        return std::nullopt;
      }
    }

    if (pendingComma) {
      return ParseDiagnostic::Error("Unexpected trailing comma", *pendingComma);
    }
    return std::nullopt;
  }

private:
  /// Calls \p fn for one item. Returns false if the parse stops here.
  template <ListParserItemCallback Fn>
  static bool Deliver(Fn& fn, const css::ComponentValue& item, std::string_view source) {
    if constexpr (std::is_void_v<decltype(fn(item, source))>) {
      fn(item, source);
      return true;
    } else {
      return fn(item, source);
    }
  }
};

}  // namespace donner::svg::parser
