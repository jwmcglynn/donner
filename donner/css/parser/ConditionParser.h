#pragma once
/// @file

#include <optional>
#include <span>
#include <string_view>

#include "donner/css/ComponentValue.h"
#include "donner/css/Declaration.h"
#include "donner/css/MediaEnvironment.h"

namespace donner::css::parser {

/// Reports whether the CSS consumer accepts a declaration, for `@supports` conditions.
using SupportsDeclarationFn = bool (*)(const Declaration& declaration);

/// Result of evaluating a media query list.
struct MediaQueryResult {
  bool matches = false;  ///< Whether at least one query of the list matches, or the list is empty.
  /// Whether a part of the list is malformed or uses a feature or value that is not supported.
  /// Such a part never makes a query match, even when it is negated.
  bool hasUnknownPart = false;
};

/**
 * Evaluate a `<media-query-list>`, see https://www.w3.org/TR/mediaqueries-4/#mq-syntax.
 *
 * A query that does not follow the grammar never matches and does not affect the other queries of
 * the list. Relative lengths use the initial font size, as the specification requires.
 *
 * @param query Component values of the list, such as the prelude of an `@media` rule.
 * @param environment Media environment to evaluate against.
 */
MediaQueryResult EvaluateMediaQueryList(std::span<const ComponentValue> query,
                                        const MediaEnvironment& environment);

/**
 * Evaluate a `<media-query-list>` in text form, such as the `media` attribute of \ref xml_style.
 *
 * @param query Media query list.
 * @param environment Media environment to evaluate against.
 */
MediaQueryResult EvaluateMediaQueryList(std::string_view query,
                                        const MediaEnvironment& environment);

/**
 * Evaluate a `<supports-condition>`, see https://www.w3.org/TR/css-conditional-4/#at-supports-ext.
 *
 * @param condition Component values of the condition, such as the prelude of an `@supports` rule.
 * @param supportsDeclaration Decides whether one declaration is supported. No declaration is
 *   supported when this is null.
 * @return Whether the condition is true, or std::nullopt if it does not follow the grammar.
 */
std::optional<bool> EvaluateSupportsCondition(std::span<const ComponentValue> condition,
                                              SupportsDeclarationFn supportsDeclaration);

/**
 * Evaluate the argument of an `@import` rule's `supports()` function, which is either a
 * `<supports-condition>` or a single declaration.
 *
 * @param argument Component values inside the function.
 * @param supportsDeclaration Decides whether one declaration is supported.
 * @return Whether the condition is true, or std::nullopt if it does not follow the grammar.
 */
std::optional<bool> EvaluateImportSupports(std::span<const ComponentValue> argument,
                                           SupportsDeclarationFn supportsDeclaration);

}  // namespace donner::css::parser
