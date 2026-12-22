#include "donner/editor/PaintServerUsers.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include "donner/base/StringUtils.h"
#include "donner/css/CSS.h"
#include "donner/css/Declaration.h"
#include "donner/css/Specificity.h"
#include "donner/editor/FocusView.h"
#include "donner/svg/SVGAnimationQuery.h"
#include "donner/svg/SVGGradientElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGRadialGradientElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/properties/PaintAttributeFastParse.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {
namespace {

constexpr PaintProperty kPaintProperties[] = {PaintProperty::Fill, PaintProperty::Stroke};

/// Paint parsed from one declaration or attribute value.
struct ParsedPaint {
  std::optional<svg::PaintServer> paint;  ///< Parsed value, when it parsed to a concrete paint.
  bool pendingSubstitution = false;       ///< The value uses a custom property.
};

/// Whether an animation's `attributeName` targets a gradient's `href` template reference.
bool IsHrefAttributeName(std::string_view name) {
  return name == "href" || name == "xlink:href";
}

std::optional<PaintProperty> PaintPropertyFromName(std::string_view name) {
  for (const PaintProperty property : kPaintProperties) {
    if (StringUtils::EqualsLowercase(name, PaintPropertyName(property))) {
      return property;
    }
  }
  return std::nullopt;
}

ParsedPaint ReadParsedPaint(const svg::PropertyRegistry& registry, PaintProperty property) {
  const auto& parsed = property == PaintProperty::Fill ? registry.fill : registry.stroke;
  if (parsed.state == svg::PropertyState::PendingSubstitution) {
    return ParsedPaint{.pendingSubstitution = true};
  }
  if (parsed.state != svg::PropertyState::Set) {
    return ParsedPaint{};
  }
  return ParsedPaint{.paint = parsed.value};
}

ParsedPaint ParseDeclarationPaint(const css::Declaration& declaration, PaintProperty property) {
  svg::PropertyRegistry registry;
  if (registry.parseProperty(declaration, css::Specificity()).has_value()) {
    return ParsedPaint{};
  }
  return ReadParsedPaint(registry, property);
}

ParsedPaint ParseValuePaint(PaintProperty property, std::string_view value) {
  svg::PropertyRegistry registry;
  const ParseResult<bool> parsed =
      registry.parsePresentationAttribute(PaintPropertyName(property), value);
  if (parsed.hasError() || !parsed.result()) {
    return ParsedPaint{};
  }
  return ReadParsedPaint(registry, property);
}

/// Whether \p declaration defines a custom property, such as `--paint`.
bool IsCustomPropertyDeclaration(const css::Declaration& declaration) {
  return std::string_view(declaration.name).starts_with("--");
}

std::optional<svg::Reference> ReferenceOf(const std::optional<svg::PaintServer>& paint) {
  if (!paint.has_value()) {
    return std::nullopt;
  }
  if (const auto* reference = std::get_if<svg::PaintServer::ElementReference>(&paint->value)) {
    return reference->reference;
  }
  return std::nullopt;
}

svg::PaintServer ComputedPaint(const svg::SVGElement& element, PaintProperty property) {
  return element.withWriteAccess([&element, property](svg::DocumentWriteAccess&, EntityHandle) {
    const svg::PropertyRegistry& style = element.getComputedStyle();
    const auto& computed = property == PaintProperty::Fill ? style.fill : style.stroke;
    return computed.get().value_or(svg::PaintServer(svg::PaintServer::None()));
  });
}

/// Reference named by a parsed value, falling back to the element's computed paint when the value
/// depends on a custom property, so a `var()` paint still counts as a user.
std::optional<svg::Reference> ReferenceForUser(const svg::SVGElement& element,
                                               PaintProperty property, const ParsedPaint& paint) {
  if (paint.pendingSubstitution) {
    return ReferenceOf(ComputedPaint(element, property));
  }
  return ReferenceOf(paint.paint);
}

bool IsGradientElement(const svg::SVGElement& element) {
  const std::optional<svg::ElementType> type = element.tryType();
  return type.has_value() && svg::SVGGradientElement::IsBaseOf(*type);
}

std::optional<svg::Reference> GradientHref(const svg::SVGElement& gradient) {
  const std::optional<RcString> href = gradient.cast<svg::SVGGradientElement>().href();
  if (!href.has_value() || href->empty()) {
    return std::nullopt;
  }
  return svg::Reference(*href);
}

struct StringViewHash {
  using is_transparent = void;
  std::size_t operator()(std::string_view value) const noexcept {
    return std::hash<std::string_view>{}(value);
  }
};

bool IsAnimationElementType(svg::ElementType type) {
  return type == svg::ElementType::Animate || type == svg::ElementType::Set ||
         type == svg::ElementType::AnimateTransform || type == svg::ElementType::AnimateMotion;
}

std::string DescribeElement(const svg::SVGElement& element) {
  const RcString tag = element.tagName().name;
  const RcString id = element.id();
  std::string result = "<" + std::string(std::string_view(tag));
  if (!id.empty()) {
    result += " id=\"" + std::string(std::string_view(id)) + "\"";
  }
  return result + ">";
}

}  // namespace

