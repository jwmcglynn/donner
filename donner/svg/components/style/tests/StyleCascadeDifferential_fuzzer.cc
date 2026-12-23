/// @file
/// Differential fuzzer for the rule index and the ancestor filter: a stylesheet from the input and
/// a small element tree built from it must cascade identically whether each element tests only the
/// index's candidate rules or every rule, and with the ancestor filter or without it, the latter on
/// prepared first frames, full restyles, single-entity restyles, retained updates and partial
/// rebuilds.
///
/// Input: stylesheet text, a NUL byte, then the tree, three bytes per element. The first byte picks
/// the tag and how far to step out of the open elements before it; the second picks its id and
/// class; the third picks up to two attributes and local declarations.
///
/// Up to half of the mutations insert a whole generated rule (see \ref LLVMFuzzerCustomMutator).
/// Mutating text rarely spells a whole pseudo-class, and an input cascades many documents, so a
/// short run would otherwise not reach most selectors.
///
/// The vocabulary covers how the index reads keys: mixed-case and namespaced tags, unknown and
/// foreign elements, class lists with repeated tokens and every whitespace separator, and
/// attribute names that differ only in case. Every document also holds a raw XML element, a
/// comment, a processing instruction and text, none of which has an SVG element type. The harness
/// instantiates local `<use>` targets and compares both cached paths after stylesheet rewrites,
/// type changes and element replacement.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/css/CSS.h"
#include "donner/css/selectors/PseudoClassSelector.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/components/ClassComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/CustomPropertyMap.h"
#include "donner/svg/components/style/MatchedPropertiesCache.h"
#include "donner/svg/components/style/ParallelStylePass.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {
namespace {

constexpr std::array<std::string_view, 16> kTags = {
    "g",    "rect",           "circle",   "Rect",          "path",     "text",   "svg",  "use",
    "RECT", "linearGradient", "clipPath", "foreignObject", "svg:rect", "x:rect", "stop", "unknown"};
constexpr std::array<std::string_view, 4> kIds = {"", "a", "b", "A"};
/// Class lists. `|` stands for a form feed, which XML text cannot hold; it is written through the
/// class component after parsing.
constexpr std::array<std::string_view, 16> kClasses = {
    "",     "a",          "b",     "a b",        "A",   "c a",
    "b  c", "x",          "a a a", "&#9;a&#10;", "a|b", "&#13;b&#13;&#10; a",
    " a ",  "a&#9;&#9;a", "A a",   "b&#9;b b"};
constexpr std::array<std::string_view, 8> kAttributes = {"",
                                                         " fill=\"red\"",
                                                         " data-k=\"1\"",
                                                         " viewBox=\"0 0 1 1\"",
                                                         " VIEWBOX=\"1\"",
                                                         " Fill=\"red\"",
                                                         " data-K=\"1\"",
                                                         " viewbox=\"1\""};
constexpr std::array<std::string_view, 4> kLocalDeclarations = {
    "", " style=\"fill: red\"", " style=\"font-size: 2em; text-decoration-thickness: 1rem\"",
    " style=\"stop-opacity: .25; flood-opacity: .75\""};
constexpr std::array<std::string_view, 4> kRuleDeclarations = {
    "{fill:red}", "{stroke:blue!important}", "{--ink:green;opacity:.5}", "{font-size:2em}"};
/// An input with this many `{` gets no more generated rules. Each rule is matched in every cascade
/// of an input, so a long stylesheet would make the input take seconds.
constexpr std::ptrdiff_t kMaximumGeneratedRules = 8;
/// Bytes of input per element.
constexpr std::size_t kElementBytes = 3;
constexpr std::size_t kMaximumElements = 64;

void Require(bool condition, std::source_location where = std::source_location::current()) {
  if (!condition) {
    std::fprintf(stderr, "Cascade differential mismatch at line %u\n", where.line());
    std::abort();
  }
}

/// Simple selectors of the generated rules: every supported pseudo-class without an argument, and
/// one of each other kind of selector for elements.
const std::vector<std::string>& SimpleSelectors() {
  static const std::vector<std::string> selectors = [] {
    std::vector<std::string> result = {"*", "*|rect", ".a", "#a", "[id]", "[*|class~=a]"};
    for (const std::string_view name : css::PseudoClassSelector::kSimpleNames) {
      result.push_back(":" + std::string(name));
    }
    return result;
  }();
  return selectors;
}

/// Selectors of the generated rules, where `S` and `T` stand for simple selectors: every combinator
/// that can match and every supported pseudo-class with an argument.
const std::vector<std::string>& SelectorForms() {
  static const std::vector<std::string> forms = [] {
    std::vector<std::string> result = {"S",
                                       "S T",
                                       "S > T",
                                       "S + T",
                                       "S ~ T",
                                       ":has(> S, + T)",
                                       ":has(~ S T)",
                                       ":nth-child(2n+1 of S)",
                                       ":nth-last-child(n of S)"};
    for (const std::string_view name : css::PseudoClassSelector::kAnbNames) {
      result.push_back("S:" + std::string(name) + "(2n+1)");
    }
    for (const std::string_view name : css::PseudoClassSelector::kSelectorListNames) {
      result.push_back(":" + std::string(name) + "(S, T)");
    }
    return result;
  }();
  return forms;
}

/// Replace `S` and `T` in \p form by \p first and \p second.
std::string GeneratedSelector(std::string_view form, std::string_view first,
                              std::string_view second) {
  std::string selector;
  for (const char c : form) {
    if (c == 'S') {
      selector += first;
    } else if (c == 'T') {
      selector += second;
    } else {
      selector.push_back(c);
    }
  }
  return selector;
}

void AppendUseFixtures(std::string& svg, std::string_view tree) {
  const std::uint8_t choice = tree.empty() ? 0 : static_cast<std::uint8_t>(tree.front());
  const std::string_view resourceTag = choice & 1 ? "symbol" : "g";
  svg += "<" + std::string(resourceTag) + R"( id="fuzz-resource"><rect class="cache-probe")";
  if (choice & 4) {
    svg += R"svg( fill="var(--ink, red)" style="--edge:var(--ink);stroke:var(--edge, blue)")svg";
  }
  svg += "/>";
  svg += "</" + std::string(resourceTag) + R"(></defs><use id="fuzz-use" href="#fuzz-resource")";
  if (choice & 4) {
    svg += R"( style="--ink:green")";
  }
  svg += "/>";
  if (choice & 2) {
    svg += R"(<use id="fuzz-use-2" href="#fuzz-resource" fill="blue"/>)";
  }
}

std::string MakeDocument(std::string_view css, std::string_view tree) {
  std::string svg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:svg="http://www.w3.org/2000/svg" )"
      R"(xmlns:x="urn:example:x"><style id="fuzz-sheet"><![CDATA[.cache-probe { opacity: .25; })";
  for (std::size_t i = 0; i < css.size(); ++i) {
    // Keep the CDATA section closed only by its own terminator.
    if (css.substr(i, 3) != "]]>") {
      svg.push_back(css[i]);
    }
  }
  svg += R"(]]></style><g id="fuzz-wrapped" class="a"><rect/></g>)"
         R"(<rect id="fuzz-probe" class="cache-probe"/><defs>)";
  AppendUseFixtures(svg, tree);
  std::vector<std::string_view> open;
  for (std::size_t i = 0; i + kElementBytes <= tree.size() && i / kElementBytes < kMaximumElements;
       i += kElementBytes) {
    const auto shape = static_cast<std::uint8_t>(tree[i]);
    const auto keys = static_cast<std::uint8_t>(tree[i + 1]);
    const auto attributes = static_cast<std::uint8_t>(tree[i + 2]);
    for (std::size_t close = shape >> 6; close > 0 && !open.empty(); --close) {
      svg += "</" + std::string(open.back()) + ">";
      open.pop_back();
    }
    const std::string_view tag = kTags[shape & 15];
    svg += "<" + std::string(tag);
    if (const std::string_view id = kIds[keys & 3]; !id.empty()) {
      svg += " id=\"" + std::string(id) + "\"";
    }
    if (const std::string_view className = kClasses[(keys >> 2) & 15]; !className.empty()) {
      svg += " class=\"" + std::string(className) + "\"";
    }
    // A repeated attribute makes the document fail to parse in both cascades.
    svg += kAttributes[attributes & 7];
    svg += kAttributes[(attributes >> 3) & 7];
    svg += kLocalDeclarations[attributes >> 6];
    svg += ">";
    open.push_back(tag);
  }
  while (!open.empty()) {
    svg += "</" + std::string(open.back()) + ">";
    open.pop_back();
  }
  return svg + "</svg>";
}

