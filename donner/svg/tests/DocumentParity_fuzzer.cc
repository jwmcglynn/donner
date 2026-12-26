/// @file
/// Fuzzer running random sequences of structured DOM and incremental source edits on SVG documents
/// and checking parity against a fresh parse of the resulting source text.

#include <fuzzer/FuzzedDataProvider.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/PackagedResourceTestProvider.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/tests/DocumentParityCheck.h"

namespace donner::svg::tests {
namespace {

// Switchable edit-kind gates; paths with known open parity defects stay disabled until fixed.
constexpr bool kEnableStructuredAttrEdits = true;
constexpr bool kEnableStructuredTreeEdits = true;
constexpr bool kEnableStructuredTextEdits = true;
constexpr bool kEnableArbitrarySourceEdits = true;
constexpr bool kEnableParityAfterArbitrarySourceEdits =
    false;  // Blocked on #3273, #3296, #3409, #3494, #3631, #3703, #3706.
constexpr bool kEnableElementMovesWithTrivia = true;
constexpr bool kEnableTypedSetters = true;
constexpr bool kEnableRawXmlNodeEdits = false;  // Blocked on #3429, #3500.

constexpr std::size_t kMaxSteps = 12;
constexpr std::size_t kMaxSourceBytes = 4096;

constexpr std::array<std::string_view, 4> kSeedDocuments = {
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"><g id="g"><rect id="r" x="1" y="2" width="6" height="6" fill="red"/><circle id="c" cx="10" cy="10" r="3" fill="blue"/></g></svg>)",
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"><style>rect{fill:red}</style><rect id="r" width="8" height="8"/><text id="t" x="1" y="8">hi</text></svg>)",
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"><defs><linearGradient id="lg"><stop offset="0" stop-color="red"/></linearGradient></defs><rect id="r" width="8" height="8" fill="url(#lg)"/></svg>)svg",
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"><g id="a"/><g id="b"><rect id="r" width="4" height="4"/></g></svg>)",
};

constexpr std::array<std::string_view, 8> kAttrNames = {
    "fill", "stroke", "opacity", "width", "height", "class", "id", "transform",
};

constexpr std::array<std::string_view, 8> kAttrValues = {
    "red", "blue", "0.5", "10", "5", "cls", "x1", "translate(1 2)",
};

constexpr std::array<std::string_view, 4> kPlainTextValues = {
    "",
    " ",
    "abc",
    "hello",
};

constexpr std::array<std::string_view, 8> kSourceSnippets = {
    "",
    " ",
    R"( fill="green")",
    R"( opacity="0.4")",
    R"(<rect width="3" height="3"/>)",
    R"(<circle cx="4" cy="4" r="2"/>)",
    "abc",
    "<!--c-->",
};

std::vector<SVGElement> CollectElements(SVGDocument& doc) {
  std::vector<SVGElement> elements;
  std::vector<SVGElement> stack;
  stack.push_back(doc.svgElement());
  while (!stack.empty() && elements.size() < 64) {
    SVGElement current = stack.back();
    stack.pop_back();
    elements.push_back(current);
    for (std::optional<SVGElement> child = current.firstChild(); child;
         child = child->nextSibling()) {
      stack.push_back(*child);
    }
  }
  return elements;
}

struct StepOutcome {
  bool appliedWithoutDiagnostic = false;
  bool expectRevisionBump = false;
};

StepOutcome FuzzSetAttr(FuzzedDataProvider& fdp, SVGDocument& doc, SVGElement target) {
  if (!kEnableStructuredAttrEdits) {
    return {};
  }
  const std::string_view name =
      kAttrNames[fdp.ConsumeIntegralInRange<std::size_t>(0, kAttrNames.size() - 1)];
  const std::string_view val =
      kAttrValues[fdp.ConsumeIntegralInRange<std::size_t>(0, kAttrValues.size() - 1)];
  const auto res = doc.setElementAttribute(target, xml::XMLQualifiedNameRef(name), val);
  const bool ok = res.applied && !res.diagnostic.has_value();
  return StepOutcome{.appliedWithoutDiagnostic = ok, .expectRevisionBump = ok};
}

StepOutcome FuzzRemoveAttr(FuzzedDataProvider& fdp, SVGDocument& doc, SVGElement target) {
  if (!kEnableStructuredAttrEdits) {
    return {};
  }
  const std::string_view name =
      kAttrNames[fdp.ConsumeIntegralInRange<std::size_t>(0, kAttrNames.size() - 1)];
  const auto res = doc.removeElementAttribute(target, xml::XMLQualifiedNameRef(name));
  const bool ok = res.applied && !res.diagnostic.has_value();
  return StepOutcome{.appliedWithoutDiagnostic = ok, .expectRevisionBump = ok};
}

StepOutcome FuzzInsertChild(SVGDocument& doc, SVGElement target) {
  if (!kEnableStructuredTreeEdits || (target != doc.svgElement() && !target.isa<SVGGElement>())) {
    return {};
  }
  SVGRectElement child = SVGRectElement::Create(doc);
  (void)child.setAttribute("width", "3");
  (void)child.setAttribute("height", "3");
  const auto res = doc.insertElement(target, child);
  const bool ok = res.applied && !res.diagnostic.has_value();
  return StepOutcome{.appliedWithoutDiagnostic = ok, .expectRevisionBump = ok};
}

StepOutcome FuzzRemoveChild(SVGDocument& doc, SVGElement target) {
  if (!kEnableStructuredTreeEdits || target == doc.svgElement()) {
    return {};
  }
  const auto res = doc.removeElement(target);
  const bool ok = res.applied && !res.diagnostic.has_value();
  return StepOutcome{.appliedWithoutDiagnostic = ok, .expectRevisionBump = ok};
}

StepOutcome FuzzSetText(FuzzedDataProvider& fdp, SVGElement target) {
  if (!kEnableStructuredTextEdits || !target.isa<SVGTextElement>()) {
    return {};
  }
  const std::string_view text =
      kPlainTextValues[fdp.ConsumeIntegralInRange<std::size_t>(0, kPlainTextValues.size() - 1)];
  const bool changed = target.textContent() != text;
  const auto res = target.setTextContent(text);
  return StepOutcome{.appliedWithoutDiagnostic = res.has_value(),
                     .expectRevisionBump = res.has_value() && changed};
}

StepOutcome FuzzArbitrarySourceEdit(FuzzedDataProvider& fdp, SVGDocument& doc,
                                    bool& hadArbitrarySourceEdit) {
  if (!kEnableArbitrarySourceEdits || doc.source().empty()) {
    return {};
  }
  const std::size_t len = doc.source().size();
  const std::size_t start = fdp.ConsumeIntegralInRange<std::size_t>(0, len);
  const std::size_t maxEnd = std::min(len, start + 24);
  const std::size_t end = fdp.ConsumeIntegralInRange<std::size_t>(start, maxEnd);
  const std::string_view rep =
      kSourceSnippets[fdp.ConsumeIntegralInRange<std::size_t>(0, kSourceSnippets.size() - 1)];
  const auto res = doc.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(end)},
      .replacement = rep,
      .sourceVersion = doc.sourceVersion(),
  });
  hadArbitrarySourceEdit = true;
  const bool ok = res.applied && !res.diagnostic.has_value();
  return StepOutcome{.appliedWithoutDiagnostic = ok, .expectRevisionBump = ok};
}

