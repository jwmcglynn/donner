/// @file
/// Fuzzer for edits of a document that was already prepared for rendering. It prepares a small
/// generated document, then runs a short sequence of edits and queries through the public API, with
/// another frame only sometimes in between. Until the next frame, render state such as shadow trees
/// still describes the document before the edit, so queries, further edits and the next frame
/// itself must not follow it to elements that are gone.
///
/// Every byte of the input is one choice: first those of the document, then those of the sequence.
/// Choices past the end of the input come from a generator seeded with the first bytes, so short
/// inputs also make whole documents and sequences. Changing the tables below or the order of the
/// choices changes what the inputs in the corpus do.
///
/// Elements are looked up again for each step. A handle keeps its element alive after a removal, so
/// keeping handles would hide reads of destroyed elements; one is kept only when an input asks.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/PackagedResourceTestProvider.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVG.h"
#include "donner/svg/renderer/RendererUtils.h"

namespace donner::svg {
namespace {

/// An element that the documents are built from, with attributes that make it render.
struct ElementTemplate {
  std::string_view tag;
  std::string_view attributes;
  std::string_view text;
};
constexpr std::array<ElementTemplate, 20> kElements = {{
    {"g", "", ""},
    {"rect", R"( width="8" height="6")", ""},
    {"path", R"( d="M1 1L9 1L5 8z")", ""},
    {"circle", R"( cx="4" cy="4" r="3")", ""},
    {"text", R"( x="1" y="8")", "ab"},
    {"use", "", ""},
    {"defs", "", ""},
    {"pattern", R"( width="4" height="4" patternUnits="userSpaceOnUse")", ""},
    {"mask", "", ""},
    {"marker", R"( markerWidth="4" markerHeight="4")", ""},
    {"clipPath", "", ""},
    {"symbol", R"( viewBox="0 0 8 8")", ""},
    {"svg", R"( width="9" height="9" viewBox="0 0 8 8")", ""},
    {"linearGradient", "", ""},
    {"stop", R"( offset="0.5" stop-color="red")", ""},
    {"filter", "", ""},
    {"feGaussianBlur", R"( stdDeviation="1")", ""},
    {"tspan", "", "c"},
    {"switch", "", ""},
    {"a", "", ""},
}};

/// An attribute that refers to an element with \p targetTag.
struct ReferenceAttribute {
  std::string_view name;
  std::string_view targetTag;
};
constexpr std::array<ReferenceAttribute, 9> kReferences = {{
    {"fill", "pattern"},
    {"stroke", "pattern"},
    {"fill", "linearGradient"},
    {"mask", "mask"},
    {"marker-start", "marker"},
    {"marker-end", "marker"},
    {"clip-path", "clipPath"},
    {"filter", "filter"},
    {"href", "symbol"},
}};

struct PlainAttribute {
  std::string_view name;
  std::string_view value;
};
constexpr std::array<PlainAttribute, 14> kPlainAttributes = {{
    {"class", "a"},
    {"class", ""},
    {"id", "e1"},
    {"transform", "translate(1 2) rotate(10)"},
    {"display", "none"},
    {"display", "inline"},
    {"style", "font-size:2em;fill:currentColor"},
    {"opacity", "0.5"},
    {"stroke", "blue"},
    {"d", "M0 0C1 1 2 3 4 4"},
    {"width", "50%"},
    {"x", "2em"},
    {"viewBox", "0 0 4 4"},
    {"overflow", "visible"},
}};

constexpr std::array<std::string_view, 18> kSelectors = {
    "*",           "g",           "rect",          ".a",
    ":root",       ":empty",      ":first-child",  ":last-child",
    ":only-child", ":defined",    ":only-of-type", ":nth-child(2n+1)",
    ":has(> *)",   ":not(.a)",    "g > *",         "* + *",
    ".a *",        "[transform]",
};
constexpr std::array<std::string_view, 6> kDeclarations = {
    "{fill:red}",     "{stroke:blue;stroke-width:2}",  "{transform:scale(2)}", "{font-size:200%}",
    "{display:none}", "{--w:3;stroke-width:var(--w)}",
};

/// The choices of one input.
class Choices {
public:
  explicit Choices(std::span<const std::uint8_t> data) : data_(data) {
    std::uint32_t seed = 0;
    for (const std::uint8_t byte : data.first(std::min<std::size_t>(data.size(), 4))) {
      seed = seed << 8 | byte;
    }
    random_.seed(seed);
  }

  /// A number below \p count, which must be from 1 to 256.
  std::size_t below(std::size_t count) {
    std::size_t byte = random_() & 0xff;
    if (!data_.empty()) {
      byte = data_.front();
      data_ = data_.subspan(1);
    }
    return byte % count;
  }