void PopulateUses(SVGDocument& document, ParseWarningSink& warnings) {
  Registry& registry = document.registry();
  for (const std::string_view selector : {"#fuzz-use", "#fuzz-use-2"}) {
    const std::optional<SVGElement> element = document.querySelector(selector);
    if (!element) {
      continue;
    }
    const EntityHandle use = element->entityHandle();
    const auto target = use.get<components::ShadowTreeComponent>().mainTargetEntity(registry);
    Require(target.has_value());
    auto& tree = registry.emplace<components::ComputedShadowTreeComponent>(use.entity());
    components::ShadowTreeSystem().populateInstance(use, tree, components::ShadowBranchType::Main,
                                                    target->handle.entity(),
                                                    RcString("#fuzz-resource"), warnings);
    Require(tree.mainBranch && !tree.mainBranch->shadowEntities.empty());
  }
}

/// Wrap an element of \p document in a raw XML element, beside nodes that are not elements. The
/// parser drops such nodes and types every element, but edits through the XML DOM can add them.
void AddNodesWithoutElementType(SVGDocument& document) {
  const std::optional<SVGElement> element = document.querySelector("#fuzz-wrapped");
  Require(element.has_value());
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode wrapped = xml::XMLNode::TryCast(element->entityHandle()).value();
  xml::XMLNode wrapper = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  wrapper.setAttribute("class", "a");
  wrapped.parentElement().value().insertBefore(wrapper, wrapped);
  wrapper.appendChild(xml::XMLNode::CreateCommentNode(xmlDocument, "comment"));
  wrapper.appendChild(xml::XMLNode::CreateProcessingInstructionNode(xmlDocument, "target", "data"));
  wrapper.appendChild(wrapped);
  wrapper.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, "text"));
}