bool IsAnimationElement(const svg::SVGElement& element) {
  return IsAnimationElementType(element.type());
}

std::string_view PaintPropertyName(PaintProperty property) {
  return property == PaintProperty::Fill ? "fill" : "stroke";
}

std::ostream& operator<<(std::ostream& os, PaintProperty property) {
  return os << PaintPropertyName(property);
}

std::ostream& operator<<(std::ostream& os, GradientReferenceKind kind) {
  switch (kind) {
    case GradientReferenceKind::PresentationAttribute: return os << "PresentationAttribute";
    case GradientReferenceKind::InlineStyle: return os << "InlineStyle";
    case GradientReferenceKind::StyleRule: return os << "StyleRule";
    case GradientReferenceKind::Href: return os << "Href";
    case GradientReferenceKind::Animation: return os << "Animation";
  }
  return os << "GradientReferenceKind(" << static_cast<int>(kind) << ")";
}

std::ostream& operator<<(std::ostream& os, const GradientUser& user) {
  os << "GradientUser{" << DescribeElement(user.element) << " " << user.kind;
  if (user.property.has_value()) {
    os << " " << *user.property;
  }
  return os << " -> " << DescribeElement(user.gradient) << "}";
}

std::ostream& operator<<(std::ostream& os, PaintKind kind) {
  switch (kind) {
    case PaintKind::None: return os << "None";
    case PaintKind::Solid: return os << "Solid";
    case PaintKind::LinearGradient: return os << "LinearGradient";
    case PaintKind::RadialGradient: return os << "RadialGradient";
    case PaintKind::Mixed: return os << "Mixed";
    case PaintKind::ReadOnly: return os << "ReadOnly";
  }
  return os << "PaintKind(" << static_cast<int>(kind) << ")";
}

std::ostream& operator<<(std::ostream& os, PaintReadOnlyReason reason) {
  switch (reason) {
    case PaintReadOnlyReason::ImportantStyleRule: return os << "ImportantStyleRule";
    case PaintReadOnlyReason::UseDefinition: return os << "UseDefinition";
    case PaintReadOnlyReason::ExternalReference: return os << "ExternalReference";
    case PaintReadOnlyReason::UsersUnknown: return os << "UsersUnknown";
    case PaintReadOnlyReason::UnsupportedPaint: return os << "UnsupportedPaint";
  }
  return os << "PaintReadOnlyReason(" << static_cast<int>(reason) << ")";
}

PaintEditTargetMembers::PaintEditTargetMembers(const PaintEditTarget& target)
    : property_(target.property) {
  for (const svg::SVGElement& element : target.elements) {
    elements_.insert(element.entity());
  }
}

bool PaintEditTargetMembers::contains(const GradientUser& user) const {
  if (!user.property.has_value() || *user.property != property_ ||
      user.kind == GradientReferenceKind::Href || user.kind == GradientReferenceKind::Animation) {
    return false;
  }
  return elements_.contains(user.element.entity());
}

/// Builds a \ref PaintServerUsageIndex with one bounded walk of the document tree.
class PaintServerUsageIndexBuilder {
public:
  PaintServerUsageIndexBuilder(PaintServerUsageIndex& index, const svg::SVGDocument& document)
      : index_(index), document_(document) {}

  void build() {
    // Rules the style queries cannot see may reference anything, so no user list is complete.
    if (svg::HasAuthorStyleRulesOutsideQueries(document_)) {
      index_.complete_ = false;
    }
    indexRules();
    std::deque<svg::SVGElement> pending{document_.svgElement()};
    // Unseen rules make the index incomplete too, but the walk still indexes what it can see.
    while (!pending.empty() && !overBudget_) {
      const svg::SVGElement element = pending.front();
      pending.pop_front();
      visit(element);
      for (auto child = element.firstChild(); child.has_value() && charge(1);
           child = child->nextSibling()) {
        pending.push_back(*child);
      }
    }
    resolveReferences();
  }

private:
  /// A reference found during the walk, resolved once every element is indexed.
  struct PendingReference {
    svg::SVGElement element;
    GradientReferenceKind kind;
    std::optional<PaintProperty> property;
    Entity target;
  };