  /// True once in \p count times.
  bool oneIn(std::size_t count) { return below(count) == 0; }

  template <typename Range>
  const auto& pick(const Range& range) {
    return range[below(std::min<std::size_t>(std::size(range), 256))];
  }

private:
  std::span<const std::uint8_t> data_;
  std::minstd_rand random_;
};

std::string Rule(Choices& choices) {
  std::string rule(choices.pick(kSelectors));
  rule += choices.pick(kDeclarations);
  return rule;
}

/// The value of a reference attribute.
std::string ReferenceValue(const ReferenceAttribute& reference, std::string_view id) {
  const std::string fragment = "#" + std::string(id);
  return reference.name == "href" ? fragment : "url(" + fragment + ")";
}

/// Source text of a document with elements `e1`, `e2` and so on.
std::string GenerateDocument(Choices& choices) {
  struct Node {
    const ElementTemplate* element;
    std::vector<std::size_t> children;
  };
  std::vector<Node> nodes(1);
  const std::size_t count = 3 + choices.below(10);
  for (std::size_t i = 1; i <= count; ++i) {
    nodes[choices.below(nodes.size())].children.push_back(i);
    nodes.push_back(Node{&choices.pick(kElements), {}});
  }

  // Prefer a target that the attribute can use; most references would do nothing otherwise.
  const auto target = [&](std::string_view tag) {
    const std::size_t start = choices.below(count);
    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t node = 1 + (start + i) % count;
      if (nodes[node].element->tag == tag) {
        return node;
      }
    }
    return 1 + start;
  };

  std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 20 20"><style>)";
  for (std::size_t rules = choices.below(4); rules > 0; --rules) {
    svg += Rule(choices);
  }
  svg += "</style>";
  const auto append = [&](const auto& self, std::size_t index) -> void {
    const ElementTemplate& element = *nodes[index].element;
    svg += "<" + std::string(element.tag) + " id=\"e" + std::to_string(index) + "\"";
    svg += element.attributes;
    if (choices.oneIn(3)) {
      svg += R"( class="a")";
    }
    if (element.tag == "use") {
      svg += " href=\"#e" + std::to_string(1 + choices.below(count)) + "\"";
    } else if (choices.oneIn(2)) {
      const ReferenceAttribute& reference = choices.pick(kReferences);
      svg += " " + std::string(reference.name) + "=\"" +
             ReferenceValue(reference, "e" + std::to_string(target(reference.targetTag))) + "\"";
    }
    svg += ">";
    svg += element.text;
    for (const std::size_t child : nodes[index].children) {
      self(self, child);
    }
    svg += "</" + std::string(element.tag) + ">";
  };
  for (const std::size_t child : nodes.front().children) {
    append(append, child);
  }
  return svg + "</svg>";
}

void PrepareFrame(SVGDocument& document) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
}

/// Whether \p element is \p ancestor or inside it.
bool IsInside(const SVGElement& element, const SVGElement& ancestor) {
  for (std::optional<SVGElement> it = element; it; it = it->parentElement()) {
    if (*it == ancestor) {
      return true;
    }
  }
  return false;
}

/// Source text of one new element.
std::string GenerateElement(Choices& choices) {
  const ElementTemplate& element = choices.pick(kElements);
  return "<" + std::string(element.tag) + std::string(element.attributes) + ">" +
         std::string(element.text) + "</" + std::string(element.tag) + ">";
}

SVGElement CreateElement(SVGDocument& document, Choices& choices) {
  switch (choices.below(6)) {
    case 0: return SVGRectElement::Create(document);
    case 1: return SVGPathElement::Create(document);
    case 2: return SVGUseElement::Create(document);
    case 3: return SVGDefsElement::Create(document);
    case 4: return SVGPatternElement::Create(document);
    default: return SVGGElement::Create(document);
  }
}

/// Replace the source of \p element by \p replacement. Releases \p element first, so that the edit
/// can destroy it.
void EditSource(SVGDocument& document, std::optional<SVGElement>& element,
                std::string_view replacement) {
  std::optional<SourceRange> range;
  if (const std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(element->entityHandle())) {
    range = node->getNodeLocation();
  }
  element = std::nullopt;
  if (range) {
    (void)document.applySourceEdit({*range, replacement, document.sourceVersion()});
  }
}

/// A query of an element of type \p Element, given a point that it may use.
template <typename Element>
using Query = void (*)(const Element& element, const Vector2d& point);