/// Parse \p svg, writing the form feeds of the class lists, without computing any style.
std::optional<SVGDocument> Parse(const std::string& svg) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(svg, warnings);
  if (parsed.hasError()) {
    return std::nullopt;
  }
  SVGDocument document = std::move(parsed.result());
  // Before the first cascade, so nothing computed from the old class list needs invalidating.
  for (auto [entity, component] : document.registry().view<components::ClassComponent>().each()) {
    std::string className(component.className);
    std::replace(className.begin(), className.end(), '|', '\f');
    component.className = RcString(className);
  }
  AddNodesWithoutElementType(document);
  return document;
}

std::optional<SVGDocument> Cascade(const std::string& svg, bool unindexed, bool cacheDisabled) {
  std::optional<SVGDocument> document = Parse(svg);
  if (!document) {
    return std::nullopt;
  }
  if (unindexed) {
    // The oracle skips no rule, so it runs without the ancestor filter as well.
    document->registry().ctx().emplace<components::UnindexedCascadeForTesting>();
    document->registry().ctx().emplace<components::UnfilteredCascadeForTesting>();
  }
  if (cacheDisabled) {
    document->registry().ctx().emplace<components::DisableMatchedPropertiesCacheForTesting>();
  }
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  PopulateUses(*document, warnings);
  components::StyleSystem().computeAllStyles(document->registry(), warnings);
  return document;
}

const components::CustomPropertyMap* ComputedCustomProperties(
    const components::ComputedStyleComponent& computed) {
  return computed.style ? computed.style->customProperties.get() : nullptr;
}

void RequireSameCustomProperties(const components::ComputedStyleComponent& left,
                                 const components::ComputedStyleComponent& right) {
  const auto* leftMap = ComputedCustomProperties(left);
  const auto* rightMap = ComputedCustomProperties(right);
  Require((leftMap == nullptr) == (rightMap == nullptr));
  if (!leftMap) {
    return;
  }
  const auto leftEntries = leftMap->entries();
  const auto rightEntries = rightMap->entries();
  Require(leftEntries.size() == rightEntries.size());
  for (std::size_t i = 0; i < leftEntries.size(); ++i) {
    Require(leftEntries[i].name == rightEntries[i].name);
    Require(std::ranges::equal(leftEntries[i].value->tokens(), rightEntries[i].value->tokens()));
  }
}

