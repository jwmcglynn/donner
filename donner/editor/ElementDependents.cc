#include "donner/editor/ElementDependents.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <variant>
#include <vector>

#include "donner/base/RcString.h"
#include "donner/base/StringUtils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/editor/AnimatedHrefReference.h"
#include "donner/editor/CssSourceReference.h"
#include "donner/svg/SVGAnimationQuery.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {

namespace {

/// Ids defined inside the removed subtrees.
using IdSet = std::unordered_set<std::string>;

/// Charges the work of one scan against \ref DependentScanLimits.
class ScanBudget {
public:
  explicit ScanBudget(const DependentScanLimits& limits) : limits_(limits) {}

  /// Charge one visited element. @return false once the element limit is exceeded.
  bool chargeElement() { return charge(elements_, 1u, limits_.maxElements); }

  /// Charge @p bytes of inspected attribute text. @return false once the byte limit is exceeded.
  bool chargeBytes(std::size_t bytes) {
    return charge(attributeBytes_, bytes, limits_.maxAttributeBytes);
  }

  /// Charge one visited CSS component. @return false once the component limit is exceeded.
  bool chargeCssComponent() { return charge(cssComponents_, 1u, limits_.maxCssComponents); }

  /// Whether a limit stopped the scan.
  [[nodiscard]] bool exhausted() const { return exhausted_; }

private:
  bool charge(std::size_t& counter, std::size_t amount, std::size_t limit) {
    if (exhausted_ || amount > limit - counter) {
      exhausted_ = true;
      return false;
    }
    counter += amount;
    return true;
  }

