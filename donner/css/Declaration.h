#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "donner/base/RcString.h"
#include "donner/css/Rule.h"
#include "donner/css/VariableSubstitution.h"

namespace donner::css {

/**
 * Returns the form of a property name that comparisons use. Property names are ASCII
 * case-insensitive, so they are lowercased. Custom property names (`--*`) are case-sensitive and
 * stay unchanged.
 *
 * @param name Property name, without CSS escapes. Returned as is if it is already normalized,
 *   without a copy of its text.
 */
RcString NormalizePropertyName(RcString name);

/**
 * A declaration is a CSS name/value pair, such as `color: red;`.
 *
 * The name is a CSS identifier, and the value is a list of component values which can be parsed
 * into higher-level constructs, such as a transform: `transform: translate(10px, 20px);`.
 *
 * The `important` flag is set if the declaration ends with `!important`, and the tokens for
 * `!important` are not included in the `values` list.
 */
struct Declaration {
  /**
   * Construct a new Declaration object.
   *
   * @param name Name of the declaration.
   * @param values List of component values for the declaration.
   * @param sourceOffset Offset of the declaration name in the source string.
   * @param important Whether the declaration ends with `!important`.
   */
  Declaration(RcString name, std::vector<ComponentValue> values = {},
              const FileOffset& sourceOffset = FileOffset::Offset(0), bool important = false)
      : name(std::move(name)),
        values(std::move(values)),
        sourceOffset(sourceOffset),
        sourceRange{sourceOffset, sourceOffset},
        important(important),
        variableReferences(this->values.empty() ? VariableReferences::None
                                                : InspectVariableReferences(this->values)) {}

  /// Destructor.
  ~Declaration() = default;

  // Copy and move constructors and assignment operators.
  /// Copy constructor.
  Declaration(const Declaration& other) = default;
  /// Move constructor.
  Declaration(Declaration&& other) noexcept = default;
  /// Copy assignment operator.
  Declaration& operator=(const Declaration& other) = default;
  /// Move assignment operator.
  Declaration& operator=(Declaration&& other) noexcept = default;

  /// Equality operator.
  bool operator==(const Declaration& other) const {
    return name == other.name && values == other.values && sourceOffset == other.sourceOffset &&
           sourceRange == other.sourceRange && important == other.important;
  }

  /**
   * Serialize this declaration back to its CSS text representation, e.g. `fill: red`.
   */
  std::string toCssText() const;

  /**
   * Output a human-readable representation of the declaration to a stream.
   *
   * @param os Output stream.
   * @param declaration Declaration to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const Declaration& declaration);

  /// Name of the declaration. Parsers store the result of \ref NormalizePropertyName, and
  /// \ref authoredNameRange has the authored spelling.
  RcString name;
  std::vector<ComponentValue> values;  ///< List of component values for the declaration.
  FileOffset sourceOffset;             ///< Offset of the declaration name in the source string.

  /**
   * Source byte range of the declaration in the stylesheet or `style=""` attribute, from the
   * first byte of the name to the offset *of* the last consumed value token.
   *
   * For `fill: red`, `sourceRange.start` points at `f` and `sourceRange.end` points at `r`
   * (the start of the last value token, not past its last byte). This is deliberately a
   * best-effort approximation: structured-editing callers that need a byte-perfect end to
   * splice into a `style=""` value can compute the trailing bound from the source text by
   * scanning forward from `sourceRange.end` to the `;`, closing brace, or end-of-input.
   *
   * `sourceRange.start == sourceRange.end` means "no consumed value tokens" - either the
   * parser failed partway, or the caller constructed the `Declaration` directly without
   * going through `DeclarationListParser`.
   */
  SourceRange sourceRange;
  /// Serialized declaration bytes, computed once by the parser for cascade-work accounting.
  std::size_t sourceByteSize = 0;
  /// Byte length of the authored identifier, including CSS escapes. Zero means unavailable.
  std::uint32_t nameSourceByteLength = 0;
  /// Offsets relative to the declaration name. They survive relocation of an untouched rule.
  struct AuthoredLayout {
    std::size_t colonEnd = 0;
    std::size_t end = 0;
    std::size_t importantStart = 0;
    /// Whether an unclosed comment follows the value, up to the end of the source. Set only by
    /// \c ParseOnlyDeclarations; always false for a declaration in a style sheet.
    bool endsInComment = false;
  } authored;
  /// Precise editable spans. Synthetic or incomplete constructs have no such range.
  [[nodiscard]] std::optional<SourceRange> authoredNameRange() const;
  [[nodiscard]] std::optional<SourceRange> authoredValueRange() const;
  [[nodiscard]] std::optional<SourceRange> authoredPriorityRange() const;
  [[nodiscard]] std::optional<SourceRange> authoredDeclarationRange() const;
  bool important = false;  ///< Whether the declaration ends with `!important`.
  /// Syntax classification of the values at construction or parser finalization.
  VariableReferences variableReferences = VariableReferences::None;
};

/**
 * Return value of parsers that may return either a declaration or an AtRule, specifically \ref
 * donner::css::parser::DeclarationListParser::Parse.
 */
struct DeclarationOrAtRule {
  /**
   * The value of a DeclarationOrAtRule is either a Declaration, an AtRule, or an InvalidRule, and
   * is stored within this variant.
   */
  using Type = std::variant<Declaration, AtRule, InvalidRule>;

