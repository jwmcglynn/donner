#include "donner/editor/StyleSourceAnnotations.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/FileOffset.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/StringUtils.h"
#include "donner/base/VectorMap.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/css/CSS.h"
#include "donner/css/Declaration.h"
#include "donner/css/Specificity.h"
#include "donner/editor/ReferenceFanout.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {
namespace {

constexpr css::Specificity kPresentationSpecificity = css::Specificity::FromABC(0, 0, 0);

struct FanoutBudget {
  std::size_t remaining = kMaximumStyleSourceFanoutWork;
  bool exhausted = false;

  [[nodiscard]] bool consume(std::size_t cost = 1u) {
    if (cost > remaining) {
      remaining = 0;
      exhausted = true;
      return false;
    }
    remaining -= cost;
    return true;
  }
};

std::size_t CombineHash(std::size_t seed, std::size_t value) {
  return seed ^ (value + 0x9e3779b9u + (seed << 6u) + (seed >> 2u));
}

struct ContributionKey {
  StyleContributionKind kind = StyleContributionKind::StylesheetDeclaration;
  Entity elementEntity = entt::null;
  Entity stylesheetEntity = entt::null;
  std::size_t ruleIndex = 0;
  std::size_t declarationIndex = 0;
  std::string propertyName;

  bool operator==(const ContributionKey& other) const = default;
};

struct ContributionKeyHash {
  std::size_t operator()(const ContributionKey& key) const noexcept {
    std::size_t h = std::hash<std::uint64_t>{}(static_cast<std::uint64_t>(key.kind));
    h = CombineHash(h, std::hash<std::uint64_t>{}(
                           static_cast<std::uint64_t>(entt::to_integral(key.elementEntity))));
    h = CombineHash(h, std::hash<std::uint64_t>{}(
                           static_cast<std::uint64_t>(entt::to_integral(key.stylesheetEntity))));
    h = CombineHash(h, std::hash<std::size_t>{}(key.ruleIndex));
    h = CombineHash(h, std::hash<std::size_t>{}(key.declarationIndex));
    h = CombineHash(h, std::hash<std::string>{}(key.propertyName));
    return h;
  }
};

using ContributionIndexMap = std::unordered_map<ContributionKey, std::size_t, ContributionKeyHash>;

struct RuleKey {
  Entity stylesheetEntity = entt::null;
  std::size_t ruleIndex = 0;