  const DependentScanLimits& limits_;
  std::size_t elements_ = 0;
  std::size_t attributeBytes_ = 0;
  std::size_t cssComponents_ = 0;
  bool exhausted_ = false;
};

/// Whether @p fragment names one of @p ids.
bool NamesRemovedId(std::string_view fragment, const IdSet& ids) {
  return !fragment.empty() && ids.contains(std::string(fragment));
}

/// Called with each id a reference names. Returns false to stop the walk.
using FragmentVisitor = std::function<bool(std::string_view id)>;

/// Visit the id that @p reference names in its own document, if it names one.
/// @return false if @p visit stopped the walk.
bool VisitReference(const svg::Reference& reference, const FragmentVisitor& visit) {
  const RcString id = reference.sameDocumentId();
  return id.empty() || visit(id);
}

/// Visit the syncbase and event-base element ids of a `begin` or `end` timing list, read with the
/// engine's timing-list parser. @return false if @p visit stopped the walk.
bool VisitTimingFragments(std::string_view value, const FragmentVisitor& visit) {
  return std::ranges::all_of(svg::AnimationTimingSourceIds(value), visit);
}

/// Visit every `url(#id)` fragment in parsed CSS component values.
/// @return false if @p visit stopped the walk.
bool VisitCssValueFragments(std::span<const css::ComponentValue> values, std::string_view cssText,
                            const FragmentVisitor& visit, ScanBudget& budget) {
  bool stopped = false;
  const CssSourceReferenceHooks hooks{.consume = [&budget] { return budget.chargeCssComponent(); }};
  VisitCssSourceReferences(
      values, cssText,
      [&](const CssSourceReference& reference) {
        if (reference.kind == CssSourceReference::Kind::FragmentUrl && !visit(reference.name)) {
          stopped = true;
          return false;
        }
        return true;
      },
      {}, hooks);
  return !stopped;
}

/// Visit the `url(#id)` fragments of a `style` attribute or presentation attribute value.
/// @return false if @p visit stopped the walk.
bool VisitCssAttributeFragments(const xml::XMLQualifiedNameRef& name, std::string_view value,
                                const FragmentVisitor& visit, ScanBudget& budget) {
  // Every CSS reference is a function, so a value without '(' cannot hold one.
  if (value.find('(') == std::string_view::npos) {
    return true;
  }
  if (name.name != "style") {
    return VisitCssValueFragments(css::parser::ValueParser::Parse(value), value, visit, budget);
  }
  for (const css::Declaration& declaration :
       css::parser::DeclarationListParser::ParseOnlyDeclarations(value)) {
    if (!VisitCssValueFragments(declaration.values, value, visit, budget)) {
      return false;
    }
  }
  return true;
}

/// Which reader parses an attribute for references; `None` for attributes that never hold one.
enum class AttributeReader { None, Href, AnimatedHref, Timing, Css };

/// The reader for attribute @p name of @p node.
AttributeReader ReaderFor(const xml::XMLNode& node, const xml::XMLQualifiedNameRef& name) {
  if (name.name == "href") {
    return AttributeReader::Href;
  }
  if (!name.namespacePrefix.empty()) {
    return AttributeReader::None;
  }
  if (name.name == "begin" || name.name == "end") {
    return AttributeReader::Timing;
  }
  if (IsAnimatedHrefAttribute(node, name)) {
    return AttributeReader::AnimatedHref;
  }
  const bool cssAttribute =
      name.name == "style" || svg::PropertyRegistry::isPresentationAttributeName(name.name);
  return cssAttribute ? AttributeReader::Css : AttributeReader::None;
}

/// Whether @p reader parses @p value. Every CSS reference is a function, so a CSS value without
/// '(' (path data, for one) is not parsed, and neither is an animated `href` without '#'.
bool ParsesValue(AttributeReader reader, std::string_view value) {
  switch (reader) {
    case AttributeReader::None: return false;
    case AttributeReader::Css: return value.find('(') != std::string_view::npos;
    case AttributeReader::AnimatedHref: return value.find('#') != std::string_view::npos;
    case AttributeReader::Href:
    case AttributeReader::Timing: return true;
  }
  return true;
}

/// Visit the ids one attribute names. @return false if @p visit stopped the walk.
bool VisitAttributeFragments(AttributeReader reader, const xml::XMLQualifiedNameRef& name,
                             const RcString& value, const FragmentVisitor& visit,
                             ScanBudget& budget) {
  switch (reader) {
    case AttributeReader::Href: return VisitReference(value, visit);
    case AttributeReader::AnimatedHref:
      return VisitAnimatedHrefReferences(
          name, value,
          [&visit](const AnimatedHrefReference& reference) { return visit(reference.id); });
    case AttributeReader::Timing: return VisitTimingFragments(value, visit);
    case AttributeReader::Css: return VisitCssAttributeFragments(name, value, visit, budget);
    case AttributeReader::None: return true;
  }
  return true;
}

/// Visit the ids @p element's attributes name. @return false if @p visit stopped the walk.
///
/// Only the values a reader parses are charged to the byte limit, so large path data and point
/// lists, which never hold a reference, do not use it up.
bool VisitElementAttributeFragments(const svg::SVGElement& element, const FragmentVisitor& visit,
                                    ScanBudget& budget) {
  const std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(element.entityHandle());
  if (!node.has_value()) {
    return true;
  }
  for (const xml::XMLQualifiedNameRef& name : element.attributes()) {
    const AttributeReader reader = ReaderFor(*node, name);
    if (reader == AttributeReader::None) {
      continue;
    }
    const std::optional<RcString> value = element.getAttribute(name);
    if (!value.has_value() || !ParsesValue(reader, value->str())) {
      continue;
    }
    if (!budget.chargeBytes(value->size())) {
      return true;  // The exhausted budget reports the scan incomplete.
    }
    if (!VisitAttributeFragments(reader, name, *value, visit, budget)) {
      return false;
    }
  }
  return true;
}

/// The id that a paint reference names, or empty when the paint is not a reference.
RcString PaintFragment(const std::optional<svg::PaintServer>& paint) {
  if (!paint.has_value() || !paint->is<svg::PaintServer::ElementReference>()) {
    return {};
  }
  return paint->get<svg::PaintServer::ElementReference>().reference.sameDocumentId();
}

/// The id that an optional reference names, or empty.
RcString ReferenceFragment(const std::optional<svg::Reference>& reference) {
  return reference.has_value() ? reference->sameDocumentId() : RcString();
}

/// Visit @p fragment unless it is empty. @return false if @p visit stopped the walk.
bool VisitNonEmpty(std::string_view fragment, const FragmentVisitor& visit) {
  return fragment.empty() || visit(fragment);
}

/// Visit any same-document `<mask>` references inside a borrowed `mask-image` layer list,
/// charging each layer to @p budget so shared multi-layer rules stay bounded.
/// @return false if @p visit stopped the walk.
bool VisitMaskImageReferences(const std::vector<svg::MaskImageSource>* maskImages,
                              const FragmentVisitor& visit, ScanBudget& budget) {
  if (maskImages == nullptr) {
    return true;
  }
  for (const svg::MaskImageSource& source : *maskImages) {
    if (!budget.chargeCssComponent()) {
      return true;  // The exhausted budget reports the scan incomplete.
    }
    if (const auto* reference = std::get_if<svg::Reference>(&source.value);
        reference != nullptr && !VisitReference(*reference, visit)) {
      return false;
    }
  }
  return true;
}

/// Visit any same-document `<filter>` references inside a borrowed `filter` list,
/// charging each filter effect to @p budget. @return false if @p visit stopped the walk.
bool VisitFilterReferences(const std::vector<svg::FilterEffect>* effects,
                           const FragmentVisitor& visit, ScanBudget& budget) {
  if (effects == nullptr) {
    return true;
  }
  for (const svg::FilterEffect& effect : *effects) {
    if (!budget.chargeCssComponent()) {
      return true;  // The exhausted budget reports the scan incomplete.
    }
    if (const auto* reference = std::get_if<svg::FilterEffect::ElementReference>(&effect.value);
        reference != nullptr && !VisitReference(reference->reference, visit)) {
      return false;
    }
  }
  return true;
}

/// Visit the non-inherited computed references (`clip-path`, `mask`, `filter`).
/// @return false if @p visit stopped the walk.
bool VisitUninheritedReferences(const svg::PropertyRegistry& style, const FragmentVisitor& visit,
                                ScanBudget& budget) {
  if (const auto* clip = style.clipPath.getStoredValue()) {
    if (const auto* reference = std::get_if<svg::Reference>(&clip->value);
        reference != nullptr && !VisitReference(*reference, visit)) {
      return false;
    }
  }
  if (!VisitMaskImageReferences(style.maskImage.getStoredValue(), visit, budget)) {
    return false;
  }
  return VisitFilterReferences(style.filter.getStoredValue(), visit, budget);
}

/// Visit the ids @p element's computed style references, taking an inherited reference only where
/// it differs from the parent's, so it is visited once. @return false if @p visit stopped the walk.
bool VisitComputedStyleFragments(const svg::SVGElement& element, const FragmentVisitor& visit,
                                 ScanBudget& budget) {
  const svg::PropertyRegistry& style = element.getComputedStyle();
  if (!VisitUninheritedReferences(style, visit, budget)) {
    return false;
  }
  const std::optional<svg::SVGElement> parent = element.parentElement();
  const svg::PropertyRegistry* parentStyle =
      parent.has_value() ? &parent->getComputedStyle() : nullptr;
  using Accessor = RcString (*)(const svg::PropertyRegistry&);
  static constexpr Accessor kInheritedReferences[] = {
      [](const svg::PropertyRegistry& s) { return PaintFragment(s.fill.get()); },
      [](const svg::PropertyRegistry& s) { return PaintFragment(s.stroke.get()); },
      [](const svg::PropertyRegistry& s) { return ReferenceFragment(s.markerStart.get()); },
      [](const svg::PropertyRegistry& s) { return ReferenceFragment(s.markerMid.get()); },
      [](const svg::PropertyRegistry& s) { return ReferenceFragment(s.markerEnd.get()); },
  };
  for (const Accessor accessor : kInheritedReferences) {
    const RcString own = accessor(style);
    const RcString inherited = parentStyle != nullptr ? accessor(*parentStyle) : RcString();
    if (own != inherited && !VisitNonEmpty(own, visit)) {
      return false;
    }
  }
  return true;
}

/// Visit every id @p element references, through its attributes and its computed style.
/// @return false if @p visit stopped the walk.
bool VisitElementFragments(const svg::SVGElement& element, const FragmentVisitor& visit,
                           ScanBudget& budget) {
  return VisitElementAttributeFragments(element, visit, budget) &&
         VisitComputedStyleFragments(element, visit, budget);
}

/// Push @p element's children onto @p stack.
void PushChildren(const svg::SVGElement& element, std::vector<svg::SVGElement>& stack) {
  for (std::optional<svg::SVGElement> child = element.firstChild(); child.has_value();
       child = child->nextSibling()) {
    stack.push_back(*child);
  }
}

/// Collect the ids of every element in the subtree rooted at @p root.
void CollectSubtreeIds(const svg::SVGElement& root, IdSet& ids, ScanBudget& budget) {
  std::vector<svg::SVGElement> stack{root};
  while (!stack.empty() && budget.chargeElement()) {
    const svg::SVGElement element = stack.back();
    stack.pop_back();
    if (const RcString id = element.id(); !id.empty()) {
      ids.insert(std::string(id.str()));
    }
    PushChildren(element, stack);
  }
}

/// Count the elements outside the removed subtrees that reference one of @p ids.
std::size_t CountReferencingElements(const svg::SVGElement& documentRoot,
                                     const std::unordered_set<Entity>& removedRoots,
                                     const IdSet& ids, ScanBudget& budget) {
  std::size_t count = 0;
  std::vector<svg::SVGElement> stack{documentRoot};
  while (!stack.empty() && budget.chargeElement()) {
    const svg::SVGElement element = stack.back();
    stack.pop_back();
    if (removedRoots.contains(element.entity())) {
      continue;
    }
    const bool referencesRemovedId = !VisitElementFragments(
        element, [&ids](std::string_view fragment) { return !NamesRemovedId(fragment, ids); },
        budget);
    if (referencesRemovedId) {
      ++count;
    }
    PushChildren(element, stack);
  }
  return count;
}

}  // namespace

