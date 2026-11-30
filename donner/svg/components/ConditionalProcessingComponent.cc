#include "donner/svg/components/ConditionalProcessingComponent.h"

#include <algorithm>
#include <functional>

#include "donner/base/StringUtils.h"

namespace donner::svg::components {

namespace {

using ConditionalProcessingField = std::optional<RcString> ConditionalProcessingComponent::*;

ConditionalProcessingField FieldForConditionalProcessingAttribute(
    const xml::XMLQualifiedNameRef& name) {
  if (name == xml::XMLQualifiedNameRef("requiredFeatures")) {
    return &ConditionalProcessingComponent::requiredFeatures;
  }
  if (name == xml::XMLQualifiedNameRef("requiredExtensions")) {
    return &ConditionalProcessingComponent::requiredExtensions;
  }
  if (name == xml::XMLQualifiedNameRef("systemLanguage")) {
    return &ConditionalProcessingComponent::systemLanguage;
  }

  return nullptr;
}

}  // namespace

bool IsConditionalProcessingAttribute(const xml::XMLQualifiedNameRef& name) {
  return FieldForConditionalProcessingAttribute(name) != nullptr;
}

bool SetConditionalProcessingAttribute(ConditionalProcessingComponent& conditional,
                                       const xml::XMLQualifiedNameRef& name,
                                       std::string_view value) {
  const ConditionalProcessingField field = FieldForConditionalProcessingAttribute(name);
  if (field == nullptr) {
    return false;
  }

  conditional.*field = RcString(value);
  return true;
}

bool RemoveConditionalProcessingAttribute(ConditionalProcessingComponent& conditional,
                                          const xml::XMLQualifiedNameRef& name) {
  const ConditionalProcessingField field = FieldForConditionalProcessingAttribute(name);
  if (field == nullptr) {
    return false;
  }

  conditional.*field = std::nullopt;
  return true;
}

bool HasConditionalProcessingAttributes(const ConditionalProcessingComponent& conditional) {
  return conditional.requiredFeatures.has_value() || conditional.requiredExtensions.has_value() ||
         conditional.systemLanguage.has_value();
}

bool SystemLanguageMatches(std::string_view systemLanguage, std::string_view userLanguage) {
  for (const std::string_view rawTag : StringUtils::Split(systemLanguage, ',')) {
    const std::string_view tag = StringUtils::TrimWhitespace(rawTag);
    if (tag.empty()) {
      continue;
    }

    // A tag matches if it equals the user language, or if the user language is a prefix followed
    // by a subtag separator (e.g. tag "en-GB" matches user language "en"). Language tags are
    // case-insensitive per BCP 47.
    if (tag.size() == userLanguage.size()) {
      if (StringUtils::Equals<StringComparison::IgnoreCase>(tag, userLanguage)) {
        return true;
      }
    } else if (tag.size() > userLanguage.size() && tag[userLanguage.size()] == '-') {
      if (StringUtils::Equals<StringComparison::IgnoreCase>(tag.substr(0, userLanguage.size()),
                                                            userLanguage)) {
        return true;
      }
    }
  }

  return false;
}

std::optional<size_t> SystemLanguageMatchRank(std::string_view systemLanguage,
                                              std::span<const RcString> userLanguages) {
  for (size_t i = 0; i < userLanguages.size(); ++i) {
    if (SystemLanguageMatches(systemLanguage, userLanguages[i])) {
      return i;
    }
  }

  return std::nullopt;
}

std::vector<RcString> NormalizeSupportedExtensions(std::vector<RcString> extensions) {
  std::erase_if(extensions, [](const RcString& extension) {
    const std::string_view value(extension);
    return value.empty() || std::ranges::any_of(value, StringUtils::IsAsciiWhitespace);
  });
  std::ranges::sort(extensions, std::less<std::string_view>(),
                    [](const RcString& extension) { return std::string_view(extension); });
  const auto duplicates = std::ranges::unique(extensions, std::equal_to<std::string_view>(),
                                              [](const RcString& extension) {
                                                return std::string_view(extension);
                                              });
  extensions.erase(duplicates.begin(), duplicates.end());
  return extensions;
}

bool RequiredExtensionsSupported(std::string_view requiredExtensions,
                                 std::span<const RcString> supportedExtensions) {
  size_t position = 0;
  while (position < requiredExtensions.size()) {
    if (StringUtils::IsAsciiWhitespace(requiredExtensions[position])) {
      ++position;
      continue;
    }
    const size_t start = position;
    while (position < requiredExtensions.size() &&
           !StringUtils::IsAsciiWhitespace(requiredExtensions[position])) {
      ++position;
    }
    const std::string_view token = requiredExtensions.substr(start, position - start);
    if (!std::ranges::binary_search(supportedExtensions, token, std::less<std::string_view>(),
                                    [](const RcString& extension) {
                                      return std::string_view(extension);
                                    })) {
      return false;
    }
  }
  return true;
}

bool NonLanguageConditionalProcessingPasses(const ConditionalProcessingComponent& conditional,
                                            std::span<const RcString> supportedExtensions) {
  // `requiredFeatures` is deprecated in SVG2 and always evaluates to true (matching resvg, which
  // ignores it) - intentionally not checked here.
  return !conditional.requiredExtensions.has_value() ||
         RequiredExtensionsSupported(*conditional.requiredExtensions, supportedExtensions);
}

bool EvaluateConditionalProcessing(const ConditionalProcessingComponent& conditional,
                                   const ConditionalProcessingContext& context) {
  if (!NonLanguageConditionalProcessingPasses(conditional, context.supportedExtensions)) {
    return false;
  }

  if (conditional.systemLanguage.has_value()) {
    // The attribute passes if any user-preferred language matches. An empty language list
    // therefore evaluates any present `systemLanguage` to false.
    return SystemLanguageMatchRank(*conditional.systemLanguage, context.userLanguages).has_value();
  }

  return true;
}

bool EvaluateConditionalProcessing(const ConditionalProcessingComponent& conditional) {
  // Default user language list of `{"en"}`, matching resvg's default (the resvg-test-suite goldens
  // are rendered with it), and no declared extensions.
  static const std::vector<RcString> kDefaultUserLanguages = {RcString("en")};
  return EvaluateConditionalProcessing(
      conditional, ConditionalProcessingContext{.userLanguages = kDefaultUserLanguages});
}

}  // namespace donner::svg::components
