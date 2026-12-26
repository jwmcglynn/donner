#include "donner/editor/SessionShapeTimeline.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <format>
#include <map>
#include <numbers>
#include <set>
#include <unordered_map>
#include <vector>

#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLWriter.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/css/parser/StylesheetParser.h"
#include "donner/editor/PresentationPose.h"
#include "donner/editor/ShapeClipboardCommands.h"
#include "donner/svg/parser/TransformParser.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {
namespace {
using Node = xml::XMLNode;
using Time = std::chrono::milliseconds;
using Attributes = std::map<std::string, std::string>;

constexpr std::string_view kAnimated[] = {"transform",
                                          "display",
                                          "font-weight",
                                          "d",
                                          "points",
                                          "x",
                                          "y",
                                          "x1",
                                          "y1",
                                          "x2",
                                          "y2",
                                          "cx",
                                          "cy",
                                          "r",
                                          "rx",
                                          "ry",
                                          "width",
                                          "height",
                                          "fill",
                                          "stroke",
                                          "stroke-width",
                                          "opacity",
                                          "fill-opacity",
                                          "transform-origin",
                                          "stroke-opacity",
                                          "stroke-dashoffset",
                                          "offset",
                                          "stop-color",
                                          "stop-opacity",
                                          "font-size"};

bool Animated(std::string_view name) {
  return std::ranges::find(kAnimated, name) != std::end(kAnimated);
}

struct InlineDeclaration {
  std::string name;
  std::string spelling;
};

// Promote editable inline declarations so their values can be sampled independently.
void ExtractStyle(Node node, Attributes& values, std::vector<InlineDeclaration>& inlineDeclarations,
                  std::set<std::string>& importantProperties,
                  const std::set<std::string>& protectedProperties, bool protectStyle) {
  const auto style = node.getAttribute("style");
  if (!style) {
    return;
  }
  std::vector<std::string_view> spellings;
  const auto declarations =
      css::parser::DeclarationListParser::ParseOnlyDeclarations(*style, nullptr, &spellings);
  if (protectStyle) {
    return;
  }
  std::string retained;
  for (std::size_t i = 0; i < declarations.size(); ++i) {
    const std::string key = declarations[i].name.str();
    const auto spelling = spellings[i];
    inlineDeclarations.push_back({key, std::string(spelling)});
    if (declarations[i].important) {
      importantProperties.insert(key);
    }
    if (Animated(key) && !protectedProperties.contains(key)) {
      auto value = spelling.substr(spelling.find(':') + 1);
      if (declarations[i].important) {
        value = value.substr(0, value.rfind('!'));
      }
      values[key] = value;
    } else {
      retained += spelling;
      retained += ";";
    }
  }
  node.removeAttribute("style");
  if (!retained.empty()) {
    node.setAttribute("style", retained);
  }
}

struct AttributeSample {
  Time time;
  std::string value;
};

using ElementHistory = std::map<std::string, std::vector<AttributeSample>>;

struct Revision {
  xml::XMLDocument document;
  Node root;
  std::vector<Node> elements;
  std::vector<Attributes> values;
  std::string structure;
  Time time;
  std::vector<std::optional<RcString>> inlineStyles;
  std::vector<std::vector<InlineDeclaration>> inlineDeclarations;
  std::vector<std::set<std::string>> inlineImportantProperties;
  std::vector<Attributes> authoredSelectorValues;
  std::vector<ElementHistory> history;
  bool treePositionSensitive = false;
  std::set<std::string> selectorAttributeNames;
  bool selectorMatchesAnyAttribute = false;
  std::set<std::string> stylesheetProperties;
  std::set<std::string> importantStylesheetProperties;
  // Link shape tracks from outside the captured DOM when an extra child could change a selector.
  std::vector<Node> linkedTracks;
  std::string targetPrefix;

  bool needsMergePlan(const Revision& other, bool alreadyMerged) const {
    return alreadyMerged || !sameStructure(other);
  }