  bool charge(std::size_t work) {
    if (work > kMaximumFocusTraversalWork - work_) {
      index_.complete_ = false;
      overBudget_ = true;
      return false;
    }
    work_ += work;
    return true;
  }

  bool indexSelectorIds(const svg::SVGStyleElement& sheet) {
    const bool complete =
        sheet.visitSelectorIds([this](const svg::SVGStyleElement::SelectorId& selector) {
          if (!charge(1)) {
            return false;
          }
          if (selector.caseInsensitive) {
            index_.caseInsensitiveSelectorIds_.insert(StringUtils::ToLowerAscii(selector.id));
          } else {
            index_.selectorIds_.insert(std::string(selector.id));
          }
          return true;
        });
    if (!complete) {
      index_.complete_ = false;
    }
    return complete;
  }

  bool indexSelectorIdsOnce(const svg::SVGStyleElement& sheet) {
    return !indexedSelectorSheets_.insert(sheet.entity()).second || indexSelectorIds(sheet);
  }

  void indexRules() {
    const std::vector<svg::SVGStylesheetRule> rules = svg::CollectStylesheetRules(document_);
    ruleCount_ = rules.size();
    for (const svg::SVGStylesheetRule& rule : rules) {
      if (rule.stylesheetElement && !indexSelectorIdsOnce(*rule.stylesheetElement)) {
        return;
      }
      if (!charge(1 + rule.declarations.size())) {
        return;
      }
      indexRuleDeclarations(rule);
    }
  }

  void indexRuleDeclarations(const svg::SVGStylesheetRule& rule) {
    std::vector<PaintServerUsageIndex::RuleDeclaration> declarations;
    for (const svg::SVGStylesheetDeclaration& entry : rule.declarations) {
      pinCustomPropertyReference(entry.declaration);
      const std::optional<PaintProperty> property = PaintPropertyFromName(entry.declaration.name);
      if (!property.has_value()) {
        continue;
      }
      const ParsedPaint paint = ParseDeclarationPaint(entry.declaration, *property);
      declarations.push_back({.property = *property,
                              .important = entry.declaration.important,
                              .reference = ReferenceOf(paint.paint),
                              .pendingSubstitution = paint.pendingSubstitution});
    }
    for (const PaintServerUsageIndex::RuleDeclaration& declaration : declarations) {
      if (declaration.reference.has_value() && !declaration.reference->isExternal()) {
        pinnedReferences_.push_back(*declaration.reference);
      }
    }
    if (!declarations.empty()) {
      index_.rules_.emplace(PaintServerUsageIndex::RuleKey(rule.stylesheetEntity, rule.ruleIndex),
                            std::move(declarations));
    }
  }

  /**
   * Pin the gradient named by a custom property value such as `--paint: url(#g)`. Any element
   * whose paint is `var(--paint)` may show it, including elements that a rule matches only later,
   * so the reference cannot be attributed to one element.
   */
  void pinCustomPropertyReference(const css::Declaration& declaration) {
    if (!IsCustomPropertyDeclaration(declaration)) {
      return;
    }
    css::Declaration asPaint = declaration;
    asPaint.name = RcString(PaintPropertyName(PaintProperty::Fill));
    const std::optional<svg::Reference> reference =
        ReferenceOf(ParseDeclarationPaint(asPaint, PaintProperty::Fill).paint);
    if (reference.has_value() && !reference->isExternal()) {
      pinnedReferences_.push_back(*reference);
    }
  }

  void visit(const svg::SVGElement& element) {
    const svg::ElementType type = element.type();
    if (type == svg::ElementType::Style &&
        !indexSelectorIdsOnce(element.cast<svg::SVGStyleElement>())) {
      return;
    }
    const bool isGradient = svg::SVGGradientElement::IsBaseOf(type);
    if (isGradient) {
      gradientEntities_.insert(element.entity());
    }
    index_.elementsByEntity_.emplace(element.entity(), element);
    addAttributeUsers(element);
    addInlineStyleUsers(element);
    addRuleUsers(element);
    if (isGradient) {
      addUser(element, GradientReferenceKind::Href, std::nullopt, GradientHref(element));
    }
    if (IsAnimationElementType(type)) {
      addAnimationUsers(element);
      addAnimationTarget(element);
    }
  }

