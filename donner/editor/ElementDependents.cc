#include "donner/editor/ElementDependents.h"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>

#include "donner/base/RcString.h"
#include "donner/base/StringUtils.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/editor/CssSourceReference.h"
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

/// Collect the ids of every element in the subtree rooted at @p root.
void CollectSubtreeIds(const svg::SVGElement& root, IdSet& ids, ScanBudget& budget) {
  std::vector<svg::SVGElement> stack{root};
  while (!stack.empty() && budget.chargeElement()) {
    const svg::SVGElement element = stack.back();
    stack.pop_back();
    if (const RcString id = element.id(); !id.empty()) {
      ids.insert(std::string(id.str()));
    }
    for (std::optional<svg::SVGElement> child = element.firstChild(); child.has_value();
         child = child->nextSibling()) {
      stack.push_back(*child);
    }
  }
}

/// Whether an `href` value is a same-document fragment that names a removed id.
bool HrefNamesRemovedId(std::string_view value, const IdSet& ids) {
  const std::string_view trimmed = StringUtils::TrimWhitespace(value);
  return trimmed.size() > 1u && trimmed.front() == '#' && NamesRemovedId(trimmed.substr(1), ids);
}

/// Whether parsed CSS component values hold a `url(#id)` that names a removed id.
bool CssValuesNameRemovedId(std::span<const css::ComponentValue> values, std::string_view cssText,
                            const IdSet& ids, ScanBudget& budget) {
  bool found = false;
  const CssSourceReferenceHooks hooks{.consume = [&budget] { return budget.chargeCssComponent(); }};
  VisitCssSourceReferences(
      values, cssText,
      [&](const CssSourceReference& reference) {
        if (reference.kind == CssSourceReference::Kind::FragmentUrl &&
            NamesRemovedId(reference.name, ids)) {
          found = true;
          return false;
        }
        return true;
      },
      {}, hooks);
  return found;
}

/// Whether a `style` attribute or presentation attribute value references a removed id.
bool CssAttributeNamesRemovedId(const xml::XMLQualifiedNameRef& name, std::string_view value,
                                const IdSet& ids, ScanBudget& budget) {
  // Every CSS reference is a function, so a value without '(' cannot hold one.
  if (value.find('(') == std::string_view::npos) {
    return false;
  }
  if (name.name == "style") {
    for (const css::Declaration& declaration :
         css::parser::DeclarationListParser::ParseOnlyDeclarations(value)) {
      if (CssValuesNameRemovedId(declaration.values, value, ids, budget)) {
        return true;
      }
    }
    return false;
  }
  return CssValuesNameRemovedId(css::parser::ValueParser::Parse(value), value, ids, budget);
}

/// Whether one of @p element's attributes references a removed id.
bool AttributesNameRemovedId(const svg::SVGElement& element, const IdSet& ids,
                             ScanBudget& budget) {
  for (const xml::XMLQualifiedNameRef& name : element.attributes()) {
    const std::optional<RcString> value = element.getAttribute(name);
    if (!value.has_value() || !budget.chargeBytes(value->size())) {
      continue;
    }
    if (name.name == "href") {
      if (HrefNamesRemovedId(value->str(), ids)) {
        return true;
      }
      continue;
    }
    const bool cssAttribute =
        name.namespacePrefix.empty() &&
        (name.name == "style" || svg::PropertyRegistry::isPresentationAttributeName(name.name));
    if (cssAttribute && CssAttributeNamesRemovedId(name, value->str(), ids, budget)) {
      return true;
    }
  }
  return false;
}

/// The fragment of a paint reference, or empty when the paint is not a reference.
std::string_view PaintFragment(const std::optional<svg::PaintServer>& paint) {
  if (!paint.has_value() || !paint->is<svg::PaintServer::ElementReference>()) {
    return {};
  }
  return paint->get<svg::PaintServer::ElementReference>().reference.fragment();
}

/// The fragment of an optional reference, or empty.
std::string_view ReferenceFragment(const std::optional<svg::Reference>& reference) {
  return reference.has_value() ? reference->fragment() : std::string_view();
}

/// Whether an inherited reference was specified on this element rather than inherited: it names a
/// removed id and differs from the parent's computed value.
bool SpecifiedHereNamesRemovedId(std::string_view own, std::string_view inherited,
                                 const IdSet& ids) {
  return own != inherited && NamesRemovedId(own, ids);
}

/// Whether a non-inherited computed reference (`clip-path`, `mask`, `filter`) names a removed id.
bool UninheritedReferencesNameRemovedId(const svg::PropertyRegistry& style, const IdSet& ids) {
  if (const std::optional<svg::ClipPath> clip = style.clipPath.get(); clip.has_value()) {
    if (const auto* reference = std::get_if<svg::Reference>(&clip->value);
        reference != nullptr && NamesRemovedId(reference->fragment(), ids)) {
      return true;
    }
  }
  if (NamesRemovedId(ReferenceFragment(style.mask.get()), ids)) {
    return true;
  }
  for (const svg::FilterEffect& effect : style.filter.get().value_or(std::vector<svg::FilterEffect>{})) {
    if (const auto* reference = std::get_if<svg::FilterEffect::ElementReference>(&effect.value);
        reference != nullptr && NamesRemovedId(reference->reference.fragment(), ids)) {
      return true;
    }
  }
  return false;
}

/// Whether @p element's computed style references a removed id, counting an inherited reference
/// only where it is specified.
bool ComputedStyleNamesRemovedId(const svg::SVGElement& element, const IdSet& ids) {
  const svg::PropertyRegistry& style = element.getComputedStyle();
  if (UninheritedReferencesNameRemovedId(style, ids)) {
    return true;
  }
  const std::optional<svg::SVGElement> parent = element.parentElement();
  const svg::PropertyRegistry* parentStyle = parent.has_value() ? &parent->getComputedStyle()
                                                                : nullptr;
  const auto inherited = [parentStyle](auto member) -> std::string_view {
    return parentStyle != nullptr ? member(*parentStyle) : std::string_view();
  };
  const auto fill = [](const svg::PropertyRegistry& s) { return PaintFragment(s.fill.get()); };
  const auto stroke = [](const svg::PropertyRegistry& s) { return PaintFragment(s.stroke.get()); };
  const auto markerStart = [](const svg::PropertyRegistry& s) {
    return ReferenceFragment(s.markerStart.get());
  };
  const auto markerMid = [](const svg::PropertyRegistry& s) {
    return ReferenceFragment(s.markerMid.get());
  };
  const auto markerEnd = [](const svg::PropertyRegistry& s) {
    return ReferenceFragment(s.markerEnd.get());
  };
  return SpecifiedHereNamesRemovedId(fill(style), inherited(fill), ids) ||
         SpecifiedHereNamesRemovedId(stroke(style), inherited(stroke), ids) ||
         SpecifiedHereNamesRemovedId(markerStart(style), inherited(markerStart), ids) ||
         SpecifiedHereNamesRemovedId(markerMid(style), inherited(markerMid), ids) ||
         SpecifiedHereNamesRemovedId(markerEnd(style), inherited(markerEnd), ids);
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
    if (AttributesNameRemovedId(element, ids, budget) || ComputedStyleNamesRemovedId(element, ids)) {
      ++count;
    }
    for (std::optional<svg::SVGElement> child = element.firstChild(); child.has_value();
         child = child->nextSibling()) {
      stack.push_back(*child);
    }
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

}  // namespace donner::editor