void RequireSameStylesAndRules(SVGDocument& left, SVGDocument& right) {
  Registry& leftRegistry = left.registry();
  Registry& rightRegistry = right.registry();
  const auto entities = [](Registry& registry) {
    std::vector<Entity> result;
    for (const Entity entity : registry.view<donner::components::TreeComponent>()) {
      result.push_back(entity);
    }
    return result;
  };
  const std::vector<Entity> leftEntities = entities(leftRegistry);
  const std::vector<Entity> rightEntities = entities(rightRegistry);
  Require(leftEntities.size() == rightEntities.size());
  const components::StyleSystem styleSystem;
  for (std::size_t i = 0; i < leftEntities.size(); ++i) {
    const auto* leftStyle =
        leftRegistry.try_get<components::ComputedStyleComponent>(leftEntities[i]);
    const auto* rightStyle =
        rightRegistry.try_get<components::ComputedStyleComponent>(rightEntities[i]);
    Require((leftStyle == nullptr) == (rightStyle == nullptr));
    if (leftStyle != nullptr) {
      const PropertyRegistry* leftProperties = leftStyle->properties();
      const PropertyRegistry* rightProperties = rightStyle->properties();
      Require((leftProperties == nullptr) == (rightProperties == nullptr));
      Require(leftProperties == nullptr || leftProperties->exactlyEquals(*rightProperties));
      Require((leftStyle->resourceOpacities() == nullptr) ==
              (rightStyle->resourceOpacities() == nullptr));
      Require(leftStyle->resourceOpacities() == nullptr ||
              *leftStyle->resourceOpacities() == *rightStyle->resourceOpacities());
      RequireSameCustomProperties(*leftStyle, *rightStyle);
      Require(leftStyle->externalFill == rightStyle->externalFill);
      Require(leftStyle->externalStroke == rightStyle->externalStroke);
    }
    const auto leftRules =
        styleSystem.collectMatchedStyleRules(EntityHandle(leftRegistry, leftEntities[i]));
    const auto rightRules =
        styleSystem.collectMatchedStyleRules(EntityHandle(rightRegistry, rightEntities[i]));
    Require(leftRules.size() == rightRules.size());
    for (std::size_t rule = 0; rule < leftRules.size(); ++rule) {
      Require(leftRules[rule].ruleIndex == rightRules[rule].ruleIndex);
      Require(leftRules[rule].selectorEntryIndex == rightRules[rule].selectorEntryIndex);
      Require(leftRules[rule].specificity == rightRules[rule].specificity);
    }
  }
}

void RequireSameLogicalCounters(const components::StyleCascadeCounters& left,
                                const components::StyleCascadeCounters& right) {
  Require(left.elementsCascaded == right.elementsCascaded);
  Require(left.rulesTested == right.rulesTested);
  Require(left.rulesMatched == right.rulesMatched);
  Require(left.declarationsApplied == right.declarationsApplied);
  Require(left.fullClears == right.fullClears);
  Require(left.budgetRejections == right.budgetRejections);
}

const components::StyleCascadeCounters& CountersOf(SVGDocument& document) {
  return document.registry().ctx().get<components::StyleCascadeMetrics>().counters;
}

/// One pass of a document with or without the ancestor filter.
struct FilterPass {
  components::StyleCascadeCounters work;
  std::vector<ParseDiagnostic> warnings;
  bool budgetRejected = false;
  std::uint64_t fullRebuilds = 0;
  std::uint64_t retainedUpdates = 0;
  std::size_t warningAttempts = 0;
  std::size_t retainedBytes = 0;
  std::size_t traversalSteps = 0;
  bool warningLimit = false;
};

/// Run \p pass on \p document with a fresh warning sink and record what it did.
template <typename Pass>
FilterPass RecordPass(SVGDocument& document, const Pass& pass) {
  Registry& registry = document.registry();
  const components::StyleCascadeCounters before =
      registry.ctx().contains<components::StyleCascadeMetrics>()
          ? CountersOf(document)
          : components::StyleCascadeCounters();
  const auto* state = registry.ctx().find<components::RenderTreeState>();
  const components::RenderTreeState::Counters renderBefore =
      state ? state->counters : components::RenderTreeState::Counters();
  ParseWarningSink warnings;
  pass(document, warnings);
  const auto* budget = registry.ctx().find<components::StyleResourceBudget>();
  const components::RenderTreeState::Counters renderAfter =
      registry.ctx().get<components::RenderTreeState>().counters;
  return FilterPass{CountersOf(document) - before,
                    warnings.warnings(),
                    budget && budget->rejected(),
                    renderAfter.fullRebuilds - renderBefore.fullRebuilds,
                    renderAfter.retainedUpdates - renderBefore.retainedUpdates,
                    warnings.warningAttempts(),
                    budget ? budget->complexPropertyBytes() : 0,
                    budget ? budget->selectorTraversal().steps() : 0,
                    warnings.resourceLimitExceeded()};
}