  bool sameStructure(const Revision& other) const {
    return structure == other.structure && elements.size() == other.elements.size();
  }
};

void AccumulateRuleDependencies(const css::SelectorRule& rule, Revision& revision) {
  revision.treePositionSensitive |= rule.selector.dependsOnTreePosition();
  std::vector<RcString> names;
  rule.selector.collectAttributeSelectorNames(names, revision.selectorMatchesAnyAttribute);
  for (const RcString& name : names) {
    revision.selectorAttributeNames.insert(name.str());
  }
  for (const auto& declaration : rule.declarations) {
    revision.stylesheetProperties.insert(declaration.name.str());
    if (declaration.important) {
      revision.importantStylesheetProperties.insert(declaration.name.str());
    }
  }
}

void AnalyzeStylesheetDependencies(Node node, Revision& revision) {
  if (node.tagName().name == "style") {
    std::string text;
    for (auto child = node.firstChild(); child; child = child->nextSibling()) {
      if (child->type() == Node::Type::Data || child->type() == Node::Type::CData) {
        text += child->value().value_or(RcString()).str();
      }
    }
    if (!text.empty()) {
      ParseWarningSink warnings = ParseWarningSink::Disabled();
      const auto sheet = css::parser::StylesheetParser::Parse(
          text, warnings, {.supportsDeclaration = &svg::PropertyRegistry::supportsDeclaration});
      for (const auto& rule : sheet.rulesInAnyMedia()) {
        AccumulateRuleDependencies(rule, revision);
      }
    }
  }
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == Node::Type::Element) {
      AnalyzeStylesheetDependencies(*child, revision);
    }
  }
}

Attributes SelectorObservableValues(Node node, const Revision& revision) {
  Attributes selectorValues;
  for (const std::string& name : revision.selectorAttributeNames) {
    if (const auto value = node.getAttribute(std::string_view(name))) {
      selectorValues.emplace(name, value->str());
    }
  }
  if (revision.selectorMatchesAnyAttribute) {
    for (const auto& name : node.attributes()) {
      if (const auto value = node.getAttribute(name)) {
        selectorValues[std::string(name.name)] = value->str();
      }
    }
  }
  return selectorValues;
}

Attributes ExtractAnimatedValues(Node node, Revision& revision) {
  Attributes values;
  for (auto name : kAnimated) {
    if (!revision.selectorMatchesAnyAttribute &&
        !revision.selectorAttributeNames.contains(std::string(name))) {
      if (auto value = node.getAttribute(name)) {
        values.emplace(name, value->str());
      }
    }
  }
  ExtractStyle(
      node, values, revision.inlineDeclarations.back(), revision.inlineImportantProperties.back(),
      revision.selectorAttributeNames,
      revision.selectorMatchesAnyAttribute || revision.selectorAttributeNames.contains("style"));
  return values;
}

void Extract(Node node, Revision& revision) {
  revision.elements.push_back(node);
  revision.inlineStyles.push_back(node.getAttribute("style"));
  revision.inlineDeclarations.emplace_back();
  revision.inlineImportantProperties.emplace_back();
  revision.authoredSelectorValues.push_back(SelectorObservableValues(node, revision));
  Attributes values = ExtractAnimatedValues(node, revision);
  // Attribute presence is structural: an absent value may come from CSS or an ancestor.
  // Preserve that distinction when matching elements across revisions.
  for (const auto& [name, value] : values) {
    node.setAttribute(std::string_view(name), "");
  }
  revision.values.push_back(std::move(values));
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == Node::Type::Element) {
      Extract(*child, revision);
    }
  }
}

std::optional<Revision> Parse(const SessionArtworkRevision& sample) {
  auto parsed = xml::XMLParser::Parse(sample.source);
  if (parsed.hasError()) {
    return std::nullopt;
  }
  auto doc = std::move(parsed).result();
  for (auto node = doc.root().firstChild(); node; node = node->nextSibling()) {
    if (node->type() != Node::Type::Element) {
      continue;
    }
    Revision result{doc, *node, {}, {}, {}, sample.time};
    AnalyzeStylesheetDependencies(*node, result);
    Extract(*node, result);
    auto written = xml::WriteXmlNode(*node);
    if (!written.has_value()) {
      return std::nullopt;
    }
    result.structure = std::move(written).value();
    return result;
  }
  return std::nullopt;
}