std::ostream& operator<<(std::ostream& os, const ElementDependents& dependents) {
  return os << "ElementDependents{count=" << dependents.count
            << ", complete=" << (dependents.complete ? "true" : "false") << "}";
}

ElementDependents CountElementDependents(const svg::SVGDocument& document,
                                         std::span<const svg::SVGElement> removed,
                                         const DependentScanLimits& limits) {
  [[maybe_unused]] const svg::DocumentWriteAccess access = document.writeAccess();
  ScanBudget budget(limits);
  IdSet ids;
  std::unordered_set<Entity> removedRoots;
  for (const svg::SVGElement& root : removed) {
    removedRoots.insert(root.entity());
    CollectSubtreeIds(root, ids, budget);
  }
  if (budget.exhausted()) {
    return {.count = 0, .complete = false};
  }
  if (ids.empty()) {
    return {};
  }

  const std::size_t count =
      CountReferencingElements(document.svgElement(), removedRoots, ids, budget);
  return {.count = count, .complete = !budget.exhausted()};
}

bool ReferencedIds::names(std::string_view id) const {
  return ids.contains(std::string(id)) ||
         (!caseInsensitiveIds.empty() &&
          caseInsensitiveIds.contains(StringUtils::ToLowerAscii(id)));
}

ReferencedIds CollectReferencedIds(const svg::SVGDocument& document,
                                   const DependentScanLimits& limits) {
  [[maybe_unused]] const svg::DocumentWriteAccess access = document.writeAccess();
  ScanBudget budget(limits);
  ReferencedIds result;
  const FragmentVisitor collect = [&result](std::string_view fragment) {
    result.ids.insert(std::string(fragment));
    return true;
  };
  std::vector<svg::SVGElement> stack{document.svgElement()};
  while (!stack.empty()) {
    const svg::SVGElement element = stack.back();
    stack.pop_back();
    if (const RcString id = element.id(); !id.empty()) {
      result.ids.insert(std::string(id.str()));
    }
    // Defined ids are read in full; references and selector ids are bounded.
    if (!budget.exhausted() && budget.chargeElement()) {
      std::ignore = VisitElementFragments(element, collect, budget);
      if (element.isa<svg::SVGStyleElement>()) {
        std::ignore = element.cast<svg::SVGStyleElement>().visitSelectorIds(
            [&budget, &collect, &result](const svg::SVGStyleElement::SelectorId& selectorId) {
              if (!budget.chargeCssComponent()) {
                return false;
              }
              if (selectorId.caseInsensitive) {
                result.caseInsensitiveIds.insert(StringUtils::ToLowerAscii(selectorId.id));
                return true;
              }
              return collect(selectorId.id);
            });
      }
    }
    PushChildren(element, stack);
  }
  result.complete = !budget.exhausted();
  return result;
}

}  // namespace donner::editor