  bool operator==(const RuleKey& other) const = default;
};

struct RuleKeyHash {
  std::size_t operator()(const RuleKey& key) const noexcept {
    const std::size_t h = std::hash<std::uint64_t>{}(
        static_cast<std::uint64_t>(entt::to_integral(key.stylesheetEntity)));
    return CombineHash(h, std::hash<std::size_t>{}(key.ruleIndex));
  }
};

using StylesheetRuleMap = std::unordered_map<RuleKey, const svg::SVGStylesheetRule*, RuleKeyHash>;

struct CascadeEntry {
  std::optional<std::size_t> contributionIndex;
  std::string propertyName;
  css::Specificity specificity;
  std::optional<css::Declaration> declaration;
  std::string presentationValue;
};

struct Winner {
  css::Specificity specificity;
  std::size_t order = 0;
  std::optional<std::size_t> contributionIndex;
};

struct FragmentReference {
  std::string fragmentId;
  std::optional<svg::SVGElement> referencingElement;
};

[[nodiscard]] std::optional<SourceByteRange> ToByteRange(const SourceRange& range,
                                                         std::size_t sourceSize) {
  if (!range.start.offset.has_value() || !range.end.offset.has_value()) {
    return std::nullopt;
  }

  const std::size_t start = *range.start.offset;
  const std::size_t end = *range.end.offset;
  if (start > end || start > sourceSize) {
    return std::nullopt;
  }

  return SourceByteRange{start, std::min(end, sourceSize)};
}

[[nodiscard]] std::string TagNameForElement(const svg::SVGElement& element) {
  if (std::optional<xml::XMLQualifiedName> tagName = element.tryTagName()) {
    return std::string(tagName->name);
  }

  return "element";
}

[[nodiscard]] bool HasAncestorNamed(const svg::SVGElement& element, std::string_view tagName) {
  for (std::optional<svg::SVGElement> ancestor = element.parentElement(); ancestor.has_value();
       ancestor = ancestor->parentElement()) {
    if (std::optional<xml::XMLQualifiedName> ancestorTagName = ancestor->tryTagName();
        ancestorTagName.has_value() && std::string_view(ancestorTagName->name) == tagName) {
      return true;
    }
  }

  return false;
}

[[nodiscard]] bool IsReferenceResourceElement(const svg::SVGElement& element) {
  const std::optional<svg::ElementType> type = element.tryType();
  if (!type.has_value() || !xml::XMLNode::TryCast(element.entityHandle()).has_value()) {
    return false;
  }

  switch (*type) {
    case svg::ElementType::ClipPath:
    case svg::ElementType::Filter:
    case svg::ElementType::LinearGradient:
    case svg::ElementType::Marker:
    case svg::ElementType::Mask:
    case svg::ElementType::Pattern:
    case svg::ElementType::RadialGradient:
    case svg::ElementType::Symbol: return true;
    case svg::ElementType::Defs:
    case svg::ElementType::Stop:
    case svg::ElementType::Style: return false;
    default: break;
  }

  return HasAncestorNamed(element, "defs");
}

bool AppendFragmentReference(std::vector<FragmentReference>* references,
                             std::string_view fragmentId,
                             std::optional<svg::SVGElement> referencingElement,
                             FanoutBudget* budget) {
  if (fragmentId.empty()) {
    return true;
  }
  if (!budget->consume()) {
    return false;
  }

  references->push_back(FragmentReference{
      .fragmentId = std::string(fragmentId),
      .referencingElement = referencingElement,
  });
  return true;
}

std::size_t SkipAsciiWhitespace(std::string_view value, std::size_t index) {
  while (index < value.size() && StringUtils::IsAsciiWhitespace(value[index])) {
    ++index;
  }
  return index;
}

std::size_t FindFragmentEnd(std::string_view value, std::size_t start, char quote) {
  std::size_t end = start;
  while (end < value.size()) {
    const char ch = value[end];
    const bool hitQuote = quote != '\0' && ch == quote;
    const bool hitUnquotedEnd = quote == '\0' && (ch == ')' || StringUtils::IsAsciiWhitespace(ch));
    if (hitQuote || hitUnquotedEnd) {
      break;
    }
    ++end;
  }
  return end;
}

struct ParsedUrlFragment {
  std::string_view fragmentId;
  std::size_t nextSearchPos = 0;
};

ParsedUrlFragment ParseUrlFragmentAt(std::string_view value, std::size_t urlPos) {
  std::size_t index = SkipAsciiWhitespace(value, urlPos + 4);
  char quote = '\0';
  if (index < value.size() && (value[index] == '\'' || value[index] == '"')) {
    quote = value[index];
    index = SkipAsciiWhitespace(value, index + 1);
  }
  if (index >= value.size() || value[index] != '#') {
    return ParsedUrlFragment{.nextSearchPos = index};
  }
  const std::size_t fragmentStart = index + 1;
  const std::size_t fragmentEnd = FindFragmentEnd(value, fragmentStart, quote);
  return ParsedUrlFragment{
      .fragmentId = value.substr(fragmentStart, fragmentEnd - fragmentStart),
      .nextSearchPos = fragmentEnd,
  };
}

void AppendUrlFragmentReferences(std::string_view value,
                                 std::optional<svg::SVGElement> referencingElement,
                                 std::vector<FragmentReference>* references, FanoutBudget* budget) {
  std::size_t searchPos = 0;
  while (searchPos < value.size() && !budget->exhausted) {
    const std::size_t urlPos = value.find("url(", searchPos);
    if (urlPos == std::string_view::npos) {
      return;
    }
    const ParsedUrlFragment parsed = ParseUrlFragmentAt(value, urlPos);
    if (!AppendFragmentReference(references, parsed.fragmentId, referencingElement, budget)) {
      return;
    }
    searchPos = parsed.nextSearchPos;
  }
}

void AppendHrefFragmentReference(std::string_view value,
                                 std::optional<svg::SVGElement> referencingElement,
                                 std::vector<FragmentReference>* references, FanoutBudget* budget) {
  if (budget->exhausted) {
    return;
  }
  std::size_t start = 0;
  while (start < value.size() && StringUtils::IsAsciiWhitespace(value[start])) {
    ++start;
  }

  if (start >= value.size() || value[start] != '#') {
    return;
  }

  std::size_t end = value.size();
  while (end > start + 1 && StringUtils::IsAsciiWhitespace(value[end - 1])) {
    --end;
  }

  (void)AppendFragmentReference(references, value.substr(start + 1, end - start - 1),
                                referencingElement, budget);
}

[[nodiscard]] SourceByteRange ExpandCssDeclarationRange(std::string_view source,
                                                        SourceByteRange range,
                                                        std::optional<std::size_t> hardEnd) {
  const std::size_t limit = std::min(hardEnd.value_or(source.size()), source.size());
  range.start = std::min(range.start, limit);
  range.end = std::min(range.end, limit);

  std::size_t end = range.end;
  while (end < limit && source[end] != ';' && source[end] != '}') {
    ++end;
  }
  if (end < limit && source[end] == ';') {
    ++end;
  }

  range.end = end;
  while (range.end > range.start && StringUtils::IsAsciiWhitespace(source[range.end - 1])) {
    --range.end;
  }
  return range;
}

[[nodiscard]] std::optional<SourceByteRange> DeclarationDocumentRange(
    const svg::SVGStylesheetDeclaration& declaration, std::string_view source) {
  if (!declaration.declarationSourceRange.has_value()) {
    return std::nullopt;
  }

  std::optional<SourceByteRange> byteRange =
      ToByteRange(*declaration.declarationSourceRange, source.size());
  if (!byteRange.has_value()) {
    return std::nullopt;
  }

  return ExpandCssDeclarationRange(source, *byteRange, std::nullopt);
}

[[nodiscard]] std::optional<SourceByteRange> SelectorDocumentRange(
    const svg::SVGStylesheetRule& rule, std::string_view source) {
  if (!rule.selectorSourceRange.has_value()) {
    return std::nullopt;
  }

  return ToByteRange(*rule.selectorSourceRange, source.size());
}

[[nodiscard]] SourceByteRange InlineDeclarationDocumentRange(
    const css::Declaration& declaration, const xml::XMLAttributeSourceLocation& styleLocation,
    std::string_view source) {
  const std::size_t valueStart = styleLocation.valueRange.start.offset.value_or(0);
  const std::size_t valueEnd = styleLocation.valueRange.end.offset.value_or(valueStart);
  const std::size_t localStart = declaration.sourceRange.start.offset.value_or(0);
  const std::size_t localEnd = declaration.sourceRange.end.offset.value_or(localStart);
  SourceByteRange range{
      std::min(valueStart + localStart, valueEnd),
      std::min(valueStart + localEnd, valueEnd),
  };
  return ExpandCssDeclarationRange(source, range, valueEnd);
}

[[nodiscard]] css::Specificity SpecificityForDeclaration(const css::Declaration& declaration,
                                                         css::Specificity baseSpecificity) {
  return declaration.important ? css::Specificity::Important(baseSpecificity) : baseSpecificity;
}

[[nodiscard]] bool IsPropertyDeclarationValid(const css::Declaration& declaration,
                                              css::Specificity specificity) {
  svg::PropertyRegistry registry;
  return !registry.parseProperty(declaration, specificity).has_value();
}

[[nodiscard]] bool IsPresentationAttributeProperty(std::string_view name) {
  if (!svg::PropertyRegistry::isPresentationAttributeName(name)) {
    return false;
  }

  const std::span<const std::string_view> propertyNames = svg::PropertyRegistry::propertyNames();
  return std::find(propertyNames.begin(), propertyNames.end(), name) != propertyNames.end();
}

[[nodiscard]] bool IsPresentationAttributeValid(std::string_view name, std::string_view value,
                                                EntityHandle handle) {
  svg::PropertyRegistry registry;
  ParseResult<bool> result = registry.parsePresentationAttribute(name, value, handle);
  return result.hasResult() && result.result();
}

void CollectElements(svg::SVGElement root, std::vector<svg::SVGElement>* elements,
                     FanoutBudget* budget) {
  std::vector<svg::SVGElement> stack{root};
  std::vector<svg::SVGElement> children;
  while (!stack.empty()) {
    if (elements->size() >= kMaximumStyleSourceElements) {
      budget->exhausted = true;
      return;
    }
    const svg::SVGElement current = stack.back();
    stack.pop_back();
    elements->push_back(current);

    children.clear();
    for (std::optional<svg::SVGElement> child = current.firstChild(); child.has_value();
         child = child->nextSibling()) {
      children.push_back(*child);
    }
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      stack.push_back(*it);
    }
  }
}