using Track = std::vector<std::string>;

void Animate(Revision& scene, Node node, std::string_view key, const Track& track,
             const std::string& times, Time duration, std::string_view transformType = {},
             bool additive = false) {
  std::string values;
  for (const auto& value : track) {
    if (!values.empty()) {
      values += ';';
    }
    values += value;
  }
  Node animation = Node::CreateElementNode(scene.document,
                                           transformType.empty() ? "animate" : "animateTransform");
  animation.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  animation.setAttribute("attributeName", key);
  animation.setAttribute("calcMode", "discrete");
  animation.setAttribute("dur", std::format("{}ms", duration.count()));
  animation.setAttribute("repeatCount", "indefinite");
  animation.setAttribute("values", values);
  animation.setAttribute("keyTimes", times);
  if (!transformType.empty()) {
    animation.setAttribute("type", transformType);
  }
  if (additive) {
    animation.setAttribute("additive", "sum");
  }
  if (!scene.targetPrefix.empty()) {
    const auto id = node.getAttribute("id");
    assert(id && !id->empty());
    animation.setAttribute("href", std::format("#{}{}", scene.targetPrefix, id->str()));
    scene.linkedTracks.push_back(animation);
  } else {
    node.appendChild(animation);
  }
}

void AnimatePose(Revision& scene, Node node, const Track& values, const std::string& times,
                 Time duration) {
  std::array<Track, 4> parts;
  std::optional<Transform2d> initial;
  bool changed = false;
  for (const auto& value : values) {
    auto parsed = svg::parser::TransformParser::Parse(value);
    if (parsed.hasError()) {
      return;
    }
    if (!initial) {
      initial = parsed.result();
    }
    changed |= !SamePresentationTransform(*initial, parsed.result());
    const auto& m = parsed.result().data;
    // Two rotations around a signed diagonal scale also represent skew and reflections.
    const double p = std::atan2(m[1] - m[2], m[0] + m[3]);
    const double q = std::atan2(m[1] + m[2], m[0] - m[3]);
    const double u = std::hypot(m[0] + m[3], m[1] - m[2]);
    const double v = std::hypot(m[0] - m[3], m[1] + m[2]);
    parts[0].push_back(std::format("{} {}", m[4], m[5]));
    parts[1].push_back(std::format("{}", (p + q) * 90 / std::numbers::pi));
    parts[2].push_back(std::format("{} {}", (u + v) / 2, (u - v) / 2));
    parts[3].push_back(std::format("{}", (p - q) * 90 / std::numbers::pi));
  }
  if (!changed) {
    return;
  }
  constexpr std::array<std::string_view, 4> types{"translate", "rotate", "scale", "rotate"};
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0 && std::ranges::all_of(parts[i], [i](const std::string& value) {
          return value == (i == 2 ? "1 1" : "0");
        })) {
      continue;
    }
    Animate(scene, node, "transform", parts[i], times, duration, types[i], i != 0);
  }
}

void RecordAttribute(ElementHistory& history, const std::string& name, const std::string& value,
                     Time time) {
  auto& samples = history[name];
  if (samples.empty() || samples.back().value != value) {
    samples.push_back({time, value});
  }
}

void RecordPresent(ElementHistory& history, const Attributes& attrs, Time time) {
  for (const auto& [name, value] : attrs) {
    RecordAttribute(history, name, value, time);
  }
  if (history.contains("display") && !attrs.contains("display")) {
    RecordAttribute(history, "display", "inline", time);
  }
}

void RecordHidden(ElementHistory& history, Time start, Time time) {
  if (!history.contains("display") && time != start) {
    RecordAttribute(history, "display", "inline", start);
  }
  RecordAttribute(history, "display", "none", time);
}