  /// Remember the element an animation's `href` targets, so that a missing target's id is
  /// recorded: a new element with that id would start animating.
  void addAnimationTarget(const svg::SVGElement& element) {
    if (!charge(1)) {
      return;
    }
    std::optional<RcString> href = element.getAttribute("href");
    if (!href.has_value()) {
      href = element.getAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
    }
    if (href.has_value()) {
      animationTargets_.emplace_back(*href);
    }
  }

  void addAttributeUsers(const svg::SVGElement& element) {
    for (const PaintProperty property : kPaintProperties) {
      const std::optional<RcString> value = element.getAttribute(PaintPropertyName(property));
      if (value.has_value()) {
        addPaintValueUser(element, GradientReferenceKind::PresentationAttribute, property,
                          std::string_view(*value), /*resolvePendingVariable=*/true);
      }
    }
  }

  void addInlineStyleUsers(const svg::SVGElement& element) {
    const std::optional<RcString> style = element.getAttribute("style");
    if (!style.has_value()) {
      return;
    }
    for (const css::Declaration& declaration :
         css::CSS::ParseStyleAttribute(std::string_view(*style))) {
      pinCustomPropertyReference(declaration);
      const std::optional<PaintProperty> property = PaintPropertyFromName(declaration.name);
      if (property.has_value()) {
        const ParsedPaint paint = ParseDeclarationPaint(declaration, *property);
        addUser(element, GradientReferenceKind::InlineStyle, property,
                ReferenceForUser(element, *property, paint));
      }
    }
  }

  void addRuleUsers(const svg::SVGElement& element) {
    // Matching tests the element against every stylesheet rule, so charge for each one.
    if (index_.rules_.empty() || !charge(ruleCount_)) {
      return;
    }
    for (const PaintServerUsageIndex::RuleDeclaration& declaration :
         index_.matchedRuleDeclarations(element)) {
      const std::optional<svg::Reference> reference =
          declaration.pendingSubstitution
              ? ReferenceOf(ComputedPaint(element, declaration.property))
              : declaration.reference;
      addUser(element, GradientReferenceKind::StyleRule, declaration.property, reference);
    }
  }

  void addAnimationUsers(const svg::SVGElement& element) {
    const std::optional<svg::SVGAnimatedAttributeValues> animated =
        svg::AnimatedAttributeValues(element);
    if (!animated.has_value()) {
      return;
    }
    if (!charge(animated->values.size())) {
      return;
    }
    if (IsHrefAttributeName(animated->attributeName)) {
      for (const std::string& value : animated->values) {
        pinnedReferences_.emplace_back(RcString(value));
      }
      return;
    }
    const std::optional<PaintProperty> property = PaintPropertyFromName(animated->attributeName);
    if (!property.has_value()) {
      return;
    }
    for (const std::string& value : animated->values) {
      addPaintValueUser(element, GradientReferenceKind::Animation, *property, value,
                        /*resolvePendingVariable=*/false);
    }
  }

  Entity resolveSameDocumentHref(const svg::SVGElement& element, std::string_view href) {
    if (const auto cached = resolvedTargetsByHref_.find(href);
        cached != resolvedTargetsByHref_.end()) {
      return cached->second;
    }
    const Entity target =
        element.withReadAccess([href](svg::DocumentReadAccess& access, EntityHandle) -> Entity {
          const std::optional<svg::ResolvedReference> resolved =
              svg::Reference(RcString(href)).resolve(access.registry());
          return resolved.has_value() ? resolved->handle.entity() : Entity(entt::null);
        });
    resolvedTargetsByHref_.emplace(std::string(href), target);
    return target;
  }

  void addSameDocumentHrefUser(const svg::SVGElement& element, GradientReferenceKind kind,
                               std::optional<PaintProperty> property, std::string_view href) {
    if (!charge(1)) {
      return;
    }
    const Entity target = resolveSameDocumentHref(element, href);
    if (target != entt::null) {
      pending_.push_back({element, kind, property, target});
    } else if (href.size() > 1) {
      index_.missingIds_.emplace(href.substr(1));
    }
  }