void PrepareFrame(SVGDocument& document, ParseWarningSink& warnings,
                  tasks::TaskScheduler* scheduler = nullptr) {
  Registry& registry = document.registry();
  if (!registry.ctx().contains<components::RenderingContext>()) {
    registry.ctx().emplace<components::RenderingContext>(registry);
  }
  registry.ctx().get<components::RenderingContext>().instantiateRenderTree(false, warnings,
                                                                           scheduler);
}

/// The innermost last element of \p document, which an edit can address.
SVGElement LastLeafElement(SVGDocument& document) {
  SVGElement element = document.svgElement();
  while (std::optional<SVGElement> child = element.lastChild()) {
    element = *child;
  }
  return element;
}

/// Write `opacity` on the last leaf element and prepare the next frame, through the retained
/// update or, without it, a render-tree rebuild that restyles only dirty elements.
void EditAndPrepareFrame(SVGDocument& document, ParseWarningSink& warnings, bool retained,
                         tasks::TaskScheduler* scheduler = nullptr) {
  document.registry().ctx().get<components::RenderTreeState>().retainedUpdatesEnabled = retained;
  LastLeafElement(document).setAttribute("opacity", retained ? "0.5" : "0.25");
  PrepareFrame(document, warnings, scheduler);
}

void FullRestyle(SVGDocument& document) {
  components::StyleSystem::discardComputedStylesForFullRestyle(document.registry());
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  components::StyleSystem().computeAllStyles(document.registry(), warnings);
}

void RestyleLastEntity(SVGDocument& document) {
  Registry& registry = document.registry();
  std::vector<Entity> entities;
  for (const Entity entity : registry.view<donner::components::TreeComponent>()) {
    entities.push_back(entity);
  }
  if (entities.empty()) {
    return;
  }
  const Entity entity = entities.back();
  components::StyleSystem styleSystem;
  styleSystem.invalidateComputed(EntityHandle(registry, entity));
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  styleSystem.computeStylesFor(registry, std::span<const Entity>(&entity, 1), warnings);
}

void RestyleStylesheetProbe(SVGDocument& document) {
  auto probe = document.querySelector("#fuzz-probe");
  Require(probe.has_value());
  probe->setStyle("");
  (void)probe->getComputedStyle();

  const auto use = document.querySelector("#fuzz-use");
  Require(use.has_value());
  const auto* tree = use->entityHandle().try_get<components::ComputedShadowTreeComponent>();
  if (tree && tree->mainBranch && !tree->mainBranch->shadowEntities.empty()) {
    Registry& registry = document.registry();
    const Entity clone = tree->mainBranch->shadowEntities.back();
    components::StyleSystem styles;
    styles.invalidateComputed(EntityHandle(registry, clone));
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    styles.computeStylesFor(registry, std::span<const Entity>(&clone, 1), warnings);
  }
}

void ExerciseStylesheetEdits(SVGDocument& cached, SVGDocument& uncached, std::string_view css) {
  const auto editAndCheck = [&](const auto& edit) {
    for (SVGDocument* document : {&cached, &uncached}) {
      edit(*document);
      RestyleStylesheetProbe(*document);
    }
    RequireSameStylesAndRules(cached, uncached);
  };
  const std::string rewritten = ".cache-probe { opacity: .75; }" + std::string(css);
  editAndCheck([&](SVGDocument& document) {
    document.querySelector("#fuzz-sheet")->cast<SVGStyleElement>().setContents(rewritten);
  });
  for (const std::string_view type : {"text/plain", "text/css"}) {
    editAndCheck([type](SVGDocument& document) {
      document.querySelector("#fuzz-sheet")->cast<SVGStyleElement>().setType(type);
    });
  }
  editAndCheck([](SVGDocument& document) {
    auto root = document.svgElement();
    root.removeChild(*document.querySelector("#fuzz-sheet"));
    auto replacement = SVGStyleElement::Create(document);
    replacement.setContents(".cache-probe { opacity: .5; }");
    root.appendChild(replacement);
  });
}

