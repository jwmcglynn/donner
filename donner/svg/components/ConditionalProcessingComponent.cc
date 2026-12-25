#include "donner/svg/components/ConditionalProcessingComponent.h"

#include <algorithm>
#include <array>
#include <functional>

#include "donner/base/StringUtils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"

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

/**
 * Visit each whitespace-separated entry of a `requiredExtensions` value.
 *
 * @param requiredExtensions Raw attribute value.
 * @param visit Called with each entry; returns false to stop.
 * @return false if \p visit stopped the walk.
 */
template <typename Visitor>
bool VisitRequiredExtensions(std::string_view requiredExtensions, const Visitor& visit) {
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
    if (!visit(requiredExtensions.substr(start, position - start))) {
      return false;
    }
  }
  return true;
}

/// Visit each non-empty comma-separated entry of a `systemLanguage` value, as above.
template <typename Visitor>
bool VisitSystemLanguages(std::string_view systemLanguage, const Visitor& visit) {
  size_t start = 0;
  while (start < systemLanguage.size()) {
    const size_t end = std::min(systemLanguage.find(',', start), systemLanguage.size());
    const std::string_view tag =
        StringUtils::TrimWhitespace(systemLanguage.substr(start, end - start));
    if (!tag.empty() && !visit(tag)) {
      return false;
    }
    start = end + 1;
  }
  return true;
}

/// Whether \p tag equals \p userLanguage, or \p userLanguage is a prefix of it followed by a
/// subtag separator (e.g. tag "en-GB" matches user language "en"). Language tags are
/// case-insensitive per BCP 47.
bool LanguageTagMatches(std::string_view tag, std::string_view userLanguage) {
  if (tag.size() > userLanguage.size() && tag[userLanguage.size()] == '-') {
    tag = tag.substr(0, userLanguage.size());
  }
  return StringUtils::Equals<StringComparison::IgnoreCase>(tag, userLanguage);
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
  return !VisitSystemLanguages(systemLanguage, [userLanguage](std::string_view tag) {
    return !LanguageTagMatches(tag, userLanguage);
  });
}

std::vector<RcString> SplitRequiredExtensions(std::string_view requiredExtensions) {
  std::vector<RcString> result;
  VisitRequiredExtensions(requiredExtensions, [&result](std::string_view extension) {
    result.emplace_back(extension);
    return true;
  });
  return result;
}

std::vector<RcString> SplitSystemLanguage(std::string_view systemLanguage) {
  std::vector<RcString> result;
  VisitSystemLanguages(systemLanguage, [&result](std::string_view tag) {
    result.emplace_back(tag);
    return true;
  });
  return result;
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
  const auto duplicates =
      std::ranges::unique(extensions, std::equal_to<std::string_view>(),
                          [](const RcString& extension) { return std::string_view(extension); });
  extensions.erase(duplicates.begin(), duplicates.end());
  return extensions;
}

bool RequiredExtensionsSupported(std::string_view requiredExtensions,
                                 std::span<const RcString> supportedExtensions) {
  // Per SVG 2 section 5.6.4, a present `requiredExtensions` attribute with an empty (or
  // whitespace-only) list evaluates to false.
  bool hasTokens = false;
  return VisitRequiredExtensions(
             requiredExtensions,
             [&](std::string_view extension) {
               hasTokens = true;
               return std::ranges::binary_search(
                   supportedExtensions, extension, std::less<std::string_view>(),
                   [](const RcString& supported) { return std::string_view(supported); });
             }) &&
         hasTokens;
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

namespace {

/**
 * Returns true if the element type participates in `<switch>` child selection. Per the SVG spec,
 * `<switch>` evaluates conditional processing attributes only on its direct children that are
 * directly-rendered element types (`a`, `foreignObject`, `g`, `svg`, `switch`, `text`, `use`,
 * `image`, and graphical shape elements). Any other child (descriptive elements such as
 * `title`/`desc`/`metadata`, `defs`, `symbol`, and unknown elements) is ignored and does not
 * consume the selection slot.
 *
 * This is a positive whitelist of directly-rendered types, so non-rendered children are excluded
 * regardless of whether they are currently typed as \ref ElementType::Unknown or gain a dedicated
 * element type later (e.g. `title`/`desc`/`metadata`).
 */
bool IsSwitchProcessedElementType(ElementType type) {
  constexpr std::array kSwitchProcessedTypes = {
      ElementType::A,       ElementType::Circle,   ElementType::Ellipse, ElementType::ForeignObject,
      ElementType::G,       ElementType::Image,    ElementType::Line,    ElementType::Path,
      ElementType::Polygon, ElementType::Polyline, ElementType::Rect,    ElementType::SVG,
      ElementType::Switch,  ElementType::Text,     ElementType::Use,
  };
  return std::ranges::find(kSwitchProcessedTypes, type) != kSwitchProcessedTypes.end();
}

/**
 * Selection score for one `<switch>` child. Ineligible children (wrong element type, failing
 * non-language conditionals, or unmatched `systemLanguage`) never render. Eligible children
 * either carry a language rank or match unconditionally at their document position.
 */
struct SwitchChildScore {
  bool eligible = false;
  bool hasLanguage = false;
  size_t languageRank = 0;
};

/**
 * Scores one `<switch>` child for selection against the user's preferred languages and the
 * declared extensions.
 *
 * @param registry Document registry holding the child entity.
 * @param child Direct child entity of the `<switch>` element (or its shadow instance).
 * @param context User languages, in priority order, and declared extensions.
 * @return The child's selection score.
 */
SwitchChildScore ScoreSwitchChild(Registry& registry, Entity child,
                                  const ConditionalProcessingContext& context) {
  const auto* shadowEntityComponent = registry.try_get<ShadowEntityComponent>(child);
  const EntityHandle childDataHandle(
      registry, shadowEntityComponent ? shadowEntityComponent->lightEntity : child);

  const auto* typeComponent = childDataHandle.try_get<ElementTypeComponent>();
  if (!typeComponent || !IsSwitchProcessedElementType(typeComponent->type())) {
    return {};
  }

  const auto* conditional = childDataHandle.try_get<ConditionalProcessingComponent>();
  if (conditional &&
      !NonLanguageConditionalProcessingPasses(*conditional, context.supportedExtensions)) {
    return {};
  }

  if (!conditional || !conditional->systemLanguage.has_value()) {
    return {.eligible = true, .hasLanguage = false, .languageRank = 0};
  }

  const std::optional<size_t> rank =
      SystemLanguageMatchRank(*conditional->systemLanguage, context.userLanguages);
  if (!rank.has_value()) {
    return {};
  }
  return {.eligible = true, .hasLanguage = true, .languageRank = *rank};
}

}  // namespace

Entity SelectSwitchChild(Registry& registry, Entity switchEntity,
                         const ConditionalProcessingContext& context) {
  Entity bestChild = entt::null;
  std::optional<size_t> bestRank;

  for (Entity cur = registry.get<donner::components::TreeComponent>(switchEntity).firstChild();
       cur != entt::null;
       cur = registry.get<donner::components::TreeComponent>(cur).nextSibling()) {
    const SwitchChildScore score = ScoreSwitchChild(registry, cur, context);
    if (!score.eligible) {
      continue;
    }

    if (!score.hasLanguage) {
      return bestChild != entt::null ? bestChild : cur;
    }

    if (!bestRank.has_value() || score.languageRank < *bestRank) {
      bestChild = cur;
      bestRank = score.languageRank;
    }
  }

  return bestChild;
}

}  // namespace donner::svg::components