bool ApplyFuzzTypedGeometrySetter(FuzzedDataProvider& fdp, SVGElement target, uint8_t choice) {
  switch (choice) {
    case 0:
      if (!target.isa<SVGRectElement>()) {
        return false;
      }
      target.cast<SVGRectElement>().setX(
          Lengthd(fdp.ConsumeIntegralInRange<int>(0, 20), Lengthd::Unit::None));
      return true;
    case 1:
      if (!target.isa<SVGRectElement>()) {
        return false;
      }
      target.cast<SVGRectElement>().setWidth(
          Lengthd(fdp.ConsumeIntegralInRange<int>(1, 20), Lengthd::Unit::None));
      return true;
    case 2:
      if (!target.isa<SVGCircleElement>()) {
        return false;
      }
      target.cast<SVGCircleElement>().setCx(
          Lengthd(fdp.ConsumeIntegralInRange<int>(0, 20), Lengthd::Unit::None));
      return true;
    default:
      if (!target.isa<SVGCircleElement>()) {
        return false;
      }
      target.cast<SVGCircleElement>().setR(
          Lengthd(fdp.ConsumeIntegralInRange<int>(1, 10), Lengthd::Unit::None));
      return true;
  }
}

StepOutcome FuzzTypedSetter(FuzzedDataProvider& fdp, SVGElement target) {
  const std::string sourceBefore(target.ownerDocument().source());
  const uint8_t choice = fdp.ConsumeIntegralInRange<uint8_t>(0, 6);
  if (choice <= 3) {
    if (!ApplyFuzzTypedGeometrySetter(fdp, target, choice)) {
      return {};
    }
  } else if (choice == 4) {
    if (!target.isa<SVGGraphicsElement>()) {
      return {};
    }
    target.cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(
        fdp.ConsumeIntegralInRange<int>(-5, 5), fdp.ConsumeIntegralInRange<int>(-5, 5)));
  } else if (choice == 5) {
    target.setClassName(fdp.ConsumeBool() ? "cls" : "alt");
  } else {
    target.setStyle(fdp.ConsumeBool() ? "opacity: 0.5" : "fill: blue");
  }
  const bool changed = target.ownerDocument().source() != sourceBefore;
  return StepOutcome{.appliedWithoutDiagnostic = true, .expectRevisionBump = changed};
}