void RecordMatchedElement(StyleSourceContribution* contribution, const svg::SVGElement& element) {
  ++contribution->matchedElementCount;
  if (!contribution->showChip) {
    return;
  }
  if (IsLargeReverseReferenceFanout(static_cast<std::size_t>(contribution->matchedElementCount))) {
    contribution->matchedElements.clear();
    return;
  }
  if (std::find(contribution->matchedElements.begin(), contribution->matchedElements.end(),
                element) == contribution->matchedElements.end()) {
    contribution->matchedElements.push_back(element);
  }
}

void ApplyReverseReferenceFanoutMarker(StyleSourceContribution* contribution) {
  if (!contribution->showChip ||
      !IsLargeReverseReferenceFanout(static_cast<std::size_t>(contribution->matchedElementCount))) {
    return;
  }

  contribution->matchedElements.clear();
  contribution->showOverflowMarker = true;
  contribution->overflowTooltip = std::string(kReverseReferenceOverflowTooltip);
}

bool AddContribution(StyleSourceContribution contribution, const ContributionKey& key,
                     StyleSourceAnnotations* annotations,
                     ContributionIndexMap* contributionIndexByKey, FanoutBudget* budget) {
  if (annotations->contributions.size() >= kMaximumStyleSourceContributions) {
    budget->exhausted = true;
    return false;
  }
  contribution.id = annotations->contributions.size() + 1u;
  const std::size_t index = annotations->contributions.size();
  annotations->contributions.push_back(std::move(contribution));
  contributionIndexByKey->try_emplace(key, index);
  return true;
}