constexpr std::array<Query<SVGGraphicsElement>, 4> kGraphicsQueries = {
    [](const SVGGraphicsElement& graphics, const Vector2d&) { (void)graphics.getBBox(); },
    [](const SVGGraphicsElement& graphics, const Vector2d&) { (void)graphics.getCTM(); },
    [](const SVGGraphicsElement& graphics, const Vector2d&) { (void)graphics.getScreenCTM(); },
    [](const SVGGraphicsElement& graphics, const Vector2d&) { (void)graphics.elementFromWorld(); },
};
constexpr std::array<Query<SVGGeometryElement>, 6> kGeometryQueries = {
    [](const SVGGeometryElement& shape, const Vector2d&) { (void)shape.computedPathLength(); },
    [](const SVGGeometryElement& shape, const Vector2d&) { (void)shape.computedSpline(); },
    [](const SVGGeometryElement& shape, const Vector2d&) { (void)shape.worldBounds(); },
    [](const SVGGeometryElement& shape, const Vector2d& point) {
      (void)shape.isPointInFill(point);
    },
    [](const SVGGeometryElement& shape, const Vector2d& point) {
      (void)shape.isPointInStroke(point);
    },
    [](const SVGGeometryElement& shape, const Vector2d& point) {
      (void)shape.getPointAtLength(point.x);
    },
};
constexpr std::array<Query<SVGTextElement>, 5> kTextQueries = {
    [](const SVGTextElement& text, const Vector2d&) { (void)text.inkBoundingBox(); },
    [](const SVGTextElement& text, const Vector2d&) { (void)text.objectBoundingBox(); },
    [](const SVGTextElement& text, const Vector2d&) { (void)text.convertToPath(); },
    [](const SVGTextElement& text, const Vector2d&) { (void)text.getComputedTextLength(); },
    [](const SVGTextElement& text, const Vector2d& point) {
      (void)text.getCharNumAtPosition(point);
    },
};

/// A document under test and an element that may outlive its place in it.
class EditSequence {
public:
  EditSequence(SVGDocument document, Choices& choices)
      : document_(std::move(document)), choices_(choices) {}

  void step() {
    switch (choices_.below(8)) {
      case 0: PrepareFrame(document_); break;
      case 1:
      case 2:
      case 3: edit(); break;
      default: query(); break;
    }
  }

  /// Insert new elements, or move an element, directly through the XML DOM.
  void stepThroughXml() {
    std::optional<SVGElement> parent = pickElement();
    if (!parent || choices_.oneIn(4)) {
      parent = document_.svgElement();
    }
    std::optional<xml::XMLNode> parentNode = xml::XMLNode::TryCast(parent->entityHandle());
    if (!parentNode) {
      return;
    }

    const std::optional<xml::XMLNode> inserted = pickXmlElementFor(*parent);
    if (!inserted) {
      return;
    }

    const std::optional<xml::XMLNode> reference = parentNode->firstChild();
    if (!reference || *reference == *inserted || choices_.oneIn(3)) {
      parentNode->appendChild(*inserted);
    } else if (choices_.oneIn(2)) {
      parentNode->insertBefore(*inserted, reference);
    } else {
      parentNode->replaceChild(*inserted, *reference);
    }
  }

private:
  /// A new XML element with a child, or an element of the document that can move into \p parent.
  std::optional<xml::XMLNode> pickXmlElementFor(const SVGElement& parent) {
    if (choices_.oneIn(4)) {
      const std::optional<SVGElement> moved = pickElement();
      return moved && !IsInside(parent, *moved) ? xml::XMLNode::TryCast(moved->entityHandle())
                                                : std::nullopt;
    }
    xml::XMLNode created = createXmlElement();
    created.appendChild(createXmlElement());
    return created;
  }

  /// An element of the document other than the root, or the kept element.
  std::optional<SVGElement> pickElement() {
    if (kept_ && choices_.oneIn(4)) {
      return kept_;
    }
    const std::vector<SVGElement> elements = document_.querySelectorAll("svg *");
    return elements.empty() ? std::nullopt : std::make_optional(choices_.pick(elements));
  }

  void edit() {
    std::optional<SVGElement> element = pickElement();
    if (!element) {
      return;
    }
    if (choices_.oneIn(8)) {
      kept_ = element;
    } else if (choices_.oneIn(8)) {
      kept_ = std::nullopt;
    }
    using Edit = void (EditSequence::*)(std::optional<SVGElement>& element);
    constexpr std::array<Edit, 11> kEdits = {
        &EditSequence::remove,        &EditSequence::removeFromDocument,
        &EditSequence::deleteSource,  &EditSequence::replaceSource,
        &EditSequence::move,          &EditSequence::insertNew,
        &EditSequence::setReference,  &EditSequence::setAttribute,
        &EditSequence::setInDocument, &EditSequence::removeAttribute,
        &EditSequence::replaceRules,
    };
    (this->*choices_.pick(kEdits))(element);
  }

  void remove(std::optional<SVGElement>& element) { element->remove(); }

