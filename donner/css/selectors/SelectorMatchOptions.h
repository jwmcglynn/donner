#pragma once
/// @file

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "donner/base/element/ElementLike.h"

namespace donner::css {

/// Supported pseudo-element kinds for targeted selector matching.
enum class PseudoElementKind : uint8_t {
  None,         ///< Ordinary element (no pseudo-element).
  FirstLine,    ///< `::first-line` (or legacy `:first-line`).
  FirstLetter,  ///< `::first-letter` (or legacy `:first-letter`).
};

/** Aggregate bound on selector work: element visits and bounded chunks of text inspection. */
class SelectorTraversalBudget {
public:
  /// Maximum work steps in one aggregate cascade or standalone match.
  static constexpr std::size_t kMaximumSteps = 4 * 1024 * 1024;
  /// Number of inspected text bytes charged per work step.
  static constexpr std::size_t kTextBytesPerStep = 64;

  SelectorTraversalBudget() = default;
  /// Create an aggregate selector traversal budget with a caller-selected work-step ceiling.
  /// @param maximumSteps Maximum work steps to admit.
  explicit SelectorTraversalBudget(std::size_t maximumSteps) : maximumSteps_(maximumSteps) {}

  /// Consume one work step, returning false once the limit is reached.
  [[nodiscard]] bool consume() {
    if (rejected_ || steps_ >= maximumSteps_) {
      rejected_ = true;
      return false;
    }
    ++steps_;
    return true;
  }

  /// Charge one work step per bounded chunk of inspected text bytes.
  /// @param byteCount Number of text bytes to inspect.
  [[nodiscard]] bool consumeTextBytes(std::size_t byteCount) {
    if (byteCount == 0) {
      return !rejected_;
    }
    const std::size_t steps = (byteCount - 1) / kTextBytesPerStep + 1;
    if (rejected_ || steps > maximumSteps_ - steps_) {
      steps_ = maximumSteps_;
      rejected_ = true;
      return false;
    }
    steps_ += steps;
    return true;
  }

  /// Admit a complete previously measured traversal or leave the budget unchanged.
  [[nodiscard]] bool tryConsumeMeasured(std::size_t count) {
    if (rejected_ || count > maximumSteps_ - steps_) {
      return false;
    }
    steps_ += count;
    return true;
  }

  /// Create an independent traversal share of the remaining allowance, preserving refusal.
  [[nodiscard]] SelectorTraversalBudget share(std::size_t requested) const {
    SelectorTraversalBudget child(std::min(requested, maximumSteps_ - steps_));
    child.rejected_ = rejected_;
    return child;
  }

  /// Work steps charged to this budget.
  [[nodiscard]] std::size_t steps() const { return steps_; }
  /// Whether a traversal exceeded the visit ceiling.
  [[nodiscard]] bool rejected() const { return rejected_; }
  /// Configured maximum work steps.
  [[nodiscard]] std::size_t maximumSteps() const { return maximumSteps_; }