  void addPaintValueUser(const svg::SVGElement& element, GradientReferenceKind kind,
                         PaintProperty property, std::string_view value,
                         bool resolvePendingVariable) {
    if (const std::optional<svg::parser::FastParsedPaintServer> fast =
            svg::parser::TryParsePaintServerFast(value)) {
      if (fast->kind == svg::parser::FastPaintServerKind::ElementReference) {
        if (fast->referenceHref.starts_with('#')) {
          addSameDocumentHrefUser(element, kind, property, fast->referenceHref);
        } else {
          addUser(element, kind, property, svg::Reference(RcString(fast->referenceHref)));
        }
      }
      return;
    }
    const ParsedPaint paint = parseValuePaint(property, value);
    const std::optional<svg::Reference> reference = resolvePendingVariable
                                                        ? ReferenceForUser(element, property, paint)
                                                        : ReferenceOf(paint.paint);
    addUser(element, kind, property, reference);
  }

  void addUser(const svg::SVGElement& element, GradientReferenceKind kind,
               std::optional<PaintProperty> property,
               const std::optional<svg::Reference>& reference) {
    if (!reference.has_value() || reference->isExternal()) {
      return;
    }
    const std::string_view href(reference->href);
    if (href.starts_with('#')) {
      addSameDocumentHrefUser(element, kind, property, href);
      return;
    }
    if (!charge(1)) {
      return;
    }
    const Entity target = element.withReadAccess([&reference](svg::DocumentReadAccess& access,
                                                              EntityHandle) -> Entity {
      const std::optional<svg::ResolvedReference> resolved = reference->resolve(access.registry());
      return resolved.has_value() ? resolved->handle.entity() : Entity(entt::null);
    });
    if (target != entt::null) {
      pending_.push_back({element, kind, property, target});
    } else {
      recordMissingId(*reference);
    }
  }

  /// Parses a paint attribute \p value for \p property. Constructing a property registry costs
  /// more than parsing a typical paint value, so values that cannot reference a CSS variable reuse
  /// one registry, with its paint properties reset before each parse.
  ParsedPaint parseValuePaint(PaintProperty property, std::string_view value) {
    const std::uint64_t tokenizationsBefore =
        svg::parser::PropertyParseFnParams::componentValueTokenizationsForTesting();
    ParsedPaint result;
    // A value with a `var()` reference leaves deferred state in the registry beyond the paint
    // property, so it gets a fresh registry. Every spelling of `var(`, escaped or not, contains
    // `v`, `V` or a backslash.
    if (value.find_first_of("vV\\") != std::string_view::npos) {
      ++index_.paintParseRegistries_;
      result = ParseValuePaint(property, value);
    } else {
      if (!scratch_.has_value()) {
        ++index_.paintParseRegistries_;
        scratch_.emplace();
      }
      scratch_->registry.fill = scratch_->fill;
      scratch_->registry.stroke = scratch_->stroke;
      const ParseResult<bool> parsed =
          scratch_->registry.parsePresentationAttribute(PaintPropertyName(property), value);
      if (!parsed.hasError() && parsed.result()) {
        result = ReadParsedPaint(scratch_->registry, property);
      }
    }
    index_.paintValueTokenizations_ +=
        svg::parser::PropertyParseFnParams::componentValueTokenizationsForTesting() -
        tokenizationsBefore;
    return result;
  }

  /// Remember the id named by an unresolved same-document \p reference.
  void recordMissingId(const svg::Reference& reference) {
    const std::string_view id = reference.fragment();
    if (!reference.isExternal() && !id.empty()) {
      index_.missingIds_.emplace(id);
    }
  }

  void resolveReferences() {
    for (const PendingReference& reference : pending_) {
      const auto found = index_.elementsByEntity_.find(reference.target);
      if (found != index_.elementsByEntity_.end() && gradientEntities_.contains(found->first)) {
        index_.countReferenceKeyProbes(index_.referencesByGradient_, found->first);
        index_.referencesByGradient_[found->first].push_back(index_.references_.size());
        index_.countReferenceKeyProbes(index_.referencesByElement_, reference.element.entity());
        index_.referencesByElement_[reference.element.entity()].push_back(
            index_.references_.size());
        index_.references_.push_back(
            {reference.element, reference.kind, reference.property, found->second});
      }
    }
    for (const svg::Reference& reference : animationTargets_) {
      if (!index_.resolve(reference).has_value()) {
        recordMissingId(reference);
      }
    }
    for (const svg::Reference& reference : pinnedReferences_) {
      if (const std::optional<svg::SVGElement> target = index_.resolve(reference)) {
        index_.pinned_.insert(target->entity());
      } else {
        recordMissingId(reference);
      }
    }
  }