void RestoreConstantInlineStyle(const Revision& scene, std::size_t index, Node node) {
  if (!scene.inlineStyles[index]) {
    return;
  }
  std::string retained;
  bool inlineDeclarationAnimated = false;
  for (const auto& declaration : scene.inlineDeclarations[index]) {
    const auto history = scene.history[index].find(declaration.name);
    if (history == scene.history[index].end() || history->second.size() == 1) {
      retained += declaration.spelling;
      retained += ';';
    } else {
      inlineDeclarationAnimated = true;
    }
  }
  if (!inlineDeclarationAnimated) {
    node.setAttribute("style", *scene.inlineStyles[index]);
  } else if (!retained.empty()) {
    node.setAttribute("style", retained);
  }
}

void AnimateElement(Revision& scene, std::size_t index, Time first, Time duration) {
  Node node = scene.elements[index];
  for (auto& [name, samples] : scene.history[index]) {
    node.setAttribute(std::string_view(name), samples.front().value);
    if (samples.size() == 1) {
      continue;
    }
    Track values;
    std::string times;
    for (auto& sample : samples) {
      times +=
          values.empty()
              ? "0"
              : std::format(";{:.12f}", double((sample.time - first).count()) / duration.count());
      values.push_back(std::move(sample.value));
    }
    if (name == "transform") {
      AnimatePose(scene, node, values, times, duration);
    } else {
      Animate(scene, node, name, values, times, duration);
    }
  }
  RestoreConstantInlineStyle(scene, index, node);
}
void CameraAttribute(Revision& scene, Node node, std::string_view name,
                     std::span<const SessionCameraSample> cameras, Time first, Time duration,
                     auto evaluate) {
  Track track;
  std::string times;
  for (const auto& camera : cameras) {
    const std::string value = evaluate(camera);
    if (!track.empty() && value == track.back()) {
      continue;
    }
    times += track.empty() ? "0"
                           : std::format(";{:.12f}",
                                         double((camera.time - first).count()) / duration.count());
    track.push_back(value);
  }
  node.setAttribute(name, track.front());
  if (track.size() > 1) {
    Animate(scene, node, name, track, times, duration);
  }
}

std::string PlaceScene(Revision& scene, std::size_t start, std::size_t count,
                       std::span<const SessionCameraSample> cameras, const Box2d& bounds,
                       Time first, Time duration) {
  auto camera = Node::CreateElementNode(scene.document, "svg");
  camera.setAttribute("overflow", "hidden");
  auto artwork =
      InlineRecordingArtwork(scene.document, std::format("artwork{}", start), scene.root);
  auto placement = *artwork.firstChild();
  if (scene.treePositionSensitive) {
    // Camera tracks must not become children of the original SVG either. The viewport wrapper
    // sizes the inner SVG in exactly the same way without changing its selector-visible children.
    auto viewport = Node::CreateElementNode(scene.document, "svg");
    placement.setAttribute("x", "0");
    placement.setAttribute("y", "0");
    placement.setAttribute("width", "100%");
    placement.setAttribute("height", "100%");
    // Keep the wrapper outside the recording CSS scope.
    viewport.appendChild(artwork);
    artwork = viewport;
    placement = viewport;
  }
  placement.setAttribute("preserveAspectRatio", "none");
  auto setup = [&](Node target, std::string_view name, auto evaluate) {
    CameraAttribute(scene, target, name, cameras, first, duration, evaluate);
  };
  setup(camera, "display", [&](const auto& c) {
    return c.revision && *c.revision >= start && *c.revision < start + count ? "inline" : "none";
  });
  setup(camera, "x",
        [&](const auto& c) { return std::format("{}", c.crop.topLeft.x - bounds.topLeft.x); });
  setup(camera, "y",
        [&](const auto& c) { return std::format("{}", c.crop.topLeft.y - bounds.topLeft.y); });
  setup(camera, "width", [](const auto& c) { return std::format("{}", c.crop.width()); });
  setup(camera, "height", [](const auto& c) { return std::format("{}", c.crop.height()); });
  setup(placement, "x",
        [](const auto& c) { return std::format("{}", c.art.topLeft.x - c.crop.topLeft.x); });
  setup(placement, "y",
        [](const auto& c) { return std::format("{}", c.art.topLeft.y - c.crop.topLeft.y); });
  setup(placement, "width", [](const auto& c) { return std::format("{}", c.art.width()); });
  setup(placement, "height", [](const auto& c) { return std::format("{}", c.art.height()); });
  if (cameras.front().checkerboard) {
    auto background = Node::CreateElementNode(scene.document, "rect");
    background.setAttribute("width", "100%");
    background.setAttribute("height", "100%");
    background.setAttribute("fill", "url(#session-checkerboard)");
    camera.appendChild(background);
  }
  camera.appendChild(artwork);
  for (auto track : scene.linkedTracks) {
    camera.appendChild(track);
  }
  auto written = xml::WriteXmlNode(camera);
  return written.has_value() ? std::move(written).value() : std::string();
}
// Reconcile drawable insertions and removals before making animation tracks. Resource
// definitions must still agree: hiding a gradient, for example, does not disable its use.
struct MergePlan {
  struct Addition {
    Node parent, original;
    std::optional<Node> before;
  };
  std::vector<std::pair<Node, Node>> matched;
  std::vector<Addition> added;
  std::vector<Node> hidden;
};