  /// Clear accumulated work steps and rejection state while preserving the ceiling.
  void reset() {
    steps_ = 0;
    rejected_ = false;
  }

private:
  std::size_t steps_ = 0;
  bool rejected_ = false;
  std::size_t maximumSteps_ = kMaximumSteps;
};

/** Navigation that charges both visible elements and adapter-specific skipped nodes.
 * @tparam T Element-like value.
 */
template <ElementLike T>
class SelectorTraversalNavigation {
public:
  /// Bind navigation to one aggregate match budget. @param budget Shared work budget.
  explicit SelectorTraversalNavigation(SelectorTraversalBudget* budget) : budget_(budget) {}
  /// Get the first child under the shared budget. @param element Reference element.
  std::optional<T> firstChild(const T& element) const {
    if (budget_ != nullptr && !budget_->consume()) {
      return std::nullopt;
    }
    if constexpr (requires { element.firstChild(budget_); }) {
      return element.firstChild(budget_);
    }
    return element.firstChild();
  }
  /// Get the last child under the shared budget. @param element Reference element.
  std::optional<T> lastChild(const T& element) const {
    if (budget_ != nullptr && !budget_->consume()) {
      return std::nullopt;
    }
    if constexpr (requires { element.lastChild(budget_); }) {
      return element.lastChild(budget_);
    }
    return element.lastChild();
  }
  /// Get the preceding sibling under the shared budget. @param element Reference element.
  std::optional<T> previousSibling(const T& element) const {
    if (budget_ != nullptr && !budget_->consume()) {
      return std::nullopt;
    }
    if constexpr (requires { element.previousSibling(budget_); }) {
      return element.previousSibling(budget_);
    }
    return element.previousSibling();
  }
  /// Get the following sibling under the shared budget. @param element Reference element.
  std::optional<T> nextSibling(const T& element) const {
    if (budget_ != nullptr && !budget_->consume()) {
      return std::nullopt;
    }
    if constexpr (requires { element.nextSibling(budget_); }) {
      return element.nextSibling(budget_);
    }
    return element.nextSibling();
  }

private:
  SelectorTraversalBudget* budget_;
};

/**
 * Options for matching a selector against an element.
 *
 * This is used to pass additional information to the matching algorithm, such as the element to
 * match against for relative queries.
 *
 * @tparam T A type that fulfills the ElementLike concept, matching the \ref Selector::matches
 * method.
 */
template <ElementLike T>
struct SelectorMatchOptions {
  const T* relativeToElement =
      nullptr;  ///< Enables relative querying and uses this element as the reference point. For
                ///< example, `> div` will match `div` that is a child of `relativeToElement`.
  const T* scopeElement = nullptr;  ///< Element to match against `:scope` queries. Cannot be
                                    ///< matched directly, but can be used for relative matching.
  SelectorTraversalBudget* traversalBudget = nullptr;  ///< Shared selector-work budget.
  bool allowScopeOnlyMatch = false;  ///< Permit scope-only ancestor and filter matching.
  PseudoElementKind pseudoElement =
      PseudoElementKind::None;  ///< Pseudo-element target being matched, or None for elements.
};

namespace details {

/// Advance \p pos across bytes in \p text matching (or not matching) CSS whitespace separators
/// (`" \t\n\f\r"`), charging 1 step per \ref SelectorTraversalBudget::kTextBytesPerStep bytes
/// inspected so long runs of whitespace or tokens stop immediately on budget exhaustion.
inline bool AdvanceSelectorTokenScan(std::string_view text, std::size_t& pos,
                                     std::size_t& chargedBytes, bool skipSeparators,
                                     SelectorTraversalBudget* traversalBudget) {
  constexpr std::string_view kSeparators = " \t\n\f\r";
  while (pos < text.size()) {
    const std::size_t chunkEnd =
        std::min(text.size(), pos + SelectorTraversalBudget::kTextBytesPerStep);
    if (traversalBudget != nullptr && chunkEnd > chargedBytes) {
      if (!traversalBudget->consume()) {
        return false;
      }
      chargedBytes += SelectorTraversalBudget::kTextBytesPerStep;
    }
    const std::string_view chunk = text.substr(pos, chunkEnd - pos);
    const std::size_t found =
        skipSeparators ? chunk.find_first_not_of(kSeparators) : chunk.find_first_of(kSeparators);
    if (found != std::string_view::npos) {
      pos += found;
      return true;
    }
    pos = chunkEnd;
  }
  return true;
}

/// Lazily scan CSS whitespace-separated tokens in \p text under \p traversalBudget, returning true
/// as soon as \p predicate matches a token without scanning or allocating the remainder of \p text.
template <typename Predicate>
bool MatchesWhitespaceTokenBudgeted(std::string_view text, SelectorTraversalBudget* traversalBudget,
                                    Predicate&& predicate) {
  std::size_t pos = 0;
  std::size_t chargedBytes = 0;
  while (pos < text.size()) {
    if (!AdvanceSelectorTokenScan(text, pos, chargedBytes, /*skipSeparators=*/true,
                                  traversalBudget)) {
      return false;
    }
    if (pos >= text.size()) {
      return false;
    }
    const std::size_t tokenStart = pos;
    if (!AdvanceSelectorTokenScan(text, pos, chargedBytes, /*skipSeparators=*/false,
                                  traversalBudget)) {
      return false;
    }
    if (predicate(text.substr(tokenStart, pos - tokenStart))) {
      return true;
    }
  }
  return false;
}

}  // namespace details

}  // namespace donner::css