/// Require the same pass with and without the ancestor filter: every computed style, matched
/// rule, warning, render-tree path and counter but the filter's own, which the unfiltered pass
/// leaves at zero. A pass the unfiltered cascade ends budget-rejected may style further with the
/// filter, which skips walks without charging them.
void RequireSameFilterIndependentPass(SVGDocument& filtered, SVGDocument& unfiltered,
                                      const FilterPass& filteredPass,
                                      const FilterPass& unfilteredPass) {
  const components::StyleCascadeCounters& left = filteredPass.work;
  const components::StyleCascadeCounters& right = unfilteredPass.work;
  Require(right.ancestorFilterRejections == 0 && right.ancestorFilterFalsePositives == 0 &&
          right.ancestorFilterSaturations == 0 && right.ancestorFilterKeyLimits == 0);
  Require(left.ancestorFilterRejections + left.ancestorFilterFalsePositives <=
          left.rulesTested - left.rulesMatched);
  Require(filteredPass.fullRebuilds == unfilteredPass.fullRebuilds);
  Require(filteredPass.retainedUpdates == unfilteredPass.retainedUpdates);
  if (unfilteredPass.budgetRejected) {
    Require(left.rulesMatched >= right.rulesMatched);
    return;
  }
  components::StyleCascadeCounters leftWork = left;
  leftWork.ancestorFilterRejections = 0;
  leftWork.ancestorFilterFalsePositives = 0;
  leftWork.ancestorFilterSaturations = 0;
  leftWork.ancestorFilterKeyLimits = 0;
  Require(leftWork == right);
  Require(filteredPass.warnings == unfilteredPass.warnings);
  Require(filteredPass.budgetRejected == unfilteredPass.budgetRejected);
  RequireSameStylesAndRules(filtered, unfiltered);
}

/// Compare prepared passes of \p svg with and without the ancestor filter.
void FuzzAncestorFilter(const std::string& svg) {
  std::optional<SVGDocument> filtered = Parse(svg);
  std::optional<SVGDocument> unfiltered = Parse(svg);
  Require(filtered.has_value() == unfiltered.has_value());
  if (!filtered) {
    return;
  }
  unfiltered->registry().ctx().emplace<components::UnfilteredCascadeForTesting>();
  const auto compare = [&](const auto& pass) {
    const FilterPass filteredPass = RecordPass(*filtered, pass);
    const FilterPass unfilteredPass = RecordPass(*unfiltered, pass);
    RequireSameFilterIndependentPass(*filtered, *unfiltered, filteredPass, unfilteredPass);
  };
  compare(
      [](SVGDocument& document, ParseWarningSink& warnings) { PrepareFrame(document, warnings); });
  compare([](SVGDocument& document, ParseWarningSink& warnings) {
    components::StyleSystem::discardComputedStylesForFullRestyle(document.registry());
    components::StyleSystem().computeAllStyles(
        document.registry(), warnings, components::StyleSystem::FullRestyle::ComputeMissing);
  });
  compare([](SVGDocument& document, ParseWarningSink&) { RestyleLastEntity(document); });
  compare([](SVGDocument& document, ParseWarningSink& warnings) {
    EditAndPrepareFrame(document, warnings, true);
  });
  compare([](SVGDocument& document, ParseWarningSink& warnings) {
    EditAndPrepareFrame(document, warnings, false);
  });
}

void RequireSameRecordSharing(const Registry& left, const Registry& right) {
  using Style = components::ComputedStyle;
  using Slot = components::ComputedStyleComponent;
  std::unordered_map<const Style*, const Style*> forward;
  std::unordered_map<const Style*, const Style*> reverse;
  for (const auto [entity, slot] : left.view<const Slot>().each()) {
    const auto* corresponding = right.try_get<Slot>(entity);
    Require(corresponding != nullptr);
    const auto* first = slot.style.get();
    const auto* second = corresponding->style.get();
    Require(forward.try_emplace(first, second).first->second == second);
    Require(reverse.try_emplace(second, first).first->second == first);
  }
}

tasks::TaskScheduler& FuzzScheduler(std::uint8_t choice) {
  constexpr std::array<std::size_t, 5> widths = {1, 2, 4, 8, 0};
  static std::array<std::unique_ptr<tasks::TaskScheduler>, widths.size()> schedulers;
  const auto index = choice % widths.size();
  auto& scheduler = schedulers[index];
  if (!scheduler) {
    tasks::TaskSchedulerOptions options{.workerCount = widths[index]};
    if (widths[index] == 0) {
      options.seed = 7123;
      options.maxTasksPerCreator = 2;
    }
    scheduler = std::make_unique<tasks::TaskScheduler>(options);
  }
  return *scheduler;
}