void AddStylesheetContributions(std::span<const svg::SVGStylesheetRule> styleRules,
                                std::string_view source, StyleSourceAnnotations* annotations,
                                ContributionIndexMap* contributionIndexByKey,
                                FanoutBudget* budget) {
  for (const svg::SVGStylesheetRule& rule : styleRules) {
    const std::optional<SourceByteRange> selectorRange = SelectorDocumentRange(rule, source);
    bool chipAssignedForRule = false;
    for (const svg::SVGStylesheetDeclaration& stylesheetDeclaration : rule.declarations) {
      const css::Declaration& declaration = stylesheetDeclaration.declaration;
      std::optional<SourceByteRange> sourceRange =
          DeclarationDocumentRange(stylesheetDeclaration, source);
      if (!sourceRange.has_value()) {
        continue;
      }

      StyleSourceContribution contribution;
      contribution.sourceRange = *sourceRange;
      contribution.chipRange = selectorRange.value_or(*sourceRange);
      contribution.propertyName = std::string(declaration.name);
      contribution.kind = StyleContributionKind::StylesheetDeclaration;
      contribution.showChip = !chipAssignedForRule;
      contribution.tooltip = std::string(declaration.name) +
                             " is overridden by a later or higher-specificity CSS declaration";
      contribution.chipTooltip = "Selector matches 0 elements";
      chipAssignedForRule = true;

      if (!AddContribution(std::move(contribution),
                           ContributionKey{
                               .kind = StyleContributionKind::StylesheetDeclaration,
                               .stylesheetEntity = rule.stylesheetEntity,
                               .ruleIndex = rule.ruleIndex,
                               .declarationIndex = stylesheetDeclaration.declarationIndex,
                               .propertyName = std::string(declaration.name),
                           },
                           annotations, contributionIndexByKey, budget)) {
        return;
      }
    }
  }
}

void AppendAttributeFragmentReferences(const svg::SVGElement& element,
                                       std::vector<FragmentReference>* references,
                                       FanoutBudget* budget) {
  std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(element.entityHandle());
  if (!xmlNode.has_value()) {
    return;
  }

  for (const xml::XMLQualifiedNameRef& attrName : xmlNode->attributes()) {
    if (budget->exhausted) {
      return;
    }
    std::optional<RcString> attrValue = xmlNode->getAttribute(attrName);
    if (!attrValue.has_value()) {
      continue;
    }

    const std::string_view value = *attrValue;
    AppendUrlFragmentReferences(value, element, references, budget);
    if (attrName.name == "href") {
      AppendHrefFragmentReference(value, element, references, budget);
    }
  }
}

void AppendStylesheetFragmentReferences(std::span<const svg::SVGStylesheetRule> styleRules,
                                        std::string_view source,
                                        std::vector<FragmentReference>* references,
                                        FanoutBudget* budget) {
  for (const svg::SVGStylesheetRule& rule : styleRules) {
    if (budget->exhausted) {
      return;
    }
    if (!rule.ruleSourceRange.has_value()) {
      continue;
    }

    std::optional<SourceByteRange> ruleRange = ToByteRange(*rule.ruleSourceRange, source.size());
    if (!ruleRange.has_value()) {
      continue;
    }

    AppendUrlFragmentReferences(source.substr(ruleRange->start, ruleRange->end - ruleRange->start),
                                std::nullopt, references, budget);
  }
}

struct ReferenceResourceSourceRanges {
  SourceByteRange sourceRange;
  SourceByteRange chipRange;
};

std::optional<ReferenceResourceSourceRanges> ResolveReferenceResourceRanges(
    const svg::SVGElement& element, std::size_t sourceSize) {
  std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(element.entityHandle());
  if (!xmlNode.has_value()) {
    return std::nullopt;
  }

  std::optional<SourceRange> nodeLocation = xmlNode->getNodeLocation();
  if (!nodeLocation.has_value()) {
    return std::nullopt;
  }

  std::optional<SourceByteRange> sourceRange = ToByteRange(*nodeLocation, sourceSize);
  if (!sourceRange.has_value()) {
    return std::nullopt;
  }

  std::optional<SourceByteRange> chipRange;
  if (std::optional<SourceRange> openingTagRange = xmlNode->getOpeningTagLocation()) {
    chipRange = ToByteRange(*openingTagRange, sourceSize);
  }
  return ReferenceResourceSourceRanges{
      .sourceRange = *sourceRange,
      .chipRange = chipRange.value_or(*sourceRange),
  };
}

