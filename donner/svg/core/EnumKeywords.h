#pragma once
/// @file

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include "donner/base/Utils.h"

namespace donner::svg {

/**
 * Get the attribute keyword of an enumeration value.
 *
 * @param keywords Keywords of the enumeration, in the order of its enumerators.
 * @param value Enumeration value.
 */
template <typename Enum>
constexpr std::string_view KeywordFromEnum(std::span<const std::string_view> keywords, Enum value) {
  const auto index = static_cast<std::size_t>(value);
  UTILS_RELEASE_ASSERT(index < keywords.size());
  return keywords[index];
}

/**
 * Find the enumeration value of an attribute keyword. Keywords are case-sensitive.
 *
 * @param keywords Keywords of the enumeration, in the order of its enumerators.
 * @param value Attribute value.
 * @return The enumeration value, or \c std::nullopt if \p value is not one of the keywords.
 */
template <typename Enum>
constexpr std::optional<Enum> FindEnumKeyword(std::span<const std::string_view> keywords,
                                              std::string_view value) {
  for (std::size_t i = 0; i < keywords.size(); ++i) {
    if (keywords[i] == value) {
      return static_cast<Enum>(i);
    }
  }
  return std::nullopt;
}

/**
 * Parse an attribute keyword, see \ref FindEnumKeyword.
 *
 * @param keywords Keywords of the enumeration, in the order of its enumerators.
 * @param value Attribute value.
 * @param initial Returned if \p value is not one of the keywords.
 */
template <typename Enum>
constexpr Enum EnumFromKeyword(std::span<const std::string_view> keywords, std::string_view value,
                               Enum initial) {
  return FindEnumKeyword<Enum>(keywords, value).value_or(initial);
}

}  // namespace donner::svg
