#include "donner/editor/AnimatedHrefReference.h"

#include <algorithm>
#include <optional>
#include <unordered_set>

#include "donner/base/RcString.h"
#include "donner/svg/graph/Reference.h"

namespace donner::editor {

namespace {

constexpr std::string_view kSvgNamespace = "http://www.w3.org/2000/svg";
constexpr std::string_view kWhitespace = " \t\n\r\f";

/// Whether \p name separates its entries with `;`.
bool IsList(const xml::XMLQualifiedNameRef& name) {
  return name.name == "values";
}

/// Visit the reference in the entry [\p start, \p end) of \p value, if there is one.
bool VisitEntry(std::string_view value, std::size_t start, std::size_t end,
                const std::function<bool(const AnimatedHrefReference&)>& visit) {
  const std::string_view entry = value.substr(start, end - start);
  const std::size_t first = entry.find_first_not_of(kWhitespace);
  if (first == std::string_view::npos) {
    return true;
  }
  const std::string_view url =
      entry.substr(first, entry.find_last_not_of(kWhitespace) + 1u - first);
  if (url.size() > svg::Reference::kMaximumHrefBytes) {
    return true;
  }
  const RcString id = svg::Reference(RcString(url)).sameDocumentId();
  return id.empty() || visit({.id = id, .start = start + first, .end = start + first + url.size()});
}

/// Whether an SVG element \p tag reads \p name as a value of its animation.
bool HoldsAnimationValue(const xml::XMLQualifiedNameRef& tag,
                         const xml::XMLQualifiedNameRef& name) {
  if (name.name == "to") {
    return tag.name == "animate" || tag.name == "set";
  }
  return tag.name == "animate" &&
         (name.name == "values" || name.name == "from" || name.name == "by");
}

}  // namespace

bool IsAnimatedHrefAttribute(const xml::XMLNode& element, const xml::XMLQualifiedNameRef& name) {
  if (!name.namespacePrefix.empty() || element.type() != xml::XMLNode::Type::Element) {
    return false;
  }
  const xml::XMLQualifiedNameRef tag = element.tagName();
  if (!HoldsAnimationValue(tag, name)) {
    return false;
  }
  const std::optional<RcString> target = element.getAttribute("attributeName");
  return target.has_value() && (*target == "href" || *target == "xlink:href") &&
         element.getNamespaceUri(tag.namespacePrefix) == kSvgNamespace;
}

bool VisitAnimatedHrefReferences(const xml::XMLQualifiedNameRef& name, std::string_view value,
                                 const std::function<bool(const AnimatedHrefReference&)>& visit) {
  if (!IsList(name)) {
    return VisitEntry(value, 0, value.size(), visit);
  }
  for (std::size_t start = 0; start <= value.size();) {
    const std::size_t end = std::min(value.find(';', start), value.size());
    if (!VisitEntry(value, start, end, visit)) {
      return false;
    }
    start = end + 1u;
  }
  return true;
}

bool VisitAnimatedHrefTargets(const xml::XMLQualifiedNameRef& name, std::string_view value,
                              const std::function<bool(const AnimatedHrefReference&)>& visit) {
  std::unordered_set<std::string> seen;
  return VisitAnimatedHrefReferences(name, value, [&](const AnimatedHrefReference& reference) {
    return !seen.emplace(reference.id).second || visit(reference);
  });
}

std::string AnimatedHrefListEntry(std::string_view url) {
  std::string entry;
  entry.reserve(url.size());
  for (const char c : url) {
    if (c == ';') {
      entry += "%3B";
    } else {
      entry += c;
    }
  }
  return entry;
}

std::string AnimatedHrefForId(const xml::XMLQualifiedNameRef& name, std::string_view id) {
  const RcString url = svg::Reference::UrlForId(id);
  return IsList(name) ? AnimatedHrefListEntry(url) : url.str();
}

}  // namespace donner::editor