bool AddReferenceResourceElementContribution(
    std::string_view source, const svg::SVGElement& element,
    const std::unordered_map<std::string, std::size_t>& referenceCountById,
    const std::unordered_map<std::string, std::vector<svg::SVGElement>>& referencingElementsById,
    StyleSourceAnnotations* annotations, ContributionIndexMap* contributionIndexByKey,
    FanoutBudget* budget) {
  if (!IsReferenceResourceElement(element)) {
    return true;
  }

  const RcString id = element.id();
  if (id.empty()) {
    return true;
  }

  const std::optional<ReferenceResourceSourceRanges> ranges =
      ResolveReferenceResourceRanges(element, source.size());
  if (!ranges.has_value()) {
    return true;
  }

  const std::string idString{std::string_view(id)};
  const auto referenceCountIter = referenceCountById.find(idString);
  const int referenceCount = referenceCountIter == referenceCountById.end()
                                 ? 0
                                 : static_cast<int>(referenceCountIter->second);
  const std::string tagName = TagNameForElement(element);

  StyleSourceContribution contribution;
  contribution.sourceRange = ranges->sourceRange;
  contribution.chipRange = ranges->chipRange;
  contribution.propertyName = tagName;
  contribution.kind = StyleContributionKind::ReferenceResourceElement;
  contribution.effective = referenceCount > 0;
  contribution.showChip = true;
  contribution.matchedElementCount = referenceCount;
  if (!IsLargeReverseReferenceFanout(static_cast<std::size_t>(referenceCount))) {
    if (auto referencingElementsIter = referencingElementsById.find(idString);
        referencingElementsIter != referencingElementsById.end()) {
      contribution.matchedElements = referencingElementsIter->second;
    }
  }
  ApplyReverseReferenceFanoutMarker(&contribution);
  contribution.tooltip = tagName + " #" + idString + " is not referenced";
  contribution.chipTooltip =
      "Referenced " + std::to_string(referenceCount) + " time" + (referenceCount == 1 ? "" : "s");

  return AddContribution(std::move(contribution),
                         ContributionKey{
                             .kind = StyleContributionKind::ReferenceResourceElement,
                             .elementEntity = element.entity(),
                             .propertyName = tagName,
                         },
                         annotations, contributionIndexByKey, budget);
}

void AddReferenceResourceContributions(std::string_view source,
                                       std::span<const svg::SVGStylesheetRule> styleRules,
                                       const std::vector<svg::SVGElement>& elements,
                                       StyleSourceAnnotations* annotations,
                                       ContributionIndexMap* contributionIndexByKey,
                                       FanoutBudget* budget) {
  std::vector<FragmentReference> references;
  for (const svg::SVGElement& element : elements) {
    if (budget->exhausted) {
      break;
    }
    AppendAttributeFragmentReferences(element, &references, budget);
  }
  if (!budget->exhausted) {
    AppendStylesheetFragmentReferences(styleRules, source, &references, budget);
  }

  std::unordered_map<std::string, std::size_t> referenceCountById;
  std::unordered_map<std::string, std::vector<svg::SVGElement>> referencingElementsById;
  for (const FragmentReference& reference : references) {
    const std::size_t count = ++referenceCountById[reference.fragmentId];
    if (IsLargeReverseReferenceFanout(count)) {
      referencingElementsById.erase(reference.fragmentId);
      continue;
    }
    if (reference.referencingElement.has_value()) {
      std::vector<svg::SVGElement>& referencingElements =
          referencingElementsById[reference.fragmentId];
      if (std::find(referencingElements.begin(), referencingElements.end(),
                    *reference.referencingElement) == referencingElements.end()) {
        referencingElements.push_back(*reference.referencingElement);
      }
    }
  }

  for (const svg::SVGElement& element : elements) {
    if (!AddReferenceResourceElementContribution(source, element, referenceCountById,
                                                 referencingElementsById, annotations,
                                                 contributionIndexByKey, budget)) {
      return;
    }
  }
}

void AddPresentationAttributeContributions(const svg::SVGElement& element,
                                           const xml::XMLNode& xmlNode, std::string_view source,
                                           StyleSourceAnnotations* annotations,
                                           ContributionIndexMap* contributionIndexByKey,
                                           FanoutBudget* budget) {
  for (const xml::XMLQualifiedNameRef& attrName : xmlNode.attributes()) {
    const std::string propertyName = attrName.toString();
    if (!IsPresentationAttributeProperty(propertyName)) {
      continue;
    }

    std::optional<RcString> attrValue = xmlNode.getAttribute(attrName);
    std::optional<xml::XMLAttributeSourceLocation> location =
        xmlNode.getAttributeSourceLocation(attrName);
    if (!attrValue.has_value() || !location.has_value()) {
      continue;
    }

    std::optional<SourceByteRange> sourceRange = ToByteRange(location->fullRange, source.size());
    if (!sourceRange.has_value()) {
      continue;
    }

    StyleSourceContribution contribution;
    contribution.sourceRange = *sourceRange;
    contribution.chipRange = *sourceRange;
    contribution.propertyName = propertyName;
    contribution.kind = StyleContributionKind::PresentationAttribute;
    contribution.matchedElementCount = 1;
    contribution.matchedElements.push_back(element);
    contribution.tooltip = propertyName + " is overridden by higher-specificity CSS";

    if (!AddContribution(std::move(contribution),
                         ContributionKey{
                             .kind = StyleContributionKind::PresentationAttribute,
                             .elementEntity = element.entity(),
                             .propertyName = propertyName,
                         },
                         annotations, contributionIndexByKey, budget)) {
      return;
    }
  }
}