  /// A registry reused across paint values, with the unset paint properties to restore.
  struct ScratchRegistry {
    /// Captures the initial paint values to restore between parses.
    ScratchRegistry() : fill(registry.fill), stroke(registry.stroke) {}

    svg::PropertyRegistry registry;                  ///< Reused registry.
    decltype(svg::PropertyRegistry::fill) fill;      ///< Unset `fill`.
    decltype(svg::PropertyRegistry::stroke) stroke;  ///< Unset `stroke`.
  };

  PaintServerUsageIndex& index_;
  const svg::SVGDocument& document_;
  std::optional<ScratchRegistry> scratch_;
  std::vector<PendingReference> pending_;
  std::vector<svg::Reference> pinnedReferences_;
  std::vector<svg::Reference> animationTargets_;
  std::size_t ruleCount_ = 0;
  std::size_t work_ = 0;
  std::unordered_set<Entity> indexedSelectorSheets_;
  std::unordered_set<Entity> gradientEntities_;
  std::unordered_map<std::string, Entity, StringViewHash, std::equal_to<>> resolvedTargetsByHref_;
  bool overBudget_ = false;
};

PaintServerUsageIndex::PaintServerUsageIndex(const svg::SVGDocument& document) {
  PaintServerUsageIndexBuilder(*this, document).build();
}

std::vector<GradientUser> PaintServerUsageIndex::directUsersOf(
    const svg::SVGElement& gradient) const {
  std::vector<GradientUser> result;
  countReferenceKeyProbes(referencesByGradient_, gradient.entity());
  if (const auto found = referencesByGradient_.find(gradient.entity());
      found != referencesByGradient_.end()) {
    result.reserve(found->second.size());
    for (const std::size_t index : found->second) {
      result.push_back(references_[index]);
    }
  }
  return result;
}

bool PaintServerUsageIndex::pinned(const svg::SVGElement& gradient) const {
  return pinned_.contains(gradient.entity());
}

bool PaintServerUsageIndex::namesUnavailableId(std::string_view id) const {
  return missingIds_.contains(id) || selectorIds_.contains(id) ||
         caseInsensitiveSelectorIds_.contains(StringUtils::ToLowerAscii(id));
}

std::vector<GradientUser> PaintServerUsageIndex::referencesFrom(
    const svg::SVGElement& element) const {
  std::vector<GradientUser> result;
  countReferenceKeyProbes(referencesByElement_, element.entity());
  if (const auto found = referencesByElement_.find(element.entity());
      found != referencesByElement_.end()) {
    for (const std::size_t index : found->second) {
      result.push_back(references_[index]);
    }
  }
  return result;
}

GradientUsers PaintServerUsageIndex::usersOf(const svg::SVGElement& gradient) const {
  GradientUsers result{.complete = complete_};
  std::unordered_set<Entity> visited{gradient.entity()};
  std::deque<svg::SVGElement> pending{gradient};
  while (!pending.empty()) {
    const svg::SVGElement current = pending.front();
    pending.pop_front();
    for (const GradientUser& user : directUsersOf(current)) {
      result.users.push_back(user);
      if (user.kind != GradientReferenceKind::Href) {
        continue;
      }
      if (!visited.insert(user.element.entity()).second) {
        result.complete = false;
        continue;
      }
      pending.push_back(user.element);
    }
  }
  return result;
}

std::optional<svg::SVGElement> PaintServerUsageIndex::resolve(
    const svg::Reference& reference) const {
  if (reference.isExternal() || elementsByEntity_.empty()) {
    return std::nullopt;
  }
  const svg::SVGElement& anyElement = elementsByEntity_.begin()->second;
  const Entity target = anyElement.withReadAccess(
      [&reference](svg::DocumentReadAccess& access, EntityHandle) -> Entity {
        const std::optional<svg::ResolvedReference> resolved = reference.resolve(access.registry());
        return resolved.has_value() ? resolved->handle.entity() : Entity(entt::null);
      });
  const auto found = elementsByEntity_.find(target);
  if (found == elementsByEntity_.end()) {
    return std::nullopt;
  }
  return found->second;
}