bool Drawable(const Node& node) {
  constexpr std::string_view tags[]{"g",        "path",    "rect", "circle", "ellipse", "line",
                                    "polyline", "polygon", "text", "image",  "use"};
  return std::ranges::find(tags, std::string_view(node.tagName().name)) != std::end(tags);
}

std::vector<Node> Children(const Node& node) {
  std::vector<Node> out;
  for (auto c = node.firstChild(); c; c = c->nextSibling()) {
    if (c->type() == Node::Type::Element) {
      out.push_back(*c);
    }
  }
  return out;
}

std::string LiteralChildren(const Node& node) {
  std::string value;
  for (auto c = node.firstChild(); c; c = c->nextSibling()) {
    if (c->type() == Node::Type::Element) {
      continue;
    }
    auto written = xml::WriteXmlNode(*c);
    if (!written.has_value()) {
      continue;
    }
    const std::string& content = written.value();
    if (node.tagName().name == "text" ||
        content.find_first_not_of(" \r\n\t") != std::string::npos) {
      value += std::format("{}:{}", value.size(), content);
    }
  }
  return value;
}

bool SameNode(const Node& a, const Node& b) {
  if (a.tagName() != b.tagName() || a.attributes().size() != b.attributes().size()) {
    return false;
  }
  for (const auto& name : a.attributes()) {
    if (a.getAttribute(name) != b.getAttribute(name)) {
      return false;
    }
  }
  return LiteralChildren(a) == LiteralChildren(b);
}

bool MatchBranch(Node base, Node current, MergePlan& plan) {
  if (!SameNode(base, current)) {
    return false;
  }
  plan.matched.emplace_back(base, current);
  const auto old = Children(base);
  auto next = old.begin();
  for (const Node& child : Children(current)) {
    auto found = std::find_if(next, old.end(), [&](const Node& n) { return SameNode(n, child); });
    if (found == old.end()) {
      if (!Drawable(child)) {
        return false;
      }
      plan.added.push_back(
          {base, child, next == old.end() ? std::nullopt : std::optional<Node>(*next)});
      continue;
    }
    for (; next != found; ++next) {
      plan.hidden.push_back(*next);
    }
    if (!MatchBranch(*next++, child, plan)) {
      return false;
    }
  }
  plan.hidden.insert(plan.hidden.end(), next, old.end());
  return true;
}

using IndexMap = std::unordered_map<Entity, std::size_t>;
IndexMap Indices(const Revision& scene) {
  IndexMap result;
  for (std::size_t i = 0; i < scene.elements.size(); ++i) {
    result.emplace(scene.elements[i].entityHandle().entity(), i);
  }
  return result;
}