void AddInlineStyleContributions(const svg::SVGElement& element, const xml::XMLNode& xmlNode,
                                 std::string_view source, StyleSourceAnnotations* annotations,
                                 ContributionIndexMap* contributionIndexByKey,
                                 FanoutBudget* budget) {
  std::optional<RcString> styleValue = xmlNode.getAttribute(xml::XMLQualifiedNameRef("style"));
  std::optional<xml::XMLAttributeSourceLocation> styleLocation =
      xmlNode.getAttributeSourceLocation(xml::XMLQualifiedNameRef("style"));
  if (!styleValue.has_value() || !styleLocation.has_value()) {
    return;
  }

  const std::vector<css::Declaration> declarations = css::CSS::ParseStyleAttribute(*styleValue);
  for (std::size_t declarationIndex = 0; declarationIndex < declarations.size();
       ++declarationIndex) {
    const css::Declaration& declaration = declarations[declarationIndex];
    StyleSourceContribution contribution;
    contribution.sourceRange = InlineDeclarationDocumentRange(declaration, *styleLocation, source);
    contribution.chipRange = contribution.sourceRange;
    contribution.propertyName = std::string(declaration.name);
    contribution.kind = StyleContributionKind::InlineStyleDeclaration;
    contribution.matchedElementCount = 1;
    contribution.matchedElements.push_back(element);
    contribution.tooltip = std::string(declaration.name) + " is overridden by !important CSS";

    if (!AddContribution(std::move(contribution),
                         ContributionKey{
                             .kind = StyleContributionKind::InlineStyleDeclaration,
                             .elementEntity = element.entity(),
                             .declarationIndex = declarationIndex,
                             .propertyName = std::string(declaration.name),
                         },
                         annotations, contributionIndexByKey, budget)) {
      return;
    }
  }
}

void AddElementLocalContributions(const svg::SVGElement& element, std::string_view source,
                                  StyleSourceAnnotations* annotations,
                                  ContributionIndexMap* contributionIndexByKey,
                                  FanoutBudget* budget) {
  std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(element.entityHandle());
  if (!xmlNode.has_value()) {
    return;
  }

  AddPresentationAttributeContributions(element, *xmlNode, source, annotations,
                                        contributionIndexByKey, budget);
  AddInlineStyleContributions(element, *xmlNode, source, annotations, contributionIndexByKey,
                              budget);
}

[[nodiscard]] const svg::SVGStylesheetRule* FindStylesheetRule(const StylesheetRuleMap& ruleMap,
                                                               Entity stylesheetEntity,
                                                               std::size_t ruleIndex) {
  const auto iter = ruleMap.find(RuleKey{
      .stylesheetEntity = stylesheetEntity,
      .ruleIndex = ruleIndex,
  });
  return iter == ruleMap.end() ? nullptr : iter->second;
}

void AddLocalCascadeEntries(const svg::SVGElement& element,
                            const ContributionIndexMap& contributionIndexByKey,
                            std::vector<CascadeEntry>* entries, FanoutBudget* budget) {
  std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(element.entityHandle());
  if (!xmlNode.has_value()) {
    return;
  }

  for (const xml::XMLQualifiedNameRef& attrName : xmlNode->attributes()) {
    const std::string propertyName = attrName.toString();
    if (!IsPresentationAttributeProperty(propertyName)) {
      continue;
    }

    std::optional<RcString> attrValue = xmlNode->getAttribute(attrName);
    auto contributionIter = contributionIndexByKey.find(ContributionKey{
        .kind = StyleContributionKind::PresentationAttribute,
        .elementEntity = element.entity(),
        .propertyName = propertyName,
    });
    if (!attrValue.has_value() || contributionIter == contributionIndexByKey.end()) {
      continue;
    }
    if (!budget->consume()) {
      return;
    }

    entries->push_back(CascadeEntry{
        .contributionIndex = contributionIter->second,
        .propertyName = propertyName,
        .specificity = kPresentationSpecificity,
        .presentationValue = std::string(*attrValue),
    });
  }

  std::optional<RcString> styleValue = xmlNode->getAttribute(xml::XMLQualifiedNameRef("style"));
  if (!styleValue.has_value()) {
    return;
  }

  const std::vector<css::Declaration> declarations = css::CSS::ParseStyleAttribute(*styleValue);
  for (std::size_t declarationIndex = 0; declarationIndex < declarations.size();
       ++declarationIndex) {
    const css::Declaration& declaration = declarations[declarationIndex];
    auto contributionIter = contributionIndexByKey.find(ContributionKey{
        .kind = StyleContributionKind::InlineStyleDeclaration,
        .elementEntity = element.entity(),
        .declarationIndex = declarationIndex,
        .propertyName = std::string(declaration.name),
    });
    if (contributionIter == contributionIndexByKey.end()) {
      continue;
    }
    if (!budget->consume()) {
      return;
    }

    entries->push_back(CascadeEntry{
        .contributionIndex = contributionIter->second,
        .propertyName = std::string(declaration.name),
        .specificity = SpecificityForDeclaration(declaration, css::Specificity::StyleAttribute()),
        .declaration = declaration,
    });
  }
}