StepOutcome FuzzOptionalGates(FuzzedDataProvider& fdp, SVGDocument& doc, SVGElement target) {
  if (kEnableElementMovesWithTrivia && target != doc.svgElement() && fdp.ConsumeBool()) {
    const std::string sourceBefore(doc.source());
    const bool alreadyLast =
        target.parentElement() == doc.svgElement() && !target.nextSibling().has_value();
    doc.svgElement().appendChild(target);
    const bool changed = !alreadyLast || doc.source() != sourceBefore;
    return StepOutcome{.appliedWithoutDiagnostic = true, .expectRevisionBump = changed};
  }
  if (kEnableTypedSetters && fdp.ConsumeBool()) {
    return FuzzTypedSetter(fdp, target);
  }
  if (kEnableRawXmlNodeEdits) {
    if (auto node = doc.xmlDocument().root().firstChild()) {
      node->setAttribute("opacity", "0.7");
      return StepOutcome{.appliedWithoutDiagnostic = true, .expectRevisionBump = true};
    }
  }
  return {};
}

void AssertRefusedDomEditUnchanged(SVGDocument& doc, const std::string& sourceBefore,
                                   std::uint64_t revisionBefore,
                                   const std::vector<SVGElement>& elementsBefore,
                                   std::string_view label) {
  if (doc.source() != sourceBefore || doc.handle()->revision() != revisionBefore ||
      CollectElements(doc) != elementsBefore) {
    std::cerr << "Refused DOM edit mutated state: " << label << '\n';
    std::abort();
  }
}

void FuzzRefusedDomEdits(FuzzedDataProvider& fdp, SVGDocument& doc, SVGElement target) {
  const std::string sourceBefore(doc.source());
  const std::uint64_t revisionBefore = doc.handle()->revision();
  const std::vector<SVGElement> elementsBefore = CollectElements(doc);
  const uint8_t kind = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
  if (kind == 0) {
    const auto created = SVGElement::CreateElement(doc, "1invalid");
    if (created.has_value()) {
      std::abort();
    }
    AssertRefusedDomEditUnchanged(doc, sourceBefore, revisionBefore, elementsBefore,
                                  "CreateElement");
  } else if (kind == 1) {
    const auto cycle = target.appendChild(doc.svgElement());
    if (cycle.has_value()) {
      std::abort();
    }
    AssertRefusedDomEditUnchanged(doc, sourceBefore, revisionBefore, elementsBefore,
                                  "appendChild(root)");
  } else if (kind == 2) {
    SVGDocument other;
    SVGElement foreign = SVGRectElement::Create(other);
    const std::string otherSourceBefore(other.source());
    const std::uint64_t otherRevisionBefore = other.handle()->revision();
    const std::vector<SVGElement> otherElementsBefore = CollectElements(other);
    const auto wrongDoc = target.appendChild(foreign);
    if (wrongDoc.has_value()) {
      std::abort();
    }
    AssertRefusedDomEditUnchanged(doc, sourceBefore, revisionBefore, elementsBefore,
                                  "appendChild(foreign)");
    AssertRefusedDomEditUnchanged(other, otherSourceBefore, otherRevisionBefore,
                                  otherElementsBefore, "appendChild(foreign:other)");
  } else {
    SVGElement detached = SVGRectElement::Create(doc);
    const std::string detachedSourceBefore(doc.source());
    const std::uint64_t detachedRevisionBefore = doc.handle()->revision();
    const std::vector<SVGElement> detachedElementsBefore = CollectElements(doc);
    const auto missing = target.removeChild(detached);
    if (missing.has_value()) {
      std::abort();
    }
    AssertRefusedDomEditUnchanged(doc, detachedSourceBefore, detachedRevisionBefore,
                                  detachedElementsBefore, "removeChild(detached)");
  }
}

