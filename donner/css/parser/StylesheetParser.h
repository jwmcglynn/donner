#pragma once
/// @file

#include <optional>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/css/MediaEnvironment.h"
#include "donner/css/Stylesheet.h"
#include "donner/css/parser/ConditionParser.h"

namespace donner::css::parser {

/// What a stylesheet's conditional rules are evaluated against.
struct StylesheetParserOptions {
  /// Environment of `@media` rules and import media queries. It can be changed after parsing with
  /// \ref StylesheetParser::ApplyMediaEnvironment.
  MediaEnvironment media;
  /// Decides which declarations `@supports` reports as supported. None are if this is null.
  SupportsDeclarationFn supportsDeclaration = nullptr;
};

/**
 * Parse a CSS stylesheet into a list of selectors and their associated declarations.
 */
class StylesheetParser {
public:
  /**
   * Parse a CSS stylesheet into a list of selectors and their associated declarations, as well as
   * `@font-face` rules.
   *
   * `@import` rules are retained in \ref Stylesheet::imports, in source order, with their URLs
   * exactly as authored; the parser never resolves or fetches them. Following the CSS Cascade 5
   * grammar, an import is valid only before every other retained rule except `@layer` statements
   * that precede the first import (`@charset` is consumed first). A bare `layer` modifier creates a
   * distinct anonymous layer and `layer(name)` references the named layer. An import whose
   * `supports()` condition is false is dropped. Imports that appear later, or have a malformed or
   * empty target, receive a bounded warning at the `@` token that never includes the target URL.
   *
   * `@media` and `@supports` rules may be nested in each other and in `@layer` blocks, within the
   * limits that apply to all nested rules. The contents of an `@supports` rule are kept only if its
   * condition is true. The contents of every `@media` rule are kept, and \ref Stylesheet exposes
   * those whose condition holds.
   *
   * @param str Input stylesheet string.
   * @param warningSink Sink to collect warnings (e.g. invalid selectors).
   * @param options What conditional rules are evaluated against.
   * @return Parsed stylesheet.
   */
  static Stylesheet Parse(std::string_view str, ParseWarningSink& warningSink,
                          const StylesheetParserOptions& options = {});

  /**
   * Reevaluate the media queries of a parsed stylesheet, without parsing it again.
   *
   * @param stylesheet Stylesheet to update.
   * @param environment Environment to evaluate against.
   * @return True if the rules, font faces or imports that apply may have changed.
   */
  static bool ApplyMediaEnvironment(Stylesheet& stylesheet, const MediaEnvironment& environment);

  /// A single replacement in the original stylesheet text.
  struct TextEdit {
    std::size_t offset;
    std::size_t removedLength;
    std::size_t insertedLength;
  };

  /**
   * Reparse a bounded qualified-rule window, or return nullopt for a full parse.
   * @param old Fully parsed stylesheet before the edit.
   * @param before Original stylesheet text.
   * @param after Updated stylesheet text.
   * @param edit Byte replacement in the original stylesheet.
   * @param changed Optional rule-window output, set only on success.
   */
  static std::optional<Stylesheet> TryReparseTextEdit(const Stylesheet& old,
                                                      std::string_view before,
                                                      std::string_view after, TextEdit edit,
                                                      EditedRuleWindow* changed = nullptr);
};

}  // namespace donner::css::parser
