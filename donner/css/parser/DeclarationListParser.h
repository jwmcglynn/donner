#pragma once
/// @file

#include <cstddef>
#include <string_view>
#include <vector>

#include "donner/css/Declaration.h"

namespace donner::css::parser {

/**
 * Parse a CSS declaration list, which can be either from an HTML/SVG style attribute, or from the
 * list of component values from within a rule.
 *
 * For example, the following is a valid declaration list:
 * ```
 * color: red; background-color: blue; font-size: 12px;
 * ```
 */
class DeclarationListParser {
public:
  /// Maximum declarations or at-rules retained from one declaration list.
  static constexpr std::size_t kMaximumDeclarations = 4096;
  /// Maximum component values parsed across one declaration list.
  static constexpr std::size_t kMaximumComponentValues = 64 * 1024;

  /// Parsing work observed before a declaration list finishes or reaches a limit.
  struct SecurityStats {
    std::size_t declarations = 0;     ///< Result entries emitted, including invalid placeholders.
    std::size_t componentValues = 0;  ///< Component-value budget/accounting count.
    bool rejected = false;            ///< Whether a parsing limit rejected input.
  };

  /**
   * Parse a HTML/SVG style attribute, corresponding to a CSS <declaration-list>.
   *
   * @param str Input string.
   * @param securityStats Optional destination for bounded parsing counters.
   * @return Parsed declaration list.
   */
  static std::vector<DeclarationOrAtRule> Parse(std::string_view str,
                                                SecurityStats* securityStats = nullptr);

  /**
   * Parse a HTML/SVG style attribute, corresponding to a CSS <declaration-list>, but only returns
   * the list of declarations, skipping any at-rules when parsing.
   *
   * @param str Input string.
   * @param securityStats Optional destination for bounded parsing counters.
   * @param authoredSpellings Optional parallel output borrowing each declaration's original text
   * from \p str, excluding the terminating semicolon.
   * @return Parsed declaration list.
   */
  static std::vector<Declaration> ParseOnlyDeclarations(
      std::string_view str, SecurityStats* securityStats = nullptr,
      std::vector<std::string_view>* authoredSpellings = nullptr);

  /**
   * Parse a list of component values, from a Rule definition, corresponding to a CSS
   * <declaration-list>.
   *
   * @param components List of component values.
   * @param securityStats Optional destination for bounded parsing counters.
   * @return Parsed declaration list.
   */
  static std::vector<Declaration> ParseRuleDeclarations(std::span<ComponentValue> components,
                                                        SecurityStats* securityStats = nullptr);

  /**
   * Parse a CSS block's contents from a string, per CSS Syntax Level 3 `#parse-block-contents` /
   * `#consume-block-contents`, returning declarations, at-rules, and nested qualified rules in
   * source order.
   *
   * @param str Input block contents string.
   * @param securityStats Optional destination for bounded parsing counters.
   * @return Parsed block contents items in source order.
   */
  static std::vector<BlockContentsItem> ParseBlockContents(std::string_view str,
                                                           SecurityStats* securityStats = nullptr);

  /**
   * Parse a CSS block's contents from a span of component values (such as a rule's curly block),
   * per CSS Syntax Level 3 `#consume-block-contents`, returning declarations, at-rules, and nested
   * qualified rules in source order.
   *
   * @param components List of component values from the block.
   * @param securityStats Optional destination for bounded parsing counters.
   * @return Parsed block contents items in source order.
   */
  static std::vector<BlockContentsItem> ParseBlockContents(std::span<ComponentValue> components,
                                                           SecurityStats* securityStats = nullptr);
};

}  // namespace donner::css::parser