PaintServerUsageIndex::TemplateChain PaintServerUsageIndex::templateChain(
    const svg::SVGElement& gradient) const {
  TemplateChain chain{.complete = complete_};
  std::unordered_set<Entity> visited;
  std::optional<svg::SVGElement> current = gradient;
  while (current.has_value() && IsGradientElement(*current)) {
    if (!visited.insert(current->entity()).second ||
        chain.gradients.size() >= kMaximumFocusTraversalDepth) {
      chain.complete = false;
      break;
    }
    chain.gradients.push_back(*current);
    const std::optional<svg::Reference> href = GradientHref(*current);
    if (href.has_value() && href->isExternal()) {
      chain.external = true;
      break;
    }
    current = href.has_value() ? resolve(*href) : std::nullopt;
  }
  return chain;
}

std::vector<PaintServerUsageIndex::RuleDeclaration> PaintServerUsageIndex::matchedRuleDeclarations(
    const svg::SVGElement& element) const {
  std::vector<RuleDeclaration> result;
  if (rules_.empty()) {
    return result;
  }
  for (const svg::SVGMatchedStyleRule& match :
       svg::CollectMatchedStyleRules(element, /*includeDeclarations=*/false)) {
    const auto found = rules_.find(RuleKey(match.stylesheetEntity, match.ruleIndex));
    if (!match.isUserAgentStylesheet && found != rules_.end()) {
      result.insert(result.end(), found->second.begin(), found->second.end());
    }
  }
  return result;
}

bool PaintServerUsageIndex::declaresProperty(const svg::SVGElement& element,
                                             PaintProperty property) const {
  if (element.getAttribute(PaintPropertyName(property)).has_value()) {
    return true;
  }
  if (const std::optional<RcString> style = element.getAttribute("style")) {
    for (const css::Declaration& declaration :
         css::CSS::ParseStyleAttribute(std::string_view(*style))) {
      if (PaintPropertyFromName(declaration.name) == property) {
        return true;
      }
    }
  }
  const std::vector<RuleDeclaration> declarations = matchedRuleDeclarations(element);
  return std::any_of(
      declarations.begin(), declarations.end(),
      [property](const RuleDeclaration& declaration) { return declaration.property == property; });
}

bool PaintServerUsageIndex::hasImportantRule(const svg::SVGElement& element,
                                             PaintProperty property) const {
  const std::vector<RuleDeclaration> declarations = matchedRuleDeclarations(element);
  return std::any_of(declarations.begin(), declarations.end(),
                     [property](const RuleDeclaration& declaration) {
                       return declaration.property == property && declaration.important;
                     });
}