StepOutcome DispatchFuzzOp(uint8_t op, FuzzedDataProvider& fdp, SVGDocument& doc, SVGElement target,
                           bool& hadArbitrarySourceEdit) {
  switch (op) {
    case 0: return FuzzSetAttr(fdp, doc, target);
    case 1: return FuzzRemoveAttr(fdp, doc, target);
    case 2: return FuzzInsertChild(doc, target);
    case 3: return FuzzRemoveChild(doc, target);
    case 4: return FuzzSetText(fdp, target);
    case 5: return FuzzArbitrarySourceEdit(fdp, doc, hadArbitrarySourceEdit);
    case 6: FuzzRefusedDomEdits(fdp, doc, target); return {};
    default: return FuzzOptionalGates(fdp, doc, target);
  }
}

void RunStep(FuzzedDataProvider& fdp, SVGDocument& doc, bool& hadArbitrarySourceEdit) {
  if (doc.source().size() > kMaxSourceBytes) {
    return;
  }

  const std::vector<SVGElement> elements = CollectElements(doc);
  if (elements.empty()) {
    return;
  }

  const uint8_t op = fdp.ConsumeIntegralInRange<uint8_t>(0, 7);
  SVGElement target = elements[fdp.ConsumeIntegralInRange<std::size_t>(0, elements.size() - 1)];
  const std::uint64_t beforeRevision = doc.handle()->revision();
  const StepOutcome outcome = DispatchFuzzOp(op, fdp, doc, target, hadArbitrarySourceEdit);

  if (!outcome.appliedWithoutDiagnostic || doc.xmlDocument().sourceDiagnostic().has_value()) {
    return;
  }
  if (hadArbitrarySourceEdit && !kEnableParityAfterArbitrarySourceEdits) {
    return;
  }

  DocumentParityOptions opts;
  opts.checkPreparedRenderState = false;  // Keep per-step fuzz throughput high.
  opts.checkRevision = outcome.expectRevisionBump;
  const ParityReport report = CompareEditedDocumentToFreshParse(doc, beforeRevision, opts);
  if (!report.ok()) {
    std::cerr << report << '\n';
    std::abort();
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 2 || size > 4096) {
    return 0;
  }

  FuzzedDataProvider fdp(data, size);
  const std::string_view seed =
      kSeedDocuments[fdp.ConsumeIntegralInRange<std::size_t>(0, kSeedDocuments.size() - 1)];

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  parser::SVGParser::Options parseOpts;
  parseOpts.maximumTreeNodes = 256;
  parseOpts.maximumTreeDepth = 32;
  auto parsed = parser::SVGParser::ParseSVG(seed, warnings, parseOpts);
  if (parsed.hasError()) {
    return 0;
  }

  SVGDocument doc = std::move(parsed.result());
  doc.setCanvasSize(16, 16);

  const std::size_t steps = fdp.ConsumeIntegralInRange<std::size_t>(1, kMaxSteps);
  bool hadArbitrarySourceEdit = false;
  for (std::size_t i = 0; i < steps && fdp.remaining_bytes() > 0; ++i) {
    RunStep(fdp, doc, hadArbitrarySourceEdit);
  }
  return 0;
}

}  // namespace donner::svg::tests