void FuzzScheduledCascade(const std::string& svg, std::uint8_t choice) {
  auto serial = Parse(svg);
  auto scheduled = Parse(svg);
  Require(serial.has_value() == scheduled.has_value());
  if (!serial) {
    return;
  }
  for (auto* document : {&*serial, &*scheduled}) {
    if (choice & 0x80) {
      components::StyleResourceBudget::Limits limits;
      limits.selectorTraversalSteps = 4 + (choice & 0x3f);
      document->registry().ctx().emplace<components::StyleResourceBudget>(limits);
    }
    if (choice & 0x40) {
      document->registry().ctx().emplace<components::UnfilteredCascadeForTesting>();
    }
  }
  auto& hooks = scheduled->registry().ctx().emplace<components::StylePassPhasesForTesting>();
  hooks.minimumElements = 1;
  hooks.grain = 2;
  auto& scheduler = FuzzScheduler(choice);
  const auto compare = [&](const auto& pass) {
    const auto baseline = RecordPass(*serial, [&](SVGDocument& doc, ParseWarningSink& warnings) {
      pass(doc, warnings, nullptr);
    });
    const auto actual = RecordPass(*scheduled, [&](SVGDocument& doc, ParseWarningSink& warnings) {
      pass(doc, warnings, &scheduler);
    });
    Require(baseline.work.sameLogicalWork(actual.work));
    Require(baseline.warnings == actual.warnings);
    Require(baseline.warningAttempts == actual.warningAttempts);
    Require(baseline.warningLimit == actual.warningLimit);
    Require(baseline.budgetRejected == actual.budgetRejected);
    Require(baseline.retainedBytes == actual.retainedBytes);
    Require(baseline.traversalSteps == actual.traversalSteps);
    Require(baseline.fullRebuilds == actual.fullRebuilds);
    Require(baseline.retainedUpdates == actual.retainedUpdates);
    RequireSameStylesAndRules(*serial, *scheduled);
    RequireSameRecordSharing(serial->registry(), scheduled->registry());
  };
  compare(PrepareFrame);
  compare([](SVGDocument& document, ParseWarningSink& warnings, tasks::TaskScheduler* scheduler) {
    components::StyleSystem::discardComputedStylesForFullRestyle(document.registry());
    components::StyleSystem().computeAllStyles(document.registry(), warnings,
                                               components::StyleSystem::FullRestyle::ComputeMissing,
                                               scheduler);
  });
  for (bool retained : {true, false}) {
    compare([retained](SVGDocument& document, ParseWarningSink& warnings,
                       tasks::TaskScheduler* scheduler) {
      EditAndPrepareFrame(document, warnings, retained, scheduler);
    });
  }
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
  // The stylesheet parser drops a rule whose selector does not parse, which would hide a generated
  // selector that is never matched.
  for (const std::string& form : SelectorForms()) {
    for (const std::string& first : SimpleSelectors()) {
      for (const std::string& second : SimpleSelectors()) {
        const std::string selector = GeneratedSelector(form, first, second);
        if (!css::CSS::ParseSelector(selector).has_value()) {
          std::fprintf(stderr, "Generated selector does not parse: %s\n", selector.c_str());
          std::abort();
        }
      }
    }
  }
  return 0;
}

/// The mutations of libFuzzer itself, which it defines.
extern "C" std::size_t LLVMFuzzerMutate(std::uint8_t* data, std::size_t size, std::size_t maxSize);

