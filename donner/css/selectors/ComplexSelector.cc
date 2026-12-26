#include "donner/css/selectors/ComplexSelector.h"

namespace donner::css {

namespace {

bool IsValidCompoundPosition(const CompoundSelector& compound, bool isLast) {
  if (!compound.isValid()) {
    return false;
  }
  bool seenPseudoElement = false;
  for (const auto& simple : compound.entries) {
    if (std::holds_alternative<PseudoElementSelector>(simple)) {
      if (!isLast || seenPseudoElement) {
        return false;
      }
      seenPseudoElement = true;
    } else if (seenPseudoElement) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool ComplexSelector::isValid() const {
  if (entries.empty()) {
    return false;
  }

  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (!IsValidCompoundPosition(entries[i].compoundSelector, i + 1 == entries.size())) {
      return false;
    }
  }

  return true;
}

PseudoElementKind ComplexSelector::pseudoElement() const {
  if (entries.empty()) {
    return PseudoElementKind::None;
  }
  for (const auto& simple : entries.back().compoundSelector.entries) {
    if (const auto* pseudo = std::get_if<PseudoElementSelector>(&simple)) {
      return pseudo->kind();
    }
  }
  return PseudoElementKind::None;
}

Specificity::ABC ComplexSelector::computeSpecificity() const {
  Specificity::ABC result;

  for (const auto& entry : entries) {
    for (const auto& subEntry : entry.compoundSelector.entries) {
      std::visit(
          [&result](auto&& v) {
            using Type = std::remove_cvref_t<decltype(v)>;

            if constexpr (std::is_same_v<Type, IdSelector>) {
              ++result.a;
            } else if constexpr (std::is_same_v<Type, ClassSelector> ||
                                 std::is_same_v<Type, AttributeSelector>) {
              ++result.b;
            } else if constexpr (std::is_same_v<Type, PseudoClassSelector>) {
              const Specificity::ABC pseudoAbc = v.computeSpecificity();

              result.a += pseudoAbc.a;
              result.b += pseudoAbc.b;
              result.c += pseudoAbc.c;
            } else if constexpr (std::is_same_v<Type, TypeSelector>) {
              // Ignore the universal selector.
              if (!v.isUniversal()) {
                ++result.c;
              }
            } else if constexpr (std::is_same_v<Type, NestingSelector>) {
              // An unresolved top-level `&` has specificity (0, 0, 0) per CSS Nesting 1.
            } else {
              static_assert(std::is_same_v<Type, PseudoElementSelector>);
              ++result.c;
            }
          },
          subEntry);
    }
  }

  return result;
}

/// Ostream output operator for \ref ComplexSelector, outputs debug strings e.g.
/// "ComplexSelector(CompoundSelector(TypeSelector(name)))"
std::ostream& operator<<(std::ostream& os, const ComplexSelector& obj) {
  os << "ComplexSelector(";
  bool first = true;
  for (auto& entry : obj.entries) {
    if (first) {
      first = false;
      os << entry.compoundSelector;
    } else {
      os << " " << entry.combinator << " " << entry.compoundSelector;
    }
  }
  return os << ")";
}

}  // namespace donner::css