namespace {

ElementPaint ReadOnlyPaint(const svg::SVGElement& element, PaintReadOnlyReason reason) {
  return ElementPaint{.element = element, .kind = PaintKind::ReadOnly, .readOnlyReason = reason};
}

/// Results of \ref DefinitionDeclares, keyed by definition element, for one classification.
using DefinitionCache = std::unordered_map<Entity, bool>;

/// Whether the subtree of \p definition declares \p property anywhere.
bool DefinitionDeclares(const PaintServerUsageIndex& index, const svg::SVGElement& definition,
                        PaintProperty property) {
  std::deque<svg::SVGElement> pending{definition};
  std::size_t visited = 0;
  while (!pending.empty() && visited++ < kMaximumFocusElements) {
    const svg::SVGElement current = pending.front();
    pending.pop_front();
    if (index.declaresProperty(current, property)) {
      return true;
    }
    for (auto child = current.firstChild(); child.has_value(); child = child->nextSibling()) {
      pending.push_back(*child);
    }
  }
  // An unfinished walk may have missed a declaration, so it cannot prove the paint editable.
  return !pending.empty();
}

/// Whether a selected `<use>` shows paint that its shared definition declares.
bool UseDefinitionDeclares(const PaintServerUsageIndex& index, const svg::SVGElement& element,
                           PaintProperty property, DefinitionCache& cache) {
  if (element.tryType() != svg::ElementType::Use) {
    return false;
  }
  const std::optional<svg::SVGElement> definition =
      index.resolve(svg::Reference(element.cast<svg::SVGUseElement>().href()));
  if (!definition.has_value()) {
    return false;
  }
  const auto [entry, inserted] = cache.try_emplace(definition->entity(), false);
  if (inserted) {
    entry->second = DefinitionDeclares(index, *definition, property);
  }
  return entry->second;
}

ElementPaint ClassifyGradient(const PaintServerUsageIndex& index, const svg::SVGElement& element,
                              const svg::SVGElement& gradient) {
  const PaintServerUsageIndex::TemplateChain chain = index.templateChain(gradient);
  if (chain.external) {
    // Keep the local gradient so a local copy can be made from the chain this document holds.
    ElementPaint paint = ReadOnlyPaint(element, PaintReadOnlyReason::ExternalReference);
    paint.gradient = gradient;
    return paint;
  }
  if (!chain.complete || !index.usersOf(gradient).complete) {
    // Keep the gradient so a switch to solid paint can start from its first stop.
    ElementPaint paint = ReadOnlyPaint(element, PaintReadOnlyReason::UsersUnknown);
    paint.gradient = gradient;
    return paint;
  }
  const bool linear = gradient.tryType() == svg::ElementType::LinearGradient;
  return ElementPaint{.element = element,
                      .kind = linear ? PaintKind::LinearGradient : PaintKind::RadialGradient,
                      .gradient = gradient};
}

ElementPaint ClassifyReference(const PaintServerUsageIndex& index, const svg::SVGElement& element,
                               const svg::PaintServer::ElementReference& reference) {
  if (reference.reference.isExternal()) {
    return ReadOnlyPaint(element, PaintReadOnlyReason::ExternalReference);
  }
  const std::optional<svg::SVGElement> target = index.resolve(reference.reference);
  if (!target.has_value() && !index.complete()) {
    // The walk may have stopped before reaching the target, or an unseen rule may name it.
    return ReadOnlyPaint(element, PaintReadOnlyReason::UsersUnknown);
  }
  if (!target.has_value()) {
    // A missing paint server renders its fallback color, or nothing.
    if (reference.fallback.has_value()) {
      return ElementPaint{
          .element = element, .kind = PaintKind::Solid, .color = reference.fallback};
    }
    return ElementPaint{.element = element, .kind = PaintKind::None};
  }
  if (!IsGradientElement(*target)) {
    return ReadOnlyPaint(element, PaintReadOnlyReason::UnsupportedPaint);
  }
  return ClassifyGradient(index, element, *target);
}

ElementPaint ClassifyComputedPaint(const PaintServerUsageIndex& index,
                                   const svg::SVGElement& element, const svg::PaintServer& paint) {
  if (const auto* solid = std::get_if<svg::PaintServer::Solid>(&paint.value)) {
    return ElementPaint{.element = element, .kind = PaintKind::Solid, .color = solid->color};
  }
  if (const auto* reference = std::get_if<svg::PaintServer::ElementReference>(&paint.value)) {
    return ClassifyReference(index, element, *reference);
  }
  if (std::holds_alternative<svg::PaintServer::None>(paint.value)) {
    return ElementPaint{.element = element, .kind = PaintKind::None};
  }
  return ReadOnlyPaint(element, PaintReadOnlyReason::UnsupportedPaint);
}

ElementPaint ClassifyElement(const PaintServerUsageIndex& index, const svg::SVGElement& element,
                             PaintProperty property, DefinitionCache& definitions) {
  if (index.hasImportantRule(element, property)) {
    return ReadOnlyPaint(element, PaintReadOnlyReason::ImportantStyleRule);
  }
  if (UseDefinitionDeclares(index, element, property, definitions)) {
    return ReadOnlyPaint(element, PaintReadOnlyReason::UseDefinition);
  }
  return ClassifyComputedPaint(index, element, ComputedPaint(element, property));
}

void CombineElementPaint(TargetPaint& result, const ElementPaint& paint, bool first) {
  if (paint.kind == PaintKind::ReadOnly) {
    if (result.kind != PaintKind::ReadOnly) {
      result.kind = PaintKind::ReadOnly;
      result.readOnlyReason = paint.readOnlyReason;
    }
    return;
  }
  if (first) {
    result.kind = paint.kind;
    result.sharedGradient = paint.gradient;
    return;
  }
  if (result.kind != PaintKind::ReadOnly && result.kind != paint.kind) {
    result.kind = PaintKind::Mixed;
  }
  if (result.sharedGradient != paint.gradient) {
    result.sharedGradient.reset();
  }
}

}  // namespace

TargetPaint ClassifyTargetPaint(const PaintServerUsageIndex& index, const PaintEditTarget& target) {
  TargetPaint result;
  DefinitionCache definitions;
  for (const svg::SVGElement& element : target.elements) {
    result.elements.push_back(ClassifyElement(index, element, target.property, definitions));
    CombineElementPaint(result, result.elements.back(), result.elements.size() == 1u);
  }
  if (result.kind == PaintKind::ReadOnly) {
    result.sharedGradient.reset();
  }
  return result;
}

}  // namespace donner::editor