/// Insert a generated rule at the start of the stylesheet, or leave the input to libFuzzer's own
/// mutations.
extern "C" std::size_t LLVMFuzzerCustomMutator(std::uint8_t* data, std::size_t size,
                                               std::size_t maxSize, unsigned int seed) {
  std::mt19937 random(seed);
  const auto pick = [&random](const auto& choices) -> const auto& {
    return choices[random() % choices.size()];
  };
  if (random() % 2 == 0) {
    std::string rule =
        GeneratedSelector(pick(SelectorForms()), pick(SimpleSelectors()), pick(SimpleSelectors()));
    rule += pick(kRuleDeclarations);
    const std::span<const std::uint8_t> input(data, size);
    if (size + rule.size() <= maxSize &&
        std::ranges::count(input, std::uint8_t{'{'}) < kMaximumGeneratedRules) {
      std::memmove(data + rule.size(), data, size);
      std::memcpy(data, rule.data(), rule.size());
      return size + rule.size();
    }
  }
  return LLVMFuzzerMutate(data, size, maxSize);
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string_view input(reinterpret_cast<const char*>(data), size);  // NOLINT
  const std::size_t split = input.find('\0');
  const std::string_view css = input.substr(0, std::min<std::size_t>(split, 4096));
  const std::string_view tree =
      split == std::string_view::npos ? std::string_view() : input.substr(split + 1);
  const std::string svg = MakeDocument(css, tree);

  std::optional<SVGDocument> cached = Cascade(svg, false, false);
  std::optional<SVGDocument> uncached = Cascade(svg, false, true);
  std::optional<SVGDocument> unindexed = Cascade(svg, true, true);
  Require(cached.has_value() == uncached.has_value());
  Require(cached.has_value() == unindexed.has_value());
  if (!cached) {
    return 0;
  }

  Registry& cachedRegistry = cached->registry();
  Registry& uncachedRegistry = uncached->registry();
  Registry& unindexedRegistry = unindexed->registry();
  const auto& cachedCounters = cachedRegistry.ctx().get<components::StyleCascadeMetrics>().counters;
  const auto& uncachedCounters =
      uncachedRegistry.ctx().get<components::StyleCascadeMetrics>().counters;
  const auto& unindexedCounters =
      unindexedRegistry.ctx().get<components::StyleCascadeMetrics>().counters;
  Require(cachedCounters.elementsCascaded == uncachedCounters.elementsCascaded);
  Require(cachedCounters.rulesTested == uncachedCounters.rulesTested);
  Require(cachedCounters.rulesMatched == uncachedCounters.rulesMatched);
  Require(cachedCounters.declarationsApplied == uncachedCounters.declarationsApplied);
  Require(cachedCounters.fullClears == uncachedCounters.fullClears);
  Require(cachedCounters.budgetRejections == uncachedCounters.budgetRejections);
  Require(uncachedCounters.matchedPropertiesCacheHits == 0);
  Require(uncachedCounters.declarationParsesSkipped == 0);
  Require(uncachedCounters.rulesTested <= unindexedCounters.rulesTested);
  // Compare the two first frames before either registry advances to the next pass.
  if (unindexedCounters.budgetRejections > 0) {
    Require(uncachedCounters.rulesMatched >= unindexedCounters.rulesMatched);
  } else {
    Require(uncachedCounters.rulesMatched == unindexedCounters.rulesMatched);
    Require(uncachedCounters.declarationsApplied == unindexedCounters.declarationsApplied);
    RequireSameStylesAndRules(*uncached, *unindexed);
  }
  RequireSameStylesAndRules(*cached, *uncached);
  const components::StyleCascadeCounters cachedBeforeFull = cachedCounters;
  const components::StyleCascadeCounters uncachedBeforeFull = uncachedCounters;
  FullRestyle(*cached);
  FullRestyle(*uncached);
  RequireSameStylesAndRules(*cached, *uncached);
  RequireSameLogicalCounters(
      cachedRegistry.ctx().get<components::StyleCascadeMetrics>().counters - cachedBeforeFull,
      uncachedRegistry.ctx().get<components::StyleCascadeMetrics>().counters - uncachedBeforeFull);

  const components::StyleCascadeCounters cachedBeforePartial =
      cachedRegistry.ctx().get<components::StyleCascadeMetrics>().counters;
  const components::StyleCascadeCounters uncachedBeforePartial =
      uncachedRegistry.ctx().get<components::StyleCascadeMetrics>().counters;
  RestyleLastEntity(*cached);
  RestyleLastEntity(*uncached);
  RequireSameStylesAndRules(*cached, *uncached);
  RequireSameLogicalCounters(
      cachedRegistry.ctx().get<components::StyleCascadeMetrics>().counters - cachedBeforePartial,
      uncachedRegistry.ctx().get<components::StyleCascadeMetrics>().counters -
          uncachedBeforePartial);

  ExerciseStylesheetEdits(*cached, *uncached, css);
  FuzzAncestorFilter(svg);
  FuzzScheduledCascade(svg, tree.empty() ? 0 : static_cast<std::uint8_t>(tree.front()));
  return 0;
}

}  // namespace donner::svg
