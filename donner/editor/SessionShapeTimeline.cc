#include "donner/editor/SessionShapeTimeline.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <numbers>
#include <set>
#include <unordered_map>
#include <vector>

#include "donner/base/xml/XMLParser.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/editor/PresentationPose.h"
#include "donner/editor/ShapeClipboardCommands.h"
#include "donner/svg/parser/TransformParser.h"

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

// Promote editable inline declarations so their values can be sampled independently.
void ExtractStyle(Node node, Attributes& values) {
  const auto style = node.getAttribute("style");
  if (!style) {
    return;
  }
  std::vector<std::string_view> spellings;
  const auto declarations =
      css::parser::DeclarationListParser::ParseOnlyDeclarations(*style, nullptr, &spellings);
  std::string retained;
  for (std::size_t i = 0; i < declarations.size(); ++i) {
    const std::string key = declarations[i].name.str();
    const auto spelling = spellings[i];
    if (Animated(key)) {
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

struct Key {
  std::vector<Attributes> values;
  Time time;
};

struct Revision {
  xml::XMLDocument document;
  Node root;
  std::vector<Node> elements;
  std::vector<Attributes> values;
  std::string structure;
  Time time;
  std::vector<std::optional<RcString>> inlineStyles;
};

void Extract(Node node, Revision& revision) {
  revision.elements.push_back(node);
  revision.inlineStyles.push_back(node.getAttribute("style"));
  Attributes values;
  for (auto name : kAnimated) {
    if (auto value = node.getAttribute(name)) {
      values.emplace(name, value->str());
      node.removeAttribute(name);
    }
  }
  ExtractStyle(node, values);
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
    Extract(*node, result);
    result.structure = node->serializeToString(0, false).str();
    return result;
  }
  return std::nullopt;
}

std::string DefaultValue(std::string_view key) {
  if (key == "font-weight") {
    return "normal";
  }
  if (key == "display") {
    return "inline";
  }
  if (key == "transform-origin") {
    return "0 0";
  }
  if (key == "transform") {
    return "matrix(1,0,0,1,0,0)";
  }
  if (key == "fill" || key == "stop-color") {
    return "black";
  }
  if (key == "stroke") {
    return "none";
  }
  if (key.ends_with("opacity") || key == "stroke-width") {
    return "1";
  }
  return "0";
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
  node.appendChild(animation);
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

std::map<std::string, Track> ElementTracks(std::span<const Key> epochs, std::size_t index) {
  std::map<std::string, Track> tracks;
  for (const auto& epoch : epochs) {
    for (const auto& [name, value] : epoch.values[index]) {
      tracks.try_emplace(name);
    }
  }
  return tracks;
}
void SampleValues(std::span<const Key> epochs, std::size_t index, const std::string& name,
                  Time first, Time duration, Track& values, std::string& times) {
  for (const auto& epoch : epochs) {
    const auto& attrs = epoch.values[index];
    const auto it = attrs.find(name);
    const std::string value = it == attrs.end() ? DefaultValue(name) : it->second;
    if (!values.empty() && values.back() == value) {
      continue;
    }
    times += values.empty()
                 ? "0"
                 : std::format(";{:.12f}", double((epoch.time - first).count()) / duration.count());
    values.push_back(value);
  }
}
void AnimateElement(Revision& scene, std::span<const Key> epochs, std::size_t index, Time first,
                    Time duration) {
  auto tracks = ElementTracks(epochs, index);
  bool animatedStyle = false;
  Node node = scene.elements[index];
  for (auto& [name, values] : tracks) {
    std::string times;
    SampleValues(epochs, index, name, first, duration, values, times);
    if (epochs.front().values[index].contains(name)) {
      node.setAttribute(std::string_view(name), values.front());
    }
    if (values.size() < 2) {
      continue;
    }
    animatedStyle = true;
    if (name == "transform") {
      AnimatePose(scene, node, values, times, duration);
    } else {
      Animate(scene, node, name, values, times, duration);
    }
  }
  if (!animatedStyle && scene.inlineStyles[index]) {
    node.setAttribute("style", *scene.inlineStyles[index]);
  }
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
  return camera.serializeToString(0, false).str();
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
    auto content = c->serializeToString(0, false);
    if (node.tagName().name == "text" ||
        content.str().find_first_not_of(" \r\n\t") != std::string::npos) {
      value += std::format("{}:{}", value.size(), content.str());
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
               const IndexMap& lookup, Key& key, std::vector<Key>& earlier, bool top) {
  const auto index = lookup.at(src.entityHandle().entity());
  scene.elements.push_back(dest);
  scene.inlineStyles.push_back(current.inlineStyles[index]);
  const auto& values = current.values[index];
  key.values.push_back(values);
  for (auto& history : earlier) {
    history.values.push_back(values);
    if (top) {
      history.values.back()["display"] = "none";
    }
  }
  auto children = Children(dest);
  std::size_t n = 0;
  for (const auto& child : Children(src)) {
    AddBranch(scene, current, children[n++], child, lookup, key, earlier, false);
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

bool MergeRevision(Revision& scene, Revision& current, std::vector<Key>& earlier) {
  MergePlan plan;
  if (!MatchBranch(scene.root, current.root, plan) || !std::ranges::all_of(plan.hidden, Drawable)) {
    return false;
  }
  const auto old = Indices(scene), incoming = Indices(current);
  if (!AdditionsHaveUniqueIds(scene, plan)) {
    return false;
  }
  Key key{earlier.back().values, current.time};
  for (const auto& [a, b] : plan.matched) {
    key.values[old.at(a.entityHandle().entity())] =
        current.values[incoming.at(b.entityHandle().entity())];
  }
  for (const auto& absent : plan.hidden) {
    key.values[old.at(absent.entityHandle().entity())]["display"] = "none";
  }
  for (const auto& addition : plan.added) {
    Node copy = CloneRecordingElement(scene.document, addition.original);
    auto parent = addition.parent;
    parent.insertBefore(copy, addition.before);
    AddBranch(scene, current, copy, addition.original, incoming, key, earlier, true);
  }
  earlier.push_back(std::move(key));
  return true;
}

}  // namespace

std::string AnimateSessionShapes(std::span<const SessionArtworkRevision> revisions,
                                 std::span<const SessionCameraSample> cameras, const Box2d& bounds,
                                 Time first, Time duration) {
  std::string out;
  bool merged = false;
  std::vector<Key> epochs;
  std::optional<Revision> scene;
  std::size_t start = 0;
  const auto flush = [&] {
    if (!scene) {
      return;
    }
    for (std::size_t i = 0; i < scene->elements.size(); ++i) {
      AnimateElement(*scene, epochs, i, first, duration);
    }
    out += PlaceScene(*scene, start, epochs.size(), cameras, bounds, first, duration);
    start += epochs.size();
    epochs.clear();
    scene.reset();
    merged = false;
  };
  for (const auto& revision : revisions) {
    auto current = Parse(revision);
    if (!current) {
      return {};
    }
    if (scene && (merged || scene->structure != current->structure ||
                  scene->elements.size() != current->elements.size())) {
      if (MergeRevision(*scene, *current, epochs)) {
        merged = true;
        continue;
      }
      flush();
    }
    epochs.push_back({std::move(current->values), current->time});
    if (!scene) {
      scene = std::move(current);
    }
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
  return root.serializeToString(0, false).str();
}

}  // namespace donner::editor