void AppendMatchedRuleDeclarations(const svg::SVGElement& element,
                                   const svg::SVGMatchedStyleRule& match,
                                   const svg::SVGStylesheetRule& rule, bool countRuleForElement,
                                   StyleSourceAnnotations* annotations,
                                   const ContributionIndexMap& contributionIndexByKey,
                                   std::vector<CascadeEntry>* entries, FanoutBudget* budget) {
  for (const svg::SVGStylesheetDeclaration& stylesheetDeclaration : rule.declarations) {
    if (!budget->consume()) {
      return;
    }

    const css::Declaration& declaration = stylesheetDeclaration.declaration;
    auto contributionIter = contributionIndexByKey.find(ContributionKey{
        .kind = StyleContributionKind::StylesheetDeclaration,
        .stylesheetEntity = match.stylesheetEntity,
        .ruleIndex = match.ruleIndex,
        .declarationIndex = stylesheetDeclaration.declarationIndex,
        .propertyName = std::string(declaration.name),
    });
    if (!match.isUserAgentStylesheet && contributionIter == contributionIndexByKey.end()) {
      continue;
    }

    if (countRuleForElement) {
      RecordMatchedElement(&annotations->contributions[contributionIter->second], element);
    }

    entries->push_back(CascadeEntry{
        .contributionIndex =
            match.isUserAgentStylesheet ? std::nullopt : std::optional(contributionIter->second),
        .propertyName = std::string(declaration.name),
        .specificity = SpecificityForDeclaration(declaration, match.specificity),
        .declaration = declaration,
    });
  }
}

void AppendMatchedStylesheetEntries(const svg::SVGElement& element,
                                    const StylesheetRuleMap& ruleMap,
                                    StyleSourceAnnotations* annotations,
                                    const ContributionIndexMap& contributionIndexByKey,
                                    std::vector<CascadeEntry>* entries, FanoutBudget* budget) {
  const std::vector<svg::SVGMatchedStyleRule> matches = svg::CollectMatchedStyleRules(element);
  std::unordered_set<RuleKey, RuleKeyHash> countedRulesForElement;
  for (const svg::SVGMatchedStyleRule& match : matches) {
    if (!budget->consume()) {
      return;
    }
    const svg::SVGStylesheetRule* rule =
        FindStylesheetRule(ruleMap, match.stylesheetEntity, match.ruleIndex);
    if (rule == nullptr) {
      continue;
    }

    const bool countRuleForElement =
        !match.isUserAgentStylesheet &&
        countedRulesForElement
            .emplace(
                RuleKey{.stylesheetEntity = match.stylesheetEntity, .ruleIndex = match.ruleIndex})
            .second;
    AppendMatchedRuleDeclarations(element, match, *rule, countRuleForElement, annotations,
                                  contributionIndexByKey, entries, budget);
    if (budget->exhausted) {
      return;
    }
  }
}

bool IsCascadeEntryValid(const CascadeEntry& entry, EntityHandle elementHandle,
                         std::vector<std::optional<bool>>* declarationValidityCache) {
  if (!entry.declaration.has_value()) {
    return IsPresentationAttributeValid(entry.propertyName, entry.presentationValue, elementHandle);
  }
  const bool cacheable = entry.contributionIndex.has_value() &&
                         *entry.contributionIndex < declarationValidityCache->size();
  if (cacheable && (*declarationValidityCache)[*entry.contributionIndex].has_value()) {
    return *(*declarationValidityCache)[*entry.contributionIndex];
  }
  const bool valid = IsPropertyDeclarationValid(*entry.declaration, entry.specificity);
  if (cacheable) {
    (*declarationValidityCache)[*entry.contributionIndex] = valid;
  }
  return valid;
}

void MarkWinningCascadeEntries(std::span<const CascadeEntry> entries, EntityHandle elementHandle,
                               StyleSourceAnnotations* annotations,
                               std::vector<std::optional<bool>>* declarationValidityCache) {
  VectorMap<std::string, Winner> winnersByProperty;
  std::size_t order = 0;
  for (const CascadeEntry& entry : entries) {
    ++order;
    if (!IsCascadeEntryValid(entry, elementHandle, declarationValidityCache)) {
      continue;
    }

    auto winnerIter = winnersByProperty.find(entry.propertyName);
    const bool beatsExisting =
        winnerIter == winnersByProperty.end() ||
        entry.specificity > winnerIter->second.specificity ||
        (entry.specificity == winnerIter->second.specificity && order > winnerIter->second.order);
    if (beatsExisting) {
      winnersByProperty[entry.propertyName] = Winner{
          .specificity = entry.specificity,
          .order = order,
          .contributionIndex = entry.contributionIndex,
      };
    }
  }

  for (const auto& [propertyName, winner] : winnersByProperty) {
    if (winner.contributionIndex) {
      annotations->contributions[*winner.contributionIndex].effective = true;
    }
  }
}

void ProcessElementMatchesAndCascade(const svg::SVGElement& element,
                                     const StylesheetRuleMap& ruleMap,
                                     StyleSourceAnnotations* annotations,
                                     const ContributionIndexMap& contributionIndexByKey,
                                     std::vector<std::optional<bool>>* declarationValidityCache,
                                     FanoutBudget* budget) {
  std::vector<CascadeEntry> entries;
  AddLocalCascadeEntries(element, contributionIndexByKey, &entries, budget);
  if (budget->exhausted) {
    return;
  }
  AppendMatchedStylesheetEntries(element, ruleMap, annotations, contributionIndexByKey, &entries,
                                 budget);
  if (budget->exhausted) {
    return;
  }
  MarkWinningCascadeEntries(entries, element.entityHandle(), annotations, declarationValidityCache);
}