void AddBranch(Revision& scene, const Revision& current, Node dest, Node src,
               const IndexMap& lookup, bool top) {
  const auto index = lookup.at(src.entityHandle().entity());
  scene.elements.push_back(dest);
  scene.inlineStyles.push_back(current.inlineStyles[index]);
  scene.inlineDeclarations.push_back(current.inlineDeclarations[index]);
  scene.inlineImportantProperties.push_back(current.inlineImportantProperties[index]);
  scene.authoredSelectorValues.push_back(current.authoredSelectorValues[index]);
  auto& history = scene.history.emplace_back();
  if (top) {
    RecordHidden(history, scene.time, scene.time);
  }
  RecordPresent(history, current.values[index], current.time);
  auto children = Children(dest);
  std::size_t n = 0;
  for (const auto& child : Children(src)) {
    AddBranch(scene, current, children[n++], child, lookup, false);
  }
}

bool AdditionsHaveUniqueIds(const Revision& scene, const MergePlan& plan) {
  std::set<std::string> ids;
  for (const auto& n : scene.elements) {
    if (auto id = n.getAttribute("id")) {
      ids.insert(id->str());
    }
  }
  for (const auto& addition : plan.added) {
    std::vector<Node> pending{addition.original};
    while (!pending.empty()) {
      auto n = pending.back();
      pending.pop_back();
      if (auto id = n.getAttribute("id"); id && !ids.insert(id->str()).second) {
        return false;
      }
      auto children = Children(n);
      pending.insert(pending.end(), children.begin(), children.end());
    }
  }
  return true;
}

bool PropertyHasImportantStylesheetConflict(const Revision& scene, const Revision& current,
                                            std::string_view name);

bool StructuralEditCanShareScene(const Revision& scene, const Revision& current,
                                 const MergePlan& plan) {
  if (plan.added.empty() && plan.hidden.empty()) {
    return true;
  }
  return !scene.treePositionSensitive && !current.treePositionSensitive &&
         !PropertyHasImportantStylesheetConflict(scene, current, "display");
}

bool MergePlanRequiresSeparateScene(const Revision& scene, const Revision& current,
                                    const MergePlan& plan, const IndexMap& old,
                                    const IndexMap& incoming);

bool MergeRevision(Revision& scene, Revision& current) {
  MergePlan plan;
  if (!MatchBranch(scene.root, current.root, plan) || !std::ranges::all_of(plan.hidden, Drawable)) {
    return false;
  }
  const auto old = Indices(scene), incoming = Indices(current);
  if (!AdditionsHaveUniqueIds(scene, plan)) {
    return false;
  }
  if (!StructuralEditCanShareScene(scene, current, plan)) {
    return false;
  }
  if (MergePlanRequiresSeparateScene(scene, current, plan, old, incoming)) {
    return false;
  }
  for (const auto& [a, b] : plan.matched) {
    RecordPresent(scene.history[old.at(a.entityHandle().entity())],
                  current.values[incoming.at(b.entityHandle().entity())], current.time);
  }
  for (const auto& absent : plan.hidden) {
    RecordHidden(scene.history[old.at(absent.entityHandle().entity())], scene.time, current.time);
  }
  for (const auto& addition : plan.added) {
    Node copy = CloneRecordingElement(scene.document, addition.original);
    auto parent = addition.parent;
    parent.insertBefore(copy, addition.before);
    AddBranch(scene, current, copy, addition.original, incoming, true);
  }
  return true;
}

// A linked SMIL track can address an existing authored ID without changing selector matching.
// For an anonymous or duplicate-ID target, preserve the two scenes instead of inventing an ID.
bool CanLinkChangedTracks(const Revision& scene, const Revision& current) {
  std::set<std::string> ids;
  std::set<std::string> duplicates;
  for (const auto& node : scene.elements) {
    if (auto id = node.getAttribute("id"); id && !ids.insert(id->str()).second) {
      duplicates.insert(id->str());
    }
  }
  for (std::size_t i = 0; i < current.values.size(); ++i) {
    for (const auto& [name, value] : current.values[i]) {
      const auto found = scene.history[i].find(name);
      if (found == scene.history[i].end() || found->second.back().value != value) {
        const auto id = scene.elements[i].getAttribute("id");
        if (!id || id->empty() || duplicates.contains(id->str())) {
          return false;
        }
      }
    }
  }
  return true;
}