  void removeFromDocument(std::optional<SVGElement>& element) {
    (void)document_.removeElement(*element);
  }

  void deleteSource(std::optional<SVGElement>& element) { EditSource(document_, element, ""); }

  void replaceSource(std::optional<SVGElement>& element) {
    EditSource(document_, element, GenerateElement(choices_));
  }

  void move(std::optional<SVGElement>& element) { insert(*element); }

  void insertNew(std::optional<SVGElement>& /*element*/) {
    insert(CreateElement(document_, choices_));
  }

  void setReference(std::optional<SVGElement>& element) {
    const ReferenceAttribute& reference = choices_.pick(kReferences);
    const std::optional<SVGElement> target = pickElement();
    element->setAttribute(reference.name,
                          ReferenceValue(reference, target ? target->id() : RcString()));
  }

  void setAttribute(std::optional<SVGElement>& element) {
    const PlainAttribute& attribute = choices_.pick(kPlainAttributes);
    element->setAttribute(attribute.name, attribute.value);
  }

  void setInDocument(std::optional<SVGElement>& element) {
    const PlainAttribute& attribute = choices_.pick(kPlainAttributes);
    (void)document_.setElementAttribute(*element, attribute.name, attribute.value);
  }

  void removeAttribute(std::optional<SVGElement>& element) {
    element->removeAttribute(choices_.pick(kPlainAttributes).name);
  }

  xml::XMLNode createXmlElement() {
    xml::XMLDocument document = document_.xmlDocument();
    const ElementTemplate& element = choices_.pick(kElements);
    xml::XMLNode node =
        xml::XMLNode::CreateElementNode(document, xml::XMLQualifiedNameRef(element.tag));
    const PlainAttribute& attribute = choices_.pick(kPlainAttributes);
    node.setAttribute(xml::XMLQualifiedNameRef(attribute.name), attribute.value);
    if (!element.text.empty()) {
      node.appendChild(xml::XMLNode::CreateDataNode(document, element.text));
    }
    return node;
  }

  void replaceRules(std::optional<SVGElement>& /*element*/) {
    if (const std::optional<SVGElement> sheet = document_.querySelector("style")) {
      (void)document_.setElementTextContent(*sheet, Rule(choices_));
    }
  }

  /// Insert or move \p element to a place where it makes no cycle.
  void insert(const SVGElement& element) {
    std::optional<SVGElement> parent = pickElement();
    if (!parent || choices_.oneIn(4)) {
      parent = document_.svgElement();
    }
    if (IsInside(*parent, element)) {
      return;
    }
    std::optional<SVGElement> reference;
    if (choices_.oneIn(2)) {
      reference = parent->firstChild();
      if (reference && *reference == element) {
        reference = std::nullopt;
      }
    }
    if (choices_.oneIn(2)) {
      (void)document_.insertElement(*parent, element, reference);
    } else {
      parent->insertBefore(element, reference);
    }
  }

  void query() {
    const double x = static_cast<double>(choices_.below(20));
    const double y = static_cast<double>(choices_.below(20));
    const Vector2d point(x, y);
    if (choices_.oneIn(8)) {
      (void)DonnerController(document_).findIntersecting(point);
      return;
    }
    const std::optional<SVGElement> element = pickElement();
    if (!element) {
      return;
    }
    const std::size_t kind = choices_.below(8);
    if (kind == 0) {
      (void)element->getComputedStyle();
    } else if (kind <= 2 && element->isa<SVGGraphicsElement>()) {
      choices_.pick(kGraphicsQueries)(element->cast<SVGGraphicsElement>(), point);
    } else if (element->isa<SVGGeometryElement>()) {
      choices_.pick(kGeometryQueries)(element->cast<SVGGeometryElement>(), point);
    } else if (element->isa<SVGTextElement>()) {
      choices_.pick(kTextQueries)(element->cast<SVGTextElement>(), point);
    }
  }

  SVGDocument document_;
  Choices& choices_;
  std::optional<SVGElement> kept_;
};

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** argv) {
  donner::tests::InitializeFuzzerPackagedResourceFixtures((*argv)[0]);
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  Choices choices(std::span<const std::uint8_t>(data, size));
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(GenerateDocument(choices), warnings);
  if (parsed.hasError()) {
    std::abort();
  }
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(20, 20);
  PrepareFrame(document);

  EditSequence sequence(std::move(document), choices);
  for (std::size_t steps = 4 + choices.below(12); steps > 0; --steps) {
    sequence.step();
  }
  // Last, so that inputs from before these steps were added still do the same as before.
  for (std::size_t steps = choices.below(6); steps > 0; --steps) {
    sequence.stepThroughXml();
    sequence.step();
  }
  return 0;
}

}  // namespace donner::svg