void CollectAllLocalContributions(std::span<const svg::SVGElement> elements,
                                  std::string_view source, StyleSourceAnnotations* annotations,
                                  ContributionIndexMap* contributionIndexByKey,
                                  FanoutBudget* budget) {
  for (const svg::SVGElement& element : elements) {
    if (budget->exhausted) {
      return;
    }
    AddElementLocalContributions(element, source, annotations, contributionIndexByKey, budget);
  }
}

void FinalizeStylesheetContributions(StyleSourceAnnotations* annotations) {
  for (StyleSourceContribution& contribution : annotations->contributions) {
    if (contribution.kind == StyleContributionKind::StylesheetDeclaration) {
      contribution.chipTooltip = "Selector matches " +
                                 std::to_string(contribution.matchedElementCount) + " element" +
                                 (contribution.matchedElementCount == 1 ? "" : "s");
      ApplyReverseReferenceFanoutMarker(&contribution);
    }
  }
}

}  // namespace

StyleSourceAnnotations ComputeStyleSourceAnnotations(svg::SVGDocument& document,
                                                     std::string_view source) {
  if (source.empty()) {
    return {};
  }

  return document.withWriteAccess([&document, source](svg::DocumentWriteAccess&) {
    StyleSourceAnnotations annotations;
    FanoutBudget budget;
    ContributionIndexMap contributionIndexByKey;
    const std::vector<svg::SVGStylesheetRule> styleRules =
        svg::CollectStylesheetRules(document, /*includeUserAgent=*/true);
    StylesheetRuleMap ruleMap;
    ruleMap.reserve(styleRules.size());
    for (const svg::SVGStylesheetRule& rule : styleRules) {
      ruleMap.try_emplace(
          RuleKey{.stylesheetEntity = rule.stylesheetEntity, .ruleIndex = rule.ruleIndex}, &rule);
    }
    AddStylesheetContributions(styleRules, source, &annotations, &contributionIndexByKey, &budget);

    std::vector<svg::SVGElement> elements;
    if (!budget.exhausted) {
      CollectElements(document.svgElement(), &elements, &budget);
    }
    if (budget.exhausted) {
      return StyleSourceAnnotations{.truncated = true};
    }

    AddReferenceResourceContributions(source, styleRules, elements, &annotations,
                                      &contributionIndexByKey, &budget);
    CollectAllLocalContributions(elements, source, &annotations, &contributionIndexByKey, &budget);
    if (budget.exhausted) {
      return StyleSourceAnnotations{.truncated = true};
    }

    std::vector<std::optional<bool>> declarationValidityCache(annotations.contributions.size());
    for (const svg::SVGElement& element : elements) {
      ProcessElementMatchesAndCascade(element, ruleMap, &annotations, contributionIndexByKey,
                                      &declarationValidityCache, &budget);
      if (budget.exhausted) {
        return StyleSourceAnnotations{.truncated = true};
      }
    }
    FinalizeStylesheetContributions(&annotations);

    return annotations;
  });
}

DetachedStyleSourceAnnotations ComputeDetachedStyleSourceAnnotations(std::string source) {
  ParseWarningSink warnings;
  auto parseResult = svg::parser::SVGParser::ParseSVG(source, warnings);
  if (parseResult.hasError()) {
    return {};
  }

  svg::SVGDocument document = std::move(parseResult).result();
  StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, source);

  DetachedStyleSourceAnnotations detached;
  detached.valid = true;
  detached.truncated = annotations.truncated;
  detached.contributions.reserve(annotations.contributions.size());
  std::unordered_map<Entity, std::size_t> targetIndexByEntity;
  for (StyleSourceContribution& contribution : annotations.contributions) {
    DetachedStyleSourceContribution detachedContribution;
    detachedContribution.matchedElementTargetIndices.reserve(contribution.matchedElements.size());
    for (const svg::SVGElement& element : contribution.matchedElements) {
      const Entity entity = element.entity();
      if (const auto existing = targetIndexByEntity.find(entity);
          existing != targetIndexByEntity.end()) {
        detachedContribution.matchedElementTargetIndices.push_back(existing->second);
        continue;
      }
      if (std::optional<AttributeWritebackTarget> target =
              captureAttributeWritebackTarget(element)) {
        const std::size_t index = detached.elementTargets.size();
        detached.elementTargets.push_back(std::move(*target));
        targetIndexByEntity.emplace(entity, index);
        detachedContribution.matchedElementTargetIndices.push_back(index);
      }
    }
    contribution.matchedElements.clear();
    detachedContribution.contribution = std::move(contribution);
    detached.contributions.push_back(std::move(detachedContribution));
  }
  return detached;
}

}  // namespace donner::editor