bool NeedsSeparateSelectorScene(const Revision& scene, const Revision& current) {
  return scene.treePositionSensitive &&
         (!scene.sameStructure(current) || !CanLinkChangedTracks(scene, current));
}

bool PropertyHasImportantStylesheetConflict(const Revision& scene, const Revision& current,
                                            std::string_view name) {
  const auto conflicts = [&](const std::set<std::string>& properties) {
    return properties.contains("all") || properties.contains(std::string(name)) ||
           ((name == "font-size" || name == "font-weight") && properties.contains("font"));
  };
  return conflicts(scene.importantStylesheetProperties) ||
         conflicts(current.importantStylesheetProperties);
}

bool PropertyHasStylesheetConflict(const Revision& scene, const Revision& current,
                                   std::string_view name) {
  const auto conflicts = [&](const std::set<std::string>& properties) {
    return properties.contains("all") || properties.contains(std::string(name)) ||
           ((name == "font-size" || name == "font-weight") && properties.contains("font"));
  };
  return conflicts(scene.stylesheetProperties) || conflicts(current.stylesheetProperties);
}

bool ChangedPropertyRequiresSeparateScene(const Revision& scene, const Revision& current,
                                          std::size_t sceneIndex, std::size_t currentIndex,
                                          std::string_view name, std::string_view value) {
  const std::string key(name);
  const auto prior = scene.history[sceneIndex].find(key);
  if (prior == scene.history[sceneIndex].end()) {
    return false;
  }
  const bool priorityChanged = scene.inlineImportantProperties[sceneIndex].contains(key) !=
                               current.inlineImportantProperties[currentIndex].contains(key);
  if (priorityChanged && PropertyHasImportantStylesheetConflict(scene, current, name)) {
    return true;
  }
  if (prior->second.back().value == value) {
    return false;
  }
  if (PropertyHasStylesheetConflict(scene, current, name)) {
    return true;
  }
  if (name == "transform" &&
      (svg::parser::TransformParser::Parse(prior->second.back().value).hasError() ||
       svg::parser::TransformParser::Parse(value).hasError())) {
    return true;
  }
  return (scene.inlineImportantProperties[sceneIndex].contains(key) ||
          current.inlineImportantProperties[currentIndex].contains(key)) &&
         PropertyHasImportantStylesheetConflict(scene, current, name);
}

bool MergePlanRequiresSeparateScene(const Revision& scene, const Revision& current,
                                    const MergePlan& plan, const IndexMap& old,
                                    const IndexMap& incoming) {
  for (const auto& [a, b] : plan.matched) {
    const std::size_t oldIndex = old.at(a.entityHandle().entity());
    const std::size_t currentIndex = incoming.at(b.entityHandle().entity());
    if (scene.authoredSelectorValues[oldIndex] != current.authoredSelectorValues[currentIndex]) {
      return true;
    }
    for (const auto& [name, value] : current.values[currentIndex]) {
      if (ChangedPropertyRequiresSeparateScene(scene, current, oldIndex, currentIndex, name,
                                               value)) {
        return true;
      }
    }
  }
  return false;
}

bool ChangedValuesRequireSeparateScene(const Revision& scene, const Revision& current) {
  if (!scene.sameStructure(current)) {
    return false;
  }
  if (scene.authoredSelectorValues != current.authoredSelectorValues) {
    return true;
  }
  for (std::size_t i = 0; i < current.values.size(); ++i) {
    for (const auto& [name, value] : current.values[i]) {
      if (ChangedPropertyRequiresSeparateScene(scene, current, i, i, name, value)) {
        return true;
      }
    }
  }
  return false;
}