  /// The value of the DeclarationOrAtRule.
  Type value;

  /**
   * Construct a new DeclarationOrAtRule object with any of the \ref Type values.
   *
   * @param value Declaration value.
   */
  /* implicit */ DeclarationOrAtRule(Type&& value);

  /// Equality operator.
  bool operator==(const DeclarationOrAtRule& other) const;

  /**
   * Output a human-readable representation of the declaration or AtRule to a stream.
   *
   * @param os Output stream.
   * @param declOrAt DeclarationOrAtRule to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const DeclarationOrAtRule& declOrAt) {
    std::visit([&os](auto&& v) { os << v; }, declOrAt.value);
    return os;
  }
};

/**
 * An item parsed from a CSS block's contents per CSS Syntax Level 3 `#consume-block-contents`:
 * either a \ref Declaration, an \ref AtRule, or a nested \ref QualifiedRule.
 */
struct BlockContentsItem {
  /// Variant for the different block-contents item types.
  using Type = std::variant<Declaration, AtRule, QualifiedRule>;

  /// Item value.
  Type value;

  /**
   * Construct a BlockContentsItem from any \ref Type alternative.
   *
   * @param value Item value.
   */
  /* implicit */ BlockContentsItem(Type&& value) : value(std::move(value)) {}

  /// Equality operator.
  bool operator==(const BlockContentsItem& other) const = default;

  /**
   * Output a human-readable representation of the block-contents item to a stream.
   *
   * @param os Output stream.
   * @param item Item to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const BlockContentsItem& item) {
    std::visit([&os](auto&& v) { os << v; }, item.value);
    return os;
  }
};

/// The source edit that makes an implicitly closed declaration safe to extend.
struct StyleDeclarationEofClosure {
  bool removeTrailingEscape = false;  ///< Drop a reverse solidus ignored at string EOF.
  std::string suffix;                 ///< Explicit closers in innermost-to-outermost order.
};

/// Finish the trailing constructs recovered at EOF before adding another declaration.
/// @param declaration Parsed declaration whose trailing constructs were recovered.
/// @param spelling Authored declaration text through EOF, starting at its source offset.
/// @return The minimal trailing edit, empty when no recovery is needed.
StyleDeclarationEofClosure closeStyleDeclarationAtEof(const Declaration& declaration,
                                                      std::string_view spelling);

/**
 * Merge two sets of CSS declarations, where \p updates override declarations in \p existing that
 * have the same property name (case-insensitive). Unrelated existing declarations are preserved.
 * Duplicate property names within \p updates are deduplicated, keeping the last occurrence.
 *
 * @param existing Existing declarations.
 * @param updates Updated declarations to apply.
 * @param existingSpellings Optional original text, in the same order as existing.
 * @param updateSpellings Optional original text, in the same order as updates.
 * @return Merged style string with declarations separated by "; ".
 */
std::string mergeStyleDeclarations(std::span<const Declaration> existing,
                                   std::span<const Declaration> updates,
                                   std::span<const std::string_view> existingSpellings = {},
                                   std::span<const std::string_view> updateSpellings = {});

}  // namespace donner::css