bool NeedsSeparateScene(const Revision& scene, const Revision& current) {
  return NeedsSeparateSelectorScene(scene, current) ||
         ChangedValuesRequireSeparateScene(scene, current);
}

void WriteShapeTracks(Revision& scene, std::size_t start, Time first, Time duration) {
  if (scene.treePositionSensitive) {
    scene.targetPrefix = std::format("artwork{}-", start);
  }
  for (std::size_t i = 0; i < scene.elements.size(); ++i) {
    AnimateElement(scene, i, first, duration);
  }
  scene.targetPrefix.clear();
}

}  // namespace

std::string AnimateSessionShapes(std::span<const SessionArtworkRevision> revisions,
                                 std::span<const SessionCameraSample> cameras, const Box2d& bounds,
                                 Time first, Time duration) {
  std::string out;
  bool merged = false;
  std::size_t count = 0;
  std::optional<Revision> scene;
  std::size_t start = 0;
  const auto flush = [&] {
    if (!scene) {
      return;
    }
    WriteShapeTracks(*scene, start, first, duration);
    out += PlaceScene(*scene, start, count, cameras, bounds, first, duration);
    start += count;
    count = 0;
    scene.reset();
    merged = false;
  };
  for (const auto& revision : revisions) {
    auto current = Parse(revision);
    if (!current) {
      return {};
    }
    if (scene && NeedsSeparateScene(*scene, *current)) {
      flush();
    }
    if (scene && scene->needsMergePlan(*current, merged)) {
      if (MergeRevision(*scene, *current)) {
        ++count;
        merged = true;
        continue;
      }
      flush();
    }
    auto values = std::move(current->values);
    const Time time = current->time;
    if (!scene) {
      scene = std::move(current);
      scene->history.resize(scene->elements.size());
    }
    for (std::size_t i = 0; i < values.size(); ++i) {
      RecordPresent(scene->history[i], values[i], time);
    }
    ++count;
  }
  flush();
  return out;
}
std::string AnimateSessionPointers(std::span<const SessionCameraSample> cameras,
                                   const Box2d& bounds, Time first, Time duration) {
  std::set<std::string> icons;
  for (const auto& camera : cameras) {
    if (camera.cursor) {
      icons.insert(camera.cursor->asset);
    }
  }
  if (icons.empty()) {
    return {};
  }
  xml::XMLDocument doc;
  auto root = Node::CreateElementNode(doc, "svg");
  Revision scene{doc, root, {}, {}, {}, first, {}};
  auto setup = [&](Node node, std::string_view name, auto evaluate) {
    CameraAttribute(scene, node, name, cameras, first, duration, evaluate);
  };
  root.setAttribute("overflow", "hidden");
  setup(root, "x",
        [&](const auto& c) { return std::format("{}", c.crop.topLeft.x - bounds.topLeft.x); });
  setup(root, "y",
        [&](const auto& c) { return std::format("{}", c.crop.topLeft.y - bounds.topLeft.y); });
  setup(root, "width", [](const auto& c) { return std::format("{}", c.crop.width()); });
  setup(root, "height", [](const auto& c) { return std::format("{}", c.crop.height()); });
  for (const auto& icon : icons) {
    auto use = Node::CreateElementNode(doc, "use");
    use.setAttribute("href", "#" + icon);
    use.setAttribute("transform", "scale(32)");
    setup(use, "visibility", [&](const auto& c) {
      return c.cursor && c.cursor->asset == icon ? "visible" : "hidden";
    });
    setup(use, "x", [](const auto& c) {
      return std::format("{}", c.cursor ? (c.cursor->origin.x - c.crop.topLeft.x) / 32 : 0);
    });
    setup(use, "y", [](const auto& c) {
      return std::format("{}", c.cursor ? (c.cursor->origin.y - c.crop.topLeft.y) / 32 : 0);
    });
    root.appendChild(use);
  }
  auto written = xml::WriteXmlNode(root);
  return written.has_value() ? std::move(written).value() : std::string();
}

}  // namespace donner::editor
